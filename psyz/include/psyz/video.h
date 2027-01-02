#ifndef PSYZ_VIDEO_H
#define PSYZ_VIDEO_H

/**
 * @file video.h
 * @brief Window, display timing and frame presentation endpoints.
 */

#include <psyz/types.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Psyz_VideoSetResolution: reset draw area to its default behavior */
#define PSYZ_DEFAULT_RESOLUTION ((PsyzSize){0, 0})

/** Maximum accepted internal resolution multiplier */
#define PSYZ_INTERNAL_RES_MAX 8

/** Psyz_VideoSetInternalResolution: 1x in PS1 mode, display scale if native */
#define PSYZ_INTERNAL_RES_AUTO 0

#if !defined(__PSP__) && !defined(__3DS__)
/**
 * Targets without this capability must:
 *   - Implement Psyz_VideoSetInternalResolution as no-op
 *   - Always return 1 for Psyz_VideoGetInternalResolution
 */
#define PSYZ_HAS_INTERNAL_RESOLUTION_SCALE
#endif

typedef enum {
    /**
     * Auto-detect use of driver VSync (default)
     * - Tests monitor refresh rate on initialization (adds ~30ms startup time)
     * - Uses driver VSync if monitor is detected between 57Hz-63Hz
     *   (±5% tolerance). This covers both 59.94Hz (NTSC) and 60Hz
     * - Uses manual limiter otherwise (144Hz, 165Hz, etc.)
     * - Balances performance and accuracy automatically
     */
    PSYZ_VSYNC_AUTO,

    /**
     * Always use driver VSync
     * Pros: Zero CPU overhead and no frame pacing on matching refresh rates
     * Cons: Game will run faster on high refresh monitors
     * Cons: Framerate always matches monitor exactly.
     *   On 60Hz monitor: runs at 60fps instead of NTSC 59.94fps
     *   causing ~1 second drift every ~16.7 minutes of gameplay
     * Real NTSC PSX hardware runs at 59.94Hz (60/1.001)
     *   PAL PSX hardware runs at exactly 50Hz
     * Best when combined with driver control panel frame rate limit
     * IMPORTANT: PAL games (50fps) will run at 60fps on 60Hz monitors without
     *   driver-level limiting, which is incorrect
     */
    PSYZ_VSYNC_ON,

    /**
     * Always use internal manual frame limiter
     * Pros: Precise 59.94fps (NTSC) / 50fps (PAL) matching real hardware
     * Pros: Safe for VRR displays
     * Pros: Consistent timing across all monitor refresh rates
     * Cons: ~6% CPU usage on one core (1ms busy-wait per frame for precision)
     * Cons: May have minor frame pacing variance on non-VRR displays
     */
    PSYZ_VSYNC_OFF,

    /**
     * Disable both driver VSync and the internal frame limiter.
     * Most games will be unplayable with this option, but it's useful for:
     *   - Adapting game on variable framerate using a deltaTime.
     *   - Reproduce gameplay with simulatd input on CI at high speed.
     *   - Measure frame time end-to-end and if game is CPU or GPU bound.
     */
    PSYZ_VSYNC_LIMITLESS,
} PsyzVsyncMode;

typedef enum {
    PSYZ_DITHER_AUTO, /**< let the game decide whether to dither (default) */
    PSYZ_DITHER_OFF,  /**< force dithering always off */
} PsyzDitherMode;

typedef enum {
    PSYZ_ASPECT_DISPLAY, /**< aspect from PS1 H/V display ranges (default) */
    PSYZ_ASPECT_SQUARE,  /**< 1:1 from framebuffer (pixel-perfect) */
} PsyzAspectMode;

typedef struct {
    double last_frame_time_us;       /**< duration of last frame */
    double last_draw_time_us;        /**< render time excluding vsync wait */
    double target_frame_time_us;     /**< target frame time */
    unsigned long long total_frames; /**< total frames rendered */
    int using_driver_vsync;          /**< 1 for VSync, 0 for limiter */
} PsyzVideoStats;

typedef enum {
    PSYZ_ANCHOR_CENTER = 0,   /**< extra space split evenly (default) */
    PSYZ_ANCHOR_LEFT = 1,     /**< left edge, centered vertically */
    PSYZ_ANCHOR_TOP = 2,      /**< top edge, centered horizontally */
    PSYZ_ANCHOR_TOP_LEFT = 3, /**< top-left corner */
} PsyzAnchor;

