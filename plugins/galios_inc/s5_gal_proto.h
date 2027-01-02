#ifndef S5_GAL_PROTO_H
#define S5_GAL_PROTO_H

/* ============================================================================
 * s5_gal_proto.h — Luminol iOS High-Speed BUDP Gallery Wire Protocol (v1)
 *
 * Shared binary protocol between DC-S5 `galios.s5p` and Luminol-iOS:
 *   - UDP LAN Discovery : Port 5589 ("LGLD" probe / reply)
 *   - TCP Control Plane : Port 5588 ("LGL1" 12-byte framed request/response)
 *   - BUDP Data Plane   : S5NetSvc v3 Reliable Bulk-UDP (~8.5 MiB/s lossless)
 *                         with 12B hdr {xfer_id, seq, dlen} + 1460B payload
 *                         and 44B sparse 256-bit SACK.
 *
 * All multi-byte integers are Little-Endian on the wire.
 * ============================================================================ */

#include <stdint.h>
#include "common/s5_bits.h"

#define GAL_PROTO_VERSION          1u
#define GAL_TCP_PORT_DEFAULT       5588u
#define GAL_UDP_DISC_PORT          5589u

#define GAL_FRAME_MAGIC            0x314C474Cu /* "LGL1" LE */
#define GAL_DISC_MAGIC             0x444C474Cu /* "LGLD" LE */

#define GAL_FRAME_HDR_SZ           12u

/* Chunk sizes: fast 128 KiB first chunk for ~18 ms time-to-first-scanline,
 * then 512 KiB chunks for peak ~8.5 MiB/s double-buffered BUDP throughput. */
#define GAL_FIRST_PREVIEW_CHUNK    (128u * 1024u)
#define GAL_STREAM_CHUNK_SZ        (512u * 1024u)
#define GAL_THUMB_BATCH_MAX        24u

/* Request types (iOS -> Camera) */
#define GAL_CMD_HELLO              0x01u
#define GAL_CMD_LIST               0x02u
#define GAL_CMD_THUMB_BATCH        0x03u
#define GAL_CMD_META               0x04u
#define GAL_CMD_GET_ASSET          0x05u
#define GAL_CMD_STREAM_GO          0x06u
#define GAL_CMD_CANCEL             0x07u
#define GAL_CMD_SET_PERF           0x08u
#define GAL_CMD_PING               0x09u
#define GAL_CMD_DELETE             0x0Au
#define GAL_CMD_POLL_STATUS        0x0Bu
#define GAL_CMD_SET_STANDBY        0x0Cu

/* Response / Event types (Camera -> iOS) */
#define GAL_RSP_HELLO              0x81u
#define GAL_RSP_LIST               0x82u
#define GAL_RSP_THUMB_BATCH        0x83u
#define GAL_RSP_META               0x84u
#define GAL_RSP_ASSET_META         0x85u
#define GAL_EVT_CHUNK_DONE         0x86u /* Mid-stream BUDP error notify */
#define GAL_RSP_PERF               0x88u
#define GAL_RSP_PONG               0x89u
#define GAL_RSP_DELETE             0x8Au
#define GAL_RSP_STATUS             0x8Bu
#define GAL_RSP_STANDBY            0x8Cu
#define GAL_RSP_ERR                0xFFu

/* Status codes */
#define GAL_ST_OK                  0u
#define GAL_ST_ERR_INVAL           1u
#define GAL_ST_ERR_NOT_FOUND       2u
#define GAL_ST_ERR_BUSY            3u
#define GAL_ST_ERR_IO              4u
#define GAL_ST_ERR_OOM             5u
#define GAL_ST_ERR_UNSUP           7u
#define GAL_ST_ERR_PROTECTED       8u /* Refused: file is read-only / locked on camera */

