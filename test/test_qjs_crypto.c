/* SHA-256 and HMAC-SHA256 (src/sha256.c) against published vectors, and
 * the js_eval crypto global (src/qjs_crypto.c, prelude): BLAKE2b, output
 * encodings, the AWS SigV4 signing chain, the random functions, the
 * constant-time compare, crypto.hashFile on a file larger than its read
 * size, and the line that crypto never resolves a {{SECRET:...}}. The
 * sandbox's refusal of hashFile is in test_fs_code. None of this existed on
 * 199f9bc. */
#define _GNU_SOURCE
#include "test_util.h"
#include "qjs_helpers.h"
#include "sha256.h"
#include <assert.h>

#define DIR "/tmp/test_qjs_crypto_work"

static void hex(const uint8_t *d, size_t n, char *out) {
    for (size_t i = 0; i < n; i++) sprintf(out + 2 * i, "%02x", d[i]);
}

static const char *A56 = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
static const char *A112 = "abcdefghbcdefghicdefghijdefghijkefghijklfghijklmghijklmnhijklmnoijklmnopjklmnopq"
                          "klmnopqrlmnopqrsmnopqrstnopqrstu";

/* FIPS 180-4 examples and the padding edges (55, 63 and 64 bytes: one
 * block, the length spilling into a second, exactly one block), each fed
 * whole and a byte at a time; a million 'a' in uneven pieces. */
static void test_sha256_vectors(void) {
    static char a55[56], a63[64], a64[65];
    memset(a55, 'a', 55); memset(a63, 'a', 63); memset(a64, 'a', 64);
    const struct { const char *msg, *want; } t[] = {
        { "", "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855" },
        { "abc", "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad" },
        { A56, "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1" },
        { A112, "cf5b16a778af8380036ce59e7b0492370b249b11e8f07a51afac45037afee9d1" },
        { a55, "9f4390f8d30c2dd92ec9f095b65e2b9ae9b0a925a5258e241c9f1e910f734318" },
        { a63, "7d3e74a05d7db15bce4ad9ec0658ea98e3f06eeecf16b4c6fff2da457ddc2f34" },
        { a64, "ffe054fe7ae0cb6dc65c3af9b61d5209f439851db43d0ba5997337df154668eb" },
    };
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        uint8_t d[32], e[32];
        char h[65], g[65];
        sha256(t[i].msg, strlen(t[i].msg), d);
        Sha256 s;
        sha256_init(&s);
        for (size_t k = 0; t[i].msg[k]; k++) sha256_update(&s, t[i].msg + k, 1);
        sha256_final(&s, e);
        hex(d, 32, h);
        hex(e, 32, g);
        if (strcmp(h, t[i].want) || strcmp(g, t[i].want))
            fprintf(stderr, "sha256 row %zu: %s / %s\n", i, h, g);
        assert(!strcmp(h, t[i].want) && !strcmp(g, t[i].want));
    }
    static char mil[1000];
    memset(mil, 'a', sizeof(mil));
    Sha256 s;
    sha256_init(&s);
    for (size_t done = 0, k = 1; done < 1000000; k = k % 997 + 1) {
        size_t n = 1000000 - done < k ? 1000000 - done : k;
        sha256_update(&s, mil, n);
        done += n;
    }
    uint8_t d[32];
    char h[65];
    sha256_final(&s, d);
    hex(d, 32, h);
    assert(!strcmp(h, "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0"));
}

