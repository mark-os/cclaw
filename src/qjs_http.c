/* http_request(url[, opts]) for js_eval: the fetch-boundary
 * {{SECRET:name}} resolver and its host-binding check, the request's body
 * (a string, bytes, a streamed file, or multipart form and files), and the
 * result object. The transfer is js_http_fetch_exec (src/js_http_fetch.c). */
#define _GNU_SOURCE
#include "qjs_http.h"
#include "qjs_bytes.h"
#include "buf.h"
#include "fs_ops.h"
#include "host_match.h"
#include "js_http_fetch.h"
#include "qjs_html.h"
#include "sandbox.h"
#include "util.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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

/* ── The request body ─────────────────────────────────────────────────
 * One of: body (a string, its secrets resolved, or bytes, sent as they
 * are), body_file (an open file, streamed), or form and file (multipart).
 * Gathered before anything is sent; every file is opened here, through
 * the path check, and the open fd is what curl reads. Nothing inside bytes
 * or a file is scanned for placeholders: a file is not a way to inject a
 * secret, and a binary payload must go out unchanged. */

/* A byte value of the request and where it goes: a part, or the body. */
struct ReqBytes { QjsBytes b; int part; };
#define REQ_BYTES_BODY (-1)

typedef struct {
    JsHttpBody b;
    HttpUpload file;
    HttpMimePart *parts;
    char **own;               /* malloc'd strings the request points into */
    size_t n_own, cap_own;
    struct ReqBytes *bytes;   /* byte buffers the request sends from */
    size_t n_bytes, cap_bytes;
    int *fds;
    size_t n_fds, cap_fds;
    int64_t file_bytes;       /* what the files of the request come to */
    const char *default_ct;   /* the Content-Type when the script sets none */
} ReqBody;

static int grow(void **arr, size_t *cap, size_t n, size_t sz) {
    if (n < *cap) return 0;
    size_t nc = *cap ? *cap * 2 : 8;
    void *p = realloc(*arr, nc * sz);
    if (!p) return -1;
    *arr = p;
    *cap = nc;
    return 0;
}

static char *keep_str(ReqBody *rb, char *s) {
    if (!s) return NULL;
    if (grow((void **)&rb->own, &rb->cap_own, rb->n_own, sizeof(char *))) { free(s); return NULL; }
    return rb->own[rb->n_own++] = s;
}

static int keep_fd(ReqBody *rb, int fd) {
    if (grow((void **)&rb->fds, &rb->cap_fds, rb->n_fds, sizeof(int))) return -1;
    rb->fds[rb->n_fds++] = fd;
    return 0;
}

static void req_body_free(JSContext *ctx, ReqBody *rb) {
    for (size_t i = 0; i < rb->n_own; i++) free(rb->own[i]);
    for (size_t i = 0; i < rb->n_bytes; i++) qjs_bytes_free(ctx, &rb->bytes[i].b);
    for (size_t i = 0; i < rb->n_fds; i++) close(rb->fds[i]);
    free(rb->own);
    free(rb->bytes);
    free(rb->fds);
    free(rb->parts);
    memset(rb, 0, sizeof(*rb));
}

/* A JS string as a malloc'd C string (kept by rb); NULL with an exception
 * pending. */
static char *str_of(JSContext *ctx, ReqBody *rb, JSValueConst v) {
    size_t n = 0;
    const char *s = qjs_to_utf8(ctx, v, &n);
    if (!s) return NULL;
    char *c = keep_str(rb, strndup(s, n));
    JS_FreeCString(ctx, s);
    if (!c) JS_ThrowOutOfMemory(ctx);
    return c;
}

/* A string with its {{SECRET:name}} resolved, kept by rb; *len its bytes.
 * NULL with errbuf set (a secret error) or an exception pending. */
static char *resolved_str(JSContext *ctx, ReqBody *rb, JSValueConst v, size_t *len,
                          unsigned char *used, char *errbuf, size_t errcap) {
    size_t n = 0;
    const char *s = qjs_to_utf8(ctx, v, &n);
    if (!s) return NULL;
    char *r = js_resolve_secrets(s, used, errbuf, errcap);
    if (r) *len = strlen(r);
    else if (!errbuf[0] && (r = malloc(n + 1))) { memcpy(r, s, n); r[n] = '\0'; *len = n; }
    JS_FreeCString(ctx, s);
    if (errbuf[0]) return NULL;
    if (!keep_str(rb, r)) { JS_ThrowOutOfMemory(ctx); return NULL; }
    return r;
}

