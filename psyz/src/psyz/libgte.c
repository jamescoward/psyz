#include <assert.h>
#ifdef _MSC_VER
#include <intrin.h>
#endif
#include <psyz.h>
#include <psyz/log.h>
#include <libgpu.h>
#include "../internal.h"
#include "gte_tables.h"

// This GTE implementation should be accurate. Results are covered via the same
// unit tests that have been confirmed to be green on a real PlayStation 1.
//
// Most code paths use 64-bit types to natively compute the expected result
// with the fastest available math. To avoid emulated 64-bit math on 32-bit
// targets, an alternate but slower implementation is provided to still remain
// accurate but without the greater 64-bit emulation performance loss.
//
// The PSP target does not use the allegrex versions of the accelerated vertex
// and matrix math, due to the cost of converting the values from integer to
// float, and the cost of actually running the PSP co-processor.
//
// Most consoles such as PS2, Dreamcast or GBA could use different code paths
// to use hardware accelerated math, while ensuring a decent level of accuracy.

#if defined(__LP64__) || defined(_WIN64)
#define GTE_64BIT
#endif

// Names from https://www.problemkaputt.de/psx-spx.htm#gteoverview
#define GTE_REGS(R)                                                            \
    R(SVECTOR, v0)         /* cop1 0-1 */                                      \
    R(SVECTOR, v1)         /* cop1 2-3 */                                      \
    R(SVECTOR, v2)         /* cop1 4-5 */                                      \
    R(CVECTOR, rgbc)       /* cop1 6 */                                        \
    R(unsigned short, otz) /* cop1 7 average Z value */                        \
    R(short, ir0)          /* cop1 8 accumulator, interpolate */               \
    R(short, ir1)          /* cop1 9 accumulator, vector x */                  \
    R(short, ir2)          /* cop1 10 accumulator, vector y */                 \
    R(short, ir3)          /* cop1 11 accumulator, vector z */                 \
    R(short, sx0)          /* cop1 12-14 screen XY FIFO */                     \
    R(short, sy0)                                                              \
    R(short, sx1)                                                              \
    R(short, sy1)                                                              \
    R(short, sx2)                                                              \
    R(short, sy2)                                                              \
    R(short, sxp) /* cop1 15 */                                                \
    R(short, syp)                                                              \
    R(unsigned short, sz0) /* cop1 16-19 screen Z FIFO */                      \
    R(unsigned short, sz1)                                                     \
    R(unsigned short, sz2)                                                     \
    R(unsigned short, sz3)                                                     \
    R(int, mac0)          /* cop1 24 math accumulator (value) */               \
    R(int, mac1)          /* cop1 25 math accumulator (vector) */              \
    R(int, mac2)          /* cop1 26 math accumulator (vector) */              \
    R(int, mac3)          /* cop1 27 math accumulator (vector) */              \
    R(unsigned int, rgb0) /* cop1 20 color FIFO */                             \
    R(unsigned int, rgb1) /* cop1 21 */                                        \
    R(unsigned int, rgb2) /* cop1 22 */                                        \
    R(unsigned int, res1) /* cop1 23 (reserved) */                             \
    R(MATRIX, m)          /* cop2 0-7, rotation 3x3 + translation */           \
    R(MATRIX, l1)         /* cop2 8-15 light source 3x3 + bg color */          \
    R(MATRIX, l2)         /* cop2 16-23 light source 3x3 + bg color */         \
    R(int, ofx)           /* cop2 24 screen offset X */                        \
    R(int, ofy)           /* cop2 25 screen offset Y */                        \
    R(unsigned short, h)  /* cop2 26 projection plane distance */              \
    R(short, dqa)         /* cop2 27 depth queing parameter A (coeff) */       \
    R(int, dqb)           /* cop2 28 depth queing parameter B (s32) */         \
    R(short, zsf3)        /* cop2 29 average Z scale factor */                 \
    R(short, zsf4)        /* cop2 30 average Z scale factor */                 \
    R(unsigned int, flag) /* cop2 31 */

#ifdef GTE_64BIT
#define GTE_REG(type, name) static type gte_##name;
GTE_REGS(GTE_REG)
#define GTE(name) gte_##name
#else
#define GTE_REG(type, name) type name;
static struct {
    GTE_REGS(GTE_REG)
} gte;
#define GTE(name) gte.name
#endif

#define V0 GTE(v0)
#define V1 GTE(v1)
#define V2 GTE(v2)
#define RGBC GTE(rgbc)
#define OTZ GTE(otz)
#define IR0 GTE(ir0)
#define IR1 GTE(ir1)
#define IR2 GTE(ir2)
#define IR3 GTE(ir3)
#define SX0 GTE(sx0)
#define SY0 GTE(sy0)
#define SX1 GTE(sx1)
#define SY1 GTE(sy1)
#define SX2 GTE(sx2)
#define SY2 GTE(sy2)
#define SXP GTE(sxp)
#define SYP GTE(syp)
#define SZ0 GTE(sz0)
#define SZ1 GTE(sz1)
#define SZ2 GTE(sz2)
#define SZ3 GTE(sz3)
#define MAC0 GTE(mac0)
#define MAC1 GTE(mac1)
#define MAC2 GTE(mac2)
#define MAC3 GTE(mac3)
#define RGB0 GTE(rgb0)
#define RGB1 GTE(rgb1)
#define RGB2 GTE(rgb2)
#define RES1 GTE(res1)
#define M GTE(m)
#define L1 GTE(l1)
#define L2 GTE(l2)
#define OFX GTE(ofx)
#define OFY GTE(ofy)
#define H GTE(h)
#define DQA GTE(dqa)
#define DQB GTE(dqb)
#define ZSF3 GTE(zsf3)
#define ZSF4 GTE(zsf4)
#define FLAG GTE(flag)

// Packs a screen XY register pair the way the GTE data registers hold it.
// Both halves must be masked: SX/SY are signed, so promoting a negative SX to
// int would sign-extend over the whole upper half and clobber SY.
#define SXY(sx, sy)                                                            \
    (((unsigned int)(unsigned short)(sx)) |                                    \
     (((unsigned int)(unsigned short)(sy)) << 16))

static unsigned int pack_xy(short x, short y);
static void MVMVA(unsigned int cmd25);

// FLAG register bits
#define FLAG_MAC1_OVF_POS (1u << 30) // MAC1 overflow > +(1<<43)-1
#define FLAG_MAC2_OVF_POS (1u << 29)
#define FLAG_MAC3_OVF_POS (1u << 28)
#define FLAG_MAC1_OVF_NEG (1u << 27) // MAC1 overflow < -(1<<43)
#define FLAG_MAC2_OVF_NEG (1u << 26)
#define FLAG_MAC3_OVF_NEG (1u << 25)
#define FLAG_IR1_SAT (1u << 24)
#define FLAG_IR2_SAT (1u << 23)
#define FLAG_IR3_SAT (1u << 22)
#define FLAG_COL_R_SAT (1u << 21) // RGB FIFO R saturated to 0..ff
#define FLAG_COL_G_SAT (1u << 20)
#define FLAG_COL_B_SAT (1u << 19)
#define FLAG_SZ3_OTZ_SAT (1u << 18)  // SZ3 or OTZ saturated to 0..ffff
#define FLAG_DIV_OVF (1u << 17)      // Divide overflow
#define FLAG_MAC0_OVF_POS (1u << 16) // MAC0 overflow > +(1<<31)-1
#define FLAG_MAC0_OVF_NEG (1u << 15) // MAC0 overflow < -(1<<31)
#define FLAG_SX2_SAT (1u << 14)
#define FLAG_SY2_SAT (1u << 13)
#define FLAG_IR0_SAT (1u << 12)
#define FLAG_ERROR_MASK 0x7F87E000u
#define FLAG_ERROR (1u << 31)
#define FLAG_UPDATE_ERROR()                                                    \
    do {                                                                       \
        if (FLAG & FLAG_ERROR_MASK)                                            \
            FLAG |= FLAG_ERROR;                                                \
    } while (0)

#define CMD_SF(cmd) (((cmd) >> 19) & 1)
#define CMD_LM(cmd) (((cmd) >> 10) & 1)

#define rcossin_tbl psyz_rcossin_tbl

void InitGeom() {
    ZSF3 = 0x155;
    ZSF4 = 0x100;
    H = 1000;
    DQA = -0x1062;
    DQB = 0x140;
    OFX = 0;
    OFY = 0;
}

void SetGeomOffset(long ofx, long ofy) {
    OFX = (short)(ofx & 0xFFFF);
    OFY = (short)(ofy & 0xFFFF);
}

void SetGeomScreen(long h) { H = h; }

void SetRotMatrix(MATRIX* m) {
    M.m[0][0] = m->m[0][0];
    M.m[0][1] = m->m[0][1];
    M.m[0][2] = m->m[0][2];
    M.m[1][0] = m->m[1][0];
    M.m[1][1] = m->m[1][1];
    M.m[1][2] = m->m[1][2];
    M.m[2][0] = m->m[2][0];
    M.m[2][1] = m->m[2][1];
    M.m[2][2] = m->m[2][2];
}

void SetTransMatrix(MATRIX* m) {
    M.t[0] = m->t[0];
    M.t[1] = m->t[1];
    M.t[2] = m->t[2];
}

void SetTransVector(VECTOR* v) {
    M.t[0] = v->vx;
    M.t[1] = v->vy;
    M.t[2] = v->vz;
}

MATRIX* ReadRotMatrix(MATRIX* m) {
    *m = M;
    return m;
}

MATRIX* ReadLightMatrix(MATRIX* m) {
    *m = L1;
    return m;
}

MATRIX* ReadColorMatrix(MATRIX* m) {
    *m = L2;
    return m;
}

void ReadGeomOffset(int* x, int* y) {
    *x = OFX;
    *y = OFY;
}

long ReadGeomScreen(void) { return (short)H; }

static MATRIX s_matrixStack[20];
static int s_matrixStackDepth = 0;

void PushMatrix(void) {
    if (s_matrixStackDepth >= LEN(s_matrixStack)) {
        ERRORF("Can't push matrix,stack(max 20) is full!");
        return;
    }
    s_matrixStack[s_matrixStackDepth++] = M;
}

void PopMatrix(void) {
    if (s_matrixStackDepth <= 0) {
        ERRORF("Can't pop matrix,stack is empty!");
        return;
    }
    M = s_matrixStack[--s_matrixStackDepth];
}

void SetLightMatrix(MATRIX* m) {
    L1.m[0][0] = m->m[0][0];
    L1.m[0][1] = m->m[0][1];
    L1.m[0][2] = m->m[0][2];
    L1.m[1][0] = m->m[1][0];
    L1.m[1][1] = m->m[1][1];
    L1.m[1][2] = m->m[1][2];
    L1.m[2][0] = m->m[2][0];
    L1.m[2][1] = m->m[2][1];
    L1.m[2][2] = m->m[2][2];
}

void SetBackColor(long rbk, long gbk, long bbk) {
    L1.t[0] = (int)(rbk * 16);
    L1.t[1] = (int)(gbk * 16);
    L1.t[2] = (int)(bbk * 16);
}

void SetColorMatrix(MATRIX* m) {
    L2.m[0][0] = m->m[0][0];
    L2.m[0][1] = m->m[0][1];
    L2.m[0][2] = m->m[0][2];
    L2.m[1][0] = m->m[1][0];
    L2.m[1][1] = m->m[1][1];
    L2.m[1][2] = m->m[1][2];
    L2.m[2][0] = m->m[2][0];
    L2.m[2][1] = m->m[2][1];
    L2.m[2][2] = m->m[2][2];
}

void SetFarColor(long rfc, long gfc, long bfc) {
    L2.t[0] = (int)(rfc * 16);
    L2.t[1] = (int)(gfc * 16);
    L2.t[2] = (int)(bfc * 16);
}

void SetFogNear(long a, long h) {
    int fogNear = a;
    int screenDist = h;

    DQA = -(fogNear * 320) / screenDist;
    DQB = 0x1400000;
}

void SetFogNearFar(long a, long b, long h) {
    int fogNear = a;
    int fogFar = b;
    int screenDist = h;
    int range = fogFar - fogNear;
    int dqa;

    if (range < 100) {
        return;
    }
    dqa = ((-fogNear * fogFar / range) << 8) / screenDist;
    if (dqa < -0x8000) {
        dqa = -0x8000;
    }
    if (dqa > 0x7FFF) {
        dqa = 0x7FFF;
    }
    DQA = dqa;
    DQB = ((fogFar << 12) / range) << 12;
}

void Psyz_GteLdRgb(CVECTOR* v) { *(unsigned int*)&RGBC = *(unsigned int*)v; }
void Psyz_GteStRgb(CVECTOR* v) { *(unsigned int*)v = RGB2; }

void Psyz_GteLdRgb3(CVECTOR* v0, CVECTOR* v1, CVECTOR* v2) {
    RGB0 = *(unsigned int*)v0;
    RGB1 = *(unsigned int*)v1;
    RGB2 = *(unsigned int*)v2;
    *(unsigned int*)&RGBC = RGB2;
}

void Psyz_GteLdRgb3c(CVECTOR* v) { Psyz_GteLdRgb3(&v[0], &v[1], &v[2]); }

void Psyz_GteStRgb3(CVECTOR* v0, CVECTOR* v1, CVECTOR* v2) {
    *(unsigned int*)v0 = RGB0;
    *(unsigned int*)v1 = RGB1;
    *(unsigned int*)v2 = RGB2;
}

void Psyz_GteStRgb3G3(void* polyG3) {
    POLY_G3* poly = (POLY_G3*)polyG3;
    *(unsigned int*)&poly->r0 = RGB0;
    *(unsigned int*)&poly->r1 = RGB1;
    *(unsigned int*)&poly->r2 = RGB2;
}

void Psyz_GteStRgb3Gt3(void* polyGt3) {
    POLY_GT3* poly = (POLY_GT3*)polyGt3;
    *(unsigned int*)&poly->r0 = RGB0;
    *(unsigned int*)&poly->r1 = RGB1;
    *(unsigned int*)&poly->r2 = RGB2;
}

void Psyz_GteStRgb3G4(void* polyG4) {
    POLY_G4* poly = (POLY_G4*)polyG4;
    *(unsigned int*)&poly->r0 = RGB0;
    *(unsigned int*)&poly->r1 = RGB1;
    *(unsigned int*)&poly->r2 = RGB2;
}

void Psyz_GteStRgb3Gt4(void* polyGt4) {
    POLY_GT4* poly = (POLY_GT4*)polyGt4;
    *(unsigned int*)&poly->r0 = RGB0;
    *(unsigned int*)&poly->r1 = RGB1;
    *(unsigned int*)&poly->r2 = RGB2;
}

void Psyz_GteLdDp(long p) { IR0 = (short)p; }