/**
 * @brief Set the title of the game window
 *
 * Can also be set with psyz_title(<target> <str>) on CMakeLists
 *
 * @param str Window title string, truncated past 255 characters
 */
void Psyz_SetTitle(const char* str);

/**
 * @brief Get the current VSync mode
 *
 * @return current VSync mode
 */
PsyzVsyncMode Psyz_VideoGetVsyncMode(void);

/**
 * @brief Set VSync mode (default: AUTO)
 *
 * @param mode VSync mode to set
 * @return 0 on success, -1 if invalid mode
 */
int Psyz_VideoSetVsyncMode(PsyzVsyncMode mode);

/**
 * @brief Get the current dithering mode
 *
 * @return current dithering mode
 */
PsyzDitherMode Psyz_VideoGetDitheringMode(void);

/**
 * @brief Set dithering mode (default: AUTO)
 *
 * @param mode Dithering mode to set
 * @return 0 on success, -1 if invalid mode
 */
int Psyz_VideoSetDitheringMode(PsyzDitherMode mode);

/**
 * @brief Draw everything on the CPU, as the PS1 does (default: off)
 *
 * Blending, dithering and the mask bit work on 15-bit pixels like the PS1's,
 * where the GPU renderer has 8 bits a channel. A few pixels on the edges of
 * lines and of shrunk textures can still differ. It is slow, and draws at the
 * native resolution only: use it as the reference for another renderer. Call
 * it before the program draws anything; VRAM starts black.
 *
 * @param on 1 to draw in software, 0 to draw on the GPU
 * @return 0 on success, -1 if this platform or backend has no software renderer
 */
int Psyz_VideoSetSoftwareRenderer(int on);

/**
 * @brief Get the current aspect mode
 *
 * @return current aspect mode
 */
PsyzAspectMode Psyz_VideoGetAspectMode(void);

/**
 * @brief Select how the presented aspect ratio is determined
 *
 * DISPLAY: use the game horizontal/vertical display (display sync) ranges,
 *   so different game resolutions present at the intended physical proportions.
 *   This is the accurate and default behaviour, originally intended to control
 *   the beam range of a CRT display. This is not pixel-perfect.
 * SQUARE: present framebuffer pixels 1:1, ignoring sync ranges. This presents
 *   the game pixel-perfect to the display at the cost of intent-accuracy.
 *
 * @param mode Aspect mode to set
 * @return 0 on success, -1 if invalid mode
 */
int Psyz_VideoSetAspectMode(PsyzAspectMode mode);

/**
 * @brief Physical display size in pixels
 *
 * - PC: either the window size, or the value set in Psyz_VideoSimulateDisplay
 * - PSP: always 480x272
 *
 * @return display size in pixels
 */
PsyzSize Psyz_VideoGetDisplaySize(void);

/**
 * @brief Mock custom display size to emulate a specific console
 *
 * PC shows the simulated display scaled inside the window. Useful when testing
 * a game on different resolutions without targeting a specific console.
 * PSYZ_VIDEO_DISPLAY env var can also be used (e.g. 480x272).
 * Set size to 0x0 to reset to the default behavior.
 *
 * @param size display size in pixels
 * @return 0 on success, -1 if invalid or not supported
 */
int Psyz_VideoSimulateDisplay(PsyzSize size);

/**
 * @brief Set a custom output resolution
 *
 * Psyz_VideoSetResolution(Psyz_VideoGetDisplaySize()) will effectively match
 * the game's resolution with the native display. Setting anything higher is
 * undefined behavior. Setting a resolution smaller than the display will give
 * black bars around the output image. Setting a size of 0x0 will revert to its
 * default behavior.
 *
 * @return 0 on success, -1 on invalid size or when the target cannot do it
 */
int Psyz_VideoSetResolution(PsyzSize size);

/**
 * @brief Choose where the PS1 framebuffer sits inside the canvas
 *
 * @return 0 on success, -1 if invalid
 */
int Psyz_VideoSetAnchor(PsyzAnchor anchor);

/** @brief Get the current anchor */
PsyzAnchor Psyz_VideoGetAnchor(void);

