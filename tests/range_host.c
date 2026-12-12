/*
 * Standalone, host-only test. Compile with plugins/range.c and -Isdk/include.
 * The fixture never touches a real filesystem or an attached camera.
 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "s5_plugin_abi.h"

enum {
    MOCK_OK = 0,
    MOCK_ERR_IO = -5,
    SLOT_ITEM = 1,
    FORMAT_ITEM = 2,
    SCAN_ITEM = 3,
    FOLDER_ITEM = 4,
    LOAD_ITEM = 5,
    DATE_ITEM = 7,
    PAGE_ITEM = 10,
    FIRST_PHOTO_ITEM = 11,
    RESET_ITEM = 15,
    REVIEW_ITEM = 16,
    SELECT_ALL_ITEM = 17,
    PHOTOS_PER_PAGE = 4,
    FIXTURE_CAPACITY = 128,
};

static const char dcim[] = "A:\\DCIM";
static const char folder[] = "A:\\DCIM\\100_PANA";
static const char other_folder[] = "A:\\DCIM\\101_PANA";

typedef struct {
    S5DirEntry entry;
    const char *directory;
    int rating; /* 0 = valid EXIF without rating; -1 = no EXIF */
    int xmp_rating; /* -1 = no XMP */
    int present;
} MockPhoto;

static MockPhoto photos[FIXTURE_CAPACITY];
static MockPhoto *unlink_attempts[FIXTURE_CAPACITY];
static unsigned photo_count, attempt_count, fail_on_attempt;
static unsigned heap_allocations;
static uint32_t clock_ms;
static uint32_t today;
static MockPhoto *open_photo;
static uint32_t open_offset;
static S5UiItemSpec items[SELECT_ALL_ITEM + 1];
static S5UiDialogSpec dialog;
static int dialog_buttons;
static const S5PluginDesc *plugin;

extern const S5PluginDesc *s5_plugin_entry(void);

static MockPhoto *find_photo(const char *path)
{
    const char *name = strrchr(path, '\\');
    if (!name)
        return NULL;
    const size_t directory_len = (size_t)(name - path);
    for (unsigned i = 0; i < photo_count; ++i) {
        const char *directory = photos[i].directory;
        if (photos[i].present && strlen(directory) == directory_len &&
            strncmp(path, directory, directory_len) == 0 &&
            strcmp(photos[i].entry.name, name + 1) == 0)
            return &photos[i];
    }
    return NULL;
}

static int mock_list(const char *path, s5_dir_cb cb, void *ctx)
{
    if (strcmp(path, dcim) == 0) {
        const S5DirEntry subdirectories[] = {
            {.name = "101_PANA", .attr = S5_DIR_ATTR_DIR},
            {.name = "100_PANA", .attr = S5_DIR_ATTR_DIR},
        };
        for (unsigned i = 0; i < sizeof(subdirectories) / sizeof(*subdirectories); ++i)
            if (!cb(&subdirectories[i], ctx))
                return (int)i + 1;
        return 2;
    }
    if (strcmp(path, folder) != 0 && strcmp(path, other_folder) != 0)
        return MOCK_ERR_IO;
    int visited = 0;
    for (unsigned i = 0; i < photo_count; ++i) {
        if (photos[i].present && strcmp(path, photos[i].directory) == 0) {
            ++visited;
            if (!cb(&photos[i].entry, ctx))
                break;
        }
    }
    return visited;
}

static int mock_open(const char *path, uint32_t flags, uint32_t *fd)
{
    assert(flags == S5_FOPEN_READ && open_photo == NULL);
    open_photo = find_photo(path);
    if (!open_photo)
        return MOCK_ERR_IO;
    open_offset = 0;
    *fd = 1;
    return MOCK_OK;
}

static size_t write_xmp(char *output, size_t capacity, int rating)
{
    const int len = snprintf(output, capacity,
        "<rdf:Description xmlns:rdf=\"http://www.w3.org/1999/02/22-rdf-syntax-ns#\""
        " xmlns:xmp=\"http://ns.adobe.com/xap/1.0/\">"
        "<xmp:Rating>%d</xmp:Rating></rdf:Description>", rating);
    assert(len > 0 && (size_t)len < capacity);
    return (size_t)len;
}

