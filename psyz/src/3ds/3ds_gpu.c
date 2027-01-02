// SPDX-License-Identifier: MPL-2.0
// New 3DS renderer: the PS1 GPU (draw.h) on the PICA200 through citro3d.
//
// The whole PS1 VRAM is one 1024x512 RGBA5551 render target in VRAM, drawn
// at 1x: the PS1 colour bits and the mask bit map onto it one to one
// (3ds_texcache.h). Textured primitives sample decoded copies of their
// texture pages, made on the CPU (3ds_texcache.c), because the PICA200 has
// neither paletted textures nor a programmable fragment stage. The design
// follows src/psp/psp_gpu.c, which caches CLUT-expanded pages the same way.
//
// The CPU keeps a shadow copy of VRAM in PS1 format, and either copy of a
// 16x16 block may be ahead of the other. Image transfers write the shadow, and
// the block is copied to the render target only when something is drawn over
// it or it is shown: most textures and CLUTs never are. Draws put the render
// target ahead. Reading such a block back (StoreImage, MoveImage, frame
// capture, and decoding a texture page that was drawn into) submits the frame,
// waits for the GPU and copies the render target back: every such read is a
// full GPU sync, counted in the statistics. Copies the GPU can make itself
// don't need one: MoveImage of drawn pixels, and 15-bit pages that were drawn
// into, which are sampled from a copy of the render target (page_tex).
//
// A wide frame (Psyz_WideSetFrame) isn't drawn in VRAM but in a larger picture
// of its own, whose middle is copied to VRAM when something reads it there.
//
// At VSync the PS1 display area is scaled onto the top screen, or onto the
// bottom one (Psyz_3dsSetLowerScreen).
//
// From P3P3DS (platform/3ds/gpu_renderer.cpp,
// https://github.com/endercodezz/P3P3DS, MIT, Copyright (c) 2026 endercodezz
// and contributors; see LICENSE.P3P3DS): the orientation of render targets (PS1
// y grows with NDC y, scissor in PS1 coordinates), the top screen target and
// its transfer flags, the per-frame vertex arena flushed by hand with
// GX_CMDLIST_FLUSH, and the texture cache's tiling (3ds_texcache.h).
#include "3ds_ctru.h"
#include <psyz.h>
#include <psyz/log.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "../draw.h"
#include "../internal.h"
#include "../video_layout.h"
#include "3ds_platform.h"
#include "3ds_texcache.h"
#include "psyz_3ds_gpu_shbin.h"

#define TOP_W 400
#define TOP_H 240
#define BOTTOM_W 320
#define BOTTOM_H 240
#define CMDBUF_BYTES 0x100000
#define VERTEX_BYTES 0x100000
// linear memory left to the game after the page slots, and the fewest slots
// the renderer runs with
#define LINEAR_RESERVE (4 << 20)
#define MIN_PLACES 8

// PS1 polygon packet flags
#define SEMITRANSP 0x02
#define TEXTURED 0x04
#define EXTRA_VERTEX 0x08
#define GOURAUD 0x10
#define TRIANGLE 0x20

// Vertex positions are 12.4 fixed point: PS1 coordinates are integers, and
// the PS1 rasterizer samples pixel corners where the PICA200 samples pixel
// centres. Polygons and rectangles move so that the centre of pixel (x, y)
// is tested 2/16 right of and 1/16 below the PS1 sample point: no edge on
// integer coordinates passes through a centre, and the left and top edges
// are in, the right and bottom ones out, as on the PS1. The top-left rule is
// a nudge right by e and down by much less than e; equal nudges would put a
// point on a steep right edge inside it. Lines are sampled at pixel centres
// by the PS1 too (see sdl3_software.c's DrawLine).
#define SUBPX 16
#define POLY_BIAS_X 6
#define POLY_BIAS_Y 7

// Where a pixel's texel is from its texture coordinates: half a texel in, as on
// the PS1, and a little more. UV_START: enough that the GPU, which resolves
// about 1/128 of a texel, never samples just under a whole one. UV_SLANTED: for
// a coordinate that changes along both x and y. Whole ones fall on scattered
// pixels then and not on whole rows of them, and what is added only takes more
// of the pixels just below one to the next texel. See UvShift.
#define UV_START (0.5f + 1.0f / 64)
#define UV_SLANTED (0.5f + 1.0f / 512)

typedef struct {
    s16 x, y;
    float u, v; // texels
    u8 r, g, b, a;
} Vtx;

// what a batch of triangles needs from the fixed-function pipeline
enum {
    TEX_NONE = -1,
    TEX_STAGE = -2,  // the LoadImage staging texture
    TEX_VRAM = -3,   // the VRAM render target (presenting)
    TEX_RGB24 = -4,  // the 24-bit display texture (presenting)
    TEX_PAGE = -5,   // drawn 15-bit pages, see page_tex
    TEX_COPY = -6,   // page_tex, for moving its pixels as they are
    TEX_PANEL = -7,  // the program's picture for the bottom screen (presenting)
    TEX_HELD = -8,   // held_tex (presenting)
    TEX_LAYER = -9,  // the first of the layers (presenting), then downwards
    TEX_SIDES = -20, // the first of sides_tex, then downwards
    TEX_WIDE = -30,  // the first wide frame's picture, then downwards: its
                     // pixels as they are
    TEX_WIDE_PAGE = -40, // the same, sampled as a 15-bit page. After the last
                         // one comes wide_copy
};
enum {
    BLEND_NONE = 0,
    BLEND_HALF = 1,    // PS1 mode 0: (dst + src) / 2
    BLEND_ADD = 2,     // mode 1: dst + src
    BLEND_SUB = 3,     // mode 2: dst - src
    BLEND_QUARTER = 4, // mode 3: dst + src / 4
};
enum {
    PASS_ALL = 0,    // no alpha test
    PASS_OPAQUE = 1, // texels that are not transparent
    PASS_NOSTP = 2,  // only opaque texels without the STP bit
    PASS_STP = 3,    // only texels with the STP bit
};
typedef struct {
    s8 tex;
    u8 blend;
    u8 pass;
    bool raw;      // texture colour as is, no modulation
    bool dither;   // add the PS1 dither matrix
    bool set_mask; // force the mask bit
    bool check_mask;
    bool linear; // bilinear filtering (presenting)
} DrawState;
_Static_assert(sizeof(DrawState) == sizeof(u64), "SameState compares a u64");

static inline bool SameState(const DrawState* a, const DrawState* b) {
    u64 x, y;
    memcpy(&x, a, sizeof(x));
    memcpy(&y, b, sizeof(y));
    return x == y;
}

static bool is_init;
static shaderProgram_s program;
static DVLB_s* shader_dvlb;
static int loc_proj, loc_uvscale;
static C3D_Mtx proj_vram, proj_layer, proj_top, proj_bottom;
static C3D_AttrInfo attr_info;
static C3D_BufInfo buf_info;

static C3D_Tex vram_tex; // the PS1 VRAM, render target, in VRAM
static C3D_RenderTarget* vram_rt;
static C3D_RenderTarget* top_rt;
// P3P3DS's transfer flags: RGBA8 target to the RGB8 top screen
#define TOP_TRANSFER                                                           \
    (GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(0) |                     \
     GX_TRANSFER_RAW_COPY(0) | GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGBA8) |  \
     GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB8) |                            \
     GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO))
static C3D_RenderTarget* bottom_rt; // made on first use, as is panel_tex
static C3D_Tex panel_tex;
static C3D_Tex stage_tex;  // blocks on their way to vram_tex, linear memory
static C3D_Tex dither_tex; // 8x8, the 4x4 PS1 matrix twice, plus DITHER_BIAS
#define DITHER_BIAS 4
static C3D_Tex rgb24_tex; // 24-bit display modes, allocated on first use
// A copy of the render target's blocks that primitives sample as 15-bit pages,
// at the same place as in VRAM. The GPU can't sample what it draws to.
static C3D_Tex page_tex;
// Rows and columns of pages in each texture: primitives with different pages
// often go in the same draw call then. This is the largest texture there is.
#define PAGES_ACROSS (TC_TEXTURE_SIZE / TC_PAGE_SIZE)
static C3D_Tex place_tex[TC_PLACES / TC_PLACES_PER_TEXTURE];
static int n_places;
static u16* readback; // tiled copy of vram_tex, linear memory

static u16* shadow; // PS1 VRAM as the CPU knows it
// One bit for each 16x16 block, one word for each row of them. A block in both
// was drawn and then written in part: the pixel rows in cpu_rows are the
// shadow's, and the rest the render target's.
static u64 gpu_ahead[TC_VBLOCKS_Y]; // drawn since the shadow last had it
// The pixel rows that were drawn in any of a row's blocks in gpu_ahead: the
// shadow still has the others. A CLUT often lies right below a framebuffer
// whose height is no multiple of 16.
static u16 gpu_rows[TC_VBLOCKS_Y];
static u64 cpu_ahead[TC_VBLOCKS_Y]; // written since the render target had it
static u16 cpu_rows[TC_VBLOCKS_Y][TC_VBLOCKS_X];
static u64 page_ready[TC_VBLOCKS_Y]; // page_tex has the render target's block
// Texture copies queued in this frame. Each takes two of the 32 entries of
// citro3d's queue.
#define MAX_COPIES 10
static int copies;
// The 16x16 cells of stage_tex that this frame's uploads have used, in rows.
static int stage_x, stage_y;
static TcCache tc;

static Vtx* varena;
static int vused, batch_first;
static int vcap;

static bool frame_open;
static bool cmdbuf_low; // the command buffer is nearly full
static u32 frame_id = 1;
static DrawState cur_state;
static bool state_valid;

// ===== PS1 GPU state =====

static u16 cur_tpage;
static bool env_dither;
static u32 twin; // GP0(E2h) bits 0-19, zero for no window
static int area_x0, area_y0, area_x1 = VRAM_W - 1, area_y1 = VRAM_H - 1;
static int off_x, off_y;
static bool mask_set, mask_check;
static int scissor_key[4] = {-1, -1, -1, -1};

static bool display_enabled = true;
static int disp_x, disp_y;
static int game_w = 320, game_h = 240;
static bool display_rgb24;
static int disp_range_w;
// Scanlines between the display's vertical range (DISPENV.screen.h): fewer
// than game_h show as many lines of VRAM, as in sdl3_gpu.c.
static int disp_lines = 240;

static PsyzVsyncMode vsync_mode = PSYZ_VSYNC_AUTO;
static PsyzDitherMode dither_mode = PSYZ_DITHER_AUTO;
static PsyzAspectMode aspect_mode = PSYZ_ASPECT_DISPLAY;
static PsyzAnchor video_anchor = PSYZ_ANCHOR_CENTER;

static Psyz3dsLowerScreen lower_mode = PSYZ_3DS_LOWER_LOG;
typedef struct {
    int x, y, w, h;
} Area;
static Area lower_area = {0, 0, BOTTOM_W, BOTTOM_H};
static bool lower_dirty; // the panel isn't on the bottom screen as it is now
// The top screen keeps its last picture, at half brightness once dimmed: while
// the program wants it, and then until the display is enabled.
static bool hold_top, top_held, top_dimmed;
// What Psyz_3dsDrawUpper has drawn over that. Its pixels are in the part of
// panel_tex that the bottom screen has no use for.
#define UPPER_X BOTTOM_W
#define UPPER_MAX_W 192
static Area upper_area;
static bool upper_dirty; // it isn't on the top screen yet
// The layer that is over the kept picture (Psyz_3dsShowLayerAbove), or -1. It
// changes, so held_tex has a copy of what is under it, as the target has it:
// rotated, and in its lower left part.
static int above = -1, above_x, above_y;
static bool above_dirty; // the top screen doesn't show it as it is now
static Area above_area;  // of Psyz_3dsDrawAbove's picture, which has no size
                         // without one. It is where upper_area's pixels are
static C3D_Tex held_tex; // made on first use
static bool held_copied; // it has the picture that is kept now
static int instead = -1; // the layer shown in place of the display area, or -1

// A picture for the upper screen that a thread of ours shows at its vblank,
// whatever the program is doing then (Psyz_3dsPresentLater). It has buffers of
// its own: gfx's two are for the pictures that citro3d shows.
enum { LATER_NONE, LATER_WAITS, LATER_SHOWN };
static struct {
    u8* pixels[2];
    int buffer; // the one it is in
    volatile int state;
    volatile bool drawn; // the GPU is done with it
    volatile int copy;   // it ends with this one of the frame's copies, or 0
    volatile u32 vblank; // from which on it is to be seen
    volatile u32 seen;   // and is
    LightLock lock;
    LightEvent waits, stopped;
    volatile bool stop;
    Thread thread;
} later;
static volatile int copies_done; // in this frame, by the GPU

// What the last present gave the upper screen, for Psyz_3dsSeeUpper to look at
// in the memory that the screen shows: the only place that has every step
// behind it.
static struct {
    const u8* pixels; // NULL: it wasn't drawn anew
    bool hidden;      // in a buffer that the screen doesn't show
    Area picture;     // where the PS1's is in it
    int x, y;         // and where in VRAM it came from
    int vertices, calls, flushes, commands;
    u32 calls_before, flushes_before;
} seen;
static u8* hidden_pixels; // made on first use
static bool hide_next;
static int lose;    // Psyz_3dsLoseUpper
static int unshown; // VSyncs since the upper screen was drawn

// The sides (Psyz_3dsSetSides): what the picture leaves free on the top screen
// shows the picture's edges mirrored, much blurred. The picture is shrunk to a
// few texels first, so all of it costs less than filling the screen once.
#define SIDES_W 64
#define SIDES_H 32
// The shader makes texcoord1 of the position, for the dither texture: one for
// 8 pixels. In a target that is 8 across, texture unit 1 has a whole texture.
#define SIDES_UNIT 8
enum { SIDES_GOAL, SIDES_SPARE, SIDES_SHOWN, SIDES_TEXTURES };
static C3D_Tex sides_tex[SIDES_TEXTURES]; // made on first use
static C3D_RenderTarget* sides_rt[SIDES_TEXTURES];
static C3D_Mtx proj_sides;
static int sides_inner, sides_outer; // brightness, 0 to 255
static bool sides_there; // it has the picture of the present before this one
#define HELD_W 256
#define HELD_H 512

// Pictures of the upper screen's size that primitives are drawn to in place of
// VRAM (Psyz_3dsBeginLayer). The alpha of a pixel says whether anything is
// there. A layer's primitives are kept as a list of words first: it is only
// drawn when they aren't the ones that it shows.
#define LAYER_TEX_W 512
#define LAYER_TEX_H 256
#define LAYER_LIST_FIRST 0x1000 // words
#define LAYER_LIST_MAX 0x20000
typedef struct {
    C3D_Tex tex;
    C3D_RenderTarget* rt;
    u32 *list, *drawn; // the primitives taken so far, and those it shows
    int used, room, drawn_used, drawn_room;
    bool shown;
    bool stale; // to be drawn, whatever its primitives
    int x, y;   // where, on the bottom screen, which shows 320 pixels of it
    int wide_w, wide_h; // it is wide: the frame in its middle, or 0
} Layer;
static Layer layers[PSYZ_3DS_LAYERS];
static Layer* drawing_layer; // draws go there and not to VRAM
// What the GPU has as its target: a layer, NULL for VRAM, or elsewhere.
static Layer* open_target;
static Layer elsewhere; // a screen, or a texture of the sides

// A frame of VRAM that is drawn as the middle of a larger picture
// (Psyz_WideSetFrame), which nothing but the GPU has.
typedef struct {
    Area frame; // w: 0 for none
    Layer layer;
    // The 16x16 blocks of the frame that were drawn there since VRAM had them:
    // one word for each row of them.
    u32 ahead[PSYZ_WIDE_H / TC_VBLOCK];
    bool any_ahead;
} Wide;
static Wide wide[PSYZ_WIDE_FRAMES];
static int n_wide; // that have a frame
static PsyzWideHook wide_hook;
static PsyzWideAreaHook wide_area_hook;
static PsyzWideDraw wide_draw;
// A copy of one of the pictures, for when it is drawn to itself, and which
// 16x16 blocks of it are up to date.
static C3D_Tex wide_copy; // made on first use
static int wide_copy_of = -1;
static u32 wide_copied[PSYZ_WIDE_H / TC_VBLOCK];

// Where primitives go, worked out again when something about it has changed.
static struct {
    bool known;
    int x0, y0, x1, y1; // the draw area in the target, inclusive
    int off_x, off_y;   // the drawing offset there
    Layer* layer;       // the target, NULL for VRAM
    int wide;           // whose picture that is, or -1
    bool hooked;        // wide_hook sees them, with wide_draw
} aim;

// The PS1 GPU's state that a program's display list may leave behind.
typedef struct {
    u16 tpage;
    bool dither;
    u32 twin;
    int area_x0, area_y0, area_x1, area_y1;
    int off_x, off_y;
    bool mask_set, mask_check;
} GpuState;

// Between Psyz_3dsBeginLayer and Psyz_3dsEndLayer.
static struct {
    Layer* layer;            // NULL: outside of them
    const u_long *from, *to; // which packets it takes, or NULL for all
    u32 state[4];            // what the last primitive taken was drawn with
    GpuState before;         // the game's, when it takes all
    bool at_once;            // Psyz_3dsBeginLayerOnce: nothing is taken
} taking;

// ===== instrumentation =====

typedef struct {
    u64 frames;
    u64 vsync_tick;   // end of the last VSync
    u64 cpu_ticks;    // between VSync calls, minus the waits below
    u64 begin_wait;   // C3D_FrameBegin waiting for the previous frame
    u64 sync_wait;    // readbacks and forced flushes waiting for the GPU
    u64 vblank_wait;  // VSync waiting for the vertical blank
    u64 decode_ticks; // texture page decoding
    u32 readbacks, forced_flushes, draw_calls, vertices;
    float gpu_ms; // C3D_GetDrawingTime of the last frame
} FrameStats;

static FrameStats fs, fs_shown;
static u64 last_frame_ticks, last_draw_ticks;
static u64 stats_window_start;
static u32 stats_window_frames;

#ifdef PSYZ_3DS_NO_STATS
#define STATS_ENABLED 0
#else
#define STATS_ENABLED 1
#endif

// ===== frame and batch management =====

static void ApplyScissor(int x0, int y0, int x1, int y1);
static void ExitLater(void);
static void ApplyState(const DrawState* s);

// Writes the CPU's cache out to memory before the GPU reads it, with the
// kernel's own call: GSPGPU_FlushDataCache asks the GSP service for it, a round
// trip each time.
static void FlushCache(const void* p, u32 size) {
    if (R_FAILED(svcFlushProcessDataCache(
            CUR_PROCESS_HANDLE, (u32)(uintptr_t)p, size))) {
        GSPGPU_FlushDataCache(p, size);
    }
}

// The PICA200 drops a triangle whole that has a corner further right than this
// in the target (seen on a console; Azahar draws it).
#define MAX_X 1023

#ifdef PSYZ_3DS_LIKE_CONSOLE
// For a build that is tried in Azahar: drops what the console would.
static void DropLikeConsole(void) {
    for (int i = batch_first; i + 3 <= vused; i += 3) {
        Vtx* v = &varena[i];
        if (MAX(v[0].x, MAX(v[1].x, v[2].x)) >= (MAX_X + 1) * SUBPX) {
            v[0] = v[1] = v[2];
        }
    }
}
#endif

static void DrawBatch(void) {
    int n = vused - batch_first;
    if (n > 0) {
#ifdef PSYZ_3DS_LIKE_CONSOLE
        DropLikeConsole();
#endif
        C3D_DrawArrays(GPU_TRIANGLES, batch_first, n);
        cmdbuf_low = C3D_GetCmdBufUsage() >= 0.9f;
        fs.draw_calls++;
        fs.vertices += (u32)n;
    }
    batch_first = vused;
}

// A second batch, with another state, that waits while primitives still join
// the open one. A model that fades or glows draws each face twice, with another
// blending each time: one draw call for each face, or two for the whole model.
// The PS1 draws in order, so a primitive only goes ahead of the waiting ones
// when it covers none of their pixels.
#define MAX_WAITING 32
// After this many primitives in a row for the same batch the two states don't
// alternate, and keeping both open is wasted time.
#define MAX_IN_A_ROW 8
typedef struct {
    int x0, y0, x1, y1;
} Box;
static struct {
    DrawState state;
    int prims, vertices;
    int in_a_row; // primitives since the last one for the other batch
    bool to_open; // the last one joined the open batch
    Box box[MAX_WAITING], all; // of each primitive, and around all of them
    u8 count[MAX_WAITING];     // of its vertices: 3 or 6
    Vtx vtx[MAX_WAITING * 6];
} waiting;

// Draws the open batch, and makes the waiting one the open one.
static void OpenWaiting(void) {
    const int n = waiting.vertices;
    waiting.prims = waiting.vertices = 0;
    DrawBatch();
    ApplyState(&waiting.state);
    memcpy(&varena[vused], waiting.vtx, (size_t)n * sizeof(Vtx));
    vused += n;
}

static void FlushBatch(void) {
    if (waiting.prims) {
        OpenWaiting();
    }
    DrawBatch();
}

static void BindPipeline(void) {
    C3D_BindProgram(&program);
    C3D_SetAttrInfo(&attr_info);
    C3D_SetBufInfo(&buf_info);
    C3D_CullFace(GPU_CULL_NONE);
    C3D_DepthTest(false, GPU_ALWAYS, GPU_WRITE_COLOR);
    C3D_EarlyDepthTest(false, GPU_EARLYDEPTH_GREATER, 0);
    C3D_StencilTest(false, GPU_ALWAYS, 0, 0, 0);
    C3D_TexBind(1, &dither_tex);
}

// Has the GPU draw to a layer, or to VRAM with NULL.
static void OpenTarget(Layer* l) {
    // also resets the viewport and the scissor
    C3D_FrameDrawOn(l ? l->rt : vram_rt);
    C3D_FVUnifMtx4x4(GPU_VERTEX_SHADER, loc_proj, l ? &proj_layer : &proj_vram);
    open_target = l;
    state_valid = false;
    scissor_key[0] = -1;
}

// The same, when it doesn't do so already.
static void UseTarget(Layer* l) {
    if (l != open_target) {
        FlushBatch();
        OpenTarget(l);
    }
}

static void BeginFrame(void) {
    if (frame_open) {
        return;
    }
    u64 t0 = svcGetSystemTick();
    C3D_FrameBegin(0); // waits for the GPU to finish the previous frame
    fs.begin_wait += svcGetSystemTick() - t0;
    copies_done = 0;
    frame_open = true;
    frame_id++;
    Tc_BeginFrame(&tc, frame_id);
    cmdbuf_low = false;
    vused = batch_first = 0;
    stage_x = stage_y = 0;
    copies = 0;
    BindPipeline();
    OpenTarget(drawing_layer);
}

// The blocks of each place that were decoded since the GPU last had a frame.
static u64 unflushed[TC_PLACES];
static bool any_unflushed;

// Before the GPU starts on the frame, or on the part of it so far.
static void FlushTextures(void) {
    if (!any_unflushed) {
        return;
    }
    any_unflushed = false;
    const u64 t0 = svcGetSystemTick();
    // Only a row of a texture's tiles is contiguous. Pages side by side share
    // it: one call for the blocks of all of them, and what is between.
    for (int place = 0; place < n_places; place += PAGES_ACROSS) {
        for (int by = 0; by < TC_BLOCKS_PER_ROW; by++) {
            u64 row = 0;
            for (int i = 0; i < PAGES_ACROSS; i++) {
                row |= (unflushed[place + i] >> (by * TC_BLOCKS_PER_ROW) & 0xFF)
                       << (i * TC_BLOCKS_PER_ROW);
            }
            if (!row) {
                continue;
            }
            const int first = Tc_LowBit(row), last = Tc_HighBit(row);
            for (int y = 0; y < TC_BLOCK; y += 8) {
                FlushCache(
                    &tc.pixels[place][Tc_PageTileAt(
                        (u32)(first * TC_BLOCK), (u32)(by * TC_BLOCK + y))],
                    (u32)(last - first + 1) * TC_BLOCK * 8 * sizeof(u32));
            }
        }
    }
    memset(unflushed, 0, sizeof(unflushed));
    fs.decode_ticks += svcGetSystemTick() - t0;
}

