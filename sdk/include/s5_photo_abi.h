#ifndef S5_PHOTO_ABI_H
#define S5_PHOTO_ABI_H

#include <stdint.h>

/* ============================================================================
 * Panasonic Lumix DC-S5 (MC801 V2.9) Core Photo Processing Pipeline ABI
 *
 * Minimalist declarative plugin contract:
 *   - Upper plugins register an opaque `ctx` + `process(ctx, S5PhotoPass *pass)`
 *     callback via `api->photo_register(&spec)` and are 100% oblivious to
 *     CDU hook callsites, CH 0/1 ticket locks, 8-slot LRU deduplication, and
 *     Still-DAG addresses or topological serialization.
 *   - Core (`S5_DK.BIN`) maintains a single `dag_serialize_refcount`:
 *     when > 0, Core runs a single cycle-free Kahn topological serialization
 *     pass on 0x065406CA / 0x065406A4 (fixing the 0x063FD3B8 forward-scan hang);
 *     when == 0, Core runs with zero overhead and stock parallel DAG behavior.
 * ============================================================================ */

typedef int32_t S5PhotoHandle;

#define S5_PHOTO_INVALID_HANDLE      (-1)
#define S5_PHOTO_MAX_EFFECTS         8u
#define S5_PHOTO_MAX_SLICES          8u
#define S5_PHOTO_EXIF_NOTE_MAX       48u  /* Max per-plugin ASCII EXIF note (incl. NUL) */
#define S5_PHOTO_EXIF_SW_MAX         64u  /* Max composed EXIF Software 0x0131 string (incl. NUL) */

/* Effect capability flags */
#define S5_PHOTO_FLAG_DECIMATED_NV16 (1u << 0) /* Supports Pass-1 decimated NV16 rows */
#define S5_PHOTO_FLAG_NV12           (1u << 1) /* Also processes NV12 (4:2:0) full frames */
#define S5_PHOTO_FLAG_NO_DAG_SERIAL  (1u << 2) /* Read-only observer; skip Still-DAG serialization */
#define S5_PHOTO_FLAG_96MP_JPEG      (1u << 3) /* Supports XL 3:2 High Resolution JPEG */
#define S5_PHOTO_FLAG_HIGHRES_JPEG   (1u << 4) /* Supports the additional High Resolution JPEG layouts */
#define S5_PHOTO_FLAG_POST_COMPOSE   (1u << 5) /* Stage 1 post-compose (frames/borders/stamps): runs AFTER all color/LUT effects & ONLY on full (!decimated) frames */

/* Exposure / camera metadata validity bitmask (S5PhotoExposure.valid_mask) */
#define S5_PHOTO_EXP_VALID_AV        (1u << 0) /* fnum_x10 / av_q8 valid */
#define S5_PHOTO_EXP_VALID_TV        (1u << 1) /* shutter_num/den / tv_q8 valid */
#define S5_PHOTO_EXP_VALID_ISO       (1u << 2) /* iso / sv_q8 valid */
#define S5_PHOTO_EXP_VALID_FOCAL     (1u << 3) /* focal_mm valid */
#define S5_PHOTO_EXP_VALID_CLOCK     (1u << 4) /* year..sec valid */

/* Core-provided live shooting metadata snapshot (firmware-verified MC801 V2.90 RAM):
 *   - ACT_AE (0x08B44746): +0x00 int16 av_q8 (0=F1.0, 256=F1.4), +0x04 tv_q8 (0=1s, 256=1/2s),
 *                          +0x06 sv_q8 (0=ISO 100, 256=ISO 200; matches 0x06A218D4 table)
 *   - LIVE_CLOCK (0x08AA047A): u16 year, u8 mon, day, hour, min, sec
 *   - PHOTO_STYLE (0x08CC1864): live camera Photo Style enum
 */
