/* Host-native unit tests for galios.s5p (s5_gal_proto.h + s5_gal_exif.h + s5_gal_store.h + plugins/galios.c).
 * Verifies:
 *   1. LGL1 frame header encode/decode & EXIF 196-byte wire serialization
 *   2. JPEG APP1 EXIF + ExifIFD + GPSIFD (N/E, S/W, negative altitude, short GPSDateStamp UBSan guard) + IFD1
 *   3. Panasonic RW2 (TIFF II 0x0055) JpgFromRaw (0x002E) bounds validation + inner EXIF/GPS + fuzzing
 *   4. Dual-slot DCIM catalog sorting, >4 GiB exFAT skip, sliced scanner, RAW+JPG pairing & LRU caches
 *   5. Full plugins/galios.c runtime tests:
 *      - on_register + on_config_ready + S5_UI_FLAG_PERSIST + unique per-camera AP creds
 *      - HELLO -> sliced async scan -> LIST -> THUMB_BATCH (1 cold read/tick) -> GET_ASSET (BUDP)
 *      - P0-1: S5_DEINIT_POWER_OFF skips sched_del_timer & file_close (pure RAM teardown)
 *      - P0-2: gal_stop_service(0) drains active BUDP DMA before freeing tx_buf[0/1]
 *      - P0-3: listener_id == conn_id == 0 close does NOT clobber listener slot 0
 *      - P1-2: Stale deferred job generation rejected cleanly after CMD_CANCEL + restart
 *      - P1-3: Stale listener/UDP IDs cleared on S5_NET_EV_CLOSED; net down clears net_ref_held
 *      - P1-5: Partial OOM in gal_start_service rolls back cleanly
 *      - Un-HELLO'd commands rejected before handshake
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define S5_HOST_TEST 1
#include "../plugins/galios.c"

static void put16le(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v & 0xFFu); p[1] = (uint8_t)(v >> 8); }
static void put32le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu); p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu); p[3] = (uint8_t)(v >> 24);
}
static void put_ifd_entry(uint8_t *p, uint16_t tag, uint16_t typ, uint32_t cnt, uint32_t val) {
    put16le(p + 0, tag);
    put16le(p + 2, typ);
    put32le(p + 4, cnt);
    put32le(p + 8, val);
}

static uint32_t build_test_jpeg(uint8_t *buf, uint32_t cap, char lat_ref, char lon_ref, uint8_t alt_ref) {
    memset(buf, 0, cap);
    uint32_t pos = 0;
    buf[pos++] = 0xFF; buf[pos++] = 0xD8; /* SOI */

    uint32_t app1_pos = pos;
    buf[pos++] = 0xFF; buf[pos++] = 0xE1;
    pos += 2;
    memcpy(buf + pos, "Exif\0\0", 6); pos += 6;

    uint32_t tiff = pos;
    buf[tiff + 0] = 'I'; buf[tiff + 1] = 'I';
    put16le(buf + tiff + 2, 0x002Au);
    put32le(buf + tiff + 4, 8u);

    uint32_t pool = 512u;
    uint32_t off_model = pool; memcpy(buf + tiff + pool, "DC-S5\0", 6); pool += 8;
    uint32_t off_desc  = pool; memcpy(buf + tiff + pool, "SpektraFilm | [Warm] Portra 400 -> Endura | CS:V-Log\0", 53); pool += 56;
    uint32_t off_sw    = pool; memcpy(buf + tiff + pool, "Ver.2.9 | SPK:[Warm] Portra 400 / Cinema (50%)\0", 47); pool += 48;
    uint32_t off_date  = pool; memcpy(buf + tiff + pool, "2026:12:23 14:30:05\0", 20); pool += 20;
    uint32_t off_tz    = pool; memcpy(buf + tiff + pool, "+08:00\0", 7); pool += 8;
    uint32_t off_lens  = pool; memcpy(buf + tiff + pool, "LUMIX S 50/F1.8\0", 16); pool += 16;
    uint32_t off_exp   = pool; put32le(buf + tiff + pool, 1u); put32le(buf + tiff + pool + 4, 1000u); pool += 8;
    uint32_t off_fn    = pool; put32le(buf + tiff + pool, 18u); put32le(buf + tiff + pool + 4, 10u); pool += 8;
    uint32_t off_fl    = pool; put32le(buf + tiff + pool, 500u); put32le(buf + tiff + pool + 4, 10u); pool += 8;
    uint32_t off_ev    = pool; put32le(buf + tiff + pool, (uint32_t)-33); put32le(buf + tiff + pool + 4, 100u); pool += 8;
    uint32_t off_lat   = pool;
    put32le(buf + tiff + pool + 0,  35u); put32le(buf + tiff + pool + 4,  1u);
    put32le(buf + tiff + pool + 8,  40u); put32le(buf + tiff + pool + 12, 1u);
    put32le(buf + tiff + pool + 16, 3432u); put32le(buf + tiff + pool + 20, 100u);
    pool += 24;
    uint32_t off_lon   = pool;
    put32le(buf + tiff + pool + 0,  139u); put32le(buf + tiff + pool + 4,  1u);
    put32le(buf + tiff + pool + 8,  39u);  put32le(buf + tiff + pool + 12, 1u);
    put32le(buf + tiff + pool + 16, 108u); put32le(buf + tiff + pool + 20, 100u);
    pool += 24;
    uint32_t off_alt   = pool; put32le(buf + tiff + pool, 425u); put32le(buf + tiff + pool + 4, 10u); pool += 8;
    uint32_t off_gtime = pool;
    put32le(buf + tiff + pool + 0,  6u); put32le(buf + tiff + pool + 4,  1u);
    put32le(buf + tiff + pool + 8,  30u); put32le(buf + tiff + pool + 12, 1u);
    put32le(buf + tiff + pool + 16, 5u); put32le(buf + tiff + pool + 20, 1u);
    pool += 24;
    uint32_t off_gdate = pool; memcpy(buf + tiff + pool, "2026:12:23\0", 11); pool += 12;

    uint32_t off_thumb = pool;
    uint32_t thumb_len = 128u;
    buf[tiff + off_thumb + 0] = 0xFF; buf[tiff + off_thumb + 1] = 0xD8;
    buf[tiff + off_thumb + 2] = 0xFF; buf[tiff + off_thumb + 3] = 0xDB;
    for (uint32_t k = 4u; k < thumb_len - 2u; ++k) buf[tiff + off_thumb + k] = (uint8_t)(k & 0x7Fu);
    buf[tiff + off_thumb + thumb_len - 2] = 0xFF;
    buf[tiff + off_thumb + thumb_len - 1] = 0xD9;
    pool += thumb_len;

    uint32_t ifd0 = tiff + 8u;
    uint32_t exif_rel = 100u;
    uint32_t gps_rel  = 300u;
    uint32_t ifd1_rel = 440u;
    put16le(buf + ifd0, 6u);
    put_ifd_entry(buf + ifd0 + 2 + 0 * 12, 0x010Eu, 2u, 53u, off_desc);
    put_ifd_entry(buf + ifd0 + 2 + 1 * 12, 0x0110u, 2u, 6u, off_model);
    put_ifd_entry(buf + ifd0 + 2 + 2 * 12, 0x0112u, 3u, 1u, 6u);
    put_ifd_entry(buf + ifd0 + 2 + 3 * 12, 0x0131u, 2u, 47u, off_sw);
    put_ifd_entry(buf + ifd0 + 2 + 4 * 12, 0x8769u, 4u, 1u, exif_rel);
    put_ifd_entry(buf + ifd0 + 2 + 5 * 12, 0x8825u, 4u, 1u, gps_rel);
    put32le(buf + ifd0 + 2 + 6 * 12, ifd1_rel);

    uint32_t eifd = tiff + exif_rel;
    put16le(buf + eifd, 11u);
    put_ifd_entry(buf + eifd + 2 + 0  * 12, 0x829Au, 5u,  1u, off_exp);
    put_ifd_entry(buf + eifd + 2 + 1  * 12, 0x829Du, 5u,  1u, off_fn);
    put_ifd_entry(buf + eifd + 2 + 2  * 12, 0x8822u, 3u,  1u, 3u);
    put_ifd_entry(buf + eifd + 2 + 3  * 12, 0x8827u, 3u,  1u, 400u);
    put_ifd_entry(buf + eifd + 2 + 4  * 12, 0x9003u, 2u,  20u, off_date);
    put_ifd_entry(buf + eifd + 2 + 5  * 12, 0x9011u, 2u,  7u, off_tz);
    put_ifd_entry(buf + eifd + 2 + 6  * 12, 0x9204u, 10u, 1u, off_ev);
    put_ifd_entry(buf + eifd + 2 + 7  * 12, 0x920Au, 5u,  1u, off_fl);
    put_ifd_entry(buf + eifd + 2 + 8  * 12, 0xA403u, 3u,  1u, 0u);
    put_ifd_entry(buf + eifd + 2 + 9  * 12, 0xA405u, 3u,  1u, 50u);
    put_ifd_entry(buf + eifd + 2 + 10 * 12, 0xA434u, 2u,  16u, off_lens);

    uint32_t gifd = tiff + gps_rel;
    put16le(buf + gifd, 8u);
    put_ifd_entry(buf + gifd + 2 + 0 * 12, 0x0001u, 2u, 2u, (uint32_t)(uint8_t)lat_ref);
    put_ifd_entry(buf + gifd + 2 + 1 * 12, 0x0002u, 5u, 3u, off_lat);
    put_ifd_entry(buf + gifd + 2 + 2 * 12, 0x0003u, 2u, 2u, (uint32_t)(uint8_t)lon_ref);
    put_ifd_entry(buf + gifd + 2 + 3 * 12, 0x0004u, 5u, 3u, off_lon);
    put_ifd_entry(buf + gifd + 2 + 4 * 12, 0x0005u, 1u, 1u, (uint32_t)alt_ref);
    put_ifd_entry(buf + gifd + 2 + 5 * 12, 0x0006u, 5u, 1u, off_alt);
    put_ifd_entry(buf + gifd + 2 + 6 * 12, 0x0007u, 5u, 3u, off_gtime);
    put_ifd_entry(buf + gifd + 2 + 7 * 12, 0x001Du, 2u, 11u, off_gdate);

    uint32_t ifd1 = tiff + ifd1_rel;
    put16le(buf + ifd1, 2u);
    put_ifd_entry(buf + ifd1 + 2 + 0 * 12, 0x0201u, 4u, 1u, off_thumb);
    put_ifd_entry(buf + ifd1 + 2 + 1 * 12, 0x0202u, 4u, 1u, thumb_len);

    pos = tiff + pool;
    uint32_t app1_len = pos - (app1_pos + 2u);
    buf[app1_pos + 2u] = (uint8_t)(app1_len >> 8);
    buf[app1_pos + 3u] = (uint8_t)(app1_len & 0xFFu);

    buf[pos++] = 0xFF; buf[pos++] = 0xC0;
    buf[pos++] = 0x00; buf[pos++] = 0x0B;
    buf[pos++] = 8;
    buf[pos++] = (uint8_t)(4000 >> 8); buf[pos++] = (uint8_t)(4000 & 0xFF);
    buf[pos++] = (uint8_t)(6000 >> 8); buf[pos++] = (uint8_t)(6000 & 0xFF);
    buf[pos++] = 3;
    buf[pos++] = 0; buf[pos++] = 0; buf[pos++] = 0;

    buf[pos++] = 0xFF; buf[pos++] = 0xDA;
    buf[pos++] = 0x00; buf[pos++] = 0x04;
    buf[pos++] = 0x00; buf[pos++] = 0x00;
    buf[pos++] = 0x12; buf[pos++] = 0x34;
    buf[pos++] = 0xFF; buf[pos++] = 0xD9;
    return pos;
}