/**
 * @brief Visible canvas in game coordinates, the framebuffer top-left is 0,0
 *
 * This is the function you want to use to adjust your game based on the
 * display resolution of the targeted window or console. The returned value has
 * the coordinates of what parts of the game will be rendered in relation of
 * the chosen anchor. Resolution and aspect ratio are also evaluated.

 * Examples:
 * - Game resolution 320x240
 *   Display         480x272
 *   Resolution set  480x272
 *   Anchor          Center
 *   Aspect ratio    Display
 *   Draw area is:   -80,-16,400,256
 * - Game resolution 320x240
 *   Display         480x272
 *   Resolution set  400x240
 *   Anchor          TopLeft         <--- top-left anchor allows you to avoid
 *   Aspect ratio    Display              working on negative coordinates, so
 *   Draw area is:   0,0,400,240          sx,sy will start from 0.
 * - Game resolution 256x240
 *   Display         480x272
 *   Resolution set  480x240
 *   Anchor          Center
 *   Aspect ratio    Display         <--- at 256x240, draw area is 384x240
 *   Draw area is:   -64,0,320,240        due to the aspect ratio correction.
 * - Game resolution 256x240
 *   Display         480x272
 *   Resolution set  480x240
 *   Anchor          Center
 *   Aspect ratio    Square          <--- Square match display resolution, but
 *   Draw area is:   -112,0,368,240       aspect ratio will look different.
 */
PsyzRect Psyz_VideoGetDrawArea(void);

/**
 * @brief Set the internal rendering resolution multiplier (default: AUTO)
 *
 * Internally multiplies horizontal and vertical resolution, giving 3D
 * geometry more sub-pixel precision (smoother edges, less shimmer).
 * Safe to call at runtime; the change applies on the next presented frame
 * without needing to restart the game.
 *
 * A target may define PSYZ_HAS_INTERNAL_RESOLUTION_SCALE if the internal
 * resolution multiplier is supported. This is useful to hide or remove any
 * scaling functionality from the front-end / UI.
 *
 * @param multiplier PSYZ_INTERNAL_RES_AUTO, or 1 to PSYZ_INTERNAL_RES_MAX
 * @return 0 on success, -1 if multiplier > PSYZ_INTERNAL_RES_MAX
 */
int Psyz_VideoSetInternalResolution(unsigned multiplier);

/**
 * @brief Get the current internal resolution multiplier
 *
 * @return current multiplier (>= 1)
 */
unsigned Psyz_VideoGetInternalResolution(void);

/**
 * @brief Synchronize with vertical blank
 *
 * Synchronize with the refresh rate mode set in Psyz_VideoSetVsyncMode.
 * The interface is very similar to libetc VSync.
 *
 * @param mode Synchronization mode:
 *             - 0: Present and wait for the next vertical blank
 *             - 1: Return immediately (non-blocking)
 *             - n > 1: Present and wait until n vertical blanks have
 *               passed since the previous blocking call
 *             - Negative: Return immediately (non-blocking)
 * @return Simulates the SDK VSync return values as closely as possible.
 */
int Psyz_VideoVSync(int mode);

/**
 * @brief Get frame timing statistics
 *
 * @param stats Output structure to fill
 * @return 0 on success, -1 if stats is NULL or platform not initialized
 */
int Psyz_VideoStats(PsyzVideoStats* stats);

/**
 * @brief Get frame output as a byte array
 *
 * This function is very slow.
 *
 * @param w Output frame width
 * @param h Output frame height
 * @return NULL on failure, or RGB888 buffer to be destroyed with free(ptr)
 */
unsigned char* Psyz_VideoAllocCapturedFrame(int* w, int* h);

/**
 * @brief Dump the whole video memory plane as RGB888
 *
 * @param w Output VRAM width
 * @param h Output VRAM height
 * @return NULL on failure, or RGB888 buffer to be destroyed with free(ptr)
 */
unsigned char* Psyz_VideoAllocVramDump(int* w, int* h);

/** Wide frames: how many there can be at a time, and the size of each */
#define PSYZ_WIDE_FRAMES 4
#define PSYZ_WIDE_W 400
#define PSYZ_WIDE_H 240

