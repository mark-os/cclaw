/* Agent-definition schema: validate + apply (specs/self-configuration.md).
 * All three declaration paths (disk seed, create_agent, manifest agents[])
 * funnel through here so creation caps and side effects cannot diverge. */
#define _POSIX_C_SOURCE 200809L
#include "agent_define.h"
#include "agent_config.h"
#include "config_registry.h"
#include "cron.h"
#include "db.h"
#include "sandbox.h"
#include "util.h"
#include "validate.h"
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fail(char **err, const char *msg) {
    if (err) *err = strdup(msg);
    return -1;
}

static int failf(char **err, const char *fmt, const char *a, const char *b) {
    if (err) {
        size_t n = strlen(fmt) + (a ? strlen(a) : 0) + (b ? strlen(b) : 0) + 1;
        char *m = malloc(n);
        if (m) { snprintf(m, n, fmt, a ? a : "", b ? b : ""); *err = m; }
    }
    return -1;
}

/* Single-value json_extract over the bound definition. Heap or NULL. */
static char *jext(sqlite3 *db, const char *json, const char *path) {
    char sql[96];
    snprintf(sql, sizeof(sql), "SELECT json_extract(?1, '%s')", path);
    sqlite3_stmt *st;
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK) return NULL;
    sqlite3_bind_text(st, 1, json, -1, SQLITE_STATIC);
    char *res = NULL;
    if (sqlite3_step(st) == SQLITE_ROW) {
        const char *v = (const char *)sqlite3_column_text(st, 0);
        if (v) res = strdup(v);
    }
    sqlite3_finalize(st);
    return res;
}

/* The sandbox an agent runs in ('standard' when it names none, or has no
 * row), or NULL when that could not be read. NULL is not 'standard': the
 * caps below compare against this value, and a tighter agent whose row
 * failed to read would be capped as if it were a looser one. */
static char *agent_sandbox(sqlite3 *db, const char *name) {
    sqlite3_stmt *st;
    if (sqlite3_prepare_v2(db,
            "SELECT COALESCE(sandbox,'standard') FROM agents WHERE name=?1",
            -1, &st, NULL) != SQLITE_OK)
        return NULL;
    sqlite3_bind_text(st, 1, name, -1, SQLITE_STATIC);
    char *res = NULL;
    int step = sqlite3_step(st);
    if (step == SQLITE_ROW) {
        const char *v = (const char *)sqlite3_column_text(st, 0);
        if (v) res = strdup(v);
    } else if (step == SQLITE_DONE) {
        res = strdup("standard");
    }
    sqlite3_finalize(st);
    return res;
}

static int agent_exists(sqlite3 *db, const char *name) {
    sqlite3_stmt *st;
    int found = 0;
    if (sqlite3_prepare_v2(db, "SELECT 1 FROM agents WHERE name=?1",
                           -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, name, -1, SQLITE_STATIC);
        found = (sqlite3_step(st) == SQLITE_ROW);
        sqlite3_finalize(st);
    }
    return found;
}

/* Declared grants live at $.grants.{tools,hosts,read_paths,write_paths,
 * secrets}; the grants-table kind for each. */
static const struct { const char *path; const char *kind; } GRANT_KINDS[] = {
    { "$.grants.tools",       "tool" },
    { "$.grants.hosts",       "host" },
    { "$.grants.read_paths",  "read_path" },
    { "$.grants.write_paths", "write_path" },
    { "$.grants.secrets",     "secret" },
};
#define GRANT_KIND_COUNT (sizeof(GRANT_KINDS) / sizeof(GRANT_KINDS[0]))

/* Iterate one declared grant list; per value either subset-check against
 * creator (apply==0) or insert (apply==1, expires_at 0 = permanent).
 * json_each over a bound parameter pins no read snapshot, so the insert
 * mid-iteration is safe (see memory_blocks_seed). */
