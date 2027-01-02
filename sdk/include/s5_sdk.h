#ifndef S5_SDK_H
#define S5_SDK_H

#include <stdint.h>
#include "s5_devkit_abi.h"
#include "s5_memmap.h"
#include "s5_sync.h"
#include "s5_fw_api.h"
#include "s5_redlines.h"
#include "s5_hook.h"
#include "s5_fs_abi.h"
#include "s5_cpu3.h"

#define S5_OK        (0)
#define S5_ERR_INVAL (-1)
#define S5_ERR_IO    (-5)
#define S5_ERR_BUSY  (-7)

typedef enum {
    S5_KEY_NONE   = 0u,
    S5_KEY_UP     = 3u,
    S5_KEY_DOWN   = 4u,
    S5_KEY_LEFT   = 5u,
    S5_KEY_RIGHT  = 6u,
    S5_KEY_CENTER = 7u,
    S5_KEY_BACK   = 15u,
} s5_key_t;

void s5_dcache_clean(uint32_t addr, uint32_t bytes);
void s5_dcache_clean_inv(uint32_t addr, uint32_t bytes);
void s5_dcache_inval(uint32_t addr, uint32_t bytes);
void s5_icache_sync_smp(uint32_t addr, uint32_t bytes);
void s5_yield_ms(uint32_t ms);

#define S5_FOPEN_READ    0u
#define S5_FOPEN_WRITE   1u
#define S5_FOPEN_MKDIR   2u

#define S5_SEEK_SET      0u
#define S5_SEEK_CUR      1u
#define S5_SEEK_END      2u

void s5_fs_dma_init(void);
void s5_fs_dma_shutdown(void);
void s5_file_mkdir_parents(const char *path);
int  s5_file_open(const char *path, uint32_t flags, uint32_t *out_fd);
int  s5_file_stream_open(const char *path, int create_dirs, uint32_t *out_fd);
int  s5_file_stream_write(uint32_t fd, const void *data, uint32_t len);
uint32_t s5_file_stream_read(uint32_t fd, void *dst, uint32_t len);
int  s5_file_stream_read_ex(uint32_t fd, void *dst, uint32_t len, uint32_t *out_read);
int  s5_file_stream_seek(uint32_t fd, int32_t offset, uint32_t whence);
void s5_file_stream_close(uint32_t fd);
int s5_file_write_all(const char *path, const void *data, uint32_t len);
int s5_file_read_chunk(const char *path, uint32_t offset, void *dst, uint32_t max_len,
                       uint32_t *out_read, uint32_t *out_eof);
int s5_file_read_all(const char *path, void *dst, uint32_t max_len, uint32_t *out_read);
int s5_file_validate_83(const char *path);
int s5_dir_list(const char *dir_path, s5_dir_cb cb, void *ctx);
int s5_file_unlink(const char *path);
int s5_file_exists(const char *path);
int s5_dir_exists(const char *dir_path);
int s5_file_size64(uint32_t fd, uint64_t *out_size);

void s5_gfx_rect_rgba8(int32_t x, int32_t y, int32_t w, int32_t h,
                       uint8_t r, uint8_t g, uint8_t b, uint8_t a);

s5_key_t s5_decode_phys_key(const uint32_t *pkt);
uint32_t s5_sys_tick_ms(void);
void     s5_fmt_str(char *buf, uint32_t *pos, uint32_t cap, const char *s);
void     s5_fmt_u32(char *buf, uint32_t *pos, uint32_t cap, uint32_t v);
#define S5_UI_ITEM_LANG_MODE  0xF001u
#define S5_KV_KEY_LANG_MODE   "_ui.61441"
#define S5_UI_ITEM_DEBUG_LOG  0xF005u
#define S5_KV_KEY_DEBUG_LOG   "_ui.61445"

typedef void (*s5_log_section_fn)(char *buf, uint32_t *pos, uint32_t cap);

int      s5_log_is_enabled(void);
void     s5_log_set_enabled(int enabled);
void     s5_log_load_cfg(void);
void     s5_log_set_boot_drive(uint32_t drive_idx);
uint32_t s5_log_get_boot_drive(void);
void     s5_log_register_header_cb(s5_log_section_fn fn);
void     s5_log_register_ui_cb(s5_log_section_fn fn);
void     s5_log_str(const char *msg);
/* Flush unified A:\S5_DK.LOG (fallback B:\S5_DK.LOG).
 * Task-context ONLY: acquires heap/FS locks & performs SD I/O; NEVER call from ISR or dram_sleep/POWER_OFF! */
int      s5_log_flush_sd(void);
void     s5_log_disable_sd(void);
void     s5_log_drain_flushes(void);
void     s5_log_shutdown(void);
void     s5_log_shutdown_poweroff(void);
uint32_t s5_log_read_linear(char *dst, uint32_t cap, uint32_t *out_seq);
void     s5_log_clear(void);
void     s5_heap_log_init_status(void);

/* Unified Core/SDK debug log macros (zero-overhead short-circuit when Global Settings -> Debug Log is OFF) */
#define S5_LOG_ENABLED()       (s5_log_is_enabled() != 0)
#define S5_LOG(msg)            do { if (S5_LOG_ENABLED()) s5_log_str((msg)); } while (0)
#define S5_LOG_BLOCK(...)      do { if (S5_LOG_ENABLED()) { __VA_ARGS__ } } while (0)
#define S5_LOG_FLUSH()         do { if (S5_LOG_ENABLED()) (void)s5_log_flush_sd(); } while (0)
uint32_t s5_crc32_update(uint32_t crc, const uint8_t *buf, uint32_t len);
uint32_t s5_crc32_fast(const uint8_t *buf, uint32_t len);

#endif /* S5_SDK_H */
