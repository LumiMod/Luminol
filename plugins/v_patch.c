/* Unified Video Unlock + 5.9K/OpenGate Bitrate Control Plugin: v_patch.s5p (strict FAT32 8.3)
 *
 * Architecture: 6 处 Hook + 零 Hook 0x067E6DD8 格式表直写 + 零 Hook VBV2/实时菜单同步
 *
 * Fuses Luminol's anchor-guarded MC801 V2.90 safety, zero-hook 0x067E6DD8 MOV format
 * jump-table direct RAM writes, instant live UI menu sync, unified A:\S5_DK.LOG telemetry,
 * and unified "视频解锁" Luminol tab (backwards-compatible with "v_patch" KV namespace)
 * with Round-4 real-HW verified 250M/265M HEVC rate-control + VBV2 boost (opt-in; defaults
 * conservatively to 200M 原厂), non-destructive NTSC + PAL menu append preserving 100% of
 * stock modes, and 99h59m59s unlimited recording timer:
 *
 *   1. Multi-Anchor Firmware Guard (100% verified BEFORE any prefill, hook, or RAM write):
 *        - 11 core MC801 V2.90 03_program.bin signature anchors (including stock 0x068261B6=0x4628).
 *        - 13 aligned uint32_t 0x067E6DD8 MOV format jump-table entries (0x03FA / 0x03FC).
 *        - 4 aligned uint32_t struct_74C[+0x654] VBV2 anchors (182,400..300,000, 0x1056..0x1059).
 *        - Distinct error reporting for anchor mismatch vs prefill failure vs partial hook rollback.
 *
 *   2. Minimal-Invasion Hybrid Patching (6 处 Hook + 零 Hook 0x067E6DD8 格式表直写):
 *        - Data Patch A (0 hooks): 13 aligned uint32_t words in 0x067E6DD8 (0x03FA -> 0x03FC),
 *          enabling 6x 4K/C4K/4K-A 400M ALL-I + 3x FHD 200M ALL-I + 4x Extra MOV modes without
 *          hooking 0x067E6DA4.
 *        - Data Patch B (0 hooks): aligned uint32_t struct_74C[+0x654] VBV2 refill rate
 *          (0x069C1E5C..0x069C25A8 for 0x1056..0x1057 only; 0x1058/0x1059 stay 100% stock 182,400),
 *          strictly locked while recording (0x0B3939D8 != 0) and atomically restored on 200M / OFF /
 *          hot-unload / dram_sleep.
 *        - Data Patch C (anchor-guarded instant live menu sync): updates live UI table 0x08A6836C
 *          on init & UI toggles when verified to hold stock NTSC MOV (34 entries) or PAL MOV (22
 *          entries), skipping MP4/non-MOV tables and strictly capped at 92 entries (0x08A6836C..
 *          0x08A68653, strictly before next stock table @ 0x08A68654).
 *        - 6 Clean 4B Chained Hooks (all restored byte-for-byte on hot-unload / dram_sleep):
 *            * 0x06826102 (inline 4B): Unlimited recording time + 0x08CC2048 0x707 -> 0x57E3F
 *            * 0x0646287E (inline 4B): Dynamic QID validator faithfully preserving ALL 6 stock
 *                                      pre-whitelist hardware/mode guards (0x06462892..0x06462960)
 *                                      plus HDMI RAW (0x06462962), NTSC/PAL isolation, and crop check
 *            * 0x06693104 (BL     4B): Non-destructive MOV menu append (NTSC/PAL) + dcache_clean_inv
 *            * 0x065AF25C (inline 4B): Prefilled write-once immutable HEVC profile table (8 x 128B)
 *            * 0x065A6742 (inline 4B): Prefilled write-once immutable HEVC rc12 table (8 x 64B)
 *            * 0x0656DDAA (inline 4B): Recording bitrate reporting (0x02AC when > 200M)
 *
 *   3. DDR-Safe Per-Mode Bitrate Ceilings (91.00 MiB fixed HEVC pool @ 07:0x0773E3C0):
 *        - Default tier: 200M (原厂) — 100% stock HEVC rate-control & VBV2 (182,400) passthrough.
 *        - 0x1056 (5.9K 29.97p, w[0]=83M): up to 265M (88.9M).
 *        - 0x1057 (5.9K 25.00p, w[0]=89M): up to 210M (88.6M).
 *        - 0x1058 (5.9K 24.00p, w[0]=91M) & 0x1059 (5.9K 23.98p, w[0]=91M): 100% untouched stock
 *          passthrough (w[17]=1, w[18]=192M, rc12=stock, VBV2=182,400) even under 250M/265M!
 *        - 0x00ED (6K OG 23.98p, w[0]=91M): 100% untouched stock 200M (strict OOM redline).
 *        - 5.4K OG (0x00F0/0x00EF, rec_mode 0x02AB, enc_mode 0x1054/0x1055): excluded (Fixes #55;
 *          stock MC801 V2.90 omits sensor mode key 0x2E in 0x06FB0770 -> 0x0649D738 returns 0 ->
 *          record-start deadlock at 07_postboot3:0x07737D82 rcv_mbx across all bitrates).
 *        - 4K/C4K/4K-A ALL-I (0x0090..B8): 100% untouched native stock 400M 4:2:2 10-bit H.264.
 *
 * ZERO libc/heap, ZERO SD I/O inside hooks or dram_sleep teardown, stack <= 256 B.
 */
#include <stddef.h>
#include "s5_plugin_abi.h"
#include "common/s5_common.h"
#include "nroff_inc/nroff_core.h"

#define FOURCC_VPAT                  0x54415056u /* "VPAT" */

static const S5TrEntry k_vp_tr[] = {
    TRANSLATION("vp.br.200m",               S5_LANG_EN, "200M (Stock)"),
    TRANSLATION("vp.br.200m",               S5_LANG_ZH, "200M (原厂)"),
    TRANSLATION("vp.br.250m",               S5_LANG_EN, "250M (Stable)"),
    TRANSLATION("vp.br.250m",               S5_LANG_ZH, "250M (稳态)"),
    TRANSLATION("vp.br.265m",               S5_LANG_EN, "265M (Max Safe)"),
    TRANSLATION("vp.br.265m",               S5_LANG_ZH, "265M (满血安全)"),
    TRANSLATION("vp.caps.off",              S5_LANG_EN, "OFF (Stock 200M)"),
    TRANSLATION("vp.caps.off",              S5_LANG_ZH, "已关闭(原厂 200M)"),
    TRANSLATION("vp.caps.stock",            S5_LANG_EN, "HEVC Stock 200M | ALL-I 400M"),
    TRANSLATION("vp.caps.stock",            S5_LANG_ZH, "HEVC原厂200M | ALL-I 400M"),
    TRANSLATION("vp.caps.tail",             S5_LANG_EN, "M 24p/6K:Stock"),
    TRANSLATION("vp.caps.tail",             S5_LANG_ZH, "M 24p/6K:原厂"),
    TRANSLATION("vp.item.alli",             S5_LANG_EN, "Unlock 4K 400M ALL-I"),
    TRANSLATION("vp.item.alli",             S5_LANG_ZH, "解锁 4K 400M ALL-I"),
    TRANSLATION("vp.item.br_cap",           S5_LANG_EN, "5.9K Bitrate Cap"),
    TRANSLATION("vp.item.br_cap",           S5_LANG_ZH, "5.9K 码率上限"),
    TRANSLATION("vp.item.caps",             S5_LANG_EN, "Per-FPS Safe Caps"),
    TRANSLATION("vp.item.caps",             S5_LANG_ZH, "各帧率安全上限"),
    TRANSLATION("vp.item.enable",           S5_LANG_EN, "Video & Time Unlock"),
    TRANSLATION("vp.item.enable",           S5_LANG_ZH, "视频规格与时长解锁"),
    TRANSLATION("vp.item.nroff",            S5_LANG_EN, "Disable Video NR/Sharp"),
    TRANSLATION("vp.item.nroff",            S5_LANG_ZH, "关闭视频降噪和锐化"),
    TRANSLATION("vp.item.nroff_st",         S5_LANG_EN, "NR/Sharp Status"),
    TRANSLATION("vp.item.nroff_st",         S5_LANG_ZH, "降噪/锐化状态"),
    TRANSLATION("vp.item.og3k",             S5_LANG_EN, "Unlock 3K OpenGate"),
    TRANSLATION("vp.item.og3k",             S5_LANG_ZH, "解锁 3K OpenGate"),
    TRANSLATION("vp.item.og6k",             S5_LANG_EN, "Unlock 6K OpenGate"),
    TRANSLATION("vp.item.og6k",             S5_LANG_ZH, "解锁 6K OpenGate"),
    TRANSLATION("vp.item.refresh",          S5_LANG_EN, "Re-verify & Sync Menu"),
    TRANSLATION("vp.item.refresh",          S5_LANG_ZH, "重新校验并刷新菜单"),
    TRANSLATION("vp.item.status",           S5_LANG_EN, "Anchor & VBV2 Status"),
    TRANSLATION("vp.item.status",           S5_LANG_ZH, "锚点与VBV2状态"),
    TRANSLATION("vp.nroff.active_boot",     S5_LANG_EN, "Active (this boot)"),
    TRANSLATION("vp.nroff.active_boot",     S5_LANG_ZH, "已生效（本次开机）"),
    TRANSLATION("vp.nroff.active_rest",     S5_LANG_EN, "Active (stock after reboot)"),
    TRANSLATION("vp.nroff.active_rest",     S5_LANG_ZH, "已生效（重启后恢复原厂）"),
    TRANSLATION("vp.nroff.fw_mismatch",     S5_LANG_EN, "Inactive: FW mismatch"),
    TRANSLATION("vp.nroff.fw_mismatch",     S5_LANG_ZH, "未生效：固件不匹配"),
    TRANSLATION("vp.nroff.off",             S5_LANG_EN, "OFF (Stock NR/Sharp)"),
    TRANSLATION("vp.nroff.off",             S5_LANG_ZH, "关闭（原厂画质）"),
    TRANSLATION("vp.nroff.pending",         S5_LANG_EN, "Pending reboot"),
    TRANSLATION("vp.nroff.pending",         S5_LANG_ZH, "等待重启后生效"),
    TRANSLATION("vp.nroff.write_fail",      S5_LANG_EN, "Write failed, reboot to check"),
    TRANSLATION("vp.nroff.write_fail",      S5_LANG_ZH, "写入失败，请重启检查"),
    TRANSLATION("vp.og3k.48p",              S5_LANG_EN, "48p Only (NTSC)"),
    TRANSLATION("vp.og3k.48p",              S5_LANG_ZH, "仅 48p (NTSC)"),
    TRANSLATION("vp.og3k.60p50p",           S5_LANG_EN, "60p/50p Only"),
    TRANSLATION("vp.og3k.60p50p",           S5_LANG_ZH, "仅 60p/50p"),
    TRANSLATION("vp.og3k.all",              S5_LANG_EN, "All 48/50/60p"),
    TRANSLATION("vp.og3k.all",              S5_LANG_ZH, "全开 48/50/60p"),
    TRANSLATION("vp.og3k.off",              S5_LANG_EN, "OFF (Stock)"),
    TRANSLATION("vp.og3k.off",              S5_LANG_ZH, "关闭 (原厂)"),
    TRANSLATION("vp.st.anchor_err",         S5_LANG_EN, "Anchor err "),
    TRANSLATION("vp.st.anchor_err",         S5_LANG_ZH, "锚点异常 "),
    TRANSLATION("vp.st.anchor_pfx",         S5_LANG_EN, "A"),
    TRANSLATION("vp.st.anchor_pfx",         S5_LANG_ZH, "锚"),
    TRANSLATION("vp.st.fmt_vbv_err",        S5_LANG_EN, "Fmt/VBV anchor err"),
    TRANSLATION("vp.st.fmt_vbv_err",        S5_LANG_ZH, "格式/VBV锚点异常"),
    TRANSLATION("vp.st.hook_fail",          S5_LANG_EN, "Hook failed (rolled back)"),
    TRANSLATION("vp.st.hook_fail",          S5_LANG_ZH, "Hook挂接失败(已回滚)"),
    TRANSLATION("vp.st.prefill_fail",       S5_LANG_EN, "RC prefill failed"),
    TRANSLATION("vp.st.prefill_fail",       S5_LANG_ZH, "码控表预填失败"),
    TRANSLATION("vp.tab",                   S5_LANG_EN, "Video Unlock"),
    TRANSLATION("vp.tab",                   S5_LANG_ZH, "视频解锁"),
    TRANSLATION("vp.toast.err_anchor",      S5_LANG_EN, "Anchor mismatch, writes aborted"),
    TRANSLATION("vp.toast.err_anchor",      S5_LANG_ZH, "锚点不匹配，已中止写入"),
    TRANSLATION("vp.toast.err_hook",        S5_LANG_EN, "Hook install failed, rolled back"),
    TRANSLATION("vp.toast.err_hook",        S5_LANG_ZH, "Hook挂接失败，已安全回滚"),
    TRANSLATION("vp.toast.err_prefill",     S5_LANG_EN, "RC table prefill failed, aborted"),
    TRANSLATION("vp.toast.err_prefill",     S5_LANG_ZH, "码控表预填失败，已中止"),
    TRANSLATION("vp.toast.need_enable",     S5_LANG_EN, "Enable Video Unlock first"),
    TRANSLATION("vp.toast.need_enable",     S5_LANG_ZH, "请先开启视频解锁总开关"),
    TRANSLATION("vp.toast.nroff_off",       S5_LANG_EN, "OFF: stock restored after reboot"),
    TRANSLATION("vp.toast.nroff_off",       S5_LANG_ZH, "已关闭：重启相机后恢复原厂"),
    TRANSLATION("vp.toast.nroff_on",        S5_LANG_EN, "ON: takes effect after reboot"),
    TRANSLATION("vp.toast.nroff_on",        S5_LANG_ZH, "已开启：重启相机后生效"),
    TRANSLATION("vp.toast.nroff_rec",       S5_LANG_EN, "Stop recording before changing"),
    TRANSLATION("vp.toast.nroff_rec",       S5_LANG_ZH, "录制中禁止修改，请先停止录制"),
    TRANSLATION("vp.toast.nroff_stage_err", S5_LANG_EN, "Stage failed, exit menu to save"),
    TRANSLATION("vp.toast.nroff_stage_err", S5_LANG_ZH, "配置暂存失败，请退出菜单保存"),
    TRANSLATION("vp.toast.og3k_48p",        S5_LANG_EN, "3K OpenGate 48p (NTSC) ON"),
    TRANSLATION("vp.toast.og3k_48p",        S5_LANG_ZH, "已开启 3K OpenGate 48p (NTSC)"),
    TRANSLATION("vp.toast.og3k_60p50p",     S5_LANG_EN, "3K OpenGate 60p/50p ON"),
    TRANSLATION("vp.toast.og3k_60p50p",     S5_LANG_ZH, "已开启 3K OpenGate 60p/50p"),
    TRANSLATION("vp.toast.og3k_all",        S5_LANG_EN, "3K OpenGate 48/50/60p ON"),
    TRANSLATION("vp.toast.og3k_all",        S5_LANG_ZH, "已开启 3K OpenGate 48/50/60p"),
    TRANSLATION("vp.toast.og3k_anchor",     S5_LANG_EN, "3K OpenGate anchor check failed"),
    TRANSLATION("vp.toast.og3k_anchor",     S5_LANG_ZH, "3K OpenGate 锚点校验失败"),
    TRANSLATION("vp.toast.og3k_off",        S5_LANG_EN, "3K OpenGate OFF (Stock)"),
    TRANSLATION("vp.toast.og3k_off",        S5_LANG_ZH, "已关闭 3K OpenGate (恢复原厂)"),
    TRANSLATION("vp.toast.on_200m",         S5_LANG_EN, "Video Unlock ON (200M Stock)"),
    TRANSLATION("vp.toast.on_200m",         S5_LANG_ZH, "已开启视频解锁 (200M原厂)"),
    TRANSLATION("vp.toast.on_250m",         S5_LANG_EN, "Video Unlock ON (250M Stable)"),
    TRANSLATION("vp.toast.on_250m",         S5_LANG_ZH, "已开启视频解锁 (250M稳态)"),
    TRANSLATION("vp.toast.on_265m",         S5_LANG_EN, "Video Unlock ON (265M Max)"),
    TRANSLATION("vp.toast.on_265m",         S5_LANG_ZH, "已开启视频解锁 (265M满血)"),
    TRANSLATION("vp.toast.rec_br",          S5_LANG_EN, "Stop recording before changing bitrate"),
    TRANSLATION("vp.toast.rec_br",          S5_LANG_ZH, "录制中禁止切码率，请先停止"),
    TRANSLATION("vp.toast.rec_cfg",         S5_LANG_EN, "Stop recording before changing settings"),
    TRANSLATION("vp.toast.rec_cfg",         S5_LANG_ZH, "录制中禁止修改设置，请先停止"),
    TRANSLATION("vp.toast.rec_refresh",     S5_LANG_EN, "Stop recording before refreshing"),
    TRANSLATION("vp.toast.rec_refresh",     S5_LANG_ZH, "录制中禁止刷新，请先停止录制"),
    TRANSLATION("vp.toast.rec_toggle",      S5_LANG_EN, "Stop recording before toggling unlock"),
    TRANSLATION("vp.toast.rec_toggle",      S5_LANG_ZH, "录制中禁止切换解锁，请先停止"),
    TRANSLATION("vp.toast.refreshed",       S5_LANG_EN, "Refreshed: menu & bitrate synced"),
    TRANSLATION("vp.toast.refreshed",       S5_LANG_ZH, "刷新成功: 实时菜单与码率已同步"),
    TRANSLATION("vp.toast.restored",        S5_LANG_EN, "Restored stock video modes & bitrate"),
    TRANSLATION("vp.toast.restored",        S5_LANG_ZH, "已恢复原厂视频规格与码率"),
    TRANSLATION("vp.toast.switch_mov",      S5_LANG_EN, "Active (switch to MOV to see modes)"),
    TRANSLATION("vp.toast.switch_mov",      S5_LANG_ZH, "已生效(切至MOV即可见解锁规格)"),
};

