/*
 * PC port: the resident VU0 microprogram (src/main/vu0/Vu0MicroCode.dvp) in C.
 *
 * The EE starts a routine with vcallms/vcallmsr; the translated asm calls
 * pc_vu0_callms(byte address). Each entry below follows the .dvp pair by pair
 * (documentation/libraries/math.md, "The resident VU0 microprogram"):
 *   vf28..vf31  resident matrix, one column per register (lane = row)
 *   vf24..vf27  scratch matrix, copied to vf28..vf31 by the shared exit
 *   vi13        matrix stack pointer in VU0 data quadwords, masked with 0x7C
 *   VU0 data memory (EE 0x11004000, mapped by pc_memory.c): the 32-entry
 *               circular stack at quadwords 0..127, frustum planes at 0x80/0x81
 * Pipeline timing and flags are not modelled: results are what the program
 * computes once each routine has run to completion, which is all the EE can
 * observe (it reads results through interlocked transfers).
 */
#include <math.h>

#include "pc_platform.h"

#define VF pc_vu0.vf
#define VU0_DATA ((float (*)[4])0x11004000u)

static void copy4(float *d, const float *s) { memcpy(d, s, 16); }

/* Vu0Sin: vf01.x = sin(vf04.x) with the program's range reduction and fitted polynomial. */
static void vu0_sin(void)
{
    float a = VF[4][0];
    float k = a >= 0.0f ? (float)(int)(a * 0.3183098862f + 0.5f)
                        : (float)(int)(a * 0.3183098862f - 0.5f);
    float x = a - k * 3.1415926536f;          /* reduced to [-pi/2, pi/2] */
    float x2 = x * x;
    float x3 = x * x2, x5 = x3 * x2, x7 = x5 * x2, x9 = x7 * x2;
    float r = x - 0.16666657f * x3 + 0.0083330255f * x5 - 0.00019807414f * x7 + 0.00000260188f * x9;

    if (((int)k) & 1)
        r = -r;
    VF[1][0] = r;
}

static void vu0_cos(void)
{
    VF[4][0] += 1.5707963268f;                /* the program adds pi/2 into vf04.x */
    vu0_sin();
}

static void copy_exit(void)
{
    copy4(VF[28], VF[24]);
    copy4(VF[29], VF[25]);
    copy4(VF[30], VF[26]);
    copy4(VF[31], VF[27]);
}

static void unit(void)
{
    static const float id[4][4] = { { 1, 0, 0, 0 }, { 0, 1, 0, 0 }, { 0, 0, 1, 0 }, { 0, 0, 0, 1 } };

    memcpy(VF[28], id, sizeof(id));
}

/* column-major product: out = M * col */
static void mvec(float *out, const float *col)
{
    float r[4];
    int k;

    for (k = 0; k < 4; k++)
        r[k] = VF[28][k] * col[0] + VF[29][k] * col[1] + VF[30][k] * col[2] + VF[31][k] * col[3];
    copy4(out, r);
}

/* current := M * A, A's columns in vf04..vf07 */
static void mul(void)
{
    mvec(VF[24], VF[4]);
    mvec(VF[25], VF[5]);
    mvec(VF[26], VF[6]);
    mvec(VF[27], VF[7]);
    copy_exit();
}

static void reverse(void)
{
    int r, c;
    float t[4][4];

    for (c = 0; c < 4; c++)
        for (r = 0; r < 4; r++)
            t[r][c] = VF[28 + c][r];
    memcpy(VF[24], t, sizeof(t));
    copy_exit();
}

