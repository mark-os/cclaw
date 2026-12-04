/* sqlite(path) in the js_eval host (src/qjs_sqlite.c), in-process with no
 * sandbox armed: how values bind and come back, the statement rules, the
 * caps, the deadline, the authorizer's verdicts, hostile database files and
 * the teaching errors. What depends on the child process — the path check,
 * the heap ceiling, the scratch directory for temporary files — runs
 * through the real binary in test_js_sqlite_escape. sqlite() did not exist
 * on 17ff9b2. */
#define _GNU_SOURCE
#include "test_util.h"
#include "qjs_helpers.h"
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <sqlite3.h>
#include <sys/stat.h>
#include <time.h>

static char work[64];

static char *run(const char *code, int timeout, int *is_error) {
    *is_error = 0;
    return qjs_eval_run(code, NULL, NULL, NULL, timeout, is_error);
}

/* Each row is a script and what its result must be: exactly `want`, or
 * contain it when `sub` is set; `err` is whether the call itself fails. */
typedef struct { const char *code, *want; int sub, err; } Row;

static void rows(const Row *t, size_t n, const char *what) {
    for (size_t i = 0; i < n; i++) {
        int is_error = 0;
        char *r = run(t[i].code, 10, &is_error);
        int ok = r && is_error == t[i].err &&
                 (t[i].sub ? strstr(r, t[i].want) != NULL : strcmp(r, t[i].want) == 0);
        if (!ok) printf("    %s row %zu: err=%d got: %s\n    want: %s\n", what, i, is_error,
                        r ? r : "(null)", t[i].want);
        assert(ok);
        free(r);
    }
}

/* m(f) runs f and returns its value, or the message it threw. */
#define M "function m(f){try{return f()}catch(e){return (e && e.constructor ? e.constructor.name : '?') + ': ' + e.message}}" \
          "var d = sqlite(':memory:');"

/* Values in and out: what a JS value binds as (typeof() in SQL) and what a
 * column comes back as. A NaN or a too-big BigInt must never bind as a
 * silent NULL; an integer past 2^53 must come back exact. */
static void test_values(void) {
    static const Row t[] = {
        { M "d.query('select 9007199254740991 a, 9007199254740992 b, -9223372036854775808 c, 1.5 f, null n')[0]",
          "{\"a\":9007199254740991,\"b\":\"9007199254740992\",\"c\":\"-9223372036854775808\",\"f\":1.5,\"n\":null}", 0, 0 },
        { M "[3, 1.5, -0, 2**53, true, null, undefined, 'x', -5n, new Uint8Array([1,2])].map(v => d.query('select typeof(?1) t', [v])[0].t).join()",
          "integer,real,real,real,integer,null,null,text,integer,blob", 0, 0 },
        { M "[NaN, Infinity, -Infinity, 2n**63n, -(2n**63n)-1n].map(v => m(() => d.query('select ?1', [v]))).join('|')",
          "RangeError: db.query: parameter 1 is NaN, which SQL cannot store — pass a finite number or null|"
          "RangeError: db.query: parameter 1 is Infinity, which SQL cannot store — pass a finite number or null|"
          "RangeError: db.query: parameter 1 is Infinity, which SQL cannot store — pass a finite number or null|"
          "RangeError: db.query: parameter 1 is a BigInt outside the 64-bit range SQLite stores — pass it as a string|"
          "RangeError: db.query: parameter 1 is a BigInt outside the 64-bit range SQLite stores — pass it as a string", 0, 0 },
        { M "d.query('select ?1 v', [2n**63n-1n])[0].v", "9223372036854775807", 0, 0 },
        { M "[m(() => d.query('select ?1', [new Date(0)])), m(() => d.query('select ?1', [{a:1}])), m(() => d.query('select ?1', [[1]]))].join('|')",
          "TypeError: db.query: parameter 1 is a Date — pass d.toISOString() or d.getTime()|"
          "TypeError: db.query: parameter 1 is an object or array — pass JSON.stringify(value), and read it back with json_extract or ->>|"
          "TypeError: db.query: parameter 1 is an object or array — pass JSON.stringify(value), and read it back with json_extract or ->>", 0, 0 },
        /* bytes both ways, and an empty blob is a blob, not NULL */
        { M "d.exec('create table b(x)'); d.exec('insert into b values (?), (?)', [new Uint8Array([0,255,7]), new Uint8Array(0)]);"
            "var r = d.query('select x, typeof(x) t, hex(x) h from b'); [r[0].x instanceof Uint8Array, r[0].x.join(), r[0].h, r[1].t, r[1].x.length].join()",
          "true,0,255,7,00FF07,blob,0", 0, 0 },
        /* malformed UTF-8 in a TEXT column is U+FFFD, not a dropped byte */
        { M "var s = d.query(\"select cast(x'61ff62' as text) s\")[0].s; [s.length, s.charCodeAt(1).toString(16)].join()",
          "3,fffd", 0, 0 },
        { M "var s = d.query('select ?1 s', ['a\\ud800b'])[0].s; s.charCodeAt(1).toString(16)", "fffd", 0, 0 },
        /* a column named __proto__ is an own property, not the prototype */
        { M "var r = d.query('select 1 as __proto__, 2 as a, 3 as a')[0]; [Object.getPrototypeOf(r) === Object.prototype, Object.keys(r).join(), r.a].join()",
          "true,__proto__,a,3", 0, 0 },
        { M "d.exec('create table t(x)'); var a = d.exec('insert into t values (1),(2)'); var b = d.exec('insert into t values (?)', [9]);"
            "JSON.stringify([a, b, d.exec('update t set x = x + 1')])",
          "[{\"changes\":2,\"lastInsertRowid\":2},{\"changes\":1,\"lastInsertRowid\":3},{\"changes\":3,\"lastInsertRowid\":3}]", 0, 0 },
    };
    rows(t, sizeof(t) / sizeof(t[0]), "values");
}

