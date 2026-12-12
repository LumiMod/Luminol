/* DC-S5 playback file range selection for Luminol ABI v3.
 * Uses one DCIM folder and one file type at a time.
 */
#include "s5_plugin_abi.h"
#include "range_inc/selection.h"
#include "range_inc/rating.h"
#include "range_inc/date.h"

#define RANGE_FOURCC 0x474E4152u /* RANG */
#define MAX_FOLDERS 900u
#define MAX_FILES 9999u
#define PAGE_ROWS 4u
#define HEADER_BYTES (128u * 1024u)
#define BLOCKED_ATTR (S5_DIR_ATTR_RDONLY | S5_DIR_ATTR_HIDDEN | S5_DIR_ATTR_SYSTEM | \
                      S5_DIR_ATTR_VOLUME | S5_DIR_ATTR_DIR)
#define REVIEW_MS 30000u

typedef struct {
    uint64_t size;
    uint32_t attr;
    uint16_t time[6];
    char name[13];
} Photo;

typedef struct {
    Photo by_number[MAX_FILES];
    Photo companion[MAX_FILES];
    uint16_t order[MAX_FILES];
    char folders[MAX_FOLDERS][9];
    uint8_t header[HEADER_BYTES] __attribute__((aligned(64)));
} Catalog;

typedef struct {
    uint32_t index;
    uint32_t fingerprint;
    uint8_t eligible;
    uint8_t seen;
    uint8_t companion_seen;
} CheckedPhoto;

static const S5UiSvc *ui;
static const S5FsSvc *fs;
static const S5HeapSvc *heap;
static const S5SysSvc *sys;
static Catalog *catalog;
static uint32_t folder_count, photo_count;
static uint32_t folder_index, page_index, slot, format, date_filter, filter_today;
static uint32_t stopping;
static uint32_t io_active;
static uint32_t anchor, select_stage, confirm_started;
static Range selected;
static CheckedPhoto check[RANGE_LIMIT];
static uint8_t review_orig[RANGE_LIMIT];
static uint32_t review_hash[RANGE_LIMIT];
static int scan_conflict, review_pending;
static char directory[24];

static int strings_equal(const char *a, const char *b) {
    while (*a && *a == *b) { ++a; ++b; }
    return *a == *b;
}

static uint32_t append(char *dst, uint32_t at, uint32_t cap, const char *src) {
    while (*src && at + 1u < cap) dst[at++] = *src++;
    if (at < cap) dst[at] = '\0';
    return at;
}

static uint32_t number(char *dst, uint32_t at, uint32_t cap, uint32_t value) {
    char rev[10];
    uint32_t len = 0;
    do {
        rev[len++] = (char)('0' + value % 10u);
        value /= 10u;
    } while (value);
    while (len && at + 1u < cap) dst[at++] = rev[--len];
    if (at < cap) dst[at] = '\0';
    return at;
}

static int digit(char c) { return c >= '0' && c <= '9'; }

static int dcf_char(char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || digit(c) || c == '_';
}

static int photo_number(const char *name, uint32_t *type) {
    uint32_t n = 0u;
    for (uint32_t i = 0; i < 4u; ++i)
        if (!dcf_char(name[i])) return -1;
    for (uint32_t i = 4; i < 8u; ++i) {
        if (!digit(name[i])) return -1;
        n = n * 10u + (uint32_t)(name[i] - '0');
    }
    if (!n || name[8] != '.') return -1;
    char ext[4];
    for (uint32_t i = 0; i < 3u; ++i) {
        char c = name[9u + i];
        if (!c) return -1;
        ext[i] = c >= 'a' && c <= 'z' ? (char)(c - 'a' + 'A') : c;
    }
    ext[3] = '\0';
    if (name[12]) return -1;
    if (strings_equal(ext, "JPG")) *type = 0u;
    else if (strings_equal(ext, "RW2")) *type = 1u;
    else return -1;
    return (int)(n - 1u);
}

