/* Unified Flash Optimizer Plugin: flash.s5p (strict FAT32 8.3 name)
 *
 * Clean-slate Luminol relocatable plugin for Panasonic LUMIX DC-S5 (MC801 V2.90)
 * integrating 4 flash modules strictly inside the plugin's own RWX arena & .bss:
 *   1. TTL Flash Shutter-Lag Optimizer (huaimin233/DC-S5-Flash-Delay-Fix ADAPTIVE v4.5):
 *      - Stock OFF / ADAPTIVE v4.5 (~19-35ms) / SAFE-SINGLE (~45-59ms) / STOCK-OPT (~80-95ms)
 *      - Decoupled bounce-flag detection toggle and lens focus-distance Dv toggle
 *   2. Sensor Frame-Rate Policy (FLASH120, EVF120 + AF-only 120fps):
 *      - Stock 60fps / Auto 120fps on flash (EVF120) / Always 120fps (EVF120) / AF-only 120fps
 *      - Tear-free 3-step 0xE000 staged hook @ 0x06805A5E + atomic TBL0/TBL18 updates
 *      - Chained api->hook_bl() @ 0x06664348 to prevent 120fps DFD -> 120fps non-DFD short-circuit lockup
 *   3. Manual-Flash Mechanical H-Burst Speed Fix (MBURST v1.4):
 *      - Unlocks AF-S 3.55 -> ~6.66 fps & AF-C -> ~5 fps via 8 chained api->hook_bl() sites
 *      - 5-condition hardware guard: 100% stock pass-through in TTL or flash OFF
 *   4. Fn2 Ambient Exposure Live Preview (huaimin233/Panasonic-S5-flash-with-real-time-preview-):
 *      - Dispatch hook @ 0x066B1244 via api->hook_inline()
 *      - Settings packet hook @ 0x06805A4C via tear-free 3-step 0xE001 staged patch
 *      - Zero touches to 20_osdover (0x0F000000..0x0F9FFFFF) or 0x8637xxxx code caves!
 *   5. Full Power-Off Teardown (0x0644F9BE dram_sleep):
 *      - Restores every raw mid-function patch & sensor table to 100% stock before LPDDR4 sleep
 *        so Luminol warm-boot reload & SD removal stay 100% safe without pulling battery.
 *
 * SAFETY NOTICE: Disable TTL Delay Optimizer when shooting HSS (High-Speed Sync) to avoid overexposure!
 */
#include "s5_plugin_abi.h"
#include <stddef.h>

#define FOURCC_FLSH                 0x48534C46u /* "FLSH" */

/* ---- Shared firmware addresses (MC801 V2.90, verified 24/24 against 03_program.bin) ---- */
#define VA_POWER_OFF_DRAM_SLEEP     0x0644F9BEu

/* Module 1: TTL Flash Delay Optimizer */
#define VA_TTL_MIN_CLAMP            0x064C9034u /* orig u16: 0xD200 (bhs) -> 0xE000 (b) */
#define VA_TTL_SYNC_120             0x064C9080u /* orig u16: 0x2001 (kept stock!) */
#define VA_TTL_CUSTOM_CBZ           0x064C90C8u /* orig u16: 0xB110 -> 0xBF00 (nop) */
#define VA_TTL_PF_MOVW              0x064C90CAu /* orig u32: 0x1018F240 (movw r0, #280) */
#define VA_TTL_SINGLE_CBZ           0x064C90EEu /* orig u16: 0xB100 -> 0xBF00 (nop) */
#define VA_TTL_OUT6_ENTRY_BL        0x064C923Eu /* orig u32: 0xFACAF256 (bl 0x0671F7D6) */
#define VA_TTL_DECIDE_BL            0x064C9254u /* orig u32: 0xFC5BF22D (bl 0x066F6B0E) */
#define VA_TTL_OUT6_COMMIT_BL       0x064C9346u /* orig u32: 0xFBE2F22D (bl 0x066F6B0E) */
#define VA_TTL_AE_READY_BL          0x064C93B6u /* orig u32: 0xFB4AF22D (bl 0x066F6A4E) */
#define VA_TTL_AE_TIMEOUT           0x064C93C0u /* orig u16: 0xD900 (kept stock!) */
#define VA_TTL_SUB3_SKIP            0x064C9604u /* orig u32: 0xE0CF2003 -> b.w ttl_stub_sub3 */
#define VA_TTL_MERGE_OUT34          0x064C98F6u /* orig u16: 0xB138 -> 0xE007 */

#define ADDR_SENSOR_MODE            0x08AAC218u /* +0: mode_req (u32), +4: mode_act (u32) */
#define ADDR_SL_AE_BASE             0x08B44272u /* +0: sl_tv, +8: sl_av, +0x36: sl_sv */
#define ADDR_ACT_AE_BASE            0x08B44746u /* +0: act_av, +4: act_tv, +6: act_sv */
#define ADDR_FOCUS_DIST             0x08B46B54u /* u32 focus distance in mm */

#define TTL_MODE_OFF                0
#define TTL_MODE_ADAPTIVE           1
#define TTL_MODE_SAFE_SINGLE        2
#define TTL_MODE_STOCK_OPT          3

#define TTL_DEFAULT_AMB_THRESH      38000u
#define TTL_DEFAULT_BRIGHT_MIN      6u
#define TTL_PF_LOW                  271u
#define TTL_PF_MID                  192u
#define TTL_PF_HIGH                 135u
#define TTL_PF_FALLBACK             280u

/* Module 2: FLASH120 / Sensor Frame-Rate Policy */
#define VA_FLASH120_HOOK            0x06805A5Eu /* orig: 84 f8 a2 01 (strb.w r0, [r4, #0x1a2]) */
#define VA_F120_DFD_EXIT_BL         0x06664348u /* orig: ff f7 c0 ff (bl 0x066642cc, sole caller in FW) */
#define VA_TBL0                     0x06FAF7F8u /* slot 0x00 LCD LiveView: 5 x u32 */
#define VA_TBL18                    0x06FAF8E8u /* slot 0x12 AF/pre-shutter: 5 x u32 */
#define ADDR_UI_FLASH_CMD           0x08CC1824u /* u16: low byte > 4 when external flash mounted & ON */
#define ADDR_ARB_CTX                0x08AABA20u /* +0x18 target slot desc ptr, +0x1C prev slot desc ptr */
#define ADDR_ARB_STATE              0x08AABA34u /* u32: 0 = arbitrator idle */
#define ADDR_REQ_SLOTS              0x08AABA48u /* u32[20] sensor arbitration slots */
#define ADDR_LIVE_FPS               0x08B44240u /* u32: 60 or 120 */
#define ADDR_TTL_PREFLASH_REQ       0x08B44210u /* u32: non-zero while TTL pre-flash metering active */
#define ADDR_CUR_FPS_CODE           0x08AB1708u /* u32: 0x0A = 120fps, 0x08 = 60fps */
#define ADDR_DFD_CTRL               0x08AB17A4u /* +0x02 flag2(u8), +0x03 is_dfd(u8), +0x10 req(u32), +0x18 dfd_state(u32) */

#define FPS_MODE_STOCK60            0
#define FPS_MODE_AUTO_EVF120        1
#define FPS_MODE_LOCK_EVF120        2
#define FPS_MODE_AF_ONLY_120        3

#define F120_KEY_AF_ON_MASK         0x00000400u /* pkt[0]/pkt[1] bit 10: KEY_AF_ON */
#define F120_KEY_S1_MASK            0x00000100u /* pkt[0]/pkt[1] bit 8:  KEY_SHUTTER_HALF */
#define F120_KEY_S2_MASK            0x00000200u /* pkt[0]/pkt[1] bit 9:  KEY_SHUTTER_FULL */
#define F120_AF_HOLD_TICKS          20u         /* ~270 ms post-AF/shutter hold before returning to 60fps */
#define F120_MF_NUDGE_DELAY_TICKS   8u          /* ~110 ms steady S1/AF-ON hold before nudging 60->120 (prevents S1->S2 mid-preflash blowout!) */
#define F120_NUDGE_COOLDOWN_TICKS   12u         /* ~160 ms spacing between req[0]=2 nudges */

/* Module 3: MBURST v1.4 (Manual-Flash H-Burst) + TTL Fast Burst (1st-shot metering reuse) */
#define VA_MB_CAPMODE_1             0x06819028u /* bl 0x06844256 */
#define VA_MB_CAPMODE_2             0x066A29B4u /* bl 0x06844256 */
#define VA_MB_UPPER_GATE            0x066A28F0u /* bl 0x066B1816 */
#define VA_MB_BURST_LV_GATE         0x067207F4u /* bl 0x06514008 */
#define VA_MB_LV_GATE               0x06720C46u /* bl 0x06734A10 */
#define VA_MB_OVERLAP_SKIP          0x067363DEu /* bl 0x06734A10 */
#define VA_MB_SEQ_SKIP              0x066D1B92u /* bl 0x06734A10 */
#define VA_MB_ARM_HOOK              0x06710F66u /* bl 0x067708C6 */
#define VA_TB_UART_POLL             0x064C63F8u /* bl 0x064D0F72 (sole UART3 background poller caller) */

#define FN_TB_UART_TX_CMD03         0x064D189Bu /* Thumb: send 55 03 <ror1([0x090C5233])> <chk> */
#define FN_TB_UART_TX_CMD0A         0x064D18D7u /* Thumb: send 55 0A <ror1([0x090C5233])> <chk> */
#define FN_TB_HW_CLOCK              0x066C19E3u /* Thumb: u32 hw_clock() @ 54/32 MHz (~1.6875 MHz) */

#define ADDR_MB_FL_BASE             0x08B441ECu /* +0x22B mode(0=TTL,3=M), +0x231 done, +0x232 arm, +0x233 rdy, +0x597 exif */
#define ADDR_MB_DIAG_HNDL           0x08C9AA98u /* u16: 0x000B=TTL, 0x000C=M external flash handle */
#define ADDR_MB_FIRE_CFG            0x090C4B54u /* +0x06 u8 hss_flag, +0x18 u32 fire pulse */
#define ADDR_TB_PWR_BYTE            0x090C5233u /* u8: [0x090C5227+0x0C] = (code<<1)|hss_bit */
#define ADDR_TB_HOTSHOE             0x090C51E8u /* +0x12 cap bits (bit0: 55 0A vs 55 03), +0x15 bits7:6 RC */
#define ADDR_TB_DRIVE_MODE          0x08CC1830u /* u8: [0x08CC0DA0+0xA90]: 0=Single, 1/2/6=Mech Burst */
#define ADDR_TB_BURST_ACTIVE        0x08AA6DC8u /* u8: [0x08AA6DBC+0x0C]: 1 during active burst, 0 on stop */
#define ADDR_TB_CAP_SEQ_STATE       0x08AAC2E4u /* u32: 3=idle LV, 8=TTL preflash, 9=exposure */
#define ADDR_TB_BURST_LV_MODE       0x08AB1860u /* u32: 2=no-LV H-burst active, 0/1=idle or LV burst */
#define ADDR_TB_UART_CTRL           0x08AB1110u /* +0 rx_state(2=busy), +1 link(2=ready) */
#define ADDR_TB_DIAG_PWR            0x08C9AAA4u /* u16: [0x08C9A198+0x90C] sent_pwr */

#define TB_LOCK_TIMEOUT_TICKS       1350000u    /* ~800 ms at 54/32 MHz (1,687,500 ticks/s) */

/* Module 4: Fn2 Ambient Exposure Live Preview */
#define VA_FN2_DISPATCH_HOOK        0x066B1244u /* orig: 2d e9 fc 41 (push.w {r2-r8, lr}) */
#define VA_FN2_SETTINGS_HOOK        0x06805A4Cu /* orig: 95 f8 84 0a (ldrb.w r0, [r5, #0xa84]) */
#define VA_FN2_PHYS_DISP_MAIN       0x0663EB5Au /* s5_fw_phys_dispatch_main(const uint32_t *pkt) */
#define VA_FN2_GATE6_GUARD          0x067833E6u /* orig: 2d e9 f0 41 */
#define FN_FN2_PUBLISH              0x066B16B9u /* void fn(void) mark settings dirty & publish */

#define ADDR_FN2_KEY                0x08AA82C2u /* u16: non-zero while Fn2 held */
#define ADDR_FN2_SHUTTER            0x08AA819Cu /* u16: bit0 half-press, bit8 full-press */
#define ADDR_FN2_DIALS              0x08AA81A2u /* 2 x u16: aperture & shutter dials */
#define ADDR_FN2_UI_SCREEN_ID       0x08A9288Cu /* u16: 0x1001=LiveView, 0x1075=ISO quick screen */
#define ADDR_FN2_FLASH_EN           0x08B44356u /* u8: settings application flash enable */
#define ADDR_FN2_APPLIED_ISO        0x08B4436Cu /* u16: applied ISO */
#define ADDR_FN2_PKT_BASE           0x08AC7FA8u /* settings packet buffer; +4 = mode (0x08AC7FAC) */
#define ADDR_FN2_MAILBOX            0x08AC8F34u /* u8: bit0 mailbox pending */

#define FN2_UI_SCREEN_ISO           0x1075u     /* ISO quick-setting overlay screen ID */
#define FN2_KEY_ISO_MASK            0x00800000u /* pkt[1]/pkt[2]/pkt[3] bit 23: KEY_ISO */
#define FN2_KEY_SHUTTER_MASK        0x00000300u /* pkt[0]/pkt[1] bits 8..9: KEY_SHUTTER_HALF|FULL */

