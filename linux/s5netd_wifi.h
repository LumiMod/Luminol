#ifndef S5NETD_WIFI_H
#define S5NETD_WIFI_H

/* ============================================================================
 * s5netd_wifi.h — CPU3 Linux Standalone MT6630 Wi-Fi AP Controller (WIFI_CTRL)
 *
 * Brings up an isolated WPA2-PSK AP on `ap0` (default 192.168.54.1/24) via
 * Panasonic's stock MT6630 driver (`/dev/wmtWifi` <- "1" then "A"),
 * `/usr/pvc/bin/hostapd`, and `/usr/sbin/dhcpd`, WITHOUT starting Panasonic's
 * stock `lighttpd` (port 80/443 free for plugins) or `mtkbt` (`/dev/stpbt` free
 * for s5_bt!).
 *
 * Safety & Zero-Interference Guarantees:
 *   - Never touches stock Wi-Fi unless explicitly requested via WIFI_CTRL(AP).
 *   - Validates SSID & PSK strictly to printable ASCII (rejects CR/LF/ctrl)
 *     and uses direct fork+execve (zero shell invocation -> zero injection).
 *   - On WIFI_CTRL(STOP) or ICC_DISABLE, tears down ONLY the AP started by us.
 * ============================================================================ */

#include <stdint.h>
#include "s5_net_abi.h"

#define S5_WIFI_HOSTAPD_CONF      "/tmp/s5_hostapd.conf"
#define S5_WIFI_HOSTAPD_PID       "/tmp/s5_hostapd.pid"
#define S5_WIFI_HOSTAPD_ENT       "/tmp/s5_hapd.ent"
#define S5_WIFI_HOSTAPD_SAE_BIN   "/usr/pvc/bin/hostapd_sae"
#define S5_WIFI_SAE_KO_PATH       "/usr/pvc/bin/s5_sae.ko"
#define S5_WIFI_SAE_SYSFS         "/sys/module/s5_sae/initstate"
#define S5_WIFI_DHCPD_CONF        "/tmp/s5_dhcpd.conf"
#define S5_WIFI_DHCPD_LEASES      "/tmp/s5_dhcpd.leases"
#define S5_WIFI_DHCPD_PID         "/tmp/s5_dhcpd.pid"

static uint8_t  s_wifi_ap_owned = 0u;

static void wifi_append_str(char *buf, uint32_t *pos, uint32_t cap, const char *s) {
    while (s && *s && *pos + 1u < cap) buf[(*pos)++] = *s++;
    if (cap > 0u) buf[*pos] = '\0';
}

static void wifi_append_u32(char *buf, uint32_t *pos, uint32_t cap, uint32_t v) {
    char tmp[12];
    uint32_t n = 0u;
    if (v == 0u) {
        if (*pos + 1u < cap) { buf[(*pos)++] = '0'; buf[*pos] = '\0'; }
        return;
    }
    while (v > 0u && n < sizeof(tmp)) { tmp[n++] = (char)('0' + (v % 10u)); v /= 10u; }
    while (n > 0u && *pos + 1u < cap) { buf[(*pos)++] = tmp[--n]; }
    if (cap > 0u) buf[*pos] = '\0';
}

static void wifi_append_ipv4(char *buf, uint32_t *pos, uint32_t cap, uint32_t ip_be, uint8_t last_octet) {
    const uint8_t *b = (const uint8_t *)&ip_be;
    wifi_append_u32(buf, pos, cap, b[0]); wifi_append_str(buf, pos, cap, ".");
    wifi_append_u32(buf, pos, cap, b[1]); wifi_append_str(buf, pos, cap, ".");
    wifi_append_u32(buf, pos, cap, b[2]); wifi_append_str(buf, pos, cap, ".");
    wifi_append_u32(buf, pos, cap, last_octet);
}

static int wifi_valid_ascii(const char *s, uint32_t min_len, uint32_t max_len) {
    uint32_t n = 0u;
    while (n < max_len && s[n] != '\0') {
        uint8_t c = (uint8_t)s[n];
        if (c < 0x20u || c > 0x7Eu) return 0;
        n++;
    }
    if (n == max_len && s[n] != '\0') return 0;
    return (n >= min_len && n <= max_len) ? 1 : 0;
}

