/*
 * t3ds.h: talk to tools/3ds/run.sh from a program running in the emulator.
 *
 * Every message goes out through svcOutputDebugString. Azahar writes it to its
 * log, and run.sh copies it to debug.txt. A message that starts with "@t3ds "
 * is a command for run.sh:
 *
 *   @t3ds shot NAME   save both screens to shots/NAME.png
 *   @t3ds exit CODE   end the run; run.sh exits with CODE
 *
 * run.sh polls the log, so a program has to keep a frame on screen for a
 * moment after it asks for a screenshot. t3ds_shot() and t3ds_exit() wait
 * T3DS_HOLD_FRAMES vblanks for that.
 *
 * Header only. Include it from one or more C files of a 3DS program.
 */
#ifndef T3DS_H
#define T3DS_H

#include <3ds.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#ifndef T3DS_HOLD_FRAMES
#define T3DS_HOLD_FRAMES 60
#endif

/* Send stdout and stderr to the debug log too, so printf works in tests. */
static inline void t3ds_init(void) { consoleDebugInit(debugDevice_SVC); }

/* One log line. Longer messages are cut at 511 bytes. */
static inline void t3ds_log(const char* fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n < 0)
        return;
    if (n >= (int)sizeof(buf))
        n = sizeof(buf) - 1;
    svcOutputDebugString(buf, n);
}

static inline void t3ds_hold(int frames) {
    for (int i = 0; i < frames; i++)
        gspWaitForVBlank();
}

/* Ask for a screenshot of what is on screen now, then wait while it's taken.
   Call it after the frame has been presented. NAME: letters, digits, - and _. */
static inline void t3ds_shot(const char* name) {
    t3ds_log("@t3ds shot %s", name);
    t3ds_hold(T3DS_HOLD_FRAMES);
}

/* End the run with this code: `return t3ds_exit(failures != 0);` */
static inline int t3ds_exit(int code) {
    t3ds_log("@t3ds exit %d", code);
    t3ds_hold(T3DS_HOLD_FRAMES);
    return code;
}

#endif
