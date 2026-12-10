#define _GNU_SOURCE
#include "doctor.h"
#include "advance.h"
#include "cclaw.h"
#include "channel.h"
#include "config.h"
#include "config_registry.h"
#include "sandbox.h"
#include "context.h"
#include "db.h"
#include "http.h"
#include "log.h"
#include "types.h"
#include "update.h"
#include "util.h"
#include <curl/curl.h>

#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* ── Helpers ─────────────────────────────────────────────────────── */

static void print_ok(const char *label, const char *detail) {
    if (detail)
        printf("  ok   %s: %s\n", label, detail);
    else
        printf("  ok   %s\n", label);
}

static void print_fail(const char *label, const char *detail) {
    if (detail)
        printf("  FAIL %s: %s\n", label, detail);
    else
        printf("  FAIL %s\n", label);
}

/* Mask a secret: show first 6 chars + "...(len=N)". Writes into buf. */
static void mask_secret(const char *secret, char *buf, size_t cap) {
    if (!secret || !secret[0]) {
        snprintf(buf, cap, "(not set)");
        return;
    }
    size_t len = strlen(secret);
    size_t show = len < 6 ? len : 6;
    snprintf(buf, cap, "%.*s...(len=%zu)", (int)show, secret, len);
}

/* ── Check 1: Version / Host ────────────────────────────────────── */

static void check_version(void) {
    printf("\n[version]\n");
    printf("  version: %s\n", VERSION);
    printf("  commit: %s\n", VERSION_COMMIT);
    printf("  built:  %s\n", BUILD_DATE);

    struct utsname u;
    if (uname(&u) == 0) {
        char detail[256];
        snprintf(detail, sizeof(detail), "%s %s %s", u.sysname, u.machine, u.release);
        print_ok("host", detail);
    } else {
        print_fail("host", "uname() failed");
    }
}

/* ── Check 2: Database ──────────────────────────────────────────── */

static void check_db(const char *db_path, sqlite3 **out_db) {
    printf("\n[database]\n");
    printf("  path: %s\n", db_path);

    *out_db = NULL;

    struct stat st;
    if (stat(db_path, &st) != 0) {
        print_fail("exists", strerror(errno));
        return;
    }
    char detail[128];
    snprintf(detail, sizeof(detail), "size=%lld bytes", (long long)st.st_size);
    print_ok("exists", detail);

    /* WAL/SHM siblings with sizes — a large -wal means checkpointing lags */
    char wal[1024], shm[1024];
    snprintf(wal, sizeof(wal), "%s-wal", db_path);
    snprintf(shm, sizeof(shm), "%s-shm", db_path);
    long long wal_sz = (stat(wal, &st) == 0) ? (long long)st.st_size : -1;
    long long shm_sz = (stat(shm, &st) == 0) ? (long long)st.st_size : -1;
    if (wal_sz >= 0 || shm_sz >= 0)
        printf("  wal: %lld bytes, shm: %lld bytes\n", wal_sz, shm_sz);

    /* Try to open */
    sqlite3 *db = db_open(db_path);
    db_set_actor(db, "doctor");
    if (!db) {
        print_fail("open", "db_open() returned NULL");
        return;
    }
    print_ok("open", NULL);

    /* Journal mode (expect wal) */
    sqlite3_stmt *s;
    if (sqlite3_prepare_v2(db, "PRAGMA journal_mode", -1, &s, NULL) == SQLITE_OK) {
        if (sqlite3_step(s) == SQLITE_ROW) {
            const char *mode = (const char *)sqlite3_column_text(s, 0);
            printf("  journal_mode: %s\n", mode ? mode : "?");
        }
        sqlite3_finalize(s);
    }

    /* Schema state — read-only report; doctor diagnoses, startup migrates */
    int uv = 0;
    char sv[96];
    switch (db_schema_state(db, &uv)) {
    case DB_SCHEMA_CURRENT:
        snprintf(sv, sizeof(sv), "v%d (current)", uv);
        print_ok("schema", sv);
        break;
    case DB_SCHEMA_FRESH:
        snprintf(sv, sizeof(sv), "empty (initialized at v%d on first run)",
                 CCLAW_SCHEMA_VERSION);
        print_ok("schema", sv);
        break;
    case DB_SCHEMA_UPGRADABLE:
        snprintf(sv, sizeof(sv), "v%d (auto-upgrades to v%d at next startup)",
                 uv, CCLAW_SCHEMA_VERSION);
        print_ok("schema", sv);
        break;
    case DB_SCHEMA_FUTURE:
        snprintf(sv, sizeof(sv), "v%d — from a newer build (this one expects v%d)",
                 uv, CCLAW_SCHEMA_VERSION);
        print_fail("schema", sv);
        db_close(db);
        return;
    case DB_SCHEMA_TOO_OLD:
        snprintf(sv, sizeof(sv), "v%d — below the floor v%d, run v0.8.0 on it first",
                 uv, CCLAW_SCHEMA_MIN);
        print_fail("schema", sv);
        db_close(db);
        return;
    }

    /* Row counts (tables may not exist yet on a fresh DB) */
    static const char *count_tables[] = { "agents", "sessions", "entries" };
    printf(" ");
    for (size_t i = 0; i < sizeof(count_tables) / sizeof(count_tables[0]); i++) {
        char csql[64];
        snprintf(csql, sizeof(csql), "SELECT COUNT(*) FROM %s", count_tables[i]);
        if (sqlite3_prepare_v2(db, csql, -1, &s, NULL) == SQLITE_OK) {
            if (sqlite3_step(s) == SQLITE_ROW)
                printf(" %s=%lld", count_tables[i],
                       (long long)sqlite3_column_int64(s, 0));
            sqlite3_finalize(s);
        } else {
            printf(" %s=n/a", count_tables[i]);
        }
    }
    printf("\n");

    *out_db = db;
}

/* ── Check: Models ──────────────────────────────────────────────── */