/* Parameters by position and by name, and every way the count can be
 * wrong; one statement for query, several for exec only without params. */
static void test_statements(void) {
    static const Row t[] = {
        { M "JSON.stringify([d.query('select :a + @b + $c s', {a:1, b:2, c:3}), d.query('select :a s', [4]), d.query('select ?2 - ?1 s', [1, 5])])",
          "[[{\"s\":6}],[{\"s\":4}],[{\"s\":4}]]", 0, 0 },
        { M "[m(() => d.query('select ?', {a:1})), m(() => d.query('select :a, :b', {a:1})), m(() => d.query('select ?, ?', [1])),"
            " m(() => d.query('select ?')), m(() => d.query('select ?', 5)), m(() => d.query('select 1', [1]))].join('|')",
          "TypeError: db.query: the SQL uses positional ? parameters, so params is an array|"
          "TypeError: db.query: missing parameter 'b'|"
          "RangeError: db.query: the SQL has 2 parameters and 1 were passed|"
          "RangeError: db.query: the SQL has 1 parameter and none were passed — pass an array, or an object for :name parameters|"
          "TypeError: db.query: params is an array (for ?) or an object (for :name)|"
          "RangeError: db.query: the SQL has 0 parameters and 1 were passed", 0, 0 },
        /* an inherited property is not a parameter */
        { M "m(() => d.query('select :toString'), {})", "RangeError: db.query: the SQL has 1 parameter and none were passed", 1, 0 },
        { M "m(() => d.query('select :toString', {}))", "TypeError: db.query: missing parameter 'toString'", 0, 0 },
        { M "[m(() => d.query('select 1; select 2')), d.query('select 1 a; -- c\\n ;; /* x */')[0].a, m(() => d.query('  -- only\\n')),"
            " m(() => d.exec('create table a(x); insert into a values (?); insert into a values (2)', [1]))].join('|')",
          "TypeError: db.query: expected a single statement; use db.exec() for multi-statement SQL|1|"
          "TypeError: db.query: there is no SQL statement in the text|"
          "TypeError: db.exec: with params the SQL is one statement (without them it may be several)", 0, 0 },
        /* a failing statement stops the rest; those before it stay done */
        { M "d.exec('create table a(x)'); var e = m(() => d.exec('insert into a values (1); insert into nope values (2); insert into a values (3)'));"
            "[e, d.query('select count(*) n from a')[0].n].join('|')",
          "Error: db.exec: no such table: nope|1", 0, 0 },
        /* FTS5 works under the authorizer: create, fill, match */
        { M "d.exec(\"create virtual table f using fts5(body); insert into f values ('the quick fox'), ('lazy dog')\");"
            "d.query(\"select body from f where f match 'quick'\")[0].body", "the quick fox", 0, 0 },
        { M "d.exec(\"create virtual table f using fts5(body); create virtual table v using fts5vocab(f, row)\"); d.query('select count(*) n from v')[0].n",
          "0", 0, 0 },
        /* json_each over text, the shape readfile() feeds it */
        { M "d.query(\"select count(*) n, sum(value) s from json_each('[1,2,3]')\")[0].s", "6", 0, 0 },
        /* db.transaction: commits, and on a throw rolls back and rethrows */
        { M "d.exec('create table a(x)'); d.transaction(() => { d.exec('insert into a values (1)'); });"
            "var e = m(() => d.transaction(db => { db.exec('insert into a values (2)'); throw new Error('stop'); }));"
            "[e, d.query('select group_concat(x) g from a')[0].g, d.transaction(() => 7), m(() => d.transaction(5))].join('|')",
          "Error: stop|1|7|TypeError: db.transaction(fn): fn is a function that does the work", 1, 0 },
        { M "d.close(); d.close(); [m(() => d.query('select 1')), m(() => d.exec('select 1'))].join('|')",
          "TypeError: sqlite: database is closed|TypeError: sqlite: database is closed", 0, 0 },
    };
    rows(t, sizeof(t) / sizeof(t[0]), "statements");
}

/* Script code that runs inside a call — a getter or Proxy in params or
 * options — may not close the handle or run a statement on it, and its own
 * error is the one thrown. On 55c927d the exec row crashed the process
 * (a NULL handle), the query row returned rows from the closed handle, and
 * the Proxy's error was left pending under a successful result (F1, V2,
 * V9). */
static void test_reentry(void) {
    static const Row t[] = {
        { M "d.exec('create table t(a)'); var p = []; Object.defineProperty(p, 0, {get() { d.close(); return 1; }});"
            "[m(() => d.exec('insert into t values (?)', p)), m(() => d.query('select a from t', [], {get limit() { d.close(); return 5; }})),"
            " m(() => d.query('select ? a', p)), d.query('select count(*) n from t')[0].n].join('|')",
          "TypeError: db.close: called from inside another call on this database (a getter or Proxy in its params or options) — read the values first, then call|"
          "TypeError: db.close: called from inside another call on this database (a getter or Proxy in its params or options) — read the values first, then call|"
          "TypeError: db.close: called from inside another call on this database (a getter or Proxy in its params or options) — read the values first, then call|0", 0, 0 },
        { M "d.exec('create table t(a)'); var q = {get a() { d.exec('insert into t values (9)'); return 1; }};"
            "[m(() => d.query('select :a v', q)), d.query('select count(*) n from t')[0].n].join('|')",
          "TypeError: db.exec: called from inside another call on this database", 1, 0 },
        { M "var p = new Proxy([], {get(t, k) { if (k === 'length') throw new Error('boom'); return t[k]; }});"
            "[m(() => d.query('select 1 a', p)), m(() => d.query('select 1 a', [], {get limit() { throw new Error('lim'); }})),"
            " m(() => sqlite(':memory:', {get readonly() { throw new Error('ro'); }})), d.query('select 2 b')[0].b].join('|')",
          "Error: boom|Error: lim|Error: ro|2", 0, 0 },
    };
    rows(t, sizeof(t) / sizeof(t[0]), "reentry");
}

