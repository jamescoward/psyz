#include <psyz.h>
#include <psyz/video.h>
#include <stdbool.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "../internal.h"
#include "rasterizer.h"

typedef struct {
    int x, y;
} Point;

typedef struct {
    int x, y;
    int u, v;
    int r, g, b;
} SwVertex;

#define SEMITRANSP 0x02
#define TEXTURED 0x04
#define EXTRA_VERTEX 0x08
#define GOURAUD 0x10
#define TRIANGLE 0x20

static u16 vram[VRAM_W * VRAM_H];
// What primitives are drawn to: VRAM, or a wide frame's picture, which has as
// many pixels in a row.
static u16* target = vram;
static bool dither_enabled;

static int SoftwareDither(void) {
    return dither_enabled && Psyz_VideoGetDitheringMode() != PSYZ_DITHER_OFF;
}
static Point draw_offset;
static Point draw_area_start;
static Point draw_area_end = {VRAM_W - 1, VRAM_H - 1};
static u16 cur_tpage;
static u8 twin_and_x = 0xff;
static u8 twin_and_y = 0xff;
static u8 twin_or_x;
static u8 twin_or_y;
static bool set_mask_bit;
static bool preserve_masked;
static unsigned grid_source = 1;
static unsigned grid_target = 1;

static int Sign11(int value) {
    value &= 0x7ff;
    return (value ^ 0x400) - 0x400;
}

static int Min3(int a, int b, int c) {
    int m = a < b ? a : b;
    return m < c ? m : c;
}

static int Max3(int a, int b, int c) {
    int m = a > b ? a : b;
    return m > c ? m : c;
}

static int Clamp5(int value) { return CLAMP(value, 0, 31); }

static u16 PackColor(int r, int g, int b, bool mask) {
    return (u16)(Clamp5(r) | (Clamp5(g) << 5) | (Clamp5(b) << 10) |
                 (mask ? 0x8000 : 0));
}

static void WritePixel(int x, int y, u16 src, bool semi, int abr) {
    if (x < draw_area_start.x || x > draw_area_end.x || y < draw_area_start.y ||
        y > draw_area_end.y || x < 0 || x >= VRAM_W || y < 0 || y >= VRAM_H) {
        return;
    }
    u16* out = &target[y * VRAM_W + x];
    if (preserve_masked && (*out & 0x8000)) {
        return;
    }
    if (semi) {
        u16 dst = *out;
        int sr = src & 31;
        int sg = (src >> 5) & 31;
        int sb = (src >> 10) & 31;
        int dr = dst & 31;
        int dg = (dst >> 5) & 31;
        int db = (dst >> 10) & 31;
        switch (abr & 3) {
        case 0:
            sr = (sr + dr) >> 1;
            sg = (sg + dg) >> 1;
            sb = (sb + db) >> 1;
            break;
        case 1:
            sr += dr;
            sg += dg;
            sb += db;
            break;
        case 2:
            sr = dr - sr;
            sg = dg - sg;
            sb = db - sb;
            break;
        case 3:
            sr = dr + sr / 4;
            sg = dg + sg / 4;
            sb = db + sb / 4;
            break;
        }
        src = PackColor(sr, sg, sb, (src & 0x8000) != 0);
    }
    *out =
        (u16)((src & 0x7fff) | ((src | (set_mask_bit ? 0x8000 : 0)) & 0x8000));
}

// The picture that Psyz_WideQuads samples in place of a texture page, or NULL.
static const u16* wide_source;

static u16 SampleTexture(int u, int v, u16 tpage, u16 clut) {
    if (wide_source) {
        return u >= 0 && u < PSYZ_WIDE_W && v >= 0 && v < PSYZ_WIDE_H
                   ? wide_source[v * VRAM_W + u]
                   : 0;
    }
    u = ((u & twin_and_x) | twin_or_x) & 0xff;
    v = ((v & twin_and_y) | twin_or_y) & 0xff;
    int tx = (tpage & 0xf) * 64;
    int ty = ((tpage >> 4) & 1) * 256 + v;
    int depth = (tpage >> 7) & 3;
    if (depth == 0) {
        u16 packed = vram[ty * VRAM_W + ((tx + u / 4) & 1023)];
        int index = (packed >> ((u & 3) * 4)) & 15;
        int cx = ((clut & 0x3f) * 16 + index) & 1023;
        int cy = (clut >> 6) & 511;
        return vram[cy * VRAM_W + cx];
    }
    if (depth == 1) {
        u16 packed = vram[ty * VRAM_W + ((tx + u / 2) & 1023)];
        int index = (packed >> ((u & 1) * 8)) & 255;
        int cx = ((clut & 0x3f) * 16 + index) & 1023;
        int cy = (clut >> 6) & 511;
        return vram[cy * VRAM_W + cx];
    }
    return vram[ty * VRAM_W + ((tx + u) & 1023)];
}

