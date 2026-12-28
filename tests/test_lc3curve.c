/* No firmware or target mappings. Run the actual plugin against small,
 * synthetic control records. QEMU separately verifies real bytes/addresses. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../plugins/lc3curve.c"

#define OBJECT 0x10000u
static uint16_t ref_data[78], tone[176];
static uint32_t dial, style, lv, rec, now_ms, shadow, pb_ready, setting, branches[ALL_SITES];
static uint32_t substituted, seen48, downstream_bad, swapped, bind_count, fail_at;
static Packet test_packet;

static uint32_t field32(uint32_t address) {
    uint32_t v=0;
    if (address>=OBJECT && address+4<=OBJECT+sizeof(tone))
        memcpy(&v,(uint8_t *)tone+(address-OBJECT),4);
    else if (address>=PHOTO_TABLE && address+4<=PHOTO_TABLE+sizeof(ref_data))
        memcpy(&v,(uint8_t *)ref_data+(address-PHOTO_TABLE),4);
    return v;
}

static uint32_t read32(uint32_t addr) {
    for (unsigned i=0;i<ALL_SITES;++i)
        if (addr==bindings[i].target) return branches[i];
    switch (addr) {
    case S5_PB1_BASE_ADDR: return pb_ready;
    case TIMER: return now_ms;
    case PHOTO_CTL: return 22;
    case PHOTO_CTL+8: return PHOTO_POOL;
    case PHOTO_POOL: return setting;
    case SITE-4: return 0x51a8f8ad;
    case SITE+4: return 0xf8ad8820;
    case NEXT-1: return 0x4604b538;
    case 0x0676aa3c: return 0xf62a4620;
    case 0x06595098: return 0x8843b5f0;
    case 0x06595110: return 0xf8b02042;
    case 0x06798cec: return PHOTO_CTL;
    case 0x06798900: return 0x01c0ebc0;
    case 0x06798904: return 0x1100eb01;
    case 0x0679890c: return 0x21131401;
    case 0x06798910: return 0xf3f1fbb0;
    case 0x06798914: return 0x0013fb01;
    case PHOTO_SITE-4: return 0x46204642;
    case PHOTO_SITE+4: return 0x4642a902;
    case 0x06529120: return 0xf5ad4ff0;
    case 0x067c9bec: return 0xf100b570;
    case 0x06515c94: return 0x43f0e92d;
    case QTURN-4: return 0xe051e061;
    case QTURN+4: return 0xf002e06c;
    case QSTEP-1: return 0x47f0e92d;
    case 0x068b6468: return 0xe00d2001;
    case 0x068b649c: return 0xe7f32000;
    case 0x068b628c: return 0xfd8ff59b;
    case DETAIL-4: return 0x4620e7d1;
    case DETAIL+4: return 0x4620e7cd;
    case PAGE_FN-1: return 0x47f0e92d;
    case PREVIOUS+4: return 0x2006e02c;
    case FOLLOWING+4: return 0x47f0e8bd;
    case FOLLOW_FN-1: return 0xb51048d1;
    case 0x068a555c: return 0x4604b510;
    case 0x068a5448: return 0xb919b510;
    case STRIP_FN+4: return 0x7b004604;
    case STRIP_FN+8: return 0x28012500;
    case ITEM_FN-1: return 0x4ffee92d;
    case ITEM_FN+3: return 0x48d44604;
    case 0x0734cc1c: return 0x47886941;
    case 0x0734ca84: return 0x4798e041;
    case TITLE_DRAW-4: return 0x0070e88d;
    case TITLE_DRAW+4: return 0x40fee8bd;
    case 0x0739d248: return 0xfc13f7b1;
    case UTF_WRITE-1: return 0xb085b5f0;
    case MARK_DRAW+4: return 0x461e4604;
    case 0x072eb850: return 0xed8d6620;
    case 0x072eb78c: return 0xfcedf7ff;
    case 0x072eb4a4: return 0x2001d548;
    case 0x072eb58c: return 0xfbcbf7f6;
    case 0x072eb748: return 0x9802e9d6;
    default: return field32(addr);
    }
}

static uint32_t read16(uint32_t a) {
    if (a>=STOCK+60 && a<STOCK+156) return 1u+(a-STOCK-60)/2u;
    switch (a) {
    case DRAW_FN-1: return 0xb5f0;
    case DRAW_FN+1: return 0xb08b;
    case PREV_FN-1: return 0x48c5;
    case UTF_WIDTH-1: return 0x460a;
    case UTF_WIDTH+1: return 0x4601;
    case TEXT_FN-1: case GLYPH_FN-1: return 0xe92d;
    case GLYPH_FN+1: return 0x4ff0;
    default: return 0;
    }
}

static uint32_t read8(uint32_t a) {
    if (a>=STOCK+12 && a<STOCK+60) {
        uint32_t i=a-STOCK-12;
        return i<2 ? 10 : i<6 ? 9 : i<38 ? 12 : i<44 ? 9 : i<46 ? 8 : 7;
    }
    switch (a) {
    case STYLE: case SELECTION: return style;
    case PHOTO_POOL+0x5a: return 10;
    case DIAL: return dial;
    case LV_MODE: return lv;
    case RECORDING: return rec;
    default: return 0;
    }
}

static uint32_t hash_bytes(uint32_t a,uint32_t n) {
    if (a==STOCK && n==156) return 0xc1f6318c;
    if (a==PHOTO_TABLE && n==4*PHOTO_SIZE) return 0x1f401060;
    assert(a==SHADOW && n==120);
    return shadow;
}

static uint32_t take_packet(const Packet *p) {
    ++seen48;
    assert(p==&curve || p==&test_packet);
    substituted=p==&curve;
    shadow=substituted ? TAG_EI800 : TAG_STOCK;
    return downstream_bad ? 0u : 0x898u;
}

static uint32_t take_tone(uint32_t ctx,uint32_t obj,uint32_t out) {
    assert(ctx==PHOTO_CTL && obj==OBJECT && out==23);
    swapped=!memcmp(tone+42,still_dy,56);
    assert(!memcmp(tone+128,swapped ? still_dy : ref_data+30,56));
    return 0xffffffffu; /* even on error both originals must be restored */
}

