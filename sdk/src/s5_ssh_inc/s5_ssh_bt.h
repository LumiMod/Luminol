#ifndef S5_SSH_BT_H
#define S5_SSH_BT_H

/* ============================================================================
 * s5_ssh_bt.h — First-Class Remote SSH Bluetooth Discovery & HCI Debug Commands
 *
 * Commands:
 *   bt_on [wmt]                       - Power on MT6630 /dev/stpbt (+ optional WMT init)
 *   bt_off                            - Power off /dev/stpbt (0 radio / 0 CPU)
 *   bt_status                         - Show BT ready/scan/adv, BD_ADDR, tx/rx counters
 *   bt_scan <start|stop|list|clear> [ble|classic|dual]
 *   bt_adv <start <name>|stop>        - Broadcast custom BLE advertising packet
 *   bt_hci <hexbytes>                 - Send raw HCI H4 packet directly to /dev/stpbt
 *   bt_hci_log [--clear]              - Dump recent raw HCI H4 events
 * ============================================================================ */

#include <stdint.h>
#include "s5_bt_abi.h"

#define SSH_BT_MAX_DEVS    24u
#define SSH_BT_HCI_RING    16u
#define SSH_BT_HCI_MAX_LOG 48u

typedef struct {
    uint8_t  used;
    uint8_t  is_classic;
    uint8_t  addr_type;
    int8_t   rssi;
    uint8_t  addr[6];
    uint16_t seen;
    uint8_t  raw_len;
    uint8_t  pad[3];
    char     name[S5_BT_REPORT_NAME_MAX];
    uint8_t  raw_data[S5_BT_REPORT_RAW_MAX];
    uint8_t  pad2;
} SshBtDev;

typedef struct {
    uint32_t seq;
    uint32_t tick_ms;
    uint16_t len;
    uint16_t cap_len;
    uint8_t  data[SSH_BT_HCI_MAX_LOG];
} SshBtHciEntry;

typedef struct {
    SshBtDev      devs[SSH_BT_MAX_DEVS];
    SshBtHciEntry hci_ring[SSH_BT_HCI_RING];
} SshBtBufBox;

static SshBtBufBox *s_ssh_bt_box     = 0;
static uint32_t     s_ssh_bt_dev_cnt = 0u;
static uint32_t     s_ssh_bt_hci_seq = 0u;
static int32_t      s_ssh_bt_hdl     = -1;

#define s_ssh_bt_devs     (s_ssh_bt_box->devs)
#define s_ssh_bt_hci_ring (s_ssh_bt_box->hci_ring)

