/* VIF0 (0x10003800, DMA channel 0, FIFO 0x10004000): the VIF of vif1.c built for VU0. */
#include "vu0.h"

#define MOH_VIF0 1
#define g_vu1               g_vu0
#define vu1_write_code      vu0_write_code
#define vu1_init()          ((void)0)
#define vif1_init           vif0_init
#define vif1_rd32           vif0_rd32
#define vif1_wr32           vif0_wr32
#define vif1_dma_kick       vif0_dma_kick
#define vif1_fifo_write     vif0_fifo_write
#define vif1_get_kick_count vif0_get_kick_count
#define vif1_get_direct_qwc vif0_get_direct_qwc
#define vif1_get_mscal_count vif0_get_mscal_count
#include "vif1.c"
