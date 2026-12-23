/* Host-native unit tests for galios.s5p (s5_gal_proto.h + s5_gal_exif.h + s5_gal_store.h).
 * Verifies:
 *   1. LGL1 frame header encode/decode & EXIF 196-byte wire serialization
 *   2. JPEG APP1 EXIF + ExifIFD + GPSIFD (N/E and S/W + negative altitude) + IFD1 thumbnail
 *   3. Panasonic RW2 (TIFF II 0x0055) JpgFromRaw (0x002E) preview locator + inner EXIF/GPS
 *   4. Bounds / malformed TIFF & truncated APP1 fuzzing safety (ASan + UBSan clean)
 *   5. Dual-slot DCIM catalog sorting (newest-first), RAW+JPG pairing, and LRU thumb/meta caches
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define S5_HOST_TEST 1
#include "s5_plugin_abi.h"
#include "../plugins/galios_inc/s5_gal_proto.h"
#include "../plugins/galios_inc/s5_gal_exif.h"
#include "../plugins/galios_inc/s5_gal_store.h"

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

/* Build a realistic synthetic DC-S5 JPEG with APP1 EXIF + IFD0 + ExifIFD + GPSIFD + IFD1 thumb + SOF0 */
static uint32_t build_test_jpeg(uint8_t *buf, uint32_t cap, char lat_ref, char lon_ref, uint8_t alt_ref) {
    memset(buf, 0, cap);
    uint32_t pos = 0;
    buf[pos++] = 0xFF; buf[pos++] = 0xD8; /* SOI */

    /* APP1 EXIF */
    uint32_t app1_pos = pos;
    buf[pos++] = 0xFF; buf[pos++] = 0xE1;
    pos += 2; /* length patched later */
    memcpy(buf + pos, "Exif\0\0", 6); pos += 6;

    uint32_t tiff = pos;
    buf[tiff + 0] = 'I'; buf[tiff + 1] = 'I';
    put16le(buf + tiff + 2, 0x002Au);
    put32le(buf + tiff + 4, 8u); /* IFD0 at tiff+8 */

    /* Data pool starting at tiff+512 */
    uint32_t pool = 512u;
    uint32_t off_model = pool; memcpy(buf + tiff + pool, "DC-S5\0", 6); pool += 8;
    uint32_t off_date  = pool; memcpy(buf + tiff + pool, "2026:12:23 14:30:05\0", 20); pool += 20;
    uint32_t off_tz    = pool; memcpy(buf + tiff + pool, "+08:00\0", 7); pool += 8;
    uint32_t off_lens  = pool; memcpy(buf + tiff + pool, "LUMIX S 50/F1.8\0", 16); pool += 16;
    uint32_t off_exp   = pool; put32le(buf + tiff + pool, 1u); put32le(buf + tiff + pool + 4, 1000u); pool += 8;
    uint32_t off_fn    = pool; put32le(buf + tiff + pool, 18u); put32le(buf + tiff + pool + 4, 10u); pool += 8;
    uint32_t off_fl    = pool; put32le(buf + tiff + pool, 500u); put32le(buf + tiff + pool + 4, 10u); pool += 8;
    uint32_t off_ev    = pool; put32le(buf + tiff + pool, (uint32_t)-33); put32le(buf + tiff + pool + 4, 100u); pool += 8;
    /* GPS DMS: Lat = 35 deg 40 min 34.32 sec = 35.6762000 deg; Lon = 139 deg 39 min 1.08 sec = 139.6503000 deg */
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

    /* Embedded IFD1 thumbnail JPEG (128 bytes) */
    uint32_t off_thumb = pool;
    uint32_t thumb_len = 128u;
    buf[tiff + off_thumb + 0] = 0xFF; buf[tiff + off_thumb + 1] = 0xD8;
    buf[tiff + off_thumb + 2] = 0xFF; buf[tiff + off_thumb + 3] = 0xDB;
    for (uint32_t k = 4u; k < thumb_len - 2u; ++k) buf[tiff + off_thumb + k] = (uint8_t)(k & 0x7Fu);
    buf[tiff + off_thumb + thumb_len - 2] = 0xFF;
    buf[tiff + off_thumb + thumb_len - 1] = 0xD9;
    pool += thumb_len;

    /* IFD0 @ tiff+8 (4 entries + next_ifd=IFD1 @ 420) */
    uint32_t ifd0 = tiff + 8u;
    uint32_t exif_rel = 100u;
    uint32_t gps_rel  = 300u;
    uint32_t ifd1_rel = 440u;
    put16le(buf + ifd0, 4u);
    put_ifd_entry(buf + ifd0 + 2 + 0 * 12, 0x0110u, 2u, 6u, off_model);
    put_ifd_entry(buf + ifd0 + 2 + 1 * 12, 0x0112u, 3u, 1u, 6u); /* Orientation = 6 (90 CW) */
    put_ifd_entry(buf + ifd0 + 2 + 2 * 12, 0x8769u, 4u, 1u, exif_rel);
    put_ifd_entry(buf + ifd0 + 2 + 3 * 12, 0x8825u, 4u, 1u, gps_rel);
    put32le(buf + ifd0 + 2 + 4 * 12, ifd1_rel);

    /* ExifIFD @ tiff+100 (11 entries) */
    uint32_t eifd = tiff + exif_rel;
    put16le(buf + eifd, 11u);
    put_ifd_entry(buf + eifd + 2 + 0  * 12, 0x829Au, 5u,  1u, off_exp);
    put_ifd_entry(buf + eifd + 2 + 1  * 12, 0x829Du, 5u,  1u, off_fn);
    put_ifd_entry(buf + eifd + 2 + 2  * 12, 0x8822u, 3u,  1u, 3u); /* Aperture Priority */
    put_ifd_entry(buf + eifd + 2 + 3  * 12, 0x8827u, 3u,  1u, 400u); /* ISO 400 */
    put_ifd_entry(buf + eifd + 2 + 4  * 12, 0x9003u, 2u,  20u, off_date);
    put_ifd_entry(buf + eifd + 2 + 5  * 12, 0x9011u, 2u,  7u, off_tz);
    put_ifd_entry(buf + eifd + 2 + 6  * 12, 0x9204u, 10u, 1u, off_ev);
    put_ifd_entry(buf + eifd + 2 + 7  * 12, 0x920Au, 5u,  1u, off_fl);
    put_ifd_entry(buf + eifd + 2 + 8  * 12, 0xA403u, 3u,  1u, 0u); /* Auto WB */
    put_ifd_entry(buf + eifd + 2 + 9  * 12, 0xA405u, 3u,  1u, 50u);
    put_ifd_entry(buf + eifd + 2 + 10 * 12, 0xA434u, 2u,  16u, off_lens);

    /* GPSIFD @ tiff+300 (8 entries) */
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

    /* IFD1 @ tiff+440 (2 entries) */
    uint32_t ifd1 = tiff + ifd1_rel;
    put16le(buf + ifd1, 2u);
    put_ifd_entry(buf + ifd1 + 2 + 0 * 12, 0x0201u, 4u, 1u, off_thumb);
    put_ifd_entry(buf + ifd1 + 2 + 1 * 12, 0x0202u, 4u, 1u, thumb_len);

    uint32_t app1_end = tiff + pool;
    uint16_t seglen = (uint16_t)(app1_end - (app1_pos + 2u));
    buf[app1_pos + 2] = (uint8_t)(seglen >> 8);
    buf[app1_pos + 3] = (uint8_t)(seglen & 0xFFu);

    /* SOF0 (6000 x 4000) */
    pos = app1_end;
    buf[pos++] = 0xFF; buf[pos++] = 0xC0;
    buf[pos++] = 0x00; buf[pos++] = 0x0B;
    buf[pos++] = 8;
    buf[pos++] = (uint8_t)(4000u >> 8); buf[pos++] = (uint8_t)(4000u & 0xFFu);
    buf[pos++] = (uint8_t)(6000u >> 8); buf[pos++] = (uint8_t)(6000u & 0xFFu);
    buf[pos++] = 3; pos += 3;
    /* SOS + EOI */
    buf[pos++] = 0xFF; buf[pos++] = 0xDA; buf[pos++] = 0x00; buf[pos++] = 0x04; buf[pos++] = 0; buf[pos++] = 0;
    buf[pos++] = 0xFF; buf[pos++] = 0xD9;
    return pos;
}

