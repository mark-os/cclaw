#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE   /* getifaddrs */
#include "config_registry.h"
#include "db.h"
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "templates.h"

/* The registry. Adding a config key means adding a row here — it then exists
 * on every install with a default and a description, no seed data required. */
static const ConfigDef s_defs[] = {
    { "default_agent",      "Assistant",
      "Agent that owns new unrouted sessions" },
    { "system_prompt",      TPL_DEFAULT_SYSTEM_PROMPT_MD,
      "The base system prompt shared by every agent; an agent's own"
      " system_prompt (its role) follows it. Seeded once at install from the"
      " build's text and then left alone: a later build never rewrites it."
      " 'overridden' here means installed. Clear the value to take the running"
      " build's text" },
    { "max_iterations",     "25",
      "Max tool-loop iterations per turn" },
    { "shell_timeout",      "30",
      "shell_exec timeout in seconds" },
    { "llm_probe_timeout",  "15",
      "Config-apply probe cap in seconds; raise on slow boxes/links so a"
      " false probe failure cannot roll back a healthy config" },
    { "llm_request_timeout", "300",
      "Per-attempt cap in seconds for LLM API requests (turn requests,"
      " transcription); raise on slow links or slow providers" },
    { "job_timeout_max",    "3600",
      "Ceiling on a background job's timeout parameter (seconds); background"
      " calls default to 600s within it. 0 = no ceiling: a job runs for as"
      " long as its call asks (it still ends when the daemon restarts)" },
    { "web_port",           "8080",
      "Embedded web server port" },
    { "web_bind",           "127.0.0.1",
      "Address the web server listens on. 127.0.0.1 = this machine only: reach"
      " it through an SSH tunnel or a reverse proxy. 0.0.0.0 = every interface;"
      " the admin link then crosses the network as plain HTTP, so use that only"
      " on a network you trust. Takes effect at daemon restart" },
    { "web_admin_token",    "",
      "Admin dashboard auth token (auto-generated at daemon start; cclaw dashboard prints the URL)" },
    { "max_history_tokens", "0",
      "History token cap per request (0 = the agent's trim threshold)" },
    { "channel_deaf_timeout", "300",
      "Seconds of received-traffic silence before a live channel runner is"
      " restarted (0 = off; per-channel <ext>.deaf_timeout overrides)" },
    { "cron_min_interval_seconds", "30",
      "Minimum spacing between cron fires (floor on in_seconds/interval_s/"
      "recurring). Default is one daemon tick — fires land within a tick of due" },
    { "cron_max_jobs_per_session", "10",
      "Max cron jobs a session may own (cron_set cap)" },
    { "js_heap_mb",         "8",
      "js_eval/extension QuickJS heap cap in MB, per tool child (1-512). Bounds"
      " one parse: XML.parse costs ~3x the document, JSON.parse ~10x" },
    { "sql_slow_ms",        "100",
      "Slow-query WARN threshold in ms for the SQL trace (0 = disabled)" },
    { "token_rate_limit",   "1000000",
      "Max LLM tokens per hour (0 = unlimited)" },
    { "llm_max_calls_per_tool", "25",
      "Max LLM() completions one JS tool call / cron fire may make"
      " (0 = unlimited; the global ceilings still apply behind it)" },
    { "daily_cost_limit",   "5.00",
      "Max LLM spend in USD over a rolling 24h window (0 = unlimited;"
      " unpriced models cost 0 — token_rate_limit is the universal brake)" },
    { "context_window",     "128000",
      "Global default context window in tokens (overridden per-model in models table)" },
    { "auto_recall",        "0",
      "Automatic memory recall into context (1 = on, 0 = off)" },
    { "recall_max_tokens",  "500",
      "Token budget for auto-recalled memory" },
    { "approval_timeout_sec", "3600",
      "Seconds before a parked approval expires" },
    { "approval_block_sec", "60",
      "Seconds a foreground approval blocks before backgrounding — the window"
      " a decision runs the frozen call in place. 0 = never freeze: the notice"
      " is written inline and the turn continues. A route on an ambient channel"
      " is always 0 (a quiet room reads as a hung bot, so it never holds)" },
    { "approval_max_pending", "3",
      "Max pending approvals per session — further park-worthy calls fail"
      " inline (naming the outstanding ids) until one is decided" },
    { "agent_max_depth",    "2",
      "Max sub-agent nesting depth for launch_agent" },
    { "session_max_active", "100",
      "The runaway limit: sub-agent sessions that exist system-wide, running or"
      " queued. Set well above an ordinary fan-out — it stops a batch that"
      " would queue work for hours, it is not a throughput control."
      " launch_agent refuses and session-creating cron fires skip past it"
      " (0 = unlimited)" },
    { "session_max_concurrent", "10",
      "Sessions doing work at once — holding an in-flight LLM request or a"
      " running tool child; parents blocked on sub-agents hold nothing. Past it,"
      " autonomous turn opens defer (inbox rows stay queued); batches with a"
      " human in them always open (0 = unlimited)" },
    { "hook_timeout", "60",
      "Seconds a hook script (Stop, SubagentStop, ContextThreshold,"
      " CacheExpiring) may run"
      " before it is killed and the session left as it was; a hook's own"
      " \"timeout\" in its manifest overrides this. While an awaited hook runs"
      " the session is held and new messages queue, so this is also the"
      " longest such a wait can be; raise it on slow boxes or links" },
    { "max_autonomous_turn_streak", "50",
      "Consecutive turns a session may open with no human in the causal chain"
      " (cron fires, sub-agent results, system notices) before turn-open"
      " refuses further autonomous work. The queued inbox rows stay durable —"
      " the session just goes quiet; a human message both gets through and"
      " resets the streak (0 = guard off)" },
    { "agent_delivery_default", "quiescent",
      "Delivery policy seeded on a new child's parent edge when the launcher"
      " has no inheritable policy of its own (root sessions, children of"
      " 'explicit' sessions): iteration | digest | turn | quiescent | explicit"
      " (specs/delivery.md)" },
    { "worker_tools",
      /* D15: workers may delegate too — the recursion rail is agent_max_depth
       * (2) plus the per-parent/system caps, not a missing tool. Omitting
       * launch_agent made the filter do rail-work invisibly, and a parent had
       * no way to see it. The list is rendered into launch_agent's description
       * (llm_payload.c) so a spawner can read what a worker will actually get. */
      "[\"file_read\",\"file_write\",\"shell_exec\",\"web_fetch\",\"js_eval\","
      "\"launch_agent\",\"check_session\",\"cancel\",\"search_config\","
      "\"secret_create\"]",
      "Tools a self-spawned worker sub-agent is filtered to when launch_agent"
      " is called without a 'tools' array (JSON array; intersected with the"
      " spawner's grants — it can never widen them)" },
    { "agent_default_tools",
      /* D2 widening (review-1 F12): file navigation + cron self-scheduling
       * are baseline, not escalations. Livermore haircut (thread 5):
       * create_agent, extension_publish, secret_create are NOT birthright —
       * an agent minting agents, publishing global tools, or minting
       * credentials is the recursive-authority shape the guard project
       * exists to prevent. request_config stays, so escalation remains
       * available the sanctioned way. */
      "[\"file_read\",\"file_write\",\"file_list\",\"file_find\",\"file_grep\","
      "\"file_edit\",\"js_eval\",\"web_fetch\",\"request_config\","
      "\"search_config\",\"memory_block_create\",\"memory_block_update\","
      "\"memory_note_add\",\"memory_note_edit\",\"memory_note_delete\","
      "\"cron_set\",\"cron_list\",\"cron_remove\","
      "\"update_agent\",\"extension_promote\","
      "\"extension_attach\",\"extension_list\",\"extension_fork\",\"launch_agent\","
      "\"check_session\",\"cancel\",\"channel_send\"]",
      /* channel_send is safe as a baseline: the grant is not the authority —
       * the route allowlist is (default-deny per target, operator-managed). */
      "Baseline tool grants seeded for a newly created agent (JSON array)" },
    { "agent_default_extensions",
      "[\"cclaw-docs\",\"compaction\",\"web-fetch\"]",
      "Extensions attached to every newly created agent (JSON array)" },
    { "agent_approval_tools",
      "[\"extension_publish\"]",
      "Tools that require human approval (approval_mode='always') when granted" },
    { "health_fail_threshold", "4",
      "Consecutive failures before a model is marked degraded (any success resets)" },
    { "health_cooldown_sec", "300",
      "Seconds a degraded model sinks below healthy candidates before retry" },
    { "notify_model_change", "1",
      "Notify the channel's admins when the model serving an agent changes (1 = on)" },
    { "web_public_url", "",
      "Address people reach this daemon's web server at, e.g. https://box.example.net — used in the links it hands out (/admin, shared files). Empty = http://<this host's address>:<web_port>" },
    { "share_max_hours", "720",
      "Longest a share_file link may live, in hours" },
    { "channel_send_file_max_bytes", "10485760",
      "Largest file channel_send will attach, in bytes (platforms differ: Discord takes 10 MB, Telegram 50 MB)" },
    { "chat_error_notice_hours", "24",
      "A failed turn sends a non-admin chat one generic line at most this often, in hours (0 = never); the error itself goes to the channel's admins" },
    { "chat_error_text", "Sorry, I can't provide a response right now.",
      "The generic line a non-admin chat gets when a turn fails" },
    { "llm_response_archive_max", "500",
      "llm_responses rows kept, ok and failures counted separately (0 = archiving off, negative = keep all)" },
    { "inbox_retention_sec", "604800",
      "Seconds to keep consumed inbox rows (0 = keep forever)" },
    { "outbox_retention_sec", "604800",
      "Seconds to keep terminal channel_outbox rows (0 = keep forever)" },
    { "update.repo", "mark-os/cclaw",
      "GitHub owner/repo that `cclaw update` pulls tagged releases from" },
    { "update.channel", "",
      "Pre-release update channel instead of GitHub releases: file:///dir or "
      "https://host/dir holding a signed manifest from `cclaw publish` "
      "(empty = GitHub releases via update.repo)" },
    { "update.pubkey", "",
      "Hex public key that must have signed the update channel's manifest "
      "(printed by `cclaw publish --keygen`); required for any channel" },
    { "update.check_interval_minutes", "0",
      "Overrides update.check_interval_hours when > 0 (https channels and "
      "releases). A file:// channel is checked every DB poll regardless" },
    { "update.asset", "",
      "Release asset to install (empty = pick by this build's architecture)" },
    { "update.installed_tag", "",
      "Release tag currently installed; set by `cclaw update`, empty if never run" },
    { "update.check_interval_hours", "0",
      "How often the daemon checks for a newer release (0 = never). A new tag "
      "is delivered as a note in the default agent's inbox — it tells you, it "
      "does not install anything" },
    { "update.verify", "",
      "Internal: post-update crash-loop guard state (armed by `cclaw update`,"
      " counted/cleared by the daemon — not for hand-editing)" },
    { "dead_starts", "0",
      "Internal: daemon starts that died in a row with no finished turn between "
      "them. At 3 the operator is told, once (a notice, never an undo) — "
      "counted and cleared by the daemon, not for hand-editing" },
    { "update.notified_tag", "",
      "Last release tag an agent was told about; suppresses repeat notices" },
    { "update.last", "",
      "Internal: outcome of the last update/rollback/crash-loop event as JSON "
      "{tag,at,outcome} — read by `cclaw --doctor`, not for hand-editing" },
    { "update.restart_command", "",
      "Shell command that restarts the daemon (e.g. '/etc/init.d/cclaw restart' "
      "or 'systemctl restart cclaw'). Empty = `cclaw update` installs the binary "
      "but leaves the running daemon alone, to take effect at your next restart" },
    { "disk_min_free_mb", "20",
      "Free-space floor in MB below which the daemon refuses new LLM dispatch and "
      "`cclaw backup`/`cclaw update` refuse to write a copy (0 = disabled)" },
    { "workspace",          "",
      "Workspace directory (empty = ~/.cclaw/agents/default/workspace)" },
    { "tmp_root",           "",
      "Parent for agent scratch dirs bind-mounted as /tmp in sandboxed tool"
      " children (empty = the host's /tmp, so temp storage inherits whatever"
      " the host does — tmpfs or disk — and the host's cleaner). Set this to"
      " put scratch on a dedicated volume, or when the host's /tmp is too"
      " small to build in. Layout: <tmp_root>/cclaw-<uid>/<agent>/" },
    { "skills_dirs",
      "[\"~/.cclaw/skills\",\"~/.agents/skills\"]",
      "Skill discovery directories (JSON array, ~ expanded; SKILL.md convention"
      " shared with pi/OpenClaw/Claude Code). Per-agent agents/<name>/skills/"
      " is always scanned too." },
};

