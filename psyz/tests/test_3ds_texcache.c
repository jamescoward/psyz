// SPDX-License-Identifier: MPL-2.0
// Host tests for the New 3DS renderer's CPU side (src/3ds/3ds_texcache.c):
// PICA200 tiling, texel formats, texture page decoding through the CLUT and
// the invalidation of decoded pages by VRAM writes. The code is plain C, so
// these run on every target.
#include <stdlib.h>
#include <string.h>
#include "../src/3ds/3ds_texcache.h"
#include "ztest.h"

static uint32_t rng = 1;
static uint16_t Rand16(void) {
    rng = rng * 1664525u + 1013904223u;
    return (uint16_t)(rng >> 16);
}

static uint16_t* NewVram(void) {
    uint16_t* vram = malloc(TC_VRAM_W * TC_VRAM_H * sizeof(uint16_t));
    rng = 12345;
    for (int i = 0; vram && i < TC_VRAM_W * TC_VRAM_H; i++) {
        uint16_t c = Rand16();
        // plenty of the special values: transparent, STP black, STP colour
        switch (c & 7) {
        case 0:
            c = 0;
            break;
        case 1:
            c = 0x8000;
            break;
        }
        vram[i] = c;
    }
    return vram;
}

// ===== tiling =====

ZTEST(tex3ds, tiled_index_is_morton_in_8x8_tiles) {
    // memory order inside a tile: x0 y0, x1 y0, x0 y1, x1 y1, x2 y0...
    zexpect_u32_eq(0, Tc_TiledIndex(0, 0, 8));
    zexpect_u32_eq(1, Tc_TiledIndex(1, 0, 8));
    zexpect_u32_eq(2, Tc_TiledIndex(0, 1, 8));
    zexpect_u32_eq(3, Tc_TiledIndex(1, 1, 8));
    zexpect_u32_eq(4, Tc_TiledIndex(2, 0, 8));
    zexpect_u32_eq(63, Tc_TiledIndex(7, 7, 8));
    // tiles are row-major
    zexpect_u32_eq(64, Tc_TiledIndex(8, 0, 16));
    zexpect_u32_eq(128, Tc_TiledIndex(0, 8, 16));
    zexpect_u32_eq(64 * 128, Tc_TiledIndex(0, 8, 1024));
}

ZTEST(tex3ds, image_rows_are_stored_bottom_up) {
    // the top image row is the last memory row
    zexpect_u32_eq(Tc_TiledIndex(0, 7, 8), Tc_ImageIndex(0, 0, 8, 8));
    zexpect_u32_eq(0, Tc_ImageIndex(0, 7, 8, 8));
    zexpect_u32_eq(Tc_TiledIndex(5, 511, 1024), Tc_ImageIndex(5, 0, 1024, 512));
}

ZTEST(tex3ds, tiled_index_is_a_bijection) {
    enum { W = 64, H = 32 };
    static uint8_t seen[W * H];
    memset(seen, 0, sizeof(seen));
    for (uint32_t y = 0; y < H; y++) {
        for (uint32_t x = 0; x < W; x++) {
            uint32_t i = Tc_ImageIndex(x, y, W, H);
            zassert_u32_lt(W * H, i);
            seen[i]++;
        }
    }
    for (int i = 0; i < W * H; i++) {
        zexpect_u8_eq(1, seen[i]);
    }
}

ZTEST(tex3ds, swizzle_round_trip) {
    enum { W = 1024, H = 64 };
    uint16_t* src = malloc(W * H * sizeof(uint16_t));
    uint16_t* tiled = malloc(W * H * sizeof(uint16_t));
    uint16_t* back = malloc(W * H * sizeof(uint16_t));
    zassert_ptr_ne(NULL, back);
    rng = 7;
    for (int i = 0; i < W * H; i++) {
        src[i] = Rand16();
    }
    Tc_Swizzle16(tiled, src, W, H);
    zexpect_u16_eq(src[0], tiled[Tc_ImageIndex(0, 0, W, H)]);
    zexpect_u16_eq(src[3 * W + 9], tiled[Tc_ImageIndex(9, 3, W, H)]);
    Tc_Unswizzle16(back, tiled, W, H);
    zexpect_s32_eq(0, memcmp(src, back, W * H * sizeof(uint16_t)));

    uint32_t img[16 * 8], t32[16 * 8];
    for (int i = 0; i < 16 * 8; i++) {
        img[i] = (uint32_t)i * 0x01010101u;
    }
    Tc_Swizzle32(t32, img, 16, 8);
    for (int y = 0; y < 8; y++) {
        for (int x = 0; x < 16; x++) {
            zexpect_u32_eq(img[y * 16 + x], t32[Tc_ImageIndex(x, y, 16, 8)]);
        }
    }
    free(src);
    free(tiled);
    free(back);
}

