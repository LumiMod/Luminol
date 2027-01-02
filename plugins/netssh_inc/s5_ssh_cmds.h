#ifndef S5_SSH_CMDS_H
#define S5_SSH_CMDS_H

/* ============================================================================
 * LumiMod DC-S5 (MC801 V2.9) Extended SSH Command Suite (netssh.s5p v1.1)
 *
 * All commands run inside the hot-pluggable SD plugin (0 B added to S5_DK.BIN,
 * 0 B NAND patch, pure ASCII output -> 0 B font pack growth).
 *
 * Categories:
 *   1. Camera Telemetry & Live Params : cam_info, cam_set, toast, ui, beep, kv_flush
 *   2. Safe Memory Read & Dump        : mem_read (hexdump), peek, mem_dump
 *   3. Firewall-Guarded Live Patching : patch, poke, patch_list, patch_undo
 *   4. Diagnostics & File Integrity   : log (dmesg), log_clear, log_file, sha256, status
 * ============================================================================ */

#include <stdint.h>
#include "s5_plugin_abi.h"
#include "generated/s5_redlines.h"
#include "generated/s5_fw_api.h"
#include "s5_devkit_abi.h"
#include "s5_memmap.h"
#include "s5_ssh_proto.h"

#define SSH_PATCH_MAX_RECORDS 32u
#define SSH_PATCH_MAX_BYTES   64u
#define SSH_MEM_READ_MAX      4096u
#define SSH_MEM_DUMP_MAX      (1024u * 1024u) /* 1 MiB */

/* Warm-reboot-persistent ring log header @ S5_PERSIST_LOG_ADDR (0x07202040) */
#define SSH_RING_LOG_MAGIC    0x474C3553u /* "S5LG" */
#define SSH_RING_LOG_CAP      4096u

typedef struct {
    uint32_t magic;
    uint32_t head;
    uint32_t capacity;
    uint32_t seq;
} SshRingLogHdr;

typedef struct {
    uint8_t  active;
    uint8_t  is_code;
    uint8_t  len;
    uint8_t  pad;
    uint32_t id;
    uint32_t addr;
    uint8_t  orig[SSH_PATCH_MAX_BYTES];
    uint8_t  patched[SSH_PATCH_MAX_BYTES];
} SshPatchRec;

typedef struct {
    SshPatchRec items[SSH_PATCH_MAX_RECORDS];
} SshPatchesBox;

typedef struct {
    char buf[1024];
} SshCmdOutBox;

static SshPatchesBox *s_ssh_patches_box   = 0;
static uint32_t       s_ssh_next_patch_id = 1u;
static SshCmdOutBox  *s_cmd_out_box       = 0;

#define s_ssh_patches (s_ssh_patches_box->items)
#define s_cmd_out     (s_cmd_out_box->buf)

/* ========================= TINY PARSING & FORMAT HELPERS ================= */

static const char *cmd_skip_ws(const char *p) {
    while (p && (*p == ' ' || *p == '\t')) p++;
    return p;
}

static int cmd_next_tok(const char **pp, char *dst, uint32_t cap) {
    const char *p = cmd_skip_ws(*pp);
    if (!p || !*p || *p == '\r' || *p == '\n') {
        if (cap > 0u) dst[0] = '\0';
        *pp = p;
        return 0;
    }
    uint32_t n = 0u;
    int overflow = 0;
    while (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') {
        if (n + 1u < cap) dst[n++] = *p;
        else overflow = 1;
        p++;
    }
    if (cap > 0u) dst[n] = '\0';
    *pp = p;
    return overflow ? 0 : 1;
}

static int cmd_streq(const char *a, const char *b) {
    while (*a && *b) {
        if (*a++ != *b++) return 0;
    }
    return (*a == '\0' && *b == '\0');
}

static int cmd_hex_nib(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int cmd_parse_u32(const char *s, uint32_t *out) {
    if (!s || !*s) return 0;
    uint32_t base = 10u;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        base = 16u;
        s += 2;
        if (!*s) return 0;
    }
    uint32_t v = 0u;
    while (*s) {
        int d = (base == 16u) ? cmd_hex_nib(*s) : ((*s >= '0' && *s <= '9') ? (*s - '0') : -1);
        if (d < 0) return 0;
        if (v > (0xFFFFFFFFu - (uint32_t)d) / base) return 0;
        v = v * base + (uint32_t)d;
        s++;
    }
    *out = v;
    return 1;
}

static int cmd_parse_hex_bytes(const char *s, uint8_t *out, uint32_t max_len, uint32_t *out_len) {
    uint32_t n = 0u;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) s += 2;
    while (*s) {
        if (*s == ':' || *s == '-' || *s == '_') { s++; continue; }
        int hi = cmd_hex_nib(s[0]);
        int lo = s[1] ? cmd_hex_nib(s[1]) : -1;
        if (hi < 0 || lo < 0 || n >= max_len) return 0;
        out[n++] = (uint8_t)((hi << 4) | lo);
        s += 2;
    }
    *out_len = n;
    return (n > 0u);
}

static void sb_str(char *buf, uint32_t *pos, uint32_t cap, const char *s) {
    while (s && *s && *pos + 1u < cap) buf[(*pos)++] = *s++;
    if (cap > 0u) buf[*pos] = '\0';
}

static void sb_ch(char *buf, uint32_t *pos, uint32_t cap, char c) {
    if (*pos + 1u < cap) { buf[(*pos)++] = c; buf[*pos] = '\0'; }
}

static void sb_u32(char *buf, uint32_t *pos, uint32_t cap, uint32_t v) {
    char tmp[12];
    uint32_t n = ssh_fmt_u32(tmp, v);
    for (uint32_t i = 0u; i < n && *pos + 1u < cap; ++i) buf[(*pos)++] = tmp[i];
    if (cap > 0u) buf[*pos] = '\0';
}

#ifndef S5_HOST_TEST
static void sb_u32_pad2(char *buf, uint32_t *pos, uint32_t cap, uint32_t v) {
    if (v < 10u) sb_ch(buf, pos, cap, '0');
    sb_u32(buf, pos, cap, v);
}
#endif

static void sb_hex2(char *buf, uint32_t *pos, uint32_t cap, uint8_t v) {
    static const char H[] = "0123456789ABCDEF";
    sb_ch(buf, pos, cap, H[(v >> 4) & 0xFu]);
    sb_ch(buf, pos, cap, H[v & 0xFu]);
}

static void sb_hex8(char *buf, uint32_t *pos, uint32_t cap, uint32_t v) {
    char tmp[8];
    ssh_fmt_hex8(tmp, v);
    for (uint32_t i = 0u; i < 8u && *pos + 1u < cap; ++i) buf[(*pos)++] = tmp[i];
    if (cap > 0u) buf[*pos] = '\0';
}

static void sb_ipv4(char *buf, uint32_t *pos, uint32_t cap, uint32_t ip_be) {
    sb_u32(buf, pos, cap, ip_be & 0xFFu); sb_ch(buf, pos, cap, '.');
    sb_u32(buf, pos, cap, (ip_be >> 8) & 0xFFu); sb_ch(buf, pos, cap, '.');
    sb_u32(buf, pos, cap, (ip_be >> 16) & 0xFFu); sb_ch(buf, pos, cap, '.');
    sb_u32(buf, pos, cap, (ip_be >> 24) & 0xFFu);
}

/* ========================= ADDRESS SAFETY FIREWALL ======================= */

static int cmd_ranges_overlap(uint32_t a_lo, uint32_t a_hi, uint32_t b_lo, uint32_t b_hi) {
    return (a_lo < b_hi && a_hi > b_lo);
}

/* Strict readable RAM + low-power SRAM whitelist (blocks MMIO side-effects & Data Aborts) */
static int cmd_mem_is_readable(uint32_t addr, uint32_t len) {
    if (len == 0u || addr > 0xFFFFFFFFu - len) return 0;
    uint32_t end = addr + len;
    if (addr >= 0x00001000u && end <= 0x40000000u) return 1; /* Bank 0 Cached DRAM */
    if (addr >= 0x70028000u && end <= 0x7002C000u) return 1; /* 16 KiB Low-Power SRAM */
    if (addr >= 0x80001000u && end <= 0xC0000000u) return 1; /* Bank 0 Uncached High-VA DRAM */
    if (addr >= 0xC0000000u && end <= 0xFFFE0000u) return 1; /* Bank 1 Uncached DRAM */
    return 0;
}

