/* Coverage for the qjs_host_eval.c natives that reach the JS engine via
 * js_eval: fs.readFile/writeFile/readdir/stat/lstat/cwd, console.log
 * capture, and templates/js_prelude.js: its teaching errors (missing Node
 * globals, namespace members, unknown options) and its API_SPEC checked
 * against the real bindings. Runs the js leaf in-process (host
 * mode, no fork), the same entry point test_tool_js.c uses. */
#define _GNU_SOURCE
#include "test_util.h"
#include "qjs_helpers.h"
#include <assert.h>
#include <sys/stat.h>

static const char *WORK_DIR = "/tmp/test_qjs_host_eval_work";

static void cleanup(void) {
    char cmd[256];
    snprintf(cmd, sizeof(cmd), "rm -rf %s", WORK_DIR);
    if (system(cmd) != 0) { /* best effort */ }
}

static void setup(void) {
    cleanup();
    char cmd[256];
    /* rd/ is dedicated to the readdir test, so it sees only its own files. */
    snprintf(cmd, sizeof(cmd), "mkdir -p %s/rd/subdir", WORK_DIR);
    assert(system(cmd) == 0);
}

/* `code` is a JSON string literal. want_error: the result must start with
 * "error:" and contain `want`; otherwise it must equal `want`. */
static void expect(const char *code, const char *want, int want_error) {
    char args[1600];
    snprintf(args, sizeof(args), "{\"code\":%s}", code);
    char *r = test_js_eval_run_json(args);
    int ok = r && (want_error ? strncmp(r, "error:", 6) == 0 && strstr(r, want)
                              : strcmp(r, want) == 0);
    if (!ok) fprintf(stderr, "code %s: got %s, want %s\n", code, r ? r : "(null)", want);
    assert(ok);
    free(r);
}

static void write_file(const char *path, const char *s) {
    FILE *f = fopen(path, "w");
    assert(f);
    fputs(s, f);
    fclose(f);
}

static void test_fs(void) {
    char path[512], link[512], code[1400], cwd[512], old_cwd[512];
    snprintf(path, sizeof(path), "%s/hello.txt", WORK_DIR);
    snprintf(code, sizeof(code),
        "\"var w = fs.writeFile('%s', 'hello'); var r = fs.readFile('%s'); w + '|' + r\"",
        path, path);
    expect(code, "5|hello", 0);
    expect("\"fs.readFile('/tmp/test_qjs_host_eval_missing_xyz')\"", "No such file", 1);

    snprintf(code, sizeof(code), "\"var r = fs.stat('%s'); r.size + '|' + r.isDir\"", path);
    expect(code, "5|false", 0);
    snprintf(code, sizeof(code), "\"fs.stat('%s').isDir\"", WORK_DIR);
    expect(code, "true", 0);

    snprintf(link, sizeof(link), "%s/hello.link", WORK_DIR);
    assert(symlink(path, link) == 0);
    snprintf(code, sizeof(code), "\"fs.lstat('%s').isLink\"", link);
    expect(code, "true", 0);

    char f[600];
    snprintf(f, sizeof(f), "%s/rd/a.txt", WORK_DIR);
    write_file(f, "x");
    snprintf(f, sizeof(f), "%s/rd/b.txt", WORK_DIR);
    write_file(f, "y");
    snprintf(code, sizeof(code),
        "\"var r = fs.readdir('%s/rd'); var names = []; "
        "for (var i = 0; i < r.length; i++) names.push(r[i].name + ':' + r[i].type); "
        "names.sort(); names.join(',')\"", WORK_DIR);
    expect(code, "a.txt:file,b.txt:file,subdir:dir", 0);
    expect("\"fs.readdir('/tmp/test_qjs_host_eval_missing_dir')\"", "No such file", 1);

    /* WORK_DIR may itself be a symlink (e.g. macOS /tmp): compare against
     * what getcwd() resolves to. */
    assert(getcwd(old_cwd, sizeof(old_cwd)));
    assert(chdir(WORK_DIR) == 0);
    assert(getcwd(cwd, sizeof(cwd)));
    expect("\"fs.cwd()\"", cwd, 0);
    assert(chdir(old_cwd) == 0);
}

/* fs.writeFile writes what it is given or refuses it. In the field a
 * Uint8Array was written as the 14 characters "65,66,255,0,16" and reported
 * success; an object became "[object Object]". want == NULL: refused, and
 * the file left as it was. */
