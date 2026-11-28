/*
 * PC port: the EE's software double-precision routines.
 *
 * The EE has no double FPU; the SDK's soft-float library passes doubles as
 * 64-bit integers in GPRs, and the game declares these routines either with
 * `double` or with `unsigned long long` (raw IEEE bits) — on the EE the two
 * are the same ABI. On i386 they are not (doubles return in st0, u64 in
 * edx:eax), so pc/tools/pcfix.py renames calls of the u64-returning form to
 * NAME__u64. Arguments are 8 bytes on the stack either way.
 */
#include <math.h>

#include "pc_platform.h"

static double b2d(uint64_t b) { double d; memcpy(&d, &b, 8); return d; }
static uint64_t d2b(double d) { uint64_t b; memcpy(&b, &d, 8); return b; }

/* Arguments are declared as double; a u64-bits caller passes identical stack bytes. */
double dpadd(double a, double b) { return a + b; }
double dpsub(double a, double b) { return a - b; }
double dpmul(double a, double b) { return a * b; }
double dpdiv(double a, double b) { return a / b; }
int dpcmp(double a, double b) { return a < b ? -1 : a > b ? 1 : 0; }
float dptofp(double a) { return (float)a; }
int dptoli(double a) { return (int)a; }
double fptodp(float a) { return a; }
double litodp(int a) { return a; }

uint64_t dpadd__u64(double a, double b) { return d2b(a + b); }
uint64_t dpsub__u64(double a, double b) { return d2b(a - b); }
uint64_t dpmul__u64(double a, double b) { return d2b(a * b); }
uint64_t dpdiv__u64(double a, double b) { return d2b(a / b); }
uint64_t fptodp__u64(float a) { return d2b(a); }
uint64_t litodp__u64(int a) { return d2b(a); }
uint64_t pow__u64(double a, double b) { return d2b(pow(a, b)); }
uint64_t sqrt__u64(double a) { return d2b(sqrt(a)); }
uint64_t sin__u64(double a) { return d2b(sin(a)); }
uint64_t cos__u64(double a) { return d2b(cos(a)); }
uint64_t atan2__u64(double a, double b) { return d2b(atan2(a, b)); }
uint64_t acos__u64(double a) { return d2b(acos(a)); }
uint64_t atof__u64(const char *s) { return d2b(atof(s)); }

/* matrix_print.c's QUAT_toAxis / QUAT_interpS (see the XENO_PC block there). */
uint64_t pc_soft_acos_d2b(double a) { return d2b(acos(a)); }
uint64_t pc_soft_acos_b2b(uint64_t a) { return d2b(acos(b2d(a))); }
double pc_soft_fptodp_d(float a) { return a; }
uint64_t pc_soft_fptodp_b(float a) { return d2b(a); }