/* RFC 4231 test cases 1-7 (6 and 7: a 131-byte key, hashed first). */
static void test_hmac_vectors(void) {
    static uint8_t k0b[20], kaa[20], dd[50], k25[25], cd[50], k0c[20], kaa131[131];
    memset(k0b, 0x0b, 20); memset(kaa, 0xaa, 20); memset(dd, 0xdd, 50);
    for (int i = 0; i < 25; i++) k25[i] = (uint8_t)(i + 1);
    memset(cd, 0xcd, 50); memset(k0c, 0x0c, 20); memset(kaa131, 0xaa, 131);
    const char *m6 = "Test Using Larger Than Block-Size Key - Hash Key First";
    const char *m7 = "This is a test using a larger than block-size key and a larger than block-size"
                     " data. The key needs to be hashed before being used by the HMAC algorithm.";
    const struct { const void *k; size_t kn; const void *m; size_t mn; const char *want; } t[] = {
        { k0b, 20, "Hi There", 8, "b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7" },
        { "Jefe", 4, "what do ya want for nothing?", 28,
          "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843" },
        { kaa, 20, dd, 50, "773ea91e36800e46854db8ebd09181a72959098b3ef8c122d9635514ced565fe" },
        { k25, 25, cd, 50, "82558a389a443c0ea4cc819899f2083a85f0faa3e578f8077a2e3ff46729665b" },
        { k0c, 20, "Test With Truncation", 20, "a3b6167473100ee06e0c796c2955552b" },   /* 128 bits */
        { kaa131, 131, m6, strlen(m6), "60e431591ee0b67f0d8a26aacbf5b77f8e0bc6213728c5140546040f0ee37f54" },
        { kaa131, 131, m7, strlen(m7), "9b09ffa71b942fcb27635fbcd5b0e944bfdc63644f0713938a7f51535c3a35e2" },
    };
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        uint8_t d[32];
        char h[65];
        hmac_sha256(t[i].k, t[i].kn, t[i].m, t[i].mn, d);
        hex(d, 32, h);
        int ok = !strncmp(h, t[i].want, strlen(t[i].want));
        if (!ok) fprintf(stderr, "hmac row %zu: %s\n", i + 1, h);
        assert(ok);
    }
}

typedef struct { const char *code, *want; int err; } Row;

static void table(const char *what, const Row *t, size_t n) {
    for (size_t i = 0; i < n; i++) {
        int is_error = 0;
        char *r = qjs_eval_run(t[i].code, NULL, NULL, NULL, 10, &is_error);
        int ok = r && (t[i].err ? is_error && strstr(r, t[i].want) : !is_error && !strcmp(r, t[i].want));
        if (!ok) fprintf(stderr, "%s row %zu: %s\n  got  %s\n  want %s\n", what, i, t[i].code,
                         r ? r : "(null)", t[i].want);
        assert(ok);
        free(r);
    }
}

/* The AWS SigV4 example (IAM ListUsers, 2015-08-30): the canonical
 * request's hash, the signing key derived by chained HMACs with enc
 * 'bytes', and the signature AWS publishes. */
#define SIGV4 \
    "var K = 'wJalrXUtnFEMI/K7MDENG+bPxRfiCYEXAMPLEKEY';" \
    "function key(d, r, s) { var k = crypto.hmac('sha256', 'AWS4' + K, d, 'bytes');" \
    " k = crypto.hmac('sha256', k, r, 'bytes'); k = crypto.hmac('sha256', k, s, 'bytes');" \
    " return crypto.hmac('sha256', k, 'aws4_request', 'bytes'); }" \
    "var creq = ['GET', '/', 'Action=ListUsers&Version=2010-05-08'," \
    " 'content-type:application/x-www-form-urlencoded; charset=utf-8', 'host:iam.amazonaws.com'," \
    " 'x-amz-date:20150830T123600Z', '', 'content-type;host;x-amz-date', crypto.hash('sha256', '')].join('\\n');" \
    "var sts = ['AWS4-HMAC-SHA256', '20150830T123600Z', '20150830/us-east-1/iam/aws4_request'," \
    " crypto.hash('sha256', creq)].join('\\n');" \
    "[crypto.hash('sha256', creq), key('20120215', 'us-east-1', 'iam').toHex()," \
    " key('20150830', 'us-east-1', 'iam').toHex(), crypto.hmac('sha256', key('20150830', 'us-east-1', 'iam'), sts)].join(' ')"