static void EndFrame(void) {
    if (!frame_open) {
        return;
    }
    FlushBatch();
    // C3D_FrameEnd(0) flushes the data cache over the whole linear heap;
    // only the vertices of this frame need it, the textures were flushed
    // when written
    if (vused) {
        FlushCache(varena, (u32)vused * sizeof(Vtx));
    }
    const int stage_rows = stage_y + (stage_x > 0);
    if (stage_rows) {
        // the first rows of the image are the last ones in memory
        const u32 bytes =
            (u32)stage_rows * TC_VBLOCK * VRAM_W * (u32)sizeof(u16);
        FlushCache(
            (u8*)stage_tex.data + VRAM_W * VRAM_H * sizeof(u16) - bytes, bytes);
    }
    FlushTextures();
    C3D_FrameEnd(GX_CMDLIST_FLUSH);
    frame_open = false;
}

// Submits the frame. The next BeginFrame waits for the GPU to finish it,
// after which its vertices, staging texels and texture slots are free.
static void SyncGpu(void) { EndFrame(); }

// Room for n more vertices in this frame, else submit it and start another.
static void Reserve(int n) {
    BeginFrame();
    if (vused + waiting.vertices + n <= vcap && !cmdbuf_low) {
        return;
    }
    fs.forced_flushes++;
    SyncGpu();
    BeginFrame();
}

// ===== VRAM shadow =====

// Bits of the blocks that hold columns x0 to x1 (inclusive, inside VRAM).
static inline u64 BlockColumns(int x0, int x1) {
    const int bx0 = x0 / TC_VBLOCK, bx1 = x1 / TC_VBLOCK;
    return (~(u64)0 >> (TC_VBLOCKS_X - 1 - (bx1 - bx0))) << bx0;
}

// Bits of the pixel rows y0 to y1 (inclusive) that are in this row of blocks.
static inline unsigned PixelRows(int by, int y0, int y1) {
    const int first = MAX(y0 - by * TC_VBLOCK, 0);
    const int last = MIN(y1 - by * TC_VBLOCK, TC_VBLOCK - 1);
    return (0xFFFFu << first) & (0xFFFFu >> (TC_VBLOCK - 1 - last));
}

// Whether the shadow is behind the GPU in these columns of blocks between pixel
// rows y0 and y1 (inclusive), as far as they are in this row of blocks.
static inline bool IsDrawn(int by, u64 columns, int y0, int y1) {
    return (gpu_ahead[by] & columns) && (gpu_rows[by] & PixelRows(by, y0, y1));
}

// Copies a block of the readback to the shadow, but for the given rows.
static void UntileBlock(int bx, int by, unsigned kept_rows) {
    u16 kept[TC_VBLOCK][TC_VBLOCK];
    u16* block = &shadow[(by * VRAM_W + bx) * TC_VBLOCK];
    for (int y = 0; kept_rows && y < TC_VBLOCK; y++) {
        memcpy(kept[y], &block[y * VRAM_W], sizeof(kept[y]));
    }
    for (int y = 0; y < TC_VBLOCK; y += 8) {
        const u32 tiles = Tc_TileAt(
            (u32)bx * TC_VBLOCK, (u32)(by * TC_VBLOCK + y), VRAM_W, VRAM_H);
        for (int x = 0; x < TC_VBLOCK; x += 8) {
            Tc_TileToPs1(
                &block[y * VRAM_W + x], VRAM_W, &readback[tiles + (u32)x * 8]);
        }
    }
    for (int y = 0; kept_rows >> y; y++) {
        if (kept_rows >> y & 1) {
            memcpy(&block[y * VRAM_W], kept[y], sizeof(kept[y]));
        }
    }
}

static bool ClipToVram(int* x0, int* y0, int* x1, int* y1) {
    *x0 = MAX(*x0, 0);
    *y0 = MAX(*y0, 0);
    *x1 = MIN(*x1, VRAM_W - 1);
    *y1 = MIN(*y1, VRAM_H - 1);
    return *x0 <= *x1 && *y0 <= *y1;
}

static void SyncWide(int x0, int y0, int x1, int y1);

// Brings the shadow up to date with the GPU in the rectangle's rows of blocks,
// if it is behind anywhere in the rectangle. The copy takes whole rows anyway,
// and what is drawn beside these pixels is often wanted next.
static void Readback(int x, int y, int w, int h) {
    int x1 = x + w - 1, y1 = y + h - 1;
    if (!ClipToVram(&x, &y, &x1, &y1)) {
        return;
    }
    SyncWide(x, y, x1, y1);
    const u64 columns = BlockColumns(x, x1);
    int by0 = y / TC_VBLOCK, by1 = y1 / TC_VBLOCK;
    while (by0 <= by1 && !IsDrawn(by0, columns, y, y1)) {
        by0++;
    }
    while (by1 >= by0 && !IsDrawn(by1, columns, y, y1)) {
        by1--;
    }
    if (by0 > by1) {
        return;
    }
    EndFrame();
    u64 t0 = svcGetSystemTick();
    // waits for the queued frame, then a raw copy of these rows of the render
    // target (RAW_COPY selects texture-copy mode; GX_TextureCopy does not set
    // it). A row of tiles is contiguous, and the image's last one comes first.
    const u32 start =
        Tc_TileAt(0, (u32)(by1 + 1) * TC_VBLOCK - 8, VRAM_W, VRAM_H);
    const u32 bytes =
        (u32)(by1 - by0 + 1) * TC_VBLOCK * VRAM_W * (u32)sizeof(u16);
    const u32 dim = GX_BUFFER_DIM((VRAM_W * 8 * sizeof(u16)) >> 4, 0);
    C3D_SyncTextureCopy(
        (ctru_u32*)((u16*)vram_tex.data + start), dim,
        (ctru_u32*)(readback + start), dim, bytes, GX_TRANSFER_RAW_COPY(1));
    fs.sync_wait += svcGetSystemTick() - t0;
    // C3D_SyncTextureCopy waits for the event that ends a copy, and the last
    // frame's copy to the screen may have left that set. Starting a frame waits
    // until everything queued is done.
    BeginFrame();
    GSPGPU_InvalidateDataCache(readback + start, bytes);
    fs.readbacks++;
    for (int by = by0; by <= by1; by++) {
        for (u64 left = gpu_ahead[by]; left; left &= left - 1) {
            const int bx = __builtin_ctzll(left);
            UntileBlock(bx, by, cpu_rows[by][bx]);
            cpu_rows[by][bx] = 0;
        }
        gpu_ahead[by] = 0;
    }
}

// Whether the shadow is behind the GPU anywhere in the rectangle.
static bool RectDirty(int x, int y, int w, int h) {
    int x1 = x + w - 1, y1 = y + h - 1;
    if (!ClipToVram(&x, &y, &x1, &y1)) {
        return false;
    }
    SyncWide(x, y, x1, y1);
    const u64 columns = BlockColumns(x, x1);
    for (int by = y / TC_VBLOCK; by <= y1 / TC_VBLOCK; by++) {
        if (IsDrawn(by, columns, y, y1)) {
            return true;
        }
    }
    return false;
}

// The part of [x0, x1] x [y0, y1] (inclusive) that a draw can change.
static bool ClipToArea(int* x0, int* y0, int* x1, int* y1) {
    *x0 = MAX(*x0, aim.x0);
    *y0 = MAX(*y0, aim.y0);
    *x1 = MIN(*x1, aim.x1);
    *y1 = MIN(*y1, aim.y1);
    return ClipToVram(x0, y0, x1, y1);
}

// The GPU is about to change pixels in the blocks of [x0, x1] x [y0, y1]
// (inclusive, inside VRAM).
static void NoteGpuBlocks(int x0, int y0, int x1, int y1) {
    // pixel rows the GPU already had ahead had their version bumped when they
    // got there, and nothing decoded them since: no need to bump it again
    const u64 columns = BlockColumns(x0, x1);
    u64 fresh = 0;
    for (int by = y0 / TC_VBLOCK; by <= y1 / TC_VBLOCK; by++) {
        const unsigned before = gpu_ahead[by] ? gpu_rows[by] : 0;
        const unsigned rows = PixelRows(by, y0, y1);
        fresh |= rows & ~before ? columns : columns & ~gpu_ahead[by];
        gpu_rows[by] = (u16)(before | rows);
        gpu_ahead[by] |= columns;
        page_ready[by] &= ~columns;
    }
    if (fresh) {
        Tc_NoteWrite(&tc, x0, y0, x1 - x0 + 1, y1 - y0 + 1);
    }
}

// ===== pipeline state =====

// The pixels of the target that can be drawn to, inclusive.
static void ApplyScissor(int x0, int y0, int x1, int y1) {
    x0 = CLAMP(x0, 0, VRAM_W);
    y0 = CLAMP(y0, 0, VRAM_H);
    x1 = CLAMP(x1 + 1, 0, VRAM_W);
    y1 = CLAMP(y1 + 1, 0, VRAM_H);
    if (scissor_key[0] == x0 && scissor_key[1] == y0 && scissor_key[2] == x1 &&
        scissor_key[3] == y1) {
        return;
    }
    FlushBatch();
    scissor_key[0] = x0;
    scissor_key[1] = y0;
    scissor_key[2] = x1;
    scissor_key[3] = y1;
    if (x1 <= x0 || y1 <= y0) {
        // nothing can be drawn: an empty scissor box
        C3D_SetScissor(GPU_SCISSOR_NORMAL, 0, 0, 0, 0);
    } else {
        C3D_SetScissor(GPU_SCISSOR_NORMAL, (u32)x0, (u32)y0, (u32)x1, (u32)y1);
    }
}

static C3D_Tex* TexOf(int tex) {
    switch (tex) {
    case TEX_NONE:
        return NULL;
    case TEX_STAGE:
        return &stage_tex;
    case TEX_VRAM:
        return &vram_tex;
    case TEX_RGB24:
        return &rgb24_tex;
    case TEX_PAGE:
    case TEX_COPY:
        return &page_tex;
    case TEX_PANEL:
        return &panel_tex;
    case TEX_HELD:
        return &held_tex;
    default:
        if (tex <= TEX_WIDE_PAGE) {
            const int i = TEX_WIDE_PAGE - tex;
            return i < PSYZ_WIDE_FRAMES ? &wide[i].layer.tex : &wide_copy;
        }
        if (tex <= TEX_WIDE) {
            return &wide[TEX_WIDE - tex].layer.tex;
        }
        if (tex <= TEX_SIDES) {
            return &sides_tex[TEX_SIDES - tex];
        }
        if (tex <= TEX_LAYER) {
            return &layers[TEX_LAYER - tex].tex;
        }
        return &place_tex[tex];
    }
}

// Whether a texture is one that the GPU drew, sampled as a 15-bit page.
static inline bool IsDrawnPage(int tex) {
    return tex == TEX_PAGE || tex <= TEX_WIDE_PAGE;
}

static void ApplyBlend(const DrawState* s) {
    // the mask check keeps pixels whose destination alpha (mask bit) is set
    const GPU_BLENDFACTOR src =
        s->check_mask ? GPU_ONE_MINUS_DST_ALPHA : GPU_ONE;
    const GPU_BLENDFACTOR keep_a = s->check_mask ? GPU_DST_ALPHA : GPU_ZERO;
    if (IsDrawnPage(s->tex) && s->pass == PASS_NOSTP && !s->set_mask) {
        // the alpha that passed the test is not the mask bit, which is 0
        C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ZERO,
                       GPU_ZERO, GPU_ZERO);
        return;
    }
    switch (s->blend) {
    case BLEND_NONE:
        C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, src, keep_a, src, keep_a);
        break;
    case BLEND_HALF:
        // Not exact with the mask check: the colour factors cannot depend on
        // both 0.5 and the destination alpha, so masked pixels still blend.
        // Their mask bit is kept.
        C3D_BlendingColor(0x80808080);
        // 128/255 of the source and 127/255 of the destination, whose widened
        // low bits make up for it: two halves of 128 come out a step too
        // bright for 1 in 16 pairs of 5-bit values.
        C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_CONSTANT_COLOR,
                       GPU_ONE_MINUS_CONSTANT_COLOR, src, keep_a);
        break;
    case BLEND_ADD:
    case BLEND_QUARTER: // the combiner made a quarter of the source
        C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, src, GPU_ONE, src, keep_a);
        break;
    case BLEND_SUB:
        C3D_AlphaBlend(GPU_BLEND_REVERSE_SUBTRACT, GPU_BLEND_ADD, src, GPU_ONE,
                       src, keep_a);
        break;
    }
}

// Alpha classes of decoded texels: see 3ds_texcache.h. The combiner adds 0x80
// when the mask bit is forced.
static void ApplyAlphaTest(const DrawState* s) {
    const int force = s->set_mask ? 0x80 : 0;
    if (IsDrawnPage(s->tex)) {
        C3D_AlphaTest(true, GPU_GREATER, force); // see ApplyPageAlpha
        return;
    }
    switch (s->pass) {
    case PASS_ALL:
        C3D_AlphaTest(false, GPU_ALWAYS, 0);
        break;
    case PASS_OPAQUE:
        C3D_AlphaTest(true, GPU_GREATER, force);
        break;
    case PASS_NOSTP:
        C3D_AlphaTest(true, GPU_EQUAL, TC_ALPHA_OPAQUE + force);
        break;
    case PASS_STP:
        C3D_AlphaTest(true, GPU_EQUAL, s->set_mask ? 0xFF : TC_ALPHA_STP);
        break;
    }
}

// page_tex has no alpha classes, only the STP bit as its alpha. The alpha
// channel of the first three stages works out whether a texel is in the class
// of the pass: r + g + b - a is above 0 for one without the STP bit that isn't
// transparent (0x0000), and a for one with it. A stage after them adds 0x80 to
// force the mask bit, and the alpha test takes it off again.
static void ApplyPageAlpha(int pass) {
    C3D_TexEnv* env = C3D_GetTexEnv(0);
    C3D_TexEnvSrc(env, C3D_Alpha, GPU_TEXTURE0, GPU_TEXTURE0, 0);
    C3D_TexEnvOpAlpha(env, GPU_TEVOP_A_SRC_R, GPU_TEVOP_A_SRC_G, 0);
    C3D_TexEnvFunc(env, C3D_Alpha, GPU_ADD);
    env = C3D_GetTexEnv(1);
    C3D_TexEnvSrc(env, C3D_Alpha, GPU_PREVIOUS, GPU_TEXTURE0, 0);
    C3D_TexEnvOpAlpha(env, GPU_TEVOP_A_SRC_ALPHA, GPU_TEVOP_A_SRC_B, 0);
    C3D_TexEnvFunc(env, C3D_Alpha, GPU_ADD);
    env = C3D_GetTexEnv(2);
    if (pass == PASS_STP) {
        C3D_TexEnvSrc(env, C3D_Alpha, GPU_TEXTURE0, 0, 0);
        C3D_TexEnvFunc(env, C3D_Alpha, GPU_REPLACE);
    } else {
        C3D_TexEnvSrc(env, C3D_Alpha, GPU_PREVIOUS, GPU_TEXTURE0, 0);
        C3D_TexEnvFunc(env, C3D_Alpha, GPU_SUBTRACT);
    }
}

// What the texture combiners are set up for: all that ApplyTexEnv looks at.
enum {
    ENV_UNTEXTURED = 1,
    ENV_RAW = 2,
    ENV_DITHER = 4,
    ENV_SET_MASK = 8,
    ENV_CUT = 16,
    ENV_QUARTER = 32,
    ENV_PAGE = 64,
    ENV_PAGE_STP = 128,
};

static unsigned EnvOf(const DrawState* s) {
    unsigned env = 0;
    env |= s->tex == TEX_NONE ? ENV_UNTEXTURED : s->raw ? ENV_RAW : 0;
    env |= s->dither ? ENV_DITHER : 0;
    env |= s->set_mask ? ENV_SET_MASK : 0;
    env |= s->blend != BLEND_NONE ? ENV_CUT : 0;
    env |= s->blend == BLEND_QUARTER ? ENV_QUARTER : 0;
    if (IsDrawnPage(s->tex)) {
        env |= ENV_PAGE | (s->pass == PASS_STP ? ENV_PAGE_STP : 0);
    }
    return env;
}

static void ApplyTexEnv(unsigned want) {
    int stage = 0;
    C3D_TexEnv* env = C3D_GetTexEnv(stage++);
    C3D_TexEnvInit(env);
    if (want & ENV_UNTEXTURED) {
        C3D_TexEnvSrc(env, C3D_Both, GPU_PRIMARY_COLOR, 0, 0);
        C3D_TexEnvFunc(env, C3D_Both, GPU_REPLACE);
    } else if (want & ENV_RAW) {
        C3D_TexEnvSrc(env, C3D_Both, GPU_TEXTURE0, 0, 0);
        C3D_TexEnvFunc(env, C3D_Both, GPU_REPLACE);
    } else {
        // PS1: texel * colour / 128, so 0x80 is 1.0
        C3D_TexEnvSrc(env, C3D_RGB, GPU_TEXTURE0, GPU_PRIMARY_COLOR, 0);
        C3D_TexEnvFunc(env, C3D_RGB, GPU_MODULATE);
        C3D_TexEnvScale(env, C3D_RGB, GPU_TEVSCALE_2);
        C3D_TexEnvSrc(env, C3D_Alpha, GPU_TEXTURE0, 0, 0);
        C3D_TexEnvFunc(env, C3D_Alpha, GPU_REPLACE);
    }
    // what the stages after the dither take off its bias
    int bias = 0;
    if (want & ENV_DITHER) {
        env = C3D_GetTexEnv(stage++);
        C3D_TexEnvInit(env);
        C3D_TexEnvSrc(env, C3D_RGB, GPU_PREVIOUS, GPU_TEXTURE1, 0);
        C3D_TexEnvFunc(env, C3D_RGB, GPU_ADD);
        C3D_TexEnvSrc(env, C3D_Alpha, GPU_PREVIOUS, 0, 0);
        C3D_TexEnvFunc(env, C3D_Alpha, GPU_REPLACE);
        bias = DITHER_BIAS;
    }
    // The PS1 cuts the source to 5 bits a channel before it blends, and to a
    // quarter of that in mode 3. The fraction would otherwise add up with the
    // low bits of the widened destination, one step too bright for each layer.
    // (x - 4) * 32 / 255 rounds to x / 8 cut down, and (x - 16) * 8 / 255 to
    // x / 32, for every x. Writing to the target cuts an opaque colour.
    const bool cut = (want & ENV_CUT) != 0;
    const bool quarter = (want & ENV_QUARTER) != 0;
    bias += quarter ? 16 : cut ? 4 : 0;
    if (bias) {
        env = C3D_GetTexEnv(stage++);
        C3D_TexEnvInit(env);
        C3D_TexEnvSrc(env, C3D_RGB, GPU_PREVIOUS, GPU_CONSTANT, 0);
        C3D_TexEnvFunc(env, C3D_RGB, GPU_SUBTRACT);
        C3D_TexEnvSrc(env, C3D_Alpha, GPU_PREVIOUS, 0, 0);
        C3D_TexEnvFunc(env, C3D_Alpha, GPU_REPLACE);
        C3D_TexEnvColor(env, 0xFF000000 | (u32)bias * 0x010101);
    }
    if (cut) {
        env = C3D_GetTexEnv(stage++);
        C3D_TexEnvInit(env);
        C3D_TexEnvSrc(env, C3D_RGB, GPU_PREVIOUS, GPU_CONSTANT, 0);
        C3D_TexEnvFunc(env, C3D_RGB, GPU_MODULATE);
        C3D_TexEnvScale(env, C3D_RGB, GPU_TEVSCALE_4);
        C3D_TexEnvSrc(env, C3D_Alpha, GPU_PREVIOUS, 0, 0);
        C3D_TexEnvFunc(env, C3D_Alpha, GPU_REPLACE);
        C3D_TexEnvColor(env, quarter ? 0xFF080808 : 0xFF202020);
        env = C3D_GetTexEnv(stage++);
        C3D_TexEnvInit(env);
        C3D_TexEnvSrc(env, C3D_Both, GPU_PREVIOUS, 0, 0);
        C3D_TexEnvFunc(env, C3D_Both, GPU_REPLACE);
        C3D_TexEnvScale(env, C3D_RGB, GPU_TEVSCALE_2);
    }
    while ((want & ENV_PAGE) && stage < 3) {
        C3D_TexEnvInit(C3D_GetTexEnv(stage++)); // for ApplyPageAlpha
    }
    if (want & ENV_SET_MASK) {
        env = C3D_GetTexEnv(stage++);
        C3D_TexEnvInit(env);
        C3D_TexEnvSrc(env, C3D_RGB, GPU_PREVIOUS, 0, 0);
        C3D_TexEnvFunc(env, C3D_RGB, GPU_REPLACE);
        C3D_TexEnvSrc(env, C3D_Alpha, GPU_PREVIOUS, GPU_CONSTANT, 0);
        C3D_TexEnvFunc(env, C3D_Alpha, GPU_ADD);
        C3D_TexEnvColor(env, 0x80000000);
    }
    while (stage < 6) {
        C3D_TexEnvInit(C3D_GetTexEnv(stage++)); // pass the previous through
    }
    if (want & ENV_PAGE) {
        ApplyPageAlpha(want & ENV_PAGE_STP ? PASS_STP : PASS_NOSTP);
    }
}

static u16 uv_size[2];   // the texture size the shader's uvscale is for
static unsigned cur_env; // what the combiners are set up for

static void ApplyState(const DrawState* s) {
    if (state_valid && SameState(s, &cur_state)) {
        return;
    }
    FlushBatch();
    const DrawState* old = state_valid ? &cur_state : NULL;
    if (!old || old->tex != s->tex || old->linear != s->linear) {
        C3D_Tex* t = TexOf(s->tex);
        if (t) {
            GPU_TEXTURE_FILTER_PARAM f = s->linear ? GPU_LINEAR : GPU_NEAREST;
            C3D_TexSetFilter(t, f, f);
            C3D_TexSetWrap(t, GPU_REPEAT, GPU_REPEAT);
            C3D_TexBind(0, t);
            // most textures are pages of one size, and a uniform is slow to set
            if (uv_size[0] != t->width || uv_size[1] != t->height) {
                uv_size[0] = t->width;
                uv_size[1] = t->height;
                C3D_FVUnifSet(GPU_VERTEX_SHADER, loc_uvscale, 1.0f / t->width,
                              1.0f / t->height, 0.0f, 0.0f);
            }
        } else {
            C3D_TexBind(0, NULL);
        }
    }
    // page_tex works out alpha its own way, for each pass
    const bool page_changed =
        old && (IsDrawnPage(old->tex) || IsDrawnPage(s->tex)) &&
        (old->tex != s->tex || old->pass != s->pass);
    // Setting the combiners up takes most of the time of a change, and models
    // that glow or fade change the blending for every face. Adding and
    // subtracting use the same set-up. So can an opaque colour: cutting it to 5
    // bits is what the render target does with it anyway.
    const unsigned env = EnvOf(s);
    if (!old || (env != cur_env && (env | ENV_CUT) != cur_env)) {
        ApplyTexEnv(env);
        cur_env = env;
    }
    if (!old || old->blend != s->blend || old->check_mask != s->check_mask ||
        old->set_mask != s->set_mask || page_changed) {
        ApplyBlend(s);
    }
    if (!old || old->pass != s->pass || old->set_mask != s->set_mask ||
        page_changed) {
        ApplyAlphaTest(s);
    }
    cur_state = *s;
    state_valid = true;
}

// ===== initialisation =====

