/* 28-Slot Custom Camera SFX & DMA-Safe Focus Mute Plugin: sfx.s5p (strict FAT32 8.3)
 *
 * Purely dynamic SD-card plugin for Panasonic Lumix DC-S5 (MC801 V2.9) DevKit:
 *   - 0 bytes modified in NAND, ZERO touches to 0x0F000000 (20_osdover.bin FDL Font!)
 *   - Allocates DMA-safe silence (32 KiB, 128B aligned) and per-slot custom PCM buffers
 *     on demand from Core's managed DRAM heap (api->heap_alloc / api->heap_free:
 *     16 MiB Bank-0 official DRAM slab on real HW, automatic 4.53 MiB PB3 cave fallback)
 *     -> up to 3.0 s per slot at native 48,000 Hz 16-bit mono, with ~5.5 KiB plugin .bss!
 *   - Built-in 4 KiB streaming RIFF/WAVE loader & 16.16 fixed-point linear resampler
 *     directly to native hardware 48,000 Hz mono s16le (verified from 0x064C034A SP804
 *     Timer #3 constants: 0x44AA2 = 281,250 ticks/page @ 27 MHz) with 128B alignment
 *     and mandatory 2,048 B zero silent DMA tail
 *   - Strict FAT32 8.3 paths: A:\SFX\00.WAV..27.WAV (fallback A:\SFX\DEF.WAV, then B:\SFX\...)
 *   - Hot-unload & warm-reboot safe: registers api->register_deinit() AND hooks 0x0644F9BE
 *     (dram_sleep) to restore all 28 stock sound table entries atomically before freeing RAM
 */
#include <stddef.h>
#include "s5_plugin_abi.h"

#define FOURCC_SFX              0x58465353u /* "SSFX" */

/* Verified MC801 V2.9 03_program.bin audio, FS & power-off addresses (outside all 49 redlines) */
#define VA_SOUND_TABLE          0x06E35100u /* 28 x 32B sound descriptor table */
#define VA_AUDIO_PLAY           0x06479B38u /* AUDIO_PlaySound(id, vol: 1=low, 2=high; 0=mute!) */
#define VA_AUDIO_POST_CANCEL    0x064783DAu /* Non-blocking audio queue cancel msg=1 (front) */
#define VA_POWER_OFF_DRAM_SLEEP 0x0644F9BEu /* dram_sleep power-off entry */
#define VA_FS_PARSE_PATH        0x06426DA6u
#define VA_FS_OPEN              0x067DC0D4u
#define VA_FS_READ              0x06432F00u
#define VA_FS_CLOSE             0x067DA160u
#define FS_MODE_READ            0x0001u

#define SFX_PREVIEW_VOL_HIGH    2u          /* 0x06479E3C: 1=low, 2=high, 0->0xFF mute & filtered! */

#define SFX_SLOT_COUNT          28u
#define SFX_TARGET_RATE         48000u      /* Native DC-S5 A-bank hardware SFX rate (0x064C034A) */
#define SFX_MAX_SLOT_SECS       3u          /* Max 3.0s per slot (288,000 B PCM @ 48 kHz mono) */
#define SFX_MAX_SLOT_SAMPLES    (SFX_TARGET_RATE * SFX_MAX_SLOT_SECS)
#define SFX_TAIL_BYTES          2048u       /* Mandatory silent DMA overrun tail */
#define SFX_DMA_ALIGN           128u        /* Hardware audio DMA + Cortex-A7 cache-line alignment */
#define SFX_SILENCE_BYTES       (32u * 1024u)
#define SFX_IO_CHUNK_BYTES      4096u

