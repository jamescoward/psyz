/*
 * Self-test for tools/3ds: fills both screens with known colours, asks for a
 * screenshot, then waits for an A press and a touch near (100,50) that
 * selftest.sh sends. Exits 0 if both arrive within ten seconds.
 */
#include <3ds.h>
#include <stdlib.h>
#include "t3ds.h"

static void fill(gfxScreen_t screen, u8 r, u8 g, u8 b) {
    u16 w, h;
    u8* fb = gfxGetFramebuffer(screen, GFX_LEFT, &w, &h);
    for (int i = 0; i < w * h; i++) {
        fb[i * 3 + 0] = b; /* framebuffers are BGR8 */
        fb[i * 3 + 1] = g;
        fb[i * 3 + 2] = r;
    }
}

static void draw(void) {
    fill(GFX_TOP, 0xff, 0x80, 0x00);    /* orange */
    fill(GFX_BOTTOM, 0x00, 0x40, 0xff); /* blue */
    gfxFlushBuffers();
    gfxSwapBuffers();
    gspWaitForVBlank();
}

int main(void) {
    gfxInitDefault();
    t3ds_log("selftest: start");

    /* Two frames so both buffers hold the picture. */
    draw();
    draw();
    t3ds_shot("screens");
    t3ds_log("selftest: ready");

    int got_a = 0, got_touch = 0;
    for (int frame = 0; frame < 600 && !(got_a && got_touch); frame++) {
        hidScanInput();
        u32 down = hidKeysDown();
        if (down & KEY_A) {
            got_a = 1;
            t3ds_log("selftest: A pressed");
        }
        if (down & KEY_TOUCH) {
            touchPosition t;
            hidTouchRead(&t);
            t3ds_log("selftest: touch %d %d", t.px, t.py);
            if (abs(t.px - 100) <= 2 && abs(t.py - 50) <= 2)
                got_touch = 1;
        }
        draw();
    }

    int ok = got_a && got_touch;
    t3ds_log("selftest: %s", ok ? "pass" : "FAIL (no A press or touch)");
    int code = t3ds_exit(ok ? 0 : 1);
    gfxExit();
    return code;
}