/* Verified MC801 V2.90 03_program.bin hook sites (all clear of S5_PROTECTED_RANGES) */
#define VA_VP_REC_LIMIT              0x06826102u
#define VA_VP_QID_ALLOW              0x0646287Eu
#define VA_VP_MENU_COPY_BL           0x06693104u
#define VA_VP_RCP_PROF               0x065AF25Cu
#define VA_VP_RCP_RC12               0x065A6742u
#define VA_VP_REC_BPS                0x0656DDAAu

/* Verified MC801 V2.90 stock Thumb helper addresses (odd |1 for Thumb interworking)
 * Disassembled directly from stock 03_program.bin @ 0x0646287E..0x064629B0:
 *   Guard 1 (0x06462892..0x064628AC): desc[+0x24]==1 && 0x066B6BAA(rec_dial) && *(u8*)0x08CC1C08==7
 *   Guard 2 (0x064628AE..0x064628D0): 0x066B3B78(q16) && !0x0666CBFC() && 0x066B6BAA(rec_dial) && *(u8*)0x08CC1C08==7
 *   Guard 3 (0x064628D2..0x064628DF): 0x0668642E() (APS-C/Ex-Tele crop lock) && 0x066B709C(q16) (res_cls 10/11: 5.4K/5.9K/6K)
 *   Guard 4 (0x064628E0..0x06462908): 0x066B6A10() (*(u8*)0x08CC0DCC==1) -> blocks {0x0D,0x0F,0x2B,0x6B,0x6C,0x800D,0x800F}
 *   Guard 5 (0x0646290A..0x06462942): 0x066B6CFC(rec_dial) (Live Cropping) -> allows only {7,8,0x8007} or {0x8008,0x802C,0x8086}&0x066B7108
 *   Guard 6 (0x06462944..0x06462960): 0x066B26E6() (VFR/S&Q) -> blocks 0x066BD98C(q16) (0xF9..0xFD) & (0x0668642E() && desc[+0x08]==4)
 *   HDMI RAW (0x06462962..0x06462968): *(u8*)0x08CC59E6==1 -> strictly HDMI RAW whitelist only */
#define VP_FN_QID_SUPPORTS_CROP      0x0645DCE1u /* 0x0645DCE0|1 */
#define VP_FN_QID_DESC               0x066B2849u /* 0x066B2848|1: returns 40B QID row in 0x08AA45E0 */
#define VP_FN_GUARD_MODE_A           0x066B6BABu /* 0x066B6BAA|1: mode-7 / 10-bit / hi-res exclusion check */
#define VP_FN_IS_HIRES_QID           0x066B3B79u /* 0x066B3B78|1: desc[+8] in {5, 6, 8} (4K/C4K/4K-A) */
#define VP_FN_HAS_HIGH_CAP           0x0666CBFDu /* 0x0666CBFC|1: *(u8*)0x08AB18AB != 0 */
#define VP_FN_IS_CROP_LOCKED         0x0668642Fu /* 0x0668642E|1: APS-C lens / Ex-Tele crop active */
#define VP_FN_IS_5K_6K_QID           0x066B709Du /* 0x066B709C|1: desc[+8] in {10, 11} (5.4K/5.9K/6K) */
#define VP_FN_IS_SPECIAL_MODE        0x066B6A11u /* 0x066B6A10|1: *(u8*)0x08CC0DCC == 1 */
#define VP_FN_IS_LIVE_CROP           0x066B6CFDu /* 0x066B6CFC|1: Live Cropping / strict QID mode */
#define VP_FN_LIVE_CROP_SUB          0x066B7109u /* 0x066B7108|1: Live Cropping sub-mode check on 0x08CC4B48 */
#define VP_FN_IS_VFR_SQ              0x066B26E7u /* 0x066B26E6|1: VFR / S&Q mode active */
#define VP_FN_IS_VFR_BANNED_QID      0x066BD98Du /* 0x066BD98C|1: q16 in 0x00F9..0x00FD */

/* Verified MC801 V2.90 DRAM state addresses */
#define VP_ADDR_REC_DIAL_MODE        0x08CC1820u /* 0x08CC0DA0 + 0xA80 */
#define VP_ADDR_GUARD_MODE7          0x08CC1C08u /* 0x08CC0DA0 + 0xE68 */
#define VP_ADDR_LIVE_CROP_TYPE       0x08CC4B48u /* u8: Live Cropping mode byte */
#define VP_ADDR_CROP_MODE_0646       0x08CC5485u /* u8: 1=APS-C/PIXEL-PIXEL crop menu view */
#define VP_ADDR_HDMI_RAW_EN          0x08CC59E6u /* u8: 1=HDMI RAW output active */
#define VP_ADDR_SYS_FREQ_PAL         0x08CC59ECu /* u8: 1=PAL 50Hz, 0=NTSC 59.94Hz */
#define VP_ADDR_REC_MAX_SEC_STATE    0x08CC2048u /* u32: 0x707 (29m59s) -> 0x57E3F (99h59m59s) */
#define VP_ADDR_OSD_MOVIE_REC        0x0B3939D8u /* u8: [反汇编][实机] 1=actively recording movie (0x0B392E90+0xB48) */
#define VP_ADDR_LIVE_UI_MENU         0x08A6836Cu
#define VP_ADDR_DRAM_NTSC_MOV_TPL    0x08A68B6Cu
#define VP_ADDR_DRAM_PAL_MOV_TPL     0x08A68C84u

/* Exact disassembly-verified capacity of 0x08A6836C..0x08A68653 (next stock table starts @ 0x08A68654!) */
#define VP_MENU_BUF_MAX_ENTRIES      92u
#define VP_NTSC_STOCK_CNT            34u
#define VP_PAL_STOCK_CNT             22u

#define VP_ENC_MODE_FIRST            0x1056u
#define VP_ENC_MODE_COUNT            4u   /* 0x1056..0x1059 (5.9K only; 5.4K OG 0x1054/0x1055 excluded) */
#define VP_BOOST_LEVELS              2u   /* idx 1=250M, idx 2=265M */
#define VP_IMMUTABLE_SLOTS           (VP_ENC_MODE_COUNT * VP_BOOST_LEVELS) /* 8 permanent slots */

/* Core-owned persistent RAM @ 0x07201000..0x07201FFF (upper 4 KiB of S5_APP_STATE_ADDR 0x07200000..
 * 0x07201FFF; S5HeapPersistRec uses only +0x0000..+0x0013). Zeroed at DevKit build, outside plugin
 * arenas and managed heap, NEVER zeroed by s5_plugin_unload() or s5_heap_free_owner(). Guarantees
 * any pointer returned by rcp_prof()/rcp_rc12() (e.g. consumer 0x06547C56 -> [r5,#0x48] @ 0x06547C8C)
 * remains forever valid & non-zero even if v_patch.s5p is hot-unloaded or hot-reloaded mid-use! */
#define VP_PERSIST_TBL_VA            0x07201000u
#define VP_PERSIST_TBL_MAGIC         0x54505653u /* "SVPT" */
#define VP_PERSIST_TBL_VERSION       2u
#define VP_PERSIST_CFG_SIG           ((250u << 16u) | 265u)

/* Binary-verified HEVCRateCtrl secondary VBV2 refill rate (struct_74C[+0x654]) */
#define VP_S74C_VBV2_STOCK           182400u
#define VP_S74C_VBV2_MAX_SAFE        300000u
#define VP_S74C_VBV2_KIB_PER_MBPS    977u

#define VP_BR_200M                   0
#define VP_BR_250M                   1
#define VP_BR_265M                   2
#define VP_BR_COUNT                  3u

#define VP_LIVE_SKIP                 0u
#define VP_LIVE_NTSC                 1u
#define VP_LIVE_PAL                  2u

#define VP_INIT_OK                   0u
#define VP_INIT_ERR_ANCHOR           1u
#define VP_INIT_ERR_PREFILL          2u
#define VP_INIT_ERR_HOOK             3u

typedef struct {
    uint32_t addr;
    uint16_t expected;
} VpAnchor16;

typedef struct {
    uint32_t addr;
    uint32_t unlock_val;
    uint32_t stock_val;
    uint8_t  is_alli; /* 1 = gated by s_alli_en, 0 = extra MOV mode (always on when s_enabled) */
} VpFmtPatch32;

/* 11 core MC801 V2.90 03_program.bin signature anchors (0x068261B6 stays stock 0x4628) */
static const VpAnchor16 k_core_anchors[] = {
    { 0x066B493Au, 0x2801u },
    { 0x066B493Eu, 0xB2E0u },
    { 0x066B4952u, 0x486Bu },
    { 0x066B4956u, 0xBD10u },
    { 0x06F15E8Cu, 0x00CEu },
    { 0x06F15E98u, 0xFFFFu },
    { 0x07089604u, 0x00CEu },
    { 0x07089634u, 0xFFFFu },
    { 0x068261B4u, 0x460Du },
    { 0x068261B6u, 0x4628u },
    { 0x068261B8u, 0xE8BDu },
};

/* 13 aligned uint32_t MOV format jump-table entries @ 0x067E6DD8 + (qid-2)*4 (0x03FA -> 0x03FC)
 * Zero-hook atomic data patch (0x067E6DA4 remains untouched stock!).
 * (6K/5.4K/5.9K 0x00ED/EF/F0/F1/F3/F4 and 0x008B/8C are already 0x03FC in stock firmware.) */
static const VpFmtPatch32 k_fmt_tbl[] = {
    { 0x067E7010u, 0x000003FCu, 0x000003FAu, 1u }, /* 0x0090 C4K  29.97p 400M ALL-I */
    { 0x067E7030u, 0x000003FCu, 0x000003FAu, 1u }, /* 0x0098 C4K  23.98p 400M ALL-I */
    { 0x067E705Cu, 0x000003FCu, 0x000003FAu, 1u }, /* 0x00A3 4K   29.97p 400M ALL-I */
    { 0x067E7074u, 0x000003FCu, 0x000003FAu, 1u }, /* 0x00A9 4K   23.98p 400M ALL-I */
    { 0x067E70A4u, 0x000003FCu, 0x000003FAu, 1u }, /* 0x00B5 4K-A 29.97p 400M ALL-I */
    { 0x067E70B0u, 0x000003FCu, 0x000003FAu, 1u }, /* 0x00B8 4K-A 23.98p 400M ALL-I */
    { 0x067E70C0u, 0x000003FCu, 0x000003FAu, 1u }, /* 0x00BC FHD  59.94p 200M ALL-I */
    { 0x067E70F8u, 0x000003FCu, 0x000003FAu, 1u }, /* 0x00CA FHD  29.97p 200M ALL-I */
    { 0x067E7110u, 0x000003FCu, 0x000003FAu, 1u }, /* 0x00D0 FHD  23.98p 200M ALL-I */
    { 0x067E7088u, 0x000003FCu, 0x000003FAu, 0u }, /* 0x00AE 4K-A 59.94p 200M */
    { 0x067E708Cu, 0x000003FCu, 0x000003FAu, 0u }, /* 0x00AF 4K-A 50.00p 200M PAL */
    { 0x067E70A0u, 0x000003FCu, 0x000003FAu, 0u }, /* 0x00B4 4K-A 29.97p 150M 10-bit */
    { 0x067E70ACu, 0x000003FCu, 0x000003FAu, 0u }, /* 0x00B7 4K-A 23.98p 150M 10-bit */
};