static size_t make_header(const MockPhoto *photo, uint8_t *header, size_t capacity)
{
    if (strstr(photo->entry.name, ".RW2")) {
        header[0] = 'I';
        header[1] = 'I';
        header[2] = 0x55;
        header[4] = 24; /* First IFD offset after the Panasonic header. */
        if (photo->xmp_rating < 0)
            return 30; /* Empty IFD followed by the next-IFD pointer. */
        header[24] = 1; /* One IFD0 entry. */
        header[26] = 0xbc;
        header[27] = 0x02; /* XMP tag 0x02BC. */
        header[28] = 7; /* Undefined bytes. */
        header[34] = 42; /* Offset after the entry and next-IFD pointer. */
        const size_t len = write_xmp((char *)header + 42, capacity - 42, photo->xmp_rating);
        assert(len < 256);
        header[30] = (uint8_t)len;
        return 42 + len;
    }

    /* One valid IFD0 tag with inline SHORT data, followed by no next IFD. */
    uint8_t exif[] = {
        0xff, 0xe1, 0x00, 0x22, 'E', 'x', 'i', 'f', 0, 0,
        'I', 'I', 42, 0, 8, 0, 0, 0, 1, 0,
        0x12, 0x01, 3, 0, 1, 0, 0, 0, 1, 0, 0, 0, /* Orientation=1 */
        0, 0, 0, 0,
    };
    const uint8_t scan[] = {
        0xff, 0xda, 0, 8, 1, 1, 0, 0, 63, 0, 0xff, 0xd9,
    };
    header[0] = 0xff;
    header[1] = 0xd8;
    size_t used = 2;
    if (photo->rating >= 0) {
        if (photo->rating > 0) {
            exif[20] = 0x46;
            exif[21] = 0x47;
            exif[28] = (uint8_t)photo->rating;
        }
        memcpy(header + used, exif, sizeof(exif));
        used += sizeof(exif);
    }
    if (photo->xmp_rating >= 0) {
        const char xmp_prefix[] = "http://ns.adobe.com/xap/1.0/";
        uint8_t *app1 = header + used;
        memcpy(app1 + 4, xmp_prefix, sizeof(xmp_prefix));
        const size_t text_offset = used + 4 + sizeof(xmp_prefix);
        const size_t len = write_xmp((char *)header + text_offset,
                                     capacity - text_offset, photo->xmp_rating);
        const size_t segment_len = 2 + sizeof(xmp_prefix) + len;
        app1[0] = 0xff;
        app1[1] = 0xe1;
        app1[2] = (uint8_t)(segment_len >> 8);
        app1[3] = (uint8_t)segment_len;
        used = text_offset + len;
    }
    assert(used + sizeof(scan) <= capacity);
    memcpy(header + used, scan, sizeof(scan));
    return used + sizeof(scan);
}

static uint32_t mock_read(uint32_t fd, void *dst, uint32_t len)
{
    assert(fd == 1 && open_photo);
    uint8_t header[512] = {0};
    const size_t header_len = make_header(open_photo, header, sizeof(header));
    const uint64_t remaining = open_photo->entry.size - open_offset;
    if (remaining < len)
        len = (uint32_t)remaining;
    memset(dst, 0, len);
    if (open_offset < header_len) {
        const size_t available = header_len - open_offset;
        memcpy(dst, header + open_offset, available < len ? available : len);
    }
    open_offset += len;
    return len;
}

static int mock_seek(uint32_t fd, int32_t offset, uint32_t whence)
{
    assert(fd == 1 && open_photo && whence == 0);
    if (offset < 0 || (uint64_t)offset > open_photo->entry.size)
        return MOCK_ERR_IO;
    open_offset = (uint32_t)offset;
    return MOCK_OK;
}

static void mock_close(uint32_t fd)
{
    assert(fd == 1 && open_photo);
    open_photo = NULL;
}

static int mock_size(uint32_t fd, uint64_t *size)
{
    assert(fd == 1 && open_photo);
    *size = open_photo->entry.size;
    return MOCK_OK;
}

static int mock_exists(const char *path)
{
    return find_photo(path) != NULL;
}

static int mock_dir_exists(const char *path)
{
    return strcmp(path, dcim) == 0 || strcmp(path, folder) == 0 ||
           strcmp(path, other_folder) == 0;
}

