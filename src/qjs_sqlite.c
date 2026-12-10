#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "qjs_sqlite.h"
#include "qjs_bytes.h"
#include "fs_ops.h"
#include "sandbox.h"
#include <sqlite3.h>
#include <errno.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* Under the code-only path check (FE_CODE) nothing below the process
 * stops SQLite opening a file: this file is the wall. The rules it keeps:
 *  - every file SQLite opens, deletes, probes or names passes
 *    sandbox_path_check, and is a regular file or missing (no symlink, no
 *    FIFO): the VFS below, the only VFS a handle here can use;
 *  - a temporary file is named here, inside the scratch directory (TMPDIR),
 *    never by SQLite's own search, which falls back to /var/tmp, /tmp and .;
 *  - no -shm, ever: SQLite opens it with open(2), behind the VFS, and the
 *    io methods below (version 1, no xShm*) make SQLite treat WAL as
 *    unsupported except in exclusive locking mode, where its wal-index is
 *    heap memory. A WAL database is converted to rollback mode at the open
 *    (wal_convert), the one time a -wal is opened, read or removed;
 *  - no super-journal, no URI file names, no extension loading (the build
 *    has none, D10);
 *  - SQL cannot reach a second file (ATTACH, VACUUM), a PRAGMA that moves
 *    files or weakens checks, or a virtual table other than FTS5;
 *  - memory, file size, statement size and time are bounded.
 * specs/js-sqlite.md has the threat matrix and what is left. */

#define SQL_MAX_OPEN     4                 /* live handles per eval */
#define SQL_ROWS_DEFAULT 1000
#define SQL_ROWS_MAX     5000
#define SQL_RESULT_BYTES (2u << 20)        /* what one query may hand the heap */
#define SQL_TEXT_MAX     (256 * 1024)      /* statement text */
#define SQL_VALUE_MAX    (2 * 1024 * 1024) /* one string or blob */
#define SQL_DB_BYTES     (64LL << 20)      /* the most a database grows to */
/* A rollback journal holds each page it saves plus 8 bytes (1/64 of the
 * smallest page) and a header per sector: a whole capped database fits. */
#define SQL_JOURNAL_BYTES (SQL_DB_BYTES + SQL_DB_BYTES / 32)
#define SQL_TEMP_BYTES   (4 * SQL_DB_BYTES) /* all temporary files of the process, live */
#define SQL_BUSY_MS      5000
#define SQL_PROGRESS_OPS 10000             /* VM steps between deadline checks */
#define SQL_TEMP_PREFIX  "cclaw-sql-"

/* ── The sandbox VFS ("cclaw_sandbox") ─────────────────────────────────── */

static sqlite3_vfs *g_unix;   /* the real one, which does the I/O */
static sqlite3_vfs g_vfs;
static int g_child;           /* the --run-tool child: process-wide settings are ours */
static int g_ready;           /* 1 set up, -1 failed */
static sqlite3_int64 g_temp_bytes;   /* what the live temporary files hold */
/* While wal_convert runs: the one -wal the VFS deletes, and the
 * deadline its reads check (SQLite's WAL recovery and checkpoint run inside
 * one VM step, out of the progress handler's reach). Empty otherwise. */
static struct { const char *wal; JSContext *ctx; int *timed_out; } g_conv;

/* Every file the VFS opens is this header with the unix VFS's file object
 * after it (and, for a temporary file, its name after that). The header's
 * methods pass each call through, except that a write or truncate past the
 * file's cap is SQLITE_FULL: the byte cap holds whatever SQLite's own page
 * count says, which a page size changed under the handle or a hot journal's
 * page count can lift. A file already past its cap opens and reads; it
 * cannot grow. Temporary files share one cap for the process. */
typedef struct {
    sqlite3_file base;
    sqlite3_int64 cap;     /* a named file: the most it grows to */
    sqlite3_int64 size;    /* a temporary file: its extent, in g_temp_bytes */
    int temp;
} SbFile;

#define SB_HDR (((sizeof(SbFile) + 7) / 8) * 8)
#define REAL(f) ((sqlite3_file *)((char *)(f) + SB_HDR))

static int sb_grow(sqlite3_file *f, sqlite3_int64 end) {
    SbFile *s = (SbFile *)f;
    if (s->temp) {
        if (end <= s->size) return SQLITE_OK;
        if (g_temp_bytes + (end - s->size) > SQL_TEMP_BYTES) return SQLITE_FULL;
        g_temp_bytes += end - s->size;
        s->size = end;
        return SQLITE_OK;
    }
    if (end <= s->cap) return SQLITE_OK;
    sqlite3_int64 now = 0;
    int rc = REAL(f)->pMethods->xFileSize(REAL(f), &now);
    if (rc != SQLITE_OK) return rc;
    return end <= now ? SQLITE_OK : SQLITE_FULL;
}

static int sb_close(sqlite3_file *f) {
    SbFile *s = (SbFile *)f;
    if (s->temp) g_temp_bytes -= s->size;
    s->size = 0;
    return REAL(f)->pMethods->xClose(REAL(f));
}
static int sb_read(sqlite3_file *f, void *b, int n, sqlite3_int64 off) {
    if (g_conv.ctx && qjs_past_deadline(g_conv.ctx)) {
        *g_conv.timed_out = 1;
        return SQLITE_INTERRUPT;
    }
    return REAL(f)->pMethods->xRead(REAL(f), b, n, off);
}
static int sb_write(sqlite3_file *f, const void *b, int n, sqlite3_int64 off) {
    int rc = sb_grow(f, off + n);
    return rc != SQLITE_OK ? rc : REAL(f)->pMethods->xWrite(REAL(f), b, n, off);
}
static int sb_truncate(sqlite3_file *f, sqlite3_int64 size) {
    SbFile *s = (SbFile *)f;
    int rc = sb_grow(f, size);
    if (rc == SQLITE_OK) rc = REAL(f)->pMethods->xTruncate(REAL(f), size);
    if (rc == SQLITE_OK && s->temp && size < s->size) {
        g_temp_bytes -= s->size - size;
        s->size = size;
    }
    return rc;
}
static int sb_sync(sqlite3_file *f, int flags) { return REAL(f)->pMethods->xSync(REAL(f), flags); }
static int sb_file_size(sqlite3_file *f, sqlite3_int64 *n) {
    return REAL(f)->pMethods->xFileSize(REAL(f), n);
}
static int sb_lock(sqlite3_file *f, int l) { return REAL(f)->pMethods->xLock(REAL(f), l); }
static int sb_unlock(sqlite3_file *f, int l) { return REAL(f)->pMethods->xUnlock(REAL(f), l); }
static int sb_reserved(sqlite3_file *f, int *out) {
    return REAL(f)->pMethods->xCheckReservedLock(REAL(f), out);
}
/* A size hint can extend a file (the unix VFS's chunked growth): it is
 * advisory, so it is dropped rather than checked. */
static int sb_file_control(sqlite3_file *f, int op, void *arg) {
    if (op == SQLITE_FCNTL_SIZE_HINT) return SQLITE_OK;
    return REAL(f)->pMethods->xFileControl(REAL(f), op, arg);
}
static int sb_sector_size(sqlite3_file *f) { return REAL(f)->pMethods->xSectorSize(REAL(f)); }
static int sb_device(sqlite3_file *f) { return REAL(f)->pMethods->xDeviceCharacteristics(REAL(f)); }

/* Version 1: no shared memory and no memory-mapped pages. This is the wall
 * that keeps the -shm unopened: sqlite3PagerWalSupported is false for it
 * unless the pager is in exclusive locking mode, which only wal_convert
 * sets, and there the wal-index lives in the heap. */
static const sqlite3_io_methods g_io = {
    .iVersion = 1,
    .xClose = sb_close, .xRead = sb_read, .xWrite = sb_write, .xTruncate = sb_truncate,
    .xSync = sb_sync, .xFileSize = sb_file_size, .xLock = sb_lock, .xUnlock = sb_unlock,
    .xCheckReservedLock = sb_reserved, .xFileControl = sb_file_control,
    .xSectorSize = sb_sector_size, .xDeviceCharacteristics = sb_device,
};