static int grants_walk(sqlite3 *db, const char *json, const char *target,
                       const char *creator, int apply, size_t ki,
                       GrantOrigin origin, char **err) {
    char sql[128];
    snprintf(sql, sizeof(sql),
             "SELECT value FROM json_each(COALESCE(json_extract(?1,'%s'),'[]'))",
             GRANT_KINDS[ki].path);
    sqlite3_stmt *st;
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK)
        return fail(err, "grants query failed");
    sqlite3_bind_text(st, 1, json, -1, SQLITE_STATIC);
    int rc = 0;
    while (sqlite3_step(st) == SQLITE_ROW) {
        const char *v = (const char *)sqlite3_column_text(st, 0);
        if (!v || !v[0]) { rc = fail(err, "empty grant value"); break; }
        if (!apply) {
            /* Refuse at validate so the definition fails whole, with the
             * reason — never leave a half-applied agent behind. */
            if (grant_path_hits_db(db, GRANT_KINDS[ki].kind, v)) {
                rc = failf(err, "grant %s:%s covers cclaw.db — the database is "
                           "never reachable from a sandboxed tool, and no grant "
                           "can change that (use db_query)",
                           GRANT_KINDS[ki].kind, v);
                break;
            }
            if (creator && !grants_contains(db, creator, GRANT_KINDS[ki].kind, v)) {
                rc = failf(err, "grant %s:%s exceeds creator's grants — "
                           "request it for yourself first (request_config), then retry",
                           GRANT_KINDS[ki].kind, v);
                break;
            }
        } else {
            if (agent_config_grant(db, target, GRANT_KINDS[ki].kind, v, 0,
                                   origin) != 0) {
                rc = fail(err, "grant insert failed");
                break;
            }
        }
    }
    sqlite3_finalize(st);
    return rc;
}

/* Check every $.extensions[] entry is published or owned by creator
 * (creator NULL = operator: only existence is required). */
static int extensions_check(sqlite3 *db, const char *json, const char *creator,
                            char **err) {
    sqlite3_stmt *st;
    if (sqlite3_prepare_v2(db,
            "SELECT value FROM json_each(COALESCE(json_extract(?1,'$.extensions'),'[]'))",
            -1, &st, NULL) != SQLITE_OK)
        return fail(err, "extensions query failed");
    sqlite3_bind_text(st, 1, json, -1, SQLITE_STATIC);
    int rc = 0;
    while (sqlite3_step(st) == SQLITE_ROW) {
        const char *e = (const char *)sqlite3_column_text(st, 0);
        if (!e || !e[0]) { rc = fail(err, "empty extension name"); break; }
        sqlite3_stmt *ck;
        int ok = 0;
        if (sqlite3_prepare_v2(db,
                "SELECT 1 FROM extensions WHERE name=?1 AND"
                " (published=1 OR ?2 IS NULL OR owner_agent=?2)",
                -1, &ck, NULL) == SQLITE_OK) {
            sqlite3_bind_text(ck, 1, e, -1, SQLITE_STATIC);
            if (creator) sqlite3_bind_text(ck, 2, creator, -1, SQLITE_STATIC);
            else sqlite3_bind_null(ck, 2);
            ok = (sqlite3_step(ck) == SQLITE_ROW);
            sqlite3_finalize(ck);
        }
        if (!ok) {
            rc = failf(err, "extension '%s' not found, or neither published "
                       "nor owned by the creator%s", e, "");
            break;
        }
    }
    sqlite3_finalize(st);
    return rc;
}

/* A limit of 0 is no cap, the loosest. */
static int limit_looser(int child, int parent) {
    return parent > 0 && (child == 0 || child > parent);
}

/* Creator cap on a sandbox value (validate path): it must name a row,
 * and that row may be no looser than the creator's in any column — files,
 * network, and each limit compared on its own. */
static int sandbox_capped(sqlite3 *db, const char *sandbox,
                          const char *creator, char **err) {
    if (!sandbox) return 0;
    Sandbox c, p;
    if (!sandbox_load(db, sandbox, &c))
        return failf(err, "invalid sandbox '%s': no such row in the"
                     " sandboxes table%s", sandbox, "");
    if (!creator) return 0;
    char *cp = agent_sandbox(db, creator);
    if (!cp) return failf(err, "could not read the sandbox of '%s'%s", creator, "");
    int known = sandbox_load(db, cp, &p);
    const char *col = !known ? "its own row is missing"
        : c.lv.files < p.lv.files ? "files"
        : c.lv.net < p.lv.net ? "network"
        : limit_looser(c.lv.nproc, p.lv.nproc) ? "nproc"
        : limit_looser(c.lv.cpu_sec, p.lv.cpu_sec) ? "cpu_sec" : NULL;
    char msg[256];
    if (col) {
        snprintf(msg, sizeof(msg), "sandbox '%s' is looser than the creator's"
                 " '%s' (%s)", sandbox, cp, col);
        fail(err, msg);
    }
    free(cp);
    return col ? -1 : 0;
}

/* Validate $.models when present (model-routing.md R1/R2): an ordered,
 * non-empty, dupe-free array of registered model ids, each within the
 * creator's own routing list (creator NULL = operator: existence only).
 * Absent is legal — the apply path inherits the creator's list. */