const char *config_default(const char *key) {
    if (!key) return NULL;
    for (size_t i = 0; i < sizeof(s_defs) / sizeof(s_defs[0]); i++)
        if (strcmp(s_defs[i].key, key) == 0)
            return s_defs[i].def;
    return NULL;
}

int config_default_int(const char *key) {
    const char *d = config_default(key);
    return d ? atoi(d) : 0;
}

int config_registry_sync(sqlite3 *db) {
    if (!db) return -1;
    /* The C registry owns every non-namespaced key (extension keys are
     * always <ext>.<key>): a key removed from the registry leaves the table
     * on next sync — same drop-first contract as extension_install, so no
     * dead knobs linger in search_config. */
    char keys[4096];
    size_t n = 0;
    keys[n++] = '[';
    for (size_t i = 0; i < sizeof(s_defs) / sizeof(s_defs[0]); i++) {
        int w = snprintf(keys + n, sizeof(keys) - n, "%s\"%s\"",
                         i ? "," : "", s_defs[i].key);
        if (w < 0 || (size_t)w >= sizeof(keys) - n) return -1;
        n += (size_t)w;
    }
    if (n + 2 > sizeof(keys)) return -1;
    keys[n++] = ']';
    keys[n] = '\0';
    sqlite3_stmt *del;
    if (sqlite3_prepare_v2(db,
            "DELETE FROM config WHERE instr(key, '.') = 0 "
            "AND key NOT IN (SELECT value FROM json_each(?1))",
            -1, &del, NULL) != SQLITE_OK)
        return -1;
    sqlite3_bind_text(del, 1, keys, -1, SQLITE_STATIC);
    int drc = sqlite3_step(del);
    sqlite3_finalize(del);
    if (drc != SQLITE_DONE) return -1;
    sqlite3_stmt *stmt;
    if (sqlite3_prepare_v2(db,
            "INSERT INTO config(key, default_value, description) VALUES(?1, ?2, ?3) "
            "ON CONFLICT(key) DO UPDATE SET default_value=excluded.default_value, "
            "description=excluded.description",
            -1, &stmt, NULL) != SQLITE_OK)
        return -1;
    int rc = 0;
    for (size_t i = 0; i < sizeof(s_defs) / sizeof(s_defs[0]); i++) {
        sqlite3_bind_text(stmt, 1, s_defs[i].key, -1, SQLITE_STATIC);
        sqlite3_bind_text(stmt, 2, s_defs[i].def, -1, SQLITE_STATIC);
        sqlite3_bind_text(stmt, 3, s_defs[i].desc, -1, SQLITE_STATIC);
        if (sqlite3_step(stmt) != SQLITE_DONE) rc = -1;
        sqlite3_reset(stmt);
    }
    sqlite3_finalize(stmt);
    /* The base prompt is installed, not tracked: the first sync copies the
     * build's text into value, and from then on a new build changes only
     * default_value — the two differing is how drift is seen (doctor,
     * search_config), and it is the operator's call to take the new text. */
    if (sqlite3_exec(db,
            "UPDATE config SET value=default_value"
            " WHERE key='system_prompt' AND value IS NULL",
            NULL, NULL, NULL) != SQLITE_OK) rc = -1;
    return rc;
}