static void check_models(sqlite3 *db) {
    printf("\n[models]\n");
    if (!db) {
        printf("  skipped: no DB handle\n");
        return;
    }

    char *win = config_get(db, "context_window");
    printf("  default context_window: %s\n", win ? win : "(unset)");
    free(win);

    sqlite3_stmt *s;
    if (sqlite3_prepare_v2(db,
            "SELECT id, provider_name, context_window, status"
            " FROM models ORDER BY created_at, id", -1, &s, NULL) != SQLITE_OK) {
        printf("  (no models table)\n");
        return;
    }
    int count = 0;
    while (sqlite3_step(s) == SQLITE_ROW) {
        const char *id     = (const char *)sqlite3_column_text(s, 0);
        const char *prov   = (const char *)sqlite3_column_text(s, 1);
        const char *status = (const char *)sqlite3_column_text(s, 3);
        char ctx[24];
        if (sqlite3_column_type(s, 2) == SQLITE_NULL)
            snprintf(ctx, sizeof(ctx), "default");
        else
            snprintf(ctx, sizeof(ctx), "%d", sqlite3_column_int(s, 2));
        printf("  %s: provider=%s ctx=%s status=%s\n",
               id ? id : "?", prov ? prov : "?", ctx, status ? status : "?");
        count++;
    }
    sqlite3_finalize(s);
    if (count == 0)
        printf("  (none — falls back to config provider)\n");
}

/* ── Check 3: Config (redacted) ─────────────────────────────────── */

static void check_config(sqlite3 *db, Config **out_cfg) {
    printf("\n[config]\n");
    *out_cfg = NULL;

    if (!db) {
        print_fail("load", "no DB handle (skipped)");
        return;
    }

    Config *cfg = config_load(db);
    if (!cfg) {
        print_fail("load", "config_load() returned NULL");
        return;
    }
    print_ok("load", NULL);

    /* Provider */
    printf("  provider.base_url: %s\n", cfg->provider.base_url ? cfg->provider.base_url : "(not set)");
    printf("  provider.model:    %s\n", cfg->provider.model ? cfg->provider.model : "(not set)");
    printf("  provider.endpoint: %s\n",
           endpoint_type_name(cfg->provider.endpoint_type));

    char masked[128];
    mask_secret(cfg->provider.api_key, masked, sizeof(masked));
    printf("  provider.api_key:  %s\n", masked);

    printf("  fallback_count:    %zu\n", cfg->fallback_count);
    printf("  workspace:         %s\n", cfg->workspace ? cfg->workspace : "(not set)");
    printf("  log_level:         %s\n", log_level_name(cfg->log_level));

    *out_cfg = cfg;
}

/* ── Check 4: Provider probe ────────────────────────────────────── */

static void check_provider(const Config *cfg) {
    printf("\n[provider_probe]\n");

    if (!cfg || !cfg->provider.api_key || !cfg->provider.api_key[0]) {
        printf("  skipped: no api_key configured\n");
        return;
    }
    if (!cfg->provider.base_url || !cfg->provider.base_url[0]) {
        print_fail("probe", "no base_url configured");
        return;
    }

    /* Build URL: {base_url}/models */
    char url[1024];
    snprintf(url, sizeof(url), "%s/models", cfg->provider.base_url);

    /* Build auth header */
    char auth[512];
    snprintf(auth, sizeof(auth), "Authorization: Bearer %s", cfg->provider.api_key);
    const char *headers[] = { auth, NULL };

    HttpRequestOpts opts = {
        .url = url,
        .method = "GET",
        .headers = headers,
        .timeout = 5,
    };
    HttpResponse resp = {0};
    int status = http_do(&opts, &resp);

    if (status == -1) {
        char detail[320];
        snprintf(detail, sizeof(detail), "connect error: %s", resp.err_detail);
        print_fail("probe", detail);
    } else if (status == -2) {
        print_fail("probe", "timeout (5s)");
    } else if (status == 200) {
        print_ok("probe", "HTTP 200 — key valid");
    } else if (status == 401) {
        print_fail("probe", "HTTP 401 — bad/expired key");
    } else {
        char detail[64];
        snprintf(detail, sizeof(detail), "HTTP %d", status);
        print_fail("probe", detail);
    }

    http_response_free(&resp);
}

/* ── HTTP stack: which libcurl, what it can do, which CA bundle ──── */

static void check_tls(void) {
    printf("\n[http]\n");
    curl_version_info_data *v = curl_version_info(CURLVERSION_NOW);
    /* The release binary carries its own pinned libcurl; a source build uses
     * the host's, so what follows differs per box and is worth printing. */
    printf("  libcurl: %s (%s), %s\n", v ? v->version : "?",
           v && v->ssl_version ? v->ssl_version : "no TLS",
#ifdef CCLAW_CURL_BUILTIN
           "built into this binary"
#else
           "the system library"
#endif
           );
    if (v) {
        printf("  protocols:");
        for (const char *const *p = v->protocols; p && *p; p++) printf(" %s", *p);
        printf("\n  compression:");
        int any = 0;
        if (v->features & CURL_VERSION_LIBZ) { printf(" gzip"); any = 1; }
#ifdef CURL_VERSION_BROTLI
        if (v->features & CURL_VERSION_BROTLI) { printf(" brotli"); any = 1; }
#endif
#ifdef CURL_VERSION_ZSTD
        if (v->features & CURL_VERSION_ZSTD) { printf(" zstd"); any = 1; }
#endif
        printf("%s\n", any ? "" : " none — responses are downloaded uncompressed");
    }
    int missing = 0;
    const char *ca = util_ca_bundle(&missing);
    if (missing)
        print_fail("ca bundle", ca ? "SSL_CERT_FILE is not readable"
                                   : "none found — install ca-certificates or set SSL_CERT_FILE");
    else
        print_ok("ca bundle", ca ? ca : "libcurl default");
    printf("  websockets: %s\n", curl_ws_available()
           ? "available" : "unavailable (needs libcurl >= 8.13.0 built with ws)");
}