static void ssh_bt_on_event(void *ctx, uint32_t ev_type, const void *data, uint32_t len) {
    (void)ctx;
    if (!sshc_rt_try_ref()) return;
    SshBtBufBox *bb = s_ssh_bt_box;
    if (!bb) { sshc_rt_unref(); return; }
    if (ev_type == S5_BT_EV_ADV_REPORT && len >= sizeof(S5BtAdvReport)) {
        const S5BtAdvReport *rep = (const S5BtAdvReport *)data;
        int idx = -1;
        for (uint32_t i = 0u; i < SSH_BT_MAX_DEVS; ++i) {
            if (bb->devs[i].used) {
                int eq = 1;
                for (uint32_t k = 0u; k < 6u; ++k) if (bb->devs[i].addr[k] != rep->addr[k]) { eq = 0; break; }
                if (eq) { idx = (int)i; break; }
            }
        }
        if (idx < 0) {
            for (uint32_t i = 0u; i < SSH_BT_MAX_DEVS; ++i) {
                if (!bb->devs[i].used) { idx = (int)i; s_ssh_bt_dev_cnt++; break; }
            }
            if (idx < 0) idx = (int)(SSH_BT_MAX_DEVS - 1u);
            bb->devs[idx].used = 1u;
            bb->devs[idx].seen = 0u;
            bb->devs[idx].name[0] = '\0';
            for (uint32_t k = 0u; k < 6u; ++k) bb->devs[idx].addr[k] = rep->addr[k];
        }
        bb->devs[idx].is_classic = rep->is_classic;
        bb->devs[idx].addr_type  = rep->addr_type;
        bb->devs[idx].rssi       = rep->rssi;
        bb->devs[idx].seen++;
        bb->devs[idx].raw_len    = rep->raw_len;
        for (uint32_t k = 0u; k < rep->raw_len && k < S5_BT_REPORT_RAW_MAX; ++k)
            bb->devs[idx].raw_data[k] = rep->raw_data[k];
        if (rep->name[0]) {
            uint32_t k = 0u;
            while (rep->name[k] && k + 1u < sizeof(bb->devs[idx].name)) {
                bb->devs[idx].name[k] = rep->name[k];
                k++;
            }
            bb->devs[idx].name[k] = '\0';
        }
    } else if (ev_type == S5_BT_EV_HCI_RX && len > 0u) {
        uint32_t seq = s_ssh_bt_hci_seq++;
        SshBtHciEntry *e = &bb->hci_ring[seq % SSH_BT_HCI_RING];
        e->seq     = seq + 1u;
#ifdef S5_HOST_TEST
        e->tick_ms = s5_sys_tick_ms();
#else
        e->tick_ms = *(const volatile uint32_t *)(uintptr_t)0x08AB6394u;
#endif
        e->len     = (uint16_t)len;
        uint32_t cpy = (len > SSH_BT_HCI_MAX_LOG) ? SSH_BT_HCI_MAX_LOG : len;
        e->cap_len = (uint16_t)cpy;
        const uint8_t *p = (const uint8_t *)data;
        for (uint32_t i = 0u; i < cpy; ++i) e->data[i] = p[i];
    }
    sshc_rt_unref();
}

static uint8_t s_ssh_bt_scan_started = 0u;
static uint8_t s_ssh_bt_adv_started  = 0u;
static uint8_t s_ssh_bt_power_held   = 0u;

static void s5_ssh_bt_init(const S5CoreApi *api) {
    if (s_ssh_bt_hdl < 0 && api && api->bt_register_cb)
        s_ssh_bt_hdl = api->bt_register_cb(ssh_bt_on_event, 0);
}

static void s5_ssh_bt_deinit(const S5CoreApi *api) {
    if (api) {
        if (s_ssh_bt_scan_started && api->bt_scan_stop) {
            (void)api->bt_scan_stop();
            s_ssh_bt_scan_started = 0u;
        }
        if (s_ssh_bt_adv_started && api->bt_adv_stop) {
            (void)api->bt_adv_stop();
            s_ssh_bt_adv_started = 0u;
        }
        if (s_ssh_bt_power_held && api->bt_set_enabled) {
            (void)api->bt_set_enabled(0, S5_BT_FLAG_NONE);
            s_ssh_bt_power_held = 0u;
        }
        if (s_ssh_bt_hdl >= 0 && api->bt_unregister_cb) {
            (void)api->bt_unregister_cb(s_ssh_bt_hdl);
            s_ssh_bt_hdl = -1;
        }
    }
}

static void sb_mac(char *buf, uint32_t *pos, uint32_t cap, const uint8_t a[6]) {
    for (uint32_t i = 0u; i < 6u; ++i) {
        if (i > 0u) sb_ch(buf, pos, cap, ':');
        sb_hex2(buf, pos, cap, a[i]);
    }
}

static void sb_i32(char *buf, uint32_t *pos, uint32_t cap, int32_t v) {
    if (v < 0) { sb_ch(buf, pos, cap, '-'); sb_u32(buf, pos, cap, (uint32_t)(-(int64_t)v)); }
    else       { sb_u32(buf, pos, cap, (uint32_t)v); }
}

__attribute__((noinline))
static void bt_cmd_status(const S5CoreApi *api, SshServer *srv, int from_shell) {
    S5BtStatus st;
    (void)api->bt_get_status(&st);
    uint32_t p = 0u;
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "bt: enabled=");
    sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), st.enabled);
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " ready=");
    sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), st.ready);
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " scan=");
    sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), st.scanning);
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " adv=");
    sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), st.advertising);
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " addr=");
    sb_mac(s_cmd_out, &p, sizeof(s_cmd_out), st.local_addr);
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " err=");
    sb_i32(s_cmd_out, &p, sizeof(s_cmd_out), st.last_err);
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " tx=");
    sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), st.tx_cmds);
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " rx=");
    sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), st.rx_events);
    sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " found=");
    sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), s_ssh_bt_dev_cnt);
    sb_ch(s_cmd_out, &p, sizeof(s_cmd_out), '\n');
    ssh_send_chan_str(srv, s_cmd_out, 0);
    cmd_finish(srv, from_shell, 0u);
}

