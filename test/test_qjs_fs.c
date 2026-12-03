/* fs.find and fs.grep (src/qjs_fs.c over the walks in src/fs_ops.c, which
 * file_find and file_grep share), run in-process like test_qjs_host_eval.
 * The refusals under the code-only files enforcer go through the real
 * child in test_fs_code. */
#define _GNU_SOURCE
#include "test_util.h"
#include "qjs_helpers.h"
#include <assert.h>
#include <sys/stat.h>

static char W[64];

static void sh(const char *fmt, ...) {
    char cmd[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(cmd, sizeof(cmd), fmt, ap);
    va_end(ap);
    assert(system(cmd) == 0);
}

#define PUT(name, lit) put(name, lit, sizeof(lit) - 1)

static void put(const char *name, const char *data, size_t n) {
    char p[512];
    snprintf(p, sizeof(p), "%s/%s", W, name);
    FILE *f = fopen(p, "wb");
    assert(f && fwrite(data, 1, n, f) == n);
    fclose(f);
}

/* Each row's code runs with W bound to the work directory. want_error: the
 * result is an error containing want; otherwise it equals want. */
typedef struct { const char *code, *want; int want_error; } Row;

static void run_rows(const Row *t, size_t n, int timeout) {
    for (size_t i = 0; i < n; i++) {
        char code[2048];
        snprintf(code, sizeof(code), "var W = '%s'; %s", W, t[i].code);
        int is_error = 0;
        char *r = qjs_eval_run(code, NULL, NULL, NULL, timeout, &is_error);
        int ok = r && (t[i].want_error ? is_error && strstr(r, t[i].want)
                                       : !is_error && strcmp(r, t[i].want) == 0);
        if (!ok) fprintf(stderr, "row %zu %s:\n  got  %s\n  want %s\n", i, t[i].code,
                         r ? r : "(null)", t[i].want);
        assert(ok);
        free(r);
    }
}

/* paths(r) is the sorted list of paths in a result: readdir order is the
 * filesystem's. Two links back to the root are a loop a walk must enter
 * neither of: the old C walk had no loop check and went 2^depth deep. */
static void test_find(void) {
    sh("mkdir -p %s/f/src/deep %s/f/.git %s/f/node_modules && cd %s/f && "
       "printf 'abc' > a.js && printf 'x' > b.txt && : > src/x.ts && : > src/deep/y.ts && "
       ": > .git/c.js && : > node_modules/d.js && ln -s . loop1 && ln -s .. src/loop2",
       W, W, W, W);
    static const Row t[] = {
        { "paths(fs.find(F, {glob: '*.js'}))", "a.js", 0 },
        { "paths(fs.find(F, {glob: 'src/**/*.ts'}))", "src/deep/y.ts,src/x.ts", 0 },
        { "paths(fs.find(F, {glob: 'deep/*.ts'}))", "src/deep/y.ts", 0 },
        { "paths(fs.find(F, {type: 'dir'}))", "loop1,src,src/deep,src/loop2", 0 },
        { "paths(fs.find(F, {type: 'file', glob: '*.ts'}))", "src/deep/y.ts,src/x.ts", 0 },
        { "paths(fs.find(F, {maxDepth: 0}))", "a.js,b.txt,loop1,src", 0 },
        { "paths(fs.find(F + '/src', {maxDepth: 0, type: 'file'}))", "x.ts", 0 },
        { "var e = fs.find(F, {glob: 'a.js'}).entries[0];"
          " [e.path, e.type, e.size, e.mtime > 1e9].join()", "a.js,file,3,true", 0 },
        { "var r = fs.find(F, {limit: 2}); r.entries.length + ' ' + r.truncated", "2 true", 0 },
        { "var r = fs.find(F, {glob: '*.ts', limit: 2}); r.entries.length + ' ' + r.truncated",
          "2 false", 0 },
        { "fs.find(F, {limit: 99999}).truncated", "false", 0 },
        { "fs.find(F + '/missing')", "fs.find('", 1 },
        { "fs.find(F + '/missing')", "missing'): No such file or directory", 1 },
        { "fs.find(F + '/a.js')", "Not a directory", 1 },
        { "fs.find(F, {type: 'link'})", "type is 'file' or 'dir'", 1 },
        { "fs.find(F, {limit: 0})", "limit must be a whole number", 1 },
        { "fs.find(F, {depth: 1})", "use maxDepth", 1 },
        { "fs.find(F, {max_depth: 1})", "use maxDepth", 1 },
        { "fs.find(F, {}, function () {})", "takes no callback", 1 },
        { "fs.find({glob: '*.js'})", "the path is a string", 1 },
        { "fs.glob('*.js')", "use fs.find(dir, {glob: '*.js'})", 1 },
    };
    Row rows[sizeof(t) / sizeof(t[0])];
    char codes[sizeof(t) / sizeof(t[0])][512];
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        snprintf(codes[i], sizeof(codes[i]),
                 "var F = W + '/f'; function paths(r) { return (r.entries || r.matches)"
                 ".map(function (e) { return e.path; }).sort().join(); } %s", t[i].code);
        rows[i] = t[i];
        rows[i].code = codes[i];
    }
    run_rows(rows, sizeof(rows) / sizeof(rows[0]), 10);
}

