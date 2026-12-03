#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "qjs_load.h"
#include "fs_ops.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int count_lines(const char *s) {
    int n = 1;
    for (; *s; s++) n += *s == '\n';
    return n;
}

void qjs_eval_state_init(JSContext *ctx, QjsEvalState *st, const char *name,
                         const char *src, int wrapped, dev_t dev, ino_t ino) {
    memset(st, 0, sizeof(*st));
    st->src[0] = (QjsSource){ (char *)name, (char *)src, wrapped, count_lines(src), 0 };
    st->nsrc = 1;
    if (wrapped) {
        st->stack[0].dev = dev;
        st->stack[0].ino = ino;
        st->nstack = st->base = 1;
    }
    JS_SetContextOpaque(ctx, st);
}

void qjs_eval_state_free(JSContext *ctx, QjsEvalState *st) {
    for (size_t i = 0; i < st->nsrc; i++)
        if (st->src[i].owned) {
            js_free(ctx, st->src[i].name);
            js_free(ctx, st->src[i].src);
        }
    st->nsrc = 0;
    JS_SetContextOpaque(ctx, NULL);
}

JSValue qjs_call_file(JSContext *ctx, const char *name, const char *src, JSValueConst arg) {
    /* The newline before the tail ends a trailing // comment. */
    char *w = NULL;
    if (asprintf(&w, QJS_WRAP_HEAD "%s\n})", src) < 0) return JS_ThrowOutOfMemory(ctx);
    JSValue fn = JS_Eval(ctx, w, strlen(w), name, JS_EVAL_TYPE_GLOBAL);
    free(w);
    if (JS_IsException(fn)) return fn;
    JSValue r = JS_Call(ctx, fn, JS_UNDEFINED, 1, &arg);
    JS_FreeValue(ctx, fn);
    return r;
}

/* base ("" for the workspace) joined with path, "." and ".." folded
 * lexically as Node's path.join does: lib + ./u.qjs is lib/u.qjs, lib +
 * ../u.qjs is u.qjs. A ".." above a relative start is kept: the path check
 * decides what it reaches. 0, or -1 when it does not fit. */
static int path_join(const char *base, const char *path, char *out, size_t n) {
    char tmp[PATH_MAX];
    int w = path[0] == '/' || !base[0] ? snprintf(tmp, sizeof tmp, "%s", path)
                                       : snprintf(tmp, sizeof tmp, "%s/%s", base, path);
    if (w < 0 || (size_t)w >= sizeof tmp) return -1;
    int abs = tmp[0] == '/';
    const char *seg[PATH_MAX / 2];
    int ns = 0, up = 0;
    char *save = NULL;
    for (char *s = strtok_r(tmp, "/", &save); s; s = strtok_r(NULL, "/", &save)) {
        if (!strcmp(s, ".")) continue;
        if (!strcmp(s, "..")) {
            if (ns > up) ns--;
            else if (!abs) seg[ns++] = s, up++;
            continue;
        }
        seg[ns++] = s;
    }
    size_t o = 0;
    out[0] = '\0';
    if (abs) out[o++] = '/', out[o] = '\0';
    for (int i = 0; i < ns; i++) {
        int k = snprintf(out + o, n - o, "%s%s", i ? "/" : "", seg[i]);
        if (k < 0 || (size_t)k >= n - o) return -1;
        o += (size_t)k;
    }
    if (!o) snprintf(out, n, ".");
    return 0;
}

static ssize_t find_source(const QjsEvalState *st, const char *name) {
    for (size_t i = 0; i < st->nsrc; i++)
        if (!strcmp(st->src[i].name, name)) return (ssize_t)i;
    return -1;
}

/* The directory of the file whose code called load() ("" when that is the
 * inline code, which has no file: the workspace). The nearest frame with
 * bytecode is the caller, past natives such as Array.prototype.map. */
