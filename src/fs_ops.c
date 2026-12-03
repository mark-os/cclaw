#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE
#include "fs_ops.h"
#include "sandbox.h"
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

const char *fs_strerror(int code, int write) {
    switch (code) {
    case FS_EDENIED: return write ? "outside what this sandbox lets you write"
                                  : "outside what this sandbox lets you read";
    case FS_ENOTREG: return "not a regular file (a FIFO, socket or device)";
    case FS_ETOOBIG: return "too large";
    case FS_ELINK:   return "it is a symbolic link to a file that does not exist";
    }
    return strerror(code < 0 ? -code : code);
}

/* ── Reading ──────────────────────────────────────────────────────────── */

int fs_open_read(const char *path, struct stat *st) {
    if (!path || !path[0]) return -ENOENT;
    if (sandbox_path_check(path, 0) != 0) return FS_EDENIED;
    /* stat first: opening some devices does something (a watchdog arms). */
    if (stat(path, st) != 0) return -errno;
    if (!S_ISREG(st->st_mode)) return S_ISDIR(st->st_mode) ? -EISDIR : FS_ENOTREG;
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) return errno == ENXIO ? FS_ENOTREG : -errno;
    /* again on what was opened: the name may now be something else */
    int rc = fstat(fd, st) != 0 ? -errno
           : S_ISREG(st->st_mode) ? 0 : S_ISDIR(st->st_mode) ? -EISDIR : FS_ENOTREG;
    if (rc) { close(fd); return rc; }
    return fd;
}

ssize_t fs_read_upto(int fd, char *buf, size_t n) {
    size_t got = 0;
    while (got < n) {
        ssize_t r = read(fd, buf + got, n - got);
        if (r < 0 && errno == EINTR) continue;
        if (r < 0) return -errno;
        if (r == 0) break;
        got += (size_t)r;
    }
    return (ssize_t)got;
}

int fs_read_all(int fd, size_t cap, char **out, size_t *len) {
    struct stat st;
    size_t size = 0;
    if (fstat(fd, &st) == 0 && st.st_size > 0) {
        if ((uint64_t)st.st_size > cap) return FS_ETOOBIG;
        size = (size_t)st.st_size;
    }
    /* Read up to cap+1 bytes: getting all of them proves the file is over. */
    size_t want = cap + 1, bufsz = size ? size + 1 : 16384, n = 0;
    if (bufsz > want) bufsz = want;
    char *b = malloc(bufsz + 1);
    if (!b) return -ENOMEM;
    for (;;) {
        if (n == bufsz) {
            if (bufsz == want) break;
            size_t nb = bufsz > want / 2 ? want : bufsz * 2;
            char *g = realloc(b, nb + 1);
            if (!g) { free(b); return -ENOMEM; }
            b = g;
            bufsz = nb;
        }
        ssize_t got = fs_read_upto(fd, b + n, bufsz - n);
        if (got < 0) { free(b); return (int)got; }
        size_t asked = bufsz - n;
        n += (size_t)got;
        if ((size_t)got < asked) break;   /* EOF */
    }
    if (n > cap) { free(b); return FS_ETOOBIG; }
    b[n] = '\0';
    *out = b;
    *len = n;
    return 0;
}

FsLines *fs_lines_open(int fd, size_t max) {
    FsLines *r = calloc(1, sizeof(*r));
    if (r) { r->fd = fd; r->max = max; }
    return r;
}

int fs_lines_next(FsLines *r, int keep, const char **line, size_t *len) {
    int have = 0;
    r->line.len = 0;
    *line = NULL;
    *len = 0;
    for (;;) {
        if (r->pos == r->len) {
            if (r->eof) break;
            ssize_t n = read(r->fd, r->buf, sizeof(r->buf));
            if (n < 0 && errno == EINTR) continue;
            if (n < 0) return -errno;
            r->chunks++;
            if (n == 0) { r->eof = 1; break; }
            r->pos = 0;
            r->len = (size_t)n;
        }
        const char *s = r->buf + r->pos;
        const char *nl = memchr(s, '\n', r->len - r->pos);
        size_t take = nl ? (size_t)(nl - s) + 1 : r->len - r->pos;
        r->pos += take;
        have = 1;
        if (keep) {
            /* +2: room for the "\r\n"; never hold more than that */
            if (r->line.len + take > r->max + 2) { r->lineno++; return FS_ELONG; }
            buf_append(&r->line, s, take);
            if (r->line.oom) return -ENOMEM;
        }
        if (nl) break;
    }
    if (!have) return 0;
    r->lineno++;
    if (!keep) return 1;
    size_t n = r->line.len;
    if (n && r->line.data[n - 1] == '\n') n--;
    if (n && r->line.data[n - 1] == '\r') n--;
    if (n > r->max) return FS_ELONG;
    *line = r->line.data;
    *len = r->line.len;
    return 1;
}

