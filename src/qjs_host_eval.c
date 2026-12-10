/* Host C functions for in-process qjs eval (the EXEC_JS --run-tool broker child).
 * Registered into the QuickJS context as globals: http_request, fs.*, console.log, print. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "qjs_helpers.h"
#include "qjs_fs.h"
#include "qjs_http.h"
#include "qjs_bytes.h"
#include "qjs_crypto.h"
#include "qjs_llm.h"
#include "qjs_xml.h"
#include "fs_ops.h"
#include "qjs_html.h"
#include "qjs_load.h"
#include "qjs_sqlite.h"
#include "tool_js.h"
#include "sandbox.h"
#include "buf.h"
#include "templates.h"
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* ── Dual-mode return: tuple or callback ───────────────────────── */
/* If cb is a function, invoke cb(err, result) Node-style and return
 * undefined; otherwise return the result, or throw. A failure names the call
 * and the path — a script probes several paths per call — and keeps "the
 * sandbox refused it" (FS_EDENIED, from sandbox_path_check) apart from what
 * the OS said. The refusal is decided on the path alone, so it says nothing
 * about whether a path outside exists. err is 0 or an fs_ops code (fs_ops.h:
 * -errno or FS_E*). */
static JSValue fs_return(JSContext *ctx, JSValueConst cb, JSValue result, int err,
                         const char *fn, const char *path, int write) {
    char msg[384] = "";
    if (err)
        snprintf(msg, sizeof msg, "%s('%.200s'): %s", fn, path ? path : "",
                 fs_strerror(err, write));
    if (JS_IsFunction(ctx, cb)) {
        JSValue args[2];
        args[0] = err ? JS_NewString(ctx, msg) : JS_NULL;
        args[1] = err ? JS_NULL : result;
        JSValue ret = JS_Call(ctx, cb, JS_UNDEFINED, 2, args);
        JS_FreeValue(ctx, args[0]);
        JS_FreeValue(ctx, result);   /* JS_Call borrows args: ours to free either way */
        if (JS_IsException(ret)) {
            JSValue ex = JS_GetException(ctx);
            JS_FreeValue(ctx, ex);
        }
        JS_FreeValue(ctx, ret);
        return JS_UNDEFINED;
    }
    /* Direct mode: return value on success, throw on error */
    if (err) {
        JS_FreeValue(ctx, result);
        return JS_ThrowTypeError(ctx, "%s", msg);
    }
    return result;
}

/* Detect callback: last arg if it's a function */
static JSValueConst fs_get_cb(JSContext *ctx, int argc, JSValueConst *argv, int cb_pos) {
    if (argc > cb_pos && JS_IsFunction(ctx, argv[cb_pos]))
        return argv[cb_pos];
    return JS_UNDEFINED;
}

/* ── fs.readFile(path[, opts][, cb]) and fs.eachLine ─────────────── */

/* A ranged read returns at most this many lines and bytes; no line, in a
 * ranged read or fs.eachLine, may be longer than the byte limit. */
#define FS_RANGE_MAX_LINES 2000
#define FS_LINE_MAX_BYTES  (1024 * 1024)

/* The most a whole-file read may hold: 2 MiB, or a quarter of the heap when
 * that is less (the string, and whatever the script makes of it, must fit
 * beside each other), and never below 512 KiB. */
static size_t fs_read_cap(JSContext *ctx) {
    QjsRuntime *q = JS_GetRuntimeOpaque(JS_GetRuntime(ctx));
    size_t cap = 2u << 20;
    if (q && q->memory_limit && q->memory_limit / 4 < cap) cap = q->memory_limit / 4;
    return cap < (512u << 10) ? 512u << 10 : cap;
}

/* The over-cap refusal: how big the file is, what the cap is, and what
 * reads a file that size. */
static JSValue fs_throw_too_big(JSContext *ctx, const char *path, int fd, int parse) {
    struct stat st;
    QjsRuntime *q = JS_GetRuntimeOpaque(JS_GetRuntime(ctx));
    char size[48] = "more than the cap";
    if (fstat(fd, &st) == 0 && (size_t)st.st_size > fs_read_cap(ctx))
        snprintf(size, sizeof size, "%lld bytes", (long long)st.st_size);
    return JS_ThrowRangeError(ctx, "fs.readFile('%.200s'): too large to %s whole"
        " (%s; a whole read holds at most %zu KiB with this %zu MB heap) — %s",
        path, parse ? "parse" : "read", size, fs_read_cap(ctx) >> 10,
        q && q->memory_limit ? q->memory_limit >> 20 : 0,
        parse ? "keep less of it in the file (one record per line can be read"
                " with fs.eachLine and parsed line by line)"
              : "read it in parts with fs.readFile(path, {lines:[from, to]}) or"
                " fs.eachLine(path, fn)");
}

/* opts.lines = [from, to]: whole line numbers, 1 <= from <= to. 0, or -1
 * with a TypeError thrown. */
static int fs_opt_lines(JSContext *ctx, JSValueConst v, int64_t *from, int64_t *to) {
    int64_t n[2] = {0, 0}, len = 0;
    int ok = JS_IsArray(ctx, v) > 0;
    if (ok) {
        JSValue l = JS_GetPropertyStr(ctx, v, "length");
        ok = JS_ToInt64(ctx, &len, l) == 0 && len == 2;
        JS_FreeValue(ctx, l);
    }
    for (int i = 0; ok && i < 2; i++) {
        JSValue x = JS_GetPropertyUint32(ctx, v, (uint32_t)i);
        double d = 0;
        ok = JS_IsNumber(x) && JS_ToFloat64(ctx, &d, x) == 0 && d >= 1 && d <= 9e15 &&
             d == (double)(int64_t)d;
        n[i] = (int64_t)d;
        JS_FreeValue(ctx, x);
    }
    if (!ok || n[0] > n[1]) {
        JS_ThrowTypeError(ctx, "fs.readFile: lines must be [from, to], line numbers"
                          " counted from 1 with from <= to");
        return -1;
    }
    *from = n[0];
    *to = n[1];
    return 0;
}

/* Lines from..to of an open file, as they are in it (newlines included),
 * streamed: nothing before `from` is held. Past the end it is "". */