static uint8_t *find_bytes(uint8_t *hay, size_t hlen, const void *needle, size_t nlen) {
    if (nlen == 0u || hlen < nlen) return NULL;
    for (size_t i = 0u; i <= hlen - nlen; ++i) {
        if (memcmp(hay + i, needle, nlen) == 0) return hay + i;
    }
    return NULL;
}

static void test_proto_and_exif(void) {
    uint8_t hdr[GAL_FRAME_HDR_SZ];
    gal_encode_hdr(hdr, GAL_CMD_GET_ASSET, 0x03u, 0x1234u, 0x0008u);
    uint8_t t = 0, f = 0; uint16_t r = 0; uint32_t l = 0;
    assert(gal_decode_hdr(hdr, &t, &f, &r, &l) == 1);
    assert(t == GAL_CMD_GET_ASSET && f == 0x03u && r == 0x1234u && l == 8u);
    hdr[0] = 'X';
    assert(gal_decode_hdr(hdr, &t, &f, &r, &l) == 0);

    uint8_t jpg[4096];
    uint32_t jlen = build_test_jpeg(jpg, sizeof(jpg), 'N', 'E', 0u);
    S5GalExifInfo ex;
    memset(&ex, 0, sizeof(ex));
    uint32_t toff = 0, tlen = 0;
    assert(gal_ex_parse_jpeg(jpg, jlen, &ex, &toff, &tlen) == 1);
    assert((ex.flags & GAL_EXIF_F_VALID) != 0u);
    assert((ex.flags & GAL_EXIF_F_HAS_GPS) != 0u);
    assert((ex.flags & GAL_EXIF_F_HAS_ALT) != 0u);
    assert((ex.flags & GAL_EXIF_F_HAS_LENS) != 0u);
    assert((ex.flags & GAL_EXIF_F_HAS_SW) != 0u);
    assert((ex.flags & GAL_EXIF_F_HAS_DESC) != 0u);
    assert(ex.width == 6000u && ex.height == 4000u && ex.iso == 400u);
    assert(ex.exposure_num == 1u && ex.exposure_den == 1000u);
    assert(ex.fnumber_num == 18u && ex.fnumber_den == 10u);
    assert(ex.focal_num == 500u && ex.focal_den == 10u && ex.focal_35mm == 50u);
    assert(ex.ev_bias_num == -33 && ex.ev_bias_den == 100u);
    assert(ex.orientation == 6u);
    assert(ex.lat_1e7 == 356762000 && ex.lon_1e7 == 1396503000);
    assert(ex.alt_cm == 4250);
    assert(ex.gps_year == 2026u && ex.gps_month == 12u && ex.gps_day == 23u);
    assert(ex.gps_hour == 6u && ex.gps_minute == 30u && ex.gps_second == 5u);
    assert(strcmp(ex.camera_model, "DC-S5") == 0);
    assert(strcmp(ex.lens_model, "LUMIX S 50/F1.8") == 0);
    assert(ex.schema_ver == GAL_EXIF_SCHEMA_VER);
    assert(strcmp(ex.software, "Ver.2.9 | SPK:[Warm] Portra 400 / Cinema (50%)") == 0);
    assert(strcmp(ex.image_desc, "SpektraFilm | [Warm] Portra 400 -> Endura | CS:V-Log") == 0);
    assert(strcmp(ex.offset_time, "+08:00") == 0);
    assert(toff > 0u && tlen == 128u && jpg[toff] == 0xFFu && jpg[toff + 1u] == 0xD8u);

    uint8_t wire[GAL_EXIF_WIRE_SZ];
    ex.obj_id = 42u;
    gal_encode_exif(wire, &ex);
    assert(gal_rd_u32le(wire + 0u) == 42u);
    assert((int32_t)gal_rd_u32le(wire + 64u) == 356762000);
    assert((int32_t)gal_rd_u32le(wire + 68u) == 1396503000);
    assert((int32_t)gal_rd_u32le(wire + 72u) == 4250);
    assert(gal_rd_u16le(wire + 82u) == GAL_EXIF_SCHEMA_VER);
    assert(strcmp((const char *)(wire + 196u), ex.software) == 0);
    assert(strcmp((const char *)(wire + 260u), ex.image_desc) == 0);

    /* South / West hemisphere + below sea level + short malformed GPSDateStamp (P0-3 UBSan) */
    uint32_t jlen_sw = build_test_jpeg(jpg, sizeof(jpg), 'S', 'W', 1u);
    memset(&ex, 0, sizeof(ex));
    assert(gal_ex_parse_jpeg(jpg, jlen_sw, &ex, 0, 0) == 1);
    assert(ex.lat_1e7 == -356762000 && ex.lon_1e7 == -1396503000 && ex.alt_cm == -4250);

    /* Corrupt GPSDateStamp to 2 bytes "2" and verify no UB & year remains 0 */
    uint8_t *pdate = find_bytes(jpg, jlen_sw, "2026:12:23\0", 11u);
    assert(pdate != NULL);
    pdate[0] = '2'; pdate[1] = '\0';
    memset(&ex, 0, sizeof(ex));
    assert(gal_ex_parse_jpeg(jpg, jlen_sw, &ex, 0, 0) == 1);
    assert(ex.gps_year == 0u);

    printf("[PASS] 1. Protocol framing + JPEG EXIF/GPS/IFD1 + P0-3 malformed GPSDateStamp guard\n");
}

static void test_rw2_and_fuzz(void) {
    uint8_t rw2[8192];
    memset(rw2, 0, sizeof(rw2));
    uint32_t jfr_off = 512u;
    uint32_t jfr_len = build_test_jpeg(rw2 + jfr_off, sizeof(rw2) - jfr_off, 'N', 'E', 0u);
    if (jfr_len < 1280u) {
        rw2[jfr_off + jfr_len - 2u] = 0x00u;
        rw2[jfr_off + jfr_len - 1u] = 0x00u;
        jfr_len = 1280u;
        rw2[jfr_off + jfr_len - 2u] = 0xFFu;
        rw2[jfr_off + jfr_len - 1u] = 0xD9u;
    }
    assert(jfr_len >= 1024u);

    rw2[0] = 'I'; rw2[1] = 'I';
    put16le(rw2 + 2, 0x0055u);
    put32le(rw2 + 4, 8u);
    put16le(rw2 + 8, 3u);
    put_ifd_entry(rw2 + 10 + 0 * 12, 0x0002u, 3u, 1u, 6000u);
    put_ifd_entry(rw2 + 10 + 1 * 12, 0x0003u, 3u, 1u, 4000u);
    put_ifd_entry(rw2 + 10 + 2 * 12, 0x002Eu, 7u, jfr_len, jfr_off);

    S5GalExifInfo ex;
    memset(&ex, 0, sizeof(ex));
    uint32_t out_joff = 0, out_jlen = 0;
    assert(gal_ex_parse_tiff(rw2, sizeof(rw2), 0u, &ex, 0, 0, &out_joff, &out_jlen) == 1);
    assert(out_joff == jfr_off && out_jlen == jfr_len);
    assert(ex.width == 6000u && ex.height == 4000u);

    /* Fuzz truncated / overflowed buffers */
    uint8_t bad[256];
    memset(bad, 0xFF, sizeof(bad));
    bad[0] = 0xFF; bad[1] = 0xD8; bad[2] = 0xFF; bad[3] = 0xE1;
    bad[4] = 0x00; bad[5] = 0x40; memcpy(bad + 6, "Exif\0\0II", 8);
    put16le(bad + 14, 0x002Au); put32le(bad + 16, 0xFFFFFFF0u);
    memset(&ex, 0, sizeof(ex));
    (void)gal_ex_parse_jpeg(bad, sizeof(bad), &ex, 0, 0);
    (void)gal_store_measure_jpeg(bad, sizeof(bad));
    printf("[PASS] 2. RW2 (0x0055) JpgFromRaw + truncated/overflow fuzzing safe\n");
}

/* ============================================================================
 * Mock Runtime Environment for Direct plugins/galios.c End-to-End Tests
 * ============================================================================ */

static uint8_t  s_mock_jpg[1024 * 1024]; /* up to 1 MiB synthetic photo */
static uint32_t s_mock_jpg_len = 0u;
static uint32_t s_mock_fpos = 0u;
static uint32_t s_mock_tick_ms = 1000u;
static int      s_mock_oom_after = -1;
static int      s_mock_alloc_cnt = 0;
static void    *s_mock_live_ptrs[64];
static int      s_mock_live_cnt = 0;
static int      s_mock_free_cnt = 0;
static int      s_mock_file_close_cnt = 0;
static int      s_mock_sched_del_cnt = 0;
static int      s_mock_net_enabled = 0;
static int      s_mock_net_refcnt = 0;
static int      s_mock_budp_closed_calls = 0;
static int      s_mock_budp_drain_on_poll = 0;
static int      s_mock_tcp_closed_last = -1;
static int      s_mock_unlink_cnt = 0;
static char     s_mock_unlinked[8][64];
static S5PhotoEffectSpec s_mock_photo_spec;
static int      s_mock_photo_reg_cnt = 0;
static int      s_mock_photo_unreg_cnt = 0;
static int      s_mock_add_mp4_to_dir = 0;
static int      s_mock_dir_busy = 0;
static int      s_mock_wifi_up = 1;
static uint32_t s_mock_ipv4_be = 0x2D01A8C0u; /* 192.168.1.45 */
static uint8_t  s_mock_wifi_last_mode = 0u;
static uint8_t  s_mock_wifi_last_ch = 0u;
static uint32_t s_mock_wifi_last_flags = 0u;
static uint32_t s_mock_wifi_ctrl_calls = 0u;
static int      s_mock_wifi_ctrl_rc = S5_NET_OK;

typedef struct {
    s5_sched_job_cb cb;
    void           *ctx;
} MockJob;
static MockJob  s_mock_jobs[64];
static int      s_mock_job_head = 0;
static int      s_mock_job_tail = 0;

static uint8_t  s_mock_tx_wire[2 * 1024 * 1024];
static uint32_t s_mock_tx_wire_len = 0u;
static uint32_t s_mock_budp_last_token = 0u;
static uint32_t s_mock_budp_last_len = 0u;
static int      s_mock_budp_send_cnt = 0;
static int32_t  s_mock_kv_ap_seed = 0;

