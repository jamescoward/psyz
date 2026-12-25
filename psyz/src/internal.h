// Private header for PSY-Z internal macros
// Not part of the public API - do not include from external code

#ifndef PSYZ_INTERNAL_H
#define PSYZ_INTERNAL_H

#define INCLUDE_ASM(path, func)
#define WEAK_INCLUDE_ASM(path, func)
#define NOP

#ifndef LEN
#define LEN(x) ((s32)(sizeof(x) / sizeof(*(x))))
#endif

#ifndef LENU
#define LENU(x) ((u32)(sizeof(x) / sizeof(*(x))))
#endif

#ifndef CLAMP
#define CLAMP(x, min, max) ((x) < (min) ? (min) : ((x) > (max) ? (max) : (x)))
#endif

#define VRAM_W 1024
#define VRAM_H 512

// The PS1 skips a triangle with two corners more than 1023 pixels apart across
// or 511 down. It draws a quad as two triangles, and looks at each on its own.
static inline int Psyz_TooFar(int a, int b, int most) {
    return a - b > most || b - a > most;
}
static inline int Psyz_TriangleTooLarge(
    int x0, int y0, int x1, int y1, int x2, int y2) {
    return Psyz_TooFar(x0, x1, 1023) || Psyz_TooFar(x1, x2, 1023) ||
           Psyz_TooFar(x2, x0, 1023) || Psyz_TooFar(y0, y1, 511) ||
           Psyz_TooFar(y1, y2, 511) || Psyz_TooFar(y2, y0, 511);
}

// how many StoreImage can be queued without a DrawSync(0)
#define MAX_PENDING_STORES 16

// SDL platform lifecycle code uses this to avoid undoing an explicit game
// audio pause when the application returns from the background.
int Psyz_AudioIsPaused(void);

// Delivers a kernel event as an emulated device interrupt would: right away,
// or at ExitCriticalSection when the caller is inside a critical section.
void Psyz_KernelRaise(unsigned int desc, unsigned int spec);

// Runs fn as an interrupt on the kernel's interrupt thread. Never blocks, so
// the audio thread can use it.
void Psyz_KernelPost(void (*fn)(void));

// The same, no sooner than delay_us from now.
void Psyz_KernelPostIn(void (*fn)(void), uint32_t delay_us);

// Raises the vblank interrupt; VSync calls it once per emulated frame.
void Psyz_KernelVBlank(void);

// Services due timers when the host has no thread to run them.
void Psyz_KernelPoll(void);

// Latch completion of a native DMA transfer through the kernel IRQ dispatcher.
void Psyz_KernelDmaComplete(int channel);

// Called once a vblank: delivers the sectors of a data read to the
// CdReadyCallback.
void Psyz_CdVBlank(void);

// FASYNC implementation for memory cards
int open_card_fd(int fd, const char* devname, int flag);
void close_card_fd(int fd);
void raise_card_io_end(int fd);

#endif
