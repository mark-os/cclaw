#ifndef CCLAW_FS_OPS_H
#define CCLAW_FS_OPS_H

/* The file operations the file tools (tool_file.c), the js fs globals
 * (qjs_host_eval.c) and http_request's save_to (js_http_fetch.c) share: one
 * way to open a file to read, and one way to replace a file whole. Every
 * call passes the sandbox's path check (sandbox_path_check) before it opens
 * anything. No QuickJS here: callers format the result.
 *
 * Failures are negative codes: -errno, or one of the FS_E* below.
 * fs_strerror says what one means. */

#include "buf.h"
#include <limits.h>
#include <stddef.h>
#include <sys/stat.h>
#include <sys/types.h>

/* limits.h defines PATH_MAX only under a POSIX feature macro, which an
 * includer built as plain C11 has not set; Linux's value, so a later
 * definition from limits.h is the same token and not a redefinition. */
#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

#define FS_EDENIED (-0x10000)  /* the path check refused it (decided on the path
                                  alone: says nothing of whether it exists) */
#define FS_ENOTREG (-0x10001)  /* a FIFO, socket or device */
#define FS_ETOOBIG (-0x10002)  /* more bytes than the caller's cap */
#define FS_ELINK   (-0x10003)  /* a symlink to a file that does not exist */
#define FS_ELONG   (-0x10004)  /* a line longer than the reader's max */
#define FS_EBINARY (-0x10005)  /* a NUL in the first 512 bytes: not text */
#define FS_EEMPTY  (-0x10006)  /* an edit's oldText is empty */
#define FS_ENOMATCH (-0x10007) /* an edit's oldText is not in the file */
#define FS_EAMBIG  (-0x10008)  /* an edit's oldText occurs more than once */
#define FS_EOVERLAP (-0x10009) /* two edits change the same bytes */

/* What a code means, for a message; `write` picks the refusal's wording. */
const char *fs_strerror(int code, int write);

/* Open a regular file to read: the path check, then
 * O_RDONLY|O_CLOEXEC|O_NONBLOCK (a FIFO with no writer would block the
 * open), then fstat into *st. A directory is -EISDIR; any other non-regular
 * file is FS_ENOTREG. Returns the fd, or a negative code. Read to EOF:
 * st_size is 0 for /proc-style files that do have content. */
int fs_open_read(const char *path, struct stat *st);

/* read() until n bytes or EOF, through short reads and EINTR. Returns the
 * count, or -errno. */
ssize_t fs_read_upto(int fd, char *buf, size_t n);

/* write() all n bytes, through short writes and EINTR. 0, or -errno. */
int fs_write_all(int fd, const void *data, size_t n);

/* The rest of fd, to EOF, as a malloc'd NUL-terminated buffer; FS_ETOOBIG
 * when it holds more than cap bytes (decided from st_size first, when that
 * already says so). 0 with *out, *len set, or a negative code. */
int fs_read_all(int fd, size_t cap, char **out, size_t *len);

/* Lines of an open file in fixed memory, whatever its size: read in
 * FS_LINE_CHUNK pieces, a line kept only when asked for, and only up to
 * `max` bytes. A line ends at '\n'; a last line without one counts. '\n'
 * never occurs inside a UTF-8 sequence, so a character split across two
 * chunks comes out whole. */
#define FS_LINE_CHUNK (64 * 1024)
typedef struct {
    int fd;               /* borrowed */
    size_t max;           /* longest line kept, not counting "\n" or "\r\n" */
    int clip;             /* set by the caller: a longer line is cut, not refused */
    int clipped;          /* the line just returned was cut to its first max bytes */
    size_t lineno;        /* lines read so far: the last one returned */
    unsigned chunks;      /* reads done; a caller checks its deadline when this moves */
    size_t pos, len;
    int eof;
    Buf line;
    char buf[FS_LINE_CHUNK];
} FsLines;

FsLines *fs_lines_open(int fd, size_t max);   /* NULL when out of memory */