static void mock_reset_all(void) {
    s_mock_fpos = 0u;
    s_mock_tick_ms = 1000u;
    s_mock_oom_after = -1;
    assert(s_mock_live_cnt == 0);
    s_mock_alloc_cnt = 0;
    s_mock_free_cnt = 0;
    s_mock_file_close_cnt = 0;
    s_mock_sched_del_cnt = 0;
    s_mock_net_enabled = 0;
    s_mock_net_refcnt = 0;
    s_mock_budp_closed_calls = 0;
    s_mock_budp_drain_on_poll = 0;
    s_mock_tcp_closed_last = -1;
    s_mock_job_head = s_mock_job_tail = 0;
    s_mock_tx_wire_len = 0u;
    s_mock_budp_last_token = 0u;
    s_mock_budp_last_len = 0u;
    s_mock_budp_send_cnt = 0;
    s_mock_kv_ap_seed = 0;
    s_mock_unlink_cnt = 0;
    s_mock_photo_reg_cnt = 0;
    s_mock_photo_unreg_cnt = 0;
    s_mock_dir_busy = 0;
    s_mock_wifi_up = 1;
    s_mock_ipv4_be = 0x2D01A8C0u;
    s_mock_wifi_last_mode = 0u;
    s_mock_wifi_last_ch = 0u;
    s_mock_wifi_last_flags = 0u;
    s_mock_wifi_ctrl_calls = 0u;
    s_mock_wifi_ctrl_rc = S5_NET_OK;
}

static void *mock_alloc(uint32_t sz, uint32_t align) {
    (void)align;
    if (s_mock_oom_after >= 0 && s_mock_alloc_cnt >= s_mock_oom_after) return NULL;
    void *p = calloc(1, sz);
    if (p) {
        assert(s_mock_live_cnt < 64);
        s_mock_live_ptrs[s_mock_live_cnt++] = p;
        s_mock_alloc_cnt++;
    }
    return p;
}
static void mock_free(void *p) {
    if (!p) return;
    int found = -1;
    for (int i = 0; i < s_mock_live_cnt; ++i) {
        if (s_mock_live_ptrs[i] == p) { found = i; break; }
    }
    assert(found >= 0);
    s_mock_live_ptrs[found] = s_mock_live_ptrs[--s_mock_live_cnt];
    s_mock_free_cnt++;
    free(p);
}
static void mock_power_off_reclaim_heap(void) {
    /* Simulate camera DRAM power-off / reboot reclaiming all physical RAM after S5_DEINIT_POWER_OFF */
    for (int i = 0; i < s_mock_live_cnt; ++i) free(s_mock_live_ptrs[i]);
    s_mock_live_cnt = 0;
}
static uint32_t mock_tick_ms(void) { return s_mock_tick_ms; }
static void mock_yield_ms(uint32_t ms) { s_mock_tick_ms += ms; }

static int mock_dir_list(const char *path, s5_dir_cb cb, void *ctx) {
    S5DirEntry e;
    memset(&e, 0, sizeof(e));
    if (strcmp(path, "A:\\DCIM") == 0) {
        strcpy(e.name, "100_PANA"); e.attr = S5_DIR_ATTR_DIR; cb(&e, ctx);
        return 0;
    }
    if (strcmp(path, "A:\\DCIM\\100_PANA") == 0) {
        strcpy(e.name, "P1000001.JPG");
        e.size = s_mock_jpg_len; e.year = 2026; e.month = 12; e.day = 23; e.hour = 14; e.minute = 30; e.second = 5;
        cb(&e, ctx);
        strcpy(e.name, "P1000001.RW2");
        e.size = 38000000u;
        cb(&e, ctx);
        /* > 4 GiB exFAT video must be cleanly skipped (P1-6) */
        strcpy(e.name, "P1000099.MOV");
        e.size = 0x120000000ULL;
        cb(&e, ctx);
        return 0;
    }
    return -1;
}

static int mock_file_open(const char *path, uint32_t flags, uint32_t *out_fd) {
    (void)flags;
    if (strcmp(path, "A:\\DCIM\\100_PANA\\P1000001.JPG") != 0) return -1;
    s_mock_fpos = 0u;
    *out_fd = 7u;
    return 0;
}
static uint32_t mock_file_read(uint32_t fd, void *dst, uint32_t len) {
    (void)fd;
    if (s_mock_fpos >= s_mock_jpg_len) return 0u;
    uint32_t rem = s_mock_jpg_len - s_mock_fpos;
    if (len > rem) len = rem;
    memcpy(dst, s_mock_jpg + s_mock_fpos, len);
    s_mock_fpos += len;
    return len;
}
static int mock_file_seek(uint32_t fd, int32_t off, uint32_t whence) {
    (void)fd; (void)whence;
    if (off < 0 || (uint32_t)off > s_mock_jpg_len) return -1;
    s_mock_fpos = (uint32_t)off;
    return 0;
}
static S5PhotoHandle mock_photo_register(const S5PhotoEffectSpec *spec) {
    if (!spec) return S5_PHOTO_INVALID_HANDLE;
    s_mock_photo_spec = *spec;
    s_mock_photo_reg_cnt++;
    return 1;
}
static int mock_photo_unregister(S5PhotoHandle h) {
    (void)h;
    s_mock_photo_unreg_cnt++;
    return 0;
}
static int mock_file_unlink(const char *path) {
    if (!path) return -1;
    if (s_mock_unlink_cnt < 8) {
        strncpy(s_mock_unlinked[s_mock_unlink_cnt], path, 63);
        s_mock_unlinked[s_mock_unlink_cnt][63] = '\0';
    }
    s_mock_unlink_cnt++;
    return 0;
}
static void mock_file_close(uint32_t fd) { (void)fd; s_mock_file_close_cnt++; }

static S5SchedHandle mock_sched_add_timer(uint32_t interval_ms, s5_sched_timer_cb cb, void *ctx) {
    (void)interval_ms; (void)cb; (void)ctx;
    return 1u;
}
static int mock_sched_del_timer(S5SchedHandle h) { (void)h; s_mock_sched_del_cnt++; return 0; }
static int mock_sched_post_deferred(uint32_t delay_ms, uint8_t prio, s5_sched_job_cb cb, void *ctx) {
    (void)delay_ms; (void)prio;
    int next = (s_mock_job_tail + 1) & 63;
    if (next == s_mock_job_head) return -1;
    s_mock_jobs[s_mock_job_tail].cb  = cb;
    s_mock_jobs[s_mock_job_tail].ctx = ctx;
    s_mock_job_tail = next;
    return 0;
}
static void mock_drain_jobs(int max_steps) {
    while (max_steps-- > 0 && s_mock_job_head != s_mock_job_tail) {
        MockJob j = s_mock_jobs[s_mock_job_head];
        s_mock_job_head = (s_mock_job_head + 1) & 63;
        if (j.cb) j.cb(j.ctx);
    }
}

static int mock_net_set_enabled(int en) {
    if (en) { s_mock_net_refcnt++; s_mock_net_enabled = 1; }
    else if (s_mock_net_refcnt > 0) { s_mock_net_refcnt--; if (s_mock_net_refcnt == 0) s_mock_net_enabled = 0; }
    return S5_NET_OK;
}
static int mock_net_is_enabled(void) { return s_mock_net_enabled; }
static int mock_net_get_status(S5NetStatus *out) {
    memset(out, 0, sizeof(*out));
    out->enabled     = (uint8_t)s_mock_net_enabled;
    out->linux_ready = (uint8_t)s_mock_net_enabled;
    out->wifi_up     = (uint8_t)(s_mock_net_enabled && s_mock_wifi_up);
    out->ipv4_be     = s_mock_ipv4_be;
    return 0;
}
static int mock_net_tcp_listen(uint16_t port, s5_net_accept_cb a, s5_net_event_cb e, void *ctx) {
    (void)port; (void)a; (void)e; (void)ctx; return 0;
}
static int mock_net_tcp_unlisten(int32_t lid) { (void)lid; return 0; }
static int mock_net_tcp_send(int32_t cid, const void *data, uint32_t len) {
    (void)cid;
    if (s_mock_tx_wire_len + len <= sizeof(s_mock_tx_wire)) {
        memcpy(s_mock_tx_wire + s_mock_tx_wire_len, data, len);
        s_mock_tx_wire_len += len;
    }
    return (int)len;
}
static int mock_net_tcp_close(int32_t cid) { s_mock_tcp_closed_last = cid; return 0; }
static int mock_net_udp_open(uint16_t port, uint32_t flags, s5_net_udp_cb cb, void *ctx) {
    (void)port; (void)flags; (void)cb; (void)ctx; return 20;
}
static int mock_net_udp_sendto(int32_t uid, uint32_t ip, uint16_t port, const void *d, uint32_t l) {
    (void)uid; (void)ip; (void)port; (void)d; (void)l; return 0;
}
static int mock_net_udp_close(int32_t uid) { (void)uid; return 0; }
static int mock_net_budp_open(uint16_t port, uint16_t flags, s5_net_budp_cb cb, void *ctx) {
    (void)port; (void)flags; (void)cb; (void)ctx; return 30;
}
static uint16_t mock_net_budp_get_port(int32_t bid) { (void)bid; return 5590u; }
static int mock_net_budp_send_phys(int32_t bid, const S5NetBudpXfer *x) {
    (void)bid;
    s_mock_budp_send_cnt++;
    s_mock_budp_last_token = x->token;
    s_mock_budp_last_len   = x->len;
    return S5_NET_OK;
}
static int mock_net_budp_close(int32_t bid) { (void)bid; s_mock_budp_closed_calls++; return 0; }
static int mock_net_poll(void) {
    if (s_mock_budp_drain_on_poll && s_srv.budp_id >= 0) {
        s_mock_budp_drain_on_poll = 0;
        S5NetBudpDone d; memset(&d, 0, sizeof(d));
        d.token = s_mock_budp_last_token;
        d.bytes_or_err = -1;
        on_budp_ev(0, s_srv.budp_id, S5_NET_EV_BUDP_TX_DONE, &d);
    }
    return 0;
}
static int mock_net_wifi_ctrl(const S5NetWifiCtrlReq *req) {
    if (!req) return -1;
    s_mock_wifi_ctrl_calls++;
    s_mock_wifi_last_mode  = req->mode;
    s_mock_wifi_last_ch    = req->channel;
    s_mock_wifi_last_flags = req->flags;
    return s_mock_wifi_ctrl_rc;
}
static int mock_kv_get_i32(S5KvHandle h, const char *k, int32_t *out) {
    (void)h;
    if (strcmp(k, "ap_seed") == 0 && s_mock_kv_ap_seed != 0) { *out = s_mock_kv_ap_seed; return 0; }
    return -1;
}
static int mock_kv_set_i32(S5KvHandle h, const char *k, int32_t v) {
    (void)h;
    if (strcmp(k, "ap_seed") == 0) s_mock_kv_ap_seed = v;
    return 0;
}