/** @brief What the primitives that a wide frame gets are drawn with */
typedef struct {
    int index;                              /**< Psyz_WideSetFrame's, or -1 */
    int x, y, w, h;                         /**< the frame in VRAM */
    int left, top;                          /**< where it is in the picture */
    int offset_x, offset_y;                 /**< the drawing offset, in VRAM */
    int area_x0, area_y0, area_x1, area_y1; /**< the area, inclusive */
    unsigned int tpage; /**< what sprites have: the word of a DR_TPAGE */
} PsyzWideDraw;

/**
 * @brief Sees a primitive before a wide frame gets it
 *
 * It may draw more of its own first with Psyz_WidePrim and Psyz_WideQuads.
 *
 * @param words The primitive's GP0 words
 * @param len How many words follow in its packet at most, its own included
 * @param draw What it is drawn with
 * @return 1 when it has drawn all there is to draw, else 0
 */
typedef int (*PsyzWideHook)(
    const u_long* words, int len, const PsyzWideDraw* draw);

/** @brief A corner of Psyz_WideQuads */
typedef struct {
    float x, y;            /**< in the frame that is drawn */
    float u, v;            /**< in the frame that it samples */
    unsigned char r, g, b; /**< 128 leaves the colour as it is */
} PsyzWideVertex;

/** Psyz_WideQuads: how they are drawn. The blend mode (0 to 3) is added */
#define PSYZ_WIDE_BLEND 4
#define PSYZ_WIDE_DITHER 8

/**
 * @brief Draw a frame of VRAM as the middle of a larger picture
 *
 * What is drawn with the drawing area inside the frame goes to a picture of
 * PSYZ_WIDE_W by PSYZ_WIDE_H pixels, one for one, with the frame in its middle.
 * Where the area ends at an edge of the frame it goes on to the picture's edge.
 * An area that ends below the frame counts as well, but what it has there
 * beyond the picture is lost. So do fills, and copies from one wide frame to
 * the same place in the other. The picture starts black.
 *
 * VRAM has the frame's own pixels whenever something reads them. The 3DS shows
 * the larger picture when the display area is the frame. On a PC it needs the
 * software renderer, and is only there for Psyz_WideAllocCaptured.
 *
 * Setting a frame again as it is changes nothing. Of two wide frames at the
 * same place the one with the higher index gets what is drawn.
 *
 * @param index 0 to PSYZ_WIDE_FRAMES - 1
 * @param x Its left edge, a multiple of 16
 * @param y Its top edge, a multiple of 16
 * @param w Its width, or 0 for no such frame, as at first
 * @param h Its height
 * @return 0 on success, -1 if it can't be, or there is no memory for it
 */
int Psyz_WideSetFrame(int index, int x, int y, int w, int h);

/** @brief Call this for each primitive that a wide frame gets, or NULL */
void Psyz_WideSetHook(PsyzWideHook hook);

/**
 * @brief Sees a drawing area (inclusive) that is in no wide frame
 *
 * It can make one of it with Psyz_WideSetFrame, for a program that draws its
 * scene elsewhere first, to use as a texture.
 */
typedef void (*PsyzWideAreaHook)(int x0, int y0, int x1, int y1);

/** @brief Call this when something is drawn with such an area, or NULL */
void Psyz_WideSetAreaHook(PsyzWideAreaHook hook);

/**
 * @brief From a hook: draw a primitive to the larger picture alone
 *
 * @param words Its GP0 words, with the drawing offset still to be added
 * @param len How many there are
 */
void Psyz_WidePrim(const u_long* words, int len);

/**
 * @brief From a hook: draw quads with a wide frame's picture as their texture
 *
 * As the PS1 draws a polygon from a 15-bit page, but the coordinates can lie
 * outside of either frame, as far as the picture goes.
 *
 * @param from The frame they sample. It can be the one that is drawn
 * @param v Four corners each, in the order of a POLY_FT4
 * @param quads How many
 * @param how The blend mode with PSYZ_WIDE_BLEND, PSYZ_WIDE_DITHER, or 0
 * @return 0 on success, -1 when that frame isn't wide
 */
int Psyz_WideQuads(int from, const PsyzWideVertex* v, int quads, int how);

/**
 * @brief Get a wide frame's picture as RGB888, PSYZ_WIDE_W by PSYZ_WIDE_H
 *
 * @param index The frame, or -1 for the one that the display area is
 * @return NULL if there is none, or a buffer to be destroyed with free(ptr)
 */
