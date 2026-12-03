#ifndef CCLAW_QJS_FS_H
#define CCLAW_QJS_FS_H

#include "qjs_helpers.h"

/* fs.find, fs.grep and fs.edit: the walks and the edit of src/fs_ops.c,
 * shared with file_find, file_grep and file_edit, bound onto the js_eval
 * `fs` object. */
void qjs_fs_register(JSContext *ctx, JSValueConst fs);

#endif