/* HELLO capability flags */
#define GAL_CAP_BUDP               (1u << 0)
#define GAL_CAP_HIGH_SPEED         (1u << 1)
#define GAL_CAP_SD1                (1u << 2)
#define GAL_CAP_SD2                (1u << 3)
#define GAL_CAP_RW2_PREVIEW        (1u << 4)
#define GAL_CAP_EXIF_GPS           (1u << 5)
#define GAL_CAP_DELETE             (1u << 6)
#define GAL_CAP_LIVE_SYNC          (1u << 7)
#define GAL_CAP_STANDBY            (1u << 8)

/* HELLO request flags (Client -> Camera) */
#define GAL_CLI_F_USE_BUDP         (1u << 0)
#define GAL_CLI_F_REQ_HIGH_SPEED   (1u << 1)

/* Asset kinds for CMD_GET_ASSET */
#define GAL_ASSET_THUMB            0u /* EXIF IFD1 thumbnail (~10-20 KiB) */
#define GAL_ASSET_PREVIEW          1u /* RW2 JpgFromRaw or full JPG stream */
#define GAL_ASSET_FULL_JPG         2u /* Original .JPG or .HSP */
#define GAL_ASSET_FULL_RAW         3u /* Original .RW2 (or .MP4/.MOV) */

/* Transport mode reported in RSP_THUMB_BATCH / RSP_ASSET_META */
#define GAL_XPORT_BUDP             1u

/* Media item types */
#define GAL_MEDIA_RAW              1u
#define GAL_MEDIA_JPG              2u
#define GAL_MEDIA_RAW_JPG          3u
#define GAL_MEDIA_MP4              4u
#define GAL_MEDIA_MOV              5u

/* Media item flags */
#define GAL_ITEM_F_HSP             (1u << 0)
#define GAL_ITEM_F_HAS_GPS         (1u << 1) /* Set if cached metadata already confirmed GPS */
#define GAL_ITEM_F_PROTECTED       (1u << 2) /* Set if FAT/exFAT S5_DIR_ATTR_RDONLY (locked) */
#define GAL_ITEM_F_DELETED         (1u << 7) /* Internal tombstone (never emitted on wire) */

/* Safe delete request mask bits (CMD_DELETE) */
#define GAL_DEL_MASK_JPG           (1u << 0) /* Delete .JPG/.HSP or video (.MP4/.MOV) */
#define GAL_DEL_MASK_RAW           (1u << 1) /* Delete .RW2 */

/* List slot selector */
#define GAL_SLOT_SD1               0u
#define GAL_SLOT_SD2               1u
#define GAL_SLOT_ALL               2u

/* Wire sizes (fixed, packed LE, verified across C & Swift tests) */
#define GAL_LIST_ENTRY_WIRE_SZ     48u
#define GAL_EXIF_WIRE_SZ           388u
/* Bump in lockstep with iOS PhotoExifMetadata.currentSchemaVersion / GalleryProtocol.exifSchemaVersion */
#define GAL_EXIF_SCHEMA_VER        2u
#define GAL_DISC_RSP_SZ            48u
#define GAL_DEL_REQ_WIRE_SZ        44u
#define GAL_DEL_RSP_WIRE_SZ        8u
#define GAL_STATUS_RSP_WIRE_SZ     16u

/* Live-sync status flags (RSP_STATUS offset +12) */
#define GAL_STAT_F_SHOT_SETTLING   (1u << 0)
#define GAL_STAT_F_SCAN_ACTIVE     (1u << 1)
#define GAL_STAT_F_BUSY            (1u << 2)
#define GAL_STAT_F_STANDBY         (1u << 3)

/* EXIF metadata presence bitflags */
#define GAL_EXIF_F_VALID           (1u << 0)
#define GAL_EXIF_F_HAS_GPS         (1u << 1)
#define GAL_EXIF_F_HAS_ALT         (1u << 2)
#define GAL_EXIF_F_HAS_LENS        (1u << 3)
#define GAL_EXIF_F_HAS_PREVIEW     (1u << 4)
#define GAL_EXIF_F_HAS_GPS_TIME    (1u << 5)
#define GAL_EXIF_F_HAS_SW          (1u << 6)
#define GAL_EXIF_F_HAS_DESC        (1u << 7)