static void test_write_bytes(void) {
    static const struct { const char *content, *want; size_t len; } cases[] = {
        { "new Uint8Array([0x41,0x42,0xFF,0x00,0x10])", "AB\xff\x00\x10", 5 },
        { "new Uint8Array([1,2,3,4,5]).subarray(1,3)",  "\x02\x03", 2 },
        { "new DataView(new Uint8Array([9,8,7,6]).buffer, 2, 2)", "\x07\x06", 2 },
        { "new Uint8Array([0x61,0x62]).buffer",         "ab", 2 },
        { "'h\\u00e9'",                                 "h\xc3\xa9", 3 },
        { "42",                                         "42", 2 },
        { "({a:1})",                                    NULL, 0 },
        { "[1,2]",                                      NULL, 0 },
        { "undefined",                                  NULL, 0 },
    };
    char path[512], code[1024];
    snprintf(path, sizeof(path), "%s/bytes.bin", WORK_DIR);
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        write_file(path, "old");
        snprintf(code, sizeof(code), "\"fs.writeFile('%s', %s)\"", path, cases[i].content);
        char want_n[24];
        snprintf(want_n, sizeof(want_n), "%zu", cases[i].len);
        if (cases[i].want) expect(code, want_n, 0);
        else expect(code, "fs.writeFile", 1);
        char got[64] = "";
        FILE *f = fopen(path, "rb");
        assert(f);
        size_t n = fread(got, 1, sizeof(got), f);
        fclose(f);
        int ok = cases[i].want ? n == cases[i].len && memcmp(got, cases[i].want, n) == 0
                               : n == 3 && memcmp(got, "old", 3) == 0;
        if (!ok) fprintf(stderr, "row %zu: %zu bytes on disk\n", i, n);
        assert(ok);
    }
}

/* fs.readFile reads what a whole read can hold, and refuses the rest at
 * once. On 0982390 the FIFO row blocked forever in open(), the directory
 * row returned "", /proc/self/status came back "" (sized by ftell), and a
 * file of any size was read into the heap. The cap is 2 MiB, or a quarter
 * of the heap when that is less, never under 512 KiB. heap: CCLAW_JS_HEAP_MB
 * (NULL = default 8). want_error: the result is an error containing want. */
static void test_read_whole(void) {
    static const struct { const char *file, *heap, *code, *want; int want_error; } t[] = {
        { "fifo",      NULL, "fs.readFile(P)",                   "not a regular file", 1 },
        { "",          NULL, "fs.readFile(P)",                   "Is a directory", 1 },
        { "/proc/self/status", NULL, "/^Name:/.test(fs.readFile(P))", "true", 0 },
        { "600k.txt",  NULL, "fs.readFile(P).length",            "614400", 0 },
        { "600k.txt",  "1",  "fs.readFile(P)",                   "at most 512 KiB", 1 },
        { "600k.txt",  "2",  "fs.readFile(P)",                   "at most 512 KiB", 1 },
        { "3m.txt",    NULL, "fs.readFile(P)",                   "3145728 bytes", 1 },
        { "3m.txt",    "64", "fs.readFile(P)",                   "at most 2048 KiB", 1 },
        /* the cap is not the callback's err: it throws either way */
        { "3m.txt",    NULL, "fs.readFile(P, function(){})",     "too large", 1 },
    };
    char p[512], cmd[700], code[900];
    snprintf(p, sizeof(p), "%s/fifo", WORK_DIR);
    assert(mkfifo(p, 0600) == 0);
    snprintf(cmd, sizeof(cmd), "head -c 614400 /dev/zero > %s/600k.txt && "
             "head -c 3145728 /dev/zero > %s/3m.txt", WORK_DIR, WORK_DIR);
    assert(system(cmd) == 0);
    alarm(10);   /* the FIFO row hangs on the old code: fail here, not at make's wrapper */
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        if (t[i].file[0] == '/') snprintf(p, sizeof(p), "%s", t[i].file);
        else snprintf(p, sizeof(p), "%s%s%s", WORK_DIR, t[i].file[0] ? "/" : "", t[i].file);
        if (t[i].heap) setenv("CCLAW_JS_HEAP_MB", t[i].heap, 1);
        else unsetenv("CCLAW_JS_HEAP_MB");
        snprintf(code, sizeof(code), "\"var P = '%s'; %s\"", p, t[i].code);
        expect(code, t[i].want, t[i].want_error);
    }
    alarm(0);
    unsetenv("CCLAW_JS_HEAP_MB");
}

