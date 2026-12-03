#ifndef CCLAW_QJS_HELPERS_H
#define CCLAW_QJS_HELPERS_H

/* Shared QuickJS runtime/context helpers: the deadline interrupt,
 * promise resolution/microtask draining, and the warning-suppressed
 * quickjs.h include. Common ground for every JS-hosting module.
 */

/* Suppress unused-parameter warnings from quickjs.h inline functions */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"
#include <quickjs.h>
#pragma GCC diagnostic pop

#include <stddef.h>
#include <stdint.h>

/* Wrapper around JSRuntime with a wall-clock deadline. QuickJS polls the
 * interrupt handler every 10,000 jumps/calls; past the deadline it throws an
 * uncatchable "interrupted". Blocking natives do not poll: they clamp their
 * own timeouts with qjs_seconds_left. */
typedef struct {
    JSRuntime *rt;
    int64_t deadline_ms;    /* CLOCK_MONOTONIC ms; QJS_NO_DEADLINE = none */
    int timed_out;          /* the deadline fired (or a native found none left) */
    size_t memory_limit;    /* the heap cap it was created with; 0 = none */
} QjsRuntime;

#define QJS_NO_DEADLINE 0

/* Create a runtime with memory limit (bytes). 0 = no limit. */
QjsRuntime *qjs_runtime_create(size_t memory_limit);

/* Destroy runtime and free all associated memory. */
void qjs_runtime_destroy(QjsRuntime *qrt);

/* CLOCK_MONOTONIC in milliseconds. */
int64_t qjs_now_ms(void);

/* Arm the deadline (a qjs_now_ms() value), or disarm it with
 * QJS_NO_DEADLINE. A long-lived runtime (the channel runner) has none. */
void qjs_set_deadline(QjsRuntime *qrt, int64_t monotonic_ms);

/* Whole seconds left before ctx's runtime deadline; INT32_MAX with none. A
 * value below 1 means no time is left: the caller throws
 * qjs_throw_timeout instead of starting blocking work. */
int qjs_seconds_left(JSContext *ctx);

/* Milliseconds left before ctx's runtime deadline (0 or less: none left);
 * INT64_MAX with no deadline. For a native that waits in steps. */
int64_t qjs_ms_left(JSContext *ctx);

/* 1 once ctx's runtime deadline has passed: a native's loop that runs C
 * between calls into JS checks this and throws qjs_throw_timeout. */
int qjs_past_deadline(JSContext *ctx);

/* Throw the "no time left" error from a native, and mark the runtime timed
 * out, so the eval reports it as the call's timeout. */
JSValue qjs_throw_timeout(JSContext *ctx, const char *who);

/* Create a context with the full intrinsic set (js_eval, extension tools and
 * the channel runner all use it; what differs between them is the host
 * functions each registers afterwards). */
JSContext *qjs_context_create(QjsRuntime *qrt);

/* Eval code and return result as a heap-allocated string. NULL on error.
 * Caller frees. Test-only harness for qjs_resolve/qjs_get_exception_string
 * (test_quickjs) — production eval paths need the raw JSValue and inline
 * their own JS_Eval. */
char *qjs_eval_to_string(JSContext *ctx, const char *code, const char *filename);

/* Extract exception message as heap string. Clears the exception. Caller frees. */
char *qjs_get_exception_string(JSContext *ctx);

/* Register eval-profile host functions (http_request, fs.*, console, print,
 * getConfig). `config_json` is the owning extension's settings object as JSON
 * (NULL/empty/unparseable → getConfig always returns null). */
void qjs_register_eval_host_functions(JSContext *ctx, const char *config_json);

/* Secrets available to http_request's fetch-boundary {{SECRET:name}}
 * resolution (borrowed pointers; caller keeps them alive across eval).
 * `hosts` is the secret's space-joined bound-host rules (NULL/empty =
 * unbound → any use fails closed). Set before qjs_eval_run; (NULL, 0)
 * clears. */
typedef struct {
    const char *name;
    const char *value;
    const char *hosts;
} JsHostSecret;
void qjs_host_set_secrets(const JsHostSecret *secrets, size_t count);

/* The call's egress: its allow rules (borrowed; they only phrase
 * http_request's refusal — the proxy decides), the plan's network enforcer
 * (a NetEnforcer) and, under NE_CODE, the broker's proxy socket, which
 * http_request's curl then dials itself; NE_CODE with no socket means no
 * network, and http_request refuses. (NULL, 0, 0, NULL) clears. */
void qjs_host_set_egress(char **rules, size_t count, int net_enforcer,
                         const char *proxy_sock);

/* In-process JS evaluator (EXEC_JS run_fn + unit-test entry). Runs the eval
 * profile with host functions in THIS process — the caller is responsible for
 * any sandbox/namespace setup beforehand (the broker child does it; unit tests
 * run uncontained in-process). Exactly one of `code` / `filename` is used:
 * code is a script whose last expression is the result; a file is a function
 * body with `args_json` bound as `args` (`{}` when NULL), and returns it. `config_json` (may
 * be NULL) backs getConfig(). Returns a malloc'd result string (never NULL):
 * the result, console output, or an "error: ..." message.
 * Egress (http_request) is via HTTP_PROXY, not a pre-flight. `timeout` is
 * the call's timeout in seconds: the script is interrupted shortly before
 * the broker would kill it, with what it printed and a located error.
 * 0 = no deadline. */
/* *is_error (may be NULL) carries the explicit outcome: a JS exception, a
 * bad request, or a runtime failure sets it — the "error:" wording in the
 * returned text is for the reader, not for a parser. */
char *qjs_eval_run(const char *code, const char *filename, const char *args_json,
                   const char *config_json, int timeout, int *is_error);

/* JSON from C bytes (buf[len] must be NUL) without a JS string of the
 * text. A syntax error names `who` (the call and its path or URL) and where
 * the text failed; anything else (out of memory, the deadline) passes
 * through. */
JSValue qjs_parse_json_bytes(JSContext *ctx, const char *buf, size_t len, const char *who);

/* opts.parse, whose one value is 'json': 1 for it, 0 when absent, -1 with a
 * TypeError thrown naming `who`. */
int qjs_opt_parse_json(JSContext *ctx, JSValueConst opts, const char *who);

/* Register channel-profile host functions (cclaw.*, admin.*). */
void qjs_register_channel_host_functions(JSContext *ctx);

/* Resolve an eval result. Drains the microtask queue to completion (running all
 * pending async work and settling promise chains), then unwraps a settled
 * top-level promise: fulfilled → its result (new ref); rejected → re-thrown so
 * the caller's exception path reports the reason; non-promise or still-pending →
 * returned unchanged. Mirrors quickjs-libc's js_std_loop + js_std_await, minus
 * the os_poll step (we expose no timers/IO, so promises settle via microtasks).
 * Call after JS_Eval on any value that isn't already an exception. */
JSValue qjs_resolve(JSContext *ctx, JSValue val);

#endif
