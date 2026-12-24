// SPDX-License-Identifier: MPL-2.0
// Private helpers shared by the New 3DS platform files.
#ifndef PSYZ_3DS_PLATFORM_H
#define PSYZ_3DS_PLATFORM_H

#include "3ds_ctru.h"
#include <stdbool.h>
#include <stddef.h>

// true on the New 3DS family (core 2, 804 MHz)
bool Psyz_3dsIsNew3ds(void);

// Handles HOME and power: exits the program when the system asks to close.
// Called once per frame from VSync.
void Psyz_3dsPollSystem(void);

// Priority of the calling thread (0x18 highest for applications, 0x3F lowest)
int Psyz_3dsMainPriority(void);

// Starts a joinable thread, on core 2 when second_core is set and the
// console is a New 3DS, else on the application core. *core receives the
// core used, or -1.
Thread Psyz_3dsStartThread(ThreadFunc fn, void* arg, size_t stack, int prio,
                           bool second_core, int* core);

double Psyz_3dsTicksToUs(u64 ticks);

// The bottom screen's first PSYZ_3DS_STATS_ROWS text rows, for the frame
// statistics; the log scrolls under them.
#define PSYZ_3DS_STATS_ROWS 6
// Writes to that area directly: not to stdout, which can be the 3dslink
// host and is mirrored to the debug log.
void Psyz_3dsStatsPrint(const char* text, size_t len);

// 3ds_audio.c: SPU mix time per 512-frame buffer, buffers the DSP ran dry,
// and the core the mixer runs on (-1 when audio is off).
void Psyz_3dsAudioStats(
    double* mix_us_per_buffer, unsigned* n_underruns, int* core);

// Called at exit, before gfxExit.
void Psyz_3dsGpuShutdown(void);
void Psyz_3dsAudioShutdown(void);

// Back from the HOME Menu or sleep: draws the bottom screen again.
void Psyz_3dsGpuResumed(void);

// A thread could not be stopped for the end of the program: the process then
// ends without giving its heap back first, where the thread's stack is.
void Psyz_3dsThreadLeft(void);

#endif