void Psyz_GteLdSz3(long sz1, long sz2, long sz3) {
    SZ1 = (u16)sz1;
    SZ2 = (u16)sz2;
    SZ3 = (u16)sz3;
}

void Psyz_GteLdSz4(long sz0, long sz1, long sz2, long sz3) {
    SZ0 = (u16)sz0;
    Psyz_GteLdSz3(sz1, sz2, sz3);
}

void Psyz_GteLdClmv(void* p) {
    short* s = (short*)p;
    IR1 = s[0];
    IR2 = s[3];
    IR3 = s[6];
}

void Psyz_GteStClmv(void* p) {
    short* s = (short*)p;
    s[0] = IR1;
    s[3] = IR2;
    s[6] = IR3;
}

void Psyz_GteLdTr(long tx, long ty, long tz) {
    M.t[0] = (int)tx;
    M.t[1] = (int)ty;
    M.t[2] = (int)tz;
}

void Psyz_GteLdTx(long v) { M.t[0] = (int)v; }
void Psyz_GteLdTy(long v) { M.t[1] = (int)v; }
void Psyz_GteLdTz(long v) { M.t[2] = (int)v; }

long SquareRoot0_impl(long a);
long SquareRoot0(long a) { return SquareRoot0_impl(a); }

long SquareRoot12_impl(long a);
long SquareRoot12(long a) { return SquareRoot12_impl(a); }

int rsin(int a) {
    GTE_TABLES();
    if (a < 0) {
        return -(int)rcossin_tbl[-a & 0xFFF][0];
    }
    return (int)rcossin_tbl[a & 0xFFF][0];
}

int rcos(int a) {
    GTE_TABLES();
    if (a < 0) {
        a = -a;
    }
    return (int)rcossin_tbl[a & 0xFFF][1];
}

static void rcossin(int a, int* c, int* s) {
    GTE_TABLES();
    if (a < 0) {
        a = -a;
        *c = (int)rcossin_tbl[a & 0xFFF][1];
        *s = -(int)rcossin_tbl[a & 0xFFF][0];
    } else {
        *c = (int)rcossin_tbl[a & 0xFFF][1];
        *s = (int)rcossin_tbl[a & 0xFFF][0];
    }
}

MATRIX* RotMatrix(SVECTOR* r, MATRIX* m) {
    int sx, cx, sy, nsy, cy, sz, cz;
    int t;

    rcossin(r->vx, &cx, &sx);
    rcossin(r->vy, &cy, &sy);
    nsy = -sy;

    m->m[0][2] = sy;
    m->m[1][2] = -(cy * sx) >> 12;
    m->m[2][2] = (cy * cx) >> 12;

    rcossin(r->vz, &cz, &sz);

    m->m[0][0] = (cz * cy) >> 12;
    m->m[0][1] = -(sz * cy) >> 12;

    t = (cz * nsy) >> 12;
    m->m[1][0] = ((sz * cx) >> 12) - ((t * sx) >> 12);
    m->m[2][0] = ((sz * sx) >> 12) + ((t * cx) >> 12);

    t = (sz * nsy) >> 12;
    m->m[1][1] = ((cz * cx) >> 12) + ((t * sx) >> 12);
    m->m[2][1] = ((cz * sx) >> 12) - ((t * cx) >> 12);

    return m;
}

MATRIX* RotMatrixY(long r, MATRIX* m) {
    int c, s;
    int a0 = m->m[0][0], a1 = m->m[0][1], a2 = m->m[0][2];
    int b0 = m->m[2][0], b1 = m->m[2][1], b2 = m->m[2][2];

    rcossin((short)r, &c, &s);
    m->m[0][0] = (short)((c * a0 + s * b0) >> 12);
    m->m[0][1] = (short)((c * a1 + s * b1) >> 12);
    m->m[0][2] = (short)((c * a2 + s * b2) >> 12);
    m->m[2][0] = (short)((c * b0 - s * a0) >> 12);
    m->m[2][1] = (short)((c * b1 - s * a1) >> 12);
    m->m[2][2] = (short)((c * b2 - s * a2) >> 12);
    return m;
}

MATRIX* RotMatrixX(long r, MATRIX* m) {
    int c, s;
    int a0 = m->m[1][0], a1 = m->m[1][1], a2 = m->m[1][2];
    int b0 = m->m[2][0], b1 = m->m[2][1], b2 = m->m[2][2];

    rcossin((short)r, &c, &s);
    m->m[1][0] = (short)((c * a0 - s * b0) >> 12);
    m->m[1][1] = (short)((c * a1 - s * b1) >> 12);
    m->m[1][2] = (short)((c * a2 - s * b2) >> 12);
    m->m[2][0] = (short)((s * a0 + c * b0) >> 12);
    m->m[2][1] = (short)((s * a1 + c * b1) >> 12);
    m->m[2][2] = (short)((s * a2 + c * b2) >> 12);
    return m;
}

MATRIX* RotMatrixZ(long r, MATRIX* m) {
    int c, s;
    int a0 = m->m[0][0], a1 = m->m[0][1], a2 = m->m[0][2];
    int b0 = m->m[1][0], b1 = m->m[1][1], b2 = m->m[1][2];

    rcossin((short)r, &c, &s);
    m->m[0][0] = (short)((c * a0 - s * b0) >> 12);
    m->m[0][1] = (short)((c * a1 - s * b1) >> 12);
    m->m[0][2] = (short)((c * a2 - s * b2) >> 12);
    m->m[1][0] = (short)((s * a0 + c * b0) >> 12);
    m->m[1][1] = (short)((s * a1 + c * b1) >> 12);
    m->m[1][2] = (short)((s * a2 + c * b2) >> 12);
    return m;
}

MATRIX* RotMatrixYXZ(SVECTOR* r, MATRIX* m) {
    int sx, cx, sy, cy, sz, cz;
    int sysx, cysx;

    rcossin(r->vx, &cx, &sx);
    rcossin(r->vy, &cy, &sy);
    rcossin(r->vz, &cz, &sz);

    sysx = (sy * sx) >> 12;
    cysx = (cy * sx) >> 12;

    m->m[0][0] = ((cy * cz) >> 12) + ((sysx * sz) >> 12);
    m->m[0][1] = ((sysx * cz) >> 12) - ((cy * sz) >> 12);
    m->m[0][2] = (sy * cx) >> 12;
    m->m[1][0] = (cx * sz) >> 12;
    m->m[1][1] = (cx * cz) >> 12;
    m->m[1][2] = -sx;
    m->m[2][0] = ((cysx * sz) >> 12) - ((sy * cz) >> 12);
    m->m[2][1] = ((sy * sz) >> 12) + ((cysx * cz) >> 12);
    m->m[2][2] = (cy * cx) >> 12;

    return m;
}

MATRIX* RotMatrixZYX(SVECTOR* r, MATRIX* m) {
    int sx, cx, sy, cy, sz, cz;
    int sysx, sycx;

    rcossin(r->vx, &cx, &sx);
    rcossin(r->vy, &cy, &sy);
    rcossin(r->vz, &cz, &sz);

    sysx = (sy * sx) >> 12;
    sycx = (sy * cx) >> 12;

    m->m[0][0] = (cy * cz) >> 12;
    m->m[0][1] = ((sysx * cz) >> 12) - ((sz * cx) >> 12);
    m->m[0][2] = ((sycx * cz) >> 12) + ((sx * sz) >> 12);
    m->m[1][0] = (sz * cy) >> 12;
    m->m[1][1] = ((sysx * sz) >> 12) + ((cx * cz) >> 12);
    m->m[1][2] = ((sycx * sz) >> 12) - ((sx * cz) >> 12);
    m->m[2][0] = -sy;
    m->m[2][1] = (sx * cy) >> 12;
    m->m[2][2] = (cx * cy) >> 12;

    return m;
}

MATRIX* TransMatrix(MATRIX* m, VECTOR* v) {
    m->t[0] = v->vx;
    m->t[1] = v->vy;
    m->t[2] = v->vz;
    return m;
}

MATRIX* ScaleMatrix(MATRIX* m, VECTOR* v) {
    int sx = v->vx, sy = v->vy, sz = v->vz;
    int i;
    for (i = 0; i < 3; i++) {
        m->m[i][0] = (short)(((int)m->m[i][0] * sx) >> 12);
        m->m[i][1] = (short)(((int)m->m[i][1] * sy) >> 12);
        m->m[i][2] = (short)(((int)m->m[i][2] * sz) >> 12);
    }
    return m;
}

static inline void mat_vec(int sf, int lm, const short (*m)[3], int vx, int vy,
                           int vz, int t1, int t2, int t3);

MATRIX* MulMatrix(MATRIX* m0, MATRIX* m1) {
    MATRIX r;
    int j;

    for (j = 0; j < 3; j++) {
        FLAG = 0;
        mat_vec(1, 0, m0->m, m1->m[0][j], m1->m[1][j], m1->m[2][j], 0, 0, 0);
        r.m[0][j] = IR1;
        r.m[1][j] = IR2;
        r.m[2][j] = IR3;
    }
    V0.vx = m1->m[0][2];
    V0.vy = m1->m[1][2];
    V0.vz = m1->m[2][2];
    FLAG_UPDATE_ERROR();

    m0->m[0][0] = r.m[0][0];
    m0->m[0][1] = r.m[0][1];
    m0->m[0][2] = r.m[0][2];
    m0->m[1][0] = r.m[1][0];
    m0->m[1][1] = r.m[1][1];
    m0->m[1][2] = r.m[1][2];
    m0->m[2][0] = r.m[2][0];
    m0->m[2][1] = r.m[2][1];
    m0->m[2][2] = r.m[2][2];
    return m0;
}

MATRIX* SetMulMatrix(MATRIX* m0, MATRIX* m1) {
    MATRIX r;
    int j;

    for (j = 0; j < 3; j++) {
        FLAG = 0;
        mat_vec(1, 0, m0->m, m1->m[0][j], m1->m[1][j], m1->m[2][j], 0, 0, 0);
        r.m[0][j] = IR1;
        r.m[1][j] = IR2;
        r.m[2][j] = IR3;
    }
    V0.vx = m1->m[0][2];
    V0.vy = m1->m[1][2];
    V0.vz = m1->m[2][2];
    FLAG_UPDATE_ERROR();
    SetRotMatrix(&r);
    return m0;
}

MATRIX* CompMatrix(MATRIX* m0, MATRIX* m1, MATRIX* m2) {
    MATRIX r;
    int j;

    for (j = 0; j < 3; j++) {
        FLAG = 0;
        mat_vec(1, 0, m0->m, m1->m[0][j], m1->m[1][j], m1->m[2][j], 0, 0, 0);
        r.m[0][j] = IR1;
        r.m[1][j] = IR2;
        r.m[2][j] = IR3;
    }

    V0.vx = (short)m1->t[0];
    V0.vy = (short)m1->t[1];
    V0.vz = (short)m1->t[2];
    FLAG = 0;
    mat_vec(1, 0, m0->m, V0.vx, V0.vy, V0.vz, 0, 0, 0);
    FLAG_UPDATE_ERROR();
    r.t[0] = MAC1 + m0->t[0];
    r.t[1] = MAC2 + m0->t[1];
    r.t[2] = MAC3 + m0->t[2];

    *m2 = r;
    return m2;
}

// RTPS, RTPT, NCLIP, AVSZ3, AVSZ4 are implementations after
// https://problemkaputt.de/psxspx-gte-coordinate-calculation-commands.htm

// PSX divider table (UNR). Entry i estimates 1 / (1 + i/256) used in the
// Newton-Raphson step for the (H << 17) / SZ3 calculation in RTPS.
#define unr_table psyz_unr_table

// The helpers below are macros so that -O0 builds inline them too.
// The keyword `inline` is a compiler hint, and doesn't guarantee inlining.

#if defined(__GNUC__) || defined(__clang__)
// Unix compilers use the highly performant byte code clz to count bits.
#define CLZ16(x) ((unsigned)__builtin_clz((unsigned)(x)) - 16u)
#else
// The equivalent of the built-in clz for MSVC is _BitScanReverse.
// NOTE _BitScanReverse is not a function, it's a compiler compiler intrinsic!
static unsigned clz16(unsigned x) {
#if defined(_MSC_VER)
    unsigned long bit;
    _BitScanReverse(&bit, x);
    return 15u - (unsigned)bit;
#else
    // Otherwise, fall back to the slowest way of counting bits for a value.
    unsigned z = 0;
    while ((x & 0x8000) == 0) {
        x <<= 1;
        z++;
    }
    return z;
#endif
}
#define CLZ16(x) clz16(x)
#endif

// PSX GTE divider: out = (h << 17) / sz3 tops at 1FFFFh. Needs h < sz3 * 2.
// Use the Newton-Raphson algorithm.
#define GTE_DIVIDE(out, h, sz3)                                                \
    do {                                                                       \
        unsigned dv_z;                                                         \
        GTE_TABLES();                                                          \
        dv_z = CLZ16(sz3);                                                     \
        unsigned dv_n = (unsigned)(h) << dv_z;                                 \
        unsigned dv_d = (unsigned)(sz3) << dv_z;                               \
        unsigned dv_u = unr_table[(dv_d - 0x7FC0) >> 7] + 0x101;               \
        unsigned long long dv_r;                                               \
        dv_d = (0x2000080u - dv_d * dv_u) >> 8;                                \
        dv_d = (0x0000080u + dv_d * dv_u) >> 8;                                \
        dv_r = ((unsigned long long)dv_n * dv_d + 0x8000ull) >> 16;            \
        (out) = dv_r > 0x1FFFFu ? 0x1FFFF : (int)dv_r;                         \
    } while (0)

// out = v clamped to lo..hi, raising bit in f when it clamps.
// The compiler should be smart enough to know how to inline and optimize it.
#define SAT_FLAG(out, v, lo, hi, bit, f)                                       \
    do {                                                                       \
        int sat_v = (v);                                                       \
        if (sat_v < (lo) || sat_v > (hi)) {                                    \
            (f) |= (bit);                                                      \
            sat_v = sat_v < (lo) ? (lo) : (hi);                                \
        }                                                                      \
        (out) = sat_v;                                                         \
    } while (0)

// IR1..3 saturation. lm=1 clamps to 0..+7FFF, lm=0 clamps to -8000..+7FFF.
#define IR_SAT(out, v, lm, bit)                                                \
    do {                                                                       \
        int irs_v = (v), irs_lo = (lm) ? 0 : -0x8000;                          \
        if (irs_v < irs_lo || irs_v > 0x7FFF)                                  \
            FLAG |= (bit);                                                     \
        (out) = (short)CLAMP(irs_v, irs_lo, 0x7FFF);                           \
    } while (0)

// MAC0 overflow of a 16.16 value whose upper half is hi
#define MAC0_OVF(hi, f)                                                        \
    do {                                                                       \
        if ((unsigned)((hi) + 0x8000) > 0xFFFFu)                               \
            (f) |= (hi) < 0 ? FLAG_MAC0_OVF_NEG : FLAG_MAC0_OVF_POS;           \
    } while (0)

