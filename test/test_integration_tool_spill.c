/* An oversized tool result: the agent gets the head, a note, and the tail,
 * and the file the note names holds ALL of it — and is one the next js_eval
 * can read back by the call the result ends with.
 *
 * The child that ran the tool spills the full output to a file and sends back
 * its head and tail around a note naming the file. Two bugs lived here with
 * no test:
 *  - cut at the line limit, head + note was itself over the limit, so the
 *    parent truncated a second time and wrote the head over the full output;
 *  - cut at the byte limit, the parent's own smaller cap dropped the note, so
 *    the agent could not tell anything was missing.
 * Both only exist across the child → parent → context path, so this drives
 * the real binary against a mock LLM.
 */
#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 600
#include "mock_server.h"
#include "test_integ.h"
#include <limits.h>
#include <sys/stat.h>

#define DB_PATH "/tmp/cclaw_integ_tool_spill.db"
#define LOG1    "/tmp/cclaw_integ_tool_spill_run1.log"
#define LOG2    "/tmp/cclaw_integ_tool_spill_run2.log"
#define WS_DIR  "/tmp/cclaw_integ_tool_spill_ws"
#define FAIL(m) do { fprintf(stderr, "FAIL: %s\n", m); return 1; } while (0)

static IntegEnv g_env = {.db = DB_PATH, .workspace = WS_DIR};
#define db_count(sql) integ_db_int(DB_PATH, (sql), NULL)
#define db_exec(sql) integ_db_exec(DB_PATH, (sql))

/* 5000 short lines: over the line limit, far under the byte limit. */
static const char *RESP_CALL_LINES =
    "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":null,"
    "\"tool_calls\":[{\"id\":\"call_L\",\"type\":\"function\",\"function\":"
    "{\"name\":\"js_eval\",\"arguments\":\"{\\\"code\\\":\\\"var a=[];for(var i=1;i<=5000;i++)a.push(i);a.join(String.fromCharCode(10))\\\"}\"}}]},"
    "\"finish_reason\":\"tool_calls\"}],"
    "\"usage\":{\"prompt_tokens\":10,\"completion_tokens\":5}}";

/* One 200000-character line: over the byte limit, one line. */
static const char *RESP_CALL_BYTES =
    "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":null,"
    "\"tool_calls\":[{\"id\":\"call_B\",\"type\":\"function\",\"function\":"
    "{\"name\":\"js_eval\",\"arguments\":\"{\\\"code\\\":\\\"var s='';for(var i=0;i<200000;i++)s+='a';s\\\"}\"}}]},"
    "\"finish_reason\":\"tool_calls\"}],"
    "\"usage\":{\"prompt_tokens\":10,\"completion_tokens\":5}}";

/* The read-back the call_L result names, made by the next js_eval. The
 * path is relative to the workspace, the child's working directory. */
static const char *RESP_CALL_READ_FMT =
    "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":null,"
    "\"tool_calls\":[{\"id\":\"call_R\",\"type\":\"function\",\"function\":"
    "{\"name\":\"js_eval\",\"arguments\":\"{\\\"code\\\":\\\"fs.readFile('.tool_results/%lld/call_L.out', {lines:[2500,2501]})\\\"}\"}}]},"
    "\"finish_reason\":\"tool_calls\"}],"
    "\"usage\":{\"prompt_tokens\":10,\"completion_tokens\":5}}";

static const char *RESP_FINAL =
    "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":\"acknowledged\"},"
    "\"finish_reason\":\"stop\"}],\"usage\":{\"prompt_tokens\":10,\"completion_tokens\":5}}";

/* ── helpers ─────────────────────────────────────────────────────── */

/* ── assertions ──────────────────────────────────────────────────── */

/* The stored result for `call_id`. */
static int stored(const char *call_id, char *content, size_t cap) {
    content[0] = '\0';
    sqlite3 *db = db_open(DB_PATH);
    if (!db) FAIL("db_open");
    sqlite3_stmt *s;
    if (sqlite3_prepare_v2(db, "SELECT content FROM entries WHERE type='tool_result'"
                               " AND tool_call_id=?1", -1, &s, NULL) == SQLITE_OK) {
        sqlite3_bind_text(s, 1, call_id, -1, SQLITE_STATIC);
        if (sqlite3_step(s) == SQLITE_ROW) {
            const char *t = (const char *)sqlite3_column_text(s, 0);
            if (t) snprintf(content, cap, "%s", t);
        }
        sqlite3_finalize(s);
    }
    sqlite3_close(db);
    return 0;
}

/* The stored result for `call_id` is under the wire limit, carries the
 * omitted-part note naming a file relative to the workspace `ws`, and that
 * file is at least `min_bytes` long. With `last_line`, the result itself
 * still ends with the output's last line (before the read-back line) and
 * names the read-back call. */
