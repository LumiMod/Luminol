#ifndef S5_HDRGM_MATH_H
#define S5_HDRGM_MATH_H

/* ============================================================================
 * Luminol HDR Gain Map Fixed-Point Math & Tone-Mapping LUT Generator
 *
 * 100% Zero-libc, freestanding C (compiles identically on ARMv7-A
 * Cortex-A7 Thumb-2 and host clang/gcc tests).
 *
 * Conventions:
 *   - Linear luminance is Q12 unsigned (4096 = 1.0 SDR diffuse white).
 *   - Peak represented luminance = 65535 / 4096 = ~16.0x (+4.0 EV headroom).
 *   - Gain map follows ISO/TS 21496-1 & Ultra HDR log2 ratio convention:
 *       g = log2((L_hdr + offset) / (L_sdr + offset))
 *       gain_u8 = clamp(round(g / max_stops * 255), 0, 255)
 *     with offset_sdr = offset_hdr = 1/64 (64 in Q12), gamma = 1.0,
 *     gain_map_min = 0.0, gain_map_max = max_stops (2.0 / 3.0 / 4.0 EV).
 * ============================================================================ */

#include <stdint.h>

#define HDRGM_CS_VLOG       0u
#define HDRGM_CS_HLG        1u

#define HDRGM_OFFSET_Q12    64u   /* 1/64 = 0.015625 in Q12 (ISO 21496-1 offset) */

typedef struct {
    uint8_t  y_sdr[256];      /* Input Y [0..255] -> SDR Y [0..255] */
    uint8_t  gm_u8[256];      /* Input Y [0..255] -> Gain Map [0..255] */
    uint16_t c_scale[256];    /* Input Y [0..255] -> Chroma scale (Q8, 256=1.0) */
    uint8_t  input_cs;        /* HDRGM_CS_VLOG or HDRGM_CS_HLG */
    uint8_t  max_stops_q2;    /* Max headroom in 1/4 EV (e.g. 8=2.0EV, 12=3.0EV, 16=4.0EV) */
    uint16_t _pad;
} HdrGmLut;

/* Panasonic V-Log 8-bit Y -> Linear Luminance Q12 (diffuse white 90% = 4096) */
static const uint16_t k_hdrgm_vlog_lin_q12[256] = {
        0u,     0u,     0u,     0u,     0u,     0u,     0u,     0u,     0u,     0u,     0u,     0u,     0u,     0u,     0u,     0u,
        0u,     0u,     0u,     0u,     0u,     0u,     0u,     0u,     0u,     0u,     0u,     0u,     0u,     0u,     0u,     0u,
        0u,     4u,     7u,    10u,    13u,    16u,    20u,    23u,    26u,    29u,    32u,    35u,    39u,    42u,    45u,    48u,
       52u,    55u,    59u,    62u,    66u,    70u,    75u,    79u,    83u,    88u,    93u,    98u,   103u,   109u,   114u,   120u,
      126u,   133u,   139u,   146u,   153u,   161u,   168u,   176u,   184u,   193u,   202u,   211u,   220u,   230u,   241u,   251u,
      262u,   274u,   286u,   298u,   311u,   325u,   338u,   353u,   368u,   383u,   399u,   416u,   433u,   452u,   470u,   490u,
      510u,   531u,   552u,   575u,   598u,   623u,   648u,   674u,   701u,   730u,   759u,   789u,   821u,   854u,   888u,   923u,
      960u,   998u,  1037u,  1078u,  1121u,  1165u,  1211u,  1259u,  1308u,  1360u,  1413u,  1468u,  1526u,  1585u,  1647u,  1712u,
     1778u,  1848u,  1919u,  1994u,  2072u,  2152u,  2236u,  2322u,  2412u,  2506u,  2603u,  2703u,  2808u,  2916u,  3029u,  3146u,
     3267u,  3393u,  3524u,  3660u,  3801u,  3947u,  4099u,  4256u,  4420u,  4590u,  4766u,  4949u,  5139u,  5337u,  5542u,  5754u,
     5975u,  6204u,  6442u,  6689u,  6945u,  7211u,  7487u,  7774u,  8072u,  8381u,  8702u,  9035u,  9380u,  9739u, 10112u, 10499u,
    10900u, 11317u, 11749u, 12199u, 12665u, 13149u, 13651u, 14173u, 14714u, 15276u, 15860u, 16465u, 17094u, 17747u, 18424u, 19128u,
    19858u, 20616u, 21403u, 22220u, 23068u, 23948u, 24862u, 25811u, 26795u, 27818u, 28879u, 29981u, 31124u, 32312u, 33544u, 34823u,
    36152u, 37530u, 38962u, 40447u, 41990u, 43591u, 45253u, 46979u, 48770u, 50629u, 52559u, 54563u, 56643u, 58803u, 61044u, 63372u,
    65535u, 65535u, 65535u, 65535u, 65535u, 65535u, 65535u, 65535u, 65535u, 65535u, 65535u, 65535u, 65535u, 65535u, 65535u, 65535u,
    65535u, 65535u, 65535u, 65535u, 65535u, 65535u, 65535u, 65535u, 65535u, 65535u, 65535u, 65535u, 65535u, 65535u, 65535u, 65535u,
};

