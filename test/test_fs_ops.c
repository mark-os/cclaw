/* src/fs_ops.c: the open every reader shares and the replace every
 * whole-file writer shares (the file tools, the js fs globals, save_to).
 * No path check is armed here (FE_NONE); the path check's own rows run
 * through the real binary in test_fs_code.c. */
#define _GNU_SOURCE
#include "test_util.h"
#include "fs_ops.h"
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define DIR_ "/tmp/cclaw_test_fs_ops"

static void put(const char *path, const char *s) {
    FILE *f = fopen(path, "w");
    assert(f);
    fputs(s, f);
    fclose(f);
}

static char *slurp(const char *path) {
    static char buf[256];
    FILE *f = fopen(path, "r");
    if (!f) return NULL;
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';
    return buf;
}

/* Temporaries left in DIR_ (a killed writer leaves one; nothing else may). */
static int leftovers(void) {
    return system("ls -A " DIR_ " | grep -q 'part$'") == 0;
}

/* What fs_open_read refuses, and that it refuses without blocking: a FIFO
 * nobody writes blocked open() forever on the old fopen path (fs.readFile,
 * file_read and js_eval's filename all hung there). */
static void test_open_read(void) {
    struct { const char *path; int want; } t[] = {
        { DIR_ "/f.txt",     0 },
        { DIR_ "/fifo",      FS_ENOTREG },
        { DIR_,              -EISDIR },
        { "/dev/null",       FS_ENOTREG },
        { DIR_ "/missing",   -ENOENT },
        { "",                -ENOENT },
    };
    alarm(5);   /* a blocking open fails here, not at make's wrapper */
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        struct stat st;
        int fd = fs_open_read(t[i].path, &st);
        int ok = t[i].want == 0 ? fd >= 0 && S_ISREG(st.st_mode) : fd == t[i].want;
        if (!ok) printf("    row %zu (%s): %d\n", i, t[i].path, fd);
        assert(ok);
        if (fd >= 0) close(fd);
    }
    alarm(0);
}

/* Read to EOF, never trusting st_size: /proc files report 0 and have
 * content (fs.readFile returned "" for /proc/self/status on 0982390). The
 * cap is exact: cap bytes fit, cap-1 do not, whatever st_size says. */
static void test_read_all(void) {
    struct { const char *path; size_t cap; int want; } t[] = {
        { "/proc/self/status", 1 << 20, 0 },
        { "/proc/self/status", 16,      FS_ETOOBIG },
        { DIR_ "/f.txt",       5,       0 },
        { DIR_ "/f.txt",       4,       FS_ETOOBIG },
        { DIR_ "/empty",       0,       0 },
    };
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        struct stat st;
        int fd = fs_open_read(t[i].path, &st);
        assert(fd >= 0);
        char *b = NULL;
        size_t n = 0;
        int rc = fs_read_all(fd, t[i].cap, &b, &n);
        close(fd);
        int ok = rc == t[i].want &&
                 (rc || (strlen(b) == n && (t[i].cap < 1000 ? n == t[i].cap
                                                             : strstr(b, "Name:") != NULL)));
        if (!ok) printf("    row %zu (%s cap %zu): rc=%d n=%zu\n", i, t[i].path, t[i].cap, rc, n);
        assert(ok);
        free(b);
    }
}

/* fs_replace: the new content is never visible under the file's name before
 * commit, abort leaves the file as it was, and commit replaces it keeping
 * what a rename would otherwise lose: the link (written through), the mode,
 * and the inode when another hard link shares it. What cannot be replaced
 * whole is refused with nothing created. */
