#define _POSIX_C_SOURCE 200809L
#include "tool_extension.h"
#include "approval.h"
#include "db.h"
#include "extension_manifest.h"
#include "tool_args.h"
#include "util.h"
#include <dirent.h>
#include <limits.h>
#include <sys/stat.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* A safe extension name: non-empty, no path separators, no parent refs. The
 * draft directory <workspace>/extensions/<name> is derived from it, so a bad
 * name must never escape the workspace. */
static int valid_name(const char *n) {
    if (!n || !n[0]) return 0;
    if (strchr(n, '/') || strchr(n, '\\') || strstr(n, "..")) return 0;
    return 1;
}

static const char *sql_text(Arena *a, sqlite3 *db, const char *sql,
                            const char *a1, const char *a2, const char *a3);

/* ── extension_promote ──────────────────────────────────────────────── */

/* Enumerate a validated bundle's declared contents for the approval prompt:
 * "adds N tools, M hooks, ..." plus agent names/sandboxes. */
static const char *extension_manifest_enumerate(Arena *a, sqlite3 *db,
                                                const char *bundle_dir) {
    char mpath[2*PATH_MAX];
    snprintf(mpath, sizeof(mpath), "%s/extension.json", bundle_dir);
    char *manifest = util_read_file(mpath, NULL);
    if (!manifest) return "(unreadable manifest)";
    /* Aggregate cap: per-value clipping alone let a many-key manifest produce
     * a ~45KB approval doc nobody reads. The whole summary is clipped once at
     * the end — a summary an approver cannot finish is not surfacing. */
    const char *out = sql_text(a, db,
        "WITH s(t) AS (SELECT 'adds '"
        " || json_array_length(COALESCE(json_extract(?1,'$.tools'),'[]')) || ' tools, '"
        " || json_array_length(COALESCE(json_extract(?1,'$.hooks'),'[]')) || ' hooks, '"
        " || json_array_length(COALESCE(json_extract(?1,'$.scripts'),'[]')) || ' scripts, '"
        " || json_array_length(COALESCE(json_extract(?1,'$.skills'),'[]')) || ' skills, '"
        " || json_array_length(COALESCE(json_extract(?1,'$.config'),'[]')) || ' config keys'"
        /* Name the keys AND their defaults, not just the count: a knob like
         * egress_hosts decides where the extension may talk to, and neither
         * 'adds 1 config keys' nor '[egress_hosts]' tells an approver that it
         * arrives preset to somebody else's host. Secret defaults are elided
         * (the approval prompt is not a place to print credentials) and long
         * ones clipped, so a manifest cannot drown the summary. */
        " || COALESCE((SELECT ' [' || group_concat("
        "      json_extract(value,'$.key') ||"
        "      CASE WHEN COALESCE(json_extract(value,'$.secret'),0) THEN '=<secret>'"
        "           WHEN COALESCE(json_extract(value,'$.default'),'') = '' THEN ''"
        "           ELSE '=' || substr(json_extract(value,'$.default'),1,80) END,"
        "      ', ') || ']'"
        "    FROM json_each(json_extract(?1,'$.config'))), '') || ', '"
        " || json_array_length(COALESCE(json_extract(?1,'$.agents'),'[]')) || ' agents'"
        " || COALESCE((SELECT ' (' || group_concat("
        "      json_extract(value,'$.name') || ':' ||"
        "      COALESCE(json_extract(value,'$.sandbox'),'standard'), ', ') || ')'"
        "    FROM json_each(json_extract(?1,'$.agents'))), '')"
        " || CASE WHEN json_extract(?1,'$.channel') IS NOT NULL"
        "         THEN ', 1 channel' ELSE '' END"
        /* Per tool: the declared hosts and the parameter schema. Hosts because
         * a promoted declaration REPLACES the agent's grants — promotion is
         * the only moment a human sees "this tool talks to X". The schema
         * because narrowness lives in the parameter surface, and only a human
         * can tell slack_post_message(channel, text) from a credential
         * passthrough like slack_api(method, params); no validator can. */
        " || COALESCE((SELECT char(10) || group_concat("
        "      '  - ' || COALESCE(json_extract(tj.value,'$.name'),'(unnamed)') ||"
        "      ' hosts=' || COALESCE((SELECT '[' || group_concat(h.value,',') || ']'"
        "                             FROM json_each(COALESCE(json_extract(tj.value,'$.hosts'),'[]')) h),"
        "                            '(none — runs under your host grants)') ||"
        /* Droppable is what a hook may take out of a session's
         * history; a tool that acts must not carry it. */
        "      CASE WHEN json_extract(tj.value,'$.droppable') THEN ' droppable' ELSE '' END ||"
        "      ' params=' || substr(COALESCE(json_extract(tj.value,'$.parameters'),'{}'),1,400),"
        "      char(10))"
        "    FROM json_each(COALESCE(json_extract(?1,'$.tools'),'[]')) tj), '')"
        /* Per hook: a count says nothing. A hook is a script that runs,
         * unasked, at a moment of every session of an agent with this
         * extension, sees the session, and — when the session waits for it —
         * may edit it: everything turn_edit_apply allows, said plainly,
         * because promotion is the only approval it ever gets
         * (specs/hooks.md, specs/turn-edit.md). check_hook_events has vetted
         * the fields by now. */
        " || COALESCE((SELECT char(10) || group_concat("
        "      '  - hook ' || COALESCE(json_extract(hj.value,'$.event'),'?') || ' ' ||"
        "      COALESCE(json_extract(hj.value,'$.handler'),'?') || ': ' ||"
        "      CASE json_extract(hj.value,'$.event')"
        "        WHEN 'Stop' THEN 'runs after every turn'"
        "        WHEN 'SubagentStop' THEN 'runs after every turn of a sub-agent'"
        "        WHEN 'ContextThreshold'"
        "          THEN 'runs after any step of a turn, mid-turn or at its end, when the'"
        "               || ' session has grown past its trim threshold'"
        "        WHEN 'CacheExpiring'"
        "          THEN 'runs on a session left idle while its prompt cache is about to'"
        "               || ' lapse'"
        "        ELSE 'runs' END ||"
        "      CASE WHEN COALESCE(json_extract(hj.value,'$.async'),0)"
        "           THEN ' and reads the session; not waited for, cannot change it'"
        "           ELSE ', reads the session, and may change what the agent remembers of'"
        "                || ' it: rewrite any message (yours or the agent''s) and the'"
        "                || ' arguments of any tool call, drop tool calls and replace their'"
        "                || ' results, add notes, and drop whole turns or replace them with'"
        "                || ' a summary it writes (the originals are kept, out of the'"
        "                || ' agent''s sight); the session waits for it' END ||"
        "      COALESCE(' (at most ' || json_extract(hj.value,'$.timeout') || ' s)', '') ||"
        /* ...and how much of the conversation it reads: the newest turn
         * alone, or that and some or all of what came before. */
        "      '. It is sent the newest turn' ||"
        "      CASE COALESCE(json_extract(hj.value,'$.input.history'),'none')"
        "        WHEN 'none' THEN ''"
        "        WHEN 'all' THEN ' and the whole conversation before it'"
        "        WHEN 1 THEN ' and the turn before it'"
        "        ELSE ' and the last ' || json_extract(hj.value,'$.input.history')"
        "             || ' turns before it' END ||"
        "      CASE WHEN COALESCE(json_extract(hj.value,'$.input.history'),'none')"
        "                IS NOT 'none'"
        "            AND json_extract(hj.value,'$.input.history_results') = 0"
        "           THEN ' (their tool results without the text)' ELSE '' END ||"
        "      COALESCE(', at most ' || json_extract(hj.value,'$.input.max_bytes')"
        "               || ' bytes', ''),"
        "      char(10))"
        "    FROM json_each(COALESCE(json_extract(?1,'$.hooks'),'[]')) hj), ''))"
        "SELECT CASE WHEN length(t) > 4000"
        "            THEN substr(t,1,4000) || char(10) || '… (summary clipped)'"
        "            ELSE t END FROM s",
        manifest, NULL, NULL);
    free(manifest);
    return out ? out : "(enumeration failed)";
}