static void test_js_crypto(void) {
    static const Row t[] = {
        { "crypto.hash('SHA-256', 'abc')", "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", 0 },
        { "crypto.hash('sha256', new Uint8Array([0x61, 0x62, 0x63]).buffer)",
          "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", 0 },
        { "crypto.hash('blake2b', 'abc')", "ba80a53f981c4d0d6a2797b69f12f6e94c212f14685ac4b74b12bb6fdbffa2d1"
          "7d87c5392aab792dc252d5de4533cc9518d38aa8dbf1925ab92386edd4009923", 0 },
        { "crypto.hash('blake2b-256', 'abc')", "bddd813c634239723171ef3fee98579b94964e3bb1cb3e427262c8c068d52319", 0 },
        { "crypto.hash('sha256', 'abc', 'base64')", "ungWv48Bz+pBQUDeXa4iI7ADYaOWF3qctBD/YfIAFa0=", 0 },
        { "crypto.hash('sha256', 'abc', 'base64url')", "ungWv48Bz-pBQUDeXa4iI7ADYaOWF3qctBD_YfIAFa0", 0 },
        { "var b = crypto.hash('sha256', 'abc', 'bytes'); b instanceof Uint8Array && b.length", "32", 0 },
        { "crypto.hash('sha256', '\\uD800')", "83d544ccc223c057d2bf80d3f2a32982c32c3c0db8e2674820da5064783fb097", 0 },
        { "crypto.hmac('sha256', 'Jefe', 'what do ya want for nothing?')",
          "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843", 0 },
        { SIGV4, "f536975d06c0309214f805bb90ccff089219ecd68b2577efef23edd43b7e1a59 "
          "f4780e2d9f65fa895f9c67b32ce1baf0b0d8a43505a000a1a9e090d414db404d "
          "c4afb1cc5771d871763a393e44b703571b55cc28424d1a5e86da6ed3c154a4b9 "
          "5d672d79c15b13162d9279b0855cfba6789a8edb4c82c400e06b5924a6f2b5d7", 0 },
        { "crypto.hash('sha1', 'x')", "'sha256', 'blake2b' or 'blake2b-256'", 1 },
        { "crypto.hash('md5', 'x')", "is not available", 1 },
        { "crypto.hmac('blake2b', 'k', 'x')", "'sha256' only", 1 },
        { "crypto.hash('sha256', 'x', 'latin1')", "the encoding is 'hex'", 1 },
        { "crypto.hash('sha256', {a: 1})", "a string or a Uint8Array", 1 },
        { "crypto.createHash('sha256')", "crypto.hash('sha256', data)", 1 },
        { "[crypto.timingSafeEqual('abc', 'abc'), crypto.timingSafeEqual('abc', 'abd'),"
          " crypto.timingSafeEqual('abc', 'abcd'), crypto.timingSafeEqual(new Uint8Array([97]), 'a'),"
          " crypto.timingSafeEqual('', new Uint8Array(0))].join()", "true,false,false,true,true", 0 },
        { "/^[0-9a-f]{8}-[0-9a-f]{4}-4[0-9a-f]{3}-[89ab][0-9a-f]{3}-[0-9a-f]{12}$/.test(crypto.randomUUID())"
          " && crypto.randomUUID() !== crypto.randomUUID()", "true", 0 },
        { "[crypto.randomBytes(0).length, crypto.randomBytes(65536).length].join()", "0,65536", 0 },
        { "crypto.randomBytes(65537)", "from 0 to 65536", 1 },
        { "var a = new Uint32Array(8); crypto.getRandomValues(a) === a && a.some(function (x) { return x })", "true", 0 },
        { "crypto.getRandomValues(new Float64Array(2))", "an integer typed array", 1 },
        { "crypto.getRandomValues(new Uint8Array(65537))", "at most 65536", 1 },
    };
    table("crypto", t, sizeof(t) / sizeof(t[0]));
}

/* A buffer freed or shrunk while a call is still reading its arguments is
 * refused, not read. Before this commit qjs_get_bytes took the data pointer
 * and then read byteOffset/byteLength — getters a script can define — and a
 * call with two byte arguments held the first one's pointer while the
 * second's getters ran; ab.transfer() in such a getter frees the memory, and
 * the call then hashed, compared or decoded freed heap (each row returned a
 * value where it now throws). DETACH frees `ab` from inside a getter of a
 * second, innocent-looking argument. */