/* The unix VFS's open of REAL(f), wrapped. */
static int sb_open_real(const char *name, sqlite3_file *f, int flags, int *out, int temp,
                        sqlite3_int64 cap) {
    SbFile *s = (SbFile *)f;
    int got = 0;
    int rc = g_unix->xOpen(g_unix, name, REAL(f), flags, &got);
    /* read-only is what unixOpen falls back to for a file that exists */
    if (rc == SQLITE_OK && temp && (got & SQLITE_OPEN_READONLY)) rc = SQLITE_CANTOPEN;
    if (rc != SQLITE_OK) {
        if (REAL(f)->pMethods) REAL(f)->pMethods->xClose(REAL(f));
        return rc;
    }
    s->cap = cap;
    s->size = 0;
    s->temp = temp;
    if (out) *out = got;
    f->pMethods = &g_io;
    return SQLITE_OK;
}

/* A path SQLite may open or delete: a regular file, or nothing yet. */
static int regular_or_missing(const char *p) {
    struct stat st;
    if (lstat(p, &st) != 0) return errno == ENOENT;
    return S_ISREG(st.st_mode);
}

/* A temporary file's name, in the scratch directory and nowhere else: no
 * usable TMPDIR, no file. The unix VFS keeps the pointer for the file's
 * life and reads it as an sqlite3_filename, which has four NULs on each
 * side, so it is written into the tail of the file object (szOsFile below)
 * as 0000name0000; *name is set past the leading four. A name that exists
 * is drawn again: unixOpen, refused by O_EXCL, would open the existing file
 * read-only and unlink it. */
static int temp_name(char *out, size_t cap, char **name) {
    const char *dir = getenv("TMPDIR");
    if (!dir || dir[0] != '/' || cap < 8) return -1;
    memset(out, 0, 4);
    char *p = out + 4;
    for (int tries = 0; tries < 8; tries++) {
        unsigned char r[8];
        struct stat st;
        sqlite3_randomness((int)sizeof r, r);
        int n = snprintf(p, cap - 4, "%s/" SQL_TEMP_PREFIX "%02x%02x%02x%02x%02x%02x%02x%02x", dir,
                         r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7]);
        if (n < 0 || (size_t)n + 8 > cap) return -1;
        memset(p + n, 0, 4);
        if (sandbox_path_check(p, 1) != 0) return -1;
        if (lstat(p, &st) != 0 && errno == ENOENT) { *name = p; return 0; }
    }
    return -1;
}

static int sb_open(sqlite3_vfs *v, sqlite3_filename name, sqlite3_file *f, int flags, int *out) {
    (void)v;
    f->pMethods = NULL;   /* SQLite skips xClose on a failed open only then */
    int type = flags & 0x0FFF00;
    /* A super-journal is named by a hot journal (no ATTACH needed): opening
     * it would read the file and, in the workspace, delete it. (A -wal
     * needs no rule here: SQLite opens one only in exclusive locking mode,
     * which only wal_convert sets.) */
    if (type == SQLITE_OPEN_SUPER_JOURNAL) return SQLITE_CANTOPEN;
    if (!name) {
        if (!(flags & SQLITE_OPEN_DELETEONCLOSE) || !(flags & SQLITE_OPEN_CREATE)) return SQLITE_CANTOPEN;
        char *tmp = NULL;
        if (temp_name((char *)REAL(f) + g_unix->szOsFile, (size_t)g_unix->mxPathname + 12, &tmp) != 0)
            return SQLITE_CANTOPEN;
        /* a name that did not exist; O_EXCL (and O_NOFOLLOW) at the open */
        return sb_open_real(tmp, f, flags | SQLITE_OPEN_EXCLUSIVE, out, 1, 0);
    }
    if (sandbox_path_check(name, (flags & SQLITE_OPEN_READWRITE) != 0) != 0 ||
        !regular_or_missing(name))
        return SQLITE_CANTOPEN;
    int rc = sb_open_real(name, f, flags, out, 0,
                          type == SQLITE_OPEN_MAIN_DB ? SQL_DB_BYTES : SQL_JOURNAL_BYTES);
    /* SQLite's recovery reads a -wal whole: one no bigger than a journal */
    sqlite3_int64 size = 0;
    if (rc == SQLITE_OK && type == SQLITE_OPEN_WAL &&
        (sb_file_size(f, &size) != SQLITE_OK || size > SQL_JOURNAL_BYTES)) {
        sb_close(f);
        f->pMethods = NULL;
        return SQLITE_FULL;
    }
    return rc;
}

/* "-wal" at the end of a name. */
static int is_wal(const char *name) {
    size_t n = strlen(name);
    return n >= 4 && !strcmp(name + n - 4, "-wal");
}

/* A -wal only at the end of its conversion: SQLite deletes one beside an
 * empty database even on a read-only open, and that file is not this
 * handle's to remove. */
static int sb_delete(sqlite3_vfs *v, const char *name, int sync_dir) {
    (void)v;
    if (!name || (is_wal(name) && (!g_conv.wal || strcmp(name, g_conv.wal))) ||
        sandbox_path_check(name, 1) != 0 || !regular_or_missing(name))
        return SQLITE_IOERR_DELETE;
    return g_unix->xDelete(g_unix, name, sync_dir);
}

/* A refusal is an error, not "absent": a hot journal SQLite cannot see
 * would be skipped, and the database read half-written. */
static int sb_access(sqlite3_vfs *v, const char *name, int flags, int *res) {
    (void)v;
    *res = 0;
    if (!name || sandbox_path_check(name, 0) != 0 || !regular_or_missing(name))
        return SQLITE_IOERR_ACCESS;
    return g_unix->xAccess(g_unix, name, flags, res);
}

/* The unix VFS resolves symlinks here, component by component; a path
 * with any symlink in it is refused, so the name opened, and the journal
 * beside it, are the names checked. */
static int sb_full_pathname(sqlite3_vfs *v, const char *name, int n, char *out) {
    (void)v;
    /* checked first too: the unix VFS lstats and readlinks every component */
    if (sandbox_path_check(name, 0) != 0) return SQLITE_CANTOPEN;
    int rc = g_unix->xFullPathname(g_unix, name, n, out);
    if (rc == SQLITE_OK_SYMLINK) return SQLITE_CANTOPEN_SYMLINK;
    if (rc != SQLITE_OK) return rc;
    return sandbox_path_check(out, 0) == 0 ? SQLITE_OK : SQLITE_CANTOPEN;
}

static int sb_randomness(sqlite3_vfs *v, int n, char *out) {
    (void)v;
    return g_unix->xRandomness(g_unix, n, out);
}
static int sb_sleep(sqlite3_vfs *v, int us) { (void)v; return g_unix->xSleep(g_unix, us); }
static int sb_current_time(sqlite3_vfs *v, double *t) {
    (void)v;
    return g_unix->xCurrentTime(g_unix, t);
}
static int sb_last_error(sqlite3_vfs *v, int n, char *buf) {
    (void)v;
    return g_unix->xGetLastError(g_unix, n, buf);
}
static int sb_current_time64(sqlite3_vfs *v, sqlite3_int64 *t) {
    (void)v;
    return g_unix->xCurrentTimeInt64(g_unix, t);
}

/* Once per process. In the child: no URI file names anywhere (before
 * SQLite starts), the sandbox VFS as the default, so nothing can fall back
 * to "unix", and SQLite's heap capped at twice the js heap (soft at once
 * it), D13. A unit test's own process keeps its settings. */
static int sb_init(JSContext *ctx) {
    if (g_ready) return g_ready > 0 ? 0 : -1;
    g_ready = -1;
    if (g_child && (sqlite3_config(SQLITE_CONFIG_URI, 0) != SQLITE_OK ||
                    sqlite3_config(SQLITE_CONFIG_MEMSTATUS, 1) != SQLITE_OK))
        return -1;
    if (sqlite3_initialize() != SQLITE_OK) return -1;
    g_unix = sqlite3_vfs_find("unix");
    if (!g_unix || g_unix->iVersion < 2 || !g_unix->xCurrentTimeInt64) return -1;
    g_vfs = (sqlite3_vfs){
        .iVersion = 2,   /* no xSetSystemCall: nothing may swap the syscalls */
        .szOsFile = (int)SB_HDR + g_unix->szOsFile + g_unix->mxPathname + 12,
        .mxPathname = g_unix->mxPathname,
        .zName = "cclaw_sandbox",
        .xOpen = sb_open,
        .xDelete = sb_delete,
        .xAccess = sb_access,
        .xFullPathname = sb_full_pathname,
        /* xDlOpen and the rest stay NULL: no library is ever loaded */
        .xRandomness = sb_randomness,
        .xSleep = sb_sleep,
        .xCurrentTime = sb_current_time,
        .xGetLastError = sb_last_error,
        .xCurrentTimeInt64 = sb_current_time64,
    };
    if (sqlite3_vfs_register(&g_vfs, g_child) != SQLITE_OK) return -1;
    if (g_child) {
        QjsRuntime *q = JS_GetRuntimeOpaque(JS_GetRuntime(ctx));
        sqlite3_int64 heap = q && q->memory_limit ? (sqlite3_int64)q->memory_limit : 8LL << 20;
        sqlite3_soft_heap_limit64(heap);
        sqlite3_hard_heap_limit64(2 * heap);
    }
    g_ready = 1;
    return 0;
}