/* Strict writable RTOS DRAM firewall:
 *   - Blocks bootloader/Linux RAM, MMIO/SRAM, live s5_net SHM, Stage-1 BootEnv/RingLog, 20_osdover
 *   - Unconditionally enforces all 49 Safe-Updater / Ch4 hardware redlines (both Low-VA & High-VA!) */
static int cmd_mem_check_writable(uint32_t addr, uint32_t len, const char **out_reason) {
    if (len == 0u || len > SSH_PATCH_MAX_BYTES || addr > 0xFFFFFFFFu - len) {
        *out_reason = "invalid address or length";
        return 0;
    }
    uint32_t end = addr + len;
    int in_low  = (addr >= 0x06280000u && end <= 0x20000000u);
    int in_high = (addr >= 0x86280000u && end <= 0x88000000u);
    if (!in_low && !in_high) {
        *out_reason = "address outside writable RTOS DRAM (0x06280000..0x1FFFFFFF / 0x86280000..0x87FFFFFF)";
        return 0;
    }
    /* Normalize High-VA Bank-0 alias (0x86.. -> 0x06..) so redlines cannot be bypassed via alias */
    uint32_t low_addr = in_high ? (addr - 0x80000000u) : addr;
    uint32_t low_end  = low_addr + len;

    if (s5_addr_is_protected(low_addr, len)) {
        *out_reason = "blocked by Safe-Updater / Ch4 hardware redline firewall";
        return 0;
    }
    if (cmd_ranges_overlap(low_addr, low_end, S5_MM_PROG_CAVE_LO, S5_MM_PROG_CAVE_HI)) {
        *out_reason = "blocked: Luminol Core & plugin arena (0x070DD000..0x07266FFF)";
        return 0;
    }
    if (cmd_ranges_overlap(low_addr, low_end, S5_BOOT_ENV_ADDR, S5_BOOT_ENV_ADDR + 0x4000u)) {
        *out_reason = "blocked: Stage-1 BootEnv / spinlock region (0x070FC000..0x070FFFFF)";
        return 0;
    }
    if (cmd_ranges_overlap(low_addr, low_end, S5_BOOT_GUARD_ADDR, S5_BOOT_GUARD_ADDR + 0x2000u)) {
        *out_reason = "blocked: BootGuard / persistent ring log (0x07202000..0x07203FFF)";
        return 0;
    }
    if (cmd_ranges_overlap(low_addr, low_end, S5_MM_PB3_CAVE_LO, S5_MM_PB3_CAVE_HI)) {
        *out_reason = "blocked: Luminol PB3 trampolines / CPU3 loader / s5_net shared-memory / PB3 heap (0x079F7900..0x07EE6FFF)";
        return 0;
    }
    if (cmd_ranges_overlap(low_addr, low_end, 0x0F000000u, 0x0FA00000u)) {
        *out_reason = "blocked: 20_osdover read-only font/OSD map (0x0F000000..0x0FA00000)";
        return 0;
    }
    return 1;
}

static int cmd_addr_is_executable(uint32_t addr, uint32_t len) {
    uint32_t low = (addr >= 0x80000000u && addr < 0xC0000000u) ? (addr - 0x80000000u) : addr;
    uint32_t end = low + len;
    return cmd_ranges_overlap(low, end, 0x06280000u, 0x07EE7000u) ||
           cmd_ranges_overlap(low, end, 0x07F07000u, 0x07FE7000u);
}

static void cmd_write_with_cache(const S5CoreApi *api, uint32_t addr, const uint8_t *data,
                                 uint32_t len, int is_code) {
    int is_high = (addr >= 0x80000000u && addr < 0xC0000000u);
    uint32_t low = is_high ? (addr - 0x80000000u) : addr;
    if (is_high) {
        /* Clean+invalidate cached Low-VA alias BEFORE uncached High-VA write so no dirty
         * Low-VA cache line can later evict over our High-VA write! */
        api->dcache_clean_inv(low, len);
    }
    if (is_code && len == 2u && (addr & 1u) == 0u) {
        uint16_t hw = (uint16_t)data[0] | ((uint16_t)data[1] << 8);
        *(volatile uint16_t *)(uintptr_t)addr = hw;
    } else if (is_code && len == 4u && (addr & 3u) == 0u) {
        uint32_t w = (uint32_t)data[0] | ((uint32_t)data[1] << 8) |
                     ((uint32_t)data[2] << 16) | ((uint32_t)data[3] << 24);
        *(volatile uint32_t *)(uintptr_t)addr = w;
    } else if (is_code && len == 4u && (addr & 1u) == 0u) {
        uint16_t lo = (uint16_t)data[0] | ((uint16_t)data[1] << 8);
        uint16_t hi = (uint16_t)data[2] | ((uint16_t)data[3] << 8);
#ifndef S5_HOST_TEST
        uint32_t cpsr = 0u;
        __asm__ volatile("mrs %0, cpsr\n\tcpsid i" : "=r"(cpsr) :: "memory");
        *(volatile uint16_t *)(uintptr_t)addr = lo;
        *(volatile uint16_t *)(uintptr_t)(addr + 2u) = hi;
        __asm__ volatile("dsb sy\n\tmsr cpsr_c, %0" :: "r"(cpsr) : "memory");
#else
        *(volatile uint16_t *)(uintptr_t)addr = lo;
        *(volatile uint16_t *)(uintptr_t)(addr + 2u) = hi;
#endif
    } else {
        volatile uint8_t *dst = (volatile uint8_t *)(uintptr_t)addr;
        for (uint32_t i = 0u; i < len; ++i) dst[i] = data[i];
    }
#ifndef S5_HOST_TEST
    __asm__ volatile("dsb sy" ::: "memory");
#endif
    if (!is_high) {
        api->dcache_clean(addr, len);
    } else {
        /* Evict any speculative/concurrent Low-VA L1/L2 cache line after High-VA store */
        api->dcache_clean_inv(low, len);
    }
    if (is_code) {
        api->icache_sync_smp(addr, len);
    }
}

/* ========================= INDIVIDUAL COMMAND HANDLERS =================== */

static void cmd_finish(SshServer *srv, int from_shell, uint32_t rc) {
    if (!from_shell) ssh_finish_channel(srv, rc);
}

