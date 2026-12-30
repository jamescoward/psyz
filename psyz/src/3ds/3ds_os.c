// SPDX-License-Identifier: MPL-2.0
// New 3DS host primitives behind the emulated PS1 kernel (src/psyz/os.h),
// process start-up and the PS1 RAM arena.
//
// The clock and memory set-up follow P3P3DS (platform/3ds/main.cpp,
// https://github.com/endercodezz/P3P3DS, MIT, Copyright (c) 2026 endercodezz
// and contributors; see LICENSE.P3P3DS): the 804 MHz clock and L2 cache of the
// New 3DS, a larger main thread stack, and threads for a second core.
#include "3ds_ctru.h"
#include <psyz.h>
#include <psyz/log.h>
#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/iosupport.h>
#include <sys/stat.h>
#include <unistd.h>
#include "../psyz/os.h"
#include "3ds_platform.h"
#ifdef PSYZ_ARENA_TAG
#include <psyz/arena.h>
#endif

// libctru: the main thread stack comes from the heap. PS1 code keeps large
// arrays on the stack (gpu_balls: 32 KiB of positions), libctru's 32 KiB
// default is too small.
u32 __stacksize__ = 256 * 1024;

// ===== PS1 RAM arena =====
//
// libctru maps the application heap at OS_HEAP_AREA_BEGIN (0x08000000, 128 MiB
// aligned) in __system_allocateHeaps, called from __libctru_init before
// argv, the main thread stack, malloc or any constructor touch the heap.
// Wrapping it lets the arena take the first PSYZ_ARENA_SIZE bytes of the heap:
// 16 MiB aligned for free, nothing wasted, and in place before anything else
// allocates. The newlib heap starts right after it. The wrap is set up by
// psyz/CMakeLists.txt with -Wl,--wrap=__system_allocateHeaps.
void __real___system_allocateHeaps(void);
extern char* fake_heap_start;
extern char* fake_heap_end;

#ifdef PSYZ_ARENA_TAG
static void* arena_mem;
#ifndef NDEBUG
// 3dsx.ld: .data starts on the first 4 KiB boundary after .ARM.exidx, and
// .bss ends at __bss_end__. Both sit below 16 MiB, where a pointer to a static
// primitive would read as a valid 24-bit arena offset.
extern char __exidx_end[];
extern char __bss_end__[];
#endif
#endif

void __wrap___system_allocateHeaps(void) {
    __real___system_allocateHeaps();
#ifdef PSYZ_ARENA_TAG
    uintptr_t start = (uintptr_t)fake_heap_start;
    if (!(start & (PSYZ_ARENA_ALIGN - 1)) &&
        (uintptr_t)(fake_heap_end - fake_heap_start) > PSYZ_ARENA_SIZE) {
        arena_mem = fake_heap_start;
        fake_heap_start += PSYZ_ARENA_SIZE;
        // only stores the base: no allocation, no libc call
        Psyz_ArenaInit(arena_mem, PSYZ_ARENA_SIZE);
#ifndef NDEBUG
        Psyz_ArenaSetHostRange(
            ((uintptr_t)__exidx_end + 0xFFF) & ~(uintptr_t)0xFFF,
            (uintptr_t)__bss_end__);
#endif
    }
    // else: Psyz_ArenaAlloc falls back to its own allocation and the log
    // below says so
#endif
}

// ===== start-up and shutdown =====

static volatile int quit_requested;
static bool is_new3ds;
static PrintConsole stats_console;
static PrintConsole* log_console;
static int link_sock = -1;
static ctru_u32* soc_buffer;
static const devoptab_t* console_dev; // the bottom screen console

static void FlushStdoutLine(void);
static void WatchSuspend(void);
static LightEvent clock_runs; // signaled but while the PS1's clock is stopped

// The interrupt thread, whose stack is in the heap. libctru gives the heap back
// before the process ends, and a thread that wakes up in between crashes.
static Thread irq_thread;
static ctru_u32 irq_thread_id;
static bool thread_left;

void Psyz_3dsThreadLeft(void) { thread_left = true; }