// ===== texel formats =====

ZTEST(tex3ds, tiles_match_the_whole_surface) {
    static uint16_t image[32 * 16], tiled[32 * 16], back[32 * 16];
    for (int i = 0; i < 32 * 16; i++) {
        image[i] = (uint16_t)(i * 2654435761u >> 13);
    }
    for (uint32_t y = 0; y < 16; y += 8) {
        for (uint32_t x = 0; x < 32; x += 8) {
            const uint32_t tile = Tc_TileAt(x, y, 32, 16);
            Tc_TileFromPs1(&tiled[tile], &image[y * 32 + x], 32);
            Tc_TileToPs1(&back[y * 32 + x], 32, &tiled[tile]);
        }
    }
    for (uint32_t y = 0; y < 16; y++) {
        for (uint32_t x = 0; x < 32; x++) {
            zexpect_u16_eq(Tc_Ps1ToRgba5551(image[y * 32 + x]),
                           tiled[Tc_ImageIndex(x, y, 32, 16)]);
            zexpect_u16_eq(image[y * 32 + x], back[y * 32 + x]);
        }
    }
}

ZTEST(tex3ds, pages_fill_the_texture) {
    // where a page starts in the whole texture, and its tiles from there
    for (uint32_t page = 0; page < 16; page++) {
        const uint32_t px = page % 4 * TC_PAGE_SIZE,
                       py = page / 4 * TC_PAGE_SIZE;
        const uint32_t start = Tc_TileAt(
            px, py + TC_PAGE_SIZE - 8, TC_TEXTURE_SIZE, TC_TEXTURE_SIZE);
        int wrong = 0;
        for (uint32_t y = 0; y < TC_PAGE_SIZE; y += 8) {
            for (uint32_t x = 0; x < TC_PAGE_SIZE; x += 8) {
                wrong +=
                    start + Tc_PageTileAt(x, y) !=
                    Tc_TileAt(px + x, py + y, TC_TEXTURE_SIZE, TC_TEXTURE_SIZE);
            }
        }
        zexpect_s32_eq(0, wrong);
    }
}

ZTEST(tex3ds, rgba5551_is_lossless) {
    for (uint32_t c = 0; c < 0x10000; c++) {
        zassert_u16_eq(c, Tc_Rgba5551ToPs1(Tc_Ps1ToRgba5551((uint16_t)c)));
        zassert_u16_eq(c, Tc_Ps1ToRgba5551(Tc_Rgba5551ToPs1((uint16_t)c)));
    }
    // red in the top bits, the mask bit in the alpha bit
    zexpect_u16_eq(0xF800, Tc_Ps1ToRgba5551(0x001F));
    zexpect_u16_eq(0x07C0, Tc_Ps1ToRgba5551(0x03E0));
    zexpect_u16_eq(0x003E, Tc_Ps1ToRgba5551(0x7C00));
    zexpect_u16_eq(0x0001, Tc_Ps1ToRgba5551(0x8000));
}

ZTEST(tex3ds, texel_alpha_classes) {
    zexpect_u32_eq(0x00000000, Tc_TexelRgba8(0x0000));
    zexpect_u32_eq(TC_ALPHA_STP, Tc_TexelRgba8(0x8000)); // STP black is drawn
    zexpect_u32_eq(0xF8F8F800 | TC_ALPHA_OPAQUE, Tc_TexelRgba8(0x7FFF));
    zexpect_u32_eq(0xF8000000 | TC_ALPHA_STP, Tc_TexelRgba8(0x801F));
    // 5-bit 16 widens to 0x80, as on the PS1
    zexpect_u32_eq(0x00008000 | TC_ALPHA_OPAQUE, Tc_TexelRgba8(16 << 10));
}

// ===== decoding =====

ZTEST(tex3ds, make_key) {
    TcKey k = Tc_MakeKey(0x1FF, 0x1234, 0xFFFFFFFF);
    zexpect_u8_eq(31, k.page);
    zexpect_u8_eq(2, k.depth); // the reserved depth 3 samples as 15-bit
    zexpect_u16_eq(0, k.clut); // no CLUT for 15-bit pages
    zexpect_u32_eq(0xFFFFF, k.twin);
    k = Tc_MakeKey(0x0085, 0x7FC0, 0);
    zexpect_u8_eq(5, k.page);
    zexpect_u8_eq(1, k.depth);
    zexpect_u16_eq(0x7FC0, k.clut);
}

