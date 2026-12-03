/* result_cut (src/result_cut.c): what an oversized result looks like to the
 * model. Each row is an output shape; every cut must stay under both of the
 * parent's limits (or the parent spills a second time over the full file —
 * the bug test_integration_tool_spill pins through the real binary), keep
 * the output's last line, cut only on character boundaries, and name the
 * file. The head-only cut it replaces kept no tail. */
#define _GNU_SOURCE
#include "test_util.h"
#include "buf.h"
#include "result_cut.h"
#include "run_tool.h"
#include <assert.h>
#include <stdint.h>

/* 1 when s is valid UTF-8 */
static int utf8_ok(const char *s, size_t n) {
    for (size_t i = 0; i < n;) {
        unsigned char c = (unsigned char)s[i];
        size_t k = c < 0x80 ? 0 : (c & 0xE0) == 0xC0 ? 1 : (c & 0xF0) == 0xE0 ? 2
                 : (c & 0xF8) == 0xF0 ? 3 : 9;
        if (k == 9 || i + k >= n + (k == 0)) return 0;
        for (size_t j = 1; j <= k; j++)
            if (((unsigned char)s[i + j] & 0xC0) != 0x80) return 0;
        i += k + 1;
    }
    return 1;
}

static char *make(int kind, size_t *len) {
    Buf b = {0};
    switch (kind) {
    case 0: for (int i = 1; i <= 5000; i++) buf_appendf(&b, i < 5000 ? "%d\n" : "%d", i); break;
    case 1: for (int i = 0; i < 200000; i++) buf_append_char(&b, 'a'); break;
    case 2: for (int i = 0; i < 100000; i++) buf_append(&b, "\xc3\xa9", 2); break;
    case 3: for (int i = 1; i <= 3000; i++) buf_appendf(&b, "%04d %0*d\n", i, 95, 0); break;
    case 4: for (int i = 1; i <= 900; i++) buf_appendf(&b, "%04d \xe6\x97\xa5%0*d\n", i, 200, 0); break;
    }
    *len = b.len;
    return buf_take(&b);
}

static void test_cut(void) {
    static const struct { int kind, read_back; const char *last; } t[] = {
        { 0, 1, "\n5000\n[read the omitted lines with fs.readFile('.tool_results/9/c.out', {lines: [" },
        { 1, 1, "[search the omitted part with fs.grep(pattern, '.tool_results/9/c.out')]" },
        { 2, 0, "within a line — full output: .tool_results/9/c.out (1 lines, 196 KB)" },
        { 3, 0, "\n3000 " },
        { 4, 1, "\n0900 " },
    };
    char path[] = "/tmp/cclaw_result_cut_XXXXXX";
    int fd = mkstemp(path);
    assert(fd >= 0);
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        size_t n;
        char *in = make(t[i].kind, &n);
        assert(ftruncate(fd, 0) == 0 && pwrite(fd, in, n, 0) == (ssize_t)n);
        for (int held_all = 0; held_all < 2; held_all++) {
            /* the child after the drain streamed it holds only a head */
            ResultCut c = { .held = in, .held_len = held_all ? n : n / 3, .held_all = held_all,
                            .file = path, .shown = ".tool_results/9/c.out",
                            .read_back = t[i].read_back,
                            .max_bytes = RUNTOOL_RESULT_MAX, .max_lines = RUNTOOL_RESULT_MAX_LINES };
            char *r = result_cut(&c);
            size_t rl = r ? strlen(r) : 0;
            int ok = r && !result_over(r, rl, RUNTOOL_RESULT_MAX, RUNTOOL_RESULT_MAX_LINES) &&
                     strstr(r, t[i].last) && strstr(r, "[... omitted ") && utf8_ok(r, rl) &&
                     (rl > RUNTOOL_RESULT_MAX / 2 ||   /* the room is used, one way or the other */
                      result_over(r, rl, SIZE_MAX, RUNTOOL_RESULT_MAX_LINES / 2));
            if (!ok) printf("    row %zu held_all=%d: %zu bytes, tail: %s\n", i, held_all, rl,
                            r ? r + (rl > 300 ? rl - 300 : 0) : "(null)");
            assert(ok);
            free(r);
        }
        free(in);
    }
    /* No file: the note says so, and the tail still comes from memory. */
    size_t n;
    char *in = make(0, &n);
    ResultCut c = { .held = in, .held_len = n, .held_all = 1, .file = "/nonexistent/x.out",
                    .shown = "x.out", .read_back = 1,
                    .max_bytes = RUNTOOL_RESULT_MAX, .max_lines = RUNTOOL_RESULT_MAX_LINES };
    char *r = result_cut(&c);
    assert(r && strstr(r, "could not be saved") && strstr(r, "\n5000") && !strstr(r, "fs.readFile"));
    free(r);
    free(in);
    close(fd);
    unlink(path);
}

int main(void) {
    TEST_INIT();
    RUN(test_cut);
    return 0;
}
