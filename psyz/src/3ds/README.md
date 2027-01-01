# New Nintendo 3DS backend

PSY-Z on the New 3DS family, as a Homebrew Launcher `.3dsx`. The backend drives
libctru, citro3d and NDSP directly; it does not use SDL. Its layout mirrors
`src/psp/`.

| File | What it does |
| --- | --- |
| `3ds.cmake` | Toolchain shim over devkitPro's `3DS.cmake`. Turns `PSYZ_ARENA_TAG` on and provides `psyz_3ds_title` (SMDH plus `.3dsx`, with an optional romfs). |
| `3ds_os.c` | Start-up, the PS1 RAM arena, threads, locks, bells, time, HOME and power handling. |
| `3ds_log.c` | `psyz_log` to the bottom screen, the debugger (`svcOutputDebugString`) and `psyz.log`. |
| `3ds_file.c` | `psyz_open` and the rest on `sdmc:/`, with relative paths falling back to `romfs:/`. Memory card and CD files work as on Unix. |
| `3ds_input.c` | HID to libpad: buttons, Circle Pad, C-stick, ZL/ZR. |
| `3ds_audio.c` | The software SPU (`psyz_spu.c`) on its own thread, played through one NDSP channel. |
| `3ds_gpu.c`, `3ds_gpu.v.pica` | The citro3d renderer behind `draw.h` and the video API. |
| `3ds_texcache.c/.h` | The renderer's CPU side, without libctru: tiling, texel formats, page decoding and the page cache. Host-tested by `tests/test_3ds_texcache.c`. |
| `3ds_misc.c` | Stubs for PC-only functions (window, debug server, modules). |
| `3ds_ctru.h` | Includes libctru next to PSY-Z headers (both define `s32` and `u32`). |

## Building

You need devkitPro with the `3ds-dev` group (devkitARM, libctru, citro3d,
picasso, 3dsxtool). `3ds.cmake` uses `$DEVKITPRO`, or `/opt/devkitpro` when
that is unset.

```sh
# a sample
cmake -G Ninja -DCMAKE_TOOLCHAIN_FILE=$PWD/psyz/src/3ds/3ds.cmake \
      -S samples/gpu_shapes -B build/3ds-shapes
cmake --build build/3ds-shapes           # -> build/3ds-shapes/shapes.3dsx

# the test suite
make -C psyz test-3ds                    # -> psyz/tests/psyz_tests_3ds.3dsx
```

Every executable that links `psyz` gets a `.3dsx`. `psyz_title()` sets its
name; samples that never call it are named after their target. The imgui
sample needs SDL and OpenGL and is not built.

## Running

**Hardware.** Copy the `.3dsx` to `sdmc:/3ds/` and start it from the Homebrew
Launcher. You can also send it from the Homebrew Launcher's network loader
(press Y):

```sh
3dslink -s build/3ds-shapes/shapes.3dsx              # -s: stdout comes back
ZTEST_3DS_ADDRESS=192.168.1.20 make -C psyz test-3ds-hw   # the test suite
```

**Emulator.** Azahar loads a `.3dsx` directly (File > Load File). Its HLE DSP
needs no firmware. Use the New 3DS model so that core 2 and the 804 MHz clock
are emulated. `tools/3ds/run.sh` runs a `.3dsx` in Azahar under Docker,
without a display, and prints the program's debug log; stdout is mirrored
there line by line, as well as on the bottom screen.

```sh
tools/3ds/run.sh -t 30 -i "wait 20; shot shapes" build/3ds-shapes/shapes.3dsx
make -C psyz test-3ds-emu                # the test suite, through zrunner
```

The emulator gives a `.3dsx` no arguments, so `test-3ds-emu` always runs the
whole suite.

**Audio on hardware** needs the DSP firmware at `sdmc:/3ds/dspfirm.cdc`, dumped
with DSP1. Without it the game runs silent and logs why.

**Data folder.** This is the `.3dsx`'s own folder on the SD card. A `.3dsx`
sent with 3dslink has no folder there and uses `sdmc:/psyz/`. Memory cards
(`bu00/`, `bu10/`) and CD images are read and written relative to it. A
relative path missing on the SD card is looked up in the romfs.