/* The call's work, on the call's arena (tool_arena_call owns it and copies
 * the result out). TOOL_NO_RESULT is "parked". */
static const char *promote_work(Arena *a, const char *arguments,
                                void *user_data, int *is_error) {
    ToolExtensionCtx *ctx = (ToolExtensionCtx *)user_data;
    if (!ctx || !ctx->db) return tool_fail_a(a, is_error, "error: extension_promote unavailable");

    const char *name = tool_args_str_a(a, ctx->db, arguments, "name");
    if (!valid_name(name))
        return tool_fail_a(a, is_error, "error: 'name' is required (no path separators)");

    const char *ws = (ctx->workspace && ctx->workspace[0]) ? ctx->workspace : ".";
    char bundle[PATH_MAX], namebuf[256];
    snprintf(bundle, sizeof(bundle), "%s/extensions/%s", ws, name);
    snprintf(namebuf, sizeof(namebuf), "%s", name);

    /* Eager validation: a bundle that can't install never parks. */
    char *err = NULL;
    int invalid = extension_manifest_validate(bundle, &err) != 0;
    const char *why = arena_strdup(a, err);
    free(err);
    if (invalid)
        return tool_fail_a(a, is_error, "error: promote failed: %s", why ? why : "unknown");

    /* Park an apply-approval carrying the bundle path + enumerated contents
     * so the approver sees what registers before any code does. */
    const char *summary = extension_manifest_enumerate(a, ctx->db, bundle);
    const char *args = sql_text(a, ctx->db,
        "SELECT json_object('name',?1,'bundle',?2,'summary',?3)",
        namebuf, bundle, summary);
    if (!args) return tool_fail_a(a, is_error, "error: failed to build approval args");

    /* A failed allocation reads as an absent summary; park nothing built on
     * one. The arena is spent, so the refusal is a literal. */
    if (a->oom) {
        *is_error = 1;
        return "error: out of memory";
    }
    int64_t aid = approval_create(ctx->db, ctx->session_id,
        ctx->current_tool_call_id, "extension_promote", APPROVAL_PARK_REQUIRED,
        args, "apply");
    if (aid < 0) return tool_fail_a(a, is_error, "error: failed to create approval");
    session_set_state(ctx->db, ctx->session_id, "awaiting_approval");
    return TOOL_NO_RESULT;
}

