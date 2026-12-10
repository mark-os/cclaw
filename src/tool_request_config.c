/* request_config tool — handled inline by parent process.
 * Takes ONE changes document (grants, agent settings, routes, config values,
 * provider, models, secret_bindings) — one human approval covers it all. The
 * handler parks an approval and returns NULL; apply_grant (resolve.c) or admin
 * grant-from-history consumes the parked document via
 * request_config_changes_apply below.
 *
 * The changes-doc section names (grants, agent, routes, config, provider,
 * models, secret_bindings) are interpreted in four places — keep them in step:
 *   park/validate  src/tool_request_config.c   (here)
 *   apply          request_config_changes_apply (here) + apply_grant, resolve.c
 *   render         src/approval.c              (SQL_CHANGES_* card blocks)
 *   export         src/tool_search_config.c    (format:json read shape)
 * The contract is specs/config-doc.md. */
#define _POSIX_C_SOURCE 200809L
#include "tool_request_config.h"
#include "agent_config.h"
#include "approval.h"
#include "channel.h"
#include "config_probe.h"
#include "config_registry.h"
#include "db.h"
#include "log.h"
#include "tool_args.h"
#include <errno.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static const char *PARAMS_JSON =
    "{\"type\":\"object\",\"properties\":{"
    "\"changes\":{\"type\":\"object\",\"description\":\"Any subset of "
    "{grants:{tools:[names],hosts:[hostnames],read_paths:[abs paths],write_paths:[abs paths],"
    "secrets:[SECRET_NAME],"
    "remove:{tools:[],hosts:[],read_paths:[],write_paths:[],secrets:[]}}, "
    "agent:{models?:[canonical model id or {id,effort?:off|minimal|low|medium|high,"
    "trim_threshold?:tokens,prune_target?:tokens,cache_lifetime?:seconds,"
    "reasoning_display?:summary|none}, "
    "in routing order],max_iterations?,shell_timeout?}, "
    "routes:['channel:chat_id',...], "
    "config:{key:value-string,...}, provider:{provider,base_url?,api_key_env?}, "
    "models:[{id:'model@provider',context_window?,max_output_tokens?,capabilities?,"
    "status?}], "
    "secret_bindings:{SECRET_NAME:[hostnames]}}. "
    "One human approval covers the whole document. Host prefix '.' covers subdomains "
    "('.example.com' covers example.com AND sub.example.com). agent updates YOUR OWN row "
    "(models are canonical ids — exactly as listed by search_config). routes let you send "
    "to a chat via "
    "channel_send (wildcards are operator-only). Config keys must be registered (see "
    "search_config); values are strings. provider is TRANSPORT ONLY (endpoint + which "
    "secret pays for it): openrouter, gemini, anthropic, openai, deepseek, "
    "groq, mistral, cerebras, or a "
    "custom name with base_url; api_key_env is the secret NAME holding the API key "
    "(defaults to <PROVIDER>_API_KEY for a NEW provider) — store the key with save_secret "
    "FIRST, never pass key material. models registers/updates/disables a model on an "
    "already-registered provider (status:'disabled' retires one); one document can "
    "define a provider, register a model on it, AND adopt it via agent.models "
    "(the full replacement routing order — first entry is primary). "
    "grants.secrets asks to USE a stored secret ({{SECRET:NAME}} / $CCLAW_SECRET_NAME) — "
    "you may only use secrets granted to you; secret_bindings bind a secret to the "
    "hosts it may be submitted to — a "
    "{{SECRET:X}} call is denied when its target isn't bound; batch every host a "
    "denial named into one document. grants.remove gives up grants you already "
    "hold — it applies immediately, with no approval\"},"
    "\"reason\":{\"type\":\"string\",\"description\":\"Short justification shown to the human approver (optional, recommended)\"}"
    "},\"required\":[\"changes\"]}";

/* ── small JSON1 query helpers (all fail-closed: error → non-NULL/-1) ── */

/* First-row/first-column text of sql with one text bind, or NULL. */
static char *q1_text(sqlite3 *db, const char *sql, const char *bind) {
    sqlite3_stmt *st;
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK) return NULL;
    sqlite3_bind_text(st, 1, bind, -1, SQLITE_STATIC);
    char *out = NULL;
    if (sqlite3_step(st) == SQLITE_ROW) {
        const char *v = (const char *)sqlite3_column_text(st, 0);
        if (v) out = strdup(v);
    }
    sqlite3_finalize(st);
    return out;
}

/* q1_text with a second text bind (agent name). */
static char *q2_text(sqlite3 *db, const char *sql, const char *json,
                     const char *agent) {
    sqlite3_stmt *st;
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK) return NULL;
    sqlite3_bind_text(st, 1, json, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 2, agent, -1, SQLITE_STATIC); /* RANGE ok if unused */
    char *out = NULL;
    if (sqlite3_step(st) == SQLITE_ROW) {
        const char *v = (const char *)sqlite3_column_text(st, 0);
        if (v) out = strdup(v);
    }
    sqlite3_finalize(st);
    return out;
}

/* Boolean form: 1 iff sql yields a row with non-NULL column 0. */
static int q1_true(sqlite3 *db, const char *sql, const char *bind) {
    char *v = q1_text(db, sql, bind);
    free(v);
    return v != NULL;
}

static char *errf(const char *fmt, const char *a) {
    size_t n = strlen(fmt) + (a ? strlen(a) : 0) + 8;
    char *m = malloc(n);
    if (m) snprintf(m, n, fmt, a ? a : "?");
    return m;
}

/* ── request_changes validation ─────────────────────────────────────────
 * All-or-nothing and typo-hostile: an unknown section or grant kind is an
 * error, never silently dropped. Returns a heap error string, or NULL with
 * *canon_out set to the canonical document (provider defaults filled). */

static const struct { const char *key; const char *path; const char *kind; }
GRANT_KINDS[] = {
    { "tools",       "$.grants.tools",       "tool" },
    { "hosts",       "$.grants.hosts",       "host" },
    { "read_paths",  "$.grants.read_paths",  "read_path" },
    { "write_paths", "$.grants.write_paths", "write_path" },
    { "secrets",     "$.grants.secrets",     "secret" },
};
#define GRANT_KIND_COUNT (sizeof(GRANT_KINDS) / sizeof(GRANT_KINDS[0]))

/* ── grants.remove — self-narrowing, applied immediately ────────────────
 * Widening parks; narrowing never does. An agent giving up authority it
 * already holds needs nobody's permission, and making it wait behind an
 * approval would mean the safest possible request is also the slowest.
 * Reach is bounded to the four grant kinds by construction: this path only
 * ever DELETEs from `grants`, so the agent's sandbox and every
 * system-wide section are structurally out of its reach. */

/* Validate $.grants.remove and DELETE the named rows. On success *receipt_out
 * is a re-read receipt of what is gone. Returns a heap error string, or NULL.
 * Fail-closed: an unknown kind or a value that is not a live grant refuses the
 * whole removal, naming the offender — never a partial, silent narrowing. */
static char *grants_remove_apply(sqlite3 *db, const char *agent,
                                 const char *changes, char **receipt_out) {
    *receipt_out = NULL;
    if (!q1_true(db, "SELECT 1 WHERE json_type(?1,'$.grants.remove')='object'",
                 changes))
        return strdup("error: grants.remove must be an object of "
                      "{tools|hosts|read_paths|write_paths|secrets: [values]}");
    char *bad = q1_text(db,
        "SELECT key FROM json_each(?1,'$.grants.remove')"
        " WHERE key NOT IN ('tools','hosts','read_paths','write_paths','secrets')"
        " LIMIT 1", changes);
    if (bad) {
        char *m = errf("error: unknown grants.remove kind '%s' (use tools, "
                       "hosts, read_paths, write_paths, secrets) — removal touches "
                       "grants only, never sandbox or system config",
                       bad);
        free(bad);
        return m;
    }
    for (size_t i = 0; i < GRANT_KIND_COUNT; i++) {
        char sql[320];
        snprintf(sql, sizeof(sql),
                 "SELECT 1 FROM json_each(?1,'$.grants.remove.%s')"
                 " WHERE type!='text' OR atom='' LIMIT 1", GRANT_KINDS[i].key);
        char *t = q1_text(db, sql, changes);
        if (t) {
            free(t);
            return errf("error: grants.remove.%s must be an array of "
                        "non-empty strings", GRANT_KINDS[i].key);
        }
        /* Removing something you never had is a mistaken belief about your own
         * state, not a no-op — say so rather than report a phantom removal. */
        snprintf(sql, sizeof(sql),
                 "SELECT j.atom FROM json_each(?1,'$.grants.remove.%s') j"
                 " WHERE NOT EXISTS(SELECT 1 FROM grants g"
                 "   WHERE g.agent_name=?2 AND g.kind='%s' AND g.value=j.atom"
                 "     AND (g.expires_at IS NULL OR g.expires_at>unixepoch()))"
                 " LIMIT 1", GRANT_KINDS[i].key, GRANT_KINDS[i].kind);
        t = q2_text(db, sql, changes, agent);
        if (t) {
            char *m = errf("error: grants.remove names '%s', which is not one "
                           "of your live grants — check search_config", t);
            free(t);
            return m;
        }
    }
    /* Multi-statement write: take the write lock up front so contention is a
     * retryable BUSY the busy handler absorbs, never a BUSY_SNAPSHOT. */
    if (sqlite3_exec(db, "BEGIN IMMEDIATE", NULL, NULL, NULL) != SQLITE_OK)
        return strdup("error: could not open a write transaction for the removal");
    int rc = 0;
    for (size_t i = 0; i < GRANT_KIND_COUNT && rc == 0; i++) {
        char sql[320];
        snprintf(sql, sizeof(sql),
                 "DELETE FROM grants WHERE agent_name=?2 AND kind='%s'"
                 " AND value IN (SELECT atom FROM json_each(?1,"
                 "               '$.grants.remove.%s'))",
                 GRANT_KINDS[i].kind, GRANT_KINDS[i].key);
        sqlite3_stmt *st;
        if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK) { rc = -1; break; }
        sqlite3_bind_text(st, 1, changes, -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 2, agent, -1, SQLITE_STATIC);
        if (sqlite3_step(st) != SQLITE_DONE) rc = -1;
        sqlite3_finalize(st);
    }
    if (rc != 0) {
        sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
        return strdup("error: removal failed — no grants were changed");
    }
    sqlite3_exec(db, "COMMIT", NULL, NULL, NULL);
    /* Receipt from a re-read, after the commit: what is gone is what the
     * grants table no longer has, not what the request asked for. */
    char *gone = q2_text(db,
        "SELECT group_concat(k.key || ' ' || v.atom, ', ')"
        "  FROM json_each(?1,'$.grants.remove') k, json_each(k.value) v"
        " WHERE NOT EXISTS(SELECT 1 FROM grants g WHERE g.agent_name=?2"
        "                    AND g.value=v.atom)", changes, agent);
    size_t n = (gone ? strlen(gone) : 1) + 160;
    char *msg = malloc(n);
    if (msg)
        snprintf(msg, n, "removed (applied immediately, no approval needed): %s"
                 " — these grants are gone now; request them again if you "
                 "find you still need them", gone ? gone : "(nothing)");
    free(gone);
    if (!msg) return strdup("error: out of memory");
    *receipt_out = msg;
    return NULL;
}

