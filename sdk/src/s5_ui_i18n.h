#ifndef S5_UI_I18N_H
#define S5_UI_I18N_H

#include <stdint.h>

/* ============================================================================
 * Luminol Live Camera-Language Localization (EN + Simplified Chinese)
 *
 * Dynamically reads Panasonic's live active OSD language ID at 0x0B1C3D68
 * (guarded by 0x0B1C3D6C != 0 so offline QEMU / early boot stay English).
 * Whenever the camera switches language — either via Panasonic's native
 * Setup -> Language menu or via cn_lang.s5p — Luminol's entire UI follows
 * automatically on the very next frame with ZERO EEPROM writes and ZERO ABI
 * changes. Brand name "Luminol" stays unchanged in all languages.
 * ============================================================================ */

#define S5_I18N_VA_OSD_LANG_ID    0x0B1C3D68u
#define S5_I18N_VA_OSD_READY_FLAG 0x0B1C3D6Cu

typedef struct {
    const char *en;
    const char *sc;
} S5UiTrEntry;

static inline uint8_t s5_ui_active_osd_lang(void) {
#ifdef S5_HOST_TEST
    return 1u;
#else
    if (*(const volatile uint32_t *)(uintptr_t)S5_I18N_VA_OSD_READY_FLAG == 0u)
        return 1u;
    return *(const volatile uint8_t *)(uintptr_t)S5_I18N_VA_OSD_LANG_ID;
#endif
}

static int s5_i18n_streq(const char *a, const char *b) {
    while (*a && *b) {
        if (*a != *b) return 0;
        a++;
        b++;
    }
    return (*a == '\0' && *b == '\0');
}