__attribute__((noinline))
static void cmd_handle_help(SshServer *srv, int from_shell) {
    ssh_send_chan_str(srv,
        "LumiMod DC-S5 Direct Wire v2.0 Commands (Zero-Crypto Fast Debug):\n"
        " [System & Files (strict FAT32 8.3)]\n"
        "  status                       - Wire, DevKit, Wi-Fi & s5_net ring stats\n"
        "  reboot                       - Safe KV flush + cold hardware reboot\n"
        "  get_file <A:\\FILE.EXT>       - Stream SD file bytes to stdout\n"
        "  send_file <A:\\FILE.EXT>      - Write stdin stream to SD file\n"
        "  rm <A:\\FILE.EXT>             - Delete SD file (strict FAT32 8.3)\n"
        "  stat <A:\\PATH>               - Check file/dir existence & 64-bit size\n"
        "  crc32 <A:\\FILE.EXT>          - Compute IEEE CRC32 & size of SD file\n"
        " [Camera Telemetry & Controls]\n"
        "  cam_info                     - FW ver, RTC, PhotoStyle, LUT, Freq, Dial ADC\n"
        "  cam_set <param> <val>        - Set photo_style|lut_slot|va_lcd|va_hdmi|sys_freq\n"
        "  toast <msg>                  - Display golden toast banner on camera LCD\n"
        "  ui <open|close|status>       - Inspect or toggle Luminol Control Center UI\n"
        "  bench <on|off|status>        - Start/stop Wi-Fi throughput benchmark server (:2224)\n"
        "  beep [0..27]                 - Play native camera sound ID (default 1)\n"
        "  kv_flush                     - Flush DevKit A/B KV store to SD card\n"
        " [Memory Inspection & Firewall-Guarded Live Patching]\n"
        "  mem_read <addr> [len]        - Hex+ASCII dump (1..4096 B, alias: hexdump)\n"
        "  peek <addr> [8|16|32]        - Read single 8/16/32-bit value\n"
        "  mem_dump <addr> <len>        - Stream raw memory (1..1MiB) to stdout (exec)\n"
        "  patch <addr> <hex> [--code]  - Patch RTOS RAM (68-redline guarded + undo)\n"
        "  poke <addr> <8|16|32> <v>    - Write LE integer (same guard + undo)\n"
        "  patch_list                   - List active SSH memory patches\n"
        "  patch_undo <id|all>          - Restore original bytes for patch #id or all\n"
        " [Logs (gated by Global Settings -> Debug Log)]\n"
        "  log [tail_bytes]             - Dump 4KB persistent DevKit ring log (alias: dmesg)\n"
        "  log_clear                    - Clear persistent DevKit ring log\n"
        "  log_file [dk]                - View unified A:\\/B:\\ S5_DK.LOG\n"
        " [Fast Remote Debug (Zero-Recompile)]\n"
        "  trace_add <0xADDR> [bl|inline] [bt=0..8] [dump=r0:24,r1:24] - Hook+BT+mem\n"
        "  trace_list / trace_read [--clear] / trace_del <id|all>\n"
        "  hwwp_add <0xADDR> [1|2|4] [w|r|rw] - 3-core SMP CP14 hardware watchpoint\n"
        "  hwwp_status / hwwp_read [--clear|--rearm] / hwwp_del\n"
        "  mem_find <0xADDR> <len> <hex|str:TXT> - On-camera scanner (up to 4 MiB)\n"
        "  mem_snap <0xADDR> [len] / mem_diff [--update] - 16KB Cheat-Engine RAM diff\n"
        "  watch_add <0xADDR> [8|16|32] / watch_list / watch_read / watch_del <id|all>\n"
        "  call <0xTHUMB> [r0..r3]      - Live firmware Thumb-2 RPC\n"
        "  udp_echo <port|off|status>   - Live UDP echo server (RTT/MTU/KCP test)\n"
        "  bootguard [status|reset] / mem_map - BootGuard & DC-S5 address cheat sheet\n"
        " [Zero-Reboot Hot-Run & Live Modules]\n"
        "  c3_sh <cmd>                  - Run /bin/bash -c on CPU3 Linux (alias: c3)\n"
        "  mod_list                     - List loaded RTOS plugins & RWX arena usage\n"
        "  mod_unload <name>            - Hot-unload RTOS plugin\n"
        "  mod_reload <name>            - Hot-reload RTOS plugin from A:\\MODS\\\n"
        "  mod_push <name>              - Stream .s5p on stdin & hot-load in RAM\n"
        "  hotrun [arg]                 - Run one-shot S5P3 snippet in RAM (0 SD write)\n"
        " [Bluetooth (MT6630 Direct HCI & Discovery)]\n"
        "  bt_on [wmt] / bt_off / bt_status - Power on/off /dev/stpbt & inspect BD_ADDR\n"
        "  bt_scan <start|stop|list|clear> [ble|classic|dual] - BLE/Classic discovery\n"
        "  bt_adv <start [name]|stop>   - Broadcast custom BLE advertising packet\n"
        "  bt_hci <hex> / bt_hci_log    - Send raw HCI H4 cmd & view raw HCI events\n", 0);
    cmd_finish(srv, from_shell, 0u);
}

__attribute__((noinline))
static void cmd_handle_status(const S5CoreApi *api, SshServer *srv, int from_shell) {
    S5NetStatus ns;
    (void)api->net_get_status(&ns);
    uint32_t tick_ms = api->tick_ms ? api->tick_ms() : 0u;
#ifdef S5_HOST_TEST
    static const S5BootstrapEnv s_mock_env = { 0 };
    static const S5BootGuard    s_mock_bg  = { 0 };
    static const S5NetShmHdr    s_mock_shm = { 0 };
    const volatile S5BootstrapEnv *env = &s_mock_env;
    const volatile S5BootGuard    *bg  = &s_mock_bg;
    const volatile S5NetShmHdr    *shm = &s_mock_shm;
#else
    const volatile S5BootstrapEnv *env = (const volatile S5BootstrapEnv *)(uintptr_t)S5_BOOT_ENV_ADDR;
    const volatile S5BootGuard    *bg  = (const volatile S5BootGuard *)(uintptr_t)S5_BOOT_GUARD_ADDR;
    const volatile S5NetShmHdr    *shm = (const volatile S5NetShmHdr *)(uintptr_t)S5_NET_SHM_PHYS_ADDR;
#endif

    uint32_t active_patches = 0u;
    for (uint32_t i = 0u; i < SSH_PATCH_MAX_RECORDS; ++i)
        if (s_ssh_patches[i].active) active_patches++;

    uint32_t p = 0u;
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "LumiMod S5 Wire v2.0 sessions=");
    sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), srv->total_sessions);
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " cmds=");
    sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), srv->cmd_count);
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " patches=");
    sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), active_patches);
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "\ndevkit: uptime_ms=");
    sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), tick_ms);
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " hooks=");
    sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), api->hook_active_count());
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " ui_open=");
    sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), (uint32_t)(api->ui_is_open() != 0));
    if (env->magic == S5_DK_ENV_MAGIC) {
        sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " drv=");
        sb_ch(s_cmd_out, &p, sizeof(s_cmd_out), env->drive_idx ? 'B' : 'A');
    }
    if (bg->magic == S5_BOOT_GUARD_MAGIC) {
        sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " boots=");
        sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), bg->total_boots);
    }
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "\ns5_net: ready=");
    sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), ns.linux_ready);
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " wifi=");
    sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), ns.wifi_up);
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " if=");
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), ns.if_name[0] ? ns.if_name : "-");
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " ip=");
    sb_ipv4(s_cmd_out, &p, sizeof(s_cmd_out), ns.ipv4_be);
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " tx=");
    sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), ns.tx_bytes);
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "B rx=");
    sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), ns.rx_bytes);
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "B drops(r/l)=");
    if (ns.enabled && shm->magic == S5_NET_SHM_MAGIC) {
        sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), shm->rtos_drops);
        sb_ch(s_cmd_out, &p, sizeof(s_cmd_out), '/');
        sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), shm->linux_drops);
        sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " zc(t/r)=");
        sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), shm->zc_tx_pkts);
        sb_ch(s_cmd_out, &p, sizeof(s_cmd_out), '/');
        sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), shm->zc_rx_pkts);
    } else {
        sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "0/0");
    }
    sb_ch(s_cmd_out, &p, sizeof(s_cmd_out), '\n');
    ssh_send_chan_str(srv, s_cmd_out, 0);
    cmd_finish(srv, from_shell, 0u);
}

#ifndef S5_HOST_TEST
/* Binary-verified DC-S5 V2.90 PhotoStyle ID table (0x0708B90C, 28 entries) */
static const char *cmd_photo_style_name(uint8_t ps) {
    switch (ps) {
        case 0:  return "Standard";
        case 1:  return "Vivid";
        case 2:  return "Natural";
        case 3:  return "Monochrome";
        case 4:  return "L.Monochrome";
        case 5:  return "Scenery";
        case 6:  return "Portrait";
        case 9:  return "Like709";
        case 10: return "V-Log";
        case 11: return "V-Log L";
        case 12: return "Like2100(HLG)";
        case 13: return "L.Monochrome D";
        case 14: return "Flat";
        case 15: return "Cinelike D2";
        case 16: return "Cinelike V2";
        case 17: return "HLG Photo(Std)";
        case 23: return "HLG Photo(Mono)";
        case 28: return "L.ClassicNeo";
        case 29: return "L.Monochrome S";
        case 30: return "My Photo Style 1";
        case 31: return "My Photo Style 2";
        case 32: return "My Photo Style 3";
        case 33: return "My Photo Style 4";
        case 34: return "My Photo Style 5";
        case 35: return "My Photo Style 6";
        case 36: return "My Photo Style 7";
        case 37: return "My Photo Style 8";
        case 38: return "My Photo Style 9";
        case 39: return "My Photo Style 10";
        default: return "Other";
    }
}
#endif

