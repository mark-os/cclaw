#define _GNU_SOURCE
#include "qjs_fs.h"
#include "buf.h"
#include "fs_ops.h"
#include "libregexp.h"
#include "sandbox.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define FIND_LIMIT_DEFAULT 500
#define FIND_LIMIT_MAX     2000
#define GREP_LIMIT_DEFAULT 200
#define GREP_LIMIT_MAX     1000
#define WALK_DEPTH_DEFAULT 16
#define GREP_TEXT_MAX      512
#define COPY_MAX           (64u << 20)

/* Why a walk stopped, besides fs_ops' own codes and a limit reached (1). */
#define STOP_TIMEOUT (-0x20000)   /* the call's deadline */
#define STOP_JS      (-0x20001)   /* a JS exception is pending (out of memory) */

static JSValue throw_fs(JSContext *ctx, const char *fn, const char *path, int code, int write) {
    return JS_ThrowTypeError(ctx, "%s('%.200s'): %s", fn, path, fs_strerror(code, write));
}

/* ── Options ───────────────────────────────────────────────────────────
 * The prelude has already refused unknown keys (API_SPEC); these check
 * the values. Each returns 0, or -1 with a TypeError thrown. */

static int opt_get(JSContext *ctx, JSValueConst opts, const char *key, JSValue *v) {
    *v = JS_IsObject(opts) ? JS_GetPropertyStr(ctx, opts, key) : JS_UNDEFINED;
    return JS_IsException(*v) ? -1 : 0;
}

/* A string, or NULL when absent; free with JS_FreeCString. */
static int opt_str(JSContext *ctx, JSValueConst opts, const char *fn, const char *key,
                   const char **out) {
    JSValue v;
    *out = NULL;
    if (opt_get(ctx, opts, key, &v)) return -1;
    if (JS_IsUndefined(v)) return 0;
    if (JS_IsString(v)) *out = JS_ToCString(ctx, v);
    JS_FreeValue(ctx, v);
    if (*out) return 0;
    if (!JS_HasException(ctx)) JS_ThrowTypeError(ctx, "%s: %s must be a string", fn, key);
    return -1;
}

static int opt_bool(JSContext *ctx, JSValueConst opts, const char *fn, const char *key, int *out) {
    JSValue v;
    *out = 0;
    if (opt_get(ctx, opts, key, &v)) return -1;
    int ok = JS_IsUndefined(v) || JS_IsBool(v);
    if (JS_IsBool(v)) *out = JS_VALUE_GET_BOOL(v);
    JS_FreeValue(ctx, v);
    if (ok) return 0;
    JS_ThrowTypeError(ctx, "%s: %s must be true or false", fn, key);
    return -1;
}

/* A whole number of at least lo; more than hi is hi (truncated tells the
 * script it got less than it asked for). def when absent. */
static int opt_int(JSContext *ctx, JSValueConst opts, const char *fn, const char *key,
                   int def, int lo, int hi, int *out) {
    JSValue v;
    *out = def;
    if (opt_get(ctx, opts, key, &v)) return -1;
    if (JS_IsUndefined(v)) return 0;
    double d = 0;
    int ok = JS_IsNumber(v) && JS_ToFloat64(ctx, &d, v) == 0 && d >= lo && d == (double)(int64_t)d;
    JS_FreeValue(ctx, v);
    if (!ok) {
        JS_ThrowTypeError(ctx, "%s: %s must be a whole number, at least %d", fn, key, lo);
        return -1;
    }
    *out = d > hi ? hi : (int)d;
    return 0;
}

/* The path argument: a string, or '.' when absent. NULL with a TypeError
 * thrown. Free with JS_FreeCString. */
static const char *arg_path(JSContext *ctx, int argc, JSValueConst *argv, int i, const char *usage) {
    if (argc > i && JS_IsString(argv[i])) return JS_ToCString(ctx, argv[i]);
    if (argc > i && !JS_IsUndefined(argv[i])) {
        JS_ThrowTypeError(ctx, "%s: the path is a string ('.' for the working directory)", usage);
        return NULL;
    }
    JSValue dot = JS_NewString(ctx, ".");
    const char *p = JS_ToCString(ctx, dot);
    JS_FreeValue(ctx, dot);
    return p;
}

/* Options are the object at argv[i], if any; a function anywhere means the
 * script expects a Node callback, which these calls do not take. */
static int arg_opts(JSContext *ctx, int argc, JSValueConst *argv, int i, const char *fn,
                    const char *returns, JSValueConst *opts) {
    for (int k = 0; k < argc; k++)
        if (JS_IsFunction(ctx, argv[k])) {
            JS_ThrowTypeError(ctx, "%s takes no callback: it returns %s", fn, returns);
            return -1;
        }
    *opts = argc > i ? argv[i] : JS_UNDEFINED;
    if (JS_IsUndefined(*opts) || JS_IsNull(*opts) || JS_IsObject(*opts)) return 0;
    JS_ThrowTypeError(ctx, "%s: options are an object", fn);
    return -1;
}

/* Every few dozen entries, and per 64 KiB read: a walk over a huge tree
 * ends at the call's deadline with the located error. */
static int walk_stop(FsWalk *w) {
    return qjs_past_deadline((JSContext *)w->u) ? STOP_TIMEOUT : 0;
}

/* {key: list, truncated} */
static JSValue walk_result(JSContext *ctx, const char *key, JSValue list, int truncated) {
    JSValue r = JS_NewObject(ctx);
    if (JS_IsException(r)) { JS_FreeValue(ctx, list); return r; }
    JS_SetPropertyStr(ctx, r, key, list);
    JS_SetPropertyStr(ctx, r, "truncated", JS_NewBool(ctx, truncated));
    return r;
}