void qjs_sqlite_child_mode(void) { g_child = 1; }

/* ── A handle ──────────────────────────────────────────────────────────── */

typedef struct SqlDb {
    sqlite3 *db;           /* NULL once closed */
    JSContext *ctx;        /* the eval calling it, for the deadline */
    JSRuntime *rt;
    struct SqlDb *next;    /* the open list */
    int busy;              /* a query or exec is running: script code it
                            * calls (a getter, a Proxy) may not use the handle */
    int timed_out;         /* the progress handler stopped a statement */
    char denied[192];      /* what the authorizer refused last */
} SqlDb;

static SqlDb *g_open;
static JSClassID g_class;

static void db_close(SqlDb *d) {
    if (!d->db) return;
    sqlite3_close_v2(d->db);
    d->db = NULL;
    for (SqlDb **pp = &g_open; *pp; pp = &(*pp)->next)
        if (*pp == d) { *pp = d->next; break; }
    d->next = NULL;
}

static int open_count(JSRuntime *rt) {
    int n = 0;
    for (SqlDb *d = g_open; d; d = d->next) n += d->rt == rt;
    return n;
}

void qjs_sqlite_close_all(JSContext *ctx) {
    JSRuntime *rt = JS_GetRuntime(ctx);
    for (SqlDb *d = g_open, *nx; d; d = nx) {
        nx = d->next;
        if (d->rt == rt) db_close(d);
    }
}

static void db_finalizer(JSRuntime *rt, JSValue val) {
    (void)rt;
    SqlDb *d = JS_GetOpaque(val, g_class);
    if (d) { db_close(d); free(d); }
}

/* ── What SQL may do: the authorizer ───────────────────────────────────── */

static int in_list(const char *s, const char *const *list) {
    for (; s && *list; list++) if (!strcasecmp(s, *list)) return 1;
    return 0;
}

/* Read only: with an argument these change the file (page_size,
 * journal_mode = WAL) or lift a bound (max_page_count). FTS5 reads
 * data_version itself, on the handle, through this check. */
static const char *const PRAGMA_READ[] = {
    "page_count", "page_size", "freelist_count", "encoding", "journal_mode", "max_page_count",
    "data_version", NULL };
/* Their argument is a table or index name, or a count. */
static const char *const PRAGMA_ARG[] = {
    "table_info", "table_xinfo", "table_list", "index_list", "index_info", "foreign_key_list",
    "integrity_check", "quick_check", NULL };
/* Settings of this database or connection that move no file and weaken no
 * check. */
static const char *const PRAGMA_SET[] = {
    "foreign_keys", "user_version", "application_id", "case_sensitive_like",
    "recursive_triggers", "defer_foreign_keys", NULL };

static int deny(SqlDb *d, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(d->denied, sizeof d->denied, fmt, ap);
    va_end(ap);
    return SQLITE_DENY;
}

static int sb_auth(void *u, int op, const char *a1, const char *a2, const char *dbn,
                   const char *trigger) {
    (void)dbn; (void)trigger;
    SqlDb *d = u;
    switch (op) {
    case SQLITE_SELECT: case SQLITE_READ: case SQLITE_INSERT: case SQLITE_UPDATE:
    case SQLITE_DELETE: case SQLITE_RECURSIVE: case SQLITE_TRANSACTION: case SQLITE_SAVEPOINT:
    case SQLITE_CREATE_TABLE: case SQLITE_CREATE_INDEX: case SQLITE_CREATE_VIEW:
    case SQLITE_CREATE_TRIGGER: case SQLITE_CREATE_TEMP_TABLE: case SQLITE_CREATE_TEMP_INDEX:
    case SQLITE_CREATE_TEMP_VIEW: case SQLITE_CREATE_TEMP_TRIGGER:
    case SQLITE_DROP_TABLE: case SQLITE_DROP_INDEX: case SQLITE_DROP_VIEW:
    case SQLITE_DROP_TRIGGER: case SQLITE_DROP_TEMP_TABLE: case SQLITE_DROP_TEMP_INDEX:
    case SQLITE_DROP_TEMP_VIEW: case SQLITE_DROP_TEMP_TRIGGER:
    case SQLITE_ALTER_TABLE: case SQLITE_REINDEX: case SQLITE_ANALYZE:
        return SQLITE_OK;
    case SQLITE_CREATE_VTABLE: case SQLITE_DROP_VTABLE:
        if (a2 && (!strcasecmp(a2, "fts5") || !strcasecmp(a2, "fts5vocab"))) return SQLITE_OK;
        return deny(d, "a virtual table using '%.40s' (fts5 and fts5vocab are the ones here)",
                    a2 ? a2 : "?");
    case SQLITE_FUNCTION:
        if (a2 && !strcasecmp(a2, "load_extension")) return deny(d, "load_extension()");
        return SQLITE_OK;
    case SQLITE_PRAGMA:
        if (in_list(a1, PRAGMA_SET) || in_list(a1, PRAGMA_ARG) || (!a2 && in_list(a1, PRAGMA_READ)))
            return SQLITE_OK;
        return deny(d, "PRAGMA %.40s%s (allowed: reading table_info, index_list, page_count,"
                    " journal_mode and the like; setting foreign_keys, user_version,"
                    " application_id, recursive_triggers)", a1 ? a1 : "?", a2 ? " = ..." : "");
    case SQLITE_ATTACH: case SQLITE_DETACH:
        /* VACUUM runs an ATTACH of its own, so it stops here too. */
        return deny(d, "ATTACH, DETACH and VACUUM (one file per handle: open another with"
                    " sqlite(path))");
    default:
        return deny(d, "this statement");
    }
}

/* ── The deadline: the progress and busy handlers ──────────────────────── */

static int sb_progress(void *u) {
    SqlDb *d = u;
    if (d->ctx && qjs_past_deadline(d->ctx)) { d->timed_out = 1; return 1; }
    return 0;
}

/* The backoff of db_busy_handler (src/db.c), giving up after 5 s, or
 * sooner when the call has less time left than the next wait. */
static int sb_busy(void *u, int count) {
    static const int delays[] = { 1, 2, 5, 10, 15, 20, 25, 25, 50, 50, 100 };
    const int n = (int)(sizeof delays / sizeof delays[0]);
    SqlDb *d = u;
    int64_t waited = 0;
    for (int i = 0; i < count; i++) waited += delays[i < n ? i : n - 1];
    int delay = delays[count < n ? count : n - 1];
    if (waited + delay > SQL_BUSY_MS || (d->ctx && qjs_ms_left(d->ctx) <= delay)) return 0;
    struct timespec ts = { 0, delay * 1000000L };
    nanosleep(&ts, NULL);
    return 1;
}

/* ── Errors ────────────────────────────────────────────────────────────── */

static JSValue throw_error(JSContext *ctx, const char *fmt, ...) {
    char msg[640];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    JSValue e = JS_NewError(ctx);
    if (JS_IsException(e)) return e;
    JS_DefinePropertyValueStr(ctx, e, "message", JS_NewString(ctx, msg),
                              JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE);
    return JS_Throw(ctx, e);
}

/* SQLite's failure as the script should read it: what to change, where
 * there is something to change. */
