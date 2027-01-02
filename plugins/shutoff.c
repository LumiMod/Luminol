/* Power-Off Shutter Curtain Close Plugin: shutoff.s5p (strict FAT32 8.3)
 *
 * Closes the DC-S5 mechanical focal-plane rear curtain over the image sensor on
 * physical Power Switch OFF (one-shot or persistent every-power-off sensor dust
 * protection for lens swaps), using Panasonic's native stock MSHUT two-stage
 * driver (0x0657A54E + 0x0657A618) and native next-boot automatic curtain
 * re-cock recovery (task67 @ 0x06705544 -> 0x06708DD8 -> 0x067AFE58).
 *
 * Luminol Submenu ("关机快门帘") — Minimal Single-Option Design (ZERO Power-Off SD I/O):
 *   - 关机关闭快门帘 : 关 (Off) / 仅下一次关机 (Once, one-shot) / 每次关机 (Always, default, KV-persisted)
 *   - 当前运行状态   : Armed status (未启用 (常开) / 待命 (仅下一次关机) / 常驻待命 (每次关机), highlights when armed)
 *   - 硬件安全检测   : Read-only battery voltage, calibration & MSHUT health snapshot
 *
 * Disassembly-Verified MC801 V2.90 Addresses (03_program.bin, outside all 49 redlines):
 *   Power-Off FSM (0x08AA10FC) & Physical Power Switch (0x08CA96AC):
 *     - 0x066C0D9C : State 4 (0x066C0C4A) committed normal power-off BL 0x06839C02(8),
 *                    executed AFTER lens retract, Wi-Fi stop (0x067B0B46), and msg 0x36
 *                    mode/LiveView stop (0x066C05B0), BEFORE EEPROM flush (0x066BFE9A)
 *                    and dram_sleep PMIC shutdown (0x0644F9BE).
 *     - 0x066C113C : State 6 (0x066C10DA) committed fast power-off BL 0x06839C02(8).
 *                    (Note: forced entry via 0x066C164E sets reason bit 0x40, which our
 *                    allowlist strictly rejects.)
 *     - 0x08AA10FC + 0x34 (u32): Power-Off reason bitmask (0x066C1486):
 *         0x01=Power Switch OFF, 0x02=Auto/Sleep Power Off, 0x04=Low Battery,
 *         0x08=Overheat, 0x10=Emergency, 0x40=Forced S6, 0x80=Fault, 0x100=Reset, 0x400=SysErr.
 *     - 0x08CA967C + 0x30 = 0x08CA96AC (u32): Live physical Power Switch state (0x06641F4C..0x06641F78):
 *         bit 0 == 0 -> physical Power Switch is OFF (calls 0x066C1486(1 or 3)).
 *         bit 0 == 1 -> physical Power Switch is ON  (calls 0x066C1596(1) to cancel).
 *         Corroborating bit 0 == 0 rejects non-switch callers (0x0684329A / 0x06843DC4)
 *         that pass literal reason 3 while the physical Power Switch is still ON!
 *     - 0x0653EFEA (Thumb): Low-battery flag getter (*(u8 *)0x08A9DA70).
 *     - 0x062A9200 (u16):   Battery ADC voltage (10 mV/count; valid 400..1200, min 680).
 *     - 0x08AB6394 (u32):   1 ms monotonic RTOS SYSTIM counter.
 *
 *   Mechanical Shutter (MSHUT) Driver & Hardware:
 *     - 0x0630AE64 (u16): eep_fix t1_us (stock = 512 us).
 *     - 0x0630AE66 (u16): eep_fix dt_us (stock = 768 us).
 *     - 0x0630AE78 (u16): eep_fix dummy/sim flag (0 = real shutter HW active).
 *     - 0x0630AE7C (u16): eep_fix HW polarity flags (bits 0&1 must be 1 so MotorV(0) & PI_OFF work).
 *     - 0x0657A3D8 (Thumb): returns signed int32_t curtain timing offset for t2_us.
 *     - 0x0657A470 (Thumb): returns *(u8 *)(0x08AB0EB4 + 1) validity flag checked by BOTH
 *                           0x067B70AC (is_closed) and 0x067AFED0 (boot recovery home check).
 *     - 0x0657A516 (Thumb): stock worker event emitter -> stores ev_type to 0x09048040 and
 *                           err_code (u16) to 0x09048048, then NULL-checks cb_ptr (if 0, returns!).
 *     - 0x0657A54E (Thumb): MSHUT Stage 1 (12B arg; cb_thumb=0 -> ZERO plugin pointers in FW RAM).
 *                           Stores unique ctx to 0x08AB0EB4+0x28 and enqueues 5 workers via
 *                           0x067AFA3C (sets slot.active=1 synchronously before waking worker):
 *                           W2 (0x067B013D, motor brake/coast + ev=1), W3 (0x067B020B, drops MG0
 *                           when efcs_pre=1, emits ev=3, exits when skip_bounce=1), W4 (0x067B0319,
 *                           waits SW0 falling flag 0x10000 from front-curtain drop -> emits ev=5
 *                           and turns PI OFF during Stage 1).
 *     - 0x0657A618 (Thumb): MSHUT Stage 2 (24B arg; invoked synchronously once W3 & W2 have retired).
 *                           Programs Timer 4 (t1_us) & Timer 6 (t2_us) and enqueues S2W1 (0x067B03CF,
 *                           waits t1 -> MG0 OFF -> waits independent t2 -> MG1 OFF -> sets flag 0x8
 *                           with zero 0x0657A516 event calls) + S2W2 (0x067B0433 = bx lr).
 *     - 0x067B0A18 (Thumb): Stock MSHUT emergency stop -> MG_ALL_OFF + 0x067B7246 (timer4 off,
 *                           motor emergency off, SW0/1/2 IRQs off, PI OFF, rail 0x7F081C08 OFF)
 *                           + latches lockout=1 at 0x08AB0F8F.
 *     - Direct lockout-independent HW leaves (0x067B727E(2,0), 0x067B7246(), 0x067B718C(2),
 *       0x067B70CE(), 0x067B70E0()): executed AFTER bounded worker drain on emergency abort so
 *       no worker that passed its lockout check pre-abort can leave any coil/motor/PI energized.
 *     - 0x08AB0EB4 (struct): MSHUT state (+0x01 u8 invalid, +0x06 u8 err, +0x09 u8 disabled,
 *                            +0x0C s32 stage, +0x28 u32 req_ctx).
 *     - 0x08AB0F8C (struct): MSHUT HW driver state (+0x03 u8 fault_lockout).
 *     - 0x09048040 (struct): MSHUT shared event buffer (+0x00 u32 type, +0x08 u16 err).
 *     - 0x09048058 (8x16B):  MSHUT worker queue slots { fn, active, arg, ctx } (TIDs 163..170).
 *
 * Mechanical & Electrical Safety Guarantees:
 *   1. ZERO plugin callbacks in firmware RAM (cb_thumb = 0); Stage 2 waits until BOTH Worker 3
 *      is complete (ev==3 OR slot retirement/early-exit) AND Worker 2 (0x067B013D) has retired so
 *      charge motor braking finishes cleanly and W2 cannot emit a late ev=1 after Stage 2; completion
 *      requires Stage 2 accepted (stage>=2), all MSHUT workers retired, zero ev=8/lockout through
 *      post-settle, AND physical photo-interrupter confirmation (SW0=0, SW1=0, SW2=0, is_open=0).
 *   2. Runtime MC801 V2.90 prologue fingerprints verified before init; UI registered BEFORE hooks
 *      so UI failure never publishes a hook; hook_poff_s4/s6 forward r0..r3 via zero-frame Thumb
 *      tail-calls (`bx ip`) reading `*next_slot` AFTER close; deinit never calls hook_remove()
 *      and preserves `*next_slot` until drain completes.
 *   3. Triggers ONLY on allowlisted reason (0x01 / 0x03) corroborated by physical Power Switch
 *      OFF (`*(u32 *)0x08CA96AC & 1 == 0`); revalidates live reason, physical switch, battery,
 *      driver validity (including +0x01), and DEINIT before Stage 1, before Stage 2, and before
 *      post-settle PI sampling; verifies >= 2 ms real monotonic PI warmup elapsed before trusting
 *      SW0/SW1/SW2; executes lockout-independent leaf hardware cutoff after abort drain.
 *   4. Zero-ARM-BLX, Zero-libc/heap, plugin frame stack <= 256 B, .bss < 128 B.
 */
#include <stddef.h>
#include <stdint.h>
#include "s5_plugin_abi.h"
#include "common/s5_common.h"

#define FOURCC_SHTO                 0x4F544853u /* "SHTO" */

