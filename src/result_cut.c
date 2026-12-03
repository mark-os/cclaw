#define _POSIX_C_SOURCE 200809L
#include "result_cut.h"
#include "buf.h"
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

int result_over(const char *text, size_t len, size_t max_bytes, size_t max_lines) {
    if (len >= max_bytes) return 1;
    size_t lines = 0;
    for (const char *p = text, *e = text + len; (p = memchr(p, '\n', (size_t)(e - p))) != NULL; p++)
        if (++lines >= max_lines) return 1;
    return 0;
}

static size_t count_nl(const char *s, size_t n) {
    size_t c = 0;
    for (const char *p = s, *e = s + n; (p = memchr(p, '\n', (size_t)(e - p))) != NULL; p++) c++;
    return c;
}

/* Lines in n bytes ending with `last`: a last line without "\n" counts. */
static size_t lines_of(size_t newlines, size_t n, char last) {
    return newlines + (n && last != '\n');
}

/* The file's size and newlines, read to its end in chunks. -1 when it
 * cannot be read. */
static int file_totals(int fd, size_t *size, size_t *nl) {
    char buf[65536];
    *size = *nl = 0;
    for (;;) {
        ssize_t r = pread(fd, buf, sizeof(buf), (off_t)*size);
        if (r < 0) return -1;
        if (r == 0) return 0;
        *nl += count_nl(buf, (size_t)r);
        *size += (size_t)r;
    }
}

/* Where to cut the head: at most `bytes` bytes and `lines` newlines of held,
 * ending after a newline when one is in reach, else on a character. */
static size_t head_cut(const char *s, size_t n, size_t bytes, size_t lines) {
    size_t lim = n < bytes ? n : bytes, k = 0;
    for (size_t i = 0; i < lim; i++)
        if (s[i] == '\n' && ++k >= lines) return i + 1;
    if (lim == n) return n;
    const char *nl = NULL;
    for (size_t i = lim; i > 0 && !nl; i--)
        if (s[i - 1] == '\n') nl = s + i - 1;
    if (nl) return (size_t)(nl - s) + 1;
    while (lim > 0 && ((unsigned char)s[lim] & 0xC0) == 0x80) lim--;
    return lim;
}

static void kb(char *out, size_t cap, size_t bytes) {
    snprintf(out, cap, "%zu KB", (bytes + 1023) / 1024);
}

char *result_cut(const ResultCut *c) {
    int fd = c->file ? open(c->file, O_RDONLY | O_CLOEXEC | O_NOFOLLOW) : -1;
    size_t size = c->held_len, nl = 0;
    if (fd >= 0 && file_totals(fd, &size, &nl) != 0) { close(fd); fd = -1; size = c->held_len; }
    if (fd < 0) nl = count_nl(c->held, c->held_len);
    int saved = fd >= 0;
    int whole = saved || c->held_all;   /* the tail is in reach */
    const char *shown = c->shown ? c->shown : "";
    /* room for the notes: the path three times, the numbers and the words */
    size_t reserve = 3 * strlen(shown) + 400;
    size_t bytes = c->max_bytes > reserve + 1024 ? c->max_bytes - reserve : 1024;
    size_t lines = c->max_lines > 8 ? c->max_lines - 4 : 4;

    size_t hl = head_cut(c->held, c->held_len, whole ? bytes / 4 * 3 : bytes,
                         whole ? lines / 4 * 3 : lines);
    size_t head_nl = count_nl(c->held, hl);

    /* The tail: what room is left, from the end, not reaching into the head. */
    char *tail = NULL;
    size_t tl = 0, from = size;
    if (whole && size > hl) {
        size_t room = bytes - hl;
        from = size - hl > room ? size - room : hl;
        tl = size - from;
        tail = malloc(tl + 1);
        if (!tail) { if (fd >= 0) close(fd); return NULL; }
        if (fd >= 0) {
            ssize_t r = pread(fd, tail, tl, (off_t)from);
            tl = r > 0 ? (size_t)r : 0;
        } else {
            memcpy(tail, c->held + from, tl);
        }
        size_t skip = 0;
        if (from > hl) {   /* started mid-line: from the next line, or the next character */
            const char *p = memchr(tail, '\n', tl);
            if (p && (size_t)(p - tail) + 1 < tl) skip = (size_t)(p - tail) + 1;
            else while (skip < tl && ((unsigned char)tail[skip] & 0xC0) == 0x80) skip++;
        }
        size_t room_nl = lines - head_nl, tnl = count_nl(tail + skip, tl - skip);
        while (tnl > room_nl) {
            const char *p = memchr(tail + skip, '\n', tl - skip);
            skip = (size_t)(p - tail) + 1;
            tnl--;
        }
        memmove(tail, tail + skip, tl - skip);
        tl -= skip;
        from += skip;
    }
    if (fd >= 0) close(fd);

    char last = '\n';
    if (tl) last = tail[tl - 1];
    else if (c->held_all && c->held_len) last = c->held[c->held_len - 1];
    size_t total = lines_of(nl, size, last);
    size_t tail_lines = lines_of(count_nl(tail ? tail : "", tl), tl, tl ? tail[tl - 1] : '\n');
    size_t gone_lines = total > head_nl + tail_lines ? total - head_nl - tail_lines : 0;
    size_t gone_bytes = (whole ? from : size) - hl;

    Buf b = {0};
    char gk[32], sk[32];
    kb(gk, sizeof(gk), gone_bytes);
    kb(sk, sizeof(sk), size);
    buf_append(&b, c->held, hl);
    if (hl && c->held[hl - 1] != '\n') buf_append_char(&b, '\n');
    if (gone_lines) buf_appendf(&b, "[... omitted %zu lines (%s)", gone_lines, gk);
    else buf_appendf(&b, "[... omitted %s within a line", gk);
    if (saved)
        buf_appendf(&b, " — full output: %s (%zu lines, %s) ...]", shown, total, sk);
    else
        buf_appendf(&b, " — the full output (%zu lines, %s) could not be saved ...]", total, sk);
    if (tl) {
        buf_append_char(&b, '\n');
        buf_append(&b, tail, tl);
    }
    if (c->read_back && saved) {
        if (b.len && b.data[b.len - 1] != '\n') buf_append_char(&b, '\n');
        size_t a = head_nl + 1, z = a + (gone_lines > 2000 ? 2000 : gone_lines) - 1;
        if (gone_lines && hl && c->held[hl - 1] == '\n')
            buf_appendf(&b, "[read the omitted lines with fs.readFile('%s', {lines: [%zu, %zu]})"
                        " (at most 2000 at a time), or search them with fs.grep(pattern, '%s')]",
                        shown, a, z, shown);
        else
            buf_appendf(&b, "[search the omitted part with fs.grep(pattern, '%s')]", shown);
    }
    free(tail);
    return buf_take(&b);
}
