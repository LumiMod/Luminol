#include "s5_range_service.h"
#include "s5_sdk.h"
#include "selection.h"
#include "s5_fs_abi.h"
typedef uint32_t U;
typedef U (*Next)(U, U, U, U);
#define RD(a) (*(volatile const U *)(uintptr_t)(a))
#define HALF(a) (*(volatile const uint16_t *)(uintptr_t)(a))
#define READ18(x) __atomic_load_n(&(x), __ATOMIC_ACQUIRE)
#define STORE18(x, y) __atomic_store_n(&(x), (y), __ATOMIC_RELEASE)
static U window, closed, attached, active, plan, last_count;
static S5HookId ids[7];
static Next orig[3], touch_next;
static int live18(void) { return READ18(attached) && !READ18(closed); }
static int watching(void) {
    return live18() && READ18(active) && HALF(0x8a9288c) == 0x300e && HALF(0x8cc49e0) == 0x35 &&
           RD(0x8aa44a4) == 1;
}
/* Q imports current native marks. Never toggle or append a baseline entry. */
/* Card 2, read-only. Directory calls run exclusively in the scheduler.
 * Q cannot arm before publication. Never issue nested SDK IO from a callback. */
#include "s5_heap_abi.h"
#include "rating31.h"
#define MAX_FILES 10000u
#define MAX_DIR 128u
#define PAGE_LIMIT ((MAX_FILES + 8u) / 9u)
#define CARD_COUNT (READ18(live_total))
typedef struct {
    char name[9];
    U id;
} Folder31;
typedef struct {
    uint8_t prefix[131072];
    U file[2 * MAX_FILES], page[PAGE_LIMIT];
    uint8_t state[2 * MAX_FILES], rank[MAX_FILES];
    Folder31 folder[MAX_DIR];
    /* Immutable DCF keys for this visit only. Never replay old ordinals. */
    U queue[MAX_FILES], cut[101];
    U rounds;
    U snapshot[MAX_FILES], picked[313];
    uint8_t kind[MAX_FILES];

} Catalog31;
/* Core-owned boot lifetime. Allocation and filesystem IO are scheduler only. */
static Catalog31 *catalog31;
#define files31 (catalog31->file)
#define pages (catalog31->page)
#define rank31 (catalog31->rank)
#define allowed31 (catalog31->state)
#define folders (catalog31->folder)
static U live_total, visit, ready_visit, scan_error;
/* Rehearsal only: disarm on unexpected input. No DISP, deletion or synthetic key.
 * 1 = full list attested by Q, 2 = physical Back, 3 = left, 4 = new grid, 5 = Q ready. */
static U relay, round_at, relay_worker, stamp, recorded, recorded_count, expiry, relay_ready;
static U ndirs, nfiles, walk_visit, folder_at, walk_total, walk_error;
static int published(void) {
    U id = READ18(visit);
    return id && READ18(ready_visit) == id && CARD_COUNT && CARD_COUNT <= MAX_FILES;
}
static U decimal31(const char *p, U n) {
    U v = 0;
    for (U i = 0; i < n; i++) {
        if (p[i] < '0' || p[i] > '9')
            return 0;
        v = v * 10 + (U)(p[i] - '0');
    }
    return v;
}
static int reject31(U code) {
    walk_error = code;
    return 0;
}
/* No file access from key hooks. Idle live view or ordinary playback only. */
static U range_mode;
static U idle_ticks, preloaded, pre_age, hit;
static int idle31(void) {
    if (!live18() || READ18(active) || RD(0x08aa1120) || RD(0x08cd9524) || (RD(0x08cd9520) & 0xf0000u))
        return 0;
    U rec = RD(0x08aa1110), disp = *(volatile const uint8_t *)0x08aa0ca7;
    return (rec == 1 && disp != 2 && HALF(0x08a9288c) == 0x1001 && RD(0x08a928b4) == 1) ||
           (rec == 2 && disp == 2 && RD(0x08aa44a4) == 1 && HALF(0x08a9288c) != 0x300e);
}
static int root31(const S5DirEntry *e, void *ctx) {
    (void)ctx;
    if (!e || READ18(visit) != walk_visit || (!watching() && !idle31()))
        return reject31(51);
    if (!(e->attr & S5_DIR_ATTR_DIR))
        return 1;
    U id = decimal31(e->name, 3);
    if (id < 100)
        return 1;
    if (ndirs == MAX_DIR || (e->attr & 15u))
        return reject31(52);
    for (U i = 0; i < ndirs; i++)
        if (id == folders[i].id)
            return reject31(53);
    Folder31 *f = folders + ndirs;
    for (U i = 0; i < 8; i++) {
        char v = e->name[i];
        if (!(v == '_' || (v >= '0' && v <= '9') || (v >= 'A' && v <= 'Z')))
            return reject31(54);
        f->name[i] = v;
    }
    if (e->name[8])
        return reject31(54);
    for (U i = 0; i < 8; i++)
        stamp = stamp * 16777619u ^ (U)f->name[i];
    f->name[8] = 0;
    f->id = id;
    ndirs++;
    return 1;
}
static int file31(const S5DirEntry *e, void *ctx) {
    if (!e || READ18(visit) != walk_visit || (!watching() && !idle31()))
        return reject31(51);
    const char *s = e->name;
    if (s[0] == '.' || (e->attr & S5_DIR_ATTR_DIR))
        return 1;
    if (s[0] != 'P')
        return reject31(55);
    U dir = ((const Folder31 *)ctx)->id;
    if (decimal31(s + 1, 3) != dir)
        return reject31(55);
    U no = decimal31(s + 4, 4);
    if (!no || s[8] != '.' || !s[9] || !s[10] || !s[11] || s[12] || !e->size)
        return reject31(55);
    if (nfiles >= 2u * MAX_FILES)
        return reject31(56);
    U jpg = s[9] == 'J' && s[10] == 'P' && s[11] == 'G';
    U movie = s[9] == 'M' && ((s[10] == 'P' && s[11] == '4') || (s[10] == 'O' && s[11] == 'V'));
    U raw = s[9] == 'R' && s[10] == 'W' && s[11] == '2';
    if (!jpg && !movie && !raw)
        return reject31(57);
    /* Changed directory order also invalidates this rehearsal. */
    for (U i = 0; i < 12; i++)
        stamp = stamp * 16777619u ^ (U)s[i];
    stamp = (stamp * 16777619u ^ e->attr) * 16777619u ^ (U)e->size;
    stamp = stamp * 16777619u ^ (U)(e->size >> 32);
    files31[nfiles] = dir * 10000u + no;
    allowed31[nfiles++] = (uint8_t)((jpg ? 1u : raw ? 2u : 4u) | ((e->attr & 31u) ? 8u : 0u));
    return 1;
}
/* Sort by DCF identity, merge only a single JPG plus a single RW2.
 * Keep blocked objects in playback order so ordinal positions never shift. */