// Decodes every block of key and compares each texel with Tc_SampleVram.
static void ExpectDecodeMatches(const uint16_t* vram, TcKey key) {
    // a page at the bottom left of a texture that is one page high
    uint32_t* page = malloc(TC_TEXTURE_SIZE * TC_PAGE_SIZE * sizeof(uint32_t));
    zassert_ptr_ne(NULL, page);
    unsigned classes = 0;
    for (int by = 0; by < TC_BLOCKS_PER_ROW; by++) {
        for (int bx = 0; bx < TC_BLOCKS_PER_ROW; bx++) {
            classes |= Tc_DecodeBlock(vram, &key, bx, by, page);
        }
    }
    unsigned expected_classes = 0;
    int mismatches = 0;
    for (int v = 0; v < TC_PAGE_SIZE; v++) {
        for (int u = 0; u < TC_PAGE_SIZE; u++) {
            uint16_t c = Tc_SampleVram(vram, &key, u, v);
            expected_classes |= !c             ? 0
                                : (c & 0x8000) ? TC_HAS_STP
                                               : TC_HAS_OPAQUE;
            uint32_t got =
                page[Tc_ImageIndex(u, v, TC_TEXTURE_SIZE, TC_PAGE_SIZE)];
            if (got != Tc_TexelRgba8(c) && !mismatches++) {
                zexpect_u32_eq(Tc_TexelRgba8(c), got);
            }
        }
    }
    zexpect_s32_eq(0, mismatches);
    zexpect_u32_eq(expected_classes, classes);
    free(page);
}

ZTEST(tex3ds, decode_matches_the_ps1_sampler) {
    uint16_t* vram = NewVram();
    zassert_ptr_ne(NULL, vram);
    // tpage: page bits 0-4, depth bits 7-8; clut: x / 16 bits 0-5, y 6-14
    static const struct {
        uint16_t tpage, clut;
        uint32_t twin;
    } cases[] = {
        {0x0000 | 0x05, (100 << 6) | 3, 0},       // 4-bit
        {0x0080 | 0x13, (511 << 6) | 63, 0},      // 8-bit, CLUT wraps
        {0x0080 | 0x0F, (2 << 6) | 0, 0},         // 8-bit, page wraps
        {0x0100 | 0x0E, 0, 0},                    // 15-bit, page wraps
        {0x0000 | 0x10, (7 << 6) | 1, 0x0F << 0}, // 4-bit, window x
        {0x0080 | 0x02, (9 << 6) | 5,             // 8-bit, window x and y
         0x1F | (0x07 << 5) | (0x0A << 10) | (0x03 << 15)},
        {0x0100 | 0x1F, 0, 0x03 | (0x1C << 5) | (0x01 << 10) | (0x14 << 15)},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); i++) {
        ExpectDecodeMatches(
            vram, Tc_MakeKey(cases[i].tpage, cases[i].clut, cases[i].twin));
    }
    free(vram);
}

ZTEST(tex3ds, key_sources_split_at_the_vram_edge) {
    TcRect r[4];
    // 8-bit page 15: x 960, 128 halfwords wide
    TcKey k = Tc_MakeKey(0x0080 | 0x0F, (5 << 6) | 63, 0);
    zassert_s32_eq(4, Tc_KeySources(&k, ~0ull, r));
    zexpect_s32_eq(960, r[0].x);
    zexpect_s32_eq(64, r[0].w);
    zexpect_s32_eq(0, r[1].x);
    zexpect_s32_eq(64, r[1].w);
    zexpect_s32_eq(256, r[1].h);
    // the CLUT: 256 entries from x 1008
    zexpect_s32_eq(1008, r[2].x);
    zexpect_s32_eq(16, r[2].w);
    zexpect_s32_eq(5, r[2].y);
    zexpect_s32_eq(1, r[2].h);
    zexpect_s32_eq(240, r[3].w);
    // 4-bit page 0 at y 256: one page rect, one CLUT rect
    k = Tc_MakeKey(0x10, 0, 0);
    zassert_s32_eq(2, Tc_KeySources(&k, ~0ull, r));
    zexpect_s32_eq(256, r[0].y);
    zexpect_s32_eq(64, r[0].w);
    zexpect_s32_eq(16, r[1].w);
    // blocks (2, 1) and (3, 4) only: 8 halfwords for each column
    zassert_s32_eq(2, Tc_KeySources(&k, 1ull << 10 | 1ull << 35, r));
    zexpect_s32_eq(16, r[0].x);
    zexpect_s32_eq(16, r[0].w);
    zexpect_s32_eq(256 + 32, r[0].y);
    zexpect_s32_eq(4 * 32, r[0].h);
}