/* Run code in-process with CCLAW_JS_HEAP_MB = heap (NULL: default 8). */
static char *run_heap(const char *code, const char *heap, int timeout, int *is_error) {
    if (heap) setenv("CCLAW_JS_HEAP_MB", heap, 1);
    else unsetenv("CCLAW_JS_HEAP_MB");
    *is_error = 0;
    char *r = qjs_eval_run(code, NULL, NULL, NULL, timeout, is_error);
    unsetenv("CCLAW_JS_HEAP_MB");
    return r;
}

static void write_bytes(const char *name, const char *data, size_t n) {
    char p[512];
    snprintf(p, sizeof(p), "%s/%s", WORK_DIR, name);
    FILE *f = fopen(p, "wb");
    assert(f && fwrite(data, 1, n, f) == n);
    fclose(f);
}

/* Reading lines without holding the file: {lines:[from, to]} returns those
 * lines as they are in the file; fs.eachLine calls fn per line without its
 * newline and stops on false. split.txt puts a 3-byte character across the
 * 64 KiB chunk boundary; long.txt has a first line over 1 MiB, which a range
 * past it skips without holding. Each row's code sees P (CRLF, no trailing
 * newline), S and L as paths. want_error: an error containing want. Neither
 * call existed on ab5452d. */
static void test_lines(void) {
    static const struct { const char *code, *want; int want_error; } t[] = {
        { "fs.readFile(P, {lines:[1,1]}) === 'one\\r\\n'", "true", 0 },
        { "fs.readFile(P, {lines:[3,3]})", "three", 0 },
        { "JSON.stringify(fs.readFile(P, {lines:[2,3]}))", "\"two\\nthree\"", 0 },
        { "JSON.stringify(fs.readFile(P, {lines:[4,5]}))", "\"\"", 0 },
        { "fs.readFile(P, {lines:[1,99]}) === fs.readFile(P)", "true", 0 },
        { "var a = []; fs.eachLine(P, function (l, n) { a.push(n + ':' + l) }) + ' ' + a",
          "3 1:one,2:two,3:three", 0 },
        { "var a = []; fs.eachLine(P, function (l, n) { a.push(l) }, {from: 2}) + ' ' + a",
          "2 two,three", 0 },
        { "var a = []; fs.eachLine(P, function (l, n) { a.push(l); return n < 2 }) + ' ' + a",
          "2 one,two", 0 },
        { "fs.eachLine(P, function () { return 0 }) + fs.eachLine(P, function () { return null })",
          "6", 0 },
        { "fs.eachLine(P, function () {}, {from: 9})", "0", 0 },
        { "var l = fs.readFile(S, {lines:[1,1]}); l.length + ' ' + l.charCodeAt(65534)",
          "65536 8364", 0 },
        { "var c = []; fs.eachLine(S, function (l) { c.push(l.length, l.charCodeAt(l.length - 1)) }); c",
          "[65535,8364,6,100]", 0 },
        { "fs.readFile(L, {lines:[2,2]}).trim()", "after", 0 },
        { "var x; fs.readFile(P, {lines:[3,3]}, function (e, r) { x = r }); x", "three", 0 },
        { "var x; fs.readFile(P, 'utf8', function (e, r) { x = r.length }); x", "14", 0 },
        { "fs.eachLine(L, function () {})", "line 1 is past 1024 KiB", 1 },
        { "fs.readFile(L, {lines:[1,1]})", "line 1 is past 1024 KiB", 1 },
        { "fs.readFile(P, {lines:[1,2001]})", "at most 2000", 1 },
        { "fs.readFile(P, {lines:[0,2]})", "lines must be [from, to]", 1 },
        { "fs.readFile(P, {lines:[3,2]})", "lines must be [from, to]", 1 },
        { "fs.readFile(P, {lines:[1.5,2]})", "lines must be [from, to]", 1 },
        { "fs.readFile(P, {lines:'1-2'})", "lines must be [from, to]", 1 },
        { "fs.readFile(P, {range:[1,2]})", "use lines: [from, to]", 1 },
        { "fs.readFile(P, {lines:[1,2], parse:'json'})", "cannot be combined with lines", 1 },
        { "fs.eachLine(P, {from: 2})", "fn must be a function", 1 },
        { "fs.eachLine(P, function () {}, function () {})", "third argument is options", 1 },
        { "fs.eachLine(P, function () {}, {start: 2})", "use from", 1 },
        { "fs.eachLine(P, function () {}, {from: 0})", "third argument is options", 1 },
        { "fs.eachLine(P + '.missing', function () {})", "No such file", 1 },
    };
    write_bytes("lines.txt", "one\r\ntwo\nthree", strlen("one\r\ntwo\nthree"));
    char *split = malloc(65536 + 8);
    memset(split, 'a', 65534);
    memcpy(split + 65534, "\xe2\x82\xac\nsecond", 10);   /* the euro sign straddles byte 65536 */
    write_bytes("split.txt", split, 65544);
    free(split);
    size_t big = (1u << 20) + 100;
    char *lng = malloc(big + 7);
    memset(lng, 'z', big);
    memcpy(lng + big, "\nafter\n", 7);
    write_bytes("long.txt", lng, big + 7);
    free(lng);
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        char code[1024];
        snprintf(code, sizeof(code), "var P = '%s/lines.txt', S = '%s/split.txt',"
                 " L = '%s/long.txt'; %s", WORK_DIR, WORK_DIR, WORK_DIR, t[i].code);
        int is_error;
        char *r = run_heap(code, NULL, 10, &is_error);
        int ok = r && (t[i].want_error ? is_error && strstr(r, t[i].want)
                                       : !is_error && strcmp(r, t[i].want) == 0);
        if (!ok) fprintf(stderr, "row %zu %s: got %s\n", i, t[i].code, r ? r : "(null)");
        assert(ok);
        free(r);
    }
}