static int order_files(void) {
    for (U gap = nfiles / 2; gap; gap /= 2) {
        for (U i = gap; i < nfiles; i++) {
            U j = i, k = files31[i];
            uint8_t a = allowed31[i];
            while (j >= gap && files31[j - gap] > k) {
                files31[j] = files31[j - gap];
                allowed31[j] = allowed31[j - gap];
                j -= gap;
            }
            files31[j] = k;
            allowed31[j] = a;
        }
    }
    U count = 0;
    for (U j = 0; j < nfiles;) {
        U key = files31[j], flags = 0;
        do {
            U a = allowed31[j++];
            if (flags & a & 7u)
                return 0;
            flags |= a;
        } while (j < nfiles && files31[j] == key);
        if (count >= MAX_FILES || ((flags & 4u) && (flags & 3u)))
            return 0;
        files31[count] = key;
        catalog31->kind[count] = (uint8_t)(flags & 3u);
        allowed31[count++] = (uint8_t)((flags & 12u) ? 0 : flags);
    }
    nfiles = count;
    return count && (!walk_total || count == walk_total);
}
/* 0 keep, 1 selectable, 2 RW2 pending, 3 paired pending.
 * A missing or ambiguous XMP rating never grants a selection. */
static int zero31(U key, U raw) {
    char path[32] = "B:\\DCIM\\";
    U d = key / 10000u, i = 0;
    while (i < ndirs && folders[i].id != d)
        i++;
    if (i == ndirs)
        return 0;
    for (U j = 0; j < 8; j++)
        path[8 + j] = folders[i].name[j];
    path[16] = '\\';
    path[17] = 'P';
    for (U j = 25; j > 18;) {
        path[--j] = (char)('0' + key % 10u);
        key /= 10u;
    }
    path[25] = '.';
    path[26] = raw ? 'R' : 'J';
    path[27] = raw ? 'W' : 'P';
    path[28] = raw ? '2' : 'G';
    path[29] = 0;
    U n = 0, eof = 0, cap = raw ? 8192u : 65536u;
    uint8_t *buf = catalog31->prefix;
    if (s5_file_read_chunk(path, 0, buf, cap, &n, &eof) || !n || n > cap)
        return 0;
    if (raw ? rw2_is_unrated(buf, n) : jpeg_is_unrated(buf, n))
        return 1;
    if (eof || n != cap)
        return 0;
    if (s5_file_read_chunk(path, 0, buf, 131072u, &n, &eof) || n <= cap || n > 131072u)
        return 0;
    return raw ? rw2_is_unrated(buf, n) : jpeg_is_unrated(buf, n);
}
static int page_ready31(U base) {
    if (!published() || base >= CARD_COUNT)
        return 0;
    for (U j = base; j < base + 9 && j < CARD_COUNT; j++)
        if (READ18(allowed31[j]) > 1)
            return 0;
    return 1;
}
static void inspect31(void) {
    if (!watching() || !published() || RD(0x8cc2514) != CARD_COUNT || HALF(0x08cc4872) || RD(0x08cd9524) ||
        (RD(0x08cd9520) & 0xf0000u))
        return;
    U base = RD(0x08cc25bc) - 1, v = READ18(visit);
    if (base >= CARD_COUNT || v != walk_visit)
        return;
    for (U j = base; j < base + 9 && j < CARD_COUNT; j++) {
        U state = READ18(allowed31[j]);
        if (state < 2)
            continue;
        U key = files31[j];
        int ok = zero31(key, 1);
        if (!watching() || READ18(visit) != v)
            return;
        if (ok && state == 3)
            ok = zero31(key, 0);
        if (watching() && READ18(visit) == v)
            STORE18(allowed31[j], (uint8_t)ok);
        return;
    }
}

/* Read-only, two independent inventory passes. No inferred confirmation.
 * DCF keys fit 24 bits. Keep type/attributes and membership separately. */
static U advance31, first_stamp, relay_stop;
static U audit, old_count, reviewed, after_count, missing, paths31, passes, age31;
static int checking31(void) {
    U a = READ18(audit);
    return a == 2 || a == 3;
}
static void compare31(void) {
    if (!checking31())
        return;
    U j = 0, lost = 0;
    for (U i = 0; i < old_count; i++) {
        U word = catalog31->snapshot[i], key = word & 0xffffffu;
        if (j < nfiles && files31[j] == key) {
            if ((word >> 24 & 15u) != catalog31->kind[j]) {
                STORE18(audit, 8);
                return;
            }
            j++;
        } else if (catalog31->picked[i / 32] & (1u << (i % 32)))
            lost++;
        else {
            STORE18(audit, 8);
            return;
        }
    }
    if (j != nfiles || (lost && lost != reviewed)) {
        STORE18(audit, 8);
        return;
    }
    if (passes && (lost != missing || nfiles != after_count)) {
        STORE18(audit, 9);
        return;
    }
    after_count = nfiles;
    missing = lost;
    passes++;
    if (passes == 1)
        first_stamp = stamp;
    else if (first_stamp != stamp) {
        STORE18(audit, 9);
        return;
    }
    /* Only exact removals, isolated DISP and two stable enumerations.
       A pending round never triggers a key. Re-entry, Q and physical SET required. */
    if (passes == 2 && lost && READ18(advance31) && (paths31 & 32u) && !(paths31 & 3u) &&
        round_at + 1 < catalog31->rounds) {
        recorded_count = nfiles;
        recorded = stamp;
        expiry = 0;
        STORE18(advance31, 0);
        STORE18(round_at, round_at + 1);
        STORE18(relay, 3);
    }
    STORE18(audit, passes == 1 ? 3 : (lost ? 5 : 4));
}
static void scan_tick31(void) {
    U warm = !watching(), v = READ18(visit), n = RD(0x8cc2514);
    if (checking31() && (++age31 > 600 || !warm)) {
        STORE18(audit, 9);
    }
    if (warm) {
        if (!idle31()) {
            idle_ticks = 0;
            return;
        }
        if (++idle_ticks < (checking31() && READ18(advance31) ? 8u : 20u))
            return;
        U observed = (RD(0x08aa1110) == 2) ? n : 0;
        if (!checking31() && READ18(preloaded) && published() && ++pre_age < 600 &&
            (!observed || observed == CARD_COUNT))
            return;
        if (!v || READ18(ready_visit) == v || walk_error || walk_total) {
            if (walk_error && idle_ticks % 100u)
                return;
            if (READ18(active))
                return;
            STORE18(preloaded, 0);
            STORE18(ready_visit, 0);
            v = __atomic_add_fetch(&visit, 1, __ATOMIC_ACQ_REL);
        }
        n = 0;
    } else {
        idle_ticks = 0;
        if (READ18(hit) && n && n != CARD_COUNT && !READ18(range_mode)) {
            STORE18(hit, 0);
            STORE18(ready_visit, 0);
            v = __atomic_add_fetch(&visit, 1, __ATOMIC_ACQ_REL);
        }
        if (!v || READ18(ready_visit) == v || !n || HALF(0x08cc4872) || RD(0x08cd9524) ||
            (RD(0x08cd9520) & 0xf0000u))
            return;
    }
    if (walk_visit != v) {
        stamp = 2166136261u;
        walk_total = n;
        walk_visit = v;
        ndirs = nfiles = folder_at = walk_error = 0;
        if (!catalog31)
            catalog31 = s5_heap_alloc(sizeof(Catalog31), 64);
        if (!catalog31)
            walk_error = 62;
        else if (n > MAX_FILES)
            walk_error = 56;
        else if (s5_dir_list("B:\\DCIM", root31, 0) < 0 || !ndirs) {
            if (!walk_error)
                walk_error = 58;
        }
    } else if (walk_error)
        return;
    else if (walk_total != n)
        walk_error = 59;
    else if (folder_at < ndirs) {
        char path[17] = "B:\\DCIM\\";
        Folder31 *f = folders + folder_at++;
        for (U i = 0; i <= 8; i++)
            path[8 + i] = f->name[i];
        if (s5_dir_list(path, file31, f) < 0 && !walk_error)
            walk_error = 60;
    } else if (!order_files())
        walk_error = 61;
    else if (READ18(visit) == v && (warm ? idle31() : (watching() && RD(0x8cc2514) == nfiles))) {
        if (warm && checking31()) {
            compare31();
            if (checking31())
                idle_ticks = 0;
        }
        if (!checking31()) {
            for (U i = 0; i < nfiles; i++)
                catalog31->snapshot[i] = files31[i] | ((U)catalog31->kind[i] << 24);
        }
        pre_age = 0;
        STORE18(scan_error, 0);
        STORE18(preloaded, warm);
        STORE18(live_total, nfiles);
        STORE18(ready_visit, v);
    }
    if (walk_error && READ18(visit) == v)
        STORE18(scan_error, walk_error);
}