static JSValue fs_read_lines(JSContext *ctx, const char *path, int fd,
                             int64_t from, int64_t to) {
    if (to - from + 1 > FS_RANGE_MAX_LINES)
        return JS_ThrowRangeError(ctx, "fs.readFile('%.200s'): lines [%lld, %lld] is %lld"
            " lines; a ranged read takes at most %d — read in steps, or go through the"
            " file once with fs.eachLine(path, fn)", path, (long long)from, (long long)to,
            (long long)(to - from + 1), FS_RANGE_MAX_LINES);
    FsLines *L = fs_lines_open(fd, FS_LINE_MAX_BYTES);
    if (!L) return JS_ThrowOutOfMemory(ctx);
    Buf out = {0};
    unsigned seen = 0;
    int rc = 0, timed_out = 0;
    while ((int64_t)L->lineno < to) {
        const char *s;
        size_t n;
        int keep = (int64_t)L->lineno + 1 >= from;
        rc = fs_lines_next(L, keep, &s, &n);
        if (L->chunks != seen && (seen = L->chunks, qjs_past_deadline(ctx))) { timed_out = 1; break; }
        if (rc <= 0) break;
        if (keep) buf_append(&out, s, n);
        if (out.len > FS_LINE_MAX_BYTES) { rc = FS_ETOOBIG; break; }
    }
    size_t at = L->lineno;
    fs_lines_close(L);
    if (timed_out || rc < 0) buf_free(&out);
    if (timed_out) return qjs_throw_timeout(ctx, "fs.readFile");
    if (rc == FS_ELONG)
        return JS_ThrowRangeError(ctx, "fs.readFile('%.200s'): line %zu is past %d KiB;"
            " no read returns a line that long", path, at, FS_LINE_MAX_BYTES >> 10);
    if (rc == FS_ETOOBIG)
        return JS_ThrowRangeError(ctx, "fs.readFile('%.200s'): lines %lld to %zu are past"
            " %d KiB together — read fewer at a time", path, (long long)from, at,
            FS_LINE_MAX_BYTES >> 10);
    if (rc < 0) return fs_return(ctx, JS_UNDEFINED, JS_NULL, rc, "fs.readFile", path, 0);
    if (out.oom) { buf_free(&out); return JS_ThrowOutOfMemory(ctx); }
    JSValue v = JS_NewStringLen(ctx, out.data ? out.data : "", out.len);
    buf_free(&out);
    return v;
}

/* The options of a byte read: bytes:true, then offset and length (whole
 * numbers; -1 for length when absent). 1 for a byte read, 0 for text, -1
 * with the error thrown. */
static int fs_opt_bytes(JSContext *ctx, JSValueConst opts, int64_t *offset, int64_t *length) {
    static const char *const keys[2] = { "offset", "length" };
    int64_t *dst[2] = { offset, length };
    JSValue b = JS_GetPropertyStr(ctx, opts, "bytes");
    int bytes = JS_IsBool(b) ? JS_VALUE_GET_BOOL(b) : -1;
    if (JS_IsUndefined(b)) bytes = 0;
    JS_FreeValue(ctx, b);
    if (bytes < 0) {
        JS_ThrowTypeError(ctx, "fs.readFile: bytes must be true or false");
        return -1;
    }
    *offset = 0;
    *length = -1;
    for (int i = 0; i < 2; i++) {
        JSValue v = JS_GetPropertyStr(ctx, opts, keys[i]);
        if (JS_IsUndefined(v)) continue;
        double d = 0;
        int num = JS_IsNumber(v) && JS_ToFloat64(ctx, &d, v) == 0 && d == (double)(int64_t)d &&
                  d <= 9e15;
        JS_FreeValue(ctx, v);
        if (!bytes) {
            JS_ThrowTypeError(ctx, "fs.readFile: %s goes with bytes:true (a text read takes"
                              " lines:[from, to])", keys[i]);
            return -1;
        }
        if (!num || d < 0) {
            if (num) JS_ThrowRangeError(ctx, "fs.readFile: %s must be 0 or more", keys[i]);
            else JS_ThrowTypeError(ctx, "fs.readFile: %s must be a whole number of bytes", keys[i]);
            return -1;
        }
        *dst[i] = (int64_t)d;
    }
    return bytes;
}

/* Node's encodings name what {bytes:true} and the Uint8Array methods do;
 * none of them may quietly come back as UTF-8 text. 0, or -1 thrown. */
static int fs_check_encoding(JSContext *ctx, JSValueConst v) {
    if (JS_IsUndefined(v) || JS_IsNull(v)) return 0;
    const char *e = JS_IsString(v) ? JS_ToCString(ctx, v) : NULL;
    int ok = e && (!strcasecmp(e, "utf8") || !strcasecmp(e, "utf-8"));
    if (!ok)
        JS_ThrowTypeError(ctx, "fs.readFile: encoding '%.40s' is not supported — text is"
                          " UTF-8; {bytes:true} returns a Uint8Array (then .toBase64() or"
                          " .toHex())", e ? e : "?");
    if (e) JS_FreeCString(ctx, e);
    return ok ? 0 : -1;
}

/* The byte read's refusal past the cap: name the slice that does fit. */
static JSValue fs_throw_bytes_too_big(JSContext *ctx, const char *path, const struct stat *st,
                                      size_t cap) {
    char size[48] = "more than the cap";
    if ((size_t)st->st_size > cap) snprintf(size, sizeof size, "%lld bytes", (long long)st->st_size);
    return JS_ThrowRangeError(ctx, "fs.readFile('%.200s'): too large to read whole as bytes"
        " (%s; a byte read holds at most %zu KiB with this heap) — read a slice with"
        " {bytes:true, offset, length}; crypto.hashFile(alg, path) hashes it and"
        " http_request(url, {body_file: path}) sends it without reading it in", path, size,
        cap >> 10);
}

/* A byte read holds at most what a text read does, or, when the script
 * names a length, up to 4 MiB or half the heap: it asked for that much. */
static size_t fs_bytes_cap(JSContext *ctx, int64_t length) {
    if (length < 0) return fs_read_cap(ctx);
    QjsRuntime *q = JS_GetRuntimeOpaque(JS_GetRuntime(ctx));
    size_t cap = 4u << 20;
    if (q && q->memory_limit && q->memory_limit / 2 < cap) cap = q->memory_limit / 2;
    return cap;
}

static JSValue fs_read_file_bytes(JSContext *ctx, JSValueConst cb, const char *path,
                                  int64_t offset, int64_t length) {
    struct stat st;
    int fd = fs_open_read(path, &st);
    if (fd < 0) return fs_return(ctx, cb, JS_NULL, fd, "fs.readFile", path, 0);
    size_t cap = fs_bytes_cap(ctx, length);
    JSValue v = JS_UNDEFINED;
    int rc = qjs_read_bytes(ctx, fd, &st, offset, length, cap, &v);
    close(fd);
    if (rc == FS_ETOOBIG) return fs_throw_bytes_too_big(ctx, path, &st, cap);
    if (rc == -ETIME) return qjs_throw_timeout(ctx, "fs.readFile");
    if (rc == -ENOMEM) return JS_EXCEPTION;
    return fs_return(ctx, cb, rc ? JS_NULL : v, rc, "fs.readFile", path, 0);
}