static char *tool_extension_promote_handler(const char *arguments, void *user_data, int *is_error) {
    return tool_arena_call(promote_work, arguments, user_data, is_error);
}

/* ── extension_publish ──────────────────────────────────────────────── */

static const char *publish_work(Arena *a, const char *arguments,
                                void *user_data, int *is_error) {
    ToolExtensionCtx *ctx = (ToolExtensionCtx *)user_data;
    if (!ctx || !ctx->db) return tool_fail_a(a, is_error, "error: extension_publish unavailable");

    const char *name = tool_args_str_a(a, ctx->db, arguments, "name");
    if (!valid_name(name))
        return tool_fail_a(a, is_error, "error: 'name' is required");

    sqlite3_stmt *st;
    if (sqlite3_prepare_v2(ctx->db,
            "UPDATE extensions SET published=1 WHERE name=?1 AND owner_agent=?2",
            -1, &st, NULL) != SQLITE_OK)
        return tool_fail_a(a, is_error, "error: publish failed (db)");
    sqlite3_bind_text(st, 1, name, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 2, ctx->agent_name, -1, SQLITE_STATIC);
    int step = sqlite3_step(st);
    sqlite3_finalize(st);
    if (step != SQLITE_DONE) return tool_fail_a(a, is_error, "error: publish failed (db)");
    if (sqlite3_changes(ctx->db) == 0)
        return tool_fail_a(a, is_error, "error: extension '%s' not found or not owned by you", name);
    return tool_errf_a(a, "published extension '%s'; other agents can now attach it.", name);
}

static char *tool_extension_publish_handler(const char *arguments, void *user_data, int *is_error) {
    return tool_arena_call(publish_work, arguments, user_data, is_error);
}

/* ── extension_attach ───────────────────────────────────────────────── */

