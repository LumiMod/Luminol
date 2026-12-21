#ifndef S5_SSH_DEBUG_H
#define S5_SSH_DEBUG_H

/* ============================================================================
 * LumiMod DC-S5 (MC801 V2.9) Remote SSH Fast-Debug Engine (netssh.s5p v1.2)
 *
 * Eliminates the slow "edit -> compile -> pull SD -> reboot -> pull SD log" loop:
 *   1. Dynamic Function Call Tracer   : trace_add / trace_list / trace_read / trace_del
 *      - Uses DevKit's chained hook engine (s_api->hook_bl / hook_inline) with
 *        all 49 Safe-Updater redlines enforced & O(1) atomic instruction restore!
 *      - Captures {tick_ms, r0..r3, lr, ret} across camera operations EVEN BETWEEN
 *        SSH sessions (zero recompile, zero reboot).
 *   2. On-Camera Pattern Scanner      : mem_find <addr> <len> <hex|str:TEXT> (up to 4 MiB)
 *   3. Cheat-Engine RAM Snapshot/Diff : mem_snap <addr> <len> (16 KiB) + mem_diff [--update]
 *   4. Background Memory Watchpoints  : watch_add / watch_list / watch_read / watch_del
 *   5. Live Thumb-2 Firmware RPC      : call <0xADDR> [r0] [r1] [r2] [r3]
 *   6. BootGuard & Address CheatSheet : bootguard [status|reset], mem_map
 * ============================================================================ */

#include <stdint.h>

#define SSH_TRACE_MAX_SLOTS   8u
#define SSH_TRACE_RING_CAP    64u
#define SSH_SNAP_MAX_BYTES    16384u
#define SSH_FIND_MAX_BYTES    (4u * 1024u * 1024u) /* 4 MiB */
#define SSH_FIND_MAX_PAT      32u
#define SSH_FIND_MAX_HITS     32u
#define SSH_WATCH_MAX_SLOTS   8u
#define SSH_WATCH_RING_CAP    64u

typedef uint32_t (*ssh_thumb4_fn)(uint32_t r0, uint32_t r1, uint32_t r2, uint32_t r3);

typedef struct {
    uint8_t  active;
    uint8_t  is_bl;
    uint8_t  pad[2];
    uint32_t id;
    uint32_t addr;
    S5HookId hook_id;
    void    *next_fn;
    uint32_t hits;
} SshTraceSlot;

typedef struct {
    uint32_t seq;
    uint32_t tick_ms;
    uint32_t slot_id;
    uint32_t addr;
    uint32_t r0;
    uint32_t r1;
    uint32_t r2;
    uint32_t r3;
    uint32_t lr;
    uint32_t ret;
} SshTraceEvent;

typedef struct {
    uint8_t  active;
    uint8_t  width; /* 8, 16, or 32 */
    uint8_t  pad[2];
    uint32_t id;
    uint32_t addr;
    uint32_t last_val;
    uint32_t changes;
} SshWatchSlot;

typedef struct {
    uint32_t seq;
    uint32_t tick_ms;
    uint32_t watch_id;
    uint32_t addr;
    uint32_t old_val;
    uint32_t new_val;
} SshWatchEvent;

typedef struct {
    SshTraceEvent items[SSH_TRACE_RING_CAP];
} SshTraceRingBox;

typedef struct {
    SshWatchEvent items[SSH_WATCH_RING_CAP];
} SshWatchRingBox;

static SshTraceSlot     s_trace_slots[SSH_TRACE_MAX_SLOTS];
static SshTraceRingBox *s_trace_ring_box = 0;
static uint32_t         s_trace_seq      = 0u;
static uint32_t         s_trace_next_id  = 1u;
#define s_trace_ring    (s_trace_ring_box->items)

static uint8_t         *s_snap_buf  = 0; /* Lazily allocated via api->heap_alloc(16 KiB, 64) */
static uint32_t         s_snap_addr = 0u;
static uint32_t         s_snap_len  = 0u;

static SshWatchSlot     s_watch_slots[SSH_WATCH_MAX_SLOTS];
static SshWatchRingBox *s_watch_ring_box = 0;
static uint32_t         s_watch_seq      = 0u;
static uint32_t         s_watch_next_id  = 1u;
#define s_watch_ring    (s_watch_ring_box->items)

static int32_t       s_udp_echo_id    = -1;
static uint16_t      s_udp_echo_port  = 0u;
static uint32_t      s_udp_echo_pkts  = 0u;
static uint32_t      s_udp_echo_bytes = 0u;
static const S5CoreApi *s_udp_echo_api = 0;
static volatile uint32_t s_trace_ring_users = 0u;

/* ========================= DYNAMIC HOOK TRAMPOLINES ====================== */

__attribute__((noinline))
static uint32_t ssh_trace_dispatch(uint32_t idx, uint32_t r0, uint32_t r1,
                                   uint32_t r2, uint32_t r3, uint32_t lr) {
    SshTraceSlot *sl = &s_trace_slots[idx];
    ssh_thumb4_fn next = (ssh_thumb4_fn)sl->next_fn;
    uint32_t ret = next ? next(r0, r1, r2, r3) : 0u;

    __sync_fetch_and_add(&sl->hits, 1u);
    __atomic_add_fetch(&s_trace_ring_users, 1u, __ATOMIC_ACQ_REL);
    SshTraceRingBox *rb = __atomic_load_n(&s_trace_ring_box, __ATOMIC_ACQUIRE);
    if (rb) {
        uint32_t seq = __sync_fetch_and_add(&s_trace_seq, 1u);
        SshTraceEvent *ev = &rb->items[seq % SSH_TRACE_RING_CAP];
        ev->seq     = seq + 1u;
#ifdef S5_HOST_TEST
        ev->tick_ms = s5_sys_tick_ms();
#else
        ev->tick_ms = *(const volatile uint32_t *)(uintptr_t)0x08AB6394u;
#endif
        ev->slot_id = sl->id;
        ev->addr    = sl->addr;
        ev->r0      = r0;
        ev->r1      = r1;
        ev->r2      = r2;
        ev->r3      = r3;
        ev->lr      = lr;
        ev->ret     = ret;
    }
    __atomic_sub_fetch(&s_trace_ring_users, 1u, __ATOMIC_RELEASE);
    return ret;
}