static void setup_plugin_api(void) {
    memset(&s_api_store, 0, sizeof(s_api_store));
    s_api_store.struct_size         = (uint32_t)sizeof(s_api_store);
    s_api_store.heap_alloc          = mock_alloc;
    s_api_store.heap_free           = mock_free;
    s_api_store.tick_ms             = mock_tick_ms;
    s_api_store.yield_ms            = mock_yield_ms;
    s_api_store.dir_list            = mock_dir_list;
    s_api_store.file_open           = mock_file_open;
    s_api_store.file_read           = mock_file_read;
    s_api_store.file_seek           = mock_file_seek;
    s_api_store.file_close          = mock_file_close;
    s_api_store.file_unlink         = mock_file_unlink;
    s_api_store.photo_register      = mock_photo_register;
    s_api_store.photo_unregister    = mock_photo_unregister;
    s_api_store.sched_add_timer     = mock_sched_add_timer;
    s_api_store.sched_del_timer     = mock_sched_del_timer;
    s_api_store.sched_post_deferred = mock_sched_post_deferred;
    s_api_store.net_set_enabled     = mock_net_set_enabled;
    s_api_store.net_is_enabled      = mock_net_is_enabled;
    s_api_store.net_get_status      = mock_net_get_status;
    s_api_store.net_tcp_listen      = mock_net_tcp_listen;
    s_api_store.net_tcp_unlisten    = mock_net_tcp_unlisten;
    s_api_store.net_tcp_send        = mock_net_tcp_send;
    s_api_store.net_tcp_close       = mock_net_tcp_close;
    s_api_store.net_udp_open        = mock_net_udp_open;
    s_api_store.net_udp_sendto      = mock_net_udp_sendto;
    s_api_store.net_udp_close       = mock_net_udp_close;
    s_api_store.net_budp_open       = mock_net_budp_open;
    s_api_store.net_budp_get_port   = mock_net_budp_get_port;
    s_api_store.net_budp_send_phys  = mock_net_budp_send_phys;
    s_api_store.net_budp_close      = mock_net_budp_close;
    s_api_store.net_wifi_ctrl       = mock_net_wifi_ctrl;
    s_api_store.net_poll            = mock_net_poll;
    s_api_store.kv_get_i32          = mock_kv_get_i32;
    s_api_store.kv_set_i32          = mock_kv_set_i32;

    s_api = &s_api_store;
    s_kv = 1u;
    s_boot_ready = 1u;
    s_enable = 0;
    s_auto_perf = 1;
    s_ap_en = 0;
    gal_store_u8(&s_running, 0u);
    gal_store_u8(&s_tearing_down, 0u);
    s_photo_h    = S5_PHOTO_INVALID_HANDLE;
    s_timer = S5_SCHED_INVALID_HANDLE;
    memset(&s_store, 0, sizeof(s_store));
    memset(&s_srv, 0, sizeof(s_srv));
    s_store.api       = s_api;
    s_srv.listener_id = -1;
    s_srv.conn_id     = -1;
    s_srv.disc_udp_id = -1;
    s_srv.budp_id     = -1;
}

static void send_client_frame(int32_t cid, uint8_t type, uint16_t req_id, const void *p, uint32_t plen) {
    uint8_t buf[256];
    assert(GAL_FRAME_HDR_SZ + plen <= sizeof(buf));
    gal_encode_hdr(buf, type, 0u, req_id, plen);
    if (plen > 0u && p) memcpy(buf + GAL_FRAME_HDR_SZ, p, plen);
    on_tcp_ev(0, cid, S5_NET_EV_DATA, buf, GAL_FRAME_HDR_SZ + plen);
}

static const void *mock_query_service_null(uint32_t fourcc, uint32_t min_ver) {
    (void)fourcc; (void)min_ver; return NULL;
}

static void test_plugin_runtime_and_security(void) {
    /* Verify gal_on_register fails closed when Core services are absent, and gal_on_config_ready sets s_boot_ready */
    S5PluginCtx bad_ctx;
    memset(&bad_ctx, 0, sizeof(bad_ctx));
    bad_ctx.abi_major = S5_PLUGIN_ABI_MAJOR;
    bad_ctx.query_service = mock_query_service_null;
    assert(gal_on_register(&bad_ctx) == -1);

    /* Build a ~220 KiB JPEG (exercises multi-slice chunk0 + double-buffered chunk 1!) */
    uint32_t hdr_len = build_test_jpeg(s_mock_jpg, sizeof(s_mock_jpg), 'N', 'E', 0u);
    /* Pad JPEG body before EOI so total size = 220 KiB */
    uint32_t target = 220u * 1024u;
    for (uint32_t i = hdr_len - 2u; i < target - 2u; ++i) s_mock_jpg[i] = (uint8_t)((i * 37u) & 0xFFu);
    s_mock_jpg[target - 2u] = 0xFFu;
    s_mock_jpg[target - 1u] = 0xD9u;
    s_mock_jpg_len = target;

    mock_reset_all();
    setup_plugin_api();
    s_boot_ready = 0u;
    gal_on_config_ready(&bad_ctx);
    assert(s_boot_ready == 1u);

    /* 1. P1-5: Partial OOM rollback in gal_start_service */
    s_mock_oom_after = 1; /* tx_buf[0] succeeds, tx_buf[1] fails */
    assert(gal_start_service(0) == -1);
    assert(gal_load_u8(&s_running) == 0u);
    assert(s_srv.strm.tx_buf[0] == NULL && s_srv.strm.tx_buf[1] == NULL);
    assert(s_mock_net_refcnt == 0);
    s_mock_oom_after = -1;

    /* 2. Normal start + AP unique creds check (P1-7) */
    assert(gal_start_service(0) == 0);
    assert(gal_load_u8(&s_running) == 1u);
    assert(s_srv.listener_id == 0 && s_srv.disc_udp_id == 20 && s_srv.budp_id == 30);
    on_budp_ev(0, 30, S5_NET_EV_BUDP_OPENED, 0);
    assert(s_srv.budp_opened == 1u && s_srv.budp_port == 5590u);
    gal_ensure_ap_creds();
    assert(strncmp(s_srv.ap_ssid, "Luminol-S5-", 11) == 0);
    assert(strlen(s_srv.ap_psk) == 10 && strcmp(s_srv.ap_psk, "12345678") != 0);

    /* 3. Accept client + un-HELLO'd rejection (cross-IP kick protection applies once HELLO'd) */
    on_tcp_accept(0, 0, 101, 0x0A01A8C0u, 40000u);
    assert(s_srv.conn_id == 101);

    /* Sending LIST before HELLO returns GAL_RSP_ERR(INVAL) */
    uint8_t list_req[8] = { GAL_SLOT_ALL, 0u, 10u, 0u, 0u, 0u, 0u, 0u };
    s_mock_tx_wire_len = 0u;
    send_client_frame(101, GAL_CMD_LIST, 1u, list_req, sizeof(list_req));
    uint8_t ft = 0, ff = 0; uint16_t fr = 0; uint32_t fl = 0;
    assert(s_mock_tx_wire_len >= GAL_FRAME_HDR_SZ + 4u);
    assert(gal_decode_hdr(s_mock_tx_wire, &ft, &ff, &fr, &fl) && ft == GAL_RSP_ERR);

    /* 4. HELLO triggers sliced async scan -> drains cleanly -> RSP_HELLO & skips >4GiB MOV */
    s_mock_tx_wire_len = 0u;
    uint8_t hello_req[8];
    put16le(hello_req + 0u, GAL_PROTO_VERSION);
    put16le(hello_req + 2u, 5599u);
    put32le(hello_req + 4u, GAL_CLI_F_USE_BUDP);
    send_client_frame(101, GAL_CMD_HELLO, 2u, hello_req, sizeof(hello_req));
    assert(s_srv.scan_active == 1u);
    mock_drain_jobs(32);
    assert(s_srv.scan_active == 0u);
    assert(s_store.slots[0].item_count == 1u); /* >4 GiB P1000099.MOV skipped! */
    assert(gal_decode_hdr(s_mock_tx_wire, &ft, &ff, &fr, &fl) && ft == GAL_RSP_HELLO && fl == 48u);

    /* 5. GET_ASSET (BUDP preview): chunk 0 loads asynchronously in <=64 KiB slices, then double-buffers */
    s_mock_tx_wire_len = 0u;
    uint8_t get_req[8];
    put32le(get_req + 0u, 1u);
    get_req[4] = GAL_ASSET_PREVIEW; get_req[5] = get_req[6] = get_req[7] = 0u;
    send_client_frame(101, GAL_CMD_GET_ASSET, 3u, get_req, sizeof(get_req));
    assert(s_srv.strm.mode == GAL_STREAM_CHUNK0_LOAD);
    mock_drain_jobs(32);
    assert(s_srv.strm.mode == GAL_STREAM_ASSET_WAIT);
    assert(gal_decode_hdr(s_mock_tx_wire, &ft, &ff, &fr, &fl) && ft == GAL_RSP_ASSET_META && fl == 28u);
    uint32_t base_xid = gal_rd_u32le(s_mock_tx_wire + GAL_FRAME_HDR_SZ + 16u);
    uint32_t total_chunks = gal_rd_u32le(s_mock_tx_wire + GAL_FRAME_HDR_SZ + 20u);
    assert(total_chunks == 2u); /* 128 KiB + 92 KiB */

    /* STREAM_GO -> submits BUDP chunk 0, pre-reads chunk 1 */
    uint8_t go_req[4]; put32le(go_req, base_xid);
    send_client_frame(101, GAL_CMD_STREAM_GO, 4u, go_req, sizeof(go_req));
    assert(s_srv.strm.tx_busy == 1u && s_mock_budp_send_cnt == 1 && s_mock_budp_last_len == 128u * 1024u);

    /* P0-2: Stop service while BUDP DMA tx_busy == 1 -> drains via net_poll before freeing slabs! */
    s_mock_budp_drain_on_poll = 1;
    gal_stop_service();
    assert(s_mock_budp_closed_calls == 1);
    assert(s_srv.strm.tx_busy == 0u);
    assert(s_srv.strm.tx_buf[0] == NULL && s_srv.strm.tx_buf[1] == NULL);
    assert(s_mock_net_refcnt == 0);

    /* 6. Non-BUDP client rejected cleanly on GET_ASSET (BUDP-only data plane) */
    assert(gal_start_service(0) == 0);
    on_tcp_accept(0, 0, 103, 0x0A01A8C0u, 40002u);
    put16le(hello_req + 2u, 0u);
    put32le(hello_req + 4u, 0u);
    send_client_frame(103, GAL_CMD_HELLO, 10u, hello_req, sizeof(hello_req));
    mock_drain_jobs(32);

    s_mock_tx_wire_len = 0u;
    send_client_frame(103, GAL_CMD_GET_ASSET, 11u, get_req, sizeof(get_req));
    assert(gal_decode_hdr(s_mock_tx_wire, &ft, &ff, &fr, &fl) && ft == GAL_RSP_ERR &&
           s_mock_tx_wire[GAL_FRAME_HDR_SZ] == GAL_ST_ERR_UNSUP);

    /* 7. Regression: listener_id == conn_id == 0 close MUST drop client, NOT listener! */
    on_tcp_accept(0, 0, 0, 0x0A01A8C0u, 40003u);
    assert(s_srv.listener_id == 0 && s_srv.conn_id == 0);
    on_tcp_ev(0, 0, S5_NET_EV_CLOSED, 0, 0);
    assert(s_srv.listener_id == 0 && s_srv.conn_id == -1);
    on_tcp_accept(0, 0, 1, 0x0A01A8C0u, 40004u);
    assert(s_srv.conn_id == 1);
    s_mock_tx_wire_len = 0u;
    send_client_frame(1, GAL_CMD_HELLO, 12u, hello_req, sizeof(hello_req));
    mock_drain_jobs(32);
    assert(gal_decode_hdr(s_mock_tx_wire, &ft, &ff, &fr, &fl) && ft == GAL_RSP_HELLO && fr == 12u);

    /* 7b. P1-3: Stale listener (before accept) & UDP ID cleared on S5_NET_EV_CLOSED */
    gal_drop_client(0);
    s_srv.listener_has_accepted = 0u;
    on_tcp_ev(0, 0, S5_NET_EV_CLOSED, 0, 0);
    on_disc_udp_ev(0, 20, S5_NET_EV_CLOSED, 0, 0, 0, 0);
    assert(s_srv.listener_id == -1 && s_srv.disc_udp_id == -1);

    /* 8. P0-1: S5_DEINIT_POWER_OFF with open fd must NOT call file_close or sched_del_timer! */
    s_srv.strm.fd = 99u;
    s_srv.strm.fd_open = 1u;
    int close_before = s_mock_file_close_cnt;
    int del_before   = s_mock_sched_del_cnt;
    int free_before  = s_mock_free_cnt;
    gal_on_deinit(0, S5_DEINIT_POWER_OFF);
    assert(s_mock_file_close_cnt == close_before);
    assert(s_mock_sched_del_cnt == del_before);
    assert(s_mock_free_cnt == free_before);
    assert(s_mock_live_cnt > 0);
    assert(s_srv.strm.fd_open == 0u && s_timer == S5_SCHED_INVALID_HANDLE);
    mock_power_off_reclaim_heap();
    assert(s_mock_live_cnt == 0);

    printf("[PASS] 3. Full galios.c runtime: OOM rollback, AP creds, sliced scan, BUDP DMA drain & P0-1 POWER_OFF\n");
}

