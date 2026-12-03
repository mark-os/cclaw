#ifndef CCLAW_QJS_HTTP_H
#define CCLAW_QJS_HTTP_H

#include "qjs_helpers.h"

/* http_request for js_eval (src/qjs_http.c). Its secrets and egress are
 * set by qjs_host_set_secrets / qjs_host_set_egress (qjs_helpers.h). */
void qjs_http_register(JSContext *ctx);

#endif