static void test_replace(void) {
    struct { const char *path, *real; int want, beside; } t[] = {
        { DIR_ "/f.txt",     DIR_ "/f.txt", 0, 1 },
        { DIR_ "/link",      DIR_ "/f.txt", 0, 1 },   /* through the link */
        { DIR_ "/hard_a",    DIR_ "/hard_a", 0, 0 },  /* nlink 2: copied in place */
        { DIR_ "/new.txt",   DIR_ "/new.txt", 0, 1 },
        { DIR_ "/dangle",    NULL, FS_ELINK, 0 },
        { DIR_ "/fifo",      NULL, FS_ENOTREG, 0 },
        { DIR_,              NULL, -EISDIR, 0 },
        { DIR_ "/no/x.txt",  NULL, -ENOENT, 0 },
    };
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        put(DIR_ "/f.txt", "OLD");
        put(DIR_ "/hard_a", "OLD");
        unlink(DIR_ "/new.txt");
        assert(chmod(DIR_ "/f.txt", 0640) == 0);
        FsReplace r;
        int rc = fs_replace_open(&r, t[i].path);
        if (rc != t[i].want) printf("    row %zu (%s): rc=%d\n", i, t[i].path, rc);
        assert(rc == t[i].want);
        if (rc) { assert(r.fd < 0 && !leftovers()); continue; }
        assert(strcmp(r.real, t[i].real) == 0 && r.beside == t[i].beside);
        assert(strcmp(r.tmp, r.real) != 0);
        assert(fs_write_all(r.fd, "NEW", 3) == 0);
        /* written, not committed: the name still shows the old file */
        const char *before = slurp(t[i].real);
        assert(before ? strcmp(before, "OLD") == 0 : i == 3);
        if (i == 0) {   /* abort keeps it */
            fs_replace_abort(&r);
            assert(strcmp(slurp(DIR_ "/f.txt"), "OLD") == 0 && !leftovers());
            assert(fs_replace_open(&r, t[i].path) == 0 && fs_write_all(r.fd, "NEW", 3) == 0);
        }
        int touched = -1;
        assert(fs_replace_commit(&r, &touched) == 0 && touched == 0);
        assert(strcmp(slurp(t[i].real), "NEW") == 0 && !leftovers());
        struct stat st;
        assert(lstat(t[i].path, &st) == 0);
        if (i == 1) assert(S_ISLNK(st.st_mode));
        if (i <= 1) assert(stat(DIR_ "/f.txt", &st) == 0 && (st.st_mode & 0777) == 0640);
        if (i == 2) assert(strcmp(slurp(DIR_ "/hard_b"), "NEW") == 0);
    }
}

/* A writer killed before commit (a js_eval child at the broker's deadline)
 * leaves the old file whole, and its temporary beside it. fopen("wb") had
 * already truncated it to whatever had been written. */
static void test_killed_writer(void) {
    put(DIR_ "/f.txt", "OLD CONTENT");
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        FsReplace r;
        if (fs_replace_open(&r, DIR_ "/f.txt") == 0) (void)!write(r.fd, "HALF", 4);
        raise(SIGKILL);
        _exit(1);
    }
    int status = 0;
    assert(waitpid(pid, &status, 0) == pid && WIFSIGNALED(status));
    assert(strcmp(slurp(DIR_ "/f.txt"), "OLD CONTENT") == 0 && leftovers());
    assert(system("rm -f " DIR_ "/*.part") == 0);
}

int main(void) {
    TEST_INIT();
    assert(system("rm -rf " DIR_ " && mkdir -p " DIR_) == 0);
    put(DIR_ "/f.txt", "hello");
    put(DIR_ "/empty", "");
    assert(mkfifo(DIR_ "/fifo", 0600) == 0);
    assert(symlink("f.txt", DIR_ "/link") == 0);
    assert(symlink(DIR_ "/nowhere/x", DIR_ "/dangle") == 0);
    put(DIR_ "/hard_a", "OLD");
    assert(link(DIR_ "/hard_a", DIR_ "/hard_b") == 0);
    RUN(test_open_read);
    RUN(test_read_all);
    RUN(test_replace);
    RUN(test_killed_writer);
    assert(system("rm -rf " DIR_) == 0);
    return 0;
}