static const S5TrEntry k_shutoff_tr[] = {
    TRANSLATION("sh.h0",   S5_LANG_EN, "Sim Mode"),
    TRANSLATION("sh.h0",   S5_LANG_ZH, "模拟模式"),
    TRANSLATION("sh.h1",   S5_LANG_EN, "Fault Lock"),
    TRANSLATION("sh.h1",   S5_LANG_ZH, "故障锁定"),
    TRANSLATION("sh.h2",   S5_LANG_EN, "Shutter Err"),
    TRANSLATION("sh.h2",   S5_LANG_ZH, "快门异常"),
    TRANSLATION("sh.h3",   S5_LANG_EN, "Cal Err"),
    TRANSLATION("sh.h3",   S5_LANG_ZH, "校准异常"),
    TRANSLATION("sh.h4",   S5_LANG_EN, "Voltage Err"),
    TRANSLATION("sh.h4",   S5_LANG_ZH, "电压异常"),
    TRANSLATION("sh.h5",   S5_LANG_EN, "Low Batt"),
    TRANSLATION("sh.h5",   S5_LANG_ZH, "低电保护"),
    TRANSLATION("sh.h6",   S5_LANG_EN, "Shutter Busy"),
    TRANSLATION("sh.h6",   S5_LANG_ZH, "快门非空闲"),
    TRANSLATION("sh.h7",   S5_LANG_EN, "Ready"),
    TRANSLATION("sh.h7",   S5_LANG_ZH, "正常就绪"),
    TRANSLATION("sh.hw",   S5_LANG_EN, "HW Safety Check"),
    TRANSLATION("sh.hw",   S5_LANG_ZH, "硬件安全检测"),
    TRANSLATION("sh.m0",   S5_LANG_EN, "Off"),
    TRANSLATION("sh.m0",   S5_LANG_ZH, "关"),
    TRANSLATION("sh.m1",   S5_LANG_EN, "Next Power Off"),
    TRANSLATION("sh.m1",   S5_LANG_ZH, "仅下一次关机"),
    TRANSLATION("sh.m2",   S5_LANG_EN, "Every Power Off"),
    TRANSLATION("sh.m2",   S5_LANG_ZH, "每次关机"),
    TRANSLATION("sh.poff", S5_LANG_EN, "Close on Power Off"),
    TRANSLATION("sh.poff", S5_LANG_ZH, "关机关闭快门帘"),
    TRANSLATION("sh.s0",   S5_LANG_EN, "Off (Open)"),
    TRANSLATION("sh.s0",   S5_LANG_ZH, "未启用 (常开)"),
    TRANSLATION("sh.s1",   S5_LANG_EN, "Armed (Next Off)"),
    TRANSLATION("sh.s1",   S5_LANG_ZH, "待命 (仅下一次关机)"),
    TRANSLATION("sh.s2",   S5_LANG_EN, "Armed (Always)"),
    TRANSLATION("sh.s2",   S5_LANG_ZH, "常驻待命 (每次关机)"),
    TRANSLATION("sh.st",   S5_LANG_EN, "Status"),
    TRANSLATION("sh.st",   S5_LANG_ZH, "当前运行状态"),
    TRANSLATION("sh.t0",   S5_LANG_EN, "Shutter Curtain: Off"),
    TRANSLATION("sh.t0",   S5_LANG_ZH, "关机快门帘：已关闭"),
    TRANSLATION("sh.t1",   S5_LANG_EN, "Armed: Close on next power off"),
    TRANSLATION("sh.t1",   S5_LANG_ZH, "待命：仅下一次关机闭合快门帘"),
    TRANSLATION("sh.t2",   S5_LANG_EN, "Enabled: Close on every power off"),
    TRANSLATION("sh.t2",   S5_LANG_ZH, "已启用：每次关机闭合快门帘"),
    TRANSLATION("sh.tab",  S5_LANG_EN, "Shutter Off"),
    TRANSLATION("sh.tab",  S5_LANG_ZH, "关机快门帘"),
};

/* ========================= Disassembly-Verified Addresses ========================= */
#define VA_POFF_S4_MOV_R0_8         0x066C0D9Au /* movs r0, #8 (0x2008) before S4 BL */
#define VA_POFF_S4_SAVE_BL          0x066C0D9Cu /* State 4: BL 0x06839C02(8) */
#define VA_POFF_S6_MOV_R0_8         0x066C113Au /* movs r0, #8 (0x2008) before S6 BL */
#define VA_POFF_S6_SAVE_BL          0x066C113Cu /* State 6: BL 0x06839C02(8) */
#define VA_POFF_SAVE_TARGET         0x06839C02u /* Original BL target */

#define VA_POFF_STATE_BASE          0x08AA10FCu
#define VA_POFF_REASON_U32          (VA_POFF_STATE_BASE + 0x34u)
#define VA_PHYS_PWR_SW_U32          0x08CA96ACu /* 0x08CA967C+0x30: bit 0 == 0 -> Switch OFF, 1 -> ON */
#define VA_PHYS_SW_CHECK_INSN       0x06641F6Eu /* ldrb.w r0, [r6, #0x30] */
#define VA_LOW_BATT_GET_FN          0x0653EFEAu /* returns *(u8*)0x08A9DA70 */
#define VA_LOW_BATT_FLAG_U8         0x08A9DA70u
#define VA_BATT_ADC_U16             0x062A9200u /* raw 10-bit SAR ADC (0..1023) body battery */
#define VA_AC_DC_ADC_U16            0x062A9218u /* raw 10-bit SAR ADC (>963 => AC/DC coupler) */
#define VA_GRIP_BATT_ADC_U16        0x062A922Cu /* raw 10-bit SAR ADC (0..1023) grip battery */
#define VA_RTOS_TICK_MS_U32         0x08AB6394u /* 1 ms monotonic SYSTIM */

#define VA_EEP_MSHUT_T1_U16         0x0630AE64u /* stock 512 us */
#define VA_EEP_MSHUT_DT_U16         0x0630AE66u /* stock 768 us */
#define VA_EEP_MSHUT_SIM_U16        0x0630AE78u /* 0 = real HW active */
#define VA_EEP_MSHUT_FLAGS_U16      0x0630AE7Cu /* bits 0&1 must be 1 (MotorV=0 & PI_OFF) */

#define VA_MSHUT_STATE_BASE         0x08AB0EB4u
#define VA_MSHUT_INVALID_U8         (VA_MSHUT_STATE_BASE + 0x01u) /* checked by 0x067B70AC & 0x067AFED0 */
#define VA_MSHUT_ERR_U8             (VA_MSHUT_STATE_BASE + 0x06u)
#define VA_MSHUT_DISABLED_U8        (VA_MSHUT_STATE_BASE + 0x09u)
#define VA_MSHUT_STAGE_S32          (VA_MSHUT_STATE_BASE + 0x0Cu)
#define VA_MSHUT_CTX_U32            (VA_MSHUT_STATE_BASE + 0x28u) /* current Stage 1 request ctx */

#define VA_MSHUT_DRV_BASE           0x08AB0F8Cu
#define VA_MSHUT_LOCKOUT_U8         (VA_MSHUT_DRV_BASE + 0x03u)

#define VA_MSHUT_EV_TYPE_U32        0x09048040u /* Written by stock 0x0657A516 */
#define VA_MSHUT_EV_ERR_U16         0x09048048u /* Written by stock 0x0657A516 */
#define VA_MSHUT_SLOTS_BASE         0x09048058u /* 8 x 16B worker slots */
#define MSHUT_SLOT_COUNT            8u

#define VA_MSHUT_T2_OFF_FN          0x0657A3D8u
#define VA_MSHUT_INVALID_GET_FN     0x0657A470u
#define VA_MSHUT_EMIT_FN            0x0657A516u
#define VA_MSHUT_STAGE1_FN          0x0657A54Eu
#define VA_MSHUT_STAGE2_FN          0x0657A618u
#define VA_MSHUT_W2_FN              0x067B013Du /* Stage 1 Worker 2 (motor coast + ev=1, Thumb bit) */
#define VA_MSHUT_W3_FN              0x067B020Bu /* Stage 1 Worker 3 (ev=3 + instant exit, Thumb bit) */

#define VA_MSHUT_MOTOR_V_FN         0x067AFE1Au
#define VA_MSHUT_MG_ALL_OFF_FN      0x067B0A06u
#define VA_MSHUT_EMERG_STOP_FN      0x067B0A18u /* MG_OFF + 0x067B7246 + lockout=1 */
#define VA_MSHUT_MOTOR_OFF_FN       0x067B0A30u
#define VA_MSHUT_PI_OFF_FN          0x067B0AAAu
#define VA_MSHUT_PI_ON_FN           0x067B0AF8u
#define VA_MSHUT_IS_OPEN_FN         0x067B7090u
#define VA_MSHUT_MOTORV_LO_A_FN     0x067B70CEu /* Lockout-independent MotorV GPIO A OFF */
#define VA_MSHUT_MOTORV_LO_B_FN     0x067B70E0u /* Lockout-independent MotorV GPIO B OFF */
#define VA_MSHUT_SW0_FN             0x067B70FAu
#define VA_MSHUT_SW1_FN             0x067B710Au
#define VA_MSHUT_SW2_FN             0x067B711Au
#define VA_MSHUT_MOTOR_HW_FN        0x067B718Cu /* Lockout-independent Motor HW control (2=coast) */
#define VA_MSHUT_EMERG_LEAF_FN      0x067B7246u /* Lockout-independent timer4/motor5/IRQ/PI/rail OFF */
#define VA_MSHUT_MG_HW_FN           0x067B727Eu /* Lockout-independent MG HW control (2,0=all OFF) */

/* MC801 V2.90 runtime prologue halfword fingerprints (16-bit reads safe on 4n+2) */
#define FP_MOVS_R0_8                0x2008u
#define FP_PHYS_SW_HW0              0xF896u
#define FP_PHYS_SW_HW1              0x0030u
#define FP_INV_GET_HW0              0x48DAu
#define FP_INV_GET_HW1              0x7840u
#define FP_EMIT_HW0                 0x4BB3u
#define FP_EMIT_HW1                 0x6018u
#define FP_STAGE1_HW0               0xB570u
#define FP_STAGE1_HW1               0x4CA4u
#define FP_STAGE2_HW0               0xB510u
#define FP_STAGE2_HW1               0x4604u
#define FP_EMERG_HW0                0xB510u
#define FP_EMERG_HW1                0x4C3Cu
#define FP_EMERG_LEAF_HW0           0x2200u
#define FP_EMERG_LEAF_HW1           0x2004u

/* Power-off reason bitmask (0x08AA10FC + 0x34) & physical switch corroboration (0x08CA96AC):
 *   - Allowlist requires reason in {0x01, 0x03} AND live physical Power Switch OFF (bit 0 == 0).
 *   - Non-switch reason 0x03 (e.g. 0x0684329A while physical switch bit 0 == 1) and pure Auto-Sleep
 *     (0x02) are rejected WITHOUT consuming ARMED.
 *   - Unsafe bits (0x04/0x08/0x10/0x80/0x100/0x400), forced S6 bit (0x40), and ANY unknown bit
 *     outside 0x03 are strictly rejected as SHTO_RC_SKIP_REASON. */
#define POFF_REASON_SWITCH          0x00000001u
#define POFF_REASON_AUTO_OFF        0x00000002u
#define POFF_REASON_ALLOWED_MASK    (POFF_REASON_SWITCH | POFF_REASON_AUTO_OFF)
#define POFF_REASON_UNSAFE_MASK     0x0000059Cu
#define PHYS_PWR_SW_ON_BIT          0x00000001u /* 1 = Switch ON, 0 = Switch OFF */

