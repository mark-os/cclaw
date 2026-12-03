#define _POSIX_C_SOURCE 200809L
#include "js_http_fetch.h"
#include "buf.h"
#include "fs_ops.h"
#include "http.h"
#include "host_match.h"
#include <ctype.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdio.h>

int js_http_body_is_binary(const char *body, size_t len) {
    return body && len && memchr(body, 0, len) != NULL;
}

JsHttpResult js_http_fetch_exec(const char *url, const char *method,
                                const JsHttpBody *body, const char **headers,
                                int timeout_secs, const char *save_to,
                                size_t max_bytes, const char *proxy_unix) {
    JsHttpResult r = {.status = -1, .body = NULL, .body_len = 0, .error = NULL};

    /* Scheme guard only — egress (host/IP/redirect gating) is enforced per-hop
     * by the broker proxy's decide(), reached via HTTP_PROXY. */
    if (!url || (strncmp(url, "http://", 7) != 0 && strncmp(url, "https://", 8) != 0)) {
        r.error = strdup("url must start with http:// or https://");
        return r;
    }

    JsHttpBody none = {0};
    if (!body) body = &none;
    int has_body = (body->data && body->data_len) || body->file || body->n_parts;
    /* Any body given, even an empty one, makes the default a POST. */
    if (!method) method = body->data || body->file || body->n_parts ? "POST" : "GET";
    /* curl would turn a GET with a body into a POST; a HEAD waits for a
     * response body that never comes. Say so rather than drop the body. */
    int no_body = strcasecmp(method, "GET") == 0 || strcasecmp(method, "HEAD") == 0;
    if (no_body && has_body) {
        r.error = strdup("a GET or HEAD request carries no body: use POST, PUT,"
                         " PATCH or DELETE to send one");
        return r;
    }
    /* A HEAD answer is a 2xx with no body, which would replace the file
     * with an empty one. */
    if (save_to && strcasecmp(method, "HEAD") == 0) {
        r.error = strdup("save_to: a HEAD response has no body to save");
        return r;
    }

    /* The body goes to a temporary and replaces the file only when complete,
     * so a failed refresh leaves the old copy as it was. */
    FILE *sink = NULL;
    FsReplace rep = { .fd = -1 };
    if (save_to) {
        if (max_bytes == 0) max_bytes = JS_HTTP_SAVE_MAX_DEFAULT;
        if (max_bytes > JS_HTTP_SAVE_MAX_CEILING) max_bytes = JS_HTTP_SAVE_MAX_CEILING;
        int rc = fs_replace_open(&rep, save_to);
        if (!rc && !(sink = fdopen(rep.fd, "wb"))) {
            rc = -errno;
            fs_replace_abort(&rep);
        }
        if (rc) {
            char msg[384];
            snprintf(msg, sizeof(msg), "save_to: cannot create %.200s: %s", save_to,
                     fs_strerror(rc, 1));
            r.error = strdup(msg);
            return r;
        }
        rep.fd = -1;   /* the stream owns it now */
    }

    HttpRequestOpts opts = {
        .url = url,
        .method = method,
        /* POST and PUT always send one (Content-Length: 0 when empty) */
        .body = no_body || body->file || body->n_parts ? NULL
              : body->data && body->data_len ? body->data
              : (strcmp(method, "POST") == 0 || strcmp(method, "PUT") == 0) ? "" : NULL,
        .body_len = body->data ? body->data_len : 0,   /* never 0 for bytes: "" above */
        .upload = no_body ? NULL : body->file,
        .mime = no_body ? NULL : body->parts,
        .mime_n = no_body ? 0 : body->n_parts,
        .headers = headers,
        .timeout = (timeout_secs > 0 && timeout_secs <= JS_HTTP_TIMEOUT_MAX)
                   ? timeout_secs : JS_HTTP_TIMEOUT_DEFAULT,
        .follow_redirects = 1,
        .max_redirects = 5,
        .max_response_bytes = sink ? max_bytes : JS_HTTP_BODY_MAX,
        .user_agent = "cclaw/1.0",
        .sink = sink,
        .proxy_unix = proxy_unix,
        .keep_headers = JS_HTTP_HEADERS_MAX,
    };

    HttpResponse resp = {0};
    int status = http_do(&opts, &resp);

    /* The file is replaced only by a complete 2xx body; anything else would
     * be a partial or empty file that looks like a download. */
    int kept = 0;
    if (sink) {
        int werr = ferror(sink);
        werr |= (fclose(sink) != 0);
        int ok = status >= 200 && status < 300 && !resp.truncated && !werr;
        int touched = 0, cerr = 0;
        if (!ok) fs_replace_abort(&rep);
        else cerr = fs_replace_commit(&rep, &touched);
        kept = ok && !cerr;
        if (status >= 200 && status < 300 && !kept) {
            char msg[384];
            if (resp.truncated)
                snprintf(msg, sizeof(msg), "response is larger than max_bytes "
                         "(%zu) — pass a larger max_bytes", max_bytes);
            else if (touched)
                snprintf(msg, sizeof(msg), "save_to: writing %.200s failed (%s);"
                         " it may be incomplete", save_to, fs_strerror(cerr, 1));
            else if (cerr)
                snprintf(msg, sizeof(msg), "save_to: cannot replace %.200s: %s",
                         save_to, fs_strerror(cerr, 1));
            else
                snprintf(msg, sizeof(msg), "save_to: write failed");
            r.error = strdup(msg);
            http_response_free(&resp);
            return r;
        }
    }

    if (status == -1 || status == -2) {
        r.error = strdup(resp.err_detail[0] ? resp.err_detail : "HTTP request failed");
        http_response_free(&resp);
        return r;
    }
    r.saved = kept;
    r.saved_bytes = resp.sink_bytes;

    r.status = status;
    r.body = resp.data;
    r.body_len = resp.len;
    r.truncated = resp.truncated;
    memcpy(r.content_type, resp.content_type, sizeof(r.content_type));
    r.headers_len = resp.headers.len;
    r.headers = buf_take(&resp.headers);
    /* Transfer ownership — don't free resp.data */
    return r;
}

