/* SpektraFilm In-Camera Real-Time 81-Wavelength Spectral Film Engine (spktr.s5p)
 *
 * [BETA BUILD — Beta 测试版]
 * Independent relocatable DC-S5 DevKit plugin (FAT32 8.3: spktr.s5p, mutually exclusive
 * with lut17.s5p in A:\MODS\LIST.TXT; requires v2 SD asset pack in A:\SPK\).
 *
 * Features:
 *   1. True in-camera 81-wavelength physical film + enlarger + print + scanner simulation
 *      ported from andreavolpato/spektrafilm v0.3.4 (zero-alloc streaming float32 + VFPv4).
 *   2. Compact FAT32 8.3 SD asset pack (A:\SPK\CORE.SPK + F01..F20.SPF + P01..P08.SPP):
 *      20 filming stocks (16 negatives + 4 positive slides) x 8 print media (6 RA-4 + 2383/2393).
 *   3. 3-Core SMP parallel on-camera LUT baking:
 *        - 9^3 6-bit 0xBEEF Live View ISP LUT (real-time 60fps WYSIWYG EVF/LCD/HDMI preview!)
 *        - 17^3 (19.6 KB) or 33^3 (143.7 KB) Direct-YCbCr 8-bit SOOC JPEG LUT
 *   4. Full darkroom controls in LumixTools UI with A/B KV persistence:
 *      Stock, Paper, Negative/Slide Scan, V-Log/Natural/Flat input, Exposure EV, Push/Pull Gamma,
 *      Enlarger Y/M Dichroic CC Filters, Pre-flash, Developer Exhaustion, DIR Couplers, Gamut Comp.
 *   5. 24MP CDU Hardware JPEG Hook (0x06890D38 / 0x0677A6E6 -> 0x068243C0) with 3-Core SMP + NEON:
 *        - Pre-LUT low-res (200x134x3) highlight pyramid Halation & In-Emulsion Scatter
 *        - Branchless 16-pixel NEON tetrahedral 17^3 / 33^3 LUT + 2x2 Bayer ordered dithering
 *        - Post-LUT luma-envelope Xorshift32 dye-cloud Film Grain (1x or 3x3) + Scanner USM
 */
#include "s5_plugin_abi.h"
#include "s5_prof.h"
#include "common/s5_photo_cdu.h"
#include "common/s5_lv_lut.h"
#include "common/s5_smp_pool.h"
#include <stddef.h>
#include <arm_neon.h>

#include "spktr_inc/spktr_fmt.h"
#include "spktr_inc/spktr_math.h"
#include "spktr_inc/spktr_engine.h"
#include "spktr_inc/spktr_spatial.h"
#include "spktr_inc/spktr_hsp10.h"
#include "spktr_inc/spktr_recipe.h"

/* Verified 07_postboot3.bin (Cached Low-VA 0x07707000) EXIF ImageDescription (0x010E) Hook
 * (CDU A/B, Still-DAG Kahn serialization, 8-slot LRU, and EXIF Software 0x0131 are owned by Core!) */
#define VA_EXIF_IFD_WRITE      0x078B061Eu /* push {r3-r7,lr}; mov r4,r0; ldr r0,[r0,#4]; mov r5,r1 */
#define EXIF_IFD_WRITE_SIG0    0x4604B5F8u /* f8 b5 04 46 */
#define EXIF_IFD_WRITE_SIG1    0x460D6840u /* 40 68 0d 46 */
#define VA_EXIF_JPEG_IFD0_TBL  0x0B3CC530u /* 19-entry JPEG IFD0 table in 07_postboot3 .data */
#define EXIF_JPEG_IFD0_CNT     19u
#define EXIF_TAG_IMAGE_DESC    0x010Eu     /* Standard TIFF/EXIF ImageDescription (ASCII) */

#define FOURCC_SPKR            0x524B5053u /* "SPKR" */
#define SPK_BEEF9_WORDS        S5_LV_BEEF9_WORDS
#define SPK_YCBCR17_NODES      (17u * 17u * 17u)
#define SPK_YCBCR33_NODES      (33u * 33u * 33u)

static const S5TrEntry k_spktr_tr[] = {
    TRANSLATION("spktr.applied_pfx",      S5_LANG_EN, "Applied: "),
    TRANSLATION("spktr.applied_pfx",      S5_LANG_ZH, "已应用: "),
    TRANSLATION("spktr.baked_mid",        S5_LANG_EN, "^3 in "),
    TRANSLATION("spktr.baked_mid",        S5_LANG_ZH, "^3 耗时 "),
    TRANSLATION("spktr.baked_pfx",        S5_LANG_EN, "Baked "),
    TRANSLATION("spktr.baked_pfx",        S5_LANG_ZH, "已烘焙 "),
    TRANSLATION("spktr.btn_cancel",       S5_LANG_EN, "Cancel"),
    TRANSLATION("spktr.btn_cancel",       S5_LANG_ZH, "取消"),
    TRANSLATION("spktr.btn_delete",       S5_LANG_EN, "Delete"),
    TRANSLATION("spktr.btn_delete",       S5_LANG_ZH, "删除"),
    TRANSLATION("spktr.btn_reset",        S5_LANG_EN, "Reset"),
    TRANSLATION("spktr.btn_reset",        S5_LANG_ZH, "重置"),
    TRANSLATION("spktr.cloud_1x",         S5_LANG_EN, "Fine 1x"),
    TRANSLATION("spktr.cloud_1x",         S5_LANG_ZH, "细腻 1x"),
    TRANSLATION("spktr.cloud_3x",         S5_LANG_EN, "Cloud 3x3"),
    TRANSLATION("spktr.cloud_3x",         S5_LANG_ZH, "云状 3x3"),
    TRANSLATION("spktr.copied_pfx",       S5_LANG_EN, "Copied: "),
    TRANSLATION("spktr.copied_pfx",       S5_LANG_ZH, "已复制: "),
    TRANSLATION("spktr.cs_auto",          S5_LANG_EN, "Auto"),
    TRANSLATION("spktr.cs_auto",          S5_LANG_ZH, "自动"),
    TRANSLATION("spktr.dlg_del_msg",      S5_LANG_EN, "Delete selected recipe\nfrom RECIPES.JSN?"),
    TRANSLATION("spktr.dlg_del_msg",      S5_LANG_ZH, "确认从 RECIPES.JSN 中\n删除当前选中的配方？"),
    TRANSLATION("spktr.dlg_rst_msg",      S5_LANG_EN, "Reset current SpektraFilm\nsettings to default?"),
    TRANSLATION("spktr.dlg_rst_msg",      S5_LANG_ZH, "确认将当前 SpektraFilm\n参数全部恢复默认？"),
    TRANSLATION("spktr.dlg_rst_title",    S5_LANG_EN, "Reset Defaults"),
    TRANSLATION("spktr.dlg_rst_title",    S5_LANG_ZH, "恢复默认设置"),
    TRANSLATION("spktr.export_fail",      S5_LANG_EN, "Export failed"),
    TRANSLATION("spktr.export_fail",      S5_LANG_ZH, "导出失败"),
    TRANSLATION("spktr.exported_pfx",     S5_LANG_EN, "Exported "),
    TRANSLATION("spktr.exported_pfx",     S5_LANG_ZH, "已导出 "),
    TRANSLATION("spktr.fmt_16",           S5_LANG_EN, "16mm Cine"),
    TRANSLATION("spktr.fmt_16",           S5_LANG_ZH, "16mm 电影"),
    TRANSLATION("spktr.fmt_24",           S5_LANG_EN, "24mm Half"),
    TRANSLATION("spktr.fmt_24",           S5_LANG_ZH, "24mm 半格"),
    TRANSLATION("spktr.fmt_35",           S5_LANG_EN, "35mm FF"),
    TRANSLATION("spktr.fmt_35",           S5_LANG_ZH, "35mm 全幅"),
    TRANSLATION("spktr.fmt_60",           S5_LANG_EN, "60mm MF"),
    TRANSLATION("spktr.fmt_60",           S5_LANG_ZH, "60mm 中幅"),
    TRANSLATION("spktr.grid_17",          S5_LANG_EN, "17^3 Fast"),
    TRANSLATION("spktr.grid_17",          S5_LANG_ZH, "17^3 快速"),
    TRANSLATION("spktr.grid_33",          S5_LANG_EN, "33^3 High"),
    TRANSLATION("spktr.grid_33",          S5_LANG_ZH, "33^3 精细"),
    TRANSLATION("spktr.hsp_hdr",          S5_LANG_EN, "HDR-Film"),
    TRANSLATION("spktr.hsp_hdr",          S5_LANG_ZH, "HDR 胶片"),
    TRANSLATION("spktr.hsp_probe",        S5_LANG_EN, "Probe"),
    TRANSLATION("spktr.hsp_probe",        S5_LANG_ZH, "探针"),
    TRANSLATION("spktr.hud_hlg",          S5_LANG_EN, "SPK: HLG 10b (V-Log for JPG)"),
    TRANSLATION("spktr.hud_hlg",          S5_LANG_ZH, "SPK: HLG 10b (JPG请用V-Log)"),
    TRANSLATION("spktr.hud_vlog",         S5_LANG_EN, "! SpektraFilm: Enable V-Log"),
    TRANSLATION("spktr.hud_vlog",         S5_LANG_ZH, "! SpektraFilm: 请开启 V-Log"),
    TRANSLATION("spktr.imp_sd_err",       S5_LANG_EN, "Imported (SD save err)"),
    TRANSLATION("spktr.imp_sd_err",       S5_LANG_ZH, "已导入 (SD保存失败)"),
    TRANSLATION("spktr.imported_pfx",     S5_LANG_EN, "Imported "),
    TRANSLATION("spktr.imported_pfx",     S5_LANG_ZH, "已导入 "),
    TRANSLATION("spktr.item_active_rcp",  S5_LANG_EN, "Active"),
    TRANSLATION("spktr.item_active_rcp",  S5_LANG_ZH, "当前配方"),
    TRANSLATION("spktr.item_app_rcp",     S5_LANG_EN, "Apply Recipe"),
    TRANSLATION("spktr.item_app_rcp",     S5_LANG_ZH, "应用配方"),
    TRANSLATION("spktr.item_boost",       S5_LANG_EN, "Hi-Boost EV"),
    TRANSLATION("spktr.item_boost",       S5_LANG_ZH, "高光提亮 EV"),
    TRANSLATION("spktr.item_char",        S5_LANG_EN, "Character"),
    TRANSLATION("spktr.item_char",        S5_LANG_ZH, "字符选择"),
    TRANSLATION("spktr.item_clr_name",    S5_LANG_EN, "Clear Name"),
    TRANSLATION("spktr.item_clr_name",    S5_LANG_ZH, "清空名称"),
    TRANSLATION("spktr.item_cursor",      S5_LANG_EN, "Cursor Pos"),
    TRANSLATION("spktr.item_cursor",      S5_LANG_ZH, "光标位置"),
    TRANSLATION("spktr.item_del_char",    S5_LANG_EN, "Delete Char"),
    TRANSLATION("spktr.item_del_char",    S5_LANG_ZH, "删除字符"),
    TRANSLATION("spktr.item_del_rcp",     S5_LANG_EN, "Delete Recipe"),
    TRANSLATION("spktr.item_del_rcp",     S5_LANG_ZH, "删除配方"),
    TRANSLATION("spktr.item_dev_exh",     S5_LANG_EN, "Dev Exhaust"),
    TRANSLATION("spktr.item_dev_exh",     S5_LANG_ZH, "显影液衰减"),
    TRANSLATION("spktr.item_diff_fam",    S5_LANG_EN, "Filter"),
    TRANSLATION("spktr.item_diff_fam",    S5_LANG_ZH, "滤镜类型"),
    TRANSLATION("spktr.item_diff_inf",    S5_LANG_EN, "Filter Info"),
    TRANSLATION("spktr.item_diff_inf",    S5_LANG_ZH, "滤镜参数"),
    TRANSLATION("spktr.item_diff_str",    S5_LANG_EN, "Strength"),
    TRANSLATION("spktr.item_diff_str",    S5_LANG_ZH, "柔光档位"),
    TRANSLATION("spktr.item_diff_sz",     S5_LANG_EN, "Size Scale"),
    TRANSLATION("spktr.item_diff_sz",     S5_LANG_ZH, "光晕尺寸"),
    TRANSLATION("spktr.item_diff_wrm",    S5_LANG_EN, "Halo Warmth"),
    TRANSLATION("spktr.item_diff_wrm",    S5_LANG_ZH, "光晕色温"),
    TRANSLATION("spktr.item_dir",         S5_LANG_EN, "DIR Couplers"),
    TRANSLATION("spktr.item_dir",         S5_LANG_ZH, "DIR 抑制剂"),
    TRANSLATION("spktr.item_dump_prb",    S5_LANG_EN, "Dump Probe"),
    TRANSLATION("spktr.item_dump_prb",    S5_LANG_ZH, "导出探针数据"),
    TRANSLATION("spktr.item_dup_rcp",     S5_LANG_EN, "Duplicate"),
    TRANSLATION("spktr.item_dup_rcp",     S5_LANG_ZH, "复制配方"),
    TRANSLATION("spktr.item_enable",      S5_LANG_EN, "SpektraFilm"),
    TRANSLATION("spktr.item_enable",      S5_LANG_ZH, "启用胶片模拟"),
    TRANSLATION("spktr.item_ev",          S5_LANG_EN, "Exposure EV"),
    TRANSLATION("spktr.item_ev",          S5_LANG_ZH, "曝光补偿 EV"),
    TRANSLATION("spktr.item_exp_jsn",     S5_LANG_EN, "Export .JSN"),
    TRANSLATION("spktr.item_exp_jsn",     S5_LANG_ZH, "导出 .JSN"),
    TRANSLATION("spktr.item_film",        S5_LANG_EN, "Film"),
    TRANSLATION("spktr.item_film",        S5_LANG_ZH, "胶片型号"),
    TRANSLATION("spktr.item_film_g",      S5_LANG_EN, "Film Gamma"),
    TRANSLATION("spktr.item_film_g",      S5_LANG_ZH, "底片反差"),
    TRANSLATION("spktr.item_fmt",         S5_LANG_EN, "Film Format"),
    TRANSLATION("spktr.item_fmt",         S5_LANG_ZH, "胶片画幅"),
    TRANSLATION("spktr.item_gc",          S5_LANG_EN, "Gamut Comp"),
    TRANSLATION("spktr.item_gc",          S5_LANG_ZH, "色域压缩"),
    TRANSLATION("spktr.item_glare",       S5_LANG_EN, "Print Glare"),
    TRANSLATION("spktr.item_glare",       S5_LANG_ZH, "印相炫光"),
    TRANSLATION("spktr.item_grain",       S5_LANG_EN, "Film Grain"),
    TRANSLATION("spktr.item_grain",       S5_LANG_ZH, "胶片颗粒"),
    TRANSLATION("spktr.item_grain_t",     S5_LANG_EN, "Grain Type"),
    TRANSLATION("spktr.item_grain_t",     S5_LANG_ZH, "颗粒形态"),
    TRANSLATION("spktr.item_grid",        S5_LANG_EN, "LUT Grid"),
    TRANSLATION("spktr.item_grid",        S5_LANG_ZH, "LUT 网格"),
    TRANSLATION("spktr.item_hal",         S5_LANG_EN, "Halation"),
    TRANSLATION("spktr.item_hal",         S5_LANG_ZH, "红光晕"),
    TRANSLATION("spktr.item_hsp",         S5_LANG_EN, "HSP 10-bit"),
    TRANSLATION("spktr.item_hsp",         S5_LANG_ZH, "10位 HSP"),
    TRANSLATION("spktr.item_hsp_info",    S5_LANG_EN, "HSP Info"),
    TRANSLATION("spktr.item_hsp_info",    S5_LANG_ZH, "HSP 状态"),
    TRANSLATION("spktr.item_imp_sd",      S5_LANG_EN, "Import SD"),
    TRANSLATION("spktr.item_imp_sd",      S5_LANG_ZH, "从SD卡导入"),
    TRANSLATION("spktr.item_input_cs",    S5_LANG_EN, "Input CS"),
    TRANSLATION("spktr.item_input_cs",    S5_LANG_ZH, "输入色彩空间"),
    TRANSLATION("spktr.item_lsb",         S5_LANG_EN, "LSB Order"),
    TRANSLATION("spktr.item_lsb",         S5_LANG_ZH, "字节位序"),
    TRANSLATION("spktr.item_lv_lut",      S5_LANG_EN, "LiveView LUT"),
    TRANSLATION("spktr.item_lv_lut",      S5_LANG_ZH, "实时取景 LUT"),
    TRANSLATION("spktr.item_m_cc",        S5_LANG_EN, "Magenta CC"),
    TRANSLATION("spktr.item_m_cc",        S5_LANG_ZH, "品红滤片 CC"),
    TRANSLATION("spktr.item_more_dk",     S5_LANG_EN, "More Darkroom"),
    TRANSLATION("spktr.item_more_dk",     S5_LANG_ZH, "高级暗房参数"),
    TRANSLATION("spktr.item_pg_fast",     S5_LANG_EN, "Print Fast G"),
    TRANSLATION("spktr.item_pg_fast",     S5_LANG_ZH, "印相高光反差"),
    TRANSLATION("spktr.item_pg_slow",     S5_LANG_EN, "Print Slow G"),
    TRANSLATION("spktr.item_pg_slow",     S5_LANG_ZH, "印相暗部反差"),
    TRANSLATION("spktr.item_pr_ev",       S5_LANG_EN, "Print Exp EV"),
    TRANSLATION("spktr.item_pr_ev",       S5_LANG_ZH, "印相曝光 EV"),
    TRANSLATION("spktr.item_pr_g",        S5_LANG_EN, "Print Gamma"),
    TRANSLATION("spktr.item_pr_g",        S5_LANG_ZH, "印相反差"),
    TRANSLATION("spktr.item_preflash",    S5_LANG_EN, "Preflash"),
    TRANSLATION("spktr.item_preflash",    S5_LANG_ZH, "预闪补光"),
    TRANSLATION("spktr.item_print",       S5_LANG_EN, "Print"),
    TRANSLATION("spktr.item_print",       S5_LANG_ZH, "相纸型号"),
    TRANSLATION("spktr.item_proc",        S5_LANG_EN, "Process"),
    TRANSLATION("spktr.item_proc",        S5_LANG_ZH, "冲印流程"),
    TRANSLATION("spktr.item_rcp_name",    S5_LANG_EN, "Name"),
    TRANSLATION("spktr.item_rcp_name",    S5_LANG_ZH, "配方名称"),
    TRANSLATION("spktr.item_rebake",      S5_LANG_EN, "Rebake Now"),
    TRANSLATION("spktr.item_rebake",      S5_LANG_ZH, "立即重烘焙"),
    TRANSLATION("spktr.item_reload_sd",   S5_LANG_EN, "Reload SD"),
    TRANSLATION("spktr.item_reload_sd",   S5_LANG_ZH, "重载SD配方"),
    TRANSLATION("spktr.item_rename",      S5_LANG_EN, "Rename"),
    TRANSLATION("spktr.item_rename",      S5_LANG_ZH, "重命名"),
    TRANSLATION("spktr.item_rst_def",     S5_LANG_EN, "Reset Default"),
    TRANSLATION("spktr.item_rst_def",     S5_LANG_ZH, "恢复默认"),
    TRANSLATION("spktr.item_save_name",   S5_LANG_EN, "Save Name"),
    TRANSLATION("spktr.item_save_name",   S5_LANG_ZH, "保存名称"),
    TRANSLATION("spktr.item_save_new",    S5_LANG_EN, "Save As New"),
    TRANSLATION("spktr.item_save_new",    S5_LANG_ZH, "另存为新配方"),
    TRANSLATION("spktr.item_save_ovr",    S5_LANG_EN, "Save Overwrite"),
    TRANSLATION("spktr.item_save_ovr",    S5_LANG_ZH, "覆盖保存"),
    TRANSLATION("spktr.item_scatter",     S5_LANG_EN, "Emul Scatter"),
    TRANSLATION("spktr.item_scatter",     S5_LANG_ZH, "乳剂散射"),
    TRANSLATION("spktr.item_sd_mgr",      S5_LANG_EN, "SD & Manage"),
    TRANSLATION("spktr.item_sd_mgr",      S5_LANG_ZH, "SD卡与管理"),
    TRANSLATION("spktr.item_sel_rcp",     S5_LANG_EN, "Recipe"),
    TRANSLATION("spktr.item_sel_rcp",     S5_LANG_ZH, "选择配方"),
    TRANSLATION("spktr.item_status",      S5_LANG_EN, "Status"),
    TRANSLATION("spktr.item_status",      S5_LANG_ZH, "运行状态"),
    TRANSLATION("spktr.item_usm",         S5_LANG_EN, "Scanner USM"),
    TRANSLATION("spktr.item_usm",         S5_LANG_ZH, "底扫锐化 USM"),
    TRANSLATION("spktr.item_ver",         S5_LANG_EN, "Version"),
    TRANSLATION("spktr.item_ver",         S5_LANG_ZH, "插件版本"),
    TRANSLATION("spktr.item_vlog_chk",    S5_LANG_EN, "V-Log Check"),
    TRANSLATION("spktr.item_vlog_chk",    S5_LANG_ZH, "V-Log 检测"),
    TRANSLATION("spktr.item_y_cc",        S5_LANG_EN, "Yellow CC"),
    TRANSLATION("spktr.item_y_cc",        S5_LANG_ZH, "黄色滤片 CC"),
    TRANSLATION("spktr.loaded_pfx",       S5_LANG_EN, "Loaded "),
    TRANSLATION("spktr.loaded_pfx",       S5_LANG_ZH, "已加载 "),
    TRANSLATION("spktr.lsb_first",        S5_LANG_EN, "LSB-first"),
    TRANSLATION("spktr.lsb_first",        S5_LANG_ZH, "低位优先"),
    TRANSLATION("spktr.msb_first",        S5_LANG_EN, "MSB-first"),
    TRANSLATION("spktr.msb_first",        S5_LANG_ZH, "高位优先"),
    TRANSLATION("spktr.new_pfx",          S5_LANG_EN, "New: "),
    TRANSLATION("spktr.new_pfx",          S5_LANG_ZH, "已新建: "),
    TRANSLATION("spktr.no_rcp_sd",        S5_LANG_EN, "No RECIPES.JSN on SD"),
    TRANSLATION("spktr.no_rcp_sd",        S5_LANG_ZH, "SD卡无 RECIPES.JSN"),
    TRANSLATION("spktr.off",              S5_LANG_EN, "Off"),
    TRANSLATION("spktr.off",              S5_LANG_ZH, "关闭"),
    TRANSLATION("spktr.pg_dk2",           S5_LANG_EN, "More Darkroom"),
    TRANSLATION("spktr.pg_dk2",           S5_LANG_ZH, "高级暗房"),
    TRANSLATION("spktr.pg_ren",           S5_LANG_EN, "Rename Recipe"),
    TRANSLATION("spktr.pg_ren",           S5_LANG_ZH, "重命名配方"),
    TRANSLATION("spktr.pg_sd",            S5_LANG_EN, "Recipe SD"),
    TRANSLATION("spktr.pg_sd",            S5_LANG_ZH, "SD卡管理"),
    TRANSLATION("spktr.rcp_custom",       S5_LANG_EN, "(Custom)"),
    TRANSLATION("spktr.rcp_custom",       S5_LANG_ZH, "(自定义)"),
    TRANSLATION("spktr.rcp_empty",        S5_LANG_EN, "(Empty)"),
    TRANSLATION("spktr.rcp_empty",        S5_LANG_ZH, "(空)"),
    TRANSLATION("spktr.recipes_sfx",      S5_LANG_EN, " recipe(s)"),
    TRANSLATION("spktr.recipes_sfx",      S5_LANG_ZH, " 个配方"),
    TRANSLATION("spktr.ren_add",          S5_LANG_EN, " (Add)"),
    TRANSLATION("spktr.ren_add",          S5_LANG_ZH, " (追加)"),
    TRANSLATION("spktr.ren_space",        S5_LANG_EN, "<Space>"),
    TRANSLATION("spktr.ren_space",        S5_LANG_ZH, "<空格>"),
    TRANSLATION("spktr.renamed_pfx",      S5_LANG_EN, "Renamed: "),
    TRANSLATION("spktr.renamed_pfx",      S5_LANG_ZH, "已重命名: "),
    TRANSLATION("spktr.saved_pfx",        S5_LANG_EN, "Saved: "),
    TRANSLATION("spktr.saved_pfx",        S5_LANG_ZH, "已保存: "),
    TRANSLATION("spktr.scan_print",       S5_LANG_EN, "Print"),
    TRANSLATION("spktr.scan_print",       S5_LANG_ZH, "暗房印相"),
    TRANSLATION("spktr.scan_slide",       S5_LANG_EN, "Slide/Scan"),
    TRANSLATION("spktr.scan_slide",       S5_LANG_ZH, "正片/底扫"),
    TRANSLATION("spktr.sd_err_pfx",       S5_LANG_EN, "SD Err: "),
    TRANSLATION("spktr.sd_err_pfx",       S5_LANG_ZH, "SD卡错误: "),
    TRANSLATION("spktr.st_beta",          S5_LANG_EN, "BETA "),
    TRANSLATION("spktr.st_beta",          S5_LANG_ZH, "测试 "),
    TRANSLATION("spktr.st_diff_off",      S5_LANG_EN, "Off (No optical filter)"),
    TRANSLATION("spktr.st_diff_off",      S5_LANG_ZH, "关闭 (无柔光滤镜)"),
    TRANSLATION("spktr.st_hlg_on",        S5_LANG_EN, "HLG ON (Use V-Log for JPG)"),
    TRANSLATION("spktr.st_hlg_on",        S5_LANG_ZH, "HLG 已开 (JPG请用V-Log)"),
    TRANSLATION("spktr.st_hooks",         S5_LANG_EN, "Hooks "),
    TRANSLATION("spktr.st_hooks",         S5_LANG_ZH, "钩子 "),
    TRANSLATION("spktr.st_load_err",      S5_LANG_EN, "BETA: ERR LOAD STOCK"),
    TRANSLATION("spktr.st_load_err",      S5_LANG_ZH, "测试版: 胶片加载失败"),
    TRANSLATION("spktr.st_no_core",       S5_LANG_EN, "BETA: NO A:\\SPK\\CORE.SPK"),
    TRANSLATION("spktr.st_no_core",       S5_LANG_ZH, "测试版: 缺 A:\\SPK\\CORE.SPK"),
    TRANSLATION("spktr.st_nohsp",         S5_LANG_EN, "/3 (No HSP)"),
    TRANSLATION("spktr.st_nohsp",         S5_LANG_ZH, "/3 (无HSP)"),
    TRANSLATION("spktr.st_novlog",        S5_LANG_EN, "!NO-VLOG "),
    TRANSLATION("spktr.st_novlog",        S5_LANG_ZH, "!非V-Log "),
    TRANSLATION("spktr.st_vlog_off",      S5_LANG_EN, "! OFF (Set V-Log!)"),
    TRANSLATION("spktr.st_vlog_off",      S5_LANG_ZH, "! 未开启 (请设V-Log!)"),
    TRANSLATION("spktr.st_vlog_on",       S5_LANG_EN, "V-Log ON (Optimal)"),
    TRANSLATION("spktr.st_vlog_on",       S5_LANG_ZH, "V-Log 已开 (最佳)"),
    TRANSLATION("spktr.tab",              S5_LANG_EN, "Spektra Beta"),
    TRANSLATION("spktr.tab",              S5_LANG_ZH, "胶片模拟"),
    TRANSLATION("spktr.tab_dark",         S5_LANG_EN, "Darkroom"),
    TRANSLATION("spktr.tab_dark",         S5_LANG_ZH, "暗房冲印"),
    TRANSLATION("spktr.tab_diff",         S5_LANG_EN, "Diffusion"),
    TRANSLATION("spktr.tab_diff",         S5_LANG_ZH, "柔光滤镜"),
    TRANSLATION("spktr.tab_film",         S5_LANG_EN, "Film Stock"),
    TRANSLATION("spktr.tab_film",         S5_LANG_ZH, "胶片型号"),
    TRANSLATION("spktr.tab_hsp",          S5_LANG_EN, "Grid & HSP"),
    TRANSLATION("spktr.tab_hsp",          S5_LANG_ZH, "网格与HSP"),
    TRANSLATION("spktr.tab_opt",          S5_LANG_EN, "Optics & FX"),
    TRANSLATION("spktr.tab_opt",          S5_LANG_ZH, "光学特效"),
    TRANSLATION("spktr.tab_rcp",          S5_LANG_EN, "Recipes"),
    TRANSLATION("spktr.tab_rcp",          S5_LANG_ZH, "配方管理"),
    TRANSLATION("spktr.toast_app_fail",   S5_LANG_EN, "Apply failed (CORE.SPK?)"),
    TRANSLATION("spktr.toast_app_fail",   S5_LANG_ZH, "应用失败 (缺CORE.SPK?)"),
    TRANSLATION("spktr.toast_bake_fail",  S5_LANG_EN, "Bake failed (CORE.SPK?)"),
    TRANSLATION("spktr.toast_bake_fail",  S5_LANG_ZH, "烘焙失败 (缺CORE.SPK?)"),
    TRANSLATION("spktr.toast_del_sd_err", S5_LANG_EN, "Deleted (SD save err)"),
    TRANSLATION("spktr.toast_del_sd_err", S5_LANG_ZH, "已删除 (SD保存失败)"),
    TRANSLATION("spktr.toast_hlg_note",   S5_LANG_EN, "Note: HLG active (V-Log for JPG)"),
    TRANSLATION("spktr.toast_hlg_note",   S5_LANG_ZH, "提示: 当前为HLG (JPG请用V-Log)"),
    TRANSLATION("spktr.toast_load_fail",  S5_LANG_EN, "Load film failed (CORE.SPK?)"),
    TRANSLATION("spktr.toast_load_fail",  S5_LANG_ZH, "加载胶片失败 (缺CORE.SPK?)"),
    TRANSLATION("spktr.toast_name_empty", S5_LANG_EN, "Name cannot be empty"),
    TRANSLATION("spktr.toast_name_empty", S5_LANG_ZH, "名称不能为空"),
    TRANSLATION("spktr.toast_need_hlg",   S5_LANG_EN, "Shoot 1 HLG photo first"),
    TRANSLATION("spktr.toast_need_hlg",   S5_LANG_ZH, "请先拍摄 1 张 HLG 照片"),
    TRANSLATION("spktr.toast_need_log",   S5_LANG_EN, "Enable Debug Log in Global Settings"),
    TRANSLATION("spktr.toast_need_log",   S5_LANG_ZH, "请先在全局设置中开启调试日志"),
    TRANSLATION("spktr.toast_no_core",    S5_LANG_EN, "Missing A:\\SPK\\CORE.SPK"),
    TRANSLATION("spktr.toast_no_core",    S5_LANG_ZH, "缺少 A:\\SPK\\CORE.SPK"),
    TRANSLATION("spktr.toast_no_imp",     S5_LANG_EN, "No new IMPORT/Rxx.JSN"),
    TRANSLATION("spktr.toast_no_imp",     S5_LANG_ZH, "未发现新 IMPORT/Rxx.JSN"),
    TRANSLATION("spktr.toast_no_rcp_app", S5_LANG_EN, "No recipe to apply"),
    TRANSLATION("spktr.toast_no_rcp_app", S5_LANG_ZH, "无配方可应用"),
    TRANSLATION("spktr.toast_no_rcp_cpy", S5_LANG_EN, "No recipe to copy"),
    TRANSLATION("spktr.toast_no_rcp_cpy", S5_LANG_ZH, "无配方可复制"),
    TRANSLATION("spktr.toast_no_rcp_del", S5_LANG_EN, "No recipe to delete"),
    TRANSLATION("spktr.toast_no_rcp_del", S5_LANG_ZH, "无配方可删除"),
    TRANSLATION("spktr.toast_no_rcp_exp", S5_LANG_EN, "No recipe to export"),
    TRANSLATION("spktr.toast_no_rcp_exp", S5_LANG_ZH, "无配方可导出"),
    TRANSLATION("spktr.toast_no_rcp_sel", S5_LANG_EN, "No recipe selected"),
    TRANSLATION("spktr.toast_no_rcp_sel", S5_LANG_ZH, "未选中配方"),
    TRANSLATION("spktr.toast_prb_fail",   S5_LANG_EN, "Probe dump failed"),
    TRANSLATION("spktr.toast_prb_fail",   S5_LANG_ZH, "探针导出失败"),
    TRANSLATION("spktr.toast_prb_ok",     S5_LANG_EN, "Saved SPK\\HSP_PRB.BIN"),
    TRANSLATION("spktr.toast_prb_ok",     S5_LANG_ZH, "已保存 SPK\\HSP_PRB.BIN"),
    TRANSLATION("spktr.toast_rcp_del",    S5_LANG_EN, "Recipe deleted"),
    TRANSLATION("spktr.toast_rcp_del",    S5_LANG_ZH, "配方已删除"),
    TRANSLATION("spktr.toast_rcp_full",   S5_LANG_EN, "Recipe list full (24)"),
    TRANSLATION("spktr.toast_rcp_full",   S5_LANG_ZH, "配方列表已满 (24)"),
    TRANSLATION("spktr.toast_reset_nocore", S5_LANG_EN, "Reset (CORE.SPK missing)"),
    TRANSLATION("spktr.toast_reset_nocore", S5_LANG_ZH, "已重置 (缺少 CORE.SPK)"),
    TRANSLATION("spktr.toast_reset_ok",   S5_LANG_EN, "SpektraFilm reset"),
    TRANSLATION("spktr.toast_reset_ok",   S5_LANG_ZH, "SpektraFilm 已重置"),
    TRANSLATION("spktr.toast_vlog_warn",  S5_LANG_EN, "Warn: Set Photo Style -> V-Log!"),
    TRANSLATION("spktr.toast_vlog_warn",  S5_LANG_ZH, "警告: 请将照片格调设为 V-Log!"),
};