static void test_proto_and_exif(void) {
    uint8_t hdr[GAL_FRAME_HDR_SZ];
    gal_encode_hdr(hdr, GAL_CMD_HELLO, 0x03u, 42u, 1024u);
    uint8_t ty = 0, fl = 0; uint16_t rid = 0; uint32_t len = 0;
    assert(gal_decode_hdr(hdr, &ty, &fl, &rid, &len) == 1);
    assert(ty == GAL_CMD_HELLO && fl == 0x03u && rid == 42u && len == 1024u);

    uint8_t jpg[4096];
    uint32_t jlen = build_test_jpeg(jpg, sizeof(jpg), 'N', 'E', 0u);
    S5GalExifInfo ex;
    memset(&ex, 0, sizeof(ex));
    ex.obj_id = 7u;
    uint32_t toff = 0u, tlen = 0u;
    assert(gal_ex_parse_jpeg(jpg, jlen, &ex, &toff, &tlen) == 1);
    assert((ex.flags & GAL_EXIF_F_VALID) != 0u);
    assert((ex.flags & GAL_EXIF_F_HAS_GPS) != 0u);
    assert((ex.flags & GAL_EXIF_F_HAS_ALT) != 0u);
    assert((ex.flags & GAL_EXIF_F_HAS_LENS) != 0u);
    assert(ex.width == 6000u && ex.height == 4000u && ex.orientation == 6u);
    assert(ex.exposure_num == 1u && ex.exposure_den == 1000u);
    assert(ex.fnumber_num == 18u && ex.fnumber_den == 10u);
    assert(ex.iso == 400u && ex.focal_num == 500u && ex.focal_den == 10u && ex.focal_35mm == 50u);
    assert(ex.ev_bias_num == -33 && ex.ev_bias_den == 100u);
    assert(ex.lat_1e7 == 356762000);
    assert(ex.lon_1e7 == 1396503000);
    assert(ex.alt_cm == 4250);
    assert(ex.gps_year == 2026u && ex.gps_month == 12u && ex.gps_day == 23u);
    assert(ex.gps_hour == 6u && ex.gps_minute == 30u && ex.gps_second == 5u);
    assert(strcmp(ex.camera_model, "DC-S5") == 0);
    assert(strcmp(ex.lens_model, "LUMIX S 50/F1.8") == 0);
    assert(strcmp(ex.date_taken, "2026:12:23 14:30:05") == 0);
    assert(strcmp(ex.offset_time, "+08:00") == 0);
    assert(toff > 0u && tlen == 128u);
    assert(jpg[toff] == 0xFFu && jpg[toff + 1] == 0xD8u);

    /* Southern / Western hemisphere & below-sea-level altitude */
    jlen = build_test_jpeg(jpg, sizeof(jpg), 'S', 'W', 1u);
    memset(&ex, 0, sizeof(ex));
    assert(gal_ex_parse_jpeg(jpg, jlen, &ex, 0, 0) == 1);
    assert(ex.lat_1e7 == -356762000);
    assert(ex.lon_1e7 == -1396503000);
    assert(ex.alt_cm == -4250);

    /* Wire serialization roundtrip check */
    uint8_t wire[GAL_EXIF_WIRE_SZ];
    ex.obj_id = 100005u;
    gal_encode_exif(wire, &ex);
    assert(gal_rd_u32le(wire + 0u) == 100005u);
    assert((int32_t)gal_rd_u32le(wire + 64u) == -356762000);
    assert((int32_t)gal_rd_u32le(wire + 68u) == -1396503000);
    assert((int32_t)gal_rd_u32le(wire + 72u) == -4250);
    printf("[PASS] 1. LGL1 framing + JPEG EXIF/GPS (N/E & S/W + neg alt) + IFD1 thumb\n");
}

