#ifndef PSYZ_ARENA_H
#define PSYZ_ARENA_H

/**
 * @file arena.h
 * @brief PS1 RAM arena for 24-bit primitive tags (PSYZ_ARENA_TAG builds only)
 *
 * On the PS1 the first word of a primitive or ordering table entry holds a
 * 24-bit address and an 8-bit length. With PSYZ_ARENA_TAG defined, PsyZ keeps
 * that layout on the host: ordering tables and primitives live in one block
 * aligned to 16 MiB, a tag stores the low 24 bits of a pointer into it (its
 * offset from the base) and nextPrim rebuilds the pointer with
 * `base | addr24`, as the PS1 does with `0x80000000 | addr24`.
 *
 * Every ordering table and every primitive that a tag points to must come
 * from Psyz_ArenaAlloc. A primitive that is only passed straight to DrawOTag
 * or DrawPrim, and that nothing links to, may live anywhere.
 *
 * Unless NDEBUG is defined, setaddr and nextPrim check their argument and
 * abort on a pointer outside the arena instead of walking garbage.
 */

#include <stddef.h>
#include <stdint.h>

#ifdef PSYZ_ARENA_TAG

/** Alignment of the arena base: the 24-bit tag offset rebuilds with an OR. */
#define PSYZ_ARENA_ALIGN 0x1000000u

/** Arena size in bytes: 2 MiB like the PS1 main RAM by default. */
#ifndef PSYZ_ARENA_SIZE
#define PSYZ_ARENA_SIZE 0x200000u
#endif

/** The 24-bit end-of-list marker stored by termPrim. */
#define PSYZ_ARENA_END 0xFFFFFFu

#ifdef __cplusplus
extern "C" {
#endif

/** Base address of the arena, or 0 before the first allocation. */
extern uintptr_t psyz_arena_base;

/**
 * Use the caller's memory as the arena instead of allocating one. `mem` must
 * be aligned to PSYZ_ARENA_ALIGN and `size` must be below 16 MiB. Call it
 * before anything else is allocated. Returns 0 on success, -1 otherwise.
 */
int Psyz_ArenaInit(void* mem, size_t size);

/**
 * Make Psyz_ArenaAlloc take memory only from the arena offsets [lo, hi), for
 * a caller that keeps data of its own at fixed places in the arena (a PS1
 * game whose RAM the arena is). `lo` must be a multiple of 8 and `hi` at most
 * the arena size. Allocations already made stay where they are; the next one
 * starts at `lo` unless the current position is already inside the range.
 * Psyz_ArenaInit resets the range to the whole arena. Returns 0 on success,
 * -1 if there is no arena yet or the range doesn't fit.
 */
int Psyz_ArenaSetAllocRange(size_t lo, size_t hi);

/**
 * Allocate zeroed, 8-byte aligned memory from the arena's allocation range.
 * Creates the arena on first use. Aborts if the range is full: there is no
 * fallback, because a buffer outside the arena could not be linked by a tag.
 */
void* Psyz_ArenaAlloc(size_t size);

/**
 * The arena offset the next allocation starts from: the bytes allocated so
 * far when the range starts at 0. Pass it to Psyz_ArenaRewind to free.
 */
size_t Psyz_ArenaUsed(void);

/** Free everything allocated after Psyz_ArenaUsed returned `used`. */
void Psyz_ArenaRewind(size_t used);

/** Arena capacity in bytes. */
size_t Psyz_ArenaSize(void);

/**
 * Declare [lo, hi) as host memory that also reads as a 24-bit arena offset,
 * such as the program image of a target loaded below 16 MiB (the 3DS loads
 * its .data and .bss at 0x00100000). setaddr cannot tell a pointer into it
 * from an offset, so unless NDEBUG is defined the allocator never hands out
 * offsets in that range and the checks reject values in it as pointers
 * outside the arena. Call it right after Psyz_ArenaInit, before any
 * allocation. An empty range (lo >= hi) clears it. Has no effect when NDEBUG
 * is defined.
 */
void Psyz_ArenaSetHostRange(uintptr_t lo, uintptr_t hi);

/** Non-zero if `p` points inside the arena. */
int Psyz_ArenaContains(const void* p);

/**
 * Called when a check fails. The default logs and aborts. A handler that
 * returns makes setaddr store the end marker and nextPrim return an empty
 * end-of-list primitive, so a walk stops instead of reading garbage.
 */
typedef void (*PsyzArenaFaultHandler)(const char* what, uintptr_t value);
void Psyz_ArenaSetFaultHandler(PsyzArenaFaultHandler handler);

/** Checked setaddr: aborts on a pointer outside the arena. */
unsigned int Psyz_ArenaTagAddr(uintptr_t addr);

/** Checked nextPrim: aborts on an offset outside the arena or on the end. */
void* Psyz_ArenaPtr(unsigned int addr24);

#ifdef __cplusplus
}
#endif

#ifdef NDEBUG
#define PSYZ_ARENA_TAGADDR(a) ((unsigned int)((uintptr_t)(a)) & 0xFFFFFFu)
#define PSYZ_ARENA_PTR(a24) ((void*)(psyz_arena_base | (uintptr_t)(a24)))
#else
#define PSYZ_ARENA_TAGADDR(a) Psyz_ArenaTagAddr((uintptr_t)(a))
#define PSYZ_ARENA_PTR(a24) Psyz_ArenaPtr((unsigned int)(a24))
#endif

#endif // PSYZ_ARENA_TAG
#endif // PSYZ_ARENA_H