#define DETACH "{buffer: new ArrayBuffer(8), byteLength: 8, get byteOffset() { ab.transfer(0); return 0 }}"

static void test_buffer_freed_mid_call(void) {
    static const Row t[] = {
        { "var ab = new ArrayBuffer(4096);"
          "crypto.hash('sha256', {buffer: ab, byteLength: 4096,"
          " get byteOffset() { ab.transfer(0); return 0 }})", "outside its buffer", 1 },
        { "var ab = new ArrayBuffer(4096);"
          "new TextDecoder().decode({buffer: ab, byteOffset: 0,"
          " get byteLength() { ab.transfer(0); return 4096 }})", "outside its buffer", 1 },
        { "var ab = new ArrayBuffer(4096); crypto.hmac('sha256', new Uint8Array(ab), " DETACH ")",
          "detached", 1 },
        { "var ab = new ArrayBuffer(4096); crypto.hmac('sha256', ab, " DETACH ")", "detached", 1 },
        { "var ab = new ArrayBuffer(4096); crypto.timingSafeEqual(new Uint8Array(ab), " DETACH ")",
          "detached", 1 },
        { "var ab = new ArrayBuffer(4096, {maxByteLength: 4096});"
          "crypto.hmac('sha256', ab, {buffer: new ArrayBuffer(8), byteLength: 8,"
          " get byteOffset() { ab.resize(16); return 0 }})", "resized", 1 },
        /* Untouched buffers still read as before, DataView included. */
        { "var u = new Uint8Array([9, 97, 98, 99, 9]);"
          "[crypto.hash('sha256', u.subarray(1, 4)), crypto.hash('sha256', new DataView(u.buffer, 1, 3))].join()",
          "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad,"
          "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", 0 },
    };
    table("freed mid-call", t, sizeof(t) / sizeof(t[0]));
}

/* hashFile streams in 16 KiB reads: a 100000-byte file hashes as its bytes
 * do. A placeholder is hashed as its text even with the secret loaded. */
static void test_hash_file_and_secrets(void) {
    FILE *f = fopen(DIR "/f.bin", "wb");
    assert(f);
    for (int i = 0; i < 100000; i++) fputc((i * 31) & 0xff, f);
    fclose(f);
    static const JsHostSecret secrets[] = { { "K", "the-real-key", "example.com" } };
    qjs_host_set_secrets(secrets, 1);
    static const Row t[] = {
        { "crypto.hashFile('sha256', '" DIR "/f.bin') === crypto.hash('sha256', fs.readFile('" DIR "/f.bin', {bytes: true}))"
          " && crypto.hashFile('blake2b', '" DIR "/f.bin', 'base64') ==="
          " crypto.hash('blake2b', fs.readFile('" DIR "/f.bin', {bytes: true}), 'base64')", "true", 0 },
        { "crypto.hashFile('sha256', '" DIR "/missing')", "crypto.hashFile('" DIR "/missing'): No such file", 1 },
        { "crypto.hashFile('sha256', '" DIR "')", "Is a directory", 1 },
        { "crypto.hmac('sha256', '{{SECRET:K}}', 'x') === crypto.hmac('sha256', '{{SECRET' + ':K}}', 'x')"
          " && crypto.hmac('sha256', '{{SECRET:K}}', 'x') !== crypto.hmac('sha256', 'the-real-key', 'x')"
          " && crypto.hash('sha256', '{{SECRET:K}}') === crypto.hash('sha256', new TextEncoder().encode('{{SECRET:K}}'))",
          "true", 0 },
    };
    table("hashFile/secrets", t, sizeof(t) / sizeof(t[0]));
    qjs_host_set_secrets(NULL, 0);
}

int main(void) {
    TEST_INIT();
    assert(system("rm -rf " DIR " && mkdir -p " DIR) == 0);
    RUN(test_sha256_vectors);
    RUN(test_hmac_vectors);
    RUN(test_js_crypto);
    RUN(test_buffer_freed_mid_call);
    RUN(test_hash_file_and_secrets);
    assert(system("rm -rf " DIR) == 0);
    return 0;
}
