#define _POSIX_C_SOURCE 200809L
#include "js_http_fetch.h"
#include "http.h"
#include "host_match.h"
#include "sandbox.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>

int js_http_body_is_binary(const char *body, size_t len) {
    return body && len && memchr(body, 0, len) != NULL;
}

JsHttpResult js_http_fetch_exec(const char *url, const char *method,
                                const char *req_body, const char **headers,
                                int timeout_secs, const char *save_to,
                                size_t max_bytes, const char *proxy_unix) {
    JsHttpResult r = {.status = -1, .body = NULL, .body_len = 0, .error = NULL};

    /* Scheme guard only — egress (host/IP/redirect gating) is enforced per-hop
     * by the broker proxy's decide(), reached via HTTP_PROXY. */
    if (!url || (strncmp(url, "http://", 7) != 0 && strncmp(url, "https://", 8) != 0)) {
        r.error = strdup("url must start with http:// or https://");
        return r;
    }

    if (!method) method = "GET";

    /* The body goes to a temporary beside save_to and is renamed over it only
     * when complete, so a failed refresh leaves the old copy as it was. The
     * temporary is checked too: the check resolves a symlinked save_to to its
     * target, but the temporary lives in save_to's own directory. */
    FILE *sink = NULL;
    char tmp[PATH_MAX] = "";
    if (save_to) {
        if (max_bytes == 0) max_bytes = JS_HTTP_SAVE_MAX_DEFAULT;
        if (max_bytes > JS_HTTP_SAVE_MAX_CEILING) max_bytes = JS_HTTP_SAVE_MAX_CEILING;
        int fd = -1, ok = sandbox_path_check(save_to, 1) == 0;
        for (int i = 0; ok && fd < 0 && i < 10; i++) {
            errno = ENAMETOOLONG;
            if (snprintf(tmp, sizeof(tmp), "%s.%ld-%d.part", save_to,
                         (long)getpid(), i) >= (int)sizeof(tmp) ||
                sandbox_path_check(tmp, 1) != 0) break;
            /* O_EXCL: never follow a planted link or reuse someone's file;
             * 0666 & ~umask is what fopen("wb") gave the file before. */
            fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
            if (fd < 0 && errno != EEXIST) break;
        }
        sink = fd >= 0 ? fdopen(fd, "wb") : NULL;
        if (!sink) {
            int e = errno;
            if (fd >= 0) { close(fd); unlink(tmp); }
            char msg[384];
            snprintf(msg, sizeof(msg), "save_to: cannot create %.200s: %s",
                     save_to, strerror(e));
            r.error = strdup(msg);
            return r;
        }
    }

    HttpRequestOpts opts = {
        .url = url,
        .method = method,
        .body = (strcmp(method, "POST") == 0 || strcmp(method, "PUT") == 0) ? (req_body ? req_body : "") : NULL,
        .headers = headers,
        .timeout = (timeout_secs > 0 && timeout_secs <= JS_HTTP_TIMEOUT_MAX)
                   ? timeout_secs : JS_HTTP_TIMEOUT_DEFAULT,
        .follow_redirects = 1,
        .max_redirects = 5,
        .max_response_bytes = sink ? max_bytes : JS_HTTP_BODY_MAX,
        .user_agent = "cclaw/1.0",
        .sink = sink,
        .proxy_unix = proxy_unix,
    };

    HttpResponse resp = {0};
    int status = http_do(&opts, &resp);

    /* The file is replaced only by a complete 2xx body; anything else would
     * be a partial or empty file that looks like a download. */
    int kept = 0;
    if (sink) {
        int werr = ferror(sink);
        werr |= (fclose(sink) != 0);
        kept = status >= 200 && status < 300 && !resp.truncated && !werr &&
               rename(tmp, save_to) == 0;
        if (!kept) unlink(tmp);
        if (status >= 200 && status < 300 && !kept) {
            char msg[160];
            if (resp.truncated)
                snprintf(msg, sizeof(msg), "response is larger than max_bytes "
                         "(%zu) — pass a larger max_bytes", max_bytes);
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
    /* Transfer ownership — don't free resp.data */
    return r;
}

void js_http_result_free(JsHttpResult *r) {
    free(r->body);
    free(r->error);
    r->body = NULL;
    r->error = NULL;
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