ZTEST(tex3ds, wrapped_clut_counts_when_texels_use_it) {
    uint16_t* vram = NewVram();
    // 8-bit page 1, CLUT at (832, 193): 192 colours are left of the edge
    TcKey k = Tc_MakeKey(0x0080 | 0x01, (193 << 6) | 52, 0);
    for (int y = 0; y < 256; y++) {
        for (int x = 64; x < 192; x++) {
            vram[y * TC_VRAM_W + x] = 191 << 8 | 191;
        }
    }
    zexpect_s32_eq(0, Tc_UsesWrappedClut(vram, &k, ~0ull));
    // texel (33, 40), in block (1, 1)
    vram[40 * TC_VRAM_W + 64 + 16] = 192 << 8;
    zexpect_s32_eq(1, Tc_UsesWrappedClut(vram, &k, ~0ull));
    zexpect_s32_eq(1, Tc_UsesWrappedClut(vram, &k, 1ull << 9));
    zexpect_s32_eq(0, Tc_UsesWrappedClut(vram, &k, 1ull << 10));
    // the whole CLUT is left of the edge
    k = Tc_MakeKey(0x0080 | 0x01, (193 << 6) | 48, 0);
    zexpect_s32_eq(0, Tc_UsesWrappedClut(vram, &k, ~0ull));
    // 15-bit pages have none
    k = Tc_MakeKey(0x0100 | 0x01, (193 << 6) | 63, 0);
    zexpect_s32_eq(0, Tc_UsesWrappedClut(vram, &k, ~0ull));
    free(vram);
}

// One channel as sdl3_software.c's WritePixel blends it.
static int Blended(int back, int front, int mode) {
    int c = mode == 0   ? (back + front) >> 1
            : mode == 1 ? back + front
            : mode == 2 ? back - front
            : mode == 3 ? back + front / 4
                        : front;
    return c < 0 ? 0 : c > 31 ? 31 : c;
}

ZTEST(tex3ds, blend_rect_blends_as_the_ps1) {
    uint16_t* before = NewVram();
    uint16_t* vram = NewVram();
    const TcRect rect = {33, 241, 150, 13};
    for (int mode = -1; mode < 4; mode++) {
        // two of the modes with the mask bit forced
        const uint16_t color = (Rand16() & 0x7FFF) | (mode & 1 ? 0 : 0x8000);
        int wrong = 0;
        memcpy(vram, before, TC_VRAM_W * TC_VRAM_H * sizeof(uint16_t));
        Tc_BlendRect(vram, &rect, color, mode);
        for (int i = 0; i < TC_VRAM_W * TC_VRAM_H; i++) {
            const int x = i % TC_VRAM_W, y = i / TC_VRAM_W;
            uint16_t want = before[i];
            if (x >= rect.x && x < rect.x + rect.w && y >= rect.y &&
                y < rect.y + rect.h) {
                want = color & 0x8000;
                for (int shift = 0; shift < 15; shift += 5) {
                    want |= (uint16_t)(Blended(before[i] >> shift & 31,
                                               color >> shift & 31, mode)
                                       << shift);
                }
            }
            wrong += vram[i] != want;
        }
        zexpect_s32_eq(0, wrong);
    }
    free(vram);
    free(before);
}

// ===== cache =====

static uint32_t* scratch_page;
static TcCache cache;

// every place shares one surface: these tests look at the bookkeeping only
static void InitCache(void) {
    uint32_t* pixels[TC_PLACES];
    if (!scratch_page) {
        scratch_page =
            malloc(TC_TEXTURE_SIZE * TC_PAGE_SIZE * sizeof(uint32_t));
    }
    for (int i = 0; i < TC_PLACES; i++) {
        pixels[i] = scratch_page;
    }
    Tc_Init(&cache, pixels, TC_PLACES);
    Tc_BeginFrame(&cache, 1);
}

// What a draw does with the blocks it samples. Returns the slot, and in
// written the number of blocks decoded.
static int written;
static int Sample(const uint16_t* vram, const TcKey* k, uint64_t need) {
    uint64_t blocks = 0;
    int slot = Tc_Find(&cache, k);
    uint64_t stale = Tc_Stale(&cache, slot, k, need);
    if (stale) {
        slot = Tc_Refresh(&cache, slot, k, vram, need, stale, &blocks);
    }
    for (written = 0; blocks; blocks &= blocks - 1) {
        written++;
    }
    if (slot != TC_NO_SLOT) {
        Tc_Use(&cache, slot, need);
    }
    return slot;
}

#define ALL_BLOCKS (~(uint64_t)0)

ZTEST(tex3ds, cache_decodes_lazily) {
    uint16_t* vram = NewVram();
    InitCache();
    TcKey k = Tc_MakeKey(0x0080 | 0x03, (480 << 6) | 2, 0);
    int slot = Sample(vram, &k, 1);
    zassert_s32_ne(TC_NO_SLOT, slot);
    zexpect_s32_eq(1, written);
    zexpect_s32_eq(slot, Sample(vram, &k, 1));
    zexpect_s32_eq(0, written);
    zexpect_s32_eq(slot, Sample(vram, &k, ALL_BLOCKS));
    zexpect_s32_eq(63, written);
    // another CLUT is another texture
    TcKey k2 = Tc_MakeKey(0x0080 | 0x03, (481 << 6) | 2, 0);
    zexpect_s32_eq(TC_NO_SLOT, Tc_Find(&cache, &k2));
    zexpect_s32_ne(slot, Sample(vram, &k2, 1));
    free(vram);
}

