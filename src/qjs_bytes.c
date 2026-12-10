#define _GNU_SOURCE
#include "qjs_bytes.h"
#include "fs_ops.h"
#include <errno.h>
#include <string.h>
#include <unistd.h>

static void ab_free(JSRuntime *rt, void *opaque, void *ptr) {
    (void)opaque;
    js_free_rt(rt, ptr);
}

JSValue qjs_new_uint8array_adopt(JSContext *ctx, uint8_t *buf, size_t len) {
    JSValue ab = JS_NewArrayBuffer(ctx, buf, len, ab_free, NULL, 0);
    if (JS_IsException(ab)) { js_free(ctx, buf); return ab; }
    /* The constructor reads argv[1] and argv[2] whatever argc says. */
    JSValueConst args[3] = { ab, JS_NewInt32(ctx, 0), JS_UNDEFINED };
    JSValue ta = JS_NewTypedArray(ctx, 3, args, JS_TYPED_ARRAY_UINT8);
    JS_FreeValue(ctx, ab);
    return ta;
}

JSValue qjs_new_uint8array_copy(JSContext *ctx, const void *p, size_t n) {
    uint8_t *b = js_malloc(ctx, n ? n : 1);
    if (!b) return JS_EXCEPTION;
    if (n) memcpy(b, p, n);
    return qjs_new_uint8array_adopt(ctx, b, n);
}

int qjs_get_bytes(JSContext *ctx, JSValueConst v, QjsBytes *b) {
    size_t size = 0;
    *b = (QjsBytes){ .buf = JS_UNDEFINED };
    if (!JS_IsObject(v)) return 0;
    if (JS_GetArrayBuffer(ctx, &size, v) || !JS_HasException(ctx)) {
        b->buf = JS_DupValue(ctx, v);
        b->len = size;
        return 1;
    }
    JS_FreeValue(ctx, JS_GetException(ctx));
    JSValue buf = JS_GetPropertyStr(ctx, v, "buffer");
    if (!JS_GetArrayBuffer(ctx, &size, buf) && JS_HasException(ctx)) {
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
    /* The buffer is measured after those two reads, not before: they are
     * getters a script can redefine, and one that detaches or shrinks the
     * buffer must find the window checked against what is left of it. */
    if (!JS_GetArrayBuffer(ctx, &size, buf) && JS_HasException(ctx)) {
        JS_FreeValue(ctx, JS_GetException(ctx));
        size = 0;
        len = -1;
    }
    if (off < 0 || len < 0 || (uint64_t)off + (uint64_t)len > size) {
        JS_FreeValue(ctx, buf);
        return -1;
    }
    b->buf = buf;
    b->off = (size_t)off;
    b->len = (size_t)len;
    return 1;
}

const uint8_t *qjs_bytes_ptr(JSContext *ctx, const QjsBytes *b) {
    size_t size = 0;
    const uint8_t *d = JS_GetArrayBuffer(ctx, &size, b->buf);
    if (!d && JS_HasException(ctx)) return NULL;    /* detached: its TypeError */
    if (b->off + b->len > size) {
        JS_ThrowTypeError(ctx, "the buffer was resized while its bytes were being read");
        return NULL;
    }
    return d ? d + b->off : (const uint8_t *)"";
}

void qjs_bytes_free(JSContext *ctx, QjsBytes *b) {
    JS_FreeValue(ctx, b->buf);
    b->buf = JS_UNDEFINED;
}

const char *qjs_to_utf8(JSContext *ctx, JSValueConst v, size_t *len) {
    const char *s = JS_ToCStringLen(ctx, len, v);
    if (!s) return NULL;
    /* A lone surrogate comes out as ED A0..BF xx, which no valid UTF-8 has.
     * Only a wide string can hold one, and QuickJS converts a wide string
     * into a buffer of its own, so it may be rewritten in place: U+FFFD is
     * the same three bytes long. */
    char *w = (char *)s;
    for (size_t i = 0; i + 2 < *len; i++)
        if ((unsigned char)w[i] == 0xED && (unsigned char)w[i + 1] >= 0xA0) {
            w[i] = (char)0xEF; w[i + 1] = (char)0xBF; w[i + 2] = (char)0xBD;
            i += 2;
        }
    return s;
}

/* ── UTF-8 decoding (RFC 3629, WHATWG error handling) ────────────────
 * One sequence at s[i]: its length when well formed, else 0 with *bad the
 * bytes an error replaces — the maximal subpart: a byte that cannot follow
 * is not consumed, and is read again as the start of the next sequence. */
static size_t utf8_seq(const uint8_t *s, size_t n, size_t i, size_t *bad) {
    unsigned c = s[i];
    if (c < 0x80) return 1;
    size_t need;
    unsigned lo = 0x80, hi = 0xBF;
    if (c >= 0xC2 && c <= 0xDF) need = 1;
    else if (c >= 0xE0 && c <= 0xEF) { need = 2; if (c == 0xE0) lo = 0xA0; if (c == 0xED) hi = 0x9F; }
    else if (c >= 0xF0 && c <= 0xF4) { need = 3; if (c == 0xF0) lo = 0x90; if (c == 0xF4) hi = 0x8F; }
    else { *bad = 1; return 0; }
    for (size_t j = 1; j <= need; j++) {
        if (i + j >= n || s[i + j] < lo || s[i + j] > hi) { *bad = j; return 0; }
        lo = 0x80; hi = 0xBF;
    }
    return need + 1;
}

/* The offset of the first malformed sequence, or n when there is none. */
static size_t utf8_check(const uint8_t *s, size_t n) {
    size_t i = 0, bad;
    while (i < n) {
        while (i < n && s[i] < 0x80) i++;
        if (i == n) break;
        size_t k = utf8_seq(s, n, i, &bad);
        if (!k) return i;
        i += k;
    }
    return n;
}

static JSValue utf8_decode(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    if (argc < 1 || JS_IsUndefined(argv[0])) return JS_NewString(ctx, "");
    QjsBytes b;
    int kind = qjs_get_bytes(ctx, argv[0], &b);
    if (kind <= 0)
        return JS_ThrowTypeError(ctx, kind < 0
            ? "TextDecoder.decode: its byteOffset/byteLength lie outside its buffer"
            : "TextDecoder.decode: input is a Uint8Array, ArrayBuffer or DataView"
              " (a string is already text)");
    int fatal = argc > 1 && JS_ToBool(ctx, argv[1]);
    int keep_bom = argc > 2 && JS_ToBool(ctx, argv[2]);
    const uint8_t *p = qjs_bytes_ptr(ctx, &b);
    size_t n = b.len;
    if (!p) { qjs_bytes_free(ctx, &b); return JS_EXCEPTION; }
    if (!keep_bom && n >= 3 && p[0] == 0xEF && p[1] == 0xBB && p[2] == 0xBF) { p += 3; n -= 3; }
    size_t at = fatal ? utf8_check(p, n) : n;
    JSValue ret = at < n ? JS_ThrowTypeError(ctx, "TextDecoder: invalid UTF-8 at byte %zu", at)
                         : qjs_new_string_utf8(ctx, p, n);
    qjs_bytes_free(ctx, &b);
    return ret;
}

JSValue qjs_new_string_utf8(JSContext *ctx, const uint8_t *p, size_t n) {
    if (utf8_check(p, n) == n) return JS_NewStringLen(ctx, (const char *)p, n);
    /* Each bad byte becomes at most three: U+FFFD. */
    uint8_t *o = n <= SIZE_MAX / 3 ? js_malloc(ctx, n * 3) : NULL;
    if (!o) return JS_ThrowOutOfMemory(ctx);
    size_t w = 0, bad;
    for (size_t i = 0; i < n; ) {
        size_t k = utf8_seq(p, n, i, &bad);
        if (k) { memcpy(o + w, p + i, k); w += k; i += k; continue; }
        o[w++] = 0xEF; o[w++] = 0xBF; o[w++] = 0xBD;
        i += bad;
    }
    JSValue ret = JS_NewStringLen(ctx, (const char *)o, w);
    js_free(ctx, o);
    return ret;
}

static JSValue utf8_encode(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    if (argc < 1 || JS_IsUndefined(argv[0])) return qjs_new_uint8array_copy(ctx, "", 0);
    size_t n = 0;
    const char *s = qjs_to_utf8(ctx, argv[0], &n);
    if (!s) return JS_EXCEPTION;
    JSValue ret = qjs_new_uint8array_copy(ctx, s, n);
    JS_FreeCString(ctx, s);
    return ret;
}

void qjs_bytes_register(JSContext *ctx) {
    JSValue g = JS_GetGlobalObject(ctx), u = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, u, "encode", JS_NewCFunction(ctx, utf8_encode, "encode", 1));
    JS_SetPropertyStr(ctx, u, "decode", JS_NewCFunction(ctx, utf8_decode, "decode", 3));
    JS_SetPropertyStr(ctx, g, "__utf8", u);
    JS_FreeValue(ctx, g);
}