#define SSH_DEF_TRACE_TRAMP(IDX) \
    __attribute__((noinline)) \
    static uint32_t ssh_trace_tramp_##IDX(uint32_t r0, uint32_t r1, uint32_t r2, uint32_t r3) { \
        uint32_t lr = (uint32_t)(uintptr_t)__builtin_return_address(0); \
        return ssh_trace_dispatch((IDX), r0, r1, r2, r3, lr); \
    }

SSH_DEF_TRACE_TRAMP(0)
SSH_DEF_TRACE_TRAMP(1)
SSH_DEF_TRACE_TRAMP(2)
SSH_DEF_TRACE_TRAMP(3)
SSH_DEF_TRACE_TRAMP(4)
SSH_DEF_TRACE_TRAMP(5)
SSH_DEF_TRACE_TRAMP(6)
SSH_DEF_TRACE_TRAMP(7)

static void *ssh_get_trace_tramp(uint32_t idx) {
    switch (idx) {
        case 0u: return (void *)ssh_trace_tramp_0;
        case 1u: return (void *)ssh_trace_tramp_1;
        case 2u: return (void *)ssh_trace_tramp_2;
        case 3u: return (void *)ssh_trace_tramp_3;
        case 4u: return (void *)ssh_trace_tramp_4;
        case 5u: return (void *)ssh_trace_tramp_5;
        case 6u: return (void *)ssh_trace_tramp_6;
        case 7u: return (void *)ssh_trace_tramp_7;
        default: return 0;
    }
}

/* ========================= BACKGROUND WATCHPOINT POLL ==================== */

static uint32_t ssh_watch_sample(uint32_t addr, uint8_t width) {
    if (width == 8u)  return *(const volatile uint8_t  *)(uintptr_t)addr;
    if (width == 16u) return *(const volatile uint16_t *)(uintptr_t)addr;
    return *(const volatile uint32_t *)(uintptr_t)addr;
}

static void s5_ssh_watch_tick(void) {
    SshWatchRingBox *wb = s_watch_ring_box;
    if (!wb) return;
    for (uint32_t i = 0u; i < SSH_WATCH_MAX_SLOTS; ++i) {
        SshWatchSlot *w = &s_watch_slots[i];
        if (!w->active) continue;
        uint32_t cur = ssh_watch_sample(w->addr, w->width);
        if (cur != w->last_val) {
            uint32_t seq = s_watch_seq++;
            SshWatchEvent *ev = &wb->items[seq % SSH_WATCH_RING_CAP];
            ev->seq      = seq + 1u;
#ifdef S5_HOST_TEST
            ev->tick_ms  = s5_sys_tick_ms();
#else
            ev->tick_ms  = *(const volatile uint32_t *)(uintptr_t)0x08AB6394u;
#endif
            ev->watch_id = w->id;
            ev->addr     = w->addr;
            ev->old_val  = w->last_val;
            ev->new_val  = cur;
            w->last_val  = cur;
            w->changes++;
        }
    }
}

/* Called when user turns OFF network layer -> ensures zero residual hooks/watches! */
static void s5_ssh_debug_cleanup_ex(const S5CoreApi *api, int poweroff) {
    if (!api) return;
    for (uint32_t i = 0u; i < SSH_TRACE_MAX_SLOTS; ++i) {
        if (s_trace_slots[i].active) {
            (void)api->hook_remove(s_trace_slots[i].hook_id);
            s_trace_slots[i].active = 0u;
            /* Keep next_fn intact for any in-flight SMP core until slot reuse */
        }
    }
    for (uint32_t i = 0u; i < SSH_WATCH_MAX_SLOTS; ++i)
        s_watch_slots[i].active = 0u;
    if (s_udp_echo_id >= 0) {
        if (!poweroff)
            (void)api->net_udp_close(s_udp_echo_id);
        s_udp_echo_id = -1;
        s_udp_echo_port = 0u;
    }
    __atomic_store_n(&s_udp_echo_api, (const S5CoreApi *)0, __ATOMIC_RELEASE);
    if (s_snap_buf) {
        if (!poweroff && api->heap_free)
            api->heap_free(s_snap_buf);
        s_snap_buf = 0;
        s_snap_addr = 0u;
        s_snap_len = 0u;
    }
}

static void s5_ssh_debug_cleanup(const S5CoreApi *api) {
    s5_ssh_debug_cleanup_ex(api, 0);
}

/* ========================= TRACE COMMAND HANDLERS ======================== */