/* The caps: rows, bytes, open handles, statement length. Each names what
 * to do instead. */
static void test_caps(void) {
    static const Row t[] = {
        { M "var q = 'with recursive c(n) as (select 1 union all select n+1 from c limit 1001) select n from c';"
            "[m(() => d.query(q)), d.query(q, [], {limit: 2000}).length, m(() => d.query(q, [], {limit: 6000})),"
            " d.query('select 1 a', null, {limit: 1}).length].join('|')",
          "RangeError: db.query: more than 1000 rows — add a LIMIT (or aggregate in SQL: count, sum, GROUP BY), or pass {limit: N} (at most 5000)|"
          "1001|RangeError: db.query: limit is a whole number of rows from 1 to 5000|1", 0, 0 },
        { M "m(() => d.query('with recursive c(n) as (select 1 union all select n+1 from c limit 3) select zeroblob(1000000) z from c'))",
          "RangeError: db.query: the rows come to more than 2 MiB", 1, 0 },
        { M "m(() => d.query('select zeroblob(3000000)'))", "string or blob too big (one value holds at most 2 MiB here)", 1, 0 },
        { M "var a = [1,2,3].map(() => sqlite(':memory:')); var e = m(() => sqlite(':memory:')); a[0].close();"
            "[e, typeof sqlite(':memory:').query].join('|')",
          "RangeError: sqlite: at most 4 databases open at once in one call — db.close() one you are done with|function", 0, 0 },
        { M "m(() => d.query('select ' + '1+'.repeat(140000) + '1'))", "RangeError: db.query(sql, params?, {limit}?): the SQL is longer than 256 KiB", 1, 0 },
        /* the 2 MiB is counted column by column, before a value is built:
         * on 421b415 a wide row filled the js heap first (out of memory) */
        { M "m(() => d.query('select ' + Array(20).fill(0).map((z, i) => 'zeroblob(2000000) c' + i).join()))",
          "RangeError: db.query: the rows come to more than 2 MiB", 1, 0 },
        /* the statement limits, each one past its value (T3). ATTACHED = 0
         * sits behind the authorizer, which refuses ATTACH first */
        { M "[['select ' + Array(257).fill(1).join(), 'too many columns'],"
            " ['select ' + '1+('.repeat(100) + '1' + ')'.repeat(100), 'Expression tree is too large'],"
            " [Array(66).fill('select 1').join(' union all '), 'too many terms in compound SELECT'],"
            " ['select max(' + Array(33).fill(1).join() + ')', 'too many arguments on function max'],"
            " [\"select 'a' like '\" + 'a'.repeat(1025) + \"'\", 'LIKE or GLOB pattern too complex'],"
            " ['select ?1000', 'variable number must be between ?1 and ?999']"
            "].map(r => { var e = m(() => d.query(r[0])); return e.indexOf(r[1]) >= 0 ? 'ok' : e; }).join()",
          "ok,ok,ok,ok,ok,ok", 0, 0 },
        /* the page caps, main and temp, in 4 KiB pages: 64 MiB. The VFS's
         * byte cap gives the same FULL, so only their value shows them */
        { M "var f = sqlite('caps.db'); [f.query('pragma max_page_count')[0].max_page_count,"
            " f.query('pragma temp.max_page_count')[0].max_page_count].join()", "16384,16384", 0, 0 },
    };
    rows(t, sizeof(t) / sizeof(t[0]), "caps");
}

/* What SQL may not do, refused by the authorizer with its reason; and the
 * PRAGMAs and virtual tables it lets through. With the authorizer removed
 * these come back as SQLite's own error or succeed, and the rows fail. */
