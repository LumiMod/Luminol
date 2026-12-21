/*
 * s5_sae.c - Pure Camera-Side Software WPA3-SAE + 802.11w MFP Companion LKM
 *            for Panasonic LUMIX DC-S5 (MT6630 wlan_gen3.ko, Linux 3.18.18 ARMv7)
 *
 * Architecture (Hybrid device_ap_sme + Userspace SAE):
 *   Stock wlan_gen3.ko exposes WIPHY_FLAG_HAVE_AP_SME (0x220000) and already
 *   passes raw 802.11 Authentication frames to CPU3 Linux (authCheckRxAuthFrameTransSeq),
 *   supports cfg80211_rx_mgmt (kalP2PIndicateRxMgmtFrame), supports NL80211_CMD_FRAME
 *   TX (mtk_p2p_cfg80211_mgmt_tx -> p2pFuncTxMgmtFrame), and lists AES-CMAC/BIP
 *   (0x000FAC06) in wiphy->cipher_suites[4].
 *
 *   This module atomically patches 11 verified sites + 3 IE-table slots +
 *   6 cfg80211 ops in wlan_gen3.ko (plus /proc/s5_dma cached DRAM read) and
 *   restores them on rmmod so mainline hostapd-2.11 can run full WPA3-SAE
 *   (both H2E and H&P, AKM 00-0F-AC-08) + 802.11w MFP (BIP + SA Query) +
 *   5 GHz VHT80 on DC-S5's ap0 SoftAP with ZERO kernel (zimage.bin) modification:
 *
 *   1. p2pFuncParseBeaconContent+0x2ac : load RSN AKM from parsed rRsnInfo[0]
 *      instead of hardcoding 0x02ac0f00 (WPA2-PSK).
 *   2. wiphy->mgmt_stypes[AP/P2P_GO].rx: 0x2010 -> 0x2810 (enable AUTH 0x00B0).
 *   3. mtk_p2p_ops.{add_key, del_key, set_default_mgmt_key, start_ap,
 *      change_beacon, stop_ap}: protect CCMP GTK from IGTK WTBL clobber,
 *      capture hostapd's verbatim RSN IE (0x30) + RSNXE (0xF4, SAE H2E), fix
 *      stock change_beacon -EINVAL return bug, and unlock 5GHz VHT80 channels.
 *   4. glP2pCreateWirelessDevice+0xd4  : set wiphy->features |= NL80211_FEATURE_SAE
 *      (0x20) before wiphy_register() (and live-patch existing wiphy if present).
 *   5. authCheckRxAuthFrameTransSeq+0xc4: intercept u2AuthAlg == 3 (SAE H&P/H2E)
 *      for active AP BSS -> forward to hostapd via kalP2PIndicateRxMgmtFrame();
 *      on SAE Confirm (seq == 2, status == 0), protect existing STA_STATE_3 from
 *      downgrade and otherwise pre-allocate & FW-sync prStaRec to STA_STATE_2
 *      with eAuthAssocState = 7 so aaaFsmRunEventRxAssoc accepts AssocReq.
 *   6. rsnParserCheckForRSNCCMPPSK+0xec: accept 0x02ac0f00 (PSK), 0x06ac0f00
 *      (PSK-SHA256), and 0x08ac0f00 (SAE) in AssocReq RSN IE.
 *   7. wlanoidSetAddP2PKey (+0x258/+0x42c/+0x57c): classify 16-byte key with
 *      key_id >= 4 as CIPHER_SUITE_BIP (6) and do not overwrite GTK ucTxDefaultKeyID.
 *   8. rsnCheckBipKeyInstalled+0x0     : return 1 for AP/P2P when MFPC && STA_STATE_3.
 *   9. p2pFuncTxMgmtFrame+0x13c        : set MSDU_OPT_PROTECTED_FRAME (0x2000) when
 *      TX mgmt frame FC has Protected bit (0x4000) set.
 *  10. kalP2PGOStationUpdate+0x80      : clamp malformed trailing assoc_req_ies.
 *  11. nicRxProcessActionFrame+0x298   : forward AP/P2P 802.11w SA Query Action
 *      frames (Category 8) to hostapd via kalP2PIndicateRxMgmtFrame().
 *  12. txBcnIETable[9] / txProbeRspIETable[4] / p2p_txProbeRspIETable[4]:
 *      hook rsnGenerateRSNIE to emit hostapd's verbatim RSN IE (0x30) + RSNXE
 *      (0xF4, H2E) on AP/P2P Beacon & ProbeResp (matching EAPOL M3/4 byte-for-byte).
 *
 * Build (no kernel headers needed; verified against DC-S5 Linux 3.18.18):
 *   arm-none-eabi-gcc -march=armv7-a -marm -mfloat-abi=soft -fno-pic \
 *       -fno-stack-protector -fno-common -ffreestanding -Os -Wall -Wextra \
 *       -c linux/s5_sae.c -o build/s5_sae.ko
 */

typedef unsigned char      u8;
typedef unsigned short     u16;
typedef unsigned int       u32;
typedef unsigned long      ulong;
typedef int                s32;
typedef unsigned long long u64;
typedef long long          s64;

#define NULL ((void *)0)
#define KERN_INFO "\x01" "6"
#define KERN_ERR  "\x01" "3"

/* Only 2 external kernel symbols — both verified in DC-S5 zimage.bin ksymtab */
extern int printk(const char *fmt, ...);
extern unsigned long kallsyms_lookup_name(const char *name);

/* Module metadata matching Linux 3.18.18 SMP mod_unload ARMv7 (sizeof=0x158) */
int init_module(void);
void cleanup_module(void);

struct s5_this_module {
    u8  pad0[0x0c];
    char name[56];       /* 0x0c .. 0x43 */
    u8  pad1[0x7c];      /* 0x44 .. 0xbf */
    int (*init)(void);   /* 0xc0 */
    u8  pad2[0x8c];      /* 0xc4 .. 0x14f */
    void (*exit)(void);  /* 0x150 */
    u8  pad3[0x04];      /* 0x154 .. 0x157 */
};

__attribute__((section(".gnu.linkonce.this_module"), used, aligned(4)))
struct s5_this_module __this_module = {
    .name = "s5_sae",
    .init = init_module,
    .exit = cleanup_module,
};

__attribute__((section(".modinfo"), used, aligned(1)))
static const char modinfo_license[] = "license=GPL";
__attribute__((section(".modinfo"), used, aligned(1)))
static const char modinfo_desc[]    = "description=DC-S5 MT6630 Software WPA3-SAE Companion";
__attribute__((section(".modinfo"), used, aligned(1)))
static const char modinfo_author[]  = "author=Luminol";
__attribute__((section(".modinfo"), used, aligned(1)))
static const char modinfo_depends[] = "depends=";
__attribute__((section(".modinfo"), used, aligned(1)))
static const char modinfo_vermagic[] = "vermagic=3.18.18 SMP mod_unload ARMv7 ";

/* Typedefs for dynamically resolved wlan_gen3.ko / kernel symbols */
typedef int   (*fn_wiphy_register_t)(void *wiphy);
typedef void *(*fn_p2pFuncBSSIDFindBssInfo_t)(void *prAdapter, u8 *pucBSSID);
typedef void  (*fn_kalP2PIndicateRxMgmtFrame_t)(void *prGlueInfo, void *prSwRfb);
typedef u8    (*fn_p2pFuncValidateAuth_t)(void *prAdapter, void *prBssInfo,
                                          void *prSwRfb, void **pprStaRec,
                                          u16 *pu2StatusCode);
typedef void  (*fn_cnmStaRecChangeState_t)(void *prAdapter, void *prStaRec, u8 ucNewState);
typedef void *(*fn_cnmGetStaRecByAddress_t)(void *prAdapter, u8 ucBssIndex, u8 *pucMacAddr);
typedef void  (*fn_rsnGenerateRSNIE_t)(void *prAdapter, void *prMsduInfo);
typedef void  (*fn_nicTxConfigPktControlFlag_t)(void *prMsduInfo, u8 ucControlFlagMask, u8 fgSet);
typedef void  (*fn_nicTxConfigPktOption_t)(void *prMsduInfo, u32 u4OptionMask, u8 fgSet);
typedef void  (*fn_cfg80211_new_sta_t)(void *dev, const u8 *mac, void *sinfo, u32 gfp);
typedef int   (*fn_start_ap_t)(void *wiphy, void *dev, void *settings);
typedef int   (*fn_change_beacon_t)(void *wiphy, void *dev, void *info);
typedef int   (*fn_stop_ap_t)(void *wiphy, void *dev);
typedef int   (*fn_add_key_t)(void *wiphy, void *dev, u8 key_index, u8 pairwise,
                              const u8 *mac_addr, void *params);
typedef int   (*fn_del_key_t)(void *wiphy, void *dev, u8 key_index, u8 pairwise,
                              const u8 *mac_addr);
typedef void *(*fn_proc_create_data_t)(const char *name, u16 mode, void *parent,
                                       const void *fops, void *data);
typedef void  (*fn_remove_proc_entry_t)(const char *name, void *parent);
typedef ulong (*fn_copy_from_user_t)(void *to, const void *from, ulong n);
typedef ulong (*fn_copy_to_user_t)(void *to, const void *from, ulong n);
typedef void *(*fn_arm_ioremap_t)(u32 phys, u32 size, u32 mtype);
typedef void  (*fn_arm_iounmap_t)(volatile void *addr);
typedef int   (*fn_kalRxIndicateOnePkt_t)(void *prGlueInfo, void *prSwRfb);
typedef int   (*fn_netif_rx_t)(void *skb);
typedef int   (*fn_napi_gro_receive_t)(void *napi, void *skb);
typedef void  (*fn_napi_gro_flush_t)(void *napi, int flush_old);
typedef void  (*fn_local_bh_enable_ip_t)(ulong ip, u32 cnt);
typedef int   (*fn_test_and_clear_bit_t)(int nr, volatile ulong *addr);
typedef void  (*fn_kalSetEvent_t)(void *prGlueInfo);
typedef int   (*fn_hrtimer_cb_t)(void *timer);
typedef void  (*fn_hrtimer_init_t)(void *timer, int clock_id, u32 mode);
typedef int   (*fn_hrtimer_start_t)(void *timer, s64 tim_ns, u32 mode);
typedef int   (*fn_hrtimer_cancel_t)(void *timer);
typedef void  (*fn_msleep_t)(u32 msecs);
typedef void *(*fn_find_module_t)(const char *name);
typedef int   (*fn_try_module_get_t)(void *mod);
typedef void  (*fn_module_put_t)(void *mod);
typedef void *(*fn_wlanGetGlueInfo_t)(void);
typedef void  (*fn_nicQmUpdateWmmParms_t)(void *prAdapter, u8 ucBssIndex);
typedef void  (*fn_void_t)(void);

/* Resolved function pointers */
static fn_wiphy_register_t              p_wiphy_register;
static fn_p2pFuncBSSIDFindBssInfo_t     p_p2pFuncBSSIDFindBssInfo;
static fn_kalP2PIndicateRxMgmtFrame_t   p_kalP2PIndicateRxMgmtFrame;
static fn_p2pFuncValidateAuth_t         p_p2pFuncValidateAuth;
static fn_cnmStaRecChangeState_t        p_cnmStaRecChangeState;
static fn_cnmGetStaRecByAddress_t       p_cnmGetStaRecByAddress;
static fn_rsnGenerateRSNIE_t            p_orig_rsnGenerateRSNIE;
static fn_nicTxConfigPktControlFlag_t   p_nicTxConfigPktControlFlag;
static fn_nicTxConfigPktOption_t        p_nicTxConfigPktOption;
static fn_cfg80211_new_sta_t            p_cfg80211_new_sta;
static fn_start_ap_t                    p_orig_start_ap;
static fn_change_beacon_t               p_orig_change_beacon;
static fn_stop_ap_t                     p_orig_stop_ap;
static fn_add_key_t                     p_orig_add_key;
static fn_del_key_t                     p_orig_del_key;
static void                            *p_orig_set_def_mgmt_key;
static fn_proc_create_data_t            p_proc_create_data;
static fn_remove_proc_entry_t           p_remove_proc_entry;
static fn_copy_from_user_t              p_copy_from_user;
static fn_copy_to_user_t                p_copy_to_user;
static fn_arm_ioremap_t                 p_arm_ioremap;
static fn_arm_iounmap_t                 p_arm_iounmap;
static fn_msleep_t                      p_msleep;
static fn_kalRxIndicateOnePkt_t         p_orig_kalRxIndicateOnePkt;
static fn_netif_rx_t                    p_netif_rx;
static fn_netif_rx_t                    p_netif_rx_ni;
static fn_napi_gro_receive_t            p_napi_gro_receive;
static fn_napi_gro_flush_t              p_napi_gro_flush;
static fn_local_bh_enable_ip_t          p_local_bh_enable_ip;
static fn_test_and_clear_bit_t          p_test_and_clear_bit;
static fn_kalSetEvent_t                 p_kalSetTxEvent2Rx;
static u32                              g_rx_napi[24]; /* Linux 3.18.18 struct napi_struct (44 B; +0x10 gro_count, +0x18 dev, +0x1c gro_list) */
static u64                              g_rx_gro_timer[8]; /* sizeof(struct hrtimer) == 48 on Linux 3.18.18 ARM */
static void                            *g_rx_gro_glue;
static volatile ulong                   g_rx_thread_ti;
static volatile u8                      g_rx_gro_enabled  = 0u; /* Stock default OFF; enabled via /proc/s5_perf 1 */
static volatile u32                     g_rx_gro_max_pkts = 32u;
static volatile u32                     g_rx_gro_hold_us  = 1800u;
static volatile u32                     g_rx_gro_held_pkts;
static volatile u8                      g_rx_gro_armed;
static volatile u8                      g_rx_gro_flush_req;
static volatile u8                      g_rx_gro_tmr_inited;
static volatile u8                      g_timers_stopping;
static u8                               g_rx_gro_ready;
static u32                              g_rx_gro_pkts;
static u32                              g_rx_gro_flushes;
static u32                              g_rx_gro_tmr_cnt;
static u8                               g_proc_rx_gro_created;
static fn_kalSetEvent_t                 p_orig_kalSetEvent;
static fn_hrtimer_init_t                p_hrtimer_init;
static fn_hrtimer_start_t               p_hrtimer_start;
static fn_hrtimer_cancel_t              p_hrtimer_cancel;
static fn_hrtimer_cancel_t              p_hrtimer_try_to_cancel;
static u64                              g_tx_coal_timer[8]; /* sizeof(struct hrtimer) == 48 on Linux 3.18.18 ARM */
static void                            *g_tx_coal_glue;
static volatile u8                      g_tx_coal_armed;
static volatile u8                      g_tx_coal_inited;
static volatile u32                     g_sdio_hs_lock;
static volatile u32                     g_tx_coal_since_wake;
static volatile u32                     g_tx_coal_batch = 0u; /* Stock default OFF; enabled via /proc/s5_perf 1 */
static volatile u32                     g_tx_coal_us    = 1000u;
static u32                              g_tx_coal_imm_cnt;
static u32                              g_tx_coal_done_imm_cnt;
static u32                              g_tx_coal_tmr_cnt;
static u8                               g_proc_tx_coal_created;
static u8                              *g_hal_dbg_ptr;
static volatile u8                      g_rx_batch_more;
static u8                              *g_perf_adapter;
static u32                              g_perf_orig_rx2os;
static u8                               g_perf_orig_rxvhtba;
static u8                               g_perf_rvar_valid;
static u8                               g_perf_applied;
static u8                              *g_perf_tc1_adapter;
static u32                              g_perf_orig_tc1_minrsv;
static u32                              g_perf_orig_qlen_upd;
static u8                               g_perf_rqm_valid;
static u8                               g_perf_tc1_applied;
static u8                               g_perf_enabled;
static u8                               g_proc_perf_created;
static fn_wlanGetGlueInfo_t             p_wlanGetGlueInfo;
static fn_nicQmUpdateWmmParms_t         p_nicQmUpdateWmmParms;
static u8                               g_edca_orig_vi[10];
static u8                               g_edca_saved;
static u8                               g_edca_enabled;
static u8                               g_proc_edca_created;
static fn_find_module_t                 p_find_module;
static fn_try_module_get_t              p_try_module_get;
static fn_module_put_t                  p_module_put;
static fn_void_t                        p_rtnl_lock;
static fn_void_t                        p_rtnl_unlock;

/* Saved STA 5 GHz state for clean restoration on rmmod / rollback */
static int                              g_sta_5g_patched;
static fn_wlanGetGlueInfo_t             g_sta_get_glue;
static void                            *g_sta_prGlueInfo;
static u8                              *g_sta_band5_sym;
static u32                              g_sta_vht_supported_orig;
static u32                              g_sta_vht_cap_orig;
static u8                               g_sta_vht_mcs_orig[8];
static u32                              g_sta_n_ch_orig;
static u32                              g_sta_ch_flags_orig[64];
static u32                              g_sta_ch_orig_flags_orig[64];
static int                              g_sta_adapter_saved;
static u8                               g_sta_en5g_orig;
static u16                              g_sta_cc_orig;
static u32                              g_sta_rtype_orig;
static void                            *g_wlan_mod;
static u8                               g_proc_dma_created;
static u8                               g_proc_sdio_hs_created;
static u8                               g_sdio_hs_enabled;
static u8                               g_hal_dbg_saved;
static u8                               g_hal_dbg_orig;
static volatile s32                     g_active_hooks;
static u8                              *g_live_bss_sym;
static void                            *g_live_wiphy;
static u32                             *g_live_wiphy_feat_ptr;
static u32                              g_live_wiphy_feat_orig;
static u32                              g_tx_mgmt_log_cnt;
static u32                              g_sae_auth_log_cnt;
static u32                              g_add_key_log_cnt;

/* Fixed per-STA MFP capability table (supports up to 16 simultaneous SoftAP clients) */
#define S5_STA_MFP_MAX 16u
struct s5_sta_mfp_entry {
    u8 mac[6];
    u8 valid;
    u8 mfp;
};
static struct s5_sta_mfp_entry          g_sta_mfp_tbl[S5_STA_MFP_MAX];
static u32                              g_sta_mfp_rr;

static void s5_sta_mfp_clear_all(void)
{
    u32 i;
    for (i = 0u; i < S5_STA_MFP_MAX; ++i) {
        g_sta_mfp_tbl[i].valid = 0u;
        g_sta_mfp_tbl[i].mfp   = 0u;
    }
    g_sta_mfp_rr = 0u;
    __asm__ __volatile__("dmb ish" ::: "memory");
}

static void s5_sta_mfp_set(const u8 *mac, u8 mfp)
{
    u32 i, slot = S5_STA_MFP_MAX, k;
    if (!mac) return;
    for (i = 0u; i < S5_STA_MFP_MAX; ++i) {
        if (g_sta_mfp_tbl[i].valid &&
            g_sta_mfp_tbl[i].mac[0] == mac[0] && g_sta_mfp_tbl[i].mac[1] == mac[1] &&
            g_sta_mfp_tbl[i].mac[2] == mac[2] && g_sta_mfp_tbl[i].mac[3] == mac[3] &&
            g_sta_mfp_tbl[i].mac[4] == mac[4] && g_sta_mfp_tbl[i].mac[5] == mac[5]) {
            slot = i;
            break;
        }
        if (slot == S5_STA_MFP_MAX && !g_sta_mfp_tbl[i].valid)
            slot = i;
    }
    if (slot == S5_STA_MFP_MAX) {
        slot = g_sta_mfp_rr % S5_STA_MFP_MAX;
        g_sta_mfp_rr++;
    }
    g_sta_mfp_tbl[slot].valid = 0u;
    __asm__ __volatile__("dmb ish" ::: "memory");
    for (k = 0u; k < 6u; ++k) g_sta_mfp_tbl[slot].mac[k] = mac[k];
    g_sta_mfp_tbl[slot].mfp = mfp ? 1u : 0u;
    __asm__ __volatile__("dmb ish" ::: "memory");
    g_sta_mfp_tbl[slot].valid = 1u;
    __asm__ __volatile__("dmb ish" ::: "memory");
}

static u8 s5_sta_mfp_get(const u8 *mac)
{
    u32 i;
    if (!mac) return 0u;
    __asm__ __volatile__("dmb ish" ::: "memory");
    for (i = 0u; i < S5_STA_MFP_MAX; ++i) {
        if (g_sta_mfp_tbl[i].valid &&
            g_sta_mfp_tbl[i].mac[0] == mac[0] && g_sta_mfp_tbl[i].mac[1] == mac[1] &&
            g_sta_mfp_tbl[i].mac[2] == mac[2] && g_sta_mfp_tbl[i].mac[3] == mac[3] &&
            g_sta_mfp_tbl[i].mac[4] == mac[4] && g_sta_mfp_tbl[i].mac[5] == mac[5]) {
            return g_sta_mfp_tbl[i].mfp;
        }
    }
    return 0u;
}

