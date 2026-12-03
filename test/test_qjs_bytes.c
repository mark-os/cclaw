/* Bytes in a js_eval script (src/qjs_bytes.c and the prelude): the UTF-8
 * decoder against malformed input, the encoder's lone surrogates, atob/btoa's
 * refusals, fs.readFile's byte reads, and the heap limit bounding the bytes a
 * script holds. In-process (qjs_eval_run); the sandbox's refusals of a byte
 * read are in test_fs_code through the real binary. None of TextEncoder,
 * TextDecoder, atob, btoa or {bytes:true} existed on db9e9f6. */
#define _GNU_SOURCE
#include "test_util.h"
#include "qjs_helpers.h"
#include <assert.h>
#include <sys/stat.h>

#define DIR "/tmp/test_qjs_bytes_work"

static char *run(const char *code, int *is_error) {
    return qjs_eval_run(code, NULL, NULL, NULL, 10, is_error);
}

/* want: the result exactly; or, with err set, an error containing it. */
typedef struct { const char *code, *want; int err; } Row;

static void table(const char *what, const Row *t, size_t n) {
    for (size_t i = 0; i < n; i++) {
        int is_error = 0;
        char *r = run(t[i].code, &is_error);
        int ok = r && (t[i].err ? is_error && strstr(r, t[i].want) : !is_error && !strcmp(r, t[i].want));
        if (!ok) fprintf(stderr, "%s row %zu: %s\n  got  %s\n  want %s\n", what, i, t[i].code,
                         r ? r : "(null)", t[i].want);
        assert(ok);
        free(r);
    }
}

/* Code points of new TextDecoder(...).decode(bytes), in hex. */
#define DEC(opts, hex) "var s = new TextDecoder('utf-8'" opts ").decode(Uint8Array.fromHex('" hex "'));" \
                       " Array.from(s, function (c) { return c.codePointAt(0).toString(16) }).join(' ')"

/* Maximal-subpart replacement (WHATWG Encoding, Unicode 3.9 Table 3-8): a
 * byte that cannot continue a sequence is not consumed by its U+FFFD. */
static void test_decoder_malformed(void) {
    static const Row t[] = {
        { DEC("", "41"), "41", 0 },
        { DEC("", "0041"), "0 41", 0 },                       /* a NUL is a character */
        { DEC("", "f09f9880"), "1f600", 0 },
        { DEC("", "c0af"), "fffd fffd", 0 },                  /* overlong lead */
        { DEC("", "e080af"), "fffd fffd fffd", 0 },           /* overlong three-byte */
        { DEC("", "eda080"), "fffd fffd fffd", 0 },           /* a surrogate */
        { DEC("", "f4908080"), "fffd fffd fffd fffd", 0 },    /* past U+10FFFF */
        { DEC("", "ff41"), "fffd 41", 0 },
        { DEC("", "e282"), "fffd", 0 },                       /* cut at the end: one */
        { DEC("", "e28241"), "fffd 41", 0 },                  /* the 41 is kept */
        { DEC("", "6180e2"), "61 fffd fffd", 0 },
        { DEC("", "61f18080e180c262806380bf64"), "61 fffd fffd fffd 62 fffd 63 fffd fffd 64", 0 },
        { DEC("", "efbbbf41"), "41", 0 },                     /* BOM dropped */
        { DEC(", {ignoreBOM: true}", "efbbbf41"), "feff 41", 0 },
        { DEC("", "41efbbbf"), "41 feff", 0 },                /* only a leading one */
        { DEC(", {fatal: true}", "41c3"), "invalid UTF-8 at byte 1", 1 },
        { DEC(", {fatal: true}", "c3a9"), "e9", 0 },
        { "new TextDecoder().decode()", "", 0 },
        { "new TextDecoder().decode(new Uint8Array([104,105]).buffer)", "hi", 0 },
        { "new TextDecoder().decode(new DataView(new Uint8Array([0,104,105,0]).buffer, 1, 2))", "hi", 0 },
        { "new TextDecoder().decode('hi')", "input is a Uint8Array", 1 },
        { "new TextDecoder().decode(new Uint8Array(1), {stream: true})", "streaming", 1 },
        { "new TextDecoder('latin1')", "only utf-8", 1 },
        { "new TextDecoder(' UTF8 ').encoding", "utf-8", 0 },
        { "new TextDecoder('utf-8', {fatl: true})", "unknown option 'fatl'", 1 },
    };
    table("decode", t, sizeof(t) / sizeof(t[0]));
}

/* QuickJS keeps a lone surrogate as an invalid three-byte sequence; what a
 * script gets is U+FFFD, here and in fs.writeFile's text. */
static void test_encoder(void) {
    static const Row t[] = {
        { "new TextEncoder().encode('a\\uD800b').toHex()", "61efbfbd62", 0 },
        { "new TextEncoder().encode('\\uDE00\\uD83D').toHex()", "efbfbdefbfbd", 0 },
        { "new TextEncoder().encode('\\uD83D\\uDE00').toHex()", "f09f9880", 0 },
        { "new TextEncoder().encode('\\u00e9').toHex()", "c3a9", 0 },
        { "new TextEncoder().encode().length", "0", 0 },
        { "fs.writeFile('" DIR "/s.txt', 'x\\uDC00'); fs.readFile('" DIR "/s.txt', {bytes: true}).toHex()",
          "78efbfbd", 0 },
    };
    table("encode", t, sizeof(t) / sizeof(t[0]));
}