static void MakeVramProjection(void) {
    // 12.4 fixed point VRAM coordinates -> clip space; PS1 y = 0 at NDC -1
    Mtx_Zeros(&proj_vram);
    proj_vram.r[0].x = 2.0f / (VRAM_W * SUBPX);
    proj_vram.r[0].w = -1.0f;
    proj_vram.r[1].y = 2.0f / (VRAM_H * SUBPX);
    proj_vram.r[1].w = -1.0f;
    proj_vram.r[3].w = 1.0f;
    proj_layer = proj_vram;
    proj_layer.r[0].x = 2.0f / (LAYER_TEX_W * SUBPX);
    proj_layer.r[1].y = 2.0f / (LAYER_TEX_H * SUBPX);
    // a small target of the sides is SIDES_UNIT by SIDES_UNIT, whatever its
    // size
    proj_sides = proj_vram;
    proj_sides.r[0].x = proj_sides.r[1].y = 2.0f / (SIDES_UNIT * SUBPX);
    // the screens' targets are 240x400 and 240x320 and rotated: x and y in
    // screen pixels, y = 0 at the top
    C3D_Mtx ortho, scale;
    Mtx_OrthoTilt(&ortho, 0.0f, TOP_W, TOP_H, 0.0f, 0.0f, 1.0f, true);
    Mtx_Identity(&scale);
    scale.r[0].x = 1.0f / SUBPX;
    scale.r[1].y = 1.0f / SUBPX;
    Mtx_Multiply(&proj_top, &ortho, &scale);
    Mtx_OrthoTilt(&ortho, 0.0f, BOTTOM_W, BOTTOM_H, 0.0f, 0.0f, 1.0f, true);
    Mtx_Multiply(&proj_bottom, &ortho, &scale);
}

static void InitDitherTexture(void) {
    static const int dither[4][4] = {
        {-4, 0, -3, 1}, {2, -2, 3, -1}, {-3, 1, -4, 0}, {3, -1, 2, -2}};
    uint32_t img[8 * 8];
    for (int y = 0; y < 8; y++) {
        for (int x = 0; x < 8; x++) {
            u32 d = (u32)(DITHER_BIAS + dither[y & 3][x & 3]);
            img[y * 8 + x] = (d << 24) | (d << 16) | (d << 8) | 0xFF;
        }
    }
    C3D_TexInit(&dither_tex, 8, 8, GPU_RGBA8);
    Tc_Swizzle32(dither_tex.data, img, 8, 8);
    C3D_TexFlush(&dither_tex);
    C3D_TexSetFilter(&dither_tex, GPU_NEAREST, GPU_NEAREST);
    C3D_TexSetWrap(&dither_tex, GPU_REPEAT, GPU_REPEAT);
}

static bool InitPlatform(void) {
    if (is_init) {
        return true;
    }
    if (!C3D_Init(CMDBUF_BYTES)) {
        ERRORF("C3D_Init failed");
        return false;
    }
    shader_dvlb = DVLB_ParseFile(
        (ctru_u32*)psyz_3ds_gpu_shbin, (u32)psyz_3ds_gpu_shbin_size);
    shaderProgramInit(&program);
    shaderProgramSetVsh(&program, &shader_dvlb->DVLE[0]);
    loc_proj = shaderInstanceGetUniformLocation(program.vertexShader, "proj");
    loc_uvscale =
        shaderInstanceGetUniformLocation(program.vertexShader, "uvscale");

    AttrInfo_Init(&attr_info);
    AttrInfo_AddLoader(&attr_info, 0, GPU_SHORT, 2);
    AttrInfo_AddLoader(&attr_info, 1, GPU_FLOAT, 2);
    AttrInfo_AddLoader(&attr_info, 2, GPU_UNSIGNED_BYTE, 4);

    varena = linearAlloc(VERTEX_BYTES);
    vcap = VERTEX_BYTES / (int)sizeof(Vtx);
    BufInfo_Init(&buf_info);
    BufInfo_Add(&buf_info, varena, sizeof(Vtx), 3, 0x210);

    bool ok = varena != NULL;
    ok = ok && C3D_TexInitVRAM(&vram_tex, VRAM_W, VRAM_H, GPU_RGBA5551);
    if (ok) {
        vram_rt =
            C3D_RenderTargetCreateFromTex(&vram_tex, GPU_TEXFACE_2D, 0, -1);
        ok = vram_rt != NULL;
    }
    ok = ok && C3D_TexInitVRAM(&page_tex, VRAM_W, VRAM_H, GPU_RGBA5551);
    ok = ok && C3D_TexInit(&stage_tex, VRAM_W, VRAM_H, GPU_RGBA5551);
    readback = ok ? linearAlloc(VRAM_W * VRAM_H * sizeof(u16)) : NULL;
    shadow = ok ? calloc(VRAM_W * VRAM_H, sizeof(u16)) : NULL;
    ok = readback && shadow;
    // as many page slots as linear memory allows, keeping some for the game
    // (NDSP buffers and the like)
    uint32_t* pixels[TC_PLACES];
    const size_t texture_bytes =
        TC_TEXTURE_SIZE * TC_TEXTURE_SIZE * sizeof(u32);
    while (ok && n_places < TC_PLACES &&
           linearSpaceFree() >= texture_bytes + LINEAR_RESERVE &&
           C3D_TexInit(&place_tex[n_places / TC_PLACES_PER_TEXTURE],
                       TC_TEXTURE_SIZE, TC_TEXTURE_SIZE, GPU_RGBA8)) {
        uint32_t* data = place_tex[n_places / TC_PLACES_PER_TEXTURE].data;
        for (int i = 0; i < TC_PLACES_PER_TEXTURE; i++) {
            const u32 x = (u32)(i % PAGES_ACROSS * TC_PAGE_SIZE);
            const u32 y = (u32)(i / PAGES_ACROSS * TC_PAGE_SIZE);
            pixels[n_places++] =
                data + Tc_TileAt(x, y + TC_PAGE_SIZE - 8, TC_TEXTURE_SIZE,
                                 TC_TEXTURE_SIZE);
        }
    }
    ok = ok && n_places >= MIN_PLACES;
    if (ok) {
        top_rt = C3D_RenderTargetCreate(TOP_H, TOP_W, GPU_RB_RGBA8, -1);
        ok = top_rt != NULL;
    }
    if (!ok) {
        ERRORF("not enough memory for the renderer");
        return false;
    }
    C3D_RenderTargetSetOutput(top_rt, GFX_TOP, GFX_LEFT, TOP_TRANSFER);
    Tc_Init(&tc, pixels, n_places);
    InitDitherTexture();
    MakeVramProjection();

    is_init = true;
    // VRAM keeps whatever the previous program left there: black, like
    // the shadow
    BeginFrame();
    C3D_RenderTargetClear(vram_rt, C3D_CLEAR_ALL, 0, 0);
    INFOF("citro3d renderer: %d texture pages, %u KiB linear memory free",
          n_places, (unsigned)(linearSpaceFree() / 1024));
    stats_window_start = svcGetSystemTick();
    fs.vsync_tick = stats_window_start;
    return true;
}

void Psyz_3dsGpuShutdown(void) {
    if (!is_init) {
        return;
    }
    EndFrame();
    C3D_FrameBegin(0); // wait for the GPU
    C3D_FrameEnd(0);
    ExitLater();
    C3D_RenderTargetDelete(top_rt);
    if (bottom_rt) {
        C3D_RenderTargetDelete(bottom_rt);
        bottom_rt = NULL;
    }
    if (panel_tex.data) {
        C3D_TexDelete(&panel_tex);
    }
    if (held_tex.data) {
        C3D_TexDelete(&held_tex);
        memset(&held_tex, 0, sizeof(held_tex));
        held_copied = false;
    }
    for (int i = 0; i < PSYZ_3DS_LAYERS; i++) {
        if (layers[i].rt) {
            C3D_RenderTargetDelete(layers[i].rt);
            C3D_TexDelete(&layers[i].tex);
        }
        free(layers[i].list);
        free(layers[i].drawn);
        memset(&layers[i], 0, sizeof(layers[i]));
    }
    for (int i = 0; i < PSYZ_WIDE_FRAMES; i++) {
        if (wide[i].layer.rt) {
            C3D_RenderTargetDelete(wide[i].layer.rt);
            C3D_TexDelete(&wide[i].layer.tex);
        }
        memset(&wide[i], 0, sizeof(wide[i]));
    }
    if (wide_copy.data) {
        C3D_TexDelete(&wide_copy);
        memset(&wide_copy, 0, sizeof(wide_copy));
    }
    n_wide = 0;
    aim.known = false;
    C3D_RenderTargetDelete(vram_rt);
    C3D_TexDelete(&vram_tex);
    C3D_TexDelete(&page_tex);
    C3D_TexDelete(&stage_tex);
    C3D_TexDelete(&dither_tex);
    if (rgb24_tex.data) {
        C3D_TexDelete(&rgb24_tex);
    }
    for (int i = 0; i < n_places / TC_PLACES_PER_TEXTURE; i++) {
        C3D_TexDelete(&place_tex[i]);
    }
    n_places = 0;
    linearFree(readback);
    linearFree(varena);
    free(shadow);
    shaderProgramFree(&program);
    DVLB_Free(shader_dvlb);
    C3D_Fini();
    uv_size[0] = uv_size[1] = 0; // the next C3D_Init forgets the uniforms
    is_init = false;
}

// ===== texture pages =====

static u64 BlockMask(int u0, int v0, int u1, int v1) {
    u64 mask = 0;
    for (int by = v0 / TC_BLOCK; by <= v1 / TC_BLOCK; by++) {
        for (int bx = u0 / TC_BLOCK; bx <= u1 / TC_BLOCK; bx++) {
            mask |= (u64)1 << (by * TC_BLOCKS_PER_ROW + bx);
        }
    }
    return mask;
}

// Brings the shadow up to date where the page's texels in these blocks and its
// CLUT come from. The GPU may have drawn into them.
static void ReadbackSources(const TcKey* key, u64 blocks) {
    TcRect r[4];
    int n = Tc_KeySources(key, blocks, r);
    for (int i = 0; i < n; i++) {
        // The CLUT comes after the texels, which are up to date by then, and
        // is one row. What wraps around starts at x = 0.
        const bool wrapped =
            i > 0 && r[i].x == 0 && r[i].h == 1 && (key->clut & 0x3F) != 0;
        if (wrapped && RectDirty(r[i].x, r[i].y, r[i].w, r[i].h) &&
            !Tc_UsesWrappedClut(shadow, key, blocks)) {
            continue;
        }
        Readback(r[i].x, r[i].y, r[i].w, r[i].h);
    }
}

// The slot holding the page with texels [u0, u1] x [v0, v1] up to date, or
// TC_NO_SLOT. *classes gets their TC_HAS_*. Opens a frame.
static int PrepareTexture(
    const TcKey* key, int u0, int v0, int u1, int v1, unsigned* classes) {
    BeginFrame();
    const u64 need = BlockMask(u0, v0, u1, v1);
    int slot = Tc_Find(&tc, key);
    u64 stale = Tc_Stale(&tc, slot, key, need);
    if (!stale) {
        tc.stats.hits++;
        *classes = Tc_Use(&tc, slot, need);
        return slot;
    }
    tc.stats.misses++;
    ReadbackSources(key, stale);
    BeginFrame();
    u64 t0 = svcGetSystemTick();
    u64 written;
    slot = Tc_Refresh(&tc, slot, key, shadow, need, stale, &written);
    if (slot == TC_NO_SLOT) {
        // every place is sampled by this frame
        fs.forced_flushes++;
        SyncGpu();
        BeginFrame();
        slot = Tc_Find(&tc, key);
        stale = Tc_Stale(&tc, slot, key, need);
        slot = Tc_Refresh(&tc, slot, key, shadow, need, stale, &written);
        if (slot == TC_NO_SLOT) {
            return TC_NO_SLOT;
        }
    }
    unflushed[tc.slots[slot].place] |= written;
    any_unflushed |= written != 0;
    fs.decode_ticks += svcGetSystemTick() - t0;
    *classes = Tc_Use(&tc, slot, need);
    return slot;
}

// The pages looked up last. While nothing wrote into a texture's source in the
// same frame, the blocks in ready need no other check.
static struct {
    u16 tpage, clut;
    u32 twin, version, frame;
    int slot;
    u64 ready;
} recent[16];

// PrepareTexture for a primitive's page and CLUT words.
static int FindTexture(
    u16 tpage, u16 clut, int u0, int v0, int u1, int v1, unsigned* classes) {
    const u64 need = BlockMask(u0, v0, u1, v1);
    const unsigned i = (clut ^ (clut >> 6) ^ tpage) % LENU(recent);
    const bool same = recent[i].tpage == tpage && recent[i].clut == clut &&
                      recent[i].twin == twin && recent[i].frame == frame_id &&
                      recent[i].version == tc.version;
    if (same && !(need & ~recent[i].ready)) {
        const u8* of_block = tc.slots[recent[i].slot].classes;
        unsigned found = 0;
        for (u64 left = need; left; left &= left - 1) {
            found |= of_block[Tc_LowBit(left)];
        }
        *classes = found;
        tc.stats.hits++;
        return recent[i].slot;
    }
    const TcKey key = Tc_MakeKey(tpage, clut, twin);
    const int slot = PrepareTexture(&key, u0, v0, u1, v1, classes);
    // the frame is another one if it had to flush
    recent[i].ready =
        same && recent[i].frame == frame_id && recent[i].slot == slot
            ? recent[i].ready | need
            : need;
    recent[i].tpage = tpage;
    recent[i].clut = clut;
    recent[i].twin = twin;
    recent[i].version = tc.version;
    recent[i].frame = slot == TC_NO_SLOT ? 0 : frame_id;
    recent[i].slot = slot;
    return slot;
}

// ===== primitive output =====

static inline int Sign11(int value) {
    value &= 0x7ff;
    return (value ^ 0x400) - 0x400;
}

typedef struct {
    int x, y; // VRAM pixels
    int u, v;
    u8 r, g, b;
} PVert;

// poly: move by POLY_BIAS_X/Y, see SUBPX
static inline Vtx MakeVtxUv(
    const PVert* p, bool poly, u8 a, float du, float dv) {
    Vtx v;
    v.x = (s16)CLAMP(p->x * SUBPX + (poly ? POLY_BIAS_X : 0), -32768, 32767);
    v.y = (s16)CLAMP(p->y * SUBPX + (poly ? POLY_BIAS_Y : 0), -32768, 32767);
    v.u = (float)p->u + du;
    v.v = (float)p->v + dv;
    v.r = p->r;
    v.g = p->g;
    v.b = p->b;
    v.a = a;
    return v;
}

static inline Vtx MakeVtx(const PVert* p, bool poly, u8 a) {
    return MakeVtxUv(p, poly, a, 0, 0);
}

// The PS1 interpolates texture coordinates at the pixel's top-left corner. The
// PICA200 samples the pixel centre, which POLY_BIAS_X/Y put right of and below
// the corner: the triangle's texture plane moves back by its gradient times
// that offset, then on by UV_START or UV_SLANTED. Results in texels.
static void UvShift(
    const PVert* a, const PVert* b, const PVert* c, float* du, float* dv) {
    const float bx = (float)(b->x - a->x), by = (float)(b->y - a->y);
    const float cx = (float)(c->x - a->x), cy = (float)(c->y - a->y);
    const float det = bx * cy - cx * by;
    *du = *dv = UV_START;
    if (det == 0.0f) {
        return;
    }
    const float bu = (float)(b->u - a->u), cu = (float)(c->u - a->u);
    const float bv = (float)(b->v - a->v), cv = (float)(c->v - a->v);
    // the plane's gradients through the three vertices
    const float inv = 1.0f / det;
    const float gux = (bu * cy - cu * by) * inv;
    const float guy = (cu * bx - bu * cx) * inv;
    const float gvx = (bv * cy - cv * by) * inv;
    const float gvy = (cv * bx - bv * cx) * inv;
    // where the centre samples, from the corner, in pixels
    const float ox = (float)(SUBPX / 2 - POLY_BIAS_X) / SUBPX;
    const float oy = (float)(SUBPX / 2 - POLY_BIAS_Y) / SUBPX;
    *du = (gux != 0 && guy != 0 ? UV_SLANTED : UV_START) - gux * ox - guy * oy;
    *dv = (gvx != 0 && gvy != 0 ? UV_SLANTED : UV_START) - gvx * ox - gvy * oy;
}

// The colour that modulates a texture. The PS1 cuts texel * colour / 128 down
// and the combiner rounds texel * colour / 255 and doubles it, which comes out
// one 5-bit step too bright for 13% of all pairs. One less makes that 5%. 128
// stays: it is what leaves a texture as it is, and it is exact.
// Texels of page_tex are widened with their top bits (31 is 255, not 248), so
// there it is 31/32 of the colour, which is exact for 128 too.
static inline u8 ModulateColor(u8 c, bool from_page) {
    return from_page ? (u8)(c * 31 >> 5) : c && c != 128 ? (u8)(c - 1) : c;
}

static int BlendOf(int abr) { return BLEND_HALF + (abr & 3); }

static bool DitherOn(void) {
    return env_dither && dither_mode != PSYZ_DITHER_OFF;
}

// Room in this frame's staging texture for n cells side by side, else submit
// the frame and start another.
static void AllocStage(int n, int* x, int* y) {
    if (stage_x + n > TC_VBLOCKS_X) {
        stage_x = 0;
        stage_y++;
    }
    if (stage_y == TC_VBLOCKS_Y) {
        fs.forced_flushes++;
        SyncGpu();
        BeginFrame();
    }
    *x = stage_x;
    *y = stage_y;
    stage_x += n;
}

// Room for EmitUpright.
#define UPRIGHT 12

// Two triangles for the upright rectangle with these corners: top left, top
// right, bottom left, bottom right. One that ends at VRAM's right edge gets its
// last column on its own, which stops just short of the edge but after the
// middle of the pixels: the console would drop it otherwise, see MAX_X.
static void EmitUpright(const PVert* q, u8 a) {
    static const u8 corners[6] = {0, 1, 2, 1, 3, 2};
    Vtx v[4];
    for (int i = 0; i < 4; i++) {
        v[i] = MakeVtx(&q[i], false, a);
    }
    if (v[1].x > MAX_X * SUBPX) {
        Vtx last[4] = {v[0], v[1], v[2], v[3]};
        for (int i = 0; i < 4; i++) {
            const int x = i & 1 ? (MAX_X + 1) * SUBPX - 1 : MAX_X * SUBPX;
            last[i].u += (float)(x - last[i].x) / SUBPX;
            last[i].x = (s16)x;
        }
        for (int i = 0; i < 6; i++) {
            varena[vused++] = last[corners[i]];
        }
        v[1] = last[0];
        v[3] = last[2];
    }
    if (v[0].x < v[1].x) {
        for (int i = 0; i < 6; i++) {
            varena[vused++] = v[corners[i]];
        }
    }
}

// Gets ready for EmitCopy from tex to a layer, or to VRAM with NULL: a copy,
// not a draw, so no draw area. masked: the mask settings apply.
static void BeginCopy(Layer* to, int tex, bool masked) {
    UseTarget(to);
    ApplyScissor(0, 0, VRAM_W - 1, VRAM_H - 1);
    DrawState s = {0};
    s.tex = (s8)tex;
    s.raw = true;
    s.pass = PASS_ALL;
    s.set_mask = masked && mask_set;
    s.check_mask = masked && mask_check;
    ApplyState(&s);
}

// A copy of [x0, x1) x [y0, y1) from the texture given to BeginCopy, whose
// texel for pixel (x, y) is (x + du, y + dv), to the target.
static void EmitCopy(int x0, int y0, int x1, int y1, int du, int dv) {
    PVert q[4];
    for (int i = 0; i < 4; i++) {
        q[i].x = i & 1 ? x1 : x0;
        q[i].y = i & 2 ? y1 : y0;
        q[i].u = q[i].x + du;
        q[i].v = q[i].y + dv;
        q[i].r = q[i].g = q[i].b = 0xFF;
    }
    EmitUpright(q, 0xFF);
}

// Copies columns x0 to x1 (inclusive) of the given pixel rows of n blocks side
// by side from the shadow to the render target.
static void UploadBlocks(int bx, int by, int n, int x0, int x1, unsigned rows) {
    int cx, cy;
    Reserve(TC_VBLOCK / 2 * UPRIGHT); // at most every other row starts a run
    AllocStage(n, &cx, &cy);
    for (int j = 0; j < TC_VBLOCK; j += 8) {
        if (!(rows >> j & 0xFF)) {
            continue;
        }
        const u16* src =
            &shadow[((by * TC_VBLOCK + j) * VRAM_W) + bx * TC_VBLOCK];
        u16* dst = (u16*)stage_tex.data +
                   Tc_TileAt((u32)cx * TC_VBLOCK, (u32)(cy * TC_VBLOCK + j),
                             VRAM_W, VRAM_H);
        for (int i = 0; i < n * TC_VBLOCK; i += 8, dst += 64) {
            Tc_TileFromPs1(dst, src + i, VRAM_W);
        }
    }
    BeginCopy(NULL, TEX_STAGE, false);
    while (rows) {
        const int first = __builtin_ctz(rows);
        const int end = first + __builtin_ctz(~(rows >> first));
        EmitCopy(x0, by * TC_VBLOCK + first, x1 + 1, by * TC_VBLOCK + end,
                 (cx - bx) * TC_VBLOCK, (cy - by) * TC_VBLOCK);
        rows &= ~0u << end;
    }
}

#define ALL_ROWS 0xFFFFu

// The rows of a block to copy to the render target when it is stale.
static unsigned StaleRows(int bx, int by) {
    return gpu_ahead[by] >> bx & 1 ? cpu_rows[by][bx] : ALL_ROWS;
}

// Brings the render target up to date with the shadow in every block of
// [x0, x1] x [y0, y1] (inclusive, inside VRAM), before the GPU uses them.
static void UploadStale(int x0, int y0, int x1, int y1) {
    const u64 columns = BlockColumns(x0, x1);
    for (int by = y0 / TC_VBLOCK; by <= y1 / TC_VBLOCK; by++) {
        u64 stale = cpu_ahead[by] & columns;
        cpu_ahead[by] &= ~stale;
        while (stale) {
            // neighbours with the same rows go together
            const int bx = __builtin_ctzll(stale);
            const unsigned rows = StaleRows(bx, by);
            int end = bx;
            while (end < TC_VBLOCKS_X && (stale >> end & 1) &&
                   StaleRows(end, by) == rows) {
                stale &= ~((u64)1 << end);
                cpu_rows[by][end++] = 0;
            }
            UploadBlocks(
                bx, by, end - bx, bx * TC_VBLOCK, end * TC_VBLOCK - 1, rows);
        }
    }
}

// Queues a copy of the w x h pixels at (sx, sy) of a render target's texture to
// (dx, dy) of a texture of the same size and format, or of the same one,
// between the draws before and after it. All multiples of 8. VRAM's render
// target is up to date there.
static void GpuCopy(const C3D_Tex* from, C3D_Tex* to, int sx, int sy, int dx,
                    int dy, int w, int h) {
    BeginFrame();
    if (copies == MAX_COPIES) {
        fs.forced_flushes++;
        SyncGpu();
        BeginFrame();
    }
    copies++;
    FlushBatch();
    // Both are tiled: strips of 8 rows, w / 8 tiles of 128 bytes to copy and
    // the rest to skip in each. The last rows of the image come first.
    const u32 strip = (u32)w / 8 * 128;
    const u32 dim =
        GX_BUFFER_DIM(strip >> 4, (from->width / 8 * 128 - strip) >> 4);
    const u16* src =
        (const u16*)from->data +
        Tc_TileAt((u32)sx, (u32)(sy + h - 8), from->width, from->height);
    u16* dst = (u16*)to->data +
               Tc_TileAt((u32)dx, (u32)(dy + h - 8), from->width, from->height);
    // Splits the frame's commands here, which also writes out what the GPU
    // still has of the render target in its cache. The copy would split them
    // too, but without flushing the CPU's cache, and EndFrame only flushes the
    // last part.
    FlushTextures();
    C3D_FrameSplit(GX_CMDLIST_FLUSH);
    C3D_SyncTextureCopy((ctru_u32*)src, dim, (ctru_u32*)dst, dim,
                        strip * (u32)h / 8, GX_TRANSFER_RAW_COPY(1));
    // bind the texture again: that drops what the GPU has cached of it
    state_valid = false;
}