static char *validate_grants(sqlite3 *db, const char *changes) {
    if (!q1_true(db, "SELECT 1 WHERE json_type(?1,'$.grants')='object'", changes))
        return strdup("error: changes.grants must be an object");
    char *bad = q1_text(db,
        "SELECT key FROM json_each(?1,'$.grants')"
        " WHERE key NOT IN ('tools','hosts','read_paths','write_paths','secrets')"
        " LIMIT 1", changes);
    if (bad) {
        char *m = errf("error: unknown grants key '%s' (use tools, hosts, "
                       "read_paths, write_paths, secrets, remove)", bad);
        free(bad);
        return m;
    }
    for (size_t i = 0; i < GRANT_KIND_COUNT; i++) {
        char sql[256];
        snprintf(sql, sizeof(sql),
                 "SELECT 1 WHERE json_type(?1,'%s') IS NOT NULL"
                 " AND json_type(?1,'%s')!='array'",
                 GRANT_KINDS[i].path, GRANT_KINDS[i].path);
        char *t = q1_text(db, sql, changes);
        if (t) {
            free(t);
            return errf("error: grants.%s must be an array of strings",
                        GRANT_KINDS[i].key);
        }
        snprintf(sql, sizeof(sql),
                 "SELECT 1 FROM json_each(?1,'%s')"
                 " WHERE type!='text' OR atom='' LIMIT 1", GRANT_KINDS[i].path);
        t = q1_text(db, sql, changes);
        if (t) {
            free(t);
            return errf("error: grants.%s entries must be non-empty strings",
                        GRANT_KINDS[i].key);
        }
    }
    /* A secret grant names a secret this agent could actually be handed: a
     * stored agent-scope secret, or an environment secret the database knows
     * of through a host binding. A system secret (a provider key) is the
     * daemon's alone — no grant reaches it. Naming nothing would mint a grant
     * that silently arms itself the day someone stores a secret by that name. */
    char *sname = q1_text(db,
        "SELECT atom FROM json_each(?1,'$.grants.secrets') j"
        " WHERE EXISTS(SELECT 1 FROM secrets s WHERE s.name=j.atom AND s.scope='system')"
        "    OR NOT (EXISTS(SELECT 1 FROM secrets s WHERE s.name=j.atom)"
        "            OR EXISTS(SELECT 1 FROM secret_hosts h WHERE h.secret_name=j.atom))"
        " LIMIT 1", changes);
    if (sname) {
        char *m = errf("error: grants.secrets names '%s', which is not a secret an "
                       "agent can be given — check the name with the user, or have "
                       "them store it first (cclaw secret set)", sname);
        free(sname);
        return m;
    }
    char *relpath = q1_text(db,
        "SELECT atom FROM ("
        "  SELECT atom FROM json_each(?1,'$.grants.read_paths')"
        "  UNION ALL SELECT atom FROM json_each(?1,'$.grants.write_paths'))"
        " WHERE substr(atom,1,1)!='/' LIMIT 1", changes);
    if (relpath) {
        char *m = errf("error: path grant '%s' must be absolute (start with '/')",
                       relpath);
        free(relpath);
        return m;
    }
    /* cclaw.db is never reachable from inside the sandbox — it is the policy
     * store for the sandbox itself. Refuse here, at request
     * time, so the agent gets the reason; agent_config_grant refuses again at
     * insert as the structural backstop. */
    sqlite3_stmt *ps;
    if (sqlite3_prepare_v2(db,
            "SELECT 'read_path', atom FROM json_each(?1,'$.grants.read_paths')"
            " UNION ALL"
            " SELECT 'write_path', atom FROM json_each(?1,'$.grants.write_paths')",
            -1, &ps, NULL) != SQLITE_OK)
        return strdup("error: grant validation failed");
    sqlite3_bind_text(ps, 1, changes, -1, SQLITE_STATIC);
    char *err = NULL;
    while (!err && sqlite3_step(ps) == SQLITE_ROW) {
        const char *k = (const char *)sqlite3_column_text(ps, 0);
        const char *v = (const char *)sqlite3_column_text(ps, 1);
        if (k && v && grant_path_hits_db(db, k, v))
            err = errf("error: path grant '%s' covers cclaw.db — the database "
                       "is never reachable from a sandboxed tool, and no grant "
                       "can change that. Use db_query to inspect state.", v);
    }
    sqlite3_finalize(ps);
    return err;
}

static char *validate_config(sqlite3 *db, const char *changes) {
    if (!q1_true(db, "SELECT 1 WHERE json_type(?1,'$.config')='object'", changes))
        return strdup("error: changes.config must be an object of key:value strings");
    char *bad = q1_text(db,
        "SELECT key FROM json_each(?1,'$.config') WHERE type!='text' LIMIT 1",
        changes);
    if (bad) {
        char *m = errf("error: config value for '%s' must be a string", bad);
        free(bad);
        return m;
    }
    /* Every key must be registered (C registry or extension-registered row)
     * and not secret-flagged — config_set would refuse either at apply, so
     * fail now, at request time. */
    sqlite3_stmt *st;
    if (sqlite3_prepare_v2(db, "SELECT key FROM json_each(?1,'$.config')",
                           -1, &st, NULL) != SQLITE_OK)
        return strdup("error: config validation failed");
    sqlite3_bind_text(st, 1, changes, -1, SQLITE_STATIC);
    char *err = NULL;
    while (!err && sqlite3_step(st) == SQLITE_ROW) {
        const char *key = (const char *)sqlite3_column_text(st, 0);
        if (!key) continue;
        int known = config_default(key) != NULL, secret = 0;
        sqlite3_stmt *ck;
        if (sqlite3_prepare_v2(db,
                "SELECT default_value IS NOT NULL, COALESCE(secret,0)"
                " FROM config WHERE key=?1", -1, &ck, NULL) == SQLITE_OK) {
            sqlite3_bind_text(ck, 1, key, -1, SQLITE_STATIC);
            if (sqlite3_step(ck) == SQLITE_ROW) {
                known = known || sqlite3_column_int(ck, 0);
                secret = sqlite3_column_int(ck, 1);
            }
            sqlite3_finalize(ck);
        }
        if (!known)
            err = errf("error: unknown config key '%s' — use search_config "
                       "to list registered keys", key);
        else if (secret)
            err = errf("error: config key '%s' is secret — store it with "
                       "save_secret, not set_config", key);
    }
    sqlite3_finalize(st);
    return err;
}

/* A binding host is grants.hosts syntax (exact host, or a '.suffix' rule that
 * covers subdomains) with the shape actually checked: hostname characters
 * only, and — since a binding is a durable secret_hosts row a typo would
 * silently never match — no '*' and no bare TLD ('.com' would bind the
 * secret to half the internet). */
int binding_host_valid(const char *h) {
    if (!h || !h[0]) return 0;
    size_t len = strlen(h);
    if (len > 253) return 0;
    const char *body = h[0] == '.' ? h + 1 : h;
    if (!body[0] || !strchr(body, '.')) return 0;   /* bare TLD / single label */
    for (const char *p = body; *p; p++) {
        char c = *p;
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '.' || c == '-'))
            return 0;
    }
    return 1;
}

/* Validate $.secret_bindings — {SECRET_NAME: [hosts]}. The secret must
 * already exist agent-scoped (system secrets never interpolate, so a binding
 * for one is meaningless); hosts must be shaped per binding_host_valid;
 * the document is bounded so one park can't smuggle an unreviewable list. */
#define SECRET_BINDINGS_MAX 32

static char *validate_secret_bindings(sqlite3 *db, const char *changes) {
    if (!q1_true(db, "SELECT 1 WHERE json_type(?1,'$.secret_bindings')='object'",
                 changes))
        return strdup("error: changes.secret_bindings must be an object of "
                      "SECRET_NAME: [hostnames]");
    char *bad = q1_text(db,
        "SELECT key FROM json_each(?1,'$.secret_bindings')"
        " WHERE type!='array' LIMIT 1", changes);
    if (bad) {
        char *m = errf("error: secret_bindings.%s must be an array of hostnames", bad);
        free(bad);
        return m;
    }
    bad = q1_text(db,
        "SELECT s.key FROM json_each(?1,'$.secret_bindings') s, json_each(s.value) h"
        " WHERE h.type!='text' OR h.atom='' LIMIT 1", changes);
    if (bad) {
        char *m = errf("error: secret_bindings.%s entries must be non-empty "
                       "hostname strings", bad);
        free(bad);
        return m;
    }
    /* Secret must exist, agent-scoped — a binding request is not the place a
     * secret is born; save_secret first. */
    bad = q1_text(db,
        "SELECT s.key FROM json_each(?1,'$.secret_bindings') s"
        " WHERE NOT EXISTS(SELECT 1 FROM secrets"
        "   WHERE name=s.key AND scope='agent') LIMIT 1", changes);
    if (bad) {
        char *m = errf("error: secret_bindings names unknown secret '%s' — "
                       "store it with save_secret first", bad);
        free(bad);
        return m;
    }
    char *err = NULL;
    sqlite3_stmt *st;
    if (sqlite3_prepare_v2(db,
            "SELECT h.atom FROM json_each(?1,'$.secret_bindings') s,"
            " json_each(s.value) h", -1, &st, NULL) != SQLITE_OK)
        return strdup("error: secret_bindings validation failed");
    sqlite3_bind_text(st, 1, changes, -1, SQLITE_STATIC);
    int pairs = 0;
    while (!err && sqlite3_step(st) == SQLITE_ROW) {
        const char *h = (const char *)sqlite3_column_text(st, 0);
        if (h && !binding_host_valid(h))
            err = errf("error: secret_bindings host '%s' is not a valid "
                       "hostname or '.suffix' rule", h);
        else if (++pairs > SECRET_BINDINGS_MAX)
            err = strdup("error: too many secret_bindings pairs "
                         "(max 32 per document)");
    }
    sqlite3_finalize(st);
    return err;
}

static char *sql_text2(sqlite3 *db, const char *sql, const char *b[2]) {
    sqlite3_stmt *st;
    char *out = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK) return NULL;
    sqlite3_bind_text(st, 1, b[0], -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 2, b[1], -1, SQLITE_STATIC);
    if (sqlite3_step(st) == SQLITE_ROW && sqlite3_column_text(st, 0))
        out = strdup((const char *)sqlite3_column_text(st, 0));
    sqlite3_finalize(st);
    return out;
}

/* True when this credential name resolves to something: env var or a
 * system-scope secret. Mirrors llm_proc's provider_key_available (existence
 * only, no decrypt) — that is the runtime test this validation front-runs. */
static int key_name_resolves(sqlite3 *db, const char *name) {
    if (!name || !name[0]) return 1;         /* keyless provider — nothing to find */
    const char *v = getenv(name);
    if (v && v[0]) return 1;
    return q1_true(db, "SELECT 1 FROM secrets WHERE name=?1 AND scope='system'",
                   name);
}

/* A secret the asking agent captured for this purpose: agent scope, granted
 * to that agent, bound to no host. Approving the provider document turns it
 * into the provider's key (request_config_changes_apply). A secret that is
 * bound somewhere is in use as a tool credential, and a provider document may
 * not carry it off to a new address. */
static int key_name_promotable(sqlite3 *db, const char *name, const char *agent) {
    if (!name || !name[0] || !agent) return 0;
    const char *b[] = { name, agent };
    char *r = sql_text2(db,
        "SELECT 1 FROM secrets s WHERE s.name=?1 AND s.scope='agent'"
        " AND EXISTS(SELECT 1 FROM grants g WHERE g.agent_name=?2"
        "   AND g.kind='secret' AND g.value=s.name"
        "   AND (g.expires_at IS NULL OR g.expires_at > unixepoch()))"
        " AND NOT EXISTS(SELECT 1 FROM secret_hosts h WHERE h.secret_name=s.name)", b);
    int ok = r != NULL;
    free(r);
    return ok;
}

/* Suggestion for a model reference that isn't a registered id: the canonical
 * id of a registered model whose bare name matches. NULL when there is none
 * (or when several providers carry the name — then no single "did you mean").
 * Bare names stopped resolving at schema v44; the teaching error is the only
 * thing standing between the agent and a silent mis-route. */
static char *model_id_suggestion(sqlite3 *db, const char *bare) {
    sqlite3_stmt *st;
    if (sqlite3_prepare_v2(db,
            "SELECT id FROM models WHERE model=?1"
            " ORDER BY id LIMIT 1", -1, &st, NULL) != SQLITE_OK)
        return NULL;
    sqlite3_bind_text(st, 1, bare, -1, SQLITE_STATIC);
    char *out = NULL;
    if (sqlite3_step(st) == SQLITE_ROW) {
        const char *v = (const char *)sqlite3_column_text(st, 0);
        if (v) out = strdup(v);
    }
    sqlite3_finalize(st);
    return out;
}

/* "unknown model 'x'" error, with a did-you-mean when a bare name was used
 * for a model that IS registered under a canonical id. */
static char *unknown_model_err(sqlite3 *db, const char *ref) {
    char *sugg = model_id_suggestion(db, ref);
    char buf[512];
    if (sugg)
        snprintf(buf, sizeof(buf),
                 "error: '%s' is a bare model name — models are referenced by "
                 "their canonical id. Did you mean '%s'?", ref, sugg);
    else
        snprintf(buf, sizeof(buf),
                 "error: unknown model '%s' — use a registered model id (see "
                 "search_config), or register it in this document's models "
                 "section ({id:'%s@<provider>'})", ref, ref);
    free(sugg);
    return strdup(buf);
}