/* A walk's end, as the call returns it: the result, or the throw. */
static JSValue walk_end(JSContext *ctx, int rc, const char *fn, const char *path,
                        const char *key, JSValue list, int truncated) {
    if (rc >= 0) return walk_result(ctx, key, list, truncated);
    JS_FreeValue(ctx, list);
    if (rc == STOP_TIMEOUT) return qjs_throw_timeout(ctx, fn);
    if (rc == STOP_JS) return JS_EXCEPTION;
    if (rc == -ENOMEM) return JS_ThrowOutOfMemory(ctx);
    return throw_fs(ctx, fn, path, rc, 0);
}

/* ── fs.find(dir, {glob, type, maxDepth, limit}) ───────────────────── */

typedef struct {
    FsWalk w;            /* first: emit gets it back */
    JSContext *ctx;
    JSValue list;
    uint32_t n;
    int limit, type;     /* type: 0 any, 1 file, 2 dir */
    int truncated;
} FindAcc;

static int find_emit(FsWalk *w, const char *abs, const char *rel, const struct stat *st) {
    (void)abs;
    FindAcc *a = (FindAcc *)w;
    int dir = S_ISDIR(st->st_mode), reg = S_ISREG(st->st_mode);
    if ((a->type == 1 && !reg) || (a->type == 2 && !dir)) return 0;
    if ((int)a->n == a->limit) { a->truncated = 1; return 1; }
    JSContext *ctx = a->ctx;
    JSValue o = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, o, "path", JS_NewString(ctx, rel));
    JS_SetPropertyStr(ctx, o, "type", JS_NewString(ctx, dir ? "dir" : reg ? "file" : "other"));
    JS_SetPropertyStr(ctx, o, "size", JS_NewFloat64(ctx, (double)st->st_size));
    JS_SetPropertyStr(ctx, o, "mtime", JS_NewFloat64(ctx, (double)st->st_mtime));
    if (JS_SetPropertyUint32(ctx, a->list, a->n++, o) < 0 || JS_HasException(ctx))
        return STOP_JS;
    return 0;
}

static JSValue js_fs_find(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    JSValueConst opts;
    if (arg_opts(ctx, argc, argv, 1, "fs.find", "{entries, truncated}", &opts)) return JS_EXCEPTION;
    const char *glob = NULL, *type = NULL;
    FindAcc a = { .ctx = ctx };
    int depth = 0;
    if (opt_str(ctx, opts, "fs.find", "glob", &glob) ||
        opt_str(ctx, opts, "fs.find", "type", &type) ||
        opt_int(ctx, opts, "fs.find", "maxDepth", WALK_DEPTH_DEFAULT, 0, FS_WALK_MAX_DEPTH, &depth) ||
        opt_int(ctx, opts, "fs.find", "limit", FIND_LIMIT_DEFAULT, 1, FIND_LIMIT_MAX, &a.limit))
        goto fail;
    a.type = !type ? 0 : !strcmp(type, "file") ? 1 : !strcmp(type, "dir") ? 2 : -1;
    if (a.type < 0) {
        JS_ThrowTypeError(ctx, "fs.find: type is 'file' or 'dir' (leave it out for both)");
        goto fail;
    }
    FsGlob g;
    if (glob && fs_glob_init(&g, glob) != 0) {
        JS_ThrowRangeError(ctx, "fs.find: glob is too long");
        goto fail;
    }
    const char *dir = arg_path(ctx, argc, argv, 0, "fs.find(dir, opts)");
    if (!dir) goto fail;
    a.list = JS_NewArray(ctx);
    a.w = (FsWalk){ .glob = glob ? &g : NULL, .max_depth = depth, .dirs = a.type != 1,
                    .emit = find_emit, .stop = walk_stop, .u = ctx };
    int rc = fs_walk(&a.w, dir);
    JSValue ret = walk_end(ctx, rc, "fs.find", dir, "entries", a.list, a.truncated);
    JS_FreeCString(ctx, dir);
    JS_FreeCString(ctx, glob);
    JS_FreeCString(ctx, type);
    return ret;
fail:
    JS_FreeCString(ctx, glob);
    JS_FreeCString(ctx, type);
    return JS_EXCEPTION;
}

/* ── fs.grep(pattern, path, {glob, ignoreCase, literal, maxDepth, limit}) ─
 * The pattern is JS regex syntax, run by QuickJS's own engine (libregexp)
 * from C: no JS string per line. Its timeout hook is the runtime's
 * interrupt handler, which is the call's deadline, so a pattern that
 * backtracks without end stops there. */

typedef struct {
    FsGrep g;            /* first: the callbacks get it back */
    JSContext *ctx;
    uint8_t *bc;         /* the compiled pattern; NULL: a case-kept literal */
    uint8_t **capture;
    const char *needle;
    size_t nlen;
    uint16_t *u16;       /* a non-ASCII line, as the engine reads it */
    size_t u16cap;
    JSValue list;
    uint32_t n;
    int limit, truncated;
} GrepAcc;

/* One UTF-8 character: its code point and length. An invalid byte is
 * U+FFFD, one byte long, as JS_NewStringLen shows it. */
