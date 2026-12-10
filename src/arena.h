#ifndef CCLAW_ARENA_H
#define CCLAW_ARENA_H

#include <stddef.h>

/* Scratch allocator for one call: everything it hands out lives until
 * arena_free and is released there in one go, so a function that builds a
 * dozen short strings has no per-string free and no cleanup label.
 *
 * Zero-init (`Arena a = {0};`) is a valid empty arena. Memory comes from
 * malloc in chained blocks — nothing is reserved up front, so an arena that
 * allocates nothing costs nothing (this runs on a 128 MB ARMv5 box). OOM sets
 * a sticky flag, as Buf does: every later allocation returns NULL, and the
 * caller checks `oom` once, before it acts on what it built.
 *
 * Nothing allocated here may outlive arena_free: a value handed to a caller
 * who keeps or frees it is copied to the heap first. */

/* Size of one malloc'd block, header included. A request that does not fit
 * in an empty block gets a block of its own. */
#define ARENA_BLOCK_SIZE 8192

typedef union ArenaBlock ArenaBlock;

typedef struct {
    ArenaBlock *head;   /* newest block first; allocations bump from it */
    size_t used, cap;   /* of head's payload */
    int oom;
} Arena;

/* n zeroed bytes aligned for any type, or NULL on OOM. n == 0 is a valid
 * request and returns a distinct pointer. */
void *arena_alloc(Arena *a, size_t n);

/* Copy of s, or NULL when s is NULL (not an error) or on OOM. */
char *arena_strdup(Arena *a, const char *s);

#ifdef __GNUC__
__attribute__((format(printf, 2, 3)))
#endif
char *arena_printf(Arena *a, const char *fmt, ...);

/* Release every block; a is zero-init again (the oom flag included) and
 * reusable. */
void arena_free(Arena *a);

#endif
