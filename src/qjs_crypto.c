#define _GNU_SOURCE
#include "qjs_crypto.h"
#include "qjs_bytes.h"
#include "fs_ops.h"
#include "monocypher.h"
#include "sha256.h"
#include "util.h"
#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

/* {{SECRET:...}} is deliberately not resolved anywhere in this file. A
 * script holding a placeholder (from a file it runs) must not be able to
 * turn it into a digest or a signature of the secret: the only place a
 * placeholder becomes its value in the child is http_request, where the
 * secret's host binding is enforced. */

#define RANDOM_MAX 65536

enum { ALG_SHA256, ALG_BLAKE2B, ALG_BLAKE2B_256 };
enum { ENC_HEX, ENC_BASE64, ENC_BASE64URL, ENC_BYTES };

typedef struct {
    int alg;
    union { Sha256 sha; crypto_blake2b_ctx b2; } u;
} Hasher;

static void hasher_init(Hasher *h, int alg) {
    h->alg = alg;
    if (alg == ALG_SHA256) sha256_init(&h->u.sha);
    else crypto_blake2b_init(&h->u.b2, alg == ALG_BLAKE2B ? 64 : 32);
}

static void hasher_update(Hasher *h, const void *p, size_t n) {
    if (h->alg == ALG_SHA256) sha256_update(&h->u.sha, p, n);
    else crypto_blake2b_update(&h->u.b2, p, n);
}

/* The digest into out (64 bytes of room); its length. */
static size_t hasher_final(Hasher *h, uint8_t *out) {
    if (h->alg == ALG_SHA256) { sha256_final(&h->u.sha, out); return SHA256_LEN; }
    size_t n = h->alg == ALG_BLAKE2B ? 64 : 32;
    crypto_blake2b_final(&h->u.b2, out);
    return n;
}

/* alg, case and '-'/'_' ignored ('SHA-256' is sha256). -1 with a
 * RangeError thrown naming what there is. */
static int arg_alg(JSContext *ctx, JSValueConst v, const char *fn, int hmac) {
    const char *s = JS_IsString(v) ? JS_ToCString(ctx, v) : NULL;
    char a[24] = "";
    size_t k = 0;
    for (const char *p = s; p && *p && k < sizeof(a) - 1; p++)
        if (*p != '-' && *p != '_') a[k++] = (char)tolower((unsigned char)*p);
    a[k] = '\0';
    int alg = !strcmp(a, "sha256") ? ALG_SHA256
            : hmac ? -1
            : !strcmp(a, "blake2b") || !strcmp(a, "blake2b512") ? ALG_BLAKE2B
            : !strcmp(a, "blake2b256") ? ALG_BLAKE2B_256 : -1;
    if (alg < 0)
        JS_ThrowRangeError(ctx, "%s: algorithm '%.30s' is not available — %s", fn,
                           s ? s : "?", hmac ? "'sha256' only"
                                             : "'sha256', 'blake2b' or 'blake2b-256'");
    if (s) JS_FreeCString(ctx, s);
    return alg;
}

/* enc: 'hex' (default), 'base64', 'base64url' (no padding) or 'bytes'. */
static int arg_enc(JSContext *ctx, int argc, JSValueConst *argv, int i, const char *fn) {
    if (argc <= i || JS_IsUndefined(argv[i])) return ENC_HEX;
    const char *s = JS_IsString(argv[i]) ? JS_ToCString(ctx, argv[i]) : NULL;
    int enc = !s ? -1 : !strcmp(s, "hex") ? ENC_HEX : !strcmp(s, "base64") ? ENC_BASE64
            : !strcmp(s, "base64url") ? ENC_BASE64URL : !strcmp(s, "bytes") ? ENC_BYTES : -1;
    if (enc < 0)
        JS_ThrowRangeError(ctx, "%s: the encoding is 'hex' (the default), 'base64', 'base64url'"
                           " or 'bytes', not '%.30s'", fn, s ? s : "?");
    if (s) JS_FreeCString(ctx, s);
    return enc;
}

/* A string (as UTF-8, lone surrogates U+FFFD) or bytes. 0 with *p, *n set
 * (release with data_free), or -1 with a TypeError thrown. */
typedef struct { const char *str; size_t n; QjsBytes bytes; } Data;

static int arg_data(JSContext *ctx, JSValueConst v, const char *fn, const char *what, Data *d) {
    *d = (Data){ .bytes = { .buf = JS_UNDEFINED } };
    if (JS_IsString(v)) {
        d->str = qjs_to_utf8(ctx, v, &d->n);
        return d->str ? 0 : -1;
    }
    int k = qjs_get_bytes(ctx, v, &d->bytes);
    d->n = d->bytes.len;
    if (k > 0) return 0;
    JS_ThrowTypeError(ctx, k < 0 ? "%s: %s: its byteOffset/byteLength lie outside its buffer"
                                 : "%s: %s is a string or a Uint8Array/ArrayBuffer/DataView",
                      fn, what);
    return -1;
}

