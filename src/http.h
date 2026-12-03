#ifndef CCLAW_HTTP_H
#define CCLAW_HTTP_H

/* Blocking HTTP client — a thin libcurl wrapper used for LLM and channel
 * requests. Owns the HttpResponse buffer and the response-size cap.
 */

#include "buf.h"
#include <curl/curl.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

/* HTTP response. data stays NULL when the transfer produced no body. */
typedef struct {
    char *data;
    size_t len;
    int retry_after;        /* Retry-After header value in seconds, 0 if absent */
    char content_type[128]; /* Content-Type header value, empty if absent */
    char err_detail[256];   /* curl error description on failure */
    int truncated;          /* 1 if body was cut at max_response_bytes */
    size_t sink_bytes;      /* bytes written to opts->sink (0 without one) */
    /* Timing metrics (populated on success) */
    double ttfb;            /* CURLINFO_STARTTRANSFER_TIME — first byte received */
    double tls_time;        /* CURLINFO_APPCONNECT_TIME — TLS handshake */
    int conn_reused;        /* 1 if CURLINFO_NUM_CONNECTS == 0 */
    /* With opts->keep_headers: the header lines of the final response as
     * they came ("Name: value\r\n" each, status line left out), restarted at
     * every status line (a redirect hop, a 100 Continue, a proxy's CONNECT
     * answer), whole lines only up to keep_headers bytes. */
    Buf headers;
} HttpResponse;

/* A request body that is an open regular file: sent with its exact size as
 * Content-Length (never chunked), read with pread so a redirect can rewind
 * it. The caller opened it (through the path check) and closes it. */
typedef struct {
    int fd;
    int64_t size;
} HttpUpload;

/* One part of a multipart/form-data body. Its content is, by the first that
 * is set: file_path (curl opens it: only for a path the caller has already
 * checked and nothing else can swap, as the channel runner's own media
 * spool), data (data_len bytes; "" for an empty part), else fd, an open
 * regular file of file_size bytes read with pread — the open file is what is
 * sent, so nothing can change between the path check and the read. */
typedef struct {
    const char *name;        /* the form field (required) */
    const char *data;
    size_t data_len;
    int fd;
    int64_t file_size;
    const char *file_path;
    const char *filename;    /* Content-Disposition filename, or NULL */
    const char *mime_type;   /* the part's Content-Type, or NULL */
} HttpMimePart;

/* The parts as a curl_mime for CURLOPT_MIMEPOST on c, or NULL when one
 * cannot be built. The caller frees it with curl_mime_free once the transfer
 * using it is done; the fds stay the caller's. */
curl_mime *http_build_mime(CURL *c, const HttpMimePart *parts, size_t n);

/* General-purpose HTTP request options */
typedef struct {
    const char *url;
    const char *method;          /* GET, POST, PUT, DELETE (default: GET, or POST with a body) */
    const char *body;            /* Static body; one of body, upload, mime */
    size_t body_len;             /* bytes in body (it may hold NULs); 0 = strlen */
    const char **headers;        /* NULL-terminated array, or NULL */
    long timeout;                /* Seconds, 0 = default 300 */
    int follow_redirects;        /* 1 = follow, 0 = don't */
    int max_redirects;           /* Max redirects if following (default 5) */
    size_t max_response_bytes;   /* 0 = unlimited */
    const HttpUpload *upload;    /* the body is this file, streamed */
    const HttpMimePart *mime;    /* the body is multipart/form-data of these */
    size_t mime_n;
    const char *user_agent;      /* NULL = no User-Agent header */
    void *curl_handle;           /* If non-NULL, reuse this CURL* (caller owns lifecycle) */
    /* If non-NULL, a 2xx body streams here instead of into resp->data — it is
     * never held in memory, and max_response_bytes then caps the file. Any
     * other status still lands in resp->data, so the caller can show the
     * server's error text. Caller opens and closes it. */
    FILE *sink;
    /* If non-NULL, the path of the egress proxy's unix socket (proxy.c):
     * every connection, each redirect hop included, is a tunnel through it,
     * and this process resolves no name and opens no inet socket of its own.
     * What enforces network levels in cclaw's own code (NE_CODE). */
    const char *proxy_unix;
    /* 0, or keep the final response's header lines in resp->headers, at
     * most this many bytes of them. */
    size_t keep_headers;
} HttpRequestOpts;

/* General-purpose HTTP request. Returns HTTP status, -1 on curl error, -2 on timeout. */
int http_do(const HttpRequestOpts *opts, HttpResponse *resp);

/* Test-only utility (e2e suites) — not a production path; use http_do.
 * POST JSON body to url with given headers (NULL-terminated array).
 * Returns HTTP status code, or -1 on curl error. */
int http_post(const char *url, const char **headers, const char *body,
              HttpResponse *resp);

/* Free response buffer. */
void http_response_free(HttpResponse *resp);

#endif
