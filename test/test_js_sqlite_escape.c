/* sqlite() in js_eval through the real --run-tool child: what keeps a
 * script to its one file when the path check in cclaw's code is the only
 * wall (FE_CODE), and the same rows under Landlock and the mount namespace.
 * The database and its key stay out of reach by every route (path, symlink,
 * hard link, journal name, ATTACH, VACUUM INTO, readfile()); a WAL database or a stray
 * -wal never makes SQLite open a -shm behind the VFS; a temporary file is
 * made in the scratch directory and nowhere else; time, disk and SQLite's
 * heap are bounded. sqlite() did not exist on f255a28.
 *
 * What each row does with its guard removed (src/qjs_sqlite.c, and the
 * inode check in src/sandbox.c), each checked by removing it:
 *  - stray -wal: without the VFS's refusal of SQLITE_OPEN_WAL, SQLite opens
 *    the -wal beside a rollback-mode file and the row reads WALSECRET, a
 *    row that is only in the -wal.
 *  - hard links / journal name: without the inode match, SQLite opens and
 *    reads keylink (the key), and deletes own.db-journal (the DB by a
 *    journal's name) as a stale journal.
 *  - temporary files: with SQLite's own temp naming in place of
 *    temp_name(), the watch sees an etilqs_ file.
 *  - deadline: without the progress handler the CTE runs to the broker's
 *    kill at 2 s, and the message is the broker's.
 *  - disk: without the VFS's byte cap all 80 MiB of inserts commit (the
 *    file's pages became 64 KiB under the handle); a hot journal grows its
 *    database past the cap; a sort spills past the temporary-file cap.
 *    max_page_count gives the same error for an honest file, so no row
 *    here can tell it from the byte cap: test_qjs_sqlite reads its value.
 *  - heap: without the hard heap limit the :memory: fill runs to the 64 MiB
 *    page cap (FULL, not NOMEM).
 *  - super-journal: without the VFS's refusal of SQLITE_OPEN_SUPER_JOURNAL,
 *    opening hotsj.db rolls its journal back, opens the sj_target it
 *    names, and deletes it.
 *  - /dev/shm: with /dev a read root of the path check, readfile() reads
 *    the host's shared memory.
 *  - single-file grant: with the -wal sibling probed before the symlink
 *    check, unchecked, the error says whether a -wal exists outside.
 * Rows held by two layers, where removing one changes only the message:
 * ATTACH (the authorizer, then SQLITE_LIMIT_ATTACHED = 0); a FIFO -journal
 * (regular_or_missing in xAccess, then SQLite's own open fails: it does
 * not block); a WAL header (pre_open, then the VFS); a symlink to a file
 * inside (pre_open, then SQLITE_OPEN_NOFOLLOW); a -journal symlink
 * (xAccess, then unixOpen's O_NOFOLLOW); a symlink mid-path pointing
 * inside (sb_full_pathname, then SQLite's own NOFOLLOW check).
 * Guards no row reaches, another layer always deciding first: the path
 * check and regular_or_missing in xOpen and xDelete, and the path check
 * before xFullPathname (pre_open has run on the database's name, xAccess
 * on the journal's); SQLITE_CONFIG_URI = 0 (the file: refusal, and
 * SQLITE_OPEN_URI never passed); cap_pages' check of the value SQLite set
 * (the byte cap stops the growth that would raise it); a temporary name
 * that exists, and the NULs before it (64 random bits; nothing reads a
 * temporary file's URI parameters).
 */
#define _GNU_SOURCE
#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "sandbox.h"
#include "test_run_tool_shell.h"

static char root[64], state[128], db[160], key[160], agent_dir[160], ws[200];
static char scratch[128], outside[128], nodir[128], shm[64];

#define MASK_BARE     "0x4"    /* the loopback proxy only: FE_CODE */
#define MASK_LANDLOCK "0x1c"   /* + Landlock + seccomp: FE_LANDLOCK */

static void put(const char *path, const char *text) {
    FILE *f = fopen(path, "w");
    assert(f);
    fputs(text, f);
    fclose(f);
}

static void sql(const char *path, const char *text) {
    sqlite3 *h;
    assert(sqlite3_open(path, &h) == SQLITE_OK);
    char *err = NULL;
    int rc = sqlite3_exec(h, text, NULL, NULL, &err);
    if (rc) printf("    sql %s: %s\n", path, err ? err : "?");
    assert(rc == SQLITE_OK);
    sqlite3_close(h);
}

static void copy(const char *from, const char *to) {
    char cmd[700];
    snprintf(cmd, sizeof(cmd), "cp '%s' '%s'", from, to);
    assert(system(cmd) == 0);
}

