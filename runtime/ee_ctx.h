#pragma once
#include <stdint.h>
#include <stddef.h>
#include <string.h>

#define EE_RAM_SIZE (32u * 1024u * 1024u)
#define EE_SPR_SIZE (16u * 1024u)

typedef union {
    uint8_t  u8[16];
    int8_t   s8[16];
    uint16_t u16[8];
    int16_t  s16[8];
    uint32_t u32[4];
    int32_t  s32[4];
    uint64_t u64[2];
    int64_t  s64[2];
    float    f32[4];
} EEU128;

typedef union {
    float    f;
    uint32_t u;
    int32_t  s;
} EEF32;

typedef struct EEContext {
    EEU128   r[32];
    uint64_t hi, lo;
    uint64_t hi1, lo1;
    uint32_t sa;

    EEF32    f[32];
    float    facc;
    uint32_t fcr31;

    /* VU0 macro state */
    EEU128   vf[32];
    EEU128   vacc;
    uint32_t vi[16];
    float    vq;
    float    vp;
    uint32_t vu0_mac;        /* MAC flags of the last FMAC macro instruction */
    uint32_t vu0_mac_sticky; /* OR of vu0_mac since the last status write */

    /* Guest memory */
    uint8_t *ram; /* 32 MB EE main RAM (0x00000000..0x01FFFFFF) */
    uint8_t *spr; /* 16 KB Scratchpad  (0x70000000..0x70003FFF) */

    /* Runtime / HLE state */
    uint32_t heap_end;
    uint32_t sif_regs[32];
    uint32_t intc_handlers[32];
    uint32_t dmac_handlers[16];
    uint32_t dmac_pending;
    int      in_intc;
    uint64_t gs_imr;
    uint64_t syscall_count;
    int      stop_requested;
} EEContext;

/* CPU state an interrupt handler may clobber: everything before the guest memory pointers. */
#define EE_CPU_STATE_SIZE offsetof(EEContext, ram)
typedef struct { uint8_t b[EE_CPU_STATE_SIZE]; } EECpuSave;
#define EE_CPU_SAVE(ctx, sv)    memcpy(&(sv), (ctx), EE_CPU_STATE_SIZE)
#define EE_CPU_RESTORE(ctx, sv) memcpy((ctx), &(sv), EE_CPU_STATE_SIZE)

/* Asynchronous interrupt delivery: a host timer sets g_moh_irq_pending every 1 ms and
 * recompiled code polls it on loop back-edges (MOH_IRQ_POLL), where it is safe to run
 * interrupt handlers and to preempt the running thread. */
extern volatile int g_moh_irq_pending;
extern volatile int g_moh_ei;
void moh_irq_poll(EEContext *ctx);
#define MOH_IRQ_POLL() do { if (g_moh_irq_pending) moh_irq_poll(ctx); } while (0)

void moh_fire_intc(EEContext *ctx, uint32_t cause);
void moh_fire_dmac(EEContext *ctx, uint32_t channel);
void moh_hw_poll(EEContext *ctx, int what); /* deliver VBLANK (1) / Timer 1 (2) if due */

/* Runtime instruction helpers */
void ee_div(EEContext *ctx, int32_t a, int32_t b);
void ee_divu(EEContext *ctx, uint32_t a, uint32_t b);
void ee_exec_cop0(EEContext *ctx, uint32_t pc, uint32_t word);
/* ee_exec_cop2 is static inline in ee_cop2.h (included by ee_mem.h) */
void ee_exec_mmi(EEContext *ctx, uint32_t pc, uint32_t word);
int  ee_cop0_cond(EEContext *ctx);
int  ee_cop2_cond(EEContext *ctx);
/* ee_lqc2 / ee_sqc2 are static inline in ee_mem.h */
void ee_unimpl(EEContext *ctx, uint32_t pc, uint32_t word);
void ee_fpu_set_host_mode(void); /* host MXCSR = PS2 rounding (call on each EE thread/fiber) */

/* HLE hooks */
void moh_syscall(EEContext *ctx, uint32_t pc);
void moh_break(EEContext *ctx, uint32_t pc, uint32_t code);