static Photo *photo(uint32_t index) {
    return &catalog->by_number[catalog->order[index]];
}

static void reset_selection(void) {
    select_stage = 0u;
    selected.count = 0u;
    review_pending = 0;
}

static void reset_files(void) {
    photo_count = 0u;
    page_index = 0u;
    reset_selection();
}

static int active(void) {
    return !__atomic_load_n(&stopping, __ATOMIC_ACQUIRE) && ui->is_open();
}

static int begin_io(void) {
    uint32_t idle = 0u;
    if (!__atomic_compare_exchange_n(&io_active, &idle, 1u, 0, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED))
        return 0;
    if (active()) return 1;
    __atomic_store_n(&io_active, 0u, __ATOMIC_RELEASE);
    return 0;
}

static void end_io(void) {
    __atomic_store_n(&io_active, 0u, __ATOMIC_RELEASE);
}

static uint32_t card_path(char path[24]) {
    return append(path, 0u, 24u, slot == 0u ? "A:\\DCIM" : "B:\\DCIM");
}

static void file_path(const Photo *p, char path[40]) {
    uint32_t at = append(path, 0u, 40u, directory);
    at = append(path, at, 40u, "\\");
    append(path, at, 40u, p->name);
}

static void alert(const char *title, const char *message) {
    if (!active()) return;
    S5UiDialogSpec dialog = {.title = title, .message = message};
    (void)ui->show_dialog(&dialog);
}

static int scan_folder(const S5DirEntry *e, void *ctx) {
    (void)ctx;
    if (!(e->attr & S5_DIR_ATTR_DIR) || (e->attr & (BLOCKED_ATTR & ~S5_DIR_ATTR_DIR)))
        return 1;
    const char *s = e->name;
    if (s[0] < '1' || s[0] > '9' || !digit(s[1]) || !digit(s[2])) return 1;
    for (uint32_t i = 3u; i < 8u; ++i)
        if (!dcf_char(s[i])) return 1;
    if (s[8]) return 1;
    uint32_t n = (uint32_t)(s[0] - '1') * 100u +
                 (uint32_t)(s[1] - '0') * 10u + (uint32_t)(s[2] - '0');
    char *dst = catalog->folders[n];
    if (dst[0] && !strings_equal(dst, s)) {
        scan_conflict = 1;
        return 0;
    }
    for (uint32_t i = 0u; i < 9u; ++i) dst[i] = s[i];
    return 1;
}

static void load_folders(void) {
    reset_files();
    folder_count = folder_index = 0u;
    if (!catalog) catalog = (Catalog *)heap->alloc(sizeof(Catalog), 64u);
    if (!catalog) {
        alert("首尾删除", "内存不足，无法读取照片。");
        return;
    }
    for (uint32_t i = 0; i < MAX_FOLDERS; ++i) catalog->folders[i][0] = '\0';
    card_path(directory);
    scan_conflict = 0;
    if (fs->dir_list(directory, scan_folder, 0) < 0 || scan_conflict) {
        alert("首尾删除", "无法读取 DCIM 文件夹。");
        return;
    }
    for (uint32_t i = 0; i < MAX_FOLDERS; ++i) {
        char *src = catalog->folders[i];
        if (src[0]) {
            char *dst = catalog->folders[folder_count++];
            for (uint32_t j = 0; j < 9u; ++j) dst[j] = src[j];
        }
    }
    if (!folder_count) alert("首尾删除", "当前卡槽没有可用的照片文件夹。");
}

static void find_folders(void *ctx) {
    (void)ctx;
    if (!begin_io()) return;
    load_folders();
    end_io();
}