static JSValue js_fs_readFile(JSContext *ctx, JSValueConst this_val,
                              int argc, JSValueConst *argv) {
    (void)this_val;
    if (argc < 1) return JS_ThrowTypeError(ctx, "fs.readFile: path required");
    /* (path, cb), (path, opts|encoding, cb) or no callback at all */
    int cb_at = argc > 1 && JS_IsFunction(ctx, argv[1]) ? 1 : 2;
    JSValueConst cb = fs_get_cb(ctx, argc, argv, cb_at);
    JSValueConst opts = cb_at == 2 && argc > 1 && JS_IsObject(argv[1]) ? argv[1] : JS_UNDEFINED;
    if (cb_at == 2 && argc > 1 && JS_IsString(argv[1]) && fs_check_encoding(ctx, argv[1]))
        return JS_EXCEPTION;
    int64_t from = 0, to = 0, offset = 0, length = -1;
    int parse = 0, bytes = 0;
    if (JS_IsObject(opts)) {
        JSValue lv = JS_GetPropertyStr(ctx, opts, "lines");
        int bad = !JS_IsUndefined(lv) && fs_opt_lines(ctx, lv, &from, &to) != 0;
        JS_FreeValue(ctx, lv);
        if (bad || (parse = qjs_opt_parse_json(ctx, opts, "fs.readFile")) < 0 ||
            (bytes = fs_opt_bytes(ctx, opts, &offset, &length)) < 0)
            return JS_EXCEPTION;
        JSValue ev = JS_GetPropertyStr(ctx, opts, "encoding");
        bad = fs_check_encoding(ctx, ev);
        JS_FreeValue(ctx, ev);
        if (bad) return JS_EXCEPTION;
        if (parse && from)
            return JS_ThrowTypeError(ctx, "fs.readFile: parse:'json' reads the whole file,"
                                     " so it cannot be combined with lines");
        if (bytes && (parse || from))
            return JS_ThrowTypeError(ctx, "fs.readFile: bytes:true returns a Uint8Array, so it"
                                     " cannot be combined with %s", parse ? "parse" : "lines");
    }
    const char *path = JS_ToCString(ctx, argv[0]);
    if (!path) return JS_ThrowTypeError(ctx, "fs.readFile: path must be a string");
    if (bytes) {
        JSValue ret = fs_read_file_bytes(ctx, cb, path, offset, length);
        JS_FreeCString(ctx, path);
        return ret;
    }

    struct stat st;
    char *buf = NULL;
    size_t len = 0;
    int fd = fs_open_read(path, &st), e = fd < 0 ? fd : 0;
    if (!e && from) {
        JSValue v = fs_read_lines(ctx, path, fd, from, to);
        close(fd);
        JSValue ret = JS_IsException(v) ? v : fs_return(ctx, cb, v, 0, "fs.readFile", path, 0);
        JS_FreeCString(ctx, path);
        return ret;
    }
    if (!e) e = fs_read_all(fd, fs_read_cap(ctx), &buf, &len);
    if (e == FS_ETOOBIG) {
        /* not a callback's err: a cap the script must change course for */
        JSValue ex = fs_throw_too_big(ctx, path, fd, parse);
        close(fd);
        JS_FreeCString(ctx, path);
        return ex;
    }
    if (fd >= 0) close(fd);
    JSValue content = JS_NULL;
    if (!e && parse) {
        char who[256];
        snprintf(who, sizeof who, "fs.readFile('%.200s')", path);
        content = qjs_parse_json_bytes(ctx, buf, len, who);
    } else if (!e) {
        content = JS_NewStringLen(ctx, buf, len);
    }
    free(buf);
    if (JS_IsException(content)) { JS_FreeCString(ctx, path); return content; }
    JSValue ret = fs_return(ctx, cb, content, e, "fs.readFile", path, 0);
    JS_FreeCString(ctx, path);
    return ret;
}

/* fs.eachLine(path, fn[, {from}]): fn(line, n) for each line from `from`
 * (default 1), without "\n" or "\r\n"; returning exactly false stops it.
 * Returns how many lines fn saw. One line at a time on the heap, whatever
 * the file's size. It takes no Node callback: fn is the second argument,
 * and failures throw. */
static JSValue js_fs_eachLine(JSContext *ctx, JSValueConst this_val,
                              int argc, JSValueConst *argv) {
    (void)this_val;
    if (argc < 2 || !JS_IsFunction(ctx, argv[1]))
        return JS_ThrowTypeError(ctx, "fs.eachLine(path, fn[, {from}]): fn must be a"
                                 " function; it is called as fn(line, n)");
    int64_t from = 1;
    if (argc > 2 && !JS_IsUndefined(argv[2]) && !JS_IsNull(argv[2])) {
        JSValue f = JS_IsObject(argv[2]) && !JS_IsFunction(ctx, argv[2])
            ? JS_GetPropertyStr(ctx, argv[2], "from") : JS_NULL;
        double d = 1;
        int ok = JS_IsUndefined(f) ||
                 (JS_IsNumber(f) && JS_ToFloat64(ctx, &d, f) == 0 && d >= 1 &&
                  d <= 9e15 && d == (double)(int64_t)d);
        JS_FreeValue(ctx, f);
        if (!ok)
            return JS_ThrowTypeError(ctx, "fs.eachLine: the third argument is options"
                                     " {from: a line number counted from 1}");
        from = (int64_t)d;
    }
    const char *path = JS_ToCString(ctx, argv[0]);
    if (!path) return JS_ThrowTypeError(ctx, "fs.eachLine: path must be a string");
    struct stat st;
    int fd = fs_open_read(path, &st);
    if (fd < 0) {
        JSValue ex = fs_return(ctx, JS_UNDEFINED, JS_NULL, fd, "fs.eachLine", path, 0);
        JS_FreeCString(ctx, path);
        return ex;
    }
    FsLines *L = fs_lines_open(fd, FS_LINE_MAX_BYTES);
    JSValue ret = L ? JS_UNDEFINED : JS_ThrowOutOfMemory(ctx);
    int64_t seen_lines = 0;
    unsigned seen = 0;
    while (L) {
        const char *s;
        size_t n;
        int keep = (int64_t)L->lineno + 1 >= from;
        int rc = fs_lines_next(L, keep, &s, &n);
        if (L->chunks != seen && (seen = L->chunks, qjs_past_deadline(ctx))) {
            ret = qjs_throw_timeout(ctx, "fs.eachLine");
            break;
        }
        if (rc == 0) break;
        if (rc == FS_ELONG) {
            ret = JS_ThrowRangeError(ctx, "fs.eachLine('%.200s'): line %zu is past %d KiB",
                                     path, L->lineno, FS_LINE_MAX_BYTES >> 10);
            break;
        }
        if (rc < 0) {
            ret = fs_return(ctx, JS_UNDEFINED, JS_NULL, rc, "fs.eachLine", path, 0);
            break;
        }
        if (!keep) continue;
        if (n && s[n - 1] == '\n') n--;
        if (n && s[n - 1] == '\r') n--;
        JSValue args[2] = { JS_NewStringLen(ctx, s, n), JS_NewInt64(ctx, (int64_t)L->lineno) };
        JSValue r = JS_IsException(args[0]) ? JS_EXCEPTION
                  : JS_Call(ctx, argv[1], JS_UNDEFINED, 2, args);
        JS_FreeValue(ctx, args[0]);
        JS_FreeValue(ctx, args[1]);
        if (JS_IsException(r)) { ret = JS_EXCEPTION; break; }
        seen_lines++;
        int stop = JS_VALUE_GET_TAG(r) == JS_TAG_BOOL && !JS_VALUE_GET_BOOL(r);
        JS_FreeValue(ctx, r);
        if (stop) break;
    }
    fs_lines_close(L);
    close(fd);
    JS_FreeCString(ctx, path);
    return JS_IsException(ret) ? ret : JS_NewInt64(ctx, seen_lines);
}

/* ── fs.writeFile(path, content[, cb]) ──────────────────────────── */