static void test_authorizer(void) {
    static const Row t[] = {
        { M "['attach \\'x.db\\' as x', 'detach main', 'vacuum', 'vacuum into \\'copy.db\\''].map(s => m(() => d.exec(s))).join('|')",
          "Error: db.exec: not allowed in the sandbox: ATTACH, DETACH and VACUUM (one file per handle: open another with sqlite(path))|"
          "Error: db.exec: not allowed in the sandbox: ATTACH, DETACH and VACUUM (one file per handle: open another with sqlite(path))|"
          "Error: db.exec: not allowed in the sandbox: ATTACH, DETACH and VACUUM (one file per handle: open another with sqlite(path))|"
          "Error: db.exec: not allowed in the sandbox: ATTACH, DETACH and VACUUM (one file per handle: open another with sqlite(path))", 0, 0 },
        { M "['journal_mode = wal', 'temp_store = memory', 'temp_store_directory = \\'/tmp\\'', 'writable_schema = 1',"
            " 'trusted_schema = 1', 'mmap_size = 1000000', 'max_page_count = 99999999', 'cache_size = 100000',"
            " 'page_size = 65536', 'locking_mode = exclusive', 'cell_size_check = 0', 'hard_heap_limit = 0', 'data_store_directory = \\'/\\''"
            "].map(s => m(() => d.exec('pragma ' + s)).slice(0, 55)).join('|')",
          "Error: db.exec: not allowed in the sandbox: PRAGMA jour|Error: db.exec: not allowed in the sandbox: PRAGMA temp|"
          "Error: db.exec: not allowed in the sandbox: PRAGMA temp|Error: db.exec: not allowed in the sandbox: PRAGMA writ|"
          "Error: db.exec: not allowed in the sandbox: PRAGMA trus|Error: db.exec: not allowed in the sandbox: PRAGMA mmap|"
          "Error: db.exec: not allowed in the sandbox: PRAGMA max_|Error: db.exec: not allowed in the sandbox: PRAGMA cach|"
          "Error: db.exec: not allowed in the sandbox: PRAGMA page|Error: db.exec: not allowed in the sandbox: PRAGMA lock|"
          "Error: db.exec: not allowed in the sandbox: PRAGMA cell|Error: db.exec: not allowed in the sandbox: PRAGMA hard|"
          "Error: db.exec: not allowed in the sandbox: PRAGMA data", 0, 0 },
        /* the table-valued form goes through the same allowlist (a
         * pragma_journal_mode('wal') row passed for another reason: its
         * argument is a schema name, so SQLite refused 'wal' itself) */
        { M "[m(() => d.query('select * from pragma_compile_options')), m(() => d.query('select * from pragma_function_list')),"
            " d.query('select * from pragma_journal_mode')[0].journal_mode].map(s => String(s).split(' (allowed')[0]).join('|')",
          "Error: db.query: not allowed in the sandbox: PRAGMA compile_options|"
          "Error: db.query: not allowed in the sandbox: PRAGMA function_list|memory", 0, 0 },
        /* the write form of a read-only PRAGMA, and settings of the temp
         * schema, are refused as the main ones are */
        { M "[\"encoding = 'UTF-16'\", 'temp.max_page_count = 99999999', 'temp.journal_mode = memory', 'temp.cache_size = 100000']"
            ".map(s => m(() => d.exec('pragma ' + s)).indexOf('not allowed in the sandbox: PRAGMA') > 0).join()",
          "true,true,true,true", 0, 0 },
        /* defensive: FTS5's shadow tables are written by FTS5 alone */
        { M "d.exec(\"create virtual table f using fts5(b); insert into f values ('x')\");"
            "[m(() => d.exec(\"insert into f_data values (99, x'00')\")), m(() => d.exec('delete from f_content'))].join('|')",
          "Error: db.exec: table f_data may not be modified|Error: db.exec: table f_content may not be modified", 0, 0 },
        { M "d.exec('create table t(a, b)'); d.exec('pragma user_version = 7');"
            "[d.query('pragma user_version')[0].user_version, d.query('pragma table_info(t)').length, d.query('select count(*) n from pragma_table_info(\\'t\\')')[0].n,"
            " d.query('pragma page_size')[0].page_size, d.query('pragma integrity_check')[0].integrity_check, d.query('pragma foreign_keys')[0].foreign_keys].join()",
          "7,2,2,4096,ok,1", 0, 0 },
        { M "['create virtual table j using json_each', 'create virtual table r using rtree(id, a, b)'].map(s => m(() => d.exec(s))).join('|')",
          "Error: db.exec: not allowed in the sandbox: a virtual table using 'json_each' (fts5 and fts5vocab are the ones here)|"
          "Error: db.exec: not allowed in the sandbox: a virtual table using 'rtree' (fts5 and fts5vocab are the ones here)", 0, 0 },
        /* the build has no extension loading (D10) */
        { M "m(() => d.query(\"select load_extension('/lib/x.so')\"))", "Error: db.query: no such function: load_extension", 0, 0 },
        /* defensive: the schema is not writable */
        { M "d.exec('create table t(a)'); m(() => d.exec(\"update sqlite_schema set sql = 'x'\"))", "Error: db.exec: table sqlite_master may not be modified", 0, 0 },
    };
    rows(t, sizeof(t) / sizeof(t[0]), "authorizer");
}

/* A statement that runs past the call's deadline is stopped by the
 * progress handler and reported as the call's timeout, well before the
 * broker would kill the child. Without the handler QuickJS cannot see the
 * time pass inside sqlite3_step and this runs until the test's alarm. */
static void test_deadline(void) {
    int is_error = 0;
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    char *r = run("var d = sqlite(':memory:');"
                  "d.query('with recursive c(n) as (select 1 union all select n+1 from c) select max(n) from c')",
                  2, &is_error);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    double took = (double)(t1.tv_sec - t0.tv_sec) + (double)(t1.tv_nsec - t0.tv_nsec) / 1e9;
    int ok = r && is_error && strstr(r, "timed out") && took < 2.5;
    if (!ok) printf("    deadline: %.2fs err=%d %s\n", took, is_error, r ? r : "(null)");
    assert(ok);
    free(r);
}

static double since(const struct timespec *t0) {
    struct timespec t1;
    clock_gettime(CLOCK_MONOTONIC, &t1);
    return (double)(t1.tv_sec - t0->tv_sec) + (double)(t1.tv_nsec - t0->tv_nsec) / 1e9;
}

/* The deadline inside an open: a schema of 10000 views takes SQLite ~0.1 s
 * to read, and the script opens it until the deadline lands in one of
 * those reads. It is the call's timeout; on 421b415 it was "sqlite(...):
 * interrupted", an ordinary error (V11). (Landing between two opens, in
 * the script, is the timeout too: then the row cannot fail on the old
 * code, which is rare.) */
static void test_open_deadline(void) {
    sqlite3 *db;
    unlink("views.db");
    assert(sqlite3_open("views.db", &db) == SQLITE_OK);
    assert(sqlite3_exec(db, "create table t(a, b, c); pragma writable_schema = on;"
        " insert into sqlite_schema(type, name, tbl_name, rootpage, sql) select 'view', 'v' || n,"
        " 'v' || n, 0, 'CREATE VIEW v' || n || ' AS SELECT a, b, c, a + b + c s FROM t WHERE a > ' || n"
        " || ' AND b LIKE ''x%'' ORDER BY c' from (with recursive c(n) as (select 1 union all"
        " select n + 1 from c limit 10000) select n from c); pragma writable_schema = off",
        NULL, NULL, NULL) == SQLITE_OK);
    sqlite3_close(db);
    int is_error = 0;
    char *r = run("for (;;) sqlite('views.db', {readonly: true}).close()", 1, &is_error);
    int ok = r && is_error && strstr(r, "timed out") && !strstr(r, "interrupted");
    if (!ok) printf("    open deadline: err=%d %s\n", is_error, r ? r : "(null)");
    assert(ok);
    free(r);
}