typedef int (*hsp_enc_fn)(void *this_obj, void *param);
typedef int (*hsp_conv_fn)(void *conv_cfg, void *buf_desc, void *out_desc);
typedef int (*hsp_send_fn)(void *param, void *res, void *cb);

/* 07_postboot3.bin TIFF / EXIF IFD writer ABI (verified @ 0x078B061E & 0x078B0588) */
typedef struct {
    uint16_t magic;       /* +0x00: 0x002A */
    uint16_t pad;
    uint8_t *tiff_base;   /* +0x04: TIFF header base ("II*\0") */
    uint32_t endian;      /* +0x08: 0=LE ("II"), 1=BE ("MM") */
} S5TiffCtx;

typedef struct S5ExifTagDesc S5ExifTagDesc;
typedef struct S5IfdDesc     S5IfdDesc;

typedef int (*s5_exif_tag_fn)(S5TiffCtx *tiff, uint32_t entry_off,
                              S5IfdDesc *ifd_desc, S5ExifTagDesc *tag_desc,
                              uint32_t field_off);

struct S5ExifTagDesc {
    uint16_t       tag;       /* +0x00 */
    uint16_t       type;      /* +0x02: 2=ASCII */
    uint32_t       count;     /* +0x04 */
    uint32_t       field_off; /* +0x08 */
    s5_exif_tag_fn writer;    /* +0x0C: Thumb |1 */
};

struct S5IfdDesc {
    void          *meta_ctx;  /* +0x00 */
    uint32_t       unk04;     /* +0x04 */
    S5ExifTagDesc *table;     /* +0x08 */
    uint32_t       count;     /* +0x0C */
    uint32_t       ifd_off;   /* +0x10 */
    uint32_t       data_off;  /* +0x14 */
};

typedef struct {
    S5TiffCtx *tiff;         /* +0x00 */
    S5IfdDesc *ifd_desc;     /* +0x04 */
    uint32_t   entry_cursor; /* +0x08 */
    uint32_t   next_ifd_off; /* +0x0C */
} S5IfdWriterState;

typedef void (*exif_ifd_write_fn)(S5IfdWriterState *state, uint32_t *out_end_off);

/* Persistent user configuration (stored in A/B KV blob "cfg", clean v2 SPK6 schema) */
#define SPK_CFG_MAGIC    0x364B5053u /* "SPK6" (Full upstream spektrafilm physical parity) */

static const uint16_t SPK_FMT_MM_X10[4] = { 160u, 240u, 350u, 600u };

typedef struct {
    uint32_t magic;
    int32_t  enabled;          /* 0=OFF, 1=ON */
    int32_t  film_idx;         /* 0..19 */
    int32_t  print_idx;        /* 0..7 */
    int32_t  scan_film;        /* 0=Neg->Print, 1=Direct Film/Slide Scan */
    int32_t  input_cs;         /* 0=Auto(0x08CC1864), 1=V-Log, 2=sRGB/709, 3=HLG */
    int32_t  lv_sync;          /* 0=OFF, 1=ON (Live View 9^3 0xBEEF preview) */
    int32_t  grid_mode;        /* 0=17^3 Fast, 1=33^3 High (default!) */
    int32_t  gc_mode;          /* 0=CAM16-UCS (default!), 1=Oklch, 2=ACES-RGC, 3=Off */
    int32_t  film_fmt;         /* 0=16mm, 1=24mm Half, 2=35mm FF (default!), 3=60mm MF */
    int32_t  ev_x10;           /* -20..+20 (-2.0..+2.0 EV) */
    int32_t  film_gamma;       /* 70..150 (0.70..1.50) */
    int32_t  y_shift;          /* -40..+40 CC */
    int32_t  m_shift;          /* -40..+40 CC */
    int32_t  print_exp_x10;    /* -20..+20 (-2.0..+2.0 EV print exposure) */
    int32_t  print_gamma;      /* 70..150 (s023 global print gamma) */
    int32_t  print_gamma_fast; /* 70..150 (s023 fast/toe sub-layer gamma) */
    int32_t  print_gamma_slow; /* 70..150 (s023 slow/shoulder sub-layer gamma) */
    int32_t  preflash_pct;     /* 0..100 (0..0.10 neutral preflash) */
    int32_t  dev_exhaust;      /* 0..100 % */
    int32_t  dir_pct;          /* 0..150 % */
    int32_t  glare_x100;       /* 0..200 (0.00%..2.00%, def 3 = 0.03% upstream!) */
    int32_t  scatter_pct;      /* 0..200 % (100 = 1.0x upstream in-emulsion scatter) */
    int32_t  hal_pct;          /* 0..300 % (100 = 1.0x stock physical halation) */
    int32_t  boost_ev_x10;     /* 0..60 (0.0..6.0 EV highlight reconstruction) */
    int32_t  grain_pct;        /* 0..200 % (100 = 1.0x physical stock+format grain) */
    int32_t  grain_cloud;      /* 0=Fine(1x), 1=DyeCloud(3x3) */
    int32_t  usm_pct;          /* 0..100 % (70 = 0.70 upstream scanner USM default!) */
    int32_t  sel_recipe;                     /* Selected recipe index (0..SPK_MAX_RECIPES-1) */
    char     active_recipe[SPK_RCP_NAME_MAX]; /* Active recipe name (written to EXIF!) */
    int32_t  hsp_mode;         /* 0=Off, 1=Probe, 2=SDR-HLG, 3=HDR-Film */
    int32_t  hsp_lsb_msb;      /* 0=LSB-first, 1=MSB-first (8+2 2-bit bit-order) */
    int32_t  diff_family;      /* 0=Off, 1=Glimmerglass, 2=Black Pro-Mist, 3=Pro-Mist, 4=CineBloom */
    int32_t  diff_strength;    /* 0=1/8, 1=1/4, 2=1/2, 3=1, 4=2 */
    int32_t  diff_scale;       /* 50..200 % (spatial_scale 0.5..2.0) */
    int32_t  diff_warmth;      /* -100..+100 (-1.00..+1.00 additive warmth bias) */
} SpkUserCfg;

/* Unified 3-Core SMP Job Descriptor */
enum {
    SPK_JOB_BAKE_LUT        = 1u,
    SPK_JOB_OPT_EXTRACT     = 2u,
    SPK_JOB_OPT_SOLVE       = 3u,
    SPK_JOB_RENDER_17       = 4u,
    SPK_JOB_RENDER_33       = 5u,
    SPK_JOB_BAKE_LUT10      = 6u,
    SPK_JOB_OPT_EXTRACT_HSP = 7u,
    SPK_JOB_RENDER_HSP10    = 8u,
};

typedef struct {
    uint32_t          kind;
    /* Bake job fields */
    uint32_t          bake_grid;
    SpkBakeParams     bake_p;
    /* Image job fields (8-bit CDU) */
    uint32_t          y_va;
    uint32_t          c_va;
    uint32_t          w;
    uint32_t          h;
    uint32_t          ys;
    uint32_t          cs;
    int               y_cached;
    int               c_cached;
    int               is_nv16;
    uint32_t          phys_row0; /* First physical frame row of active slice (0..phys_h-1) */
    uint32_t          phys_step; /* Physical row increment per slice row (1 full, k strided) */
    uint32_t          phys_h;    /* Full physical frame height (for seamless optical map) */
    uint32_t          dith_mul;  /* 2x2 Bayer physical row parity: (row * dith_mul + dith_add) & 1 */
    uint32_t          dith_add;
    /* 10-bit HSP 8+2 Split-Plane fields */
    uint32_t          yl_va;
    uint32_t          cl_va;
    uint32_t          lsb_s;
    int               yl_cached;
    int               cl_cached;
    int               hsp_c_signed;
    int               hsp_msb_first;
    /* Linear-irradiance Optics (Diffusion + Scatter + Halation + Boost) & Post-LUT FX */
    int               do_opt;
    SpkOptPlan        opt_plan;
    int32_t           grain_scale_pct;
    int               grain_3x3;
    int32_t           usm_q8;
    uint32_t          seed_base;
} SpkSmpJob;

/* ============================================================================
 * Minimal Static BSS (~13 KB in RWX Arena; large ~4.3 MiB buffers on Managed Heap)
 * ============================================================================ */

static const S5CoreApi *s_api           = 0;
static S5KvHandle       s_kv            = S5_KV_INVALID_HANDLE;
static S5PhotoHandle    s_photo_h       = S5_PHOTO_INVALID_HANDLE;
static S5UiHandle       s_vlog_hud      = S5_UI_INVALID_HANDLE;
static s5_lv_style_fn   s_orig_lv_hlg   = 0;
static s5_lv_style_fn   s_orig_lv_gate  = 0;
static s5_lv_apply_fn   s_orig_lv_apply = 0;
static exif_ifd_write_fn s_orig_ifd_wr  = 0;
static S5HookId         s_exif_hook_id  = -1;
static volatile uint32_t s_exif_lock    = 0u;
static volatile uint32_t s_hsp_busy     = 0u;
static uint32_t         s_exif_hits     = 0u;
static S5ExifTagDesc    s_ifd0_tbl[EXIF_JPEG_IFD0_CNT + 1u];
static char             s_exif_desc[224];
static char             s_exif_sw_tmp[S5_PHOTO_EXIF_NOTE_MAX];

/* 05_postboot1 + 07_postboot3 10-bit HLG Photo (.HSP / HEVC Main10) hooks & probe state */
static hsp_enc_fn         s_orig_hsp_enc     = 0;
static hsp_conv_fn        s_orig_hsp_conv    = 0;
static hsp_send_fn        s_orig_hsp_send    = 0;
static S5HookId           s_hsp_hook_id      = -1;
static S5HookId           s_hsp_conv_hook_id = -1;
static S5HookId           s_hsp_send_hook_id = -1;
static volatile uint32_t  s_hsp_lock         = 0u;
static uint32_t           s_hsp_hits         = 0u;
static uint32_t           s_last_hsp_ms      = 0u;
static uint32_t           s_prev_hsp_ym      = 0u;
static uint32_t           s_prev_hsp_cm      = 0u;
static uint32_t           s_prev_hsp_w       = 0u;
static uint32_t           s_prev_hsp_h       = 0u;
static SpkHspUncompPlanes s_hsp_uncomp;
static SpkHspProbeSnap    s_hsp_snap         __attribute__((aligned(32)));

/* SD JSON Recipe library & Scheme-1 inline rename state (~3.2 KB BSS; zero heap!) */
static SpkRecipe        s_recipes[SPK_MAX_RECIPES];
static SpkRecipe        s_imp_tmp[SPK_MAX_RECIPES];
static uint32_t         s_rcp_count    = 0u;
static int32_t          s_rcp_sel      = 0;
static uint8_t          s_rcp_io_buf[SPK_RCP_IO_BUF_SZ] __attribute__((aligned(32)));
static char             s_rename_buf[SPK_RCP_NAME_MAX];
static int32_t          s_rename_pos   = 0;

/* ============================================================================
 * Managed Dynamic DRAM Heap Block (~4.28 MiB via api->heap_alloc, 64B aligned)
 *
 * Keeps spktr.s5p static .bss tiny (~12 KB in RWX Arena, zero Gate 3 warning!)
 * while placing spectral assets, 33^3 LUT, 24MP spatial scratch, and 420x280
 * float32 linear-irradiance optical diffusion/halation buffers in Luminol's
 * 16 MiB Bank-0 Cached Managed DRAM Heap (4.92 MiB PB3 fallback in QEMU).
 * ============================================================================ */

typedef struct __attribute__((aligned(64))) {
    /* Active spectral assets (~90 KB) */
    SpkCoreFile  core        __attribute__((aligned(64)));
    SpkFilmFile  film        __attribute__((aligned(64)));
    SpkPrintFile print       __attribute__((aligned(64)));
    SpkBakeCtx   ctx         __attribute__((aligned(64)));
    /* Active baked Direct-YCbCr LUT tables (~179.6 KB; lut_y holds 17^3 or 33^3 compact Y!) */
    uint32_t     lut_ycbcr[SPK_YCBCR33_NODES] __attribute__((aligned(64)));
    uint8_t      lut_y[SPK_YCBCR33_NODES]     __attribute__((aligned(64)));
    /* Fast 1D Linear Transfer-Function LUTs (~7.1 KB) */
    float        opt_dec_u8[256]                  __attribute__((aligned(64)));
    float        opt_enc_srgb[513]                __attribute__((aligned(64)));
    float        opt_dec_u10[1024]                __attribute__((aligned(64)));
    uint8_t      opt_tf_cs;                       /* Cached CS for opt_dec_u8 (0xFF=uninit) */
    uint8_t      opt_tf_pad[63];
    /* 3-Core Lock-Free Linear Irradiance Optical Planes (420x280x3 x3 = ~4.05 MiB) */
    float        opt_line[3][SPK_OPT_MAX_DIM * 4u] __attribute__((aligned(64)));
    float        opt_src[3][SPK_OPT_MAX_PIX]      __attribute__((aligned(64)));
    float        opt_acc[3][SPK_OPT_MAX_PIX]      __attribute__((aligned(64)));
    float        opt_tmp[3][SPK_OPT_MAX_PIX]      __attribute__((aligned(64)));
    /* 3-Core Lock-Free 3-Row Grain Hash Ring Buffers (~109 KB total) */
    SpkGrainRing  grain_ring[3]                   __attribute__((aligned(64)));
    /* 3-Core Lock-Free NEON Optics & HSP10 Scratchpads (~2.2 KB total; protects 2 KiB CDU stack!) */
    SpkOptScratch opt_scratch[3]                  __attribute__((aligned(64)));
} SpkHeapBuf;

static SpkHeapBuf *s_hb = 0;

#define s_core         (s_hb->core)
#define s_film         (s_hb->film)
#define s_print        (s_hb->print)
#define s_ctx          (s_hb->ctx)
#define s_lut_ycbcr    (s_hb->lut_ycbcr)
#define s_lut_y        (s_hb->lut_y)
#define s_opt_dec_u8   (s_hb->opt_dec_u8)
#define s_opt_enc_srgb (s_hb->opt_enc_srgb)
#define s_opt_dec_u10  (s_hb->opt_dec_u10)
#define s_opt_line     (s_hb->opt_line)
#define s_opt_src      (s_hb->opt_src)
#define s_opt_acc      (s_hb->opt_acc)
#define s_opt_tmp      (s_hb->opt_tmp)
#define s_grain_ring   (s_hb->grain_ring)
#define s_opt_scratch  (s_hb->opt_scratch)

/* Live View 9^3 0xBEEF hardware LUT stays in static RWX Arena (2.9 KB, 32B aligned) */
static uint16_t         s_beef9[SPK_BEEF9_WORDS]      __attribute__((aligned(32)));
static S5LvLutState     s_lv;

/* 3-Core SMP worker pool (common/s5_smp_pool.h V2 pri=222 clean-exit, 4 KiB stacks per worker) */
static uint32_t         s_w_stk[2][1024] __attribute__((aligned(64)));
static S5SmpPool        s_smp           __attribute__((aligned(64)));
static SpkSmpJob        s_job           __attribute__((aligned(32)));

/* Runtime & UI state */
static SpkUserCfg       s_cfg;
static uint8_t          s_core_ok            = 0u;
static uint8_t          s_ready              = 0u;
static uint8_t          s_beef_ready         = 0u;
static uint8_t          s_active_grid        = 33u;
static uint8_t          s_baked_cs           = 0xFFu; /* Effective engine CS (0=V-Log, 1=sRGB/709, 2=HLG) */
static uint8_t          s_lut_fmt            = 0u;    /* 0=8-bit sRGB/JPG, 1=10-bit HLG-SDR, 2=10-bit HLG-HDR */
static uint8_t          s_last_pipe          = 0u;    /* 0=None, 1=JPG(CDU), 2=HSP10(HEVC) */
static uint8_t          s_loaded_drv         = 0u;
static int32_t          s_loaded_film        = -1;
static int32_t          s_loaded_prnt        = -1;
static uint32_t         s_last_bake_ms       = 0u;
static uint32_t         s_last_cdu_ms        = 0u;
static uint32_t         s_cdu_hits           = 0u;
static uint32_t         s_cfg_gen            = 1u;
/* Serializes shared s_hb/s_smp between Core Photo Pipeline (CDU) and 10-bit .HSP encoder */
static S5CduLock        s_render_lock;
/* Pass-1 -> Pass-2 optical field cache (avoids mixing graded/ungraded rows on Pass 2!) */
static uint32_t         s_opt_cache_y_va    = 0u;
static uint32_t         s_opt_cache_c_va    = 0u;
static uint32_t         s_opt_cache_w       = 0u;
static uint32_t         s_opt_cache_cfg_gen = 0u;
static uint32_t         s_opt_cache_seed    = 0u;
static SpkOptPlan       s_opt_cache_plan;
static uint8_t          s_opt_cache_valid   = 0u;

/* ============================================================================
 * Small Zero-Dependency Helpers
 * ============================================================================ */

