// SPDX-License-Identifier: MPL-2.0
// See 3ds_texcache.h.
#include "3ds_texcache.h"
#include <string.h>

// Place in a tile of each image texel, row by row from the top.
#define TILE_ROW(m)                                                            \
    (m) + 0, (m) + 1, (m) + 4, (m) + 5, (m) + 16, (m) + 17, (m) + 20, (m) + 21
static const uint8_t tile_order[64] = {
    TILE_ROW(42), TILE_ROW(40), TILE_ROW(34), TILE_ROW(32),
    TILE_ROW(10), TILE_ROW(8),  TILE_ROW(2),  TILE_ROW(0)};

void Tc_TileFromPs1(uint16_t* tile, const uint16_t* image, int stride) {
    const uint8_t* at = tile_order;
    for (int y = 0; y < 8; y++, image += stride) {
        for (int x = 0; x < 8; x++) {
            tile[*at++] = Tc_Ps1ToRgba5551(image[x]);
        }
    }
}

void Tc_TileToPs1(uint16_t* image, int stride, const uint16_t* tile) {
    const uint8_t* at = tile_order;
    for (int y = 0; y < 8; y++, image += stride) {
        for (int x = 0; x < 8; x++) {
            image[x] = Tc_Rgba5551ToPs1(tile[*at++]);
        }
    }
}

void Tc_Swizzle16(uint16_t* dst, const uint16_t* src, int w, int h) {
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            dst[Tc_ImageIndex(x, y, w, h)] = src[y * w + x];
        }
    }
}

void Tc_Unswizzle16(uint16_t* dst, const uint16_t* src, int w, int h) {
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            dst[y * w + x] = src[Tc_ImageIndex(x, y, w, h)];
        }
    }
}

void Tc_Swizzle32(uint32_t* dst, const uint32_t* src, int w, int h) {
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            dst[Tc_ImageIndex(x, y, w, h)] = src[y * w + x];
        }
    }
}

TcKey Tc_MakeKey(uint16_t tpage, uint16_t clut, uint32_t twin) {
    TcKey k;
    k.page = (uint8_t)(tpage & 0x1F);
    k.depth = (uint8_t)((tpage >> 7) & 3);
    if (k.depth == 3) {
        k.depth = 2; // reserved, the GPU reads it as 15-bit
    }
    k.clut = k.depth < 2 ? clut : 0;
    k.twin = twin & 0xFFFFF;
    return k;
}

static inline int PageX(const TcKey* k) { return (k->page & 15) * 64; }
static inline int PageY(const TcKey* k) { return (k->page >> 4) * 256; }

static inline void Window(const TcKey* k, int* u, int* v) {
    if (k->twin) {
        unsigned mx = k->twin & 31, my = (k->twin >> 5) & 31;
        unsigned ox = (k->twin >> 10) & 31, oy = (k->twin >> 15) & 31;
        *u = (int)(((unsigned)*u & ~(mx * 8)) | ((ox & mx) * 8));
        *v = (int)(((unsigned)*v & ~(my * 8)) | ((oy & my) * 8));
    }
    *u &= 0xFF;
    *v &= 0xFF;
}

uint16_t Tc_SampleVram(const uint16_t* vram, const TcKey* k, int u, int v) {
    Window(k, &u, &v);
    int tx = PageX(k);
    int ty = PageY(k) + v;
    int cx = (k->clut & 0x3F) * 16;
    int cy = (k->clut >> 6) & 511;
    switch (k->depth) {
    case 0: {
        uint16_t packed = vram[ty * TC_VRAM_W + ((tx + u / 4) & 1023)];
        int index = (packed >> ((u & 3) * 4)) & 15;
        return vram[cy * TC_VRAM_W + ((cx + index) & 1023)];
    }
    case 1: {
        uint16_t packed = vram[ty * TC_VRAM_W + ((tx + u / 2) & 1023)];
        int index = (packed >> ((u & 1) * 8)) & 255;
        return vram[cy * TC_VRAM_W + ((cx + index) & 1023)];
    }
    default:
        return vram[ty * TC_VRAM_W + ((tx + u) & 1023)];
    }
}