static int s5_parse_rsn_cap(const u8 *rsn, u32 rsn_len, u16 *out_cap)
{
    u32 off = 8u; /* tag(1) + len(1) + ver(2) + grp(4) */
    u16 pw_cnt, akm_cnt;
    if (!rsn || rsn_len < 12u || rsn[0] != 0x30u)
        return 0;
    pw_cnt = (u16)rsn[off] | ((u16)rsn[off + 1u] << 8);
    off += 2u + (u32)pw_cnt * 4u;
    if (off + 2u > rsn_len)
        return 0;
    akm_cnt = (u16)rsn[off] | ((u16)rsn[off + 1u] << 8);
    off += 2u + (u32)akm_cnt * 4u;
    if (off + 2u > rsn_len)
        return 0;
    if (out_cap)
        *out_cap = (u16)rsn[off] | ((u16)rsn[off + 1u] << 8);
    return 1;
}

/* Trampoline return addresses (used directly by naked ARM ASM stubs) */
u32 g_auth_cont_addr;      /* authCheckRxAuthFrameTransSeq + 0xc8 */
u32 g_auth_ret_addr;       /* authCheckRxAuthFrameTransSeq + 0x120 */
u32 g_akm_ok_addr;         /* rsnParserCheckForRSNCCMPPSK + 0xfc */
u32 g_akm_fail_addr;       /* rsnParserCheckForRSNCCMPPSK + 0xf4 */
u32 g_addkey_alg_ret;      /* wlanoidSetAddP2PKey + 0x26c */
u32 g_addkey_gtk_ret;      /* wlanoidSetAddP2PKey + 0x430 */
u32 g_addkey_def_ret;      /* wlanoidSetAddP2PKey + 0x580 */
u32 g_sa_query_ret_addr;   /* nicRxProcessActionFrame + 0x2f0 */

/* Patch state for atomic rollback on cleanup_module */
struct code_patch {
    u32 *addr;
    u32  orig;
    u32  applied;
};

enum {
    PATCH_BEACON_AKM = 0,
    PATCH_WIPHY_REG,
    PATCH_AUTH_RX,
    PATCH_ASSOC_AKM,
    PATCH_ADDKEY_ALG,
    PATCH_ADDKEY_GTK,
    PATCH_ADDKEY_DEF,
    PATCH_BIP_CHECK,
    PATCH_TX_MGMT,
    PATCH_NEW_STA,
    PATCH_SA_QUERY_RX,
    PATCH_RX_BATCH_LOOP,
    PATCH_RX_NETIF,
    PATCH_RX_WAKE_FLUSH,
    PATCH_TX_WAKEUP,
    PATCH_TX_DONE_WAKEUP,
    PATCH_COUNT
};

static struct code_patch g_patches[PATCH_COUNT];
static u16  *g_mgmt_ap_rx;
static u16  *g_mgmt_go_rx;
static void **g_ops_add_key;
static void **g_ops_del_key;
static void **g_ops_set_def_mgmt_key;
static void **g_ops_start_ap;
static void **g_ops_change_beacon;
static void **g_ops_stop_ap;
static void **g_ie_slot_bcn;
static void **g_ie_slot_prsp;
static void **g_ie_slot_p2p_prsp;
static u8    g_ap_rsn_ie[40];
static u8    g_ap_rsnxe_ie[16];
static volatile u32 g_ap_ie_seq;
static volatile u32 g_ap_rsn_ie_len;
static volatile u32 g_ap_rsnxe_len;
static u32   g_sae_rx_commit_cnt;
static u32   g_sae_rx_confirm_cnt;
static u32   g_bip_key_cnt;
static u32   g_sa_query_rx_cnt;

/* ARMv7 SMP-safe I-cache / D-cache coherency after patching a 32-bit instruction */
static void flush_code_word(void *addr)
{
    ulong a = ((ulong)addr) & ~31UL;
    __asm__ __volatile__(
        "mcr p15, 0, %0, c7, c11, 1\n\t" /* DCCMVAU: clean D-cache to PoU */
        "dsb ish\n\t"
        "mcr p15, 0, %1, c7, c1, 0\n\t"  /* ICIALLUIS: SMP invalidate I-cache */
        "mcr p15, 0, %1, c7, c1, 6\n\t"  /* BPIALLIS: SMP invalidate branch pred */
        "dsb ish\n\t"
        "isb\n\t"
        :
        : "r"(a), "r"(0)
        : "memory");
}

static int encode_arm_branch(u32 from, u32 to, u32 cond_op, u32 *out_insn)
{
    s32 delta = (s32)(to - (from + 8u));
    if ((delta & 3) != 0)
        return -1;
    if (delta < -33554432 || delta > 33554428)
        return -1;
    *out_insn = cond_op | (((u32)(delta >> 2)) & 0x00ffffffu);
    return 0;
}

static int apply_patch(int idx, u32 *addr, u32 expected_orig, u32 mask, u32 new_word)
{
    u32 cur = *addr;
    if ((cur & mask) != (expected_orig & mask)) {
        printk(KERN_ERR "[s5_sae] patch %d mismatch @ %p: got 0x%08x expected 0x%08x (mask 0x%08x)\n",
               idx, addr, cur, expected_orig, mask);
        return -1;
    }
    g_patches[idx].addr = addr;
    g_patches[idx].orig = cur;
    *addr = new_word;
    flush_code_word(addr);
    g_patches[idx].applied = 1;
    return 0;
}

static int s5_sdio_hs_apply(int enable);
static int s5_edca_apply(int enable, u16 cwmin, u16 cwmax, u16 txop, u16 aifsn);

static void revert_all_patches(void)
{
    int i;
    if (g_ops_add_key && p_orig_add_key) {
        *g_ops_add_key = (void *)p_orig_add_key;
        g_ops_add_key = NULL;
    }
    if (g_ops_del_key && p_orig_del_key) {
        *g_ops_del_key = (void *)p_orig_del_key;
        g_ops_del_key = NULL;
    }
    if (g_ops_set_def_mgmt_key) {
        *g_ops_set_def_mgmt_key = p_orig_set_def_mgmt_key;
        g_ops_set_def_mgmt_key = NULL;
    }
    if (g_ops_start_ap && p_orig_start_ap) {
        *g_ops_start_ap = (void *)p_orig_start_ap;
        g_ops_start_ap = NULL;
    }
    if (g_ops_change_beacon && p_orig_change_beacon) {
        *g_ops_change_beacon = (void *)p_orig_change_beacon;
        g_ops_change_beacon = NULL;
    }
    if (g_ops_stop_ap && p_orig_stop_ap) {
        *g_ops_stop_ap = (void *)p_orig_stop_ap;
        g_ops_stop_ap = NULL;
    }
    if (g_ie_slot_bcn && p_orig_rsnGenerateRSNIE) {
        *g_ie_slot_bcn = (void *)p_orig_rsnGenerateRSNIE;
        g_ie_slot_bcn = NULL;
    }
    if (g_ie_slot_prsp && p_orig_rsnGenerateRSNIE) {
        *g_ie_slot_prsp = (void *)p_orig_rsnGenerateRSNIE;
        g_ie_slot_prsp = NULL;
    }
    if (g_ie_slot_p2p_prsp && p_orig_rsnGenerateRSNIE) {
        *g_ie_slot_p2p_prsp = (void *)p_orig_rsnGenerateRSNIE;
        g_ie_slot_p2p_prsp = NULL;
    }
    __asm__ __volatile__("dmb ish" ::: "memory");
    g_ap_ie_seq++;
    __asm__ __volatile__("dmb ish" ::: "memory");
    g_ap_rsn_ie_len = 0u;
    g_ap_rsnxe_len  = 0u;
    __asm__ __volatile__("dmb ish" ::: "memory");
    g_ap_ie_seq++;
    s5_sta_mfp_clear_all();
    if (g_sta_5g_patched) {
        if (p_rtnl_lock) p_rtnl_lock();
        if (g_sta_band5_sym) {
            u8 *chans = *(u8 **)(g_sta_band5_sym + 0x00u);
            u32 n_ch  = *(u32 *)(g_sta_band5_sym + 0x0cu);
            u32 i_ch;
            /* struct ieee80211_supported_band (Linux 3.18 ARMv7, sizeof == 0x3c):
             * +0x2c: u8 vht_supported (+3B pad), +0x30: u32 cap, +0x34..+0x3b: 8B vht_mcs */
            *(u32 *)(g_sta_band5_sym + 0x2cu) = g_sta_vht_supported_orig;
            *(u32 *)(g_sta_band5_sym + 0x30u) = g_sta_vht_cap_orig;
            for (i_ch = 0u; i_ch < 8u; ++i_ch)
                *(g_sta_band5_sym + 0x34u + i_ch) = g_sta_vht_mcs_orig[i_ch];
            if (chans && n_ch == g_sta_n_ch_orig && n_ch <= 64u) {
                for (i_ch = 0u; i_ch < n_ch; ++i_ch) {
                    u8 *ch = chans + i_ch * 0x34u;
                    *(u32 *)(ch + 0x08u) = g_sta_ch_flags_orig[i_ch];
                    *(u32 *)(ch + 0x1cu) = g_sta_ch_orig_flags_orig[i_ch];
                }
            }
        }
        if (g_sta_adapter_saved && g_sta_prGlueInfo &&
            g_sta_get_glue && g_sta_get_glue() == g_sta_prGlueInfo &&
            (*(volatile u32 *)((u8 *)g_sta_prGlueInfo + 0xd8u) & 1u) == 0u) {
            void *prAdapter = *(void **)((u8 *)g_sta_prGlueInfo + 0x6e4u);
            if (prAdapter && (u32)prAdapter >= 0xC0001000u) {
                *((u8 *)prAdapter + 0x31cf7u)             = g_sta_en5g_orig;
                *(u16 *)((u8 *)prAdapter + 0x117a8u)      = g_sta_cc_orig;
                *(u32 *)((u8 *)g_sta_prGlueInfo + 0x428u) = g_sta_rtype_orig;
            }
        }
        if (p_rtnl_unlock) p_rtnl_unlock();
        g_sta_5g_patched    = 0;
        g_sta_adapter_saved = 0;
        g_sta_prGlueInfo    = NULL;
        g_sta_band5_sym     = NULL;
        g_sta_get_glue      = NULL;
    }
    if ((g_perf_applied && g_perf_adapter) || (g_perf_tc1_applied && g_perf_tc1_adapter)) {
        if (p_rtnl_lock) p_rtnl_lock();
        void *cur_glue = p_wlanGetGlueInfo ? p_wlanGetGlueInfo() : NULL;
        u8 *cur_ad = (cur_glue && (*(volatile u32 *)((u8 *)cur_glue + 0xd8u) & 1u) == 0u)
                     ? *(u8 **)((u8 *)cur_glue + 0x6e4u) : NULL;
        if (g_perf_applied && g_perf_adapter) {
            if (cur_ad == g_perf_adapter) {
                *(u32 *)(g_perf_adapter + 0x318b0u) = g_perf_orig_rx2os;
                *(u8  *)(g_perf_adapter + 0x316c4u) = g_perf_orig_rxvhtba;
            }
            g_perf_applied = 0u;
            g_perf_adapter = NULL;
        }
        if (g_perf_tc1_applied && g_perf_tc1_adapter) {
            if (cur_ad == g_perf_tc1_adapter) {
                *(u32 *)(g_perf_tc1_adapter + 0x31c18u) = g_perf_orig_tc1_minrsv;
                if (g_perf_orig_qlen_upd)
                    *(u32 *)(g_perf_tc1_adapter + 0x31c48u) = g_perf_orig_qlen_upd;
            }
            g_perf_tc1_applied = 0u;
            g_perf_tc1_adapter = NULL;
        }
        if (p_rtnl_unlock) p_rtnl_unlock();
    }
    if (g_live_wiphy_feat_ptr && g_live_bss_sym && g_live_wiphy) {
        /* Guard against UAF if ap0/wiphy was already destroyed before rmmod s5_sae */
        if (p_rtnl_lock) p_rtnl_lock();
        void *prP2pInfo = *(void **)(g_live_bss_sym + 4u);
        void *cur_wiphy = prP2pInfo ? *(void **)prP2pInfo : NULL;
        if (cur_wiphy == g_live_wiphy)
            *g_live_wiphy_feat_ptr = g_live_wiphy_feat_orig;
        if (p_rtnl_unlock) p_rtnl_unlock();
    }
    g_live_wiphy_feat_ptr = NULL;
    g_live_wiphy = NULL;
    g_live_bss_sym = NULL;
    if (g_proc_sdio_hs_created && p_remove_proc_entry) {
        p_remove_proc_entry("s5_sdio_hs", NULL);
        g_proc_sdio_hs_created = 0u;
    }
    if (g_sdio_hs_enabled) {
        u32 tries;
        for (tries = 0u; tries < 3u; ++tries) {
            if (s5_sdio_hs_apply(0) != -16) break;
            if (p_msleep) p_msleep(5u);
        }
    }
    if (g_hal_dbg_saved && g_hal_dbg_ptr) {
        g_hal_dbg_ptr[1] = g_hal_dbg_orig;
        g_hal_dbg_saved  = 0u;
    }
    if (g_proc_perf_created && p_remove_proc_entry) {
        p_remove_proc_entry("s5_perf", NULL);
        g_proc_perf_created = 0u;
    }
    g_perf_enabled   = 0u;
    g_rx_gro_enabled = 0u;
    g_tx_coal_batch  = 0u;
    if (g_proc_rx_gro_created && p_remove_proc_entry) {
        p_remove_proc_entry("s5_rx_gro", NULL);
        g_proc_rx_gro_created = 0u;
    }
    if (g_proc_tx_coal_created && p_remove_proc_entry) {
        p_remove_proc_entry("s5_tx_coal", NULL);
        g_proc_tx_coal_created = 0u;
    }
    if (g_proc_edca_created && p_remove_proc_entry) {
        p_remove_proc_entry("s5_edca", NULL);
        g_proc_edca_created = 0u;
    }
    if (g_edca_enabled || g_edca_saved) {
        (void)s5_edca_apply(0, 0u, 0u, 0u, 0u);
    }
    g_rx_batch_more = 0u;
    if (g_proc_dma_created && p_remove_proc_entry) {
        p_remove_proc_entry("s5_dma", NULL);
        g_proc_dma_created = 0u;
    }
    if (g_mgmt_ap_rx) {
        *g_mgmt_ap_rx = 0x2010u;
        g_mgmt_ap_rx = NULL;
    }
    if (g_mgmt_go_rx) {
        *g_mgmt_go_rx = 0x2010u;
        g_mgmt_go_rx = NULL;
    }
    for (i = PATCH_COUNT - 1; i >= 0; i--) {
        if (g_patches[i].applied && g_patches[i].addr) {
            *g_patches[i].addr = g_patches[i].orig;
            flush_code_word(g_patches[i].addr);
            g_patches[i].applied = 0;
        }
    }
    /* Freeze timer arming under IRQ-disable AFTER code patches are reverted; actual
     * hrtimer_cancel() MUST run strictly AFTER s5_drain_active_hooks() so no in-flight
     * hook can re-arm a timer into freed module memory! */
    {
        ulong flags;
        __asm__ __volatile__("mrs %0, cpsr\n\tcpsid i" : "=r"(flags) :: "memory");
        g_timers_stopping = 1u;
        __asm__ __volatile__("msr cpsr_c, %0" :: "r"(flags) : "memory");
    }
}

static void s5_cancel_timers_after_drain(void)
{
    if (g_rx_gro_tmr_inited && p_hrtimer_cancel) {
        (void)p_hrtimer_cancel((void *)g_rx_gro_timer);
        g_rx_gro_armed      = 0u;
        g_rx_gro_flush_req  = 0u;
        g_rx_gro_tmr_inited = 0u;
        g_rx_gro_glue       = NULL;
    }
    if (g_tx_coal_inited && p_hrtimer_cancel) {
        (void)p_hrtimer_cancel((void *)g_tx_coal_timer);
        g_tx_coal_armed  = 0u;
        g_tx_coal_inited = 0u;
    }
    if (g_tx_coal_glue && p_orig_kalSetEvent) {
        void *glue = g_tx_coal_glue;
        g_tx_coal_glue = NULL;
        if (p_wlanGetGlueInfo && p_wlanGetGlueInfo() == glue &&
            (*(volatile u32 *)((u8 *)glue + 0xd8u) & 1u) == 0u)
            p_orig_kalSetEvent(glue);
    }
}

/* =========================================================================
 * Hook 3: cfg80211_ops.set_default_mgmt_key / add_key / del_key
 *         MT6630 wlanoidSetAddP2PKey maps BOTH GTK (key_idx=1..3, CCMP) and
 *         IGTK (key_idx=4..5, BIP) onto the SAME hardware broadcast WTBL slot
 *         (prBssInfo->ucBMCWlanIndex) with ucTxKey=1, causing IGTK (alg=6 BIP)
 *         to clobber the broadcast WTBL's CCMP cipher and break AP broadcast
 *         TX (ARP/DHCP Offer/mDNS)! Intercept IGTK (key_index >= 4) cleanly
 *         while keeping hostapd's EAPOL M3/4 IGTK KDE and unicast PTK MFP intact.
 * ========================================================================= */
static int s5_add_key_hook(void *wiphy, void *netdev, u8 key_index, u8 pairwise,
                           const u8 *mac_addr, void *params)
{
    int rc = 0;
    int pinned = (p_try_module_get && p_try_module_get(&__this_module)) ? 1 : 0;
    __sync_fetch_and_add(&g_active_hooks, 1);
    if (!pinned && p_try_module_get) {
        if (p_orig_add_key)
            rc = p_orig_add_key(wiphy, netdev, key_index, pairwise, mac_addr, params);
        __sync_fetch_and_sub(&g_active_hooks, 1);
        return rc;
    }
    if (key_index >= 4u && !pairwise) {
        g_bip_key_cnt++;
        printk(KERN_INFO "[s5_sae] add_key IGTK idx=%u skipped HW WTBL (preserve CCMP GTK)\n",
               (u32)key_index);
        rc = 0;
    } else if (p_orig_add_key) {
        rc = p_orig_add_key(wiphy, netdev, key_index, pairwise, mac_addr, params);
        if (g_add_key_log_cnt < 16u) {
            g_add_key_log_cnt++;
            printk(KERN_INFO "[s5_sae] add_key idx=%u pw=%u mac=%u rc=%d\n",
                   (u32)key_index, (u32)pairwise, mac_addr ? 1u : 0u, rc);
        }
    }
    __sync_fetch_and_sub(&g_active_hooks, 1);
    if (pinned && p_module_put) p_module_put(&__this_module);
    return rc;
}

static int s5_del_key_hook(void *wiphy, void *netdev, u8 key_index, u8 pairwise,
                           const u8 *mac_addr)
{
    int rc = 0;
    int pinned = (p_try_module_get && p_try_module_get(&__this_module)) ? 1 : 0;
    __sync_fetch_and_add(&g_active_hooks, 1);
    if (!pinned && p_try_module_get) {
        if (p_orig_del_key)
            rc = p_orig_del_key(wiphy, netdev, key_index, pairwise, mac_addr);
        __sync_fetch_and_sub(&g_active_hooks, 1);
        return rc;
    }
    if (key_index >= 4u && !pairwise) {
        rc = 0;
    } else if (p_orig_del_key) {
        rc = p_orig_del_key(wiphy, netdev, key_index, pairwise, mac_addr);
    }
    __sync_fetch_and_sub(&g_active_hooks, 1);
    if (pinned && p_module_put) p_module_put(&__this_module);
    return rc;
}

static int s5_set_default_mgmt_key(void *wiphy, void *netdev, u8 key_index)
{
    int pinned = (p_try_module_get && p_try_module_get(&__this_module)) ? 1 : 0;
    __sync_fetch_and_add(&g_active_hooks, 1);
    if (!pinned && p_try_module_get) {
        __sync_fetch_and_sub(&g_active_hooks, 1);
        return 0;
    }
    (void)wiphy;
    (void)netdev;
    printk(KERN_INFO "[s5_sae] set_default_mgmt_key idx=%u\n", (u32)key_index);
    __sync_fetch_and_sub(&g_active_hooks, 1);
    if (pinned && p_module_put) p_module_put(&__this_module);
    return 0;
}

