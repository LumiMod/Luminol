# plugins/ Agent Instructions

Applies when creating or editing `plugins/*.c` (and `plugins/*_inc/*.h`). Read [`../AGENTS.md`](../AGENTS.md) first.

## Plugin ABI v3 (`S5P3`) Contract

1. **Filename & Entrypoint**:
   - File stem MUST be strict ASCII FAT32 8.3 (`<= 8` chars `[A-Za-z0-9_-]`), zero external symbol dependencies (only `#include "s5_plugin_abi.h"` and `static` helpers).
   - Export `const S5PluginDesc *s5_plugin_entry(void)` in section `.text.s5_plugin_entry` returning a `static const S5PluginDesc` (`magic = S5_PLUGIN_DESC_MAGIC`, `abi_major = S5_PLUGIN_ABI_MAJOR`).
   - Query only the service tables you need via `ctx->query_service(S5_SVC_*, 1u)` (or use `s5_plugin_bind_api(ctx, &s_api_store)` for large multi-header plugins).
2. **3-Stage Fast-Boot Lifecycle (Keep Cold/Warm Boot `< 150 ms`)**:
   - `on_register(ctx)`: **Pure-RAM only (`< 1 ms`)**. Register UI, KV handle, hooks, and services. **ZERO SD file/directory scans, ZERO large LUT/WAV baking, ZERO `dly_tsk()`!**
   - `on_config_ready(ctx)`: Runs once after Core finishes batch KV restore. If persisted config enables heavy assets (LUTs, WAVs, wallpapers, recipes, net/BT), schedule a low-priority `S5SchedSvc::post_deferred(0, S5_SCHED_PRIO_LOW, ...)` job — never block boot synchronously.
   - `on_deinit(ctx, reason)`: Distinguish `S5_DEINIT_UNLOAD` (full cleanup, drain workers, restore firmware tables, `heap_free`) from `S5_DEINIT_POWER_OFF` (fast pure-RAM restore only; **NEVER** write SD or sleep during `POWER_OFF`).
3. **Never Hook `0x06475E62` Directly**: Use `S5SchedSvc` (`add_timer` / `post_deferred`) instead of installing raw UI heartbeat hooks. Core owns the single `0x06475E62` hook and auto-reclaims plugin timers/jobs on unload.
4. **Tiered Memory Placement**:
   - Stack: `<= 1,024 B` per function (no VLA).
   - `.bss`: keep small (`<= 64 KiB`); use `static` only for control state and `< 16 KiB` buffers.
   - Buffers `>= 16 KiB` (LUTs, WAV PCM, wallpapers, frame buffers): allocate lazily via `S5HeapSvc::alloc(size, align)` (`64 B` default, `128 B` for DMP GPU/audio DMA) and release on disable/unload. Never hardcode `07_postboot3` cave addresses.
5. **Default Hardware FPU/NEON (`softfp`)**: VFPv4-D32 (`float`/`double`) and NEONv2 (`<arm_neon.h>`) are enabled by default for all plugins (`-mcpu=cortex-a7 -mfpu=neon-vfpv4 -mfloat-abi=softfp`, no `/* S5_ALLOW_NEON */` marker needed). **Never use `-mfloat-abi=hard`** (breaks Panasonic firmware & `S5CoreApi` ABI), avoid `libm` transcendals (`sinf`/`powf` — no libc/libm), and keep every function stack `<= 1,024 B`.
6. **UI Hygiene**: Guard deferred `ui_invalidate()` calls with `ui_is_open()` so background boot hydration does not trigger spurious `commit_ui()` frames. Keep all menus/HUDs within the `960×640` visible viewport.
7. **Unified Debug Logging Only (Zero Scattered `*.LOG` Files)**: NEVER create per-plugin `.LOG` files on SD card and NEVER add manual "Export Log" UI buttons. Wrap every log write and log-formatting block with `S5_SYS_LOG` / `S5_SYS_LOG_BLOCK` / `S5_SYS_LOG_FLUSH` (for `S5SysSvc`) or `S5_API_LOG` / `S5_API_LOG_BLOCK` / `S5_API_LOG_FLUSH` (for `S5CoreApi`). All logs consolidate into the single unified `A:\S5_DK.LOG` & 4 KiB persistent ring buffer, gated by Global Settings -> Debug Log (default OFF).
8. **Internationalization Key Tables (`sdk/include/s5_i18n.h`)**: Declare a `static const S5TrEntry k_<mod>_tr[]` table at file top using `TRANSLATION("<short_plugin_name>.<key>", S5_LANG_ZH/EN, ...)` (unique lowercase 2–8 char plugin prefix, never `CORE.`/`core.`, mandatory ZH + EN for every key, enforced by `tools/check_i18n.py`). Register once at the start of `on_register()` via `S5_UI_REG_TR` / `S5_API_REG_TR` before creating UI, pass keys to UI APIs, and use `S5_UI_TR` / `S5_API_TR` for dynamic string builders (never cache translated text in `.bss`).

## Mandatory Verification After Plugin Edits

```bash
python3 tools/build_devkit.py --mod-only --sanitize-host
python3 tools/run_qemu_suite.py --only <your_suite>,allplg
```

Deep docs: [`docs/guides/plugin-development.md`](../docs/guides/plugin-development.md) · [`docs/guides/photo-pipeline.md`](../docs/guides/photo-pipeline.md) · [`docs/guides/ai-code-review.md`](../docs/guides/ai-code-review.md) · [`docs/reference/abi-v3.md`](../docs/reference/abi-v3.md).
