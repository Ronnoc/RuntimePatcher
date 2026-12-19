// SPDX-License-Identifier: MIT
// FEFW RuntimePatcher — plugin ABI (C, stable).
//
// A plugin is a separate NRO shipped by its own Eden add-on:
//     <AddOn>/romfs/fefw/plugins/<name>.nro + <name>.nrr
// After the class overlay is built, the runtime loads every plugin through nn::ro and calls its exported
//     extern "C" int fefw_plugin_main(const FefwApi* api);
// The plugin keeps `api` for its whole lifetime. Plugins never import symbols from each other or from the
// runtime: everything they need from the runtime goes through this table.
//
// Game-side services (menu, frame tick, input injection) need the NRO loader's bootstrap hooks
// (`--loader nro`, the default). With the static subsdk9 loader they are registered but never called.
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Fields appended after version 3 don't bump the version (released plugins check it for equality); find them via
// `size` instead.
#define FEFW_PLUGIN_API_VERSION 3u

// nn::hid::NpadButton bits (subset).
#define FEFW_BUTTON_A (1ull << 0)
#define FEFW_BUTTON_B (1ull << 1)
#define FEFW_BUTTON_PLUS (1ull << 10)
#define FEFW_BUTTON_MINUS (1ull << 11)

// Return values of FefwMenuEntry::confirm (the game's ConfigMenuItem confirm protocol).
#define FEFW_MENU_IGNORED 1   // nothing happened
#define FEFW_MENU_OPENED 10   // a submenu was opened with FefwApi::menu_open_submenu
#define FEFW_MENU_HANDLED 13  // handled in place (menu stays open)

// One row of a game config menu, owned by the plugin (must outlive the menu; use static storage).
typedef struct FefwMenuEntry {
    // Row text (UTF-8). Called by the game every time the row is drawn or refreshed.
    const char* (*text)(void* user, void* item);
    // A pressed on the row. May call menu_open_submenu(item) and fill the returned menu.
    int (*confirm)(void* user, void* item);
    void* user;
} FefwMenuEntry;

typedef void (*FefwMenuProviderFn)(void* user, void* menu);  // append rows to `menu`
typedef void (*FefwFrameFn)(void* user, uint64_t frame);     // once per game frame, game thread
typedef void (*FefwMidHookFn)(void* user, uint64_t* ctx);    // ctx[0..30] = x0..x30
typedef void (*FefwMenuClosedFn)(void* user);
typedef int (*FefwMenuStepFn)(void* user, void* item, int dir);  // Left (-1) / Right (+1) on a row               // the menu holding plugin rows has closed
typedef void (*FefwVfsDirFn)(const char* name, int is_dir, void* user);
typedef void (*FefwReadyFn)(void* user);

