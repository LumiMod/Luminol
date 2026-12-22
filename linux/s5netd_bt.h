#ifndef S5NETD_BT_H
#define S5NETD_BT_H

/* ============================================================================
 * s5netd_bt.h — CPU3 Linux MT6630 Direct HCI (/dev/stpbt) & Discovery Engine
 *
 * Included by linux/s5netd.c (zero-glibc static ARMv7 ELF).
 * Verified against DC-S5 V2.9 mtk_stp_bt.ko (BT_open/BT_close/BT_poll) and
 * libbtdrv.so (open("/dev/stpbt", 0x902) + bt_init_script_6630 0xFC79).
 *
 * Zero-Overhead Guarantee:
 *   - Default OFF: s_bt.fd == -1; /dev/stpbt is never opened, 0% CPU, 0 radio.
 *   - On BT_CTRL(0) or ICC_DISABLE: stops scan/adv and close(s_bt.fd), which
 *     automatically triggers kernel mtk_wcn_wmt_func_off(WMTDRV_TYPE_BT).
 * ============================================================================ */

#include <stdint.h>
#include "s5_bt_abi.h"

#define BT_DEV_PATH     "/dev/stpbt"
#define BT_RX_BUF_CAP   1024u

typedef struct {
    int        fd;
    S5BtStatus st;
    uint8_t    rx_buf[BT_RX_BUF_CAP];
    uint32_t   rx_len;
} BtBridgeState;

static BtBridgeState s_bt;
static uint8_t s_rfs2_mounted = 0u;
static uint8_t s_wmt_owned    = 0u;
static uint8_t s_bt_mod_owned = 0u;

static int bt_file_exists(const char *path) {
    int fd = sys_open(path, O_RDONLY | O_CLOEXEC, 0);
    if (fd < 0) return 0;
    (void)sys_close(fd);
    return 1;
}

static void bt_init_state(void) {
    k_memset(&s_bt, 0, (uint32_t)sizeof(s_bt));
    s_bt.fd = -1;
}

static void bt_push_status(volatile uint8_t *shm) {
    (void)shm_push_rx(shm, S5_NET_MSG_BT_STATUS, 0, &s_bt.st, (uint16_t)sizeof(s_bt.st));
}

static int bt_run_helper(const char *path, char *const argv[], int allow_abort) {
    int32_t pid = sys_fork();
    if (pid == 0) {
        /* Defense-in-depth: never leak /dev/mem, /dev/stpbt, /proc/s5_dma, /dev/icc2 or sockets */
        for (int fd = 3; fd < 64; ++fd) (void)sys_close(fd);
        char *envp[2];
        envp[0] = "PATH=/sbin:/usr/sbin:/bin:/usr/bin:/usr/pvc/bin";
        envp[1] = 0;
        (void)sys_execve(path, argv, envp);
        sys_exit(127);
    } else if (pid > 0) {
        int32_t st = -1;
        uint32_t t0 = sys_mono_ms();
        uint32_t timeout_ms = allow_abort ? 8000u : 3500u;
        for (;;) {
            int32_t r = sys_wait4(pid, &st, WNOHANG, 0);
            if (r == pid)
                return ((st & 0x7Fu) == 0 && ((st >> 8) & 0xFFu) == 0) ? 0 : -1;
            if (r < 0 && r != -EINTR)
                return -1;
            if ((sys_mono_ms() - t0) >= timeout_ms || (allow_abort && s5netd_should_stop())) {
                (void)sys_kill(pid, SIGKILL);
                while (sys_wait4(pid, &st, 0, 0) == -EINTR) {}
                return -1;
            }
            s5netd_bump_teardown_ticks();
            sys_sleep_ms(20u);
        }
    }
    return -1;
}

static int bt_write_hci(const uint8_t *pkt, uint32_t len) {
    if (s_bt.fd < 0 || !pkt || len == 0u || len > S5_BT_MAX_HCI_PKT) return -1;
    uint32_t off = 0u;
    int retries = 0;
    while (off < len) {
        int32_t n = sys_write(s_bt.fd, pkt + off, len - off);
        if (n > 0) {
            off += (uint32_t)n;
        } else if ((n == -EAGAIN || n == -EINTR) && retries < 20) {
            retries++;
            sys_sleep_ms(5u);
        } else {
            return -1;
        }
    }
    s_bt.st.tx_cmds++;
    return 0;
}