static uint32_t u8_next(const unsigned char *s, size_t n, size_t *len) {
    unsigned c = s[0];
    *len = 1;
    if (c < 0x80) return c;
    int k = c >= 0xC2 && c <= 0xDF ? 1 : c >= 0xE0 && c <= 0xEF ? 2 : c >= 0xF0 && c <= 0xF4 ? 3 : 0;
    if (!k || (size_t)k >= n) return 0xFFFD;
    uint32_t cp = c & (0x3Fu >> k);
    for (int i = 1; i <= k; i++) {
        if ((s[i] & 0xC0) != 0x80) return 0xFFFD;
        cp = cp << 6 | (s[i] & 0x3F);
    }
    if ((k == 2 && (cp < 0x800 || (cp >= 0xD800 && cp <= 0xDFFF))) ||
        (k == 3 && (cp < 0x10000 || cp > 0x10FFFF)))
        return 0xFFFD;
    *len = (size_t)k + 1;
    return cp;
}

/* The line in UTF-16 units into a->u16; the count, or -1 out of memory. */
static long to_u16(GrepAcc *a, const char *line, size_t len) {
    if (len > a->u16cap) {
        uint16_t *p = realloc(a->u16, len * sizeof(*p));
        if (!p) return -1;
        a->u16 = p;
        a->u16cap = len;   /* never more units than bytes */
    }
    size_t u = 0;
    for (size_t i = 0, k; i < len; i += k) {
        uint32_t cp = u8_next((const unsigned char *)line + i, len - i, &k);
        if (cp >= 0x10000) {
            a->u16[u++] = (uint16_t)(0xD800 + ((cp - 0x10000) >> 10));
            a->u16[u++] = (uint16_t)(0xDC00 + (cp & 0x3FF));
        } else {
            a->u16[u++] = (uint16_t)cp;
        }
    }
    return (long)u;
}

/* The byte offset in line of UTF-16 unit `unit` (rounded up to a whole
 * character). */
static size_t u16_to_byte(const char *line, size_t len, size_t unit) {
    size_t i = 0, u = 0, k;
    while (i < len && u < unit) {
        u += u8_next((const unsigned char *)line + i, len - i, &k) >= 0x10000 ? 2 : 1;
        i += k;
    }
    return i;
}

static size_t strip_newline(const char *line, size_t len) {
    if (len && line[len - 1] == '\n') len--;
    if (len && line[len - 1] == '\r') len--;
    return len;
}

static int grep_match(FsGrep *g, const char *line, size_t len, size_t *ms, size_t *me) {
    GrepAcc *a = (GrepAcc *)g;
    len = strip_newline(line, len);
    if (!a->bc) {
        const char *p = a->nlen ? memmem(line, len, a->needle, a->nlen) : line;
        if (!p) return 0;
        *ms = (size_t)(p - line);
        *me = *ms + a->nlen;
        return 1;
    }
    size_t i = 0;
    while (i < len && !((unsigned char)line[i] & 0x80)) i++;
    int wide = i < len;   /* ASCII is read as it is, as 8-bit text */
    long units = wide ? to_u16(a, line, len) : (long)len;
    if (units < 0) return -ENOMEM;
    if (units > INT_MAX) return 0;
    const uint8_t *buf = wide ? (const uint8_t *)a->u16 : (const uint8_t *)line;
    int r = lre_exec(a->capture, a->bc, buf, 0, (int)units, wide, a->ctx);
    if (r == LRE_RET_TIMEOUT) return STOP_TIMEOUT;
    if (r < 0) return -ENOMEM;
    if (r != 1) return 0;
    size_t s = (size_t)(a->capture[0] - buf) >> wide, e = (size_t)(a->capture[1] - buf) >> wide;
    *ms = wide ? u16_to_byte(line, len, s) : s;
    *me = wide ? u16_to_byte(line, len, e) : e;
    return 1;
}

/* The text of a matching line: whole up to GREP_TEXT_MAX bytes, else that
 * many around the match, cut on character boundaries and marked "…". */
static JSValue grep_text(JSContext *ctx, const char *line, size_t len, size_t ms, size_t me) {
    if (len <= GREP_TEXT_MAX) return JS_NewStringLen(ctx, line, len);
    size_t m = me - ms, from = 0;
    if (m >= GREP_TEXT_MAX) from = ms;
    else if (ms > (GREP_TEXT_MAX - m) / 2) from = ms - (GREP_TEXT_MAX - m) / 2;
    if (from > len - GREP_TEXT_MAX) from = len - GREP_TEXT_MAX;
    size_t to = from + GREP_TEXT_MAX;
    while (from < to && ((unsigned char)line[from] & 0xC0) == 0x80) from++;
    while (to > from && to < len && ((unsigned char)line[to] & 0xC0) == 0x80) to--;
    Buf b = {0};
    if (from > 0) buf_append_str(&b, "…");
    buf_append(&b, line + from, to - from);
    if (to < len) buf_append_str(&b, "…");
    char *t = buf_take(&b);
    if (!t) return JS_ThrowOutOfMemory(ctx);
    JSValue v = JS_NewString(ctx, t);
    free(t);
    return v;
}

static int grep_emit(FsGrep *g, const char *rel, size_t lineno, const char *line, size_t len,
                     size_t ms, size_t me) {
    GrepAcc *a = (GrepAcc *)g;
    if ((int)a->n == a->limit) { a->truncated = 1; return 1; }
    JSContext *ctx = a->ctx;
    JSValue o = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, o, "path", JS_NewString(ctx, rel));
    JS_SetPropertyStr(ctx, o, "line", JS_NewInt64(ctx, (int64_t)lineno));
    JS_SetPropertyStr(ctx, o, "text", grep_text(ctx, line, strip_newline(line, len), ms, me));
    if (JS_SetPropertyUint32(ctx, a->list, a->n++, o) < 0 || JS_HasException(ctx))
        return STOP_JS;
    return 0;
}

