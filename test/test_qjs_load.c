/* load(path[, args]) in the js_eval host (src/qjs_load.c), in-process with
 * no sandbox armed: what it returns, where a path resolves, its caps, and
 * that an error thrown in a loaded file is located in that file. The path
 * check it shares with fs.readFile is held through the real binary in
 * test_fs_code. load() did not exist on d6669c4. */
#define _GNU_SOURCE
#include "test_util.h"
#include "qjs_helpers.h"
#include <assert.h>
#include <sys/stat.h>

static char work[64];

static void put(const char *path, const char *text) {
    FILE *f = fopen(path, "w");
    assert(f);
    fputs(text, f);
    fclose(f);
}

static void setup(void) {
    snprintf(work, sizeof(work), "/tmp/test_qjs_load_%d", (int)getpid());
    char cmd[256];
    snprintf(cmd, sizeof(cmd), "rm -rf %s && mkdir -p %s/lib/sub", work, work);
    assert(system(cmd) == 0);
    assert(chdir(work) == 0);   /* the workspace: relative paths resolve here */
    put("ret.qjs", "return args.x * 2;");
    put("none.qjs", "var y = 1;");
    put("ty.qjs", "return typeof args + Object.keys(args).length;");
    put("live.qjs", "args.b[0] = 5; return [args.f(3), args.b instanceof Uint8Array,"
                    " args.b[1], args.o === args].join();");
    put("b.qjs", "return 'ws/b';");
    put("lib/b.qjs", "return 'lib/b';");
    put("lib/a.qjs", "return load('./b.qjs');");
    put("lib/w.qjs", "return load('b.qjs');");
    put("lib/sub/c.qjs", "return load('../b.qjs');");
    put("lib/fn.qjs", "return function () { return load('./b.qjs'); };");
    put("lib/m.qjs", "return load('./nope.qjs');");
    put("data.json", "{}");
    put("lib/cy1.qjs", "return load('./cy2.qjs');");
    put("lib/cy2.qjs", "return load('./cy1.qjs');");
    put("self.qjs", "return load('self.qjs');");
    put("lib/u.qjs", "globalThis.n = (globalThis.n || 0) + 1; return {};");
    put("dl.qjs", "return load('lib/u.qjs');");
    put("dr.qjs", "return load('lib/u.qjs');");
    char p[64], body[160];
    for (int i = 1; i <= 9; i++) {   /* d1 loads d2 ... : distinct files, so no cycle */
        snprintf(p, sizeof(p), "d%d.qjs", i);
        snprintf(body, sizeof(body), "return args.stop === %d ? 'bottom' : load('d%d.qjs', args);",
                 i, i + 1);
        put(p, body);
    }
    for (int i = 1; i <= 33; i++) {
        snprintf(p, sizeof(p), "f%d.qjs", i);
        put(p, "return 1;");
    }
    FILE *f = fopen("big.qjs", "w");   /* past the 1 MiB cap */
    assert(f);
    for (int i = 0; i < 1100; i++) fprintf(f, "// %01020d\n", i);
    fclose(f);
}

/* One row per rule of the contract: run as inline code (or the file named,
 * with no args), the result must equal want, or with err contain it. */
