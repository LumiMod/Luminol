#ifndef S5_RANGE_SERVICE_H
#define S5_RANGE_SERVICE_H

#include <stdint.h>

/* Private, boot-only service shared by the playback client and paired Core. */
#define S5_RANGE_SERVICE_ID 0x30325544u
typedef struct {
    uint32_t version, size;
    uint32_t (*connect)(void);
    uint32_t (*poll)(void);
    uint32_t (*value)(uint32_t field);
    uint32_t (*note)(uint32_t event);
} S5RangeService;

extern const S5RangeService pair_service;
void pair_close(void);
void pair_window(uint32_t open);
#endif
