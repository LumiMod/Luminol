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
#define S5_WIFI_SAE_KO_TMP_PATH   "/tmp/s5_sae.ko"
#define S5_WIFI_SAE_KO_PATH       "/usr/pvc/bin/s5_sae.ko"
#define S5_WIFI_SAE_SYSFS         "/sys/module/s5_sae/initstate"
#define S5_WIFI_DHCPD_CONF        "/tmp/s5_dhcpd.conf"
#define S5_WIFI_DHCPD_LEASES      "/tmp/s5_dhcpd.leases"
#define S5_WIFI_DHCPD_PID         "/tmp/s5_dhcpd.pid"

#define S5_WIFI_WPA_BIN           "/usr/pvc/bin/wpa_supplicant"
#define S5_WIFI_WPA_CONF          "/tmp/s5_wpa.conf"
#define S5_WIFI_WPA_LOG           "/tmp/s5_wpa.log"
#define S5_WIFI_WPA_PID           "/tmp/s5_wpa.pid"
#define S5_WIFI_WPA_CTRL_DIR      "/tmp/s5_wpa_ctrl"
#define S5_WIFI_WPA_CTRL_IF       "/tmp/s5_wpa_ctrl/wlan0"
#define S5_WIFI_WPA_CLI_SOCK      "/tmp/s5_wpa_cli.sock"
#define S5_WIFI_DHCPCD_BIN        "/sbin/dhcpcd"
#define S5_WIFI_DHCPCD_CONF       "/tmp/s5_dhcpcd.conf"

static uint8_t  s_wifi_ap_owned  = 0u;
static uint8_t  s_wifi_sta_owned = 0u;

static uint8_t  s_sta_state      = S5_NET_STA_IDLE;
static int8_t   s_sta_err        = 0;
static int8_t   s_sta_rssi       = 0;
static uint8_t  s_sta_band       = 0u;
static uint16_t s_sta_freq_mhz   = 0u;
static uint16_t s_sta_link_mbps  = 0u;
static char     s_sta_ssid[36];
static uint32_t s_sta_static_ip  = 0u;
static uint8_t  s_sta_dhcp_up    = 0u;
static uint8_t  s_sta_scan_pend  = 0u;
static uint8_t  s_sta_hs_seen    = 0u;
static uint8_t  s_sta_hs_fails   = 0u;
static uint32_t s_sta_t0_ms      = 0u;
static uint32_t s_sta_scan_t0_ms = 0u;
static uint32_t s_sta_poll_ms    = 0u;
static uint8_t  s_sta_want_band  = 0u;
static char     s_sta_last_wst[28];
static char     s_wpa_resp_buf[16384];
static char     s_dbg_scratch[2048];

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

static int wifi_valid_ssid(const char *s, uint32_t min_len, uint32_t max_len) {
    uint32_t n = 0u;
    while (n < max_len && s[n] != '\0') {
        uint8_t c = (uint8_t)s[n];
        if (c < 0x20u || c == 0x7Fu) return 0; /* Allow UTF-8 >= 0x80; reject control chars */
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
        if (buf[i] >= '0' && buf[i] <= '9') {
            if (pid > 1000000) return 0;
            pid = pid * 10 + (buf[i] - '0');
        } else break;
    }
    return (pid > 1) ? pid : 0;
}

static int wifi_pid_matches_comm(int32_t pid, const char *expected_comm) {
    if (pid <= 1) return 0;
    if (!expected_comm || !expected_comm[0]) return 1;
    char path[32];
    uint32_t pos = 0u;
    wifi_append_str(path, &pos, sizeof(path), "/proc/");
    wifi_append_u32(path, &pos, sizeof(path), (uint32_t)pid);
    wifi_append_str(path, &pos, sizeof(path), "/comm");
    int fd = sys_open(path, O_RDONLY | O_CLOEXEC, 0);
    if (fd < 0) return 0;
    char comm[32];
    int32_t n = sys_read(fd, comm, sizeof(comm) - 1u);
    (void)sys_close(fd);
    if (n <= 0) return 0;
    comm[n] = '\0';
    for (int32_t i = 0; i < n; ++i) {
        if (comm[i] == '\n' || comm[i] == '\r') { comm[i] = '\0'; break; }
    }
    for (uint32_t i = 0u; expected_comm[i] != '\0'; ++i) {
        if (comm[i] != expected_comm[i]) return 0;
    }
    return 1;
}