static const S5TrEntry k_fl_tr[] = {
    TRANSLATION("fl.btn_close",        S5_LANG_EN, "Close"),
    TRANSLATION("fl.btn_close",        S5_LANG_ZH, "关闭"),
    TRANSLATION("fl.btn_next",         S5_LANG_EN, "Next"),
    TRANSLATION("fl.btn_next",         S5_LANG_ZH, "下一页"),
    TRANSLATION("fl.btn_ok",           S5_LANG_EN, "OK"),
    TRANSLATION("fl.btn_ok",           S5_LANG_ZH, "知道了"),
    TRANSLATION("fl.btn_prev",         S5_LANG_EN, "Prev"),
    TRANSLATION("fl.btn_prev",         S5_LANG_ZH, "上一页"),
    TRANSLATION("fl.dlg_hss_msg",      S5_LANG_EN, "Before using HSS high-speed sync,\nswitch TTL Latency Opt back to Stock Off,\nor photos may be severely overexposed."),
    TRANSLATION("fl.dlg_hss_msg",      S5_LANG_ZH, "开启 TTL 延迟优化后，若使用 HSS 高速同步闪光，\n请务必先将此项切回「原厂关闭」，\n否则可能导致照片严重过曝。"),
    TRANSLATION("fl.dlg_hss_title",    S5_LANG_EN, "HSS Safety Warning"),
    TRANSLATION("fl.dlg_hss_title",    S5_LANG_ZH, "HSS 高速同步安全提示"),
    TRANSLATION("fl.fps_af",           S5_LANG_EN, "AF-Only 120fps"),
    TRANSLATION("fl.fps_af",           S5_LANG_ZH, "仅AF时升至120fps"),
    TRANSLATION("fl.fps_auto",         S5_LANG_EN, "Flash 120(EVF)"),
    TRANSLATION("fl.fps_auto",         S5_LANG_ZH, "插灯120(EVF)"),
    TRANSLATION("fl.fps_lock",         S5_LANG_EN, "Lock 120(EVF)"),
    TRANSLATION("fl.fps_lock",         S5_LANG_ZH, "锁120(EVF)"),
    TRANSLATION("fl.fps_stock",        S5_LANG_EN, "Stock 60fps"),
    TRANSLATION("fl.fps_stock",        S5_LANG_ZH, "原厂 60fps"),
    TRANSLATION("fl.help_item_bright", S5_LANG_EN, "Bright Fallback"),
    TRANSLATION("fl.help_item_bright", S5_LANG_ZH, "亮区回退参数"),
    TRANSLATION("fl.help_item_dist",   S5_LANG_EN, "Use Focus Distance"),
    TRANSLATION("fl.help_item_dist",   S5_LANG_ZH, "应用对焦距离"),
    TRANSLATION("fl.help_item_fblock", S5_LANG_EN, "Fallback Lock Power"),
    TRANSLATION("fl.help_item_fblock", S5_LANG_ZH, "回退锁单闪功率"),
    TRANSLATION("fl.help_item_fps",    S5_LANG_EN, "FPS Policy"),
    TRANSLATION("fl.help_item_fps",    S5_LANG_ZH, "帧率策略说明"),
    TRANSLATION("fl.help_item_pf",     S5_LANG_EN, "Pre-Flash Power P"),
    TRANSLATION("fl.help_item_pf",     S5_LANG_ZH, "预闪功率P调法"),
    TRANSLATION("fl.help_item_stat",   S5_LANG_EN, "Status & Reset"),
    TRANSLATION("fl.help_item_stat",   S5_LANG_ZH, "状态码与复位"),
    TRANSLATION("fl.help_item_ttl",    S5_LANG_EN, "Choosing TTL Mode"),
    TRANSLATION("fl.help_item_ttl",    S5_LANG_ZH, "TTL模式怎么选"),
    TRANSLATION("fl.hp0_m",  S5_LANG_EN, "Adaptive (19-35ms): fast 1-PF+fb\n"
                                         "Safe 1-PF (45-59ms): stock -2EV cal\n"
                                         "Dual Fast (80-95ms): dual-PF+120fps"),
    TRANSLATION("fl.hp0_m",  S5_LANG_ZH, "自适应v4.5(19-35ms):极速单闪,强光近距回退\n"
                                         "稳妥单闪(45-59ms):单闪+原厂-2EV,标定用\n"
                                         "双闪提速(80-95ms):原厂双闪+120fps提速"),
    TRANSLATION("fl.hp0_t",  S5_LANG_EN, "Choosing TTL Mode (1/2)"),
    TRANSLATION("fl.hp0_t",  S5_LANG_ZH, "TTL模式怎么选 (1/2)"),
    TRANSLATION("fl.hp10_m", S5_LANG_EN, "Too many slow fallbacks on lamps:\n"
                                         "raise thresh(42k) or min zones(8-10).\n"
                                         "Harsh backlight: switch to Safe 1-PF."),
    TRANSLATION("fl.hp10_m", S5_LANG_ZH, "画面仅零星小灯就频繁回退导致变慢时:\n"
                                         "调高亮区阈值(38k->42k)或增格数(8-10)\n"
                                         "强逆光室外补光也可直接切稳妥单闪模式"),
    TRANSLATION("fl.hp10_t", S5_LANG_EN, "Bright Fallback (2/2)"),
    TRANSLATION("fl.hp10_t", S5_LANG_ZH, "亮区回退参数 (2/2)"),
    TRANSLATION("fl.hp11_m", S5_LANG_EN, "Flash 120: 120 on flash, 60 off+DFD.\n"
                                         "Lock 120: always 120fps EVF refresh.\n"
                                         "AF-Only: less stable, may drop 60fps."),
    TRANSLATION("fl.hp11_m", S5_LANG_ZH, "插灯120(EVF):挂灯120拔灯60,含DFD防卡死\n"
                                         "锁120(EVF):全程锁定120fps高刷取景\n"
                                         "仅AF时升至120fps:不够稳定,偶尔掉到60fps"),
    TRANSLATION("fl.hp11_t", S5_LANG_EN, "FPS Policy Guide"),
    TRANSLATION("fl.hp11_t", S5_LANG_ZH, "帧率策略说明"),
    TRANSLATION("fl.hp12_m", S5_LANG_EN, "Needs Flash M + Mech H (6.6fps AF-S).\n"
                                         "5 HW guards: TTL/Off = stock bypass.\n"
                                         "Use low power (1/16-1/128) in burst."),
    TRANSLATION("fl.hp12_m", S5_LANG_ZH, "需闪光灯设M档+机械快门H,AF-S可达6.6fps\n"
                                         "5重硬件守卫:切回TTL或关灯100%透传原厂\n"
                                         "连拍请用低功率(1/16~1/128)防回电漏闪"),
    TRANSLATION("fl.hp12_t", S5_LANG_EN, "M-Burst Fix Guide"),
    TRANSLATION("fl.hp12_t", S5_LANG_ZH, "M档连拍修复说明"),
    TRANSLATION("fl.hp13_m", S5_LANG_EN, "1: Custom>Op>Fn Btn>Rec Fn2 = Off.\n"
                                         "2: Monitor>Constant Preview = ON.\n"
                                         "Fn2: ambient, dial: sync, S1: exit."),
    TRANSLATION("fl.hp13_m", S5_LANG_ZH, "必配1:自定义>操作>Fn按钮>录制Fn2=关\n"
                                         "必配2:监视器>始终显示预览=ON(光圈快门)\n"
                                         "按Fn2看环境光,拨轮刷新,半按快门退出"),
    TRANSLATION("fl.hp13_t", S5_LANG_EN, "Fn2 Live Preview Setup"),
    TRANSLATION("fl.hp13_t", S5_LANG_ZH, "Fn2实时预览设置"),
    TRANSLATION("fl.hp14_m", S5_LANG_EN, "Unstbl: G0=FPS G1=dark TV/SV=exp.\n"
                                         "M: Ready=on Blk:TTL/RDY0=wait.\n"
                                         "Fn2: T=tick S=2 preview E=presses."),
    TRANSLATION("fl.hp14_m", S5_LANG_ZH, "未稳:G0切频 G1未稳/暗室慢快门 TV快门 SV\n"
                                         "M档:就绪=接管 拦TTL=在TTL 拦RDY0=未回电\n"
                                         "Fn2:T心跳 S=2已预览 E=前部Fn2按键次数"),
    TRANSLATION("fl.hp14_t", S5_LANG_EN, "Status Codes & Reset (1/2)"),
    TRANSLATION("fl.hp14_t", S5_LANG_ZH, "状态码与保存复位 (1/2)"),
    TRANSLATION("fl.hp15_m", S5_LANG_EN, "Press Q to save config to SD card.\n"
                                         "Use 'Reset Tuning' to reset values.\n"
                                         "Power-off/pull SD restores stock."),
    TRANSLATION("fl.hp15_m", S5_LANG_ZH, "改完按Q保存SD卡,下次开机自动恢复\n"
                                         "重置数值请用本插件「重置参数默认」\n"
                                         "关机自动逐字节还原,拔卡即纯原厂"),
    TRANSLATION("fl.hp15_t", S5_LANG_EN, "Status Codes & Reset (2/2)"),
    TRANSLATION("fl.hp15_t", S5_LANG_ZH, "状态码与保存复位 (2/2)"),
    TRANSLATION("fl.hp16_m", S5_LANG_EN, "Meters shot 1, reuses TTL for burst.\n"
                                         "Resets on release; 1-shot/HSS bypass.\n"
                                         "Stacks w/ TTL Opt; use low-mid power."),
    TRANSLATION("fl.hp16_m", S5_LANG_ZH, "首张TTL测光,后续直接复用功率免预闪\n"
                                         "松开快门即重置,单拍/HSS自动透传\n"
                                         "可叠加TTL延迟优化,连拍宜用中低功率"),
    TRANSLATION("fl.hp16_t", S5_LANG_EN, "TTL Fast Burst Guide"),
    TRANSLATION("fl.hp16_t", S5_LANG_ZH, "TTL快速连拍说明"),
    TRANSLATION("fl.hp1_m",  S5_LANG_EN, "Disable TTL Opt for HSS (>1/250s).\n"
                                         "Slow shutter (<1/120s) -> G1 (~55ms)\n"
                                         "Wider aperture restores fast 1-PF."),
    TRANSLATION("fl.hp1_m",  S5_LANG_ZH, "HSS高速同步(>1/250s)务必关TTL优化,防过曝\n"
                                         "暗室小光圈慢于1/120s会回退未稳(G1),正常\n"
                                         "回退约52-67ms,换大光圈稳1/120s可回极速"),
    TRANSLATION("fl.hp1_t",  S5_LANG_EN, "Choosing TTL Mode (2/2)"),
    TRANSLATION("fl.hp1_t",  S5_LANG_ZH, "TTL模式怎么选 (2/2)"),
    TRANSLATION("fl.hp2_m",  S5_LANG_EN, "Reads bounce flag, sets Dv=+512.\n"
                                         "Disable for old units with no flag,\n"
                                         "misreads, or off-camera TTL flash."),
    TRANSLATION("fl.hp2_m",  S5_LANG_ZH, "读取灯头直/跳闪,跳闪自动置Dv=+512\n"
                                         "不向机身汇报跳闪状态的老灯、误判直/跳闪\n"
                                         "或离机闪时,请关闭「跳闪标志识别」"),
    TRANSLATION("fl.hp2_t",  S5_LANG_EN, "Bounce Detect Guide"),
    TRANSLATION("fl.hp2_t",  S5_LANG_ZH, "跳闪标志识别说明"),
    TRANSLATION("fl.hp3_m",  S5_LANG_EN, "Uses lens dist in direct flash to\n"
                                         "prevent close blowout. Turn OFF for\n"
                                         "off-cam, unflagged bounce/adapters."),
    TRANSLATION("fl.hp3_m",  S5_LANG_ZH, "直闪时读镜头焦距算Dv,防近距预闪过曝\n"
                                         "离机闪、不报跳闪的灯打跳闪、或转接/\n"
                                         "副厂头距离上报不准时,请关闭此项"),
    TRANSLATION("fl.hp3_t",  S5_LANG_EN, "Use Focus Distance (1/2)"),
    TRANSLATION("fl.hp3_t",  S5_LANG_ZH, "应用对焦距离 (1/2)"),
    TRANSLATION("fl.hp4_m",  S5_LANG_EN, "Manual lenses (no pins) & <50mm\n"
                                         "auto-ignored (Dv=0); keep enabled.\n"
                                         "Independent from Bounce Detect."),
    TRANSLATION("fl.hp4_m",  S5_LANG_ZH, "无触点手动头及<50mm异常值已自动忽略\n"
                                         "归零为Dv=0,无触点手动头无需手动关闭\n"
                                         "与「跳闪标志识别」解耦,可按需独立开关"),
    TRANSLATION("fl.hp4_t",  S5_LANG_EN, "Use Focus Distance (2/2)"),
    TRANSLATION("fl.hp4_t",  S5_LANG_ZH, "应用对焦距离 (2/2)"),
    TRANSLATION("fl.hp5_m",  S5_LANG_EN, "Locks fallback (-2EV) power to 280\n"
                                         "instead of 192/135 at high ISO/near.\n"
                                         "Prevents dark shots on old/3rd units."),
    TRANSLATION("fl.hp5_m",  S5_LANG_ZH, "触发安全回退(-2EV)时锁定使用单闪功率280\n"
                                         "不再随高ISO/近距降档到192或135\n"
                                         "适合低功率非线性副厂灯/老灯,防回退偏暗"),
    TRANSLATION("fl.hp5_t",  S5_LANG_EN, "Fallback Lock Power"),
    TRANSLATION("fl.hp5_t",  S5_LANG_ZH, "回退锁单闪功率说明"),
    TRANSLATION("fl.hp6_m",  S5_LANG_EN, "Guide for Adaptive pre-flash P.\n"
                                         "Safe 1-PF/Dual use stock curves.\n"
                                         "Safe 1-PF power (def 280) tunable."),
    TRANSLATION("fl.hp6_m",  S5_LANG_ZH, "主要提供自适应档的预闪功率修改指南\n"
                                         "单闪/双闪为原厂调教,较保守不易严重过曝\n"
                                         "亦提供修改原厂单闪功率(默认280)选项"),
    TRANSLATION("fl.hp6_t",  S5_LANG_EN, "Pre-Flash Power P (1/3)"),
    TRANSLATION("fl.hp6_t",  S5_LANG_ZH, "预闪功率P调法 (1/3)"),
    TRANSLATION("fl.hp7_m",  S5_LANG_EN, "Low/Mid/High sets P by blowout risk.\n"
                                         "Higher risk = lower P (defaults:\n"
                                         "271 / 192 / 135). Tune per flash."),
    TRANSLATION("fl.hp7_m",  S5_LANG_ZH, "低/中/高风险是不同过曝风险下的预闪强度\n"
                                         "风险越高数值越低(默认低271/中192/高135)\n"
                                         "可根据闪光灯实际响应情况自行调整"),
    TRANSLATION("fl.hp7_t",  S5_LANG_EN, "Pre-Flash Power P (2/3)"),
    TRANSLATION("fl.hp7_t",  S5_LANG_ZH, "预闪功率P调法 (2/3)"),
    TRANSLATION("fl.hp8_m",  S5_LANG_EN, "Overexposed: P too high -> lower it.\n"
                                         "(Min effective P varies by flash.)\n"
                                         "Unstable metering: raise P slightly."),
    TRANSLATION("fl.hp8_m",  S5_LANG_ZH, "照片经常过曝:说明数值较高,调低数值\n"
                                         "(注意不同闪光灯的最低有效数值不同)\n"
                                         "测光不稳定:预闪太弱信噪比不足,适当调高"),
    TRANSLATION("fl.hp8_t",  S5_LANG_EN, "Pre-Flash Power P (3/3)"),
    TRANSLATION("fl.hp8_t",  S5_LANG_ZH, "预闪功率P调法 (3/3)"),
    TRANSLATION("fl.hp9_m",  S5_LANG_EN, "Zones >=38k count bright; >=6 runs\n"
                                         "stock -2EV fallback. If bright areas\n"
                                         "clip: lower thresh(32-35k)/min(3-4)."),
    TRANSLATION("fl.hp9_m",  S5_LANG_ZH, "144区亮度≥阈值(38k)计1亮区,满格数(6)回退\n"
                                         "回退后走原厂-2EV防高光过曝\n"
                                         "窗边/强光过曝:降阈值(32-35k)或减格数(3-4)"),
    TRANSLATION("fl.hp9_t",  S5_LANG_EN, "Bright Fallback (1/2)"),
    TRANSLATION("fl.hp9_t",  S5_LANG_ZH, "亮区回退参数 (1/2)"),
    TRANSLATION("fl.ht0",    S5_LANG_EN, "Adapt/1-PF/Dual"),
    TRANSLATION("fl.ht0",    S5_LANG_ZH, "自适应/单闪/双闪"),
    TRANSLATION("fl.ht1",    S5_LANG_EN, "Off for old/remote"),
    TRANSLATION("fl.ht1",    S5_LANG_ZH, "老灯/离机闪关闭"),
    TRANSLATION("fl.ht10",   S5_LANG_EN, "G0/G1/Save info"),
    TRANSLATION("fl.ht10",   S5_LANG_ZH, "G0/G1/保存说明"),
    TRANSLATION("fl.ht2",    S5_LANG_EN, "Off if inaccurate"),
    TRANSLATION("fl.ht2",    S5_LANG_ZH, "离机/不准时关闭"),
    TRANSLATION("fl.ht3",    S5_LANG_EN, "Safe floor old/3rd"),
    TRANSLATION("fl.ht3",    S5_LANG_ZH, "副厂/老灯保底"),
    TRANSLATION("fl.ht4",    S5_LANG_EN, "Adaptive tuning"),
    TRANSLATION("fl.ht4",    S5_LANG_ZH, "自适应档调参指南"),
    TRANSLATION("fl.ht5",    S5_LANG_EN, "Thresh 38k / 6z"),
    TRANSLATION("fl.ht5",    S5_LANG_ZH, "阈值38k / 6格"),
    TRANSLATION("fl.ht6",    S5_LANG_EN, "EVF 120fps policy"),
    TRANSLATION("fl.ht6",    S5_LANG_ZH, "EVF 120fps策略"),
    TRANSLATION("fl.ht7",    S5_LANG_EN, "Mech H up to 6.6fps"),
    TRANSLATION("fl.ht7",    S5_LANG_ZH, "机械H可达6.6fps"),
    TRANSLATION("fl.ht8",    S5_LANG_EN, "Meter 1st, reuse"),
    TRANSLATION("fl.ht8",    S5_LANG_ZH, "首张测光后续复用"),
    TRANSLATION("fl.ht9",    S5_LANG_EN, "2 camera settings"),
    TRANSLATION("fl.ht9",    S5_LANG_ZH, "机身必配两项"),
    TRANSLATION("fl.ht_view", S5_LANG_EN, "View"),
    TRANSLATION("fl.ht_view", S5_LANG_ZH, "查看"),
    TRANSLATION("fl.item_amb_thr",     S5_LANG_EN, "Bright Fallback Thr"),
    TRANSLATION("fl.item_amb_thr",     S5_LANG_ZH, "亮区回退阈值"),
    TRANSLATION("fl.item_bounce",      S5_LANG_EN, "Bounce Detect"),
    TRANSLATION("fl.item_bounce",      S5_LANG_ZH, "跳闪标志识别"),
    TRANSLATION("fl.item_bright_z",    S5_LANG_EN, "Bright Fallback Zones"),
    TRANSLATION("fl.item_bright_z",    S5_LANG_ZH, "亮区回退格数"),
    TRANSLATION("fl.item_dist",        S5_LANG_EN, "Use Focus Dist"),
    TRANSLATION("fl.item_dist",        S5_LANG_ZH, "应用对焦距离"),
    TRANSLATION("fl.item_fb_lock",     S5_LANG_EN, "Fallback Lock P"),
    TRANSLATION("fl.item_fb_lock",     S5_LANG_ZH, "回退锁单闪功率"),
    TRANSLATION("fl.item_fn2",         S5_LANG_EN, "Fn2 Live Preview"),
    TRANSLATION("fl.item_fn2",         S5_LANG_ZH, "Fn2实时预览"),
    TRANSLATION("fl.item_fps",         S5_LANG_EN, "FPS Policy"),
    TRANSLATION("fl.item_fps",         S5_LANG_ZH, "帧率策略"),
    TRANSLATION("fl.item_mburst",      S5_LANG_EN, "M-Mode Burst Fix"),
    TRANSLATION("fl.item_mburst",      S5_LANG_ZH, "M档连拍修复"),
    TRANSLATION("fl.item_pf_fb",       S5_LANG_EN, "1-PF / Fallback P"),
    TRANSLATION("fl.item_pf_fb",       S5_LANG_ZH, "单闪/回退功率"),
    TRANSLATION("fl.item_pf_high",     S5_LANG_EN, "High-Risk PF P (Adapt)"),
    TRANSLATION("fl.item_pf_high",     S5_LANG_ZH, "高风险预闪功率（自适应档）"),
    TRANSLATION("fl.item_pf_low",      S5_LANG_EN, "Low-Risk PF P (Adapt)"),
    TRANSLATION("fl.item_pf_low",      S5_LANG_ZH, "低风险预闪功率（自适应档）"),
    TRANSLATION("fl.item_pf_mid",      S5_LANG_EN, "Mid-Risk PF P (Adapt)"),
    TRANSLATION("fl.item_pf_mid",      S5_LANG_ZH, "中风险预闪功率（自适应档）"),
    TRANSLATION("fl.item_reset_all",   S5_LANG_EN, "Restore All Stock"),
    TRANSLATION("fl.item_reset_all",   S5_LANG_ZH, "全部恢复原厂"),
    TRANSLATION("fl.item_reset_tune",  S5_LANG_EN, "Reset Tuning Defaults"),
    TRANSLATION("fl.item_reset_tune",  S5_LANG_ZH, "重置参数默认"),
    TRANSLATION("fl.item_st_dist",     S5_LANG_EN, "Head & Focus Dist"),
    TRANSLATION("fl.item_st_dist",     S5_LANG_ZH, "灯头与对焦距"),
    TRANSLATION("fl.item_st_fn2",      S5_LANG_EN, "Fn2 Preview"),
    TRANSLATION("fl.item_st_fn2",      S5_LANG_ZH, "Fn2 预览状态"),
    TRANSLATION("fl.item_st_fps",      S5_LANG_EN, "Live FPS"),
    TRANSLATION("fl.item_st_fps",      S5_LANG_ZH, "实时帧率"),
    TRANSLATION("fl.item_st_guards",   S5_LANG_EN, "Byte Guards"),
    TRANSLATION("fl.item_st_guards",   S5_LANG_ZH, "字节守卫状态"),
    TRANSLATION("fl.item_st_mb",       S5_LANG_EN, "M-Burst Stats"),
    TRANSLATION("fl.item_st_mb",       S5_LANG_ZH, "M档连拍统计"),
    TRANSLATION("fl.item_st_tb",       S5_LANG_EN, "TTL Fast Burst"),
    TRANSLATION("fl.item_st_tb",       S5_LANG_ZH, "TTL快速连拍"),
    TRANSLATION("fl.item_st_ttl",      S5_LANG_EN, "TTL Metering"),
    TRANSLATION("fl.item_st_ttl",      S5_LANG_ZH, "TTL 测光状态"),
    TRANSLATION("fl.item_tburst",      S5_LANG_EN, "TTL Burst Mode"),
    TRANSLATION("fl.item_tburst",      S5_LANG_ZH, "TTL连拍模式"),
    TRANSLATION("fl.item_ttl",         S5_LANG_EN, "TTL Latency Opt"),
    TRANSLATION("fl.item_ttl",         S5_LANG_ZH, "TTL延迟优化"),
    TRANSLATION("fl.item_ver",         S5_LANG_EN, "Plugin Version"),
    TRANSLATION("fl.item_ver",         S5_LANG_ZH, "插件版本"),
    TRANSLATION("fl.mb_0",             S5_LANG_EN, "Ready"),
    TRANSLATION("fl.mb_0",             S5_LANG_ZH, "就绪"),
    TRANSLATION("fl.mb_1",             S5_LANG_EN, "Off"),
    TRANSLATION("fl.mb_1",             S5_LANG_ZH, "关"),
    TRANSLATION("fl.mb_2",             S5_LANG_EN, "Blk:RDY0"),
    TRANSLATION("fl.mb_2",             S5_LANG_ZH, "拦RDY0"),
    TRANSLATION("fl.mb_3",             S5_LANG_EN, "Blk:TTL"),
    TRANSLATION("fl.mb_3",             S5_LANG_ZH, "拦TTL"),
    TRANSLATION("fl.mb_4",             S5_LANG_EN, "Blk:HND"),
    TRANSLATION("fl.mb_4",             S5_LANG_ZH, "拦HND"),
    TRANSLATION("fl.mb_5",             S5_LANG_EN, "Blk:CFG0"),
    TRANSLATION("fl.mb_5",             S5_LANG_ZH, "拦CFG0"),
    TRANSLATION("fl.st_bounce",        S5_LANG_EN, "Bounce "),
    TRANSLATION("fl.st_bounce",        S5_LANG_ZH, "跳闪 "),
    TRANSLATION("fl.st_direct",        S5_LANG_EN, "Direct "),
    TRANSLATION("fl.st_direct",        S5_LANG_ZH, "直闪 "),
    TRANSLATION("fl.st_dist_inf",      S5_LANG_EN, "Inf"),
    TRANSLATION("fl.st_dist_inf",      S5_LANG_ZH, "无穷远"),
    TRANSLATION("fl.st_dist_na",       S5_LANG_EN, "Dist N/A"),
    TRANSLATION("fl.st_dist_na",       S5_LANG_ZH, "距离N/A"),
    TRANSLATION("fl.st_dist_off",      S5_LANG_EN, "Dist Off"),
    TRANSLATION("fl.st_dist_off",      S5_LANG_ZH, "距已关"),
    TRANSLATION("fl.st_fn2_idle",      S5_LANG_EN, "Idle "),
    TRANSLATION("fl.st_fn2_idle",      S5_LANG_ZH, "待 "),
    TRANSLATION("fl.st_fn2_off",       S5_LANG_EN, "Off"),
    TRANSLATION("fl.st_fn2_off",       S5_LANG_ZH, "未开启"),
    TRANSLATION("fl.st_fn2_prev",      S5_LANG_EN, "Prev "),
    TRANSLATION("fl.st_fn2_prev",      S5_LANG_ZH, "预览 "),
    TRANSLATION("fl.st_fn2_sw",        S5_LANG_EN, "Sw "),
    TRANSLATION("fl.st_fn2_sw",        S5_LANG_ZH, "切 "),
    TRANSLATION("fl.st_fps_dfd",       S5_LANG_EN, " DFD:"),
    TRANSLATION("fl.st_fps_dfd",       S5_LANG_ZH, " 护"),
    TRANSLATION("fl.st_fps_sw",        S5_LANG_EN, "fps / sw "),
    TRANSLATION("fl.st_fps_sw",        S5_LANG_ZH, "fps / 切"),
    TRANSLATION("fl.st_guards_err",    S5_LANG_EN, "ErrCode="),
    TRANSLATION("fl.st_guards_err",    S5_LANG_ZH, "异常码="),
    TRANSLATION("fl.st_guards_ok",     S5_LANG_EN, "All Guards OK"),
    TRANSLATION("fl.st_guards_ok",     S5_LANG_ZH, "全部守卫正常"),
    TRANSLATION("fl.st_nobounce",      S5_LANG_EN, "NoBounce "),
    TRANSLATION("fl.st_nobounce",      S5_LANG_ZH, "忽略跳闪 "),
    TRANSLATION("fl.st_off",           S5_LANG_EN, "Off"),
    TRANSLATION("fl.st_off",           S5_LANG_ZH, "关闭"),
    TRANSLATION("fl.st_tb_reuse",      S5_LANG_EN, " R:"),
    TRANSLATION("fl.st_tb_reuse",      S5_LANG_ZH, " 复"),
    TRANSLATION("fl.st_ttl_dual",      S5_LANG_EN, "Dual Fast P=280"),
    TRANSLATION("fl.st_ttl_dual",      S5_LANG_ZH, "双闪提速 P=280"),
    TRANSLATION("fl.st_ttl_safe_pfx",  S5_LANG_EN, "Safe 1-PF P="),
    TRANSLATION("fl.st_ttl_safe_pfx",  S5_LANG_ZH, "稳妥单闪 P="),
    TRANSLATION("fl.tab",              S5_LANG_EN, "Flash Opt"),
    TRANSLATION("fl.tab",              S5_LANG_ZH, "闪光灯优化"),
    TRANSLATION("fl.tab_ctl",          S5_LANG_EN, "Controls"),
    TRANSLATION("fl.tab_ctl",          S5_LANG_ZH, "功能开关"),
    TRANSLATION("fl.tab_help",         S5_LANG_EN, "Help"),
    TRANSLATION("fl.tab_help",         S5_LANG_ZH, "使用帮助"),
    TRANSLATION("fl.tab_stat",         S5_LANG_EN, "Status"),
    TRANSLATION("fl.tab_stat",         S5_LANG_ZH, "运行状态"),
    TRANSLATION("fl.tab_tune",         S5_LANG_EN, "Tuning"),
    TRANSLATION("fl.tab_tune",         S5_LANG_ZH, "参数调校"),
    TRANSLATION("fl.tb_3",             S5_LANG_EN, "Blk:M"),
    TRANSLATION("fl.tb_3",             S5_LANG_ZH, "拦M档"),
    TRANSLATION("fl.tb_5",             S5_LANG_EN, "Blk:1Shot"),
    TRANSLATION("fl.tb_5",             S5_LANG_ZH, "拦单拍"),
    TRANSLATION("fl.tb_6",             S5_LANG_EN, "Blk:HSS"),
    TRANSLATION("fl.tb_6",             S5_LANG_ZH, "拦HSS"),
    TRANSLATION("fl.tb_7",             S5_LANG_EN, "Blk:RC"),
    TRANSLATION("fl.tb_7",             S5_LANG_ZH, "拦RC"),
    TRANSLATION("fl.tb_fast",          S5_LANG_EN, "Fast (1st TTL)"),
    TRANSLATION("fl.tb_fast",          S5_LANG_ZH, "快速(首张测光)"),
    TRANSLATION("fl.tb_stock",         S5_LANG_EN, "Stock/Shot"),
    TRANSLATION("fl.tb_stock",         S5_LANG_ZH, "原厂逐张"),
    TRANSLATION("fl.tier_0",           S5_LANG_EN, "Bright"),
    TRANSLATION("fl.tier_0",           S5_LANG_ZH, "亮区"),
    TRANSLATION("fl.tier_1",           S5_LANG_EN, "Fast-L"),
    TRANSLATION("fl.tier_1",           S5_LANG_ZH, "极速低"),
    TRANSLATION("fl.tier_2",           S5_LANG_EN, "Fast-M"),
    TRANSLATION("fl.tier_2",           S5_LANG_ZH, "极速中"),
    TRANSLATION("fl.tier_3",           S5_LANG_EN, "Fast-H"),
    TRANSLATION("fl.tier_3",           S5_LANG_ZH, "极速高"),
    TRANSLATION("fl.tier_4",           S5_LANG_EN, "Unstbl"),
    TRANSLATION("fl.tier_4",           S5_LANG_ZH, "未稳"),
    TRANSLATION("fl.tier_5",           S5_LANG_EN, "Close"),
    TRANSLATION("fl.tier_5",           S5_LANG_ZH, "近距"),
    TRANSLATION("fl.tier_idle",        S5_LANG_EN, "Idle"),
    TRANSLATION("fl.tier_idle",        S5_LANG_ZH, "待机"),
    TRANSLATION("fl.toast_fn2_fail",   S5_LANG_EN, "Fn2 preview hook failed, rolled back"),
    TRANSLATION("fl.toast_fn2_fail",   S5_LANG_ZH, "Fn2 预览挂钩失败，已回滚"),
    TRANSLATION("fl.toast_fn2_on",     S5_LANG_EN, "Set camera Fn2=Off & Const.Preview=ON"),
    TRANSLATION("fl.toast_fn2_on",     S5_LANG_ZH, "需设机身 Fn2=关 且 始终显示预览=开"),
    TRANSLATION("fl.toast_fps_fail",   S5_LANG_EN, "FPS hook verify failed, rolled back"),
    TRANSLATION("fl.toast_fps_fail",   S5_LANG_ZH, "帧率钩子校验失败，已回滚"),
    TRANSLATION("fl.toast_mb_fail",    S5_LANG_EN, "M-Burst hook failed, rolled back"),
    TRANSLATION("fl.toast_mb_fail",    S5_LANG_ZH, "M档连拍挂钩失败，已回滚"),
    TRANSLATION("fl.toast_mb_on",      S5_LANG_EN, "M-Burst ON (TTL/Off auto-bypass)"),
    TRANSLATION("fl.toast_mb_on",      S5_LANG_ZH, "M档连拍已开启 (TTL/关闪自动透传)"),
    TRANSLATION("fl.toast_pf_fail",    S5_LANG_EN, "Single-flash write failed, aborted"),
    TRANSLATION("fl.toast_pf_fail",    S5_LANG_ZH, "单闪功率写入失败，已中止"),
    TRANSLATION("fl.toast_reset_err",  S5_LANG_EN, "Partial restore error, check status"),
    TRANSLATION("fl.toast_reset_err",  S5_LANG_ZH, "部分补丁回滚异常，请检查状态"),
    TRANSLATION("fl.toast_reset_ok",   S5_LANG_EN, "All flash patches restored to stock"),
    TRANSLATION("fl.toast_reset_ok",   S5_LANG_ZH, "全部闪光灯补丁已逐字节回滚原厂"),
    TRANSLATION("fl.toast_tb_fail",    S5_LANG_EN, "TTL Fast Burst hook failed, rolled back"),
    TRANSLATION("fl.toast_tb_fail",    S5_LANG_ZH, "TTL快速连拍挂钩失败，已回滚"),
    TRANSLATION("fl.toast_tb_on",      S5_LANG_EN, "TTL Fast Burst: meter 1st, reuse rest"),
    TRANSLATION("fl.toast_tb_on",      S5_LANG_ZH, "TTL快速连拍: 首张测光, 后续复用"),
    TRANSLATION("fl.toast_ttl_fail",   S5_LANG_EN, "TTL patch verify failed, aborted"),
    TRANSLATION("fl.toast_ttl_fail",   S5_LANG_ZH, "TTL 补丁字节校验失败，已中止"),
    TRANSLATION("fl.toast_tune_reset", S5_LANG_EN, "TTL tuning reset to defaults"),
    TRANSLATION("fl.toast_tune_reset", S5_LANG_ZH, "TTL 调校参数已恢复默认"),
    TRANSLATION("fl.ttl_adapt",        S5_LANG_EN, "Adaptive v4.5"),
    TRANSLATION("fl.ttl_adapt",        S5_LANG_ZH, "自适应 v4.5"),
    TRANSLATION("fl.ttl_dual",         S5_LANG_EN, "Dual Fast"),
    TRANSLATION("fl.ttl_dual",         S5_LANG_ZH, "双闪提速"),
    TRANSLATION("fl.ttl_off",          S5_LANG_EN, "Stock Off"),
    TRANSLATION("fl.ttl_off",          S5_LANG_ZH, "原厂关闭"),
    TRANSLATION("fl.ttl_safe",         S5_LANG_EN, "Safe 1-PF"),
    TRANSLATION("fl.ttl_safe",         S5_LANG_ZH, "稳妥单闪"),
    TRANSLATION("fl.unit_zone",        S5_LANG_EN, "z"),
    TRANSLATION("fl.unit_zone",        S5_LANG_ZH, "格"),
};