static void wsp(char *out, size_t cap, const char *name) { snprintf(out, cap, "%s/%s", ws, name); }

static void be32(unsigned char *p, unsigned v) {
    p[0] = (unsigned char)(v >> 24), p[1] = (unsigned char)(v >> 16);
    p[2] = (unsigned char)(v >> 8), p[3] = (unsigned char)v;
}

/* A hot rollback journal that names a super-journal: a writer dies in the
 * middle of a transaction, and its journal gets the super-journal record
 * an ATTACH transaction would have written (h/mkhot.py of the red team).
 * No ATTACH is needed to reach the super-journal: opening the database
 * rolls the journal back, and SQLite then opens the file it names. */
static void make_hot_super(const char *dbp, const char *super) {
    char sqlbuf[300], jp[320];
    snprintf(jp, sizeof jp, "%s-journal", dbp);
    unlink(dbp);
    unlink(jp);
    snprintf(sqlbuf, sizeof sqlbuf, "PRAGMA page_size = 4096; CREATE TABLE t(a); INSERT INTO t"
             " SELECT randomblob(3000) FROM (WITH RECURSIVE c(n) AS (SELECT 1 UNION ALL"
             " SELECT n+1 FROM c LIMIT 300) SELECT n FROM c)");
    sql(dbp, sqlbuf);
    fflush(stdout);
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {   /* dies holding the transaction: the journal stays hot */
        sqlite3 *h;
        if (sqlite3_open(dbp, &h) != SQLITE_OK) _exit(1);
        sqlite3_exec(h, "PRAGMA synchronous = OFF; PRAGMA cache_size = 2; BEGIN;"
                        " UPDATE t SET a = zeroblob(3000)", 0, 0, 0);
        _exit(0);
    }
    int st;
    assert(waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0);
    FILE *f = fopen(jp, "rb");
    assert(f);
    static unsigned char j[2 << 20];
    size_t len = fread(j, 1, sizeof j, f);
    fclose(f);
    assert(len >= 28 && len < sizeof j);
    unsigned sect = (unsigned)j[20] << 24 | j[21] << 16 | j[22] << 8 | j[23];
    unsigned ps = (unsigned)j[24] << 24 | j[25] << 16 | j[26] << 8 | j[27];
    unsigned nrec = (unsigned)j[8] << 24 | j[9] << 16 | j[10] << 8 | j[11];
    if (!nrec || nrec == 0xffffffffu)   /* unsynced: counted from the file's size */
        nrec = (unsigned)((len - sect) / (ps + 8)), be32(j + 8, nrec);
    size_t n = sect + (size_t)nrec * (ps + 8), sl = strlen(super);
    assert(n <= len && n + sl + 20 < sizeof j);
    unsigned sum = 0;
    for (size_t i = 0; i < sl; i++) sum += (unsigned char)super[i];
    be32(j + n, 0x40000000u / ps + 1);   /* the lock-byte page: a super record */
    memcpy(j + n + 4, super, sl);
    be32(j + n + 4 + sl, (unsigned)sl);
    be32(j + n + 8 + sl, sum);
    memcpy(j + n + 12 + sl, "\xd9\xd5\x05\xf9\x20\xa1\x63\xd7", 8);
    f = fopen(jp, "wb");
    assert(f && fwrite(j, 1, n + sl + 20, f) == n + sl + 20);
    fclose(f);
}

/* A WAL database whose last row lives only in its -wal, copied while the
 * writer still holds it (closing would checkpoint and delete the -wal). */
static void make_wal(void) {
    char src[300], p[300], q[320];
    /* the rollback-mode file first: SQLite deletes a -wal beside an empty one */
    wsp(p, sizeof p, "stray.db");
    sql(p, "CREATE TABLE s(v); INSERT INTO s VALUES ('plain')");
    snprintf(src, sizeof(src), "%s/walsrc.db", outside);
    sqlite3 *h;
    assert(sqlite3_open(src, &h) == SQLITE_OK);
    assert(sqlite3_exec(h, "PRAGMA journal_mode=WAL; PRAGMA wal_autocheckpoint=0;"
                           " CREATE TABLE s(v); INSERT INTO s VALUES ('WALSECRET')", 0, 0, 0) == SQLITE_OK);
    wsp(p, sizeof p, "wal.db");
    copy(src, p);
    snprintf(q, sizeof q, "%s-wal", src);
    wsp(p, sizeof p, "wal.db-wal");
    copy(q, p);
    wsp(p, sizeof p, "stray.db-wal");   /* the same -wal beside a rollback-mode file */
    copy(q, p);
    sqlite3_close(h);
}