static JSValue sql_error(JSContext *ctx, SqlDb *d, const char *who, int rc) {
    switch (rc & 0xff) {
    case SQLITE_INTERRUPT:
        if (d->timed_out) return qjs_throw_timeout(ctx, who);
        break;
    case SQLITE_AUTH:
        return throw_error(ctx, "%s: not allowed in the sandbox: %s", who,
                           d->denied[0] ? d->denied : "this statement");
    case SQLITE_NOMEM: {
        sqlite3_int64 hard = sqlite3_hard_heap_limit64(-1);
        char cap[48] = "";
        if (hard > 0) snprintf(cap, sizeof cap, " (%lld MiB in this call)", (long long)(hard >> 20));
        return throw_error(ctx, "%s: SQLite's memory is used up%s — add an index so it need"
                           " not hold rows to sort or group them, add a LIMIT, or select fewer"
                           " or smaller columns", who, cap);
    }
    case SQLITE_FULL:
        return throw_error(ctx, "%s: database or disk is full (a database grows to at most"
                           " %lld MiB here, and the temporary files of sorts and temp tables to"
                           " %lld MiB together)", who, (long long)(SQL_DB_BYTES >> 20),
                           (long long)(SQL_TEMP_BYTES >> 20));
    case SQLITE_TOOBIG:
        return throw_error(ctx, "%s: string or blob too big (one value holds at most %d MiB"
                           " here)", who, SQL_VALUE_MAX >> 20);
    case SQLITE_BUSY:
        return throw_error(ctx, "%s: database is locked by another call — try again, and keep"
                           " a run of writes inside one db.transaction(fn)", who);
    }
    return throw_error(ctx, "%s: %s", who, sqlite3_errmsg(d->db));
}

/* ── Opening ───────────────────────────────────────────────────────────── */

/* Before SQLite sees the file: the path check with the fs wording, then
 * what the file is. *wal is set for a database in WAL mode (header byte 19
 * = 2, what SQLite reads), which is opened only by converting it: a
 * read-only open, or a file this open cannot write, is refused here, before
 * SQLite reads or makes anything. 0, or -1 with the error thrown. */
static int pre_open(JSContext *ctx, const char *path, int ro, int *wal) {
    if (sandbox_path_check(path, !ro) != 0) {
        int readable = !ro && sandbox_path_check(path, 0) == 0;
        JS_ThrowTypeError(ctx, "sqlite('%.200s'): %s%s", path, fs_strerror(FS_EDENIED, !ro),
                          readable ? " — it can be read: sqlite(path, {readonly: true})" : "");
        return -1;
    }
    struct stat st;
    if (lstat(path, &st) != 0) {
        if (errno == ENOENT && !ro) return 0;   /* created */
        JS_ThrowTypeError(ctx, "sqlite('%.200s'): %s%s", path, strerror(errno),
                          errno == ENOENT ? " ({readonly: true} opens only a database that exists)" : "");
        return -1;
    }
    if (S_ISLNK(st.st_mode)) {
        JS_ThrowTypeError(ctx, "sqlite('%.200s'): a symbolic link — open the database by its own"
                          " path", path);
        return -1;
    }
    int fd = fs_open_read(path, &st);
    if (fd < 0) {
        JS_ThrowTypeError(ctx, "sqlite('%.200s'): %s", path, fs_strerror(fd, 0));
        return -1;
    }
    unsigned char h[100];
    ssize_t n = fs_read_upto(fd, (char *)h, sizeof h);
    close(fd);
    *wal = n >= 20 && memcmp(h, "SQLite format 3", 16) == 0 && h[19] == 2;
    int writable = sandbox_path_check(path, 1) == 0 && access(path, W_OK) == 0;
    if (*wal && (ro || !writable)) {
        JS_ThrowTypeError(ctx, "sqlite('%.200s'): the database is in WAL mode, %s — %sfs.copyFile"
                          " it (and its -wal, if any) into the workspace and open the copy", path,
                          ro ? "which a read-only open cannot read"
                             : "and this file is read-only, so it cannot be converted",
                          ro && writable ? "open it without {readonly: true} to convert it, or " : "");
        return -1;
    }
    return 0;
}

static int exec_ok(sqlite3 *db, const char *sql) {
    return sqlite3_exec(db, sql, NULL, NULL, NULL) == SQLITE_OK;
}

/* A one-value PRAGMA's answer as an integer; -1 on failure. */
static sqlite3_int64 pragma_int(sqlite3 *db, const char *sql) {
    sqlite3_stmt *st;
    sqlite3_int64 v = -1;
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK) return -1;
    if (sqlite3_step(st) == SQLITE_ROW) v = sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
    return v;
}

/* max_page_count gives the clean, early error; the VFS's byte cap is the
 * guard (a page size changed under the handle, or a hot journal's page
 * count, lifts this one). It is in pages: a file made with 64 KiB pages
 * would otherwise grow sixteen times as far. SQLite never sets it below the
 * pages a file has, so a file already past the cap keeps its size. */
static int cap_pages(sqlite3 *db, const char *schema) {
    char sql[96];
    snprintf(sql, sizeof sql, "PRAGMA %s.page_size", schema);
    sqlite3_int64 ps = pragma_int(db, sql);
    if (ps < 512) return 0;
    sqlite3_int64 want = SQL_DB_BYTES / ps;
    snprintf(sql, sizeof sql, "PRAGMA %s.max_page_count = %lld", schema, want);
    sqlite3_int64 got = pragma_int(db, sql);
    if (got == want) return 1;
    snprintf(sql, sizeof sql, "PRAGMA %s.page_count", schema);
    return got > want && got == pragma_int(db, sql);
}

/* readfile(path), named after the sqlite3 shell's function and returning
 * what it returns — the file's bytes as a BLOB, NULL for a file that does
 * not exist, SQLITE_TOOBIG past the length limit — through the same read
 * as fs.readFile: the path check, regular files only (a FIFO is refused
 * without blocking). A refusal is an error rather than the shell's NULL, so
 * a script is told why. The deadline is checked between chunks. It is
 * DIRECTONLY: nothing in an opened file's schema can call it (a TEMP view
 * or trigger the script makes itself can, reaching only what it could read
 * directly).
 * There is no writefile. */
#define READFILE_CHUNK (256 * 1024)

static void sql_readfile(sqlite3_context *c, int argc, sqlite3_value **argv) {
    (void)argc;
    SqlDb *d = sqlite3_user_data(c);
    const char *path = (const char *)sqlite3_value_text(argv[0]);
    if (!path) return;   /* NULL in, NULL out */
    struct stat st;
    int fd = fs_open_read(path, &st);
    if (fd == -ENOENT) return;
    if (fd < 0) {
        char msg[320];
        snprintf(msg, sizeof msg, "readfile('%.200s'): %s", path, fs_strerror(fd, 0));
        sqlite3_result_error(c, msg, -1);
        return;
    }
    sqlite3_int64 cap = sqlite3_limit(sqlite3_context_db_handle(c), SQLITE_LIMIT_LENGTH, -1);
    if ((sqlite3_int64)st.st_size > cap) {
        close(fd);
        sqlite3_result_error_toobig(c);
        return;
    }
    /* To the end of the file, not to st_size: a file in /proc says 0 and
     * has bytes, and a file may grow while it is read. One byte past the
     * cap is TOOBIG. */
    size_t room = st.st_size > 0 ? (size_t)st.st_size + 1 : 4096, got = 0;
    char *buf = sqlite3_malloc64(room);
    for (;;) {
        if (!buf) { close(fd); sqlite3_result_error_nomem(c); return; }
        if (d->ctx && qjs_past_deadline(d->ctx)) {
            d->timed_out = 1;
            close(fd);
            sqlite3_free(buf);
            sqlite3_result_error_code(c, SQLITE_INTERRUPT);
            return;
        }
        size_t n = room - got < READFILE_CHUNK ? room - got : READFILE_CHUNK;
        ssize_t r = fs_read_upto(fd, buf + got, n);
        if (r < 0) {
            char msg[320];
            snprintf(msg, sizeof msg, "readfile('%.200s'): %s", path, strerror((int)-r));
            close(fd);
            sqlite3_free(buf);
            sqlite3_result_error(c, msg, -1);
            return;
        }
        got += (size_t)r;
        if ((sqlite3_int64)got > cap) {
            close(fd);
            sqlite3_free(buf);
            sqlite3_result_error_toobig(c);
            return;
        }
        if ((size_t)r < n) break;   /* the end of the file */
        if (got == room) {
            size_t more = room * 2 > (size_t)cap + 1 ? (size_t)cap + 1 : room * 2;
            char *nb = sqlite3_realloc64(buf, more);
            if (!nb) sqlite3_free(buf);
            buf = nb;
            room = more;
        }
    }
    close(fd);
    sqlite3_result_blob64(c, buf, got, sqlite3_free);
}

