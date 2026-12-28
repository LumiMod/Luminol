/* Experimental DC-S5 2.90 video and still gamma. Q and Photo Style share a session choice.
 * No SD/KV, RGB or chroma correction, exposure changes or metadata override.
 * G48 preview/video and two G28 photo lanes. The camera supplies its own grid.
 * Requires reboot-only lifetime and exclusive HookSvc v3. The in_flight
 * count is diagnostic/UI coordination only; it never permits code reuse.
 * See tools/test_lc3curve_qemu.py for regeneration and verification. */
#include "s5_plugin_abi.h"

#define PLUGIN_ID  0x5643334cu
#define SITE       0x0651544cu
#define ORIGINAL   0xfaf0f255u
#define NEXT       0x0676aa31u
#define STOCK      0x06ecc01cu
/* DC-S5 V2.90 decoded shooting selector. The stock getter at 066411d0
 * reads this byte. MODE_DIAL_MOVIE is 13 in the firmware table, distinct
 * from the physical-key event enum. See test_lc3curve_qemu.py. */
#define DIAL       0x08ca96bau
#define MOVIE      13u
#define LV_MODE    0x08aa0ca7u
#define SELECTION  0x08cc185au
#define STYLE      0x08cc1864u
#define RECORDING  0x0b3939d8u
#define SHADOW     0x08ab3370u
#define TAG_STOCK  0x7e6fb96au
#define TAG_EI800  0x39b6da0cu
/* The stock wheel dispatch and the PB1 horizontal-list painter.
 * The key map, Q/back/half-press and all native style IDs stay untouched. */
#define QTURN      0x068b6488u
#define QSTEP      0x068b61f5u
#define STRIP_FN   0x0734cbd8u
#define QSTRIP     0x0b3badd8u
#define QCELL      0x0b3bb368u
#define ITEM_FN    0x07302bb1u
#define DRAW_FN    0x0734c913u
#define ACTIVITY   0x08a928b4u
#define PAGE       0x08a9288cu
#define QSLOT      0x08cc4872u
#define CURSOR     0x08cc4874u
#define SLOTS      0x08a6dc6cu
#define ROWS       0x08a6af54u
#define PB         0x0b392e90u
#define MOVING     0x08cc4a55u
#define PUBLISH    0x090c9462u
#define PREF       0x062af0fbu
#define TIMER      0x08ab6394u
#define LOAD(x)    __atomic_load_n(&(x), __ATOMIC_ACQUIRE)
#define SAVE(x,v)  __atomic_store_n(&(x), (v), __ATOMIC_RELEASE)
_Static_assert(((QTURN | STRIP_FN) & 3u) == 0, "aligned Q calls only");

#define COUNT(x) (sizeof(x) / sizeof((x)[0]))

static const S5TrEntry k_lc3v_tr[] = {
    TRANSLATION("lc3v.colour", S5_LANG_EN, "Native gamut (unchanged)"),
    TRANSLATION("lc3v.colour", S5_LANG_ZH, "原有色域（未转换）"),
    TRANSLATION("lc3v.enable", S5_LANG_EN, "Enable EI 800 gamma"),
    TRANSLATION("lc3v.enable", S5_LANG_ZH, "启用 EI 800 曲线"),
    TRANSLATION("lc3v.fail", S5_LANG_EN, "Conflict. Leave off and restart."),
    TRANSLATION("lc3v.fail", S5_LANG_ZH, "接口冲突，请保持关闭并重启"),
    TRANSLATION("lc3v.gboth", S5_LANG_EN, "EI800 / G28 03 BOTH"),
    TRANSLATION("lc3v.gboth", S5_LANG_ZH, "EI800 G28 03 两处"),
    TRANSLATION("lc3v.gobj", S5_LANG_EN, "EI800 / G28 03 OBJ"),
    TRANSLATION("lc3v.gobj", S5_LANG_ZH, "EI800 G28 03 对象"),
    TRANSLATION("lc3v.gset", S5_LANG_EN, "EI800 / G28 03 SET"),
    TRANSLATION("lc3v.gset", S5_LANG_ZH, "EI800 G28 03 设置"),
    TRANSLATION("lc3v.gswap", S5_LANG_EN, "EI800 LV / G28 swap"),
    TRANSLATION("lc3v.gswap", S5_LANG_ZH, "EI800 G28 已换入"),
    TRANSLATION("lc3v.need", S5_LANG_EN, "Select V-Log in PASM or video"),
    TRANSLATION("lc3v.need", S5_LANG_ZH, "请在 P/A/S/M 或视频 M 选 V-Log"),
    TRANSLATION("lc3v.next", S5_LANG_EN, "Return to Live View. Check curve."),
    TRANSLATION("lc3v.next", S5_LANG_ZH, "回到取景后再核对当前曲线"),
    TRANSLATION("lc3v.offline", S5_LANG_EN, "Curve UI unavailable"),
    TRANSLATION("lc3v.offline", S5_LANG_ZH, "曲线接口未就绪"),
    TRANSLATION("lc3v.record", S5_LANG_EN, "Stop recording before switching"),
    TRANSLATION("lc3v.record", S5_LANG_ZH, "请先停止录像再切换"),
    TRANSLATION("lc3v.shadow", S5_LANG_EN, "Current curve"),
    TRANSLATION("lc3v.shadow", S5_LANG_ZH, "当前曲线"),
    TRANSLATION("lc3v.tab", S5_LANG_EN, "LogC3"),
    TRANSLATION("lc3v.tab", S5_LANG_ZH, "LogC3 曲线"),
    TRANSLATION("lc3v.wait", S5_LANG_EN, "Check V-Log in Live View"),
    TRANSLATION("lc3v.wait", S5_LANG_ZH, "请回取景确认 V-Log 生效"),
};

#define GAMMA_PREFIX "lc3v"
#define MODULE_NAME "lc3curve"

typedef struct {
    uint16_t head[5], widths[48], deltas[48], tail[34];
} Packet;
_Static_assert(sizeof(Packet) == 270u && offsetof(Packet, deltas) == 0x6au, "S5 packet");
_Static_assert((SITE & 3u) == 0u, "require an aligned BL");

/* Analytic LogC3 SUP 3.x EI 800, exposure-relative, on the S5 V-Log grid.
 * Quarter codes in the full-range 10-bit model. No donor camera data. */
static const uint16_t delta[48] = {
    0, 0, 0, 0, 59, 321, 319, 208, 137, 106, 85, 73,
    115, 91, 75, 65, 107, 84, 71, 63, 102, 82, 69, 60,
    101, 80, 69, 60, 99, 80, 68, 59, 52, 46, 42, 38,
    36, 32, 31, 28, 27, 49, 44, 40, 36, 35, 31, 57,
};
static Packet curve;
static const S5UiSvc *ui;
static const S5HookSvcV3 *hooks;
static const S5SysSvc *sys;
static S5HookId handle = S5_HOOK_INVALID_ID, turn_id = S5_HOOK_INVALID_ID,
                strip_id = S5_HOOK_INVALID_ID;
static S5UiHandle hud = S5_UI_INVALID_HANDLE;
static void *next_slot, *next_turn, *next_strip;
/* A driver receipt belongs to one generation only. */
static uint32_t armed, serial, receipt, in_flight, online, restoring, consuming;
static uint32_t joining, join_start, hud_on, surface_ok, requested_at, first_ok;
static uint32_t drawing, position, frames, packets;
static uint32_t registered, rebinding;
enum { FIXED_SITES=6, ALL_SITES=9 };
static uint32_t branch_words[ALL_SITES];
static const S5ResidentHook bindings[ALL_SITES];
typedef uint32_t (*StockKey)(uint32_t);
typedef uint32_t (*Consumer)(const Packet *);

/* Main Photo Style shares the same driver request with Q. Library IDs
 * and user slots stay native. These are aligned calls on DC-S5 V2.90. */
#define DETAIL     0x068a7470u
#define PAGE_FN    0x068a5665u
#define PREVIOUS   0x068a57f0u
#define PREV_FN    0x068a55e3u
#define FOLLOWING  0x068a584cu
#define FOLLOW_FN  0x068a55b1u
#define ORIGIN     0x08a92bacu
#define CANCELLED  0x08a92babu
#define ENTRY_SID  0x08cad3fbu
#define ITEM_COUNT 0x08cc1866u
#define ITEM_RANK  0x08cc1867u
#define PENDING    0x08ca8504u
#define TITLE_DRAW 0x0733a39cu
#define TEXT_FN    0x0733a26fu
#define UTF_WRITE  0x0733a595u
#define UTF_WIDTH  0x0734eb1bu
#define MARK_DRAW  0x072eb7ecu
#define GLYPH_FN   0x072eb433u
_Static_assert(((DETAIL|PREVIOUS|FOLLOWING|TITLE_DRAW|MARK_DRAW)&3u)==0,"aligned");
static S5HookId detail_id=S5_HOOK_INVALID_ID, prev_id=S5_HOOK_INVALID_ID,
    follow_id=S5_HOOK_INVALID_ID, title_id=S5_HOOK_INVALID_ID, mark_id=S5_HOOK_INVALID_ID;
static void *next_detail,*next_prev,*next_follow,*next_title,*next_mark;
static uint32_t menu_stamp, menu_busy, menu_gate, resume_wait, resume_time;
static uint32_t last_face, title_hits, mark_hits, last_badge, last_title;

#ifdef S5_HOST_TEST
/* The host harness supplies a synthetic address space, never a camera mapping. */
static uint32_t read32(uint32_t addr);
static uint32_t read16(uint32_t addr);
static uint32_t read8(uint32_t addr);
static uint32_t hash_bytes(uint32_t addr, uint32_t len);
static uintptr_t host_pointer(uintptr_t address);
static uint32_t frame_address(volatile uint32_t *marker);
#define OEM_PTR(p) host_pointer((uintptr_t)(p))
#else
#define OEM_PTR(p) ((uintptr_t)(p))
#define frame_address(p) ((uint32_t)(uintptr_t)(p))
static uint32_t read32(uint32_t addr) {
    return *(const volatile uint32_t *)(uintptr_t)addr;
}
static uint32_t read16(uint32_t addr) {
    return *(const volatile uint16_t *)(uintptr_t)addr;
}
static uint32_t read8(uint32_t addr) {
    return *(const volatile uint8_t *)(uintptr_t)addr;
}
static uint32_t hash_bytes(uint32_t addr, uint32_t len) {
    uint32_t h = 2166136261u;
    for (uint32_t i = 0; i < len; ++i)
        h = (h ^ read8(addr + i)) * 16777619u;
    return h;
}
#endif
static int compatible(void) {
    return read32(SITE) == ORIGINAL && read32(SITE - 4u) == 0x51a8f8adu &&
        read32(SITE + 4u) == 0xf8ad8820u && read32(NEXT - 1u) == 0x4604b538u &&
        read32(0x0676aa3cu) == 0xf62a4620u && read32(0x06595098u) == 0x8843b5f0u &&
        read32(0x06595110u) == 0xf8b02042u && hash_bytes(STOCK, 156u) == 0xc1f6318cu;
}