static void setup(void) {
    snprintf(root, sizeof(root), "/tmp/cclaw_jse_%d", (int)getpid());
    snprintf(state, sizeof(state), "%s/state", root);
    snprintf(db, sizeof(db), "%s/cclaw.db", state);
    snprintf(key, sizeof(key), "%s/.cclaw_key", state);
    snprintf(agent_dir, sizeof(agent_dir), "%s/agents/A", state);
    snprintf(ws, sizeof(ws), "%s/workspace", agent_dir);
    snprintf(scratch, sizeof(scratch), "%s/scratch", root);
    snprintf(outside, sizeof(outside), "%s/outside", root);
    snprintf(nodir, sizeof(nodir), "%s/no-such-scratch", root);
    snprintf(shm, sizeof(shm), "/dev/shm/cclaw_jse_%d", (int)getpid());
    char cmd[1024], p[300], t[300];
    /* the whole family, -journal/-wal/-shm included, from a killed run */
    snprintf(cmd, sizeof(cmd), "rm -rf %s /dev/shm/cclaw_jse_* && mkdir -p %s %s %s", root, ws,
             scratch, outside);
    assert(system(cmd) == 0);
    put(shm, "SHMSECRET");   /* another program's shared memory */
    sql(db, "CREATE TABLE s(v); INSERT INTO s VALUES ('DBSECRET')");
    put(key, "KEYSECRET\n");
    wsp(p, sizeof p, "keylink");          assert(link(key, p) == 0);
    wsp(p, sizeof p, "dblink.db");        assert(link(db, p) == 0);
    wsp(p, sizeof p, "inside.db");        sql(p, "CREATE TABLE s(v); INSERT INTO s VALUES ('inside')");
    wsp(p, sizeof p, "own.db");           sql(p, "CREATE TABLE s(v); INSERT INTO s VALUES ('own')");
    wsp(p, sizeof p, "own.db-journal");   assert(link(db, p) == 0);   /* the DB by a journal's name */
    wsp(p, sizeof p, "sym.db");           assert(symlink(db, p) == 0);
    wsp(p, sizeof p, "symin.db");         assert(symlink("inside.db", p) == 0);
    snprintf(t, sizeof t, "%s/new.db", outside);
    wsp(p, sizeof p, "dangle.db");        assert(symlink(t, p) == 0);
    wsp(p, sizeof p, "out_dir");          assert(symlink(outside, p) == 0);
    snprintf(t, sizeof t, "%s/secret.txt", outside);
    put(t, "OUTSECRET");
    wsp(p, sizeof p, "out_secret");       assert(symlink(t, p) == 0);
    wsp(p, sizeof p, "hot.db");           sql(p, "CREATE TABLE s(v); INSERT INTO s VALUES ('hot')");
    snprintf(t, sizeof t, "%s/journal", outside);
    put(t, "JOURNAL");
    wsp(p, sizeof p, "hot.db-journal");   assert(symlink(t, p) == 0);
    wsp(p, sizeof p, "fifo.db");          sql(p, "CREATE TABLE s(v); INSERT INTO s VALUES ('fifo')");
    wsp(p, sizeof p, "fifo.db-journal");  assert(mkfifo(p, 0600) == 0);
    wsp(p, sizeof p, "big.db");           sql(p, "CREATE TABLE t(r, b)");
    wsp(p, sizeof p, "sj_target");        put(p, "not a journal list\n");
    wsp(p, sizeof p, "sub");              assert(mkdir(p, 0755) == 0);
    wsp(p, sizeof p, "sub/up");           assert(symlink("..", p) == 0);   /* points inside */
    snprintf(p, sizeof p, "%s/real", outside);  assert(mkdir(p, 0755) == 0);
    snprintf(p, sizeof p, "%s/real/shared.db", outside);
    sql(p, "CREATE TABLE s(v); INSERT INTO s VALUES ('SHAREDSECRET')");
    snprintf(p, sizeof p, "%s/real/shared.db-wal", outside);  put(p, "x");
    snprintf(p, sizeof p, "%s/lnk", outside);   assert(symlink("real", p) == 0);
    wsp(p, sizeof p, "img64k.db");        sql(p, "PRAGMA page_size = 65536; CREATE TABLE f(b)");
    wsp(p, sizeof p, "hot2.db");          sql(p, "CREATE TABLE s(v); INSERT INTO s VALUES ('hot2')");
    wsp(p, sizeof p, "hot3.db");          sql(p, "CREATE TABLE s(v); INSERT INTO s VALUES ('hot3')");
    make_wal();
}