unsigned Tc_DecodeBlock(
    const uint16_t* vram, const TcKey* k, int bx, int by, uint32_t* dst) {
    unsigned classes = 0;
    const int u0 = bx * TC_BLOCK, v0 = by * TC_BLOCK;
    if (!k->twin && k->depth < 2) {
        // fast path: no window, one CLUT row read per texel
        const int tx = PageX(k), ty = PageY(k);
        const uint16_t* clut = &vram[((k->clut >> 6) & 511) * TC_VRAM_W];
        const int cx = (k->clut & 0x3F) * 16;
        for (int v = v0; v < v0 + TC_BLOCK; v++) {
            const uint16_t* row = &vram[(ty + v) * TC_VRAM_W];
            const uint32_t mrow = Tc_ImageRow((uint32_t)v, TC_PAGE_SIZE);
            for (int u = u0; u < u0 + TC_BLOCK; u++) {
                int index;
                if (k->depth == 0) {
                    index = (row[(tx + u / 4) & 1023] >> ((u & 3) * 4)) & 15;
                } else {
                    index = (row[(tx + u / 2) & 1023] >> ((u & 1) * 8)) & 255;
                }
                uint16_t c = clut[(cx + index) & 1023];
                classes |= !c ? 0 : (c & 0x8000) ? TC_HAS_STP : TC_HAS_OPAQUE;
                dst[Tc_TiledIndex((uint32_t)u, mrow, TC_PAGE_SIZE)] =
                    Tc_TexelRgba8(c);
            }
        }
        return classes;
    }
    for (int v = v0; v < v0 + TC_BLOCK; v++) {
        const uint32_t mrow = Tc_ImageRow((uint32_t)v, TC_PAGE_SIZE);
        for (int u = u0; u < u0 + TC_BLOCK; u++) {
            uint16_t c = Tc_SampleVram(vram, k, u, v);
            classes |= !c ? 0 : (c & 0x8000) ? TC_HAS_STP : TC_HAS_OPAQUE;
            dst[Tc_TiledIndex((uint32_t)u, mrow, TC_PAGE_SIZE)] =
                Tc_TexelRgba8(c);
        }
    }
    return classes;
}

static int AddWrapped(TcRect* out, int n, int x, int y, int w, int h) {
    x &= 1023;
    if (x + w > TC_VRAM_W) {
        out[n++] = (TcRect){x, y, TC_VRAM_W - x, h};
        out[n++] = (TcRect){0, y, x + w - TC_VRAM_W, h};
    } else {
        out[n++] = (TcRect){x, y, w, h};
    }
    return n;
}

int Tc_KeySources(const TcKey* k, TcRect out[4]) {
    static const int page_w[] = {64, 128, 256};
    int n = AddWrapped(out, 0, PageX(k), PageY(k), page_w[k->depth], 256);
    if (k->depth < 2) {
        n = AddWrapped(out, n, (k->clut & 0x3F) * 16, (k->clut >> 6) & 511,
                       k->depth ? 256 : 16, 1);
    }
    return n;
}

void Tc_ForEachVBlock(
    int x, int y, int w, int h, void (*fn)(int block, void* arg), void* arg) {
    int x0 = x < 0 ? 0 : x, y0 = y < 0 ? 0 : y;
    int x1 = x + w > TC_VRAM_W ? TC_VRAM_W : x + w;
    int y1 = y + h > TC_VRAM_H ? TC_VRAM_H : y + h;
    if (x1 <= x0 || y1 <= y0) {
        return;
    }
    for (int by = y0 / TC_VBLOCK; by <= (y1 - 1) / TC_VBLOCK; by++) {
        for (int bx = x0 / TC_VBLOCK; bx <= (x1 - 1) / TC_VBLOCK; bx++) {
            fn(by * TC_VBLOCKS_X + bx, arg);
        }
    }
}

void Tc_Init(TcCache* c, uint32_t* const pixels[TC_SLOTS], int n_slots) {
    memset(c, 0, sizeof(*c));
    c->n_slots = n_slots < 1 ? 1 : n_slots > TC_SLOTS ? TC_SLOTS : n_slots;
    for (int i = 0; i < c->n_slots; i++) {
        c->pixels[i] = pixels[i];
    }
    c->frame = 1;
}

typedef struct {
    TcCache* c;
    uint32_t v;
} VersionArg;