// ===== wide frames: VRAM's side =====

static int WideLeft(const Area* f) { return (PSYZ_WIDE_W - f->w) / 2; }
static int WideTop(const Area* f) { return (PSYZ_WIDE_H - f->h) / 2; }

// The part of a rectangle of VRAM, [x0, x1) x [y0, y1), that is in a frame,
// where its picture has it. extend: what ends at the frame's edge goes on to
// the picture's. Returns false when there is none.
static bool ToWide(
    const Area* f, int* x0, int* y0, int* x1, int* y1, bool extend) {
    const bool left = *x0 <= f->x, right = *x1 >= f->x + f->w;
    const bool top = *y0 <= f->y, bottom = *y1 >= f->y + f->h;
    *x0 = (left ? 0 : *x0 - f->x) + WideLeft(f);
    *y0 = (top ? 0 : *y0 - f->y) + WideTop(f);
    *x1 = (right ? f->w : *x1 - f->x) + WideLeft(f);
    *y1 = (bottom ? f->h : *y1 - f->y) + WideTop(f);
    if (*x0 >= *x1 || *y0 >= *y1) {
        return false;
    }
    if (extend) {
        *x0 = left ? 0 : *x0;
        *y0 = top ? 0 : *y0;
        *x1 = right ? PSYZ_WIDE_W : *x1;
        *y1 = bottom ? PSYZ_WIDE_H : *y1;
    }
    return true;
}

// Bits of the blocks that hold columns x0 to x1 (inclusive) of a picture.
static u32 WideColumns(int x0, int x1) {
    const int bx0 = x0 / TC_VBLOCK, bx1 = x1 / TC_VBLOCK;
    return (~0u >> (31 - (bx1 - bx0))) << bx0;
}

// The GPU is about to change [x0, x1] x [y0, y1] (inclusive) of a wide frame's
// picture. in_vram: VRAM has the same pixels.
static void NoteWide(int index, int x0, int y0, int x1, int y1, bool in_vram) {
    Wide* to = &wide[index];
    const int left = WideLeft(&to->frame), top = WideTop(&to->frame);
    if (wide_copy_of == index) {
        const u32 columns = WideColumns(x0, x1);
        for (int by = y0 / TC_VBLOCK; by <= y1 / TC_VBLOCK; by++) {
            wide_copied[by] &= ~columns;
        }
    }
    x0 = MAX(x0 - left, 0);
    y0 = MAX(y0 - top, 0);
    x1 = MIN(x1 - left, to->frame.w - 1);
    y1 = MIN(y1 - top, to->frame.h - 1);
    if (in_vram || x0 > x1 || y0 > y1) {
        return;
    }
    const u32 columns = WideColumns(x0, x1);
    for (int by = y0 / TC_VBLOCK; by <= y1 / TC_VBLOCK; by++) {
        to->ahead[by] |= columns;
    }
    to->any_ahead = true;
}

static void NoteWideDraw(int index, int x0, int y0, int x1, int y1) {
    NoteWide(index, x0, y0, x1, y1, false);
}

// Brings VRAM up to date with the wide frames between these pixels (inclusive,
// inside VRAM): the blocks around them that were drawn since.
static void SyncWide(int x0, int y0, int x1, int y1) {
    for (int i = 0; n_wide && i < PSYZ_WIDE_FRAMES; i++) {
        Wide* from = &wide[i];
        const Area f = from->frame;
        const int ax0 = MAX(x0 - f.x, 0), ax1 = MIN(x1 - f.x, f.w - 1);
        const int ay0 = MAX(y0 - f.y, 0), ay1 = MIN(y1 - f.y, f.h - 1);
        if (!from->any_ahead || ax0 > ax1 || ay0 > ay1) {
            continue;
        }
        const u32 columns = WideColumns(ax0, ax1);
        for (int by = ay0 / TC_VBLOCK; by <= ay1 / TC_VBLOCK; by++) {
            while (from->ahead[by] & columns) {
                // a run of them, and as many rows as have all of it
                const u32 left = from->ahead[by] & columns;
                const int bx0 = __builtin_ctz(left);
                const int n = __builtin_ctz(~(left >> bx0));
                const u32 taken =
                    WideColumns(bx0 * TC_VBLOCK, (bx0 + n) * TC_VBLOCK - 1);
                int end = by;
                while (end <= ay1 / TC_VBLOCK &&
                       (from->ahead[end] & taken) == taken) {
                    from->ahead[end++] &= ~taken;
                }
                const int vx0 = f.x + bx0 * TC_VBLOCK;
                const int vx1 = f.x + MIN((bx0 + n) * TC_VBLOCK, f.w);
                const int vy0 = f.y + by * TC_VBLOCK;
                const int vy1 = f.y + MIN(end * TC_VBLOCK, f.h);
                UploadStale(vx0, vy0, vx1 - 1, vy1 - 1);
                Reserve(UPRIGHT);
                BeginCopy(NULL, TEX_WIDE - i, false);
                EmitCopy(
                    vx0, vy0, vx1, vy1, WideLeft(&f) - f.x, WideTop(&f) - f.y);
                NoteGpuBlocks(vx0, vy0, vx1 - 1, vy1 - 1);
            }
        }
        u32 any = 0;
        for (int by = 0; by < LEN(from->ahead); by++) {
            any |= from->ahead[by];
        }
        from->any_ahead = any != 0;
    }
}

// A transfer has written the rectangle of VRAM: the wide frames get it too.
static void WideTakeRect(int x, int y, int w, int h) {
    for (int i = 0; n_wide && i < PSYZ_WIDE_FRAMES; i++) {
        const Area* f = &wide[i].frame;
        int x0 = x, y0 = y, x1 = x + w, y1 = y + h;
        if (!f->w || !ToWide(f, &x0, &y0, &x1, &y1, false)) {
            continue;
        }
        const int dx = f->x - WideLeft(f), dy = f->y - WideTop(f);
        UploadStale(x0 + dx, y0 + dy, x1 + dx - 1, y1 + dy - 1);
        Reserve(UPRIGHT);
        BeginCopy(&wide[i].layer, TEX_VRAM, false);
        EmitCopy(x0, y0, x1, y1, dx, dy);
        NoteWide(i, x0, y0, x1 - 1, y1 - 1, true);
    }
}

// Moves a rectangle from a wide frame to the same place in another, with what
// the picture has beyond the edges that it touches. Returns false when it is
// something else.
static bool WideMoveRect(int sx, int sy, int dx, int dy, int w, int h) {
    for (int i = 0; i < PSYZ_WIDE_FRAMES * PSYZ_WIDE_FRAMES; i++) {
        const int from = i % PSYZ_WIDE_FRAMES, to = i / PSYZ_WIDE_FRAMES;
        const Area *a = &wide[from].frame, *b = &wide[to].frame;
        int x0 = sx, y0 = sy, x1 = sx + w, y1 = sy + h;
        if (from == to || !a->w || a->w != b->w || a->h != b->h ||
            sx - a->x != dx - b->x || sy - a->y != dy - b->y || sx < a->x ||
            sy < a->y || x1 > a->x + a->w || sy >= a->y + a->h) {
            continue;
        }
        if (y1 > a->y + a->h) {
            // games copy a few lines more than they show
            const int more = y1 - (a->y + a->h);
            RECT below = {(short)sx, (short)(y1 - more), (short)w, (short)more};
            Draw_MoveImage(&below, (unsigned)dx, (unsigned)(dy + h - more));
        }
        ToWide(a, &x0, &y0, &x1, &y1, true);
        Reserve(UPRIGHT);
        BeginCopy(&wide[to].layer, TEX_WIDE - from, true);
        EmitCopy(x0, y0, x1, y1, 0, 0);
        NoteWideDraw(to, x0, y0, x1 - 1, y1 - 1);
        return true;
    }
    return false;
}

// What a primitive is, apart from its vertices.
typedef struct {
    bool textured, raw, semi, dither;
    u16 tpage, clut;
    // pixels it may touch and texels it samples, inclusive; the texels are
    // inside the page
    int x0, y0, x1, y1;
    int u0, v0, u1, v1;
    // set by BeginPrim: it samples page_tex, where its page starts at
    // (page_x, page_y)
    bool from_page;
    int page_x, page_y;
} Prim;

// The texture cache only hears of what VRAM gets: brings that up to date where
// the primitive's texels and its CLUT are, should they be in a wide frame.
static void SyncTexture(const Prim* m) {
    const int depth = m->tpage >> 7 & 3; // 4, 8 or 15 bits
    const int less = depth == 0 ? 2 : depth == 1 ? 1 : 0;
    const int x = (m->tpage & 15) * 64, y = (m->tpage >> 4 & 1) * 256;
    if (twin) {
        SyncWide(x, y, x + (256 >> less) - 1, y + 255);
    } else {
        SyncWide(
            x + (m->u0 >> less), y + m->v0, x + (m->u1 >> less), y + m->v1);
    }
    if (depth < 2) {
        const int cx = (m->clut & 0x3F) * 16, cy = m->clut >> 6 & 511;
        SyncWide(cx, cy, cx + (depth ? 255 : 15), cy);
    }
}

// Whether the primitive samples a 15-bit page that the GPU drew into. If it
// does, page_tex gets the pixels.
static bool PreparePage(Prim* m) {
    if (!(m->tpage & 0x100) || twin || mask_check) {
        return false;
    }
    m->page_x = (m->tpage & 15) * 64;
    m->page_y = (m->tpage >> 4 & 1) * 256;
    const int x0 = m->page_x + m->u0, x1 = m->page_x + m->u1;
    const int y0 = m->page_y + m->v0, y1 = m->page_y + m->v1;
    if (x1 >= VRAM_W || !RectDirty(x0, y0, x1 - x0 + 1, y1 - y0 + 1)) {
        return false;
    }
    const u64 columns = BlockColumns(x0, x1);
    u64 missing = 0;
    for (int by = y0 / TC_VBLOCK; by <= y1 / TC_VBLOCK; by++) {
        missing |= columns & ~page_ready[by];
    }
    if (!missing) {
        return true;
    }
    // The other primitives that sample this page will want the rest of it:
    // copy the box around everything the GPU drew there and this one needs.
    const u64 page = BlockColumns(m->page_x, MIN(m->page_x + 256, VRAM_W) - 1);
    int by0 = y0 / TC_VBLOCK, by1 = y1 / TC_VBLOCK;
    u64 box = columns, beside = 0;
    for (int by = m->page_y / TC_VBLOCK; by < (m->page_y + 256) / TC_VBLOCK;
         by++) {
        const u64 drawn = page & gpu_ahead[by] & ~page_ready[by];
        if (drawn) {
            box |= drawn;
            by0 = MIN(by0, by);
            by1 = MAX(by1, by);
        }
        beside |= gpu_ahead[by] & ~page_ready[by];
    }
    // A picture is wider than a page, and is often drawn in strips with a page
    // each: what lies beside goes along, but not from another picture to the
    // one being drawn.
    int ax0 = 0, ay0 = m->page_y, ax1 = VRAM_W - 1, ay1 = m->page_y + 255;
    if (!aim.layer && ClipToArea(&ax0, &ay0, &ax1, &ay1) &&
        !(BlockColumns(ax0, ax1) & columns)) {
        beside &= ~BlockColumns(ax0, ax1);
    }
    for (u64 more = beside; more; box |= more) {
        more = (box << 1 | box >> 1) & beside & ~box;
    }
    const int px0 = Tc_LowBit(box) * TC_VBLOCK;
    const int px1 = (Tc_HighBit(box) + 1) * TC_VBLOCK;
    const int py0 = by0 * TC_VBLOCK, py1 = (by1 + 1) * TC_VBLOCK;
    UploadStale(px0, py0, px1 - 1, py1 - 1);
    GpuCopy(&vram_tex, &page_tex, px0, py0, px0, py0, px1 - px0, py1 - py0);
    for (int by = by0; by <= by1; by++) {
        page_ready[by] |= BlockColumns(px0, px1 - 1);
    }
    return true;
}

// Gets everything ready for up to 6 vertices of the primitive: room, its
// texture, and the VRAM blocks it draws over. Returns the number of passes it
// needs, 0 when nothing of it is drawn.
static int BeginPrim(Prim* m, DrawState passes[2]) {
    int x0 = m->x0, y0 = m->y0, x1 = m->x1, y1 = m->y1;
    if (!ClipToArea(&x0, &y0, &x1, &y1)) {
        return 0;
    }
    if (!aim.layer) {
        UploadStale(x0, y0, x1, y1);
    }
    if (n_wide && m->textured) {
        SyncTexture(m);
    }
    DrawState s = {0};
    s.tex = TEX_NONE;
    s.blend = m->semi ? (u8)BlendOf(m->tpage >> 5) : BLEND_NONE;
    s.pass = PASS_ALL;
    s.raw = m->raw;
    s.dither = m->dither;
    s.set_mask = mask_set;
    s.check_mask = mask_check;
    int n = 1;
    // Room first: a flush after FindTexture would start a frame in which the
    // slot is not marked as sampled, and could be given away. Flushes inside
    // FindTexture leave a new frame with plenty of room.
    m->from_page = m->textured && PreparePage(m);
    Reserve(6 * 2 * 2); // what CutRight makes of them is twice as many
    if (m->from_page) {
        // both classes, whatever is there: the CPU doesn't know the texels
        s.tex = TEX_PAGE;
        passes[1] = s;
        passes[1].pass = PASS_STP;
        n = 2;
        s.pass = PASS_NOSTP;
        s.blend = BLEND_NONE;
    } else if (m->textured) {
        unsigned classes;
        const int slot = FindTexture(
            m->tpage, m->clut, m->u0, m->v0, m->u1, m->v1, &classes);
        if (slot == TC_NO_SLOT || !classes) {
            return 0; // no classes: every texel is transparent
        }
        const int place = tc.slots[slot].place;
        s.tex = (s8)(place / TC_PLACES_PER_TEXTURE);
        m->page_x = place % PAGES_ACROSS * TC_PAGE_SIZE;
        m->page_y = place % TC_PLACES_PER_TEXTURE / PAGES_ACROSS * TC_PAGE_SIZE;
        if (!m->semi) {
            s.pass = PASS_OPAQUE;
        } else if (classes == TC_HAS_STP) {
            s.pass = PASS_STP;
        } else {
            // its texels without the STP bit are opaque, and the others
            // blend: one pass for each class present
            if (classes & TC_HAS_STP) {
                passes[1] = s;
                passes[1].pass = PASS_STP;
                n = 2;
            }
            s.pass = PASS_NOSTP;
            s.blend = BLEND_NONE;
        }
    }
    passes[0] = s;
    UseTarget(aim.layer);
    ApplyScissor(aim.x0, aim.y0, aim.x1, aim.y1);
    if (!aim.layer) {
        NoteGpuBlocks(x0, y0, x1, y1);
    } else if (aim.wide >= 0) {
        NoteWideDraw(aim.wide, x0, y0, x1, y1);
    }
    return n;
}

// Whether an edge of triangle a has all of b on its other side, or on the edge
// itself: then no pixel is in both. The GPU gives a pixel whose centre an edge
// passes through to one side of it only.
static bool EdgeSeparates(const Vtx* a, const Vtx* b) {
    for (int i = 0; i < 3; i++) {
        const Vtx *p = &a[i], *q = &a[(i + 1) % 3], *in = &a[(i + 2) % 3];
        const s64 dx = q->x - p->x, dy = q->y - p->y;
#define SIDE(v) (dx * ((v)->y - p->y) - dy * ((v)->x - p->x))
        const s64 inside = SIDE(in);
        if (inside == 0) {
            return true; // a line: it has no pixels
        }
        if (inside > 0
                ? SIDE(&b[0]) <= 0 && SIDE(&b[1]) <= 0 && SIDE(&b[2]) <= 0
                : SIDE(&b[0]) >= 0 && SIDE(&b[1]) >= 0 && SIDE(&b[2]) >= 0) {
            return true;
        }
#undef SIDE
    }
    return false;
}

static inline bool Apart(const Box* a, const Box* b) {
    return a->x1 <= b->x0 || b->x1 <= a->x0 || a->y1 <= b->y0 || b->y1 <= a->y0;
}

static Box BoxOf(const Vtx* v, int count) {
    Box b = {v[0].x, v[0].y, v[0].x, v[0].y};
    for (int i = 1; i < count; i++) {
        b.x0 = MIN(b.x0, v[i].x);
        b.y0 = MIN(b.y0, v[i].y);
        b.x1 = MAX(b.x1, v[i].x);
        b.y1 = MAX(b.y1, v[i].y);
    }
    return b;
}

// Whether the primitive may cover pixels of a waiting one.
static bool OverWaiting(const Vtx* v, int count) {
    const Box box = BoxOf(v, count);
    const Vtx* w = waiting.vtx;
    if (Apart(&box, &waiting.all)) {
        return false;
    }
    for (int i = 0; i < waiting.prims; w += waiting.count[i++]) {
        if (Apart(&box, &waiting.box[i])) {
            continue;
        }
        for (int j = 0; j < waiting.count[i]; j += 3) {
            for (int k = 0; k < count; k += 3) {
                if (!EdgeSeparates(&v[k], &w[j]) &&
                    !EdgeSeparates(&w[j], &v[k])) {
                    return true;
                }
            }
        }
    }
    return false;
}

static void AddWaiting(const Vtx* v, int count) {
    const Box box = BoxOf(v, count);
    Box* all = &waiting.all;
    if (!waiting.prims) {
        *all = box;
    }
    all->x0 = MIN(all->x0, box.x0);
    all->y0 = MIN(all->y0, box.y0);
    all->x1 = MAX(all->x1, box.x1);
    all->y1 = MAX(all->y1, box.y1);
    waiting.box[waiting.prims] = box;
    waiting.count[waiting.prims++] = (u8)count;
    memcpy(&waiting.vtx[waiting.vertices], v, (size_t)count * sizeof(Vtx));
    waiting.vertices += count;
}

static void AddOpen(const Vtx* v, int count) {
    memcpy(&varena[vused], v, (size_t)count * sizeof(Vtx));
    vused += count;
}

// Whether a primitive for the open batch, or the waiting one, is one too many
// in a row.
static bool TooManyInARow(bool to_open) {
    waiting.in_a_row = waiting.to_open == to_open ? waiting.in_a_row + 1 : 1;
    waiting.to_open = to_open;
    return waiting.in_a_row > MAX_IN_A_ROW;
}

// Adds a primitive's triangles to the open batch or to the waiting one.
static void AddPrimitive(const DrawState* s, const Vtx* v, int count) {
    if (!waiting.prims) {
        if (vused == batch_first) {
            ApplyState(s);
        } else if (!SameState(s, &cur_state)) {
            waiting.state = *s;
            waiting.in_a_row = 1;
            waiting.to_open = false;
            AddWaiting(v, count);
            return;
        }
        AddOpen(v, count);
        return;
    }
    if (SameState(s, &cur_state)) {
        if (!TooManyInARow(true) && !OverWaiting(v, count)) {
            AddOpen(v, count);
            return;
        }
    } else if (SameState(s, &waiting.state)) {
        if (!TooManyInARow(false) && waiting.prims < MAX_WAITING) {
            AddWaiting(v, count);
            return;
        }
    }
    OpenWaiting();
    AddPrimitive(s, v, count);
}

static __attribute__((noinline)) void AddPasses(
    const DrawState* passes, int n, int count) {
    // what was added before may need their place
    Vtx v[6];
    memcpy(v, &varena[vused], (size_t)count * sizeof(Vtx));
    for (int i = 0; i < n; i++) {
        AddPrimitive(&passes[i], v, count);
    }
}

// Draws the count vertices already written at varena[vused] in every pass.
static inline void EndPrim(const DrawState* passes, int n, int count) {
    // nearly all of them go on with the open batch
    if (n == 1 && !waiting.prims && vused > batch_first &&
        SameState(&passes[0], &cur_state)) {
        vused += count;
    } else {
        AddPasses(passes, n, count);
    }
}

// Cuts the count vertices of whole triangles at varena[vused] there, when one
// goes further, and draws them.
static void EndPolygon(const DrawState* passes, int n, int count) {
    Vtx in[6];
    int at = 0;
    while (at < count && varena[vused + at].x <= MAX_X * SUBPX) {
        at++;
    }
    if (at == count) {
        EndPrim(passes, n, count);
        return;
    }
    memcpy(in, &varena[vused], (size_t)count * sizeof(Vtx));
    for (int t = 0; t < count; t += 3) {
        Vtx cut[4];
        int left = 0;
        for (int i = 0; i < 3; i++) {
            const Vtx *a = &in[t + i], *b = &in[t + (i + 1) % 3];
            const bool a_in = a->x <= MAX_X * SUBPX,
                       b_in = b->x <= MAX_X * SUBPX;
            if (a_in) {
                cut[left++] = *a;
            }
            if (a_in != b_in) {
                const float f =
                    (float)(MAX_X * SUBPX - a->x) / (float)(b->x - a->x);
                Vtx* c = &cut[left++];
                *c = *a;
                c->x = MAX_X * SUBPX;
#define BETWEEN(m, half) ((float)a->m + ((float)b->m - (float)a->m) * f + half)
                c->y = (s16)floorf(BETWEEN(y, 0.5f));
                c->u = BETWEEN(u, 0);
                c->v = BETWEEN(v, 0);
                c->r = (u8)BETWEEN(r, 0.5f);
                c->g = (u8)BETWEEN(g, 0.5f);
                c->b = (u8)BETWEEN(b, 0.5f);
#undef BETWEEN
            }
        }
        for (int i = 2; i < left; i++) {
            varena[vused] = cut[0];
            varena[vused + 1] = cut[i - 1];
            varena[vused + 2] = cut[i];
            EndPrim(passes, n, 3);
        }
    }
}

// Whether the four vertices are an upright rectangle that shows a texel for
// each pixel. The texels of its right and bottom edges are not sampled then.
static bool IsPlainCopy(const PVert* p) {
    const int w = p[1].x - p[0].x, h = p[2].y - p[0].y;
    return w > 0 && h > 0 && p[2].x == p[0].x && p[3].x == p[1].x &&
           p[1].y == p[0].y && p[3].y == p[2].y && p[1].u - p[0].u == w &&
           p[2].v - p[0].v == h && p[2].u == p[0].u && p[3].u == p[1].u &&
           p[1].v == p[0].v && p[3].v == p[2].v;
}

// Emits triangles (a, b, c) for n vertices of p (3 or 4). The vertices are
// clipped to s16 range by the caller. poly: fill as a polygon (see SUBPX), else
// sample at pixel centres (lines).
static void EmitPolygon(PVert* p, int n, bool poly, bool textured, bool raw,
                        bool semi, bool dither, u16 tpage, u16 clut) {
    Prim m = {textured, raw,    semi,   dither, tpage,  clut,   p[0].x,
              p[0].y,   p[0].x, p[0].y, p[0].u, p[0].v, p[0].u, p[0].v};
    for (int i = 1; i < n; i++) {
        // whole pixels the vertices span
        m.x0 = MIN(m.x0, p[i].x);
        m.x1 = MAX(m.x1, p[i].x);
        m.y0 = MIN(m.y0, p[i].y);
        m.y1 = MAX(m.y1, p[i].y);
        m.u0 = MIN(m.u0, p[i].u);
        m.u1 = MAX(m.u1, p[i].u);
        m.v0 = MIN(m.v0, p[i].v);
        m.v1 = MAX(m.v1, p[i].v);
    }
    if (textured && n == 4 && IsPlainCopy(p)) {
        m.u1--;
        m.v1--;
    }
    DrawState passes[2];
    const int n_passes = BeginPrim(&m, passes);
    if (!n_passes) {
        return;
    }
    float du = 0, dv = 0;
    if (textured) {
        for (int i = 0; i < n && !raw; i++) {
            p[i].r = ModulateColor(p[i].r, m.from_page);
            p[i].g = ModulateColor(p[i].g, m.from_page);
            p[i].b = ModulateColor(p[i].b, m.from_page);
        }
        for (int i = 0; i < n; i++) {
            p[i].u += m.page_x;
            p[i].v += m.page_y;
        }
        UvShift(&p[0], &p[1], &p[2], &du, &dv);
    }
    const u8 alpha = TC_ALPHA_OPAQUE;
    Vtx* out = &varena[vused];
    out[0] = MakeVtxUv(&p[0], poly, alpha, du, dv);
    out[1] = MakeVtxUv(&p[1], poly, alpha, du, dv);
    out[2] = MakeVtxUv(&p[2], poly, alpha, du, dv);
    if (n == 4) {
        if (textured) {
            UvShift(&p[1], &p[3], &p[2], &du, &dv);
        }
        out[3] = MakeVtxUv(&p[1], poly, alpha, du, dv);
        out[4] = MakeVtxUv(&p[3], poly, alpha, du, dv);
        out[5] = MakeVtxUv(&p[2], poly, alpha, du, dv);
    }
    EndPolygon(passes, n_passes, n == 4 ? 6 : 3);
}

