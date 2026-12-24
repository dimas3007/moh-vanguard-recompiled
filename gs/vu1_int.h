/* Shared by the VU1 interpreter (gs/vu1.c) and the VU1 block JIT (gs/vu1_jit.c). */
#ifndef MOH_VU1_INT_H
#define MOH_VU1_INT_H

#include <stdint.h>
#include "vu1.h"

#define VU1_MAX_STEPS (1u << 20) /* runaway guard: instruction pairs per run */

/* Operands of an instruction pair that can stall it */
typedef struct {
    uint8_t  vf[4];     /* VF registers read: up to 2 per half (e.g. MUL + DIV) */
    uint8_t  vfm[4];    /* lane masks (bit3 = x) */
    uint8_t  nvf;
    uint8_t  vi[2];     /* VI registers read */
    uint8_t  nvi;
    uint8_t  qwait;     /* needs FDIV unit idle (DIV/SQRT/RSQRT/WAITQ) */
    uint8_t  pwait;     /* needs EFU idle */
} Vu1Reads;

typedef void (*Vu1UpFn)(uint32_t up);
typedef int  (*Vu1LoFn)(uint32_t lo, uint32_t cur_pc, uint32_t link, uint32_t *branch_pc);

typedef struct {
    uint64_t raw;      /* instruction pair this entry was decoded from */
    Vu1UpFn  ufn;      /* NULL: NOP */
    Vu1LoFn  lfn;      /* NULL: NOP, or the I bit is set */
    Vu1Reads rd;
    uint8_t  valid;
    uint8_t  nowrite;  /* VF register both halves write: the lower write is dropped */
} Vu1Dec;

#if !defined(MOH_VU0) || !MOH_VU0 /* (VU0 includes gs/vu1.c with its own static copies) */
/* gs/vu1.c */
void  vu1_decode(Vu1Dec *d, uint64_t raw);
void  vu1_xgkick(uint32_t qw_addr);
float vu1_efu(uint32_t op2, const float *v, uint32_t fsf); /* EFU result of special2 opcode op2 */
void  vu1_interp(uint32_t steps);      /* run from g_vu1.pc and the current pipeline state to the E bit */
extern uint32_t g_vu1_code_gen;        /* changes whenever program memory changes */

/* gs/vu1_jit.c: runs from g_vu1.pc (all earlier results landed). 0: not possible, nothing done. */
int   vu1_jit_run(void);
int   vu1_jit_enabled(void);
void  vu1_jit_print_stats(void);
extern int      g_vu1_kick_mute;       /* XGKICK in a self-check run: 1 = hash only, 2 = hash and send */
extern uint64_t g_vu1_kick_hash;
#endif

#endif