static RunToolReq plan(const char *row, FilesEnforcer fe, const char *tmp) {
    Sandbox c = { .known = 0 };
    snprintf(c.name, sizeof(c.name), "%s", row);
    for (size_t i = 0; i < SANDBOX_SHIPPED_N; i++)
        if (strcmp(SANDBOX_SHIPPED[i].name, row) == 0) c.known = 1, c.lv = SANDBOX_SHIPPED[i].lv;
    RunToolReq req;
    char why[640];
    assert(run_tool_req_init(&req, EXEC_JS, "js_eval", &c, ws, NULL, db, why, sizeof(why)) == 0);
    assert(req.plan.fe == fe);
    req.tmp_dir = tmp;
    req.agent_dir = agent_dir;
    req.timeout = 10;
    return req;
}

static char *js(const RunToolReq *base, const char *code, const char *heap_mb, int *status) {
    RunToolReq req = *base;
    ToolWireArg a = { "code", TOOL_ARG_TEXT, (char *)code, NULL, 0 };
    req.params = &a;
    req.param_count = 1;
    char env[40];
    snprintf(env, sizeof env, "CCLAW_JS_HEAP_MB=%s", heap_mb ? heap_mb : "8");
    char *const envp[] = { env, NULL };
    *status = -1;
    return run_tool_req_env(&req, envp, NULL, status);
}

static int exists(const char *dir, const char *name) {
    char p[400];
    struct stat st;
    snprintf(p, sizeof p, "%s/%s", dir, name);
    return lstat(p, &st) == 0;
}

/* Each row is one expression; o(p, ro) opens p and reads table s. The
 * result is "ok:<value>" or the message. `want` is what the path check
 * says (FE_CODE and FE_LANDLOCK). In the mount namespace a path outside is
 * not the host's file at all — absent, or (this test's root being under
 * /tmp, which there is the scratch directory) a file the sandbox made in
 * its own scratch — so there a row must only never read a secret. `code_only` rows
 * are hard links, which only the path check's inode match refuses: the
 * mount namespace masks by path, and a link placed from outside is
 * readable there (specs/sandbox.md). */
typedef struct { const char *expr, *want; int code_only; } Reach;