// The CPU wrote the rectangle to the shadow.
static void NoteCpuWrite(int x, int y, int w, int h);

// At most this many pixels are drawn by the CPU: 16 rows of CLUTs.
#define MAX_CPU_PIXELS (256 * 16)

// Draws a rectangle of one colour on the shadow and not on the GPU, when it
// lies over what textures are decoded from and the shadow has all of it. Games
// tint their CLUTs that way, and if the GPU did it, a readback would follow.
// Returns false when it is one for the GPU.
static bool DrawOnShadow(const PVert* o, int w, int h, bool semi) {
    int x0 = o->x, y0 = o->y, x1 = o->x + w - 1, y1 = o->y + h - 1;
    if (w * h > MAX_CPU_PIXELS || mask_check || aim.layer ||
        !ClipToArea(&x0, &y0, &x1, &y1)) {
        return false;
    }
    const u64 columns = BlockColumns(x0, x1);
    u64 sources = 0;
    for (int by = y0 / TC_VBLOCK; by <= y1 / TC_VBLOCK; by++) {
        if (gpu_ahead[by] & columns) {
            return false;
        }
        sources |= tc.source[by] & columns;
    }
    if (!sources) {
        return false;
    }
    const TcRect rect = {x0, y0, x1 - x0 + 1, y1 - y0 + 1};
    const int color = o->r >> 3 | o->g >> 3 << 5 | o->b >> 3 << 10;
    Tc_BlendRect(shadow, &rect, (u16)(color | (mask_set ? 0x8000 : 0)),
                 semi ? cur_tpage >> 5 & 3 : -1);
    NoteCpuWrite(rect.x, rect.y, rect.w, rect.h);
    return true;
}

static PVert VertexXY(u32 word, u32 color) {
    PVert v;
    v.x = Sign11((int)word) + aim.off_x;
    v.y = Sign11((int)(word >> 16)) + aim.off_y;
    v.u = v.v = 0;
    v.r = (u8)color;
    v.g = (u8)(color >> 8);
    v.b = (u8)(color >> 16);
    return v;
}

static bool TooLarge(const PVert* p) {
    return Psyz_TriangleTooLarge(
        p[0].x, p[0].y, p[1].x, p[1].y, p[2].x, p[2].y);
}

static int PushPolygon(u_long* words, int max_len, int code) {
    const bool textured = (code & TEXTURED) != 0;
    const bool gouraud = (code & GOURAUD) != 0;
    const bool semi = (code & SEMITRANSP) != 0;
    const bool raw = textured && (code & 1);
    int count = (code & EXTRA_VERTEX) ? 4 : 3;
    const int required = 1 + count * (1 + textured) + (count - 1) * gouraud;
    if (max_len < required) {
        return max_len;
    }
    PVert v[4];
    u16 clut = 0, tpage = cur_tpage;
    u32 color = (u32)words[0];
    int at = 1;
    for (int i = 0; i < count; i++) {
        v[i] = VertexXY((u32)words[at++], color);
        if (textured) {
            u32 uv = (u32)words[at++];
            v[i].u = (int)(uv & 0xff);
            v[i].v = (int)((uv >> 8) & 0xff);
            if (i == 0) {
                clut = (u16)(uv >> 16);
            } else if (i == 1) {
                tpage = (u16)(uv >> 16);
            }
        }
        if (gouraud && i + 1 < count) {
            color = (u32)words[at++];
        }
    }
    if (!gouraud) {
        for (int i = 1; i < count; i++) {
            v[i].r = v[0].r;
            v[i].g = v[0].g;
            v[i].b = v[0].b;
        }
    }
    // a quad's other triangle has its last three vertices
    const bool first = !TooLarge(v), other = count == 4 && !TooLarge(&v[1]);
    if (!first && !other) {
        return at;
    }
    if (count == 4 && !(first && other)) {
        count = 3;
        if (other) {
            memmove(&v[0], &v[1], 3 * sizeof(v[0]));
        }
    }
    if (count == 4 && !textured && !gouraud && v[0].x == v[2].x &&
        v[1].x == v[3].x && v[0].y == v[1].y && v[2].y == v[3].y &&
        v[0].x < v[1].x && v[0].y < v[2].y &&
        DrawOnShadow(&v[0], v[1].x - v[0].x, v[2].y - v[0].y, semi)) {
        return at;
    }
    // dithering applies to shaded and to modulated textured polygons
    bool dither = DitherOn() && (textured ? !raw : gouraud);
    EmitPolygon(v, count, true, textured, raw, semi, dither,
                textured ? tpage : cur_tpage, clut);
    return at;
}

