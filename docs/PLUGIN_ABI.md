# Plugin & Host ABI Reference

This page documents the C ABI boundary exposed by **FEFW RuntimePatcher** to native code plugins on Switch /
emulators (`.nro`) and PC recompilation runtimes (`.dll`), its backward-compatibility rules, and a minimal
migration example.

---

## 1. Two Separate ABIs (Do Not Confuse Them)

On PC recompilation runtimes, two distinct C ABIs exist in the same process:

| Layer | Header | Provider | Consumers |
| --- | --- | --- | --- |
| **PC recompilation host ABI** (`NxModApi`) | [`dll/nxmod_abi.h`](../dll/nxmod_abi.h) | The PC recompilation engine (`nxmod_early` / `nxmod_init`) | `fefw_runtime_patcher.dll` **and** any standalone third-party PC code mod DLL |
| **RuntimePatcher Plugin ABI** (`FefwApi`, `FefwHostGameConfig`) | [`include/fefw_foundation/plugin_api.h`](../include/fefw_foundation/plugin_api.h), [`dll/nxmod_host_abi.h`](../dll/nxmod_host_abi.h) | RuntimePatcher (`runtime_patcher.nro` on Switch, `fefw_runtime_patcher.dll` on PC via `fefw_nxmod_host_attach`) | Cross-platform RuntimePatcher plugins (`.nro` / `.dll`) |

Key consequences:

- **Standalone PC DLLs that do not call `fefw_nxmod_host_attach` do not depend on RuntimePatcher's host ABI.**
  Upgrading `fefw_runtime_patcher.dll` cannot remove or reorder `NxModApi` entries, because `NxModApi` is owned by
  the PC recompilation engine itself.
- **Lifted hook sites (`.sites`) on PC are compiled into the game executable by the launcher's Set up step.**
  Whenever you update the PC recompilation engine or add/update any mod that ships a `.sites` file, re-run **Set up**
  so all required hook sites are lifted. If a hook site is missing from the lifted executable, `hook_mid` /
  `hook_entry` / `hook_inline` (and `register_mid_hook_at`) will return `0` for that site.
- **The list of lifted sites is read from the folder of the game executable:** `<executable name>.sites`, then
  `<game id>.sites`, then `ObeliskChamber.sites`. Without one of them every `inline` hook returns `0`, and the log
  names the paths that were tried. `get_main_build_id` returns the list's `@nsobid`; if the list has none, a DLL built
  with the `reliance_pair_loads` of a game profile tells the version from the game code.
- **No Switch `.ips` files on PC:** keep `<mods>/FEFW_RuntimePatcher/exefs/` free of Switch `.ips` patches when
  running on PC recompilation runtimes.

---

## 2. ABI Versioning & Backward-Compatibility Rules

Both RuntimePatcher ABI tables are **strictly append-only**:

1. **`FefwApi` (`FEFW_PLUGIN_API_VERSION == 3`)**
   - Existing function pointers are never removed or reordered.
   - New capabilities are appended to the end of `struct FefwApi` without bumping `FEFW_PLUGIN_API_VERSION`, so
     plugins built against older releases continue to pass `api->version == FEFW_PLUGIN_API_VERSION`.
   - Always guard optional or newer fields with `api->size`:

     ```c
     #include <stddef.h>
     #include "fefw_foundation/plugin_api.h"

     #define FEFW_HAS_API(api, field) \
         ((api) != NULL && \
          (api)->size >= offsetof(FefwApi, field) + sizeof((api)->field) && \
          (api)->field != NULL)
     ```

   - On Switch / emulators, the NRO loader also retains a v2 compatibility fallback (including legacy `get_buttons()`
     at `+0x60`) if a pre-v3 plugin's `fefw_plugin_main` rejects v3.

2. **`FefwHostGameConfig` (`FEFW_NXMOD_HOST_ABI_VERSION == 1`, PC only)**
   - Passed by PC plugin DLLs to `fefw_nxmod_host_attach(nx_api, mod_dir, &game_cfg, sites, site_count)`.
   - Also strictly append-only and size-checked. Since `v0.4.0`, `fefw_runtime_patcher.dll` accepts any caller whose
     `game_cfg->size >= offsetof(FefwHostGameConfig, config_tab)`, so plugin DLLs compiled against `v0.3.x` headers
     keep attaching cleanly to `v0.4.x`, `v0.5.x`, and `v0.6.x`.