static void StopIrqThread(void) {
    ctru_u32 self = 0;
    svcGetThreadId(&self, CUR_THREAD_HANDLE);
    if (self == irq_thread_id) { // one of the game's callbacks ends the program
        thread_left = true;
        return;
    }
    if (!irq_thread) {
        return;
    }
    Psyz_KernelStopIrqThread();
    // closed from the HOME Menu, the program may get no APTHOOK_ONRESTORE
    LightEvent_Signal(&clock_runs);
    // It may wait for a lock that this thread holds, so not for ever. A
    // timeout is a positive result, which R_SUCCEEDED takes for success.
    if (threadJoin(irq_thread, 1000000000ULL) != 0) {
        WARNF("the interrupt thread doesn't stop");
        thread_left = true;
        return;
    }
    threadFree(irq_thread);
    irq_thread = NULL;
}

extern void (*__system_retAddr)(void);
void __appExit(void);

static void Shutdown(void) {
    StopIrqThread();
    fflush(stdout);
    FlushStdoutLine();
    Psyz_3dsGpuShutdown();
    Psyz_3dsAudioShutdown();
    if (link_sock >= 0) {
        close(link_sock);
        socExit();
    }
    romfsExit();
    irrstExit();
    gfxExit();
    if (thread_left && !__system_retAddr) {
        // the kernel ends the threads and frees the memory in one go
        fflush(NULL);
        __appExit();
        svcExitProcess();
    }
}

// The data folder is the .3dsx's folder on the SD card, where libctru already
// changed to when the Homebrew Launcher started it. A .3dsx sent with 3dslink
// has no folder on the SD card, so it gets sdmc:/psyz/.
static void SetDataDir(void) {
    extern int __system_argc;
    extern char** __system_argv;
    if (__system_argc > 0 && __system_argv[0] &&
        !strncmp(__system_argv[0], "sdmc:/", 6)) {
        return;
    }
    mkdir("sdmc:/psyz", 0777);
    chdir("sdmc:/psyz");
}

// 3dslink -s: send stdout and stderr back to the host that sent the .3dsx.
static void ConnectToLinkHost(void) {
    if (!__3dslink_host.s_addr) {
        return;
    }
    const u32 size = 0x100000;
    soc_buffer = memalign(0x1000, size);
    if (!soc_buffer || socInit(soc_buffer, size)) {
        free(soc_buffer);
        soc_buffer = NULL;
        return;
    }
    link_sock = link3dsStdio();
    if (link_sock < 0) {
        socExit();
    }
}

// stdout also goes to the debug log (Azahar's log, gdb), one
// svcOutputDebugString per line, so that a program's printf output can be read
// without a 3dslink host. The bottom screen console still shows it.
static const devoptab_t* stdout_console;
static devoptab_t stdout_tee;
static char stdout_line[256];
static size_t stdout_len;

static void FlushStdoutLine(void) {
    if (stdout_len) {
        svcOutputDebugString(stdout_line, (ctru_s32)stdout_len);
        stdout_len = 0;
    }
}

static ssize_t TeeWrite(
    struct _reent* r, void* fd, const char* ptr, size_t len) {
    for (size_t i = 0; i < len; i++) {
        if (ptr[i] == '\n') {
            FlushStdoutLine();
        } else if (ptr[i] != '\r') {
            if (stdout_len == sizeof(stdout_line)) {
                FlushStdoutLine();
            }
            stdout_line[stdout_len++] = ptr[i];
        }
    }
    return stdout_console->write_r ? stdout_console->write_r(r, fd, ptr, len)
                                   : (ssize_t)len;
}

static void TeeStdout(void) {
    stdout_console = devoptab_list[STD_OUT];
    stdout_tee = *stdout_console;
    stdout_tee.write_r = TeeWrite;
    devoptab_list[STD_OUT] = &stdout_tee;
}