**Controls.** Positions match the PS1 pad: X is triangle, B is cross, Y is
square, A is circle. L and R are L1 and R1, ZL and ZR are L2 and R2. The
Circle Pad and C-stick are the analogue sticks. A program can give another
table of buttons with `Psyz_3dsSetButtons`.

**The bottom screen.** A program can take it over with
`Psyz_3dsSetLowerScreen`: for a panel of its own (`Psyz_3dsLoadPanel`), or for the
PS1's display on top of the panel. `Psyz_3dsHoldUpperScreen` keeps the top
screen's last picture there meanwhile, at half brightness. The log can go to
memory instead (`Psyz_3dsSetLogBuffer`). A panel that doesn't change is drawn
once. Without these calls the bottom screen shows the log and the statistics.

**Layers.** `Psyz_3dsBeginLayer` sends primitives to a transparent picture over
the panel instead of VRAM: all of a display list, or the packets from one
address to another, such as a game's windows out of a list with its scene. The
layer keeps those primitives as words, and `Psyz_3dsEndLayer` only draws them
when they differ from the ones that it shows. A layer takes 256 KB of video
memory, from the first use on. `Psyz_3dsShowLayerAbove` shows one on the top
screen, over the picture that is kept there, with 512 KB more for a copy of that
picture.
`Psyz_3dsShowLayerInstead` shows one there in place of the display area, for a
picture of the program's own between two of the game's. `Psyz_3dsBeginLayerOnce`
draws to a layer at once and keeps nothing, for such a picture that is never the
same twice.

**Pictures at their own time.** VSync puts the display area on the top screen, so
a game that flips and then works for two vblanks shows its picture late.
`Psyz_3dsPresentNow` shows it at once. `Psyz_3dsPresentLater` draws a layer into a
framebuffer of its own right away, and a thread shows it at the vblank that it is
for, whatever the game is doing then. So pictures come evenly as long as all the
work for them fits in the time that they last. Its two framebuffers take 563 KB of
linear memory, from the first use on.

**The sides.** `Psyz_3dsSetSides` fills what the picture leaves free on the top
screen with the picture's own edges, mirrored and much blurred. At each VSync the
GPU shrinks the picture to 64x32, blurs that, and has the last sides follow it at
a limited pace, for each VSync. (That was simpler with the blend equations MIN and MAX, but
Azahar 2127.1 applies those one draw late with OpenGL.) The three small textures
take 24 KB of video memory, from the first use on. `Psyz_3dsCutSides` is for a
cut to another scene, and `Psyz_3dsUpperArea` tells which part of the screen the
picture covers.

**Wide frames.** `Psyz_WideSetFrame` has a frame of VRAM, such as one of a game's
two buffers, drawn as the middle of a 400x240 picture, one pixel for one: what the
game draws past the frame's edges shows, and the picture covers the whole top
screen. Each primitive is drawn once, to that picture. Its middle is copied to VRAM
when something reads it there (a texture page, `MoveImage`, `StoreImage`), and only
the 16x16 blocks that were drawn since. What a game ends at the frame's edge on
purpose, such as a flash over the screen, is the program's to carry on: it sees
every primitive first (`Psyz_WideSetHook`), and can add others, also ones that
sample a wide picture (`Psyz_WideQuads`). Each frame takes 256 KB of video memory,
and as much again the first time that a picture is drawn to itself.
`Psyz_3dsBeginLayerWide` makes a layer of that kind. On a PC the software renderer
draws such pictures too, beside the frame in VRAM, so that the two can be compared.

**HOME and sleep.** HOME opens the HOME Menu at the game's next VSync; closing
the program from there ends it. While the HOME Menu is open or the console
sleeps, no time passes for the PS1: the root counters and the vblank
interrupt stop, so the game's callbacks don't run, and they carry on where
they stopped when it comes back. The log says how long it was away. A game
that doesn't call VSync (a long load) doesn't answer HOME until it does.
`Psyz_3dsPause` stops that clock too, for a program that has something to
finish before it lets the console sleep.

## Memory and the arena