static int mock_validate_path(const char *path)
{
    assert(strlen(path) < S5_DIR_NAME_MAX);
    return MOCK_OK;
}

static int mock_unlink(const char *path)
{
    MockPhoto *photo = find_photo(path);
    assert(photo && attempt_count < FIXTURE_CAPACITY);
    unlink_attempts[attempt_count++] = photo;
    if (attempt_count == fail_on_attempt || (photo->entry.attr & S5_DIR_ATTR_RDONLY))
        return MOCK_ERR_IO;
    photo->present = 0;
    return MOCK_OK;
}

static void *mock_alloc(uint32_t size, uint32_t align)
{
    assert(align >= sizeof(void *) && (align & (align - 1u)) == 0u);
    void *block = malloc(size + align - 1u + sizeof(void *));
    assert(block);
    uintptr_t address = ((uintptr_t)block + sizeof(void *) + align - 1u) & ~((uintptr_t)align - 1u);
    void *memory = (void *)address;
    ((void **)memory)[-1] = block;
    ++heap_allocations;
    return memory;
}

static void mock_free(void *memory)
{
    if (memory) {
        assert(heap_allocations);
        --heap_allocations;
        free(((void **)memory)[-1]);
    }
}

static uint32_t mock_tick(void)
{
    clock_ms += 50;
    return clock_ms;
}

uint32_t range_test_today(void)
{
    return today;
}

static S5UiHandle mock_tab(const char *title, uint32_t fourcc)
{
    (void)title;
    (void)fourcc;
    return 1;
}

static S5UiHandle mock_subtab(S5UiHandle tab, const char *title)
{
    (void)title;
    return tab + 1;
}

static S5UiHandle mock_item(S5UiHandle page, const S5UiItemSpec *spec)
{
    (void)page;
    assert(spec->item_id > 0 && spec->item_id <= SELECT_ALL_ITEM);
    items[spec->item_id] = *spec;
    return spec->item_id;
}

static int mock_dialog(const S5UiDialogSpec *spec)
{
    dialog = *spec;
    dialog_buttons = spec->btn_right && spec->btn_right[0] ? 2 : 1;
    return MOCK_OK;
}

static void mock_close_dialog(void)
{
    dialog_buttons = 0;
}

static int mock_ui_is_open(void)
{
    return 1;
}

static void mock_noop(void)
{
}

static void mock_toast(const char *message, uint16_t duration_ms)
{
    (void)message;
    (void)duration_ms;
}

static const S5FsSvc fs = {
    .version = 2, .struct_size = sizeof(fs),
    .open = mock_open, .read = mock_read, .seek = mock_seek, .close = mock_close,
    .dir_list = mock_list,
    .validate_83 = mock_validate_path, .unlink = mock_unlink,
    .file_exists = mock_exists, .dir_exists = mock_dir_exists, .size64 = mock_size,
};

static const S5HeapSvc heap = {
    .version = 1, .struct_size = sizeof(heap), .alloc = mock_alloc, .free = mock_free,
};

static const S5SysSvc sys = {
    .version = 1, .struct_size = sizeof(sys), .tick_ms = mock_tick,
};

static const S5UiSvc ui = {
    .version = 1, .struct_size = sizeof(ui), .add_l1_tab = mock_tab,
    .add_l2_tab = mock_subtab, .create_page = mock_tab, .register_item = mock_item,
    .invalidate = mock_noop, .toast = mock_toast, .show_dialog = mock_dialog,
    .close_dialog = mock_close_dialog, .is_open = mock_ui_is_open,
};

static const void *mock_query(uint32_t fourcc, uint32_t min_version)
{
    switch (fourcc) {
    case S5_SVC_SYS:  return min_version <= sys.version ? &sys : NULL;
    case S5_SVC_FS:   return min_version <= fs.version ? &fs : NULL;
    case S5_SVC_HEAP: return min_version <= heap.version ? &heap : NULL;
    case S5_SVC_UI:   return min_version <= ui.version ? &ui : NULL;
    default:          return NULL;
    }
}

static const S5PluginCtx context = {
    .abi_major = S5_PLUGIN_ABI_MAJOR, .abi_minor = S5_PLUGIN_ABI_MINOR,
    .plugin_slot = 0, .plugin_name = "range.s5p", .query_service = mock_query,
};