/* The next line. keep: *line and *len are the line as it is in the file, its
 * "\n" (or "\r\n") included, valid until the next call; otherwise it is
 * only counted (NULL, 0) and never held. 1, 0 at EOF, or a negative code:
 * FS_ELONG for a kept line over max (lineno is that line), or -errno. With
 * clip set, a line over max is not an error: it comes back as its first max
 * bytes, without its newline, clipped set, and the rest of it is read past
 * without being held. */
int fs_lines_next(FsLines *r, int keep, const char **line, size_t *len);

void fs_lines_close(FsLines *r);

/* Open a file to write in place (O_WRONLY|O_CLOEXEC plus `flags`, e.g.
 * O_CREAT|O_TRUNC or O_APPEND): the path check, a dangling symlink refused
 * (FS_ELINK: the open would create its target, which nothing has checked),
 * and anything but a regular file refused once open (O_NONBLOCK, so a FIFO
 * with no reader fails rather than blocks). Returns the fd, or a negative
 * code. Whole-file writes use FsReplace instead. */
int fs_open_write(const char *path, int flags, mode_t mode);

/* Replacing a file whole, so a write that stops partway (an error, the disk
 * filling, the call's deadline killing the process) leaves the old file, not
 * a truncated one. The new content goes to a temporary that replaces the
 * file only at commit:
 *  - beside it, then renamed over it. A symlink is written through: `real`
 *    is the file it points at, and the link stays a link. The file's mode is
 *    kept, and its owner and group when the process can set them.
 *  - or in the agent's scratch directory (TMPDIR), then copied into the file
 *    in place, keeping its inode, when a rename would lose something or
 *    cannot be done: a file with other hard links, an owner the process
 *    cannot give the temporary, a mount point (a file granted alone in the
 *    mount namespace), or a directory nothing can be created in (a grant
 *    naming that one file under the path check or Landlock). Only a copy
 *    that fails partway can damage the file, and commit says so.
 * A process killed before commit leaves the old file and the temporary
 * ("<file>.<pid>-<n>.part" beside it, or "cclaw-save-*" in scratch). */
typedef struct {
    char real[PATH_MAX];   /* the file, through its symlinks */
    char tmp[PATH_MAX];    /* the temporary */
    int beside;            /* tmp is beside real (rename) or in scratch (copy) */
    int fd;                /* tmp, open to write; -1 once the caller owns or closed it */
} FsReplace;

/* Start replacing `path`: the path check, the target resolved (a dangling
 * link is FS_ELINK; an existing directory -EISDIR, anything else that is not
 * a regular file FS_ENOTREG), the temporary created. 0, or a negative code
 * with nothing left behind. */
int fs_replace_open(FsReplace *r, const char *path);

/* Put the finished temporary in place and remove it. *touched is set when a
 * copy failed after opening the file, which may now be incomplete. 0, or a
 * negative code; the temporary is gone either way. */
int fs_replace_commit(FsReplace *r, int *touched);

/* Drop the temporary: the file stays as it was. */
void fs_replace_abort(FsReplace *r);

/* fs_replace_open + write all of data + fs_replace_commit. */
int fs_write_file(const char *path, const void *data, size_t len, int *touched);

/* Copy the rest of an open file into `dst`, replacing it whole (FsReplace):
 * a copy that fails or is stopped leaves dst as it was. More than cap bytes
 * is FS_ETOOBIG. stop(u) is polled per FS_LINE_CHUNK copied (a deadline);
 * nonzero ends the copy and is returned. *bytes is the size copied;
 * *touched as for fs_replace_commit. 0, or a negative code. */
int fs_copy_fd(int in, const char *dst, size_t cap, int (*stop)(void *u), void *u,
               size_t *bytes, int *touched);

/* ── Walking a tree: file_find, file_grep, fs.find, fs.grep ──────────── */

#define FS_WALK_MAX_DEPTH 32   /* the deepest any walk goes below its root */

/* A glob as file_find reads it. Without a slash it matches an entry's name
 * at any depth (fnmatch); with one it matches the path relative to the
 * root: a star or '?' within one component, a double star across any, and
 * a double star and slash implied in front, so "src/x.c" is found under
 * a/src too. */
typedef struct {
    char pat[512];
    int path_mode;
} FsGlob;