/* Built once, before a hook can exist. The packet remains immutable. */
static int provision(void) {
    uint32_t x = 0u, y = 0u;
    for (uint32_t i = 0; i < COUNT(delta); ++i) {
        uint32_t v = read8(STOCK + 12u + i);
        if (v < 6u || v > 14u || delta[i] > 323u) return 0;
        x += 1u << v;
        y += delta[i];
        if (i == 5u && (x != 4096u || y != 380u)) return 0;
        curve.widths[i] = (uint16_t)v;
        curve.deltas[i] = delta[i];
    }
    return x == 139008u && y == 3532u;
}

static int matches_stock(const Packet *p) {
    if (!p || ((uintptr_t)p & 1u)) return 0;
    for (uint32_t i = 0; i < COUNT(p->head); ++i)
        if (p->head[i] || curve.head[i]) return 0;
    for (uint32_t i = 0; i < COUNT(delta); ++i) {
        if (p->widths[i] != read8(STOCK + 12u + i) || p->widths[i] != curve.widths[i] ||
            p->deltas[i] != read16(STOCK + 60u + 2u * i) || curve.deltas[i] != delta[i])
            return 0;
    }
    for (uint32_t i = 0; i < COUNT(p->tail); ++i)
        if (p->tail[i] || curve.tail[i]) return 0;
    return 1;
}

/* The dial decoder uses firmware values. Don't use key-event numbers here.
 * A change of dial invalidates every outstanding preview, including a
 * pending quick-menu join and a deferred restore after Back. */
#define PHOTO_SITE  0x0673c680u
#define PHOTO_NEXT  0x0652911fu
#define PHOTO_TABLE 0x06ec6dd8u
#define PHOTO_CTL   0x08f9b390u
#define PHOTO_STRIDE 0x170u
#define PHOTO_COUNT 19u
#define PHOTO_POOL  0x0a5e2560u
#define PHOTO_STEP  0xf90u
#define PHOTO_SIZE  156u
_Static_assert(!(PHOTO_SITE&3u), "aligned photo call");
static S5HookId photo_id=S5_HOOK_INVALID_ID;
static void *next_photo;
static uint32_t owner_dial, joining_dial, resume_dial;
static uint32_t photo_done, photo_miss, photo_token, photo_result, photo_seen;
static uint32_t photo_seq, photo_task, photo_dial, photo_modes, photo_downstream;
enum { BAD_SETTING=1u, BAD_OBJECT=2u, MODES_CHECKED=4u };
static int still_dial(uint32_t d) {
    return d==11u || d==16u || d==17u || d==18u;
}
static int supported_dial(void) {
    uint32_t d=read8(DIAL);
    return (d==MOVIE || (still_dial(d) && !read8(RECORDING))) &&
           (!LOAD(armed) || d==LOAD(owner_dial));
}
static int photo_compatible(void) {
    return read32(0x06798cecu)==PHOTO_CTL && read32(0x06798900u)==0x01c0ebc0u &&
        read32(0x06798904u)==0x1100eb01u && read32(0x0679890cu)==0x21131401u &&
        read32(0x06798910u)==0xf3f1fbb0u && read32(0x06798914u)==0x0013fb01u &&
        read32(PHOTO_SITE)==0xfd4df5ecu && read32(PHOTO_SITE-4u)==0x46204642u &&
        read32(PHOTO_SITE+4u)==0x4642a902u && read32(0x06529120u)==0xf5ad4ff0u &&
        read32(0x067c9becu)==0xf100b570u && read32(0x06515c94u)==0x43f0e92du &&
        hash_bytes(PHOTO_TABLE,4u*PHOTO_SIZE)==0x1f401060u;
}

static int preview_source(void) {
    return supported_dial() && read8(LV_MODE) == 1u &&
           read8(STYLE) == 10u && read8(SELECTION) == 10u;
}

static int q_compatible(void) {
    return read32(QTURN) == 0xfeb4f7ffu && read32(QTURN - 4u) == 0xe051e061u &&
        read32(QTURN + 4u) == 0xf002e06cu && read32(QSTEP - 1u) == 0x47f0e92du &&
        read32(0x068b6468u) == 0xe00d2001u && read32(0x068b649cu) == 0xe7f32000u &&
        read32(0x068b628cu) == 0xfd8ff59bu;
}

static int menu_compatible(void) {
    return read32(DETAIL)==0xf8f8f7feu && read32(DETAIL-4u)==0x4620e7d1u &&
        read32(DETAIL+4u)==0x4620e7cdu && read32(PAGE_FN-1u)==0x47f0e92du &&
        read32(PREVIOUS)==0xfef7f7ffu && read32(PREVIOUS+4u)==0x2006e02cu &&
        read32(FOLLOWING)==0xfeb0f7ffu && read32(FOLLOWING+4u)==0x47f0e8bdu &&
        read32(FOLLOW_FN-1u)==0xb51048d1u && read16(PREV_FN-1u)==0x48c5u &&
        read32(0x068a555cu)==0x4604b510u && read32(0x068a5448u)==0xb919b510u;
}

/* PB1 is a late-loaded overlay. Never inspect its body before LOAD.
 * Check the three mutable instructions separately from the layout anchors. */
static int pb_layout(void) {
    return read32(S5_PB1_BASE_ADDR)==S5_PB_LOAD_MAGIC &&
        read32(STRIP_FN + 4u) == 0x7b004604u && read32(STRIP_FN + 8u) == 0x28012500u &&
        read32(ITEM_FN - 1u) == 0x4ffee92du && read32(ITEM_FN + 3u) == 0x48d44604u &&
        read32(0x0734cc1cu) == 0x47886941u && read32(0x0734ca84u) == 0x4798e041u &&
        read16(DRAW_FN - 1u) == 0xb5f0u && read16(DRAW_FN + 1u) == 0xb08bu &&
        read32(TITLE_DRAW-4u)==0x0070e88du &&
        read32(TITLE_DRAW+4u)==0x40fee8bdu && read32(0x0739d248u)==0xfc13f7b1u &&
        read32(UTF_WRITE-1u)==0xb085b5f0u && read16(UTF_WIDTH-1u)==0x460au &&
        read16(UTF_WIDTH+1u)==0x4601u && read16(TEXT_FN-1u)==0xe92du &&
        read32(MARK_DRAW+4u)==0x461e4604u &&
        read32(0x072eb850u)==0xed8d6620u && read32(0x072eb78cu)==0xfcedf7ffu &&
        read16(GLYPH_FN-1u)==0xe92du && read16(GLYPH_FN+1u)==0x4ff0u &&
        read32(0x072eb4a4u)==0x2001d548u && read32(0x072eb58cu)==0xfbcbf7f6u &&
        read32(0x072eb748u)==0x9802e9d6u;
}

static int sites_match(uint32_t begin, uint32_t end, int allow_stock) {
    for (uint32_t i=begin; i<end; ++i) {
        const S5ResidentHook *b=&bindings[i];
        uint32_t linked=LOAD(branch_words[i]), live=read32(b->target);
        if (allow_stock && live==b->stock) continue;
        if (!linked || live!=linked) return 0;
    }
    return 1;
}

static int bind_group(uint32_t begin, uint32_t end) {
    for (uint32_t i=begin; i<end; ++i) {
        if (begin==FIXED_SITES && (read8(RECORDING) || !pb_layout())) return 0;
        if (hooks->bind_resident(&bindings[i])!=S5_HOOK_OK) return 0;
    }
    return sites_match(begin,end,0);
}
static int menu_links(void) {
    return (uintptr_t)LOAD(next_detail)==PAGE_FN && (uintptr_t)LOAD(next_prev)==PREV_FN &&
           (uintptr_t)LOAD(next_follow)==FOLLOW_FN && (uintptr_t)LOAD(next_title)==TEXT_FN &&
           LOAD(next_mark)!=0;
}

static int fixed_links(void) {
    return sites_match(0,FIXED_SITES,0) && (uintptr_t)LOAD(next_photo)==PHOTO_NEXT &&
        read32(SITE - 4u) == 0x51a8f8adu &&
        read32(SITE + 4u) == 0xf8ad8820u &&
        read32(QTURN + 4u) == 0xf002e06cu && (uintptr_t)LOAD(next_turn) == QSTEP &&
        (uintptr_t)LOAD(next_slot) == NEXT;
}

static int links_live(void) {
    return fixed_links() && pb_layout() && sites_match(FIXED_SITES,ALL_SITES,0) &&
           menu_links() && LOAD(next_strip);
}

static int own_calls(void) {
    return LOAD(registered) && LOAD(online) && links_live();
}

static int plain_source(void) {
    return supported_dial() && read8(STYLE) == 10u && read8(SELECTION) == 10u;
}

/* Stock horizontal Q has separate 12-slot banks. On the photo page
 * 70C4, V-Log may lead straight to MY1. On 70C5 HLG can be between them.
 * Require the published page to match before using a mirror of this bank. */
static int has_row(uint32_t page) {
    return page==0x70c5u || (page==0x70c4u && still_dial(read8(DIAL)));
}
static int same_row(void) {
    uint32_t page=read16(PAGE);
    return has_row(page) && read16(PB+8u)==page;
}
static int assigned(uint32_t row,int mirror) {
    uint32_t page=read16(PAGE);
    if (!has_row(page) || row>=12u) return 0;
    uint32_t bank=(page&1u)*24u;
    if (read16(0x08cc555eu+bank+2u*row)!=0x32u) return 0;
    return !mirror || (read16(PB+8u)==page && read16(PB+0x47ceu+bank+2u*row)==0x32u);
}

static int quick(void) {
    return read32(ACTIVITY) == 0xbbu && has_row(read16(PAGE)) &&
           supported_dial() && read16(0x08cc5514u) == 0x36u;
}

/* The low bit of the page selects this bank. The camera's other bank byte
 * was 0xe9 on the measured body, never use it as a 0..1 array index.
 * Follow no pointer from a transient menu, even if the slot looks valid. */
static int focused(void) {
    if (!quick() || read8(0x08a9322au) || read32(QSLOT + 10u) != SLOTS ||
        read32(0x08cc4a40u) != 92u) return 0;
    uint32_t row = read16(QSLOT);
    if (!assigned(row,0) ||
        read8(SLOTS + 8u*row + 2u) != 4u || read32(SLOTS + 8u*row + 4u) != ROWS)
        return 0;
    const uint32_t vlog = ROWS + 14u * 8u;
    return read16(vlog) == 10u && read8(vlog + 2u) == 4u &&
           read8(vlog + 3u) == 1u && !read32(vlog + 4u);
}