/* JS regex flags to libregexp's. -1 for a letter that is not one. */
static int re_flags(const char *f) {
    int fl = 0;
    for (; *f; f++) {
        const char *at = strchr("gimsuydv", *f);
        if (!at) return -1;
        static const int bit[] = { LRE_FLAG_GLOBAL, LRE_FLAG_IGNORECASE, LRE_FLAG_MULTILINE,
                                   LRE_FLAG_DOTALL, LRE_FLAG_UNICODE, LRE_FLAG_STICKY,
                                   LRE_FLAG_INDICES, LRE_FLAG_UNICODE_SETS };
        fl |= bit[at - "gimsuydv"];
    }
    return fl;
}

/* Compile the pattern into a->bc (or keep a string as a->needle for a
 * literal match): a string, or a RegExp, whose source and flags are taken.
 * 0, or -1 with the error thrown. *keep holds the C strings to free. */
static int grep_compile(GrepAcc *a, JSValueConst pat, int icase, int literal,
                        const char **keep) {
    JSContext *ctx = a->ctx;
    int flags = icase ? LRE_FLAG_IGNORECASE : 0;
    const char *src = NULL;
    size_t slen = 0;
    if (JS_IsString(pat)) {
        src = *keep = JS_ToCStringLen(ctx, &slen, pat);
        if (!src) return -1;
    } else if (literal || !JS_IsObject(pat)) {
        JS_ThrowTypeError(ctx, literal ? "fs.grep: literal:true takes a string pattern"
                                       : "fs.grep: the pattern is a string or a RegExp");
        return -1;
    } else {
        JSValue s = JS_GetPropertyStr(ctx, pat, "source"), f = JS_GetPropertyStr(ctx, pat, "flags");
        const char *fs = JS_IsString(f) ? JS_ToCString(ctx, f) : NULL;
        int fl = fs ? re_flags(fs) : -1;
        if (fs) JS_FreeCString(ctx, fs);
        if (fl >= 0 && JS_IsString(s))
            src = *keep = JS_ToCStringLen2(ctx, &slen, s,
                                           !(fl & (LRE_FLAG_UNICODE | LRE_FLAG_UNICODE_SETS)));
        JS_FreeValue(ctx, s);
        JS_FreeValue(ctx, f);
        if (!src) {
            if (!JS_HasException(ctx))
                JS_ThrowTypeError(ctx, "fs.grep: the pattern is a string or a RegExp");
            return -1;
        }
        flags |= fl;
    }
    Buf esc = {0};
    if (literal && !icase) {
        a->needle = src;
        a->nlen = slen;
        return 0;
    }
    if (literal) {   /* case folded the engine's way: the string, escaped */
        for (size_t i = 0; i < slen; i++) {
            if (src[i] && strchr("\\^$.*+?()[]{}|/", src[i])) buf_append_char(&esc, '\\');
            buf_append_char(&esc, src[i]);
        }
        if (esc.oom) { buf_free(&esc); JS_ThrowOutOfMemory(ctx); return -1; }
        src = esc.data ? esc.data : "";
        slen = esc.len;
    }
    char err[96];
    int bclen = 0;
    a->bc = lre_compile(&bclen, err, sizeof(err), src, slen, flags, ctx);
    buf_free(&esc);
    if (!a->bc) {
        JS_ThrowSyntaxError(ctx, "fs.grep: invalid regular expression: %s", err);
        return -1;
    }
    int n = lre_get_alloc_count(a->bc);
    a->capture = malloc(sizeof(*a->capture) * (size_t)(n > 2 ? n : 2));
    if (!a->capture) { JS_ThrowOutOfMemory(ctx); return -1; }
    return 0;
}

static JSValue js_fs_grep(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    JSValueConst opts;
    if (arg_opts(ctx, argc, argv, 2, "fs.grep", "{matches, truncated}", &opts)) return JS_EXCEPTION;
    if (argc < 1)
        return JS_ThrowTypeError(ctx, "fs.grep(pattern, path, opts): pattern required");
    const char *glob = NULL, *keep = NULL, *path = NULL;
    GrepAcc a = { .ctx = ctx, .list = JS_UNDEFINED };
    int depth = 0, icase = 0, literal = 0;
    JSValue ret = JS_EXCEPTION;
    if (opt_str(ctx, opts, "fs.grep", "glob", &glob) ||
        opt_bool(ctx, opts, "fs.grep", "ignoreCase", &icase) ||
        opt_bool(ctx, opts, "fs.grep", "literal", &literal) ||
        opt_int(ctx, opts, "fs.grep", "maxDepth", WALK_DEPTH_DEFAULT, 0, FS_WALK_MAX_DEPTH, &depth) ||
        opt_int(ctx, opts, "fs.grep", "limit", GREP_LIMIT_DEFAULT, 1, GREP_LIMIT_MAX, &a.limit) ||
        grep_compile(&a, argv[0], icase, literal, &keep))
        goto done;
    FsGlob g;
    if (glob && fs_glob_init(&g, glob) != 0) {
        JS_ThrowRangeError(ctx, "fs.grep: glob is too long");
        goto done;
    }
    if (!(path = arg_path(ctx, argc, argv, 1, "fs.grep(pattern, path, opts)"))) goto done;
    a.list = JS_NewArray(ctx);
    a.g.walk = (FsWalk){ .glob = glob ? &g : NULL, .max_depth = depth, .stop = walk_stop, .u = ctx };
    a.g.match = grep_match;
    a.g.emit = grep_emit;
    int rc = fs_grep(&a.g, path);
    ret = walk_end(ctx, rc, "fs.grep", path, "matches", a.list, a.truncated);
done:
    JS_FreeCString(ctx, path);
    JS_FreeCString(ctx, glob);
    JS_FreeCString(ctx, keep);
    if (a.bc) lre_realloc(ctx, a.bc, 0);
    free(a.capture);
    free(a.u16);
    return ret;
}