static void inverse(void)
{
    /* affine inverse: cofactor rows of the 3x3, determinant, adjugate * translation */
    const float *c0 = VF[28], *c1 = VF[29], *c2 = VF[30], *t = VF[31];
    float r0[3], r1[3], r2[3], det, q, tr[3];
    int k;

    r0[0] = c1[1] * c2[2] - c1[2] * c2[1];
    r0[1] = c2[1] * c0[2] - c2[2] * c0[1];
    r0[2] = c0[1] * c1[2] - c0[2] * c1[1];
    r1[0] = c1[2] * c2[0] - c1[0] * c2[2];
    r1[1] = c2[2] * c0[0] - c2[0] * c0[2];
    r1[2] = c0[2] * c1[0] - c0[0] * c1[2];
    r2[0] = c1[0] * c2[1] - c1[1] * c2[0];
    r2[1] = c2[0] * c0[1] - c2[1] * c0[0];
    r2[2] = c0[0] * c1[1] - c0[1] * c1[0];
    det = r0[0] * c0[0] + r1[0] * c0[1] + r2[0] * c0[2];
    q = pcv_fdiv(1.0f, det);
    for (k = 0; k < 3; k++)
        tr[k] = r0[k] * t[0] + r1[k] * t[1] + r2[k] * t[2];
    /* the program stores the cofactor rows as the new columns (transposed adjugate) */
    for (k = 0; k < 3; k++) {
        VF[28][k] = r0[k] * q;
        VF[29][k] = r1[k] * q;
        VF[30][k] = r2[k] * q;
        VF[31][k] = -(tr[k] * q);
    }
    VF[28][3] = VF[29][3] = VF[30][3] = 0.0f;
    VF[31][3] = 1.0f;
}

static void scale(void)
{
    int k;

    for (k = 0; k < 4; k++) {
        VF[24][k] = VF[28][k] * VF[4][0];
        VF[25][k] = VF[29][k] * VF[4][1];
        VF[26][k] = VF[30][k] * VF[4][2];
        VF[27][k] = VF[31][k] * VF[4][3];
    }
    copy_exit();
}

static void trans(void)
{
    mvec(VF[31], VF[4]);
}

static void rotv(void)
{
    float s, c, a[4], t[4];
    int k;

    copy4(a, VF[5]);
    vu0_sin();
    s = VF[1][0];
    for (k = 0; k < 4; k++)
        VF[24][k] = a[k] * s;
    vu0_cos();
    c = VF[1][0];
    for (k = 0; k < 3; k++)
        t[k] = a[k] * (1.0f - c);
    t[3] = 0.0f;
    /* Rodrigues columns (as built in vf04..vf07), then current := M * R */
    VF[4][0] = t[0] * a[0] + c;        VF[4][1] = t[1] * a[0] + VF[24][2]; VF[4][2] = t[2] * a[0] - VF[24][1]; VF[4][3] = 0;
    VF[5][0] = t[0] * a[1] - VF[24][2]; VF[5][1] = t[1] * a[1] + c;        VF[5][2] = t[2] * a[1] + VF[24][0]; VF[5][3] = 0;
    VF[6][0] = t[0] * a[2] + VF[24][1]; VF[6][1] = t[1] * a[2] - VF[24][0]; VF[6][2] = t[2] * a[2] + c;        VF[6][3] = 0;
    VF[7][0] = 0; VF[7][1] = 0; VF[7][2] = 0; VF[7][3] = 1;
    mul();
}

/* Rx/Ry/Rz: columns i, j mixed: col_i' = c*col_i + sgn*s*col_j, col_j' = c*col_j - sgn*s*col_i */
static void rot_axis(int i, int j, int sign)
{
    float s, c;
    int k;

    vu0_sin();
    s = VF[1][0];
    VF[5][0] = s;
    vu0_cos();
    c = VF[1][0];
    copy4(VF[24], VF[28]);
    copy4(VF[25], VF[29]);
    copy4(VF[26], VF[30]);
    copy4(VF[27], VF[31]);
    for (k = 0; k < 4; k++) {
        VF[24 + i][k] = c * VF[28 + i][k] + sign * s * VF[28 + j][k];
        VF[24 + j][k] = c * VF[28 + j][k] - sign * s * VF[28 + i][k];
    }
    copy_exit();
}

static void frustum(void)
{
    const float *lo = VU0_DATA[0x80], *hi = VU0_DATA[0x81];
    float l = lo[0], b = lo[1], n = lo[2], r = hi[0], t = hi[1], f = hi[2];
    float irl = pcv_fdiv(1.0f, r - l), itb = pcv_fdiv(1.0f, t - b), ifn = pcv_fdiv(1.0f, f - n);

    memset(VF[4], 0, 16 * 4);
    VF[4][0] = 2.0f * n * irl;
    VF[5][1] = 2.0f * n * itb;
    VF[6][0] = (r + l) * irl;
    VF[6][1] = (t + b) * itb;
    VF[6][2] = -((f + n) * ifn);
    VF[6][3] = -1.0f;
    VF[7][2] = -(2.0f * n * f * ifn);
    pc_vu0.vi[1] = 0x80;
    mul();
}