/* An open file to send: through the path check, within the upload cap
 * with what the request already sends. The fd (kept by rb), or -1 with the
 * error thrown naming `what`. */
static int open_upload(JSContext *ctx, ReqBody *rb, const char *what, const char *path,
                       int64_t *size) {
    struct stat st;
    int fd = fs_open_read(path, &st);
    if (fd < 0) {
        JS_ThrowTypeError(ctx, "http_request: %s('%.200s'): %s", what, path, fs_strerror(fd, 0));
        return -1;
    }
    if (keep_fd(rb, fd)) { close(fd); JS_ThrowOutOfMemory(ctx); return -1; }
    rb->file_bytes += st.st_size;
    if (rb->file_bytes > (int64_t)JS_HTTP_UPLOAD_MAX) {
        JS_ThrowRangeError(ctx, "http_request: %s('%.200s'): %s %lld bytes, over the %u MiB an"
                           " upload may send", what, path, rb->n_fds > 1 ? "the files come to" : "",
                           (long long)rb->file_bytes, JS_HTTP_UPLOAD_MAX >> 20);
        return -1;
    }
    *size = st.st_size;
    return fd;
}

/* v as the bytes of the body or of parts[part]: noted here, pointed at by
 * req_body_settle. 1, 0 when v is not bytes, -1 as qjs_get_bytes. */
static int body_bytes(JSContext *ctx, ReqBody *rb, JSValueConst v, int part) {
    QjsBytes b;
    int k = qjs_get_bytes(ctx, v, &b);
    if (k <= 0) return k;
    if (grow((void **)&rb->bytes, &rb->cap_bytes, rb->n_bytes, sizeof(struct ReqBytes))) {
        qjs_bytes_free(ctx, &b);
        JS_ThrowOutOfMemory(ctx);
        return -1;
    }
    rb->bytes[rb->n_bytes++] = (struct ReqBytes){ b, part };
    return 1;
}

/* Point the request at its byte values. Last in the parse, because the rest
 * of it reads the script's options — getters, any of which may have freed
 * or moved a buffer read before it — and nothing of the script runs between
 * here and the bytes being sent. -1 with the error thrown. */
static int req_body_settle(JSContext *ctx, ReqBody *rb) {
    for (size_t i = 0; i < rb->n_bytes; i++) {
        const struct ReqBytes *q = &rb->bytes[i];
        const char *p = (const char *)qjs_bytes_ptr(ctx, &q->b);
        if (!p) return -1;
        if (q->part == REQ_BYTES_BODY) {
            rb->b.data = p;
            rb->b.data_len = q->b.len;
        } else {
            rb->parts[q->part].data = p;
            rb->parts[q->part].data_len = q->b.len;
        }
    }
    return 0;
}

static int set_body(JSContext *ctx, ReqBody *rb, JSValueConst v, unsigned char *used,
                    char *errbuf, size_t errcap) {
    int k = body_bytes(ctx, rb, v, REQ_BYTES_BODY);
    if (k < 0 || (k == 0 && JS_IsObject(v))) {
        JS_ThrowTypeError(ctx, k < 0 ? "http_request: body: its byteOffset/byteLength lie outside"
                                       " its buffer"
                                     : "http_request: body is an object — pass JSON.stringify(obj),"
                                       " or a Uint8Array for bytes");
        return -1;
    }
    if (k) { rb->default_ct = "Content-Type: application/octet-stream"; return 0; }
    rb->b.data = resolved_str(ctx, rb, v, &rb->b.data_len, used, errbuf, errcap);
    return rb->b.data ? 0 : -1;
}

static int set_body_file(JSContext *ctx, ReqBody *rb, JSValueConst v) {
    if (!JS_IsString(v)) {
        JS_ThrowTypeError(ctx, "http_request: body_file is the path of a file to send");
        return -1;
    }
    const char *path = str_of(ctx, rb, v);
    if (!path) return -1;
    int fd = open_upload(ctx, rb, "body_file", path, &rb->file.size);
    if (fd < 0) return -1;
    rb->file.fd = fd;
    rb->b.file = &rb->file;
    unsigned char head[16];
    ssize_t n = pread(fd, head, sizeof(head), 0);
    const char *m = n > 0 ? util_sniff_mime(head, (size_t)n) : NULL;
    char line[64];
    snprintf(line, sizeof(line), "Content-Type: %s", m ? m : "application/octet-stream");
    rb->default_ct = keep_str(rb, strdup(line));
    if (!rb->default_ct) { JS_ThrowOutOfMemory(ctx); return -1; }
    return 0;
}