/* ── fs.edit(path, oldText, newText) / fs.edit(path, [{oldText, newText}]) ─
 * file_edit's rule through fs_edit_apply: the file is read and rewritten in
 * C, so its body never becomes a JS value; the write replaces it whole
 * (FsReplace). A refused edit leaves the file as it was. */

static JSValue edit_refused(JSContext *ctx, const char *path, int rc, const FsEditWhy *why,
                            size_t n) {
    char which[48] = "";
    if (n > 1) snprintf(which, sizeof(which), " (edit %zu)", why->index + 1);
    switch (rc) {
    case FS_EEMPTY:
        return JS_ThrowTypeError(ctx, "fs.edit('%.200s'): oldText is empty%s", path, which);
    case FS_ENOMATCH:
        return JS_ThrowTypeError(ctx, "fs.edit('%.200s'): oldText not found%s; nothing was"
                                 " changed", path, which);
    case FS_EAMBIG:
        return JS_ThrowTypeError(ctx, "fs.edit('%.200s'): oldText occurs %zu times%s — widen"
                                 " the snippet so it occurs once; nothing was changed", path,
                                 why->count, which);
    case FS_EOVERLAP:
        return JS_ThrowTypeError(ctx, "fs.edit('%.200s'): edits %zu and %zu change the same"
                                 " text — make them one edit; nothing was changed", path,
                                 why->index + 1, why->other + 1);
    }
    return JS_ThrowOutOfMemory(ctx);
}

/* edits[i] from the arguments: (old, new) or an array of {oldText,
 * newText}. Strings are kept in str[] (2 per edit) for the caller to free.
 * The count, or -1 with a TypeError thrown. */
static int edit_args(JSContext *ctx, int argc, JSValueConst *argv, FsEdit *edits,
                     const char **str) {
    const char *usage = "fs.edit(path, oldText, newText) or fs.edit(path, [{oldText, newText}, ...])";
    JSValue pair[2 * FS_EDIT_MAX_EDITS];
    int64_t n = 1;
    int list = argc > 1 && JS_IsArray(ctx, argv[1]) > 0;
    int one = !list && argc > 1 && JS_IsObject(argv[1]);   /* a single {oldText, newText} */
    if (list || one) {
        JSValue l = one ? JS_NewInt32(ctx, 1) : JS_GetPropertyStr(ctx, argv[1], "length");
        if (JS_ToInt64(ctx, &n, l) != 0) n = -1;
        JS_FreeValue(ctx, l);
        if (n < 1 || n > FS_EDIT_MAX_EDITS) {
            if (!JS_HasException(ctx))
                JS_ThrowTypeError(ctx, "fs.edit: %s — from 1 to %d edits at a time",
                                  n < 1 ? "no edits" : "too many edits", FS_EDIT_MAX_EDITS);
            return -1;
        }
        for (int64_t i = 0; i < n; i++) {
            JSValue e = one ? JS_DupValue(ctx, argv[1]) : JS_GetPropertyUint32(ctx, argv[1], (uint32_t)i);
            pair[2 * i] = JS_IsObject(e) ? JS_GetPropertyStr(ctx, e, "oldText") : JS_UNDEFINED;
            pair[2 * i + 1] = JS_IsObject(e) ? JS_GetPropertyStr(ctx, e, "newText") : JS_UNDEFINED;
            JS_FreeValue(ctx, e);
        }
    } else {
        pair[0] = argc > 1 ? JS_DupValue(ctx, argv[1]) : JS_UNDEFINED;
        pair[1] = argc > 2 ? JS_DupValue(ctx, argv[2]) : JS_UNDEFINED;
    }
    int bad = -1;
    for (int64_t i = 0; i < 2 * n; i++) {
        size_t len = 0;
        str[i] = bad < 0 && JS_IsString(pair[i]) ? JS_ToCStringLen(ctx, &len, pair[i]) : NULL;
        if (!str[i] && bad < 0) bad = (int)(i / 2);
        if (i % 2 == 0) { edits[i / 2].old_text = str[i]; edits[i / 2].old_len = len; }
        else            { edits[i / 2].new_text = str[i]; edits[i / 2].new_len = len; }
        JS_FreeValue(ctx, pair[i]);
    }
    if (bad < 0) return (int)n;
    if (!JS_HasException(ctx)) {
        if (list || one)
            JS_ThrowTypeError(ctx, "fs.edit: edit %d is not {oldText, newText} with both strings"
                              " — %s", bad + 1, usage);
        else
            JS_ThrowTypeError(ctx, "fs.edit: oldText and newText must be strings — %s", usage);
    }
    for (int64_t i = 0; i < 2 * n; i++) JS_FreeCString(ctx, str[i]);
    return -1;
}