static uintptr_t host_pointer(uintptr_t p) {
    if (p==NEXT) return (uintptr_t)take_packet;
    if (p==PHOTO_NEXT) return (uintptr_t)take_tone;
    if (p==PHOTO_TABLE+60) return (uintptr_t)(ref_data+30);
    assert(p==OBJECT+84 || p==OBJECT+256);
    return (uintptr_t)(tone+(p-OBJECT)/2);
}

static uint32_t frame_address(volatile uint32_t *marker) {
    assert(*marker==0u);
    return OBJECT-12;
}

static void no_commit(void) {}
static int closed(void) {return 0;}
static int translations(const S5TrEntry *e,uint32_t n) {assert(e && n);return 0;}
static const char *tr(const char *k) {return k;}
static S5UiHandle tab(const char *k,uint32_t i) {assert(k && i==PLUGIN_ID);return 1;}
static S5UiHandle item(S5UiHandle t,const S5UiItemSpec *i) {assert(t && i);return 2;}
static S5UiHandle overlay(const S5UiHudSpec *o) {assert(o->on_render==render);return 3;}
static int show(S5UiHandle h,int v) {assert(h==3 && (v==0 || v==1));return 0;}
static void rect(int32_t x,int32_t y,int32_t w,int32_t h,int32_t r,uint32_t c) {
    assert(x>=148 && y>=3 && x+w<=248 && y+h<=58 && r>=0 && c);
}
static void text(int32_t x,int32_t y,uint8_t fs,uint8_t c,const char *t) {
    (void)x;(void)y;(void)fs;(void)c;(void)t;assert(0);
}
static int32_t measure(uint8_t fs,const char *t) {(void)fs;(void)t;return 0;}
static void clean(uint32_t a,uint32_t n) {assert(a==(uint32_t)(uintptr_t)&curve && n==sizeof(curve));}
static S5SchedHandle timer(uint32_t ms,s5_sched_timer_cb cb,void *ctx) {
    assert(ms==10 && cb==tick && !ctx);
    cb(ctx,now_ms); /* may run before registration commits */
    return 4;
}

