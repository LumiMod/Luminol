#ifndef S5_LAB_STYLE_H
#define S5_LAB_STYLE_H

/* ============================================================================
 * s5_lab_style.h — LUMIX Lab v3.1.0 Remote PhotoStyle, CapabilityInfo & LV Bridge
 *
 * Handles:
 *   - 0x9107 LumixGetCapabilityInfoSize (28B C2222z) &
 *     0x9108 LumixGetCapabilityInfo (p260x6/a,b,c,g ENUM descriptors) for:
 *       0x02000010 PhotoStyle (0x0200001F), 0x02000020 ISO/Gain (0x02000021/25),
 *       0x02000050 WB (0x02000051), 0x02000220 MyPhotoStyle (0x02000223)
 *   - 0x9419 LumixCtrlMyPhotoStyle (StartEdit/EndEdit/Sort/Reset/DefaultReset)
 *   - 0x9402 LumixGetRecInfo (0x02000010 PhotoStyle1, 0x020001F0 RealTimeLUT,
 *                             0x02000220 MyPhotoStyle All, 0x02000221/22/2A)
 *   - 0x9403 LumixSetRecInfo (updates live 0x08CC1864 PhotoStyle & LUT1/2 params)
 *   - 0x9414 0x0D800012 (RecommendImageQualityList) & 0x9415 0x0D800011
 * ============================================================================ */

#include <stdint.h>
#include "common/s5_common.h"

#define LAB_VA_PHOTO_STYLE      0x08CC1864u /* Verified DC-S5 V2.90 live PhotoStyle byte */
#define LAB_MYSTYLE_COUNT       10u         /* MyPhotoStyle slots 19..28 (0x0013..0x001C) */
#define LAB_STD_STYLE_COUNT     13u         /* Standard + VLog + Cinelike + RealTimeLUT */

typedef struct {
    uint8_t  lut1_en;         /* 0 or 1 */
    uint8_t  lut2_en;         /* 0 or 1 */
    uint16_t lut1_slot;       /* 0..38 or 0x00FF (none) */
    uint16_t lut2_slot;       /* 0..38 or 0x00FF (none) */
    uint16_t lut1_conc;       /* 10..100 step 10 */
    uint16_t lut2_conc;       /* 10..100 step 10 */
    uint16_t base_style;      /* 40=VLOG, 0=STD, 49=RealTimeLUT */
    uint16_t cur_my_style;    /* 19..28 */
    uint16_t contrast;
    uint16_t sharpness;
    uint16_t nr;
    uint16_t saturation;
    uint16_t highlight;
    uint16_t shadow;
    uint16_t grain;
    uint16_t color_noise;
    uint32_t iso;             /* e.g. 640 (0x00000280) or 0xFFFFFFFF (AUTO) */
    uint16_t wb;              /* 0x0002 = AWB (whitebalance_list.json) */
    uint16_t gain;            /* 0xFFFF = AUTO */
    uint16_t my_vis[LAB_MYSTYLE_COUNT];
    uint16_t std_vis[LAB_STD_STYLE_COUNT];
    char     my_name[LAB_MYSTYLE_COUNT][24];
} LabStyleState;

/* Standard PhotoStyle IDs exposed in 0x02000222 (PhotoStyleDisplaySetting) & 0x9108 */
static const uint16_t k_lab_std_styles[LAB_STD_STYLE_COUNT] = {
    0x0000u, /* Standard */
    0x0001u, /* Vivid */
    0x0002u, /* Natural */
    0x0003u, /* Monochrome */
    0x0004u, /* Landscape */
    0x0005u, /* Portrait */
    0x000Fu, /* L.Monochrome */
    0x0011u, /* L.Monochrome D */
    0x0012u, /* Flat */
    0x0028u, /* V-Log */
    0x0029u, /* Cinelike D2 */
    0x002Au, /* Cinelike V2 */
    0x0031u, /* Real Time LUT */
};

static const uint32_t k_lab_iso_vals[] = {
    0xFFFFFFFFu, /* AUTO */
    100u, 200u, 400u, 640u, 800u, 1600u, 3200u, 6400u, 12800u,
};

static const uint16_t k_lab_gain_vals[] = {
    0xFFFFu, /* AUTO */
    0x0000u, /* 0 dB */
    0x0006u, /* 6 dB */
    0x000Cu, /* 12 dB */
};

