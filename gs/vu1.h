#ifndef MOH_VU1_H
#define MOH_VU1_H

#include <stdint.h>

#define VU1_CODE_SIZE 16384u /* 16 KB (2048 64-bit instruction pairs) */
#define VU1_DATA_SIZE 16384u /* 16 KB (1024 128-bit qwords) */

typedef union {
    float    f[4];
    uint32_t u[4];
    int32_t  s[4];
} Vu1Reg;

typedef struct {
    uint8_t  code[VU1_CODE_SIZE];
    Vu1Reg   mem[1024];
    Vu1Reg   vf[32];
    Vu1Reg   acc;
    uint16_t vi[16];
    float    q;
    float    p;
    float    i_reg;
    uint32_t r_reg;
    uint32_t mac_flags;
    uint32_t status_flags;
    uint32_t clip_flags;
    uint32_t tops;  /* double-buffer TOPS (updated by VIF1) */
    uint32_t top;   /* current TOP read by XTOP */
    uint32_t itop;  /* ITOP read by XITOP */
    uint32_t pc;    /* in 64-bit instruction units (0..2047) */
    uint64_t exec_count;
    uint64_t xgkick_count;
    /* Pipeline timing: Q (FDIV) and P (EFU) results become visible only after their latency.
     * Software-pipelined microcode reads the previous Q/P while the next divide is in flight. */
    uint64_t cycle;
    float    q_pending;
    uint64_t q_ready;
    int      q_busy;
    float    p_pending;
    uint64_t p_ready;
    int      p_busy;
} Vu1State;

extern Vu1State g_vu1;

void vu1_init(void);
void vu1_write_code(uint32_t addr_qw_half, const uint8_t *src, uint32_t bytes);
void vu1_write_data_qw(uint32_t qw_addr, uint32_t x, uint32_t y, uint32_t z, uint32_t w);
void vu1_run(uint32_t start_pc, int is_continue);

#endif /* MOH_VU1_H */
