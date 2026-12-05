// SPDX-License-Identifier: MPL-2.0
// Ends a test run in the emulator: tools/3ds/run.sh stops the emulator and
// exits with CODE when it reads "@t3ds exit CODE" from the debug log.
#include <3ds.h>
#include <stdio.h>

void test_3ds_exit(int rc) {
    char msg[32];
    int n = snprintf(msg, sizeof(msg), "@t3ds exit %d", rc);
    fflush(stdout);
    svcOutputDebugString(msg, n);
    // run.sh polls the log; keep the last frame up while it does
    for (int i = 0; i < 30; i++) {
        gspWaitForVBlank();
    }
}