static const uint16_t k_lab_wb_vals[] = {
    0x0002u, /* AWB */
    0x8014u, /* AWBc */
    0x8015u, /* AWBw */
    0x0004u, /* Daylight */
    0x8008u, /* Cloudy */
    0x800Fu, /* Shade */
    0x0006u, /* Incandescent */
};

static void lab_style_init(LabStyleState *st) {
    uint8_t *p = (uint8_t *)st;
    for (uint32_t i = 0u; i < (uint32_t)sizeof(*st); ++i) p[i] = 0u;
    st->lut1_slot    = 0x00FFu; /* 255 = no LUT selected (RemotePhotostyleActivity:1180) */
    st->lut2_slot    = 0x00FFu;
    st->lut1_conc    = 100u;
    st->lut2_conc    = 100u;
    st->base_style   = 40u;     /* V-Log */
    st->cur_my_style = 19u;     /* MYST01 */
    st->iso          = 640u;
    st->wb           = 0x0002u; /* AWB */
    st->gain         = 0xFFFFu; /* AUTO */
    for (uint32_t i = 0u; i < LAB_STD_STYLE_COUNT; ++i)
        st->std_vis[i] = 1u;
    for (uint32_t i = 0u; i < LAB_MYSTYLE_COUNT; ++i) {
        st->my_vis[i] = 1u;
        st->my_name[i][0] = 'M'; st->my_name[i][1] = 'Y';
        st->my_name[i][2] = 'S'; st->my_name[i][3] = 'T';
        st->my_name[i][4] = (char)('0' + ((i + 1u) / 10u));
        st->my_name[i][5] = (char)('0' + ((i + 1u) % 10u));
        st->my_name[i][6] = '\0';
    }
}

static inline uint32_t lab_tlv_u16(uint8_t *out, uint32_t pos, uint32_t cap, uint32_t tag, uint16_t val) {
    if (pos + 10u > cap) return pos;
    s5_wr_u32le(out + pos + 0u, tag);
    s5_wr_u32le(out + pos + 4u, 2u);
    s5_wr_u16le(out + pos + 8u, val);
    return pos + 10u;
}

static inline uint32_t lab_tlv_u32(uint8_t *out, uint32_t pos, uint32_t cap, uint32_t tag, uint32_t val) {
    if (pos + 12u > cap) return pos;
    s5_wr_u32le(out + pos + 0u, tag);
    s5_wr_u32le(out + pos + 4u, 4u);
    s5_wr_u32le(out + pos + 8u, val);
    return pos + 12u;
}

/* ============================================================================
 * 0x9107 (GetCapabilityInfoSize) & 0x9108 (GetCapabilityInfo)
 * Verified against p205s6/C2222z.java & p260x6/{a,b,c,g}.java + EnumC2170b.java
 * ============================================================================ */

static uint32_t lab_cap_hdr_b(uint8_t *out, uint32_t pos, uint32_t cap) {
    if (pos + 28u > cap) return pos;
    for (uint32_t i = 0u; i < 28u; ++i) out[pos + i] = 0u;
    /* b.java: pos(8) + (u32[2] - 4) = 28 -> u32[2] = 24 */
    s5_wr_u32le(out + pos + 8u, 24u);
    return pos + 28u;
}

static uint32_t lab_cap_entry_u16(uint8_t *out, uint32_t pos, uint32_t cap,
                                  uint32_t tag, uint16_t def_val,
                                  const uint16_t *vals, uint32_t cnt) {
    uint32_t g_sz = 38u + cnt * 2u;
    if (pos + 28u + g_sz > cap) return pos;

    /* p260x6/c.java (28B header): tag, 0, 24, 0, 0, num_g=1, 0 */
    for (uint32_t i = 0u; i < 28u; ++i) out[pos + i] = 0u;
    s5_wr_u32le(out + pos + 0u,  tag);
    s5_wr_u32le(out + pos + 8u,  24u);
    s5_wr_u32le(out + pos + 20u, 1u); /* num_g = 1 */
    pos += 28u;

    /* p260x6/g.java: 0, (g_sz-4), 0, 0, 0, access=1, dtype=4(UINT16), form=2(ENUM) */
    for (uint32_t i = 0u; i < 32u; ++i) out[pos + i] = 0u;
    s5_wr_u32le(out + pos + 4u,  g_sz - 4u);
    s5_wr_u32le(out + pos + 20u, 1u); /* GET_SET */
    s5_wr_u32le(out + pos + 24u, 4u); /* EnumC2170b.UINT16 */
    s5_wr_u32le(out + pos + 28u, 2u); /* e.ENUM */
    s5_wr_u16le(out + pos + 32u, def_val);
    s5_wr_u32le(out + pos + 34u, cnt);
    pos += 38u;
    for (uint32_t i = 0u; i < cnt; ++i) {
        s5_wr_u16le(out + pos, vals[i]);
        pos += 2u;
    }
    return pos;
}