static const uint32_t VP_S74C_VBV2_ADDR[VP_ENC_MODE_COUNT] = {
    0x069C1E5Cu, /* 0x1056: 5.9K 29.97p          (w[0]=83 MiB) */
    0x069C25A8u, /* 0x1057: 5.9K 25.00p          (w[0]=89 MiB) */
    0x069C2CF4u, /* 0x1058: 5.9K 24.00p          (w[0]=91 MiB redline -> always stock 182400) */
    0x069C3440u, /* 0x1059: 5.9K 23.98p          (w[0]=91 MiB redline -> always stock 182400) */
};

static const uint32_t VP_BITRATE_MBPS[VP_BR_COUNT] = { 200u, 250u, 265u };
static const char *const VP_BR_LABELS[VP_BR_COUNT] = {
    "vp.br.200m",
    "vp.br.250m",
    "vp.br.265m",
};
static const char *const VP_ON_TOASTS[VP_BR_COUNT] = {
    "vp.toast.on_200m",
    "vp.toast.on_250m",
    "vp.toast.on_265m",
};

static const uint16_t VP_QIDS_OG_NTSC[]    = { 0x00EDu };          /* 6K OG 23.98p (stock 200M; 5.4K OG 0x00F0/0x00EF excluded: #55) */
static const uint16_t VP_QIDS_59K_NTSC[]   = { 0x00F4u, 0x00F1u }; /* 5.9K 29.97p + 5.9K 23.98p (stock 200M) */
static const uint16_t VP_QIDS_59K_PAL[]    = { 0x00F3u };          /* 5.9K 25.00p (up to 210M) */
static const uint16_t VP_QIDS_ALLI_NTSC[]  = {
    0x0090u, 0x0098u, /* C4K  29.97p / 23.98p 400M ALL-I */
    0x00A3u, 0x00A9u, /* 4K   29.97p / 23.98p 400M ALL-I */
    0x00B5u, 0x00B8u, /* 4K-A 29.97p / 23.98p 400M ALL-I */
    0x00BCu, 0x00CAu, 0x00D0u, /* FHD 59.94p / 29.97p / 23.98p 200M ALL-I */
};
static const uint16_t VP_QIDS_EXTRA_NTSC[] = { 0x008Bu, 0x00AEu, 0x00B4u, 0x00B7u };
static const uint16_t VP_QIDS_EXTRA_PAL[]  = { 0x008Cu, 0x00AFu };

#define VP_ARR_LEN(a) ((uint32_t)(sizeof(a) / sizeof((a)[0])))

typedef const uint32_t *(*vp_qid_desc_fn)(uint32_t base_qid);
typedef int             (*vp_qid_supports_crop_fn)(uint32_t qid);
typedef int             (*vp_u8_pred_fn)(uint8_t arg);
typedef int             (*vp_u16_pred_fn)(uint16_t arg);
typedef int             (*vp_void_pred_fn)(void);
typedef uint32_t        (*orig_rec_limit_fn)(void);
typedef int             (*orig_qid_allow_fn)(uint32_t qid);
typedef void            (*orig_menu_copy_fn)(uint16_t *dst, const uint16_t *src);
typedef const uint32_t *(*orig_rcp_prof_fn)(uint32_t enc_mode);
typedef const uint32_t *(*orig_rcp_rc12_fn)(uint32_t enc_mode);
typedef uint32_t        (*orig_rec_bps_fn)(uint32_t rec_mode);

/* Dedicated 64B-isolated spinlock and callback-quiescence counter (zero false sharing) */
static volatile uint32_t s_vp_lock     __attribute__((aligned(64))) = 0u;
static volatile uint32_t s_active_cbs  __attribute__((aligned(64))) = 0u;

/* Permanent write-once immutable tables residing in Core-owned persistent RAM @ VP_PERSIST_TBL_VA
 * (0x07201000..0x0720163F, 1,600 B). Prefilled ONCE on first cold boot and NEVER mutated or zeroed
 * on hot-unload / hot-reload / dram_sleep — eliminates post-return dangling pointers in 0x06547C56..C8C. */
typedef struct __attribute__((aligned(64))) {
    uint32_t magic;                            /* +0x000: VP_PERSIST_TBL_MAGIC ("SVPT") */
    uint32_t version;                          /* +0x004: VP_PERSIST_TBL_VERSION */
    uint32_t cfg_sig;                          /* +0x008: VP_PERSIST_CFG_SIG */
    uint32_t crc32;                            /* +0x00C: IEEE CRC32 over prof_ready..rc12_tbl */
    uint8_t  prof_ready[VP_IMMUTABLE_SLOTS];   /* +0x010..+0x017 ( 8 B) */
    uint8_t  rc12_ready[VP_IMMUTABLE_SLOTS];   /* +0x018..+0x01F ( 8 B) */
    uint32_t reserved[8];                      /* +0x020..+0x03F (32 B -> exact 64 B header) */
    uint32_t prof_tbl[VP_IMMUTABLE_SLOTS][32]; /* +0x040..+0x43F (1,024 B, 64B-aligned) */
    uint32_t rc12_tbl[VP_IMMUTABLE_SLOTS][16]; /* +0x440..+0x63F (  512 B, 64B-aligned) */
} VpPersistTables;

_Static_assert(offsetof(VpPersistTables, prof_tbl) == 64u, "VpPersistTables prof_tbl must be 64B-aligned");
_Static_assert(sizeof(VpPersistTables) <= 0x1000u, "VpPersistTables must fit inside 0x07201000..0x07201FFF");

static const S5CoreApi *s_api              = 0;
static int32_t          s_enabled          = 1;
static int32_t          s_br_idx           = VP_BR_200M; /* Conservative stock 200M default */
static int32_t          s_og_en            = 1;
static int32_t          s_alli_en          = 1;

/* Optional merged video NR/sharpening switch (shared nroff_core table).
 * Boot-time only; default OFF. It is independent of the video unlock state. */
static int32_t          s_nroff_enabled    = 0;
static uint8_t          s_nroff_applied    = 0u;
static int32_t          s_nroff_ready      = 0; /* on_config_ready completed */
static NrofCoreCtx      s_nroff_core;
static S5KvHandle       s_nroff_kv         = S5_KV_INVALID_HANDLE;

/* Active bitrate tier latched strictly outside recording (invariant during recording!) */
static volatile uint32_t s_latched_br_idx  = VP_BR_200M;

static volatile uint8_t s_deinited         = 0u;
static volatile uint8_t s_committed        = 0u; /* Set ONLY after ALL anchors + prefill + 6/6 hooks succeed */
static uint8_t          s_anchors_ok       = 0u;
static uint8_t          s_core_valid       = 0u;
static uint8_t          s_init_err         = VP_INIT_OK;
static uint8_t          s_fmt_applied      = 0u;
static uint8_t          s_hooks_ok         = 0u;
static uint8_t          s_live_kind        = VP_LIVE_SKIP;
static uint8_t          s_live_entries     = 0u;
static volatile uint8_t s_rec_max_upgraded = 0u;

static S5HookId         s_hk_limit         = S5_HOOK_INVALID_ID;
static S5HookId         s_hk_allow         = S5_HOOK_INVALID_ID;
static S5HookId         s_hk_menu          = S5_HOOK_INVALID_ID;
static S5HookId         s_hk_prof          = S5_HOOK_INVALID_ID;
static S5HookId         s_hk_rc12          = S5_HOOK_INVALID_ID;
static S5HookId         s_hk_bps           = S5_HOOK_INVALID_ID;

static orig_rec_limit_fn s_next_limit      = 0;
static orig_qid_allow_fn s_next_allow      = 0;
static orig_menu_copy_fn s_next_menu       = 0;
static orig_rcp_prof_fn  s_next_prof       = 0;
static orig_rcp_rc12_fn  s_next_rc12       = 0;
static orig_rec_bps_fn   s_next_bps        = 0;

static inline uint8_t vp_rd8(uint32_t va) {
    return *(const volatile uint8_t *)(uintptr_t)va;
}

/* Bounded ARMv7 LDREX/STREX spinlock (guaranteed Rd != Rt && Rd != Rn via earlyclobber) */
static __attribute__((noinline)) int vp_spin_lock(volatile uint32_t *lock, uint32_t max_tries) {
    for (uint32_t tries = 0u; tries < max_tries; ++tries) {
        uint32_t cur, st;
        uint32_t one = 1u;
        __asm__ volatile(
            "ldrex %0, [%3]\n\t"
            "cmp   %0, #0\n\t"
            "bne   1f\n\t"
            "strex %1, %2, [%3]\n\t"
            "b     2f\n\t"
            "1:\n\t"
            "clrex\n\t"
            "mov   %1, #1\n\t"
            "2:\n\t"
            : "=&r"(cur), "=&r"(st)
            : "r"(one), "r"(lock)
            : "cc", "memory"
        );
        if (cur == 0u && st == 0u) {
            __asm__ volatile("dmb ish" ::: "memory");
            return 1;
        }
    }
    return 0;
}

static inline void vp_spin_unlock(volatile uint32_t *lock) {
    __asm__ volatile("dmb ish" ::: "memory");
    *lock = 0u;
    __asm__ volatile("dsb ish" ::: "memory");
}

static inline void vp_cb_enter(void) {
    (void)s5_atomic_fetch_add_u32(&s_active_cbs, 1u);
    s5_dmb_sy();
}

static inline void vp_cb_leave(void) {
    s5_dmb_sy();
    (void)s5_atomic_fetch_add_u32(&s_active_cbs, 0xFFFFFFFFu);
}

static int vp_is_recording(void) {
    return (vp_rd8(VP_ADDR_OSD_MOVIE_REC) != 0u) ? 1 : 0;
}

static int vp_is_active(void) {
    return (!s_deinited && s_committed && s_core_valid && s_enabled) ? 1 : 0;
}

static void vp_update_latched_br(void) {
    if (vp_is_recording())
        return;
    uint32_t eff = (vp_is_active() && s_br_idx >= 0 && s_br_idx < (int32_t)VP_BR_COUNT)
                   ? (uint32_t)s_br_idx : (uint32_t)VP_BR_200M;
    s_latched_br_idx = eff;
    s5_dmb_sy();
}

static uint32_t vp_eff_br_idx(void) {
    if (s_deinited || !s_committed || !s_core_valid)
        return (uint32_t)VP_BR_200M;
    if (vp_is_recording()) {
        uint32_t l = s_latched_br_idx;
        return (l < VP_BR_COUNT) ? l : (uint32_t)VP_BR_200M;
    }
    if (!s_enabled)
        return (uint32_t)VP_BR_200M;
    int32_t idx = s_br_idx;
    if (idx < 0 || idx >= (int32_t)VP_BR_COUNT)
        return (uint32_t)VP_BR_200M;
    return (uint32_t)idx;
}

static uint32_t vp_scale_from_200m(uint32_t val, uint32_t eff_mbps) {
    uint32_t q = val / 200u;
    uint32_t r = val % 200u;
    return q * eff_mbps + (r * eff_mbps) / 200u;
}

static uint32_t vp_enc_mode_max_mbps(uint32_t enc_mode) {
    switch (enc_mode) {
    case 0x1056u:
        return 265u; /* stock w[0] = 83 MiB -> 88.90 MiB @ 265M (< 91 MiB redline) */
    case 0x1057u:
        return 210u; /* stock w[0] = 89 MiB -> 88.60 MiB @ 210M (< 91 MiB redline) */
    case 0x1058u:
    case 0x1059u:
        return 200u; /* stock w[0] = 91 MiB ALREADY AT REDLINE -> 100% stock passthrough */
    default:
        return 200u;
    }
}

static uint32_t vp_clamp_enc_mbps(uint32_t enc_mode, uint32_t target_mbps) {
    uint32_t cap = vp_enc_mode_max_mbps(enc_mode);
    return (target_mbps > cap) ? cap : target_mbps;
}

static uint32_t vp_rec_mode_max_mbps(uint32_t rec_mode) {
    if (rec_mode == 0x02ACu) {
        uint32_t is_pal = (vp_rd8(VP_ADDR_SYS_FREQ_PAL) == 1u) ? 1u : 0u;
        return is_pal ? 210u : 265u;
    }
    return 200u;
}

static int vp_list_has_u16(const uint16_t *arr, uint32_t n, uint16_t v) {
    for (uint32_t i = 0u; i < n; ++i)
        if (arr[i] == v) return 1;
    return 0;
}

static int vp_og3k_48_is_unlocked(void);

static int vp_is_qid_unlocked(uint16_t base_qid, int is_pal) {
    if (!vp_is_active())
        return 0;
    if (is_pal) {
        if (vp_list_has_u16(VP_QIDS_59K_PAL, VP_ARR_LEN(VP_QIDS_59K_PAL), base_qid))
            return 1;
        if (vp_list_has_u16(VP_QIDS_EXTRA_PAL, VP_ARR_LEN(VP_QIDS_EXTRA_PAL), base_qid))
            return 1;
    } else {
        if (s_og_en && vp_list_has_u16(VP_QIDS_OG_NTSC, VP_ARR_LEN(VP_QIDS_OG_NTSC), base_qid))
            return 1;
        if (vp_og3k_48_is_unlocked() && base_qid == 0x009Du)
            return 1;
        if (vp_list_has_u16(VP_QIDS_59K_NTSC, VP_ARR_LEN(VP_QIDS_59K_NTSC), base_qid))
            return 1;
        if (s_alli_en && vp_list_has_u16(VP_QIDS_ALLI_NTSC, VP_ARR_LEN(VP_QIDS_ALLI_NTSC), base_qid))
            return 1;
        if (vp_list_has_u16(VP_QIDS_EXTRA_NTSC, VP_ARR_LEN(VP_QIDS_EXTRA_NTSC), base_qid))
            return 1;
    }
    return 0;
}

