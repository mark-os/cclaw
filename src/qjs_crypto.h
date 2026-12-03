#ifndef CCLAW_QJS_CRYPTO_H
#define CCLAW_QJS_CRYPTO_H

#include "qjs_helpers.h"

/* The js_eval `crypto` global (src/qjs_crypto.c): hash, hashFile, hmac,
 * randomBytes, randomUUID, timingSafeEqual; the prelude adds
 * getRandomValues. Synchronous. It never resolves {{SECRET:...}}: a
 * placeholder is hashed as the text it is. */
void qjs_crypto_register(JSContext *ctx);

#endif