/* ── Layers: what this host can run (specs/portability.md) ──────── */

static void print_warn(const char *label, const char *detail) {
    printf("  WARN %s: %s\n", label, detail);
}

/* Layer 1. The loop needs a database, a config, a provider it holds a key
 * for, and — for an https endpoint — something to verify the peer against. */
/* Does any provider have a key? A provider names its key (api_key_env); the
 * value is that env var or a system-scope secret of that name. On a deployed
 * box the keys are in the secrets table and the daemon's env file is not in
 * the operator's shell, so cfg->provider.api_key alone says "no" wrongly. */
static int any_provider_key(sqlite3 *db, const Config *cfg) {
    if (cfg->provider.api_key && cfg->provider.api_key[0]) return 1;
    sqlite3_stmt *st;
    int found = 0;
    if (sqlite3_prepare_v2(db,
            "SELECT p.api_key_env, EXISTS(SELECT 1 FROM secrets s"
            "   WHERE s.name = p.api_key_env AND s.scope = 'system')"
            " FROM providers p WHERE p.api_key_env <> '';",
            -1, &st, NULL) != SQLITE_OK) return 0;
    while (!found && sqlite3_step(st) == SQLITE_ROW) {
        const char *env = (const char *)sqlite3_column_text(st, 0);
        const char *val = env ? getenv(env) : NULL;
        found = sqlite3_column_int(st, 1) || (val && val[0]);
    }
    sqlite3_finalize(st);
    return found;
}

static void layer_core(sqlite3 *db, const Config *cfg) {
    const char *missing = NULL;
    int ca_missing = 0;
    util_ca_bundle(&ca_missing);
    if (!db) missing = "the database did not open";
    else if (!cfg) missing = "the config did not load";
    else if (!any_provider_key(db, cfg))
        missing = "no provider has a key";
    else if (ca_missing && cfg->provider.base_url &&
             strncmp(cfg->provider.base_url, "https:", 6) == 0)
        missing = "no CA bundle to verify the provider's certificate";
    if (missing) print_fail("core", missing);
    else print_ok("core", "database, config and a provider key");
}

/* Layers 2 and 4, per agent: the sandbox it names, its levels, and for
 * each child runner the enforcers this host gives it — or the refusal. */
static void layer_tools(sqlite3 *db, unsigned caps) {
    static const struct { ExecRunner r; const char *name; } rs[] = {
        { EXEC_FILE, "file" }, { EXEC_JS, "js" }, { EXEC_SHELL, "shell" } };
    sqlite3_stmt *st;
    if (!db || sqlite3_prepare_v2(db,
            "SELECT name, COALESCE(sandbox,'standard') FROM agents ORDER BY name;",
            -1, &st, NULL) != SQLITE_OK) {
        printf("  tools: no agents yet (database not initialised)\n");
        return;
    }
    int refused = 0, rows = 0;
    while (sqlite3_step(st) == SQLITE_ROW) {
        const char *name = (const char *)sqlite3_column_text(st, 0);
        Sandbox c = {0};
        sandbox_load(db, (const char *)sqlite3_column_text(st, 1), &c);
        char d[320];
        rows++;
        if (!c.known) {
            snprintf(d, sizeof(d), "%s (%s) — no such sandbox: every tool"
                     " call that forks is refused", name, c.name);
            print_fail("tools", d);
            refused = 1;
            continue;
        }
        snprintf(d, sizeof(d), "%s (%s: files %s, network %s, nproc %d, cpu %ds)",
                 name, c.name, files_level_name(c.lv.files), net_level_name(c.lv.net),
                 c.lv.nproc, c.lv.cpu_sec);
        if (c.lv.files == FILES_OPEN && c.lv.net == NET_DIRECT) {
            print_warn("tools", d);
            printf("       unsandboxed: acts as this user, with no file, secret or"
                   " network boundary\n");
        } else {
            print_ok("tools", d);
        }
        for (size_t i = 0; i < 3; i++) {
            SandboxPlan p;
            char why[640];
            if (sandbox_plan(&c, rs[i].r, caps, &p, why, sizeof(why)) != 0) {
                printf("       %-5s REFUSED — %s\n", rs[i].name,
                       strncmp(why, "error: ", 7) == 0 ? why + 7 : why);
                refused = 1;
                continue;
            }
            /* The namespace keeps advisory as firewalled: no route out but the
             * proxy, which is stronger than advisory promises. */
            printf("       %-5s files: %s%s; network: %s%s%s\n", rs[i].name,
                   files_enforcer_name(p.fe),
                   p.fe == FE_LANDLOCK && rs[i].r != EXEC_SHELL
                       ? " and the path check in cclaw's code" : "",
                   net_enforcer_name(p.ne),
                   p.transparent ? ", connect() tunnelled through the proxy" : "",
                   (p.ne == NE_NETNS || p.ne == NE_NOTIF) && c.lv.net == NET_ADVISORY
                       ? " (forced through the proxy, stronger than advisory)" : "");
        }
    }
    sqlite3_finalize(st);
    if (!rows) printf("  tools: no agents yet\n");
    if (refused)
        printf("       a refused tool's calls return the reason instead of running;\n"
               "       a shipped sandbox this host keeps for every tool: '%s'\n",
               sandbox_suggest(caps) ? sandbox_suggest(caps) : "none");
}