void fs_lines_close(FsLines *r) {
    if (!r) return;
    buf_free(&r->line);
    free(r);
}

/* ── Writing ──────────────────────────────────────────────────────────── */

int fs_write_all(int fd, const void *data, size_t n) {
    const char *p = data;
    while (n) {
        ssize_t w = write(fd, p, n);
        if (w < 0 && errno == EINTR) continue;
        if (w < 0) return -errno;
        p += w;
        n -= (size_t)w;
    }
    return 0;
}

int fs_open_write(const char *path, int flags, mode_t mode) {
    if (!path || !path[0]) return -ENOENT;
    if (sandbox_path_check(path, 1) != 0) return FS_EDENIED;
    struct stat st;
    if (lstat(path, &st) == 0 && S_ISLNK(st.st_mode) && stat(path, &st) != 0 &&
        errno == ENOENT)
        return FS_ELINK;
    int fd = open(path, O_WRONLY | O_CLOEXEC | O_NONBLOCK | flags, mode);
    if (fd < 0) return errno == ENXIO ? FS_ENOTREG : -errno;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(fd);
        return FS_ENOTREG;
    }
    return fd;
}

/* The file as the path check resolves it: an existing one by its real path
 * (through any symlink), a new one as its directory's real path plus its
 * name. A dangling link is FS_ELINK. */
static int fs_resolve(const char *path, char *real) {
    if (realpath(path, real)) return 0;
    if (errno != ENOENT) return -errno;
    char dir[PATH_MAX];
    snprintf(dir, sizeof(dir), "%s", path);
    char *sl = strrchr(dir, '/');
    const char *base = sl ? path + (sl - dir) + 1 : path;
    if (!base[0]) return -ENOENT;
    if (!sl) snprintf(dir, sizeof(dir), ".");
    else if (sl == dir) sl[1] = '\0';
    else *sl = '\0';
    if (!realpath(dir, real)) return -errno;
    size_t o = strlen(real);
    if (snprintf(real + o, PATH_MAX - o, "%s%s", o > 1 ? "/" : "", base) >= (int)(PATH_MAX - o))
        return -ENAMETOOLONG;
    struct stat st;
    if (lstat(real, &st) == 0) return FS_ELINK;
    return 0;
}

/* Give the temporary what the file has: its owner and group (when they
 * differ and the process may set them), then its permission bits. -1 when
 * the owner cannot be kept, so the caller copies in place instead. */
static int keep_identity(int fd, const struct stat *st) {
    struct stat t;
    if (fstat(fd, &t) != 0) return -1;
    if ((t.st_uid != st->st_uid || t.st_gid != st->st_gid) &&
        fchown(fd, st->st_uid, st->st_gid) != 0)
        return -1;
    (void)fchmod(fd, st->st_mode & 0777);
    return 0;
}

