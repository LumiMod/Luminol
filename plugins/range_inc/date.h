#ifndef RANGE_DATE_H
#define RANGE_DATE_H

/* Day numbers in the camera's supported calendar. Zero means invalid. */
static uint32_t date_day(uint32_t year, uint32_t month, uint32_t day) {
    static const uint8_t month_lengths[] = {31,28,31,30,31,30,31,31,30,31,30,31};
    if (year < 2000u || year > 2099u || month < 1u || month > 12u || !day) return 0;
    uint32_t leap = year % 4u == 0u;
    if (day > month_lengths[month - 1u] + (month == 2u ? leap : 0u)) return 0;
    uint32_t elapsed = year - 2000u;
    uint32_t ordinal = elapsed * 365u + (elapsed + 3u) / 4u + day;
    for (uint32_t i = 1u; i < month; ++i) ordinal += month_lengths[i - 1u];
    return ordinal + (month > 2u ? leap : 0u);
}

#ifdef S5_HOST_TEST
uint32_t range_test_today(void);
static uint32_t camera_today(void) {
    return range_test_today();
}
#else
/* DC-S5 V2.90 live RTC, shared with lut17 and netssh. Read only. */
static uint32_t read_today(void) {
    const volatile uint8_t *rtc = (const volatile uint8_t *)(uintptr_t)0x08AA047Au;
    uint32_t year = (uint32_t)rtc[0] | ((uint32_t)rtc[1] << 8);
    uint32_t month = rtc[2], day = rtc[3];
    return date_day(year, month, day);
}
static uint32_t camera_today(void) {
    for (uint32_t tries = 0u; tries < 4u; ++tries) {
        uint32_t before = read_today();
        __asm__ volatile("dmb sy" ::: "memory");
        if (before && before == read_today()) return before;
    }
    return 0;
}
#endif

static int date_matches(uint32_t filter, uint32_t today, uint32_t file_day) {
    if (!filter) return 1;
    if (!file_day || file_day > today) return 0;
    uint32_t age = today - file_day;
    if (filter == 1u) return age < 3u;
    if (filter == 2u) return age < 7u;
    return age >= 7u;
}

#endif