static void check_layers(sqlite3 *db, const Config *cfg) {
    printf("\n[layers]\n");
    layer_core(db, cfg);

    char why[160], d[320], ll[32] = "no";
    unsigned caps = sandbox_caps(why, sizeof(why));
    if (caps & SANDBOX_CAP_LANDLOCK) snprintf(ll, sizeof(ll), "ABI %d", sandbox_landlock_abi());
    snprintf(d, sizeof(d), "%s — user+mount namespaces %s, network namespace %s,"
             " Landlock %s, seccomp %s, connect() interception %s%s%s",
             sandbox_backend(), (caps & SANDBOX_CAP_MOUNTNS) ? "yes" : "no",
             (caps & SANDBOX_CAP_NETNS) ? "yes" : "no", ll,
             (caps & SANDBOX_CAP_SECCOMP) ? "yes" : "no",
             (caps & SANDBOX_CAP_NOTIF) ? "yes" : "no",
             why[0] ? "; " : "", why);
    if (caps & SANDBOX_CAP_MOUNTNS) {
        print_ok("sandbox", d);
    } else {
        print_warn("sandbox", d);
        char hint[320];
        sandbox_hint(hint, sizeof(hint));
        if (hint[0]) printf("       %s\n", hint);
    }
    layer_tools(db, caps);

    /* Layer 5: channels and tool children are this binary re-executed. */
    char self[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", self, sizeof(self) - 1);
    if (n > 0) { self[n] = '\0'; print_ok("daemon", self); }
    else print_fail("daemon", "cannot resolve /proc/self/exe to re-execute");
}

/* ── Check 6: Workspace ─────────────────────────────────────────── */

static void check_workspace(const Config *cfg) {
    printf("\n[workspace]\n");

    if (!cfg || !cfg->workspace || !cfg->workspace[0]) {
        print_fail("configured", "workspace not set");
        return;
    }
    printf("  path: %s\n", cfg->workspace);

    struct stat st;
    if (stat(cfg->workspace, &st) != 0) {
        print_fail("exists", strerror(errno));
        return;
    }
    if (!S_ISDIR(st.st_mode)) {
        print_fail("exists", "not a directory");
        return;
    }
    print_ok("exists", NULL);

    /* Writable check: access() + probe file create/unlink */
    if (access(cfg->workspace, W_OK) != 0) {
        print_fail("writable", strerror(errno));
        return;
    }

    char probe[1024];
    snprintf(probe, sizeof(probe), "%s/.cclaw_doctor_probe", cfg->workspace);
    int fd = open(probe, O_CREAT | O_WRONLY | O_TRUNC, 0600);
    if (fd < 0) {
        print_fail("writable", "cannot create probe file");
        return;
    }
    close(fd);
    unlink(probe);
    print_ok("writable", NULL);
}

/* ── Check 7: Channels ──────────────────────────────────────────── */

static void check_channels(sqlite3 *db) {
    printf("\n[channels]\n");

    if (!db) {
        printf("  skipped: no DB handle\n");
        return;
    }

    sqlite3_stmt *stmt;
    /* Age of the deaf-watchdog mark comes from the same read (correlated
     * subselect); NULL = the channel has no self-driven transport to watch. */
    const char *sql =
        "SELECT name, type, status, pid,"
        " (SELECT MAX(0, unixepoch() - CAST(value AS INTEGER)) FROM channel_state"
        "   WHERE channel_name = channels.name AND key = 'last_activity_at')"
        " FROM channels";
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) {
        /* Table might not exist in a fresh/empty DB */
        printf("  (no channels table or empty)\n");
        return;
    }

    int count = 0;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        const char *name = (const char *)sqlite3_column_text(stmt, 0);
        const char *type = (const char *)sqlite3_column_text(stmt, 1);
        const char *status = (const char *)sqlite3_column_text(stmt, 2);
        int64_t pid = sqlite3_column_int64(stmt, 3);
        int enrolled = sqlite3_column_type(stmt, 4) != SQLITE_NULL;
        long age = enrolled ? (long)sqlite3_column_int64(stmt, 4) : 0;

        const char *alive = "";
        if (pid > 0) {
            alive = (kill((pid_t)pid, 0) == 0) ? " (alive)" : " (stale)";
        }

        printf("  %s: type=%s status=%s pid=%lld%s\n",
               name ? name : "?",
               type ? type : "?",
               status ? status : "?",
               (long long)pid, alive);

        int limit = (enrolled && name) ? channel_deaf_timeout(db, name) : 0;
        if (!enrolled)
            printf("    last event: none recorded (no watched transport)\n");
        else if (limit <= 0)
            printf("    last event: %ldm %lds ago (watchdog off)\n", age / 60, age % 60);
        else
            printf("    last event: %ldm %lds ago (deaf past %ds)%s\n",
                   age / 60, age % 60, limit, age >= limit ? " — DEAF" : "");
        count++;
    }
    sqlite3_finalize(stmt);

    if (count == 0)
        printf("  (none registered)\n");
}

/* ── Check 8: Denied tool calls (audit trail) ───────────────────── */

/* Gate-refusal markers written to tool_calls.resolved_by. Approval denials
 * are counted from approvals.state='denied' instead — a decided approval
 * stores only its decided_via (cli/telegram/...) in resolved_by, same value
 * for approve and deny. */
#define DENIAL_SET "('not_granted','policy:deny','denied','block_window')"