/* Battery SAR ADC bounds (0..1023 raw 10-bit ADC @ 0x062A9200/22C; AC/DC coupler >963 @ 0x062A9218) */
#define SHTO_ADC_VALID_MIN_10MV     400u        /* Telemetry plausibility min */
#define SHTO_MIN_VBATT_10MV         680u        /* Minimum safe actuation ADC threshold */
#define SHTO_MAX_VBATT_10MV         1023u       /* 10-bit SAR ADC max */
#define SHTO_AC_DC_MIN_ADC          964u        /* AC/DC coupler present threshold (>963) */

/* Calibrated timing bounds (microseconds):
 *   Stock S2W1 (0x067B0404..0x067B041A) and Timer 4/6 arm (0x067B730E) use t1_us and t2_us as
 *   INDEPENDENT positive delay intervals (delay t1 -> MG0 OFF -> delay t2 -> MG1 OFF).
 *   Real DC-S5 factory EEPROM (e.g. eep_live[0x062EA002]=-906, eep_fix[0x0630AE82]=148) yields
 *   0x0657A3D8() = -893 -> t2 = 512 + 768 + 100 - 893 = 487 us (< t1 = 512 us), so t2 MUST be
 *   validated as an independent positive duration in [100, 10000] us, NOT t2 >= t1 + margin! */
#define SHTO_T1_MIN_US              100u
#define SHTO_T1_MAX_US              5000u
#define SHTO_DT_MIN_US              100u
#define SHTO_DT_MAX_US              5000u
#define SHTO_T2_MIN_US              100
#define SHTO_T2_MAX_US              10000

/* Bounded timing constants (milliseconds) */
#define SHTO_PI_WARMUP_MS           3u          /* Request 3 ms; verify >= 2 ms monotonic elapsed */
#define SHTO_PI_MIN_ELAPSED_MS      2u
#define SHTO_PI_MAX_RETRIES         3u
#define SHTO_TIMEOUT_MS             600u        /* Hard upper bound covering whole close sequence */
#define SHTO_POLL_STEP_MS           2u
#define SHTO_SETTLE_MS              20u
#define SHTO_ABORT_DRAIN_MS         200u        /* Bounded post-lockout worker wind-down on abort */
#define SHTO_DEINIT_DRAIN_MS        700u        /* Bounded cooperative drain on hot-unload */
#define SHTO_DEINIT_TAIL_GRACE_MS   10u         /* Post-drain grace for tail-call `bx ip` exit */
#define SHTO_INIT_ROLLBACK_MS       40u         /* Quiesce if partial init hook rollback occurs */
#define SHTO_CAS_MAX_RETRIES        8u

#define SHTO_EV_SENTINEL            0xFFFFFFFFu

/* User mode enum (Off / Once one-shot / Always KV-persisted) */
#define SHTO_MODE_OFF               0
#define SHTO_MODE_ONCE              1
#define SHTO_MODE_ALWAYS            2
#define SHTO_MODE_COUNT             3u

/* Unified atomic plugin lifecycle state (eliminates multi-variable races):
 *   OFF           -> idle, power-off passes straight through
 *   ARMED_ONCE    -> armed for next physical power-off only (consumed to OFF)
 *   ARMED_ALWAYS  -> armed for every physical power-off (persisted via Core KV;
 *                    transitions to DONE_ALWAYS on close to block S4/S6 double-fire
 *                    while preserving UI/KV value = SHTO_MODE_ALWAYS)
 *   RUNNING_ONCE  -> actively executing MSHUT close (claimed from ARMED_ONCE)
 *   RUNNING_ALWAYS-> actively executing MSHUT close (claimed from ARMED_ALWAYS)
 *   DONE_ALWAYS   -> close attempted/finished in ALWAYS mode this boot
 *   DEINIT        -> permanently latched on unload / dram_sleep teardown */
#define SHTO_ST_OFF                 0u
#define SHTO_ST_ARMED_ONCE          1u
#define SHTO_ST_ARMED_ALWAYS        2u
#define SHTO_ST_RUNNING_ONCE        3u
#define SHTO_ST_RUNNING_ALWAYS      4u
#define SHTO_ST_DONE_ALWAYS         5u
#define SHTO_ST_DEINIT              6u

/* Diagnostic flags in g_shto_diag.diag_flags */
#define SHTO_DF_WORKERS_ACTIVE_EXIT 0x00000001u
#define SHTO_DF_S1_W3_FALLBACK      0x00000002u
#define SHTO_DF_EMERG_STOP          0x00000004u
#define SHTO_DF_DEINIT_ABORT        0x00000008u

/* Internal diagnostic / QEMU telemetry codes */
#define SHTO_RC_IDLE                0u
#define SHTO_RC_CLOSED_OK           1u
#define SHTO_RC_SKIP_REASON         3u
#define SHTO_RC_SKIP_AUTO_OFF       4u
#define SHTO_RC_SKIP_LOW_BATT       5u
#define SHTO_RC_SKIP_HW_SIM         6u
#define SHTO_RC_SKIP_HW_FAULT       7u
#define SHTO_RC_SKIP_BUSY           8u
#define SHTO_RC_SKIP_ALREADY_CLOSED 9u
#define SHTO_RC_ERR_MSHUT           10u
#define SHTO_RC_ERR_TIMEOUT         11u
#define SHTO_RC_ERR_STILL_OPEN      12u

/* ========================= Firmware ABI Structs & Typedefs ========================= */
typedef struct {
    uint32_t fn;
    uint32_t active;
    uint32_t arg;
    uint32_t ctx;
} S5MshutSlot;

typedef struct {
    uint32_t mode;        /* +0x00: 0 (dark-frame / close Stage 1) */
    uint32_t cb_thumb;    /* +0x04: 0 (NULL — zero plugin callback pointers in FW RAM!) */
    uint8_t  actuate_hw;  /* +0x08: 1 */
    uint8_t  skip_bounce; /* +0x09: 1 */
    uint8_t  efcs_pre;    /* +0x0A: 1 (identical to stock 0x06708F16) */
    uint8_t  pad;         /* +0x0B: 0 */
} S5MshutStage1Arg;       /* 12 bytes */

typedef struct {
    uint32_t w0;          /* +0x00: 0 */
    uint32_t t1_us;       /* +0x04: [0x0630AE64] = 512 */
    uint32_t t2_us;       /* +0x08: t1 + [0x0630AE66] + 100 + 0x0657A3D8() */
    uint32_t mode;        /* +0x0C: 2 (release MG0 then MG1) */
    uint32_t w4;          /* +0x10: 0 */
    uint8_t  actuate_hw;  /* +0x14: 1 */
    uint8_t  flag_15;     /* +0x15: 1 */
    uint8_t  flag_16;     /* +0x16: 0 */
    uint8_t  pad;         /* +0x17: 0 */
} S5MshutStage2Arg;       /* 24 bytes */

typedef uint32_t (*poff_save_fn)(uint32_t r0, uint32_t r1, uint32_t r2, uint32_t r3);
typedef uint32_t (*u32_void_fn)(void);
typedef int32_t  (*s32_void_fn)(void);
typedef void     (*void_void_fn)(void);
typedef void     (*void_u32_fn)(uint32_t v);
typedef void     (*void_u32_u32_fn)(uint32_t a, uint32_t b);
typedef void     (*stage1_fn)(const S5MshutStage1Arg *arg);
typedef void     (*stage2_fn)(const S5MshutStage2Arg *arg);

/* Compact 36-byte in-RAM diagnostic state for ring-log & QEMU inspection */
typedef struct {
    uint32_t magic;          /* 0x54485335 ("5SHT") */
    uint32_t close_attempts;
    uint32_t close_ok_count;
    uint32_t last_rc;        /* SHTO_RC_* */
    uint32_t last_reason;    /* raw 0x08AA10FC+0x34 */
    uint32_t last_ev_mask;   /* bitmask of MSHUT events observed */
    uint32_t diag_flags;     /* SHTO_DF_* */
    uint16_t last_mshut_err; /* 0x09048048 error code if ev==8 */
    uint16_t last_vbatt;     /* 10 mV */
    uint16_t last_elapsed_ms;
    uint8_t  last_sw_before; /* bit0=SW0, bit1=SW1, bit2=SW2, bit4=is_open */
    uint8_t  last_sw_after;  /* bit0=SW0, bit1=SW1, bit2=SW2, bit4=is_open */
} ShtoDiagState;

_Static_assert(sizeof(ShtoDiagState) == 36u, "ShtoDiagState ABI size mismatch");

#define SHTO_DIAG_MAGIC             0x54485335u /* "5SHT" */

/* ========================= Plugin State (< 128 B .bss) ========================= */
static const S5SysSvc   *s_sys          = 0;
static const S5HookSvc  *s_hook         = 0;
static const S5UiSvc    *s_ui           = 0;

static S5HookId          s_hk_poff_s4   = S5_HOOK_INVALID_ID;
static S5HookId          s_hk_poff_s6   = S5_HOOK_INVALID_ID;
static poff_save_fn      s_next_poff_s4 = 0;
static poff_save_fn      s_next_poff_s6 = 0;

static volatile uint32_t s_state        = SHTO_ST_ARMED_ALWAYS;
static volatile uint32_t s_active_cb    = 0u;
static volatile uint32_t s_config_ready = 0u;

/* Exported in .bss for QEMU / DevLink telemetry inspection */
ShtoDiagState g_shto_diag;

static const char *const SHTO_MODE_LABELS[SHTO_MODE_COUNT] = {
    "sh.m0",
    "sh.m1",
    "sh.m2",
};

/* ========================= Safe Volatile & Formatting Helpers ========================= */

static inline uint8_t rd_u8(uint32_t va) {
    return *(const volatile uint8_t *)(uintptr_t)va;
}

static inline uint16_t rd_u16(uint32_t va) {
    return *(const volatile uint16_t *)(uintptr_t)va;
}

static inline uint32_t rd_u32(uint32_t va) {
    return *(const volatile uint32_t *)(uintptr_t)va;
}