static uint32_t lab_cap_entry_u32(uint8_t *out, uint32_t pos, uint32_t cap,
                                  uint32_t tag, uint32_t def_val,
                                  const uint32_t *vals, uint32_t cnt) {
    uint32_t g_sz = 40u + cnt * 4u;
    if (pos + 28u + g_sz > cap) return pos;

    for (uint32_t i = 0u; i < 28u; ++i) out[pos + i] = 0u;
    s5_wr_u32le(out + pos + 0u,  tag);
    s5_wr_u32le(out + pos + 8u,  24u);
    s5_wr_u32le(out + pos + 20u, 1u);
    pos += 28u;

    for (uint32_t i = 0u; i < 32u; ++i) out[pos + i] = 0u;
    s5_wr_u32le(out + pos + 4u,  g_sz - 4u);
    s5_wr_u32le(out + pos + 20u, 1u); /* GET_SET */
    s5_wr_u32le(out + pos + 24u, 6u); /* EnumC2170b.UINT32 */
    s5_wr_u32le(out + pos + 28u, 2u); /* e.ENUM */
    s5_wr_u32le(out + pos + 32u, def_val);
    s5_wr_u32le(out + pos + 36u, cnt);
    pos += 40u;
    for (uint32_t i = 0u; i < cnt; ++i) {
        s5_wr_u32le(out + pos, vals[i]);
        pos += 4u;
    }
    return pos;
}

static uint32_t lab_style_build_cap_info(uint32_t group, uint8_t *out, uint32_t cap, uint32_t *out_cnt) {
    uint32_t pos = lab_cap_hdr_b(out, 0u, cap);
    uint32_t cnt = 0u;

    if (group == 0x02000010u) {
        /* t.PhotoStyle (0x0200001F): all standard styles + MyPhotoStyle 1..10 */
        uint16_t all_ps[LAB_STD_STYLE_COUNT + LAB_MYSTYLE_COUNT];
        for (uint32_t i = 0u; i < LAB_STD_STYLE_COUNT; ++i)
            all_ps[i] = k_lab_std_styles[i];
        for (uint32_t i = 0u; i < LAB_MYSTYLE_COUNT; ++i)
            all_ps[LAB_STD_STYLE_COUNT + i] = (uint16_t)(19u + i);
        pos = lab_cap_entry_u16(out, pos, cap, 0x0200001Fu, 0x0000u,
                                all_ps, LAB_STD_STYLE_COUNT + LAB_MYSTYLE_COUNT);
        cnt = 1u;
    } else if (group == 0x02000020u) {
        /* u.ISOValue (0x02000021) + u.GainValue (0x02000025) */
        pos = lab_cap_entry_u32(out, pos, cap, 0x02000021u, 640u,
                                k_lab_iso_vals, (uint32_t)(sizeof(k_lab_iso_vals) / sizeof(k_lab_iso_vals[0])));
        pos = lab_cap_entry_u16(out, pos, cap, 0x02000025u, 0xFFFFu,
                                k_lab_gain_vals, (uint32_t)(sizeof(k_lab_gain_vals) / sizeof(k_lab_gain_vals[0])));
        cnt = 2u;
    } else if (group == 0x02000050u) {
        /* v.WBValue (0x02000051) */
        pos = lab_cap_entry_u16(out, pos, cap, 0x02000051u, 0x0002u,
                                k_lab_wb_vals, (uint32_t)(sizeof(k_lab_wb_vals) / sizeof(k_lab_wb_vals[0])));
        cnt = 1u;
    } else if (group == 0x02000220u) {
        /* q.MyPhotoStyleSelectSetting (0x02000223): slots 19..28 */
        uint16_t my_ids[LAB_MYSTYLE_COUNT];
        for (uint32_t i = 0u; i < LAB_MYSTYLE_COUNT; ++i)
            my_ids[i] = (uint16_t)(19u + i);
        pos = lab_cap_entry_u16(out, pos, cap, 0x02000223u, 19u, my_ids, LAB_MYSTYLE_COUNT);
        cnt = 1u;
    } else if (group == 0x08000010u) {
        /* w.HomeSetting (0x08000014): 39 timezone area indices 0..38 (C1410v.D0 / DC-S5 @ 0x06EE5CF0) */
        uint16_t tz_ids[39];
        for (uint32_t i = 0u; i < 39u; ++i) tz_ids[i] = (uint16_t)i;
        pos = lab_cap_entry_u16(out, pos, cap, 0x08000014u, 0u, tz_ids, 39u);
        cnt = 1u;
    }

    if (out_cnt) *out_cnt = cnt;
    return pos;
}