static MockPhoto *add_photo(unsigned number, const char *extension, uint32_t attr)
{
    assert(photo_count < FIXTURE_CAPACITY);
    MockPhoto *photo = &photos[photo_count++];
    const int written = snprintf(photo->entry.name, sizeof(photo->entry.name),
                                 "P100%04u.%s", number, extension);
    assert(written == 12);
    photo->entry.size = 4096;
    photo->entry.attr = attr | S5_DIR_ATTR_ARCHIVE;
    photo->entry.year = 2026;
    photo->entry.month = 12;
    photo->entry.day = 10;
    photo->directory = folder;
    photo->xmp_rating = 0;
    photo->present = 1;
    return photo;
}

static void start_fixture(unsigned count, unsigned protected_number)
{
    if (plugin)
        plugin->on_deinit(&context, S5_DEINIT_UNLOAD);
    assert(!open_photo && heap_allocations == 0);
    memset(photos, 0, sizeof(photos));
    memset(items, 0, sizeof(items));
    photo_count = attempt_count = fail_on_attempt = clock_ms = 0;
    today = 8827u; /* 2024-03-01 */
    dialog_buttons = 0;
    /* Directory enumeration intentionally disagrees with the desired sort order. */
    for (unsigned number = count; number > 0; --number)
        add_photo(number, "JPG", number == protected_number ? S5_DIR_ATTR_RDONLY : 0);
    plugin = s5_plugin_entry();
    assert(plugin && plugin->magic == S5_PLUGIN_DESC_MAGIC);
    assert(plugin->on_register(&context) == MOCK_OK);
    if (plugin->on_config_ready)
        plugin->on_config_ready(&context);
}

static int visible(unsigned id)
{
    return !items[id].is_visible || items[id].is_visible(items[id].ctx);
}

static void press(unsigned id)
{
    assert(items[id].on_action && visible(id));
    items[id].on_action(items[id].ctx);
}

static void set(unsigned id, int32_t value)
{
    assert(items[id].set_val && visible(id));
    items[id].set_val(items[id].ctx, value);
}

static void load_folder(void)
{
    press(SCAN_ITEM);
    set(FOLDER_ITEM, 0);
    press(LOAD_ITEM);
}

static void select_photo(unsigned index)
{
    set(PAGE_ITEM, (int32_t)(index / PHOTOS_PER_PAGE));
    press(FIRST_PHOTO_ITEM + index % PHOTOS_PER_PAGE);
}

static void answer_dialog(int button)
{
    assert(dialog_buttons > 0 && button < dialog_buttons);
    const S5UiDialogSpec current = dialog;
    mock_close_dialog();
    if (current.on_result)
        current.on_result(current.ctx, button);
}

static void review(void)
{
    assert(!attempt_count);
    if (dialog_buttons == 1)
        answer_dialog(0);
    press(REVIEW_ITEM);
    assert(dialog_buttons == 2 && dialog.default_btn == 0);
}

static void expect_file(unsigned index, unsigned number, const char *extension)
{
    char expected[S5_DIR_NAME_MAX];
    snprintf(expected, sizeof(expected), "P100%04u.%s", number, extension);
    assert(index < attempt_count && strcmp(unlink_attempts[index]->entry.name, expected) == 0);
}

static void expect_attempt(unsigned index, unsigned number)
{
    expect_file(index, number, "JPG");
}

static void test_capped_range(int reverse, unsigned protected_number)
{
    start_fixture(120, protected_number);
    load_folder();
    select_photo(reverse ? 119 : 0);
    select_photo(reverse ? 0 : 119);
    assert(dialog_buttons == 1);
    review();
    answer_dialog(1);
    assert(attempt_count == (protected_number ? 99u : 100u));
    unsigned index = 0;
    for (unsigned offset = 0; offset < 100; ++offset) {
        const unsigned number = reverse ? 120 - offset : 1 + offset;
        if (number != protected_number)
            expect_attempt(index++, number);
    }
    if (protected_number) {
        char path[S5_DIR_NAME_MAX];
        snprintf(path, sizeof(path), "%s\\P100%04u.JPG", folder, protected_number);
        assert(find_photo(path));
    }
}