typedef uint32_t (*mb_fn4_t)(uint32_t r0, uint32_t r1, uint32_t r2, uint32_t r3);
typedef uint32_t (*f120_dfd_fn_t)(void);
typedef void     (*pwr_off_fn_t)(void);
typedef void     (*fn2_phys_fn_t)(const uint32_t *pkt);

/* ============================================================================
 * Persistent & Telemetry State (100% inside plugin .bss — zero 0x8637/0x0F writes)
 * ============================================================================ */

typedef struct {
    uint16_t pf_pwr;          /* +0x00 MUST stay offset 0 for ttl_get_pf_pwr asm! */
    uint8_t  skip_ae;         /* +0x02 */
    uint8_t  tier;            /* +0x03: 0=BRIGHT,1=FAST-L,2=FAST-M,3=FAST-H,4=UNSTAB,5=HOT */
    uint16_t last_amb_max;    /* +0x04 */
    uint8_t  last_bright;     /* +0x06 */
    uint8_t  bright_min;      /* +0x07 */
    int16_t  last_live_sv;    /* +0x08 */
    uint16_t amb_thresh;      /* +0x0A */
    uint32_t hit_count;       /* +0x0C */
    int16_t  last_act_av;     /* +0x10 */
    int16_t  last_eff_R;      /* +0x12 */
    uint32_t out6_hits;       /* +0x14 */
    uint16_t last_dist_mm;    /* +0x18 */
    int16_t  last_dv;         /* +0x1A */
    uint8_t  last_bounce;     /* +0x1C: 0=DIRECT, 1=BOUNCE, 2=IGNORE */
    uint8_t  bounce_report;   /* +0x1D: 1=detect bounce flag, 0=ignore bounce flag */
    uint8_t  use_focus_dist;  /* +0x1E: 1=apply lens focus distance Dv, 0=ignore (Dv=0) */
    uint8_t  reserved;        /* +0x1F */
} TtlState;

typedef struct {
    uint32_t hits;
    uint32_t last_ui_cmd;
    uint32_t switches;
    uint32_t dfd_exits;       /* count of 120fps DFD -> non-DFD short-circuits guarded */
    uint8_t  active;          /* 0=60fps, 1=120fps, 2=AF-only idle 60fps, 0xFF=init */
    uint8_t  dfd_hooked;
    uint8_t  pending_nudge;
    uint8_t  hook_installed;
    uint8_t  af_key_held;     /* 1 while AF-ON held (via Core key_register PRESS|RELEASE) */
    uint8_t  af_hold_ticks;   /* post-AF/shutter 120fps hold countdown (~270ms) */
    uint8_t  nudge_cd;        /* req[0]=2 cooldown ticks (~160ms) */
    uint8_t  af_press_ticks;  /* steady S1/AF-ON hold ticks before MF 60->120 nudge */
} Flash120State;

typedef struct {
    uint16_t upper_hits;
    uint16_t burst_lv_hits;
    uint16_t lv_hits;
    uint16_t cap_hits;
    uint16_t skip_hits;
    uint16_t seq_hits;
    uint32_t arm_hits;
    uint32_t shot_count;
    uint32_t ring_idx;
    uint8_t  who_mask;
    uint8_t  last_mode;
    uint8_t  last_rdy;
    uint8_t  last_arm_before;
    uint8_t  hooks_installed;
    uint8_t  pad[3];
} MburstState;

typedef struct {
    uint32_t last_shot_ts;
    uint32_t shot1_locks;
    uint32_t reuse_hits;
    uint32_t tx_hits;
    uint16_t cached_sent_pwr;
    uint16_t burst_shots;
    uint8_t  locked;          /* 1 = Shot 1 TTL metered & locked for Shot 2..N */
    uint8_t  cached_pwr_byte; /* cached 0x090C5233 byte from Shot 1 */
    uint8_t  cached_cap_b0;   /* HOTSHOE[+0x12] bit0: 1=55 0A, 0=55 03 */
    uint8_t  tx_sent_frame;   /* 1 = UART3 power packet already sent in skip hook */
    uint8_t  last_fail;       /* 0=OK,1=OFF,2=RDY0,3=M档,4=HND,5=单拍,6=HSS,7=RC,8=CFG0 */
    uint8_t  uart_hooked;
    uint8_t  ts_idx;          /* ring index for hardware clock timestamps */
    uint8_t  last_bact;       /* last observed [0x08AA6DC8] in arm_hook */
    uint32_t ts_ring[8];      /* 54/32 MHz hardware timestamps of last 8 shots */
} TtlBurstState;

typedef struct {
    uint8_t  prev_fn2;        /* +0x00 */
    uint8_t  pad0[3];
    uint8_t  phase;           /* 0=normal, 1=awaiting ambient, 2=ambient applied */
    uint8_t  ticks;
    uint16_t last_iso;
    uint32_t tick_count;
    uint32_t fn2_edges;
    uint32_t half_presses;
    uint32_t full_presses;
    uint32_t publish_count;
    uint32_t adj_tick;        /* tick_count of last dial/ISO adjustment */
    uint32_t last_dials;      /* packed aperture|shutter dials */
    uint16_t last_iso_sel;
    uint16_t sender_state;    /* 0=idle, 1=seen, 2=overridden */
    uint16_t last_orig_mode;
    uint8_t  settings_hooked;
    uint8_t  disp_hooked;
    uint8_t  phys_hooked;
    uint8_t  iso_ui_open;     /* 1 while UI screen == 0x1075 (ISO quick screen) */
    uint8_t  shutter_abort;   /* 1 once raw KEY_SHUTTER_HALF/FULL seen */
    uint8_t  pad1[3];
} Fn2State;

static const S5CoreApi *s_api = 0;
static S5KvHandle       s_kv  = S5_KV_INVALID_HANDLE;

/* Symbols referenced from Thumb-2 asm trampolines */
static volatile TtlState s_ttl __asm__("s_ttl_sym") __attribute__((used));
static void *s_next_fn2_disp __asm__("s_next_fn2_disp_sym") __attribute__((used)) = 0;

static volatile Flash120State s_f120;
static volatile MburstState   s_mb;
static volatile TtlBurstState s_tb;
static volatile Fn2State      s_fn2;

/* User-configurable settings (auto-persisted via Luminol UI KV) */
static int32_t s_ttl_mode     = TTL_MODE_OFF;
static int32_t s_ttl_bounce   = 1; /* 1 = detect flash bounce flag, 0 = ignore bounce flag */
static int32_t s_ttl_use_dist = 1; /* 1 = apply lens focus distance Dv, 0 = ignore (Dv = 0) */
static int32_t s_ttl_fb_lock  = 0; /* 1 = lock ADAPTIVE fallback power to s_pf_fallback */
static int32_t s_pf_fallback  = (int32_t)TTL_PF_FALLBACK; /* 280 (100..450): SAFE-SINGLE & fallback */
static int32_t s_pf_low       = (int32_t)TTL_PF_LOW;      /* 271 (100..400): ADAPTIVE FAST-LOW */
static int32_t s_pf_mid       = (int32_t)TTL_PF_MID;      /* 192 (80..320):  ADAPTIVE FAST-MID */
static int32_t s_pf_high      = (int32_t)TTL_PF_HIGH;     /* 135 (60..280):  ADAPTIVE FAST-HIGH */
static int32_t s_amb_thresh_k = (int32_t)(TTL_DEFAULT_AMB_THRESH / 1000u); /* 38 (10..60 k) */
static int32_t s_bright_min   = (int32_t)TTL_DEFAULT_BRIGHT_MIN;           /* 6 (1..36 zones) */
static int32_t s_fps_mode     = FPS_MODE_STOCK60;
static int32_t s_mburst_en    = 0;
static int32_t s_ttl_burst_en = 0; /* 0 = stock TTL per-shot metering, 1 = fast 1st-shot reuse */
static int32_t s_fn2_en       = 0;

/* Hook handles */
static S5HookId      s_id_f120_dfd   = S5_HOOK_INVALID_ID;
static f120_dfd_fn_t s_next_f120_dfd = 0;
static S5KeyHandle   s_id_f120_afon  = S5_KEY_INVALID_HANDLE;

static S5HookId      s_id_fn2_disp   = S5_HOOK_INVALID_ID;
static S5HookId      s_id_fn2_phys   = S5_HOOK_INVALID_ID;
static fn2_phys_fn_t s_next_fn2_phys = 0;
static S5HookId s_id_mb[8] = {
    S5_HOOK_INVALID_ID, S5_HOOK_INVALID_ID, S5_HOOK_INVALID_ID, S5_HOOK_INVALID_ID,
    S5_HOOK_INVALID_ID, S5_HOOK_INVALID_ID, S5_HOOK_INVALID_ID, S5_HOOK_INVALID_ID,
};
static mb_fn4_t s_next_mb[8] = { 0, 0, 0, 0, 0, 0, 0, 0 };
static S5HookId s_id_ttl_uart   = S5_HOOK_INVALID_ID;
static mb_fn4_t s_next_ttl_uart = 0;

static uint32_t s_guard_err_mask = 0u; /* bit0=TTL, bit1=F120, bit2=MB, bit3=FN2 */
static int32_t  s_hss_warned     = 0;
static volatile uint8_t s_ttl_hw_fail = 0u; /* 0=OK, 1=G0(mode), 2=G1(ae), 3=TV, 4=SV */
static volatile uint8_t s_mb_fail     = 0u; /* 0=OK, 1=OFF, 2=RDY0, 3=TTL, 4=HND, 5=CFG0 */

/* ============================================================================
 * Dual-Alias Memory & Thumb-2 Patching Primitives (16-bit Alignment Safe)
 * ============================================================================ */

static inline uint16_t mem_read_u16(uint32_t va) {
    return *(const volatile uint16_t *)(uintptr_t)(va & 0x7FFFFFFFu);
}

/* Always read 32-bit values via two 16-bit halfwords (safe for %4==2 Thumb-2 sites!) */
static inline uint32_t mem_read_u32(uint32_t va) {
    uint32_t lo = va & 0x7FFFFFFFu;
    uint32_t hw1 = *(const volatile uint16_t *)(uintptr_t)lo;
    uint32_t hw2 = *(const volatile uint16_t *)(uintptr_t)(lo + 2u);
    return hw1 | (hw2 << 16);
}

static void mem_write_u16_dual(uint32_t va, uint16_t val) {
    /* Patch Bank-0 cached VA ONLY (never double-write Bank-0 + uncached alias over live code!) */
    uint32_t lo = va & 0x7FFFFFFFu;
    *(volatile uint16_t *)(uintptr_t)lo = val;
    __asm__ volatile("dsb sy" ::: "memory");
    if (s_api) s_api->dcache_clean_inv(lo, 2u);
    if (s_api) s_api->icache_sync_smp(lo, 2u);
}

/* Alignment-safe live Thumb-2 32-bit patch: single-copy atomic STR on 4n sites,
 * IRQ-masked STRH pair on 4n+2 sites, Bank-0 VA only + D/I-cache SMP sync! */
static void mem_write_u32_dual(uint32_t va, uint32_t val) {
    uint32_t lo = va & 0x7FFFFFFFu;
    if ((lo & 3u) == 0u) {
        *(volatile uint32_t *)(uintptr_t)lo = val;
    } else {
        uint16_t hw1 = (uint16_t)(val & 0xFFFFu);
        uint16_t hw2 = (uint16_t)(val >> 16);
        uint32_t cpsr = 0u;
        __asm__ volatile("mrs %0, cpsr\n\tcpsid i" : "=r"(cpsr) :: "memory");
        *(volatile uint16_t *)(uintptr_t)lo        = hw1;
        *(volatile uint16_t *)(uintptr_t)(lo + 2u) = hw2;
        __asm__ volatile("dsb sy\n\tisb" ::: "memory");
        if ((cpsr & 0x80u) == 0u)
            __asm__ volatile("cpsie i" ::: "memory");
    }
    if (s_api) s_api->dcache_clean_inv(lo, 4u);
    if (s_api) s_api->icache_sync_smp(lo, 4u);
}

static uint32_t encode_thumb_branch(uint32_t src_va, uint32_t dst_va, int is_bl) {
    uint32_t src = src_va & 0x7FFFFFFEu;
    uint32_t dst = dst_va & 0x7FFFFFFEu;
    int32_t delta = (int32_t)(dst - (src + 4u));
    if (delta < -16777216 || delta > 16777214 || (delta & 1))
        return 0u;
    uint32_t u = (uint32_t)delta;
    uint32_t s = (u >> 24) & 1u;
    uint32_t i1 = (u >> 23) & 1u;
    uint32_t i2 = (u >> 22) & 1u;
    uint32_t imm10 = (u >> 12) & 0x3FFu;
    uint32_t imm11 = (u >> 1) & 0x7FFu;
    uint32_t j1 = ((i1 ^ 1u) & 1u) ^ s;
    uint32_t j2 = ((i2 ^ 1u) & 1u) ^ s;
    uint32_t hw1 = 0xF000u | (s << 10) | imm10;
    uint32_t hw2 = (is_bl ? 0xD000u : 0x9000u) | (j1 << 13) | (j2 << 11) | imm11;
    return hw1 | (hw2 << 16);
}

static uint32_t encode_movw_r0(uint16_t imm) {
    uint32_t imm4 = (imm >> 12) & 0xFu;
    uint32_t i    = (imm >> 11) & 1u;
    uint32_t imm3 = (imm >> 8) & 0x7u;
    uint32_t imm8 = imm & 0xFFu;
    uint32_t hw1  = 0xF240u | (i << 10) | imm4;
    uint32_t hw2  = (imm3 << 12) | imm8;
    return hw1 | (hw2 << 16);
}

static int is_movw_r0(uint32_t insn) {
    uint16_t hw1 = (uint16_t)(insn & 0xFFFFu);
    uint16_t hw2 = (uint16_t)(insn >> 16);
    return ((hw1 & 0xFBF0u) == 0xF240u) && ((hw2 & 0x8F00u) == 0x0000u);
}

/* Tear-free 3-step 16-bit staged Thumb-2 replacement (e.g., 0xE000 or 0xE001 bypass). */
static int patch_staged_u32(
    uint32_t va,
    uint16_t stage_hw1,
    uint16_t exp_hw1, uint16_t exp_hw2,
    uint16_t alt_hw1, uint16_t alt_hw2,
    uint16_t new_hw1, uint16_t new_hw2
) {
    uint32_t lo = va & 0x7FFFFFFFu;
    uint16_t cur1 = *(const volatile uint16_t *)(uintptr_t)lo;
    uint16_t cur2 = *(const volatile uint16_t *)(uintptr_t)(lo + 2u);

    if (cur1 == new_hw1 && cur2 == new_hw2)
        return 1;
    int valid = ((cur1 == exp_hw1 && cur2 == exp_hw2) ||
                 (cur1 == alt_hw1 && cur2 == alt_hw2) ||
                 (cur1 == stage_hw1 && (cur2 == exp_hw2 || cur2 == alt_hw2 || cur2 == new_hw2)));
    if (!valid)
        return 0;

    if (cur1 == new_hw1) {
        mem_write_u16_dual(lo + 2u, new_hw2);
        return 1;
    }
    if (cur1 != stage_hw1)
        mem_write_u16_dual(lo, stage_hw1);
    if (cur2 != new_hw2)
        mem_write_u16_dual(lo + 2u, new_hw2);
    mem_write_u16_dual(lo, new_hw1);
    return 1;
}

/* ============================================================================
 * MODULE 1: TTL Flash Delay Optimizer (ADAPTIVE v4.5 / SAFE-SINGLE / STOCK-OPT)
 * ============================================================================ */

static int ttl_check_hw_stable(uint32_t ae_obj) {
    /* Gate 0: sensor_mode settled (mode_req == mode_act @ 0x08AAC218) */
    uint32_t mode_req = *(const volatile uint32_t *)(uintptr_t)(ADDR_SENSOR_MODE + 0u);
    uint32_t mode_act = *(const volatile uint32_t *)(uintptr_t)(ADDR_SENSOR_MODE + 4u);
    if (mode_req != mode_act) {
        s_ttl_hw_fail = 1u;
        return 0;
    }

    /* Gate 1: AE hardware live & unblanked: ae_obj[+0xb7c] == 1 && ae_obj[+0xb7e] == 0 */
    if (ae_obj == 0u) {
        s_ttl_hw_fail = 2u;
        return 0;
    }
    uint32_t live_word = mem_read_u32(ae_obj + 0xB7Cu);
    if ((live_word & 0xFFFF00FFu) != 1u) {
        s_ttl_hw_fail = 2u;
        return 0;
    }

    /* Gate 2: CMOS exposure settled within +-32 (1/8 EV) on tv & sv */
    uint16_t sl_tv  = *(const volatile uint16_t *)(uintptr_t)(ADDR_SL_AE_BASE + 0x00u);
    uint16_t act_tv = *(const volatile uint16_t *)(uintptr_t)(ADDR_ACT_AE_BASE + 0x04u);
    if ((uint16_t)(sl_tv - act_tv + 32u) > 64u) {
        s_ttl_hw_fail = 3u;
        return 0;
    }

    uint16_t sl_sv  = *(const volatile uint16_t *)(uintptr_t)(ADDR_SL_AE_BASE + 0x36u);
    uint16_t act_sv = *(const volatile uint16_t *)(uintptr_t)(ADDR_ACT_AE_BASE + 0x06u);
    if ((uint16_t)(sl_sv - act_sv + 32u) > 64u) {
        s_ttl_hw_fail = 4u;
        return 0;
    }

    s_ttl_hw_fail = 0u;
    return 1;
}

/* Pure-C implementation of ADAPTIVE v4.5 decision core (bit-exact to upstream Thumb-2).
 * Returns packed uint32_t: (skip_ae << 16) | (pf_pwr & 0xFFFF). */