static int mock_dir_list_delete_suite(const char *path, s5_dir_cb cb, void *ctx) {
    if (s_mock_dir_busy) return -7; /* S5_ERR_BUSY */
    S5DirEntry e;
    memset(&e, 0, sizeof(e));
    if (strcmp(path, "A:\\DCIM") == 0) {
        strcpy(e.name, "100_PANA"); e.attr = S5_DIR_ATTR_DIR; cb(&e, ctx);
        return 1; /* Match s5_dir_list(): returns entry count >= 0 */
    }
    if (strcmp(path, "A:\\DCIM\\100_PANA") == 0) {
        int emitted = 0;
        /* Item 1 (newest): RAW+JPG normal */
        strcpy(e.name, "P1000003.JPG"); e.size = 10000u; e.attr = 0u;
        e.year = 2026; e.month = 12; e.day = 27; e.hour = 10; e.minute = 0; e.second = 3;
        cb(&e, ctx); emitted++;
        strcpy(e.name, "P1000003.RW2"); e.size = 38000u; e.attr = 0u;
        cb(&e, ctx); emitted++;
        /* Item 2: Protected read-only JPG */
        strcpy(e.name, "P1000002.JPG"); e.size = 20000u; e.attr = S5_DIR_ATTR_RDONLY;
        e.year = 2026; e.month = 12; e.day = 27; e.hour = 10; e.minute = 0; e.second = 2;
        cb(&e, ctx); emitted++;
        /* Item 3 (oldest): Normal JPG */
        strcpy(e.name, "P1000001.JPG"); e.size = 30000u; e.attr = 0u;
        e.year = 2026; e.month = 12; e.day = 27; e.hour = 10; e.minute = 0; e.second = 1;
        cb(&e, ctx); emitted++;
        if (s_mock_add_mp4_to_dir) {
            strcpy(e.name, "P1000004.MP4"); e.size = 5000000u; e.attr = 0u;
            e.year = 2026; e.month = 12; e.day = 27; e.hour = 10; e.minute = 1; e.second = 0;
            cb(&e, ctx); emitted++;
        }
        return emitted;
    }
    return -1;
}

static void build_del_req(uint8_t req[GAL_DEL_REQ_WIRE_SZ], uint32_t obj_id, uint8_t slot,
                          uint8_t mask, uint8_t mtype, uint32_t jsz, uint32_t rsz,
                          const char *dir, const char *stem) {
    memset(req, 0, GAL_DEL_REQ_WIRE_SZ);
    put32le(req + 0u, obj_id);
    req[4] = slot;
    req[5] = mask;
    req[6] = mtype;
    put32le(req + 8u, jsz);
    put32le(req + 12u, rsz);
    strncpy((char *)(req + 16u), dir, 8u);
    strncpy((char *)(req + 24u), stem, 16u);
}

static void test_safe_delete(void) {
    uint8_t ft = 0, ff = 0; uint16_t fr = 0; uint32_t fl = 0;
    uint8_t hello_req[8];
    put16le(hello_req, GAL_PROTO_VERSION); put16le(hello_req + 2u, 0u); put32le(hello_req + 4u, 0u);

    /* Verify CAP_DELETE, protected reject, identity guards, partial & full tombstone delete */
    mock_reset_all();
    setup_plugin_api();
    s_api_store.dir_list = mock_dir_list_delete_suite;
    s_mock_unlink_cnt = 0;
    assert(gal_start_service(0) == 0);
    on_tcp_accept(0, 0, 202, 0x0A01A8C0u, 41001u);
    s_mock_tx_wire_len = 0u;
    send_client_frame(202, GAL_CMD_HELLO, 1u, hello_req, sizeof(hello_req));
    mock_drain_jobs(16);
    assert(gal_decode_hdr(s_mock_tx_wire, &ft, &ff, &fr, &fl) && ft == GAL_RSP_HELLO);
    assert((gal_rd_u32le(s_mock_tx_wire + GAL_FRAME_HDR_SZ + 4u) & GAL_CAP_DELETE) != 0u);
    assert(gal_rd_u32le(s_mock_tx_wire + GAL_FRAME_HDR_SZ + 12u) == 3u);

    uint8_t dreq[GAL_DEL_REQ_WIRE_SZ];
    /* Check GAL_ITEM_F_PROTECTED on item 2 (P1000002) */
    uint8_t lreq[8] = { GAL_SLOT_ALL, 0u, 10u, 0u, 0u, 0u, 0u, 0u };
    s_mock_tx_wire_len = 0u;
    send_client_frame(202, GAL_CMD_LIST, 2u, lreq, sizeof(lreq));
    assert(gal_decode_hdr(s_mock_tx_wire, &ft, &ff, &fr, &fl) && ft == GAL_RSP_LIST);
    const uint8_t *lbody = s_mock_tx_wire + GAL_FRAME_HDR_SZ;
    assert(gal_rd_u32le(lbody + 0u) == 3u && gal_rd_u32le(lbody + 8u) == 3u);
    assert((lbody[12u + 1u * GAL_LIST_ENTRY_WIRE_SZ + 21u] & GAL_ITEM_F_PROTECTED) != 0u);

    /* 2a. Protected file MUST be rejected */
    build_del_req(dreq, 2u, 0u, GAL_DEL_MASK_JPG, GAL_MEDIA_JPG, 20000u, 0u, "100_PANA", "P1000002");
    s_mock_tx_wire_len = 0u;
    send_client_frame(202, GAL_CMD_DELETE, 3u, dreq, sizeof(dreq));
    mock_drain_jobs(4);
    assert(gal_decode_hdr(s_mock_tx_wire, &ft, &ff, &fr, &fl) && ft == GAL_RSP_ERR &&
           s_mock_tx_wire[GAL_FRAME_HDR_SZ] == GAL_ST_ERR_PROTECTED);
    assert(s_mock_unlink_cnt == 0);

    /* 2b. Wrong stem, dir, size, slot, and path traversal MUST all be rejected with 0 unlinks */
    build_del_req(dreq, 1u, 0u, GAL_DEL_MASK_JPG, GAL_MEDIA_RAW_JPG, 10000u, 38000u, "100_PANA", "P9999999");
    s_mock_tx_wire_len = 0u; send_client_frame(202, GAL_CMD_DELETE, 4u, dreq, sizeof(dreq)); mock_drain_jobs(4);
    assert(gal_decode_hdr(s_mock_tx_wire, &ft, &ff, &fr, &fl) && ft == GAL_RSP_ERR &&
           s_mock_tx_wire[GAL_FRAME_HDR_SZ] == GAL_ST_ERR_NOT_FOUND && s_mock_unlink_cnt == 0);

    build_del_req(dreq, 1u, 0u, GAL_DEL_MASK_JPG, GAL_MEDIA_RAW_JPG, 99999u, 38000u, "100_PANA", "P1000003");
    s_mock_tx_wire_len = 0u; send_client_frame(202, GAL_CMD_DELETE, 5u, dreq, sizeof(dreq)); mock_drain_jobs(4);
    assert(gal_decode_hdr(s_mock_tx_wire, &ft, &ff, &fr, &fl) && ft == GAL_RSP_ERR &&
           s_mock_tx_wire[GAL_FRAME_HDR_SZ] == GAL_ST_ERR_NOT_FOUND && s_mock_unlink_cnt == 0);

    build_del_req(dreq, 1u, 1u, GAL_DEL_MASK_JPG, GAL_MEDIA_RAW_JPG, 10000u, 38000u, "100_PANA", "P1000003");
    s_mock_tx_wire_len = 0u; send_client_frame(202, GAL_CMD_DELETE, 6u, dreq, sizeof(dreq)); mock_drain_jobs(4);
    assert(gal_decode_hdr(s_mock_tx_wire, &ft, &ff, &fr, &fl) && ft == GAL_RSP_ERR &&
           s_mock_tx_wire[GAL_FRAME_HDR_SZ] == GAL_ST_ERR_NOT_FOUND && s_mock_unlink_cnt == 0);

    build_del_req(dreq, 1u, 0u, GAL_DEL_MASK_JPG, GAL_MEDIA_RAW_JPG, 10000u, 38000u, "../DCIM", "P1000003");
    s_mock_tx_wire_len = 0u; send_client_frame(202, GAL_CMD_DELETE, 7u, dreq, sizeof(dreq)); mock_drain_jobs(4);
    assert(gal_decode_hdr(s_mock_tx_wire, &ft, &ff, &fr, &fl) && ft == GAL_RSP_ERR &&
           s_mock_tx_wire[GAL_FRAME_HDR_SZ] == GAL_ST_ERR_INVAL && s_mock_unlink_cnt == 0);

    /* 2c. Partial delete on RAW+JPG (JPG only -> becomes RAW-only, stays listed!) */
    build_del_req(dreq, 1u, 0u, GAL_DEL_MASK_JPG, GAL_MEDIA_RAW_JPG, 10000u, 38000u, "100_PANA", "P1000003");
    s_mock_tx_wire_len = 0u; send_client_frame(202, GAL_CMD_DELETE, 8u, dreq, sizeof(dreq)); mock_drain_jobs(4);
    assert(gal_decode_hdr(s_mock_tx_wire, &ft, &ff, &fr, &fl) && ft == GAL_RSP_DELETE && fl == GAL_DEL_RSP_WIRE_SZ);
    assert(s_mock_tx_wire[GAL_FRAME_HDR_SZ + 0u] == GAL_ST_OK);
    assert(s_mock_tx_wire[GAL_FRAME_HDR_SZ + 1u] == GAL_DEL_MASK_JPG);
    assert(s_mock_tx_wire[GAL_FRAME_HDR_SZ + 2u] == GAL_MEDIA_RAW);
    assert(s_mock_unlink_cnt == 1 && strcmp(s_mock_unlinked[0], "A:\\DCIM\\100_PANA\\P1000003.JPG") == 0);

    /* 2d. Delete remaining RAW -> tombstones item 1; item 2 & 3 keep stable obj_ids! */
    build_del_req(dreq, 1u, 0u, GAL_DEL_MASK_RAW, GAL_MEDIA_RAW, 0u, 38000u, "100_PANA", "P1000003");
    s_mock_tx_wire_len = 0u; send_client_frame(202, GAL_CMD_DELETE, 9u, dreq, sizeof(dreq)); mock_drain_jobs(4);
    assert(gal_decode_hdr(s_mock_tx_wire, &ft, &ff, &fr, &fl) && ft == GAL_RSP_DELETE);
    assert(s_mock_tx_wire[GAL_FRAME_HDR_SZ + 2u] == 0u);
    assert(s_mock_unlink_cnt == 2 && strcmp(s_mock_unlinked[1], "A:\\DCIM\\100_PANA\\P1000003.RW2") == 0);

    /* LIST now returns 2 live items with obj_ids 2 and 3 (ZERO shift!) */
    s_mock_tx_wire_len = 0u; send_client_frame(202, GAL_CMD_LIST, 10u, lreq, sizeof(lreq));
    lbody = s_mock_tx_wire + GAL_FRAME_HDR_SZ;
    assert(gal_rd_u32le(lbody + 0u) == 2u && gal_rd_u32le(lbody + 8u) == 2u);
    assert(gal_rd_u32le(lbody + 12u + 0u * GAL_LIST_ENTRY_WIRE_SZ) == 2u);
    assert(gal_rd_u32le(lbody + 12u + 1u * GAL_LIST_ENTRY_WIRE_SZ) == 3u);

    /* Deleting tombstoned obj_id 1 again returns NOT_FOUND */
    build_del_req(dreq, 1u, 0u, GAL_DEL_MASK_RAW, GAL_MEDIA_RAW, 0u, 38000u, "100_PANA", "P1000003");
    s_mock_tx_wire_len = 0u; send_client_frame(202, GAL_CMD_DELETE, 11u, dreq, sizeof(dreq)); mock_drain_jobs(4);
    assert(s_mock_tx_wire[GAL_FRAME_HDR_SZ] == GAL_ST_ERR_NOT_FOUND && s_mock_unlink_cnt == 2);

    /* Deleting normal item 3 succeeds */
    build_del_req(dreq, 3u, 0u, GAL_DEL_MASK_JPG | GAL_DEL_MASK_RAW, GAL_MEDIA_JPG, 30000u, 0u, "100_PANA", "P1000001");
    s_mock_tx_wire_len = 0u; send_client_frame(202, GAL_CMD_DELETE, 12u, dreq, sizeof(dreq)); mock_drain_jobs(4);
    assert(gal_decode_hdr(s_mock_tx_wire, &ft, &ff, &fr, &fl) && ft == GAL_RSP_DELETE);
    assert(s_mock_unlink_cnt == 3 && strcmp(s_mock_unlinked[2], "A:\\DCIM\\100_PANA\\P1000001.JPG") == 0);
    assert(gal_store_live_count(&s_store, 0u) == 1u);

    /* P2-9: Requesting GAL_DEL_MASK_RAW on JPG-only item returns NOT_FOUND (not IO) */
    s_store.slots[0].items[1].flags &= (uint8_t)~GAL_ITEM_F_PROTECTED;
    build_del_req(dreq, 2u, 0u, GAL_DEL_MASK_RAW, GAL_MEDIA_JPG, 20000u, 0u, "100_PANA", "P1000002");
    s_mock_tx_wire_len = 0u; send_client_frame(202, GAL_CMD_DELETE, 13u, dreq, sizeof(dreq)); mock_drain_jobs(4);
    assert(gal_decode_hdr(s_mock_tx_wire, &ft, &ff, &fr, &fl) && ft == GAL_RSP_ERR &&
           s_mock_tx_wire[GAL_FRAME_HDR_SZ] == GAL_ST_ERR_NOT_FOUND && s_mock_unlink_cnt == 3);

    /* P1-4: Deleting from unscanned slot returns NOT_FOUND immediately without triggering scan */
    build_del_req(dreq, 100001u, 1u, GAL_DEL_MASK_JPG, GAL_MEDIA_JPG, 1000u, 0u, "100_PANA", "P2000001");
    s_mock_tx_wire_len = 0u; send_client_frame(202, GAL_CMD_DELETE, 14u, dreq, sizeof(dreq)); mock_drain_jobs(4);
    assert(gal_decode_hdr(s_mock_tx_wire, &ft, &ff, &fr, &fl) && ft == GAL_RSP_ERR &&
           s_mock_tx_wire[GAL_FRAME_HDR_SZ] == GAL_ST_ERR_NOT_FOUND && s_mock_unlink_cnt == 3);

    /* P1-1: Video delete with GAL_DEL_MASK_RAW ONLY MUST return INVAL and NOT unlink video */
    gal_stop_service();
    mock_reset_all();
    setup_plugin_api();
    s_mock_add_mp4_to_dir = 1;
    s_api_store.dir_list = mock_dir_list_delete_suite;
    assert(gal_start_service(0) == 0);
    on_tcp_accept(0, 0, 203, 0x0A01A8C0u, 41002u);
    send_client_frame(203, GAL_CMD_HELLO, 1u, hello_req, sizeof(hello_req));
    mock_drain_jobs(16);
    /* P1000004.MP4 is newest -> obj_id = 1 */
    build_del_req(dreq, 1u, 0u, GAL_DEL_MASK_RAW, GAL_MEDIA_MP4, 5000000u, 0u, "100_PANA", "P1000004");
    s_mock_tx_wire_len = 0u; send_client_frame(203, GAL_CMD_DELETE, 2u, dreq, sizeof(dreq)); mock_drain_jobs(4);
    assert(gal_decode_hdr(s_mock_tx_wire, &ft, &ff, &fr, &fl) && ft == GAL_RSP_ERR &&
           s_mock_tx_wire[GAL_FRAME_HDR_SZ] == GAL_ST_ERR_INVAL && s_mock_unlink_cnt == 0);

    gal_stop_service();
    printf("[PASS] 4. Safe delete: CAP_DELETE, RDONLY guard, 6-field/traversal reject, video mask guard, unscanned no-scan & tombstone obj_id stability\n");
}