/* What fn throws comes out of fs.eachLine as it was thrown, located at the
 * user's line; a slow fn over a long file ends at the call's deadline with
 * the located timeout, not the broker's kill. */
static void test_each_line_errors(void) {
    char code[1024], path[512], cmd[700];
    snprintf(path, sizeof(path), "%s/many.txt", WORK_DIR);
    snprintf(cmd, sizeof(cmd), "seq 1 200000 > %s", path);
    assert(system(cmd) == 0);
    snprintf(code, sizeof(code),
        "var n = 0;\n"
        "fs.eachLine('%s', function (l) {\n"
        "    if (l === '2') throw new Error('boom ' + l);\n"
        "});", path);
    int is_error;
    char *r = run_heap(code, NULL, 10, &is_error);
    int ok = r && is_error && strstr(r, "Error: boom 2") && strstr(r, "line 3");
    if (!ok) fprintf(stderr, "throw: %s\n", r ? r : "(null)");
    assert(ok);
    free(r);
    snprintf(code, sizeof(code),
        "fs.eachLine('%s', function (l) {\n"
        "    for (var i = 0; i < 100000; i++) {}\n"
        "});", path);
    int64_t t0 = qjs_now_ms();
    r = run_heap(code, NULL, 2, &is_error);   /* a 2 s call: its deadline is at 1 s */
    int64_t took = qjs_now_ms() - t0;
    ok = r && is_error && strstr(r, "timed out") && strstr(r, "line ") && took < 1900;
    if (!ok) fprintf(stderr, "deadline (%lld ms): %s\n", (long long)took, r ? r : "(null)");
    assert(ok);
    free(r);
}

/* {parse:'json'} builds the value from the file's bytes: no JS string of the
 * text. A document with one character above U+00FF, which JSON.parse of the
 * text cannot parse under a 2 MB heap (the string is 16-bit, then turned back
 * into UTF-8 beside it), parses under the same heap. A file far larger than
 * the heap reads by range and by fs.eachLine under it too. A syntax error
 * says where and names the path. */
