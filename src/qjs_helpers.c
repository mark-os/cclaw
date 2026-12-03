#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "qjs_helpers.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

int64_t qjs_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* Called by QuickJS every 10,000 jumps/calls: a clock read is cheap there. */
static int qjs_interrupt_handler(JSRuntime *rt, void *opaque) {
    (void)rt;
    QjsRuntime *qrt = (QjsRuntime *)opaque;
    if (qrt->deadline_ms == QJS_NO_DEADLINE || qjs_now_ms() < qrt->deadline_ms) return 0;
    qrt->timed_out = 1;
    return 1;
}

QjsRuntime *qjs_runtime_create(size_t memory_limit) {
    QjsRuntime *qrt = calloc(1, sizeof(QjsRuntime));
    if (!qrt) return NULL;

    qrt->rt = JS_NewRuntime();
    if (!qrt->rt) { free(qrt); return NULL; }

    if (memory_limit > 0)
        JS_SetMemoryLimit(qrt->rt, memory_limit);
    qrt->memory_limit = memory_limit;
    JS_SetInterruptHandler(qrt->rt, qjs_interrupt_handler, qrt);
    JS_SetRuntimeOpaque(qrt->rt, qrt);   /* natives find the deadline */
    return qrt;
}

void qjs_runtime_destroy(QjsRuntime *qrt) {
    if (!qrt) return;
    JS_FreeRuntime(qrt->rt);
    free(qrt);
}

void qjs_set_deadline(QjsRuntime *qrt, int64_t monotonic_ms) {
    if (qrt) qrt->deadline_ms = monotonic_ms;
}

int qjs_seconds_left(JSContext *ctx) {
    QjsRuntime *qrt = JS_GetRuntimeOpaque(JS_GetRuntime(ctx));
    if (!qrt || qrt->deadline_ms == QJS_NO_DEADLINE) return INT32_MAX;
    int64_t left = (qrt->deadline_ms - qjs_now_ms()) / 1000;
    return left < 1 ? 0 : left > INT32_MAX ? INT32_MAX : (int)left;
}

int64_t qjs_ms_left(JSContext *ctx) {
    QjsRuntime *qrt = JS_GetRuntimeOpaque(JS_GetRuntime(ctx));
    if (!qrt || qrt->deadline_ms == QJS_NO_DEADLINE) return INT64_MAX;
    return qrt->deadline_ms - qjs_now_ms();
}

int qjs_past_deadline(JSContext *ctx) {
    QjsRuntime *qrt = JS_GetRuntimeOpaque(JS_GetRuntime(ctx));
    return qrt && qrt->deadline_ms != QJS_NO_DEADLINE && qjs_now_ms() >= qrt->deadline_ms;
}

JSValue qjs_throw_timeout(JSContext *ctx, const char *who) {
    QjsRuntime *qrt = JS_GetRuntimeOpaque(JS_GetRuntime(ctx));
    if (qrt) qrt->timed_out = 1;
    return JS_ThrowInternalError(ctx, "%s: execution timed out (no time left in this call)", who);
}

JSContext *qjs_context_create(QjsRuntime *qrt) {
    return qrt ? JS_NewContext(qrt->rt) : NULL;
}

char *qjs_eval_to_string(JSContext *ctx, const char *code, const char *filename) {
    if (!ctx || !code) return NULL;
    JSValue val = JS_Eval(ctx, code, strlen(code), filename ? filename : "<eval>",
                          JS_EVAL_TYPE_GLOBAL);
    if (!JS_IsException(val))
        val = qjs_resolve(ctx, val);   /* drain microtasks; await/unwrap promise */
    if (JS_IsException(val))
        return qjs_get_exception_string(ctx);

    const char *str = JS_ToCString(ctx, val);
    JS_FreeValue(ctx, val);
    if (!str) return NULL;
    char *result = strdup(str);
    JS_FreeCString(ctx, str);
    return result;
}

char *qjs_get_exception_string(JSContext *ctx) {
    if (!ctx) return NULL;
    JSValue exc = JS_GetException(ctx);
    const char *str = JS_ToCString(ctx, exc);
    JS_FreeValue(ctx, exc);
    if (!str) return NULL;
    char *result = strdup(str);
    JS_FreeCString(ctx, str);
    return result;
}