static uint32_t ttl_decide_core_c(uint32_t ctx_r4, uint32_t is_out6) __asm__("ttl_decide_core_c_sym") __attribute__((used));
static uint32_t ttl_decide_core_c(uint32_t ctx_r4, uint32_t is_out6) {
    if (is_out6)
        s_ttl.out6_hits++;
    s_ttl.hit_count++;

    uint32_t thresh = s_ttl.amb_thresh;
    uint32_t bright_cnt = 144u;
    uint32_t amb_max = 0u;

    /* 1. 144-zone ambient brightness scan with null-pointer guard */
    uint32_t ptr_slot = *(const volatile uint32_t *)(uintptr_t)(ctx_r4 + 0x0Cu);
    if (ptr_slot != 0u) {
        uint32_t zones_va = *(const volatile uint32_t *)(uintptr_t)ptr_slot;
        if (zones_va != 0u) {
            const volatile uint32_t *z = (const volatile uint32_t *)(uintptr_t)zones_va;
            bright_cnt = 0u;
            for (uint32_t i = 0u; i < 144u; ++i) {
                uint32_t v = z[i];
                if (v > amb_max) amb_max = v;
                if (v >= thresh) bright_cnt++;
            }
        }
    }
    if (amb_max > 0xFFFFu) amb_max = 0xFFFFu;
    s_ttl.last_amb_max = (uint16_t)amb_max;
    s_ttl.last_bright  = (uint8_t)bright_cnt;

    /* 2. Lens focus distance (mm): only valid when electronic L-mount lens is attached (0x090C66D4 != 0).
     *    Filter signed < 50 (0, 1..49, 0x80000000..0xFFFFFFFF). */
    uint8_t lens_mounted = *(const volatile uint8_t *)(uintptr_t)0x090C66D4u;
    int32_t raw_dist = lens_mounted ? *(const volatile int32_t *)(uintptr_t)ADDR_FOCUS_DIST : 0;
    uint32_t dist_mm = (raw_dist < 50) ? 0u : (uint32_t)raw_dist;
    s_ttl.last_dist_mm = (dist_mm > 0xFFFFu) ? 0xFFFFu : (uint16_t)dist_mm;

    /* 3. Decoupled bounce detection & lens focus distance -> APEX Dv = 512 * log2(D / 1024mm) */
    uint8_t bounce_state;
    int is_bounce = 0;
    if (s_ttl.bounce_report == 0u) {
        bounce_state = 2u; /* ignore bounce flag */
    } else {
        bounce_state = 0u; /* direct default */
        uint32_t ext_flash = *(const volatile uint32_t *)(uintptr_t)(ctx_r4 + 0x40u);
        if (ext_flash != 0u) {
            uint8_t b24 = *(const volatile uint8_t *)(uintptr_t)(ext_flash + 0x24u);
            if (b24 != 0u && (b24 & 1u) == 0u) {
                is_bounce = 1;
                bounce_state = 1u;
            }
        }
    }

    int32_t dv;
    if (is_bounce) {
        dv = 512; /* +2 EV bounce baseline */
    } else if (s_ttl.use_focus_dist == 0u || dist_mm == 0u) {
        dv = 0;
    } else if (dist_mm >= 8000u) {
        dv = 1024; /* +4 EV cap */
    } else {
        uint32_t d = (dist_mm < 150u) ? 150u : dist_mm;
        uint32_t z = (uint32_t)__builtin_clz(d);
        uint32_t frac = ((d << z) >> 22) & 0x1FFu;
        dv = ((21 - (int32_t)z) << 9) + (int32_t)frac;
    }
    s_ttl.last_bounce = bounce_state;
    s_ttl.last_dv     = (int16_t)dv;

    /* 4. Read ACT_AE -> R_fb = act_sv - Dv, R = act_sv - act_av - Dv */
    int16_t act_av = *(const volatile int16_t *)(uintptr_t)(ADDR_ACT_AE_BASE + 0x00u);
    int16_t act_sv = *(const volatile int16_t *)(uintptr_t)(ADDR_ACT_AE_BASE + 0x06u);
    s_ttl.last_live_sv = act_sv;
    s_ttl.last_act_av  = act_av;

    int32_t r_fb = (int32_t)act_sv - dv;
    int32_t r    = r_fb - (int32_t)act_av;
    s_ttl.last_eff_R = (int16_t)r;

    /* 5. Stage 1 fallback checks: BRIGHT (0), UNSTABLE (4), CLOSE/HOT (5) */
    int fallback_tier = -1;
    if (bright_cnt >= (uint32_t)s_ttl.bright_min) {
        fallback_tier = 0;
    } else {
        uint32_t ae_obj = *(const volatile uint32_t *)(uintptr_t)(ctx_r4 + 0x00u);
        if (!ttl_check_hw_stable(ae_obj)) {
            fallback_tier = 4;
        } else {
            int32_t r_eff = r + ((amb_max >= 30000u) ? 256 : 0);
            if (r_eff >= 384)
                fallback_tier = 5;
        }
    }

    uint16_t pf_pwr;
    uint8_t  skip_ae;
    uint8_t  tier;

    if (fallback_tier < 0) {
        /* Stage 2A: FAST path (skip_ae = 1) */
        skip_ae = 1u;
        int32_t bucket = (r >> 7) + 3;
        if (bucket >= 3) {
            pf_pwr = (uint16_t)s_pf_high;
            tier = 3u;
        } else if (bucket >= 0) {
            pf_pwr = (uint16_t)s_pf_mid;
            tier = 2u;
        } else {
            pf_pwr = (uint16_t)s_pf_low;
            tier = 1u;
        }
    } else {
        /* Stage 2B: FALLBACK path (skip_ae = 0, dynamic -2EV power scaling or locked) */
        skip_ae = 0u;
        tier = (uint8_t)fallback_tier;
        if (s_ttl_fb_lock) {
            pf_pwr = (uint16_t)s_pf_fallback;
        } else {
            int32_t fb_bucket = r_fb >> 7;
            if (fb_bucket >= 6)
                pf_pwr = (uint16_t)s_pf_high;
            else if (fb_bucket >= 3)
                pf_pwr = (uint16_t)s_pf_mid;
            else
                pf_pwr = (uint16_t)s_pf_fallback;
        }
    }

    s_ttl.pf_pwr  = pf_pwr;
    s_ttl.skip_ae = skip_ae;
    s_ttl.tier    = tier;
    return ((uint32_t)skip_ae << 16) | (uint32_t)pf_pwr;
}

/* Hook @ 0x064C93B6 (replaces bl 0x066F6A4E) */
static uint32_t ttl_ae_ready_c(uint32_t ae_obj, uint32_t arg1) {
    if (s_ttl.skip_ae == 0u) {
        return ((uint32_t (*)(uint32_t, uint32_t))(uintptr_t)0x066F6A4Fu)(ae_obj, arg1);
    }
    return (uint32_t)ttl_check_hw_stable(ae_obj);
}

/* Hook @ 0x064C9346 (replaces bl 0x066F6B0E) */
static void ttl_out6_commit_c(uint32_t ae_obj, uint32_t arg1) {
    if (s_ttl.skip_ae == 0u) {
        ((void (*)(uint32_t, uint32_t))(uintptr_t)0x066F6B0Fu)(ae_obj, arg1);
    }
}

/* Hook @ 0x064C90CA (replaces movw r0, #280): preserves r1-r12 & APSR! */
__attribute__((naked, used))
static void ttl_get_pf_pwr_tramp(void) {
    __asm__ volatile(
        "ldr  r0, 1f\n\t"
        "ldrh r0, [r0, #0]\n\t"
        "bx   lr\n\t"
        ".balign 4\n\t"
        "1: .word s_ttl_sym\n\t"
    );
}

/* Hook @ 0x064C9604 (replaces movs r0, #3; b 0x64c97a8): skips sub=3 -> out=3 */
__attribute__((naked, used))
static void ttl_stub_sub3_tramp(void) {
    __asm__ volatile(
        "mov  sl, r5\n\t"
        "ldr  r5, 1f\n\t"
        "movs r7, #1\n\t"
        ".balign 4\n\t"
        "ldr.w pc, [pc, #0]\n\t"
        ".word 0x064C984F\n\t"
        ".balign 4\n\t"
        "1: .word 0x090C2F88\n\t"
    );
}

/* Hook @ 0x064C923E (replaces bl 0x0671F7D6): updates caller [sp, #0x84] */
__attribute__((naked, used))
static void ttl_out6_entry_tramp(void) {
    __asm__ volatile(
        "push {r0, r1, r2, r3, r5, r6, r7, lr}\n\t"
        "ldr  r5, 1f\n\t"
        "blx  r5\n\t"
        "mov  r0, r4\n\t"
        "movs r1, #1\n\t"
        "bl   ttl_decide_core_c_sym\n\t"
        "uxth r0, r0\n\t"
        "str  r0, [sp, #0xA4]\n\t"
        "pop  {r0, r1, r2, r3, r5, r6, r7, pc}\n\t"
        ".balign 4\n\t"
        "1: .word 0x0671F7D7\n\t"
    );
}

/* Hook @ 0x064C9254 (replaces bl 0x066F6B0E): updates caller [sp, #0x84] & optional -2EV */
__attribute__((naked, used))
static void ttl_decide_tramp(void) {
    __asm__ volatile(
        "push {r0, r1, r2, r3, r5, r6, r7, lr}\n\t"
        "mov  r0, r4\n\t"
        "movs r1, #0\n\t"
        "bl   ttl_decide_core_c_sym\n\t"
        "uxth r2, r0\n\t"
        "str  r2, [sp, #0xA4]\n\t"
        "lsrs r1, r0, #16\n\t"
        "cbz  r1, 2f\n\t"
        "pop  {r0, r1, r2, r3, r5, r6, r7, pc}\n\t"
        "2:\n\t"
        "pop.w {r0, r1, r2, r3, r5, r6, r7, lr}\n\t"
        ".balign 4\n\t"
        "ldr.w pc, [pc, #0]\n\t"
        ".word 0x066F6B0F\n\t"
    );
}

static int ttl_guards_ok(void) {
    uint32_t bl_get_pf = encode_thumb_branch(VA_TTL_PF_MOVW,        (uint32_t)(uintptr_t)ttl_get_pf_pwr_tramp, 1);
    uint32_t bl_o6_ent = encode_thumb_branch(VA_TTL_OUT6_ENTRY_BL,  (uint32_t)(uintptr_t)ttl_out6_entry_tramp, 1);
    uint32_t bl_decide = encode_thumb_branch(VA_TTL_DECIDE_BL,      (uint32_t)(uintptr_t)ttl_decide_tramp,     1);
    uint32_t bl_o6_cmt = encode_thumb_branch(VA_TTL_OUT6_COMMIT_BL, (uint32_t)(uintptr_t)ttl_out6_commit_c,    1);
    uint32_t bl_ae_rdy = encode_thumb_branch(VA_TTL_AE_READY_BL,    (uint32_t)(uintptr_t)ttl_ae_ready_c,       1);
    uint32_t bw_sub3   = encode_thumb_branch(VA_TTL_SUB3_SKIP,      (uint32_t)(uintptr_t)ttl_stub_sub3_tramp,  0);
    if (!bl_get_pf || !bl_o6_ent || !bl_decide || !bl_o6_cmt || !bl_ae_rdy || !bw_sub3)
        return 0;

    uint16_t c_034 = mem_read_u16(VA_TTL_MIN_CLAMP);
    uint16_t c_080 = mem_read_u16(VA_TTL_SYNC_120);
    uint16_t c_0c8 = mem_read_u16(VA_TTL_CUSTOM_CBZ);
    uint32_t c_0ca = mem_read_u32(VA_TTL_PF_MOVW);
    uint16_t c_0ee = mem_read_u16(VA_TTL_SINGLE_CBZ);
    uint32_t c_23e = mem_read_u32(VA_TTL_OUT6_ENTRY_BL);
    uint32_t c_254 = mem_read_u32(VA_TTL_DECIDE_BL);
    uint32_t c_346 = mem_read_u32(VA_TTL_OUT6_COMMIT_BL);
    uint32_t c_3b6 = mem_read_u32(VA_TTL_AE_READY_BL);
    uint16_t c_3c0 = mem_read_u16(VA_TTL_AE_TIMEOUT);
    uint32_t c_604 = mem_read_u32(VA_TTL_SUB3_SKIP);
    uint16_t c_8f6 = mem_read_u16(VA_TTL_MERGE_OUT34);

    if (c_034 != 0xD200u && c_034 != 0xE000u) return 0;
    if (c_080 != 0x2001u) return 0;
    if (c_0c8 != 0xB110u && c_0c8 != 0xBF00u) return 0;
    if (!is_movw_r0(c_0ca) && c_0ca != bl_get_pf) return 0;
    if (c_0ee != 0xB100u && c_0ee != 0xBF00u) return 0;
    if (c_23e != 0xFACAF256u && c_23e != bl_o6_ent) return 0;
    if (c_254 != 0xFC5BF22Du && c_254 != bl_decide) return 0;
    if (c_346 != 0xFBE2F22Du && c_346 != bl_o6_cmt) return 0;
    if (c_3b6 != 0xFB4AF22Du && c_3b6 != bl_ae_rdy) return 0;
    if (c_3c0 != 0xD900u) return 0;
    if (c_604 != 0xE0CF2003u && c_604 != bw_sub3) return 0;
    if (c_8f6 != 0xB138u && c_8f6 != 0xE007u) return 0;
    return 1;
}

static int ttl_apply(int32_t mode, int32_t bounce_en, int32_t use_dist) {
    if (mode < TTL_MODE_OFF || mode > TTL_MODE_STOCK_OPT)
        return 0;
    if (!ttl_guards_ok()) {
        s_guard_err_mask |= 1u;
        return 0;
    }

    s_ttl.bounce_report  = bounce_en ? 1u : 0u;
    s_ttl.use_focus_dist = use_dist  ? 1u : 0u;
    if (!bounce_en)
        s_ttl.last_bounce = 2u;
    else if (s_ttl.last_bounce == 2u)
        s_ttl.last_bounce = 0u;

    if (mode == TTL_MODE_OFF) {
        s_ttl.pf_pwr = TTL_PF_FALLBACK;
        mem_write_u16_dual(VA_TTL_MIN_CLAMP,      0xD200u);
        mem_write_u16_dual(VA_TTL_CUSTOM_CBZ,     0xB110u);
        mem_write_u32_dual(VA_TTL_PF_MOVW,        encode_movw_r0(280u));
        mem_write_u16_dual(VA_TTL_SINGLE_CBZ,     0xB100u);
        mem_write_u32_dual(VA_TTL_OUT6_ENTRY_BL,  0xFACAF256u);
        mem_write_u32_dual(VA_TTL_DECIDE_BL,      0xFC5BF22Du);
        mem_write_u32_dual(VA_TTL_OUT6_COMMIT_BL, 0xFBE2F22Du);
        mem_write_u32_dual(VA_TTL_AE_READY_BL,    0xFB4AF22Du);
        mem_write_u32_dual(VA_TTL_SUB3_SKIP,      0xE0CF2003u);
        mem_write_u16_dual(VA_TTL_MERGE_OUT34,    0xB138u);
        return 1;
    }

    if (mode == TTL_MODE_STOCK_OPT) {
        s_ttl.pf_pwr = TTL_PF_FALLBACK;
        mem_write_u16_dual(VA_TTL_MIN_CLAMP,      0xD200u);
        mem_write_u16_dual(VA_TTL_CUSTOM_CBZ,     0xB110u);
        mem_write_u32_dual(VA_TTL_PF_MOVW,        encode_movw_r0(280u));
        mem_write_u16_dual(VA_TTL_SINGLE_CBZ,     0xB100u);
        mem_write_u32_dual(VA_TTL_OUT6_ENTRY_BL,  0xFACAF256u);
        mem_write_u32_dual(VA_TTL_DECIDE_BL,      0xFC5BF22Du);
        mem_write_u32_dual(VA_TTL_OUT6_COMMIT_BL, 0xFBE2F22Du);
        mem_write_u32_dual(VA_TTL_AE_READY_BL,    0xFB4AF22Du);
        mem_write_u32_dual(VA_TTL_SUB3_SKIP,      0xE0CF2003u);
        mem_write_u16_dual(VA_TTL_MERGE_OUT34,    0xE007u);
    } else if (mode == TTL_MODE_SAFE_SINGLE) {
        uint32_t bw_sub3 = encode_thumb_branch(VA_TTL_SUB3_SKIP, (uint32_t)(uintptr_t)ttl_stub_sub3_tramp, 0);
        uint16_t p_safe  = (uint16_t)s_pf_fallback;
        uint16_t clamp   = (p_safe < TTL_PF_LOW) ? 0xE000u : 0xD200u;
        s_ttl.pf_pwr = p_safe;
        mem_write_u16_dual(VA_TTL_MIN_CLAMP,      clamp);
        mem_write_u16_dual(VA_TTL_CUSTOM_CBZ,     0xBF00u);
        mem_write_u32_dual(VA_TTL_PF_MOVW,        encode_movw_r0(p_safe));
        mem_write_u16_dual(VA_TTL_SINGLE_CBZ,     0xBF00u);
        mem_write_u32_dual(VA_TTL_OUT6_ENTRY_BL,  0xFACAF256u);
        mem_write_u32_dual(VA_TTL_DECIDE_BL,      0xFC5BF22Du);
        mem_write_u32_dual(VA_TTL_OUT6_COMMIT_BL, 0xFBE2F22Du);
        mem_write_u32_dual(VA_TTL_AE_READY_BL,    0xFB4AF22Du);
        mem_write_u32_dual(VA_TTL_SUB3_SKIP,      bw_sub3);
        mem_write_u16_dual(VA_TTL_MERGE_OUT34,    0xE007u);
    } else {
        /* TTL_MODE_ADAPTIVE (v4.5) */
        uint32_t bl_get_pf = encode_thumb_branch(VA_TTL_PF_MOVW,        (uint32_t)(uintptr_t)ttl_get_pf_pwr_tramp, 1);
        uint32_t bl_o6_ent = encode_thumb_branch(VA_TTL_OUT6_ENTRY_BL,  (uint32_t)(uintptr_t)ttl_out6_entry_tramp, 1);
        uint32_t bl_decide = encode_thumb_branch(VA_TTL_DECIDE_BL,      (uint32_t)(uintptr_t)ttl_decide_tramp,     1);
        uint32_t bl_o6_cmt = encode_thumb_branch(VA_TTL_OUT6_COMMIT_BL, (uint32_t)(uintptr_t)ttl_out6_commit_c,    1);
        uint32_t bl_ae_rdy = encode_thumb_branch(VA_TTL_AE_READY_BL,    (uint32_t)(uintptr_t)ttl_ae_ready_c,       1);
        uint32_t bw_sub3   = encode_thumb_branch(VA_TTL_SUB3_SKIP,      (uint32_t)(uintptr_t)ttl_stub_sub3_tramp,  0);
        mem_write_u16_dual(VA_TTL_MIN_CLAMP,      0xE000u);
        mem_write_u16_dual(VA_TTL_CUSTOM_CBZ,     0xBF00u);
        mem_write_u32_dual(VA_TTL_PF_MOVW,        bl_get_pf);
        mem_write_u16_dual(VA_TTL_SINGLE_CBZ,     0xBF00u);
        mem_write_u32_dual(VA_TTL_OUT6_ENTRY_BL,  bl_o6_ent);
        mem_write_u32_dual(VA_TTL_DECIDE_BL,      bl_decide);
        mem_write_u32_dual(VA_TTL_OUT6_COMMIT_BL, bl_o6_cmt);
        mem_write_u32_dual(VA_TTL_AE_READY_BL,    bl_ae_rdy);
        mem_write_u32_dual(VA_TTL_SUB3_SKIP,      bw_sub3);
        mem_write_u16_dual(VA_TTL_MERGE_OUT34,    0xE007u);
    }
    return 1;
}

/* ============================================================================
 * MODULE 2: FLASH120 / Sensor Frame-Rate Policy
 * ============================================================================ */

static volatile uint32_t s_tbl_lock = 0u;

static inline uint32_t sensor_tbl_lock(void) {
    uint32_t cpsr = 0u;
    __asm__ volatile(
        "mrs %0, cpsr\n\t"
        "cpsid i"
        : "=r"(cpsr) :: "memory");
    while (__sync_lock_test_and_set(&s_tbl_lock, 1u) != 0u) {
        __asm__ volatile("yield" ::: "memory");
    }
    __asm__ volatile("dmb sy" ::: "memory");
    return cpsr;
}

static inline void sensor_tbl_unlock(uint32_t saved_cpsr) {
    __asm__ volatile("dmb sy" ::: "memory");
    __sync_lock_release(&s_tbl_lock);
    if ((saved_cpsr & 0x80u) == 0u) {
        __asm__ volatile("cpsie i" ::: "memory");
    }
}

static void sensor_tables_write_60(void) {
    /* TBL0 STOCK: (0, 0, 60, 0x08AAC02B), TBL18 STOCK: (0, 0, 60, 0x08AAC1D8) */
    uint32_t irq = sensor_tbl_lock();
    mem_write_u32_dual(VA_TBL0  + 0x04u, 0u);
    mem_write_u32_dual(VA_TBL0  + 0x08u, 0u);
    mem_write_u32_dual(VA_TBL0  + 0x0Cu, 60u);
    mem_write_u32_dual(VA_TBL0  + 0x10u, 0x08AAC02Bu);
    mem_write_u32_dual(VA_TBL18 + 0x04u, 0u);
    mem_write_u32_dual(VA_TBL18 + 0x08u, 0u);
    mem_write_u32_dual(VA_TBL18 + 0x0Cu, 60u);
    mem_write_u32_dual(VA_TBL18 + 0x10u, 0x08AAC1D8u);
    sensor_tbl_unlock(irq);
}

static void sensor_tables_write_120(void) {
    /* EVF120 only (DFD120 removed due to real-hardware instability):
     *   TBL0  (slot 0x00, LCD LiveView):   f1=0, sidx=2, fps=120, cfg=0x08AAC04C
     *   TBL18 (slot 0x12, AF/pre-shutter): f1=0, sidx=2, fps=120, cfg=0x08AAC1D8 (MUST keep stock slot-18 cfg!)
     * Overwriting TBL18.cfg with 0x08AAC04C prevents DFD 240fps (slot 6) release during AF-C shutter
     * preemption, wedging AE (+0xb7c != 1) into a 20-frame timeout (~200ms lag) + ae_err=0x18 full-power blowout. */
    uint32_t irq = sensor_tbl_lock();
    mem_write_u32_dual(VA_TBL0  + 0x04u, 0u);
    mem_write_u32_dual(VA_TBL0  + 0x08u, 2u);
    mem_write_u32_dual(VA_TBL0  + 0x0Cu, 120u);
    mem_write_u32_dual(VA_TBL0  + 0x10u, 0x08AAC04Cu);
    mem_write_u32_dual(VA_TBL18 + 0x04u, 0u);
    mem_write_u32_dual(VA_TBL18 + 0x08u, 2u);
    mem_write_u32_dual(VA_TBL18 + 0x0Cu, 120u);
    mem_write_u32_dual(VA_TBL18 + 0x10u, 0x08AAC1D8u);
    sensor_tbl_unlock(irq);
}

static void sensor_tables_write_af120(void) {
    /* AF-only 120fps: keep TBL0 (idle LCD LiveView) at 100% stock 60fps,
     * only elevate TBL18 (AF / pre-shutter) to 120fps while preserving stock slot-18 cfg. */
    uint32_t irq = sensor_tbl_lock();
    mem_write_u32_dual(VA_TBL0  + 0x04u, 0u);
    mem_write_u32_dual(VA_TBL0  + 0x08u, 0u);
    mem_write_u32_dual(VA_TBL0  + 0x0Cu, 60u);
    mem_write_u32_dual(VA_TBL0  + 0x10u, 0x08AAC02Bu);
    mem_write_u32_dual(VA_TBL18 + 0x04u, 0u);
    mem_write_u32_dual(VA_TBL18 + 0x08u, 2u);
    mem_write_u32_dual(VA_TBL18 + 0x0Cu, 120u);
    mem_write_u32_dual(VA_TBL18 + 0x10u, 0x08AAC1D8u);
    sensor_tbl_unlock(irq);
}

