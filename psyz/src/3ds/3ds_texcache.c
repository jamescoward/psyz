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

// Two texels side by side in a row are side by side in the tile too, so both
// go at once, in one word. These do to each half what Tc_Ps1ToRgba5551 and
// Tc_Rgba5551ToPs1 do to a texel.
static inline uint32_t PairFromPs1(uint32_t c) {
    return ((c & 0x001F001Fu) << 11) | ((c & 0x03E003E0u) << 1) |
           ((c >> 9) & 0x003E003Eu) | ((c >> 15) & 0x00010001u);
}

static inline uint32_t PairToPs1(uint32_t c) {
    return ((c >> 11) & 0x001F001Fu) | ((c >> 1) & 0x03E003E0u) |
           ((c & 0x003E003Eu) << 9) | ((c & 0x00010001u) << 15);
}

// Converts two texels. In a tile the pairs of a row are at 0, 4, 16 and 20 from
// its first texel (TILE_ROW).
#define PAIR(to, from, CONVERT)                                                \
    memcpy(&pair, from, sizeof(pair));                                         \
    pair = CONVERT(pair);                                                      \
    memcpy(to, &pair, sizeof(pair))

void Tc_TileFromPs1(uint16_t* tile, const uint16_t* image, int stride) {
    for (int y = 0; y < 8; y++, image += stride) {
        uint16_t* row = &tile[tile_order[y * 8]];
        uint32_t pair;
        PAIR(&row[0], &image[0], PairFromPs1);
        PAIR(&row[4], &image[2], PairFromPs1);
        PAIR(&row[16], &image[4], PairFromPs1);
        PAIR(&row[20], &image[6], PairFromPs1);
    }
}