static int vp_is_boosted_enc_mode(uint32_t enc_mode) {
    return (enc_mode >= VP_ENC_MODE_FIRST &&
            enc_mode < VP_ENC_MODE_FIRST + VP_ENC_MODE_COUNT) ? 1 : 0;
}

static int vp_is_boosted_rec_mode(uint32_t rec_mode) {
    return (rec_mode >= 0x02ACu && rec_mode <= 0x02AEu) ? 1 : 0;
}

/* ========================= Stock Hardware/Mode Safety Guards (0x0646287E..0x06462968) ========================= */

/* Faithfully enforces ALL 6 pre-whitelist stock hardware/mode guards in 03_program @ 0x06462892..0x06462960
 * plus the HDMI RAW whitelist gate @ 0x06462962 by invoking the exact stock helper routines.
 * Returns 1 ONLY when stock control flow would reach the normal NTSC/PAL whitelist lookup. */
static int vp_passes_stock_hw_guards(uint32_t qid) {
    uint16_t q16 = (uint16_t)qid;
    const uint32_t *desc = ((vp_qid_desc_fn)(uintptr_t)VP_FN_QID_DESC)(qid & 0x7FFFu);
    if (!desc)
        return 0;

    uint8_t rec_dial = vp_rd8(VP_ADDR_REC_DIAL_MODE);

    /* Guard 1 (0x06462892..0x064628AC): 10-bit mode (desc[+0x24]==1) excluded in mode-7 */
    if (desc[9] == 1u) {
        if (((vp_u8_pred_fn)(uintptr_t)VP_FN_GUARD_MODE_A)(rec_dial) != 0 &&
            vp_rd8(VP_ADDR_GUARD_MODE7) == 7u)
            return 0;
    }

    /* Guard 2 (0x064628AE..0x064628D0): 4K/C4K/4K-A (res_cls 5/6/8) without cap excluded in mode-7 */
    if (((vp_u16_pred_fn)(uintptr_t)VP_FN_IS_HIRES_QID)(q16) != 0 &&
        ((vp_void_pred_fn)(uintptr_t)VP_FN_HAS_HIGH_CAP)() == 0 &&
        ((vp_u8_pred_fn)(uintptr_t)VP_FN_GUARD_MODE_A)(rec_dial) != 0 &&
        vp_rd8(VP_ADDR_GUARD_MODE7) == 7u)
        return 0;

    /* Guard 3 (0x064628D2..0x064628DF): APS-C / Ex-Tele crop lock blocks full-frame 5.4K/5.9K/6K */
    if (((vp_void_pred_fn)(uintptr_t)VP_FN_IS_CROP_LOCKED)() != 0 &&
        ((vp_u16_pred_fn)(uintptr_t)VP_FN_IS_5K_6K_QID)(q16) != 0)
        return 0;

    /* Guard 4 (0x064628E0..0x06462908): Special mode (0x08CC0DCC==1) blocks restricted QIDs */
    if (((vp_void_pred_fn)(uintptr_t)VP_FN_IS_SPECIAL_MODE)() != 0) {
        if (qid == 0x0Du || qid == 0x0Fu || qid == 0x2Bu || qid == 0x6Bu ||
            qid == 0x6Cu || qid == 0x800Du || qid == 0x800Fu)
            return 0;
    }

    /* Guard 5 (0x0646290A..0x06462942): Live Cropping strictly restricts QIDs to {7,8,0x8007} / {0x8008,0x802C,0x8086} */
    if (((vp_u8_pred_fn)(uintptr_t)VP_FN_IS_LIVE_CROP)(rec_dial) != 0) {
        if (qid == 0x0007u || qid == 0x0008u || qid == 0x8007u) {
            /* allowed */
        } else if (qid == 0x8008u || qid == 0x802Cu || qid == 0x8086u) {
            if (((vp_u8_pred_fn)(uintptr_t)VP_FN_LIVE_CROP_SUB)(vp_rd8(VP_ADDR_LIVE_CROP_TYPE)) == 0)
                return 0;
        } else {
            return 0;
        }
    }

    /* Guard 6 (0x06462944..0x06462960): VFR / S&Q blocks 0x00F9..0x00FD and (crop_locked && FHD res_cls==4) */
    if (((vp_void_pred_fn)(uintptr_t)VP_FN_IS_VFR_SQ)() != 0) {
        if (((vp_u16_pred_fn)(uintptr_t)VP_FN_IS_VFR_BANNED_QID)(q16) != 0)
            return 0;
        if (((vp_void_pred_fn)(uintptr_t)VP_FN_IS_CROP_LOCKED)() != 0 && desc[2] == 4u)
            return 0;
    }

    /* Post-guard HDMI RAW gate (0x06462962..0x06462968): HDMI RAW allows ONLY stock RAW whitelists */
    if (vp_rd8(VP_ADDR_HDMI_RAW_EN) == 1u)
        return 0;

    return 1;
}

/* ========================= Anchor Verification, Prefill & Data-Table Patches ========================= */

static int vp_write_u32_verified(uint32_t va, uint32_t val, int sync_icache) {
    volatile uint32_t *p = (volatile uint32_t *)(uintptr_t)va;
    *p = val;
    s5_dmb_sy();
    if (s_api && s_api->dcache_clean_inv)
        s_api->dcache_clean_inv(va, 4u);
    if (sync_icache && s_api && s_api->icache_sync_smp)
        s_api->icache_sync_smp(va & ~3u, 8u);
    return (*p == val) ? 1 : 0;
}

#include "vpatch_inc/vp_og3k.h"

static int vp_og3k_48_is_unlocked(void) {
    return ((s_og3k_active_mask & VP_OG3K_BIT_48) != 0u) ? 1 : 0;
}

static int vp_verify_core_anchors(void) {
    uint32_t n = VP_ARR_LEN(k_core_anchors);
    uint8_t ok = 0u;

    for (uint32_t i = 0u; i < n; ++i) {
        if (s5_mmio_rd16(k_core_anchors[i].addr) == k_core_anchors[i].expected)
            ok++;
    }
    s_anchors_ok = ok;

    /* Aggregate validation: ALL 11 core anchors + ALL 13 0x067E6DD8 format entries + ALL 6 VBV2 slots
     * MUST validate before ANY prefill, hook install, or RAM write occurs. */
    int fmt_valid = 1;
    uint32_t fmt_n = VP_ARR_LEN(k_fmt_tbl);
    for (uint32_t i = 0u; i < fmt_n; ++i) {
        uint32_t cur = s5_mmio_rd32(k_fmt_tbl[i].addr);
        if (cur != k_fmt_tbl[i].stock_val && cur != k_fmt_tbl[i].unlock_val) {
            fmt_valid = 0;
            break;
        }
    }

    int vbv_valid = 1;
    for (uint32_t i = 0u; i < VP_ENC_MODE_COUNT; ++i) {
        uint32_t cur = s5_mmio_rd32(VP_S74C_VBV2_ADDR[i]);
        if (cur < VP_S74C_VBV2_STOCK || cur > VP_S74C_VBV2_MAX_SAFE) {
            vbv_valid = 0;
            break;
        }
    }

    s_core_valid = (ok == (uint8_t)n && fmt_valid && vbv_valid) ? 1u : 0u;
    if (!s_core_valid)
        s_init_err = VP_INIT_ERR_ANCHOR;
    return (int)s_core_valid;
}