static const int dither[4][4] = {
    {-4, 0, -3, 1}, {2, -2, 3, -1}, {-3, 1, -4, 0}, {3, -1, 2, -2}};

static u16 ShadeTexel(
    u16 texel, int r, int g, int b, bool raw, int x, int y, bool do_dither) {
    int tr = texel & 31;
    int tg = (texel >> 5) & 31;
    int tb = (texel >> 10) & 31;
    if (raw) {
        return texel;
    }
    if (do_dither) {
        int d = dither[y & 3][x & 3];
        tr = Clamp5((CLAMP((tr * r) >> 4, 0, 255) + d) >> 3);
        tg = Clamp5((CLAMP((tg * g) >> 4, 0, 255) + d) >> 3);
        tb = Clamp5((CLAMP((tb * b) >> 4, 0, 255) + d) >> 3);
    } else {
        tr = CLAMP((tr * r) >> 7, 0, 31);
        tg = CLAMP((tg * g) >> 7, 0, 31);
        tb = CLAMP((tb * b) >> 7, 0, 31);
    }
    return PackColor(tr, tg, tb, (texel & 0x8000) != 0);
}

static int64_t Edge(const SwVertex* a, const SwVertex* b, int px2, int py2) {
    return (int64_t)(px2 - a->x * 2) * (b->y - a->y) -
           (int64_t)(py2 - a->y * 2) * (b->x - a->x);
}

static bool IsTopLeft(const SwVertex* a, const SwVertex* b) {
    int dy = b->y - a->y;
    int dx = b->x - a->x;
    return dy < 0 || (dy == 0 && dx > 0);
}

static void RasterTriangle(
    SwVertex a, SwVertex b, SwVertex c, bool textured, bool raw_texture,
    bool semi, bool gouraud, u16 tpage, u16 clut, bool centered) {
    int64_t area =
        (int64_t)(b.x - a.x) * (c.y - a.y) - (int64_t)(b.y - a.y) * (c.x - a.x);
    if (!area) {
        return;
    }
    if (area < 0) {
        SwVertex swap = b;
        b = c;
        c = swap;
        area = -area;
    }
    int min_x = CLAMP(Min3(a.x, b.x, c.x), draw_area_start.x, draw_area_end.x);
    int max_x = CLAMP(Max3(a.x, b.x, c.x), draw_area_start.x, draw_area_end.x);
    int min_y = CLAMP(Min3(a.y, b.y, c.y), draw_area_start.y, draw_area_end.y);
    int max_y = CLAMP(Max3(a.y, b.y, c.y), draw_area_start.y, draw_area_end.y);
    min_x = CLAMP(min_x, 0, VRAM_W - 1);
    max_x = CLAMP(max_x, 0, VRAM_W - 1);
    min_y = CLAMP(min_y, 0, VRAM_H - 1);
    max_y = CLAMP(max_y, 0, VRAM_H - 1);
    int abr = (tpage >> 5) & 3;
    for (int y = min_y; y <= max_y; y++) {
        for (int x = min_x; x <= max_x; x++) {
            int64_t wa = Edge(&b, &c, x * 2 + centered, y * 2 + centered);
            int64_t wb = Edge(&c, &a, x * 2 + centered, y * 2 + centered);
            int64_t wc = Edge(&a, &b, x * 2 + centered, y * 2 + centered);
            if (wa > 0 || (wa == 0 && !IsTopLeft(&b, &c)) || wb > 0 ||
                (wb == 0 && !IsTopLeft(&c, &a)) || wc > 0 ||
                (wc == 0 && !IsTopLeft(&a, &b))) {
                continue;
            }
            wa = -wa;
            wb = -wb;
            wc = -wc;
            int denom = (int)(area * 2);
            // the PS1 starts its colours half a level in
            int64_t whole = (int64_t)denom * 2;
            int r = a.r, g = a.g, blue = a.b;
            if (gouraud) {
                r = (int)(((wa * a.r + wb * b.r + wc * c.r) * 2 + denom) /
                          whole);
                g = (int)(((wa * a.g + wb * b.g + wc * c.g) * 2 + denom) /
                          whole);
                blue = (int)(((wa * a.b + wb * b.b + wc * c.b) * 2 + denom) /
                             whole);
            }
            u16 color;
            bool blend = semi;
            if (textured) {
                int64_t ta = -Edge(&b, &c, x * 2 + centered, y * 2 + centered);
                int64_t tb = -Edge(&c, &a, x * 2 + centered, y * 2 + centered);
                int64_t tc = -Edge(&a, &b, x * 2 + centered, y * 2 + centered);
                // and its texture coordinates half a texel
                int u = (int)(((ta * a.u + tb * b.u + tc * c.u) * 2 + denom) /
                              whole);
                int v = (int)(((ta * a.v + tb * b.v + tc * c.v) * 2 + denom) /
                              whole);
                u16 texel = SampleTexture(u, v, tpage, clut);
                if (texel == 0) {
                    continue;
                }
                blend = semi && (texel & 0x8000);
                color = ShadeTexel(texel, r, g, blue, raw_texture, x, y,
                                   SoftwareDither() != 0 && !raw_texture);
            } else {
                int d = SoftwareDither() && gouraud ? dither[y & 3][x & 3] : 0;
                color = PackColor(
                    (r + d) >> 3, (g + d) >> 3, (blue + d) >> 3, false);
            }
            WritePixel(x, y, color, blend, abr);
        }
    }
}