__attribute__((noinline))
static void dbg_handle_trace_add(const S5CoreApi *api, SshServer *srv, const char *arg, int from_shell) {
    char t_addr[24], t_mode[16];
    const char *ap = arg;
    uint32_t addr = 0u;
    if (!cmd_next_tok(&ap, t_addr, sizeof(t_addr)) || !cmd_parse_u32(t_addr, &addr)) {
        ssh_send_chan_str(srv, "ERR usage: trace_add <0xADDR> [bl|inline]\n", 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }
    addr &= ~1u;
    int is_bl = 0;
    if (cmd_next_tok(&ap, t_mode, sizeof(t_mode))) {
        if (cmd_streq(t_mode, "bl")) is_bl = 1;
        else if (cmd_streq(t_mode, "inline")) is_bl = 0;
        else {
            ssh_send_chan_str(srv, "ERR mode must be 'bl' or 'inline'\n", 1);
            cmd_finish(srv, from_shell, 1u);
            return;
        }
    }

    /* Restrict strictly to firmware text:
     *   Low-VA:  0x06280000..0x079F78FF (excluding DevKit core/arena/BootEnv; redline checked by s5_hook)
     *   High-VA: 0x87707000..0x879F78FF (07_postboot3 uncached alias; blocks High-VA redline/SHM/heap!) */
    int ok_low  = (addr >= 0x06280000u && addr < 0x079F7900u);
    int ok_high = (addr >= 0x87707000u && addr < 0x879F7900u);
    uint32_t low = ok_high ? (addr - 0x80000000u) : addr;
    if ((low >= 0x070DD000u && low < 0x070F8000u) ||
        (low >= 0x070FC000u && low < 0x07267000u)) {
        ssh_send_chan_str(srv, "ERR refusing to trace DevKit core/BootEnv/plugin arena (recursion risk)\n", 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }
    if (!ok_low && !ok_high) {
        ssh_send_chan_str(srv, "ERR address outside hookable firmware text (0x06280000..0x079F78FF / 0x87707000..0x879F78FF)\n", 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }

    int slot = -1;
    for (uint32_t i = 0u; i < SSH_TRACE_MAX_SLOTS; ++i) {
        if (!s_trace_slots[i].active) { slot = (int)i; break; }
    }
    if (slot < 0) {
        ssh_send_chan_str(srv, "ERR trace table full (8 max; run trace_del first)\n", 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }

    SshTraceSlot *sl = &s_trace_slots[slot];
    sl->active  = 0u;
    sl->is_bl   = (uint8_t)is_bl;
    sl->addr    = addr;
    sl->hits    = 0u;
    sl->next_fn = 0;
    sl->hook_id = S5_HOOK_INVALID_ID;
    sl->id      = s_trace_next_id;

    void *tramp = ssh_get_trace_tramp((uint32_t)slot);
    int rc = is_bl ? api->hook_bl(addr, tramp, &sl->hook_id, &sl->next_fn)
                   : api->hook_inline(addr, tramp, &sl->hook_id, &sl->next_fn);
    if (rc != S5_HOOK_OK) {
        uint32_t p = 0u;
        sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "ERR hook install failed rc=");
        if (rc < 0) { sb_ch(s_cmd_out, &p, sizeof(s_cmd_out), '-'); sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), (uint32_t)(-rc)); }
        else sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), (uint32_t)rc);
        if (rc == S5_HOOK_ERR_PROTECTED) sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " (68-redline protected)");
        else if (rc == S5_HOOK_ERR_NOT_BL) sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " (target is not Thumb-2 BL)");
        else if (rc == S5_HOOK_ERR_UNSAFE_PROLOGUE) sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " (PC-relative prologue unsafe)");
        sb_ch(s_cmd_out, &p, sizeof(s_cmd_out), '\n');
        ssh_send_chan_str(srv, s_cmd_out, 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }

    sl->active = 1u;
    s_trace_next_id++;
    uint32_t p = 0u;
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "OK trace #");
    sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), sl->id);
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), is_bl ? " [bl] @ 0x" : " [inline] @ 0x");
    sb_hex8(s_cmd_out, &p, sizeof(s_cmd_out), addr);
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " armed (<=4 args AAPCS)\n");
    ssh_send_chan_str(srv, s_cmd_out, 0);
    cmd_finish(srv, from_shell, 0u);
}

__attribute__((noinline))
static void dbg_handle_trace_list(SshServer *srv, int from_shell) {
    uint32_t cnt = 0u;
    for (uint32_t i = 0u; i < SSH_TRACE_MAX_SLOTS; ++i) {
        const SshTraceSlot *sl = &s_trace_slots[i];
        if (!sl->active) continue;
        cnt++;
        uint32_t p = 0u;
        sb_ch(s_cmd_out, &p, sizeof(s_cmd_out), '#');
        sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), sl->id);
        sb_str(s_cmd_out, &p, sizeof(s_cmd_out), sl->is_bl ? " [bl] 0x" : " [inline] 0x");
        sb_hex8(s_cmd_out, &p, sizeof(s_cmd_out), sl->addr);
        sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " hits=");
        sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), sl->hits);
        sb_ch(s_cmd_out, &p, sizeof(s_cmd_out), '\n');
        ssh_send_chan_str(srv, s_cmd_out, 0);
    }
    if (cnt == 0u) ssh_send_chan_str(srv, "(no active traces)\n", 0);
    cmd_finish(srv, from_shell, 0u);
}

__attribute__((noinline))
static void dbg_handle_trace_read(SshServer *srv, const char *arg, int from_shell) {
    char tok[16];
    const char *ap = arg;
    int do_clear = 0;
    uint32_t want = SSH_TRACE_RING_CAP;
    while (cmd_next_tok(&ap, tok, sizeof(tok))) {
        if (cmd_streq(tok, "--clear") || cmd_streq(tok, "clear")) do_clear = 1;
        else (void)cmd_parse_u32(tok, &want);
    }
    SshTraceRingBox *rb = __atomic_load_n(&s_trace_ring_box, __ATOMIC_ACQUIRE);
    if (!rb) {
        ssh_send_chan_str(srv, "(trace ring unavailable)\n", 0);
        cmd_finish(srv, from_shell, 0u);
        return;
    }
    uint32_t cur_seq = __atomic_load_n(&s_trace_seq, __ATOMIC_ACQUIRE);
    uint32_t total = (cur_seq < SSH_TRACE_RING_CAP) ? cur_seq : SSH_TRACE_RING_CAP;
    if (total == 0u) {
        ssh_send_chan_str(srv, "(no trace events captured yet)\n", 0);
        cmd_finish(srv, from_shell, 0u);
        return;
    }
    if (want == 0u || want > total) want = total;
    uint32_t start = cur_seq - want;
    for (uint32_t k = 0u; k < want; ++k) {
        const SshTraceEvent *ev = &rb->items[(start + k) % SSH_TRACE_RING_CAP];
        uint32_t p = 0u;
        sb_ch(s_cmd_out, &p, sizeof(s_cmd_out), '[');
        sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), ev->tick_ms);
        sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "ms] #");
        sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), ev->slot_id);
        sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " 0x");
        sb_hex8(s_cmd_out, &p, sizeof(s_cmd_out), ev->addr);
        sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "(r0=0x");
        sb_hex8(s_cmd_out, &p, sizeof(s_cmd_out), ev->r0);
        sb_str(s_cmd_out, &p, sizeof(s_cmd_out), ", r1=0x");
        sb_hex8(s_cmd_out, &p, sizeof(s_cmd_out), ev->r1);
        sb_str(s_cmd_out, &p, sizeof(s_cmd_out), ", r2=0x");
        sb_hex8(s_cmd_out, &p, sizeof(s_cmd_out), ev->r2);
        sb_str(s_cmd_out, &p, sizeof(s_cmd_out), ", r3=0x");
        sb_hex8(s_cmd_out, &p, sizeof(s_cmd_out), ev->r3);
        sb_str(s_cmd_out, &p, sizeof(s_cmd_out), ") -> 0x");
        sb_hex8(s_cmd_out, &p, sizeof(s_cmd_out), ev->ret);
        sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " lr=0x");
        sb_hex8(s_cmd_out, &p, sizeof(s_cmd_out), ev->lr);
        sb_ch(s_cmd_out, &p, sizeof(s_cmd_out), '\n');
        ssh_send_chan_str(srv, s_cmd_out, 0);
    }
    if (do_clear) __atomic_store_n(&s_trace_seq, 0u, __ATOMIC_RELEASE);
    cmd_finish(srv, from_shell, 0u);
}

