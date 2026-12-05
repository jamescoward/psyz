// The GTE library's lookup tables, made the first time they are needed from
// the formulas they follow, instead of kept as copies of the SDK's data.
// Each formula gives exactly the SDK's values (tests/test_libgte.c checks).
#include <math.h>
#include "gte_tables.h"

short psyz_rcossin_tbl[4096][2];
unsigned char psyz_unr_table[257];
short SQRT[192];
short s_rsqrt_table[198];
volatile int psyz_gte_tables_ready;

static unsigned isqrt(unsigned n) {
    unsigned r = 0, bit = 1u << 30;
    while (bit > n) {
        bit >>= 2;
    }
    while (bit) {
        if (n >= r + bit) {
            n -= r + bit;
            r = (r >> 1) + bit;
        } else {
            r >>= 1;
        }
        bit >>= 2;
    }
    return r;
}

void Psyz_GteMakeTables(void) {
    int i;
    if (psyz_gte_tables_ready) {
        return;
    }
    // sin and cos of i/4096 of a turn, in 4.12 fixed point, to the nearest.
    // No value is within 1/2000 of a tie, so any C library rounds the same.
    for (i = 0; i < 4096; i++) {
        double a = i * (3.14159265358979323846 / 2048.0);
        psyz_rcossin_tbl[i][0] = (short)lround(sin(a) * 4096.0);
        psyz_rcossin_tbl[i][1] = (short)lround(cos(a) * 4096.0);
    }
    // The GTE divider's reciprocal table (psx-spx, "GTE Division Inaccuracy").
    for (i = 0; i < 257; i++) {
        int u = (0x40000 / (i + 0x100) + 1) / 2 - 0x101;
        psyz_unr_table[i] = (unsigned char)(u > 0 ? u : 0);
    }
    // sqrt(1 + i/64) and 1/sqrt(1 + i/64), in 4.12 fixed point, rounded
    // down. The last six of the reciprocals stay 0.
    for (i = 0; i < 192; i++) {
        SQRT[i] = (short)isqrt((unsigned)(i + 64) << 18);
        s_rsqrt_table[i] = (short)isqrt((1u << 30) / (unsigned)(i + 64));
    }
    psyz_gte_tables_ready = 1;
}
