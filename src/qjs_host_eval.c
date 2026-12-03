/* Host C functions for in-process qjs eval (the EXEC_JS --run-tool broker child).
 * Registered into the QuickJS context as globals: http_request, fs.*, console.log, print. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "qjs_helpers.h"
#include "qjs_fs.h"
#include "qjs_bytes.h"
#include "qjs_llm.h"
#include "qjs_xml.h"
#include "js_http_fetch.h"
#include "fs_ops.h"
#include "host_match.h"
#include "qjs_html.h"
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

/* ── Fetch-boundary {{SECRET:name}} resolution ─────────────────── */

/* Set by tool_js_child_run from the wire blob before eval. Placeholders in
 * tool ARGUMENTS were already interpolated by the daemon parent; this table
 * serves everything the parent can't see — file bodies, extension code,
 * strings the script builds at runtime — at the one native sink where
 * secrets travel: http_request. The value stays out of the JS heap unless
 * the script itself received it via args; what JS holds is the placeholder. */
static const JsHostSecret *g_js_secrets;
static size_t g_js_secret_count;

void qjs_host_set_secrets(const JsHostSecret *secrets, size_t count) {
    g_js_secrets = secrets;
    g_js_secret_count = secrets ? count : 0;
}

/* The call's egress (qjs_helpers.h). Set by tool_js_child_run like the
 * secrets. */
static char **g_js_hosts;
static size_t g_js_host_count;
static int g_js_net_enforcer;
static const char *g_js_proxy_sock;

void qjs_host_set_egress(char **rules, size_t count, int net_enforcer,
                         const char *proxy_sock) {
    g_js_hosts = rules;
    g_js_host_count = rules ? count : 0;
    g_js_net_enforcer = net_enforcer;
    g_js_proxy_sock = proxy_sock;
}

#define JS_SECRET_PREFIX "{{SECRET:"
#define JS_SECRET_PREFIX_LEN 9

/* Resolve {{SECRET:name}} in s. Returns a malloc'd resolved copy, or NULL
 * when s carries no placeholder (caller uses s as-is) or on failure (errbuf
 * non-empty). Marks used[i] per substituted secret. An unknown name is a
 * hard error, never a literal pass-through — a placeholder on the wire *is*
 * the misdiagnosed-401 class this resolver exists to kill. */
static char *js_resolve_secrets(const char *s, unsigned char *used,
                                char *errbuf, size_t errcap) {
    if (!s || !strstr(s, JS_SECRET_PREFIX)) return NULL;
    size_t cap = strlen(s) + 128, len = 0;
    char *out = malloc(cap);
    if (!out) { snprintf(errbuf, errcap, "out of memory"); return NULL; }
    const char *p = s;
    while (*p) {
        const char *end;
        if (strncmp(p, JS_SECRET_PREFIX, JS_SECRET_PREFIX_LEN) == 0 &&
            (end = strstr(p + JS_SECRET_PREFIX_LEN, "}}")) != NULL) {
            const char *name = p + JS_SECRET_PREFIX_LEN;
            size_t name_len = (size_t)(end - name);
            const char *value = NULL;
            for (size_t i = 0; i < g_js_secret_count; i++) {
                if (strlen(g_js_secrets[i].name) == name_len &&
                    strncmp(g_js_secrets[i].name, name, name_len) == 0) {
                    value = g_js_secrets[i].value;
                    if (used) used[i] = 1;
                    break;
                }
            }
            if (!value) {
                snprintf(errbuf, errcap,
                         "{{SECRET:%.*s}} names no secret granted to this "
                         "agent — check the spelling (search_config lists your "
                         "secrets), or ask for it with request_config "
                         "(grants.secrets)",
                         (int)(name_len < 128 ? name_len : 128), name);
                free(out);
                return NULL;
            }
            size_t vlen = strlen(value);
            if (len + vlen + 1 > cap) {
                cap = (len + vlen + 1) * 2;
                char *tmp = realloc(out, cap);
                if (!tmp) { snprintf(errbuf, errcap, "out of memory"); free(out); return NULL; }
                out = tmp;
            }
            memcpy(out + len, value, vlen);
            len += vlen;
            p = end + 2;
            continue;
        }
        if (len + 2 > cap) {
            cap *= 2;
            char *tmp = realloc(out, cap);
            if (!tmp) { snprintf(errbuf, errcap, "out of memory"); free(out); return NULL; }
            out = tmp;
        }
        out[len++] = *p++;
    }
    out[len] = '\0';
    return out;
}

