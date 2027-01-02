#ifndef LUMISENS_EXPOSURE_H
#define LUMISENS_EXPOSURE_H
// DC-S5 2.90 preview Tv and relative Sv in Q8 (Luminol timelaps.c).
// Av is provisional: first field of the Av/Tv/Sv candidate tuple.
#include "pose.h"

typedef struct {
    int p, w, h;
} LsCanvas;
static void ls_box(LsCanvas c, int x, int y, int w, int h, int radius, uint32_t ink) {
    LsRect r = {x, y, w, h};
    if (ls_map(c.p, c.w, c.h, &r)) ls_fill(r.x, r.y, r.w, r.h, radius, ink);
}
static int ls_step(int v) { return (v * 3 + (v < 0 ? -128 : 128)) / 256; }
static void ls_text(LsCanvas c, int x, int y, const char *s, uint32_t ink) {
    // Seven segments plus seconds marks, slash and decimal. Rotate every stroke.
    static const uint8_t digits[] = {63, 6, 91, 79, 102, 109, 125, 7, 127, 111};
    static const uint8_t seg[7][4] = {{1, 0, 11, 3},  {10, 1, 3, 11}, {10, 12, 3, 11}, {1, 21, 11, 3},
                                      {0, 12, 3, 11}, {0, 1, 3, 11},  {1, 10, 11, 3}};
    for (; *s; s++) {
        char ch = *s;
        if (ch == 'S' && s[1] == 0) {
            ls_box(c, x, y, 3, 8, 1, ink);
            ls_box(c, x + 6, y, 3, 8, 1, ink);
            continue;
        }
        if (ch == '.') {
            ls_box(c, x, y + 20, 4, 4, 1, ink);
            x += 7;
            continue;
        }
        if (ch == '/') {
            for (int j = 0; j < 6; j++)
                ls_box(c, x + 10 - 2 * j, y + 4 * j, 4, 5, 1, ink);
        } else {
            unsigned mask = ch >= '0' && ch <= '9' ? digits[ch - '0'] : ch == 'F' ? 113 : 64;
            for (int j = 0; j < 7; j++)
                if (mask & (1u << j)) ls_box(c, x + seg[j][0], y + seg[j][1], seg[j][2], seg[j][3], 1, ink);
        }
        x += 17;
    }
}
static void ls_exposure(int p, int w, int h, int16_t raw_tv, int16_t raw_av, int16_t raw_sv) {
    static const char speeds[][8] = {
        "60S",    "50S",    "40S",    "30S",    "25S",     "20S",     "15S",    "13S",    "10S",
        "8S",     "6S",     "5S",     "4S",     "3.2S",    "2.5S",    "2S",     "1.6S",   "1.3S",
        "1S",     "1/1.3",  "1/1.6",  "1/2",    "1/2.5",   "1/3.2",   "1/4",    "1/5",    "1/6",
        "1/8",    "1/10",   "1/13",   "1/15",   "1/20",    "1/25",    "1/30",   "1/40",   "1/50",
        "1/60",   "1/80",   "1/100",  "1/125",  "1/160",   "1/200",   "1/250",  "1/320",  "1/400",
        "1/500",  "1/640",  "1/800",  "1/1000", "1/1250",  "1/1600",  "1/2000", "1/2500", "1/3200",
        "1/4000", "1/5000", "1/6400", "1/8000", "1/10000", "1/13000", "1/16000"};
    static const char iso[][7] = {"50",    "64",     "80",     "100",    "125",   "160",   "200",   "250",
                                  "320",   "400",    "500",    "640",    "800",   "1000",  "1250",  "1600",
                                  "2000",  "2500",   "3200",   "4000",   "5000",  "6400",  "8000",  "10000",
                                  "12800", "16000",  "20000",  "25600",  "32000", "40000", "51200", "64000",
                                  "80000", "102400", "128000", "160000", "204800"};
    static const char aperture[][4] = {"1.0", "1.1", "1.2", "1.4", "1.6", "1.8", "2.0", "2.2", "2.5", "2.8",
                                       "3.2", "3.5", "4.0", "4.5", "5.0", "5.6", "6.3", "7.1", "8",   "9",
                                       "10",  "11",  "13",  "14",  "16",  "18",  "20",  "22",  "25",  "29",
                                       "32",  "36",  "40",  "45",  "51",  "57",  "64"};
    int portrait = p == LS_UP || p == LS_DOWN;
    int x = ((portrait ? h : w) - 420) / 2, y = portrait ? w - 44 - 8 : h - 112;
    if (p <= LS_NORMAL || x < 0 || y < 0) return;
    int tv = ls_step(raw_tv);
    int av = ls_step(raw_av);
    int sv = ls_step(raw_sv);
    LsCanvas c = {p, w, h};
    const uint32_t white = 0xffffffffu, mint = 0x36e3ccffu;
    ls_box(c, x, y, 420, 44, 9, 0x101820dfu);
    ls_box(c, x + 137, y + 10, 2, 24, 0, 0x66717affu);
    ls_box(c, x + 234, y + 10, 2, 24, 0, 0x66717affu);
    ls_text(c, x + 10, y + 10, tv >= -18 && tv <= 42 ? speeds[tv + 18] : "--", white);
    // Center the complete aperture label between dividers. Zero may mean no lens.
    const char *value = av > 0 && av <= 36 ? aperture[av] : "--";
    int width = 17;
    for (const char *s = value; *s; s++)
        width += *s == '.' ? 7 : 17;
    int fx = x + 139 + (95 - width + 4) / 2;
    ls_text(c, fx, y + 10, "F", 0xffbb44ffu);
    ls_text(c, fx + 17, y + 10, value, white);
    // Compact lettering to distinguish ISO from the digits 150.
    ls_box(c, x + 247, y + 14, 9, 2, 0, mint);
    ls_box(c, x + 250, y + 16, 3, 12, 0, mint);
    ls_box(c, x + 247, y + 28, 9, 2, 0, mint);
    for (int j = 0; j < 3; j++)
        ls_box(c, x + 260, y + 14 + 7 * j, 11, 2, 1, mint);
    ls_box(c, x + 259, y + 15, 3, 7, 1, mint);
    ls_box(c, x + 269, y + 22, 3, 7, 1, mint);
    ls_box(c, x + 276, y + 14, 14, 16, 5, mint);
    ls_box(c, x + 279, y + 16, 8, 12, 3, 0x101820ffu);
    ls_text(c, x + 305, y + 10, sv >= -3 && sv <= 33 ? iso[sv + 3] : "--", white);
}
#endif