/* Normalized model id of one agent.models entry: the entry itself when it is
 * a bare string, $.id when it is an {id, effort} object. A is the json_each
 * alias prefix ("a." or "" for the bare table). */
#define AM_ENTRY_ID(A) \
    "CASE WHEN " A "type='text' THEN " A "atom" \
    " ELSE json_extract(" A "value,'$.id') END"

/* Validate $.agent — self-scoped settings on the calling agent's own row.
 * Whitelisted keys only; model references must be a canonical models.id (no
 * bare names — see model-id migration, schema v44), either already registered
 * or registered by this same document's models section. canon_models is that
 * section's canonical JSON array, or NULL. */
static char *validate_agent(sqlite3 *db, const char *changes,
                            const char *canon_models) {
    if (!q1_true(db, "SELECT 1 WHERE json_type(?1,'$.agent')='object'", changes))
        return strdup("error: changes.agent must be an object");
    char *bad = q1_text(db,
        "SELECT key FROM json_each(?1,'$.agent')"
        " WHERE key NOT IN ('models','max_iterations','shell_timeout') LIMIT 1",
        changes);
    if (bad) {
        char *m = errf("error: unknown agent key '%s' (use models, "
                       "max_iterations, shell_timeout)", bad);
        free(bad);
        return m;
    }
    /* models: the full replacement routing order — non-empty, dupe-free.
     * Each entry is a bare canonical id string, or {id, effort} where effort
     * is the reasoning level for that model (AM_ENTRY_ID normalizes both). */
    if (q1_true(db, "SELECT 1 WHERE json_extract(?1,'$.agent.models') IS NOT NULL"
                    " AND json_type(?1,'$.agent.models')!='array'", changes))
        return strdup("error: agent.models must be a JSON array of canonical "
                      "model ids (or {id,effort} objects), in routing order "
                      "(first = primary)");
    if (q1_true(db, "SELECT 1 WHERE json_type(?1,'$.agent.models')='array'"
                    " AND json_array_length(?1,'$.agent.models')=0", changes))
        return strdup("error: agent.models must not be empty — an agent with "
                      "no routing list cannot serve a single request");
    if (q1_true(db, "SELECT 1 FROM json_each(?1,'$.agent.models')"
                    " WHERE type NOT IN ('text','object')", changes))
        return strdup("error: each agent.models entry must be a canonical "
                      "model id string or an {id, effort} object");
    bad = q1_text(db,
        "SELECT k.key FROM json_each(?1,'$.agent.models') e, json_each(e.value) k"
        " WHERE e.type='object'"
        "   AND k.key NOT IN ('id','effort','trim_threshold','prune_target',"
        "                     'cache_lifetime','reasoning_display') LIMIT 1",
        changes);
    if (bad) {
        char *m = errf("error: unknown agent.models key '%s' (use id, effort, "
                       "trim_threshold, prune_target, cache_lifetime, "
                       "reasoning_display)", bad);
        free(bad);
        return m;
    }
    /* The trim numbers (tokens) are checked here so the agent hears why; the
     * schema refuses the same things on every other write path. */
    bad = q1_text(db,
        "SELECT k.key FROM json_each(?1,'$.agent.models') e, json_each(e.value) k"
        " WHERE e.type='object'"
        "   AND k.key IN ('trim_threshold','prune_target','cache_lifetime')"
        "   AND (k.type <> 'integer' OR k.value < 1) LIMIT 1", changes);
    if (bad) {
        char *m = errf(strcmp(bad, "cache_lifetime") == 0
                       ? "error: agent.models %s must be a positive integer "
                         "(seconds), or omitted for the default"
                       : "error: agent.models %s must be a positive integer "
                         "(tokens), or omitted for the default", bad);
        free(bad);
        return m;
    }
    if (q1_true(db, "SELECT 1 FROM json_each(?1,'$.agent.models') e"
                    " WHERE e.type='object'"
                    "   AND json_extract(e.value,'$.prune_target') >="
                    "       json_extract(e.value,'$.trim_threshold')", changes))
        return strdup("error: agent.models prune_target must be below its "
                      "trim_threshold — the trim cuts the session down to it");
    /* The same against an empty threshold, which is half the model's window:
     * the schema cannot see that default, so the explorer's models_set and
     * this path refuse it in the same words. The window is this document's
     * models entry's, else the registered model's, else the global default. */
    sqlite3_stmt *pt;
    if (sqlite3_prepare_v2(db,
            "SELECT id, target, threshold FROM ("
            " SELECT json_extract(e.value,'$.id') AS id,"
            "        json_extract(e.value,'$.prune_target') AS target,"
            "        COALESCE((SELECT json_extract(d.value,'$.context_window')"
            "                    FROM json_each(COALESCE(?2,'[]')) d"
            "                   WHERE json_extract(d.value,'$.id')=json_extract(e.value,'$.id')),"
            "                 (SELECT m.context_window FROM models m"
            "                   WHERE m.id=json_extract(e.value,'$.id')), ?3) / 2 AS threshold"
            "   FROM json_each(?1,'$.agent.models') e"
            "  WHERE e.type='object' AND json_extract(e.value,'$.prune_target') IS NOT NULL"
            "    AND json_extract(e.value,'$.trim_threshold') IS NULL)"
            " WHERE target >= threshold LIMIT 1", -1, &pt, NULL) == SQLITE_OK) {
        sqlite3_bind_text(pt, 1, changes, -1, SQLITE_STATIC);
        if (canon_models) sqlite3_bind_text(pt, 2, canon_models, -1, SQLITE_STATIC);
        sqlite3_bind_int(pt, 3, config_get_int(db, "context_window"));
        char *m = NULL;
        if (sqlite3_step(pt) == SQLITE_ROW) {
            const char *id = (const char *)sqlite3_column_text(pt, 0);
            size_t n = (id ? strlen(id) : 0) + 256;
            if ((m = malloc(n)) != NULL)
                snprintf(m, n, "error: The prune target for %s (%lld tokens) must be below"
                         " its trim threshold, which is empty and so half the model's"
                         " window (%lld tokens). Lower the target, or set a threshold"
                         " above it.", id ? id : "?",
                         (long long)sqlite3_column_int64(pt, 1),
                         (long long)sqlite3_column_int64(pt, 2));
        }
        sqlite3_finalize(pt);
        if (m) return m;
    }
    /* The schema refuses the same on apply, for a model this document
     * registers; said here for the ones that exist. */
    bad = q1_text(db,
        "SELECT m.id FROM json_each(?1,'$.agent.models') e"
        " JOIN models m ON m.id = json_extract(e.value,'$.id')"
        " JOIN providers p ON p.name = m.provider_name"
        " WHERE e.type='object' AND p.endpoint_type='anthropic'"
        "   AND json_extract(e.value,'$.cache_lifetime') NOT IN (300, 3600) LIMIT 1",
        changes);
    if (bad) {
        char *m = errf("error: agent.models %s is an Anthropic model: its "
                       "cache_lifetime is 300 (the 5-minute cache) or 3600 (the "
                       "1-hour cache, the default)", bad);
        free(bad);
        return m;
    }
    if (q1_true(db, "SELECT 1 FROM json_each(?1,'$.agent.models') e, json_each(e.value) k"
                    " WHERE e.type='object' AND k.key='reasoning_display'"
                    "   AND (k.type <> 'text' OR k.atom NOT IN ('summary','none'))",
                changes))
        return strdup("error: agent.models reasoning_display is 'summary' (keep "
                      "a readable summary of the model's reasoning, the default) "
                      "or 'none'");
    bad = q1_text(db,
        "SELECT json_extract(e.value,'$.effort')"
        " FROM json_each(?1,'$.agent.models') e"
        " WHERE e.type='object' AND json_extract(e.value,'$.effort') IS NOT NULL"
        "   AND json_extract(e.value,'$.effort') NOT IN"
        "       ('off','minimal','low','medium','high') LIMIT 1", changes);
    if (bad) {
        char *m = errf("error: agent.models effort '%s' must be one of "
                       "off, minimal, low, medium, high", bad);
        free(bad);
        return m;
    }
    /* COALESCE: a missing id must not vanish from COUNT(DISTINCT) — it would
     * read as a duplicate here instead of reaching the id check below. */
    if (q1_true(db, "SELECT 1 FROM (SELECT COUNT(*) c, COUNT(DISTINCT "
                    "COALESCE(" AM_ENTRY_ID("") ",'')) d"
                    " FROM json_each(?1,'$.agent.models')) WHERE c!=d", changes))
        return strdup("error: agent.models contains a duplicate entry");
    bad = q1_text(db,
        "SELECT key FROM json_each(?1,'$.agent')"
        " WHERE key IN ('max_iterations','shell_timeout')"
        " AND (type!='integer' OR CAST(atom AS INTEGER) < 1) LIMIT 1", changes);
    if (bad) {
        char *m = errf("error: agent.%s must be a positive integer", bad);
        free(bad);
        return m;
    }
    /* Canonical-id only: models.id, or an id this document's models section
     * registers. The '[]' fallback keeps json_each valid when the document
     * carries no models section. */
    sqlite3_stmt *st;
    if (sqlite3_prepare_v2(db,
            /* The outer row must be aliased: an unqualified 'atom' inside the
             * json_each(?2) subquery would bind to that table's own column. */
            "SELECT " AM_ENTRY_ID("a.") " FROM json_each(?1,'$.agent.models') a"
            " WHERE COALESCE(" AM_ENTRY_ID("a.") ",'')=''"
            "    OR (NOT EXISTS(SELECT 1 FROM models m"
            "                   WHERE m.id=" AM_ENTRY_ID("a.") ")"
            "        AND NOT EXISTS(SELECT 1 FROM json_each(?2) j"
            "                       WHERE json_extract(j.value,'$.id')="
            AM_ENTRY_ID("a.") "))"
            " LIMIT 1", -1, &st, NULL) != SQLITE_OK)
        return strdup("error: agent validation failed");
    sqlite3_bind_text(st, 1, changes, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 2, canon_models ? canon_models : "[]", -1,
                      SQLITE_STATIC);
    char *err = NULL;
    if (sqlite3_step(st) == SQLITE_ROW) {
        const char *v = (const char *)sqlite3_column_text(st, 0);
        err = v && v[0] ? unknown_model_err(db, v)
                        : strdup("error: agent model must be a non-empty "
                                 "canonical model id");
    }
    sqlite3_finalize(st);
    return err;
}

/* ── $.models — the model catalog surface (2A) ───────────────────────────
 * Parallel to and independent of $.provider: a provider is transport, a model
 * is what actually answers. Registration requires the provider to exist
 * already (or to be defined by this same document) — the inverse of the old
 * "register a model by re-submitting a whole provider doc" trap that knocked
 * prod off its gateway (A1/A7).
 *
 * Canonical form written into *canon_out: every entry gains explicit
 * 'provider' and 'model' fields, so the apply is pure SQL and the approval
 * card can name what is being registered without re-parsing an id. */
static const char *MODEL_KEYS_SQL =
    "('id','context_window','max_output_tokens','capabilities','status')";

/* Split a canonical id at its LAST '@' — model names carry '/' and ':' but a
 * provider name never carries '@'. Returns 0 and fills the halves, or -1. */
static int model_id_split(const char *id, char **model_out, char **prov_out) {
    const char *at = id ? strrchr(id, '@') : NULL;
    if (!at || at == id || !at[1]) return -1;
    size_t mlen = (size_t)(at - id);
    char *m = malloc(mlen + 1);
    char *p = strdup(at + 1);
    if (!m || !p) { free(m); free(p); return -1; }
    memcpy(m, id, mlen);
    m[mlen] = '\0';
    *model_out = m;
    *prov_out = p;
    return 0;
}

