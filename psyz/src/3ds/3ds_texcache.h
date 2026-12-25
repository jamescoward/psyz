// SPDX-License-Identifier: MPL-2.0
// CPU side of the New 3DS renderer, free of libctru so it builds and is
// tested on the host (tests/test_3ds_texcache.c):
// * PICA200 texture layout: 8x8 Morton tiles, rows stored bottom-up;
// * PS1 <-> PICA texel formats;
// * PS1 texture pages decoded through their CLUT into PICA RGBA8 textures;
// * a cache of decoded pages, checked against VRAM writes block by block.
//
// The PICA200 has no paletted textures and no programmable fragment stage,
// so 4-bit and 8-bit pages are expanded on the CPU, as the PSP backend does
// for its texture page and CLUT caches (src/psp/psp_gpu.c).
//
// The tiling and row order follow P3P3DS (platform/3ds/gpu_renderer.cpp,
// tiled_index and tiled_row, https://github.com/endercodezz/P3P3DS, MIT,
// Copyright (c) 2026 endercodezz and contributors; see LICENSE.P3P3DS), which
// measured them on hardware and in Azahar.
#ifndef PSYZ_3DS_TEXCACHE_H
#define PSYZ_3DS_TEXCACHE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define TC_VRAM_W 1024
#define TC_VRAM_H 512

// ===== bit masks =====

// Position of the lowest and highest set bit; mask is not 0.
#ifdef _MSC_VER // the host tests
static inline int Tc_LowBit(uint64_t mask) {
    int bit = 0;
    for (; !(mask & 1); mask >>= 1) {
        bit++;
    }
    return bit;
}
static inline int Tc_HighBit(uint64_t mask) {
    int bit = -1;
    for (; mask; mask >>= 1) {
        bit++;
    }
    return bit;
}
#else
static inline int Tc_LowBit(uint64_t mask) { return __builtin_ctzll(mask); }
static inline int Tc_HighBit(uint64_t mask) {
    return 63 - __builtin_clzll(mask);
}
#endif

// ===== PICA texture layout =====

// Index of texel (x, row) in a tiled surface w texels wide, where row is the
// memory row. Tiles are 8x8, Morton ordered inside, row-major between them.
static inline uint32_t Tc_TiledIndex(uint32_t x, uint32_t row, uint32_t w) {
    uint32_t m = (x & 1u) | ((row & 1u) << 1) | ((x & 2u) << 1) |
                 ((row & 2u) << 2) | ((x & 4u) << 2) | ((row & 4u) << 3);
    return ((row >> 3) * (w >> 3) + (x >> 3)) * 64u + m;
}

// Memory row holding image row y of a surface h rows tall: image row 0 (the
// PS1 top row) is the last memory row. Render targets use the same order when
// the projection maps PS1 y = 0 to NDC y = -1, so textures, render targets
// and CPU uploads agree.
static inline uint32_t Tc_ImageRow(uint32_t y, uint32_t h) {
    return h - 1u - y;
}

// Index of image texel (x, y), y = 0 at the top, in a tiled w x h surface.
static inline uint32_t Tc_ImageIndex(
    uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    return Tc_TiledIndex(x, Tc_ImageRow(y, h), w);
}

// Index in a tiled w x h surface of the 8x8 tile that holds image texels
// (x .. x + 7, y .. y + 7); x and y are multiples of 8.
static inline uint32_t Tc_TileAt(
    uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    return (((h - 1u - y) >> 3) * (w >> 3) + (x >> 3)) * 64u;
}

// One 8x8 tile of a row-major PS1 image, stride texels from row to row, to and
// from a tile of an RGBA5551 surface.
void Tc_TileFromPs1(uint16_t* tile, const uint16_t* image, int stride);
void Tc_TileToPs1(uint16_t* image, int stride, const uint16_t* tile);

// Row-major image (y = 0 at the top) <-> tiled surface. w and h are
// multiples of 8.
void Tc_Swizzle16(uint16_t* dst, const uint16_t* src, int w, int h);
void Tc_Unswizzle16(uint16_t* dst, const uint16_t* src, int w, int h);
void Tc_Swizzle32(uint32_t* dst, const uint32_t* src, int w, int h);