static inline int32_t rd_s32(uint32_t va) {
    return *(const volatile int32_t *)(uintptr_t)va;
}

static inline void wr_u32(uint32_t va, uint32_t v) {
    *(volatile uint32_t *)(uintptr_t)va = v;
}

static inline void wr_u16(uint32_t va, uint16_t v) {
    *(volatile uint16_t *)(uintptr_t)va = v;
}

static void str_append_hex(char *dst, uint32_t *pos, uint32_t cap, uint32_t v, uint32_t digits) {
    static const char HEX[] = "0123456789ABCDEF";
    for (uint32_t i = 0u; i < digits; ++i) {
        uint32_t shift = (digits - 1u - i) * 4u;
        if (*pos + 1u < cap)
            dst[(*pos)++] = HEX[(v >> shift) & 0xFu];
    }
    if (*pos < cap) dst[*pos] = '\0';
}

/* ========================= Runtime Firmware Fingerprint Check ========================= */

static int is_thumb_bl_at(uint32_t va) {
    uint16_t hw0 = rd_u16(va);
    uint16_t hw1 = rd_u16(va + 2u);
    return (((hw0 & 0xF800u) == 0xF000u) && ((hw1 & 0xD000u) == 0xD000u)) ? 1 : 0;
}

/* Verify MC801 V2.90 instructions at all critical MSHUT & Power-Off sites before hooking */
static int shto_verify_stock_fingerprints(void) {
    if (rd_u16(VA_POFF_S4_MOV_R0_8) != FP_MOVS_R0_8 || !is_thumb_bl_at(VA_POFF_S4_SAVE_BL))
        return 0;
    if (rd_u16(VA_POFF_S6_MOV_R0_8) != FP_MOVS_R0_8 || !is_thumb_bl_at(VA_POFF_S6_SAVE_BL))
        return 0;
    if (rd_u16(VA_PHYS_SW_CHECK_INSN) != FP_PHYS_SW_HW0 || rd_u16(VA_PHYS_SW_CHECK_INSN + 2u) != FP_PHYS_SW_HW1)
        return 0;
    if (rd_u16(VA_MSHUT_INVALID_GET_FN) != FP_INV_GET_HW0 || rd_u16(VA_MSHUT_INVALID_GET_FN + 2u) != FP_INV_GET_HW1)
        return 0;
    if (rd_u16(VA_MSHUT_EMIT_FN) != FP_EMIT_HW0 || rd_u16(VA_MSHUT_EMIT_FN + 2u) != FP_EMIT_HW1)
        return 0;
    if (rd_u16(VA_MSHUT_STAGE1_FN) != FP_STAGE1_HW0 || rd_u16(VA_MSHUT_STAGE1_FN + 2u) != FP_STAGE1_HW1)
        return 0;
    if (rd_u16(VA_MSHUT_STAGE2_FN) != FP_STAGE2_HW0 || rd_u16(VA_MSHUT_STAGE2_FN + 2u) != FP_STAGE2_HW1)
        return 0;
    if (rd_u16(VA_MSHUT_EMERG_STOP_FN) != FP_EMERG_HW0 || rd_u16(VA_MSHUT_EMERG_STOP_FN + 2u) != FP_EMERG_HW1)
        return 0;
    if (rd_u16(VA_MSHUT_EMERG_LEAF_FN) != FP_EMERG_LEAF_HW0 || rd_u16(VA_MSHUT_EMERG_LEAF_FN + 2u) != FP_EMERG_LEAF_HW1)
        return 0;
    return 1;
}

/* ========================= MSHUT Validation & Low-Level Wrappers ========================= */

static int mshut_workers_idle(void) {
    const volatile S5MshutSlot *slots = (const volatile S5MshutSlot *)(uintptr_t)VA_MSHUT_SLOTS_BASE;
    __asm__ volatile("dmb sy" ::: "memory");
    for (uint32_t i = 0u; i < MSHUT_SLOT_COUNT; ++i) {
        if (slots[i].active != 0u)
            return 0;
    }
    return 1;
}

static int mshut_worker_fn_active(uint32_t fn_thumb, uint32_t req_ctx) {
    const volatile S5MshutSlot *slots = (const volatile S5MshutSlot *)(uintptr_t)VA_MSHUT_SLOTS_BASE;
    __asm__ volatile("dmb sy" ::: "memory");
    for (uint32_t i = 0u; i < MSHUT_SLOT_COUNT; ++i) {
        if (slots[i].active != 0u && slots[i].fn == fn_thumb && slots[i].ctx == req_ctx)
            return 1;
    }
    return 0;
}

static int mshut_hw_flags_valid(void) {
    /* Both bit 0 (MotorV=0 off polarity) and bit 1 (PI_OFF polarity) must be set */
    return ((rd_u16(VA_EEP_MSHUT_FLAGS_U16) & 0x0003u) == 0x0003u) ? 1 : 0;
}

/* MSHUT driver health including stock byte +0x01 validity (checked by 0x067B70AC & 0x067AFED0) */
static int mshut_driver_healthy(void) {
    if (rd_u8(VA_MSHUT_LOCKOUT_U8) != 0u)  return 0;
    if (rd_u8(VA_MSHUT_ERR_U8) != 0u)      return 0;
    if (rd_u8(VA_MSHUT_DISABLED_U8) != 0u) return 0;
    if (rd_u8(VA_MSHUT_INVALID_U8) != 0u)  return 0;
    return 1;
}

/* Pure RAM calibration bounds check (safe to call from UI task with zero firmware calls) */
static int mshut_eep_bounds_valid(uint16_t *out_t1, uint16_t *out_dt) {
    uint16_t t1 = rd_u16(VA_EEP_MSHUT_T1_U16);
    uint16_t dt = rd_u16(VA_EEP_MSHUT_DT_U16);
    if (t1 < SHTO_T1_MIN_US || t1 > SHTO_T1_MAX_US)
        return 0;
    if (dt < SHTO_DT_MIN_US || dt > SHTO_DT_MAX_US)
        return 0;
    if (out_t1) *out_t1 = t1;
    if (out_dt) *out_dt = dt;
    return 1;
}

/* Full calibrated timing pair (t1, t2) validation — invoked ONLY on Power-Off path */
static int mshut_read_validated_timing(uint32_t *out_t1, uint32_t *out_t2) {
    uint16_t t1 = 0u, dt = 0u;
    if (!mshut_eep_bounds_valid(&t1, &dt))
        return 0;

    int32_t off = ((s32_void_fn)(uintptr_t)(VA_MSHUT_T2_OFF_FN | 1u))();
    if (off < -4000 || off > 4000)
        return 0;

    int32_t t2 = (int32_t)t1 + (int32_t)dt + 100 + off;
    if (t2 < SHTO_T2_MIN_US || t2 > SHTO_T2_MAX_US)
        return 0;

    if (out_t1) *out_t1 = (uint32_t)t1;
    if (out_t2) *out_t2 = (uint32_t)t2;
    return 1;
}

/* Validate live Power-Off reason allowlist AND physical Power Switch OFF state (0x08CA96AC bit 0 == 0).
 * Returns 0 if safe to proceed, otherwise SHTO_RC_SKIP_REASON or SHTO_RC_SKIP_AUTO_OFF. */
static uint32_t shto_check_power_switch_reason(uint32_t *out_reason) {
    uint32_t reason  = rd_u32(VA_POFF_REASON_U32);
    uint32_t phys_sw = rd_u32(VA_PHYS_PWR_SW_U32);
    if (out_reason) *out_reason = reason;

    if ((reason & POFF_REASON_UNSAFE_MASK) != 0u || (reason & ~POFF_REASON_ALLOWED_MASK) != 0u)
        return SHTO_RC_SKIP_REASON;
    if ((reason & POFF_REASON_SWITCH) == 0u)
        return (reason == POFF_REASON_AUTO_OFF) ? SHTO_RC_SKIP_AUTO_OFF : SHTO_RC_SKIP_REASON;
    /* Corroborate with physical Power Switch bit 0 (0=OFF, 1=ON): rejects non-switch reason=3
     * (0x0684329A / 0x06843DC4) and switch-flipped-back-ON reversal! */
    if ((phys_sw & PHYS_PWR_SW_ON_BIT) != 0u)
        return SHTO_RC_SKIP_AUTO_OFF;
    return 0u;
}

static int shto_battery_safe(uint16_t *out_vbatt) {
    uint16_t body_adc = rd_u16(VA_BATT_ADC_U16);
    uint16_t grip_adc = rd_u16(VA_GRIP_BATT_ADC_U16);
    uint16_t ac_adc   = rd_u16(VA_AC_DC_ADC_U16);
    uint32_t low_batt = ((u32_void_fn)(uintptr_t)(VA_LOW_BATT_GET_FN | 1u))();
    if (low_batt != 0u) {
        if (out_vbatt) *out_vbatt = body_adc;
        return 0;
    }
    /* External AC/DC coupler present (0x062A9218 > 963) powers camera even when body slot is empty */
    if (ac_adc >= SHTO_AC_DC_MIN_ADC && ac_adc <= SHTO_MAX_VBATT_10MV) {
        if (out_vbatt) *out_vbatt = ac_adc;
        return 1;
    }
    /* Use body battery ADC, or grip battery ADC if grip is healthy when body slot is low/empty */
    uint16_t vbatt = body_adc;
    if (grip_adc >= SHTO_MIN_VBATT_10MV && grip_adc <= SHTO_MAX_VBATT_10MV &&
        (vbatt < SHTO_MIN_VBATT_10MV || (vbatt <= SHTO_MAX_VBATT_10MV && grip_adc > vbatt))) {
        vbatt = grip_adc;
    }
    if (out_vbatt) *out_vbatt = vbatt;
    if (vbatt < SHTO_MIN_VBATT_10MV || vbatt > SHTO_MAX_VBATT_10MV)
        return 0;
    return 1;
}