static int bt_send_cmd(uint16_t opcode, const uint8_t *params, uint8_t plen) {
    uint8_t pkt[260];
    pkt[0] = 0x01u; /* HCI Command H4 indicator */
    pkt[1] = (uint8_t)(opcode & 0xFFu);
    pkt[2] = (uint8_t)((opcode >> 8) & 0xFFu);
    pkt[3] = plen;
    if (plen > 0u && params) k_memcpy(pkt + 4, params, plen);
    return bt_write_hci(pkt, 4u + (uint32_t)plen);
}

static void bt_close_dev(volatile uint8_t *shm, int notify) {
    if (s_bt.fd >= 0) {
        if (s_bt.st.scanning) {
            uint8_t dis[2] = { 0x00u, 0x00u };
            bt_send_cmd(0x200Cu, dis, 2u); /* HCI_LE_Set_Scan_Enable(0) */
            bt_send_cmd(0x0402u, 0, 0u);   /* HCI_Inquiry_Cancel */
        }
        if (s_bt.st.advertising) {
            uint8_t dis = 0x00u;
            bt_send_cmd(0x200Au, &dis, 1u); /* HCI_LE_Set_Advertising_Enable(0) */
        }
        (void)sys_close(s_bt.fd);
        s_bt.fd = -1;
    }
    s_bt.rx_len         = 0u;
    s_bt.st.enabled     = 0u;
    s_bt.st.ready       = 0u;
    s_bt.st.scanning    = 0u;
    s_bt.st.advertising = 0u;
    if (notify && shm) bt_push_status(shm);
}

static void bt_poll_read(volatile uint8_t *shm);
static uint16_t s_bt_wait_opc  = 0u;
static uint8_t  s_bt_wait_done = 0u;

static int bt_send_cmd_wait(volatile uint8_t *shm, uint16_t opcode,
                            const uint8_t *params, uint8_t plen, uint32_t timeout_ms) {
    s_bt_wait_opc  = opcode;
    s_bt_wait_done = 0u;
    int rc = bt_send_cmd(opcode, params, plen);
    if (rc != 0) {
        s_bt_wait_opc = 0u;
        return rc;
    }
    uint32_t t0 = sys_mono_ms();
    int err = 0;
    while (!s_bt_wait_done && s_bt.fd >= 0 && (sys_mono_ms() - t0) < timeout_ms) {
        if (s5netd_should_stop()) { err = -1; break; }
        struct linux_pollfd pfd;
        pfd.fd = s_bt.fd; pfd.events = POLLIN; pfd.revents = 0;
        int32_t pr = sys_poll(&pfd, 1u, 15);
        if (pr > 0) {
            if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) { err = -1; break; }
            if (pfd.revents & POLLIN) bt_poll_read(shm);
        }
    }
    s_bt_wait_opc = 0u;
    if (err != 0 || s_bt.fd < 0 || !s_bt_wait_done) return -1;
    return 0;
}

static void bt_ensure_rfs2(void) {
    if (bt_file_exists("/lib/firmware/mt6630_patch_e3_0_hdr.bin")) return;
    /* Mount rfs2 directly instead of running /etc/init.d/netstart so we NEVER
     * spawn Panasonic's stock /usr/pvc/bin/net daemon behind RTOS's back! */
    char *av_mnt[8] = {
        "/bin/mount", "-t", "squashfs", "-n", "-r", "/dev/mtdblock1", "/mnt/rfs2", 0
    };
    bt_run_helper("/bin/mount", av_mnt, 1);
    sys_sleep_ms(100u);
    if (bt_file_exists("/lib/firmware/mt6630_patch_e3_0_hdr.bin"))
        s_rfs2_mounted = 1u;
}

static void bt_ensure_wmt_loaded(void) {
    if (bt_file_exists("/dev/wmtWifi")) return;
    bt_ensure_rfs2();
    char *av_net[2] = { "/etc/init.d/netdevstart", 0 };
    bt_run_helper("/etc/init.d/netdevstart", av_net, 1);
    sys_sleep_ms(300u);
    if (bt_file_exists("/dev/wmtWifi"))
        s_wmt_owned = 1u;
}