// ===== texel formats =====

// PS1 15-bit colour + mask bit (r 0-4, g 5-9, b 10-14, mask 15) <-> PICA
// RGBA5551 (r 11-15, g 6-10, b 1-5, a 0). Lossless both ways: the mask bit
// is the alpha bit, so the render target keeps the PS1 mask.
static inline uint16_t Tc_Ps1ToRgba5551(uint16_t c) {
    return (uint16_t)(((c & 0x1Fu) << 11) | (((c >> 5) & 0x1Fu) << 6) |
                      (((c >> 10) & 0x1Fu) << 1) | (c >> 15));
}
static inline uint16_t Tc_Rgba5551ToPs1(uint16_t c) {
    return (uint16_t)(((c >> 11) & 0x1Fu) | (((c >> 6) & 0x1Fu) << 5) |
                      (((c >> 1) & 0x1Fu) << 10) | ((c & 1u) << 15));
}

// Texel alpha classes. A PS1 texel is transparent (0x0000), opaque, or
// semi-transparent (STP bit set: blended by semi-transparent primitives).
// The alpha test separates them, and the alpha written to the RGBA5551 render
// target becomes the mask bit: 0x40 writes 0, 0xC0 writes 1. Adding 0x80 in
// the texture combiner forces the mask bit (SetMask) and keeps the classes
// apart: 0x80 transparent, 0xC0 opaque, 0xFF semi-transparent.
#define TC_ALPHA_TRANSPARENT 0x00u
#define TC_ALPHA_OPAQUE 0x40u
#define TC_ALPHA_STP 0xC0u

// PS1 texel -> PICA RGBA8 (r in the top byte, alpha in the low byte). The
// 5-bit channels widen as c << 3, as in the PS1's own pipeline: the write to
// the RGBA5551 target truncates them back exactly, and modulation by 128
// (2 x texel x 128/255) stays inside the same 5-bit step. Widening with
// (c << 3) | (c >> 2) would round 29 * 8 + 7 = 239 up to 240, one step high.
static inline uint32_t Tc_TexelRgba8(uint16_t c) {
    uint32_t r = c & 0x1Fu, g = (c >> 5) & 0x1Fu, b = (c >> 10) & 0x1Fu;
    uint32_t a = !c              ? TC_ALPHA_TRANSPARENT
                 : (c & 0x8000u) ? TC_ALPHA_STP
                                 : TC_ALPHA_OPAQUE;
    return (r << 27) | (g << 19) | (b << 11) | a;
}

// ===== texture pages =====

// What a textured primitive samples: a page, its colour depth, the CLUT and
// the texture window. Two keys that compare equal decode to the same texels.
typedef struct {
    uint8_t page; // tpage bits 0-4: x = (page & 15) * 64, y = (page >> 4) * 256
    uint8_t depth; // 0: 4-bit, 1: 8-bit, 2 and 3: 16-bit
    uint16_t clut; // 0 for 16-bit pages
    uint32_t twin; // texture window: mask x, mask y, offset x, offset y (5 bits
                   // each)
} TcKey;

// tpage: the PS1 tpage word (bits 0-4 page, 7-8 depth); clut: the PS1 clut
// word; twin: the GP0(E2h) texture window bits (0-19).
TcKey Tc_MakeKey(uint16_t tpage, uint16_t clut, uint32_t twin);

// A decoded page is TC_PAGE_SIZE texels square, sampled with u, v in 0-255
// (and repeating). It is decoded in blocks of TC_BLOCK texels on demand.
#define TC_PAGE_SIZE 256
#define TC_BLOCK 32
#define TC_BLOCKS_PER_ROW (TC_PAGE_SIZE / TC_BLOCK)

// The PS1 texel the GPU samples at (u, v), from VRAM (1024x512 halfwords,
// row-major), as the software rasterizer's SampleTexture.
uint16_t Tc_SampleVram(const uint16_t* vram, const TcKey* key, int u, int v);