/* Shape checks that SQL expresses better than C: one query per rule. */
static char *validate_models_shape(sqlite3 *db, const char *changes) {
    if (!q1_true(db, "SELECT 1 WHERE json_type(?1,'$.models')='array'", changes))
        return strdup("error: changes.models must be an array of model objects "
                      "({id:'model@provider', context_window?, "
                      "max_output_tokens?, capabilities?, status?})");
    if (q1_true(db, "SELECT 1 FROM json_each(?1,'$.models')"
                    " WHERE type!='object' LIMIT 1", changes))
        return strdup("error: each changes.models entry must be an object");
    char sql[512];
    snprintf(sql, sizeof(sql),
             "SELECT k.key FROM json_each(?1,'$.models') m, json_each(m.value) k"
             " WHERE k.key NOT IN %s LIMIT 1", MODEL_KEYS_SQL);
    char *bad = q1_text(db, sql, changes);
    if (bad) {
        char *e = errf("error: unknown models key '%s' (use id, context_window, "
                       "max_output_tokens, capabilities, status)", bad);
        free(bad);
        return e;
    }
    bad = q1_text(db,
        "SELECT k.key FROM json_each(?1,'$.models') m, json_each(m.value) k"
        " WHERE k.key IN ('context_window','max_output_tokens')"
        " AND (k.type!='integer' OR CAST(k.atom AS INTEGER) < 0) LIMIT 1", changes);
    if (bad) {
        char *e = errf("error: models.%s must be a non-negative integer", bad);
        free(bad);
        return e;
    }
    if (q1_true(db,
            "SELECT 1 FROM json_each(?1,'$.models') m"
            " WHERE json_type(m.value,'$.capabilities') IS NOT NULL"
            "   AND json_type(m.value,'$.capabilities')!='array' LIMIT 1", changes))
        return strdup("error: models.capabilities must be an array of strings "
                      "(e.g. [\"text\",\"image\",\"audio\"])");
    if (q1_true(db,
            "SELECT 1 FROM json_each(?1,'$.models') m,"
            "            json_each(m.value,'$.capabilities') c"
            " WHERE c.type!='text' OR c.atom='' LIMIT 1", changes))
        return strdup("error: models.capabilities entries must be non-empty "
                      "strings");
    bad = q1_text(db,
        "SELECT json_extract(value,'$.status') FROM json_each(?1,'$.models')"
        " WHERE json_extract(value,'$.status') IS NOT NULL"
        "   AND json_extract(value,'$.status') NOT IN ('healthy','disabled')"
        " LIMIT 1", changes);
    if (bad) {
        char *e = errf("error: models.status '%s' must be 'healthy' or "
                       "'disabled'", bad);
        free(bad);
        return e;
    }
    /* Two entries for one id would apply in arbitrary order — the approver
     * could not tell which one wins. */
    if (q1_true(db,
            "SELECT 1 FROM json_each(?1,'$.models')"
            " GROUP BY json_extract(value,'$.id') HAVING COUNT(*) > 1 LIMIT 1",
            changes))
        return strdup("error: changes.models lists the same model id twice");
    return NULL;
}

/* Append one canonicalized entry (provider/model filled in) to *canon. */
static int models_canon_append(sqlite3 *db, char **canon, const char *entry,
                               const char *model, const char *prov) {
    sqlite3_stmt *st;
    if (sqlite3_prepare_v2(db,
            "SELECT json_insert(?1,'$[#]',"
            "  json_patch(json(?2), json_object('model',?3,'provider',?4)))",
            -1, &st, NULL) != SQLITE_OK)
        return -1;
    sqlite3_bind_text(st, 1, *canon, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 2, entry, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 3, model, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 4, prov, -1, SQLITE_STATIC);
    char *next = NULL;
    if (sqlite3_step(st) == SQLITE_ROW) {
        const char *v = (const char *)sqlite3_column_text(st, 0);
        if (v) next = strdup(v);
    }
    sqlite3_finalize(st);
    if (!next) return -1;
    free(*canon);
    *canon = next;
    return 0;
}

/* canon_provider is the $.provider section's canonical JSON (or NULL): a
 * document may define a provider and register models on it at once. */
static char *validate_models(sqlite3 *db, const char *changes,
                             const char *canon_provider, char **canon_out) {
    *canon_out = NULL;
    char *err = validate_models_shape(db, changes);
    if (err) return err;

    char *doc_prov = canon_provider
        ? q1_text(db, "SELECT json_extract(?1,'$.provider')", canon_provider)
        : NULL;
    char *canon = strdup("[]");
    if (!canon) { free(doc_prov); return strdup("error: out of memory"); }

    sqlite3_stmt *st;
    if (sqlite3_prepare_v2(db,
            "SELECT json_extract(value,'$.id'), value"
            " FROM json_each(?1,'$.models')", -1, &st, NULL) != SQLITE_OK) {
        free(canon); free(doc_prov);
        return strdup("error: models validation failed");
    }
    sqlite3_bind_text(st, 1, changes, -1, SQLITE_STATIC);
    int rows = 0;
    while (!err && sqlite3_step(st) == SQLITE_ROW) {
        const char *id = (const char *)sqlite3_column_text(st, 0);
        const char *entry = (const char *)sqlite3_column_text(st, 1);
        rows++;
        if (!id || !id[0] || !entry) {
            err = strdup("error: each changes.models entry needs a non-empty "
                         "'id' (the canonical 'model@provider' id)");
            break;
        }
        /* An id already in the catalog is an update — its provider/model are
         * whatever the row says, seeded ids included (they predate the
         * 'model@provider' convention). */
        char *cur_model = q1_text(db, "SELECT model FROM models WHERE id=?1", id);
        char *cur_prov = NULL;
        if (cur_model)
            cur_prov = q1_text(db, "SELECT provider_name FROM models WHERE id=?1", id);
        if (cur_model && cur_prov) {
            if (models_canon_append(db, &canon, entry, cur_model, cur_prov) != 0)
                err = strdup("error: failed to build models JSON");
            free(cur_model); free(cur_prov);
            continue;
        }
        free(cur_model); free(cur_prov);

        char *nm = NULL, *np = NULL;
        if (model_id_split(id, &nm, &np) != 0) {
            char *sugg = model_id_suggestion(db, id);
            if (sugg) {
                char buf[512];
                snprintf(buf, sizeof(buf),
                         "error: '%s' is a bare model name — models are "
                         "registered and referenced by canonical id. It is "
                         "already registered as '%s'.", id, sugg);
                err = strdup(buf);
                free(sugg);
            } else {
                err = errf("error: model id '%s' must be canonical "
                           "'model@provider' (the provider must already be "
                           "registered — see search_config)", id);
            }
            break;
        }
        /* The inversion: a model is registered ON a provider, never the other
         * way round. */
        int prov_ok = q1_true(db, "SELECT 1 FROM providers WHERE name=?1", np)
                   || (doc_prov && strcmp(doc_prov, np) == 0);
        char *pk = prov_ok ? q1_text(db,
            "SELECT api_key_env FROM providers WHERE name=?1", np) : NULL;
        if (!prov_ok) {
            err = errf("error: provider '%s' is not registered — define it "
                       "first (changes.provider: {provider, base_url, "
                       "api_key_env}), then register models on it", np);
        } else if (pk && !(doc_prov && strcmp(doc_prov, np) == 0) &&
                   !key_name_resolves(db, pk)) {
            /* (A provider this same document defines had its key checked by
             * validate_provider, which also accepts a captured secret.) */
            /* Registering onto a provider whose key is missing produces a row
             * routing will skip in silence — say so now, not never. */
            err = errf("error: provider's key '%s' does not exist. Capture "
                       "it with save_secret, then send the provider section "
                       "(api_key_env) in the same document as these models; "
                       "otherwise the model registers into a provider routing "
                       "will skip", pk);
        } else if (models_canon_append(db, &canon, entry, nm, np) != 0) {
            err = strdup("error: failed to build models JSON");
        }
        free(pk); free(nm); free(np);
    }
    sqlite3_finalize(st);
    free(doc_prov);
    if (!err && rows == 0)
        err = strdup("error: changes.models is empty — nothing to register");
    if (err) { free(canon); return err; }
    *canon_out = canon;
    return NULL;
}

/* First route under routes_path already owned by a different agent:
 * 1 (conflict, *atom_out = offending route if requested), 0 (none),
 * -1 (query failed). Shared by eager validation and the park→apply
 * re-check — routes are first-come, an agent must not capture another
 * agent's chat, and a capture between park and apply fails the apply. */
static int route_owned_elsewhere(sqlite3 *db, const char *json,
                                 const char *routes_path, const char *agent,
                                 char **atom_out) {
    if (atom_out) *atom_out = NULL;
    sqlite3_stmt *st;
    if (sqlite3_prepare_v2(db,
            "SELECT atom FROM json_each(?1,?3) j"
            " WHERE EXISTS(SELECT 1 FROM channel_chats c"
            "   JOIN sessions s ON s.id = c.session_id"
            "   WHERE c.channel_name = substr(j.atom,1,instr(j.atom,':')-1)"
            "     AND c.chat_id      = substr(j.atom,instr(j.atom,':')+1)"
            "     AND s.agent_name != ?2) LIMIT 1",
            -1, &st, NULL) != SQLITE_OK)
        return -1;
    sqlite3_bind_text(st, 1, json, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 2, agent, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 3, routes_path, -1, SQLITE_STATIC);
    int hit = 0;
    if (sqlite3_step(st) == SQLITE_ROW) {
        hit = 1;
        if (atom_out) {
            const char *v = (const char *)sqlite3_column_text(st, 0);
            if (v) *atom_out = strdup(v);
        }
    }
    sqlite3_finalize(st);
    return hit;
}

/* Validate $.routes — 'channel:chat_id' strings. The channel must exist,
 * the chat_id must be literal (wildcard routes are operator-only), and a
 * route already owned by another agent is refused. */
static char *validate_routes(sqlite3 *db, const char *changes,
                             const char *agent_name) {
    if (!q1_true(db, "SELECT 1 WHERE json_type(?1,'$.routes')='array'", changes))
        return strdup("error: changes.routes must be an array of "
                      "'channel:chat_id' strings");
    /* COALESCE: an object, array or null has no atom, and a NULL result here
     * would read as "no bad route" and park it. */
    char *bad = q1_text(db,
        "SELECT COALESCE(atom, value, 'null') FROM json_each(?1,'$.routes')"
        " WHERE type!='text' OR instr(atom,':') < 2"
        "    OR substr(atom, instr(atom,':')+1) = '' LIMIT 1", changes);
    if (bad) {
        char *m = errf("error: route '%s' must be 'channel:chat_id'", bad);
        free(bad);
        return m;
    }
    bad = q1_text(db,
        "SELECT atom FROM json_each(?1,'$.routes')"
        " WHERE substr(atom, instr(atom,':')+1) = '*' LIMIT 1", changes);
    if (bad) {
        free(bad);
        return strdup("error: there are no wildcard routes — a channel-wide "
                      "default is operator config (channels.default_agent); "
                      "request a specific chat_id");
    }
    bad = q1_text(db,
        "SELECT atom FROM json_each(?1,'$.routes')"
        " WHERE NOT EXISTS(SELECT 1 FROM channels"
        "                  WHERE name = substr(atom,1,instr(atom,':')-1))"
        " LIMIT 1", changes);
    if (bad) {
        char *m = errf("error: route '%s' names an unknown channel", bad);
        free(bad);
        return m;
    }
    char *atom = NULL;
    int owned = route_owned_elsewhere(db, changes, "$.routes", agent_name, &atom);
    if (owned < 0)
        return strdup("error: route validation failed");
    if (owned) {
        char *m = errf("error: route '%s' is already owned by another agent",
                       atom ? atom : "?");
        free(atom);
        return m;
    }
    return NULL;
}

/* Validate $.provider and build its canonical JSON (defaults filled) into
 * *canon_out. Returns a heap error string or NULL.
 *
 * The provider document is TRANSPORT only — endpoint plus the name of the
 * secret that pays for it. Models are registered through $.models (2A); a
 * 'model' key here used to be the only way to register one, and the
 * masquerade is exactly what took prod's gateway down (A1). */