__attribute__((noinline))
static void cmd_handle_cam_info(const S5CoreApi *api, SshServer *srv, int from_shell) {
    (void)api;
#ifdef S5_HOST_TEST
    ssh_send_chan_str(srv, "model       : Panasonic Lumix DC-S5 (host-mock)\n", 0);
    cmd_finish(srv, from_shell, 0u);
    return;
#else
    uint16_t fw_bcd  = *(const volatile uint16_t *)(uintptr_t)0x063B0000u;
    uint32_t tick_ms = *(const volatile uint32_t *)(uintptr_t)0x08AB6394u;
    const volatile uint8_t *rtc = (const volatile uint8_t *)(uintptr_t)0x08AA047Au;
    uint16_t rtc_y = (uint16_t)rtc[0] | ((uint16_t)rtc[1] << 8);
    uint8_t  rtc_mo = rtc[2], rtc_d = rtc[3], rtc_h = rtc[4], rtc_mi = rtc[5], rtc_s = rtc[6];

    uint8_t  ps      = S5_VAR_PHOTO_STYLE;
    uint8_t  lut_sl  = S5_VAR_LUT_SLOT;
    uint8_t  va_lcd  = S5_VAR_VA_LCD_EN;
    uint8_t  va_hdmi = S5_VAR_VA_HDMI_EN;
    uint16_t dial    = S5_VAR_DRIVE_DIAL_ADC;
    uint8_t  sys_frq = *(const volatile uint8_t *)(uintptr_t)0x08CC59ECu;
    uint8_t  upd_st  = *(const volatile uint8_t *)(uintptr_t)0x08A749BEu;
    uint32_t lang_id = *(const volatile uint32_t *)(uintptr_t)0x0B1C3D68u;
    uint16_t batt_adc = S5_VAR_BATT_MV10; /* Raw 10-bit SAR ADC (0..1023) @ 0x062A9200 */
    uint16_t grip_adc = *(const volatile uint16_t *)(uintptr_t)0x062A922Cu;
    uint16_t ac_adc   = *(const volatile uint16_t *)(uintptr_t)0x062A9218u;
    uint32_t shutter = S5_VAR_SHUTTER_COUNT;
    uint8_t  lens_ff = S5_VAR_LENS_FORCE_FLASH;
    uint8_t  hi_cap  = S5_VAR_HIGH_CAP_FLAG;
    uint32_t sd_sec  = *(const volatile uint32_t *)(uintptr_t)(0x08AF57C8u + 0x08u);
    uint32_t sd_spd  = *(const volatile uint32_t *)(uintptr_t)(0x08AF57C8u + 0xE8u);

    const char *frq_s = (sys_frq == 0u) ? "59.94Hz(NTSC)" :
                        (sys_frq == 1u) ? "50.00Hz(PAL)"  :
                        (sys_frq == 2u) ? "24.00Hz(CIN)"  : "Unknown";
    const char *dial_s = (dial <= 0x38u) ? "SelfTimer" :
                         (dial < 240u)   ? "TimeLapse" :
                         (dial < 405u)   ? "BurstII"   :
                         (dial < 580u)   ? "BurstI"    : "Single";

    uint32_t p = 0u;
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "model       : Panasonic Lumix DC-S5 (MC801)\nfw_bcd      : 0x");
    sb_hex2(s_cmd_out, &p, sizeof(s_cmd_out), (uint8_t)(fw_bcd >> 8));
    sb_hex2(s_cmd_out, &p, sizeof(s_cmd_out), (uint8_t)(fw_bcd & 0xFFu));
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "\nuptime_ms   : ");
    sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), tick_ms);
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "\nrtc         : ");
    sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), rtc_y); sb_ch(s_cmd_out, &p, sizeof(s_cmd_out), '-');
    sb_u32_pad2(s_cmd_out, &p, sizeof(s_cmd_out), rtc_mo); sb_ch(s_cmd_out, &p, sizeof(s_cmd_out), '-');
    sb_u32_pad2(s_cmd_out, &p, sizeof(s_cmd_out), rtc_d); sb_ch(s_cmd_out, &p, sizeof(s_cmd_out), ' ');
    sb_u32_pad2(s_cmd_out, &p, sizeof(s_cmd_out), rtc_h); sb_ch(s_cmd_out, &p, sizeof(s_cmd_out), ':');
    sb_u32_pad2(s_cmd_out, &p, sizeof(s_cmd_out), rtc_mi); sb_ch(s_cmd_out, &p, sizeof(s_cmd_out), ':');
    sb_u32_pad2(s_cmd_out, &p, sizeof(s_cmd_out), rtc_s);

    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "\nphoto_style : ");
    sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), ps);
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " (");
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), cmd_photo_style_name(ps));
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), ")\nlut_assist  : slot=");
    sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), lut_sl);
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " lcd=");
    sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), va_lcd);
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " hdmi=");
    sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), va_hdmi);

    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "\nsys_freq    : ");
    sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), sys_frq);
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " (");
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), frq_s);
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), ")\ndrive_dial  : adc=");
    sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), dial);
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " (");
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), dial_s);
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), ")\nlang_id     : ");
    sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), lang_id);
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "\nupd_menu_st : ");
    sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), upd_st);
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), (upd_st == 4u) ? " (enabled)" :
                                             (upd_st == 2u) ? " (grayed)" : " (other)");
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "\nbattery_adc : ");
    sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), (uint32_t)batt_adc);
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " (grip=");
    sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), (uint32_t)grip_adc);
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " ac=");
    sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), (uint32_t)ac_adc);
    sb_ch(s_cmd_out, &p, sizeof(s_cmd_out), ')');
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "\nshutter_cnt : ");
    sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), shutter);
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "\nflags       : lens_ff=");
    sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), lens_ff);
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " high_cap=");
    sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), hi_cap);
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "\nsd_card0    : sectors=");
    sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), sd_sec);
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " speed_mode=0x");
    sb_hex8(s_cmd_out, &p, sizeof(s_cmd_out), sd_spd);
    sb_ch(s_cmd_out, &p, sizeof(s_cmd_out), '\n');
    ssh_send_chan_str(srv, s_cmd_out, 0);
    cmd_finish(srv, from_shell, 0u);
#endif
}

__attribute__((noinline))
static void cmd_handle_rm(const S5CoreApi *api, SshServer *srv, const char *arg, int from_shell) {
    char path[64];
    const char *ap = arg;
    if (!cmd_next_tok(&ap, path, sizeof(path))) {
        ssh_send_chan_str(srv, "ERR usage: rm <A:\\FILE.EXT>\n", 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }
    if (!api->file_unlink) {
        ssh_send_chan_str(srv, "ERR Core FS v2 unlink unavailable\n", 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }
    int rc = api->file_unlink(path);
    if (rc != 0) {
        ssh_send_chan_str(srv, "ERR unlink failed (check 8.3 path & card)\n", 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }
    uint32_t p = 0u;
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "OK removed ");
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), path);
    sb_ch(s_cmd_out, &p, sizeof(s_cmd_out), '\n');
    ssh_send_chan_str(srv, s_cmd_out, 0);
    cmd_finish(srv, from_shell, 0u);
}

__attribute__((noinline))
static void cmd_handle_stat(const S5CoreApi *api, SshServer *srv, const char *arg, int from_shell) {
    char path[64];
    const char *ap = arg;
    if (!cmd_next_tok(&ap, path, sizeof(path))) {
        ssh_send_chan_str(srv, "ERR usage: stat <A:\\PATH>\n", 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }
    int is_file = (api->file_exists && api->file_exists(path)) ? 1 : 0;
    int is_dir  = (!is_file && api->dir_exists && api->dir_exists(path)) ? 1 : 0;
    uint32_t p = 0u;
    if (!is_file && !is_dir) {
        ssh_send_chan_str(srv, "ERR not found\n", 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), is_file ? "type=file" : "type=dir");
    if (is_file && api->file_open && api->file_close && api->file_size64) {
        uint32_t fd = 0u;
        uint64_t sz64 = 0u;
        if (api->file_open(path, S5_FOPEN_READ, &fd) == 0) {
            if (api->file_size64(fd, &sz64) == 0) {
                sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " size_hi=0x");
                sb_hex8(s_cmd_out, &p, sizeof(s_cmd_out), (uint32_t)(sz64 >> 32));
                sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " size_lo=");
                sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), (uint32_t)sz64);
            }
            api->file_close(fd);
        }
    }
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " path=");
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), path);
    sb_ch(s_cmd_out, &p, sizeof(s_cmd_out), '\n');
    ssh_send_chan_str(srv, s_cmd_out, 0);
    cmd_finish(srv, from_shell, 0u);
}