static void test_contract(void) {
    static const struct { const char *code, *file, *want; int err; } t[] = {
        { "load('ret.qjs', {x: 21})", NULL, "42", 0 },
        { "load('none.qjs')", NULL, "undefined", 0 },          /* no hint string */
        { "load('ty.qjs')", NULL, "object0", 0 },              /* args absent: {} */
        /* args is the caller's value: a function and bytes pass, a change shows */
        { "var o = {f: x => x + 1, b: new Uint8Array([7, 9])}; o.o = o;"
          " load('live.qjs', o) + '|' + o.b[0]", NULL, "4,true,9,true|5", 0 },
        { "load('b.qjs')", NULL, "ws/b", 0 },
        { "load('./b.qjs')", NULL, "ws/b", 0 },                /* inline: the workspace */
        { "load('lib/a.qjs')", NULL, "lib/b", 0 },             /* ./ beside the caller */
        { "load('lib/w.qjs')", NULL, "ws/b", 0 },              /* bare: the workspace */
        { "load('lib/sub/c.qjs')", NULL, "lib/b", 0 },
        { NULL, "lib/a.qjs", "lib/b", 0 },                     /* from a root file too */
        /* the file whose code calls load() decides, wherever it is called */
        { "load('lib/fn.qjs')()", NULL, "lib/b", 0 },
        { "load('data.json')", NULL, "only a .qjs file runs", 1 },
        { "load('nope.qjs')", NULL, "looked in the workspace", 1 },
        { "load('lib/m.qjs')", NULL, "looked for lib/nope.qjs", 1 },
        { "load('big.qjs')", NULL, "too large to run", 1 },
        { "load('lib/cy1.qjs')", NULL, "lib/cy1.qjs -> lib/cy2.qjs -> lib/cy1.qjs", 1 },
        { NULL, "self.qjs", "circular", 1 },                   /* the root is on the stack */
        { "load('d1.qjs', {stop: 8})", NULL, "bottom", 0 },
        { "load('d1.qjs', {stop: 9})", NULL, "more than 8 deep", 1 },
        { "var s = 0; for (var i = 1; i <= 32; i++) s += load('f' + i + '.qjs'); s",
          NULL, "32", 0 },
        { "for (var i = 1; i <= 33; i++) load('f' + i + '.qjs')", NULL,
          "at most 32 different files", 1 },
        { "var s = 0; for (var i = 0; i < 100; i++) s += load('ret.qjs', {x: 1}); s",
          NULL, "200", 0 },                                    /* a helper in a loop */
        { "for (var i = 0; i < 1001; i++) load('ret.qjs', {x: 1})", NULL,
          "more than 1000 load() calls", 1 },
        /* no cache: a diamond runs the shared file twice, a fresh value each time */
        { "var a = load('dl.qjs'), b = load('dr.qjs'); [n, a === b].join()", NULL,
          "2,false", 0 },
    };
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        int is_error = 0;
        char *r = qjs_eval_run(t[i].code, t[i].file, NULL, NULL, 10, &is_error);
        int ok = r && is_error == t[i].err &&
                 (t[i].err ? strstr(r, t[i].want) != NULL : strcmp(r, t[i].want) == 0);
        if (!ok) printf("    row %zu (is_error=%d) got: %s\n", i, is_error, r ? r : "NULL");
        assert(ok);
        free(r);
    }
}

/* An error in a nested loaded file names that file, its line and the source
 * line, then each calling line in the file it is in. Before the registry
 * of sources, only frames in the root were kept: the report pointed at the
 * load() call and never at the line that threw. */
static void test_located(void) {
    put("lib/outer.qjs", "// outer\nreturn load('./fmt.qjs');");
    put("lib/fmt.qjs", "function fmtRow(row) {\n  return row.meta.x;\n}\nreturn fmtRow({});");
    put("lib/bad.qjs", "var a = 1;\nvar b = ;\n");
    put("lib/exp.qjs", "export function f() {}\n");
    static const struct { const char *code, *w1, *w2, *w3; } t[] = {
        { "var x = 1;\nload('lib/outer.qjs')", "\n  at lib/fmt.qjs line 2 col ",
          ", in fmtRow: return row.meta.x;",
          "\n  called from line 4, lib/outer.qjs line 2, <qjs_eval> line 2" },
        { "load('lib/bad.qjs')", "SyntaxError", "\n  at lib/bad.qjs line 2 col ", ": var b = ;" },
        /* import and export name load(), in a loaded file or inline */
        { "load('lib/exp.qjs')", "SyntaxError", "load('file.qjs'", "at lib/exp.qjs line 1" },
        { "import x from 'y';\nx", "SyntaxError", "load('file.qjs'", "line 1" },
    };
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        int is_error = 0;
        char *r = qjs_eval_run(t[i].code, NULL, NULL, NULL, 10, &is_error);
        int ok = r && is_error && strstr(r, t[i].w1) && strstr(r, t[i].w2) && strstr(r, t[i].w3);
        if (!ok) printf("    row %zu got: %s\n", i, r ? r : "NULL");
        assert(ok);
        free(r);
    }
}

int main(void) {
    TEST_INIT();
    setup();
    RUN(test_contract);
    RUN(test_located);
    char cmd[128];
    snprintf(cmd, sizeof(cmd), "rm -rf %s", work);
    assert(chdir("/") == 0 && system(cmd) == 0);
    return 0;
}