static HttpMimePart *add_part(JSContext *ctx, ReqBody *rb, size_t *cap) {
    if (grow((void **)&rb->parts, cap, rb->b.n_parts, sizeof(HttpMimePart))) {
        JS_ThrowOutOfMemory(ctx);
        return NULL;
    }
    HttpMimePart *p = &rb->parts[rb->b.n_parts++];
    *p = (HttpMimePart){ .fd = -1 };
    return p;
}

/* An optional string property of o, kept by rb: NULL when absent, and
 * *bad set (exception pending) when it is not a string. */
static const char *opt_prop(JSContext *ctx, ReqBody *rb, JSValueConst o, const char *key,
                            const char *what, int *bad) {
    JSValue v = JS_GetPropertyStr(ctx, o, key);
    const char *s = NULL;
    if (JS_IsString(v)) s = str_of(ctx, rb, v);
    else if (!JS_IsUndefined(v) && !JS_IsException(v))
        JS_ThrowTypeError(ctx, "http_request: %s.%s must be a string", what, key);
    if (!s && !JS_IsUndefined(v)) *bad = 1;
    JS_FreeValue(ctx, v);
    return s;
}

/* form: {field: string | Uint8Array | {bytes, name?, mime?}}. Strings have
 * their secrets resolved; bytes go as they are. */
static int set_form(JSContext *ctx, ReqBody *rb, JSValueConst form, size_t *cap,
                    unsigned char *used, char *errbuf, size_t errcap) {
    if (!JS_IsObject(form) || JS_IsArray(ctx, form) > 0) {
        JS_ThrowTypeError(ctx, "http_request: form is an object {field: value}");
        return -1;
    }
    JSPropertyEnum *tab = NULL;
    uint32_t n = 0;
    if (JS_GetOwnPropertyNames(ctx, &tab, &n, form, JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY))
        return -1;
    int rc = 0;
    for (uint32_t i = 0; i < n && !rc; i++) {
        HttpMimePart *p = add_part(ctx, rb, cap);
        const char *key = JS_AtomToCString(ctx, tab[i].atom);
        JSValue v = JS_GetProperty(ctx, form, tab[i].atom);
        rc = !p || !key || JS_IsException(v) ? -1 : 0;
        if (!rc && !(p->name = keep_str(rb, strdup(key)))) { JS_ThrowOutOfMemory(ctx); rc = -1; }
        char what[96];
        snprintf(what, sizeof(what), "form.%.60s", key ? key : "?");
        if (key) JS_FreeCString(ctx, key);
        int part = p ? (int)(p - rb->parts) : 0;
        int k = rc ? 0 : body_bytes(ctx, rb, v, part);
        if (!rc && k == 0 && JS_IsObject(v)) {
            JSValue b = JS_GetPropertyStr(ctx, v, "bytes");
            int bad = 0;
            k = body_bytes(ctx, rb, b, part);
            JS_FreeValue(ctx, b);
            if (k > 0) {
                p->filename = opt_prop(ctx, rb, v, "name", what, &bad);
                p->mime_type = opt_prop(ctx, rb, v, "mime", what, &bad);
                if (bad) rc = -1;
            }
        }
        if (!rc && k < 0) rc = -1, JS_ThrowTypeError(ctx, "http_request: %s: its byteOffset/"
                                                     "byteLength lie outside its buffer", what);
        else if (!rc && k == 0 && (JS_IsObject(v) || JS_IsUndefined(v) || JS_IsNull(v)))
            rc = -1, JS_ThrowTypeError(ctx, "http_request: %s is a string, a Uint8Array, or"
                                       " {bytes, name, mime} (a file on disk goes in file)", what);
        else if (!rc && k == 0 &&
                 !(p->data = resolved_str(ctx, rb, v, &p->data_len, used, errbuf, errcap)))
            rc = -1;
        JS_FreeValue(ctx, v);
    }
    JS_FreePropertyEnum(ctx, tab, n);
    return rc;
}

