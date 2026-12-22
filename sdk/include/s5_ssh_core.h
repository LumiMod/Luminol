#ifndef S5_SSH_CORE_H
#define S5_SSH_CORE_H

#include <stdint.h>
#include "s5_ui_abi.h"

/* ============================================================================
 * Luminol Core Built-In Wireless Debug Server (S5Wire v2.0, Default OFF)
 *
 * Integrated directly into Core's "Network" (网络) L1 tab as L2 sub-tab
 * "Debug SSH" (无线调试). Strictly ZERO overhead when disabled (default OFF):
 *   - 0 B heap allocated (SshServer + aux buffers allocated lazily only when ON)
 *   - 0 TCP listeners, 0 BT listeners, 0 s5_net refcount held, 0 ICC kicks
 * ============================================================================ */

void    s5_ssh_core_register_ui(S5UiHandle l1_net);
void    s5_ssh_core_on_poll_tick(uint32_t elapsed_ms);
void    s5_ssh_core_shutdown(void);
void    s5_ssh_core_shutdown_poweroff(void);

int     s5_ssh_core_set_enabled(int enable);
int     s5_ssh_core_is_enabled(void);
int     s5_ssh_core_set_port(int32_t port);
int32_t s5_ssh_core_get_port(void);

#endif /* S5_SSH_CORE_H */