static void test_live_sync(void) {
    uint8_t ft = 0, ff = 0; uint16_t fr = 0; uint32_t fl = 0;
    uint8_t hello_req[8];
    put16le(hello_req, GAL_PROTO_VERSION); put16le(hello_req + 2u, 0u); put32le(hello_req + 4u, 0u);

    mock_reset_all();
    setup_plugin_api();
    memset(&s_mock_photo_spec, 0, sizeof(s_mock_photo_spec));
    s_mock_photo_reg_cnt = 0;
    s_mock_photo_unreg_cnt = 0;
    s_mock_add_mp4_to_dir = 0;
    s_api_store.dir_list = mock_dir_list_delete_suite;

    assert(gal_start_service(0) == 0);
    assert(s_mock_photo_reg_cnt == 1);
    assert(s_mock_photo_spec.process == 0);
    assert((s_mock_photo_spec.flags & S5_PHOTO_FLAG_NO_DAG_SERIAL) != 0u);
    assert(s_mock_photo_spec.on_exif != 0);

    on_tcp_accept(0, 0, 301, 0x0A01A8C0u, 42000u);
    s_mock_tx_wire_len = 0u;
    send_client_frame(301, GAL_CMD_HELLO, 1u, hello_req, sizeof(hello_req));
    mock_drain_jobs(16);
    assert(gal_decode_hdr(s_mock_tx_wire, &ft, &ff, &fr, &fl) && ft == GAL_RSP_HELLO);
    assert((gal_rd_u32le(s_mock_tx_wire + GAL_FRAME_HDR_SZ + 4u) & GAL_CAP_LIVE_SYNC) != 0u);
    assert(s_store.slots[0].quick_sig_valid == 1u);
    assert(s_store.slots[0].quick_root_valid == 1u && s_store.slots[0].quick_dir_valid[0] == 1u);

    /* Initial poll status: change_seq=0, flags=0 */
    s_mock_tx_wire_len = 0u;
    send_client_frame(301, GAL_CMD_POLL_STATUS, 2u, 0, 0u);
    assert(gal_decode_hdr(s_mock_tx_wire, &ft, &ff, &fr, &fl) && ft == GAL_RSP_STATUS && fl == GAL_STATUS_RSP_WIRE_SZ);
    assert(gal_rd_u32le(s_mock_tx_wire + GAL_FRAME_HDR_SZ + 0u) == 0u);
    assert(gal_rd_u32le(s_mock_tx_wire + GAL_FRAME_HDR_SZ + 4u) == 3u);
    assert(gal_rd_u32le(s_mock_tx_wire + GAL_FRAME_HDR_SZ + 12u) == 0u);

    /* P1-3: shot_ms slightly ahead of timer's captured now_ms MUST NOT underflow and trigger early! */
    char note[S5_PHOTO_EXIF_NOTE_MAX]; note[0] = 'X'; note[1] = '\0';
    s_mock_tick_ms += 10u;
    s_mock_photo_spec.on_exif(s_mock_photo_spec.ctx, note, sizeof(note));
    assert(note[0] == '\0');
    gal_timer_cb(0, s_mock_tick_ms - 5u);
    assert(s_srv.change_seq == 0u);
    s_mock_tick_ms += 400u;
    gal_timer_cb(0, s_mock_tick_ms);
    s_mock_tx_wire_len = 0u;
    send_client_frame(301, GAL_CMD_POLL_STATUS, 3u, 0, 0u);
    assert(gal_rd_u32le(s_mock_tx_wire + GAL_FRAME_HDR_SZ + 0u) == 0u);
    assert((gal_rd_u32le(s_mock_tx_wire + GAL_FRAME_HDR_SZ + 12u) & GAL_STAT_F_SHOT_SETTLING) != 0u);

    /* P2-6: probe_due_ms wrap to 0u at (0x100000000 - GAL_PROBE_AFTER_SHOT_MS) MUST still arm follow-up probes */
    s_srv.last_shot_ms = (0u - GAL_PROBE_AFTER_SHOT_MS) - 1000u;
    s_mock_tick_ms     = (0u - GAL_PROBE_AFTER_SHOT_MS);
    gal_timer_cb(0, s_mock_tick_ms);
    assert(s_srv.change_seq == 1u && s_srv.probe_due_armed == 1u &&
           s_srv.probe_due_ms == 0u && s_srv.probe_post_shot_left == 3u);
    s_mock_tick_ms = 500u;
    s_srv.probe_last_ms = s_mock_tick_ms;

    /* P1-2: Transient S5_ERR_BUSY (-7) during probe MUST NOT poison baseline or bump change_seq! */
    s_mock_dir_busy = 1;
    s_mock_tick_ms += GAL_PROBE_INTERVAL_MS + 500u;
    gal_timer_cb(0, s_mock_tick_ms);
    mock_drain_jobs(8);
    assert(s_srv.change_seq == 1u);
    s_mock_dir_busy = 0;
    s_mock_wifi_up  = 1;
    s_mock_ipv4_be  = 0x2D01A8C0u;

    /* New file finishes flushing after shot -> first post-shot probe directly checks hot newest dir (100_PANA)! */
    s_mock_add_mp4_to_dir = 1;
    s_srv.probe_post_shot_left = 3u;
    s_srv.probe_due_ms         = s_mock_tick_ms;
    s_srv.probe_due_armed      = 1u;
    gal_timer_cb(0, s_mock_tick_ms);
    mock_drain_jobs(8);
    assert(s_srv.change_seq == 2u);
    assert(s_srv.probe_post_shot_left == 2u && s_srv.probe_due_armed == 1u);
    assert(s_store.slots[0].item_count == 3u); /* Read-only: zero obj_id shift! */

    /* P1-5: Shot arriving mid-async-scan MUST NOT be swallowed when scan finishes! */
    uint8_t lreq[8] = { GAL_SLOT_ALL, 1u, 10u, 0u, 0u, 0u, 0u, 0u };
    send_client_frame(301, GAL_CMD_LIST, 5u, lreq, sizeof(lreq));
    assert(s_srv.scan_active == 1u);
    s_mock_photo_spec.on_exif(s_mock_photo_spec.ctx, note, sizeof(note));
    mock_drain_jobs(16);
    assert(s_srv.scan_active == 0u);
    assert(__atomic_load_n(&s_srv.shot_seq, __ATOMIC_ACQUIRE) != s_srv.last_notified_shot_seq);

    /* Normal stop unregisters observer; POWER_OFF skips unregister (P0-1) */
    gal_stop_service();
    assert(s_mock_photo_unreg_cnt == 1);
    s_photo_h = 1;
    gal_on_deinit(0, S5_DEINIT_POWER_OFF);
    assert(s_mock_photo_unreg_cnt == 1 && s_photo_h == S5_PHOTO_INVALID_HANDLE);

    s_mock_add_mp4_to_dir = 0;
    printf("[PASS] 5. Live sync: zero-overhead observer, wrap-safe debounce, BUSY-safe single-dir probe, mid-scan shot safety & POWER_OFF guard\n");
}