/* ITU-R BT.2100 HLG 8-bit Y -> Relative Display Linear Q12 (75% = 4096) */
static const uint16_t k_hdrgm_hlg_lin_q12[256] = {
        0u,     0u,     0u,     0u,     0u,     1u,     1u,     1u,     2u,     2u,     3u,     4u,     5u,     6u,     7u,     8u,
        9u,    11u,    12u,    14u,    15u,    17u,    19u,    21u,    23u,    26u,    28u,    30u,    33u,    36u,    39u,    42u,
       45u,    48u,    52u,    55u,    59u,    63u,    67u,    71u,    75u,    80u,    84u,    89u,    94u,    99u,   104u,   109u,
      115u,   120u,   126u,   132u,   138u,   144u,   150u,   157u,   163u,   170u,   177u,   184u,   191u,   199u,   206u,   214u,
      222u,   230u,   238u,   247u,   255u,   264u,   273u,   282u,   291u,   300u,   310u,   320u,   329u,   340u,   350u,   360u,
      371u,   381u,   392u,   404u,   415u,   426u,   438u,   450u,   462u,   474u,   486u,   499u,   511u,   524u,   537u,   550u,
      564u,   577u,   591u,   605u,   619u,   634u,   648u,   663u,   678u,   693u,   708u,   724u,   739u,   755u,   771u,   787u,
      804u,   820u,   837u,   854u,   871u,   889u,   906u,   924u,   942u,   960u,   979u,   997u,  1016u,  1035u,  1054u,  1073u,
     1093u,  1113u,  1133u,  1154u,  1176u,  1198u,  1221u,  1244u,  1268u,  1292u,  1317u,  1342u,  1368u,  1395u,  1423u,  1451u,
     1480u,  1509u,  1540u,  1571u,  1603u,  1635u,  1669u,  1703u,  1738u,  1774u,  1811u,  1849u,  1888u,  1927u,  1968u,  2010u,
     2053u,  2096u,  2141u,  2187u,  2235u,  2283u,  2333u,  2383u,  2436u,  2489u,  2544u,  2600u,  2658u,  2717u,  2777u,  2839u,
     2903u,  2968u,  3035u,  3103u,  3173u,  3245u,  3319u,  3395u,  3472u,  3552u,  3633u,  3717u,  3802u,  3890u,  3980u,  4073u,
     4167u,  4264u,  4364u,  4466u,  4570u,  4677u,  4787u,  4900u,  5016u,  5134u,  5256u,  5380u,  5508u,  5639u,  5773u,  5910u,
     6052u,  6196u,  6345u,  6497u,  6653u,  6813u,  6977u,  7145u,  7317u,  7494u,  7675u,  7861u,  8051u,  8247u,  8447u,  8652u,
     8863u,  9079u,  9301u,  9528u,  9761u,  9999u, 10244u, 10495u, 10753u, 11017u, 11287u, 11565u, 11849u, 12141u, 12440u, 12747u,
    13062u, 13385u, 13716u, 14055u, 14403u, 14760u, 15125u, 15501u, 15885u, 16280u, 16684u, 17099u, 17525u, 17961u, 18408u, 18867u,
};