void Tc_TileToPs1(uint16_t* image, int stride, const uint16_t* tile) {
    for (int y = 0; y < 8; y++, image += stride) {
        const uint16_t* row = &tile[tile_order[y * 8]];
        uint32_t pair;
        PAIR(&image[0], &row[0], PairToPs1);
        PAIR(&image[2], &row[4], PairToPs1);
        PAIR(&image[4], &row[16], PairToPs1);
        PAIR(&image[6], &row[20], PairToPs1);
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

// VRAM halfwords that a block of texels is wide, by depth.
static const uint8_t block_w[] = {TC_BLOCK / 4, TC_BLOCK / 2, TC_BLOCK};

// The first halfword of block (bx, by) of a page with no texture window. The
// rest of its columns follow without wrapping around x = 1024.
static const uint16_t* BlockStart(
    const uint16_t* vram, const TcKey* k, int bx, int by) {
    const int x = (PageX(k) + bx * block_w[k->depth]) & 1023;
    return &vram[(PageY(k) + by * TC_BLOCK) * TC_VRAM_W + x];
}

static int ClutSize(const TcKey* k) {
    return k->depth == 0 ? 16 : k->depth == 1 ? 256 : 0;
}

// The CLUT as RGBA8 texels.
static void ExpandClut(const uint16_t* vram, const TcKey* k, uint32_t* out) {
    const uint16_t* row = &vram[((k->clut >> 6) & 511) * TC_VRAM_W];
    const int x = (k->clut & 0x3F) * 16;
    for (int i = 0; i < ClutSize(k); i++) {
        out[i] = Tc_TexelRgba8(row[(x + i) & 1023]);
    }
}

// Decodes a tile whose image row y starts at src + y * TC_VRAM_W. TEXEL(x) is
// texel x of the row, as RGBA8. seen collects the texels' bits, and edge those
// that differ from the bit above: bit 6 is set for an opaque texel only.
#define PUT(at, x)                                                             \
    c = TEXEL(x);                                                              \
    row[at] = c;                                                               \
    seen |= c;                                                                 \
    edge |= c ^ (c >> 1)
#define DECODE_TILE(LOAD_ROW)                                                  \
    for (int y = 0; y < 8; y++, src += TC_VRAM_W) {                            \
        uint32_t* row = &tile[tile_order[y * 8]];                              \
        uint32_t c;                                                            \
        LOAD_ROW;                                                              \
        PUT(0, 0);                                                             \
        PUT(1, 1);                                                             \
        PUT(4, 2);                                                             \
        PUT(5, 3);                                                             \
        PUT(16, 4);                                                            \
        PUT(17, 5);                                                            \
        PUT(20, 6);                                                            \
        PUT(21, 7);                                                            \
    }

// clut: from ExpandClut, unused for 15-bit pages and with a texture window.
static unsigned DecodeBlock(
    const uint16_t* vram, const TcKey* k, const uint32_t* clut, int bx, int by,
    uint32_t* dst) {
    const uint16_t* block = BlockStart(vram, k, bx, by);
    uint32_t seen = 0, edge = 0;
    for (int ty = 0; ty < TC_BLOCK; ty += 8) {
        for (int tx = 0; tx < TC_BLOCK; tx += 8) {
            uint32_t* tile =
                &dst[Tc_PageTileAt((uint32_t)(bx * TC_BLOCK + tx),
                                   (uint32_t)(by * TC_BLOCK + ty))];
            const uint16_t* src =
                block + ty * TC_VRAM_W + tx * block_w[k->depth] / TC_BLOCK;
            if (k->twin) {
#define TEXEL(x)                                                               \
    Tc_TexelRgba8(Tc_SampleVram(                                               \
        vram, k, bx* TC_BLOCK + tx + (x), by * TC_BLOCK + ty + y))
                DECODE_TILE()
#undef TEXEL
            } else if (k->depth == 0) {
#define TEXEL(x) clut[texels >> ((x) * 4) & 15]
                DECODE_TILE(
                    const uint32_t texels = src[0] | (uint32_t)src[1] << 16)
#undef TEXEL
            } else if (k->depth == 1) {
#define TEXEL(x) clut[src[(x) / 2] >> ((x) % 2 * 8) & 255]
                DECODE_TILE()
#undef TEXEL
            } else {
#define TEXEL(x) Tc_TexelRgba8(src[x])
                DECODE_TILE()
#undef TEXEL
            }
        }
    }
    return (edge & TC_ALPHA_OPAQUE ? TC_HAS_OPAQUE : 0) |
           (seen & 0x80 ? TC_HAS_STP : 0);
}

unsigned Tc_DecodeBlock(
    const uint16_t* vram, const TcKey* k, int bx, int by, uint32_t* dst) {
    uint32_t clut[256];
    ExpandClut(vram, k, clut);
    return DecodeBlock(vram, k, clut, bx, by, dst);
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

int Tc_KeySources(const TcKey* k, uint64_t blocks, TcRect out[4]) {
    int bx0 = 0, bx1 = TC_BLOCKS_PER_ROW - 1, by0 = 0, by1 = bx1;
    if (!k->twin && blocks) { // a texture window can move texels anywhere
        unsigned columns = 0;
        by0 = Tc_LowBit(blocks) / TC_BLOCKS_PER_ROW;
        by1 = Tc_HighBit(blocks) / TC_BLOCKS_PER_ROW;
        for (int by = by0; by <= by1; by++) {
            columns |= (unsigned)(blocks >> (by * TC_BLOCKS_PER_ROW)) & 0xFF;
        }
        bx0 = Tc_LowBit(columns);
        bx1 = Tc_HighBit(columns);
    }
    const int w = block_w[k->depth];
    int n = AddWrapped(out, 0, PageX(k) + bx0 * w, PageY(k) + by0 * TC_BLOCK,
                       (bx1 - bx0 + 1) * w, (by1 - by0 + 1) * TC_BLOCK);
    if (k->depth < 2) {
        n = AddWrapped(out, n, (k->clut & 0x3F) * 16, (k->clut >> 6) & 511,
                       ClutSize(k), 1);
    }
    return n;
}

static bool ClutWraps(const TcKey* k) {
    return (k->clut & 0x3F) * 16 + ClutSize(k) > TC_VRAM_W;
}

bool Tc_UsesWrappedClut(const uint16_t* vram, const TcKey* k, uint64_t blocks) {
    const int inside = TC_VRAM_W - (k->clut & 0x3F) * 16;
    if (!ClutWraps(k)) {
        return false;
    }
    if (k->depth != 1 || k->twin) {
        return true; // not worth looking
    }
    for (; blocks; blocks &= blocks - 1) {
        const int b = Tc_LowBit(blocks);
        const uint16_t* row =
            BlockStart(vram, k, b % TC_BLOCKS_PER_ROW, b / TC_BLOCKS_PER_ROW);
        for (int y = 0; y < TC_BLOCK; y++, row += TC_VRAM_W) {
            for (int x = 0; x < TC_BLOCK / 2; x++) {
                if ((row[x] & 0xFF) >= inside || row[x] >> 8 >= inside) {
                    return true;
                }
            }
        }
    }
    return false;
}

static int BlendChannel(int back, int front, int mode) {
    int c = front;
    switch (mode) {
    case 0:
        return (back + front) >> 1;
    case 1:
        c = back + front;
        break;
    case 2:
        c = back - front;
        break;
    case 3:
        c = back + front / 4;
        break;
    }
    return c < 0 ? 0 : c > 31 ? 31 : c;
}

void Tc_BlendRect(
    uint16_t* vram, const TcRect* rect, uint16_t color, int mode) {
    uint16_t r[32], g[32], b[32]; // what each value in VRAM becomes
    for (int i = 0; i < 32; i++) {
        r[i] = (uint16_t)BlendChannel(i, color & 31, mode);
        g[i] = (uint16_t)(BlendChannel(i, color >> 5 & 31, mode) << 5);
        b[i] = (uint16_t)(BlendChannel(i, color >> 10 & 31, mode) << 10);
    }
    for (int y = rect->y; y < rect->y + rect->h; y++) {
        uint16_t* p = &vram[y * TC_VRAM_W + rect->x];
        for (int x = 0; x < rect->w; x++) {
            p[x] = r[p[x] & 31] | g[p[x] >> 5 & 31] | b[p[x] >> 10 & 31] |
                   (color & 0x8000);
        }
    }
}

void Tc_Init(TcCache* c, uint32_t* const pixels[TC_PLACES], int n_places) {
    memset(c, 0, sizeof(*c));
    c->n_places = n_places < 1           ? 1
                  : n_places > TC_PLACES ? TC_PLACES
                                         : n_places;
    for (int i = 0; i < c->n_places; i++) {
        c->pixels[i] = pixels[i];
    }
    c->frame = 1;
}

// Clips the rectangle to VRAM. Gives its rows of 16x16 blocks and, as bits, its
// columns of them.
static bool ClipToBlocks(
    int x, int y, int w, int h, int* by0, int* by1, uint64_t* columns) {
    const int x0 = x < 0 ? 0 : x, y0 = y < 0 ? 0 : y;
    const int x1 = (x + w > TC_VRAM_W ? TC_VRAM_W : x + w) - 1;
    const int y1 = (y + h > TC_VRAM_H ? TC_VRAM_H : y + h) - 1;
    if (x1 < x0 || y1 < y0) {
        return false;
    }
    const int bx0 = x0 / TC_VBLOCK, bx1 = x1 / TC_VBLOCK;
    *by0 = y0 / TC_VBLOCK;
    *by1 = y1 / TC_VBLOCK;
    *columns = (~(uint64_t)0 >> (TC_VBLOCKS_X - 1 - (bx1 - bx0))) << bx0;
    return true;
}

void Tc_NoteWrite(TcCache* c, int x, int y, int w, int h) {
    int by, by1;
    uint64_t columns;
    bool bumped = false;
    if (!ClipToBlocks(x, y, w, h, &by, &by1, &columns)) {
        return;
    }
    for (; by <= by1; by++) {
        for (uint64_t hit = c->source[by] & columns; hit; hit &= hit - 1) {
            if (!bumped) {
                c->version++;
                bumped = true;
            }
            c->block_version[by * TC_VBLOCKS_X + Tc_LowBit(hit)] = c->version;
        }
    }
}

static void MarkSources(TcCache* c, const TcKey* key, uint64_t blocks) {
    TcRect r[4];
    const int n = Tc_KeySources(key, blocks, r);
    for (int i = 0; i < n; i++) {
        int by, by1;
        uint64_t columns;
        if (ClipToBlocks(r[i].x, r[i].y, r[i].w, r[i].h, &by, &by1, &columns)) {
            for (; by <= by1; by++) {
                c->source[by] |= columns;
            }
        }
    }
}

// newest VRAM version among the 16x16 blocks of a rectangle, which may wrap
// around x = 1024
static uint32_t RectVersion(const TcCache* c, int x, int y, int w, int h) {
    uint32_t newest = 0;
    for (int by = y / TC_VBLOCK; by <= (y + h - 1) / TC_VBLOCK; by++) {
        const uint32_t* row = &c->block_version[by * TC_VBLOCKS_X];
        for (int bx = x / TC_VBLOCK; bx <= (x + w - 1) / TC_VBLOCK; bx++) {
            const uint32_t v = row[bx & (TC_VBLOCKS_X - 1)];
            newest = v > newest ? v : newest;
        }
    }
    return newest;
}

static uint32_t ClutVersion(const TcCache* c, const TcKey* k) {
    return k->depth < 2 ? RectVersion(c, (k->clut & 0x3F) * 16,
                                      (k->clut >> 6) & 511, ClutSize(k), 1)
                        : 0;
}

static uint32_t TexelVersion(const TcCache* c, const TcKey* k, int block) {
    if (k->twin) {
        return RectVersion(
            c, PageX(k), PageY(k), block_w[k->depth] * TC_BLOCKS_PER_ROW, 256);
    }
    const int w = block_w[k->depth];
    return RectVersion(
        c, PageX(k) + block % TC_BLOCKS_PER_ROW * w,
        PageY(k) + block / TC_BLOCKS_PER_ROW * TC_BLOCK, w, TC_BLOCK);
}

static inline uint32_t Mix(uint32_t h, uint32_t v) {
    h = (h ^ v) * 0x9E3779B1u;
    return h ^ (h >> 15);
}

static uint32_t HashClut(const uint16_t* vram, const TcKey* k) {
    const uint16_t* row = &vram[((k->clut >> 6) & 511) * TC_VRAM_W];
    const int x = (k->clut & 0x3F) * 16;
    uint32_t h = 0;
    for (int i = 0; i < ClutSize(k); i += 2) {
        h = Mix(
            h, row[(x + i) & 1023] | (uint32_t)row[(x + i + 1) & 1023] << 16);
    }
    return h;
}

static uint32_t HashTexels(const uint16_t* vram, const TcKey* k, int block) {
    const int bx = block % TC_BLOCKS_PER_ROW, by = block / TC_BLOCKS_PER_ROW;
    uint32_t h = 0;
    if (k->twin) {
        for (int i = 0; i < TC_BLOCK * TC_BLOCK; i++) {
            h = Mix(h, Tc_SampleVram(vram, k, bx * TC_BLOCK + i % TC_BLOCK,
                                     by * TC_BLOCK + i / TC_BLOCK));
        }
        return h;
    }
    const uint16_t* row = BlockStart(vram, k, bx, by);
    for (int y = 0; y < TC_BLOCK; y++, row += TC_VRAM_W) {
        for (int x = 0; x < block_w[k->depth]; x += 2) {
            h = Mix(h, row[x] | (uint32_t)row[x + 1] << 16);
        }
    }
    return h;
}

void Tc_BeginFrame(TcCache* c, uint32_t frame) {
    c->frame = frame;
    if (frame % TC_TRIM_FRAMES) {
        return;
    }
    memset(c->source, 0, sizeof(c->source));
    for (int i = 0; i < TC_SLOTS; i++) {
        TcEntry* e = &c->slots[i];
        if (e->valid && frame - e->last_frame > TC_TRIM_FRAMES) {
            e->valid = false;
        }
        if (e->valid) {
            MarkSources(c, &e->key, e->decoded);
        }
    }
}

static bool SameKey(const TcKey* a, const TcKey* b) {
    return a->page == b->page && a->depth == b->depth && a->clut == b->clut &&
           a->twin == b->twin;
}

static bool Holds(const TcEntry* e, const TcKey* key, bool kept) {
    return e->valid && e->kept == kept && SameKey(&e->key, key);
}

static unsigned MemoIndex(const TcKey* k) {
    const unsigned h = k->page * 31u + k->depth * 7u + k->clut * 131u + k->twin;
    return (h ^ (h >> 7)) % 256;
}

int Tc_Find(TcCache* c, const TcKey* key) {
    uint8_t* memo = &c->memo[MemoIndex(key)];
    if (Holds(&c->slots[*memo], key, false)) {
        return *memo;
    }
    for (int i = 0; i < TC_SLOTS; i++) {
        if (Holds(&c->slots[i], key, false)) {
            *memo = (uint8_t)i;
            return i;
        }
    }
    return TC_NO_SLOT;
}

uint64_t Tc_Stale(TcCache* c, int slot, const TcKey* key, uint64_t need) {
    if (slot == TC_NO_SLOT) {
        return need;
    }
    TcEntry* e = &c->slots[slot];
    if (e->current_version != c->version) {
        e->current_version = c->version;
        e->current = 0;
    }
    uint64_t check = need & e->decoded & ~e->current;
    if (check) {
        const uint32_t clut = ClutVersion(c, key);
        for (; check; check &= check - 1) {
            const int b = Tc_LowBit(check);
            if (clut <= e->version[b] &&
                TexelVersion(c, key, b) <= e->version[b]) {
                e->current |= check & -check;
            }
        }
    }
    return need & ~e->current;
}

static void NewEntry(TcEntry* e, const TcKey* key) {
    memset(e, 0, sizeof(*e));
    e->key = *key;
    e->valid = true;
    e->place = TC_NO_PLACE;
}

// A slot for a new key: a free one, else the least recently used one, but none
// that a draw of this frame samples. It has no place yet.
static int TakeSlot(TcCache* c, const TcKey* key) {
    int pick = TC_NO_SLOT;
    for (int i = 0; i < TC_SLOTS; i++) {
        const TcEntry* e = &c->slots[i];
        if (e->last_frame == c->frame && e->last_used) {
            continue;
        }
        if (pick == TC_NO_SLOT || (c->slots[pick].valid && !e->valid) ||
            (c->slots[pick].valid == e->valid &&
             e->last_used < c->slots[pick].last_used)) {
            pick = i;
        }
    }
    if (pick != TC_NO_SLOT) {
        TcEntry* e = &c->slots[pick];
        c->stats.evictions += e->valid;
        NewEntry(e, key);
        c->memo[MemoIndex(key)] = (uint8_t)pick;
    }
    return pick;
}

// The CLUT of the key in the slot has changed, and its hash is now this. Gives
// the key another slot, with the texels it had with that CLUT if they are kept.
// The slot keeps the CLUT before. Returns the slot itself when there is none to
// take.
static int ChangeClut(TcCache* c, int slot, const TcKey* key, uint32_t hash) {
    int oldest = TC_NO_SLOT, kept = 0, to = TC_NO_SLOT;
    for (int i = 0; i < TC_SLOTS && to == TC_NO_SLOT; i++) {
        const TcEntry* e = &c->slots[i];
        if (Holds(e, key, true)) {
            if (e->clut_hash == hash) {
                to = i;
            } else if (e->last_frame != c->frame &&
                       (oldest == TC_NO_SLOT ||
                        e->last_used < c->slots[oldest].last_used)) {
                oldest = i;
            }
            kept++;
        }
    }
    if (to == TC_NO_SLOT) {
        if (kept >= TC_KEPT_CLUTS && oldest != TC_NO_SLOT) {
            to = oldest;
            NewEntry(&c->slots[to], key);
        } else if ((to = TakeSlot(c, key)) == TC_NO_SLOT || to == slot) {
            return slot;
        }
    }
    c->slots[slot].kept = true;
    c->slots[to].kept = false;
    c->slots[to].current = 0;
    c->slots[to].clut_hash = hash;
    c->memo[MemoIndex(key)] = (uint8_t)to;
    return to;
}

// How a place's blocks are in use by other slots.
enum {
    USE_NONE,
    USE_OLD,    // nothing has sampled them for TC_OLD_FRAMES
    USE_RECENT, // no draw of this frame samples them
    USE_NOW,    // one does: they have to stay
};
typedef struct {
    uint8_t use[TC_PLACES];
    uint32_t last_used[TC_PLACES]; // the newest of those slots' clocks
} Places;

// What the given blocks are used for in every place. Of the slot self only what
// draws of this frame sample counts: it gives up the rest.
static void LookAtPlaces(
    const TcCache* c, int self, uint64_t blocks, Places* p) {
    memset(p, 0, sizeof(*p));
    for (int i = 0; i < TC_SLOTS; i++) {
        const TcEntry* e = &c->slots[i];
        const uint64_t now = e->last_frame == c->frame ? e->sampled : 0;
        const uint64_t held = now | (e->valid && i != self ? e->decoded : 0);
        if (!(held & blocks) || e->place == TC_NO_PLACE) {
            continue;
        }
        const uint8_t use =
            now & blocks ? USE_NOW
            : c->frame - e->last_frame > TC_OLD_FRAMES
                ? USE_OLD
                : USE_RECENT;
        if (use > p->use[e->place]) {
            p->use[e->place] = use;
        }
        if (e->last_used > p->last_used[e->place]) {
            p->last_used[e->place] = e->last_used;
        }
    }
}

// The best place for the given blocks: in the first texture that has them free,
// or old. Without any, where they were used the longest time ago.
static int PickPlace(const TcCache* c, const Places* p) {
    int pick = TC_NO_PLACE, pick_old = TC_NO_PLACE, pick_recent = TC_NO_PLACE;
    for (int i = 0; i < c->n_places; i++) {
        if (i % TC_PLACES_PER_TEXTURE == 0 && pick_old != TC_NO_PLACE) {
            break;
        }
        if (p->use[i] == USE_NONE) {
            pick = i;
            break;
        }
        if (p->use[i] == USE_OLD) {
            if (pick_old == TC_NO_PLACE ||
                p->last_used[i] < p->last_used[pick_old]) {
                pick_old = i;
            }
        } else if (p->use[i] == USE_RECENT) {
            if (pick_recent == TC_NO_PLACE ||
                p->last_used[i] < p->last_used[pick_recent]) {
                pick_recent = i;
            }
        }
    }
    return pick != TC_NO_PLACE       ? pick
           : pick_old != TC_NO_PLACE ? pick_old
                                     : pick_recent;
}

// A place for the slot, which has to write the blocks in change and wants those
// in need: the one it has when it can stay there, or TC_NO_PLACE.
static int FindPlace(
    const TcCache* c, int slot, uint64_t need, uint64_t change) {
    const TcEntry* e = &c->slots[slot];
    Places places;
    bool may_stay = false;
    if (e->place != TC_NO_PLACE) {
        LookAtPlaces(c, slot, change, &places);
        if (places.use[e->place] <= USE_OLD) {
            return e->place;
        }
        may_stay = places.use[e->place] == USE_RECENT;
        // with all it has, so that it doesn't move for each block it needs
        LookAtPlaces(c, slot, need | e->decoded, &places);
        const int whole = PickPlace(c, &places);
        if (whole != TC_NO_PLACE && places.use[whole] <= USE_OLD) {
            return whole;
        }
    }
    LookAtPlaces(c, slot, need, &places);
    const int place = PickPlace(c, &places);
    return may_stay && (place == TC_NO_PLACE || places.use[place] == USE_RECENT)
               ? e->place
               : place;
}

// The other slots lose these blocks of the place.
static void ClearBlocks(TcCache* c, int slot, int place, uint64_t blocks) {
    for (int i = 0; i < TC_SLOTS; i++) {
        TcEntry* e = &c->slots[i];
        if (i == slot || !e->valid || e->place != place ||
            !(e->decoded & blocks)) {
            continue;
        }
        e->decoded &= ~blocks;
        e->current &= ~blocks;
        e->valid = e->decoded != 0;
        c->stats.evictions++;
    }
}

int Tc_Refresh(TcCache* c, int slot, const TcKey* key, const uint16_t* vram,
               uint64_t need, uint64_t stale, uint64_t* written) {
    uint32_t clut[256];
    uint32_t hash[TC_BLOCKS];
    uint64_t change = 0;
    *written = 0;
    if (slot == TC_NO_SLOT && (slot = TakeSlot(c, key)) == TC_NO_SLOT) {
        return TC_NO_SLOT;
    }
    TcEntry* e = &c->slots[slot];
    // The part of a CLUT that wraps may have been behind when the hash was
    // taken for blocks that don't use it (Tc_UsesWrappedClut).
    if (key->depth < 2 && (!e->clut_version || ClutWraps(key) ||
                           ClutVersion(c, key) > e->clut_version)) {
        const uint32_t clut_hash = HashClut(vram, key);
        if (e->decoded && e->clut_hash != clut_hash) {
            const int before = slot;
            slot = ChangeClut(c, slot, key, clut_hash);
            e = &c->slots[slot];
            stale = need;
            if (slot == before) {
                e->decoded = 0; // with the CLUT before
            }
        }
        e->clut_hash = clut_hash;
        e->clut_version = c->version;
        // All its blocks have this CLUT: those whose texels nothing wrote to
        // since are right.
        for (uint64_t left = stale & e->decoded; left; left &= left - 1) {
            const int b = Tc_LowBit(left);
            if (TexelVersion(c, key, b) <= e->version[b]) {
                e->version[b] = c->version;
                stale &= ~(left & -left);
            }
        }
    }
    for (uint64_t left = stale; left; left &= left - 1) {
        const int b = Tc_LowBit(left);
        const uint64_t bit = left & -left;
        hash[b] = Mix(HashTexels(vram, key, b), e->clut_hash);
        if ((e->decoded & bit) && e->hash[b] == hash[b]) {
            e->version[b] = c->version;
            c->stats.unchanged++;
        } else {
            change |= bit;
        }
    }
    if (change) {
        const int place = FindPlace(c, slot, need, change);
        if (place == TC_NO_PLACE) {
            e->valid = e->decoded != 0;
            return TC_NO_SLOT;
        }
        if (place != e->place) {
            for (uint64_t left = need & ~change; left; left &= left - 1) {
                const int b = Tc_LowBit(left);
                hash[b] = e->hash[b];
            }
            if (e->last_frame == c->frame) {
                // draws of this frame still sample the old texels: leave them
                // alone
                const int moved = TakeSlot(c, key);
                if (moved == TC_NO_SLOT) {
                    return TC_NO_SLOT;
                }
                TcEntry* to = &c->slots[moved];
                to->clut_hash = e->clut_hash;
                to->clut_version = e->clut_version;
                e->valid = false;
                e = to;
                slot = moved;
            }
            c->stats.moves += e->decoded != 0;
            e->decoded = e->current = 0;
            e->place = (int8_t)place;
            change = need;
        }
        ClearBlocks(c, slot, place, change);
        MarkSources(c, key, change);
        if (key->depth < 2) {
            ExpandClut(vram, key, clut);
        }
    }
    for (uint64_t left = change; left; left &= left - 1) {
        const int b = Tc_LowBit(left);
        e->classes[b] = (uint8_t)DecodeBlock(
            vram, key, clut, b % TC_BLOCKS_PER_ROW, b / TC_BLOCKS_PER_ROW,
            c->pixels[e->place]);
        e->hash[b] = hash[b];
        e->version[b] = c->version;
        c->stats.blocks_decoded++;
    }
    e->decoded |= change;
    e->current_version = c->version;
    e->current |= need;
    *written = change;
    return slot;
}

unsigned Tc_Use(TcCache* c, int slot, uint64_t blocks) {
    TcEntry* e = &c->slots[slot];
    unsigned classes = 0;
    if (e->last_frame != c->frame) {
        e->last_frame = c->frame;
        e->sampled = 0;
    }
    e->sampled |= blocks;
    e->last_used = ++c->clock;
    for (; blocks; blocks &= blocks - 1) {
        classes |= e->classes[Tc_LowBit(blocks)];
    }
    return classes;
}