ZTEST(tex3ds, only_blocks_that_changed_are_decoded) {
    uint16_t* vram = NewVram();
    InitCache();
    // 4-bit page 1 (x 64-127, y 0-255), CLUT at (32, 300)
    TcKey k = Tc_MakeKey(0x01, (300 << 6) | 2, 0);
    int slot = Sample(vram, &k, ALL_BLOCKS);

    // elsewhere: nothing to look at
    Tc_BeginFrame(&cache, 2);
    Tc_NoteWrite(&cache, 512, 0, 64, 64);
    Tc_NoteWrite(&cache, 0, 320, 64, 1);
    zexpect_u32_eq(0, (uint32_t)Tc_Stale(&cache, slot, &k, ALL_BLOCKS));

    // the same texels again: looked at, and kept
    Tc_NoteWrite(&cache, 100, 200, 4, 4);
    zexpect_s32_eq(slot, Sample(vram, &k, ALL_BLOCKS));
    zexpect_s32_eq(0, written);
    zexpect_u32_ne(0, cache.stats.unchanged);

    // another texel: its block only, in place
    Tc_BeginFrame(&cache, 3);
    vram[200 * TC_VRAM_W + 100] ^= 0x0100;
    Tc_NoteWrite(&cache, 100, 200, 1, 1);
    zexpect_s32_eq(slot, Sample(vram, &k, ALL_BLOCKS));
    zexpect_s32_eq(1, written);

    // another colour: every block, in another slot
    Tc_BeginFrame(&cache, 4);
    vram[300 * TC_VRAM_W + 40] ^= 0x0100;
    Tc_NoteWrite(&cache, 40, 300, 1, 1);
    zexpect_s32_ne(slot, Sample(vram, &k, ALL_BLOCKS));
    zexpect_s32_eq(64, written);

    // the colour before: it is still in the first one
    vram[300 * TC_VRAM_W + 40] ^= 0x0100;
    Tc_NoteWrite(&cache, 40, 300, 1, 1);
    zexpect_s32_eq(slot, Sample(vram, &k, ALL_BLOCKS));
    zexpect_s32_eq(0, written);
    free(vram);
}

ZTEST(tex3ds, wrapped_colours_may_come_late) {
    uint16_t* vram = NewVram();
    InitCache();
    // the CLUT's last 64 colours are at x 0; only block 9 uses one
    TcKey k = Tc_MakeKey(0x0080 | 0x01, (193 << 6) | 52, 0);
    for (int y = 0; y < 256; y++) {
        for (int x = 64; x < 192; x++) {
            vram[y * TC_VRAM_W + x] = 0;
        }
    }
    vram[40 * TC_VRAM_W + 64 + 16] = 192 << 8;
    Sample(vram, &k, 1ull << 0 | 1ull << 9);
    zexpect_s32_eq(2, written);
    // the GPU draws over them: block 0 is checked before VRAM has the pixels
    Tc_NoteWrite(&cache, 0, 193, 16, 1);
    Sample(vram, &k, 1ull << 0);
    vram[193 * TC_VRAM_W] ^= 0x1234;
    Sample(vram, &k, 1ull << 9);
    zexpect_s32_eq(1, written);
    free(vram);
}

ZTEST(tex3ds, cluts_that_come_back_are_kept) {
    uint16_t* vram = NewVram();
    InitCache();
    TcKey k = Tc_MakeKey(0x0080 | 0x03, (480 << 6) | 2, 0);
    uint16_t* clut = &vram[480 * TC_VRAM_W + 32];
    // three CLUTs in each frame, all of them sampled
    int slots[3];
    for (uint32_t frame = 2; frame < 5; frame++) {
        Tc_BeginFrame(&cache, frame);
        for (int i = 0; i < 3; i++) {
            clut[7] = (uint16_t)(0x1111 * (i + 1));
            Tc_NoteWrite(&cache, 32, 480, 256, 1);
            const int slot = Sample(vram, &k, 3);
            zexpect_s32_eq(frame == 2 ? 2 : 0, written);
            if (frame == 2) {
                slots[i] = slot;
            }
            zexpect_s32_eq(slots[i], slot);
        }
    }
    zexpect_s32_ne(slots[0], slots[1]);
    zexpect_s32_ne(slots[1], slots[2]);
    // a texel that changed meanwhile is seen in a page that was kept
    clut[7] = 0x1111;
    vram[3 * 64] ^= 1;
    Tc_BeginFrame(&cache, 5);
    Tc_NoteWrite(&cache, 32, 480, 256, 1);
    Tc_NoteWrite(&cache, 3 * 64, 0, 1, 1);
    zexpect_s32_eq(slots[0], Sample(vram, &k, 3));
    zexpect_s32_eq(1, written);
    // CLUTs that never come back don't fill the cache
    TcKey other = Tc_MakeKey(0x0100 | 0x08, 0, 0);
    const int other_slot = Sample(vram, &other, 1);
    for (uint32_t frame = 6; frame < 6 + 2 * TC_SLOTS; frame++) {
        Tc_BeginFrame(&cache, frame);
        clut[8] = (uint16_t)frame;
        Tc_NoteWrite(&cache, 32, 480, 256, 1);
        Sample(vram, &k, 3);
        zexpect_s32_eq(2, written);
    }
    zexpect_s32_eq(other_slot, Sample(vram, &other, 1));
    zexpect_s32_eq(0, written);
    free(vram);
}