static void bt_open_dev(volatile uint8_t *shm, uint8_t flags) {
    if (s_bt.fd >= 0 && s_bt.st.ready) {
        bt_push_status(shm);
        return;
    }
    bt_close_dev(shm, 0);
    s_bt.st.enabled  = 1u;
    s_bt.st.last_err = S5_BT_ERR_NONE;

    /* Exact open flags verified from libbtdrv.so @ 0x416b566c: O_RDWR | O_NOCTTY | O_NONBLOCK */
    int fd = sys_open(BT_DEV_PATH, O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC, 0);
    if (fd < 0 && (flags & S5_BT_FLAG_FORCE_WMT)) {
        /* When FORCE_WMT is requested, bring up WMT BEFORE modprobe mtk_stp_bt */
        bt_ensure_wmt_loaded();
        int had_mod = bt_file_exists("/sys/module/mtk_stp_bt/initstate");
        char *av_mp[3] = { "/sbin/modprobe", "mtk_stp_bt", 0 };
        bt_run_helper("/sbin/modprobe", av_mp, 1);
        sys_sleep_ms(150u);
        if (!had_mod && bt_file_exists("/sys/module/mtk_stp_bt/initstate"))
            s_bt_mod_owned = 1u;
        fd = sys_open(BT_DEV_PATH, O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC, 0);
    } else if (fd < 0 && (fd == -ENOENT || fd == -ENODEV || fd == -ENXIO)) {
        int had_mod = bt_file_exists("/sys/module/mtk_stp_bt/initstate");
        char *av_mp[3] = { "/sbin/modprobe", "mtk_stp_bt", 0 };
        bt_run_helper("/sbin/modprobe", av_mp, 1);
        sys_sleep_ms(150u);
        if (!had_mod && bt_file_exists("/sys/module/mtk_stp_bt/initstate"))
            s_bt_mod_owned = 1u;
        fd = sys_open(BT_DEV_PATH, O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC, 0);
    }
    if (fd < 0) {
        s_bt.st.enabled  = 0u;
        s_bt.st.ready    = 0u;
        s_bt.st.last_err = (fd == -EBUSY) ? S5_BT_ERR_BUSY : S5_BT_ERR_OPEN_STPBT;
        bt_push_status(shm);
        return;
    }

    s_bt.fd = fd;
    s_bt.rx_len = 0u;

    /* MT6630 GORM init (libbtdrv.so bt_init_script_6630: 0xFC79 radio cfg) + standard HCI init,
     * paced by HCI Command Complete (0x0E) to obey controller Num_HCI_Command_Packets flow control. */
    static const uint8_t MTK_RADIO_6630[6] = { 0x06u, 0x05u, 0x07u, 0x03u, 0x40u, 0x1Fu };
    static const uint8_t EVT_MASK[8]       = { 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0x3Fu };
    static const uint8_t LE_EVT_MASK[8]    = { 0x1Fu, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u };

    int hci_rc = 0;
    (void)bt_send_cmd_wait(shm, 0xFC79u, MTK_RADIO_6630, 6u, 250u);    /* MT6630 vendor radio cfg (best-effort) */
    hci_rc |= bt_send_cmd_wait(shm, 0x0C03u, 0, 0u, 300u);             /* HCI_Reset */
    hci_rc |= bt_send_cmd_wait(shm, 0x0C01u, EVT_MASK, 8u, 200u);      /* HCI_Set_Event_Mask */
    hci_rc |= bt_send_cmd_wait(shm, 0x2001u, LE_EVT_MASK, 8u, 200u);   /* HCI_LE_Set_Event_Mask */
    hci_rc |= bt_send_cmd_wait(shm, 0x2002u, 0, 0u, 200u);             /* HCI_LE_Read_Buffer_Size */
    hci_rc |= bt_send_cmd_wait(shm, 0x1009u, 0, 0u, 200u);             /* HCI_Read_BD_ADDR */
    if (hci_rc != 0 || s_bt.fd < 0) {
        if (s_bt.fd >= 0) (void)sys_close(s_bt.fd);
        s_bt.fd = -1;
        s_bt.st.enabled  = 0u;
        s_bt.st.ready    = 0u;
        s_bt.st.last_err = S5_BT_ERR_INIT_HCI;
        bt_push_status(shm);
        return;
    }

    s_bt.st.ready    = 1u;
    s_bt.st.last_err = S5_BT_ERR_NONE;
    bt_push_status(shm);
}