// Runs before main and before any other constructor: the PS1 program has
// no idea it runs on a 3DS, so the platform sets itself up here.
__attribute__((constructor(101))) static void Startup(void) {
    WatchSuspend(); // before anything reads the clock
    APT_CheckNew3DS(&is_new3ds);
    osSetSpeedupEnable(true); // New 3DS: 804 MHz and the L2 cache
    gfxInitDefault();
    // the top screen shows the game, the bottom one the renderer's frame
    // statistics (top 6 rows, see 3ds_gpu.c) and the log under them
    log_console = consoleInit(GFX_BOTTOM, NULL);
    consoleInit(GFX_BOTTOM, &stats_console);
    consoleSetWindow(&stats_console, 0, 0, 40, PSYZ_3DS_STATS_ROWS);
    consoleSetWindow(
        log_console, 0, PSYZ_3DS_STATS_ROWS, 40, 30 - PSYZ_3DS_STATS_ROWS);
    consoleSelect(log_console);
    console_dev = devoptab_list[STD_OUT];
    irrstInit(); // C-stick and ZL/ZR on the New 3DS
    romfsInit(); // fails harmlessly without a romfs
    ConnectToLinkHost();
    if (link_sock < 0) {
        TeeStdout();
    }
    SetDataDir();
    atexit(Shutdown);
#ifdef PSYZ_ARENA_TAG
    if (arena_mem) {
        INFOF("arena at %p, %u KiB", arena_mem, PSYZ_ARENA_SIZE / 1024);
    } else {
        WARNF("heap start %p is not 16 MiB aligned: arena from malloc",
              fake_heap_start);
    }
#endif
    char cwd[256];
    INFOF("%s 3DS, data in %s", is_new3ds ? "New" : "old",
          getcwd(cwd, sizeof(cwd)) ? cwd : "?");
}

void Psyz_3dsSetLogBuffer(unsigned short* pixels) {
    log_console->frameBuffer = stats_console.frameBuffer = pixels;
}

bool Psyz_3dsIsNew3ds(void) { return is_new3ds; }

void Psyz_3dsStatsPrint(const char* text, size_t len) {
    if (!console_dev || !console_dev->write_r) {
        return;
    }
    PrintConsole* prev = consoleSelect(&stats_console);
    console_dev->write_r(_REENT, NULL, text, len);
    consoleSelect(prev);
    // the console flushes both screens for every line feed, through the GSP
    // service. The statistics have none, and this is once and in the kernel.
    svcFlushProcessDataCache(
        CUR_PROCESS_HANDLE,
        (ctru_u32)gfxGetFramebuffer(GFX_BOTTOM, GFX_LEFT, NULL, NULL),
        320 * 240 * 2);
}

int Psyz_QuitRequested(void) {
    if (!quit_requested && !aptMainLoop()) {
        quit_requested = 1;
    }
    return quit_requested;
}

// ===== the HOME Menu and sleep =====
//
// While the HOME Menu is open or the console sleeps, the PS1 sees no time
// pass: Psyz_OsNowUs leaves those spans out. The root counters and the vblank
// interrupt then carry on where they stopped instead of firing the missed
// ones on the interrupt thread, which would run the game's callbacks (its
// sound driver, its timers) while it is paused. The HOME Menu also opens
// inside aptMainLoop, which VSync calls on the game's thread, so the game's
// own code waits there too. NDSP pauses its channels by itself, and the audio
// thread then waits for a buffer to come back. Psyz_OsBellWait holds a thread
// that waits for a time, which can't come, so that nothing polls meanwhile.
static aptHookCookie apt_cookie;
static LightLock clock_lock;
// suspends and sleeps not yet ended, and the tick at which the first began
static int pause_depth;
static u64 pause_start;
// ticks spent paused before pause_start, and the part of them already logged
static u64 paused_ticks;
static u64 paused_ticks_shown;

void Psyz_3dsPause(int on) {
    LightLock_Lock(&clock_lock);
    if (on) {
        if (pause_depth++ == 0) {
            pause_start = svcGetSystemTick();
            LightEvent_Clear(&clock_runs);
        }
    } else if (pause_depth > 0 && --pause_depth == 0) {
        // a suspend can end with a wake-up and a restore both
        paused_ticks += svcGetSystemTick() - pause_start;
        LightEvent_Signal(&clock_runs);
    }
    LightLock_Unlock(&clock_lock);
}

static void OnAptEvent(APT_HookType type, void* param) {
    (void)param;
    switch (type) {
    case APTHOOK_ONSUSPEND:
    case APTHOOK_ONSLEEP:
        Psyz_3dsPause(1);
        break;
    case APTHOOK_ONRESTORE:
    case APTHOOK_ONWAKEUP:
        Psyz_3dsPause(0);
        break;
    default:
        break;
    }
}

