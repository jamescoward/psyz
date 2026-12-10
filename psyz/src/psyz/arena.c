#include <psyz/arena.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(_WIN32) || defined(__3DS__)
#include <malloc.h>
#endif

uintptr_t psyz_arena_base = 0;
static size_t arena_size = 0;
static size_t arena_used = 0;
static size_t alloc_lo = 0;
static size_t alloc_hi = 0;
#ifndef NDEBUG
// host memory below 16 MiB that would read as an arena offset
static uintptr_t host_lo, host_hi;
#endif

static int InHostRange(uintptr_t value) {
#ifndef NDEBUG
    return value >= host_lo && value < host_hi;
#else
    (void)value;
    return 0;
#endif
}

// First offset at or after start where size bytes miss the host range.
static size_t SkipHostRange(size_t start, size_t size) {
#ifndef NDEBUG
    if (size && start < host_hi && start + size > host_lo) {
        return ((size_t)host_hi + 7) & ~(size_t)7;
    }
#else
    (void)size;
#endif
    return start;
}

void Psyz_ArenaSetHostRange(uintptr_t lo, uintptr_t hi) {
#ifndef NDEBUG
    if (lo < hi && lo < PSYZ_ARENA_END) {
        host_lo = lo;
        host_hi = hi < PSYZ_ARENA_END ? hi : PSYZ_ARENA_END;
    } else {
        host_lo = host_hi = 0; // an empty range clears it
    }
#else
    (void)lo;
    (void)hi;
#endif
}

static void DefaultFault(const char* what, uintptr_t value) {
    fprintf(stderr, "psyz arena: %s (0x%llx), arena at 0x%llx size 0x%llx\n",
            what, (unsigned long long)value,
            (unsigned long long)psyz_arena_base,
            (unsigned long long)arena_size);
    fflush(stderr);
    abort();
}
static PsyzArenaFaultHandler fault = DefaultFault;

void Psyz_ArenaSetFaultHandler(PsyzArenaFaultHandler handler) {
    fault = handler ? handler : DefaultFault;
}

int Psyz_ArenaInit(void* mem, size_t size) {
    uintptr_t base = (uintptr_t)mem;
    if (psyz_arena_base || !mem || (base & (PSYZ_ARENA_ALIGN - 1)) ||
        size == 0 || size >= PSYZ_ARENA_END) {
        return -1;
    }
    psyz_arena_base = base;
    arena_size = size;
    arena_used = 0;
    alloc_lo = 0;
    alloc_hi = size;
    return 0;
}

int Psyz_ArenaSetAllocRange(size_t lo, size_t hi) {
    if (!psyz_arena_base || lo > hi || hi > arena_size || (lo & 7)) {
        return -1;
    }
    alloc_lo = lo;
    alloc_hi = hi;
    if (arena_used < lo || arena_used > hi) {
        arena_used = lo;
    }
    return 0;
}

static void CreateArena(void) {
    void* mem = NULL;
#ifdef _WIN32
    mem = _aligned_malloc(PSYZ_ARENA_SIZE, PSYZ_ARENA_ALIGN);
#elif defined(__3DS__)
    // newlib has no posix_memalign; src/3ds/3ds_os.c places the arena at the
    // start of the heap, this only runs if that failed
    mem = memalign(PSYZ_ARENA_ALIGN, PSYZ_ARENA_SIZE);
#else
    if (posix_memalign(&mem, PSYZ_ARENA_ALIGN, PSYZ_ARENA_SIZE)) {
        mem = NULL;
    }
#endif
    if (!mem || Psyz_ArenaInit(mem, PSYZ_ARENA_SIZE)) {
        fault("cannot allocate the arena", PSYZ_ARENA_SIZE);
    }
}

void* Psyz_ArenaAlloc(size_t size) {
    size_t start;
    if (!psyz_arena_base) {
        CreateArena();
    }
    start = (arena_used + 7) & ~(size_t)7;
    // skip the offsets that a pointer into the host range also reads as
    start = SkipHostRange(start, size);
    if (size > alloc_hi || start > alloc_hi - size) {
        fault("arena full", size);
        return NULL;
    }
    arena_used = start + size;
    memset((void*)(psyz_arena_base + start), 0, size);
    return (void*)(psyz_arena_base + start);
}

size_t Psyz_ArenaUsed(void) { return arena_used; }

void Psyz_ArenaRewind(size_t used) {
    if (used >= alloc_lo && used <= arena_used) {
        arena_used = used;
    }
}

size_t Psyz_ArenaSize(void) { return arena_size; }

int Psyz_ArenaContains(const void* p) {
    uintptr_t a = (uintptr_t)p;
    return psyz_arena_base && a >= psyz_arena_base &&
           a - psyz_arena_base < arena_size;
}

unsigned int Psyz_ArenaTagAddr(uintptr_t addr) {
    if (InHostRange(addr)) {
        fault("setaddr: pointer to static data outside the arena", addr);
        return PSYZ_ARENA_END;
    }
    if (addr <= PSYZ_ARENA_END) {
        // already a 24-bit value: the end marker or a getaddr() result
        if (addr == PSYZ_ARENA_END || addr < arena_size) {
            return (unsigned int)addr;
        }
        fault("setaddr: 24-bit offset past the arena end", addr);
        return PSYZ_ARENA_END;
    }
    if (Psyz_ArenaContains((const void*)addr)) {
        return (unsigned int)(addr - psyz_arena_base);
    }
    fault("setaddr: pointer outside the arena", addr);
    return PSYZ_ARENA_END;
}

void* Psyz_ArenaPtr(unsigned int addr24) {
    // returned when a fault handler does not abort: len 0, end of list
    static unsigned int end_prim[2] = {PSYZ_ARENA_END, 0};
    if (!psyz_arena_base) {
        fault("nextPrim: no arena", addr24);
        return end_prim;
    }
    if (addr24 == PSYZ_ARENA_END) {
        fault("nextPrim: called on the end of the list", addr24);
        return end_prim;
    }
    if (addr24 >= arena_size) {
        fault("nextPrim: 24-bit offset past the arena end", addr24);
        return end_prim;
    }
    if (InHostRange(addr24)) {
        // never allocated: the tag was set from a pointer to static data
        fault("nextPrim: offset of a pointer to static data", addr24);
        return end_prim;
    }
    return (void*)(psyz_arena_base | addr24);
}