static JSValue js_fs_writeFile(JSContext *ctx, JSValueConst this_val,
                               int argc, JSValueConst *argv) {
    (void)this_val;
    if (argc < 2) return JS_ThrowTypeError(ctx, "fs.writeFile: path and content required");
    const char *path = JS_ToCString(ctx, argv[0]);
    if (!path) return JS_ThrowTypeError(ctx, "fs.writeFile: path must be a string");
    JSValueConst cb = fs_get_cb(ctx, argc, argv, 2);

    QjsFsData d;
    if (qjs_fs_data(ctx, argv[1], "fs.writeFile", path, &d) != 0) {
        JS_FreeCString(ctx, path);
        return JS_EXCEPTION;
    }

    /* Through a temporary: stopped partway (an error, the call's deadline
     * killing this process), the old file is still whole. */
    int touched = 0;
    size_t clen = d.n;
    int err = fs_write_file(path, d.p, d.n, &touched);
    qjs_fs_data_free(ctx, &d);
    if (err && touched) {
        JSValue ex = JS_ThrowTypeError(ctx, "fs.writeFile('%.200s'): %s while copying"
                                       " into it; the file may be incomplete", path,
                                       fs_strerror(err, 1));
        JS_FreeCString(ctx, path);
        return ex;
    }
    JSValue ret = fs_return(ctx, cb, JS_NewInt64(ctx, (int64_t)clen), err,
                            "fs.writeFile", path, 1);
    JS_FreeCString(ctx, path);
    return ret;
}

/* ── fs.readdir(path[, cb]) ─────────────────────────────────────── */

/* A listing of more is refused rather than built: fs.find takes a glob and
 * a limit. */
#define FS_READDIR_MAX 5000

static const char *dtype_str(unsigned char d_type) {
    switch (d_type) {
    case DT_DIR: return "dir";
    case DT_LNK: return "link";
    case DT_REG: return "file";
    default:     return "file";
    }
}

static JSValue js_fs_readDir(JSContext *ctx, JSValueConst this_val,
                             int argc, JSValueConst *argv) {
    (void)this_val;
    if (argc < 1) return JS_ThrowTypeError(ctx, "fs.readdir: path required");
    const char *path = JS_ToCString(ctx, argv[0]);
    if (!path) return JS_ThrowTypeError(ctx, "fs.readdir: path must be a string");
    JSValueConst cb = fs_get_cb(ctx, argc, argv, 1);

    int e = sandbox_path_check(path, 0) != 0 ? FS_EDENIED : 0;
    DIR *d = e ? NULL : opendir(path);
    if (!d) {
        JSValue ret = fs_return(ctx, cb, JS_NULL, e ? e : -errno, "fs.readdir", path, 0);
        JS_FreeCString(ctx, path);
        return ret;
    }

    JSValue entries = JS_NewArray(ctx);
    struct dirent *ent;
    uint32_t idx = 0;
    while ((ent = readdir(d)) != NULL) {
        if (ent->d_name[0] == '.' &&
            (ent->d_name[1] == '\0' || (ent->d_name[1] == '.' && ent->d_name[2] == '\0')))
            continue;
        if (idx == FS_READDIR_MAX) {
            /* not a callback's err: a cap the script must change course for */
            closedir(d);
            JS_FreeValue(ctx, entries);
            JSValue ex = JS_ThrowRangeError(ctx, "fs.readdir('%.200s'): more than %d entries"
                " — list it in parts with fs.find(path, {maxDepth: 0, glob, limit})", path,
                FS_READDIR_MAX);
            JS_FreeCString(ctx, path);
            return ex;
        }
        JSValue obj = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, obj, "name", JS_NewString(ctx, ent->d_name));
        JS_SetPropertyStr(ctx, obj, "type", JS_NewString(ctx, dtype_str(ent->d_type)));
        JS_SetPropertyUint32(ctx, entries, idx++, obj);
    }
    closedir(d);
    JS_FreeCString(ctx, path);
    return fs_return(ctx, cb, entries, 0, NULL, NULL, 0);
}

/* ── fs.stat / fs.lstat shared implementation ──────────────────── */

static JSValue js_fs_stat_impl(JSContext *ctx, int argc, JSValueConst *argv,
                               int use_lstat) {
    const char *fn = use_lstat ? "fs.lstat" : "fs.stat";
    if (argc < 1) return JS_ThrowTypeError(ctx, "%s: path required", fn);
    const char *path = JS_ToCString(ctx, argv[0]);
    if (!path) return JS_ThrowTypeError(ctx, "%s: path must be a string", fn);
    JSValueConst cb = fs_get_cb(ctx, argc, argv, 1);

    struct stat st;
    int e = sandbox_path_check(path, 0) != 0 ? FS_EDENIED : 0;
    if (!e && (use_lstat ? lstat(path, &st) : stat(path, &st)) != 0) e = -errno;
    if (e) {
        JSValue ret = fs_return(ctx, cb, JS_NULL, e, fn, path, 0);
        JS_FreeCString(ctx, path);
        return ret;
    }
    JS_FreeCString(ctx, path);

    JSValue obj = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, obj, "size", JS_NewFloat64(ctx, (double)st.st_size));
    JS_SetPropertyStr(ctx, obj, "mode", JS_NewInt32(ctx, (int32_t)st.st_mode));
    JS_SetPropertyStr(ctx, obj, "mtime", JS_NewFloat64(ctx, (double)st.st_mtime));
    JS_SetPropertyStr(ctx, obj, "isDir", JS_NewBool(ctx, S_ISDIR(st.st_mode)));
    JS_SetPropertyStr(ctx, obj, "isLink", JS_NewBool(ctx, S_ISLNK(st.st_mode)));

    return fs_return(ctx, cb, obj, 0, NULL, NULL, 0);
}

static JSValue js_fs_stat(JSContext *ctx, JSValueConst this_val,
                          int argc, JSValueConst *argv) {
    (void)this_val;
    return js_fs_stat_impl(ctx, argc, argv, 0);
}

static JSValue js_fs_lstat(JSContext *ctx, JSValueConst this_val,
                           int argc, JSValueConst *argv) {
    (void)this_val;
    return js_fs_stat_impl(ctx, argc, argv, 1);
}

/* ── fs.cwd() ──────────────────────────────────────────────────── */

static JSValue js_fs_cwd(JSContext *ctx, JSValueConst this_val,
                         int argc, JSValueConst *argv) {
    (void)this_val; (void)argc; (void)argv;
    char buf[4096];
    if (!getcwd(buf, sizeof(buf)))
        return fs_return(ctx, JS_UNDEFINED, JS_NULL, -errno, "fs.cwd", "", 0);
    return JS_NewString(ctx, buf);
}

/* ── sleep(ms) ─────────────────────────────────────────────────────
 * Blocks the script, as everything here does. A wait that would pass the
 * call's deadline is refused before it starts: sleeping into the kill would
 * lose what the script has done, and the error says what is left. */