static void WatchSuspend(void) {
    LightLock_Init(&clock_lock);
    LightEvent_Init(&clock_runs, RESET_STICKY);
    LightEvent_Signal(&clock_runs);
    aptHook(&apt_cookie, OnAptEvent, NULL);
}

void Psyz_3dsPollSystem(void) {
    // HOME > Close or the power button: leave like the PSP exit callback
    if (!aptMainLoop()) {
        quit_requested = 1;
        exit(0);
    }
    LightLock_Lock(&clock_lock);
    u64 paused = paused_ticks - paused_ticks_shown;
    paused_ticks_shown = paused_ticks;
    LightLock_Unlock(&clock_lock);
    if (paused) {
        INFOF("resumed after %.0f ms in the HOME Menu or asleep",
              Psyz_3dsTicksToUs(paused) / 1000.0);
        Psyz_3dsGpuResumed();
    }
}

// ===== time =====

uint32_t Psyz_OsNowUs(void) {
    u64 t = svcGetSystemTick();
    LightLock_Lock(&clock_lock);
    t -= paused_ticks + (pause_depth ? t - pause_start : 0);
    LightLock_Unlock(&clock_lock);
    u64 s = t / SYSCLOCK_ARM11;
    u64 rem = t % SYSCLOCK_ARM11;
    return (uint32_t)(s * 1000000u + rem * 1000000u / SYSCLOCK_ARM11);
}

double Psyz_3dsTicksToUs(u64 ticks) {
    return (double)ticks * 1000000.0 / (double)SYSCLOCK_ARM11;
}

// ===== threads and locks =====

// the thread local storage block is distinct for every thread, and its
// address needs no system call
uintptr_t Psyz_OsThreadSelf(void) { return (uintptr_t)getThreadLocalStorage(); }

void* Psyz_OsLockCreate(void) {
    LightLock* lock = malloc(sizeof(LightLock));
    if (lock) {
        LightLock_Init(lock);
    }
    return lock;
}

void Psyz_OsLock(void* lock) { LightLock_Lock((LightLock*)lock); }

void Psyz_OsUnlock(void* lock) { LightLock_Unlock((LightLock*)lock); }

void* Psyz_OsBellCreate(void) {
    LightEvent* bell = malloc(sizeof(LightEvent));
    if (bell) {
        LightEvent_Init(bell, RESET_ONESHOT);
    }
    return bell;
}

void Psyz_OsBellRing(void* bell) { LightEvent_Signal((LightEvent*)bell); }

void Psyz_OsBellWait(void* bell, uint32_t timeout_us) {
    if (timeout_us == PSYZ_OS_FOREVER) {
        LightEvent_Wait((LightEvent*)bell);
    } else {
        LightEvent_Wait(&clock_runs);
        LightEvent_WaitTimeout((LightEvent*)bell, (s64)timeout_us * 1000);
    }
}

int Psyz_3dsMainPriority(void) {
    ctru_s32 prio = 0x30;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    return prio;
}

static void ThreadEntry(void* arg) {
    void (*fn)(void) = (void (*)(void))arg;
    svcGetThreadId(&irq_thread_id, CUR_THREAD_HANDLE);
    fn();
}

int Psyz_OsThreadStart(void (*fn)(void), const char* name) {
    // above the game's thread, on the game's core: it delivers interrupts
    int prio = Psyz_3dsMainPriority() - 2;
    if (prio < 0x18) {
        prio = 0x18;
    }
    irq_thread =
        threadCreate(ThreadEntry, (void*)fn, 16 * 1024, prio, -2, false);
    if (!irq_thread) {
        WARNF("cannot start thread %s", name);
        return -1;
    }
    return 0;
}

Thread Psyz_3dsStartThread(ThreadFunc fn, void* arg, size_t stack, int prio,
                           bool second_core, int* core) {
    Thread t = NULL;
    // core 2 is the New 3DS's extra application core; then the default core
    if (second_core && is_new3ds) {
        t = threadCreate(fn, arg, stack, prio, 2, false);
        if (t) {
            *core = 2;
            return t;
        }
    }
    t = threadCreate(fn, arg, stack, prio, -2, false);
    *core = t ? 0 : -1;
    return t;
}