static void test_galios_svc(void) {
    mock_reset_all();
    setup_plugin_api();
    s_mock_wifi_up = 1;
    s_mock_ipv4_be = 0x0136A8C0u; /* 192.168.54.1 */

    assert(s_galios_svc.version == S5_GALIOS_SVC_VER);
    assert(s_galios_svc.struct_size == (uint32_t)sizeof(S5GaliosSvc));

    /* Start 5G AP + High-Speed passed directly in MODE_AP flags (BUG-2 fix)
     * Session-only: persisted s_enable MUST stay 0 so BLE never pollutes boot KV! */
    assert(s_galios_svc.remote_start(5u, 1u) == 0);
    assert(s_enable == 0 && s_running == 1u &&
           s_ap_en == 1 && s_srv.ap_started == 1u && s_srv.ap_channel == 36u);
    assert(s_srv.perf_boosted == 1u);
    assert(s_mock_wifi_last_mode == S5_NET_WIFI_MODE_AP && s_mock_wifi_last_ch == 36u &&
           (s_mock_wifi_last_flags & S5_NET_WIFI_F_HIGH_SPEED) != 0u);

    S5GaliosWifiInfo info;
    assert(s_galios_svc.get_wifi_info(&info) == 0);
    assert((info.flags & (S5_GAL_WIFI_F_RUNNING | S5_GAL_WIFI_F_AP_ACTIVE |
                          S5_GAL_WIFI_F_HIGH_SPEED | S5_GAL_WIFI_F_WIFI_UP)) ==
           (S5_GAL_WIFI_F_RUNNING | S5_GAL_WIFI_F_AP_ACTIVE |
            S5_GAL_WIFI_F_HIGH_SPEED | S5_GAL_WIFI_F_WIFI_UP));
    assert(info.tcp_port == GAL_TCP_PORT_DEFAULT);
    assert(info.band == 5u && info.channel == 36u);
    assert(info.ipv4_be == 0x0136A8C0u);
    assert(strncmp(info.ssid, "Luminol-S5-", 11u) == 0 && strlen(info.psk) == 10u);

    /* Band switch 5G -> 2.4G with high_speed=1 preserves S5_NET_WIFI_F_HIGH_SPEED on MODE_AP (BUG-2) */
    uint32_t calls_before = s_mock_wifi_ctrl_calls;
    assert(s_galios_svc.remote_start(2u, 1u) == 0);
    assert(s_mock_wifi_ctrl_calls == calls_before + 1u); /* Single MODE_AP, no redundant MODE_STOP */
    assert(s_enable == 0 && s_srv.ap_started == 1u && s_srv.ap_channel == 6u && s_srv.perf_boosted == 1u);
    assert(s_mock_wifi_last_mode == S5_NET_WIFI_MODE_AP && s_mock_wifi_last_ch == 6u &&
           (s_mock_wifi_last_flags & S5_NET_WIFI_F_HIGH_SPEED) != 0u);

    /* Same-channel high_speed=0 clears perf_boosted cleanly */
    assert(s_galios_svc.remote_start(2u, 0u) == 0);
    assert(s_srv.ap_started == 1u && s_srv.ap_channel == 6u && s_srv.perf_boosted == 0u);
    assert(s_galios_svc.get_wifi_info(&info) == 0 && info.band == 2u && info.channel == 6u);

    /* Stop AP + service */
    assert(s_galios_svc.remote_stop(1u) == 0);
    assert(s_enable == 0 && s_running == 0u &&
           s_ap_en == 0 && s_srv.ap_started == 0u && s_srv.perf_boosted == 0u);
    assert(s_galios_svc.get_wifi_info(&info) == 0);
    assert((info.flags & (S5_GAL_WIFI_F_RUNNING | S5_GAL_WIFI_F_AP_ACTIVE)) == 0u);
    assert(info.tcp_port == 0u && info.psk[0] == '\0');

    /* BUG-3: Failed AP start rolls back freshly started service cleanly (0 heap/timer leak) */
    s_mock_wifi_ctrl_rc = S5_NET_ERR_BUSY;
    assert(s_galios_svc.remote_start(5u, 1u) == S5_NET_ERR_BUSY);
    assert(s_enable == 0 && s_ap_en == 0 && s_running == 0u && s_srv.ap_started == 0u);
    s_mock_wifi_ctrl_rc = S5_NET_OK;

    /* Explicit BLE 5G AP request while STA LAN was up -> MUST switch to camera's own 5G AP
     * and wait until ap0 (not stale wlan0 IP) is up before reporting WIFI_UP! */
    s_mock_wifi_up = 1;
    s_mock_ipv4_be = 0x2D01A8C0u; /* stale wlan0 192.168.1.45 */
    assert(s_galios_svc.remote_start(5u, 1u) == 0);
    assert(s_enable == 0 && s_running == 1u && s_ap_en == 1 && s_srv.ap_started == 1u);
    assert(s_galios_svc.get_wifi_info(&info) == 0);
    assert((info.flags & S5_GAL_WIFI_F_WIFI_UP) == 0u && info.ipv4_be == 0u); /* stale wlan0 ignored */
    s_mock_ipv4_be = 0x0136A8C0u; /* ap0 192.168.54.1 now up */
    assert(s_galios_svc.get_wifi_info(&info) == 0);
    assert((info.flags & (S5_GAL_WIFI_F_RUNNING | S5_GAL_WIFI_F_AP_ACTIVE | S5_GAL_WIFI_F_WIFI_UP)) ==
           (S5_GAL_WIFI_F_RUNNING | S5_GAL_WIFI_F_AP_ACTIVE | S5_GAL_WIFI_F_WIFI_UP));
    assert(info.ipv4_be == 0x0136A8C0u && info.band == 5u && info.channel == 36u &&
           strncmp(info.ssid, "Luminol-S5-", 11u) == 0 && strlen(info.psk) == 10u);

    /* UI disable cleanly stops a BLE-started session too */
    s_boot_ready = 1u;
    ui_set_en(0, 0);
    assert(s_running == 0u && s_ap_en == 0);

    printf("[PASS] 6. S5GaliosSvc: session-only remote 5G/2.4G AP, STA->AP switch, band-switch HS, BUSY rollback & clean stop\n");
}

static uint8_t s_mock_ble_ep_reg = 0u, s_mock_ble_act = 0u;
static int     s_mock_ble_rc     = 0;
static int mock_ble_reg(uint8_t ep, const S5BleEpOps *ops, void *ctx) {
    (void)ops; (void)ctx;
    if (ep != S5_BLE_EP_GALLERY) return -1;
    s_mock_ble_ep_reg = 1u;
    return 0;
}
static int mock_ble_unreg(uint8_t ep) {
    if (ep == S5_BLE_EP_GALLERY) s_mock_ble_ep_reg = 0u;
    return 0;
}
static int mock_ble_set_act(uint8_t ep, int active) {
    if (ep != S5_BLE_EP_GALLERY) return -1;
    if (active && s_mock_ble_rc != 0) return s_mock_ble_rc;
    s_mock_ble_act = active ? 1u : 0u;
    return 0;
}
static const S5BleBusSvc k_mock_ble_bus = {
    .version       = S5_BLE_BUS_SVC_VER,
    .struct_size   = (uint32_t)sizeof(S5BleBusSvc),
    .register_ep   = mock_ble_reg,
    .unregister_ep = mock_ble_unreg,
    .set_active    = mock_ble_set_act,
};

static void test_galios_ble_standalone(void) {
    s_ble_bus = &k_mock_ble_bus;
    s_ble_ep_reg = 0u; s_ble_active = 0u; s_ble_en = 0; s_boot_ready = 1u;
    s_mock_ble_ep_reg = 0u; s_mock_ble_act = 0u; s_mock_ble_rc = 0;

    /* Standalone enable works with ZERO geotag dependency (registered during on_register) */
    s_ble_ep_reg = 1u; s_mock_ble_ep_reg = 1u;
    ui_set_ble(0, 1);
    assert(s_ble_en == 1 && s_mock_ble_ep_reg == 1u && s_mock_ble_act == 1u && s_ble_active == 1u);

    /* Disable releases BLE Bus cleanly */
    ui_set_ble(0, 0);
    assert(s_ble_en == 0 && s_mock_ble_act == 0u && s_ble_active == 0u);

    /* Exclusive lease BUSY rolls back UI toggle cleanly */
    s_mock_ble_rc = S5_NET_ERR_BUSY;
    ui_set_ble(0, 1);
    assert(s_ble_en == 0 && s_mock_ble_act == 0u && s_ble_active == 0u);

    /* Unexpected BUS_STOPPED event auto-fuses toggle */
    s_mock_ble_rc = 0;
    ui_set_ble(0, 1);
    assert(s_ble_en == 1 && s_ble_active == 1u);
    gal_ble_on_link(0, S5_BLE_EV_BUS_STOPPED, 0u);
    assert(s_ble_en == 0 && s_ble_active == 0u);

    s_ble_bus = 0; s_ble_ep_reg = 0u; s_ble_active = 0u;
    printf("[PASS] 7. galios standalone BLE Remote AP toggle, BUSY rollback & BUS_STOPPED fuse\n");
}

