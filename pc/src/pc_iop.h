/* PC port: interfaces between the EE SIF layer (pc_iop.c), the IOP host
 * thread (pc_iop_kernel.c) and the SPU2 (pc_spu2.c). */
#ifndef PC_IOP_H
#define PC_IOP_H

#include <stdint.h>

/* One EE -> IOP RPC in flight (lives on the calling EE thread's stack). */
typedef struct PcIopCall {
    unsigned int rpc;
    int fno;
    void *send;
    int ssize;
    void *recv;
    int rsize;
    int ee_sema;
    struct PcIopCall *next;
} PcIopCall;

/* pc_iop_kernel.c */
extern uint64_t pc_iop_samples;
void pc_iop_boot(void);
int pc_iop_wait_server(unsigned int id);
int pc_iop_call(unsigned int rpc, int fno, void *send, int ssize, void *recv, int rsize);
void pc_iop_call_done(PcIopCall *c);
void pc_iop_kick(void);

/* pc_iop.c: IOP -> EE call; thread-safe. Sets *done (and kicks the IOP) once
 * the EE server function ran and its reply was copied to recv. Returns 0 when
 * no EE server is registered for rpc. */
int pc_sif_call_ee(unsigned int rpc, unsigned int cmd, const void *send, int ssize, void *recv, int rsize,
                   volatile int *done);

/* pc_spu2.c (IOP thread only) */
void pc_spu2_open(void);
int pc_spu2_wanted(void);           /* samples the output can take now */
void pc_spu2_run(int samples);      /* mix and output */
void pc_spu2_interrupts(void);      /* run pending DMA / IRQ handlers */
int pc_spu2_interrupt_pending(void);

#endif