__attribute__((noinline))
static void cmd_handle_cam_set(const S5CoreApi *api, SshServer *srv, const char *arg, int from_shell) {
    char key[24], val_s[24];
    const char *ap = arg;
    uint32_t val = 0u;
    if (!cmd_next_tok(&ap, key, sizeof(key)) || !cmd_next_tok(&ap, val_s, sizeof(val_s)) ||
        !cmd_parse_u32(val_s, &val)) {
        ssh_send_chan_str(srv, "ERR usage: cam_set <photo_style|lut_slot|va_lcd|va_hdmi|sys_freq> <val>\n", 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }

    uint32_t addr = 0u, max_v = 0u;
    if (cmd_streq(key, "photo_style"))   { addr = 0x08CC1864u; max_v = 255u; }
    else if (cmd_streq(key, "lut_slot")) { addr = 0x08CC576Au; max_v = 4u; }
    else if (cmd_streq(key, "va_lcd"))   { addr = 0x08CC576Bu; max_v = 1u; }
    else if (cmd_streq(key, "va_hdmi"))  { addr = 0x08CC576Cu; max_v = 1u; }
    else if (cmd_streq(key, "sys_freq")) { addr = 0x08CC59ECu; max_v = 2u; }
    else {
        ssh_send_chan_str(srv, "ERR unknown param (use: photo_style, lut_slot, va_lcd, va_hdmi, sys_freq)\n", 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }
    if (val > max_v) {
        ssh_send_chan_str(srv, "ERR value out of safe range\n", 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }

#ifdef S5_HOST_TEST
    uint8_t old_v = 0u;
    (void)api;
#else
    volatile uint8_t *ptr = (volatile uint8_t *)(uintptr_t)addr;
    uint8_t old_v = *ptr;
    *ptr = (uint8_t)val;
    api->dcache_clean(addr, 1u);
    if (cmd_streq(key, "photo_style") && api->fw_commit_ui)
        api->fw_commit_ui();
#endif

    uint32_t p = 0u;
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "OK ");
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), key);
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " @ 0x");
    sb_hex8(s_cmd_out, &p, sizeof(s_cmd_out), addr);
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), ": ");
    sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), old_v);
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " -> ");
    sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), val);
    sb_ch(s_cmd_out, &p, sizeof(s_cmd_out), '\n');
    ssh_send_chan_str(srv, s_cmd_out, 0);
    cmd_finish(srv, from_shell, 0u);
}

__attribute__((noinline))
static void cmd_handle_mem_read(SshServer *srv, const char *arg, int from_shell) {
    char t_addr[24], t_len[24];
    const char *ap = arg;
    uint32_t addr = 0u, len = 64u;
    if (!cmd_next_tok(&ap, t_addr, sizeof(t_addr)) || !cmd_parse_u32(t_addr, &addr)) {
        ssh_send_chan_str(srv, "ERR usage: mem_read <0xADDR> [len 1..4096]\n", 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }
    if (cmd_next_tok(&ap, t_len, sizeof(t_len))) {
        if (!cmd_parse_u32(t_len, &len) || len == 0u || len > SSH_MEM_READ_MAX) {
            ssh_send_chan_str(srv, "ERR len must be 1..4096\n", 1);
            cmd_finish(srv, from_shell, 1u);
            return;
        }
    }
    if (!cmd_mem_is_readable(addr, len)) {
        ssh_send_chan_str(srv, "ERR address blocked (outside safe mapped DRAM / low-power SRAM)\n", 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }

    const volatile uint8_t *src = (const volatile uint8_t *)(uintptr_t)addr;
    uint32_t off = 0u;
    while (off < len) {
        uint32_t p = 0u;
        uint32_t batch_end = off + 128u; /* ~8 lines per packet (~640B) */
        if (batch_end > len) batch_end = len;
        while (off < batch_end) {
            uint32_t row = (batch_end - off > 16u) ? 16u : (batch_end - off);
            sb_hex8(s_cmd_out, &p, sizeof(s_cmd_out), addr + off);
            sb_str(s_cmd_out, &p, sizeof(s_cmd_out), ": ");
            uint8_t row_b[16];
            for (uint32_t i = 0u; i < row; ++i) {
                row_b[i] = src[off + i];
                sb_hex2(s_cmd_out, &p, sizeof(s_cmd_out), row_b[i]);
                sb_ch(s_cmd_out, &p, sizeof(s_cmd_out), ' ');
            }
            for (uint32_t i = row; i < 16u; ++i) sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "   ");
            sb_ch(s_cmd_out, &p, sizeof(s_cmd_out), '|');
            for (uint32_t i = 0u; i < row; ++i) {
                char c = (row_b[i] >= 32u && row_b[i] < 127u) ? (char)row_b[i] : '.';
                sb_ch(s_cmd_out, &p, sizeof(s_cmd_out), c);
            }
            sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "|\n");
            off += row;
        }
        ssh_send_chan_str(srv, s_cmd_out, 0);
    }
    cmd_finish(srv, from_shell, 0u);
}

__attribute__((noinline))
static void cmd_handle_peek(SshServer *srv, const char *arg, int from_shell) {
    char t_addr[24], t_w[12];
    const char *ap = arg;
    uint32_t addr = 0u, width = 32u;
    if (!cmd_next_tok(&ap, t_addr, sizeof(t_addr)) || !cmd_parse_u32(t_addr, &addr)) {
        ssh_send_chan_str(srv, "ERR usage: peek <0xADDR> [8|16|32]\n", 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }
    if (cmd_next_tok(&ap, t_w, sizeof(t_w))) {
        if (!cmd_parse_u32(t_w, &width) || (width != 8u && width != 16u && width != 32u)) {
            ssh_send_chan_str(srv, "ERR width must be 8, 16, or 32\n", 1);
            cmd_finish(srv, from_shell, 1u);
            return;
        }
    }
    uint32_t nbytes = width / 8u;
    if ((addr & (nbytes - 1u)) != 0u) {
        ssh_send_chan_str(srv, "ERR unaligned address for requested width\n", 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }
    if (!cmd_mem_is_readable(addr, nbytes)) {
        ssh_send_chan_str(srv, "ERR address blocked (outside safe mapped DRAM / low-power SRAM)\n", 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }

    uint32_t val = 0u;
    if (width == 8u)       val = *(const volatile uint8_t  *)(uintptr_t)addr;
    else if (width == 16u) val = *(const volatile uint16_t *)(uintptr_t)addr;
    else                   val = *(const volatile uint32_t *)(uintptr_t)addr;

    uint32_t p = 0u;
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "0x");
    sb_hex8(s_cmd_out, &p, sizeof(s_cmd_out), addr);
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " [u");
    sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), width);
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "] = 0x");
    if (width == 8u) {
        sb_hex2(s_cmd_out, &p, sizeof(s_cmd_out), (uint8_t)val);
    } else if (width == 16u) {
        sb_hex2(s_cmd_out, &p, sizeof(s_cmd_out), (uint8_t)(val >> 8));
        sb_hex2(s_cmd_out, &p, sizeof(s_cmd_out), (uint8_t)(val & 0xFFu));
    } else {
        sb_hex8(s_cmd_out, &p, sizeof(s_cmd_out), val);
    }
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " (");
    sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), val);
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), ")\n");
    ssh_send_chan_str(srv, s_cmd_out, 0);
    cmd_finish(srv, from_shell, 0u);
}

__attribute__((noinline))
static void cmd_handle_mem_dump(SshServer *srv, const char *arg, int from_shell) {
    if (from_shell) {
        ssh_send_chan_str(srv, "ERR use non-interactive exec: ssh ... \"mem_dump 0xADDR LEN\" > out.bin\n", 1);
        return;
    }
    char t_addr[24], t_len[24];
    const char *ap = arg;
    uint32_t addr = 0u, len = 0u;
    if (!cmd_next_tok(&ap, t_addr, sizeof(t_addr)) || !cmd_next_tok(&ap, t_len, sizeof(t_len)) ||
        !cmd_parse_u32(t_addr, &addr) || !cmd_parse_u32(t_len, &len) ||
        len == 0u || len > SSH_MEM_DUMP_MAX) {
        ssh_send_chan_str(srv, "ERR usage: mem_dump <0xADDR> <len 1..1048576>\n", 1);
        ssh_finish_channel(srv, 1u);
        return;
    }
    if (!cmd_mem_is_readable(addr, len)) {
        ssh_send_chan_str(srv, "ERR address blocked (outside safe mapped DRAM / low-power SRAM)\n", 1);
        ssh_finish_channel(srv, 1u);
        return;
    }
    ssh_start_mem_stream(srv, (const volatile uint8_t *)(uintptr_t)addr, len);
}

