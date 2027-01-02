#ifndef S5_CPU3_H
#define S5_CPU3_H

#include <stdint.h>
#include "s5_devkit_abi.h"
#include "s5_cpu3_abi.h"
#include "s5_bundle_abi.h"

/* ============================================================================
 * Luminol CPU3 Linux Stage-2 Hot-Loader & S5BD Bundle Reader (RTOS Core)
 *
 * Bridges A:\S5_DK.BIN trailing S5BD container and CPU3 Stage-1 loader
 * (/usr/pvc/bin/s5ldr @ /dev/icc2, 0xC002):
 *   - Ultra-lean Core .bss (<= 64 B; zero static payload buffers)
 *   - Strict fail-closed S5BD header/entry CRC32 + overlap/bounds validation
 *   - 2-consecutive-failure circuit breaker against restart loops
 *   - Lazy deferred S5_BD_FLAG_AUTOSTART probe (+0 ms boot latency)
 * ============================================================================ */

#define S5_CPU3_OK              (0)
#define S5_CPU3_ERR_NOT_FOUND   (-1)
#define S5_CPU3_ERR_BAD_BUNDLE  (-2)
#define S5_CPU3_ERR_IO_OOM      (-3)
#define S5_CPU3_ERR_BAD_PHYS    (-4)
#define S5_CPU3_ERR_BREAKER     (-5)
#define S5_CPU3_ERR_NO_LOADER   (-8) /* Matches S5_NET_ERR_NO_DAEMON */

#define S5_CPU3_MAX_CONSEC_FAIL 2u

void    s5_cpu3_init(volatile S5BootstrapEnv *env);
void    s5_cpu3_shutdown(void);
void    s5_cpu3_shutdown_poweroff(void);
void    s5_cpu3_clear_marker(void);

int     s5_cpu3_is_loader_present(void);
int32_t s5_cpu3_get_status(void);

int     s5_cpu3_read_entry_dram(const char *name, uint16_t expected_type,
                                uint32_t *out_phys, uint32_t *out_size,
                                uint32_t *out_crc, void **out_alloc);
int     s5_cpu3_launch_stage2(const char *name);
void    s5_cpu3_mark_healthy(void);
void    s5_cpu3_note_status(int32_t st);
void    s5_cpu3_cancel_launch(void);
void    s5_cpu3_release_stage2_buf(void);
int     s5_cpu3_has_stage2_buf(void);
int     s5_cpu3_is_launch_in_flight(void);
int     s5_cpu3_was_autostart_launched(void);

#ifdef S5_HOST_TEST
void    s5_cpu3_host_reset(void);
void    s5_cpu3_host_set_state(volatile uint32_t *state2);
int     s5_cpu3_host_has_state(void);
void    s5_cpu3_host_set_bundle(const uint8_t *buf, uint32_t len);
void    s5_cpu3_host_set_mock_phys(uint32_t phys_addr);
#endif

#endif /* S5_CPU3_H */