/* The deadline inside a WAL conversion: SQLite reads the -wal (recovery,
 * then the checkpoint) inside one VM step, where the progress handler never
 * runs; the VFS's reads check the time instead. The unix VFS under the
 * sandbox VFS is wrapped here so a -wal read takes 5 ms: the -wal's ~400
 * frames take seconds, and the 1 s deadline lands inside the conversion
 * (test_busy's held lock uses up the call's time first).
 * It stops there, as the call's timeout, leaving the -wal and the WAL
 * header (NO_CKPT_ON_CLOSE: the close does not checkpoint either). Without
 * the check in sb_read the conversion runs to its end, seconds late, and
 * deletes the -wal; with the check but without NO_CKPT_ON_CLOSE the close
 * checkpoints at full length, also late. */
static sqlite3_vfs g_slow, *g_real;
static sqlite3_io_methods g_slow_io;
static const sqlite3_io_methods *g_real_io;
static int g_slow_on;

static int slow_read(sqlite3_file *f, void *b, int n, sqlite3_int64 off) {
    struct timespec ts = { 0, 5 * 1000000L };
    nanosleep(&ts, NULL);
    return g_real_io->xRead(f, b, n, off);
}

static int slow_open(sqlite3_vfs *v, sqlite3_filename name, sqlite3_file *f, int flags, int *out) {
    (void)v;
    int rc = g_real->xOpen(g_real, name, f, flags, out);
    if (rc == SQLITE_OK && g_slow_on && (flags & SQLITE_OPEN_WAL) && f->pMethods) {
        g_real_io = f->pMethods;
        g_slow_io = *f->pMethods;
        g_slow_io.xRead = slow_read;
        f->pMethods = &g_slow_io;
    }
    return rc;
}

/* A database in WAL mode with the rows of `in_wal` only in its -wal: the
 * writer closes without checkpointing, and its -shm is removed. */
static void make_wal_db(const char *path, const char *before, const char *in_wal) {
    char p[300];
    sqlite3 *db;
    assert(sqlite3_open(path, &db) == SQLITE_OK);
    assert(sqlite3_exec(db, "pragma synchronous = off", NULL, NULL, NULL) == SQLITE_OK);   /* fast fixtures */
    assert(sqlite3_exec(db, before, NULL, NULL, NULL) == SQLITE_OK);
    assert(sqlite3_exec(db, "pragma journal_mode = wal; pragma wal_autocheckpoint = 0", NULL, NULL, NULL) == SQLITE_OK);
    assert(sqlite3_exec(db, in_wal, NULL, NULL, NULL) == SQLITE_OK);
    assert(sqlite3_db_config(db, SQLITE_DBCONFIG_NO_CKPT_ON_CLOSE, 1, NULL) == SQLITE_OK);
    sqlite3_close(db);
    snprintf(p, sizeof p, "%s-shm", path);
    unlink(p);
}

/* The busy handler: a write waits, backing off, while another connection
 * holds the lock, and goes ahead when it lets go; it gives up with the
 * locked message, before the deadline, when the lock stays. Without the
 * handler the first row fails at once; without its check of the time left
 * the second waits the whole 5 s (T5). */
static sqlite3 *g_holder;

static void *let_go(void *arg) {
    (void)arg;
    struct timespec ts = { 0, 150 * 1000000L };
    nanosleep(&ts, NULL);
    sqlite3_exec(g_holder, "commit", NULL, NULL, NULL);
    return NULL;
}

static void test_busy(void) {
    unlink("busy.db");
    assert(sqlite3_open("busy.db", &g_holder) == SQLITE_OK);
    assert(sqlite3_exec(g_holder, "create table k(v); begin immediate", NULL, NULL, NULL) == SQLITE_OK);
    pthread_t th;
    assert(pthread_create(&th, NULL, let_go, NULL) == 0);
    struct timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    int is_error = 0;
    char *r = run("var d = sqlite('busy.db'); d.exec('insert into k values (1)').changes", 5, &is_error);
    double took = since(&t0);
    pthread_join(th, NULL);
    int ok = r && !is_error && !strcmp(r, "1") && took >= 0.1;
    if (!ok) printf("    busy, let go: %.2fs err=%d %s\n", took, is_error, r ? r : "(null)");
    assert(ok);
    free(r);

    /* the held lock gives up near the deadline; a conversion then starts */
    make_wal_db("slow.db", "pragma page_size = 4096; create table t(b)",
                "insert into t select randomblob(3000) from (with recursive c(n) as (select 1"
                " union all select n+1 from c limit 400) select n from c)");
    struct stat w0, w1;
    assert(stat("slow.db-wal", &w0) == 0 && w0.st_size > 400 * 4096);
    assert(sqlite3_exec(g_holder, "begin immediate", NULL, NULL, NULL) == SQLITE_OK);
    g_slow_on = 1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    r = run("try { var d = sqlite('busy.db'); d.exec('insert into k values (2)') }"
            " catch (e) { fs.writeFileSync('busy.txt', e.message) } sqlite('slow.db')", 1, &is_error);
    took = since(&t0);
    g_slow_on = 0;
    char busy[200] = "";
    unsigned char h[20] = { 0 };
    FILE *f = fopen("busy.txt", "r");
    if (f) { if (!fgets(busy, sizeof busy, f)) busy[0] = '\0'; fclose(f); }
    f = fopen("slow.db", "rb");
    assert(f && fread(h, 1, 20, f) == 20);
    fclose(f);
    ok = r && is_error && strstr(busy, "database is locked by another call") && strstr(r, "timed out") &&
         took < 1.5 && h[19] == 2 && stat("slow.db-wal", &w1) == 0 && w1.st_size == w0.st_size &&
         stat("slow.db-shm", &w1) != 0;
    if (!ok) printf("    busy, held, then a conversion: %.2fs err=%d hdr=%d busy=%s %s\n", took, is_error,
                    h[19], busy, r ? r : "(null)");
    assert(ok);
    free(r);
    sqlite3_close(g_holder);   /* rolls the held transaction back */
}