static const S5TrEntry k_sfx_tr[] = {
    TRANSLATION("sfx.fmt.custom_pfx",       S5_LANG_EN, "Custom "),
    TRANSLATION("sfx.fmt.custom_pfx",       S5_LANG_ZH, "自定义 "),
    TRANSLATION("sfx.fmt.loaded_over3s",    S5_LANG_EN, " slots (some >3s)"),
    TRANSLATION("sfx.fmt.loaded_over3s",    S5_LANG_ZH, " 槽(有超3s)"),
    TRANSLATION("sfx.fmt.loaded_pfx",       S5_LANG_EN, "Loaded "),
    TRANSLATION("sfx.fmt.loaded_pfx",       S5_LANG_ZH, "已加载 "),
    TRANSLATION("sfx.fmt.loaded_sfx",       S5_LANG_EN, " SFX"),
    TRANSLATION("sfx.fmt.loaded_sfx",       S5_LANG_ZH, " 个提示音"),
    TRANSLATION("sfx.fmt.muted_safe",       S5_LANG_EN, "Muted (Safe)"),
    TRANSLATION("sfx.fmt.muted_safe",       S5_LANG_ZH, "已静音(安全)"),
    TRANSLATION("sfx.fmt.slots_unit",       S5_LANG_EN, " slots "),
    TRANSLATION("sfx.fmt.slots_unit",       S5_LANG_ZH, "槽 "),
    TRANSLATION("sfx.fmt.stock_pfx",        S5_LANG_EN, "Stock "),
    TRANSLATION("sfx.fmt.stock_pfx",        S5_LANG_ZH, "原厂 "),
    TRANSLATION("sfx.item.auto_load",       S5_LANG_EN, "Auto-Load SD SFX"),
    TRANSLATION("sfx.item.auto_load",       S5_LANG_ZH, "开机加载卡提示音"),
    TRANSLATION("sfx.item.load_all",        S5_LANG_EN, "Load All SD SFX"),
    TRANSLATION("sfx.item.load_all",        S5_LANG_ZH, "加载全部SD提示音"),
    TRANSLATION("sfx.item.load_cur",        S5_LANG_EN, "Load Slot WAV"),
    TRANSLATION("sfx.item.load_cur",        S5_LANG_ZH, "加载当前槽WAV"),
    TRANSLATION("sfx.item.mute_af",         S5_LANG_EN, "Mute AF Beep"),
    TRANSLATION("sfx.item.mute_af",         S5_LANG_ZH, "对焦提示音静音"),
    TRANSLATION("sfx.item.pool",            S5_LANG_EN, "DRAM Pool"),
    TRANSLATION("sfx.item.pool",            S5_LANG_ZH, "动态内存池"),
    TRANSLATION("sfx.item.preview_cur",     S5_LANG_EN, "Preview Slot"),
    TRANSLATION("sfx.item.preview_cur",     S5_LANG_ZH, "试听当前槽位"),
    TRANSLATION("sfx.item.restore_all",     S5_LANG_EN, "Restore All Stock"),
    TRANSLATION("sfx.item.restore_all",     S5_LANG_ZH, "恢复全部原厂音"),
    TRANSLATION("sfx.item.restore_cur",     S5_LANG_EN, "Restore Slot Stock"),
    TRANSLATION("sfx.item.restore_cur",     S5_LANG_ZH, "恢复当前槽原厂"),
    TRANSLATION("sfx.item.select_slot",     S5_LANG_EN, "Select SFX Slot"),
    TRANSLATION("sfx.item.select_slot",     S5_LANG_ZH, "选择提示音槽位"),
    TRANSLATION("sfx.item.slot_status",     S5_LANG_EN, "Slot Status"),
    TRANSLATION("sfx.item.slot_status",     S5_LANG_ZH, "当前槽位状态"),
    TRANSLATION("sfx.slot.00",              S5_LANG_EN, "00 Self-Timer"),
    TRANSLATION("sfx.slot.00",              S5_LANG_ZH, "00 自拍音"),
    TRANSLATION("sfx.slot.01",              S5_LANG_EN, "01 AF Beep 1"),
    TRANSLATION("sfx.slot.01",              S5_LANG_ZH, "01 对焦音1"),
    TRANSLATION("sfx.slot.02",              S5_LANG_EN, "02 AF Beep 2"),
    TRANSLATION("sfx.slot.02",              S5_LANG_ZH, "02 对焦音2"),
    TRANSLATION("sfx.slot.03",              S5_LANG_EN, "03 AF Beep 3"),
    TRANSLATION("sfx.slot.03",              S5_LANG_ZH, "03 对焦音3"),
    TRANSLATION("sfx.slot.04",              S5_LANG_EN, "04 Warning"),
    TRANSLATION("sfx.slot.04",              S5_LANG_ZH, "04 警告音"),
    TRANSLATION("sfx.slot.05",              S5_LANG_EN, "05 Status Long"),
    TRANSLATION("sfx.slot.05",              S5_LANG_ZH, "05 状态长"),
    TRANSLATION("sfx.slot.06",              S5_LANG_EN, "06 Rec Beep"),
    TRANSLATION("sfx.slot.06",              S5_LANG_ZH, "06 录制音"),
    TRANSLATION("sfx.slot.07",              S5_LANG_EN, "07 Done Long"),
    TRANSLATION("sfx.slot.07",              S5_LANG_ZH, "07 长完成"),
    TRANSLATION("sfx.slot.08",              S5_LANG_EN, "08 Short Beep"),
    TRANSLATION("sfx.slot.08",              S5_LANG_ZH, "08 短单音"),
    TRANSLATION("sfx.slot.09",              S5_LANG_EN, "09 Long Beep"),
    TRANSLATION("sfx.slot.09",              S5_LANG_ZH, "09 长单音"),
    TRANSLATION("sfx.slot.10",              S5_LANG_EN, "10 Double End"),
    TRANSLATION("sfx.slot.10",              S5_LANG_ZH, "10 双音尾"),
    TRANSLATION("sfx.slot.11",              S5_LANG_EN, "11 E-Shut B1"),
    TRANSLATION("sfx.slot.11",              S5_LANG_ZH, "11 电快连1"),
    TRANSLATION("sfx.slot.12",              S5_LANG_EN, "12 E-Shut B2"),
    TRANSLATION("sfx.slot.12",              S5_LANG_ZH, "12 电快连2"),
    TRANSLATION("sfx.slot.13",              S5_LANG_EN, "13 E-Shut B3"),
    TRANSLATION("sfx.slot.13",              S5_LANG_ZH, "13 电快连3"),
    TRANSLATION("sfx.slot.14",              S5_LANG_EN, "14 Slow Open 1"),
    TRANSLATION("sfx.slot.14",              S5_LANG_ZH, "14 慢门开1"),
    TRANSLATION("sfx.slot.15",              S5_LANG_EN, "15 Slow Open 2"),
    TRANSLATION("sfx.slot.15",              S5_LANG_ZH, "15 慢门开2"),
    TRANSLATION("sfx.slot.16",              S5_LANG_EN, "16 Slow Open 3"),
    TRANSLATION("sfx.slot.16",              S5_LANG_ZH, "16 慢门开3"),
    TRANSLATION("sfx.slot.17",              S5_LANG_EN, "17 Slow Close 1"),
    TRANSLATION("sfx.slot.17",              S5_LANG_ZH, "17 慢门闭1"),
    TRANSLATION("sfx.slot.18",              S5_LANG_EN, "18 Slow Close 2"),
    TRANSLATION("sfx.slot.18",              S5_LANG_ZH, "18 慢门闭2"),
    TRANSLATION("sfx.slot.19",              S5_LANG_EN, "19 Slow Close 3"),
    TRANSLATION("sfx.slot.19",              S5_LANG_ZH, "19 慢门闭3"),
    TRANSLATION("sfx.slot.20",              S5_LANG_EN, "20 E-Shut S1"),
    TRANSLATION("sfx.slot.20",              S5_LANG_ZH, "20 电快单1"),
    TRANSLATION("sfx.slot.21",              S5_LANG_EN, "21 E-Shut S2"),
    TRANSLATION("sfx.slot.21",              S5_LANG_ZH, "21 电快单2"),
    TRANSLATION("sfx.slot.22",              S5_LANG_EN, "22 E-Shut S3"),
    TRANSLATION("sfx.slot.22",              S5_LANG_ZH, "22 电快单3"),
    TRANSLATION("sfx.slot.23",              S5_LANG_EN, "23 Click Beep"),
    TRANSLATION("sfx.slot.23",              S5_LANG_ZH, "23 极短音"),
    TRANSLATION("sfx.slot.24",              S5_LANG_EN, "24 Timer Beep"),
    TRANSLATION("sfx.slot.24",              S5_LANG_ZH, "24 定时音"),
    TRANSLATION("sfx.slot.25",              S5_LANG_EN, "25 Spare 25"),
    TRANSLATION("sfx.slot.25",              S5_LANG_ZH, "25 备用25"),
    TRANSLATION("sfx.slot.26",              S5_LANG_EN, "26 Spare 26"),
    TRANSLATION("sfx.slot.26",              S5_LANG_ZH, "26 备用26"),
    TRANSLATION("sfx.slot.27",              S5_LANG_EN, "27 Loop Alert"),
    TRANSLATION("sfx.slot.27",              S5_LANG_ZH, "27 循环警"),
    TRANSLATION("sfx.tab",                  S5_LANG_EN, "SFX"),
    TRANSLATION("sfx.tab",                  S5_LANG_ZH, "提示音"),
    TRANSLATION("sfx.tab.global",           S5_LANG_EN, "AF & Global"),
    TRANSLATION("sfx.tab.global",           S5_LANG_ZH, "对焦与全局"),
    TRANSLATION("sfx.tab.slots",            S5_LANG_EN, "28 Slots"),
    TRANSLATION("sfx.tab.slots",            S5_LANG_ZH, "28槽管理"),
    TRANSLATION("sfx.toast.en_no_wav",      S5_LANG_EN, "Enabled (no WAV on SD)"),
    TRANSLATION("sfx.toast.en_no_wav",      S5_LANG_ZH, "已开启(卡内未找到WAV)"),
    TRANSLATION("sfx.toast.loaded_saved",   S5_LANG_EN, "Custom SFX loaded & saved"),
    TRANSLATION("sfx.toast.loaded_saved",   S5_LANG_ZH, "已加载并保存自定义提示音"),
    TRANSLATION("sfx.toast.mute_oom",       S5_LANG_EN, "Mute buffer alloc failed (OOM)"),
    TRANSLATION("sfx.toast.mute_oom",       S5_LANG_ZH, "静音缓冲分配失败(内存不足)"),
    TRANSLATION("sfx.toast.no_wav_sd",      S5_LANG_EN, "No SFX WAV found on SD"),
    TRANSLATION("sfx.toast.no_wav_sd",      S5_LANG_ZH, "未找到卡内提示音文件"),
    TRANSLATION("sfx.toast.partial_over3s", S5_LANG_EN, "Partial load (WAV >3.0s)"),
    TRANSLATION("sfx.toast.partial_over3s", S5_LANG_ZH, "已加载部分(有WAV超3.0s)"),
    TRANSLATION("sfx.toast.pool_oom",       S5_LANG_EN, "Insufficient DRAM pool"),
    TRANSLATION("sfx.toast.pool_oom",       S5_LANG_ZH, "动态内存池空间不足"),
    TRANSLATION("sfx.toast.preview",        S5_LANG_EN, "Playing slot preview"),
    TRANSLATION("sfx.toast.preview",        S5_LANG_ZH, "已触发当前槽位试听"),
    TRANSLATION("sfx.toast.restored_all",   S5_LANG_EN, "All 28 slots restored to stock"),
    TRANSLATION("sfx.toast.restored_all",   S5_LANG_ZH, "已恢复全部28槽原厂提示音"),
    TRANSLATION("sfx.toast.slot_not_found", S5_LANG_EN, "Slot WAV file not found"),
    TRANSLATION("sfx.toast.slot_not_found", S5_LANG_ZH, "未找到对应WAV提示音文件"),
    TRANSLATION("sfx.toast.slot_restored",  S5_LANG_EN, "Slot restored to stock & saved"),
    TRANSLATION("sfx.toast.slot_restored",  S5_LANG_ZH, "当前槽位已恢复原厂并保存"),
    TRANSLATION("sfx.toast.slot_updated",   S5_LANG_EN, "Slot updated & saved"),
    TRANSLATION("sfx.toast.slot_updated",   S5_LANG_ZH, "当前槽位已更新并保存"),
    TRANSLATION("sfx.toast.wav_too_long",   S5_LANG_EN, "WAV too long (max 3.0s/slot)"),
    TRANSLATION("sfx.toast.wav_too_long",   S5_LANG_ZH, "WAV超时(单槽最长3.0s)"),
    TRANSLATION("sfx.toast.wav_unsup",      S5_LANG_EN, "Unsupported WAV (16-bit PCM only)"),
    TRANSLATION("sfx.toast.wav_unsup",      S5_LANG_ZH, "WAV格式不支持(仅16位PCM)"),
};

