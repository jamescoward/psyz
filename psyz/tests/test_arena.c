#include <stddef.h>
#include <stdint.h>
#include <psyz.h>
#include <libgpu.h>
#include <libgs.h>

#include "ztest.h"

// Tests for PSYZ_ARENA_TAG: the PS1 24-bit primitive tag, relative to a
// 16 MiB aligned arena. Without the switch there is nothing to test here.
#ifdef PSYZ_ARENA_TAG

// defined in decomp/src/libgpu/prim.c, not declared by libgpu.h
int IsEndPrim(void* p);

// ClearOTagR goes through the GPU vtable that ResetGraph installs
ZTEST_SETUP(arena) { ResetGraph(0); }
ZTEST_TEARDOWN(arena) { ResetGraph(0); }

static uintptr_t Off(const void* p) { return (uintptr_t)p - psyz_arena_base; }

ZTEST(arena, base_is_16mib_aligned) {
    void* p = Psyz_ArenaAlloc(16);
    zassert_ptr_ne(NULL, p);
    zexpect_u32_eq(0, (u32)(psyz_arena_base & (PSYZ_ARENA_ALIGN - 1)));
    zexpect_u32_eq(PSYZ_ARENA_SIZE, (u32)Psyz_ArenaSize());
    zexpect_s32_eq(1, Psyz_ArenaContains(p));
    // rebuilding with an OR gives the same pointer back
    zexpect_ptr_eq(p, (void*)(psyz_arena_base | (Off(p) & 0xFFFFFF)));
}

ZTEST(arena, clear_otag) {
    enum { N = 8 };
    OT_TYPE* ot = Psyz_ArenaAlloc(N * sizeof(OT_TYPE));
    P_TAG* end;
    int i;

    ClearOTag(ot, N);
    for (i = 0; i < N - 1; i++) {
        zexpect_u32_eq(0, getlen(&ot[i]));
        zexpect_s32_eq(0, isendprim(&ot[i]));
        zexpect_u32_eq((u32)Off(&ot[i + 1]), (u32)getaddr(&ot[i]));
        // the whole word is what the PS1 DMA sees: length 0, 24-bit address
        zexpect_u32_eq((u32)Off(&ot[i + 1]), ot[i]);
        zexpect_ptr_eq(&ot[i + 1], nextPrim(&ot[i]));
    }
    // the last entry links to the library's terminator, inside the arena
    zexpect_s32_eq(0, isendprim(&ot[N - 1]));
    end = nextPrim(&ot[N - 1]);
    zexpect_s32_eq(1, Psyz_ArenaContains(end));
    zexpect_s32_eq(1, isendprim(end));
    zexpect_u32_eq(4, getlen(end));
}

ZTEST(arena, clear_otag_r) {
    enum { N = 8 };
    OT_TYPE* ot = Psyz_ArenaAlloc(N * sizeof(OT_TYPE));
    P_TAG* end;
    int i;

    ClearOTagR(ot, N);
    for (i = N - 1; i > 0; i--) {
        zexpect_u32_eq(0, getlen(&ot[i]));
        zexpect_u32_eq((u32)Off(&ot[i - 1]), ot[i]);
        zexpect_ptr_eq(&ot[i - 1], nextPrim(&ot[i]));
    }
    end = nextPrim(&ot[0]);
    zexpect_s32_eq(1, Psyz_ArenaContains(end));
    zexpect_s32_eq(1, isendprim(end));
}