unsigned char* Psyz_WideAllocCaptured(int index);

/** @brief What the lower screen of the 3DS shows */
typedef enum {
    /** The log and the renderer's statistics (default). The renderer leaves the
     * screen alone. */
    PSYZ_3DS_LOWER_LOG,
    /** The panel, a picture that the program draws */
    PSYZ_3DS_LOWER_PANEL,
    /** The PS1's display, over the panel */
    PSYZ_3DS_LOWER_DISPLAY,
} Psyz3dsLowerScreen;

/**
 * @brief Choose what the lower screen shows from the next VSync on
 *
 * The upper screen always shows the PS1's display, unless
 * Psyz_3dsHoldUpperScreen is on.
 *
 * Only the 3DS backend has this function and the ones below it that start with
 * Psyz_3ds.
 *
 * @param mode The new mode
 * @return 0 on success, -1 if there is no memory for it
 */
int Psyz_3dsSetLowerScreen(Psyz3dsLowerScreen mode);

/**
 * @brief Keep the upper screen's last picture there, at half brightness
 *
 * @param on 1 to keep it. After 0 the upper screen shows the PS1's display
 * again as soon as that is enabled (SetDispMask).
 */
void Psyz_3dsHoldUpperScreen(int on);

/**
 * @brief Set where PSYZ_3DS_LOWER_DISPLAY shows the PS1's display
 *
 * The display is scaled to that rectangle of the 320x240 screen. It takes all
 * of the screen without this call.
 */
void Psyz_3dsSetLowerArea(int x, int y, int w, int h);

/**
 * @brief Draw a part of the panel, which is black at first
 *
 * It takes a while, so it is for a panel that rarely changes.
 *
 * @param x Left edge of the part, on the 320x240 panel
 * @param y Top edge
 * @param w Width
 * @param h Height
 * @param pixels Its pixels, row by row, in the PS1's 15-bit format
 * @return 0 on success, -1 if the part isn't inside the panel or there is no
 * memory for it
 */
int Psyz_3dsLoadPanel(int x, int y, int w, int h, const unsigned short* pixels);

/**
 * @brief Draw a picture over the one that Psyz_3dsHoldUpperScreen keeps
 *
 * It stays there until the upper screen shows the PS1's display again, or
 * another picture is drawn over it. It takes a while, like Psyz_3dsLoadPanel.
 *
 * @param x Left edge, on the 400x240 screen
 * @param y Top edge
 * @param w Width, at most 192
 * @param h Height
 * @param pixels Its pixels, row by row, in the PS1's 15-bit format
 * @return 0 on success, -1 if the picture is too large or outside the screen,
 * the upper screen isn't kept, or there is no memory for it
 */
int Psyz_3dsDrawUpper(int x, int y, int w, int h, const unsigned short* pixels);

/**
 * @brief Write the log and the statistics to memory, not to the lower screen
 *
 * Call it before showing anything else there. The program can then copy the
 * pixels to the screen when it wants to show them.
 *
 * @param pixels 240x320 RGB565 pixels as libctru's framebuffers have them:
 * columns from the left, each from the bottom up. It must stay valid.
 */
void Psyz_3dsSetLogBuffer(unsigned short* pixels);

/** Pictures that go over the panel on the lower screen, the last one on top, or
 * over what the upper one keeps */
#define PSYZ_3DS_LAYERS 4

/**
 * @brief Send primitives to a layer, and not to VRAM
 *
 * Until Psyz_3dsEndLayer, the layer takes the primitives of the display lists
 * whose packets are in memory from `from` on and before `to`: the windows that
 * belong on the lower screen, out of a list with the scene in it. The rest is
 * drawn as always. The layer takes everything when `from` is NULL, for a
 * display list of its own. Such a list starts with the GPU's state as after
 * ResetGraph, and what it changes there is undone after it.
 *
 * A layer is 400x240 pixels, of which the lower screen shows the left 320, and
 * nothing is drawn where it has no primitives.
 * The drawing offset doesn't count in it: a primitive goes where its own
 * coordinates say, whichever of its two buffers the program draws. Textures and
 * CLUTs come from VRAM.
 *
 * @param layer 0 to PSYZ_3DS_LAYERS - 1
 * @param from Start of the packets, or NULL
 * @param to Their end
 * @return 0 on success, -1 if there is no memory for it or a layer is open
 */