/* =========================================================================
 * Hook 4: wiphy_register wrapper — enable NL80211_FEATURE_SAE (0x20) +
 *         5 GHz 802.11ac VHT80 capability & non-DFS UNII-1/3 channel unlock
 *         (stock wlan_gen3.ko leaves mtk_p2p_band_5ghz.vht_cap zeroed and
 *          Linux 3.18 world regdom without CRDA marks 5GHz channels NO_IR)
 * ========================================================================= */
static void s5_patch_wiphy_5g_vht(void *wiphy)
{
    u8 *band5;
    if (!wiphy) return;
    band5 = *(u8 **)((u8 *)wiphy + 0xa4u); /* wiphy->bands[IEEE80211_BAND_5GHZ] */
    if (!band5 || *(u32 *)(band5 + 0x08u) != 1u) return;

    /* Populate struct ieee80211_sta_vht_cap at band5 + 0x2c (16 bytes, verified
     * from wlan_gen3.ko mtk_p2p_band_5ghz + rlmFillVhtCapIEByAdapter) */
    *(u8  *)(band5 + 0x2cu) = 1u;            /* vht_supported = true */
    *(u32 *)(band5 + 0x30u) = 0x03800130u;   /* MAX_AMPDU=7, RX_STBC_1, SGI_80, RX_LDPC */
    *(u16 *)(band5 + 0x34u) = 0xfffeu;       /* rx_mcs_map: 1SS MCS 0-9 */
    *(u16 *)(band5 + 0x36u) = 0u;            /* rx_highest */
    *(u16 *)(band5 + 0x38u) = 0xfffeu;       /* tx_mcs_map: 1SS MCS 0-9 */
    *(u16 *)(band5 + 0x3au) = 0u;            /* tx_highest */
}

static void s5_patch_wiphy_5g_chans(void *wiphy, u16 target_freq, u32 chan_width)
{
    u8 *band5, *chans;
    u32 n_ch, i, unlocked = 0u, ch36_before = 0xffffffffu;
    void *prGlueInfo, *prAdapter;
    if (!wiphy) return;

    s5_patch_wiphy_5g_vht(wiphy);

    band5 = *(u8 **)((u8 *)wiphy + 0xa4u);
    if (!band5 || *(u32 *)(band5 + 0x08u) != 1u) return;
    chans = *(u8 **)(band5 + 0x00u);
    n_ch  = *(u32 *)(band5 + 0x0cu);
    if (!chans || n_ch == 0u || n_ch > 64u) return;

    for (i = 0u; i < n_ch; ++i) {
        u8 *ch = chans + i * 0x34u; /* sizeof(struct ieee80211_channel) == 0x34 */
        u16 freq = *(u16 *)(ch + 0x04u);
        if (freq == 5180u) ch36_before = *(u32 *)(ch + 0x08u);
        /* Unlock non-DFS UNII-1 (ch 36..48) and UNII-3 (ch 149..165) for SoftAP */
        if ((freq >= 5180u && freq <= 5240u) || (freq >= 5745u && freq <= 5825u)) {
            *(u32 *)(ch + 0x08u) = 0u; /* flags = 0 (clear NO_IR / NO_80MHZ / DISABLED) */
            *(u32 *)(ch + 0x1cu) = 0u; /* orig_flags = 0 */
            unlocked++;
        }
    }

    /* Configure MT6630 AP bandwidth & HT40 secondary-channel offset (SCO) accurately
     * for the requested frequency & Linux 3.18 nl80211_chan_width:
     *   - 2.4 GHz or explicit 20 MHz (width 0=20_NOHT, 1=20): bw=0, sco=0 (CHNL_EXT_SCN)
     *   - 5 GHz 40/80 MHz (or init default width=0xFFFFFFFF): bw=2 (80MHz) or 1 (40MHz) + SCA/SCB */
    prGlueInfo = *(void **)((u8 *)wiphy + 0x1e0u);
    prAdapter  = prGlueInfo ? *(void **)((u8 *)prGlueInfo + 0x6e4u) : NULL;
    if (prAdapter) {
        u8 *p_ap_bw  = (u8 *)prAdapter + 0x316bfu;
        u8 *p_p2p_bw = (u8 *)prAdapter + 0x316c0u;
        u8 *p_ap_sco = (u8 *)prAdapter + 0x316bau;
        u8 *p_en5g   = (u8 *)prAdapter + 0x31cf7u;
        u16 *p_cc    = (u16 *)((u8 *)prAdapter + 0x117a8u);
        u32 *p_dom   = (u32 *)((u8 *)prAdapter + 0x319d8u);
        u32 *p_rtype = (u32 *)((u8 *)prGlueInfo + 0x428u);
        u8 old_ap = *p_ap_bw, old_en5g = *p_en5g, old_sco = *p_ap_sco;
        u16 old_cc = *p_cc;
        u32 old_rt = *p_rtype;
        *p_en5g = 1u;       /* fgEnable5GBand = TRUE */
        if ((target_freq >= 2400u && target_freq < 2500u) ||
            (target_freq >= 5000u && (chan_width == 0u || chan_width == 1u))) {
            *p_ap_bw  = 0u; /* 20 MHz */
            *p_ap_sco = 0u; /* CHNL_EXT_SCN */
        } else {
            u8 want_bw = (chan_width == 2u) ? 1u : 2u; /* 40MHz vs 80MHz */
            *p_ap_bw = want_bw;
            if (*p_p2p_bw < want_bw) *p_p2p_bw = want_bw;
            if (target_freq == 5200u || target_freq == 5240u ||
                target_freq == 5765u || target_freq == 5805u) {
                *p_ap_sco = 3u; /* CHNL_EXT_SCB (HT40-) */
            } else {
                *p_ap_sco = 1u; /* CHNL_EXT_SCA (HT40+) */
            }
        }
        if (*p_cc != 0x5553u || *p_rtype != 0u) {
            *p_cc    = 0x5553u; /* "US": UNII-1 ch36+40+44+48 & UNII-3 legal */
            *p_rtype = 0u;      /* Force lookup by u2CountryCode="US" */
            *p_dom   = 0u;      /* Force rlmDomainGetDomainInfo() reload */
        }
        printk(KERN_INFO "[s5_sae] chcfg freq=%u w=%u ch36=0x%x->0 ap_bw=%u->%u en5g=%u->1 sco=%u->%u rtype=%u->0 cc=0x%04x\n",
               (u32)target_freq, chan_width, ch36_before, (u32)old_ap, (u32)*p_ap_bw,
               (u32)old_en5g, (u32)old_sco, (u32)*p_ap_sco, old_rt, (u32)old_cc);
    } else {
        printk(KERN_INFO "[s5_sae] 5GHz VHT80 ready: ch36_flags=0x%x->0 unlocked=%u (adapter=NULL)\n",
               ch36_before, unlocked);
    }
}

/* Unlock 5 GHz channels + VHT80 on wlan0's primary STA wiphy (mtk_band_5ghz)
 * so wpa_supplicant scans and associates on 5 GHz UNII-1/2/2e/3 channels.
 * NOTE: Linux 3.18 kallsyms omits data symbols (CONFIG_KALLSYMS_ALL=n), so read
 * wiphy->bands[IEEE80211_BAND_5GHZ] directly from sta_wiphy instead of looking up
 * the data symbol `mtk_band_5ghz`. */
static void s5_unlock_sta_wiphy_5g(fn_wlanGetGlueInfo_t get_glue)
{
    void *prGlueInfo, *prAdapter;
    u8 *sta_wiphy, *band5, *chans;
    u32 n_ch, i, unlocked = 0u;
    u32 ch36_before = 0xffffffffu, ch48_before = 0xffffffffu, ch149_before = 0xffffffffu;
    if (!get_glue) return;
    if (p_rtnl_lock) p_rtnl_lock();
    prGlueInfo = get_glue();
    if (!prGlueInfo) {
        if (p_rtnl_unlock) p_rtnl_unlock();
        return;
    }

    /* Verified in wlan_gen3.ko mtk_cfg80211_scan: prGlueInfo == wiphy_priv(wiphy) == wiphy + 0x1e0 */
    sta_wiphy = (u8 *)prGlueInfo - 0x1e0u;
    band5 = *(u8 **)(sta_wiphy + 0xa4u); /* wiphy->bands[IEEE80211_BAND_5GHZ] */
    if (!band5 || *(u32 *)(band5 + 0x08u) != 1u) {
        printk(KERN_ERR "[s5_sae] sta 5GHz skip: wiphy=%p band5=%p\n", sta_wiphy, band5);
        if (p_rtnl_unlock) p_rtnl_unlock();
        return;
    }

    /* Snapshot original VHT & channel flags for clean rmmod restoration:
     * +0x2c: u8 vht_supported (+3B pad), +0x30: u32 cap, +0x34..+0x3b: 8B vht_mcs */
    g_sta_get_glue           = get_glue;
    g_sta_prGlueInfo         = prGlueInfo;
    g_sta_band5_sym          = band5;
    g_sta_vht_supported_orig = *(u32 *)(band5 + 0x2cu);
    g_sta_vht_cap_orig       = *(u32 *)(band5 + 0x30u);
    for (i = 0u; i < 8u; ++i)
        g_sta_vht_mcs_orig[i] = *(band5 + 0x34u + i);
    g_sta_n_ch_orig          = 0u;
    g_sta_adapter_saved      = 0;

    s5_patch_wiphy_5g_vht(sta_wiphy);

    chans = *(u8 **)(band5 + 0x00u);
    n_ch  = *(u32 *)(band5 + 0x0cu);
    if (chans && n_ch > 0u && n_ch <= 64u) {
        g_sta_n_ch_orig = n_ch;
        for (i = 0u; i < n_ch; ++i) {
            u8 *ch = chans + i * 0x34u;
            u16 freq = *(u16 *)(ch + 0x04u);
            g_sta_ch_flags_orig[i]      = *(u32 *)(ch + 0x08u);
            g_sta_ch_orig_flags_orig[i] = *(u32 *)(ch + 0x1cu);
            if (freq == 5180u) ch36_before  = *(u32 *)(ch + 0x08u);
            if (freq == 5240u) ch48_before  = *(u32 *)(ch + 0x08u);
            if (freq == 5745u) ch149_before = *(u32 *)(ch + 0x08u);
            if ((freq >= 5180u && freq <= 5240u) || (freq >= 5745u && freq <= 5825u)) {
                /* Non-DFS UNII-1 (36..48) & UNII-3 (149..165): fully open */
                *(u32 *)(ch + 0x08u) = 0u;
                *(u32 *)(ch + 0x1cu) = 0u;
                unlocked++;
            } else if (freq >= 5260u && freq <= 5700u) {
                /* DFS UNII-2/2e (52..140): clear DISABLED/NO_HT40/NO_80MHZ so STA can scan/join */
                u32 clr = 0x01u | 0x10u | 0x20u | 0x80u;
                *(u32 *)(ch + 0x08u) &= ~clr;
                *(u32 *)(ch + 0x1cu) &= ~clr;
                unlocked++;
            }
        }
    }

    prAdapter = *(void **)((u8 *)prGlueInfo + 0x6e4u);
    if (prAdapter && (u32)prAdapter >= 0xC0001000u) {
        u8  *p_en5g  = (u8 *)prAdapter + 0x31cf7u;
        u16 *p_cc    = (u16 *)((u8 *)prAdapter + 0x117a8u);
        u32 *p_dom   = (u32 *)((u8 *)prAdapter + 0x319d8u);
        u32 *p_rtype = (u32 *)((u8 *)prGlueInfo + 0x428u);
        u8   old_en5g = *p_en5g;
        u16  old_cc   = *p_cc;
        g_sta_en5g_orig     = old_en5g;
        g_sta_cc_orig       = old_cc;
        g_sta_rtype_orig    = *p_rtype;
        g_sta_adapter_saved = 1;
        *p_en5g = 1u; /* fgEnable5GBand = TRUE */
        if (*p_cc != 0x5553u || *p_rtype != 0u) {
            *p_cc    = 0x5553u; /* "US": UNII-1/2/2e/3 */
            *p_rtype = 0u;      /* Lookup by u2CountryCode */
            *p_dom   = 0u;      /* Reload rlmDomainGetDomainInfo() */
        }
        /* Snapshot wlan_gen3.ko rWifiVar & rQM stock values (leave 100% stock at init;
         * only apply tuned values when /proc/s5_perf 1 is requested!). */
        {
            u8  *ad = (u8 *)prAdapter;
            u32 *p_rx2os = (u32 *)(ad + 0x318b0u);
            u8  *p_vhtba = (u8  *)(ad + 0x316c4u);
            if (*p_rx2os == 4u && *p_vhtba == 32u) {
                g_perf_adapter      = ad;
                g_perf_orig_rx2os   = *p_rx2os;
                g_perf_orig_rxvhtba = *p_vhtba;
                g_perf_rvar_valid   = 1u;
            }
            {
                u32 *p_tc0_rsv = (u32 *)(ad + 0x31c14u);
                u32 *p_tc1_rsv = (u32 *)(ad + 0x31c18u);
                u32 *p_tc4_rsv = (u32 *)(ad + 0x31c24u);
                u32 *p_ql_upd  = (u32 *)(ad + 0x31c48u);
                if (*p_tc0_rsv == 0u && *p_tc1_rsv == 1u && *p_tc4_rsv == 2u) {
                    g_perf_tc1_adapter     = ad;
                    g_perf_orig_tc1_minrsv = *p_tc1_rsv;
                    g_perf_orig_qlen_upd   = (*p_ql_upd == 60u) ? 60u : 0u;
                    g_perf_rqm_valid       = 1u;
                }
            }
        }
        printk(KERN_INFO "[s5_sae] sta 5GHz unlocked: wiphy=%p band5=%p n=%u ch=%u f36=0x%x f48=0x%x f149=0x%x en5g=%u->1 cc=0x%04x->0x5553\n",
               sta_wiphy, band5, n_ch, unlocked, ch36_before, ch48_before, ch149_before,
               (u32)old_en5g, (u32)old_cc);
    } else {
        printk(KERN_INFO "[s5_sae] sta 5GHz unlocked: wiphy=%p band5=%p n=%u ch=%u (adapter=NULL)\n",
               sta_wiphy, band5, n_ch, unlocked);
    }
    g_sta_5g_patched = 1;
    if (p_rtnl_unlock) p_rtnl_unlock();
}

static int s5_wiphy_register_hook(void *wiphy)
{
    int rc;
    int pinned = (p_try_module_get && p_try_module_get(&__this_module)) ? 1 : 0;
    __sync_fetch_and_add(&g_active_hooks, 1);
    if (!pinned && p_try_module_get) {
        rc = p_wiphy_register(wiphy);
        __sync_fetch_and_sub(&g_active_hooks, 1);
        return rc;
    }
    if (wiphy) {
        u32 *p_features = (u32 *)((u8 *)wiphy + 0x2cu);
        *p_features |= 0x20u; /* NL80211_FEATURE_SAE */
        s5_patch_wiphy_5g_vht(wiphy);
        printk(KERN_INFO "[s5_sae] wiphy_register(%p): features=0x%08x (+SAE +VHT)\n",
               wiphy, *p_features);
    }
    rc = p_wiphy_register(wiphy);
    if (rc == 0 && wiphy) {
        /* Clear world-regdom NO_IR flags applied during wiphy_register() */
        s5_patch_wiphy_5g_chans(wiphy, 0u, 0xffffffffu);
    }
    __sync_fetch_and_sub(&g_active_hooks, 1);
    if (pinned && p_module_put) p_module_put(&__this_module);
    return rc;
}

/* =========================================================================
 * Hook 5: RX SAE Auth intercept + STA_RECORD_T STA_STATE_2 sync
 * ========================================================================= */
int s5_handle_rx_sae_auth(void *prAdapter, void *prSwRfb, u8 *prAuthFrame)
{
    void *prBssInfo;
    void *prGlueInfo;
    u16 seq, status;

    if (!prAdapter || !prSwRfb || !prAuthFrame)
        return 0;

    __sync_fetch_and_add(&g_active_hooks, 1);

    /* Check if BSSID (frame + 16) matches an active AP/P2P BSS */
    prBssInfo = p_p2pFuncBSSIDFindBssInfo(prAdapter, prAuthFrame + 16);
    if (!prBssInfo || *((u8 *)prBssInfo + 0x19) == 0) { /* fgIsNetActive */
        __sync_fetch_and_sub(&g_active_hooks, 1);
        return 0;
    }

    seq    = *(u16 *)(prAuthFrame + 26);
    status = *(u16 *)(prAuthFrame + 28);

    if (seq == 1)
        g_sae_rx_commit_cnt++;
    else if (seq == 2)
        g_sae_rx_confirm_cnt++;

    if (g_sae_auth_log_cnt < 32u) {
        g_sae_auth_log_cnt++;
        printk(KERN_INFO "[s5_sae] RX SAE Auth seq=%u status=%u sa=%02x:%02x:%02x:%02x:%02x:%02x\n",
               (u32)seq, (u32)status,
               prAuthFrame[10], prAuthFrame[11], prAuthFrame[12],
               prAuthFrame[13], prAuthFrame[14], prAuthFrame[15]);
    }

    /* Forward raw 802.11 Auth frame to hostapd_sae via cfg80211_rx_mgmt */
    prGlueInfo = *(void **)((u8 *)prAdapter + 0x7980u);
    if (prGlueInfo)
        p_kalP2PIndicateRxMgmtFrame(prGlueInfo, prSwRfb);

    if (seq == 2 && status == 0) {
        u8 bss_idx = *((u8 *)prBssInfo + 0x1au);
        void *existing = p_cnmGetStaRecByAddress
            ? p_cnmGetStaRecByAddress(prAdapter, bss_idx, prAuthFrame + 10)
            : NULL;
        /* Check existing STA_STATE_3 BEFORE calling p2pFuncValidateAuth, because
         * p2pFuncValidateAuth unconditionally resets an existing STA_STATE_3 entry
         * back to STA_STATE_1 and calls bssRemoveClient()! */
        if (existing && *((u8 *)existing + 0x21u) >= 2u) {
            if (g_sae_auth_log_cnt < 32u) {
                g_sae_auth_log_cnt++;
                printk(KERN_INFO "[s5_sae] Keep STA_STATE_3 prStaRec=%p on SAE seq=2 (SA Query active)\n",
                       existing);
            }
        } else {
            void *prStaRec = NULL;
            u16 u2Status = 0;
            u8 ok = p_p2pFuncValidateAuth(prAdapter, prBssInfo, prSwRfb, &prStaRec, &u2Status);
            if (ok && prStaRec && u2Status == 0) {
                void *prHifRxHdr = *(void **)((u8 *)prSwRfb + 0x20u);
                if (prHifRxHdr)
                    *((u8 *)prStaRec + 0x64u) = *((u8 *)prHifRxHdr + 9u); /* ucRCPI */
                *(u32 *)((u8 *)prStaRec + 0x14u) = 7u; /* eAuthAssocState = AAA_STATE_SEND_AUTH2 */
                p_cnmStaRecChangeState(prAdapter, prStaRec, 1u); /* STA_STATE_2 */
                if (g_sae_auth_log_cnt < 32u) {
                    g_sae_auth_log_cnt++;
                    printk(KERN_INFO "[s5_sae] Prepared prStaRec=%p idx=%u -> STA_STATE_2\n",
                           prStaRec, (u32)*((u8 *)prStaRec + 8u));
                }
            } else if (g_sae_auth_log_cnt < 32u) {
                g_sae_auth_log_cnt++;
                printk(KERN_ERR "[s5_sae] p2pFuncValidateAuth failed: ok=%u sta=%p st=%u\n",
                       (u32)ok, prStaRec, (u32)u2Status);
            }
        }
    }

    __sync_fetch_and_sub(&g_active_hooks, 1);
    return 1; /* Handled: skip stock aaaFsmRunEventRxAuth / saaFsmRunEventRxAuth */
}