static const char *attach_work(Arena *a, const char *arguments,
                               void *user_data, int *is_error) {
    ToolExtensionCtx *ctx = (ToolExtensionCtx *)user_data;
    if (!ctx || !ctx->db) return tool_fail_a(a, is_error, "error: extension_attach unavailable");

    const char *name = tool_args_str_a(a, ctx->db, arguments, "name");
    if (!valid_name(name))
        return tool_fail_a(a, is_error, "error: 'name' is required");

    /* Trust boundary: attach only a published extension, or one you own. */
    sqlite3_stmt *st;
    if (sqlite3_prepare_v2(ctx->db,
            "SELECT 1 FROM extensions WHERE name=?1 AND (published=1 OR owner_agent=?2)",
            -1, &st, NULL) != SQLITE_OK)
        return tool_fail_a(a, is_error, "error: attach failed (db)");
    sqlite3_bind_text(st, 1, name, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 2, ctx->agent_name, -1, SQLITE_STATIC);
    int visible = (sqlite3_step(st) == SQLITE_ROW);
    sqlite3_finalize(st);
    if (!visible)
        return tool_fail_a(a, is_error, "error: extension '%s' is not published and not owned by you", name);

    if (sqlite3_prepare_v2(ctx->db,
            "INSERT INTO agent_extensions(agent_name, extension_name, enabled) "
            "VALUES(?1, ?2, 1) "
            "ON CONFLICT(agent_name, extension_name) DO UPDATE SET enabled=1",
            -1, &st, NULL) != SQLITE_OK)
        return tool_fail_a(a, is_error, "error: attach failed (db)");
    sqlite3_bind_text(st, 1, ctx->agent_name, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 2, name, -1, SQLITE_STATIC);
    int step = sqlite3_step(st);
    sqlite3_finalize(st);
    if (step != SQLITE_DONE) return tool_fail_a(a, is_error, "error: attach failed (db)");
    return tool_errf_a(a, "attached extension '%s' to agent '%s'; its tools are callable "
                       "once granted (attach does not grant — use request_config).",
                       name, ctx->agent_name);
}

static char *tool_extension_attach_handler(const char *arguments, void *user_data, int *is_error) {
    return tool_arena_call(attach_work, arguments, user_data, is_error);
}

/* ── extension_list ─────────────────────────────────────────────────── */

static const char *list_work(Arena *a, const char *arguments,
                             void *user_data, int *is_error) {
    (void)arguments;
    ToolExtensionCtx *ctx = (ToolExtensionCtx *)user_data;
    if (!ctx || !ctx->db) return tool_fail_a(a, is_error, "error: extension_list unavailable");

    /* Extensions visible to this agent (owned or published), each annotated
     * with whether the agent currently has it attached. Built with JSON1. */
    sqlite3_stmt *st;
    if (sqlite3_prepare_v2(ctx->db,
            "SELECT json_group_array(json_object("
            "  'name', e.name, 'owner', COALESCE(e.owner_agent,'system'), 'published', e.published, "
            "  'version', e.version, "
            "  'attached', EXISTS(SELECT 1 FROM agent_extensions ae "
            "      WHERE ae.extension_name=e.name AND ae.agent_name=?1 AND ae.enabled=1))) "
            "FROM extensions e "
            "WHERE e.published=1 OR e.owner_agent=?1",
            -1, &st, NULL) != SQLITE_OK)
        return tool_fail_a(a, is_error, "error: list failed (db)");
    sqlite3_bind_text(st, 1, ctx->agent_name, -1, SQLITE_STATIC);
    const char *out = NULL;
    if (sqlite3_step(st) == SQLITE_ROW)
        out = arena_strdup(a, (const char *)sqlite3_column_text(st, 0));
    sqlite3_finalize(st);
    return out ? out : "[]";
}

static char *tool_extension_list_handler(const char *arguments, void *user_data, int *is_error) {
    return tool_arena_call(list_work, arguments, user_data, is_error);
}

/* ── extension_fork ─────────────────────────────────────────────────── */

/* Read <bundle>/extension.json if present, else NULL. */
static char *read_manifest(const char *bundle) {
    char mpath[2*PATH_MAX];
    snprintf(mpath, sizeof(mpath), "%s/extension.json", bundle);
    size_t len = 0;
    return util_read_file(mpath, &len);
}

