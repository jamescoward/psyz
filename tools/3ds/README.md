# Building and testing 3DS code without a 3DS

These scripts build 3DS homebrew with devkitARM and run it in
[Azahar](https://github.com/azahar-emu/azahar), the maintained successor of the
Citra emulator. They are for agents and CI as much as for people: a run takes
about 10 seconds, needs no GPU or screen, and leaves its log, screenshots and
an exit status behind.

The emulator comes from a Docker image. devkitARM is used natively if it is
installed (`$DEVKITPRO`, default `/opt/devkitpro`, as the psyz cloud
environment does), and from a Docker image otherwise:

| Image | What it gives | Size |
|---|---|---|
| `devkitpro/devkitarm` | arm-none-eabi GCC, libctru, citro3d, citro2d, 3dsxtool | about 2 GB |
| `linuxserver/azahar` | Azahar (Qt), Xvfb, openbox, xdotool, ffmpeg | about 7.4 GB |

`images.sh` names them; set `T3DS_DKP_IMAGE` or `T3DS_AZAHAR_IMAGE` to use
another tag. The Azahar image is pinned (`images.sh` says why). The
`-d`/`--dump-video` option of this Azahar build does nothing (it is built
without the video dumper), so the runner takes screenshots instead.

## Quick start

```sh
tools/3ds/selftest.sh            # checks the toolchain, emulator, log, screenshots and input
tools/3ds/cc.sh -o build/t.3dsx test.c
tools/3ds/run.sh -t 30 -o out build/t.3dsx
echo $?                          # the program's code from t3ds_exit()
```

`setup.sh` starts `dockerd` if it isn't running (that needs root) and pulls
any missing image; the scripts call it when they need Docker. A fresh pull of
the Azahar image took about 40 seconds in a cloud session.

## The scripts

- `cc.sh -o OUT.3dsx SRC.c... [-I dir] [-D X] [-l citro3d]` compiles and
  links with the flags of devkitPro's 3DS template, plus libctru and libm.
- `dkp.sh CMD...` runs any command with devkitARM, in the current directory:
  use it for `make` in a project with shaders or a romfs. With the Docker
  image (forced with `T3DS_DKP_DOCKER=1`), the current directory and this
  repository are mounted at the same paths; list other directories in
  `T3DS_MOUNTS`, one per line.
- `run.sh [-t SECONDS] [-o OUTDIR] [-i INPUT] [-q] [-s] APP.3dsx` runs a
  program and waits for it to finish. `-s` fails the run on unmapped memory
  accesses (see Limits). `run.sh -h` prints the full usage.
- `selftest.sh [OUTDIR]` builds `selftest/main.c`, runs it, and checks the
  screenshot colours, a button press and a touch.

## Talking to the runner from the program

Include `t3ds.h` (it is on the include path with `cc.sh`). Everything goes
through `svcOutputDebugString`, which Azahar writes to its log:

```c
#include <3ds.h>
#include "t3ds.h"

int main(void) {
    gfxInitDefault();
    t3ds_init();                 /* optional: printf and stderr go to the log too */
    t3ds_log("frame %d", 1);     /* one line in OUTDIR/debug.txt */
    /* ... draw and present a frame ... */
    t3ds_shot("title");          /* OUTDIR/shots/title.png */
    int code = t3ds_exit(0);     /* run.sh exits with this code */
    gfxExit();
    return code;
}
```

`t3ds_shot()` and `t3ds_exit()` wait one second (`T3DS_HOLD_FRAMES` vblanks)
so the runner can capture the frame on screen.

## What a run leaves in OUTDIR

- `debug.txt`: every debug message, in order. They are also echoed to stdout
  unless `-q` is given.
- `shots/NAME.png`: one per `t3ds_shot()` or `shot` input step.
- `last.png`: the screens when the run ended, whatever ended it.
- `azahar_log.txt`: Azahar's full log, with unimplemented services and other
  emulator warnings.

Screenshots are 400x480 and 1:1: the top screen at (0,0), the bottom screen
at (40,240). An all-black capture is retried for up to 0.75 s, because the
window can lag the emulated screens just after boot.

Exit status: the program's code from `@t3ds exit`, 124 on timeout, 125 when
the program returns or the emulator quits without `@t3ds exit`, 126 for
unmapped memory accesses with `-s`, 2 for bad arguments.

## Input

`-i` takes steps separated by `;` or newlines, run in order from the start:

```sh
tools/3ds/run.sh -i 'waitlog menu ready; press a; wait 0.5; touch 160 120; press start 0.3' app.3dsx
```

| Step | Does |
|---|---|
| `wait SECONDS` | sleep |
| `waitlog TEXT` | wait until a debug message contains TEXT |
| `press KEY [SECONDS]` | hold a button, 0.1 s by default |
| `touch X Y [SECONDS]` | touch the bottom screen (0-319, 0-239) |
| `shot NAME` | take a screenshot now |

Keys: `a b x y l r zl zr start select home`, `up down left right` (d-pad),
`pad-up pad-down pad-left pad-right` (circle pad), `cs-up cs-down cs-left
cs-right` (C-stick). They reach the emulator as Azahar's default keyboard
bindings, so input is only as precise as `wait` steps allow. For exact
timing, send `waitlog` after a message the program logs once it's ready.

## Limits

- **An emulator is not the hardware.** Azahar is accurate enough for logic,
  rendering and most GPU state, but check timing, performance and anything
  borderline on a real New 3DS.
- **Speed.** Rendering is Mesa's software OpenGL (llvmpipe). Simple scenes
  run at full speed; heavy ones may run slower than real time, which is fine
  for correctness tests but means wall-clock timeouts should be generous.
- **Bad pointers don't crash.** A read or write of unmapped memory, which
  would fault on hardware, is logged by Azahar and skipped, and the program
  carries on. `run.sh` reports these on stderr with the address and PC; use
  `-s` to make them fail the run. A program that hangs or faults otherwise
  ends at the timeout (124); `azahar_log.txt` has the details.
- **Not wired up yet:** Azahar's GDB stub (`-g PORT`), audio capture, and
  `.cia` installs.