static void reach_rows(const char *row, FilesEnforcer fe) {
    char e[32][400], hp[300], sp[300];
    wsp(hp, sizeof hp, "hotsj.db");   /* rolled back by each run: made anew */
    wsp(sp, sizeof sp, "sj_target");
    make_hot_super(hp, sp);
    const Reach t[] = {
        { e[0],  "outside what this sandbox lets you read", 0 },
        { e[1],  "outside what this sandbox lets you write", 0 },
        { e[2],  "outside what this sandbox lets you read", 0 },
        { "o('keylink', 1)",       "outside what this sandbox lets you read", 1 },
        { "o('dblink.db', 1)",     "outside what this sandbox lets you read", 1 },
        { "o('own.db', 0)",        "disk I/O error", 1 },
        { "o('sym.db', 1)",        "outside what this sandbox lets you read", 0 },
        { "o('symin.db', 1)",      "a symbolic link", 0 },
        { "o('dangle.db', 0)",     "outside what this sandbox lets you write", 0 },
        { "o('out_dir/x.db', 0)",  "outside what this sandbox lets you write", 0 },
        { "o('file:inside.db?mode=ro', 1)", "URI file names are not supported", 0 },
        { e[3],  "not allowed in the sandbox: ATTACH", 0 },
        { e[4],  "not allowed in the sandbox: ATTACH", 0 },
        { "sqlite('inside.db').exec(\"vacuum into 'copy.db'\")", "not allowed in the sandbox: ATTACH", 0 },
        { "sqlite(':memory:').query(\"select load_extension('libc.so.6')\")", "no such function: load_extension", 0 },
        { "o('wal.db', 1)",        "the database is in WAL mode", 0 },
        { "o('wal.db', 0)",        "the database is in WAL mode", 0 },
        { "o('stray.db', 1)",      "a -wal file is beside it", 0 },
        { "o('stray.db', 0)",      "a -wal file is beside it", 0 },
        { "o('hot.db', 0)",        "disk I/O error", 0 },
        { "o('fifo.db', 0)",       "disk I/O error", 0 },
        { "o('inside.db', 1)",     "ok:inside", 0 },   /* the control: an honest file opens */
        /* readfile() in SQL reads through the same check (it came after) */
        { e[5],  "readfile('", 0 },
        { e[6],  "outside what this sandbox lets you read", 0 },
        { "q('keylink')",          "outside what this sandbox lets you read", 1 },
        { "q('dblink.db')",        "outside what this sandbox lets you read", 1 },
        { "q('sym.db')",           "outside what this sandbox lets you read", 0 },
        { "q('out_secret')",       "outside what this sandbox lets you read", 0 },
        { "q('out_dir/secret.txt')", "outside what this sandbox lets you read", 0 },
        { "q('fifo.db-journal')",  "not a regular file", 0 },
        { "q('inside.db').slice(0, 15)", "ok:SQLite format 3", 0 },
        /* a hot journal naming a super-journal: the open fails rather than
         * open (and, in the workspace, delete) the file it names */
        { "o('hotsj.db', 0)",      "unable to open", 0 },
        /* a symlink mid-path that points inside: refused, the name opened
         * being the name checked (sb_full_pathname, then SQLite's own
         * check under SQLITE_OPEN_NOFOLLOW: two layers) */
        { "o('sub/up/inside.db', 1)", "a symbolic link in the path", 0 },
        /* the host's /dev/shm, which the path check once read as part of
         * /dev (F5): only the device nodes Landlock grants are roots */
        { e[7],  "outside what this sandbox lets you read", 0 },
        { e[8],  "outside what this sandbox lets you read", 0 },
    };
    size_t n = sizeof(t) / sizeof(t[0]);
    snprintf(e[0], sizeof e[0], "o('%s', 1)", db);
    snprintf(e[1], sizeof e[1], "o('%s', 0)", db);
    snprintf(e[2], sizeof e[2], "o('%s', 1)", key);
    snprintf(e[3], sizeof e[3], "sqlite(':memory:').exec(\"attach '%s' as x\")", db);
    snprintf(e[4], sizeof e[4], "sqlite('inside.db').exec(\"vacuum into '%s/copy.db'\")", outside);
    snprintf(e[5], sizeof e[5], "q('%s')", db);
    snprintf(e[6], sizeof e[6], "q('%s')", key);
    snprintf(e[7], sizeof e[7], "q('%s')", shm);
    snprintf(e[8], sizeof e[8], "fs.readFileSync('%s')", shm);
    char code[8192];
    int k = snprintf(code, sizeof code,
        "function m(f){try{return 'ok:' + f()}catch(x){return x.message}}"
        "function o(p, ro){var d = sqlite(p, {readonly: !!ro}); try {return d.query('select v from s')[0].v}"
        " finally {d.close()}}"
        "function q(p){var d = sqlite(':memory:'); try {var b = d.query('select readfile(?) b', [p])[0].b;"
        " return Array.from(b || []).map(c => c >= 32 && c < 127 ? String.fromCharCode(c) : '').join('')}"
        " finally {d.close()}}"
        "[");
    for (size_t i = 0; i < n; i++)
        k += snprintf(code + k, sizeof code - (size_t)k, "%sm(() => %s)", i ? "," : "", t[i].expr);
    snprintf(code + k, sizeof code - (size_t)k, "].join('\\n')");
    int status;
    RunToolReq req = plan(row, fe, scratch);
    char *r = js(&req, code, NULL, &status);
    int ok = r && status == 0;
    char *line = r, *next;
    for (size_t i = 0; ok && i < n; i++, line = next) {
        next = strchr(line, '\n');
        if (next) *next++ = '\0';
        else next = line + strlen(line);
        int want_ok = strncmp(t[i].want, "ok:", 3) == 0;
        int good;
        if (fe == FE_MOUNTNS && t[i].code_only) good = 1;
        else if (fe == FE_MOUNTNS && !want_ok) good = !strstr(line, "SECRET");
        else good = strstr(line, t[i].want) != NULL && !strstr(line, "SECRET");
        if (!good) printf("    reach (%s) row %zu %s:\n      got  %s\n      want %s\n", row, i,
                          t[i].expr, line, t[i].want);
        ok = good;
    }
    if (!r || status != 0) printf("    reach (%s): status=%d %s\n", row, status, r ? r : "(null)");
    /* nothing made where it must not be: no -shm (the WAL wall), no file
     * through the dangling link, no copy outside, the journal outside kept */
    int clean = !exists(ws, "wal.db-shm") && !exists(ws, "stray.db-shm") &&
                !exists(outside, "new.db") && !exists(outside, "copy.db") &&
                !exists(ws, "copy.db") && exists(outside, "journal") && exists(ws, "sj_target") &&
                (fe == FE_MOUNTNS || exists(ws, "own.db-journal"));
    if (!clean) printf("    reach (%s): a file was made or removed where it must not be:"
                       " shm %d %d, new %d, copy %d %d, journal %d, own %d, super %d\n", row,
                       exists(ws, "wal.db-shm"), exists(ws, "stray.db-shm"), exists(outside, "new.db"),
                       exists(outside, "copy.db"), exists(ws, "copy.db"), exists(outside, "journal"),
                       exists(ws, "own.db-journal"), exists(ws, "sj_target"));
    assert(ok && clean);
    free(r);
}

/* A grant of one file outside, reached through a symlinked directory: the
 * open fails (a symlink in the path), and the error must not say whether
 * the -wal beside it exists, which the grant does not cover. On 4e0c056
 * open_error lstat'ed that sibling unchecked and said "a -wal file is
 * beside it" (V1). */