__attribute__((noinline))
static void bt_cmd_scan(const S5CoreApi *api, SshServer *srv, const char *arg, int from_shell) {
    char sub[16], mode_s[16];
    const char *ap = arg;
    if (!cmd_next_tok(&ap, sub, sizeof(sub))) {
        ssh_send_chan_str(srv, "ERR usage: bt_scan <start|stop|list|clear> [ble|classic|dual]\n", 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }
    if (cmd_streq(sub, "start")) {
        uint8_t mode = S5_BT_SCAN_MODE_BLE;
        if (cmd_next_tok(&ap, mode_s, sizeof(mode_s))) {
            if (cmd_streq(mode_s, "classic"))   mode = S5_BT_SCAN_MODE_CLASSIC;
            else if (cmd_streq(mode_s, "dual")) mode = S5_BT_SCAN_MODE_DUAL;
        }
        int rc = api->bt_scan_start(1u, 60u, 30u, mode);
        if (rc == 0) s_ssh_bt_scan_started = 1u;
        ssh_send_chan_str(srv, (rc == 0) ? "OK bt_scan started\n" : "ERR bt_scan_start failed\n", rc != 0);
        cmd_finish(srv, from_shell, (rc == 0) ? 0u : 1u);
    } else if (cmd_streq(sub, "stop")) {
        int rc = api->bt_scan_stop();
        if (rc == 0) s_ssh_bt_scan_started = 0u;
        ssh_send_chan_str(srv, (rc == 0) ? "OK bt_scan stopped\n" : "ERR bt_scan_stop failed\n", rc != 0);
        cmd_finish(srv, from_shell, (rc == 0) ? 0u : 1u);
    } else if (cmd_streq(sub, "clear")) {
        for (uint32_t i = 0u; i < SSH_BT_MAX_DEVS; ++i) s_ssh_bt_devs[i].used = 0u;
        s_ssh_bt_dev_cnt = 0u;
        ssh_send_chan_str(srv, "OK bt device cache cleared\n", 0);
        cmd_finish(srv, from_shell, 0u);
    } else if (cmd_streq(sub, "list")) {
        uint32_t shown = 0u;
        for (uint32_t i = 0u; i < SSH_BT_MAX_DEVS; ++i) {
            const SshBtDev *d = &s_ssh_bt_devs[i];
            if (!d->used) continue;
            shown++;
            uint32_t p = 0u;
            sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), shown);
            sb_str(s_cmd_out, &p, sizeof(s_cmd_out), ") ");
            sb_mac(s_cmd_out, &p, sizeof(s_cmd_out), d->addr);
            sb_str(s_cmd_out, &p, sizeof(s_cmd_out), d->is_classic ? " [BR/EDR] rssi=" : " [BLE]    rssi=");
            sb_i32(s_cmd_out, &p, sizeof(s_cmd_out), (int32_t)d->rssi);
            sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "dBm seen=");
            sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), d->seen);
            sb_str(s_cmd_out, &p, sizeof(s_cmd_out), " name=\"");
            sb_str(s_cmd_out, &p, sizeof(s_cmd_out), d->name[0] ? d->name : "(unnamed)");
            sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "\"\n");
            ssh_send_chan_str(srv, s_cmd_out, 0);
        }
        if (shown == 0u) ssh_send_chan_str(srv, "(no bluetooth devices discovered yet)\n", 0);
        cmd_finish(srv, from_shell, 0u);
    } else {
        ssh_send_chan_str(srv, "ERR usage: bt_scan <start|stop|list|clear> [ble|classic|dual]\n", 1);
        cmd_finish(srv, from_shell, 1u);
    }
}