/* d's bytes, once every argument of the call has been read (reading one can
 * run script code that frees another's buffer). NULL with the error thrown. */
static const uint8_t *data_ptr(JSContext *ctx, const Data *d) {
    return d->str ? (const uint8_t *)d->str : qjs_bytes_ptr(ctx, &d->bytes);
}

static void data_free(JSContext *ctx, Data *d) {
    if (d->str) JS_FreeCString(ctx, d->str);
    qjs_bytes_free(ctx, &d->bytes);
}

/* The digest as the script asked for it. */
static JSValue encode(JSContext *ctx, const uint8_t *d, size_t n, int enc) {
    if (enc == ENC_HEX) {
        char hex[2 * 64 + 1];
        for (size_t i = 0; i < n; i++) snprintf(hex + 2 * i, 3, "%02x", d[i]);
        return JS_NewStringLen(ctx, hex, 2 * n);
    }
    JSValue u = qjs_new_uint8array_copy(ctx, d, n);
    if (enc == ENC_BYTES || JS_IsException(u)) return u;
    /* Base64 is QuickJS's own Uint8Array.prototype.toBase64. */
    JSValue f = JS_GetPropertyStr(ctx, u, "toBase64"), o = JS_NewObject(ctx);
    if (enc == ENC_BASE64URL) {
        JS_SetPropertyStr(ctx, o, "alphabet", JS_NewString(ctx, "base64url"));
        JS_SetPropertyStr(ctx, o, "omitPadding", JS_TRUE);
    }
    JSValue r = JS_Call(ctx, f, u, 1, (JSValueConst *)&o);
    JS_FreeValue(ctx, o);
    JS_FreeValue(ctx, f);
    JS_FreeValue(ctx, u);
    return r;
}

static JSValue js_hash(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    const char *fn = "crypto.hash";
    if (argc < 2) return JS_ThrowTypeError(ctx, "crypto.hash(alg, data, enc?): data is missing");
    int alg = arg_alg(ctx, argv[0], fn, 0), enc = alg < 0 ? -1 : arg_enc(ctx, argc, argv, 2, fn);
    Data d;
    if (enc < 0 || arg_data(ctx, argv[1], fn, "data", &d)) return JS_EXCEPTION;
    const uint8_t *p = data_ptr(ctx, &d);
    if (!p) { data_free(ctx, &d); return JS_EXCEPTION; }
    Hasher h;
    uint8_t out[64];
    hasher_init(&h, alg);
    hasher_update(&h, p, d.n);
    size_t len = hasher_final(&h, out);
    data_free(ctx, &d);
    return encode(ctx, out, len, enc);
}

/* Streams the file in fixed memory, so it may be of any size: what bounds
 * it is the call's deadline, checked every MiB. */
#define HASH_CHUNK (16 * 1024)

static JSValue js_hash_file(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    const char *fn = "crypto.hashFile";
    if (argc < 2 || !JS_IsString(argv[1]))
        return JS_ThrowTypeError(ctx, "crypto.hashFile(alg, path, enc?): path is a string");
    int alg = arg_alg(ctx, argv[0], fn, 0), enc = alg < 0 ? -1 : arg_enc(ctx, argc, argv, 2, fn);
    if (enc < 0) return JS_EXCEPTION;
    const char *path = JS_ToCString(ctx, argv[1]);
    if (!path) return JS_EXCEPTION;
    struct stat st;
    int fd = fs_open_read(path, &st), rc = fd < 0 ? fd : 0;
    Hasher h;
    hasher_init(&h, alg);
    uint8_t buf[HASH_CHUNK];
    for (unsigned chunk = 1; !rc; chunk++) {
        ssize_t r = fs_read_upto(fd, (char *)buf, sizeof(buf));
        if (r < 0) { rc = (int)r; break; }
        hasher_update(&h, buf, (size_t)r);
        if ((size_t)r < sizeof(buf)) break;
        if (chunk % 64 == 0 && qjs_past_deadline(ctx)) rc = -ETIME;
    }
    if (fd >= 0) close(fd);
    uint8_t out[64];
    size_t len = hasher_final(&h, out);
    JSValue ret = rc == -ETIME ? qjs_throw_timeout(ctx, fn)
                : rc ? JS_ThrowTypeError(ctx, "%s('%.200s'): %s", fn, path, fs_strerror(rc, 0))
                : encode(ctx, out, len, enc);
    JS_FreeCString(ctx, path);
    return ret;
}

