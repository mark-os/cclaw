/* fs.find, fs.grep and fs.edit (src/qjs_fs.c over src/fs_ops.c, which
 * file_find, file_grep and file_edit share), run in-process like
 * test_qjs_host_eval.
 * The refusals under the code-only files enforcer go through the real
 * child in test_fs_code. */
#define _GNU_SOURCE
#include "test_util.h"
#include "qjs_helpers.h"
#include <assert.h>
#include <sys/stat.h>
#include <sys/time.h>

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
 * ignoreCase; literal; the glob; binary files skipped in a walk and
 * refused when named; a long line clipped around its match on character
 * boundaries; a non-ASCII line matched as JS sees it; invalid
 * UTF-8 shown as U+FFFD. None of it existed on 680ac69. */
static void test_grep(void) {
    sh("mkdir -p %s/g/sub %s/g/.git", W, W);
    PUT("g/a.txt", "alpha 12\nbeta\nGamma 345\r\n");
    PUT("g/sub/b.md", "x (?:a|b)\nfoo.bar\nfooxbar\n");
    PUT("g/.git/c.txt", "alpha 9\n");
    PUT("g/bin.dat", "alpha\0\n");
    PUT("g/u.txt", "na\xc3\xafve caf\xc3\xa9 \xe6\x97\xa5\xe6\x9c\xac\n bad \xff zz\n");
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
}

/* Size is no reason to skip a file: under a 1 MB heap, a 3 MiB log with its
 * match on the last line is found by name and in a walk, and a line of
 * 1.5 MiB is searched in its first 1 MiB without stopping the lines after
 * it. On 34eb4fd the log was refused by name and skipped in the walk. */