static uint32_t lab_style_build_cap_size(uint32_t group, uint8_t *out, uint32_t cap) {
    if (cap < 28u) return 0u;
    uint32_t cnt = 0u;
    uint32_t sz  = 28u; /* b header */
    if (group == 0x02000010u) {
        cnt = 1u;
        sz += 28u + 38u + (LAB_STD_STYLE_COUNT + LAB_MYSTYLE_COUNT) * 2u;
    } else if (group == 0x02000020u) {
        cnt = 2u;
        sz += 28u + 40u + (uint32_t)(sizeof(k_lab_iso_vals) / sizeof(k_lab_iso_vals[0])) * 4u;
        sz += 28u + 38u + (uint32_t)(sizeof(k_lab_gain_vals) / sizeof(k_lab_gain_vals[0])) * 2u;
    } else if (group == 0x02000050u) {
        cnt = 1u;
        sz += 28u + 38u + (uint32_t)(sizeof(k_lab_wb_vals) / sizeof(k_lab_wb_vals[0])) * 2u;
    } else if (group == 0x02000220u) {
        cnt = 1u;
        sz += 28u + 38u + LAB_MYSTYLE_COUNT * 2u;
    } else if (group == 0x08000010u) {
        cnt = 1u;
        sz += 28u + 38u + 39u * 2u;
    }
    for (uint32_t i = 0u; i < 28u; ++i) out[i] = 0u;
    s5_wr_u32le(out + 0u,  sz);
    s5_wr_u32le(out + 20u, cnt); /* C2222z.f27870a = number of c entries */
    s5_wr_u32le(out + 24u, 0u);  /* C2222z.f27871b */
    return 28u;
}

/* ============================================================================
 * 0x9402 (LumixGetRecInfo) & 0x9403 (LumixSetRecInfo)
 * ============================================================================ */

static uint32_t lab_emit_mystyle_disp_221(const LabStyleState *st, uint8_t *out, uint32_t pos, uint32_t cap) {
    if (pos + 8u + LAB_MYSTYLE_COUNT * 4u > cap) return pos;
    s5_wr_u32le(out + pos + 0u, 0x02000221u);
    s5_wr_u32le(out + pos + 4u, LAB_MYSTYLE_COUNT * 4u);
    pos += 8u;
    for (uint32_t i = 0u; i < LAB_MYSTYLE_COUNT; ++i) {
        s5_wr_u16le(out + pos + 0u, (uint16_t)(19u + i));
        s5_wr_u16le(out + pos + 2u, st->my_vis[i]);
        pos += 4u;
    }
    return pos;
}

static uint32_t lab_emit_stdstyle_disp_222(const LabStyleState *st, uint8_t *out, uint32_t pos, uint32_t cap) {
    if (pos + 8u + LAB_STD_STYLE_COUNT * 4u > cap) return pos;
    s5_wr_u32le(out + pos + 0u, 0x02000222u);
    s5_wr_u32le(out + pos + 4u, LAB_STD_STYLE_COUNT * 4u);
    pos += 8u;
    for (uint32_t i = 0u; i < LAB_STD_STYLE_COUNT; ++i) {
        s5_wr_u16le(out + pos + 0u, k_lab_std_styles[i]);
        s5_wr_u16le(out + pos + 2u, st->std_vis[i]);
        pos += 4u;
    }
    return pos;
}