static JSValue js_hmac(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    const char *fn = "crypto.hmac";
    if (argc < 3)
        return JS_ThrowTypeError(ctx, "crypto.hmac(alg, key, data, enc?): key and data are needed");
    int enc = arg_alg(ctx, argv[0], fn, 1) < 0 ? -1 : arg_enc(ctx, argc, argv, 3, fn);
    Data dk, dd;
    if (enc < 0 || arg_data(ctx, argv[1], fn, "key", &dk)) return JS_EXCEPTION;
    if (arg_data(ctx, argv[2], fn, "data", &dd)) { data_free(ctx, &dk); return JS_EXCEPTION; }
    const uint8_t *k = data_ptr(ctx, &dk), *p = k ? data_ptr(ctx, &dd) : NULL;
    uint8_t out[SHA256_LEN];
    if (p) hmac_sha256(k, dk.n, p, dd.n, out);
    data_free(ctx, &dk);
    data_free(ctx, &dd);
    if (!p) return JS_EXCEPTION;
    JSValue r = encode(ctx, out, sizeof(out), enc);
    crypto_wipe(out, sizeof(out));
    return r;
}

static JSValue js_random_bytes(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    double d = -1;
    if (argc < 1 || !JS_IsNumber(argv[0]) || JS_ToFloat64(ctx, &d, argv[0]) ||
        d != (double)(int64_t)d || d < 0 || d > RANDOM_MAX)
        return JS_ThrowRangeError(ctx, "crypto.randomBytes(n): n is a whole number from 0 to %d",
                                  RANDOM_MAX);
    size_t n = (size_t)d;
    uint8_t *b = js_malloc(ctx, n ? n : 1);
    if (!b) return JS_EXCEPTION;
    if (n && util_random(b, n) != 0) {
        js_free(ctx, b);
        return JS_ThrowTypeError(ctx, "crypto.randomBytes: the system gave no random bytes");
    }
    return qjs_new_uint8array_adopt(ctx, b, n);
}

static JSValue js_random_uuid(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val; (void)argc; (void)argv;
    uint8_t b[16];
    if (util_random(b, sizeof(b)) != 0)
        return JS_ThrowTypeError(ctx, "crypto.randomUUID: the system gave no random bytes");
    b[6] = (uint8_t)((b[6] & 0x0f) | 0x40);   /* version 4 */
    b[8] = (uint8_t)((b[8] & 0x3f) | 0x80);   /* RFC 9562 variant */
    char s[37];
    snprintf(s, sizeof(s), "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
             b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8], b[9], b[10], b[11], b[12],
             b[13], b[14], b[15]);
    return JS_NewString(ctx, s);
}

/* false for different lengths (the length is not secret); otherwise every
 * byte is compared, whatever differs first. */
static JSValue js_timing_safe_equal(JSContext *ctx, JSValueConst this_val, int argc,
                                    JSValueConst *argv) {
    (void)this_val;
    const char *fn = "crypto.timingSafeEqual";
    if (argc < 2) return JS_ThrowTypeError(ctx, "crypto.timingSafeEqual(a, b): two values to compare");
    Data da, db;
    if (arg_data(ctx, argv[0], fn, "a", &da)) return JS_EXCEPTION;
    if (arg_data(ctx, argv[1], fn, "b", &db)) { data_free(ctx, &da); return JS_EXCEPTION; }
    const uint8_t *a = data_ptr(ctx, &da), *b = a ? data_ptr(ctx, &db) : NULL;
    unsigned diff = da.n != db.n;
    if (b && da.n == db.n)
        for (size_t i = 0; i < da.n; i++) diff |= (unsigned)(a[i] ^ b[i]);
    data_free(ctx, &da);
    data_free(ctx, &db);
    return b ? JS_NewBool(ctx, diff == 0) : JS_EXCEPTION;
}

void qjs_crypto_register(JSContext *ctx) {
    static const struct { const char *name; JSCFunction *fn; int len; } fns[] = {
        { "hash", js_hash, 3 },
        { "hashFile", js_hash_file, 3 },
        { "hmac", js_hmac, 4 },
        { "randomBytes", js_random_bytes, 1 },
        { "randomUUID", js_random_uuid, 0 },
        { "timingSafeEqual", js_timing_safe_equal, 2 },
    };
    JSValue g = JS_GetGlobalObject(ctx), c = JS_NewObject(ctx);
    for (size_t i = 0; i < sizeof(fns) / sizeof(fns[0]); i++)
        JS_SetPropertyStr(ctx, c, fns[i].name, JS_NewCFunction(ctx, fns[i].fn, fns[i].name, fns[i].len));
    JS_SetPropertyStr(ctx, g, "crypto", c);
    JS_FreeValue(ctx, g);
}