static bool TooLarge(u32 a, u32 b, u32 c) {
    return Psyz_TriangleTooLarge(Sign11(a), Sign11(a >> 16), Sign11(b),
                                 Sign11(b >> 16), Sign11(c), Sign11(c >> 16));
}

static SwVertex VertexXY(u32 word, u32 color) {
    SwVertex v = {0};
    v.x = Sign11(word) + draw_offset.x;
    v.y = Sign11(word >> 16) + draw_offset.y;
    if (grid_source != grid_target) {
        v.x = draw_offset.x +
              (v.x - draw_offset.x) * (int)grid_target / (int)grid_source;
    }
    v.r = color & 0xff;
    v.g = (color >> 8) & 0xff;
    v.b = (color >> 16) & 0xff;
    return v;
}

static void DrawLine(SwVertex a, SwVertex b, bool semi, u16 tpage) {
    int dx = abs(b.x - a.x);
    int dy = abs(b.y - a.y);
    if (!dx && !dy) {
        WritePixel(a.x, a.y, PackColor(a.r >> 3, a.g >> 3, a.b >> 3, false),
                   semi, (tpage >> 5) & 3);
        return;
    }
    int ox, oy, ex, ey;
    if (dx >= dy) {
        ox = 0;
        oy = 1;
        ex = b.x >= a.x ? 1 : -1;
        ey = 0;
    } else {
        ox = 1;
        oy = 0;
        ex = 0;
        ey = b.y >= a.y ? 1 : -1;
    }
    SwVertex q0 = a;
    SwVertex q1 = b;
    SwVertex q2 = b;
    SwVertex q3 = a;
    q1.x += ex;
    q1.y += ey;
    q2.x += ex + ox;
    q2.y += ey + oy;
    q3.x += ox;
    q3.y += oy;
    RasterTriangle(q0, q1, q2, false, false, semi, true, tpage, 0, true);
    RasterTriangle(q0, q2, q3, false, false, semi, true, tpage, 0, true);
}

static void RasterSprite(
    const SwVertex* origin, int w, int source_w, int h, int u, int v,
    bool textured, bool raw_texture, bool semi, u16 clut) {
    int abr = (cur_tpage >> 5) & 3;
    for (int py = 0; py < h; py++) {
        int y = origin->y + py;
        if (y < draw_area_start.y || y > draw_area_end.y || y < 0 ||
            y >= VRAM_H) {
            continue;
        }
        for (int px = 0; px < w; px++) {
            int x = origin->x + px;
            if (x < draw_area_start.x || x > draw_area_end.x || x < 0 ||
                x >= VRAM_W) {
                continue;
            }
            u16 color;
            bool blend = semi;
            if (textured) {
                int sample_x = w ? px * source_w / w : 0;
                u16 texel =
                    SampleTexture(u + sample_x, v + py, cur_tpage, clut);
                if (texel == 0) {
                    continue;
                }
                blend = semi && (texel & 0x8000);
                color = ShadeTexel(texel, origin->r, origin->g, origin->b,
                                   raw_texture, x, y, false);
            } else {
                color = PackColor(
                    origin->r >> 3, origin->g >> 3, origin->b >> 3, false);
            }
            WritePixel(x, y, color, blend, abr);
        }
    }
}

static void Software_Reset(void) {
    cur_tpage = 0;
    draw_offset = (Point){0, 0};
    draw_area_start = (Point){0, 0};
    draw_area_end = (Point){VRAM_W - 1, VRAM_H - 1};
    set_mask_bit = preserve_masked = false;
}

