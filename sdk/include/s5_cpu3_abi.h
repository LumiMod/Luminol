#ifndef S5_CPU3_ABI_H
#define S5_CPU3_ABI_H

#include <stdint.h>
#include "s5_memmap.h"

/* ============================================================================
 * Luminol CPU3 Linux Pure Stage-1 Loader ABI (s5ldr @ /dev/icc2)
 *
 * Minimal 1-operation bootstrap contract between CPU0 RTOS (S5_DK.BIN) and
 * CPU3 ARM Linux 3.18.18 (/usr/pvc/bin/s5ldr):
 *   - Hardware doorbell : Panasonic ICC Channel 2 (0xC002 <-> /dev/icc2, SGI14)
 *   - 8-byte state word : 0x879FFFF8..0x879FFFFF (end of gap between HighTramp
 *                         and NetSHM; 0 B NAND patch, 0 conflict)
 *       +0x00 (0x879FFFF8) : int32_t  status (0=IDLE, 1=RUNNING, <0=error/-sig)
 *       +0x04 (0x879FFFFC) : uint32_t marker (S5_C3_MAGIC "C3LD" when ready)
 *   - 16-byte doorbell  : S5Cpu3BootMsg { magic, phys_addr, size, crc32 }
 * ============================================================================ */

#define S5_C3_ICC_CH            0xC002u      /* /dev/icc2 (permanent Luminol loader channel) */
#define S5_C3_ICC_DEV_PATH      "/dev/icc2"
#define S5_C3_ICC_IOCTL_TIMEOUT 0x5C01u      /* libicc.so verified ioctl cmd */

#define S5_C3_MAGIC             0x444C3343u  /* "C3LD" */

#define S5_C3_STATE_PHYS        0x879FFFF8u  /* Matches S5_MM_CPU3_LDR_STATE_HIGH_BASE */
#define S5_C3_STATUS_PHYS       0x879FFFF8u  /* int32_t: 0=IDLE, 1=RUNNING, <0=err/-sig */
#define S5_C3_MARKER_PHYS       0x879FFFFCu  /* uint32_t: S5_C3_MAGIC ("C3LD") */

#define S5_C3_ELF_MAX_SIZE      (2u * 1024u * 1024u) /* 2 MiB max Stage-2 ELF */

/* Status & explicit negative error codes published to S5_C3_STATUS_PHYS */
#define S5_C3_ST_IDLE           (0)
#define S5_C3_ST_RUNNING        (1)
#define S5_C3_ERR_RANGE         (-10) /* Invalid size, alignment, overflow, or DRAM whitelist violation */
#define S5_C3_ERR_MEM           (-11) /* /dev/mem open or mmap failure */
#define S5_C3_ERR_ELF           (-12) /* Invalid ELF32 ARM static soft-float header or PT_DYNAMIC/PT_INTERP */
#define S5_C3_ERR_CRC           (-13) /* IEEE 802.3 CRC32 mismatch */
#define S5_C3_ERR_IO            (-14) /* Failed to stage /tmp/s5_c3 */
#define S5_C3_ERR_FORK          (-15) /* fork() failed */
#define S5_C3_ERR_SIG_BASE      (-50) /* Child terminated by signal sig => S5_C3_ERR_SIG_BASE - sig (never collides with -10..-15) */
#define S5_C3_ERR_EXIT_BASE     (-100) /* Non-zero child exit code => S5_C3_ERR_EXIT_BASE - exit_code */

/* Strict physical bus DRAM whitelist (verified on MN2WS0310 / pvc03v):
 *   - Range A [0x87A00000, 0x87EE7000) : 07_postboot3 tail cave (NetSHM when idle + PB3 fallback heap)
 *   - Range B [0x88A67000, 0xFFFE0000) : Bank-0 RTOS data / s5_heap (0x8FC00000..0xBFFFFFFF)
 *                                        and Bank-1 High DRAM (0xC0000000..0xFFFDFFFF), non-crossing at 0xC0000000
 * Hard-rejects:
 *   - 0x40000000..0x7FFFFFFF : Peripheral MMIO / SRAM
 *   - 0x80000000..0x801FFFFF : Exception vectors & CPU3 boot mailbox
 *   - 0x80200000..0x830FFFFF : CPU3 Linux 47 MiB exclusive RAM
 *   - 0x83100000..0x83DFFFFF : 30_rootfs1 (slram0) & 31_rootfs2 (slram1)
 *   - 0x84268000..0x8457FFFF : CEVA-XM4 CDNN runtime
 *   - 0x86280000..0x879FFFFF : 03_program, live EEPROM/history/lens_hist, 05_pb1, 07_pb3 code, HighTramp, s5ldr state
 *   - 0x87F07000..0x88A66FFF : 09_postboot5 & 21_osddata
 *   - 0xFFFE0000..0xFFFFFFFF : Top guard & high vectors */
#define S5_C3_DRAM_RANGE_A_LO   0x87A00000u
#define S5_C3_DRAM_RANGE_A_HI   0x87EE7000u
#define S5_C3_DRAM_RANGE_B_LO   0x88A67000u
#define S5_C3_DRAM_BANK0_HI     0xC0000000u
#define S5_C3_DRAM_RANGE_B_HI   0xFFFE0000u

typedef struct {
    uint32_t magic;      /* Must equal S5_C3_MAGIC ("C3LD") */
    uint32_t phys_addr;  /* Safe DRAM physical address (4-byte aligned) */
    uint32_t size;       /* ELF byte size (52 .. S5_C3_ELF_MAX_SIZE) */
    uint32_t crc32;      /* IEEE 802.3 CRC32 */
} S5Cpu3BootMsg;         /* Strictly 16 bytes = 1 /dev/icc2 packet */

_Static_assert(sizeof(S5Cpu3BootMsg) == 16u, "S5Cpu3BootMsg must be 16 B");
_Static_assert(S5_C3_STATE_PHYS == S5_MM_CPU3_LDR_STATE_HIGH_BASE, "S5_C3_STATE_PHYS memmap drift");
_Static_assert(S5_C3_STATUS_PHYS == S5_MM_CPU3_LDR_STATE_HIGH_BASE, "S5_C3_STATUS_PHYS memmap drift");
_Static_assert(S5_C3_MARKER_PHYS == S5_MM_CPU3_LDR_STATE_HIGH_BASE + 4u, "S5_C3_MARKER_PHYS memmap drift");
_Static_assert(S5_C3_DRAM_RANGE_A_LO == S5_MM_NET_SHM_HIGH_BASE, "Range A lower bound memmap drift");
_Static_assert(S5_C3_DRAM_RANGE_A_HI == S5_MM_PB3_CAVE_HI + 0x80000000u, "Range A upper bound memmap drift");

static inline int s5_c3_phys_range_allowed(uint32_t pa, uint32_t len) {
    if (len == 0u || (pa & 3u) != 0u) return 0;
    uint32_t end = pa + len;
    if (end <= pa) return 0;
    if (pa >= S5_C3_DRAM_RANGE_A_LO && end <= S5_C3_DRAM_RANGE_A_HI) return 1;
    if (pa >= S5_C3_DRAM_RANGE_B_LO && end <= S5_C3_DRAM_BANK0_HI)   return 1;
    if (pa >= S5_C3_DRAM_BANK0_HI   && end <= S5_C3_DRAM_RANGE_B_HI) return 1;
    return 0;
}

#endif /* S5_CPU3_ABI_H */