/* One-row/one-text-column SQL helper (JSON1 as the JSON builder). */
static const char *sql_text(Arena *a, sqlite3 *db, const char *sql,
                            const char *a1, const char *a2, const char *a3) {
    sqlite3_stmt *s;
    if (sqlite3_prepare_v2(db, sql, -1, &s, NULL) != SQLITE_OK) return NULL;
    if (a1) sqlite3_bind_text(s, 1, a1, -1, SQLITE_STATIC);
    if (a2) sqlite3_bind_text(s, 2, a2, -1, SQLITE_STATIC);
    if (a3) sqlite3_bind_text(s, 3, a3, -1, SQLITE_STATIC);
    const char *out = NULL;
    if (sqlite3_step(s) == SQLITE_ROW)
        out = arena_strdup(a, (const char *)sqlite3_column_text(s, 0));
    sqlite3_finalize(s);
    return out;
}

/* Copy a registered extension's bundle into the agent's workspace as a draft
 * (workspace/extensions/<as>), so system-owned extensions like telegram can
 * be developed without touching the shared store — that stays the pristine
 * copy. The manifest name is rewritten to the fork's name, so a later
 * extension_promote registers the fork as its own extension instead of
 * colliding with the original. */
static const char *fork_work(Arena *a, const char *arguments,
                             void *user_data, int *is_error) {
    ToolExtensionCtx *ctx = (ToolExtensionCtx *)user_data;
    if (!ctx || !ctx->db) return tool_fail_a(a, is_error, "error: extension_fork unavailable");

    const char *name = tool_args_str_a(a, ctx->db, arguments, "name");
    const char *as = tool_args_str_a(a, ctx->db, arguments, "as");
    char asbuf[128];
    if (!as || !as[0]) {
        snprintf(asbuf, sizeof(asbuf), "%s-fork", name ? name : "");
        as = asbuf;
    }
    if (!valid_name(name) || !valid_name(as))
        return tool_fail_a(a, is_error, "error: 'name' (and optional 'as') must be plain names, no path separators");

    /* Resolve + visibility: published, or owned by this agent. */
    sqlite3_stmt *s;
    char src[PATH_MAX] = "";
    int visible = 0;
    if (sqlite3_prepare_v2(ctx->db,
            "SELECT path, published, COALESCE(owner_agent,'')"
            " FROM extensions WHERE name=?;", -1, &s, NULL) == SQLITE_OK) {
        sqlite3_bind_text(s, 1, name, -1, SQLITE_STATIC);
        if (sqlite3_step(s) == SQLITE_ROW) {
            const char *p = (const char *)sqlite3_column_text(s, 0);
            if (p) snprintf(src, sizeof(src), "%s", p);
            int published = sqlite3_column_int(s, 1);
            const char *owner = (const char *)sqlite3_column_text(s, 2);
            visible = published ||
                      (owner && ctx->agent_name && strcmp(owner, ctx->agent_name) == 0);
        }
        sqlite3_finalize(s);
    }
    if (!src[0])
        return tool_fail_a(a, is_error, "error: extension '%s' is not registered", name);
    if (!visible)
        return tool_fail_a(a, is_error, "error: extension '%s' is not visible to you "
                           "(not published or yours)", name);

    const char *ws = (ctx->workspace && ctx->workspace[0]) ? ctx->workspace : ".";
    char dest[PATH_MAX];
    snprintf(dest, sizeof(dest), "%s/extensions/%s", ws, as);
    struct stat st;
    if (stat(dest, &st) == 0)
        return tool_fail_a(a, is_error, "error: draft '%s' already exists at extensions/%s", as, as);
    /* A failed allocation reads as an absent argument; write no draft built
     * on one. The arena is spent, so the refusal is a literal. */
    if (a->oom) {
        *is_error = 1;
        return "error: out of memory";
    }
    if (util_mkdir_p(dest) != 0)
        return tool_fail_a(a, is_error, "error: cannot create %s", dest);

    /* Flat copy of regular files (bundles are flat: handler .qjs + json). */
    DIR *d = opendir(src);
    if (!d) return tool_fail_a(a, is_error, "error: cannot read source bundle %s", src);
    int copied = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.') continue;
        char sp[2*PATH_MAX], dp[2*PATH_MAX];
        snprintf(sp, sizeof(sp), "%s/%s", src, de->d_name);
        snprintf(dp, sizeof(dp), "%s/%s", dest, de->d_name);
        if (stat(sp, &st) != 0 || !S_ISREG(st.st_mode)) continue;
        if (util_copy_file(sp, dp, 0644) == 0) copied++;
    }
    closedir(d);
    if (copied == 0)
        return tool_fail_a(a, is_error, "error: source bundle %s had no files", src);

    /* Manifest: rewrite the name so a later promote registers the fork as
     * its own extension. Every registered extension has a real manifest
     * (extension_install requires one), so a missing one is an error. */
    char *manifest = read_manifest(dest);
    if (!manifest)
        return tool_fail_a(a, is_error, "error: source bundle %s has no extension.json", src);
    const char *rewritten = sql_text(a, ctx->db, "SELECT json_set(?1,'$.name',?2);",
                                     manifest, as, NULL);
    free(manifest);
    if (rewritten) {
        char mpath[2*PATH_MAX];
        snprintf(mpath, sizeof(mpath), "%s/extension.json", dest);
        FILE *f = fopen(mpath, "w");
        if (f) { fputs(rewritten, f); fclose(f); }
    }

    return tool_errf_a(a, "forked extension '%s' into workspace draft extensions/%s "
                       "(%d files). Edit it there; test a channel fork offline with "
                       "`cclaw --channel <name> --harness <scenario.json>`; then "
                       "extension_promote name='%s' registers it under your ownership.",
                       name, as, copied, as);
}