static void test_grep_large(void) {
    sh("mkdir -p %s/h", W);
    size_t n = 3u << 20, i;
    char *b = malloc(n + 64);
    for (i = 0; i + 64 <= n; i += 64) { memset(b + i, 'q', 63); b[i + 63] = '\n'; }
    i += (size_t)sprintf(b + i, "tail TARGET\n");
    put("h/big.log", b, i);
    size_t L = 3u << 19;   /* 1.5 MiB */
    i = (size_t)sprintf(b, "first\nearly");
    memset(b + i, 'y', L);
    i += L;
    i += (size_t)sprintf(b + i, "late\nafter TARGET\n");
    put("h/wide.txt", b, i);
    free(b);
    static const Row t[] = {
        { "hits(fs.grep('TARGET', H))", "big.log:49153,wide.txt:3", 0 },
        { "hits(fs.grep('TARGET', H + '/big.log'))", "49153", 0 },
        { "hits(fs.grep('^early', H))", "wide.txt:2", 0 },
        { "hits(fs.grep('late', H))", "", 0 },
        { "fs.grep('^early', H).matches[0].text.length < 600", "true", 0 },
    };
    Row rows[sizeof(t) / sizeof(t[0])];
    char codes[sizeof(t) / sizeof(t[0])][512];
    for (size_t k = 0; k < sizeof(t) / sizeof(t[0]); k++) {
        snprintf(codes[k], sizeof(codes[k]),
                 "var H = W + '/h'; function hits(r) { return r.matches.map(function (m) {"
                 " return (m.path.indexOf('/') < 0 ? m.path + ':' : '') + m.line; })"
                 ".sort().join(); } %s", t[k].code);
        rows[k] = t[k];
        rows[k].code = codes[k];
    }
    setenv("CCLAW_JS_HEAP_MB", "1", 1);
    run_rows(rows, sizeof(rows) / sizeof(rows[0]), 10);
    unsetenv("CCLAW_JS_HEAP_MB");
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

static char *slurp(const char *path, size_t *n) {
    FILE *f = fopen(path, "rb");
    assert(f);
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *b = malloc((size_t)len + 1);
    assert(b && fread(b, 1, (size_t)len, f) == (size_t)len);
    b[len] = '\0';
    fclose(f);
    *n = (size_t)len;
    return b;
}

/* fs.edit: file_edit's rule through fs_edit_apply. Each row starts from
 * e.txt holding "alpha\nbeta\nbeta\ngamma\n" with an old mtime; a refused
 * edit must leave its bytes and its mtime as they were. None of it existed
 * on e425e44. */
static void test_edit(void) {
    static const char *START = "alpha\nbeta\nbeta\ngamma\n";
    static const struct { const char *code, *want, *after; int want_error; } t[] = {
        { "JSON.stringify(fs.edit(P, 'alpha', 'ALPHA'))", "{\"edits\":1,\"bytes\":22}",
          "ALPHA\nbeta\nbeta\ngamma\n", 0 },
        { "fs.edit(P, [{oldText: 'alpha\\n', newText: ''}, {oldText: 'gamma', newText: 'G'}]).bytes",
          "12", "beta\nbeta\nG\n", 0 },
        { "fs.edit(P, {oldText: 'beta\\nbeta', newText: 'b'}).edits", "1", "alpha\nb\ngamma\n", 0 },
        { "fs.edit(P, 'delta', 'D')", "oldText not found; nothing was changed", NULL, 1 },
        { "fs.edit(P, 'beta', 'B')", "oldText occurs 2 times — widen the snippet", NULL, 1 },
        { "fs.edit(P, [{oldText: 'alpha', newText: 'A'}, {oldText: 'beta', newText: 'B'}])",
          "occurs 2 times (edit 2)", NULL, 1 },
        { "fs.edit(P, [{oldText: 'alpha\\nbe', newText: 'A'}, {oldText: 'ha\\nbeta\\nbeta', newText: 'B'}])",
          "edits 1 and 2 change the same text", NULL, 1 },
        { "fs.edit(P, '', 'x')", "oldText is empty", NULL, 1 },
        { "fs.edit(P, [{old: 'alpha', new: 'A'}])", "edit 1 is not {oldText, newText}", NULL, 1 },
        { "fs.edit(P, 'alpha')", "oldText and newText must be strings", NULL, 1 },
        { "fs.edit(P, [])", "no edits", NULL, 1 },
        { "fs.edit(P, Array.from({length: 33}, function (_, i) { return {oldText: 'x' + i, newText: ''}; }))",
          "too many edits", NULL, 1 },
        { "fs.edit(P, 'alpha', 'A', function () {})", "takes no callback", NULL, 1 },
        { "fs.edit(W + '/big.txt', 'q', 'r')", "over the 1 MiB an edit reads", NULL, 1 },
        { "fs.edit(W + '/nope.txt', 'q', 'r')", "nope.txt'): No such file or directory", NULL, 1 },
        { "fs.edit(W, 'q', 'r')", "Is a directory", NULL, 1 },
    };
    char p[512], big[512];
    snprintf(p, sizeof(p), "%s/e.txt", W);
    snprintf(big, sizeof(big), "%s/big.txt", W);
    char *b = malloc((1u << 20) + 2);
    memset(b, 'q', (1u << 20) + 1);
    put("big.txt", b, (1u << 20) + 1);
    free(b);
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        put("e.txt", START, strlen(START));
        struct timeval old[2] = { { 1000000000, 0 }, { 1000000000, 0 } };
        assert(utimes(p, old) == 0 && utimes(big, old) == 0);
        char code[1024];
        snprintf(code, sizeof(code), "var W = '%s', P = W + '/e.txt'; %s", W, t[i].code);
        int is_error = 0;
        char *r = qjs_eval_run(code, NULL, NULL, NULL, 10, &is_error);
        size_t n = 0;
        char *now = slurp(p, &n);
        struct stat st, bs;
        assert(stat(p, &st) == 0 && stat(big, &bs) == 0);
        int ok = r && (t[i].want_error
            ? is_error && strstr(r, t[i].want) && strcmp(now, START) == 0 &&
              st.st_mtime == 1000000000 && bs.st_mtime == 1000000000 && bs.st_size == (1 << 20) + 1
            : !is_error && strcmp(r, t[i].want) == 0 && strcmp(now, t[i].after) == 0);
        if (!ok) fprintf(stderr, "row %zu %s:\n  got  %s\n  file %s (mtime %lld)\n", i, t[i].code,
                         r ? r : "(null)", now, (long long)st.st_mtime);
        assert(ok);
        free(now);
        free(r);
    }
}