__attribute__((noinline))
static void dbg_handle_trace_del(const S5CoreApi *api, SshServer *srv, const char *arg, int from_shell) {
    char tok[16];
    const char *ap = arg;
    if (!cmd_next_tok(&ap, tok, sizeof(tok))) {
        ssh_send_chan_str(srv, "ERR usage: trace_del <id|all>\n", 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }
    uint32_t removed = 0u;
    if (cmd_streq(tok, "all")) {
        for (uint32_t i = 0u; i < SSH_TRACE_MAX_SLOTS; ++i) {
            if (s_trace_slots[i].active) {
                (void)api->hook_remove(s_trace_slots[i].hook_id);
                s_trace_slots[i].active = 0u;
                removed++;
            }
        }
    } else {
        uint32_t tid = 0u;
        if (!cmd_parse_u32(tok, &tid)) {
            ssh_send_chan_str(srv, "ERR invalid trace id\n", 1);
            cmd_finish(srv, from_shell, 1u);
            return;
        }
        for (uint32_t i = 0u; i < SSH_TRACE_MAX_SLOTS; ++i) {
            if (s_trace_slots[i].active && s_trace_slots[i].id == tid) {
                (void)api->hook_remove(s_trace_slots[i].hook_id);
                s_trace_slots[i].active = 0u;
                removed = 1u;
                break;
            }
        }
        if (!removed) {
            ssh_send_chan_str(srv, "ERR trace id not found\n", 1);
            cmd_finish(srv, from_shell, 1u);
            return;
        }
    }
    uint32_t p = 0u;
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "OK removed ");
    sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), removed);
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " trace hook(s)\n");
    ssh_send_chan_str(srv, s_cmd_out, 0);
    cmd_finish(srv, from_shell, 0u);
}

/* ========================= MEMORY FIND / SNAP / DIFF ===================== */

__attribute__((noinline))
static void dbg_handle_mem_find(SshServer *srv, const char *arg, int from_shell) {
    char t_addr[24], t_len[24], t_pat[80];
    const char *ap = arg;
    uint32_t addr = 0u, len = 0u;
    if (!cmd_next_tok(&ap, t_addr, sizeof(t_addr)) ||
        !cmd_next_tok(&ap, t_len, sizeof(t_len)) ||
        !cmd_next_tok(&ap, t_pat, sizeof(t_pat)) ||
        !cmd_parse_u32(t_addr, &addr) || !cmd_parse_u32(t_len, &len) ||
        len == 0u || len > SSH_FIND_MAX_BYTES) {
        ssh_send_chan_str(srv, "ERR usage: mem_find <0xADDR> <len 1..4MiB> <hexbytes|str:ASCII>\n", 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }
    if (!cmd_mem_is_readable(addr, len)) {
        ssh_send_chan_str(srv, "ERR address blocked (outside safe mapped DRAM / low-power SRAM)\n", 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }

    uint8_t pat[SSH_FIND_MAX_PAT];
    uint32_t plen = 0u;
    if (t_pat[0] == 's' && t_pat[1] == 't' && t_pat[2] == 'r' && t_pat[3] == ':') {
        const char *sp = t_pat + 4;
        while (*sp && plen < sizeof(pat)) pat[plen++] = (uint8_t)(*sp++);
    } else {
        if (!cmd_parse_hex_bytes(t_pat, pat, sizeof(pat), &plen)) {
            ssh_send_chan_str(srv, "ERR invalid pattern (use hex bytes or str:TEXT)\n", 1);
            cmd_finish(srv, from_shell, 1u);
            return;
        }
    }
    if (plen == 0u || plen > len) {
        ssh_send_chan_str(srv, "ERR empty or oversized pattern\n", 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }

    const volatile uint8_t *mem = (const volatile uint8_t *)(uintptr_t)addr;
    uint32_t limit = len - plen;
    uint32_t hits = 0u;
    uint8_t p0 = pat[0];
    uint32_t p = 0u;
    for (uint32_t off = 0u; off <= limit; ++off) {
        if (mem[off] != p0) continue;
        uint32_t k = 1u;
        while (k < plen && mem[off + k] == pat[k]) k++;
        if (k == plen) {
            hits++;
            if (hits <= SSH_FIND_MAX_HITS) {
                sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "0x");
                sb_hex8(s_cmd_out, &p, sizeof(s_cmd_out), addr + off);
                sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " (+0x");
                sb_hex8(s_cmd_out, &p, sizeof(s_cmd_out), off);
                sb_str(s_cmd_out, &p, sizeof(s_cmd_out), ")\n");
                if (p > sizeof(s_cmd_out) - 64u) {
                    ssh_send_chan_str(srv, s_cmd_out, 0);
                    p = 0u;
                }
            }
        }
    }
    if (p > 0u) ssh_send_chan_str(srv, s_cmd_out, 0);
    p = 0u;
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "total matches: ");
    sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), hits);
    if (hits > SSH_FIND_MAX_HITS) sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " (showing first 32)");
    sb_ch(s_cmd_out, &p, sizeof(s_cmd_out), '\n');
    ssh_send_chan_str(srv, s_cmd_out, 0);
    cmd_finish(srv, from_shell, 0u);
}

__attribute__((noinline))
static void dbg_handle_mem_snap(const S5CoreApi *api, SshServer *srv, const char *arg, int from_shell) {
    char t_addr[24], t_len[24];
    const char *ap = arg;
    uint32_t addr = 0u, len = 4096u;
    if (!cmd_next_tok(&ap, t_addr, sizeof(t_addr)) || !cmd_parse_u32(t_addr, &addr)) {
        ssh_send_chan_str(srv, "ERR usage: mem_snap <0xADDR> [len 1..16384]\n", 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }
    if (cmd_next_tok(&ap, t_len, sizeof(t_len))) {
        if (!cmd_parse_u32(t_len, &len) || len == 0u || len > SSH_SNAP_MAX_BYTES) {
            ssh_send_chan_str(srv, "ERR len must be 1..16384\n", 1);
            cmd_finish(srv, from_shell, 1u);
            return;
        }
    }
    if (!cmd_mem_is_readable(addr, len)) {
        ssh_send_chan_str(srv, "ERR address blocked (outside safe mapped DRAM / low-power SRAM)\n", 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }
    if (!s_snap_buf) {
        if (!api || !api->heap_alloc) {
            ssh_send_chan_str(srv, "ERR heap_alloc unavailable\n", 1);
            cmd_finish(srv, from_shell, 1u);
            return;
        }
        s_snap_buf = (uint8_t *)api->heap_alloc(SSH_SNAP_MAX_BYTES, 64u);
        if (!s_snap_buf) {
            ssh_send_chan_str(srv, "ERR out of DRAM heap for 16 KiB snapshot\n", 1);
            cmd_finish(srv, from_shell, 1u);
            return;
        }
    }
    const volatile uint8_t *src = (const volatile uint8_t *)(uintptr_t)addr;
    for (uint32_t i = 0u; i < len; ++i) s_snap_buf[i] = src[i];
    s_snap_addr = addr;
    s_snap_len  = len;

    uint32_t p = 0u;
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "OK snapshot 0x");
    sb_hex8(s_cmd_out, &p, sizeof(s_cmd_out), addr);
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " (");
    sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), len);
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " B) captured\n");
    ssh_send_chan_str(srv, s_cmd_out, 0);
    cmd_finish(srv, from_shell, 0u);
}

