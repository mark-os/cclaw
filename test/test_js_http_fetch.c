#define _GNU_SOURCE
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <dirent.h>
#include <pthread.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include "js_http_fetch.h"
#include "test_util.h"
#include "mock_server.h"
#include "qjs_helpers.h"

/* Egress (host/IP/redirect gating) is no longer a pre-flight in js_http_fetch —
 * it moved to the broker proxy's per-hop decide() (see test_proxy_decide.c).
 * The only validation left here is the scheme guard: http:// or https:// only. */
static void test_invalid_scheme(void) {
    JsHttpResult r = js_http_fetch_exec("ftp://example.com/file", "GET", NULL, NULL, 0, NULL, 0, NULL);
    assert(r.status == -1);
    assert(r.error && strstr(r.error, "http://"));
    js_http_result_free(&r);
}

/* ── Methods and bodies: a loopback server that answers "METHOD|CL|body" ── */

static int echo_conns;

static void *echo_server(void *arg) {
    int lfd = *(int *)arg;
    for (int i = 0; i < echo_conns; i++) {
        int c = accept(lfd, NULL, NULL);
        if (c < 0) break;              /* SO_RCVTIMEO: the client never came */
        struct timeval tv = { .tv_sec = 5 };
        setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        char req[2048], out[512];
        size_t len = 0;
        char *end = NULL;
        long cl = -1;
        for (;;) {                     /* headers, then Content-Length bytes */
            ssize_t n = read(c, req + len, sizeof(req) - 1 - len);
            if (n <= 0) break;
            len += (size_t)n;
            req[len] = '\0';
            if (!end && (end = strstr(req, "\r\n\r\n"))) {
                char *h = strcasestr(req, "\r\nContent-Length:");
                if (h && h < end) cl = atol(h + 17);
            }
            if (end && (size_t)(end + 4 - req) + (size_t)(cl > 0 ? cl : 0) <= len) break;
        }
        if (strncasecmp(req, "HEAD ", 5) == 0) {
            /* What a HEAD answer is: the length the body would have, and no
             * body. The connection stays open, as keep-alive leaves it. */
            const char *h = "HTTP/1.1 200 OK\r\nContent-Length: 1000\r\n\r\n";
            if (write(c, h, strlen(h)) < 0) { /* gone */ }
            while (read(c, req, sizeof(req)) > 0) {}
            close(c);
            continue;
        }
        char cls[24] = "-";
        if (cl >= 0) snprintf(cls, sizeof(cls), "%ld", cl);
        int bn = snprintf(out, sizeof(out), "%.*s|%s|%s", (int)strcspn(req, " "), req,
                          cls, end ? end + 4 : "");
        char hdr[128];
        int hn = snprintf(hdr, sizeof(hdr), "HTTP/1.1 200 OK\r\nContent-Length: %d\r\n"
                          "Connection: close\r\n\r\n", bn);
        if (write(c, hdr, (size_t)hn) < 0 || write(c, out, (size_t)bn) < 0) { /* gone */ }
        close(c);
    }
    return NULL;
}

/* A body goes out with any method that takes one: PATCH and DELETE dropped
 * it silently before. POST/PUT with none still send Content-Length: 0; a
 * GET or HEAD with one is refused before anything is sent. A HEAD returns at
 * its headers: sent as a custom request it waited for the Content-Length
 * bytes a HEAD answer never carries, until the call's timeout. */