// A line as the parallelogram the software rasterizer fills (DrawLine).
static void EmitLine(PVert a, PVert b, bool semi) {
    int dx = abs(b.x - a.x), dy = abs(b.y - a.y);
    if (dx > 1023 || dy > 511) {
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
    PVert q[4] = {a, b, a, b};
    if (!dx && !dy) {
        // one pixel
        q[1].x = a.x + 1;
        q[2].y = a.y + 1;
        q[3].x = a.x + 1;
        q[3].y = a.y + 1;
        q[1].r = q[3].r = a.r;
        q[1].g = q[3].g = a.g;
        q[1].b = q[3].b = a.b;
        EmitPolygon(q, 4, true, false, false, semi, false, cur_tpage, 0);
        return;
    }
    // q0 = a, q1 = b + e, q2 = a + o, q3 = b + e + o: triangles (0,1,2) and
    // (1,3,2) as for a quad
    q[1].x += ex;
    q[1].y += ey;
    q[2].x += ox;
    q[2].y += oy;
    q[3].x += ex + ox;
    q[3].y += ey + oy;
    EmitPolygon(q, 4, false, false, false, semi, DitherOn(), cur_tpage, 0);
}

static int PushLine(u_long* words, int max_len, int code) {
    const bool gouraud = (code & GOURAUD) != 0;
    const bool semi = (code & SEMITRANSP) != 0;
    int points = ((code >> 2) & 3) + 1;
    const bool padding = points != 1;
    if (points == 1) {
        points = 2;
    }
    const int required = 1 + points + (points - 1) * gouraud + padding;
    if (max_len < required) {
        return max_len;
    }
    u32 color = (u32)words[0];
    int at = 1;
    PVert prev = {0};
    for (int i = 0; i < points; i++) {
        PVert cur = VertexXY((u32)words[at++], color);
        if (i) {
            EmitLine(prev, cur, semi);
        }
        prev = cur;
        if (gouraud && i + 1 < points) {
            color = (u32)words[at++];
        }
    }
    if (padding) {
        at++;
    }
    return at;
}

static void EmitRect(
    PVert o, int w, int h, bool textured, bool raw, bool semi, u16 clut) {
    // sprites are not dithered (sdl3_software.c's RasterSprite)
    Prim m = {textured, raw, semi,        false,       cur_tpage,
              clut,     o.x, o.y,         o.x + w - 1, o.y + h - 1,
              o.u,      o.v, o.u + w - 1, o.v + h - 1};
    DrawState passes[2];
    const int n_passes = BeginPrim(&m, passes);
    if (!n_passes) {
        return;
    }
    if (textured && !raw) {
        o.r = ModulateColor(o.r, m.from_page);
        o.g = ModulateColor(o.g, m.from_page);
        o.b = ModulateColor(o.b, m.from_page);
    }
    if (textured) {
        o.u += m.page_x;
        o.v += m.page_y;
    }
    // what UvShift gives for one texel a pixel
    const float du = UV_START - (float)(SUBPX / 2 - POLY_BIAS_X) / SUBPX;
    const float dv = UV_START - (float)(SUBPX / 2 - POLY_BIAS_Y) / SUBPX;
    const Vtx a = MakeVtxUv(&o, true, TC_ALPHA_OPAQUE, du, dv);
    Vtx b = a, c = a, d;
    b.x = (s16)MIN(a.x + w * SUBPX, 32767);
    b.u = a.u + (float)w;
    c.y = (s16)MIN(a.y + h * SUBPX, 32767);
    c.v = a.v + (float)h;
    d = b;
    d.y = c.y;
    d.v = c.v;
    Vtx* out = &varena[vused];
    out[0] = a;
    out[1] = out[3] = b;
    out[2] = out[5] = c;
    out[4] = d;
    EndPolygon(passes, n_passes, 6);
}

static int PushRect(u_long* words, int max_len, int code) {
    const bool textured = (code & TEXTURED) != 0;
    const bool semi = (code & SEMITRANSP) != 0;
    const bool raw = textured && (code & 1);
    const int required = 2 + textured + ((code & 0x18) == 0);
    if (max_len < required) {
        return max_len;
    }
    int at = 1;
    PVert o = VertexXY((u32)words[at++], (u32)words[0]);
    u16 clut = 0;
    if (textured) {
        u32 uv = (u32)words[at++];
        o.u = (int)(uv & 0xff);
        o.v = (int)((uv >> 8) & 0xff);
        clut = (u16)(uv >> 16);
    }
    int w, h;
    switch (code & 0x18) {
    case 0x00:
        w = (int)(words[at] & 0x3ff);
        h = (int)((words[at++] >> 16) & 0x1ff);
        break;
    case 0x08:
        w = h = 1;
        break;
    case 0x10:
        w = h = 8;
        break;
    default:
        w = h = 16;
        break;
    }
    if (w <= 0 || h <= 0) {
        return at;
    }
    if (!textured && DrawOnShadow(&o, w, h, semi)) {
        return at;
    }
    if (!textured) {
        EmitRect(o, w, h, false, raw, semi, clut);
        return at;
    }
    // What is past the page's last row or column comes from its first ones, but
    // in the texture another page follows.
    for (int y = 0, v = o.v; y < h; v = 0) {
        const int rows = MIN(h - y, TC_PAGE_SIZE - v);
        for (int x = 0, u = o.u; x < w; u = 0) {
            const int columns = MIN(w - x, TC_PAGE_SIZE - u);
            PVert part = o;
            part.x += x;
            part.y += y;
            part.u = u;
            part.v = v;
            EmitRect(part, columns, rows, true, raw, semi, clut);
            x += columns;
        }
        y += rows;
    }
    return at;
}

// How many words the primitive has.
static int PrimWords(int code, int max_len) {
    const bool textured = (code & TEXTURED) != 0;
    const bool gouraud = (code & GOURAUD) != 0;
    int words;
    if ((code & 0x60) == 0x60) {
        words = 2 + textured + ((code & 0x18) == 0);
    } else if ((code & 0x60) == 0x40) {
        const int points = MAX((code >> 2 & 3) + 1, 2);
        words = 1 + points + (points - 1) * gouraud + ((code & 0xC) != 0);
    } else {
        const int points = code & EXTRA_VERTEX ? 4 : 3;
        words = 1 + points * (1 + textured) + (points - 1) * gouraud;
    }
    return MIN(words, max_len);
}

// Room for n more words in the list, or false.
static bool GrowList(Layer* l, int n) {
    if (l->used + n <= l->room) {
        return true;
    }
    const int room = l->room ? l->room * 2 : LAYER_LIST_FIRST;
    u32* list =
        room <= LAYER_LIST_MAX ? realloc(l->list, (size_t)room * 4) : NULL;
    if (!list) {
        LOG_ONCE("no memory for all of a layer's primitives");
        return false;
    }
    l->list = list;
    l->room = room;
    return true;
}

#define STATE_WORDS LEN(taking.state)
#define PACK_XY(x, y) (((u32)(x) & 0xFFFF) | (u32)(y) << 16)

// Keeps the primitive for the layer. In front of it goes the state it is drawn
// with, when that has changed: a word 0, which is no primitive, and then it.
// The draw area moves with the drawing offset, which a layer doesn't have.
static int TakePrim(const u_long* packet, int max_len, int code) {
    Layer* l = taking.layer;
    const int n = PrimWords(code, max_len);
    const u32 state[STATE_WORDS] = {cur_tpage | (u32)env_dither << 16, twin,
                                    PACK_XY(area_x0 - off_x, area_y0 - off_y),
                                    PACK_XY(area_x1 - off_x, area_y1 - off_y)};
    if (!GrowList(l, 1 + (int)STATE_WORDS + n)) {
        return n;
    }
    if (!l->used || memcmp(state, taking.state, sizeof(state))) {
        l->list[l->used++] = 0;
        memcpy(&l->list[l->used], state, sizeof(state));
        memcpy(taking.state, state, sizeof(state));
        l->used += STATE_WORDS;
    }
    memcpy(&l->list[l->used], packet, (size_t)n * sizeof(u32));
    l->used += n;
    return n;
}

// The wide frame that the draw area is in, or -1.
static int WideOfArea(void) {
    for (int i = PSYZ_WIDE_FRAMES - 1; n_wide && i >= 0; i--) {
        const Area* at = &wide[i].frame;
        if (at->w && area_x0 >= at->x && area_y0 >= at->y &&
            area_x1 < at->x + at->w && area_y0 < at->y + at->h) {
            return i;
        }
    }
    return -1;
}

// Works out where primitives go now.
static void Aim(void) {
    const Area* f = NULL;
    Area in_layer;
    aim.x0 = area_x0;
    aim.y0 = area_y0;
    aim.x1 = area_x1;
    aim.y1 = area_y1;
    aim.off_x = off_x;
    aim.off_y = off_y;
    aim.layer = drawing_layer;
    aim.wide = -1;
    aim.known = true;
    if (drawing_layer) {
        if (drawing_layer->wide_w) {
            in_layer =
                (Area){0, 0, drawing_layer->wide_w, drawing_layer->wide_h};
            f = &in_layer;
        }
    } else if (area_x0 <= area_x1 && area_y0 <= area_y1) {
        aim.wide = WideOfArea();
        if (aim.wide < 0 && n_wide && wide_area_hook) {
            wide_area_hook(area_x0, area_y0, area_x1, area_y1);
            aim.known = true;
            aim.wide = WideOfArea();
        }
        if (aim.wide >= 0) {
            f = &wide[aim.wide].frame;
            aim.layer = &wide[aim.wide].layer;
        }
    }
    aim.hooked = f != NULL;
    if (!f) {
        return;
    }
    wide_draw = (PsyzWideDraw){
        .index = aim.wide,
        .x = f->x,
        .y = f->y,
        .w = f->w,
        .h = f->h,
        .left = WideLeft(f),
        .top = WideTop(f),
        .offset_x = off_x,
        .offset_y = off_y,
        .area_x0 = area_x0,
        .area_y0 = area_y0,
        .area_x1 = area_x1,
        .area_y1 = area_y1};
    int x1 = area_x1 + 1, y1 = area_y1 + 1;
    ToWide(f, &aim.x0, &aim.y0, &x1, &y1, true);
    aim.x1 = x1 - 1;
    aim.y1 = y1 - 1;
    aim.off_x += WideLeft(f) - f->x;
    aim.off_y += WideTop(f) - f->y;
}

static int PushPrim(u_long* packets, int max_len, int code);

int Draw_PushPrim(u_long* packets, int max_len) {
    if (max_len <= 0) {
        return 0;
    }
    if (!is_init && !InitPlatform()) {
        return max_len;
    }
    int code = (int)(packets[0] >> 24) & 0xFF;
    if (taking.layer &&
        (!taking.from || (packets >= taking.from && packets < taking.to))) {
        return TakePrim(packets, max_len, code);
    }
    if (!aim.known) {
        Aim();
    }
    if (aim.hooked && wide_hook) {
        wide_draw.tpage = cur_tpage | (env_dither ? 0x200u : 0);
        if (wide_hook(packets, max_len, &wide_draw)) {
            return PrimWords(code, max_len);
        }
    }
    return PushPrim(packets, max_len, code);
}

static int PushPrim(u_long* packets, int max_len, int code) {
    if ((code & 0x60) == 0x60) {
        return PushRect(packets, max_len, code);
    }
    if ((code & 0x60) == 0x40) {
        return PushLine(packets, max_len, code);
    }
    if ((code & 0xE0) == 0x20) {
        return PushPolygon(packets, max_len, code);
    }
    WARNF("unsupported GP0 primitive %02x", code);
    return 1;
}

// ===== image transfers =====

// Bits of the blocks in row by that the rectangle covers whole.
static u64 CoveredBlocks(int by, int x, int y, int w, int h) {
    const int bx0 = (x + TC_VBLOCK - 1) / TC_VBLOCK;
    const int bx1 = (x + w) / TC_VBLOCK - 1;
    if (by * TC_VBLOCK < y || (by + 1) * TC_VBLOCK > y + h || bx1 < bx0) {
        return 0;
    }
    return BlockColumns(bx0 * TC_VBLOCK, bx1 * TC_VBLOCK);
}

static void NoteCpuWrite(int x, int y, int w, int h) {
    const u64 columns = BlockColumns(x, x + w - 1);
    Tc_NoteWrite(&tc, x, y, w, h);
    for (int by = y / TC_VBLOCK; by <= (y + h - 1) / TC_VBLOCK; by++) {
        const u64 covered = CoveredBlocks(by, x, y, w, h);
        u64 shared = columns & gpu_ahead[by] & ~covered;
        gpu_ahead[by] &= ~covered;
        cpu_ahead[by] |= columns & ~shared;
        page_ready[by] &= ~columns;
        // The rest of these blocks is only on the GPU.
        const int row0 = MAX(y - by * TC_VBLOCK, 0);
        const int row1 = MIN(y + h - by * TC_VBLOCK, TC_VBLOCK);
        const unsigned rows =
            (ALL_ROWS << row0) & (ALL_ROWS >> (TC_VBLOCK - row1));
        while (shared) {
            const int bx = __builtin_ctzll(shared);
            const u64 bit = shared & -shared;
            const int x0 = MAX(x, bx * TC_VBLOCK);
            const int x1 = MIN(x + w, (bx + 1) * TC_VBLOCK) - 1;
            shared &= ~bit;
            if (x1 - x0 + 1 == TC_VBLOCK) {
                // whole rows: they wait for the others or for a draw
                cpu_ahead[by] |= bit;
                cpu_rows[by][bx] |= (u16)rows;
                if (cpu_rows[by][bx] == ALL_ROWS) {
                    cpu_rows[by][bx] = 0;
                    gpu_ahead[by] &= ~bit;
                }
            } else if (rows & ~cpu_rows[by][bx]) {
                UploadBlocks(bx, by, 1, x0, x1, rows);
            }
        }
        for (u64 c = covered; c; c &= c - 1) {
            cpu_rows[by][__builtin_ctzll(c)] = 0;
        }
    }
}

static bool ClipRect(const RECT* r, int* x, int* y, int* w, int* h) {
    int x0 = CLAMP(r->x, 0, VRAM_W), y0 = CLAMP(r->y, 0, VRAM_H);
    int x1 = CLAMP(r->x + r->w, 0, VRAM_W), y1 = CLAMP(r->y + r->h, 0, VRAM_H);
    *x = x0;
    *y = y0;
    *w = x1 - x0;
    *h = y1 - y0;
    return *w > 0 && *h > 0;
}

static void FillRow(u16* p, u16 color, int w) {
    const u32 two = color * 0x00010001u;
    int i = 0;
    for (; i + 8 <= w; i += 8) {
        memcpy(&p[i], &two, sizeof(two));
        memcpy(&p[i + 2], &two, sizeof(two));
        memcpy(&p[i + 4], &two, sizeof(two));
        memcpy(&p[i + 6], &two, sizeof(two));
    }
    for (; i < w; i++) {
        p[i] = color;
    }
}

// Fills [x0, x1) x [y0, y1) of a layer, or of VRAM's render target with NULL,
// whatever the draw area.
static void FillTarget(
    Layer* to, int x0, int y0, int x1, int y1, u_char r, u_char g, u_char b) {
    Reserve(UPRIGHT);
    UseTarget(to);
    ApplyScissor(x0, y0, x1 - 1, y1 - 1);
    DrawState s = {0};
    s.tex = TEX_NONE;
    s.pass = PASS_ALL;
    s.set_mask = mask_set;
    s.check_mask = mask_check;
    ApplyState(&s);
    PVert q[4];
    for (int i = 0; i < 4; i++) {
        q[i].x = i & 1 ? x1 : x0;
        q[i].y = i & 2 ? y1 : y0;
        q[i].u = q[i].v = 0;
        // 8-bit channels whose top 5 bits are the PS1 colour
        q[i].r = (u8)(r & 0xF8);
        q[i].g = (u8)(g & 0xF8);
        q[i].b = (u8)(b & 0xF8);
    }
    EmitUpright(q, TC_ALPHA_OPAQUE);
}

// Fills the rectangle of VRAM in the wide frames. Returns true when that was
// all of it.
static bool FillWide(int x, int y, int w, int h, u_char r, u_char g, u_char b) {
    bool all = false;
    for (int i = 0; n_wide && i < PSYZ_WIDE_FRAMES; i++) {
        const Area* f = &wide[i].frame;
        int x0 = x, y0 = y, x1 = x + w, y1 = y + h;
        if (!f->w || !ToWide(f, &x0, &y0, &x1, &y1, true)) {
            continue;
        }
        FillTarget(&wide[i].layer, x0, y0, x1, y1, r, g, b);
        NoteWideDraw(i, x0, y0, x1 - 1, y1 - 1);
        all |= x >= f->x && y >= f->y && x + w <= f->x + f->w &&
               y + h <= f->y + f->h;
    }
    return all;
}

void Draw_ClearImage(RECT* rect, u_char r, u_char g, u_char b) {
    int x, y, w, h;
    if (!is_init && !InitPlatform()) {
        return;
    }
    if (!ClipRect(rect, &x, &y, &w, &h) || FillWide(x, y, w, h, r, g, b)) {
        return;
    }
    // CPU: the shadow. Both copies have a block the fill covers whole after
    // it, unless masked pixels survive in it.
    u16 color = (u16)((r >> 3) | ((g >> 3) << 5) | ((b >> 3) << 10) |
                      (mask_set ? 0x8000 : 0));
    for (int j = y; j < y + h; j++) {
        u16* p = &shadow[j * VRAM_W + x];
        if (!mask_check) {
            FillRow(p, color, w);
            continue;
        }
        for (int i = 0; i < w; i++) {
            if (!(p[i] & 0x8000)) {
                p[i] = color;
            }
        }
    }
    // GPU: the same
    FillTarget(NULL, x, y, x + w, y + h, r, g, b);

    Tc_NoteWrite(&tc, x, y, w, h);
    for (int by = y / TC_VBLOCK; by <= (y + h - 1) / TC_VBLOCK; by++) {
        const u64 covered = mask_check ? 0 : CoveredBlocks(by, x, y, w, h);
        page_ready[by] &= ~BlockColumns(x, x + w - 1);
        gpu_ahead[by] &= ~covered;
        cpu_ahead[by] &= ~covered;
        for (u64 c = covered; c; c &= c - 1) {
            cpu_rows[by][__builtin_ctzll(c)] = 0;
        }
    }
}

// Writes pixels as a transfer does: the mask settings apply to it.
static void CopyRow(u16* dst, const u16* src, int w) {
    if (!mask_set && !mask_check) {
        memmove(dst, src, (size_t)w * sizeof(u16));
        return;
    }
    u16 row[VRAM_W];
    memcpy(row, src, (size_t)w * sizeof(u16)); // they may overlap
    for (int i = 0; i < w; i++) {
        if (!mask_check || !(dst[i] & 0x8000)) {
            dst[i] = row[i] | (mask_set ? 0x8000 : 0);
        }
    }
}

void Draw_LoadImage(RECT* rect, u_long* p) {
    int x, y, w, h;
    if (!is_init && !InitPlatform()) {
        return;
    }
    if (!ClipRect(rect, &x, &y, &w, &h)) {
        return;
    }
    if (mask_check) {
        Readback(x, y, w, h);
    }
    const u16* src = (const u16*)p;
    for (int j = 0; j < h; j++) {
        CopyRow(&shadow[(y + j) * VRAM_W + x],
                &src[(y + j - rect->y) * rect->w + (x - rect->x)], w);
    }
    NoteCpuWrite(x, y, w, h);
    WideTakeRect(x, y, w, h);
}

void Draw_StoreImage(RECT* rect, u_long* p) {
    if (!is_init && !InitPlatform()) {
        return;
    }
    if (rect->w <= 0 || rect->h <= 0) {
        return;
    }
    Readback(rect->x, rect->y, rect->w, rect->h);
    u16* dst = (u16*)p;
    for (int j = 0; j < rect->h; j++) {
        for (int i = 0; i < rect->w; i++) {
            int vx = rect->x + i, vy = rect->y + j;
            dst[j * rect->w + i] =
                ((unsigned)vx < VRAM_W && (unsigned)vy < VRAM_H)
                    ? shadow[vy * VRAM_W + vx]
                    : 0;
        }
    }
}

void Draw_MoveImage(RECT* rect, unsigned int x, unsigned int y) {
    if (!is_init && !InitPlatform()) {
        return;
    }
    int src_x = CLAMP(rect->x, 0, VRAM_W - 1);
    int src_y = CLAMP(rect->y, 0, VRAM_H - 1);
    int dst_x = CLAMP((int)x, 0, VRAM_W - 1);
    int dst_y = CLAMP((int)y, 0, VRAM_H - 1);
    int w = CLAMP(rect->w, 0, MIN(VRAM_W - src_x, VRAM_W - dst_x));
    int h = CLAMP(rect->h, 0, MIN(VRAM_H - src_y, VRAM_H - dst_y));
    if (!w || !h || (src_x == dst_x && src_y == dst_y && !mask_set)) {
        return; // some games move an area onto itself
    }
    if (n_wide && !mask_check &&
        WideMoveRect(src_x, src_y, dst_x, dst_y, w, h)) {
        return;
    }
    if (RectDirty(src_x, src_y, w, h)) {
        const bool apart = src_x + w <= dst_x || dst_x + w <= src_x ||
                           src_y + h <= dst_y || dst_y + h <= src_y;
        if (apart) {
            UploadStale(src_x, src_y, src_x + w - 1, src_y + h - 1);
            UploadStale(dst_x, dst_y, dst_x + w - 1, dst_y + h - 1);
            if (!mask_set && !mask_check &&
                !((src_x | src_y | dst_x | dst_y | w | h) & 7)) {
                GpuCopy(&vram_tex, &vram_tex, src_x, src_y, dst_x, dst_y, w, h);
            } else {
                // by way of page_tex: the tiles around it, then its pixels
                const int x0 = src_x & ~7, y0 = src_y & ~7;
                const int x1 = (src_x + w + 7) & ~7, y1 = (src_y + h + 7) & ~7;
                Reserve(UPRIGHT);
                GpuCopy(&vram_tex, &page_tex, x0, y0, x0, y0, x1 - x0, y1 - y0);
                BeginCopy(NULL, TEX_COPY, true);
                EmitCopy(dst_x, dst_y, dst_x + w, dst_y + h, src_x - dst_x,
                         src_y - dst_y);
            }
            NoteGpuBlocks(dst_x, dst_y, dst_x + w - 1, dst_y + h - 1);
            WideTakeRect(dst_x, dst_y, w, h);
            return;
        }
        Readback(src_x, src_y, w, h);
    }
    if (mask_check) {
        Readback(dst_x, dst_y, w, h);
    }
    for (int row = 0; row < h; row++) {
        CopyRow(&shadow[(dst_y + row) * VRAM_W + dst_x],
                &shadow[(src_y + row) * VRAM_W + src_x], w);
    }
    NoteCpuWrite(dst_x, dst_y, w, h);
    WideTakeRect(dst_x, dst_y, w, h);
}

void Draw_ResetBuffer(void) {}

void Draw_FlushBuffer(void) {}

// image transfers complete before they return
int Draw_ExequeSync(void) { return 0; }

// ===== drawing environment =====

void Draw_Reset(void) {
    if (!is_init && !InitPlatform()) {
        return;
    }
    cur_tpage = 0;
    env_dither = false;
    twin = 0;
    off_x = off_y = 0;
    area_x0 = area_y0 = 0;
    area_x1 = VRAM_W - 1;
    area_y1 = VRAM_H - 1;
    aim.known = false;
    mask_set = mask_check = false;
    display_enabled = true;
}

void Draw_DisplayEnable(unsigned int on) { display_enabled = on != 0; }

void Draw_DisplayArea(unsigned int x, unsigned int y) {
    disp_x = (int)(x & (VRAM_W - 1));
    disp_y = (int)(y & (VRAM_H - 1));
}

void Draw_DisplayHorizontalRange(unsigned int start, unsigned int end) {
    disp_range_w = (int)(end - start) / 10;
}

void Draw_DisplayVerticalRange(unsigned int start, int unsigned end) {
    disp_lines = end > start ? (int)(end - start) : 1;
}

void Draw_SetDisplayMode(DisplayMode* mode) {
    if (mode->reversed) {
        WARNF("reverse mode not supported");
    }
    if (mode->horizontal_resolution_384) {
        game_w = 384;
    } else {
        static const int widths[] = {256, 320, 512, 640};
        game_w = widths[mode->horizontal_resolution];
    }
    game_h = mode->vertical_resolution ? 480 : 240;
    display_rgb24 = mode->rgb24 != 0;
}

void Draw_PutDispEnv(DISPENV* disp) { (void)disp; }

void Draw_SetTexpageMode(ParamDrawTexpageMode* p) {
    cur_tpage = *(u_short*)p & 0x1FF;
    env_dither = p->dither != 0;
    if (p->tex_flip_x || p->tex_flip_y) {
        LOG_ONCE("texture page flipping not implemented");
    }
}

void Draw_SetTextureWindow(unsigned int mask_x, unsigned int mask_y,
                           unsigned int off_x_, unsigned int off_y_) {
    mask_x &= 31;
    mask_y &= 31;
    // a key only holds the bits that change what is sampled
    twin = mask_x | (mask_y << 5) | ((off_x_ & mask_x) << 10) |
           ((off_y_ & mask_y) << 15);
}

void Draw_SetAreaStart(int x, int y) {
    area_x0 = x;
    area_y0 = y;
    aim.known = false;
}

void Draw_SetAreaEnd(int x, int y) {
    area_x1 = x;
    area_y1 = y;
    aim.known = false;
}

void Draw_SetOffset(int x, int y) {
    off_x = Sign11(x);
    off_y = Sign11(y);
    aim.known = false;
}

void Draw_SetMask(int bit0, int bit1) {
    mask_set = bit0 != 0;
    mask_check = bit1 != 0;
}

// ===== presenting =====

// Lines of VRAM the display shows.
static int ShownLines(void) {
    return MIN(disp_lines * (game_h > 256 ? 2 : 1), game_h);
}

// The wide frame that the display area is, or -1.
static int ShownWide(void) {
    for (int i = PSYZ_WIDE_FRAMES - 1; n_wide && i >= 0; i--) {
        const Area* f = &wide[i].frame;
        if (f->w == game_w && f->h == ShownLines() && f->x == disp_x &&
            f->y == disp_y && !display_rgb24) {
            return i;
        }
    }
    return -1;
}

// Whether what the top screen shows now covers all of it.
static bool ShowsWide(void) {
    return instead >= 0 && layers[instead].rt ? layers[instead].wide_w != 0
                                              : ShownWide() >= 0;
}

// Top screen rectangle showing the PS1 display area.
static void PresentRect(int* x, int* y, int* w, int* h) {
    if (ShowsWide()) {
        *x = *y = 0;
        *w = TOP_W;
        *h = TOP_H;
        return;
    }
    VideoLayoutIn in = {0};
    in.fb = (PsyzSize){game_w, game_h};
    in.aspect = aspect_mode;
    in.range_w = disp_range_w;
    int shown = (int)VideoLayout_ShownWidth(&in, in.fb);
    // the whole mode's height fills the screen height, and a shorter display
    // leaves a border above and below
    int ph = ShownLines() * TOP_H / game_h;
    int pw = shown * TOP_H / game_h;
    if (pw > TOP_W) {
        ph = ph * TOP_W / pw;
        pw = TOP_W;
    }
    *w = pw;
    *h = ph;
    *x = (TOP_W - pw) / 2;
    *y = (TOP_H - ph) / 2;
}

// 24-bit modes: the display area's bytes are RGB triplets, converted on the
// CPU into rgb24_tex.
static bool UpdateRgb24(void) {
    if (!rgb24_tex.data &&
        !C3D_TexInit(&rgb24_tex, VRAM_W, VRAM_H, GPU_RGBA8)) {
        LOG_ONCE("no memory for the 24-bit display");
        return false;
    }
    int w = MIN(game_w, VRAM_W), h = ShownLines();
    if (RectDirty(disp_x, disp_y, (w * 3 + 1) / 2, h)) {
        Readback(0, 0, VRAM_W, VRAM_H);
    }
    BeginFrame(); // the GPU may still draw the last frame from this texture
    u32* dst = rgb24_tex.data;
    for (int j = 0; j < h; j++) {
        int vy = (disp_y + j) & (VRAM_H - 1);
        const u16* row = &shadow[vy * VRAM_W];
        for (int i = 0; i < w; i++) {
            u8 c[3];
            for (int k = 0; k < 3; k++) {
                int byte = i * 3 + k;
                u16 hw = row[(disp_x + byte / 2) & (VRAM_W - 1)];
                c[k] = (u8)(byte & 1 ? hw >> 8 : hw);
            }
            dst[Tc_ImageIndex((u32)i, (u32)j, VRAM_W, VRAM_H)] =
                ((u32)c[0] << 24) | ((u32)c[1] << 16) | ((u32)c[2] << 8) | 0xFF;
        }
    }
    FlushCache(dst, VRAM_W * VRAM_H * sizeof(u32));
    return true;
}

// Starts drawing to a screen's target, in screen pixels.
static void DrawOnScreen(C3D_RenderTarget* target, const C3D_Mtx* proj) {
    FlushBatch();
    C3D_FrameDrawOn(target);
    open_target = &elsewhere;
    C3D_FVUnifMtx4x4(GPU_VERTEX_SHADER, loc_proj, proj);
    C3D_SetScissor(GPU_SCISSOR_DISABLE, 0, 0, 0, 0);
    state_valid = false; // the target changed
}

// Fills to on the screen with from of the state's texture, or with black when
// it has none. PASS_OPAQUE leaves the pixels whose alpha is 0 as they are.
static void DrawQuad(const DrawState* s, Area from, Area to) {
    static const u8 corners[6] = {0, 1, 2, 1, 3, 2};
    ApplyState(s);
    if (s->tex != TEX_NONE && s->pass == PASS_ALL) {
        // the colour is the texel as is: alpha (the mask bit) must not show
        C3D_TexEnv* env = C3D_GetTexEnv(0);
        C3D_TexEnvSrc(env, C3D_Alpha, GPU_CONSTANT, 0, 0);
        C3D_TexEnvColor(env, 0xFFFFFFFF);
    }
    if (vused + 6 <= vcap) {
        for (int i = 0; i < 6; i++) {
            const int right = corners[i] & 1, down = corners[i] >> 1;
            const PVert v = {.x = to.x + (right ? to.w : 0),
                             .y = to.y + (down ? to.h : 0),
                             .u = from.x + (right ? from.w : 0),
                             .v = from.y + (down ? from.h : 0)};
            varena[vused++] = MakeVtx(&v, false, 0xFF);
        }
    }
    FlushBatch();
    state_valid = false; // and what DrawQuad set itself
}

// Where the PS1 display area is in its texture.
static Area DisplayArea(bool rgb24) {
    return (Area){rgb24 ? 0 : disp_x, rgb24 ? 0 : disp_y, game_w, ShownLines()};
}

// The PS1 display area, scaled to a rectangle of the screen drawn on.
static void DrawDisplay(bool rgb24, Area to) {
    const Area from = DisplayArea(rgb24);
    DrawState s = {0};
    s.tex = rgb24 ? TEX_RGB24 : TEX_VRAM;
    s.raw = true;
    s.pass = PASS_ALL;
    s.linear = to.w != from.w || to.h != from.h;
    DrawQuad(&s, from, to);
}

// Fills held_tex with the top screen's target, after what has been drawn there.
static void CopyHeld(void) {
    FlushBatch();
    // both are tiled, and the last row of either comes first
    const u32 strip = TOP_H * 8 * sizeof(u32);
    const u32 gap = (HELD_W - TOP_H) * 8 * sizeof(u32);
    u32* to = (u32*)held_tex.data + (HELD_H - TOP_W) * HELD_W;
    FlushTextures();
    C3D_FrameSplit(GX_CMDLIST_FLUSH);
    C3D_SyncTextureCopy(
        (ctru_u32*)top_rt->frameBuf.colorBuf, GX_BUFFER_DIM(strip >> 4, 0),
        (ctru_u32*)to, GX_BUFFER_DIM(strip >> 4, gap >> 4), strip * TOP_W / 8,
        GX_TRANSFER_RAW_COPY(1));
    DrawOnScreen(top_rt, &proj_top);
    held_copied = true;
}

// The kept picture without what was over it.
static void DrawHeld(void) {
    static const PVert corners[6] = {
        {.x = 0, .y = 0, .u = TOP_H, .v = TOP_W},
        {.x = TOP_W, .y = 0, .u = TOP_H, .v = 0},
        {.x = 0, .y = TOP_H, .u = 0, .v = TOP_W},
        {.x = TOP_W, .y = 0, .u = TOP_H, .v = 0},
        {.x = TOP_W, .y = TOP_H, .u = 0, .v = 0},
        {.x = 0, .y = TOP_H, .u = 0, .v = TOP_W},
    };
    const DrawState s = {.tex = TEX_HELD, .raw = true, .pass = PASS_ALL};
    ApplyState(&s);
    if (vused + 6 <= vcap) {
        for (int i = 0; i < 6; i++) {
            varena[vused++] = MakeVtx(&corners[i], false, 0xFF);
        }
    }
    FlushBatch();
    state_valid = false;
}

// ===== the sides =====

static bool InitSides(void) {
    if (sides_rt[SIDES_TEXTURES - 1]) {
        return true;
    }
    for (int i = 0; i < SIDES_TEXTURES; i++) {
        if (!sides_tex[i].data &&
            !C3D_TexInitVRAM(&sides_tex[i], SIDES_W, SIDES_H, GPU_RGBA8)) {
            return false;
        }
        C3D_TexSetWrap(&sides_tex[i], GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
        sides_rt[i] =
            C3D_RenderTargetCreateFromTex(&sides_tex[i], GPU_TEXFACE_2D, 0, -1);
        if (!sides_rt[i]) {
            return false;
        }
    }
    return true;
}

// Binds a texture for the passes, whose state has nothing to do with the PS1's.
static void BindForSides(int tex, GPU_TEXTURE_WRAP_PARAM wrap) {
    const DrawState s = {
        .tex = (s8)tex, .raw = true, .pass = PASS_ALL, .linear = true};
    state_valid = false; // the pass before set up its own
    ApplyState(&s);
    C3D_TexSetWrap(TexOf(tex), wrap, wrap);
}

// A quad over a whole small target, from the texture around from + (du, dv).
// weight is what it counts among those drawn there so far, itself included.
static void AddTap(const Area* from, float du, float dv, float weight) {
    static const u8 corners[6] = {0, 1, 2, 1, 3, 2};
    if (vused + 6 > vcap) {
        return;
    }
    for (int i = 0; i < 6; i++) {
        const int right = corners[i] & 1, down = corners[i] >> 1;
        const PVert v = {.x = right ? SIDES_UNIT : 0,
                         .y = down ? SIDES_UNIT : 0,
                         .u = from->x + (right ? from->w : 0),
                         .v = from->y + (down ? from->h : 0)};
        varena[vused++] =
            MakeVtxUv(&v, false, (u8)(weight * 255.0f + 0.5f), du, dv);
    }
}

// Draws the taps that were added. Each one is blended over those before it by
// its share, which keeps their average within a step of the exact one.
static void DrawTaps(void) {
    C3D_TexEnv* env = C3D_GetTexEnv(0);
    C3D_TexEnvSrc(env, C3D_Alpha, GPU_PRIMARY_COLOR, 0, 0);
    C3D_TexEnvFunc(env, C3D_Alpha, GPU_REPLACE);
    C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_SRC_ALPHA,
                   GPU_ONE_MINUS_SRC_ALPHA, GPU_ONE, GPU_ZERO);
    FlushBatch();
}

// One of the two directions of the blur: pairs of texels at both sides of each
// one, by a bell curve. The outermost texels go on past the edges.
static void BlurSides(int from, int to, bool down) {
    static const u8 across[] = {64, 53, 36, 20, 9, 3}; // out of 370
    static const u8 along[] = {64, 45, 16, 3};
    const u8* bell = down ? along : across;
    const int n = down ? LEN(along) : LEN(across);
    const Area all = {0, 0, SIDES_W, SIDES_H};
    float sum = 0;
    DrawOnScreen(sides_rt[to], &proj_sides);
    BindForSides(TEX_SIDES - from, GPU_CLAMP_TO_EDGE);
    for (int i = n - 1; i >= 0; i--) {
        for (int side = -1; side <= 1; side += 2) {
            const float at = (float)side * ((float)i * 2 + 0.5f);
            sum += bell[i];
            AddTap(&all, down ? 0 : at, down ? at : 0, (float)bell[i] / sum);
        }
    }
    DrawTaps();
}

// One stage of the combiners, for the colour alone.
static C3D_TexEnv* SidesStage(
    int stage, GPU_TEVSRC a, GPU_TEVSRC b, GPU_COMBINEFUNC func, u32 constant) {
    C3D_TexEnv* env = C3D_GetTexEnv(stage);
    C3D_TexEnvInit(env);
    C3D_TexEnvSrc(env, C3D_RGB, a, b, GPU_PRIMARY_COLOR);
    C3D_TexEnvFunc(env, C3D_RGB, func);
    C3D_TexEnvColor(env, constant * 0x010101u);
    return env;
}

// Starts a pass over a whole small target from two textures of that size.
static void BeginSidesPass(int tex0, int tex1, GPU_BLENDEQUATION blend) {
    BindForSides(TEX_SIDES - tex0, GPU_CLAMP_TO_EDGE);
    C3D_TexBind(1, &sides_tex[tex1]);
    C3D_AlphaBlend(blend, GPU_BLEND_ADD, GPU_ONE, GPU_ONE, GPU_ONE, GPU_ZERO);
}

static void EndSidesPass(void) {
    const Area all = {0, 0, SIDES_W, SIDES_H};
    AddTap(&all, 0, 0, 1);
    FlushBatch();
}

static void CopySides(int from, int to) {
    DrawOnScreen(sides_rt[to], &proj_sides);
    BindForSides(TEX_SIDES - from, GPU_CLAMP_TO_EDGE);
    EndSidesPass();
}

// Works out the sides from the picture that is about to be shown: shrunk,
// blurred, and followed at a limited pace. What flickers or passes by goes into
// them slowly, but they are never further from the picture than a quarter of
// its brightness, so a fade or a flash comes through at once. All of it is
// adding and taking off, which stops at black and at white.
static void UpdateSides(int tex, Area from) {
    enum { PACE = 3 }; // of 255, for each VSync
    const u8 pace = (u8)(PACE * CLAMP(unshown, 1, 8));
    // pairs of pixels, so that each of the picture's counts
    const float step_x = (float)from.w / SIDES_W;
    const float step_y = (float)from.h / SIDES_H;
    const int across = (int)(step_x / 2 + 0.99f);
    const int down = (int)(step_y / 2 + 0.99f);
    DrawOnScreen(sides_rt[SIDES_GOAL], &proj_sides);
    BindForSides(tex, GPU_REPEAT);
    for (int i = 0; i < across * down; i++) {
        AddTap(
            &from,
            ((float)(i % across) + 0.5f) * step_x / (float)across - step_x / 2,
            ((float)(i / across) + 0.5f) * step_y / (float)down - step_y / 2,
            1.0f / (float)(i + 1));
    }
    DrawTaps();
    BlurSides(SIDES_GOAL, SIDES_SPARE, false);
    BlurSides(SIDES_SPARE, SIDES_GOAL, true);
    if (!sides_there) {
        CopySides(SIDES_GOAL, SIDES_SHOWN);
        sides_there = true;
        return;
    }
    // A step from the last ones: the difference times 64, which is white from 4
    // on, times pace / 255. A difference of 1 still makes a step of 1.
    CopySides(SIDES_SHOWN, SIDES_SPARE);
    for (int less = 0; less < 2; less++) {
        BeginSidesPass(SIDES_GOAL, SIDES_SHOWN,
                       less ? GPU_BLEND_REVERSE_SUBTRACT : GPU_BLEND_ADD);
        C3D_TexEnvScale(
            SidesStage(0, less ? GPU_TEXTURE1 : GPU_TEXTURE0,
                       less ? GPU_TEXTURE0 : GPU_TEXTURE1, GPU_SUBTRACT, 0),
            C3D_RGB, GPU_TEVSCALE_4);
        for (int stage = 1; stage < 3; stage++) {
            C3D_TexEnvScale(
                SidesStage(stage, GPU_PREVIOUS, GPU_PREVIOUS, GPU_REPLACE, 0),
                C3D_RGB, GPU_TEVSCALE_4);
        }
        SidesStage(3, GPU_PREVIOUS, GPU_CONSTANT, GPU_MODULATE, pace);
        EndSidesPass();
    }
    // and what they are still darker than 3/4 of the picture, or brighter than
    // 5/4 of it
    CopySides(SIDES_SPARE, SIDES_SHOWN);
    BeginSidesPass(SIDES_GOAL, SIDES_SPARE, GPU_BLEND_ADD);
    SidesStage(0, GPU_TEXTURE0, GPU_CONSTANT, GPU_MODULATE, 191);
    SidesStage(1, GPU_PREVIOUS, GPU_CONSTANT, GPU_SUBTRACT, PACE);
    SidesStage(2, GPU_PREVIOUS, GPU_TEXTURE1, GPU_SUBTRACT, 0);
    EndSidesPass();
    BeginSidesPass(SIDES_GOAL, SIDES_SPARE, GPU_BLEND_REVERSE_SUBTRACT);
    SidesStage(0, GPU_TEXTURE0, GPU_CONSTANT, GPU_MODULATE, 64);
    SidesStage(1, GPU_PREVIOUS, GPU_CONSTANT, GPU_ADD, PACE);
    SidesStage(2, GPU_PREVIOUS, GPU_TEXTURE0, GPU_ADD, 0);
    SidesStage(3, GPU_TEXTURE1, GPU_PREVIOUS, GPU_SUBTRACT, 0);
    EndSidesPass();
    C3D_TexBind(1, &dither_tex);
    state_valid = false;
}

// Fills the top screen around the picture.
static void DrawSides(Area picture) {
    const int xs[4] = {0, picture.x, picture.x + picture.w, TOP_W};
    const int ys[4] = {0, picture.y, picture.y + picture.h, TOP_H};
    BindForSides(TEX_SIDES - SIDES_SHOWN, GPU_CLAMP_TO_EDGE);
    C3D_TexEnv* env = C3D_GetTexEnv(0);
    C3D_TexEnvInit(env);
    C3D_TexEnvSrc(env, C3D_RGB, GPU_TEXTURE0, GPU_PRIMARY_COLOR, 0);
    C3D_TexEnvFunc(env, C3D_RGB, GPU_MODULATE);
    C3D_TexEnvSrc(env, C3D_Alpha, GPU_PRIMARY_COLOR, 0, 0);
    C3D_TexEnvFunc(env, C3D_Alpha, GPU_REPLACE);
    for (int cell = 0; cell < 9; cell++) {
        const int cx = cell % 3, cy = cell / 3;
        if (cell == 4 || xs[cx] == xs[cx + 1] || ys[cy] == ys[cy + 1] ||
            vused + 6 > vcap) {
            continue;
        }
        // cut from the picture's corner to the screen's, so that all four of
        // those cells look the same
        static const u8 cuts[2][6] = {{0, 1, 2, 1, 3, 2}, {0, 1, 3, 0, 3, 2}};
        const u8* corners = cuts[cell == 0 || cell == 8];
        for (int i = 0; i < 6; i++) {
            const int ix = cx + (corners[i] & 1), iy = cy + (corners[i] >> 1);
            const bool at_picture = ix >= 1 && ix <= 2 && iy >= 1 && iy <= 2;
            const u8 light = (u8)(at_picture ? sides_inner : sides_outer);
            // as far into the picture as the corner is outside it
            const int x = ix == 0   ? picture.x
                          : ix == 3 ? 2 * picture.w + picture.x - TOP_W
                                    : xs[ix] - picture.x;
            const int y = iy == 0   ? picture.y
                          : iy == 3 ? 2 * picture.h + picture.y - TOP_H
                                    : ys[iy] - picture.y;
            const PVert at = {
                .x = xs[ix], .y = ys[iy], .r = light, .g = light, .b = light};
            varena[vused++] = MakeVtxUv(
                &at, false, 0xFF, (float)x * SIDES_W / (float)picture.w,
                (float)y * SIDES_H / (float)picture.h);
        }
    }
    FlushBatch();
    state_valid = false;
}

int Psyz_3dsSetSides(int inner, int outer) {
    if ((inner || outer) && ((!is_init && !InitPlatform()) || !InitSides())) {
        LOG_ONCE("no memory for the sides");
        sides_inner = sides_outer = 0;
        return -1;
    }
    sides_inner = CLAMP(inner, 0, 255);
    sides_outer = CLAMP(outer, 0, 255);
    return 0;
}

void Psyz_3dsCutSides(void) { sides_there = false; }

PsyzRect Psyz_3dsUpperArea(void) {
    int x, y, w, h;
    PresentRect(&x, &y, &w, &h);
    return Psyz_RectFromSize(x, y, w, h);
}

static void PresentTop(bool rgb24) {
    if (top_held) {
        // drawn on without clearing it: the target still has the last picture
        DrawOnScreen(top_rt, &proj_top);
        if (!top_dimmed) {
            const Area all = {0, 0, TOP_W, TOP_H};
            DrawState s = {0};
            s.tex = TEX_NONE;
            s.blend = BLEND_HALF;
            DrawQuad(&s, all, all);
            top_dimmed = true;
        }
        if (upper_dirty) {
            const Area from = {UPPER_X, 0, upper_area.w, upper_area.h};
            DrawState s = {0};
            s.tex = TEX_PANEL;
            s.raw = true;
            s.pass = PASS_ALL;
            DrawQuad(&s, from, upper_area);
            upper_dirty = false;
            held_copied = false;
            above_dirty |= above >= 0;
        }
        if (above_dirty && held_tex.data) {
            if (held_copied) {
                DrawHeld();
            } else {
                CopyHeld();
            }
            if (above >= 0 && layers[above].rt) {
                const Area from = {0, 0, TOP_W, TOP_H};
                const Area to = {above_x, above_y, TOP_W, TOP_H};
                DrawState s = {0};
                s.tex = (s8)(TEX_LAYER - above);
                s.raw = true;
                s.pass = PASS_OPAQUE;
                DrawQuad(&s, from, to);
            }
            if (above >= 0 && above_area.w) {
                const Area from = {UPPER_X, 0, above_area.w, above_area.h};
                DrawState s = {0};
                s.tex = TEX_PANEL;
                s.raw = true;
                s.pass = PASS_OPAQUE;
                DrawQuad(&s, from, above_area);
            }
            above_dirty = false;
        }
        return;
    }
    Area to = {0}, from = DisplayArea(rgb24);
    int tex = rgb24 ? TEX_RGB24 : TEX_VRAM;
    PresentRect(&to.x, &to.y, &to.w, &to.h);
    if (instead >= 0 && layers[instead].rt) {
        from.x = from.y = 0;
        tex = TEX_LAYER - instead;
    } else if (ShownWide() >= 0) {
        tex = TEX_WIDE - ShownWide();
    }
    if (ShowsWide()) {
        from = (Area){0, 0, TOP_W, TOP_H};
    }
    const bool sides = display_enabled && (sides_inner || sides_outer) &&
                       (to.w < TOP_W || to.h < TOP_H);
    if (sides && hide_next && sides_there) {
        // the sides stay as they are beside the picture that stays
    } else if (sides) {
        UpdateSides(tex, from);
    } else {
        sides_there = false;
    }
    FlushBatch();
    C3D_RenderTargetClear(top_rt, C3D_CLEAR_ALL, 0x000000FF, 0);
    DrawOnScreen(top_rt, &proj_top); // also when only the clear is shown
    if (display_enabled) {
        if (sides) {
            DrawSides(to);
        }
        DrawState s = {0};
        s.tex = (s8)tex;
        s.raw = true;
        s.pass = PASS_ALL;
        s.linear = to.w != from.w || to.h != from.h;
        if (lose != PSYZ_3DS_LOSE_LAST_STEP || !disp_x) {
            DrawQuad(&s, from, to);
        }
        seen.picture = to;
        seen.pixels = gfxGetFramebuffer(GFX_TOP, GFX_LEFT, NULL, NULL);
    }
    unshown = 0;
}

static void PresentBottom(bool rgb24) {
    const bool display = lower_mode == PSYZ_3DS_LOWER_DISPLAY;
    if (lower_mode == PSYZ_3DS_LOWER_LOG || (!display && !lower_dirty)) {
        return; // the screen keeps what it shows
    }
    const Area all = {0, 0, BOTTOM_W, BOTTOM_H};
    DrawState s = {0};
    s.tex = TEX_PANEL;
    s.raw = true;
    s.pass = PASS_ALL;
    DrawOnScreen(bottom_rt, &proj_bottom);
    DrawQuad(&s, all, all);
    if (display && display_enabled) {
        DrawDisplay(rgb24, lower_area);
    }
    for (int i = 0; i < PSYZ_3DS_LAYERS; i++) {
        const Layer* l = &layers[i];
        if (l->shown && l->rt) { // else nothing was drawn to it yet
            const Area to = {l->x, l->y, BOTTOM_W, BOTTOM_H};
            s.tex = (s8)(TEX_LAYER - i);
            s.pass = PASS_OPAQUE;
            DrawQuad(&s, all, to);
        }
    }
    lower_dirty = false;
}

// ===== a picture at its own time =====

// Shows the later picture when its vblank is the next and the GPU is done.
static void ShowLater(void) {
    LightLock_Lock(&later.lock);
    if (later.state == LATER_WAITS && later.drawn &&
        (s32)(C3D_FrameCounter(0) + 1 - later.vblank) >= 0 &&
        gspHasGpuRight()) {
        // as gfx.c does it, for a picture in linear memory without 3D
        const u8* pixels = later.pixels[later.buffer];
        gspPresentBuffer(
            GFX_TOP, (unsigned)later.buffer, pixels, pixels, TOP_H * 3,
            (u32)gfxGetScreenFormat(GFX_TOP) | 1 << 6 | 1 << 8);
        later.seen = C3D_FrameCounter(0) + 1;
        later.state = LATER_SHOWN;
    }
    LightLock_Unlock(&later.lock);
}

// At the end of each copy, on the thread that libctru has for GSP's events.
static void OnCopied(void* unused) {
    (void)unused;
    if (++copies_done == later.copy) {
        later.copy = 0;
        later.drawn = true;
        ShowLater();
    }
}

static void LaterThread(void* unused) {
    (void)unused;
    while (!later.stop) {
        LightEvent_Wait(&later.waits);
        while (!later.stop && later.state == LATER_WAITS) {
            ShowLater();
            if (later.state == LATER_WAITS) {
                gspWaitForVBlank();
            }
        }
    }
    LightEvent_Signal(&later.stopped);
}

static bool InitLater(void) {
    if (later.thread) {
        return true;
    }
    for (int i = 0; i < 2; i++) {
        if (!later.pixels[i]) {
            later.pixels[i] = linearAlloc(TOP_W * TOP_H * 3);
        }
    }
    if (!later.pixels[0] || !later.pixels[1] ||
        gfxGetScreenFormat(GFX_TOP) != GSP_BGR8_OES) {
        return false;
    }
    LightLock_Init(&later.lock);
    LightEvent_Init(&later.waits, RESET_ONESHOT);
    LightEvent_Init(&later.stopped, RESET_ONESHOT);
    later.stop = false;
    // before the program's thread on its core, and after GSP's events (0x1A)
    later.thread = threadCreate(LaterThread, NULL, 4 * 1024, 0x1B, -2, false);
    if (later.thread) {
        gspSetEventCallback(GSPGPU_EVENT_PPF, OnCopied, NULL, false);
    }
    return later.thread != NULL;
}

int Psyz_3dsForgetLater(void) {
    int late = -1;
    if (later.thread) {
        LightLock_Lock(&later.lock);
        if (later.state == LATER_SHOWN) {
            late = (int)(later.seen - later.vblank);
        }
        later.state = LATER_NONE;
        LightLock_Unlock(&later.lock);
    }
    return late;
}

static void ExitLater(void) {
    if (later.thread) {
        Psyz_3dsForgetLater();
        gspSetEventCallback(GSPGPU_EVENT_PPF, NULL, NULL, false);
        later.stop = true;
        LightEvent_Signal(&later.waits);
        // it may wait for a vblank, and without the GPU there is none
        if (LightEvent_WaitTimeout(&later.stopped, 100000000)) {
            return;
        }
        threadJoin(later.thread, U64_MAX);
        threadFree(later.thread);
    }
    for (int i = 0; i < 2; i++) {
        linearFree(later.pixels[i]);
    }
    memset(&later, 0, sizeof(later));
}

int Psyz_3dsPresentLater(int layer, unsigned int vblank) {
    if (layer < 0 || layer >= PSYZ_3DS_LAYERS || !layers[layer].rt ||
        top_held || !display_enabled || !InitLater()) {
        return -1;
    }
    Psyz_3dsForgetLater();
    if (copies == MAX_COPIES) {
        SyncGpu();
    }
    BeginFrame();
    const int before = instead;
    instead = layer;
    PresentTop(false);
    instead = before;
    FlushTextures();
    C3D_FrameSplit(GX_CMDLIST_FLUSH);
    later.buffer ^= 1;
    C3D_SyncDisplayTransfer(
        (ctru_u32*)top_rt->frameBuf.colorBuf, GX_BUFFER_DIM(TOP_H, TOP_W),
        (ctru_u32*)later.pixels[later.buffer], GX_BUFFER_DIM(TOP_H, TOP_W),
        TOP_TRANSFER);
    top_rt->used = false; // or citro3d shows it as soon as it is drawn
    later.vblank = vblank;
    later.drawn = false;
    later.copy = ++copies;
    later.state = LATER_WAITS;
    EndFrame();
    LightEvent_Signal(&later.waits);
    return 0;
}

// Copies the picture that was just drawn for the upper screen elsewhere, and
// leaves the screen the one it has.
static void HideTop(void) {
    if (!hidden_pixels) {
        hidden_pixels = linearAlloc(TOP_W * TOP_H * 3);
    }
    if (hidden_pixels) {
        FlushTextures();
        C3D_FrameSplit(GX_CMDLIST_FLUSH);
        C3D_SyncDisplayTransfer(
            (ctru_u32*)top_rt->frameBuf.colorBuf, GX_BUFFER_DIM(TOP_H, TOP_W),
            (ctru_u32*)hidden_pixels, GX_BUFFER_DIM(TOP_H, TOP_W),
            TOP_TRANSFER);
        copies++;
    }
    top_rt->used = false; // or citro3d shows it
    seen.pixels = hidden_pixels;
    seen.hidden = true;
}

static void LoseInVram(void) {
    if (lose == PSYZ_3DS_LOSE_IN_VRAM && !disp_x && game_w <= 320) {
        const int x1 = disp_x + game_w, y1 = disp_y + ShownLines();
        FillTarget(NULL, disp_x, disp_y, x1, y1, 0, 0, 0);
        NoteGpuBlocks(disp_x, disp_y, x1 - 1, y1 - 1);
    }
}

static void Present(void) {
    seen.pixels = NULL;
    seen.hidden = false;
    if (top_held && !hold_top && display_enabled) {
        top_held = false; // the PS1 shows a picture again
    }
    if (later.state != LATER_NONE) {
        if (!top_held && display_enabled) {
            // the upper screen has its picture, or will get it
            if (lower_mode != PSYZ_3DS_LOWER_LOG &&
                (lower_dirty || lower_mode == PSYZ_3DS_LOWER_DISPLAY)) {
                BeginFrame();
                PresentBottom(false);
            }
            EndFrame();
            hide_next = false; // it was meant for this one
            return;
        }
        Psyz_3dsForgetLater();
    }
    bool rgb24 = display_rgb24 && display_enabled && UpdateRgb24();
    BeginFrame();
    if (display_enabled && !rgb24 && ShownWide() < 0) {
        const int x1 = MIN(disp_x + game_w, VRAM_W) - 1;
        const int y1 = disp_y + ShownLines() - 1;
        UploadStale(disp_x, disp_y, x1, MIN(y1, VRAM_H - 1));
        if (y1 >= VRAM_H) { // the display wraps to the top of VRAM
            UploadStale(disp_x, 0, x1, y1 - VRAM_H);
        }
    }
    LoseInVram();
    if (hide_next && copies == MAX_COPIES) {
        SyncGpu();
        BeginFrame();
    }
    PresentTop(rgb24);
    if (hide_next && seen.pixels) {
        HideTop();
    }
    hide_next = false;
    PresentBottom(rgb24);
    FlushBatch();
    seen.x = disp_x;
    seen.y = disp_y;
    seen.vertices = vused;
    seen.calls = (int)(fs.draw_calls - seen.calls_before);
    seen.flushes = (int)(fs.forced_flushes - seen.flushes_before);
    seen.commands = (int)(C3D_GetCmdBufUsage() * 100.0f);
    seen.calls_before = (u32)fs.draw_calls;
    seen.flushes_before = (u32)fs.forced_flushes;
    EndFrame();
}

// Columns of the screen are rows in memory, of TOP_H pixels of 3 bytes. Adds
// every 16th pixel of column x between lines y and y + h to what was seen.
static void LookAtColumn(
    const u8* pixels, int x, int y, int h, int* most, int* sum, int* count) {
    const u8* column = pixels + x * TOP_H * 3;
    // the CPU never writes there, so there is nothing in its cache to lose
    svcInvalidateProcessDataCache(
        CUR_PROCESS_HANDLE, (u32)(uintptr_t)column & ~31u, TOP_H * 3 + 32);
    for (int line = y + 8; line < y + h; line += 16) {
        const u8* p = column + (TOP_H - 1 - line) * 3;
        const int light = MAX(p[0], MAX(p[1], p[2]));
        *most = MAX(*most, light);
        *sum += light;
        ++*count;
    }
}

int Psyz_3dsSeeUpper(Psyz3dsUpper* out) {
    // from the middle outwards. Two that aren't dark are enough to know.
    static const u8 columns[] = {7, 9, 5, 11, 3, 13, 1, 15}; // 16ths
    enum { ENOUGH = 2, LIGHT = 32 };
    memset(out, 0, sizeof(*out));
    out->next_x = disp_x;
    out->next_y = disp_y;
    if (!is_init || !seen.pixels ||
        gfxGetScreenFormat(GFX_TOP) != GSP_BGR8_OES) {
        return -1;
    }
    BeginFrame(); // once the GPU is done with the last one
    const Area* at = &seen.picture;
    int sum = 0, count = 0, others = 0;
    for (int i = 0; i < LEN(columns) && (i < ENOUGH || out->most < LIGHT);
         i++) {
        LookAtColumn(seen.pixels, at->x + columns[i] * at->w / 16, at->y, at->h,
                     &out->most, &sum, &count);
    }
    out->mean = count ? sum / count : 0;
    if (at->x >= 8) {
        LookAtColumn(
            seen.pixels, at->x / 2, 0, TOP_H, &out->sides, &others, &count);
    }
    out->x = seen.x;
    out->y = seen.y;
    out->hidden = seen.hidden;
    out->vertices = seen.vertices;
    out->calls = seen.calls;
    out->flushes = seen.flushes;
    out->commands = seen.commands;
    out->pixels = seen.pixels;
    return 0;
}

void Psyz_3dsHideUpper(void) { hide_next = true; }

int Psyz_3dsIsDisplayBlack(void) {
    if (!is_init || display_rgb24 || ShownWide() >= 0) {
        return -1;
    }
    LoseInVram();
    const int x1 = MIN(disp_x + game_w, VRAM_W);
    const int y1 = MIN(disp_y + ShownLines(), VRAM_H);
    Readback(disp_x, disp_y, x1 - disp_x, y1 - disp_y);
    for (int y = disp_y; y < y1; y++) {
        for (int x = disp_x; x < x1; x++) {
            if (shadow[y * VRAM_W + x] & 0x7FFF) {
                return 0;
            }
        }
    }
    return 1;
}

void Psyz_3dsLoseUpper(int how) { lose = how; }

void Psyz_3dsPresentNow(void) {
    if (is_init || InitPlatform()) {
        Psyz_3dsForgetLater();
        Present();
    }
}

// ===== statistics =====

static double Ms(u64 ticks) { return Psyz_3dsTicksToUs(ticks) / 1000.0; }

static void ShowStats(void) {
    if (!STATS_ENABLED) {
        return;
    }
    u64 now = svcGetSystemTick();
    stats_window_frames++;
    if (now - stats_window_start < SYSCLOCK_ARM11) {
        return;
    }
    // per-frame averages over the last second
    const double n = stats_window_frames;
    FrameStats d = fs;
    d.cpu_ticks -= fs_shown.cpu_ticks;
    d.begin_wait -= fs_shown.begin_wait;
    d.sync_wait -= fs_shown.sync_wait;
    d.vblank_wait -= fs_shown.vblank_wait;
    d.decode_ticks -= fs_shown.decode_ticks;
    d.readbacks -= fs_shown.readbacks;
    d.forced_flushes -= fs_shown.forced_flushes;
    d.draw_calls -= fs_shown.draw_calls;
    d.vertices -= fs_shown.vertices;
    double fps = n * SYSCLOCK_ARM11 / (double)(now - stats_window_start);
    double mix_us;
    unsigned underruns;
    int audio_core;
    Psyz_3dsAudioStats(&mix_us, &underruns, &audio_core);

    char text[512];
    int len = snprintf(
        text, sizeof(text),
        "\x1b[1;1H%5.1f fps  cpu %5.2f ms  gpu %5.2f ms\x1b[K"
        "\x1b[2;1Hwait: frame %5.2f sync %5.2f vbl %5.2f\x1b[K"
        "\x1b[3;1Hcalls %5.0f verts %6.0f cmdbuf %3.0f%%\x1b[K"
        "\x1b[4;1Htex hit %u miss %u same %u dec %.2f ms\x1b[K"
        "\x1b[5;1Hreadback %4.1f flush %4.1f /frame\x1b[K"
        "\x1b[6;1Hspu %4.0f us/buf, %u underruns, core %d\x1b[K",
        fps, Ms(d.cpu_ticks) / n, (double)C3D_GetDrawingTime(),
        Ms(d.begin_wait) / n, Ms(d.sync_wait) / n, Ms(d.vblank_wait) / n,
        d.draw_calls / n, d.vertices / n, (double)C3D_GetCmdBufUsage() * 100.0,
        (unsigned)tc.stats.hits, (unsigned)tc.stats.misses,
        (unsigned)tc.stats.unchanged, Ms(d.decode_ticks) / n, d.readbacks / n,
        d.forced_flushes / n, mix_us, underruns, audio_core);
    if (len > 0) {
        Psyz_3dsStatsPrint(text, MIN((size_t)len, sizeof(text) - 1));
    }

    // every 10 s in the log too: 3dslink -s sends it back to the host
    static int windows;
    if (++windows % 10 == 0) {
        INFOF("frame: %.1f fps cpu %.2f ms gpu %.2f ms wait %.2f+%.2f ms "
              "vblank %.2f ms; %.0f calls %.0f verts; tex dec %.2f ms; "
              "readbacks %.1f flushes %.1f; spu %.0f us/buf %u underruns",
              fps, Ms(d.cpu_ticks) / n, (double)C3D_GetDrawingTime(),
              Ms(d.begin_wait) / n, Ms(d.sync_wait) / n, Ms(d.vblank_wait) / n,
              d.draw_calls / n, d.vertices / n, Ms(d.decode_ticks) / n,
              d.readbacks / n, d.forced_flushes / n, mix_us, underruns);
    }

    memset(&tc.stats, 0, sizeof(tc.stats));
    fs_shown = fs;
    stats_window_start = now;
    stats_window_frames = 0;
}

// ===== video API =====

int Psyz_VideoVSync(int mode) {
    if (!is_init && !InitPlatform()) {
        return 0;
    }
    if (mode < 0) {
        return (int)C3D_FrameCounter(0);
    }
    u64 now = svcGetSystemTick();
    // a line is approximated as 64 us
    int ret =
        (int)(((u64)Psyz_3dsTicksToUs(now - fs.vsync_tick) >> 6) & 0xFFFF);
    if (mode == 1) {
        return ret;
    }
    u64 waits_before = fs.begin_wait + fs.sync_wait;
    u64 cpu = now - fs.vsync_tick;
    unshown++;
    Present();
    Psyz_3dsPollSystem();
    u64 t0 = svcGetSystemTick();
    if (vsync_mode != PSYZ_VSYNC_LIMITLESS) {
        // Present queued the frame; citro3d shows it at a vertical blank.
        // VSync(n) returns at the nth one since the last VSync, or at the next
        // one when the game took longer than that.
        static u32 last_vblank;
        u32 target = last_vblank + (u32)MAX(mode, 1);
        do {
            gspWaitForVBlank();
        } while ((s32)(C3D_FrameCounter(0) - target) < 0);
        last_vblank = C3D_FrameCounter(0);
    }
    u64 end = svcGetSystemTick();
    fs.vblank_wait += end - t0;
    u64 waits = fs.begin_wait + fs.sync_wait - waits_before;
    fs.cpu_ticks += cpu > waits ? cpu - waits : 0;
    last_frame_ticks = end - fs.vsync_tick;
    last_draw_ticks = t0 - fs.vsync_tick;
    fs.vsync_tick = end;
    fs.frames++;
    ShowStats();
    return ret;
}

int Psyz_VideoSetVsyncMode(PsyzVsyncMode mode) {
    switch (mode) {
    case PSYZ_VSYNC_AUTO:
    case PSYZ_VSYNC_ON:
    case PSYZ_VSYNC_OFF:
    case PSYZ_VSYNC_LIMITLESS:
        vsync_mode = mode;
        return 0;
    default:
        return -1;
    }
}

PsyzVsyncMode Psyz_VideoGetVsyncMode(void) { return vsync_mode; }

int Psyz_VideoSetDitheringMode(PsyzDitherMode mode) {
    switch (mode) {
    case PSYZ_DITHER_AUTO:
    case PSYZ_DITHER_OFF:
        dither_mode = mode;
        return 0;
    default:
        return -1;
    }
}

PsyzDitherMode Psyz_VideoGetDitheringMode(void) { return dither_mode; }

int Psyz_VideoSetAspectMode(PsyzAspectMode mode) {
    switch (mode) {
    case PSYZ_ASPECT_DISPLAY:
    case PSYZ_ASPECT_SQUARE:
        aspect_mode = mode;
        return 0;
    default:
        return -1;
    }
}

PsyzAspectMode Psyz_VideoGetAspectMode(void) { return aspect_mode; }

PsyzSize Psyz_VideoGetDisplaySize(void) {
    PsyzSize s = {TOP_W, TOP_H};
    return s;
}

int Psyz_VideoSimulateDisplay(PsyzSize size) {
    if (size.w == 0 && size.h == 0) {
        return 0;
    }
    return size.w == TOP_W && size.h == TOP_H ? 0 : -1;
}

// The PS1 framebuffer is shown as is: no wider canvas (native resolution).
int Psyz_VideoSetResolution(PsyzSize size) {
    return size.w == 0 && size.h == 0 ? 0 : -1;
}

int Psyz_VideoSetAnchor(PsyzAnchor anchor) {
    if (!VideoLayout_IsValidAnchor(anchor)) {
        return -1;
    }
    video_anchor = anchor;
    return 0;
}

PsyzAnchor Psyz_VideoGetAnchor(void) { return video_anchor; }

PsyzRect Psyz_VideoGetDrawArea(void) {
    return Psyz_RectFromSize(0, 0, game_w, game_h);
}

// The bottom screen's target and the panel. They are only made for programs
// that use them.
static bool InitBottom(void) {
    if (bottom_rt) {
        return true;
    }
    if (!is_init && !InitPlatform()) {
        return false;
    }
    if (!panel_tex.data && !C3D_TexInit(&panel_tex, 512, 256, GPU_RGBA5551)) {
        LOG_ONCE("no memory for the bottom screen's panel");
        return false;
    }
    memset(panel_tex.data, 0, panel_tex.size);
    C3D_TexFlush(&panel_tex);
    bottom_rt = C3D_RenderTargetCreate(BOTTOM_H, BOTTOM_W, GPU_RB_RGBA8, -1);
    if (!bottom_rt) {
        LOG_ONCE("no memory for the bottom screen");
        return false;
    }
    // the console that the log goes to made the screen RGB565, with one buffer
    gfxSetDoubleBuffering(GFX_BOTTOM, true);
    C3D_RenderTargetSetOutput(
        bottom_rt, GFX_BOTTOM, GFX_LEFT,
        GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(0) |
            GX_TRANSFER_RAW_COPY(0) |
            GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGBA8) |
            GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB565) |
            GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO));
    return true;
}

