// SPDX-License-Identifier: MPL-2.0
// New 3DS input: the HID buttons map to a PS1 pad on port 0 by position
// (B = Cross, A = Circle, Y = Square, X = Triangle), L/R to L1/R1 and the
// New 3DS ZL/ZR to L2/R2, unless Psyz_3dsSetButtons gave another table. The
// Circle Pad drives the left analog stick and the C-stick the right one. Port 1
// always reports as disconnected.
#include "3ds_ctru.h"
#include <psyz.h>
#include <psyz/input.h>
#include <psyz/log.h>
#include <libetc.h>
#include <string.h>

void MyPadInit(int mode) {
    // hid is initialised by libctru before main, irrst by 3ds_os.c
    (void)mode;
}

static const Psyz3dsButton by_position[] = {
    {KEY_X, PADRup},       {KEY_B, PADRdown},       {KEY_Y, PADRleft},
    {KEY_A, PADRright},    {KEY_DUP, PADLup},       {KEY_DDOWN, PADLdown},
    {KEY_DLEFT, PADLleft}, {KEY_DRIGHT, PADLright}, {KEY_L, PADL1},
    {KEY_R, PADR1},        {KEY_ZL, PADL2},         {KEY_ZR, PADR2},
    {KEY_START, PADstart}, {KEY_SELECT, PADselect},
};

#define BY_POSITION_COUNT ((int)(sizeof(by_position) / sizeof(*by_position)))

static const Psyz3dsButton* buttons = by_position;
static int buttons_count = BY_POSITION_COUNT;

void Psyz_3dsSetButtons(const Psyz3dsButton* map, int count) {
    buttons = map ? map : by_position;
    buttons_count = map ? count : BY_POSITION_COUNT;
}

u_long Psyz_3dsMapKeys(u32 keys) {
    u_long pressed = 0;
    for (int i = 0; i < buttons_count; i++) {
        if (keys & buttons[i].key) {
            pressed |= buttons[i].pad;
        }
    }
    return pressed;
}

// The Circle Pad reads about -156..156 with y up; the PS1 stick is 0..255
// with y down and 0x80 at rest.
static char StickAxis(int v, bool invert) {
    int s = 0x80 + (invert ? -v : v) * 128 / 156;
    return (char)(s < 0 ? 0 : s > 255 ? 255 : s);
}

void Psyz_PadsPoll(void) {
    char frame[PSYZ_PAD_BUF_LEN];
    circlePosition lpos, rpos;

    hidScanInput();
    u_long pressed = Psyz_3dsMapKeys(hidKeysHeld());
    hidCircleRead(&lpos);
    hidCstickRead(&rpos);

    // see sdl3_common.h BuildPadFrame: PSY-Q's high byte (d-pad,
    // Start/Select) belongs in wire byte 2 and the low byte (face buttons,
    // shoulders) in wire byte 3, both active-low
    PsyzControllerKind kind = Psyz_PadsSetKind(0, 0, PSYZ_CTRL_QUERY_KIND);
    memset(frame, 0, sizeof(frame));
    frame[0] = 0x00;
    frame[1] = (char)kind;
    switch (kind) {
    case PSYZ_CTRL_ANALOG_PAD:
    case PSYZ_CTRL_ANALOG_STICK:
        frame[2] = (char)(~(pressed >> 8) & 0xFF);
        frame[3] = (char)(~pressed & 0xFF);
        frame[4] = StickAxis(rpos.dx, false);
        frame[5] = StickAxis(rpos.dy, true);
        frame[6] = StickAxis(lpos.dx, false);
        frame[7] = StickAxis(lpos.dy, true);
        break;
    case PSYZ_CTRL_DIGITAL_PAD:
        frame[2] = (char)(~(pressed >> 8) & 0xFF);
        frame[3] = (char)(~pressed & 0xFF);
        break;
    case PSYZ_CTRL_DISCONNECTED:
        memset(frame, 0xFF, sizeof(frame));
        break;
    default:
        LOG_ONCE("unsupported controller kind on the 3DS, using digital");
        frame[1] = (char)PSYZ_CTRL_DIGITAL_PAD;
        frame[2] = (char)(~(pressed >> 8) & 0xFF);
        frame[3] = (char)(~pressed & 0xFF);
        break;
    }
    Psyz_PadsSet(0, frame, sizeof(frame));

    memset(frame, 0xFF, sizeof(frame));
    Psyz_PadsSet(1, frame, sizeof(frame));
}