3. **Breaking-change policy**
   - Any future release that removes, reorders, or changes the signature of an existing `FefwApi` or
     `FefwHostGameConfig` entry must bump its ABI version constant and list a **`### Breaking changes`** subsection
     in [`CHANGELOG.md`](../CHANGELOG.md) and the GitHub Release notes.
   - If a release has no `### Breaking changes` subsection, it is ABI-compatible with plugins built against earlier
     `0.3.x+` releases.

---

## 3. Release-by-Release ABI History

| Release | `FefwApi` (`version = 3`) additions | `FefwHostGameConfig` (`abi_version = 1`) | Compatibility note |
| --- | --- | --- | --- |
| `v0.2.0` | `call_game`, `call_game_sret`, `settings_get`, `settings_set`, `menu_set_step` | *(not yet exported)* | Switch NRO plugins only |
| `v0.3.0` | `register_menu_group_provider`, `register_menu_group_provider_ordered`, `register_menu_subgroup_provider` | Introduced (`fefw_nxmod_host_attach`) | Append-only |
| `v0.3.2`–`v0.3.3` | `register_service`, `get_service` | Unchanged | Append-only; Switch v2 fallback added |
| `v0.4.0` | `vfs_list_dir`, `vfs_read_file`, `blob_register`/`read`/`write`, `register_plugins_ready_callback`, `host_realloc`, `menu_is_open`, `register_mid_hook_ordered`, `register_mid_hook_at`, `register_config_tab_provider`, `menu_add_config_header` | Appended `config_tab` (tail-only; `v0.3.x` size accepted) | Append-only; rebuild plugins only if using the new APIs or new Switch static hook layout |
| `v0.5.0`–`v0.5.1` | *(none)* | Unchanged | **100% ABI-identical to `v0.4.0`** |
| `v0.6.0` | *(none)* | Unchanged | **100% ABI-identical to `v0.4.0`–`v0.5.1`**; `register_mid_hook_at` now attaches directly on both Switch (`--hook-mode hybrid` default) and PC lifted sites without pre-registering `g_sites` |
| `next` | `get_main_build_id` | Optional pre-attach export `fefw_nxmod_host_build_id` | Append-only; enables single-binary multi-version plugins to select per-build addresses and PC host configs at runtime |

---

## 4. Minimal Cross-Platform Plugin Example (`v0.6.0+`)

With `register_mid_hook_at` (available since `v0.4.0` and decoupled on both Switch hybrid mode and PC since `v0.6.0`),
a plugin can register hooks directly by main-relative VA and expected AArch64 instruction word without modifying
`FEFW_GAME_PROFILE` or rebuilding RuntimePatcher:

```c
#include <stddef.h>
#include <stdint.h>
#include "fefw_foundation/plugin_api.h"

#define FEFW_HAS_API(api, field) \
    ((api) != NULL && \
     (api)->size >= offsetof(FefwApi, field) + sizeof((api)->field) && \
     (api)->field != NULL)

// Example placeholders — replace with your own verified main-relative VA and instruction word.
static const uintptr_t kExampleRelVa = 0x00123450u;
static const uint32_t  kExampleInsn  = 0xD503201Fu;

static const FefwApi* g_api = NULL;

static void on_example_hook(void* user, uint64_t* ctx) {
    (void)user;
    // ctx[0..30] = guest x0..x30; mutations are written back to guest registers.
    (void)ctx;
}

static void on_plugins_ready(void* user) {
    (void)user;
    // Defer dynamic hooks to plugins-ready if other plugins verify the same VA in fefw_plugin_main.
    if (!g_api->register_mid_hook_at(kExampleRelVa, kExampleInsn, /*order=*/0, &on_example_hook, NULL)) {
        g_api->log("[example] hook at 0x%llx not installed (missing lifted site or insn mismatch)",
                   (unsigned long long)kExampleRelVa);
    }
}

#ifdef __cplusplus
extern "C"
#endif
int fefw_plugin_main(const FefwApi* api) {
    if (!api || api->version != FEFW_PLUGIN_API_VERSION) return 0;
    g_api = api;

    if (FEFW_HAS_API(api, register_mid_hook_at) && FEFW_HAS_API(api, register_plugins_ready_callback)) {
        api->register_plugins_ready_callback(/*order=*/0, &on_plugins_ready, NULL);
        return 1;
    }

    // Graceful fallback for pre-0.4.0 runtimes: subscribe by profile hook name if available.
    if (FEFW_HAS_API(api, register_mid_hook)) {
        return api->register_mid_hook("example_hook", &on_example_hook, NULL);
    }
    return 0;
}
```

