// SPDX-License-Identifier: MPL-2.0
// New 3DS log: every line goes to
// * stderr: the bottom screen console, or the 3dslink host when the .3dsx
//   was sent with `3dslink -s`;
// * svcOutputDebugString: Azahar's log (Debug.Emulated) and attached gdb;
// * psyz.log in the data folder, but only if that file already exists, so a
//   slow SD card write per line is opt-in (create an empty psyz.log).
#include "3ds_ctru.h"
#include <psyz.h>
#include <psyz/log.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

static FILE* log_file;
static bool log_file_checked;

void psyz_log(unsigned int level, const char* file, unsigned int line,
              const char* func, const char* fmt, ...) {
    static const char levels[] = "DIWE";
    char buf[512];
    va_list args;
    int n;

    if (level >= sizeof(levels) - 1) {
        return;
    }
    n = snprintf(buf, sizeof(buf), "[%c][%s:%d][%s] ", levels[level], file,
                 (int)line, func);
    if (n < 0 || n >= (int)sizeof(buf)) {
        n = 0;
    }
    va_start(args, fmt);
    vsnprintf(buf + n, sizeof(buf) - (size_t)n, fmt, args);
    va_end(args);

    svcOutputDebugString(buf, (s32)strlen(buf));
    fputs(buf, stderr);
    fputc('\n', stderr);
    if (!log_file_checked) {
        log_file_checked = true;
        FILE* probe = fopen("psyz.log", "r");
        if (probe) {
            fclose(probe);
            log_file = fopen("psyz.log", "a");
        }
    }
    if (log_file) {
        fputs(buf, log_file);
        fputc('\n', log_file);
        fflush(log_file);
    }
}