static const S5UiTrEntry k_s5_ui_tr[] = {
    /* ---------- Common Values / Dialog Buttons ---------- */
    { "ON", "开" },
    { "OFF", "关" },
    { "Yes", "是" },
    { "No", "否" },
    { "OK", "确定" },
    { "Cancel", "取消" },
    { "Got It", "知道了" },
    { "Info", "说明" },
    { "LEVEL", "级别" },
    { "No LUT", "无 LUT" },
    { "Disabled", "未开启" },
    { "Built-in", "内置壁纸" },

    /* ---------- Core Built-in Tabs & Items (s5_ui_mgr.c) ---------- */
    { "Plugin List", "插件列表" },
    { "System Setup", "系统设置" },
    { "No Plugins Enabled", "未启用插件" },
    { "UI Style", "界面风格" },
    { "S5 Sub-Page", "S5 原生子页" },
    { "Minimal", "极简模式" },
    { "Save Settings", "保存设置" },
    { "Reset Defaults", "恢复默认" },
    { "Active Plugins", "已加载插件" },
    { "Reset all plugin settings\nto default values?",
      "将所有插件设置恢复为\n默认值吗？" },
    { "Settings saved to SD", "设置已保存到 SD 卡" },
    { "Save failed: No SD card", "保存失败: 未检测到 SD 卡" },
    { "Defaults restored", "已恢复默认设置" },

    /* ---------- Core L1/L2 & Item DISP. Help ---------- */
    { "Apply .s5l 3D LUTs to\nJPEG photos with Bayer\ndither & Live View sync.",
      "实时为机内 JPEG 照片\n套用 3D LUT，支持抖动\n与取景实时同步。" },
    { "Imprint retro date stamps\non JPEG photos and set\n3-Core SMP acceleration.",
      "为机内 JPEG 照片打印\n复古胶片日期印记，并\n配置三核 SMP 加速。" },
    { "Remove 30-min rec limit\nand unlock Open Gate /\n400M ALL-I in RAM.",
      "在内存中解除 30 分钟\n录影限制，并解锁 6K 片门\n全开与 400M ALL-I。" },
    { "Switch between 27 built-in\ncamera languages in RAM\nwith zero EEPROM writes.",
      "纯内存切换机内全部 27 种\n原生系统语言，零写 EEPROM\n拔卡即恢复原厂。" },
    { "TTL pre-flash delay fix,\n120fps EVF/DFD mode, M\nburst & Fn2 live preview.",
      "TTL 预闪延迟优化、120fps\n高刷策略、M 档连拍修复\n与 Fn2 实时预览。" },
    { "Mute AF beep or load\ncustom 48kHz WAV sounds\nacross 28 camera slots.",
      "关闭对焦提示音，或为机身\n28 个音效槽位加载自定义\n48kHz WAV 音频。" },
    { "View .s5p plugins loaded\nfrom A:\\MODS\\LIST.TXT\nand inspect memory info.",
      "查看从 A:\\MODS\\LIST.TXT\n加载的所有 .s5p 插件状态\n与内存占用信息。" },
    { "Change UI style, save or\nreset settings, and check\nactive plugin count.",
      "切换界面样式、保存或重置\n全部配置，并查看当前\n已激活插件数量。" },
    { "Blend a custom RGB565\nwallpaper behind dark\nPanasonic menus.",
      "在深色松下原生菜单背景中\n实时叠加自定义 RGB565\n壁纸图片。" },
    { "Press SET to view code,\nBSS memory size, status,\nand base DRAM address.",
      "按 SET 查看该插件的代码\n大小、BSS 内存、运行状态\n与 DRAM 基址。" },
    { "Select menu style:\nS5 Sub-Page or Minimal.",
      "选择菜单风格: S5 原生子页\n或极简模式。" },
    { "Save all settings now to\ndual-slot A/B storage\non the SD card.",
      "立即将当前全部设置写入\nSD 卡双槽 A/B 冗余存储。" },
    { "Restore all Luminol and\nplugin settings back to\nfactory defaults.",
      "将 Luminol 及所有插件的\n设置恢复为出厂默认值。" },
    { "Shows loaded .s5p count\nversus total plugins in\nA:\\MODS\\LIST.TXT.",
      "显示当前成功加载的插件数\n与 A:\\MODS\\LIST.TXT 中\n配置的总数。" },

    /* ---------- lut17.s5p ---------- */
    { "Real-Time LUT", "实时 LUT" },
    { "Date Stamp & Perf", "日期印记与性能" },
    { "LUT Enable", "LUT 总开关" },
    { "LUT Slot", "LUT 槽位" },
    { "LUT Strength", "LUT 强度" },
    { "Bayer Dither", "拜耳抖动防断层" },
    { "Photo Style Scope", "生效照片格调" },
    { "V-Log/Custom", "仅 V-Log / 自定义" },
    { "All Styles", "全部照片格调" },
    { "Live View Sync", "取景实时同步" },
    { "Date Stamp", "复古日期印记" },
    { "Stamp Size", "印记字号" },
    { "Small", "小" },
    { "Medium", "中" },
    { "Large", "大" },
    { "Multi-Core SMP", "三核 SMP 加速" },
    { "Status", "运行状态" },
    { "Export Diag Log", "导出诊断日志" },
    { "LUT read error", "LUT 读取失败" },
    { "Invalid LUT header/format", "LUT 文件格式无效" },
    { "LUT verify error", "LUT 校验失败" },
    { "Baked & cached LUT", "已烘焙并缓存 LUT" },
    { "Saved LUT17.LOG", "已导出 LUT17.LOG" },
    { "Failed to write LUT17.LOG", "写入 LUT17.LOG 失败" },
    { "Apply a 3D LUT to JPEG\nphotos in real time.\nRAW files stay untouched.",
      "拍摄时实时将 3D LUT 套用\n到 JPEG 照片，RAW 文件\n保持原片不受影响。" },
    { "Select a .S5L/.VLT/.CUBE\nLUT file from A:\\LUT or\nB:\\LUT on the SD card.",
      "从 SD 卡 A:\\LUT 或\nB:\\LUT 目录选择要加载的\n.S5L / .VLT / .CUBE 文件。" },
    { "Adjust the blend strength\nof the active 3D LUT\nfrom 0% to 100%.",
      "在 0% 到 100% 之间调节\n当前 3D LUT 的混合强度。" },
    { "Apply 4x4 Bayer dithering\nto reduce 8-bit banding\nin skies and shadows.",
      "启用 4x4 拜耳抖动算法，\n显著减轻天空与暗部的\n8-bit 色彩断层。" },
    { "Choose V-Log / Custom\nonly, or apply the LUT\nto all Photo Styles.",
      "选择仅在 V-Log/自定义档\n生效，或对所有照片格调\n全局套用 LUT。" },
    { "Preview the active LUT\nin LCD / EVF Live View\nvia ISP View Assist.",
      "通过 ISP 视图辅助在屏幕与\nEVF 取景器中实时预览\n当前 LUT 效果。" },
    { "Imprint a retro amber\ndate stamp onto captured\nJPEG photos.",
      "在拍摄的 JPEG 照片右下角\n叠加复古琥珀色胶片\n日期印记。" },
    { "Set the character size\n(Small, Medium, Large)\nfor the date stamp.",
      "设置复古日期印记的字号\n大小（小 / 中 / 大）。" },
    { "Use 3 CPU cores and\nbatched cache tiles for\nfaster 24MP JPEG LUTs.",
      "启用 3 核并行与分块缓存\n加速 24MP 全像素 JPEG\n的 LUT 处理速度。" },
    { "Shows active JPEG hooks,\nprocessed shot count,\nand SMP core state.",
      "显示当前 JPEG 钩子状态、\n已处理照片张数及多核\n运行状态。" },
    { "Save LUT timing and\npipeline diagnostics to\nA:\\LUT17.LOG.",
      "将 LUT 处理耗时与管线\n诊断信息导出至 SD 卡\nA:\\LUT17.LOG。" },

    /* ---------- v_patch.s5p ---------- */
    { "Video Unlock", "视频规格解锁" },
    { "Rec Limit / Spec Unlock", "无限时长与高码率" },
    { "Patch Status", "补丁状态" },
    { "Verify & Reapply", "校验并重新应用" },
    { "6K / 400M / Unlimited ON", "已解锁 6K / 400M / 无限时长" },
    { "Anchor mismatch, aborted", "固件特征不匹配，已中止" },
    { "Restored stock video specs", "已恢复原厂视频规格" },
    { "Enable Video Unlock first", "请先开启视频规格解锁" },
    { "Anchor check failed", "特征校验失败" },
    { "Applied: 79/79 active", "已生效: 79/79 项全部激活" },
    { "Active (Switch to NTSC MOV)", "已生效 (请切至 NTSC MOV)" },
    { "Shows verified video\ntable patches active\nin camera RAM.",
      "显示当前内存中已校验并\n激活的视频规格表补丁状态。" },
    { "Re-check all RAM video\npatch sites and reapply\nif cleared.",
      "重新核验全部视频补丁位点，\n若被系统重置则自动补回。" },

    /* ---------- cn_lang.s5p (All 27 Languages Use Authentic Native Script Directly) ---------- */
    { "Language Unlock", "多语言解锁" },
    { "Language Override", "系统语言切换" },
    { "Extended Languages", "扩展语言列表" },
    { "Active OSD Lang", "当前机内语言" },
    { "Apply Now", "立即应用切换" },
    { "Stock", "原厂默认" },
    { "Stock mode active", "已恢复原厂语言" },
    { "OSD language switched", "系统语言已同步切换" },
    { "OSD pending boot init", "等待系统字库初始化完成" },
    { "Select camera & Luminol\nlanguage in RAM. Enable\nExtended for all 27.",
      "在内存中切换机身语言。\n开启「扩展语言列表」\n可选择全部 27 种语言。" },
    { "OFF: Compact 5-item list\n(SC/TC/JP/EN).\nON: Unlock all 27 langs.",
      "关：精简 5 项列表（原厂/\n简中/繁中/日/英）；开：展开\n全部 27 种机身语言。" },
    { "Shows live Panasonic\nOSD language ID stored\nat 0x0B1C3D68.",
      "显示当前松下原厂内存\n0x0B1C3D68 中实时生效的\n机内语言编号。" },
    { "Re-apply selected RAM\nlanguage and sync OSD\nfont bank immediately.",
      "立即重新应用所选内存语言\n并同步刷新原生矢量字库。" },

    /* ---------- flash.s5p ---------- */
    { "Flash Tuning", "闪光灯优化" },
    { "Controls", "功能开关" },
    { "Parameters", "参数调校" },
    { "TTL Delay Fix", "TTL 延迟优化" },
    { "3rd-Party Compat", "旧副厂灯兼容" },
    { "Fallback Power Lock", "回退锁单闪功率" },
    { "Live View FPS", "帧率策略" },
    { "M-Mode Burst Fix", "M 档连拍修复" },
    { "Fn2 Live Preview", "Fn2 实时预览" },
    { "Restore All Stock", "全部恢复原厂" },
    { "Stock OFF", "原厂关闭" },
    { "Adaptive v4.5", "自适应 v4.5" },
    { "Safe Single", "稳妥单闪" },
    { "Dual Fast", "双闪提速" },
    { "Stock 60fps", "原厂 60fps" },
    { "Flash 120 (EVF)", "插灯 120 (EVF)" },
    { "Flash 120 (DFD)", "插灯 120 (DFD)" },
    { "Lock 120 (EVF)", "锁 120 (EVF)" },
    { "Lock 120 (DFD)", "锁 120 (DFD)" },
    { "Single/FB Power", "单闪/回退功率" },
    { "Fast Low Power", "极速低档功率" },
    { "Fast Mid Power", "极速中档功率" },
    { "Fast High Power", "极速高档功率" },
    { "Bright Threshold", "亮区回退阈值" },
    { "Bright Min Zones", "亮区回退格数" },
    { "Reset Parameters", "重置参数默认" },
    { "Current FPS", "实时帧率" },
    { "TTL Metering", "TTL 测光状态" },
    { "Head & Focus Dist", "灯头与对焦距" },
    { "M-Burst Stats", "M 档连拍统计" },
    { "Fn2 Preview State", "Fn2 预览状态" },
    { "Guard Integrity", "字节守卫状态" },
    { "Plugin Version", "插件版本" },
    { "All Guards OK", "全部守卫正常" },
    { "HSS Safety Notice", "HSS 高速同步安全提示" },
    { "Turn TTL Delay Fix back to\nStock OFF before using HSS,\nor shots may severely overexpose.",
      "开启 TTL 延迟优化后，若使用\nHSS 高速同步闪光，请先切回\n「原厂关闭」以防严重过曝。" },
    { "TTL byte guard failed, aborted", "TTL 补丁字节校验失败，已中止" },
    { "Single flash write failed", "单闪功率写入失败，已中止" },
    { "TTL tuning defaults restored", "TTL 调校参数已恢复默认" },
    { "FPS hook verify failed, aborted", "帧率钩子校验失败，已中止" },
    { "M-burst hook failed, reverted", "M 档连拍挂钩失败，已回滚" },
    { "M-burst ON (TTL auto-bypass)", "M 档连拍已开启 (TTL 自动透传)" },
    { "Fn2 hook failed, reverted", "Fn2 预览挂钩失败，已回滚" },
    { "Set body Fn2=OFF & Constant Prev=ON",
      "需设机身 Fn2=关 且 始终预览=开" },
    { "All flash patches reverted", "全部闪光灯补丁已回滚原厂" },
    { "Reduce TTL pre-flash\nshutter lag via adaptive\nor single-pulse metering.",
      "通过自适应或单脉冲预闪\n大幅降低松下 TTL 闪光\n快门延迟。" },
    { "Treat legacy 3rd-party\nflashes without bounce\nreporting as bounce-ready.",
      "兼容不回传灯头跳闪状态的\n老款副厂闪光灯。" },
    { "Lock fallback pre-flash\npower to Single/FB value\non bright scenes.",
      "亮区触发回退时强制锁定\n使用单闪/回退功率值。" },
    { "Keep 120fps Live View\nwhen flash is mounted\n(EVF or DFD mode).",
      "机顶安装闪光灯时保持\n120fps 高刷取景（可选\nEVF 或 DFD 策略）。" },
    { "Fix manual-flash burst\nlockout while auto-passing\nTTL and flash-off shots.",
      "修复手动 M 档闪光连拍卡顿，\nTTL 与关闪时自动透传。" },
    { "Use Fn2 to toggle Live\nView exposure preview\nwith studio strobes.",
      "使用机身 Fn2 键快速切换\n棚拍引闪实时曝光预览。" },
    { "Revert every flash patch\nbyte-for-byte back to\nstock firmware.",
      "将全部闪光灯内存补丁逐字节\n回滚到原厂固件状态。" },

    /* ---------- sfx.s5p ---------- */
    { "Sound FX", "自定义提示音" },
    { "Focus & Global", "对焦与全局" },
    { "28-Slot Manager", "28 槽位管理" },
    { "Mute AF Beep", "静音对焦提示音" },
    { "Auto-Load SD WAV", "开机自动加载 WAV" },
    { "Heap Pool", "动态内存池" },
    { "Load All SD Sounds", "加载全部卡内音效" },
    { "Select Sound Slot", "选择音效槽位" },
    { "Slot Status", "槽位状态" },
    { "Muted (Safe)", "已静音 (安全)" },
    { "Load Slot WAV", "加载当前槽位 WAV" },
    { "Preview Sound", "试听当前槽位" },
    { "Restore Slot Stock", "恢复当前槽位原厂" },
    { "01 AF Beep 1", "01 对焦音1" },
    { "02 AF Beep 2", "02 对焦音2" },
    { "03 AF Beep 3", "03 对焦音3" },
    { "20 E-Shut Sgl 1", "20 电快单1" },
    { "21 E-Shut Sgl 2", "21 电快单2" },
    { "22 E-Shut Sgl 3", "22 电快单3" },
    { "11 E-Shut Con 1", "11 电快连1" },
    { "12 E-Shut Con 2", "12 电快连2" },
    { "13 E-Shut Con 3", "13 电快连3" },
    { "00 Self-Timer", "00 自拍音" },
    { "14 Slow Open 1", "14 慢门开1" },
    { "15 Slow Open 2", "15 慢门开2" },
    { "16 Slow Open 3", "16 慢门开3" },
    { "17 Slow Close 1", "17 慢门闭1" },
    { "18 Slow Close 2", "18 慢门闭2" },
    { "19 Slow Close 3", "19 慢门闭3" },
    { "24 Timer Beep", "24 定时音" },
    { "08 Short Beep", "08 短单音" },
    { "10 Double Tail", "10 双音尾" },
    { "09 Long Beep", "09 长单音" },
    { "04 Warning", "04 警告音" },
    { "05 Status Long", "05 状态长" },
    { "06 Rec Start", "06 录制音" },
    { "07 Long Done", "07 长完成" },
    { "23 Micro Beep", "23 极短音" },
    { "25 Spare 25", "25 备用25" },
    { "26 Spare 26", "26 备用26" },
    { "27 Loop Alert", "27 循环警" },
    { "Partial load (WAV > 3.0s)", "已加载部分 (有 WAV 超 3.0s)" },
    { "WAV too long (max 3.0s/slot)", "WAV 超时 (单槽最长 3.0s)" },
    { "Loaded & saved custom SFX", "已加载并保存自定义提示音" },
    { "No WAV files found on SD", "未找到卡内提示音 WAV 文件" },
    { "Restored all 28 stock sounds", "已恢复全部 28 槽原厂提示音" },
    { "Slot updated & saved", "当前槽位已更新并保存" },
    { "DRAM heap pool full", "动态内存池空间不足" },
    { "Slot WAV file not found", "未找到对应 WAV 提示音文件" },
    { "Unsupported WAV (16-bit PCM)", "WAV 格式不支持 (仅 16位 PCM)" },
    { "Previewing sound slot", "已触发当前槽位试听" },
    { "Slot restored to stock", "当前槽位已恢复原厂并保存" },

    /* ---------- menu_bg.s5p ---------- */
    { "Menu Theme", "菜单背景壁纸" },
    { "Menu Wallpaper", "背景壁纸选择" },
    { "Wallpaper 01", "壁纸 01" },
    { "Wallpaper 02", "壁纸 02" },
    { "Wallpaper 03", "壁纸 03" },
    { "Wallpaper 04", "壁纸 04" },
    { "Wallpaper 05", "壁纸 05" },
    { "Wallpaper 06", "壁纸 06" },
    { "Wallpaper 07", "壁纸 07" },
    { "Wallpaper 08", "壁纸 08" },
    { "Opacity", "壁纸透明度" },
    { "Memory / Time", "内存与耗时" },
    { "Reload Wallpaper", "重新加载壁纸" },
    { "Active in Panasonic Menu", "已在松下原生菜单生效" },
    { "Missing A:\\BG\\0X.S5B", "未找到 A:\\BG\\0X.S5B 文件" },
    { "Invalid BG (960x640 RGB565)", "壁纸格式无效 (需 960x640)" },
    { "Wallpaper Reloaded", "壁纸已重新加载" },
    { "Restored Pure Black Menu", "已恢复纯黑原厂菜单" },
    { "Wallpaper File Not Found", "未找到壁纸文件" },
    { "Wallpaper Load Failed", "壁纸加载失败" },
    { "Adjust wallpaper blend\nstrength (5% to 60%)\nwith text protection.",
      "在 5% 至 60% 之间调节\n菜单壁纸混合亮度，同时自动\n保护文字清晰度。" },
    { "Shows DRAM buffer usage\nand real-time NEON\nblend duration.",
      "显示壁纸 DRAM 缓存占用\n与实时 NEON 渲染耗时。" },
    { "Reload the selected\n.S5B wallpaper file\nfrom the SD card.",
      "从 SD 卡重新读取当前选中\n的 .S5B 壁纸文件。" },
};

static const char *s5_ui_tr(const char *s) {
    if (!s || !s[0]) return s;
    /* Fast-path: non-ASCII strings (already localized/native scripts) never match ASCII keys. */
    uint8_t c0 = (uint8_t)s[0];
    if (c0 >= 0x80u)
        return s;
    /* Simplified Chinese (ID 6) -> SC UI; all other 26 camera languages -> English default. */
    if (s5_ui_active_osd_lang() != 6u)
        return s;
    uint32_t cnt = (uint32_t)(sizeof(k_s5_ui_tr) / sizeof(k_s5_ui_tr[0]));
    for (uint32_t i = 0u; i < cnt; ++i) {
        if ((uint8_t)k_s5_ui_tr[i].en[0] == c0 && s5_i18n_streq(s, k_s5_ui_tr[i].en))
            return k_s5_ui_tr[i].sc ? k_s5_ui_tr[i].sc : s;
    }
    return s;
}

#endif /* S5_UI_I18N_H */