/* A database in WAL mode becomes a rollback-mode one before the script
 * sees it. In exclusive locking mode SQLite opens the -wal (at the open's
 * first read, which takes the exclusive lock first: another program holding
 * the file makes it BUSY) with the wal-index in heap memory; journal_mode =
 * DELETE checkpoints every frame through the capped VFS, deletes the -wal
 * only once all are in, and rewrites the header. Any failure leaves the
 * -wal in place (NO_CKPT_ON_CLOSE: the close does not try again). Normal
 * locking comes back before the script runs; configure's next read (the
 * schema) lets the lock go. 0, or the SQLite code of what failed. */
static int wal_convert(SqlDb *d) {
    sqlite3 *db = d->db;
    char wal[PATH_MAX + 8];
    const char *name = sqlite3_db_filename(db, "main");
    if (!name || snprintf(wal, sizeof wal, "%s-wal", name) >= (int)sizeof wal) return SQLITE_CANTOPEN;
    g_conv.wal = wal;
    g_conv.ctx = d->ctx;
    g_conv.timed_out = &d->timed_out;
    sqlite3_stmt *st = NULL;
    const unsigned char *mode = NULL;
    int ok = exec_ok(db, "PRAGMA locking_mode = EXCLUSIVE; SELECT count(*) FROM sqlite_schema") &&
             sqlite3_prepare_v2(db, "PRAGMA journal_mode = DELETE", -1, &st, NULL) == SQLITE_OK &&
             sqlite3_step(st) == SQLITE_ROW && (mode = sqlite3_column_text(st, 0)) != NULL &&
             !strcasecmp((const char *)mode, "delete");
    sqlite3_finalize(st);
    g_conv.wal = NULL;
    g_conv.ctx = NULL;
    g_conv.timed_out = NULL;
    if (ok && exec_ok(db, "PRAGMA locking_mode = NORMAL")) return 0;
    return sqlite3_extended_errcode(db) ? sqlite3_extended_errcode(db) : SQLITE_ERROR;
}

/* The handle's settings, all before the authorizer goes on (which would
 * refuse half of them). 0, or the SQLite code of what failed. */
static int configure(SqlDb *d, int wal) {
    sqlite3 *db = d->db;
    static const struct { int op, val; } cfg[] = {
        { SQLITE_DBCONFIG_DEFENSIVE, 1 },          /* no writes to the schema or shadow tables */
        { SQLITE_DBCONFIG_TRUSTED_SCHEMA, 0 },     /* a hostile file's views/triggers stay tame */
        { SQLITE_DBCONFIG_WRITABLE_SCHEMA, 0 },
        { SQLITE_DBCONFIG_ENABLE_LOAD_EXTENSION, 0 },
        { SQLITE_DBCONFIG_ENABLE_ATTACH_CREATE, 0 },
        { SQLITE_DBCONFIG_ENABLE_ATTACH_WRITE, 0 },
        { SQLITE_DBCONFIG_ENABLE_FKEY, 1 },
        { SQLITE_DBCONFIG_NO_CKPT_ON_CLOSE, 1 },  /* a failed wal_convert stays failed */
    };
    /* Before the schema is read: a hostile file's CREATE statements are
     * parsed under the same limits as the script's own SQL. */
    static const struct { int id, val; } lim[] = {
        { SQLITE_LIMIT_LENGTH, SQL_VALUE_MAX }, { SQLITE_LIMIT_SQL_LENGTH, SQL_TEXT_MAX },
        { SQLITE_LIMIT_COLUMN, 256 }, { SQLITE_LIMIT_EXPR_DEPTH, 100 },
        { SQLITE_LIMIT_COMPOUND_SELECT, 64 }, { SQLITE_LIMIT_FUNCTION_ARG, 32 },
        { SQLITE_LIMIT_ATTACHED, 0 }, { SQLITE_LIMIT_LIKE_PATTERN_LENGTH, 1024 },
        { SQLITE_LIMIT_VARIABLE_NUMBER, 999 },
    };
    sqlite3_extended_result_codes(db, 1);
    for (size_t i = 0; i < sizeof cfg / sizeof cfg[0]; i++) {
        int got = -1;
        if (sqlite3_db_config(db, cfg[i].op, cfg[i].val, &got) != SQLITE_OK || got != cfg[i].val)
            return SQLITE_ERROR;
    }
    for (size_t i = 0; i < sizeof lim / sizeof lim[0]; i++) sqlite3_limit(db, lim[i].id, lim[i].val);
    if (sqlite3_create_function_v2(db, "readfile", 1, SQLITE_UTF8 | SQLITE_DIRECTONLY, d,
                                   sql_readfile, NULL, NULL, NULL) != SQLITE_OK)
        return SQLITE_ERROR;
    sqlite3_busy_handler(db, sb_busy, d);
    sqlite3_progress_handler(db, SQL_PROGRESS_OPS, sb_progress, d);
    /* First: cache_size reads the schema, which in normal locking mode a
     * WAL header refuses. */
    if (wal) {
        int rc = wal_convert(d);
        if (rc) return rc;
    }
    /* No mmap of a file another program may truncate under us (SIGBUS). */
    if (!exec_ok(db, "PRAGMA mmap_size = 0; PRAGMA cache_size = -2000;"
                     " PRAGMA temp.cache_size = -2000"))
        return sqlite3_extended_errcode(db);
    /* Reading the schema now surfaces a file that is not a database, or a
     * hot journal that cannot be rolled back, at the open. */
    if (!exec_ok(db, "SELECT count(*) FROM sqlite_schema")) return sqlite3_extended_errcode(db);
    if (!cap_pages(db, "main") || !cap_pages(db, "temp")) return SQLITE_ERROR;
    sqlite3_set_authorizer(db, sb_auth, d);
    return 0;
}

/* A -wal beside a database not in WAL mode, which SQLite would read as
 * one: it fails to open it (CANTOPEN) or, beside an empty file, to delete
 * it (IOERR_DELETE). The sibling is probed only
 * where the path check allows: a single-file grant does not cover it. */
static int wal_beside(const char *path, int mem, int rc) {
    char wal[PATH_MAX + 8];
    struct stat st;
    if (mem || ((rc & 0xff) != SQLITE_CANTOPEN && rc != SQLITE_IOERR_DELETE)) return 0;
    if (snprintf(wal, sizeof wal, "%s-wal", path) >= (int)sizeof wal) return 0;
    return sandbox_path_check(wal, 0) == 0 && lstat(wal, &st) == 0;
}

/* Why sqlite3_open_v2 or configure failed, in words for the script. */
static JSValue open_error(JSContext *ctx, SqlDb *d, const char *path, int mem, int rc) {
    sqlite3 *db = d->db;
    if ((rc & 0xff) == SQLITE_INTERRUPT && d->timed_out) return qjs_throw_timeout(ctx, "sqlite");
    if (rc == SQLITE_CANTOPEN_SYMLINK)
        return JS_ThrowTypeError(ctx, "sqlite('%.200s'): there is a symbolic link in the path —"
                                 " open the database by its real path", path);
    if (wal_beside(path, mem, rc))
        return JS_ThrowTypeError(ctx, "sqlite('%.200s'): a -wal file is beside it, and the"
                                 " database's header is not in WAL mode: the sandbox does not"
                                 " open that pair", path);
    if ((rc & 0xff) == SQLITE_NOTADB || (rc & 0xff) == SQLITE_CORRUPT)
        return throw_error(ctx, "sqlite('%.200s'): not a usable SQLite database (%s)", path,
                           db ? sqlite3_errmsg(db) : sqlite3_errstr(rc));
    if ((rc & 0xff) == SQLITE_AUTH || rc == SQLITE_ERROR)
        return throw_error(ctx, "sqlite('%.200s'): the database could not be set up for the"
                           " sandbox (%s)", path, db ? sqlite3_errmsg(db) : sqlite3_errstr(rc));
    return throw_error(ctx, "sqlite('%.200s'): %s", path, db ? sqlite3_errmsg(db) : sqlite3_errstr(rc));
}