static int scan_file(const S5DirEntry *e, void *ctx) {
    (void)ctx;
    uint32_t type;
    int n = photo_number(e->name, &type);
    if (n < 0 || (e->attr & (S5_DIR_ATTR_DIR | S5_DIR_ATTR_VOLUME))) return 1;
    Photo *p = type == format ? &catalog->by_number[n] : &catalog->companion[n];
    if (p->name[0]) {
        scan_conflict = 1;
        return 0;
    }
    p->size = e->size;
    p->attr = e->attr;
    p->time[0] = e->year;
    p->time[1] = e->month;
    p->time[2] = e->day;
    p->time[3] = e->hour;
    p->time[4] = e->minute;
    p->time[5] = e->second;
    for (uint32_t i = 0; i < sizeof(p->name); ++i) p->name[i] = e->name[i];
    return 1;
}

static void load_photos(void) {
    reset_files();
    if (!folder_count) {
        alert("首尾删除", "请先读取文件夹。");
        return;
    }
    filter_today = date_filter ? camera_today() : 0u;
    if (date_filter && !filter_today) {
        alert("相机日期不可用", "请先检查相机时钟，再读取照片。");
        return;
    }
    uint32_t at = card_path(directory);
    at = append(directory, at, sizeof(directory), "\\");
    append(directory, at, sizeof(directory), catalog->folders[folder_index]);
    scan_conflict = 0;
    for (uint32_t i = 0; i < MAX_FILES; ++i) {
        catalog->by_number[i].name[0] = '\0';
        catalog->companion[i].name[0] = '\0';
    }
    if (fs->dir_list(directory, scan_file, 0) < 0 || scan_conflict) {
        alert("首尾删除", "读取照片失败或照片编号重复。");
        return;
    }
    for (uint32_t i = 0; i < MAX_FILES; ++i) {
        const Photo *p = &catalog->by_number[i];
        if (p->name[0] && date_matches(date_filter, filter_today,
                date_day(p->time[0], p->time[1], p->time[2])))
            catalog->order[photo_count++] = (uint16_t)i;
    }
    if (!photo_count) alert("首尾删除", "没有符合当前格式和日期的照片。");
}

static void find_photos(void *ctx) {
    (void)ctx;
    if (!begin_io()) return;
    load_photos();
    end_io();
}

static int same_entry(const Photo *p, const S5DirEntry *e) {
    return strings_equal(p->name, e->name) && p->size == e->size && p->attr == e->attr &&
           p->time[0] == e->year && p->time[1] == e->month && p->time[2] == e->day &&
           p->time[3] == e->hour && p->time[4] == e->minute && p->time[5] == e->second;
}

/* Detect stale selections before unlinking any photo. Check all first 100
 * positions, including protected ones. New files beyond the range are fine. */
static int check_file(const S5DirEntry *e, void *ctx) {
    (void)ctx;
    uint32_t type;
    int n = photo_number(e->name, &type);
    if (n < 0 || (e->attr & (S5_DIR_ATTR_DIR | S5_DIR_ATTR_VOLUME))) return 1;
    for (uint32_t i = 0; i < selected.count; ++i) {
        CheckedPhoto *c = &check[i];
        if (catalog->order[c->index] == (uint32_t)n) {
            int primary = type == format;
            uint8_t *seen = primary ? &c->seen : &c->companion_seen;
            const Photo *p = primary ? photo(c->index) : &catalog->companion[n];
            if (*seen || !same_entry(p, e)) {
                scan_conflict = 1;
                return 0;
            }
            *seen = 1u;
            return 1;
        }
    }
    uint32_t a = catalog->order[range_at(selected, 0u)];
    uint32_t b = catalog->order[range_at(selected, selected.count - 1u)];
    if (type == format && (uint32_t)n >= (a < b ? a : b) && (uint32_t)n <= (a > b ? a : b) &&
        date_matches(date_filter, filter_today, date_day(e->year, e->month, e->day))) {
        scan_conflict = 1;
        return 0;
    }
    return 1;
}