__attribute__((noinline))
static void dbg_handle_mem_diff(SshServer *srv, const char *arg, int from_shell) {
    if (!s_snap_buf || s_snap_len == 0u) {
        ssh_send_chan_str(srv, "ERR no active snapshot (run mem_snap <0xADDR> [len] first)\n", 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }
    char tok[16];
    const char *ap = arg;
    int do_update = 0;
    if (cmd_next_tok(&ap, tok, sizeof(tok)) && (cmd_streq(tok, "--update") || cmd_streq(tok, "update")))
        do_update = 1;

    const volatile uint8_t *cur = (const volatile uint8_t *)(uintptr_t)s_snap_addr;
    uint32_t diffs = 0u;
    uint32_t p = 0u;
    for (uint32_t i = 0u; i < s_snap_len; ++i) {
        uint8_t nv = cur[i];
        uint8_t ov = s_snap_buf[i];
        if (nv != ov) {
            diffs++;
            if (diffs <= 64u) {
                sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "0x");
                sb_hex8(s_cmd_out, &p, sizeof(s_cmd_out), s_snap_addr + i);
                sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " (+0x");
                sb_hex2(s_cmd_out, &p, sizeof(s_cmd_out), (uint8_t)(i >> 8));
                sb_hex2(s_cmd_out, &p, sizeof(s_cmd_out), (uint8_t)(i & 0xFFu));
                sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "): 0x");
                sb_hex2(s_cmd_out, &p, sizeof(s_cmd_out), ov);
                sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " -> 0x");
                sb_hex2(s_cmd_out, &p, sizeof(s_cmd_out), nv);
                sb_ch(s_cmd_out, &p, sizeof(s_cmd_out), '\n');
                if (p > sizeof(s_cmd_out) - 64u) {
                    ssh_send_chan_str(srv, s_cmd_out, 0);
                    p = 0u;
                }
            }
            if (do_update) s_snap_buf[i] = nv;
        }
    }
    if (p > 0u) ssh_send_chan_str(srv, s_cmd_out, 0);
    p = 0u;
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "diff bytes: ");
    sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), diffs);
    if (diffs > 64u) sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " (showing first 64)");
    if (do_update)   sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " [baseline updated]");
    sb_ch(s_cmd_out, &p, sizeof(s_cmd_out), '\n');
    ssh_send_chan_str(srv, s_cmd_out, 0);
    cmd_finish(srv, from_shell, 0u);
}

/* ========================= MEMORY WATCHPOINTS ============================ */

__attribute__((noinline))
static void dbg_handle_watch_add(SshServer *srv, const char *arg, int from_shell) {
    char t_addr[24], t_w[12];
    const char *ap = arg;
    uint32_t addr = 0u, width = 32u;
    if (!cmd_next_tok(&ap, t_addr, sizeof(t_addr)) || !cmd_parse_u32(t_addr, &addr)) {
        ssh_send_chan_str(srv, "ERR usage: watch_add <0xADDR> [8|16|32]\n", 1);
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
    if ((addr & (nbytes - 1u)) != 0u || !cmd_mem_is_readable(addr, nbytes)) {
        ssh_send_chan_str(srv, "ERR unaligned or unreadable address\n", 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }
    int slot = -1;
    for (uint32_t i = 0u; i < SSH_WATCH_MAX_SLOTS; ++i)
        if (!s_watch_slots[i].active) { slot = (int)i; break; }
    if (slot < 0) {
        ssh_send_chan_str(srv, "ERR watch table full (8 max)\n", 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }
    SshWatchSlot *w = &s_watch_slots[slot];
    w->active   = 1u;
    w->width    = (uint8_t)width;
    w->id       = s_watch_next_id++;
    w->addr     = addr;
    w->last_val = ssh_watch_sample(addr, (uint8_t)width);
    w->changes  = 0u;

    uint32_t p = 0u;
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "OK watch #");
    sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), w->id);
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " @ 0x");
    sb_hex8(s_cmd_out, &p, sizeof(s_cmd_out), addr);
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " [u");
    sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), width);
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "] init=0x");
    sb_hex8(s_cmd_out, &p, sizeof(s_cmd_out), w->last_val);
    sb_ch(s_cmd_out, &p, sizeof(s_cmd_out), '\n');
    ssh_send_chan_str(srv, s_cmd_out, 0);
    cmd_finish(srv, from_shell, 0u);
}

__attribute__((noinline))
static void dbg_handle_watch_list(SshServer *srv, int from_shell) {
    s5_ssh_watch_tick();
    uint32_t cnt = 0u;
    for (uint32_t i = 0u; i < SSH_WATCH_MAX_SLOTS; ++i) {
        const SshWatchSlot *w = &s_watch_slots[i];
        if (!w->active) continue;
        cnt++;
        uint32_t p = 0u;
        sb_ch(s_cmd_out, &p, sizeof(s_cmd_out), '#');
        sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), w->id);
        sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " 0x");
        sb_hex8(s_cmd_out, &p, sizeof(s_cmd_out), w->addr);
        sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " [u");
        sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), w->width);
        sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "] val=0x");
        sb_hex8(s_cmd_out, &p, sizeof(s_cmd_out), w->last_val);
        sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " changes=");
        sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), w->changes);
        sb_ch(s_cmd_out, &p, sizeof(s_cmd_out), '\n');
        ssh_send_chan_str(srv, s_cmd_out, 0);
    }
    if (cnt == 0u) ssh_send_chan_str(srv, "(no active watches)\n", 0);
    cmd_finish(srv, from_shell, 0u);
}

