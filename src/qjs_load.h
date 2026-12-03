#ifndef CCLAW_QJS_LOAD_H
#define CCLAW_QJS_LOAD_H

/* Running .qjs files in the js_eval host (src/qjs_load.c): the one way a
 * file becomes a function and is called — the top-level file mode of
 * qjs_eval_run and the `load(path[, args])` global both use it — and the
 * registry of every source run in one eval, so an error thrown in any of
 * them is located in that file. */

#include "qjs_helpers.h"
#include <stddef.h>
#include <sys/types.h>

/* A file run is the file's text inside this head, with no newline after
 * it, so the file's line N is the eval's line N; only line 1's columns move. */
#define QJS_WRAP_HEAD "(function(args){"

#define QJS_EVAL_MAX_FILE   (1024 * 1024)  /* the largest file that runs */
#define QJS_LOAD_MAX_FILES  32     /* different files load() may run in one eval */
#define QJS_LOAD_MAX_DEPTH  8      /* load() inside load() */
#define QJS_LOAD_MAX_CALLS  1000   /* load() calls in one eval: a backstop */

/* One source the eval compiled: its name (what QuickJS writes in a stack
 * frame), its text as written, and whether QJS_WRAP_HEAD precedes it. */
typedef struct {
    char *name;
    char *src;
    int wrapped;
    int nlines;
    int owned;      /* name and src are js_malloc'd here, freed by qjs_eval_state_free */
} QjsSource;

/* Per-eval state, the context's opaque: the source registry (src[0] is the
 * root: the inline code or the file js_eval ran) and the active load stack
 * by device and inode, which is how a cycle is seen. */
typedef struct {
    QjsSource src[QJS_LOAD_MAX_FILES + 1];
    size_t nsrc;
    struct { dev_t dev; ino_t ino; size_t src; } stack[QJS_LOAD_MAX_DEPTH + 1];
    int nstack;
    int base;       /* 1 when the root is a file: it is stack[0], not a load */
    int calls;
} QjsEvalState;

/* Set up st with its root source (borrowed) and make it ctx's opaque. A
 * root file passes its st_dev/st_ino (wrapped = 1), inline code 0s. */
void qjs_eval_state_init(JSContext *ctx, QjsEvalState *st, const char *name,
                         const char *src, int wrapped, dev_t dev, ino_t ino);

/* Free what the loads registered; before JS_FreeContext. */
void qjs_eval_state_free(JSContext *ctx, QjsEvalState *st);

/* Compile src as the body of function(args) named `name`, and call it with
 * arg. Its return value, or JS_EXCEPTION. */
JSValue qjs_call_file(JSContext *ctx, const char *name, const char *src, JSValueConst arg);

/* The `load` global. */
void qjs_load_register(JSContext *ctx);

#endif