static int check_directory(void) {
    if (!active() || (date_filter && camera_today() != filter_today)) return 0;
    for (uint32_t i = 0; i < selected.count; ++i) {
        check[i].index = range_at(selected, i);
        check[i].seen = 0u;
        check[i].companion_seen = 0u;
    }
    scan_conflict = 0;
    if (fs->dir_list(directory, check_file, 0) < 0 || scan_conflict) return 0;
    for (uint32_t i = 0; i < selected.count; ++i) {
        const Photo *other = &catalog->companion[catalog->order[check[i].index]];
        if (!check[i].seen || (other->name[0] && !check[i].companion_seen)) return 0;
    }
    return 1;
}

static int file_is_eligible(const Photo *p, uint32_t type, uint32_t *fingerprint) {
    *fingerprint = 0u;
    if (!active() || (p->attr & BLOCKED_ATTR) || p->size < 4u) return 0;
    char path[40];
    file_path(p, path);
    if (fs->validate_83(path) != 0) return 0;
    uint32_t fd;
    if (fs->open(path, S5_FOPEN_READ, &fd) != 0) return 0;
    uint64_t size = 0;
    uint32_t bytes = p->size < HEADER_BYTES ? (uint32_t)p->size : HEADER_BYTES;
    int ok = fs->size64(fd, &size) == 0 && size == p->size &&
             fs->read(fd, catalog->header, bytes) == bytes;
    fs->close(fd);
    if (!ok) return 0;
    if (type ? !rw2_is_unrated(catalog->header, bytes) : !jpeg_is_unrated(catalog->header, bytes))
        return 0;
    uint32_t hash = 2166136261u;
    for (uint32_t i = 0; i < bytes; ++i)
        hash = (hash ^ catalog->header[i]) * 16777619u;
    *fingerprint = hash;
    return 1;
}

static int photo_is_eligible(uint32_t index, uint32_t *fingerprint) {
    uint32_t a, b;
    *fingerprint = 0u;
    if (!file_is_eligible(photo(index), format, &a)) return 0;
    const Photo *other = &catalog->companion[catalog->order[index]];
    if (other->name[0]) {
        if (!file_is_eligible(other, 1u - format, &b)) return 0;
        a = (a ^ b) * 16777619u;
    }
    *fingerprint = a;
    return 1;
}

static uint32_t inspect(void) {
    uint32_t count = 0u;
    for (uint32_t i = 0; i < selected.count; ++i) {
        CheckedPhoto *c = &check[i];
        c->eligible = (uint8_t)photo_is_eligible(c->index, &c->fingerprint);
        count += c->eligible;
    }
    return count;
}

static void stale_selection(void) {
    reset_files();
    alert("请重新读取照片", "文件、保护状态或存储卡有变化。\n本次未删除照片。");
}

static void delete_selected(void) {
    if ((uint32_t)(sys->tick_ms() - confirm_started) >= REVIEW_MS) {
        alert("确认已超时", "请重新打开删除预览。");
        return;
    }
    if (!check_directory()) {
        stale_selection();
        return;
    }
    uint32_t count = inspect();
    for (uint32_t i = 0; i < selected.count; ++i) {
        if (review_orig[i] != check[i].eligible || review_hash[i] != check[i].fingerprint) {
            stale_selection();
            return;
        }
    }
    /* Metadata or the set of companion files can change during header reads. */
    if (!check_directory()) {
        stale_selection();
        return;
    }
    uint32_t deleted = 0u;
    for (uint32_t i = 0; i < selected.count; ++i) {
        CheckedPhoto *c = &check[i];
        if (!c->eligible) continue;
        char path[40];
        uint32_t fingerprint;
        Photo *p = photo(c->index);
        /* Re-read protection and file identity just before its own delete. */
        if (!photo_is_eligible(c->index, &fingerprint) || fingerprint != c->fingerprint ||
            !active() || (date_filter && camera_today() != filter_today))
            break;
        file_path(p, path);
        if (fs->unlink(path) != 0) break;
        ++deleted;
    }
    reset_files();
    char msg[80];
    uint32_t at = append(msg, 0u, sizeof(msg), "已删除 ");
    at = number(msg, at, sizeof(msg), deleted);
    append(msg, at, sizeof(msg), " 张。\n请重新读取照片列表。");
    alert(deleted == count ? "删除完成" : "删除中止", msg);
}