// Decoded pages lie side by side and on top of each other in tiled RGBA8
// textures TC_TEXTURE_SIZE texels square. A page starts at its first tile in
// memory, the one at its bottom left. This is the index from there of the 8x8
// tile that holds texels (x .. x + 7, y .. y + 7), multiples of 8, y = 0 at the
// top.
#define TC_TEXTURE_SIZE 1024
static inline uint32_t Tc_PageTileAt(uint32_t x, uint32_t y) {
    return (((TC_PAGE_SIZE - 1u - y) >> 3) * (TC_TEXTURE_SIZE >> 3) +
            (x >> 3)) *
           64u;
}

// Decodes block (bx, by) of the page into dst, where it starts. Returns the
// classes found: bit 0 opaque texels, bit 1 STP texels.
#define TC_HAS_OPAQUE 1u
#define TC_HAS_STP 2u
unsigned Tc_DecodeBlock(
    const uint16_t* vram, const TcKey* key, int bx, int by, uint32_t* dst);

// VRAM rectangles that the given blocks of a page are decoded from (bit
// by * 8 + bx): a box around their texels, and the CLUT, split where they wrap
// around x = 1024. Returns the number of rectangles (at most 4).
typedef struct {
    int x, y, w, h;
} TcRect;
int Tc_KeySources(const TcKey* key, uint64_t blocks, TcRect out[4]);

// Whether any texel of these blocks has a colour of its CLUT past x = 1023,
// which wraps to x = 0. An 8-bit texture may use the first colours only, and a
// framebuffer be where the others would be.
bool Tc_UsesWrappedClut(
    const uint16_t* vram, const TcKey* key, uint64_t blocks);

// Draws a rectangle of one colour, inside VRAM, over a PS1 image of VRAM: mode
// is the PS1 blend mode (0 to 3), or -1 for an opaque one. Every pixel gets the
// colour's bit 15, for a game that forces the mask bit. The mask isn't checked.
void Tc_BlendRect(uint16_t* vram, const TcRect* rect, uint16_t color, int mode);

// ===== VRAM write tracking =====

// VRAM is tracked in blocks of 16x16 halfwords. PS1 layouts put CLUTs and
// textures right next to framebuffers (a CLUT on row 480 under a buffer at
// rows 240-479): with coarser blocks every draw would also invalidate them.
#define TC_VBLOCK 16
#define TC_VBLOCKS_X (TC_VRAM_W / TC_VBLOCK)
#define TC_VBLOCKS_Y (TC_VRAM_H / TC_VBLOCK)
#define TC_VBLOCKS (TC_VBLOCKS_X * TC_VBLOCKS_Y)

// ===== cache =====

// A slot holds what is known of one page with one CLUT, and a place is room for
// one decoded page in a texture. Slots share a place when they use different
// blocks of it, each at its own texture coordinates: a game that keeps many
// small textures with a CLUT each in a page needs one place for all of them.
// Tc_Init takes how many places there really are, up to TC_PLACES. When a frame
// samples more than fits, every miss needs a new GPU frame.
#define TC_SLOTS 192
#define TC_PLACES 64
#define TC_NO_PLACE (-1)
// Places in one texture. Primitives whose texels are in the same texture can go
// in the same draw call, so the first textures are filled first.
#define TC_PLACES_PER_TEXTURE                                                  \
    ((TC_TEXTURE_SIZE / TC_PAGE_SIZE) * (TC_TEXTURE_SIZE / TC_PAGE_SIZE))
// Texels that no draw has sampled for this many frames give way before another
// texture is begun.
#define TC_OLD_FRAMES 30

#define TC_BLOCKS (TC_BLOCKS_PER_ROW * TC_BLOCKS_PER_ROW)

