#ifndef CCLAW_HTTP_H
#define CCLAW_HTTP_H

/* Blocking HTTP client — a thin libcurl wrapper used for LLM and channel
 * requests. Owns the HttpResponse buffer and the response-size cap.
 */

#include "buf.h"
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

/* Streaming upload read callback */
typedef size_t (*HttpReadFn)(char *dest, size_t size, size_t nmemb, void *userdata);

/* General-purpose HTTP request options */
typedef struct {
    const char *url;
    const char *method;          /* GET, POST, PUT, DELETE (default: GET, or POST if body/read_cb set) */
    const char *body;            /* Static body (mutually exclusive with read_cb) */
    const char **headers;        /* NULL-terminated array, or NULL */
    long timeout;                /* Seconds, 0 = default 300 */
    int follow_redirects;        /* 1 = follow, 0 = don't */
    int max_redirects;           /* Max redirects if following (default 5) */
    size_t max_response_bytes;   /* 0 = unlimited */
    HttpReadFn read_cb;          /* Streaming upload (chunked transfer) */
    void *read_data;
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