typedef struct {
    uint32_t valid_mask;      /* S5_PHOTO_EXP_VALID_* */
    int16_t  av_q8;           /* Raw APEX Q8 Av */
    int16_t  tv_q8;           /* Raw APEX Q8 Tv */
    int16_t  sv_q8;           /* Raw APEX Q8 Sv (relative to ISO 100) */
    uint16_t fnum_x10;        /* Canonical F-number * 10 (e.g. 18=F1.8, 28=F2.8; 0=manual/NA) */
    uint32_t iso;             /* Canonical ISO (e.g. 100, 400, 3200; 0=NA) */
    uint32_t shutter_num;     /* Exposure time numerator (e.g. 1 for 1/250s, 25 for 2.5s) */
    uint32_t shutter_den;     /* Exposure time denominator (e.g. 250 for 1/250s, 10 for 2.5s; 0=NA) */
    uint16_t focal_mm;        /* Reserved/optional focal length in mm (0 if unavailable on HW) */
    uint16_t year;            /* RTC year (2000..2099) */
    uint8_t  month;           /* 1..12 */
    uint8_t  day;             /* 1..31 */
    uint8_t  hour;            /* 0..23 */
    uint8_t  min;             /* 0..59 */
    uint8_t  sec;             /* 0..59 */
    uint8_t  photo_style;     /* Live camera Photo Style enum (0x08CC1864) */
    uint8_t  pad[2];
} S5PhotoExposure;

/* Action codes mirrored into S5PhotoPass.action */
enum {
    S5_PHOTO_ACT_BAKE_FULL      = 2u,
    S5_PHOTO_ACT_BAKE_EST       = 3u,
    S5_PHOTO_ACT_BAKE_REMAINDER = 4u,
};

typedef struct {
    uint32_t y_va;
    uint32_t c_va;
    uint32_t h;          /* Row count in this slice */
    uint32_t ys;         /* Effective Y stride between consecutive rows of this slice */
    uint32_t cs;         /* Effective C stride between consecutive rows of this slice */
    uint32_t dith_mul;   /* 2x2 Bayer parity: (row * dith_mul + dith_add) & 1 */
    uint32_t dith_add;
    uint32_t phys_row0;  /* First physical frame row of this slice (0..H-1) */
    uint32_t phys_step;  /* Physical row increment per slice row (1 for full, k for strided) */
} S5PhotoSlice;

typedef struct S5PhotoPass S5PhotoPass;
typedef void (*s5_photo_set_exif_fn)(S5PhotoPass *pass, const char *note);

struct S5PhotoPass {
    /* Decoded & MMU-mapped frame metadata (read-only for callbacks) */
    uint32_t     y_va;
    uint32_t     c_va;
    uint32_t     y_phys;
    uint32_t     c_phys;
    uint32_t     w;
    uint32_t     h;          /* Clamped row count for this encode pass */
    uint32_t     raw_h;      /* Unclamped firmware param height */
    uint32_t     phys_h;     /* Full physical height (raw_h for full/rem, h*est_k for est) */
    uint32_t     y_stride;
    uint32_t     c_stride;
    uint32_t     row_span;   /* (w + 31) & ~31 */

    uint8_t      ch;
    uint8_t      site;       /* 'A' (0x0677A6E6) or 'B' (0x06890D38) */
    uint8_t      is_nv16;    /* 1 = NV16 (4:2:2), 0 = NV12 (4:2:0) */
    uint8_t      is_est;     /* hw_is_est || decimated */
    uint8_t      decimated;  /* 1 = decimated Pass-1 rate-control view */
    uint8_t      est_k;      /* 1 = full/unknown, 2..8 = decimation step */
    uint8_t      y_cached;   /* 1 = Bank 0 Cached VA, 0 = Bank 1 Uncached VA */
    uint8_t      c_cached;
    uint8_t      photo_style;/* Live camera Photo Style enum (0x08CC1864) */
    uint8_t      action;     /* S5_PHOTO_ACT_* */
    uint8_t      skip_step;  /* 0 unless S5_PHOTO_ACT_BAKE_REMAINDER (k in 2..8) */
    uint8_t      slice_count;
    S5PhotoSlice slices[S5_PHOTO_MAX_SLICES];

