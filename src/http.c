#define _GNU_SOURCE
#include "http.h"
#include "buf.h"
#include "log.h"
#include "util.h"
#include <curl/curl.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdio.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

/* Strip leading whitespace (provider keep-alive newlines) from response in-place */
static void resp_strip_leading_ws(HttpResponse *resp) {
    if (!resp->data || resp->len == 0) return;
    size_t skip = 0;
    while (skip < resp->len && (resp->data[skip] == '\n' || resp->data[skip] == '\r'
                                || resp->data[skip] == ' ' || resp->data[skip] == '\t'))
        skip++;
    if (skip == 0) return;
    resp->len -= skip;
    memmove(resp->data, resp->data + skip, resp->len + 1);
}

/* Context passed to curl write callback — keeps the Buf and size cap together */
typedef struct {
    Buf *buf;
    size_t max_bytes;
    int truncated;          /* set when the cap was hit and the transfer aborted */
    FILE *sink;             /* 2xx bodies go here instead of buf (may be NULL) */
    size_t sunk;
    CURL *curl;
    int sink_decided, to_sink;
} WriteCbCtx;

static size_t write_cb(void *ptr, size_t size, size_t nmemb, void *userdata) {
    size_t bytes = size * nmemb;
    WriteCbCtx *ctx = userdata;
    Buf *b = ctx->buf;

    if (ctx->sink && !ctx->sink_decided) {
        /* Redirect bodies never reach this callback, so the status at the
         * first body byte is the final one. */
        long code = 0;
        curl_easy_getinfo(ctx->curl, CURLINFO_RESPONSE_CODE, &code);
        ctx->to_sink = (code >= 200 && code < 300);
        ctx->sink_decided = 1;
    }
    if (ctx->to_sink) {
        if (ctx->max_bytes > 0 && ctx->sunk + bytes > ctx->max_bytes) {
            ctx->truncated = 1;
            return 0;
        }
        if (fwrite(ptr, 1, bytes, ctx->sink) != bytes) return 0;
        ctx->sunk += bytes;
        return bytes;
    }

    if (ctx->max_bytes > 0 && b->len + bytes > ctx->max_bytes) {
        /* Keep what fits, flag truncation, and abort by returning 0. curl reads
         * that as CURLE_WRITE_ERROR, which http_do recognizes (via the flag) as
         * a clean stop — an oversized page yields its first max_bytes instead of
         * a hard "Failure writing output to destination" that discards the lot. */
        size_t room = ctx->max_bytes - b->len;
        if (room) buf_append(b, (const char *)ptr, room);
        ctx->truncated = 1;
        return 0;
    }

    buf_append(b, (const char *)ptr, bytes);
    return b->oom ? 0 : bytes;
}

typedef struct {
    HttpResponse *resp;
    size_t keep;          /* opts->keep_headers */
} HeaderCtx;

/* The final response's header lines, for a caller that asked: a status line
 * starts a response over (curl reports every hop's headers), and a line
 * that would pass the cap is dropped whole. */
static void keep_header(HeaderCtx *h, const char *buf, size_t bytes) {
    Buf *b = &h->resp->headers;
    if (bytes >= 5 && memcmp(buf, "HTTP/", 5) == 0) { b->len = 0; return; }
    if (bytes <= 2 && (buf[0] == '\r' || buf[0] == '\n')) return;   /* the blank end */
    if (b->len + bytes <= h->keep) buf_append(b, buf, bytes);
}