/* Chained BL hook @ 0x06664348 (sole caller of 0x066642CC -> b.w 0x065A254E).
 * Stock 0x065A2558 (`cbz r2, #0x65a25ae`) short-circuits and returns 1 when target fps_code ==
 * cur_fps_code (both 0x0A = 120fps) and target is_dfd == 0, assuming stock TBL0/TBL18 are 60fps.
 * Exiting AF-C DFD tracking (slot 5) via Playback/LiveView return to 120fps TBL0 (or slot 18/15)
 * leaves is_dfd=1 / dfd_state=4 stuck, locking AE and blocking shutter release.
 * Replicating the skipped 0x065A255A..0x065A25AC path hands control straight to stock
 * 0x0671859C -> 0x065A21CE (req=6, dfd_state=4/2) -> 0x065A29B8 -> 0x0671909C native DFD exit. */
static uint32_t flash120_hook_dfd_exit(void) {
    uint32_t ret = s_next_f120_dfd ? s_next_f120_dfd() : 1u;
    if (ret == 0u)
        return 0u;

    if (*(const volatile uint32_t *)(uintptr_t)ADDR_CUR_FPS_CODE != 0x0Au)
        return ret;

    volatile uint8_t  *dfd_u8  = (volatile uint8_t  *)(uintptr_t)ADDR_DFD_CTRL;
    volatile uint32_t *dfd_u32 = (volatile uint32_t *)(uintptr_t)ADDR_DFD_CTRL;
    if (dfd_u8[0x03u] == 0u && dfd_u32[0x18u / 4u] == 0u)
        return ret;

    uint32_t tgt_desc  = *(const volatile uint32_t *)(uintptr_t)(ADDR_ARB_CTX + 0x18u);
    uint32_t prev_desc = *(const volatile uint32_t *)(uintptr_t)(ADDR_ARB_CTX + 0x1Cu);
    if (tgt_desc == 0u || prev_desc == 0u)
        return ret;

    uint32_t tgt_slot  = *(const volatile uint32_t *)(uintptr_t)(tgt_desc  + 4u);
    uint32_t prev_slot = *(const volatile uint32_t *)(uintptr_t)(prev_desc + 4u);
    if (prev_slot == 8u || prev_slot == 17u)
        return ret;

    int tgt_is_non_dfd_120 =
        ((tgt_slot == 0u  && mem_read_u32(VA_TBL0  + 0x0Cu) == 120u) ||
         (tgt_slot == 18u && mem_read_u32(VA_TBL18 + 0x0Cu) == 120u) ||
         (tgt_slot == 15u));
    if (!tgt_is_non_dfd_120)
        return ret;

    dfd_u8[0x03u] = 0u; /* is_dfd = 0 */
    dfd_u8[0x02u] = 0u; /* flag2  = 0 */
    if (dfd_u32[0x10u / 4u] == 0u)
        dfd_u32[0x10u / 4u] = 6u; /* req = 6 (120fps non-DFD) */
    s_f120.dfd_exits++;
    return 0u;
}

static int flash120_dfd_hook_sync(int enable) {
    if (!enable) {
        if (s_api && s_id_f120_dfd != S5_HOOK_INVALID_ID) {
            (void)s_api->hook_remove(s_id_f120_dfd);
            s_id_f120_dfd   = S5_HOOK_INVALID_ID;
            s_next_f120_dfd = 0;
        }
        s_f120.dfd_hooked = 0u;
        return 1;
    }
    if (!s_api)
        return 0;
    if (s_id_f120_dfd == S5_HOOK_INVALID_ID) {
        if (s_api->hook_bl(VA_F120_DFD_EXIT_BL, (void *)flash120_hook_dfd_exit,
                           &s_id_f120_dfd, (void **)&s_next_f120_dfd) != S5_HOOK_OK) {
            s_guard_err_mask |= 2u;
            return 0;
        }
    }
    s_f120.dfd_hooked = 1u;
    return 1;
}

static int shared_input_hooks_sync(uint32_t err_bit);

static int flash120_capture_busy(void) {
    if (*(const volatile uint32_t *)(uintptr_t)ADDR_TTL_PREFLASH_REQ != 0u)
        return 1;
    if ((*(const volatile uint16_t *)(uintptr_t)ADDR_FN2_SHUTTER & 0x0100u) != 0u)
        return 1;
    if (*(const volatile uint8_t *)(uintptr_t)ADDR_TB_BURST_ACTIVE != 0u)
        return 1;
    uint32_t seq = *(const volatile uint32_t *)(uintptr_t)ADDR_TB_CAP_SEQ_STATE;
    if (seq != 0u && seq != 3u)
        return 1;
    if (*(const volatile uint32_t *)(uintptr_t)ADDR_TB_BURST_LV_MODE == 2u)
        return 1;
    return 0;
}

static void sensor_try_nudge_req0(uint32_t target_fps) {
    uint32_t live_fps = *(const volatile uint32_t *)(uintptr_t)ADDR_LIVE_FPS;
    if (live_fps == target_fps) {
        s_f120.pending_nudge = 0u;
        s_f120.nudge_cd      = 0u;
        return;
    }
    /* Never interrupt in-flight TTL pre-flash, S2 shutter press, or still/burst capture:
     * switching 60<->120 mid-preflash blanks PF1 (dmax=0, ae_err=0x18 full-power blowout!). */
    if (flash120_capture_busy())
        return;
    if (*(const volatile uint32_t *)(uintptr_t)ADDR_ARB_STATE != 0u)
        return;
    volatile uint32_t *req = (volatile uint32_t *)(uintptr_t)ADDR_REQ_SLOTS;
    for (uint32_t i = 1u; i < 20u; ++i) {
        if (req[i] != 0u)
            return;
    }
    if (req[0] != 1u)
        return;
    req[0] = 2u;
    s_f120.nudge_cd = F120_NUDGE_COOLDOWN_TICKS;
    s_f120.switches++;
}

static void flash120_af_arm_tables(void);

static int flash120_afon_key_cb(void *ctx, const S5KeyEvent *ev) {
    (void)ctx;
    if (!ev || s_fps_mode != FPS_MODE_AF_ONLY_120)
        return S5_KEY_PASS;
    if (ev->ev_flags & S5_KEY_EV_RELEASE) {
        s_f120.af_key_held = 0u;
    } else if (ev->ev_flags & S5_KEY_EV_PRESS) {
        s_f120.af_key_held = 1u;
        flash120_af_arm_tables();
    }
    return S5_KEY_PASS;
}

static void flash120_afon_key_sync(int enable) {
    if (!s_api ||
        s_api->struct_size < (uint32_t)(offsetof(S5CoreApi, key_unregister) + sizeof(s_api->key_unregister)) ||
        !s_api->key_register || !s_api->key_unregister)
        return;

    if (!enable) {
        if (s_id_f120_afon != S5_KEY_INVALID_HANDLE) {
            (void)s_api->key_unregister(s_id_f120_afon);
            s_id_f120_afon = S5_KEY_INVALID_HANDLE;
        }
        s_f120.af_key_held = 0u;
        return;
    }

    if (s_id_f120_afon == S5_KEY_INVALID_HANDLE) {
        S5KeyHookSpec spec;
        uint8_t *p = (uint8_t *)&spec;
        for (uint32_t i = 0u; i < sizeof(spec); ++i) p[i] = 0u;
        spec.plugin_fourcc = FOURCC_FLSH;
        spec.key_id        = S5_KEY_ID_AF_ON;
        spec.ev_mask       = S5_KEY_EV_PRESS | S5_KEY_EV_RELEASE;
        spec.scope_mask    = S5_KEY_SCOPE_LIVEVIEW;
        spec.on_key        = flash120_afon_key_cb;
        s_id_f120_afon = s_api->key_register(&spec);
    }
}

static int flash120_af_is_engaged(void) {
    if ((*(const volatile uint16_t *)(uintptr_t)ADDR_FN2_SHUTTER & 0x0001u) != 0u)
        return 1;
    if (s_f120.af_key_held != 0u)
        return 1;
    const volatile uint32_t *req = (const volatile uint32_t *)(uintptr_t)ADDR_REQ_SLOTS;
    if (req[4] != 0u || req[5] != 0u || req[6] != 0u || req[7] != 0u)
        return 1;
    if (*(const volatile uint8_t *)(uintptr_t)(ADDR_DFD_CTRL + 0x03u) != 0u ||
        *(const volatile uint32_t *)(uintptr_t)(ADDR_DFD_CTRL + 0x18u) != 0u)
        return 1;
    return 0;
}

static int sensor_arbiter_idle_slot0(void) {
    if (*(const volatile uint32_t *)(uintptr_t)ADDR_ARB_STATE != 0u)
        return 0;
    const volatile uint32_t *req = (const volatile uint32_t *)(uintptr_t)ADDR_REQ_SLOTS;
    for (uint32_t i = 1u; i < 20u; ++i) {
        if (req[i] != 0u)
            return 0;
    }
    return 1;
}

/* Arm TBL0+TBL18 to 120fps without forcing an immediate req[0]=2 sensor interruption!
 * In AF-S/AF-C, Panasonic's own DFD exit natively lands on TBL0 (120fps) with zero extra nudge.
 * In MF / locked-AF, flash120_af_tick_c() nudges req[0]=2 only after steady S1/AF-ON hold
 * (~110ms) with S2 & TTL pre-flash confirmed idle — eliminating S1->S2 mid-preflash blowout! */
static void flash120_af_arm_tables(void) {
    s_f120.af_hold_ticks = F120_AF_HOLD_TICKS;
    if (flash120_capture_busy())
        return;
    if (*(const volatile uint32_t *)(uintptr_t)ADDR_ARB_STATE != 0u)
        return;
    if (mem_read_u32(VA_TBL0 + 0x08u) != 2u ||
        mem_read_u32(VA_TBL0 + 0x0Cu) != 120u ||
        mem_read_u32(VA_TBL0 + 0x10u) != 0x08AAC04Cu ||
        mem_read_u32(VA_TBL18 + 0x0Cu) != 120u ||
        mem_read_u32(VA_TBL18 + 0x10u) != 0x08AAC1D8u) {
        sensor_tables_write_120();
        s_f120.pending_nudge = 1u;
        s_f120.nudge_cd      = 0u;
    }
    s_f120.active = 1u;
}

static void flash120_af_tick_c(void) {
    if (s_f120.nudge_cd > 0u)
        s_f120.nudge_cd--;

    if (flash120_capture_busy()) {
        /* Capture/TTL pre-flash or S2 in flight: keep hold alive, NEVER touch TBL0 or nudge! */
        s_f120.af_hold_ticks  = F120_AF_HOLD_TICKS;
        s_f120.af_press_ticks = 0u;
        return;
    }

    if (flash120_af_is_engaged()) {
        flash120_af_arm_tables();
        if (s_f120.af_press_ticks < F120_MF_NUDGE_DELAY_TICKS)
            s_f120.af_press_ticks++;
        if (s_f120.af_press_ticks >= F120_MF_NUDGE_DELAY_TICKS &&
            s_f120.pending_nudge && s_f120.nudge_cd == 0u) {
            sensor_try_nudge_req0(120u);
        }
        return;
    }

    s_f120.af_press_ticks = 0u;

    if (s_f120.af_hold_ticks > 0u) {
        s_f120.af_hold_ticks--;
        return;
    }

    /* Idle & hold grace expired: only rewrite TBL0 back to stock 60fps once arbiter is 100% idle
     * on slot 0 (zero torn-table reads across Core 0/1/2 during sensor mode transitions!). */
    if (!sensor_arbiter_idle_slot0())
        return;
    if (mem_read_u32(VA_TBL0 + 0x08u) != 0u ||
        mem_read_u32(VA_TBL0 + 0x0Cu) != 60u ||
        mem_read_u32(VA_TBL0 + 0x10u) != 0x08AAC02Bu ||
        mem_read_u32(VA_TBL18 + 0x0Cu) != 120u ||
        mem_read_u32(VA_TBL18 + 0x10u) != 0x08AAC1D8u) {
        sensor_tables_write_af120();
        s_f120.pending_nudge = 1u;
        s_f120.nudge_cd      = 0u;
    }
    s_f120.active = 2u;
    if (s_f120.pending_nudge && s_f120.nudge_cd == 0u)
        sensor_try_nudge_req0(60u);
}

static void flash120_on_packet_c(void) __asm__("flash120_on_packet_c_sym") __attribute__((used));
static void flash120_on_packet_c(void) {
    s_f120.hits++;
    uint16_t ui_cmd = *(const volatile uint16_t *)(uintptr_t)ADDR_UI_FLASH_CMD;
    s_f120.last_ui_cmd = (uint32_t)ui_cmd;

    uint32_t target_fps;
    if ((ui_cmd & 0xFFu) > 4u) {
        if (mem_read_u32(VA_TBL0 + 0x0Cu) != 120u || mem_read_u32(VA_TBL18 + 0x0Cu) != 120u) {
            sensor_tables_write_120();
            s_f120.pending_nudge = 1u;
        }
        s_f120.active = 1u;
        target_fps = 120u;
    } else {
        if (mem_read_u32(VA_TBL0 + 0x0Cu) != 60u || mem_read_u32(VA_TBL18 + 0x0Cu) != 60u) {
            sensor_tables_write_60();
            s_f120.pending_nudge = 1u;
        }
        s_f120.active = 0u;
        target_fps = 60u;
    }

    if (s_f120.pending_nudge)
        sensor_try_nudge_req0(target_fps);
}

/* Hook @ 0x06805A5E (patched via BL with 3-step 0xE000 staged write).
 * Executes displaced `strb.w r0, [r4, #0x1a2]`, preserves ALL regs & APSR! */
__attribute__((naked, used))
static void flash120_tramp(void) {
    __asm__ volatile(
        "strb.w r0, [r4, #0x1a2]\n\t"
        "push.w {r0, r1, r2, r3, r6, r7, ip, lr}\n\t"
        "mrs    r6, APSR\n\t"
        "bl     flash120_on_packet_c_sym\n\t"
        "msr    APSR_nzcvq, r6\n\t"
        "pop.w  {r0, r1, r2, r3, r6, r7, ip, pc}\n\t"
    );
}

static int fps_policy_apply(int32_t mode) {
    if (mode < FPS_MODE_STOCK60 || mode > FPS_MODE_AF_ONLY_120)
        return 0;

    uint32_t bl_f120 = encode_thumb_branch(VA_FLASH120_HOOK, (uint32_t)(uintptr_t)flash120_tramp, 1);
    if (!bl_f120) {
        s_guard_err_mask |= 2u;
        return 0;
    }
    uint16_t p_hw1 = (uint16_t)(bl_f120 & 0xFFFFu);
    uint16_t p_hw2 = (uint16_t)(bl_f120 >> 16);
    uint16_t o_hw1 = 0xF884u, o_hw2 = 0x01A2u; /* strb.w r0, [r4, #0x1a2] */

    if (mode == FPS_MODE_STOCK60) {
        s_f120.af_key_held    = 0u;
        s_f120.af_hold_ticks  = 0u;
        s_f120.af_press_ticks = 0u;
        s_f120.nudge_cd       = 0u;
        flash120_afon_key_sync(0);
        (void)flash120_dfd_hook_sync(0);
        (void)shared_input_hooks_sync(2u);
        if (!patch_staged_u32(VA_FLASH120_HOOK, 0xE000u, o_hw1, o_hw2, p_hw1, p_hw2, o_hw1, o_hw2)) {
            s_guard_err_mask |= 2u;
            return 0;
        }
        s_f120.hook_installed = 0u;
        s_f120.pending_nudge  = 0u;
        s_f120.active         = 0u;
        sensor_tables_write_60();
        return 1;
    }

    int had_dfd_hook = (s_id_f120_dfd != S5_HOOK_INVALID_ID);
    if (!flash120_dfd_hook_sync(1))
        return 0;

    if (mode == FPS_MODE_LOCK_EVF120) {
        /* Unhook auto-detector & AF-only input hooks (if Fn2 off), then lock EVF120 tables */
        if (!patch_staged_u32(VA_FLASH120_HOOK, 0xE000u, o_hw1, o_hw2, p_hw1, p_hw2, o_hw1, o_hw2)) {
            if (!had_dfd_hook)
                (void)flash120_dfd_hook_sync(0);
            s_guard_err_mask |= 2u;
            return 0;
        }
        s_f120.af_key_held    = 0u;
        s_f120.af_hold_ticks  = 0u;
        s_f120.af_press_ticks = 0u;
        s_f120.nudge_cd       = 0u;
        flash120_afon_key_sync(0);
        (void)shared_input_hooks_sync(2u);
        s_f120.hook_installed = 0u;
        s_f120.active         = 1u;
        sensor_tables_write_120();
        s_f120.pending_nudge  = 1u;
        sensor_try_nudge_req0(120u);
        return 1;
    }

    if (mode == FPS_MODE_AF_ONLY_120) {
        /* Dynamic AF-only 120fps: idle TBL0 stays at stock 60fps; half-press/AF-ON/DFD
         * elevates TBL0+TBL18 to 120fps through shutter capture, then returns to 60fps. */
        if (!patch_staged_u32(VA_FLASH120_HOOK, 0xE000u, o_hw1, o_hw2, p_hw1, p_hw2, o_hw1, o_hw2)) {
            if (!had_dfd_hook)
                (void)flash120_dfd_hook_sync(0);
            s_guard_err_mask |= 2u;
            return 0;
        }
        if (!shared_input_hooks_sync(2u)) {
            if (!had_dfd_hook)
                (void)flash120_dfd_hook_sync(0);
            return 0;
        }
        flash120_afon_key_sync(1);
        s_f120.hook_installed = 0u;
        s_f120.af_key_held    = 0u;
        s_f120.af_hold_ticks  = 0u;
        s_f120.af_press_ticks = 0u;
        s_f120.nudge_cd       = 0u;
        s_f120.active         = 2u;
        sensor_tables_write_af120();
        s_f120.pending_nudge  = 1u;
        sensor_try_nudge_req0(60u);
        return 1;
    }

    /* Auto 120fps on flash (EVF120) */
    s_f120.active         = 0xFFu;
    s_f120.pending_nudge  = 0u;
    s_f120.af_key_held    = 0u;
    s_f120.af_hold_ticks  = 0u;
    s_f120.af_press_ticks = 0u;
    s_f120.nudge_cd       = 0u;
    if (!patch_staged_u32(VA_FLASH120_HOOK, 0xE000u, o_hw1, o_hw2, p_hw1, p_hw2, p_hw1, p_hw2)) {
        if (!had_dfd_hook)
            (void)flash120_dfd_hook_sync(0);
        s_guard_err_mask |= 2u;
        return 0;
    }
    flash120_afon_key_sync(0);
    (void)shared_input_hooks_sync(2u);
    s_f120.hook_installed = 1u;
    /* Evaluate current flash mount state immediately */
    flash120_on_packet_c();
    return 1;
}

/* ============================================================================
 * MODULE 3: MBURST v1.4 (Manual H-Burst) + TTL Fast Burst (1st-Shot Reuse)
 * ============================================================================ */

static int mb_is_m_ready(void) {
    if (!s_mburst_en) {
        s_mb_fail = 1u;
        return 0;
    }
    uint8_t rdy = *(const volatile uint8_t *)(uintptr_t)(ADDR_MB_FL_BASE + 0x233u);
    if (rdy == 0u) {
        s_mb_fail = 2u;
        return 0;
    }
    uint8_t mode = *(const volatile uint8_t *)(uintptr_t)(ADDR_MB_FL_BASE + 0x22Bu);
    if (mode != 3u) { /* 3 = Manual flash mode */
        s_mb_fail = 3u;
        return 0;
    }
    uint16_t diag = *(const volatile uint16_t *)(uintptr_t)ADDR_MB_DIAG_HNDL;
    if (diag != 0x000Cu) {
        s_mb_fail = 4u;
        return 0;
    }
    uint32_t pulse = *(const volatile uint32_t *)(uintptr_t)(ADDR_MB_FIRE_CFG + 0x18u);
    if (pulse == 0u) {
        s_mb_fail = 5u;
        return 0;
    }
    s_mb_fail = 0u;
    return 1;
}

static uint8_t tb_eval_eligible_code(void) {
    if (!s_ttl_burst_en) return 1u;
    uint8_t rdy = *(const volatile uint8_t *)(uintptr_t)(ADDR_MB_FL_BASE + 0x233u);
    if (rdy == 0u) return 2u;
    uint8_t mode = *(const volatile uint8_t *)(uintptr_t)(ADDR_MB_FL_BASE + 0x22Bu);
    if (mode != 0u) return 3u; /* 0 = TTL mode */
    uint16_t diag = *(const volatile uint16_t *)(uintptr_t)ADDR_MB_DIAG_HNDL;
    if (diag != 0x000Bu && diag != 0x000Cu) return 4u;
    uint8_t drv = *(const volatile uint8_t *)(uintptr_t)ADDR_TB_DRIVE_MODE;
    if (drv != 1u && drv != 2u && drv != 6u) return 5u; /* Mechanical Burst H/M/L only */
    uint8_t rc = *(const volatile uint8_t *)(uintptr_t)(ADDR_TB_HOTSHOE + 0x15u);
    if ((rc >> 6) != 0u) return 7u; /* Wireless RC uses 55 09 -> stock pass-through */
    uint32_t pulse = *(const volatile uint32_t *)(uintptr_t)(ADDR_MB_FIRE_CFG + 0x18u);
    if (pulse == 0u) return 8u;
    return 0u;
}

static int tb_is_ttl_eligible(void) {
    uint8_t code = tb_eval_eligible_code();
    if (code != 0u) {
        s_tb.last_fail = code;
        return 0;
    }
    if (s_tb.last_fail != 6u)
        s_tb.last_fail = 0u;
    return 1;
}

static void tb_unlock(void) {
    s_tb.locked        = 0u;
    s_tb.tx_sent_frame = 0u;
}