static void push(void)
{
    int sp = pc_vu0.vi[13] & 0x7c;

    copy4(VU0_DATA[sp + 0], VF[28]);
    copy4(VU0_DATA[sp + 1], VF[29]);
    copy4(VU0_DATA[sp + 2], VF[30]);
    copy4(VU0_DATA[sp + 3], VF[31]);
    pc_vu0.vi[13] = (sp + 4) & 0x7c;
    pc_vu0.vi[1] = 0x7c;
}

static void pop(void)
{
    int sp = (pc_vu0.vi[13] - pc_vu0.vi[1] * 4) & 0x7c;

    pc_vu0.vi[13] = sp;
    pc_vu0.vi[1] = 0x7c;
    copy4(VF[28], VU0_DATA[sp + 0]);
    copy4(VF[29], VU0_DATA[sp + 1]);
    copy4(VF[30], VU0_DATA[sp + 2]);
    copy4(VF[31], VU0_DATA[sp + 3]);
}

static void rtps(void)
{
    float p[4], q;
    int k;

    mvec(VF[1], VF[4]);
    q = pcv_fdiv(1.0f, VF[1][3]);
    pc_vu0.q = q;
    for (k = 0; k < 4; k++)
        p[k] = VF[1][k] * q;
    for (k = 0; k < 3; k++)
        VF[1][k] = p[k] * VF[5][k] + VF[6][k];
    pcv_ftoi(VF[7], VF[1], 4, 3);       /* x, y: 12.4 fixed point */
    pcv_ftoi(VF[7], VF[1], 0, 4);       /* z: integer */
    VF[7][3] = q;
}

static void light_calc_matrix(void)
{
    int k;

    for (k = 0; k < 3; k++) {
        VF[24][k] = VF[5][k];
        VF[25][k] = VF[7][k];
        VF[26][k] = VF[9][k];
        VF[27][k] = VF[4][k];
        VF[20 + k][0] = VF[6][k];
        VF[20 + k][1] = VF[8][k];
        VF[20 + k][2] = VF[10][k];
        VF[20 + k][3] = 0.0f;
    }
    VF[24][3] = VF[25][3] = VF[26][3] = 0.0f;
    VF[27][3] = 1.0f;
    VF[23][0] = VF[23][1] = VF[23][2] = 0.0f;
    VF[23][3] = 1.0f;
}

void pc_vu0_callms(pc_u32 address)
{
    switch (address) {
    case 0x020: vu0_sin(); break;                       /* Vu0CallSin */
    case 0x0E8: vu0_cos(); break;                       /* Vu0CallCos */
    case 0x108: unit(); break;                          /* Vu0CallMatrixStackUnit */
    case 0x130: mul(); break;                           /* Vu0CallMatrixStackMul */
    case 0x1B8: reverse(); break;                       /* Vu0CallMatrixStackReverse */
    case 0x218: inverse(); break;                       /* Vu0CallMatrixStackInverse */
    case 0x2E8: scale(); break;                         /* Vu0CallMatrixStackScale */
    case 0x310: trans(); break;                         /* Vu0CallMatrixStackTrans */
    case 0x338: rotv(); break;                          /* Vu0CallMatrixStackRotV */
    case 0x3D0: rot_axis(1, 2, 1); break;               /* Vu0CallMatrixStackRotX */
    case 0x418: rot_axis(0, 2, -1); break;              /* Vu0CallMatrixStackRotY */
    case 0x460: rot_axis(0, 1, 1); break;               /* Vu0CallMatrixStackRotZ */
    case 0x4A8: frustum(); break;                       /* Vu0CallMatrixStackFrustum */
    case 0x538: push(); unit(); break;                  /* Vu0CallMatrixStackPushUnit */
    case 0x580: push(); break;                          /* Vu0CallMatrixStackPush */
    case 0x5C8: pop(); break;                           /* Vu0CallMatrixStackPop */
    case 0x620: mvec(VF[5], VF[4]); break;              /* Vu0CallMatrixStackMulVector */
    case 0x648: rtps(); break;                          /* Vu0CallMatrixStackRTPS */
    case 0x6A8: light_calc_matrix(); break;             /* Vu0CallLightCalcMatrix */
    default:
        pc_log("VU0 microprogram call to unknown address %#x", (unsigned)address);
        break;
    }
}
