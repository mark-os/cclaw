/* Arena: the per-call scratch allocator. What can go wrong is two live
 * allocations sharing bytes, a misaligned pointer (a bus error on ARMv5), or
 * a block lost or freed twice — the last is what the ASan run is for. */
#define _POSIX_C_SOURCE 200809L
#include "arena.h"
#include "test_util.h"
#include <assert.h>
#include <stdint.h>

static int aligned(const void *p) {
    return (uintptr_t)p % _Alignof(max_align_t) == 0;
}

static int all_bytes(const unsigned char *p, size_t n, unsigned char want) {
    for (size_t i = 0; i < n; i++)
        if (p[i] != want) return 0;
    return 1;
}

/* Every size is max-aligned and zeroed, the odd ones included, so a struct
 * allocated after a 1-byte string is still usable. */
static void test_alignment_and_zero(void) {
    static const size_t SIZES[] = { 0, 1, 2, 3, 7, 8, 9, 15, 16, 17, 31, 33,
                                    255, 4096, ARENA_BLOCK_SIZE - 1,
                                    ARENA_BLOCK_SIZE, ARENA_BLOCK_SIZE + 1 };
    Arena a = {0};
    void *prev = NULL;
    for (size_t i = 0; i < sizeof(SIZES) / sizeof(SIZES[0]); i++) {
        unsigned char *p = arena_alloc(&a, SIZES[i]);
        assert(p && aligned(p) && p != prev);
        assert(all_bytes(p, SIZES[i], 0));
        memset(p, 0xAA, SIZES[i]);
        prev = p;
    }
    long double *ld = arena_alloc(&a, sizeof(*ld));
    assert(ld && aligned(ld));
    *ld = 1.5L;
    assert(!a.oom);
    arena_free(&a);
}

/* Thousands of small allocations cross many block boundaries; each keeps its
 * own bytes to the end, with oversized ones (a block each) taken in between. */
static void test_many_small_and_oversized(void) {
    enum { N = 6000 };
    static unsigned char *ptr[N];
    static size_t len[N];
    Arena a = {0};
    for (size_t i = 0; i < N; i++) {
        len[i] = i % 200 == 199 ? ARENA_BLOCK_SIZE * (1 + i % 3) + i   /* oversized */
                                : 1 + (i * 37) % 97;
        ptr[i] = arena_alloc(&a, len[i]);
        assert(ptr[i] && aligned(ptr[i]));
        assert(all_bytes(ptr[i], len[i], 0));
        memset(ptr[i], (int)(i % 251) + 1, len[i]);
    }
    for (size_t i = 0; i < N; i++)
        assert(all_bytes(ptr[i], len[i], (unsigned char)(i % 251 + 1)));
    assert(!a.oom);
    arena_free(&a);

    /* An oversized request as the very first allocation, then a small one. */
    unsigned char *big = arena_alloc(&a, 3 * ARENA_BLOCK_SIZE);
    assert(big);
    memset(big, 0x55, 3 * ARENA_BLOCK_SIZE);
    char *s = arena_strdup(&a, "after");
    assert(s && strcmp(s, "after") == 0);
    assert(all_bytes(big, 3 * ARENA_BLOCK_SIZE, 0x55));
    arena_free(&a);
}

static void test_strings(void) {
    Arena a = {0};
    assert(arena_strdup(&a, NULL) == NULL);
    assert(!a.oom && a.head == NULL);       /* NULL in is not an error */

    const char *src = "hello";
    char *s = arena_strdup(&a, src);
    assert(s && s != src && strcmp(s, "hello") == 0);
    char *e = arena_strdup(&a, "");
    assert(e && e[0] == '\0');

    char *p = arena_printf(&a, "%s=%d", "n", 42);
    assert(p && strcmp(p, "n=42") == 0);
    /* Longer than a block: formatted whole, not truncated. */
    char pad[2 * ARENA_BLOCK_SIZE];
    memset(pad, 'x', sizeof(pad) - 1);
    pad[sizeof(pad) - 1] = '\0';
    char *big = arena_printf(&a, "[%s]", pad);
    assert(big && strlen(big) == sizeof(pad) + 1 && big[sizeof(pad)] == ']');
    assert(strcmp(s, "hello") == 0 && strcmp(p, "n=42") == 0);
    assert(!a.oom);
    arena_free(&a);
}

/* The OOM flag is sticky until arena_free, which leaves a zero-init arena
 * that works again. A request no malloc could satisfy trips the flag without
 * needing the host to actually run out. */
static void test_oom_sticky_and_reuse(void) {
    Arena a = {0};
    char *kept = arena_strdup(&a, "kept");
    assert(kept);
    assert(arena_alloc(&a, SIZE_MAX) == NULL);
    assert(a.oom);
    assert(arena_alloc(&a, 1) == NULL);
    assert(arena_strdup(&a, "x") == NULL);
    assert(arena_printf(&a, "%d", 1) == NULL);
    assert(strcmp(kept, "kept") == 0);      /* earlier allocations stay valid */

    arena_free(&a);
    assert(a.head == NULL && a.used == 0 && a.cap == 0 && a.oom == 0);
    arena_free(&a);                         /* freeing an empty arena is fine */

    for (int round = 0; round < 3; round++) {
        for (int i = 0; i < 1000; i++) {
            char *s = arena_printf(&a, "round %d item %d", round, i);
            assert(s && aligned(s));
        }
        assert(!a.oom);
        arena_free(&a);
        assert(a.head == NULL);
    }
}

int main(void) {
    TEST_INIT();
    RUN(test_alignment_and_zero);
    RUN(test_many_small_and_oversized);
    RUN(test_strings);
    RUN(test_oom_sticky_and_reuse);
    return 0;
}