#ifdef GTE_64BIT
#define MAC_MUL(a, b) ((long long)(a) * (b))
#define MAC44(hi, low, t, a, b, c, idx, f)                                     \
    do {                                                                       \
        long long mac_v = (long long)(t) * 4096 + (a) + (b) + (c);             \
        if ((unsigned long long)(mac_v + (1LL << 43)) >> 44)                   \
            (f) |=                                                             \
                (mac_v < 0 ? FLAG_MAC1_OVF_NEG : FLAG_MAC1_OVF_POS) >> (idx);  \
        (low) = (int)mac_v;                                                    \
        (hi) = (int)(mac_v >> 12);                                             \
    } while (0)
#define MUL_DIV_HI(d, x) ((int)(((long long)(d) * (x)) >> 16))
#define RTP_DEPTH(div, f)                                                      \
    do {                                                                       \
        long long dq_m = (long long)(div) * DQA + DQB;                         \
        int dq_ir;                                                             \
        if ((unsigned long long)(dq_m + 0x80000000LL) >> 32)                   \
            (f) |= dq_m < 0 ? FLAG_MAC0_OVF_NEG : FLAG_MAC0_OVF_POS;           \
        MAC0 = (int)dq_m;                                                      \
        if (dq_m < 0 || dq_m > 0x1000000)                                      \
            (f) |= FLAG_IR0_SAT;                                               \
        dq_ir = (int)(dq_m >> 12);                                             \
        IR0 = (short)CLAMP(dq_ir, 0, 0x1000);                                  \
    } while (0)
#define NCLIP_CALC(out, x0, y0, x1, y1, x2, y2, f)                             \
    do {                                                                       \
        int nc_x0 = (x0), nc_y0 = (y0), nc_x1 = (x1), nc_y1 = (y1);            \
        int nc_x2 = (x2), nc_y2 = (y2);                                        \
        long long nc_a = (long long)nc_x0 * (nc_y1 - nc_y2) +                  \
                         (long long)nc_x1 * (nc_y2 - nc_y0);                   \
        long long nc_b = nc_a + (long long)nc_x2 * (nc_y0 - nc_y1);            \
        if (nc_a != (int)nc_a)                                                 \
            (f) |= nc_a < 0 ? FLAG_MAC0_OVF_NEG : FLAG_MAC0_OVF_POS;           \
        if (nc_b != (int)nc_b)                                                 \
            (f) |= nc_b < 0 ? FLAG_MAC0_OVF_NEG : FLAG_MAC0_OVF_POS;           \
        (out) = (int)nc_b;                                                     \
    } while (0)

#else
#define MAC_MUL(a, b) ((a) * (b))
#define MAC44(hi, low, t, a, b, c, idx, f)                                     \
    do {                                                                       \
        int mac_t = (t), mac_a = (a), mac_b = (b), mac_c = (c);                \
        unsigned mac_w = (unsigned)mac_a + (unsigned)mac_b + (unsigned)mac_c;  \
        int mac_q = (mac_a >> 12) + (mac_b >> 12) + (mac_c >> 12);             \
        int mac_h = mac_q + (int)((mac_w - ((unsigned)mac_q << 12)) >> 12);    \
        int mac_v = (int)((unsigned)mac_t + (unsigned)mac_h);                  \
        if (((mac_t ^ mac_v) & (mac_h ^ mac_v)) < 0)                           \
            (f) |=                                                             \
                (mac_h < 0 ? FLAG_MAC1_OVF_NEG : FLAG_MAC1_OVF_POS) >> (idx);  \
        (low) = (int)(((unsigned)mac_t << 12) + mac_w);                        \
        (hi) = mac_v;                                                          \
    } while (0)
#define MUL_DIV_HI(d, x)                                                       \
    ((int)((unsigned)(d) >> 16) * (x) + (((int)((d) & 0xFFFF) * (x)) >> 16))
#define RTP_DEPTH(div, f)                                                      \
    do {                                                                       \
        int dq_p = (int)((div) & 0xFFFF) * DQA;                                \
        unsigned dq_lo = (unsigned)(dq_p & 0xFFFF) + (DQB & 0xFFFF);           \
        int dq_hi = (int)((unsigned)(div) >> 16) * DQA + (dq_p >> 16) +        \
                    (DQB >> 16) + (int)(dq_lo >> 16);                          \
        int dq_ir;                                                             \
        dq_lo &= 0xFFFF;                                                       \
        MAC0_OVF(dq_hi, f);                                                    \
        MAC0 = (int)(((unsigned)dq_hi << 16) | dq_lo);                         \
        if ((unsigned)dq_hi > 0x100 || (dq_hi == 0x100 && dq_lo))              \
            (f) |= FLAG_IR0_SAT;                                               \
        dq_ir = dq_hi * 16 + (int)(dq_lo >> 12);                               \
        IR0 = (short)CLAMP(dq_ir, 0, 0x1000);                                  \
    } while (0)
#define NCLIP_CALC(out, x0, y0, x1, y1, x2, y2, f)                             \
    do {                                                                       \
        int nc_x0 = (x0), nc_y0 = (y0), nc_x1 = (x1), nc_y1 = (y1);            \
        int nc_x2 = (x2), nc_y2 = (y2);                                        \
        int nc_p0 = nc_x0 * (nc_y1 - nc_y2);                                   \
        int nc_p1 = nc_x1 * (nc_y2 - nc_y0);                                   \
        int nc_p2 = nc_x2 * (nc_y0 - nc_y1);                                   \
        int nc_s = (int)((unsigned)nc_p0 + (unsigned)nc_p1);                   \
        int nc_t = (int)((unsigned)nc_s + (unsigned)nc_p2);                    \
        int nc_c = 0;                                                          \
        if (((nc_p0 ^ nc_s) & (nc_p1 ^ nc_s)) < 0) {                           \
            nc_c = nc_p0 < 0 ? -1 : 1;                                         \
            (f) |= nc_c < 0 ? FLAG_MAC0_OVF_NEG : FLAG_MAC0_OVF_POS;           \
        }                                                                      \
        if (((nc_s ^ nc_t) & (nc_p2 ^ nc_t)) < 0)                              \
            nc_c += nc_s < 0 ? -1 : 1;                                         \
        if (nc_c)                                                              \
            (f) |= nc_c < 0 ? FLAG_MAC0_OVF_NEG : FLAG_MAC0_OVF_POS;           \
        (out) = nc_t;                                                          \
    } while (0)
#endif

// Perspective transformation of one vertex into caller locals.
#define RTP_VERTEX(                                                            \
    sf, lm, x, y, z, f, div, mac1, mac2, mac3, ir1, ir2, ir3, sx, sy, sz)      \
    do {                                                                       \
        int rv_x = (x), rv_y = (y), rv_z = (z);                                \
        int rv_h1, rv_h2, rv_h3, rv_l1, rv_l2, rv_l3;                          \
        MAC44(rv_h1, rv_l1, M.t[0], MAC_MUL(M.m[0][0], rv_x),                  \
              MAC_MUL(M.m[0][1], rv_y), MAC_MUL(M.m[0][2], rv_z), 0, f);       \
        MAC44(rv_h2, rv_l2, M.t[1], MAC_MUL(M.m[1][0], rv_x),                  \
              MAC_MUL(M.m[1][1], rv_y), MAC_MUL(M.m[1][2], rv_z), 1, f);       \
        MAC44(rv_h3, rv_l3, M.t[2], MAC_MUL(M.m[2][0], rv_x),                  \
              MAC_MUL(M.m[2][1], rv_y), MAC_MUL(M.m[2][2], rv_z), 2, f);       \
        (mac1) = (sf) ? rv_h1 : rv_l1;                                         \
        (mac2) = (sf) ? rv_h2 : rv_l2;                                         \
        (mac3) = (sf) ? rv_h3 : rv_l3;                                         \
        SAT_FLAG(ir1, mac1, (lm) ? 0 : -0x8000, 0x7FFF, FLAG_IR1_SAT, f);      \
        SAT_FLAG(ir2, mac2, (lm) ? 0 : -0x8000, 0x7FFF, FLAG_IR2_SAT, f);      \
        (ir3) = CLAMP(mac3, (lm) ? 0 : -0x8000, 0x7FFF);                       \
        if (rv_h3 < -0x8000 || rv_h3 > 0x7FFF)                                 \
            (f) |= FLAG_IR3_SAT;                                               \
        SAT_FLAG(sz, rv_h3, 0, 0xFFFF, FLAG_SZ3_OTZ_SAT, f);                   \
        if (H >= (sz) * 2) {                                                   \
            (f) |= FLAG_DIV_OVF;                                               \
            (div) = 0x1FFFF;                                                   \
        } else {                                                               \
            GTE_DIVIDE(div, H, sz);                                            \
        }                                                                      \
        (sx) = OFX + MUL_DIV_HI(div, ir1);                                     \
        MAC0_OVF(sx, f);                                                       \
        SAT_FLAG(sx, sx, -0x400, 0x3FF, FLAG_SX2_SAT, f);                      \
        (sy) = OFY + MUL_DIV_HI(div, ir2);                                     \
        MAC0_OVF(sy, f);                                                       \
        SAT_FLAG(sy, sy, -0x400, 0x3FF, FLAG_SY2_SAT, f);                      \
    } while (0)

#define RTP_STORE_MAC_IR()                                                     \
    do {                                                                       \
        MAC1 = rt_mac1;                                                        \
        MAC2 = rt_mac2;                                                        \
        MAC3 = rt_mac3;                                                        \
        IR1 = (short)rt_ir1;                                                   \
        IR2 = (short)rt_ir2;                                                   \
        IR3 = (short)rt_ir3;                                                   \
    } while (0)

// RTPS on V0. sxy gets the packed screen XY,o callers never read back SX2/SY2.
#define RTPS_BODY(sf, lm, sxy)                                                 \
    do {                                                                       \
        FLAG = 0;                                                              \
        int rt_div, rt_mac1, rt_mac2, rt_mac3, rt_ir1, rt_ir2, rt_ir3;         \
        int rt_sx, rt_sy, rt_sz;                                               \
        RTP_VERTEX(sf, lm, V0.vx, V0.vy, V0.vz, FLAG, rt_div, rt_mac1,         \
                   rt_mac2, rt_mac3, rt_ir1, rt_ir2, rt_ir3, rt_sx, rt_sy,     \
                   rt_sz);                                                     \
        SZ0 = SZ1;                                                             \
        SZ1 = SZ2;                                                             \
        SZ2 = SZ3;                                                             \
        SZ3 = (unsigned short)rt_sz;                                           \
        SX0 = SX1;                                                             \
        SY0 = SY1;                                                             \
        SX1 = SX2;                                                             \
        SY1 = SY2;                                                             \
        SX2 = (short)rt_sx;                                                    \
        SY2 = (short)rt_sy;                                                    \
        SXP = (short)rt_sx;                                                    \
        SYP = (short)rt_sy;                                                    \
        RTP_STORE_MAC_IR();                                                    \
        RTP_DEPTH(rt_div, FLAG);                                               \
        FLAG_UPDATE_ERROR();                                                   \
        (sxy) = SXY(rt_sx, rt_sy);                                             \
    } while (0)

// RTPT on V0..V2, sxy0..2 receive the packed screen XY
#define RTPT_BODY(sf, lm, sxy0, sxy1, sxy2)                                    \
    do {                                                                       \
        FLAG = 0;                                                              \
        int rt_div, rt_mac1, rt_mac2, rt_mac3, rt_ir1, rt_ir2, rt_ir3;         \
        int rt_sx, rt_sy, rt_sz;                                               \
        SZ0 = SZ3;                                                             \
        RTP_VERTEX(sf, lm, V0.vx, V0.vy, V0.vz, FLAG, rt_div, rt_mac1,         \
                   rt_mac2, rt_mac3, rt_ir1, rt_ir2, rt_ir3, rt_sx, rt_sy,     \
                   rt_sz);                                                     \
        SZ1 = (unsigned short)rt_sz;                                           \
        SX0 = (short)rt_sx;                                                    \
        SY0 = (short)rt_sy;                                                    \
        (sxy0) = SXY(rt_sx, rt_sy);                                            \
        RTP_VERTEX(sf, lm, V1.vx, V1.vy, V1.vz, FLAG, rt_div, rt_mac1,         \
                   rt_mac2, rt_mac3, rt_ir1, rt_ir2, rt_ir3, rt_sx, rt_sy,     \
                   rt_sz);                                                     \
        SZ2 = (unsigned short)rt_sz;                                           \
        SX1 = (short)rt_sx;                                                    \
        SY1 = (short)rt_sy;                                                    \
        (sxy1) = SXY(rt_sx, rt_sy);                                            \
        RTP_VERTEX(sf, lm, V2.vx, V2.vy, V2.vz, FLAG, rt_div, rt_mac1,         \
                   rt_mac2, rt_mac3, rt_ir1, rt_ir2, rt_ir3, rt_sx, rt_sy,     \
                   rt_sz);                                                     \
        SZ3 = (unsigned short)rt_sz;                                           \
        SX2 = (short)rt_sx;                                                    \
        SY2 = (short)rt_sy;                                                    \
        SXP = (short)rt_sx;                                                    \
        SYP = (short)rt_sy;                                                    \
        (sxy2) = SXY(rt_sx, rt_sy);                                            \
        RTP_STORE_MAC_IR();                                                    \
        RTP_DEPTH(rt_div, FLAG);                                               \
        FLAG_UPDATE_ERROR();                                                   \
    } while (0)

void Psyz_GteRtps(void) {
    unsigned sxy;
    RTPS_BODY(1, 0, sxy);
    (void)sxy;
}

void Psyz_GteRtpt(void) {
    unsigned sxy0, sxy1, sxy2;
    RTPT_BODY(1, 0, sxy0, sxy1, sxy2);
    (void)sxy0, (void)sxy1, (void)sxy2;
}

// Perspective Transformation. cmd25 is the full 25-bit cop2 imm.
static void RTPS(unsigned int cmd25) {
    int sf = CMD_SF(cmd25), lm = CMD_LM(cmd25);
    unsigned sxy;
    if (sf && !lm) {
        Psyz_GteRtps();
        return;
    }
    RTPS_BODY(sf, lm, sxy);
    (void)sxy;
}

static void RTPT(unsigned int cmd25) {
    int sf = CMD_SF(cmd25), lm = CMD_LM(cmd25);
    unsigned sxy0, sxy1, sxy2;
    if (sf && !lm) {
        Psyz_GteRtpt();
        return;
    }
    RTPT_BODY(sf, lm, sxy0, sxy1, sxy2);
    (void)sxy0, (void)sxy1, (void)sxy2;
}