__attribute__((noinline))
static void cmd_apply_patch_bytes(const S5CoreApi *api, SshServer *srv,
                                  uint32_t addr, const uint8_t *bytes, uint32_t len,
                                  int force_code, int from_shell) {
    const char *reason = 0;
    if (!cmd_mem_check_writable(addr, len, &reason)) {
        uint32_t p = 0u;
        sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "ERR patch rejected: ");
        sb_str(s_cmd_out, &p, sizeof(s_cmd_out), reason);
        sb_ch(s_cmd_out, &p, sizeof(s_cmd_out), '\n');
        ssh_send_chan_str(srv, s_cmd_out, 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }

    int slot = -1;
    for (uint32_t i = 0u; i < SSH_PATCH_MAX_RECORDS; ++i) {
        if (!s_ssh_patches[i].active) { slot = (int)i; break; }
    }
    if (slot < 0) {
        ssh_send_chan_str(srv, "ERR patch undo table full (32 max; run patch_undo first)\n", 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }

    int is_code = force_code || cmd_addr_is_executable(addr, len);
    SshPatchRec *rec = &s_ssh_patches[slot];
    rec->active  = 1u;
    rec->is_code = (uint8_t)(is_code ? 1u : 0u);
    rec->len     = (uint8_t)len;
    rec->id      = s_ssh_next_patch_id++;
    rec->addr    = addr;
    const volatile uint8_t *cur = (const volatile uint8_t *)(uintptr_t)addr;
    for (uint32_t i = 0u; i < len; ++i) {
        rec->orig[i]    = cur[i];
        rec->patched[i] = bytes[i];
    }

    cmd_write_with_cache(api, addr, bytes, len, is_code);

    uint32_t p = 0u;
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "OK patch #");
    sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), rec->id);
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " @ 0x");
    sb_hex8(s_cmd_out, &p, sizeof(s_cmd_out), addr);
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " (");
    sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), len);
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), is_code ? "B, D+I-sync): " : "B, D-sync): ");
    for (uint32_t i = 0u; i < len; ++i) sb_hex2(s_cmd_out, &p, sizeof(s_cmd_out), rec->orig[i]);
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " -> ");
    for (uint32_t i = 0u; i < len; ++i) sb_hex2(s_cmd_out, &p, sizeof(s_cmd_out), rec->patched[i]);
    sb_ch(s_cmd_out, &p, sizeof(s_cmd_out), '\n');
    ssh_send_chan_str(srv, s_cmd_out, 0);
    cmd_finish(srv, from_shell, 0u);
}

__attribute__((noinline))
static void cmd_handle_patch(const S5CoreApi *api, SshServer *srv, const char *arg, int from_shell) {
    char t_addr[24], t_hex[200], t_flag[16];
    const char *ap = arg;
    uint32_t addr = 0u, blen = 0u;
    uint8_t bytes[SSH_PATCH_MAX_BYTES];
    if (!cmd_next_tok(&ap, t_addr, sizeof(t_addr)) || !cmd_next_tok(&ap, t_hex, sizeof(t_hex)) ||
        !cmd_parse_u32(t_addr, &addr) ||
        !cmd_parse_hex_bytes(t_hex, bytes, sizeof(bytes), &blen)) {
        ssh_send_chan_str(srv, "ERR usage: patch <0xADDR> <hexbytes (1..64B)> [--code]\n", 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }
    int force_code = 0;
    if (cmd_next_tok(&ap, t_flag, sizeof(t_flag)) && cmd_streq(t_flag, "--code"))
        force_code = 1;
    cmd_apply_patch_bytes(api, srv, addr, bytes, blen, force_code, from_shell);
}

__attribute__((noinline))
static void cmd_handle_poke(const S5CoreApi *api, SshServer *srv, const char *arg, int from_shell) {
    char t_addr[24], t_w[12], t_val[24], t_flag[16];
    const char *ap = arg;
    uint32_t addr = 0u, width = 0u, val = 0u;
    if (!cmd_next_tok(&ap, t_addr, sizeof(t_addr)) ||
        !cmd_next_tok(&ap, t_w, sizeof(t_w)) ||
        !cmd_next_tok(&ap, t_val, sizeof(t_val)) ||
        !cmd_parse_u32(t_addr, &addr) || !cmd_parse_u32(t_w, &width) ||
        !cmd_parse_u32(t_val, &val) ||
        (width != 8u && width != 16u && width != 32u)) {
        ssh_send_chan_str(srv, "ERR usage: poke <0xADDR> <8|16|32> <val> [--code]\n", 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }
    uint32_t nbytes = width / 8u;
    if ((addr & (nbytes - 1u)) != 0u) {
        ssh_send_chan_str(srv, "ERR unaligned address for requested width\n", 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }
    int force_code = 0;
    if (cmd_next_tok(&ap, t_flag, sizeof(t_flag)) && cmd_streq(t_flag, "--code"))
        force_code = 1;
    uint8_t bytes[4];
    bytes[0] = (uint8_t)(val & 0xFFu);
    bytes[1] = (uint8_t)((val >> 8) & 0xFFu);
    bytes[2] = (uint8_t)((val >> 16) & 0xFFu);
    bytes[3] = (uint8_t)((val >> 24) & 0xFFu);
    cmd_apply_patch_bytes(api, srv, addr, bytes, nbytes, force_code, from_shell);
}

__attribute__((noinline))
static void cmd_handle_patch_list(SshServer *srv, int from_shell) {
    uint32_t count = 0u;
    for (uint32_t i = 0u; i < SSH_PATCH_MAX_RECORDS; ++i) {
        const SshPatchRec *r = &s_ssh_patches[i];
        if (!r->active) continue;
        count++;
        uint32_t p = 0u;
        sb_ch(s_cmd_out, &p, sizeof(s_cmd_out), '#');
        sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), r->id);
        sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " 0x");
        sb_hex8(s_cmd_out, &p, sizeof(s_cmd_out), r->addr);
        sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " len=");
        sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), r->len);
        sb_str(s_cmd_out, &p, sizeof(s_cmd_out), r->is_code ? " [code] " : " [data] ");
        for (uint32_t k = 0u; k < r->len; ++k) sb_hex2(s_cmd_out, &p, sizeof(s_cmd_out), r->orig[k]);
        sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " -> ");
        for (uint32_t k = 0u; k < r->len; ++k) sb_hex2(s_cmd_out, &p, sizeof(s_cmd_out), r->patched[k]);
        sb_ch(s_cmd_out, &p, sizeof(s_cmd_out), '\n');
        ssh_send_chan_str(srv, s_cmd_out, 0);
    }
    if (count == 0u) ssh_send_chan_str(srv, "(no active SSH patches)\n", 0);
    cmd_finish(srv, from_shell, 0u);
}

static uint32_t cmd_undo_all_patches(const S5CoreApi *api) {
    uint32_t undone = 0u;
    if (!api || !s_ssh_patches_box) return 0u;
    /* Restore in strictly reverse chronological order (highest id first) */
    for (;;) {
        int best = -1;
        uint32_t best_id = 0u;
        for (uint32_t i = 0u; i < SSH_PATCH_MAX_RECORDS; ++i) {
            if (s_ssh_patches[i].active && s_ssh_patches[i].id >= best_id) {
                best_id = s_ssh_patches[i].id;
                best = (int)i;
            }
        }
        if (best < 0) break;
        SshPatchRec *r = &s_ssh_patches[best];
        cmd_write_with_cache(api, r->addr, r->orig, r->len, r->is_code);
        r->active = 0u;
        undone++;
    }
    return undone;
}