/* Hard electrical fail-safe (normal post-close path): MG0/MG1=OFF, Motor=OFF, MotorV=0, PI=OFF */
static void mshut_force_all_outputs_off(void) {
    ((void_void_fn)(uintptr_t)(VA_MSHUT_MG_ALL_OFF_FN | 1u))();
    ((void_void_fn)(uintptr_t)(VA_MSHUT_MOTOR_OFF_FN  | 1u))();
    ((void_u32_fn) (uintptr_t)(VA_MSHUT_MOTOR_V_FN    | 1u))(0u);
    ((void_void_fn)(uintptr_t)(VA_MSHUT_PI_OFF_FN     | 1u))();
}

/* Lockout-independent direct HW leaf cutoff (bypasses 0x08AB0F8F lockout checks!):
 * guarantees MG0/MG1, timer4, Motor(5 + Coast), SW0/1/2 IRQs, PI LED, MotorV=0, and
 * shutter power rail (0x7F081C08) are ALL driven OFF even after 0x067B0A18 set lockout=1. */
static void mshut_force_hw_leaves_off(void) {
    ((void_u32_u32_fn)(uintptr_t)(VA_MSHUT_MG_HW_FN        | 1u))(2u, 0u);
    ((void_void_fn)   (uintptr_t)(VA_MSHUT_EMERG_LEAF_FN   | 1u))();
    ((void_u32_fn)    (uintptr_t)(VA_MSHUT_MOTOR_HW_FN     | 1u))(2u);
    ((void_void_fn)   (uintptr_t)(VA_MSHUT_MOTORV_LO_A_FN  | 1u))();
    ((void_void_fn)   (uintptr_t)(VA_MSHUT_MOTORV_LO_B_FN  | 1u))();
}

/* Fault / timeout / deinit emergency abort:
 *   1. Cut outputs while lockout==0, then call stock 0x067B0A18 (emergency stop + lockout=1).
 *   2. Bounded drain (<= 200 ms) for any active workers on sibling cores to wind down.
 *   3. Execute lockout-independent direct HW leaf cutoff AFTER drain so a worker that passed
 *      its lockout check pre-abort cannot leave any coil, motor, or PI LED energized. */
static void mshut_emergency_abort(void) {
    mshut_force_all_outputs_off();
    ((void_void_fn)(uintptr_t)(VA_MSHUT_EMERG_STOP_FN | 1u))();
    g_shto_diag.diag_flags |= SHTO_DF_EMERG_STOP;

    for (uint32_t waited = 0u; waited < SHTO_ABORT_DRAIN_MS; waited += SHTO_POLL_STEP_MS) {
        if (mshut_workers_idle())
            break;
        s_sys->yield_ms(SHTO_POLL_STEP_MS);
    }

    mshut_force_hw_leaves_off();
    if (!mshut_workers_idle())
        g_shto_diag.diag_flags |= SHTO_DF_WORKERS_ACTIVE_EXIT;
}

/* Sample live SW0/SW1/SW2 + home/open with monotonic-tick verification (>= 2 ms PI warmup) */
static uint8_t mshut_sample_switches(uint32_t *out_is_open, int *out_valid) {
    uint32_t t0 = rd_u32(VA_RTOS_TICK_MS_U32);
    ((void_void_fn)(uintptr_t)(VA_MSHUT_PI_ON_FN | 1u))();

    uint32_t elapsed = 0u;
    for (uint32_t tries = 0u; tries < SHTO_PI_MAX_RETRIES; ++tries) {
        s_sys->yield_ms(SHTO_PI_WARMUP_MS);
        elapsed = (uint32_t)(rd_u32(VA_RTOS_TICK_MS_U32) - t0);
        if (elapsed >= SHTO_PI_MIN_ELAPSED_MS && elapsed < 1000u)
            break;
    }

    if (elapsed < SHTO_PI_MIN_ELAPSED_MS || elapsed >= 1000u) {
        /* Delay service did not advance monotonic clock >= 2 ms: fail closed & cut PI LED! */
        ((void_void_fn)(uintptr_t)(VA_MSHUT_PI_OFF_FN | 1u))();
        if (out_is_open) *out_is_open = 0u;
        if (out_valid)   *out_valid   = 0;
        return 0u;
    }

    uint32_t is_open = ((u32_void_fn)(uintptr_t)(VA_MSHUT_IS_OPEN_FN | 1u))();
    uint32_t sw0     = ((u32_void_fn)(uintptr_t)(VA_MSHUT_SW0_FN     | 1u))();
    uint32_t sw1     = ((u32_void_fn)(uintptr_t)(VA_MSHUT_SW1_FN     | 1u))();
    uint32_t sw2     = ((u32_void_fn)(uintptr_t)(VA_MSHUT_SW2_FN     | 1u))();

    ((void_void_fn)(uintptr_t)(VA_MSHUT_PI_OFF_FN | 1u))();

    if (out_is_open) *out_is_open = is_open ? 1u : 0u;
    if (out_valid)   *out_valid   = 1;
    uint8_t bits = 0u;
    if (sw0)     bits |= 0x01u;
    if (sw1)     bits |= 0x02u;
    if (sw2)     bits |= 0x04u;
    if (is_open) bits |= 0x10u;
    return bits;
}

static void shto_log_diag(void) {
    if (!S5_SYS_LOG_ENABLED(s_sys) || !s_sys->log_str) return;
    char buf[96];
    uint32_t pos = 0u;
    buf[0] = '\0';
    s5_str_append(buf, &pos, sizeof(buf), "[shutoff] rc=");
    s5_str_append_u32(buf, &pos, sizeof(buf), g_shto_diag.last_rc);
    s5_str_append(buf, &pos, sizeof(buf), " rsn=0x");
    str_append_hex(buf, &pos, sizeof(buf), g_shto_diag.last_reason, 3u);
    s5_str_append(buf, &pos, sizeof(buf), " vb=");
    s5_str_append_u32(buf, &pos, sizeof(buf), (uint32_t)g_shto_diag.last_vbatt);
    s5_str_append(buf, &pos, sizeof(buf), " ev=0x");
    str_append_hex(buf, &pos, sizeof(buf), g_shto_diag.last_ev_mask, 3u);
    s5_str_append(buf, &pos, sizeof(buf), " sw=");
    str_append_hex(buf, &pos, sizeof(buf), (uint32_t)g_shto_diag.last_sw_before, 2u);
    s5_str_append(buf, &pos, sizeof(buf), "->");
    str_append_hex(buf, &pos, sizeof(buf), (uint32_t)g_shto_diag.last_sw_after, 2u);
    s5_str_append(buf, &pos, sizeof(buf), " fl=0x");
    str_append_hex(buf, &pos, sizeof(buf), g_shto_diag.diag_flags, 2u);
    s5_str_append(buf, &pos, sizeof(buf), "\n");
    s_sys->log_str(buf);
}

/* ========================= Power-Off Shutter Close Engine ========================= */