/* atob/btoa take Latin-1 strings: bytes or a wider character would
 * otherwise go through as "1,2,3" or come back mangled. */
static void test_atob_btoa(void) {
    static const Row t[] = {
        { "btoa('hi\\xff')", "aGn/", 0 },
        { "Array.from(atob('aGn/'), function (c) { return c.charCodeAt(0) }).join()", "104,105,255", 0 },
        { "atob(' aGk ')", "hi", 0 },
        { "atob('aGk')", "hi", 0 },
        { "btoa(new Uint8Array([1,2]))", "u8.toBase64()", 1 },
        { "btoa('\\u20ac')", "out of Latin-1 range", 1 },
        { "try { atob('a!') } catch (e) { e instanceof SyntaxError }", "true", 0 },
    };
    table("atob/btoa", t, sizeof(t) / sizeof(t[0]));
}

static void put(const char *name, const char *data, size_t n) {
    char p[256];
    snprintf(p, sizeof(p), "%s/%s", DIR, name);
    FILE *f = fopen(p, "wb");
    assert(f);
    assert(fwrite(data, 1, n, f) == n);
    fclose(f);
}

#define RF(path, opts) "fs.readFile('" DIR "/" path "', " opts ")"

static void test_read_bytes(void) {
    put("b.bin", "AB\0CD", 5);
    put("empty", "", 0);
    static const Row t[] = {
        { RF("b.bin", "{bytes: true}") ".toHex()", "4142004344", 0 },
        { RF("b.bin", "{bytes: true, offset: 2, length: 2}") ".toHex()", "0043", 0 },
        { RF("b.bin", "{bytes: true, offset: 3, length: 99}") ".toHex()", "4344", 0 },
        { RF("b.bin", "{bytes: true, offset: 5}") ".length", "0", 0 },
        { RF("b.bin", "{bytes: true, offset: 9e9}") ".length", "0", 0 },
        { RF("empty", "{bytes: true}") " instanceof Uint8Array", "true", 0 },
        { "fs.readFile('/proc/self/status', {bytes: true}).length > 0", "true", 0 },
        { RF("b.bin", "{bytes: true, offset: -1}"), "offset must be 0 or more", 1 },
        { RF("b.bin", "{bytes: true, length: 1.5}"), "length must be a whole number", 1 },
        { RF("b.bin", "{offset: 1}"), "offset goes with bytes:true", 1 },
        { RF("b.bin", "{bytes: true, lines: [1, 2]}"), "cannot be combined with lines", 1 },
        { RF("b.bin", "{encoding: 'base64'}"), "{bytes:true} returns a Uint8Array", 1 },
        { RF("b.bin", "'hex'"), "not supported", 1 },
        { RF("b.bin", "{encoding: 'utf8'}") ".length", "5", 0 },
        { RF("nope", "{bytes: true}"), "No such file", 1 },
    };
    table("readFile bytes", t, sizeof(t) / sizeof(t[0]));
}

/* Every Uint8Array handed to a script is js_malloc'd, so the heap cap bounds
 * the bytes it can hold: 64 slices of 256 KiB do not fit in 2 MB. With
 * malloc'd buffers (JS_NewArrayBuffer does not count those) this loop would
 * hold 16 MiB and succeed. A whole read past the cap names the slice. */
static void test_heap_bounds_bytes(void) {
    char p[256];
    snprintf(p, sizeof(p), "%s/big.bin", DIR);
    FILE *f = fopen(p, "wb");
    assert(f);
    static char chunk[65536];
    for (int i = 0; i < 48; i++) assert(fwrite(chunk, 1, sizeof(chunk), f) == sizeof(chunk));
    fclose(f);
    setenv("CCLAW_JS_HEAP_MB", "2", 1);
    static const Row t[] = {
        { "var a = []; for (var i = 0; i < 64; i++) a.push(" RF("big.bin", "{bytes: true, length: 262144}") "); a.length",
          "out of memory", 1 },
        { RF("big.bin", "{bytes: true}"), "{bytes:true, offset, length}", 1 },
        { RF("big.bin", "{bytes: true, offset: 3000000, length: 65536}") ".length", "65536", 0 },
    };
    table("heap", t, sizeof(t) / sizeof(t[0]));
    unsetenv("CCLAW_JS_HEAP_MB");
}

int main(void) {
    TEST_INIT();
    assert(system("rm -rf " DIR " && mkdir -p " DIR) == 0);
    RUN(test_decoder_malformed);
    RUN(test_encoder);
    RUN(test_atob_btoa);
    RUN(test_read_bytes);
    RUN(test_heap_bounds_bytes);
    assert(system("rm -rf " DIR) == 0);
    return 0;
}