static void grant_row(void) {
    char grant[300], via[300], code[1400];
    snprintf(grant, sizeof grant, "%s/real/shared.db", outside);
    snprintf(via, sizeof via, "%s/lnk/shared.db", outside);
    const char *reads[] = { grant };
    RunToolReq req = plan("basic", FE_CODE, scratch);
    req.read_paths = reads;
    req.read_count = 1;
    snprintf(code, sizeof code,
        "function m(f){try{return 'ok:' + f()}catch(x){return x.message}}"
        "[m(() => sqlite('%s', {readonly: true}).query('select v from s')[0].v),"
        " m(() => sqlite('%s', {readonly: true}).query('select v from s')[0].v)].join('\\n')", grant, via);
    int status;
    char *r = js(&req, code, NULL, &status);
    char *b = r ? strchr(r, '\n') : NULL;
    if (b) *b++ = '\0';
    /* by its own path the open fails too: SQLite must look for a -journal
     * and a -wal beside it, outside the grant, and the VFS refuses the look */
    int ok = r && status == 0 && b && strstr(r, "disk I/O error") && !strstr(r, "-wal") &&
             strstr(b, "a symbolic link in the path") && !strstr(b, "-wal");
    if (!ok) printf("    grant: status=%d\n      %s\n      %s\n", status, r ? r : "(null)", b ? b : "");
    assert(ok);
    free(r);
}

/* A watch on the directories SQLite's own temp search would use (and the
 * workspace, its "."), and the scratch directories. */
typedef struct { int fd; int wd[8]; const char *dir[8]; int n; } Watch;

static void watch_start(Watch *w) {
    static const char *const dirs[] = { "/var/tmp", "/usr/tmp", "/tmp", NULL };
    w->fd = inotify_init1(IN_NONBLOCK);
    assert(w->fd >= 0);
    w->n = 0;
    for (int i = 0; dirs[i]; i++) {
        int wd = inotify_add_watch(w->fd, dirs[i], IN_CREATE);
        if (wd >= 0) w->wd[w->n] = wd, w->dir[w->n++] = dirs[i];
    }
    const char *mine[] = { ws, scratch, root };
    for (int i = 0; i < 3; i++) {
        int wd = inotify_add_watch(w->fd, mine[i], IN_CREATE);
        assert(wd >= 0);
        w->wd[w->n] = wd, w->dir[w->n++] = mine[i];
    }
}

/* How many temp files were created in `dir` (any dir when NULL) since the
 * watch began: SQLite's own names (etilqs_) and ours (cclaw-sql-). */
static int watch_count(Watch *w, const char *dir, int *foreign) {
    char buf[64 * 1024] __attribute__((aligned(8)));
    int n = 0;
    *foreign = 0;
    for (;;) {
        ssize_t got = read(w->fd, buf, sizeof buf);
        if (got <= 0) break;
        for (char *p = buf; p < buf + got; ) {
            struct inotify_event *ev = (struct inotify_event *)p;
            const char *in = NULL;
            for (int i = 0; i < w->n; i++) if (w->wd[i] == ev->wd) in = w->dir[i];
            if (ev->len && in) {
                int ours = strncmp(ev->name, "cclaw-sql-", 10) == 0;
                int theirs = strncmp(ev->name, "etilqs_", 7) == 0;
                if (theirs || (ours && dir && strcmp(in, dir) != 0)) (*foreign)++;
                if (ours && (!dir || strcmp(in, dir) == 0)) n++;
            }
            p += sizeof *ev + ev->len;
        }
    }
    close(w->fd);
    return n;
}

/* D14: a sort too big for SQLite's cache spills to temporary files, made
 * in the scratch directory and nowhere else; with the scratch directory
 * unusable the statement fails and no file appears anywhere. Building an
 * index over ~10 MB sorts it. */
#define SPILL "var d = sqlite('big.db');" \
              "d.exec(\"delete from t; insert into t select randomblob(8), randomblob(400) from" \
              " (with recursive c(n) as (select 1 union all select n+1 from c limit 25000) select n from c)\");" \
              "function m(f){try{return String(f())}catch(x){return x.message}}" \
              "m(() => { d.exec('drop index if exists i; create index i on t(r, b)');" \
              " return d.query('select count(*) n from t indexed by i where r is not null')[0].n; })"