/* ── Reading a byte range of a file ─────────────────────────────────── */

#define READ_STEP (1u << 20)   /* the deadline is checked between steps */

int qjs_read_bytes(JSContext *ctx, int fd, const struct stat *st, int64_t offset,
                   int64_t length, size_t cap, JSValue *out) {
    /* st_size is 0 for a /proc-style file that has content: read to EOF. */
    int sized = st->st_size > 0;
    uint64_t want = length >= 0 ? (uint64_t)length : UINT64_MAX;
    if (sized) {
        uint64_t left = (uint64_t)st->st_size > (uint64_t)offset
                      ? (uint64_t)st->st_size - (uint64_t)offset : 0;
        if (want > left) want = left;
        if (want > cap) return FS_ETOOBIG;
    } else if (want > (uint64_t)cap + 1) {
        want = (uint64_t)cap + 1;   /* one past the cap proves it is over */
    }
    size_t size = sized ? (size_t)want : want < READ_STEP ? (size_t)want : READ_STEP;
    uint8_t *b = js_malloc(ctx, size ? size : 1);
    if (!b) return -ENOMEM;
    size_t got = 0;
    int rc = 0;
    while (got < want) {
        if (got == size) {
            size_t ns = size + READ_STEP < want ? size + READ_STEP : (size_t)want;
            uint8_t *nb = js_realloc(ctx, b, ns);
            if (!nb) { rc = -ENOMEM; break; }
            b = nb;
            size = ns;
        }
        size_t ask = size - got < READ_STEP ? size - got : READ_STEP;
        ssize_t r = pread(fd, b + got, ask, (off_t)offset + (off_t)got);
        if (r < 0 && errno == EINTR) continue;
        if (r < 0) { rc = -errno; break; }
        if (r == 0) break;
        got += (size_t)r;
        if (qjs_past_deadline(ctx)) { rc = -ETIME; break; }
    }
    if (!rc && got > cap) rc = FS_ETOOBIG;
    if (rc) { js_free(ctx, b); return rc; }
    *out = qjs_new_uint8array_adopt(ctx, b, got);
    return JS_IsException(*out) ? -ENOMEM : 0;
}