static void check_denials(sqlite3 *db) {
    printf("\n[audit]\n");
    if (!db) {
        printf("  skipped: no DB handle\n");
        return;
    }

    sqlite3_stmt *s;
    if (sqlite3_prepare_v2(db,
            "SELECT resolved_by, COUNT(*) FROM tool_calls"
            " WHERE resolved_by IN " DENIAL_SET
            " AND resolved_at >= unixepoch()-7*86400"
            " GROUP BY resolved_by ORDER BY 2 DESC", -1, &s, NULL) != SQLITE_OK) {
        printf("  (no tool_calls table)\n");
        return;
    }
    printf("  gate denials (7d):");
    int any = 0;
    while (sqlite3_step(s) == SQLITE_ROW) {
        printf(" %s=%lld", sqlite3_column_text(s, 0),
               (long long)sqlite3_column_int64(s, 1));
        any = 1;
    }
    sqlite3_finalize(s);
    printf(any ? "\n" : " none\n");

    if (sqlite3_prepare_v2(db,
            "SELECT COUNT(*) FROM approvals WHERE state='denied'"
            " AND requested_at >= unixepoch()-7*86400", -1, &s, NULL) == SQLITE_OK) {
        if (sqlite3_step(s) == SQLITE_ROW)
            printf("  approval denials (7d): %lld\n",
                   (long long)sqlite3_column_int64(s, 0));
        sqlite3_finalize(s);
    }

    /* Most recent denials of either kind, agent + tool + how. */
    if (sqlite3_prepare_v2(db,
            "SELECT * FROM ("
            "  SELECT tc.resolved_at AS t, s.agent_name AS agent, tc.name AS tool,"
            "         tc.resolved_by AS via"
            "  FROM tool_calls tc LEFT JOIN sessions s ON s.id=tc.session_id"
            "  WHERE tc.resolved_by IN " DENIAL_SET
            "  UNION ALL"
            "  SELECT a.requested_at, s.agent_name, COALESCE(a.tool_name, '?'),"
            "         'approval:' || COALESCE(a.decided_via,'?')"
            "  FROM approvals a LEFT JOIN sessions s ON s.id=a.session_id"
            "  WHERE a.state='denied'"
            ") ORDER BY t DESC LIMIT 10", -1, &s, NULL) != SQLITE_OK)
        return;
    int shown = 0;
    while (sqlite3_step(s) == SQLITE_ROW) {
        if (!shown) printf("  recent:\n");
        time_t t = (time_t)sqlite3_column_int64(s, 0);
        char when[32] = "?";
        struct tm tm;
        if (t > 0 && localtime_r(&t, &tm))
            strftime(when, sizeof(when), "%Y-%m-%d %H:%M", &tm);
        const char *agent = (const char *)sqlite3_column_text(s, 1);
        const char *tool  = (const char *)sqlite3_column_text(s, 2);
        const char *via   = (const char *)sqlite3_column_text(s, 3);
        printf("    %s  agent=%s  tool=%s  via=%s\n", when,
               agent ? agent : "(default)", tool ? tool : "?", via ? via : "?");
        shown++;
    }
    sqlite3_finalize(s);
    if (!shown) printf("  recent: none\n");
}

/* ── Check 9: Paused cron jobs ──────────────────────────────────── */

/* A recurring job whose fires keep failing auto-pauses itself (enabled=0) and
 * then says nothing — this is where an operator finds out. A job that has
 * never fired is filtered out rather than named: auto-pause only happens after
 * three fires, so "disabled and last_run_at IS NULL" is a job that shipped
 * disabled (the seeded heartbeat) or was switched off before it ever ran —
 * neither is news. Filtering on the *name* would be wrong; nothing stops an
 * operator from naming a real job 'heartbeat'. */
static void check_cron(sqlite3 *db) {
    printf("\n[cron]\n");
    if (!db) {
        printf("  skipped: no DB handle\n");
        return;
    }
    sqlite3_stmt *s;
    if (sqlite3_prepare_v2(db,
            "SELECT name, agent_name, last_run_at FROM cron_jobs"
            " WHERE enabled=0 AND last_run_at IS NOT NULL"
            " ORDER BY agent_name, name",
            -1, &s, NULL) != SQLITE_OK) {
        printf("  (no cron_jobs table)\n");
        return;
    }
    int n = 0;
    while (sqlite3_step(s) == SQLITE_ROW) {
        if (!n) printf("  paused jobs (set the job again to re-enable):\n");
        time_t t = (time_t)sqlite3_column_int64(s, 2);
        char when[32] = "never";
        struct tm tm;
        if (t > 0 && localtime_r(&t, &tm))
            strftime(when, sizeof(when), "%Y-%m-%d %H:%M", &tm);
        printf("    %s  agent=%s  last fired %s\n",
               sqlite3_column_text(s, 0), sqlite3_column_text(s, 1), when);
        n++;
    }
    sqlite3_finalize(s);
    if (!n) print_ok("jobs", "none paused");
}

/* ── Check 10: Sessions silenced by the autonomous-turn guard ───── */

/* A tripped session says nothing more than its one chat notice and a syslog
 * WARN at the moment it trips — from then on it just NOOPs every tick. This is
 * where an operator finds the quiet ones. The predicate is the gate's own:
 * queued work, all of it autonomous, and a streak at or past the cap. */
static void check_streak_guard(sqlite3 *db) {
    printf("\n[sessions]\n");
    if (!db) {
        printf("  skipped: no DB handle\n");
        return;
    }
    int cap = config_get_int(db, "max_autonomous_turn_streak");
    if (cap <= 0) {
        print_ok("autonomous-turn guard", "off (max_autonomous_turn_streak=0)");
        return;
    }
    char detail[64];
    snprintf(detail, sizeof(detail), "cap=%d consecutive turns", cap);
    print_ok("autonomous-turn guard", detail);

    sqlite3_stmt *s;
    if (sqlite3_prepare_v2(db,
            "SELECT id, agent_name, streak, queued FROM ("
            "  SELECT s.id AS id, s.agent_name AS agent_name,"
            "    " CCLAW_SQL_AUTONOMOUS_STREAK("s.id") " AS streak,"
            "    (SELECT COUNT(*) FROM inbox i"
            "      WHERE i.session_id=s.id AND i.consumed=0) AS queued"
            "  FROM sessions s WHERE " CCLAW_SQL_INBOX_ALL_AUTONOMOUS("s.id")
            ") WHERE streak >= ?1 ORDER BY streak DESC", -1, &s, NULL) != SQLITE_OK) {
        printf("  (cannot query sessions)\n");
        return;
    }
    sqlite3_bind_int(s, 1, cap);
    int n = 0;
    while (sqlite3_step(s) == SQLITE_ROW) {
        if (!n) printf("  tripped (paused until a human replies):\n");
        printf("    session %lld  agent=%s  streak=%d  queued=%d\n",
               (long long)sqlite3_column_int64(s, 0),
               sqlite3_column_text(s, 1) ? (const char *)sqlite3_column_text(s, 1)
                                         : "(default)",
               sqlite3_column_int(s, 2), sqlite3_column_int(s, 3));
        n++;
    }
    sqlite3_finalize(s);
    if (!n) print_ok("tripped sessions", "none");
}