/* Compact parsed EXIF + GPS metadata (388 bytes on wire, little-endian) */
typedef struct {
    uint32_t obj_id;           /* +0   */
    uint32_t flags;            /* +4   GAL_EXIF_F_* */
    uint16_t width;            /* +8   */
    uint16_t height;           /* +10  */
    uint16_t orientation;      /* +12  1..8 */
    uint16_t focal_35mm;       /* +14  mm */
    uint32_t exposure_num;     /* +16  e.g. 1 */
    uint32_t exposure_den;     /* +20  e.g. 1000 -> 1/1000s */
    uint32_t fnumber_num;      /* +24  e.g. 18 */
    uint32_t fnumber_den;      /* +28  e.g. 10 -> f/1.8 */
    uint32_t iso;              /* +32  e.g. 100 */
    uint32_t focal_num;        /* +36  e.g. 500 */
    uint32_t focal_den;        /* +40  e.g. 10 -> 50.0mm */
    int32_t  ev_bias_num;      /* +44  signed e.g. -33 */
    uint32_t ev_bias_den;      /* +48  e.g. 100 -> -0.33 EV */
    uint16_t metering_mode;    /* +52  EXIF MeteringMode */
    uint16_t white_balance;    /* +54  0=Auto, 1=Manual */
    uint16_t exposure_prog;    /* +56  EXIF ExposureProgram */
    uint16_t flash;            /* +58  EXIF Flash bitfield */
    uint16_t color_space;      /* +60  1=sRGB, 65535=Uncalibrated */
    uint16_t gps_year;         /* +62  */
    int32_t  lat_1e7;          /* +64  WGS-84 signed degrees * 1e7 */
    int32_t  lon_1e7;          /* +68  WGS-84 signed degrees * 1e7 */
    int32_t  alt_cm;           /* +72  Signed altitude in centimeters */
    uint8_t  gps_month;        /* +76  */
    uint8_t  gps_day;          /* +77  */
    uint8_t  gps_hour;         /* +78  */
    uint8_t  gps_minute;       /* +79  */
    uint8_t  gps_second;       /* +80  */
    uint8_t  pad0;             /* +81  */
    uint16_t schema_ver;       /* +82  GAL_EXIF_SCHEMA_VER (0 in legacy FW) */
    uint32_t preview_off;      /* +84  Internal: file offset of preview JPEG (RW2 JpgFromRaw or 0) */
    uint32_t preview_len;      /* +88  Internal: byte length of preview JPEG */
    char     date_taken[20];   /* +92  "YYYY:MM:DD HH:MM:SS\0" */
    char     offset_time[8];   /* +112 "+08:00\0" */
    char     camera_model[24]; /* +120 "DC-S5\0" */
    char     lens_model[52];   /* +144 "LUMIX S 50/F1.8\0" */
    char     software[64];     /* +196 "Ver.2.9 | SPK:Portra 400\0" */
    char     image_desc[128];  /* +260 "SpektraFilm | ...\0" */
} S5GalExifInfo;               /* Total = 388 bytes */

typedef uint8_t s5_gal_exif_sz_check[(sizeof(S5GalExifInfo) == GAL_EXIF_WIRE_SZ) ? 1 : -1];

static inline uint16_t gal_rd_u16le(const uint8_t *p) { return s5_rd_u16le(p); }
static inline uint32_t gal_rd_u32le(const uint8_t *p) { return s5_rd_u32le(p); }
static inline void gal_wr_u16le(uint8_t *p, uint16_t v) { s5_wr_u16le(p, v); }
static inline void gal_wr_u32le(uint8_t *p, uint32_t v) { s5_wr_u32le(p, v); }
static inline void gal_wr_i32le(uint8_t *p, int32_t v)  { s5_wr_u32le(p, (uint32_t)v); }