static void confirm_delete(void *ctx, int32_t button) {
    (void)ctx;
    if (!review_pending) return;
    review_pending = 0;
    if (button != 1 || select_stage != 2u || !begin_io()) return;
    delete_selected();
    end_io();
}

static void show_review(void) {
    if (select_stage != 2u) {
        alert("首尾删除", "请先选择首张和末张。");
        return;
    }
    if (!check_directory()) {
        stale_selection();
        return;
    }
    uint32_t count = inspect();
    if (!count) {
        alert("没有可删除的照片", "星标、只读或无法识别评级的照片已保留。");
        return;
    }
    char msg[156];
    uint32_t at = append(msg, 0u, sizeof(msg), slot ? "卡2 " : "卡1 ");
    at = append(msg, at, sizeof(msg), catalog->folders[folder_index]);
    at = append(msg, at, sizeof(msg), "\n");
    at = append(msg, at, sizeof(msg), photo(selected.first)->name);
    at = append(msg, at, sizeof(msg), " → ");
    at = append(msg, at, sizeof(msg), photo(range_at(selected, selected.count - 1u))->name);
    at = append(msg, at, sizeof(msg), "\n删除 ");
    at = number(msg, at, sizeof(msg), count);
    at = append(msg, at, sizeof(msg), " 张，保留 ");
    at = number(msg, at, sizeof(msg), selected.count - count);
    append(msg, at, sizeof(msg), selected.requested > RANGE_LIMIT ? " 张（仅前100）" : " 张");
    for (uint32_t i = 0; i < selected.count; ++i) {
        review_orig[i] = check[i].eligible;
        review_hash[i] = check[i].fingerprint;
    }
    confirm_started = sys->tick_ms();
    review_pending = 1;
    S5UiDialogSpec dialog = {
        .title = format ? "永久删除选中的 RW2" : "永久删除选中的 JPG",
        .message = msg, .btn_left = "取消",
        .btn_right = "删除", .default_btn = 0u, .on_result = confirm_delete,
    };
    if (!active() || ui->show_dialog(&dialog) != 0) review_pending = 0;
}

static void review_delete(void *ctx) {
    (void)ctx;
    if (!begin_io()) return;
    show_review();
    end_io();
}

static void choose_range(uint32_t first, uint32_t last) {
    selected = range_between(first, last);
    select_stage = 2u;
    review_pending = 0;
    if (selected.requested > RANGE_LIMIT)
        alert("选取超过 100 张", "从首张起仅选前 100 张。\n确认前会排除星标和受保护照片。");
}

static void choose_photo(void *ctx) {
    uint32_t index = page_index * PAGE_ROWS + (uint32_t)(uintptr_t)ctx;
    if (index >= photo_count) return;
    if (select_stage != 1u) {
        reset_selection();
        anchor = index;
        select_stage = 1u;
        ui->toast("已选首张。请选择末张。", 1500u);
        return;
    }
    choose_range(anchor, index);
}

static void choose_all(void *ctx) {
    (void)ctx;
    if (photo_count) choose_range(0u, photo_count - 1u);
}

static int32_t slot_value(void *ctx) { (void)ctx; return (int32_t)slot; }

static int32_t format_value(void *ctx) { (void)ctx; return (int32_t)format; }

static int32_t date_value(void *ctx) { (void)ctx; return (int32_t)date_filter; }

static void set_date(void *ctx, int32_t value) {
    (void)ctx;
    if (value < 0 || value > 3 || date_filter == (uint32_t)value) return;
    date_filter = (uint32_t)value;
    reset_files();
}

static void set_format(void *ctx, int32_t value) {
    (void)ctx;
    if (value < 0 || value > 1 || format == (uint32_t)value) return;
    format = (uint32_t)value;
    reset_files();
}