/* capture Retry-After and Content-Type headers */
static size_t header_cb(char *buf, size_t size, size_t nmemb, void *userdata) {
    size_t bytes = size * nmemb;
    HeaderCtx *hc = userdata;
    HttpResponse *resp = hc->resp;
    if (hc->keep && bytes) keep_header(hc, buf, bytes);

    /* Case-insensitive header matching */
    if (bytes > 12) {
        const char *prefix = "retry-after:";
        int match = 1;
        for (size_t i = 0; i < 12; i++) {
            if (tolower((unsigned char)buf[i]) != prefix[i]) { match = 0; break; }
        }
        if (match) {
            const char *val = buf + 12;
            while (*val == ' ') val++;
            resp->retry_after = atoi(val);
            if (resp->retry_after < 1) resp->retry_after = 1;
        }
    }
    if (bytes > 13) {
        const char *prefix = "content-type:";
        int match = 1;
        for (size_t i = 0; i < 13; i++) {
            if (tolower((unsigned char)buf[i]) != prefix[i]) { match = 0; break; }
        }
        if (match) {
            const char *val = buf + 13;
            while (*val == ' ') val++;
            size_t vlen = bytes - (size_t)(val - buf);
            while (vlen > 0 && (val[vlen-1] == '\r' || val[vlen-1] == '\n')) vlen--;
            if (vlen >= sizeof(resp->content_type)) vlen = sizeof(resp->content_type) - 1;
            memcpy(resp->content_type, val, vlen);
            resp->content_type[vlen] = '\0';
        }
    }
    return bytes;
}

/* CURLOPT_DEBUGFUNCTION callback: logs headers and info text at TRACE level.
 * Skips CURLINFO_DATA_IN/OUT (body bytes) to avoid flooding the log with
 * multi-MB LLM responses. */
static int http_debug_cb(CURL *handle, curl_infotype type, char *data,
                         size_t size, void *userptr) {
    (void)handle; (void)userptr;
    if (type == CURLINFO_DATA_IN || type == CURLINFO_DATA_OUT)
        return 0;  /* skip body */
    if (type == CURLINFO_SSL_DATA_IN || type == CURLINFO_SSL_DATA_OUT)
        return 0;  /* skip raw TLS bytes */

    /* Trim trailing newline for cleaner log lines */
    while (size > 0 && (data[size - 1] == '\n' || data[size - 1] == '\r'))
        size--;
    if (size == 0) return 0;

    const char *tag = (type == CURLINFO_TEXT)      ? "info" :
                      (type == CURLINFO_HEADER_OUT) ? "req" :
                      (type == CURLINFO_HEADER_IN)  ? "resp" : "?";
    LOG_TRACE_("curl %s: %.*s", tag, (int)size, data);
    return 0;
}

/* NE_CODE (HttpRequestOpts.proxy_unix): curl's connection is a unix socket
 * to the egress proxy, handed over already connected, and curl asks the
 * proxy for each tunnel with CONNECT. The proxy address it is given is a
 * numeric placeholder never dialled, so nothing is resolved here: the proxy
 * resolves, filters and dials. A path past sun_path goes through a
 * descriptor for its directory (/proc/self/fd), as proxy_bind binds it.
 *
 * libcurl 7.88.0/7.88.1 (Debian 12 Bookworm) has an upstream regression
 * (curl#10557) where CURL_SOCKOPT_ALREADY_CONNECTED is ignored and libcurl
 * calls connect() on `address` anyway; for 7.88.x only, fill `address`
 * (Curl_sockaddr_ex, backed by sockaddr_un) and let libcurl call connect(). */
typedef struct {
    const char *path;
    int dirfd;
    int curl_788;
} ProxyUnixCtx;

static int proxy_unix_addr(ProxyUnixCtx *ctx, struct sockaddr_un *a) {
    memset(a, 0, sizeof(*a));
    a->sun_family = AF_UNIX;
    if (strlen(ctx->path) < sizeof(a->sun_path)) {
        memcpy(a->sun_path, ctx->path, strlen(ctx->path) + 1);
        return 0;
    }
    const char *sl = strrchr(ctx->path, '/');
    if (!sl) return -1;
    if (ctx->dirfd < 0) {
        char dir[PATH_MAX];
        if (snprintf(dir, sizeof(dir), "%.*s", (int)(sl - ctx->path), ctx->path) >= (int)sizeof(dir))
            return -1;
        ctx->dirfd = open(dir, O_PATH | O_DIRECTORY | O_CLOEXEC);
        if (ctx->dirfd < 0) return -1;
    }
    snprintf(a->sun_path, sizeof(a->sun_path), "/proc/self/fd/%d/%s", ctx->dirfd, sl + 1);
    return 0;
}