/* Every secret resolved into this request must be bound to the request's
 * host (secret_hosts, resolved parent-side into the wire blob) — same rule
 * the daemon's dispatch gate enforces on a call's url argument, so the js
 * child can't carry a bound secret somewhere its binding doesn't allow.
 * Fail-closed on unbound. */
static void js_secret_binding_check(const char *url, const unsigned char *used,
                                    char *errbuf, size_t errcap) {
    int any = 0;
    for (size_t i = 0; i < g_js_secret_count; i++)
        if (used && used[i]) { any = 1; break; }
    if (!any) return;
    char host[254];
    if (js_http_url_host(url, host, sizeof(host)) != 0) {
        snprintf(errbuf, errcap,
                 "cannot determine the request host for the secret binding check");
        return;
    }
    for (size_t i = 0; i < g_js_secret_count; i++) {
        if (!used[i]) continue;
        const JsHostSecret *sec = &g_js_secrets[i];
        if (!sec->hosts || !sec->hosts[0]) {
            snprintf(errbuf, errcap,
                     "secret %s has no bound hosts — request the (secret, "
                     "host) pair via request_config (secret_bindings)",
                     sec->name);
            return;
        }
        char *rules_buf = strdup(sec->hosts);
        if (!rules_buf) { snprintf(errbuf, errcap, "out of memory"); return; }
        char *rules[64];
        size_t rn = 0;
        for (char *tok = strtok(rules_buf, " "); tok && rn < 64;
             tok = strtok(NULL, " "))
            rules[rn++] = tok;
        int ok = host_match(rules, rn, host);
        free(rules_buf);
        if (!ok) {
            snprintf(errbuf, errcap,
                     "secret %s is not bound to host %s — request the "
                     "(secret, host) pair via request_config (secret_bindings)",
                     sec->name, host);
            return;
        }
    }
}

/* ── http_request(url[, opts]) ─────────────────────────────────── */

static JSValue parse_json_bytes(JSContext *ctx, const char *buf, size_t len, const char *who);
static int opt_parse_json(JSContext *ctx, JSValueConst opts, const char *who);

/* The final response's headers as {name: value}: names lower-cased, a
 * repeated header's values joined with ", ". Defined as own properties, so
 * a header named __proto__ is a header and not the object's prototype. */
static JSValue http_headers_object(JSContext *ctx, const char *raw, size_t len) {
    JSValue o = JS_NewObject(ctx);
    if (JS_IsException(o) || !raw) return o;
    const char *p = raw, *end = raw + len, *v;
    char name[256];
    size_t vl;
    while (js_http_header_next(&p, end, name, sizeof(name), &v, &vl)) {
        JSValue old = JS_GetPropertyStr(ctx, o, name), val;
        if (JS_IsString(old)) {
            size_t ol = 0;
            const char *os = JS_ToCStringLen(ctx, &ol, old);
            Buf b = {0};
            if (os) buf_append(&b, os, ol);
            buf_append(&b, ", ", 2);
            buf_append(&b, v, vl);
            if (os) JS_FreeCString(ctx, os);
            val = b.oom ? JS_ThrowOutOfMemory(ctx) : JS_NewStringLen(ctx, b.data, b.len);
            buf_free(&b);
        } else {
            val = JS_NewStringLen(ctx, v, vl);
        }
        JS_FreeValue(ctx, old);
        if (JS_IsException(val)) { JS_FreeValue(ctx, o); return val; }
        JS_DefinePropertyValueStr(ctx, o, name, val, JS_PROP_C_W_E);
    }
    return o;
}