void config_env_name(const char *key, char *buf, size_t cap) {
    size_t n = 0;
    if (cap == 0) return;
    n = (size_t)snprintf(buf, cap, "CCLAW_");
    for (const char *p = key; p && *p && n + 1 < cap; p++, n++)
        buf[n] = (*p == '.') ? '_'
               : (*p >= 'a' && *p <= 'z') ? (char)(*p - 32) : *p;
    buf[n] = '\0';
}

char *config_get(sqlite3 *db, const char *key) {
    if (!key) return NULL;

    /* Env layer: read live, never persisted (specs/config.md). */
    char envn[160];
    config_env_name(key, envn, sizeof(envn));
    const char *e = getenv(envn);
    if (e) return strdup(e);

    if (db) {
        sqlite3_stmt *stmt;
        if (sqlite3_prepare_v2(db,
                "SELECT COALESCE(value, default_value), COALESCE(secret,0)"
                " FROM config WHERE key=?1",
                -1, &stmt, NULL) == SQLITE_OK) {
            sqlite3_bind_text(stmt, 1, key, -1, SQLITE_STATIC);
            char *val = NULL;
            int row = 0, secret = 0;
            if (sqlite3_step(stmt) == SQLITE_ROW) {
                row = 1;
                secret = sqlite3_column_int(stmt, 1);
                if (!secret) {
                    const char *v = (const char *)sqlite3_column_text(stmt, 0);
                    if (v) val = strdup(v);
                }
            }
            sqlite3_finalize(stmt);
            if (row) {
                /* Secret keys never resolve from config.value — the DB
                 * fallback is the encrypted secrets table under the
                 * canonical env name. */
                if (secret) return db_secret_get_system(db, envn);
                if (val) return val;
                /* row exists but both columns NULL — fall through to registry */
            }
        }
    }
    const char *d = config_default(key);
    return d ? strdup(d) : NULL;
}