int fs_glob_init(FsGlob *g, const char *pattern);   /* 0, or -ENAMETOOLONG */
int fs_glob_match(const FsGlob *g, const char *name, const char *rel);

/* Depth first, in the order the directory lists its entries. Every
 * directory passes the path check before it is opened, and every symlink
 * before it is followed, so under the code-only enforcer a link out of the
 * roots is skipped like a missing file. A symlink to a directory is entered
 * unless that directory is one the walk is already inside, so a loop ends.
 * .git and node_modules are neither emitted nor entered. */
typedef struct FsWalk FsWalk;
struct FsWalk {
    const FsGlob *glob;  /* which entries to emit; NULL: all */
    int max_depth;       /* directories below the root to enter (0: the root's own entries) */
    int dirs;            /* emit directories too (each is entered either way) */
    /* rel is the path below the root; st is what the entry is (through a
     * link). Nonzero ends the walk, and fs_walk returns it. */
    int (*emit)(FsWalk *w, const char *abs, const char *rel, const struct stat *st);
    /* Polled every few dozen entries (a deadline); nonzero ends the walk
     * and is returned. May be NULL. */
    int (*stop)(FsWalk *w);
    void *u;             /* the caller's */
    unsigned polled;     /* entries seen since the last poll */
};

/* 0 when the walk is done, what emit or stop returned to end it early, or a
 * negative code when root itself cannot be opened. */
int fs_walk(FsWalk *w, const char *root);

/* Lines matching a pattern in one file or a tree of them, of any size. An
 * empty file, or one with a NUL in its first 512 bytes, is skipped in a
 * tree; named alone the second is FS_EBINARY (an empty one has nothing to
 * match). Files are read through fs_open_read, a line at a time in fixed
 * memory, and stop() is polled once per 64 KiB read as well. A line over
 * FS_GREP_MAX_LINE is searched in its first FS_GREP_MAX_LINE bytes, and the
 * search goes on with the next line. */
#define FS_GREP_MAX_LINE (1024 * 1024)
typedef struct FsGrep FsGrep;
struct FsGrep {
    FsWalk walk;         /* glob, max_depth, stop, u: the caller's; fs_grep sets emit and dirs */
    /* line is as it is in the file, its newline included, with a NUL after
     * it. 1 when it matches, with [*ms, *me) the match within it; 0 when not;
     * a negative code ends the search, and fs_grep returns it. */
    int (*match)(FsGrep *g, const char *line, size_t len, size_t *ms, size_t *me);
    /* rel as for the walk (for a file named alone, the path as given);
     * lineno counts from 1. Nonzero ends the search and is returned. */
    int (*emit)(FsGrep *g, const char *rel, size_t lineno, const char *line, size_t len,
                size_t ms, size_t me);
};

int fs_grep(FsGrep *g, const char *path);

/* ── Editing: file_edit and fs.edit ────────────────────────────────────── */

#define FS_EDIT_MAX_FILE  (1024 * 1024)
#define FS_EDIT_MAX_EDITS 32

typedef struct {
    const char *old_text; size_t old_len;
    const char *new_text; size_t new_len;
} FsEdit;

/* Which edit a refusal is about: index into the caller's edits; for
 * FS_EAMBIG count is how many times its oldText occurs, for FS_EOVERLAP
 * other is the edit it overlaps. */
typedef struct { size_t index, other, count; } FsEditWhy;

/* Apply the edits to orig, each matched against the original: every oldText
 * must occur exactly once (FS_EEMPTY, FS_ENOMATCH, FS_EAMBIG, checked edit by
 * edit) and no two may overlap (FS_EOVERLAP). 0 with *out (malloc'd,
 * NUL-terminated) and *outlen, or a negative code (also -E2BIG for more than
 * FS_EDIT_MAX_EDITS, -ENOMEM) with *why set. Reading and writing the file is
 * the caller's: fs_open_read, fs_read_all under FS_EDIT_MAX_FILE, FsReplace. */
int fs_edit_apply(const char *orig, size_t olen, const FsEdit *edits, size_t n,
                  char **out, size_t *outlen, FsEditWhy *why);

#endif