static void shto_run_power_off_close(void) {
    if (!s_sys)
        return;

    /* Fast-path check before touching any hardware or mutating state */
    uint32_t init_st = s_state;
    if (init_st != SHTO_ST_ARMED_ONCE && init_st != SHTO_ST_ARMED_ALWAYS)
        return;

    uint32_t reason = 0u;
    uint16_t vbatt  = rd_u16(VA_BATT_ADC_U16);

    /* Guard 1 & 2 BEFORE consuming ARMED:
     *   - Reject unsafe/unknown bits, pure Auto-Sleep (0x02), or non-switch reason=3 with
     *     physical switch STILL ON (0x08CA96AC bit 0 == 1) WITHOUT consuming ARMED. */
    uint32_t sw_rc = shto_check_power_switch_reason(&reason);
    if (sw_rc != 0u) {
        g_shto_diag.last_reason = reason;
        g_shto_diag.last_vbatt  = vbatt;
        g_shto_diag.last_rc     = sw_rc;
        shto_log_diag();
        return;
    }

    /* Atomically claim exclusive ownership: ARMED_* -> RUNNING_* (blocks S4/S6 double-fire & UI races) */
    uint32_t claimed_st = SHTO_ST_OFF;
    uint32_t running_st = SHTO_ST_OFF;
    for (uint32_t tries = 0u; tries < SHTO_CAS_MAX_RETRIES; ++tries) {
        uint32_t cur = s_state;
        if (cur == SHTO_ST_ARMED_ONCE) {
            if (__sync_bool_compare_and_swap(&s_state, cur, SHTO_ST_RUNNING_ONCE)) {
                claimed_st = SHTO_ST_ARMED_ONCE;
                running_st = SHTO_ST_RUNNING_ONCE;
                break;
            }
        } else if (cur == SHTO_ST_ARMED_ALWAYS) {
            if (__sync_bool_compare_and_swap(&s_state, cur, SHTO_ST_RUNNING_ALWAYS)) {
                claimed_st = SHTO_ST_ARMED_ALWAYS;
                running_st = SHTO_ST_RUNNING_ALWAYS;
                break;
            }
        } else {
            return;
        }
    }
    if (claimed_st == SHTO_ST_OFF)
        return;

    uint32_t t_start = rd_u32(VA_RTOS_TICK_MS_U32);
    g_shto_diag.close_attempts++;
    g_shto_diag.last_reason     = reason;
    g_shto_diag.last_vbatt      = vbatt;
    g_shto_diag.last_ev_mask    = 0u;
    g_shto_diag.diag_flags      = 0u;
    g_shto_diag.last_mshut_err  = 0u;
    g_shto_diag.last_elapsed_ms = 0u;
    g_shto_diag.last_sw_before  = 0u;
    g_shto_diag.last_sw_after   = 0u;

    /* Guard 3: Strict battery telemetry plausibility & low-battery check (6.80 V..12.00 V) */
    if (!shto_battery_safe(&vbatt)) {
        g_shto_diag.last_vbatt = vbatt;
        g_shto_diag.last_rc    = SHTO_RC_SKIP_LOW_BATT;
        goto finish;
    }

    /* Guard 4: Real Shutter HW active, polarity flags valid, & full calibrated timing valid */
    if (rd_u16(VA_EEP_MSHUT_SIM_U16) != 0u) {
        g_shto_diag.last_rc = SHTO_RC_SKIP_HW_SIM;
        goto finish;
    }
    uint32_t cal_t1 = 0u, cal_t2 = 0u;
    if (!mshut_hw_flags_valid() || !mshut_read_validated_timing(&cal_t1, &cal_t2)) {
        g_shto_diag.last_rc = SHTO_RC_SKIP_HW_FAULT;
        goto finish;
    }

    /* Guard 5: MSHUT Driver Health (including stock byte +0x01 validity) & Idle State */
    if (!mshut_driver_healthy()) {
        g_shto_diag.last_rc = SHTO_RC_SKIP_HW_FAULT;
        goto finish;
    }
    if (rd_s32(VA_MSHUT_STAGE_S32) != 0 || !mshut_workers_idle()) {
        g_shto_diag.last_rc = SHTO_RC_SKIP_BUSY;
        goto finish;
    }

    /* Guard 6: Confirm physical shutter is strictly at Home/OPEN (SW0=0, SW1=0, SW2=1) */
    uint32_t open_before = 0u;
    int      sw_ok       = 0;
    uint8_t  sw_before   = mshut_sample_switches(&open_before, &sw_ok);
    g_shto_diag.last_sw_before = sw_before;
    if (!sw_ok) {
        g_shto_diag.last_rc = SHTO_RC_SKIP_HW_FAULT;
        goto finish;
    }
    if (open_before == 0u && (sw_before & 0x07u) == 0x00u && rd_u8(VA_MSHUT_INVALID_U8) == 0u) {
        g_shto_diag.last_rc = SHTO_RC_SKIP_ALREADY_CLOSED;
        goto finish;
    }
    if (open_before == 0u || (sw_before & 0x07u) != 0x04u) {
        /* Indeterminate / jammed switch pattern (SW0 or SW1 asserted) -> refuse actuation */
        g_shto_diag.last_rc = SHTO_RC_SKIP_HW_FAULT;
        goto finish;
    }

    /* Revalidate ALL live safety conditions right after 3 ms PI warmup BEFORE starting Stage 1 */
    if (s_state == SHTO_ST_DEINIT) {
        g_shto_diag.diag_flags |= SHTO_DF_DEINIT_ABORT;
        g_shto_diag.last_rc     = SHTO_RC_ERR_MSHUT;
        goto finish;
    }
    uint32_t live_sw_rc = shto_check_power_switch_reason(&reason);
    if (live_sw_rc != 0u) {
        g_shto_diag.last_reason = reason;
        g_shto_diag.last_rc     = live_sw_rc;
        /* Switch flipped back ON during pre-actuation warmup: preserve ARMED for next real power-off */
        if (live_sw_rc == SHTO_RC_SKIP_AUTO_OFF) {
            shto_log_diag();
            (void)__sync_bool_compare_and_swap(&s_state, running_st, claimed_st);
            return;
        }
        goto finish;
    }
    if (!shto_battery_safe(&vbatt)) {
        g_shto_diag.last_vbatt = vbatt;
        g_shto_diag.last_rc    = SHTO_RC_SKIP_LOW_BATT;
        goto finish;
    }
    if (!mshut_driver_healthy()) {
        g_shto_diag.last_rc = SHTO_RC_SKIP_HW_FAULT;
        goto finish;
    }
    if (rd_s32(VA_MSHUT_STAGE_S32) != 0 || !mshut_workers_idle()) {
        g_shto_diag.last_rc = SHTO_RC_SKIP_BUSY;
        goto finish;
    }

    /* Clear stock MSHUT event buffer ONCE while all workers are idle.
     * Pass cb_thumb = 0 (NULL) to Stage 1: stock 0x0657A516 writes ev_type/err to
     * 0x09048040/0x09048048 and safely skips indirect branch when cb==NULL! */
    wr_u32(VA_MSHUT_EV_TYPE_U32, SHTO_EV_SENTINEL);
    wr_u16(VA_MSHUT_EV_ERR_U16, 0u);
    __asm__ volatile("dmb sy" ::: "memory");

    S5MshutStage1Arg arg1;
    arg1.mode        = 0u;
    arg1.cb_thumb    = 0u; /* ZERO plugin function pointers stored in firmware RAM! */
    arg1.actuate_hw  = 1u;
    arg1.skip_bounce = 1u;
    arg1.efcs_pre    = 1u;
    arg1.pad         = 0u;

    ((stage1_fn)(uintptr_t)(VA_MSHUT_STAGE1_FN | 1u))(&arg1);
    __asm__ volatile("dmb sy" ::: "memory");

    /* Verify stock Stage 1 actually accepted our request */
    if (rd_s32(VA_MSHUT_STAGE_S32) < 1 || rd_u8(VA_MSHUT_ERR_U8) != 0u) {
        mshut_emergency_abort();
        g_shto_diag.last_rc = SHTO_RC_ERR_MSHUT;
        goto finish;
    }

    /* Track Worker 3 (0x067B020B) by unique per-request req_ctx (0x08AB0EB4+0x28).
     * If Worker 3 ALREADY completed & retired before Stage 1 returned (active==0 or slot reused),
     * w3_slot stays -1 and w3_early_done=1 handles it cleanly without timing out! */
    uint32_t req_ctx = rd_u32(VA_MSHUT_CTX_U32);
    const volatile S5MshutSlot *slots = (const volatile S5MshutSlot *)(uintptr_t)VA_MSHUT_SLOTS_BASE;
    int32_t w3_slot       = -1;
    int     w3_early_done = 1;
    for (uint32_t i = 0u; i < MSHUT_SLOT_COUNT; ++i) {
        if (slots[i].active != 0u && slots[i].fn == VA_MSHUT_W3_FN && slots[i].ctx == req_ctx) {
            w3_slot       = (int32_t)i;
            w3_early_done = 0;
            break;
        }
    }

    /* Synchronous bounded polling loop:
     *   - Latches Stage 1 readiness via ev==3 OR Worker 3 retirement (including early retirement!)
     *   - Waits until Worker 2 (0x067B013D, motor brake/coast + ev=1) is ALSO idle before Stage 2
     *     so motor braking completes cleanly and W2 cannot overwrite a post-Stage-2 ev=8.
     *   - Revalidates DEINIT & driver health right before Stage 2.
     *   - Note on ev==5 (stock 0x067B0318 W4 + 0x0657A94E SW0 ISR): with efcs_pre=1, W3 drops front
     *     curtain MG0 during Stage 1 (0x067B0298), so SW0 falls and W4 emits ev=5 BEFORE Stage 2;
     *     Stage 2 S2W1 (0x067B03CF) drops rear curtain MG1 with zero 0x0657A516 calls. Completion
     *     therefore requires >= 1 poll step post-Stage-2 AND all MSHUT worker slots idle (confirming
     *     W1..W4 and S2W1 have all retired), followed by settle + physical SW0/SW1/SW2 verification. */
    uint32_t ev_mask       = 0u;
    uint32_t post_s2_polls = 0u;
    uint32_t cas_retries   = 0u;
    uint16_t mshut_err     = 0u;
    uint32_t waited_ms     = 0u;
    int      s1_w3_done    = w3_early_done;
    int      s1_ev3_seen   = 0;
    int      stage2_issued = 0;
    int      done          = 0;
    int      had_err       = 0;

    while (waited_ms < SHTO_TIMEOUT_MS) {
        uint32_t now = rd_u32(VA_RTOS_TICK_MS_U32);
        if ((uint32_t)(now - t_start) >= SHTO_TIMEOUT_MS)
            break;
        if (s_state == SHTO_ST_DEINIT) {
            g_shto_diag.diag_flags |= SHTO_DF_DEINIT_ABORT;
            had_err = 1;
            break;
        }

        __asm__ volatile("dmb sy" ::: "memory");
        uint32_t ev = rd_u32(VA_MSHUT_EV_TYPE_U32);
        if (ev < 16u)
            ev_mask |= (1u << ev);

        if (ev == 8u || !mshut_driver_healthy()) {
            if (ev == 8u)
                mshut_err = rd_u16(VA_MSHUT_EV_ERR_U16);
            had_err = 1;
            break;
        }

        if (!stage2_issued) {
            if (ev == 3u) {
                s1_ev3_seen = 1;
                s1_w3_done  = 1;
            } else if (w3_slot >= 0) {
                const volatile S5MshutSlot *s3 = &slots[(uint32_t)w3_slot];
                if (s3->active == 0u || s3->fn != VA_MSHUT_W3_FN || s3->ctx != req_ctx)
                    s1_w3_done = 1;
            }

            if (s1_w3_done && !mshut_worker_fn_active(VA_MSHUT_W2_FN, req_ctx)) {
                /* Unconditional atomic CAS (even when ev == SENTINEL) proves no concurrent ev==8
                 * arrived between the ev read and Worker 2 retirement! */
                if (!__sync_bool_compare_and_swap((volatile uint32_t *)(uintptr_t)VA_MSHUT_EV_TYPE_U32,
                                                  ev, SHTO_EV_SENTINEL)) {
                    if (++cas_retries > SHTO_CAS_MAX_RETRIES) {
                        had_err = 1;
                        break;
                    }
                    continue;
                }
                __asm__ volatile("dmb sy" ::: "memory");

                /* Recheck DEINIT & driver health right before Stage 2 (do NOT recheck battery ADC
                 * here: transient voltage sag under Stage 1 charge-motor load must not abort halfway
                 * via simultaneous MG0+MG1 release when Stage 2 timed release draws zero motor current). */
                if (s_state == SHTO_ST_DEINIT) {
                    g_shto_diag.diag_flags |= SHTO_DF_DEINIT_ABORT;
                    had_err = 1;
                    break;
                }
                if (!mshut_driver_healthy()) {
                    had_err = 1;
                    break;
                }
                if (!s1_ev3_seen) {
                    ev_mask |= (1u << 3u);
                    g_shto_diag.diag_flags |= SHTO_DF_S1_W3_FALLBACK;
                }

                S5MshutStage2Arg arg2;
                arg2.w0         = 0u;
                arg2.t1_us      = cal_t1;
                arg2.t2_us      = cal_t2;
                arg2.mode       = 2u; /* Release MG0 then MG1 -> rear curtain closes over sensor */
                arg2.w4         = 0u;
                arg2.actuate_hw = 1u;
                arg2.flag_15    = 1u;
                arg2.flag_16    = 0u;
                arg2.pad        = 0u;

                ((stage2_fn)(uintptr_t)(VA_MSHUT_STAGE2_FN | 1u))(&arg2);
                __asm__ volatile("dmb sy" ::: "memory");

                if (rd_s32(VA_MSHUT_STAGE_S32) < 2 || !mshut_driver_healthy()) {
                    had_err = 1;
                    break;
                }
                stage2_issued = 1;
                post_s2_polls = 0u;

                /* Always yield at least one poll interval before testing completion */
                s_sys->yield_ms(SHTO_POLL_STEP_MS);
                waited_ms += SHTO_POLL_STEP_MS;
                continue;
            }
        } else {
            post_s2_polls++;
            if (post_s2_polls >= 1u && mshut_workers_idle()) {
                done = 1;
                break;
            }
        }

        s_sys->yield_ms(SHTO_POLL_STEP_MS);
        waited_ms += SHTO_POLL_STEP_MS;
    }

    /* Brief mechanical curtain settle before final coil/switch verification */
    if (done && !had_err)
        s_sys->yield_ms(SHTO_SETTLE_MS);

    /* Final post-retirement error & DEINIT check (catches late ev=8 or unload during settle) */
    __asm__ volatile("dmb sy" ::: "memory");
    uint32_t final_ev = rd_u32(VA_MSHUT_EV_TYPE_U32);
    if (final_ev < 16u)
        ev_mask |= (1u << final_ev);
    if (s_state == SHTO_ST_DEINIT) {
        g_shto_diag.diag_flags |= SHTO_DF_DEINIT_ABORT;
        had_err = 1;
    }
    if (final_ev == 8u || !mshut_driver_healthy()) {
        if (final_ev == 8u && mshut_err == 0u)
            mshut_err = rd_u16(VA_MSHUT_EV_ERR_U16);
        had_err = 1;
    }

    uint32_t open_after = 0u;
    uint8_t  sw_after   = 0u;
    int      sw_after_ok = 0;
    if (had_err || !done) {
        /* Fault/timeout/deinit: engage 0x067B0A18 lockout, bounded drain, lockout-independent
         * HW leaf cutoff; NEVER re-energize PI LED via mshut_sample_switches() on fault! */
        mshut_emergency_abort();
    } else {
        /* Hard electrical shutoff, then sample physical switches (strictly SW0=0, SW1=0, SW2=0) */
        mshut_force_all_outputs_off();
        sw_after = mshut_sample_switches(&open_after, &sw_after_ok);
        if (!sw_after_ok || rd_u8(VA_MSHUT_INVALID_U8) != 0u) {
            had_err = 1;
            mshut_emergency_abort();
        }
    }

    g_shto_diag.last_sw_after  = sw_after;
    g_shto_diag.last_ev_mask   = ev_mask;
    g_shto_diag.last_mshut_err = mshut_err;

    uint32_t t_end   = rd_u32(VA_RTOS_TICK_MS_U32);
    uint32_t elapsed = (uint32_t)(t_end - t_start);
    if (elapsed > 60000u) elapsed = waited_ms;
    g_shto_diag.last_elapsed_ms = (uint16_t)((elapsed > 65535u) ? 65535u : elapsed);

    if (had_err) {
        g_shto_diag.last_rc = SHTO_RC_ERR_MSHUT;
    } else if (!done) {
        g_shto_diag.last_rc = SHTO_RC_ERR_TIMEOUT;
    } else if (open_after != 0u || (sw_after & 0x07u) != 0x00u) {
        g_shto_diag.last_rc = SHTO_RC_ERR_STILL_OPEN;
    } else {
        g_shto_diag.last_rc = SHTO_RC_CLOSED_OK;
        g_shto_diag.close_ok_count++;
    }

finish:
    shto_log_diag();
    /* Atomically release RUNNING_* -> OFF (for ONCE) or DONE_ALWAYS (for ALWAYS, blocking S4/S6
     * double-fire while keeping UI/KV mode = ALWAYS). Preserves SHTO_ST_DEINIT if deinit occurred. */
    uint32_t done_st = (claimed_st == SHTO_ST_ARMED_ALWAYS) ? SHTO_ST_DONE_ALWAYS : SHTO_ST_OFF;
    (void)__sync_bool_compare_and_swap(&s_state, running_st, done_st);
}