static void set_slot(void *ctx, int32_t value) {
    (void)ctx;
    if (value < 0 || value > 1 || slot == (uint32_t)value) return;
    slot = (uint32_t)value;
    folder_count = folder_index = 0u;
    reset_files();
}

static int32_t folder_value(void *ctx) { (void)ctx; return (int32_t)folder_index; }

static void set_folder(void *ctx, int32_t value) {
    (void)ctx;
    if (value < 0 || (uint32_t)value >= folder_count || folder_index == (uint32_t)value) return;
    folder_index = (uint32_t)value;
    reset_files();
}

static void format_folder(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    append(buf, 0u, cap, folder_count ? catalog->folders[folder_index] : "请先读取");
}

static void format_files(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    uint32_t at = number(buf, 0u, cap, photo_count);
    append(buf, at, cap, format ? " 张 RW2" : " 张 JPG");
}

static int has_files(void *ctx) { (void)ctx; return photo_count != 0u; }

static int32_t page_value(void *ctx) { (void)ctx; return (int32_t)page_index; }

static void set_page(void *ctx, int32_t value) {
    (void)ctx;
    if (value >= 0 && (uint32_t)value < (photo_count + PAGE_ROWS - 1u) / PAGE_ROWS)
        page_index = (uint32_t)value;
}

static void format_page(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    if (!photo_count) {
        append(buf, 0u, cap, "请重新读取照片");
        return;
    }
    uint32_t at = number(buf, 0u, cap, page_index + 1u);
    at = append(buf, at, cap, " / ");
    number(buf, at, cap, (photo_count + PAGE_ROWS - 1u) / PAGE_ROWS);
}

static int has_photo(void *ctx) {
    return page_index * PAGE_ROWS + (uint32_t)(uintptr_t)ctx < photo_count;
}

static void format_photo(void *ctx, char *buf, uint32_t cap) {
    uint32_t index = page_index * PAGE_ROWS + (uint32_t)(uintptr_t)ctx;
    if (index >= photo_count) return;
    uint32_t at = 0u;
    if ((select_stage == 1u && index == anchor) ||
        (select_stage == 2u && range_contains(selected, index)))
        at = append(buf, at, cap, (photo(index)->attr & BLOCKED_ATTR) ? "[保留] " : "[选] ");
    append(buf, at, cap, photo(index)->name);
}

static void clear_selection(void *ctx) { (void)ctx; reset_selection(); }

static void format_review(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    if (select_stage != 2u) {
        append(buf, 0u, cap, select_stage == 1u ? "请选择末张" : "请选择首张");
        return;
    }
    uint32_t at = number(buf, 0u, cap, selected.count);
    append(buf, at, cap, selected.requested > RANGE_LIMIT ? " 张（已截断）" : " 张待核对");
}

#define ITEM(id, type, text) .plugin_fourcc = RANGE_FOURCC, .item_id = id, .kind = type, .label = text
#define ROW(id, caption, row) {ITEM(id, S5_UI_ACTION, caption), .ctx = (void *)(uintptr_t)(row), \
    .on_action = choose_photo, .format_val = format_photo, .is_visible = has_photo}