static void Software_SetTexpageMode(ParamDrawTexpageMode* p) {
    u16 mode = *(u16*)p;
    cur_tpage = mode & 0x1ff;
    dither_enabled = (mode & 0x200) != 0;
}

static void Software_SetTextureWindow(unsigned int mask_x, unsigned int mask_y,
                                      unsigned int off_x, unsigned int off_y) {
    mask_x &= 31;
    mask_y &= 31;
    twin_and_x = (u8) ~(mask_x * 8);
    twin_and_y = (u8) ~(mask_y * 8);
    twin_or_x = (u8)((off_x & mask_x) * 8);
    twin_or_y = (u8)((off_y & mask_y) * 8);
}

static void Software_SetAreaStart(int x, int y) {
    draw_area_start = (Point){x, y};
}

static void Software_SetAreaEnd(int x, int y) { draw_area_end = (Point){x, y}; }

static void Software_SetOffset(int x, int y) {
    draw_offset = (Point){Sign11(x), Sign11(y)};
}

static int Software_SetHorizontalGrid(
    unsigned int source_width, unsigned int target_width) {
    if (!source_width || !target_width) {
        return -1;
    }
    grid_source = source_width;
    grid_target = target_width;
    return 0;
}

static void Software_SetMask(int bit0, int bit1) {
    set_mask_bit = bit0 != 0;
    preserve_masked = bit1 != 0;
}

static void Software_ClearImage(PS1_RECT* rect, u_char r, u_char g, u_char b) {
    u16 color = PackColor(r >> 3, g >> 3, b >> 3, set_mask_bit);
    int x0 = CLAMP(rect->x, 0, VRAM_W);
    int y0 = CLAMP(rect->y, 0, VRAM_H);
    int x1 = CLAMP(rect->x + rect->w, 0, VRAM_W);
    int y1 = CLAMP(rect->y + rect->h, 0, VRAM_H);
    for (int y = y0; y < y1; y++) {
        for (int x = x0; x < x1; x++) {
            u16* p = &vram[y * VRAM_W + x];
            if (!preserve_masked || !(*p & 0x8000)) {
                *p = color;
            }
        }
    }
}

// Writes pixels as a transfer does: the mask settings apply to it.
static void CopyRow(u16* dst, const u16* src, int w) {
    if (!set_mask_bit && !preserve_masked) {
        memmove(dst, src, (size_t)w * sizeof(u16));
        return;
    }
    u16 row[VRAM_W];
    memcpy(row, src, (size_t)w * sizeof(u16)); // they may overlap
    for (int i = 0; i < w; i++) {
        if (!preserve_masked || !(dst[i] & 0x8000)) {
            dst[i] = row[i] | (set_mask_bit ? 0x8000 : 0);
        }
    }
}

static void Software_LoadImage(PS1_RECT* rect, u_long* data) {
    if (rect->w <= 0 || rect->h <= 0) {
        return;
    }
    const u16* src = (const u16*)data;
    if (rect->x >= 0 && rect->y >= 0 && rect->x + rect->w <= VRAM_W &&
        rect->y + rect->h <= VRAM_H) {
        for (int y = 0; y < rect->h; y++) {
            CopyRow(&vram[(rect->y + y) * VRAM_W + rect->x], &src[y * rect->w],
                    rect->w);
        }
        return;
    }
    for (int y = 0; y < rect->h; y++) {
        for (int x = 0; x < rect->w; x++) {
            int vx = rect->x + x;
            int vy = rect->y + y;
            if ((unsigned)vx < VRAM_W && (unsigned)vy < VRAM_H) {
                CopyRow(&vram[vy * VRAM_W + vx], &src[y * rect->w + x], 1);
            }
        }
    }
}

static void Software_StoreImage(PS1_RECT* rect, u_long* data) {
    if (rect->w <= 0 || rect->h <= 0) {
        return;
    }
    u16* dst = (u16*)data;
    if (rect->x >= 0 && rect->y >= 0 && rect->x + rect->w <= VRAM_W &&
        rect->y + rect->h <= VRAM_H) {
        for (int y = 0; y < rect->h; y++) {
            memcpy(&dst[y * rect->w], &vram[(rect->y + y) * VRAM_W + rect->x],
                   (size_t)rect->w * sizeof(u16));
        }
        return;
    }
    for (int y = 0; y < rect->h; y++) {
        for (int x = 0; x < rect->w; x++) {
            int vx = rect->x + x;
            int vy = rect->y + y;
            dst[y * rect->w + x] =
                ((unsigned)vx < VRAM_W && (unsigned)vy < VRAM_H)
                    ? vram[vy * VRAM_W + vx]
                    : 0;
        }
    }
}