static void test_parse_and_parts(void) {
    char path[512], code[1024], cmd[700];
    snprintf(path, sizeof(path), "%s/m.json", WORK_DIR);
    FILE *f = fopen(path, "w");
    assert(f);
    fputc('[', f);
    for (int i = 0; i < 1600; i++) {
        fprintf(f, "%s{\"id\":%d,\"name\":\"%s\",\"text\":\"", i ? "," : "", i,
                i ? "item" : "\xc4\x81");
        for (int k = 0; k < 200; k++) fputc('x', f);
        fputs("\"}", f);
    }
    fputc(']', f);
    fclose(f);
    snprintf(path, sizeof(path), "%s/big.txt", WORK_DIR);
    snprintf(cmd, sizeof(cmd), "seq -f 'line %%07g ........................................"
             "..................................................' 1 160000 > %s", path);
    assert(system(cmd) == 0);   /* 16 MB, eight times the heap */
    write_bytes("bad.json", "{\"a\": [1,\n 2,}", strlen("{\"a\": [1,\n 2,}"));
    static const struct { const char *code, *heap, *want; int want_error; } t[] = {
        { "JSON.parse(fs.readFile(W + '/m.json')).length", "2", "out of memory", 1 },
        { "var v = fs.readFile(W + '/m.json', {parse:'json'}); v.length + ' ' + v[0].name.charCodeAt(0)",
          "2", "1600 257", 0 },
        { "fs.readFile(W + '/big.txt', {lines:[150000,150001]}).slice(0, 13)", "2", "line 0150000 ", 0 },
        { "var t = 0; fs.eachLine(W + '/big.txt', function (l) { t += l.length }) + ' ' + t",
          "2", "160000 16480000", 0 },
        { "fs.readFile(W + '/bad.json', {parse:'json'})", NULL,
          "bad.json'): not valid JSON: unexpected token: '}' at line 2 col 4", 1 },
        { "fs.readFile(W + '/bad.json', {parse:'yaml'})", NULL, "accepts only 'json'", 1 },
        { "fs.readFile(W + '/big.txt', {parse:'json'})", NULL, "too large to parse whole", 1 },
        { "fs.readFile(W + '/big.txt')", NULL, "fs.readFile(path, {lines:[from, to]})", 1 },
    };
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        snprintf(code, sizeof(code), "var W = '%s'; %s", WORK_DIR, t[i].code);
        int is_error;
        char *r = run_heap(code, t[i].heap, 20, &is_error);
        int ok = r && (t[i].want_error ? is_error && strstr(r, t[i].want)
                                       : !is_error && strcmp(r, t[i].want) == 0);
        if (!ok) fprintf(stderr, "row %zu %s: got %.300s\n", i, t[i].code, r ? r : "(null)");
        assert(ok);
        free(r);
    }
}

/* ~500KB generated JSON string: would OOM on the old 1MB heap. */
static void test_large_json_parse(void) {
    expect("\"var s = '['; for(var i=0;i<10000;i++) s += '{\\\"x\\\":'+i+'},'; "
           "s = s.slice(0,-1) + ']'; JSON.parse(s).length\"", "10000", 0);
}