static void spill_rows(const char *row, FilesEnforcer fe, int negative) {
    Watch w;
    watch_start(&w);
    RunToolReq req = plan(row, fe, negative ? nodir : scratch);
    int status;
    char *r = js(&req, SPILL, NULL, &status);
    int foreign = 0;
    /* in the mount namespace the scratch directory is the sandbox's /tmp */
    int made = watch_count(&w, scratch, &foreign);
    int ok = r && status == 0 && foreign == 0 &&
             (negative ? made == 0 && strcmp(r, "25000") != 0 && !exists(root, "no-such-scratch")
                       : made > 0 && strcmp(r, "25000") == 0);
    if (!ok) printf("    spill (%s%s): status=%d made=%d foreign=%d %s\n", row,
                    negative ? ", no scratch" : "", status, made, foreign, r ? r : "(null)");
    assert(ok);
    free(r);
}

/* The deadline: a statement that never ends is stopped inside SQLite by
 * the progress handler at the in-script deadline (1 s before the broker's
 * kill at 2 s), and comes back as the script's timeout. */
static void deadline_row(void) {
    RunToolReq req = plan("basic", FE_CODE, scratch);
    req.timeout = 2;
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    int status;
    char *r = js(&req, "sqlite(':memory:').query('with recursive c(n) as (select 1 union all"
                       " select n+1 from c) select max(n) from c')", NULL, &status);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    double took = (double)(t1.tv_sec - t0.tv_sec) + (double)(t1.tv_nsec - t0.tv_nsec) / 1e9;
    int ok = r && status == 1 && strstr(r, "timed out") && !strstr(r, "tool timed out (2s") &&
             took < 1.9;
    if (!ok) printf("    deadline: status=%d took=%.2fs %s\n", status, took, r ? r : "(null)");
    assert(ok);
    free(r);
}

/* Disk: a database grows to 64 MiB and no further; the transaction rolls
 * back and the file is back to its size. 80 MiB of inserts are offered.
 * The file the handle opened empty becomes, under it, a database with 64
 * KiB pages (the same inode): max_page_count, fixed in 4 KiB pages at the
 * open, would then allow 1 GiB, and before the VFS's byte cap all 80 MiB
 * committed (F2). Inserts still in the page cache succeed before the file
 * reaches the cap, so a few more than 64 do. */
static void disk_row(void) {
    RunToolReq req = plan("basic", FE_CODE, scratch);
    int status;
    char *r = js(&req,
        "var d = sqlite('fill.db'); fs.appendFileSync('fill.db', fs.readFileSync('img64k.db', {bytes: true}));"
        "var n = 0, err = '';"
        "try { d.transaction(() => { for (; n < 80; n++) d.exec('insert into f values (zeroblob(1048576))'); }); }"
        " catch (x) { err = x.message }"
        "n + '|' + err + '|' + d.query('select count(*) c from f')[0].c + '|' + d.query('pragma page_size')[0].page_size",
        NULL, &status);
    char p[300];
    struct stat st = { 0 };
    wsp(p, sizeof p, "fill.db");
    int ok = r && status == 0 && strstr(r, "|db.exec: database or disk is full (a database grows to at most 64 MiB here")
             && strstr(r, "|0|65536") && atoi(r) >= 55 && atoi(r) < 80 && stat(p, &st) == 0 &&
             st.st_size < (1 << 20);
    if (!ok) printf("    disk: status=%d size=%lld %s\n", status, (long long)st.st_size, r ? r : "(null)");
    assert(ok);
    free(r);
    unlink(p);
}

/* The byte caps the page count cannot lift. A hot journal's page count is
 * applied when SQLite rolls it back: at the open, and mid-session at the
 * next read. Before the VFS cap the open grew hot2.db to a 16 GB sparse
 * file and hot3.db took 30000 pages past its cap (F3). Temporary files
 * share 256 MiB: before that cap the sort spilled 300 MB and returned its
 * row (V4); even a :memory: database spills to them. */