static void test_gap_order(void)
{
    start_fixture(0, 0);
    add_photo(99, "JPG", 0);
    add_photo(3, "JPG", 0);
    add_photo(10, "JPG", 0);
    add_photo(2, "JPG", 0);
    add_photo(15, "JPG", 0);
    load_folder();
    select_photo(1);
    select_photo(3);
    assert(dialog_buttons == 0);
    review();
    answer_dialog(1);
    assert(attempt_count == 3);
    expect_attempt(0, 3);
    expect_attempt(1, 10);
    expect_attempt(2, 15);
    assert(find_photo("A:\\DCIM\\100_PANA\\P1000002.JPG"));
    assert(find_photo("A:\\DCIM\\100_PANA\\P1000099.JPG"));
}

static void test_exact_limit(void)
{
    start_fixture(120, 0);
    load_folder();
    select_photo(10);
    select_photo(109);
    assert(dialog_buttons == 0);
    review();
    answer_dialog(1);
    assert(attempt_count == 100);
    for (unsigned i = 0; i < 100; ++i)
        expect_attempt(i, 11 + i);
}

static void test_single_photo(void)
{
    start_fixture(4, 0);
    load_folder();
    select_photo(2);
    select_photo(2);
    review();
    answer_dialog(1);
    assert(attempt_count == 1);
    expect_attempt(0, 3);
}

static void test_cancel(int button)
{
    start_fixture(4, 0);
    load_folder();
    select_photo(0);
    select_photo(3);
    review();
    answer_dialog(button);
    assert(!attempt_count);
}

static void test_selection_reset(unsigned trigger)
{
    start_fixture(8, 0);
    add_photo(1, "JPG", 0)->directory = other_folder;
    add_photo(1, "RW2", 0);
    load_folder();
    select_photo(2);
    select_photo(5);
    if (trigger == FOLDER_ITEM) {
        set(FOLDER_ITEM, 1);
    } else if (trigger == FORMAT_ITEM) {
        set(FORMAT_ITEM, 1);
    } else if (trigger == SLOT_ITEM) {
        set(SLOT_ITEM, 1);
    } else if (trigger == SCAN_ITEM) {
        press(SCAN_ITEM);
    } else {
        press(RESET_ITEM);
    }
    if (visible(REVIEW_ITEM))
        press(REVIEW_ITEM);
    assert(dialog_buttons < 2 && !attempt_count);
}

static void test_metadata_protection(void)
{
    start_fixture(0, 0);
    add_photo(11, "JPG", 0);
    add_photo(10, "JPG", 0)->xmp_rating = 6;
    MockPhoto *missing = add_photo(9, "JPG", 0);
    missing->rating = missing->xmp_rating = -1;
    add_photo(8, "JPG", 0)->xmp_rating = 3;
    for (int rating = 5; rating >= 1; --rating)
        add_photo((unsigned)rating + 2, "JPG", 0)->rating = rating;
    add_photo(2, "JPG", 0);
    add_photo(1, "JPG", 0);
    add_photo(3, "RW2", 0);
    load_folder();
    select_photo(0);
    select_photo(10);
    review();
    answer_dialog(1);
    assert(attempt_count == 3);
    expect_attempt(0, 1);
    expect_attempt(1, 2);
    expect_attempt(2, 11);
    assert(find_photo("A:\\DCIM\\100_PANA\\P1000003.RW2"));
    assert(missing->present);
}

static void test_counterparts(int raw)
{
    start_fixture(0, 0);
    const char *selected = raw ? "RW2" : "JPG";
    const char *other = raw ? "JPG" : "RW2";
    MockPhoto *protected = add_photo(1, selected, 0);
    add_photo(2, selected, 0);
    MockPhoto *ambiguous = add_photo(3, selected, 0);
    MockPhoto *rated_pair = add_photo(1, other, 0);
    rated_pair->xmp_rating = 5;
    rated_pair->entry.name[0] = 'p';
    MockPhoto *unrated_pair = add_photo(2, other, 0);
    add_photo(3, other, 0)->xmp_rating = -1;
    set(FORMAT_ITEM, raw);
    load_folder();
    select_photo(0);
    select_photo(2);
    review();
    answer_dialog(1);
    assert(attempt_count == 1);
    expect_file(0, 2, selected);
    assert(protected->present && ambiguous->present && unrated_pair->present);
}