// MAC/IR = m * v + t, flags ORed into FLAG
static inline void mat_vec(int sf, int lm, const short (*m)[3], int vx, int vy,
                           int vz, int t1, int t2, int t3) {
    int m1, m2, m3, low1, low2, low3, ir1, ir2, ir3;
    int ir_lo = lm ? 0 : -0x8000;
    MAC44(m1, low1, t1, MAC_MUL(m[0][0], vx), MAC_MUL(m[0][1], vy),
          MAC_MUL(m[0][2], vz), 0, FLAG);
    MAC44(m2, low2, t2, MAC_MUL(m[1][0], vx), MAC_MUL(m[1][1], vy),
          MAC_MUL(m[1][2], vz), 1, FLAG);
    MAC44(m3, low3, t3, MAC_MUL(m[2][0], vx), MAC_MUL(m[2][1], vy),
          MAC_MUL(m[2][2], vz), 2, FLAG);
    m1 = sf ? m1 : low1;
    m2 = sf ? m2 : low2;
    m3 = sf ? m3 : low3;
    MAC1 = m1;
    MAC2 = m2;
    MAC3 = m3;
    SAT_FLAG(ir1, m1, ir_lo, 0x7FFF, FLAG_IR1_SAT, FLAG);
    SAT_FLAG(ir2, m2, ir_lo, 0x7FFF, FLAG_IR2_SAT, FLAG);
    SAT_FLAG(ir3, m3, ir_lo, 0x7FFF, FLAG_IR3_SAT, FLAG);
    IR1 = (short)ir1;
    IR2 = (short)ir2;
    IR3 = (short)ir3;
}

// MVMVA operand decoding per psx-spx: matrix mx, vector vx, translation cv
static inline void matrix_vec_mul(int sf, int lm, int mx, int vx, int cv) {
    short garbage[3][3];
    const short (*m)[3];
    const int* t;
    static const int no_t[3] = {0, 0, 0};
    int x, y, z;

    switch (mx) {
    case 0:
        m = M.m;
        break;
    case 1:
        m = L1.m;
        break;
    case 2:
        m = L2.m;
        break;
    default: {
        // mx=3 "garbage matrix" per psx-spx:
        // row 0 = (-R<<4, R<<4, IR0), row 1 = RT13 x3, row 2 = RT22 x3
        short r = (short)(((unsigned char*)&RGBC)[0] << 4);
        garbage[0][0] = (short)-r;
        garbage[0][1] = r;
        garbage[0][2] = IR0;
        garbage[1][0] = garbage[1][1] = garbage[1][2] = M.m[0][2];
        garbage[2][0] = garbage[2][1] = garbage[2][2] = M.m[1][1];
        m = garbage;
        break;
    }
    }
    switch (vx) {
    case 0:
        x = V0.vx, y = V0.vy, z = V0.vz;
        break;
    case 1:
        x = V1.vx, y = V1.vy, z = V1.vz;
        break;
    case 2:
        x = V2.vx, y = V2.vy, z = V2.vz;
        break;
    default:
        x = IR1, y = IR2, z = IR3;
        break;
    }
    t = cv == 0 ? M.t : cv == 1 ? L1.t : cv == 2 ? L2.t : no_t;
    if (cv == 2) {
        // FC bug: FC<<12 + M[i][0]*V_x only raises flags, then is discarded
        int hi, low;
        MAC44(hi, low, t[0], MAC_MUL(m[0][0], x), 0, 0, 0, FLAG);
        MAC44(hi, low, t[1], MAC_MUL(m[1][0], x), 0, 0, 1, FLAG);
        MAC44(hi, low, t[2], MAC_MUL(m[2][0], x), 0, 0, 2, FLAG);
        (void)hi, (void)low;
        x = 0;
        t = no_t;
    }
    mat_vec(sf, lm, m, x, y, z, t[0], t[1], t[2]);
}

static inline int far_color_diff(int fc, int in, int shift, int idx) {
    long long v = (long long)fc * 4096 - in;
    int d = (int)(v >> shift);
    if (v >= (1LL << 43)) {
        FLAG |= FLAG_MAC1_OVF_POS >> idx;
    } else if (v < -(1LL << 43)) {
        FLAG |= FLAG_MAC1_OVF_NEG >> idx;
    }
    if (d < -0x8000 || d > 0x7FFF) {
        FLAG |= FLAG_IR1_SAT >> idx;
        return d < 0 ? -0x8000 : 0x7FFF;
    }
    return d;
}

// Depth-cue subroutine: MAC_n = inN + IR0 * sat_s16((FC_n<<12 - inN) >> sf*12),
// shifted right by sf*12. Used by DPCS/DPCT/DCPL/INTPL/NCDS/NCDT/CDP.
//
// Callers pass inN that fits in s32 ((RGB<<4)*IR, IR<<12, or RGB<<16). FC<<12
// is the only 44-bit-capable term; do that one step in s64, then drop back to
// s32 once the diff has been saturated to s16.
#define DEPTH_CUE(sf, lm, inR, inG, inB)                                       \
    do {                                                                       \
        int dc_s = (sf) ? 12 : 0;                                              \
        int dc_r = (inR), dc_g = (inG), dc_b = (inB);                          \
        int dc_dr = far_color_diff(L2.t[0], dc_r, dc_s, 0);                    \
        int dc_dg = far_color_diff(L2.t[1], dc_g, dc_s, 1);                    \
        int dc_db = far_color_diff(L2.t[2], dc_b, dc_s, 2);                    \
        MAC1 = (dc_r + IR0 * dc_dr) >> dc_s;                                   \
        MAC2 = (dc_g + IR0 * dc_dg) >> dc_s;                                   \
        MAC3 = (dc_b + IR0 * dc_db) >> dc_s;                                   \
        IR_SAT(IR1, MAC1, lm, FLAG_IR1_SAT);                                   \
        IR_SAT(IR2, MAC2, lm, FLAG_IR2_SAT);                                   \
        IR_SAT(IR3, MAC3, lm, FLAG_IR3_SAT);                                   \
    } while (0)

// color_apply: MAC = (RGB << 4) * IR  >> sf*12. Used by CC, NCCS/NCCT.
// (RGB byte)<<4 fits in s12; * s16 IR fits in s28 → s32 multiply suffices.
#define COLOR_APPLY(sf, lm)                                                    \
    do {                                                                       \
        int ca_s = (sf) ? 12 : 0;                                              \
        MAC1 = ((((unsigned char*)&RGBC)[0] << 4) * IR1) >> ca_s;              \
        MAC2 = ((((unsigned char*)&RGBC)[1] << 4) * IR2) >> ca_s;              \
        MAC3 = ((((unsigned char*)&RGBC)[2] << 4) * IR3) >> ca_s;              \
        IR_SAT(IR1, MAC1, lm, FLAG_IR1_SAT);                                   \
        IR_SAT(IR2, MAC2, lm, FLAG_IR2_SAT);                                   \
        IR_SAT(IR3, MAC3, lm, FLAG_IR3_SAT);                                   \
    } while (0)

// depth_cue with (RGB<<4)*IR as input. Used by DCPL/NCDS/NCDT/CDP.
// (RGB<<4) is s12, * s16 IR fits in s28 — s32 suffices.
#define DEPTH_CUE_COLOR(sf, lm)                                                \
    DEPTH_CUE(sf, lm, (((unsigned char*)&RGBC)[0] << 4) * IR1,                 \
              (((unsigned char*)&RGBC)[1] << 4) * IR2,                         \
              (((unsigned char*)&RGBC)[2] << 4) * IR3)

// Push the color FIFO: shift RGB0←RGB1, RGB1←RGB2, then RGB2 is a rgb packed
#define COLOR_FIFO_PUSH()                                                      \
    do {                                                                       \
        int cf_r = MAC1 >> 4, cf_g = MAC2 >> 4, cf_b = MAC3 >> 4;              \
        if (cf_r < 0 || cf_r > 0xFF)                                           \
            FLAG |= FLAG_COL_R_SAT;                                            \
        if (cf_g < 0 || cf_g > 0xFF)                                           \
            FLAG |= FLAG_COL_G_SAT;                                            \
        if (cf_b < 0 || cf_b > 0xFF)                                           \
            FLAG |= FLAG_COL_B_SAT;                                            \
        cf_r = CLAMP(cf_r, 0, 0xFF);                                           \
        cf_g = CLAMP(cf_g, 0, 0xFF);                                           \
        cf_b = CLAMP(cf_b, 0, 0xFF);                                           \
        RGB0 = RGB1;                                                           \
        RGB1 = RGB2;                                                           \
        RGB2 = (unsigned)cf_r | ((unsigned)cf_g << 8) |                        \
               ((unsigned)cf_b << 16) | (*(unsigned int*)&RGBC & 0xFF000000u); \
    } while (0)

// Light transform: MAC/IR = L1 * v. Color matrix: MAC/IR = L2 * IR + BK.
#define LIGHT_MATRIX(sf, lm, v)                                                \
    mat_vec(sf, lm, L1.m, (v).vx, (v).vy, (v).vz, 0, 0, 0)
#define COLOR_MATRIX(sf, lm)                                                   \
    mat_vec(sf, lm, L2.m, IR1, IR2, IR3, L1.t[0], L1.t[1], L1.t[2])

// SQR: square IR vector. MAC1..3 = IR1^2..IR3^2 (SAR sf*12), then IR=MAC.
// IR is s16; IR*IR fits in s32 (worst case 0x40000000), so no 44-bit math.
static void SQR(unsigned int cmd25) {
    int sf = (cmd25 >> 19) & 1;
    int lm = (cmd25 >> 10) & 1;
    int shift = sf ? 12 : 0;
    FLAG = 0;
    MAC1 = ((int)IR1 * IR1) >> shift;
    MAC2 = ((int)IR2 * IR2) >> shift;
    MAC3 = ((int)IR3 * IR3) >> shift;
    IR_SAT(IR1, MAC1, lm, FLAG_IR1_SAT);
    IR_SAT(IR2, MAC2, lm, FLAG_IR2_SAT);
    IR_SAT(IR3, MAC3, lm, FLAG_IR3_SAT);
    FLAG_UPDATE_ERROR();
}

// OP: outer product (cross product) of D = (d1, d2, d3) and I = (i1, i2, i3)
// into MAC/IR/FLAG, mN receiving MAC1..3. s16 products keep every MAC in s32.
#define OP_CALC(sf, lm, d1, d2, d3, i1, i2, i3, m1, m2, m3)                    \
    do {                                                                       \
        int op_s = (sf) ? 12 : 0;                                              \
        int op_d1 = (d1), op_d2 = (d2), op_d3 = (d3);                          \
        int op_i1 = (i1), op_i2 = (i2), op_i3 = (i3);                          \
        (m1) = (op_d2 * op_i3 - op_d3 * op_i2) >> op_s;                        \
        (m2) = (op_d3 * op_i1 - op_d1 * op_i3) >> op_s;                        \
        (m3) = (op_d1 * op_i2 - op_d2 * op_i1) >> op_s;                        \
        MAC1 = (m1);                                                           \
        MAC2 = (m2);                                                           \
        MAC3 = (m3);                                                           \
        FLAG = 0;                                                              \
        IR_SAT(IR1, m1, lm, FLAG_IR1_SAT);                                     \
        IR_SAT(IR2, m2, lm, FLAG_IR2_SAT);                                     \
        IR_SAT(IR3, m3, lm, FLAG_IR3_SAT);                                     \
        FLAG_UPDATE_ERROR();                                                   \
    } while (0)

// OP: D = (R11, R22, R33), I = IR
static void OP(unsigned int cmd25) {
    int m1, m2, m3;
    OP_CALC(CMD_SF(cmd25), CMD_LM(cmd25), M.m[0][0], M.m[1][1], M.m[2][2], IR1,
            IR2, IR3, m1, m2, m3);
}

// MVMVA: configurable matrix*vector + cv. Encoding bits 13-18 in cmd25.
static void MVMVA(unsigned int cmd25) {
    int sf = (cmd25 >> 19) & 1;
    int lm = (cmd25 >> 10) & 1;
    int mx = (cmd25 >> 17) & 3;
    int vx = (cmd25 >> 15) & 3;
    int cv = (cmd25 >> 13) & 3;
    FLAG = 0;
    matrix_vec_mul(sf, lm, mx, vx, cv);
    FLAG_UPDATE_ERROR();
}

// NCS-style core: light_transform then color_matrix then push color.
#define NCS_CORE(sf, lm, v)                                                    \
    do {                                                                       \
        LIGHT_MATRIX(sf, lm, v);                                               \
        COLOR_MATRIX(sf, lm);                                                  \
        COLOR_FIFO_PUSH();                                                     \
    } while (0)

// NCCS-style: light_transform + color_matrix + color_apply + push.
#define NCCS_CORE(sf, lm, v)                                                   \
    do {                                                                       \
        LIGHT_MATRIX(sf, lm, v);                                               \
        COLOR_MATRIX(sf, lm);                                                  \
        COLOR_APPLY(sf, lm);                                                   \
        COLOR_FIFO_PUSH();                                                     \
    } while (0)

// NCDS-style: light_transform + color_matrix + depth_cue + push.
#define NCDS_CORE(sf, lm, v)                                                   \
    do {                                                                       \
        LIGHT_MATRIX(sf, lm, v);                                               \
        COLOR_MATRIX(sf, lm);                                                  \
        DEPTH_CUE_COLOR(sf, lm);                                               \
        COLOR_FIFO_PUSH();                                                     \
    } while (0)

static void NCS(unsigned int cmd) {
    int sf = (cmd >> 19) & 1, lm = (cmd >> 10) & 1;
    FLAG = 0;
    NCS_CORE(sf, lm, V0);
    FLAG_UPDATE_ERROR();
}
static void NCT(unsigned int cmd) {
    int sf = (cmd >> 19) & 1, lm = (cmd >> 10) & 1;
    FLAG = 0;
    NCS_CORE(sf, lm, V0);
    NCS_CORE(sf, lm, V1);
    NCS_CORE(sf, lm, V2);
    FLAG_UPDATE_ERROR();
}
static void NCCS(unsigned int cmd) {
    int sf = (cmd >> 19) & 1, lm = (cmd >> 10) & 1;
    FLAG = 0;
    NCCS_CORE(sf, lm, V0);
    FLAG_UPDATE_ERROR();
}

// One row of the light matrix times a vector, as MAC (shifted right by 12) and
// clamped to 0..7FFF. The three products can't overflow the PS1's 44 bits.
#define LIGHT_ROW(out, row, x, y, z, bit, f)                                   \
    do {                                                                       \
        int lr_h, lr_low;                                                      \
        MAC44(lr_h, lr_low, 0, MAC_MUL((row)[0], x), MAC_MUL((row)[1], y),     \
              MAC_MUL((row)[2], z), 0, f);                                     \
        (void)lr_low;                                                          \
        SAT_FLAG(out, lr_h, 0, 0x7FFF, bit, f);                                \
    } while (0)