typedef struct {
    uint32_t id;
    uint32_t addr;         /* +0x04: Bank A primary PCM */
    uint32_t addr2;        /* +0x08: Bank A secondary PCM (bank_mode == 1) */
    uint32_t bank_b_addr;  /* +0x0C: Bank B primary PCM (variant == 3 -> 2*size bytes!) */
    uint32_t bank_b_addr2; /* +0x10: Bank B secondary PCM (variant == 3 && bank_mode == 1) */
    uint32_t size;         /* +0x14: Base PCM length (Bank A: 1*size; Bank B variant 3: 2*size) */
    uint32_t cfg_ptr;      /* +0x18: Per-slot gain/envelope halfword in 0x0631ACB0/AEE0 */
    uint32_t flags;        /* +0x1C */
} S5SoundEntry;

typedef struct {
    uint16_t channels;
    uint16_t bits;
    uint32_t sample_rate;
    uint32_t data_bytes;
} WavInfo;

typedef struct {
    uint32_t fd;
    uint32_t pos;
    uint32_t len;
    uint8_t  eof;
} WavReader;

typedef void     (*audio_play_fn)(uint32_t id, uint32_t vol);
typedef int32_t  (*audio_cancel_fn)(void);
typedef void     (*power_off_fn)(void);
typedef uint32_t (*fs_parse_fn)(const char *path, uint32_t *out_drv, const char **out_rel, uint16_t *out_flag);
typedef uint32_t (*fs_open_fn)(uint32_t drv, uint32_t *out_fd, const char *rel, uint32_t mode);
typedef uint32_t (*fs_read_fn)(uint32_t fd, void *buf, uint32_t flags, uint32_t len, uint32_t z, uint32_t *out_stat);
typedef uint32_t (*fs_close_fn)(uint32_t fd, uint32_t flags);

/* ============================================================================
 * Compact Relocatable State (~5.5 KiB .bss total — Zero-libc)
 * ============================================================================ */
static const S5CoreApi *s_api = 0;
static S5KvHandle       s_kv  = S5_KV_INVALID_HANDLE;

/* Single 4 KiB 64B-aligned (Cortex-A7 L1 D-Cache line) DMA streaming chunk buffer */
static uint8_t          s_io_chunk[SFX_IO_CHUNK_BYTES] __attribute__((aligned(64)));

/* Stock snapshot & Core-managed DRAM heap allocations */
static S5SoundEntry     s_stock_tbl[SFX_SLOT_COUNT];
static uint8_t          s_stock_saved = 0u;
static uint8_t         *s_silence_buf = 0;
static uint8_t         *s_slot_pcm_ptr[SFX_SLOT_COUNT];
static uint32_t         s_slot_pcm_size[SFX_SLOT_COUNT];
static uint32_t         s_slot_pcm_alloc[SFX_SLOT_COUNT];
static uint8_t          s_slot_has_custom[SFX_SLOT_COUNT];

/* User-configurable state (persisted via S5_UI_FLAG_PERSIST + KV) */
static int32_t          s_mute_focus = 0;
static int32_t          s_auto_load  = 0;
static int32_t          s_sel_order  = 0;
static uint32_t         s_slot_mask  = 0u; /* Bitmask of custom-enabled slots (0..27) persisted in KV */
static uint32_t         s_dma_busy_until_ms = 0u;
static uint8_t          s_dma_active        = 0u;

static uint32_t sfx_now_ms(void) {
    return *(const volatile uint32_t *)(uintptr_t)0x08AB6394u;
}

static void sfx_note_dma_play(uint32_t byte_len) {
    /* 48 kHz * 16-bit mono = 96 bytes/ms; add 120 ms hardware DMA & timer margin */
    uint32_t dur_ms = (byte_len / 96u) + 120u;
    if (dur_ms > 3200u) dur_ms = 3200u;
    s_dma_busy_until_ms = sfx_now_ms() + dur_ms;
    s_dma_active = 1u;
}

/* Actively cancel ANY in-flight audio playback (preview or stock-triggered) via 0x064783DA
 * and wait a short bounded hardware DMA settle window before freeing PCM buffers. */
static void sfx_wait_dma_idle(uint32_t min_settle_ms) {
    if (!s_api || !s_api->yield_ms) return;
    audio_cancel_fn cancel = (audio_cancel_fn)(uintptr_t)(VA_AUDIO_POST_CANCEL | 1u);
    (void)cancel();
    uint32_t wait_ms = min_settle_ms;
    if (s_dma_active) {
        int32_t rem = (int32_t)(s_dma_busy_until_ms - sfx_now_ms());
        if (rem > 0 && wait_ms < 120u)
            wait_ms = 120u;
    }
    if (wait_ms < 80u) wait_ms = 80u;
    uint32_t steps = (wait_ms + 9u) / 10u;
    if (steps > 40u) steps = 40u;
    for (uint32_t i = 0u; i < steps; ++i)
        s_api->yield_ms(10u);
    s_dma_active = 0u;
}

static const uint8_t SLOT_ORDER[SFX_SLOT_COUNT] = {
    1u, 2u, 3u, 20u, 21u, 22u, 11u, 12u, 13u, 0u,
    14u, 15u, 16u, 17u, 18u, 19u, 24u, 8u, 10u, 9u,
    4u, 5u, 6u, 7u, 23u, 25u, 26u, 27u,
};

static const char *const SLOT_ENUM_LABELS[SFX_SLOT_COUNT] = {
    "sfx.slot.01", "sfx.slot.02", "sfx.slot.03",
    "sfx.slot.20", "sfx.slot.21", "sfx.slot.22",
    "sfx.slot.11", "sfx.slot.12", "sfx.slot.13",
    "sfx.slot.00",
    "sfx.slot.14", "sfx.slot.15", "sfx.slot.16",
    "sfx.slot.17", "sfx.slot.18", "sfx.slot.19",
    "sfx.slot.24", "sfx.slot.08", "sfx.slot.10", "sfx.slot.09",
    "sfx.slot.04", "sfx.slot.05", "sfx.slot.06", "sfx.slot.07",
    "sfx.slot.23", "sfx.slot.25", "sfx.slot.26", "sfx.slot.27",
};

/* ============================================================================
 * Pure-Integer Helpers (Zero-libgcc, Unaligned-Safe)
 * ============================================================================ */