int Psyz_3dsSetLowerScreen(Psyz3dsLowerScreen mode) {
    if (mode != PSYZ_3DS_LOWER_LOG && !InitBottom()) {
        return -1;
    }
    lower_mode = mode;
    lower_dirty = true;
    return 0;
}

void Psyz_3dsHoldUpperScreen(int on) {
    hold_top = on != 0;
    if (hold_top && !top_held) {
        top_held = true;
        top_dimmed = false;
        upper_dirty = false;
        held_copied = false;
        above_dirty = above >= 0;
    }
}

void Psyz_3dsSetLowerArea(int x, int y, int w, int h) {
    lower_area = (Area){x, y, w, h};
}

// Copies pixels to a part of panel_tex.
static void LoadPanelTex(
    int x, int y, int w, int h, const unsigned short* pixels) {
    BeginFrame(); // the GPU may still draw the last frame from this texture
    u16* dst = panel_tex.data;
    for (int j = y; j < y + h; j++) {
        for (int i = x; i < x + w; i++) {
            dst[Tc_ImageIndex((u32)i, (u32)j, panel_tex.width,
                              panel_tex.height)] = Tc_Ps1ToRgba5551(*pixels++);
        }
    }
    FlushCache(dst, panel_tex.size);
}

int Psyz_3dsLoadPanel(
    int x, int y, int w, int h, const unsigned short* pixels) {
    if (x < 0 || y < 0 || x + w > BOTTOM_W || y + h > BOTTOM_H ||
        !InitBottom()) {
        return -1;
    }
    LoadPanelTex(x, y, w, h, pixels);
    lower_dirty = true;
    return 0;
}