static uint16_t bt_ms_to_units625(uint16_t ms, uint16_t min_u, uint16_t max_u) {
    uint32_t u = ((uint32_t)ms * 8u) / 5u;
    if (u < min_u) u = min_u;
    if (u > max_u) u = max_u;
    return (uint16_t)u;
}

static void bt_handle_scan_cfg(volatile uint8_t *shm, const S5BtScanCfg *cfg) {
    if (s_bt.fd < 0 || !s_bt.st.ready) {
        bt_push_status(shm);
        return;
    }
    if (!cfg->enable) {
        uint8_t dis[2] = { 0x00u, 0x00u };
        bt_send_cmd(0x200Cu, dis, 2u); /* HCI_LE_Set_Scan_Enable(0) */
        if (s_bt.st.scan_mode != S5_BT_SCAN_MODE_BLE)
            bt_send_cmd(0x0402u, 0, 0u); /* HCI_Inquiry_Cancel */
        s_bt.st.scanning = 0u;
        bt_push_status(shm);
        return;
    }

    if (cfg->mode > S5_BT_SCAN_MODE_DUAL) {
        bt_push_status(shm);
        return;
    }
    if (cfg->mode == S5_BT_SCAN_MODE_BLE || cfg->mode == S5_BT_SCAN_MODE_DUAL) {
        uint8_t dis[2] = { 0x00u, 0x00u };
        bt_send_cmd(0x200Cu, dis, 2u);
        uint16_t iv = bt_ms_to_units625(cfg->interval_ms ? cfg->interval_ms : 60u, 0x0010u, 0x4000u);
        uint16_t wn = bt_ms_to_units625(cfg->window_ms ? cfg->window_ms : 30u, 0x0010u, iv);
        uint8_t sp[7];
        sp[0] = cfg->active ? 0x01u : 0x00u;
        sp[1] = (uint8_t)(iv & 0xFFu);
        sp[2] = (uint8_t)(iv >> 8);
        sp[3] = (uint8_t)(wn & 0xFFu);
        sp[4] = (uint8_t)(wn >> 8);
        sp[5] = 0x00u; /* Public own address */
        sp[6] = 0x00u; /* Accept all advertisements */
        bt_send_cmd(0x200Bu, sp, 7u);  /* HCI_LE_Set_Scan_Parameters */
        uint8_t en[2] = { 0x01u, cfg->filter_dup ? 0x01u : 0x00u };
        bt_send_cmd(0x200Cu, en, 2u);  /* HCI_LE_Set_Scan_Enable(1) */
    }
    if (cfg->mode == S5_BT_SCAN_MODE_CLASSIC || cfg->mode == S5_BT_SCAN_MODE_DUAL) {
        uint8_t im = 0x02u; /* Extended Inquiry Result (EIR) */
        bt_send_cmd(0x0C45u, &im, 1u); /* HCI_Write_Inquiry_Mode */
        uint8_t inq[5] = { 0x33u, 0x8Bu, 0x9Eu, 0x08u, 0x00u }; /* GIAC LAP, ~10.24s, unlimited */
        bt_send_cmd(0x0401u, inq, 5u); /* HCI_Inquiry */
    }
    s_bt.st.scanning  = 1u;
    s_bt.st.scan_mode = cfg->mode;
    bt_push_status(shm);
}