static int tb_is_locked(void) {
    if (!s_tb.locked)
        return 0;
    if (!tb_is_ttl_eligible()) {
        tb_unlock();
        return 0;
    }
    /* 0x066C19E2 is an SP804 32-bit DOWN-counter (54/32 MHz): elapsed = prev - now!
     * Note: do NOT unlock on bact==0 inside in-flight pipeline hooks, because the tail
     * overlapped shot is still in flight after shutter release and must reuse Shot 1
     * power instead of falling into State 8 without LiveView (ae_err=0x18 blowout!). */
    uint32_t now = ((uint32_t (*)(void))(uintptr_t)FN_TB_HW_CLOCK)();
    if ((uint32_t)(s_tb.last_shot_ts - now) > TB_LOCK_TIMEOUT_TICKS) {
        tb_unlock();
        return 0;
    }
    return 1;
}

static int tb_resend_cached_power(void) {
    *(volatile uint8_t *)(uintptr_t)ADDR_TB_PWR_BYTE = s_tb.cached_pwr_byte;
    const volatile uint8_t *uc = (const volatile uint8_t *)(uintptr_t)ADDR_TB_UART_CTRL;
    if (uc[1] == 2u && uc[0] != 2u) {
        if (s_tb.cached_cap_b0 != 0u)
            ((void (*)(void))(uintptr_t)FN_TB_UART_TX_CMD0A)();
        else
            ((void (*)(void))(uintptr_t)FN_TB_UART_TX_CMD03)();
        s_tb.tx_hits++;
        return 1;
    }
    return 0;
}

static int tb_pipeline_idle(void) {
    return (*(const volatile uint8_t *)(uintptr_t)ADDR_TB_BURST_ACTIVE == 0u) &&
           (*(const volatile uint32_t *)(uintptr_t)ADDR_TB_CAP_SEQ_STATE == 3u) &&
           (*(const volatile uint32_t *)(uintptr_t)ADDR_TB_BURST_LV_MODE != 2u);
}

static uint32_t mb_hook_capmode_1(uint32_t r0, uint32_t r1, uint32_t r2, uint32_t r3) {
    if (mb_is_m_ready()) {
        s_mb.cap_hits++;
        return 5u;
    }
    if (tb_is_ttl_eligible()) {
        if (tb_pipeline_idle())
            tb_unlock();
        return 5u;
    }
    return s_next_mb[0] ? s_next_mb[0](r0, r1, r2, r3) : 0u;
}

static uint32_t mb_hook_capmode_2(uint32_t r0, uint32_t r1, uint32_t r2, uint32_t r3) {
    if (mb_is_m_ready()) {
        s_mb.cap_hits++;
        return 5u;
    }
    if (tb_is_ttl_eligible()) {
        if (tb_pipeline_idle())
            tb_unlock();
        return 5u;
    }
    return s_next_mb[1] ? s_next_mb[1](r0, r1, r2, r3) : 0u;
}

static uint32_t mb_hook_upper_gate(uint32_t r0, uint32_t r1, uint32_t r2, uint32_t r3) {
    if (mb_is_m_ready()) {
        s_mb.upper_hits++;
        return 0u;
    }
    if (tb_is_locked() && *(const volatile uint8_t *)(uintptr_t)ADDR_TB_BURST_ACTIVE != 0u)
        return 0u;
    return s_next_mb[2] ? s_next_mb[2](r0, r1, r2, r3) : 0u;
}

static uint32_t mb_hook_burst_lv_gate(uint32_t r0, uint32_t r1, uint32_t r2, uint32_t r3) {
    if (mb_is_m_ready()) {
        s_mb.burst_lv_hits++;
        return 0u;
    }
    if (tb_is_ttl_eligible() && s_tb.last_fail != 6u)
        return 0u;
    return s_next_mb[3] ? s_next_mb[3](r0, r1, r2, r3) : 0u;
}

static uint32_t mb_hook_lv_gate(uint32_t r0, uint32_t r1, uint32_t r2, uint32_t r3) {
    if (mb_is_m_ready()) {
        s_mb.lv_hits++;
        return 0u;
    }
    if (tb_is_locked())
        return 0u;
    return s_next_mb[4] ? s_next_mb[4](r0, r1, r2, r3) : 0u;
}

static uint32_t mb_hook_overlap_skip(uint32_t r0, uint32_t r1, uint32_t r2, uint32_t r3) {
    uint32_t bit = 1u << (s_mb.ring_idx & 7u);
    if (r0 != 0u)
        s_mb.who_mask |= (uint8_t)bit;
    else
        s_mb.who_mask &= (uint8_t)~bit;

    if (mb_is_m_ready()) {
        s_mb.skip_hits++;
        return 0u;
    }
    if (tb_is_locked()) {
        if (tb_resend_cached_power())
            s_tb.tx_sent_frame = 1u;
        return 0u;
    }
    return s_next_mb[5] ? s_next_mb[5](r0, r1, r2, r3) : 0u;
}

static uint32_t mb_hook_seq_skip(uint32_t r0, uint32_t r1, uint32_t r2, uint32_t r3) {
    if (mb_is_m_ready()) {
        s_mb.seq_hits++;
        return 0u;
    }
    if (tb_is_locked()) {
        if (tb_resend_cached_power())
            s_tb.tx_sent_frame = 1u;
        return 0u;
    }
    return s_next_mb[6] ? s_next_mb[6](r0, r1, r2, r3) : 0u;
}

static uint32_t mb_hook_arm_hook(uint32_t r0, uint32_t r1, uint32_t r2, uint32_t r3) {
    volatile uint8_t *fl = (volatile uint8_t *)(uintptr_t)ADDR_MB_FL_BASE;
    uint32_t now_ts      = ((uint32_t (*)(void))(uintptr_t)FN_TB_HW_CLOCK)();
    uint8_t  bact        = *(const volatile uint8_t *)(uintptr_t)ADDR_TB_BURST_ACTIVE;
    s_tb.ts_ring[s_tb.ts_idx & 7u] = now_ts;
    s_tb.ts_idx++;
    s_tb.last_bact       = bact;
    s_mb.last_mode       = fl[0x22Bu];
    s_mb.last_rdy        = fl[0x233u];
    s_mb.last_arm_before = fl[0x232u];
    s_mb.shot_count++;

    if (mb_is_m_ready()) {
        fl[0x232u] = 1u; /* ARM_MAIN_FLASH = 1 */
        fl[0x231u] = 1u; /* done = 1 */
        fl[0x597u] = 1u; /* EXIF flash fired = 1 */
        s_mb.arm_hits++;
    } else if (tb_is_ttl_eligible()) {
        if (!tb_is_locked()) {
            /* Shot 1: real TTL State 8 metering just completed; lock result for Shot 2..N */
            uint8_t arm_now  = fl[0x232u];
            uint8_t hss_cfg  = *(const volatile uint8_t *)(uintptr_t)(ADDR_MB_FIRE_CFG + 0x06u);
            uint8_t pwr_byte = *(const volatile uint8_t *)(uintptr_t)ADDR_TB_PWR_BYTE;

            if (hss_cfg != 0u || (pwr_byte & 1u) != 0u) {
                s_tb.last_fail = 6u; /* HSS -> stay stock */
                tb_unlock();
            } else {
                s_tb.last_fail = 0u;
                if (arm_now != 0u && bact != 0u) {
                    s_tb.cached_pwr_byte = pwr_byte;
                    s_tb.cached_cap_b0   = (*(const volatile uint8_t *)(uintptr_t)(ADDR_TB_HOTSHOE + 0x12u)) & 1u;
                    s_tb.cached_sent_pwr = *(const volatile uint16_t *)(uintptr_t)ADDR_TB_DIAG_PWR;
                    s_tb.last_shot_ts    = now_ts;
                    s_tb.burst_shots     = 1u;
                    s_tb.tx_sent_frame   = 0u;
                    s_tb.locked          = 1u;
                    s_tb.shot1_locks++;
                }
            }
        } else {
            /* Shot 2..N: reuse Shot 1 TTL power and re-arm hardware X-sync */
            if (!s_tb.tx_sent_frame)
                (void)tb_resend_cached_power();
            s_tb.tx_sent_frame = 0u;
            s_tb.last_shot_ts  = now_ts;
            s_tb.burst_shots++;
            s_tb.reuse_hits++;
            fl[0x232u] = 1u; /* ARM_MAIN_FLASH = 1 */
            fl[0x231u] = 1u; /* done = 1 */
            fl[0x597u] = 1u; /* EXIF flash fired = 1 */
            /* Do NOT unlock here even if bact==0: S5 H-burst pipeline can have 2 queued
             * tail shots in flight after finger lift; unlock happens once pipeline drains! */
        }
    }
    s_mb.ring_idx++;
    return s_next_mb[7] ? s_next_mb[7](r0, r1, r2, r3) : 0u;
}

static uint32_t mb_hook_uart_poll(uint32_t r0, uint32_t r1, uint32_t r2, uint32_t r3) {
    if (s_tb.locked) {
        /* Unlock ONLY once burst stopped, sequencer returned to idle (3), no-LV mode exited,
         * AND sensor arbiter returned to idle LiveView (0) — guaranteeing zero tail-shot blowout! */
        if (tb_pipeline_idle() &&
            *(const volatile uint32_t *)(uintptr_t)ADDR_ARB_STATE == 0u) {
            tb_unlock();
        } else if (tb_is_locked()) {
            return 0u; /* Suppress 0x82/0x87 background polling mid-burst to avoid UART3 collision */
        }
    }
    return s_next_ttl_uart ? s_next_ttl_uart(r0, r1, r2, r3) : 0u;
}

static int burst_hooks_sync(void) {
    static const uint32_t MB_SITES[8] = {
        VA_MB_CAPMODE_1, VA_MB_CAPMODE_2, VA_MB_UPPER_GATE, VA_MB_BURST_LV_GATE,
        VA_MB_LV_GATE, VA_MB_OVERLAP_SKIP, VA_MB_SEQ_SKIP, VA_MB_ARM_HOOK,
    };
    static mb_fn4_t const MB_FNS[8] = {
        mb_hook_capmode_1, mb_hook_capmode_2, mb_hook_upper_gate, mb_hook_burst_lv_gate,
        mb_hook_lv_gate, mb_hook_overlap_skip, mb_hook_seq_skip, mb_hook_arm_hook,
    };

    if (!s_api)
        return 0;

    int need_mb   = (s_mburst_en != 0 || s_ttl_burst_en != 0);
    int need_uart = (s_ttl_burst_en != 0);

    if (!need_uart) {
        tb_unlock();
        s_tb.last_fail = 0u;
        if (s_id_ttl_uart != S5_HOOK_INVALID_ID) {
            (void)s_api->hook_remove(s_id_ttl_uart);
            s_id_ttl_uart   = S5_HOOK_INVALID_ID;
            s_next_ttl_uart = 0;
        }
        s_tb.uart_hooked = 0u;
    }

    if (!need_mb) {
        for (uint32_t i = 0u; i < 8u; ++i) {
            if (s_id_mb[i] != S5_HOOK_INVALID_ID) {
                (void)s_api->hook_remove(s_id_mb[i]);
                s_id_mb[i] = S5_HOOK_INVALID_ID;
                s_next_mb[i] = 0;
            }
        }
        s_mb.hooks_installed = 0u;
        return 1;
    }

    if (!s_mb.hooks_installed) {
        for (uint32_t i = 0u; i < 8u; ++i) {
            if (s_api->hook_bl(MB_SITES[i], (void *)MB_FNS[i],
                               &s_id_mb[i], (void **)&s_next_mb[i]) != S5_HOOK_OK) {
                for (uint32_t j = 0u; j < i; ++j) {
                    (void)s_api->hook_remove(s_id_mb[j]);
                    s_id_mb[j] = S5_HOOK_INVALID_ID;
                    s_next_mb[j] = 0;
                }
                s_guard_err_mask |= 4u;
                return 0;
            }
        }
        s_mb.hooks_installed = 1u;
    }

    if (need_uart && !s_tb.uart_hooked) {
        if (s_api->hook_bl(VA_TB_UART_POLL, (void *)mb_hook_uart_poll,
                           &s_id_ttl_uart, (void **)&s_next_ttl_uart) != S5_HOOK_OK) {
            if (!s_mburst_en) {
                for (uint32_t i = 0u; i < 8u; ++i) {
                    (void)s_api->hook_remove(s_id_mb[i]);
                    s_id_mb[i] = S5_HOOK_INVALID_ID;
                    s_next_mb[i] = 0;
                }
                s_mb.hooks_installed = 0u;
            }
            s_guard_err_mask |= 4u;
            return 0;
        }
        s_tb.uart_hooked = 1u;
    }
    return 1;
}

/* ============================================================================
 * MODULE 4: Fn2 Ambient Exposure Live Preview (Zero 0x8F301014 / Zero 0x8637xxxx)
 * ============================================================================ */

static void fn2_publish(void) {
    s_fn2.publish_count++;
    ((void (*)(void))(uintptr_t)FN_FN2_PUBLISH)();
}

static void fn2_dispatch_tick_c(void) __asm__("fn2_dispatch_tick_c_sym") __attribute__((used));
static void fn2_dispatch_tick_c(void) {
    if (s_fps_mode == FPS_MODE_AF_ONLY_120)
        flash120_af_tick_c();
    if (!s_fn2_en)
        return;

    s_fn2.tick_count++;

    uint16_t fn2_key = *(const volatile uint16_t *)(uintptr_t)ADDR_FN2_KEY;
    if (fn2_key != 0u) {
        if (s_fn2.prev_fn2 == 0u) {
            s_fn2.prev_fn2 = 1u;
            /* Never hijack Fn2 while Luminol UI, Panasonic menu, or Playback is active */
            if (s_api && s_api->ui_is_open && s_api->ui_is_open())
                return;
            if (s_api &&
                s_api->struct_size >= (uint32_t)(offsetof(S5CoreApi, is_live_shooting_view) +
                                                 sizeof(s_api->is_live_shooting_view)) &&
                s_api->is_live_shooting_view && !s_api->is_live_shooting_view())
                return;
            s_fn2.fn2_edges++;
            if (s_fn2.phase != 0u) {
                s_fn2.phase         = 0u;
                s_fn2.ticks         = 0u;
                s_fn2.iso_ui_open   = 0u;
                s_fn2.shutter_abort = 0u;
                fn2_publish();
                return;
            }
            s_fn2.last_iso      = *(const volatile uint16_t *)(uintptr_t)ADDR_FN2_APPLIED_ISO;
            s_fn2.phase         = 1u;
            s_fn2.ticks         = 0u;
            s_fn2.iso_ui_open   = 0u;
            s_fn2.shutter_abort = 0u;
            fn2_publish();
            return;
        }
    } else {
        s_fn2.prev_fn2 = 0u;
    }

    uint8_t phase = s_fn2.phase;
    if (phase == 0u)
        return;

    uint16_t shutter = *(const volatile uint16_t *)(uintptr_t)ADDR_FN2_SHUTTER;
    if (shutter & 0x0001u) s_fn2.half_presses++;
    if (shutter & 0x0100u) s_fn2.full_presses++;
    if (shutter & 0x0101u) {
        s_fn2.phase         = 0u;
        s_fn2.ticks         = 0u;
        s_fn2.iso_ui_open   = 0u;
        s_fn2.shutter_abort = 0u;
        fn2_publish();
        return;
    }

    uint8_t flash_en = *(const volatile uint8_t *)(uintptr_t)ADDR_FN2_FLASH_EN;
    if (phase == 1u) {
        if (flash_en != 0u) return;
        if (s_fn2.prev_fn2 != 0u) return;
        if (*(const volatile uint8_t *)(uintptr_t)(ADDR_FN2_PKT_BASE + 4u) != 5u) return;
        if ((*(const volatile uint8_t *)(uintptr_t)ADDR_FN2_MAILBOX & 1u) != 0u) return;
        s_fn2.ticks++;
        if (s_fn2.ticks >= 15u) {
            s_fn2.phase = 2u;
            s_fn2.ticks = 0u;
        }
        return;
    }

    /* phase == 2 (armed ambient preview) */
    uint16_t scr = *(const volatile uint16_t *)(uintptr_t)ADDR_FN2_UI_SCREEN_ID;
    if (scr == FN2_UI_SCREEN_ISO && !s_fn2.shutter_abort) {
        uint32_t tc = s_fn2.tick_count;
        s_fn2.iso_ui_open = 1u;
        s_fn2.adj_tick    = tc ? tc : 1u;
    } else if (s_fn2.iso_ui_open) {
        /* Just exited ISO screen (SET / ISO / touch / timeout): hold brief window for exit packet */
        s_fn2.iso_ui_open = 0u;
        if (!s_fn2.shutter_abort) {
            uint32_t tc = s_fn2.tick_count;
            s_fn2.adj_tick = tc ? tc : 1u;
        }
    }

    uint16_t cur_iso = *(const volatile uint16_t *)(uintptr_t)ADDR_FN2_APPLIED_ISO;
    if (cur_iso != s_fn2.last_iso) {
        s_fn2.last_iso = cur_iso;
        s_fn2.phase    = 1u;
        s_fn2.ticks    = 14u;
        fn2_publish();
        return;
    }
    if (flash_en == 0u) {
        s_fn2.ticks = 0u;
        return;
    }
    s_fn2.ticks++;
    if (s_fn2.ticks >= 12u) {
        s_fn2.phase         = 0u;
        s_fn2.ticks         = 0u;
        s_fn2.iso_ui_open   = 0u;
        s_fn2.shutter_abort = 0u;
    }
}

static void fn2_phys_main_hook(const uint32_t *pkt) {
    if (pkt && s_fps_mode == FPS_MODE_AF_ONLY_120) {
        /* Self-heal AF-ON held state from live hardware level on every key packet so
         * releasing AF-ON during capture blackout or UI overlay can never latch af_key_held=1. */
        s_f120.af_key_held = (pkt[0] & F120_KEY_AF_ON_MASK) ? 1u : 0u;
        /* Arm TBL0+TBL18=120fps on S1 / AF-ON press ONLY when S2 (full-press) is NOT active.
         * Never force req[0]=2 here — prevents 60->120 mid-preflash switch (ae_err=0x18 blowout)! */
        if (((pkt[0] | pkt[1]) & F120_KEY_S2_MASK) == 0u &&
            (pkt[1] & (F120_KEY_S1_MASK | F120_KEY_AF_ON_MASK)) != 0u) {
            flash120_af_arm_tables();
        }
    }
    if (pkt && s_fn2_en && s_fn2.phase != 0u) {
        /* Immediate shutter priority: never let ISO-key/screen window override a shutter packet! */
        if (((pkt[0] | pkt[1]) & FN2_KEY_SHUTTER_MASK) != 0u) {
            s_fn2.shutter_abort = 1u;
            s_fn2.adj_tick      = 0u;
        } else if (s_fn2.phase == 2u && !s_fn2.shutter_abort) {
            uint32_t b0_ev = pkt[1] | pkt[2] | pkt[3];
            if (b0_ev & FN2_KEY_ISO_MASK) {
                /* KEY_ISO arrives BEFORE the first ISO-open settings packet & BEFORE 0x08A9288C->0x1075 */
                uint32_t tc = s_fn2.tick_count;
                s_fn2.adj_tick = tc ? tc : 1u;
            }
        }
    }
    if (s_next_fn2_phys)
        s_next_fn2_phys(pkt);
}

static uint32_t fn2_settings_c(uint32_t mode_r0, uint32_t pkt_r4, uint32_t sl_reg) __asm__("fn2_settings_c_sym") __attribute__((used));
static uint32_t fn2_settings_c(uint32_t mode_r0, uint32_t pkt_r4, uint32_t sl_reg) {
    if (s_fn2.sender_state == 0u)
        s_fn2.sender_state = 1u;

    if (mode_r0 != 6u && mode_r0 != 0x0Fu)
        return mode_r0;
    if ((pkt_r4 & 0x7FFFFFFFu) != ADDR_FN2_PKT_BASE)
        return mode_r0;
    if (*(const volatile uint16_t *)(uintptr_t)ADDR_FN2_SHUTTER != 0u)
        return mode_r0;
    if (s_fn2.shutter_abort != 0u)
        return mode_r0;

    uint8_t phase = s_fn2.phase;
    if (phase != 1u && phase != 2u)
        return mode_r0;

    uint32_t d0 = *(const volatile uint16_t *)(uintptr_t)(ADDR_FN2_DIALS + 0u);
    uint32_t d1 = *(const volatile uint16_t *)(uintptr_t)(ADDR_FN2_DIALS + 2u);
    uint32_t dials = d0 | (d1 << 16);

    if (phase == 1u) {
        s_fn2.last_dials = dials;
    } else {
        if (dials != s_fn2.last_dials) {
            uint32_t tc = s_fn2.tick_count;
            s_fn2.last_dials = dials;
            s_fn2.adj_tick   = tc ? tc : 1u;
        } else {
            uint32_t sl_obj = *(const volatile uint32_t *)(uintptr_t)(sl_reg + 0x484u);
            uint8_t iso_sel = sl_obj ? *(const volatile uint8_t *)(uintptr_t)(sl_obj + 0x18Au) : 0u;
            uint8_t pkt_iso = *(const volatile uint8_t *)(uintptr_t)(pkt_r4 + 0x19u);
            if (iso_sel != pkt_iso) {
                uint32_t tc = s_fn2.tick_count;
                s_fn2.last_iso_sel = iso_sel;
                s_fn2.adj_tick     = tc ? tc : 1u;
            } else if (*(const volatile uint16_t *)(uintptr_t)ADDR_FN2_UI_SCREEN_ID == FN2_UI_SCREEN_ISO) {
                uint32_t tc = s_fn2.tick_count;
                s_fn2.adj_tick = tc ? tc : 1u;
            } else {
                uint32_t adj = s_fn2.adj_tick;
                if (adj == 0u || (uint32_t)(s_fn2.tick_count - adj) >= 15u)
                    return mode_r0;
            }
        }
    }

    if (s_fn2.last_orig_mode != (uint16_t)mode_r0)
        s_fn2.last_orig_mode = (uint16_t)mode_r0;
    if (s_fn2.sender_state != 2u)
        s_fn2.sender_state = 2u;
    return 5u;
}

/* Inline hook trampoline @ 0x066B1244 (chained via api->hook_inline) */
__attribute__((naked, used))
static void fn2_dispatch_tramp(void) {
    __asm__ volatile(
        "push.w {r0, r1, r2, r3, r6, r7, ip, lr}\n\t"
        "bl     fn2_dispatch_tick_c_sym\n\t"
        "pop.w  {r0, r1, r2, r3, r6, r7, ip, lr}\n\t"
        "ldr    ip, 1f\n\t"
        "ldr    ip, [ip]\n\t"
        "bx     ip\n\t"
        ".balign 4\n\t"
        "1: .word s_next_fn2_disp_sym\n\t"
    );
}

/* Settings packet hook trampoline @ 0x06805A4C (3-step 0xE001 staged B.W).
 * Executes displaced `ldrb.w r0, [r5, #0xa84]`, preserves r1-r12, lr, APSR! */