// Every place has texels of its own here, and what draws sample is compared
// with a new decode, also at the end of the frame: the GPU draws only then.
// Returns how many frames found no place.
static int ExpectSampledTexelsRight(int places) {
    enum { PAGES = 3, CLUTS = 2, DRAWS = 24 };
    const size_t page_bytes = TC_TEXTURE_SIZE * TC_PAGE_SIZE * sizeof(uint32_t);
    uint16_t* vram = NewVram();
    uint32_t* fresh = malloc(page_bytes);
    uint32_t* pixels[TC_PLACES] = {0};
    for (int i = 0; i < places; i++) {
        pixels[i] = malloc(page_bytes);
    }
    Tc_Init(&cache, pixels, places);
    int wrong = 0, overwritten = 0, busy = 0;
    for (uint32_t frame = 1; frame < 60; frame++) {
        struct {
            int place, block;
            uint32_t texels[64];
        } drawn[DRAWS];
        int n = 0;
        Tc_BeginFrame(&cache, frame);
        for (int i = 0; i < DRAWS; i++) {
            const int clut_y = 480 + Rand16() % CLUTS;
            const uint16_t what = Rand16() % 10;
            if (what < 6) { // a few values, so that CLUTs come back
                vram[clut_y * TC_VRAM_W + 5] = (uint16_t)(what + 1) * 0x421;
                Tc_NoteWrite(&cache, 0, clut_y, 16, 1);
            } else if (what == 6) { // texels
                const int x = Rand16() % PAGES * 64 + Rand16() % 4 * 8;
                const int y = Rand16() % 2 * TC_BLOCK + Rand16() % 8;
                vram[y * TC_VRAM_W + x] ^= 0x0100;
                Tc_NoteWrite(&cache, x, y, 1, 1);
            }
            // now and then through a window: 64 texels that repeat
            TcKey k = Tc_MakeKey(
                Rand16() % PAGES, (uint16_t)((480 + Rand16() % CLUTS) << 6),
                Rand16() % 4 ? 0 : 0x18 | 0x18 << 5);
            const int block = Rand16() % 2 * 8 + Rand16() % 4;
            const int slot = Sample(vram, &k, 1ull << block);
            if (slot == TC_NO_SLOT) {
                busy++; // the frame samples every place
                break;
            }
            const int place = cache.slots[slot].place;
            // the first tile of the block
            const uint32_t at = Tc_PageTileAt((uint32_t)(block % 8 * TC_BLOCK),
                                              (uint32_t)(block / 8 * TC_BLOCK));
            Tc_DecodeBlock(vram, &k, block % 8, block / 8, fresh);
            wrong += memcmp(&pixels[place][at], &fresh[at], 256) != 0;
            drawn[n].place = place;
            drawn[n].block = (int)at;
            memcpy(drawn[n++].texels, &fresh[at], 256);
        }
        for (int i = 0; i < n; i++) {
            overwritten += memcmp(&pixels[drawn[i].place][drawn[i].block],
                                  drawn[i].texels, 256) != 0;
        }
    }
    zexpect_s32_eq(0, wrong);
    zexpect_s32_eq(0, overwritten);
    for (int i = 0; i < places; i++) {
        free(pixels[i]);
    }
    free(fresh);
    free(vram);
    return busy;
}

ZTEST(tex3ds, sampled_texels_are_always_right) {
    zexpect_s32_eq(0, ExpectSampledTexelsRight(20));
    // some frames run out of places
    zexpect_s32_ne(0, ExpectSampledTexelsRight(3));
}

ZTEST(tex3ds, a_texture_window_reads_the_whole_page) {
    uint16_t* vram = NewVram();
    InitCache();
    // 15-bit page 4 (x 256-511); every u shows columns 128 to 135
    TcKey k = Tc_MakeKey(0x100 | 0x04, 0, 0x1F | 0x10 << 10);
    int slot = Sample(vram, &k, 1);
    Tc_BeginFrame(&cache, 2);
    vram[256 + 130] ^= 0x0100;
    Tc_NoteWrite(&cache, 256 + 130, 0, 1, 1);
    zexpect_s32_eq(slot, Sample(vram, &k, 1));
    zexpect_s32_eq(1, written);
    free(vram);
}