// One channel of a vertex's color: the color matrix, then the vertex color.
#define COLOR_ROW(mac, ir, row, bk, c, l1, l2, l3, idx, f)                     \
    do {                                                                       \
        int cr_h, cr_low;                                                      \
        MAC44(cr_h, cr_low, bk, MAC_MUL((row)[0], l1), MAC_MUL((row)[1], l2),  \
              MAC_MUL((row)[2], l3), idx, f);                                  \
        (void)cr_low;                                                          \
        SAT_FLAG(ir, cr_h, 0, 0x7FFF, FLAG_IR1_SAT >> (idx), f);               \
        (mac) = (((c) << 4) * (ir)) >> 12;                                     \
        SAT_FLAG(ir, mac, 0, 0x7FFF, FLAG_IR1_SAT >> (idx), f);                \
    } while (0)

// NCCT with sf and lm set, as libgte's functions and macros give it.
static void ncct_sf_lm(void) {
    const SVECTOR* const v[3] = {&V0, &V1, &V2};
    const CVECTOR c = RGBC;
    unsigned int rgb[3], f = 0;
    int mac1 = 0, mac2 = 0, mac3 = 0, ir1 = 0, ir2 = 0, ir3 = 0;
    for (int i = 0; i < 3; i++) {
        const int x = v[i]->vx, y = v[i]->vy, z = v[i]->vz;
        int l1, l2, l3, r, g, b;
        LIGHT_ROW(l1, L1.m[0], x, y, z, FLAG_IR1_SAT, f);
        LIGHT_ROW(l2, L1.m[1], x, y, z, FLAG_IR2_SAT, f);
        LIGHT_ROW(l3, L1.m[2], x, y, z, FLAG_IR3_SAT, f);
        COLOR_ROW(mac1, ir1, L2.m[0], L1.t[0], c.r, l1, l2, l3, 0, f);
        COLOR_ROW(mac2, ir2, L2.m[1], L1.t[1], c.g, l1, l2, l3, 1, f);
        COLOR_ROW(mac3, ir3, L2.m[2], L1.t[2], c.b, l1, l2, l3, 2, f);
        SAT_FLAG(r, mac1 >> 4, 0, 0xFF, FLAG_COL_R_SAT, f);
        SAT_FLAG(g, mac2 >> 4, 0, 0xFF, FLAG_COL_G_SAT, f);
        SAT_FLAG(b, mac3 >> 4, 0, 0xFF, FLAG_COL_B_SAT, f);
        rgb[i] = (unsigned)r | (unsigned)g << 8 | (unsigned)b << 16 |
                 (unsigned)c.cd << 24;
    }
    MAC1 = mac1;
    MAC2 = mac2;
    MAC3 = mac3;
    IR1 = (short)ir1;
    IR2 = (short)ir2;
    IR3 = (short)ir3;
    RGB0 = rgb[0];
    RGB1 = rgb[1];
    RGB2 = rgb[2];
    FLAG = f;
    FLAG_UPDATE_ERROR();
}

static void NCCT(unsigned int cmd) {
    int sf = (cmd >> 19) & 1, lm = (cmd >> 10) & 1;
    if (sf && lm) {
        ncct_sf_lm();
        return;
    }
    FLAG = 0;
    NCCS_CORE(sf, lm, V0);
    NCCS_CORE(sf, lm, V1);
    NCCS_CORE(sf, lm, V2);
    FLAG_UPDATE_ERROR();
}
static void NCDS(unsigned int cmd) {
    int sf = (cmd >> 19) & 1, lm = (cmd >> 10) & 1;
    FLAG = 0;
    NCDS_CORE(sf, lm, V0);
    FLAG_UPDATE_ERROR();
}
static void NCDT(unsigned int cmd) {
    int sf = (cmd >> 19) & 1, lm = (cmd >> 10) & 1;
    FLAG = 0;
    NCDS_CORE(sf, lm, V0);
    NCDS_CORE(sf, lm, V1);
    NCDS_CORE(sf, lm, V2);
    FLAG_UPDATE_ERROR();
}

// CC: color (no light transform). color_matrix + color_apply + push.
static void CC(unsigned int cmd) {
    int sf = (cmd >> 19) & 1, lm = (cmd >> 10) & 1;
    FLAG = 0;
    COLOR_MATRIX(sf, lm);
    COLOR_APPLY(sf, lm);
    COLOR_FIFO_PUSH();
    FLAG_UPDATE_ERROR();
}

// CDP: color depth cue (no light transform).
static void CDP(unsigned int cmd) {
    int sf = (cmd >> 19) & 1, lm = (cmd >> 10) & 1;
    FLAG = 0;
    COLOR_MATRIX(sf, lm);
    DEPTH_CUE_COLOR(sf, lm);
    COLOR_FIFO_PUSH();
    FLAG_UPDATE_ERROR();
}

// DPCS: depth cue single using RGBC<<16 as input.
static void DPCS(unsigned int cmd) {
    int sf = (cmd >> 19) & 1, lm = (cmd >> 10) & 1;
    FLAG = 0;
    unsigned char* c = (unsigned char*)&RGBC;
    DEPTH_CUE(sf, lm, c[0] << 16, c[1] << 16, c[2] << 16);
    COLOR_FIFO_PUSH();
    FLAG_UPDATE_ERROR();
}

// DPCT: depth cue triple using RGB0<<16 as input (front of color FIFO).
static void DPCT(unsigned int cmd) {
    int sf = (cmd >> 19) & 1, lm = (cmd >> 10) & 1;
    FLAG = 0;
    for (int i = 0; i < 3; i++) {
        int r = RGB0 & 0xFF;
        int g = (RGB0 >> 8) & 0xFF;
        int b = (RGB0 >> 16) & 0xFF;
        DEPTH_CUE(sf, lm, r << 16, g << 16, b << 16);
        COLOR_FIFO_PUSH();
    }
    FLAG_UPDATE_ERROR();
}

// DCPL: depth cue with pre-computed light (RGB<<4)*IR as input.
static void DCPL(unsigned int cmd) {
    int sf = (cmd >> 19) & 1, lm = (cmd >> 10) & 1;
    FLAG = 0;
    DEPTH_CUE_COLOR(sf, lm);
    COLOR_FIFO_PUSH();
    FLAG_UPDATE_ERROR();
}

// INTPL: interpolate IR toward FC using IR0. IR<<12 fits in s28 → s32 ok.
static void INTPL(unsigned int cmd) {
    int sf = (cmd >> 19) & 1, lm = (cmd >> 10) & 1;
    FLAG = 0;
    DEPTH_CUE(sf, lm, IR1 * 4096, IR2 * 4096, IR3 * 4096);
    COLOR_FIFO_PUSH();
    FLAG_UPDATE_ERROR();
}

// GPF: general purpose interpolation (IR0 * IR -> MAC/IR, push color).
// MACn = (IR0 * IRn) SAR sf*12; IRn saturates; push color FIFO using MAC1..3.
// IR0 and IRn are s16 → s32 product (max 0x40000000), no 44-bit math.
static void GPF(unsigned int cmd25) {
    int sf = (cmd25 >> 19) & 1;
    int lm = (cmd25 >> 10) & 1;
    int shift = sf ? 12 : 0;
    FLAG = 0;
    MAC1 = ((int)IR0 * IR1) >> shift;
    MAC2 = ((int)IR0 * IR2) >> shift;
    MAC3 = ((int)IR0 * IR3) >> shift;
    IR_SAT(IR1, MAC1, lm, FLAG_IR1_SAT);
    IR_SAT(IR2, MAC2, lm, FLAG_IR2_SAT);
    IR_SAT(IR3, MAC3, lm, FLAG_IR3_SAT);
    COLOR_FIFO_PUSH();
    FLAG_UPDATE_ERROR();
}

// GPL: general purpose interpolation with base (MAC + IR0 * IR -> MAC/IR).
// MACn = (MACn SHL sf*12 + IR0 * IRn) SAR sf*12; IRn saturates; push color.
static void GPL(unsigned int cmd25) {
    int sf = (cmd25 >> 19) & 1;
    int lm = (cmd25 >> 10) & 1;
    int m1, m2, m3, low1, low2, low3;
    FLAG = 0;
    if (sf) {
        MAC44(m1, low1, MAC1, MAC_MUL(IR0, IR1), 0, 0, 0, FLAG);
        MAC44(m2, low2, MAC2, MAC_MUL(IR0, IR2), 0, 0, 1, FLAG);
        MAC44(m3, low3, MAC3, MAC_MUL(IR0, IR3), 0, 0, 2, FLAG);
    } else {
        MAC44(m1, low1, 0, MAC1, MAC_MUL(IR0, IR1), 0, 0, FLAG);
        MAC44(m2, low2, 0, MAC2, MAC_MUL(IR0, IR2), 0, 1, FLAG);
        MAC44(m3, low3, 0, MAC3, MAC_MUL(IR0, IR3), 0, 2, FLAG);
    }
    MAC1 = sf ? m1 : low1;
    MAC2 = sf ? m2 : low2;
    MAC3 = sf ? m3 : low3;
    IR_SAT(IR1, MAC1, lm, FLAG_IR1_SAT);
    IR_SAT(IR2, MAC2, lm, FLAG_IR2_SAT);
    IR_SAT(IR3, MAC3, lm, FLAG_IR3_SAT);
    COLOR_FIFO_PUSH();
    FLAG_UPDATE_ERROR();
}

// Normal clipping. MAC0 = SX0*(SY1-SY2) + SX1*(SY2-SY0) + SX2*(SY0-SY1).
#define NCLIP()                                                                \
    do {                                                                       \
        int nclip_m;                                                           \
        FLAG = 0;                                                              \
        NCLIP_CALC(nclip_m, SX0, SY0, SX1, SY1, SX2, SY2, FLAG);               \
        MAC0 = nclip_m;                                                        \
        FLAG_UPDATE_ERROR();                                                   \
    } while (0)

// Average of three Z values
static void AVSZ3() {
    FLAG = 0;
    MAC0 = ZSF3 * (SZ1 + SZ2 + SZ3);
    int otz = MAC0 >> 12;
    if (otz < 0 || otz > 0xFFFF) {
        FLAG |= FLAG_SZ3_OTZ_SAT;
    }
    OTZ = (unsigned short)(CLAMP(otz, 0, 0xFFFF));
    FLAG_UPDATE_ERROR();
}

// Average of four Z values
static void AVSZ4() {
    FLAG = 0;
    MAC0 = ZSF4 * (SZ0 + SZ1 + SZ2 + SZ3);
    int otz = MAC0 >> 12;
    if (otz < 0 || otz > 0xFFFF) {
        FLAG |= FLAG_SZ3_OTZ_SAT;
    }
    OTZ = (unsigned short)(CLAMP(otz, 0, 0xFFFF));
    FLAG_UPDATE_ERROR();
}

long AverageZ3(long sz0, long sz1, long sz2) {
    SZ1 = sz0;
    SZ2 = sz1;
    SZ3 = sz2;
    AVSZ3();
    return MAC0 >> 12;
}

long AverageZ4(long sz0, long sz1, long sz2, long sz3) {
    SZ0 = sz0;
    SZ1 = sz1;
    SZ2 = sz2;
    SZ3 = sz3;
    AVSZ4();
    return MAC0 >> 12;
}

// OP with R11..R33 = v0 and IR = v1: the rotation matrix comes out unchanged
#define OUTER_PRODUCT(v0, v1, v2, cmd25)                                       \
    do {                                                                       \
        int op_m1, op_m2, op_m3;                                               \
        OP_CALC(CMD_SF(cmd25), CMD_LM(cmd25), (short)(v0)->vx,                 \
                (short)(v0)->vy, (short)(v0)->vz, (short)(v1)->vx,             \
                (short)(v1)->vy, (short)(v1)->vz, op_m1, op_m2, op_m3);        \
        (v2)->vx = op_m1;                                                      \
        (v2)->vy = op_m2;                                                      \
        (v2)->vz = op_m3;                                                      \
    } while (0)

VECTOR* OuterProduct0(VECTOR* v0, VECTOR* v1, VECTOR* v2) {
    OUTER_PRODUCT(v0, v1, v2, 0x170000C);
    return v2;
}

VECTOR* OuterProduct12(VECTOR* v0, VECTOR* v1, VECTOR* v2) {
    OUTER_PRODUCT(v0, v1, v2, 0x178000C);
    return v2;
}

void Psyz_GteStsxy(unsigned int* out) { *out = pack_xy(SXP, SYP); }

void Psyz_GteStsxy3(
    unsigned int* out0, unsigned int* out1, unsigned int* out2) {
    *out0 = pack_xy(SX0, SY0);
    *out1 = pack_xy(SX1, SY1);
    *out2 = pack_xy(SX2, SY2);
}

void Psyz_GteStsxy01c(unsigned int* out) {
    out[0] = pack_xy(SX0, SY0);
    out[1] = pack_xy(SX1, SY1);
}

#define STSXY3_POLY(type, p)                                                   \
    do {                                                                       \
        type* sp_poly = (type*)(p);                                            \
        sp_poly->x0 = SX0;                                                     \
        sp_poly->y0 = SY0;                                                     \
        sp_poly->x1 = SX1;                                                     \
        sp_poly->y1 = SY1;                                                     \
        sp_poly->x2 = SX2;                                                     \
        sp_poly->y2 = SY2;                                                     \
    } while (0)

void Psyz_GteStsxy3F3(void* polyF3) { STSXY3_POLY(POLY_F3, polyF3); }
void Psyz_GteStsxy3F4(void* polyF4) { STSXY3_POLY(POLY_F4, polyF4); }
void Psyz_GteStsxy3Ft3(void* polyFt3) { STSXY3_POLY(POLY_FT3, polyFt3); }
void Psyz_GteStsxy3Ft4(void* polyFt4) { STSXY3_POLY(POLY_FT4, polyFt4); }
void Psyz_GteStsxy3G3(void* polyG3) { STSXY3_POLY(POLY_G3, polyG3); }
void Psyz_GteStsxy3G4(void* polyG4) { STSXY3_POLY(POLY_G4, polyG4); }
void Psyz_GteStsxy3Gt3(void* polyGt3) { STSXY3_POLY(POLY_GT3, polyGt3); }
void Psyz_GteStsxy3Gt4(void* polyGt4) { STSXY3_POLY(POLY_GT4, polyGt4); }

void Psyz_GteAvsz3(void) { AVSZ3(); }
void Psyz_GteAvsz4(void) { AVSZ4(); }
void Psyz_GteDpcs(void) { DPCS(0x0780010); }
void Psyz_GteNccs(void) { NCCS(0x108041B); }
void Psyz_GteLcir(void) {
    int sf = CMD_SF(0x04DE012), lm = CMD_LM(0x04DE012);
    FLAG = 0;
    mat_vec(sf, lm, L2.m, IR1, IR2, IR3, 0, 0, 0);
    FLAG_UPDATE_ERROR();
}
void Psyz_GteNclip(void) { NCLIP(); }