static JSValue js_sleep(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    double ms = -1;
    if (argc < 1 || !JS_IsNumber(argv[0]) || JS_ToFloat64(ctx, &ms, argv[0]) != 0 ||
        !(ms >= 0) || ms > 9e15)
        return JS_ThrowTypeError(ctx, "sleep(ms): ms is a number of milliseconds, 0 or more");
    QjsRuntime *q = JS_GetRuntimeOpaque(JS_GetRuntime(ctx));
    if (q && q->deadline_ms != QJS_NO_DEADLINE) {
        int64_t left = q->deadline_ms - qjs_now_ms();
        if (ms > (double)left)
            return JS_ThrowRangeError(ctx, "sleep(%.0f): only %lld ms are left before this"
                                      " call's timeout — sleep less, or pass js_eval a longer"
                                      " timeout", ms, (long long)(left < 0 ? 0 : left));
    }
    int64_t w = (int64_t)ms;
    struct timespec ts = { (time_t)(w / 1000), (long)(w % 1000) * 1000000L };
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {}
    return JS_UNDEFINED;
}

/* ── Rendering a value for the reader (result and console.log) ─── */

/* What the model reads for a value: a string as it is, an object or array
 * as compact JSON. JSON has no form for some objects, and its answer would
 * mislead — an Error, a Map or a RegExp all serialize to {} — so those keep
 * their own string form ("TypeError: msg", "[object Map]", "/re/g"), as do
 * functions and typed arrays ("65,66,255" beats {"0":65,...} at any length).
 * A structure JSON refuses (cyclic, a BigInt inside) falls back to the
 * string form plus JSON's reason, rather than losing the value or failing
 * the call. NULL when even that fails (a
 * Symbol); the exception is cleared either way. */
static char *qjs_render(JSContext *ctx, JSValueConst v) {
    JSValue str = JS_UNDEFINED;
    char why[160] = "";
    if (JS_IsObject(v) && !JS_IsFunction(ctx, v) && !JS_IsError(ctx, v)) {
        size_t off, len, bpe;
        JSValue ta = JS_GetTypedArrayBuffer(ctx, v, &off, &len, &bpe);
        if (JS_IsException(ta)) {
            JS_FreeValue(ctx, JS_GetException(ctx));
            str = JS_JSONStringify(ctx, v, JS_UNDEFINED, JS_UNDEFINED);
            if (JS_IsException(str)) {
                JSValue ex = JS_GetException(ctx);
                const char *m = JS_ToCString(ctx, ex);
                snprintf(why, sizeof why, " (not shown as JSON: %s)",
                         m ? m : "not serializable");
                if (m) JS_FreeCString(ctx, m); else JS_FreeValue(ctx, JS_GetException(ctx));
                JS_FreeValue(ctx, ex);
                str = JS_UNDEFINED;
            }
        }
        JS_FreeValue(ctx, ta);
    }
    const char *s = JS_IsString(str) ? JS_ToCString(ctx, str) : NULL;
    if (s && strcmp(s, "{}") == 0) {
        const char *own = JS_ToCString(ctx, v);
        if (own && strcmp(own, "[object Object]") != 0) {
            JS_FreeCString(ctx, s);
            s = own;
        } else if (own) {
            JS_FreeCString(ctx, own);
        } else {
            JS_FreeValue(ctx, JS_GetException(ctx));
        }
    }
    JS_FreeValue(ctx, str);
    if (!s) s = JS_ToCString(ctx, v);
    if (!s) { JS_FreeValue(ctx, JS_GetException(ctx)); return NULL; }
    char *out = NULL;
    if (asprintf(&out, "%s%s", s, why) < 0) out = NULL;
    JS_FreeCString(ctx, s);
    return out;
}

/* ── console.log / print ───────────────────────────────────────── */

static JSValue js_console_log(JSContext *ctx, JSValueConst this_val,
                              int argc, JSValueConst *argv) {
    (void)this_val;
    /* Append to __console_buf global (prelude creates it) */
    JSValue global = JS_GetGlobalObject(ctx);
    JSValue buf_arr = JS_GetPropertyStr(ctx, global, "__console_buf");

    /* Build the line: render each arg as the result would be, join with space */
    JSValue parts = JS_NewArray(ctx);
    for (int i = 0; i < argc; i++) {
        char *s = qjs_render(ctx, argv[i]);
        if (s) {
            JS_SetPropertyUint32(ctx, parts, (uint32_t)i, JS_NewString(ctx, s));
            free(s);
        }
    }
    /* Join parts with space via JS */
    JSValue join_fn = JS_GetPropertyStr(ctx, parts, "join");
    JSValue space = JS_NewString(ctx, " ");
    JSValue line = JS_Call(ctx, join_fn, parts, 1, &space);
    JS_FreeValue(ctx, space);
    JS_FreeValue(ctx, join_fn);
    JS_FreeValue(ctx, parts);

    /* Push to __console_buf */
    JSValue push_fn = JS_GetPropertyStr(ctx, buf_arr, "push");
    JS_Call(ctx, push_fn, buf_arr, 1, &line);
    JS_FreeValue(ctx, push_fn);
    JS_FreeValue(ctx, line);
    JS_FreeValue(ctx, buf_arr);
    JS_FreeValue(ctx, global);
    return JS_UNDEFINED;
}

/* ── getConfig(key) — the owning extension's settings ───────────── */

/* Twin of channel.getConfig (qjs_host_channel.c): string on hit, null on miss.
 * The channel runner can query the DB; this context cannot, so the object was
 * resolved parent-side and arrives as JSON. It closes over func_data[0] rather
 * than living on a global so extension code can't rewrite its own config. */
static JSValue js_tool_get_config(JSContext *ctx, JSValueConst this_val,
                                  int argc, JSValueConst *argv,
                                  int magic, JSValue *func_data) {
    (void)this_val; (void)magic;
    if (argc < 1) return JS_ThrowTypeError(ctx, "getConfig(key)");
    const char *key = JS_ToCString(ctx, argv[0]);
    if (!key) return JS_NULL;
    JSValue v = JS_GetPropertyStr(ctx, func_data[0], key);
    JS_FreeCString(ctx, key);
    if (JS_IsException(v)) {
        JS_FreeValue(ctx, JS_GetException(ctx));
        return JS_NULL;
    }
    if (JS_IsUndefined(v)) { JS_FreeValue(ctx, v); return JS_NULL; }
    return v;
}

/* ── Registration entry point ──────────────────────────────────── */