ZTEST(tex3ds, colours_written_again_leave_a_window_alone) {
    uint16_t* vram = NewVram();
    InitCache();
    TcKey k = Tc_MakeKey(0x01, (300 << 6) | 2, 0x18 | 0x18 << 5);
    int slot = Sample(vram, &k, ALL_BLOCKS);
    zexpect_s32_eq(64, written);
    // the same colours: the texels, which are slow to look at, are left alone
    Tc_BeginFrame(&cache, 2);
    Tc_NoteWrite(&cache, 32, 300, 16, 1);
    zexpect_s32_eq(slot, Sample(vram, &k, ALL_BLOCKS));
    zexpect_s32_eq(0, written);
    zexpect_u32_eq(0, cache.stats.unchanged);
    // another colour
    Tc_BeginFrame(&cache, 3);
    vram[300 * TC_VRAM_W + 40] ^= 0x0100;
    Tc_NoteWrite(&cache, 40, 300, 1, 1);
    Sample(vram, &k, ALL_BLOCKS);
    zexpect_s32_eq(64, written);
    // and both at once: a colour and a texel
    Tc_BeginFrame(&cache, 4);
    vram[300 * TC_VRAM_W + 40] ^= 0x0100;
    vram[64] ^= 0x0001;
    Tc_NoteWrite(&cache, 40, 300, 1, 1);
    Tc_NoteWrite(&cache, 64, 0, 1, 1);
    zexpect_s32_eq(slot, Sample(vram, &k, ALL_BLOCKS));
    zexpect_s32_ne(0, written);
    free(vram);
}

ZTEST(tex3ds, texels_sampled_this_frame_stay) {
    uint16_t* vram = NewVram();
    InitCache();
    TcKey k = Tc_MakeKey(0x100 | 0x04, 0, 0);
    int slot = Sample(vram, &k, 1);
    // a block that no draw of this frame samples changes in place
    zexpect_s32_eq(slot, Sample(vram, &k, 2));
    Tc_BeginFrame(&cache, 2);
    zexpect_s32_eq(slot, Sample(vram, &k, 1));
    vram[256 + 32] ^= 0x0100;
    Tc_NoteWrite(&cache, 256 + 32, 0, 1, 1);
    zexpect_s32_eq(slot, Sample(vram, &k, 2));
    zexpect_s32_eq(1, written);
    // one that a draw samples must stay for it: the page moves
    vram[256] ^= 0x0100;
    Tc_NoteWrite(&cache, 256, 0, 1, 1);
    int moved = Sample(vram, &k, 3);
    zassert_s32_ne(TC_NO_SLOT, moved);
    zexpect_s32_ne(slot, moved);
    zexpect_s32_eq(2, written);
    zexpect_s32_eq(0, cache.slots[slot].valid);
    zexpect_s32_eq(moved, Tc_Find(&cache, &k));
    free(vram);
}

ZTEST(tex3ds, busy_cache_asks_for_a_new_frame) {
    uint16_t* vram = NewVram();
    InitCache();
    for (int i = 0; i < TC_PLACES; i++) {
        TcKey k = Tc_MakeKey(0x80 | 0x01, (uint16_t)(i << 6), 0);
        zassert_s32_ne(TC_NO_SLOT, Sample(vram, &k, 1));
    }
    TcKey extra = Tc_MakeKey(0x80 | 0x01, (uint16_t)(400 << 6), 0);
    zexpect_s32_eq(TC_NO_SLOT, Sample(vram, &extra, 1));
    // but there is room for other blocks
    zexpect_s32_ne(TC_NO_SLOT, Sample(vram, &extra, 2));
    // once the GPU finished the frame, the least recently used blocks go
    Tc_BeginFrame(&cache, 2);
    TcKey oldest = Tc_MakeKey(0x80 | 0x01, 0, 0);
    const int place = cache.slots[Tc_Find(&cache, &oldest)].place;
    TcKey more = Tc_MakeKey(0x80 | 0x01, (uint16_t)(401 << 6), 0);
    zexpect_s32_eq(place, cache.slots[Sample(vram, &more, 1)].place);
    zexpect_u32_eq(1, cache.stats.evictions);
    zexpect_s32_eq(TC_NO_SLOT, Tc_Find(&cache, &oldest));
    free(vram);
}