static U prior31;
static U before_end(void) { return READ18(relay_worker) ? 0 : READ18(prior31) + 1; }
static U range_mode, pending_q, qcode, seen_total, seen_grid, seen_set;
static uint16_t targets[100];
static U total31, local_slots;

static U first_base, last_base;
static U length31(U base) { return CARD_COUNT - base < 9 ? CARD_COUNT - base : 9; }
static U goal31(void) { return READ18(total31); }
static U start31(void) { return READ18(plan) & 65535; }
static U end31(void) { return (READ18(plan) >> 16) & 65535; }
static U offset31(void) { return READ18(last_base); }
/* Worker prefix lengths and the nine local red flags are separate domains. */
static U anchor31(void) { return 1u << (end31() - 1 - offset31()); }
static U local31(void) { return READ18(local_slots); }
static int list31(U n) {
    if (n > 100 || n > READ18(total31) || RD(0x07897350) != 0x0b3f06f0u || RD(0x0b3f06f0) != n ||
        RD(0x0b3f06f4) != n)
        return 0;
    volatile U seen[4];
    for (U z = 0; z < 4; z++)
        seen[z] = 0;
    for (U j = 0; j < n; j++) {
        U p = 0x0b3f06f8 + 32 * j;
        U dir = RD(p + 8), file = RD(p + 12);
        if (RD(p) != 1 || RD(p + 4) != 1 || dir > 999 || file > 9999)
            return 0;
        U key = dir * 10000u + file, k = j;
        if (files31[targets[j] - 1] != key) {
            U lo = 0, hi = CARD_COUNT;
            while (lo < hi) {
                U mid = (lo + hi) / 2;
                if (files31[mid] < key)
                    lo = mid + 1;
                else
                    hi = mid;
            }
            if (lo >= CARD_COUNT || files31[lo] != key || !rank31[lo])
                return 0;
            k = rank31[lo] - 1;
            if (k >= n || targets[k] != lo + 1)
                return 0;
        }
        U bit = 1u << (k & 31);
        if (seen[k >> 5] & bit)
            return 0;
        seen[k >> 5] |= bit;
    }
    return RD(0x07897350) == 0x0b3f06f0u && RD(0x0b3f06f0) == n && RD(0x0b3f06f4) == n;
}
static int match31(U n) { return HALF(0x08cc26b4) == n && list31(n); }

static int grid31(U base, U cur) {
    return watching() && published() && base < CARD_COUNT && cur < length31(base) &&
           RD(0x8cc2514) == CARD_COUNT && !HALF(0x08cc4872) && RD(0x08cc25bc) == base + 1 &&
           RD(0x08cc25c4) == cur &&
           (*(volatile const uint8_t *)0x08cc25c8 == length31(base) ||
            *(volatile const uint8_t *)0x08cc25c8 == 9) &&
           !RD(0x08cd9524);
}
static U scan31(U base, U marks) {
    U bits = 512;
    for (U i = 0; i < length31(base); i++) {
        U t = 0x08cc28f0 + 128 * i, j = base + i;
        if (RD(t + 92) != 1 || RD(t + 96) != files31[j] / 10000u || RD(t + 100) != files31[j] % 10000u ||
            !!(RD(t) & 2) != !!(marks & (1u << i)))
            return 0;
        if (!RD(t + 48) && !(RD(t) & 0x804) && !HALF(t + 42) && READ18(allowed31[j]) == 1)
            bits |= 1u << i;
    }
    return bits;
}
static int retained(U index) {
    U r = rank31[index];
    return r && r <= READ18(prior31);
}
static U existing(U base) {
    U marks = 0;
    if (base >= CARD_COUNT)
        return 0;
    for (U i = 0; i < length31(base); i++)
        if (retained(base + i))
            marks |= 1u << i;
    return marks;
}
static U first_tile(U base) {
    U start = start31();
    return existing(base) | (start && start - 1 - base < 9 ? 1u << (start - 1 - base) : 0);
}
static U sample31(U base, U cur) {
    U count = READ18(prior31) + !!start31(), marks = first_tile(base);
    if (!grid31(base, cur) || !match31(count) || (RD(0x08cd9520) & 0xf0000u))
        return 0;
    U bits = scan31(base, marks);
    return bits && bits == scan31(base, marks) && grid31(base, cur) && match31(count) &&
                   !(RD(0x08cd9520) & 0xf0000u)
               ? bits
               : 0;
}
/* Page windows may overlap and may begin at any verified catalog item.
 * Two bits per absolute item: unseen, keep, eligible, inconsistent. */