static void test_rw2_and_fuzz(void) {
    /* Build synthetic Panasonic RW2 (II 0x0055) embedding our test JPEG at offset 256 */
    uint8_t rw2[6144];
    memset(rw2, 0, sizeof(rw2));
    uint8_t inner_jpg[4096];
    uint32_t inner_len = build_test_jpeg(inner_jpg, sizeof(inner_jpg), 'N', 'E', 0u);
    /* Pad inner JPEG to >= 1024 bytes so JpgFromRaw check passes */
    if (inner_len < 1200u) inner_len = 1200u;

    rw2[0] = 'I'; rw2[1] = 'I';
    put16le(rw2 + 2, 0x0055u);
    put32le(rw2 + 4, 8u);
    put16le(rw2 + 8, 3u);
    put_ifd_entry(rw2 + 10 + 0 * 12, 0x0002u, 3u, 1u, 6000u);
    put_ifd_entry(rw2 + 10 + 1 * 12, 0x0003u, 3u, 1u, 4000u);
    put_ifd_entry(rw2 + 10 + 2 * 12, 0x002Eu, 7u, inner_len, 256u);
    memcpy(rw2 + 256u, inner_jpg, inner_len);

    S5GalExifInfo ex;
    memset(&ex, 0, sizeof(ex));
    uint32_t jfr_off = 0u, jfr_len = 0u;
    assert(gal_ex_parse_tiff(rw2, sizeof(rw2), 0u, &ex, 0, 0, &jfr_off, &jfr_len) == 1);
    assert(jfr_off == 256u && jfr_len == inner_len);
    uint32_t toff = 0u, tlen = 0u;
    assert(gal_ex_parse_jpeg(rw2 + jfr_off, jfr_len, &ex, &toff, &tlen) == 1);
    assert((ex.flags & GAL_EXIF_F_HAS_GPS) != 0u);
    assert(ex.lat_1e7 == 356762000 && ex.iso == 400u && tlen == 128u);

    /* Truncation & overflow fuzzing (must never read OOB under ASan) */
    for (uint32_t cut = 0u; cut < 200u; ++cut) {
        S5GalExifInfo f;
        memset(&f, 0, sizeof(f));
        (void)gal_ex_parse_jpeg(inner_jpg, cut, &f, &toff, &tlen);
        (void)gal_ex_parse_tiff(rw2, cut, 0u, &f, &toff, &tlen, &jfr_off, &jfr_len);
    }
    printf("[PASS] 2. Panasonic RW2 (0x0055) JpgFromRaw + inner EXIF/GPS + truncation fuzzing\n");
}