/* Linear [0..1] (256 steps) -> sRGB 8-bit OETF */
static const uint8_t k_hdrgm_srgb_oetf[257] = {
      0u,  13u,  22u,  28u,  34u,  38u,  42u,  46u,  49u,  53u,  56u,  58u,  61u,  64u,  66u,  68u,
     71u,  73u,  75u,  77u,  79u,  81u,  83u,  85u,  86u,  88u,  90u,  91u,  93u,  95u,  96u,  98u,
     99u, 101u, 102u, 103u, 105u, 106u, 107u, 109u, 110u, 111u, 113u, 114u, 115u, 116u, 118u, 119u,
    120u, 121u, 122u, 123u, 124u, 126u, 127u, 128u, 129u, 130u, 131u, 132u, 133u, 134u, 135u, 136u,
    137u, 138u, 139u, 140u, 141u, 142u, 143u, 144u, 145u, 145u, 146u, 147u, 148u, 149u, 150u, 151u,
    152u, 153u, 153u, 154u, 155u, 156u, 157u, 158u, 158u, 159u, 160u, 161u, 162u, 162u, 163u, 164u,
    165u, 166u, 166u, 167u, 168u, 169u, 169u, 170u, 171u, 172u, 172u, 173u, 174u, 174u, 175u, 176u,
    177u, 177u, 178u, 179u, 179u, 180u, 181u, 181u, 182u, 183u, 184u, 184u, 185u, 186u, 186u, 187u,
    188u, 188u, 189u, 189u, 190u, 191u, 191u, 192u, 193u, 193u, 194u, 195u, 195u, 196u, 196u, 197u,
    198u, 198u, 199u, 199u, 200u, 201u, 201u, 202u, 202u, 203u, 204u, 204u, 205u, 205u, 206u, 207u,
    207u, 208u, 208u, 209u, 209u, 210u, 211u, 211u, 212u, 212u, 213u, 213u, 214u, 214u, 215u, 216u,
    216u, 217u, 217u, 218u, 218u, 219u, 219u, 220u, 220u, 221u, 221u, 222u, 223u, 223u, 224u, 224u,
    225u, 225u, 226u, 226u, 227u, 227u, 228u, 228u, 229u, 229u, 230u, 230u, 231u, 231u, 232u, 232u,
    233u, 233u, 234u, 234u, 235u, 235u, 236u, 236u, 237u, 237u, 238u, 238u, 239u, 239u, 239u, 240u,
    240u, 241u, 241u, 242u, 242u, 243u, 243u, 244u, 244u, 245u, 245u, 246u, 246u, 246u, 247u, 247u,
    248u, 248u, 249u, 249u, 250u, 250u, 251u, 251u, 251u, 252u, 252u, 253u, 253u, 254u, 254u, 255u,
    255u,
};

/* log2(1 + k/64) in Q12 [0..4096] for k = 0..64 */
static const uint16_t k_hdrgm_log2_q12[65] = {
        0u,    92u,   182u,   271u,   358u,   445u,   530u,   613u,   696u,   778u,   858u,   937u,  1016u,  1093u,  1169u,  1244u,
     1319u,  1392u,  1465u,  1536u,  1607u,  1677u,  1746u,  1814u,  1882u,  1949u,  2015u,  2080u,  2145u,  2208u,  2272u,  2334u,
     2396u,  2457u,  2518u,  2578u,  2637u,  2696u,  2754u,  2812u,  2869u,  2926u,  2982u,  3037u,  3092u,  3146u,  3200u,  3254u,
     3307u,  3359u,  3412u,  3463u,  3514u,  3565u,  3615u,  3665u,  3715u,  3764u,  3812u,  3861u,  3908u,  3956u,  4003u,  4050u,
     4096u,
};

/* Fixed-point log2(x) in Q12 for x >= 1.
 * Returns floor(log2(x))*4096 + frac_q12 (accuracy < 0.003 EV). */