#define RT_MUL(v, t1, t2, t3)                                                  \
    do {                                                                       \
        FLAG = 0;                                                              \
        mat_vec(1, 0, M.m, (v).vx, (v).vy, (v).vz, t1, t2, t3);                \
        FLAG_UPDATE_ERROR();                                                   \
    } while (0)

void Psyz_GteRt(void) { RT_MUL(V0, M.t[0], M.t[1], M.t[2]); }
void Psyz_GteRtv0tr(void) { RT_MUL(V0, M.t[0], M.t[1], M.t[2]); }
void Psyz_GteRtv1tr(void) { RT_MUL(V1, M.t[0], M.t[1], M.t[2]); }
void Psyz_GteRtv2tr(void) { RT_MUL(V2, M.t[0], M.t[1], M.t[2]); }
void Psyz_GteRtv0bk(void) { RT_MUL(V0, L1.t[0], L1.t[1], L1.t[2]); }
void Psyz_GteRtv1bk(void) { RT_MUL(V1, L1.t[0], L1.t[1], L1.t[2]); }
void Psyz_GteRtv2bk(void) { RT_MUL(V2, L1.t[0], L1.t[1], L1.t[2]); }
void Psyz_GteStlvnl(VECTOR* out) {
    out->vx = MAC1;
    out->vy = MAC2;
    out->vz = MAC3;
}

void Psyz_GteRtir(void) {
    FLAG = 0;
    mat_vec(1, 0, M.m, IR1, IR2, IR3, 0, 0, 0);
    FLAG_UPDATE_ERROR();
}

void Psyz_GteLdlv0(VECTOR* v) {
    V0.vx = (short)v->vx;
    V0.vy = (short)v->vy;
    V0.vz = (short)v->vz;
}

void Psyz_GteStlvl(VECTOR* out) {
    out->vx = IR1;
    out->vy = IR2;
    out->vz = IR3;
}

// each word lands on a control register pair, so the high half spills over
void Psyz_GteLdopv1(VECTOR* v) {
    M.m[0][0] = (short)v->vx;
    M.m[0][1] = (short)(v->vx >> 16);
    M.m[1][1] = (short)v->vy;
    M.m[1][2] = (short)(v->vy >> 16);
    M.m[2][2] = (short)v->vz;
}

void Psyz_GteLdopv2(VECTOR* v) {
    IR1 = (short)v->vx;
    IR2 = (short)v->vy;
    IR3 = (short)v->vz;
}

void Psyz_GteOp12(void) { OP(0x178000C); }

int Psyz_GteReadflg(void) { return (int)FLAG; }

void Psyz_GteLdv0(SVECTOR* v) {
    V0.vx = v->vx;
    V0.vy = v->vy;
    V0.vz = v->vz;
}

void Psyz_GteLdv3(SVECTOR* v0, SVECTOR* v1, SVECTOR* v2) {
    V0.vx = v0->vx;
    V0.vy = v0->vy;
    V0.vz = v0->vz;
    V1.vx = v1->vx;
    V1.vy = v1->vy;
    V1.vz = v1->vz;
    V2.vx = v2->vx;
    V2.vy = v2->vy;
    V2.vz = v2->vz;
}

void Psyz_GteLdv01c(SVECTOR* v) {
    V0.vx = v[0].vx;
    V0.vy = v[0].vy;
    V0.vz = v[0].vz;
    V1.vx = v[1].vx;
    V1.vy = v[1].vy;
    V1.vz = v[1].vz;
}

void Psyz_GteLdv3c(SVECTOR* v) {
    V0.vx = v[0].vx;
    V0.vy = v[0].vy;
    V0.vz = v[0].vz;
    V1.vx = v[1].vx;
    V1.vy = v[1].vy;
    V1.vz = v[1].vz;
    V2.vx = v[2].vx;
    V2.vy = v[2].vy;
    V2.vz = v[2].vz;
}

void Psyz_GteStszotz(unsigned int* out) {
    *out = (unsigned int)((int)SZ3 >> 2);
}
void Psyz_GteStotz(unsigned int* out) { *out = OTZ; }
void Psyz_GteStopz(int* out) { *out = MAC0; }
void Psyz_GteStdp(int* out) { *out = IR0; }
void Psyz_GteRtv0(void) { RT_MUL(V0, 0, 0, 0); }
void Psyz_GteRtv1(void) { RT_MUL(V1, 0, 0, 0); }
void Psyz_GteRtv2(void) { RT_MUL(V2, 0, 0, 0); }
void Psyz_GteStsz(unsigned int* out) { *out = SZ3; }
void Psyz_GteStsz3(unsigned int* out0, unsigned int* out1, unsigned int* out2) {
    *out0 = SZ1;
    *out1 = SZ2;
    *out2 = SZ3;
}
void Psyz_GteStsz4(unsigned int* out0, unsigned int* out1, unsigned int* out2,
                   unsigned int* out3) {
    *out0 = SZ0;
    *out1 = SZ1;
    *out2 = SZ2;
    *out3 = SZ3;
}
void Psyz_GteStsz3c(unsigned int* out) {
    out[0] = SZ1;
    out[1] = SZ2;
    out[2] = SZ3;
}
void Psyz_GteStsz4c(unsigned int* out) {
    out[0] = SZ0;
    out[1] = SZ1;
    out[2] = SZ2;
    out[3] = SZ3;
}

void Psyz_GteGpl0(void) { GPL(0x1A0003E); }
void Psyz_GteGpl12(void) { GPL(0x1A8003E); }

void Psyz_GteLdbv(unsigned char* v) {
    IR1 = v[0];
    IR2 = v[1];
}

void Psyz_GteLdcv(unsigned char* v) {
    IR1 = v[0];
    IR2 = v[1];
    IR3 = v[2];
}

void Psyz_GteLdfc(VECTOR* v) {
    L2.t[0] = v->vx;
    L2.t[1] = v->vy;
    L2.t[2] = v->vz;
}

void Psyz_GteLdsxy0(unsigned int sxy) {
    SX0 = (short)sxy;
    SY0 = (short)(sxy >> 16);
}

void Psyz_GteLdsxy1(unsigned int sxy) {
    SX1 = (short)sxy;
    SY1 = (short)(sxy >> 16);
}

// SXYP reads mirror SXY2
void Psyz_GteLdsxy2(unsigned int sxy) {
    SX2 = SXP = (short)sxy;
    SY2 = SYP = (short)(sxy >> 16);
}

void Psyz_GteLdsxy3(unsigned int sxy0, unsigned int sxy1, unsigned int sxy2) {
    Psyz_GteLdsxy0(sxy0);
    Psyz_GteLdsxy1(sxy1);
    Psyz_GteLdsxy2(sxy2);
}

void Psyz_GteLdsxy3c(unsigned int* sxy) {
    Psyz_GteLdsxy3(sxy[0], sxy[1], sxy[2]);
}

#define LOAD_ROW0(mat, v)                                                      \
    do {                                                                       \
        (mat).m[0][0] = (v)->vx;                                               \
        (mat).m[0][1] = (v)->vy;                                               \
        (mat).m[0][2] = (v)->vz;                                               \
        (mat).m[1][0] = (v)->pad;                                              \
    } while (0)

void Psyz_GteLdsvrtrow0(SVECTOR* v) { LOAD_ROW0(M, v); }
void Psyz_GteLdsvllrow0(SVECTOR* v) { LOAD_ROW0(L1, v); }
void Psyz_GteLdsvlcrow0(SVECTOR* v) { LOAD_ROW0(L2, v); }

void Psyz_GteStsv(SVECTOR* out) {
    out->vx = IR1;
    out->vy = IR2;
    out->vz = IR3;
}

void Psyz_GteStsxy0(unsigned int* out) { *out = SXY(SX0, SY0); }
void Psyz_GteStsxy1(unsigned int* out) { *out = SXY(SX1, SY1); }
void Psyz_GteStsxy2(unsigned int* out) { *out = SXY(SX2, SY2); }

void Psyz_GteStsxy01(unsigned int* out0, unsigned int* out1) {
    *out0 = SXY(SX0, SY0);
    *out1 = SXY(SX1, SY1);
}

void Psyz_GteStsxy3c(unsigned int* out) {
    out[0] = SXY(SX0, SY0);
    out[1] = SXY(SX1, SY1);
    out[2] = SXY(SX2, SY2);
}

void Psyz_GteSttr(VECTOR* out) {
    out->vx = M.t[0];
    out->vy = M.t[1];
    out->vz = M.t[2];
}

void Psyz_GteNormalColor(SVECTOR* n0, CVECTOR* out) {
    Psyz_GteLdv0(n0);
    NCS(0x0C8041E);
    Psyz_GteStRgb(out);
}

void Psyz_GteNormalColor3(SVECTOR* n0, SVECTOR* n1, SVECTOR* n2, CVECTOR* out0,
                          CVECTOR* out1, CVECTOR* out2) {
    Psyz_GteLdv3(n0, n1, n2);
    NCT(0x0D80420);
    Psyz_GteStRgb3(out0, out1, out2);
}

void Psyz_GteNormalColorDpq(SVECTOR* n0, CVECTOR* rgb, long p, CVECTOR* out) {
    Psyz_GteLdv0(n0);
    Psyz_GteLdRgb(rgb);
    IR0 = (short)p;
    NCDS(0x0E80413);
    Psyz_GteStRgb(out);
}

void Psyz_GteNormalColorDpq3(
    SVECTOR* n0, SVECTOR* n1, SVECTOR* n2, CVECTOR* rgb, long p, CVECTOR* out0,
    CVECTOR* out1, CVECTOR* out2) {
    Psyz_GteLdv3(n0, n1, n2);
    Psyz_GteLdRgb(rgb);
    IR0 = (short)p;
    NCDT(0x0F80416);
    Psyz_GteStRgb3(out0, out1, out2);
}

void Psyz_GteNormalColorCol(SVECTOR* n0, CVECTOR* rgb, CVECTOR* out) {
    Psyz_GteLdv0(n0);
    Psyz_GteLdRgb(rgb);
    NCCS(0x108041B);
    Psyz_GteStRgb(out);
}

void Psyz_GteNormalColorCol3(
    SVECTOR* n0, SVECTOR* n1, SVECTOR* n2, CVECTOR* rgb, CVECTOR* out0,
    CVECTOR* out1, CVECTOR* out2) {
    Psyz_GteLdv3(n0, n1, n2);
    Psyz_GteLdRgb(rgb);
    NCCT(0x118043F);
    Psyz_GteStRgb3(out0, out1, out2);
}

void Psyz_GteColorDpq(VECTOR* ir, CVECTOR* rgb, long p, CVECTOR* out) {
    IR1 = (short)ir->vx;
    IR2 = (short)ir->vy;
    IR3 = (short)ir->vz;
    Psyz_GteLdRgb(rgb);
    IR0 = (short)p;
    CDP(0x1280414);
    Psyz_GteStRgb(out);
}

void Psyz_GteColorCol(VECTOR* ir, CVECTOR* rgb, CVECTOR* out) {
    IR1 = (short)ir->vx;
    IR2 = (short)ir->vy;
    IR3 = (short)ir->vz;
    Psyz_GteLdRgb(rgb);
    CC(0x138041C);
    Psyz_GteStRgb(out);
}

void Psyz_GteOuterProduct12(VECTOR* v0, VECTOR* v1, VECTOR* v2) {
    int m1, m2, m3;
    Psyz_GteLdopv1(v0);
    OP_CALC(1, 0, M.m[0][0], M.m[1][1], M.m[2][2], (short)v1->vx, (short)v1->vy,
            (short)v1->vz, m1, m2, m3);
    v2->vx = m1;
    v2->vy = m2;
    v2->vz = m3;
}

#define OUTER_PRODUCT_SV(sf, v0, v1, m1, m2, m3)                               \
    do {                                                                       \
        short ops_x = (v0)->vx, ops_y = (v0)->vy, ops_z = (v0)->vz;            \
        M.m[0][0] = ops_x;                                                     \
        M.m[0][1] = (short)(ops_x >> 15);                                      \
        M.m[1][1] = ops_y;                                                     \
        M.m[1][2] = (short)(ops_y >> 15);                                      \
        M.m[2][2] = ops_z;                                                     \
        OP_CALC(sf, 0, ops_x, ops_y, ops_z, (v1)->vx, (v1)->vy, (v1)->vz, m1,  \
                m2, m3);                                                       \
    } while (0)

void Psyz_GteOuterProduct12SVL(SVECTOR* v0, SVECTOR* v1, VECTOR* v2) {
    int m1, m2, m3;
    OUTER_PRODUCT_SV(1, v0, v1, m1, m2, m3);
    v2->vx = m1;
    v2->vy = m2;
    v2->vz = m3;
}

void Psyz_GteOuterProduct0SVL(SVECTOR* v0, SVECTOR* v1, VECTOR* v2) {
    int m1, m2, m3;
    OUTER_PRODUCT_SV(0, v0, v1, m1, m2, m3);
    v2->vx = m1;
    v2->vy = m2;
    v2->vz = m3;
}

void Psyz_GteOuterProduct12SV(SVECTOR* v0, SVECTOR* v1, SVECTOR* v2) {
    int m1, m2, m3;
    OUTER_PRODUCT_SV(1, v0, v1, m1, m2, m3);
    (void)m1, (void)m2, (void)m3;
    Psyz_GteStsv(v2);
}

void Psyz_GteOuterProduct0SV(SVECTOR* v0, SVECTOR* v1, SVECTOR* v2) {
    int m1, m2, m3;
    OUTER_PRODUCT_SV(0, v0, v1, m1, m2, m3);
    (void)m1, (void)m2, (void)m3;
    Psyz_GteStsv(v2);
}

void Psyz_GteCompMatrix(MATRIX* m0, MATRIX* m1, MATRIX* m2) {
    int j;
    SetRotMatrix(m0);
    for (j = 0; j < 3; j++) {
        mat_vec(1, 0, M.m, m1->m[0][j], m1->m[1][j], m1->m[2][j], 0, 0, 0);
        m2->m[0][j] = IR1;
        m2->m[1][j] = IR2;
        m2->m[2][j] = IR3;
    }
    SetTransMatrix(m0);
    V0.vx = (short)m1->t[0];
    V0.vy = (short)m1->t[1];
    V0.vz = (short)m1->t[2];
    Psyz_GteRt();
    m2->t[0] = MAC1;
    m2->t[1] = MAC2;
    m2->t[2] = MAC3;
}

long NormalClip(long sxy0, long sxy1, long sxy2) {
    // TODO can this be simplified with an union?
    SX0 = (short)sxy0;
    SY0 = (short)(sxy0 >> 16);
    SX1 = (short)sxy1;
    SY1 = (short)(sxy1 >> 16);
    SX2 = (short)sxy2;
    SY2 = (short)(sxy2 >> 16);
    NCLIP();
    return MAC0;
}