static void test_console_capture(void) {
    static const struct { const char *code, *want; } cases[] = {
        { "\"console.log('answer', 42)\"", "answer 42" },
        /* The driver joins with a real newline, not "\\n". */
        { "\"console.log('one'); console.log('two')\"", "one\ntwo" },
        { "\"console.log({a:1})\"", "{\"a\":1}" },
        /* Rendered as a result would be: an Error by its message, and a
         * cyclic object logged rather than thrown out of the script. */
        { "\"console.log(new Error('e'))\"", "Error: e" },
        { "\"var c={}, t='ok'; c.c=c; try { console.log(c) } catch (e) { t='threw' }"
          " __console_buf.length = 0; t\"", "ok" },
        { "\"console.warn('w'); console.error('e')\"", "w\ne" },
        { "\"print('via print')\"", "via print" },
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
        expect(cases[i].code, cases[i].want, 0);
}

/* A wrong guess fails loud at the caller's line, naming the right call:
 * missing Node/browser globals, a member a namespace lacks, an option a call
 * does not take. Before templates/js_prelude.js, fs.exists (then missing) failed as "not a
 * function" and an unknown option ({data:...}, {maxTokens:...}) was silently
 * ignored. want == NULL rows are correct calls that must not be refused: an
 * option C reads that the table forgot would break working scripts. Port 1
 * refuses at once and LLM has no bridge here, so these fail later, in C. */
static void test_prelude_traps(void) {
    static const struct { const char *code, *want; } cases[] = {
        { "require('fs')", "require" },
        { "process.env.X", "process.env" },
        { "process.cwd", "fs.cwd" },
        { "process.argv", "process.argv" },
        { "process.exit", "process.exit" },
        { "process.platform", "process.platform" },
        { "module.exports", "module.exports" },
        { "module.exports = 1", "module.exports" },
        { "fetch('http://x/')", "http_request" },
        { "Buffer.from('x')", "Buffer" },
        { "setTimeout(function(){}, 1)", "event loop" },
        { "fs.rm('x')", "fs.unlink" },
        { "fs.edit('x', 'a', 'b')", "file_edit" },
        { "fs.readfile('x')", "fs.readFile" },
        { "XML.stringify({})", "parse" },
        { "http_request('http://127.0.0.1:1/', {data: 'x'})", "body" },
        { "http_request('http://127.0.0.1:1/', {nonsense: 1})", "nonsense" },
        { "LLM('p', {maxTokens: 1})", "max_tokens" },
        { "http_request('http://127.0.0.1:1/', {method: 'POST', headers: {a: 'b'},"
          " body: 'x', timeout: 1, markdownify: true, save_to: 'f', max_bytes: 9}).status",
          NULL },
        { "try { LLM('p', {system: 's', model: 'm', purpose: 'chat', max_tokens: 1,"
          " temperature: 0, timeout: 1, images: [], extra: {}, full: true}) }"
          " catch (e) { /not available/.test(e.message) ? 'refused in C' : e.message }",
          NULL },
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        int is_error = 0;
        char *r = qjs_eval_run(cases[i].code, NULL, NULL, NULL, 10, &is_error);
        int ok = r && (cases[i].want
            ? is_error && strstr(r, cases[i].want) && strstr(r, "line 1 col") &&
              (strstr(r, "not available") || strstr(r, "unknown option"))
            : !is_error && (!strcmp(r, "-1") || !strcmp(r, "refused in C")));
        if (!ok) fprintf(stderr, "row %zu %s: got %s\n", i, cases[i].code, r ? r : "(null)");
        assert(ok);
        free(r);
    }
}

/* help() is generated from API_SPEC, so the table is checked against the
 * bindings through it: every name help() lists (and each one's "also bound
 * as") is a bound function, and every global or namespace member the host
 * adds over a bare QuickJS context is something help() knows — a row, or a
 * "not available" pointer. Internal "__" names are exempt. An unlisted
 * binding, or a row for something no longer bound, fails here: drift between
 * help and reality is the bug the table exists to prevent. The db.* rows are
 * the methods of a handle sqlite() returns, checked the same way both ways. */
static void test_api_spec_matches_bindings(void) {
    QjsRuntime *q = qjs_runtime_create(8u << 20);
    JSContext *bare = qjs_context_create(q);
    char *base = qjs_eval_to_string(bare,
        "JSON.stringify(Object.getOwnPropertyNames(globalThis))", "<bare>");
    assert(base);
    JS_FreeContext(bare);
    qjs_runtime_destroy(q);

    static const char *WALK =
        "(function (bare) { var bad = [];\n"
        "function known(n) { return !/^help: no /.test(help(n)); }\n"
        "var db = sqlite(':memory:');\n"
        "function at(n) { return n.split('.').reduce(function (o, k) {\n"
        "  return o != null && k in Object(o) ? o[k] : undefined; }, n.slice(0, 3) === 'db.' ? {db: db} : globalThis); }\n"
        "Object.getOwnPropertyNames(Object.getPrototypeOf(db)).forEach(function (k) {\n"
        "  if (!known('db.' + k)) bad.push('bound, not listed: db.' + k); });\n"
        "var listed = help().split('\\n').filter(function (l) { return l.slice(0, 2) === '  '; })\n"
        "  .map(function (l) { return l.match(/^  ([\\w$.]+)/)[1]; });\n"
        "if (listed.length < 10) bad.push('help() lists only ' + listed.length);\n"
        "listed.forEach(function (n) {\n"
        "  var also = (help(n).match(/^also bound as: (.*)$/m) || [0, ''])[1];\n"
        "  [n].concat(also ? also.split(', ') : []).forEach(function (m) {\n"
        "    if (typeof at(m) !== 'function') bad.push('listed, not bound: ' + m); }); });\n"
        "Object.getOwnPropertyNames(globalThis).forEach(function (g) {\n"
        "  if (bare.indexOf(g) >= 0 || g.slice(0, 2) === '__') return;\n"
        "  if (!known(g)) return bad.push('bound, not listed: ' + g);\n"
        "  var v = globalThis[g];\n"
        "  if (v && typeof v === 'object' && !/not available/.test(help(g)))\n"
        "    Object.keys(v).forEach(function (k) {\n"
        "      if (!known(g + '.' + k)) bad.push('bound, not listed: ' + g + '.' + k); });\n"
        "});\n"
        "return bad.length ? bad.join('; ') : 'ok'; })(%s)";
    char *code = NULL;
    assert(asprintf(&code, WALK, base) > 0);
    int is_error = 0;
    char *r = qjs_eval_run(code, NULL, NULL, NULL, 10, &is_error);
    if (!r || strcmp(r, "ok")) fprintf(stderr, "drift: %s\n", r ? r : "(null)");
    assert(r && !strcmp(r, "ok") && !is_error);
    free(r);
    free(code);
    free(base);
}

/* Heap cap: env → the limit the eval actually gets. Overflow the heap by a
 * wide margin so the OOM is decisive wherever it lands, then read the limit
 * back out of the hint. The hint has to quote the live cap: a stale number
 * tells the agent to shrink input that would have fit, or to retry input
 * that never will. Each row runs the heap dry, so keep the caps small; the
 * 512MB upper clamp is left to review rather than spending 15s filling it. */
static void test_heap_hint(void) {
    static const struct { const char *env, *want; } cases[] = {
        { NULL, "limit is 8MB" },
        { "2", "limit is 2MB" },
        { "nonsense", "limit is 8MB" },
        { "0", "limit is 8MB" },   /* clamped low */
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        if (cases[i].env) setenv("CCLAW_JS_HEAP_MB", cases[i].env, 1);
        else unsetenv("CCLAW_JS_HEAP_MB");
        /* 1MB per iteration: overflows any cap in a few hundred steps, and
         * stays far under both the instruction limit and QuickJS's max string
         * length (which a doubling string hits first, "string too long"). */
        char *r = test_js_eval_run_json(
            "{\"code\":\"var a=[]; for(;;) a.push(new Array(1000000).join('x')); a.length\"}");
        int ok = r && strstr(r, "out of memory") && strstr(r, cases[i].want);
        if (!ok) fprintf(stderr, "row %zu (env %s): %s\n", i,
                         cases[i].env ? cases[i].env : "unset", r ? r : "(null)");
        assert(ok);
        free(r);
    }
    unsetenv("CCLAW_JS_HEAP_MB");
}

/* sleep(ms) waits, and refuses at once — without sleeping into the kill —
 * a wait longer than the time left before the call's deadline. sleep did
 * not exist on a692df7. */
static void test_sleep(void) {
    static const struct { const char *code, *want; int timeout, err; int64_t min_ms, max_ms; } t[] = {
        { "sleep(120); 'done'", "done", 10, 0, 115, 2000 },
        { "sleep(0); 'zero'", "zero", 10, 0, 0, 1000 },
        { "sleep(5000)", "ms are left before this call's timeout", 2, 1, 0, 500 },
        { "try { sleep(5000) } catch (e) { e instanceof RangeError }", "true", 2, 0, 0, 500 },
        { "sleep('1')", "ms is a number of milliseconds", 10, 1, 0, 500 },
        { "sleep(-1)", "ms is a number of milliseconds", 10, 1, 0, 500 },
        { "sleep(NaN)", "ms is a number of milliseconds", 10, 1, 0, 500 },
    };
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        int is_error = 0;
        int64_t t0 = qjs_now_ms();
        char *r = qjs_eval_run(t[i].code, NULL, NULL, NULL, t[i].timeout, &is_error);
        int64_t took = qjs_now_ms() - t0;
        int ok = r && (t[i].err ? is_error && strstr(r, t[i].want)
                                : !is_error && !strcmp(r, t[i].want)) &&
                 took >= t[i].min_ms && took < t[i].max_ms;
        if (!ok) fprintf(stderr, "row %zu %s (%lld ms): %s\n", i, t[i].code, (long long)took,
                         r ? r : "(null)");
        assert(ok);
        free(r);
    }
}

int main(void) {
    TEST_INIT();
    setup();
    RUN(test_fs);
    RUN(test_write_bytes);
    RUN(test_read_whole);
    RUN(test_lines);
    RUN(test_each_line_errors);
    RUN(test_parse_and_parts);
    RUN(test_large_json_parse);
    RUN(test_console_capture);
    RUN(test_prelude_traps);
    RUN(test_api_spec_matches_bindings);
    RUN(test_sleep);
    RUN(test_heap_hint);
    cleanup();
    return 0;
}