static void test_method_body(void) {
    static const struct { const char *method, *body, *want; } t[] = {
        { "PATCH",  "p=1", "PATCH|3|p=1" },
        { "DELETE", "d=1", "DELETE|3|d=1" },
        { "DELETE", NULL,  "DELETE|-|" },
        { "POST",   NULL,  "POST|0|" },
        { "PUT",    "",    "PUT|0|" },
        { "GET",    NULL,  "GET|-|" },
        { "GET",    "",    "GET|-|" },
        { "GET",    "x",   NULL },
        { "head",   "x",   NULL },
        { "HEAD",   NULL,  "" },
        { "head",   NULL,  "" },
    };
    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = { .sin_family = AF_INET,
                             .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    socklen_t al = sizeof(a);
    struct timeval tv = { .tv_sec = 5 };
    assert(lfd >= 0 && bind(lfd, (struct sockaddr *)&a, sizeof(a)) == 0 &&
           listen(lfd, 4) == 0 && getsockname(lfd, (struct sockaddr *)&a, &al) == 0);
    setsockopt(lfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    echo_conns = 9;
    pthread_t th;
    pthread_create(&th, NULL, echo_server, &lfd);
    char url[64];
    snprintf(url, sizeof(url), "http://127.0.0.1:%d/x", ntohs(a.sin_port));
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        JsHttpBody b = { t[i].body, t[i].body ? strlen(t[i].body) : 0, NULL, NULL, 0 };
        JsHttpResult r = js_http_fetch_exec(url, t[i].method, &b, NULL, 5, NULL, 0, NULL);
        int ok = t[i].want ? r.status == 200 && strcmp(r.body ? r.body : "", t[i].want) == 0
                           : r.status == -1 && r.error && strstr(r.error, "no body");
        if (!ok) printf("    row %zu (%s): status=%d body=%s error=%s\n", i, t[i].method,
                        r.status, r.body ? r.body : "-", r.error ? r.error : "-");
        assert(ok);
        js_http_result_free(&r);
    }
    /* Nor may a HEAD's empty 2xx replace a saved file with nothing. */
    char keep[] = "/tmp/test_js_http_head_XXXXXX";
    int kfd = mkstemp(keep);
    assert(kfd >= 0 && write(kfd, "old", 3) == 3);
    close(kfd);
    JsHttpResult r = js_http_fetch_exec(url, "HEAD", NULL, NULL, 5, keep, 0, NULL);
    struct stat st;
    assert(r.status == -1 && r.error && strstr(r.error, "save_to"));
    assert(stat(keep, &st) == 0 && st.st_size == 3);
    js_http_result_free(&r);
    unlink(keep);
    pthread_join(th, NULL);
    close(lfd);
}

/* ── Binary bodies: a loopback server with one binary and one 404 path ── */

/* JPEG-shaped: magic, NULs, and bytes that are not valid UTF-8. */
static const unsigned char BIN[] = {
    0xFF, 0xD8, 0xFF, 0xE0, 0x00, 0x10, 'J', 'F', 'I', 'F', 0x00, 0x01,
    0x80, 0x81, 0xFE, 0xC0, 0x00, 0xFF, 0xD9
};
/* 7 base requests, 2 through a symlink, 2 into a read-only directory
 * (those 2 only when not root: see test_binary_download) */
static int bin_conns = 11;

static void *bin_server(void *arg) {
    int lfd = *(int *)arg;
    for (int i = 0; i < bin_conns; i++) {
        int c = accept(lfd, NULL, NULL);
        if (c < 0) break;              /* SO_RCVTIMEO: the client never came */
        char req[1024];
        ssize_t n = read(c, req, sizeof(req) - 1);
        req[n > 0 ? n : 0] = '\0';
        if (strstr(req, "GET /missing")) {
            const char *resp = "HTTP/1.1 404 Not Found\r\nContent-Length: 4\r\n"
                               "Connection: close\r\n\r\nnope";
            if (write(c, resp, strlen(resp)) < 0) { /* client gone */ }
        } else {
            char hdr[160];
            int hn = snprintf(hdr, sizeof(hdr),
                "HTTP/1.1 200 OK\r\nContent-Type: image/jpeg\r\n"
                "Content-Length: %zu\r\nConnection: close\r\n\r\n", sizeof(BIN));
            if (write(c, hdr, (size_t)hn) < 0 ||
                write(c, BIN, sizeof(BIN)) < 0) { /* client gone */ }
        }
        close(c);
    }
    return NULL;
}

static int file_size(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    unsigned char buf[256];
    int n = (int)fread(buf, 1, sizeof(buf), f);
    fclose(f);
    return (n == (int)sizeof(BIN) && memcmp(buf, BIN, sizeof(BIN)) == 0) ? n
         : (n == (int)sizeof(BIN) ? -2 : n);
}

/* Entries in dir besides . and .. — a leftover temporary shows up here. */
static int dir_count(const char *dir) {
    DIR *d = opendir(dir);
    int n = 0;
    for (struct dirent *e; d && (e = readdir(d)); )
        n += strcmp(e->d_name, ".") != 0 && strcmp(e->d_name, "..") != 0;
    if (d) closedir(d);
    return n;
}

static void write_old(const char *path) {
    FILE *f = fopen(path, "wb");
    assert(f && fputs("OLD", f) >= 0 && fclose(f) == 0);
}

static int is_link(const char *path) {
    struct stat st;
    return lstat(path, &st) == 0 && S_ISLNK(st.st_mode);
}

/* One save_to download; returns js's "status path" line (path undefined when
 * nothing was saved). */
static char *save(int port, const char *what, const char *to) {
    char code[512];
    snprintf(code, sizeof(code),
        "{\"code\":\"var r = http_request('http://127.0.0.1:%d/%s', {save_to:'%s'});"
        " r.status + ' ' + r.path + ' ' + r.error\"}", port, what, to);
    return test_js_eval_run_json(code);
}

static int is_old(const char *path) {
    char buf[8] = "";
    FILE *f = fopen(path, "rb");
    size_t n = f ? fread(buf, 1, sizeof(buf), f) : 0;
    if (f) fclose(f);
    return n == 3 && memcmp(buf, "OLD", 3) == 0;
}

/* http_request and binary responses, through js_eval: the string path refuses
 * them (it used to return a corrupted copy), save_to writes the exact bytes,
 * and a failed download leaves no file behind. */
static void test_binary_download(void) {
    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = { .sin_family = AF_INET,
                             .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    socklen_t al = sizeof(a);
    struct timeval tv = { .tv_sec = 5 };
    assert(lfd >= 0 && bind(lfd, (struct sockaddr *)&a, sizeof(a)) == 0 &&
           listen(lfd, 4) == 0 &&
           getsockname(lfd, (struct sockaddr *)&a, &al) == 0);
    setsockopt(lfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    if (geteuid() == 0) bin_conns -= 2;
    pthread_t th;
    pthread_create(&th, NULL, bin_server, &lfd);

    char dir[64], out[96], code[512];
    snprintf(dir, sizeof(dir), "/tmp/cclaw_test_bin_%d", (int)getpid());
    snprintf(out, sizeof(out), "%s/f.jpg", dir);
    mkdir(dir, 0700);
    int port = ntohs(a.sin_port);

    /* 1. no save_to: refused, and the message names the fix */
    snprintf(code, sizeof(code),
        "{\"code\":\"try { http_request('http://127.0.0.1:%d/img').body.length }"
        " catch (e) { String(e.message) }\"}", port);
    char *r = test_js_eval_run_json(code);
    assert(r && strstr(r, "binary") && strstr(r, "save_to"));
    free(r);

    /* 2. save_to: exact bytes on disk, {status, path, bytes} back */
    snprintf(code, sizeof(code),
        "{\"code\":\"var r = http_request('http://127.0.0.1:%d/img', {save_to:'%s'});"
        " r.status + ' ' + r.bytes + ' ' + r.path + ' [' + r.body + ']'\"}", port, out);
    r = test_js_eval_run_json(code);
    char want[128];
    snprintf(want, sizeof(want), "200 %zu %s []", sizeof(BIN), out);
    assert(r && strstr(r, want));
    assert(file_size(out) == (int)sizeof(BIN));
    free(r);
    unlink(out);

    /* 3. over max_bytes: an error, and no partial file */
    snprintf(code, sizeof(code),
        "{\"code\":\"var r = http_request('http://127.0.0.1:%d/img',"
        " {save_to:'%s', max_bytes: 4}); r.status + ' ' + r.error\"}", port, out);
    r = test_js_eval_run_json(code);
    assert(r && strstr(r, "-1 ") && strstr(r, "max_bytes"));
    assert(access(out, F_OK) != 0);
    free(r);

    /* 4. non-2xx: the server's text in body, no file */
    snprintf(code, sizeof(code),
        "{\"code\":\"var r = http_request('http://127.0.0.1:%d/missing',"
        " {save_to:'%s'}); r.status + ' ' + r.body + ' ' + r.path\"}", port, out);
    r = test_js_eval_run_json(code);
    assert(r && strstr(r, "404 nope undefined"));
    assert(access(out, F_OK) != 0);
    free(r);

    /* 5. a failed re-download keeps the copy already there (it used to be
     * truncated, then unlinked) and leaves no temporary beside it */
    const char *fail[] = { "/missing', {save_to:'%s'}",
                           "/img', {save_to:'%s', max_bytes: 4}" };
    for (size_t i = 0; i < 2; i++) {
        write_old(out);
        char call[96];
        snprintf(call, sizeof(call), fail[i], out);
        snprintf(code, sizeof(code),
            "{\"code\":\"var r = http_request('http://127.0.0.1:%d%s);"
            " r.status + ' ' + r.path\"}", port, call);
        r = test_js_eval_run_json(code);
        assert(r && strstr(r, "undefined"));
        assert(is_old(out) && dir_count(dir) == 1);
        free(r);
    }

    /* 6. a complete download replaces it, again with nothing left over */
    snprintf(code, sizeof(code),
        "{\"code\":\"http_request('http://127.0.0.1:%d/img', {save_to:'%s'}).bytes\"}",
        port, out);
    r = test_js_eval_run_json(code);
    assert(r && file_size(out) == (int)sizeof(BIN) && dir_count(dir) == 1);
    free(r);
    unlink(out);

    /* 7. through a symlink: the file it points at is written (as fopen and
     * fs.writeFile do) and the link stays a link — a rename over save_to
     * used to replace the link with a regular file */
    char link[96], scratch[96];
    snprintf(link, sizeof(link), "%s/link.jpg", dir);
    snprintf(scratch, sizeof(scratch), "%s_scratch", dir);
    mkdir(scratch, 0700);
    setenv("TMPDIR", scratch, 1);
    write_old(out);
    assert(symlink("f.jpg", link) == 0);
    r = save(port, "missing", link);
    assert(r && strstr(r, "404 undefined") && is_link(link) && is_old(out));
    free(r);
    r = save(port, "img", link);
    assert(r && strstr(r, "200 "));
    assert(is_link(link) && file_size(out) == (int)sizeof(BIN) && dir_count(dir) == 2);
    free(r);

    /* 8. a dangling link is refused before any request, and creates nothing
     * (the path check never saw where it points) */
    unlink(out);
    r = save(port, "img", link);
    assert(r && strstr(r, "-1 undefined") && strstr(r, "symbolic link"));
    assert(is_link(link) && access(out, F_OK) != 0 && dir_count(dir) == 1);
    free(r);
    unlink(link);

    /* 9. no file can be made beside the target (a grant naming that one
     * file; here a read-only directory): the body waits in scratch (TMPDIR)
     * and is copied in only when complete. It used to fail outright. */
    char ro[96], ro_file[128];
    snprintf(ro, sizeof(ro), "%s/ro", dir);
    snprintf(ro_file, sizeof(ro_file), "%s/f.bin", ro);
    mkdir(ro, 0700);
    write_old(ro_file);
    chmod(ro, 0500);
    if (geteuid() == 0) {
        printf("  SKIP: save_to copy-in-place (root ignores a read-only directory)\n");
    } else {
        r = save(port, "missing", ro_file);
        assert(r && strstr(r, "404 undefined") && is_old(ro_file));
        assert(dir_count(ro) == 1 && dir_count(scratch) == 0);
        free(r);
        r = save(port, "img", ro_file);
        assert(r && strstr(r, "200 ") && file_size(ro_file) == (int)sizeof(BIN));
        assert(dir_count(ro) == 1 && dir_count(scratch) == 0);
        free(r);
    }
    chmod(ro, 0700);
    unlink(ro_file);
    rmdir(ro);
    rmdir(scratch);
    unsetenv("TMPDIR");
    rmdir(dir);

    pthread_join(th, NULL);
    close(lfd);
}

/* http_request(url, {parse:'json'}): body is the value parsed from the
 * response's bytes. Any status is parsed (an API's 4xx is often JSON); an
 * empty body is null, and so is the body of a transport failure; a body the
 * 2 MB cap cut says it was cut instead of failing at its end; a body that is
 * not JSON names the URL and, off 2xx, the status. Combinations that cannot
 * mean anything are refused before any request. want_error: an error
 * containing want. parse did not exist on ab5452d (an unknown option). */
static void test_parse_json(void) {
    int port = mock_server_start();
    assert(port > 0);
    char *big = malloc(JS_HTTP_BODY_MAX + 1024);
    big[0] = '[';
    for (size_t i = 1; i < JS_HTTP_BODY_MAX + 1000; i += 2) memcpy(big + i, "1,", 2);
    big[JS_HTTP_BODY_MAX + 1001] = '\0';
    static const struct { int status; const char *body, *code, *want; int want_error; } t[] = {
        { 200, "{\"a\":[1,2]}",       "var r = http_request(U, {parse:'json'}); r.status + ' ' + r.body.a[1]", "200 2", 0 },
        { 404, "{\"error\":\"no\"}",  "var r = http_request(U, {parse:'json'}); r.status + ' ' + r.body.error", "404 no", 0 },
        { 200, "",                    "http_request(U, {parse:'json'}).body === null", "true", 0 },
        { 502, "<html>bad gateway</html>", "http_request(U, {parse:'json'})", "HTTP 502, and the body: not valid JSON", 1 },
        { 200, "{\"a\":",             "http_request(U, {parse:'json'})", "/v1/chat/completions'): not valid JSON", 1 },
        { 200, NULL,                  "http_request(U, {parse:'json'})", "was cut, so it cannot be parsed", 1 },
        { 0, NULL, "http_request(U, {parse:'json', save_to:'f.json'})", "cannot be combined with save_to", 1 },
        { 0, NULL, "http_request(U, {parse:'json', markdownify:true})", "cannot be combined with markdownify", 1 },
        { 0, NULL, "http_request(U, {parse:'yaml'})", "accepts only 'json'", 1 },
        { 0, NULL, "var r = http_request('http://127.0.0.1:1/', {parse:'json'}); r.status + ' ' + r.body", "-1 null", 0 },
    };
    int sent = 0;
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        if (t[i].status) {
            mock_server_enqueue(t[i].status, t[i].body ? t[i].body : big);
            sent++;
        }
        char code[512];
        snprintf(code, sizeof(code), "var U = 'http://127.0.0.1:%d/v1/chat/completions'; %s",
                 port, t[i].code);
        int is_error = 0;
        char *r = qjs_eval_run(code, NULL, NULL, NULL, 10, &is_error);
        int ok = r && (t[i].want_error ? is_error && strstr(r, t[i].want)
                                       : !is_error && strcmp(r, t[i].want) == 0);
        if (!ok) printf("    row %zu: %.300s\n", i, r ? r : "(null)");
        assert(ok);
        free(r);
    }
    assert(mock_server_request_count() == sent);
    free(big);
    mock_server_stop();
}

/* Header lines are the server's bytes. Each row is a block as http_do keeps
 * it and the headers js_http_header_next takes out of it, as "name=value;".
 * Malformed lines are skipped, never misread: no colon, an empty or
 * non-token name (a space before the colon, a NUL, a control byte), a name
 * too long for the buffer, a folded continuation line; bare "\n" and a
 * missing last newline still end a line. */
static void test_header_parse(void) {
    static const struct { const char *in; size_t len; const char *want; } t[] = {
        { "Content-Type: text/html\r\nX-A:  1 \r\n", 0, "content-type=text/html;x-a=1;" },
        { "ETag: \"abc\"\nLAST: x", 0, "etag=\"abc\";last=x;" },
        { "Empty:\r\nX: \t\r\n", 0, "empty=;x=;" },
        { "no colon here\r\nOK: 1\r\n", 0, "ok=1;" },
        { ": novalue\r\nBad Name: 2\r\nBad\x01: 3\r\nOK: 4\r\n", 0, "ok=4;" },
        { " folded: 5\r\n\tcont\r\nA: b: c\r\n", 0, "a=b: c;" },
        { "N\0ul: 6\r\nZ: 7\r\n", 14, "z=7;" },
        { "V: has\0nul\r\n", 12, "v=has\\0nul;" },
        { "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA: long\r\nB: 8\r\n", 0, "b=8;" },
        { "\r\n\r\n\n", 0, "" },
        { "", 0, "" },
        { "C:\r", 0, "c=;" },
    };
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        const char *p = t[i].in, *end = p + (t[i].len ? t[i].len : strlen(p));
        char name[64], got[256] = "";
        const char *v;
        size_t vl;
        while (js_http_header_next(&p, end, name, sizeof(name), &v, &vl)) {
            size_t o = strlen(got);
            snprintf(got + o, sizeof(got) - o, "%s=", name);
            for (size_t k = 0; k < vl; k++) {
                o = strlen(got);
                snprintf(got + o, sizeof(got) - o, v[k] ? "%c" : "\\0", v[k]);
            }
            o = strlen(got);
            snprintf(got + o, sizeof(got) - o, ";");
        }
        if (strcmp(got, t[i].want)) printf("    row %zu: got [%s] want [%s]\n", i, got, t[i].want);
        assert(strcmp(got, t[i].want) == 0);
    }
}

/* http_request's headers: the final response's only (a redirect hop's are
 * dropped), names lower-cased, a repeated header comma-joined. None of it
 * existed on the commit before. */
static void test_response_headers(void) {
    int port = mock_server_start();
    assert(port > 0);
    const char *hop[] = { "Location: /v1/chat/completions", "X-Hop: 1", NULL };
    const char *fin[] = { "X-Dup: a", "x-dup: b", "X-Mixed-Case: Yes", NULL };
    mock_server_enqueue_with_headers(302, "", hop);
    mock_server_enqueue_with_headers(200, "ok", fin);
    char code[512];
    snprintf(code, sizeof(code), "var h = http_request('http://127.0.0.1:%d/v1/chat/completions').headers;"
             " [h['x-dup'], h['x-mixed-case'], 'x-hop' in h, 'location' in h,"
             " typeof h['content-length']].join('|')", port);
    int is_error = 0;
    char *r = qjs_eval_run(code, NULL, NULL, NULL, 10, &is_error);
    int ok = r && !is_error && strcmp(r, "a, b|Yes|false|false|string") == 0 &&
             mock_server_request_count() == 2;   /* the redirect was followed */
    if (!ok) printf("    headers: %s\n", r ? r : "(null)");
    assert(ok);
    free(r);
    /* 40 headers of 1000 bytes: no more than the 16 KiB cap is kept */
    static char big[40][1024];
    const char *many[41];
    for (int i = 0; i < 40; i++) {
        snprintf(big[i], sizeof(big[i]), "X-Big-%02d: %0990d", i, 0);
        many[i] = big[i];
    }
    many[40] = NULL;
    mock_server_enqueue_with_headers(200, "ok", many);
    snprintf(code, sizeof(code), "var h = http_request('http://127.0.0.1:%d/v1/chat/completions').headers;"
             " var n = Object.keys(h).filter(function (k) { return /^x-big/.test(k); }).length;"
             " (n > 5 && n < 17) + ' ' + h['x-big-00'].length", port);
    r = qjs_eval_run(code, NULL, NULL, NULL, 10, &is_error);
    ok = r && !is_error && strcmp(r, "true 990") == 0;
    if (!ok) printf("    headers cap: %s\n", r ? r : "(null)");
    assert(ok);
    free(r);
    mock_server_stop();
}

int main(void) {
    TEST_INIT();
    printf("test_js_http_fetch:\n");
    RUN(test_invalid_scheme);
    RUN(test_method_body);
    RUN(test_binary_download);
    RUN(test_parse_json);
    RUN(test_header_parse);
    RUN(test_response_headers);
    return 0;
}