/* ── Check 10b: Compaction per agent ────────────────────────────── */

/* What keeps each agent's sessions under its trim threshold: the bundled
 * script (the `compaction` extension shipped in the binary), another
 * extension's ContextThreshold hook, or only the runtime's trim, which drops
 * the oldest turns with no summary. A hook counts when hook_next would run
 * it and wait for its reply (an async hook's reply is ignored). Then the
 * newest edit record from a compaction — the trim's or a context hook's —
 * on any of the agent's sessions. Plain SELECTs; this may run beside a live
 * daemon. */
#define DOCTOR_CTX_HOOKS(extra) \
    " FROM hooks h JOIN agent_extensions ae ON ae.extension_name = h.extension_name" \
    "   AND ae.agent_name = a.name AND ae.enabled = 1" \
    " JOIN extensions e ON e.name = h.extension_name AND e.enabled = 1" \
    "   AND (e.published = 1 OR e.owner_agent = a.name)" \
    " WHERE h.event = 'ContextThreshold' AND h.enabled = 1 AND h.async = 0" extra

static void when_str(time_t t, char *out, size_t cap) {
    struct tm tm;
    snprintf(out, cap, "?");
    if (t > 0 && localtime_r(&t, &tm)) strftime(out, cap, "%Y-%m-%d %H:%M", &tm);
}

static void compaction_last(sqlite3 *db, FILE *out, const char *agent) {
    sqlite3_stmt *s;
    if (sqlite3_prepare_v2(db,
            "SELECT e.session_id, j.value ->> 'by', j.value ->> 'at',"
            "       j.value ->> '$.tokens.before', j.value ->> '$.tokens.after'"
            "  FROM sessions s JOIN entries e ON e.session_id = s.id,"
            "       json_each(CASE WHEN json_valid(e.data)"
            "         AND json_type(e.data, '$.turn_edits') = 'array' THEN e.data"
            "         ELSE '{\"turn_edits\":[]}' END, '$.turn_edits') j"
            " WHERE s.agent_name = ?1 AND e.data LIKE '%turn_edits%'"
            "   AND (j.value ->> 'by' = '" TRIM_SOURCE "' OR j.value ->> 'by' IN"
            "        (SELECT 'hook:' || extension_name FROM hooks"
            "          WHERE event IN ('ContextThreshold', 'CacheExpiring')))"
            " ORDER BY j.value ->> 'at' DESC, e.id DESC LIMIT 1", -1, &s, NULL) != SQLITE_OK)
        return;
    sqlite3_bind_text(s, 1, agent, -1, SQLITE_STATIC);
    if (sqlite3_step(s) == SQLITE_ROW) {
        char when[32];
        when_str((time_t)sqlite3_column_int64(s, 2), when, sizeof(when));
        const char *by = (const char *)sqlite3_column_text(s, 1);
        fprintf(out, "         last: %s by %s, %lld -> %lld tokens (session %lld)\n", when,
                by && strcmp(by, TRIM_SOURCE) == 0 ? "the fallback trim" : by ? by : "?",
                (long long)sqlite3_column_int64(s, 3), (long long)sqlite3_column_int64(s, 4),
                (long long)sqlite3_column_int64(s, 0));
    } else {
        fprintf(out, "         last: none yet\n");
    }
    sqlite3_finalize(s);
}