/* file: {path, field?, name?, mime?} or an array of them. */
static int set_file_part(JSContext *ctx, ReqBody *rb, JSValueConst f, size_t *cap) {
    if (!JS_IsObject(f) || JS_IsArray(ctx, f) > 0) {
        JS_ThrowTypeError(ctx, "http_request: file is {path, field?, name?, mime?}, or an array"
                          " of them");
        return -1;
    }
    int bad = 0;
    const char *path = opt_prop(ctx, rb, f, "path", "file", &bad);
    const char *field = opt_prop(ctx, rb, f, "field", "file", &bad);
    const char *name = opt_prop(ctx, rb, f, "name", "file", &bad);
    const char *mime = opt_prop(ctx, rb, f, "mime", "file", &bad);
    if (bad) return -1;
    if (!path) {
        JS_ThrowTypeError(ctx, "http_request: file needs a path: {path, field?, name?, mime?}");
        return -1;
    }
    HttpMimePart *p = add_part(ctx, rb, cap);
    if (!p) return -1;
    int fd = open_upload(ctx, rb, "file", path, &p->file_size);
    if (fd < 0) return -1;
    p->fd = fd;
    p->name = field ? field : "file";
    const char *slash = strrchr(path, '/');
    p->filename = name ? name : slash ? slash + 1 : path;
    unsigned char head[16];
    ssize_t n = mime ? 0 : pread(fd, head, sizeof(head), 0);
    p->mime_type = mime ? mime : n > 0 ? util_sniff_mime(head, (size_t)n) : NULL;
    return 0;
}

static int set_files(JSContext *ctx, ReqBody *rb, JSValueConst file, size_t *cap) {
    if (JS_IsArray(ctx, file) <= 0) return set_file_part(ctx, rb, file, cap);
    int64_t len = 0;
    JSValue l = JS_GetPropertyStr(ctx, file, "length");
    int rc = JS_ToInt64(ctx, &len, l);
    JS_FreeValue(ctx, l);
    for (int64_t i = 0; i < len && !rc; i++) {
        JSValue f = JS_GetPropertyUint32(ctx, file, (uint32_t)i);
        rc = JS_IsException(f) ? -1 : set_file_part(ctx, rb, f, cap);
        JS_FreeValue(ctx, f);
    }
    return rc;
}

/* The body options of opts into rb. 0, or -1 with the error thrown or, for
 * a secret, in errbuf. */
static int req_body_parse(JSContext *ctx, JSValueConst opts, ReqBody *rb, unsigned char *used,
                          char *errbuf, size_t errcap) {
    if (!JS_IsObject(opts)) return 0;
    JSValue body = JS_GetPropertyStr(ctx, opts, "body");
    JSValue body_file = JS_GetPropertyStr(ctx, opts, "body_file");
    JSValue form = JS_GetPropertyStr(ctx, opts, "form");
    JSValue file = JS_GetPropertyStr(ctx, opts, "file");
    int has_body = !JS_IsUndefined(body) && !JS_IsNull(body);
    int has_bf = !JS_IsUndefined(body_file) && !JS_IsNull(body_file);
    int has_form = !JS_IsUndefined(form) && !JS_IsNull(form);
    int has_file = !JS_IsUndefined(file) && !JS_IsNull(file);
    int rc = 0;
    size_t cap = 0;
    if (has_body + has_bf + (has_form || has_file) > 1) {
        JS_ThrowTypeError(ctx, "http_request: body, body_file and form/file are three ways to"
                          " send a body — pass one");
        rc = -1;
    } else if (has_body) {
        rc = set_body(ctx, rb, body, used, errbuf, errcap);
    } else if (has_bf) {
        rc = set_body_file(ctx, rb, body_file);
    } else {
        if (has_form) rc = set_form(ctx, rb, form, &cap, used, errbuf, errcap);
        if (!rc && has_file) rc = set_files(ctx, rb, file, &cap);
        rb->b.parts = rb->parts;
        if (!rc && (has_form || has_file) && !rb->b.n_parts) {
            JS_ThrowTypeError(ctx, "http_request: form and file are both empty");
            rc = -1;
        }
    }
    if (!rc) rc = req_body_settle(ctx, rb);
    JS_FreeValue(ctx, body);
    JS_FreeValue(ctx, body_file);
    JS_FreeValue(ctx, form);
    JS_FreeValue(ctx, file);
    return rc;
}