__attribute__((naked))
static void s5_auth_rx_stub(void)
{
    __asm__ __volatile__(
        "ldrh   r2, [r5, #24]\n\t"
        "cmp    r2, #3\n\t"
        "bne    1f\n\t"
        "push   {r0, r1, r2, r3, ip, lr}\n\t"
        "mov    r1, r4\n\t"
        "mov    r2, r5\n\t"
        "bl     s5_handle_rx_sae_auth\n\t"
        "cmp    r0, #0\n\t"
        "pop    {r0, r1, r2, r3, ip, lr}\n\t"
        "beq    1f\n\t"
        "ldr    r2, 2f\n\t"
        "ldr    pc, [r2]\n\t"           /* pc = g_auth_ret_addr */
    "1:\n\t"
        "ldrh   r2, [r5, #26]\n\t"      /* original instruction */
        "ldr    r3, 3f\n\t"
        "ldr    pc, [r3]\n\t"           /* pc = g_auth_cont_addr (r3 clobbered at +0xc8 anyway) */
        ".align 2\n\t"
    "2: .word   g_auth_ret_addr\n\t"
    "3: .word   g_auth_cont_addr\n\t"
    );
}

/* =========================================================================
 * Hook 6: rsnParserCheckForRSNCCMPPSK+0xec — accept PSK, PSK-SHA256 & SAE
 * ========================================================================= */
__attribute__((naked))
static void s5_check_akm_stub(void)
{
    __asm__ __volatile__(
        /* r2 = au4AuthKeyMgtSuite[0], r3 = 0x02ac0f00 (WPA2-PSK) */
        "cmp    r2, r3\n\t"
        "beq    1f\n\t"
        "ldr    r3, 3f\n\t"             /* 0x08ac0f00 (WPA3-SAE) */
        "cmp    r2, r3\n\t"
        "beq    1f\n\t"
        "ldr    r3, 6f\n\t"             /* 0x06ac0f00 (WPA2-PSK-SHA256) */
        "cmp    r2, r3\n\t"
        "beq    1f\n\t"
        "ldr    r3, 4f\n\t"
        "ldr    pc, [r3]\n\t"           /* fail -> rsnParserCheckForRSNCCMPPSK+0xf4 (status 43) */
    "1:\n\t"
        "ldr    r3, 5f\n\t"
        "ldr    pc, [r3]\n\t"           /* ok -> rsnParserCheckForRSNCCMPPSK+0xfc */
        ".align 2\n\t"
    "3: .word   0x08ac0f00\n\t"
    "4: .word   g_akm_fail_addr\n\t"
    "5: .word   g_akm_ok_addr\n\t"
    "6: .word   0x06ac0f00\n\t"
    );
}

/* =========================================================================
 * Hook 7a/7b/7c: wlanoidSetAddP2PKey BIP/IGTK (alg=6, preserve GTK default ID)
 * ========================================================================= */
__attribute__((used))
static u32 s5_log_bip_key(u32 key_idx)
{
    __sync_fetch_and_add(&g_active_hooks, 1);
    g_bip_key_cnt++;
    printk(KERN_INFO "[s5_sae] AddP2PKey: key_idx=0x%08x -> CIPHER_SUITE_BIP (6)\n", key_idx);
    __sync_fetch_and_sub(&g_active_hooks, 1);
    return 6u;
}

__attribute__((naked))
static void s5_addkey_alg_stub(void)
{
    __asm__ __volatile__(
        /* Entered via beq when ulKeyLength == 16; r4 = prNewKey */
        "ldr    r3, [r4, #4]\n\t"       /* prNewKey->u4KeyIndex */
        "and    r3, r3, #0xff\n\t"
        "cmp    r3, #4\n\t"
        "blt    1f\n\t"
        "push   {r0, r1, r2, ip, lr}\n\t"
        "sub    sp, sp, #4\n\t"         /* 6 words = 24B -> 8B stack aligned */
        "ldr    r0, [r4, #4]\n\t"
        "bl     s5_log_bip_key\n\t"
        "mov    r3, r0\n\t"             /* r3 = 6 (CIPHER_SUITE_BIP) */
        "add    sp, sp, #4\n\t"
        "pop    {r0, r1, r2, ip, lr}\n\t"
        "b      2f\n\t"
    "1:\n\t"
        "mov    r3, #4\n\t"             /* CIPHER_SUITE_CCMP */
    "2:\n\t"
        "ldr    ip, 3f\n\t"
        "ldr    pc, [ip]\n\t"           /* -> wlanoidSetAddP2PKey+0x26c (strb r3, [sp, #43]) */
        ".align 2\n\t"
    "3: .word   g_addkey_alg_ret\n\t"
    );
}

__attribute__((naked))
static void s5_addkey_gtk_stub(void)
{
    __asm__ __volatile__(
        /* r3 = ucKeyId, r6 = prBssInfo */
        "cmp    r3, #4\n\t"
        "strltb r3, [r6, #102]\n\t"     /* Only update ucTxDefaultKeyID for GTK (<4) */
        "ldr    ip, 1f\n\t"
        "ldr    pc, [ip]\n\t"           /* -> wlanoidSetAddP2PKey+0x430 */
        ".align 2\n\t"
    "1: .word   g_addkey_gtk_ret\n\t"
    );
}

__attribute__((naked))
static void s5_addkey_def_stub(void)
{
    __asm__ __volatile__(
        /* Entered via beq (prStaRec == NULL); r3 = ucKeyId, r6 = prBssInfo */
        "cmp    r3, #4\n\t"
        "strltb r3, [r6, #103]\n\t"     /* Only update [r6+0x67] for GTK (<4) */
        "ldr    ip, 1f\n\t"
        "ldr    pc, [ip]\n\t"           /* -> wlanoidSetAddP2PKey+0x580 */
        ".align 2\n\t"
    "1: .word   g_addkey_def_ret\n\t"
    );
}

/* =========================================================================
 * Hook 8: rsnCheckBipKeyInstalled — enable MFP check for AP/P2P BSS
 * ========================================================================= */
static u8 s5_rsnCheckBipKeyInstalled(void *prAdapter, void *prStaRec)
{
    u8 ucBssIdx;
    void *prBssInfo;
    u32 eNetType;
    u8 ret = 0u;

    if (!prAdapter || !prStaRec)
        return 0;

    __sync_fetch_and_add(&g_active_hooks, 1);
    ucBssIdx = *((u8 *)prStaRec + 0x20u);
    if (ucBssIdx < 5u) {
        prBssInfo = *(void **)((u8 *)prAdapter + ((u32)ucBssIdx + 4u) * 4u);
        if (prBssInfo) {
            eNetType = *(u32 *)prBssInfo;
            if (eNetType == 0u) {
                /* AIS STA: exact stock behavior */
                ret = *((u8 *)prAdapter + 0x312c0u);
            } else if (eNetType == 1u) {
                /* P2P / SoftAP: BIP active if MFPR set, or MFPC set and STA negotiated MFP */
                u16 rsn_cap = *(u16 *)((u8 *)prBssInfo + 0xa4u);
                u8 sta_state = *((u8 *)prStaRec + 0x21u);
                if (sta_state == 2u) {
                    if (rsn_cap & 0x0040u) {
                        ret = 1u;
                    } else if (rsn_cap & 0x0080u) {
                        ret = s5_sta_mfp_get((const u8 *)prStaRec + 0x0au);
                    }
                }
            }
        }
    }
    __sync_fetch_and_sub(&g_active_hooks, 1);
    return ret;
}

/* =========================================================================
 * Hook 9: p2pFuncTxMgmtFrame+0x13c — set MSDU_OPT_PROTECTED_FRAME if FC.Protected
 * ========================================================================= */
static void s5_tx_mgmt_hook(void *prMsduInfo, u8 ucControlFlagMask, u8 fgSet)
{
    __sync_fetch_and_add(&g_active_hooks, 1);
    p_nicTxConfigPktControlFlag(prMsduInfo, ucControlFlagMask, fgSet);
    if (prMsduInfo) {
        u8 *pvPkt = *(u8 **)((u8 *)prMsduInfo + 8u);
        u16 flen  = *(u16 *)((u8 *)prMsduInfo + 56u);
        if (pvPkt && flen >= 24u) {
            u16 fc = *(u16 *)pvPkt;
            u16 stype = fc & 0x00fcu;
            if (g_tx_mgmt_log_cnt < 16u) {
                if (stype == 0x00b0u && flen >= 30u) {
                    u16 alg = *(u16 *)(pvPkt + 24u);
                    u16 seq = *(u16 *)(pvPkt + 26u);
                    u16 st  = *(u16 *)(pvPkt + 28u);
                    u8  sidx = *((u8 *)prMsduInfo + 19u);
                    g_tx_mgmt_log_cnt++;
                    printk(KERN_INFO "[s5_sae] TX Auth alg=%u seq=%u st=%u sidx=%u len=%u da=%02x:%02x:%02x:%02x:%02x:%02x\n",
                           (u32)alg, (u32)seq, (u32)st, (u32)sidx, (u32)flen,
                           pvPkt[4], pvPkt[5], pvPkt[6], pvPkt[7], pvPkt[8], pvPkt[9]);
                } else if ((stype == 0x00c0u || stype == 0x00a0u) && flen >= 26u) {
                    u16 reason = *(u16 *)(pvPkt + 24u);
                    g_tx_mgmt_log_cnt++;
                    printk(KERN_INFO "[s5_sae] TX Deauth/Disassoc fc=0x%04x reason=%u\n",
                           (u32)fc, (u32)reason);
                }
            }
            if (fc & 0x4000u) /* IEEE 802.11 Protected Frame bit */
                p_nicTxConfigPktOption(prMsduInfo, 0x2000u, 1u);
        }
    }
    __sync_fetch_and_sub(&g_active_hooks, 1);
}

static void s5_new_sta_hook(void *dev, const u8 *mac, void *sinfo, u32 gfp)
{
    __sync_fetch_and_add(&g_active_hooks, 1);
    if (sinfo) {
        const u8 *ies = *(const u8 **)((u8 *)sinfo + 0x60u);
        u32 ie_len = *(u32 *)((u8 *)sinfo + 0x64u);
        u32 pos = 0u, rsn_len = 0u, rsnxe_len = 0u;
        u16 sta_rsn_cap = 0u;
        if (ies && ie_len > 0u) {
            while (pos + 2u <= ie_len) {
                u8  tag  = ies[pos];
                u32 elen = (u32)ies[pos + 1u];
                if (pos + 2u + elen > ie_len)
                    break;
                if (tag == 0x30u) {
                    rsn_len = 2u + elen;
                    (void)s5_parse_rsn_cap(ies + pos, rsn_len, &sta_rsn_cap);
                } else if (tag == 0xf4u) {
                    rsnxe_len = 2u + elen;
                }
                pos += 2u + elen;
            }
            if (pos != ie_len)
                *(u32 *)((u8 *)sinfo + 0x64u) = pos;
        }
        if (mac) {
            s5_sta_mfp_set(mac, (sta_rsn_cap & 0x0080u) ? 1u : 0u);
            printk(KERN_INFO "[s5_sae] new_sta %02x:%02x:%02x:%02x:%02x:%02x ie=%u->%u rsn=%u cap=%04x rsnxe=%u\n",
                   mac[0], mac[1], mac[2], mac[3], mac[4], mac[5],
                   ie_len, pos, rsn_len, (u32)sta_rsn_cap, rsnxe_len);
        }
    }
    p_cfg80211_new_sta(dev, mac, sinfo, gfp);
    __sync_fetch_and_sub(&g_active_hooks, 1);
}

/* =========================================================================
 * Hook 11: nicRxProcessActionFrame+0x298 — forward AP/P2P 802.11w SA Query
 *          Action frames (Category 8) to hostapd_sae via cfg80211_rx_mgmt
 * ========================================================================= */
__attribute__((used))
static void s5_handle_rx_sa_query(void *prAdapter, void *prSwRfb)
{
    if (!prAdapter || !prSwRfb)
        return;
    __sync_fetch_and_add(&g_active_hooks, 1);
    {
        void *prGlueInfo = *(void **)((u8 *)prAdapter + 0x7980u);
        g_sa_query_rx_cnt++;
        if (g_sa_query_rx_cnt <= 16u) {
            printk(KERN_INFO "[s5_sae] RX SA Query cnt=%u -> hostapd\n", g_sa_query_rx_cnt);
        }
        if (prGlueInfo && p_kalP2PIndicateRxMgmtFrame)
            p_kalP2PIndicateRxMgmtFrame(prGlueInfo, prSwRfb);
    }
    __sync_fetch_and_sub(&g_active_hooks, 1);
}

__attribute__((naked))
static void s5_sa_query_rx_stub(void)
{
    __asm__ __volatile__(
        /* Entered via bne when eNetworkType (r6) != 0; r4=prAdapter, r5=prSwRfb */
        "cmp    r6, #1\n\t"
        "bne    1f\n\t"
        "push   {r0, r1, r2, r3, ip, lr}\n\t"
        "mov    r0, r4\n\t"
        "mov    r1, r5\n\t"
        "bl     s5_handle_rx_sa_query\n\t"
        "pop    {r0, r1, r2, r3, ip, lr}\n\t"
    "1:\n\t"
        "ldr    ip, 2f\n\t"
        "ldr    pc, [ip]\n\t"           /* -> nicRxProcessActionFrame + 0x2f0 */
        ".align 2\n\t"
    "2: .word   g_sa_query_ret_addr\n\t"
    );
}

/* =========================================================================
 * Hook 12: Verbatim RSN IE (0x30) + RSNXE (0xF4, SAE H2E) capture & emission
 *          Stock wlan_gen3.ko::p2pFuncParseBeaconContent + rsnGenerateRSNIE
 *          drops RSNXE (0xF4), drops BIP Group Mgmt Cipher on AP/P2P, and only
 *          keeps AKM[0]. All 3 Beacon/ProbeResp IE tables reserve 40B for
 *          rsnGenerateRSNIE — plenty for exact RSN IE (22-28B) + RSNXE (3B).
 * ========================================================================= */
static void s5_scan_ies_buf(const u8 *buf, u32 len, u32 *out_rsn, u32 *out_rsnxe)
{
    u32 pos = 0u, k;
    if (!buf || len < 2u || len > 1024u) return;
    while (pos + 2u <= len) {
        u8  tag  = buf[pos];
        u32 elen = (u32)buf[pos + 1u];
        u32 tlen = 2u + elen;
        if (pos + tlen > len) break;
        if (tag == 0x30u && *out_rsn == 0u && tlen >= 6u && tlen <= 36u) {
            for (k = 0u; k < tlen; ++k) g_ap_rsn_ie[k] = buf[pos + k];
            *out_rsn = tlen;
        } else if (tag == 0xf4u && *out_rsnxe == 0u && tlen >= 3u && tlen <= 16u) {
            for (k = 0u; k < tlen; ++k) g_ap_rsnxe_ie[k] = buf[pos + k];
            *out_rsnxe = tlen;
        }
        pos += tlen;
    }
}

static void s5_clear_ap_ies(void)
{
    g_ap_ie_seq++;
    __asm__ __volatile__("dmb ish" ::: "memory");
    g_ap_rsn_ie_len = 0u;
    g_ap_rsnxe_len  = 0u;
    __asm__ __volatile__("dmb ish" ::: "memory");
    g_ap_ie_seq++;
    __asm__ __volatile__("dmb ish" ::: "memory");
}

static void s5_capture_ap_ies(const u8 *head, u32 head_len, const u8 *tail, u32 tail_len)
{
    u32 rsn_len = 0u, rsnxe_len = 0u;
    /* Lock-free seqlock: odd seq tells concurrent Beacon/ProbeResp TX to fall back cleanly */
    g_ap_ie_seq++;
    __asm__ __volatile__("dmb ish" ::: "memory");
    g_ap_rsn_ie_len = 0u;
    g_ap_rsnxe_len  = 0u;

    s5_scan_ies_buf(tail, tail_len, &rsn_len, &rsnxe_len);
    /* Beacon head has 24B 802.11 hdr + 12B fixed fields = 36B before IEs */
    if (head && head_len > 36u && (rsn_len == 0u || rsnxe_len == 0u))
        s5_scan_ies_buf(head + 36u, head_len - 36u, &rsn_len, &rsnxe_len);

    g_ap_rsn_ie_len = rsn_len;
    g_ap_rsnxe_len  = rsnxe_len;
    __asm__ __volatile__("dmb ish" ::: "memory");
    g_ap_ie_seq++;
    __asm__ __volatile__("dmb ish" ::: "memory");

    {
        u16 ap_cap = 0u;
        (void)s5_parse_rsn_cap(g_ap_rsn_ie, rsn_len, &ap_cap);
        printk(KERN_INFO "[s5_sae] AP IEs: rsn=%u (cap=%04x) rsnxe=%u (b0=%02x)\n",
               rsn_len, (u32)ap_cap, rsnxe_len,
               (rsnxe_len >= 3u) ? (u32)g_ap_rsnxe_ie[2] : 0u);
    }
}

static void s5_rsn_gen_ie_hook(void *prAdapter, void *prMsduInfo)
{
    int emitted = 0;
    __sync_fetch_and_add(&g_active_hooks, 1);
    if (prAdapter && prMsduInfo) {
        u8 ucBssIdx = *((u8 *)prMsduInfo + 20u);
        if (ucBssIdx < 5u) {
            void *prBssInfo = *(void **)((u8 *)prAdapter + ((u32)ucBssIdx + 4u) * 4u);
            if (prBssInfo && *(u32 *)prBssInfo == 1u) { /* eNetworkType == P2P/AP */
                u32 seq1 = g_ap_ie_seq;
                __asm__ __volatile__("dmb ish" ::: "memory");
                if ((seq1 & 1u) == 0u) {
                    u32 rsn_len   = g_ap_rsn_ie_len;
                    u32 rsnxe_len = g_ap_rsnxe_len;
                    if (rsn_len >= 6u && rsn_len <= 36u) {
                        u8 tmp_rsn[36], tmp_rsnxe[16];
                        u32 k;
                        for (k = 0u; k < rsn_len; ++k) tmp_rsn[k] = g_ap_rsn_ie[k];
                        if (rsnxe_len >= 3u && rsnxe_len <= 16u) {
                            for (k = 0u; k < rsnxe_len; ++k) tmp_rsnxe[k] = g_ap_rsnxe_ie[k];
                        } else {
                            rsnxe_len = 0u;
                        }
                        __asm__ __volatile__("dmb ish" ::: "memory");
                        if (g_ap_ie_seq == seq1) {
                            u8 *pkt = *(u8 **)((u8 *)prMsduInfo + 8u);
                            u16 flen = *(u16 *)((u8 *)prMsduInfo + 56u);
                            if (pkt && flen <= 540u) {
                                u8 *dst = pkt + flen;
                                for (k = 0u; k < rsn_len; ++k) dst[k] = tmp_rsn[k];
                                flen = (u16)(flen + rsn_len);
                                if (rsnxe_len >= 3u && (rsn_len + rsnxe_len) <= 40u) {
                                    dst = pkt + flen;
                                    for (k = 0u; k < rsnxe_len; ++k) dst[k] = tmp_rsnxe[k];
                                    flen = (u16)(flen + rsnxe_len);
                                }
                                *(u16 *)((u8 *)prMsduInfo + 56u) = flen;
                                emitted = 1;
                            }
                        }
                    }
                }
            }
        }
    }
    if (!emitted && p_orig_rsnGenerateRSNIE)
        p_orig_rsnGenerateRSNIE(prAdapter, prMsduInfo);
    __sync_fetch_and_sub(&g_active_hooks, 1);
}

/* /proc/s5_dma: true WBWA cached Bank-0/Bank-1 DRAM read via __arm_ioremap(MT_DEVICE_CACHED)
 * + ARMv7 DCCIMVAC (L1+L2 clean+invalidate to PoC) + __copy_to_user().
 * Cuts single-core CPU3 s5netd copy load by ~80% vs uncached /dev/mem! */
static int s5_dma_phys_allowed(u32 pa, u32 len, u32 dir)
{
    u32 end;
    if (len == 0u || len > 0x200000u) return 0;
    if (dir == 0u) {
        if ((pa & 31u) != 0u) return 0;
    } else {
        /* Writes MUST be 64B-aligned so DCCIMVAC never false-shares adjacent RTOS words */
        if ((pa & 63u) != 0u) return 0;
    }
    end = pa + len;
    if (end <= pa) return 0;
    /* Red Line #3: NEVER touch 20_osdover (0x0F000000..0x0F9FFFFF -> phys 0x8F000000..0x8F9FFFFF) */
    if (pa < 0x8FA00000u && end > 0x8F000000u) return 0;
    if (pa >= 0x87A60000u && end <= 0x87EE7000u) return 1;
    if (dir == 0u) {
        if (pa >= 0x88A67000u && end <= 0x8F000000u) return 1;
        if (pa >= 0x8FA00000u && end <= 0xC0000000u) return 1;
    } else {
        /* Writes strictly restricted to s5_heap PB3 cave + managed Bank-0 DRAM (>= 0x8FC00000) + Bank-1 */
        if (pa >= 0x8FC00000u && end <= 0xC0000000u) return 1;
    }
    if (pa >= 0xC0000000u && end <= 0xFFFE0000u) return 1;
    return 0;
}