ZTEST(arena, add_prim_chain) {
    OT_TYPE* ot = Psyz_ArenaAlloc(4 * sizeof(OT_TYPE));
    TILE* t = Psyz_ArenaAlloc(4 * sizeof(TILE));
    SPRT* s = Psyz_ArenaAlloc(2 * sizeof(SPRT));
    void* walk;
    int i;

    ClearOTag(ot, 4);
    for (i = 0; i < 4; i++) {
        setTile(&t[i]);
    }
    setSprt(&s[0]);
    setSprt(&s[1]);

    // AddPrim inserts at the head: ot[1] -> t[2] -> t[1] -> t[0] -> ot[2]
    AddPrim(&ot[1], &t[0]);
    AddPrim(&ot[1], &t[1]);
    AddPrim(&ot[1], &t[2]);
    // AddPrims inserts a ready chain: ot[2] -> s[0] -> s[1] -> ot[3]
    CatPrim(&s[0], &s[1]);
    AddPrims(&ot[2], &s[0], &s[1]);
    // addPrim (the macro) behaves the same: ot[0] -> t[3] -> ot[1]
    addPrim(&ot[0], &t[3]);

    // the length set by setTile/setSprt survives linking
    zexpect_u32_eq(3, getlen(&t[0]));
    zexpect_u32_eq(4, getlen(&s[1]));

    walk = nextPrim(&ot[0]);
    zexpect_ptr_eq(&t[3], walk);
    walk = nextPrim(walk);
    zexpect_ptr_eq(&ot[1], walk);
    walk = nextPrim(walk);
    zexpect_ptr_eq(&t[2], walk);
    walk = nextPrim(walk);
    zexpect_ptr_eq(&t[1], walk);
    walk = nextPrim(walk);
    zexpect_ptr_eq(&t[0], walk);
    walk = nextPrim(walk);
    zexpect_ptr_eq(&ot[2], walk);
    walk = nextPrim(walk);
    zexpect_ptr_eq(&s[0], walk);
    walk = nextPrim(walk);
    zexpect_ptr_eq(&s[1], walk);
    walk = nextPrim(walk);
    zexpect_ptr_eq(&ot[3], walk);
    zexpect_s32_eq(0, isendprim(walk));
    walk = nextPrim(walk);
    zexpect_s32_eq(1, isendprim(walk));
}

ZTEST(arena, term_prim_and_is_end_prim) {
    TILE* t = Psyz_ArenaAlloc(2 * sizeof(TILE));
    setTile(&t[0]);
    setTile(&t[1]);
    catPrim(&t[0], &t[1]);
    zexpect_s32_eq(0, isendprim(&t[0]));
    zexpect_ptr_eq(&t[1], nextPrim(&t[0]));

    termPrim(&t[0]);
    zexpect_s32_eq(1, isendprim(&t[0]));
    zexpect_u32_eq(0xFFFFFF, (u32)getaddr(&t[0]));
    // termPrim keeps the length: the tag word reads (3 << 24) | 0xFFFFFF
    zexpect_u32_eq(3, getlen(&t[0]));
    zexpect_u32_eq(0x03FFFFFF, t[0].tag);
    zexpect_u32_eq(0x60, getcode(&t[0]));

    TermPrim(&t[1]);
    zexpect_s32_eq(1, IsEndPrim(&t[1]));
}

#ifndef NDEBUG
static int faults;
static uintptr_t fault_value;
static void CountFault(const char* what, uintptr_t value) {
    (void)what;
    faults++;
    fault_value = value;
}

ZTEST(arena, pointer_outside_arena_faults) {
    OT_TYPE* ot = Psyz_ArenaAlloc(2 * sizeof(OT_TYPE));
    TILE* inside = Psyz_ArenaAlloc(sizeof(TILE));
    static TILE outside; // static storage is not in the arena
    P_TAG* p;

    ClearOTag(ot, 2);
    Psyz_ArenaSetFaultHandler(CountFault);
    faults = 0;

    // setaddr with a host pointer outside the arena must not truncate it
    setTile(&outside);
    AddPrim(&ot[0], &outside);
    zexpect_s32_eq(1, faults);
    zexpect_ptr_eq(&outside, (void*)fault_value);
    // ... it stores the end marker instead, so a walk stops there
    zexpect_s32_eq(1, isendprim(&ot[0]));

    // a 24-bit offset past the arena end is caught when it is walked
    setTile(inside);
    inside->tag = (inside->tag & 0xFF000000) | (u32)(PSYZ_ARENA_SIZE + 0x100);
    p = nextPrim(inside);
    zexpect_s32_eq(2, faults);
    zexpect_s32_eq(1, isendprim(p));
    zexpect_u32_eq(0, getlen(p));

    // nextPrim on the end of a list is a walker bug, not a pointer
    termPrim(inside);
    p = nextPrim(inside);
    zexpect_s32_eq(3, faults);
    zexpect_s32_eq(1, isendprim(p));

    // in-arena pointers, offsets and the end marker are accepted
    setaddr(inside, &ot[1]);
    setaddr(inside, getaddr(&ot[0]));
    termPrim(inside);
    zexpect_s32_eq(3, faults);

    Psyz_ArenaSetFaultHandler(NULL);
}