__attribute__((noinline))
static void cmd_handle_patch_undo(const S5CoreApi *api, SshServer *srv, const char *arg, int from_shell) {
    char tok[24];
    const char *ap = arg;
    if (!cmd_next_tok(&ap, tok, sizeof(tok))) {
        ssh_send_chan_str(srv, "ERR usage: patch_undo <id|all>\n", 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }
    uint32_t undone = 0u;
    if (cmd_streq(tok, "all")) {
        undone = cmd_undo_all_patches(api);
    } else {
        uint32_t tid = 0u;
        if (!cmd_parse_u32(tok, &tid)) {
            ssh_send_chan_str(srv, "ERR invalid patch id\n", 1);
            cmd_finish(srv, from_shell, 1u);
            return;
        }
        for (uint32_t i = 0u; i < SSH_PATCH_MAX_RECORDS; ++i) {
            if (s_ssh_patches[i].active && s_ssh_patches[i].id == tid) {
                SshPatchRec *r = &s_ssh_patches[i];
                cmd_write_with_cache(api, r->addr, r->orig, r->len, r->is_code);
                r->active = 0u;
                undone = 1u;
                break;
            }
        }
        if (!undone) {
            ssh_send_chan_str(srv, "ERR patch id not found\n", 1);
            cmd_finish(srv, from_shell, 1u);
            return;
        }
    }
    uint32_t p = 0u;
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "OK restored ");
    sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), undone);
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " patch(es)\n");
    ssh_send_chan_str(srv, s_cmd_out, 0);
    cmd_finish(srv, from_shell, 0u);
}

__attribute__((noinline))
static void cmd_handle_log(const S5CoreApi *api, SshServer *srv, const char *arg, int from_shell) {
    if (!S5_API_LOG_ENABLED(api)) {
        ssh_send_chan_str(srv, "ERR debug log disabled (enable in Global Settings)\n", 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }
    char tok[24];
    const char *ap = arg;
    uint32_t want_tail = SSH_RING_LOG_CAP;
    if (cmd_next_tok(&ap, tok, sizeof(tok))) {
        if (!cmd_parse_u32(tok, &want_tail) || want_tail == 0u) {
            ssh_send_chan_str(srv, "ERR usage: log [tail_bytes]\n", 1);
            cmd_finish(srv, from_shell, 1u);
            return;
        }
        if (want_tail > SSH_RING_LOG_CAP) want_tail = SSH_RING_LOG_CAP;
    }

    uint32_t seq = 0u;
    if (!api || !api->log_read_linear) {
        ssh_send_chan_str(srv, "ERR log_read requires newer S5_DK.BIN (S5SysSvc v5)\n", 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }
    char *lbuf = (api->heap_alloc && want_tail > sizeof(s_cmd_out))
                 ? (char *)api->heap_alloc(want_tail, 16u) : 0;
    char *dst  = lbuf ? lbuf : s_cmd_out;
    uint32_t cap = lbuf ? want_tail : ((want_tail < sizeof(s_cmd_out)) ? want_tail : (uint32_t)sizeof(s_cmd_out));
    uint32_t total = api->log_read_linear(dst, cap, &seq);
    if (total == 0u || seq == 0u) {
        if (lbuf && api && api->heap_free) api->heap_free(lbuf);
        ssh_send_chan_str(srv, "(ring log empty)\n", 0);
        cmd_finish(srv, from_shell, 0u);
        return;
    }
    for (uint32_t i = 0u; i < total; ++i) {
        uint8_t c = (uint8_t)dst[i];
        dst[i] = (c == '\n' || c == '\r' || c == '\t' || (c >= 32u && c < 127u)) ? (char)c : '.';
    }
    (void)ssh_send_chan_data(srv, dst, total, 0);
    if (lbuf && api && api->heap_free) api->heap_free(lbuf);
    cmd_finish(srv, from_shell, 0u);
}

__attribute__((noinline))
static void cmd_handle_log_clear(const S5CoreApi *api, SshServer *srv, int from_shell) {
    if (!S5_API_LOG_ENABLED(api)) {
        ssh_send_chan_str(srv, "ERR debug log disabled (enable in Global Settings)\n", 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }
    if (!api || !api->log_clear) {
        ssh_send_chan_str(srv, "ERR log_clear requires newer S5_DK.BIN (S5SysSvc v5)\n", 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }
    api->log_clear();
    ssh_send_chan_str(srv, "OK ring log cleared\n", 0);
    cmd_finish(srv, from_shell, 0u);
}

__attribute__((noinline))
static void cmd_handle_log_file(const S5CoreApi *api, SshServer *srv, const char *arg, int from_shell) {
    if (!S5_API_LOG_ENABLED(api)) {
        ssh_send_chan_str(srv, "ERR debug log disabled (enable in Global Settings)\n", 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }
    char which[16];
    const char *ap = arg;
    const char *fname = "S5_DK.LOG";
    if (cmd_next_tok(&ap, which, sizeof(which))) {
        if (!cmd_streq(which, "dk")) {
            ssh_send_chan_str(srv, "ERR usage: log_file [dk] (all logs unified in S5_DK.LOG)\n", 1);
            cmd_finish(srv, from_shell, 1u);
            return;
        }
    }
    char path[24];
    uint32_t fd = 0u;
    int opened = 0;
    for (uint32_t d = 0u; d < 2u; ++d) {
        uint32_t p = 0u;
        sb_ch(path, &p, sizeof(path), d ? 'B' : 'A');
        sb_str(path, &p, sizeof(path), ":\\");
        sb_str(path, &p, sizeof(path), fname);
        if (api->file_open(path, 0u, &fd) == 0) { opened = 1; break; }
    }
    if (!opened) {
        ssh_send_chan_str(srv, "ERR log file not found on A:\\ or B:\\\n", 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }
    uint32_t total = 0u;
    while (total < 16384u) {
        uint32_t got = api->file_read(fd, s_cmd_out, 512u);
        if (got == 0u) break;
        (void)ssh_send_chan_data(srv, s_cmd_out, got, 0);
        total += got;
        if (got < 512u) break;
    }
    api->file_close(fd);
    cmd_finish(srv, from_shell, 0u);
}

__attribute__((noinline))
static void cmd_handle_crc32(const S5CoreApi *api, SshServer *srv, const char *arg, int from_shell) {
    char path[96];
    const char *ap = arg;
    if (!cmd_next_tok(&ap, path, sizeof(path))) {
        ssh_send_chan_str(srv, "ERR usage: crc32 <A:\\FILE.EXT>\n", 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }
    if (api->file_validate_83(path) != 0) {
        ssh_send_chan_str(srv, "ERR open failed (check FAT32 8.3 path & SD card)\n", 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }
    uint32_t fd = 0u;
    if (api->file_open(path, S5_FOPEN_READ, &fd) != 0) {
        ssh_send_chan_str(srv, "ERR open failed (check FAT32 8.3 path & SD card)\n", 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }
    uint32_t total = 0u, crc = 0u;
    for (;;) {
        uint32_t got = api->file_read(fd, s_cmd_out, 512u);
        if (got == 0u) break;
        crc = ssh_crc32_update(crc, (const uint8_t *)s_cmd_out, got);
        total += got;
        if (got < 512u) break;
    }
    api->file_close(fd);
    uint32_t p = 0u;
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "crc32=0x");
    sb_hex8(s_cmd_out, &p, sizeof(s_cmd_out), crc);
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "  size=");
    sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), total);
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "  ");
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), path);
    sb_ch(s_cmd_out, &p, sizeof(s_cmd_out), '\n');
    ssh_send_chan_str(srv, s_cmd_out, 0);
    cmd_finish(srv, from_shell, 0u);
}

__attribute__((noinline))
static void cmd_handle_toast(const S5CoreApi *api, SshServer *srv, const char *arg, int from_shell) {
    const char *msg = cmd_skip_ws(arg);
    if (!msg || !*msg) {
        ssh_send_chan_str(srv, "ERR usage: toast <message>\n", 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }
    char clean[64];
    uint32_t n = 0u;
    while (msg[n] && msg[n] != '\r' && msg[n] != '\n' && n + 1u < sizeof(clean)) {
        clean[n] = msg[n];
        n++;
    }
    while (n > 0u && (clean[n - 1u] == ' ' || clean[n - 1u] == '\t')) n--;
    clean[n] = '\0';
    api->ui_toast(clean, 2500u);
    api->ui_invalidate();
    ssh_send_chan_str(srv, "OK toast displayed\n", 0);
    cmd_finish(srv, from_shell, 0u);
}

__attribute__((noinline))
static void cmd_handle_ui(const S5CoreApi *api, SshServer *srv, const char *arg, int from_shell) {
    char sub[16];
    const char *ap = arg;
    if (!cmd_next_tok(&ap, sub, sizeof(sub)) || cmd_streq(sub, "status")) {
        ssh_send_chan_str(srv, api->ui_is_open() ? "ui: open\n" : "ui: closed\n", 0);
        cmd_finish(srv, from_shell, 0u);
        return;
    }
    if (cmd_streq(sub, "open")) {
        api->ui_open(S5_UI_INVALID_HANDLE);
        api->ui_invalidate();
        ssh_send_chan_str(srv, "OK ui opened\n", 0);
        cmd_finish(srv, from_shell, 0u);
    } else if (cmd_streq(sub, "close")) {
        api->ui_close(1);
        api->ui_invalidate();
        ssh_send_chan_str(srv, "OK ui closed\n", 0);
        cmd_finish(srv, from_shell, 0u);
    } else {
        ssh_send_chan_str(srv, "ERR usage: ui <open|close|status>\n", 1);
        cmd_finish(srv, from_shell, 1u);
    }
}

#include "s5_ssh_bench.h"

__attribute__((noinline))
static void cmd_handle_bench(const S5CoreApi *api, SshServer *srv, const char *arg, int from_shell) {
    if (!api) {
        ssh_send_chan_str(srv, "ERR bench unavailable\n", 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }
    char sub[16];
    const char *ap = arg;
    if (!cmd_next_tok(&ap, sub, sizeof(sub)) || cmd_streq(sub, "status")) {
        if (s5_ssh_bench_is_enabled()) {
            ssh_bench_lock(api);
            uint32_t rx_k = s_bench.last_rx_kibs;
            uint32_t tx_k = s_bench.last_tx_kibs;
            ssh_bench_unlock();
            uint32_t p = 0u;
            sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "bench: on (port 2224)");
            if (rx_k > 0u || tx_k > 0u) {
                sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " rx=");
                sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), rx_k);
                sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " tx=");
                sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), tx_k);
                sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " KiB/s");
            }
            sb_ch(s_cmd_out, &p, sizeof(s_cmd_out), '\n');
            ssh_send_chan_str(srv, s_cmd_out, 0);
        } else {
            ssh_send_chan_str(srv, "bench: off\n", 0);
        }
        cmd_finish(srv, from_shell, 0u);
        return;
    }
    if (cmd_streq(sub, "on") || cmd_streq(sub, "1")) {
        int rc = s5_ssh_bench_set_enabled(api, 1);
        if (rc == 0) {
            ssh_send_chan_str(srv, "OK bench enabled (port 2224)\n", 0);
            cmd_finish(srv, from_shell, 0u);
        } else {
            uint32_t p = 0u;
            sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "ERR bench enable failed rc=");
            if (rc < 0) { sb_ch(s_cmd_out, &p, sizeof(s_cmd_out), '-'); rc = -rc; }
            sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), (uint32_t)rc);
            sb_ch(s_cmd_out, &p, sizeof(s_cmd_out), '\n');
            ssh_send_chan_str(srv, s_cmd_out, 1);
            cmd_finish(srv, from_shell, 1u);
        }
    } else if (cmd_streq(sub, "off") || cmd_streq(sub, "0")) {
        (void)s5_ssh_bench_set_enabled(api, 0);
        ssh_send_chan_str(srv, "OK bench disabled\n", 0);
        cmd_finish(srv, from_shell, 0u);
    } else {
        ssh_send_chan_str(srv, "ERR usage: bench <on|off|status>\n", 1);
        cmd_finish(srv, from_shell, 1u);
    }
}