__attribute__((naked, used))
static void fn2_settings_tramp(void) {
    __asm__ volatile(
        "ldrb.w r0, [r5, #0xa84]\n\t"
        "push.w {r1, r2, r3, r6, r7, r8, ip, lr}\n\t"
        "mrs    r6, APSR\n\t"
        "mov    r1, r4\n\t"
        "mov    r2, sl\n\t"
        "bl     fn2_settings_c_sym\n\t"
        "msr    APSR_nzcvq, r6\n\t"
        "pop.w  {r1, r2, r3, r6, r7, r8, ip, lr}\n\t"
        ".balign 4\n\t"
        "ldr.w  pc, [pc, #0]\n\t"
        ".word  0x06805A51\n\t"
    );
}

static void fn2_reset_state(void) {
    s_fn2.prev_fn2       = 0u;
    s_fn2.phase          = 0u;
    s_fn2.ticks          = 0u;
    s_fn2.last_iso       = 0u;
    s_fn2.adj_tick       = 0u;
    s_fn2.last_dials     = 0u;
    s_fn2.last_iso_sel   = 0u;
    s_fn2.sender_state   = 0u;
    s_fn2.last_orig_mode = 0u;
    s_fn2.iso_ui_open    = 0u;
    s_fn2.shutter_abort  = 0u;
}

static int shared_input_hooks_sync(uint32_t err_bit) {
    if (!s_api)
        return 0;
    int need = (s_fn2_en != 0 || s_fps_mode == FPS_MODE_AF_ONLY_120);
    if (!need) {
        if (s_id_fn2_phys != S5_HOOK_INVALID_ID) {
            (void)s_api->hook_remove(s_id_fn2_phys);
            s_id_fn2_phys   = S5_HOOK_INVALID_ID;
            s_next_fn2_phys = 0;
        }
        s_fn2.phys_hooked = 0u;
        if (s_id_fn2_disp != S5_HOOK_INVALID_ID) {
            (void)s_api->hook_remove(s_id_fn2_disp);
            s_id_fn2_disp   = S5_HOOK_INVALID_ID;
            s_next_fn2_disp = 0;
        }
        s_fn2.disp_hooked = 0u;
        return 1;
    }

    int had_disp = (s_id_fn2_disp != S5_HOOK_INVALID_ID);
    if (!had_disp) {
        if (s_api->hook_inline(VA_FN2_DISPATCH_HOOK, (void *)fn2_dispatch_tramp,
                               &s_id_fn2_disp, &s_next_fn2_disp) != S5_HOOK_OK) {
            s_guard_err_mask |= err_bit;
            return 0;
        }
    }
    s_fn2.disp_hooked = 1u;

    if (s_id_fn2_phys == S5_HOOK_INVALID_ID) {
        if (s_api->hook_inline(VA_FN2_PHYS_DISP_MAIN, (void *)fn2_phys_main_hook,
                               &s_id_fn2_phys, (void **)&s_next_fn2_phys) != S5_HOOK_OK) {
            if (!had_disp) {
                (void)s_api->hook_remove(s_id_fn2_disp);
                s_id_fn2_disp   = S5_HOOK_INVALID_ID;
                s_next_fn2_disp = 0;
                s_fn2.disp_hooked = 0u;
            }
            s_guard_err_mask |= err_bit;
            return 0;
        }
    }
    s_fn2.phys_hooked = 1u;
    return 1;
}

static int fn2_apply(int32_t enable) {
    if (!s_api)
        return 0;
    if (mem_read_u32(VA_FN2_GATE6_GUARD) != 0x41F0E92Du) {
        s_guard_err_mask |= 8u;
        return 0;
    }

    uint32_t bw_set = encode_thumb_branch(VA_FN2_SETTINGS_HOOK, (uint32_t)(uintptr_t)fn2_settings_tramp, 0);
    if (!bw_set) {
        s_guard_err_mask |= 8u;
        return 0;
    }
    uint16_t o_hw1 = 0xF895u, o_hw2 = 0x0A84u; /* ldrb.w r0, [r5, #0xa84] */
    uint16_t p_hw1 = (uint16_t)(bw_set & 0xFFFFu);
    uint16_t p_hw2 = (uint16_t)(bw_set >> 16);

    if (!enable) {
        (void)shared_input_hooks_sync(8u);
        if (!patch_staged_u32(VA_FN2_SETTINGS_HOOK, 0xE001u, o_hw1, o_hw2, p_hw1, p_hw2, o_hw1, o_hw2)) {
            s_guard_err_mask |= 8u;
            return 0;
        }
        s_fn2.settings_hooked = 0u;
        fn2_reset_state();
        return 1;
    }

    fn2_reset_state();
    if (!patch_staged_u32(VA_FN2_SETTINGS_HOOK, 0xE001u, o_hw1, o_hw2, p_hw1, p_hw2, p_hw1, p_hw2)) {
        s_guard_err_mask |= 8u;
        return 0;
    }
    s_fn2.settings_hooked = 1u;

    if (!shared_input_hooks_sync(8u)) {
        (void)patch_staged_u32(VA_FN2_SETTINGS_HOOK, 0xE001u, o_hw1, o_hw2, p_hw1, p_hw2, o_hw1, o_hw2);
        s_fn2.settings_hooked = 0u;
        return 0;
    }
    return 1;
}

/* ============================================================================
 * Lifecycle Teardown (DevLink Hot-Unload deinit + Warm-Reboot dram_sleep)
 * Idempotent: safely restores all raw patches (TTL / FLASH120 / TBL0/18 / Fn2)
 * and explicitly removes all lazily-installed hooks (8 MBURST + Fn2 dispatch).
 * ============================================================================ */

static volatile uint8_t s_deinited = 0u;

static void flash_restore_all(int is_hot_unload) {
    if (s_deinited)
        return;
    s_deinited     = 1u;
    s_ttl_mode     = TTL_MODE_OFF;
    s_ttl_bounce   = 1;
    s_ttl_use_dist = 1;
    s_fps_mode     = FPS_MODE_STOCK60;
    s_mburst_en    = 0;
    s_ttl_burst_en = 0;
    s_fn2_en       = 0;

    /* On S5_DEINIT_UNLOAD, Core (s5_plugin_mgr.c) already removed all hooks owned by flash
     * BEFORE invoking on_deinit; on S5_DEINIT_POWER_OFF, Core runs s5_hook_remove_all_poweroff()
     * immediately afterwards. Clear local hook IDs so we never call hook_remove() on stale IDs! */
    s_id_f120_dfd   = S5_HOOK_INVALID_ID;
    s_next_f120_dfd = 0;
    s_id_ttl_uart   = S5_HOOK_INVALID_ID;
    s_next_ttl_uart = 0;
    for (uint32_t i = 0u; i < 8u; ++i) {
        s_id_mb[i]   = S5_HOOK_INVALID_ID;
        s_next_mb[i] = 0;
    }
    s_id_fn2_phys   = S5_HOOK_INVALID_ID;
    s_next_fn2_phys = 0;
    s_id_fn2_disp   = S5_HOOK_INVALID_ID;
    s_next_fn2_disp = 0;

    (void)ttl_apply(TTL_MODE_OFF, 1, 1);
    (void)fps_policy_apply(FPS_MODE_STOCK60);
    (void)burst_hooks_sync();
    (void)fn2_apply(0);

    if (is_hot_unload) {
        /* Allow any in-flight Core 0/1/2 callbacks to drain before Arena zeroing */
        if (s_api && s_api->yield_ms)
            s_api->yield_ms(40u);
    }
}

/* ============================================================================
 * Luminol UI Callbacks & Telemetry Formatters
 * ============================================================================ */

static void str_copy(char *dst, const char *src, uint32_t cap) {
    if (cap == 0u) return;
    uint32_t i = 0u;
    while (src[i] && i + 1u < cap) { dst[i] = src[i]; i++; }
    dst[i] = '\0';
}

static void str_append(char *dst, uint32_t *pos, uint32_t cap, const char *s) {
    while (*s && *pos + 1u < cap) dst[(*pos)++] = *s++;
    dst[*pos] = '\0';
}

static void str_append_u32(char *dst, uint32_t *pos, uint32_t cap, uint32_t v) {
    char rev[12];
    uint32_t n = 0u;
    if (v == 0u) {
        rev[n++] = '0';
    } else {
        while (v > 0u && n < sizeof(rev)) {
            rev[n++] = (char)('0' + (v % 10u));
            v /= 10u;
        }
    }
    while (n > 0u && *pos + 1u < cap)
        dst[(*pos)++] = rev[--n];
    dst[*pos] = '\0';
}

static int32_t fl_get_i32(void *ctx) { return *(int32_t *)ctx; }