static curl_socket_t proxy_unix_open(void *clientp, curlsocktype purpose,
                                     struct curl_sockaddr *address) {
    (void)purpose;
    ProxyUnixCtx *ctx = clientp;
    struct sockaddr_un a;
    if (proxy_unix_addr(ctx, &a) != 0) return CURL_SOCKET_BAD;
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return CURL_SOCKET_BAD;
    if (ctx->curl_788) {
        address->family = AF_UNIX;
        address->socktype = SOCK_STREAM;
        address->protocol = 0;
        address->addrlen = (unsigned int)sizeof(a);
        memcpy(&address->addr, &a, sizeof(a));
        return fd;
    }
    if (connect(fd, (struct sockaddr *)&a, sizeof(a)) != 0) { close(fd); fd = -1; }
    return fd >= 0 ? fd : CURL_SOCKET_BAD;
}

static int proxy_unix_connected(void *clientp, curl_socket_t fd, curlsocktype purpose) {
    (void)clientp; (void)fd; (void)purpose;
    return CURL_SOCKOPT_ALREADY_CONNECTED;
}

/* ── Bodies read from an open file ─────────────────────────────────── */

typedef struct {
    int fd;
    int64_t size, pos;
} FileSrc;

static size_t file_src_read(char *dest, size_t size, size_t nmemb, void *u) {
    FileSrc *f = u;
    size_t want = size * nmemb;
    if ((int64_t)want > f->size - f->pos) want = (size_t)(f->size - f->pos);
    if (want == 0) return 0;
    ssize_t r;
    do r = pread(f->fd, dest, want, (off_t)f->pos); while (r < 0 && errno == EINTR);
    /* The file shrank or failed under us: the declared length can no
     * longer be met, so end the transfer rather than send a short body. */
    if (r <= 0) return CURL_READFUNC_ABORT;
    f->pos += r;
    return (size_t)r;
}

static int file_src_seek(void *u, curl_off_t offset, int origin) {
    FileSrc *f = u;
    if (origin != SEEK_SET || offset < 0 || offset > f->size) return CURL_SEEKFUNC_FAIL;
    f->pos = offset;
    return CURL_SEEKFUNC_OK;
}

static void file_src_free(void *u) {
    free(u);
}

curl_mime *http_build_mime(CURL *c, const HttpMimePart *parts, size_t n) {
    curl_mime *mime = curl_mime_init(c);
    if (!mime) return NULL;
    int bad = 0;
    for (size_t i = 0; i < n && !bad; i++) {
        const HttpMimePart *p = &parts[i];
        curl_mimepart *mp = curl_mime_addpart(mime);
        bad = !mp || curl_mime_name(mp, p->name) != CURLE_OK;
        if (bad) break;
        if (p->file_path) {
            bad = curl_mime_filedata(mp, p->file_path) != CURLE_OK;
        } else if (p->data) {
            bad = curl_mime_data(mp, p->data, p->data_len) != CURLE_OK;
        } else {
            FileSrc *f = malloc(sizeof(*f));
            bad = !f;
            if (f) {
                *f = (FileSrc){ p->fd, p->file_size, 0 };
                /* curl owns f from here: file_src_free runs with the part */
                bad = curl_mime_data_cb(mp, (curl_off_t)p->file_size, file_src_read,
                                        file_src_seek, file_src_free, f) != CURLE_OK;
            }
        }
        bad = bad || (p->filename && curl_mime_filename(mp, p->filename) != CURLE_OK) ||
              (p->mime_type && curl_mime_type(mp, p->mime_type) != CURLE_OK);
    }
    if (bad) { curl_mime_free(mime); return NULL; }
    return mime;
}