static int check_spilled(const char *call_id, const char *ws, long min_bytes,
                         const char *last_line) {
    static char content[70000];
    if (stored(call_id, content, sizeof(content))) return 1;
    size_t len = strlen(content);
    if (len == 0) { fprintf(stderr, "FAIL: no result for %s\n", call_id); return 1; }
    if (len >= 64 * 1024) { fprintf(stderr, "FAIL: %s result is %zu bytes\n", call_id, len); return 1; }
    char *note = strstr(content, "[... omitted ");
    char *path = note ? strstr(note, "full output: ") : NULL;
    if (!path) {
        fprintf(stderr, "FAIL: %s result (%zu bytes) carries no note naming the full output\n",
                call_id, len);
        return 1;
    }
    path += strlen("full output: ");
    char *end = strstr(path, " (");
    if (!end) FAIL("note names no size");
    char rel[256], full[PATH_MAX];
    snprintf(rel, sizeof(rel), "%.*s", (int)(end - path), path);
    if (rel[0] == '/') { fprintf(stderr, "FAIL: %s names %s, not a workspace path\n", call_id, rel); return 1; }
    snprintf(full, sizeof(full), "%s/%s", ws, rel);
    struct stat st;
    if (stat(full, &st) != 0) { fprintf(stderr, "FAIL: %s is missing\n", full); return 1; }
    if (st.st_size < min_bytes) {
        fprintf(stderr, "FAIL: %s: the saved output is %lld bytes, expected at least %ld —"
                        " it holds the head, not the full output\n",
                call_id, (long long)st.st_size, min_bytes);
        return 1;
    }
    if (last_line) {
        char want[512];
        snprintf(want, sizeof(want), "\n%s\n[read the omitted lines with fs.readFile('%s', {lines: [",
                 last_line, rel);
        if (!strstr(content, want)) {
            fprintf(stderr, "FAIL: %s: the result does not keep its last line %s before the"
                            " read-back call:\n%s\n", call_id, last_line,
                    content + (len > 600 ? len - 600 : 0));
            return 1;
        }
    }
    return 0;
}

static void cleanup_files(void) {
    test_db_clean(DB_PATH);
    unlink(LOG1);
    unlink(LOG2);
    if (system("rm -rf " WS_DIR) != 0) { /* nothing to remove */ }
}

int main(void) {
    TEST_INIT();
    alarm(40);   /* below make's 45s wrapper: fail loud, not hung */

    cleanup_files();
    mkdir(WS_DIR, 0700);

    char exe[PATH_MAX];
    if (!realpath("build/cclaw", exe)) FAIL("realpath build/cclaw (run from repo root)");

    int port = mock_server_start();
    if (port < 0) FAIL("mock_server_start");
    char url[64];
    snprintf(url, sizeof(url), "http://127.0.0.1:%d/v1", port);
    g_env.url = url;

    int rc = 1;
    if (integ_seed_provider(DB_PATH, url, 0, 0) != 0) { fprintf(stderr, "FAIL: seed\n"); goto done; }

    /* ── run 1: create the session (and the agent + tool rows) ────── */
    mock_server_reset();
    mock_server_enqueue(200, RESP_FINAL);
    mock_server_enqueue(200, RESP_FINAL);
    mock_server_enqueue(200, RESP_FINAL);
    if (integ_run_cli_p(&g_env, exe, "hello", 0, LOG1, 200) < 0) {
        fprintf(stderr, "FAIL: run 1 did not exit\n");
        integ_dump_log(LOG1);
        goto done;
    }
    int64_t sid = db_count("SELECT MAX(id) FROM sessions;");
    if (sid <= 0) { fprintf(stderr, "FAIL: no session after run 1\n"); goto done; }
    if (db_exec("INSERT OR IGNORE INTO grants(agent_name,kind,value,source)"
                "  SELECT name,'tool','js_eval','operator' FROM agents;") != 0) {
        fprintf(stderr, "FAIL: could not grant js_eval\n"); goto done;
    }

    /* ── run 2: both oversized calls and the read-back, one per iteration ── */
    char read_call[1024];
    snprintf(read_call, sizeof(read_call), RESP_CALL_READ_FMT, (long long)sid);
    mock_server_reset();
    mock_server_enqueue(200, RESP_CALL_LINES);
    mock_server_enqueue(200, RESP_CALL_BYTES);
    mock_server_enqueue(200, read_call);
    mock_server_enqueue(200, RESP_FINAL);
    mock_server_enqueue(200, RESP_FINAL);
    if (integ_run_cli_p(&g_env, exe, "make a lot of output", sid, LOG2, 200) < 0) {
        fprintf(stderr, "FAIL: run 2 did not exit\n");
        integ_dump_log(LOG2);
        goto done;
    }
    if (check_spilled("call_L", WS_DIR, 20000, "5000")) { integ_dump_log(LOG2); goto done; }
    if (check_spilled("call_B", WS_DIR, 200000, NULL)) { integ_dump_log(LOG2); goto done; }
    static char back[70000];
    stored("call_R", back, sizeof(back));
    if (strcmp(back, "2500\n2501\n") != 0) {
        fprintf(stderr, "FAIL: the read-back the note names returned [%s]\n", back);
        integ_dump_log(LOG2);
        goto done;
    }

    printf("All tool spill integration tests passed.\n");
    rc = 0;

done:
    mock_server_stop();
    if (rc == 0) cleanup_files();
    return rc;
}