void doctor_check_compaction(sqlite3 *db, const char *db_path, FILE *out) {
    fprintf(out, "\n[compaction]\n");
    if (!db) {
        fprintf(out, "  skipped: no DB handle\n");
        return;
    }
    sqlite3_stmt *s;
    if (sqlite3_prepare_v2(db,
            "SELECT a.name,"
            "  (SELECT count(*)" DOCTOR_CTX_HOOKS(" AND h.disabled = 0"
            "     AND h.extension_name = 'compaction' AND e.owner_agent IS NULL") "),"
            "  (SELECT group_concat(DISTINCT h.extension_name)" DOCTOR_CTX_HOOKS(
            "     AND h.disabled = 0 AND NOT (h.extension_name = 'compaction'"
            "     AND e.owner_agent IS NULL)") "),"
            "  (SELECT group_concat(DISTINCT h.extension_name)" DOCTOR_CTX_HOOKS(
            "     AND h.disabled = 1") "),"
            "  (SELECT max(h.fail_count)" DOCTOR_CTX_HOOKS(" AND h.disabled = 0") ")"
            " FROM agents a ORDER BY a.name", -1, &s, NULL) != SQLITE_OK) {
        fprintf(out, "  (cannot query hooks: %s)\n", sqlite3_errmsg(db));
        return;
    }
    int n = 0;
    while (sqlite3_step(s) == SQLITE_ROW) {
        const char *agent = (const char *)sqlite3_column_text(s, 0);
        int bundled = sqlite3_column_int(s, 1) > 0;
        const char *other = (const char *)sqlite3_column_text(s, 2);
        const char *off = (const char *)sqlite3_column_text(s, 3);
        int fails = sqlite3_column_int(s, 4);
        char what[512];
        if (bundled && other)
            snprintf(what, sizeof(what), "the bundled script, then %s", other);
        else if (bundled)
            snprintf(what, sizeof(what), "the bundled script (summarises old turns)");
        else if (other)
            snprintf(what, sizeof(what), "another script: %s", other);
        else
            snprintf(what, sizeof(what), "the fallback only (old turns are dropped, not"
                     " summarised)%s%s%s", off ? " — " : "", off ? off : "",
                     off ? " is turned off" : "");
        fprintf(out, "  %s %s: %s\n", off && !bundled && !other ? "WARN" : "ok  ", agent, what);
        if (fails > 0)
            fprintf(out, "         its script failed the last %d time%s (3 in a row turns it off)\n",
                    fails, fails == 1 ? "" : "s");
        compaction_last(db, out, agent);
        n++;
    }
    sqlite3_finalize(s);
    if (!n) fprintf(out, "  no agents\n");

    /* Every hook turned off, any event: a disabled Stop hook matters too.
     * The ways back are the ones the inbox note names (settle.c): the
     * explorer's button, the statement for that one row, and promoting
     * again only where an agent owns the extension. */
    if (sqlite3_prepare_v2(db,
            "SELECT h.extension_name, h.event, h.path, e.owner_agent IS NOT NULL"
            "  FROM hooks h LEFT JOIN extensions e ON e.name = h.extension_name"
            " WHERE h.disabled = 1"
            " ORDER BY h.extension_name, h.event, h.path", -1, &s, NULL) != SQLITE_OK)
        return;
    int k = 0;
    while (sqlite3_step(s) == SQLITE_ROW) {
        const char *ext = (const char *)sqlite3_column_text(s, 0);
        const char *ev = (const char *)sqlite3_column_text(s, 1);
        const char *path = (const char *)sqlite3_column_text(s, 2);
        const char *slash = path ? strrchr(path, '/') : NULL;
        if (!k) fprintf(out, "  hooks turned off after 3 failures in a row:\n");
        fprintf(out, "    %s  %s  %s\n", ext, ev, slash ? slash + 1 : path ? path : "?");
        char *sql = sqlite3_mprintf("UPDATE hooks SET disabled=0, fail_count=0 WHERE"
                                    " extension_name='%q' AND event='%q' AND path='%q'",
                                    ext ? ext : "", ev ? ev : "", path ? path : "");
        fprintf(out, "      turn it back on: the explorer (/admin), extension %s,"
                     " \"Turn back on\"; or\n"
                     "      cclaw sqlite3 --write %s \"%s\"%s\n",
                ext ? ext : "?", db_path && db_path[0] ? db_path : "<db>", sql ? sql : "?",
                sqlite3_column_int(s, 3) ? "; or promote the extension again" : "");
        sqlite3_free(sql);
        k++;
    }
    sqlite3_finalize(s);
    if (!k) fprintf(out, "  ok   hooks: none turned off\n");
}

/* ── Check 11: Update / rollback state ──────────────────────────── */

static void fmt_age(time_t mtime, char *out, size_t cap) {
    long s = (long)(time(NULL) - mtime);
    if (s < 3600) snprintf(out, cap, "%ldm old", s / 60);
    else if (s < 86400) snprintf(out, cap, "%ldh old", s / 3600);
    else snprintf(out, cap, "%ldd old", s / 86400);
}

/* "<size> MB, schema vN, <age>" for a database file on disk. Immutable open:
 * the file may belong to another user, and a kept copy must not grow
 * sidecars just because someone looked at it. */
static void db_file_facts(const char *path, char *out, size_t cap) {
    struct stat st;
    if (stat(path, &st) != 0) { snprintf(out, cap, "%s", strerror(errno)); return; }
    int uv = 0;
    sqlite3 *d = db_open_immutable(path);
    if (d) db_schema_state(d, &uv);
    sqlite3_close(d);
    char age[32];
    fmt_age(st.st_mtime, age, sizeof(age));
    if (uv > 0)
        snprintf(out, cap, "%.1f MB, schema v%d, %s", st.st_size / 1048576.0, uv, age);
    else
        snprintf(out, cap, "%.1f MB, %s", st.st_size / 1048576.0, age);
}

/* Every file `cclaw update` / `cclaw rollback` / the schema migration leave
 * behind, and what the last one of them did — the view a remote helper needs
 * before telling someone which command to type. */