static void bt_handle_adv_raw(volatile uint8_t *shm, const S5BtAdvRawCfg *cfg) {
    if (s_bt.fd < 0 || !s_bt.st.ready) {
        bt_push_status(shm);
        return;
    }
    uint8_t dis = 0x00u;
    (void)bt_send_cmd_wait(shm, 0x200Au, &dis, 1u, 150u); /* Disable before updating */
    if (!cfg->enable) {
        s_bt.st.advertising = 0u;
        bt_push_status(shm);
        return;
    }

    uint16_t iv = bt_ms_to_units625(cfg->interval_ms ? cfg->interval_ms : 150u, 0x0020u, 0x4000u);
    uint8_t ap[15];
    k_memset(ap, 0, sizeof(ap));
    ap[0]  = (uint8_t)(iv & 0xFFu);
    ap[1]  = (uint8_t)(iv >> 8);
    ap[2]  = (uint8_t)(iv & 0xFFu);
    ap[3]  = (uint8_t)(iv >> 8);
    ap[4]  = cfg->connectable ? 0x00u : 0x03u; /* ADV_IND or ADV_NONCONN_IND */
    ap[13] = 0x07u;                            /* Channels 37, 38, 39 */
    (void)bt_send_cmd_wait(shm, 0x2006u, ap, 15u, 150u); /* HCI_LE_Set_Advertising_Parameters */

    uint8_t ad[32];
    k_memset(ad, 0, sizeof(ad));
    uint8_t alen = (cfg->adv_len > 31u) ? 31u : cfg->adv_len;
    ad[0] = alen;
    if (alen > 0u) k_memcpy(ad + 1, cfg->adv_data, alen);
    (void)bt_send_cmd_wait(shm, 0x2008u, ad, 32u, 150u); /* HCI_LE_Set_Advertising_Data */

    uint8_t sr[32];
    k_memset(sr, 0, sizeof(sr));
    uint8_t slen = (cfg->scan_rsp_len > 31u) ? 31u : cfg->scan_rsp_len;
    sr[0] = slen;
    if (slen > 0u) k_memcpy(sr + 1, cfg->scan_rsp_data, slen);
    (void)bt_send_cmd_wait(shm, 0x2009u, sr, 32u, 150u); /* HCI_LE_Set_Scan_Response_Data */

    uint8_t en = 0x01u;
    (void)bt_send_cmd_wait(shm, 0x200Au, &en, 1u, 150u); /* HCI_LE_Set_Advertising_Enable(1) */
    s_bt.st.advertising = 1u;
    bt_push_status(shm);
}

/* Parse BLE AD or Classic EIR LTV records for Local Name (0x09 Complete / 0x08 Shortened) */
static void bt_extract_ad_name(const uint8_t *ad, uint32_t ad_len, char *out, uint32_t cap) {
    if (cap == 0u) return;
    out[0] = '\0';
    uint32_t off = 0u;
    while (off < ad_len) {
        uint8_t elen = ad[off];
        if (elen == 0u || off + 1u + elen > ad_len) break;
        uint8_t etype = ad[off + 1u];
        if (etype == 0x09u || (etype == 0x08u && out[0] == '\0')) {
            uint32_t n = (uint32_t)(elen - 1u);
            if (n >= cap) n = cap - 1u;
            for (uint32_t i = 0u; i < n; ++i) {
                uint8_t c = ad[off + 2u + i];
                out[i] = (c >= 32u && c < 127u) ? (char)c : '?';
            }
            out[n] = '\0';
            if (etype == 0x09u) return;
        }
        off += 1u + (uint32_t)elen;
    }
}