The PS1 24-bit primitive tag needs the arena at a 16 MiB aligned address.
libctru maps the application heap at `0x08000000`. `3ds_os.c` wraps
`__system_allocateHeaps`, using `-Wl,--wrap` from `psyz/CMakeLists.txt`. The
arena takes the first `PSYZ_ARENA_SIZE` bytes of the heap before argv, the
main thread stack or malloc touch it. Nothing is wasted and no
`posix_memalign` is needed. The start-up log prints where the arena is.

The program image (`.data`, `.bss`) is loaded at `0x00100000`, below 16 MiB.
A pointer to a static primitive therefore reads like a valid 24-bit offset.
Debug builds declare the image range with `Psyz_ArenaSetHostRange`. The
allocator then skips those offsets, and `setaddr` and `nextPrim` fault on
them instead of silently linking into the arena. This costs the arena that
many bytes in debug builds; release builds are unchanged.

## How the renderer works

* **One render target for all of VRAM.** The whole 1024x512 PS1 VRAM is one
  RGBA5551 render target in VRAM, drawn at 1x. PS1 colours map onto it bit
  for bit, and its alpha bit is the PS1 mask bit. The display area is scaled
  onto the 400x240 top screen at VSync: 4:3 by default, or square pixels with
  `PSYZ_ASPECT_SQUARE`. A 320x240 game shows 1:1 with nearest filtering;
  other sizes are filtered bilinearly. A display with fewer lines
  (`DISPENV.screen.h`) shows that many, with a border above and below.
* **Textures are decoded on the CPU.** The PICA200 has no paletted textures
  and no fragment shader, so 4-bit and 8-bit pages are expanded through their
  CLUT on the CPU. The page, depth, CLUT and texture window form the key, and
  each page becomes 256x256 RGBA8 texels, a quarter of a texture. Pages are decoded lazily in
  32x32 blocks, only where primitives sample, into cached slots: up to 64,
  as many as fit while 4 MiB of linear memory stays free for the game. The alpha
  channel holds the texel's class: transparent, opaque or semi-transparent
  (STP). This is the PSP backend's design (`psp_gpu.c`).
* **Cache invalidation.** VRAM is tracked in 16x16 blocks. LoadImage,
  ClearImage, MoveImage and every draw bump the version of the blocks they
  touch. Each 32x32 block of a cached page is checked on its own: when what it
  was decoded from has a newer version, its texels and CLUT are hashed, and it is
  decoded again only if the hash changed. Games upload the same CLUTs every
  frame. If a draw of the current frame still samples the old texels, the page
  moves to another slot.
* **CPU shadow of VRAM.** The CPU keeps a shadow copy of VRAM, and either copy
  of a 16x16 block may be ahead of the other. Transfers write the shadow only.
  A block goes up to the render target through a staging texture when something
  is drawn over it or it is shown, so textures and CLUTs that only the decoder
  reads never do, and many small LoadImages over one picture go up together.
  Whole pixel rows written over a block that the GPU has drawn wait too; a
  narrower write to such a block goes up at once. Draws put the GPU ahead.
  StoreImage, frame capture, 24-bit display and decoding a 4-bit or 8-bit page
  or a CLUT that was drawn into read those blocks back: submit the frame, wait
  for the GPU, and DMA the target to linear memory.
* **Drawn pixels as a source.** MoveImage of drawn pixels is a texture copy
  inside video memory, queued between the draws around it (on multiples of 8;
  otherwise it reads back). A 15-bit page that was drawn into is copied the same
  way to a second 1024x512 texture and sampled there, since the GPU can't sample
  what it draws to. That texture has no alpha classes, so the combiner works out
  which texels are transparent, and every primitive takes two passes. One copy
  takes a whole picture: games draw it in strips with a page each. With a texture
  window or the mask check on, the page is read back and decoded.
* **The right edge of VRAM.** The PICA200 drops a triangle whole that has a
  corner too far to the right of the target, and Azahar draws it. Polygons are
  cut there, and copies and fills that end at x 1024 get their last column on
  its own. Compile psyz with `PSYZ_3DS_LIKE_CONSOLE` defined to have such
  triangles dropped in Azahar too.