/* The body never becomes a JS value: under a 1 MB heap a file of 1 MiB less
 * a little, in characters above U+00FF (one 16-bit unit each, so 1 MB as a
 * string), is edited, where fs.readFile of it is refused for its size and a
 * ranged read of its one line, which does make the string, runs out of
 * memory. */
static void test_edit_heap(void) {
    size_t n = (1u << 20) - 64;
    char *b = malloc(n);
    for (size_t i = 0; i + 1 < n; i += 2) memcpy(b + i, "\xd0\xb6", 2);   /* U+0436 */
    memcpy(b + n / 2 - (n / 2) % 2, "MARK", 4);
    put("wide.txt", b, n);
    free(b);
    char code[512];
    snprintf(code, sizeof(code), "var P = '%s/wide.txt'; var r = fs.edit(P, 'MARK', 'DONE');"
             " var e = '', o = ''; try { fs.readFile(P) } catch (x) { e = x.message }"
             " try { fs.readFile(P, {lines: [1, 1]}) } catch (x) { o = x.message }"
             " r.bytes + ' ' + /too large/.test(e) + ' ' + /out of memory/.test(o)", W);
    setenv("CCLAW_JS_HEAP_MB", "1", 1);
    int is_error = 0;
    char *r = qjs_eval_run(code, NULL, NULL, NULL, 10, &is_error);
    unsetenv("CCLAW_JS_HEAP_MB");
    char want[64];
    snprintf(want, sizeof(want), "%zu true true", n);
    int ok = r && !is_error && strcmp(r, want) == 0;
    if (!ok) fprintf(stderr, "heap: %s\n", r ? r : "(null)");
    assert(ok);
    free(r);
    char p[512];
    snprintf(p, sizeof(p), "%s/wide.txt", W);
    size_t len = 0;
    char *now = slurp(p, &len);
    assert(len == n && memmem(now, len, "DONE", 4) && !memmem(now, len, "MARK", 4));
    free(now);
}

/* rename, copyFile, unlink, mkdir, rmdir, appendFile, exists and the
 * readdir cap: the contract of each, in one table. Each row works in its
 * own names under V. None of the verbs existed on fd5f21b. */