static int wifi_write_file_mode(const char *path, const char *data, uint32_t len, int mode) {
    int fd = sys_open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
    if (fd < 0) return -1;
    uint32_t off = 0u;
    while (off < len) {
        int32_t n = sys_write(fd, data + off, len - off);
        if (n <= 0) { (void)sys_close(fd); return -1; }
        off += (uint32_t)n;
    }
    (void)sys_close(fd);
    return 0;
}

static int wifi_write_file(const char *path, const char *data, uint32_t len) {
    return wifi_write_file_mode(path, data, len, 0644);
}

static void wifi_write_wmt(const char *cmd, uint32_t len) {
    int fd = sys_open("/dev/wmtWifi", O_WRONLY | O_CLOEXEC, 0);
    if (fd >= 0) {
        (void)sys_write(fd, cmd, len);
        (void)sys_close(fd);
    }
}

/* Wait up to max_ms for a Linux netdev (wlan0 / ap0) to appear via SIOCGIFFLAGS */
static int wifi_wait_iface(const char *ifname, uint32_t max_ms) {
    int s = sys_socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (s < 0) return 0;
    int found = 0;
    for (uint32_t waited = 0u; waited <= max_ms; waited += 100u) {
        if (s5netd_should_stop()) break;
        struct linux_ifreq ifr;
        k_memset(&ifr, 0, sizeof(ifr));
        k_strncpy(ifr.ifr_name, ifname, sizeof(ifr.ifr_name));
        if (sys_ioctl(s, SIOCGIFFLAGS, &ifr) >= 0) {
            found = 1;
            break;
        }
        sys_sleep_ms(100u);
    }
    (void)sys_close(s);
    return found;
}

/* Replicates Panasonic libnetutil.so @ 0x414b21fc (NETUTIL_StartNetDvice):
 * /lib/firmware/WIFI is a symlink -> /tmp/mediatek/WIFI. When stock Wi-Fi/BT
 * was never enabled, /tmp/mediatek/WIFI does not exist, causing wlan_gen3.ko's
 * glLoadNvram() to fail and preventing wlan0/ap0 creation. */
static void wifi_ensure_nvram(void) {
    if (bt_file_exists("/tmp/mediatek/WIFI")) return;
    bt_ensure_rfs2();
    int src = sys_open("/lib/firmware/WIFI_org", O_RDONLY | O_CLOEXEC, 0);
    if (src < 0) return;
    uint8_t nv[1024];
    int32_t n = sys_read(src, nv, sizeof(nv));
    (void)sys_close(src);
    if (n <= 0) return;
    if (n > 0xCA) nv[0xCA] = 1u; /* Channel-list valid flag (libnetutil.so @ 0x414b227c) */
    (void)sys_mkdir("/tmp/mediatek", 0755);
    (void)wifi_write_file("/tmp/mediatek/WIFI", (const char *)nv, (uint32_t)n);
}

static int32_t wifi_read_pidfile(const char *pid_path) {
    int fd = sys_open(pid_path, O_RDONLY | O_CLOEXEC, 0);
    if (fd < 0) return 0;
    char buf[24];
    int32_t n = sys_read(fd, buf, sizeof(buf) - 1u);
    (void)sys_close(fd);
    if (n <= 0) return 0;
    buf[n] = '\0';
    int32_t pid = 0;
    for (int32_t i = 0; i < n; ++i) {
        if (buf[i] >= '0' && buf[i] <= '9') pid = pid * 10 + (buf[i] - '0');
        else break;
    }
    return (pid > 1) ? pid : 0;
}

static void wifi_kill_pidfile(const char *pid_path) {
    int32_t pid = wifi_read_pidfile(pid_path);
    if (pid > 1) {
        (void)sys_kill(pid, SIGTERM);
        for (int i = 0; i < 6; ++i) {
            if (sys_kill(pid, 0) != 0) break;
            s5netd_bump_teardown_ticks();
            sys_sleep_ms(30u);
        }
        if (sys_kill(pid, 0) == 0) {
            (void)sys_kill(pid, SIGKILL);
            for (int i = 0; i < 5; ++i) {
                if (sys_kill(pid, 0) != 0) break;
                s5netd_bump_teardown_ticks();
                sys_sleep_ms(20u);
            }
        }
    }
    (void)sys_unlink(pid_path);
}

