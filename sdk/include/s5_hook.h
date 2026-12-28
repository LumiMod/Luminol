#ifndef S5_HOOK_H
#define S5_HOOK_H

#include <stdint.h>

/* ============================================================================
 * Clean-Slate ARMv7 Thumb-2 Chained Dynamic Hook Engine (Tail-Appended Order)
 *
 * Chaining order invariant (strictly aligned with LIST.TXT startup order):
 *   If Mod A hooks target T first, then Mod B hooks target T second:
 *     Call T  -->  Mod A (1st)  --(*next_a)-->  Mod B (2nd)  --(*next_b)-->  Stock T
 *
 * Design guarantees:
 *   1. Zero assembly wrappers, zero argument limits, zero dispatcher overhead:
 *      each hook owns a mutable `void *next_fn` pointer variable updated
 *      atomically by the engine as hooks attach/detach.
 *   2. Exact O(1) removal of head, middle, or tail hook; removing the last
 *      hook in a chain atomically restores original stock bytes at T.
 *   3. Works identically for BOTH s5_hook_inline() and s5_hook_bl() (including
 *      cross-domain 07_postboot3.bin via High-VA Trampoline Pool 0x879F7900).
 *   4. Hardware Redline Firewall (s5_redlines.h) + Thumb-2 PC-relative safety check.
 * ============================================================================ */

#define S5_HOOK_MAX_SITES              128u /* Max distinct hooked firmware sites */
#define S5_HOOK_MAX_NODES              256u /* Max total hook nodes across all chains */
#define S5_HOOK_INVALID_ID             (-1)

#define S5_HOOK_OK                     (0)
#define S5_HOOK_ERR_INVAL              (-1)
#define S5_HOOK_ERR_PROTECTED          (-2) /* Blocked by hardware redline firewall */
#define S5_HOOK_ERR_NOT_BL             (-3) /* Callsite is not a 32-bit Thumb-2 BL */
#define S5_HOOK_ERR_RANGE              (-4) /* Outside +-16 MiB reach & no domain pool */
#define S5_HOOK_ERR_UNSAFE_PROLOGUE    (-5) /* PC-relative / branch / IT insn in prologue */
#define S5_HOOK_ERR_FULL               (-6) /* Site/node table or trampoline pool exhausted */
#define S5_HOOK_ERR_CONFLICT           (-7) /* Partial byte overlap or BL vs Inline kind mismatch */

#define S5_HOOK_ERR_BUSY               (-8) /* bind_resident try-lock; retry only from a later tick */

typedef int32_t S5HookId;

typedef enum {
    S5_HOOK_KIND_NONE   = 0u,
    S5_HOOK_KIND_BL     = 1u,
    S5_HOOK_KIND_INLINE = 2u,
} s5_hook_kind_t;

void s5_hook_init(void);

/* Exclusive, naturally aligned sites only. id and word must be persistent.
 * Set id to S5_HOOK_INVALID_ID and word to 0. The API publishes word last.
 * Keep all three output locations in the owner's static storage.
 * The service validates the caller, site,
 * expected stock word and continuation again on every delayed rebind. */
typedef struct {
    uint32_t target, stock;
    s5_hook_kind_t kind;
    void *replacement;
    void **next_slot;
    S5HookId *id;
    uint32_t *word;
} S5ResidentHook;
void s5_hook_pin_owner(int32_t slot);
int s5_hook_bind_resident(const S5ResidentHook *binding);

/* Install (or append to chain of) a 32-bit Thumb-2 BL callsite hook.
 *   - next_fn_slot : address of caller's persistent function-pointer variable
 *                    (e.g. `(void **)&s_next_fn`). Engine writes the next target
 *                    into *next_fn_slot and updates it automatically when later
 *                    mods chain onto the same callsite or unload!
 */
int s5_hook_bl(uint32_t callsite_addr, void *replacement, S5HookId *out_id, void **next_fn_slot);

/* Install (or append to chain of) a function-prologue inline hook.
 *   - next_fn_slot : address of caller's persistent function-pointer variable.
 *                    Tail node's *next_fn_slot points to the callable original-prologue
 *                    trampoline; earlier nodes point directly to the next mod's handler!
 */
int s5_hook_inline(uint32_t func_addr, void *replacement, S5HookId *out_id, void **next_fn_slot);

/* Remove ANY node (head, middle, or tail) cleanly; restores stock bytes when chain empties. */
int s5_hook_remove(S5HookId id);

/* Remove all active hook nodes across all chains and restore 100% stock firmware bytes. */
void s5_hook_remove_all(void);
/* Power-off (dram_sleep) non-blocking variant: bounded try-lock, zero dly_tsk. */
void s5_hook_remove_all_poweroff(void);

/* Track owning plugin slot (-1 = core/system, 0..15 = plugin slot) for hot-unload cleanup. */
void     s5_hook_set_loading_owner(int32_t owner_slot);
uint32_t s5_hook_remove_owner(int32_t owner_slot);

uint32_t s5_hook_active_count(void);
uint32_t s5_hook_site_count(void);
int      s5_hook_has_site(uint32_t target_addr);
int      s5_hook_is_volatile_luminol_va(uint32_t va);
int      s5_hook_heal_stale_bl(uint32_t callsite_addr, uint32_t stock_word);

#endif /* S5_HOOK_H */