static void put_bytes(const char *path, const void *p, size_t n) {
    FILE *f = fopen(path, "wb");
    assert(f);
    assert(fwrite(p, 1, n, f) == n);
    fclose(f);
}

/* A database file made outside, as an agent might download one. */
static void make_db(const char *path, const char *sql) {
    sqlite3 *db;
    unlink(path);
    assert(sqlite3_open(path, &db) == SQLITE_OK);
    char *err = NULL;
    int rc = sqlite3_exec(db, sql, NULL, NULL, &err);
    if (rc) printf("    make_db %s: %s\n", path, err ? err : "?");
    assert(rc == SQLITE_OK);
    sqlite3_close(db);
}

/* A file whose schema calls readfile(): made with a stand-in, marked
 * deterministic, as a CHECK, a generated column or an index requires. */
static void stand_in(sqlite3_context *c, int argc, sqlite3_value **argv) {
    (void)argc; (void)argv;
    sqlite3_result_blob(c, "x", 1, SQLITE_STATIC);
}

static void make_db_rf(const char *path, const char *sql) {
    sqlite3 *db;
    unlink(path);
    assert(sqlite3_open(path, &db) == SQLITE_OK);
    assert(sqlite3_create_function(db, "readfile", 1, SQLITE_UTF8 | SQLITE_DETERMINISTIC, NULL,
                                   stand_in, NULL, NULL) == SQLITE_OK);
    char *err = NULL;
    int rc = sqlite3_exec(db, sql, NULL, NULL, &err);
    if (rc) printf("    make_db_rf %s: %s\n", path, err ? err : "?");
    assert(rc == SQLITE_OK);
    sqlite3_close(db);
}

/* Hostile files: the header check reads untrusted bytes, and SQLite reads
 * the rest. Each must open cleanly or be refused with a JS error — never
 * crash, never hang. A schema whose trigger or view reaches for something
 * refused stays refused when it fires. */
static void test_hostile(void) {
    unsigned char h[4096];
    memset(h, 0, sizeof h);
    put_bytes("empty.db", h, 0);
    put_bytes("short.db", "garbage", 7);
    memcpy(h, "SQLite format 3", 16);
    put_bytes("magic_only.db", h, 16);
    h[16] = 0x10; h[17] = 0x00; h[18] = 1; h[19] = 1;   /* 4096-byte pages, rollback */
    put_bytes("header_only.db", h, 100);
    h[18] = 2; h[19] = 2;
    put_bytes("wal.db", h, 100);
    put_bytes("wal20.db", h, 20);    /* the shortest header that names WAL */
    put_bytes("wal19.db", h, 19);    /* one byte short: SQLite's to judge */
    h[18] = 1; h[19] = 2;
    put_bytes("wal_w.db", h, 100);
    h[18] = 2; h[19] = 1;
    put_bytes("wal_r.db", h, 100);
    h[18] = 3; h[19] = 3;
    put_bytes("future.db", h, 4096);
    h[18] = 1; h[19] = 1; h[16] = 0x03; h[17] = 0x00;    /* 768: not a power of two */
    put_bytes("badpage.db", h, 4096);
    for (size_t i = 0; i < sizeof h; i++) h[i] = (unsigned char)(i * 131 + 7);
    put_bytes("noise.db", h, sizeof h);
    make_db("trig.db", "create table t(x); create trigger tr after insert on t begin"
                       " select load_extension('/lib/x.so'); end;"
                       "create view v as select * from pragma_journal_mode('wal');"
                       "create table u(x); create trigger tu after insert on u begin"
                       " insert into u2 select 1; end; create table u2(y);");
    /* a view deeper than the expression limit (100): parsed when the
     * schema is read, which on 421b415 ran before the limits were set, so
     * the open succeeded (V6). A query of the view is refused either way */
    char deep[2048] = "create view v as select ";
    for (int i = 0; i < 150; i++) strcat(deep, "1+(");
    strcat(deep, "1");
    for (int i = 0; i < 150; i++) strcat(deep, ")");
    strcat(deep, " x");
    make_db("deep.db", deep);
    /* an empty file with a -wal beside it: SQLite deletes such a -wal, even
     * on a read-only open (421b415 let it) */
    put_bytes("empty0.db", h, 0);
    put_bytes("empty0.db-wal", "not this handle's", 17);
    /* a leaf page overwritten with noise */
    make_db("corrupt.db", "create table t(x); insert into t select zeroblob(100) from"
                          " (with recursive c(n) as (select 1 union all select n+1 from c limit 200) select n from c);");
    FILE *f = fopen("corrupt.db", "r+b");
    assert(f && fseek(f, 4096 + 8, SEEK_SET) == 0);
    for (int i = 0; i < 64; i++) fputc(0xA5, f);
    fclose(f);

    static const Row t[] = {
        { M "var e = sqlite('empty.db'); e.exec('create table t(x)'); e.query('select count(*) n from t')[0].n", "0", 0, 0 },
        { M "m(() => sqlite('short.db'))", "Error: sqlite('short.db'): not a usable SQLite database (file is not a database)", 0, 0 },
        { M "m(() => sqlite('magic_only.db'))", "Error: sqlite('magic_only.db'): not a usable SQLite database", 1, 0 },
        { M "m(() => sqlite('header_only.db').query('select * from sqlite_schema'))", "sqlite('header_only.db')", 1, 0 },
        /* byte 19 is the one SQLite reads as WAL: 18 alone is a rollback file */
        { M "['wal.db', 'wal_w.db', 'wal_r.db'].map(p => m(() => sqlite(p, {readonly: true}))).join('|').replace(/'wal\\w*\\.db'/g, 'X')",
          "TypeError: sqlite(X): the database is in WAL mode, which a read-only open cannot read — open it without {readonly: true} to convert it, or"
          " fs.copyFile it (and its -wal, if any) into the workspace and open the copy|"
          "TypeError: sqlite(X): the database is in WAL mode, which a read-only open cannot read — open it without {readonly: true} to convert it, or"
          " fs.copyFile it (and its -wal, if any) into the workspace and open the copy|"
          "Error: sqlite(X): not a usable SQLite database (file is not a database)", 0, 0 },
        { M "m(() => sqlite('wal20.db', {readonly: true}))", "the database is in WAL mode", 1, 0 },
        { M "m(() => sqlite('wal19.db', {readonly: true}))", "not a usable SQLite database", 1, 0 },
        { M "m(() => sqlite('future.db').query('select 1 from sqlite_schema'))", "Error: ", 1, 0 },
        { M "m(() => sqlite('badpage.db'))", "not a usable SQLite database", 1, 0 },
        { M "m(() => sqlite('noise.db'))", "not a usable SQLite database", 1, 0 },
        { M "var x = sqlite('trig.db'); [m(() => x.exec('insert into t values (1)')), m(() => x.query('select * from v')),"
            " (x.exec('insert into u values (1)'), x.query('select count(*) n from u2')[0].n)].join('|')",
          "Error: db.exec: no such function: load_extension|Error: db.query: unsafe use of virtual table \"pragma_journal_mode\"|1", 0, 0 },
        { M "var x = sqlite('corrupt.db'); m(() => x.query('select count(*) n, sum(length(x)) s from t')[0].s)", "Error: db.query: database disk image is malformed", 1, 0 },
        { M "m(() => (sqlite('deep.db', {readonly: true}), 'opened'))", "Expression tree is too large (maximum depth 100)", 1, 0 },
        { M "[m(() => sqlite('empty0.db', {readonly: true})), m(() => sqlite('empty0.db')), fs.existsSync('empty0.db-wal')].join('|')",
          "TypeError: sqlite('empty0.db'): a -wal file is beside it, and the database's header is not in WAL mode: the sandbox does not open that pair|"
          "TypeError: sqlite('empty0.db'): a -wal file is beside it, and the database's header is not in WAL mode: the sandbox does not open that pair|true", 0, 0 },
    };
    rows(t, sizeof(t) / sizeof(t[0]), "hostile");
}