static s32 s5_proc_dma_write(void *file, const void *ubuf, u32 count, void *ppos)
{
    u32 req[4];
    u32 pa, len, uva, dir, page_phys, page_off, map_len, a, end_k;
    u8 *kmap, *kbuf;
    ulong rem;
    (void)file;
    (void)ppos;
    if (!p_copy_from_user || !p_copy_to_user || !p_arm_ioremap || !p_arm_iounmap ||
        !ubuf || (count != 12u && count != 16u) || (ulong)ubuf > 0xbf000000UL - 16UL)
        return -22; /* -EINVAL */
    req[3] = 0u;
    if (p_copy_from_user(req, ubuf, count) != 0UL) return -14; /* -EFAULT */
    pa  = req[0];
    len = req[1];
    uva = req[2];
    dir = req[3]; /* 0 = phys->user (SEND_PHYS), 1 = user->phys (RECV_PHYS) */
    if (dir > 1u || !s5_dma_phys_allowed(pa, len, dir)) return -22;
    if (uva < 0x10000u || uva >= 0xbf000000u || uva + len <= uva ||
        uva + len >= 0xbf000000u)
        return -22;

    page_phys = pa & ~4095u;
    page_off  = pa - page_phys;
    map_len   = (page_off + len + 4095u) & ~4095u;
    kmap = (u8 *)p_arm_ioremap(page_phys, map_len, 2u /* MT_DEVICE_CACHED */);
    if (!kmap) return -12; /* -ENOMEM */

    kbuf  = kmap + page_off;
    end_k = (u32)(ulong)(kbuf + len);
    if (dir == 0u) {
        /* Clean+Invalidate (DCCIMVAC, never DCIMVAC!) CPU3 64B cache lines so sibling dirty
         * RTOS words sharing a 64B line with a 32B-aligned buffer are NEVER discarded. */
        for (a = ((u32)(ulong)kbuf) & ~63u; a < end_k; a += 64u)
            __asm__ __volatile__("mcr p15, 0, %0, c7, c14, 1" :: "r"(a) : "memory");
        __asm__ __volatile__("dsb sy" ::: "memory");
        rem = p_copy_to_user((void *)(ulong)uva, kbuf, (ulong)len);
        /* Clean+Invalidate again before unmapping so no cached RTOS DRAM lines linger in CPU3 L2 */
        for (a = ((u32)(ulong)kbuf) & ~63u; a < end_k; a += 64u)
            __asm__ __volatile__("mcr p15, 0, %0, c7, c14, 1" :: "r"(a) : "memory");
        __asm__ __volatile__("dsb sy" ::: "memory");
    } else {
        /* Pre-invalidate (DCCIMVAC) before writing so partial 64B lines never merge with
         * stale CPU3 L1/L2 lines, then clean+invalidate to PoC for CPU0 visibility. */
        for (a = ((u32)(ulong)kbuf) & ~63u; a < end_k; a += 64u)
            __asm__ __volatile__("mcr p15, 0, %0, c7, c14, 1" :: "r"(a) : "memory");
        __asm__ __volatile__("dsb sy" ::: "memory");
        rem = p_copy_from_user(kbuf, (const void *)(ulong)uva, (ulong)len);
        for (a = ((u32)(ulong)kbuf) & ~63u; a < end_k; a += 64u)
            __asm__ __volatile__("mcr p15, 0, %0, c7, c14, 1" :: "r"(a) : "memory");
        __asm__ __volatile__("dsb sy" ::: "memory");
    }
    p_arm_iounmap(kmap);
    if (rem != 0UL) return -14; /* -EFAULT */
    return (s32)count;
}

static void *g_dma_fops[32];
static void *g_sdio_hs_fops[32];
static void *g_tx_coal_fops[32];
static void *g_rx_gro_fops[32];
static void *g_edca_fops[32];
static void *g_perf_fops[32];

/* /proc/s5_sdio_hs: Opt-in (default OFF) 49.5 MHz High Speed SDIO0 clock fix.
 * Stock pvc_sdio.ko pvcsd_set_ios() starts its divider loop at /2 (0x0100 = 24.75 MHz)
 * and never sets bit 10 (0x400, 1:1 bypass) or HS sampling phase 0x0101 on +0x3C8,
 * even after mmc0 negotiates MT6630 High Speed on the 49.5 MHz (0x4C) source clock.
 * Strictly switches inside local_irq_save() when CBSY (SD_INFO2 bit 14) == 0 using
 * the verified 4-step glitch-free sequence from 03_program Sddr_SetClockMode. */
static int s5_sdio_hs_apply(int enable)
{
    volatile u32 *regs;
    u32 attempt;
    int rc = -16; /* -EBUSY */

    if (__sync_lock_test_and_set(&g_sdio_hs_lock, 1u) != 0u)
        return -16; /* -EBUSY */

    if (!p_arm_ioremap || !p_arm_iounmap) {
        if (!enable) g_sdio_hs_enabled = 0u;
        printk(KERN_ERR "[s5_sae] sdio_hs=%d missing ioremap/iounmap\n", enable ? 1 : 0);
        __sync_lock_release(&g_sdio_hs_lock);
        return -19; /* -ENODEV */
    }
    regs = (volatile u32 *)p_arm_ioremap(0x7C304000u, 0x1000u, 0u /* MT_DEVICE */);
    if (!regs) {
        if (!enable) g_sdio_hs_enabled = 0u;
        printk(KERN_ERR "[s5_sae] sdio_hs=%d ioremap(0x7C304000) failed\n", enable ? 1 : 0);
        __sync_lock_release(&g_sdio_hs_lock);
        return -12; /* -ENOMEM */
    }

    for (attempt = 0u; attempt < 20u; ++attempt) {
        ulong flags;
        u32 info2, clk, ph, clk_off, clk_cfg, clk_on, new_ph;

        __asm__ __volatile__(
            "mrs %0, cpsr\n\t"
            "cpsid i"
            : "=r"(flags)
            :
            : "memory");

        info2 = regs[0x78u >> 2];
        __asm__ __volatile__("dsb sy" ::: "memory");
        if ((info2 & 0x4000u) != 0u) {
            /* Command/Bus busy: never modify SD_CLK_CTRL mid-transaction */
            __asm__ __volatile__("msr cpsr_c, %0" :: "r"(flags) : "memory");
            if (p_msleep) {
                p_msleep(1u);
            } else {
                volatile u32 spin;
                for (spin = 0u; spin < 2000u; ++spin) __asm__ __volatile__("");
            }
            continue;
        }

        clk = regs[0x90u >> 2];
        ph  = regs[0x3C8u >> 2];
        __asm__ __volatile__("dsb sy" ::: "memory");

        if (enable) {
            if ((clk & 0x0400u) != 0u && g_sdio_hs_enabled) {
                __asm__ __volatile__("msr cpsr_c, %0" :: "r"(flags) : "memory");
                p_arm_iounmap((void *)regs);
                __sync_lock_release(&g_sdio_hs_lock);
                return 0;
            }
            /* Guard: only enable 1:1 bypass when mmc0 is already in steady div=0 + SDCLK_EN=1
             * state (never touch 400 kHz card enumeration clock). */
            if ((clk & 0x01FFu) != 0x0100u) {
                __asm__ __volatile__("msr cpsr_c, %0" :: "r"(flags) : "memory");
                p_arm_iounmap((void *)regs);
                printk(KERN_ERR "[s5_sae] sdio_hs=1 rejected clk=0x%08x\n", clk);
                __sync_lock_release(&g_sdio_hs_lock);
                return -22; /* -EINVAL */
            }
        } else {
            if ((clk & 0x0400u) == 0u && !g_sdio_hs_enabled) {
                __asm__ __volatile__("msr cpsr_c, %0" :: "r"(flags) : "memory");
                p_arm_iounmap((void *)regs);
                __sync_lock_release(&g_sdio_hs_lock);
                return 0;
            }
        }

        /* 4-step glitch-free clock & phase switch (03_program Sddr_SetClockMode):
         *   1. Gate SDCLK_EN (clear bit 8)
         *   2. Update sampling phase +0x3C8 (mask 0xFFFFF8FC: HS=0x0101, DS=0x0001)
         *   3. Set/clear 1:1 bypass bit 10 (0x0400) on +0x90
         *   4. Re-enable SDCLK_EN (set bit 8) */
        clk_off = clk & ~0x0100u;
        regs[0x90u >> 2] = clk_off;
        __asm__ __volatile__("dsb st" ::: "memory");

        new_ph = (ph & 0xFFFFF8FCu) | (enable ? 0x0101u : 0x0001u);
        regs[0x3C8u >> 2] = new_ph;
        __asm__ __volatile__("dsb st" ::: "memory");

        clk_cfg = enable ? (clk_off | 0x0400u) : (clk_off & ~0x0400u);
        regs[0x90u >> 2] = clk_cfg;
        __asm__ __volatile__("dsb st" ::: "memory");

        /* Only re-enable SDCLK_EN (bit 8) if it was enabled prior to switching */
        clk_on = clk_cfg | (clk & 0x0100u);
        regs[0x90u >> 2] = clk_on;
        __asm__ __volatile__("dsb st" ::: "memory");

        __asm__ __volatile__("msr cpsr_c, %0" :: "r"(flags) : "memory");
        p_arm_iounmap((void *)regs);

        {
            u8 *dbg = g_hal_dbg_ptr;
            if (dbg) {
                if (enable) {
                    if (!g_hal_dbg_saved) {
                        g_hal_dbg_orig  = dbg[1];
                        g_hal_dbg_saved = 1u;
                    }
                    dbg[1] |= 1u; /* DBG_HAL_IDX | DBG_CLASS_ERROR: expose any silent SDIO CRC retry */
                } else if (g_hal_dbg_saved) {
                    dbg[1]          = g_hal_dbg_orig;
                    g_hal_dbg_saved = 0u;
                }
            }
        }

        g_sdio_hs_enabled = enable ? 1u : 0u;
        printk(KERN_INFO "[s5_sae] sdio_hs=%u clk=0x%08x->0x%08x phase=0x%08x->0x%08x\n",
               (u32)g_sdio_hs_enabled, clk, clk_on, ph, new_ph);
        rc = 0;
        __sync_lock_release(&g_sdio_hs_lock);
        return rc;
    }

    p_arm_iounmap((void *)regs);
    printk(KERN_ERR "[s5_sae] sdio_hs=%d busy timeout (CBSY=1)\n", enable ? 1 : 0);
    __sync_lock_release(&g_sdio_hs_lock);
    return rc;
}

static s32 s5_proc_sdio_hs_write(void *file, const void *ubuf, u32 count, void *ppos)
{
    u8 ch = 0u;
    int rc;
    (void)file;
    (void)ppos;
    if (!p_copy_from_user || !ubuf || count == 0u || count > 16u ||
        (ulong)ubuf > 0xbf000000UL - 16UL)
        return -22; /* -EINVAL */
    if (p_copy_from_user(&ch, ubuf, 1u) != 0UL)
        return -14; /* -EFAULT */
    if (ch != '0' && ch != '1')
        return -22; /* -EINVAL */
    rc = s5_sdio_hs_apply(ch == '1' ? 1 : 0);
    return (rc == 0) ? (s32)count : (s32)rc;
}

static inline ulong s5_irq_save(void)
{
    ulong flags;
    __asm__ __volatile__("mrs %0, cpsr\n\tcpsid i" : "=r"(flags) :: "memory");
    return flags;
}

static inline void s5_irq_restore(ulong flags)
{
    __asm__ __volatile__("msr cpsr_c, %0" :: "r"(flags) : "memory");
}

static inline void s5_local_bh_disable(void)
{
    ulong sp_val;
    u32 *p_cnt;
    __asm__ __volatile__("mov %0, sp" : "=r"(sp_val));
    p_cnt = (u32 *)((sp_val & ~8191UL) + 4UL); /* current_thread_info()->preempt_count */
    *p_cnt += 0x200u; /* SOFTIRQ_DISABLE_OFFSET (verified in vmlinux __local_bh_enable_ip) */
    __asm__ __volatile__("" ::: "memory");
}

static inline void s5_local_bh_enable(ulong ip)
{
    __asm__ __volatile__("" ::: "memory");
    p_local_bh_enable_ip(ip, 0x200u);
}

static void s5_rx_gro_cancel_timer_locked(void)
{
    if (g_rx_gro_armed && p_hrtimer_try_to_cancel) {
        g_rx_gro_armed = 0u;
        (void)p_hrtimer_try_to_cancel((void *)g_rx_gro_timer);
    }
    g_rx_gro_flush_req = 0u;
}

static inline ulong s5_current_ti(void)
{
    ulong sp_val;
    __asm__ __volatile__("mov %0, sp" : "=r"(sp_val));
    return sp_val & ~8191UL;
}

static void s5_rx_gro_arm_timer(void)
{
    ulong flags;
    u32 us = g_rx_gro_hold_us;
    if (!g_rx_gro_tmr_inited || g_timers_stopping || !p_hrtimer_start || !g_rx_gro_glue || us == 0u)
        return;
    flags = s5_irq_save();
    if (!g_timers_stopping && g_rx_gro_tmr_inited && !g_rx_gro_armed) {
        if (us < 50u) us = 50u;
        if (us > 4000u) us = 4000u;
        g_rx_gro_armed = 1u;
        (void)p_hrtimer_start((void *)g_rx_gro_timer, (s64)us * 1000LL, 1u);
    }
    s5_irq_restore(flags);
}

static int s5_rx_gro_timer_cb(void *timer)
{
    void *glue = g_rx_gro_glue;
    (void)timer;
    g_rx_gro_armed     = 0u;
    g_rx_gro_flush_req = 1u;
    g_rx_gro_tmr_cnt++;
    if (glue && p_kalSetTxEvent2Rx && p_wlanGetGlueInfo && p_wlanGetGlueInfo() == glue) {
        u32 flag = *(volatile u32 *)((u8 *)glue + 0xd8u);
        if ((flag & 1u) == 0u)
            p_kalSetTxEvent2Rx(glue);
    }
    return 0; /* HRTIMER_NORESTART */
}

static void s5_rx_gro_flush_if_needed(void)
{
    ulong flags;
    if (!g_rx_gro_ready || !p_napi_gro_flush || !p_local_bh_enable_ip)
        return;
    s5_local_bh_disable();
    flags = s5_irq_save();
    s5_rx_gro_cancel_timer_locked();
    s5_irq_restore(flags);
    g_rx_gro_held_pkts = 0u;
    if (*(void **)((u8 *)g_rx_napi + 0x1cu) != NULL) {
        p_napi_gro_flush((void *)g_rx_napi, 0);
        g_rx_gro_flushes++;
    }
    s5_local_bh_enable((ulong)&s5_rx_gro_flush_if_needed);
}

static int s5_rx_wake_hook(int nr, volatile ulong *addr)
{
    int rc = 0;
    __sync_fetch_and_add(&g_active_hooks, 1);
    if (p_test_and_clear_bit)
        rc = p_test_and_clear_bit(nr, addr);
    if (g_rx_gro_flush_req) {
        g_rx_gro_flush_req = 0u;
        s5_rx_gro_flush_if_needed();
    }
    __sync_fetch_and_sub(&g_active_hooks, 1);
    return rc;
}

static int s5_rx_ind_batch_hook(void *prGlueInfo, void *prSwRfb, void *prNext)
{
    int rc = 0;
    __sync_fetch_and_add(&g_active_hooks, 1);
    g_rx_gro_glue   = prGlueInfo;
    g_rx_thread_ti  = s5_current_ti();
    g_rx_batch_more = (prNext != NULL) ? 1u : 0u;
    if (p_orig_kalRxIndicateOnePkt)
        rc = p_orig_kalRxIndicateOnePkt(prGlueInfo, prSwRfb);
    if (!g_rx_batch_more && *(void **)((u8 *)g_rx_napi + 0x1cu) != NULL) {
        if (!g_rx_gro_enabled || g_rx_gro_hold_us == 0u || !g_rx_gro_tmr_inited || g_timers_stopping ||
            g_rx_gro_held_pkts >= g_rx_gro_max_pkts)
            s5_rx_gro_flush_if_needed();
        else
            s5_rx_gro_arm_timer();
    }
    g_rx_batch_more = 0u;
    g_rx_thread_ti  = 0UL;
    __sync_fetch_and_sub(&g_active_hooks, 1);
    return rc;
}

static int s5_netif_rx_batch_hook(void *skb)
{
    int rc = 0;
    int in_rx_thread;
    __sync_fetch_and_add(&g_active_hooks, 1);
    in_rx_thread = (g_rx_thread_ti != 0UL && g_rx_thread_ti == s5_current_ti()) ? 1 : 0;
    if (in_rx_thread &&
        g_rx_gro_ready && g_rx_gro_enabled && skb &&
        p_napi_gro_receive && p_napi_gro_flush && p_local_bh_enable_ip) {
        void *dev = *(void **)((u8 *)skb + 0x14u); /* skb->dev */
        if (dev) {
            u32 skb_len = *(u32 *)((u8 *)skb + 0x5cu); /* skb->len (verified in kalRxIndicateOnePkt+0x88) */
            u32 *p_feat = (u32 *)((u8 *)dev + 0x70u); /* dev->features (NETIF_F_GRO = 0x4000) */
            if ((*p_feat & 0x4000u) == 0u)
                *p_feat |= 0x4000u;
            s5_local_bh_disable();
            if (*(void **)((u8 *)g_rx_napi + 0x18u) != dev &&
                *(void **)((u8 *)g_rx_napi + 0x1cu) != NULL) {
                ulong flags = s5_irq_save();
                s5_rx_gro_cancel_timer_locked();
                s5_irq_restore(flags);
                p_napi_gro_flush((void *)g_rx_napi, 0);
                g_rx_gro_flushes++;
                g_rx_gro_held_pkts = 0u;
            }
            *(void **)((u8 *)g_rx_napi + 0x18u) = dev;
            (void)p_napi_gro_receive((void *)g_rx_napi, skb);
            g_rx_gro_pkts++;
            if (*(void **)((u8 *)g_rx_napi + 0x1cu) == NULL) {
                ulong flags = s5_irq_save();
                s5_rx_gro_cancel_timer_locked();
                s5_irq_restore(flags);
                g_rx_gro_held_pkts = 0u;
            } else {
                u32 held = g_rx_gro_held_pkts + 1u;
                g_rx_gro_held_pkts = held;
                /* Never delay pure TCP ACKs / small interactive frames (< 512 B) across
                 * bursts so TCP DOWN ACK clocking and ping/SSH keep native ~1.7 ms RTT. */
                if (held >= g_rx_gro_max_pkts ||
                    ((skb_len < 512u || g_rx_gro_hold_us == 0u || !g_rx_gro_tmr_inited) && !g_rx_batch_more)) {
                    ulong flags = s5_irq_save();
                    s5_rx_gro_cancel_timer_locked();
                    s5_irq_restore(flags);
                    p_napi_gro_flush((void *)g_rx_napi, 0);
                    g_rx_gro_flushes++;
                    g_rx_gro_held_pkts = 0u;
                } else if (!g_rx_batch_more) {
                    s5_rx_gro_arm_timer();
                }
            }
            s5_local_bh_enable((ulong)&s5_netif_rx_batch_hook);
            __sync_fetch_and_sub(&g_active_hooks, 1);
            return 0;
        }
    }
    if (in_rx_thread && g_rx_batch_more && p_netif_rx)
        rc = p_netif_rx(skb);
    else if (p_netif_rx_ni)
        rc = p_netif_rx_ni(skb);
    __sync_fetch_and_sub(&g_active_hooks, 1);
    return rc;
}