static void caller_dir(JSContext *ctx, const QjsEvalState *st, char *dir, size_t n) {
    dir[0] = '\0';
    for (int level = 1; level < 32; level++) {
        JSAtom a = JS_GetScriptOrModuleName(ctx, level);
        if (a == JS_ATOM_NULL) continue;
        const char *name = JS_AtomToCString(ctx, a);
        JS_FreeAtom(ctx, a);
        ssize_t k = name ? find_source(st, name) : -1;
        if (k >= 0 && st->src[k].wrapped) {
            const char *slash = strrchr(name, '/');
            if (slash) snprintf(dir, n, "%.*s", slash == name ? 1 : (int)(slash - name), name);
        }
        if (name) JS_FreeCString(ctx, name);
        return;
    }
}

/* The refusal to read: what the OS or the path check said, and for a
 * missing file where it looked. */
static JSValue load_open_error(JSContext *ctx, const char *path, const char *full,
                               const char *dir, int rel, int rc) {
    if (rc == FS_ETOOBIG)
        return JS_ThrowRangeError(ctx, "load('%.200s'): too large to run (over %d KiB)",
                                  path, QJS_EVAL_MAX_FILE >> 10);
    if (rc != -ENOENT || path[0] == '/')
        return JS_ThrowTypeError(ctx, "load('%.200s'): %s", path, fs_strerror(rc, 0));
    if (rel)
        return JS_ThrowTypeError(ctx, "load('%.200s'): %s — looked for %.200s (a path"
            " starting ./ or ../ is relative to the calling file's directory, %s)", path,
            fs_strerror(rc, 0), full, dir[0] ? dir : "here the workspace: inline code has no file");
    char cwd[PATH_MAX];
    if (!getcwd(cwd, sizeof cwd)) snprintf(cwd, sizeof cwd, "?");
    return JS_ThrowTypeError(ctx, "load('%.200s'): %s — looked in the workspace, %.200s"
        " (./name is beside the calling file)", path, fs_strerror(rc, 0), cwd);
}

/* A plain Error; the engine adds the stack where the native returns. */
static JSValue throw_error(JSContext *ctx, const char *msg) {
    JSValue e = JS_NewError(ctx);
    if (JS_IsException(e)) return e;
    JS_DefinePropertyValueStr(ctx, e, "message", JS_NewString(ctx, msg),
                              JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE);
    return JS_Throw(ctx, e);
}

/* The file already running on the stack, by device and inode: name the
 * chain. 1 when it is a cycle (thrown), else 0. */
static int load_cycle(JSContext *ctx, const QjsEvalState *st, const struct stat *sb,
                      const char *full) {
    int at = -1;
    for (int i = 0; i < st->nstack && at < 0; i++)
        if (st->stack[i].dev == sb->st_dev && st->stack[i].ino == sb->st_ino) at = i;
    if (at < 0) return 0;
    char msg[1024];
    int o = snprintf(msg, sizeof msg, "load('%.200s'): circular — ", full);
    for (int i = at; i < st->nstack && o > 0 && (size_t)o < sizeof msg; i++)
        o += snprintf(msg + o, sizeof msg - (size_t)o, "%.200s -> ",
                      st->src[st->stack[i].src].name);
    if (o > 0 && (size_t)o < sizeof msg)
        snprintf(msg + o, sizeof msg - (size_t)o, "%.200s is already running; load the"
                 " shared part from both, or pass it in args", full);
    throw_error(ctx, msg);
    return 1;
}

/* The registry entry for full, holding this text: an entry is kept per
 * name, its text replaced by the latest load, so a frame from any loaded
 * file finds its source line. Both copies count against the JS heap.
 * -1 with the error thrown. */
static ssize_t load_register(JSContext *ctx, QjsEvalState *st, const char *path,
                             const char *full, const char *text, size_t len) {
    ssize_t k = find_source(st, full);
    if (k < 0 && st->nsrc - 1 >= QJS_LOAD_MAX_FILES) {
        JS_ThrowRangeError(ctx, "load('%.200s'): one run loads at most %d different files",
                           path, QJS_LOAD_MAX_FILES);
        return -1;
    }
    char *copy = js_malloc(ctx, len + 1);
    if (!copy) return -1;
    memcpy(copy, text, len + 1);
    if (k >= 0 && !st->src[k].owned) {   /* the root itself, which keeps its own */
        js_free(ctx, copy);
        return k;
    }
    if (k < 0) {
        size_t nl = strlen(full);
        char *name = js_malloc(ctx, nl + 1);
        if (!name) { js_free(ctx, copy); return -1; }
        memcpy(name, full, nl + 1);
        k = (ssize_t)st->nsrc++;
        st->src[k] = (QjsSource){ name, NULL, 1, 0, 1 };
    }
    js_free(ctx, st->src[k].src);
    st->src[k].src = copy;
    st->src[k].nlines = count_lines(copy);
    return k;
}