int fs_replace_open(FsReplace *r, const char *path) {
    r->fd = -1;
    r->tmp[0] = '\0';
    r->beside = 0;
    if (!path || !path[0]) return -ENOENT;
    /* The given path first, so a refusal says nothing of what exists. */
    if (sandbox_path_check(path, 1) != 0) return FS_EDENIED;
    int rc = fs_resolve(path, r->real);
    if (rc) return rc;
    struct stat st, ds;
    int exists = stat(r->real, &st) == 0;
    if (exists && S_ISDIR(st.st_mode)) return -EISDIR;
    if (exists && !S_ISREG(st.st_mode)) return FS_ENOTREG;
    char dir[PATH_MAX];
    snprintf(dir, sizeof(dir), "%s", r->real);   /* real is absolute */
    char *sl = strrchr(dir, '/');
    if (sl == dir) sl[1] = '\0'; else *sl = '\0';
    /* A rename would break other hard links; one onto a file on another
     * filesystem than its directory (a mount point) cannot happen. */
    r->beside = !(exists && (st.st_nlink > 1 ||
                             (stat(dir, &ds) == 0 && st.st_dev != ds.st_dev)));
    int fd = -1;
    for (int i = 0; r->beside && fd < 0 && i < 10; i++) {
        errno = ENAMETOOLONG;
        if (snprintf(r->tmp, PATH_MAX, "%s.%ld-%d.part", r->real, (long)getpid(), i) >= PATH_MAX ||
            sandbox_path_check(r->tmp, 1) != 0) break;
        /* 0666 & ~umask is what a new file gets from fopen("wb") */
        fd = open(r->tmp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
        if (fd < 0 && errno != EEXIST) break;
    }
    if (fd >= 0 && exists && keep_identity(fd, &st) != 0) {
        close(fd);
        unlink(r->tmp);
        fd = -1;
        errno = EPERM;
    }
    if (fd < 0 && (!r->beside || errno == EACCES || errno == EPERM || errno == EROFS ||
                   errno == ENAMETOOLONG)) {
        r->beside = 0;
        const char *td = getenv("TMPDIR");
        errno = ENAMETOOLONG;
        if (snprintf(r->tmp, PATH_MAX, "%s/cclaw-save-XXXXXX", td && td[0] ? td : "/tmp")
                < PATH_MAX &&
            sandbox_path_check(r->tmp, 1) == 0 && (fd = mkstemp(r->tmp)) >= 0)
            (void)fcntl(fd, F_SETFD, FD_CLOEXEC);
    }
    if (fd < 0) {
        rc = -errno;
        r->tmp[0] = '\0';
        return rc;
    }
    r->fd = fd;
    return 0;
}

/* Copy src over dst in place: dst keeps its inode, mode, owner and any bind
 * mount on it. *touched = dst was opened (and so truncated). */
static int copy_into(const char *src, const char *dst, int *touched) {
    struct stat st;
    int in = fs_open_read(src, &st);
    if (in < 0) return in;
    int out = fs_open_write(dst, O_CREAT | O_TRUNC, 0666);
    if (out < 0) { close(in); return out; }
    *touched = 1;
    char buf[16384];
    ssize_t n;
    int rc = 0;
    while (!rc && (n = fs_read_upto(in, buf, sizeof(buf))) > 0)
        rc = fs_write_all(out, buf, (size_t)n);
    if (!rc && n < 0) rc = (int)n;
    if (close(out) != 0 && !rc) rc = -errno;
    close(in);
    return rc;
}

int fs_replace_commit(FsReplace *r, int *touched) {
    *touched = 0;
    int rc = 0;
    if (r->fd >= 0 && close(r->fd) != 0) rc = -errno;
    r->fd = -1;
    if (!rc && r->beside && rename(r->tmp, r->real) == 0) {
        r->tmp[0] = '\0';
        return 0;
    }
    if (!rc) {
        /* EBUSY: a mount point; EXDEV: across mounts. Either is copied in. */
        if (!r->beside || errno == EXDEV || errno == EBUSY)
            rc = copy_into(r->tmp, r->real, touched);
        else
            rc = -errno;
    }
    unlink(r->tmp);
    r->tmp[0] = '\0';
    if (!rc) *touched = 0;   /* opened and fully copied: nothing to warn of */
    return rc;
}

void fs_replace_abort(FsReplace *r) {
    if (r->fd >= 0) close(r->fd);
    r->fd = -1;
    if (r->tmp[0]) unlink(r->tmp);
    r->tmp[0] = '\0';
}

int fs_write_file(const char *path, const void *data, size_t len, int *touched) {
    FsReplace r;
    *touched = 0;
    int rc = fs_replace_open(&r, path);
    if (rc) return rc;
    if ((rc = fs_write_all(r.fd, data, len)) != 0) {
        fs_replace_abort(&r);
        return rc;
    }
    return fs_replace_commit(&r, touched);
}