* **Fixed-function emulation.** Semi-transparency, the mask bit, dithering
  and texture modulation are built from the texture combiner, the alpha test
  and blending. See the comments in `3ds_gpu.c`.

## Statistics

The top six rows of the bottom screen show, averaged per frame over the last
second:

```
 60.0 fps  cpu  4.10 ms  gpu  2.31 ms     <- CPU time outside waits; citro3d's GPU time
wait: frame  0.00 sync  0.00 vbl 11.80    <- waiting for the previous frame, GPU syncs, vblank
calls    12 verts  24006 cmdbuf  3%       <- draw calls, vertices, command buffer use
tex hit 3998 miss 0 same 0 dec 0.00 ms    <- page cache, per second; decode time per frame
readback  0.0 flush  0.0 /frame           <- full GPU syncs per frame
spu   900 us/buf, 0 underruns, core 2     <- SPU mix time per 11.6 ms buffer
```

(The numbers above show the layout only; they were not measured.) Every 10
seconds the same values go to the log, which `3dslink -s` sends back to the
host. Compile psyz with `PSYZ_3DS_NO_STATS` defined to turn both off.

## What maps onto the PICA200 only with a workaround

These are recorded as asked; each is documented where it is implemented.

1. **CLUT textures.** There are no paletted textures or fragment shaders, so
   pages are expanded on the CPU. Rewriting a CLUT costs a decode of every
   page that uses it.
2. **Render to texture.** Drawing into a 4-bit or 8-bit page or a CLUT and then
   sampling it costs a full GPU sync and a readback, plus a decode. The PSP
   samples EDRAM directly; here the CPU must convert the data.
3. **StoreImage** is synchronous. Each one that touches pixels drawn this frame
   costs a GPU sync.
4. **Mask check with semi-transparency mode 0** (`(src+dst)/2`) is not exact.
   The blend factors cannot combine 0.5 with the destination alpha, so masked
   pixels are still blended (their mask bit is kept). Modes 1, 2 and 3 and
   opaque drawing honour the mask exactly.
5. **Lines** are drawn as the same parallelograms the software rasterizer
   fills, not with a line primitive.
6. **Rasterization rules.** The PS1 samples pixel corners, the PICA200 pixel
   centres. Polygons move 6/16 pixel right and 7/16 down, which gives the
   PS1's top-left fill rule, and each triangle's texture plane moves back by
   the same offset, and on by the half texel the PS1 starts at.
   Slanted edges can still differ by a pixel: the PS1 steps them in fixed
   point (`polygon_corner_sampling` differs in 20 pixels and is skipped).
   The point a pixel is tested at is 2/16 right of its corner and 1/16 below,
   as the GPU places vertices in 1/16 pixel. Where a corner of one polygon
   lies on another's edge, that point can fall between the two, and what is
   behind shows in that pixel: some dark specks on FF8's sea at the horizon.
7. **Colour precision.**
   * Texels widen to 8 bits as `c << 3`, as on the PS1. Writes to RGBA5551
     truncate to 5 bits (seen in Azahar; not yet verified on hardware).
   * The texture combiner modulates as `2 x round(texel x colour / 255)`
     (measured in Azahar over every texel and colour), against the PS1's
     `texel x colour / 128` cut down. Modulation by 128 is exact; other colours
     are lowered by one, which leaves 5% of texel and colour pairs one 5-bit
     step off instead of 13%. The tests allow one step.
   * Blending runs at 8 bits per channel. The combiner cuts the source to 5
     bits first, as the PS1 does, and in Azahar all four modes are then exact
     for every pair of 5-bit values (`blend_every_pair_of_values`).
   * The dither texture holds `d + 4`, and the combiner takes the 4 off again:
     its signed add would be half a level too high.
8. **Texture cache capacity.** Each page and CLUT pair a frame samples takes
   a slot. A frame that samples more pairs than there are slots misses on
   every lookup, and each miss needs a new GPU frame. With 24 slots,
   gpu_balls (32 CLUTs) ran at 8 fps; with 64 it does not miss.