// A page's blocks are bits by * 8 + bx of a 64-bit mask.
typedef struct {
    TcKey key;
    bool valid;
    bool kept;    // it has an earlier CLUT of a key that another slot now holds
    int8_t place; // where its blocks are, or TC_NO_PLACE
    uint64_t decoded;         // blocks that hold texels
    uint64_t current;         // those that match VRAM as of current_version
    uint32_t current_version; // VRAM version
    uint64_t sampled;         // blocks that draws of last_frame sample
    uint32_t last_frame;      // frame of the last draw that sampled it
    uint32_t last_used;       // LRU clock
    uint32_t clut_version;    // VRAM version clut_hash was taken at
    uint32_t clut_hash;
    // for each block: the VRAM version it was last found to match, the hash
    // of what it was decoded from, and its TC_HAS_* classes
    uint32_t version[TC_BLOCKS];
    uint32_t hash[TC_BLOCKS];
    uint8_t classes[TC_BLOCKS];
} TcEntry;

// A game may tint a CLUT more than once a frame, and draw with it each time:
// the same few CLUTs then come back in every frame. This many slots keep a
// page with the CLUTs before the last one.
#define TC_KEPT_CLUTS 3

typedef struct {
    TcEntry slots[TC_SLOTS];
    int n_places;                // places in use, up to TC_PLACES
    uint32_t* pixels[TC_PLACES]; // where each place starts
    uint32_t block_version[TC_VBLOCKS];
    uint32_t version; // bumped by every VRAM write into a source
    // One bit for each 16x16 block of VRAM that cached texels were decoded
    // from. Writes anywhere else, as into a framebuffer, change nothing here.
    uint64_t source[TC_VBLOCKS_Y];
    uint32_t clock;
    uint32_t frame;    // GPU frame being built: its draws are not executed yet
    uint8_t memo[256]; // slot each key was last found in, by key hash
    struct {
        // lookups of a page that had all its blocks, and that did not; blocks
        // decoded; blocks written to but found unchanged; pages moved to
        // another place; pages that lost blocks to another
        uint32_t hits, misses, blocks_decoded, unchanged, moves, evictions;
    } stats;
} TcCache;

// pixels[i] is where each of the first n_places places (1 to TC_PLACES) starts
// in its texture.
void Tc_Init(TcCache* c, uint32_t* const pixels[TC_PLACES], int n_places);

// Records a VRAM write: every block decoded from the rectangle is checked
// before its next use, and decoded again if what it was decoded from changed.
void Tc_NoteWrite(TcCache* c, int x, int y, int w, int h);

// A new GPU frame starts: the GPU has finished every draw of earlier frames,
// so their textures may be overwritten. Every TC_TRIM_FRAMES frames, pages that
// were not sampled since the last time are dropped, and what only they were
// decoded from is no longer a source.
#define TC_TRIM_FRAMES 256
void Tc_BeginFrame(TcCache* c, uint32_t frame);

// No slot.
#define TC_NO_SLOT (-1)

// The slot that holds key, or TC_NO_SLOT.
int Tc_Find(TcCache* c, const TcKey* key);

// Which of the blocks in need may not match VRAM any more, or are not decoded
// yet, in the slot Tc_Find gave (or TC_NO_SLOT: all of them). Before
// Tc_Refresh, the caller makes sure that VRAM is up to date in their
// Tc_KeySources.
uint64_t Tc_Stale(TcCache* c, int slot, const TcKey* key, uint64_t need);

// Brings the stale blocks of key up to date with VRAM. slot is what Tc_Find
// gave. Returns the slot that has all the blocks in need, which is another one
// when draws of the current frame still sample texels that had to change or
// when the CLUT did, or
// TC_NO_SLOT when the frame samples every place: the caller must submit the
// frame and wait for the GPU, then call Tc_BeginFrame and retry from Tc_Find.
// *written gets the blocks whose texels were written: the caller flushes the
// data cache.
int Tc_Refresh(TcCache* c, int slot, const TcKey* key, const uint16_t* vram,
               uint64_t need, uint64_t stale, uint64_t* written);

// A draw of the current frame samples the given blocks of the slot. Returns
// their TC_HAS_* classes.
unsigned Tc_Use(TcCache* c, int slot, uint64_t blocks);

#endif