static uint32_t lab_emit_mystyle_rename_22a(const LabStyleState *st, uint8_t *out, uint32_t pos, uint32_t cap) {
    /* p205s6/P.java:35-42 reads first 25B as header (D0), then (len-25)/25 items into arrayList! */
    uint32_t total_recs = 1u + LAB_MYSTYLE_COUNT;
    if (pos + 8u + total_recs * 25u > cap) return pos;
    s5_wr_u32le(out + pos + 0u, 0x0200022Au);
    s5_wr_u32le(out + pos + 4u, total_recs * 25u);
    pos += 8u;
    /* Header record */
    for (uint32_t k = 0u; k < 25u; ++k) out[pos + k] = 0u;
    s5_wr_u16le(out + pos, st->cur_my_style);
    pos += 25u;
    /* 10 MyPhotoStyle slot records (19..28) */
    for (uint32_t i = 0u; i < LAB_MYSTYLE_COUNT; ++i) {
        s5_wr_u16le(out + pos, (uint16_t)(19u + i));
        for (uint32_t k = 0u; k < 23u; ++k)
            out[pos + 2u + k] = (uint8_t)st->my_name[i][k];
        pos += 25u;
    }
    return pos;
}

/* Bidirectional mapping between DC-S5 live RAM 0x08CC1864 native PhotoStyle byte
 * and LUMIX Lab PTP PhotoStyle ID (never write raw PTP IDs directly to 0x08CC1864!). */
static uint16_t lab_ps_s5_to_ptp(uint8_t s5_ps) {
    switch (s5_ps) {
    case 0x00u: return 0x0000u; /* Standard */
    case 0x01u: return 0x0001u; /* Vivid */
    case 0x02u: return 0x0002u; /* Natural */
    case 0x03u: return 0x0003u; /* Monochrome */
    case 0x04u: return 0x000Fu; /* L.Monochrome */
    case 0x05u: return 0x0004u; /* Landscape */
    case 0x06u: return 0x0005u; /* Portrait */
    case 0x0Au:
    case 0x0Bu: return 0x0028u; /* V-Log */
    case 0x0Du: return 0x0011u; /* L.Monochrome D */
    case 0x0Eu: return 0x0012u; /* Flat */
    case 0x0Fu: return 0x0029u; /* Cinelike D2 */
    case 0x10u: return 0x002Au; /* Cinelike V2 */
    default:    return 0x0000u;
    }
}

static int lab_ps_ptp_to_s5(uint16_t ptp_ps, uint8_t *out_s5) {
    if (!out_s5) return 0;
    switch (ptp_ps) {
    case 0x0000u: *out_s5 = 0x00u; return 1; /* Standard */
    case 0x0001u: *out_s5 = 0x01u; return 1; /* Vivid */
    case 0x0002u: *out_s5 = 0x02u; return 1; /* Natural */
    case 0x0003u: *out_s5 = 0x03u; return 1; /* Monochrome */
    case 0x0004u: *out_s5 = 0x05u; return 1; /* Landscape */
    case 0x0005u: *out_s5 = 0x06u; return 1; /* Portrait */
    case 0x000Fu: *out_s5 = 0x04u; return 1; /* L.Monochrome */
    case 0x0011u: *out_s5 = 0x0Du; return 1; /* L.Monochrome D */
    case 0x0012u: *out_s5 = 0x0Eu; return 1; /* Flat */
    case 0x0028u: *out_s5 = 0x0Au; return 1; /* V-Log */
    case 0x0029u: *out_s5 = 0x0Fu; return 1; /* Cinelike D2 */
    case 0x002Au: *out_s5 = 0x10u; return 1; /* Cinelike V2 */
    default:      return 0;                  /* Reject DC-S9-only (0x31) or unmapped IDs */
    }
}