static JSValue js_http_request(JSContext *ctx, JSValueConst this_val,
                               int argc, JSValueConst *argv) {
    (void)this_val;

    if (argc < 1)
        return JS_ThrowTypeError(ctx, "http_request: url argument required");
    if (g_js_net_enforcer == NE_CODE && !g_js_proxy_sock)
        return JS_ThrowTypeError(ctx, "http_request: this agent's sandbox"
                                 " allows no network");
    /* curl blocks without polling the deadline: cap it at what is left. */
    int left = qjs_seconds_left(ctx);
    if (left < 1) return qjs_throw_timeout(ctx, "http_request");

    int parse = argc >= 2 && JS_IsObject(argv[1])
        ? opt_parse_json(ctx, argv[1], "http_request") : 0;
    if (parse < 0) return JS_EXCEPTION;
    const char *url = JS_ToCString(ctx, argv[0]);
    if (!url)
        return JS_ThrowTypeError(ctx, "http_request: url must be a string");

    const char *method = NULL, *body = NULL, *save_to = NULL;
    double max_bytes = 0;
    int markdownify = 0;
    int timeout = JS_HTTP_TIMEOUT_DEFAULT;
    char **hdr_lines = NULL;       /* owned "Name: Value" strings */
    const char **hdr_ptrs = NULL;  /* NULL-terminated view handed to fetch */
    size_t hdr_n = 0;

    if (argc >= 2 && !JS_IsUndefined(argv[1]) && !JS_IsNull(argv[1])) {
        JSValue m = JS_GetPropertyStr(ctx, argv[1], "method");
        if (!JS_IsUndefined(m) && !JS_IsNull(m)) method = JS_ToCString(ctx, m);
        JS_FreeValue(ctx, m);
        JSValue b = JS_GetPropertyStr(ctx, argv[1], "body");
        if (!JS_IsUndefined(b) && !JS_IsNull(b)) body = JS_ToCString(ctx, b);
        JS_FreeValue(ctx, b);
        JSValue s = JS_GetPropertyStr(ctx, argv[1], "markdownify");
        if (JS_ToBool(ctx, s)) markdownify = 1;
        JS_FreeValue(ctx, s);
        JSValue t = JS_GetPropertyStr(ctx, argv[1], "timeout");
        if (!JS_IsUndefined(t) && !JS_IsNull(t)) {
            int32_t secs = 0;
            if (JS_ToInt32(ctx, &secs, t) == 0 && secs > 0)
                timeout = secs > JS_HTTP_TIMEOUT_MAX ? JS_HTTP_TIMEOUT_MAX : secs;
        }
        JS_FreeValue(ctx, t);
        JSValue sv = JS_GetPropertyStr(ctx, argv[1], "save_to");
        if (!JS_IsUndefined(sv) && !JS_IsNull(sv)) save_to = JS_ToCString(ctx, sv);
        JS_FreeValue(ctx, sv);
        JSValue mb = JS_GetPropertyStr(ctx, argv[1], "max_bytes");
        if (!JS_IsUndefined(mb) && !JS_IsNull(mb) &&
            (JS_ToFloat64(ctx, &max_bytes, mb) != 0 || !(max_bytes > 0)))
            max_bytes = 0;
        JS_FreeValue(ctx, mb);

        /* headers: {Name: Value, ...} → NULL-terminated "Name: Value" array */
        JSValue h = JS_GetPropertyStr(ctx, argv[1], "headers");
        if (JS_IsObject(h)) {
            JSPropertyEnum *tab = NULL;
            uint32_t n = 0;
            if (JS_GetOwnPropertyNames(ctx, &tab, &n, h,
                                       JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) == 0) {
                hdr_lines = calloc(n, sizeof(*hdr_lines));
                hdr_ptrs = calloc((size_t)n + 1, sizeof(*hdr_ptrs));
                for (uint32_t i = 0; i < n && hdr_lines && hdr_ptrs; i++) {
                    const char *key = JS_AtomToCString(ctx, tab[i].atom);
                    JSValue v = JS_GetProperty(ctx, h, tab[i].atom);
                    const char *val = JS_ToCString(ctx, v);
                    if (key && val) {
                        size_t len = strlen(key) + strlen(val) + 3;
                        char *line = malloc(len);
                        if (line) {
                            snprintf(line, len, "%s: %s", key, val);
                            hdr_lines[hdr_n] = line;
                            hdr_ptrs[hdr_n] = line;
                            hdr_n++;
                        }
                    }
                    if (key) JS_FreeCString(ctx, key);
                    if (val) JS_FreeCString(ctx, val);
                    JS_FreeValue(ctx, v);
                }
                if (hdr_ptrs) hdr_ptrs[hdr_n] = NULL;
                JS_FreePropertyEnum(ctx, tab, n);
            }
        }
        JS_FreeValue(ctx, h);
    }

    if (timeout > left) timeout = left;

    /* Resolve {{SECRET:name}} in url/body/headers at the boundary, then
     * enforce each used secret's host binding. Errors throw before anything
     * is sent, naming the actual cause at the JS call site. */
    char errbuf[512] = "";
    if (parse && (save_to || markdownify))
        snprintf(errbuf, sizeof errbuf, "parse:'json' cannot be combined with %s",
                 save_to ? "save_to: the body goes to the file, so read it with"
                           " fs.readFile(file, {parse:'json'})"
                         : "markdownify: markdown is not JSON");
    unsigned char *used = g_js_secret_count
        ? calloc(g_js_secret_count, 1) : NULL;
    char *r_url = errbuf[0] ? NULL : js_resolve_secrets(url, used, errbuf, sizeof(errbuf));
    char *r_body = errbuf[0] ? NULL
        : js_resolve_secrets(body, used, errbuf, sizeof(errbuf));
    for (size_t i = 0; i < hdr_n && !errbuf[0]; i++) {
        char *rh = js_resolve_secrets(hdr_lines[i], used, errbuf, sizeof(errbuf));
        if (rh) { free(hdr_lines[i]); hdr_lines[i] = rh; hdr_ptrs[i] = rh; }
    }
    if (!errbuf[0])
        js_secret_binding_check(r_url ? r_url : url, used, errbuf, sizeof(errbuf));
    if (errbuf[0]) {
        free(r_url); free(r_body); free(used);
        JS_FreeCString(ctx, url);
        if (method) JS_FreeCString(ctx, method);
        if (body) JS_FreeCString(ctx, body);
        if (save_to) JS_FreeCString(ctx, save_to);
        for (size_t i = 0; i < hdr_n; i++) free(hdr_lines[i]);
        free(hdr_lines);
        free(hdr_ptrs);
        return JS_ThrowTypeError(ctx, "http_request: %s", errbuf);
    }

    size_t cap = max_bytes >= (double)JS_HTTP_SAVE_MAX_CEILING
        ? JS_HTTP_SAVE_MAX_CEILING : (size_t)max_bytes;
    JsHttpResult r = js_http_fetch_exec(r_url ? r_url : url, method,
                                        r_body ? r_body : body, hdr_ptrs, timeout,
                                        save_to, cap,
                                        g_js_net_enforcer == NE_CODE ? g_js_proxy_sock : NULL);
    /* An ungranted host fails as opaque proxy/curl noise — say which grant
     * would allow it instead. */
    char *hint = (r.status < 0 &&
                  (g_js_net_enforcer == NE_CODE || g_js_net_enforcer == NE_NETNS))
        ? js_http_denied_hint(url, g_js_hosts, g_js_host_count) : NULL;
    /* The url as the script wrote it: a resolved secret never goes in a message. */
    char who[256];
    snprintf(who, sizeof who, "http_request('%.200s')", url);
    free(r_url);
    free(r_body);
    free(used);
    JS_FreeCString(ctx, url);
    if (method) JS_FreeCString(ctx, method);
    if (body) JS_FreeCString(ctx, body);
    JSValue saved_path = (save_to && r.saved) ? JS_NewString(ctx, save_to)
                                              : JS_UNDEFINED;
    if (save_to) JS_FreeCString(ctx, save_to);
    for (size_t i = 0; i < hdr_n; i++) free(hdr_lines[i]);
    free(hdr_lines);
    free(hdr_ptrs);

    JSValue result = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, result, "status", JS_NewInt32(ctx, r.status));
    JS_SetPropertyStr(ctx, result, "content_type", JS_NewString(ctx, r.content_type));
    JS_SetPropertyStr(ctx, result, "headers", http_headers_object(ctx, r.headers, r.headers_len));
    if (r.truncated) JS_SetPropertyStr(ctx, result, "truncated", JS_TRUE);

    if (r.status < 0) {
        /* Network/transport failure: return {status:-1, body:"", error} instead
         * of throwing, so callers branch on r.error/r.status without try/catch
         * and .body is always a string (no "not a function" on a missing body). */
        JS_SetPropertyStr(ctx, result, "error", JS_NewString(ctx,
            hint ? hint : r.error ? r.error : "http_request failed"));
        if (hint) JS_SetPropertyStr(ctx, result, "denied", JS_TRUE);
        JS_SetPropertyStr(ctx, result, "body", parse ? JS_NULL : JS_NewString(ctx, ""));
        free(hint);
        js_http_result_free(&r);
        return result;
    }

    if (r.saved) {
        /* The body is on disk and was never a JS value. */
        JS_SetPropertyStr(ctx, result, "path", saved_path);
        JS_SetPropertyStr(ctx, result, "bytes",
                          JS_NewInt64(ctx, (int64_t)r.saved_bytes));
        JS_SetPropertyStr(ctx, result, "body", JS_NewString(ctx, ""));
        js_http_result_free(&r);
        return result;
    }

    /* A binary body cannot become a JS string: every byte that is not valid
     * UTF-8 would turn into U+FFFD, and the script would hold a corrupted
     * copy that looks like data. Refuse, and name the way that works. */
    if (js_http_body_is_binary(r.body, r.body_len)) {
        size_t n = r.body_len;
        js_http_result_free(&r);
        JS_FreeValue(ctx, result);
        return JS_ThrowTypeError(ctx,
            "http_request: the response is binary (%zu bytes, HTTP %d) and "
            "cannot be returned as a string — pass {save_to:'<file>'} to "
            "write it to a file instead", n, r.status);
    }

    if (parse) {
        /* Parsed from the C bytes: no JS string of the text is ever made. A
         * cut document cannot parse, so say it was cut rather than report the
         * syntax error at its end; an empty body (a 204) is null. Any status
         * is parsed: an API's 4xx is often JSON worth reading. */
        JSValue v = JS_NULL;
        if (r.truncated)
            v = JS_ThrowRangeError(ctx, "%s: the response passed the %u MB body cap and"
                " was cut, so it cannot be parsed — ask for less (a page, fewer fields),"
                " or save it with save_to:'file'", who, JS_HTTP_BODY_MAX >> 20);
        else if (r.body && r.body_len) {
            char w[300];
            if (r.status >= 200 && r.status < 300) snprintf(w, sizeof w, "%s", who);
            else snprintf(w, sizeof w, "%s: HTTP %d, and the body", who, r.status);
            v = parse_json_bytes(ctx, r.body, r.body_len, w);
        }
        js_http_result_free(&r);
        if (JS_IsException(v)) { JS_FreeValue(ctx, result); return v; }
        JS_SetPropertyStr(ctx, result, "body", v);
        return result;
    }

    if (r.body && markdownify) {
        /* markdownify=true converts HTML to markdown for readability — it is
         * NOT a security boundary; untrusted-content wrapping happens at
         * query time via the entry's network_hosts tag. */
        char *md = html_to_markdown(r.body, r.body_len);
        if (md) {
            JS_SetPropertyStr(ctx, result, "body", JS_NewString(ctx, md));
            free(md);
        } else {
            JS_SetPropertyStr(ctx, result, "body", JS_NewStringLen(ctx, r.body, r.body_len));
        }
    } else if (r.body) {
        JS_SetPropertyStr(ctx, result, "body", JS_NewStringLen(ctx, r.body, r.body_len));
    } else {
        JS_SetPropertyStr(ctx, result, "body", JS_NewString(ctx, ""));
    }

    js_http_result_free(&r);
    return result;
}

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
        if (err) JS_FreeValue(ctx, result);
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

