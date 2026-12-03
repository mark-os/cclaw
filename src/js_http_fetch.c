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
#include <strings.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

int js_http_body_is_binary(const char *body, size_t len) {
    return body && len && memchr(body, 0, len) != NULL;
}

/* save_to as fopen("wb") would reach it, and as the path check resolves it:
 * an existing file by its real path (through any symlink), a new one as its
 * directory's real path plus its name. NULL, or why not. A dangling link is
 * refused: fopen would create its target, a path nothing has checked. */
static const char *save_resolve(const char *save_to, char *real) {
    if (realpath(save_to, real)) return NULL;
    if (errno != ENOENT) return strerror(errno);
    char dir[PATH_MAX];
    snprintf(dir, sizeof(dir), "%s", save_to);
    char *sl = strrchr(dir, '/');
    const char *base = sl ? save_to + (sl - dir) + 1 : save_to;
    if (!sl) snprintf(dir, sizeof(dir), ".");
    else if (sl == dir) sl[1] = '\0';
    else *sl = '\0';
    if (!realpath(dir, real)) return strerror(errno);
    size_t o = strlen(real);
    if (snprintf(real + o, PATH_MAX - o, "%s%s", o > 1 ? "/" : "", base) >= (int)(PATH_MAX - o))
        return strerror(ENAMETOOLONG);
    struct stat st;
    if (lstat(real, &st) == 0) return "it is a symbolic link to a file that does not exist";
    return NULL;
}

/* The temporary the body streams into. Beside the real file, so a rename
 * replaces it whole; or, when nothing can be created there (a grant naming
 * that one file: the path check, Landlock or a read-only directory refuse a
 * sibling), in the agent's scratch directory (TMPDIR), to be copied in. A
 * target on another filesystem than its directory is a mount point — that
 * grant in the mount namespace, where the directory is the sandbox's small
 * root tmpfs — and no rename can replace it: scratch too. *beside says
 * which. O_EXCL / mkstemp: never a planted link or someone else's file. */
static FILE *save_tmp_open(const char *real, char *tmp, int *beside) {
    char dir[PATH_MAX];
    snprintf(dir, sizeof(dir), "%s", real);   /* real is absolute */
    char *sl = strrchr(dir, '/');
    if (sl == dir) sl[1] = '\0'; else *sl = '\0';
    struct stat st, ds;
    int exists = stat(real, &st) == 0, fd = -1;
    *beside = !(exists && stat(dir, &ds) == 0 && st.st_dev != ds.st_dev);
    for (int i = 0; *beside && fd < 0 && i < 10; i++) {
        errno = ENAMETOOLONG;
        if (snprintf(tmp, PATH_MAX, "%s.%ld-%d.part", real, (long)getpid(), i) >= PATH_MAX ||
            sandbox_path_check(tmp, 1) != 0) break;
        /* 0666 & ~umask is what fopen("wb") gives a new file */
        fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
        if (fd < 0 && errno != EEXIST) break;
    }
    if (fd >= 0) {
        if (exists) (void)fchmod(fd, st.st_mode & 0777);  /* fopen kept the mode */
    } else if (!*beside || errno == EACCES || errno == EPERM || errno == EROFS ||
               errno == ENAMETOOLONG) {
        *beside = 0;
        const char *td = getenv("TMPDIR");
        errno = ENAMETOOLONG;
        if (snprintf(tmp, PATH_MAX, "%s/cclaw-save-XXXXXX", td && td[0] ? td : "/tmp")
                < PATH_MAX &&
            sandbox_path_check(tmp, 1) == 0 && (fd = mkstemp(tmp)) >= 0)
            (void)fcntl(fd, F_SETFD, FD_CLOEXEC);
    }
    FILE *f = fd >= 0 ? fdopen(fd, "wb") : NULL;
    if (fd >= 0 && !f) { int e = errno; close(fd); unlink(tmp); errno = e; }
    return f;
}

/* Copy src over dst in place: dst keeps its inode, mode and any bind mount on
 * it. *touched = dst was opened (and so truncated). 0, or -1 with errno. */
static int copy_into(const char *src, const char *dst, int *touched) {
    FILE *in = fopen(src, "rb"), *out = in ? fopen(dst, "wb") : NULL;
    *touched = out != NULL;
    char buf[16384];
    size_t n;
    int err = out ? 0 : errno;
    while (!err && (n = fread(buf, 1, sizeof(buf), in)) > 0)
        if (fwrite(buf, 1, n, out) != n) err = errno ? errno : EIO;
    if (!err && ferror(in)) err = errno ? errno : EIO;
    if (out && fclose(out) != 0 && !err) err = errno;
    if (in) fclose(in);
    errno = err;
    return err ? -1 : 0;
}

/* Put the finished temporary in place and remove it: renamed when it is
 * beside the file, copied in when it is in scratch or the rename cannot
 * replace the file (EBUSY: a mount point; EXDEV: across mounts). Only a copy
 * that fails partway (*touched) can have damaged the file. 0, or -1 with
 * errno. */
static int save_commit(const char *tmp, const char *real, int beside, int *touched) {
    *touched = 0;
    if (beside && rename(tmp, real) == 0) return 0;
    int rc = -1;
    if (!beside || errno == EXDEV || errno == EBUSY) rc = copy_into(tmp, real, touched);
    int e = errno;
    unlink(tmp);
    errno = e;
    return rc;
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
    /* curl would turn a GET with a body into a POST; a HEAD waits for a
     * response body that never comes. Say so rather than drop the body. */
    int no_body = strcasecmp(method, "GET") == 0 || strcasecmp(method, "HEAD") == 0;
    if (no_body && req_body && req_body[0]) {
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
    char real[PATH_MAX], tmp[PATH_MAX] = "";
    int beside = 0;
    if (save_to) {
        if (max_bytes == 0) max_bytes = JS_HTTP_SAVE_MAX_DEFAULT;
        if (max_bytes > JS_HTTP_SAVE_MAX_CEILING) max_bytes = JS_HTTP_SAVE_MAX_CEILING;
        const char *why = save_resolve(save_to, real);
        if (!why && sandbox_path_check(real, 1) != 0) why = strerror(errno);
        if (!why && !(sink = save_tmp_open(real, tmp, &beside))) why = strerror(errno);
        if (why) {
            char msg[384];
            snprintf(msg, sizeof(msg), "save_to: cannot create %.200s: %s", save_to, why);
            r.error = strdup(msg);
            return r;
        }
    }

    HttpRequestOpts opts = {
        .url = url,
        .method = method,
        /* POST and PUT always send one (Content-Length: 0 when empty) */
        .body = no_body ? NULL
              : (strcmp(method, "POST") == 0 || strcmp(method, "PUT") == 0)
              ? (req_body ? req_body : "") : req_body,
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
        int ok = status >= 200 && status < 300 && !resp.truncated && !werr;
        int touched = 0, cerr = 0;
        if (!ok) unlink(tmp);
        else if (save_commit(tmp, real, beside, &touched) != 0) cerr = errno;
        kept = ok && !cerr;
        if (status >= 200 && status < 300 && !kept) {
            char msg[384];
            if (resp.truncated)
                snprintf(msg, sizeof(msg), "response is larger than max_bytes "
                         "(%zu) — pass a larger max_bytes", max_bytes);
            else if (touched)
                snprintf(msg, sizeof(msg), "save_to: writing %.200s failed (%s);"
                         " it may be incomplete", save_to, strerror(cerr));
            else if (cerr)
                snprintf(msg, sizeof(msg), "save_to: cannot replace %.200s: %s",
                         save_to, strerror(cerr));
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