/* M1 + M3 + M5 fix:
 *   - Run shutter close under s_active_cb, then read *next_slot AFTER close finishes
 *     (never caching a stale chained pointer across ~650 ms), then drop s_active_cb.
 *   - Naked Thumb wrappers below preserve all 4 AAPCS argument registers (r0..r3) and
 *     tail-branch (`bx ip`) directly to `next` with ZERO plugin stack frame remaining! */
static poff_save_fn __attribute__((noinline))
hook_poff_prepare(volatile poff_save_fn *next_slot) {
    __sync_add_and_fetch(&s_active_cb, 1u);
    __asm__ volatile("dmb sy" ::: "memory");
    uint32_t st = s_state;
    if (st == SHTO_ST_ARMED_ONCE || st == SHTO_ST_ARMED_ALWAYS)
        shto_run_power_off_close();
    __asm__ volatile("dmb sy" ::: "memory");
    poff_save_fn next = *next_slot;
    if (!next)
        next = (poff_save_fn)(uintptr_t)(VA_POFF_SAVE_TARGET | 1u);
    __asm__ volatile("dmb sy" ::: "memory");
    __sync_sub_and_fetch(&s_active_cb, 1u);
    return next;
}

static poff_save_fn __attribute__((noinline, noclone, used))
hook_poff_prepare_s4(void) {
    return hook_poff_prepare(&s_next_poff_s4);
}

static poff_save_fn __attribute__((noinline, noclone, used))
hook_poff_prepare_s6(void) {
    return hook_poff_prepare(&s_next_poff_s6);
}

static void __attribute__((naked)) hook_poff_s4(void) {
    __asm__ volatile(
        "push {r0, r1, r2, r3, r4, lr}\n\t"
        "bl   hook_poff_prepare_s4\n\t"
        "mov  ip, r0\n\t"
        "pop  {r0, r1, r2, r3, r4, lr}\n\t"
        "bx   ip\n\t"
    );
}

static void __attribute__((naked)) hook_poff_s6(void) {
    __asm__ volatile(
        "push {r0, r1, r2, r3, r4, lr}\n\t"
        "bl   hook_poff_prepare_s6\n\t"
        "mov  ip, r0\n\t"
        "pop  {r0, r1, r2, r3, r4, lr}\n\t"
        "bx   ip\n\t"
    );
}

/* ========================= Hook & Lifecycle Management ========================= */

/* Init-failure rollback helper ONLY (called if S6 hook fails after S4 succeeded) */
static void shto_rollback_init_hooks(void) {
    if (!s_hook) return;
    int removed = 0;
    if (s_hk_poff_s4 != S5_HOOK_INVALID_ID) {
        (void)s_hook->hook_remove(s_hk_poff_s4);
        s_hk_poff_s4 = S5_HOOK_INVALID_ID;
        removed = 1;
    }
    if (s_hk_poff_s6 != S5_HOOK_INVALID_ID) {
        (void)s_hook->hook_remove(s_hk_poff_s6);
        s_hk_poff_s6 = S5_HOOK_INVALID_ID;
        removed = 1;
    }
    if (removed && s_sys && s_sys->yield_ms) {
        s_sys->yield_ms(SHTO_INIT_ROLLBACK_MS);
        for (uint32_t w = 0u; w < SHTO_DEINIT_DRAIN_MS && s_active_cb != 0u; w += SHTO_POLL_STEP_MS)
            s_sys->yield_ms(SHTO_POLL_STEP_MS);
    }
}

/* Hot-unload & warm-reboot dram_sleep teardown (pure RAM, ZERO SD I/O!):
 *   - s5_plugin_mgr already removed owner hooks + 40 ms settle BEFORE invoking deinit:
 *     never call hook_remove() here (prevents reused-node deletion races).
 *   - Keep s_next_poff_s4/s6 intact until drain finishes so any in-flight hook still
 *     tail-calls the exact downstream chained plugin instead of skipping it! */
static void shto_on_deinit(void) {
    /* Latch DEINIT permanently so no new close can start and any in-flight close aborts */
    (void)__sync_lock_test_and_set(&s_state, SHTO_ST_DEINIT);
    __asm__ volatile("dmb sy" ::: "memory");

    s_hk_poff_s4 = S5_HOOK_INVALID_ID;
    s_hk_poff_s6 = S5_HOOK_INVALID_ID;

    /* Cooperatively drain any in-flight hook_poff_prepare execution.
     * In dram_sleep (0x0644F9BE), s_active_cb is already 0 -> returns immediately without yielding! */
    int had_active = 0;
    for (uint32_t waited = 0u; waited < SHTO_DEINIT_DRAIN_MS; waited += SHTO_POLL_STEP_MS) {
        __asm__ volatile("dmb sy" ::: "memory");
        if (s_active_cb == 0u)
            break;
        had_active = 1;
        if (s_sys && s_sys->yield_ms)
            s_sys->yield_ms(SHTO_POLL_STEP_MS);
        else
            __asm__ volatile("yield" ::: "memory");
    }

    if (had_active && s_sys && s_sys->yield_ms)
        s_sys->yield_ms(SHTO_DEINIT_TAIL_GRACE_MS);
}

/* ========================= Declarative Luminol UI Callbacks ========================= */

static int32_t shto_get_mode(void *ctx) {
    (void)ctx;
    uint32_t st = s_state;
    if (st == SHTO_ST_ARMED_ALWAYS || st == SHTO_ST_RUNNING_ALWAYS || st == SHTO_ST_DONE_ALWAYS)
        return SHTO_MODE_ALWAYS;
    if (st == SHTO_ST_ARMED_ONCE || st == SHTO_ST_RUNNING_ONCE)
        return SHTO_MODE_ONCE;
    return SHTO_MODE_OFF;
}