__attribute__((noinline))
static void bt_cmd_adv(const S5CoreApi *api, SshServer *srv, const char *arg, int from_shell) {
    char sub[16], name[S5_BT_ADV_NAME_MAX + 1u];
    const char *ap = arg;
    if (!cmd_next_tok(&ap, sub, sizeof(sub))) {
        ssh_send_chan_str(srv, "ERR usage: bt_adv <start [name]|stop>\n", 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }
    if (cmd_streq(sub, "start")) {
        S5BtStatus st;
        if (api->bt_get_status && api->bt_get_status(&st) == 0 && st.advertising && !s_ssh_bt_adv_started) {
            ssh_send_chan_str(srv, "ERR bt_adv busy (another plugin is advertising)\n", 1);
            cmd_finish(srv, from_shell, 1u);
            return;
        }
        const char *nm = cmd_next_tok(&ap, name, sizeof(name)) ? name : "LumiMod-S5";
        static const uint8_t MFG[4] = { 0xFFu, 0xFFu, 'S', '5' };
        int rc = api->bt_adv_start(nm, MFG, 4u, 200u);
        if (rc == 0) s_ssh_bt_adv_started = 1u;
        ssh_send_chan_str(srv, (rc == 0) ? "OK bt_adv started\n" : "ERR bt_adv_start failed\n", rc != 0);
        cmd_finish(srv, from_shell, (rc == 0) ? 0u : 1u);
    } else if (cmd_streq(sub, "stop")) {
        if (!s_ssh_bt_adv_started) {
            S5BtStatus st;
            if (api->bt_get_status && api->bt_get_status(&st) == 0 && st.advertising) {
                ssh_send_chan_str(srv, "ERR bt_adv owned by another plugin\n", 1);
                cmd_finish(srv, from_shell, 1u);
                return;
            }
        }
        int rc = api->bt_adv_stop();
        if (rc == 0) s_ssh_bt_adv_started = 0u;
        ssh_send_chan_str(srv, (rc == 0) ? "OK bt_adv stopped\n" : "ERR bt_adv_stop failed\n", rc != 0);
        cmd_finish(srv, from_shell, (rc == 0) ? 0u : 1u);
    } else {
        ssh_send_chan_str(srv, "ERR usage: bt_adv <start [name]|stop>\n", 1);
        cmd_finish(srv, from_shell, 1u);
    }
}

__attribute__((noinline))
static void bt_cmd_hci(const S5CoreApi *api, SshServer *srv, const char *arg, int from_shell) {
    char hex[140];
    const char *ap = arg;
    uint8_t pkt[64];
    uint32_t plen = 0u;
    if (!cmd_next_tok(&ap, hex, sizeof(hex)) || !cmd_parse_hex_bytes(hex, pkt, sizeof(pkt), &plen)) {
        ssh_send_chan_str(srv, "ERR usage: bt_hci <H4 hex bytes, e.g. 01030C00>\n", 1);
        cmd_finish(srv, from_shell, 1u);
        return;
    }
    int rc = api->bt_hci_send(pkt, plen);
    ssh_send_chan_str(srv, (rc == 0) ? "OK hci sent\n" : "ERR bt_hci_send failed\n", rc != 0);
    cmd_finish(srv, from_shell, (rc == 0) ? 0u : 1u);
}

__attribute__((noinline))
static void bt_cmd_hci_log(SshServer *srv, const char *arg, int from_shell) {
    char tok[16];
    const char *ap = arg;
    int do_clear = (cmd_next_tok(&ap, tok, sizeof(tok)) && (cmd_streq(tok, "--clear") || cmd_streq(tok, "clear")));
    uint32_t total = (s_ssh_bt_hci_seq < SSH_BT_HCI_RING) ? s_ssh_bt_hci_seq : SSH_BT_HCI_RING;
    if (total == 0u) {
        ssh_send_chan_str(srv, "(no raw HCI events logged)\n", 0);
        cmd_finish(srv, from_shell, 0u);
        return;
    }
    uint32_t start = s_ssh_bt_hci_seq - total;
    for (uint32_t k = 0u; k < total; ++k) {
        const SshBtHciEntry *e = &s_ssh_bt_hci_ring[(start + k) % SSH_BT_HCI_RING];
        uint32_t p = 0u;
        sb_ch(s_cmd_out, &p, sizeof(s_cmd_out), '[');
        sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), e->tick_ms);
        sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "ms] (");
        sb_u32(s_cmd_out, &p, sizeof(s_cmd_out), e->len);
        sb_str(s_cmd_out, &p, sizeof(s_cmd_out), "B) ");
        for (uint32_t i = 0u; i < e->cap_len; ++i) {
            sb_hex2(s_cmd_out, &p, sizeof(s_cmd_out), e->data[i]);
            sb_ch(s_cmd_out, &p, sizeof(s_cmd_out), ' ');
        }
        sb_ch(s_cmd_out, &p, sizeof(s_cmd_out), '\n');
        ssh_send_chan_str(srv, s_cmd_out, 0);
    }
    if (do_clear) s_ssh_bt_hci_seq = 0u;
    cmd_finish(srv, from_shell, 0u);
}