/* /proc/s5_rx_gro: "<en> [max_pkts] [hold_us]" (en=0|1, max_pkts=1..44, hold_us=0..2000) */
static s32 s5_proc_rx_gro_write(void *file, const void *ubuf, u32 count, void *ppos)
{
    u8 kbuf[32];
    u32 n, i = 0u, en = 0u, mp = g_rx_gro_max_pkts, us = g_rx_gro_hold_us;
    int got_en = 0;
    (void)file;
    (void)ppos;
    if (!p_copy_from_user || !ubuf || count == 0u || count >= sizeof(kbuf) ||
        (ulong)ubuf > 0xbf000000UL - sizeof(kbuf))
        return -22;
    n = count;
    if (p_copy_from_user(kbuf, ubuf, n) != 0UL) return -14;
    kbuf[n] = 0u;
    while (i < n && (kbuf[i] == ' ' || kbuf[i] == '\t')) i++;
    while (i < n && kbuf[i] >= '0' && kbuf[i] <= '9') {
        if (en > 100000u) return -22;
        en = en * 10u + (u32)(kbuf[i] - '0');
        got_en = 1;
        i++;
    }
    if (!got_en || en > 1u) return -22;
    while (i < n && (kbuf[i] == ' ' || kbuf[i] == '\t')) i++;
    if (i < n && kbuf[i] >= '0' && kbuf[i] <= '9') {
        u32 v = 0u;
        while (i < n && kbuf[i] >= '0' && kbuf[i] <= '9') {
            if (v > 100000u) return -22;
            v = v * 10u + (u32)(kbuf[i] - '0');
            i++;
        }
        if (v < 1u || v > 44u) return -22;
        mp = v;
    }
    while (i < n && (kbuf[i] == ' ' || kbuf[i] == '\t')) i++;
    if (i < n && kbuf[i] >= '0' && kbuf[i] <= '9') {
        u32 v = 0u;
        while (i < n && kbuf[i] >= '0' && kbuf[i] <= '9') {
            if (v > 100000u) return -22;
            v = v * 10u + (u32)(kbuf[i] - '0');
            i++;
        }
        if (v > 4000u) return -22;
        us = v;
    }
    g_rx_gro_enabled  = (u8)en;
    g_rx_gro_max_pkts = mp;
    g_rx_gro_hold_us  = us;
    if ((!en || us == 0u) && g_rx_gro_glue && p_kalSetTxEvent2Rx &&
        p_wlanGetGlueInfo && p_wlanGetGlueInfo() == g_rx_gro_glue) {
        g_rx_gro_flush_req = 1u;
        if ((*(volatile u32 *)((u8 *)g_rx_gro_glue + 0xd8u) & 1u) == 0u)
            p_kalSetTxEvent2Rx(g_rx_gro_glue);
    }
    printk(KERN_INFO "[s5_sae] rx_gro=%u max=%u hold=%uus (pkts=%u flushes=%u tmr=%u)\n",
           en, mp, us, g_rx_gro_pkts, g_rx_gro_flushes, g_rx_gro_tmr_cnt);
    return (s32)count;
}

/* TX SDIO aggregation coalescer:
 * 1) kalHardStartXmit+0x2a8 (s5_tx_wakeup_hook): stock wakes tx_thread (nice=-10)
 *    on EVERY single skb, preempting user/TCP/UDP senders on single-core CPU3.
 * 2) nicProcessTxInterrupt+0xb4 (s5_tx_done_wakeup_hook): stock wakes tx_thread as
 *    soon as 1-2 TC1 buffers free up, causing a 1-packet CMD53 <-> TX_DONE IRQ ping-pong.
 * Coalesce both wakeups until batch pkts / TC1 free buffers >= batch (default 16 of 36)
 * or hrtimer expiry (default 250 us) so nicTxMsduQueue packs ~24 KiB per SDIO CMD53! */

static int s5_tx_coal_timer_cb(void *timer)
{
    void *glue = g_tx_coal_glue;
    (void)timer;
    g_tx_coal_armed      = 0u;
    g_tx_coal_since_wake = 0u;
    if (glue && p_orig_kalSetEvent && p_wlanGetGlueInfo && p_wlanGetGlueInfo() == glue) {
        u32 flag = *(volatile u32 *)((u8 *)glue + 0xd8u);
        if ((flag & 1u) == 0u) {
            g_tx_coal_tmr_cnt++;
            p_orig_kalSetEvent(glue);
        }
    }
    return 0; /* HRTIMER_NORESTART */
}

static inline u32 s5_tx_free_data_bufs(u8 *ad)
{
    /* Sum au2FreeBufferCount[0..3] (TC0 BK, TC1 BE, TC2 VI, TC3 VO; total pool = 39 bufs)
     * so WMM AC_VI/AC_VO adaptive page migration never fools the coalescer watermark. */
    return (u32)(*(volatile u16 *)(ad + 0x5cd8u))
         + (u32)(*(volatile u16 *)(ad + 0x5cdau))
         + (u32)(*(volatile u16 *)(ad + 0x5cdcu))
         + (u32)(*(volatile u16 *)(ad + 0x5cdeu));
}

static void s5_tx_wakeup_hook(void *prGlueInfo)
{
    u32 batch;
    int do_wake = 0;
    ulong flags;
    __sync_fetch_and_add(&g_active_hooks, 1);
    if (!prGlueInfo || !p_orig_kalSetEvent) {
        __sync_fetch_and_sub(&g_active_hooks, 1);
        return;
    }
    batch = g_tx_coal_batch;
    if (batch == 0u || !g_tx_coal_inited) {
        g_tx_coal_imm_cnt++;
        p_orig_kalSetEvent(prGlueInfo);
        __sync_fetch_and_sub(&g_active_hooks, 1);
        return;
    }
    flags = s5_irq_save();
    g_tx_coal_glue = prGlueInfo;
    g_tx_coal_since_wake++;
    {
        u8 *ad = *(u8 **)((u8 *)prGlueInfo + 0x6e4u);
        u32 free_data = ad ? s5_tx_free_data_bufs(ad) : 39u;
        /* Idle / low-load link (free_data >= 31 of 39, e.g. ping, SSH, TCP UP ACKs):
         * wake tx_thread immediately with 0 us delay; only coalesce when MT6630's TX
         * ring already has >= 8 packets in flight across all data ACs! */
        if (g_timers_stopping || !g_tx_coal_inited ||
            free_data >= 31u || (g_tx_coal_since_wake >= batch && free_data >= (batch >> 1))) {
            g_tx_coal_since_wake = 0u;
            if (g_tx_coal_armed && p_hrtimer_try_to_cancel) {
                g_tx_coal_armed = 0u;
                (void)p_hrtimer_try_to_cancel((void *)g_tx_coal_timer);
            }
            g_tx_coal_imm_cnt++;
            do_wake = 1;
        } else if (!g_timers_stopping && g_tx_coal_inited && !g_tx_coal_armed && p_hrtimer_start) {
            u32 us = g_tx_coal_us;
            if (us < 50u) us = 50u;
            if (us > 2000u) us = 2000u;
            g_tx_coal_armed = 1u;
            (void)p_hrtimer_start((void *)g_tx_coal_timer, (s64)us * 1000LL, 1u);
        }
    }
    s5_irq_restore(flags);
    if (do_wake)
        p_orig_kalSetEvent(prGlueInfo);
    __sync_fetch_and_sub(&g_active_hooks, 1);
}

static void s5_tx_done_wakeup_hook(void *prGlueInfo)
{
    u32 batch;
    int do_wake = 0;
    ulong flags;
    __sync_fetch_and_add(&g_active_hooks, 1);
    if (!prGlueInfo || !p_orig_kalSetEvent) {
        __sync_fetch_and_sub(&g_active_hooks, 1);
        return;
    }
    batch = g_tx_coal_batch;
    /* Never delay OID / control commands (rCmdQueue.u4NumElem @ +0x768) */
    if (batch == 0u || !g_tx_coal_inited || *(volatile u32 *)((u8 *)prGlueInfo + 0x768u) != 0u) {
        g_tx_coal_done_imm_cnt++;
        p_orig_kalSetEvent(prGlueInfo);
        __sync_fetch_and_sub(&g_active_hooks, 1);
        return;
    }
    flags = s5_irq_save();
    g_tx_coal_glue = prGlueInfo;
    {
        u8 *ad = *(u8 **)((u8 *)prGlueInfo + 0x6e4u);
        u32 free_data = ad ? s5_tx_free_data_bufs(ad) : batch;
        if (g_timers_stopping || !g_tx_coal_inited || free_data >= batch) {
            g_tx_coal_since_wake = 0u;
            if (g_tx_coal_armed && p_hrtimer_try_to_cancel) {
                g_tx_coal_armed = 0u;
                (void)p_hrtimer_try_to_cancel((void *)g_tx_coal_timer);
            }
            g_tx_coal_done_imm_cnt++;
            do_wake = 1;
        } else if (!g_timers_stopping && g_tx_coal_inited && !g_tx_coal_armed && p_hrtimer_start) {
            u32 us = g_tx_coal_us;
            if (us < 50u) us = 50u;
            if (us > 2000u) us = 2000u;
            g_tx_coal_armed = 1u;
            (void)p_hrtimer_start((void *)g_tx_coal_timer, (s64)us * 1000LL, 1u);
        }
    }
    s5_irq_restore(flags);
    if (do_wake)
        p_orig_kalSetEvent(prGlueInfo);
    __sync_fetch_and_sub(&g_active_hooks, 1);
}

/* /proc/s5_tx_coal: runtime tuning "<batch> [us]" (batch=0 disables coalescing, 1..32, us=50..2000) */
static s32 s5_proc_tx_coal_write(void *file, const void *ubuf, u32 count, void *ppos)
{
    u8 kbuf[24];
    u32 n, i = 0u, b = 0u, us = g_tx_coal_us;
    int got_b = 0;
    (void)file;
    (void)ppos;
    if (!p_copy_from_user || !ubuf || count == 0u || count >= sizeof(kbuf) ||
        (ulong)ubuf > 0xbf000000UL - sizeof(kbuf))
        return -22;
    n = count;
    if (p_copy_from_user(kbuf, ubuf, n) != 0UL) return -14;
    kbuf[n] = 0u;
    while (i < n && (kbuf[i] == ' ' || kbuf[i] == '\t')) i++;
    while (i < n && kbuf[i] >= '0' && kbuf[i] <= '9') {
        if (b > 100000u) return -22;
        b = b * 10u + (u32)(kbuf[i] - '0');
        got_b = 1;
        i++;
    }
    if (!got_b || b > 32u) return -22;
    while (i < n && (kbuf[i] == ' ' || kbuf[i] == '\t')) i++;
    if (i < n && kbuf[i] >= '0' && kbuf[i] <= '9') {
        u32 v = 0u;
        while (i < n && kbuf[i] >= '0' && kbuf[i] <= '9') {
            if (v > 100000u) return -22;
            v = v * 10u + (u32)(kbuf[i] - '0');
            i++;
        }
        if (v < 50u || v > 2000u) return -22;
        us = v;
    }
    g_tx_coal_batch = b;
    g_tx_coal_us    = us;
    if (b == 0u) {
        ulong flags = s5_irq_save();
        void *glue = g_tx_coal_glue;
        if (g_tx_coal_armed && p_hrtimer_try_to_cancel) {
            g_tx_coal_armed = 0u;
            (void)p_hrtimer_try_to_cancel((void *)g_tx_coal_timer);
        }
        g_tx_coal_since_wake = 0u;
        s5_irq_restore(flags);
        if (glue && p_orig_kalSetEvent && p_wlanGetGlueInfo && p_wlanGetGlueInfo() == glue &&
            (*(volatile u32 *)((u8 *)glue + 0xd8u) & 1u) == 0u)
            p_orig_kalSetEvent(glue);
    }
    printk(KERN_INFO "[s5_sae] tx_coal set: batch=%u us=%u (imm=%u done=%u tmr=%u)\n",
           b, us, g_tx_coal_imm_cnt, g_tx_coal_done_imm_cnt, g_tx_coal_tmr_cnt);
    return (s32)count;
}

/* /proc/s5_perf: Unified Stock (0) / High-Speed (1) wlan_gen3 performance profile.
 *   0 = 100% Stock (rWifiVar rx2os=4/vhtba=32, rQM Tc1MinRsv=1/qlen_upd=60, rx_gro=0, tx_coal=0, edca=0)
 *   1 = Best verified High-Speed (rWifiVar rx2os=32/vhtba=64, rQM Tc1MinRsv=6/qlen_upd=15,
 *       rx_gro=1 max=32 hold=1800us, tx_coal=16/1000us, AP native WMM AC_VI) */
static int s5_perf_apply(int enable)
{
    void *cur_glue;
    u8 *cur_ad;
    if (p_rtnl_lock) p_rtnl_lock();
    cur_glue = p_wlanGetGlueInfo ? p_wlanGetGlueInfo() : NULL;
    cur_ad   = (cur_glue && (*(volatile u32 *)((u8 *)cur_glue + 0xd8u) & 1u) == 0u)
               ? *(u8 **)((u8 *)cur_glue + 0x6e4u) : NULL;

    if (enable) {
        if (cur_ad && (u32)cur_ad >= 0xC0001000u) {
            if (!g_perf_rvar_valid && *(u32 *)(cur_ad + 0x318b0u) == 4u &&
                *(u8 *)(cur_ad + 0x316c4u) == 32u) {
                g_perf_adapter      = cur_ad;
                g_perf_orig_rx2os   = 4u;
                g_perf_orig_rxvhtba = 32u;
                g_perf_rvar_valid   = 1u;
            }
            if (g_perf_rvar_valid && cur_ad == g_perf_adapter) {
                *(u32 *)(cur_ad + 0x318b0u) = 32u;
                *(u8  *)(cur_ad + 0x316c4u) = 64u;
                g_perf_applied = 1u;
            }
            if (!g_perf_rqm_valid &&
                *(u32 *)(cur_ad + 0x31c14u) == 0u &&
                *(u32 *)(cur_ad + 0x31c18u) == 1u &&
                *(u32 *)(cur_ad + 0x31c24u) == 2u) {
                g_perf_tc1_adapter     = cur_ad;
                g_perf_orig_tc1_minrsv = 1u;
                g_perf_orig_qlen_upd   = (*(u32 *)(cur_ad + 0x31c48u) == 60u) ? 60u : 0u;
                g_perf_rqm_valid       = 1u;
            }
            if (g_perf_rqm_valid && cur_ad == g_perf_tc1_adapter) {
                *(u32 *)(cur_ad + 0x31c18u) = 6u;
                if (g_perf_orig_qlen_upd)
                    *(u32 *)(cur_ad + 0x31c48u) = 15u;
                g_perf_tc1_applied = 1u;
            }
        }
        g_rx_gro_max_pkts = 32u;
        g_rx_gro_hold_us  = 1800u;
        g_rx_gro_enabled  = 1u;
        g_tx_coal_us      = 1000u;
        g_tx_coal_batch   = 16u;
        g_perf_enabled    = 1u;
        if (p_rtnl_unlock) p_rtnl_unlock();
        printk(KERN_INFO "[s5_sae] perf=%u (HIGH SPEED: rvar=%u rqm=%u gro=32/1800us tx_coal=16/1000us)\n",
               (u32)g_perf_enabled, (u32)g_perf_applied, (u32)g_perf_tc1_applied);
    } else {
        if (g_perf_applied && g_perf_adapter && cur_ad == g_perf_adapter) {
            *(u32 *)(g_perf_adapter + 0x318b0u) = g_perf_orig_rx2os;
            *(u8  *)(g_perf_adapter + 0x316c4u) = g_perf_orig_rxvhtba;
        }
        g_perf_applied = 0u;
        if (g_perf_tc1_applied && g_perf_tc1_adapter && cur_ad == g_perf_tc1_adapter) {
            *(u32 *)(g_perf_tc1_adapter + 0x31c18u) = g_perf_orig_tc1_minrsv;
            if (g_perf_orig_qlen_upd)
                *(u32 *)(g_perf_tc1_adapter + 0x31c48u) = g_perf_orig_qlen_upd;
        }
        g_perf_tc1_applied = 0u;
        g_rx_gro_enabled   = 0u;
        g_tx_coal_batch    = 0u;
        g_perf_enabled     = 0u;
        if (p_rtnl_unlock) p_rtnl_unlock();

        /* Flush any queued GRO skbs & wake tx_thread cleanly outside rtnl_lock */
        if (g_rx_gro_glue && p_kalSetTxEvent2Rx && p_wlanGetGlueInfo &&
            p_wlanGetGlueInfo() == g_rx_gro_glue &&
            (*(volatile u32 *)((u8 *)g_rx_gro_glue + 0xd8u) & 1u) == 0u) {
            g_rx_gro_flush_req = 1u;
            p_kalSetTxEvent2Rx(g_rx_gro_glue);
        }
        {
            ulong flags = s5_irq_save();
            void *glue = g_tx_coal_glue;
            if (g_tx_coal_armed && p_hrtimer_try_to_cancel) {
                g_tx_coal_armed = 0u;
                (void)p_hrtimer_try_to_cancel((void *)g_tx_coal_timer);
            }
            g_tx_coal_since_wake = 0u;
            s5_irq_restore(flags);
            if (glue && p_orig_kalSetEvent && p_wlanGetGlueInfo && p_wlanGetGlueInfo() == glue &&
                (*(volatile u32 *)((u8 *)glue + 0xd8u) & 1u) == 0u)
                p_orig_kalSetEvent(glue);
        }
        if (g_edca_enabled || g_edca_saved)
            (void)s5_edca_apply(0, 0u, 0u, 0u, 0u);
        printk(KERN_INFO "[s5_sae] perf=0 (STOCK restored)\n");
    }
    return 0;
}

static s32 s5_proc_perf_write(void *file, const void *ubuf, u32 count, void *ppos)
{
    u8 ch = 0u;
    int rc;
    (void)file;
    (void)ppos;
    if (!p_copy_from_user || !ubuf || count == 0u || count > 16u ||
        (ulong)ubuf > 0xbf000000UL - 16UL)
        return -22;
    if (p_copy_from_user(&ch, ubuf, 1u) != 0UL)
        return -14;
    if (ch != '0' && ch != '1')
        return -22;
    rc = s5_perf_apply(ch == '1' ? 1 : 0);
    return (rc == 0) ? (s32)count : (s32)rc;
}

/* /proc/s5_edca: Custom WMM AC_VI EDCA turbo ("<en> [cwmin] [cwmax] [txop] [aifsn]").
 * AC_QUE_PARMS_T (10B, verified in mqmFillAcQueParam/nicQmUpdateWmmParms) @ prBssInfo+0xbe:
 *   +0 u2CWmin, +2 u2CWmax, +4 u2TxopLimit (32us units), +6 u2Aifsn, +8 ucIsACMSet, +9 fgIsACMSet.
 * Default turbo: CWmin=3, CWmax=7, TxopLimit=188 (6.016ms), AIFSN=2 (AC_VO backoff + 2x VI TXOP). */
static int s5_edca_apply(int enable, u16 cwmin, u16 cwmax, u16 txop, u16 aifsn)
{
    void *glue;
    u8 *ad, *bss, *vi;
    u8 bss_idx;
    u32 k;
    int rc = 0;
    if (p_rtnl_lock) p_rtnl_lock();
    if (!enable) {
        g_edca_enabled = 0u;
    }
    if (!p_wlanGetGlueInfo || !p_nicQmUpdateWmmParms) {
        if (!enable) g_edca_saved = 0u;
        rc = -19;
        goto out;
    }
    glue = p_wlanGetGlueInfo();
    if (!glue || (*(volatile u32 *)((u8 *)glue + 0xd8u) & 1u) != 0u) { /* GLUE_FLAG_HALT */
        if (!enable) g_edca_saved = 0u;
        rc = -19;
        goto out;
    }
    ad = *(u8 **)((u8 *)glue + 0x6e4u);
    if (!ad) {
        if (!enable) g_edca_saved = 0u;
        rc = -19;
        goto out;
    }
    bss = *(u8 **)(ad + 0x24u); /* prAdapter->prAisBssInfo */
    if (!bss || bss[0x19u] == 0u) { /* !fgIsNetActive */
        if (!enable) g_edca_saved = 0u;
        rc = -19;
        goto out;
    }
    bss_idx = bss[0x1au];
    if (bss_idx >= 4u) {
        if (!enable) g_edca_saved = 0u;
        rc = -22;
        goto out;
    }
    vi = bss + 0xbeu; /* arACQueParms[WMM_AC_VI=2] = +0xaa + 20 */
    if (!enable) {
        if (g_edca_saved) {
            for (k = 0u; k < 10u; ++k) vi[k] = g_edca_orig_vi[k];
            g_edca_saved = 0u;
            p_nicQmUpdateWmmParms(ad, bss_idx);
            printk(KERN_INFO "[s5_sae] edca=0 restored AP AC_VI (cw=%u/%u txop=%u aifsn=%u)\n",
                   (u32)*(u16 *)(vi + 0u), (u32)*(u16 *)(vi + 2u),
                   (u32)*(u16 *)(vi + 4u), (u32)*(u16 *)(vi + 6u));
        }
        rc = 0;
        goto out;
    }
    if (!g_edca_saved) {
        for (k = 0u; k < 10u; ++k) g_edca_orig_vi[k] = vi[k];
        g_edca_saved = 1u;
    }
    *(u16 *)(vi + 0u) = cwmin;
    *(u16 *)(vi + 2u) = cwmax;
    *(u16 *)(vi + 4u) = txop;
    *(u16 *)(vi + 6u) = aifsn;
    g_edca_enabled = 1u;
    p_nicQmUpdateWmmParms(ad, bss_idx);
    printk(KERN_INFO "[s5_sae] edca=1 AC_VI turbo: cw=%u/%u txop=%u(%uus) aifsn=%u bss=%u\n",
           (u32)cwmin, (u32)cwmax, (u32)txop, (u32)txop * 32u, (u32)aifsn, (u32)bss_idx);
out:
    if (p_rtnl_unlock) p_rtnl_unlock();
    return rc;
}