static int anchor(void) {
    return focused() && !read8(MOVING) && read16(CURSOR) == 10u && plain_source();
}

static int settled(void) {
    if (!anchor() || read8(0x08ca8504u) || read8(PUBLISH) != 10u || read8(PREF) != 10u)
        return 0;
    uint32_t row = read16(QSLOT);
    return assigned(row,1) &&
        read16(PB + 0x3ae2u) == row &&
        read32(PB + 0x3aecu) == SLOTS && read16(PB + 0x3ae4u) == 10u &&
        read8(PB + 0xacau) == 10u && read8(PB + 0xad4u) == 10u &&
        !read8(PB + 0x3cc5u) && read32(PB + 0x3cbcu) == read32(0x08cc4a4cu);
}

static void retire(uint32_t token) {
    if (!token || !__atomic_compare_exchange_n(&armed,&token,0u,0,
                                               __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) return;
    SAVE(restoring,1u);
    /* A returning callback must not clear a later selection's receipt. */
    (void)__atomic_compare_exchange_n(&receipt,&token,0u,0,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE);
}

static void disarm(void) {
    retire(LOAD(armed));
}

static void request(void) {
    if (!own_calls() || !supported_dial() || read8(RECORDING)) return;
    SAVE(owner_dial,read8(DIAL));
    uint32_t token = __atomic_add_fetch(&serial, 1u, __ATOMIC_ACQ_REL);
    if (!token) token = __atomic_add_fetch(&serial, 1u, __ATOMIC_ACQ_REL);
    SAVE(receipt, 0u);
    SAVE(restoring, 0u);
    SAVE(first_ok, 0u);
    SAVE(requested_at, read32(TIMER));
    SAVE(armed, token);
}

/* A control receipt is current only while the driver still contains the
 * exact packet. LV_MODE may normally change before the still task runs. */
static int current_receipt(uint32_t token) {
    return token && token==LOAD(receipt) && own_calls() && plain_source() &&
           hash_bytes(SHADOW,120u)==TAG_EI800 &&
           token==LOAD(armed) && token==LOAD(receipt);
}

static int acknowledged(void) {
    return current_receipt(LOAD(armed));
}

/* No first application in REC, no re-entry after a lost confirmation.
 * The caller must not sample a half-written shadow in the scheduler. */
static int late(uint32_t token) {
    if (read8(RECORDING) || LOAD(first_ok)==token) return !current_receipt(token);
    return read32(TIMER)-LOAD(requested_at)>=6000u;
}

static int live_page(void);

/* No second style number in Panasonic RAM. The page's real selector,
 * preference and published base must agree. Do not infer V-Log from the
 * base alone: MY1..MY10 can use that very same base. */
static int details(void) {
    return read32(ACTIVITY)==41u && read16(PAGE)==0x1003u && supported_dial() &&
        read8(ORIGIN)<=1u && !read8(CANCELLED) && !read8(RECORDING);
}
static int parent_list(void) {
    uint32_t page=read16(PAGE);
    return read32(ACTIVITY)==2u && (page==0x1002u || page==0x10cdu);
}
static int face_allowed(void) {
    uint32_t page=read16(PAGE);
    return (details() || parent_list()) && read16(PB+8u)==page &&
        !read8(RECORDING) && read8(PREF)==10u && read8(PUBLISH)==10u &&
        read8(PB+0xacau)==10u && read8(PB+0xad4u)==10u && acknowledged();
}

/* Verify the actual enabled list. There may be disabled items between
 * V-Log and the next selectable entry. Never assume HLG, MY or a slot. */
static int menu_top(void) {
    if (!details() || read16(QSLOT) || read8(PENDING) || read8(ENTRY_SID)>=40u ||
        read8(LV_MODE)!=1u || read8(STYLE)!=read8(PUBLISH) || !own_calls() ||
        read8(SELECTION)!=read8(PREF) || read16(PB+8u)!=0x1003u ||
        read16(PB+0x3ae2u) || read8(PB+0xacau)!=read8(SELECTION) ||
        read8(PB+0xad4u)!=read8(STYLE)) return 0;
    uint32_t sid=read8(SELECTION), at=0u, count=0u, have=0u;
    if (sid>=40u || (sid<30u && sid!=read8(STYLE))) return 0;
    for (uint32_t j=0;j<28u;j++) {
        uint32_t p=ROWS+8u*j, id=read16(p), state=read8(p+2u);
        if (!state || state>4u || id>=40u || read8(p+3u)!=1u || read32(p+4u)) return 0;
        if (state!=4u) continue;
        count++;
        if (id==10u) {
            if (have || j!=14u) return 0;
            have=1u;
        }
        if (id==sid) {
            if (at) return 0;
            at=count;
        }
    }
    return have && at && count>=2u && read16(ROWS+224u)==0xffffu &&
        read8(ITEM_RANK)==at && read8(ITEM_COUNT)==count &&
        read8(PB+0xad7u)==at && read8(PB+0xad6u)==count;
}

/* The stamp covers this invocation of the native editor only. The stock
 * snapshot records SID 10 for both choices, so Back needs one more bit.
 * Capture it before the first edit, not when leaving the page. */
static uint32_t stamp_key(void) {
    return ((uint32_t)read8(DIAL)<<20) | 0x10000u | (read8(ORIGIN)<<8) | read8(ENTRY_SID);
}
#define WAS_LOG 0x20000u
static uint32_t remember(void) {
    uint32_t key=stamp_key(), old=LOAD(menu_stamp);
    if ((old&~WAS_LOG)!=key) {
        if (read8(ENTRY_SID)==10u && plain_source() && LOAD(armed)) key|=WAS_LOG;
        SAVE(menu_stamp,key);
        return key;
    }
    return old;
}
static int return_page(void) {
    return parent_list() || (read32(ACTIVITY)==1u && read16(PAGE)==0x1001u);
}
static void resume_selection(void) {
    uint32_t j=LOAD(resume_wait);
    if (!j) return;
    if (!own_calls() || read8(RECORDING) || !supported_dial() ||
        read8(DIAL)!=LOAD(resume_dial) || read8(PREF)!=10u || !return_page() || !read8(CANCELLED) ||
        read32(TIMER)-LOAD(resume_time)>1600u) {
        SAVE(resume_wait,0u);
    } else if (plain_source() && read8(PUBLISH)==10u && !read8(PENDING) &&
               __atomic_exchange_n(&resume_wait,0u,__ATOMIC_ACQ_REL)) {
        if (!LOAD(armed)) request();
    }
}

typedef void (*NativeStep)(void);
/* The native event dispatcher has already accepted this movement. Only
 * the extra, adjacent detent stays on 10. All other changes still run the
 * camera's setter. Its return path performs the normal screen refresh. */
static void menu_step(uint32_t left, NativeStep next) {
    __atomic_add_fetch(&in_flight,1u,__ATOMIC_ACQ_REL);
    int ok=LOAD(menu_gate) && menu_top();
    uint32_t sid=read8(SELECTION);
    if (ok && sid==10u && !!LOAD(armed)==left) {
        SAVE(joining,0u);
        if (left) disarm();
        else request();
    } else {
        next();
        if (ok && details() && !read16(QSLOT)) {
            if (!plain_source()) {
                if (LOAD(armed)) disarm();
            } else if (left && sid!=10u && read8(PREF)==10u && !LOAD(armed)) {
                SAVE(joining,0u);
                request();
            }
        }
    }
    __atomic_sub_fetch(&in_flight,1u,__ATOMIC_RELEASE);
}
static void menu_prev(void) { menu_step(1u,(NativeStep)LOAD(next_prev)); }
static void menu_follow(void) { menu_step(0u,(NativeStep)LOAD(next_follow)); }

static uint32_t menu_call(uint32_t key) {
    __atomic_add_fetch(&in_flight,1u,__ATOMIC_ACQ_REL);
    StockKey next=(StockKey)LOAD(next_detail);
    uint32_t rv;
    if (__atomic_exchange_n(&menu_busy,1u,__ATOMIC_ACQ_REL)) {
        uint32_t old=__atomic_exchange_n(&menu_gate,0u,__ATOMIC_ACQ_REL);
        rv=next(key);
        SAVE(menu_gate,old);
    } else {
        int can=details() && own_calls() && read8(ENTRY_SID)<40u;
        uint32_t stamp=can ? remember() : 0u;
        SAVE(menu_gate,can && !read16(QSLOT));
        rv=next(key);
        SAVE(menu_gate,0u);
        if (can && own_calls() && read32(ACTIVITY)!=41u) {
            SAVE(menu_stamp,0u);
            if (read8(CANCELLED)==1u && stamp_key()==(stamp&~WAS_LOG) &&
                read8(PREF)==(stamp&255u) && read32(ACTIVITY)==1u+read8(ORIGIN) &&
                !read8(RECORDING) && supported_dial()) {
                SAVE(joining,0u);
                if (!(stamp&WAS_LOG)) {
                    if (LOAD(armed)) disarm();
                } else if (!LOAD(armed)) {
                    SAVE(resume_dial,read8(DIAL));
                    SAVE(resume_time,read32(TIMER));
                    SAVE(resume_wait,1u);
                }
            }
        }
        SAVE(menu_busy,0u);
    }
    __atomic_sub_fetch(&in_flight,1u,__ATOMIC_RELEASE);
    return rv;
}

static void menu_tick(void) {
    if (LOAD(menu_busy)) return;
    if (read32(ACTIVITY)!=41u) SAVE(menu_stamp,0u);
    if (LOAD(resume_wait)) resume_selection();
    /* A same-number switch can finish after the native repaint. At most
     * one extra paint per transition, only from the SDK's UI thread. */
    uint32_t want=0u;
    if ((details() || parent_list()) && !read8(RECORDING) && face_allowed())
        want=read16(PAGE);
    uint32_t old=LOAD(last_face);
    if (old!=want) {
        SAVE(last_face,want);
        if ((want || (old && old==read16(PAGE))) && !ui->is_open() && !read8(RECORDING))
            ui->fw_commit_ui();
    }
}

/* Match only the original centred 1003 title on the native 720x480
 * canvas. The caller still owns its cleanup. Use PB1's synchronous UTF-16
 * width and text functions, same size, baseline, ink and clipping. */
typedef uint32_t (*TitleFn)(uint32_t,uint32_t,uint32_t,uint32_t,
                           uint32_t,uint32_t,uint32_t);
typedef uint32_t (*SizeFn)(const uint16_t *,uint32_t);
static const uint16_t caption[]={'A','R','R','I',' ','L','o','g','C','3',0};

static uint32_t title_call(uint32_t x,uint32_t y,uint32_t id,uint32_t font,
                           uint32_t ink,uint32_t mode,uint32_t flag) {
    __atomic_add_fetch(&in_flight,1u,__ATOMIC_ACQ_REL);
    TitleFn next=(TitleFn)LOAD(next_title);
    if (id==0xcbbu && font==4u && ink==0xecu && !mode && !flag &&
        x>=210u && x<360u && y<40u && details() && face_allowed()) {
        uint32_t w=((SizeFn)(uintptr_t)UTF_WIDTH)(caption,font);
        if (w>0u && w<536u) {
            x=(720u-w)/2u;
            next=(TitleFn)(uintptr_t)UTF_WRITE;
            id=0u;
            mode=(uint32_t)(uintptr_t)caption;
            SAVE(last_title,(w<<16)|(x&0xffffu));
            __atomic_add_fetch(&title_hits,1u,__ATOMIC_RELAXED);
        }
    }
    uint32_t r=next(x,y,id,font,ink,mode,flag);
    __atomic_sub_fetch(&in_flight,1u,__ATOMIC_RELEASE);
    return r;
}

/* Hand drawn, two-line counterpart of the Q badge. 52x24 local design
 * grid, fitted to the ink area of the small 37x15 icon. One definition
 * emits both commands and coordinates. Each part closes complete contours
 * and stays below the firmware's 194-coordinate transform workspace. */
#define RAYS(M,L,B,Z) \
    M(9,0.6) L(12,0.6) L(12,6) L(9,6) Z() \
    M(1.9,4.7) L(4.1,2.5) L(8,6.4) L(5.8,8.6) Z() \
    M(13,6.4) L(16.9,2.5) L(19.1,4.7) L(15.2,8.6) Z() \
    M(0.3,10) L(6,10) L(6,13) L(0.3,13) Z() \
    M(1.9,18.3) L(5.8,14.4) L(8,16.6) L(4.1,20.5) Z()
#define STEM(M,L,B,Z,X) \
    M(X,10) L(X,1) L(X+3.6,1) B(X+7,1,X+7,3.9) \
    B(X+7,6,X+5,6.6) L(X+7.4,10) L(X+5.1,10) L(X+3,6.9) L(X+1.9,6.9) L(X+1.9,10) Z() \
    M(X+1.9,5.3) L(X+3.5,5.3) B(X+5,5.3,X+5,4) B(X+5,2.7,X+3.5,2.7) L(X+1.9,2.7) Z()
#define UPPER(M,L,B,Z) \
    M(21,10) L(24.4,1) L(26.7,1) L(30,10) L(27.9,10) L(27.2,8.1) L(23.7,8.1) L(23,10) Z() \
    M(24.2,6.5) L(26.7,6.5) L(25.5,3) Z() \
    STEM(M,L,B,Z,31) STEM(M,L,B,Z,39.5) \
    M(48.3,1) L(50.3,1) L(50.3,10) L(48.3,10) Z()
#define LOWER(M,L,B,Z) \
    M(11,12) L(13,12) L(13,19.5) L(17.5,19.5) L(17.5,21.2) L(11,21.2) Z() \
    M(21.6,14.1) B(25.2,14.1,25.2,17.7) B(25.2,21.4,21.6,21.4) \
    B(18,21.4,18,17.7) B(18,14.1,21.6,14.1) Z() \
    M(21.6,15.7) B(19.9,15.7,19.9,17.7) B(19.9,19.8,21.6,19.8) \
    B(23.3,19.8,23.3,17.7) B(23.3,15.7,21.6,15.7) Z() \
    M(31.3,14.3) L(33.1,14.3) L(33.1,20.3) B(33.1,25.1,26.6,23) L(27.2,21.6) \
    B(31.5,23,31.2,20) B(26,22.6,26,17.5) B(26,12.5,31.3,14.9) Z() \
    M(29.6,15.7) B(27.9,15.7,27.9,17.5) B(27.9,19.3,29.6,19.3) \
    B(31.3,19.3,31.3,17.5) B(31.3,15.7,29.6,15.7) Z()
#define SUFFIX(M,L,B,Z) \
    M(42.8,13.4) L(41.5,14.7) B(37.1,11.6,36.8,16.7) B(37,21.4,41.6,18.6) \
    L(42.9,19.9) B(35.3,24.6,34.7,16.6) B(35,8.6,42.8,13.4) Z() \
    M(44.1,12.3) B(51,10.4,51,14.6) B(51,16.1,49.4,16.5) B(51.2,17,51.2,18.7) \
    B(51.2,22.6,43.9,21) L(44.4,19.3) B(49.2,20.5,49.2,18.5) \
    B(49.2,17.2,45.8,17.4) L(45.8,15.8) B(49,16,49,14.7) \
    B(49,12.9,44.6,14) Z()
#define TOP(M,L,B,Z) RAYS(M,L,B,Z) UPPER(M,L,B,Z)
#define MC(x,y) 2,
#define LC(x,y) 4,
#define BC(a,b,c,d) 10,
#define ZC() 0,
#define PT(x,y) (float)((x)*0.609375),(float)((y)*0.59375),
#define BZ(a,b,c,d) PT(a,b) PT(c,d)
#define ENDPT()
#define PART(name,shape) \
    static const uint8_t name##_ops[]={shape(MC,LC,BC,ZC)}; \
    static const float name##_xy[]={shape(PT,PT,BZ,ENDPT)}; \
    _Static_assert(COUNT(name##_xy)<=194u,"bounded path")
PART(rays,TOP);
PART(lower,LOWER);
PART(suffix,SUFFIX);
typedef struct { uint32_t n; const uint8_t *cmd; const float *xy; } MarkPath;
typedef struct { uint32_t color; const MarkPath *path; } MarkLayer;
#define MARK(a) {COUNT(a##_ops),a##_ops,a##_xy}
static const MarkPath artwork[]={MARK(rays),MARK(lower),MARK(suffix)};
typedef struct {
    uint16_t format,width,height,flags;
    uint32_t count;
    const MarkLayer *const *layer;
} Glyph;
#ifndef S5_HOST_TEST
_Static_assert(sizeof(Glyph)==16u && sizeof(MarkLayer)==8u && sizeof(MarkPath)==12u,"PB1");
#endif
static const MarkLayer layers[]={{7u,&artwork[0]},{7u,&artwork[1]},{7u,&artwork[2]}};
static const MarkLayer *const planes[]={layers,layers+1,layers+2};
static const Glyph logo={11u,37u,15u,0u,COUNT(planes),planes};
typedef void (*GlyphFn)(const uint32_t *,const Glyph *,int32_t,int32_t);
typedef void (*Immediate)(const uint32_t *,const Glyph *,int32_t,int32_t,uint32_t,uint32_t);

/* The editor requests an inclusive 74 x 30 clip, unlike the parent list.
 * A fully visible glyph needs no change to the camera's scissor state. */
static int visible_mark(const uint32_t *ctx,int32_t x,int32_t y) {
    if ((ctx[0]&0x8fu)>1u || ctx[6] || ctx[14] || ctx[24]) return 0;
    if (!(ctx[0]&1u)) return 1;
    return (int16_t)ctx[1]<=x && (int16_t)(ctx[1]>>16)<=y &&
           (int16_t)ctx[2]>=x+73 && (int16_t)(ctx[2]>>16)>=y+29;
}

/* An already cached stock image never calls the layer painter. Intercept
 * one stage earlier and draw the new symbol using a local 100-byte context.
 * Only the regular, unrotated, fully visible 2x icon call is supported. Native
 * pixels, entries and cache keys are not replaced. The exact fit rectangle
 * selects temporary path transformation with zero coordinate displacement.
 * Neither cache sees a plugin pointer, even across repeated hot loads. */
static void mark_call(const uint32_t *ctx,const Glyph *glyph,int32_t x,int32_t y) {
    __atomic_add_fetch(&in_flight,1u,__ATOMIC_ACQ_REL);
    GlyphFn next=(GlyphFn)LOAD(next_mark);
    if ((uintptr_t)glyph==0x0873ecf4u && (uintptr_t)ctx==0x0b3b5ee8u &&
        x>=530 && x<=646 && y>=0 && y<=450 &&
        visible_mark(ctx,x,y) &&
        (details() || parent_list()) && face_allowed() &&
        glyph->format==11u && glyph->width==37u && glyph->height==15u &&
        glyph->flags==0u && glyph->count==1u && (uintptr_t)glyph->layer==0x0873f2f8u &&
        (uintptr_t)glyph->layer[0]==0x0873f2f0u && glyph->layer[0]->color==7u) {
        uint32_t local[25];
        for (uint32_t k=0;k<COUNT(local);k++) local[k]=ctx[k];
        local[0]=(local[0]&~1u)|0x80u;
        local[8]=0u;
        local[9]=(29u<<16)|73u;
        local[24]=0u;
        ((Immediate)(uintptr_t)GLYPH_FN)(local,&logo,x,y,0x40000000u,0x40000000u);
        SAVE(last_badge,read16(PAGE));
        __atomic_add_fetch(&mark_hits,1u,__ATOMIC_RELAXED);
    } else next(ctx,glyph,x,y);
    __atomic_sub_fetch(&in_flight,1u,__ATOMIC_RELEASE);
}

/* A detent is the selection. No secondary page, key remapping, or
 * apply/cancel step. A reverse landing on 10 may precede publication. */
static int entering(void) {
    return LOAD(joining) && LOAD(joining_dial)==read8(DIAL) && read32(TIMER)-LOAD(join_start)<1800u &&
           !read8(RECORDING) && supported_dial() && read16(CURSOR)==10u;
}
static int chosen(void) {
    return (LOAD(armed) && plain_source()) || entering();
}
static void join(void) {
    SAVE(joining_dial,read8(DIAL));
    SAVE(join_start,read32(TIMER));
    SAVE(joining,1u);
}
static void engage(void) {
    if (entering() && plain_source() && !LOAD(armed) && own_calls() &&
        !read8(RECORDING) && __atomic_exchange_n(&joining,0u,__ATOMIC_ACQ_REL))
        request();
}

/* One visual detent uses the same native style ID on both sides. Only
 * that edge lacks a stock scroll. Measured 70C5: highlighter changes first,
 * movement at +50/+100/+150/+200/+250 ms by 20,20,20,20,12 units.
 * Pack start time, origin and direction together so the renderer can
 * never pair one key's start coordinate with another key's clock. */
#define PAN_TIME    0x007fffffu
#define PAN_FORWARD 0x40000000u
#define PAN_VALID   0x80000000u
static uint32_t pan, pan_due;

static uint32_t shift_at(uint32_t m, uint32_t age) {
    uint32_t origin=(m>>23)&127u;
    uint32_t step=(age<250u ? age/50u : 5u)*20u;
    if (m&PAN_FORWARD) return origin+step<92u ? origin+step : 92u;
    return origin>step ? origin-step : 0u;
}

static void start_pan(uint32_t right) {
    uint32_t pos=LOAD(position);
    int32_t x=(int16_t)pos;
    if (!(pos&PAN_VALID) || x<333 || x>425 || read8(MOVING) ||
        read8(PB+0x3cc5u) || read16(PB+0x3ae4u)!=10u) {
        SAVE(pan,0u);
        return;
    }
    uint32_t origin=(uint32_t)(425-x);
    if (origin==(right?92u:0u)) { SAVE(pan,0u); return; }
    SAVE(pan_due,0u);
    SAVE(pan,PAN_VALID | (right?PAN_FORWARD:0u) | (origin<<23) |
             (read32(TIMER)&PAN_TIME));
}

static uint32_t pan_shift(uint32_t logc) {
    uint32_t m=LOAD(pan);
    if (!m || !!(m&PAN_FORWARD)!=logc || read8(PB+0x3cc5u))
        return logc?92u:0u;
    return shift_at(m,(read32(TIMER)-m)&PAN_TIME);
}

/* Run only from the SDK scheduler on uiTSK. Five bounded UI refreshes.
 * The renderer never requests a redraw, writes an OEM time/scroll field,
 * or runs the firmware setter. A new detent starts at the last drawn
 * position. No catch-up loop or extra movement if native motion has begun. */
static void pan_tick(uint32_t now, int focus) {
    uint32_t m=LOAD(pan);
    if (!m) return;
    uint32_t age=(now-m)&PAN_TIME, goal=(m&PAN_FORWARD)?92u:0u;
    uint32_t pos=LOAD(position);
    if (!focus || !LOAD(surface_ok) || !(pos&PAN_VALID) ||
        read16(CURSOR)!=10u || read8(MOVING) || !plain_source() ||
        !!(m&PAN_FORWARD)!=(uint32_t)chosen() || ui->is_open() || age>380u) {
        __atomic_compare_exchange_n(&pan,&m,0u,0,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE);
        return;
    }
    uint32_t want=shift_at(m,age);
    int32_t seen=425-(int32_t)(int16_t)pos;
    if (seen==(int32_t)goal) {
        __atomic_compare_exchange_n(&pan,&m,0u,0,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE);
    } else if (age>=50u && seen!=(int32_t)want && age/50u>LOAD(pan_due) &&
               LOAD(pan)==m && !read8(RECORDING)) {
        SAVE(pan_due,age/50u);
        ui->fw_commit_ui();
    }
}

static uint32_t turn_call(uint32_t back) {
    __atomic_add_fetch(&in_flight, 1u, __ATOMIC_ACQ_REL);
    StockKey next = (StockKey)LOAD(next_turn);
    uint32_t result = 0u;
    int scope = back <= 1u && own_calls() && !read8(RECORDING) && focused() &&
                LOAD(hud_on) && LOAD(surface_ok) && LOAD(position);
    uint32_t before = scope ? read16(CURSOR) : 0xffffu;
    if (scope && before==10u) {
        int logc=chosen();
        if (back && logc) {
            start_pan(0u);
            SAVE(joining,0u);
            disarm();
            goto done;
        }
        if (!back && !logc) {
            start_pan(1u);
            join();
            if (settled() && hash_bytes(SHADOW,120u)==TAG_STOCK) engage();
            goto done;
        }
    }
    SAVE(pan,0u);
    result = next(back);
    if (!read8(RECORDING) && focused()) {
        uint32_t after = read16(CURSOR);
        if (after!=10u) {
            SAVE(joining,0u);
            if (LOAD(armed)) disarm();
        } else if (scope && back && before != 10u) {
            join();
            if (settled() && hash_bytes(SHADOW,120u)==TAG_STOCK) engage();
        }
    }
done:
    __atomic_sub_fetch(&in_flight, 1u, __ATOMIC_RELEASE);
    return result;
}

/* Synchronous stock consumer. No blocking, cache operations or UI services
 * here. The 0x898 return is a fixed OEM constant, not hardware completion.
 * A current-generation packed driver shadow is a control receipt only. */
static uint32_t gamma_call(const Packet *p) {
    __atomic_add_fetch(&in_flight, 1u, __ATOMIC_ACQ_REL);
    Consumer next = (Consumer)OEM_PTR(LOAD(next_slot));
    uint32_t depth=__atomic_add_fetch(&consuming,1u,__ATOMIC_ACQ_REL);
    int stock=preview_source() && matches_stock(p);
    if (stock) {
        __atomic_add_fetch(&packets,1u,__ATOMIC_RELAXED);
        if (LOAD(joining) && (focused() || live_page())) engage();
    }
    uint32_t token=LOAD(armed);
    if (token && (depth!=1u || !plain_source() || !own_calls() || late(token) ||
                  (!stock && LOAD(first_ok)==token))) {
        retire(token);
        token=0u;
    }
    int confirmed=token && LOAD(receipt)==token;
    int replace=token && stock && token==LOAD(armed) && preview_source() &&
                (!read8(RECORDING) || confirmed);
    uint32_t value=next(replace ? &curve : p);
    if (token && token==LOAD(armed)) {
        int ok=replace && value==0x898u && preview_source() && own_calls() &&
               (!read8(RECORDING) || confirmed) && hash_bytes(SHADOW,120u)==TAG_EI800;
        if (ok && token==LOAD(armed)) {
            SAVE(first_ok,token);
            SAVE(receipt,token);
            if (token!=LOAD(armed))
                (void)__atomic_compare_exchange_n(&receipt,&token,0u,0,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE);
        } else if (confirmed || read8(RECORDING)) {
            retire(token);
        }
    }
    if (!LOAD(armed) && LOAD(restoring) &&
        (!plain_source() || hash_bytes(SHADOW,120u)==TAG_STOCK)) SAVE(restoring,0u);
    __atomic_sub_fetch(&consuming,1u,__ATOMIC_RELEASE);
    __atomic_sub_fetch(&in_flight, 1u, __ATOMIC_RELEASE);
    return value;
}

/* Separate photo path. These 28 increments were fitted on the shorter
 * stock grid, accounting for both 11- and 9-bit accumulation roundings.
 * A preview receipt alone says nothing about the still image. */
static const uint16_t still_dy[28]={
    0,0,0,0,59,321,319,213,243,157,206,140,191,130,
    101,84,127,101,83,127,100,149,109,89,73,122,170,119
};
typedef uint32_t (*StillFn)(uint32_t,uint32_t,uint32_t);
static uint32_t photo_check(uint32_t ctx,uint32_t obj,uint32_t marker,uint32_t d,uint32_t *modes) {
    /* Require the normal C path and live caller frame before touching
     * any part of the object. The stock caller forms r1 = sp + 8. */
    /* 067988f4..06798918 allocates (7 + 16) * 16 bytes per entry,
     * advancing modulo 19. This queue index is independent of both the
     * metadata handle and the 34-entry settings bank. Never accept a gap. */
    if (ctx<PHOTO_CTL || ctx-PHOTO_CTL>=PHOTO_COUNT*PHOTO_STRIDE ||
        (ctx-PHOTO_CTL)%PHOTO_STRIDE) return 1u;
    if (obj<=marker || obj-marker>256u || (obj&7u) || obj>0xffffffffu-0x200u) return 9u;
    if (read32(ctx)>=254u || read32(ctx+0xacu)) return 10u;
    uint32_t p=read32(ctx+8u);
    if (p<PHOTO_POOL || p-PHOTO_POOL>=34u*PHOTO_STEP ||
        (p-PHOTO_POOL)%PHOTO_STEP || read8(p+0x5au)!=10u) return 2u;
    /* 12 01 00 00 = manual photo. 12 01 01 00 is movie, not accepted.
     * The first word in the local tone object has a different layout. */
    uint32_t setting=read32(p), object=read32(obj);
    *modes=MODES_CHECKED | (setting!=(0x100u|d) ? BAD_SETTING : 0u) |
           (object!=d ? BAD_OBJECT : 0u);
    if (!still_dial(d) || *modes!=MODES_CHECKED) return 3u;
    uint32_t level=read32(obj+4u)-65u;
    if (level>=4u) return 4u;
    uint32_t ref=PHOTO_TABLE+PHOTO_SIZE*level;
    if (read32(obj+8u)!=ref || read32(obj+0xb4u)!=ref ||
        hash_bytes(PHOTO_TABLE,4u*PHOTO_SIZE)!=0x1f401060u) return 5u;
    for (uint32_t i=0;i<PHOTO_SIZE;i+=4u) {
        uint32_t raw=read32(ref+i);
        if (read32(obj+24u+i)!=raw || read32(obj+196u+i)!=raw) return 6u;
    }
    return ref;
}
static void photo_pair(uint32_t obj,const volatile uint16_t *src) {
    volatile uint16_t *a=(volatile uint16_t *)OEM_PTR(obj+24u+60u);
    volatile uint16_t *b=(volatile uint16_t *)OEM_PTR(obj+196u+60u);
    for (uint32_t i=0;i<COUNT(still_dy);i++) {
        uint16_t x=src[i];
        a[i]=x;
        b[i]=x;
    }
}
/* One bounded snapshot. A later task always supersedes an older result.
 * Never wait in the firmware callback or attribute a late result to a new
 * selection. The return value is diagnostic only; no write/encode verdict. */
static void photo_report(uint32_t task,uint32_t t,uint32_t d,uint32_t modes,
                         uint32_t result,uint32_t downstream) {
    uint32_t seq=LOAD(photo_seq);
    if ((seq&1u) || !__atomic_compare_exchange_n(&photo_seq,&seq,seq+1u,0,
                                                 __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) return;
    if (task==LOAD(photo_seen)) {
        SAVE(photo_token,t);
        SAVE(photo_task,task);
        SAVE(photo_dial,d);
        SAVE(photo_modes,modes);
        SAVE(photo_result,result);
        SAVE(photo_downstream,downstream);
    }
    SAVE(photo_seq,seq+2u);
}

static int photo_status(uint32_t *result,uint32_t *modes) {
    uint32_t seq=LOAD(photo_seq), t=LOAD(armed), task=LOAD(photo_seen);
    if ((seq&1u) || !t || LOAD(photo_token)!=t || LOAD(photo_task)!=task ||
        LOAD(photo_dial)!=read8(DIAL)) return 0;
    *result=LOAD(photo_result);
    *modes=LOAD(photo_modes);
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    return seq==LOAD(photo_seq) && t==LOAD(armed) && task==LOAD(photo_seen);
}

static int photo_ready(uint32_t t,uint32_t d) {
    return t && still_dial(d) && d==LOAD(owner_dial) && d==read8(DIAL) &&
           !read8(RECORDING) && !LOAD(consuming) && current_receipt(t) && !LOAD(consuming);
}

/* Earliest verified boundary here is the stock tone task, not the shutter.
 * Snapshot once at entry; recheck that same generation before either write. */
static uint32_t still_call(uint32_t ctx,uint32_t obj,uint32_t out) {
    volatile uint32_t marker=0;
    __atomic_add_fetch(&in_flight,1u,__ATOMIC_ACQ_REL);
    StillFn next=(StillFn)OEM_PTR(LOAD(next_photo));
    uint32_t t=LOAD(armed),d=read8(DIAL),r=0u,modes=0u,task=0u;
    if (still_dial(d)) {
        task=__atomic_add_fetch(&photo_seen,1u,__ATOMIC_ACQ_REL);
        if (t && d==LOAD(owner_dial)) {
            r=7u;
            if (photo_ready(t,d)) {
                r=photo_check(ctx,obj,frame_address(&marker),d,&modes);
                if (!photo_ready(t,d)) r=8u;
            }
        }
    }
    /* Never mutate the persistent style or either source pointer. */
    if (r>=PHOTO_TABLE) photo_pair(obj,still_dy);
    uint32_t value=next(ctx,obj,out);
    if (r>=PHOTO_TABLE) {
        photo_pair(obj,(const volatile uint16_t *)OEM_PTR(r+60u));
        __atomic_add_fetch(&photo_done,1u,__ATOMIC_RELAXED); /* swaps only */
    } else if (r) {
        __atomic_add_fetch(&photo_miss,1u,__ATOMIC_RELAXED);
    }
    if (r) photo_report(task,t,d,modes,r>=PHOTO_TABLE ? 0u : r,value);
    __atomic_sub_fetch(&in_flight,1u,__ATOMIC_RELEASE);
    return value;
}

static int32_t get_enabled(void *ctx) {
    (void)ctx;
    return LOAD(armed) != 0u;
}
static void toast(const char *key) {
    if (ui->toast) ui->toast(S5_UI_TR(ui, key), 2200u);
}

/* The original tab remains available as a fallback. */
static void set_enabled(void *ctx, int32_t value) {
    (void)ctx;
    if ((uint32_t)value > 1u || value == get_enabled(0)) return;
    if (read8(RECORDING)) { toast(GAMMA_PREFIX ".record"); return; }
    SAVE(joining, 0u);
    if (!value) {
        disarm();
    } else {
        if (!own_calls()) { toast(GAMMA_PREFIX ".fail"); return; }
        if (!preview_source()) { toast(GAMMA_PREFIX ".need"); return; }
        if (hash_bytes(SHADOW, 120u) != TAG_STOCK) { toast(GAMMA_PREFIX ".wait"); return; }
        if (!read8(RECORDING)) request();
    }
    toast(GAMMA_PREFIX ".next");
}

static void copy_label(char *buf, uint32_t cap, const char *s) {
    if (!buf || !cap) return;
    uint32_t i = 0u;
    while (s[i] && i + 1u < cap) { buf[i] = s[i]; ++i; }
    while (i && ((uint8_t)s[i]&0xc0u)==0x80u) --i; /* no partial UTF-8 */
    buf[i] = 0;
}

/* Report the actual packed driver shadow, including the delay between
 * changing the switch and the next stock publication. This is not a pixel test. */
static void fingerprint(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    if (!own_calls()) { copy_label(buf,cap,S5_UI_TR(ui,"lc3v.offline")); return; }
    const char *s = "--";
    if (preview_source()) {
        uint32_t h = hash_bytes(SHADOW, 120u);
        if (h == TAG_STOCK) s = "V-Log";
        else if (h == TAG_EI800 && acknowledged()) {
            if (!still_dial(read8(DIAL))) s="LogC3 EI 800";
            else {
                uint32_t why, modes;
                if (!photo_status(&why,&modes)) s="EI800 LV";
                else if (why==3u) {
                    uint32_t bad=modes & (BAD_SETTING|BAD_OBJECT);
                    s=S5_UI_TR(ui,bad==BAD_SETTING ? "lc3v.gset" :
                               bad==BAD_OBJECT ? "lc3v.gobj" : "lc3v.gboth");
                } else s=why ? "EI800 LV / G28 ?" : S5_UI_TR(ui,"lc3v.gswap");
            }
        }
    }
    copy_label(buf, cap, s);
}

static void gamut(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    uint32_t tag = preview_source() ? hash_bytes(SHADOW, 120u) : 0u;
    copy_label(buf, cap, (tag == TAG_STOCK || tag == TAG_EI800) ?
               (still_dial(read8(DIAL)) ? "S5 (V-Log)" : "V-Gamut") : "--");
}

/* A passive, local 960x640 overlay. It does not change PB1 records,
 * assignments, the native style list, icons on disk or saved MY settings. */
static int text_at(int32_t x, int32_t y, int32_t cap, uint8_t size, uint8_t ink, const char *s) {
    int32_t w = ui->gfx_measure_text(size, s);
    if (w < 1 || w > cap) return 0;
    ui->gfx_draw_text(x - w/2, y, size, ink, s);
    return 1;
}
static void box(int32_t x, int32_t y, int32_t w, int32_t h, uint32_t rgba) {
    ui->gfx_fill_rrect(x, y, w, h, 0, rgba);
}

/* The rays keep the existing silhouette. The viewfinder alone gets the
 * expanded dark pass, followed by the unmodified white pass. */
static void ray(int32_t x, int32_t y, int32_t w, int32_t h, int32_t pad, uint32_t ink) {
    ui->gfx_fill_rrect(x-pad, y-pad, w+2*pad, h+2*pad, pad, ink);
}
static void rays(int32_t x, int32_t y, int32_t pad, uint32_t ink) {
    ray(x+15, y, 6, 10, pad, ink);
    ray(x, y+15, 10, 6, pad, ink);
    for (int32_t i=0; i<=4; i+=2) {
        ray(x+4+i, y+4+i, 5, 5, pad, ink);
        ray(x+27-i, y+4+i, 5, 5, pad, ink);
        ray(x+4+i, y+27-i, 5, 5, pad, ink);
    }
}

/* DC-S5 2.90 PB1: the create descriptor controls the glyph geometry.
 * Draw reads byte 8 for a round black stroke, byte 1 for the FULL line
 * width (11% of that byte), then fills the same path. The stroke left
 * outside a white glyph is 2.64 px on the 960 x 640 display.
 * All entry points below are checked against the SDK registry in L2. */
#define lc_text_create_path ((uint32_t (*)(const uint8_t *desc, const char *utf8))(uintptr_t)0x072a09b7u)
#define lc_text_draw_path ((int32_t (*)(const uint8_t *desc, uint32_t path, uint32_t rgba))(uintptr_t)0x072a09f1u)
#define lc_text_release_path ((void (*)(uint32_t path))(uintptr_t)0x072a09bfu)
#define lc_vg_get_matrix ((void (*)(uint32_t *m))(uintptr_t)0x065d931fu)
#define lc_vg_get_paint ((uint32_t (*)(uint32_t mode))(uintptr_t)0x065d9e05u)
#define lc_vg_getf ((uint32_t (*)(uint32_t param))(uintptr_t)0x065d9433u)
#define lc_vg_geti ((int32_t (*)(uint32_t param))(uintptr_t)0x065d9451u)
#define lc_vg_load_identity ((void (*)(void))(uintptr_t)0x065d92f3u)
#define lc_vg_load_matrix ((void (*)(const uint32_t *m))(uintptr_t)0x065d9307u)
#define lc_vg_scale ((void (*)(uint32_t sx_f32, uint32_t sy_f32))(uintptr_t)0x065d936bu)
#define lc_vg_set_paint ((void (*)(uint32_t paint, uint32_t modes))(uintptr_t)0x065d9de9u)
#define lc_vg_setf ((void (*)(uint32_t param, uint32_t val_f32))(uintptr_t)0x065d93bbu)
#define lc_vg_seti ((void (*)(uint32_t param, int32_t val))(uintptr_t)0x065d93d7u)
#define lc_vg_translate ((void (*)(uint32_t sx_f32, uint32_t sy_f32))(uintptr_t)0x065d934fu)

static uint32_t positive_f32(uint32_t x) {
    /* Only positive integer screen coordinates, well inside 24 bits. */
    if (!x) return 0u;
    uint32_t n=31u-(uint32_t)__builtin_clz(x);
    return ((127u+n)<<23) | ((x<<(23u-n))&0x7fffffu);
}
static int live_letters(int32_t height, int32_t a, int32_t b) {
    if (!read32(0x0b14bf4cu) || read16(0x072a09b6u)!=0x2200u ||
        read16(0x072a09beu)!=0xb570u || read32(0x072a09f0u)!=0x47f0e92du ||
        read16(0x072a0a42u)!=0x7a30u || read16(0x072a0a44u)!=0xb3e8u ||
        read32(0x072a0aa0u)!=0x46502101u || read32(0x072a0aa8u)!=0x46502102u ||
        read32(0x072a0b34u)!=0x42c80000u) return 0;
    static const uint8_t font[12] __attribute__((aligned(4)))={24u,24u};
    static const uint8_t draw[12] __attribute__((aligned(4)))={24u,48u,[8]=1u};
    enum { MATRIX=0x1100, PATH=0x1400, BLEND=0x1104, RULE=0x1101,
           WIDTH=0x1110, JOIN=0x1112, STROKE=1, FILL=2 };
    const int32_t mode=lc_vg_geti(MATRIX), blend=lc_vg_geti(BLEND);
    const int32_t rule=lc_vg_geti(RULE), join=lc_vg_geti(JOIN);
    const uint32_t width=lc_vg_getf(WIDTH);
    const uint32_t fill=lc_vg_get_paint(FILL), stroke=lc_vg_get_paint(STROKE);
    uint32_t matrix[9];
    if (!fill || !stroke) return 0;
    lc_vg_seti(MATRIX,PATH);
    lc_vg_get_matrix(matrix);
    int good=1;
    for (int line=0; line<2; ++line) {
        uint32_t path=lc_text_create_path(font,line ? "LogC3" : "ARRI");
        if (!path) { good=0; break; }
        lc_vg_load_identity();
        lc_vg_translate(positive_f32(246u-(uint32_t)(line ? b : a)),
                        positive_f32((uint32_t)height-(line ? 30u : 6u)));
        lc_vg_scale(0x3f800000u,0xbf800000u);
        good=lc_text_draw_path(draw,path,0xfafafaffu)==0;
        lc_text_release_path(path);
        /* The stock routine uses transient paints. Never leak its handles
         * into another HUD, including on the error path. */
        lc_vg_set_paint(fill,FILL);
        lc_vg_set_paint(stroke,STROKE);
        if (!good) break;
    }
    lc_vg_setf(WIDTH,width);
    lc_vg_seti(JOIN,join);
    lc_vg_seti(RULE,rule);
    lc_vg_seti(BLEND,blend);
    lc_vg_load_matrix(matrix);
    lc_vg_seti(MATRIX,mode);
    return good;
}


static int badge(int32_t cx, int32_t top, uint8_t ink) {
    /* S-series layout. Five short rays at left, two lines of camera
     * font at right. Small integer shapes only, no donor bitmap/cache. */
    int32_t a = ui->gfx_measure_text(1u, "ARRI");
    int32_t b = ui->gfx_measure_text(1u, "LogC3");
    if (a < 1 || b < 1 || a > 104 || b > 104) return 0;
    if (a > 60 || b > 78) {
        ui->gfx_draw_text(cx - a/2, top, 1u, ink, "ARRI");
        ui->gfx_draw_text(cx - b/2, top + 24, 1u, ink, "LogC3");
        return 1;
    }
    uint32_t rgba = ink == S5_UI_COL_AMBER ? 0xffb316ffu :
                    ink == S5_UI_COL_DARK ? 0x101010ffu : 0xffffffffu;
    rays(cx-46,top+3,0,rgba);
    ui->gfx_draw_text(cx + 48 - a, top, 1u, ink, "ARRI");
    ui->gfx_draw_text(cx + 48 - b, top + 24, 1u, ink, "LogC3");
    return 1;
}

static int live_page(void) {
    return read32(ACTIVITY) == 1u && read16(PAGE) == 0x1001u && preview_source();
}

/* When Q initially opens on a different control, identify the assigned
 * photo style tile from both copies. Never assume slot three or write it. */
static void grid_badge(void) {
    if (!quick() || read8(0x08a9322au) || read8(MOVING) || read8(PB + 0x3cc5u) ||
        !same_row() || read32(QSLOT + 10u) != SLOTS ||
        read32(PB + 0x3aecu) != SLOTS || read16(PB + 0x3ae2u) != read16(QSLOT) ||
        read8(PB + 0xacau) != 10u || read8(PB + 0xad4u) != 10u || !acknowledged()) return;
    for (uint32_t r = 0u; r < 12u; ++r) {
        if (r == read16(QSLOT) || !assigned(r,1) ||
            read8(SLOTS + 8u*r + 2u) != 4u || read32(SLOTS + 8u*r + 4u) != ROWS) continue;
        int32_t x = 590 + 120 * (int32_t)(r % 3u), y = 10 + 120 * (int32_t)(r / 3u);
        box(x, y, 116, 116, 0x141414ffu);
        (void)badge(x + 58, y + 34, S5_UI_COL_WHITE);
    }
}

/* 0x0734cbd8 consumes a scrolling box synchronously. The first layout
 * pass has already built the owner's items. Give the real second pass
 * its own box and 52-byte cells, never an edited Q, MY or style table.
 * Neither the copies nor the provider are published in a stock object. */
typedef struct {
    uint16_t x,y,w,h;
    uint32_t type;
    uint8_t hidden, reserved;
    uint16_t tag;
    uint32_t key, draw;
} Head;
typedef struct {
    Head top;
    uint32_t icon;
    uint16_t empty;
    uint8_t scale, reserved;
    uint32_t measure;
    uint16_t mode;
    int16_t dx,dy;
    uint16_t skin, tone, spare;
    uint32_t aux;
} Cell;
typedef struct {
    Head top;
    uint32_t child[51];
    uint8_t count, rows;
    uint16_t stride, height, reserved;
    uint32_t provide, layout;
    int16_t offset;
    uint16_t spare;
} Strip;
_Static_assert(sizeof(Head)==24 && sizeof(Strip)==248 && offsetof(Strip,offset)==244,"strip");
_Static_assert(sizeof(Cell)==52 && offsetof(Cell,dx)==38 && offsetof(Cell,tone)==44,"cell");

typedef void (*Paint)(Strip *);
typedef uint32_t (*Provider)(Cell *,uint32_t,uint32_t);
static struct {
    Strip box;
    Cell cell[29];
    uint32_t is_log, raw_v, source_count;
} frame;

static void copy_bytes(void *dst, const void *src, uint32_t n) {
    uint8_t *d = dst;
    const uint8_t *s = src;
    for (uint32_t i = 0; i < n; i++) d[i] = s[i];
}

/* Input indices include hidden rows. All original cells run the original
 * provider, in their original order. Only the inserted cell has no native
 * artwork. Its reserved position is read back after the layout pass. */
static uint32_t supply(Cell *dst, uint32_t i, uint32_t cap) {
    if (i > 29u || cap != frame.source_count + 1u) return 2u;
    uint32_t v = frame.raw_v;
    uint32_t r = ((Provider)(uintptr_t)ITEM_FN)(dst, i > v ? i-1u : i, frame.source_count);
    if (!r && i == v+1u) dst->top.hidden = 1u;
    if (!r && i == v && frame.is_log && dst->tone == 4u) dst->tone = 0u;
    return r;
}

/* The 720x480 UI coordinate system is scaled by 4/3 on this 960x640
 * rear screen. Refuse a different layout, stale bank or ambiguous V-Log.
 * The stride and clip origin are properties of the native box. */
static int prepare(const Strip *p) {
    if (!focused() || !own_calls() || read8(RECORDING) ||
        !same_row() || read16(PB+0x3ae2u) != read16(QSLOT) ||
        read32(PB+0x3aecu) != SLOTS || !assigned(read16(QSLOT),1) ||
        p->top.tag != 0x101au || p->top.hidden || p->top.draw != (STRIP_FN|1u) ||
        p->provide != ITEM_FN || p->layout != 0x0734cb57u || p->top.x != 53u ||
        p->top.y != 408u || p->top.w != 560u || p->top.h != 60u ||
        p->stride != 92u || p->height != 60u || p->rows != 1u ||
        p->count < 8u || p->count > 28u || p->offset < -2400 || p->offset > 234)
        return 0;
    uint32_t cursor = read16(PB+0x3ae4u), v = 0xffffu, sel = 0xffffu;
    uint32_t count = 0u;
    for (uint32_t i=0;i<28u;i++) {
        uint32_t a=ROWS+8u*i, id=read16(a), state=read8(a+2u);
        if (!state || state>4u || read8(a+3u)!=1u || read32(a+4u)) return 0;
        if (state==1u) continue;
        if (id==10u) {
            if (i!=14u || state!=4u) return 0;
            v=count;
        }
        if (id==cursor) sel=count;
        count++;
    }
    if (read16(ROWS+224u)!=65535u || count!=p->count || v>=count || sel>=count) return 0;
    copy_bytes(&frame.box,p,sizeof(Strip));
    for (uint32_t i=0;i<=count;i++) {
        uint32_t src = i>v ? i-1u : i;
        uint32_t a = QCELL+src*52u;
        if (p->child[src]!=a) return 0;
        const Cell *c=(const Cell *)(uintptr_t)a;
        if (c->top.draw!=DRAW_FN || c->top.w!=82u || c->top.h!=60u ||
            c->measure!=0x0734c695u || c->aux || c->top.hidden || c->skin!=0x70u)
            return 0;
        if (src==v && (c->icon!=0x2f08u || c->top.key!=10u)) return 0;
        copy_bytes(&frame.cell[i],c,sizeof(Cell));
        frame.box.child[i]=(uint32_t)(uintptr_t)&frame.cell[i];
    }
    for (uint32_t i=count+1u;i<COUNT(frame.box.child);i++) frame.box.child[i]=0u;
    frame.raw_v=14u;
    frame.source_count=count;
    frame.is_log=(sel==v && chosen());
    frame.box.provide=(uint32_t)(uintptr_t)supply;
    frame.box.count=(uint8_t)(count+1u);
    if (sel>v) frame.box.offset-=92;
    else if (sel==v) frame.box.offset-=(int16_t)pan_shift(frame.is_log);
    return (int)v+1;
}

static void strip_call(Strip *p) {
    __atomic_add_fetch(&in_flight,1u,__ATOMIC_ACQ_REL);
    Paint next=(Paint)LOAD(next_strip);
    if ((uintptr_t)p!=QSTRIP || !own_calls() ||
        __atomic_exchange_n(&drawing,1u,__ATOMIC_ACQ_REL)) {
        next(p);
    } else {
        int insert=prepare(p);
        if (insert) {
            next(&frame.box);
            const Cell *c=&frame.cell[insert];
            int32_t center=(int32_t)c->top.x+(int32_t)c->top.w/2+c->dx;
            if (c->top.y==408u && c->top.hidden && c->icon==0x2f08u && c->dx==frame.box.offset &&
                center>=-2400 && center<=3000) {
                SAVE(position,0x80000000u|(frame.is_log<<16)|(uint16_t)center);
                __atomic_add_fetch(&frames,1u,__ATOMIC_RELAXED);
            } else SAVE(position,0u);
        } else {
            SAVE(position,0u);
            next(p);
        }
        SAVE(drawing,0u);
    }
    __atomic_sub_fetch(&in_flight,1u,__ATOMIC_RELEASE);
}

/* Only draw the mark reserved in the native row. Nothing in its
 * neighbours' boxes is filled, erased, re-labelled or drawn by us. */
/* The stock V-Log glyph is already in the OSD. Transparent SRC_OVER
 * would leave it visible. Clear only this slot to alpha zero before drawing
 * our white badge. vgClear uses bottom-up coordinates on the full surface,
 * whereas the HUD callback reports only its visible viewport. */
static int clear_live_slot(void) {
    if (!ui->gfx_rect_rgba8 || !ui->fw_egl_query_surface) return 0;
    /* DC-S5 2.90 registry, verified against the SDK in the QEMU test. */
    typedef uint32_t (*CurrentDisplay)(void);
    typedef uint32_t (*CurrentSurface)(uint32_t);
    uint32_t display = ((CurrentDisplay)(uintptr_t)0x064c39ddu)();
    uint32_t surface = ((CurrentSurface)(uintptr_t)0x064c3953u)(0x3059u); /* EGL_DRAW */
    int32_t height = 0;
    if (!display || !surface ||
        !ui->fw_egl_query_surface(display, surface, 0x3056u, &height) ||
        height < 640 || height > 1200) return 0;
    ui->gfx_rect_rgba8(148, height - 3 - 55, 100, 55, 0, 0, 0, 0);
    return height;
}

/* No text service required, even if both FDL allocations failed. */
static void live_c3(int32_t pad,uint32_t ink) {
    rays(152,9,pad,ink);
    ray(192,14,20,5,pad,ink);
    ray(192,19,5,22,pad,ink);
    ray(192,41,20,5,pad,ink);
    ray(219,14,21,5,pad,ink);
    ray(235,19,5,22,pad,ink);
    ray(222,27,13,5,pad,ink);
    ray(219,41,21,5,pad,ink);
}

static void live_wait(void) {
    for (int32_t x=180; x<=216; x+=18) {
        ray(x-4,26,8,8,2,0x010101ffu);
        ray(x-4,26,8,8,0,0xffb316ffu);
    }
}

static void render(void *ctx, int32_t w, int32_t h) {
    (void)ctx;
    if (w!=960 || h!=640 || !LOAD(hud_on) || !own_calls()) {
        SAVE(surface_ok,0u);
        return;
    }
    if (live_page()) {
        if (acknowledged()) {
            int32_t height=clear_live_slot();
            if (!height) return;
            int32_t a=ui->gfx_measure_text(1u,"ARRI");
            int32_t b=ui->gfx_measure_text(1u,"LogC3");
            if (a>0 && a<=60 && b>0 && b<=78) {
                rays(152,9,3,0x010101ffu);
                if (live_letters(height,a,b)) {
                    rays(152,9,0,0xffffffffu);
                    return;
                }
                /* A second path can fail after drawing the first. */
                if (!clear_live_slot()) return;
            }
            live_c3(3,0x010101ffu);
            live_c3(0,0xffffffffu);
        } else if (LOAD(armed) || LOAD(restoring)) {
            if (!clear_live_slot()) return;
            live_wait();
        }
        return;
    }
    if (read8(RECORDING)) return;
    if (!focused()) {
        SAVE(surface_ok,0u);
        grid_badge();
        return;
    }
    uint32_t pos=LOAD(position);
    SAVE(surface_ok,pos>>31);
    if (!(pos>>31)) return;
    int32_t x=((int32_t)(int16_t)pos*4+1)/3;
    int logc=(int)((pos>>16)&1u);
    if (x>=71+48 && x<=817-48)
        (void)badge(x,559,logc?S5_UI_COL_AMBER:S5_UI_COL_WHITE);
    if (!logc || !chosen() || read16(CURSOR)!=10u || read16(PB+0x3ae4u)!=10u) return;
    /* The grid and subtitle are the two native V-Log fields belonging
     * exclusively to this selection. Leave every other tile unchanged. */
    int32_t r=(int32_t)read16(QSLOT);
    if (r<0 || r>=12) return;
    int32_t tx=590+120*(r%3), ty=10+120*(r/3);
    box(tx,ty,116,116,0xffb316ffu);
    (void)badge(tx+58,ty+34,S5_UI_COL_DARK);
    box(140,460,312,58,0x000000ffu);
    (void)text_at(296,465,300,0,S5_UI_COL_WHITE,"ARRI LogC3");
}

/* A slot is immutable once published. Even after a PB1 reload the owner,
 * ID, original instruction, replacement and continuation must all agree. */
#define BIND(i,where,stock,kind,fn,slot,id) \
    {where,stock,S5_HOOK_KIND_##kind,(void *)(fn),&(slot),&(id),&branch_words[i]}
static const S5ResidentHook bindings[ALL_SITES]={
    BIND(0,SITE,ORIGINAL,BL,gamma_call,next_slot,handle),
    BIND(1,QTURN,0xfeb4f7ffu,BL,turn_call,next_turn,turn_id),
    BIND(2,DETAIL,0xf8f8f7feu,BL,menu_call,next_detail,detail_id),
    BIND(3,PREVIOUS,0xfef7f7ffu,BL,menu_prev,next_prev,prev_id),
    BIND(4,FOLLOWING,0xfeb0f7ffu,BL,menu_follow,next_follow,follow_id),
    BIND(5,PHOTO_SITE,0xfd4df5ecu,BL,still_call,next_photo,photo_id),
    BIND(6,STRIP_FN,0x41f0e92du,INLINE,strip_call,next_strip,strip_id),
    BIND(7,TITLE_DRAW,0xff67f7ffu,BL,title_call,next_title,title_id),
    BIND(8,MARK_DRAW,0x41fce92du,INLINE,mark_call,next_mark,mark_id),
};
#undef BIND

/* Only the timer may recover a lost overlay. No service calls or writes
 * from firmware callbacks. Keep stock selected across every recovery. */
static int check_overlay(uint32_t rec) {
    if (own_calls()) return 1;
    SAVE(online,0u);
    disarm();
    SAVE(joining,0u);
    SAVE(menu_gate,0u);
    SAVE(menu_stamp,0u);
    SAVE(resume_wait,0u);
    SAVE(last_face,0u);
    SAVE(pan,0u);
    SAVE(position,0u);
    SAVE(surface_ok,0u);
    if (rec || LOAD(in_flight) || !fixed_links() || !pb_layout() ||
        !sites_match(FIXED_SITES,ALL_SITES,1) ||
        __atomic_exchange_n(&rebinding,1u,__ATOMIC_ACQ_REL)) return 0;
    if (LOAD(registered) && bind_group(FIXED_SITES,ALL_SITES) &&
        links_live() && !read8(RECORDING) && LOAD(registered)) SAVE(online,1u);
    SAVE(rebinding,0u);
    return own_calls();
}

static void tick(void *ctx, uint32_t now) {
    (void)ctx;
    if (!LOAD(registered)) return;
    uint32_t rec=read8(RECORDING);
    if (!check_overlay(rec)) {
        if (__atomic_exchange_n(&hud_on,0u,__ATOMIC_ACQ_REL))
            (void)ui->set_hud_visible(hud,0);
        return;
    }
    menu_tick();
    int focus=!rec && focused() && own_calls();
    pan_tick(now,focus);
    if (LOAD(joining)) {
        if (!entering() || (!focus && !live_page())) SAVE(joining,0u);
        else if ((settled() || live_page()) && hash_bytes(SHADOW,120u)==TAG_STOCK) engage();
    }
    uint32_t token=LOAD(armed);
    if (token && (!plain_source() || (!LOAD(consuming) && late(token) && !LOAD(consuming))))
        retire(token);
    if (LOAD(restoring) && (!plain_source() ||
        (!LOAD(consuming) && hash_bytes(SHADOW,120u)==TAG_STOCK))) SAVE(restoring,0u);
    int want=focus || (!rec && quick() && LOAD(armed)) ||
             (live_page() && (LOAD(armed) || LOAD(restoring)));
    if (!focus) {
        SAVE(surface_ok,0u);
        SAVE(position,0u);
    }
    if ((uint32_t)want!=LOAD(hud_on)) {
        SAVE(hud_on,(uint32_t)want);
        if (ui->set_hud_visible(hud,want)!=0) SAVE(hud_on,0u);
    }
}

static void shutdown(const S5PluginCtx *ctx, s5_deinit_reason_t why) {
    (void)ctx;
    (void)why;
    /* Pure RAM only. Core owns detachment and lifetime through reboot. */
    SAVE(registered,0u);
    SAVE(online,0u);
    SAVE(pan,0u);
    disarm();
    SAVE(joining,0u);
}

static int start(const S5PluginCtx *ctx) {
    if (!ctx || ctx->abi_major != S5_PLUGIN_ABI_MAJOR || !ctx->query_service ||
        ctx->abi_minor < S5_PLG_REBOOT_ONLY_MIN_MINOR) return -1;
    ui = ctx->query_service(S5_SVC_UI, 2u);
    hooks = ctx->query_service(S5_SVC_HOOK, 3u);
    sys = ctx->query_service(S5_SVC_SYS, 1u);
    const S5SchedSvc *sched = ctx->query_service(S5_SVC_SCHED, 1u);
    if (!ui || !hooks || !sys || !sched ||
        sched->struct_size < offsetof(S5SchedSvc, add_timer) + sizeof(sched->add_timer) ||
        !sched->add_timer ||
        ui->struct_size < offsetof(S5UiSvc, tr) + sizeof(ui->tr) ||
        !ui->fw_commit_ui || !ui->is_open || !ui->register_translations || !ui->tr || !ui->register_hud || !ui->set_hud_visible ||
        !ui->gfx_fill_rrect || !ui->gfx_measure_text || !ui->gfx_draw_text ||
        sys->struct_size < offsetof(S5SysSvc, dcache_clean) + sizeof(sys->dcache_clean) ||
        hooks->base.version < 3u ||
        hooks->base.struct_size < offsetof(S5HookSvcV3, bind_resident) + sizeof(hooks->bind_resident) ||
        !hooks->bind_resident || !ui->add_l1_tab ||
        !ui->register_item || !sys->dcache_clean) return -2;
    if (!compatible() || !q_compatible() || !menu_compatible() || !photo_compatible() || !provision()) return -3;
    sys->dcache_clean((uint32_t)(uintptr_t)&curve, sizeof(curve));
    if (S5_UI_REG_TR(ui, k_lc3v_tr) != 0) return -4;
    static const S5UiItemSpec items[] = {
        {.plugin_fourcc=PLUGIN_ID, .item_id=1u, .kind=S5_UI_TOGGLE,
         .label=GAMMA_PREFIX ".enable", .get_val=get_enabled, .set_val=set_enabled},
        {.plugin_fourcc=PLUGIN_ID, .item_id=3u, .kind=S5_UI_INFO,
         .label=GAMMA_PREFIX ".shadow", .flags=S5_UI_FLAG_LIVE, .refresh_ms=500u, .format_val=fingerprint},
        {.plugin_fourcc=PLUGIN_ID, .item_id=4u, .kind=S5_UI_INFO,
         .label=GAMMA_PREFIX ".colour", .flags=S5_UI_FLAG_LIVE, .refresh_ms=500u, .format_val=gamut},
    };
    S5UiHandle tab = ui->add_l1_tab(GAMMA_PREFIX ".tab", PLUGIN_ID);
    if (tab == S5_UI_INVALID_HANDLE) return -4;
    for (uint32_t i = 0; i < COUNT(items); ++i)
        if (ui->register_item(tab, &items[i]) == S5_UI_INVALID_HANDLE) return -4;
    static const S5UiHudSpec overlay = {
        .plugin_fourcc=PLUGIN_ID, .name=MODULE_NAME, .refresh_ms=0u,
        .on_render=render,
    };
    hud = ui->register_hud(&overlay);
    if (hud == S5_UI_INVALID_HANDLE ||
        sched->add_timer(10u, tick, 0) == S5_SCHED_INVALID_HANDLE) return -5;
    /* Registration may leave live return addresses on a failing path.
     * The core already pinned this slot and will roll back all resources. */
    if (!bind_group(0,FIXED_SITES) || !fixed_links()) return -6;
    if (!read8(RECORDING) && pb_layout() && sites_match(FIXED_SITES,ALL_SITES,1)) {
        if (!bind_group(FIXED_SITES,ALL_SITES) || !links_live()) return -6;
        SAVE(online,1u);
    }
    SAVE(registered,1u);
    return 0;
}

static const S5PluginDesc k_desc = {
    .magic=S5_PLUGIN_DESC_MAGIC, .abi_major=S5_PLUGIN_ABI_MAJOR, .name=MODULE_NAME,
    .flags=S5_PLG_FLAG_REBOOT_ONLY, .on_register=start, .on_deinit=shutdown,
};
__attribute__((section(".text.s5_plugin_entry")))
const S5PluginDesc *s5_plugin_entry(void) { return &k_desc; }