typedef struct FefwApi {
    uint32_t version;  // FEFW_PLUGIN_API_VERSION
    uint32_t size;     // sizeof(FefwApi)

    // Base address of the game's main module (.text start). Game offsets in plugins are main-relative.
    uintptr_t main_base;

#if defined(__GNUC__) || defined(__clang__)
    void (*log)(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
#else
    void (*log)(const char* fmt, ...);
#endif

    // Called while the game builds its System settings menu: append root rows there.
    int (*register_system_menu_provider)(FefwMenuProviderFn fn, void* user);
    // Called once per frame from the game's input poll (nn::hid::GetNpadState).
    int (*register_frame_callback)(FefwFrameFn fn, void* user);
    // ORs `buttons` into every npad state the game reads for the next `frames` frames.
    void (*inject_buttons)(uint64_t buttons, uint32_t frames);

    // Appends a row to a game menu container. Returns the native item (or NULL).
    void* (*menu_add_entry)(void* menu, const FefwMenuEntry* entry);
    // From inside FefwMenuEntry::confirm: opens a child menu below `item` and returns its container.
    void* (*menu_open_submenu)(void* item);
    // Redraws `item` (text() is called again).
    void (*menu_refresh)(void* item);

    // Readable-memory probe (svcQueryMemory): 1 if [addr, addr+size) is mapped readable.
    int (*is_readable)(uintptr_t addr, size_t size);

    // Mid-function hooks placed by the bootstrap. Hook sites and their names come from the game profile
    // (docs/GAME_PROFILE.md); `name` selects every site with that name. `ctx` holds x0..x30 at the hook site and
    // is written back to the registers afterwards. Returns 0 if the profile has no hook of that name (or the
    // callback table is full). Check `size` before using fields added after this point.
    int (*register_mid_hook)(const char* name, FefwMidHookFn fn, void* user);

    // The game's current text language as its /Msg/<lang>/ folder code ("USen", "JPja", "CNzh", "TWzh", "KRko",
    // "EUfr", ...), taken from the last message file the game opened. "" until the game has loaded any message
    // file. Follows in-game language changes. Check `size` before calling.
    const char* (*get_language)(void);

    // (version 3) Calls the game function at absolute address `addr` with x0..x(nargs-1) = args[0..nargs-1] (integer and
    // pointer arguments only, nargs <= 8) and returns x0. On the Switch this is a plain call; hosts where game code does not
    // run natively (a PC recompilation) route it through their own call mechanism, so a plugin that calls game functions
    // only through call_game runs on both. Call it from a callback the runtime made (frame, menu, hook), not from a thread
    // of the plugin's own. Check `size` before calling; without it, call the address directly.
    uint64_t (*call_game)(uintptr_t addr, const uint64_t* args, int nargs);

    // (appended to version 3; check `size`) Called on the game thread (from the frame tick) once the game has destroyed every plugin menu row,
    // i.e. the menu that held them, root rows included, is closed. Use it to start something chosen in the menu only
    // after the menu is gone, so the two never take input together. Check `size` before calling.
    int (*register_menu_closed_callback)(FefwMenuClosedFn fn, void* user);

    // (appended to version 3; check `size`) As call_game, for a game function that returns a struct by value through the
    // indirect-result register (x8), e.g. a std::string: x8 = `result`, which must be large enough for that struct.
    // Returns x0 after the call. Same rules as call_game.
    uint64_t (*call_game_sret)(uintptr_t addr, void* result, const uint64_t* args, int nargs);

    // (appended to version 3; check `size`) Persistent settings shared by all plugins, kept across game boots. Keys are
    // plain text without '=' or line breaks; prefix them with the plugin name ("my_plugin.option"). Values are text
    // (at most 127 bytes; keys at most 63). Where they are stored depends on the host (the Switch runtime: a file in the
    // game's save data). Game thread only.
    // settings_get copies the value (NUL-terminated, truncated to out_size) and returns its length, -1 if the key has
    // no value, or FEFW_SETTINGS_NOT_READY while the storage is not available yet (early boot: ask again later).
    int (*settings_get)(const char* key, char* out, size_t out_size);
    // Stores the value and writes it out (later, if the storage is not available yet). Returns 0, or -1 on a bad key.
    int (*settings_set)(const char* key, const char* value);

    // (appended to version 3; check `size`) Makes Left / Right on a row made by menu_add_entry call `fn`, with
    // `dir` = -1 (Left) or +1 (Right) and the row's FefwMenuEntry::user. Return 1 when the value changed (the game
    // plays its cursor sound; call menu_refresh(item) to redraw the text), 0 when nothing changed.
    int (*menu_set_step)(void* item, FefwMenuStepFn fn);

    // (appended to version 3; check `size`) Registers a provider under a shared submenu of the System settings menu
    // named `group_name` (UTF-8, at most 63 bytes). Providers that share a `group_name` are merged into one top-level
    // entry; opening it calls each provider in ascending `order` (0 here; ties keep registration order) to populate
    // the submenu. Returns 1 on success, 0 on failure.
    int (*register_menu_group_provider)(const char* group_name, FefwMenuProviderFn fn, void* user);

    // (appended to version 3; check `size`) As register_menu_group_provider, with an explicit sort key `order`:
    // providers in the same group are invoked in ascending `order` (ties keep registration order).
    // register_menu_group_provider uses `order = 0`, so negative values appear before default providers and
    // positive values appear after them. Returns 1 on success, 0 on failure.
    int (*register_menu_group_provider_ordered)(const char* group_name, int order, FefwMenuProviderFn fn, void* user);

    // (appended to version 3; check `size`) Registers a provider under a shared submenu (`sub_id`, UTF-8 key up to 63
    // bytes) inside a top-level group (`group_name`). `sub_id` may be a `/`-separated path (e.g. `"parent/child"`) to
    // nest subgroups; intermediate parents are created on demand. Providers sharing `(group_name, sub_id)` are merged
    // into a single row, sorted by the lowest `sub_order` registered for that subgroup. The first non-NULL `title_fn`
    // registered supplies the row's label (falling back to the final path segment). Opening that row invokes all its
    // providers and nested child subgroups in ascending order. Pass `fn == NULL` to declare/configure a subgroup's
    // `sub_order` and `title_fn` without adding a provider row. If `item_key` is non-NULL and a provider with the same
    // `item_key` is already registered in that subgroup, the duplicate registration is ignored and 1 is returned
    // (letting multiple plugins share a single common option row). Returns 1 on success, 0 on failure.
    int (*register_menu_subgroup_provider)(const char* group_name, const char* sub_id, int sub_order,
                                           const char* (*title_fn)(void* user, void* item), void* title_user,
                                           int item_order, const char* item_key, FefwMenuProviderFn fn, void* user);

    // (appended to version 3; check `size`) Inter-plugin service registry: lets a plugin expose an opaque pointer
    // (typically a static function-pointer table) under a short UTF-8 `name` (at most 63 bytes) for other plugins to
    // look up at runtime without cross-module symbol imports. register_service returns 1 on success (0 on bad name,
    // NULL ptr, duplicate name, or full table). get_service returns the registered pointer, or NULL if absent.
    int (*register_service)(const char* name, void* ptr);
    void* (*get_service)(const char* name);

    // (appended to version 3; check `size`) Read-only VFS directory enumeration under the active overlay.
    // `vdir` must start with '/' and reject '..', ':', and control characters. Invokes `cb(name, is_dir, user)` in
    // lexicographical name order. Returns 1 on success (including empty directories), 0 on invalid path or absence.
    int (*vfs_list_dir)(const char* vdir, FefwVfsDirFn cb, void* user);

    // (appended to version 3; check `size`) Read-only VFS file read under the active overlay.
    // `vpath` must start with '/' and reject '..', ':', and control characters.
    // If `buf == NULL`: writes file size to `*out_size` and returns 1 (0 if absent).
    // If `buf != NULL`: if `cap < file_size`, writes `file_size` to `*out_size` and returns 0; otherwise copies all
    // bytes, writes `file_size` to `*out_size`, and returns 1.
    int (*vfs_read_file)(const char* vpath, void* buf, size_t cap, size_t* out_size);

    // (appended to version 3; check `size`) Pre-registered bounded persistent binary blob storage.
    // `name` allows [a-z0-9_.-], length 1..47, no ".."; `max_bytes` in [1, 65536]; host cap is 4 slots.
    // blob_register returns 1 on success (including duplicate name with sufficient max_bytes), 0 on failure.
    // blob_read returns 0 on success (absent file once ready -> *out_size = 0, returns 0; buf != NULL && cap < size ->
    // writes size to *out_size and returns -1), FEFW_SETTINGS_NOT_READY (-2) if not ready yet, -1 on error.
    // blob_write updates the in-memory image for size <= max_bytes and schedules/performs persistence; returns 0 or -1.
    int (*blob_register)(const char* name, size_t max_bytes);
    int (*blob_read)(const char* name, void* buf, size_t cap, size_t* out_size);
    int (*blob_write)(const char* name, const void* data, size_t size);

    // (appended to version 3; check `size`) One-shot "all plugins loaded" callback executed on the game thread at the
    // start of the first game frame tick, before any register_frame_callback. Callbacks run in ascending `order`
    // (ties keep registration order). Returns 1 on success, 0 on failure.
    int (*register_plugins_ready_callback)(int order, FefwReadyFn fn, void* user);

    // (appended to version 3; check `size`) Host-managed allocator: new_size == 0 frees `ptr` and returns NULL;
    // ptr == NULL allocates `new_size` bytes; otherwise resizes `ptr` to `new_size` bytes.
    void* (*host_realloc)(void* ptr, size_t old_size, size_t new_size);

    // (appended to version 3; check `size`) Returns 1 if any plugin menu row (including System root rows) is currently
    // open/alive, 0 otherwise.
    int (*menu_is_open)(void);

    // (appended to version 3; check `size`) As register_mid_hook, with an explicit sort key `order`:
    // callbacks on the same hook site run in ascending `order` (ties keep registration order).
    // register_mid_hook uses `order = 0`, so negative values run before default hooks and positive values
    // run after them. Returns 0 if no hook site matches or the callback table is full.
    int (*register_mid_hook_ordered)(const char* name, int32_t order, FefwMidHookFn fn, void* user);

    // (appended to version 3; check `size`) Installs an ordered mid-function hook at main-relative `main_rel_va`.
    // In Switch dynamic mode (--hook-mode dynamic), patches `main + main_rel_va` on demand (verifying
    // `expected_insn` when non-zero and rejecting zero, PC-relative, or exclusive-access instructions).
    // Note: live patching mutates `main + main_rel_va`, so avoid calling this from `fefw_plugin_main` on
    // addresses that later plugins inspect in `kSignatures[]` (defer to `register_plugins_ready_callback`
    // if needed). In Switch static mode or PC recompilation, attaches only if a pre-defined hook site exists
    // at `main_rel_va` (verifying `expected_insn` when non-zero); otherwise returns 0. Returns 1 on success,
    // 0 on failure.
    int (*register_mid_hook_at)(uintptr_t main_rel_va, uint32_t expected_insn, int32_t order,
                                FefwMidHookFn fn, void* user);

    // (appended to version 3; check `size`) Registers a provider callback that populates rows inside the generic
    // Options/Config "Mods" tab (ordered ascending by `order`; ties preserve registration order).
    // Inside `fn(user, menu)`, call `menu_add_entry(menu, &entry)` as usual; rows automatically belong to the
    // Mods tab, while submenus opened via `menu_open_submenu(item)` remain standard popups.
    // Returns 1 on success, 0 if unavailable, full, or invalid.
    int (*register_config_tab_provider)(int order, FefwMenuProviderFn fn, void* user);

    // (appended to version 3; check `size`) Appends a non-selectable native section header row inside the generic
    // Options/Config "Mods" tab (matching the grouping headers used on vanilla Options tabs). `entry->text` provides
    // the UTF-8 header title; `entry->confirm` is not invoked. Returns the native item, or NULL if called outside a
    // `register_config_tab_provider` callback or if the game profile does not provide section header addresses.
    void* (*menu_add_config_header)(void* menu, const FefwMenuEntry* entry);

    // (appended to version 3; check `size`) Returns the lowercase 64-hex-char NSO Build ID of the running game
    // `main` module, or "" if unknown. Allows a single plugin binary to select per-version addresses/offsets at
    // runtime.
    const char* (*get_main_build_id)(void);
} FefwApi;

#define FEFW_SETTINGS_NOT_READY (-2)

// Read-only host runtime status service registered under FEFW_RUNTIME_STATUS_SERVICE_V1 via api->get_service().
// Allows plugins to inspect whether dynamic code patching (e.g. KAC-patched main.npdm on Switch) is active and how
// many sibling code plugins were skipped in static-fallback mode, without breaking FefwApi ABI.
#define FEFW_RUNTIME_STATUS_SERVICE_V1 "fefw.runtime_status.v1"

typedef struct FefwRuntimeStatusV1 {
    uint32_t version;               // 1
    uint32_t size;                  // sizeof(FefwRuntimeStatusV1)
    uint8_t dynpatch_required;      // 1 on Switch hybrid/dynamic builds, 0 on PC / static-only builds
    uint8_t dynpatch_available;     // 1 if dynpatch initialized (or not required), 0 if unpatched main.npdm
    uint16_t skipped_plugin_count;  // .nro code plugins skipped because dynpatch was unavailable
    uint16_t loaded_plugin_count;   // code plugins loaded so far (updated as each plugin initializes)
    uint16_t static_mid_hook_count; // static IPS mid-hook sites compiled into the host
    const char* runtime_alert;      // sticky host diagnostic string, or NULL when healthy
} FefwRuntimeStatusV1;

typedef int (*FefwPluginMainFn)(const FefwApi* api);

#ifdef __cplusplus
}
#endif