static uint16_t rd_u16le(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t rd_u32le(const uint8_t *p) {
    return (uint32_t)p[0]
         | ((uint32_t)p[1] << 8)
         | ((uint32_t)p[2] << 16)
         | ((uint32_t)p[3] << 24);
}

static void mem_zero(void *dst, uint32_t n) {
    uint8_t *p = (uint8_t *)dst;
    while (n >= 4u && (((uintptr_t)p & 3u) == 0u)) {
        *(uint32_t *)p = 0u;
        p += 4u;
        n -= 4u;
    }
    while (n--) *p++ = 0u;
}

static void str_append(char *dst, uint32_t *pos, uint32_t cap, const char *s) {
    while (*s && *pos + 1u < cap) dst[(*pos)++] = *s++;
    if (*pos < cap) dst[*pos] = '\0';
}

static void str_append_u32(char *dst, uint32_t *pos, uint32_t cap, uint32_t v) {
    char tmp[12];
    uint32_t n = 0u;
    if (v == 0u) {
        if (*pos + 1u < cap) dst[(*pos)++] = '0';
        if (*pos < cap) dst[*pos] = '\0';
        return;
    }
    while (v > 0u && n < sizeof(tmp)) {
        tmp[n++] = (char)('0' + (v % 10u));
        v /= 10u;
    }
    while (n > 0u && *pos + 1u < cap)
        dst[(*pos)++] = tmp[--n];
    if (*pos < cap) dst[*pos] = '\0';
}

/* Pure bitwise (a * b) / d without __aeabi_uldivmod */
static uint32_t mul_div_u32(uint32_t a, uint32_t b, uint32_t d) {
    if (d == 0u) return 0u;
    uint64_t num = (uint64_t)a * (uint64_t)b;
    uint32_t q = 0u;
    uint64_t rem = 0u;
    for (int i = 63; i >= 0; --i) {
        rem = (rem << 1) | ((num >> (uint32_t)i) & 1u);
        if (rem >= (uint64_t)d) {
            rem -= (uint64_t)d;
            if (i < 32) q |= (1u << (uint32_t)i);
        }
    }
    return q;
}

static uint32_t selected_slot_id(void) {
    int32_t idx = s_sel_order;
    if (idx < 0 || idx >= (int32_t)SFX_SLOT_COUNT) idx = 0;
    return (uint32_t)SLOT_ORDER[idx];
}

static int is_focus_beep_slot(uint32_t slot) {
    return (slot >= 1u && slot <= 3u);
}

/* ============================================================================
 * Sound Table Access, DMA-Safe Mute & Core-Managed DRAM Heap Allocator
 * ============================================================================ */

static int sfx_has_heap(void) {
    return (s_api &&
            s_api->struct_size >= (uint32_t)(offsetof(S5CoreApi, heap_get_stats) + sizeof(s_api->heap_get_stats)) &&
            s_api->heap_alloc && s_api->heap_free && s_api->heap_get_stats) ? 1 : 0;
}

static void sfx_clean_entry(uint32_t slot) {
    if (s_api && slot < SFX_SLOT_COUNT) {
        s_api->dcache_clean(VA_SOUND_TABLE + slot * (uint32_t)sizeof(S5SoundEntry),
                            (uint32_t)sizeof(S5SoundEntry));
    }
}

static int sfx_ensure_silence_buf(void) {
    if (s_silence_buf) return 1;
    if (!sfx_has_heap()) return 0;
    uint8_t *buf = (uint8_t *)s_api->heap_alloc(SFX_SILENCE_BYTES, SFX_DMA_ALIGN);
    if (!buf) return 0;
    mem_zero(buf, SFX_SILENCE_BYTES);
    s_api->dcache_clean((uint32_t)(uintptr_t)buf, SFX_SILENCE_BYTES);
    s_silence_buf = buf;
    return 1;
}

static void sfx_snapshot_stock(void) {
    if (s_stock_saved) return;
    const volatile S5SoundEntry *tbl = (const volatile S5SoundEntry *)(uintptr_t)VA_SOUND_TABLE;
    for (uint32_t i = 0u; i < SFX_SLOT_COUNT; ++i) {
        s_stock_tbl[i].id           = tbl[i].id;
        s_stock_tbl[i].addr         = tbl[i].addr;
        s_stock_tbl[i].addr2        = tbl[i].addr2;
        s_stock_tbl[i].bank_b_addr  = tbl[i].bank_b_addr;
        s_stock_tbl[i].bank_b_addr2 = tbl[i].bank_b_addr2;
        s_stock_tbl[i].size         = tbl[i].size;
        s_stock_tbl[i].cfg_ptr      = tbl[i].cfg_ptr;
        s_stock_tbl[i].flags        = tbl[i].flags;
    }
    s_stock_saved = 1u;
}

static void sfx_pool_free_slot(uint32_t slot) {
    if (slot >= SFX_SLOT_COUNT) return;
    uint8_t *old_ptr = s_slot_pcm_ptr[slot];
    s_slot_has_custom[slot] = 0u;
    s_slot_pcm_ptr[slot]    = 0;
    s_slot_pcm_size[slot]   = 0u;
    s_slot_pcm_alloc[slot]  = 0u;
    if (old_ptr && sfx_has_heap())
        s_api->heap_free(old_ptr);
}

static uint32_t sfx_used_bytes(void) {
    uint32_t sum = s_silence_buf ? SFX_SILENCE_BYTES : 0u;
    for (uint32_t i = 0u; i < SFX_SLOT_COUNT; ++i)
        sum += s_slot_pcm_alloc[i];
    return sum;
}

static uint32_t sfx_custom_count(void) {
    uint32_t n = 0u;
    for (uint32_t i = 0u; i < SFX_SLOT_COUNT; ++i) {
        if (s_slot_has_custom[i]) n++;
    }
    return n;
}

/* Apply effective (custom / muted / stock) pointer & size for one slot */
static void sfx_sync_slot_hw(uint32_t slot) {
    if (!s_stock_saved || slot >= SFX_SLOT_COUNT) return;
    volatile S5SoundEntry *tbl = (volatile S5SoundEntry *)(uintptr_t)VA_SOUND_TABLE;

    if (s_mute_focus && is_focus_beep_slot(slot)) {
        if (!sfx_ensure_silence_buf()) return;
        uint32_t sil_va  = (uint32_t)(uintptr_t)s_silence_buf;
        uint32_t keep_sz = s_stock_tbl[slot].size;
        if (keep_sz == 0u || keep_sz > (SFX_SILENCE_BYTES - SFX_TAIL_BYTES))
            keep_sz = 0x3880u;
        tbl[slot].addr  = sil_va;
        tbl[slot].addr2 = (s_stock_tbl[slot].addr2 != 0u) ? sil_va : 0u;
        /* Mute Bank B (+0x0C/+0x10) too when 2*keep_sz + tail fits in 32 KiB silence buf
         * (0x06479E5E multiplies size by 2 for variant==3 -> 2*0x3880 + 2048 = 30,976 <= 32,768). */
        if (keep_sz <= (SFX_SILENCE_BYTES - SFX_TAIL_BYTES) / 2u) {
            tbl[slot].bank_b_addr  = (s_stock_tbl[slot].bank_b_addr  != 0u) ? sil_va : 0u;
            tbl[slot].bank_b_addr2 = (s_stock_tbl[slot].bank_b_addr2 != 0u) ? sil_va : 0u;
        } else {
            tbl[slot].bank_b_addr  = s_stock_tbl[slot].bank_b_addr;
            tbl[slot].bank_b_addr2 = s_stock_tbl[slot].bank_b_addr2;
        }
        tbl[slot].size  = keep_sz;
    } else if (s_slot_has_custom[slot] && s_slot_pcm_ptr[slot] != 0 && s_slot_pcm_size[slot] > 0u) {
        /* 0x064C034A SP804 Timer #3 counts 1 x entry.size (page_size) for Bank A;
         * keep Bank B (+0x0C/+0x10) on stock ROM because variant==3 reads 2 x entry.size! */
        uint32_t pcm_va  = (uint32_t)(uintptr_t)s_slot_pcm_ptr[slot];
        uint32_t hw_size = (s_slot_pcm_size[slot] + 127u) & ~127u;
        tbl[slot].addr         = pcm_va;
        tbl[slot].addr2        = (s_stock_tbl[slot].addr2 != 0u) ? pcm_va : 0u;
        tbl[slot].bank_b_addr  = s_stock_tbl[slot].bank_b_addr;
        tbl[slot].bank_b_addr2 = s_stock_tbl[slot].bank_b_addr2;
        tbl[slot].size         = hw_size;
    } else {
        tbl[slot].addr         = s_stock_tbl[slot].addr;
        tbl[slot].addr2        = s_stock_tbl[slot].addr2;
        tbl[slot].bank_b_addr  = s_stock_tbl[slot].bank_b_addr;
        tbl[slot].bank_b_addr2 = s_stock_tbl[slot].bank_b_addr2;
        tbl[slot].size         = s_stock_tbl[slot].size;
    }
    sfx_clean_entry(slot);
}

static int sfx_has_core_fs(void) {
    return (s_api &&
            s_api->struct_size >= (uint32_t)(offsetof(S5CoreApi, file_close) + sizeof(s_api->file_close)) &&
            s_api->file_open && s_api->file_read && s_api->file_close) ? 1 : 0;
}

static void sfx_restore_all_stock_ram(int free_heap) {
    if (!s_stock_saved) return;
    volatile S5SoundEntry *tbl = (volatile S5SoundEntry *)(uintptr_t)VA_SOUND_TABLE;
    /* 1. Restore hardware sound descriptor table FIRST so DMA never reads freed memory */
    for (uint32_t i = 0u; i < SFX_SLOT_COUNT; ++i) {
        tbl[i].addr         = s_stock_tbl[i].addr;
        tbl[i].addr2        = s_stock_tbl[i].addr2;
        tbl[i].bank_b_addr  = s_stock_tbl[i].bank_b_addr;
        tbl[i].bank_b_addr2 = s_stock_tbl[i].bank_b_addr2;
        tbl[i].size         = s_stock_tbl[i].size;
    }
    if (s_api) {
        s_api->dcache_clean(VA_SOUND_TABLE, SFX_SLOT_COUNT * (uint32_t)sizeof(S5SoundEntry));
    }
    /* 2. Optionally return custom PCM + silence buffers to Core's managed DRAM heap */
    if (free_heap) {
        int any_alloc = (s_silence_buf != 0);
        for (uint32_t i = 0u; i < SFX_SLOT_COUNT && !any_alloc; ++i) {
            if (s_slot_pcm_ptr[i]) any_alloc = 1;
        }
        if (any_alloc)
            sfx_wait_dma_idle(120u);
        for (uint32_t i = 0u; i < SFX_SLOT_COUNT; ++i)
            sfx_pool_free_slot(i);
        if (s_silence_buf && sfx_has_heap()) {
            s_api->heap_free(s_silence_buf);
            s_silence_buf = 0;
        }
    }
}

/* ============================================================================
 * 4 KiB Streaming RIFF/WAVE Loader & 16.16 Resampler (Native 48,000 Hz Mono)
 * ============================================================================ */

static int wr_refill(WavReader *r) {
    if (r->eof) return 0;
    if (sfx_has_core_fs()) {
        uint32_t got = s_api->file_read(r->fd, s_io_chunk, SFX_IO_CHUNK_BYTES);
        if (got == 0u) {
            r->pos = 0u;
            r->len = 0u;
            r->eof = 1u;
            return 0;
        }
        r->pos = 0u;
        r->len = got;
        return 1;
    }
    fs_read_fn f_read = (fs_read_fn)(uintptr_t)(VA_FS_READ | 1u);
    if (s_api) s_api->dcache_clean_inv((uint32_t)(uintptr_t)s_io_chunk, SFX_IO_CHUNK_BYTES);
    uint32_t stat[2] = { 0u, 0u };
    if (f_read(r->fd, s_io_chunk, 0u, SFX_IO_CHUNK_BYTES, 0u, stat) != 0u || stat[1] == 0u) {
        r->pos = 0u;
        r->len = 0u;
        r->eof = 1u;
        return 0;
    }
    if (s_api) s_api->dcache_clean_inv((uint32_t)(uintptr_t)s_io_chunk, stat[1]);
    r->pos = 0u;
    r->len = stat[1];
    return 1;
}

static int wr_read_exact(WavReader *r, uint8_t *dst, uint32_t n) {
    uint32_t got = 0u;
    while (got < n) {
        if (r->pos >= r->len) {
            if (!wr_refill(r)) return 0;
        }
        uint32_t avail = r->len - r->pos;
        uint32_t take  = (n - got < avail) ? (n - got) : avail;
        for (uint32_t i = 0u; i < take; ++i)
            dst[got + i] = s_io_chunk[r->pos + i];
        r->pos += take;
        got    += take;
    }
    return 1;
}

static int wr_skip(WavReader *r, uint32_t n) {
    while (n > 0u) {
        if (r->pos >= r->len) {
            if (!wr_refill(r)) return 0;
        }
        uint32_t avail = r->len - r->pos;
        uint32_t take  = (n < avail) ? n : avail;
        r->pos += take;
        n      -= take;
    }
    return 1;
}

static int wr_read_mono_frame(WavReader *r, uint16_t ch, int16_t *out_sample) {
    uint8_t raw[4];
    uint32_t fb = (uint32_t)ch * 2u;
    if (!wr_read_exact(r, raw, fb)) return 0;
    if (ch == 1u) {
        *out_sample = (int16_t)rd_u16le(raw);
    } else {
        int32_t l = (int16_t)rd_u16le(raw + 0u);
        int32_t rr = (int16_t)rd_u16le(raw + 2u);
        *out_sample = (int16_t)((l + rr) >> 1);
    }
    return 1;
}

static void sfx_close_fd(uint32_t fd) {
    if (sfx_has_core_fs()) {
        s_api->file_close(fd);
    } else {
        fs_close_fn f_close = (fs_close_fn)(uintptr_t)(VA_FS_CLOSE | 1u);
        (void)f_close(fd, 0u);
    }
}

static int sfx_stream_wav_path(uint32_t slot, const char *path) {
    sfx_snapshot_stock();
    if (slot >= SFX_SLOT_COUNT || !path) return -1;

    uint32_t fd = 0u;
    if (sfx_has_core_fs()) {
        if (s_api->file_open(path, S5_FOPEN_READ, &fd) != 0)
            return -10; /* File not found */
    } else {
        fs_parse_fn f_parse = (fs_parse_fn)(uintptr_t)(VA_FS_PARSE_PATH | 1u);
        fs_open_fn  f_open  = (fs_open_fn)(uintptr_t)(VA_FS_OPEN | 1u);
        uint32_t drv = 0u;
        const char *rel = 0;
        uint16_t flag = 0u;
        if (f_parse(path, &drv, &rel, &flag) != 0u ||
            f_open(drv, &fd, rel, FS_MODE_READ) != 0u) {
            return -10; /* File not found */
        }
    }

    WavReader wr;
    wr.fd  = fd;
    wr.pos = 0u;
    wr.len = 0u;
    wr.eof = 0u;

    uint8_t hdr12[12];
    if (!wr_read_exact(&wr, hdr12, 12u) ||
        rd_u32le(hdr12 + 0u) != 0x46464952u || /* "RIFF" */
        rd_u32le(hdr12 + 8u) != 0x45564157u) { /* "WAVE" */
        sfx_close_fd(fd);
        return -2;
    }

    WavInfo wi;
    mem_zero(&wi, (uint32_t)sizeof(wi));
    int got_fmt = 0, got_data = 0;

    for (uint32_t iter = 0u; iter < 32u; ++iter) {
        uint8_t chdr[8];
        if (!wr_read_exact(&wr, chdr, 8u)) break;
        uint32_t cid = rd_u32le(chdr + 0u);
        uint32_t csz = rd_u32le(chdr + 4u);
        if (cid == 0x20746D66u) { /* "fmt " */
            if (csz < 16u || csz > 0x7FFFFFFEu) { sfx_close_fd(fd); return -3; }
            uint8_t fmt16[16];
            if (!wr_read_exact(&wr, fmt16, 16u)) { sfx_close_fd(fd); return -3; }
            uint16_t afmt   = rd_u16le(fmt16 + 0u);
            wi.channels     = rd_u16le(fmt16 + 2u);
            wi.sample_rate  = rd_u32le(fmt16 + 4u);
            wi.bits         = rd_u16le(fmt16 + 14u);
            if (afmt != 1u || wi.bits != 16u ||
                (wi.channels != 1u && wi.channels != 2u) ||
                wi.sample_rate < 8000u || wi.sample_rate > 96000u) {
                sfx_close_fd(fd);
                return -3;
            }
            got_fmt = 1;
            uint32_t rem = ((csz + 1u) & ~1u) - 16u;
            if (rem > 0u && !wr_skip(&wr, rem)) { sfx_close_fd(fd); return -3; }
        } else if (cid == 0x61746164u) { /* "data" */
            wi.data_bytes = csz;
            got_data = 1;
            break;
        } else {
            if (csz > 0x7FFFFFFEu) break;
            uint32_t skip = (csz + 1u) & ~1u;
            if (skip > 0u && !wr_skip(&wr, skip)) break;
        }
    }

    if (!got_fmt || !got_data || wi.data_bytes < 2u) {
        sfx_close_fd(fd);
        return -2;
    }

    uint32_t frame_bytes = (uint32_t)wi.channels * 2u;
    uint32_t in_frames   = wi.data_bytes / frame_bytes;
    if (in_frames == 0u) {
        sfx_close_fd(fd);
        return -4;
    }

    uint32_t out_samples = mul_div_u32(in_frames, SFX_TARGET_RATE, wi.sample_rate);
    if (out_samples == 0u) out_samples = 1u;
    if (out_samples > SFX_MAX_SLOT_SAMPLES) {
        sfx_close_fd(fd);
        return -6; /* Exceeds 3.0s per-slot limit */
    }

    if (!sfx_has_heap()) {
        sfx_close_fd(fd);
        return -5;
    }

    uint32_t pcm_bytes   = out_samples * 2u;
    uint32_t need_bytes  = pcm_bytes + SFX_TAIL_BYTES;
    uint32_t alloc_bytes = (need_bytes + 127u) & ~127u;
    uint8_t *old_ptr     = s_slot_pcm_ptr[slot];

    /* Allocate new buffer BEFORE freeing old_ptr so hardware DMA table never dangles.
     * If tight on space and this slot already holds a buffer, restore stock, drain DMA, and retry. */
    uint8_t *dst_raw = (uint8_t *)s_api->heap_alloc(alloc_bytes, SFX_DMA_ALIGN);
    if (!dst_raw && old_ptr) {
        s_slot_has_custom[slot] = 0u;
        s_slot_mask &= ~(1u << slot);
        sfx_sync_slot_hw(slot);
        sfx_wait_dma_idle(120u);
        sfx_pool_free_slot(slot);
        old_ptr = 0;
        dst_raw = (uint8_t *)s_api->heap_alloc(alloc_bytes, SFX_DMA_ALIGN);
    }
    if (!dst_raw) {
        sfx_close_fd(fd);
        return -5; /* Insufficient managed DRAM heap */
    }

    int16_t *dst = (int16_t *)(void *)dst_raw;
    uint32_t actual_out = 0u;
    uint32_t read_frames = 0u;

    if (wi.sample_rate == SFX_TARGET_RATE) {
        for (uint32_t i = 0u; i < out_samples; ++i) {
            int16_t smp = 0;
            if (!wr_read_mono_frame(&wr, wi.channels, &smp)) break;
            dst[actual_out++] = smp;
        }
        read_frames = actual_out;
    } else {
        uint32_t step_fp = mul_div_u32(wi.sample_rate, 65536u, SFX_TARGET_RATE);
        uint64_t pos_fp  = 0u; /* A valid clip can exceed 65,535 input frames. */
        int16_t s0 = 0, s1 = 0;
        uint32_t cur_idx = 0u;

        if (wr_read_mono_frame(&wr, wi.channels, &s0)) {
            read_frames = 1u;
            if (in_frames > 1u && wr_read_mono_frame(&wr, wi.channels, &s1)) {
                read_frames = 2u;
            } else {
                s1 = s0;
            }
            for (uint32_t i = 0u; i < out_samples && !wr.eof; ++i) {
                uint32_t f0   = (uint32_t)(pos_fp >> 16);
                uint32_t frac = (uint32_t)pos_fp & 0xFFFFu;
                while (cur_idx < f0) {
                    s0 = s1;
                    cur_idx++;
                    if (read_frames < in_frames && wr_read_mono_frame(&wr, wi.channels, &s1)) {
                        read_frames++;
                    } else {
                        s1 = s0;
                    }
                }
                int32_t interp = (int32_t)(((int64_t)(s1 - s0) * frac) >> 16);
                dst[actual_out++] = (int16_t)(s0 + interp);
                pos_fp += step_fp;
            }
        }
    }
    /* Downsampling can leave trailing input frames unread. Verify the rest of the data chunk. */
    int data_complete = actual_out == out_samples && !wr.eof &&
                        wr_skip(&wr, wi.data_bytes - read_frames * frame_bytes);
    sfx_close_fd(fd);

    if (!data_complete) {
        s_api->heap_free(dst_raw);
        return -4;
    }
    uint32_t final_pcm_bytes = actual_out * 2u;

    /* Mandatory 2,048-byte zero silent tail to prevent DMA overrun crackle */
    mem_zero(dst_raw + final_pcm_bytes, SFX_TAIL_BYTES);
    uint32_t clean_span = (final_pcm_bytes + SFX_TAIL_BYTES + 127u) & ~127u;
    if (clean_span > alloc_bytes) clean_span = alloc_bytes;
    s_api->dcache_clean((uint32_t)(uintptr_t)dst_raw, clean_span);

    /* Atomically swap hardware table to new buffer, wait for DMA settle, THEN free previous buffer */
    s_slot_pcm_ptr[slot]    = dst_raw;
    s_slot_pcm_size[slot]   = final_pcm_bytes;
    s_slot_pcm_alloc[slot]  = alloc_bytes;
    s_slot_has_custom[slot] = 1u;
    sfx_sync_slot_hw(slot);
    if (old_ptr) {
        sfx_wait_dma_idle(120u);
        s_api->heap_free(old_ptr);
    }
    return 0;
}

/* Build strict FAT32 8.3 path: "<drv>:\SFX\<XX>.WAV" or "<drv>:\SFX\DEF.WAV" */
static int sfx_load_slot_sd(uint32_t slot, int allow_def_fallback) {
    if (!s_api || slot >= SFX_SLOT_COUNT) return -1;
    char path[20];
    int last_err = -10;

    for (uint32_t d = 0u; d < 2u; ++d) {
        path[0]  = (d == 0u) ? 'A' : 'B';
        path[1]  = ':';  path[2]  = '\\'; path[3]  = 'S';
        path[4]  = 'F';  path[5]  = 'X';  path[6]  = '\\';
        path[7]  = (char)('0' + (slot / 10u));
        path[8]  = (char)('0' + (slot % 10u));
        path[9]  = '.';  path[10] = 'W';  path[11] = 'A';
        path[12] = 'V';  path[13] = '\0';
        int rc = sfx_stream_wav_path(slot, path);
        if (rc == 0) return 0;
        if (rc != -10) last_err = rc;
    }

    if (allow_def_fallback && last_err == -10) {
        for (uint32_t d = 0u; d < 2u; ++d) {
            path[0]  = (d == 0u) ? 'A' : 'B';
            path[1]  = ':';  path[2]  = '\\'; path[3]  = 'S';
            path[4]  = 'F';  path[5]  = 'X';  path[6]  = '\\';
            path[7]  = 'D';  path[8]  = 'E';  path[9]  = 'F';
            path[10] = '.';  path[11] = 'W';  path[12] = 'A';
            path[13] = 'V';  path[14] = '\0';
            int rc = sfx_stream_wav_path(slot, path);
            if (rc == 0) return 0;
            if (rc != -10) last_err = rc;
        }
    }
    return last_err;
}

static uint32_t sfx_load_all_sd_ex(uint32_t *out_too_large, int skip_loaded) {
    uint32_t loaded = 0u;
    uint32_t too_large = 0u;
    for (uint32_t i = 0u; i < SFX_SLOT_COUNT; ++i) {
        if (skip_loaded && s_slot_has_custom[i]) {
            s_slot_mask |= (1u << i);
            loaded++;
            continue;
        }
        int rc = sfx_load_slot_sd(i, 0);
        if (rc == 0) {
            s_slot_mask |= (1u << i);
            loaded++;
        } else if (rc == -6) {
            too_large++;
        }
    }
    if (out_too_large) *out_too_large = too_large;
    return loaded;
}

static uint32_t sfx_load_all_sd(uint32_t *out_too_large) {
    return sfx_load_all_sd_ex(out_too_large, 0);
}

static void sfx_persist_now(int flush_if_open) {
    if (!s_api) return;
    if (s_kv != S5_KV_INVALID_HANDLE) {
        (void)s_api->kv_set_u32(s_kv, "slots", s_slot_mask);
        (void)s_api->kv_set_i32(s_kv, "_ui.1", s_mute_focus);
        (void)s_api->kv_set_i32(s_kv, "_ui.2", s_auto_load);
    }
    if (flush_if_open && s_api->ui_is_open()) {
        s_api->ui_mark_cfg_dirty();
        (void)s_api->kv_flush();
    }
}

/* ============================================================================
 * Lifecycle Hooks (Warm-Reboot dram_sleep + DevLink Hot-Unload via Core ABI v3 on_deinit)
 * ============================================================================ */

/* ============================================================================
 * Declarative UI Callbacks
 * ============================================================================ */

static int32_t sfx_get_i32(void *ctx) {
    return *(int32_t *)ctx;
}

static void sfx_set_mute_focus(void *ctx, int32_t v) {
    int32_t nv = v ? 1 : 0;
    if (nv == *(int32_t *)ctx && (!nv || s_silence_buf != 0) &&
        s_api && s_api->ui_is_open && !s_api->ui_is_open()) {
        return;
    }
    if (nv && !sfx_ensure_silence_buf()) {
        *(int32_t *)ctx = 0;
        if (s_api) {
            s_api->ui_invalidate();
            s_api->ui_toast("sfx.toast.mute_oom", 1800u);
        }
        return;
    }
    *(int32_t *)ctx = nv;
    for (uint32_t id = 1u; id <= 3u; ++id)
        sfx_sync_slot_hw(id);
    if (!s_mute_focus && s_silence_buf && sfx_has_heap()) {
        sfx_wait_dma_idle(120u);
        s_api->heap_free(s_silence_buf);
        s_silence_buf = 0;
    }
    sfx_persist_now(1);
    if (s_api) s_api->ui_invalidate();
}

static void sfx_set_auto_load(void *ctx, int32_t v) {
    int32_t nv = v ? 1 : 0;
    int32_t prev = *(int32_t *)ctx;
    *(int32_t *)ctx = nv;
    uint32_t loaded = 0u, too_large = 0u;
    if (nv && !prev)
        loaded = sfx_load_all_sd(&too_large);
    sfx_persist_now(1);
    if (s_api) {
        s_api->ui_invalidate();
        if (nv && !prev) {
            if (loaded > 0u) {
                char msg[40]; uint32_t p = 0u; msg[0] = '\0';
                str_append(msg, &p, sizeof(msg), S5_API_TR(s_api, "sfx.fmt.loaded_pfx"));
                str_append_u32(msg, &p, sizeof(msg), loaded);
                str_append(msg, &p, sizeof(msg), too_large
                    ? S5_API_TR(s_api, "sfx.fmt.loaded_over3s")
                    : S5_API_TR(s_api, "sfx.fmt.loaded_sfx"));
                s_api->ui_toast(msg, 1600u);
            } else if (too_large > 0u) {
                s_api->ui_toast("sfx.toast.wav_too_long", 1800u);
            } else {
                s_api->ui_toast("sfx.toast.en_no_wav", 1600u);
            }
        }
    }
}

static void sfx_set_sel_slot(void *ctx, int32_t v) {
    if (v < 0) v = 0;
    if (v >= (int32_t)SFX_SLOT_COUNT) v = (int32_t)(SFX_SLOT_COUNT - 1u);
    *(int32_t *)ctx = v;
    if (s_api) s_api->ui_invalidate();
}

static void sfx_fmt_pool_status(void *ctx, char *buf, uint32_t max_len) {
    (void)ctx;
    uint32_t pos = 0u;
    if (max_len < 8u) return;
    buf[0] = '\0';
    str_append_u32(buf, &pos, max_len, sfx_custom_count());
    str_append(buf, &pos, max_len, S5_API_TR(s_api, "sfx.fmt.slots_unit"));
    str_append_u32(buf, &pos, max_len, (sfx_used_bytes() + 1023u) / 1024u);
    str_append(buf, &pos, max_len, "K");
    if (sfx_has_heap()) {
        S5HeapStats st;
        s_api->heap_get_stats(&st);
        if (st.pool_size > 0u) {
            str_append(buf, &pos, max_len, st.backend == S5_HEAP_BACKEND_OFFICIAL ? " D" : " C");
            str_append_u32(buf, &pos, max_len, st.pool_size / (1024u * 1024u));
            str_append(buf, &pos, max_len, "M");
        }
    }
}

static void sfx_fmt_slot_state(void *ctx, char *buf, uint32_t max_len) {
    (void)ctx;
    uint32_t pos = 0u;
    uint32_t slot = selected_slot_id();
    if (max_len < 8u) return;
    buf[0] = '\0';
    if (s_mute_focus && is_focus_beep_slot(slot)) {
        str_append(buf, &pos, max_len, S5_API_TR(s_api, "sfx.fmt.muted_safe"));
    } else if (s_slot_has_custom[slot]) {
        str_append(buf, &pos, max_len, S5_API_TR(s_api, "sfx.fmt.custom_pfx"));
        str_append_u32(buf, &pos, max_len, (s_slot_pcm_size[slot] + 1023u) / 1024u);
        str_append(buf, &pos, max_len, "KB");
    } else {
        str_append(buf, &pos, max_len, S5_API_TR(s_api, "sfx.fmt.stock_pfx"));
        str_append_u32(buf, &pos, max_len, (s_stock_tbl[slot].size + 1023u) / 1024u);
        str_append(buf, &pos, max_len, "KB");
    }
}

static void sfx_act_load_all(void *ctx) {
    (void)ctx;
    uint32_t too_large = 0u;
    uint32_t n = sfx_load_all_sd(&too_large);
    if (n > 0u)
        sfx_persist_now(1);
    if (s_api) {
        s_api->ui_invalidate();
        if (n > 0u && too_large > 0u)
            s_api->ui_toast("sfx.toast.partial_over3s", 1800u);
        else if (n == 0u && too_large > 0u)
            s_api->ui_toast("sfx.toast.wav_too_long", 1800u);
        else
            s_api->ui_toast(n > 0u
                ? "sfx.toast.loaded_saved"
                : "sfx.toast.no_wav_sd", 1600u);
    }
}

static void sfx_act_restore_all(void *ctx) {
    (void)ctx;
    s_mute_focus = 0;
    s_auto_load  = 0;
    s_slot_mask  = 0u;
    sfx_restore_all_stock_ram(1);
    sfx_persist_now(1);
    if (s_api) {
        s_api->ui_invalidate();
        s_api->ui_toast("sfx.toast.restored_all", 1600u);
    }
}

static void sfx_act_load_cur(void *ctx) {
    (void)ctx;
    uint32_t slot = selected_slot_id();
    int rc = sfx_load_slot_sd(slot, 1);
    if (rc == 0) {
        s_slot_mask |= (1u << slot);
        sfx_persist_now(1);
    }
    if (s_api) {
        s_api->ui_invalidate();
        if (rc == 0)
            s_api->ui_toast("sfx.toast.slot_updated", 1500u);
        else if (rc == -6)
            s_api->ui_toast("sfx.toast.wav_too_long", 1800u);
        else if (rc == -5)
            s_api->ui_toast("sfx.toast.pool_oom", 1600u);
        else if (rc == -10)
            s_api->ui_toast("sfx.toast.slot_not_found", 1600u);
        else
            s_api->ui_toast("sfx.toast.wav_unsup", 1600u);
    }
}

static void sfx_act_preview_cur(void *ctx) {
    (void)ctx;
    uint32_t slot = selected_slot_id();
    const volatile S5SoundEntry *tbl = (const volatile S5SoundEntry *)(uintptr_t)VA_SOUND_TABLE;
    uint32_t sz = (slot < SFX_SLOT_COUNT) ? tbl[slot].size : 0u;
    sfx_note_dma_play(sz);
    audio_play_fn play = (audio_play_fn)(uintptr_t)(VA_AUDIO_PLAY | 1u);
    play(slot, SFX_PREVIEW_VOL_HIGH);
    if (s_api)
        s_api->ui_toast("sfx.toast.preview", 1200u);
}

static void sfx_act_restore_cur(void *ctx) {
    (void)ctx;
    uint32_t slot = selected_slot_id();
    int had_buf = (s_slot_pcm_ptr[slot] != 0);
    s_slot_mask &= ~(1u << slot);
    s_slot_has_custom[slot] = 0u;
    sfx_sync_slot_hw(slot);
    if (had_buf)
        sfx_wait_dma_idle(120u);
    sfx_pool_free_slot(slot);
    sfx_persist_now(1);
    if (s_api) {
        s_api->ui_invalidate();
        s_api->ui_toast("sfx.toast.slot_restored", 1500u);
    }
}

/* ============================================================================
 * Plugin Entry Point
 * ============================================================================ */

static S5CoreApi s_api_store;
static uint8_t   s_unloading = 0u;
static uint8_t   s_boot_hydrate_pending = 0u;

static void sfx_boot_hydrate_cb(void *ctx) {
    (void)ctx;
    s_boot_hydrate_pending = 0u;
    if (s_unloading || !s_api) return;
    uint32_t loaded = 0u;
    uint32_t mask = s_slot_mask;
    for (uint32_t i = 0u; i < SFX_SLOT_COUNT; ++i) {
        if (s_unloading) return;
        if (mask & (1u << i)) {
            if (sfx_load_slot_sd(i, 1) == 0)
                loaded++;
            else
                s_slot_mask &= ~(1u << i);
        }
    }
    if (!s_unloading && s_auto_load) {
        if (sfx_load_all_sd_ex(0, 1) > 0)
            loaded++;
    }
    if (loaded > 0u && s_api && s_api->ui_is_open && s_api->ui_is_open())
        s_api->ui_invalidate();
}

static void sfx_on_config_ready(const S5PluginCtx *ctx) {
    (void)ctx;
    if (s_unloading || !s_api) return;
    if ((s_slot_mask != 0u || s_auto_load) && !s_boot_hydrate_pending) {
        if (s_api->sched_post_deferred &&
            s_api->sched_post_deferred(0u, S5_SCHED_PRIO_LOW, sfx_boot_hydrate_cb, 0) == 0) {
            s_boot_hydrate_pending = 1u;
        } else {
            sfx_boot_hydrate_cb(0);
        }
    }
}

static int sfx_on_register(const S5PluginCtx *ctx) {
    if (s5_plugin_bind_api(ctx, &s_api_store) != 0)
        return -1;
    const S5CoreApi *api = &s_api_store;
    s_api = api;
    (void)S5_API_REG_TR(s_api, k_sfx_tr);
    s_kv  = api->kv_open_self();
    s_unloading = 0u;
    s_boot_hydrate_pending = 0u;

    /* 1. Snapshot stock 28-slot sound table (silence & PCM allocated lazily via Core DRAM heap) */
    sfx_snapshot_stock();

    /* 2. Register Luminol UI tab FIRST so UI failure never leaves mutated 0x06E35100 sound slots! */
    S5UiHandle l1 = s_api->ui_add_l1_tab("sfx.tab", FOURCC_SFX);
    if (l1 < 0) return -10;

    S5UiHandle l2_global = s_api->ui_add_l2_tab(l1, "sfx.tab.global");
    if (l2_global < 0) return -11;

    static const S5UiItemSpec global_items[5] = {
        {
            .plugin_fourcc = FOURCC_SFX, .item_id = 1u, .kind = S5_UI_TOGGLE,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "sfx.item.mute_af",
            .ctx = &s_mute_focus, .get_val = sfx_get_i32, .set_val = sfx_set_mute_focus,
        },
        {
            .plugin_fourcc = FOURCC_SFX, .item_id = 2u, .kind = S5_UI_TOGGLE,
            .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "sfx.item.auto_load",
            .ctx = &s_auto_load, .get_val = sfx_get_i32, .set_val = sfx_set_auto_load,
        },
        {
            .plugin_fourcc = FOURCC_SFX, .item_id = 3u, .kind = S5_UI_INFO,
            .flags = S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "sfx.item.pool",
            .format_val = sfx_fmt_pool_status,
        },
        {
            .plugin_fourcc = FOURCC_SFX, .item_id = 4u, .kind = S5_UI_ACTION,
            .label = "sfx.item.load_all",
            .on_action = sfx_act_load_all,
        },
        {
            .plugin_fourcc = FOURCC_SFX, .item_id = 5u, .kind = S5_UI_ACTION,
            .label = "sfx.item.restore_all",
            .on_action = sfx_act_restore_all,
        },
    };
    for (uint32_t i = 0u; i < 5u; ++i) {
        if (s_api->ui_register_item(l2_global, &global_items[i]) < 0)
            return -12;
    }

    S5UiHandle l2_slots = s_api->ui_add_l2_tab(l1, "sfx.tab.slots");
    if (l2_slots < 0) return -20;

    static const S5UiItemSpec slot_items[5] = {
        {
            .plugin_fourcc = FOURCC_SFX, .item_id = 10u, .kind = S5_UI_ENUM,
            .flags = S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "sfx.item.select_slot",
            .enum_labels = SLOT_ENUM_LABELS, .enum_count = SFX_SLOT_COUNT,
            .ctx = &s_sel_order, .get_val = sfx_get_i32, .set_val = sfx_set_sel_slot,
        },
        {
            .plugin_fourcc = FOURCC_SFX, .item_id = 11u, .kind = S5_UI_INFO,
            .flags = S5_UI_FLAG_HIGHLIGHT_ON,
            .label = "sfx.item.slot_status",
            .format_val = sfx_fmt_slot_state,
        },
        {
            .plugin_fourcc = FOURCC_SFX, .item_id = 12u, .kind = S5_UI_ACTION,
            .label = "sfx.item.load_cur",
            .on_action = sfx_act_load_cur,
        },
        {
            .plugin_fourcc = FOURCC_SFX, .item_id = 13u, .kind = S5_UI_ACTION,
            .label = "sfx.item.preview_cur",
            .on_action = sfx_act_preview_cur,
        },
        {
            .plugin_fourcc = FOURCC_SFX, .item_id = 14u, .kind = S5_UI_ACTION,
            .label = "sfx.item.restore_cur",
            .on_action = sfx_act_restore_cur,
        },
    };
    for (uint32_t i = 0u; i < 5u; ++i) {
        if (s_api->ui_register_item(l2_slots, &slot_items[i]) < 0)
            return -21;
    }

    /* 3. Restore pure-RAM persisted flags from unified A/B KV AFTER UI registration succeeds
     *    (warm-reboot dram_sleep teardown runs cleanly via Core ABI v3 on_deinit(S5_DEINIT_POWER_OFF)). */
    if (s_kv != S5_KV_INVALID_HANDLE) {
        int32_t v = 0;
        if (api->kv_get_i32(s_kv, "_ui.1", &v) == S5_KV_OK)
            s_mute_focus = v ? 1 : 0;
        if (api->kv_get_i32(s_kv, "_ui.2", &v) == S5_KV_OK)
            s_auto_load = v ? 1 : 0;
        uint32_t saved_mask = 0u;
        if (api->kv_get_u32(s_kv, "slots", &saved_mask) == S5_KV_OK)
            s_slot_mask = saved_mask & ((1u << SFX_SLOT_COUNT) - 1u);
        if (s_mute_focus) {
            for (uint32_t id = 1u; id <= 3u; ++id)
                sfx_sync_slot_hw(id);
        }
    }

    s_api->trace_push('S');
    S5_API_LOG(s_api, "[sfx] 28-slot 48kHz streaming SFX ready (Core managed DRAM heap)\n");
    return 0;
}

static void sfx_deinit_v3(const S5PluginCtx *ctx, s5_deinit_reason_t reason) {
    (void)ctx;
    s_unloading = 1u;
    s_boot_hydrate_pending = 0u;
    sfx_restore_all_stock_ram(reason == S5_DEINIT_UNLOAD ? 1 : 0);
}

static const S5PluginDesc g_sfx_desc = {
    .magic           = S5_PLUGIN_DESC_MAGIC,
    .abi_major       = S5_PLUGIN_ABI_MAJOR,
    .name            = "sfx",
    .flags           = S5_PLG_FLAG_NONE,
    .on_register     = sfx_on_register,
    .on_config_ready = sfx_on_config_ready,
    .on_deinit       = sfx_deinit_v3,
};

__attribute__((section(".text.s5_plugin_entry")))
const S5PluginDesc *s5_plugin_entry(void) {
    return &g_sfx_desc;
}