static int wifi_pidfile_alive(const char *pid_path) {
    int32_t pid = wifi_read_pidfile(pid_path);
    if (pid <= 1) return 0;
    return (sys_kill(pid, 0) == 0) ? 1 : 0;
}

static int wifi_ensure_sae_module(void) {
    if (bt_file_exists(S5_WIFI_SAE_SYSFS)) return 1;
    char *av_ins[3] = { "/sbin/insmod", S5_WIFI_SAE_KO_PATH, 0 };
    bt_run_helper("/sbin/insmod", av_ins, 1);
    sys_sleep_ms(50u);
    return bt_file_exists(S5_WIFI_SAE_SYSFS);
}

static int wifi_unload_sae_module(void) {
    if (!bt_file_exists(S5_WIFI_SAE_SYSFS)) return 0;
    char *av_rm[3] = { "/sbin/rmmod", "s5_sae", 0 };
    (void)bt_run_helper("/sbin/rmmod", av_rm, 0);
    return bt_file_exists(S5_WIFI_SAE_SYSFS) ? -1 : 0;
}

/* Full stock-symmetric MT6630 teardown on session exit (ICC_DISABLE):
 * Mirrors /etc/init.d/wifidevstop + btdevstop + netdevstop BEFORE RTOS cuts
 * s5_fw_wlan_pwr_rail(0), so subsequently opening stock Panasonic Wi-Fi finds
 * Linux & MT6630 in pristine cold-boot state with zero driver/WMT deadlock. */
static void wifi_wmt_full_teardown(void) {
    if (s_bt_mod_owned) {
        char *av_rmbt[4] = { "/sbin/modprobe", "-r", "mtk_stp_bt", 0 };
        if (bt_run_helper("/sbin/modprobe", av_rmbt, 0) == 0)
            s_bt_mod_owned = 0u;
    }
    if (s_wmt_owned) {
        char *av_wdown[4] = { "/sbin/ifconfig", "wlan0", "down", 0 };
        (void)bt_run_helper("/sbin/ifconfig", av_wdown, 0);
        wifi_write_wmt("0", 1u);
        s5netd_bump_teardown_ticks();
        sys_sleep_ms(150u);
        s5netd_bump_teardown_ticks();
        char *av_stop[2] = { "/etc/init.d/netdevstop", 0 };
        if (bt_run_helper("/etc/init.d/netdevstop", av_stop, 0) == 0 &&
            !bt_file_exists(S5_WIFI_SAE_SYSFS)) {
            s_wmt_owned = 0u;
        }
    }
    if (s_rfs2_mounted) {
        char *av_umnt[3] = { "/bin/umount", "/mnt/rfs2", 0 };
        if (bt_run_helper("/bin/umount", av_umnt, 0) == 0 || !bt_file_exists("/mnt/rfs2/lib"))
            s_rfs2_mounted = 0u;
    }
}

static uint8_t wifi_sanitize_5g_ch(uint8_t ch) {
    switch (ch) {
        case 36u: case 40u: case 44u: case 48u:
        case 149u: case 153u: case 157u: case 161u:
            return ch;
        default:
            return 36u;
    }
}