static void byte_copy(void *dst, const void *src, uint32_t n) {
    volatile uint8_t *d = (volatile uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (uint32_t i = 0u; i < n; ++i) d[i] = s[i];
}

static inline uint32_t get32_le(const unsigned char *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline void put32_le(unsigned char *p, uint32_t v) {
    p[0] = (unsigned char)(v & 0xFFu);
    p[1] = (unsigned char)((v >> 8) & 0xFFu);
    p[2] = (unsigned char)((v >> 16) & 0xFFu);
    p[3] = (unsigned char)((v >> 24) & 0xFFu);
}

static uint32_t calc_crc32(const uint8_t *data, uint32_t len) {
    static const uint32_t LUT[16] = {
        0x00000000u, 0x1DB71064u, 0x3B6E20C8u, 0x26D930ACu,
        0x76DC4190u, 0x6B6B51F4u, 0x4DB26158u, 0x5005713Cu,
        0xEDB88320u, 0xF00F9344u, 0xD6D6A3E8u, 0xCB61B38Cu,
        0x9B64C2B0u, 0x86D3D2D4u, 0xA00AE278u, 0xBDBDF21Cu,
    };
    uint32_t crc = 0xFFFFFFFFu;
    for (uint32_t i = 0u; i < len; ++i) {
        crc ^= data[i];
        crc = (crc >> 4) ^ LUT[crc & 0xFu];
        crc = (crc >> 4) ^ LUT[crc & 0xFu];
    }
    return ~crc;
}

static void str_append(char *dst, uint32_t *pos, uint32_t cap, const char *s) {
    while (*s && *pos + 1u < cap)
        dst[(*pos)++] = *s++;
    dst[*pos] = '\0';
}

static void str_append_n(char *dst, uint32_t *pos, uint32_t cap, const char *s, uint32_t max_n) {
    for (uint32_t i = 0u; i < max_n && s[i] && *pos + 1u < cap; ++i) {
        uint8_t ch = (uint8_t)s[i];
        if (ch >= 0x20u && ch <= 0x7Eu)
            dst[(*pos)++] = (char)ch;
    }
    dst[*pos] = '\0';
}

static void maybe_ensure_exif_hook(void);
static void maybe_ensure_hsp_hook(void);

static void str_append_u32(char *dst, uint32_t *pos, uint32_t cap, uint32_t v) {
    char tmp[12];
    uint32_t n = 0u;
    if (v == 0u) {
        if (*pos + 1u < cap) dst[(*pos)++] = '0';
        dst[*pos] = '\0';
        return;
    }
    while (v > 0u && n < sizeof(tmp)) {
        tmp[n++] = (char)('0' + (v % 10u));
        v /= 10u;
    }
    while (n > 0u && *pos + 1u < cap)
        dst[(*pos)++] = tmp[--n];
    dst[*pos] = '\0';
}

static void str_append_i32(char *dst, uint32_t *pos, uint32_t cap, int32_t v) {
    if (v < 0) {
        if (*pos + 1u < cap) dst[(*pos)++] = '-';
        dst[*pos] = '\0';
        str_append_u32(dst, pos, cap, (uint32_t)(-(v + 1)) + 1u);
    } else {
        str_append_u32(dst, pos, cap, (uint32_t)v);
    }
}

static void build_spk_path(char dst[28], uint8_t drv, const char *fname) {
    uint32_t pos = 0u;
    dst[pos++] = (drv == 0u) ? 'A' : 'B';
    dst[pos++] = ':'; dst[pos++] = '\\';
    dst[pos++] = 'S'; dst[pos++] = 'P'; dst[pos++] = 'K'; dst[pos++] = '\\';
    for (uint32_t i = 0u; fname[i] && pos < 27u; ++i)
        dst[pos++] = fname[i];
    dst[pos] = '\0';
}

/* Fast 4x-unrolled per-row L1/L2 D-Cache maintenance */
static inline void dcache_clean_inv_span(uint32_t addr, uint32_t span) {
    uint32_t p = addr & ~31u;
    uint32_t end = p + span;
    for (; p + 128u <= end; p += 128u) {
        uint32_t p1 = p + 32u, p2 = p + 64u, p3 = p + 96u;
        __asm__ volatile(
            "mcr p15, 0, %0, c7, c14, 1\n\t"
            "mcr p15, 0, %1, c7, c14, 1\n\t"
            "mcr p15, 0, %2, c7, c14, 1\n\t"
            "mcr p15, 0, %3, c7, c14, 1"
            :: "r"(p), "r"(p1), "r"(p2), "r"(p3) : "memory");
    }
    for (; p < end; p += 32u)
        __asm__ volatile("mcr p15, 0, %0, c7, c14, 1" :: "r"(p) : "memory");
}

static inline void dcache_clean_span(uint32_t addr, uint32_t span) {
    uint32_t p = addr & ~31u;
    uint32_t end = p + span;
    for (; p + 128u <= end; p += 128u) {
        uint32_t p1 = p + 32u, p2 = p + 64u, p3 = p + 96u;
        __asm__ volatile(
            "mcr p15, 0, %0, c7, c10, 1\n\t"
            "mcr p15, 0, %1, c7, c10, 1\n\t"
            "mcr p15, 0, %2, c7, c10, 1\n\t"
            "mcr p15, 0, %3, c7, c10, 1"
            :: "r"(p), "r"(p1), "r"(p2), "r"(p3) : "memory");
    }
    for (; p < end; p += 32u)
        __asm__ volatile("mcr p15, 0, %0, c7, c10, 1" :: "r"(p) : "memory");
}

/* CDU DRAM address translation provided by sdk/include/common/s5_photo_cdu.h */

/* ============================================================================
 * Verified DC-S5 9^3 0xBEEF Octant Permutation + Live View Hardware Sync
 * ============================================================================ */

static const uint16_t BEEF9_SLOT_OFF[729] = {
    0, 125, 1, 126, 2, 127, 3, 128, 96, 405, 505, 406, 506, 407, 507, 408,
    508, 485, 16, 141, 17, 142, 18, 143, 19, 144, 100, 421, 521, 422, 522, 423,
    523, 424, 524, 489, 32, 157, 33, 158, 34, 159, 35, 160, 104, 437, 537, 438,
    538, 439, 539, 440, 540, 493, 48, 173, 49, 174, 50, 175, 51, 176, 108, 453,
    553, 454, 554, 455, 555, 456, 556, 497, 64, 189, 65, 190, 66, 191, 67, 192,
    116, 225, 325, 226, 326, 227, 327, 228, 328, 305, 585, 665, 586, 666, 587, 667,
    588, 668, 649, 241, 341, 242, 342, 243, 343, 244, 344, 309, 601, 681, 602, 682,
    603, 683, 604, 684, 653, 257, 357, 258, 358, 259, 359, 260, 360, 313, 617, 697,
    618, 698, 619, 699, 620, 700, 657, 273, 373, 274, 374, 275, 375, 276, 376, 317,
    633, 713, 634, 714, 635, 715, 636, 716, 661, 289, 389, 290, 390, 291, 391, 292,
    392, 321, 4, 129, 5, 130, 6, 131, 7, 132, 97, 409, 509, 410, 510, 411,
    511, 412, 512, 486, 20, 145, 21, 146, 22, 147, 23, 148, 101, 425, 525, 426,
    526, 427, 527, 428, 528, 490, 36, 161, 37, 162, 38, 163, 39, 164, 105, 441,
    541, 442, 542, 443, 543, 444, 544, 494, 52, 177, 53, 178, 54, 179, 55, 180,
    109, 457, 557, 458, 558, 459, 559, 460, 560, 498, 68, 193, 69, 194, 70, 195,
    71, 196, 117, 229, 329, 230, 330, 231, 331, 232, 332, 306, 589, 669, 590, 670,
    591, 671, 592, 672, 650, 245, 345, 246, 346, 247, 347, 248, 348, 310, 605, 685,
    606, 686, 607, 687, 608, 688, 654, 261, 361, 262, 362, 263, 363, 264, 364, 314,
    621, 701, 622, 702, 623, 703, 624, 704, 658, 277, 377, 278, 378, 279, 379, 280,
    380, 318, 637, 717, 638, 718, 639, 719, 640, 720, 662, 293, 393, 294, 394, 295,
    395, 296, 396, 322, 8, 133, 9, 134, 10, 135, 11, 136, 98, 413, 513, 414,
    514, 415, 515, 416, 516, 487, 24, 149, 25, 150, 26, 151, 27, 152, 102, 429,
    529, 430, 530, 431, 531, 432, 532, 491, 40, 165, 41, 166, 42, 167, 43, 168,
    106, 445, 545, 446, 546, 447, 547, 448, 548, 495, 56, 181, 57, 182, 58, 183,
    59, 184, 110, 461, 561, 462, 562, 463, 563, 464, 564, 499, 72, 197, 73, 198,
    74, 199, 75, 200, 118, 233, 333, 234, 334, 235, 335, 236, 336, 307, 593, 673,
    594, 674, 595, 675, 596, 676, 651, 249, 349, 250, 350, 251, 351, 252, 352, 311,
    609, 689, 610, 690, 611, 691, 612, 692, 655, 265, 365, 266, 366, 267, 367, 268,
    368, 315, 625, 705, 626, 706, 627, 707, 628, 708, 659, 281, 381, 282, 382, 283,
    383, 284, 384, 319, 641, 721, 642, 722, 643, 723, 644, 724, 663, 297, 397, 298,
    398, 299, 399, 300, 400, 323, 12, 137, 13, 138, 14, 139, 15, 140, 99, 417,
    517, 418, 518, 419, 519, 420, 520, 488, 28, 153, 29, 154, 30, 155, 31, 156,
    103, 433, 533, 434, 534, 435, 535, 436, 536, 492, 44, 169, 45, 170, 46, 171,
    47, 172, 107, 449, 549, 450, 550, 451, 551, 452, 552, 496, 60, 185, 61, 186,
    62, 187, 63, 188, 111, 465, 565, 466, 566, 467, 567, 468, 568, 500, 76, 201,
    77, 202, 78, 203, 79, 204, 119, 237, 337, 238, 338, 239, 339, 240, 340, 308,
    597, 677, 598, 678, 599, 679, 600, 680, 652, 253, 353, 254, 354, 255, 355, 256,
    356, 312, 613, 693, 614, 694, 615, 695, 616, 696, 656, 269, 369, 270, 370, 271,
    371, 272, 372, 316, 629, 709, 630, 710, 631, 711, 632, 712, 660, 285, 385, 286,
    386, 287, 387, 288, 388, 320, 645, 725, 646, 726, 647, 727, 648, 728, 664, 301,
    401, 302, 402, 303, 403, 304, 404, 324, 80, 205, 81, 206, 82, 207, 83, 208,
    120, 469, 569, 470, 570, 471, 571, 472, 572, 501, 84, 209, 85, 210, 86, 211,
    87, 212, 121, 473, 573, 474, 574, 475, 575, 476, 576, 502, 88, 213, 89, 214,
    90, 215, 91, 216, 122, 477, 577, 478, 578, 479, 579, 480, 580, 503, 92, 217,
    93, 218, 94, 219, 95, 220, 123, 481, 581, 482, 582, 483, 583, 484, 584, 504,
    112, 221, 113, 222, 114, 223, 115, 224, 124
};

/* ============================================================================
 * Live View ISP 3D-LUT Hardware Sync & Playback AVIO Guard (common/s5_lv_lut.h)
 * ============================================================================ */

static int lv_lut_should_enable(void) {
    return s_cfg.enabled && s_cfg.lv_sync && s_ready && s_beef_ready &&
           s5_lv_lut_beef_valid(&s_lv);
}

static void sync_liveview_isp(void) {
    s5_lv_lut_sync(&s_lv, lv_lut_should_enable());
}

static int hook_lv_hlg_gate(uint32_t style) {
    return s5_lv_lut_on_hlg_gate(&s_lv, style, lv_lut_should_enable(), s_orig_lv_hlg);
}

static int hook_lv_style_gate(uint32_t style) {
    /* Fast 2-cycle self-healing check in case 07_postboot3/05_postboot1 reloaded on mode switch */
    maybe_ensure_exif_hook();
    maybe_ensure_hsp_hook();
    return s5_lv_lut_on_style_gate(&s_lv, style, lv_lut_should_enable(), s_orig_lv_gate);
}

static void hook_lv_lut_apply(uint32_t slot, uint32_t lcd_en, uint32_t hdmi_en) {
    int suppress_pb = (s_cfg.enabled && s_ready) ? 1 : 0;
    s5_lv_lut_on_apply(&s_lv, slot, lcd_en, hdmi_en,
                       lv_lut_should_enable(), suppress_pb, s_orig_lv_apply);
}

/* ============================================================================
 * On-Camera 81-Wavelength Spectral Baking (9^3 0xBEEF + 17^3 / 33^3 Direct-YCbCr)
 * ============================================================================ */

static SPK_NOINLINE void bake_ycbcr_slice(uint32_t cr_i, uint32_t grid, const SpkBakeParams *bp) {
    uint32_t step = (grid == 33u) ? 8u : 16u;
    uint32_t cr_u = cr_i * step;
    if (cr_u > 255u) cr_u = 255u;
    float cr = (float)((int32_t)cr_u - 128);
    uint32_t g2 = grid * grid;
    uint32_t base_cr = cr_i * g2;

    for (uint32_t cb_i = 0u; cb_i < grid; ++cb_i) {
        uint32_t cb_u = cb_i * step;
        if (cb_u > 255u) cb_u = 255u;
        float cb = (float)((int32_t)cb_u - 128);
        uint32_t base_cb = base_cr + cb_i * grid;

        for (uint32_t y_i = 0u; y_i < grid; ++y_i) {
            uint32_t y_u = y_i * step;
            if (y_u > 255u) y_u = 255u;
            float y = (float)y_u;

            /* BT.601 Full-Range YCbCr -> RGB [0,1] */
            float r = spk_clampf((y + 1.402f * cr) * (1.0f / 255.0f), 0.0f, 1.0f);
            float g = spk_clampf((y - 0.344136f * cb - 0.714136f * cr) * (1.0f / 255.0f), 0.0f, 1.0f);
            float b = spk_clampf((y + 1.772f * cb) * (1.0f / 255.0f), 0.0f, 1.0f);

            float out[3];
            spk_eval_rgb(&s_ctx, &s_film, bp, r, g, b, out);

            float r255 = out[0] * 255.0f;
            float g255 = out[1] * 255.0f;
            float b255 = out[2] * 255.0f;
            int32_t yo  = (int32_t)(0.299f * r255 + 0.587f * g255 + 0.114f * b255 + 0.5f);
            float   cbf = -0.168736f * r255 - 0.331264f * g255 + 0.5f * b255;
            float   crf =  0.5f * r255 - 0.418688f * g255 - 0.081312f * b255;
            int32_t cbo = (int32_t)(cbf + (cbf >= 0.0f ? 0.5f : -0.5f));
            int32_t cro = (int32_t)(crf + (crf >= 0.0f ? 0.5f : -0.5f));
            uint32_t yu  = (uint32_t)spk_clamp_u8_i32(yo);
            uint32_t cbu = (uint32_t)((int32_t)spk_clamp_s8_i32(cbo) + 128);
            uint32_t cru = (uint32_t)((int32_t)spk_clamp_s8_i32(cro) + 128);

            uint32_t idx = base_cb + y_i;
            s_lut_ycbcr[idx] = yu | (cbu << 8) | (cru << 16);
            s_lut_y[idx]     = (uint8_t)yu;
        }
    }
}

/* Bake one Cr slice (0..32) of the 33^3 Packed 10:10:10 BT.2020 HLG LUT into s_lut_ycbcr.
 * Zero extra BSS RAM: reuses s_lut_ycbcr[33^3] (uint32_t: y10 | cb10<<10 | cr10<<20)! */
static SPK_NOINLINE void bake_ycbcr10_slice(uint32_t cr_i, const SpkBakeParams *bp) {
    uint32_t cr_u = cr_i * 32u;
    if (cr_u > 1023u) cr_u = 1023u;
    float cr = ((float)((int32_t)cr_u - 512)) * (1.0f / 1023.0f);
    uint32_t base_cr = cr_i * 1089u;

    for (uint32_t cb_i = 0u; cb_i < 33u; ++cb_i) {
        uint32_t cb_u = cb_i * 32u;
        if (cb_u > 1023u) cb_u = 1023u;
        float cb = ((float)((int32_t)cb_u - 512)) * (1.0f / 1023.0f);
        uint32_t base_cb = base_cr + cb_i * 33u;

        for (uint32_t y_i = 0u; y_i < 33u; ++y_i) {
            uint32_t y_u = y_i * 32u;
            if (y_u > 1023u) y_u = 1023u;
            float y = (float)y_u * (1.0f / 1023.0f);

            /* ITU-R BT.2020 NCL Full-Range YCbCr -> HLG RGB [0,1] */
            float r = spk_clampf(y + 1.474600f * cr, 0.0f, 1.0f);
            float g = spk_clampf(y - 0.164553f * cb - 0.571353f * cr, 0.0f, 1.0f);
            float b = spk_clampf(y + 1.881400f * cb, 0.0f, 1.0f);

            float out[3];
            spk_eval_rgb(&s_ctx, &s_film, bp, r, g, b, out);

            /* BT.2020 NCL HLG RGB [0,1] -> 10-bit YCbCr [0..1023] */
            float r10 = out[0] * 1023.0f;
            float g10 = out[1] * 1023.0f;
            float b10 = out[2] * 1023.0f;
            int32_t yo  = (int32_t)(0.262700f * r10 + 0.678000f * g10 + 0.059300f * b10 + 0.5f);
            float   cbf = -0.139630f * r10 - 0.360370f * g10 + 0.500000f * b10 + 512.0f;
            float   crf =  0.500000f * r10 - 0.459786f * g10 - 0.040214f * b10 + 512.0f;
            uint32_t yu  = spk_clamp_u10_i32(yo);
            uint32_t cbu = spk_clamp_u10_i32((int32_t)(cbf + 0.5f));
            uint32_t cru = spk_clamp_u10_i32((int32_t)(crf + 0.5f));

            s_lut_ycbcr[base_cb + y_i] = yu | (cbu << 10) | (cru << 20);
        }
    }
}

static void bake_beef9_all(const SpkBakeParams *bp) {
    /* Keep s_beef9[0..1] == {0xBEEF, 1} valid during in-place rebuilds! */
    for (uint32_t i = 2u + 729u * 2u; i < SPK_BEEF9_WORDS; ++i)
        s_beef9[i] = 0u;

    for (uint32_t b = 0u; b < 9u; ++b) {
        float bf = (float)b * 0.125f;
        for (uint32_t g = 0u; g < 9u; ++g) {
            float gf = (float)g * 0.125f;
            for (uint32_t r = 0u; r < 9u; ++r) {
                float rf = (float)r * 0.125f;
                float out[3];
                spk_eval_rgb(&s_ctx, &s_film, bp, rf, gf, bf, out);
                uint32_t r6 = (uint32_t)(out[0] * 63.0f + 0.5f);
                uint32_t g6 = (uint32_t)(out[1] * 63.0f + 0.5f);
                uint32_t b6 = (uint32_t)(out[2] * 63.0f + 0.5f);
                if (r6 > 63u) r6 = 63u;
                if (g6 > 63u) g6 = 63u;
                if (b6 > 63u) b6 = 63u;
                uint32_t slot = BEEF9_SLOT_OFF[b * 81u + g * 9u + r];
                s_beef9[2u + slot * 2u]      = (uint16_t)((r6 & 0x3Fu) | ((b6 & 0x3Fu) << 6) | ((g6 & 0x0Fu) << 12));
                s_beef9[2u + slot * 2u + 1u] = (uint16_t)((g6 >> 4) & 0x03u);
            }
        }
    }
    s_beef9[0] = 0xBEEFu;
    s_beef9[1] = 1u;
    __asm__ volatile("dmb sy" ::: "memory");
    if (s_api && s_api->dcache_clean)
        s_api->dcache_clean((uint32_t)(uintptr_t)&s_beef9[0], SPK_BEEF9_WORDS * 2u);
    s_lv.pending_dirty = 1u;
    s_beef_ready = 1u;
}

/* ============================================================================
 * Branchless 16-Pixel NEON Tetrahedral 17^3 & 33^3 Strip Kernels
 * (Plus Pre-LUT Halation Injection + Post-LUT Dye-Cloud Grain & USM!)
 * ============================================================================ */

static const uint32_t TET_OFF17[8] = {
    (306u << 16) | 289u, (306u << 16) | 289u, (306u << 16) |  17u, ( 18u << 16) |  17u,
    (290u << 16) | 289u, (290u << 16) |   1u, ( 18u << 16) |   1u, ( 18u << 16) |   1u,
};

static const uint32_t TET_OFF33[8] = {
    (1122u << 16) | 1089u, (1122u << 16) | 1089u, (1122u << 16) |   33u, (  34u << 16) |   33u,
    (1090u << 16) | 1089u, (1090u << 16) |    1u, (  34u << 16) |    1u, (  34u << 16) |    1u,
};

static inline void process_pair_scalar17(const uint32_t *p_uv, uint8_t y0, uint8_t y1,
                                         uint32_t cb_w, uint32_t cr_w, int cb_ge_cr,
                                         uint32_t d0, uint32_t d1, uint8_t *yp, int8_t *cp,
                                         int do_chroma) {
    const uint32_t *p0 = p_uv + (y0 >> 4);
    uint32_t yw0 = (y0 & 15u) + (y0 >= 248u ? 1u : 0u);
    uint32_t v0 = p0[0], v3 = p0[307], v1, v2, w1, w2, w3;
    if (cb_ge_cr) {
        if (yw0 >= cb_w)      { v1 = p0[1];   v2 = p0[18];  w1 = yw0;  w2 = cb_w; w3 = cr_w; }
        else if (yw0 >= cr_w) { v1 = p0[17];  v2 = p0[18];  w1 = cb_w; w2 = yw0;  w3 = cr_w; }
        else                  { v1 = p0[17];  v2 = p0[306]; w1 = cb_w; w2 = cr_w; w3 = yw0;  }
    } else {
        if (yw0 >= cr_w)      { v1 = p0[1];   v2 = p0[290]; w1 = yw0;  w2 = cr_w; w3 = cb_w; }
        else if (yw0 >= cb_w) { v1 = p0[289]; v2 = p0[290]; w1 = cr_w; w2 = yw0;  w3 = cb_w; }
        else                  { v1 = p0[289]; v2 = p0[306]; w1 = cr_w; w2 = cb_w; w3 = yw0;  }
    }
    uint32_t k0 = 16u - w1, k1 = w1 - w2, k2 = w2 - w3, k3 = w3;
    uint32_t ycr = (v0 & 0x00FF00FFu) * k0 + (v1 & 0x00FF00FFu) * k1 +
                   (v2 & 0x00FF00FFu) * k2 + (v3 & 0x00FF00FFu) * k3 + (d0 | (d0 << 16));
    yp[0] = (uint8_t)(ycr >> 4);
    if (do_chroma) {
        uint32_t cbv = ((v0 >> 8) & 0xFFu) * k0 + ((v1 >> 8) & 0xFFu) * k1 +
                       ((v2 >> 8) & 0xFFu) * k2 + ((v3 >> 8) & 0xFFu) * k3 + d0;
        cp[0] = (int8_t)((int32_t)(cbv >> 4) - 128);
        cp[1] = (int8_t)((int32_t)(ycr >> 20) - 128);
    }

    const uint8_t *p1b = (const uint8_t *)(p_uv + (y1 >> 4));
    uint32_t yw1 = (y1 & 15u) + (y1 >= 248u ? 1u : 0u);
    uint32_t q0 = p1b[0], q3 = p1b[307u << 2], q1, q2, u1, u2, u3;
    if (cb_ge_cr) {
        if (yw1 >= cb_w)      { q1 = p1b[4];        q2 = p1b[18u << 2];  u1 = yw1;  u2 = cb_w; u3 = cr_w; }
        else if (yw1 >= cr_w) { q1 = p1b[17u << 2]; q2 = p1b[18u << 2];  u1 = cb_w; u2 = yw1;  u3 = cr_w; }
        else                  { q1 = p1b[17u << 2]; q2 = p1b[306u << 2]; u1 = cb_w; u2 = cr_w; u3 = yw1;  }
    } else {
        if (yw1 >= cr_w)      { q1 = p1b[4];         q2 = p1b[290u << 2]; u1 = yw1;  u2 = cr_w; u3 = cb_w; }
        else if (yw1 >= cb_w) { q1 = p1b[289u << 2]; q2 = p1b[290u << 2]; u1 = cr_w; u2 = yw1;  u3 = cb_w; }
        else                  { q1 = p1b[289u << 2]; q2 = p1b[306u << 2]; u1 = cr_w; u2 = cb_w; u3 = yw1;  }
    }
    yp[1] = (uint8_t)((q0 * (16u - u1) + q1 * (u1 - u2) + q2 * (u2 - u3) + q3 * u3 + d1) >> 4);
}

static inline void process_pair_scalar33(const uint32_t *p_uv, uint8_t y0, uint8_t y1,
                                         uint32_t cb_w, uint32_t cr_w, int cb_ge_cr,
                                         uint32_t d0, uint32_t d1, uint8_t *yp, int8_t *cp,
                                         int do_chroma) {
    const uint32_t *p0 = p_uv + (y0 >> 3);
    uint32_t yw0 = (y0 & 7u) + (y0 >= 252u ? 1u : 0u);
    uint32_t v0 = p0[0], v3 = p0[1123], v1, v2, w1, w2, w3;
    if (cb_ge_cr) {
        if (yw0 >= cb_w)      { v1 = p0[1];    v2 = p0[34];   w1 = yw0;  w2 = cb_w; w3 = cr_w; }
        else if (yw0 >= cr_w) { v1 = p0[33];   v2 = p0[34];   w1 = cb_w; w2 = yw0;  w3 = cr_w; }
        else                  { v1 = p0[33];   v2 = p0[1122]; w1 = cb_w; w2 = cr_w; w3 = yw0;  }
    } else {
        if (yw0 >= cr_w)      { v1 = p0[1];    v2 = p0[1090]; w1 = yw0;  w2 = cr_w; w3 = cb_w; }
        else if (yw0 >= cb_w) { v1 = p0[1089]; v2 = p0[1090]; w1 = cr_w; w2 = yw0;  w3 = cb_w; }
        else                  { v1 = p0[1089]; v2 = p0[1122]; w1 = cr_w; w2 = cb_w; w3 = yw0;  }
    }
    uint32_t k0 = 8u - w1, k1 = w1 - w2, k2 = w2 - w3, k3 = w3;
    uint32_t ycr = (v0 & 0x00FF00FFu) * k0 + (v1 & 0x00FF00FFu) * k1 +
                   (v2 & 0x00FF00FFu) * k2 + (v3 & 0x00FF00FFu) * k3 + (d0 | (d0 << 16));
    yp[0] = (uint8_t)(ycr >> 3);
    if (do_chroma) {
        uint32_t cbv = ((v0 >> 8) & 0xFFu) * k0 + ((v1 >> 8) & 0xFFu) * k1 +
                       ((v2 >> 8) & 0xFFu) * k2 + ((v3 >> 8) & 0xFFu) * k3 + d0;
        cp[0] = (int8_t)((int32_t)(cbv >> 3) - 128);
        cp[1] = (int8_t)((int32_t)(ycr >> 19) - 128);
    }

    const uint8_t *p1b = (const uint8_t *)(p_uv + (y1 >> 3));
    uint32_t yw1 = (y1 & 7u) + (y1 >= 252u ? 1u : 0u);
    uint32_t q0 = p1b[0], q3 = p1b[1123u << 2], q1, q2, u1, u2, u3;
    if (cb_ge_cr) {
        if (yw1 >= cb_w)      { q1 = p1b[4];         q2 = p1b[34u << 2];   u1 = yw1;  u2 = cb_w; u3 = cr_w; }
        else if (yw1 >= cr_w) { q1 = p1b[33u << 2];  q2 = p1b[34u << 2];   u1 = cb_w; u2 = yw1;  u3 = cr_w; }
        else                  { q1 = p1b[33u << 2];  q2 = p1b[1122u << 2]; u1 = cb_w; u2 = cr_w; u3 = yw1;  }
    } else {
        if (yw1 >= cr_w)      { q1 = p1b[4];          q2 = p1b[1090u << 2]; u1 = yw1;  u2 = cr_w; u3 = cb_w; }
        else if (yw1 >= cb_w) { q1 = p1b[1089u << 2]; q2 = p1b[1090u << 2]; u1 = cr_w; u2 = yw1;  u3 = cb_w; }
        else                  { q1 = p1b[1089u << 2]; q2 = p1b[1122u << 2]; u1 = cr_w; u2 = cb_w; u3 = yw1;  }
    }
    yp[1] = (uint8_t)((q0 * (8u - u1) + q1 * (u1 - u2) + q2 * (u2 - u3) + q3 * u3 + d1) >> 3);
}

__attribute__((optimize("O3"), always_inline))
static inline uint8x16_t neon_even4_17(const uint32_t *lut4, const uint16_t *idx, const uint8_t *cd,
                                       uint8x8_t ek0, uint8x8_t ek1, uint8x8_t ek2, uint8x8_t ek3,
                                       uint8x8_t tbl_lo, uint8x8_t tbl_hi, uint16x8_t vd0) {
    uint32x4_t v0 = vdupq_n_u32(0u), v1 = vdupq_n_u32(0u), v2 = vdupq_n_u32(0u), v3 = vdupq_n_u32(0u);
    const uint32_t *p; uint32_t off;
    #define G17(L) p = lut4 + idx[L]; off = TET_OFF17[cd[L]]; \
        v0 = vld1q_lane_u32(p, v0, L); v1 = vld1q_lane_u32(p + (off & 0xFFFFu), v1, L); \
        v2 = vld1q_lane_u32(p + (off >> 16), v2, L); v3 = vld1q_lane_u32(p + 307u, v3, L)
    G17(0); G17(1); G17(2); G17(3);
    #undef G17
    uint8x16_t b0 = vreinterpretq_u8_u32(v0), b1 = vreinterpretq_u8_u32(v1);
    uint8x16_t b2 = vreinterpretq_u8_u32(v2), b3 = vreinterpretq_u8_u32(v3);
    uint16x8_t sl = vmull_u8(vget_low_u8(b0), vtbl1_u8(ek0, tbl_lo));
    sl = vmlal_u8(sl, vget_low_u8(b1), vtbl1_u8(ek1, tbl_lo));
    sl = vmlal_u8(sl, vget_low_u8(b2), vtbl1_u8(ek2, tbl_lo));
    sl = vmlal_u8(sl, vget_low_u8(b3), vtbl1_u8(ek3, tbl_lo));
    uint16x8_t sh = vmull_u8(vget_high_u8(b0), vtbl1_u8(ek0, tbl_hi));
    sh = vmlal_u8(sh, vget_high_u8(b1), vtbl1_u8(ek1, tbl_hi));
    sh = vmlal_u8(sh, vget_high_u8(b2), vtbl1_u8(ek2, tbl_hi));
    sh = vmlal_u8(sh, vget_high_u8(b3), vtbl1_u8(ek3, tbl_hi));
    return vcombine_u8(vshrn_n_u16(vaddq_u16(sl, vd0), 4), vshrn_n_u16(vaddq_u16(sh, vd0), 4));
}

__attribute__((optimize("O3"), always_inline))
static inline uint8x16_t neon_even4_33(const uint32_t *lut4, const uint16_t *idx, const uint8_t *cd,
                                       uint8x8_t ek0, uint8x8_t ek1, uint8x8_t ek2, uint8x8_t ek3,
                                       uint8x8_t tbl_lo, uint8x8_t tbl_hi, uint16x8_t vd0) {
    uint32x4_t v0 = vdupq_n_u32(0u), v1 = vdupq_n_u32(0u), v2 = vdupq_n_u32(0u), v3 = vdupq_n_u32(0u);
    const uint32_t *p; uint32_t off;
    #define G33(L) p = lut4 + idx[L]; off = TET_OFF33[cd[L]]; \
        v0 = vld1q_lane_u32(p, v0, L); v1 = vld1q_lane_u32(p + (off & 0xFFFFu), v1, L); \
        v2 = vld1q_lane_u32(p + (off >> 16), v2, L); v3 = vld1q_lane_u32(p + 1123u, v3, L)
    G33(0); G33(1); G33(2); G33(3);
    #undef G33
    uint8x16_t b0 = vreinterpretq_u8_u32(v0), b1 = vreinterpretq_u8_u32(v1);
    uint8x16_t b2 = vreinterpretq_u8_u32(v2), b3 = vreinterpretq_u8_u32(v3);
    uint16x8_t sl = vmull_u8(vget_low_u8(b0), vtbl1_u8(ek0, tbl_lo));
    sl = vmlal_u8(sl, vget_low_u8(b1), vtbl1_u8(ek1, tbl_lo));
    sl = vmlal_u8(sl, vget_low_u8(b2), vtbl1_u8(ek2, tbl_lo));
    sl = vmlal_u8(sl, vget_low_u8(b3), vtbl1_u8(ek3, tbl_lo));
    uint16x8_t sh = vmull_u8(vget_high_u8(b0), vtbl1_u8(ek0, tbl_hi));
    sh = vmlal_u8(sh, vget_high_u8(b1), vtbl1_u8(ek1, tbl_hi));
    sh = vmlal_u8(sh, vget_high_u8(b2), vtbl1_u8(ek2, tbl_hi));
    sh = vmlal_u8(sh, vget_high_u8(b3), vtbl1_u8(ek3, tbl_hi));
    return vcombine_u8(vshrn_n_u16(vaddq_u16(sl, vd0), 3), vshrn_n_u16(vaddq_u16(sh, vd0), 3));
}

__attribute__((optimize("O3"), noinline))
static void render_row_lut17_neon(uint8_t *y_row, int8_t *c_row, uint32_t w, uint32_t odd, int do_chroma) {
    const uint32_t *const lut4 = s_lut_ycbcr;
    const uint8_t  *const luty = s_lut_y;
    static const uint8_t BCAST_01[8] = { 0, 0, 0, 0, 1, 1, 1, 1 };
    static const uint8_t BCAST_23[8] = { 2, 2, 2, 2, 3, 3, 3, 3 };
    const uint8x8_t tbl_01 = vld1_u8(BCAST_01);
    const uint8x8_t tbl_23 = vld1_u8(BCAST_23);

    uint32_t d0 = (odd & 1u) ? 14u : 2u;
    uint32_t d1 = (odd & 1u) ?  6u : 10u;
    const uint16x8_t vd0 = vdupq_n_u16((uint16_t)d0);
    const uint16x8_t vd1 = vdupq_n_u16((uint16_t)d1);

    uint32_t x = 0u;
    for (; x + 16u <= w; x += 16u) {
        __builtin_prefetch(y_row + x + 128u, 1, 0);
        __builtin_prefetch(c_row + x + 128u, 1, 0);

        uint8x8x2_t vy = vld2_u8(y_row + x);
        uint8x8x2_t vc = vld2_u8((const uint8_t *)(c_row + x));
        uint8x8_t vcb  = veor_u8(vc.val[0], vdup_n_u8(0x80u));
        uint8x8_t vcr  = veor_u8(vc.val[1], vdup_n_u8(0x80u));

        uint8x8_t cbw = vsub_u8(vand_u8(vcb, vdup_n_u8(15u)), vcge_u8(vcb, vdup_n_u8(248u)));
        uint8x8_t crw = vsub_u8(vand_u8(vcr, vdup_n_u8(15u)), vcge_u8(vcr, vdup_n_u8(248u)));
        uint8x8_t m_cb_cr = vand_u8(vcge_u8(cbw, crw), vdup_n_u8(2u));
        uint8x8_t cri = vshr_n_u8(vcr, 4);
        uint16x8_t uv_base = vmlal_u8(vmlal_u8(vshll_n_u8(cri, 8), cri, vdup_n_u8(33u)),
                                      vshr_n_u8(vcb, 4), vdup_n_u8(17u));

        uint8x8_t out_y1;
        {
            uint8x8_t y1w = vsub_u8(vand_u8(vy.val[1], vdup_n_u8(15u)), vcge_u8(vy.val[1], vdup_n_u8(248u)));
            uint8x8_t cd1_v = vorr_u8(vorr_u8(vand_u8(vcge_u8(y1w, cbw), vdup_n_u8(4u)), m_cb_cr),
                                      vand_u8(vcge_u8(y1w, crw), vdup_n_u8(1u)));
            uint8x8_t o_mx = vmax_u8(y1w, cbw), o_mn = vmin_u8(y1w, cbw);
            uint8x8_t o_w1 = vmax_u8(o_mx, crw), o_t = vmin_u8(o_mx, crw);
            uint8x8_t o_w2 = vmax_u8(o_mn, o_t), o_w3 = vmin_u8(o_mn, o_t);

            uint16_t idx1[8]; uint8_t cd1[8];
            vst1q_u16(idx1, vaddw_u8(uv_base, vshr_n_u8(vy.val[1], 4)));
            vst1_u8(cd1, cd1_v);

            uint8x8_t q0 = vdup_n_u8(0u), q1 = vdup_n_u8(0u), q2 = vdup_n_u8(0u), q3 = vdup_n_u8(0u);
            const uint8_t *po; uint32_t off;
            #define GO17(L) po = luty + idx1[L]; off = TET_OFF17[cd1[L]]; \
                q0 = vld1_lane_u8(po, q0, L); q1 = vld1_lane_u8(po + (off & 0xFFFFu), q1, L); \
                q2 = vld1_lane_u8(po + (off >> 16), q2, L); q3 = vld1_lane_u8(po + 307u, q3, L)
            GO17(0); GO17(1); GO17(2); GO17(3); GO17(4); GO17(5); GO17(6); GO17(7);
            #undef GO17

            uint16x8_t acc_o = vmull_u8(q0, vsub_u8(vdup_n_u8(16u), o_w1));
            acc_o = vmlal_u8(acc_o, q1, vsub_u8(o_w1, o_w2));
            acc_o = vmlal_u8(acc_o, q2, vsub_u8(o_w2, o_w3));
            acc_o = vmlal_u8(acc_o, q3, o_w3);
            out_y1 = vshrn_n_u16(vaddq_u16(acc_o, vd1), 4);
        }

        uint8x8_t y0w = vsub_u8(vand_u8(vy.val[0], vdup_n_u8(15u)), vcge_u8(vy.val[0], vdup_n_u8(248u)));
        uint8x8_t cd0_v = vorr_u8(vorr_u8(vand_u8(vcge_u8(y0w, cbw), vdup_n_u8(4u)), m_cb_cr),
                                  vand_u8(vcge_u8(y0w, crw), vdup_n_u8(1u)));
        uint8x8_t e_mx = vmax_u8(y0w, cbw), e_mn = vmin_u8(y0w, cbw);
        uint8x8_t e_w1 = vmax_u8(e_mx, crw), e_t = vmin_u8(e_mx, crw);
        uint8x8_t e_w2 = vmax_u8(e_mn, e_t), e_w3 = vmin_u8(e_mn, e_t);
        uint8x8_t ek0 = vsub_u8(vdup_n_u8(16u), e_w1), ek1 = vsub_u8(e_w1, e_w2);
        uint8x8_t ek2 = vsub_u8(e_w2, e_w3), ek3 = e_w3;

        uint16_t idx0[8]; uint8_t cd0[8];
        vst1q_u16(idx0, vaddw_u8(uv_base, vshr_n_u8(vy.val[0], 4)));
        vst1_u8(cd0, cd0_v);

        uint8x16_t lo4 = neon_even4_17(lut4, idx0, cd0, ek0, ek1, ek2, ek3, tbl_01, tbl_23, vd0);
        uint8x16_t hi4 = neon_even4_17(lut4, idx0 + 4, cd0 + 4,
                                       vext_u8(ek0, ek0, 4), vext_u8(ek1, ek1, 4),
                                       vext_u8(ek2, ek2, 4), vext_u8(ek3, ek3, 4),
                                       tbl_01, tbl_23, vd0);

        uint8x16x2_t u0 = vuzpq_u8(lo4, hi4);
        uint8x8x2_t ycr = vuzp_u8(vget_low_u8(u0.val[0]), vget_high_u8(u0.val[0]));
        uint8x8x2_t cbz = vuzp_u8(vget_low_u8(u0.val[1]), vget_high_u8(u0.val[1]));

        uint8x8x2_t y_out = {{ ycr.val[0], out_y1 }};
        vst2_u8(y_row + x, y_out);
        if (do_chroma) {
            uint8x8x2_t c_out = {{ veor_u8(cbz.val[0], vdup_n_u8(0x80u)),
                                   veor_u8(ycr.val[1], vdup_n_u8(0x80u)) }};
            vst2_u8((uint8_t *)(c_row + x), c_out);
        }
    }

    for (; x < w; x += 2u) {
        uint32_t cb_u = (uint32_t)((int32_t)c_row[x] + 128);
        uint32_t cr_u = (uint32_t)((int32_t)c_row[x + 1u] + 128);
        const uint32_t *p_uv = lut4 + (cr_u >> 4) * 289u + (cb_u >> 4) * 17u;
        uint32_t cb_w = (cb_u & 15u) + (cb_u >= 248u ? 1u : 0u);
        uint32_t cr_w = (cr_u & 15u) + (cr_u >= 248u ? 1u : 0u);
        process_pair_scalar17(p_uv, y_row[x], y_row[x + 1u], cb_w, cr_w,
                              cb_w >= cr_w, d0, d1, y_row + x, c_row + x, do_chroma);
    }
}

__attribute__((optimize("O3"), noinline))
static void render_row_lut33_neon(uint8_t *y_row, int8_t *c_row, uint32_t w, uint32_t odd, int do_chroma) {
    const uint32_t *const lut4 = s_lut_ycbcr;
    const uint8_t  *const luty = s_lut_y;
    static const uint8_t BCAST_01[8] = { 0, 0, 0, 0, 1, 1, 1, 1 };
    static const uint8_t BCAST_23[8] = { 2, 2, 2, 2, 3, 3, 3, 3 };
    const uint8x8_t tbl_01 = vld1_u8(BCAST_01);
    const uint8x8_t tbl_23 = vld1_u8(BCAST_23);

    uint32_t d0 = (odd & 1u) ? 7u : 1u;
    uint32_t d1 = (odd & 1u) ? 3u : 5u;
    const uint16x8_t vd0 = vdupq_n_u16((uint16_t)d0);
    const uint16x8_t vd1 = vdupq_n_u16((uint16_t)d1);

    uint32_t x = 0u;
    for (; x + 16u <= w; x += 16u) {
        __builtin_prefetch(y_row + x + 128u, 1, 0);
        __builtin_prefetch(c_row + x + 128u, 1, 0);

        uint8x8x2_t vy = vld2_u8(y_row + x);
        uint8x8x2_t vc = vld2_u8((const uint8_t *)(c_row + x));
        uint8x8_t vcb  = veor_u8(vc.val[0], vdup_n_u8(0x80u));
        uint8x8_t vcr  = veor_u8(vc.val[1], vdup_n_u8(0x80u));

        uint8x8_t cbw = vsub_u8(vand_u8(vcb, vdup_n_u8(7u)), vcge_u8(vcb, vdup_n_u8(252u)));
        uint8x8_t crw = vsub_u8(vand_u8(vcr, vdup_n_u8(7u)), vcge_u8(vcr, vdup_n_u8(252u)));
        uint8x8_t m_cb_cr = vand_u8(vcge_u8(cbw, crw), vdup_n_u8(2u));
        uint8x8_t cri = vshr_n_u8(vcr, 3);
        uint8x8_t cbi = vshr_n_u8(vcb, 3);
        uint16x8_t uv_base = vmlal_u8(vmlal_u8(vshlq_n_u16(vmovl_u8(cri), 10),
                                               cri, vdup_n_u8(65u)),
                                      cbi, vdup_n_u8(33u));

        uint8x8_t y0w = vsub_u8(vand_u8(vy.val[0], vdup_n_u8(7u)), vcge_u8(vy.val[0], vdup_n_u8(252u)));
        uint8x8_t cd0_v = vorr_u8(vorr_u8(vand_u8(vcge_u8(y0w, cbw), vdup_n_u8(4u)), m_cb_cr),
                                  vand_u8(vcge_u8(y0w, crw), vdup_n_u8(1u)));
        uint8x8_t e_mx = vmax_u8(y0w, cbw), e_mn = vmin_u8(y0w, cbw);
        uint8x8_t e_w1 = vmax_u8(e_mx, crw), e_t = vmin_u8(e_mx, crw);
        uint8x8_t e_w2 = vmax_u8(e_mn, e_t), e_w3 = vmin_u8(e_mn, e_t);
        uint8x8_t ek0 = vsub_u8(vdup_n_u8(8u), e_w1), ek1 = vsub_u8(e_w1, e_w2);
        uint8x8_t ek2 = vsub_u8(e_w2, e_w3), ek3 = e_w3;

        uint16_t idx0[8]; uint8_t cd0[8];
        vst1q_u16(idx0, vaddw_u8(uv_base, vshr_n_u8(vy.val[0], 3)));
        vst1_u8(cd0, cd0_v);

        uint8x16_t lo4 = neon_even4_33(lut4, idx0, cd0, ek0, ek1, ek2, ek3, tbl_01, tbl_23, vd0);
        uint8x16_t hi4 = neon_even4_33(lut4, idx0 + 4, cd0 + 4,
                                       vext_u8(ek0, ek0, 4), vext_u8(ek1, ek1, 4),
                                       vext_u8(ek2, ek2, 4), vext_u8(ek3, ek3, 4),
                                       tbl_01, tbl_23, vd0);

        uint8x8_t out_y1;
        {
            uint8x8_t y1w = vsub_u8(vand_u8(vy.val[1], vdup_n_u8(7u)), vcge_u8(vy.val[1], vdup_n_u8(252u)));
            uint8x8_t cd1_v = vorr_u8(vorr_u8(vand_u8(vcge_u8(y1w, cbw), vdup_n_u8(4u)), m_cb_cr),
                                      vand_u8(vcge_u8(y1w, crw), vdup_n_u8(1u)));
            uint8x8_t o_mx = vmax_u8(y1w, cbw), o_mn = vmin_u8(y1w, cbw);
            uint8x8_t o_w1 = vmax_u8(o_mx, crw), o_t = vmin_u8(o_mx, crw);
            uint8x8_t o_w2 = vmax_u8(o_mn, o_t), o_w3 = vmin_u8(o_mn, o_t);

            uint16_t idx1[8]; uint8_t cd1[8];
            vst1q_u16(idx1, vaddw_u8(uv_base, vshr_n_u8(vy.val[1], 3)));
            vst1_u8(cd1, cd1_v);

            uint8x8_t q0 = vdup_n_u8(0u), q1 = vdup_n_u8(0u), q2 = vdup_n_u8(0u), q3 = vdup_n_u8(0u);
            const uint8_t *po; uint32_t off;
            #define GO33(L) po = luty + idx1[L]; off = TET_OFF33[cd1[L]]; \
                q0 = vld1_lane_u8(po, q0, L); \
                q1 = vld1_lane_u8(po + (off & 0xFFFFu), q1, L); \
                q2 = vld1_lane_u8(po + (off >> 16), q2, L); \
                q3 = vld1_lane_u8(po + 1123u, q3, L)
            GO33(0); GO33(1); GO33(2); GO33(3); GO33(4); GO33(5); GO33(6); GO33(7);
            #undef GO33

            uint16x8_t acc_o = vmull_u8(q0, vsub_u8(vdup_n_u8(8u), o_w1));
            acc_o = vmlal_u8(acc_o, q1, vsub_u8(o_w1, o_w2));
            acc_o = vmlal_u8(acc_o, q2, vsub_u8(o_w2, o_w3));
            acc_o = vmlal_u8(acc_o, q3, o_w3);
            out_y1 = vshrn_n_u16(vaddq_u16(acc_o, vd1), 3);
        }

        uint8x16x2_t u0 = vuzpq_u8(lo4, hi4);
        uint8x8x2_t ycr = vuzp_u8(vget_low_u8(u0.val[0]), vget_high_u8(u0.val[0]));
        uint8x8x2_t cbz = vuzp_u8(vget_low_u8(u0.val[1]), vget_high_u8(u0.val[1]));

        uint8x8x2_t y_out = {{ ycr.val[0], out_y1 }};
        vst2_u8(y_row + x, y_out);
        if (do_chroma) {
            uint8x8x2_t c_out = {{ veor_u8(cbz.val[0], vdup_n_u8(0x80u)),
                                   veor_u8(ycr.val[1], vdup_n_u8(0x80u)) }};
            vst2_u8((uint8_t *)(c_row + x), c_out);
        }
    }

    for (; x < w; x += 2u) {
        uint32_t cb_u = (uint32_t)((int32_t)c_row[x] + 128);
        uint32_t cr_u = (uint32_t)((int32_t)c_row[x + 1u] + 128);
        const uint32_t *p_uv = lut4 + (cr_u >> 3) * 1089u + (cb_u >> 3) * 33u;
        uint32_t cb_w = (cb_u & 7u) + (cb_u >= 252u ? 1u : 0u);
        uint32_t cr_w = (cr_u & 7u) + (cr_u >= 252u ? 1u : 0u);
        process_pair_scalar33(p_uv, y_row[x], y_row[x + 1u], cb_w, cr_w,
                              cb_w >= cr_w, d0, d1, y_row + x, c_row + x, do_chroma);
    }
}

/* Process a 16-row strip on core slot `worker_slot` (0=main, 1/2=SMP workers) */
static SPK_NOINLINE void process_render_strip(uint32_t r0, uint32_t r1, uint32_t worker_slot, int is_33) {
    uint32_t w = s_job.w;
    uint32_t span = (w + 31u) & ~31u;
    int can_post = (w <= SPK_MAX_ROW_W) && (s_job.grain_scale_pct > 0 || s_job.usm_q8 > 0);
    uint32_t slot = (worker_slot < 3u) ? worker_slot : 0u;
    SpkGrainRing  *ring = &s_grain_ring[slot];
    SpkOptScratch *sc   = &s_opt_scratch[slot];

    if (!s_job.is_nv16) {
        /* Batch strip-level cache clean+invalidate + single DSB (8x fewer barriers!) */
        if (s_job.y_cached || s_job.c_cached) {
            for (uint32_t row = r0; row + 1u < r1; row += 2u) {
                uint32_t y0_va = s_job.y_va + row * s_job.ys;
                if (s_job.y_cached) {
                    dcache_clean_inv_span(y0_va, span);
                    dcache_clean_inv_span(y0_va + s_job.ys, span);
                }
                if (s_job.c_cached)
                    dcache_clean_inv_span(s_job.c_va + (row >> 1) * s_job.cs, span);
            }
            __asm__ volatile("dsb sy" ::: "memory");
        }

        /* NV12 (4:2:0) Fused Row-Pair Path:
         * Both even & odd Y rows share one CbCr row. Applying optics to BOTH rows + shared C
         * BEFORE running the 3D LUT eliminates odd/even scanline chroma mismatch striping! */
        for (uint32_t row = r0; row + 1u < r1; row += 2u) {
            uint32_t y0_va = s_job.y_va + row * s_job.ys;
            uint32_t y1_va = y0_va + s_job.ys;
            uint32_t c_va  = s_job.c_va + (row >> 1) * s_job.cs;

            uint8_t *y0 = (uint8_t *)(uintptr_t)y0_va;
            uint8_t *y1 = (uint8_t *)(uintptr_t)y1_va;
            int8_t  *cr = (int8_t  *)(uintptr_t)c_va;
            uint32_t pr0 = s_job.phys_row0 + row * s_job.phys_step;
            uint32_t pr1 = pr0 + s_job.phys_step;
            uint32_t odd0 = (row * s_job.dith_mul + s_job.dith_add) & 1u;
            uint32_t odd1 = ((row + 1u) * s_job.dith_mul + s_job.dith_add) & 1u;

            if (s_job.do_opt) {
                spk_opt_apply_rowpair_nv12(y0, y1, cr, w, pr0, pr1, s_job.phys_h,
                                           &s_job.opt_plan,
                                           s_opt_acc[0], s_opt_acc[1], s_opt_acc[2],
                                           s_opt_dec_u8, s_opt_enc_srgb, sc);
            }

            if (is_33) {
                render_row_lut33_neon(y0, cr, w, odd0, 0);
                render_row_lut33_neon(y1, cr, w, odd1, 1);
            } else {
                render_row_lut17_neon(y0, cr, w, odd0, 0);
                render_row_lut17_neon(y1, cr, w, odd1, 1);
            }

            if (can_post) {
                spk_post_grain_usm_row(y0, cr, 0, w, pr0, s_job.seed_base,
                                       s_ctx.grain_y_sig, s_ctx.grain_cb_sig, s_ctx.grain_cr_sig,
                                       s_job.grain_scale_pct, s_job.grain_3x3, s_job.usm_q8, 0, 0, ring);
                spk_post_grain_usm_row(y1, cr, 1, w, pr1, s_job.seed_base,
                                       s_ctx.grain_y_sig, s_ctx.grain_cb_sig, s_ctx.grain_cr_sig,
                                       s_job.grain_scale_pct, s_job.grain_3x3, s_job.usm_q8, 0, 0, ring);
            }

            if (s_job.y_cached) {
                dcache_clean_span(y0_va, span);
                dcache_clean_span(y1_va, span);
            }
            if (s_job.c_cached)
                dcache_clean_span(c_va, span);
        }
        return;
    }

    /* NV16 (4:2:2) Row Path: batch strip-level cache clean+invalidate + single DSB (16x fewer barriers!) */
    if (s_job.y_cached || s_job.c_cached) {
        for (uint32_t row = r0; row < r1; ++row) {
            if (s_job.y_cached) dcache_clean_inv_span(s_job.y_va + row * s_job.ys, span);
            if (s_job.c_cached) dcache_clean_inv_span(s_job.c_va + row * s_job.cs, span);
        }
        __asm__ volatile("dsb sy" ::: "memory");
    }

    for (uint32_t row = r0; row < r1; ++row) {
        uint32_t y_row_va = s_job.y_va + row * s_job.ys;
        uint32_t c_row_va = s_job.c_va + row * s_job.cs;

        uint8_t *y_row = (uint8_t *)(uintptr_t)y_row_va;
        int8_t  *c_row = (int8_t  *)(uintptr_t)c_row_va;
        uint32_t phys_row = s_job.phys_row0 + row * s_job.phys_step;
        uint32_t odd      = (row * s_job.dith_mul + s_job.dith_add) & 1u;

        /* 1. Pre-LUT Film-Emulsion-Space Linear Optics (Boost + Diffusion + Scatter + Halation) */
        if (s_job.do_opt) {
            spk_opt_apply_row_u8(y_row, c_row, 1, w, phys_row, s_job.phys_h,
                                 &s_job.opt_plan,
                                 s_opt_acc[0], s_opt_acc[1], s_opt_acc[2],
                                 s_opt_dec_u8, s_opt_enc_srgb, sc);
        }

        /* 2. Direct-YCbCr 17^3 or 33^3 NEON Tetrahedral LUT + 2x2 Bayer Dither */
        if (is_33)
            render_row_lut33_neon(y_row, c_row, w, odd, 1);
        else
            render_row_lut17_neon(y_row, c_row, w, odd, 1);

        /* 3. Post-LUT Symmetric Physical Dye-Cloud Grain + Symmetric Scanner USM */
        if (can_post) {
            spk_post_grain_usm_row(y_row, c_row, 1, w, phys_row, s_job.seed_base,
                                   s_ctx.grain_y_sig, s_ctx.grain_cb_sig, s_ctx.grain_cr_sig,
                                   s_job.grain_scale_pct, s_job.grain_3x3, s_job.usm_q8, 0, 0, ring);
        }

        if (s_job.y_cached) dcache_clean_span(y_row_va, span);
        if (s_job.c_cached) dcache_clean_span(c_row_va, span);
    }
}

/* Process a 16-row strip (8 row-pairs) of 10-bit 8+2 Split-Plane 4:2:0 (.HSP) on worker_slot */
static SPK_NOINLINE void process_hsp_strip(uint32_t r0, uint32_t r1, uint32_t worker_slot) {
    uint32_t w = s_job.w;
    uint32_t span_m = (w + 31u) & ~31u;
    uint32_t span_l = ((w >> 2) + 31u) & ~31u;
    uint32_t slot = (worker_slot < 3u) ? worker_slot : 0u;
    SpkGrainRing  *ring = &s_grain_ring[slot];
    SpkOptScratch *sc   = &s_opt_scratch[slot];

    if (s_job.y_cached || s_job.c_cached || s_job.yl_cached || s_job.cl_cached) {
        for (uint32_t row = r0; row + 1u < r1; row += 2u) {
            uint32_t crow   = row >> 1;
            uint32_t ym0_va = s_job.y_va  + row * s_job.ys;
            uint32_t yl0_va = s_job.yl_va + row * s_job.lsb_s;
            if (s_job.y_cached)  { dcache_clean_inv_span(ym0_va, span_m); dcache_clean_inv_span(ym0_va + s_job.ys, span_m); }
            if (s_job.c_cached)  { dcache_clean_inv_span(s_job.c_va + crow * s_job.cs, span_m); }
            if (s_job.yl_cached) { dcache_clean_inv_span(yl0_va, span_l); dcache_clean_inv_span(yl0_va + s_job.lsb_s, span_l); }
            if (s_job.cl_cached) { dcache_clean_inv_span(s_job.cl_va + crow * s_job.lsb_s, span_l); }
        }
        __asm__ volatile("dsb sy" ::: "memory");
    }

    for (uint32_t row = r0; row + 1u < r1; row += 2u) {
        uint32_t crow = row >> 1;
        uint32_t ym0_va = s_job.y_va  + row * s_job.ys;
        uint32_t ym1_va = ym0_va + s_job.ys;
        uint32_t cm_va  = s_job.c_va  + crow * s_job.cs;
        uint32_t yl0_va = s_job.yl_va + row * s_job.lsb_s;
        uint32_t yl1_va = yl0_va + s_job.lsb_s;
        uint32_t cl_va  = s_job.cl_va + crow * s_job.lsb_s;

        spk_hsp_process_rowpair(
            (uint8_t *)(uintptr_t)ym0_va, (uint8_t *)(uintptr_t)ym1_va,
            (uint8_t *)(uintptr_t)cm_va,
            (uint8_t *)(uintptr_t)yl0_va, (uint8_t *)(uintptr_t)yl1_va,
            (uint8_t *)(uintptr_t)cl_va,
            w, row, s_job.h, s_lut_ycbcr,
            s_job.hsp_c_signed, s_job.hsp_msb_first,
            s_job.do_opt, &s_job.opt_plan,
            s_opt_acc[0], s_opt_acc[1], s_opt_acc[2], s_opt_dec_u10,
            s_ctx.grain_y_sig, s_ctx.grain_cb_sig, s_ctx.grain_cr_sig,
            s_job.grain_scale_pct, s_job.grain_3x3, s_job.usm_q8, s_job.seed_base, ring, sc);

        if (s_job.y_cached)  { dcache_clean_span(ym0_va, span_m); dcache_clean_span(ym1_va, span_m); }
        if (s_job.c_cached)  { dcache_clean_span(cm_va,  span_m); }
        if (s_job.yl_cached) { dcache_clean_span(yl0_va, span_l); dcache_clean_span(yl1_va, span_l); }
        if (s_job.cl_cached) { dcache_clean_span(cl_va,  span_l); }
    }
}

/* ============================================================================
 * Unified 3-Core SMP Dispatch via common/s5_smp_pool.h (pri+4 backoff, auto 1-core QEMU)
 * ============================================================================ */

static void spk_smp_chunk_cb(void *user_ctx, uint32_t u0, uint32_t u1, uint32_t worker_slot) {
    (void)user_ctx;
    uint32_t kind = s_job.kind;
    if (kind == SPK_JOB_BAKE_LUT) {
        uint32_t grid = s_job.bake_grid;
        for (uint32_t cr_i = u0; cr_i < u1; ++cr_i)
            bake_ycbcr_slice(cr_i, grid, &s_job.bake_p);
    } else if (kind == SPK_JOB_BAKE_LUT10) {
        for (uint32_t cr_i = u0; cr_i < u1; ++cr_i)
            bake_ycbcr10_slice(cr_i, &s_job.bake_p);
    } else if (kind == SPK_JOB_OPT_EXTRACT) {
        spk_opt_extract_rows_u8(&s_job.opt_plan,
                                s_opt_src[0], s_opt_src[1], s_opt_src[2],
                                s_job.y_va, s_job.c_va,
                                s_job.w, s_job.h, s_job.ys, s_job.cs,
                                s_job.is_nv16, s_job.y_cached, s_job.c_cached,
                                s_opt_dec_u8, u0, u1);
    } else if (kind == SPK_JOB_OPT_EXTRACT_HSP) {
        spk_opt_extract_rows_hsp10(&s_job.opt_plan,
                                   s_opt_src[0], s_opt_src[1], s_opt_src[2],
                                   s_job.y_va, s_job.c_va,
                                   s_job.w, s_job.h, s_job.ys,
                                   s_job.hsp_c_signed, s_job.y_cached, s_job.c_cached,
                                   s_opt_dec_u8, u0, u1);
    } else if (kind == SPK_JOB_OPT_SOLVE) {
        for (uint32_t c = u0; c < u1; ++c)
            spk_opt_solve_channel(&s_job.opt_plan, c,
                                  s_opt_src[c], s_opt_tmp[c], s_opt_acc[c], s_opt_line[c]);
    } else if (kind == SPK_JOB_RENDER_17 || kind == SPK_JOB_RENDER_33) {
        process_render_strip(u0, u1, worker_slot, (kind == SPK_JOB_RENDER_33));
    } else if (kind == SPK_JOB_RENDER_HSP10) {
        process_hsp_strip(u0, u1, worker_slot);
    }
}

static void smp_dispatch_job(uint32_t kind) {
    s_job.kind = kind;
    uint32_t total = 0u, chunk = 1u, min_u = 1u;
    if (kind == SPK_JOB_BAKE_LUT) {
        total = s_job.bake_grid; chunk = 1u; min_u = 1u;
    } else if (kind == SPK_JOB_BAKE_LUT10) {
        total = 33u; chunk = 1u; min_u = 1u;
    } else if (kind == SPK_JOB_OPT_EXTRACT || kind == SPK_JOB_OPT_EXTRACT_HSP) {
        total = s_job.opt_plan.opt_h; chunk = 8u; min_u = 16u;
    } else if (kind == SPK_JOB_OPT_SOLVE) {
        total = 3u; chunk = 1u; min_u = 1u;
    } else if (kind == SPK_JOB_RENDER_17 || kind == SPK_JOB_RENDER_33 ||
               kind == SPK_JOB_RENDER_HSP10) {
        total = s_job.h; chunk = 16u; min_u = 64u;
    }
    s5_smp_pool_run(&s_smp, 1, total, chunk, min_u, spk_smp_chunk_cb, 0, 0);
}

/* ============================================================================
 * SD Binary Asset Loading & Full In-Camera Spectral Rebuild
 * ============================================================================ */

static int spk_ensure_heap(void) {
    if (s_hb)
        return 1;
    if (!s_api || !s_api->heap_alloc)
        return 0;
    SpkHeapBuf *p = (SpkHeapBuf *)s_api->heap_alloc((uint32_t)sizeof(SpkHeapBuf), 64u);
    if (!p)
        return 0;
    /* Zero metadata + LUT prefix only (~245 KB); 4 MiB opt planes are overwritten per capture! */
    volatile uint32_t *w = (volatile uint32_t *)p;
    uint32_t zero_bytes = (uint32_t)((uintptr_t)&p->opt_line[0][0] - (uintptr_t)p);
    uint32_t n32 = zero_bytes / 4u;
    for (uint32_t i = 0u; i < n32; ++i)
        w[i] = 0u;
    p->opt_tf_cs = 0xFFu;
    for (uint32_t i = 0u; i < 3u; ++i)
        spk_grain_ring_reset(&p->grain_ring[i]);
    s_hb = p;
    return 1;
}

static int load_core_asset(void) {
    if (!s_api || !spk_ensure_heap()) {
        s_core_ok = 0u;
        return 0;
    }
    for (uint8_t d = 0u; d < 2u; ++d) {
        char path[28];
        uint32_t got = 0u;
        build_spk_path(path, d, "CORE.SPK");
        if (s_api->file_read_all(path, &s_core, (uint32_t)sizeof(s_core), &got) == 0 &&
            got == (uint32_t)sizeof(s_core) &&
            s_core.magic == SPK_MAGIC_CORE &&
            s_core.version == SPK_FMT_VERSION) {
            uint32_t crc = calc_crc32(((const uint8_t *)&s_core) + 12u, (uint32_t)sizeof(s_core) - 12u);
            if (crc == s_core.crc32 && s_core.n_films > 0u && s_core.n_prints > 0u) {
                s_loaded_drv = d;
                s_core_ok = 1u;
                return 1;
            }
        }
    }
    s_core_ok = 0u;
    return 0;
}

static int ensure_stock_assets_loaded(void) {
    if (!s_core_ok && !load_core_asset()) return 0;
    if (s_cfg.film_idx < 0 || s_cfg.film_idx >= (int32_t)s_core.n_films) s_cfg.film_idx = 0;
    if (s_cfg.print_idx < 0 || s_cfg.print_idx >= (int32_t)s_core.n_prints) s_cfg.print_idx = 0;

    if (s_loaded_film != s_cfg.film_idx) {
        char path[28];
        uint32_t got = 0u;
        build_spk_path(path, s_loaded_drv, s_core.films[s_cfg.film_idx].fname);
        if (s_api->file_read_all(path, &s_film, (uint32_t)sizeof(s_film), &got) != 0 ||
            got != (uint32_t)sizeof(s_film) || s_film.magic != SPK_MAGIC_FILM)
            return 0;
        uint32_t crc = calc_crc32(((const uint8_t *)&s_film) + 12u, (uint32_t)sizeof(s_film) - 12u);
        if (crc != s_film.crc32) return 0;
        s_loaded_film = s_cfg.film_idx;
    }

    if (s_loaded_prnt != s_cfg.print_idx) {
        char path[28];
        uint32_t got = 0u;
        build_spk_path(path, s_loaded_drv, s_core.prints[s_cfg.print_idx].fname);
        if (s_api->file_read_all(path, &s_print, (uint32_t)sizeof(s_print), &got) != 0 ||
            got != (uint32_t)sizeof(s_print) || s_print.magic != SPK_MAGIC_PRINT)
            return 0;
        uint32_t crc = calc_crc32(((const uint8_t *)&s_print) + 12u, (uint32_t)sizeof(s_print) - 12u);
        if (crc != s_print.crc32) return 0;
        s_loaded_prnt = s_cfg.print_idx;
    }
    return 1;
}

static int is_camera_vlog_active(void) {
    uint8_t ps = *(const volatile uint8_t *)(uintptr_t)S5_VA_LV_PHOTO_STYLE;
    return (ps == 0x0Au || ps == 0x0Bu) ? 1 : 0;
}

static int is_camera_hlg_active(void) {
    uint8_t ps = *(const volatile uint8_t *)(uintptr_t)S5_VA_LV_PHOTO_STYLE;
    return (ps == 0x0Cu || (ps >= 0x11u && ps <= 0x1Bu)) ? 1 : 0;
}

/* Resolve active camera Photo Style -> engine input_cs (0=V-Log, 1=sRGB/709, 2=HLG) */
static uint8_t resolve_input_cs_from_style(uint8_t ps) {
    if (s_cfg.input_cs == 1) return 0u; /* Manual V-Log */
    if (s_cfg.input_cs == 2) return 1u; /* Manual sRGB/709 */
    if (s_cfg.input_cs == 3) return 2u; /* Manual HLG */
    if (ps == 0x0Au || ps == 0x0Bu) return 0u;
    if (ps == 0x0Cu || (ps >= 0x11u && ps <= 0x1Bu)) return 2u;
    return 1u;                          /* Standard / Natural / Flat / Like709 / Cinelike */
}

static uint8_t resolve_effective_input_cs(void) {
    return resolve_input_cs_from_style(*(const volatile uint8_t *)(uintptr_t)S5_VA_LV_PHOTO_STYLE);
}

static float active_film_format_mm(void) {
    int32_t idx = spk_rcp_clamp(s_cfg.film_fmt, 0, 3);
    return (float)SPK_FMT_MM_X10[idx] * 0.1f;
}

static void cfg_to_bake_params(SpkBakeParams *bp, uint8_t eff_cs) {
    spk_default_params(bp);
    bp->input_cs              = eff_cs;
    bp->scan_film             = (uint8_t)s_cfg.scan_film;
    bp->gc_mode               = (uint8_t)s_cfg.gc_mode;
    bp->ev_x10                = (int16_t)s_cfg.ev_x10;
    bp->film_gamma_x100       = (int16_t)s_cfg.film_gamma;
    bp->dir_pct               = (int16_t)s_cfg.dir_pct;
    bp->y_shift               = (int16_t)s_cfg.y_shift;
    bp->m_shift               = (int16_t)s_cfg.m_shift;
    bp->print_exp_x10         = (int16_t)s_cfg.print_exp_x10;
    bp->print_exp_comp        = 1u;
    bp->preflash_pct          = (int16_t)s_cfg.preflash_pct;
    bp->preflash_y_shift      = 0;
    bp->preflash_m_shift      = 0;
    bp->print_gamma_x100      = (int16_t)s_cfg.print_gamma;
    bp->print_gamma_fast_x100 = (int16_t)s_cfg.print_gamma_fast;
    bp->print_gamma_slow_x100 = (int16_t)s_cfg.print_gamma_slow;
    bp->dev_exhaust_pct       = (int16_t)s_cfg.dev_exhaust;
    bp->glare_x100            = (int16_t)s_cfg.glare_x100;
    bp->film_fmt_mm_x10       = SPK_FMT_MM_X10[spk_rcp_clamp(s_cfg.film_fmt, 0, 3)];
}

/* Re-bake LUTs from already-loaded RAM assets ONLY (zero SD I/O -> safe in CDU/HSP hot paths!)
 * out_mode: SPK_OUT_SRGB (8-bit JPG + 9^3 LiveView), SPK_OUT_HLG_SDR / SPK_OUT_HLG_HDR (10-bit 33^3 HSP) */
static SPK_NOINLINE void rebake_from_ram(uint8_t eff_cs, uint8_t out_mode) {
    if (!s_hb) return;
    uint32_t t0 = s5_prof_tick_ms();
    SpkBakeParams *bp = &s_job.bake_p;
    cfg_to_bake_params(bp, eff_cs);
    bp->out_mode = out_mode;
    spk_prepare_ctx(&s_ctx, &s_core, &s_film, &s_print, bp);

    if (out_mode == SPK_OUT_SRGB) {
        /* 1. Bake 9^3 LiveView 0xBEEF hardware table */
        bake_beef9_all(bp);

        /* 2. Bake 17^3 or 33^3 8-bit Direct-YCbCr table across 3 Cortex-A7 cores! */
        uint32_t grid = s_cfg.grid_mode ? 33u : 17u;
        s_job.bake_grid = grid;
        smp_dispatch_job(SPK_JOB_BAKE_LUT);
        s_active_grid = (uint8_t)grid;
    } else {
        /* 10-bit .HSP HEVC: bake full 33^3 Packed 10:10:10 BT.2020 HLG LUT across 3 cores! */
        s_job.bake_grid = 33u;
        smp_dispatch_job(SPK_JOB_BAKE_LUT10);
        s_active_grid = 33u;
    }

    s_baked_cs        = eff_cs;
    s_lut_fmt         = out_mode;
    s_ready           = 1u;
    s_cfg_gen++;
    s_opt_cache_valid = 0u;
    s_last_bake_ms    = s5_prof_tick_ms() - t0;
}

static void format_exif_sw_note(char *buf, uint32_t cap) {
    if (!buf || cap == 0u) return;
    buf[0] = '\0';
    if (!s_cfg.enabled || !s_ready) return;
    uint32_t p = 0u;
    str_append(buf, &p, cap, "SPK:");
    if (s_cfg.active_recipe[0]) {
        str_append(buf, &p, cap, "[");
        str_append_n(buf, &p, cap, s_cfg.active_recipe, SPK_RCP_NAME_MAX);
        str_append(buf, &p, cap, "] ");
    }
    if (s_hb && s_film.name[0])
        str_append_n(buf, &p, cap, s_film.name, 20u);
    else
        str_append(buf, &p, cap, SPK_FILM_SHORT[spk_rcp_clamp(s_cfg.film_idx, 0, 19)]);
}

static void spktr_on_exif(void *ctx, char *out_note, uint32_t cap) {
    (void)ctx;
    format_exif_sw_note(out_note, cap);
}

static void spktr_drain_cdu_for_reconfig(void) {
    if (s_photo_h != S5_PHOTO_INVALID_HANDLE && s_api &&
        s_api->struct_size >= (uint32_t)(offsetof(S5CoreApi, photo_set_active) + sizeof(s_api->photo_set_active)) &&
        s_api->photo_set_active) {
        (void)s_api->photo_set_active(s_photo_h, 0);
    }
}

static void spktr_sync_photo_state(void) {
    if (!s_api || s_photo_h == S5_PHOTO_INVALID_HANDLE)
        return;
    int active = (s_cfg.enabled && s_ready && s_core_ok && s_hb) ? 1 : 0;
    if (s_api->photo_set_active)
        (void)s_api->photo_set_active(s_photo_h, active);
    if (s_api->photo_notify_cfg_changed)
        s_api->photo_notify_cfg_changed(s_photo_h);
    if (s_api->struct_size >= (uint32_t)(offsetof(S5CoreApi, photo_set_exif) + sizeof(s_api->photo_set_exif)) &&
        s_api->photo_set_exif) {
        if (active) {
            char note[S5_PHOTO_EXIF_NOTE_MAX];
            format_exif_sw_note(note, (uint32_t)sizeof(note));
            (void)s_api->photo_set_exif(s_photo_h, note);
        } else {
            (void)s_api->photo_set_exif(s_photo_h, 0);
        }
    }
}

static int rebuild_spectral_luts(void) {
    spktr_drain_cdu_for_reconfig();
    s5_cdu_lock_acquire(&s_render_lock, s_api);
    if (!ensure_stock_assets_loaded()) {
        s_ready = 0u;
        s_beef_ready = 0u;
        s5_cdu_lock_release(&s_render_lock);
        sync_liveview_isp();
        spktr_sync_photo_state();
        return 0;
    }
    rebake_from_ram(resolve_effective_input_cs(), SPK_OUT_SRGB);
    s5_cdu_lock_release(&s_render_lock);
    sync_liveview_isp();
    spktr_sync_photo_state();
    return 1;
}

/* ============================================================================
 * Core Photo Processing Pipeline Callback (S5CoreApi::photo_register)
 *
 * Core (S5_DK.BIN) owns CDU A/B hooks, Kahn Still-DAG topological serialization,
 * CH 0/1 ticket lock, MMU Bank 0/1 mapping, 8-slot cross-channel LRU exact-once
 * planning, post_fp commit, and EXIF Software (0x0131) composition!
 * ============================================================================ */

static void spktr_on_photo_pass(void *ctx, S5PhotoPass *pass) {
    (void)ctx;
    maybe_ensure_exif_hook();
    maybe_ensure_hsp_hook();
    if (!pass || !s_cfg.enabled || !s_ready || !s_hb)
        return;

    s5_cdu_lock_acquire(&s_render_lock, s_api);
    if (!s_cfg.enabled || !s_ready || !s_hb) {
        s5_cdu_lock_release(&s_render_lock);
        return;
    }

    /* Auto-detect JPG pipeline & track camera Photo Style changes (zero SD I/O!) */
    s_last_pipe = 1u;
    uint8_t eff_cs = resolve_input_cs_from_style(pass->photo_style);
    if (s_lut_fmt != SPK_OUT_SRGB || eff_cs != s_baked_cs) {
        rebake_from_ram(eff_cs, SPK_OUT_SRGB);
    }

    uint32_t t0 = s5_prof_tick_ms();
    int is_main_photo = (pass->w >= 640u);

    /* Optical Diffusion + In-Emulsion Scatter + Physical Halation + Highlight Boost:
     *   - On Pass 1 (BAKE_EST) or BAKE_FULL: extract linear irradiance from raw ungraded rows
     *     using full physical sensor height pass->phys_h, solve once into s_hb->opt_acc[3],
     *     and cache for Pass 2.
     *   - On Pass 2 (BAKE_REMAINDER): reuse cached s_hb->opt_acc[3] (ZERO graded/ungraded mixing,
     *     100% seamless optical continuity across row phases, 2x faster!). If a concurrent burst
     *     evicted the cache, re-extract cleanly from ungraded slice 0 (ph=1 raw ISP rows!). */
    s_job.do_opt = 0;
    if (is_main_photo &&
        (s_cfg.hal_pct > 0 || s_cfg.scatter_pct > 0 || s_cfg.diff_family > 0 || s_cfg.boost_ev_x10 > 0)) {
        int cache_hit = (pass->action == S5_PHOTO_ACT_BAKE_REMAINDER &&
                         s_opt_cache_valid &&
                         s_opt_cache_y_va == pass->y_va &&
                         s_opt_cache_c_va == pass->c_va &&
                         s_opt_cache_w == pass->w &&
                         s_opt_cache_cfg_gen == s_cfg_gen);
        if (cache_hit) {
            byte_copy(&s_job.opt_plan, &s_opt_cache_plan, (uint32_t)sizeof(SpkOptPlan));
            s_job.do_opt = 1;
        } else {
            uint32_t cs_m = (eff_cs < SPK_NUM_INPUT_CS) ? eff_cs : 0u;
            spk_opt_build_plan(&s_job.opt_plan, pass->w, pass->phys_h, eff_cs,
                               active_film_format_mm(),
                               s_cfg.diff_family, s_cfg.diff_strength,
                               s_cfg.diff_scale, s_cfg.diff_warmth,
                               s_cfg.scatter_pct, s_film.scatter_core_um,
                               s_film.scatter_tail_um, s_film.scatter_tail_w,
                               s_cfg.hal_pct, s_film.hal_rgb, s_film.hal_sigma_um,
                               s_cfg.boost_ev_x10,
                               s_film.film_raw_mat[cs_m], s_film.film_raw_inv[cs_m]);
            if (s_job.opt_plan.diff_active || s_job.opt_plan.scatter_active ||
                s_job.opt_plan.hal_active || s_job.opt_plan.boost_active) {
                s_job.do_opt = 1;
                if (s_hb->opt_tf_cs != eff_cs) {
                    spk_opt_build_tf_luts(eff_cs, s_opt_dec_u8,
                                          (s_hb->opt_tf_cs == 0xFFu) ? s_opt_enc_srgb : 0,
                                          (s_hb->opt_tf_cs == 0xFFu) ? s_opt_dec_u10 : 0);
                    s_hb->opt_tf_cs = eff_cs;
                }
                if (s_job.opt_plan.lr_active || s_job.opt_plan.boost_active) {
                    const S5PhotoSlice *ex = &pass->slices[0];
                    s_job.y_va     = ex->y_va;
                    s_job.c_va     = ex->c_va;
                    s_job.w        = pass->w;
                    s_job.h        = ex->h;
                    s_job.ys       = ex->ys;
                    s_job.cs       = ex->cs;
                    s_job.y_cached = (int)pass->y_cached;
                    s_job.c_cached = (int)pass->c_cached;
                    s_job.is_nv16  = (int)pass->is_nv16;
                    /* Sampled-row dcache_clean_inv runs inside SPK_JOB_OPT_EXTRACT (50% less flush!) */
                    smp_dispatch_job(SPK_JOB_OPT_EXTRACT);
                    if (s_job.opt_plan.boost_active)
                        spk_opt_prepare_boost(&s_job.opt_plan, s_opt_src[0], s_opt_src[1], s_opt_src[2]);
                    if (s_job.opt_plan.lr_active)
                        smp_dispatch_job(SPK_JOB_OPT_SOLVE);
                }

                s_opt_cache_y_va    = pass->y_va;
                s_opt_cache_c_va    = pass->c_va;
                s_opt_cache_w       = pass->w;
                s_opt_cache_cfg_gen = s_cfg_gen;
                byte_copy(&s_opt_cache_plan, &s_job.opt_plan, (uint32_t)sizeof(SpkOptPlan));
                s_opt_cache_valid   = 1u;
            }
        }
    }

    s_job.w               = pass->w;
    s_job.y_cached        = (int)pass->y_cached;
    s_job.c_cached        = (int)pass->c_cached;
    s_job.is_nv16         = (int)pass->is_nv16;
    s_job.phys_h          = pass->phys_h;
    s_job.grain_scale_pct = (is_main_photo && s_cfg.grain_pct > 0) ? s_cfg.grain_pct : 0;
    s_job.grain_3x3       = s_cfg.grain_cloud ? 1 : 0;
    s_job.usm_q8          = (is_main_photo && s_cfg.usm_pct > 0) ? ((s_cfg.usm_pct * 256) / 100) : 0;

    if (pass->action == S5_PHOTO_ACT_BAKE_REMAINDER &&
        s_opt_cache_y_va == pass->y_va && s_opt_cache_c_va == pass->c_va) {
        s_job.seed_base = s_opt_cache_seed;
    } else {
        s_job.seed_base  = 0x53504B52u ^ (s_cdu_hits * 1664525u) ^ pass->y_phys;
        s_opt_cache_seed = s_job.seed_base;
    }

    /* Render every Core-planned slice (1 slice for FULL/EST, or ph=1..k-1 + phase-0 tail for REMAINDER) */
    uint32_t render_kind = (s_active_grid == 33u) ? SPK_JOB_RENDER_33 : SPK_JOB_RENDER_17;
    for (uint32_t si = 0u; si < pass->slice_count; ++si) {
        const S5PhotoSlice *sl = &pass->slices[si];
        s_job.y_va      = sl->y_va;
        s_job.c_va      = sl->c_va;
        s_job.h         = sl->h;
        s_job.ys        = sl->ys;
        s_job.cs        = sl->cs;
        s_job.dith_mul  = sl->dith_mul;
        s_job.dith_add  = sl->dith_add;
        s_job.phys_row0 = sl->phys_row0;
        s_job.phys_step = sl->phys_step;
        smp_dispatch_job(render_kind);
    }

    if (!pass->decimated)
        s_cdu_hits++;
    s_last_cdu_ms = s5_prof_tick_ms() - t0;

    if (pass->set_exif) {
        format_exif_sw_note(s_exif_sw_tmp, (uint32_t)sizeof(s_exif_sw_tmp));
        pass->set_exif(pass, s_exif_sw_tmp);
    }

    s5_cdu_lock_release(&s_render_lock);

    pass->modified        = 1u;
    pass->touched_partial = 0u;
}

/* ============================================================================
 * Native EXIF ImageDescription (0x010E) Writer Hook (07_postboot3 @ 0x078B061E)
 * ============================================================================ */

static void put16_tiff(uint8_t *dst, uint16_t v, uint32_t big_endian) {
    if (big_endian == 1u) {
        dst[0] = (uint8_t)(v >> 8);
        dst[1] = (uint8_t)(v & 0xFFu);
    } else {
        dst[0] = (uint8_t)(v & 0xFFu);
        dst[1] = (uint8_t)(v >> 8);
    }
}

static void put32_tiff(uint8_t *dst, uint32_t v, uint32_t big_endian) {
    if (big_endian == 1u) {
        dst[0] = (uint8_t)(v >> 24);
        dst[1] = (uint8_t)((v >> 16) & 0xFFu);
        dst[2] = (uint8_t)((v >> 8) & 0xFFu);
        dst[3] = (uint8_t)(v & 0xFFu);
    } else {
        dst[0] = (uint8_t)(v & 0xFFu);
        dst[1] = (uint8_t)((v >> 8) & 0xFFu);
        dst[2] = (uint8_t)((v >> 16) & 0xFFu);
        dst[3] = (uint8_t)(v >> 24);
    }
}

static uint32_t format_exif_desc(char *buf, uint32_t cap) {
    uint32_t p = 0u;
    buf[0] = '\0';

    str_append(buf, &p, cap, "SpektraFilm | ");
    if (s_cfg.active_recipe[0]) {
        str_append(buf, &p, cap, "[");
        str_append_n(buf, &p, cap, s_cfg.active_recipe, SPK_RCP_NAME_MAX);
        str_append(buf, &p, cap, "] ");
    }
    if (s_hb && s_film.name[0])
        str_append_n(buf, &p, cap, s_film.name, 24u);
    else
        str_append(buf, &p, cap, "Film");

    if (s_cfg.scan_film) {
        str_append(buf, &p, cap, " (Scan)");
    } else {
        str_append(buf, &p, cap, " -> ");
        if (s_hb && s_print.name[0])
            str_append_n(buf, &p, cap, s_print.name, 24u);
        else
            str_append(buf, &p, cap, "Print");
    }

    uint8_t cs = (s_baked_cs <= 2u) ? s_baked_cs : resolve_effective_input_cs();
    str_append(buf, &p, cap, " | CS:");
    str_append(buf, &p, cap, (cs == 0u) ? "V-Log" : ((cs == 2u) ? "HLG" : "sRGB/709"));

    str_append(buf, &p, cap, " | EV");
    int32_t ev = s_cfg.ev_x10;
    if (ev >= 0) {
        str_append(buf, &p, cap, "+");
    } else {
        str_append(buf, &p, cap, "-");
        ev = -ev;
    }
    str_append_u32(buf, &p, cap, (uint32_t)(ev / 10));
    str_append(buf, &p, cap, ".");
    str_append_u32(buf, &p, cap, (uint32_t)(ev % 10));

    str_append(buf, &p, cap, " G");
    int32_t gm = s_cfg.film_gamma;
    if (gm < 0) gm = 0;
    str_append_u32(buf, &p, cap, (uint32_t)(gm / 100));
    str_append(buf, &p, cap, ".");
    uint32_t gf = (uint32_t)(gm % 100);
    if (gf < 10u) str_append(buf, &p, cap, "0");
    str_append_u32(buf, &p, cap, gf);

    if (!s_cfg.scan_film) {
        str_append(buf, &p, cap, " Y");
        if (s_cfg.y_shift >= 0) str_append(buf, &p, cap, "+");
        str_append_i32(buf, &p, cap, s_cfg.y_shift);
        str_append(buf, &p, cap, " M");
        if (s_cfg.m_shift >= 0) str_append(buf, &p, cap, "+");
        str_append_i32(buf, &p, cap, s_cfg.m_shift);
        if (s_cfg.print_exp_x10 != 0) {
            int32_t pe = s_cfg.print_exp_x10;
            str_append(buf, &p, cap, " PE");
            if (pe > 0) str_append(buf, &p, cap, "+");
            else { str_append(buf, &p, cap, "-"); pe = -pe; }
            str_append_u32(buf, &p, cap, (uint32_t)(pe / 10));
            str_append(buf, &p, cap, ".");
            str_append_u32(buf, &p, cap, (uint32_t)(pe % 10));
        }
        if (s_cfg.print_gamma != 100) {
            str_append(buf, &p, cap, " PG");
            str_append_i32(buf, &p, cap, s_cfg.print_gamma);
        }
    }
    if (s_cfg.preflash_pct != 0) {
        str_append(buf, &p, cap, " PF");
        str_append_i32(buf, &p, cap, s_cfg.preflash_pct);
    }
    if (s_cfg.dev_exhaust != 0) {
        str_append(buf, &p, cap, " DE");
        str_append_i32(buf, &p, cap, s_cfg.dev_exhaust);
    }
    if (s_cfg.dir_pct != 100) {
        str_append(buf, &p, cap, " DIR");
        str_append_i32(buf, &p, cap, s_cfg.dir_pct);
    }

    str_append(buf, &p, cap, " | ");
    str_append(buf, &p, cap, SPK_FMT_SLUGS[spk_rcp_clamp(s_cfg.film_fmt, 0, 3)]);
    str_append(buf, &p, cap, " Sc");
    str_append_i32(buf, &p, cap, s_cfg.scatter_pct);
    str_append(buf, &p, cap, " Hal");
    str_append_i32(buf, &p, cap, s_cfg.hal_pct);
    if (s_cfg.boost_ev_x10 > 0) {
        str_append(buf, &p, cap, " HB");
        str_append_i32(buf, &p, cap, s_cfg.boost_ev_x10);
    }
    if (s_cfg.diff_family >= 1 && s_cfg.diff_family <= 4) {
        static const char *const DIFF_TAG[4] = { "Glim", "BPM", "PM", "CB" };
        str_append(buf, &p, cap, " ");
        str_append(buf, &p, cap, DIFF_TAG[s_cfg.diff_family - 1]);
        str_append(buf, &p, cap, " ");
        str_append(buf, &p, cap, SPK_DIFF_STR_SLUGS[spk_rcp_clamp(s_cfg.diff_strength, 0, 4)]);
        if (s_cfg.diff_warmth != 0) {
            str_append(buf, &p, cap, " W");
            if (s_cfg.diff_warmth > 0) str_append(buf, &p, cap, "+");
            str_append_i32(buf, &p, cap, s_cfg.diff_warmth);
        }
    }
    str_append(buf, &p, cap, " Gr");
    str_append_i32(buf, &p, cap, s_cfg.grain_pct);
    str_append(buf, &p, cap, " USM");
    str_append_i32(buf, &p, cap, s_cfg.usm_pct);
    return p;
}

static int spktr_write_img_desc(S5TiffCtx *tiff, uint32_t entry_off,
                                S5IfdDesc *ifd_desc, S5ExifTagDesc *tag_desc,
                                uint32_t field_off) {
    (void)field_off;
    if (!tiff || !tiff->tiff_base || !ifd_desc || !tag_desc || !s_cfg.enabled || !s_ready)
        return 1; /* Skip entry -> 100% stock IFD0 */

    uint32_t len = format_exif_desc(s_exif_desc, (uint32_t)sizeof(s_exif_desc));
    if (len == 0u) return 1;

    uint32_t count = len + 1u; /* TIFF ASCII count includes NUL terminator */
    tag_desc->count = count;

    uint8_t *entry = tiff->tiff_base + entry_off;
    put16_tiff(entry + 0u, EXIF_TAG_IMAGE_DESC, tiff->endian);
    put16_tiff(entry + 2u, 2u, tiff->endian); /* TIFF ASCII */
    put32_tiff(entry + 4u, count, tiff->endian);

    if (count <= 4u) {
        for (uint32_t i = 0u; i < 4u; ++i)
            entry[8u + i] = (i < count) ? (uint8_t)s_exif_desc[i] : 0u;
    } else {
        uint32_t data_off = ifd_desc->data_off;
        put32_tiff(entry + 8u, data_off, tiff->endian);
        uint8_t *dst = tiff->tiff_base + data_off;
        for (uint32_t i = 0u; i < count; ++i)
            dst[i] = (uint8_t)s_exif_desc[i];
        if (count & 1u) {
            dst[count] = 0u;
            data_off += count + 1u;
        } else {
            data_off += count;
        }
        ifd_desc->data_off = data_off;
    }

    s_exif_hits++;
    return 0; /* Written! */
}

static void hook_exif_ifd_write(S5IfdWriterState *state, uint32_t *out_end_off) {
    if (!s_orig_ifd_wr) return;

    if (state && state->ifd_desc &&
        state->ifd_desc->table == (S5ExifTagDesc *)(uintptr_t)VA_EXIF_JPEG_IFD0_TBL &&
        state->ifd_desc->count == EXIF_JPEG_IFD0_CNT &&
        s_cfg.enabled && s_ready) {
        s_ifd0_tbl[0].tag       = EXIF_TAG_IMAGE_DESC;
        s_ifd0_tbl[0].type      = 2u;
        s_ifd0_tbl[0].count     = 0u;
        s_ifd0_tbl[0].field_off = 0u;
        s_ifd0_tbl[0].writer    = spktr_write_img_desc;
        byte_copy(&s_ifd0_tbl[1], (const void *)(uintptr_t)VA_EXIF_JPEG_IFD0_TBL,
                  EXIF_JPEG_IFD0_CNT * (uint32_t)sizeof(S5ExifTagDesc));

        state->ifd_desc->table = s_ifd0_tbl;
        state->ifd_desc->count = EXIF_JPEG_IFD0_CNT + 1u;
        s_orig_ifd_wr(state, out_end_off);
        /* Restore stock table ptr; keep actual written count for 0x07804526 next_ifd patch! */
        state->ifd_desc->table = (S5ExifTagDesc *)(uintptr_t)VA_EXIF_JPEG_IFD0_TBL;
        return;
    }

    s_orig_ifd_wr(state, out_end_off);
}

static void ensure_exif_hook(void) {
    if (!s_api) return;
    if (__sync_lock_test_and_set(&s_exif_lock, 1u) != 0u) return;

    const volatile uint32_t *p = (const volatile uint32_t *)(uintptr_t)VA_EXIF_IFD_WRITE;
    if (p[0] == EXIF_IFD_WRITE_SIG0 && p[1] == EXIF_IFD_WRITE_SIG1) {
        /* If 07_postboot3 reloaded on mode switch, retire stale hook slot first */
        if (s_exif_hook_id >= 0) {
            (void)s_api->hook_remove(s_exif_hook_id);
            s_exif_hook_id = -1;
        }
        S5HookId id = -1;
        if (s_api->hook_inline(VA_EXIF_IFD_WRITE, (void *)(uintptr_t)hook_exif_ifd_write,
                               &id, (void **)&s_orig_ifd_wr) == S5_HOOK_OK) {
            s_exif_hook_id = id;
        }
    }

    __sync_lock_release(&s_exif_lock);
}

static void maybe_ensure_exif_hook(void) {
    if (*(const volatile uint32_t *)(uintptr_t)VA_EXIF_IFD_WRITE == EXIF_IFD_WRITE_SIG0)
        ensure_exif_hook();
}

/* ============================================================================
 * 10-bit HLG Photo (.HSP / HEVC Main10) Hook (07_postboot3 @ 0x078D3DC8)
 * Auto-detects HEVC pipeline vs CDU JPEG pipeline; zero FS calls in encoder thread!
 * ============================================================================ */

static void str_append_hex8(char *dst, uint32_t *pos, uint32_t cap, uint8_t v) {
    static const char HEX[] = "0123456789ABCDEF";
    if (*pos + 2u < cap) {
        dst[(*pos)++] = HEX[(v >> 4) & 0xFu];
        dst[(*pos)++] = HEX[v & 0xFu];
        dst[*pos] = '\0';
    }
}

static void hsp_log_probe_line(uint32_t w, uint32_t h, uint32_t comp, uint32_t msb_s,
                               uint32_t lsb_s, uint8_t csgn, uint8_t processed) {
    if (!S5_API_LOG_ENABLED(s_api) || !s_api->log_str) return;
    char msg[128];
    uint32_t p = 0u;
    msg[0] = '\0';
    str_append(msg, &p, sizeof(msg), "[spktr] HSP #");
    str_append_u32(msg, &p, sizeof(msg), s_hsp_hits + 1u);
    str_append(msg, &p, sizeof(msg), " ");
    str_append_u32(msg, &p, sizeof(msg), w);
    str_append(msg, &p, sizeof(msg), "x");
    str_append_u32(msg, &p, sizeof(msg), h);
    str_append(msg, &p, sizeof(msg), " comp=");
    str_append_u32(msg, &p, sizeof(msg), comp);
    str_append(msg, &p, sizeof(msg), " ms=");
    str_append_u32(msg, &p, sizeof(msg), msb_s);
    str_append(msg, &p, sizeof(msg), " ls=");
    str_append_u32(msg, &p, sizeof(msg), lsb_s);
    str_append(msg, &p, sizeof(msg), " csgn=");
    str_append_u32(msg, &p, sizeof(msg), csgn);
    str_append(msg, &p, sizeof(msg), " mid=");
    str_append_hex8(msg, &p, sizeof(msg), s_hsp_snap.mid_y_msb[0]);
    str_append(msg, &p, sizeof(msg), "/");
    str_append_hex8(msg, &p, sizeof(msg), s_hsp_snap.mid_c_msb[0]);
    str_append(msg, &p, sizeof(msg), "/");
    str_append_hex8(msg, &p, sizeof(msg), s_hsp_snap.mid_y_lsb[0]);
    str_append(msg, &p, sizeof(msg), processed ? " OK\n" : " SKIP\n");
    s_api->log_str(msg);
}

static void process_hsp_frame(void *param) {
    maybe_ensure_exif_hook();
    if (!s_cfg.enabled || !s_ready || !s_hb || s_cfg.hsp_mode == SPK_HSP_OFF || !param) return;

    const unsigned char *p = (const unsigned char *)param;
    uint32_t comp   = get32_le(p + 0x1C);
    uint32_t ym_pa  = get32_le(p + 0x20);
    uint32_t cm_pa  = get32_le(p + 0x24);
    uint32_t yl_pa  = get32_le(p + 0x28);
    uint32_t cl_pa  = get32_le(p + 0x2C);
    uint32_t msb_s  = get32_le(p + 0x30);
    uint32_t lsb_s  = get32_le(p + 0x34);
    uint32_t w      = get32_le(p + 0x40);
    uint32_t h      = get32_le(p + 0x44);

    /* Always snapshot param header into static RAM for Phase 0 diagnostics (zero FS I/O!) */
    s_hsp_snap.magic    = SPK_HSP_SNAP_MAGIC;
    s_hsp_snap.shot_num = s_hsp_hits + 1u;
    s_hsp_snap.flags    = s_cfg.hsp_lsb_msb ? 4u : 0u;
    for (uint32_t i = 0u; i < 24u; ++i)
        s_hsp_snap.param_words[i] = get32_le(p + i * 4u);

    if (w < 16u || h < 16u || w > 8192u || h > 6144u || (w & 3u) || (h & 1u)) {
        hsp_log_probe_line(w, h, comp, msb_s, lsb_s, 0u, 0u);
        return;
    }

    if (msb_s < w)        msb_s = (w + 127u) & ~127u;
    if (lsb_s < (w >> 2)) lsb_s = ((w >> 2) + 127u) & ~127u;

    /* Hardware-compressed mid_yc cannot be pixel-edited directly; log & skip cleanly! */
    if (comp != 0u) {
        s_hsp_snap.flags |= 2u;
        hsp_log_probe_line(w, h, comp, msb_s, lsb_s, 0u, 0u);
        s_hsp_hits++;
        return;
    }

    uint32_t c_h = h >> 1;
    int ym_c = 0, cm_c = 0, yl_c = 0, cl_c = 0;
    uint32_t ym_va = s5_cdu_addr_to_cpu_va(ym_pa, msb_s * h,   &ym_c);
    uint32_t cm_va = s5_cdu_addr_to_cpu_va(cm_pa, msb_s * c_h, &cm_c);
    uint32_t yl_va = s5_cdu_addr_to_cpu_va(yl_pa, lsb_s * h,   &yl_c);
    uint32_t cl_va = s5_cdu_addr_to_cpu_va(cl_pa, lsb_s * c_h, &cl_c);
    if (ym_va == 0u || cm_va == 0u || yl_va == 0u || cl_va == 0u) {
        hsp_log_probe_line(w, h, comp, msb_s, lsb_s, 0u, 0u);
        return;
    }

    /* Deduplicate if encoder retries the exact same buffer */
    if (ym_va == s_prev_hsp_ym && cm_va == s_prev_hsp_cm && w == s_prev_hsp_w && h == s_prev_hsp_h)
        return;
    s_prev_hsp_ym = ym_va;
    s_prev_hsp_cm = cm_va;
    s_prev_hsp_w  = w;
    s_prev_hsp_h  = h;

    /* Invalidate probe sample lines & detect C_MSB signedness (unsigned 0x80 vs Milbeaut signed 0x00) */
    uint32_t mid_y  = (h >> 1) & ~1u;
    uint32_t mid_cy = mid_y >> 1;
    uint32_t mid_x  = (w >> 1) & ~3u;
    uint32_t mid_lx = mid_x >> 2;
    if (ym_c) { dcache_clean_inv_span(ym_va, 64u); dcache_clean_inv_span(ym_va + mid_y * msb_s + mid_x, 64u); }
    if (cm_c) {
        dcache_clean_inv_span(cm_va, 64u);
        dcache_clean_inv_span(cm_va + mid_cy * msb_s + mid_x, 64u);
        for (uint32_t iy = 1u; iy <= 8u; ++iy) {
            uint32_t cy = (iy * c_h) / 9u;
            dcache_clean_inv_span(cm_va + cy * msb_s, (w + 31u) & ~31u);
        }
    }
    if (yl_c) { dcache_clean_inv_span(yl_va, 64u); dcache_clean_inv_span(yl_va + mid_y * lsb_s + mid_lx, 64u); }
    if (cl_c) { dcache_clean_inv_span(cl_va, 64u); dcache_clean_inv_span(cl_va + mid_cy * lsb_s + mid_lx, 64u); }
    if (ym_c || cm_c || yl_c || cl_c)
        __asm__ volatile("dsb sy" ::: "memory");

    uint8_t c_signed = spk_hsp_detect_c_signed((const uint8_t *)(uintptr_t)cm_va, w, c_h, msb_s);
    s_hsp_snap.c_is_signed = c_signed;
    s_hsp_snap.y_cached    = (uint8_t)ym_c;
    s_hsp_snap.c_cached    = (uint8_t)cm_c;
    byte_copy(s_hsp_snap.top_y_msb, (const void *)(uintptr_t)ym_va, 32u);
    byte_copy(s_hsp_snap.top_c_msb, (const void *)(uintptr_t)cm_va, 32u);
    byte_copy(s_hsp_snap.top_y_lsb, (const void *)(uintptr_t)yl_va, 32u);
    byte_copy(s_hsp_snap.top_c_lsb, (const void *)(uintptr_t)cl_va, 32u);
    byte_copy(s_hsp_snap.mid_y_msb, (const void *)(uintptr_t)(ym_va + mid_y  * msb_s + mid_x),  32u);
    byte_copy(s_hsp_snap.mid_c_msb, (const void *)(uintptr_t)(cm_va + mid_cy * msb_s + mid_x),  32u);
    byte_copy(s_hsp_snap.mid_y_lsb, (const void *)(uintptr_t)(yl_va + mid_y  * lsb_s + mid_lx), 32u);
    byte_copy(s_hsp_snap.mid_c_lsb, (const void *)(uintptr_t)(cl_va + mid_cy * lsb_s + mid_lx), 32u);

    s_last_pipe = 2u; /* HEVC 10-bit .HSP pipeline auto-detected! */

    /* Phase 0 Probe mode: pure read-only diagnostics, leave pixels 100% untouched! */
    if (s_cfg.hsp_mode == SPK_HSP_PROBE) {
        hsp_log_probe_line(w, h, comp, msb_s, lsb_s, c_signed, 0u);
        s_hsp_hits++;
        return;
    }

    uint32_t t0 = s5_prof_tick_ms();

    /* Auto-switch shared 33^3 LUT buffer to 10-bit Packed 10:10:10 BT.2020 HLG (zero SD I/O!) */
    uint8_t want_out = (s_cfg.hsp_mode == SPK_HSP_HDR_FILM) ? SPK_OUT_HLG_HDR : SPK_OUT_HLG_SDR;
    if (s_lut_fmt != want_out || s_baked_cs != 2u) {
        rebake_from_ram(2u, want_out);
    }

    s_job.y_va          = ym_va;
    s_job.c_va          = cm_va;
    s_job.yl_va         = yl_va;
    s_job.cl_va         = cl_va;
    s_job.w             = w;
    s_job.h             = h;
    s_job.ys            = msb_s;
    s_job.cs            = msb_s;
    s_job.lsb_s         = lsb_s;
    s_job.y_cached      = ym_c;
    s_job.c_cached      = cm_c;
    s_job.yl_cached     = yl_c;
    s_job.cl_cached     = cl_c;
    s_job.is_nv16       = 0;
    s_job.hsp_c_signed  = (int)c_signed;
    s_job.hsp_msb_first = s_cfg.hsp_lsb_msb ? 1 : 0;

    int is_main_photo = (w >= 640u);
    s_job.do_opt = 0;
    if (is_main_photo &&
        (s_cfg.hal_pct > 0 || s_cfg.scatter_pct > 0 || s_cfg.diff_family > 0 || s_cfg.boost_ev_x10 > 0)) {
        spk_opt_build_plan(&s_job.opt_plan, w, h, 2u, /* HLG linear */
                           active_film_format_mm(),
                           s_cfg.diff_family, s_cfg.diff_strength,
                           s_cfg.diff_scale, s_cfg.diff_warmth,
                           s_cfg.scatter_pct, s_film.scatter_core_um,
                           s_film.scatter_tail_um, s_film.scatter_tail_w,
                           s_cfg.hal_pct, s_film.hal_rgb, s_film.hal_sigma_um,
                           s_cfg.boost_ev_x10,
                           s_film.film_raw_mat[2], s_film.film_raw_inv[2]);
        if (s_job.opt_plan.diff_active || s_job.opt_plan.scatter_active ||
            s_job.opt_plan.hal_active || s_job.opt_plan.boost_active) {
            s_job.do_opt = 1;
            s_opt_cache_valid = 0u; /* HSP overwrites shared opt_acc[3] */
            if (s_hb->opt_tf_cs != 2u) {
                spk_opt_build_tf_luts(2u, s_opt_dec_u8,
                                      (s_hb->opt_tf_cs == 0xFFu) ? s_opt_enc_srgb : 0,
                                      (s_hb->opt_tf_cs == 0xFFu) ? s_opt_dec_u10 : 0);
                s_hb->opt_tf_cs = 2u;
            }
            if (s_job.opt_plan.lr_active || s_job.opt_plan.boost_active) {
                /* Sampled-row dcache_clean_inv runs inside SPK_JOB_OPT_EXTRACT_HSP (50% less flush!) */
                smp_dispatch_job(SPK_JOB_OPT_EXTRACT_HSP);
                if (s_job.opt_plan.boost_active)
                    spk_opt_prepare_boost(&s_job.opt_plan, s_opt_src[0], s_opt_src[1], s_opt_src[2]);
                if (s_job.opt_plan.lr_active)
                    smp_dispatch_job(SPK_JOB_OPT_SOLVE);
            }
        }
    }

    s_job.grain_scale_pct = (is_main_photo && s_cfg.grain_pct > 0) ? s_cfg.grain_pct : 0;
    s_job.grain_3x3       = s_cfg.grain_cloud ? 1 : 0;
    s_job.usm_q8          = (is_main_photo && s_cfg.usm_pct > 0) ? ((s_cfg.usm_pct * 256) / 100) : 0;
    s_job.seed_base       = 0x48535031u ^ (s_hsp_hits * 1664525u) ^ ym_pa;

    /* 3-Core SMP 16-row fused 10-bit Halation + 33^3 Packed 10:10:10 LUT + Grain + USM */
    smp_dispatch_job(SPK_JOB_RENDER_HSP10);

    __asm__ volatile("dsb sy" ::: "memory");
    s_hsp_snap.flags |= 1u;
    hsp_log_probe_line(w, h, comp, msb_s, lsb_s, c_signed, 1u);
    s_hsp_hits++;
    s_last_hsp_ms = s5_prof_tick_ms() - t0;
}

static int hook_hsp_conv(void *conv_cfg, void *buf_desc, void *out_desc) {
    s_hsp_uncomp.valid = 0u;
    if (!s_orig_hsp_conv) return 0;

    if (s_cfg.enabled && s_ready && s_cfg.hsp_mode != SPK_HSP_OFF &&
        conv_cfg && buf_desc && out_desc) {
        unsigned char *cc = (unsigned char *)conv_cfg;
        uint16_t bpp  = (uint16_t)((uint16_t)cc[0x34] | ((uint16_t)cc[0x35] << 8));
        uint8_t  comp = cc[0x36];
        if (bpp == 10u && comp == 1u) {
            uint32_t out_w  = get32_le(cc + 0x2C);
            uint32_t out_h  = get32_le(cc + 0x30);
            uint32_t buf_sz = get32_le((const unsigned char *)buf_desc + 0x2C);
            uint32_t msb_s  = (out_w + 127u) & ~127u;
            uint32_t lsb_s  = (((out_w + 3u) >> 2) + 127u) & ~127u;
            uint32_t h_al   = (out_h + 15u) & ~15u;
            uint32_t need   = (msb_s + lsb_s) * (h_al + (h_al >> 1)) + 4096u;
            s_hsp_snap.reserved[0] = buf_sz;
            s_hsp_snap.reserved[1] = need;

            /* Strictly pre-check capacity because 0x072E804C ignores 0x072E83BC's return code! */
            if (out_w >= 16u && out_w <= 8192u && out_h >= 16u && out_h <= 6144u &&
                buf_sz >= need) {
                cc[0x36] = 0u; /* Request uncompressed 10-bit 8+2 Split-Plane (0x0A31) */
                int rc = s_orig_hsp_conv(conv_cfg, buf_desc, out_desc);
                if (rc == 0) {
                    const unsigned char *od = (const unsigned char *)out_desc;
                    uint32_t ow  = get32_le(od + 0x00);
                    uint32_t oh  = get32_le(od + 0x04);
                    uint32_t ym  = get32_le(od + 0x0C);
                    uint32_t cm  = get32_le(od + 0x10);
                    uint32_t yl  = get32_le(od + 0x14);
                    uint32_t cl  = get32_le(od + 0x18);
                    uint32_t ms  = get32_le(od + 0x1C);
                    uint32_t cms = get32_le(od + 0x20);
                    uint32_t ls  = get32_le(od + 0x24);
                    uint32_t cls = get32_le(od + 0x28);
                    uint8_t  oc  = od[0x2E];
                    if (oc == 0u && ym != 0u && cm != 0u && yl != 0u && cl != 0u &&
                        ow >= 16u && oh >= 16u && ms >= ow && ms == cms &&
                        ls >= (ow >> 2) && ls == cls) {
                        s_hsp_uncomp.w          = ow;
                        s_hsp_uncomp.h          = oh;
                        s_hsp_uncomp.y_msb      = ym;
                        s_hsp_uncomp.c_msb      = cm;
                        s_hsp_uncomp.y_lsb      = yl;
                        s_hsp_uncomp.c_lsb      = cl;
                        s_hsp_uncomp.msb_stride = ms;
                        s_hsp_uncomp.lsb_stride = ls;
                        __asm__ volatile("dmb sy" ::: "memory");
                        s_hsp_uncomp.valid      = 1u;
                        s_hsp_snap.reserved[2]  = 1u;
                        return 0;
                    }
                }
                /* Safe fallback: restore stock yc_compress=1 and retry so capture never fails */
                cc[0x36] = 1u;
                s_hsp_uncomp.valid = 0u;
                s_hsp_snap.reserved[2] = 0xDEAD0002u | (((uint32_t)rc & 0xFFu) << 8);
                return s_orig_hsp_conv(conv_cfg, buf_desc, out_desc);
            }
            s_hsp_snap.reserved[2] = 0xDEAD0001u; /* Pool smaller than uncompressed 4-plane need */
        }
    }
    return s_orig_hsp_conv(conv_cfg, buf_desc, out_desc);
}

static int hook_hsp_send(void *param, void *res, void *cb) {
    if (s_hsp_uncomp.valid && param) {
        unsigned char *p = (unsigned char *)param;
        uint32_t pw = get32_le(p + 0x40);
        uint32_t ph = get32_le(p + 0x44);
        if (pw == s_hsp_uncomp.w && ph == s_hsp_uncomp.h) {
            put32_le(p + 0x1C, 0u);
            put32_le(p + 0x20, s_hsp_uncomp.y_msb);
            put32_le(p + 0x24, s_hsp_uncomp.c_msb);
            put32_le(p + 0x28, s_hsp_uncomp.y_lsb);
            put32_le(p + 0x2C, s_hsp_uncomp.c_lsb);
            put32_le(p + 0x30, s_hsp_uncomp.msb_stride);
            put32_le(p + 0x34, s_hsp_uncomp.lsb_stride);
            __asm__ volatile("dmb sy" ::: "memory");
        }
        s_hsp_uncomp.valid = 0u;
    }
    return s_orig_hsp_send ? s_orig_hsp_send(param, res, cb) : 0;
}

static int hook_hsp_enc_start(void *this_obj, void *param) {
    s5_atomic_fetch_add_u32(&s_hsp_busy, 1u);
    s5_cdu_lock_acquire(&s_render_lock, s_api);
    process_hsp_frame(param);
    s5_cdu_lock_release(&s_render_lock);
    s5_atomic_fetch_add_u32(&s_hsp_busy, 0xFFFFFFFFu);
    return s_orig_hsp_enc ? s_orig_hsp_enc(this_obj, param) : 0;
}

static void ensure_hsp_hook(void) {
    if (!s_api) return;
    if (__sync_lock_test_and_set(&s_hsp_lock, 1u) != 0u) return;

    const volatile uint32_t *p = (const volatile uint32_t *)(uintptr_t)VA_HSP_ENC_START;
    if (p[0] == HSP_ENC_SIG0 && p[1] == HSP_ENC_SIG1) {
        if (s_hsp_hook_id >= 0) {
            (void)s_api->hook_remove(s_hsp_hook_id);
            s_hsp_hook_id = -1;
        }
        S5HookId id = -1;
        if (s_api->hook_inline(VA_HSP_ENC_START, (void *)(uintptr_t)hook_hsp_enc_start,
                               &id, (void **)&s_orig_hsp_enc) == S5_HOOK_OK) {
            s_hsp_hook_id = id;
        }
    }

    const volatile uint16_t *pc = (const volatile uint16_t *)(uintptr_t)VA_HSP_CONV_CALL;
    if (pc[0] == HSP_CONV_HW0 && pc[1] == HSP_CONV_HW1 && pc[2] == HSP_CONV_HW2) {
        if (s_hsp_conv_hook_id >= 0) {
            (void)s_api->hook_remove(s_hsp_conv_hook_id);
            s_hsp_conv_hook_id = -1;
        }
        S5HookId id = -1;
        if (s_api->hook_bl(VA_HSP_CONV_CALL, (void *)(uintptr_t)hook_hsp_conv,
                           &id, (void **)&s_orig_hsp_conv) == S5_HOOK_OK) {
            s_hsp_conv_hook_id = id;
        }
    }

    const volatile uint16_t *ps = (const volatile uint16_t *)(uintptr_t)VA_HSP_SEND_CALL;
    if (ps[0] == HSP_SEND_HW0 && ps[1] == HSP_SEND_HW1 && ps[2] == HSP_SEND_HW2) {
        if (s_hsp_send_hook_id >= 0) {
            (void)s_api->hook_remove(s_hsp_send_hook_id);
            s_hsp_send_hook_id = -1;
        }
        S5HookId id = -1;
        if (s_api->hook_bl(VA_HSP_SEND_CALL, (void *)(uintptr_t)hook_hsp_send,
                           &id, (void **)&s_orig_hsp_send) == S5_HOOK_OK) {
            s_hsp_send_hook_id = id;
        }
    }

    __sync_lock_release(&s_hsp_lock);
}

static void maybe_ensure_hsp_hook(void) {
    if (*(const volatile uint32_t *)(uintptr_t)VA_HSP_ENC_START == HSP_ENC_SIG0 ||
        *(const volatile uint16_t *)(uintptr_t)VA_HSP_CONV_CALL == HSP_CONV_HW0 ||
        *(const volatile uint16_t *)(uintptr_t)VA_HSP_SEND_CALL == HSP_SEND_HW0)
        ensure_hsp_hook();
}

/* ============================================================================
 * DevKit A/B KV Persistence (Immediate Flush + SPK2->SPK3 Migration)
 * ============================================================================ */

static void cfg_set_defaults(void) {
    s_cfg.magic            = SPK_CFG_MAGIC;
    s_cfg.enabled          = 1;
    s_cfg.film_idx         = 0;   /* Portra 400 */
    s_cfg.print_idx        = 0;   /* Portra Endura */
    s_cfg.scan_film        = 0;   /* Neg -> Print */
    s_cfg.input_cs         = 0;   /* Auto-detect from camera Photo Style (0x08CC1864) */
    s_cfg.lv_sync          = 1;   /* Live View 9^3 ON */
    s_cfg.grid_mode        = 1;   /* 33^3 High Precision default (eliminates V-Log shadow error!) */
    s_cfg.gc_mode          = 0;   /* CAM16-UCS default (matches upstream spektrafilm!) */
    s_cfg.film_fmt         = 2;   /* 35mm Full-Frame (35.0 mm) */
    s_cfg.ev_x10           = 0;
    s_cfg.film_gamma       = 100;
    s_cfg.y_shift          = 0;
    s_cfg.m_shift          = 0;
    s_cfg.print_exp_x10    = 0;
    s_cfg.print_gamma      = 100;
    s_cfg.print_gamma_fast = 100;
    s_cfg.print_gamma_slow = 100;
    s_cfg.preflash_pct     = 0;
    s_cfg.dev_exhaust      = 0;
    s_cfg.dir_pct          = 100;
    s_cfg.glare_x100       = 3;   /* 0.03% print viewing glare (upstream default!) */
    s_cfg.scatter_pct      = 100; /* 100% = 1.0x physical in-emulsion scatter (upstream default!) */
    s_cfg.hal_pct          = 100; /* 100% = 1.0x stock physical halation (upstream default!) */
    s_cfg.boost_ev_x10     = 0;   /* 0.0 EV highlight boost */
    s_cfg.grain_pct        = 100; /* 100% = 1.0x physical stock+format grain */
    s_cfg.grain_cloud      = 1;   /* 3x3 symmetric physical dye cloud */
    s_cfg.usm_pct          = 70;  /* 0.70 scanner USM (upstream default!) */
    s_cfg.sel_recipe       = 0;
    for (uint32_t i = 0u; i < SPK_RCP_NAME_MAX; ++i) s_cfg.active_recipe[i] = '\0';
    s_cfg.hsp_mode         = SPK_HSP_SDR_HLG; /* Auto 10-bit HEVC .HSP SDR-in-HLG */
    s_cfg.hsp_lsb_msb      = 0;               /* LSB-first 8+2 packing */
    s_cfg.diff_family      = SPK_DIFF_OFF;    /* Optical Diffusion Filter: Off by default */
    s_cfg.diff_strength    = 2;               /* 1/2 stop (upstream default 0.5) */
    s_cfg.diff_scale       = 100;             /* 100% spatial_scale = 1.0 */
    s_cfg.diff_warmth      = 0;               /* +0.00 additive halo warmth bias */
}

static void cfg_sanitize(void) {
    s_cfg.enabled          = s_cfg.enabled ? 1 : 0;
    s_cfg.film_idx         = spk_rcp_clamp(s_cfg.film_idx, 0, 19);
    s_cfg.print_idx        = spk_rcp_clamp(s_cfg.print_idx, 0, 7);
    s_cfg.scan_film        = s_cfg.scan_film ? 1 : 0;
    s_cfg.input_cs         = spk_rcp_clamp(s_cfg.input_cs, 0, 3);
    s_cfg.lv_sync          = s_cfg.lv_sync ? 1 : 0;
    s_cfg.grid_mode        = s_cfg.grid_mode ? 1 : 0;
    s_cfg.gc_mode          = spk_rcp_clamp(s_cfg.gc_mode, 0, 3);
    s_cfg.film_fmt         = spk_rcp_clamp(s_cfg.film_fmt, 0, 3);
    s_cfg.ev_x10           = spk_rcp_clamp(s_cfg.ev_x10, -20, 20);
    s_cfg.film_gamma       = spk_rcp_clamp(s_cfg.film_gamma, 70, 150);
    s_cfg.y_shift          = spk_rcp_clamp(s_cfg.y_shift, -40, 40);
    s_cfg.m_shift          = spk_rcp_clamp(s_cfg.m_shift, -40, 40);
    s_cfg.print_exp_x10    = spk_rcp_clamp(s_cfg.print_exp_x10, -20, 20);
    s_cfg.print_gamma      = spk_rcp_clamp(s_cfg.print_gamma, 70, 150);
    s_cfg.print_gamma_fast = spk_rcp_clamp(s_cfg.print_gamma_fast, 70, 150);
    s_cfg.print_gamma_slow = spk_rcp_clamp(s_cfg.print_gamma_slow, 70, 150);
    s_cfg.preflash_pct     = spk_rcp_clamp(s_cfg.preflash_pct, 0, 100);
    s_cfg.dev_exhaust      = spk_rcp_clamp(s_cfg.dev_exhaust, 0, 100);
    s_cfg.dir_pct          = spk_rcp_clamp(s_cfg.dir_pct, 0, 150);
    s_cfg.glare_x100       = spk_rcp_clamp(s_cfg.glare_x100, 0, 200);
    s_cfg.scatter_pct      = spk_rcp_clamp(s_cfg.scatter_pct, 0, 200);
    s_cfg.hal_pct          = spk_rcp_clamp(s_cfg.hal_pct, 0, 300);
    s_cfg.boost_ev_x10     = spk_rcp_clamp(s_cfg.boost_ev_x10, 0, 60);
    s_cfg.grain_pct        = spk_rcp_clamp(s_cfg.grain_pct, 0, 200);
    s_cfg.grain_cloud      = s_cfg.grain_cloud ? 1 : 0;
    s_cfg.usm_pct          = spk_rcp_clamp(s_cfg.usm_pct, 0, 100);
    s_cfg.sel_recipe       = spk_rcp_clamp(s_cfg.sel_recipe, 0, (int32_t)SPK_MAX_RECIPES - 1);
    s_cfg.active_recipe[SPK_RCP_NAME_MAX - 1u] = '\0';
    s_cfg.hsp_mode         = spk_rcp_clamp(s_cfg.hsp_mode, 0, 3);
    s_cfg.hsp_lsb_msb      = s_cfg.hsp_lsb_msb ? 1 : 0;
    s_cfg.diff_family      = spk_rcp_clamp(s_cfg.diff_family, 0, 4);
    s_cfg.diff_strength    = spk_rcp_clamp(s_cfg.diff_strength, 0, 4);
    s_cfg.diff_scale       = spk_rcp_clamp(s_cfg.diff_scale, 50, 200);
    s_cfg.diff_warmth      = spk_rcp_clamp(s_cfg.diff_warmth, -100, 100);
}

static void save_cfg(void) {
    s_cfg_gen++;
    s_opt_cache_valid = 0u;
    spktr_sync_photo_state();
    if (!s_api || s_kv == S5_KV_INVALID_HANDLE) return;
    s_cfg.magic = SPK_CFG_MAGIC;
    (void)s_api->kv_set_blob(s_kv, "cfg", &s_cfg, (uint32_t)sizeof(s_cfg));
    s_api->ui_mark_cfg_dirty();
    /* Synchronous A/B ping-pong flush so settings survive sudden power-off / sleep! */
    (void)s_api->kv_flush();
}

static void load_cfg(void) {
    cfg_set_defaults();
    if (!s_api || s_kv == S5_KV_INVALID_HANDLE) return;
    SpkUserCfg tmp;
    uint32_t got = 0u;
    if (s_api->kv_get_blob(s_kv, "cfg", &tmp, (uint32_t)sizeof(tmp), &got) == 0 &&
        got == (uint32_t)sizeof(tmp) && tmp.magic == SPK_CFG_MAGIC) {
        byte_copy(&s_cfg, &tmp, (uint32_t)sizeof(s_cfg));
        cfg_sanitize();
    }
}

/* ============================================================================
 * SD Card JSON Recipe Library (A:\SPK\RECIPES.JSN, IMPORT.JSN, R01..R24.JSN)
 * ============================================================================ */

typedef struct {
    uint32_t fd;
} SpkSdIoCtx;

static int spk_sd_read_cb(void *ctx, void *dst, uint32_t len, uint32_t *out_read) {
    SpkSdIoCtx *io = (SpkSdIoCtx *)ctx;
    uint32_t n = s_api->file_read(io->fd, dst, len);
    if (out_read) *out_read = n;
    return 0;
}

static int spk_sd_write_cb(void *ctx, const void *src, uint32_t len) {
    SpkSdIoCtx *io = (SpkSdIoCtx *)ctx;
    return (s_api->file_write(io->fd, src, len) == 0) ? 0 : -1;
}

static void rcp_from_cfg(SpkRecipe *r, const char *name) {
    spk_rcp_set_defaults(r);
    if (name && name[0]) spk_rcp_copy_str(r->name, sizeof(r->name), name);
    r->film_idx         = (uint8_t)s_cfg.film_idx;
    r->print_idx        = (uint8_t)s_cfg.print_idx;
    r->scan_film        = (uint8_t)s_cfg.scan_film;
    r->input_cs         = (uint8_t)s_cfg.input_cs;
    r->gc_mode          = (uint8_t)s_cfg.gc_mode;
    r->grid_mode        = (uint8_t)s_cfg.grid_mode;
    r->film_fmt         = (uint8_t)s_cfg.film_fmt;
    r->grain_cloud      = (uint8_t)s_cfg.grain_cloud;
    r->scatter_pct      = (uint8_t)s_cfg.scatter_pct;
    r->hal_pct          = (uint16_t)s_cfg.hal_pct;
    r->boost_ev_x10     = (uint8_t)s_cfg.boost_ev_x10;
    r->grain_pct        = (uint8_t)s_cfg.grain_pct;
    r->usm_pct          = (uint8_t)s_cfg.usm_pct;
    r->preflash_pct     = (uint8_t)s_cfg.preflash_pct;
    r->dev_exhaust      = (uint8_t)s_cfg.dev_exhaust;
    r->dir_pct          = (uint8_t)s_cfg.dir_pct;
    r->ev_x10           = (int8_t)s_cfg.ev_x10;
    r->y_shift          = (int8_t)s_cfg.y_shift;
    r->m_shift          = (int8_t)s_cfg.m_shift;
    r->print_exp_x10    = (int8_t)s_cfg.print_exp_x10;
    r->film_gamma       = (uint8_t)s_cfg.film_gamma;
    r->print_gamma      = (uint8_t)s_cfg.print_gamma;
    r->print_gamma_fast = (uint8_t)s_cfg.print_gamma_fast;
    r->print_gamma_slow = (uint8_t)s_cfg.print_gamma_slow;
    r->glare_x100       = (uint8_t)s_cfg.glare_x100;
    r->diff_family      = (uint8_t)s_cfg.diff_family;
    r->diff_strength    = (uint8_t)s_cfg.diff_strength;
    r->diff_scale       = (uint8_t)s_cfg.diff_scale;
    r->diff_warmth      = (int8_t)s_cfg.diff_warmth;
    spk_rcp_sanitize(r);
}

static void cfg_from_rcp(const SpkRecipe *r) {
    s_cfg.film_idx         = (int32_t)r->film_idx;
    s_cfg.print_idx        = (int32_t)r->print_idx;
    s_cfg.scan_film        = (int32_t)r->scan_film;
    s_cfg.input_cs         = (int32_t)r->input_cs;
    s_cfg.gc_mode          = (int32_t)r->gc_mode;
    s_cfg.grid_mode        = (int32_t)r->grid_mode;
    s_cfg.film_fmt         = (int32_t)r->film_fmt;
    s_cfg.grain_cloud      = (int32_t)r->grain_cloud;
    s_cfg.scatter_pct      = (int32_t)r->scatter_pct;
    s_cfg.hal_pct          = (int32_t)r->hal_pct;
    s_cfg.boost_ev_x10     = (int32_t)r->boost_ev_x10;
    s_cfg.grain_pct        = (int32_t)r->grain_pct;
    s_cfg.usm_pct          = (int32_t)r->usm_pct;
    s_cfg.preflash_pct     = (int32_t)r->preflash_pct;
    s_cfg.dev_exhaust      = (int32_t)r->dev_exhaust;
    s_cfg.dir_pct          = (int32_t)r->dir_pct;
    s_cfg.ev_x10           = (int32_t)r->ev_x10;
    s_cfg.y_shift          = (int32_t)r->y_shift;
    s_cfg.m_shift          = (int32_t)r->m_shift;
    s_cfg.print_exp_x10    = (int32_t)r->print_exp_x10;
    s_cfg.film_gamma       = (int32_t)r->film_gamma;
    s_cfg.print_gamma      = (int32_t)r->print_gamma;
    s_cfg.print_gamma_fast = (int32_t)r->print_gamma_fast;
    s_cfg.print_gamma_slow = (int32_t)r->print_gamma_slow;
    s_cfg.glare_x100       = (int32_t)r->glare_x100;
    s_cfg.diff_family      = (int32_t)r->diff_family;
    s_cfg.diff_strength    = (int32_t)r->diff_strength;
    s_cfg.diff_scale       = (int32_t)r->diff_scale;
    s_cfg.diff_warmth      = (int32_t)r->diff_warmth;
    spk_rcp_copy_str(s_cfg.active_recipe, sizeof(s_cfg.active_recipe), r->name);
    cfg_sanitize();
}

static uint32_t rcp_strlen(const char *s) {
    uint32_t n = 0u;
    if (!s) return 0u;
    while (s[n]) n++;
    return n;
}

static void rcp_sync_rename_buf(void) {
    if (s_rcp_count > 0u && s_rcp_sel >= 0 && (uint32_t)s_rcp_sel < s_rcp_count) {
        spk_rcp_copy_str(s_rename_buf, sizeof(s_rename_buf), s_recipes[s_rcp_sel].name);
    } else {
        s_rename_buf[0] = '\0';
    }
    s_rename_pos = 0;
}

static int rcp_name_exists(const char *name) {
    for (uint32_t i = 0u; i < s_rcp_count; ++i) {
        if (spk_rcp_strieq(s_recipes[i].name, name)) return 1;
    }
    return 0;
}

static int rcp_same_recipe(const SpkRecipe *a, const SpkRecipe *b) {
    return spk_rcp_strieq(a->name, b->name) &&
           a->film_idx == b->film_idx && a->print_idx == b->print_idx &&
           a->scan_film == b->scan_film && a->input_cs == b->input_cs &&
           a->gc_mode == b->gc_mode && a->grid_mode == b->grid_mode &&
           a->film_fmt == b->film_fmt && a->ev_x10 == b->ev_x10 &&
           a->film_gamma == b->film_gamma && a->y_shift == b->y_shift &&
           a->m_shift == b->m_shift && a->print_exp_x10 == b->print_exp_x10 &&
           a->print_gamma == b->print_gamma &&
           a->print_gamma_fast == b->print_gamma_fast &&
           a->print_gamma_slow == b->print_gamma_slow &&
           a->preflash_pct == b->preflash_pct &&
           a->dev_exhaust == b->dev_exhaust && a->dir_pct == b->dir_pct &&
           a->glare_x100 == b->glare_x100 && a->scatter_pct == b->scatter_pct &&
           a->hal_pct == b->hal_pct && a->boost_ev_x10 == b->boost_ev_x10 &&
           a->grain_pct == b->grain_pct && a->grain_cloud == b->grain_cloud &&
           a->usm_pct == b->usm_pct &&
           a->diff_family == b->diff_family && a->diff_strength == b->diff_strength &&
           a->diff_scale == b->diff_scale && a->diff_warmth == b->diff_warmth;
}

static void rcp_make_unique_name(const char *base, char *out, uint32_t cap) {
    char clean[SPK_RCP_NAME_MAX];
    spk_rcp_copy_str(clean, sizeof(clean), (base && base[0]) ? base : "Recipe");
    spk_rcp_trim_trailing(clean);
    if (!clean[0]) spk_rcp_copy_str(clean, sizeof(clean), "Recipe");
    if (!rcp_name_exists(clean)) {
        spk_rcp_copy_str(out, cap, clean);
        return;
    }
    for (uint32_t n = 2u; n <= 99u; ++n) {
        char cand[SPK_RCP_NAME_MAX];
        uint32_t suf_len = (n >= 10u) ? 3u : 2u; /* " 2" or " 10" */
        uint32_t max_base = (cap > suf_len + 1u) ? (cap - suf_len - 1u) : 1u;
        uint32_t p = 0u;
        cand[0] = '\0';
        str_append_n(cand, &p, sizeof(cand), clean, max_base);
        spk_rcp_trim_trailing(cand);
        p = rcp_strlen(cand);
        str_append(cand, &p, sizeof(cand), " ");
        str_append_u32(cand, &p, sizeof(cand), n);
        if (!rcp_name_exists(cand)) {
            spk_rcp_copy_str(out, cap, cand);
            return;
        }
    }
    spk_rcp_copy_str(out, cap, clean);
}

static uint32_t rcp_parse_file(const char *path, SpkRecipe *dst, uint32_t max_out) {
    if (!s_api || !path) return 0u;
    uint32_t fd = 0u;
    if (s_api->file_open(path, S5_FOPEN_READ, &fd) != 0) return 0u;
    SpkSdIoCtx io = { fd };
    uint32_t cnt = spk_json_parse_recipes(spk_sd_read_cb, &io, s_rcp_io_buf,
                                          (uint32_t)sizeof(s_rcp_io_buf), dst, max_out);
    s_api->file_close(fd);
    return cnt;
}

static int rcp_save_library_sd(void) {
    if (!s_api) return -1;
    uint8_t drvs[2] = { s_loaded_drv, (uint8_t)(s_loaded_drv ^ 1u) };
    for (uint32_t i = 0u; i < 2u; ++i) {
        char path[28];
        uint32_t fd = 0u;
        build_spk_path(path, drvs[i], "RECIPES.JSN");
        if (s_api->file_open(path, S5_FOPEN_WRITE | S5_FOPEN_MKDIR, &fd) == 0) {
            SpkSdIoCtx io = { fd };
            int rc = spk_json_write_library(spk_sd_write_cb, &io, (char *)s_rcp_io_buf,
                                            (uint32_t)sizeof(s_rcp_io_buf), s_recipes, s_rcp_count);
            s_api->file_close(fd);
            if (rc == 0) return 0;
        }
    }
    return -1;
}

static int rcp_load_library_sd(int fallback_starters) {
    uint8_t drvs[2] = { s_loaded_drv, (uint8_t)(s_loaded_drv ^ 1u) };
    for (uint32_t i = 0u; i < 2u; ++i) {
        char path[28];
        build_spk_path(path, drvs[i], "RECIPES.JSN");
        uint32_t cnt = rcp_parse_file(path, s_recipes, SPK_MAX_RECIPES);
        if (cnt > 0u) {
            s_rcp_count = cnt;
            s_rcp_sel = spk_rcp_clamp(s_cfg.sel_recipe, 0, (int32_t)cnt - 1);
            rcp_sync_rename_buf();
            return (int)cnt;
        }
    }
    if (fallback_starters && s_rcp_count == 0u) {
        spk_rcp_init_starters(s_recipes, &s_rcp_count);
        s_rcp_sel = spk_rcp_clamp(s_cfg.sel_recipe, 0, (int32_t)s_rcp_count - 1);
        rcp_sync_rename_buf();
    }
    return 0;
}

static uint32_t rcp_merge_imported(const SpkRecipe *src, uint32_t n) {
    uint32_t added = 0u;
    for (uint32_t i = 0u; i < n && s_rcp_count < SPK_MAX_RECIPES; ++i) {
        int dup = 0;
        for (uint32_t j = 0u; j < s_rcp_count; ++j) {
            if (rcp_same_recipe(&s_recipes[j], &src[i])) { dup = 1; break; }
        }
        if (dup) continue;
        byte_copy(&s_recipes[s_rcp_count], &src[i], (uint32_t)sizeof(SpkRecipe));
        rcp_make_unique_name(src[i].name, s_recipes[s_rcp_count].name, sizeof(s_recipes[0].name));
        s_rcp_count++;
        added++;
    }
    return added;
}

static void build_rcp_slot_fname(char *out, uint32_t slot_1based) {
    out[0] = 'R';
    out[1] = (char)('0' + ((slot_1based / 10u) % 10u));
    out[2] = (char)('0' + (slot_1based % 10u));
    out[3] = '.'; out[4] = 'J'; out[5] = 'S'; out[6] = 'N'; out[7] = '\0';
}

/* Reusable enum labels (compact ASCII + existing CJK to respect 1 MB S5_DK.BIN font cap!) */
static const char *const LBL_SCAN[2]  = {
    "spktr.scan_print", "spktr.scan_slide"
};
static const char *const LBL_CS[4]    = {
    "spktr.cs_auto", "V-Log", "sRGB/709", "HLG"
};
static const char *const LBL_GRID[2]  = {
    "spktr.grid_17", "spktr.grid_33"
};
static const char *const LBL_GC[4]    = {
    "CAM16-UCS", "Oklch", "ACES-RGC", "spktr.off"
};
static const char *const LBL_FMT[4]   = {
    "spktr.fmt_16", "spktr.fmt_24",
    "spktr.fmt_35", "spktr.fmt_60"
};
static const char *const LBL_CLOUD[2] = {
    "spktr.cloud_1x", "spktr.cloud_3x"
};
static const char *const LBL_HSP[4]   = {
    "spktr.off", "spktr.hsp_probe", "SDR-HLG", "spktr.hsp_hdr"
};
static const char *const LBL_LSB[2]   = {
    "spktr.lsb_first", "spktr.msb_first"
};
static const char *const LBL_DIFF_FAM[5] = {
    "spktr.off", "Glimmerglass", "Black Pro-Mist", "Pro-Mist", "CineBloom"
};
static const char *const LBL_DIFF_STR[5] = { "1/8", "1/4", "1/2", "1", "2" };

static const char *const LBL_FILMS[20] = {
    "Portra 400", "Portra 160", "Portra 800", "Portra800+1", "Portra800+2",
    "Ektar 100", "Gold 200", "UltraMax400", "V3 50D", "V3 250D",
    "Verita 200D", "V3 200T", "V3 500T", "Fuji 400H", "Fuji C200",
    "Fuji XTRA", "Velvia 100", "Provia 100F", "Ektachr 100", "Kodachr 64",
};

static const char *const LBL_PRINTS[8] = {
    "Portra Endr", "Supra Endr", "Ultra Endr", "Endr Prem",
    "Ektacolor", "Fuji Crystl", "Kodak 2383", "Kodak 2393",
};

/* Non-intrusive V-Log reminder: Live View HUD badge + toast when V-Log is not enabled */
static void maybe_warn_not_vlog(void) {
    if (!s_api || !s_api->ui_toast || !s_cfg.enabled)
        return;
    if (!is_camera_vlog_active()) {
        if (is_camera_hlg_active() && s_cfg.hsp_mode >= SPK_HSP_SDR_HLG)
            s_api->ui_toast("spktr.toast_hlg_note", 2200u);
        else
            s_api->ui_toast("spktr.toast_vlog_warn", 2600u);
    }
}

static void vlog_hud_render(void *ctx, int32_t surf_w, int32_t surf_h) {
    (void)ctx;
    if (!s_api || !s_cfg.enabled || !s_ready)
        return;
    if (s_api->ui_is_open && s_api->ui_is_open())
        return;
    uint8_t disp_mode = *(const volatile uint8_t *)(uintptr_t)S5_VA_LV_DISP_MODE;
    if (disp_mode == 2u) /* Never draw over Playback */
        return;
    if (s_api->struct_size >= (uint32_t)(offsetof(S5CoreApi, is_live_shooting_view) +
                                         sizeof(s_api->is_live_shooting_view)) &&
        s_api->is_live_shooting_view && !s_api->is_live_shooting_view())
        return;
    if (is_camera_vlog_active())
        return;
    if (!s_api->gfx_fill_rrect || !s_api->gfx_draw_text || !s_api->gfx_measure_text)
        return;

    int is_hlg_hsp = (is_camera_hlg_active() && s_cfg.hsp_mode >= SPK_HSP_SDR_HLG);
    const char *msg = is_hlg_hsp ? "spktr.hud_hlg" : "spktr.hud_vlog";
    uint32_t bg_col = is_hlg_hsp ? 0x202020D8u : 0xF0AD14E8u;
    uint8_t  fg_col = is_hlg_hsp ? S5_UI_COL_WHITE : S5_UI_COL_DARK;

    int32_t tw = s_api->gfx_measure_text(1u, msg);
    if (tw < 80) tw = 220;
    int32_t bw = tw + 28;
    int32_t bh = 34;
    if (bw > surf_w - 24) bw = surf_w - 24;
    int32_t bx = (surf_w - bw) / 2;
    int32_t by = (surf_h >= 600) ? 16 : 10;

    s_api->gfx_fill_rrect(bx, by, bw, bh, 8, bg_col);
    s_api->gfx_draw_text(bx + 14, by + 6, 1u, fg_col, msg);
}

/* Generic UI callbacks (ctx points directly to &s_cfg.<field>!) */
static int32_t cb_get_i32(void *ctx) {
    return ctx ? *(const int32_t *)ctx : 0;
}

static void cb_set_toggle(void *ctx, int32_t val) {
    if (ctx) *(int32_t *)ctx = val ? 1 : 0;
    save_cfg();
    if (s_cfg.enabled && (!s_ready || !s_core_ok || !s_hb)) {
        (void)rebuild_spectral_luts();
        (void)rcp_load_library_sd(1);
    } else if (s_cfg.enabled && s_cfg.lv_sync && s_core_ok && s_hb) {
        uint8_t eff_cs = resolve_effective_input_cs();
        if (!s_ready || !s_beef_ready || eff_cs != s_baked_cs) {
            spktr_drain_cdu_for_reconfig();
            s5_cdu_lock_acquire(&s_render_lock, s_api);
            rebake_from_ram(eff_cs, SPK_OUT_SRGB);
            s5_cdu_lock_release(&s_render_lock);
        }
    }
    sync_liveview_isp();
    if (s_vlog_hud != S5_UI_INVALID_HANDLE && s_api && s_api->ui_set_hud_visible)
        (void)s_api->ui_set_hud_visible(s_vlog_hud, s_cfg.enabled ? 1 : 0);
    if (s_cfg.enabled)
        maybe_warn_not_vlog();
    if (s_api && s_api->ui_invalidate)
        s_api->ui_invalidate();
}

static void cb_set_film(void *ctx, int32_t val) {
    if (ctx) *(int32_t *)ctx = val;
    if (s_core_ok && s_hb && val >= 0 && val < (int32_t)s_core.n_films) {
        s_cfg.print_idx = (int32_t)s_core.films[val].def_print;
        s_cfg.scan_film = (s_core.films[val].flags & SPK_FLAG_POSITIVE) ? 1 : 0;
    }
    s_cfg.active_recipe[0] = '\0'; /* Manual stock switch -> custom (clear recipe tag) */
    save_cfg();
    if (!rebuild_spectral_luts()) {
        s_api->ui_toast("spktr.toast_load_fail", 2000u);
    } else {
        maybe_warn_not_vlog();
    }
    s_api->ui_invalidate();
}

static void cb_set_spectral(void *ctx, int32_t val) {
    if (ctx) *(int32_t *)ctx = val;
    save_cfg();
    if (!rebuild_spectral_luts()) {
        s_api->ui_toast("spktr.toast_bake_fail", 2000u);
    }
    s_api->ui_invalidate();
}

static void cb_set_spatial(void *ctx, int32_t val) {
    if (ctx) *(int32_t *)ctx = val;
    save_cfg();
    if (s_api && s_api->ui_invalidate)
        s_api->ui_invalidate();
}

static void cb_action_rebake(void *ctx) {
    (void)ctx;
    if (rebuild_spectral_luts()) {
        if (!is_camera_vlog_active()) {
            maybe_warn_not_vlog();
        } else {
            char msg[48]; uint32_t p = 0u;
            msg[0] = '\0';
            str_append(msg, &p, sizeof(msg), S5_API_TR(s_api, "spktr.baked_pfx"));
            str_append_u32(msg, &p, sizeof(msg), s_active_grid);
            str_append(msg, &p, sizeof(msg), S5_API_TR(s_api, "spktr.baked_mid"));
            str_append_u32(msg, &p, sizeof(msg), s_last_bake_ms);
            str_append(msg, &p, sizeof(msg), "ms");
            s_api->ui_toast(msg, 1800u);
        }
    } else {
        s_api->ui_toast("spktr.toast_no_core", 2200u);
    }
    s_api->ui_invalidate();
}

static void fmt_ev(void *ctx, char *buf, uint32_t cap) {
    int32_t val = cb_get_i32(ctx);
    uint32_t p = 0u; buf[0] = '\0';
    if (val > 0) str_append(buf, &p, cap, "+");
    else if (val < 0) { str_append(buf, &p, cap, "-"); val = -val; }
    str_append_u32(buf, &p, cap, (uint32_t)(val / 10));
    str_append(buf, &p, cap, ".");
    str_append_u32(buf, &p, cap, (uint32_t)(val % 10));
    str_append(buf, &p, cap, " EV");
}

static void fmt_gamma(void *ctx, char *buf, uint32_t cap) {
    int32_t val = cb_get_i32(ctx);
    uint32_t p = 0u; buf[0] = '\0';
    str_append_u32(buf, &p, cap, (uint32_t)(val / 100));
    str_append(buf, &p, cap, ".");
    uint32_t f = (uint32_t)(val % 100);
    if (f < 10u) str_append(buf, &p, cap, "0");
    str_append_u32(buf, &p, cap, f);
}

static void fmt_glare(void *ctx, char *buf, uint32_t cap) {
    int32_t val = cb_get_i32(ctx);
    if (val < 0) val = 0;
    uint32_t p = 0u; buf[0] = '\0';
    str_append_u32(buf, &p, cap, (uint32_t)(val / 100));
    str_append(buf, &p, cap, ".");
    uint32_t f = (uint32_t)(val % 100);
    if (f < 10u) str_append(buf, &p, cap, "0");
    str_append_u32(buf, &p, cap, f);
    str_append(buf, &p, cap, "%");
}

static void fmt_pct(void *ctx, char *buf, uint32_t cap) {
    int32_t val = cb_get_i32(ctx);
    uint32_t p = 0u; buf[0] = '\0';
    str_append_i32(buf, &p, cap, val);
    str_append(buf, &p, cap, "%");
}

static void fmt_cc(void *ctx, char *buf, uint32_t cap) {
    int32_t val = cb_get_i32(ctx);
    uint32_t p = 0u; buf[0] = '\0';
    if (val > 0) str_append(buf, &p, cap, "+");
    str_append_i32(buf, &p, cap, val);
    str_append(buf, &p, cap, " CC");
}

static void fmt_diff_warmth(void *ctx, char *buf, uint32_t cap) {
    int32_t val = cb_get_i32(ctx);
    uint32_t p = 0u; buf[0] = '\0';
    if (val > 0) str_append(buf, &p, cap, "+");
    else if (val < 0) { str_append(buf, &p, cap, "-"); val = -val; }
    str_append_u32(buf, &p, cap, (uint32_t)(val / 100));
    str_append(buf, &p, cap, ".");
    uint32_t f = (uint32_t)(val % 100);
    if (f < 10u) str_append(buf, &p, cap, "0");
    str_append_u32(buf, &p, cap, f);
}

static void fmt_diff_info(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    uint32_t p = 0u; buf[0] = '\0';
    if (s_cfg.diff_family < 1 || s_cfg.diff_family > 4) {
        str_append(buf, &p, cap, S5_API_TR(s_api, "spktr.st_diff_off"));
        return;
    }
    static const char *const TAG[4] = { "Glim", "BPM", "PM", "CB" };
    int fam = s_cfg.diff_family - 1;
    int st  = spk_rcp_clamp(s_cfg.diff_strength, 0, 4);
    float ps    = spk_diff_compute_ps(s_cfg.diff_family, st);
    float w_eff = spk_diff_effective_warmth(s_cfg.diff_family, s_cfg.diff_warmth);
    int32_t ps_pct = (int32_t)(ps * 100.0f + 0.5f);
    int32_t w_i100 = (int32_t)(w_eff * 100.0f + ((w_eff >= 0.0f) ? 0.5f : -0.5f));

    str_append(buf, &p, cap, TAG[fam]);
    str_append(buf, &p, cap, " ");
    str_append(buf, &p, cap, LBL_DIFF_STR[st]);
    str_append(buf, &p, cap, " p=");
    str_append_i32(buf, &p, cap, ps_pct);
    str_append(buf, &p, cap, "% W");
    if (w_i100 >= 0) str_append(buf, &p, cap, "+");
    else { str_append(buf, &p, cap, "-"); w_i100 = -w_i100; }
    str_append_u32(buf, &p, cap, (uint32_t)(w_i100 / 100));
    str_append(buf, &p, cap, ".");
    uint32_t wf = (uint32_t)(w_i100 % 100);
    if (wf < 10u) str_append(buf, &p, cap, "0");
    str_append_u32(buf, &p, cap, wf);
}

static void fmt_vlog_check(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    uint32_t p = 0u; buf[0] = '\0';
    if (is_camera_vlog_active()) {
        str_append(buf, &p, cap, S5_API_TR(s_api, "spktr.st_vlog_on"));
    } else if (is_camera_hlg_active()) {
        str_append(buf, &p, cap, S5_API_TR(s_api, "spktr.st_hlg_on"));
    } else {
        str_append(buf, &p, cap, S5_API_TR(s_api, "spktr.st_vlog_off"));
    }
}

static void fmt_version(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    uint32_t p = 0u;
    if (!buf || cap < 8u) return;
    buf[0] = '\0';
    str_append(buf, &p, cap, "v2.0 Beta");
}

static void fmt_status(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    uint32_t p = 0u; buf[0] = '\0';
    if (!s_core_ok) {
        str_append(buf, &p, cap, S5_API_TR(s_api, "spktr.st_no_core"));
        return;
    }
    if (!s_ready) {
        str_append(buf, &p, cap, S5_API_TR(s_api, "spktr.st_load_err"));
        return;
    }
    str_append(buf, &p, cap, S5_API_TR(s_api, "spktr.st_beta"));
    if (!is_camera_vlog_active()) {
        str_append(buf, &p, cap, S5_API_TR(s_api, "spktr.st_novlog"));
    }
    str_append_u32(buf, &p, cap, s_active_grid);
    str_append(buf, &p, cap, "^3 ");
    if (s_last_pipe == 2u) {
        str_append(buf, &p, cap, "HSP ");
    } else {
        str_append(buf, &p, cap, (s_baked_cs == 0u) ? "VLG " : ((s_baked_cs == 2u) ? "HLG " : "709 "));
    }
    str_append(buf, &p, cap, "J=");
    str_append_u32(buf, &p, cap, s_cdu_hits);
    str_append(buf, &p, cap, " H=");
    str_append_u32(buf, &p, cap, s_hsp_hits);
}

static void fmt_hsp_info(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    uint32_t p = 0u; buf[0] = '\0';
    if (s_hsp_snap.magic != SPK_HSP_SNAP_MAGIC) {
        uint32_t nh = (s_hsp_hook_id >= 0 ? 1u : 0u) +
                      (s_hsp_conv_hook_id >= 0 ? 1u : 0u) +
                      (s_hsp_send_hook_id >= 0 ? 1u : 0u);
        str_append(buf, &p, cap, S5_API_TR(s_api, "spktr.st_hooks"));
        str_append_u32(buf, &p, cap, nh);
        str_append(buf, &p, cap, S5_API_TR(s_api, "spktr.st_nohsp"));
        return;
    }
    str_append(buf, &p, cap, "N=");
    str_append_u32(buf, &p, cap, s_hsp_hits);
    str_append(buf, &p, cap, " C=");
    str_append_u32(buf, &p, cap, s_hsp_snap.param_words[7]); /* offset 0x1C yc_compress */
    if (s_hsp_snap.reserved[2] == 0xDEAD0001u) {
        str_append(buf, &p, cap, " B=");
        str_append_u32(buf, &p, cap, s_hsp_snap.reserved[0] >> 20);
        str_append(buf, &p, cap, "M");
    } else {
        str_append(buf, &p, cap, " S=");
        str_append_u32(buf, &p, cap, s_hsp_snap.c_is_signed);
        str_append(buf, &p, cap, " ");
        str_append_u32(buf, &p, cap, s_last_hsp_ms);
        str_append(buf, &p, cap, "ms");
    }
}

static void cb_hsp_dump_probe(void *ctx) {
    (void)ctx;
    if (!s_api) return;
    if (!S5_API_LOG_ENABLED(s_api)) {
        if (s_api->ui_toast)
            s_api->ui_toast("spktr.toast_need_log", 1800u);
        return;
    }
    if (s_hsp_snap.magic != SPK_HSP_SNAP_MAGIC) {
        s_api->ui_toast("spktr.toast_need_hlg", 1800u);
        return;
    }
    char path[28];
    build_spk_path(path, s_loaded_drv, "HSP_PRB.BIN");
    uint32_t fd = 0u;
    int ok = 0;
    if (s_api->file_open(path, S5_FOPEN_WRITE | S5_FOPEN_MKDIR, &fd) == 0) {
        if (s_api->file_write(fd, &s_hsp_snap, (uint32_t)sizeof(s_hsp_snap)) == 0)
            ok = 1;
        s_api->file_close(fd);
    }
    s_api->ui_toast(ok ? "spktr.toast_prb_ok" : "spktr.toast_prb_fail", 1800u);
}

static void ui_init_item(S5UiItemSpec *it, uint16_t id, uint8_t kind, const char *label, void *ctx) {
    for (uint32_t i = 0u; i < sizeof(*it); ++i) ((uint8_t *)it)[i] = 0u;
    it->plugin_fourcc = FOURCC_SPKR;
    it->item_id       = id;
    it->kind          = kind;
    it->flags         = S5_UI_FLAG_HIGHLIGHT_ON;
    it->label         = label;
    it->ctx           = ctx;
    it->get_val       = cb_get_i32;
}

/* ============================================================================
 * Recipe UI Callbacks (Tab 1: Recipes + Rename Subpage + SD Manage Subpage)
 * ============================================================================ */

static const char RENAME_ALPHA[] =
    " ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_+";
#define RENAME_ALPHA_LEN 66

static int32_t rename_char_to_idx(char c) {
    for (int32_t i = 0; i < RENAME_ALPHA_LEN; ++i) {
        if (RENAME_ALPHA[i] == c) return i;
    }
    return 0;
}

static int32_t cb_get_rcp_sel(void *ctx) {
    (void)ctx;
    if (s_rcp_count == 0u) return 0;
    if (s_rcp_sel < 0 || (uint32_t)s_rcp_sel >= s_rcp_count) s_rcp_sel = 0;
    return s_rcp_sel;
}

static void cb_set_rcp_sel(void *ctx, int32_t val) {
    (void)ctx;
    if (s_rcp_count == 0u) { s_rcp_sel = 0; return; }
    int32_t cnt = (int32_t)s_rcp_count;
    if (val < 0) val = cnt - 1;
    else if (val >= cnt) val = 0;
    s_rcp_sel = val;
    s_cfg.sel_recipe = val;
    rcp_sync_rename_buf();
    s_api->ui_invalidate();
}

static void fmt_rcp_sel(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    uint32_t p = 0u; buf[0] = '\0';
    if (s_rcp_count == 0u) {
        str_append(buf, &p, cap, S5_API_TR(s_api, "spktr.rcp_empty"));
        return;
    }
    int32_t idx = cb_get_rcp_sel(0);
    if (s_cfg.active_recipe[0] && spk_rcp_strieq(s_recipes[idx].name, s_cfg.active_recipe))
        str_append(buf, &p, cap, "*");
    str_append_u32(buf, &p, cap, (uint32_t)(idx + 1));
    str_append(buf, &p, cap, "/");
    str_append_u32(buf, &p, cap, s_rcp_count);
    str_append(buf, &p, cap, " ");
    str_append_n(buf, &p, cap, s_recipes[idx].name, SPK_RCP_NAME_MAX);
}

static void fmt_rcp_active(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    uint32_t p = 0u; buf[0] = '\0';
    if (s_cfg.active_recipe[0])
        str_append_n(buf, &p, cap, s_cfg.active_recipe, SPK_RCP_NAME_MAX);
    else
        str_append(buf, &p, cap, S5_API_TR(s_api, "spktr.rcp_custom"));
}

static void cb_rcp_apply(void *ctx) {
    (void)ctx;
    if (s_rcp_count == 0u) {
        s_api->ui_toast("spktr.toast_no_rcp_app", 1400u);
        return;
    }
    int32_t idx = cb_get_rcp_sel(0);
    cfg_from_rcp(&s_recipes[idx]);
    s_cfg.sel_recipe = idx;
    save_cfg();
    if (!rebuild_spectral_luts()) {
        s_api->ui_toast("spktr.toast_app_fail", 2000u);
    } else if (!is_camera_vlog_active()) {
        maybe_warn_not_vlog();
    } else {
        char msg[48]; uint32_t p = 0u; msg[0] = '\0';
        str_append(msg, &p, sizeof(msg), S5_API_TR(s_api, "spktr.applied_pfx"));
        str_append_n(msg, &p, sizeof(msg), s_recipes[idx].name, SPK_RCP_NAME_MAX);
        s_api->ui_toast(msg, 1600u);
    }
    s_api->ui_invalidate();
}

static void cb_rcp_save_overwrite(void *ctx) {
    (void)ctx;
    if (s_rcp_count == 0u) {
        rcp_from_cfg(&s_recipes[0], SPK_FILM_SHORT[spk_rcp_clamp(s_cfg.film_idx, 0, 19)]);
        s_rcp_count = 1u;
        s_rcp_sel = 0;
    } else {
        int32_t idx = cb_get_rcp_sel(0);
        char keep_name[SPK_RCP_NAME_MAX];
        char keep_auth[SPK_RCP_AUTH_MAX];
        spk_rcp_copy_str(keep_name, sizeof(keep_name), s_recipes[idx].name);
        spk_rcp_copy_str(keep_auth, sizeof(keep_auth), s_recipes[idx].author);
        rcp_from_cfg(&s_recipes[idx], keep_name);
        spk_rcp_copy_str(s_recipes[idx].author, sizeof(s_recipes[idx].author), keep_auth);
    }
    int32_t idx = cb_get_rcp_sel(0);
    spk_rcp_copy_str(s_cfg.active_recipe, sizeof(s_cfg.active_recipe), s_recipes[idx].name);
    s_cfg.sel_recipe = idx;
    save_cfg();
    int rc = rcp_save_library_sd();
    rcp_sync_rename_buf();
    char msg[48]; uint32_t p = 0u; msg[0] = '\0';
    str_append(msg, &p, sizeof(msg), S5_API_TR(s_api, (rc == 0) ? "spktr.saved_pfx" : "spktr.sd_err_pfx"));
    str_append_n(msg, &p, sizeof(msg), s_recipes[idx].name, SPK_RCP_NAME_MAX);
    s_api->ui_toast(msg, 1600u);
    s_api->ui_invalidate();
}

static void cb_rcp_save_new(void *ctx) {
    (void)ctx;
    if (s_rcp_count >= SPK_MAX_RECIPES) {
        s_api->ui_toast("spktr.toast_rcp_full", 1600u);
        return;
    }
    char uname[SPK_RCP_NAME_MAX];
    const char *base = SPK_FILM_SHORT[spk_rcp_clamp(s_cfg.film_idx, 0, 19)];
    rcp_make_unique_name(base, uname, sizeof(uname));
    rcp_from_cfg(&s_recipes[s_rcp_count], uname);
    s_rcp_sel = (int32_t)s_rcp_count;
    s_rcp_count++;
    s_cfg.sel_recipe = s_rcp_sel;
    spk_rcp_copy_str(s_cfg.active_recipe, sizeof(s_cfg.active_recipe), uname);
    save_cfg();
    int rc = rcp_save_library_sd();
    rcp_sync_rename_buf();
    char msg[48]; uint32_t p = 0u; msg[0] = '\0';
    str_append(msg, &p, sizeof(msg), S5_API_TR(s_api, (rc == 0) ? "spktr.new_pfx" : "spktr.sd_err_pfx"));
    str_append_n(msg, &p, sizeof(msg), uname, SPK_RCP_NAME_MAX);
    s_api->ui_toast(msg, 1600u);
    s_api->ui_invalidate();
}

static void cb_rcp_duplicate(void *ctx) {
    (void)ctx;
    if (s_rcp_count == 0u) {
        s_api->ui_toast("spktr.toast_no_rcp_cpy", 1400u);
        return;
    }
    if (s_rcp_count >= SPK_MAX_RECIPES) {
        s_api->ui_toast("spktr.toast_rcp_full", 1600u);
        return;
    }
    int32_t idx = cb_get_rcp_sel(0);
    byte_copy(&s_recipes[s_rcp_count], &s_recipes[idx], (uint32_t)sizeof(SpkRecipe));
    rcp_make_unique_name(s_recipes[idx].name, s_recipes[s_rcp_count].name, sizeof(s_recipes[0].name));
    s_rcp_sel = (int32_t)s_rcp_count;
    s_rcp_count++;
    s_cfg.sel_recipe = s_rcp_sel;
    save_cfg();
    int rc = rcp_save_library_sd();
    rcp_sync_rename_buf();
    char msg[48]; uint32_t p = 0u; msg[0] = '\0';
    str_append(msg, &p, sizeof(msg), S5_API_TR(s_api, (rc == 0) ? "spktr.copied_pfx" : "spktr.sd_err_pfx"));
    str_append_n(msg, &p, sizeof(msg), s_recipes[s_rcp_sel].name, SPK_RCP_NAME_MAX);
    s_api->ui_toast(msg, 1600u);
    s_api->ui_invalidate();
}

/* --- Scheme 1: Inline Dial/Button Character Rename Subpage --- */

static void fmt_rename_preview(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    uint32_t len = rcp_strlen(s_rename_buf);
    uint32_t pos = (uint32_t)spk_rcp_clamp(s_rename_pos, 0, (int32_t)len);
    uint32_t p = 0u; buf[0] = '\0';
    for (uint32_t i = 0u; i < len; ++i) {
        if (i == pos) str_append(buf, &p, cap, "[");
        if (p + 1u < cap) { buf[p++] = s_rename_buf[i]; buf[p] = '\0'; }
        if (i == pos) str_append(buf, &p, cap, "]");
    }
    if (pos == len && len + 1u < SPK_RCP_NAME_MAX) {
        str_append(buf, &p, cap, "[_]");
    }
}

static int32_t cb_get_rename_pos(void *ctx) {
    (void)ctx;
    uint32_t len = rcp_strlen(s_rename_buf);
    int32_t max_p = (len + 1u < SPK_RCP_NAME_MAX) ? (int32_t)len : (int32_t)(SPK_RCP_NAME_MAX - 2u);
    s_rename_pos = spk_rcp_clamp(s_rename_pos, 0, max_p);
    return s_rename_pos;
}

static void cb_set_rename_pos(void *ctx, int32_t val) {
    (void)ctx;
    uint32_t len = rcp_strlen(s_rename_buf);
    int32_t max_p = (len + 1u < SPK_RCP_NAME_MAX) ? (int32_t)len : (int32_t)(SPK_RCP_NAME_MAX - 2u);
    if (val < 0) val = max_p;
    else if (val > max_p) val = 0;
    s_rename_pos = val;
    s_api->ui_invalidate();
}

static void fmt_rename_pos(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    int32_t pos = cb_get_rename_pos(0);
    uint32_t len = rcp_strlen(s_rename_buf);
    uint32_t p = 0u; buf[0] = '\0';
    str_append_u32(buf, &p, cap, (uint32_t)(pos + 1));
    str_append(buf, &p, cap, " / ");
    str_append_u32(buf, &p, cap, len);
    if ((uint32_t)pos == len) str_append(buf, &p, cap, S5_API_TR(s_api, "spktr.ren_add"));
}

static int32_t cb_get_rename_char(void *ctx) {
    (void)ctx;
    uint32_t len = rcp_strlen(s_rename_buf);
    int32_t pos = cb_get_rename_pos(0);
    if ((uint32_t)pos >= len) return 0; /* Space / append */
    return rename_char_to_idx(s_rename_buf[pos]);
}

static void cb_set_rename_char(void *ctx, int32_t val) {
    (void)ctx;
    while (val < 0) val += RENAME_ALPHA_LEN;
    while (val >= RENAME_ALPHA_LEN) val -= RENAME_ALPHA_LEN;
    uint32_t len = rcp_strlen(s_rename_buf);
    int32_t pos = cb_get_rename_pos(0);
    if ((uint32_t)pos >= SPK_RCP_NAME_MAX - 1u) return;
    s_rename_buf[pos] = RENAME_ALPHA[val];
    if ((uint32_t)pos == len) {
        s_rename_buf[len + 1u] = '\0';
    }
    s_api->ui_invalidate();
}

static void fmt_rename_char(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    int32_t idx = cb_get_rename_char(0);
    uint32_t p = 0u; buf[0] = '\0';
    char c = RENAME_ALPHA[idx];
    if (c == ' ') {
        str_append(buf, &p, cap, S5_API_TR(s_api, "spktr.ren_space"));
    } else {
        str_append(buf, &p, cap, "'");
        if (p + 1u < cap) { buf[p++] = c; buf[p] = '\0'; }
        str_append(buf, &p, cap, "'");
    }
}

static void cb_rename_del_char(void *ctx) {
    (void)ctx;
    uint32_t len = rcp_strlen(s_rename_buf);
    if (len == 0u) return;
    uint32_t pos = (uint32_t)cb_get_rename_pos(0);
    if (pos >= len) pos = len - 1u;
    for (uint32_t i = pos; i < len; ++i)
        s_rename_buf[i] = s_rename_buf[i + 1u];
    if (s_rename_pos > 0 && (uint32_t)s_rename_pos >= len)
        s_rename_pos = (int32_t)(len - 1u);
    s_api->ui_invalidate();
}

static void cb_rename_clear(void *ctx) {
    (void)ctx;
    s_rename_buf[0] = '\0';
    s_rename_pos = 0;
    s_api->ui_invalidate();
}

static void cb_rename_save(void *ctx) {
    (void)ctx;
    if (s_rcp_count == 0u) {
        s_api->ui_toast("spktr.toast_no_rcp_sel", 1400u);
        return;
    }
    char clean[SPK_RCP_NAME_MAX];
    spk_rcp_copy_str(clean, sizeof(clean), s_rename_buf);
    spk_rcp_trim_trailing(clean);
    if (!clean[0]) {
        s_api->ui_toast("spktr.toast_name_empty", 1500u);
        return;
    }
    int32_t idx = cb_get_rcp_sel(0);
    int was_active = (s_cfg.active_recipe[0] &&
                      spk_rcp_strieq(s_recipes[idx].name, s_cfg.active_recipe));
    spk_rcp_copy_str(s_recipes[idx].name, sizeof(s_recipes[idx].name), clean);
    if (was_active) {
        spk_rcp_copy_str(s_cfg.active_recipe, sizeof(s_cfg.active_recipe), clean);
        save_cfg();
    }
    int rc = rcp_save_library_sd();
    rcp_sync_rename_buf();
    char msg[48]; uint32_t p = 0u; msg[0] = '\0';
    str_append(msg, &p, sizeof(msg), S5_API_TR(s_api, (rc == 0) ? "spktr.renamed_pfx" : "spktr.sd_err_pfx"));
    str_append_n(msg, &p, sizeof(msg), clean, SPK_RCP_NAME_MAX);
    s_api->ui_toast(msg, 1600u);
    s_api->ui_invalidate();
}

/* --- SD Import / Export / Reload / Delete / Reset Subpage --- */

static void cb_rcp_import_sd(void *ctx) {
    (void)ctx;
    uint32_t total_added = 0u;
    uint32_t first_new = s_rcp_count;
    uint8_t drvs[2] = { s_loaded_drv, (uint8_t)(s_loaded_drv ^ 1u) };

    /* 1. Try IMPORT.JSN (supports single {...}, library {"recipes":[...]}, or bare [...]) */
    for (uint32_t d = 0u; d < 2u && s_rcp_count < SPK_MAX_RECIPES; ++d) {
        char path[28];
        build_spk_path(path, drvs[d], "IMPORT.JSN");
        uint32_t n = rcp_parse_file(path, s_imp_tmp, SPK_MAX_RECIPES);
        if (n > 0u) {
            total_added += rcp_merge_imported(s_imp_tmp, n);
            break;
        }
    }

    /* 2. Scan standalone shared recipes R01.JSN .. R24.JSN on active drive */
    for (uint32_t slot = 1u; slot <= SPK_MAX_RECIPES && s_rcp_count < SPK_MAX_RECIPES; ++slot) {
        char fname[12], path[28];
        build_rcp_slot_fname(fname, slot);
        build_spk_path(path, s_loaded_drv, fname);
        uint32_t n = rcp_parse_file(path, s_imp_tmp, SPK_MAX_RECIPES);
        if (n > 0u)
            total_added += rcp_merge_imported(s_imp_tmp, n);
    }

    if (total_added > 0u) {
        s_rcp_sel = (int32_t)first_new;
        s_cfg.sel_recipe = s_rcp_sel;
        save_cfg();
        int save_rc = rcp_save_library_sd();
        rcp_sync_rename_buf();
        char msg[48]; uint32_t p = 0u; msg[0] = '\0';
        if (save_rc == 0) {
            str_append(msg, &p, sizeof(msg), S5_API_TR(s_api, "spktr.imported_pfx"));
            str_append_u32(msg, &p, sizeof(msg), total_added);
            str_append(msg, &p, sizeof(msg), S5_API_TR(s_api, "spktr.recipes_sfx"));
        } else {
            str_append(msg, &p, sizeof(msg), S5_API_TR(s_api, "spktr.imp_sd_err"));
        }
        s_api->ui_toast(msg, 1800u);
    } else {
        s_api->ui_toast("spktr.toast_no_imp", 1800u);
    }
    s_api->ui_invalidate();
}

static void cb_rcp_export_sd(void *ctx) {
    (void)ctx;
    if (s_rcp_count == 0u) {
        s_api->ui_toast("spktr.toast_no_rcp_exp", 1400u);
        return;
    }
    int32_t idx = cb_get_rcp_sel(0);
    char fname[12], path[28];
    build_rcp_slot_fname(fname, (uint32_t)(idx + 1));
    build_spk_path(path, s_loaded_drv, fname);

    uint32_t fd = 0u;
    int rc = -1;
    if (s_api->file_open(path, S5_FOPEN_WRITE | S5_FOPEN_MKDIR, &fd) == 0) {
        SpkSdIoCtx io = { fd };
        rc = spk_json_write_single(spk_sd_write_cb, &io, (char *)s_rcp_io_buf,
                                   (uint32_t)sizeof(s_rcp_io_buf), &s_recipes[idx]);
        s_api->file_close(fd);
    }
    char msg[48]; uint32_t p = 0u; msg[0] = '\0';
    if (rc == 0) {
        str_append(msg, &p, sizeof(msg), S5_API_TR(s_api, "spktr.exported_pfx"));
        str_append(msg, &p, sizeof(msg), fname);
    } else {
        str_append(msg, &p, sizeof(msg), S5_API_TR(s_api, "spktr.export_fail"));
    }
    s_api->ui_toast(msg, 1800u);
}

static void cb_rcp_reload_sd(void *ctx) {
    (void)ctx;
    int cnt = rcp_load_library_sd(0);
    char msg[48]; uint32_t p = 0u; msg[0] = '\0';
    if (cnt > 0) {
        str_append(msg, &p, sizeof(msg), S5_API_TR(s_api, "spktr.loaded_pfx"));
        str_append_u32(msg, &p, sizeof(msg), (uint32_t)cnt);
        str_append(msg, &p, sizeof(msg), S5_API_TR(s_api, "spktr.recipes_sfx"));
    } else {
        str_append(msg, &p, sizeof(msg), S5_API_TR(s_api, "spktr.no_rcp_sd"));
    }
    s_api->ui_toast(msg, 1600u);
    s_api->ui_invalidate();
}

static void cb_rcp_delete_dialog_res(void *ctx, int32_t btn_idx) {
    (void)ctx;
    if (btn_idx != 1 || s_rcp_count == 0u) return;
    int32_t idx = cb_get_rcp_sel(0);
    if (s_cfg.active_recipe[0] && spk_rcp_strieq(s_recipes[idx].name, s_cfg.active_recipe))
        s_cfg.active_recipe[0] = '\0';
    for (uint32_t i = (uint32_t)idx; i + 1u < s_rcp_count; ++i)
        byte_copy(&s_recipes[i], &s_recipes[i + 1u], (uint32_t)sizeof(SpkRecipe));
    s_rcp_count--;
    if (s_rcp_sel >= (int32_t)s_rcp_count && s_rcp_count > 0u)
        s_rcp_sel = (int32_t)(s_rcp_count - 1u);
    if (s_rcp_count == 0u) s_rcp_sel = 0;
    s_cfg.sel_recipe = s_rcp_sel;
    save_cfg();
    int save_rc = rcp_save_library_sd();
    rcp_sync_rename_buf();
    s_api->ui_toast((save_rc == 0) ? "spktr.toast_rcp_del" : "spktr.toast_del_sd_err", 1600u);
    s_api->ui_invalidate();
}

static void cb_rcp_delete(void *ctx) {
    (void)ctx;
    if (s_rcp_count == 0u) {
        s_api->ui_toast("spktr.toast_no_rcp_del", 1400u);
        return;
    }
    static const S5UiDialogSpec dlg = {
        .title       = "spktr.item_del_rcp",
        .message     = "spktr.dlg_del_msg",
        .btn_left    = "spktr.btn_cancel",
        .btn_right   = "spktr.btn_delete",
        .default_btn = 0u,
        .on_result   = cb_rcp_delete_dialog_res,
    };
    (void)s_api->ui_show_dialog(&dlg);
}

static void cb_reset_dialog_res(void *ctx, int32_t btn_idx) {
    (void)ctx;
    if (btn_idx != 1) return;
    cfg_set_defaults();
    s_cfg.sel_recipe = s_rcp_sel;
    save_cfg();
    int ok = rebuild_spectral_luts();
    s_api->ui_toast(ok ? "spktr.toast_reset_ok" : "spktr.toast_reset_nocore", 1600u);
    s_api->ui_invalidate();
}

static void cb_rcp_reset_defaults(void *ctx) {
    (void)ctx;
    static const S5UiDialogSpec dlg = {
        .title       = "spktr.dlg_rst_title",
        .message     = "spktr.dlg_rst_msg",
        .btn_left    = "spktr.btn_cancel",
        .btn_right   = "spktr.btn_reset",
        .default_btn = 0u,
        .on_result   = cb_reset_dialog_res,
    };
    (void)s_api->ui_show_dialog(&dlg);
}

static void register_ui(void) {
    S5UiHandle l1 = s_api->ui_add_l1_tab("spktr.tab", FOURCC_SPKR);
    if (l1 == S5_UI_INVALID_HANDLE) return;

    /* Subpage A: Scheme-1 Inline Rename (6 items) */
    S5UiHandle pg_ren = s_api->ui_create_page("spktr.pg_ren", FOURCC_SPKR);
    if (pg_ren != S5_UI_INVALID_HANDLE) {
        S5UiItemSpec it;

        ui_init_item(&it, 41u, S5_UI_INFO, "spktr.item_rcp_name", 0);
        it.get_val = 0; it.format_val = fmt_rename_preview;
        s_api->ui_register_item(pg_ren, &it);

        ui_init_item(&it, 42u, S5_UI_INT, "spktr.item_cursor", 0);
        it.int_min = -1; it.int_max = (int16_t)SPK_RCP_NAME_MAX;
        it.int_step = 1; it.int_fast_step = 1;
        it.get_val = cb_get_rename_pos; it.set_val = cb_set_rename_pos;
        it.format_val = fmt_rename_pos;
        s_api->ui_register_item(pg_ren, &it);

        ui_init_item(&it, 43u, S5_UI_INT, "spktr.item_char", 0);
        it.int_min = -1; it.int_max = RENAME_ALPHA_LEN;
        it.int_step = 1; it.int_fast_step = 5;
        it.get_val = cb_get_rename_char; it.set_val = cb_set_rename_char;
        it.format_val = fmt_rename_char;
        s_api->ui_register_item(pg_ren, &it);

        ui_init_item(&it, 44u, S5_UI_ACTION, "spktr.item_del_char", 0);
        it.get_val = 0; it.on_action = cb_rename_del_char;
        s_api->ui_register_item(pg_ren, &it);

        ui_init_item(&it, 45u, S5_UI_ACTION, "spktr.item_clr_name", 0);
        it.get_val = 0; it.on_action = cb_rename_clear;
        s_api->ui_register_item(pg_ren, &it);

        ui_init_item(&it, 46u, S5_UI_ACTION, "spktr.item_save_name", 0);
        it.get_val = 0; it.on_action = cb_rename_save;
        s_api->ui_register_item(pg_ren, &it);
    }

    /* Subpage B: Recipe SD Import / Export / Manage (6 items) */
    S5UiHandle pg_sd = s_api->ui_create_page("spktr.pg_sd", FOURCC_SPKR);
    if (pg_sd != S5_UI_INVALID_HANDLE) {
        S5UiItemSpec it;

        ui_init_item(&it, 51u, S5_UI_INFO, "spktr.item_active_rcp", 0);
        it.get_val = 0; it.format_val = fmt_rcp_active;
        s_api->ui_register_item(pg_sd, &it);

        ui_init_item(&it, 52u, S5_UI_ACTION, "spktr.item_imp_sd", 0);
        it.get_val = 0; it.on_action = cb_rcp_import_sd;
        s_api->ui_register_item(pg_sd, &it);

        ui_init_item(&it, 53u, S5_UI_ACTION, "spktr.item_exp_jsn", 0);
        it.get_val = 0; it.on_action = cb_rcp_export_sd;
        s_api->ui_register_item(pg_sd, &it);

        ui_init_item(&it, 54u, S5_UI_ACTION, "spktr.item_reload_sd", 0);
        it.get_val = 0; it.on_action = cb_rcp_reload_sd;
        s_api->ui_register_item(pg_sd, &it);

        ui_init_item(&it, 55u, S5_UI_ACTION, "spktr.item_del_rcp", 0);
        it.get_val = 0; it.on_action = cb_rcp_delete;
        s_api->ui_register_item(pg_sd, &it);

        ui_init_item(&it, 56u, S5_UI_ACTION, "spktr.item_rst_def", 0);
        it.get_val = 0; it.on_action = cb_rcp_reset_defaults;
        s_api->ui_register_item(pg_sd, &it);
    }

    /* L2 Tab 1 (FIRST TAB): Recipes (7 items) */
    S5UiHandle p0 = s_api->ui_add_l2_tab(l1, "spktr.tab_rcp");
    if (p0 != S5_UI_INVALID_HANDLE) {
        S5UiItemSpec it;

        ui_init_item(&it, 31u, S5_UI_INT, "spktr.item_sel_rcp", 0);
        it.int_min = -1; it.int_max = (int16_t)SPK_MAX_RECIPES;
        it.int_step = 1; it.int_fast_step = 1;
        it.get_val = cb_get_rcp_sel; it.set_val = cb_set_rcp_sel;
        it.format_val = fmt_rcp_sel;
        s_api->ui_register_item(p0, &it);

        ui_init_item(&it, 32u, S5_UI_ACTION, "spktr.item_app_rcp", 0);
        it.get_val = 0; it.on_action = cb_rcp_apply;
        s_api->ui_register_item(p0, &it);

        ui_init_item(&it, 33u, S5_UI_ACTION, "spktr.item_save_ovr", 0);
        it.get_val = 0; it.on_action = cb_rcp_save_overwrite;
        s_api->ui_register_item(p0, &it);

        ui_init_item(&it, 34u, S5_UI_ACTION, "spktr.item_save_new", 0);
        it.get_val = 0; it.on_action = cb_rcp_save_new;
        s_api->ui_register_item(p0, &it);

        ui_init_item(&it, 35u, S5_UI_ACTION, "spktr.item_dup_rcp", 0);
        it.get_val = 0; it.on_action = cb_rcp_duplicate;
        s_api->ui_register_item(p0, &it);

        if (pg_ren != S5_UI_INVALID_HANDLE) {
            ui_init_item(&it, 36u, S5_UI_SUBPAGE, "spktr.item_rename", 0);
            it.get_val = 0; it.target_page = pg_ren;
            s_api->ui_register_item(p0, &it);
        }

        if (pg_sd != S5_UI_INVALID_HANDLE) {
            ui_init_item(&it, 37u, S5_UI_SUBPAGE, "spktr.item_sd_mgr", 0);
            it.get_val = 0; it.target_page = pg_sd;
            s_api->ui_register_item(p0, &it);
        }
    }

    /* Subpage C: Advanced Darkroom & Chemistry (7 items) */
    S5UiHandle pg_dk2 = s_api->ui_create_page("spktr.pg_dk2", FOURCC_SPKR);
    if (pg_dk2 != S5_UI_INVALID_HANDLE) {
        S5UiItemSpec it;

        ui_init_item(&it, 81u, S5_UI_INT, "spktr.item_pg_fast", &s_cfg.print_gamma_fast);
        it.int_min = 70; it.int_max = 150; it.int_step = 5; it.int_fast_step = 10;
        it.set_val = cb_set_spectral; it.format_val = fmt_gamma;
        s_api->ui_register_item(pg_dk2, &it);

        ui_init_item(&it, 82u, S5_UI_INT, "spktr.item_pg_slow", &s_cfg.print_gamma_slow);
        it.int_min = 70; it.int_max = 150; it.int_step = 5; it.int_fast_step = 10;
        it.set_val = cb_set_spectral; it.format_val = fmt_gamma;
        s_api->ui_register_item(pg_dk2, &it);

        ui_init_item(&it, 15u, S5_UI_INT, "spktr.item_preflash", &s_cfg.preflash_pct);
        it.int_min = 0; it.int_max = 100; it.int_step = 10; it.int_fast_step = 20;
        it.set_val = cb_set_spectral; it.format_val = fmt_pct;
        s_api->ui_register_item(pg_dk2, &it);

        ui_init_item(&it, 16u, S5_UI_INT, "spktr.item_dev_exh", &s_cfg.dev_exhaust);
        it.int_min = 0; it.int_max = 100; it.int_step = 10; it.int_fast_step = 20;
        it.set_val = cb_set_spectral; it.format_val = fmt_pct;
        s_api->ui_register_item(pg_dk2, &it);

        ui_init_item(&it, 17u, S5_UI_INT, "spktr.item_dir", &s_cfg.dir_pct);
        it.int_min = 0; it.int_max = 150; it.int_step = 10; it.int_fast_step = 20;
        it.set_val = cb_set_spectral; it.format_val = fmt_pct;
        s_api->ui_register_item(pg_dk2, &it);

        ui_init_item(&it, 83u, S5_UI_INT, "spktr.item_glare", &s_cfg.glare_x100);
        it.int_min = 0; it.int_max = 200; it.int_step = 1; it.int_fast_step = 10;
        it.set_val = cb_set_spectral; it.format_val = fmt_glare;
        s_api->ui_register_item(pg_dk2, &it);

        ui_init_item(&it, 5u, S5_UI_ENUM, "spktr.item_input_cs", &s_cfg.input_cs);
        it.enum_labels = LBL_CS; it.enum_count = 4u; it.set_val = cb_set_spectral;
        s_api->ui_register_item(pg_dk2, &it);
    }

    /* L2 Tab 2: Stock & Pipeline (7 items) */
    S5UiHandle p1 = s_api->ui_add_l2_tab(l1, "spktr.tab_film");
    if (p1 != S5_UI_INVALID_HANDLE) {
        S5UiItemSpec it;

        ui_init_item(&it, 1u, S5_UI_TOGGLE, "spktr.item_enable", &s_cfg.enabled);
        it.set_val = cb_set_toggle;
        s_api->ui_register_item(p1, &it);

        ui_init_item(&it, 2u, S5_UI_ENUM, "spktr.item_film", &s_cfg.film_idx);
        it.enum_labels = LBL_FILMS; it.enum_count = 20u; it.set_val = cb_set_film;
        s_api->ui_register_item(p1, &it);

        ui_init_item(&it, 3u, S5_UI_ENUM, "spktr.item_print", &s_cfg.print_idx);
        it.enum_labels = LBL_PRINTS; it.enum_count = 8u; it.set_val = cb_set_spectral;
        s_api->ui_register_item(p1, &it);

        ui_init_item(&it, 4u, S5_UI_ENUM, "spktr.item_proc", &s_cfg.scan_film);
        it.enum_labels = LBL_SCAN; it.enum_count = 2u; it.set_val = cb_set_spectral;
        s_api->ui_register_item(p1, &it);

        ui_init_item(&it, 8u, S5_UI_ENUM, "spktr.item_fmt", &s_cfg.film_fmt);
        it.enum_labels = LBL_FMT; it.enum_count = 4u; it.set_val = cb_set_spectral;
        s_api->ui_register_item(p1, &it);

        ui_init_item(&it, 6u, S5_UI_TOGGLE, "spktr.item_lv_lut", &s_cfg.lv_sync);
        it.set_val = cb_set_toggle;
        s_api->ui_register_item(p1, &it);

        ui_init_item(&it, 7u, S5_UI_ACTION, "spktr.item_rebake", 0);
        it.get_val = 0; it.on_action = cb_action_rebake;
        s_api->ui_register_item(p1, &it);
    }

    /* L2 Tab 3: Darkroom & Enlarger (7 items) */
    S5UiHandle p2 = s_api->ui_add_l2_tab(l1, "spktr.tab_dark");
    if (p2 != S5_UI_INVALID_HANDLE) {
        S5UiItemSpec it;

        ui_init_item(&it, 11u, S5_UI_INT, "spktr.item_ev", &s_cfg.ev_x10);
        it.int_min = -20; it.int_max = 20; it.int_step = 2; it.int_fast_step = 5;
        it.set_val = cb_set_spectral; it.format_val = fmt_ev;
        s_api->ui_register_item(p2, &it);

        ui_init_item(&it, 12u, S5_UI_INT, "spktr.item_film_g", &s_cfg.film_gamma);
        it.int_min = 70; it.int_max = 150; it.int_step = 5; it.int_fast_step = 10;
        it.set_val = cb_set_spectral; it.format_val = fmt_gamma;
        s_api->ui_register_item(p2, &it);

        ui_init_item(&it, 18u, S5_UI_INT, "spktr.item_pr_ev", &s_cfg.print_exp_x10);
        it.int_min = -20; it.int_max = 20; it.int_step = 2; it.int_fast_step = 5;
        it.set_val = cb_set_spectral; it.format_val = fmt_ev;
        s_api->ui_register_item(p2, &it);

        ui_init_item(&it, 19u, S5_UI_INT, "spktr.item_pr_g", &s_cfg.print_gamma);
        it.int_min = 70; it.int_max = 150; it.int_step = 5; it.int_fast_step = 10;
        it.set_val = cb_set_spectral; it.format_val = fmt_gamma;
        s_api->ui_register_item(p2, &it);

        ui_init_item(&it, 13u, S5_UI_INT, "spktr.item_y_cc", &s_cfg.y_shift);
        it.int_min = -40; it.int_max = 40; it.int_step = 5; it.int_fast_step = 10;
        it.set_val = cb_set_spectral; it.format_val = fmt_cc;
        s_api->ui_register_item(p2, &it);

        ui_init_item(&it, 14u, S5_UI_INT, "spktr.item_m_cc", &s_cfg.m_shift);
        it.int_min = -40; it.int_max = 40; it.int_step = 5; it.int_fast_step = 10;
        it.set_val = cb_set_spectral; it.format_val = fmt_cc;
        s_api->ui_register_item(p2, &it);

        if (pg_dk2 != S5_UI_INVALID_HANDLE) {
            ui_init_item(&it, 20u, S5_UI_SUBPAGE, "spktr.item_more_dk", 0);
            it.get_val = 0; it.target_page = pg_dk2;
            s_api->ui_register_item(p2, &it);
        }
    }

    /* L2 Tab 4: Optics, Grain & Scanner (7 items) */
    S5UiHandle p3 = s_api->ui_add_l2_tab(l1, "spktr.tab_opt");
    if (p3 != S5_UI_INVALID_HANDLE) {
        S5UiItemSpec it;

        ui_init_item(&it, 28u, S5_UI_INT, "spktr.item_scatter", &s_cfg.scatter_pct);
        it.int_min = 0; it.int_max = 200; it.int_step = 10; it.int_fast_step = 25;
        it.set_val = cb_set_spatial; it.format_val = fmt_pct;
        s_api->ui_register_item(p3, &it);

        ui_init_item(&it, 21u, S5_UI_INT, "spktr.item_hal", &s_cfg.hal_pct);
        it.int_min = 0; it.int_max = 300; it.int_step = 10; it.int_fast_step = 25;
        it.set_val = cb_set_spatial; it.format_val = fmt_pct;
        s_api->ui_register_item(p3, &it);

        ui_init_item(&it, 29u, S5_UI_INT, "spktr.item_boost", &s_cfg.boost_ev_x10);
        it.int_min = 0; it.int_max = 60; it.int_step = 5; it.int_fast_step = 10;
        it.set_val = cb_set_spatial; it.format_val = fmt_ev;
        s_api->ui_register_item(p3, &it);

        ui_init_item(&it, 22u, S5_UI_INT, "spktr.item_grain", &s_cfg.grain_pct);
        it.int_min = 0; it.int_max = 200; it.int_step = 10; it.int_fast_step = 25;
        it.set_val = cb_set_spatial; it.format_val = fmt_pct;
        s_api->ui_register_item(p3, &it);

        ui_init_item(&it, 23u, S5_UI_ENUM, "spktr.item_grain_t", &s_cfg.grain_cloud);
        it.enum_labels = LBL_CLOUD; it.enum_count = 2u; it.set_val = cb_set_spatial;
        s_api->ui_register_item(p3, &it);

        ui_init_item(&it, 24u, S5_UI_INT, "spktr.item_usm", &s_cfg.usm_pct);
        it.int_min = 0; it.int_max = 100; it.int_step = 10; it.int_fast_step = 20;
        it.set_val = cb_set_spatial; it.format_val = fmt_pct;
        s_api->ui_register_item(p3, &it);

        ui_init_item(&it, 27u, S5_UI_INFO, "spktr.item_status", 0);
        it.flags |= S5_UI_FLAG_LIVE; it.refresh_ms = 500u;
        it.get_val = 0; it.format_val = fmt_status;
        s_api->ui_register_item(p3, &it);
    }

    /* L2 Tab 5: Grid, Gamut & 10-bit HLG Photo (.HSP) (7 items) */
    S5UiHandle p4 = s_api->ui_add_l2_tab(l1, "spktr.tab_hsp");
    if (p4 != S5_UI_INVALID_HANDLE) {
        S5UiItemSpec it;

        ui_init_item(&it, 25u, S5_UI_ENUM, "spktr.item_grid", &s_cfg.grid_mode);
        it.enum_labels = LBL_GRID; it.enum_count = 2u; it.set_val = cb_set_spectral;
        s_api->ui_register_item(p4, &it);

        ui_init_item(&it, 26u, S5_UI_ENUM, "spktr.item_gc", &s_cfg.gc_mode);
        it.enum_labels = LBL_GC; it.enum_count = 4u; it.set_val = cb_set_spectral;
        s_api->ui_register_item(p4, &it);

        ui_init_item(&it, 61u, S5_UI_ENUM, "spktr.item_hsp", &s_cfg.hsp_mode);
        it.enum_labels = LBL_HSP; it.enum_count = 4u; it.set_val = cb_set_spatial;
        s_api->ui_register_item(p4, &it);

        ui_init_item(&it, 62u, S5_UI_ENUM, "spktr.item_lsb", &s_cfg.hsp_lsb_msb);
        it.enum_labels = LBL_LSB; it.enum_count = 2u; it.set_val = cb_set_spatial;
        s_api->ui_register_item(p4, &it);

        ui_init_item(&it, 63u, S5_UI_ACTION, "spktr.item_dump_prb", 0);
        it.get_val = 0; it.on_action = cb_hsp_dump_probe;
        s_api->ui_register_item(p4, &it);

        ui_init_item(&it, 64u, S5_UI_INFO, "spktr.item_hsp_info", 0);
        it.get_val = 0; it.format_val = fmt_hsp_info;
        s_api->ui_register_item(p4, &it);

        ui_init_item(&it, 65u, S5_UI_INFO, "spktr.item_vlog_chk", 0);
        it.flags |= S5_UI_FLAG_LIVE; it.refresh_ms = 500u;
        it.get_val = 0; it.format_val = fmt_vlog_check;
        s_api->ui_register_item(p4, &it);
    }

    /* L2 Tab 6: Optical Diffusion Filters (Glimmerglass, Black Pro-Mist, Pro-Mist, CineBloom) */
    S5UiHandle p5 = s_api->ui_add_l2_tab(l1, "spktr.tab_diff");
    if (p5 != S5_UI_INVALID_HANDLE) {
        S5UiItemSpec it;

        ui_init_item(&it, 71u, S5_UI_ENUM, "spktr.item_diff_fam", &s_cfg.diff_family);
        it.enum_labels = LBL_DIFF_FAM; it.enum_count = 5u; it.set_val = cb_set_spatial;
        s_api->ui_register_item(p5, &it);

        ui_init_item(&it, 72u, S5_UI_ENUM, "spktr.item_diff_str", &s_cfg.diff_strength);
        it.enum_labels = LBL_DIFF_STR; it.enum_count = 5u; it.set_val = cb_set_spatial;
        s_api->ui_register_item(p5, &it);

        ui_init_item(&it, 73u, S5_UI_INT, "spktr.item_diff_sz", &s_cfg.diff_scale);
        it.int_min = 50; it.int_max = 200; it.int_step = 10; it.int_fast_step = 25;
        it.set_val = cb_set_spatial; it.format_val = fmt_pct;
        s_api->ui_register_item(p5, &it);

        ui_init_item(&it, 74u, S5_UI_INT, "spktr.item_diff_wrm", &s_cfg.diff_warmth);
        it.int_min = -100; it.int_max = 100; it.int_step = 10; it.int_fast_step = 25;
        it.set_val = cb_set_spatial; it.format_val = fmt_diff_warmth;
        s_api->ui_register_item(p5, &it);

        ui_init_item(&it, 75u, S5_UI_INFO, "spktr.item_diff_inf", 0);
        it.get_val = 0; it.format_val = fmt_diff_info;
        s_api->ui_register_item(p5, &it);

        ui_init_item(&it, 76u, S5_UI_INFO, "spktr.item_ver", 0);
        it.flags |= S5_UI_FLAG_DISABLED;
        it.get_val = 0; it.format_val = fmt_version;
        s_api->ui_register_item(p5, &it);
    }
}

/* ============================================================================
 * Hot-Unload & Warm-Reboot Cleanup (spktr_on_deinit)
 * ============================================================================ */

static volatile uint8_t s_unloading            = 0u;
static uint8_t          s_boot_hydrate_pending = 0u;

static void spktr_on_deinit(s5_deinit_reason_t reason) {
    s_unloading            = 1u;
    s_boot_hydrate_pending = 0u;
    s_cfg.enabled          = 0;
    s_cfg.lv_sync          = 0;
    s_ready                = 0u;
    s_beef_ready           = 0u;
    s_core_ok              = 0u;
    s_opt_cache_valid      = 0u;
    s5_dmb_sy();

    /* Fast power-off path (dram_sleep @ 0x0644F9BE): signal SMP workers to stop + pure RAM slot restore only —
     * NEVER call hook_remove, SMP yield/shutdown, AVIO IPC (0x066AE6BD), yield_ms, or heap_free! */
    if (reason == S5_DEINIT_POWER_OFF) {
        s_smp.shutting_down = 1u;
        s_smp.running       = 0u;
        s5_dsb_sy();
        s_exif_hook_id     = -1;
        s_hsp_hook_id      = -1;
        s_hsp_conv_hook_id = -1;
        s_hsp_send_hook_id = -1;
        s_photo_h          = S5_PHOTO_INVALID_HANDLE;
        s_vlog_hud         = S5_UI_INVALID_HANDLE;
        s5_lv_lut_restore_slot1(&s_lv);
        s_lv.applied       = 0u;
        s5_dmb_sy();
        return;
    }

    /* 0. On S5_DEINIT_UNLOAD, Core (s5_plugin_mgr.c) already removed all hooks owned by this
     *    plugin BEFORE invoking on_deinit; clear local IDs only (never remove stale IDs!). */
    s_exif_hook_id     = -1;
    s_hsp_hook_id      = -1;
    s_hsp_conv_hook_id = -1;
    s_hsp_send_hook_id = -1;

    /* 1. Detach from Core Photo Pipeline Service FIRST (drains in-flight CDU & drops DAG refcount!) */
    if (s_photo_h != S5_PHOTO_INVALID_HANDLE && s_api &&
        s_api->struct_size >= (uint32_t)(offsetof(S5CoreApi, photo_unregister) + sizeof(s_api->photo_unregister)) &&
        s_api->photo_unregister) {
        (void)s_api->photo_unregister(s_photo_h);
        s_photo_h = S5_PHOTO_INVALID_HANDLE;
    }

    /* 2. Drain any in-flight 10-bit HSP encode pass (skip RTOS sleep during power-off dram_sleep!) */
    if (reason == S5_DEINIT_UNLOAD) {
        for (uint32_t wait_ms = 0u; s_hsp_busy != 0u && wait_ms < 500u; wait_ms += 2u) {
            if (s_api && s_api->yield_ms)
                s_api->yield_ms(2u);
        }
    }

    /* 3. Shut down SMP worker pool cleanly before plugin arena memory is reclaimed */
    s5_smp_pool_shutdown(&s_smp, s_api);

    /* 4. Hide V-Log reminder HUD & restore stock Live View ISP 0xBEEF slot pointer */
    if (s_vlog_hud != S5_UI_INVALID_HANDLE && s_api && s_api->ui_set_hud_visible) {
        (void)s_api->ui_set_hud_visible(s_vlog_hud, 0);
        s_vlog_hud = S5_UI_INVALID_HANDLE;
    }
    sync_liveview_isp();

    /* 5. Release managed DRAM heap block (~4.3 MiB) cleanly */
    if (s_hb && s_api && s_api->heap_free) {
        SpkHeapBuf *p = s_hb;
        s_hb = 0;
        s_loaded_film = -1;
        s_loaded_prnt = -1;
        s5_dmb_sy();
        s_api->heap_free(p);
    }
}

/* ============================================================================
 * Plugin Entry Point (ABI v3 S5PluginDesc)
 * ============================================================================ */

static S5CoreApi s_api_store;

static void spktr_boot_hydrate_cb(void *ctx) {
    (void)ctx;
    if (s_unloading || !s_boot_hydrate_pending || !s_cfg.enabled)
        return;
    s_boot_hydrate_pending = 0u;
    (void)rebuild_spectral_luts();
    (void)rcp_load_library_sd(1);
    if (!s_unloading && s_api && s_api->ui_invalidate &&
        s_api->ui_is_open && s_api->ui_is_open())
        s_api->ui_invalidate();
}

static int spktr_on_register(const S5PluginCtx *ctx) {
    if (s5_plugin_bind_api(ctx, &s_api_store) != 0)
        return -1;
    const S5CoreApi *api = &s_api_store;
    /* Require Managed DRAM Heap, Core Photo Pipeline, and streaming FS APIs */
    if (!api->heap_alloc || !api->heap_free ||
        !api->photo_register || !api->photo_unregister || !api->photo_set_active ||
        !api->file_open || !api->file_read || !api->file_write || !api->file_close)
        return -1;

    s_api                  = api;
    (void)S5_API_REG_TR(api, k_spktr_tr);
    s_unloading            = 0u;
    s_boot_hydrate_pending = 0u;
    s5_lv_lut_init(&s_lv, api, s_beef9);
    s5_smp_pool_init(&s_smp, s_w_stk, (uint32_t)sizeof(s_w_stk[0]), S5_SMP_BG_WORKER_PRI);
    s_render_lock.next = 0u;
    s_render_lock.now  = 0u;

    s_kv = api->kv_open_self();
    load_cfg();

    /* Attach all 3 Live View LUT BL callsites inside 0x066AE6EC (with full rollback on error) */
    S5HookId id_hlg = S5_HOOK_INVALID_ID, id_lv = S5_HOOK_INVALID_ID, id_apply = S5_HOOK_INVALID_ID;
    if (api->hook_bl(S5_VA_LV_HLG_GATE_CALL, (void *)(uintptr_t)hook_lv_hlg_gate,
                     &id_hlg, (void **)&s_orig_lv_hlg) != S5_HOOK_OK)
        return -4;
    if (api->hook_bl(S5_VA_LV_STYLE_GATE_CALL, (void *)(uintptr_t)hook_lv_style_gate,
                     &id_lv, (void **)&s_orig_lv_gate) != S5_HOOK_OK) {
        (void)api->hook_remove(id_hlg);
        return -5;
    }
    if (api->hook_bl(S5_VA_LV_LUT_APPLY_CALL, (void *)(uintptr_t)hook_lv_lut_apply,
                     &id_apply, (void **)&s_orig_lv_apply) != S5_HOOK_OK) {
        (void)api->hook_remove(id_lv);
        (void)api->hook_remove(id_hlg);
        return -6;
    }

    /* Register with Core Photo Processing Pipeline Service (CDU A/B, Still-DAG Kahn, LRU, EXIF 0x0131) */
    static const S5PhotoEffectSpec photo_spec = {
        .plugin_fourcc = FOURCC_SPKR,
        .flags         = S5_PHOTO_FLAG_DECIMATED_NV16 | S5_PHOTO_FLAG_NV12,
        .min_w         = 1024u,
        .min_h         = 512u,
        .ctx           = 0,
        .process       = spktr_on_photo_pass,
        .on_exif       = spktr_on_exif,
    };
    s_photo_h = api->photo_register(&photo_spec);
    if (s_photo_h == S5_PHOTO_INVALID_HANDLE) {
        (void)api->hook_remove(id_apply);
        (void)api->hook_remove(id_lv);
        (void)api->hook_remove(id_hlg);
        return -2;
    }

    /* Best-effort EXIF ImageDescription (0x010E) + 10-bit HLG (.HSP) hooks on 07_postboot3/05_postboot1 */
    maybe_ensure_exif_hook();
    maybe_ensure_hsp_hook();

    /* Defer enabled-state 4.28 MiB alloc, 3 SD reads, 33^3 spectral bake & RECIPES.JSN
     * off the boot critical path onto on_config_ready() -> s5_sched (PRIO_LOW)! */
    if (s_cfg.enabled)
        s_boot_hydrate_pending = 1u;
    register_ui();

    /* Register Live View V-Log reminder HUD (auto-hides in Playback, Menu, or when V-Log is ON) */
    if (api->ui_register_hud && api->ui_set_hud_visible) {
        S5UiHudSpec hud;
        hud.plugin_fourcc = FOURCC_SPKR;
        hud.name          = "SPK_VLOG";
        hud.refresh_ms    = 500u;
        hud.reserved      = 0u;
        hud.ctx           = 0;
        hud.on_render     = vlog_hud_render;
        hud.on_key        = 0;
        s_vlog_hud = api->ui_register_hud(&hud);
        if (s_vlog_hud != S5_UI_INVALID_HANDLE)
            (void)api->ui_set_hud_visible(s_vlog_hud, s_cfg.enabled ? 1 : 0);
    }

    S5_API_LOG(api, "[spktr] SpektraFilm v2 [BETA] (CoreApi Photo Pipeline) init ok\n");
    api->trace_push('S');
    return 0;
}

static void spktr_on_config_ready(const S5PluginCtx *ctx) {
    (void)ctx;
    if (s_unloading || !s_boot_hydrate_pending || !s_cfg.enabled)
        return;
    if (s_api && s_api->sched_post_deferred &&
        s_api->sched_post_deferred(0u, S5_SCHED_PRIO_LOW, spktr_boot_hydrate_cb, 0) == 0) {
        return;
    }
    spktr_boot_hydrate_cb(0);
}

static void spktr_deinit_v3(const S5PluginCtx *ctx, s5_deinit_reason_t reason) {
    (void)ctx;
    spktr_on_deinit(reason);
}

static const S5PluginDesc g_spktr_desc = {
    .magic           = S5_PLUGIN_DESC_MAGIC,
    .abi_major       = S5_PLUGIN_ABI_MAJOR,
    .name            = "spktr",
    .flags           = S5_PLG_FLAG_NONE,
    .on_register     = spktr_on_register,
    .on_config_ready = spktr_on_config_ready,
    .on_deinit       = spktr_deinit_v3,
};

__attribute__((section(".text.s5_plugin_entry")))
const S5PluginDesc *s5_plugin_entry(void) {
    return &g_spktr_desc;
}