9. **One draw call per texture and blending.** Sixteen slots share a texture.
   Going to another texture or blending mode starts a second batch, and both
   stay open while the primitives alternate, as those of a model do that draws
   each face twice to fade or glow. A primitive only joins the first batch when
   it covers no pixel of the second, by an exact test of the triangles, so the
   picture is the one the PS1's order gives. Primitives that go round three
   states or more cost a draw call each.
10. **Not implemented:**
   * texture page flip bits (logged once);
   * horizontal grids other than 1:1;
   * internal resolution scaling and wider native canvases
     (`Psyz_VideoSetResolution` accepts only the default).

## Verification status

* **Built:** every sample except imgui, and the test suite, in Release and
  Debug.
* **Tested on the host** (Linux, every `make test` run):
  * texture conversion, swizzling and CLUT decoding, compared texel by texel
    with the PS1 sampler for every depth with and without texture windows;
  * cache invalidation, slot moves and busy-slot handling;
  * the arena host range.
* **Tested in Azahar** (`make test-3ds-emu`): 534 tests pass, none fail and
  61 are skipped (the features above that are not implemented, and
  `polygon_corner_sampling`). gpu_hello, gpu_balls, gpu_shapes, gpu_transp,
  gpu_rgb24, gs_hello, gs_cube and gte_diffuse were run and looked at: the
  arena lands at `0x08000000`, the render target's orientation and the
  readback are right, and 4-, 8- and 16-bit textures, the semi-transparency
  modes, the GTE samples and 24-bit display draw as on the PS1.
* **Not verified on hardware.** In particular:
  * the 5-bit truncation and combiner rounding measured in Azahar;
  * timings: Azahar's tick counter does not follow a real 804 MHz clock,
    and its GPU time is not measured (the statistics show 0.25 ms always);
  * `3dslink` argument passing to the tests;
  * audio: the samples above do not start the SPU.

## A second core for rendering

citro3d keeps one frame in flight. `C3D_FrameBegin` waits for the GPU to
finish the previous frame, so the game's CPU time overlaps only the GPU's
execution of the previous frame. All of the renderer's CPU work runs on the
game's thread:

* packet parsing and vertex building;
* texture decoding;
* LoadImage swizzling;
* readback untiling;
* citro3d command building.

In Azahar, gpu_balls (16x16 sprites, each with one of 32 CLUTs) measures,
per frame, CPU time including the sample's own logic:

| Sprites (about) | Draw calls | CPU | Frame rate |
| ---: | ---: | ---: | ---: |
| 1 | 4 | 1.7 ms | 60 |
| 400 | 368 | 9.1 ms | 60 |
| 760 | 724 | 15.4 ms | 59 |
| 1140 | 1108 | 21.9 ms | 30 |
| 1840 | 1807 | 33.5 ms | 20 |

That is about 18 us per sprite, with no decoding, readbacks or forced
flushes. Most of it is per-primitive work on the game's thread: packet
parsing, vertex building and one draw call per sprite (point 9 above).
Azahar's timings are not the hardware's; on a 3DS the proportions should
hold. A render thread on core 2 would
help most at these points:

1. **Consuming the ordering table.** `DrawOTag` would hand the primitive list
   to the thread, and `DrawSync` and `VSync` would wait for it. The game's
   CPU time would then overlap all of the renderer's.
   * PS1 semantics already allow this: LoadImage and drawing are
     asynchronous until DrawSync.
   * LoadImage would copy its source, or block until the thread has consumed
     it.
2. **Texture decoding.** Decoding is the cost that spikes, after CLUT
   uploads, scene changes and render-to-texture. The thread could decode
   ahead, but only while it owns the shadow VRAM and the cache, which point 1
   gives it.
3. **Readbacks.** A readback would stall only the render thread. StoreImage
   would still wait for it, as it must on the PS1.

What stands in the way:

* Core 2 is available only on the New 3DS, and only if the Homebrew Launcher
  grants it (`3ds_os.c` falls back to the application core).
* The SPU mixer already uses core 2 (the `spu` line of the statistics shows
  its cost).
* Any work moved to core 2 has to share it with the mixer.

P3P3DS runs its GE backend on core 2 the same way. Its `probe_cores` measures
whether core 2 really runs in parallel, which an emulator may not do.
