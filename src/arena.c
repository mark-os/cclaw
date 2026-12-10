#define _POSIX_C_SOURCE 200809L
#include "arena.h"
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Block header. The union pads it to the strictest alignment, so the payload
 * that follows it in the same malloc is aligned for any type. */
union ArenaBlock {
    ArenaBlock *next;
    max_align_t align;
};

#define ARENA_ALIGN   _Alignof(max_align_t)
#define ARENA_PAYLOAD (ARENA_BLOCK_SIZE - sizeof(ArenaBlock))

static ArenaBlock *block_new(Arena *a, size_t payload) {
    ArenaBlock *b = malloc(sizeof(*b) + payload);
    if (!b) a->oom = 1;
    return b;
}

void *arena_alloc(Arena *a, size_t n) {
    if (a->oom) return NULL;
    if (n == 0) n = 1;
    if (n > SIZE_MAX - sizeof(ArenaBlock) - ARENA_ALIGN) { a->oom = 1; return NULL; }
    n = (n + ARENA_ALIGN - 1) & ~(ARENA_ALIGN - 1);

    void *p;
    if (n <= a->cap - a->used) {
        p = (char *)(a->head + 1) + a->used;
        a->used += n;
    } else if (n > ARENA_PAYLOAD) {
        /* Its own block, linked behind the head so the head's free space
         * stays in use. */
        ArenaBlock *b = block_new(a, n);
        if (!b) return NULL;
        if (a->head) {
            b->next = a->head->next;
            a->head->next = b;
        } else {
            b->next = NULL;
            a->head = b;       /* used == cap == 0: a head with no room */
        }
        p = b + 1;
    } else {
        ArenaBlock *b = block_new(a, ARENA_PAYLOAD);
        if (!b) return NULL;
        b->next = a->head;
        a->head = b;
        a->cap = ARENA_PAYLOAD;
        a->used = n;
        p = b + 1;
    }
    return memset(p, 0, n);
}

char *arena_strdup(Arena *a, const char *s) {
    if (!s) return NULL;
    size_t n = strlen(s) + 1;
    char *p = arena_alloc(a, n);
    if (p) memcpy(p, s, n);
    return p;
}

char *arena_printf(Arena *a, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n < 0) { a->oom = 1; return NULL; }
    char *p = arena_alloc(a, (size_t)n + 1);
    if (!p) return NULL;
    va_start(ap, fmt);
    vsnprintf(p, (size_t)n + 1, fmt, ap);
    va_end(ap);
    return p;
}

void arena_free(Arena *a) {
    for (ArenaBlock *b = a->head, *next; b; b = next) {
        next = b->next;
        free(b);
    }
    memset(a, 0, sizeof(*a));
}