static void Software_MoveImage(PS1_RECT* rect, unsigned int x, unsigned int y) {
    int src_x = CLAMP(rect->x, 0, VRAM_W - 1);
    int src_y = CLAMP(rect->y, 0, VRAM_H - 1);
    int dst_x = CLAMP((int)x, 0, VRAM_W - 1);
    int dst_y = CLAMP((int)y, 0, VRAM_H - 1);
    int max_w =
        VRAM_W - src_x < VRAM_W - dst_x ? VRAM_W - src_x : VRAM_W - dst_x;
    int max_h =
        VRAM_H - src_y < VRAM_H - dst_y ? VRAM_H - src_y : VRAM_H - dst_y;
    int w = CLAMP(rect->w, 0, max_w);
    int h = CLAMP(rect->h, 0, max_h);
    if (!w || !h) {
        return;
    }
    for (int row = 0; row < h; row++) {
        CopyRow(&vram[(dst_y + row) * VRAM_W + dst_x],
                &vram[(src_y + row) * VRAM_W + src_x], w);
    }
}

static int PushPrim(u_long* words, int max_len) {
    if (max_len <= 0) {
        return 0;
    }
    int code = (int)(words[0] >> 24);
    bool textured = (code & TEXTURED) != 0;
    bool gouraud = (code & GOURAUD) != 0;
    bool semi = (code & SEMITRANSP) != 0;
    bool raw_texture = textured && (code & 1);
    bool polygon = !(code & 0x40);
    bool line = (code & 0x40) && !(code & 0x20);
    int at = 1;
    if (polygon && (code & TRIANGLE)) {
        int count = (code & EXTRA_VERTEX) ? 4 : 3;
        int required = 1 + count * (1 + textured) + (count - 1) * gouraud;
        if (max_len < required) {
            return max_len;
        }
        SwVertex v[4] = {0};
        u32 xy[4] = {0}; // as in the packet: the grid stretches the others
        u16 clut = 0;
        u16 tpage = cur_tpage;
        u32 color = words[0];
        for (int i = 0; i < count && at < max_len; i++) {
            xy[i] = words[at];
            v[i] = VertexXY(words[at++], color);
            if (textured && at < max_len) {
                u32 uv = words[at++];
                v[i].u = uv & 0xff;
                v[i].v = (uv >> 8) & 0xff;
                if (i == 0) {
                    clut = uv >> 16;
                } else if (i == 1) {
                    tpage = uv >> 16;
                }
            }
            if (gouraud && i + 1 < count && at < max_len) {
                color = words[at++];
            }
        }
        if (!TooLarge(xy[0], xy[1], xy[2])) {
            RasterTriangle(v[0], v[1], v[2], textured, raw_texture, semi,
                           gouraud, tpage, clut, false);
        }
        if (count == 4 && !TooLarge(xy[1], xy[3], xy[2])) {
            RasterTriangle(v[1], v[3], v[2], textured, raw_texture, semi,
                           gouraud, tpage, clut, false);
        }
        return at;
    }
    if (line) {
        int points = ((code >> 2) & 3) + 1;
        bool padding = points != 1;
        if (points == 1) {
            points = 2;
        }
        int required = 1 + points + (points - 1) * gouraud + padding;
        if (max_len < required) {
            return max_len;
        }
        SwVertex prev = {0};
        u32 color = words[0];
        for (int i = 0; i < points && at < max_len; i++) {
            SwVertex cur = VertexXY(words[at++], color);
            if (i) {
                DrawLine(prev, cur, semi, cur_tpage);
            }
            prev = cur;
            if (gouraud && i + 1 < points && at < max_len) {
                color = words[at++];
            }
        }
        if (padding && at < max_len) {
            at++;
        }
        return at;
    }
    if ((code & 0x60) == 0x60) {
        int required = 2 + textured + ((code & 0x18) == 0);
        if (max_len < required) {
            return max_len;
        }
        SwVertex origin = VertexXY(words[at++], words[0]);
        u16 clut = 0;
        int u = 0, v = 0;
        if (textured && at < max_len) {
            u32 uv = words[at++];
            u = uv & 0xff;
            v = (uv >> 8) & 0xff;
            clut = uv >> 16;
        }
        int w, h;
        switch (code & ~3) {
        case 0x60:
        case 0x64:
            w = (short)(words[at] & 0xffff);
            h = (short)(words[at++] >> 16);
            break;
        case 0x68:
        case 0x6c:
            w = h = 1;
            break;
        case 0x70:
        case 0x74:
            w = h = 8;
            break;
        default:
            w = h = 16;
            break;
        }
        int source_w = w;
        if (grid_source != grid_target) {
            w = w * (int)grid_target / (int)grid_source;
        }
        RasterSprite(
            &origin, w, source_w, h, u, v, textured, raw_texture, semi, clut);
        return at;
    }
    WARNF("unsupported GP0 primitive %02x", code);
    return 1;
}