// A target that loads its program below 16 MiB (the 3DS) declares the image:
// a pointer into it reads as an offset, so no arena offset may fall there.
ZTEST(arena, host_range_is_never_an_offset) {
    size_t used = Psyz_ArenaUsed();
    uintptr_t lo = ((uintptr_t)used + 64 + 7) & ~(uintptr_t)7;
    uintptr_t hi = lo + 256;
    TILE* t;
    void* p;

    Psyz_ArenaSetHostRange(lo, hi);
    // would straddle the range: placed after it
    p = Psyz_ArenaAlloc(128);
    zexpect_uintptr_ge(hi, Off(p));

    Psyz_ArenaSetFaultHandler(CountFault);
    faults = 0;
    // a "pointer" in the range is static data, not an offset
    t = Psyz_ArenaAlloc(sizeof(TILE));
    setTile(t);
    setaddr(t, lo + 8);
    zexpect_s32_eq(1, faults);
    zexpect_s32_eq(1, isendprim(t));
    // and an offset in it never came from the allocator
    t->tag = (t->tag & 0xFF000000) | (u32)(lo + 8);
    p = nextPrim(t);
    zexpect_s32_eq(2, faults);
    zexpect_s32_eq(1, isendprim(p));
    Psyz_ArenaSetFaultHandler(NULL);

    Psyz_ArenaSetHostRange(0, 0);
    Psyz_ArenaRewind(used);
}

ZTEST(arena, alloc_range) {
    size_t saved, lo, hi;
    uintptr_t a, b;

    Psyz_ArenaAlloc(8); // make sure the arena exists
    // a range past everything the other tests and the library allocated
    saved = Psyz_ArenaUsed();
    lo = (saved + 0x1FF) & ~(size_t)0xFF;
    hi = lo + 0x40;
    zexpect_s32_eq(-1, Psyz_ArenaSetAllocRange(hi, lo));
    zexpect_s32_eq(-1, Psyz_ArenaSetAllocRange(lo + 4, hi));
    zexpect_s32_eq(-1, Psyz_ArenaSetAllocRange(lo, PSYZ_ARENA_SIZE + 8));
    zassert_s32_eq(0, Psyz_ArenaSetAllocRange(lo, hi));
    zexpect_u32_eq((u32)lo, (u32)Psyz_ArenaUsed());

    a = Off(Psyz_ArenaAlloc(0x20));
    b = Off(Psyz_ArenaAlloc(0x18));
    zexpect_u32_eq((u32)lo, (u32)a);
    zexpect_u32_eq((u32)(lo + 0x20), (u32)b);

    // the range is full: one more byte faults
    Psyz_ArenaSetFaultHandler(CountFault);
    faults = 0;
    zexpect_ptr_eq(NULL, Psyz_ArenaAlloc(9));
    zexpect_s32_eq(1, faults);
    Psyz_ArenaSetFaultHandler(NULL);

    // rewinding stays inside the range
    Psyz_ArenaRewind(lo + 0x20);
    zexpect_u32_eq((u32)(lo + 0x20), (u32)Psyz_ArenaUsed());
    Psyz_ArenaRewind(0);
    zexpect_u32_eq((u32)(lo + 0x20), (u32)Psyz_ArenaUsed());

    // back to the whole arena, where the other tests allocate
    zassert_s32_eq(0, Psyz_ArenaSetAllocRange(0, PSYZ_ARENA_SIZE));
    zexpect_u32_eq((u32)(lo + 0x20), (u32)Psyz_ArenaUsed());
    Psyz_ArenaRewind(saved);
    zexpect_u32_eq((u32)saved, (u32)Psyz_ArenaUsed());
}
#endif