static void bt_parse_hci_event(volatile uint8_t *shm, const uint8_t *pkt, uint32_t plen) {
    if (plen < 3u || pkt[0] != 0x04u) return;
    uint8_t evt = pkt[1];
    uint8_t elen = pkt[2];
    if (3u + (uint32_t)elen > plen) return;
    const uint8_t *p = pkt + 3;

    /* Command Complete (0x0E) -> wake bt_send_cmd_wait + capture Read_BD_ADDR (0x1009) */
    if (evt == 0x0Eu && elen >= 4u) {
        uint16_t opc = (uint16_t)p[1] | ((uint16_t)p[2] << 8);
        if (s_bt_wait_opc != 0u && opc == s_bt_wait_opc)
            s_bt_wait_done = 1u;
        if (opc == 0x1009u && elen >= 10u && p[3] == 0x00u) {
            for (uint32_t i = 0u; i < 6u; ++i) s_bt.st.local_addr[i] = p[4u + (5u - i)];
            bt_push_status(shm);
        }
        return;
    }
    /* Command Status (0x0F) -> wake bt_send_cmd_wait if controller replies with status */
    if (evt == 0x0Fu && elen >= 4u) {
        uint16_t opc = (uint16_t)p[2] | ((uint16_t)p[3] << 8);
        if (s_bt_wait_opc != 0u && opc == s_bt_wait_opc)
            s_bt_wait_done = 1u;
        return;
    }

    /* Classic Inquiry Complete (0x01) */
    if (evt == 0x01u) {
        if (s_bt.st.scan_mode == S5_BT_SCAN_MODE_CLASSIC) {
            s_bt.st.scanning = 0u;
            bt_push_status(shm);
        }
        return;
    }

    /* BLE LE Meta Event (0x3E), Subevent 0x01 / 0x0A (LE Connection Complete):
     * controller automatically stops advertising when a peripheral link connects. */
    if (evt == 0x3Eu && elen >= 2u && (p[0] == 0x01u || p[0] == 0x0Au) && p[1] == 0x00u) {
        if (s_bt.st.advertising) {
            s_bt.st.advertising = 0u;
            bt_push_status(shm);
        }
        return;
    }

    /* BLE LE Meta Event (0x3E), Subevent 0x02 (LE Advertising Report) */
    if (evt == 0x3Eu && elen >= 2u && p[0] == 0x02u) {
        uint8_t nrep = p[1];
        uint32_t off = 2u;
        for (uint8_t r = 0u; r < nrep && off + 9u < elen; ++r) {
            uint8_t ev_type   = p[off + 0u];
            uint8_t addr_type = p[off + 1u];
            const uint8_t *bd = p + off + 2u;
            uint8_t dlen      = p[off + 8u];
            if (off + 9u + (uint32_t)dlen + 1u > elen) break;

            S5BtAdvReport rep;
            k_memset(&rep, 0, sizeof(rep));
            for (uint32_t i = 0u; i < 6u; ++i) rep.addr[i] = bd[5u - i]; /* MSB-first */
            rep.addr_type  = addr_type;
            rep.ev_type    = ev_type;
            rep.rssi       = (int8_t)p[off + 9u + dlen];
            rep.is_classic = 0u;
            uint8_t cpy = (dlen > S5_BT_REPORT_RAW_MAX) ? S5_BT_REPORT_RAW_MAX : dlen;
            rep.raw_len = cpy;
            if (cpy > 0u) k_memcpy(rep.raw_data, p + off + 9u, cpy);
            bt_extract_ad_name(p + off + 9u, dlen, rep.name, sizeof(rep.name));
            (void)shm_push_rx(shm, S5_NET_MSG_BT_ADV_EV, 0, &rep, (uint16_t)sizeof(rep));
            off += 10u + (uint32_t)dlen;
        }
        return;
    }

    /* Classic Extended Inquiry Result (0x2F): 1B num_resp(1) + 6B BD + 1B PSRM + 1B rsv + 3B CoD + 2B clk + 1B rssi + 240B EIR */
    if (evt == 0x2Fu && elen >= 15u && p[0] >= 1u) {
        S5BtAdvReport rep;
        k_memset(&rep, 0, sizeof(rep));
        for (uint32_t i = 0u; i < 6u; ++i) rep.addr[i] = p[1u + (5u - i)];
        rep.ev_type    = 0x2Fu;
        rep.rssi       = (int8_t)p[14u];
        rep.is_classic = 1u;
        uint32_t eir_len = (uint32_t)elen - 15u;
        uint8_t cpy = (eir_len > S5_BT_REPORT_RAW_MAX) ? S5_BT_REPORT_RAW_MAX : (uint8_t)eir_len;
        rep.raw_len = cpy;
        if (cpy > 0u) k_memcpy(rep.raw_data, p + 15u, cpy);
        bt_extract_ad_name(p + 15u, eir_len, rep.name, sizeof(rep.name));
        (void)shm_push_rx(shm, S5_NET_MSG_BT_ADV_EV, 0, &rep, (uint16_t)sizeof(rep));
        return;
    }

    /* Classic Inquiry Result with RSSI (0x22): 1B num_resp + n*(6B BD + 1B PSRM + 1B rsv + 3B CoD + 2B clk + 1B rssi) */
    if (evt == 0x22u && elen >= 15u) {
        uint8_t nrep = p[0];
        uint32_t off = 1u;
        for (uint8_t r = 0u; r < nrep && off + 14u <= elen; ++r) {
            S5BtAdvReport rep;
            k_memset(&rep, 0, sizeof(rep));
            for (uint32_t i = 0u; i < 6u; ++i) rep.addr[i] = p[off + (5u - i)];
            rep.ev_type    = 0x22u;
            rep.rssi       = (int8_t)p[off + 13u];
            rep.is_classic = 1u;
            (void)shm_push_rx(shm, S5_NET_MSG_BT_ADV_EV, 0, &rep, (uint16_t)sizeof(rep));
            off += 14u;
        }
    }
}