int Psyz_3dsBeginLayer(int layer, const void* from, const void* to);

/**
 * @brief Draw to a layer at once, until Psyz_3dsEndLayer
 *
 * Like Psyz_3dsBeginLayer without a range, but the primitives aren't kept to
 * see whether they are the same as before. For a picture that never is.
 *
 * @param layer 0 to PSYZ_3DS_LAYERS - 1
 * @return 0 on success, -1 if there is no memory for it or a layer is open
 */
int Psyz_3dsBeginLayerOnce(int layer);

/**
 * @brief The same, with the layer as the larger picture of a wide frame
 *
 * The frame is at (0, 0) for what is drawn, and in the middle of the layer
 * (Psyz_WideSetFrame). The hook sees the primitives, with an index of -1.
 *
 * @param layer 0 to PSYZ_3DS_LAYERS - 1
 * @param w The frame's width
 * @param h Its height
 * @return 0 on success, -1 if there is no memory for it or a layer is open
 */
int Psyz_3dsBeginLayerWide(int layer, int w, int h);

/**
 * @brief End what Psyz_3dsBeginLayer began
 *
 * The layer is drawn now, but only if its primitives aren't the same as the
 * last time. With none, it is empty.
 *
 * @return 1 if it was drawn, else 0
 */
int Psyz_3dsEndLayer(void);

/**
 * @brief Have the next Psyz_3dsEndLayer draw the layer in any case
 *
 * For when a texture or a CLUT has changed in VRAM: the comparison only sees
 * the primitives.
 */
void Psyz_3dsRedrawLayer(int layer);

/**
 * @brief Show a layer on the lower screen, or hide it, as at first
 *
 * It shows in the modes PSYZ_3DS_LOWER_PANEL and PSYZ_3DS_LOWER_DISPLAY.
 *
 * @param layer The layer
 * @param on 1 to show it
 * @param x Where its left edge goes
 * @param y Where its top edge goes
 */
void Psyz_3dsShowLayer(int layer, int on, int x, int y);

/**
 * @brief Show a layer over the picture that Psyz_3dsHoldUpperScreen keeps
 *
 * One layer at a time. The kept picture shows through where the layer has
 * nothing, and is there again without it. A picture from Psyz_3dsDrawUpper
 * belongs to it. The first call takes 512 KB of video memory.
 *
 * @param layer The layer, or -1 for none
 * @param x Where its left edge goes
 * @param y Where its top edge goes
 * @return 0 on success, -1 if there is no such layer, the upper screen isn't
 * kept, or there is no memory for it
 */
int Psyz_3dsShowLayerAbove(int layer, int x, int y);

/**
 * @brief Show a layer on the upper screen in place of the PS1's display area
 *
 * For a picture of the program's own between two of the game's. As much of the
 * layer shows, from its corner on, as the display area is large, and in the
 * same place, or all of it when it is wide (Psyz_3dsBeginLayerWide). It has no
 * effect while the upper screen keeps its picture (Psyz_3dsHoldUpperScreen), or
 * the display is off.
 *
 * @param layer The layer, or -1 for the display area again
 * @return 0 on success, -1 if there is no such layer
 */
int Psyz_3dsShowLayerInstead(int layer);

/**
 * @brief Show the PS1's display area on the upper screen now
 *
 * VSync does so when the program calls it next, which can be more than a
 * vblank from now if it has work to do first. This doesn't wait for a vblank.
 */
void Psyz_3dsPresentNow(void);

/**
 * @brief Draw a picture for the upper screen now, and show it at a later vblank
 *
 * As with Psyz_3dsShowLayerInstead, but it shows at that vblank also when the
 * program is busy then, or at the first one after the GPU is done with it. From
 * now on VSync leaves the upper screen alone, until Psyz_3dsPresentNow or
 * Psyz_3dsForgetLater. The first call takes 563 KB of linear memory.
 *
 * @param layer The layer that it shows, which can be drawn to again after this
 * @param vblank The first one that has it, as VSync(-1) counts them. What
 * Psyz_3dsPresentNow shows is there from VSync(-1) + 1 on
 * @return 0 on success, -1 if there is no memory for it, nothing was drawn to
 * the layer, the upper screen keeps its picture or the display is off
 */