__attribute__((noinline))
static void dbg_handle_watch_read(SshServer *srv, const char *arg, int from_shell) {
    s5_ssh_watch_tick();
    char tok[16];
    const char *ap = arg;
    int do_clear = 0;
    if (cmd_next_tok(&ap, tok, sizeof(tok)) && (cmd_streq(tok, "--clear") || cmd_streq(tok, "clear")))
        do_clear = 1;
    uint32_t total = (s_watch_seq < SSH_WATCH_RING_CAP) ? s_watch_seq : SSH_WATCH_RING_CAP;
    if (total == 0u) {
        ssh_send_chan_str(srv, "(no watch changes recorded)\n", 0);
        cmd_finish(srv, from_shell, 0u);
        return;
    }
    uint32_t start = s_watch_seq - total;
    for (uint32_t k = 0u; k < total; ++k) {
        const SshWatchEvent *ev = &s_watch_ring[(start + k) % SSH_WATCH_RING_CAP];
        uint32_t p = 0u;
        sb_ch(s_cmd_out, &p, sizeof(s_cmd_out), '[');
        sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), ev->tick_ms);
        sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "ms] watch#");
        sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), ev->watch_id);
        sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " 0x");
        sb_hex8(s_cmd_out, &p, sizeof(s_cmd_out), ev->addr);
        sb_str(s_cmd_out, &p, sizeof(s_cmd_out), ": 0x");
        sb_hex8(s_cmd_out, &p, sizeof(s_cmd_out), ev->old_val);
        sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " -> 0x");
        sb_hex8(s_cmd_out, &p, sizeof(s_cmd_out), ev->new_val);
        sb_ch(s_cmd_out, &p, sizeof(s_cmd_out), '\n');
        ssh_send_chan_str(srv, s_cmd_out, 0);
    }
    if (do_clear) s_watch_seq = 0u;
    cmd_finish(srv, from_shell, 0u);
}

__attribute__((noinline))
static void dbg_handle_watch_del(SshServer *srv, const char *arg, int from_shell) {
    char tok[16];
    const char *ap = arg;
    if (!cmd_next_tok(&ap, tok, sizeof(tok))) {
        ssh_send_chan_str(srv, "ERR usage: watch_del <id|all>\n", 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }
    uint32_t removed = 0u;
    if (cmd_streq(tok, "all")) {
        for (uint32_t i = 0u; i < SSH_WATCH_MAX_SLOTS; ++i) {
            if (s_watch_slots[i].active) { s_watch_slots[i].active = 0u; removed++; }
        }
    } else {
        uint32_t wid = 0u;
        if (!cmd_parse_u32(tok, &wid)) {
            ssh_send_chan_str(srv, "ERR invalid watch id\n", 1);
            cmd_finish(srv, from_shell, 1u);
            return;
        }
        for (uint32_t i = 0u; i < SSH_WATCH_MAX_SLOTS; ++i) {
            if (s_watch_slots[i].active && s_watch_slots[i].id == wid) {
                s_watch_slots[i].active = 0u;
                removed = 1u;
                break;
            }
        }
        if (!removed) {
            ssh_send_chan_str(srv, "ERR watch id not found\n", 1);
            cmd_finish(srv, from_shell, 1u);
            return;
        }
    }
    uint32_t p = 0u;
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "OK removed ");
    sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), removed);
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " watch(es)\n");
    ssh_send_chan_str(srv, s_cmd_out, 0);
    cmd_finish(srv, from_shell, 0u);
}

/* ========================= LIVE RPC / BOOTGUARD / MEM_MAP ================ */

static int dbg_call_is_blocked(uint32_t addr) {
    /* Range-based RPC blocklist so mid-function entry (addr + 2) cannot bypass entry checks */
    static const struct { uint32_t lo; uint32_t hi; } BLOCKED_RANGES[] = {
        { 0x06878F74u, 0x06879000u }, /* hw_reboot (use `reboot`) */
        { 0x066806D8u, 0x06680780u }, /* hw_reset_ctrl */
        { 0x0644F9BEu, 0x0644FB00u }, /* power_off_dram_sleep */
        { 0x0686749Eu, 0x06867B00u }, /* nand_updater_engine */
        { 0x068096DAu, 0x068097A0u }, /* nand_erase_all */
        { 0x065C6CD2u, 0x065C6D00u }, /* vfs_unlink */
        { 0x06839C02u, 0x06839DA0u }, /* poff_save / NAND EEPROM flush */
        { 0x068323E6u, 0x06832500u }, /* eep_flush async NAND commit */
    };
    for (uint32_t i = 0u; i < (uint32_t)(sizeof(BLOCKED_RANGES) / sizeof(BLOCKED_RANGES[0])); ++i)
        if (addr >= BLOCKED_RANGES[i].lo && addr < BLOCKED_RANGES[i].hi) return 1;
    return 0;
}

__attribute__((noinline))
static void dbg_handle_call(SshServer *srv, const char *arg, int from_shell) {
    char tok[24];
    const char *ap = arg;
    uint32_t addr = 0u, a[4] = { 0u, 0u, 0u, 0u };
    if (!cmd_next_tok(&ap, tok, sizeof(tok)) || !cmd_parse_u32(tok, &addr)) {
        ssh_send_chan_str(srv, "ERR usage: call <0xTHUMB_ADDR> [r0] [r1] [r2] [r3]\n", 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }
    for (uint32_t i = 0u; i < 4u && cmd_next_tok(&ap, tok, sizeof(tok)); ++i) {
        if (!cmd_parse_u32(tok, &a[i])) {
            ssh_send_chan_str(srv, "ERR invalid integer argument\n", 1);
            cmd_finish(srv, from_shell, 1u);
            return;
        }
    }
    uint32_t aligned = addr & ~1u;
    int ok_low  = (aligned >= 0x06280000u && aligned < 0x079F7900u);
    int ok_high = (aligned >= 0x87707000u && aligned < 0x879F7900u);
    uint32_t low = ok_high ? (aligned - 0x80000000u) : aligned;
    int blocked_region = (low >= 0x070DD000u && low < 0x07267000u) ||
                         s5_addr_is_protected(low, 4u);
    if ((!ok_low && !ok_high) || blocked_region || dbg_call_is_blocked(low)) {
        ssh_send_chan_str(srv, "ERR target address outside callable firmware text or protected\n", 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }

#ifdef S5_HOST_TEST
    uint32_t ret = 0u;
    uint32_t dt  = 0u;
    (void)a;
#else
    uint32_t t0 = s5_sys_tick_ms();
    ssh_thumb4_fn fn = (ssh_thumb4_fn)(uintptr_t)(aligned | 1u);
    uint32_t ret = fn(a[0], a[1], a[2], a[3]);
    uint32_t t1 = s5_sys_tick_ms();
    uint32_t dt  = t1 - t0;
#endif

    uint32_t p = 0u;
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "OK call 0x");
    sb_hex8(s_cmd_out, &p, sizeof(s_cmd_out), aligned);
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " -> r0=0x");
    sb_hex8(s_cmd_out, &p, sizeof(s_cmd_out), ret);
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " (");
    sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), ret);
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), ") dt=");
    sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), dt);
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "ms\n");
    ssh_send_chan_str(srv, s_cmd_out, 0);
    cmd_finish(srv, from_shell, 0u);
}