// ===== wide frames =====
//
// VRAM gets everything as without them, and the larger pictures get it once
// more. The two can be compared then: the middle of a picture is what the
// frame has, but for what the hook does.

typedef struct {
    int x, y, w, h; // w: 0 for none
    u16* pixels;    // rows of VRAM_W, made on first use
} WideFrame;
static WideFrame wide[PSYZ_WIDE_FRAMES];
static PsyzWideHook wide_hook;
static PsyzWideAreaHook wide_area_hook;
static PsyzWideDraw wide_draw;

static int WideLeft(const WideFrame* f) { return (PSYZ_WIDE_W - f->w) / 2; }
static int WideTop(const WideFrame* f) { return (PSYZ_WIDE_H - f->h) / 2; }

// The part of a rectangle of VRAM, [x0, x1) x [y0, y1), that is in the frame,
// where the picture has it. extend: what ends at the frame's edge goes on to
// the picture's.
static bool ToWide(
    const WideFrame* f, int* x0, int* y0, int* x1, int* y1, bool extend) {
    for (const WideFrame* g = f + 1; g < wide + PSYZ_WIDE_FRAMES; g++) {
        if (g->w && g->x == f->x && g->y == f->y) {
            return false; // that one gets it
        }
    }
    const bool l = *x0 <= f->x, r = *x1 >= f->x + f->w;
    const bool t = *y0 <= f->y, b = *y1 >= f->y + f->h;
    *x0 = (l ? 0 : *x0 - f->x) + WideLeft(f);
    *y0 = (t ? 0 : *y0 - f->y) + WideTop(f);
    *x1 = (r ? f->w : *x1 - f->x) + WideLeft(f);
    *y1 = (b ? f->h : *y1 - f->y) + WideTop(f);
    if (!f->w || *x0 >= *x1 || *y0 >= *y1) {
        return false;
    }
    if (extend) {
        *x0 = l ? 0 : *x0;
        *y0 = t ? 0 : *y0;
        *x1 = r ? PSYZ_WIDE_W : *x1;
        *y1 = b ? PSYZ_WIDE_H : *y1;
    }
    return true;
}

// The wide frame that has the whole drawing area, or -1.
static int WideOfArea(void) {
    for (int i = PSYZ_WIDE_FRAMES - 1; i >= 0; i--) {
        const WideFrame* f = &wide[i];
        if (f->w && draw_area_start.x >= f->x && draw_area_start.y >= f->y &&
            draw_area_end.x < f->x + f->w && draw_area_start.y < f->y + f->h &&
            draw_area_start.x <= draw_area_end.x &&
            draw_area_start.y <= draw_area_end.y) {
            return i;
        }
    }
    return -1;
}

static void WideTakeRect(int x, int y, int w, int h);

static int Software_PushPrim(u_long* words, int max_len) {
    int index = max_len > 0 ? WideOfArea() : -1;
    if (index < 0 && wide_area_hook && max_len > 0) {
        static Point start, end; // the last one that it saw
        if (memcmp(&start, &draw_area_start, sizeof(start)) ||
            memcmp(&end, &draw_area_end, sizeof(end))) {
            start = draw_area_start;
            end = draw_area_end;
            wide_area_hook(start.x, start.y, end.x, end.y);
            index = WideOfArea();
        }
    }
    if (index >= 0) {
        const WideFrame* f = &wide[index];
        const Point area_start = draw_area_start, area_end = draw_area_end;
        const Point offset = draw_offset;
        wide_draw = (PsyzWideDraw){
            index,        f->x,
            f->y,         f->w,
            f->h,         WideLeft(f),
            WideTop(f),   offset.x,
            offset.y,     area_start.x,
            area_start.y, area_end.x,
            area_end.y,   cur_tpage | (dither_enabled ? 0x200u : 0)};
        int x0 = area_start.x, y0 = area_start.y;
        int x1 = area_end.x + 1, y1 = area_end.y + 1;
        ToWide(f, &x0, &y0, &x1, &y1, true);
        draw_area_start = (Point){x0, y0};
        draw_area_end = (Point){x1 - 1, y1 - 1};
        draw_offset.x += WideLeft(f) - f->x;
        draw_offset.y += WideTop(f) - f->y;
        target = f->pixels;
        if (!wide_hook || !wide_hook(words, max_len, &wide_draw)) {
            PushPrim(words, max_len);
        }
        target = vram;
        draw_area_start = area_start;
        draw_area_end = area_end;
        draw_offset = offset;
    }
    return PushPrim(words, max_len);
}