/* band_mode: 2 = 5GHz VHT80 (UNII-1/3), 1 = 5GHz 11n, 0 = 2.4GHz HT20 */
static void wifi_write_hostapd_conf(char *conf, uint32_t cap, uint8_t ch,
                                    int band_mode, const char *ssid, const char *psk,
                                    int has_psk, int use_sae, uint32_t *out_pos) {
    uint32_t pos = 0u;
    wifi_append_str(conf, &pos, cap,
        "interface=ap0\n"
        "driver=nl80211\n");
    if (band_mode >= 1) {
        uint8_t c5 = wifi_sanitize_5g_ch(ch);
        uint8_t seg0 = (c5 >= 149u) ? 155u : 42u;
        int ht_plus = (c5 == 36u || c5 == 44u || c5 == 149u || c5 == 157u);
        /* Omit country_code=US: DC-S5 has no /sbin/crda so NL80211_CMD_REQ_SET_REG
         * blocks hostapd in HAPD_IFACE_COUNTRY_UPDATE; s5_sae.ko unlocks UNII-1/3
         * non-DFS 5GHz channels and VHT80 directly on wiphy->bands[1]. */
        wifi_append_str(conf, &pos, cap,
            "hw_mode=a\n"
            "ieee80211n=1\n"
            "wmm_enabled=1\n"
            "auth_algs=1\n");
        if (band_mode == 2) {
            wifi_append_str(conf, &pos, cap, "ieee80211ac=1\n");
            wifi_append_str(conf, &pos, cap,
                ht_plus ? "ht_capab=[HT40+][SHORT-GI-20][SHORT-GI-40]\n"
                        : "ht_capab=[HT40-][SHORT-GI-20][SHORT-GI-40]\n");
            wifi_append_str(conf, &pos, cap,
                "vht_oper_chwidth=1\n"
                "vht_oper_centr_freq_seg0_idx=");
            wifi_append_u32(conf, &pos, cap, seg0);
            wifi_append_str(conf, &pos, cap, "\n");
        }
        wifi_append_str(conf, &pos, cap, "channel=");
        wifi_append_u32(conf, &pos, cap, c5);
    } else {
        wifi_append_str(conf, &pos, cap,
            "hw_mode=g\n"
            "ieee80211n=1\n"
            "wmm_enabled=1\n"
            "auth_algs=1\n"
            "channel=");
        wifi_append_u32(conf, &pos, cap, (ch >= 1u && ch <= 11u) ? ch : 6u);
    }
    wifi_append_str(conf, &pos, cap, "\nssid=");
    wifi_append_str(conf, &pos, cap, ssid);
    wifi_append_str(conf, &pos, cap, "\n");
    if (has_psk) {
        if (use_sae) {
            /* WPA2/WPA3 Transition Mode (wpa_key_mgmt=WPA-PSK SAE, ieee80211w=1, sae_pwe=2):
             * Wi-Fi Alliance & Apple HT202068 standard WPA3 mode:
             *   - s5_sae.ko captures hostapd_sae's exact 26B dual-AKM RSN IE (PSK+SAE,
             *     MFPC=1) + 3B RSNXE (H2E) and emits them verbatim in Beacon & ProbeResp,
             *     while protecting broadcast CCMP GTK from MT6630 IGTK WTBL clobber.
             *   - Runs at full 5GHz VHT80 (80MHz, 433 Mbps) on hostapd_sae v2.11. */
            wifi_append_str(conf, &pos, cap,
                "wpa=2\n"
                "wpa_key_mgmt=WPA-PSK SAE\n"
                "rsn_pairwise=CCMP\n"
                "ieee80211w=1\n"
                "sae_pwe=2\n"
                "sae_groups=19\n"
                "wpa_passphrase=");
        } else {
            wifi_append_str(conf, &pos, cap,
                "wpa=2\n"
                "wpa_key_mgmt=WPA-PSK\n"
                "rsn_pairwise=CCMP\n"
                "wpa_passphrase=");
        }
        wifi_append_str(conf, &pos, cap, psk);
        wifi_append_str(conf, &pos, cap, "\n");
    }
    *out_pos = pos;
}

static int wifi_streq(const char *a, const char *b) {
    while (*a && *b && *a == *b) { a++; b++; }
    return (*a == '\0' && *b == '\0') ? 1 : 0;
}

/* Seed hostapd-2.11 21-byte entropy file ([0]=own_pool_ready=2, [1..20]=20B random)
 * so cold-boot / mode-switch never stalls 10-15s on /dev/random starvation. */