static inline uint32_t hdrgm_log2_q12(uint32_t x) {
    if (x <= 1u) return 0u;
    uint32_t msb = 31u - (uint32_t)__builtin_clz(x);
    uint32_t norm;
    if (msb >= 12u) {
        norm = (x >> (msb - 12u)) & 0xFFFu;
    } else {
        norm = (x << (12u - msb)) & 0xFFFu;
    }
    uint32_t idx  = norm >> 6;         /* 0..63 */
    uint32_t frac = norm & 63u;        /* 0..63 */
    uint32_t v0   = k_hdrgm_log2_q12[idx];
    uint32_t v1   = k_hdrgm_log2_q12[idx + 1u];
    uint32_t interp = v0 + (((v1 - v0) * frac + 32u) >> 6);
    return (msb << 12) + interp;
}

/* Piecewise linear sRGB OETF from linear Q12 [0..4096] -> 8-bit [0..255] */
static inline uint8_t hdrgm_lin_q12_to_srgb8(uint32_t lin_q12) {
    if (lin_q12 >= 4096u) return 255u;
    uint32_t idx  = lin_q12 >> 4;      /* 0..255 */
    uint32_t frac = lin_q12 & 15u;     /* 0..15 */
    uint32_t v0   = k_hdrgm_srgb_oetf[idx];
    uint32_t v1   = k_hdrgm_srgb_oetf[idx + 1u];
    uint32_t out  = v0 + (((v1 - v0) * frac + 8u) >> 4);
    return (uint8_t)(out > 255u ? 255u : out);
}

/* Rebuild 256-entry SDR Tone Map + Gain Map + Chroma Scale LUTs (pure integer).
 * max_stops_q2: headroom in 0.25 EV units (8 = +2.0 EV, 12 = +3.0 EV, 16 = +4.0 EV). */
static inline void hdrgm_rebuild_luts(HdrGmLut *lut, uint8_t input_cs, uint8_t max_stops_q2) {
    if (!lut) return;
    if (max_stops_q2 < 4u)  max_stops_q2 = 4u;
    if (max_stops_q2 > 20u) max_stops_q2 = 20u;

    const uint16_t *lin_tbl = (input_cs == HDRGM_CS_HLG) ? k_hdrgm_hlg_lin_q12 : k_hdrgm_vlog_lin_q12;
    uint32_t max_stops_q12 = ((uint32_t)max_stops_q2) << 10; /* stops * 4096 */
    for (uint32_t i = 0u; i < 256u; ++i) {
        uint32_t l_hdr = (uint32_t)lin_tbl[i];
        uint32_t l_sdr;
        if (l_hdr <= 3072u) {
            l_sdr = l_hdr;
        } else {
            uint32_t excess = l_hdr - 3072u;
            l_sdr = 3072u + (excess * 1024u) / (excess + 1024u);
            if (l_sdr > 4096u) l_sdr = 4096u;
        }

        uint8_t y_sdr = hdrgm_lin_q12_to_srgb8(l_sdr);
        lut->y_sdr[i] = y_sdr;

        uint32_t num = l_hdr + HDRGM_OFFSET_Q12;
        uint32_t den = l_sdr + HDRGM_OFFSET_Q12;
        uint32_t g_q12 = 0u;
        if (num > den) {
            uint32_t ln = hdrgm_log2_q12(num);
            uint32_t ld = hdrgm_log2_q12(den);
            g_q12 = (ln > ld) ? (ln - ld) : 0u;
        }
        uint32_t gm_u8 = (g_q12 * 255u + (max_stops_q12 >> 1)) / max_stops_q12;
        if (gm_u8 > 255u) gm_u8 = 255u;
        lut->gm_u8[i] = (uint8_t)gm_u8;

        uint32_t base_c = (input_cs == HDRGM_CS_VLOG) ? 312u : 256u;
        if (l_hdr > 3072u) {
            uint32_t ratio_q8 = (l_sdr * 256u) / l_hdr;
            uint32_t atten = 128u + (ratio_q8 >> 1);
            base_c = (base_c * atten) >> 8;
        }
        if (base_c > 384u) base_c = 384u;
        lut->c_scale[i] = (uint16_t)base_c;
    }
    /* Publish metadata last after all 256 table entries are populated */
    lut->input_cs     = input_cs;
    lut->max_stops_q2 = max_stops_q2;
}

#endif /* S5_HDRGM_MATH_H */