static int models_check(sqlite3 *db, const char *json, const char *creator,
                        char **err) {
    sqlite3_stmt *st;
    int has = 0, is_array = 0;
    if (sqlite3_prepare_v2(db,
            "SELECT json_extract(?1,'$.models') IS NOT NULL,"
            " json_type(?1,'$.models')='array'", -1, &st, NULL) != SQLITE_OK)
        return fail(err, "models query failed");
    sqlite3_bind_text(st, 1, json, -1, SQLITE_STATIC);
    if (sqlite3_step(st) == SQLITE_ROW) {
        has = sqlite3_column_int(st, 0);
        is_array = sqlite3_column_int(st, 1);
    }
    sqlite3_finalize(st);
    if (!has) return 0;
    if (!is_array)
        return fail(err, "'models' must be a JSON array of model ids, "
                    "in routing order");

    int n = 0;
    if (sqlite3_prepare_v2(db,
            "SELECT COUNT(*), COUNT(DISTINCT value)"
            " FROM json_each(?1,'$.models')", -1, &st, NULL) != SQLITE_OK)
        return fail(err, "models query failed");
    sqlite3_bind_text(st, 1, json, -1, SQLITE_STATIC);
    int dedup = 0;
    if (sqlite3_step(st) == SQLITE_ROW) {
        n = sqlite3_column_int(st, 0);
        dedup = sqlite3_column_int(st, 1);
    }
    sqlite3_finalize(st);
    if (n == 0)
        return fail(err, "'models' must not be empty — an agent with no "
                    "routing list cannot serve a single request");
    if (dedup != n)
        return fail(err, "'models' contains a duplicate entry");

    if (sqlite3_prepare_v2(db,
            "SELECT value FROM json_each(?1,'$.models') je"
            " WHERE type!='text'"
            "    OR NOT EXISTS (SELECT 1 FROM models m WHERE m.id=je.value)"
            "    OR (?2 IS NOT NULL AND NOT EXISTS (SELECT 1 FROM agent_models am"
            "         WHERE am.agent_name=?2 AND am.purpose='chat'"
            "           AND am.model_id=je.value))",
            -1, &st, NULL) != SQLITE_OK)
        return fail(err, "models query failed");
    sqlite3_bind_text(st, 1, json, -1, SQLITE_STATIC);
    if (creator) sqlite3_bind_text(st, 2, creator, -1, SQLITE_STATIC);
    else sqlite3_bind_null(st, 2);
    int rc = 0;
    if (sqlite3_step(st) == SQLITE_ROW) {
        const char *v = (const char *)sqlite3_column_text(st, 0);
        rc = failf(err, "model '%s' is not a registered model id within your "
                   "own routing list — list ids with search_config; a new "
                   "model needs request_config first", v ? v : "?", "");
    }
    sqlite3_finalize(st);
    return rc;
}

/* Validate name/sandbox/grants/extensions/clone_from; no writes.
 * name_out (optional): heap copy of $.name on success. */