static JSValue js_sqlite(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    if (argc < 1 || !JS_IsString(argv[0]))
        return JS_ThrowTypeError(ctx, "sqlite(path, {readonly}?): path is a database file in"
                                 " the workspace, or ':memory:'");
    int ro = 0;
    if (argc > 1 && !JS_IsUndefined(argv[1]) && !JS_IsNull(argv[1])) {
        JSValue v = JS_IsObject(argv[1]) ? JS_GetPropertyStr(ctx, argv[1], "readonly") : JS_NULL;
        if (JS_IsException(v)) return JS_EXCEPTION;
        if (!JS_IsUndefined(v) && !JS_IsBool(v)) {
            JS_FreeValue(ctx, v);
            return JS_ThrowTypeError(ctx, "sqlite(path, {readonly}?): the options are"
                                     " {readonly: true | false}");
        }
        ro = JS_IsBool(v) && JS_VALUE_GET_BOOL(v);
    }
    JSRuntime *rt = JS_GetRuntime(ctx);
    if (open_count(rt) >= SQL_MAX_OPEN)
        return JS_ThrowRangeError(ctx, "sqlite: at most %d databases open at once in one call —"
                                  " db.close() one you are done with", SQL_MAX_OPEN);
    if (sb_init(ctx) != 0)
        return throw_error(ctx, "sqlite: SQLite could not be set up in this process");
    const char *path = JS_ToCString(ctx, argv[0]);
    if (!path) return JS_EXCEPTION;
    JSValue ret = JS_UNDEFINED;
    int mem = !strcmp(path, ":memory:"), wal = 0;
    if (!path[0]) {
        ret = JS_ThrowTypeError(ctx, "sqlite(path): the path is empty — name a file, or"
                                " ':memory:' for a database that lasts this call");
    } else if (!strncmp(path, "file:", 5)) {
        ret = JS_ThrowTypeError(ctx, "sqlite('%.200s'): URI file names are not supported —"
                                " pass a plain path (and {readonly: true} for mode=ro)", path);
    } else if (!mem && pre_open(ctx, path, ro, &wal) != 0) {
        ret = JS_EXCEPTION;
    }
    SqlDb *d = JS_IsUndefined(ret) ? calloc(1, sizeof(*d)) : NULL;
    if (JS_IsUndefined(ret) && !d) ret = JS_ThrowOutOfMemory(ctx);
    if (d) {
        d->ctx = ctx;
        d->rt = rt;
        /* never SQLITE_OPEN_URI; NOFOLLOW refuses a symlink in the path */
        int flags = (ro ? SQLITE_OPEN_READONLY : SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE) |
                    SQLITE_OPEN_NOFOLLOW | SQLITE_OPEN_PRIVATECACHE | SQLITE_OPEN_EXRESCODE;
        int rc = sqlite3_open_v2(path, &d->db, flags, "cclaw_sandbox");
        if (rc == SQLITE_OK) rc = configure(d, wal);
        if (rc != SQLITE_OK) {
            ret = open_error(ctx, d, path, mem || wal, rc);   /* no stray -wal to name */
            sqlite3_close_v2(d->db);
            free(d);
            d = NULL;
        }
    }
    if (d) {
        JSValue obj = JS_NewObjectClass(ctx, (int)g_class);
        if (JS_IsException(obj)) {
            sqlite3_close_v2(d->db);
            free(d);
            ret = obj;
        } else {
            JS_SetOpaque(obj, d);
            d->next = g_open;
            g_open = d;
            ret = obj;
        }
    }
    JS_FreeCString(ctx, path);
    return ret;
}

/* ── Statements ────────────────────────────────────────────────────────── */

/* A query or exec runs script code while it holds a statement: getters and
 * Proxies in params and options. That code may not close the handle or run
 * another statement on it (one in the middle of binding would run on a
 * closed handle, and its errors would overwrite the outer call's). */
static void throw_busy(JSContext *ctx, const char *who) {
    JS_ThrowTypeError(ctx, "%s: called from inside another call on this database (a getter or"
                      " Proxy in its params or options) — read the values first, then call",
                      who);
}

static SqlDb *db_this(JSContext *ctx, JSValueConst this_val, const char *who) {
    SqlDb *d = JS_GetOpaque(this_val, g_class);
    if (!d) {
        JS_ThrowTypeError(ctx, "%s: call it on a database: var db = sqlite('work.db'); %s(...)",
                          who, who);
        return NULL;
    }
    if (!d->db) {
        JS_ThrowTypeError(ctx, "sqlite: database is closed");
        return NULL;
    }
    if (d->busy) {
        throw_busy(ctx, who);
        return NULL;
    }
    d->ctx = ctx;
    return d;
}

/* Past whitespace, empty statements and comments. */
static const char *skip_blank(const char *p, const char *end) {
    while (p < end) {
        if (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r' || *p == '\f' || *p == ';') {
            p++;
        } else if (end - p >= 2 && p[0] == '-' && p[1] == '-') {
            while (p < end && *p != '\n') p++;
        } else if (end - p >= 2 && p[0] == '/' && p[1] == '*') {
            const char *c = p + 2;
            while (c + 1 < end && !(c[0] == '*' && c[1] == '/')) c++;
            p = c + 1 < end ? c + 2 : end;
        } else {
            break;
        }
    }
    return p;
}

/* The next statement at *p (advanced past it). 0 with *st, NULL when only
 * blanks were left; -1 with the error thrown. */
static int prepare(JSContext *ctx, SqlDb *d, const char *who, const char **p, const char *end,
                   sqlite3_stmt **st) {
    d->denied[0] = '\0';
    d->timed_out = 0;
    const char *tail = end;
    int rc = sqlite3_prepare_v2(d->db, *p, (int)(end - *p), st, &tail);
    if (rc != SQLITE_OK) {
        *st = NULL;
        sql_error(ctx, d, who, rc);
        return -1;
    }
    *p = tail;
    return 0;
}

/* One JS value into parameter i. The rules: a whole number in the safe
 * range is an integer, any other finite number a double, NaN and the
 * infinities refused (never a silent NULL); a BigInt must fit 64 bits;
 * a string is UTF-8; bytes are a blob; booleans 0/1; null and undefined
 * NULL; any other object is refused, with what to pass instead. */
static int bind_one(JSContext *ctx, sqlite3_stmt *st, int i, JSValueConst v, const char *who) {
    int rc;
    if (JS_IsNull(v) || JS_IsUndefined(v)) {
        rc = sqlite3_bind_null(st, i);
    } else if (JS_IsBool(v)) {
        rc = sqlite3_bind_int(st, i, JS_VALUE_GET_BOOL(v) ? 1 : 0);
    } else if (JS_VALUE_GET_TAG(v) == JS_TAG_INT) {
        rc = sqlite3_bind_int64(st, i, JS_VALUE_GET_INT(v));
    } else if (JS_IsNumber(v)) {
        double x = 0;
        JS_ToFloat64(ctx, &x, v);
        if (!isfinite(x)) {
            JS_ThrowRangeError(ctx, "%s: parameter %d is %s, which SQL cannot store — pass a"
                               " finite number or null", who, i, isnan(x) ? "NaN" : "Infinity");
            return -1;
        }
        rc = x == trunc(x) && fabs(x) <= 9007199254740991.0 && !(x == 0 && signbit(x))
           ? sqlite3_bind_int64(st, i, (sqlite3_int64)x) : sqlite3_bind_double(st, i, x);
    } else if (JS_IsBigInt(ctx, v)) {
        int64_t x = 0;
        JS_ToBigInt64(ctx, &x, v);   /* wraps: checked by converting back */
        JSValue back = JS_NewBigInt64(ctx, x);
        int same = JS_StrictEq(ctx, back, v);
        JS_FreeValue(ctx, back);
        if (!same) {
            JS_ThrowRangeError(ctx, "%s: parameter %d is a BigInt outside the 64-bit range SQLite"
                               " stores — pass it as a string", who, i);
            return -1;
        }
        rc = sqlite3_bind_int64(st, i, x);
    } else if (JS_IsString(v)) {
        size_t n = 0;
        const char *s = qjs_to_utf8(ctx, v, &n);
        if (!s) return -1;
        rc = sqlite3_bind_text64(st, i, s, n, SQLITE_TRANSIENT, SQLITE_UTF8);
        JS_FreeCString(ctx, s);
    } else {
        QjsBytes b = { .buf = JS_UNDEFINED };
        int k = JS_IsObject(v) ? qjs_get_bytes(ctx, v, &b) : 0;
        if (k <= 0) {
            JSValue g = JS_GetGlobalObject(ctx), date = JS_GetPropertyStr(ctx, g, "Date");
            int is_date = JS_IsObject(v) && JS_IsFunction(ctx, date) && JS_IsInstanceOf(ctx, v, date) > 0;
            JS_FreeValue(ctx, date);
            JS_FreeValue(ctx, g);
            JS_ThrowTypeError(ctx, "%s: parameter %d %s", who, i,
                k < 0 ? "has a byteOffset/byteLength outside its buffer"
                : is_date ? "is a Date — pass d.toISOString() or d.getTime()"
                : JS_IsObject(v) ? "is an object or array — pass JSON.stringify(value), and"
                                   " read it back with json_extract or ->>"
                : "cannot be stored (a number, string, boolean, null, BigInt or Uint8Array can)");
            return -1;
        }
        /* SQLite copies them here and now, so the pointer is done with
         * before the next parameter is read. */
        const uint8_t *p = qjs_bytes_ptr(ctx, &b);
        rc = p ? sqlite3_bind_blob64(st, i, p, b.len, SQLITE_TRANSIENT) : SQLITE_OK;
        qjs_bytes_free(ctx, &b);
        if (!p) return -1;
    }
    if (rc == SQLITE_OK) return 0;
    if (rc == SQLITE_TOOBIG)
        JS_ThrowRangeError(ctx, "%s: parameter %d is too big (one value holds at most %d MiB here)",
                           who, i, SQL_VALUE_MAX >> 20);
    else
        JS_ThrowRangeError(ctx, "%s: parameter %d: %s", who, i, sqlite3_errstr(rc));
    return -1;
}