static void wifi_seed_hostapd_entropy(void) {
    uint8_t ent[21];
    ent[0] = 2u; /* MIN_READY_MARK verified against hostapd_sae random_read_entropy() */
    uint32_t ms = sys_mono_ms();
    for (uint32_t i = 0u; i < 20u; ++i) ent[1u + i] = (uint8_t)((ms >> ((i & 3u) * 8u)) ^ (i * 0x5Au + 0x3Cu));
    int ufd = sys_open("/dev/urandom", O_RDONLY | O_CLOEXEC, 0);
    if (ufd >= 0) {
        uint8_t ur[20];
        int32_t got = 0;
        while (got < (int32_t)sizeof(ur)) {
            int32_t n = sys_read(ufd, ur + got, (uint32_t)((int32_t)sizeof(ur) - got));
            if (n > 0) got += n;
            else if (n != -EINTR) break;
        }
        (void)sys_close(ufd);
        if (got == (int32_t)sizeof(ur)) {
            for (uint32_t i = 0u; i < 20u; ++i) ent[1u + i] ^= ur[i];
        }
    }
    (void)sys_unlink(S5_WIFI_HOSTAPD_ENT);
    (void)wifi_write_file_mode(S5_WIFI_HOSTAPD_ENT, (const char *)ent, sizeof(ent), 0600);
}

static int wifi_try_start_hostapd_bin(const char *bin, const char *conf, uint32_t len) {
    if (s5netd_should_stop()) return 0;
    (void)sys_unlink(S5_WIFI_HOSTAPD_CONF);
    if (wifi_write_file_mode(S5_WIFI_HOSTAPD_CONF, conf, len, 0600) != 0) return 0;
    (void)sys_unlink(S5_WIFI_HOSTAPD_PID);
    int is_sae_bin = wifi_streq(bin, S5_WIFI_HOSTAPD_SAE_BIN);
    if (is_sae_bin) wifi_seed_hostapd_entropy();
    char *av_sae[8] = {
        (char *)bin, "-B",
        "-e", S5_WIFI_HOSTAPD_ENT,
        "-P", S5_WIFI_HOSTAPD_PID,
        S5_WIFI_HOSTAPD_CONF, 0
    };
    char *av_stk[6] = {
        (char *)bin, "-B",
        "-P", S5_WIFI_HOSTAPD_PID,
        S5_WIFI_HOSTAPD_CONF, 0
    };
    bt_run_helper(bin, is_sae_bin ? av_sae : av_stk, 1);
    for (uint32_t w = 0u; w < 1500u; w += 100u) {
        if (s5netd_should_stop()) break;
        sys_sleep_ms(100u);
        if (wifi_pidfile_alive(S5_WIFI_HOSTAPD_PID)) {
            /* Confirm it did not immediately die during channel/VHT setup */
            sys_sleep_ms(150u);
            if (!s5netd_should_stop() && wifi_pidfile_alive(S5_WIFI_HOSTAPD_PID)) return 1;
            break;
        }
    }
    wifi_kill_pidfile(S5_WIFI_HOSTAPD_PID);
    (void)sys_unlink(S5_WIFI_HOSTAPD_CONF);
    (void)sys_unlink(S5_WIFI_HOSTAPD_ENT);
    return 0;
}

static uint8_t s_ap_act_band  = 0u;
static uint8_t s_ap_act_chan  = 0u;
static uint8_t s_ap_act_bw    = 0u;
static uint8_t s_ap_act_sec   = 0u;
static uint8_t s_ap_act_state = 0u;
static int8_t  s_ap_act_err   = 0;

static void wifi_ctrl_teardown(void) {
    s_ap_act_band = 0u; s_ap_act_chan = 0u; s_ap_act_bw = 0u; s_ap_act_sec = 0u;
    s_ap_act_state = 0u; s_ap_act_err = 0;
    if (!s_wifi_ap_owned) return;
    wifi_kill_pidfile(S5_WIFI_DHCPD_PID);
    wifi_kill_pidfile(S5_WIFI_HOSTAPD_PID);
    char *av_down[4] = { "/sbin/ifconfig", "ap0", "down", 0 };
    bt_run_helper("/sbin/ifconfig", av_down, 0);
    /* Do NOT write "0" to /dev/wmtWifi here: powering off MT6630 mid-session
     * breaks subsequent ap0 restarts/band switches and drops active BLE! */
    (void)sys_unlink(S5_WIFI_HOSTAPD_CONF);
    (void)sys_unlink(S5_WIFI_HOSTAPD_ENT);
    (void)sys_unlink(S5_WIFI_DHCPD_CONF);
    (void)sys_unlink(S5_WIFI_DHCPD_LEASES);
    s_wifi_ap_owned = 0u;
}

