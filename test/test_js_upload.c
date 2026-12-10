/* http_request's request bodies on the wire (src/qjs_http.c, http.c): a
 * loopback server answers each request with what it received, and the
 * script compares. Bytes go out with their NULs, a body_file with its exact
 * Content-Length and no chunking or Expect stall, form and file as
 * multipart; {{SECRET:...}} resolves in form strings, under the host
 * binding, and never inside bytes or a file; a request that cannot be sent
 * as asked is refused before it connects. In-process (qjs_eval_run); the
 * sandbox's refusal of a file to send is in test_fs_code. None of body as
 * bytes, body_file, form or file existed on 6322a6f. */
#define _GNU_SOURCE
#include "test_util.h"
#include "qjs_helpers.h"
#include <arpa/inet.h>
#include <assert.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/time.h>

#define DIR "/tmp/test_js_upload_work"

static int lfd = -1, conns;

/* A header's value in the request head, or "-". */
static void header(const char *head, const char *name, char *out, size_t cap) {
    char pat[64];
    snprintf(pat, sizeof(pat), "\r\n%s:", name);
    const char *h = strcasestr(head, pat);
    if (!h) { snprintf(out, cap, "-"); return; }
    h += strlen(pat);
    while (*h == ' ') h++;
    snprintf(out, cap, "%.*s", (int)strcspn(h, "\r\n"), h);
}

/* Answers "METHOD|Content-Length|Content-Type|Transfer-Encoding|Expect|hex
 * of the body". */
static void *echo(void *arg) {
    (void)arg;
    for (;;) {
        int c = accept(lfd, NULL, NULL);
        if (c < 0) break;                 /* shut down, or SO_RCVTIMEO */
        conns++;
        struct timeval tv = { .tv_sec = 5 };
        setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        size_t cap = 1 << 16, len = 0;
        char *req = malloc(cap + 1), *end = NULL;
        long cl = 0;
        for (;;) {
            if (len == cap) {
                size_t at = end ? (size_t)(end - req) : 0;
                cap *= 2;
                req = realloc(req, cap + 1);
                if (end) end = req + at;
            }
            ssize_t n = read(c, req + len, cap - len);
            if (n <= 0) break;
            len += (size_t)n;
            req[len] = '\0';
            if (!end && (end = strstr(req, "\r\n\r\n"))) {
                *end = '\0';
                char v[32];
                header(req, "Content-Length", v, sizeof(v));
                cl = atol(v);
            }
            if (end && (size_t)(end + 4 - req) + (size_t)cl <= len) break;
        }
        char cls[32] = "-", ct[160], te[32], ex[32];
        if (end) {
            header(req, "Content-Length", cls, sizeof(cls));
            header(req, "Content-Type", ct, sizeof(ct));
            header(req, "Transfer-Encoding", te, sizeof(te));
            header(req, "Expect", ex, sizeof(ex));
        }
        size_t blen = end ? len - (size_t)(end + 4 - req) : 0;
        size_t olen = 512 + blen * 2;
        char *out = malloc(olen);
        int k = snprintf(out, olen, "%.*s|%s|%s|%s|%s|", (int)strcspn(req, " "), req, cls,
                         end ? ct : "-", end ? te : "-", end ? ex : "-");
        for (size_t i = 0; i < blen; i++) k += sprintf(out + k, "%02x", (unsigned char)end[4 + i]);
        char hdr[128];
        int hn = snprintf(hdr, sizeof(hdr), "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\n"
                          "Content-Length: %d\r\nConnection: close\r\n\r\n", k);
        if (write(c, hdr, (size_t)hn) < 0 || write(c, out, (size_t)k) < 0) { /* gone */ }
        free(out);
        free(req);
        close(c);
    }
    return NULL;
}

static char url[64];

static char *run(const char *code, int *is_error) {
    /* U is the server's url */
    char *full = NULL;
    assert(asprintf(&full, "var U = '%s'; var D = '" DIR "';\n%s", url, code) > 0);
    char *r = qjs_eval_run(full, NULL, NULL, NULL, 10, is_error);
    free(full);
    return r;
}

typedef struct { const char *code, *want; int err; } Row;

static void table(const char *what, const Row *t, size_t n) {
    for (size_t i = 0; i < n; i++) {
        int is_error = 0;
        char *r = run(t[i].code, &is_error);
        int ok = r && (t[i].err ? is_error && strstr(r, t[i].want) : !is_error && !strcmp(r, t[i].want));
        if (!ok) fprintf(stderr, "%s row %zu: %s\n  got  %s\n  want %s\n", what, i, t[i].code,
                         r ? r : "(null)", t[i].want);
        assert(ok);
        free(r);
    }
}