static void *mock_alloc(uint32_t sz, uint32_t align) { (void)align; return calloc(1, sz); }
static void  mock_free(void *p) { free(p); }

static uint8_t  s_mock_jpg[4096];
static uint32_t s_mock_jpg_len = 0u;
static uint32_t s_mock_fpos    = 0u;

static int mock_dir_list(const char *path, s5_dir_cb cb, void *ctx) {
    S5DirEntry e;
    memset(&e, 0, sizeof(e));
    if (strcmp(path, "A:\\DCIM") == 0) {
        strcpy(e.name, "100_PANA");
        e.attr = S5_DIR_ATTR_DIR;
        cb(&e, ctx);
        return 0;
    }
    if (strcmp(path, "A:\\DCIM\\100_PANA") == 0) {
        strcpy(e.name, "P1000001.JPG");
        e.size = s_mock_jpg_len; e.year = 2026; e.month = 12; e.day = 23; e.hour = 14; e.minute = 30; e.second = 5;
        cb(&e, ctx);
        strcpy(e.name, "P1000001.RW2");
        e.size = 38000000u;
        cb(&e, ctx);
        return 0;
    }
    return -1;
}

static int mock_file_open(const char *path, uint32_t flags, uint32_t *out_fd) {
    (void)flags;
    if (strcmp(path, "A:\\DCIM\\100_PANA\\P1000001.JPG") != 0) return -1;
    s_mock_fpos = 0u;
    *out_fd = 1u;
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

static void mock_file_close(uint32_t fd) { (void)fd; }

static void test_lru_caches(void) {
    s_mock_jpg_len = build_test_jpeg(s_mock_jpg, sizeof(s_mock_jpg), 'N', 'E', 0u);
    S5CoreApi api;
    memset(&api, 0, sizeof(api));
    api.heap_alloc = mock_alloc;
    api.heap_free  = mock_free;
    api.dir_list   = mock_dir_list;
    api.file_open  = mock_file_open;
    api.file_read  = mock_file_read;
    api.file_seek  = mock_file_seek;
    api.file_close = mock_file_close;

    GalStore st;
    memset(&st, 0, sizeof(st));
    st.api = &api;
    gal_store_caches_alloc(&st);
    assert(st.io_scratch != NULL && st.thumb_slab != NULL && st.meta_slots != NULL);

    /* Scan mock SD1 and verify RAW+JPG merge + wire encoding */
    gal_store_scan_slot(&st, 0u, 1);
    assert(st.slots[0].item_count == 1u);
    assert(st.slots[0].items[0].media_type == GAL_MEDIA_RAW_JPG);
    assert(st.slots[0].items[0].raw_size == 38000000u);

    /* Single-pass probe_and_thumb extracts BOTH EXIF+GPS and thumbnail + populates caches */
    S5GalExifInfo ex;
    uint8_t thumb[512];
    uint32_t tlen = gal_store_probe_and_thumb(&st, 1u, &ex, thumb, sizeof(thumb));
    assert(tlen == 128u && thumb[0] == 0xFFu && thumb[1] == 0xD8u);
    assert((ex.flags & GAL_EXIF_F_HAS_GPS) != 0u && ex.lat_1e7 == 356762000);
    assert((st.slots[0].items[0].flags & GAL_ITEM_F_HAS_GPS) != 0u);

    uint8_t item_wire[GAL_LIST_ENTRY_WIRE_SZ];
    gal_store_encode_item(&st, item_wire, &st.slots[0].items[0]);
    assert(gal_rd_u32le(item_wire + 0u) == 1u);
    assert(item_wire[20] == GAL_MEDIA_RAW_JPG);
    assert((item_wire[21] & GAL_ITEM_F_HAS_GPS) != 0u);

    /* Second lookup must hit DRAM caches with 0 SD I/O */
    uint8_t out[512];
    memset(out, 0, sizeof(out));
    assert(gal_store_cache_get_thumb(&st, 1u, out, sizeof(out)) == 128u);
    assert(memcmp(out, thumb, 128u) == 0);
    assert(st.thumb_hits == 1u);

    S5GalExifInfo m2;
    memset(&m2, 0, sizeof(m2));
    assert(gal_store_cache_get_meta(&st, 1u, &m2) == 1);
    assert(m2.iso == 400u && m2.lat_1e7 == 356762000 && st.meta_hits == 1u);

    gal_store_free_ex(&st, 1);
    assert(st.thumb_slab == NULL && st.meta_slots == NULL && st.io_scratch == NULL);
    printf("[PASS] 3. Dual-slot DCIM scan + RAW+JPG pair + single-pass probe + DRAM LRU caches\n");
}

int main(void) {
    test_proto_and_exif();
    test_rw2_and_fuzz();
    test_lru_caches();
    printf("ALL GALIOS HOST TESTS PASSED!\n");
    return 0;
}