static void test_verbs(void) {
    sh("mkdir -p %s/v/many && cd %s/v/many && seq 1 5001 | xargs touch && "
       "truncate -s 65M %s/v/huge && printf 'old' > %s/v/keep", W, W, W, W);
    static const Row t[] = {
        { "fs.writeFile(V + '/a', 'A'); fs.rename(V + '/a', V + '/b');"
          " [fs.exists(V + '/a'), fs.readFile(V + '/b')].join()", "false,A", 0 },
        { "fs.writeFile(V + '/c', 'C'); fs.writeFile(V + '/d', 'D'); fs.rename(V + '/c', V + '/d');"
          " fs.readFile(V + '/d')", "C", 0 },
        { "fs.mkdir(V + '/rd'); fs.rename(V + '/rd', V + '/rd2'); fs.stat(V + '/rd2').isDir", "true", 0 },
        { "fs.rename(V + '/nope', V + '/x')", "fs.rename('", 1 },
        { "fs.rename(V + '/nope', V + '/x')", "nope', '", 1 },
        { "fs.rename(V + '/nope', V + '/x')", "No such file or directory", 1 },
        { "fs.writeFile(V + '/e', 'hello'); [fs.copyFile(V + '/e', V + '/f'), fs.readFile(V + '/f'),"
          " fs.readFile(V + '/e')].join()", "5,hello,hello", 0 },
        { "fs.writeFile(V + '/g', 'new'); fs.writeFile(V + '/h', 'longer old');"
          " fs.copyFile(V + '/g', V + '/h'); fs.readFile(V + '/h')", "new", 0 },
        { "fs.copyFile(V, V + '/x')", "Is a directory", 1 },
        { "fs.copyFile(V + '/nope', V + '/x')", "No such file or directory", 1 },
        { "fs.copyFile(V + '/huge', V + '/keep')", "over the 64 MiB a copy takes", 1 },
        { "fs.readFile(V + '/keep') + ' ' + fs.readdir(V).filter(function (e) {"
          " return /part$/.test(e.name); }).length", "old 0", 0 },
        { "fs.writeFile(V + '/i', 'x'); fs.unlink(V + '/i'); fs.exists(V + '/i')", "false", 0 },
        { "fs.mkdir(V + '/j'); fs.unlink(V + '/j')", "a directory — fs.rmdir", 1 },
        { "fs.unlink(V + '/nope')", "fs.unlink('", 1 },
        { "fs.mkdir(V + '/k'); fs.stat(V + '/k').isDir", "true", 0 },
        { "fs.mkdir(V + '/l'); fs.mkdir(V + '/l')", "File exists", 1 },
        { "fs.mkdir(V + '/m/n/o')", "No such file or directory", 1 },
        { "fs.mkdir(V + '/p/q/r/', {recursive: true}); fs.mkdir(V + '/p/q', {recursive: true});"
          " fs.stat(V + '/p/q/r').isDir", "true", 0 },
        { "fs.writeFile(V + '/s', ''); fs.mkdir(V + '/s/t', {recursive: true})", "Not a directory", 1 },
        { "fs.mkdir(V + '/u', {mode: 0o755})", "use nothing: the mode comes from the umask", 1 },
        { "fs.mkdir(V + '/w'); fs.rmdir(V + '/w'); fs.exists(V + '/w')", "false", 0 },
        { "fs.mkdir(V + '/y'); fs.writeFile(V + '/y/z', ''); fs.rmdir(V + '/y')", "not empty", 1 },
        { "fs.writeFile(V + '/x1', ''); fs.rmdir(V + '/x1')", "Not a directory", 1 },
        { "[fs.appendFile(V + '/ap', 'ab'), fs.appendFile(V + '/ap', new Uint8Array([99, 100])),"
          " fs.readFile(V + '/ap')].join()", "2,2,abcd", 0 },
        { "fs.appendFile(V + '/ap2', {a: 1})", "content is an object", 1 },
        { "fs.appendFile(V + '/ap3')", "content is null or undefined", 1 },
        { "fs.appendFile(V + '/nodir/f', 'x')", "fs.appendFile('", 1 },
        { "[fs.exists(V), fs.exists(V + '/nope'), fs.existsSync(V + '/keep')].join()", "true,false,true", 0 },
        { "fs.readdir(V + '/many')", "more than 5000 entries", 1 },
        { "fs.unlink(V + '/keep', function () {})", "takes no callback", 1 },
        { "fs.rename(V + '/keep')", "the path is a string", 1 },
    };
    Row rows[sizeof(t) / sizeof(t[0])];
    char codes[sizeof(t) / sizeof(t[0])][512];
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        snprintf(codes[i], sizeof(codes[i]), "var V = W + '/v'; %s", t[i].code);
        rows[i] = t[i];
        rows[i].code = codes[i];
    }
    run_rows(rows, sizeof(rows) / sizeof(rows[0]), 10);
}

int main(void) {
    TEST_INIT();
    snprintf(W, sizeof(W), "/tmp/cclaw_qjs_fs_%d", (int)getpid());
    sh("rm -rf %s && mkdir -p %s", W, W);
    RUN(test_find);
    RUN(test_grep);
    RUN(test_grep_large);
    RUN(test_grep_deadline);
    RUN(test_edit);
    RUN(test_edit_heap);
    RUN(test_verbs);
    sh("rm -rf %s", W);
    return 0;
}