void NormalColorCol(SVECTOR* v0, CVECTOR* v1, CVECTOR* v2) {
    Psyz_GteNormalColorCol(v0, v1, v2);
}

void NormalColorDpq(SVECTOR* v0, CVECTOR* v1, long p, CVECTOR* v2) {
    Psyz_GteNormalColorDpq(v0, v1, p, v2);
}

void DpqColor(CVECTOR* v0, long p, CVECTOR* v1) {
    Psyz_GteLdRgb(v0);
    IR0 = (short)p;
    DPCS(0x0780010);
    Psyz_GteStRgb(v1);
}

void RotTrans(SVECTOR* v0, VECTOR* v1, int* flag) {
    V0 = *v0;
    FLAG = 0;
    mat_vec(1, 0, M.m, V0.vx, V0.vy, V0.vz, M.t[0], M.t[1], M.t[2]);
    FLAG_UPDATE_ERROR();
    v1->vx = MAC1;
    v1->vy = MAC2;
    v1->vz = MAC3;
    *flag = (int)FLAG;
}

void ApplyMatrix(MATRIX* m, SVECTOR* v0, VECTOR* v1) {
    // TODO unoptimized for 32-bit targets
    v1->vx = ((long long)m->m[0][0] * v0->vx + (long long)m->m[0][1] * v0->vy +
              (long long)m->m[0][2] * v0->vz) >>
             12;
    v1->vy = ((long long)m->m[1][0] * v0->vx + (long long)m->m[1][1] * v0->vy +
              (long long)m->m[1][2] * v0->vz) >>
             12;
    v1->vz = ((long long)m->m[2][0] * v0->vx + (long long)m->m[2][1] * v0->vy +
              (long long)m->m[2][2] * v0->vz) >>
             12;
}

void ApplyRotMatrix(SVECTOR* v0, VECTOR* v1) { ApplyMatrix(&M, v0, v1); }

VECTOR* ApplyMatrixLV(MATRIX* m, VECTOR* v0, VECTOR* v1) {
    int in[3] = {v0->vx, v0->vy, v0->vz};
    int hi[3], lo[3], i;
    int hi1, hi2, hi3;
    for (i = 0; i < 3; i++) {
        unsigned n = in[i] < 0 ? 0u - (unsigned)in[i] : (unsigned)in[i];
        unsigned h = n >> 15, l = n & 0x7FFF;
        if (in[i] < 0) {
            h = 0u - h;
            l = 0u - l;
        }
        hi[i] = (short)h;
        lo[i] = (int)l;
    }
    SetRotMatrix(m);
    mat_vec(0, 0, M.m, hi[0], hi[1], hi[2], 0, 0, 0);
    hi1 = MAC1;
    hi2 = MAC2;
    hi3 = MAC3;
    FLAG = 0;
    mat_vec(1, 0, M.m, lo[0], lo[1], lo[2], 0, 0, 0);
    FLAG_UPDATE_ERROR();
    v1->vx = (int)(((unsigned)hi1 << 3) + (unsigned)MAC1);
    v1->vy = (int)(((unsigned)hi2 << 3) + (unsigned)MAC2);
    v1->vz = (int)(((unsigned)hi3 << 3) + (unsigned)MAC3);
    return v1;
}

// The wrappers finish every GTE step before writing through their pointers:
// a store through an argument could alias the registers and force reloads.

long RotTransPers(SVECTOR* v0, int* sxy, int* p, int* flag) {
    unsigned s, fl;
    int ir0;
    long z;
    V0 = *v0;
    RTPS_BODY(1, 0, s);
    fl = FLAG;
    ir0 = IR0;
    z = SZ3 >> 2;
    *(unsigned int*)sxy = s;
    *p = ir0;
    *flag = (int)fl;
    return z;
}

long RotTransPers3(SVECTOR* v0, SVECTOR* v1, SVECTOR* v2, int* sxy0, int* sxy1,
                   int* sxy2, int* p, int* flag) {
    unsigned s0, s1, s2, fl;
    int ir0;
    long z;
    V0 = *v0;
    V1 = *v1;
    V2 = *v2;
    RTPT_BODY(1, 0, s0, s1, s2);
    fl = FLAG;
    ir0 = IR0;
    z = SZ3 >> 2;
    *(unsigned int*)sxy0 = s0;
    *(unsigned int*)sxy1 = s1;
    *(unsigned int*)sxy2 = s2;
    *p = ir0;
    *flag = (int)fl;
    return z;
}

long RotTransPers4(
    SVECTOR* v0, SVECTOR* v1, SVECTOR* v2, SVECTOR* v3, int* sxy0, int* sxy1,
    int* sxy2, int* sxy3, int* p, int* flag) {
    int flag1, flag2;
    RotTransPers3(v0, v1, v2, sxy0, sxy1, sxy2, p, &flag1);
    RotTransPers(v3, sxy3, p, &flag2);
    *flag = flag1 | flag2;
    return SZ3 >> 2;
}

long RotAverage3(SVECTOR* v0, SVECTOR* v1, SVECTOR* v2, int* sxy0, int* sxy1,
                 int* sxy2, int* p, int* flag) {
    unsigned s0, s1, s2, fl;
    int ir0;
    long otz;
    V0 = *v0;
    V1 = *v1;
    V2 = *v2;
    RTPT_BODY(1, 0, s0, s1, s2);
    fl = FLAG;
    ir0 = IR0;
    AVSZ3();
    otz = OTZ;
    *(unsigned int*)sxy0 = s0;
    *(unsigned int*)sxy1 = s1;
    *(unsigned int*)sxy2 = s2;
    *flag = (int)fl;
    *p = ir0;
    return otz;
}

long RotAverage4(SVECTOR* v0, SVECTOR* v1, SVECTOR* v2, SVECTOR* v3, int* sxy0,
                 int* sxy1, int* sxy2, int* sxy3, int* p, int* flag) {
    unsigned s0, s1, s2, s3, fl1, fl2;
    int ir0;
    long otz;
    V0 = *v0;
    V1 = *v1;
    V2 = *v2;
    RTPT_BODY(1, 0, s0, s1, s2);
    fl1 = FLAG;
    V0 = *v3;
    RTPS_BODY(1, 0, s3);
    fl2 = FLAG;
    ir0 = IR0;
    AVSZ4();
    otz = OTZ;
    *(unsigned int*)sxy0 = s0;
    *(unsigned int*)sxy1 = s1;
    *(unsigned int*)sxy2 = s2;
    *(unsigned int*)sxy3 = s3;
    *p = ir0;
    *flag = (int)(fl1 | fl2);
    return otz;
}

long RotAverageNclip3(SVECTOR* v0, SVECTOR* v1, SVECTOR* v2, int* sxy0,
                      int* sxy1, int* sxy2, int* p, int* otz, int* flag) {
    unsigned s0, s1, s2, fl;
    V0 = *v0;
    V1 = *v1;
    V2 = *v2;
    RTPT_BODY(1, 0, s0, s1, s2);
    fl = FLAG;
    NCLIP();
    if (MAC0 > 0) {
        int ir0 = IR0;
        AVSZ3();
        *flag = (int)fl;
        *(unsigned int*)sxy0 = s0;
        *(unsigned int*)sxy1 = s1;
        *(unsigned int*)sxy2 = s2;
        *p = ir0;
        *otz = OTZ;
        return MAC0;
    }
    *flag = (int)fl;
    return MAC0;
}

long RotAverageNclip4(
    SVECTOR* v0, SVECTOR* v1, SVECTOR* v2, SVECTOR* v3, int* sxy0, int* sxy1,
    int* sxy2, int* sxy3, int* p, int* otz, int* flag) {
    unsigned s0, s1, s2, s3, fl1, fl2;
    V0 = *v0;
    V1 = *v1;
    V2 = *v2;
    RTPT_BODY(1, 0, s0, s1, s2);
    fl1 = FLAG;
    NCLIP();
    if (MAC0 > 0) {
        int ir0;
        V0 = *v3;
        RTPS_BODY(1, 0, s3);
        fl2 = FLAG;
        ir0 = IR0;
        AVSZ4();
        *(unsigned int*)sxy0 = s0;
        *(unsigned int*)sxy1 = s1;
        *(unsigned int*)sxy2 = s2;
        *(unsigned int*)sxy3 = s3;
        *p = ir0;
        *flag = (int)(fl1 | fl2);
        *otz = OTZ;
        return MAC0;
    }
    *flag = (int)fl1;
    return MAC0;
}

static inline void rot_nclip3(
    SVECTOR* v0, SVECTOR* v1, SVECTOR* v2, unsigned int* sxy0,
    unsigned int* sxy1, unsigned int* sxy2, int* p, int* otz, int* flag,
    int* opz, int average) {
    unsigned s0, s1, s2, fl;
    int ir0, z, op;
    V0 = *v0;
    V1 = *v1;
    V2 = *v2;
    RTPT_BODY(1, 0, s0, s1, s2);
    fl = FLAG;
    ir0 = IR0;
    NCLIP();
    op = MAC0;
    if (average) {
        AVSZ3();
        z = OTZ;
    } else {
        z = SZ3 >> 2;
    }
    *flag = (int)fl;
    *opz = op;
    *sxy0 = s0;
    *sxy1 = s1;
    *sxy2 = s2;
    *p = ir0;
    *otz = z;
}

void Psyz_GteRotNclip3(
    SVECTOR* v0, SVECTOR* v1, SVECTOR* v2, unsigned int* sxy0,
    unsigned int* sxy1, unsigned int* sxy2, int* p, int* otz, int* flag,
    int* opz) {
    rot_nclip3(v0, v1, v2, sxy0, sxy1, sxy2, p, otz, flag, opz, 0);
}

void Psyz_GteRotAverageNclip3(
    SVECTOR* v0, SVECTOR* v1, SVECTOR* v2, unsigned int* sxy0,
    unsigned int* sxy1, unsigned int* sxy2, int* p, int* otz, int* flag,
    int* opz) {
    rot_nclip3(v0, v1, v2, sxy0, sxy1, sxy2, p, otz, flag, opz, 1);
}

void Psyz_GteRotColorDpq(SVECTOR* v0, SVECTOR* n0, CVECTOR* rgb,
                         unsigned int* sxy, CVECTOR* out, int* flag, int* otz) {
    unsigned s, fl;
    V0 = *v0;
    RTPS_BODY(1, 0, s);
    fl = FLAG;
    Psyz_GteLdv0(n0);
    Psyz_GteLdRgb(rgb);
    NCDS(0x0E80413);
    *sxy = s;
    *flag = (int)fl;
    Psyz_GteStRgb(out);
    *otz = SZ3 >> 2;
}

static inline void rot_color3(
    SVECTOR* v0, SVECTOR* v1, SVECTOR* v2, SVECTOR* n0, SVECTOR* n1,
    SVECTOR* n2, CVECTOR* rgb, unsigned int* sxy0, unsigned int* sxy1,
    unsigned int* sxy2, CVECTOR* out0, CVECTOR* out1, CVECTOR* out2, int* otz,
    int* flag, int* opz, int nclip_average, int col) {
    unsigned s0, s1, s2, fl;
    int z, op = 0;
    V0 = *v0;
    V1 = *v1;
    V2 = *v2;
    RTPT_BODY(1, 0, s0, s1, s2);
    fl = FLAG;
    if (nclip_average) {
        NCLIP();
        op = MAC0;
    }
    Psyz_GteLdv3(n0, n1, n2);
    Psyz_GteLdRgb(rgb);
    if (col) {
        NCCT(0x118043F);
    } else {
        NCDT(0x0F80416);
    }
    if (nclip_average) {
        AVSZ3();
        z = OTZ;
    } else {
        z = SZ3 >> 2;
    }
    *sxy0 = s0;
    *sxy1 = s1;
    *sxy2 = s2;
    Psyz_GteStRgb3(out0, out1, out2);
    *flag = (int)fl;
    *otz = z;
    if (nclip_average) {
        *opz = op;
    }
}

void Psyz_GteRotColorDpq3(
    SVECTOR* v0, SVECTOR* v1, SVECTOR* v2, SVECTOR* n0, SVECTOR* n1,
    SVECTOR* n2, CVECTOR* rgb, unsigned int* sxy0, unsigned int* sxy1,
    unsigned int* sxy2, CVECTOR* out0, CVECTOR* out1, CVECTOR* out2, int* flag,
    int* otz) {
    rot_color3(v0, v1, v2, n0, n1, n2, rgb, sxy0, sxy1, sxy2, out0, out1, out2,
               otz, flag, NULL, 0, 0);
}

void Psyz_GteRotAverageNclipColorDpq3(
    SVECTOR* v0, SVECTOR* v1, SVECTOR* v2, SVECTOR* n0, SVECTOR* n1,
    SVECTOR* n2, CVECTOR* rgb, unsigned int* sxy0, unsigned int* sxy1,
    unsigned int* sxy2, CVECTOR* out0, CVECTOR* out1, CVECTOR* out2, int* otz,
    int* flag, int* opz) {
    rot_color3(v0, v1, v2, n0, n1, n2, rgb, sxy0, sxy1, sxy2, out0, out1, out2,
               otz, flag, opz, 1, 0);
}

void Psyz_GteRotAverageNclipColorCol3(
    SVECTOR* v0, SVECTOR* v1, SVECTOR* v2, SVECTOR* n0, SVECTOR* n1,
    SVECTOR* n2, CVECTOR* rgb, unsigned int* sxy0, unsigned int* sxy1,
    unsigned int* sxy2, CVECTOR* out0, CVECTOR* out1, CVECTOR* out2, int* otz,
    int* flag, int* opz) {
    rot_color3(v0, v1, v2, n0, n1, n2, rgb, sxy0, sxy1, sxy2, out0, out1, out2,
               otz, flag, opz, 1, 1);
}

static long vector_normal(short x, short y, short z, int out[3]) {
    int sq = (int)((unsigned)(x * x) + (unsigned)(y * y) + (unsigned)(z * z));
    unsigned u = sq < 0 ? ~(unsigned)sq : (unsigned)sq;
#if defined(__GNUC__) || defined(__clang__)
    int lz = u ? __builtin_clz(u) : 32;
#elif defined(_MSC_VER)
    unsigned long bit;
    int lz = _BitScanReverse(&bit, u) ? 31 - (int)bit : 32;
#else
    int lz = 0;
    while (lz < 32 && !(u & 0x80000000u)) {
        u <<= 1;
        lz++;
    }
#endif
    int idx, f;
    GTE_TABLES();
    lz &= ~1;
    idx = (lz >= 24 ? sq << (lz - 24) : sq >> (24 - lz)) - 0x40;
    f = idx >= 0 && idx < 192 ? s_rsqrt_table[idx] : 0;
    lz = ((31 - lz) >> 1) & 31;
    out[0] = (x * f) >> lz;
    out[1] = (y * f) >> lz;
    out[2] = (z * f) >> lz;
    return sq;
}