void qjs_register_eval_host_functions(JSContext *ctx, const char *config_json) {
    JSValue global = JS_GetGlobalObject(ctx);

    /* getConfig — always bound (an empty object for js_eval and for extensions
     * with no config) so handlers never trip over a ReferenceError. */
    JSValue cfg = (config_json && config_json[0])
        ? JS_ParseJSON(ctx, config_json, strlen(config_json), "<config>")
        : JS_NewObject(ctx);
    if (JS_IsException(cfg) || !JS_IsObject(cfg)) {
        JS_FreeValue(ctx, cfg);
        /* Drop the pending parse error — it must not surface as the handler's
         * own exception on the next eval. */
        JS_FreeValue(ctx, JS_GetException(ctx));
        cfg = JS_NewObject(ctx);
    }
    JS_SetPropertyStr(ctx, global, "getConfig",
        JS_NewCFunctionData(ctx, js_tool_get_config, 1, 0, 1, &cfg));
    JS_FreeValue(ctx, cfg);   /* JS_NewCFunctionData dups its data */

    JS_SetPropertyStr(ctx, global, "sleep", JS_NewCFunction(ctx, js_sleep, "sleep", 1));

    qjs_http_register(ctx);   /* http_request: src/qjs_http.c */

    /* LLM() — client for the parent's bridge socket; throws "not available"
     * when the call carried no CCLAW_LLM_SOCK. */
    qjs_register_llm(ctx);

    /* fs object — both Node callback style and Sync style point to same impl */
    JSValue fs = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, fs, "readFile", JS_NewCFunction(ctx, js_fs_readFile, "readFile", 2));
    JS_SetPropertyStr(ctx, fs, "readFileSync", JS_NewCFunction(ctx, js_fs_readFile, "readFileSync", 1));
    JS_SetPropertyStr(ctx, fs, "eachLine", JS_NewCFunction(ctx, js_fs_eachLine, "eachLine", 3));
    JS_SetPropertyStr(ctx, fs, "writeFile", JS_NewCFunction(ctx, js_fs_writeFile, "writeFile", 3));
    JS_SetPropertyStr(ctx, fs, "writeFileSync", JS_NewCFunction(ctx, js_fs_writeFile, "writeFileSync", 2));
    JS_SetPropertyStr(ctx, fs, "readdir", JS_NewCFunction(ctx, js_fs_readDir, "readdir", 2));
    JS_SetPropertyStr(ctx, fs, "readdirSync", JS_NewCFunction(ctx, js_fs_readDir, "readdirSync", 1));
    JS_SetPropertyStr(ctx, fs, "stat", JS_NewCFunction(ctx, js_fs_stat, "stat", 2));
    JS_SetPropertyStr(ctx, fs, "statSync", JS_NewCFunction(ctx, js_fs_stat, "statSync", 1));
    JS_SetPropertyStr(ctx, fs, "lstat", JS_NewCFunction(ctx, js_fs_lstat, "lstat", 2));
    JS_SetPropertyStr(ctx, fs, "lstatSync", JS_NewCFunction(ctx, js_fs_lstat, "lstatSync", 1));
    JS_SetPropertyStr(ctx, fs, "cwd", JS_NewCFunction(ctx, js_fs_cwd, "cwd", 0));
    qjs_fs_register(ctx, fs);   /* find, grep: src/qjs_fs.c */
    JS_SetPropertyStr(ctx, global, "fs", fs);

    /* console.log + print */
    JSValue console = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, console, "log", JS_NewCFunction(ctx, js_console_log, "log", 0));
    JS_SetPropertyStr(ctx, console, "warn", JS_NewCFunction(ctx, js_console_log, "warn", 0));
    JS_SetPropertyStr(ctx, console, "error", JS_NewCFunction(ctx, js_console_log, "error", 0));
    JS_SetPropertyStr(ctx, global, "console", console);
    JS_SetPropertyStr(ctx, global, "print", JS_NewCFunction(ctx, js_console_log, "print", 0));

    JS_FreeValue(ctx, global);
    qjs_register_xml(ctx);
    qjs_register_html(ctx);
    qjs_bytes_register(ctx);   /* behind the prelude's TextEncoder/TextDecoder */
    qjs_crypto_register(ctx);  /* crypto: src/qjs_crypto.c */
    qjs_load_register(ctx);    /* load: src/qjs_load.c */
    qjs_sqlite_register(ctx);  /* sqlite: src/qjs_sqlite.c */
}

/* ── In-process eval driver (qjs_eval_run) ──────────────────────────────── */

#define QJS_EVAL_HEAP_MB_DEFAULT 8

/* Heap cap for one eval, in MB. The broker child has no DB, so the parent
 * resolves config `js_heap_mb` and hands it over in the env (proc.c). Bounds
 * are re-applied here because this side is what actually allocates. */
static int qjs_eval_heap_mb(void) {
    const char *env = getenv("CCLAW_JS_HEAP_MB");
    int mb = env && env[0] ? atoi(env) : QJS_EVAL_HEAP_MB_DEFAULT;
    if (mb < 1) mb = QJS_EVAL_HEAP_MB_DEFAULT;
    if (mb > 512) mb = 512;
    return mb;
}

/* A line of src whose first word is `word`, as an import or export
 * statement starts. */
static int qjs_has_statement(const char *src, const char *word) {
    size_t n = strlen(word);
    for (const char *p = src; p && *p; ) {
        while (*p == ' ' || *p == '\t') p++;
        if (!strncmp(p, word, n) && (p[n] == ' ' || p[n] == '{' || p[n] == '*')) return 1;
        p = strchr(p, '\n');
        if (p) p++;
    }
    return 0;
}

/* The engine is modern QuickJS; the surviving gaps are environmental —
 * no module loader, no event loop, no top-level await in global eval.
 * `code` is the source the error was located in. */
static const char *qjs_syntax_hint(const char *msg, const char *code) {
    if (!code) return "";
    /* Only inline code can say this: a file is always a function body. */
    if (strstr(msg, "return not in a function"))
        return " — hint: inline code is a script and its last expression is the result;"
               " drop the `return` (a .qjs file run with filename is a function body)";
    if (strstr(code, "require(") || qjs_has_statement(code, "import") ||
        qjs_has_statement(code, "export"))
        return " — hint: no modules (import, export, require); load('file.qjs', args) runs"
               " another .qjs file and returns what it returns, and fs, http_request, sqlite"
               " and LLM are globals (help() lists them all)";
    if (strstr(code, "await "))
        return " — hint: no top-level await; http_request is synchronous — var r = http_request(url); then JSON.parse(r.body)";
    return "";
}

/* One frame of the script's own code, parsed out of an Error's stack:
 * which source (an index into the eval's registry), where, in what. */
typedef struct { char fn[48]; int line, col; size_t src; } QjsFrame;

/* Where in this stack line a registered source's name stands as a frame's
 * location ("(name:" or "at name:"), with its line and column. The
 * earliest such name wins, so lib/a.qjs is not read as a.qjs. */
static const char *qjs_frame_at(const char *p, const char *eol, const QjsEvalState *st,
                                size_t *src, int *line, int *col) {
    const char *best = NULL;
    for (size_t k = 0; k < st->nsrc; k++) {
        const char *name = st->src[k].name;
        size_t nl = strlen(name);
        for (const char *q = p + 1; q + nl < eol; q++) {
            if (best && q >= best) break;
            int l, c;
            if ((q[-1] == '(' || q[-1] == ' ') && memcmp(q, name, nl) == 0 &&
                sscanf(q + nl, ":%d:%d", &l, &c) == 2 && l >= 1 && l <= st->src[k].nlines) {
                best = q, *src = k, *line = l, *col = c;
                break;
            }
        }
    }
    return best;
}

/* QuickJS writes a frame as "    at fn (name:line:col)", or for a
 * SyntaxError "    at name:line:col". Keep the frames in any source the
 * eval ran — the root and every loaded file — innermost first; native and
 * prelude frames name none, and a line past a source's last is its file
 * wrapper's own. */