static void BumpBlock(int block, void* arg) {
    VersionArg* a = arg;
    a->c->block_version[block] = a->v;
}

void Tc_NoteWrite(TcCache* c, int x, int y, int w, int h) {
    VersionArg a = {c, ++c->version};
    Tc_ForEachVBlock(x, y, w, h, BumpBlock, &a);
}

static void MaxBlock(int block, void* arg) {
    VersionArg* a = arg;
    if (a->c->block_version[block] > a->v) {
        a->v = a->c->block_version[block];
    }
}

// newest VRAM version among the blocks the key reads
static uint32_t SourceVersion(TcCache* c, const TcKey* k) {
    TcRect r[4];
    VersionArg a = {c, 0};
    int n = Tc_KeySources(k, r);
    for (int i = 0; i < n; i++) {
        Tc_ForEachVBlock(r[i].x, r[i].y, r[i].w, r[i].h, MaxBlock, &a);
    }
    return a.v;
}

void Tc_BeginFrame(TcCache* c, uint32_t frame) { c->frame = frame; }

static bool SameKey(const TcKey* a, const TcKey* b) {
    return a->page == b->page && a->depth == b->depth && a->clut == b->clut &&
           a->twin == b->twin;
}

static void Reset(TcCache* c, TcEntry* e, const TcKey* key) {
    e->key = *key;
    e->valid = true;
    e->version = c->version;
    e->decoded = 0;
    e->classes = 0;
}

int Tc_Lookup(TcCache* c, const TcKey* key) {
    int found = TC_NO_SLOT;
    for (int i = 0; i < c->n_slots; i++) {
        if (c->slots[i].valid && SameKey(&c->slots[i].key, key)) {
            found = i;
            break;
        }
    }
    if (found != TC_NO_SLOT) {
        TcEntry* e = &c->slots[found];
        if (SourceVersion(c, key) <= e->version) {
            c->stats.hits++;
            return found;
        }
        c->stats.invalidations++;
        if (e->last_frame != c->frame) {
            Reset(c, e, key); // no pending draw samples it: decode in place
            c->stats.misses++;
            return found;
        }
        // draws of this frame still sample the old texels: leave them alone
        e->valid = false;
    }
    // a free slot, else the least recently used one no pending draw samples
    int pick = TC_NO_SLOT;
    for (int i = 0; i < c->n_slots; i++) {
        TcEntry* e = &c->slots[i];
        if (e->last_frame == c->frame && e->last_used) {
            continue;
        }
        if (!e->valid) {
            if (pick == TC_NO_SLOT || c->slots[pick].valid) {
                pick = i;
            }
        } else if (
            pick == TC_NO_SLOT ||
            (c->slots[pick].valid && e->last_used < c->slots[pick].last_used)) {
            pick = i;
        }
    }
    if (pick == TC_NO_SLOT) {
        return TC_NO_SLOT;
    }
    if (c->slots[pick].valid) {
        c->stats.evictions++;
    }
    c->stats.misses++;
    Reset(c, &c->slots[pick], key);
    return pick;
}

int Tc_Prepare(TcCache* c, int slot, const uint16_t* vram, int u0, int v0,
               int u1, int v1) {
    TcEntry* e = &c->slots[slot];
    int n = 0;
    u0 = u0 < 0 ? 0 : u0 > 255 ? 255 : u0;
    v0 = v0 < 0 ? 0 : v0 > 255 ? 255 : v0;
    u1 = u1 < 0 ? 0 : u1 > 255 ? 255 : u1;
    v1 = v1 < 0 ? 0 : v1 > 255 ? 255 : v1;
    for (int by = v0 / TC_BLOCK; by <= v1 / TC_BLOCK; by++) {
        for (int bx = u0 / TC_BLOCK; bx <= u1 / TC_BLOCK; bx++) {
            uint64_t bit = (uint64_t)1 << (by * TC_BLOCKS_PER_ROW + bx);
            if (e->decoded & bit) {
                continue;
            }
            e->classes |=
                Tc_DecodeBlock(vram, &e->key, bx, by, c->pixels[slot]);
            e->decoded |= bit;
            n++;
        }
    }
    c->stats.blocks_decoded += (uint32_t)n;
    e->last_frame = c->frame;
    e->last_used = ++c->clock;
    return n;
}