static int32_t clamp_i32(int32_t v, int32_t lo, int32_t hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static void ttl_reset_tuning_defaults(void) {
    s_ttl_fb_lock    = 0;
    s_pf_fallback    = (int32_t)TTL_PF_FALLBACK;
    s_pf_low         = (int32_t)TTL_PF_LOW;
    s_pf_mid         = (int32_t)TTL_PF_MID;
    s_pf_high        = (int32_t)TTL_PF_HIGH;
    s_amb_thresh_k   = (int32_t)(TTL_DEFAULT_AMB_THRESH / 1000u);
    s_bright_min     = (int32_t)TTL_DEFAULT_BRIGHT_MIN;
    s_ttl.amb_thresh = TTL_DEFAULT_AMB_THRESH;
    s_ttl.bright_min = TTL_DEFAULT_BRIGHT_MIN;
    if (s_ttl_mode == TTL_MODE_SAFE_SINGLE)
        (void)ttl_apply(s_ttl_mode, s_ttl_bounce, s_ttl_use_dist);
}

static void fl_set_ttl_mode(void *ctx, int32_t v) {
    if (v < TTL_MODE_OFF || v > TTL_MODE_STOCK_OPT) v = TTL_MODE_OFF;
    int32_t prev = *(int32_t *)ctx;
    *(int32_t *)ctx = v;
    int ok = ttl_apply(v, s_ttl_bounce, s_ttl_use_dist);
    if (!ok) {
        *(int32_t *)ctx = prev;
        if (s_api && s_api->ui_invalidate) s_api->ui_invalidate();
    }
    if (s_api && s_api->ui_is_open()) {
        if (!ok) {
            s_api->ui_toast("fl.toast_ttl_fail", 2200u);
        } else if (v != TTL_MODE_OFF && !s_hss_warned) {
            s_hss_warned = 1;
            static const S5UiDialogSpec dlg = {
                .title       = "fl.dlg_hss_title",
                .message     = "fl.dlg_hss_msg",
                .btn_left    = "fl.btn_ok",
                .btn_right   = 0,
                .default_btn = 0u,
                .on_result   = 0,
            };
            (void)s_api->ui_show_dialog(&dlg);
        }
    }
}

static void fl_set_ttl_bounce(void *ctx, int32_t v) {
    int32_t en = v ? 1 : 0;
    *(int32_t *)ctx = en;
    s_ttl.bounce_report = en ? 1u : 0u;
    if (!en)
        s_ttl.last_bounce = 2u;
    else if (s_ttl.last_bounce == 2u)
        s_ttl.last_bounce = 0u;
}

static void fl_set_ttl_use_dist(void *ctx, int32_t v) {
    int32_t en = v ? 1 : 0;
    *(int32_t *)ctx = en;
    s_ttl.use_focus_dist = en ? 1u : 0u;
    if (!en && s_ttl.last_bounce != 1u)
        s_ttl.last_dv = 0;
}

static void fl_set_ttl_fb_lock(void *ctx, int32_t v) {
    *(int32_t *)ctx = v ? 1 : 0;
}

static void fl_set_pf_fallback(void *ctx, int32_t v) {
    v = clamp_i32(v, 100, 450);
    *(int32_t *)ctx = v;
    if (s_ttl_mode == TTL_MODE_SAFE_SINGLE) {
        int ok = ttl_apply(s_ttl_mode, s_ttl_bounce, s_ttl_use_dist);
        if (s_api && s_api->ui_is_open() && !ok)
            s_api->ui_toast("fl.toast_pf_fail", 2000u);
    }
}

static void fl_set_pf_low(void *ctx, int32_t v) {
    *(int32_t *)ctx = clamp_i32(v, 100, 400);
}

static void fl_set_pf_mid(void *ctx, int32_t v) {
    *(int32_t *)ctx = clamp_i32(v, 80, 320);
}

static void fl_set_pf_high(void *ctx, int32_t v) {
    *(int32_t *)ctx = clamp_i32(v, 60, 280);
}

static void fl_set_amb_thresh_k(void *ctx, int32_t v) {
    v = clamp_i32(v, 10, 60);
    *(int32_t *)ctx = v;
    s_ttl.amb_thresh = (uint16_t)((uint32_t)v * 1000u);
}

static void fl_set_bright_min(void *ctx, int32_t v) {
    v = clamp_i32(v, 1, 36);
    *(int32_t *)ctx = v;
    s_ttl.bright_min = (uint8_t)v;
}

static void fl_persist_tuning_kv(void) {
    if (!s_api || s_kv == S5_KV_INVALID_HANDLE || !s_api->kv_set_i32) return;
    (void)s_api->kv_set_i32(s_kv, "_ui.7",  s_ttl_fb_lock);
    (void)s_api->kv_set_i32(s_kv, "_ui.30", s_pf_fallback);
    (void)s_api->kv_set_i32(s_kv, "_ui.31", s_pf_low);
    (void)s_api->kv_set_i32(s_kv, "_ui.32", s_pf_mid);
    (void)s_api->kv_set_i32(s_kv, "_ui.33", s_pf_high);
    (void)s_api->kv_set_i32(s_kv, "_ui.34", s_amb_thresh_k);
    (void)s_api->kv_set_i32(s_kv, "_ui.35", s_bright_min);
}

static void fl_persist_all_kv(void) {
    if (!s_api || s_kv == S5_KV_INVALID_HANDLE || !s_api->kv_set_i32) return;
    (void)s_api->kv_set_i32(s_kv, "_ui.1",  s_ttl_mode);
    (void)s_api->kv_set_i32(s_kv, "_ui.9",  s_ttl_bounce);
    (void)s_api->kv_set_i32(s_kv, "_ui.8",  s_ttl_use_dist);
    (void)s_api->kv_set_i32(s_kv, "_ui.10", s_fps_mode);
    (void)s_api->kv_set_i32(s_kv, "_ui.4",  s_mburst_en);
    (void)s_api->kv_set_i32(s_kv, "_ui.11", s_ttl_burst_en);
    (void)s_api->kv_set_i32(s_kv, "_ui.5",  s_fn2_en);
    fl_persist_tuning_kv();
}

static void fl_action_reset_params(void *ctx) {
    (void)ctx;
    ttl_reset_tuning_defaults();
    fl_persist_tuning_kv();
    if (s_api) {
        s_api->ui_invalidate();
        s_api->ui_toast("fl.toast_tune_reset", 1600u);
    }
}

static void fl_set_fps_mode(void *ctx, int32_t v) {
    if (v < FPS_MODE_STOCK60 || v > FPS_MODE_AF_ONLY_120) v = FPS_MODE_STOCK60;
    int32_t prev = *(int32_t *)ctx;
    *(int32_t *)ctx = v;
    int ok = fps_policy_apply(v);
    if (!ok) {
        *(int32_t *)ctx = prev;
        (void)fps_policy_apply(prev);
        if (s_api && s_api->ui_invalidate) s_api->ui_invalidate();
    }
    if (s_api && s_api->ui_is_open() && !ok)
        s_api->ui_toast("fl.toast_fps_fail", 2200u);
}

static void fl_set_mburst(void *ctx, int32_t v) {
    int32_t prev = *(int32_t *)ctx;
    int32_t en = v ? 1 : 0;
    *(int32_t *)ctx = en;
    int ok = burst_hooks_sync();
    if (!ok) {
        *(int32_t *)ctx = prev;
        (void)burst_hooks_sync();
        if (s_api && s_api->ui_invalidate) s_api->ui_invalidate();
    }
    if (s_api && s_api->ui_is_open()) {
        if (!ok)
            s_api->ui_toast("fl.toast_mb_fail", 2200u);
        else if (en)
            s_api->ui_toast("fl.toast_mb_on", 1800u);
    }
}

static void fl_set_ttl_burst(void *ctx, int32_t v) {
    int32_t prev = *(int32_t *)ctx;
    int32_t en = v ? 1 : 0;
    *(int32_t *)ctx = en;
    tb_unlock();
    s_tb.last_fail = 0u;
    int ok = burst_hooks_sync();
    if (!ok) {
        *(int32_t *)ctx = prev;
        (void)burst_hooks_sync();
        if (s_api && s_api->ui_invalidate) s_api->ui_invalidate();
    }
    if (s_api && s_api->ui_is_open()) {
        if (!ok)
            s_api->ui_toast("fl.toast_tb_fail", 2200u);
        else if (en)
            s_api->ui_toast("fl.toast_tb_on", 1800u);
    }
}

static void fl_set_fn2(void *ctx, int32_t v) {
    int32_t prev = *(int32_t *)ctx;
    int32_t en = v ? 1 : 0;
    *(int32_t *)ctx = en;
    int ok = fn2_apply(en);
    if (!ok) {
        *(int32_t *)ctx = prev;
        (void)shared_input_hooks_sync(8u);
        if (s_api && s_api->ui_invalidate) s_api->ui_invalidate();
    }
    if (s_api && s_api->ui_is_open()) {
        if (!ok)
            s_api->ui_toast("fl.toast_fn2_fail", 2200u);
        else if (en)
            s_api->ui_toast("fl.toast_fn2_on", 2200u);
    }
}

static void fl_action_reset_all(void *ctx) {
    (void)ctx;
    s_ttl_mode     = TTL_MODE_OFF;
    s_ttl_bounce   = 1;
    s_ttl_use_dist = 1;
    s_fps_mode     = FPS_MODE_STOCK60;
    s_mburst_en    = 0;
    s_ttl_burst_en = 0;
    s_fn2_en       = 0;
    ttl_reset_tuning_defaults();
    int ok = 1;
    if (!ttl_apply(TTL_MODE_OFF, 1, 1))      ok = 0;
    if (!fps_policy_apply(FPS_MODE_STOCK60)) ok = 0;
    if (!burst_hooks_sync())                 ok = 0;
    if (!fn2_apply(0))                       ok = 0;
    fl_persist_all_kv();
    if (s_api) {
        s_api->ui_invalidate();
        s_api->ui_toast(ok ? "fl.toast_reset_ok" : "fl.toast_reset_err", 2000u);
    }
}

static void fl_fmt_fps(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    uint32_t pos = 0u;
    uint32_t fps = *(const volatile uint32_t *)(uintptr_t)ADDR_LIVE_FPS;
    str_append_u32(buf, &pos, cap, fps);
    str_append(buf, &pos, cap, S5_API_TR(s_api, "fl.st_fps_sw"));
    str_append_u32(buf, &pos, cap, s_f120.switches);
    if (s5_api_lang(s_api) == S5_LANG_ZH)
        str_append(buf, &pos, cap, "次");
    if (s_f120.dfd_exits > 0u) {
        str_append(buf, &pos, cap, S5_API_TR(s_api, "fl.st_fps_dfd"));
        str_append_u32(buf, &pos, cap, s_f120.dfd_exits);
    }
}

static void fl_fmt_ttl_stat(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    if (s_ttl_mode == TTL_MODE_OFF) {
        str_copy(buf, S5_API_TR(s_api, "fl.ttl_off"), cap);
        return;
    }
    if (s_ttl_mode == TTL_MODE_STOCK_OPT) {
        str_copy(buf, S5_API_TR(s_api, "fl.st_ttl_dual"), cap);
        return;
    }
    uint32_t pos = 0u;
    if (s_ttl_mode == TTL_MODE_SAFE_SINGLE) {
        str_append(buf, &pos, cap, S5_API_TR(s_api, "fl.st_ttl_safe_pfx"));
        str_append_u32(buf, &pos, cap, (uint32_t)s_pf_fallback);
        return;
    }
    static const char *const TIER_KEYS[6] = {
        "fl.tier_0", "fl.tier_1", "fl.tier_2", "fl.tier_3", "fl.tier_4", "fl.tier_5"
    };
    static const char *const FAIL_NAMES[5] = {
        "", "(G0)", "(G1)", "(TV)", "(SV)"
    };
    uint8_t t = s_ttl.tier;
    str_append(buf, &pos, cap, S5_API_TR(s_api, (t < 6u) ? TIER_KEYS[t] : "fl.tier_idle"));
    if (t == 4u && s_ttl_hw_fail < 5u)
        str_append(buf, &pos, cap, FAIL_NAMES[s_ttl_hw_fail]);
    str_append(buf, &pos, cap, " P=");
    str_append_u32(buf, &pos, cap, s_ttl.pf_pwr);
    str_append(buf, &pos, cap, " #");
    str_append_u32(buf, &pos, cap, s_ttl.hit_count);
}

static void fl_fmt_ttl_dist(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    uint32_t pos = 0u;
    uint8_t b = s_ttl.last_bounce;
    str_append(buf, &pos, cap, S5_API_TR(s_api,
        (b == 1u) ? "fl.st_bounce" : ((b == 2u) ? "fl.st_nobounce" : "fl.st_direct")));
    if (s_ttl.use_focus_dist == 0u) {
        str_append(buf, &pos, cap, S5_API_TR(s_api, "fl.st_dist_off"));
    } else if (s_ttl.last_dist_mm == 0u) {
        str_append(buf, &pos, cap, S5_API_TR(s_api, "fl.st_dist_na"));
    } else if (s_ttl.last_dist_mm == 0xFFFFu) {
        str_append(buf, &pos, cap, S5_API_TR(s_api, "fl.st_dist_inf"));
    } else {
        str_append_u32(buf, &pos, cap, s_ttl.last_dist_mm);
        str_append(buf, &pos, cap, "mm");
    }
}

static void fl_fmt_mb_stat(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    if (!s_mburst_en) {
        str_copy(buf, S5_API_TR(s_api, "fl.st_off"), cap);
        return;
    }
    static const char *const MB_FAIL_KEYS[6] = {
        "fl.mb_0", "fl.mb_1", "fl.mb_2", "fl.mb_3", "fl.mb_4", "fl.mb_5"
    };
    uint32_t pos = 0u;
    uint8_t f = s_mb_fail;
    str_append(buf, &pos, cap, (f < 6u) ? S5_API_TR(s_api, MB_FAIL_KEYS[f]) : "?");
    str_append(buf, &pos, cap, " ");
    str_append_u32(buf, &pos, cap, s_mb.arm_hits);
    str_append(buf, &pos, cap, "/");
    str_append_u32(buf, &pos, cap, s_mb.shot_count);
}

static void fl_fmt_tb_stat(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    if (!s_ttl_burst_en) {
        str_copy(buf, S5_API_TR(s_api, "fl.tb_stock"), cap);
        return;
    }
    static const char *const TB_FAIL_KEYS[9] = {
        "fl.mb_0", "fl.mb_1", "fl.mb_2", "fl.tb_3", "fl.mb_4",
        "fl.tb_5", "fl.tb_6", "fl.tb_7", "fl.mb_5"
    };
    uint8_t f = tb_eval_eligible_code();
    if (f == 0u && s_tb.last_fail == 6u)
        f = 6u;
    uint32_t pos = 0u;
    str_append(buf, &pos, cap, (f < 9u) ? S5_API_TR(s_api, TB_FAIL_KEYS[f]) : "?");
    if (s_tb.shot1_locks > 0u) {
        str_append(buf, &pos, cap, " P=");
        str_append_u32(buf, &pos, cap, s_tb.cached_sent_pwr);
    }
    str_append(buf, &pos, cap, S5_API_TR(s_api, "fl.st_tb_reuse"));
    str_append_u32(buf, &pos, cap, s_tb.reuse_hits);
}

static void fl_fmt_fn2_stat(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    uint32_t pos = 0u;
    if (!s_fn2_en) {
        str_copy(buf, S5_API_TR(s_api, "fl.st_fn2_off"), cap);
        return;
    }
    uint8_t ph = s_fn2.phase;
    str_append(buf, &pos, cap, S5_API_TR(s_api,
        (ph == 2u) ? "fl.st_fn2_prev" : ((ph == 1u) ? "fl.st_fn2_sw" : "fl.st_fn2_idle")));
    str_append(buf, &pos, cap, "T=");
    str_append_u32(buf, &pos, cap, s_fn2.tick_count % 10000u);
    str_append(buf, &pos, cap, " S=");
    str_append_u32(buf, &pos, cap, s_fn2.sender_state);
    str_append(buf, &pos, cap, " E=");
    str_append_u32(buf, &pos, cap, s_fn2.fn2_edges);
}

static void fl_fmt_guards(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    if (s_guard_err_mask == 0u) {
        str_copy(buf, S5_API_TR(s_api, "fl.st_guards_ok"), cap);
    } else {
        uint32_t pos = 0u;
        str_append(buf, &pos, cap, S5_API_TR(s_api, "fl.st_guards_err"));
        str_append_u32(buf, &pos, cap, s_guard_err_mask);
    }
}

static void fl_fmt_version(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    str_copy(buf, "V0.9.8", cap);
}

/* ============================================================================
 * In-Camera Help & Parameter Tuning Guide ("使用帮助" L2 Tab + Multi-Page Dialog)
 * Every dialog message strictly <= 159 UTF-8 bytes, <= 3 lines, <= 580 px wide!
 * ============================================================================ */

typedef struct {
    const char *title;
    const char *msg;
    int8_t      prev_idx;
    int8_t      next_idx;
} FlashHelpPage;

typedef struct {
    const char *hint_key;
    uint8_t     first_page;
} FlashHelpTopic;

static const FlashHelpPage s_help_pages[17] = {
    /* 0..1: TTL模式怎么选 */
    { "fl.hp0_t",  "fl.hp0_m",  -1,  1 },
    { "fl.hp1_t",  "fl.hp1_m",   0, -1 },
    /* 2: 跳闪标志识别 */
    { "fl.hp2_t",  "fl.hp2_m",  -1, -1 },
    /* 3..4: 应用对焦距离 */
    { "fl.hp3_t",  "fl.hp3_m",  -1,  4 },
    { "fl.hp4_t",  "fl.hp4_m",   3, -1 },
    /* 5: 回退锁单闪功率 */
    { "fl.hp5_t",  "fl.hp5_m",  -1, -1 },
    /* 6..8: 预闪功率P调法 */
    { "fl.hp6_t",  "fl.hp6_m",  -1,  7 },
    { "fl.hp7_t",  "fl.hp7_m",   6,  8 },
    { "fl.hp8_t",  "fl.hp8_m",   7, -1 },
    /* 9..10: 亮区回退参数 */
    { "fl.hp9_t",  "fl.hp9_m",  -1, 10 },
    { "fl.hp10_t", "fl.hp10_m",  9, -1 },
    /* 11: 帧率策略 */
    { "fl.hp11_t", "fl.hp11_m", -1, -1 },
    /* 12: M档连拍修复 */
    { "fl.hp12_t", "fl.hp12_m", -1, -1 },
    /* 13: Fn2实时预览 */
    { "fl.hp13_t", "fl.hp13_m", -1, -1 },
    /* 14..15: 状态码与保存复位 */
    { "fl.hp14_t", "fl.hp14_m", -1, 15 },
    { "fl.hp15_t", "fl.hp15_m", 14, -1 },
    /* 16: TTL快速连拍 */
    { "fl.hp16_t", "fl.hp16_m", -1, -1 },
};

static const FlashHelpTopic s_help_topics[11] = {
    { "fl.ht0",   0u },
    { "fl.ht1",   2u },
    { "fl.ht2",   3u },
    { "fl.ht3",   5u },
    { "fl.ht4",   6u },
    { "fl.ht5",   9u },
    { "fl.ht6",  11u },
    { "fl.ht7",  12u },
    { "fl.ht8",  16u },
    { "fl.ht9",  13u },
    { "fl.ht10", 14u },
};

static void fl_help_show_page(int32_t page_idx);

static void fl_help_dlg_cb(void *ctx, int32_t btn_idx) {
    int32_t page_idx = (int32_t)(intptr_t)ctx;
    if (page_idx < 0 || page_idx >= 17)
        return;
    const FlashHelpPage *p = &s_help_pages[page_idx];
    if (p->next_idx >= 0) {
        if (btn_idx == 1)
            fl_help_show_page((int32_t)p->next_idx);
        else if (btn_idx == 0 && p->prev_idx >= 0)
            fl_help_show_page((int32_t)p->prev_idx);
    } else if (p->prev_idx >= 0 && btn_idx == 0) {
        fl_help_show_page((int32_t)p->prev_idx);
    }
}

static void fl_help_show_page(int32_t page_idx) {
    if (!s_api || page_idx < 0 || page_idx >= 17)
        return;
    const FlashHelpPage *p = &s_help_pages[page_idx];
    S5UiDialogSpec dlg;
    dlg.title       = p->title;
    dlg.message     = p->msg;
    dlg.ctx         = (void *)(intptr_t)page_idx;
    dlg.on_result   = fl_help_dlg_cb;
    dlg.reserved[0] = 0u;
    dlg.reserved[1] = 0u;
    dlg.reserved[2] = 0u;
    if (p->next_idx >= 0) {
        dlg.btn_left    = (p->prev_idx >= 0) ? "fl.btn_prev" : "fl.btn_close";
        dlg.btn_right   = "fl.btn_next";
        dlg.default_btn = 1u;
    } else if (p->prev_idx >= 0) {
        dlg.btn_left    = "fl.btn_prev";
        dlg.btn_right   = "fl.btn_close";
        dlg.default_btn = 1u;
    } else {
        dlg.btn_left    = "fl.btn_ok";
        dlg.btn_right   = 0;
        dlg.default_btn = 0u;
    }
    (void)s_api->ui_show_dialog(&dlg);
}

static void fl_fmt_help_hint(void *ctx, char *buf, uint32_t cap) {
    int32_t idx = (int32_t)(intptr_t)ctx;
    if (idx >= 0 && idx < 11)
        str_copy(buf, S5_API_TR(s_api, s_help_topics[idx].hint_key), cap);
    else
        str_copy(buf, S5_API_TR(s_api, "fl.ht_view"), cap);
}

static void fl_action_help(void *ctx) {
    int32_t idx = (int32_t)(intptr_t)ctx;
    if (idx >= 0 && idx < 11)
        fl_help_show_page((int32_t)s_help_topics[idx].first_page);
}

/* ============================================================================
 * Plugin Entry Point
 * ============================================================================ */

static S5CoreApi s_api_store;

static int flash_on_register(const S5PluginCtx *ctx) {
    if (s5_plugin_bind_api(ctx, &s_api_store) != 0)
        return -1;
    const S5CoreApi *api = &s_api_store;
    s_api = api;
    s_kv  = api->kv_open_self ? api->kv_open_self() : S5_KV_INVALID_HANDLE;
    (void)S5_API_REG_TR(api, k_fl_tr);

    /* Initialize TTL & lifecycle defaults */
    s_deinited           = 0u;
    s_ttl.pf_pwr         = TTL_PF_LOW;
    s_ttl.tier           = 0xFFu;
    s_ttl.bright_min     = TTL_DEFAULT_BRIGHT_MIN;
    s_ttl.amb_thresh     = TTL_DEFAULT_AMB_THRESH;
    s_ttl.bounce_report  = 1u;
    s_ttl.use_focus_dist = 1u;
    s_f120.active        = 0xFFu;

    /* 1. Register Luminol UI Tab (power-off dram_sleep teardown runs via Core ABI v3 on_deinit) */
    S5UiHandle l1 = api->ui_add_l1_tab("fl.tab", FOURCC_FLSH);
    if (l1 < 0) return -10;

    S5UiHandle l2_ctl = api->ui_add_l2_tab(l1, "fl.tab_ctl");
    if (l2_ctl < 0) return -11;

    static const char *const TTL_LABELS[4] = {
        "fl.ttl_off",
        "fl.ttl_adapt",
        "fl.ttl_safe",
        "fl.ttl_dual",
    };
    static const char *const FPS_LABELS[4] = {
        "fl.fps_stock",
        "fl.fps_auto",
        "fl.fps_lock",
        "fl.fps_af",
    };
    static const char *const TB_LABELS[2] = {
        "fl.tb_stock",
        "fl.tb_fast",
    };

    static const S5UiItemSpec ctl_items[9] = {
        {
            .plugin_fourcc = FOURCC_FLSH, .item_id = 1u, .kind = S5_UI_ENUM,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "fl.item_ttl",
            .enum_labels = TTL_LABELS, .enum_count = 4u,
            .ctx = &s_ttl_mode, .get_val = fl_get_i32, .set_val = fl_set_ttl_mode,
        },
        {
            .plugin_fourcc = FOURCC_FLSH, .item_id = 9u, .kind = S5_UI_TOGGLE,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "fl.item_bounce",
            .ctx = &s_ttl_bounce, .get_val = fl_get_i32, .set_val = fl_set_ttl_bounce,
        },
        {
            .plugin_fourcc = FOURCC_FLSH, .item_id = 8u, .kind = S5_UI_TOGGLE,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "fl.item_dist",
            .ctx = &s_ttl_use_dist, .get_val = fl_get_i32, .set_val = fl_set_ttl_use_dist,
        },
        {
            .plugin_fourcc = FOURCC_FLSH, .item_id = 7u, .kind = S5_UI_TOGGLE,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "fl.item_fb_lock",
            .ctx = &s_ttl_fb_lock, .get_val = fl_get_i32, .set_val = fl_set_ttl_fb_lock,
        },
        {
            .plugin_fourcc = FOURCC_FLSH, .item_id = 10u, .kind = S5_UI_ENUM,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "fl.item_fps",
            .enum_labels = FPS_LABELS, .enum_count = 4u,
            .ctx = &s_fps_mode, .get_val = fl_get_i32, .set_val = fl_set_fps_mode,
        },
        {
            .plugin_fourcc = FOURCC_FLSH, .item_id = 4u, .kind = S5_UI_TOGGLE,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "fl.item_mburst",
            .ctx = &s_mburst_en, .get_val = fl_get_i32, .set_val = fl_set_mburst,
        },
        {
            .plugin_fourcc = FOURCC_FLSH, .item_id = 11u, .kind = S5_UI_ENUM,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "fl.item_tburst",
            .enum_labels = TB_LABELS, .enum_count = 2u,
            .ctx = &s_ttl_burst_en, .get_val = fl_get_i32, .set_val = fl_set_ttl_burst,
        },
        {
            .plugin_fourcc = FOURCC_FLSH, .item_id = 5u, .kind = S5_UI_TOGGLE,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "fl.item_fn2",
            .ctx = &s_fn2_en, .get_val = fl_get_i32, .set_val = fl_set_fn2,
        },
        {
            .plugin_fourcc = FOURCC_FLSH, .item_id = 6u, .kind = S5_UI_ACTION,
            .label = "fl.item_reset_all",
            .on_action = fl_action_reset_all,
        },
    };
    for (uint32_t i = 0u; i < 9u; ++i) {
        if (api->ui_register_item(l2_ctl, &ctl_items[i]) < 0)
            return -12;
    }

    S5UiHandle l2_tune = api->ui_add_l2_tab(l1, "fl.tab_tune");
    if (l2_tune < 0) return -15;

    static const S5UiItemSpec tune_items[7] = {
        {
            .plugin_fourcc = FOURCC_FLSH, .item_id = 30u, .kind = S5_UI_INT,
            .flags = S5_UI_FLAG_PERSIST,
            .label = "fl.item_pf_fb",
            .int_min = 100, .int_max = 450, .int_step = 5, .int_fast_step = 25,
            .ctx = &s_pf_fallback, .get_val = fl_get_i32, .set_val = fl_set_pf_fallback,
        },
        {
            .plugin_fourcc = FOURCC_FLSH, .item_id = 31u, .kind = S5_UI_INT,
            .flags = S5_UI_FLAG_PERSIST,
            .label = "fl.item_pf_low",
            .int_min = 100, .int_max = 400, .int_step = 5, .int_fast_step = 25,
            .ctx = &s_pf_low, .get_val = fl_get_i32, .set_val = fl_set_pf_low,
        },
        {
            .plugin_fourcc = FOURCC_FLSH, .item_id = 32u, .kind = S5_UI_INT,
            .flags = S5_UI_FLAG_PERSIST,
            .label = "fl.item_pf_mid",
            .int_min = 80, .int_max = 320, .int_step = 5, .int_fast_step = 25,
            .ctx = &s_pf_mid, .get_val = fl_get_i32, .set_val = fl_set_pf_mid,
        },
        {
            .plugin_fourcc = FOURCC_FLSH, .item_id = 33u, .kind = S5_UI_INT,
            .flags = S5_UI_FLAG_PERSIST,
            .label = "fl.item_pf_high",
            .int_min = 60, .int_max = 280, .int_step = 5, .int_fast_step = 25,
            .ctx = &s_pf_high, .get_val = fl_get_i32, .set_val = fl_set_pf_high,
        },
        {
            .plugin_fourcc = FOURCC_FLSH, .item_id = 34u, .kind = S5_UI_INT,
            .flags = S5_UI_FLAG_PERSIST,
            .label = "fl.item_amb_thr",
            .int_min = 10, .int_max = 60, .int_step = 2, .int_fast_step = 10,
            .int_unit = "k",
            .ctx = &s_amb_thresh_k, .get_val = fl_get_i32, .set_val = fl_set_amb_thresh_k,
        },
        {
            .plugin_fourcc = FOURCC_FLSH, .item_id = 35u, .kind = S5_UI_INT,
            .flags = S5_UI_FLAG_PERSIST,
            .label = "fl.item_bright_z",
            .int_min = 1, .int_max = 36, .int_step = 1, .int_fast_step = 5,
            .int_unit = "fl.unit_zone",
            .ctx = &s_bright_min, .get_val = fl_get_i32, .set_val = fl_set_bright_min,
        },
        {
            .plugin_fourcc = FOURCC_FLSH, .item_id = 36u, .kind = S5_UI_ACTION,
            .label = "fl.item_reset_tune",
            .on_action = fl_action_reset_params,
        },
    };
    for (uint32_t i = 0u; i < 7u; ++i) {
        if (api->ui_register_item(l2_tune, &tune_items[i]) < 0)
            return -16;
    }

    S5UiHandle l2_stat = api->ui_add_l2_tab(l1, "fl.tab_stat");
    if (l2_stat < 0) return -20;

    static const S5UiItemSpec stat_items[8] = {
        {
            .plugin_fourcc = FOURCC_FLSH, .item_id = 20u, .kind = S5_UI_INFO,
            .flags = S5_UI_FLAG_LIVE, .refresh_ms = 250u,
            .label = "fl.item_st_fps", .format_val = fl_fmt_fps,
        },
        {
            .plugin_fourcc = FOURCC_FLSH, .item_id = 21u, .kind = S5_UI_INFO,
            .flags = S5_UI_FLAG_LIVE, .refresh_ms = 250u,
            .label = "fl.item_st_ttl", .format_val = fl_fmt_ttl_stat,
        },
        {
            .plugin_fourcc = FOURCC_FLSH, .item_id = 22u, .kind = S5_UI_INFO,
            .flags = S5_UI_FLAG_LIVE, .refresh_ms = 250u,
            .label = "fl.item_st_dist", .format_val = fl_fmt_ttl_dist,
        },
        {
            .plugin_fourcc = FOURCC_FLSH, .item_id = 23u, .kind = S5_UI_INFO,
            .flags = S5_UI_FLAG_LIVE, .refresh_ms = 250u,
            .label = "fl.item_st_mb", .format_val = fl_fmt_mb_stat,
        },
        {
            .plugin_fourcc = FOURCC_FLSH, .item_id = 27u, .kind = S5_UI_INFO,
            .flags = S5_UI_FLAG_LIVE, .refresh_ms = 250u,
            .label = "fl.item_st_tb", .format_val = fl_fmt_tb_stat,
        },
        {
            .plugin_fourcc = FOURCC_FLSH, .item_id = 24u, .kind = S5_UI_INFO,
            .flags = S5_UI_FLAG_LIVE, .refresh_ms = 250u,
            .label = "fl.item_st_fn2", .format_val = fl_fmt_fn2_stat,
        },
        {
            .plugin_fourcc = FOURCC_FLSH, .item_id = 25u, .kind = S5_UI_INFO,
            .flags = S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "fl.item_st_guards", .format_val = fl_fmt_guards,
        },
        {
            .plugin_fourcc = FOURCC_FLSH, .item_id = 26u, .kind = S5_UI_INFO,
            .label = "fl.item_ver", .format_val = fl_fmt_version,
        },
    };
    for (uint32_t i = 0u; i < 8u; ++i) {
        if (api->ui_register_item(l2_stat, &stat_items[i]) < 0)
            return -21;
    }

    S5UiHandle l2_help = api->ui_add_l2_tab(l1, "fl.tab_help");
    if (l2_help < 0) return -25;

    static const S5UiItemSpec help_items[11] = {
        {
            .plugin_fourcc = FOURCC_FLSH, .item_id = 40u, .kind = S5_UI_ACTION,
            .label = "fl.help_item_ttl", .ctx = (void *)(uintptr_t)0u,
            .format_val = fl_fmt_help_hint, .on_action = fl_action_help,
        },
        {
            .plugin_fourcc = FOURCC_FLSH, .item_id = 41u, .kind = S5_UI_ACTION,
            .label = "fl.item_bounce", .ctx = (void *)(uintptr_t)1u,
            .format_val = fl_fmt_help_hint, .on_action = fl_action_help,
        },
        {
            .plugin_fourcc = FOURCC_FLSH, .item_id = 42u, .kind = S5_UI_ACTION,
            .label = "fl.help_item_dist", .ctx = (void *)(uintptr_t)2u,
            .format_val = fl_fmt_help_hint, .on_action = fl_action_help,
        },
        {
            .plugin_fourcc = FOURCC_FLSH, .item_id = 43u, .kind = S5_UI_ACTION,
            .label = "fl.help_item_fblock", .ctx = (void *)(uintptr_t)3u,
            .format_val = fl_fmt_help_hint, .on_action = fl_action_help,
        },
        {
            .plugin_fourcc = FOURCC_FLSH, .item_id = 44u, .kind = S5_UI_ACTION,
            .label = "fl.help_item_pf", .ctx = (void *)(uintptr_t)4u,
            .format_val = fl_fmt_help_hint, .on_action = fl_action_help,
        },
        {
            .plugin_fourcc = FOURCC_FLSH, .item_id = 45u, .kind = S5_UI_ACTION,
            .label = "fl.help_item_bright", .ctx = (void *)(uintptr_t)5u,
            .format_val = fl_fmt_help_hint, .on_action = fl_action_help,
        },
        {
            .plugin_fourcc = FOURCC_FLSH, .item_id = 46u, .kind = S5_UI_ACTION,
            .label = "fl.help_item_fps", .ctx = (void *)(uintptr_t)6u,
            .format_val = fl_fmt_help_hint, .on_action = fl_action_help,
        },
        {
            .plugin_fourcc = FOURCC_FLSH, .item_id = 47u, .kind = S5_UI_ACTION,
            .label = "fl.item_mburst", .ctx = (void *)(uintptr_t)7u,
            .format_val = fl_fmt_help_hint, .on_action = fl_action_help,
        },
        {
            .plugin_fourcc = FOURCC_FLSH, .item_id = 50u, .kind = S5_UI_ACTION,
            .label = "fl.item_st_tb", .ctx = (void *)(uintptr_t)8u,
            .format_val = fl_fmt_help_hint, .on_action = fl_action_help,
        },
        {
            .plugin_fourcc = FOURCC_FLSH, .item_id = 48u, .kind = S5_UI_ACTION,
            .label = "fl.item_fn2", .ctx = (void *)(uintptr_t)9u,
            .format_val = fl_fmt_help_hint, .on_action = fl_action_help,
        },
        {
            .plugin_fourcc = FOURCC_FLSH, .item_id = 49u, .kind = S5_UI_ACTION,
            .label = "fl.help_item_stat", .ctx = (void *)(uintptr_t)10u,
            .format_val = fl_fmt_help_hint, .on_action = fl_action_help,
        },
    };
    for (uint32_t i = 0u; i < 11u; ++i) {
        if (api->ui_register_item(l2_help, &help_items[i]) < 0)
            return -26;
    }

    api->trace_push('F');
    S5_API_LOG(api, "[flash] 4-in-1 ready: TTL v4.5 + FLASH120 + MBURST + TTL-FastBurst + Fn2\n");
    return 0;
}

static void flash_deinit_v3(const S5PluginCtx *ctx, s5_deinit_reason_t reason) {
    (void)ctx;
    flash_restore_all(reason == S5_DEINIT_UNLOAD ? 1 : 0);
}

static const S5PluginDesc g_flash_desc = {
    .magic           = S5_PLUGIN_DESC_MAGIC,
    .abi_major       = S5_PLUGIN_ABI_MAJOR,
    .name            = "flash",
    .flags           = S5_PLG_FLAG_NONE,
    .on_register     = flash_on_register,
    .on_config_ready = 0,
    .on_deinit       = flash_deinit_v3,
};

__attribute__((section(".text.s5_plugin_entry")))
const S5PluginDesc *s5_plugin_entry(void) {
    return &g_flash_desc;
}