ZTEST(tex3ds, small_textures_share_a_place) {
    uint16_t* vram = NewVram();
    InitCache();
    // sixteen textures of 2x2 blocks in one page, with a CLUT each
    TcKey k[16];
    int slot[16];
    for (int i = 0; i < 16; i++) {
        k[i] = Tc_MakeKey(0x80 | 0x01, (uint16_t)((480 + i) << 6), 0);
        slot[i] = Sample(vram, &k[i], 0x303ull << (i / 4 * 16 + i % 4 * 2));
        zexpect_s32_eq(4, written);
        zexpect_s32_eq(cache.slots[slot[0]].place, cache.slots[slot[i]].place);
    }
    // blocks that another one uses in this frame: it goes to another place, and
    // the other stays as it is
    int moved = Sample(vram, &k[1], 1);
    zexpect_s32_ne(cache.slots[slot[0]].place, cache.slots[moved].place);
    zexpect_u32_eq(0x303, (uint32_t)cache.slots[slot[0]].decoded);
    // from then on both have what they need
    for (uint32_t frame = 2; frame < 4; frame++) {
        Tc_BeginFrame(&cache, frame);
        Sample(vram, &k[1], 0x303 << 2);
        zexpect_s32_eq(frame == 2 ? 4 : 0, written);
        Sample(vram, &k[1], 1);
        zexpect_s32_eq(0, written);
        Sample(vram, &k[0], 0x303);
        zexpect_s32_eq(0, written);
    }
    free(vram);
}

ZTEST(tex3ds, the_first_texture_is_filled_first) {
    uint16_t* vram = NewVram();
    InitCache();
    // more CLUTs than one texture has places
    for (int i = 0; i < TC_PLACES_PER_TEXTURE + 1; i++) {
        TcKey k = Tc_MakeKey(0x80 | 0x01, (uint16_t)(i << 6), 0);
        zexpect_s32_eq(i, cache.slots[Sample(vram, &k, 1)].place);
    }
    // what nothing has sampled for a while gives way, and nothing newer
    TcKey used = Tc_MakeKey(0x80 | 0x01, 5 << 6, 0);
    for (uint32_t frame = 2; frame < TC_OLD_FRAMES + 3; frame++) {
        Tc_BeginFrame(&cache, frame);
        Sample(vram, &used, 1);
    }
    for (int i = 0; i < TC_PLACES_PER_TEXTURE - 1; i++) {
        TcKey k = Tc_MakeKey(0x80 | 0x01, (uint16_t)((100 + i) << 6), 0);
        const int place = cache.slots[Sample(vram, &k, 1)].place;
        zexpect_s32_eq(i < 5 ? i : i + 1, place);
    }
    Sample(vram, &used, 1);
    zexpect_s32_eq(0, written);
    free(vram);
}

ZTEST(tex3ds, writes_count_where_textures_are_read) {
    uint16_t* vram = NewVram();
    InitCache();
    // nothing is a source yet
    Tc_NoteWrite(&cache, 0, 0, TC_VRAM_W, TC_VRAM_H);
    zexpect_u32_eq(0, cache.version);
    // the last block of the 4-bit page at (960, 256) and its CLUT at (0, 0)
    TcKey k = Tc_MakeKey(0x1F, 0, 0);
    Sample(vram, &k, 1ull << 63);
    Tc_NoteWrite(&cache, -10, -10, 10, 20);  // outside VRAM
    Tc_NoteWrite(&cache, 960, 256, 48, 256); // the page's other blocks
    Tc_NoteWrite(&cache, 16, 0, 16, 16);     // beside the CLUT
    zexpect_u32_eq(0, cache.version);
    Tc_NoteWrite(&cache, 1020, 508, 100, 100);
    zexpect_u32_eq(1, cache.version);
    zexpect_u32_eq(1, cache.block_version[TC_VBLOCKS - 1]);
    Tc_NoteWrite(&cache, -10, -10, 20, 20);
    zexpect_u32_eq(2, cache.block_version[0]);
    free(vram);
}

ZTEST(tex3ds, unused_pages_are_dropped) {
    uint16_t* vram = NewVram();
    InitCache();
    TcKey old = Tc_MakeKey(0x100 | 0x04, 0, 0);
    TcKey used = Tc_MakeKey(0x100 | 0x08, 0, 0);
    Sample(vram, &old, 1);
    Tc_BeginFrame(&cache, TC_TRIM_FRAMES);
    Sample(vram, &used, 1);
    zexpect_s32_ne(TC_NO_SLOT, Tc_Find(&cache, &old));
    Tc_BeginFrame(&cache, 2 * TC_TRIM_FRAMES);
    zexpect_s32_eq(TC_NO_SLOT, Tc_Find(&cache, &old));
    zexpect_s32_ne(TC_NO_SLOT, Tc_Find(&cache, &used));
    Tc_NoteWrite(&cache, 256, 0, 16, 16);
    zexpect_u32_eq(0, cache.version);
    Tc_NoteWrite(&cache, 512, 0, 16, 16);
    zexpect_u32_eq(1, cache.version);
    free(vram);
}