/* JSON from C bytes (NUL-terminated at len) without a JS string of the
 * text: about half the peak heap of JSON.parse on a string, which holds the
 * text twice over (UTF-16, then back to UTF-8) beside the tree. A syntax
 * error names `who` (the call and its path or URL) and where the text
 * failed; anything else (out of memory, the deadline) passes unchanged. */
static JSValue parse_json_bytes(JSContext *ctx, const char *buf, size_t len, const char *who) {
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

/* opts.parse: 'json' is the only value. 1 for it, 0 when absent, -1 with a
 * TypeError thrown. `who` names the call. */
static int opt_parse_json(JSContext *ctx, JSValueConst opts, const char *who) {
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
        " {bytes:true, offset, length}", path, size, cap >> 10);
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
        if (bad || (parse = opt_parse_json(ctx, opts, "fs.readFile")) < 0 ||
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
        content = parse_json_bytes(ctx, buf, len, who);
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

    /* http_request */
    JS_SetPropertyStr(ctx, global, "http_request",
        JS_NewCFunction(ctx, js_http_request, "http_request", 2));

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
}

/* ── In-process eval driver (qjs_eval_run) ──────────────────────────────── */

#define QJS_EVAL_HEAP_MB_DEFAULT 8
#define QJS_EVAL_MAX_FILE        (1024 * 1024)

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

/* The engine is modern QuickJS; the surviving gaps are environmental —
 * no module loader, no event loop, no top-level await in global eval. */
static const char *qjs_syntax_hint(const char *msg, const char *code) {
    if (!code) return "";
    /* Only inline code can say this: a file is always a function body. */
    if (strstr(msg, "return not in a function"))
        return " — hint: inline code is a script and its last expression is the result;"
               " drop the `return` (a .qjs file run with filename is a function body)";
    if (strstr(code, "require(") || strstr(code, "import "))
        return " — hint: no modules; fs, http_request and LLM are globals (help() lists them all)";
    if (strstr(code, "await "))
        return " — hint: no top-level await; http_request is synchronous — var r = http_request(url); then JSON.parse(r.body)";
    return "";
}

/* A file run is the file's text inside this head, with no newline after
 * it, so the file's line N is the eval's line N; only line 1's columns move. */
#define QJS_WRAP_HEAD "(function(args){"

/* One frame of the script's own code, parsed out of an Error's stack. */
typedef struct { char fn[48]; int line, col; } QjsFrame;

/* QuickJS writes a frame as "    at fn (name:line:col)", or for a
 * SyntaxError "    at name:line:col". Keep the frames in the script itself,
 * innermost first; native and prelude frames name no `name`, and a line past
 * the script's last is the file wrapper's own call. */
static size_t qjs_script_frames(const char *stack, const char *name, int nlines,
                                QjsFrame *out, size_t max) {
    size_t nl = strlen(name), n = 0;
    for (const char *p = stack; *p && n < max; ) {
        const char *eol = p + strcspn(p, "\n");
        const char *hit = NULL;
        for (const char *q = p; q + nl < eol && !hit; q++)
            if (memcmp(q, name, nl) == 0 && q[nl] == ':') hit = q;
        int line, col;
        if (hit && sscanf(hit + nl, ":%d:%d", &line, &col) == 2 &&
            line >= 1 && line <= nlines) {
            QjsFrame *f = &out[n++];
            f->line = line;
            f->col = col;
            f->fn[0] = '\0';
            const char *a = strstr(p, "at ");
            if (a && a + 3 < hit - 2 && hit[-1] == '(' && hit[-2] == ' ') {
                int k = (int)(hit - 2 - (a + 3));
                if (k > (int)sizeof(f->fn) - 1) k = (int)sizeof(f->fn) - 1;
                snprintf(f->fn, sizeof(f->fn), "%.*s", k, a + 3);
            }
            if (!strcmp(f->fn, "<eval>") || !strcmp(f->fn, "<anonymous>"))
                f->fn[0] = '\0';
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

/* The pending exception as the agent should read it: the message (and
 * hint), then where it was thrown — line, column and that source line — and
 * the calling lines when it was thrown inside nested functions. `src` is
 * the script as the agent wrote it; `wrapped` says a file head precedes it. */
static char *qjs_exception_report(JSContext *ctx, const char *name, const char *src,
                                  int wrapped, const char *file, int heap_mb,
                                  const char *as_msg) {
    JSValue exc = JS_GetException(ctx);
    const char *msg = as_msg ? NULL : JS_ToCString(ctx, exc);
    if (!msg && !as_msg) JS_FreeValue(ctx, JS_GetException(ctx));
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
    const char *hint = !msg ? ""
                     : JS_IsNull(exc) ? null_hint
                     : strstr(msg, "SyntaxError") ? qjs_syntax_hint(msg, src)
                     : strstr(msg, "out of memory") ? oom_hint
                     : "";
    Buf b = {0};
    if (as_msg) buf_append_str(&b, as_msg);
    else buf_appendf(&b, "error: %s%s", msg ? msg : "exception (no message)", hint);
    if (msg) JS_FreeCString(ctx, msg);

    const char *stack = NULL;
    if (JS_IsObject(exc)) {
        JSValue sv = JS_GetPropertyStr(ctx, exc, "stack");
        if (JS_IsString(sv)) stack = JS_ToCString(ctx, sv);
        if (JS_IsException(sv)) JS_FreeValue(ctx, JS_GetException(ctx));
        JS_FreeValue(ctx, sv);
    }
    int nlines = 1;
    for (const char *p = src; *p; p++) nlines += *p == '\n';
    QjsFrame fr[6];
    size_t n = stack ? qjs_script_frames(stack, name, nlines, fr, 6) : 0;
    if (stack) JS_FreeCString(ctx, stack);
    for (size_t i = 0; i < n && wrapped; i++)
        if (fr[i].line == 1) {
            fr[i].col -= (int)strlen(QJS_WRAP_HEAD);
            if (fr[i].col < 1) fr[i].col = 1;
        }
    if (n > 0) {
        buf_appendf(&b, "\n  at %s%sline %d col %d", file ? file : "", file ? " " : "",
                    fr[0].line, fr[0].col);
        if (fr[0].fn[0]) buf_appendf(&b, ", in %s", fr[0].fn);
        qjs_append_source_line(&b, src, fr[0].line, fr[0].col);
    }
    for (size_t i = 1; i < n && i < 5; i++) {
        buf_appendf(&b, "%sline %d", i == 1 ? "\n  called from " : ", ", fr[i].line);
        if (fr[i].fn[0]) buf_appendf(&b, " in %s", fr[i].fn);
    }
    if (n > 5) buf_append_str(&b, ", …");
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

    /* Build code to eval */
    char *eval_code = NULL;
    char *fbuf = NULL;          /* the file as written, for error reports */
    const char *eval_name = "<qjs_eval>";
    if (code && code[0]) {
        eval_code = (char *)code;  /* borrowed */
    } else {
        eval_name = filename;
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
        /* A file is always a function body with `args` in scope — the tool
         * handler contract — so one file runs the same from js_eval, a cron
         * fire, a hook or a promoted tool. The newline before the tail ends a
         * trailing // comment. */
        if (asprintf(&eval_code, QJS_WRAP_HEAD "%s\n})(%s)", fbuf,
                     args_json && args_json[0] ? args_json : "{}") < 0) {
            free(fbuf); JS_FreeContext(ctx); qjs_runtime_destroy(qrt);
            return tool_fail_js(is_error, "error: out of memory");
        }
    }

    JSValue val = JS_Eval(ctx, eval_code, strlen(eval_code), eval_name, JS_EVAL_TYPE_GLOBAL);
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
        result = qjs_exception_report(ctx, eval_name, fbuf ? fbuf : eval_code,
                                      fbuf != NULL,
                                      fbuf ? filename : NULL, heap_mb,
                                      tmsg[0] ? tmsg : NULL);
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

    if (eval_code != code) free(eval_code);
    free(fbuf);
    JS_FreeContext(ctx);
    qjs_runtime_destroy(qrt);
    return result ? result : strdup("error: OOM");
}
