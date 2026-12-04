# Changelog

All notable changes to this project are documented here. Versions follow [Semantic Versioning](https://semver.org/).

## [Unreleased]

- Fixed PC host `call_game` / `call_game_sret` (`dll/nxmod_runtime_patcher.cpp`) leaking the active hook's link
  register (`x30`) into nested guest calls: save, zero, and restore `x30` around `call_guest` so callee entry-hooks
  that check caller LR do not misidentify plugin-originated calls as native call sites.
- Added automatic main-worktree fallback for gitignored `romfs/` assets in `build_emulator_mod.py`:
  when building from a linked git worktree, gitignored files under `romfs/` in the main checkout are
  staged into `<pkg>/romfs/` unless already present in the worktree (tracked deletions/edits in the
  worktree are never overwritten).
- Fixed `build_emulator_mod.py` staging for virtual VFS targets (`file_aliases`, `bntx_aliases`, `zstd_deltas`):
  emit 0-byte placeholder files in staged `<pkg>/romfs/` so PC recompilation runtimes (`edit_file`) and Switch
  `nn::fs::GetEntryType` probes see the target paths and invoke RuntimePatcher synthesis.
- Added `zstd_deltas` manifest section to the VFS overlay engine (plus `zstd_decompress_with_prefix` /
  `zstd_compress_with_prefix` helpers), allowing mods to ship zstd prefix-compressed deltas against a shared
  base asset instead of duplicating shared geometry/textures across dozens of `.bfres.zst` files.
- Added `voice_index_patches` manifest section to the VFS overlay engine for incremental patching of XOR-0xFF
  stream index files (`Sound/V_*.bin`), eliminating multi-megabyte full-file copies and letting multiple voice
  mods stack without overwriting each other.
- Added `file_aliases` and `bntx_aliases` manifest sections to the VFS overlay engine (plus standalone
  `rename_bntx_textures` / `list_bntx_textures` helpers in `bntx_patcher`), allowing mods to share one source file
  or standalone `.bntx`/`.bntx.zst` texture across many virtual paths with in-memory texture renaming instead of
  duplicating multi-megabyte assets on disk.
  - Switch/emulator (`nx_fs_hook.cpp`): virtual alias targets can be opened without placeholder files on disk.
  - PC DLL (`nxmod_runtime_patcher.cpp`): `on_edit` resolves cross-file alias sources from mounted mod overlays.
- Table patches can target a sheet by name: `"sheet_name"` (matched against the sheet's name) wins over the
  numeric `"sheet"`. A numeric `"sheet"` now skips unnamed, empty placeholder sheets, so a table that another mod
  rewrote with an extra sheet no longer sends patches to the wrong sheet.

## [0.3.3]

- Fixed `subsdk9` `find_main_base()` (`nx/boot/boot.c`) failing with `[FEFW-BOOT] main module not found`:
  - Fixed little-endian `"MOD0"` magic typo (`0x304F444D` `"MDO0"` -> `((u32)'M' | 'O'<<8 | 'D'<<16 | '0'<<24)`).
  - Replaced `svcQueryMemory(0)` scan (which hit Horizon's synthetic `Inaccessible` block below `0x8000000` and
    terminated immediately on iteration 0) with a downward scan from `subsdk9`'s own code address plus an upward
    fallback.

## [0.3.2]

- Made the Switch/emulator NRO bootstrap (`subsdk9` + `main` IPS) completely layout-independent: `subsdk9` now
  locates `main` dynamically via `DT_INIT` (`svcQueryMemory`) and writes its dispatch pointers into a 16-byte slot
  in `main`'s `.bss` tail, while all IPS branches stay strictly inside `main`'s `.text` tail padding. Eliminates
  `layout.subsdk9` so a single build boots cleanly whether or not extra `subsdk3..8` modules are present (and falls
  back gracefully to the original PLT if `subsdk9` is absent).
- Switch/emulator plugin loader (`nx_game_hooks.cpp`): added legacy API v2 fallback when a third-party plugin's
  `fefw_plugin_main` rejects API v3, including a compatibility `get_buttons()` slot at `+0x60` backed by per-frame
  accumulated npad state.
- Inter-plugin `ServiceRegistry` (`register_service` / `get_service`) and nested slash-separated subgroup paths in
  `MenuHost`.

## [0.3.1]

- Fixed Switch runtime linking against saved game profiles (the `v0.3.0` Release CI failure): removed the
  `std::strpbrk` libc import from `SettingsStore::set` in `src/plugin_host_core.cpp` so builds no longer require
  `strpbrk` in the game profile's export table.

## [0.3.0]

- Unified plain-text overlay manifests: packaged mods now ship a single `romfs/GameData/Classes/<id>.json`
  shared by PC and Switch/emulator (large data-only manifests > 256 KiB without `classes` are emitted compactly).
  `discover_mods_in_overlay` checks `GameData/Classes/*.json` first and skips redundant parent `manifest.json`
  lookups, eliminating duplicate JSON parsing on PC while keeping legacy `*.delta` and source `manifest.json`
  compatibility. Deprecated `tools/fefw_delta.py` removed.
- Shared plugin host core (`MenuHost` and `SettingsStore`) extracted into `fefw_class_foundation`, and
  `fefw_runtime_patcher.dll` now exports the singleton PC `FefwApi` host (`fefw_nxmod_host_attach`) so code-plugin
  DLLs share one menu/settings/hook host without duplicating it.
- Per-class `localization` blocks are now supported inside `classes[]` entries for multi-class manifests (falling back
  to the root `localization` table).
- Switch runtime performance & capacity:
  - Raised `MAX_MID_HOOKS` from 64 to 128 (`fefw_mid_0` .. `fefw_mid_127`).
  - Cached resolved NRO hook targets in `subsdk9` and added a lock-free `nn::fs` fast path.
  - Added readable memory region caching, zero-alloc `OpenFile` target filtering, and an LRU cache for synthesized files.
- Shared System menu groups and nested subgroups: `register_menu_group_provider(group_name, fn, user)`,
  `register_menu_group_provider_ordered(group_name, order, fn, user)`, and `register_menu_subgroup_provider(...)`
  (appended to plugin API version 3) merge providers from separate plugins under one top-level System settings submenu
  and shared nested submenus in ascending `order`.
- New table op `APPEND_MATRIX_ROW`: appends a row to a square "row x row" sheet (one array entry per row, in row
  order) and pads every existing row's array with its pair value (`pair`: `default` + per-key values), so several
  mods can each add a row.
- `APPEND_ROW` takes `"allow_duplicate": true` to skip its column-0 duplicate check (keyless continuation rows
  that legitimately repeat column 0, e.g. `[]`).
- `APPEND_ROW` takes `"clone_from_where": {"column": N, "equals": "..."}`: the template is the first row whose
  string column equals the value, and the new row goes right after it (keeps sectioned sheets such as Variable in order).

## [0.2.0]

- Game profiles can list up to 64 mid hook sites (was 16): the runtime exports `fefw_mid_0` .. `fefw_mid_63`.
- GitHub Actions updated to the Node 24 versions (checkout v7, setup-python v7, cache v6, upload-artifact v7).
- NRO loader: the bootstrap (PLT redirect and mid hook stubs, nn::ro loader) moved out of main's unused .text tail
  into its own module, `FEFW_RuntimePatcher/exefs/subsdk9`. The tail fit only about 20 mid hook sites; the module has
  no such limit and also has writable data. The loader maps subsdk9 right after main's `subsdk0..8`, at a fixed
  distance from main (`layout.subsdk9` in the game profile; saved profiles must be rebuilt), so main reaches it with
  plain `b` and the module needs no relocations. Eden does not layer new exefs files from `load/`, so deploy copies `subsdk9` into the game exefs.
- Mod texture files (`data`, `texture`, `icon_texture`, ...) are found in packaged mods too. When a package was read
  through its root `manifest.json` (the PC build), the runtime looked only in `<package>/resources/`, while packages
  ship them in `romfs/GameData/Classes/resources/`; the files were missed and the donor texture was kept (new
  portraits and icons showed the donor's picture). Lookup order now: the manifest's optional `resources_dir`
  (relative to the manifest), `resources/`, then `romfs/GameData/Classes/resources/`.
- MSBT patching: adding new labels now also extends the per-message TSY1 (style) and AOCM sections, so their entry
  counts match TXT2. A new entry takes its template label's values, otherwise the file's most common style.
  Previously these sections kept the old count, and other tools that validate MSBT files rejected the output.
- Plugin menu rows can take Left / Right: `menu_set_step(item, fn)` (appended to plugin API version 3) calls `fn`
  with -1 / +1; returning 1 marks the value as changed, as on the game's own setting rows.
- Plugin settings: `settings_get` / `settings_set` (appended to plugin API version 3) keep plugin options across
  boots. The Switch runtime stores them in the game's save data (`save:/fefw_settings.ini`).
- Plugin API version 3: `call_game(addr, args, nargs)` calls a game function. On the Switch it is a plain call; a host
  where game code does not run natively routes it through its own call mechanism, so plugins that call the game only
  through it can be built for both.
- Code-mod DLL `fefw_runtime_patcher.dll` for PC recompilation runtimes that load `mods/<name>/exefs/*.dll`
  (interface version 3+): the same data overlay, applied through the runtime's file edits. Native plugins are not
  loaded there.
- Mid-function hooks are generic: hook sites and their names come from the game profile, and plugins subscribe by
  name with `register_mid_hook(name, fn, user)` (plugin API version 2).
- The game title id is an input (`--title-id`, `FEFW_TITLE_ID`, or `title_id` in the hooks file / profile).

## [0.1.1]

First public release.

- Runtime data overlay for GameData tables, MSBT messages and icon archives, driven by mod manifests.
- NRO loader (default) and static `subsdk9` loader; native code plugins.
- Game-version-specific values come from a game profile, not from this repository.
- Build and deploy tool for Windows, Linux and macOS.