__attribute__((noinline))
static void dbg_handle_bootguard(const S5CoreApi *api, SshServer *srv, const char *arg, int from_shell) {
    char tok[16];
    const char *ap = arg;
#ifdef S5_HOST_TEST
    static S5BootGuard s_host_bg = { S5_BOOT_GUARD_MAGIC, 0u, 0u, 0u };
    volatile S5BootGuard *bg = &s_host_bg;
#else
    volatile S5BootGuard *bg = (volatile S5BootGuard *)(uintptr_t)S5_BOOT_GUARD_ADDR;
#endif
    if (cmd_next_tok(&ap, tok, sizeof(tok)) && cmd_streq(tok, "reset")) {
        bg->magic            = S5_BOOT_GUARD_MAGIC;
        bg->consecutive_fail = 0u;
        api->dcache_clean(S5_BOOT_GUARD_ADDR, (uint32_t)sizeof(S5BootGuard));
        ssh_send_chan_str(srv, "OK bootguard consecutive_fail reset to 0\n", 0);
        cmd_finish(srv, from_shell, 0u);
        return;
    }
    uint32_t p = 0u;
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "bootguard @ 0x07202000: magic=0x");
    sb_hex8(s_cmd_out, &p, sizeof(s_cmd_out), bg->magic);
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " fails=");
    sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), bg->consecutive_fail);
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " total_boots=");
    sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), bg->total_boots);
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " last_crc=0x");
    sb_hex8(s_cmd_out, &p, sizeof(s_cmd_out), bg->last_crc32);
#ifndef S5_HOST_TEST
    {
        uint32_t sctlr = 0u, par1 = 0u, par2 = 0u;
        __asm__ volatile("mrc p15, 0, %0, c1, c0, 0" : "=r"(sctlr));
        if ((sctlr & 1u) != 0u) {
            __asm__ volatile("mcr p15, 0, %1, c7, c8, 0\n\tisb\n\tmrc p15, 0, %0, c7, c4, 0"
                             : "=r"(par1) : "r"(0x7C0151F4u) : "memory");
            __asm__ volatile("mcr p15, 0, %1, c7, c8, 0\n\tisb\n\tmrc p15, 0, %0, c7, c4, 0"
                             : "=r"(par2) : "r"(0x7C015200u) : "memory");
        }
        if (((par1 | par2) & 1u) == 0u) {
            sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " rst=0x");
            sb_hex8(s_cmd_out, &p, sizeof(s_cmd_out), *(const volatile uint32_t *)(uintptr_t)0x7C0151F4u);
            sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " fpc=0x");
            sb_hex8(s_cmd_out, &p, sizeof(s_cmd_out), *(const volatile uint32_t *)(uintptr_t)0x7C015200u);
        }
    }
#endif
    sb_ch(s_cmd_out, &p, sizeof(s_cmd_out), '\n');
    ssh_send_chan_str(srv, s_cmd_out, 0);
    cmd_finish(srv, from_shell, 0u);
}

__attribute__((noinline))
static void dbg_handle_mem_map(SshServer *srv, int from_shell) {
    ssh_send_chan_str(srv,
        "DC-S5 (MC801 V2.9) Key Address Cheat Sheet:\n"
        "  0x06280000..0x07266FFF : 03_program (eep_adj @ 0x062E0000 128K)\n"
        "  0x070F8000..0x070FBFFF : [LOCKED] Safe-Updater Gate + Stage-1 Loader\n"
        "  0x07100000..0x0713FFFF : DevKit Core Runtime (S5_DK.BIN, 256 KiB)\n"
        "  0x07140000..0x071BFFFF : Plugin Arena 1 (512 KiB RWX)\n"
        "  0x071C0000..0x071FFFFF : DevLink Buffers (256 KiB)\n"
        "  0x07202000..0x07203FFF : BootGuard (+0x00) + 4KB Ring Log (+0x40)\n"
        "  0x07205000..0x07266FFF : Plugin Arena 0 (~392 KiB RWX; 3-seg total ~1 MiB)\n"
        "  0x07267000..0x076E6FFF : 05_postboot1 (GUI/EGL/OSD)\n"
        "  0x07707000..0x079F78FF : 07_postboot3 code (VCL/Video; High-VA 0x87707000)\n"
        "  0x07A60000..0x07EE6FFF : PB3 Fallback Heap Cave (4.53 MiB)\n"
        "  0x08A67000..0x0DFFFFFF : RTOS .data/.bss/TCBs (OSD FB 0x0DA0A800/DD0A800)\n"
        "  0x08AA047A / 0x08AB6394: RTC struct / 1ms RTOS tick\n"
        "  0x08CC1864 / 0x08CC576A: PhotoStyle / LUT slot, va_lcd, va_hdmi\n"
        "  0x70028000..0x7002BFFF : Low-power SRAM (warm flag @ 0x70029CF4)\n"
        "  0x80200000..0x83DFFFFF : CPU3 Linux RAM (47M) + rootfs1/2 (13M)\n"
        "  0x87A00000..0x87A5FFFF : [LOCKED] s5_net 384 KiB SHM (128K Ring + 256K ZC Pool)\n", 0);
    cmd_finish(srv, from_shell, 0u);
}