int SoftwareRasterizer_SetWide(int index, int x, int y, int w, int h) {
    if (index < 0 || index >= PSYZ_WIDE_FRAMES || ((x | y) & 15) || w < 0 ||
        w > PSYZ_WIDE_W || h < 0 || h > PSYZ_WIDE_H || x < 0 || y < 0 ||
        x + w > VRAM_W || y + h > VRAM_H) {
        return -1;
    }
    WideFrame* f = &wide[index];
    if (f->w == w && (!w || (f->x == x && f->y == y && f->h == h))) {
        return 0;
    }
    if (w) {
        free(f->pixels);
        f->pixels = calloc(VRAM_W * PSYZ_WIDE_H, sizeof(u16));
        if (!f->pixels) {
            f->w = 0;
            return -1;
        }
    }
    f->x = x;
    f->y = y;
    f->w = w;
    f->h = h;
    if (w) {
        WideTakeRect(x, y, w, h);
    }
    return 0;
}

void Psyz_WideSetHook(PsyzWideHook hook) { wide_hook = hook; }

void Psyz_WideSetAreaHook(PsyzWideAreaHook hook) { wide_area_hook = hook; }

void Psyz_WidePrim(const u_long* words, int len) {
    if (target != vram) {
        PushPrim((u_long*)words, len);
    }
}

int Psyz_WideQuads(int from, const PsyzWideVertex* v, int quads, int how) {
    if (target == vram || from < 0 || from >= PSYZ_WIDE_FRAMES ||
        !wide[from].w) {
        return -1;
    }
    const WideFrame *f = &wide[from], *to = &wide[wide_draw.index];
    const bool semi = (how & PSYZ_WIDE_BLEND) != 0, dithered = dither_enabled;
    const u16 tpage = (u16)((how & 3) << 5);
    // corners in 1/16 of a pixel would take a rasterizer of its own: whole
    // pixels, as all of the PS1's
    dither_enabled = (how & PSYZ_WIDE_DITHER) != 0;
    u16* copy = NULL;
    if (f->pixels == target) {
        // what it samples is the picture before this
        copy = malloc(VRAM_W * PSYZ_WIDE_H * sizeof(u16));
        if (copy) {
            memcpy(copy, f->pixels, VRAM_W * PSYZ_WIDE_H * sizeof(u16));
        }
    }
    wide_source = copy ? copy : f->pixels;
    for (int i = 0; i < quads; i++, v += 4) {
        SwVertex c[4];
        for (int j = 0; j < 4; j++) {
            c[j] = (SwVertex){
                (int)floorf(v[j].x + 0.5f) + WideLeft(to),
                (int)floorf(v[j].y + 0.5f) + WideTop(to),
                (int)floorf(v[j].u + 0.5f) + WideLeft(f),
                (int)floorf(v[j].v + 0.5f) + WideTop(f),
                v[j].r,
                v[j].g,
                v[j].b};
        }
        RasterTriangle(
            c[0], c[1], c[2], true, false, semi, true, tpage, 0, false);
        RasterTriangle(
            c[1], c[3], c[2], true, false, semi, true, tpage, 0, false);
    }
    wide_source = NULL;
    free(copy);
    dither_enabled = dithered;
    return 0;
}

unsigned char* SoftwareRasterizer_CaptureWide(int index, int x, int y) {
    for (int i = 0; index < 0 && i < PSYZ_WIDE_FRAMES; i++) {
        if (wide[i].w && wide[i].x == x && wide[i].y == y) {
            index = i;
        }
    }
    if (index < 0 || index >= PSYZ_WIDE_FRAMES || !wide[index].w) {
        return NULL;
    }
    unsigned char* out = malloc(PSYZ_WIDE_W * PSYZ_WIDE_H * 3);
    for (int i = 0; out && i < PSYZ_WIDE_W * PSYZ_WIDE_H; i++) {
        const u16 c =
            wide[index].pixels[i / PSYZ_WIDE_W * VRAM_W + i % PSYZ_WIDE_W];
        for (int j = 0; j < 3; j++) {
            const int v = c >> (5 * j) & 31;
            out[i * 3 + j] = (unsigned char)(v << 3 | v >> 2);
        }
    }
    return out;
}