/* JS regex syntax over lines read in C: \d, (?:), flags from a RegExp or
 * ignoreCase; literal; the glob; binary and oversized files skipped in a
 * walk and refused when named; a long line clipped around its match on
 * character boundaries; a non-ASCII line matched as JS sees it; invalid
 * UTF-8 shown as U+FFFD. None of it existed on 680ac69. */
static void test_grep(void) {
    sh("mkdir -p %s/g/sub %s/g/.git", W, W);
    PUT("g/a.txt", "alpha 12\nbeta\nGamma 345\r\n");
    PUT("g/sub/b.md", "x (?:a|b)\nfoo.bar\nfooxbar\n");
    PUT("g/.git/c.txt", "alpha 9\n");
    PUT("g/bin.dat", "alpha\0\n");
    PUT("g/u.txt", "na\xc3\xafve caf\xc3\xa9 \xe6\x97\xa5\xe6\x9c\xac\n bad \xff zz\n");
    size_t big = (2u << 20) + 10;
    char *b = malloc(big);
    memset(b, 'q', big);
    memcpy(b, "alpha\n", 6);
    put("g/big.log", b, big);
    /* one line: 1000 two-byte characters, NEEDLE, 1000 more */
    char *l = malloc(4100), *p = l;
    for (int i = 0; i < 1000; i++) { memcpy(p, "\xc3\xa9", 2); p += 2; }
    memcpy(p, "NEEDLE", 6); p += 6;
    for (int i = 0; i < 1000; i++) { memcpy(p, "\xc3\xa9", 2); p += 2; }
    *p++ = '\n';
    put("g/long.txt", l, (size_t)(p - l));
    free(l);
    static const Row t[] = {
        { "hits(fs.grep('\\\\d+', G))", "a.txt:1:alpha 12|a.txt:3:Gamma 345", 0 },
        { "hits(fs.grep(/gamma/i, G))", "a.txt:3:Gamma 345", 0 },
        { "hits(fs.grep('gamma', G, {ignoreCase: true}))", "a.txt:3:Gamma 345", 0 },
        { "hits(fs.grep('^(?:alpha|beta)\\\\b', G))", "a.txt:1:alpha 12|a.txt:2:beta", 0 },
        { "hits(fs.grep('345$', G))", "a.txt:3:Gamma 345", 0 },
        { "hits(fs.grep('(?:a|b)', G, {literal: true}))", "sub/b.md:1:x (?:a|b)", 0 },
        { "hits(fs.grep('foo.bar', G, {literal: true}))", "sub/b.md:2:foo.bar", 0 },
        { "hits(fs.grep('foo.bar', G))", "sub/b.md:2:foo.bar|sub/b.md:3:fooxbar", 0 },
        { "hits(fs.grep('FOO.BAR', G, {literal: true, ignoreCase: true}))", "sub/b.md:2:foo.bar", 0 },
        { "hits(fs.grep('a', G, {glob: '*.md'}))", "sub/b.md:1:x (?:a|b)|sub/b.md:2:foo.bar|sub/b.md:3:fooxbar", 0 },
        { "hits(fs.grep('a', G, {glob: 'sub/*.md', limit: 1}))", "sub/b.md:1:x (?:a|b)", 0 },
        { "var r = fs.grep('a', G, {limit: 2}); r.matches.length + ' ' + r.truncated", "2 true", 0 },
        { "fs.grep('alpha', G).truncated", "false", 0 },
        { "hits(fs.grep('alpha', G + '/a.txt'))", "/a.txt:1:alpha 12", 0 },
        { "hits(fs.grep('caf.', G))", "u.txt:1:naïve café 日本", 0 },
        { "hits(fs.grep('\\u65e5\\u672c$', G))", "u.txt:1:naïve café 日本", 0 },
        { "var m = fs.grep('zz', G).matches[0]; m.line + ' ' + (m.text.indexOf('\\ufffd') > 0)",
          "2 true", 0 },
        { "var t = fs.grep('NEEDLE', G).matches[0].text;"
          " [t.indexOf('NEEDLE') > 0, t[0], t[t.length - 1], t.indexOf('\\ufffd'),"
          " t.length < 270].join()", "true,…,…,-1,true", 0 },
        { "fs.grep('alpha', G + '/bin.dat')", "binary file", 1 },
        { "fs.grep('alpha', G + '/big.log')", "fs.eachLine(path, fn)", 1 },
        { "fs.grep('(', G)", "invalid regular expression", 1 },
        { "fs.grep(/x/, G, {literal: true})", "literal:true takes a string", 1 },
        { "fs.grep('x', G + '/missing')", "missing'): No such file or directory", 1 },
        { "fs.grep('x', G, {context: 2})", "lines: [line - 2, line + 2]", 1 },
        { "fs.grep('x', G, {ignore_case: true})", "use ignoreCase", 1 },
        { "fs.grep('x', G, {ignoreCase: 1})", "ignoreCase must be true or false", 1 },
        { "fs.grep(42, G)", "a string or a RegExp", 1 },
    };
    Row rows[sizeof(t) / sizeof(t[0])];
    char codes[sizeof(t) / sizeof(t[0])][640];
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        snprintf(codes[i], sizeof(codes[i]),
                 "var G = W + '/g'; function hits(r) { return r.matches.map(function (m) {"
                 " return m.path.replace(G, '') + ':' + m.line + ':' + m.text; }).sort().join('|'); } %s",
                 t[i].code);
        rows[i] = t[i];
        rows[i].code = codes[i];
    }
    run_rows(rows, sizeof(rows) / sizeof(rows[0]), 10);
    free(b);
}

