#ifndef CCLAW_QJS_FS_H
#define CCLAW_QJS_FS_H

#include "qjs_bytes.h"
#include "qjs_helpers.h"

/* fs.find, fs.grep and the verbs that rearrange files (rename, copyFile,
 * unlink, mkdir, rmdir, appendFile, exists): the walks and the writes of
 * src/fs_ops.c, shared with the file tools, bound onto the js_eval `fs`
 * object. */
void qjs_fs_register(JSContext *ctx, JSValueConst fs);

/* The data argument of fs.writeFile and fs.appendFile: the bytes of an
 * ArrayBuffer, typed array or DataView (qjs_get_bytes), or a string (a
 * number or boolean) as its UTF-8 text, lone surrogates as U+FFFD. Any other object, null and undefined are refused: they
 * would be written as "[object Object]" or "undefined" and reported a
 * success. 0 with *d set (free with qjs_fs_data_free), or -1 with a
 * TypeError thrown naming fn and path. p points into the script's own
 * buffer (QjsBytes says why that matters): read the data argument last and
 * write the bytes before anything else of the script can run. */
typedef struct {
    const uint8_t *p;
    size_t n;
    const char *str;     /* the string's C copy, when it was one */
    QjsBytes bytes;      /* the buffer p points into, when it was bytes */
} QjsFsData;

int qjs_fs_data(JSContext *ctx, JSValueConst v, const char *fn, const char *path, QjsFsData *d);
void qjs_fs_data_free(JSContext *ctx, QjsFsData *d);

#endif