static uint32_t lab_style_handle_get_rec(LabStyleState *st, uint32_t group, uint8_t *out, uint32_t cap) {
    uint32_t pos = 0u;
#ifndef S5_HOST_TEST
    uint16_t live_ps = lab_ps_s5_to_ptp(*(const volatile uint8_t *)(uintptr_t)LAB_VA_PHOTO_STYLE);
#else
    uint16_t live_ps = 0u;
#endif

    if (group == 0x02000010u) {
        /* PhotoStyle 1 group (p205s6/p0.java) */
        pos = lab_tlv_u16(out, pos, cap, 0x02000011u, live_ps);
        pos = lab_tlv_u16(out, pos, cap, 0x02000012u, st->contrast);
        pos = lab_tlv_u16(out, pos, cap, 0x02000013u, st->sharpness);
        pos = lab_tlv_u16(out, pos, cap, 0x02000014u, st->nr);
        pos = lab_tlv_u16(out, pos, cap, 0x02000015u, st->saturation);
        pos = lab_tlv_u16(out, pos, cap, 0x02000016u, 0xFFFFu);
        pos = lab_tlv_u16(out, pos, cap, 0x02000017u, 0u);
        pos = lab_tlv_u16(out, pos, cap, 0x02000018u, st->grain);
        pos = lab_tlv_u16(out, pos, cap, 0x0200001Au, 0u);
        pos = lab_tlv_u16(out, pos, cap, 0x0200001Bu, st->highlight);
        pos = lab_tlv_u16(out, pos, cap, 0x0200001Cu, st->shadow);
        pos = lab_tlv_u32(out, pos, cap, 0x0200001Du, st->iso);
        pos = lab_tlv_u16(out, pos, cap, 0x0200001Eu, st->wb);
        pos = lab_tlv_u16(out, pos, cap, 0x0200001Fu, live_ps);
        return pos;
    }
    if (group == 0x020001F0u) {
        /* PhotoStyle 2 / Real Time LUT group (p205s6/o0.java) */
        pos = lab_tlv_u16(out, pos, cap, 0x020001F1u, 0u); /* DualNativeISO */
        pos = lab_tlv_u16(out, pos, cap, 0x020001F2u, st->color_noise);
        pos = lab_tlv_u16(out, pos, cap, 0x020001F3u, st->lut1_en);
        pos = lab_tlv_u16(out, pos, cap, 0x020001F6u, st->gain);
        pos = lab_tlv_u16(out, pos, cap, 0x020001F7u, st->base_style);
        pos = lab_tlv_u16(out, pos, cap, 0x020001F8u, st->lut2_en);
        pos = lab_tlv_u16(out, pos, cap, 0x020001F9u, st->lut1_conc);
        pos = lab_tlv_u16(out, pos, cap, 0x020001FAu, st->lut2_conc);
        pos = lab_tlv_u16(out, pos, cap, 0x020001FBu, st->lut1_slot);
        pos = lab_tlv_u16(out, pos, cap, 0x020001FCu, st->lut2_slot);
        return pos;
    }
    if (group == 0x02000221u) {
        return lab_emit_mystyle_disp_221(st, out, 0u, cap);
    }
    if (group == 0x02000222u) {
        return lab_emit_stdstyle_disp_222(st, out, 0u, cap);
    }
    if (group == 0x0200022Au) {
        return lab_emit_mystyle_rename_22a(st, out, 0u, cap);
    }
    if (group == 0x02000220u) {
        /* MyPhotoStyle All (p205s6/S.java:47-67 parses 0x02000221..0x02000229) */
        pos = lab_emit_mystyle_disp_221(st, out, pos, cap);
        pos = lab_emit_stdstyle_disp_222(st, out, pos, cap);
        pos = lab_tlv_u16(out, pos, cap, 0x02000223u, st->cur_my_style);
        if (pos + 12u <= cap) {
            s5_wr_u32le(out + pos + 0u, 0x02000224u);
            s5_wr_u32le(out + pos + 4u, 4u);
            s5_wr_u16le(out + pos + 8u, st->cur_my_style);
            s5_wr_u16le(out + pos + 10u, 1u);
            pos += 12u;
        }
        pos = lab_tlv_u16(out, pos, cap, 0x02000225u, 1u); /* ISOValueDisplaySetting */
        pos = lab_tlv_u16(out, pos, cap, 0x02000226u, 1u); /* WBValueDisplaySetting */
        pos = lab_tlv_u16(out, pos, cap, 0x02000227u, 0u); /* CallMyPhotoStyleChange */
        pos = lab_tlv_u16(out, pos, cap, 0x02000228u, 0u); /* CallSleepModeSetting */
        pos = lab_tlv_u16(out, pos, cap, 0x02000229u, 0u); /* CallPowerSWSetting */
        return pos;
    }
    return 0u;
}