JSValue qjs_resolve(JSContext *ctx, JSValue val) {
    JSRuntime *rt = JS_GetRuntime(ctx);

    /* Drain the whole microtask queue (js_std_loop's inner loop): runs every
     * pending job and settles all promise chains. A side job that throws leaves
     * its exception pending on the realm context — report and clear it so it
     * can't poison the unwrap or the caller, then keep draining. */
    for (;;) {
        int err = JS_ExecutePendingJob(rt, NULL);
        if (err == 0) break;
        if (err < 0) {
            char *msg = qjs_get_exception_string(ctx);
            /* stderr on purpose: in the qjs_eval child stderr is captured into
             * the tool result, so the model sees the job error. */
            if (msg) { fprintf(stderr, "[qjs] job error: %s\n", msg); free(msg); }
        }
    }

    /* Unwrap the now-settled top-level promise (js_std_await's terminal cases).
     * JS_PromiseState returns -1 for non-promise values, so -1 and a still-
     * pending 0 both fall through unchanged. */
    switch (JS_PromiseState(ctx, val)) {
    case JS_PROMISE_FULFILLED: {
        /* JS_PromiseResult already returns a new ref — transfer it, don't re-dup. */
        JSValue result = JS_PromiseResult(ctx, val);
        JS_FreeValue(ctx, val);
        return result;
    }
    case JS_PROMISE_REJECTED: {
        /* Re-throw the reason so the caller's normal exception path reports it. */
        JSValue exc = JS_Throw(ctx, JS_PromiseResult(ctx, val));
        JS_FreeValue(ctx, val);
        return exc;
    }
    default:
        return val;
    }
}

/* JSON from C bytes (NUL-terminated at len) without a JS string of the
 * text: about half the peak heap of JSON.parse on a string, which holds the
 * text twice over (UTF-16, then back to UTF-8) beside the tree. A syntax
 * error names `who` (the call and its path or URL) and where the text
 * failed; anything else (out of memory, the deadline) passes unchanged. */
JSValue qjs_parse_json_bytes(JSContext *ctx, const char *buf, size_t len, const char *who) {
    JSValue v = JS_ParseJSON(ctx, buf, len, "<json>");
    if (!JS_IsException(v)) return v;
    JSValue e = JS_GetException(ctx);
    const char *m = JS_IsError(ctx, e) ? JS_ToCString(ctx, e) : NULL;
    if (!m || strncmp(m, "SyntaxError: ", 13) != 0) {
        if (m) JS_FreeCString(ctx, m);
        return JS_Throw(ctx, e);
    }
    int line = 0, col = 0;
    JSValue st = JS_GetPropertyStr(ctx, e, "stack");
    const char *sp = JS_IsString(st) ? JS_ToCString(ctx, st) : NULL;
    const char *at = sp ? strstr(sp, "<json>:") : NULL;
    if (!at || sscanf(at + 7, "%d:%d", &line, &col) != 2) line = col = 0;
    char where[48] = "";
    if (line > 0) snprintf(where, sizeof where, " at line %d col %d", line, col);
    JSValue ex = JS_ThrowSyntaxError(ctx, "%s: not valid JSON: %s%s", who, m + 13, where);
    if (sp) JS_FreeCString(ctx, sp);
    JS_FreeValue(ctx, st);
    JS_FreeCString(ctx, m);
    JS_FreeValue(ctx, e);
    return ex;
}

/* opts.parse: 'json' is the only value. 1 for it, 0 when absent, -1 with a
 * TypeError thrown. `who` names the call. */
int qjs_opt_parse_json(JSContext *ctx, JSValueConst opts, const char *who) {
    JSValue v = JS_GetPropertyStr(ctx, opts, "parse");
    if (JS_IsUndefined(v)) return 0;
    const char *s = JS_IsString(v) ? JS_ToCString(ctx, v) : NULL;
    int ok = s && strcmp(s, "json") == 0;
    if (s) JS_FreeCString(ctx, s);
    JS_FreeValue(ctx, v);
    if (ok) return 1;
    JS_ThrowTypeError(ctx, "%s: parse accepts only 'json'", who);
    return -1;
}