static void wifi_kill_pidfile(const char *pid_path, const char *expected_comm) {
    int32_t pid = wifi_read_pidfile(pid_path);
    if (pid > 1 && wifi_pid_matches_comm(pid, expected_comm)) {
        (void)sys_kill(pid, SIGTERM);
        for (int i = 0; i < 6; ++i) {
            if (sys_kill(pid, 0) != 0) break;
            s5netd_bump_teardown_ticks();
            sys_sleep_ms(30u);
        }
        if (sys_kill(pid, 0) == 0 && wifi_pid_matches_comm(pid, expected_comm)) {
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

static int wifi_pidfile_alive(const char *pid_path, const char *expected_comm) {
    int32_t pid = wifi_read_pidfile(pid_path);
    if (pid <= 1) return 0;
    return (sys_kill(pid, 0) == 0 && wifi_pid_matches_comm(pid, expected_comm)) ? 1 : 0;
}

static const char *wifi_resolve_sae_ko_path(void) {
    if (bt_file_exists(S5_WIFI_SAE_KO_TMP_PATH)) return S5_WIFI_SAE_KO_TMP_PATH;
    if (bt_file_exists(S5_WIFI_SAE_KO_PATH))     return S5_WIFI_SAE_KO_PATH;
    return 0;
}

static int wifi_ensure_sae_module(void) {
    if (bt_file_exists(S5_WIFI_SAE_SYSFS)) return 1;
    const char *ko_path = wifi_resolve_sae_ko_path();
    if (!ko_path) return 0;
    char *av_ins[3] = { "/sbin/insmod", (char *)ko_path, 0 };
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
        if (bt_file_exists("/sys/class/net/ap0")) {
            char *av_adown[4] = { "/sbin/ifconfig", "ap0", "down", 0 };
            (void)bt_run_helper("/sbin/ifconfig", av_adown, 0);
        }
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
    uint8_t ur[20];
    int32_t got = 0;
    int ufd = sys_open("/dev/urandom", O_RDONLY | O_CLOEXEC, 0);
    if (ufd >= 0) {
        while (got < (int32_t)sizeof(ur)) {
            int32_t n = sys_read(ufd, ur + got, (uint32_t)((int32_t)sizeof(ur) - got));
            if (n > 0) got += n;
            else if (n != -EINTR) break;
        }
        (void)sys_close(ufd);
    }
    (void)sys_unlink(S5_WIFI_HOSTAPD_ENT);
    /* Fail closed: never mark PRNG ready unless /dev/urandom supplied full 20 B of entropy */
    if (got != (int32_t)sizeof(ur)) return;
    ent[0] = 2u; /* MIN_READY_MARK verified against hostapd_sae random_read_entropy() */
    for (uint32_t i = 0u; i < 20u; ++i) ent[1u + i] = ur[i];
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
        if (wifi_pidfile_alive(S5_WIFI_HOSTAPD_PID, "hostapd")) {
            /* Confirm it did not immediately die during channel/VHT setup */
            sys_sleep_ms(150u);
            if (!s5netd_should_stop() && wifi_pidfile_alive(S5_WIFI_HOSTAPD_PID, "hostapd")) return 1;
            break;
        }
    }
    wifi_kill_pidfile(S5_WIFI_HOSTAPD_PID, "hostapd");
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

static void wifi_ap_teardown(void) {
    s_ap_act_band = 0u; s_ap_act_chan = 0u; s_ap_act_bw = 0u; s_ap_act_sec = 0u;
    s_ap_act_state = 0u; s_ap_act_err = 0;
    if (!s_wifi_ap_owned) return;
    wifi_kill_pidfile(S5_WIFI_DHCPD_PID, "dhcpd");
    wifi_kill_pidfile(S5_WIFI_HOSTAPD_PID, "hostapd");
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

static uint8_t s_wifi_high_speed = 0u; /* Default 0 = Stock; 1 = High Speed (Power) */
static uint8_t s_sta_ps_enable   = 1u; /* Default 1 = Stock Fast PS ON; 0 = CAM */
static uint8_t s_sta_sdio_hs     = 0u; /* Default 0 = Stock 24.75 MHz; 1 = 49.5 MHz */

static void wifi_apply_sdio_hs(int enable);
static void wifi_apply_kernel_perf(int enable);

static void wifi_sta_teardown(void);

static void wifi_ctrl_teardown(void) {
    wifi_ap_teardown();
    wifi_sta_teardown();
    wifi_apply_sdio_hs(0);
    wifi_apply_kernel_perf(0);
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
    int sae_ko_ready = (bt_file_exists(S5_WIFI_SAE_SYSFS) || wifi_resolve_sae_ko_path() != 0)
                       ? wifi_ensure_sae_module() : 0;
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
    s_wifi_high_speed = (req->flags & S5_NET_WIFI_F_HIGH_SPEED) ? 1u : 0u;
    wifi_apply_kernel_perf((int)s_wifi_high_speed);
    wifi_apply_sdio_hs((int)s_wifi_high_speed);
}

/* ========================= STA (WIFI CLIENT) ENGINE ========================== */

static void wifi_sta_publish_shm(S5NetShmHdr *hdr) {
    if (!hdr) return;
    hdr->sta_state     = s_sta_state;
    hdr->sta_err       = s_sta_err;
    hdr->sta_rssi      = s_sta_rssi;
    hdr->sta_band      = s_sta_band;
    hdr->sta_freq_mhz  = s_sta_freq_mhz;
    hdr->sta_link_mbps = s_sta_link_mbps;
    k_strncpy(hdr->sta_ssid, s_sta_ssid, sizeof(hdr->sta_ssid));
    dmb_sy();
}

static void wifi_append_hex_bytes(char *buf, uint32_t *pos, uint32_t cap,
                                  const uint8_t *bytes, uint32_t len) {
    static const char HEX[] = "0123456789abcdef";
    for (uint32_t i = 0u; bytes && i < len; ++i) {
        uint8_t b = bytes[i];
        if (*pos + 2u >= cap) break;
        buf[(*pos)++] = HEX[(b >> 4) & 0xFu];
        buf[(*pos)++] = HEX[b & 0xFu];
    }
    if (*pos < cap) buf[*pos] = '\0';
}

static void wifi_append_hex(char *buf, uint32_t *pos, uint32_t cap, const char *s) {
    uint32_t len = 0u;
    while (s && s[len]) len++;
    wifi_append_hex_bytes(buf, pos, cap, (const uint8_t *)s, len);
}

/* Compact RFC 3174 SHA-1 + RFC 2104 HMAC-SHA1 + IEEE 802.11i PBKDF2-HMAC-SHA1(4096)
 * so wpa_supplicant.conf always receives unquoted 64-hex `psk=<PMK>` (immune to
 * quote / backslash / '#' inline-comment parsing bugs in wpa_config_parse_psk). */
typedef struct {
    uint32_t h[5];
    uint32_t total_lo;
    uint32_t total_hi;
    uint8_t  blk[64];
    uint32_t blen;
} WifiSha1Ctx;

static inline uint32_t wifi_rol32(uint32_t v, uint32_t n) {
    return (v << n) | (v >> (32u - n));
}

static void wifi_sha1_block(uint32_t h[5], const uint8_t blk[64]) {
    uint32_t w[80];
    for (uint32_t i = 0u; i < 16u; ++i) {
        w[i] = ((uint32_t)blk[i * 4u] << 24) |
               ((uint32_t)blk[i * 4u + 1u] << 16) |
               ((uint32_t)blk[i * 4u + 2u] << 8) |
               (uint32_t)blk[i * 4u + 3u];
    }
    for (uint32_t i = 16u; i < 80u; ++i)
        w[i] = wifi_rol32(w[i - 3u] ^ w[i - 8u] ^ w[i - 14u] ^ w[i - 16u], 1u);

    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
    for (uint32_t i = 0u; i < 80u; ++i) {
        uint32_t f, k;
        if (i < 20u)      { f = (b & c) | ((~b) & d);           k = 0x5A827999u; }
        else if (i < 40u) { f = b ^ c ^ d;                      k = 0x6ED9EBA1u; }
        else if (i < 60u) { f = (b & c) | (b & d) | (c & d);    k = 0x8F1BBCDCu; }
        else              { f = b ^ c ^ d;                      k = 0xCA62C1D6u; }
        uint32_t t = wifi_rol32(a, 5u) + f + e + k + w[i];
        e = d; d = c; c = wifi_rol32(b, 30u); b = a; a = t;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
}

static void wifi_sha1_init(WifiSha1Ctx *ctx) {
    ctx->h[0] = 0x67452301u; ctx->h[1] = 0xEFCDAB89u;
    ctx->h[2] = 0x98BADCFEu; ctx->h[3] = 0x10325476u;
    ctx->h[4] = 0xC3D2E1F0u;
    ctx->total_lo = 0u; ctx->total_hi = 0u; ctx->blen = 0u;
}

static void wifi_sha1_update(WifiSha1Ctx *ctx, const uint8_t *data, uint32_t len) {
    for (uint32_t i = 0u; i < len; ++i) {
        ctx->blk[ctx->blen++] = data[i];
        uint32_t prev = ctx->total_lo;
        ctx->total_lo += 8u;
        if (ctx->total_lo < prev) ctx->total_hi++;
        if (ctx->blen == 64u) {
            wifi_sha1_block(ctx->h, ctx->blk);
            ctx->blen = 0u;
        }
    }
}

static void wifi_sha1_final(WifiSha1Ctx *ctx, uint8_t out[20]) {
    uint32_t bit_hi = ctx->total_hi;
    uint32_t bit_lo = ctx->total_lo;
    ctx->blk[ctx->blen++] = 0x80u;
    if (ctx->blen > 56u) {
        while (ctx->blen < 64u) ctx->blk[ctx->blen++] = 0u;
        wifi_sha1_block(ctx->h, ctx->blk);
        ctx->blen = 0u;
    }
    while (ctx->blen < 56u) ctx->blk[ctx->blen++] = 0u;
    ctx->blk[56] = (uint8_t)(bit_hi >> 24); ctx->blk[57] = (uint8_t)(bit_hi >> 16);
    ctx->blk[58] = (uint8_t)(bit_hi >> 8);  ctx->blk[59] = (uint8_t)bit_hi;
    ctx->blk[60] = (uint8_t)(bit_lo >> 24); ctx->blk[61] = (uint8_t)(bit_lo >> 16);
    ctx->blk[62] = (uint8_t)(bit_lo >> 8);  ctx->blk[63] = (uint8_t)bit_lo;
    wifi_sha1_block(ctx->h, ctx->blk);
    for (uint32_t i = 0u; i < 5u; ++i) {
        out[i * 4u]      = (uint8_t)(ctx->h[i] >> 24);
        out[i * 4u + 1u] = (uint8_t)(ctx->h[i] >> 16);
        out[i * 4u + 2u] = (uint8_t)(ctx->h[i] >> 8);
        out[i * 4u + 3u] = (uint8_t)ctx->h[i];
    }
}

static void wifi_hmac_sha1_precomp(const uint8_t *key, uint32_t klen,
                                   WifiSha1Ctx *ipad_ctx, WifiSha1Ctx *opad_ctx) {
    uint8_t kbuf[64];
    k_memset(kbuf, 0, sizeof(kbuf));
    if (klen > 64u) {
        WifiSha1Ctx kc;
        wifi_sha1_init(&kc);
        wifi_sha1_update(&kc, key, klen);
        wifi_sha1_final(&kc, kbuf);
    } else if (klen > 0u) {
        k_memcpy(kbuf, key, klen);
    }
    uint8_t pad[64];
    for (uint32_t i = 0u; i < 64u; ++i) pad[i] = (uint8_t)(kbuf[i] ^ 0x36u);
    wifi_sha1_init(ipad_ctx);
    wifi_sha1_update(ipad_ctx, pad, 64u);
    for (uint32_t i = 0u; i < 64u; ++i) pad[i] = (uint8_t)(kbuf[i] ^ 0x5Cu);
    wifi_sha1_init(opad_ctx);
    wifi_sha1_update(opad_ctx, pad, 64u);
    k_memset(kbuf, 0, sizeof(kbuf));
    k_memset(pad, 0, sizeof(pad));
}

static void wifi_pbkdf2_sha1_pmk(const char *psk, const char *ssid, uint8_t out_pmk[32]) {
    uint32_t plen = 0u, slen = 0u;
    while (psk && psk[plen]) plen++;
    while (ssid && ssid[slen]) slen++;

    WifiSha1Ctx ipad_base, opad_base, c;
    wifi_hmac_sha1_precomp((const uint8_t *)psk, plen, &ipad_base, &opad_base);

    for (uint32_t blk = 1u; blk <= 2u; ++blk) {
        uint8_t u[20], t[20];
        uint8_t be_idx[4] = { 0u, 0u, 0u, (uint8_t)blk };
        k_memcpy(&c, &ipad_base, (uint32_t)sizeof(c));
        wifi_sha1_update(&c, (const uint8_t *)ssid, slen);
        wifi_sha1_update(&c, be_idx, 4u);
        wifi_sha1_final(&c, u);
        k_memcpy(&c, &opad_base, (uint32_t)sizeof(c));
        wifi_sha1_update(&c, u, 20u);
        wifi_sha1_final(&c, u);
        k_memcpy(t, u, 20u);

        for (uint32_t it = 1u; it < 4096u; ++it) {
            k_memcpy(&c, &ipad_base, (uint32_t)sizeof(c));
            wifi_sha1_update(&c, u, 20u);
            wifi_sha1_final(&c, u);
            k_memcpy(&c, &opad_base, (uint32_t)sizeof(c));
            wifi_sha1_update(&c, u, 20u);
            wifi_sha1_final(&c, u);
            for (uint32_t j = 0u; j < 20u; ++j) t[j] ^= u[j];
        }
        uint32_t take = (blk == 1u) ? 20u : 12u;
        k_memcpy(out_pmk + (blk == 1u ? 0u : 20u), t, take);
    }
    k_memset(&ipad_base, 0, sizeof(ipad_base));
    k_memset(&opad_base, 0, sizeof(opad_base));
    k_memset(&c, 0, sizeof(c));
}

static int wifi_str_contains(const char *hay, const char *needle) {
    if (!hay || !needle || !needle[0]) return 0;
    for (const char *p = hay; *p; ++p) {
        const char *a = p, *b = needle;
        while (*a && *b && *a == *b) { a++; b++; }
        if (*b == '\0') return 1;
    }
    return 0;
}

static int32_t wifi_parse_i32(const char *s) {
    if (!s) return 0;
    int neg = 0;
    if (*s == '-') { neg = 1; s++; }
    else if (*s == '+') { s++; }
    int32_t v = 0;
    while (*s >= '0' && *s <= '9') {
        v = v * 10 + (*s - '0');
        s++;
    }
    return neg ? -v : v;
}

static int wifi_hex_nibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

static void wifi_unescape_ssid(const char *src, uint32_t slen, char *dst, uint32_t cap) {
    uint32_t o = 0u;
    for (uint32_t i = 0u; i < slen && o + 1u < cap; ) {
        if (src[i] == '\\' && i + 1u < slen) {
            if (src[i + 1u] == 'x' && i + 3u < slen) {
                int h1 = wifi_hex_nibble(src[i + 2u]);
                int h2 = wifi_hex_nibble(src[i + 3u]);
                if (h1 >= 0 && h2 >= 0) {
                    uint8_t b = (uint8_t)((h1 << 4) | h2);
                    if (b != 0u) dst[o++] = (char)b;
                    i += 4u;
                    continue;
                }
            } else if (src[i + 1u] == '\\' || src[i + 1u] == '"') {
                dst[o++] = src[i + 1u];
                i += 2u;
                continue;
            }
        }
        dst[o++] = src[i++];
    }
    dst[o] = '\0';
}

/* Direct AF_UNIX SOCK_DGRAM RPC to wpa_supplicant ctrl_interface (zero fork overhead) */
static int32_t wifi_wpa_cmd(const char *cmd, char *resp, uint32_t resp_cap, uint32_t timeout_ms) {
    if (!cmd || !resp || resp_cap < 2u) return -1;
    int fd = sys_socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;

    (void)sys_unlink(S5_WIFI_WPA_CLI_SOCK);
    struct linux_sockaddr_un local;
    k_memset(&local, 0, sizeof(local));
    local.sun_family = AF_UNIX;
    k_strncpy(local.sun_path, S5_WIFI_WPA_CLI_SOCK, sizeof(local.sun_path));
    if (sys_bind(fd, &local, (uint32_t)sizeof(local)) < 0) {
        (void)sys_close(fd);
        return -1;
    }

    struct linux_sockaddr_un peer;
    k_memset(&peer, 0, sizeof(peer));
    peer.sun_family = AF_UNIX;
    k_strncpy(peer.sun_path, S5_WIFI_WPA_CTRL_IF, sizeof(peer.sun_path));
    if (sys_connect(fd, &peer, (uint32_t)sizeof(peer)) < 0) {
        (void)sys_close(fd);
        (void)sys_unlink(S5_WIFI_WPA_CLI_SOCK);
        return -1;
    }

    uint32_t clen = 0u;
    while (cmd[clen]) clen++;
    int32_t wn = sys_send(fd, cmd, clen, MSG_NOSIGNAL);
    if (wn < (int32_t)clen) {
        (void)sys_close(fd);
        (void)sys_unlink(S5_WIFI_WPA_CLI_SOCK);
        return -1;
    }

    struct linux_pollfd pfd;
    pfd.fd = fd;
    pfd.events = POLLIN;
    pfd.revents = 0;
    int32_t n = -1;
    if (sys_poll(&pfd, 1u, (int)timeout_ms) > 0 && (pfd.revents & POLLIN)) {
        n = sys_recvfrom(fd, resp, resp_cap - 1u, MSG_DONTWAIT, 0, 0);
        if (n >= 0) resp[n] = '\0';
    }
    (void)sys_close(fd);
    (void)sys_unlink(S5_WIFI_WPA_CLI_SOCK);
    return n;
}

static int wifi_ensure_wlan0_sta(void) {
    wifi_ensure_nvram();
    if (s5netd_should_stop()) return 0;
    bt_ensure_wmt_loaded();
    if (s5netd_should_stop()) return 0;

    int ok = wifi_wait_iface("wlan0", 100u);
    if (!ok) {
        wifi_write_wmt("1", 1u);
        ok = wifi_wait_iface("wlan0", 2500u);
        if (!ok && !s5netd_should_stop()) {
            char *av_wmt[4] = { "/usr/pvc/bin/wmt_tool", "/dev/stpwmt", "1", 0 };
            bt_run_helper("/usr/pvc/bin/wmt_tool", av_wmt, 1);
            sys_sleep_ms(200u);
            wifi_write_wmt("1", 1u);
            ok = wifi_wait_iface("wlan0", 2500u);
        }
    }
    if (!ok || s5netd_should_stop()) return 0;

    /* Ensure wlan0 is in normal STA mode (mirrors /etc/init.d/wifidevstart) and UP */
    char *av_p2p[5] = { "/sbin/iwpriv", "wlan0", "set_p2p_mode", "0", "0" };
    char *av_p2p_z[6] = { av_p2p[0], av_p2p[1], av_p2p[2], av_p2p[3], av_p2p[4], 0 };
    bt_run_helper("/sbin/iwpriv", av_p2p_z, 1);
    char *av_up[4] = { "/sbin/ifconfig", "wlan0", "up", 0 };
    bt_run_helper("/sbin/ifconfig", av_up, 1);
    /* Load companion s5_sae.ko BEFORE launching wpa_supplicant so wlan0's wiphy
     * unlocks 5 GHz UNII-1/2/2e/3 channels + VHT80 + fgEnable5GBand before GET_WIPHY. */
    if (wifi_resolve_sae_ko_path() != 0) (void)wifi_ensure_sae_module();
    return 1;
}

static void wifi_sta_stop_dhcp(void) {
    if (s_sta_dhcp_up) {
        char *av_dx[4] = { S5_WIFI_DHCPCD_BIN, "-x", "wlan0", 0 };
        bt_run_helper(S5_WIFI_DHCPCD_BIN, av_dx, 0);
        s_sta_dhcp_up = 0u;
    }
    (void)sys_unlink(S5_WIFI_DHCPCD_CONF);
}

static int wifi_dbg_on(void) {
    volatile S5NetShmHdr *h = s_active_hdr;
    return (h && h->debug_log != 0u) ? 1 : 0;
}

static void wifi_dbg_push(volatile uint8_t *shm, const char *data, uint32_t len, int flush) {
    if (!shm || !data || len == 0u || !wifi_dbg_on()) return;
    uint32_t off = 0u;
    while (off < len) {
        uint32_t n = len - off;
        if (n > 240u) n = 240u;
        int is_last = (off + n >= len) ? 1 : 0;
        (void)shm_push_rx(shm, S5_NET_MSG_DEBUG_LOG, (flush && is_last) ? 1 : 0,
                          data + off, (uint16_t)n);
        off += n;
    }
}

static void wifi_dbg_str(volatile uint8_t *shm, const char *s, int flush) {
    if (!s || !wifi_dbg_on()) return;
    uint32_t n = 0u;
    while (s[n]) n++;
    wifi_dbg_push(shm, s, n, flush);
}

static void wifi_dbg_append_i32(char *buf, uint32_t *pos, uint32_t cap, int32_t v) {
    if (v < 0) {
        wifi_append_str(buf, pos, cap, "-");
        wifi_append_u32(buf, pos, cap, (uint32_t)(0 - v));
    } else {
        wifi_append_u32(buf, pos, cap, (uint32_t)v);
    }
}

static void wifi_dbg_trim_oneline(char *dst, uint32_t cap, const char *src, int32_t slen) {
    uint32_t o = 0u;
    if (slen < 0) slen = 0;
    for (int32_t i = 0; i < slen && o + 1u < cap; ++i) {
        char c = src[i];
        if (c == '\r' || c == '\n' || c == '\t') c = ' ';
        if (c >= 0x20 && c <= 0x7E) dst[o++] = c;
    }
    while (o > 0u && dst[o - 1u] == ' ') o--;
    dst[o] = '\0';
}

static void wifi_dbg_log_conf(volatile uint8_t *shm, const char *conf, uint32_t conf_len) {
    if (!wifi_dbg_on() || !conf || conf_len == 0u) return;
    uint32_t pos = 0u;
    wifi_append_str(s_dbg_scratch, &pos, sizeof(s_dbg_scratch), "[w] conf:\n");
    uint32_t i = 0u;
    while (i < conf_len && pos + 8u < sizeof(s_dbg_scratch)) {
        uint32_t eol = i;
        while (eol < conf_len && conf[eol] != '\n') eol++;
        uint32_t ls = i;
        while (ls < eol && (conf[ls] == ' ' || conf[ls] == '\t')) ls++;
        if (ls + 4u <= eol &&
            conf[ls] == 'p' && conf[ls + 1u] == 's' && conf[ls + 2u] == 'k' && conf[ls + 3u] == '=') {
            wifi_append_str(s_dbg_scratch, &pos, sizeof(s_dbg_scratch), "  psk=***\n");
        } else {
            for (uint32_t k = i; k < eol && pos + 2u < sizeof(s_dbg_scratch); ++k)
                s_dbg_scratch[pos++] = conf[k];
            if (pos + 2u < sizeof(s_dbg_scratch)) s_dbg_scratch[pos++] = '\n';
            s_dbg_scratch[pos] = '\0';
        }
        i = (eol < conf_len) ? (eol + 1u) : conf_len;
    }
    wifi_dbg_push(shm, s_dbg_scratch, pos, 0);
}

static int wifi_dbg_dmesg_match(const char *line, uint32_t len) {
    char tmp[192];
    uint32_t n = (len < sizeof(tmp) - 1u) ? len : (sizeof(tmp) - 1u);
    k_memcpy(tmp, line, n);
    tmp[n] = '\0';
    return wifi_str_contains(tmp, "s5_sae") ||
           wifi_str_contains(tmp, "wlan") ||
           wifi_str_contains(tmp, "mtk") ||
           wifi_str_contains(tmp, "MTK") ||
           wifi_str_contains(tmp, "cfg80211") ||
           wifi_str_contains(tmp, "nl80211") ||
           wifi_str_contains(tmp, "5G") ||
           wifi_str_contains(tmp, "AIS") ||
           wifi_str_contains(tmp, "COUNTRY") ||
           wifi_str_contains(tmp, "Assoc") ||
           wifi_str_contains(tmp, "Auth") ||
           wifi_str_contains(tmp, "Scan") ||
           wifi_str_contains(tmp, "reg");
}

static void wifi_dbg_dump_fail(volatile uint8_t *shm, int8_t err) {
    if (!wifi_dbg_on()) return;
    uint32_t pos = 0u;
    wifi_append_str(s_dbg_scratch, &pos, sizeof(s_dbg_scratch), "[w] FAIL err=");
    wifi_dbg_append_i32(s_dbg_scratch, &pos, sizeof(s_dbg_scratch), (int32_t)err);
    wifi_append_str(s_dbg_scratch, &pos, sizeof(s_dbg_scratch), " band=");
    wifi_append_u32(s_dbg_scratch, &pos, sizeof(s_dbg_scratch), s_sta_want_band);
    wifi_append_str(s_dbg_scratch, &pos, sizeof(s_dbg_scratch), " hs=");
    wifi_append_u32(s_dbg_scratch, &pos, sizeof(s_dbg_scratch), s_sta_hs_seen);
    wifi_append_str(s_dbg_scratch, &pos, sizeof(s_dbg_scratch), "/");
    wifi_append_u32(s_dbg_scratch, &pos, sizeof(s_dbg_scratch), s_sta_hs_fails);
    wifi_append_str(s_dbg_scratch, &pos, sizeof(s_dbg_scratch), " ssid=");
    wifi_append_str(s_dbg_scratch, &pos, sizeof(s_dbg_scratch), s_sta_ssid);
    wifi_append_str(s_dbg_scratch, &pos, sizeof(s_dbg_scratch), "\n");
    wifi_dbg_push(shm, s_dbg_scratch, pos, 0);

    /* 1. Tail of /tmp/s5_wpa.log (last ~1800 B, aligned to line boundary) */
    int fd = sys_open(S5_WIFI_WPA_LOG, O_RDONLY | O_CLOEXEC, 0);
    if (fd >= 0) {
        int32_t sz = sys_lseek(fd, 0, SEEK_END);
        int32_t start = (sz > 1800) ? (sz - 1800) : 0;
        (void)sys_lseek(fd, start, SEEK_SET);
        int32_t got = sys_read(fd, s_dbg_scratch, sizeof(s_dbg_scratch) - 1u);
        (void)sys_close(fd);
        if (got > 0) {
            s_dbg_scratch[got] = '\0';
            uint32_t off = 0u;
            if (start > 0) {
                while (off < (uint32_t)got && s_dbg_scratch[off] != '\n') off++;
                if (off < (uint32_t)got) off++;
            }
            wifi_dbg_str(shm, "[w] --wpa.log--\n", 0);
            if (off < (uint32_t)got)
                wifi_dbg_push(shm, s_dbg_scratch + off, (uint32_t)got - off, 0);
        }
    }

    /* 2. Filtered tail of Linux kernel dmesg (last ~1200 B of Wi-Fi/s5_sae lines) */
    int32_t dn = sys_syslog(SYSLOG_ACTION_READ_ALL, s_wpa_resp_buf, (int)(sizeof(s_wpa_resp_buf) - 1u));
    if (dn > 0) {
        s_wpa_resp_buf[dn] = '\0';
        uint32_t keep_pos = 0u;
        const char *p = s_wpa_resp_buf;
        while (*p) {
            const char *eol = p;
            while (*eol && *eol != '\n') eol++;
            uint32_t llen = (uint32_t)(eol - p);
            if (llen > 0u && wifi_dbg_dmesg_match(p, llen)) {
                uint32_t need = llen + 1u;
                if (need < 1200u) {
                    if (keep_pos + need >= 1200u) {
                        uint32_t drop = (keep_pos + need) - 1200u + 128u;
                        if (drop >= keep_pos) {
                            keep_pos = 0u;
                        } else {
                            while (drop < keep_pos && s_dbg_scratch[drop] != '\n') drop++;
                            if (drop < keep_pos) drop++;
                            k_memmove(s_dbg_scratch, s_dbg_scratch + drop, keep_pos - drop);
                            keep_pos -= drop;
                        }
                    }
                    k_memcpy(s_dbg_scratch + keep_pos, p, llen);
                    keep_pos += llen;
                    s_dbg_scratch[keep_pos++] = '\n';
                }
            }
            p = (*eol == '\n') ? (eol + 1) : eol;
        }
        if (keep_pos > 0u) {
            wifi_dbg_str(shm, "[w] --dmesg--\n", 0);
            wifi_dbg_push(shm, s_dbg_scratch, keep_pos, 1);
            return;
        }
    }
    wifi_dbg_str(shm, "[w] --end--\n", 1);
}

static void wifi_apply_sdio_hs(int enable);

static void wifi_sta_stop_daemons_keep_state(void) {
    if (!s_wifi_sta_owned) return;
    wifi_apply_sdio_hs(0);
    wifi_sta_stop_dhcp();
    wifi_kill_pidfile(S5_WIFI_WPA_PID, "wpa_supplicant");
    char *av_z[5] = { "/sbin/ifconfig", "wlan0", "0.0.0.0", "down", 0 };
    bt_run_helper("/sbin/ifconfig", av_z, 0);
    (void)sys_unlink(S5_WIFI_WPA_CONF);
    (void)sys_unlink(S5_WIFI_WPA_LOG);
    (void)sys_unlink(S5_WIFI_WPA_CLI_SOCK);
    s_wifi_sta_owned = 0u;
}

static void wifi_sta_teardown(void) {
    s_sta_state      = S5_NET_STA_IDLE;
    s_sta_err        = 0;
    s_sta_rssi       = 0;
    s_sta_band       = 0u;
    s_sta_freq_mhz   = 0u;
    s_sta_link_mbps  = 0u;
    s_sta_ssid[0]    = '\0';
    s_sta_static_ip  = 0u;
    s_sta_scan_pend  = 0u;
    s_sta_hs_seen    = 0u;
    s_sta_hs_fails   = 0u;
    s_sta_last_wst[0] = '\0';
    wifi_sta_stop_daemons_keep_state();
}

static const char *wifi_setband_cmd_for(uint8_t want_band) {
    /* Verified in wlan_gen3.ko priv_driver_set_band (0x3f8f0):
     *   "SETBAND 1" -> prAdapter->aePreferBand[ais] = 2 (BAND_5G ONLY)
     *   "SETBAND 2" -> prAdapter->aePreferBand[ais] = 1 (BAND_2G4 ONLY)
     *   "SETBAND 0" -> prAdapter->aePreferBand[ais] = 0 (BAND_NULL / AUTO) */
    if (want_band == 5u) return "DRIVER SETBAND 1";
    if (want_band == 2u) return "DRIVER SETBAND 2";
    return "DRIVER SETBAND 0";
}

static int wifi_sta_launch_wpa(volatile uint8_t *shm, const char *conf, uint32_t conf_len,
                               int trigger_reassoc, uint8_t want_band) {
    wifi_kill_pidfile(S5_WIFI_WPA_PID, "wpa_supplicant");
    (void)sys_unlink(S5_WIFI_WPA_CTRL_IF);
    (void)sys_unlink(S5_WIFI_WPA_LOG);
    (void)sys_mkdir(S5_WIFI_WPA_CTRL_DIR, 0700);
    if (wifi_write_file_mode(S5_WIFI_WPA_CONF, conf, conf_len, 0600) != 0)
        return 0;

    int dbg = wifi_dbg_on();
    if (dbg && trigger_reassoc)
        wifi_dbg_log_conf(shm, conf, conf_len);

    char *av_wpa[9] = {
        S5_WIFI_WPA_BIN,
        "-Dnl80211",
        "-iwlan0",
        "-c", S5_WIFI_WPA_CONF,
        "-B",
        "-P", S5_WIFI_WPA_PID,
        0
    };
    char *av_wpa_dbg[12] = {
        S5_WIFI_WPA_BIN,
        "-Dnl80211",
        "-iwlan0",
        "-c", S5_WIFI_WPA_CONF,
        "-B",
        "-P", S5_WIFI_WPA_PID,
        "-d",
        "-f", S5_WIFI_WPA_LOG,
        0
    };
    bt_run_helper(S5_WIFI_WPA_BIN, dbg ? av_wpa_dbg : av_wpa, 1);

    for (uint32_t w = 0u; w < 2000u; w += 100u) {
        if (s5netd_should_stop()) return 0;
        if (wifi_pidfile_alive(S5_WIFI_WPA_PID, "wpa_supplicant")) {
            char pong[64];
            if (wifi_wpa_cmd("PING", pong, sizeof(pong), 150u) > 0 &&
                wifi_str_contains(pong, "PONG")) {
                /* Program MT6630 firmware regdomain ("US": 2.4G + 5G UNII-1/2/2e/3) & band lock */
                int32_t cn = wifi_wpa_cmd("DRIVER COUNTRY US", pong, sizeof(pong), 250u);
                char cc_s[32], sb_s[32], ra_s[32];
                cc_s[0] = '\0'; sb_s[0] = '\0'; ra_s[0] = '\0';
                if (dbg) wifi_dbg_trim_oneline(cc_s, sizeof(cc_s), pong, cn);
                int32_t sn = wifi_wpa_cmd(wifi_setband_cmd_for(want_band), pong, sizeof(pong), 250u);
                if (dbg) wifi_dbg_trim_oneline(sb_s, sizeof(sb_s), pong, sn);
                if (trigger_reassoc) {
                    (void)wifi_wpa_cmd("BSS_FLUSH 0", pong, sizeof(pong), 200u);
                    int32_t rn = wifi_wpa_cmd("REASSOCIATE", pong, sizeof(pong), 250u);
                    if (dbg) wifi_dbg_trim_oneline(ra_s, sizeof(ra_s), pong, rn);
                }
                if (dbg && trigger_reassoc) {
                    uint32_t pos = 0u;
                    wifi_append_str(s_dbg_scratch, &pos, sizeof(s_dbg_scratch), "[w] wpa up CC=");
                    wifi_append_str(s_dbg_scratch, &pos, sizeof(s_dbg_scratch), cc_s[0] ? cc_s : "<none>");
                    wifi_append_str(s_dbg_scratch, &pos, sizeof(s_dbg_scratch), " SB=");
                    wifi_append_str(s_dbg_scratch, &pos, sizeof(s_dbg_scratch), sb_s[0] ? sb_s : "<none>");
                    wifi_append_str(s_dbg_scratch, &pos, sizeof(s_dbg_scratch), " REASSOC=");
                    wifi_append_str(s_dbg_scratch, &pos, sizeof(s_dbg_scratch), ra_s[0] ? ra_s : "<none>");
                    wifi_append_str(s_dbg_scratch, &pos, sizeof(s_dbg_scratch), "\n");
                    wifi_dbg_push(shm, s_dbg_scratch, pos, 0);
                }
                return 1;
            }
        }
        sys_sleep_ms(100u);
    }
    return 0;
}

static void wifi_sta_start_dhcp(void) {
    if (s_sta_static_ip != 0u) {
        char ip_str[20];
        uint32_t ipos = 0u;
        const uint8_t *b = (const uint8_t *)&s_sta_static_ip;
        wifi_append_ipv4(ip_str, &ipos, sizeof(ip_str), s_sta_static_ip, b[3]);
        char *av_ifc[6] = { "/sbin/ifconfig", "wlan0", ip_str, "netmask", "255.255.255.0", 0 };
        bt_run_helper("/sbin/ifconfig", av_ifc, 1);
        return;
    }
    if (s_sta_dhcp_up) return;
    char *av_dx[4] = { S5_WIFI_DHCPCD_BIN, "-x", "wlan0", 0 };
    bt_run_helper(S5_WIFI_DHCPCD_BIN, av_dx, 0);
    static const char k_dhcp_cfg[] =
        "ipv4only\n"
        "noipv4ll\n"
        "noarp\n"
        "hostname lumix-s5\n"
        "nohook wpa_supplicant, lookup-hostname, ntp.conf, resolv.conf\n";
    (void)wifi_write_file(S5_WIFI_DHCPCD_CONF, k_dhcp_cfg, (uint32_t)(sizeof(k_dhcp_cfg) - 1u));
    char *av_dc[8] = {
        S5_WIFI_DHCPCD_BIN,
        "-f", S5_WIFI_DHCPCD_CONF,
        "-4", "-L", "-A", "-b",
        0
    };
    /* Note: pass wlan0 explicitly so dhcpcd never touches ap0/eth0 */
    char *av_dc2[9] = {
        av_dc[0], av_dc[1], av_dc[2], av_dc[3], av_dc[4], av_dc[5], av_dc[6],
        "wlan0", 0
    };
    bt_run_helper(S5_WIFI_DHCPCD_BIN, av_dc2, 1);
    s_sta_dhcp_up = 1u;
}

typedef struct {
    char     ssid[33];
    char     bssid[18];
    int8_t   rssi;
    uint8_t  band;
    uint16_t freq_mhz;
} WifiScanBssCache;

static WifiScanBssCache s_scan_bss[S5_NET_WIFI_SCAN_MAX];
static uint32_t         s_scan_bss_cnt    = 0u;

static void wifi_apply_kernel_perf(int enable) {
    if (enable && !bt_file_exists("/proc/s5_perf")) {
        if (wifi_resolve_sae_ko_path() != 0)
            (void)wifi_ensure_sae_module();
    }
    int fd = sys_open("/proc/s5_perf", O_WRONLY | O_CLOEXEC, 0);
    if (fd >= 0) {
        char v = enable ? '1' : '0';
        (void)sys_write(fd, &v, 1u);
        (void)sys_close(fd);
    }
    tune_tcp_sysctls(enable ? 1 : 0);
}

static void wifi_apply_sdio_hs(int enable) {
    if (enable && !bt_file_exists("/proc/s5_sdio_hs")) {
        if (wifi_resolve_sae_ko_path() != 0)
            (void)wifi_ensure_sae_module();
    }
    int attempts = enable ? 1 : 3;
    for (int a = 0; a < attempts; ++a) {
        int fd = sys_open("/proc/s5_sdio_hs", O_WRONLY | O_CLOEXEC, 0);
        if (fd < 0) break;
        char v = enable ? '1' : '0';
        int32_t wr = sys_write(fd, &v, 1u);
        (void)sys_close(fd);
        if (wr == 1 || wr != -16) break;
        sys_sleep_ms(5u);
    }
}

static void wifi_sta_apply_ps(int enable) {
    /* Binary-verified on DC-S5 wlan_gen3.ko (ZERO RF TX-power / current / clock changes):
     *   - priv_set_int("set_power_mode") -> wlanoidSet802dot11PowerSaveProfile:
     *       0 = ENUM_PSP_CONTINUOUS_ACTIVE (CAM, PS OFF -> low latency & max throughput)
     *       1 = ENUM_PSP_FAST_SWITCH       (Fast PS ON  -> lower idle Wi-Fi battery draw)
     *   - mtk_cfg80211_set_power_mgmt via /sbin/iwconfig wlan0 power off|on */
    char *av_priv[5] = { "/sbin/iwpriv", "wlan0", "set_power_mode", enable ? "1" : "0", 0 };
    bt_run_helper("/sbin/iwpriv", av_priv, 0);
    if (bt_file_exists("/sbin/iwconfig")) {
        char *av_iwc[5] = { "/sbin/iwconfig", "wlan0", "power", enable ? "on" : "off", 0 };
        bt_run_helper("/sbin/iwconfig", av_iwc, 0);
    }
}

static int wifi_valid_bssid(const char *s, uint32_t len) {
    if (!s || len != 17u) return 0;
    for (uint32_t i = 0u; i < 17u; ++i) {
        if ((i % 3u) == 2u) {
            if (s[i] != ':') return 0;
        } else {
            char c = s[i];
            int hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
            if (!hex) return 0;
        }
    }
    return 1;
}

static const char *wifi_find_cached_bssid(const char *ssid, uint8_t want_band) {
    if (!ssid || !ssid[0]) return 0;
    const char *best = 0;
    int8_t best_rssi = -127;
    for (uint32_t i = 0u; i < s_scan_bss_cnt; ++i) {
        const WifiScanBssCache *e = &s_scan_bss[i];
        if (!e->bssid[0]) continue;
        if (want_band != 0u && e->band != want_band) continue;
        if (wifi_streq(e->ssid, ssid)) {
            if (!best || e->rssi > best_rssi) {
                best = e->bssid;
                best_rssi = e->rssi;
            }
        }
    }
    return best;
}

static void wifi_sta_parse_and_push_scan(volatile uint8_t *shm) {
    S5NetWifiScanResult res;
    k_memset(&res, 0, sizeof(res));
    s_scan_bss_cnt = 0u;

    int32_t n = wifi_wpa_cmd("SCAN_RESULTS", s_wpa_resp_buf, sizeof(s_wpa_resp_buf), 300u);
    if (n <= 0) {
        res.status = 2u;
        (void)shm_push_rx(shm, S5_NET_MSG_WIFI_SCAN_RES, 0, &res, (uint16_t)sizeof(res));
        return;
    }

    const char *p = s_wpa_resp_buf;
    int first_line = 1;
    while (*p) {
        const char *eol = p;
        while (*eol && *eol != '\n' && *eol != '\r') eol++;
        if (first_line) {
            first_line = 0;
        } else if (eol > p) {
            /* Format: bssid \t frequency \t signal_level \t flags \t ssid */
            const char *cols[5];
            uint32_t    clens[5];
            k_memset(cols, 0, sizeof(cols));
            k_memset(clens, 0, sizeof(clens));
            uint32_t    ci = 0u;
            const char *cur = p;
            for (const char *q = p; q <= eol && ci < 5u; ++q) {
                if (q == eol || *q == '\t') {
                    cols[ci]  = cur;
                    clens[ci] = (uint32_t)(q - cur);
                    ci++;
                    cur = q + 1;
                    if (ci == 4u && q < eol) {
                        /* SSID is the entire remainder of the line (may contain spaces/tabs) */
                        cols[4]  = cur;
                        clens[4] = (uint32_t)(eol - cur);
                        ci = 5u;
                        break;
                    }
                }
            }
            if (ci >= 5u && clens[4] > 0u) {
                char ssid_dec[33];
                wifi_unescape_ssid(cols[4], clens[4], ssid_dec, sizeof(ssid_dec));
                if (ssid_dec[0] != '\0') {
                    int32_t freq = wifi_parse_i32(cols[1]);
                    int32_t rssi = wifi_parse_i32(cols[2]);
                    if (rssi < -127) rssi = -127;
                    if (rssi > 0)    rssi = 0;
                    uint8_t band = (freq >= 4900) ? 5u : 2u;

                    char flg[96];
                    uint32_t fl = (clens[3] < sizeof(flg) - 1u) ? clens[3] : (sizeof(flg) - 1u);
                    k_memcpy(flg, cols[3], fl);
                    flg[fl] = '\0';
                    uint8_t sec = S5_NET_WIFI_SEC_OPEN;
                    if (wifi_str_contains(flg, "SAE"))
                        sec = S5_NET_WIFI_SEC_WPA3;
                    else if (wifi_str_contains(flg, "WPA") || wifi_str_contains(flg, "RSN"))
                        sec = S5_NET_WIFI_SEC_WPA2;
                    else if (wifi_str_contains(flg, "WEP"))
                        sec = S5_NET_WIFI_SEC_WEP;

                    /* Deduplicate by (SSID, band) so dual-band 2.4G/5G APs appear separately!
                     * Within the same (SSID, band), retain the strongest RSSI (e.g. Mesh nodes)
                     * and cache its BSSID so FullMAC wlan_gen3.ko locks to the exact 5GHz AP. */
                    char bssid_str[18];
                    bssid_str[0] = '\0';
                    if (wifi_valid_bssid(cols[0], clens[0])) {
                        k_memcpy(bssid_str, cols[0], 17u);
                        bssid_str[17] = '\0';
                    }
                    int found_idx = -1;
                    for (uint32_t k = 0u; k < res.count; ++k) {
                        if (res.entries[k].band == band &&
                            wifi_streq(res.entries[k].ssid, ssid_dec)) {
                            found_idx = (int)k;
                            break;
                        }
                    }
                    if (found_idx >= 0) {
                        S5NetWifiScanEntry *ex = &res.entries[found_idx];
                        if ((int8_t)rssi > ex->rssi) {
                            ex->rssi     = (int8_t)rssi;
                            ex->sec      = sec;
                            ex->band     = band;
                            ex->freq_mhz = (uint16_t)((freq > 0 && freq < 65535) ? freq : 0);
                            if (bssid_str[0] && (uint32_t)found_idx < S5_NET_WIFI_SCAN_MAX) {
                                k_strncpy(s_scan_bss[found_idx].ssid, ssid_dec, sizeof(s_scan_bss[found_idx].ssid));
                                k_strncpy(s_scan_bss[found_idx].bssid, bssid_str, sizeof(s_scan_bss[found_idx].bssid));
                                s_scan_bss[found_idx].rssi     = (int8_t)rssi;
                                s_scan_bss[found_idx].band     = band;
                                s_scan_bss[found_idx].freq_mhz = ex->freq_mhz;
                            }
                        }
                    } else if (res.count < S5_NET_WIFI_SCAN_MAX) {
                        uint32_t idx = res.count++;
                        S5NetWifiScanEntry *e = &res.entries[idx];
                        k_strncpy(e->ssid, ssid_dec, sizeof(e->ssid));
                        e->rssi     = (int8_t)rssi;
                        e->sec      = sec;
                        e->band     = band;
                        e->freq_mhz = (uint16_t)((freq > 0 && freq < 65535) ? freq : 0);
                        k_strncpy(s_scan_bss[idx].ssid, ssid_dec, sizeof(s_scan_bss[idx].ssid));
                        k_strncpy(s_scan_bss[idx].bssid, bssid_str, sizeof(s_scan_bss[idx].bssid));
                        s_scan_bss[idx].rssi     = (int8_t)rssi;
                        s_scan_bss[idx].band     = band;
                        s_scan_bss[idx].freq_mhz = e->freq_mhz;
                        if (res.count > s_scan_bss_cnt) s_scan_bss_cnt = res.count;
                    } else {
                        /* Replace weakest entry using band-aware score (+10 dBm 5G bonus) */
                        uint32_t weak = 0u;
                        int32_t  weak_sc = (int32_t)res.entries[0].rssi +
                                           ((res.entries[0].band == 5u) ? 10 : 0);
                        for (uint32_t k = 1u; k < res.count; ++k) {
                            int32_t sc = (int32_t)res.entries[k].rssi +
                                         ((res.entries[k].band == 5u) ? 10 : 0);
                            if (sc < weak_sc) { weak = k; weak_sc = sc; }
                        }
                        int32_t new_sc = rssi + ((band == 5u) ? 10 : 0);
                        if (new_sc > weak_sc) {
                            S5NetWifiScanEntry *e = &res.entries[weak];
                            k_strncpy(e->ssid, ssid_dec, sizeof(e->ssid));
                            e->rssi     = (int8_t)rssi;
                            e->sec      = sec;
                            e->band     = band;
                            e->freq_mhz = (uint16_t)((freq > 0 && freq < 65535) ? freq : 0);
                            k_strncpy(s_scan_bss[weak].ssid, ssid_dec, sizeof(s_scan_bss[weak].ssid));
                            k_strncpy(s_scan_bss[weak].bssid, bssid_str, sizeof(s_scan_bss[weak].bssid));
                            s_scan_bss[weak].rssi     = (int8_t)rssi;
                            s_scan_bss[weak].band     = band;
                            s_scan_bss[weak].freq_mhz = e->freq_mhz;
                        }
                    }
                }
            }
        }
        p = eol;
        while (*p == '\r' || *p == '\n') p++;
    }

    /* Sort descending by band-aware score (5G gets +12 dBm priority over 2.4G) */
    for (uint32_t i = 1u; i < res.count; ++i) {
        S5NetWifiScanEntry key = res.entries[i];
        int32_t key_sc = (int32_t)key.rssi + ((key.band == 5u) ? 12 : 0);
        uint32_t j = i;
        while (j > 0u) {
            int32_t prev_sc = (int32_t)res.entries[j - 1u].rssi +
                              ((res.entries[j - 1u].band == 5u) ? 12 : 0);
            if (prev_sc > key_sc || (prev_sc == key_sc && res.entries[j - 1u].band >= key.band))
                break;
            res.entries[j] = res.entries[j - 1u];
            j--;
        }
        res.entries[j] = key;
    }

    res.status = 0u;
    (void)shm_push_rx(shm, S5_NET_MSG_WIFI_SCAN_RES, 0, &res, (uint16_t)sizeof(res));
}

static void wifi_sta_poll_signal(void) {
    int32_t n = wifi_wpa_cmd("SIGNAL_POLL", s_wpa_resp_buf, sizeof(s_wpa_resp_buf), 150u);
    if (n <= 0) return;
    const char *p = s_wpa_resp_buf;
    while (*p) {
        const char *eol = p;
        while (*eol && *eol != '\n' && *eol != '\r') eol++;
        if (p[0]=='R' && p[1]=='S' && p[2]=='S' && p[3]=='I' && p[4]=='=') {
            int32_t r = wifi_parse_i32(p + 5);
            if (r < -127) r = -127;
            if (r > 0) r = 0;
            s_sta_rssi = (int8_t)r;
        } else if (p[0]=='L' && p[1]=='I' && p[2]=='N' && p[3]=='K' && p[4]=='S' && p[5]=='P' && p[6]=='E' && p[7]=='E' && p[8]=='D' && p[9]=='=') {
            int32_t sp = wifi_parse_i32(p + 10);
            if (sp >= 0 && sp <= 65535) s_sta_link_mbps = (uint16_t)sp;
        } else if (p[0]=='F' && p[1]=='R' && p[2]=='E' && p[3]=='Q' && p[4]=='U' && p[5]=='E' && p[6]=='N' && p[7]=='C' && p[8]=='Y' && p[9]=='=') {
            int32_t fr = wifi_parse_i32(p + 10);
            if (fr > 0 && fr <= 65535) {
                s_sta_freq_mhz = (uint16_t)fr;
                s_sta_band = (fr >= 4900) ? 5u : 2u;
            }
        }
        p = eol;
        while (*p == '\r' || *p == '\n') p++;
    }
}

static void wifi_sta_start_scan(volatile uint8_t *shm, uint8_t req_ch) {
    S5NetShmHdr *hdr = (S5NetShmHdr *)(void *)shm;
    if (s_wifi_ap_owned) {
        S5NetWifiScanResult res;
        k_memset(&res, 0, sizeof(res));
        res.status = 1u; /* AP active; refuse to disrupt ap0 */
        (void)shm_push_rx(shm, S5_NET_MSG_WIFI_SCAN_RES, 0, &res, (uint16_t)sizeof(res));
        return;
    }

    uint8_t scan_band = 0u;
    if (req_ch == 5u || req_ch >= 36u) scan_band = 5u;
    else if (req_ch >= 1u && req_ch <= 14u) scan_band = 2u;

    if (!wifi_pidfile_alive(S5_WIFI_WPA_PID, "wpa_supplicant")) {
        if (!wifi_ensure_wlan0_sta()) {
            s_sta_state = S5_NET_STA_FAILED;
            s_sta_err = -ENODEV;
            wifi_sta_publish_shm(hdr);
            S5NetWifiScanResult res;
            k_memset(&res, 0, sizeof(res));
            res.status = 2u;
            (void)shm_push_rx(shm, S5_NET_MSG_WIFI_SCAN_RES, 0, &res, (uint16_t)sizeof(res));
            return;
        }
        s_wifi_sta_owned = 1u;
        static const char k_scan_cfg[] =
            "ctrl_interface=" S5_WIFI_WPA_CTRL_DIR "\n"
            "ap_scan=1\n";
        if (!wifi_sta_launch_wpa(shm, k_scan_cfg, (uint32_t)(sizeof(k_scan_cfg) - 1u), 0, scan_band)) {
            wifi_sta_teardown();
            s_sta_state = S5_NET_STA_FAILED;
            s_sta_err = -5;
            wifi_sta_publish_shm(hdr);
            S5NetWifiScanResult res;
            k_memset(&res, 0, sizeof(res));
            res.status = 2u;
            (void)shm_push_rx(shm, S5_NET_MSG_WIFI_SCAN_RES, 0, &res, (uint16_t)sizeof(res));
            return;
        }
    } else {
        char sb_ack[32];
        (void)wifi_wpa_cmd(wifi_setband_cmd_for(scan_band), sb_ack, sizeof(sb_ack), 200u);
    }

    char ack[32];
    (void)wifi_wpa_cmd("SCAN", ack, sizeof(ack), 300u);
    s_sta_scan_pend  = 1u;
    s_sta_scan_t0_ms = sys_mono_ms();
    if (s_sta_state == S5_NET_STA_IDLE || s_sta_state == S5_NET_STA_FAILED) {
        s_sta_state = S5_NET_STA_SCANNING;
        s_sta_err   = 0;
        wifi_sta_publish_shm(hdr);
    }
}

static void wifi_append_sta_net_block(char *conf, uint32_t *pos, uint32_t cap,
                                      const char *ssid, const char *psk, int has_psk,
                                      const char *freq_list, const char *bssid, uint32_t priority) {
    wifi_append_str(conf, pos, cap, "network={\n  ssid=");
    wifi_append_hex(conf, pos, cap, ssid);
    wifi_append_str(conf, pos, cap, "\n  scan_ssid=1\n");
    if (bssid && bssid[0]) {
        wifi_append_str(conf, pos, cap, "  bssid=");
        wifi_append_str(conf, pos, cap, bssid);
        wifi_append_str(conf, pos, cap, "\n");
    }
    if (freq_list && freq_list[0]) {
        wifi_append_str(conf, pos, cap, "  scan_freq=");
        wifi_append_str(conf, pos, cap, freq_list);
        wifi_append_str(conf, pos, cap, "\n  freq_list=");
        wifi_append_str(conf, pos, cap, freq_list);
        wifi_append_str(conf, pos, cap, "\n");
    }
    if (priority > 0u) {
        wifi_append_str(conf, pos, cap, "  priority=");
        wifi_append_u32(conf, pos, cap, priority);
        wifi_append_str(conf, pos, cap, "\n");
    }
    if (has_psk) {
        uint8_t pmk[32];
        wifi_pbkdf2_sha1_pmk(psk, ssid, pmk);
        wifi_append_str(conf, pos, cap,
            "  key_mgmt=WPA-PSK\n"
            "  psk=");
        wifi_append_hex_bytes(conf, pos, cap, pmk, 32u);
        wifi_append_str(conf, pos, cap, "\n");
        k_memset(pmk, 0, sizeof(pmk));
    } else {
        wifi_append_str(conf, pos, cap, "  key_mgmt=NONE\n");
    }
    wifi_append_str(conf, pos, cap, "}\n");
}

static void wifi_sta_start_connect(volatile uint8_t *shm, const S5NetWifiCtrlReq *req) {
    S5NetShmHdr *hdr = (S5NetShmHdr *)(void *)shm;
    wifi_ctrl_teardown();
    if (s5netd_should_stop()) return;

    if (!wifi_valid_ssid(req->ssid, 1u, (uint32_t)(sizeof(req->ssid) - 1u))) {
        s_sta_state = S5_NET_STA_FAILED;
        s_sta_err = -22;
        wifi_sta_publish_shm(hdr);
        return;
    }
    int has_psk = (req->psk[0] != '\0');
    if (has_psk && !wifi_valid_ascii(req->psk, 8u, 63u)) {
        s_sta_state = S5_NET_STA_FAILED;
        s_sta_err = -22;
        wifi_sta_publish_shm(hdr);
        return;
    }

    k_strncpy(s_sta_ssid, req->ssid, sizeof(s_sta_ssid));
    s_sta_static_ip = req->ipv4_be;
    if (req->flags & S5_NET_WIFI_F_HIGH_SPEED) {
        s_wifi_high_speed = 1u;
        s_sta_ps_enable   = 0u; /* CAM */
        s_sta_sdio_hs     = 1u; /* 49.5 MHz after CONNECTED */
    } else if (req->flags & S5_NET_WIFI_F_SDIO_HS) {
        s_wifi_high_speed = 1u;
        s_sta_ps_enable   = (req->flags & S5_NET_WIFI_F_STA_PS) ? 1u : 0u;
        s_sta_sdio_hs     = 1u;
    } else {
        s_wifi_high_speed = 0u;
        s_sta_ps_enable   = 1u; /* Stock Fast PS ON */
        s_sta_sdio_hs     = 0u; /* Stock 24.75 MHz */
    }
    wifi_apply_sdio_hs(0); /* Always associate at stock 24.75 MHz; elevate only after CONNECTED */
    s_sta_state     = S5_NET_STA_CONNECTING;
    s_sta_err       = 0;
    s_sta_rssi      = 0;
    s_sta_band      = 0u;
    s_sta_freq_mhz  = 0u;
    s_sta_link_mbps = 0u;
    s_sta_hs_seen   = 0u;
    s_sta_hs_fails  = 0u;
    wifi_sta_publish_shm(hdr);

    if (!wifi_ensure_wlan0_sta()) {
        s_sta_state = S5_NET_STA_FAILED;
        s_sta_err   = -ENODEV;
        wifi_sta_publish_shm(hdr);
        return;
    }

    /* Flush any stale IP on wlan0 before associating */
    char *av_clr[4] = { "/sbin/ifconfig", "wlan0", "0.0.0.0", 0 };
    bt_run_helper("/sbin/ifconfig", av_clr, 1);

    /* Ensure companion s5_sae.ko is loaded if available for /proc/s5_dma fast TX & 5GHz */
    if (wifi_resolve_sae_ko_path() != 0) (void)wifi_ensure_sae_module();
    wifi_apply_kernel_perf((int)s_wifi_high_speed);

    /* Strictly match wlan_gen3.ko mtk_channels_5ghz (ch 144 / 5720 MHz is absent!) */
    static const char k_freqs_5g[] =
        "5180 5200 5220 5240 5260 5280 5300 5320 "
        "5500 5520 5540 5560 5580 5600 5620 5640 5660 5680 5700 "
        "5745 5765 5785 5805 5825";
    static const char k_freqs_2g[] =
        "2412 2417 2422 2427 2432 2437 2442 2447 2452 2457 2462 2467 2472";

    /* Band policy from req->channel:
     *   5 (or >=36) : explicit 5 GHz (user selected 5G row)
     *   2 (or 1..14): explicit 2.4 GHz (user selected 2.4G row)
     *   0           : auto (priority=2 5GHz, priority=1 any-band fallback) */
    uint8_t want_band = 0u;
    if (req->channel == 5u || req->channel >= 36u)
        want_band = 5u;
    else if (req->channel >= 1u && req->channel <= 14u)
        want_band = 2u;

    const char *bssid_5g = wifi_find_cached_bssid(req->ssid, 5u);
    const char *bssid_2g = wifi_find_cached_bssid(req->ssid, 2u);
    s_sta_want_band = want_band;
    s_sta_last_wst[0] = '\0';

    if (wifi_dbg_on()) {
        uint32_t dpos = 0u;
        wifi_append_str(s_dbg_scratch, &dpos, sizeof(s_dbg_scratch), "[w] sta_start ssid=");
        wifi_append_str(s_dbg_scratch, &dpos, sizeof(s_dbg_scratch), req->ssid);
        wifi_append_str(s_dbg_scratch, &dpos, sizeof(s_dbg_scratch), " ch=");
        wifi_append_u32(s_dbg_scratch, &dpos, sizeof(s_dbg_scratch), req->channel);
        wifi_append_str(s_dbg_scratch, &dpos, sizeof(s_dbg_scratch), " band=");
        wifi_append_u32(s_dbg_scratch, &dpos, sizeof(s_dbg_scratch), want_band);
        wifi_append_str(s_dbg_scratch, &dpos, sizeof(s_dbg_scratch), " b5=");
        wifi_append_str(s_dbg_scratch, &dpos, sizeof(s_dbg_scratch), bssid_5g ? bssid_5g : "-");
        wifi_append_str(s_dbg_scratch, &dpos, sizeof(s_dbg_scratch), " b2=");
        wifi_append_str(s_dbg_scratch, &dpos, sizeof(s_dbg_scratch), bssid_2g ? bssid_2g : "-");
        wifi_append_str(s_dbg_scratch, &dpos, sizeof(s_dbg_scratch), " sae=");
        wifi_append_u32(s_dbg_scratch, &dpos, sizeof(s_dbg_scratch), bt_file_exists(S5_WIFI_SAE_SYSFS) ? 1u : 0u);
        wifi_append_str(s_dbg_scratch, &dpos, sizeof(s_dbg_scratch), "\n");
        wifi_dbg_push(shm, s_dbg_scratch, dpos, 0);
    }

    char conf[1536];
    uint32_t pos = 0u;
    wifi_append_str(conf, &pos, sizeof(conf),
        "ctrl_interface=" S5_WIFI_WPA_CTRL_DIR "\n"
        "ap_scan=1\n");
    if (want_band == 5u) {
        wifi_append_str(conf, &pos, sizeof(conf), "freq_list=");
        wifi_append_str(conf, &pos, sizeof(conf), k_freqs_5g);
        wifi_append_str(conf, &pos, sizeof(conf), "\n");
        wifi_append_sta_net_block(conf, &pos, sizeof(conf), req->ssid, req->psk, has_psk,
                                  k_freqs_5g, bssid_5g, 0u);
    } else if (want_band == 2u) {
        wifi_append_str(conf, &pos, sizeof(conf), "freq_list=");
        wifi_append_str(conf, &pos, sizeof(conf), k_freqs_2g);
        wifi_append_str(conf, &pos, sizeof(conf), "\n");
        wifi_append_sta_net_block(conf, &pos, sizeof(conf), req->ssid, req->psk, has_psk,
                                  k_freqs_2g, bssid_2g, 0u);
    } else {
        /* Auto mode: pin priority=2 block to cached 5GHz BSSID + 5GHz freq_list so
         * FullMAC wlan_gen3.ko locks to 5GHz instead of stronger 2.4GHz, while keeping
         * priority=1 any-band fallback if 5GHz is unavailable. */
        wifi_append_sta_net_block(conf, &pos, sizeof(conf), req->ssid, req->psk, has_psk,
                                  k_freqs_5g, bssid_5g, 2u);
        wifi_append_sta_net_block(conf, &pos, sizeof(conf), req->ssid, req->psk, has_psk,
                                  0, 0, 1u);
    }

    s_wifi_sta_owned = 1u;
    if (!wifi_sta_launch_wpa(shm, conf, pos, 1, want_band)) {
        wifi_dbg_dump_fail(shm, -5);
        wifi_sta_teardown();
        s_sta_state = S5_NET_STA_FAILED;
        s_sta_err   = -5;
        wifi_sta_publish_shm(hdr);
        return;
    }
    s_sta_t0_ms   = sys_mono_ms();
    s_sta_poll_ms = s_sta_t0_ms;
    wifi_sta_publish_shm(hdr);
}

static int wifi_sta_is_busy(void) {
    return (s_sta_scan_pend ||
            s_sta_state == S5_NET_STA_CONNECTING ||
            s_sta_state == S5_NET_STA_DHCP) ? 1 : 0;
}

static void wifi_sta_tick(volatile uint8_t *shm, int io_active) {
    S5NetShmHdr *hdr = (S5NetShmHdr *)(void *)shm;
    uint32_t now = sys_mono_ms();

    /* 1. Complete pending Wi-Fi scan after MT6630 sweeps 2.4G + 5G UNII-1/2/2e/3 channels */
    if (s_sta_scan_pend) {
        uint32_t scan_dt = (uint32_t)(now - s_sta_scan_t0_ms);
        int scan_done = (scan_dt >= 3800u) ? 1 : 0;
        if (!scan_done && scan_dt >= 2500u && s_sta_state == S5_NET_STA_SCANNING &&
            (uint32_t)(now - s_sta_poll_ms) >= 250u) {
            s_sta_poll_ms = now;
            int32_t sn = wifi_wpa_cmd("STATUS", s_wpa_resp_buf, sizeof(s_wpa_resp_buf), 150u);
            if (sn > 0 && !wifi_str_contains(s_wpa_resp_buf, "wpa_state=SCANNING"))
                scan_done = 1;
        }
        if (scan_done) {
            s_sta_scan_pend = 0u;
            wifi_sta_parse_and_push_scan(shm);
            if (s_sta_state == S5_NET_STA_SCANNING) {
                s_sta_state = S5_NET_STA_IDLE;
                wifi_sta_publish_shm(hdr);
                if (s_wifi_sta_owned) {
                    char ack[32];
                    (void)wifi_wpa_cmd("DRIVER SETBAND 0", ack, sizeof(ack), 150u);
                }
            } else if (s_wifi_sta_owned && s_sta_state != S5_NET_STA_IDLE) {
                char ack[32];
                (void)wifi_wpa_cmd(wifi_setband_cmd_for(s_sta_want_band), ack, sizeof(ack), 150u);
            }
        }
    }

    if (!s_wifi_sta_owned) return;

    /* Defer synchronous STATUS/SIGNAL_POLL AF_UNIX RPCs while bulk TCP/UDP I/O is active */
    if (io_active && s_sta_state == S5_NET_STA_CONNECTED && !s_sta_scan_pend) return;

    uint32_t interval = wifi_sta_is_busy() ? 250u : 4000u;
    if ((uint32_t)(now - s_sta_poll_ms) < interval) return;
    s_sta_poll_ms = now;

    if (s_sta_state == S5_NET_STA_CONNECTING) {
        int32_t n = wifi_wpa_cmd("STATUS", s_wpa_resp_buf, sizeof(s_wpa_resp_buf), 150u);
        if (n > 0) {
            if (wifi_dbg_on()) {
                const char *p = s_wpa_resp_buf;
                while (*p) {
                    const char *eol = p;
                    while (*eol && *eol != '\n' && *eol != '\r') eol++;
                    if (p[0]=='w' && p[1]=='p' && p[2]=='a' && p[3]=='_' && p[4]=='s' &&
                        p[5]=='t' && p[6]=='a' && p[7]=='t' && p[8]=='e' && p[9]=='=') {
                        char wst[28];
                        uint32_t wl = (uint32_t)(eol - (p + 10));
                        if (wl >= sizeof(wst)) wl = sizeof(wst) - 1u;
                        k_memcpy(wst, p + 10, wl);
                        wst[wl] = '\0';
                        if (!wifi_streq(wst, s_sta_last_wst)) {
                            k_strncpy(s_sta_last_wst, wst, sizeof(s_sta_last_wst));
                            uint32_t dpos = 0u;
                            wifi_append_str(s_dbg_scratch, &dpos, sizeof(s_dbg_scratch), "[w] st=");
                            wifi_append_str(s_dbg_scratch, &dpos, sizeof(s_dbg_scratch), wst);
                            wifi_append_str(s_dbg_scratch, &dpos, sizeof(s_dbg_scratch), " dt=");
                            wifi_append_u32(s_dbg_scratch, &dpos, sizeof(s_dbg_scratch), (uint32_t)(now - s_sta_t0_ms));
                            wifi_append_str(s_dbg_scratch, &dpos, sizeof(s_dbg_scratch), "ms\n");
                            wifi_dbg_push(shm, s_dbg_scratch, dpos, 0);
                        }
                        break;
                    }
                    p = eol;
                    while (*p == '\r' || *p == '\n') p++;
                }
            }
            if (wifi_str_contains(s_wpa_resp_buf, "wpa_state=COMPLETED")) {
                wifi_sta_poll_signal();
                /* Hard band enforcement for 5G Only / 2.4G Only: never accept an association
                 * on the wrong band (e.g. if FullMAC joined a stale cached 2.4G BSS descriptor). */
                if ((s_sta_want_band == 5u && s_sta_band == 2u) ||
                    (s_sta_want_band == 2u && s_sta_band == 5u)) {
                    if (wifi_dbg_on()) {
                        uint32_t dpos = 0u;
                        wifi_append_str(s_dbg_scratch, &dpos, sizeof(s_dbg_scratch), "[w] wrong_band got=");
                        wifi_append_u32(s_dbg_scratch, &dpos, sizeof(s_dbg_scratch), s_sta_band);
                        wifi_append_str(s_dbg_scratch, &dpos, sizeof(s_dbg_scratch), " want=");
                        wifi_append_u32(s_dbg_scratch, &dpos, sizeof(s_dbg_scratch), s_sta_want_band);
                        wifi_append_str(s_dbg_scratch, &dpos, sizeof(s_dbg_scratch), " -> reject\n");
                        wifi_dbg_push(shm, s_dbg_scratch, dpos, 0);
                    }
                    char ack[32];
                    (void)wifi_wpa_cmd("DISCONNECT", ack, sizeof(ack), 200u);
                    (void)wifi_wpa_cmd("BSS_FLUSH 0", ack, sizeof(ack), 200u);
                    (void)wifi_wpa_cmd(wifi_setband_cmd_for(s_sta_want_band), ack, sizeof(ack), 200u);
                    (void)wifi_wpa_cmd("REASSOCIATE", ack, sizeof(ack), 200u);
                    s_sta_band      = 0u;
                    s_sta_freq_mhz  = 0u;
                    s_sta_link_mbps = 0u;
                    s_sta_last_wst[0] = '\0';
                    return;
                }
                s_sta_state = S5_NET_STA_DHCP;
                s_sta_t0_ms = now;
                wifi_sta_apply_ps((int)s_sta_ps_enable);
                wifi_sta_publish_shm(hdr);
                wifi_sta_start_dhcp();
                probe_wifi_status(shm, 1);
                return;
            }
            if (wifi_str_contains(s_wpa_resp_buf, "wpa_state=4WAY_HANDSHAKE") ||
                wifi_str_contains(s_wpa_resp_buf, "wpa_state=GROUP_HANDSHAKE")) {
                s_sta_hs_seen = 1u;
            } else if (s_sta_hs_seen &&
                       (wifi_str_contains(s_wpa_resp_buf, "wpa_state=DISCONNECTED") ||
                        wifi_str_contains(s_wpa_resp_buf, "wpa_state=SCANNING"))) {
                s_sta_hs_seen = 0u;
                s_sta_hs_fails++;
                if (s_sta_hs_fails >= 2u) {
                    s_sta_state = S5_NET_STA_FAILED;
                    s_sta_err   = -1; /* Wrong password / 4-way handshake failed */
                    wifi_sta_publish_shm(hdr);
                    wifi_dbg_dump_fail(shm, s_sta_err);
                    wifi_sta_stop_daemons_keep_state();
                    return;
                }
            }
        }
        if ((uint32_t)(now - s_sta_t0_ms) >= 18000u) {
            s_sta_state = S5_NET_STA_FAILED;
            s_sta_err   = s_sta_hs_seen ? -1 : -2; /* Auth fail or AP timeout */
            wifi_sta_publish_shm(hdr);
            wifi_dbg_dump_fail(shm, s_sta_err);
            wifi_sta_stop_daemons_keep_state();
        }
    } else if (s_sta_state == S5_NET_STA_DHCP) {
        probe_wifi_status(shm, 0);
        if (hdr && hdr->wifi_up && hdr->ipv4_be != 0u && k_streq(hdr->if_name, "wlan0")) {
            s_sta_state = S5_NET_STA_CONNECTED;
            s_sta_err   = 0;
            wifi_sta_apply_ps((int)s_sta_ps_enable);
            if (s_sta_sdio_hs) wifi_apply_sdio_hs(1);
            wifi_sta_poll_signal();
            wifi_sta_publish_shm(hdr);
            probe_wifi_status(shm, 1);
            if (wifi_dbg_on()) {
                uint32_t dpos = 0u;
                wifi_append_str(s_dbg_scratch, &dpos, sizeof(s_dbg_scratch), "[w] OK band=");
                wifi_append_u32(s_dbg_scratch, &dpos, sizeof(s_dbg_scratch), s_sta_band);
                wifi_append_str(s_dbg_scratch, &dpos, sizeof(s_dbg_scratch), " freq=");
                wifi_append_u32(s_dbg_scratch, &dpos, sizeof(s_dbg_scratch), s_sta_freq_mhz);
                wifi_append_str(s_dbg_scratch, &dpos, sizeof(s_dbg_scratch), " rssi=");
                wifi_dbg_append_i32(s_dbg_scratch, &dpos, sizeof(s_dbg_scratch), s_sta_rssi);
                wifi_append_str(s_dbg_scratch, &dpos, sizeof(s_dbg_scratch), " mbps=");
                wifi_append_u32(s_dbg_scratch, &dpos, sizeof(s_dbg_scratch), s_sta_link_mbps);
                wifi_append_str(s_dbg_scratch, &dpos, sizeof(s_dbg_scratch), "\n");
                wifi_dbg_push(shm, s_dbg_scratch, dpos, 1);
            }
        } else if ((uint32_t)(now - s_sta_t0_ms) >= 12000u) {
            s_sta_state = S5_NET_STA_FAILED;
            s_sta_err   = -3; /* DHCP timeout */
            wifi_sta_publish_shm(hdr);
            wifi_dbg_dump_fail(shm, s_sta_err);
            wifi_sta_stop_daemons_keep_state();
        }
    } else if (s_sta_state == S5_NET_STA_CONNECTED) {
        int32_t n = wifi_wpa_cmd("STATUS", s_wpa_resp_buf, sizeof(s_wpa_resp_buf), 150u);
        if (n > 0 && wifi_str_contains(s_wpa_resp_buf, "wpa_state=COMPLETED")) {
            wifi_sta_poll_signal();
            wifi_sta_publish_shm(hdr);
        } else if (n <= 0 && !wifi_pidfile_alive(S5_WIFI_WPA_PID, "wpa_supplicant")) {
            /* wpa_supplicant exited/crashed unexpectedly while connected */
            s_sta_state = S5_NET_STA_FAILED;
            s_sta_err   = -5;
            wifi_sta_stop_daemons_keep_state();
            wifi_sta_publish_shm(hdr);
            probe_wifi_status(shm, 1);
        } else if (n > 0) {
            /* Any non-COMPLETED state: drop SDIO HS back to stock 24.75 MHz, stop stale
             * DHCP lease, and flush old IPv4 so re-association acquires a fresh lease. */
            wifi_apply_sdio_hs(0);
            wifi_sta_stop_dhcp();
            char *av_clr[4] = { "/sbin/ifconfig", "wlan0", "0.0.0.0", 0 };
            bt_run_helper("/sbin/ifconfig", av_clr, 0);
            s_sta_state = S5_NET_STA_CONNECTING;
            s_sta_t0_ms = now;
            wifi_sta_publish_shm(hdr);
            probe_wifi_status(shm, 1);
        }
    }
}

static void wifi_ctrl_handle(volatile uint8_t *shm, const S5NetWifiCtrlReq *req) {
    S5NetShmHdr *hdr = (S5NetShmHdr *)(void *)shm;
    if (req->mode == S5_NET_WIFI_MODE_STOP) {
        wifi_ctrl_teardown();
    } else if (req->mode == S5_NET_WIFI_MODE_AP) {
        wifi_ctrl_start_ap(hdr, req);
    } else if (req->mode == S5_NET_WIFI_MODE_STA) {
        wifi_sta_start_connect(shm, req);
    } else if (req->mode == S5_NET_WIFI_MODE_SCAN) {
        wifi_sta_start_scan(shm, req->channel);
    } else if (req->mode == S5_NET_WIFI_MODE_PERF) {
        int hs = (req->flags & S5_NET_WIFI_F_HIGH_SPEED) ? 1 : 0;
        s_wifi_high_speed = (uint8_t)hs;
        s_sta_ps_enable   = hs ? 0u : 1u;
        s_sta_sdio_hs     = (uint8_t)hs;
        wifi_apply_kernel_perf(hs);
        if (s_wifi_sta_owned &&
            (s_sta_state == S5_NET_STA_CONNECTED || s_sta_state == S5_NET_STA_DHCP)) {
            wifi_sta_apply_ps((int)s_sta_ps_enable);
        }
        if (!hs) {
            wifi_apply_sdio_hs(0);
        } else if ((s_wifi_sta_owned && s_sta_state == S5_NET_STA_CONNECTED) ||
                   (s_wifi_ap_owned && s_ap_act_state == 2u)) {
            wifi_apply_sdio_hs(1);
        }
        return;
    } else if (req->mode == S5_NET_WIFI_MODE_STA_PS) {
        s_sta_ps_enable = (req->flags & S5_NET_WIFI_F_STA_PS) ? 1u : 0u;
        if (s_wifi_sta_owned &&
            (s_sta_state == S5_NET_STA_CONNECTED || s_sta_state == S5_NET_STA_DHCP)) {
            wifi_sta_apply_ps((int)s_sta_ps_enable);
        }
        return;
    } else if (req->mode == S5_NET_WIFI_MODE_SDIO_HS) {
        s_sta_sdio_hs = (req->flags & S5_NET_WIFI_F_SDIO_HS) ? 1u : 0u;
        if (!s_sta_sdio_hs) {
            wifi_apply_sdio_hs(0);
        } else if (s_wifi_sta_owned && s_sta_state == S5_NET_STA_CONNECTED) {
            wifi_apply_sdio_hs(1);
        }
        return;
    }
    if (hdr) {
        hdr->ap_band    = s_ap_act_band;
        hdr->ap_channel = s_ap_act_chan;
        hdr->ap_bw_mhz  = s_ap_act_bw;
        hdr->ap_sec     = s_ap_act_sec;
        hdr->ap_state   = s_ap_act_state;
        hdr->ap_err     = s_ap_act_err;
        wifi_sta_publish_shm(hdr);
    }
    probe_wifi_status(shm, 1);
}

#endif /* S5NETD_WIFI_H */