static int bind_test(const S5ResidentHook *b) {
    static const uint32_t dest[]={NEXT,QSTEP,PAGE_FN,PREV_FN,FOLLOW_FN,PHOTO_NEXT,1,TEXT_FN,3};
    unsigned i=(unsigned)(b-bindings);
    assert(i<ALL_SITES && !online);
    if (++bind_count==fail_at) return S5_HOOK_ERR_FULL;
    assert(read32(b->target)==b->stock || (branches[i] && branches[i]==*b->word));
    *b->id=(int32_t)i;
    *b->next_slot=(void *)(uintptr_t)dest[i];
    *b->word=branches[i]=0xbf000000u+i;
    return 0;
}

static S5HookSvcV3 test_hooks={
    .base={.version=3,.struct_size=sizeof(S5HookSvcV3)},
    .bind_resident=bind_test
};
static const void *query(uint32_t code,uint32_t minver) {
    static const S5UiSvc u={
        .version=2,.struct_size=sizeof(S5UiSvc),.fw_commit_ui=no_commit,.is_open=closed,
        .add_l1_tab=tab,.register_item=item,.register_translations=translations,.tr=tr,
        .register_hud=overlay,.set_hud_visible=show,.gfx_fill_rrect=rect,.gfx_draw_text=text,
        .gfx_measure_text=measure,
    };
    static const S5SchedSvc sch={.version=1,.struct_size=sizeof(S5SchedSvc),.add_timer=timer};
    static const S5SysSvc sy={.version=1,.struct_size=sizeof(S5SysSvc),.dcache_clean=clean};
    if (code==S5_SVC_HOOK) {assert(minver==3);return &test_hooks;}
    if (code==S5_SVC_UI) return &u;
    if (code==S5_SVC_SCHED) return &sch;
    if (code==S5_SVC_SYS) return &sy;
    return NULL;
}

static void reset_bindings(void) {
    bind_count=0;
    for (unsigned i=0;i<ALL_SITES;++i) {
        const S5ResidentHook *b=&bindings[i];
        *b->id=S5_HOOK_INVALID_ID;
        *b->next_slot=NULL;
        *b->word=0;
        branches[i]=b->stock;
    }
}

static void packet(unsigned expect) {
    uint32_t n=seen48;
    uint32_t rc=gamma_call(&test_packet);
    assert(rc==(downstream_bad ? 0u : 0x898u));
    assert(seen48==n+1 && substituted==expect && !in_flight && !consuming);
}

static void select_curve(void) {
    assert(!armed && !rec);
    packet(0);
    set_enabled(NULL,1);
    assert(armed && !receipt && !acknowledged());
    packet(1);
    assert(acknowledged() && receipt==armed);
}

static void shot(uint32_t set,uint32_t obj,uint32_t why,uint32_t flags) {
    setting=set;
    const uint32_t head[]={obj,65,PHOTO_TABLE};
    memcpy(tone,head,12);
    memcpy(tone+90,head+2,4);
    memcpy(tone+12,ref_data,sizeof(ref_data));
    memcpy(tone+98,ref_data,sizeof(ref_data));
    uint16_t old[176];
    memcpy(old,tone,sizeof(old));
    uint32_t before=photo_seen,done=photo_done;
    assert(still_call(PHOTO_CTL,OBJECT,23)==0xffffffffu);
    assert(swapped==!why && photo_seen==before+1 && photo_done==done+!why);
    assert(!memcmp(tone,old,sizeof(old)) && !in_flight);
    assert(photo_task==photo_seen && photo_dial==dial && photo_downstream==0xffffffffu);
    uint32_t reason,bits;
    assert(photo_status(&reason,&bits) && reason==why && bits==flags);
}