static int validate_inner(sqlite3 *db, const char *json, const char *creator,
                          char **name_out, char **err) {
    if (!db || !json) return fail(err, "no definition");

    sqlite3_stmt *st;
    int ok = 0;
    if (sqlite3_prepare_v2(db, "SELECT json_valid(?1)", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, json, -1, SQLITE_STATIC);
        if (sqlite3_step(st) == SQLITE_ROW) ok = sqlite3_column_int(st, 0);
        sqlite3_finalize(st);
    }
    if (!ok) return fail(err, "definition is not valid JSON");

    char *name = jext(db, json, "$.name");
    if (!name || !name[0]) { free(name); return fail(err, "definition missing 'name'"); }
    if (!is_valid_agent_name(name)) {
        free(name);
        return fail(err, "agent name must be PascalCase: uppercase first letter, "
                    "letters and digits only, max 63 chars");
    }
    if (agent_exists(db, name)) {
        failf(err, "agent '%s' already exists%s", name, "");
        free(name);
        return -1;
    }

    int rc = 0;
    char *sandbox = jext(db, json, "$.sandbox");
    rc = sandbox_capped(db, sandbox, creator, err);
    free(sandbox);

    char *clone = NULL;
    if (rc == 0) {
        clone = jext(db, json, "$.clone_from");
        if (clone && clone[0]) {
            if (!agent_exists(db, clone)) {
                rc = failf(err, "clone_from agent '%s' does not exist%s", clone, "");
            } else if (creator) {
                /* Cloning must not launder capabilities: source sandbox
                 * and live grants are capped like declared ones. */
                char *sp = agent_sandbox(db, clone);
                rc = sp ? sandbox_capped(db, sp, creator, err)
                        : failf(err, "could not read the sandbox of '%s'%s", clone, "");
                free(sp);
                if (rc == 0) {
                    sqlite3_stmt *gs;
                    if (sqlite3_prepare_v2(db,
                            "SELECT kind, value FROM grants WHERE agent_name=?1"
                            " AND (expires_at IS NULL OR expires_at > unixepoch())",
                            -1, &gs, NULL) == SQLITE_OK) {
                        sqlite3_bind_text(gs, 1, clone, -1, SQLITE_STATIC);
                        while (sqlite3_step(gs) == SQLITE_ROW) {
                            const char *k = (const char *)sqlite3_column_text(gs, 0);
                            const char *v = (const char *)sqlite3_column_text(gs, 1);
                            if (k && v && !grants_contains(db, creator, k, v)) {
                                rc = failf(err, "clone_from grant %s:%s exceeds "
                                           "creator's grants — request it for "
                                           "yourself first (request_config), then retry",
                                           k, v);
                                break;
                            }
                        }
                        sqlite3_finalize(gs);
                    }
                }
            }
        }
    }
    free(clone);

    for (size_t i = 0; rc == 0 && i < GRANT_KIND_COUNT; i++)
        rc = grants_walk(db, json, NULL, creator, 0, i, GRANT_ORIGIN(NULL, 0), err);
    if (rc == 0)
        rc = extensions_check(db, json, creator, err);
    if (rc == 0)
        rc = models_check(db, json, creator, err);

    /* Memory blocks, at request time (Livermore audit): the seed used to
     * skip an invalid label silently, leaving a system prompt referencing a
     * block that never existed. Reject the whole create with a naming message
     * instead — same posture as the grants gate above.
     *
     * {"attach": <block id>} shares an existing block. A creator may only
     * share what it can itself see: otherwise defining a child would be a
     * way to read any agent's memory by guessing ids. (creator NULL is the
     * operator, who may attach anything.) */
    if (rc == 0) {
        sqlite3_stmt *ml;
        if (sqlite3_prepare_v2(db,
                "SELECT COALESCE(json_extract(j.value,'$.label'),''),"
                "       json_type(j.value,'$.attach'), json_extract(j.value,'$.attach'),"
                "       (SELECT 1 FROM memory_blocks b WHERE b.id=json_extract(j.value,'$.attach')"
                "          AND (?2 IS NULL OR EXISTS (SELECT 1 FROM agent_memory_blocks a"
                "               WHERE a.block_id=b.id AND a.agent_name=?2)))"
                " FROM json_each(?1,'$.memory_blocks') j", -1, &ml, NULL) == SQLITE_OK) {
            sqlite3_bind_text(ml, 1, json, -1, SQLITE_STATIC);
            if (creator) sqlite3_bind_text(ml, 2, creator, -1, SQLITE_STATIC);
            while (rc == 0 && sqlite3_step(ml) == SQLITE_ROW) {
                const char *lbl = (const char *)sqlite3_column_text(ml, 0);
                if (sqlite3_column_type(ml, 1) != SQLITE_NULL) {
                    if (sqlite3_column_type(ml, 2) != SQLITE_INTEGER ||
                        sqlite3_column_type(ml, 3) == SQLITE_NULL)
                        rc = failf(err, "memory block attach '%.31s' is not a block "
                                   "you have — attach takes the id of one of your "
                                   "own blocks%s",
                                   (const char *)sqlite3_column_text(ml, 2), "");
                    continue;
                }
                if (!lbl || !is_valid_name(lbl))
                    rc = failf(err, "memory block label '%.63s' is invalid — "
                               "labels are letters, digits, _ and - only (max "
                               "63 chars, no spaces); rename it and retry%s",
                               lbl && lbl[0] ? lbl : "(missing)", "");
            }
            sqlite3_finalize(ml);
        }
    }

    if (rc == 0 && name_out) { *name_out = name; name = NULL; }
    free(name);
    return rc;
}

int agent_definition_validate(sqlite3 *db, const char *json,
                              const char *creator, char **err) {
    if (err) *err = NULL;
    return validate_inner(db, json, creator, NULL, err);
}

/* Shared apply tail (create and update): overlay declared scalar fields onto
 * the agents row (absent = keep), add declared grants, and re-stamp the
 * approval gate on approval-listed tools. */