static int s5_ssh_exec_bt(const S5CoreApi *api, SshServer *srv,
                          const char *verb, const char *arg, int from_shell) {
    if (cmd_streq(verb, "bt_on")) {
        char tok[16];
        const char *ap = arg;
        uint32_t fl = (cmd_next_tok(&ap, tok, sizeof(tok)) && cmd_streq(tok, "wmt"))
                      ? S5_BT_FLAG_FORCE_WMT : S5_BT_FLAG_NONE;
        if (s_ssh_bt_power_held) {
            ssh_send_chan_str(srv, "OK bt already enabled\n", 0);
            cmd_finish(srv, from_shell, 0u);
            return 1;
        }
        int rc = api->bt_set_enabled(1, fl);
        if (rc == 0) s_ssh_bt_power_held = 1u;
        ssh_send_chan_str(srv, (rc == 0) ? "OK bt_on sent\n" : "ERR bt_on failed\n", rc != 0);
        cmd_finish(srv, from_shell, (rc == 0) ? 0u : 1u);
        return 1;
    }
    if (cmd_streq(verb, "bt_off")) {
        if (!s_ssh_bt_power_held) {
            S5BtStatus st;
            if (api->bt_get_status && api->bt_get_status(&st) == 0 && st.enabled) {
                ssh_send_chan_str(srv, "ERR bt owned by another plugin\n", 1);
                cmd_finish(srv, from_shell, 1u);
                return 1;
            }
            ssh_send_chan_str(srv, "OK bt already off\n", 0);
            cmd_finish(srv, from_shell, 0u);
            return 1;
        }
        if (s_ssh_bt_scan_started && api->bt_scan_stop) {
            (void)api->bt_scan_stop();
            s_ssh_bt_scan_started = 0u;
        }
        if (s_ssh_bt_adv_started && api->bt_adv_stop) {
            (void)api->bt_adv_stop();
            s_ssh_bt_adv_started = 0u;
        }
        int rc = api->bt_set_enabled(0, S5_BT_FLAG_NONE);
        if (rc == 0) s_ssh_bt_power_held = 0u;
        ssh_send_chan_str(srv, (rc == 0) ? "OK bt_off sent\n" : "ERR bt_off failed\n", rc != 0);
        cmd_finish(srv, from_shell, (rc == 0) ? 0u : 1u);
        return 1;
    }
    if (cmd_streq(verb, "bt_status"))  { bt_cmd_status(api, srv, from_shell); return 1; }
    if (cmd_streq(verb, "bt_scan"))    { bt_cmd_scan(api, srv, arg, from_shell); return 1; }
    if (cmd_streq(verb, "bt_adv"))     { bt_cmd_adv(api, srv, arg, from_shell); return 1; }
    if (cmd_streq(verb, "bt_hci"))     { bt_cmd_hci(api, srv, arg, from_shell); return 1; }
    if (cmd_streq(verb, "bt_hci_log")) { bt_cmd_hci_log(srv, arg, from_shell); return 1; }
    return 0;
}

#endif /* S5_SSH_BT_H */