static int range_register(const S5PluginCtx *ctx) {
    __atomic_store_n(&stopping, 0u, __ATOMIC_RELEASE);
    ui = (const S5UiSvc *)ctx->query_service(S5_SVC_UI, 1u);
    fs = (const S5FsSvc *)ctx->query_service(S5_SVC_FS, 2u);
    heap = (const S5HeapSvc *)ctx->query_service(S5_SVC_HEAP, 1u);
    sys = (const S5SysSvc *)ctx->query_service(S5_SVC_SYS, 1u);
    if (!ui || !fs || !heap || !sys || fs->struct_size < sizeof(*fs) ||
        !fs->dir_list || !fs->open || !fs->read || !fs->close || !fs->size64 ||
        !fs->validate_83 || !fs->unlink || !heap->alloc || !heap->free || !sys->tick_ms ||
        !ui->is_open)
        return -1;

    S5UiHandle tab = ui->add_l1_tab("首尾删除", RANGE_FOURCC);
    S5UiHandle list = ui->create_page("选择首尾照片", RANGE_FOURCC);
    if (tab < 0 || list < 0) return -1;

    static const char *const slots[] = {"卡1", "卡2"};
    static const char *const formats[] = {"JPG", "RW2"};
    static const char *const dates[] = {"全部", "近3天", "近7天", "7天以前"};
    static const S5UiItemSpec setup[] = {
        {ITEM(1u, S5_UI_ENUM, "存储卡"), .enum_labels = slots, .enum_count = 2u,
            .get_val = slot_value, .set_val = set_slot},
        {ITEM(2u, S5_UI_ENUM, "照片格式"), .enum_labels = formats, .enum_count = 2u,
            .get_val = format_value, .set_val = set_format},
        {ITEM(7u, S5_UI_ENUM, "文件日期"), .enum_labels = dates, .enum_count = 4u,
            .get_val = date_value, .set_val = set_date},
        {ITEM(3u, S5_UI_ACTION, "读取文件夹"), .on_action = find_folders},
        {ITEM(4u, S5_UI_INT, "文件夹（转拨轮）"), .int_max = MAX_FOLDERS - 1u,
            .int_fast_step = 1, .get_val = folder_value, .set_val = set_folder, .format_val = format_folder},
        {ITEM(5u, S5_UI_ACTION, "读取照片"), .on_action = find_photos, .format_val = format_files},
    };
    static const S5UiItemSpec rows[] = {
        {ITEM(10u, S5_UI_INT, "页码（转拨轮）"), .int_max = (MAX_FILES - 1u) / PAGE_ROWS,
            .get_val = page_value, .set_val = set_page, .format_val = format_page},
        ROW(11u, "照片", 0u), ROW(12u, "照片", 1u),
        ROW(13u, "照片", 2u), ROW(14u, "照片", 3u),
        {ITEM(15u, S5_UI_ACTION, "清除选择"), .on_action = clear_selection},
        {ITEM(16u, S5_UI_ACTION, "预览删除"), .on_action = review_delete, .format_val = format_review},
        {ITEM(17u, S5_UI_ACTION, "全选当前结果"), .on_action = choose_all, .is_visible = has_files},
    };
    static S5UiItemSpec list_link = {ITEM(6u, S5_UI_SUBPAGE, "选首张和末张"),
        .is_visible = has_files};
    list_link.target_page = list;
    for (uint32_t i = 0; i < sizeof(setup) / sizeof(*setup); ++i)
        if (ui->register_item(tab, &setup[i]) < 0) return -1;
    if (ui->register_item(tab, &list_link) < 0) return -1;
    for (uint32_t i = 0; i < sizeof(rows) / sizeof(*rows); ++i)
        if (ui->register_item(list, &rows[i]) < 0) return -1;
    return 0;
}

static void range_deinit(const S5PluginCtx *ctx, s5_deinit_reason_t reason) {
    (void)ctx;
    __atomic_store_n(&stopping, 1u, __ATOMIC_SEQ_CST);
    /* Core reclaims owner memory after callback quiescence on a busy unload. */
    if (reason != S5_DEINIT_UNLOAD || __atomic_load_n(&io_active, __ATOMIC_SEQ_CST)) return;
    if (catalog) heap->free(catalog);
    catalog = 0;
    reset_files();
    folder_count = folder_index = slot = format = date_filter = filter_today = 0u;
}

static const S5PluginDesc desc = {
    .magic = S5_PLUGIN_DESC_MAGIC, .abi_major = S5_PLUGIN_ABI_MAJOR,
    .name = "range", .on_register = range_register, .on_deinit = range_deinit,
};

__attribute__((section(".text.s5_plugin_entry"), used))
const S5PluginDesc *s5_plugin_entry(void) {
    return &desc;
}