/* A pattern that backtracks without end, (a+)+$ against a line of a's that
 * ends in b, stops at the call's deadline with the located timeout, inside
 * the engine: not at the broker's kill. */
static void test_grep_deadline(void) {
    char line[64];
    memset(line, 'a', 48);
    memcpy(line + 48, "b\n", 2);
    put("slow.txt", line, 50);
    char code[512];
    snprintf(code, sizeof(code), "var n = 1;\nfs.grep('(a+)+$', '%s/slow.txt');", W);
    int is_error = 0;
    int64_t t0 = qjs_now_ms();
    char *r = qjs_eval_run(code, NULL, NULL, NULL, 2, &is_error);   /* deadline at 1 s */
    int64_t took = qjs_now_ms() - t0;
    int ok = r && is_error && strstr(r, "timed out") && strstr(r, "line 2") && took < 1900;
    if (!ok) fprintf(stderr, "deadline (%lld ms): %s\n", (long long)took, r ? r : "(null)");
    assert(ok);
    free(r);
}

int main(void) {
    TEST_INIT();
    snprintf(W, sizeof(W), "/tmp/cclaw_qjs_fs_%d", (int)getpid());
    sh("rm -rf %s && mkdir -p %s", W, W);
    RUN(test_find);
    RUN(test_grep);
    RUN(test_grep_deadline);
    sh("rm -rf %s", W);
    return 0;
}