static size_t qjs_script_frames(const char *stack, const QjsEvalState *st,
                                QjsFrame *out, size_t max) {
    size_t n = 0;
    for (const char *p = stack; *p && n < max; ) {
        const char *eol = p + strcspn(p, "\n");
        QjsFrame *f = &out[n];
        const char *hit = qjs_frame_at(p, eol, st, &f->src, &f->line, &f->col);
        if (hit) {
            n++;
            f->fn[0] = '\0';
            const char *a = strstr(p, "at ");
            if (a && a + 3 < hit - 2 && hit[-1] == '(' && hit[-2] == ' ') {
                int k = (int)(hit - 2 - (a + 3));
                if (k > (int)sizeof(f->fn) - 1) k = (int)sizeof(f->fn) - 1;
                snprintf(f->fn, sizeof(f->fn), "%.*s", k, a + 3);
            }
            if (!strcmp(f->fn, "<eval>") || !strcmp(f->fn, "<anonymous>"))
                f->fn[0] = '\0';
            if (f->line == 1 && st->src[f->src].wrapped) {
                f->col -= (int)strlen(QJS_WRAP_HEAD);
                if (f->col < 1) f->col = 1;
            }
        }
        p = *eol ? eol + 1 : eol;
    }
    return n;
}

/* Line `line` of src, trimmed; a long line (minified, or a one-line script)
 * is cut to a window around `col` so the report never echoes the script. */
static void qjs_append_source_line(Buf *b, const char *src, int line, int col) {
    const char *s = src;
    for (int i = 1; i < line && s; i++) {
        s = strchr(s, '\n');
        if (s) s++;
    }
    if (!s) return;
    size_t len = strcspn(s, "\r\n");
    size_t lead = 0;
    while (lead < len && (s[lead] == ' ' || s[lead] == '\t')) lead++;
    while (len > lead && (s[len - 1] == ' ' || s[len - 1] == '\t')) len--;
    size_t from = lead, to = len;
    if (to - from > 120) {
        size_t c = col > 0 ? (size_t)col - 1 : 0;
        from = c > from + 50 ? c - 50 : from;
        to = from + 120 < len ? from + 120 : len;
        /* never cut a UTF-8 sequence in half */
        while (from > lead && ((unsigned char)s[from] & 0xC0) == 0x80) from--;
        while (to < len && ((unsigned char)s[to] & 0xC0) == 0x80) to++;
    }
    buf_appendf(b, ": %s%.*s%s", from > lead ? "…" : "", (int)(to - from),
                s + from, to < len ? "…" : "");
}

/* Where the exception was thrown and the calling lines, after the message.
 * A frame in a file names the file; the root's inline code goes unnamed
 * unless a frame from a file came before it. */
static void qjs_append_frames(Buf *b, const QjsEvalState *st, const QjsFrame *fr, size_t n) {
    if (n == 0) return;
    const QjsSource *s0 = &st->src[fr[0].src];
    buf_appendf(b, "\n  at %s%sline %d col %d", s0->wrapped ? s0->name : "",
                s0->wrapped ? " " : "", fr[0].line, fr[0].col);
    if (fr[0].fn[0]) buf_appendf(b, ", in %s", fr[0].fn);
    qjs_append_source_line(b, s0->src, fr[0].line, fr[0].col);
    for (size_t i = 1; i < n && i < 5; i++) {
        buf_append_str(b, i == 1 ? "\n  called from " : ", ");
        if (fr[i].src != fr[i - 1].src) buf_appendf(b, "%s ", st->src[fr[i].src].name);
        buf_appendf(b, "line %d", fr[i].line);
        if (fr[i].fn[0]) buf_appendf(b, " in %s", fr[i].fn);
    }
    if (n > 5) buf_append_str(b, ", …");
}

/* The pending exception as the agent should read it: the message (and
 * hint), then where it was thrown — file, line, column and that source
 * line — and the calling lines when it was thrown inside nested functions
 * or loaded files. st holds every source the eval ran. */
static char *qjs_exception_report(JSContext *ctx, const QjsEvalState *st, int heap_mb,
                                  const char *as_msg) {
    JSValue exc = JS_GetException(ctx);
    const char *msg = as_msg ? NULL : JS_ToCString(ctx, exc);
    if (!msg && !as_msg) JS_FreeValue(ctx, JS_GetException(ctx));

    const char *stack = NULL;
    if (JS_IsObject(exc)) {
        JSValue sv = JS_GetPropertyStr(ctx, exc, "stack");
        if (JS_IsString(sv)) stack = JS_ToCString(ctx, sv);
        if (JS_IsException(sv)) JS_FreeValue(ctx, JS_GetException(ctx));
        JS_FreeValue(ctx, sv);
    }
    QjsFrame fr[6];
    size_t n = stack ? qjs_script_frames(stack, st, fr, 6) : 0;
    if (stack) JS_FreeCString(ctx, stack);

    /* The OOM hint quotes the live cap — a hardcoded number goes stale the
     * moment js_heap_mb is retuned, and "heap limit is 4MB" on an 8MB heap
     * sends the agent chasing the wrong fix. */
    char oom_hint[320];
    snprintf(oom_hint, sizeof oom_hint,
             " — heap limit is %dMB and a parsed value costs several times its"
             " text (JSON ~10x, XML ~3x): {parse:'json'} on fs.readFile or"
             " http_request parses from the bytes at half that; a big file reads"
             " in parts with fs.readFile(path, {lines:[from, to]}) or"
             " fs.eachLine(path, fn); keep only the fields you need", heap_mb);
    /* QuickJS throws null when the heap is too full to build an error
     * (JS_ThrowError2), so a bare null is most likely that, not a script's
     * own `throw null`. */
    char null_hint[512];
    snprintf(null_hint, sizeof null_hint, " — QuickJS throws null when the heap is too"
             " full to build an error, so this is most likely out of memory%s", oom_hint);
    const char *where = st->src[n ? fr[0].src : 0].src;
    const char *hint = !msg ? ""
                     : JS_IsNull(exc) ? null_hint
                     : strstr(msg, "SyntaxError") ? qjs_syntax_hint(msg, where)
                     : strstr(msg, "out of memory") ? oom_hint
                     : "";
    Buf b = {0};
    if (as_msg) buf_append_str(&b, as_msg);
    else buf_appendf(&b, "error: %s%s", msg ? msg : "exception (no message)", hint);
    if (msg) JS_FreeCString(ctx, msg);
    qjs_append_frames(&b, st, fr, n);
    JS_FreeValue(ctx, exc);
    return buf_take(&b);
}

/* Local failure returns: mark the call failed, hand back the message. The
 * two-string form prefers an already-built detailed message. */
static char *tool_fail_js(int *is_error, const char *msg) {
    if (is_error) *is_error = 1;
    return strdup(msg);
}
static char *tool_fail_js2(int *is_error, char *built, const char *fallback) {
    if (is_error) *is_error = 1;
    return built ? built : strdup(fallback);
}

/* The JS deadline for a call of `timeout` seconds: shortly before the
 * broker's SIGKILL, so the script's output and a located error still get
 * out. 0 = none. */
static int64_t qjs_eval_deadline(int timeout) {
    if (timeout <= 0) return QJS_NO_DEADLINE;
    int budget = timeout >= 5 ? timeout - 2 : timeout > 2 ? timeout - 1 : 1;
    return qjs_now_ms() + (int64_t)budget * 1000;
}