static JSValue js_fs_edit(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    JSValueConst none;
    if (arg_opts(ctx, argc, argv, 3, "fs.edit", "{edits, bytes}", &none)) return JS_EXCEPTION;
    if (argc < 1 || !JS_IsString(argv[0]))
        return JS_ThrowTypeError(ctx, "fs.edit: the path is a string");
    FsEdit edits[FS_EDIT_MAX_EDITS];
    const char *str[2 * FS_EDIT_MAX_EDITS] = { 0 };
    int n = edit_args(ctx, argc, argv, edits, str);
    if (n < 0) return JS_EXCEPTION;
    const char *path = JS_ToCString(ctx, argv[0]);
    JSValue ret = JS_EXCEPTION;
    char *orig = NULL, *out = NULL;
    size_t olen = 0, outlen = 0;
    struct stat st;
    int fd = !path ? -ENOMEM : sandbox_path_check(path, 1) != 0 ? FS_EDENIED
           : fs_open_read(path, &st);
    int rc = fd < 0 ? fd : fs_read_all(fd, FS_EDIT_MAX_FILE, &orig, &olen);
    if (fd >= 0) close(fd);
    FsEditWhy why;
    if (!path) {
        ret = JS_EXCEPTION;
    } else if (rc == FS_ETOOBIG) {
        ret = JS_ThrowRangeError(ctx, "fs.edit('%.200s'): over the %d MiB an edit reads"
                                 " — write the new content with fs.writeFile", path,
                                 FS_EDIT_MAX_FILE >> 20);
    } else if (rc) {
        ret = JS_ThrowTypeError(ctx, "fs.edit('%.200s'): %s", path, fs_strerror(rc, fd == FS_EDENIED));
    } else if ((rc = fs_edit_apply(orig, olen, edits, (size_t)n, &out, &outlen, &why)) != 0) {
        ret = edit_refused(ctx, path, rc, &why, (size_t)n);
    } else {
        int touched = 0;
        rc = fs_write_file(path, out, outlen, &touched);
        if (rc && touched)
            ret = JS_ThrowTypeError(ctx, "fs.edit('%.200s'): %s while copying into it; the"
                                    " file may be incomplete", path, fs_strerror(rc, 1));
        else if (rc)
            ret = JS_ThrowTypeError(ctx, "fs.edit('%.200s'): %s", path, fs_strerror(rc, 1));
        else {
            ret = JS_NewObject(ctx);
            JS_SetPropertyStr(ctx, ret, "edits", JS_NewInt32(ctx, n));
            JS_SetPropertyStr(ctx, ret, "bytes", JS_NewFloat64(ctx, (double)outlen));
        }
    }
    free(orig);
    free(out);
    JS_FreeCString(ctx, path);
    for (int i = 0; i < 2 * n; i++) JS_FreeCString(ctx, str[i]);
    return ret;
}

/* The bytes in an ArrayBuffer itself, or in the window a typed array or a
 * DataView has on one (its buffer, byteOffset, byteLength). 1 with *p, *n
 * set, *hold keeping the buffer alive; 0 when v is neither. The window's
 * numbers come from JS getters a script can redefine, so they are checked
 * against the real buffer, and a window outside it is -1. */
static int fs_bytes(JSContext *ctx, JSValueConst v, const uint8_t **p, size_t *n,
                    JSValue *hold) {
    size_t size = 0;
    *hold = JS_UNDEFINED;
    uint8_t *d = JS_GetArrayBuffer(ctx, &size, v);
    if (d || !JS_HasException(ctx)) {
        *p = d; *n = size; *hold = JS_DupValue(ctx, v);
        return 1;
    }
    JS_FreeValue(ctx, JS_GetException(ctx));
    JSValue buf = JS_GetPropertyStr(ctx, v, "buffer");
    d = JS_GetArrayBuffer(ctx, &size, buf);
    if (!d && JS_HasException(ctx)) {
        JS_FreeValue(ctx, JS_GetException(ctx));
        JS_FreeValue(ctx, buf);
        return 0;
    }
    JSValue o = JS_GetPropertyStr(ctx, v, "byteOffset");
    JSValue l = JS_GetPropertyStr(ctx, v, "byteLength");
    int64_t off = -1, len = -1;
    if (JS_ToInt64(ctx, &off, o) != 0 || JS_ToInt64(ctx, &len, l) != 0)
        JS_FreeValue(ctx, JS_GetException(ctx));
    JS_FreeValue(ctx, o);
    JS_FreeValue(ctx, l);
    if (off < 0 || len < 0 || (uint64_t)off + (uint64_t)len > size) {
        JS_FreeValue(ctx, buf);
        return -1;
    }
    *p = d ? d + off : d; *n = (size_t)len; *hold = buf;
    return 1;
}

int qjs_fs_data(JSContext *ctx, JSValueConst v, const char *fn, const char *path, QjsFsData *d) {
    *d = (QjsFsData){ .hold = JS_UNDEFINED };
    int kind = JS_IsObject(v) ? fs_bytes(ctx, v, &d->p, &d->n, &d->hold) : 0;
    const char *refuse = kind < 0 ? "its byteOffset/byteLength lie outside its buffer"
        : kind == 0 && JS_IsObject(v) ? "content is an object — pass a string "
              "(JSON.stringify(obj) for data) or a Uint8Array/ArrayBuffer for bytes"
        : JS_IsUndefined(v) || JS_IsNull(v) ? "content is null or undefined"
        : NULL;
    if (refuse) {
        JS_ThrowTypeError(ctx, "%s('%.200s'): %s", fn, path, refuse);
        return -1;
    }
    if (kind == 0) {
        d->str = JS_ToCStringLen(ctx, &d->n, v);
        if (!d->str) {
            if (!JS_HasException(ctx)) JS_ThrowTypeError(ctx, "%s: content must be a string", fn);
            return -1;
        }
        d->p = (const uint8_t *)d->str;
    }
    return 0;
}

void qjs_fs_data_free(JSContext *ctx, QjsFsData *d) {
    if (d->str) JS_FreeCString(ctx, d->str);
    JS_FreeValue(ctx, d->hold);
    d->str = NULL;
    d->hold = JS_UNDEFINED;
}

/* ── Rearranging files: rename, copyFile, unlink, mkdir, rmdir, appendFile,
 * exists. Each path a call writes passes the write check first, so a
 * refusal says nothing of what exists there; none takes a callback. */