static int lab_style_handle_set_rec(LabStyleState *st, uint32_t tag, const uint8_t *pay, uint32_t len) {
    if (!st || !pay || len < 8u) return -1;
    uint32_t vlen = s5_rd_u32le(pay + 4u);
    const uint8_t *v = pay + 8u;
    if (vlen > len - 8u) vlen = len - 8u;
    uint16_t u16v = (vlen >= 2u) ? s5_rd_u16le(v) : 0u;
    uint32_t u32v = (vlen >= 4u) ? s5_rd_u32le(v) : (uint32_t)u16v;

    switch (tag) {
    case 0x02000011u:
    case 0x0200001Fu: {
        uint8_t s5_ps = 0u;
        if (lab_ps_ptp_to_s5(u16v, &s5_ps)) {
#ifndef S5_HOST_TEST
            *(volatile uint8_t *)(uintptr_t)LAB_VA_PHOTO_STYLE = s5_ps;
#else
            (void)s5_ps;
#endif
        }
        break;
    }
    case 0x02000012u: st->contrast    = u16v; break;
    case 0x02000013u: st->sharpness   = u16v; break;
    case 0x02000014u: st->nr          = u16v; break;
    case 0x02000015u: st->saturation  = u16v; break;
    case 0x02000018u: st->grain       = u16v; break;
    case 0x0200001Bu: st->highlight   = u16v; break;
    case 0x0200001Cu: st->shadow      = u16v; break;
    case 0x0200001Du: st->iso         = u32v; break;
    case 0x0200001Eu: st->wb          = u16v; break;
    case 0x020001F2u: st->color_noise = u16v; break;
    case 0x020001F3u: st->lut1_en     = u16v ? 1u : 0u; break;
    case 0x020001F6u: st->gain        = u16v; break;
    case 0x020001F7u: st->base_style  = u16v; break;
    case 0x020001F8u: st->lut2_en     = u16v ? 1u : 0u; break;
    case 0x020001F9u: st->lut1_conc   = u16v; break;
    case 0x020001FAu: st->lut2_conc   = u16v; break;
    case 0x020001FBu: st->lut1_slot   = u16v; break;
    case 0x020001FCu: st->lut2_slot   = u16v; break;
    case 0x02000221u:
        if (vlen >= 4u) {
            uint16_t slot = s5_rd_u16le(v);
            uint16_t vis  = s5_rd_u16le(v + 2u);
            if (slot >= 19u && slot < 19u + LAB_MYSTYLE_COUNT)
                st->my_vis[slot - 19u] = vis ? 1u : 0u;
        }
        break;
    case 0x02000222u:
        if (vlen >= 4u) {
            uint16_t sid = s5_rd_u16le(v);
            uint16_t vis = s5_rd_u16le(v + 2u);
            for (uint32_t i = 0u; i < LAB_STD_STYLE_COUNT; ++i) {
                if (k_lab_std_styles[i] == sid) {
                    st->std_vis[i] = vis ? 1u : 0u;
                    break;
                }
            }
        }
        break;
    case 0x02000223u:
        if (u16v >= 19u && u16v < 19u + LAB_MYSTYLE_COUNT)
            st->cur_my_style = u16v;
        break;
    case 0x0200022Au:
        if (vlen >= 25u) {
            uint16_t slot = s5_rd_u16le(v);
            if (slot >= 19u && slot < 19u + LAB_MYSTYLE_COUNT) {
                uint32_t idx = slot - 19u;
                for (uint32_t k = 0u; k < 23u; ++k)
                    st->my_name[idx][k] = (char)v[2u + k];
                st->my_name[idx][23] = '\0';
            }
        }
        break;
    default:
        break;
    }
    return 0;
}

static int lab_style_handle_ctrl(LabStyleState *st, uint32_t tag, const uint8_t *pay, uint32_t len) {
    (void)st; (void)tag; (void)pay; (void)len;
    return st ? 0 : -1;
}

/* Build 0x9414 0x0D800012 (RecommendImageQualityList): 640x480 @ 30fps */
static uint32_t lab_style_build_lv_qual_list(uint8_t *out, uint32_t cap) {
    if (cap < 20u) return 0u;
    s5_wr_u32le(out + 0u,  0x0D800012u);
    s5_wr_u32le(out + 4u,  12u);   /* 4B hdr + 1 * 8B entry */
    s5_wr_u16le(out + 8u,  1u);    /* count = 1 */
    s5_wr_u16le(out + 10u, 0u);    /* reserved */
    s5_wr_u16le(out + 12u, 640u);  /* width */
    s5_wr_u16le(out + 14u, 480u);  /* height */
    s5_wr_u16le(out + 16u, 1u);    /* param3 */
    s5_wr_u16le(out + 18u, 30u);   /* fps/quality */
    return 20u;
}

#endif /* S5_LAB_STYLE_H */
