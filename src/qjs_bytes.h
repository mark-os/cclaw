#ifndef CCLAW_QJS_BYTES_H
#define CCLAW_QJS_BYTES_H

/* Bytes between C and a js_eval script: one way to hand a buffer to JS as a
 * Uint8Array, one way to take the bytes of an ArrayBuffer / typed array /
 * DataView, a string's UTF-8, and the UTF-8 codec behind TextEncoder and
 * TextDecoder. */

#include "qjs_helpers.h"
#include <stddef.h>
#include <stdint.h>
#include <sys/stat.h>

/* buf, which must come from js_malloc(ctx, ...), as a new Uint8Array of len
 * bytes, without a copy. js_malloc is what makes the bytes count against the
 * runtime's memory limit: a malloc'd buffer handed to JS_NewArrayBuffer is
 * never counted, and a script could hold far more than the heap cap. buf is
 * freed on failure (JS_NewArrayBuffer does not free it then). */
JSValue qjs_new_uint8array_adopt(JSContext *ctx, uint8_t *buf, size_t len);

/* A copy of n bytes as a new Uint8Array (js_malloc + adopt). */
JSValue qjs_new_uint8array_copy(JSContext *ctx, const void *p, size_t n);

/* The bytes in an ArrayBuffer itself, or in the window a typed array or a
 * DataView has on one. 1 with *p, *n set and *hold keeping the buffer alive
 * (free it with JS_FreeValue); 0 when v is none of these (nothing thrown);
 * -1 when its byteOffset/byteLength (getters a script can redefine) lie
 * outside the real buffer. *p may be NULL when *n is 0. */
int qjs_get_bytes(JSContext *ctx, JSValueConst v, const uint8_t **p, size_t *n, JSValue *hold);

/* v converted to a string, as UTF-8: JS_ToCStringLen, with each lone
 * surrogate (which QuickJS keeps, as an invalid three-byte sequence) made
 * U+FFFD, as TextEncoder does. Free with JS_FreeCString. NULL with an
 * exception pending. */
const char *qjs_to_utf8(JSContext *ctx, JSValueConst v, size_t *len);

/* n bytes of UTF-8 as a new string, each malformed sequence U+FFFD (the
 * WHATWG rule TextDecoder follows). QuickJS's own JS_NewStringLen drops the
 * byte it cannot decode instead, so text from outside (a file, a database
 * column) comes in through this. */
JSValue qjs_new_string_utf8(JSContext *ctx, const uint8_t *p, size_t n);

/* Read up to `length` bytes (negative: to the end) at `offset` of an open
 * regular file into a new Uint8Array. Past the end is empty. More than cap
 * bytes is FS_ETOOBIG, decided before anything is read when st_size already
 * says so. 0 with *out set, or a negative code: an fs_ops code, -ETIME for
 * the call's deadline, -ENOMEM with the exception pending. */
int qjs_read_bytes(JSContext *ctx, int fd, const struct stat *st, int64_t offset,
                   int64_t length, size_t cap, JSValue *out);

/* The hidden natives behind the prelude's TextEncoder and TextDecoder. */
void qjs_bytes_register(JSContext *ctx);

#endif