/* 1 when one of the "Name: Value" lines sets the Content-Type. */
static int has_content_type(char **lines, size_t n) {
    for (size_t i = 0; i < n; i++)
        if (ascii_strncasecmp(lines[i], "content-type:", 13) == 0) return 1;
    return 0;
}

/* ── http_request(url[, opts]) ─────────────────────────────────── */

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
        ? qjs_opt_parse_json(ctx, argv[1], "http_request") : 0;
    if (parse < 0) return JS_EXCEPTION;
    const char *url = JS_ToCString(ctx, argv[0]);
    if (!url)
        return JS_ThrowTypeError(ctx, "http_request: url must be a string");

    const char *method = NULL, *save_to = NULL;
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
                /* one more: the default Content-Type of a byte body */
                hdr_lines = calloc((size_t)n + 1, sizeof(*hdr_lines));
                hdr_ptrs = calloc((size_t)n + 2, sizeof(*hdr_ptrs));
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
    if (!hdr_ptrs) {
        hdr_lines = calloc(1, sizeof(*hdr_lines));
        hdr_ptrs = calloc(2, sizeof(*hdr_ptrs));
    }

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
    if (!hdr_lines || !hdr_ptrs) snprintf(errbuf, sizeof errbuf, "out of memory");
    char *r_url = errbuf[0] ? NULL : js_resolve_secrets(url, used, errbuf, sizeof(errbuf));
    ReqBody rb = {0};
    int thrown = errbuf[0] ? 0
        : req_body_parse(ctx, argc >= 2 ? argv[1] : JS_UNDEFINED, &rb, used, errbuf,
                         sizeof(errbuf)) != 0 && !errbuf[0];
    for (size_t i = 0; i < hdr_n && !errbuf[0] && !thrown; i++) {
        char *rh = js_resolve_secrets(hdr_lines[i], used, errbuf, sizeof(errbuf));
        if (rh) { free(hdr_lines[i]); hdr_lines[i] = rh; hdr_ptrs[i] = rh; }
    }
    if (!errbuf[0] && !thrown)
        js_secret_binding_check(r_url ? r_url : url, used, errbuf, sizeof(errbuf));
    /* A Content-Type set by hand loses the boundary curl writes into its own. */
    int own_ct = !errbuf[0] && !thrown && has_content_type(hdr_lines, hdr_n);
    if (own_ct && rb.b.n_parts)
        snprintf(errbuf, sizeof errbuf, "form/file is sent as multipart/form-data with a"
                 " boundary of its own: leave the Content-Type header out");
    if (errbuf[0] || thrown) {
        free(r_url); free(used);
        req_body_free(ctx, &rb);
        JS_FreeCString(ctx, url);
        if (method) JS_FreeCString(ctx, method);
        if (save_to) JS_FreeCString(ctx, save_to);
        for (size_t i = 0; i < hdr_n; i++) free(hdr_lines[i]);
        free(hdr_lines);
        free(hdr_ptrs);
        return thrown ? JS_EXCEPTION : JS_ThrowTypeError(ctx, "http_request: %s", errbuf);
    }
    if (!own_ct && rb.default_ct) {
        hdr_ptrs[hdr_n] = rb.default_ct;
        hdr_ptrs[hdr_n + 1] = NULL;
    }

    size_t cap = max_bytes >= (double)JS_HTTP_SAVE_MAX_CEILING
        ? JS_HTTP_SAVE_MAX_CEILING : (size_t)max_bytes;
    JsHttpResult r = js_http_fetch_exec(r_url ? r_url : url, method,
                                        &rb.b, hdr_ptrs, timeout,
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
    free(used);
    req_body_free(ctx, &rb);
    JS_FreeCString(ctx, url);
    if (method) JS_FreeCString(ctx, method);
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
            v = qjs_parse_json_bytes(ctx, r.body, r.body_len, w);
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


void qjs_http_register(JSContext *ctx) {
    JSValue g = JS_GetGlobalObject(ctx);
    JS_SetPropertyStr(ctx, g, "http_request",
                      JS_NewCFunction(ctx, js_http_request, "http_request", 2));
    JS_FreeValue(ctx, g);
}