static int apply_fields_and_grants(sqlite3 *db, const char *name,
                                   const char *json, GrantOrigin origin,
                                   char **err) {
    sqlite3_stmt *st;
    int rc = 0;
    const char *osql =
        "UPDATE agents SET"
        " description   = COALESCE(json_extract(?2,'$.description'), description),"
        " system_prompt = COALESCE(json_extract(?2,'$.system_prompt'), system_prompt),"
        " sandbox       = COALESCE(json_extract(?2,'$.sandbox'), sandbox),"
        " max_iterations  = COALESCE(json_extract(?2,'$.max_iterations'), max_iterations),"
        " shell_timeout   = COALESCE(json_extract(?2,'$.shell_timeout'), shell_timeout)"
        " WHERE name=?1";
    if (sqlite3_prepare_v2(db, osql, -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, name, -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 2, json, -1, SQLITE_STATIC);
        if (sqlite3_step(st) != SQLITE_DONE) rc = -1;
        sqlite3_finalize(st);
    } else rc = -1;

    /* Routing list: whole-list replace when declared (absent = keep). The
     * declared array IS the resulting order — pos follows array position. */
    if (rc == 0) {
        int has_models = 0;
        if (sqlite3_prepare_v2(db,
                "SELECT json_type(?1,'$.models')='array'", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_text(st, 1, json, -1, SQLITE_STATIC);
            if (sqlite3_step(st) == SQLITE_ROW) has_models = sqlite3_column_int(st, 0);
            sqlite3_finalize(st);
        }
        if (has_models) {
            if (sqlite3_prepare_v2(db,
                    "DELETE FROM agent_models WHERE agent_name=?1"
                    " AND purpose='chat'",
                    -1, &st, NULL) == SQLITE_OK) {
                sqlite3_bind_text(st, 1, name, -1, SQLITE_STATIC);
                if (sqlite3_step(st) != SQLITE_DONE) rc = -1;
                sqlite3_finalize(st);
            } else rc = -1;
            if (rc == 0) {
                if (sqlite3_prepare_v2(db,
                        "INSERT INTO agent_models(agent_name, model_id, pos)"
                        " SELECT ?1, value, key FROM json_each(?2,'$.models')",
                        -1, &st, NULL) == SQLITE_OK) {
                    sqlite3_bind_text(st, 1, name, -1, SQLITE_STATIC);
                    sqlite3_bind_text(st, 2, json, -1, SQLITE_STATIC);
                    if (sqlite3_step(st) != SQLITE_DONE) rc = -1;
                    sqlite3_finalize(st);
                } else rc = -1;
            }
        }
    }

    for (size_t i = 0; rc == 0 && i < GRANT_KIND_COUNT; i++)
        rc = grants_walk(db, json, name, NULL, 1, i, origin, err);

    /* Approval-required tools keep their gate however they were granted. */
    if (rc == 0) {
        char *approval_list = config_get(db, "agent_approval_tools");
        if (approval_list) {
            if (sqlite3_prepare_v2(db,
                    "UPDATE grants SET approval_mode='always' WHERE agent_name=?1"
                    " AND kind='tool' AND value IN (SELECT value FROM json_each(?2))",
                    -1, &st, NULL) == SQLITE_OK) {
                sqlite3_bind_text(st, 1, name, -1, SQLITE_STATIC);
                sqlite3_bind_text(st, 2, approval_list, -1, SQLITE_STATIC);
                sqlite3_step(st);
                sqlite3_finalize(st);
            }
            free(approval_list);
        }
    }
    return rc;
}

int agent_definition_apply(sqlite3 *db, const char *json, const char *creator,
                           const char *agents_dir, GrantOrigin origin,
                           char **err) {
    if (err) *err = NULL;
    if (!origin.source) return fail(err, "no grant origin");
    char *name = NULL;
    if (validate_inner(db, json, creator, &name, err) != 0)
        return -1;

    if (sqlite3_exec(db, "BEGIN IMMEDIATE", NULL, NULL, NULL) != SQLITE_OK) {
        free(name);
        return fail(err, "cannot begin transaction");
    }

    int rc = 0;
    char *clone = jext(db, json, "$.clone_from");
    sqlite3_stmt *st;

    if (clone && clone[0]) {
        /* Copy row, grants, and extension attachments; overlay below.
         * created_by is the creator, never the source's — provenance
         * doesn't clone. */
        static const char *copies[] = {
            ("INSERT INTO agents(name, created_by,"
             " system_prompt, description, max_iterations, max_output_tokens,"
             " shell_timeout, shell_path, sandbox)"
             " SELECT ?1, ?3, system_prompt, description,"
             "  max_iterations, max_output_tokens, shell_timeout, shell_path,"
             "  sandbox FROM agents WHERE name=?2"),
            /* The copies are new rows of a new agent: their origin is this
             * creation, never the source agent's history. */
            ("INSERT OR IGNORE INTO grants(agent_name, kind, value, approval_mode,"
             " expires_at, source, approval_id)"
             " SELECT ?1, kind, value, approval_mode, expires_at, ?4, ?5 FROM grants"
             " WHERE agent_name=?2"),
            ("INSERT OR IGNORE INTO agent_extensions(agent_name, extension_name, enabled)"
             " SELECT ?1, extension_name, enabled FROM agent_extensions WHERE agent_name=?2"),
            /* Every purpose, effort, trim numbers and cache lifetime included:
             * a clone is a copy of the whole routing setup (a clone sub-agent
             * inherits its parent's cache marker, accepted — decision 25). */
            ("INSERT INTO agent_models(agent_name, purpose, model_id, pos, reasoning_effort,"
             " trim_threshold, prune_target, cache_lifetime, reasoning_display)"
             " SELECT ?1, purpose, model_id, pos, reasoning_effort, trim_threshold,"
             " prune_target, cache_lifetime, reasoning_display FROM agent_models"
             " WHERE agent_name=?2"),
        };
        for (size_t i = 0; rc == 0 && i < 4; i++) {
            if (sqlite3_prepare_v2(db, copies[i], -1, &st, NULL) != SQLITE_OK) { rc = -1; break; }
            sqlite3_bind_text(st, 1, name, -1, SQLITE_STATIC);
            sqlite3_bind_text(st, 2, clone, -1, SQLITE_STATIC);
            if (i == 0) {
                if (creator) sqlite3_bind_text(st, 3, creator, -1, SQLITE_STATIC);
                else sqlite3_bind_null(st, 3);
            }
            if (i == 1) {
                sqlite3_bind_text(st, 4, origin.source, -1, SQLITE_STATIC);
                if (origin.approval_id > 0) sqlite3_bind_int64(st, 5, origin.approval_id);
                else sqlite3_bind_null(st, 5);
            }
            if (sqlite3_step(st) != SQLITE_DONE) rc = -1;
            sqlite3_finalize(st);
        }
    } else {
        if (sqlite3_prepare_v2(db, "INSERT INTO agents(name, created_by) VALUES(?1,?2)",
                               -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_text(st, 1, name, -1, SQLITE_STATIC);
            if (creator) sqlite3_bind_text(st, 2, creator, -1, SQLITE_STATIC);
            else sqlite3_bind_null(st, 2);
            if (sqlite3_step(st) != SQLITE_DONE) rc = -1;
            sqlite3_finalize(st);
        } else rc = -1;
    }

    /* Baseline grants — only when the definition is SILENT on tools, and
     * never for clones (the copied set is the baseline). Specified means
     * exhaustive (Livermore thread 5): the approval doc renders
     * $.grants.tools as the toolset, so apply must not union unshown
     * authority underneath — approval #38 showed 18 tools and granted 29. */
    if (rc == 0 && !(clone && clone[0])) {
        int declared_tools = 0;
        if (sqlite3_prepare_v2(db,
                "SELECT json_type(?1,'$.grants.tools') IS NOT NULL",
                -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_text(st, 1, json, -1, SQLITE_STATIC);
            if (sqlite3_step(st) == SQLITE_ROW)
                declared_tools = sqlite3_column_int(st, 0);
            sqlite3_finalize(st);
        }
        if (!declared_tools)
            agent_grant_defaults(db, name, origin);
    }
    if (rc == 0)
        rc = apply_fields_and_grants(db, name, json, origin, err);

    /* Routing list provenance (R2): declared list applied above; otherwise
     * inherit the creator's list verbatim. An agent that would end up with
     * no list is refused here, at creation — not left to fail at runtime. */
    if (rc == 0) {
        if (sqlite3_prepare_v2(db,
                "INSERT INTO agent_models(agent_name, model_id, pos)"
                " SELECT ?1, model_id, pos FROM agent_models"
                " WHERE agent_name=?2 AND purpose='chat'"
                " AND NOT EXISTS (SELECT 1 FROM agent_models"
                "                 WHERE agent_name=?1 AND purpose='chat')",
                -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_text(st, 1, name, -1, SQLITE_STATIC);
            if (creator) sqlite3_bind_text(st, 2, creator, -1, SQLITE_STATIC);
            else sqlite3_bind_null(st, 2);
            if (sqlite3_step(st) != SQLITE_DONE) rc = -1;
            sqlite3_finalize(st);
        } else rc = -1;
        if (rc == 0) {
            sqlite3_stmt *ck;
            int have = 0;
            if (sqlite3_prepare_v2(db,
                    "SELECT 1 FROM agent_models WHERE agent_name=?1"
                    " AND purpose='chat' LIMIT 1",
                    -1, &ck, NULL) == SQLITE_OK) {
                sqlite3_bind_text(ck, 1, name, -1, SQLITE_STATIC);
                have = sqlite3_step(ck) == SQLITE_ROW;
                sqlite3_finalize(ck);
            }
            if (!have)
                rc = fail(err, "definition needs 'models' (an ordered array of "
                          "registered model ids) — there is no creator list to "
                          "inherit");
        }
    }

    /* Declared + default extension attachments. */
    if (rc == 0) {
        if (sqlite3_prepare_v2(db,
                "INSERT OR IGNORE INTO agent_extensions(agent_name, extension_name, enabled)"
                " SELECT ?1, value, 1 FROM json_each(COALESCE(json_extract(?2,'$.extensions'),'[]'))",
                -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_text(st, 1, name, -1, SQLITE_STATIC);
            sqlite3_bind_text(st, 2, json, -1, SQLITE_STATIC);
            if (sqlite3_step(st) != SQLITE_DONE) rc = -1;
            sqlite3_finalize(st);
        } else rc = -1;
    }
    if (rc == 0)
        agent_attach_default_extensions(db, name);

    if (rc == 0)
        memory_blocks_seed(db, name, json);

    /* Every agent gets a disabled 'heartbeat' bare-wake job it can later
     * enable (the seeding infrastructure is the point, not the cadence).
     * Best-effort: a seed failure must not roll back agent creation. */
    if (rc == 0)
        cron_seed_heartbeat(db, name);

    if (sqlite3_exec(db, rc == 0 ? "COMMIT" : "ROLLBACK", NULL, NULL, NULL) != SQLITE_OK)
        rc = -1;

    if (rc == 0 && agents_dir && agents_dir[0]) {
        char ws[PATH_MAX];
        snprintf(ws, sizeof(ws), "%s/%s/workspace", agents_dir, name);
        if (util_mkdir_p(ws) != 0)
            /* Non-fatal: workspace_init recreates on first use. */
            rc = 0;
    }

    if (rc != 0 && err && !*err) *err = strdup("agent definition apply failed");
    free(clone);
    free(name);
    return rc;
}

void agent_attach_default_extensions(sqlite3 *db, const char *name) {
    char *defexts = config_get(db, "agent_default_extensions");
    if (!defexts) return;
    sqlite3_stmt *st;
    if (sqlite3_prepare_v2(db,
            "INSERT OR IGNORE INTO agent_extensions(agent_name, extension_name, enabled)"
            " SELECT ?1, value, 1 FROM json_each(?2)"
            " WHERE json_valid(?2) AND value IN (SELECT name FROM extensions)",
            -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, name, -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 2, defexts, -1, SQLITE_STATIC);
        sqlite3_step(st);
        sqlite3_finalize(st);
    }
    free(defexts);
}

/* ── update: overlay an existing agent (specs/self-configuration.md) ──
 * Same caps as creation, applied against the caller; authorization is
 * creator-or-self (agents.created_by). Grants are additive-only — removing
 * a child's grant is an operator act. Self grant expansion via this path is
 * a no-op by construction (grants ⊆ caller's own), so escalation stays
 * exclusively with request_changes. */

/* Absent field = keep, so a typo'd key would silently no-op — reject
 * anything outside the whitelist instead. */
#define UPDATE_KEYS_SQL \
    "('name','description','system_prompt','models'," \
    "'sandbox','max_iterations','shell_timeout','grants','reason')"

static int update_validate_inner(sqlite3 *db, const char *json,
                                 const char *caller, char **err) {
    if (!db || !json) return fail(err, "no update document");
    if (!caller || !caller[0]) return fail(err, "no calling agent");

    sqlite3_stmt *st;
    int ok = 0;
    if (sqlite3_prepare_v2(db, "SELECT json_valid(?1)", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, json, -1, SQLITE_STATIC);
        if (sqlite3_step(st) == SQLITE_ROW) ok = sqlite3_column_int(st, 0);
        sqlite3_finalize(st);
    }
    if (!ok) return fail(err, "update document is not valid JSON");

    char *name = jext(db, json, "$.name");
    if (!name || !name[0]) { free(name); return fail(err, "update missing 'name'"); }

    /* Authorization: the target must exist and be the caller or its child. */
    int authorized = -1;
    if (sqlite3_prepare_v2(db,
            "SELECT (name=?2 OR created_by=?2) FROM agents WHERE name=?1",
            -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, name, -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 2, caller, -1, SQLITE_STATIC);
        if (sqlite3_step(st) == SQLITE_ROW) authorized = sqlite3_column_int(st, 0);
        sqlite3_finalize(st);
    }
    if (authorized < 0) {
        failf(err, "agent '%s' does not exist%s", name, "");
        free(name); return -1;
    }
    if (!authorized) {
        failf(err, "not authorized to update '%s' — only the agent itself "
              "or its creator may%s", name, "");
        free(name); return -1;
    }
    free(name);

    /* Shape checks, one query each — typo-hostile like request_changes. */
    static const struct { const char *sql; const char *msg; } checks[] = {
        { "SELECT key FROM json_each(?1) WHERE key NOT IN " UPDATE_KEYS_SQL,
          "unknown field '%s' — absent fields keep their value, so a typo "
          "would silently change nothing%s" },
        { "SELECT key FROM json_each(?1) WHERE key IN"
          " ('max_iterations','shell_timeout')"
          " AND (type!='integer' OR atom<=0)",
          "'%s' must be a positive integer%s" },
        { "SELECT key FROM json_each(?1) WHERE key IN"
          " ('description','system_prompt',"
          "  'sandbox','reason') AND type!='text'",
          "'%s' must be a string%s" },
        { "SELECT 1 FROM json_each(?1)"
          " WHERE key NOT IN ('name','reason') LIMIT 1",
          NULL /* inverted: no row = nothing to update */ },
    };
    for (size_t i = 0; i < sizeof(checks) / sizeof(checks[0]); i++) {
        if (sqlite3_prepare_v2(db, checks[i].sql, -1, &st, NULL) != SQLITE_OK)
            return fail(err, "update validation query failed");
        sqlite3_bind_text(st, 1, json, -1, SQLITE_STATIC);
        int row = (sqlite3_step(st) == SQLITE_ROW);
        char *offender = NULL;
        if (row) {
            const char *v = (const char *)sqlite3_column_text(st, 0);
            if (v) offender = strdup(v);
        }
        sqlite3_finalize(st);
        if (checks[i].msg == NULL) {
            free(offender);
            if (!row) return fail(err, "nothing to update — set at least one field");
        } else if (row) {
            failf(err, checks[i].msg, offender ? offender : "?", "");
            free(offender);
            return -1;
        } else {
            free(offender);
        }
    }

    /* Caps, both applied against the caller (creator-or-self alike). */
    char *sandbox = jext(db, json, "$.sandbox");
    int rc = sandbox_capped(db, sandbox, caller, err);
    free(sandbox);
    for (size_t i = 0; rc == 0 && i < GRANT_KIND_COUNT; i++)
        rc = grants_walk(db, json, NULL, caller, 0, i, GRANT_ORIGIN(NULL, 0), err);
    if (rc == 0)
        rc = models_check(db, json, caller, err);
    return rc;
}

int agent_definition_update_validate(sqlite3 *db, const char *json,
                                     const char *caller, char **err) {
    if (err) *err = NULL;
    return update_validate_inner(db, json, caller, err);
}

int agent_definition_update_apply(sqlite3 *db, const char *json,
                                  const char *caller, int64_t approval_id,
                                  char **err) {
    if (err) *err = NULL;
    /* Re-validate at apply: authorization or caps may have shifted between
     * park and approval (rename, expired grants). */
    if (update_validate_inner(db, json, caller, err) != 0)
        return -1;

    char *name = jext(db, json, "$.name");
    if (!name) return fail(err, "update missing 'name'");

    if (sqlite3_exec(db, "BEGIN IMMEDIATE", NULL, NULL, NULL) != SQLITE_OK) {
        free(name);
        return fail(err, "cannot begin transaction");
    }

    /* Grants an update adds are an approved change to an existing agent. */
    int rc = apply_fields_and_grants(db, name, json,
                                     GRANT_ORIGIN("approval", approval_id), err);

    if (sqlite3_exec(db, rc == 0 ? "COMMIT" : "ROLLBACK", NULL, NULL, NULL) != SQLITE_OK)
        rc = -1;
    if (rc != 0 && err && !*err) *err = strdup("agent update apply failed");
    free(name);
    return rc;
}