static inline void gal_encode_hdr(uint8_t dst[GAL_FRAME_HDR_SZ],
                                  uint8_t type, uint8_t flags,
                                  uint16_t req_id, uint32_t len) {
    gal_wr_u32le(dst + 0u, GAL_FRAME_MAGIC);
    dst[4] = type;
    dst[5] = flags;
    gal_wr_u16le(dst + 6u, req_id);
    gal_wr_u32le(dst + 8u, len);
}

static inline int gal_decode_hdr(const uint8_t src[GAL_FRAME_HDR_SZ],
                                 uint8_t *out_type, uint8_t *out_flags,
                                 uint16_t *out_req_id, uint32_t *out_len) {
    if (gal_rd_u32le(src) != GAL_FRAME_MAGIC) return 0;
    if (out_type)   *out_type   = src[4];
    if (out_flags)  *out_flags  = src[5];
    if (out_req_id) *out_req_id = gal_rd_u16le(src + 6u);
    if (out_len)    *out_len    = gal_rd_u32le(src + 8u);
    return 1;
}

static inline void gal_encode_exif(uint8_t dst[GAL_EXIF_WIRE_SZ], const S5GalExifInfo *e) {
    for (uint32_t i = 0u; i < GAL_EXIF_WIRE_SZ; ++i) dst[i] = 0u;
    gal_wr_u32le(dst + 0u,  e->obj_id);
    gal_wr_u32le(dst + 4u,  e->flags);
    gal_wr_u16le(dst + 8u,  e->width);
    gal_wr_u16le(dst + 10u, e->height);
    gal_wr_u16le(dst + 12u, e->orientation);
    gal_wr_u16le(dst + 14u, e->focal_35mm);
    gal_wr_u32le(dst + 16u, e->exposure_num);
    gal_wr_u32le(dst + 20u, e->exposure_den);
    gal_wr_u32le(dst + 24u, e->fnumber_num);
    gal_wr_u32le(dst + 28u, e->fnumber_den);
    gal_wr_u32le(dst + 32u, e->iso);
    gal_wr_u32le(dst + 36u, e->focal_num);
    gal_wr_u32le(dst + 40u, e->focal_den);
    gal_wr_i32le(dst + 44u, e->ev_bias_num);
    gal_wr_u32le(dst + 48u, e->ev_bias_den);
    gal_wr_u16le(dst + 52u, e->metering_mode);
    gal_wr_u16le(dst + 54u, e->white_balance);
    gal_wr_u16le(dst + 56u, e->exposure_prog);
    gal_wr_u16le(dst + 58u, e->flash);
    gal_wr_u16le(dst + 60u, e->color_space);
    gal_wr_u16le(dst + 62u, e->gps_year);
    gal_wr_i32le(dst + 64u, e->lat_1e7);
    gal_wr_i32le(dst + 68u, e->lon_1e7);
    gal_wr_i32le(dst + 72u, e->alt_cm);
    dst[76] = e->gps_month;
    dst[77] = e->gps_day;
    dst[78] = e->gps_hour;
    dst[79] = e->gps_minute;
    dst[80] = e->gps_second;
    gal_wr_u16le(dst + 82u, e->schema_ver);
    gal_wr_u32le(dst + 84u, e->preview_off);
    gal_wr_u32le(dst + 88u, e->preview_len);
    for (uint32_t i = 0u; i < 20u; ++i) dst[92u  + i] = (uint8_t)e->date_taken[i];
    for (uint32_t i = 0u; i < 8u;  ++i) dst[112u + i] = (uint8_t)e->offset_time[i];
    for (uint32_t i = 0u; i < 24u; ++i) dst[120u + i] = (uint8_t)e->camera_model[i];
    for (uint32_t i = 0u; i < 52u; ++i) dst[144u + i] = (uint8_t)e->lens_model[i];
    for (uint32_t i = 0u; i < 64u; ++i)  dst[196u + i] = (uint8_t)e->software[i];
    for (uint32_t i = 0u; i < 128u; ++i) dst[260u + i] = (uint8_t)e->image_desc[i];
}

#endif /* S5_GAL_PROTO_H */