static void test_unlink_failure(void)
{
    start_fixture(9, 0);
    load_folder();
    select_photo(1);
    select_photo(7);
    review();
    fail_on_attempt = 3;
    answer_dialog(1);
    assert(attempt_count == 3);
    expect_attempt(0, 2);
    expect_attempt(1, 3);
    expect_attempt(2, 4);
    assert(!find_photo("A:\\DCIM\\100_PANA\\P1000002.JPG"));
    assert(!find_photo("A:\\DCIM\\100_PANA\\P1000003.JPG"));
    assert(find_photo("A:\\DCIM\\100_PANA\\P1000004.JPG"));
    assert(find_photo("A:\\DCIM\\100_PANA\\P1000005.JPG"));
}

static void test_changed_entry(int metadata_only)
{
    start_fixture(6, 0);
    load_folder();
    select_photo(0);
    select_photo(5);
    review();
    MockPhoto *last = find_photo("A:\\DCIM\\100_PANA\\P1000006.JPG");
    assert(last);
    if (metadata_only)
        last->xmp_rating = 5;
    else
        ++last->entry.size;
    answer_dialog(1);
    assert(!attempt_count);
}

static void test_changed_counterpart(int present_at_review)
{
    start_fixture(6, 0);
    MockPhoto *pair = present_at_review ? add_photo(6, "RW2", 0) : NULL;
    load_folder();
    select_photo(0);
    select_photo(5);
    review();
    if (!pair)
        pair = add_photo(6, "RW2", 0);
    pair->xmp_rating = 5;
    answer_dialog(1);
    assert(!attempt_count);
}

static void test_date_filter(unsigned filter, unsigned expected)
{
    start_fixture(9, 0);
    const unsigned feb_days[] = {1, 29, 28, 27, 26, 24, 23, 22, 2};
    for (unsigned i = 0; i < 9; i++) {
        char path[40];
        (void)snprintf(path, sizeof(path), "%s\\P100%04u.JPG", folder, i + 1u);
        MockPhoto *p = find_photo(path);
        assert(p);
        p->entry.year = 2024;
        p->entry.month = (i == 0 || i == 8) ? 3 : 2;
        p->entry.day = (uint16_t)feb_days[i];
    }
    set(DATE_ITEM, (int32_t)filter);
    load_folder();
    press(SELECT_ALL_ITEM);
    review();
    answer_dialog(1);
    assert(attempt_count == expected);
    for (unsigned i = 0; i < expected; ++i)
        expect_attempt(i, (filter == 3 ? 7u : 1u) + i);
}

static void test_clock_change(void)
{
    start_fixture(2, 0);
    for (unsigned i = 0; i < photo_count; ++i) {
        photos[i].entry.year = 2024;
        photos[i].entry.month = 3;
        photos[i].entry.day = 1;
    }
    set(DATE_ITEM, 1);
    load_folder();
    press(SELECT_ALL_ITEM);
    review();
    ++today;
    answer_dialog(1);
    assert(attempt_count == 0);
}

int main(void)
{
    test_capped_range(0, 0);
    test_capped_range(1, 0);
    test_capped_range(0, 50);
    test_gap_order();
    test_exact_limit();
    test_single_photo();
    test_cancel(0);
    test_cancel(-1);
    test_selection_reset(RESET_ITEM);
    test_selection_reset(SCAN_ITEM);
    test_selection_reset(FOLDER_ITEM);
    test_selection_reset(FORMAT_ITEM);
    test_selection_reset(SLOT_ITEM);
    test_metadata_protection();
    test_counterparts(0);
    test_counterparts(1);
    test_unlink_failure();
    test_changed_entry(0);
    test_changed_entry(1);
    test_changed_counterpart(0);
    test_changed_counterpart(1);
    test_date_filter(1u, 3u);
    test_date_filter(2u, 6u);
    test_date_filter(3u, 2u);
    test_clock_change();
    plugin->on_deinit(&context, S5_DEINIT_UNLOAD);
    assert(!open_photo && heap_allocations == 0);
    puts("range_host: passed");
    return 0;
}