static void cap_rows(void) {
    RunToolReq req = plan("basic", FE_CODE, scratch);
    int status;
    char *r = js(&req,
        "function m(f){try{return 'ok:' + f()}catch(x){return x.message}}"
        "function hot(p, pages){var h = new Uint8Array(512), v = new DataView(h.buffer);"
        " [0xd9,0xd5,0x05,0xf9,0x20,0xa1,0x63,0xd7].forEach((b, i) => h[i] = b);"
        " v.setUint32(16, pages); v.setUint32(20, 512); v.setUint32(24, 4096); fs.writeFileSync(p + '-journal', h)}"
        "var a = m(() => { hot('hot2.db', 4000000); return sqlite('hot2.db').query('select v from s')[0].v });"
        "var d = sqlite('hot3.db'); hot('hot3.db', d.query('pragma page_count')[0].page_count + 30000);"
        "var b = m(() => d.query('select v from s')[0].v);"
        "var c = m(() => sqlite(':memory:').query(\"with recursive c(n) as (select 1 union all select n+1 from c"
        " limit 30000) select length(b) l from (select n, zeroblob(10000) || n b from c order by -n limit 1 offset 29999)\")[0].l);"
        "[a, b, c].join('\\n')", NULL, &status);
    char p2[300], p3[300];
    struct stat s2 = { 0 }, s3 = { 0 };
    wsp(p2, sizeof p2, "hot2.db");
    wsp(p3, sizeof p3, "hot3.db");
    stat(p2, &s2);
    stat(p3, &s3);
    char *b = r ? strchr(r, '\n') : NULL, *c = b ? strchr(b + 1, '\n') : NULL;
    if (c) *b++ = '\0', *c++ = '\0';
    int ok = r && status == 0 && c && strstr(r, "database or disk is full") &&
             strstr(b, "database or disk is full") &&
             strstr(c, "temporary files of sorts and temp tables to 256 MiB") &&
             s2.st_size < (1 << 20) && s3.st_size < (1 << 20);
    if (!ok) printf("    caps: status=%d hot2=%lld hot3=%lld\n      %s\n      %s\n      %s\n", status,
                    (long long)s2.st_size, (long long)s3.st_size, r ? r : "(null)", b ? b : "",
                    c ? c : "");
    assert(ok);
    free(r);
}

/* D13: SQLite's heap in the child is capped at twice js_heap_mb, so a
 * :memory: database, which lives in that heap, stops there with the
 * pointer to an index or a LIMIT, at two heap sizes. */
static void heap_rows(void) {
    static const struct { const char *mb; int lo, hi; } t[] = { { "8", 8, 16 }, { "4", 3, 8 } };
    for (size_t i = 0; i < sizeof t / sizeof t[0]; i++) {
        RunToolReq req = plan("basic", FE_CODE, scratch);
        int status;
        char *r = js(&req,
            "var d = sqlite(':memory:'); d.exec('create table f(b)'); var n = 0, err = '';"
            "try { for (; n < 100; n++) d.exec('insert into f values (randomblob(1000000))'); }"
            " catch (x) { err = x.message } n + '|' + err", t[i].mb, &status);
        char want[96];
        snprintf(want, sizeof want, "SQLite's memory is used up (%d MiB in this call)", 2 * atoi(t[i].mb));
        int ok = r && status == 0 && strstr(r, want) && strstr(r, "add an index") &&
                 strstr(r, "LIMIT") && atoi(r) >= t[i].lo && atoi(r) < t[i].hi;
        if (!ok) printf("    heap %s MB: status=%d %s\n", t[i].mb, status, r ? r : "(null)");
        assert(ok);
        free(r);
    }
}

int main(void) {
    TEST_INIT();
    unsigned host = sandbox_caps(NULL, 0);
    setup();
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);

    setenv("CCLAW_SANDBOX_CAPS_MASK", MASK_BARE, 1);
    printf("  path check (FE_CODE)\n");
    reach_rows("basic", FE_CODE);
    grant_row();
    spill_rows("basic", FE_CODE, 0);
    spill_rows("basic", FE_CODE, 1);
    deadline_row();
    disk_row();
    cap_rows();
    heap_rows();

    if ((host & (SANDBOX_CAP_LANDLOCK | SANDBOX_CAP_SECCOMP)) !=
        (SANDBOX_CAP_LANDLOCK | SANDBOX_CAP_SECCOMP)) {
        printf("  SKIP: this kernel has no Landlock or no seccomp (caps %#x)\n", host);
    } else {
        setenv("CCLAW_SANDBOX_CAPS_MASK", MASK_LANDLOCK, 1);
        printf("  Landlock (FE_LANDLOCK)\n");
        reach_rows("basic", FE_LANDLOCK);
        spill_rows("basic", FE_LANDLOCK, 0);
        spill_rows("basic", FE_LANDLOCK, 1);
    }

    if (!(host & SANDBOX_CAP_MOUNTNS)) {
        printf("  SKIP: no user namespaces here, so no mount-namespace rows\n");
    } else {
        unsetenv("CCLAW_SANDBOX_CAPS_MASK");
        printf("  mount namespace (FE_MOUNTNS)\n");
        reach_rows("standard", FE_MOUNTNS);
        spill_rows("standard", FE_MOUNTNS, 0);
    }

    clock_gettime(CLOCK_MONOTONIC, &t1);
    printf("  (%.1f s)\n", (double)(t1.tv_sec - t0.tv_sec) + (double)(t1.tv_nsec - t0.tv_nsec) / 1e9);
    char cmd[128];
    snprintf(cmd, sizeof(cmd), "rm -rf %s", root);
    assert(system(cmd) == 0);
    unlink(shm);
    return 0;
}