// A fill or a transfer has written [x, x + w) x [y, y + h) of VRAM: the
// pictures get it from there.
static void WideTakeRect(int x, int y, int w, int h) {
    for (int i = 0; i < PSYZ_WIDE_FRAMES; i++) {
        const WideFrame* f = &wide[i];
        int x0 = x, y0 = y, x1 = x + w, y1 = y + h;
        if (!ToWide(f, &x0, &y0, &x1, &y1, false)) {
            continue;
        }
        for (int j = y0; j < y1; j++) {
            memcpy(&f->pixels[j * VRAM_W + x0],
                   &vram[(j - WideTop(f) + f->y) * VRAM_W + x0 - WideLeft(f) +
                         f->x],
                   (size_t)(x1 - x0) * sizeof(u16));
        }
    }
}

// What is moved from a wide frame to the same place in another one takes along
// what the picture has beyond the frame's edges.
static bool WideMoveRect(int sx, int sy, int dx, int dy, int w, int h) {
    for (int i = 0; i < PSYZ_WIDE_FRAMES * PSYZ_WIDE_FRAMES; i++) {
        const WideFrame* from = &wide[i % PSYZ_WIDE_FRAMES];
        const WideFrame* to = &wide[i / PSYZ_WIDE_FRAMES];
        int x0 = sx, y0 = sy, x1 = sx + w, y1 = sy + h;
        if (from == to || from->w != to->w || from->h != to->h ||
            sx - from->x != dx - to->x || sy - from->y != dy - to->y ||
            !ToWide(from, &x0, &y0, &x1, &y1, true)) {
            continue;
        }
        for (int j = y0; j < y1; j++) {
            const u16* src = &from->pixels[j * VRAM_W];
            u16* dst = &to->pixels[j * VRAM_W];
            for (int k = x0; k < x1; k++) {
                if (!preserve_masked || !(dst[k] & 0x8000)) {
                    dst[k] = src[k] | (set_mask_bit ? 0x8000 : 0);
                }
            }
        }
        return true;
    }
    return false;
}

void SoftwareRasterizer_Reset(void) {
    memset(vram, 0, sizeof(vram));
    Software_Reset();
    grid_source = grid_target = 1;
    twin_and_x = twin_and_y = 0xff;
    twin_or_x = twin_or_y = 0;
    dither_enabled = false;
}

const u16* SoftwareRasterizer_GetVram(void) { return vram; }

static void Software_ClearWide(PS1_RECT* rect, u_char r, u_char g, u_char b) {
    Software_ClearImage(rect, r, g, b);
    const u16 color = PackColor(r >> 3, g >> 3, b >> 3, set_mask_bit);
    for (int i = 0; i < PSYZ_WIDE_FRAMES; i++) {
        int x0 = rect->x, y0 = rect->y;
        int x1 = rect->x + rect->w, y1 = rect->y + rect->h;
        if (ToWide(&wide[i], &x0, &y0, &x1, &y1, true)) {
            for (int y = y0; y < y1; y++) {
                for (int x = x0; x < x1; x++) {
                    wide[i].pixels[y * VRAM_W + x] = color;
                }
            }
        }
    }
}

static void Software_LoadWide(PS1_RECT* rect, u_long* data) {
    Software_LoadImage(rect, data);
    WideTakeRect(rect->x, rect->y, rect->w, rect->h);
}

static void Software_MoveWide(PS1_RECT* rect, unsigned int x, unsigned int y) {
    Software_MoveImage(rect, x, y);
    if (!WideMoveRect(rect->x, rect->y, (int)x, (int)y, rect->w, rect->h)) {
        WideTakeRect((int)x, (int)y, rect->w, rect->h);
    }
}

static void Software_FlushBuffer(void) {}
static void Software_ResetBuffer(void) {}
static int Software_ExequeSync(void) { return 0; }

const DrawBackend software_rasterizer = {
    .reset = Software_Reset,
    .texpage_mode = Software_SetTexpageMode,
    .texture_window = Software_SetTextureWindow,
    .area_start = Software_SetAreaStart,
    .area_end = Software_SetAreaEnd,
    .offset = Software_SetOffset,
    .horizontal_grid = Software_SetHorizontalGrid,
    .mask = Software_SetMask,
    .clear_image = Software_ClearWide,
    .load_image = Software_LoadWide,
    .store_image = Software_StoreImage,
    .move_image = Software_MoveWide,
    .reset_buffer = Software_ResetBuffer,
    .flush_buffer = Software_FlushBuffer,
    .push_prim = Software_PushPrim,
    .exeque_sync = Software_ExequeSync,
};