/* The path argument at argv[i]: a string, required. NULL with a TypeError
 * thrown. Free with JS_FreeCString. */
static const char *arg_req_path(JSContext *ctx, int argc, JSValueConst *argv, int i,
                                const char *usage) {
    if (argc > i && JS_IsString(argv[i])) return JS_ToCString(ctx, argv[i]);
    JS_ThrowTypeError(ctx, "%s: the path is a string", usage);
    return NULL;
}

static JSValue throw_fs2(JSContext *ctx, const char *fn, const char *a, const char *b, int code,
                         int write) {
    return JS_ThrowTypeError(ctx, "%s('%.200s', '%.200s'): %s", fn, a, b, fs_strerror(code, write));
}

static JSValue js_fs_rename(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    JSValueConst none;
    if (arg_opts(ctx, argc, argv, 2, "fs.rename", "undefined", &none)) return JS_EXCEPTION;
    const char *a = arg_req_path(ctx, argc, argv, 0, "fs.rename(from, to)"), *b = NULL;
    if (!a || !(b = arg_req_path(ctx, argc, argv, 1, "fs.rename(from, to)"))) {
        JS_FreeCString(ctx, a);
        return JS_EXCEPTION;
    }
    int rc = sandbox_path_check(a, 1) != 0 || sandbox_path_check(b, 1) != 0 ? FS_EDENIED
           : rename(a, b) != 0 ? -errno : 0;
    JSValue ret = JS_UNDEFINED;
    if (rc == -EXDEV)
        ret = JS_ThrowTypeError(ctx, "fs.rename('%.200s', '%.200s'): they are on different"
                                " filesystems, which a rename cannot cross — fs.copyFile, then"
                                " fs.unlink", a, b);
    else if (rc)
        ret = throw_fs2(ctx, "fs.rename", a, b, rc, 1);
    JS_FreeCString(ctx, a);
    JS_FreeCString(ctx, b);
    return ret;
}

static int copy_stop(void *u) {
    return qjs_past_deadline((JSContext *)u) ? STOP_TIMEOUT : 0;
}

static JSValue js_fs_copyFile(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    JSValueConst none;
    if (arg_opts(ctx, argc, argv, 2, "fs.copyFile", "the bytes copied", &none)) return JS_EXCEPTION;
    const char *a = arg_req_path(ctx, argc, argv, 0, "fs.copyFile(from, to)"), *b = NULL;
    if (!a || !(b = arg_req_path(ctx, argc, argv, 1, "fs.copyFile(from, to)"))) {
        JS_FreeCString(ctx, a);
        return JS_EXCEPTION;
    }
    struct stat st;
    size_t bytes = 0;
    int touched = 0, in = fs_open_read(a, &st);
    int rc = in < 0 ? in : fs_copy_fd(in, b, COPY_MAX, copy_stop, ctx, &bytes, &touched);
    if (in >= 0) close(in);
    JSValue ret;
    if (rc == 0)
        ret = JS_NewFloat64(ctx, (double)bytes);
    else if (rc == STOP_TIMEOUT)
        ret = qjs_throw_timeout(ctx, "fs.copyFile");
    else if (rc == FS_ETOOBIG)
        ret = JS_ThrowRangeError(ctx, "fs.copyFile('%.200s', '%.200s'): over the %u MiB a copy"
                                 " takes; nothing was written", a, b, COPY_MAX >> 20);
    else if (touched)
        ret = JS_ThrowTypeError(ctx, "fs.copyFile('%.200s', '%.200s'): %s while copying into"
                                " it; the file may be incomplete", a, b, fs_strerror(rc, 1));
    else
        ret = throw_fs2(ctx, "fs.copyFile", a, b, rc, in >= 0);
    JS_FreeCString(ctx, a);
    JS_FreeCString(ctx, b);
    return ret;
}

static JSValue js_fs_unlink(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    JSValueConst none;
    if (arg_opts(ctx, argc, argv, 1, "fs.unlink", "undefined", &none)) return JS_EXCEPTION;
    const char *p = arg_req_path(ctx, argc, argv, 0, "fs.unlink(path)");
    if (!p) return JS_EXCEPTION;
    struct stat st;
    int rc = sandbox_path_check(p, 1) != 0 ? FS_EDENIED : lstat(p, &st) != 0 ? -errno
           : S_ISDIR(st.st_mode) ? -EISDIR : unlink(p) != 0 ? -errno : 0;
    JSValue ret = JS_UNDEFINED;
    if (rc == -EISDIR)
        ret = JS_ThrowTypeError(ctx, "fs.unlink('%.200s'): a directory — fs.rmdir removes an"
                                " empty one", p);
    else if (rc)
        ret = throw_fs(ctx, "fs.unlink", p, rc, 1);
    JS_FreeCString(ctx, p);
    return ret;
}

/* mkdir, and with `recursive` each missing directory on the way, every one
 * write-checked before it is made; one that is already a directory is
 * passed. 0, or a negative code. */
static int make_dirs(const char *path, int recursive) {
    if (sandbox_path_check(path, 1) != 0) return FS_EDENIED;
    char p[PATH_MAX];
    if (snprintf(p, sizeof(p), "%s", path) >= (int)sizeof(p)) return -ENAMETOOLONG;
    struct stat st;
    for (char *s = recursive ? p + 1 : p + strlen(p); ; s++) {
        if (*s != '/' && *s != '\0') continue;
        char c = *s;
        *s = '\0';
        int last = c == '\0' || s[1] == '\0';
        if (p[0] && !last && stat(p, &st) == 0 && !S_ISDIR(st.st_mode)) return -ENOTDIR;
        if (p[0] && (stat(p, &st) != 0 || !S_ISDIR(st.st_mode) || (last && !recursive))) {
            if (sandbox_path_check(p, 1) != 0) return FS_EDENIED;
            if (mkdir(p, 0777) != 0 && !(recursive && errno == EEXIST &&
                                         stat(p, &st) == 0 && S_ISDIR(st.st_mode)))
                return -errno;
        }
        *s = c;
        if (last) return 0;
    }
}