/* params: an array, bound in order, or an object, bound by name (:name,
 * @name or $name). The count must match: a missing value is refused, not
 * bound as NULL. 0, or -1 with the error thrown. */
static int bind_all(JSContext *ctx, sqlite3_stmt *st, JSValueConst params, const char *who) {
    int n = sqlite3_bind_parameter_count(st);
    if (JS_IsUndefined(params) || JS_IsNull(params)) {
        if (!n) return 0;
        JS_ThrowRangeError(ctx, "%s: the SQL has %d parameter%s and none were passed — pass an"
                           " array, or an object for :name parameters", who, n, n == 1 ? "" : "s");
        return -1;
    }
    if (JS_IsArray(ctx, params) > 0) {
        int64_t len = 0;
        JSValue l = JS_GetPropertyStr(ctx, params, "length");   /* a Proxy's may throw */
        int bad = JS_IsException(l) || JS_ToInt64(ctx, &len, l) < 0;
        JS_FreeValue(ctx, l);
        if (bad) return -1;
        if (len != n) {
            JS_ThrowRangeError(ctx, "%s: the SQL has %d parameter%s and %lld were passed", who, n,
                               n == 1 ? "" : "s", (long long)len);
            return -1;
        }
        for (int i = 1; i <= n; i++) {
            JSValue v = JS_GetPropertyUint32(ctx, params, (uint32_t)(i - 1));
            int rc = JS_IsException(v) ? -1 : bind_one(ctx, st, i, v, who);
            JS_FreeValue(ctx, v);
            if (rc) return -1;
        }
        return 0;
    }
    if (!JS_IsObject(params) || JS_IsFunction(ctx, params)) {
        JS_ThrowTypeError(ctx, "%s: params is an array (for ?) or an object (for :name)", who);
        return -1;
    }
    for (int i = 1; i <= n; i++) {
        const char *name = sqlite3_bind_parameter_name(st, i);
        if (!name || name[0] == '?') {
            JS_ThrowTypeError(ctx, "%s: the SQL uses positional ? parameters, so params is an"
                              " array", who);
            return -1;
        }
        JSAtom a = JS_NewAtom(ctx, name + 1);
        JSPropertyDescriptor desc;
        int has = a == JS_ATOM_NULL ? -1 : JS_GetOwnProperty(ctx, &desc, params, a);
        if (has > 0) {
            JS_FreeValue(ctx, desc.value);
            JS_FreeValue(ctx, desc.getter);
            JS_FreeValue(ctx, desc.setter);
        }
        if (has == 0)
            JS_ThrowTypeError(ctx, "%s: missing parameter '%s'", who, name + 1);
        JSValue v = has > 0 ? JS_GetProperty(ctx, params, a) : JS_EXCEPTION;
        JS_FreeAtom(ctx, a);
        int rc = JS_IsException(v) ? -1 : bind_one(ctx, st, i, v, who);
        JS_FreeValue(ctx, v);
        if (rc) return -1;
    }
    return 0;
}

/* What one column of the current row costs the result, counted before its
 * value is built: a wide row must not fill the js heap first. */
static size_t column_cost(sqlite3_stmt *st, int i) {
    switch (sqlite3_column_type(st, i)) {
    case SQLITE_INTEGER: case SQLITE_FLOAT: return 8;
    case SQLITE_TEXT: case SQLITE_BLOB: return (size_t)sqlite3_column_bytes(st, i);
    default: return 1;
    }
}

/* One column of the current row. An integer beyond 2^53 comes back as its
 * decimal string: a BigInt would make the result unprintable (JSON has
 * none) and a Number would round it. Text is UTF-8 with bad bytes U+FFFD;
 * a blob is a Uint8Array counted on the heap. */
static JSValue column(JSContext *ctx, sqlite3_stmt *st, int i) {
    switch (sqlite3_column_type(st, i)) {
    case SQLITE_INTEGER: {
        sqlite3_int64 v = sqlite3_column_int64(st, i);
        if (v >= -9007199254740991LL && v <= 9007199254740991LL) return JS_NewInt64(ctx, v);
        char s[24];
        snprintf(s, sizeof s, "%lld", (long long)v);
        return JS_NewString(ctx, s);
    }
    case SQLITE_FLOAT:
        return JS_NewFloat64(ctx, sqlite3_column_double(st, i));
    case SQLITE_TEXT: {
        const unsigned char *s = sqlite3_column_text(st, i);
        size_t n = (size_t)sqlite3_column_bytes(st, i);
        return s ? qjs_new_string_utf8(ctx, s, n) : JS_ThrowOutOfMemory(ctx);
    }
    case SQLITE_BLOB: {
        const void *p = sqlite3_column_blob(st, i);
        size_t n = (size_t)sqlite3_column_bytes(st, i);
        return qjs_new_uint8array_copy(ctx, p ? p : "", n);
    }
    default:
        return JS_NULL;
    }
}

/* opts.limit: 1 to SQL_ROWS_MAX. -1 with the error thrown. */
static int opt_limit(JSContext *ctx, JSValueConst opts) {
    if (!JS_IsObject(opts)) return SQL_ROWS_DEFAULT;
    JSValue v = JS_GetPropertyStr(ctx, opts, "limit");
    if (JS_IsException(v)) return -1;   /* a getter threw: its error stands */
    double d = SQL_ROWS_DEFAULT;
    int ok = JS_IsUndefined(v) ||
             (JS_IsNumber(v) && JS_ToFloat64(ctx, &d, v) == 0 && d >= 1 && d <= SQL_ROWS_MAX &&
              d == trunc(d));
    JS_FreeValue(ctx, v);
    if (ok) return (int)d;
    JS_ThrowRangeError(ctx, "db.query: limit is a whole number of rows from 1 to %d", SQL_ROWS_MAX);
    return -1;
}

/* The rows of a prepared, bound statement, as an array of objects keyed
 * by column name (a repeated name keeps the last value: alias it with AS). */