int config_get_int(sqlite3 *db, const char *key) {
    char *v = config_get(db, key);
    int n = v ? atoi(v) : 0;
    free(v);
    return n;
}

double config_get_double(sqlite3 *db, const char *key) {
    char *v = config_get(db, key);
    double n = v ? atof(v) : 0.0;
    free(v);
    return n;
}

int config_set(sqlite3 *db, const char *key, const char *value) {
    if (!db || !key) return -1;
    /* Secret keys never land in config.value (specs/config.md). */
    {
        sqlite3_stmt *sk;
        int secret = 0;
        if (sqlite3_prepare_v2(db,
                "SELECT COALESCE(secret,0) FROM config WHERE key=?1",
                -1, &sk, NULL) == SQLITE_OK) {
            sqlite3_bind_text(sk, 1, key, -1, SQLITE_STATIC);
            if (sqlite3_step(sk) == SQLITE_ROW) secret = sqlite3_column_int(sk, 0);
            sqlite3_finalize(sk);
        }
        if (secret) return -1;
    }
    const char *def = config_default(key);
    if (!def) {
        /* Not in the C registry — allowed only if an extension registered it
         * (a config row with a code-owned default_value exists, keyed
         * <ext>.<key> by extension_install). No anonymous config writes. */
        sqlite3_stmt *up;
        if (sqlite3_prepare_v2(db,
                "UPDATE config SET value=?2 WHERE key=?1 AND default_value IS NOT NULL",
                -1, &up, NULL) != SQLITE_OK)
            return -1;
        sqlite3_bind_text(up, 1, key, -1, SQLITE_STATIC);
        if (value) sqlite3_bind_text(up, 2, value, -1, SQLITE_STATIC);
        else sqlite3_bind_null(up, 2);
        int urc = sqlite3_step(up);
        sqlite3_finalize(up);
        return (urc == SQLITE_DONE && sqlite3_changes(db) == 1) ? 0 : -1;
    }
    sqlite3_stmt *stmt;
    if (sqlite3_prepare_v2(db,
            "INSERT INTO config(key, value, default_value) VALUES(?1, ?2, ?3) "
            "ON CONFLICT(key) DO UPDATE SET value=excluded.value",
            -1, &stmt, NULL) != SQLITE_OK)
        return -1;
    sqlite3_bind_text(stmt, 1, key, -1, SQLITE_STATIC);
    if (value) sqlite3_bind_text(stmt, 2, value, -1, SQLITE_STATIC);
    else sqlite3_bind_null(stmt, 2);
    sqlite3_bind_text(stmt, 3, def, -1, SQLITE_STATIC);
    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    return (rc == SQLITE_DONE) ? 0 : -1;
}