    /* Output flags written by callback before returning */
    uint8_t      modified;        /* Set to 1 if callback modified Y/C pixels in place */
    uint8_t      touched_partial; /* Set to 1 if sub-region only (Core passes do_inv=1 for post_fp) */
    uint8_t      extended_geometry; /* Core-set when ordinary JPEG bounds would reject the frame */
    uint8_t      pad;

    /* Callback helper supplied by Core: set/clear this plugin's ASCII EXIF annotation
     * (embedded into JPEG EXIF Software 0x0131 as "Ver.2.9 | <note>").
     * Pass NULL or "" to clear and fall back to stock "Ver.2.9  ". */
    s5_photo_set_exif_fn set_exif;
    int32_t              _slot;  /* Core-internal active effect slot index */

    /* Appended Core v2.1 photo context (preserves all prior field offsets!):
     *   - exposure   : Live camera Av/Tv/ISO/Focal/RTC/PhotoStyle snapshot for this shot
     *   - color_note : Aggregated active Stage-0 (LUT/FilmSim) filter note ("" if none) */
    S5PhotoExposure      exposure;
    const char          *color_note;
};

typedef void (*s5_photo_process_fn)(void *ctx, S5PhotoPass *pass);

/* Optional dynamic per-shot EXIF callback invoked when 07_postboot3 writes
 * TIFF IFD0 Software (0x0131). Core pre-clears out_note[0] = '\0' (cap == 48 B).
 * Leave out_note empty to omit this plugin's annotation for the current shot.
 * Do NOT call photo_register/unregister/set_exif from inside on_exif (s_cdu_lock held). */
typedef void (*s5_photo_exif_fn)(void *ctx, char *out_note, uint32_t cap);

typedef struct {
    uint32_t            plugin_fourcc;
    uint32_t            flags;       /* S5_PHOTO_FLAG_* */
    uint16_t            min_w;       /* Default 1024 if 0 */
    uint16_t            min_h;       /* Default 512 if 0 */
    void               *ctx;
    s5_photo_process_fn process;     /* Optional: NULL bypasses CDU & Still-DAG completely */
    s5_photo_exif_fn    on_exif;     /* Optional: live EXIF callback at IFD0 0x0131 write time */
} S5PhotoEffectSpec;

/* Core runtime lifecycle & plugin manager hooks */
void          s5_photo_init(void);
void          s5_photo_shutdown(void);
void          s5_photo_shutdown_poweroff(void);
void          s5_photo_poll_heal(void);
void          s5_photo_set_loading_owner(int32_t owner_slot);
void          s5_photo_release_owner(int32_t owner_slot);

S5PhotoHandle s5_photo_register(const S5PhotoEffectSpec *spec);
int           s5_photo_unregister(S5PhotoHandle h);
int           s5_photo_set_active(S5PhotoHandle h, int active);
void          s5_photo_notify_cfg_changed(S5PhotoHandle h);
uint32_t      s5_photo_get_dag_stats(uint32_t *out_refcount);
int           s5_photo_set_exif(S5PhotoHandle h, const char *note);
int           s5_photo_get_exposure(S5PhotoExposure *out);
void          s5_photo_decode_apex(int16_t av_q8, int16_t tv_q8, int16_t sv_q8, S5PhotoExposure *out);

#ifdef S5_HOST_TEST
typedef uint32_t (*s5_photo_host_fp_fn)(void *ctx, int do_inv);
void        s5_photo_test_set_fp_cb(s5_photo_host_fp_fn cb, void *ctx);
void        s5_photo_test_set_exposure(const S5PhotoExposure *exp);
void        s5_photo_test_cdu_dispatch(uint8_t site, void *param);
uint32_t    s5_photo_test_dag_dispatch(void *ctx, uint32_t *out_count);
const char *s5_photo_test_get_exif_sw(uint32_t *out_len);
#endif

#endif /* S5_PHOTO_ABI_H */