int main(void) {
    const S5PluginDesc *p=s5_plugin_entry();
    S5PluginCtx ctx={.abi_major=S5_PLUGIN_ABI_MAJOR,.query_service=query};
    assert(p->flags&S5_PLG_FLAG_REBOOT_ONLY);
    assert(p->on_register(&ctx)==-1 && !bind_count);
    ctx.abi_minor=S5_PLG_REBOOT_ONLY_MIN_MINOR;
    test_hooks.base.version=2;
    assert(p->on_register(&ctx)==-2 && !bind_count);
    test_hooks.base.version=3;
    test_hooks.base.struct_size=offsetof(S5HookSvcV3,bind_resident);
    assert(p->on_register(&ctx)==-2 && !bind_count);
    test_hooks.base.struct_size=sizeof(test_hooks);
    pb_ready=S5_PB_LOAD_MAGIC;
    dial=MOVIE;lv=1;style=10;shadow=TAG_STOCK;
    for (fail_at=1;fail_at<=ALL_SITES;fail_at++) {
        reset_bindings();
        assert(p->on_register(&ctx)==-6);
        tick(NULL,1);
        assert(bind_count==fail_at && !online && !registered && !armed);
    }
    fail_at=0;
    reset_bindings();
    pb_ready=0;
    assert(p->on_register(&ctx)==0 && registered && !online && bind_count==FIXED_SITES);
    pb_ready=S5_PB_LOAD_MAGIC;
    rec=1;
    tick(NULL,2);
    assert(!online && bind_count==FIXED_SITES);
    rec=0;
    tick(NULL,3);
    assert(own_calls() && bind_count==ALL_SITES);
    for (uint32_t i=0;i<48;++i) {
        test_packet.widths[i]=(uint16_t)read8(STOCK+12+i);
        test_packet.deltas[i]=(uint16_t)read16(STOCK+60+i*2);
    }
    assert(matches_stock(&test_packet));
    puts("[PASS] lc3curve: old core/short service, 9 registration faults and delayed overlay");
    set_enabled(NULL,1);
    rec=1;
    packet(0);
    assert(!armed && !receipt);
    rec=0;
    now_ms=0xfffffff0u;
    set_enabled(NULL,1);
    now_ms+=6000;
    packet(0);
    assert(!armed);
    select_curve();
    rec=1;
    set_enabled(NULL,0);
    assert(armed);
    packet(1);
    lv=2;
    packet(0);
    lv=1;
    packet(0);
    assert(!armed && !receipt);
    rec=0;
    select_curve();
    rec=1;
    shadow=TAG_STOCK;
    packet(0);
    assert(!armed);
    rec=0;
    select_curve();
    downstream_bad=1;
    packet(1);
    downstream_bad=0;
    assert(!armed && !receipt && !acknowledged());
    packet(0);
    select_curve();
    branches[7]=0x12345678;
    tick(NULL,4);
    assert(!armed && !online && branches[7]==0x12345678);
    branches[7]=bindings[7].stock;
    tick(NULL,5);
    assert(online && !armed);
    puts("[PASS] lc3curve: fresh receipt, wrap timeout, REC lockout, consumer failure, PB1 recovery");
    dial=18;
    for (uint32_t i=0;i<COUNT(ref_data);++i) ref_data[i]=(uint16_t)(i+1);
    packet(0);
    set_enabled(NULL,1);
    shot(0x112,18,7,0);
    packet(1);
    shot(0x10112,18,3,5);
    shot(0x112,256,3,6);
    shot(0x10112,256,3,7);
    lv=2;
    shot(0x112,18,0,4);
    lv=1;
    disarm();
    select_curve();
    uint32_t why,modes;
    assert(!photo_status(&why,&modes));
    shot(0x112,18,0,4);
    shadow=TAG_STOCK;
    shot(0x112,18,7,0);
    tick(NULL,6);
    assert(!armed && photo_miss==5 && photo_done==2);
    live_c3(3,1);
    live_wait();
    select_curve();
    p->on_deinit(&ctx,S5_DEINIT_POWER_OFF);
    tick(NULL,7);
    packet(0);
    assert(!registered && !online && !receipt && !armed);
    puts("[PASS] lc3curve: PHOTO-03 bits, two-lane restore, task isolation, HUD bounds and power-off");
    return 0;
}