char *qjs_eval_run(const char *code, const char *filename, const char *args_json,
                   const char *config_json, int timeout, int *is_error) {
    int err_sink = 0;
    if (!is_error) is_error = &err_sink;   /* callers outside dispatch */
    if ((!code || !code[0]) && (!filename || !filename[0]))
        return tool_fail_js(is_error, "error: must provide 'code' or 'filename'");

    int heap_mb = qjs_eval_heap_mb();
    QjsRuntime *qrt = qjs_runtime_create((size_t)heap_mb * 1024 * 1024);
    if (!qrt) return tool_fail_js(is_error, "error: out of memory");
    qjs_set_deadline(qrt, qjs_eval_deadline(timeout));

    JSContext *ctx = qjs_context_create(qrt);
    if (!ctx) { qjs_runtime_destroy(qrt); return tool_fail_js(is_error, "error: JS context creation failed"); }

    qjs_register_eval_host_functions(ctx, config_json);

    /* templates/js_prelude.js: API_SPEC, help() and the teaching errors. */
    JSValue pv = JS_Eval(ctx, TPL_JS_PRELUDE_JS, strlen(TPL_JS_PRELUDE_JS),
                         "<prelude>", JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(pv)) {
        char *msg = qjs_get_exception_string(ctx);
        size_t len = (msg ? strlen(msg) : 8) + 32;
        char *r = malloc(len);
        if (r) snprintf(r, len, "error: prelude failed: %s", msg ? msg : "unknown");
        free(msg);
        JS_FreeContext(ctx); qjs_runtime_destroy(qrt);
        return tool_fail_js2(is_error, r, "error: prelude failed");
    }
    JS_FreeValue(ctx, pv);

    /* The root source: inline code is a script whose last expression is the
     * result; a file is always a function body with `args` in scope — the
     * tool handler contract — so one file runs the same from js_eval, a cron
     * fire, a hook or a promoted tool, and as load() runs it. */
    char *fbuf = NULL;          /* the file as written, for error reports */
    QjsEvalState est;
    JSValue val;
    if (code && code[0]) {
        qjs_eval_state_init(ctx, &est, "<qjs_eval>", code, 0, 0, 0);
        val = JS_Eval(ctx, code, strlen(code), "<qjs_eval>", JS_EVAL_TYPE_GLOBAL);
    } else {
        struct stat st;
        size_t flen = 0;
        int fd = fs_open_read(filename, &st);
        int rc = fd < 0 ? fd : fs_read_all(fd, QJS_EVAL_MAX_FILE, &fbuf, &flen);
        if (fd >= 0) close(fd);
        if (rc) {
            char *r = NULL;
            if (rc == FS_ETOOBIG ? asprintf(&r, "error: %s is too large to run (over %d KiB)",
                                            filename, QJS_EVAL_MAX_FILE >> 10) < 0
                                 : asprintf(&r, "error: cannot open %s: %s", filename,
                                            fs_strerror(rc, 0)) < 0)
                r = NULL;
            JS_FreeContext(ctx); qjs_runtime_destroy(qrt);
            return tool_fail_js2(is_error, r, "error: cannot open file");
        }
        qjs_eval_state_init(ctx, &est, filename, fbuf, 1, st.st_dev, st.st_ino);
        JSValue arg = args_json && args_json[0]
            ? JS_ParseJSON(ctx, args_json, strlen(args_json), "<args>") : JS_NewObject(ctx);
        val = JS_IsException(arg) ? arg : qjs_call_file(ctx, filename, fbuf, arg);
        JS_FreeValue(ctx, arg);
    }
    if (!JS_IsException(val))
        val = qjs_resolve(ctx, val);
    /* The script is over: what follows (the report, the console buffer)
     * must not be interrupted in turn. Timed out = it ended on the deadline,
     * thrown, or left waiting on a promise a timed-out job never settled; a
     * script that caught a native's timeout and returned is not. */
    qjs_set_deadline(qrt, QJS_NO_DEADLINE);
    char tmsg[256] = "";
    if (qrt->timed_out &&
        (JS_IsException(val) || JS_PromiseState(ctx, val) == JS_PROMISE_PENDING))
        snprintf(tmsg, sizeof(tmsg), "error: execution timed out after %ds (raise it"
                 " with the timeout argument, max %ds; for long work save progress"
                 " to a file and continue in the next call)", timeout, TOOL_TIMEOUT_MAX_SEC);
    if (tmsg[0] && !JS_IsException(val)) {
        JS_FreeValue(ctx, val);
        val = JS_Throw(ctx, JS_NULL);   /* no frame to report: the message alone */
    }

    char *result = NULL;
    int result_is_undefined = 0;
    if (JS_IsException(val)) {
        result = qjs_exception_report(ctx, &est, heap_mb, tmsg[0] ? tmsg : NULL);
        *is_error = 1;
        if (!result) result = strdup("error: exception (no message)");
    } else if (JS_IsUndefined(val)) {
        JS_FreeValue(ctx, val);
        result_is_undefined = 1;
        /* A file written as a plain script ends in a bare expression, which a
         * function body discards. Say so; "undefined" still leads, so a file
         * that meant to return nothing reads the same as before. */
        result = strdup(fbuf ? "undefined (the file returned nothing: a file runs as"
                               " a function body, so `return` its result)"
                             : "undefined");
    } else if (JS_IsNull(val)) {
        JS_FreeValue(ctx, val);
        result = strdup("null");
    } else {
        result = qjs_render(ctx, val);
        if (!result) result = strdup("error: cannot convert result to string");
        JS_FreeValue(ctx, val);
    }

    /* Console output (print/console.log): if the eval returned undefined, the
     * console buffer IS the result (replaces "undefined"). If a real value was
     * returned, prepend console output so script-side warnings are never
     * silently swallowed (e.g. a script that catches HTTP errors and returns
     * "Done!" while logging "network failed"). */
    {
        const char *check = "__console_buf.length > 0 ? __console_buf.join('\\n') : undefined";
        JSValue buf_val = JS_Eval(ctx, check, strlen(check), "<console>", JS_EVAL_TYPE_GLOBAL);
        if (!JS_IsUndefined(buf_val) && !JS_IsException(buf_val)) {
            const char *cstr = JS_ToCString(ctx, buf_val);
            if (cstr && cstr[0]) {
                if (result_is_undefined) {
                    /* Console output replaces "undefined" */
                    free(result);
                    result = strdup(cstr);
                } else if (result) {
                    /* Prepend console output to the actual result */
                    size_t clen = strlen(cstr);
                    size_t rlen = strlen(result);
                    char *combined = malloc(clen + 1 + rlen + 1);
                    if (combined) {
                        memcpy(combined, cstr, clen);
                        combined[clen] = '\n';
                        memcpy(combined + clen + 1, result, rlen + 1);
                        free(result);
                        result = combined;
                    }
                }
            }
            if (cstr) JS_FreeCString(ctx, cstr);
        }
        JS_FreeValue(ctx, buf_val);
    }

    qjs_sqlite_close_all(ctx);
    qjs_eval_state_free(ctx, &est);
    free(fbuf);
    JS_FreeContext(ctx);
    qjs_runtime_destroy(qrt);
    return result ? result : strdup("error: OOM");
}