---

## 5. Minimal PC Host Attachment (`fefw_nxmod_host_attach`)

When compiling the same plugin as a PC DLL (`<mod>/exefs/<plugin>.dll`), call `fefw_nxmod_host_attach` from
`nxmod_init` to obtain the process-wide singleton `const FefwApi*` hosted by `fefw_runtime_patcher.dll`, then forward
it to `fefw_plugin_main`:

```c
#include <windows.h>
#include "nxmod_host_abi.h"

extern int fefw_plugin_main(const FefwApi* api);

__declspec(dllexport) int nxmod_init(const NxModApi* nx_api, const char* mod_dir) {
    HMODULE host = GetModuleHandleA("fefw_runtime_patcher.dll");
    if (!host) return 1;  // RuntimePatcher DLL not loaded

    FefwNxmodHostAttachFn attach =
        (FefwNxmodHostAttachFn)GetProcAddress(host, "fefw_nxmod_host_attach");
    if (!attach) return 1;

    FefwHostGameConfig cfg;
    ZeroMemory(&cfg, sizeof(cfg));
    cfg.abi_version = FEFW_NXMOD_HOST_ABI_VERSION;
    cfg.size        = sizeof(cfg);
    // Populate cfg.menu / cfg.config_tab if your plugin supplies menu addresses.

    // In v0.6.0+, sites/site_count may be NULL/0 if the plugin only uses register_mid_hook_at()
    // against sites lifted via its own <plugin>.sites file.
    const FefwApi* api = attach(nx_api, mod_dir, &cfg, NULL, 0);
    if (!api) return 1;

    return fefw_plugin_main(api) ? 0 : 1;
}
```

Ship a matching `<mod>/exefs/<plugin>.sites` file listing each hook VA (`inline 0x...`, `midhook 0x...`, or
`entryhook 0x...`) so the PC launcher lifts those sites during **Set up**. On `v0.6.0+`, `register_mid_hook_at`
automatically probes lifted `inline` → `midhook` → `entryhook` tables at that VA.

---

## 6. Checklist When Migrating an Older Plugin

1. **Check `api->size` before calling post-v0.2.0 fields** (`FEFW_HAS_API`), rather than assuming a fixed struct size.
2. **Prefer `register_mid_hook_at` + `register_plugins_ready_callback` on `v0.6.0+`** so your plugin no longer
   requires custom entries in `FEFW_GAME_PROFILE` or `g_sites`.
3. **Avoid `x30` / LR assumptions across `call_game`:** since `v0.4.0`, the PC host saves, zeroes, and restores guest
   `x30` around `call_guest` so plugin calls never spoof native caller return addresses into third-party entry hooks.
4. **Target baseline x86-64 on Windows** (`-march=x86-64` / MSVC default SSE2; see [README](../README.md#pc-recompilation-runtimes-dll))
   so redistributed DLLs do not crash with `0xC000001D` on older CPUs.
5. **Declare `"requires_runtime": ">=0.6.0"`** in your mod manifest if your mod relies on `v0.6.0` features, so
   players on older RuntimePatcher builds see a clear prompt in the log and Options > Mods tab.
6. **Optional runtime status service (`FEFW_RUNTIME_STATUS_SERVICE_V1`, `"fefw.runtime_status.v1"`):** plugins may
   call `api->get_service("fefw.runtime_status.v1")` to read `const FefwRuntimeStatusV1*` (verify
   `version >= 1 && size >= sizeof(FefwRuntimeStatusV1)`). On Switch hybrid builds running without a patched
   `exefs/main.npdm`, allowlisted `static_fallback_plugins` see `dynpatch_required == 1 && dynpatch_available == 0`
   together with `skipped_plugin_count` and `runtime_alert`, enabling an in-menu reminder without any `FefwApi` ABI
   bump; older hosts simply return `NULL`.