static s32 s5_proc_edca_write(void *file, const void *ubuf, u32 count, void *ppos)
{
    u8 kbuf[40];
    u32 n, i = 0u, vals[5] = { 0u, 3u, 7u, 156u, 2u }, nv = 0u;
    int rc;
    (void)file;
    (void)ppos;
    if (!p_copy_from_user || !ubuf || count == 0u || count >= sizeof(kbuf) ||
        (ulong)ubuf > 0xbf000000UL - sizeof(kbuf))
        return -22;
    n = count;
    if (p_copy_from_user(kbuf, ubuf, n) != 0UL) return -14;
    kbuf[n] = 0u;
    while (i < n && nv < 5u) {
        while (i < n && (kbuf[i] == ' ' || kbuf[i] == '\t' || kbuf[i] == '\n' || kbuf[i] == '\r')) i++;
        if (i >= n || kbuf[i] < '0' || kbuf[i] > '9') break;
        {
            u32 v = 0u;
            while (i < n && kbuf[i] >= '0' && kbuf[i] <= '9') {
                if (v > 100000u) return -22;
                v = v * 10u + (u32)(kbuf[i] - '0');
                i++;
            }
            vals[nv++] = v;
        }
    }
    if (nv == 0u || vals[0] > 1u || vals[1] > 15u || vals[2] > 1023u ||
        vals[1] > vals[2] || vals[3] > 255u || vals[4] < 1u || vals[4] > 15u)
        return -22;
    rc = s5_edca_apply((int)vals[0], (u16)vals[1], (u16)vals[2], (u16)vals[3], (u16)vals[4]);
    return (rc == 0) ? (s32)count : (s32)rc;
}

static int s5_start_ap_hook(void *wiphy, void *dev, void *settings)
{
    int rc = -22;
    u16 target_freq = 0u;
    u32 chan_width  = 0xffffffffu;
    int pinned = (p_try_module_get && p_try_module_get(&__this_module)) ? 1 : 0;
    __sync_fetch_and_add(&g_active_hooks, 1);
    if (!pinned && p_try_module_get) {
        if (p_orig_start_ap)
            rc = p_orig_start_ap(wiphy, dev, settings);
        __sync_fetch_and_sub(&g_active_hooks, 1);
        return rc;
    }
    /* Linux 3.18 struct cfg80211_ap_settings (verified against mtk_p2p_cfg80211_start_ap):
     *   +0x00: chandef.chan (+0x04 = u16 center_freq)
     *   +0x04: chandef.width (0=20_NOHT, 1=20, 2=40, 3=80)
     *   +0x10: beacon.head, +0x14: beacon.tail
     *   +0x28: beacon.head_len, +0x2c: beacon.tail_len */
    g_tx_mgmt_log_cnt  = 0u;
    g_sae_auth_log_cnt = 0u;
    g_add_key_log_cnt  = 0u;
    s5_sta_mfp_clear_all();
    if (settings) {
        u8 *chan = *(u8 **)settings;
        const u8 *b_head = *(const u8 **)((u8 *)settings + 0x10u);
        const u8 *b_tail = *(const u8 **)((u8 *)settings + 0x14u);
        u32 b_head_len   = *(u32 *)((u8 *)settings + 0x28u);
        u32 b_tail_len   = *(u32 *)((u8 *)settings + 0x2cu);
        if (chan) target_freq = *(u16 *)(chan + 0x04u);
        chan_width = *(u32 *)((u8 *)settings + 4u);
        s5_capture_ap_ies(b_head, b_head_len, b_tail, b_tail_len);
    } else {
        s5_clear_ap_ies();
    }
    s5_patch_wiphy_5g_chans(wiphy, target_freq, chan_width);
    if (p_orig_start_ap)
        rc = p_orig_start_ap(wiphy, dev, settings);
    if (rc != 0)
        s5_clear_ap_ies();
    __sync_fetch_and_sub(&g_active_hooks, 1);
    if (pinned && p_module_put) p_module_put(&__this_module);
    return rc;
}

static int s5_change_beacon_hook(void *wiphy, void *dev, void *info)
{
    int rc = -22;
    u32 head_len = 0u, tail_len = 0u;
    int pinned = (p_try_module_get && p_try_module_get(&__this_module)) ? 1 : 0;
    __sync_fetch_and_add(&g_active_hooks, 1);
    if (!pinned && p_try_module_get) {
        if (p_orig_change_beacon)
            rc = p_orig_change_beacon(wiphy, dev, info);
        __sync_fetch_and_sub(&g_active_hooks, 1);
        return rc;
    }
    /* Linux 3.18 struct cfg80211_beacon_data (verified against mtk_p2p_cfg80211_change_beacon):
     *   +0x00: head, +0x04: tail, +0x18: head_len, +0x1c: tail_len */
    if (info) {
        const u8 *head = *(const u8 **)((u8 *)info + 0x00u);
        const u8 *tail = *(const u8 **)((u8 *)info + 0x04u);
        head_len = *(u32 *)((u8 *)info + 0x18u);
        tail_len = *(u32 *)((u8 *)info + 0x1cu);
        if (head_len > 0u || tail_len > 0u)
            s5_capture_ap_ies(head, head_len, tail, tail_len);
    }
    if (p_orig_change_beacon)
        rc = p_orig_change_beacon(wiphy, dev, info);
    /* Stock mtk_p2p_cfg80211_change_beacon falls through into mvn r0,#21 (-EINVAL)
     * even after mboxSendMsg succeeds (0x48d44). Normalize valid updates to 0. */
    if (rc == -22 && wiphy && dev && info && (head_len > 0u || tail_len > 0u))
        rc = 0;
    __sync_fetch_and_sub(&g_active_hooks, 1);
    if (pinned && p_module_put) p_module_put(&__this_module);
    return rc;
}

static int s5_stop_ap_hook(void *wiphy, void *dev)
{
    int rc = 0;
    int pinned = (p_try_module_get && p_try_module_get(&__this_module)) ? 1 : 0;
    __sync_fetch_and_add(&g_active_hooks, 1);
    if (!pinned && p_try_module_get) {
        if (p_orig_stop_ap)
            rc = p_orig_stop_ap(wiphy, dev);
        __sync_fetch_and_sub(&g_active_hooks, 1);
        return rc;
    }
    s5_rx_gro_flush_if_needed();
    s5_clear_ap_ies();
    s5_sta_mfp_clear_all();
    if (p_orig_stop_ap)
        rc = p_orig_stop_ap(wiphy, dev);
    s5_rx_gro_flush_if_needed();
    __sync_fetch_and_sub(&g_active_hooks, 1);
    if (pinned && p_module_put) p_module_put(&__this_module);
    return rc;
}

/* Silence unused warning */
static void *resolve_sym(const char *name)
{
    ulong addr = kallsyms_lookup_name(name);
    if (!addr)
        printk(KERN_ERR "[s5_sae] missing symbol: %s\n", name);
    return (void *)addr;
}

static void s5_drain_active_hooks(void)
{
    u32 wait;
    __asm__ __volatile__("dmb ish" ::: "memory");
    if (p_msleep) {
        p_msleep(40u);
        for (wait = 0u; wait < 100u && __sync_fetch_and_add(&g_active_hooks, 0) > 0; ++wait)
            p_msleep(20u);
    }
}