// PS1 sizes and offsets from the PSY-Q headers, which FF8's own primitive
// structs and packet code depend on.
ZTEST(arena, ps1_primitive_layout) {
    zexpect_s32_eq(4, sizeof(OT_TYPE));
    zexpect_s32_eq(8, sizeof(P_TAG));
    zexpect_s32_eq(7, offsetof(P_TAG, code));
    zexpect_s32_eq(4, offsetof(P_TAG, r0));

    zexpect_s32_eq(0x28, sizeof(POLY_FT4));
    zexpect_s32_eq(7, offsetof(POLY_FT4, code));
    zexpect_s32_eq(8, offsetof(POLY_FT4, x0));
    zexpect_s32_eq(12, offsetof(POLY_FT4, u0));
    zexpect_s32_eq(14, offsetof(POLY_FT4, clut));
    zexpect_s32_eq(22, offsetof(POLY_FT4, tpage));
    zexpect_s32_eq(32, offsetof(POLY_FT4, x3));
    zexpect_s32_eq(36, offsetof(POLY_FT4, u3));

    zexpect_s32_eq(0x34, sizeof(POLY_GT4));
    zexpect_s32_eq(8, offsetof(POLY_GT4, x0));
    zexpect_s32_eq(14, offsetof(POLY_GT4, clut));
    zexpect_s32_eq(16, offsetof(POLY_GT4, r1));
    zexpect_s32_eq(26, offsetof(POLY_GT4, tpage));
    zexpect_s32_eq(44, offsetof(POLY_GT4, x3));
    zexpect_s32_eq(48, offsetof(POLY_GT4, u3));

    zexpect_s32_eq(0x14, sizeof(SPRT));
    zexpect_s32_eq(8, offsetof(SPRT, x0));
    zexpect_s32_eq(12, offsetof(SPRT, u0));
    zexpect_s32_eq(14, offsetof(SPRT, clut));
    zexpect_s32_eq(16, offsetof(SPRT, w));

    zexpect_s32_eq(0x10, sizeof(TILE));
    zexpect_s32_eq(8, offsetof(TILE, x0));
    zexpect_s32_eq(12, offsetof(TILE, w));

    zexpect_s32_eq(0x0C, sizeof(DR_MODE));
    zexpect_s32_eq(4, offsetof(DR_MODE, code));
    zexpect_s32_eq(0x08, sizeof(DR_TPAGE));
    zexpect_s32_eq(4, offsetof(DR_TPAGE, code));

    // the rest of the PSY-Q set
    zexpect_s32_eq(0x14, sizeof(POLY_F3));
    zexpect_s32_eq(0x18, sizeof(POLY_F4));
    zexpect_s32_eq(0x20, sizeof(POLY_FT3));
    zexpect_s32_eq(0x1C, sizeof(POLY_G3));
    zexpect_s32_eq(0x24, sizeof(POLY_G4));
    zexpect_s32_eq(0x28, sizeof(POLY_GT3));
    zexpect_s32_eq(0x10, sizeof(LINE_F2));
    zexpect_s32_eq(0x18, sizeof(LINE_F3));
    zexpect_s32_eq(0x1C, sizeof(LINE_F4));
    zexpect_s32_eq(0x14, sizeof(LINE_G2));
    zexpect_s32_eq(0x20, sizeof(LINE_G3));
    zexpect_s32_eq(0x28, sizeof(LINE_G4));
    zexpect_s32_eq(0x0C, sizeof(TILE_1));
    zexpect_s32_eq(0x0C, sizeof(TILE_8));
    zexpect_s32_eq(0x0C, sizeof(TILE_16));
    zexpect_s32_eq(0x10, sizeof(SPRT_8));
    zexpect_s32_eq(0x10, sizeof(SPRT_16));
    zexpect_s32_eq(0x40, sizeof(DR_ENV));
    zexpect_s32_eq(0x0C, sizeof(DR_TWIN));
    zexpect_s32_eq(0x0C, sizeof(DR_AREA));
    zexpect_s32_eq(0x0C, sizeof(DR_OFFSET));
    zexpect_s32_eq(0x18, sizeof(DR_MOVE));
    zexpect_s32_eq(0x44, sizeof(DR_LOAD));
    zexpect_s32_eq(4, sizeof(GsOT_TAG));
}

#endif // PSYZ_ARENA_TAG