static U observed31(U j) { return (READ18(pages[j / 9]) >> (2 * (j % 9))) & 3u; }
static void remember31(U base, U bits) {
    for (U i = 0; i < length31(base); i++) {
        U j = base + i, state = (bits & (1u << i)) ? 2u : 1u;
        __atomic_fetch_or(&pages[j / 9], state << (2 * (j % 9)), __ATOMIC_ACQ_REL);
    }
}
static U known31(U base) {
    U bits = 512;
    for (U i = 0; i < length31(base); i++) {
        U state = observed31(base + i);
        if (!state || state == 3)
            return 0;
        if (state == 2)
            bits |= 1u << i;
    }
    return bits;
}
static U stage, candidates, err, peak, exited;
static Next media_next, ui_next;
static void bad(U why) {
    U zero = 0;
    __atomic_compare_exchange_n(&err, &zero, why, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}
static int bump(U before, U after) {
    if (READ18(err) ||
        !__atomic_compare_exchange_n(&stage, &before, after, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        bad(11);
        return 0;
    }
    return 1;
}
static int fixed(void) {
    U end = end31();
    return !READ18(exited) && !READ18(err) && end && end <= CARD_COUNT && before_end() < goal31() &&
           (READ18(relay_worker) || targets[READ18(prior31)] == start31()) && targets[before_end()] == end &&
           grid31(offset31(), end - 1 - offset31());
}
static int check31(U marks, U count, U list) {
    if (!fixed() || HALF(0x8cc26b4) != count || !list31(list))
        return 0;
    U bits = scan31(offset31(), marks);
    return bits && bits == known31(offset31()) && fixed() && HALF(0x8cc26b4) == count && list31(list);
}
static U undo_first, queued31, remaining31;
/* Both physical marks and any imported marks stay in round one.
 * The queue is armed only after the native list and UI agree.
 * No confirmation or deletion is dispatched by this planner. */
static void cancel31(void) { STORE18(queued31, 0); }
static void partition31(U count) {
    U rounds = (count + 99u) / 100u;
    for (U i = 0; i < rounds; i++)
        catalog31->cut[i] = i * 100u;
    catalog31->cut[rounds] = count;
    catalog31->rounds = rounds;
    STORE18(remaining31, count > 100 ? count - 100 : 0);
}
static U stable_cell, stable_ticks;
static U choose31(void) {
    U base = RD(0x08cc25bc) - 1, cur = RD(0x08cc25c4);
    U bits = sample31(base, cur);
    if (!bits) {
        bad(6);
        return 1;
    }
    if (!(bits & (1u << cur))) {
        STORE18(qcode, 79);
        return 1;
    }
    U pos = base + cur + 1, start = start31();
    U old = READ18(prior31);
    if (retained(pos - 1) || old > 98)
        return 1;
    remember31(base, bits);
    if (!start || pos == start) {
        if (known31(base) != bits) {
            bad(26);
            return 1;
        }
        STORE18(first_base, base);
        STORE18(undo_first, !!start);
        if (!start) {
            targets[old] = pos;
            rank31[pos - 1] = old + 1;
            STORE18(total31, old + 1);
            STORE18(plan, pos);
        }
        return !bump(0, 6);
    }
    if (end31() || READ18(total31) != old + 1)
        return 1;
    Range range = range_between(pos, start);
    if (range.requested > CARD_COUNT) {
        bad(25);
        return 1;
    }
    STORE18(last_base, base);
    U local = first_tile(base);

    U n = old + 1;
    for (U k = 0; k < n; k++)
        catalog31->queue[k] = files31[targets[k] - 1];
    U count = n;
    for (U i = 0; i + 1 < range.requested; i++) {
        U j = range_at(range, i) - 1, mask = observed31(j);
        if (!mask || mask == 3) {
            bad(26);
            return 1;
        }
        if (retained(j) || mask != 2)
            continue;
        if (count >= CARD_COUNT) {
            bad(27);
            return 1;
        }
        catalog31->queue[count++] = files31[j];
        if (n >= 100u)
            continue;
        if (j >= base && j - base < 9)
            local |= 1u << (j - base);
        rank31[j] = (uint8_t)(n + 1);
        targets[n++] = j + 1;
    }
    if (n < old + 2 || targets[old + 1] != pos || targets[old] != start) {
        bad(28);
        return 1;
    }
    STORE18(round_at, 0);
    partition31(count);
    STORE18(local_slots, local);
    STORE18(total31, n);
    STORE18(plan, start | (pos << 16));
    if (!check31(first_tile(base), old + 1, old + 1)) {
        bad(6);
        return 1;
    }
    return !bump(0, 1);
}
static U slot31(void) {
    U s = 0;
    for (U i = 0; i < 10; i++) {
        U p = 0x08be0bf4u + 28 * i;
        if (RD(p) == 2 && RD(p + 20) == 0x072e2541u) {
            if (s)
                return 0;
            s = i + 1;
        }
    }
    return s;
}
/* Single visit, same native task. Never queue new work or retry. */
static U ticks31, verified_prefix, added, order31;

static int first_ok(U marks, U count, U list) {
    U start = start31(), base = READ18(first_base);
    return start && !end31() && !READ18(err) && !READ18(exited) && grid31(base, start - 1 - base) &&
           HALF(0x8cc26b4) == READ18(prior31) + count && list31(READ18(prior31) + list) &&
           scan31(base, marks) == known31(base) && grid31(base, start - 1 - base);
}
static U first_media(U a, U b, U c, U d) {
    U undo = READ18(undo_first), bit = undo ? existing(READ18(first_base)) : first_tile(READ18(first_base)),
      slot = slot31();
    if (!a || !slot || RD(c) != start31() - 1 || RD(b) != undo || *(volatile const uint8_t *)(c + 4) ||
        !first_ok(bit, undo, undo) || !bump(6, 7))
        bad(40);
    U rc = media_next(a, b, c, d);
    if (rc || !first_ok(bit, undo, !undo) || slot31() != slot)
        bad(41);
    if (!READ18(err))
        bump(7, 8);
    return rc;
}
static U first_ui(U a, U b, U c, U d) {
    U undo = READ18(undo_first), bit = undo ? existing(READ18(first_base)) : first_tile(READ18(first_base));
    if (READ18(stage) != 8 || !first_ok(bit, undo, !undo))
        bad(42);
    U rc = ui_next(a, b, c, d);
    if (!first_ok(bit, !undo, !undo)) {
        bad(43);
        return rc;
    }
    STORE18(peak, READ18(prior31) + !undo);
    STORE18(candidates, undo ? 0 : (start31() - READ18(first_base)));
    STORE18(order31, undo ? 0 : 100000u * start31());
    if (undo) {
        rank31[start31() - 1] = 0;
        STORE18(plan, 0);
        STORE18(total31, READ18(prior31));
        for (U i = 0, lim = (CARD_COUNT + 8) / 9; i < lim; i++)
            STORE18(pages[i], 0);
    }
    STORE18(ticks31, 0);
    bump(8, 0);
    return rc;
}
static U both31(void) { return first_tile(offset31()) | anchor31(); }
static int window31(U s, U m) {
    return READ18(stage) == 2 && s && slot31() == s && (RD(0x08cd9520) & 0xf0000u) &&
           check31(both31(), before_end(), m) && slot31() == s && READ18(stage) == 2 && fixed();
}
static U media31(U a, U b, U c, U d) {
    if (!READ18(range_mode) || !watching() || !READ18(stage) || READ18(exited))
        return media_next(a, b, c, d);
    if (READ18(stage) >= 6)
        return first_media(a, b, c, d);
    U slot = slot31();
    if (!a || !slot || RD(c) != end31() - 1 || RD(b) || *(volatile const uint8_t *)(c + 4) ||
        !check31(both31(), before_end(), before_end()) || !bump(1, 2))
        bad(12);
    U rc = media_next(a, b, c, d);
    U m = before_end() + 1;
    if (rc || !window31(slot, m)) {
        bad(13);
        return rc;
    }
    if (!READ18(relay_worker))
        STORE18(order31, 100000u * start31() + end31());
    for (U k = m; k < READ18(total31); k++) {
        U i = targets[k];
        U spec[8], undo = 0;
        for (U j = 0; j < 8; j++)
            ((volatile U *)spec)[j] = 0;
        spec[0] = i - 1;
        if (!window31(slot, m)) {
            bad(14);
            return rc;
        }
        U result = media_next(a, (U)(uintptr_t)&undo, (U)(uintptr_t)spec, d);
        m = k + 1;
        if (result) {
            bad(100 + (result & 255));
            return rc;
        }
        if (undo) {
            bad(22);
            return rc;
        }
        if (!list31(m)) {
            bad(23);
            return rc;
        }
        if (!window31(slot, m)) {
            bad(24);
            return rc;
        }
        STORE18(added, m - before_end() - 1);
    }
    STORE18(verified_prefix, m);
    bump(2, 3);
    return rc;
}
static U stable_live, owned31, split_hold;
static void remember_selection31(void) {
    STORE18(audit, 0);
    old_count = CARD_COUNT;
    reviewed = goal31();
    after_count = missing = passes = paths31 = age31 = 0;
    for (U i = 0; i < 313; i++)
        ((volatile U *)catalog31->picked)[i] = 0;
    for (U i = 0; i < reviewed; i++) {
        U j = targets[i] - 1;
        if (j >= old_count)
            return;
        catalog31->picked[j / 32] |= 1u << (j % 32);
    }
    stable_live = 0;
    STORE18(audit, 1);
}
static U ui31(U a, U b, U c, U d) {
    if (!READ18(range_mode) || !watching() || !READ18(stage) || READ18(exited))
        return ui_next(a, b, c, d);
    if (READ18(stage) >= 6)
        return first_ui(a, b, c, d);
    if (READ18(verified_prefix) != goal31() || !check31(both31(), before_end(), goal31()) || !bump(3, 4))
        bad(16);
    /* Only publish in the original UI callback. No worker writes to UI. */
    U visible = both31(), slots = 0;
    for (U i = 1; i <= 9 && !READ18(err); i++) {
        U bit = 1u << (i - 1);
        if (!(bit & local31()))
            continue;
        slots = slots * 10 + i;
        if (bit & visible)
            continue;
        if (!check31(visible, before_end(), goal31())) {
            bad(17);
            break;
        }
        *(volatile uint8_t *)(uintptr_t)(0x8cc28f0 + 128 * (i - 1)) |= 2;
        visible |= bit;
    }
    if (!READ18(err) && check31(local31(), before_end(), goal31())) {
        *(volatile uint16_t *)(uintptr_t)0x8cc26b4 = (uint16_t)(goal31() - 1);
    } else
        bad(18);
    U rc = ui_next(a, b, c, d);
    if (!check31(local31(), goal31(), goal31())) {
        bad(19);
        return rc;
    }
    STORE18(peak, HALF(0x8cc26b4));
    STORE18(candidates, slots);
    if (READ18(remaining31) && !READ18(exited))
        STORE18(queued31, READ18(remaining31));
    if (bump(4, 5)) {
        STORE18(advance31, 0);
        remember_selection31();
        STORE18(range_mode, 0);
    } else
        cancel31();
    return rc;
}
static int guarded31(void) { return watching() || (live18() && READ18(stage) && HALF(0x8a9288c) == 0x300e); }
/* A new visit is eligible only after a real exit and a new entry.
 * Keep diagnostics until the first SET. Do not reuse an interrupted worker. */
static U fresh31;
static int blocked31(void) {
    U st = READ18(stage);
    return st && st != 5 && !READ18(err) && !READ18(exited);
}
/* Read only the stock list, under the same idle conditions as empty rearm.
 * Reject duplicate/unknown identities, inconsistent counts and stale tile flags. */
static int import31(U n) {
    if (n > 98 || RD(0x07897350) != 0x0b3f06f0u || RD(0x0b3f06f0) != n || RD(0x0b3f06f4) != n)
        return 0;
    U limit = CARD_COUNT;
    for (U i = 0; i < limit; i++)
        rank31[i] = 0;
    for (U j = 0; j < n; j++) {
        U p = 0x0b3f06f8 + 32 * j, dir = RD(p + 8), file = RD(p + 12);
        if (RD(p) != 1 || RD(p + 4) != 1 || dir > 999 || file > 9999)
            return 0;
        U key = dir * 10000u + file, lo = 0, hi = CARD_COUNT;
        while (lo < hi) {
            U mid = (lo + hi) / 2;
            if (files31[mid] < key)
                lo = mid + 1;
            else
                hi = mid;
        }
        if (lo >= CARD_COUNT || files31[lo] != key || rank31[lo])
            return 0;
        rank31[lo] = (uint8_t)(j + 1);
        targets[j] = lo + 1;
    }
    STORE18(prior31, n);
    STORE18(total31, n);
    return 1;
}
static int restart31(void) {
    U st = READ18(stage);
    if (!READ18(fresh31) || !READ18(exited) || (st && st != 5) || slot31())
        return 0;
    U base = RD(0x8cc25bc) - 1, cur = RD(0x8cc25c4);
    U n = HALF(0x08cc26b4);
    if (!grid31(base, cur)) {
        STORE18(qcode, 74);
        return 0;
    }
    if ((RD(0x08cd9520) & 0xf0000u) || !import31(n)) {
        STORE18(qcode, 75);
        return 0;
    }
    STORE18(qcode, 76);
    for (U pass = 0; pass < 2; pass++) {
        if (!grid31(base, cur) || !match31(n) || !scan31(base, existing(base)) ||
            (RD(0x08cd9520) & 0xf0000u) || slot31())
            return 0;
    }
    if (!__atomic_exchange_n(&fresh31, 0, __ATOMIC_ACQ_REL))
        return 0;
    STORE18(plan, 0);
    STORE18(relay_worker, 0);
    STORE18(total31, n);
    cancel31();
    STORE18(remaining31, 0);
    STORE18(local_slots, 0);
    for (U i = 0, lim = (CARD_COUNT + 8) / 9; i < lim; i++)
        STORE18(pages[i], 0);
    for (U i = n; i < 100; i++)
        targets[i] = 0;
    STORE18(candidates, 0);
    STORE18(peak, 0);
    STORE18(last_count, 0);
    STORE18(undo_first, 0);
    STORE18(ticks31, 0);
    STORE18(verified_prefix, 0);
    STORE18(added, 0);
    STORE18(order31, 0);
    STORE18(err, 0);
    STORE18(stage, 0);
    STORE18(exited, 0);
    return 1;
}

/* Rebind DCF keys in the new catalog; never use old tile or playback offsets. */
static U lookup31(U key) {
    U lo = 0, hi = CARD_COUNT;
    while (lo < hi) {
        U mid = (lo + hi) / 2;
        if (files31[mid] < key)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo < CARD_COUNT && files31[lo] == key ? lo + 1 : 0;
}
static int unchanged31(void) {
    return published() && CARD_COUNT == recorded_count && stamp == recorded && RD(0x8cc2514) == CARD_COUNT &&
           !HALF(0x8cc26b4) && watching();
}
static void reject_relay(U reason) {
    STORE18(relay_stop, reason);
    STORE18(relay, 0);
    STORE18(range_mode, 0);
    STORE18(pending_q, 0);
    cancel31();
    bad(reason);
}
/* After re-entry, validate up to six queued files per scheduler tick using fresh metadata. */
static void relay_tick(void) {
    U phase = READ18(relay);
    if (!phase)
        return;
    /* Keep the verified queue while outside the grid. Re-entry still requires a fresh catalog and explicit Q
     * + SET. */
    if (phase >= 4 && watching() && ++expiry > 1800) {
        reject_relay(84);
        return;
    }
    if (phase >= 4 && HALF(0x8a9288c) == 0x300e && HALF(0x8cc49e0) == 0x35 && RD(0x8aa44a4) != 1) {
        reject_relay(81);
        return;
    }
    if (phase < 4 || !watching() || !published() || !RD(0x8cc2514) || HALF(0x8cc4872) || RD(0x08cd9524) ||
        (RD(0x08cd9520) & 0xf0000u))
        return;
    if (!unchanged31()) {
        reject_relay(81);
        return;
    }
    U begin = s5_sys_tick_ms();
    for (U batch = 0; batch < 6; batch++) {
        if (batch && (s5_sys_tick_ms() - begin >= 12u || READ18(relay) < 4 || !unchanged31() ||
                      HALF(0x8cc4872) || RD(0x08cd9524) || (RD(0x08cd9520) & 0xf0000u)))
            return;
        U at = READ18(round_at), n = READ18(relay_ready);
        if (at >= catalog31->rounds || at >= 100) {
            reject_relay(82);
            return;
        }
        U index = catalog31->cut[at] + n;
        if (index >= catalog31->cut[at + 1])
            return;
        U key = catalog31->queue[index], pos = lookup31(key);
        if (!pos || !READ18(allowed31[pos - 1])) {
            reject_relay(82);
            return;
        }
        U v = READ18(visit), type = catalog31->kind[pos - 1];
        int ok = type && (!(type & 2u) || zero31(key, 1));
        if (READ18(relay) < 4 || v != READ18(visit) || !watching())
            return;
        if (ok && (type & 1u))
            ok = zero31(key, 0);
        if (READ18(relay) < 4 || v != READ18(visit))
            return;
        if (!ok || !unchanged31()) {
            reject_relay(83);
            return;
        }
        STORE18(allowed31[pos - 1], 1);
        STORE18(relay_ready, n + 1);
    }
}
static U resume31(void) {
    U at = READ18(round_at);
    if (!published())
        return 1;
    if (!unchanged31() || at >= 100 || at >= catalog31->rounds) {
        reject_relay(81);
        return 1;
    }
    U from = catalog31->cut[at], to = catalog31->cut[at + 1], count = to - from;
    if (!count || count > 100 || to > MAX_FILES) {
        reject_relay(82);
        return 1;
    }
    if (READ18(relay_ready) != count) {
        STORE18(qcode, 88);
        return 1;
    }
    U base = RD(0x8cc25bc) - 1, cur = RD(0x8cc25c4), pos = base + cur + 1;
    if (!page_ready31(base))
        return 1;
    if (!restart31()) {
        reject_relay(85);
        return 1;
    }
    U bits = sample31(base, cur), marks = 0, found = 0, n = 1;
    if (!bits || !(bits & (1u << cur))) {
        reject_relay(85);
        return 1;
    }
    remember31(base, bits);
    targets[0] = pos;
    rank31[pos - 1] = 1;
    for (U k = from; k < to; k++) {
        U x = lookup31(catalog31->queue[k]);
        if (!x || READ18(allowed31[x - 1]) != 1) {
            reject_relay(82);
            return 1;
        }
        if (x == pos)
            found++;
        else {
            if (rank31[x - 1] || n >= count) {
                reject_relay(86);
                return 1;
            }
            targets[n++] = x;
            rank31[x - 1] = (uint8_t)n;
        }
        if (x - 1 - base < 9)
            marks |= 1u << (x - 1 - base);
    }
    if (found != 1 || n != count || (marks & bits) != marks) {
        reject_relay(86);
        return 1;
    }
    STORE18(relay, 0);
    STORE18(relay_worker, 1);
    STORE18(owned31, 1);
    STORE18(order31, (at + 1) * 100000u + pos);
    STORE18(remaining31, catalog31->cut[catalog31->rounds] - to);
    STORE18(last_base, base);
    STORE18(local_slots, marks);
    STORE18(total31, count);
    STORE18(plan, pos << 16);
    STORE18(range_mode, 1);
    if (!check31(0, 0, 0)) {
        bad(87);
        return 1;
    }
    return !bump(0, 1);
}
/* Native review only. No key delivery, confirmation or execution from the plugin.
 * Preserve diagnostics across visits separately from current input ownership. */

static int stock_ready31(int disp) {
    if (!watching() || READ18(range_mode) || READ18(pending_q) || READ18(relay) ||
        (READ18(split_hold) && (!disp || !READ18(owned31))) || blocked31() || slot31() || HALF(0x08cc4872) ||
        RD(0x08cd9524) || (RD(0x08cd9520) & 0xf0000u))
        return 0;
    U n = HALF(0x8cc26b4);
    if (n > 100 || (disp && !n))
        return 0;
    if (!READ18(owned31))
        return 1;
    if (READ18(err) || READ18(exited) || READ18(stage) != 5 || !published() || !n || n != goal31() ||
        READ18(verified_prefix) != n)
        return 0;
    U base = RD(0x8cc25bc) - 1, cur = RD(0x8cc25c4);
    if (!grid31(base, cur) || !match31(n))
        return 0;
    U selected = 0;
    for (U i = 0; i < length31(base); i++) {
        U rank = rank31[base + i];
        if (rank && rank <= n && targets[rank - 1] == base + i + 1)
            selected |= 1u << i;
    }
    U bits = scan31(base, selected);
    return bits && (bits & selected) == selected && grid31(base, cur) && !READ18(err) && !READ18(exited) &&
           !slot31() && match31(n);
}
static Next activate_next;
static U tap_expect, tap_events, tap_calls;
#include "s5_key_abi.h"
static void ready_batch(void);
static U note18(U kind) {
    if (kind == 11) {
        ready_batch();
        return READ18(relay) != 0;
    }
    if (kind == 64) {
        if (!READ18(relay_worker) || READ18(audit) != 1 || s5_key_remote_pending() || !stock_ready31(1))
            return 1;
        if (READ18(queued31) != READ18(remaining31))
            return 1;
        if (s5_key_remote_press(S5_KEY_BANK_B0, 64, 100))
            return 1;
        paths31 |= 32;
        STORE18(advance31, READ18(remaining31) != 0);
        return 0;
    }
    if (kind >= 9) {
        if (READ18(relay) != 3 || !idle31() || RD(0x08aa44a4) != 1 || s5_key_remote_pending())
            return 1;
        if (kind == 9)
            return 0;
        if ((kind != 128 && kind != 10 && kind != 16) || HALF(0x08a9288c) != (kind == 128 ? 0x3001 : 0x300c))
            return 1;
        return s5_key_remote_press(S5_KEY_BANK_B0, kind == 10 ? 8 : kind, 40);
    }
    if (kind == 8) {

        if (!stock_ready31(1))
            return 1;
        if (READ18(owned31)) {
            if (READ18(remaining31)) {
                if (READ18(queued31) != READ18(remaining31) || READ18(err))
                    return 1;
                STORE18(advance31, 1);
            }
            paths31 |= 32;
            if (!stock_ready31(1))
                return 1;
            STORE18(audit, 1);
        }
        return 0;
    }
    if (READ18(audit) == 1) {
        if (kind == 5)
            paths31 |= 1;
        if (kind == 3 || kind == 7)
            paths31 |= 2;
    }
    U phase = READ18(relay);
    if (kind == 6 && phase >= 3)
        return 0;
    if (READ18(relay_stop) && (kind == 3 || kind == 7 || kind == 8))
        return 1;
    if (kind == 3 || kind == 5 || kind == 7)
        STORE18(advance31, 0);
    if (kind == 7 && phase == 4 && watching()) {
        STORE18(relay, 5);
        return 1;
    }
    if (kind == 3 && phase == 5 && watching())
        return resume31();
    if (kind == 6 || kind == 5 || kind == 3 || kind == 7) {
        STORE18(relay, 0);
        cancel31();
        if (kind == 7 && phase)
            return 1;
    }
    if (kind == 6) {
        if (watching() && READ18(range_mode) && !READ18(exited) && READ18(stage))
            bad(9);
        return 0;
    }
    if (kind == 2)
        return guarded31();
    if (kind == 5) {
        if (blocked31()) {
            if (READ18(ticks31) < 100)
                return 1;
            bad(21);
        }
        STORE18(exited, 1);
        return 0;
    }
    if (!watching())
        return 1;
    if (kind == 4)
        return blocked31();
    if (kind == 7 || kind == 3) {
        STORE18(seen_total, RD(0x8cc2514));
        STORE18(seen_grid, 100u * RD(0x08cc25bc) + *(volatile const uint8_t *)0x08cc25c8);
        if (kind == 3)
            __atomic_fetch_add(&seen_set, 1, __ATOMIC_ACQ_REL);
    }
    if (kind == 7) {
        if (blocked31())
            return 1;
        if (READ18(range_mode) || READ18(pending_q)) {
            STORE18(range_mode, 0);
            STORE18(pending_q, 0);
            STORE18(qcode, 72);
            return 1;
        }
        STORE18(pending_q, 1);
        STORE18(qcode, 71);
    }
    /* SET or validated native thumbnail activation. No delayed key injection. */
    if ((kind == 7 || kind == 3) && READ18(pending_q)) {
        if (!published()) {
            STORE18(qcode, 71);
            if (kind == 3) {
                STORE18(pending_q, 0);
                return 0;
            }
            return 1;
        }
        U st = READ18(stage);
        if ((st && st != 5) || slot31()) {
            STORE18(qcode, 73);
            return 1;
        }
        STORE18(exited, 1);
        STORE18(fresh31, 1);
        if (!restart31()) {
            if (kind == 3) {
                STORE18(pending_q, 0);
                return 0;
            }
            return 1;
        }
        STORE18(range_mode, 1);
        STORE18(pending_q, 0);
        STORE18(qcode, 77);
        if (kind == 7)
            return 1;
    }
    if (kind == 3 && !READ18(range_mode))
        return 0;
    if (kind != 3 || READ18(err) || READ18(exited) || READ18(stage))
        return 1;

    if (!page_ready31(RD(0x08cc25bc) - 1)) {
        STORE18(qcode, 78);
        if (!start31()) {
            STORE18(range_mode, 0);
            return 0;
        }
        return 1;
    }
    STORE18(audit, 0);
    STORE18(owned31, 1);
    U consumed = choose31();
    if (READ18(remaining31))
        STORE18(split_hold, 1);
    return consumed;
}
/* Native grid events carry a one-based cell, not album position.
 * Keep the stock focus and scroll handlers. Only stock cell activation can
 * use the range path. Never translate a touch into DISP or a synthetic key. */
/* Native thumbnail activation runs after focus has been updated. The
 * expected position is valid only for this synchronous touch dispatch. */
static U activate31(U a, U b, U c, U d) {
    U expect = READ18(tap_expect);
    if (!expect)
        return activate_next(a, b, c, d);
    STORE18(tap_calls, READ18(tap_calls) + 1);
    U base = RD(0x08cc25bc) - 1, cur = RD(0x08cc25c4);
    if (!grid31(base, cur) || base + cur + 1 != expect || slot31() || READ18(relay) || READ18(relay_stop) ||
        (RD(0x08cd9520) & 0xf0000u)) {
        return 0;
    }
    if (!page_ready31(base)) {
        return 0;
    }
    if (READ18(pending_q)) {
        if (READ18(stage) && READ18(stage) != 5)
            return 0;
        STORE18(exited, 1);
        STORE18(fresh31, 1);
        if (!restart31()) {
            return 0;
        }
        STORE18(range_mode, 1);
        STORE18(pending_q, 0);
        STORE18(qcode, 77);
    }
    if (!READ18(range_mode) || READ18(stage) || READ18(exited) || !grid31(base, cur) || note18(3)) {
        return 0;
    }
    if ((READ18(stage) != 6 && READ18(stage) != 1) || !grid31(base, cur)) {
        bad(93);
        return 0;
    }

    return activate_next(a, b, c, d);
}
static U touch20(U a, U b, U c, U d) {
    if (!guarded31())
        return touch_next(a, b, c, d);
    if (READ18(tap_expect))
        return 0;
    if (!READ18(range_mode) && !READ18(pending_q)) {

        return stock_ready31(0) ? touch_next(a, b, c, d) : 0;
    }
    if (!watching() || !b || (b & 3u) || READ18(relay) || READ18(relay_stop) ||
        (!READ18(pending_q) && (READ18(stage) || READ18(err) || READ18(exited))) || slot31() ||
        HALF(0x08cc4872) || RD(0x08cd9524) || (RD(0x08cd9520) & 0xf0000u))
        return 0;
    U tag = HALF(b + 16);
    if (tag == 0x10a2 && (a == 0 || a == 1))
        return touch_next(a, b, c, d);
    if (tag != 0x10a3 || (a != 0 && a != 1 && a != 7))
        return 0;
    U cell = RD(b + 20), base = RD(0x08cc25bc) - 1;
    if (!cell || cell > 9)
        return 0;
    if (a == 7) {
        STORE18(tap_events, READ18(tap_events) + 1);
    }
    if (!published() || base >= CARD_COUNT || cell > length31(base) || RD(0x8cc2514) != CARD_COUNT)
        return 0;
    if (a != 7)
        return touch_next(a, b, c, d);
    STORE18(tap_expect, base + cell);
    U rc = touch_next(a, b, c, d);
    STORE18(tap_expect, 0);
    return rc;
}
static U entry18(U a, U b, U c, U d) {
    if (!READ18(active) && a == 0x300e) {
        cancel31();
        if (READ18(relay) == 3 && a == 0x300e) {
            STORE18(preloaded, 0);
            stable_cell = stable_ticks = 0;
            STORE18(relay_ready, 0);
            STORE18(relay, 4);
        } else
            STORE18(relay, 0);
    }
    if (live18() && a == 0x300e) {
        if (!READ18(active)) {
            STORE18(range_mode, 0);
            STORE18(relay_stop, 0);
            if (checking31())
                STORE18(preloaded, 0);
            STORE18(advance31, 0);
            STORE18(audit, 0);
            STORE18(owned31, 0);
            STORE18(split_hold, READ18(relay) != 0);
            STORE18(pending_q, 0);
            STORE18(qcode, 70);
            STORE18(seen_set, 0);
            STORE18(seen_total, 0);
            STORE18(seen_grid, 0);
            STORE18(tap_calls, 0);
            STORE18(tap_events, 0);
            STORE18(active, 1);
            STORE18(hit, READ18(preloaded) && published());
            STORE18(preloaded, 0);
            STORE18(scan_error, 0);
            if (!READ18(hit)) {
                STORE18(ready_visit, 0);
                __atomic_fetch_add(&visit, 1, __ATOMIC_ACQ_REL);
            }
            if (READ18(exited))
                STORE18(fresh31, 1);
        }
        STORE18(active, 1);
    }
    return orig[0](a, b, c, d);
}
static void observe_exit31(U path) {
    if (READ18(audit) == 1 || checking31()) {
        paths31 |= path;
        if (READ18(audit) == 1) {
            STORE18(preloaded, 0);
            idle_ticks = 0;
            STORE18(audit, 2);
        }
    }
}
static U request18(U a, U b, U c, U d) {
    if (watching())
        observe_exit31(4);
    cancel31();
    if (watching()) {
        STORE18(relay, 0);
        STORE18(exited, 1);
        STORE18(active, 0);
        if (__atomic_exchange_n(&fresh31, 0, __ATOMIC_ACQ_REL))
            return orig[1](a, b, c, d);
        STORE18(last_count, HALF(0x08cc26b4));
        if (READ18(range_mode) && READ18(stage) && (READ18(stage) != 5 || !match31(goal31())))
            bad(20);
    }
    return orig[1](a, b, c, d);
}
static U return18(U a, U b, U c, U d) {
    if (a == 1)
        observe_exit31(8);
    cancel31();
    if (a == 1) {
        if (READ18(relay) != 3)
            STORE18(relay, 0);
        if (READ18(active))
            STORE18(exited, 1);
        STORE18(active, 0);
    }
    return orig[2](a, b, c, d);
}
/* Resume only after verified navigation; resume31 also validates anchor membership. */
static void ready_batch(void) {
    U at = READ18(round_at);
    if (READ18(relay) != 4 || !unchanged31() || !at || at >= 100 || at >= catalog31->rounds ||
        READ18(relay_ready) != catalog31->cut[at + 1] - catalog31->cut[at] || READ18(relay_stop) ||
        slot31() || (RD(0x08cd9520) & 0xf0000u) || !match31(0)) {
        stable_ticks = 0;
        return;
    }
    U base = RD(0x08cc25bc) - 1, cur = RD(0x08cc25c4), pos = base + cur + 1;
    if (!grid31(base, cur) || !page_ready31(base)) {
        stable_ticks = 0;
        return;
    }
    if (stable_cell != pos) {
        stable_cell = pos;
        stable_ticks = 0;
    }
    if (++stable_ticks < 5)
        return;
    if (resume31())
        return;
    if (READ18(stage) != 1 || !grid31(base, cur) || !match31(0) || slot31()) {
        bad(96);
        return;
    }
    activate_next(0, 0, 0, 0);
}
static U poll18(void) {
    /* Some stock dialogs tear down the grid without either back-key callback.
       A sustained live view starts a read-only comparison, never a confirmation. */
    if (READ18(active) && READ18(audit) == 1 && READ18(stage) == 5 &&
        ((HALF(0x08a9288c) == 0x1001 && RD(0x08a928b4) == 1 && RD(0x08aa1110) == 1 &&
          *(volatile const uint8_t *)0x08aa0ca7 != 2) ||
         (READ18(advance31) && HALF(0x08a9288c) == 0x3001 && RD(0x08aa1110) == 2 && RD(0x08aa44a4) == 1)) &&
        !RD(0x08aa1120) && !RD(0x08cd9524) && !(RD(0x08cd9520) & 0xf0000u) && !slot31()) {
        if (++stable_live >= 8) {
            observe_exit31(16);
            STORE18(exited, 1);
            STORE18(active, 0);
        }
    } else
        stable_live = 0;
    scan_tick31();
    inspect31();
    relay_tick();
    if (READ18(range_mode) && watching() && start31() && !end31() && !READ18(stage) && !READ18(err) &&
        !READ18(exited)) {
        U base = RD(0x08cc25bc) - 1, cur = RD(0x08cc25c4);
        U bits = page_ready31(base) ? sample31(base, cur) : 0;
        if (bits && !end31() && !READ18(stage))
            remember31(base, bits);
    }
    if (watching() && READ18(stage) && READ18(stage) != 5 && READ18(ticks31) < 100)
        __atomic_fetch_add(&ticks31, 1, __ATOMIC_ACQ_REL);
    return live18();
}
static U value18(U k) {
    if (k == 7) {
        if (!watching())
            return 0;
        if (READ18(relay_stop) || READ18(err))
            return 7;
        if (READ18(relay))
            return 6;
        if (READ18(pending_q))
            return !published() ? 4 : 5;
        if (!READ18(range_mode))
            return 1;
        if (READ18(stage))
            return 6;
        return start31() ? 3 : 2;
    }
    if (READ18(relay_stop)) {
        if (k == 0)
            return 30;
        if (k == 6)
            return READ18(relay_stop);
    }
    if (READ18(audit) && (!READ18(active) || !watching())) {
        switch (k) {
        case 0:
            return READ18(relay) == 3 ? 26 : 20 + READ18(audit);
        case 1:
            return old_count;
        case 2:
            return reviewed;
        case 3:
            return after_count;
        case 4:
            return missing;
        case 5:
            return paths31 * 10 + passes;
        case 6:
            return READ18(scan_error) ? READ18(scan_error)
                                      : (READ18(audit) >= 8 ? 90 + READ18(audit) : READ18(err));
        }
    }
    if (!READ18(stage) && !start31()) {
        switch (k) {
        case 1:
            return READ18(seen_grid);
        case 2:
            return READ18(seen_set);
        case 3:
            return READ18(seen_total);
        case 4:
            return published() ? CARD_COUNT : 0;
        case 5:
            return READ18(qcode) + 100 * READ18(hit);
        }
    }
    switch (k) {
    case 0:
        if (READ18(relay_worker) && READ18(stage) == 5)
            return 10 + READ18(round_at) + 1;
        return !READ18(stage) && start31() ? 9 : READ18(stage);
    case 1:
        return READ18(stage) == 5 && READ18(remaining31) ? READ18(remaining31) : READ18(candidates);
    case 2:
        return READ18(added);
    case 3:
        return READ18(order31);
    case 4:
        return READ18(peak);
    case 5:
        return READ18(last_count);
    case 6:
        return READ18(scan_error) ? READ18(scan_error) : READ18(err);
    default:
        return 0;
    }
}
void pair_close(void) {
    cancel31();
    STORE18(closed, 1);
    STORE18(active, 0);
    STORE18(window, 0);
}
void pair_window(U open) { STORE18(window, open && !READ18(closed)); }
static U connect18(void) {
    if (!READ18(window) || READ18(closed) || READ18(attached))
        return 1;
    const U site[] = {0x0686d28c, 0x0686d61c, 0x0686d8c4, 0x072e2554, 0x068705b8, 0x0687041e, 0x06870fce};
    const U code[] = {0xfc09f7f9, 0xf85bf04e, 0xf946f02e, 0xfefff007, 0xfb1bf000, 0xfc19f7fe, 0xfe43f04a};
    Next cb[] = {entry18, request18, return18, media31, ui31, touch20, activate31};
    Next *saved[] = {orig, orig + 1, orig + 2, &media_next, &ui_next, &touch_next, &activate_next};
    if (RD(0x072e2540u) != 0x4c9bb538u || HALF(0x06870fdau) != 0xf243u || HALF(0x06870fdcu) != 0xeu ||
        RD(0x063bf3ccu) != 0xb086496du)
        return 2;
    for (U i = 0; i < 7; i++)
        if (HALF(site[i]) != (code[i] & 65535u) || HALF(site[i] + 2) != (code[i] >> 16))
            return 2;
    for (U i = 0; i < 7; i++) {
        if (s5_hook_bl(site[i], (void *)cb[i], &ids[i], (void **)saved[i])) {
            while (i)
                (void)s5_hook_remove(ids[--i]);
            return 3;
        }
    }
    STORE18(attached, 1);
    return 0;
}
const S5RangeService pair_service = {1, sizeof(S5RangeService), connect18, poll18, value18, note18};