static uint32_t vp_persist_crc(const VpPersistTables *tbl) {
    const uint8_t *p = (const uint8_t *)&tbl->prof_ready[0];
    uint32_t len = (uint32_t)(sizeof(VpPersistTables) - offsetof(VpPersistTables, prof_ready));
    uint32_t crc = 0xFFFFFFFFu;
    for (uint32_t i = 0u; i < len; ++i) {
        crc ^= (uint32_t)p[i];
        for (uint32_t b = 0u; b < 8u; ++b)
            crc = (crc >> 1u) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

static int vp_persist_is_valid(const VpPersistTables *tbl) {
    if (tbl->magic != VP_PERSIST_TBL_MAGIC ||
        tbl->version != VP_PERSIST_TBL_VERSION ||
        tbl->cfg_sig != VP_PERSIST_CFG_SIG)
        return 0;
    for (uint32_t i = 0u; i < VP_IMMUTABLE_SLOTS; ++i) {
        if (tbl->prof_ready[i] != 1u || tbl->rc12_ready[i] != 1u)
            return 0;
    }
    return (vp_persist_crc(tbl) == tbl->crc32) ? 1 : 0;
}

/* Prefill ALL 12 immutable profile & rc12 slots ONCE into Core-owned persistent RAM (0x07201000)
 * during on_register() (before hooks install).
 *   - Eliminates lazy runtime population & lock-timeout tear across consecutive rcp_prof() calls
 *     in stock 0x06547C48 / 0x06547F5C (which uses call #2 w[18] as divisor).
 *   - Survives s5_plugin_unload() arena zeroing (s5_plugin_mgr.c:562) & hot-reload with ZERO bytes
 *     rewritten once valid, protecting post-return pointers held in stock 0x06547C56..0x06547C8C. */
static int vp_prefill_immutable_tables(void) {
    VpPersistTables *tbl = (VpPersistTables *)(uintptr_t)VP_PERSIST_TBL_VA;
    if (vp_persist_is_valid(tbl))
        return 1;

    /* Mark invalid while populating on cold boot so no partial table can ever be observed */
    tbl->magic = 0u;
    s5_dmb_sy();
    for (uint32_t i = 0u; i < VP_IMMUTABLE_SLOTS; ++i) {
        tbl->prof_ready[i] = 0u;
        tbl->rc12_ready[i] = 0u;
    }
    for (uint32_t i = 0u; i < 8u; ++i)
        tbl->reserved[i] = 0u;

    orig_rcp_prof_fn stock_prof_fn = (orig_rcp_prof_fn)(uintptr_t)(VA_VP_RCP_PROF | 1u);
    orig_rcp_rc12_fn stock_rc12_fn = (orig_rcp_rc12_fn)(uintptr_t)(VA_VP_RCP_RC12 | 1u);

    for (uint32_t m = 0u; m < VP_ENC_MODE_COUNT; ++m) {
        uint32_t enc_mode = VP_ENC_MODE_FIRST + m;
        const uint32_t *stock_p = stock_prof_fn(enc_mode);
        const uint32_t *stock_r = stock_rc12_fn(enc_mode);
        if (!stock_p || !stock_r)
            return 0;

        for (uint32_t lvl = 0u; lvl < VP_BOOST_LEVELS; ++lvl) {
            uint32_t slot = m * VP_BOOST_LEVELS + lvl;
            uint32_t eff_mbps = vp_clamp_enc_mbps(enc_mode, VP_BITRATE_MBPS[lvl + 1u]);
            uint32_t *out_p = tbl->prof_tbl[slot];
            uint32_t *out_r = tbl->rc12_tbl[slot];

            for (uint32_t i = 0u; i < 29u; ++i)
                out_p[i] = stock_p[i];
            for (uint32_t i = 29u; i < 32u; ++i)
                out_p[i] = 0u;

            if (eff_mbps > 200u) {
                /* Only boost modes strictly below 91 MiB DDR redline (0x1056..0x1057). */
                uint32_t eff_bps = eff_mbps * 1000000u;
                out_p[6]  = eff_bps;
                out_p[7]  = eff_bps;
                out_p[18] = eff_bps;
                out_p[17] = 0u;
                out_r[0]  = vp_scale_from_200m(stock_r[0], eff_mbps);
                out_r[1]  = vp_scale_from_200m(stock_r[1], eff_mbps);
                out_r[2]  = stock_r[2];
                out_r[3]  = 0u;
            } else {
                /* 0x1058/0x1059 (5.9K 24p/23.98p, stock w[0] == 91 MiB): keep 100% stock untouched! */
                out_r[0]  = stock_r[0];
                out_r[1]  = stock_r[1];
                out_r[2]  = stock_r[2];
                out_r[3]  = 0u;
            }
            for (uint32_t i = 4u; i < 16u; ++i)
                out_r[i] = 0u;

            tbl->prof_ready[slot] = 1u;
            tbl->rc12_ready[slot] = 1u;
        }
    }

    tbl->version = VP_PERSIST_TBL_VERSION;
    tbl->cfg_sig = VP_PERSIST_CFG_SIG;
    tbl->crc32   = vp_persist_crc(tbl);
    s5_dmb_sy();
    tbl->magic   = VP_PERSIST_TBL_MAGIC;
    s5_dmb_sy();
    if (s_api && s_api->dcache_clean)
        s_api->dcache_clean(VP_PERSIST_TBL_VA, (uint32_t)sizeof(VpPersistTables));
    s5_dmb_sy();
    return 1;
}

static void vp_sync_fmt_table(int force_stock) {
    if (!s_core_valid)
        return;
    if (force_stock < 2 && vp_is_recording())
        return;

    uint32_t n = VP_ARR_LEN(k_fmt_tbl);
    for (uint32_t i = 0u; i < n; ++i) {
        uint32_t cur = s5_mmio_rd32(k_fmt_tbl[i].addr);
        if (cur != k_fmt_tbl[i].stock_val && cur != k_fmt_tbl[i].unlock_val)
            return;
    }

    int active = (!force_stock && vp_is_active()) ? 1 : 0;
    uint8_t unlocked = 0u;
    uint32_t min_va = 0xFFFFFFFFu, max_va = 0u;
    for (uint32_t i = 0u; i < n; ++i) {
        int want_unlock = active && (!k_fmt_tbl[i].is_alli || s_alli_en);
        uint32_t target = want_unlock ? k_fmt_tbl[i].unlock_val : k_fmt_tbl[i].stock_val;
        uint32_t cur = s5_mmio_rd32(k_fmt_tbl[i].addr);
        if (cur == target) {
            if (want_unlock)
                unlocked++;
        } else if (vp_write_u32_verified(k_fmt_tbl[i].addr, target, 0)) {
            if (k_fmt_tbl[i].addr < min_va) min_va = k_fmt_tbl[i].addr;
            if (k_fmt_tbl[i].addr > max_va) max_va = k_fmt_tbl[i].addr;
            if (want_unlock)
                unlocked++;
        }
    }
    if (min_va <= max_va && s_api && s_api->icache_sync_smp)
        s_api->icache_sync_smp(min_va, (max_va - min_va) + 4u);
    s_fmt_applied = unlocked;
}

/* force_teardown=1 allows unconditional stock restore on dram_sleep/hot-unload. */
static uint32_t vp_sync_s74c_vbv2_one(uint32_t enc_mode, uint32_t eff_mbps, int boosted, int force_teardown) {
    if (!s_core_valid || !vp_is_boosted_enc_mode(enc_mode))
        return 0u;
    uint32_t va = VP_S74C_VBV2_ADDR[enc_mode - VP_ENC_MODE_FIRST];
    volatile uint32_t *p = (volatile uint32_t *)(uintptr_t)va;
    uint32_t cur = *p;
    if (!force_teardown && vp_is_recording())
        return cur;
    if (cur < VP_S74C_VBV2_STOCK || cur > VP_S74C_VBV2_MAX_SAFE)
        return cur;

    /* 91 MiB redline: whenever eff_mbps <= 200u (including 0x1058/0x1059 even under 250M/265M),
     * VBV2 MUST remain 100% stock 182400 (NEVER raised to 195400)! */
    uint32_t want = (boosted && eff_mbps > 200u)
                    ? (eff_mbps * VP_S74C_VBV2_KIB_PER_MBPS)
                    : VP_S74C_VBV2_STOCK;
    if (want < VP_S74C_VBV2_STOCK || want > VP_S74C_VBV2_MAX_SAFE)
        want = VP_S74C_VBV2_STOCK;
    if (cur == want)
        return cur;

    if (vp_spin_lock(&s_vp_lock, 4096u)) {
        cur = *p;
        if ((force_teardown || !vp_is_recording()) &&
            cur >= VP_S74C_VBV2_STOCK && cur <= VP_S74C_VBV2_MAX_SAFE && cur != want) {
            *p = want;
            __asm__ volatile("dmb ish" ::: "memory");
            if (s_api && s_api->dcache_clean_inv)
                s_api->dcache_clean_inv(va, 4u);
            cur = want;
        }
        vp_spin_unlock(&s_vp_lock);
    }
    return cur;
}

/* force_stock: 0 = sync to active tier, 1 = restore stock (standby), 2 = unconditional teardown restore */
static void vp_sync_s74c_vbv2_all(int force_stock) {
    if (!s_core_valid)
        return;
    int force_teardown = (force_stock >= 2) ? 1 : 0;
    if (!force_teardown && vp_is_recording())
        return;
    uint32_t b_idx = force_stock ? (uint32_t)VP_BR_200M : vp_eff_br_idx();
    int boosted = (b_idx != (uint32_t)VP_BR_200M) ? 1 : 0;
    uint32_t mbps = VP_BITRATE_MBPS[b_idx];
    for (uint32_t i = 0u; i < VP_ENC_MODE_COUNT; ++i) {
        uint32_t mode = VP_ENC_MODE_FIRST + i;
        uint32_t eff = boosted ? vp_clamp_enc_mbps(mode, mbps) : 200u;
        (void)vp_sync_s74c_vbv2_one(mode, eff, boosted, force_teardown);
    }
}

/* ========================= Menu Append & Instant Live UI Table Sync ========================= */

static uint16_t vp_entry_vis(uint16_t qid, int vis_evaluated, int crop_en, int can_crop) {
    if (!vis_evaluated)
        return 0x0101u;
    if (!vp_passes_stock_hw_guards(qid))
        return 0x0102u;
    int is_hi = ((qid & 0x8000u) != 0u) ? 1 : 0;
    if (crop_en && can_crop)
        return is_hi ? 0x0104u : 0x0102u;
    return is_hi ? 0x0102u : 0x0104u;
}

static void vp_menu_append_qid_pair(uint16_t *buf, uint32_t *io_count, uint16_t qid,
                                    int vis_evaluated, int crop_en) {
    uint32_t cnt = *io_count;
    int exists_lo = 0, exists_hi = 0;

    for (uint32_t i = 0u; i < cnt; ++i) {
        uint16_t cur = buf[i * 4u];
        if (cur == qid) exists_lo = 1;
        if (cur == (uint16_t)(qid | 0x8000u)) exists_hi = 1;
    }

    int can_crop = ((vp_qid_supports_crop_fn)(uintptr_t)VP_FN_QID_SUPPORTS_CROP)(qid);

    /* Reserve both entries of a crop-capable pair atomically so a pair is never truncated */
    uint32_t need = (exists_lo ? 0u : 1u) + ((can_crop && !exists_hi) ? 1u : 0u);
    if (need == 0u || cnt + need > VP_MENU_BUF_MAX_ENTRIES)
        return;

    if (!exists_lo) {
        uint16_t *e = &buf[cnt * 4u];
        e[0] = qid;
        e[1] = vp_entry_vis(qid, vis_evaluated, crop_en, can_crop);
        e[2] = 0u;
        e[3] = 0u;
        cnt++;
    }

    if (can_crop && !exists_hi) {
        uint16_t q_hi = (uint16_t)(qid | 0x8000u);
        uint16_t *e = &buf[cnt * 4u];
        e[0] = q_hi;
        e[1] = vp_entry_vis(q_hi, vis_evaluated, crop_en, can_crop);
        e[2] = 0u;
        e[3] = 0u;
        cnt++;
    }
    *io_count = cnt;
}

static void vp_menu_append_group(uint16_t *buf, uint32_t *io_count,
                                 const uint16_t *qids, uint32_t n,
                                 int vis_evaluated, int crop_en) {
    for (uint32_t i = 0u; i < n; ++i)
        vp_menu_append_qid_pair(buf, io_count, qids[i], vis_evaluated, crop_en);
}

static void vp_menu_append_all(uint16_t *buf, uint32_t *io_count, int is_pal,
                               int vis_evaluated, int crop_en) {
    if (!is_pal) {
        if (s_og_en)
            vp_menu_append_group(buf, io_count, VP_QIDS_OG_NTSC, VP_ARR_LEN(VP_QIDS_OG_NTSC),
                                 vis_evaluated, crop_en);
        if (vp_og3k_48_is_unlocked())
            vp_menu_append_group(buf, io_count, VP_QIDS_OG3K_48_NTSC, VP_ARR_LEN(VP_QIDS_OG3K_48_NTSC),
                                 vis_evaluated, crop_en);
        vp_menu_append_group(buf, io_count, VP_QIDS_59K_NTSC, VP_ARR_LEN(VP_QIDS_59K_NTSC),
                             vis_evaluated, crop_en);
        if (s_alli_en)
            vp_menu_append_group(buf, io_count, VP_QIDS_ALLI_NTSC, VP_ARR_LEN(VP_QIDS_ALLI_NTSC),
                                 vis_evaluated, crop_en);
        vp_menu_append_group(buf, io_count, VP_QIDS_EXTRA_NTSC, VP_ARR_LEN(VP_QIDS_EXTRA_NTSC),
                             vis_evaluated, crop_en);
    } else {
        vp_menu_append_group(buf, io_count, VP_QIDS_59K_PAL, VP_ARR_LEN(VP_QIDS_59K_PAL),
                             vis_evaluated, crop_en);
        vp_menu_append_group(buf, io_count, VP_QIDS_EXTRA_PAL, VP_ARR_LEN(VP_QIDS_EXTRA_PAL),
                             vis_evaluated, crop_en);
    }
}

/* Verifies whether live 0x08A6836C currently holds exact stock NTSC MOV (34) or PAL MOV (22) prefix.
 * Returns VP_LIVE_SKIP if MP4, AVCHD, uninitialized, or unrecognized — zero risk of MP4 corruption! */
static uint8_t vp_detect_live_menu_kind(void) {
    const volatile uint16_t *live = (const volatile uint16_t *)(uintptr_t)VP_ADDR_LIVE_UI_MENU;
    const volatile uint16_t *ntsc = (const volatile uint16_t *)(uintptr_t)VP_ADDR_DRAM_NTSC_MOV_TPL;
    const volatile uint16_t *pal  = (const volatile uint16_t *)(uintptr_t)VP_ADDR_DRAM_PAL_MOV_TPL;

    if (live[0] == 0x0092u && live[28u * 4u] == 0x00CEu && live[33u * 4u] == 0x80D2u &&
        ntsc[0] == 0x0092u && ntsc[28u * 4u] == 0x00CEu && ntsc[33u * 4u] == 0x80D2u) {
        int match = 1;
        for (uint32_t i = 0u; i < VP_NTSC_STOCK_CNT; ++i) {
            if (live[i * 4u] != ntsc[i * 4u]) {
                match = 0;
                break;
            }
        }
        if (match)
            return VP_LIVE_NTSC;
    }

    if (live[0] == 0x0093u && live[21u * 4u] == 0x80CFu &&
        pal[0] == 0x0093u && pal[21u * 4u] == 0x80CFu) {
        int match = 1;
        for (uint32_t i = 0u; i < VP_PAL_STOCK_CNT; ++i) {
            if (live[i * 4u] != pal[i * 4u]) {
                match = 0;
                break;
            }
        }
        if (match)
            return VP_LIVE_PAL;
    }

    return VP_LIVE_SKIP;
}

static void vp_sync_live_menu(int force_stock) {
    if (!s_core_valid)
        return;
    if (force_stock < 2 && vp_is_recording())
        return;

    uint8_t kind = vp_detect_live_menu_kind();
    s_live_kind = kind;
    if (kind == VP_LIVE_SKIP) {
        s_live_entries = 0u;
        return;
    }

    if (!vp_spin_lock(&s_vp_lock, 4096u))
        return;

    /* Re-verify prefix under lock */
    kind = vp_detect_live_menu_kind();
    if (kind == VP_LIVE_SKIP) {
        vp_spin_unlock(&s_vp_lock);
        s_live_kind = VP_LIVE_SKIP;
        s_live_entries = 0u;
        return;
    }

    uint16_t *live = (uint16_t *)(uintptr_t)VP_ADDR_LIVE_UI_MENU;
    uint32_t stock_cnt = (kind == VP_LIVE_NTSC) ? VP_NTSC_STOCK_CNT : VP_PAL_STOCK_CNT;
    int is_pal = (kind == VP_LIVE_PAL) ? 1 : 0;

    /* Find existing length before our update so removed tail slots are cleanly zeroed */
    uint32_t old_cnt = stock_cnt;
    while (old_cnt < VP_MENU_BUF_MAX_ENTRIES && live[old_cnt * 4u] != 0xFFFFu)
        old_cnt++;

    uint32_t cnt = stock_cnt;
    int active = (!force_stock && vp_is_active()) ? 1 : 0;
    if (active) {
        /* Guard against writing NTSC entries into a PAL table or vice versa */
        int sys_pal = (vp_rd8(VP_ADDR_SYS_FREQ_PAL) == 1u) ? 1 : 0;
        if (sys_pal == is_pal) {
            int vis_eval = ((live[1] & 0xFFu) != 0x01u) ? 1 : 0;
            int crop_en  = (vp_rd8(VP_ADDR_CROP_MODE_0646) == 1u) ? 1 : 0;
            vp_menu_append_all(live, &cnt, is_pal, vis_eval, crop_en);
        }
    }

    /* Write 0xFFFF terminator at [cnt] and zero any shrunk tail slots strictly within 92-entry cap */
    uint16_t *end = &live[cnt * 4u];
    end[0] = 0xFFFFu; end[1] = 0u; end[2] = 0u; end[3] = 0u;
    for (uint32_t i = cnt + 1u; i <= old_cnt && i <= VP_MENU_BUF_MAX_ENTRIES; ++i) {
        uint16_t *z = &live[i * 4u];
        z[0] = 0u; z[1] = 0u; z[2] = 0u; z[3] = 0u;
    }

    s5_dmb_sy();
    if (s_api && s_api->dcache_clean_inv)
        s_api->dcache_clean_inv(VP_ADDR_LIVE_UI_MENU, (VP_MENU_BUF_MAX_ENTRIES + 1u) * 8u);

    vp_spin_unlock(&s_vp_lock);
    s_live_kind = kind;
    s_live_entries = (uint8_t)cnt;
}

static void vp_restore_rec_max_sec(void) {
    if (!s_rec_max_upgraded)
        return;
    volatile uint32_t *max_sec = (volatile uint32_t *)(uintptr_t)VP_ADDR_REC_MAX_SEC_STATE;
    if (*max_sec == 0x00057E3Fu)
        *max_sec = 0x707u;
    s_rec_max_upgraded = 0u;
    s5_dmb_sy();
}

static void vp_sync_all_ram_state(int force_stock) {
    vp_sync_fmt_table(force_stock);
    vp_sync_s74c_vbv2_all(force_stock);
    vp_og3k_sync_state(force_stock);
    vp_sync_live_menu(force_stock);
    if (force_stock || !vp_is_active())
        vp_restore_rec_max_sec();
}

/* ========================= Unified Diagnostic Readback Log (A:\S5_DK.LOG) ========================= */

static void vp_write_log(void) {
    S5_API_LOG_BLOCK(s_api, {
        char line[160];
        uint32_t pos = 0u;
        line[0] = '\0';

        s5_str_append(line, &pos, sizeof(line), "[v_patch] VPAT anc=");
        s5_str_append_u32(line, &pos, sizeof(line), s_anchors_ok);
        s5_str_append(line, &pos, sizeof(line), "/11 hk=");
        s5_str_append_u32(line, &pos, sizeof(line), s_hooks_ok);
        s5_str_append(line, &pos, sizeof(line), "/6 fmt=");
        s5_str_append_u32(line, &pos, sizeof(line), s_fmt_applied);
        s5_str_append(line, &pos, sizeof(line), "/13");
        if (s_init_err == VP_INIT_ERR_ANCHOR)
            s5_str_append(line, &pos, sizeof(line), " err=ANCHOR");
        else if (s_init_err == VP_INIT_ERR_PREFILL)
            s5_str_append(line, &pos, sizeof(line), " err=PREFILL");
        else if (s_init_err == VP_INIT_ERR_HOOK)
            s5_str_append(line, &pos, sizeof(line), " err=HOOK");
        s5_str_append(line, &pos, sizeof(line), "\n");
        s_api->log_str(line);

        pos = 0u;
        line[0] = '\0';
        s5_str_append(line, &pos, sizeof(line), "[v_patch] live=");
        s5_str_append(line, &pos, sizeof(line),
                      (s_live_kind == VP_LIVE_NTSC) ? "NTSC" :
                      (s_live_kind == VP_LIVE_PAL)  ? "PAL"  : "SKIP");
        s5_str_append(line, &pos, sizeof(line), "(");
        s5_str_append_u32(line, &pos, sizeof(line), s_live_entries);
        s5_str_append(line, &pos, sizeof(line), ") br=");
        s5_str_append_u32(line, &pos, sizeof(line), VP_BITRATE_MBPS[vp_eff_br_idx()]);
        s5_str_append(line, &pos, sizeof(line), "M vbv2=");
        s5_str_append_u32(line, &pos, sizeof(line), s5_mmio_rd32(VP_S74C_VBV2_ADDR[0]));
        s5_str_append(line, &pos, sizeof(line), " fmtA9=");
        s5_str_append_hex16(line, &pos, sizeof(line), (uint16_t)s5_mmio_rd32(0x067E7074u));
        s5_str_append(line, &pos, sizeof(line), " og=");
        s5_str_append_u32(line, &pos, sizeof(line), s_og_en ? 1u : 0u);
        s5_str_append(line, &pos, sizeof(line), " ai=");
        s5_str_append_u32(line, &pos, sizeof(line), s_alli_en ? 1u : 0u);
        s5_str_append(line, &pos, sizeof(line), " 3k=");
        s5_str_append_u32(line, &pos, sizeof(line), (uint32_t)s_og3k_mode);
        s5_str_append(line, &pos, sizeof(line), "/");
        s5_str_append_u32(line, &pos, sizeof(line), s_og3k_detours_on);
        s5_str_append(line, &pos, sizeof(line), " pb3=");
        s5_str_append_u32(line, &pos, sizeof(line), s_og3k_pb3_applied);
        s5_str_append(line, &pos, sizeof(line), "\n");
        s_api->log_str(line);

        S5_API_LOG_FLUSH(s_api);
    });
}

/* ========================= 6 Chained Dynamic Hook Callbacks ========================= */

static uint32_t vp_hook_rec_limit(void) {
    vp_cb_enter();
    orig_rec_limit_fn next_fn = s_next_limit;
    uint32_t stock_lim = next_fn ? next_fn() : 0u;
    uint32_t out = stock_lim;
    if (vp_is_active()) {
        volatile uint32_t *max_sec = (volatile uint32_t *)(uintptr_t)VP_ADDR_REC_MAX_SEC_STATE;
        if (*max_sec == 0x707u) {
            *max_sec = 0x00057E3Fu;
            s_rec_max_upgraded = 1u;
            s5_dmb_sy();
        }
        out = 0u;
    }
    vp_cb_leave();
    return out;
}

static int vp_hook_qid_allow(uint32_t qid) {
    vp_cb_enter();
    orig_qid_allow_fn next_fn = s_next_allow;
    int ok = next_fn ? next_fn(qid) : 0;
    if (ok == 0 && vp_is_active()) {
        uint16_t base_qid = (uint16_t)(qid & 0x7FFFu);
        int is_pal = (vp_rd8(VP_ADDR_SYS_FREQ_PAL) == 1u) ? 1 : 0;
        if (vp_is_qid_unlocked(base_qid, is_pal) &&
            vp_passes_stock_hw_guards(qid)) {
            if ((qid & 0x8000u) == 0u ||
                ((vp_qid_supports_crop_fn)(uintptr_t)VP_FN_QID_SUPPORTS_CROP)(base_qid)) {
                ok = 1;
            }
        }
    }
    vp_cb_leave();
    return ok;
}

static void vp_hook_menu_copy(uint16_t *dst, const uint16_t *src) {
    vp_cb_enter();
    orig_menu_copy_fn next_fn = s_next_menu;
    if (next_fn)
        next_fn(dst, src);
    if (dst && vp_is_active()) {
        uint32_t src_va = (uint32_t)(uintptr_t)src;
        int is_pal = -1;
        if (src_va == VP_ADDR_DRAM_NTSC_MOV_TPL)     is_pal = 0;
        else if (src_va == VP_ADDR_DRAM_PAL_MOV_TPL) is_pal = 1;

        if (is_pal >= 0) {
            /* Sync 3K Open Gate BEFORE building menu so s_og3k_active_mask matches new NTSC/PAL freq! */
            vp_og3k_sync_state(0);

            if (vp_spin_lock(&s_vp_lock, 4096u)) {
                uint32_t cnt = 0u;
                while (cnt < VP_MENU_BUF_MAX_ENTRIES && dst[cnt * 4u] != 0xFFFFu)
                    cnt++;

                vp_menu_append_all(dst, &cnt, is_pal, 0, 0);

                uint16_t *end = &dst[cnt * 4u];
                end[0] = 0xFFFFu; end[1] = 0x0000u; end[2] = 0x0000u; end[3] = 0x0000u;
                s5_dmb_sy();
                if (s_api && s_api->dcache_clean_inv)
                    s_api->dcache_clean_inv((uint32_t)(uintptr_t)dst, (cnt + 1u) * 8u);

                if ((uint32_t)(uintptr_t)dst == VP_ADDR_LIVE_UI_MENU) {
                    s_live_kind = is_pal ? VP_LIVE_PAL : VP_LIVE_NTSC;
                    s_live_entries = (uint8_t)cnt;
                }
                vp_spin_unlock(&s_vp_lock);
            }

            /* Strictly outside s_vp_lock (zero nested locking; no-op while recording) */
            vp_sync_s74c_vbv2_all(0);
        }
    }
    vp_cb_leave();
}

static const uint32_t *vp_hook_rcp_prof(uint32_t enc_mode) {
    vp_cb_enter();
    orig_rcp_prof_fn next_fn = s_next_prof;
    const uint32_t *stock = next_fn ? next_fn(enc_mode) : 0;
    const uint32_t *res = stock;
    if (stock && vp_is_boosted_enc_mode(enc_mode)) {
        uint32_t b_idx = vp_eff_br_idx();
        uint32_t eff_mbps = (b_idx != (uint32_t)VP_BR_200M)
                            ? vp_clamp_enc_mbps(enc_mode, VP_BITRATE_MBPS[b_idx])
                            : 200u;
        int boosted = 0;

        /* Lock-free O(1) lookup into Core-owned persistent write-once tables @ VP_PERSIST_TBL_VA;
         * 100% stock passthrough for <= 200M (default 200M tier AND 0x1058/0x1059 91 MiB redline!). */
        if (b_idx != (uint32_t)VP_BR_200M && eff_mbps > 200u) {
            uint32_t slot = (enc_mode - VP_ENC_MODE_FIRST) * VP_BOOST_LEVELS + (b_idx - 1u);
            const VpPersistTables *pt = (const VpPersistTables *)(uintptr_t)VP_PERSIST_TBL_VA;
            if (pt->magic == VP_PERSIST_TBL_MAGIC && pt->prof_ready[slot]) {
                __asm__ volatile("dmb ish" ::: "memory");
                res = pt->prof_tbl[slot];
                boosted = 1;
            }
        }

        /* Never modify VBV2 while recording; keeps 0x1058/0x1059 at stock 182400 */
        (void)vp_sync_s74c_vbv2_one(enc_mode, eff_mbps, boosted, 0);
    }
    vp_cb_leave();
    return res;
}

static const uint32_t *vp_hook_rcp_rc12(uint32_t enc_mode) {
    vp_cb_enter();
    orig_rcp_rc12_fn next_fn = s_next_rc12;
    const uint32_t *stock = next_fn ? next_fn(enc_mode) : 0;
    const uint32_t *res = stock;
    if (stock && vp_is_boosted_enc_mode(enc_mode)) {
        uint32_t b_idx = vp_eff_br_idx();
        uint32_t eff_mbps = (b_idx != (uint32_t)VP_BR_200M)
                            ? vp_clamp_enc_mbps(enc_mode, VP_BITRATE_MBPS[b_idx])
                            : 200u;
        int boosted = 0;

        if (b_idx != (uint32_t)VP_BR_200M && eff_mbps > 200u) {
            uint32_t slot = (enc_mode - VP_ENC_MODE_FIRST) * VP_BOOST_LEVELS + (b_idx - 1u);
            const VpPersistTables *pt = (const VpPersistTables *)(uintptr_t)VP_PERSIST_TBL_VA;
            if (pt->magic == VP_PERSIST_TBL_MAGIC && pt->rc12_ready[slot]) {
                __asm__ volatile("dmb ish" ::: "memory");
                res = pt->rc12_tbl[slot];
                boosted = 1;
            }
        }

        (void)vp_sync_s74c_vbv2_one(enc_mode, eff_mbps, boosted, 0);
    }
    vp_cb_leave();
    return res;
}

static uint32_t vp_hook_rec_bps(uint32_t rec_mode) {
    vp_cb_enter();
    orig_rec_bps_fn next_fn = s_next_bps;
    uint32_t stock_bps = next_fn ? next_fn(rec_mode) : 0u;
    uint32_t out = stock_bps;
    uint32_t b_idx = vp_eff_br_idx();
    if (b_idx != (uint32_t)VP_BR_200M && vp_is_boosted_rec_mode(rec_mode)) {
        uint32_t cap = vp_rec_mode_max_mbps(rec_mode);
        uint32_t mbps = VP_BITRATE_MBPS[b_idx];
        uint32_t eff = (mbps > cap) ? cap : mbps;
        if (eff > 200u)
            out = eff * 1000000u;
    }
    vp_cb_leave();
    return out;
}

/* ========================= Pure-RAM Lifecycle Teardown (Zero SD I/O!) ========================= */

static void vp_unhook_id(S5HookId *id) {
    if (s_api && *id != S5_HOOK_INVALID_ID) {
        (void)s_api->hook_remove(*id);
        *id = S5_HOOK_INVALID_ID;
    }
}

static void vp_nroff_restore(s5_deinit_reason_t reason) __attribute__((noinline));

static void vp_on_deinit_reason(s5_deinit_reason_t reason, int remove_hooks) {
    /* 1. Stop new work immediately */
    s_committed      = 0u;
    s_deinited       = 1u;
    s_nroff_ready    = 0;
    s_latched_br_idx = (uint32_t)VP_BR_200M;
    s5_dmb_sy();

    /* 2. Disarm 3K Open Gate detours + heal timer + LV hook & detach base hooks FIRST.
     *    On Core-driven S5_DEINIT_UNLOAD, s5_plugin_mgr.c ALREADY removed all plugin-owned
     *    hooks BEFORE invoking on_deinit (remove_hooks == 0 -> clear local IDs only!).
     *    On partial init-failure rollback (vp_on_deinit) or POWER_OFF, remove_hooks == 1. */
    vp_og3k_teardown_detours(remove_hooks);
    if (remove_hooks) {
        vp_unhook_id(&s_hk_limit);
        vp_unhook_id(&s_hk_allow);
        vp_unhook_id(&s_hk_menu);
        vp_unhook_id(&s_hk_prof);
        vp_unhook_id(&s_hk_rc12);
        vp_unhook_id(&s_hk_bps);
    } else {
        s_hk_limit = S5_HOOK_INVALID_ID;
        s_hk_allow = S5_HOOK_INVALID_ID;
        s_hk_menu  = S5_HOOK_INVALID_ID;
        s_hk_prof  = S5_HOOK_INVALID_ID;
        s_hk_rc12  = S5_HOOK_INVALID_ID;
        s_hk_bps   = S5_HOOK_INVALID_ID;
    }
    s_hooks_ok = 0u;

    /* 3. Bounded quiescence drain of in-flight hook callbacks.
     *    On S5_DEINIT_UNLOAD, yield via api->yield_ms(2) so preempted lower-priority tasks exit
     *    before Core zeroes plugin code. On S5_DEINIT_POWER_OFF, never sleep (pure CPU yield). */
    if (reason == S5_DEINIT_UNLOAD) {
        for (uint32_t wait_ms = 0u; s_active_cbs != 0u && wait_ms < 2000u; wait_ms += 2u) {
            if (s_api && s_api->yield_ms)
                s_api->yield_ms(2u);
            else
                s5_cpu_yield();
            s5_dmb_sy();
        }
        /* Grace yield if any 3K Open Gate mid-function detour was active */
        if (s_og3k_ever_touched && s_api && s_api->yield_ms)
            s_api->yield_ms(10u);
    } else {
        for (uint32_t spin = 0u; s_active_cbs != 0u && spin < 65536u; ++spin) {
            s5_cpu_yield();
            s5_dmb_sy();
        }
    }

    /* 4. Restore touched firmware RAM state back to 100% stock ONLY when anchors & commit were valid.
     *    Re-sweep LV hook & heal timer after drain to prevent any late re-arm during POWER_OFF. */
    if (remove_hooks) {
        vp_unhook_id(&s_hk_lv);
        vp_og3k_update_heal_timer(0u);
    } else {
        s_hk_lv = S5_HOOK_INVALID_ID;
        s_og3k_heal_tmr = S5_SCHED_INVALID_HANDLE;
    }
    if (s_core_valid) {
        vp_og3k_sync_state(2);
    }
    if (s_core_valid && s_active_cbs == 0u) {
        vp_sync_s74c_vbv2_all(2);
        vp_sync_fmt_table(2);
        vp_sync_live_menu(2);
        vp_restore_rec_max_sec();
    }

    /* Merged nroff patch is independent of v_patch's own validity; restore it
     * only after callbacks are drained, and never while recording. */
    vp_nroff_restore(reason);

    /* 5. Clear trampoline pointers only once drained */
    if (s_active_cbs == 0u) {
        s_next_limit = 0;
        s_next_allow = 0;
        s_next_menu  = 0;
        s_next_prof  = 0;
        s_next_rc12  = 0;
        s_next_bps   = 0;
        s_next_lv    = 0;
    }
}

static void vp_on_deinit(void) {
    /* Partial init-failure rollback: hooks were NOT yet detached by Core, so remove them now! */
    vp_on_deinit_reason(S5_DEINIT_UNLOAD, 1);
}

/* ========================= Luminol Declarative UI Callbacks ========================= */

static const char *vp_init_err_toast(void) {
    if (s_init_err == VP_INIT_ERR_HOOK)
        return "vp.toast.err_hook";
    if (s_init_err == VP_INIT_ERR_PREFILL)
        return "vp.toast.err_prefill";
    return "vp.toast.err_anchor";
}

static int32_t vp_get_i32(void *ctx) {
    return *(int32_t *)ctx;
}

static void vp_set_enabled(void *ctx, int32_t v) {
    if (vp_is_recording()) {
        if (s_api && s_api->ui_is_open && s_api->ui_is_open()) {
            if (s_api->ui_toast)
                s_api->ui_toast("vp.toast.rec_toggle", 1800u);
            s_api->ui_invalidate();
        }
        return;
    }
    if (!s_core_valid) {
        if (s_api && s_api->ui_is_open && s_api->ui_is_open()) {
            if (s_api->ui_toast)
                s_api->ui_toast(vp_init_err_toast(), 1500u);
            s_api->ui_invalidate();
        }
        return;
    }
    int32_t nv = v ? 1 : 0;
    if (nv == *(int32_t *)ctx && s_api && s_api->ui_is_open && !s_api->ui_is_open())
        return;
    *(int32_t *)ctx = nv;
    vp_update_latched_br();
    vp_sync_all_ram_state(nv ? 0 : 1);
    if (s_api && s_api->ui_is_open && s_api->ui_is_open()) {
        if (v) {
            uint32_t idx = (s_br_idx >= 0 && s_br_idx < (int32_t)VP_BR_COUNT)
                           ? (uint32_t)s_br_idx : (uint32_t)VP_BR_200M;
            s_api->ui_toast(VP_ON_TOASTS[idx], 1500u);
        } else {
            s_api->ui_toast("vp.toast.restored", 1500u);
        }
        s_api->ui_invalidate();
    }
}

static void vp_set_bitrate(void *ctx, int32_t v) {
    if (vp_is_recording()) {
        if (s_api && s_api->ui_is_open && s_api->ui_is_open()) {
            if (s_api->ui_toast)
                s_api->ui_toast("vp.toast.rec_br", 1800u);
            s_api->ui_invalidate();
        }
        return;
    }
    if (!s_core_valid) {
        if (s_api && s_api->ui_is_open && s_api->ui_is_open()) {
            if (s_api->ui_toast)
                s_api->ui_toast(vp_init_err_toast(), 1500u);
            s_api->ui_invalidate();
        }
        return;
    }
    if (v < 0) v = 0;
    if (v >= (int32_t)VP_BR_COUNT) v = (int32_t)(VP_BR_COUNT - 1u);
    if (v == *(int32_t *)ctx && s_api && s_api->ui_is_open && !s_api->ui_is_open())
        return;
    *(int32_t *)ctx = v;
    vp_update_latched_br();
    vp_sync_s74c_vbv2_all(0);
    if (s_api && s_api->ui_is_open && s_api->ui_is_open())
        s_api->ui_invalidate();
}

static void vp_set_og_en(void *ctx, int32_t v) {
    if (vp_is_recording()) {
        if (s_api && s_api->ui_is_open && s_api->ui_is_open()) {
            if (s_api->ui_toast)
                s_api->ui_toast("vp.toast.rec_cfg", 1800u);
            s_api->ui_invalidate();
        }
        return;
    }
    if (!s_core_valid) {
        if (s_api && s_api->ui_is_open && s_api->ui_is_open()) {
            if (s_api->ui_toast)
                s_api->ui_toast(vp_init_err_toast(), 1500u);
            s_api->ui_invalidate();
        }
        return;
    }
    int32_t nv = v ? 1 : 0;
    if (nv == *(int32_t *)ctx && s_api && s_api->ui_is_open && !s_api->ui_is_open())
        return;
    *(int32_t *)ctx = nv;
    vp_sync_live_menu(0);
    if (s_api && s_api->ui_is_open && s_api->ui_is_open())
        s_api->ui_invalidate();
}

static void vp_set_alli_en(void *ctx, int32_t v) {
    if (vp_is_recording()) {
        if (s_api && s_api->ui_is_open && s_api->ui_is_open()) {
            if (s_api->ui_toast)
                s_api->ui_toast("vp.toast.rec_cfg", 1800u);
            s_api->ui_invalidate();
        }
        return;
    }
    if (!s_core_valid) {
        if (s_api && s_api->ui_is_open && s_api->ui_is_open()) {
            if (s_api->ui_toast)
                s_api->ui_toast(vp_init_err_toast(), 1500u);
            s_api->ui_invalidate();
        }
        return;
    }
    int32_t nv = v ? 1 : 0;
    if (nv == *(int32_t *)ctx && s_api && s_api->ui_is_open && !s_api->ui_is_open())
        return;
    *(int32_t *)ctx = nv;
    vp_sync_fmt_table(0);
    vp_sync_live_menu(0);
    if (s_api && s_api->ui_is_open && s_api->ui_is_open())
        s_api->ui_invalidate();
}

static void vp_set_og3k_mode(void *ctx, int32_t v) {
    if (vp_is_recording()) {
        if (s_api && s_api->ui_is_open && s_api->ui_is_open()) {
            if (s_api->ui_toast)
                s_api->ui_toast("vp.toast.rec_cfg", 1800u);
            s_api->ui_invalidate();
        }
        return;
    }
    if (!s_core_valid || !s_og3k_p3_anchors) {
        if (s_api && s_api->ui_is_open && s_api->ui_is_open()) {
            if (s_api->ui_toast)
                s_api->ui_toast(s_core_valid ? "vp.toast.og3k_anchor" : vp_init_err_toast(), 1500u);
            s_api->ui_invalidate();
        }
        return;
    }
    if (v < 0) v = 0;
    if (v >= (int32_t)VP_OG3K_COUNT) v = (int32_t)(VP_OG3K_COUNT - 1u);
    if (v == *(int32_t *)ctx && s_api && s_api->ui_is_open && !s_api->ui_is_open())
        return;
    *(int32_t *)ctx = v;
    vp_og3k_sync_state(0);
    vp_sync_live_menu(0);
    if (s_api && s_api->ui_is_open && s_api->ui_is_open()) {
        if (s_api->ui_toast) {
            if (v == VP_OG3K_OFF)
                s_api->ui_toast("vp.toast.og3k_off", 1500u);
            else if (v == VP_OG3K_48P)
                s_api->ui_toast("vp.toast.og3k_48p", 1500u);
            else if (v == VP_OG3K_60P50P)
                s_api->ui_toast("vp.toast.og3k_60p50p", 1500u);
            else
                s_api->ui_toast("vp.toast.og3k_all", 1500u);
        }
        s_api->ui_invalidate();
    }
}

static void vp_fmt_caps(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    uint32_t pos = 0u;
    if (!buf || cap < 8u) return;
    buf[0] = '\0';
    if (!vp_is_active()) {
        s5_str_append(buf, &pos, cap, S5_API_TR(s_api, "vp.caps.off"));
        return;
    }
    uint32_t b_idx = vp_eff_br_idx();
    if (b_idx == (uint32_t)VP_BR_200M) {
        s5_str_append(buf, &pos, cap, S5_API_TR(s_api, "vp.caps.stock"));
        return;
    }
    uint32_t m29 = vp_clamp_enc_mbps(0x1056u, VP_BITRATE_MBPS[b_idx]);
    uint32_t m25 = vp_clamp_enc_mbps(0x1057u, VP_BITRATE_MBPS[b_idx]);
    s5_str_append(buf, &pos, cap, "30p:");
    s5_str_append_u32(buf, &pos, cap, m29);
    s5_str_append(buf, &pos, cap, "M 25p:");
    s5_str_append_u32(buf, &pos, cap, m25);
    s5_str_append(buf, &pos, cap, S5_API_TR(s_api, "vp.caps.tail"));
}

static void vp_fmt_status(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    uint32_t pos = 0u;
    if (!buf || cap < 8u) return;
    buf[0] = '\0';
    if (s_init_err == VP_INIT_ERR_HOOK) {
        s5_str_append(buf, &pos, cap, S5_API_TR(s_api, "vp.st.hook_fail"));
        return;
    }
    if (s_init_err == VP_INIT_ERR_PREFILL) {
        s5_str_append(buf, &pos, cap, S5_API_TR(s_api, "vp.st.prefill_fail"));
        return;
    }
    if (!s_core_valid) {
        if (s_anchors_ok == (uint8_t)VP_ARR_LEN(k_core_anchors)) {
            s5_str_append(buf, &pos, cap, S5_API_TR(s_api, "vp.st.fmt_vbv_err"));
        } else {
            s5_str_append(buf, &pos, cap, S5_API_TR(s_api, "vp.st.anchor_err"));
            s5_str_append_u32(buf, &pos, cap, s_anchors_ok);
            s5_str_append(buf, &pos, cap, "/11");
        }
        return;
    }
    s5_str_append(buf, &pos, cap, S5_API_TR(s_api, "vp.st.anchor_pfx"));
    s5_str_append_u32(buf, &pos, cap, s_anchors_ok);
    s5_str_append(buf, &pos, cap, "/11 H");
    s5_str_append_u32(buf, &pos, cap, s_hooks_ok);
    s5_str_append(buf, &pos, cap, "/6 F");
    s5_str_append_u32(buf, &pos, cap, s_fmt_applied);
    s5_str_append(buf, &pos, cap, " V");
    s5_str_append_u32(buf, &pos, cap, s5_mmio_rd32(VP_S74C_VBV2_ADDR[0]));
    if (s_og3k_mode != VP_OG3K_OFF) {
        s5_str_append(buf, &pos, cap, " 3K:");
        s5_str_append_u32(buf, &pos, cap, s_og3k_detours_on);
        if (s_og3k_pb3_applied > 0u)
            s5_str_append(buf, &pos, cap, "P");
    }
}

static void vp_act_refresh(void *ctx) {
    (void)ctx;
    if (vp_is_recording()) {
        if (s_api && s_api->ui_toast)
            s_api->ui_toast("vp.toast.rec_refresh", 1800u);
        return;
    }
    if (!s_core_valid) {
        vp_write_log();
        if (s_api && s_api->ui_toast)
            s_api->ui_toast(vp_init_err_toast(), 1500u);
        return;
    }
    if (!s_enabled) {
        if (s_api && s_api->ui_toast)
            s_api->ui_toast("vp.toast.need_enable", 1500u);
        return;
    }
    vp_update_latched_br();
    vp_sync_all_ram_state(0);
    vp_write_log();
    if (s_api) {
        if (s_live_kind != VP_LIVE_SKIP)
            s_api->ui_toast("vp.toast.refreshed", 1500u);
        else
            s_api->ui_toast("vp.toast.switch_mov", 1500u);
        s_api->ui_invalidate();
    }
}

static void vp_preload_persisted_cfg(void) {
    if (!s_api || !s_api->kv_open_self || !s_api->kv_get_i32)
        return;
    S5KvHandle h = s_api->kv_open_self();
    s_nroff_kv = h;
    if (h == S5_KV_INVALID_HANDLE)
        return;
    int32_t v = 0;
    if (s_api->kv_get_i32(h, "_ui.1", &v) == S5_KV_OK)
        s_enabled = v ? 1 : 0;
    if (s_api->kv_get_i32(h, "_ui.2", &v) == S5_KV_OK) {
        if (v < 0) v = 0;
        if (v >= (int32_t)VP_BR_COUNT) v = (int32_t)(VP_BR_COUNT - 1u);
        s_br_idx = v;
    }
    if (s_api->kv_get_i32(h, "_ui.3", &v) == S5_KV_OK)
        s_og_en = v ? 1 : 0;
    if (s_api->kv_get_i32(h, "_ui.4", &v) == S5_KV_OK)
        s_alli_en = v ? 1 : 0;
    if (s_api->kv_get_i32(h, "_ui.8", &v) == S5_KV_OK) {
        if (v < 0) v = 0;
        if (v >= (int32_t)VP_OG3K_COUNT) v = (int32_t)(VP_OG3K_COUNT - 1u);
        s_og3k_mode = v;
    }
}

/* ========================= Plugin Entrypoint ========================= */

static void vp_deferred_log_cb(void *ctx) {
    (void)ctx;
    if (!s_deinited)
        vp_write_log();
}

static S5CoreApi s_api_store;

/* ========================= Merged nroff (boot-time only) ========================= */

static int32_t vp_nroff_get_enabled(void *ctx) {
    (void)ctx;
    return s_nroff_enabled;
}

/* Stage the boot request into RAM KV immediately without synchronous SD I/O.
 * UI_FLAG_PERSIST alone only copies into KV when the menu closes; staging via
 * kv_set_i32() marks g_kv_state.dirty=1 so core_pre_power_off_flush() still
 * flushes it on normal power-off from inside the menu, without blocking uiTSK
 * on a 48 KiB SD write or flushing mid-loop during s5_ui_reset_defaults(). */
static int vp_nroff_persist_enabled(int32_t v) {
    if (!s_api || !s_api->kv_set_i32)
        return 0;
    if (s_nroff_kv == S5_KV_INVALID_HANDLE && s_api->kv_open_self)
        s_nroff_kv = s_api->kv_open_self();
    if (s_nroff_kv == S5_KV_INVALID_HANDLE)
        return 0;
    return (s_api->kv_set_i32(s_nroff_kv, "_ui.9", v) == S5_KV_OK) ? 1 : 0;
}

/* s5_ui_finalize_boot() replays every PERSIST item through set_val() before
 * on_config_ready(). Staging there is unnecessary during boot replay, so only
 * real user interaction (s_nroff_ready != 0) writes to KV. */
static void vp_nroff_set_enabled(void *ctx, int32_t v) {
    (void)ctx;
    int32_t nv = (v != 0) ? 1 : 0;
    if (s_nroff_ready && vp_is_recording()) {
        if (s_api && s_api->ui_is_open && s_api->ui_is_open() && s_api->ui_toast)
            s_api->ui_toast("vp.toast.nroff_rec", 1800u);
        return;
    }
    if (nv == s_nroff_enabled)
        return;
    s_nroff_enabled = nv;
    int staged = 1;
    if (s_nroff_ready)
        staged = vp_nroff_persist_enabled(nv);
    if (s_api && s_api->ui_is_open && s_api->ui_is_open()) {
        s_api->ui_invalidate();
        if (s_api->ui_toast) {
            if (!staged)
                s_api->ui_toast("vp.toast.nroff_stage_err", 1800u);
            else if (nv)
                s_api->ui_toast("vp.toast.nroff_on", 1800u);
            else
                s_api->ui_toast("vp.toast.nroff_off", 1800u);
        }
    }
}

static void vp_nroff_fmt_status(void *ctx, char *buf, uint32_t max_len) {
    (void)ctx;
    uint32_t pos = 0u;
    if (!buf || max_len < 4u)
        return;
    buf[0] = '\0';
    uint32_t rc = s_nroff_core.rc;
    if (rc == NROF_CORE_RC_MODEL_BAD || rc == NROF_CORE_RC_ANCHOR_BAD) {
        s5_str_append(buf, &pos, max_len, S5_API_TR(s_api, "vp.nroff.fw_mismatch"));
    } else if (rc == NROF_CORE_RC_WRITE_FAIL) {
        s5_str_append(buf, &pos, max_len, S5_API_TR(s_api, "vp.nroff.write_fail"));
    } else if (s_nroff_applied) {
        if (s_nroff_enabled)
            s5_str_append(buf, &pos, max_len, S5_API_TR(s_api, "vp.nroff.active_boot"));
        else
            s5_str_append(buf, &pos, max_len, S5_API_TR(s_api, "vp.nroff.active_rest"));
    } else if (s_nroff_enabled) {
        s5_str_append(buf, &pos, max_len, S5_API_TR(s_api, "vp.nroff.pending"));
    } else {
        s5_str_append(buf, &pos, max_len, S5_API_TR(s_api, "vp.nroff.off"));
    }
}

static void vp_nroff_prepare_ctx(void) {
    if (!s_api)
        return;
    s_nroff_core.dcache_clean_inv = s_api->dcache_clean_inv;
    s_nroff_core.icache_sync_smp = s_api->icache_sync_smp;
    s_nroff_core.rc = NROF_CORE_RC_OK;
    s_nroff_core.bad_site = 0xFFFFFFFFu;
}

/* Fail-closed runtime gate for live code-page mutation (used by both
 * on_config_ready() for DevLink hot-reload / SD hot-insert and on_deinit(UNLOAD)).
 * Never rewrite the 6 video-pipeline sites while recording, in Live View, with
 * the Luminol panel overlay open, or when screen/UI state APIs are unavailable. */
static int vp_nroff_runtime_blocked(void) {
    if (!s_api)
        return 1;
    if (vp_is_recording())
        return 1;
    if (!s_api->is_live_shooting_view || s_api->is_live_shooting_view())
        return 1;
    if (!s_api->ui_is_open || s_api->ui_is_open())
        return 1;
    return 0;
}

static void vp_nroff_apply_or_restore(void) {
    if (!s_api || !s_api->dcache_clean_inv || !s_api->icache_sync_smp) {
        s_nroff_core.rc = NROF_CORE_RC_WRITE_FAIL;
        return;
    }
    vp_nroff_prepare_ctx();
    if (!nrof_core_model_ok()) {
        s_nroff_core.rc = NROF_CORE_RC_MODEL_BAD;
        return;
    }
    if (!nrof_core_check(&s_nroff_core))
        return;

    /* Reflect live RAM state even if a runtime gate blocks code mutation below
     * (e.g. DevLink hot-reload while Live View, Luminol panel, or recording is active). */
    s_nroff_applied = nrof_core_any_patched() ? 1u : 0u;
    if (vp_nroff_runtime_blocked())
        return;

    if (s_nroff_enabled) {
        if (nrof_core_all_are(1))
            s_nroff_applied = 1u;
        else if (nrof_core_apply(&s_nroff_core))
            s_nroff_applied = 1u;
        else {
            /* Best-effort rollback so this boot is not left half-patched. */
            (void)nrof_core_restore(&s_nroff_core);
            s_nroff_applied = nrof_core_any_patched() ? 1u : 0u;
        }
    } else {
        if (nrof_core_all_are(0))
            s_nroff_applied = 0u;
        else if (nrof_core_restore(&s_nroff_core))
            s_nroff_applied = 0u;
        else
            s_nroff_applied = nrof_core_any_patched() ? 1u : 0u;
    }
}

static void vp_nroff_restore(s5_deinit_reason_t reason) {
    if (!s_api)
        return;
    if (vp_is_recording())
        return;
    /* A DevLink hot-unload can run while Live View is active, including the
     * Luminol panel overlay (the firmware pipeline keeps running behind it).
     * Fail closed if screen/UI state APIs are missing; the next boot restores stock. */
    if (reason == S5_DEINIT_UNLOAD && vp_nroff_runtime_blocked())
        return;
    if (!s_api->dcache_clean_inv || !s_api->icache_sync_smp) {
        s_nroff_core.rc = NROF_CORE_RC_WRITE_FAIL;
        return;
    }
    vp_nroff_prepare_ctx();
    if (!nrof_core_model_ok() || !nrof_core_check(&s_nroff_core))
        return;
    if (!nrof_core_any_patched()) {
        s_nroff_applied = 0u;
        return;
    }
    if (nrof_core_restore(&s_nroff_core))
        s_nroff_applied = 0u;
    else
        s_nroff_applied = nrof_core_any_patched() ? 1u : 0u;
}

static void vp_on_config_ready(const S5PluginCtx *ctx) {
    (void)ctx;
    s_nroff_ready = 1;
    vp_nroff_apply_or_restore();
}

static int vp_on_register(const S5PluginCtx *ctx) {
    if (s5_plugin_bind_api(ctx, &s_api_store) != 0)
        return -1;
    const S5CoreApi *api = &s_api_store;
    s_api              = api;
    (void)S5_API_REG_TR(s_api, k_vp_tr);
    s_enabled          = 1;
    s_br_idx           = VP_BR_200M; /* Conservative stock 200M default */
    s_og_en            = 1;
    s_alli_en          = 1;
    s_nroff_enabled    = 0;
    s_nroff_applied    = 0u;
    s_nroff_ready      = 0;
    s_nroff_kv         = S5_KV_INVALID_HANDLE;
    s_nroff_core.dcache_clean_inv = 0;
    s_nroff_core.icache_sync_smp = 0;
    s_nroff_core.bad_site = 0xFFFFFFFFu;
    s_nroff_core.rc = NROF_CORE_RC_OK;
    s_og3k_mode        = VP_OG3K_OFF; /* Conservative opt-in default */
    s_latched_br_idx   = (uint32_t)VP_BR_200M;
    s_deinited         = 0u;
    s_committed        = 0u;
    s_anchors_ok       = 0u;
    s_core_valid       = 0u;
    s_init_err         = VP_INIT_OK;
    s_fmt_applied      = 0u;
    s_hooks_ok         = 0u;
    s_live_kind        = VP_LIVE_SKIP;
    s_live_entries     = 0u;
    s_rec_max_upgraded = 0u;
    s_vp_lock          = 0u;
    s_active_cbs       = 0u;
    s_hk_limit         = S5_HOOK_INVALID_ID;
    s_hk_allow         = S5_HOOK_INVALID_ID;
    s_hk_menu          = S5_HOOK_INVALID_ID;
    s_hk_prof          = S5_HOOK_INVALID_ID;
    s_hk_rc12          = S5_HOOK_INVALID_ID;
    s_hk_bps           = S5_HOOK_INVALID_ID;
    s_next_limit       = 0;
    s_next_allow       = 0;
    s_next_menu        = 0;
    s_next_prof        = 0;
    s_next_rc12        = 0;
    s_next_bps         = 0;

    /* Pre-load persisted KV settings before activating (compatible with "v_patch" KV namespace) */
    vp_preload_persisted_cfg();

    /* Verify 3K Open Gate anchors (non-fatal to core 6K/5.9K/ALL-I if mismatched) */
    vp_og3k_init();

    if (vp_verify_core_anchors()) {
        /* Prefill ALL 12 immutable profile & rc12 slots ONCE before installing hooks */
        if (!vp_prefill_immutable_tables()) {
            s_init_err = VP_INIT_ERR_PREFILL;
            s_core_valid = 0u;
            s5_dmb_sy();
        } else {
            /* Callbacks stay 100% inert (s_committed == 0) until all 6 hooks succeed atomically */
            if (api->hook_inline(VA_VP_REC_LIMIT, (void *)vp_hook_rec_limit, &s_hk_limit, (void **)&s_next_limit) == S5_HOOK_OK)
                s_hooks_ok++;
            if (api->hook_inline(VA_VP_QID_ALLOW, (void *)vp_hook_qid_allow, &s_hk_allow, (void **)&s_next_allow) == S5_HOOK_OK)
                s_hooks_ok++;
            if (api->hook_bl(VA_VP_MENU_COPY_BL,  (void *)vp_hook_menu_copy, &s_hk_menu,  (void **)&s_next_menu)  == S5_HOOK_OK)
                s_hooks_ok++;
            if (api->hook_inline(VA_VP_RCP_PROF,  (void *)vp_hook_rcp_prof,  &s_hk_prof,  (void **)&s_next_prof)  == S5_HOOK_OK)
                s_hooks_ok++;
            if (api->hook_inline(VA_VP_RCP_RC12,  (void *)vp_hook_rcp_rc12,  &s_hk_rc12,  (void **)&s_next_rc12)  == S5_HOOK_OK)
                s_hooks_ok++;
            if (api->hook_inline(VA_VP_REC_BPS,   (void *)vp_hook_rec_bps,   &s_hk_bps,   (void **)&s_next_bps)   == S5_HOOK_OK)
                s_hooks_ok++;

            if (s_hooks_ok == 6u) {
                s_committed = 1u;
                s5_dmb_sy();
                vp_update_latched_br();
                vp_sync_all_ram_state(s_enabled ? 0 : 1);
            } else {
                /* All-or-nothing rollback: clear s_core_valid BEFORE vp_on_deinit() so zero RAM
                 * writes occur and UI accurately reports hook failure instead of anchor mismatch! */
                s_init_err = VP_INIT_ERR_HOOK;
                s_core_valid = 0u;
                s5_dmb_sy();
                vp_on_deinit();
            }
        }
    }

    /* Defer normal-boot unified A:\S5_DK.LOG write onto s5_sched (PRIO_LOW) when Debug Log is ON */
    if (S5_API_LOG_ENABLED(api)) {
        if (s_init_err != VP_INIT_OK || !api->sched_post_deferred ||
            api->sched_post_deferred(0u, S5_SCHED_PRIO_LOW, vp_deferred_log_cb, 0) != 0) {
            vp_write_log();
        }
    }

    S5UiHandle l1 = api->ui_add_l1_tab("vp.tab", FOURCC_VPAT);
    if (l1 < 0) {
        vp_on_deinit();
        return -10;
    }

    static const S5UiItemSpec items[8] = {
        {
            .plugin_fourcc = FOURCC_VPAT, .item_id = 1u, .kind = S5_UI_TOGGLE,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "vp.item.enable",
            .ctx = &s_enabled, .get_val = vp_get_i32, .set_val = vp_set_enabled,
        },
        {
            .plugin_fourcc = FOURCC_VPAT, .item_id = 2u, .kind = S5_UI_ENUM,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "vp.item.br_cap",
            .enum_labels = VP_BR_LABELS, .enum_count = VP_BR_COUNT,
            .ctx = &s_br_idx, .get_val = vp_get_i32, .set_val = vp_set_bitrate,
        },
        {
            .plugin_fourcc = FOURCC_VPAT, .item_id = 3u, .kind = S5_UI_TOGGLE,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "vp.item.og6k",
            .ctx = &s_og_en, .get_val = vp_get_i32, .set_val = vp_set_og_en,
        },
        {
            .plugin_fourcc = FOURCC_VPAT, .item_id = 4u, .kind = S5_UI_TOGGLE,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "vp.item.alli",
            .ctx = &s_alli_en, .get_val = vp_get_i32, .set_val = vp_set_alli_en,
        },
        {
            .plugin_fourcc = FOURCC_VPAT, .item_id = 8u, .kind = S5_UI_ENUM,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "vp.item.og3k",
            .enum_labels = VP_OG3K_LABELS, .enum_count = VP_OG3K_COUNT,
            .ctx = &s_og3k_mode, .get_val = vp_get_i32, .set_val = vp_set_og3k_mode,
        },
        {
            .plugin_fourcc = FOURCC_VPAT, .item_id = 5u, .kind = S5_UI_INFO,
            .flags = S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "vp.item.caps",
            .format_val = vp_fmt_caps,
        },
        {
            .plugin_fourcc = FOURCC_VPAT, .item_id = 6u, .kind = S5_UI_INFO,
            .flags = S5_UI_FLAG_HIGHLIGHT_ON | S5_UI_FLAG_LIVE,
            .refresh_ms = 500u,
            .label = "vp.item.status",
            .format_val = vp_fmt_status,
        },
        {
            .plugin_fourcc = FOURCC_VPAT, .item_id = 7u, .kind = S5_UI_ACTION,
            .label = "vp.item.refresh",
            .on_action = vp_act_refresh,
        },
    };
    for (uint32_t i = 0u; i < 8u; ++i) {
        if (api->ui_register_item(l1, &items[i]) < 0) {
            vp_on_deinit();
            return -11;
        }
    }

    static const S5UiItemSpec nroff_items[2] = {
        {
            .plugin_fourcc = FOURCC_VPAT, .item_id = 9u, .kind = S5_UI_TOGGLE,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "vp.item.nroff",
            .get_val = vp_nroff_get_enabled, .set_val = vp_nroff_set_enabled,
        },
        {
            .plugin_fourcc = FOURCC_VPAT, .item_id = 10u, .kind = S5_UI_INFO,
            .flags = S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "vp.item.nroff_st",
            .format_val = vp_nroff_fmt_status,
        },
    };
    for (uint32_t i = 0u; i < 2u; ++i) {
        if (api->ui_register_item(l1, &nroff_items[i]) < 0) {
            vp_on_deinit();
            return -14 - (int)i;
        }
    }

    api->trace_push('V');
    S5_API_LOG(api, "[v_patch] unified video unlock + 3K OpenGate (48/50/60p) + 5.9K VBV2 plugin ready\n");
    return 0;
}

static void vp_deinit_v3(const S5PluginCtx *ctx, s5_deinit_reason_t reason) {
    (void)ctx;
    /* Core already detached owned hooks/timers on S5_DEINIT_UNLOAD, and handles
     * pure-RAM lock-free teardown on S5_DEINIT_POWER_OFF (dram_sleep). */
    vp_on_deinit_reason(reason, 0);
}

static const S5PluginDesc g_vp_desc = {
    .magic           = S5_PLUGIN_DESC_MAGIC,
    .abi_major       = S5_PLUGIN_ABI_MAJOR,
    .name            = "v_patch",
    .flags           = S5_PLG_FLAG_NONE,
    .on_register     = vp_on_register,
    .on_config_ready = vp_on_config_ready,
    .on_deinit       = vp_deinit_v3,
};

__attribute__((section(".text.s5_plugin_entry")))
const S5PluginDesc *s5_plugin_entry(void) {
    return &g_vp_desc;
}