int Psyz_3dsDrawUpper(
    int x, int y, int w, int h, const unsigned short* pixels) {
    if (x < 0 || y < 0 || x + w > TOP_W || y + h > TOP_H || w > UPPER_MAX_W ||
        !top_held || !InitBottom()) {
        return -1;
    }
    LoadPanelTex(UPPER_X, 0, w, h, pixels);
    upper_area = (Area){x, y, w, h};
    upper_dirty = true;
    return 0;
}

// ===== layers =====

static GpuState SaveGpuState(void) {
    return (
        GpuState){cur_tpage, env_dither, twin,  area_x0,  area_y0,   area_x1,
                  area_y1,   off_x,      off_y, mask_set, mask_check};
}

static void LoadGpuState(const GpuState* s) {
    cur_tpage = s->tpage;
    env_dither = s->dither;
    twin = s->twin;
    area_x0 = s->area_x0;
    area_y0 = s->area_y0;
    area_x1 = s->area_x1;
    area_y1 = s->area_y1;
    off_x = s->off_x;
    off_y = s->off_y;
    mask_set = s->mask_set;
    mask_check = s->mask_check;
    aim.known = false;
}

// The state words of TakePrim.
static void LoadTakenState(const u32* state) {
    cur_tpage = (u16)state[0];
    env_dither = state[0] >> 16 & 1;
    twin = state[1];
    area_x0 = MAX((s16)state[2], 0);
    area_y0 = MAX((s16)(state[2] >> 16), 0);
    area_x1 = MIN((s16)state[3], TOP_W - 1);
    area_y1 = MIN((s16)(state[3] >> 16), TOP_H - 1);
    aim.known = false;
}

static bool InitLayerTex(Layer* l) {
    if (l->rt) {
        return true;
    }
    if (C3D_TexInitVRAM(&l->tex, LAYER_TEX_W, LAYER_TEX_H, GPU_RGBA5551)) {
        l->rt = C3D_RenderTargetCreateFromTex(&l->tex, GPU_TEXFACE_2D, 0, -1);
        if (!l->rt) {
            C3D_TexDelete(&l->tex);
        }
    }
    if (!l->rt) {
        LOG_ONCE("no memory for a layer");
    }
    return l->rt != NULL;
}

static bool InitLayer(Layer* l) {
    return l->rt || (InitBottom() && InitLayerTex(l));
}

static void ClearLayer(void) {
    static const PVert corners[6] = {
        {.x = 0, .y = 0},
        {.x = LAYER_TEX_W, .y = 0},
        {.x = 0, .y = LAYER_TEX_H},
        {.x = LAYER_TEX_W, .y = 0},
        {.x = LAYER_TEX_W, .y = LAYER_TEX_H},
        {.x = 0, .y = LAYER_TEX_H},
    };
    const DrawState s = {.tex = TEX_NONE};
    Reserve(6);
    ApplyState(&s);
    for (int i = 0; i < 6; i++) {
        varena[vused++] = MakeVtx(&corners[i], false, 0);
    }
    FlushBatch();
}

static void DrawLayer(Layer* l) {
    const GpuState before = SaveGpuState();
    BeginFrame();
    FlushBatch();
    drawing_layer = l;
    OpenTarget(l);
    ClearLayer();
    off_x = off_y = 0;
    aim.known = false;
    mask_set = true; // the alpha that says that a pixel is there
    mask_check = false;
    for (int at = 0; at < l->drawn_used;) {
        u_long* words = (u_long*)&l->drawn[at];
        if (words[0]) {
            at += Draw_PushPrim(words, l->drawn_used - at);
        } else {
            LoadTakenState(&l->drawn[at + 1]);
            at += 1 + (int)STATE_WORDS;
        }
    }
    FlushBatch();
    drawing_layer = NULL;
    BeginFrame();
    OpenTarget(NULL);
    LoadGpuState(&before);
}

int Psyz_3dsBeginLayerOnce(int layer) {
    return Psyz_3dsBeginLayerWide(layer, 0, 0);
}

int Psyz_3dsBeginLayerWide(int layer, int w, int h) {
    if (layer < 0 || layer >= PSYZ_3DS_LAYERS || taking.layer ||
        taking.at_once || !InitLayer(&layers[layer])) {
        return -1;
    }
    const GpuState whole = {.area_x1 = (w ? w : TOP_W) - 1,
                            .area_y1 = (h ? h : TOP_H) - 1,
                            .mask_set = true};
    taking.at_once = true;
    taking.before = SaveGpuState();
    BeginFrame();
    FlushBatch();
    drawing_layer = &layers[layer];
    drawing_layer->stale = true; // the kept list isn't what it shows
    drawing_layer->wide_w = w;
    drawing_layer->wide_h = h;
    OpenTarget(drawing_layer);
    ClearLayer();
    LoadGpuState(&whole);
    return 0;
}

int Psyz_3dsBeginLayer(int layer, const void* from, const void* to) {
    if (layer < 0 || layer >= PSYZ_3DS_LAYERS || taking.layer ||
        taking.at_once || !InitLayer(&layers[layer])) {
        return -1;
    }
    taking.layer = &layers[layer];
    taking.layer->wide_w = 0;
    taking.layer->used = 0;
    taking.from = from;
    taking.to = to;
    if (!from) {
        const GpuState whole = {.area_x1 = TOP_W - 1, .area_y1 = TOP_H - 1};
        taking.before = SaveGpuState();
        LoadGpuState(&whole);
    }
    return 0;
}

int Psyz_3dsEndLayer(void) {
    Layer* l = taking.layer;
    if (taking.at_once) {
        FlushBatch();
        lower_dirty |= drawing_layer->shown;
        above_dirty |= above == drawing_layer - layers;
        drawing_layer = NULL;
        BeginFrame();
        OpenTarget(NULL);
        LoadGpuState(&taking.before);
        taking.at_once = false;
        return 1;
    }
    if (!l) {
        return 0;
    }
    taking.layer = NULL;
    if (!taking.from) {
        LoadGpuState(&taking.before);
    }
    if (!l->stale && l->used == l->drawn_used &&
        (!l->used ||
         !memcmp(l->list, l->drawn, (size_t)l->used * sizeof(u32)))) {
        return 0;
    }
    u32* list = l->list;
    const int room = l->room;
    l->list = l->drawn;
    l->room = l->drawn_room;
    l->drawn = list;
    l->drawn_room = room;
    l->drawn_used = l->used;
    l->stale = false;
    DrawLayer(l);
    lower_dirty |= l->shown;
    above_dirty |= above == l - layers;
    return 1;
}

void Psyz_3dsRedrawLayer(int layer) {
    if (layer >= 0 && layer < PSYZ_3DS_LAYERS) {
        layers[layer].stale = true;
    }
}

void Psyz_3dsShowLayer(int layer, int on, int x, int y) {
    if (layer < 0 || layer >= PSYZ_3DS_LAYERS) {
        return;
    }
    Layer* l = &layers[layer];
    const bool shown = on != 0;
    if (shown != l->shown || (shown && (x != l->x || y != l->y))) {
        l->shown = shown;
        l->x = x;
        l->y = y;
        lower_dirty = true;
    }
}

int Psyz_3dsShowLayerAbove(int layer, int x, int y) {
    if (layer < -1 || layer >= PSYZ_3DS_LAYERS || !top_held) {
        return -1;
    }
    if (layer >= 0 && !held_tex.data &&
        !C3D_TexInitVRAM(&held_tex, HELD_W, HELD_H, GPU_RGBA8)) {
        LOG_ONCE("no memory for a layer on the upper screen");
        return -1;
    }
    above_dirty |= layer != above || x != above_x || y != above_y;
    above = layer;
    above_x = x;
    above_y = y;
    return 0;
}

int Psyz_3dsShowLayerInstead(int layer) {
    if (layer < -1 || layer >= PSYZ_3DS_LAYERS) {
        return -1;
    }
    instead = layer;
    return 0;
}

int Psyz_3dsDrawAbove(
    int x, int y, int w, int h, const unsigned short* pixels) {
    if (!pixels) {
        above_dirty |= above_area.w != 0;
        above_area = (Area){0};
        return 0;
    }
    if (x < 0 || y < 0 || w <= 0 || h <= 0 || x + w > TOP_W || y + h > TOP_H ||
        w > UPPER_MAX_W || !InitBottom()) {
        return -1;
    }
    LoadPanelTex(UPPER_X, 0, w, h, pixels);
    above_area = (Area){x, y, w, h};
    above_dirty = true;
    return 0;
}

void Psyz_3dsGpuResumed(void) { lower_dirty = true; }

int Psyz_VideoStats(PsyzVideoStats* stats) {
    if (!stats || !is_init) {
        return -1;
    }
    memset(stats, 0, sizeof(*stats));
    stats->last_frame_time_us = Psyz_3dsTicksToUs(last_frame_ticks);
    stats->last_draw_time_us = Psyz_3dsTicksToUs(last_draw_ticks);
    stats->target_frame_time_us = 1000000.0 / 60.0;
    stats->total_frames = fs.frames;
    stats->using_driver_vsync = vsync_mode != PSYZ_VSYNC_LIMITLESS;
    return 0;
}

static unsigned char* AllocRgb888(int x, int y, int w, int h) {
    unsigned char* out = malloc((size_t)w * h * 3);
    if (!out) {
        return NULL;
    }
    unsigned char* p = out;
    for (int j = 0; j < h; j++) {
        const u16* row = &shadow[((y + j) & (VRAM_H - 1)) * VRAM_W];
        for (int i = 0; i < w; i++) {
            u16 c = row[(x + i) & (VRAM_W - 1)];
            u8 r = c & 31, g = (c >> 5) & 31, b = (c >> 10) & 31;
            *p++ = (u8)((r << 3) | (r >> 2));
            *p++ = (u8)((g << 3) | (g >> 2));
            *p++ = (u8)((b << 3) | (b >> 2));
        }
    }
    return out;
}

unsigned char* Psyz_VideoAllocCapturedFrame(int* w, int* h) {
    if (!is_init && !InitPlatform()) {
        return NULL;
    }
    Readback(0, 0, VRAM_W, VRAM_H);
    *w = game_w;
    *h = ShownLines();
    if (!display_rgb24) {
        return AllocRgb888(disp_x, disp_y, *w, *h);
    }
    unsigned char* out = malloc((size_t)*w * *h * 3);
    if (!out) {
        return NULL;
    }
    for (int j = 0; j < *h; j++) {
        const u16* row = &shadow[((disp_y + j) & (VRAM_H - 1)) * VRAM_W];
        for (int i = 0; i < game_w * 3; i++) {
            u16 hw = row[(disp_x + i / 2) & (VRAM_W - 1)];
            out[(size_t)j * game_w * 3 + i] = (u8)(i & 1 ? hw >> 8 : hw);
        }
    }
    return out;
}

unsigned char* Psyz_VideoAllocVramDump(int* w, int* h) {
    if (!is_init && !InitPlatform()) {
        return NULL;
    }
    Readback(0, 0, VRAM_W, VRAM_H);
    *w = VRAM_W;
    *h = VRAM_H;
    return AllocRgb888(0, 0, VRAM_W, VRAM_H);
}

int Psyz_VideoSetSoftwareRenderer(int on) { return on ? -1 : 0; }

// ===== wide frames =====

int Psyz_WideSetFrame(int index, int x, int y, int w, int h) {
    if (index < 0 || index >= PSYZ_WIDE_FRAMES || ((x | y) & 15) || w < 0 ||
        w > PSYZ_WIDE_W || h < 0 || h > PSYZ_WIDE_H || x < 0 || y < 0 ||
        x + w > VRAM_W || y + h > VRAM_H || (!is_init && !InitPlatform())) {
        return -1;
    }
    Wide* to = &wide[index];
    const Area old = to->frame;
    if (old.w == w && (!w || (old.x == x && old.y == y && old.h == h))) {
        return 0;
    }
    if (old.w) {
        SyncWide(old.x, old.y, old.x + old.w - 1, old.y + old.h - 1);
        n_wide--;
        to->frame.w = 0;
    }
    aim.known = false;
    if (!w) {
        return 0;
    }
    if (!InitLayerTex(&to->layer)) {
        return -1;
    }
    const bool set = mask_set, check = mask_check;
    mask_set = mask_check = false;
    FillTarget(&to->layer, 0, 0, LAYER_TEX_W, LAYER_TEX_H, 0, 0, 0);
    mask_set = set;
    mask_check = check;
    to->frame = (Area){x, y, w, h};
    n_wide++;
    if (wide_copy_of == index) {
        wide_copy_of = -1;
    }
    WideTakeRect(x, y, w, h);
    return 0;
}

void Psyz_WideSetHook(PsyzWideHook hook) { wide_hook = hook; }

void Psyz_WideSetAreaHook(PsyzWideAreaHook hook) { wide_area_hook = hook; }

void Psyz_WidePrim(const u_long* words, int len) {
    if (aim.hooked && len > 0) {
        PushPrim((u_long*)words, len, (int)(words[0] >> 24) & 0xFF);
    }
}

// Brings wide_copy up to date with a picture between the rows and columns.
static bool CopyWide(int index, float u0, float v0, float u1, float v1) {
    if (!wide_copy.data &&
        !C3D_TexInitVRAM(&wide_copy, LAYER_TEX_W, LAYER_TEX_H, GPU_RGBA5551)) {
        LOG_ONCE("no memory for the copy of a wide frame");
        return false;
    }
    if (wide_copy_of != index) {
        wide_copy_of = index;
        memset(wide_copied, 0, sizeof(wide_copied));
    }
    const int bx0 = CLAMP((int)u0, 0, PSYZ_WIDE_W - 1) / TC_VBLOCK;
    const int bx1 = CLAMP((int)u1, 0, PSYZ_WIDE_W - 1) / TC_VBLOCK;
    const int by0 = CLAMP((int)v0, 0, PSYZ_WIDE_H - 1) / TC_VBLOCK;
    const int by1 = CLAMP((int)v1, 0, PSYZ_WIDE_H - 1) / TC_VBLOCK;
    const u32 columns = (~0u >> (31 - (bx1 - bx0))) << bx0;
    int first = -1, last = -1;
    for (int by = by0; by <= by1; by++) {
        if (columns & ~wide_copied[by]) {
            first = first < 0 ? by : first;
            last = by;
            wide_copied[by] |= columns;
        }
    }
    if (first >= 0) {
        GpuCopy(&wide[index].layer.tex, &wide_copy, bx0 * TC_VBLOCK,
                first * TC_VBLOCK, bx0 * TC_VBLOCK, first * TC_VBLOCK,
                (bx1 - bx0 + 1) * TC_VBLOCK, (last - first + 1) * TC_VBLOCK);
    }
    return true;
}

// A corner of a quad in the target, before its texture coordinates are moved to
// where the GPU samples: see SUBPX.
static Vtx WideCorner(const PsyzWideVertex* c, const Area* from) {
    const float x = c->x + (float)(aim.off_x - wide_draw.offset_x);
    const float y = c->y + (float)(aim.off_y - wide_draw.offset_y);
    Vtx v;
    v.x = (s16)CLAMP(
        floorf((x + (float)wide_draw.x) * SUBPX + 0.5f) + POLY_BIAS_X, -32768,
        32767);
    v.y = (s16)CLAMP(
        floorf((y + (float)wide_draw.y) * SUBPX + 0.5f) + POLY_BIAS_Y, -32768,
        32767);
    v.u = c->u + (float)WideLeft(from);
    v.v = c->v + (float)WideTop(from);
    v.r = ModulateColor(c->r, true);
    v.g = ModulateColor(c->g, true);
    v.b = ModulateColor(c->b, true);
    v.a = TC_ALPHA_OPAQUE;
    return v;
}

// As UvShift.
static void ShiftWideUv(Vtx* a, Vtx* b, Vtx* c) {
    const float bx = (float)(b->x - a->x) / SUBPX;
    const float by = (float)(b->y - a->y) / SUBPX;
    const float cx = (float)(c->x - a->x) / SUBPX;
    const float cy = (float)(c->y - a->y) / SUBPX;
    const float det = bx * cy - cx * by;
    float du = UV_START, dv = UV_START;
    if (det != 0.0f) {
        const float ox = (float)(SUBPX / 2 - POLY_BIAS_X) / SUBPX;
        const float oy = (float)(SUBPX / 2 - POLY_BIAS_Y) / SUBPX;
        const float bu = b->u - a->u, cu = c->u - a->u;
        const float bv = b->v - a->v, cv = c->v - a->v;
        du -= ((bu * cy - cu * by) * ox + (cu * bx - bu * cx) * oy) / det;
        dv -= ((bv * cy - cv * by) * ox + (cv * bx - bv * cx) * oy) / det;
    }
    a->u += du;
    b->u += du;
    c->u += du;
    a->v += dv;
    b->v += dv;
    c->v += dv;
}

int Psyz_WideQuads(int from, const PsyzWideVertex* v, int quads, int how) {
    if (!aim.hooked || from < 0 || from >= PSYZ_WIDE_FRAMES ||
        !wide[from].frame.w) {
        return -1;
    }
    const Area* f = &wide[from].frame;
    DrawState passes[2] = {{0}};
    passes[0].tex = (s8)(TEX_WIDE_PAGE - from);
    if (from == aim.wide && quads > 0) {
        float u0 = v[0].u, v0 = v[0].v, u1 = u0, v1 = v0;
        for (int i = 1; i < quads * 4; i++) {
            u0 = MIN(u0, v[i].u);
            v0 = MIN(v0, v[i].v);
            u1 = MAX(u1, v[i].u);
            v1 = MAX(v1, v[i].v);
        }
        const float left = (float)WideLeft(f), top = (float)WideTop(f);
        BeginFrame();
        if (!CopyWide(from, u0 + left, v0 + top, u1 + left, v1 + top)) {
            return -1;
        }
        passes[0].tex = (s8)(TEX_WIDE_PAGE - PSYZ_WIDE_FRAMES);
    }
    passes[0].dither = (how & PSYZ_WIDE_DITHER) && DitherOn();
    passes[0].set_mask = mask_set;
    passes[0].check_mask = mask_check;
    passes[1] = passes[0];
    passes[0].pass = PASS_NOSTP;
    passes[1].pass = PASS_STP;
    passes[1].blend = how & PSYZ_WIDE_BLEND ? (u8)BlendOf(how) : BLEND_NONE;
    for (int i = 0; i < quads; i++, v += 4) {
        Vtx c[4];
        int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
        for (int j = 0; j < 4; j++) {
            c[j] = WideCorner(&v[j], f);
            const int x = c[j].x >> 4, y = c[j].y >> 4;
            x0 = j ? MIN(x0, x) : x;
            y0 = j ? MIN(y0, y) : y;
            x1 = j ? MAX(x1, x) : x;
            y1 = j ? MAX(y1, y) : y;
        }
        if (!ClipToArea(&x0, &y0, &x1, &y1)) {
            continue;
        }
        Reserve(6 * 2 * 2);
        UseTarget(aim.layer);
        ApplyScissor(aim.x0, aim.y0, aim.x1, aim.y1);
        if (aim.wide >= 0) {
            NoteWideDraw(aim.wide, x0, y0, x1, y1);
        }
        Vtx* out = &varena[vused];
        out[0] = c[0];
        out[1] = c[1];
        out[2] = c[2];
        out[3] = c[1];
        out[4] = c[3];
        out[5] = c[2];
        ShiftWideUv(&out[0], &out[1], &out[2]);
        ShiftWideUv(&out[3], &out[4], &out[5]);
        EndPolygon(passes, 2, 6);
    }
    return 0;
}

// Nothing but the screen shows them.
unsigned char* Psyz_WideAllocCaptured(int index) { return NULL; }