static char *validate_provider(sqlite3 *db, const char *changes,
                               const char *agent, char **canon_out) {
    *canon_out = NULL;
    if (!q1_true(db, "SELECT 1 WHERE json_type(?1,'$.provider')='object'", changes))
        return strdup("error: changes.provider must be an object");
    if (q1_true(db, "SELECT 1 WHERE json_type(?1,'$.provider.model') IS NOT NULL",
                changes))
        return strdup("error: provider.model is gone — a provider is transport "
                      "(base_url + api_key_env). Register the model in the "
                      "'models' section instead: "
                      "models:[{id:'<model>@<provider>'}]");
    char *bad = q1_text(db,
        "SELECT key FROM json_each(?1,'$.provider')"
        " WHERE key NOT IN ('provider','base_url','api_key_env') LIMIT 1",
        changes);
    if (bad) {
        char *m = errf("error: unknown provider key '%s' (use provider, "
                       "base_url, api_key_env)", bad);
        free(bad);
        return m;
    }
    char *pj = tool_args_json(db, changes, "provider");
    if (!pj) return strdup("error: changes.provider must be an object");
    char *prov = tool_args_str(db, pj, "provider");
    char *base_url = tool_args_str(db, pj, "base_url");
    char *key_env = tool_args_str(db, pj, "api_key_env");
    free(pj);
    char *err = NULL;
    const char *url_val = NULL, *env_val = NULL;
    char env_buf[96];
    char *db_url = NULL, *db_key_env = NULL;
    int row_exists = 0;

    if (!prov || !prov[0]) {
        err = strdup("error: provider.provider (the name) is required");
        goto out;
    }
    /* Known-provider defaults come from the providers table (seeded rows
     * included) — the DB is the one home for provider shape, not a C array. */
    row_exists = q1_true(db, "SELECT 1 FROM providers WHERE name=?1", prov);
    db_url = q1_text(db,
        "SELECT base_url FROM providers WHERE name=?1 AND base_url!=''", prov);
    /* Empty string is a real, deliberate value here (a keyless local gateway),
     * so this read must not filter it out — see A7. */
    db_key_env = q1_text(db, "SELECT api_key_env FROM providers WHERE name=?1",
                         prov);
    if (!db_url && (!base_url || !base_url[0])) {
        err = strdup("error: 'base_url' required for unknown providers");
        goto out;
    }
    url_val = (base_url && base_url[0]) ? base_url : db_url;
    if (strncmp(url_val, "https://", 8) != 0 && strncmp(url_val, "http://", 7) != 0) {
        err = strdup("error: base_url must start with http:// or https://");
        goto out;
    }
    /* api_key_env is a secret NAME, never key material. Default derives
     * <PROVIDER>_API_KEY so config_load's env → kv fallback resolves it. */
    if (key_env && !key_env[0]) {
        /* Explicit "" is the way to say "this endpoint needs no credential" —
         * distinct from absent, which means "leave it as it is". */
        env_val = "";
    } else if (key_env && key_env[0]) {
        int ok = (key_env[0] >= 'A' && key_env[0] <= 'Z');
        for (const char *c = key_env; ok && *c; c++)
            ok = (*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9') || *c == '_';
        if (!ok) {
            err = strdup("error: api_key_env must match [A-Z][A-Z0-9_]* — it is "
                         "the secret's NAME, not the key value");
            goto out;
        }
        env_val = key_env;
    } else if (row_exists) {
        /* A7: an existing row's credential name is preserved verbatim — the
         * empty string included. A deliberately keyless provider that gets a
         * derived <PROVIDER>_API_KEY back has every one of its models silently
         * dropped from routing at the next request (A8). Absent means "leave
         * it alone", never "guess it again". */
        env_val = db_key_env ? db_key_env : "";
    } else {
        size_t en = 0;
        for (const char *c = prov; *c && en < sizeof(env_buf) - 12; c++)
            env_buf[en++] = (*c >= 'a' && *c <= 'z') ? (char)(*c - 32)
                          : ((*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9')) ? *c : '_';
        memcpy(env_buf + en, "_API_KEY", 9);
        env_val = env_buf;
    }
    /* Config-time key check (A8's prevention half): at request time the agent
     * can still fix this. At request time the alternative is a routing layer
     * that drops the model with a debug line nobody reads. */
    if (!key_name_resolves(db, env_val) && !key_name_promotable(db, env_val, agent)) {
        if (q1_true(db, "SELECT 1 FROM secrets WHERE name=?1 AND scope='agent'", env_val))
            err = errf("error: secret '%s' cannot become a provider key: it must "
                       "be granted to you and bound to no host. A secret in use "
                       "as a tool credential stays one; capture the provider's "
                       "key under its own name with save_secret.", env_val);
        else
            err = errf("error: no key named '%s' exists. Capture it under that "
                       "name with save_secret on the call that reads it (the "
                       "value never enters your context), then request the "
                       "provider: approval makes it the provider's key. The "
                       "operator can also store it with `cclaw secret set` or "
                       "in the environment. A provider whose key cannot be "
                       "resolved has all its models skipped at request time. "
                       "(A provider that genuinely needs no key: pass "
                       "api_key_env:\"\".)", env_val);
        goto out;
    }
    {
        sqlite3_stmt *st;
        if (sqlite3_prepare_v2(db,
                "SELECT json_object('provider',?1,'base_url',?2,"
                "'api_key_env',?3)", -1, &st, NULL) != SQLITE_OK) {
            err = strdup("error: failed to build provider JSON");
            goto out;
        }
        sqlite3_bind_text(st, 1, prov, -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 2, url_val, -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 3, env_val, -1, SQLITE_STATIC);
        if (sqlite3_step(st) == SQLITE_ROW) {
            const char *v = (const char *)sqlite3_column_text(st, 0);
            if (v) *canon_out = strdup(v);
        }
        sqlite3_finalize(st);
        if (!*canon_out) err = strdup("error: failed to build provider JSON");
    }
out:
    free(prov); free(base_url); free(key_env);
    free(db_url); free(db_key_env);
    return err;
}

/* Validate the whole document; on success *canon_out is the canonical
 * changes JSON (grants/config/agent/routes passed through, provider
 * defaults filled). agent_name is the calling agent (route ownership). */
static char *validate_changes(sqlite3 *db, const char *changes,
                              const char *agent_name, char **canon_out) {
    *canon_out = NULL;
    if (!changes || !q1_true(db, "SELECT 1 WHERE json_type(?1)='object'", changes))
        return strdup("error: 'changes' must be a JSON object (see the tool schema)");
    char *bad = q1_text(db,
        "SELECT key FROM json_each(?1)"
        " WHERE key NOT IN ('grants','config','provider','models','agent',"
        "                   'routes','secret_bindings')"
        " LIMIT 1", changes);
    if (bad) {
        char *m = errf("error: unknown changes section '%s' (use grants, "
                       "agent, routes, config, provider, models, "
                       "secret_bindings)", bad);
        free(bad);
        return m;
    }
    char *grants = NULL, *config = NULL, *provider = NULL, *models = NULL;
    char *agent = NULL, *routes = NULL, *bindings = NULL, *err = NULL;
    int has_grants = q1_true(db,
        "SELECT 1 WHERE json_type(?1,'$.grants') IS NOT NULL", changes);
    int has_config = q1_true(db,
        "SELECT 1 WHERE json_type(?1,'$.config') IS NOT NULL", changes);
    int has_provider = q1_true(db,
        "SELECT 1 WHERE json_type(?1,'$.provider') IS NOT NULL", changes);
    int has_models = q1_true(db,
        "SELECT 1 WHERE json_type(?1,'$.models') IS NOT NULL", changes);
    int has_agent = q1_true(db,
        "SELECT 1 WHERE json_type(?1,'$.agent') IS NOT NULL", changes);
    int has_routes = q1_true(db,
        "SELECT 1 WHERE json_type(?1,'$.routes') IS NOT NULL", changes);
    int has_bindings = q1_true(db,
        "SELECT 1 WHERE json_type(?1,'$.secret_bindings') IS NOT NULL", changes);

    if (has_grants && (err = validate_grants(db, changes))) goto out;
    if (has_config && (err = validate_config(db, changes))) goto out;
    if (has_bindings && (err = validate_secret_bindings(db, changes))) goto out;
    /* Order is the dependency chain of one document: a provider carries the
     * models registered on it, and the agent may adopt a model this same
     * document registers. */
    if (has_provider && (err = validate_provider(db, changes, agent_name, &provider))) goto out;
    /* A provider key is the daemon's and goes only to the provider's own
     * address, so it takes no host binding. A document that binds the secret
     * it also names as the key would leave it a tool credential. */
    if (has_provider && has_bindings && provider) {
        const char *b[] = { changes, provider };
        char *dup = sql_text2(db,
            "SELECT s.key FROM json_each(?1,'$.secret_bindings') s"
            " WHERE s.key = json_extract(?2,'$.api_key_env') LIMIT 1", b);
        if (dup) {
            err = errf("error: '%s' is this provider's key, so it takes no "
                       "secret_bindings entry: the daemon sends it only to the "
                       "provider's own address. Remove it from secret_bindings "
                       "and send the document again.", dup);
            free(dup);
            goto out;
        }
    }
    if (has_models && (err = validate_models(db, changes, provider, &models))) goto out;
    if (has_agent && (err = validate_agent(db, changes, models))) goto out;
    if (has_routes && (err = validate_routes(db, changes, agent_name))) goto out;

    /* Reject a document with nothing to apply (all sections absent/empty):
     * parking a no-op approval would only confuse the approver. */
    {
        char *n = q1_text(db,
            "SELECT (SELECT COALESCE(SUM(json_array_length(g.value)),0)"
            "          FROM json_each(?1,'$.grants') g)"
            "     + (SELECT COUNT(*) FROM json_each(?1,'$.config'))"
            "     + (SELECT COUNT(*) FROM json_each(?1,'$.agent'))"
            "     + (SELECT COALESCE(SUM(json_array_length(s.value)),0)"
            "          FROM json_each(?1,'$.secret_bindings') s)"
            "     + COALESCE(json_array_length(?1,'$.routes'),0)", changes);
        long total = n ? atol(n) : 0;
        free(n);
        if (total == 0 && !has_provider && !has_models) {
            err = strdup("error: changes document is empty — nothing to request");
            goto out;
        }
    }

    if (has_grants)   grants   = tool_args_json(db, changes, "grants");
    if (has_config)   config   = tool_args_json(db, changes, "config");
    if (has_agent)    agent    = tool_args_json(db, changes, "agent");
    if (has_routes)   routes   = tool_args_json(db, changes, "routes");
    if (has_bindings) bindings = tool_args_json(db, changes, "secret_bindings");

    /* Canonical document: only present sections, minified by json(). */
    {
        char sql[384];
        int off = snprintf(sql, sizeof(sql), "SELECT json_object(");
        int next = 1, first = 1;
        const char *sec[7][2] = {
            {"grants", grants}, {"agent", agent}, {"routes", routes},
            {"config", config}, {"provider", provider}, {"models", models},
            {"secret_bindings", bindings}};
        for (int i = 0; i < 7; i++) {
            if (!sec[i][1]) continue;
            off += snprintf(sql + off, sizeof(sql) - (size_t)off, "%s'%s',json(?%d)",
                            first ? "" : ",", sec[i][0], next++);
            first = 0;
        }
        snprintf(sql + off, sizeof(sql) - (size_t)off, ")");
        sqlite3_stmt *st;
        if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) == SQLITE_OK) {
            next = 1;
            for (int i = 0; i < 7; i++)
                if (sec[i][1])
                    sqlite3_bind_text(st, next++, sec[i][1], -1, SQLITE_STATIC);
            if (sqlite3_step(st) == SQLITE_ROW) {
                const char *v = (const char *)sqlite3_column_text(st, 0);
                if (v) *canon_out = strdup(v);
            }
            sqlite3_finalize(st);
        }
        if (!*canon_out) err = strdup("error: failed to build changes JSON");
    }
out:
    free(grants); free(config); free(provider); free(models); free(agent);
    free(routes); free(bindings);
    return err;
}

/* ── redundancy filter ──────────────────────────────────────────────────
 * Strip grant/route entries the agent already has (exact match only — a
 * subdomain covered by a '.' prefix grant still parks) so the approver only
 * decides what is actually new. Returns the filtered canonical document, or
 * NULL on error; *fully_out = 1 when nothing is left to request at all. */

static char *filter_satisfied(sqlite3 *db, const char *agent,
                              const char *canon, int *fully_out) {
    *fully_out = 0;
    char *cur = strdup(canon);
    if (!cur) return NULL;

    /* Grant arrays: drop values already granted (and not expired). */
    for (size_t i = 0; i < GRANT_KIND_COUNT; i++) {
        char sql[512];
        snprintf(sql, sizeof(sql),
            "SELECT json_set(?1,'%s',json("
            "  (SELECT json_group_array(atom) FROM json_each(?1,'%s') j"
            "   WHERE NOT EXISTS(SELECT 1 FROM grants g"
            "     WHERE g.agent_name=?2 AND g.kind='%s' AND g.value=j.atom"
            "       AND (g.expires_at IS NULL OR g.expires_at>unixepoch())))))"
            " WHERE json_type(?1,'%s')='array'",
            GRANT_KINDS[i].path, GRANT_KINDS[i].path,
            GRANT_KINDS[i].kind, GRANT_KINDS[i].path);
        char *next = q2_text(db, sql, cur, agent);
        if (next) { free(cur); cur = next; }
    }

    /* Routes: drop routes already pinned to one of this agent's sessions
     * (other-agent ownership was already refused by validate_routes). */
    char *next = q2_text(db,
        "SELECT json_set(?1,'$.routes',json("
        "  (SELECT json_group_array(atom) FROM json_each(?1,'$.routes') j"
        "   WHERE NOT EXISTS(SELECT 1 FROM channel_chats c"
        "     JOIN sessions s ON s.id=c.session_id"
        "     WHERE c.channel_name=substr(j.atom,1,instr(j.atom,':')-1)"
        "       AND c.chat_id=substr(j.atom,instr(j.atom,':')+1)"
        "       AND s.agent_name=?2))))"
        " WHERE json_type(?1,'$.routes')='array'", cur, agent);
    if (next) { free(cur); cur = next; }

    /* Secret bindings: drop (secret, host) pairs already recorded (exact
     * match only — a host covered by an existing '.suffix' binding still
     * parks, same contract as the grants filter above). Keys whose hosts all
     * exist drop out of the object entirely. */
    next = q2_text(db,
        "SELECT json_set(?1,'$.secret_bindings',json((SELECT"
        "  COALESCE(json_group_object(k, json(v)),'{}') FROM ("
        "   SELECT s.key AS k,"
        "          (SELECT json_group_array(h.atom) FROM json_each(s.value) h"
        "            WHERE NOT EXISTS(SELECT 1 FROM secret_hosts sh"
        "              WHERE sh.secret_name=s.key AND sh.host=h.atom)) AS v"
        "     FROM json_each(?1,'$.secret_bindings') s"
        "    WHERE (SELECT COUNT(*) FROM json_each(s.value) h"
        "            WHERE NOT EXISTS(SELECT 1 FROM secret_hosts sh"
        "              WHERE sh.secret_name=s.key AND sh.host=h.atom)) > 0))))"
        " WHERE json_type(?1,'$.secret_bindings')='object'", cur, agent);
    if (next) { free(cur); cur = next; }

    /* Drop now-empty arrays, then a now-empty grants object ('$.zz' is a
     * deliberately absent path — json_remove ignores it). */
    next = q2_text(db,
        "SELECT json_remove(?1,"
        " CASE WHEN json_array_length(?1,'$.grants.tools')=0"
        "      THEN '$.grants.tools' ELSE '$.zz' END,"
        " CASE WHEN json_array_length(?1,'$.grants.hosts')=0"
        "      THEN '$.grants.hosts' ELSE '$.zz' END,"
        " CASE WHEN json_array_length(?1,'$.grants.read_paths')=0"
        "      THEN '$.grants.read_paths' ELSE '$.zz' END,"
        " CASE WHEN json_array_length(?1,'$.grants.write_paths')=0"
        "      THEN '$.grants.write_paths' ELSE '$.zz' END,"
        " CASE WHEN json_array_length(?1,'$.grants.secrets')=0"
        "      THEN '$.grants.secrets' ELSE '$.zz' END,"
        " CASE WHEN json_array_length(?1,'$.routes')=0"
        "      THEN '$.routes' ELSE '$.zz' END)", cur, agent);
    if (next) { free(cur); cur = next; }
    next = q2_text(db,
        "SELECT json_remove(?1,"
        " CASE WHEN json_type(?1,'$.grants')='object'"
        "  AND (SELECT COUNT(*) FROM json_each(?1,'$.grants'))=0"
        " THEN '$.grants' ELSE '$.zz' END,"
        " CASE WHEN json_type(?1,'$.secret_bindings')='object'"
        "  AND (SELECT COUNT(*) FROM json_each(?1,'$.secret_bindings'))=0"
        " THEN '$.secret_bindings' ELSE '$.zz' END)", cur, agent);
    if (next) { free(cur); cur = next; }

    if (q1_true(db, "SELECT 1 WHERE (SELECT COUNT(*) FROM json_each(?1))=0", cur))
        *fully_out = 1;
    return cur;
}

/* ── park paths ───────────────────────────────────────────────────────── */

/* Park a request_changes approval carrying the canonical document. Returns a
 * heap error string on failure, or NULL to signal "parked". */
static char *park_changes(RequestConfigCtx *ctx, const char *canon,
                          const char *reason) {
    /* A denial stands: the same document denied earlier in this session is
     * refused inline instead of re-parked — a "no" is an answer, not a timer.
     * Matched on the canonical changes doc only (reason is commentary for the
     * approver, and a reworded reason must not launder a denied request).
     * auto:expired is excluded — nobody decided, and the expiry notice
     * explicitly invites re-requesting. No time window: a human "no" holds
     * until a human says otherwise or the session ends. */
    sqlite3_stmt *den;
    if (sqlite3_prepare_v2(ctx->db,
            "SELECT 1 FROM approvals WHERE session_id=?1"
            " AND tool_name='request_config'"
            " AND state='denied' AND decided_via != 'auto:expired'"
            " AND json_extract(args_json,'$.changes')=?2",
            -1, &den, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(den, 1, ctx->session_id);
        sqlite3_bind_text(den, 2, canon, -1, SQLITE_STATIC);
        if (sqlite3_step(den) == SQLITE_ROW) {
            sqlite3_finalize(den);
            return strdup("error: this exact change was already denied in "
                          "this session — do not re-request it; adjust your "
                          "approach, or explain to the operator what you were "
                          "trying to do and let them decide");
        }
        sqlite3_finalize(den);
    }

    /* Dedup: an identical document still pending in this session would queue
     * a second identical prompt. Both sides are canonically built, so
     * minified-text equality is exact. */
    sqlite3_stmt *chk;
    if (sqlite3_prepare_v2(ctx->db,
            "SELECT 1 FROM approvals WHERE session_id=?1"
            " AND tool_name='request_config'"
            " AND state='pending' AND json_extract(args_json,'$.changes')=?2",
            -1, &chk, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(chk, 1, ctx->session_id);
        sqlite3_bind_text(chk, 2, canon, -1, SQLITE_STATIC);
        if (sqlite3_step(chk) == SQLITE_ROW) {
            sqlite3_finalize(chk);
            return strdup("error: a request for this was already sent and is "
                          "still awaiting the user's yes/no reply — do not "
                          "re-request; wait");
        }
        sqlite3_finalize(chk);
    }

    char *args = NULL;
    sqlite3_stmt *st;
    if (sqlite3_prepare_v2(ctx->db,
            reason ? "SELECT json_object('action','request_changes',"
                     "'changes',json(?1),'reason',?2)"
                   : "SELECT json_object('action','request_changes',"
                     "'changes',json(?1))",
            -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, canon, -1, SQLITE_STATIC);
        if (reason) sqlite3_bind_text(st, 2, reason, -1, SQLITE_STATIC);
        if (sqlite3_step(st) == SQLITE_ROW) {
            const char *v = (const char *)sqlite3_column_text(st, 0);
            if (v) args = strdup(v);
        }
        sqlite3_finalize(st);
    }
    if (!args) return strdup("error: failed to build args JSON");

    int64_t aid = approval_create(ctx->db, ctx->session_id,
        ctx->current_tool_call_id, "request_config", APPROVAL_PARK_REQUIRED, args,
        "apply");
    free(args);
    if (aid < 0)
        return strdup("error: failed to create approval");

    session_set_state(ctx->db, ctx->session_id, "awaiting_approval");
    return NULL; /* park */
}

static char *handler(const char *arguments, void *user_data, int *is_error) {
    RequestConfigCtx *ctx = (RequestConfigCtx *)user_data;
    if (!ctx || !ctx->db || !ctx->agent_name)
        return tool_fail(is_error, "error: request_config unavailable");

    /* Optional reason — treat empty string as absent. */
    char *reason = tool_args_str(ctx->db, arguments, "reason");
    if (reason && !reason[0]) { free(reason); reason = NULL; }

    char *changes = tool_args_json(ctx->db, arguments, "changes");
    if (!changes) {
        free(reason);
        return tool_fail(is_error, "error: 'changes' object required "
                                   "(see the tool schema)");
    }

    /* Narrowing first, and out of band: grants.remove applies here and now,
     * then leaves the document. Everything that survives this step widens
     * something, so from here down the path is the ordinary park. */
    char *removed = NULL, *result = NULL;
    if (q1_true(ctx->db, "SELECT 1 WHERE json_type(?1,'$.grants.remove')"
                         " IS NOT NULL", changes)) {
        result = grants_remove_apply(ctx->db, ctx->agent_name, changes, &removed);
        if (result) {
            *is_error = 1;
            free(changes); free(reason);
            return result;
        }
        /* '$.zz' is a deliberately absent path — json_remove ignores it. */
        char *rest = q1_text(ctx->db,
            "SELECT json_remove(json_remove(?1,'$.grants.remove'),"
            " CASE WHEN (SELECT COUNT(*) FROM json_each(?1,'$.grants'))=1"
            "      THEN '$.grants' ELSE '$.zz' END)", changes);
        if (rest) { free(changes); changes = rest; }
        if (q1_true(ctx->db, "SELECT 1 WHERE (SELECT COUNT(*)"
                             " FROM json_each(?1))=0", changes)) {
            free(changes); free(reason);
            return removed;                 /* removal-only document: done */
        }
    }

    char *canon = NULL;
    /* validate_changes and the park paths return a string ONLY to refuse —
     * one explicit flag where every refusal converges. */
    result = validate_changes(ctx->db, changes, ctx->agent_name, &canon);
    if (result) *is_error = 1;
    if (!result) {
        int fully = 0;
        char *kept = filter_satisfied(ctx->db, ctx->agent_name, canon, &fully);
        if (!kept)
            result = tool_fail(is_error, "error: failed to check existing grants");
        else if (fully)
            result = strdup("already in effect: every grant/route/binding in "
                            "this request is one you already have — no "
                            "approval needed, proceed and use it");
        else {
            /* Mixed remove+widen: the park's result reaches the model only at
             * the decision, so the removal receipt rides the approver-facing
             * reason instead of being dropped on the floor. */
            char *rsn = reason;
            char *joined = NULL;
            if (removed) {
                size_t n = strlen(removed) + (reason ? strlen(reason) : 0) + 16;
                joined = malloc(n);
                if (joined) {
                    snprintf(joined, n, "%s%s%s", reason ? reason : "",
                             reason ? "\n" : "", removed);
                    rsn = joined;
                }
            }
            result = park_changes(ctx, kept, rsn);
            free(joined);
            if (result) *is_error = 1;
        }
        free(kept);
    }
    free(canon);
    free(changes);
    free(reason);

    /* A removal already happened; never let a later refusal or a no-op hide
     * it. (The park case handed it to the approver above.) */
    if (removed && result) {
        size_t n = strlen(removed) + strlen(result) + 4;
        char *both = malloc(n);
        if (both) {
            snprintf(both, n, "%s\n%s", removed, result);
            free(result);
            result = both;
        }
    }
    free(removed);
    return result;
}

/* ── apply (shared by main.c apply_grant and admin grant-from-history) ── */

/* Set *detail_out (if wanted) to a malloc'd copy of msg — first failure wins,
 * so the reported step is the one that actually tripped the rollback. */
static void apply_detail(char **detail_out, const char *fmt, ...) {
    if (!detail_out || *detail_out) return;
    va_list ap;
    va_start(ap, fmt);
    char buf[512];
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    *detail_out = strdup(buf);
}

/* Verify-after-write receipt: every line is a RE-READ of the row the section
 * claims to have written, never an echo of the request. Intent and effect
 * diverged in the 2026-08-10 incident ("Gemini is now active" over a config
 * that had silently not taken), and the agent has no other way to tell.
 * ?1 = parked args_json, ?2 = agent name. */
static const char *RECEIPT_SQL =
    "SELECT group_concat(line, '; ') FROM ("
    /* grants — the rows that are live now, by kind and value. */
    "  SELECT 'grants now: '||group_concat(g.kind||' '||g.value, ', ') AS line"
    "    FROM grants g WHERE g.agent_name=?2"
    "     AND (g.expires_at IS NULL OR g.expires_at>unixepoch())"
    "     AND EXISTS(SELECT 1 FROM json_each(?1,'$.changes.grants') k,"
    "                          json_each(k.value) v WHERE v.atom=g.value)"
    "   HAVING line IS NOT NULL"
    /* config — key=value as stored, not as asked. */
    "  UNION ALL"
    "  SELECT 'config now: '||group_concat(c.key||'='||COALESCE(c.value,'(unset)'), ', ')"
    "    FROM config c WHERE c.key IN"
    "     (SELECT key FROM json_each(?1,'$.changes.config'))"
    "   HAVING group_concat(c.key,',') IS NOT NULL"
    "  UNION ALL"
    "  SELECT 'secret bindings now: '||COUNT(*)||' host(s) bound'"
    "    FROM secret_hosts sh WHERE EXISTS("
    "      SELECT 1 FROM json_each(?1,'$.changes.secret_bindings') s,"
    "               json_each(s.value) h"
    "       WHERE s.key=sh.secret_name AND h.atom=sh.host)"
    "   HAVING COUNT(*) > 0"
    /* provider — endpoint and credential NAME as the row now holds them. */
    "  UNION ALL"
    "  SELECT 'provider '||p.name||' -> '||p.base_url||' (key: '"
    "         ||CASE WHEN p.api_key_env='' THEN 'none' ELSE p.api_key_env END||')'"
    "    FROM providers p"
    "   WHERE p.name = json_extract(?1,'$.changes.provider.provider')"
    /* models — one line per requested id, re-read. */
    "  UNION ALL"
    "  SELECT 'model '||m.id||' ('||m.status||', context '"
    "         ||COALESCE(m.context_window,'unset')||')'"
    "    FROM models m WHERE m.id IN"
    "     (SELECT json_extract(value,'$.id') FROM json_each(?1,'$.changes.models'))"
    /* agent — the whole self-scoped state, since any of it may have moved. */
    "  UNION ALL"
    "  SELECT 'your settings now: models='"
    "         ||COALESCE((SELECT group_concat(m,' > ')"
    "             FROM (SELECT model_id"
    "                   ||COALESCE(' (effort '||reasoning_effort||')','')"
    "                   ||COALESCE(' (trim at '||trim_threshold||')','')"
    "                   ||COALESCE(' (prune to '||prune_target||')','')"
    "                   ||COALESCE(' (cache '||cache_lifetime||'s)','')"
    "                   ||CASE WHEN reasoning_display='none'"
    "                       THEN ' (reasoning not shown)' ELSE '' END m"
    "                   FROM agent_models"
    "                   WHERE agent_name=?2 AND purpose='chat'"
    "                   ORDER BY pos)),'(none)')"
    "         ||', max_iterations='||a.max_iterations"
    "         ||', shell_timeout='||a.shell_timeout"
    "    FROM agents a WHERE a.name=?2"
    "     AND json_type(?1,'$.changes.agent')='object'"
    /* routes — bound to one of THIS agent's sessions, verified by join. */
    "  UNION ALL"
    "  SELECT 'routes now bound to you: '||COUNT(*)"
    "    FROM channel_chats c JOIN sessions s ON s.id=c.session_id"
    "   WHERE s.agent_name=?2 AND c.channel_name||':'||c.chat_id IN"
    "     (SELECT atom FROM json_each(?1,'$.changes.routes'))"
    "   HAVING COUNT(*) > 0"
    ")";

int request_config_changes_apply(sqlite3 *db, const char *agent,
                                 const char *args_json, int64_t expires_at,
                                 int64_t session_id, int64_t approval_id,
                                 char **detail_out) {
    if (detail_out) *detail_out = NULL;
    if (!db || !agent || !args_json) return -1;

    /* Last-known-good, taken before the first write: if the apply-time probe
     * says the new routing doesn't serve, these are the rows we put back. */
    char *snapshot = config_probe_snapshot(db, agent, args_json);

    /* Collect every line first, write after — never write inside an open
     * SELECT (read→write upgrade = instant BUSY under WAL). */
    typedef struct { char *kind; char *value; } Line;
    Line *lines = NULL;
    size_t n = 0, cap = 0;
    int rc = 0;

    sqlite3_stmt *st;
    if (sqlite3_prepare_v2(db,
            "SELECT 'tool', atom FROM json_each(?1,'$.changes.grants.tools')"
            " UNION ALL SELECT 'host', atom FROM json_each(?1,'$.changes.grants.hosts')"
            " UNION ALL SELECT 'read_path', atom FROM json_each(?1,'$.changes.grants.read_paths')"
            " UNION ALL SELECT 'write_path', atom FROM json_each(?1,'$.changes.grants.write_paths')"
            " UNION ALL SELECT 'secret', atom FROM json_each(?1,'$.changes.grants.secrets')"
            " UNION ALL SELECT 'config:'||key, atom FROM json_each(?1,'$.changes.config')"
            " UNION ALL SELECT 'secret_bind:'||s.key, h.atom"
            "   FROM json_each(?1,'$.changes.secret_bindings') s, json_each(s.value) h",
            -1, &st, NULL) != SQLITE_OK) {
        free(snapshot);
        return -1;
    }
    sqlite3_bind_text(st, 1, args_json, -1, SQLITE_STATIC);
    int step;
    while ((step = sqlite3_step(st)) == SQLITE_ROW) {
        const char *k = (const char *)sqlite3_column_text(st, 0);
        const char *v = (const char *)sqlite3_column_text(st, 1);
        if (!k || !v) { rc = -1; break; }
        if (n >= cap) {
            cap = cap ? cap * 2 : 8;
            Line *t = realloc(lines, cap * sizeof(*lines));
            if (!t) { rc = -1; break; }
            lines = t;
        }
        lines[n].kind = strdup(k);
        lines[n].value = strdup(v);
        if (!lines[n].kind || !lines[n].value) {
            free(lines[n].kind); free(lines[n].value);
            rc = -1; break;
        }
        n++;
    }
    if (step != SQLITE_DONE && rc == 0) rc = -1;
    sqlite3_finalize(st);

    if (rc == 0) {
        sqlite3_exec(db, "SAVEPOINT req_changes", NULL, NULL, NULL);
        for (size_t i = 0; i < n && rc == 0; i++) {
            int lrc;
            if (strncmp(lines[i].kind, "config:", 7) == 0)
                lrc = config_set(db, lines[i].kind + 7, lines[i].value);
            else if (strncmp(lines[i].kind, "secret_bind:", 12) == 0)
                lrc = db_secret_host_bind(db, lines[i].kind + 12,
                                          lines[i].value);
            else
                lrc = agent_config_grant(db, agent, lines[i].kind,
                                         lines[i].value, expires_at,
                                         GRANT_ORIGIN("approval", approval_id));
            if (lrc != 0) {
                LOG_WARN_("request_changes apply failed %s=%s",
                          lines[i].kind, lines[i].value);
                apply_detail(detail_out, "failed applying %s '%s'",
                             lines[i].kind, lines[i].value);
                rc = -1;
            }
        }
        /* Provider upsert straight from the parked JSON — transport only.
         * The API key is NOT here: the document carries the secret's NAME
         * (api_key_env), validated at request time to actually resolve. */
        if (rc == 0) {
            sqlite3_stmt *ps;
            if (sqlite3_prepare_v2(db,
                    "INSERT INTO providers(name, base_url, endpoint_type, api_key_env, priority)"
                    " SELECT json_extract(?1,'$.changes.provider.provider'),"
                    "        json_extract(?1,'$.changes.provider.base_url'), 'openai',"
                    "        json_extract(?1,'$.changes.provider.api_key_env'),"
                    "        COALESCE((SELECT MAX(priority)+1 FROM providers), 0)"
                    " WHERE json_extract(?1,'$.changes.provider.provider') IS NOT NULL"
                    " ON CONFLICT(name) DO UPDATE SET base_url=excluded.base_url,"
                    "   api_key_env=excluded.api_key_env",
                    -1, &ps, NULL) == SQLITE_OK) {
                sqlite3_bind_text(ps, 1, args_json, -1, SQLITE_STATIC);
                if (sqlite3_step(ps) != SQLITE_DONE) rc = -1;
                sqlite3_finalize(ps);
            } else {
                rc = -1;
            }
            if (rc != 0) apply_detail(detail_out, "failed defining provider");
        }
        /* The key the provider names, when it is a secret the asking agent
         * captured: approval makes it the provider's key. It moves to system
         * scope and its grants go, so from here on only the daemon reads it.
         * The same test as at request time, repeated because the secret may
         * have been bound or regranted while the approval waited; a secret
         * that no longer qualifies is left alone. */
        if (rc == 0) {
            char *kn = q1_text(db,
                "SELECT json_extract(?1,'$.changes.provider.api_key_env')", args_json);
            if (kn && kn[0] && key_name_promotable(db, kn, agent)) {
                static const char *PROMOTE[] = {
                    "UPDATE secrets SET scope='system' WHERE name=?1",
                    "DELETE FROM grants WHERE kind='secret' AND value=?1",
                };
                for (size_t i = 0; i < 2 && rc == 0; i++) {
                    sqlite3_stmt *ps;
                    if (sqlite3_prepare_v2(db, PROMOTE[i], -1, &ps, NULL) != SQLITE_OK) { rc = -1; break; }
                    sqlite3_bind_text(ps, 1, kn, -1, SQLITE_STATIC);
                    if (sqlite3_step(ps) != SQLITE_DONE) rc = -1;
                    sqlite3_finalize(ps);
                }
                if (rc != 0) apply_detail(detail_out, "failed making '%s' the provider key", kn);
            }
            free(kn);
        }
        /* Models: register missing rows, then update the fields this document
         * actually carries. Two statements rather than one upsert because an
         * absent field must keep the row's current value, and an ON CONFLICT
         * clause cannot tell "absent" from "the default I just computed".
         * providers.default_model is bootstrap sugar now (templates/seed.sql);
         * this is the only path that registers a model at runtime. */
        if (rc == 0 &&
            q1_true(db, "SELECT 1 WHERE json_type(?1,'$.changes.models')='array'",
                    args_json)) {
            static const char *MODEL_SQL[] = {
                "INSERT OR IGNORE INTO models(id, provider_name, model,"
                "  context_window, max_output_tokens, capabilities, status)"
                " SELECT json_extract(value,'$.id'), json_extract(value,'$.provider'),"
                "        json_extract(value,'$.model'),"
                "        json_extract(value,'$.context_window'),"
                "        json_extract(value,'$.max_output_tokens'),"
                "        COALESCE(json_extract(value,'$.capabilities'),'[]'),"
                "        COALESCE(json_extract(value,'$.status'),'healthy')"
                " FROM json_each(?1,'$.changes.models')",
                /* Re-scanned per column so an absent key reads NULL and
                 * COALESCE keeps the stored value. */
                "UPDATE models SET"
                "  context_window = COALESCE((SELECT json_extract(j.value,'$.context_window')"
                "    FROM json_each(?1,'$.changes.models') j"
                "    WHERE json_extract(j.value,'$.id')=models.id), context_window),"
                "  max_output_tokens = COALESCE((SELECT json_extract(j.value,'$.max_output_tokens')"
                "    FROM json_each(?1,'$.changes.models') j"
                "    WHERE json_extract(j.value,'$.id')=models.id), max_output_tokens),"
                "  capabilities = COALESCE((SELECT json_extract(j.value,'$.capabilities')"
                "    FROM json_each(?1,'$.changes.models') j"
                "    WHERE json_extract(j.value,'$.id')=models.id), capabilities),"
                "  status = COALESCE((SELECT json_extract(j.value,'$.status')"
                "    FROM json_each(?1,'$.changes.models') j"
                "    WHERE json_extract(j.value,'$.id')=models.id), status)"
                " WHERE id IN (SELECT json_extract(value,'$.id')"
                "              FROM json_each(?1,'$.changes.models'))",
            };
            for (size_t i = 0; rc == 0 && i < sizeof(MODEL_SQL) / sizeof(*MODEL_SQL); i++) {
                sqlite3_stmt *ms;
                if (sqlite3_prepare_v2(db, MODEL_SQL[i], -1, &ms, NULL) == SQLITE_OK) {
                    sqlite3_bind_text(ms, 1, args_json, -1, SQLITE_STATIC);
                    if (sqlite3_step(ms) != SQLITE_DONE) rc = -1;
                    sqlite3_finalize(ms);
                } else {
                    rc = -1;
                }
            }
            /* No-op assertion (M3): every requested id must exist now, or the
             * receipt would report a registration that never happened. */
            if (rc == 0 && q1_true(db,
                    "SELECT 1 FROM json_each(?1,'$.changes.models') j"
                    " WHERE NOT EXISTS(SELECT 1 FROM models m"
                    "   WHERE m.id=json_extract(j.value,'$.id')) LIMIT 1",
                    args_json))
                rc = -1;
            if (rc != 0) apply_detail(detail_out, "failed registering models");
        }
        /* Self-scoped agent settings — whitelisted fields on the caller's
         * own row; absent keys keep their current values. agent.models is a
         * whole-list replace into agent_models (the declared order IS the
         * routing order). */
        if (rc == 0 &&
            q1_true(db, "SELECT 1 WHERE json_type(?1,'$.changes.agent.models')"
                        "='array'", args_json)) {
            sqlite3_stmt *ms;
            if (sqlite3_prepare_v2(db,
                    "DELETE FROM agent_models WHERE agent_name=?1"
                    " AND purpose='chat'",
                    -1, &ms, NULL) == SQLITE_OK) {
                sqlite3_bind_text(ms, 1, agent, -1, SQLITE_STATIC);
                if (sqlite3_step(ms) != SQLITE_DONE) rc = -1;
                sqlite3_finalize(ms);
            } else rc = -1;
            if (rc == 0) {
                if (sqlite3_prepare_v2(db,
                        "INSERT INTO agent_models(agent_name, model_id, pos,"
                        " reasoning_effort, trim_threshold, prune_target,"
                        " cache_lifetime, reasoning_display)"
                        " SELECT ?1, " AM_ENTRY_ID("") ", key,"
                        " CASE WHEN type='object'"
                        " THEN json_extract(value,'$.effort') END,"
                        " CASE WHEN type='object'"
                        " THEN json_extract(value,'$.trim_threshold') END,"
                        " CASE WHEN type='object'"
                        " THEN json_extract(value,'$.prune_target') END,"
                        " CASE WHEN type='object'"
                        " THEN json_extract(value,'$.cache_lifetime') END,"
                        /* Absent = the column's default: the list is a
                         * whole replacement, like every other field. */
                        " COALESCE(CASE WHEN type='object'"
                        " THEN json_extract(value,'$.reasoning_display') END,"
                        " 'summary')"
                        " FROM json_each(?2,'$.changes.agent.models')",
                        -1, &ms, NULL) == SQLITE_OK) {
                    sqlite3_bind_text(ms, 1, agent, -1, SQLITE_STATIC);
                    sqlite3_bind_text(ms, 2, args_json, -1, SQLITE_STATIC);
                    if (sqlite3_step(ms) != SQLITE_DONE) {
                        rc = -1;
                        /* The schema's window check: say which rule, not
                         * just that the write failed. */
                        if (strstr(sqlite3_errmsg(db), "trim_threshold") ||
                            strstr(sqlite3_errmsg(db), "cache_lifetime"))
                            apply_detail(detail_out, "failed applying agent.models: %s",
                                         sqlite3_errmsg(db));
                    }
                    sqlite3_finalize(ms);
                } else rc = -1;
            }
            if (rc != 0) apply_detail(detail_out, "failed applying agent.models");
        }
        if (rc == 0) {
            sqlite3_stmt *as;
            if (sqlite3_prepare_v2(db,
                    "UPDATE agents SET"
                    " max_iterations  = COALESCE(json_extract(?1,'$.changes.agent.max_iterations'), max_iterations),"
                    " shell_timeout   = COALESCE(json_extract(?1,'$.changes.agent.shell_timeout'), shell_timeout)"
                    " WHERE name=?2"
                    " AND json_type(?1,'$.changes.agent')='object'",
                    -1, &as, NULL) == SQLITE_OK) {
                sqlite3_bind_text(as, 1, args_json, -1, SQLITE_STATIC);
                sqlite3_bind_text(as, 2, agent, -1, SQLITE_STATIC);
                if (sqlite3_step(as) != SQLITE_DONE) rc = -1;
                sqlite3_finalize(as);
                /* A 0-row UPDATE means the agents row vanished between park
                 * and apply (rename/delete) — success would be a lie. Only
                 * checked when the document carries an agent section. */
                if (rc == 0 && sqlite3_changes(db) == 0 &&
                    q1_true(db, "SELECT 1 WHERE json_type(?1,'$.changes.agent')"
                                "='object'", args_json)) {
                    apply_detail(detail_out,
                                 "agent row '%s' not found (renamed or "
                                 "deleted since the request parked)", agent);
                    rc = -1;
                }
            } else {
                rc = -1;
            }
            if (rc != 0) apply_detail(detail_out, "failed updating agent settings");
        }
        /* Routes: first-come ownership. A route captured by another agent
         * between park and apply fails the whole document (savepoint). The
         * agent asked for send authority, not session mirroring, so the
         * route is 'explicit' — turn output does not auto-deliver there. */
        if (rc == 0) {
            int owned = route_owned_elsewhere(db, args_json, "$.changes.routes",
                                              agent, NULL);
            if (owned != 0) {
                if (owned > 0) {
                    LOG_WARN_("request_changes apply: route already owned "
                              "by another agent (agent=%s)", agent);
                    apply_detail(detail_out,
                                 "a requested route is already owned by "
                                 "another agent");
                }
                rc = -1;
            }
        }
        if (rc == 0) {
            /* Eager session creation: a route always pins a session, and the
             * session names the agent (route-model unification, v33). Chats
             * already routed are skipped — same-agent re-requests are no-ops,
             * other-agent captures were refused just above. A chat the
             * channel has seen but nobody routed keeps its row (and its
             * tool_filter); it gains the pin and the 'explicit' mode. */
            typedef struct { char *ch, *chat; } Atom;
            Atom *atoms = NULL;
            size_t na = 0;
            sqlite3_stmt *ra;
            if (sqlite3_prepare_v2(db,
                    "SELECT substr(atom,1,instr(atom,':')-1),"
                    "       substr(atom,instr(atom,':')+1)"
                    " FROM json_each(?1,'$.changes.routes')"
                    " WHERE NOT EXISTS(SELECT 1 FROM channel_chats c"
                    "   WHERE c.channel_name = substr(atom,1,instr(atom,':')-1)"
                    "     AND c.chat_id      = substr(atom,instr(atom,':')+1)"
                    "     AND c.session_id IS NOT NULL)",
                    -1, &ra, NULL) == SQLITE_OK) {
                sqlite3_bind_text(ra, 1, args_json, -1, SQLITE_STATIC);
                while (sqlite3_step(ra) == SQLITE_ROW) {
                    const char *ch = (const char *)sqlite3_column_text(ra, 0);
                    const char *chat = (const char *)sqlite3_column_text(ra, 1);
                    /* A route that is not a string has no halves. Refused at
                     * request time; a document parked before that still is. */
                    if (!ch || !chat) {
                        apply_detail(detail_out, "a requested route is not a "
                                                 "'channel:chat_id' string");
                        rc = -1;
                        break;
                    }
                    Atom *t = realloc(atoms, (na + 1) * sizeof(*atoms));
                    if (!t) { rc = -1; break; }
                    atoms = t;
                    atoms[na].ch = strdup(ch);
                    atoms[na].chat = strdup(chat);
                    na++;
                }
                sqlite3_finalize(ra);
            } else {
                rc = -1;
            }
            for (size_t i = 0; i < na; i++) {
                if (rc == 0) {
                    char name[192];
                    snprintf(name, sizeof(name), "route:%s:%s", atoms[i].ch, atoms[i].chat);
                    if (channel_pin_new_session(db, atoms[i].ch, atoms[i].chat,
                                                agent, name) <= 0)
                        rc = -1;
                }
                sqlite3_stmt *rm;
                if (rc == 0 && sqlite3_prepare_v2(db,
                        "UPDATE channel_chats SET delivery_mode='explicit'"
                        " WHERE channel_name=?1 AND chat_id=?2",
                        -1, &rm, NULL) == SQLITE_OK) {
                    sqlite3_bind_text(rm, 1, atoms[i].ch, -1, SQLITE_STATIC);
                    sqlite3_bind_text(rm, 2, atoms[i].chat, -1, SQLITE_STATIC);
                    if (sqlite3_step(rm) != SQLITE_DONE) rc = -1;
                    sqlite3_finalize(rm);
                } else if (rc == 0) {
                    rc = -1;
                }
                free(atoms[i].ch);
                free(atoms[i].chat);
            }
            free(atoms);
        }
        if (rc == 0) {
            sqlite3_exec(db, "RELEASE req_changes", NULL, NULL, NULL);
            /* Verify-after-write receipt: report what is NOW in effect from a
             * re-read, never from intent — the agent should not have to trust
             * its own request (or assert success unchecked, as observed). */
            if (detail_out) {
                sqlite3_stmt *rs;
                if (sqlite3_prepare_v2(db, RECEIPT_SQL, -1, &rs, NULL) == SQLITE_OK) {
                    sqlite3_bind_text(rs, 1, args_json, -1, SQLITE_STATIC);
                    sqlite3_bind_text(rs, 2, agent, -1, SQLITE_STATIC);
                    if (sqlite3_step(rs) == SQLITE_ROW) {
                        const char *v = (const char *)sqlite3_column_text(rs, 0);
                        if (v && v[0]) *detail_out = strdup(v);
                    }
                    sqlite3_finalize(rs);
                }
                if (!*detail_out)
                    apply_detail(detail_out, "applied (no effective state to "
                                             "report)");
            }
            /* Written and re-read — but a re-read only proves what the rows
             * say, not that a request now reaches a model (the 2026-08-10
             * incident's whole gap). Documents that move routing get probed
             * for real; a failure reverts to `snapshot` right here, so the
             * agent is never told a broken switch succeeded. */
            char *verdict = NULL;
            if (config_probe_verify(db, agent, args_json, snapshot,
                                    session_id, &verdict) != 0) {
                if (detail_out) {
                    free(*detail_out);
                    *detail_out = verdict;   /* the failure IS the receipt */
                    verdict = NULL;
                }
                rc = -1;
            } else if (verdict && detail_out && *detail_out) {
                size_t need = strlen(*detail_out) + strlen(verdict) + 3;
                char *joined = malloc(need);
                if (joined) {
                    snprintf(joined, need, "%s; %s", *detail_out, verdict);
                    free(*detail_out);
                    *detail_out = joined;
                }
            }
            free(verdict);
        } else {
            sqlite3_exec(db, "ROLLBACK TO req_changes; RELEASE req_changes",
                         NULL, NULL, NULL);
            apply_detail(detail_out, "apply failed (see daemon log)");
        }
    }

    for (size_t i = 0; i < n; i++) { free(lines[i].kind); free(lines[i].value); }
    free(lines);
    free(snapshot);
    return rc;
}

int tool_request_config_register(ToolRegistry *reg, RequestConfigCtx *ctx) {
    int rc = tools_register(reg, "request_config",
        "Request configuration changes (requires human approval). Takes ONE "
        "'changes' document batching everything you "
        "need — tool grants, host grants (prefix '.' covers subdomains), path "
        "grants (read_paths/write_paths, absolute), your own agent settings "
        "(agent: models — your full replacement routing order, first entry is "
        "primary; an entry is a canonical id or {id,effort} to set that "
        "model's reasoning effort (off|minimal|low|medium|high, omit for the "
        "provider default), plus trim_threshold/prune_target in tokens on the "
        "first entry to set when your session is trimmed and how far (omit for "
        "50% of the window / 50% of the threshold) and cache_lifetime in seconds "
        "(how long the provider keeps the prompt cache; on an Anthropic model "
        "300 or 3600, default 3600) and reasoning_display (summary keeps a "
        "readable summary of the model's reasoning, the default; none asks for "
        "none) — max_iterations/shell_timeout), "
        "channel send routes (routes: ['channel:chat_id']), config values "
        "(registered keys — discover with search_config), and/or an LLM "
        "provider definition (openrouter, gemini, anthropic, openai, deepseek, groq, "
        "mistral, cerebras, or a custom name "
        "with base_url; store the API key first via save_secret and reference "
        "its NAME as api_key_env — never key material). One approval covers "
        "the whole document, so batch related needs into a single request — "
        "e.g. define a provider AND adopt it via agent.models "
        "(['model@provider', ...]) in one document. "
        "This document is a patch against the state search_config shows you: "
        "agent.* fields replace; grants.* add; models/provider upsert; "
        "grants.remove narrows immediately without approval. "
        "Accepts an optional 'reason' shown to the approver.",
        PARAMS_JSON, handler, ctx);
    if (rc == 0)
        tools_set_recipe(reg, "request_config",
                         (ToolRecipe){.runner = EXEC_INLINE,
                                      .null_kind = NULL_PARK});
    return rc;
}