int init_module(void)
{
    u8 *fn_parse_beacon;
    u8 *fn_create_wdev;
    u8 *fn_auth_rx;
    u8 *fn_rsn_check;
    u8 *fn_add_p2p_key;
    u8 *fn_bip_check;
    u8 *fn_tx_mgmt;
    u8 *fn_go_sta_upd;
    u8 *fn_rx_action;
    u8 *fn_bcn_upd;
    u8 *fn_p2p_prsp;
    void *fn_set_def_key;
    u8 *mgmt_stypes;
    u8 *mtk_p2p_ops;
    u8 *tx_bcn_tbl;
    u8 *p2p_prsp_tbl;
    u32 insn_wiphy, insn_auth, insn_akm, insn_alg, insn_gtk, insn_def;
    u32 insn_bip, insn_txm, insn_nsta, insn_saq;

    printk(KERN_INFO "[s5_sae] init: resolving wlan_gen3.ko symbols...\n");

    p_wiphy_register            = (fn_wiphy_register_t)resolve_sym("wiphy_register");
    p_p2pFuncBSSIDFindBssInfo   = (fn_p2pFuncBSSIDFindBssInfo_t)resolve_sym("p2pFuncBSSIDFindBssInfo");
    p_kalP2PIndicateRxMgmtFrame = (fn_kalP2PIndicateRxMgmtFrame_t)resolve_sym("kalP2PIndicateRxMgmtFrame");
    p_p2pFuncValidateAuth       = (fn_p2pFuncValidateAuth_t)resolve_sym("p2pFuncValidateAuth");
    p_cnmStaRecChangeState      = (fn_cnmStaRecChangeState_t)resolve_sym("cnmStaRecChangeState");
    p_cnmGetStaRecByAddress     = (fn_cnmGetStaRecByAddress_t)resolve_sym("cnmGetStaRecByAddress");
    p_orig_rsnGenerateRSNIE     = (fn_rsnGenerateRSNIE_t)resolve_sym("rsnGenerateRSNIE");
    p_nicTxConfigPktControlFlag = (fn_nicTxConfigPktControlFlag_t)resolve_sym("nicTxConfigPktControlFlag");
    p_nicTxConfigPktOption      = (fn_nicTxConfigPktOption_t)resolve_sym("nicTxConfigPktOption");
    p_cfg80211_new_sta          = (fn_cfg80211_new_sta_t)resolve_sym("cfg80211_new_sta");
    p_proc_create_data          = (fn_proc_create_data_t)kallsyms_lookup_name("proc_create_data");
    p_remove_proc_entry         = (fn_remove_proc_entry_t)kallsyms_lookup_name("remove_proc_entry");
    p_copy_from_user            = (fn_copy_from_user_t)kallsyms_lookup_name("__copy_from_user");
    p_copy_to_user              = (fn_copy_to_user_t)kallsyms_lookup_name("__copy_to_user");
    p_arm_ioremap               = (fn_arm_ioremap_t)kallsyms_lookup_name("__arm_ioremap");
    p_arm_iounmap               = (fn_arm_iounmap_t)kallsyms_lookup_name("__arm_iounmap");
    p_msleep                    = (fn_msleep_t)kallsyms_lookup_name("msleep");
    p_find_module               = (fn_find_module_t)kallsyms_lookup_name("find_module");
    p_try_module_get            = (fn_try_module_get_t)kallsyms_lookup_name("try_module_get");
    p_module_put                = (fn_module_put_t)kallsyms_lookup_name("module_put");
    p_rtnl_lock                 = (fn_void_t)kallsyms_lookup_name("rtnl_lock");
    p_rtnl_unlock               = (fn_void_t)kallsyms_lookup_name("rtnl_unlock");

    /* Pin wlan_gen3 module refcount so stock netdevstop cannot unload wlan_gen3 out from
     * under s5_sae.ko (prevents vmalloc unmapped write panic on subsequent rmmod s5_sae).
     * Strictly fail-closed if module refcount helpers are missing or wlan_gen3 is unloading! */
    g_wlan_mod = NULL;
    if (!p_find_module || !p_try_module_get || !p_module_put) {
        printk(KERN_ERR "[s5_sae] abort: missing module refcount helpers\n");
        return -2; /* -ENOENT */
    }
    {
        void *wm = p_find_module("wlan_gen3");
        if (!wm || !p_try_module_get(wm)) {
            printk(KERN_ERR "[s5_sae] abort: failed to pin wlan_gen3 module refcount\n");
            return -16; /* -EBUSY */
        }
        g_wlan_mod = wm;
    }

    fn_parse_beacon = (u8 *)resolve_sym("p2pFuncParseBeaconContent");
    fn_create_wdev  = (u8 *)resolve_sym("glP2pCreateWirelessDevice");
    fn_auth_rx      = (u8 *)resolve_sym("authCheckRxAuthFrameTransSeq");
    fn_rsn_check    = (u8 *)resolve_sym("rsnParserCheckForRSNCCMPPSK");
    fn_add_p2p_key  = (u8 *)resolve_sym("wlanoidSetAddP2PKey");
    fn_bip_check    = (u8 *)resolve_sym("rsnCheckBipKeyInstalled");
    fn_tx_mgmt      = (u8 *)resolve_sym("p2pFuncTxMgmtFrame");
    fn_go_sta_upd   = (u8 *)resolve_sym("kalP2PGOStationUpdate");
    fn_rx_action    = (u8 *)resolve_sym("nicRxProcessActionFrame");
    fn_bcn_upd      = (u8 *)resolve_sym("bssUpdateBeaconContent");
    fn_p2p_prsp     = (u8 *)resolve_sym("p2pFuncProcessP2pProbeRsp");
    fn_set_def_key  = resolve_sym("mtk_p2p_cfg80211_set_default_key");

    if (!p_wiphy_register || !p_p2pFuncBSSIDFindBssInfo || !p_kalP2PIndicateRxMgmtFrame ||
        !p_p2pFuncValidateAuth || !p_cnmStaRecChangeState || !p_cnmGetStaRecByAddress ||
        !p_orig_rsnGenerateRSNIE || !p_nicTxConfigPktControlFlag ||
        !p_nicTxConfigPktOption || !p_cfg80211_new_sta ||
        !fn_parse_beacon || !fn_create_wdev || !fn_auth_rx || !fn_rsn_check ||
        !fn_add_p2p_key || !fn_bip_check || !fn_tx_mgmt || !fn_go_sta_upd ||
        !fn_rx_action || !fn_bcn_upd || !fn_p2p_prsp ||
        !fn_set_def_key) {
        printk(KERN_ERR "[s5_sae] abort: wlan_gen3.ko not loaded or symbol mismatch\n");
        if (g_wlan_mod && p_module_put) { p_module_put(g_wlan_mod); g_wlan_mod = NULL; }
        return -2; /* -ENOENT */
    }

    /* Phase 1: Pre-validate ALL tables, ops, branch ranges, and code words BEFORE mutating
     * a single byte of wlan_gen3.ko so any mismatch aborts with zero partial live hooks! */
    mgmt_stypes  = *(u8 **)(fn_create_wdev + 0x148u);
    mtk_p2p_ops  = *(u8 **)(fn_create_wdev + 0x13cu);
    tx_bcn_tbl   = *(u8 **)(fn_bcn_upd + 0x130u);
    p2p_prsp_tbl = *(u8 **)(fn_p2p_prsp + 0x63cu);

    if (!mgmt_stypes || *(u16 *)(mgmt_stypes + 0x0eu) != 0x2010u ||
        *(u16 *)(mgmt_stypes + 0x26u) != 0x2010u) {
        printk(KERN_ERR "[s5_sae] mgmt_stypes mismatch @ %p (ap=0x%04x go=0x%04x)\n",
               mgmt_stypes,
               mgmt_stypes ? (u32)*(u16 *)(mgmt_stypes + 0x0eu) : 0u,
               mgmt_stypes ? (u32)*(u16 *)(mgmt_stypes + 0x26u) : 0u);
        goto fail;
    }
    if (!mtk_p2p_ops || *(void **)(mtk_p2p_ops + 0x24u) != fn_set_def_key ||
        !*(void **)(mtk_p2p_ops + 0x2cu)) {
        printk(KERN_ERR "[s5_sae] mtk_p2p_ops mismatch @ %p (+0x24=%p expected %p)\n",
               mtk_p2p_ops,
               mtk_p2p_ops ? *(void **)(mtk_p2p_ops + 0x24u) : NULL,
               fn_set_def_key);
        goto fail;
    }
    if (!tx_bcn_tbl || !p2p_prsp_tbl ||
        *(void **)(tx_bcn_tbl + 0x74u) != (void *)p_orig_rsnGenerateRSNIE ||
        *(void **)(tx_bcn_tbl + 0xf8u) != (void *)p_orig_rsnGenerateRSNIE ||
        *(void **)(p2p_prsp_tbl + 0x38u) != (void *)p_orig_rsnGenerateRSNIE) {
        printk(KERN_ERR "[s5_sae] IE table mismatch: bcn=%p prsp=%p\n",
               tx_bcn_tbl, p2p_prsp_tbl);
        goto fail;
    }
    if (encode_arm_branch((u32)(fn_create_wdev + 0xd4u), (u32)&s5_wiphy_register_hook, 0xeb000000u, &insn_wiphy) < 0 ||
        encode_arm_branch((u32)(fn_auth_rx + 0xc4u),     (u32)&s5_auth_rx_stub,        0xea000000u, &insn_auth)  < 0 ||
        encode_arm_branch((u32)(fn_rsn_check + 0xecu),   (u32)&s5_check_akm_stub,      0xea000000u, &insn_akm)   < 0 ||
        encode_arm_branch((u32)(fn_add_p2p_key + 0x258u),(u32)&s5_addkey_alg_stub,     0x0a000000u, &insn_alg)   < 0 ||
        encode_arm_branch((u32)(fn_add_p2p_key + 0x42cu),(u32)&s5_addkey_gtk_stub,     0xea000000u, &insn_gtk)   < 0 ||
        encode_arm_branch((u32)(fn_add_p2p_key + 0x57cu),(u32)&s5_addkey_def_stub,     0x0a000000u, &insn_def)   < 0 ||
        encode_arm_branch((u32)fn_bip_check,             (u32)&s5_rsnCheckBipKeyInstalled, 0xea000000u, &insn_bip) < 0 ||
        encode_arm_branch((u32)(fn_tx_mgmt + 0x13cu),    (u32)&s5_tx_mgmt_hook,        0xeb000000u, &insn_txm)   < 0 ||
        encode_arm_branch((u32)(fn_go_sta_upd + 0x80u),  (u32)&s5_new_sta_hook,        0xeb000000u, &insn_nsta)  < 0 ||
        encode_arm_branch((u32)(fn_rx_action + 0x298u),  (u32)&s5_sa_query_rx_stub,    0x1a000000u, &insn_saq)   < 0)
        goto fail_range;

    if (*(u32 *)(fn_parse_beacon + 0x2acu) != 0xe28334feu ||
        (*(u32 *)(fn_create_wdev + 0xd4u) & 0xff000000u) != 0xeb000000u ||
        *(u32 *)(fn_auth_rx + 0xc4u)       != 0xe1d521bau ||
        *(u32 *)(fn_rsn_check + 0xecu)     != 0xe1520003u ||
        *(u32 *)(fn_add_p2p_key + 0x258u)  != 0x03a03004u ||
        *(u32 *)(fn_add_p2p_key + 0x42cu)  != 0xe5c63066u ||
        *(u32 *)(fn_add_p2p_key + 0x57cu)  != 0x05c63067u ||
        *(u32 *)fn_bip_check               != 0xe3510000u ||
        (*(u32 *)(fn_tx_mgmt + 0x13cu) & 0xff000000u)   != 0xeb000000u ||
        (*(u32 *)(fn_go_sta_upd + 0x80u) & 0xff000000u) != 0xeb000000u ||
        *(u32 *)(fn_rx_action + 0x298u)    != 0x1a000014u) {
        printk(KERN_ERR "[s5_sae] abort: wlan_gen3.ko code site signature mismatch\n");
        goto fail;
    }

    /* Phase 2: Set trampoline return addresses before enabling any hooks */
    g_auth_cont_addr    = (u32)(fn_auth_rx + 0xc8u);
    g_auth_ret_addr     = (u32)(fn_auth_rx + 0x120u);
    g_akm_fail_addr     = (u32)(fn_rsn_check + 0xf4u);
    g_akm_ok_addr       = (u32)(fn_rsn_check + 0xfcu);
    g_addkey_alg_ret    = (u32)(fn_add_p2p_key + 0x26cu);
    g_addkey_gtk_ret    = (u32)(fn_add_p2p_key + 0x430u);
    g_addkey_def_ret    = (u32)(fn_add_p2p_key + 0x580u);
    g_sa_query_ret_addr = (u32)(fn_rx_action + 0x2f0u);
    __asm__ __volatile__("dmb ish" ::: "memory");

    /* 1. Beacon/ProbeResp RSN AKM: add r3, r3, #-0x02000000 -> ldr r3, [sp, #68] */
    if (apply_patch(PATCH_BEACON_AKM, (u32 *)(fn_parse_beacon + 0x2acu),
                    0xe28334feu, 0xffffffffu, 0xe59d3044u) < 0)
        goto fail;

    /* 2. wiphy->mgmt_stypes: enable AUTH (0x00B0, bit 11) for AP[3] and P2P_GO[9] */
    g_mgmt_ap_rx = (u16 *)(mgmt_stypes + 0x0eu);
    g_mgmt_go_rx = (u16 *)(mgmt_stypes + 0x26u);
    *g_mgmt_ap_rx = 0x2810u;
    *g_mgmt_go_rx = 0x2810u;

    /* 3. mtk_p2p_ops.{add_key, del_key, set_default_mgmt_key, start_ap, change_beacon, stop_ap} */
    g_ops_add_key = (void **)(mtk_p2p_ops + 0x18u);
    p_orig_add_key = (fn_add_key_t)(*g_ops_add_key);
    if (p_orig_add_key) *g_ops_add_key = (void *)&s5_add_key_hook;
    else                g_ops_add_key = NULL;

    g_ops_del_key = (void **)(mtk_p2p_ops + 0x20u);
    p_orig_del_key = (fn_del_key_t)(*g_ops_del_key);
    if (p_orig_del_key) *g_ops_del_key = (void *)&s5_del_key_hook;
    else                g_ops_del_key = NULL;

    g_ops_set_def_mgmt_key = (void **)(mtk_p2p_ops + 0x28u);
    p_orig_set_def_mgmt_key = *g_ops_set_def_mgmt_key;
    *g_ops_set_def_mgmt_key = (void *)&s5_set_default_mgmt_key;

    g_ops_start_ap = (void **)(mtk_p2p_ops + 0x2cu);
    p_orig_start_ap = (fn_start_ap_t)(*g_ops_start_ap);
    *g_ops_start_ap = (void *)&s5_start_ap_hook;

    g_ops_change_beacon = (void **)(mtk_p2p_ops + 0x30u);
    p_orig_change_beacon = (fn_change_beacon_t)(*g_ops_change_beacon);
    if (p_orig_change_beacon) *g_ops_change_beacon = (void *)&s5_change_beacon_hook;
    else                      g_ops_change_beacon = NULL;

    g_ops_stop_ap = (void **)(mtk_p2p_ops + 0x34u);
    p_orig_stop_ap = (fn_stop_ap_t)(*g_ops_stop_ap);
    if (p_orig_stop_ap) *g_ops_stop_ap = (void *)&s5_stop_ap_hook;
    else                g_ops_stop_ap = NULL;

    /* 4. glP2pCreateWirelessDevice+0xd4: bl wiphy_register -> bl s5_wiphy_register_hook */
    if (apply_patch(PATCH_WIPHY_REG, (u32 *)(fn_create_wdev + 0xd4u),
                    0xeb000000u, 0xff000000u, insn_wiphy) < 0)
        goto fail;

    /* Also live-enable NL80211_FEATURE_SAE if P2P wiphy was already registered */
    {
        u8 *bss_sym = *(u8 **)(fn_create_wdev + 0x150u);
        if (bss_sym) {
            if (p_rtnl_lock) p_rtnl_lock();
            void *prP2pInfo = *(void **)(bss_sym + 4u);
            if (prP2pInfo) {
                void *wiphy = *(void **)prP2pInfo;
                if (wiphy) {
                    u32 *p_feat = (u32 *)((u8 *)wiphy + 0x2cu);
                    g_live_bss_sym         = bss_sym;
                    g_live_wiphy           = wiphy;
                    g_live_wiphy_feat_ptr  = p_feat;
                    g_live_wiphy_feat_orig = *p_feat;
                    *p_feat |= 0x20u;
                    printk(KERN_INFO "[s5_sae] live-patched existing wiphy=%p features=0x%08x\n",
                           wiphy, *p_feat);
                    s5_patch_wiphy_5g_chans(wiphy, 0u, 0xffffffffu);
                }
            }
            if (p_rtnl_unlock) p_rtnl_unlock();
        }
    }

    /* Resolve wlanGetGlueInfo / nicQmUpdateWmmParms before applying remaining patches */
    p_wlanGetGlueInfo     = (fn_wlanGetGlueInfo_t)resolve_sym("wlanGetGlueInfo");
    p_nicQmUpdateWmmParms = (fn_nicQmUpdateWmmParms_t)kallsyms_lookup_name("nicQmUpdateWmmParms");

    /* 5..11. Remaining pre-validated code patches */
    if (apply_patch(PATCH_AUTH_RX,     (u32 *)(fn_auth_rx + 0xc4u),     0xe1d521bau, 0xffffffffu, insn_auth) < 0 ||
        apply_patch(PATCH_ASSOC_AKM,   (u32 *)(fn_rsn_check + 0xecu),   0xe1520003u, 0xffffffffu, insn_akm)  < 0 ||
        apply_patch(PATCH_ADDKEY_ALG,  (u32 *)(fn_add_p2p_key + 0x258u),0x03a03004u, 0xffffffffu, insn_alg)  < 0 ||
        apply_patch(PATCH_ADDKEY_GTK,  (u32 *)(fn_add_p2p_key + 0x42cu),0xe5c63066u, 0xffffffffu, insn_gtk)  < 0 ||
        apply_patch(PATCH_ADDKEY_DEF,  (u32 *)(fn_add_p2p_key + 0x57cu),0x05c63067u, 0xffffffffu, insn_def)  < 0 ||
        apply_patch(PATCH_BIP_CHECK,   (u32 *)fn_bip_check,             0xe3510000u, 0xffffffffu, insn_bip)  < 0 ||
        apply_patch(PATCH_TX_MGMT,     (u32 *)(fn_tx_mgmt + 0x13cu),    0xeb000000u, 0xff000000u, insn_txm)  < 0 ||
        apply_patch(PATCH_NEW_STA,     (u32 *)(fn_go_sta_upd + 0x80u),  0xeb000000u, 0xff000000u, insn_nsta) < 0 ||
        apply_patch(PATCH_SA_QUERY_RX, (u32 *)(fn_rx_action + 0x298u),  0x1a000014u, 0xffffffffu, insn_saq)  < 0)
        goto fail;

    /* 12. Hook rsnGenerateRSNIE in all 3 Beacon/ProbeResp IE tables (40B reserved) */
    g_ie_slot_bcn      = (void **)(tx_bcn_tbl + 0x74u);
    g_ie_slot_prsp     = (void **)(tx_bcn_tbl + 0xf8u);
    g_ie_slot_p2p_prsp = (void **)(p2p_prsp_tbl + 0x38u);
    *g_ie_slot_bcn      = (void *)&s5_rsn_gen_ie_hook;
    *g_ie_slot_prsp     = (void *)&s5_rsn_gen_ie_hook;
    *g_ie_slot_p2p_prsp = (void *)&s5_rsn_gen_ie_hook;

    /* 13. Optional: resolve aucDebugModule from kalDevPortRead literal pool (+0x124),
     *     batch rx_thread netif_rx_ni() softirqs, and coalesce kalHardStartXmit TX wakeups. */
    {
        u8 *fn_port_read = (u8 *)kallsyms_lookup_name("kalDevPortRead");
        u8 *fn_rx_thread = (u8 *)kallsyms_lookup_name("rx_thread");
        u8 *fn_rx_ind    = (u8 *)kallsyms_lookup_name("kalRxIndicateOnePkt");
        u8 *fn_hard_xmit = (u8 *)kallsyms_lookup_name("kalHardStartXmit");
        u8 *fn_tx_int    = (u8 *)kallsyms_lookup_name("nicProcessTxInterrupt");
        u8 *fn_set_ev    = (u8 *)kallsyms_lookup_name("kalSetEvent");
        u32 insn_rxloop = 0u, insn_rxnet = 0u, insn_rxwk = 0u, insn_txwk = 0u, insn_txdn = 0u;
        int rx_batched = 0, rx_gro_tmr = 0, tx_coaled = 0, tx_done_coaled = 0;
        if (fn_port_read) {
            u8 *dbg_sym = *(u8 **)(fn_port_read + 0x124u);
            if (dbg_sym && ((ulong)dbg_sym) >= 0xbf000000UL)
                g_hal_dbg_ptr = dbg_sym;
        }
        p_orig_kalRxIndicateOnePkt = (fn_kalRxIndicateOnePkt_t)fn_rx_ind;
        p_netif_rx                 = (fn_netif_rx_t)kallsyms_lookup_name("netif_rx");
        p_netif_rx_ni              = (fn_netif_rx_t)kallsyms_lookup_name("netif_rx_ni");
        p_napi_gro_receive         = (fn_napi_gro_receive_t)kallsyms_lookup_name("napi_gro_receive");
        p_napi_gro_flush           = (fn_napi_gro_flush_t)kallsyms_lookup_name("napi_gro_flush");
        p_local_bh_enable_ip       = (fn_local_bh_enable_ip_t)kallsyms_lookup_name("__local_bh_enable_ip");
        p_test_and_clear_bit       = (fn_test_and_clear_bit_t)kallsyms_lookup_name("_test_and_clear_bit");
        p_kalSetTxEvent2Rx         = (fn_kalSetEvent_t)kallsyms_lookup_name("kalSetTxEvent2Rx");
        p_orig_kalSetEvent         = (fn_kalSetEvent_t)fn_set_ev;
        p_hrtimer_init             = (fn_hrtimer_init_t)kallsyms_lookup_name("hrtimer_init");
        p_hrtimer_start            = (fn_hrtimer_start_t)kallsyms_lookup_name("hrtimer_start");
        p_hrtimer_cancel           = (fn_hrtimer_cancel_t)kallsyms_lookup_name("hrtimer_cancel");
        p_hrtimer_try_to_cancel    = (fn_hrtimer_cancel_t)kallsyms_lookup_name("hrtimer_try_to_cancel");
        if (p_napi_gro_receive && p_napi_gro_flush && p_local_bh_enable_ip) {
            u32 k;
            for (k = 0u; k < 24u; ++k) g_rx_napi[k] = 0u;
            g_rx_napi[0] = (u32)&g_rx_napi[0]; /* poll_list.next */
            g_rx_napi[1] = (u32)&g_rx_napi[0]; /* poll_list.prev */
            g_rx_napi[2] = 1u;                 /* NAPI_STATE_SCHED */
            g_rx_napi[3] = 64u;                /* weight */
            g_rx_gro_ready = 1u;
        }
        if (fn_rx_thread && fn_rx_ind && p_netif_rx && p_netif_rx_ni &&
            encode_arm_branch((u32)(fn_rx_thread + 0x20cu), (u32)&s5_rx_ind_batch_hook, 0xeb000000u, &insn_rxloop) == 0 &&
            encode_arm_branch((u32)(fn_rx_ind + 0x1b8u),    (u32)&s5_netif_rx_batch_hook, 0xeb000000u, &insn_rxnet) == 0 &&
            (*(u32 *)(fn_rx_thread + 0x20cu) & 0xff000000u) == 0xeb000000u &&
            (*(u32 *)(fn_rx_ind + 0x1b8u)    & 0xff000000u) == 0xeb000000u) {
            if (g_rx_gro_ready && p_test_and_clear_bit && p_kalSetTxEvent2Rx &&
                p_hrtimer_init && p_hrtimer_start && p_hrtimer_cancel && p_hrtimer_try_to_cancel &&
                *(u32 *)(fn_rx_thread + 0xa8u) == 0xe3a0000eu &&
                *(u32 *)(fn_rx_thread + 0xacu) == 0xe28410d8u &&
                (*(u32 *)(fn_rx_thread + 0xb0u) & 0xff000000u) == 0xeb000000u &&
                encode_arm_branch((u32)(fn_rx_thread + 0xb0u), (u32)&s5_rx_wake_hook, 0xeb000000u, &insn_rxwk) == 0) {
                p_hrtimer_init((void *)g_rx_gro_timer, 1 /* CLOCK_MONOTONIC */, 1u /* HRTIMER_MODE_REL */);
                *(fn_hrtimer_cb_t *)((u8 *)g_rx_gro_timer + 0x20u) = s5_rx_gro_timer_cb;
                g_rx_gro_armed      = 0u;
                g_rx_gro_flush_req  = 0u;
                g_rx_gro_held_pkts  = 0u;
                g_rx_gro_tmr_inited = 1u;
                __asm__ __volatile__("dmb ish" ::: "memory");
                if (apply_patch(PATCH_RX_WAKE_FLUSH, (u32 *)(fn_rx_thread + 0xb0u),
                                0xeb000000u, 0xff000000u, insn_rxwk) == 0)
                    rx_gro_tmr = 1;
                else
                    g_rx_gro_tmr_inited = 0u;
            }
            if (apply_patch(PATCH_RX_NETIF,      (u32 *)(fn_rx_ind + 0x1b8u),    0xeb000000u, 0xff000000u, insn_rxnet) == 0 &&
                apply_patch(PATCH_RX_BATCH_LOOP, (u32 *)(fn_rx_thread + 0x20cu), 0xeb000000u, 0xff000000u, insn_rxloop) == 0)
                rx_batched = 1;
        }
        if (fn_hard_xmit && p_orig_kalSetEvent &&
            p_hrtimer_init && p_hrtimer_start && p_hrtimer_cancel && p_hrtimer_try_to_cancel &&
            *(u32 *)(fn_hard_xmit + 0x2a4u) == 0xe1a00004u &&
            (*(u32 *)(fn_hard_xmit + 0x2a8u) & 0xff000000u) == 0xeb000000u &&
            encode_arm_branch((u32)(fn_hard_xmit + 0x2a8u), (u32)&s5_tx_wakeup_hook, 0xeb000000u, &insn_txwk) == 0) {
            p_hrtimer_init((void *)g_tx_coal_timer, 1 /* CLOCK_MONOTONIC */, 1u /* HRTIMER_MODE_REL */);
            *(fn_hrtimer_cb_t *)((u8 *)g_tx_coal_timer + 0x20u) = s5_tx_coal_timer_cb;
            g_tx_coal_armed  = 0u;
            g_tx_coal_inited = 1u;
            __asm__ __volatile__("dmb ish" ::: "memory");
            if (apply_patch(PATCH_TX_WAKEUP, (u32 *)(fn_hard_xmit + 0x2a8u), 0xeb000000u, 0xff000000u, insn_txwk) == 0)
                tx_coaled = 1;
            if (tx_coaled && fn_tx_int &&
                *(u32 *)(fn_tx_int + 0xb0u) == 0xe8bd4038u &&
                (*(u32 *)(fn_tx_int + 0xb4u) & 0xff000000u) == 0xea000000u &&
                encode_arm_branch((u32)(fn_tx_int + 0xb4u), (u32)&s5_tx_done_wakeup_hook, 0xea000000u, &insn_txdn) == 0 &&
                apply_patch(PATCH_TX_DONE_WAKEUP, (u32 *)(fn_tx_int + 0xb4u), 0xea000000u, 0xff000000u, insn_txdn) == 0)
                tx_done_coaled = 1;
        }
        printk(KERN_INFO "[s5_sae] perf rx_batch=%d rx_gro=%u/%d(m=%u,us=%u) tx_coal=%d/%d(b=%u,us=%u) hal_dbg=%p\n",
               rx_batched, (u32)g_rx_gro_ready, rx_gro_tmr, g_rx_gro_max_pkts, g_rx_gro_hold_us,
               tx_coaled, tx_done_coaled, g_tx_coal_batch, g_tx_coal_us, g_hal_dbg_ptr);
    }

    if (p_proc_create_data && p_copy_from_user && p_copy_to_user &&
        p_arm_ioremap && p_arm_iounmap) {
        u32 k;
        for (k = 0u; k < 32u; ++k) g_dma_fops[k] = NULL;
        g_dma_fops[0] = (void *)&__this_module;     /* .owner @ +0x00 */
        g_dma_fops[3] = (void *)&s5_proc_dma_write; /* .write @ +0x0c */
        if (p_proc_create_data("s5_dma", 0200u, NULL, g_dma_fops, NULL))
            g_proc_dma_created = 1u;
        for (k = 0u; k < 32u; ++k) g_sdio_hs_fops[k] = NULL;
        g_sdio_hs_fops[0] = (void *)&__this_module;         /* .owner @ +0x00 */
        g_sdio_hs_fops[3] = (void *)&s5_proc_sdio_hs_write; /* .write @ +0x0c */
        if (p_proc_create_data("s5_sdio_hs", 0200u, NULL, g_sdio_hs_fops, NULL))
            g_proc_sdio_hs_created = 1u;
        for (k = 0u; k < 32u; ++k) g_tx_coal_fops[k] = NULL;
        g_tx_coal_fops[0] = (void *)&__this_module;         /* .owner @ +0x00 */
        g_tx_coal_fops[3] = (void *)&s5_proc_tx_coal_write; /* .write @ +0x0c */
        if (p_proc_create_data("s5_tx_coal", 0200u, NULL, g_tx_coal_fops, NULL))
            g_proc_tx_coal_created = 1u;
        for (k = 0u; k < 32u; ++k) g_rx_gro_fops[k] = NULL;
        g_rx_gro_fops[0] = (void *)&__this_module;        /* .owner @ +0x00 */
        g_rx_gro_fops[3] = (void *)&s5_proc_rx_gro_write; /* .write @ +0x0c */
        if (p_proc_create_data("s5_rx_gro", 0200u, NULL, g_rx_gro_fops, NULL))
            g_proc_rx_gro_created = 1u;
        for (k = 0u; k < 32u; ++k) g_edca_fops[k] = NULL;
        g_edca_fops[0] = (void *)&__this_module;        /* .owner @ +0x00 */
        g_edca_fops[3] = (void *)&s5_proc_edca_write;   /* .write @ +0x0c */
        if (p_proc_create_data("s5_edca", 0200u, NULL, g_edca_fops, NULL))
            g_proc_edca_created = 1u;
        for (k = 0u; k < 32u; ++k) g_perf_fops[k] = NULL;
        g_perf_fops[0] = (void *)&__this_module;        /* .owner @ +0x00 */
        g_perf_fops[3] = (void *)&s5_proc_perf_write;   /* .write @ +0x0c */
        if (p_proc_create_data("s5_perf", 0200u, NULL, g_perf_fops, NULL))
            g_proc_perf_created = 1u;
    }

    /* Live-enable 5 GHz VHT80 + channels on wlan0 primary STA wiphy AFTER all code patches succeed */
    s5_unlock_sta_wiphy_5g(p_wlanGetGlueInfo);

    printk(KERN_INFO "[s5_sae] READY: 12 WPA3-SAE(H2E+H&P) + 802.11w MFP/SAQ + 5GHz VHT80 + dma=%u perf=%u(stock)\n",
           (u32)g_proc_dma_created, (u32)g_proc_perf_created);
    return 0;

fail_range:
    printk(KERN_ERR "[s5_sae] abort: branch target out of +-32MB ARM range\n");
fail:
    revert_all_patches();
    s5_drain_active_hooks();
    s5_cancel_timers_after_drain();
    if (g_wlan_mod && p_module_put) { p_module_put(g_wlan_mod); g_wlan_mod = NULL; }
    return -22; /* -EINVAL */
}

void cleanup_module(void)
{
    void *glue = NULL;
    revert_all_patches();
    /* Drain any in-flight hook/stub calls on other CPUs before canceling hrtimers and freeing .text */
    s5_drain_active_hooks();
    s5_cancel_timers_after_drain();
    if (p_wlanGetGlueInfo) glue = p_wlanGetGlueInfo();
    if (glue && (*(volatile u32 *)((u8 *)glue + 0xd8u) & 1u) == 0u)
        s5_rx_gro_flush_if_needed();
    g_rx_gro_ready = 0u;
    if (g_wlan_mod && p_module_put) {
        p_module_put(g_wlan_mod);
        g_wlan_mod = NULL;
    }
    printk(KERN_INFO "[s5_sae] unloaded cleanly (commits=%u confirms=%u bip=%u saq=%u gro=%u/%u)\n",
           g_sae_rx_commit_cnt, g_sae_rx_confirm_cnt, g_bip_key_cnt, g_sa_query_rx_cnt,
           g_rx_gro_pkts, g_rx_gro_flushes);
}