/* General-purpose HTTP request */
int http_do(const HttpRequestOpts *opts, HttpResponse *resp) {
    memset(resp, 0, sizeof(*resp));
    if (!opts || !opts->url) return -1;

    Buf body = {0};
    WriteCbCtx wctx = { .buf = &body, .max_bytes = opts->max_response_bytes,
                        .sink = opts->sink };

    int own_curl = 0;
    CURL *curl = opts->curl_handle;
    if (!curl) {
        curl = curl_easy_init();
        own_curl = 1;
    } else {
        curl_easy_reset(curl);
    }
    if (!curl) return -1;

    wctx.curl = curl;
    char errbuf[CURL_ERROR_SIZE] = "";
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, errbuf);
    curl_easy_setopt(curl, CURLOPT_URL, opts->url);
    const char *ca = util_ca_bundle(NULL);
    if (ca) curl_easy_setopt(curl, CURLOPT_CAINFO, ca);

    /* Method */
    int is_post = (opts->body || opts->upload || opts->mime);
    const char *method = opts->method;
    if (!method) method = is_post ? "POST" : "GET";

    FileSrc usrc = { -1, 0, 0 };
    curl_mime *mime = NULL;
    if (opts->upload) {
        /* An upload with a known size sends Content-Length; any verb but
         * PUT is set over it. */
        usrc = (FileSrc){ opts->upload->fd, opts->upload->size, 0 };
        curl_easy_setopt(curl, CURLOPT_UPLOAD, 1L);
        curl_easy_setopt(curl, CURLOPT_INFILESIZE_LARGE, (curl_off_t)usrc.size);
        curl_easy_setopt(curl, CURLOPT_READFUNCTION, file_src_read);
        curl_easy_setopt(curl, CURLOPT_READDATA, &usrc);
        curl_easy_setopt(curl, CURLOPT_SEEKFUNCTION, file_src_seek);
        curl_easy_setopt(curl, CURLOPT_SEEKDATA, &usrc);
        if (strcmp(method, "PUT") != 0) curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, method);
    } else if (strcmp(method, "POST") == 0) {
        curl_easy_setopt(curl, CURLOPT_POST, 1L);
    } else if (strcasecmp(method, "HEAD") == 0) {
        /* As a custom request curl reads the Content-Length bytes a HEAD
         * answer never carries, and the call ends at its timeout. */
        curl_easy_setopt(curl, CURLOPT_NOBODY, 1L);
    } else if (strcmp(method, "GET") != 0) {
        curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, method);
    }

    /* Body */
    if (opts->body) {
        curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE,
                         (curl_off_t)(opts->body_len ? opts->body_len : strlen(opts->body)));
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, opts->body);
    } else if (opts->mime) {
        mime = http_build_mime(curl, opts->mime, opts->mime_n);
        if (!mime) {
            snprintf(resp->err_detail, sizeof(resp->err_detail), "cannot build the multipart body");
            if (own_curl) curl_easy_cleanup(curl);
            return -1;
        }
        curl_easy_setopt(curl, CURLOPT_MIMEPOST, mime);
    }

    /* Headers */
    struct curl_slist *hlist = NULL;
    int expect = 0;
    if (opts->headers) {
        for (const char **h = opts->headers; *h; h++) {
            hlist = curl_slist_append(hlist, *h);
            expect |= ascii_strncasecmp(*h, "expect:", 7) == 0;
        }
    }
    /* curl asks a server for "100 Continue" before a large body and waits
     * up to a second for it; many never answer. */
    if (!expect && (opts->upload || opts->mime || opts->body_len))
        hlist = curl_slist_append(hlist, "Expect:");

    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hlist);

    /* Timeout */
    long timeout = opts->timeout > 0 ? opts->timeout : 300L;
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, timeout);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 10L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 90L);

    /* Redirects */
    if (opts->follow_redirects) {
        curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
        curl_easy_setopt(curl, CURLOPT_MAXREDIRS, opts->max_redirects > 0 ? (long)opts->max_redirects : 5L);
        /* A redirect leads to a web address and nothing else. The release
         * build has no other protocol; a system libcurl usually has ftp. */
#if LIBCURL_VERSION_NUM >= 0x075500
        curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS_STR, "http,https");
#else
        curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS, (long)(CURLPROTO_HTTP | CURLPROTO_HTTPS));