static void test_galios_wifi_and_client_recovery(void) {
    mock_reset_all();
    setup_plugin_api();
    s_mock_wifi_up = 1;
    s_mock_ipv4_be = 0x0136A8C0u; /* ap0 192.168.54.1 */
    assert(gal_start_service(0) == 0);
    s_srv.listener_id = 0;
    s_srv.disc_udp_id = 20;
    s_srv.budp_id     = 30;
    s_srv.budp_opened = 1u;

    /* 1. AP state reconciliation when ap0 -> wlan0 switch happens externally (2s settle + 2 down ticks) */
    assert(gal_apply_ap_ch(1, 36u, 1) == 0);
    s_ap_en = 1;
    assert(s_srv.perf_boosted == 1u);
    s_mock_tick_ms += 2500u;
    gal_timer_cb(0, s_mock_tick_ms); /* Marks ap_seen_up = 1 after settle */
    assert(s_srv.ap_started == 1u && s_srv.ap_seen_up == 1u);

    /* 1B. 5G -> 2.4G band switch survives transient ap0 down during settle window */
    assert(gal_apply_ap_ch(1, 6u, 1) == 0);
    s_mock_wifi_up = 0; s_mock_ipv4_be = 0u;
    gal_timer_cb(0, s_mock_tick_ms + 500u); /* old ap0 torn down during <2s settle */
    assert(s_srv.ap_started == 1u && s_srv.ap_channel == 6u && s_ap_en == 1);
    s_mock_wifi_up = 1; s_mock_ipv4_be = 0x0136A8C0u;
    s_mock_tick_ms += 2500u;
    gal_timer_cb(0, s_mock_tick_ms); /* new ap0 settled */
    assert(s_srv.ap_started == 1u && s_srv.ap_seen_up == 1u);

    /* External wlan0 replaces ap0 -> cleared after 2 down ticks AND resets perf_boosted */
    s_mock_ipv4_be = 0x2D01A8C0u;
    gal_timer_cb(0, s_mock_tick_ms + 500u);
    assert(s_srv.ap_started == 1u); /* 1st tick tolerated */
    gal_timer_cb(0, s_mock_tick_ms + 1000u);
    assert(s_srv.ap_started == 0u && s_ap_en == 0 && s_srv.ap_channel == 0u && s_srv.perf_boosted == 0u);

    /* 2. Client dropped on IPv4 change */
    s_mock_tcp_closed_last = -1;
    on_tcp_accept(0, 0, 1, 0x0236A8C0u, 50001u);
    assert(s_srv.conn_id == 1 && s_srv.conn_ipv4_be == 0x2D01A8C0u);
    s_mock_ipv4_be = 0x0136A8C0u;
    gal_timer_cb(0, s_mock_tick_ms + 1500u);
    assert(s_srv.conn_id == -1 && s_mock_tcp_closed_last == 1);

    /* 3. Client dropped after 2 consecutive Wi-Fi down ticks */
    s_mock_tcp_closed_last = -1;
    on_tcp_accept(0, 0, 2, 0x0236A8C0u, 50002u);
    s_mock_wifi_up = 0;
    gal_timer_cb(0, s_mock_tick_ms + 2000u);
    assert(s_srv.conn_id == 2); /* 1st tick tolerated */
    gal_timer_cb(0, s_mock_tick_ms + 2500u);
    assert(s_srv.conn_id == -1 && s_mock_tcp_closed_last == 2);

    /* 4. Idle ghost client dropped after GAL_CLIENT_IDLE_TIMEOUT_MS (including ASSET_WAIT & THUMB_READY) */
    s_mock_wifi_up = 1;
    s_mock_ipv4_be = 0x0136A8C0u;
    s_mock_tcp_closed_last = -1;
    on_tcp_accept(0, 0, 3, 0x0236A8C0u, 50003u);
    s_srv.last_activity_ms = s_mock_tick_ms;
    gal_timer_cb(0, s_mock_tick_ms + GAL_CLIENT_IDLE_TIMEOUT_MS - 1000u);
    assert(s_srv.conn_id == 3);
    s_srv.strm.mode = GAL_STREAM_ASSET_WAIT;
    s_srv.strm.tx_busy = 0u;
    s_srv.strm.preread_active = 0u;
    gal_timer_cb(0, s_mock_tick_ms + GAL_CLIENT_IDLE_TIMEOUT_MS + 100u);
    assert(s_srv.conn_id == -1 && s_mock_tcp_closed_last == 3);

    /* 5. New client connection cleanly replaces previous connection */
    s_mock_tcp_closed_last = -1;
    on_tcp_accept(0, 0, 4, 0x0236A8C0u, 50004u);
    on_tcp_accept(0, 0, 5, 0x0336A8C0u, 50005u);
    assert(s_srv.conn_id == 5 && s_mock_tcp_closed_last == 4);

    gal_stop_service();
    assert(s_mock_tcp_closed_last == 5);
    printf("[PASS] 8. galios AP reconciliation, IP-switch/down client drop & idle ghost watchdog\n");
}

static int s_mock_pwr_rc = S5_PWR_OK;
static uint8_t s_mock_pwr_in_stb = 0u;
static int s_mock_pwr_sleep_cnt = 0;
static int s_mock_pwr_wake_cnt = 0;
static uint32_t s_mock_pwr_last_flags = 0u;
static int mock_pwr_sleep(uint32_t mode, uint32_t flags) {
    (void)mode;
    s_mock_pwr_last_flags = flags;
    s_mock_pwr_sleep_cnt++;
    if (s_mock_pwr_rc == S5_PWR_OK) s_mock_pwr_in_stb = 1u;
    return s_mock_pwr_rc;
}
static int mock_pwr_wake(void) {
    s_mock_pwr_wake_cnt++;
    if (s_mock_pwr_rc == S5_PWR_OK) s_mock_pwr_in_stb = 0u;
    return s_mock_pwr_rc;
}
static int mock_pwr_get_state(S5PwrState *out) {
    out->in_standby = s_mock_pwr_in_stb; out->eco_state = s_mock_pwr_in_stb ? 2u : 1u; out->can_standby = 1u; out->reserved = 0u;
    return S5_PWR_OK;
}
static const S5SysSvc s_mock_sys_pwr = {
    .version = 4u,
    .struct_size = (uint32_t)sizeof(S5SysSvc),
    .pwr_sleep = mock_pwr_sleep,
    .pwr_wake_standby = mock_pwr_wake,
    .pwr_get_state = mock_pwr_get_state,
};

static void test_galios_standby(void) {
    mock_reset_all();
    setup_plugin_api();
    s_mock_pwr_rc = S5_PWR_OK; s_mock_pwr_in_stb = 0u;
    s_mock_pwr_sleep_cnt = 0; s_mock_pwr_wake_cnt = 0; s_mock_pwr_last_flags = 0u;
    s_sys_pwr = 0;
    assert(gal_has_standby_api() == 0);
    assert(gal_start_service(0) == 0);
    on_tcp_accept(0, 0, 1, 0x0236A8C0u, 50001u);
    s_srv.client_hello = 1u;

    /* Unsupported when s_sys_pwr == NULL */
    uint8_t req_on[4] = { 1u, 0u, 0u, 0u };
    s_mock_tx_wire_len = 0u;
    gal_handle_set_standby(7u, req_on, sizeof(req_on));
    assert(s_mock_tx_wire_len == GAL_FRAME_HDR_SZ + 4u && s_mock_tx_wire[GAL_FRAME_HDR_SZ] == GAL_ST_ERR_UNSUP);

    /* Bind v4 power service */
    s_sys_pwr = &s_mock_sys_pwr;
    assert(gal_has_standby_api() == 1);

    s_mock_tx_wire_len = 0u;
    gal_handle_set_standby(8u, req_on, sizeof(req_on));
    assert(s_mock_pwr_sleep_cnt == 1 && s_srv.standby_owned == 1u && s_mock_pwr_in_stb == 1u);
    assert(s_mock_pwr_last_flags == (S5_PWR_F_CLOSE_UI | S5_PWR_F_ALLOW_NON_LV));
    assert(s_mock_tx_wire[GAL_FRAME_HDR_SZ] == GAL_ST_OK && s_mock_tx_wire[GAL_FRAME_HDR_SZ + 1u] == 1u);

    /* Status reports GAL_STAT_F_STANDBY */
    s_mock_tx_wire_len = 0u;
    gal_handle_poll_status(9u);
    assert((gal_rd_u32le(s_mock_tx_wire + GAL_FRAME_HDR_SZ + 12u) & GAL_STAT_F_STANDBY) != 0u);

    /* Error mapping: UI_OPEN / INVAL */
    s_mock_pwr_rc = S5_PWR_ERR_UI_OPEN;
    s_mock_tx_wire_len = 0u;
    gal_handle_set_standby(10u, req_on, sizeof(req_on));
    assert(s_mock_tx_wire[GAL_FRAME_HDR_SZ] == GAL_ST_ERR_BUSY && s_mock_tx_wire[GAL_FRAME_HDR_SZ + 2u] == 3u);
    s_mock_pwr_rc = S5_PWR_ERR_INVAL;
    s_mock_tx_wire_len = 0u;
    gal_handle_set_standby(11u, req_on, sizeof(req_on));
    assert(s_mock_tx_wire[GAL_FRAME_HDR_SZ] == GAL_ST_ERR_INVAL && s_mock_tx_wire[GAL_FRAME_HDR_SZ + 2u] == 1u);

    /* Stop service wakes standby owned by galios */
    s_mock_pwr_rc = S5_PWR_OK;
    gal_stop_service();
    assert(s_mock_pwr_wake_cnt == 1 && s_srv.standby_owned == 0u && s_mock_pwr_in_stb == 0u);
    s_sys_pwr = 0;
    printf("[PASS] 9. galios standby API, error mapping & stop-wake\n");
}

static void test_galios_cancel_xfer_gap(void) {
    mock_reset_all();
    setup_plugin_api();
    assert(gal_start_service(0) == 0);
    s_srv.next_xfer_id = 10u;
    gal_handle_cancel(1u);
    assert(s_srv.next_xfer_id >= 14u);
    /* Verify wraparound near UINT32_MAX skips 0 cleanly */
    s_srv.next_xfer_id = 0xFFFFFFFEu;
    gal_handle_cancel(2u);
    assert(s_srv.next_xfer_id >= 2u && s_srv.next_xfer_id < 16u);
    gal_stop_service();
    printf("[PASS] 10. gal_handle_cancel advances next_xfer_id gap & skips 0\n");
}

int main(void) {
    test_proto_and_exif();
    test_rw2_and_fuzz();
    test_plugin_runtime_and_security();
    test_safe_delete();
    test_live_sync();
    test_galios_svc();
    test_galios_ble_standalone();
    test_galios_wifi_and_client_recovery();
    test_galios_standby();
    test_galios_cancel_xfer_gap();
    assert(s_mock_live_cnt == 0);
    printf("ALL GALIOS HOST TESTS PASSED!\n");
    return 0;
}