/* readfile(path) in SQL: the shell's semantics (a BLOB, NULL for a
 * missing file, TOOBIG past the length limit), an error for what the read
 * refuses (a directory, a FIFO — without blocking), and json_each over a
 * file of more than a MiB, which is what it is for. A view in a file
 * cannot call it. readfile() did not exist on 23a9fb1. */
static void test_readfile(void) {
    FILE *f = fopen("big.json", "w");
    assert(f);
    fputs("[", f);
    for (int i = 0; i < 150000; i++) fprintf(f, "%s{\"n\":%d}", i ? "," : "", i);
    fputs("]", f);
    fclose(f);
    put_bytes("empty.txt", "", 0);
    f = fopen("huge.bin", "w");
    assert(f && ftruncate(fileno(f), 3 << 20) == 0);
    fclose(f);
    assert(mkdir("adir", 0755) == 0 || errno == EEXIST);
    unlink("rf.fifo");
    assert(mkfifo("rf.fifo", 0600) == 0);
    static const char *const ddl[][2] = {
        { "rf_check.db", "create table t(x check (readfile('big.json') is not null))" },
        { "rf_gen.db", "create table t(x, y as (readfile('big.json')) stored)" },
        { "rf_default.db", "create table t(x, y default (readfile('big.json')))" },
        { "rf_index.db", "create table t(x); create index i on t(readfile(x))" },
        { "rf_partial.db", "create table t(x); create index i on t(x) where readfile('big.json') is not null" },
    };
    for (size_t i = 0; i < sizeof ddl / sizeof ddl[0]; i++) make_db_rf(ddl[i][0], ddl[i][1]);
    make_db("rfview.db", "create view v as select readfile('big.json') b;"
                         " create table t(x); create table log(b); create trigger tr after insert on t"
                         " begin insert into log values (readfile('big.json')); end;");
    static const Row t[] = {
        { M "JSON.stringify(d.query(\"select count(*) n, sum(value ->> '$.n') s, typeof(readfile('big.json')) t from json_each(readfile('big.json'))\"))",
          "[{\"n\":150000,\"s\":11249925000,\"t\":\"blob\"}]", 0, 0 },
        { M "var r = d.query(\"select readfile('nope.txt') a, readfile(null) b, readfile('empty.txt') c, typeof(readfile('empty.txt')) t\")[0];"
            "[r.a, r.b, r.c instanceof Uint8Array, r.c.length, r.t].join()", ",,true,0,blob", 0, 0 },
        { M "[\"adir\", \"rf.fifo\", \"huge.bin\"].map(p => m(() => d.query('select readfile(?) x', [p]))).join('|')",
          "Error: db.query: readfile('adir'): Is a directory|"
          "Error: db.query: readfile('rf.fifo'): not a regular file (a FIFO, socket or device)|"
          "Error: db.query: string or blob too big (one value holds at most 2 MiB here)", 0, 0 },
        { M "var x = sqlite('rfview.db'); [m(() => x.query('select length(b) n from v')), m(() => x.exec('insert into t values (1)'))].join('|')",
          "Error: db.query: unsafe use of readfile()|Error: db.exec: unsafe use of readfile()", 0, 0 },
        /* nor a CHECK, a generated column, a DEFAULT or an index in it: most
         * refuse the file at the open, when the schema is resolved */
        { M "['check', 'gen', 'default', 'index', 'partial'].map(n => m(() => { var x = sqlite('rf_' + n + '.db');"
            " try { return x.exec('insert into t(x) values (1)').changes } finally { x.close() } })"
            ".indexOf('unsafe use of readfile()') > 0).join()", "true,true,true,true,true", 0, 0 },
        /* a file that says it is empty and is not: read to its end. On
         * 421b415 a /proc file came back as 0 bytes (V8) */
        { M "d.query(\"select length(readfile('/proc/version')) > 0 n\")[0].n", "1", 0, 0 },
    };
    rows(t, sizeof(t) / sizeof(t[0]), "readfile");
}