static void shto_set_mode(void *ctx, int32_t v) {
    (void)ctx;
    __asm__ volatile("dmb sy" ::: "memory");
    int cfg_ready = (s_config_ready != 0u) ? 1 : 0;
    int ui_open   = (s_ui && s_ui->is_open()) ? 1 : 0;

    if (v < SHTO_MODE_OFF || v >= (int32_t)SHTO_MODE_COUNT)
        v = SHTO_MODE_OFF;

    if (!cfg_ready) {
        /* Boot / hot-load KV replay: ONLY persistent ALWAYS mode may arm automatically;
         * never re-arm one-shot ONCE from stale KV! */
        if (v != SHTO_MODE_ALWAYS)
            v = SHTO_MODE_OFF;
    } else if (!ui_open) {
        /* Never allow non-UI callers after boot to arm shutter close */
        v = SHTO_MODE_OFF;
    }

    uint32_t target_st = SHTO_ST_OFF;
    if (v == SHTO_MODE_ONCE)
        target_st = SHTO_ST_ARMED_ONCE;
    else if (v == SHTO_MODE_ALWAYS)
        target_st = SHTO_ST_ARMED_ALWAYS;

    int changed = 0;
    for (uint32_t tries = 0u; tries < SHTO_CAS_MAX_RETRIES; ++tries) {
        uint32_t cur = s_state;
        if (cur == SHTO_ST_RUNNING_ONCE || cur == SHTO_ST_RUNNING_ALWAYS || cur == SHTO_ST_DEINIT)
            break;
        if (cur == target_st)
            break;
        if (__sync_bool_compare_and_swap(&s_state, cur, target_st)) {
            changed = 1;
            break;
        }
    }

    if (s_ui && cfg_ready && ui_open) {
        s_ui->invalidate();
        if (changed) {
            static const char *const k_toast[SHTO_MODE_COUNT] = {
                "sh.t0", "sh.t1", "sh.t2",
            };
            s_ui->toast(k_toast[v], (v == SHTO_MODE_OFF) ? 1200u : 1500u);
        }
    }
}

static void shto_fmt_armed_state(void *ctx, char *buf, uint32_t max_len) {
    (void)ctx;
    uint32_t pos = 0u;
    if (max_len < 4u) return;
    buf[0] = '\0';
    uint32_t st = s_state;
    const char *key;
    if (st == SHTO_ST_ARMED_ALWAYS || st == SHTO_ST_RUNNING_ALWAYS || st == SHTO_ST_DONE_ALWAYS)
        key = "sh.s2";
    else if (st == SHTO_ST_ARMED_ONCE || st == SHTO_ST_RUNNING_ONCE)
        key = "sh.s1";
    else
        key = "sh.s0";
    s5_str_append(buf, &pos, max_len, S5_UI_TR(s_ui, key));
}

/* Pure RAM hardware snapshot (zero firmware function calls during UI hash/render!) */
static void shto_fmt_hw_health(void *ctx, char *buf, uint32_t max_len) {
    (void)ctx;
    uint32_t pos = 0u;
    if (max_len < 8u) return;
    buf[0] = '\0';

    uint16_t vbatt = rd_u16(VA_BATT_ADC_U16);
    int vbatt_plausible = (vbatt >= SHTO_ADC_VALID_MIN_10MV && vbatt <= SHTO_MAX_VBATT_10MV) ? 1 : 0;
    if (vbatt_plausible) {
        uint32_t v_int  = (uint32_t)vbatt / 100u;
        uint32_t v_frac = (uint32_t)vbatt % 100u;
        s5_str_append_u32(buf, &pos, max_len, v_int);
        s5_str_append(buf, &pos, max_len, ".");
        if (v_frac < 10u) s5_str_append(buf, &pos, max_len, "0");
        s5_str_append_u32(buf, &pos, max_len, v_frac);
        s5_str_append(buf, &pos, max_len, "V ");
    }

    const char *key;
    if (rd_u16(VA_EEP_MSHUT_SIM_U16) != 0u) {
        key = "sh.h0";
    } else if (rd_u8(VA_MSHUT_LOCKOUT_U8) != 0u) {
        key = "sh.h1";
    } else if (rd_u8(VA_MSHUT_ERR_U8) != 0u ||
               rd_u8(VA_MSHUT_DISABLED_U8) != 0u ||
               rd_u8(VA_MSHUT_INVALID_U8) != 0u) {
        key = "sh.h2";
    } else if (!mshut_hw_flags_valid() || !mshut_eep_bounds_valid(0, 0)) {
        key = "sh.h3";
    } else if (!vbatt_plausible) {
        key = "sh.h4";
    } else if (rd_u8(VA_LOW_BATT_FLAG_U8) != 0u || vbatt < SHTO_MIN_VBATT_10MV) {
        key = "sh.h5";
    } else if (rd_s32(VA_MSHUT_STAGE_S32) != 0 || !mshut_workers_idle()) {
        key = "sh.h6";
    } else {
        key = "sh.h7";
    }
    s5_str_append(buf, &pos, max_len, S5_UI_TR(s_ui, key));
}

/* ========================= Plugin Entrypoint (Native ABI v3) ========================= */

static int shto_on_register(const S5PluginCtx *ctx) {
    if (!ctx || ctx->abi_major != S5_PLUGIN_ABI_MAJOR || !ctx->query_service)
        return -1;
    s_sys  = (const S5SysSvc  *)ctx->query_service(S5_SVC_SYS,  1u);
    s_hook = (const S5HookSvc *)ctx->query_service(S5_SVC_HOOK, 1u);
    s_ui   = (const S5UiSvc   *)ctx->query_service(S5_SVC_UI,   1u);
    if (!s_sys || !s_hook || !s_ui ||
        s_ui->struct_size < (uint32_t)(offsetof(S5UiSvc, close) + sizeof(s_ui->close)))
        return -1;

    /* Fail-closed runtime fingerprint check: verify exact MC801 V2.90 code before touching anything */
    if (!shto_verify_stock_fingerprints())
        return -3;

    (void)S5_UI_REG_TR(s_ui, k_shutoff_tr);

    s_hk_poff_s4   = S5_HOOK_INVALID_ID;
    s_hk_poff_s6   = S5_HOOK_INVALID_ID;
    s_next_poff_s4 = 0;
    s_next_poff_s6 = 0;
    s_state        = SHTO_ST_ARMED_ALWAYS;
    s_active_cb    = 0u;
    s_config_ready = 0u;

    uint8_t *dp = (uint8_t *)&g_shto_diag;
    for (uint32_t i = 0u; i < sizeof(g_shto_diag); ++i) dp[i] = 0u;
    g_shto_diag.magic = SHTO_DIAG_MAGIC;

    /* Register Luminol UI BEFORE installing any live hooks so UI failure never publishes code! */
    S5UiHandle l1 = s_ui->add_l1_tab("sh.tab", FOURCC_SHTO);
    if (l1 < 0)
        return -10;

    static const S5UiItemSpec items[3] = {
        {
            .plugin_fourcc = FOURCC_SHTO,
            .item_id       = 1u,
            .kind          = S5_UI_ENUM,
            .flags         = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
            .label         = "sh.poff",
            .enum_labels   = SHTO_MODE_LABELS,
            .enum_count    = SHTO_MODE_COUNT,
            .get_val       = shto_get_mode,
            .set_val       = shto_set_mode,
        },
        {
            .plugin_fourcc = FOURCC_SHTO,
            .item_id       = 2u,
            .kind          = S5_UI_INFO,
            .flags         = S5_UI_FLAG_HIGHLIGHT_ON,
            .label         = "sh.st",
            .get_val       = shto_get_mode,
            .format_val    = shto_fmt_armed_state,
        },
        {
            .plugin_fourcc = FOURCC_SHTO,
            .item_id       = 3u,
            .kind          = S5_UI_INFO,
            .flags         = S5_UI_FLAG_NONE,
            .label         = "sh.hw",
            .format_val    = shto_fmt_hw_health,
        },
    };

    for (uint32_t i = 0u; i < 3u; ++i) {
        if (s_ui->register_item(l1, &items[i]) < 0)
            return -11 - (int)i;
    }

    const poff_save_fn expected_orig = (poff_save_fn)(uintptr_t)(VA_POFF_SAVE_TARGET | 1u);
    if (s_hook->hook_bl(VA_POFF_S4_SAVE_BL, (void *)hook_poff_s4,
                        &s_hk_poff_s4, (void **)&s_next_poff_s4) != S5_HOOK_OK ||
        s_next_poff_s4 != expected_orig) {
        shto_rollback_init_hooks();
        return -5;
    }
    if (s_hook->hook_bl(VA_POFF_S6_SAVE_BL, (void *)hook_poff_s6,
                        &s_hk_poff_s6, (void **)&s_next_poff_s6) != S5_HOOK_OK ||
        s_next_poff_s6 != expected_orig) {
        shto_rollback_init_hooks();
        return -6;
    }

    s_sys->trace_push('C');
    S5_SYS_LOG(s_sys, "[shutoff] Power-off shutter curtain close plugin ready (Off/Once/Always)\n");
    return 0;
}

static void shto_on_config_ready(const S5PluginCtx *ctx) {
    (void)ctx;
    __asm__ volatile("dmb sy" ::: "memory");
    s_config_ready = 1u;
    __asm__ volatile("dmb sy" ::: "memory");
}

static void shto_deinit_v3(const S5PluginCtx *ctx, s5_deinit_reason_t reason) {
    (void)ctx; (void)reason;
    shto_on_deinit();
}

static const S5PluginDesc g_shto_desc = {
    .magic           = S5_PLUGIN_DESC_MAGIC,
    .abi_major       = S5_PLUGIN_ABI_MAJOR,
    .name            = "shutoff",
    .flags           = S5_PLG_FLAG_NONE,
    .on_register     = shto_on_register,
    .on_config_ready = shto_on_config_ready,
    .on_deinit       = shto_deinit_v3,
};

__attribute__((section(".text.s5_plugin_entry")))
const S5PluginDesc *s5_plugin_entry(void) {
    return &g_shto_desc;
}