static JSValue collect_rows(JSContext *ctx, SqlDb *d, sqlite3_stmt *st, int limit) {
    const char *who = "db.query";
    int ncol = sqlite3_column_count(st);
    JSAtom *names = js_mallocz(ctx, sizeof(JSAtom) * (size_t)(ncol ? ncol : 1));
    if (!names) return JS_EXCEPTION;
    JSValue rows = JS_NewArray(ctx), err = JS_UNDEFINED;
    for (int c = 0; c < ncol && JS_IsUndefined(err); c++) {
        const char *n = sqlite3_column_name(st, c);
        names[c] = JS_NewAtom(ctx, n ? n : "?");
        if (names[c] == JS_ATOM_NULL) err = JS_EXCEPTION;
    }
    size_t bytes = 0;
    uint32_t count = 0;
    int rc = SQLITE_DONE;
    while (JS_IsUndefined(err) && !JS_IsException(rows) &&
           (rc = sqlite3_step(st)) == SQLITE_ROW) {
        if ((int)count == limit) {
            err = JS_ThrowRangeError(ctx, "%s: more than %d rows — add a LIMIT (or aggregate in"
                                     " SQL: count, sum, GROUP BY), or pass {limit: N} (at most %d)",
                                     who, limit, SQL_ROWS_MAX);
            break;
        }
        JSValue row = JS_NewObject(ctx);
        for (int c = 0; c < ncol && !JS_IsException(row); c++) {
            bytes += column_cost(st, c);
            if (bytes > SQL_RESULT_BYTES) {
                JS_ThrowRangeError(ctx, "%s: the rows come to more than %u MiB — select fewer"
                                   " or smaller columns, page with LIMIT and OFFSET, or"
                                   " aggregate in SQL", who, SQL_RESULT_BYTES >> 20);
                JS_FreeValue(ctx, row);
                row = JS_EXCEPTION;
                break;
            }
            JSValue v = column(ctx, st, c);
            if (JS_IsException(v) ||
                JS_DefinePropertyValue(ctx, row, names[c], v, JS_PROP_C_W_E) < 0) {
                JS_FreeValue(ctx, row);
                row = JS_EXCEPTION;
            }
        }
        if (JS_IsException(row)) { err = JS_EXCEPTION; break; }
        if (JS_DefinePropertyValueUint32(ctx, rows, count++, row, JS_PROP_C_W_E) < 0) {
            err = JS_EXCEPTION;
            break;
        }
    }
    if (JS_IsUndefined(err) && rc != SQLITE_DONE && rc != SQLITE_ROW)
        err = sql_error(ctx, d, who, sqlite3_extended_errcode(d->db));
    for (int c = 0; c < ncol; c++)
        if (names[c] != JS_ATOM_NULL) JS_FreeAtom(ctx, names[c]);
    js_free(ctx, names);
    if (!JS_IsUndefined(err)) { JS_FreeValue(ctx, rows); return JS_EXCEPTION; }
    return rows;
}

/* The statement text as UTF-8, length-checked. NULL with the error thrown. */
static const char *sql_text(JSContext *ctx, int argc, JSValueConst *argv, const char *sig,
                            size_t *len) {
    if (argc < 1 || !JS_IsString(argv[0])) {
        JS_ThrowTypeError(ctx, "%s: sql is a string", sig);
        return NULL;
    }
    const char *s = qjs_to_utf8(ctx, argv[0], len);
    if (s && *len > SQL_TEXT_MAX) {
        JS_FreeCString(ctx, s);
        JS_ThrowRangeError(ctx, "%s: the SQL is longer than %d KiB — pass data as parameters, not"
                           " in the text", sig, SQL_TEXT_MAX >> 10);
        return NULL;
    }
    return s;
}

static JSValue query_run(JSContext *ctx, SqlDb *d, int argc, JSValueConst *argv) {
    const char *who = "db.query";
    int limit = opt_limit(ctx, argc > 2 ? argv[2] : JS_UNDEFINED);
    if (limit < 0) return JS_EXCEPTION;
    size_t len = 0;
    const char *sql = sql_text(ctx, argc, argv, "db.query(sql, params?, {limit}?)", &len);
    if (!sql) return JS_EXCEPTION;
    const char *p = sql, *end = sql + len;
    sqlite3_stmt *st = NULL;
    JSValue ret = JS_EXCEPTION;
    if (prepare(ctx, d, who, &p, end, &st) == 0) {
        if (!st)
            JS_ThrowTypeError(ctx, "%s: there is no SQL statement in the text", who);
        else if (skip_blank(p, end) != end)
            JS_ThrowTypeError(ctx, "%s: expected a single statement; use db.exec() for"
                              " multi-statement SQL", who);
        else if (bind_all(ctx, st, argc > 1 ? argv[1] : JS_UNDEFINED, who) == 0)
            ret = collect_rows(ctx, d, st, limit);
    }
    sqlite3_finalize(st);
    JS_FreeCString(ctx, sql);
    return ret;
}

static JSValue int64_value(JSContext *ctx, sqlite3_int64 v) {
    if (v >= -9007199254740991LL && v <= 9007199254740991LL) return JS_NewInt64(ctx, v);
    char s[24];
    snprintf(s, sizeof s, "%lld", (long long)v);
    return JS_NewString(ctx, s);
}

/* Without params: every statement in the text, in order (one that fails
 * stops the rest; those before it stay done, as with sqlite3_exec). With
 * params: exactly one. Rows a statement returns are stepped past. */
static JSValue exec_run(JSContext *ctx, SqlDb *d, int argc, JSValueConst *argv) {
    const char *who = "db.exec";
    size_t len = 0;
    const char *sql = sql_text(ctx, argc, argv, "db.exec(sql, params?)", &len);
    if (!sql) return JS_EXCEPTION;
    JSValueConst params = argc > 1 ? argv[1] : JS_UNDEFINED;
    int has_params = !JS_IsUndefined(params) && !JS_IsNull(params);
    sqlite3_int64 before = sqlite3_total_changes64(d->db);
    const char *p = sql, *end = sql + len;
    int ran = 0, failed = 0;
    while (!failed) {
        sqlite3_stmt *st = NULL;
        if (prepare(ctx, d, who, &p, end, &st) != 0) { failed = 1; break; }
        if (!st) break;
        ran++;
        if (has_params && skip_blank(p, end) != end) {
            JS_ThrowTypeError(ctx, "%s: with params the SQL is one statement (without them it"
                              " may be several)", who);
            failed = 1;
        } else if (bind_all(ctx, st, params, who) != 0) {
            failed = 1;
        } else {
            int rc;
            while ((rc = sqlite3_step(st)) == SQLITE_ROW) {}
            if (rc != SQLITE_DONE) {
                sql_error(ctx, d, who, sqlite3_extended_errcode(d->db));
                failed = 1;
            }
        }
        sqlite3_finalize(st);
        if (has_params) break;
    }
    JS_FreeCString(ctx, sql);
    if (failed) return JS_EXCEPTION;
    if (!ran) return JS_ThrowTypeError(ctx, "%s: there is no SQL statement in the text", who);
    JSValue r = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, r, "changes", int64_value(ctx, sqlite3_total_changes64(d->db) - before));
    JS_SetPropertyStr(ctx, r, "lastInsertRowid", int64_value(ctx, sqlite3_last_insert_rowid(d->db)));
    return r;
}

/* The handle is busy for the whole call, whichever way it returns. */
static JSValue js_query(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    SqlDb *d = db_this(ctx, this_val, "db.query");
    if (!d) return JS_EXCEPTION;
    d->busy++;
    JSValue r = query_run(ctx, d, argc, argv);
    d->busy--;
    return r;
}

static JSValue js_exec(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    SqlDb *d = db_this(ctx, this_val, "db.exec");
    if (!d) return JS_EXCEPTION;
    d->busy++;
    JSValue r = exec_run(ctx, d, argc, argv);
    d->busy--;
    return r;
}

static JSValue js_close(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)argc; (void)argv;
    SqlDb *d = JS_GetOpaque(this_val, g_class);
    if (!d) return JS_ThrowTypeError(ctx, "db.close: call it on a database");
    if (d->busy) {
        throw_busy(ctx, "db.close");
        return JS_EXCEPTION;
    }
    db_close(d);
    return JS_UNDEFINED;
}

void qjs_sqlite_register(JSContext *ctx) {
    JSRuntime *rt = JS_GetRuntime(ctx);
    if (!g_class) JS_NewClassID(&g_class);
    if (!JS_IsRegisteredClass(rt, g_class)) {
        JSClassDef def = { .class_name = "Db", .finalizer = db_finalizer };
        JS_NewClass(rt, g_class, &def);
    }
    JSValue proto = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, proto, "query", JS_NewCFunction(ctx, js_query, "query", 3));
    JS_SetPropertyStr(ctx, proto, "exec", JS_NewCFunction(ctx, js_exec, "exec", 2));
    JS_SetPropertyStr(ctx, proto, "close", JS_NewCFunction(ctx, js_close, "close", 0));
    JS_SetClassProto(ctx, g_class, JS_DupValue(ctx, proto));
    JSValue g = JS_GetGlobalObject(ctx);
    JS_SetPropertyStr(ctx, g, "sqlite", JS_NewCFunction(ctx, js_sqlite, "sqlite", 2));
    /* the prelude adds db.transaction and the teaching errors, then drops it */
    JS_SetPropertyStr(ctx, g, "__sqlite_proto", proto);
    JS_FreeValue(ctx, g);
}