#endif
    }

    /* Ask for every encoding this libcurl can decode (none: "identity").
     * max_response_bytes counts decoded bytes, so a small compressed body
     * cannot expand past the caller's cap. */
    curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");

    ProxyUnixCtx pctx = { .path = opts->proxy_unix, .dirfd = -1, .curl_788 = 0 };
    if (opts->proxy_unix) {
        const curl_version_info_data *vi = curl_version_info(CURLVERSION_NOW);
        pctx.curl_788 = vi && vi->version_num >= 0x075800 && vi->version_num < 0x080000;
        curl_easy_setopt(curl, CURLOPT_PROXY, "http://127.0.0.1:9");
        curl_easy_setopt(curl, CURLOPT_HTTPPROXYTUNNEL, 1L);
        curl_easy_setopt(curl, CURLOPT_NOPROXY, "");
        curl_easy_setopt(curl, CURLOPT_OPENSOCKETFUNCTION, proxy_unix_open);
        curl_easy_setopt(curl, CURLOPT_OPENSOCKETDATA, &pctx);
        if (!pctx.curl_788)
            curl_easy_setopt(curl, CURLOPT_SOCKOPTFUNCTION, proxy_unix_connected);
    }

    /* User agent */
    if (opts->user_agent)
        curl_easy_setopt(curl, CURLOPT_USERAGENT, opts->user_agent);

    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &wctx);

    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, header_cb);
    HeaderCtx hctx = { resp, opts->keep_headers };
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &hctx);

    /* Wire-level debug: headers, TLS info, timing — gated on TRACE so it costs
     * nothing at lower levels. Skips DATA_IN/DATA_OUT (body) to avoid logging
     * multi-MB LLM responses. */
    if (cclaw_log_level() >= LOG_LEVEL_TRACE) {
        curl_easy_setopt(curl, CURLOPT_VERBOSE, 1L);
        curl_easy_setopt(curl, CURLOPT_DEBUGFUNCTION, http_debug_cb);
        curl_easy_setopt(curl, CURLOPT_DEBUGDATA, NULL);
    }

    CURLcode rc = curl_easy_perform(curl);
    if (pctx.dirfd >= 0) close(pctx.dirfd);

    /* A write callback that hit the response cap aborts with WRITE_ERROR by
     * design (ctx.truncated distinguishes it from a genuine write/OOM error);
     * recover it as a successful, truncated transfer so the partial body and
     * the real HTTP status survive. */
    if (rc == CURLE_WRITE_ERROR && wctx.truncated) {
        rc = CURLE_OK;
        resp->truncated = 1;
    }
    resp->sink_bytes = wctx.sunk;

    long status = -1;
    if (rc == CURLE_OK) {
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
        /* Task 6: connection reuse metrics (visible at TRACE level via caller) */
        long num_connects = 0;
        curl_easy_getinfo(curl, CURLINFO_NUM_CONNECTS, &num_connects);
        resp->conn_reused = (num_connects == 0);
        curl_easy_getinfo(curl, CURLINFO_STARTTRANSFER_TIME, &resp->ttfb);
        curl_easy_getinfo(curl, CURLINFO_APPCONNECT_TIME, &resp->tls_time);
    } else if (rc == CURLE_OPERATION_TIMEDOUT)
        status = -2;

    /* Stash curl error */
    if (rc != CURLE_OK && resp->err_detail[0] == '\0') {
        const char *msg = errbuf[0] ? errbuf : curl_easy_strerror(rc);
        snprintf(resp->err_detail, sizeof(resp->err_detail), "%s", msg);
        LOG_DEBUG_("http_do fail curl_code=%d err=%s", (int)rc, msg);
    }

    curl_slist_free_all(hlist);
    if (own_curl) curl_easy_cleanup(curl);
    else curl_easy_setopt(curl, CURLOPT_MIMEPOST, NULL);
    curl_mime_free(mime);   /* after the handle that used it */

    /* Move accumulated body into resp's caller-visible fields. A transfer
     * that produced no bytes keeps data NULL (not "") so callers can fall
     * back to err_detail; OOM mid-body likewise surfaces as NULL. */
    if (body.len > 0) {
        resp->len = body.len;
        resp->data = buf_take(&body);
        if (!resp->data) resp->len = 0;
    } else {
        buf_free(&body);
    }

    resp_strip_leading_ws(resp);

    return (int)status;
}

int http_post(const char *url, const char **headers, const char *body,
              HttpResponse *resp) {
    HttpRequestOpts opts = {
        .url = url,
        .method = "POST",
        .body = body,
        .headers = headers,
    };
    return http_do(&opts, resp);
}


void http_response_free(HttpResponse *resp) {
    free(resp->data);
    resp->data = NULL;
    resp->len = 0;
    buf_free(&resp->headers);
}