static void wifi_ctrl_start_ap(S5NetShmHdr *hdr, const S5NetWifiCtrlReq *req) {
    wifi_ctrl_teardown();
    if (s5netd_should_stop()) return;

    s_ap_act_state = 1u; s_ap_act_err = 0;
    if (hdr) { hdr->ap_state = 1u; hdr->ap_err = 0; dmb_sy(); }

    const char *ssid = req->ssid;
    char def_ssid[16];
    if (ssid[0] == '\0') {
        k_strncpy(def_ssid, "LUMINOL-S5", sizeof(def_ssid));
        ssid = def_ssid;
    }
    if (!wifi_valid_ascii(ssid, 1u, 31u)) { s_ap_act_state = 3u; s_ap_act_err = -22; return; }

    int has_psk = (req->psk[0] != '\0');
    if (has_psk && !wifi_valid_ascii(req->psk, 8u, 63u)) { s_ap_act_state = 3u; s_ap_act_err = -22; return; }

    uint8_t ch = req->channel;
    int want_5g = (ch >= 36u);
    if (!want_5g && (ch < 1u || ch > 11u)) ch = 6u;

    /* Default SoftAP gateway IP: 192.168.54.1 */
    uint32_t ip_be = req->ipv4_be;
    if (ip_be == 0u) {
        uint8_t def_ip[4] = { 192u, 168u, 54u, 1u };
        k_memcpy(&ip_be, def_ip, 4u);
    }
    uint8_t ip_last = ((const uint8_t *)&ip_be)[3];
    if (ip_last == 0u || ip_last >= 250u) ip_last = 1u;

    /* 0. Ensure /tmp/mediatek/WIFI NVRAM file exists (required by wlan_gen3.ko) */
    wifi_ensure_nvram();
    if (s5netd_should_stop()) return;

    /* 1. Ensure WMT/MT6630 kernel driver stack is loaded */
    bt_ensure_wmt_loaded();
    if (s5netd_should_stop()) return;

    /* 2. Ensure ap0 exists FIRST (reuse existing ap0 on fast band switch / toggle!) */
    int ap0_ok = wifi_wait_iface("ap0", 100u);
    if (!ap0_ok) {
        wifi_write_wmt("1", 1u);
        if (!wifi_wait_iface("wlan0", 2500u) && !s5netd_should_stop()) {
            char *av_wmt[4] = { "/usr/pvc/bin/wmt_tool", "/dev/stpwmt", "1", 0 };
            bt_run_helper("/usr/pvc/bin/wmt_tool", av_wmt, 1);
            sys_sleep_ms(200u);
            wifi_write_wmt("1", 1u);
            (void)wifi_wait_iface("wlan0", 2500u);
        }
        if (s5netd_should_stop()) return;
        wifi_write_wmt("AP", 2u);
        ap0_ok = wifi_wait_iface("ap0", 2500u);
        if (!ap0_ok && !s5netd_should_stop()) {
            char *av_wup[4] = { "/sbin/ifconfig", "wlan0", "up", 0 };
            bt_run_helper("/sbin/ifconfig", av_wup, 1);
            sys_sleep_ms(200u);
            wifi_write_wmt("AP", 2u);
            ap0_ok = wifi_wait_iface("ap0", 2500u);
        }
    }
    if (s5netd_should_stop()) return;
    if (!ap0_ok) {
        /* Abort immediately instead of burning 6-7s on 4 hostapd retries for a missing interface */
        s_ap_act_state = 3u; s_ap_act_err = -ENODEV;
        return;
    }

    /* 2.5 Always load companion s5_sae.ko when present (decoupled from WPA3-SAE!).
     *     Use hostapd_sae v2.11 for BOTH WPA2/WPA3 Transition Mode AND WPA2-PSK 5GHz VHT80
     *     (stock /usr/pvc/bin/hostapd v2.5 lacks CONFIG_IEEE80211AC so it drops to 20MHz!),
     *     with stock /usr/pvc/bin/hostapd retained as automatic fallback. */
    int sae_ko_ready = bt_file_exists(S5_WIFI_SAE_KO_PATH) ? wifi_ensure_sae_module() : 0;
    int has_hapd_sae = bt_file_exists(S5_WIFI_HOSTAPD_SAE_BIN);
    int use_sae      = has_psk && !(req->flags & S5_NET_WIFI_F_WPA2_ONLY) && sae_ko_ready && has_hapd_sae;
    const char *hapd_bin = (has_hapd_sae && sae_ko_ready) ? S5_WIFI_HOSTAPD_SAE_BIN : "/usr/pvc/bin/hostapd";

    /* 3. Write /tmp/s5_hostapd.conf & start hostapd (5GHz VHT80 -> 5GHz 11n -> 2.4GHz HT20)
     *    and record the ACTUAL band/channel/bandwidth/security into s_ap_act_* for SHM! */
    char conf[768];
    uint32_t pos = 0u;
    int started = 0;
    uint8_t act_band = 0u, act_ch = 0u, act_bw = 0u, act_sec = 0u;

    /* Mark ownership BEFORE spawning hostapd so any mid-startup abort cleans up pids & conf! */
    s_wifi_ap_owned = 1u;

    if (want_5g && sae_ko_ready) {
        uint8_t c5 = wifi_sanitize_5g_ch(ch);
        /* Tier 1: 5GHz 802.11ac VHT80 (433 Mbps PHY, zero 2.4GHz BLE coexistence!) */
        wifi_write_hostapd_conf(conf, sizeof(conf), c5, 2, ssid, req->psk, has_psk, use_sae, &pos);
        started = wifi_try_start_hostapd_bin(hapd_bin, conf, pos);
        if (started) {
            act_band = 5u; act_ch = c5; act_bw = 80u;
            act_sec = !has_psk ? 0u : (use_sae ? 2u : 1u);
        }
        if (!started && !s5netd_should_stop()) {
            /* Tier 2: 5GHz 802.11n (fallback to stock hostapd when WPA2-only) */
            const char *t2_bin = use_sae ? hapd_bin : "/usr/pvc/bin/hostapd";
            wifi_write_hostapd_conf(conf, sizeof(conf), c5, 1, ssid, req->psk, has_psk, use_sae, &pos);
            started = wifi_try_start_hostapd_bin(t2_bin, conf, pos);
            if (started) {
                act_band = 5u; act_ch = c5; act_bw = 20u;
                act_sec = !has_psk ? 0u : (use_sae ? 2u : 1u);
            }
        }
    }
    if (!started && !s5netd_should_stop() && use_sae) {
        /* Tier 3: 2.4GHz HT20 WPA2/WPA3-Transition */
        uint8_t c2 = want_5g ? 6u : ch;
        wifi_write_hostapd_conf(conf, sizeof(conf), c2, 0, ssid, req->psk, 1, 1, &pos);
        started = wifi_try_start_hostapd_bin(hapd_bin, conf, pos);
        if (started) { act_band = 2u; act_ch = c2; act_bw = 20u; act_sec = 2u; }
    }
    if (!started && !s5netd_should_stop()) {
        /* Tier 4: 2.4GHz HT20 WPA2-PSK (stock hostapd fallback) */
        uint8_t c2 = want_5g ? 6u : ch;
        wifi_write_hostapd_conf(conf, sizeof(conf), c2, 0, ssid, req->psk, has_psk, 0, &pos);
        started = wifi_try_start_hostapd_bin("/usr/pvc/bin/hostapd", conf, pos);
        if (started) { act_band = 2u; act_ch = c2; act_bw = 20u; act_sec = has_psk ? 1u : 0u; }
    }
    if (!started || s5netd_should_stop()) {
        wifi_ctrl_teardown();
        s_ap_act_state = 3u; s_ap_act_err = -5;
        return;
    }
    s_ap_act_band = act_band;
    s_ap_act_chan = act_ch;
    s_ap_act_bw   = act_bw;
    s_ap_act_sec  = act_sec;

    /* 4. Configure static IPv4 on ap0 */
    char ip_str[20];
    uint32_t ipos = 0u;
    wifi_append_ipv4(ip_str, &ipos, sizeof(ip_str), ip_be, ip_last);
    char *av_ifc[6] = { "/sbin/ifconfig", "ap0", ip_str, "netmask", "255.255.255.0", 0 };
    bt_run_helper("/sbin/ifconfig", av_ifc, 1);
    char *av_up[4] = { "/sbin/ifconfig", "ap0", "up", 0 };
    bt_run_helper("/sbin/ifconfig", av_up, 1);

    /* 5. Write /tmp/s5_dhcpd.conf + empty leases & start /usr/sbin/dhcpd */
    uint8_t dhcp_lo = (ip_last == 1u) ? 2u : ((ip_last < 20u || ip_last > 50u) ? 20u : 60u);
    uint8_t dhcp_hi = (uint8_t)(dhcp_lo + 28u);
    pos = 0u;
    wifi_append_str(conf, &pos, sizeof(conf),
        "ddns-update-style none;\n"
        "default-lease-time 3600;\n"
        "max-lease-time 7200;\n"
        "subnet ");
    wifi_append_ipv4(conf, &pos, sizeof(conf), ip_be, 0u);
    wifi_append_str(conf, &pos, sizeof(conf), " netmask 255.255.255.0 {\n  range ");
    wifi_append_ipv4(conf, &pos, sizeof(conf), ip_be, dhcp_lo);
    wifi_append_str(conf, &pos, sizeof(conf), " ");
    wifi_append_ipv4(conf, &pos, sizeof(conf), ip_be, dhcp_hi);
    wifi_append_str(conf, &pos, sizeof(conf), ";\n  option routers ");
    wifi_append_ipv4(conf, &pos, sizeof(conf), ip_be, ip_last);
    wifi_append_str(conf, &pos, sizeof(conf), ";\n  option subnet-mask 255.255.255.0;\n  option broadcast-address ");
    wifi_append_ipv4(conf, &pos, sizeof(conf), ip_be, 255u);
    wifi_append_str(conf, &pos, sizeof(conf), ";\n}\n");
    (void)wifi_write_file(S5_WIFI_DHCPD_CONF, conf, pos);
    (void)wifi_write_file(S5_WIFI_DHCPD_LEASES, "", 0u);

    char *av_dhcp[9] = {
        "/usr/sbin/dhcpd",
        "-cf", S5_WIFI_DHCPD_CONF,
        "-lf", S5_WIFI_DHCPD_LEASES,
        "-pf", S5_WIFI_DHCPD_PID,
        "ap0", 0
    };
    bt_run_helper("/usr/sbin/dhcpd", av_dhcp, 1);
    if (s5netd_should_stop()) {
        wifi_ctrl_teardown();
        return;
    }
    s_ap_act_state = 2u; s_ap_act_err = 0;
}

static void wifi_ctrl_handle(volatile uint8_t *shm, const S5NetWifiCtrlReq *req) {
    S5NetShmHdr *hdr = (S5NetShmHdr *)(void *)shm;
    if (req->mode == S5_NET_WIFI_MODE_STOP) {
        wifi_ctrl_teardown();
    } else if (req->mode == S5_NET_WIFI_MODE_AP) {
        wifi_ctrl_start_ap(hdr, req);
    }
    if (hdr) {
        hdr->ap_band    = s_ap_act_band;
        hdr->ap_channel = s_ap_act_chan;
        hdr->ap_bw_mhz  = s_ap_act_bw;
        hdr->ap_sec     = s_ap_act_sec;
        hdr->ap_state   = s_ap_act_state;
        hdr->ap_err     = s_ap_act_err;
        dmb_sy();
    }
    probe_wifi_status(shm, 1);
}

#endif /* S5NETD_WIFI_H */