static void check_update(sqlite3 *db, const char *db_path) {
    printf("\n[update]\n");
    char self[4096] = "";
    ssize_t n = readlink("/proc/self/exe", self, sizeof(self) - 1);
    if (n > 0) self[n] = '\0';
    printf("  binary: %s\n", self[0] ? self : "(unknown)");

    char *tag = db ? config_get(db, "update.installed_tag") : NULL;
    printf("  installed tag: %s\n",
           tag && tag[0] ? tag : "(not installed by `cclaw update`)");
    free(tag);

    /* update.last: the outcome of whatever last touched the binary. */
    char *last = db ? config_get(db, "update.last") : NULL;
    if (last && last[0]) {
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(db,
                "SELECT json_extract(?1,'$.tag'), json_extract(?1,'$.outcome'),"
                " datetime(json_extract(?1,'$.at'),'unixepoch','localtime')"
                " WHERE json_valid(?1)", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_text(st, 1, last, -1, SQLITE_STATIC);
            if (sqlite3_step(st) == SQLITE_ROW) {
                const char *t = (const char *)sqlite3_column_text(st, 0);
                const char *o = (const char *)sqlite3_column_text(st, 1);
                const char *w = (const char *)sqlite3_column_text(st, 2);
                char detail[256];
                snprintf(detail, sizeof(detail), "%s %s (%s)", t && t[0] ? t : "?",
                         o ? o : "?", w ? w : "?");
                /* Pending is worth a look, not a failure in itself: the daemon
                 * was not seen back, and it turns 'verified' by itself once the
                 * new build has run its window. */
                int bad = o && (strncmp(o, "crash_loop", 10) == 0 ||
                                strcmp(o, "installed_restart_pending") == 0);
                if (bad) print_fail("last update", detail);
                else print_ok("last update", detail);
            }
        }
        sqlite3_finalize(st);
    } else {
        printf("  last update: (none recorded)\n");
    }

    /* The crash-loop guard: armed means the new build has not yet survived
     * its 5-minute window. */
    char *verify = db ? config_get(db, "update.verify") : NULL;
    if (verify && verify[0]) {
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(db,
                "SELECT json_extract(?1,'$.tag'), COALESCE(json_extract(?1,'$.starts'),0),"
                "       COALESCE(json_extract(?1,'$.served'),0)"
                " WHERE json_valid(?1)", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_text(st, 1, verify, -1, SQLITE_STATIC);
            if (sqlite3_step(st) == SQLITE_ROW) {
                const char *t = (const char *)sqlite3_column_text(st, 0);
                printf("  WARN post-update guard armed for %s: %d of %d starts "
                       "counted, %s — clears at the first turn that finishes "
                       "without an error\n", t ? t : "?",
                       sqlite3_column_int(st, 1), UPDATE_VERIFY_MAX_STARTS,
                       sqlite3_column_int(st, 2) ? "has served" : "has not served yet");
            }
        }
        sqlite3_finalize(st);
    }
    free(verify);

    /* The same count with no update armed. A running daemon that has not
     * finished a turn yet shows its own start here, so only a run is news. */
    int dead = db ? config_get_int(db, "dead_starts") : 0;
    if (dead >= UPDATE_VERIFY_MAX_STARTS) {
        char d[160];
        snprintf(d, sizeof(d), "%d starts in a row without a finished turn or "
                 "a clean shutdown between them — see the daemon log", dead);
        print_fail("dead starts", d);
    }

    char path[4200], facts[256];
    struct stat st;

    snprintf(path, sizeof(path), "%s.prev", self);
    int have_prev = self[0] && access(path, X_OK) == 0;
    if (have_prev) {
        char *ver = update_run_capture(path, "--version");
        char age[32];
        stat(path, &st);
        fmt_age(st.st_mtime, age, sizeof(age));
        printf("  previous build: %s (%s, %s)\n", path, ver ? ver : "will not run", age);
        free(ver);
    } else {
        printf("  previous build: none kept (never updated, or already rolled back)\n");
    }

    snprintf(path, sizeof(path), "%s.bad", self);
    if (self[0] && access(path, F_OK) == 0)
        printf("  WARN bad build kept at %s (from a crash-loop revert or a rollback;"
               " delete once diagnosed)\n", path);

    snprintf(path, sizeof(path), "%s.preupdate", db_path);
    int have_snap = stat(path, &st) == 0;
    if (have_snap) {
        db_file_facts(path, facts, sizeof(facts));
        printf("  pre-update snapshot: %s (%s)\n", path, facts);
    } else {
        printf("  pre-update snapshot: none\n");
    }

    if (have_prev && have_snap)
        print_ok("rollback", "available — `cclaw rollback` restores the snapshot and the previous build");
    else
        printf("  rollback: not available (needs both a previous build and a snapshot)\n");

    snprintf(path, sizeof(path), "%s.rollback", db_path);
    if (access(path, F_OK) == 0)
        print_fail("rollback pending", "a rollback was requested and applies when a "
                   "daemon next stops or starts");

    /* Leftovers worth knowing about, each with a plain answer to "can I
     * delete this?". */
    glob_t g;
    snprintf(path, sizeof(path), "%s.v[0-9]*.bak", db_path);
    if (glob(path, 0, NULL, &g) == 0) {
        for (size_t i = 0; i < g.gl_pathc; i++) {
            db_file_facts(g.gl_pathv[i], facts, sizeof(facts));
            printf("  schema backup: %s (%s) — taken before a migration; safe to "
                   "delete once the daemon has run on the new schema\n",
                   g.gl_pathv[i], facts);
        }
    }
    globfree(&g);
    snprintf(path, sizeof(path), "%s.failed-*", db_path);
    if (glob(path, 0, NULL, &g) == 0) {
        for (size_t i = 0; i < g.gl_pathc; i++) {
            if (strstr(g.gl_pathv[i], "-wal") || strstr(g.gl_pathv[i], "-shm")) continue;
            db_file_facts(g.gl_pathv[i], facts, sizeof(facts));
            printf("  WARN replaced database kept at %s (%s) — what `cclaw rollback` "
                   "discarded; delete (with its -wal/-shm) when no longer needed\n",
                   g.gl_pathv[i], facts);
        }
    }
    globfree(&g);
}

/* ── Check 12: Syslog listener ──────────────────────────────────── */

static void check_syslog(void) {
    printf("\n[syslog]\n");

    int fd = socket(AF_UNIX, SOCK_DGRAM, 0);
    if (fd < 0) {
        print_fail("socket", strerror(errno));
        return;
    }

    struct sockaddr_un addr = { .sun_family = AF_UNIX };
    snprintf(addr.sun_path, sizeof(addr.sun_path), "/dev/log");

    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
        print_ok("listener", "/dev/log accepting connections");
    } else {
        printf("  WARN syslog: no daemon listening on /dev/log (%s)\n", strerror(errno));
        printf("       daemon logs will be lost — install busybox-syslogd or rsyslog\n");
    }

    close(fd);
}

/* ── Main ────────────────────────────────────────────────────────── */

int doctor_main(void) {
    printf("cclaw --doctor\n");

    check_version();

    char *db_path = util_resolve_db_path();
    sqlite3 *db = NULL;
    check_db(db_path, &db);

    Config *cfg = NULL;
    check_config(db, &cfg);
    check_models(db);
    check_tls();
    check_provider(cfg);
    check_layers(db, cfg);
    check_workspace(cfg);
    check_channels(db);
    check_denials(db);
    check_cron(db);
    check_streak_guard(db);
    doctor_check_compaction(db, db_path, stdout);
    check_update(db, db_path);
    check_syslog();

    printf("\ndone.\n");

    if (cfg) config_free(cfg);
    if (db) db_close(db);
    free(db_path);
    return 0;
}
