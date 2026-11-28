/* Link stubs for vu1gen (pc/src/pc_vu1.c built with -DVU1_GEN). */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>

int pc_trace;
void pc_log(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}
void gif_xgkick(const uint8_t *vu_mem, uint32_t addr) { (void)vu_mem; (void)addr; }
void gif_transfer(int path, const void *data, uint32_t count) { (void)path; (void)data; (void)count; }