int Psyz_3dsPresentLater(int layer, unsigned int vblank);

/**
 * @brief Have the next VSync draw the upper screen again, as usual
 *
 * @return How many vblanks after its time Psyz_3dsPresentLater's picture was
 * there, or -1 if there was none or it didn't show
 */
int Psyz_3dsForgetLater(void);

/** What the upper screen's last picture looks like (Psyz_3dsSeeUpper). */
typedef struct {
    int x, y;           // where in VRAM it came from
    int most, mean;     // its brightness, 0 to 255, at some places of it
    int sides;          // the most to its left, where the sides are
    int hidden;         // Psyz_3dsHideUpper kept it from the screen
    int next_x, next_y; // where the one comes from that the next VSync shows
    int vertices, calls, flushes; // that its frame took
    int commands;       // how full the command buffer was, in per cent
    const void* pixels; // which of the framebuffers it is in
} Psyz3dsUpper;

/**
 * @brief Look at the picture that the last VSync gave the upper screen
 *
 * It reads a few pixels from the framebuffer itself, after every step that the
 * GPU takes. It waits for the GPU to be done with them, as the next drawing
 * would.
 *
 * @return 0, or -1 when that VSync didn't draw the upper screen. next_x and
 * next_y are set in either case
 */
int Psyz_3dsSeeUpper(Psyz3dsUpper* out);

/**
 * @brief Leave the upper screen as it is at the next VSync
 *
 * The picture is drawn all the same, for Psyz_3dsSeeUpper to look at. The first
 * call takes 281 KB of linear memory.
 */
void Psyz_3dsHideUpper(void);

/**
 * @brief Whether VRAM is black where the next VSync's picture comes from
 *
 * It reads that back from the GPU, which takes some milliseconds.
 *
 * @return 1 or 0, or -1 when the picture doesn't come from there alone
 */
int Psyz_3dsIsDisplayBlack(void);

/** For tests of what looks for lost pictures: lose every other one. */
enum {
    PSYZ_3DS_LOSE_NONE,
    PSYZ_3DS_LOSE_LAST_STEP, // isn't drawn to the screen, from VRAM x > 0
    PSYZ_3DS_LOSE_IN_VRAM    // is cleared in VRAM before that, at VRAM x 0
};
void Psyz_3dsLoseUpper(int how);

/**
 * @brief Fill what the picture leaves free on the upper screen
 *
 * It gets the picture's own edges, mirrored and so much blurred that nothing
 * in them can be made out. It follows the picture's fades and flashes, but
 * takes a few vblanks to follow what is smaller. It is black where the picture
 * is black, without a display, and at first. Nothing is drawn with both at 0.
 *
 * @param inner Its brightness beside the picture, 255 for the picture's own
 * @param outer Its brightness at the screen's edges
 * @return 0 on success, -1 if there is no memory for it
 */
int Psyz_3dsSetSides(int inner, int outer);

/**
 * @brief Have the next picture change the sides at once
 *
 * For a cut to another scene.
 */
void Psyz_3dsCutSides(void);

/** @brief The part of the 400x240 upper screen that the picture covers */
PsyzRect Psyz_3dsUpperArea(void);

/**
 * @brief Draw a picture over the layer that Psyz_3dsShowLayerAbove shows
 *
 * For something that changes often in front of a layer that doesn't, and that
 * the program has drawn itself. What is below shows through where a pixel is 0.
 * It shows only while there is such a layer, and its pixels share memory with
 * Psyz_3dsDrawUpper's, so a program uses one of the two at a time.
 *
 * @param x Left edge, on the 400x240 screen
 * @param y Top edge
 * @param w Width, at most 192
 * @param h Height
 * @param pixels Its pixels, row by row, in the PS1's 15-bit format, all but
 * those that are 0 with the STP bit; or NULL to take the picture away
 * @return 0 on success, -1 if the picture is too large or outside the screen,
 * or there is no memory for it
 */
int Psyz_3dsDrawAbove(int x, int y, int w, int h, const unsigned short* pixels);

#ifdef __cplusplus
}
#endif

#endif
