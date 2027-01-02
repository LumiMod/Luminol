# core/ & sdk/ Agent Instructions

Applies when editing `core/*` or `sdk/*`. Read [`../AGENTS.md`](../AGENTS.md) first.

## Architectural Invariants

1. **Memory Map SSOT**: Every cave/pool address MUST come from [`sdk/include/s5_memmap.h`](../sdk/include/s5_memmap.h). Never hardcode raw cave addresses in `.c` files. Core `payload + .bss` MUST stay well inside the `256 KiB` `mod_code` slot (`0x07100000..0x0713FFFF`).
2. **Keep Core `.bss` Lean**: Large capacity tables (UI pages/items, KV mods/entries/pool) use two-tier inline-to-`s5_heap` promotion so Core `.bss` stays small (`< 64 KiB`). On table promotion/release, pair writer release `s5_dmb_sy()` with reader acquire `s5_dmb_sy()` (`ui_load_pages` / `ui_load_items`), and never `heap_free` a table while a render or callback is still active.
3. **Unified Concurrency (`sdk/include/s5_sync.h`)**:
   - Task-context shared state (`s5_hook`, `s5_heap`, `s5_kv`, `s5_fs`, `s5_sched`, `s5_service`, `s5_plugin_mgr`, `s5_net` TX): use `S5TaskMutex` (CAS + bounded yield + `dly_tsk(1)` backoff; never call from ISR).
   - ISR / cross-core ultra-short critical sections (`s5_log_str` ring log): use `S5IrqSpinlock` (`cpsid i`) and bound work strictly `< 20 us` (e.g., `s5_log_str` caps single write to `256 B`).
   - Re-entrancy guards (`s_render_busy`, `s_tick_busy`, `poll_busy`): use non-blocking `S5TryLock`.
4. **PC-First Ownership & Sibling-Call Protection**:
   - Core is built with `-fno-optimize-sibling-calls` so `__builtin_return_address(0)` reliably identifies calling plugins.
   - Resource APIs (`s5_hook`, `s5_heap`, `s5_ui`, `s5_sched`, `s5_service`, `s5_net`/`s5_bt`) MUST resolve ownership PC-first (falling back to `s_loading_owner` only in host tests or load time) and enforce caller ownership on mutation/deletion (`s5_service_unregister`, `s5_sched_del_timer`, `s5_sched_set_timer_enabled`).
5. **Safe Hot-Unload & Service Registry Lifecycle**:
   - Service consumer check + release MUST be atomic under a single `s_svc_lock` (`s5_service_try_release_owner`).
   - Unload quiescence waits on `s5_ui_is_rendering() || s5_ui_is_cb_active() || s5_sched_is_busy()`. If timeout expires while still busy, transition slot to `S5_PLG_QUIESCING`, keep `m->active = 1` and arena memory intact, and return `S5_ERR_BUSY` — **never** zero or reuse a non-quiesced slot.
   - All load-failure and unload rollback paths MUST go through unified `plg_release_all_owners()` (including `s5_net_release_owner`).
   - `s5_devlink_init()` runs AFTER `s5_plugin_mgr_load_list()` and `s5_plugin_notify_config_ready()`.
6. **SoftFP ABI, Zero-BLX, Tight Stack**: Core compiles with `-mcpu=cortex-a7 -mfpu=neon-vfpv4 -mfloat-abi=softfp` (never `hard`, no `libm` calls); keep control/hot-path code lean and never introduce VLA or `> 1,024 B` stack frames in Core/SDK. Stage-1 Loader (`loader/`) stays Zero-FPU (`+nofp`).
7. **Power-Off (`dram_sleep @ 0x0644F9BE`) Safety**: SD FS is already unmounted when `dram_sleep` fires. `core_hook_power_off()` and all `*_shutdown_poweroff()` paths MUST be strictly pure-RAM (`0 ms`, zero SD I/O, zero RTOS sleeps/semaphores, zero `heap_free` locks); normal hot-unload / cold-reboot uses `core_shutdown()` and `*_shutdown()` for full quiescing teardown.
8. **Unified Debug Logging (`sdk/include/s5_sdk.h`)**: All Core/SDK log writes MUST go through `S5_LOG` / `S5_LOG_BLOCK` / `S5_LOG_FLUSH`, gated by the persisted Global Settings toggle (`全局设置 -> 配置管理 -> 调试日志`, default OFF, KV `_ui.61445`). All SD log output consolidates into ONE file (`A:\S5_DK.LOG`, fallback `B:\S5_DK.LOG`); never create separate `.LOG` files. USB (`s5_devlink` `OP_LOG_READ`) and network (`netssh` `log`/`log_file`) log readout MUST also respect `S5_LOG_ENABLED()`.
9. **Core i18n Key Naming (`sdk/include/s5_i18n.h`)**: All Core/SDK UI strings MUST be declared via `TRANSLATION("CORE.<key>", S5_LANG_ZH/EN, ...)` in `k_core_tr[]` (strict `CORE.` uppercase prefix, mandatory ZH + EN, enforced by `tools/check_i18n.py`). Unload/load-failure quiescence MUST wait on `s5_ui_is_tr_active()` in addition to render/cb/sched.

## Mandatory Verification After Core/SDK Edits

```bash
python3 tools/build_devkit.py --mod-only --sanitize-host
python3 tools/run_qemu_suite.py --tier l2
```

Deep docs: [`docs/guides/core-engineering.md`](../docs/guides/core-engineering.md) · [`docs/reference/abi-v3.md`](../docs/reference/abi-v3.md) · [`docs/reference/memory-map.md`](../docs/reference/memory-map.md).