static char *tool_extension_fork_handler(const char *arguments, void *user_data, int *is_error) {
    return tool_arena_call(fork_work, arguments, user_data, is_error);
}

/* ── registration ───────────────────────────────────────────────────── */

static const char *NAME_PARAMS =
    "{\"type\":\"object\",\"properties\":{"
    "\"name\":{\"type\":\"string\",\"description\":\"Extension name\"}"
    "},\"required\":[\"name\"]}";

static const char *FORK_PARAMS =
    "{\"type\":\"object\",\"properties\":{"
    "\"name\":{\"type\":\"string\",\"description\":\"Registered extension to fork (published or yours)\"},"
    "\"as\":{\"type\":\"string\",\"description\":\"Draft name for the fork (default <name>-fork)\"}"
    "},\"required\":[\"name\"]}";

static const char *EMPTY_PARAMS =
    "{\"type\":\"object\",\"properties\":{}}";

int tool_extension_register(ToolRegistry *reg, ToolExtensionCtx *ctx) {
    int rc = 0;
    rc |= tools_register(reg, "extension_promote",
        "Promote a draft extension from your workspace (workspace/extensions/<name>) "
        "into the shared store (requires human approval — the approver sees the "
        "bundle's enumerated contents). On approval the manifest's tools/"
        "skills/config/agents register as a real extension owned by you.",
        NAME_PARAMS, tool_extension_promote_handler, ctx);
    rc |= tools_register(reg, "extension_publish",
        "Publish an extension you own so other agents can attach it. Sets the "
        "single publish flag; you must be the owner.",
        NAME_PARAMS, tool_extension_publish_handler, ctx);
    rc |= tools_register(reg, "extension_attach",
        "Attach a visible extension (published, or owned by you) to yourself. "
        "Attach does not grant its tools — request them via request_config.",
        NAME_PARAMS, tool_extension_attach_handler, ctx);
    rc |= tools_register(reg, "extension_list",
        "List extensions visible to you (owned or published), with owner, publish "
        "state, and whether you have each attached. Returns a JSON array.",
        EMPTY_PARAMS, tool_extension_list_handler, ctx);
    rc |= tools_register(reg, "extension_fork",
        "Copy a registered extension's bundle (published or yours) into "
        "your workspace as a draft (extensions/<as>) for development. The manifest "
        "is renamed to the fork, so promoting it later registers a separate "
        "extension — the original stays untouched.",
        FORK_PARAMS, tool_extension_fork_handler, ctx);
    /* Inline tools: apply in-process via ctx->db. */
    tools_set_recipe(reg, "extension_promote", (ToolRecipe){.runner = EXEC_INLINE,
                                                            .null_kind = NULL_PARK});
    tools_set_recipe(reg, "extension_publish", (ToolRecipe){.runner = EXEC_INLINE});
    tools_set_recipe(reg, "extension_attach",  (ToolRecipe){.runner = EXEC_INLINE});
    tools_set_recipe(reg, "extension_list",    (ToolRecipe){.runner = EXEC_INLINE,
                                                            .droppable = 1});
    tools_set_recipe(reg, "extension_fork",    (ToolRecipe){.runner = EXEC_INLINE});
    return rc;
}