static void bt_poll_read(volatile uint8_t *shm) {
    if (s_bt.fd < 0) return;
    uint32_t space = BT_RX_BUF_CAP - s_bt.rx_len;
    if (space == 0u) { s_bt.rx_len = 0u; space = BT_RX_BUF_CAP; }
    int32_t nr = sys_read(s_bt.fd, s_bt.rx_buf + s_bt.rx_len, space);
    if (nr <= 0) {
        if (nr != -EAGAIN && nr != -EINTR && nr < 0) {
            s_bt.st.last_err = nr;
            bt_close_dev(shm, 1);
        }
        return;
    }
    s_bt.rx_len += (uint32_t)nr;

    /* Reassemble & dispatch complete HCI H4 packets */
    while (s_bt.rx_len > 0u) {
        uint8_t h4 = s_bt.rx_buf[0];
        uint32_t pkt_len = 0u;
        if (h4 == 0x04u) {
            if (s_bt.rx_len < 3u) break;
            pkt_len = 3u + (uint32_t)s_bt.rx_buf[2];
        } else if (h4 == 0x02u) {
            if (s_bt.rx_len < 5u) break;
            uint32_t dlen = (uint32_t)s_bt.rx_buf[3] | ((uint32_t)s_bt.rx_buf[4] << 8);
            pkt_len = 5u + dlen;
        } else if (h4 == 0x03u) {
            if (s_bt.rx_len < 4u) break;
            pkt_len = 4u + (uint32_t)s_bt.rx_buf[3];
        } else {
            /* Resync unknown leading byte */
            s_bt.rx_len--;
            if (s_bt.rx_len > 0u) k_memmove(s_bt.rx_buf, s_bt.rx_buf + 1, s_bt.rx_len);
            continue;
        }
        if (pkt_len > BT_RX_BUF_CAP) { s_bt.rx_len = 0u; break; }
        if (s_bt.rx_len < pkt_len) break;

        if (pkt_len <= S5_BT_MAX_HCI_PKT && shm) {
            if (shm_push_rx(shm, S5_NET_MSG_BT_HCI_RX, 0, s_bt.rx_buf, (uint16_t)pkt_len) != 0)
                break; /* Keep packet in rx_buf until RTOS drains RX ring */
        }
        s_bt.st.rx_events++;
        bt_parse_hci_event(shm, s_bt.rx_buf, pkt_len);

        uint32_t rem = s_bt.rx_len - pkt_len;
        if (rem > 0u) k_memmove(s_bt.rx_buf, s_bt.rx_buf + pkt_len, rem);
        s_bt.rx_len = rem;
    }
}

static int bt_handle_rtos_frame(volatile uint8_t *shm, const S5NetFrameHdr *fh, const uint8_t *payload) {
    if (fh->type == S5_NET_MSG_BT_CTRL && fh->len >= sizeof(S5BtCtrlReq)) {
        S5BtCtrlReq req;
        k_memcpy(&req, payload, sizeof(req));
        if (req.enable) bt_open_dev(shm, req.flags);
        else            bt_close_dev(shm, 1);
        return 1;
    }
    if (fh->type == S5_NET_MSG_BT_HCI_TX && fh->len > 0u && fh->len <= S5_BT_MAX_HCI_PKT) {
        (void)bt_write_hci(payload, fh->len);
        return 1;
    }
    if (fh->type == S5_NET_MSG_BT_SCAN_CFG && fh->len >= sizeof(S5BtScanCfg)) {
        S5BtScanCfg cfg;
        k_memcpy(&cfg, payload, sizeof(cfg));
        bt_handle_scan_cfg(shm, &cfg);
        return 1;
    }
    if (fh->type == S5_NET_MSG_BT_ADV_RAW && fh->len >= sizeof(S5BtAdvRawCfg)) {
        S5BtAdvRawCfg cfg;
        k_memcpy(&cfg, payload, sizeof(cfg));
        bt_handle_adv_raw(shm, &cfg);
        return 1;
    }
    return 0;
}

#endif /* S5NETD_BT_H */