static void dbg_udp_echo_cb(void *ctx, int32_t udp_id, uint32_t ev_type,
                            uint32_t peer_ipv4_be, uint16_t peer_port,
                            const uint8_t *data, uint32_t len) {
    (void)ctx;
    if (!sshc_rt_try_ref()) return;
    const S5CoreApi *uapi = __atomic_load_n(&s_udp_echo_api, __ATOMIC_ACQUIRE);
    if (ev_type == S5_NET_EV_UDP_RECV && uapi) {
        s_udp_echo_pkts++;
        s_udp_echo_bytes += len;
        int sent_zc = 0;
        /* Prefer Plan A Zero-Copy TX slot (Cached Low-VA write -> single dcache_clean -> 16B desc) */
        if (len <= S5_NET_ZC_SLOT_SIZE && uapi->net_zc_tx_alloc) {
            int32_t slot = -1;
            uint8_t *dst = (uint8_t *)uapi->net_zc_tx_alloc(&slot);
            if (dst && slot >= 0) {
                for (uint32_t i = 0u; i < len; ++i) dst[i] = data[i];
                if (uapi->net_zc_tx_send_udp(slot, udp_id, peer_ipv4_be, peer_port, len) >= 0)
                    sent_zc = 1;
                else
                    uapi->net_zc_tx_free(slot);
            }
        }
        if (!sent_zc)
            (void)uapi->net_udp_sendto(udp_id, peer_ipv4_be, peer_port, data, len);
    } else if (ev_type == S5_NET_EV_CLOSED && udp_id == s_udp_echo_id) {
        s_udp_echo_id = -1;
        s_udp_echo_port = 0u;
    }
    sshc_rt_unref();
}

__attribute__((noinline))
static void dbg_handle_udp_echo(const S5CoreApi *api, SshServer *srv, const char *arg, int from_shell) {
    char tok[16];
    const char *ap = arg;
    if (!cmd_next_tok(&ap, tok, sizeof(tok)) || cmd_streq(tok, "status")) {
        uint32_t p = 0u;
        if (s_udp_echo_id >= 0) {
            sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "udp_echo: active id=");
            sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), (uint32_t)s_udp_echo_id);
            sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " port=");
            sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), s_udp_echo_port);
            sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " pkts=");
            sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), s_udp_echo_pkts);
            sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " bytes=");
            sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), s_udp_echo_bytes);
            sb_ch(s_cmd_out, &p, sizeof(s_cmd_out), '\n');
        } else {
            sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "udp_echo: off (usage: udp_echo <port|off|status>)\n");
        }
        ssh_send_chan_str(srv, s_cmd_out, 0);
        cmd_finish(srv, from_shell, 0u);
        return;
    }
    if (cmd_streq(tok, "off")) {
        if (s_udp_echo_id >= 0) {
            (void)api->net_udp_close(s_udp_echo_id);
            s_udp_echo_id = -1;
            s_udp_echo_port = 0u;
        }
        __atomic_store_n(&s_udp_echo_api, (const S5CoreApi *)0, __ATOMIC_RELEASE);
        ssh_send_chan_str(srv, "OK udp_echo stopped\n", 0);
        cmd_finish(srv, from_shell, 0u);
        return;
    }
    uint32_t port = 0u;
    if (!cmd_parse_u32(tok, &port) || port == 0u || port > 65535u) {
        ssh_send_chan_str(srv, "ERR usage: udp_echo <port 1..65535|off|status>\n", 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }
    if (s_udp_echo_id >= 0) {
        (void)api->net_udp_close(s_udp_echo_id);
        s_udp_echo_id = -1;
    }
    __atomic_store_n(&s_udp_echo_api, api, __ATOMIC_RELEASE);
    s_udp_echo_pkts  = 0u;
    s_udp_echo_bytes = 0u;
    int32_t uid = api->net_udp_open((uint16_t)port,
                                    S5_NET_UDP_FLAG_REUSEADDR | S5_NET_UDP_FLAG_BROADCAST,
                                    dbg_udp_echo_cb, 0);
    if (uid < 0) {
        ssh_send_chan_str(srv, "ERR net_udp_open failed\n", 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }
    s_udp_echo_id   = uid;
    s_udp_echo_port = (uint16_t)port;
    uint32_t p = 0u;
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "OK udp_echo listening on port ");
    sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), port);
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " (id=");
    sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), (uint32_t)uid);
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), ")\n");
    ssh_send_chan_str(srv, s_cmd_out, 0);
    cmd_finish(srv, from_shell, 0u);
}

static int s5_ssh_exec_debug(const S5CoreApi *api, SshServer *srv,
                             const char *verb, const char *arg, int from_shell) {
    if (cmd_streq(verb, "trace_add"))  { dbg_handle_trace_add(api, srv, arg, from_shell); return 1; }
    if (cmd_streq(verb, "trace_list")) { dbg_handle_trace_list(srv, from_shell); return 1; }
    if (cmd_streq(verb, "trace_read")) { dbg_handle_trace_read(srv, arg, from_shell); return 1; }
    if (cmd_streq(verb, "trace_del"))  { dbg_handle_trace_del(api, srv, arg, from_shell); return 1; }
    if (cmd_streq(verb, "mem_find"))   { dbg_handle_mem_find(srv, arg, from_shell); return 1; }
    if (cmd_streq(verb, "mem_snap"))   { dbg_handle_mem_snap(api, srv, arg, from_shell); return 1; }
    if (cmd_streq(verb, "mem_diff"))   { dbg_handle_mem_diff(srv, arg, from_shell); return 1; }
    if (cmd_streq(verb, "watch_add"))  { dbg_handle_watch_add(srv, arg, from_shell); return 1; }
    if (cmd_streq(verb, "watch_list")) { dbg_handle_watch_list(srv, from_shell); return 1; }
    if (cmd_streq(verb, "watch_read")) { dbg_handle_watch_read(srv, arg, from_shell); return 1; }
    if (cmd_streq(verb, "watch_del"))  { dbg_handle_watch_del(srv, arg, from_shell); return 1; }
    if (cmd_streq(verb, "call"))       { dbg_handle_call(srv, arg, from_shell); return 1; }
    if (cmd_streq(verb, "bootguard"))  { dbg_handle_bootguard(api, srv, arg, from_shell); return 1; }
    if (cmd_streq(verb, "mem_map"))    { dbg_handle_mem_map(srv, from_shell); return 1; }
    if (cmd_streq(verb, "udp_echo"))   { dbg_handle_udp_echo(api, srv, arg, from_shell); return 1; }
    return 0;
}

#endif /* S5_SSH_DEBUG_H */