static void put(const char *name, const void *data, size_t n) {
    char p[256];
    snprintf(p, sizeof(p), "%s/%s", DIR, name);
    FILE *f = fopen(p, "wb");
    assert(f);
    assert(fwrite(data, 1, n, f) == n);
    fclose(f);
}

static void sparse(const char *name, off_t size) {
    char p[256];
    snprintf(p, sizeof(p), "%s/%s", DIR, name);
    int fd = open(p, O_CREAT | O_TRUNC | O_WRONLY, 0644);
    assert(fd >= 0 && ftruncate(fd, size) == 0);
    close(fd);
}

/* A body as bytes keeps its NULs and is application/octet-stream unless the
 * script names a type; a body_file is sent whole with its Content-Length
 * (over curl's 64 KiB read size here), never chunked, with no "Expect:
 * 100-continue" to wait a second on, under PUT and PATCH alike. */
static void test_bodies(void) {
    static unsigned char big[70000], png[40] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n' };
    for (size_t i = 0; i < sizeof(big); i++) big[i] = (unsigned char)(i * 7);
    put("big.bin", big, sizeof(big));
    put("x.png", png, sizeof(png));
    static const Row t[] = {
        { "http_request(U, {method: 'PUT', body: new Uint8Array([0x41, 0, 0xff, 0x42])}).body",
          "PUT|4|application/octet-stream|-|-|4100ff42", 0 },
        { "http_request(U, {body: new Uint8Array([1]).buffer, headers: {'content-type': 'image/png'}}).body",
          "POST|1|image/png|-|-|01", 0 },
        { "http_request(U, {body: new Uint8Array(0)}).body", "POST|0|application/octet-stream|-|-|", 0 },
        { "http_request(U, {body: 'a=1'}).body", "POST|3|application/x-www-form-urlencoded|-|-|613d31", 0 },
        { "http_request(U, {method: 'PUT', body_file: D + '/big.bin'}).body === "
          "'PUT|70000|application/octet-stream|-|-|' + fs.readFile(D + '/big.bin', {bytes: true}).toHex()",
          "true", 0 },
        { "http_request(U, {method: 'PATCH', body_file: D + '/x.png'}).body.split('|').slice(0, 5).join('|')",
          "PATCH|40|image/png|-|-", 0 },
        { "http_request(U, {method: 'GET', body_file: D + '/x.png'}).error", "a GET or HEAD request"
          " carries no body: use POST, PUT, PATCH or DELETE to send one", 0 },
    };
    table("bodies", t, sizeof(t) / sizeof(t[0]));
}

/* Multipart: form strings and bytes, one file or several, the field, name
 * and type defaults, and curl's own boundary in the Content-Type. */
static void test_multipart(void) {
    static const Row t[] = {
        { "var r = http_request(U, {form: {a: 'x', b: {bytes: new TextEncoder().encode('hi'), name: 'b.txt', mime: 'text/plain'}},"
          " file: {path: D + '/x.png'}}).body.split('|');"
          "var s = new TextDecoder().decode(Uint8Array.fromHex(r[5]));"
          "[r[0], /^multipart\\/form-data; boundary=/.test(r[2]), r[1] == Uint8Array.fromHex(r[5]).length,"
          " s.includes('name=\"a\"\\r\\n\\r\\nx\\r\\n'), s.includes('name=\"b\"; filename=\"b.txt\"\\r\\nContent-Type: text/plain\\r\\n\\r\\nhi'),"
          " s.includes('name=\"file\"; filename=\"x.png\"\\r\\nContent-Type: image/png\\r\\n\\r\\n\\uFFFDPNG')].join()",
          "POST,true,true,true,true,true", 0 },
        { "var r = http_request(U, {method: 'PUT', file: [{path: D + '/x.png', field: 'one', name: 'n.png', mime: 'x/y'},"
          " {path: D + '/big.bin', field: 'two'}]}).body.split('|');"
          "var s = new TextDecoder().decode(Uint8Array.fromHex(r[5]));"
          "[r[0], s.includes('name=\"one\"; filename=\"n.png\"\\r\\nContent-Type: x/y'),"
          " s.includes('name=\"two\"; filename=\"big.bin\"'), Uint8Array.fromHex(r[5]).length > 70000].join()",
          "PUT,true,true,true", 0 },
    };
    table("multipart", t, sizeof(t) / sizeof(t[0]));
}

/* {{SECRET:...}} resolves in a form string, under the secret's host
 * binding; inside bytes or a file it is sent as it is. */