static JSValue js_fs_mkdir(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    JSValueConst opts;
    if (arg_opts(ctx, argc, argv, 1, "fs.mkdir", "undefined", &opts)) return JS_EXCEPTION;
    int recursive = 0;
    if (opt_bool(ctx, opts, "fs.mkdir", "recursive", &recursive)) return JS_EXCEPTION;
    const char *p = arg_req_path(ctx, argc, argv, 0, "fs.mkdir(path, {recursive})");
    if (!p) return JS_EXCEPTION;
    int rc = make_dirs(p, recursive);
    JSValue ret = rc ? throw_fs(ctx, "fs.mkdir", p, rc, 1) : JS_UNDEFINED;
    JS_FreeCString(ctx, p);
    return ret;
}

static JSValue js_fs_rmdir(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    JSValueConst none;
    if (arg_opts(ctx, argc, argv, 1, "fs.rmdir", "undefined", &none)) return JS_EXCEPTION;
    const char *p = arg_req_path(ctx, argc, argv, 0, "fs.rmdir(path)");
    if (!p) return JS_EXCEPTION;
    int rc = sandbox_path_check(p, 1) != 0 ? FS_EDENIED : rmdir(p) != 0 ? -errno : 0;
    JSValue ret = JS_UNDEFINED;
    if (rc == -ENOTEMPTY || rc == -EEXIST)
        ret = JS_ThrowTypeError(ctx, "fs.rmdir('%.200s'): not empty — it removes only an empty"
                                " directory: fs.unlink what is in it first", p);
    else if (rc)
        ret = throw_fs(ctx, "fs.rmdir", p, rc, 1);
    JS_FreeCString(ctx, p);
    return ret;
}

/* Appends in place (O_APPEND): unlike writeFile, a write cut off partway
 * leaves what it wrote so far. */
static JSValue js_fs_appendFile(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    JSValueConst none;
    if (arg_opts(ctx, argc, argv, 2, "fs.appendFile", "the bytes written", &none)) return JS_EXCEPTION;
    const char *p = arg_req_path(ctx, argc, argv, 0, "fs.appendFile(path, data)");
    if (!p) return JS_EXCEPTION;
    QjsFsData d;
    if (qjs_fs_data(ctx, argc > 1 ? argv[1] : JS_UNDEFINED, "fs.appendFile", p, &d) != 0) {
        JS_FreeCString(ctx, p);
        return JS_EXCEPTION;
    }
    int fd = fs_open_write(p, O_CREAT | O_APPEND, 0666);
    int rc = fd < 0 ? fd : fs_write_all(fd, d.p, d.n);
    if (fd >= 0 && close(fd) != 0 && !rc) rc = -errno;
    JSValue ret = rc ? throw_fs(ctx, "fs.appendFile", p, rc, 1) : JS_NewFloat64(ctx, (double)d.n);
    qjs_fs_data_free(ctx, &d);
    JS_FreeCString(ctx, p);
    return ret;
}

/* false for a path the sandbox refuses as well as for one that is not
 * there: which of the two is not said. Follows symlinks, as stat does. */
static JSValue js_fs_exists(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    JSValueConst none;
    if (arg_opts(ctx, argc, argv, 1, "fs.exists", "true or false", &none)) return JS_EXCEPTION;
    const char *p = arg_req_path(ctx, argc, argv, 0, "fs.exists(path)");
    if (!p) return JS_EXCEPTION;
    struct stat st;
    int yes = sandbox_path_check(p, 0) == 0 && stat(p, &st) == 0;
    JS_FreeCString(ctx, p);
    return JS_NewBool(ctx, yes);
}

void qjs_fs_register(JSContext *ctx, JSValueConst fs) {
    JS_SetPropertyStr(ctx, fs, "edit", JS_NewCFunction(ctx, js_fs_edit, "edit", 3));
    JS_SetPropertyStr(ctx, fs, "find", JS_NewCFunction(ctx, js_fs_find, "find", 2));
    JS_SetPropertyStr(ctx, fs, "grep", JS_NewCFunction(ctx, js_fs_grep, "grep", 3));
    static const struct { const char *name, *sync; JSCFunction *fn; int len; } verbs[] = {
        { "rename", "renameSync", js_fs_rename, 2 },
        { "copyFile", "copyFileSync", js_fs_copyFile, 2 },
        { "unlink", "unlinkSync", js_fs_unlink, 1 },
        { "mkdir", "mkdirSync", js_fs_mkdir, 2 },
        { "rmdir", "rmdirSync", js_fs_rmdir, 1 },
        { "appendFile", "appendFileSync", js_fs_appendFile, 2 },
        { "exists", "existsSync", js_fs_exists, 1 },
    };
    for (size_t i = 0; i < sizeof(verbs) / sizeof(verbs[0]); i++) {
        JS_SetPropertyStr(ctx, fs, verbs[i].name,
                          JS_NewCFunction(ctx, verbs[i].fn, verbs[i].name, verbs[i].len));
        JS_SetPropertyStr(ctx, fs, verbs[i].sync,
                          JS_NewCFunction(ctx, verbs[i].fn, verbs[i].sync, verbs[i].len));
    }
}
