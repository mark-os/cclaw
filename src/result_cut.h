#ifndef CCLAW_RESULT_CUT_H
#define CCLAW_RESULT_CUT_H

/* An oversized tool result as the model sees it: the start and the end of
 * it, with a line between them saying what was left out and where all of it
 * is. Shared by the sandboxed child (run_tool.c), which holds the result,
 * and the parent (context.c), for tools that never fork. No DB here. */

#include <stddef.h>

typedef struct {
    const char *held;      /* the result from its start, as the caller holds it */
    size_t held_len;
    int held_all;          /* held is all of it (not only a head) */
    const char *file;      /* the spill file holding all of it, or NULL */
    const char *shown;     /* the file's name as the reader is told it */
    int read_back;         /* end with the js call that reads the omitted lines */
    size_t max_bytes;      /* the result must stay under both */
    size_t max_lines;
} ResultCut;

/* About three quarters of the room for the head and one quarter for the
 * tail, each cut on a line boundary (or, inside one long line, a UTF-8
 * boundary), the tail read from the end of the file by pread when there is
 * one, and between them
 *   [... omitted X lines (Y KB) — full output: <shown> (T lines, S KB) ...]
 * The whole is fewer than max_bytes bytes and max_lines newlines. Without
 * a file (it could not be written) the note says so and the tail comes from
 * held when that is all of it. Returns malloc'd text, or NULL out of memory. */
char *result_cut(const ResultCut *c);

/* Whether text is over either limit: max_bytes or more bytes, or max_lines
 * or more newlines. */
int result_over(const char *text, size_t len, size_t max_bytes, size_t max_lines);

#endif