static void test_secrets(void) {
    put("tok.txt", "{{SECRET:TOK}}", 14);
    static const JsHostSecret secrets[] = {
        { "TOK", "s3cr3t", "127.0.0.1" },
        { "FAR", "elsewhere", "api.example.com" },
    };
    qjs_host_set_secrets(secrets, 2);
    static const Row t[] = {
        { "var r = http_request(U, {form: {t: '{{SECRET:TOK}}'}}).body.split('|');"
          "new TextDecoder().decode(Uint8Array.fromHex(r[5])).includes('\\r\\n\\r\\ns3cr3t\\r\\n')", "true", 0 },
        { "var r = http_request(U, {body: new TextEncoder().encode('{{SECRET:TOK}}')}).body.split('|');"
          "new TextDecoder().decode(Uint8Array.fromHex(r[5]))", "{{SECRET:TOK}}", 0 },
        { "var r = http_request(U, {body_file: D + '/tok.txt'}).body.split('|');"
          "new TextDecoder().decode(Uint8Array.fromHex(r[5]))", "{{SECRET:TOK}}", 0 },
        { "http_request(U, {form: {t: '{{SECRET:FAR}}'}})", "secret FAR is not bound to host 127.0.0.1", 1 },
        { "http_request(U, {form: {t: '{{SECRET:NOPE}}'}})", "names no secret granted", 1 },
    };
    table("secrets", t, sizeof(t) / sizeof(t[0]));
    qjs_host_set_secrets(NULL, 0);
}

/* What cannot be sent as asked is refused before a connection is made. */
static void test_refusals(void) {
    sparse("huge.bin", (off_t)65 << 20);
    sparse("half.bin", (off_t)33 << 20);
    static const Row t[] = {
        /* A form field's bytes freed by a later field's getter: refused
         * before anything is sent. It used to go out as freed heap. */
        { "var ab = new ArrayBuffer(4096);"
          "http_request(U, {form: {a: new Uint8Array(ab),"
          " b: {bytes: new Uint8Array(1), get name() { ab.transfer(0); return 'x' }}}})",
          "detached", 1 },
        { "http_request(U, {body: 'a', body_file: D + '/x.png'})", "pass one", 1 },
        { "http_request(U, {body: 'a', form: {a: 'b'}})", "pass one", 1 },
        { "http_request(U, {form: {a: 'b'}, headers: {'Content-Type': 'multipart/form-data'}})",
          "leave the Content-Type header out", 1 },
        { "http_request(U, {body_file: D + '/missing'})", "body_file('" DIR "/missing'): No such file", 1 },
        { "http_request(U, {body_file: D})", "Is a directory", 1 },
        { "http_request(U, {body_file: D + '/huge.bin'})", "over the 64 MiB an upload may send", 1 },
        { "http_request(U, {file: [{path: D + '/half.bin'}, {path: D + '/half.bin', field: 'b'}]})",
          "the files come to", 1 },
        { "http_request(U, {body: {a: 1}})", "JSON.stringify(obj)", 1 },
        { "http_request(U, {form: {a: null}})", "form.a is a string, a Uint8Array", 1 },
        { "http_request(U, {file: {name: 'x'}})", "file needs a path", 1 },
        { "http_request(U, {form: {}})", "both empty", 1 },
        { "new FormData()", "http_request(url, opts)", 1 },
    };
    int before = conns;
    table("refusals", t, sizeof(t) / sizeof(t[0]));
    assert(conns == before);
}

int main(void) {
    TEST_INIT();
    assert(system("rm -rf " DIR " && mkdir -p " DIR) == 0);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    socklen_t al = sizeof(a);
    lfd = socket(AF_INET, SOCK_STREAM, 0);
    assert(lfd >= 0 && bind(lfd, (struct sockaddr *)&a, sizeof(a)) == 0 && listen(lfd, 8) == 0 &&
           getsockname(lfd, (struct sockaddr *)&a, &al) == 0);
    struct timeval tv = { .tv_sec = 15 };
    setsockopt(lfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    snprintf(url, sizeof(url), "http://127.0.0.1:%d/up", ntohs(a.sin_port));
    pthread_t th;
    pthread_create(&th, NULL, echo, NULL);
    RUN(test_bodies);
    RUN(test_multipart);
    RUN(test_secrets);
    RUN(test_refusals);
    shutdown(lfd, SHUT_RDWR);   /* ends the accept */
    pthread_join(th, NULL);
    close(lfd);
    assert(system("rm -rf " DIR) == 0);
    return 0;
}
