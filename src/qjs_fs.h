#ifndef CCLAW_QJS_FS_H
#define CCLAW_QJS_FS_H

#include "qjs_helpers.h"

/* fs.find and fs.grep: the walks of src/fs_ops.c, shared with file_find and
 * file_grep, bound onto the js_eval `fs` object. */
void qjs_fs_register(JSContext *ctx, JSValueConst fs);

#endif
