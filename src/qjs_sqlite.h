#ifndef CCLAW_QJS_SQLITE_H
#define CCLAW_QJS_SQLITE_H

/* sqlite(path) in the js_eval host (src/qjs_sqlite.c): a script opens a
 * database file in the workspace, or ":memory:", and queries it. SQLite
 * runs in the untrusted --run-tool child, so every file it opens goes
 * through the sandbox's path check (a VFS of our own), and every way SQL
 * could reach past the one file is shut (an authorizer, connection
 * settings, limits). specs/js-sqlite.md has the threat matrix. */

#include "qjs_helpers.h"

/* The process is the --run-tool child: on first use, set SQLite's
 * process-wide configuration (no URI file names, heap limits tied to the
 * js heap) and make the sandbox VFS the default. Unit tests that run an
 * eval in their own process skip this: their SQLite is already running. */
void qjs_sqlite_child_mode(void);

/* The `sqlite` global and the hidden prototype the prelude finishes. */
void qjs_sqlite_register(JSContext *ctx);

/* Close every database this eval left open (before JS_FreeContext). */
void qjs_sqlite_close_all(JSContext *ctx);

#endif