void VectorNormal(VECTOR* v0, VECTOR* v1) {
    int out[3];
    vector_normal((short)v0->vx, (short)v0->vy, (short)v0->vz, out);
    v1->vx = out[0];
    v1->vy = out[1];
    v1->vz = out[2];
}

long VectorNormalS(VECTOR* v0, SVECTOR* v1) {
    int out[3];
    long sq = vector_normal((short)v0->vx, (short)v0->vy, (short)v0->vz, out);
    v1->vx = (short)out[0];
    v1->vy = (short)out[1];
    v1->vz = (short)out[2];
    return sq;
}

long VectorNormalSS(SVECTOR* v0, SVECTOR* v1) {
    int out[3];
    long sq = vector_normal(v0->vx, v0->vy, v0->vz, out);
    v1->vx = (short)out[0];
    v1->vy = (short)out[1];
    v1->vz = (short)out[2];
    return sq;
}

MATRIX* TransposeMatrix(MATRIX* m0, MATRIX* m1) {
    short t01 = m0->m[0][1], t02 = m0->m[0][2], t12 = m0->m[1][2];
    m1->m[0][0] = m0->m[0][0];
    m1->m[1][1] = m0->m[1][1];
    m1->m[2][2] = m0->m[2][2];
    m1->m[0][1] = m0->m[1][0];
    m1->m[1][0] = t01;
    m1->m[0][2] = m0->m[2][0];
    m1->m[2][0] = t02;
    m1->m[1][2] = m0->m[2][1];
    m1->m[2][1] = t12;
    return m1;
}

// External-emulator COP2/GTE bridge.
//
// Maps the canonical PSX GTE register file (data regs cop2.dataN, control regs
// cop2.ctrlN, and 25-bit COP2 commands) onto Psy-Z's internal high-level state.
// Intended for emulators integration: the emulator must catch the opcodes
// MTC2/CTC2/MFC2/CFC2/LWC2/SWC2 forwards them here.
//
// Register indices and naming follow
// https://psx-spx.consoledev.net/geometrytransformationenginegte/

static unsigned int pack_xy(short x, short y) {
    return ((unsigned int)(u16)x) | (((unsigned int)(u16)y) << 16);
}
static void unpack_xy(unsigned int v, short* x, short* y) {
    *x = (short)(v & 0xFFFF);
    *y = (short)((v >> 16) & 0xFFFF);
}

unsigned int Psyz_GteDataRead(unsigned idx) {
    switch (idx) {
    case 0:
        return ((unsigned int)(u16)V0.vx) | (((unsigned int)(u16)V0.vy) << 16);
    case 1:
        return (unsigned int)(int)V0.vz;
    case 2:
        return ((unsigned int)(u16)V1.vx) | (((unsigned int)(u16)V1.vy) << 16);
    case 3:
        return (unsigned int)(int)V1.vz;
    case 4:
        return ((unsigned int)(u16)V2.vx) | (((unsigned int)(u16)V2.vy) << 16);
    case 5:
        return (unsigned int)(int)V2.vz;
    case 6:
        return *(unsigned int*)&RGBC;
    case 7:
        return (unsigned int)OTZ;
    case 8:
        return (unsigned int)(int)IR0;
    case 9:
        return (unsigned int)(int)IR1;
    case 10:
        return (unsigned int)(int)IR2;
    case 11:
        return (unsigned int)(int)IR3;
    case 12:
        return pack_xy(SX0, SY0);
    case 13:
        return pack_xy(SX1, SY1);
    case 14:
        return pack_xy(SX2, SY2);
    case 15:
        return pack_xy(SXP, SYP);
    case 16:
        return (unsigned int)SZ0;
    case 17:
        return (unsigned int)SZ1;
    case 18:
        return (unsigned int)SZ2;
    case 19:
        return (unsigned int)SZ3;
    case 20:
        return RGB0;
    case 21:
        return RGB1;
    case 22:
        return RGB2;
    case 23:
        return RES1;
    case 24:
        return (unsigned int)MAC0;
    case 25:
        return (unsigned int)MAC1;
    case 26:
        return (unsigned int)MAC2;
    case 27:
        return (unsigned int)MAC3;
    default:
        return 0;
    }
}

void Psyz_GteDataWrite(unsigned idx, unsigned int v) {
    switch (idx) {
    case 0:
        V0.vx = (short)(v & 0xFFFF);
        V0.vy = (short)((v >> 16) & 0xFFFF);
        break;
    case 1:
        V0.vz = (short)(v & 0xFFFF);
        break;
    case 2:
        V1.vx = (short)(v & 0xFFFF);
        V1.vy = (short)((v >> 16) & 0xFFFF);
        break;
    case 3:
        V1.vz = (short)(v & 0xFFFF);
        break;
    case 4:
        V2.vx = (short)(v & 0xFFFF);
        V2.vy = (short)((v >> 16) & 0xFFFF);
        break;
    case 5:
        V2.vz = (short)(v & 0xFFFF);
        break;
    case 6:
        *(unsigned int*)&RGBC = v;
        break;
    case 7:
        OTZ = (u16)(v & 0xFFFF);
        break;
    case 8:
        IR0 = (short)(v & 0xFFFF);
        break;
    case 9:
        IR1 = (short)(v & 0xFFFF);
        break;
    case 10:
        IR2 = (short)(v & 0xFFFF);
        break;
    case 11:
        IR3 = (short)(v & 0xFFFF);
        break;
    case 12:
        unpack_xy(v, &SX0, &SY0);
        break;
    case 13:
        unpack_xy(v, &SX1, &SY1);
        break;
    case 14:
        unpack_xy(v, &SX2, &SY2);
        break;
    case 15:
        unpack_xy(v, &SXP, &SYP);
        break;
    case 16:
        SZ0 = (u16)(v & 0xFFFF);
        break;
    case 17:
        SZ1 = (u16)(v & 0xFFFF);
        break;
    case 18:
        SZ2 = (u16)(v & 0xFFFF);
        break;
    case 19:
        SZ3 = (u16)(v & 0xFFFF);
        break;
    case 20:
        RGB0 = v;
        break;
    case 21:
        RGB1 = v;
        break;
    case 22:
        RGB2 = v;
        break;
    case 23:
        RES1 = v;
        break;
    case 24:
        MAC0 = (int)v;
        break;
    case 25:
        MAC1 = (int)v;
        break;
    case 26:
        MAC2 = (int)v;
        break;
    case 27:
        MAC3 = (int)v;
        break;
    default:
        break;
    }
}

unsigned int Psyz_GteCtrlRead(unsigned idx) {
    switch (idx) {
    case 0:
        return ((unsigned int)(u16)M.m[0][0]) |
               (((unsigned int)(u16)M.m[0][1]) << 16);
    case 1:
        return ((unsigned int)(u16)M.m[0][2]) |
               (((unsigned int)(u16)M.m[1][0]) << 16);
    case 2:
        return ((unsigned int)(u16)M.m[1][1]) |
               (((unsigned int)(u16)M.m[1][2]) << 16);
    case 3:
        return ((unsigned int)(u16)M.m[2][0]) |
               (((unsigned int)(u16)M.m[2][1]) << 16);
    case 4:
        return (unsigned int)(int)M.m[2][2];
    case 5:
        return (unsigned int)M.t[0];
    case 6:
        return (unsigned int)M.t[1];
    case 7:
        return (unsigned int)M.t[2];
    case 8:
        return ((unsigned int)(u16)L1.m[0][0]) |
               (((unsigned int)(u16)L1.m[0][1]) << 16);
    case 9:
        return ((unsigned int)(u16)L1.m[0][2]) |
               (((unsigned int)(u16)L1.m[1][0]) << 16);
    case 10:
        return ((unsigned int)(u16)L1.m[1][1]) |
               (((unsigned int)(u16)L1.m[1][2]) << 16);
    case 11:
        return ((unsigned int)(u16)L1.m[2][0]) |
               (((unsigned int)(u16)L1.m[2][1]) << 16);
    case 12:
        return (unsigned int)(int)L1.m[2][2];
    case 13:
        return (unsigned int)L1.t[0];
    case 14:
        return (unsigned int)L1.t[1];
    case 15:
        return (unsigned int)L1.t[2];
    case 16:
        return ((unsigned int)(u16)L2.m[0][0]) |
               (((unsigned int)(u16)L2.m[0][1]) << 16);
    case 17:
        return ((unsigned int)(u16)L2.m[0][2]) |
               (((unsigned int)(u16)L2.m[1][0]) << 16);
    case 18:
        return ((unsigned int)(u16)L2.m[1][1]) |
               (((unsigned int)(u16)L2.m[1][2]) << 16);
    case 19:
        return ((unsigned int)(u16)L2.m[2][0]) |
               (((unsigned int)(u16)L2.m[2][1]) << 16);
    case 20:
        return (unsigned int)(int)L2.m[2][2];
    case 21:
        return (unsigned int)L2.t[0];
    case 22:
        return (unsigned int)L2.t[1];
    case 23:
        return (unsigned int)L2.t[2];
    case 24:
        return (unsigned int)OFX << 16;
    case 25:
        return (unsigned int)OFY << 16;
    case 26:
        return (unsigned int)H;
    case 27:
        return (unsigned int)(int)DQA;
    case 28:
        return (unsigned int)DQB;
    case 29:
        return (unsigned int)(int)ZSF3;
    case 30:
        return (unsigned int)(int)ZSF4;
    case 31:
        return FLAG;
    default:
        return 0;
    }
}

void Psyz_GteCtrlWrite(unsigned idx, unsigned int v) {
    switch (idx) {
    case 0:
        M.m[0][0] = (short)(v & 0xFFFF);
        M.m[0][1] = (short)((v >> 16) & 0xFFFF);
        break;
    case 1:
        M.m[0][2] = (short)(v & 0xFFFF);
        M.m[1][0] = (short)((v >> 16) & 0xFFFF);
        break;
    case 2:
        M.m[1][1] = (short)(v & 0xFFFF);
        M.m[1][2] = (short)((v >> 16) & 0xFFFF);
        break;
    case 3:
        M.m[2][0] = (short)(v & 0xFFFF);
        M.m[2][1] = (short)((v >> 16) & 0xFFFF);
        break;
    case 4:
        M.m[2][2] = (short)(v & 0xFFFF);
        break;
    case 5:
        M.t[0] = (int)v;
        break;
    case 6:
        M.t[1] = (int)v;
        break;
    case 7:
        M.t[2] = (int)v;
        break;
    case 8:
        L1.m[0][0] = (short)(v & 0xFFFF);
        L1.m[0][1] = (short)((v >> 16) & 0xFFFF);
        break;
    case 9:
        L1.m[0][2] = (short)(v & 0xFFFF);
        L1.m[1][0] = (short)((v >> 16) & 0xFFFF);
        break;
    case 10:
        L1.m[1][1] = (short)(v & 0xFFFF);
        L1.m[1][2] = (short)((v >> 16) & 0xFFFF);
        break;
    case 11:
        L1.m[2][0] = (short)(v & 0xFFFF);
        L1.m[2][1] = (short)((v >> 16) & 0xFFFF);
        break;
    case 12:
        L1.m[2][2] = (short)(v & 0xFFFF);
        break;
    case 13:
        L1.t[0] = (int)v;
        break;
    case 14:
        L1.t[1] = (int)v;
        break;
    case 15:
        L1.t[2] = (int)v;
        break;
    case 16:
        L2.m[0][0] = (short)(v & 0xFFFF);
        L2.m[0][1] = (short)((v >> 16) & 0xFFFF);
        break;
    case 17:
        L2.m[0][2] = (short)(v & 0xFFFF);
        L2.m[1][0] = (short)((v >> 16) & 0xFFFF);
        break;
    case 18:
        L2.m[1][1] = (short)(v & 0xFFFF);
        L2.m[1][2] = (short)((v >> 16) & 0xFFFF);
        break;
    case 19:
        L2.m[2][0] = (short)(v & 0xFFFF);
        L2.m[2][1] = (short)((v >> 16) & 0xFFFF);
        break;
    case 20:
        L2.m[2][2] = (short)(v & 0xFFFF);
        break;
    case 21:
        L2.t[0] = (int)v;
        break;
    case 22:
        L2.t[1] = (int)v;
        break;
    case 23:
        L2.t[2] = (int)v;
        break;
    // OFX/OFY are 20.12 fixed-point on the real GTE (PSY-Q's SetGeomOffset
    // writes `pixels << 16` into the ctrl reg). Psy-Z's RTPS math stores
    // them as integer pixels (it later does `OFX << 16` to align to 16.16),
    // so convert on the way in. Use arithmetic shift to keep sign.
    case 24:
        OFX = (int)v >> 16;
        break;
    case 25:
        OFY = (int)v >> 16;
        break;
    case 26:
        H = (u16)(v & 0xFFFF);
        break;
    case 27:
        DQA = (short)(v & 0xFFFF);
        break;
    case 28:
        DQB = (int)v;
        break;
    case 29:
        ZSF3 = (short)(v & 0xFFFF);
        break;
    case 30:
        ZSF4 = (short)(v & 0xFFFF);
        break;
    case 31:
        FLAG = v;
        break;
    default:
        break;
    }
}

static void NCLIP_cmd(unsigned int cmd) { NCLIP(); }
static void AVSZ3_cmd(unsigned int cmd) { AVSZ3(); }
static void AVSZ4_cmd(unsigned int cmd) { AVSZ4(); }
static void NOOP(unsigned int cmd) { (void)cmd; }

// 0x00 mirrors 0x01, verified on hardware. Undocumented on psx-spx.
// 0x1A mirrors 0x29, verified on hardware. Also undocumented on psx-spx.
static void (*const gte_ops[64])(unsigned int cmd) = {
    RTPS, RTPS,  NOOP,  NOOP, NOOP, NOOP,      NCLIP_cmd, NOOP, // 00-07
    NOOP, NOOP,  NOOP,  NOOP, OP,   NOOP,      NOOP,      NOOP, // 08-0F
    DPCS, INTPL, MVMVA, NCDS, CDP,  NOOP,      NCDT,      NOOP, // 10-17
    NOOP, NOOP,  DCPL,  NCCS, CC,   NOOP,      NCS,       NOOP, // 18-1F
    NCT,  NOOP,  NOOP,  NOOP, NOOP, NOOP,      NOOP,      NOOP, // 20-27
    SQR,  DCPL,  DPCT,  NOOP, NOOP, AVSZ3_cmd, AVSZ4_cmd, NOOP, // 28-2F
    RTPT, NOOP,  NOOP,  NOOP, NOOP, NOOP,      NOOP,      NOOP, // 30-37
    NOOP, NOOP,  NOOP,  NOOP, NOOP, GPF,       GPL,       NCCT, // 38-3F
};

void Psyz_GteCommand(unsigned int cmd) { gte_ops[cmd & 0x3F](cmd); }