static JSValue load_path(JSContext *ctx, QjsEvalState *st, const char *path, JSValueConst arg) {
    size_t plen = strlen(path);
    if (plen < 5 || strcmp(path + plen - 4, ".qjs") != 0)
        return JS_ThrowTypeError(ctx, "load('%.200s'): only a .qjs file runs", path);
    if (++st->calls > QJS_LOAD_MAX_CALLS)
        return JS_ThrowRangeError(ctx, "load('%.200s'): more than %d load() calls in one run"
                                  " — load a helper once and keep what it returns",
                                  path, QJS_LOAD_MAX_CALLS);
    if (st->nstack - st->base >= QJS_LOAD_MAX_DEPTH)
        return JS_ThrowRangeError(ctx, "load('%.200s'): files load each other more than %d"
                                  " deep", path, QJS_LOAD_MAX_DEPTH);
    int rel = !strncmp(path, "./", 2) || !strncmp(path, "../", 3);
    char dir[PATH_MAX], full[PATH_MAX];
    if (rel) caller_dir(ctx, st, dir, sizeof dir);
    else dir[0] = '\0';
    if (path_join(dir, path, full, sizeof full) != 0)
        return JS_ThrowRangeError(ctx, "load('%.200s'): the path is too long", path);

    struct stat sb;
    char *text = NULL;
    size_t len = 0;
    int fd = fs_open_read(full, &sb);
    int rc = fd < 0 ? fd : fs_read_all(fd, QJS_EVAL_MAX_FILE, &text, &len);
    if (fd >= 0) close(fd);
    if (rc) return load_open_error(ctx, path, full, dir, rel, rc);
    if (load_cycle(ctx, st, &sb, full)) { free(text); return JS_EXCEPTION; }
    ssize_t k = load_register(ctx, st, path, full, text, len);
    free(text);
    if (k < 0) return JS_EXCEPTION;

    /* args is the caller's own value, not a copy: a function or bytes pass */
    JSValue a = JS_IsUndefined(arg) ? JS_NewObject(ctx) : JS_DupValue(ctx, arg);
    st->stack[st->nstack].dev = sb.st_dev;
    st->stack[st->nstack].ino = sb.st_ino;
    st->stack[st->nstack].src = (size_t)k;
    st->nstack++;
    JSValue r = qjs_call_file(ctx, st->src[k].name, st->src[k].src, a);
    st->nstack--;
    JS_FreeValue(ctx, a);
    return r;
}

/* load(path[, args]): run another .qjs file as a function body with args in
 * scope (an empty object when absent) and return what it returns. No cache:
 * each call runs the file again. */
static JSValue js_load(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    QjsEvalState *st = JS_GetContextOpaque(ctx);
    if (!st) return JS_ThrowTypeError(ctx, "load is not available here");
    if (argc < 1 || !JS_IsString(argv[0]))
        return JS_ThrowTypeError(ctx, "load(path[, args]): path is the .qjs file to run, a string");
    const char *path = JS_ToCString(ctx, argv[0]);
    if (!path) return JS_EXCEPTION;
    JSValue r = load_path(ctx, st, path, argc > 1 ? argv[1] : JS_UNDEFINED);
    JS_FreeCString(ctx, path);
    return r;
}

void qjs_load_register(JSContext *ctx) {
    JSValue global = JS_GetGlobalObject(ctx);
    JS_SetPropertyStr(ctx, global, "load", JS_NewCFunction(ctx, js_load, "load", 2));
    JS_FreeValue(ctx, global);
}