char *config_web_base_url(sqlite3 *db) {
    /* What the operator says people reach it at (a tunnel, a reverse proxy,
     * a DNS name) wins: only they know. Trailing slashes are dropped so
     * callers can append a path. */
    char *pub = config_get(db, "web_public_url");
    if (pub && pub[0]) {
        size_t n = strlen(pub);
        while (n > 0 && pub[n - 1] == '/') pub[--n] = '\0';
        if (n > 0) return pub;
    }
    free(pub);
    /* Config precedence is env > DB (the daemon resolves web_port the same way). */
    const char *env_port = getenv("CCLAW_WEB_PORT");
    int port = (env_port && env_port[0]) ? atoi(env_port)
                                         : config_get_int(db, "web_port");
    /* Bound to one address: that is the only place it answers. Bound to all:
     * the first non-loopback one is the best guess at how people reach it. */
    char host[INET_ADDRSTRLEN] = "127.0.0.1";
    char *bind = config_get(db, "web_bind");
    struct in_addr one;
    int any = !bind || inet_pton(AF_INET, bind, &one) != 1 || one.s_addr == htonl(INADDR_ANY);
    if (!any) snprintf(host, sizeof(host), "%s", bind);
    free(bind);
    struct ifaddrs *ifa = NULL;
    if (any && getifaddrs(&ifa) == 0) {
        for (struct ifaddrs *p = ifa; p; p = p->ifa_next) {
            if (!p->ifa_addr || p->ifa_addr->sa_family != AF_INET) continue;
            struct sockaddr_in *sin = (struct sockaddr_in *)(void *)p->ifa_addr;
            if ((ntohl(sin->sin_addr.s_addr) >> 24) == 127) continue;
            inet_ntop(AF_INET, &sin->sin_addr, host, sizeof(host));
            break;
        }
        freeifaddrs(ifa);
    }
    size_t n = sizeof(host) + 32;
    char *url = malloc(n);
    if (url) snprintf(url, n, "http://%s:%d", host, port);
    return url;
}

char *config_admin_url(sqlite3 *db, const char *path) {
    char *tok = config_get(db, "web_admin_token");
    char *base = (tok && tok[0]) ? config_web_base_url(db) : NULL;
    size_t n = base ? strlen(base) + strlen(path) + strlen(tok) + 8 : 0;
    char *url = base ? malloc(n) : NULL;
    if (url) snprintf(url, n, "%s%s?token=%s", base, path, tok);
    free(base);
    free(tok);
    return url;
}