void js_http_result_free(JsHttpResult *r) {
    free(r->body);
    free(r->error);
    free(r->headers);
    r->body = NULL;
    r->error = NULL;
    r->headers = NULL;
}

static int is_tchar(unsigned char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
           (c && strchr("!#$%&'*+-.^_`|~", c));
}

int js_http_header_next(const char **p, const char *end, char *name, size_t ncap,
                        const char **val, size_t *vlen) {
    while (*p < end) {
        const char *s = *p, *nl = memchr(s, '\n', (size_t)(end - s));
        const char *e = nl ? nl : end;
        *p = nl ? nl + 1 : end;
        if (e > s && e[-1] == '\r') e--;
        const char *c = s;
        while (c < e && is_tchar((unsigned char)*c)) c++;
        size_t n = (size_t)(c - s);
        if (n == 0 || c == e || *c != ':' || n >= ncap) continue;
        for (size_t i = 0; i < n; i++) name[i] = (char)tolower((unsigned char)s[i]);
        name[n] = '\0';
        const char *v = c + 1;
        while (v < e && (*v == ' ' || *v == '\t')) v++;
        while (e > v && (e[-1] == ' ' || e[-1] == '\t')) e--;
        *val = v;
        *vlen = (size_t)(e - v);
        return 1;
    }
    return 0;
}

int js_http_url_host(const char *url, char *out, size_t cap) {
    const char *p = url ? strstr(url, "://") : NULL;
    if (!p) return -1;
    p += 3;
    const char *end = p + strcspn(p, "/?#");
    const char *at = memchr(p, '@', (size_t)(end - p));
    if (at) p = at + 1;
    if (*p == '[') {
        const char *rb = memchr(p, ']', (size_t)(end - p));
        if (!rb) return -1;
        p++; end = rb;
    } else {
        const char *colon = memchr(p, ':', (size_t)(end - p));
        if (colon) end = colon;
    }
    size_t n = (size_t)(end - p);
    if (n == 0 || n >= cap) return -1;
    memcpy(out, p, n);
    out[n] = '\0';
    return 0;
}

char *js_http_denied_hint(const char *url, char **rules, size_t n) {
    char host[256];
    if (js_http_url_host(url, host, sizeof(host)) != 0) return NULL;
    if (host_match(rules, n, host)) return NULL;
    size_t cap = 2 * strlen(host) + 192;
    char *msg = malloc(cap);
    if (!msg) return NULL;
    snprintf(msg, cap,
             "host '%s' is not in your allowed hosts — request it with "
             "request_config {\"changes\":{\"grants\":{\"hosts\":[\"%s\"]}}}",
             host, host);
    return msg;
}