__attribute__((noinline))
static void cmd_handle_beep(SshServer *srv, const char *arg, int from_shell) {
    char tok[16];
    const char *ap = arg;
    uint32_t sid = 1u;
    if (cmd_next_tok(&ap, tok, sizeof(tok))) {
        if (!cmd_parse_u32(tok, &sid) || sid > 27u) {
            ssh_send_chan_str(srv, "ERR usage: beep [0..27]\n", 1);
            cmd_finish(srv, from_shell, 1u);
            return;
        }
    }
#ifndef S5_HOST_TEST
    typedef void (*audio_play_ex_fn)(uint32_t id, uint32_t arg);
    audio_play_ex_fn fn = (audio_play_ex_fn)(uintptr_t)(0x0647994Cu | 1u);
    fn(sid, 0u);
#endif
    uint32_t p = 0u;
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "OK beep id=");
    sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), sid);
    sb_ch(s_cmd_out, &p, sizeof(s_cmd_out), '\n');
    ssh_send_chan_str(srv, s_cmd_out, 0);
    cmd_finish(srv, from_shell, 0u);
}

/* ========================= MAIN EXTENDED DISPATCHER ====================== */

#include "s5_ssh_debug.h"
#include "s5_ssh_hwwp.h"
#include "s5_ssh_bt.h"
#include "s5_ssh_hotrun.h"

__attribute__((noinline))
static int s5_ssh_exec_ext(const S5CoreApi *api, SshServer *srv,
                           const char *verb, const char *arg, int from_shell) {
    if (cmd_streq(verb, "help"))       { cmd_handle_help(srv, from_shell); return 1; }
    if (cmd_streq(verb, "status"))     { cmd_handle_status(api, srv, from_shell); return 1; }
    if (cmd_streq(verb, "cam_info"))   { cmd_handle_cam_info(api, srv, from_shell); return 1; }
    if (cmd_streq(verb, "cam_set"))    { cmd_handle_cam_set(api, srv, arg, from_shell); return 1; }
    if (cmd_streq(verb, "mem_read") || cmd_streq(verb, "hexdump")) {
        cmd_handle_mem_read(srv, arg, from_shell); return 1;
    }
    if (cmd_streq(verb, "peek"))       { cmd_handle_peek(srv, arg, from_shell); return 1; }
    if (cmd_streq(verb, "mem_dump"))   { cmd_handle_mem_dump(srv, arg, from_shell); return 1; }
    if (cmd_streq(verb, "patch"))      { cmd_handle_patch(api, srv, arg, from_shell); return 1; }
    if (cmd_streq(verb, "poke"))       { cmd_handle_poke(api, srv, arg, from_shell); return 1; }
    if (cmd_streq(verb, "patch_list")) { cmd_handle_patch_list(srv, from_shell); return 1; }
    if (cmd_streq(verb, "patch_undo")) { cmd_handle_patch_undo(api, srv, arg, from_shell); return 1; }
    if (cmd_streq(verb, "log") || cmd_streq(verb, "dmesg")) {
        cmd_handle_log(api, srv, arg, from_shell); return 1;
    }
    if (cmd_streq(verb, "log_clear"))  { cmd_handle_log_clear(api, srv, from_shell); return 1; }
    if (cmd_streq(verb, "log_file"))   { cmd_handle_log_file(api, srv, arg, from_shell); return 1; }
    if (cmd_streq(verb, "crc32"))      { cmd_handle_crc32(api, srv, arg, from_shell); return 1; }
    if (cmd_streq(verb, "rm"))         { cmd_handle_rm(api, srv, arg, from_shell); return 1; }
    if (cmd_streq(verb, "stat"))       { cmd_handle_stat(api, srv, arg, from_shell); return 1; }
    if (cmd_streq(verb, "toast"))      { cmd_handle_toast(api, srv, arg, from_shell); return 1; }
    if (cmd_streq(verb, "ui"))         { cmd_handle_ui(api, srv, arg, from_shell); return 1; }
    if (cmd_streq(verb, "bench"))      { cmd_handle_bench(api, srv, arg, from_shell); return 1; }
    if (cmd_streq(verb, "kv_flush"))   {
        int rc = api->kv_flush();
        ssh_send_chan_str(srv, (rc == 0) ? "OK kv flushed\n" : "ERR kv_flush failed\n", rc != 0);
        cmd_finish(srv, from_shell, (rc == 0) ? 0u : 1u);
        return 1;
    }
    if (cmd_streq(verb, "beep"))       { cmd_handle_beep(srv, arg, from_shell); return 1; }
    if (s5_ssh_exec_debug(api, srv, verb, arg, from_shell)) return 1;
    if (s5_ssh_exec_hwwp(api, srv, verb, arg, from_shell)) return 1;
    if (s5_ssh_exec_bt(api, srv, verb, arg, from_shell)) return 1;
    if (s5_ssh_exec_hotrun(api, srv, verb, arg, from_shell)) return 1;
    return 0;
}

#endif /* S5_SSH_CMDS_H */