/* The names other libraries use point at the ones here, and options are
 * checked against the API table. */
static void test_teaching(void) {
    static const Row t[] = {
        { M "['prepare', 'all', 'get', 'run', 'execute'].map(k => m(() => d[k]('select 1'))).join('|')",
          "TypeError: db.prepare is not available — there are no statement objects: db.query(sql, params) returns the rows, db.exec(sql, params) runs a write; db has query, exec, transaction, close (help('db'))|"
          "TypeError: db.all is not available — use db.query(sql, params), which returns all the rows as an array; db has query, exec, transaction, close (help('db'))|"
          "TypeError: db.get is not available — use db.query(sql, params) and take [0] (add LIMIT 1 to the SQL); db has query, exec, transaction, close (help('db'))|"
          "TypeError: db.run is not available — use db.exec(sql, params), which returns {changes, lastInsertRowid}; db has query, exec, transaction, close (help('db'))|"
          "TypeError: db.execute is not available — use db.exec(sql, params) for a write, db.query(sql, params) for rows; db has query, exec, transaction, close (help('db'))", 0, 0 },
        { M "[m(() => require('sqlite3')), m(() => require('better-sqlite3')), m(() => new Database('x.db')), m(() => require('fs'))].join('|')",
          "TypeError: require('sqlite3') is not available — sqlite is built in: var db = sqlite('work.db'); db.query(sql, params) returns rows, db.exec(sql, params) writes|"
          "TypeError: require('better-sqlite3') is not available — sqlite is built in: var db = sqlite('work.db'); db.query(sql, params) returns rows, db.exec(sql, params) writes|"
          "TypeError: Database is not available — use sqlite(path), without new: var db = sqlite('work.db')|"
          "TypeError: require is not available — load('file.qjs', args) runs a .qjs file and returns what it returns (there are no modules); fs, http_request, sqlite, LLM, XML and HTML are already globals", 0, 0 },
        { M "[m(() => sqlite(':memory:', {readOnly: true})), m(() => d.query('select 1', [], {maxRows: 5})), m(() => sqlite(':memory:', {readonly: 'yes'}))].join('|')",
          "TypeError: sqlite: unknown option 'readOnly' — use readonly; options are readonly|"
          "TypeError: db.query: unknown option 'maxRows' — use limit; options are limit|"
          "TypeError: sqlite(path, {readonly}?): the options are {readonly: true | false}", 0, 0 },
        { M "[m(() => sqlite('')), m(() => sqlite('file:x.db?vfs=unix')), m(() => sqlite(5))].join('|')",
          "TypeError: sqlite(path): the path is empty — name a file, or ':memory:' for a database that lasts this call|"
          "TypeError: sqlite('file:x.db?vfs=unix'): URI file names are not supported — pass a plain path (and {readonly: true} for mode=ro)|"
          "TypeError: sqlite(path, {readonly}?): path is a database file in the workspace, or ':memory:'", 0, 0 },
        { M "[m(() => sqlite('nope.db', {readonly: true})), typeof d.toJSON, 'query' in d, 'prepare' in d].join('|')",
          "TypeError: sqlite('nope.db'): No such file or directory ({readonly: true} opens only a database that exists)|undefined|true|false", 0, 0 },
        { "help('db')", "db: query, exec, transaction, close", 1, 0 },
        { "help('sqlite')", "sqlite(path, {readonly}?) -> db", 1, 0 },
    };
    rows(t, sizeof(t) / sizeof(t[0]), "teaching");
}

/* A file database persists between calls (a new eval each), and a handle
 * left open is closed when the call ends, so the next call can write. */
static void test_persistence(void) {
    static const Row t[] = {
        { "var d = sqlite('keep.db'); d.exec('create table if not exists k(v)'); d.exec('insert into k values (?)', ['one']); 'ok'", "ok", 0, 0 },
        { "var d = sqlite('keep.db'); d.exec('begin immediate'); d.exec('insert into k values (?)', ['two']); 'left open'", "left open", 0, 0 },
        { "var d = sqlite('keep.db'); d.exec('insert into k values (?)', ['three']); d.query('select group_concat(v) g from k')[0].g", "one,three", 0, 0 },
    };
    rows(t, sizeof(t) / sizeof(t[0]), "persistence");
    struct stat st;
    assert(stat("keep.db-journal", &st) != 0);   /* rollback journal, deleted at commit */
}

int main(void) {
    TEST_INIT();
    alarm(18);
    snprintf(work, sizeof(work), "/tmp/test_qjs_sqlite_%d", (int)getpid());
    char cmd[160];
    snprintf(cmd, sizeof(cmd), "rm -rf %s && mkdir -p %s/tmp", work, work);
    assert(system(cmd) == 0);
    assert(chdir(work) == 0);
    setenv("TMPDIR", "/dev/null/no", 1);   /* a temp file here must not be needed */
    /* before the first sqlite(): the sandbox VFS wraps whatever "unix" is then */
    g_real = sqlite3_vfs_find("unix");
    assert(g_real);
    g_slow = *g_real;
    g_slow.xOpen = slow_open;
    assert(sqlite3_vfs_register(&g_slow, 1) == SQLITE_OK);
    RUN(test_values);
    RUN(test_statements);
    RUN(test_reentry);
    RUN(test_caps);
    RUN(test_authorizer);
    RUN(test_deadline);
    RUN(test_open_deadline);
    RUN(test_busy);
    RUN(test_hostile);
    RUN(test_readfile);
    RUN(test_teaching);
    RUN(test_persistence);
    assert(chdir("/") == 0);
    snprintf(cmd, sizeof(cmd), "rm -rf %s", work);
    assert(system(cmd) == 0);
    return 0;
}
