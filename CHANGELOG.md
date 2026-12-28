# Changelog

All notable changes to this project are documented here. Versions follow [Semantic Versioning](https://semver.org/).

> **ABI compatibility policy:** `FefwApi` (`FEFW_PLUGIN_API_VERSION = 3`) and `FefwHostGameConfig`
> (`FEFW_NXMOD_HOST_ABI_VERSION = 1`) are strictly append-only. Any release that breaks binary compatibility
> includes a **`### Breaking changes`** subsection; releases without one remain backward-compatible with plugins
> built against earlier `0.3.x+` releases (see [`docs/PLUGIN_ABI.md`](docs/PLUGIN_ABI.md)).

## [Unreleased]

## [0.9.1]

- Fixed on PC: `zstd_deltas`, `file_aliases` and `bntx_aliases` can now be built from a file of the game itself, as on Switch.
  Before, only files shipped by a mod could be the source, and the target stayed empty. On PC the target's path must sort
  after the path of its source.

## [0.9.0]

- New manifest section `effect_data_patches` extends the effect registry (`Effect/Data/data_effect.elf`) in memory:
  it adds particle categories and clones effect entries under new names. Mods no longer have to ship a full copy of
  the file, and several mods can extend it. Older runtimes ignore the section.
- `classes[].exam.return_seal` sets whether a class returns its exam seal. Rank 5 classes now return it by default,
  like the vanilla ones; set it to `false` to keep the old behaviour. Other ranks are unchanged.

## [0.8.2]

- New manifest sections `bfcpx_patches`, `bprop_patches`, `mapl_patches` and `voice_bank_patches` extend composite
  fonts, property archives, map layouts and voice banks in memory. Mods no longer have to ship full copies of these
  files, and several mods can extend the same one. Older runtimes ignore the sections.

## [0.8.1]

- PC: `reliance.pchtxt` and `reliance.sites` write `@nsobid` with 32 or 40 hex digits (NSO zero padding trimmed),
  so EmblemWeave's Set up no longer stops with `@nsobid needs 32 or 40 hexadecimal digits`.

## [0.8.0]

- One build can now support several game versions on Switch and emulators too, not only on PC. The package has one
  `exefs/<main build id>.ips` per version, and the shared `subsdk9` and runtime pick the running version's
  addresses. Pass `--profile` more than once or add `--extra-profile`.
- A game profile secret can hold several versions (`game_profile.py encode a.json b.json`), and
  `game_profile.py extract` makes the profile of another version from its `exefs`. The release workflow now ships
  the per-version `reliance_<build id>` files in the PC package.
- The bootstrap checks the sdk before it uses the profile's sdk offsets. With another sdk the game starts without
  the runtime and the log says why.
- `version.json` of the Switch package lists the supported versions in `game_build_ids`.
- Fixed inline hooks and the unsigned `Reliance.bin` pairs on ObeliskChamber. The PC DLL only looked for the lifted
  site list as `<game id>.sites`; it now also finds `<executable name>.sites` and `ObeliskChamber.sites`.
- The PC DLL now recognises the game version from its code when the lifted site list has no `@nsobid` line, as on
  EmblemWeave. Before, `Reliance.bin` was limited to 256 rows there and plugins assumed the first version they support.
- `sarc_patches` members accept `"variants"`: replacements made for other game versions of the same archive member. The
  runtime uses the one whose `base_size` / `base_crc32` matches. Older runtimes ignore the key.

## [0.7.3]

- Fixed a post-battle crash when merged `Reliance.bin` tables exceed 256 support rows. With the four pair
  loads in the game profile, PC and Switch now support up to 362 rows. The overlay rejects tables above the
  verified limit. On PC, run **Set up** after installing the updated package.

## [0.7.2]

- Raised `SettingsStore::kMaxEntries` from 64 to 256 and logged a warning when the store overflows.
- Rebuilt the Switch/emulator release against the updated static-fallback game profile.

## [0.7.1]

- Rebuilt the Switch/emulator release against the updated static-fallback game profile.

## [0.7.0]

- Fixed `nx/src/nx_dynpatch.cpp` virtual-address allocation for `svcMapProcessMemory` (`KMemoryState::SharedCode`):
  previously mapped into `AliasRegion` (InfoType 2/3), which Horizon OS, Eden/Yuzu/Citron, and Ryujinx reject with
  `ResultInvalidMemoryRegion` (`0xDC01`). Dynamic mappings now search `AslrRegion` (InfoType 12/13) while strictly
  excluding both `AliasRegion` and `HeapRegion` (`InfoType` 4/5), verified by host unit tests on shared
  `subtract_va_spans` / `pick_va_gap` helpers.
- Emulators (Eden, Citron, Ryujinx, Yuzu forks) now run dynamic `.nro` code plugins out of the box with **no
  `exefs/main.npdm` patch required**; `tools/build_emulator_mod.py` now omits `exefs/main.npdm` by default (opt-in via
  `--with-npdm` or `--npdm <path>` for strict KAC kernels such as real Switch Atmosphere).
- Added optional `skill_row_limit` parameter to `synthesize_vfs_file` (`vfs_overlay.h`/`vfs_overlay.cpp`) and
  plumbed the plugin-probed skill-index mask (`"fefw.skill_mask_logged"`) on PC and Switch hosts: `Skill.bin`
  syntheses exceeding 4,096 rows no longer emit a false `[WARN]` when a widened (e.g. 15-bit) skill-index patch
  is active or before plugins have probed the binary, while still warning when rows exceed a confirmed active limit.
- Added optional `static_fallback_plugins` allowlist to hooks/game profiles (`tools/game_profile.py`,
  `tools/build_emulator_mod.py`, `nx/src/nx_game_hooks.cpp`): in Switch `--hook-mode hybrid`, if `dynpatch` is
  unavailable (e.g. strict KAC kernel without patched `exefs/main.npdm`), plugins explicitly allowlisted in the
  profile (whose hooks are compiled into static IPS slots) still load cleanly while remaining dynamic `.nro` plugins
  are skipped without loading.
- Added the read-only `FEFW_RUNTIME_STATUS_SERVICE_V1` (`"fefw.runtime_status.v1"`, `FefwRuntimeStatusV1`) service
  exposed via `api->get_service()` on both Switch and PC hosts so plugins can detect static-fallback mode, read the
  exact skipped plugin count, and display an in-menu diagnostic alert.

## [0.6.2]

- Added optional per-row `_row_key` support on `APPEND_GROUP_ROWS` and `SET_GROUP_ROWS` (and `row_key` on `INSERT_GROUP_ROW` / `UPSERT_GROUP_ROW`) so grouped table rows with distinct record-header keys preserve their exact keys during synthesis.

## [0.6.1]

### Generic SARC patching & table operations
- Added `sarc_patches` manifest support (`patch_sarc_files`) to replace or insert arbitrary members inside SARC /
  `.arc.zst` archives in memory, rebuilding SFAT/SFNT while preserving untouched siblings via zero-copy views and
  maintaining 4 KiB (`0x1000`) alignment for `BNTX`, `BNSH`, and `FFNT` members; `build_emulator_mod.py` stages
  referenced `sarc_patches` resources (including `.bflyt` and `.bflan`).
- Added optional `base_size` and `base_crc32` guards (`SarcFilePatch`, `crc32_ieee`) to `sarc_patches`, emitting
  `[WARN]` diagnostics when multiple mods overwrite the same member or when an incoming base member has already been
  modified.
- Added the batched `APPEND_GROUP_ROWS` table patch operation (`GameTable::append_group_rows`, single O(N) insert and
  renumber) and optional `occurrence` filtering on `PATCH_ROW_WHERE` and `PATCH_GROUP_ROW_WHERE`.

### Runtime compatibility, caching & docs
- Raised the Switch/NX synthesized-file idle LRU cache limits from 16 MiB total / 8 MiB per file to 32 MiB total /
  16 MiB per file so larger recompressed archives stay cached across opens.
- Reduced PC VFS overlay log noise (`nxmod_runtime_patcher.cpp`) by summarizing bulk alias/delta edits
  (`VfsOverlayPlan::is_bulk_target`), logging per-file structural edits at DEBUG, listing applied mods on one line,
  and routing `[WARN]` / `[ERROR]` prefixes from synthesis notes and `api->log` to the corresponding host log level.
- Added [`docs/PLUGIN_ABI.md`](docs/PLUGIN_ABI.md) documenting `FefwApi` (`v3`) and PC `FefwHostGameConfig` (`v1`)
  append-only ABI compatibility guarantees, version history, and minimal plugin examples, along with release-note
  guidance for PC `.sites` updates.

## [0.6.0]

### Decoupled hybrid dynamic hooks & clean-room NPDM patcher
- Added `--hook-mode hybrid` as the new default for the Switch/emulator NRO build: the `main` IPS keeps only the
  core runtime menu hooks (e.g. `system_menu` + 5 Options-tab sites) static, while every plugin registers its own
  hook sites directly via `api->register_mid_hook_at(va, expected_insn, order, fn, user)` against on-demand 64 KiB
  dual-mapped dynamic trampoline pools (up to 262,144 sites, completely decoupled from `FEFW_GAME_PROFILE`).
- Added `--no-npdm` and profile-only builds without a local `main.npdm` so public releases never redistribute
  copyrighted game files. When a user runs code plugins without a patched `exefs/main.npdm`, Hybrid mode keeps data
  mods and the Options > Mods menu working and displays a sticky diagnostic alert (`set_runtime_alert`) in the Mods
  tab (`patch main.npdm for code mods`).
- Added standalone clean-room C++ CLI `fefw_npdm_patcher` (`include/fefw_foundation/npdm_patcher.h`,
  `tools/npdm_patcher.cpp`, shipped alongside `tools/npdm_patcher.py` in GitHub releases): drag a dumped vanilla
  `main.npdm` (or `exefs/` folder) onto `fefw_npdm_patcher.exe` to generate `FEFW_RuntimePatcher/exefs/main.npdm`
  without modifying the original dump.
- PC recompilation DLL (`dll/nxmod_runtime_patcher.cpp`): `register_mid_hook_at` now attaches directly to any lifted
  inline / mid / entry site without requiring prior `g_sites` registration, giving Switch and PC full API symmetry.
- `version.json` on Switch now records `hook_mode` and `has_npdm` alongside `profile_sha256`.

## [0.5.1]

### Release workflow
- Release builds now run the same gates as CI on main before publishing: the Windows DLL check (no AVX-512,
  VERSIONINFO; shared as `tools/check_windows_dll.ps1`) and `tools/check_public.py`.
- The CHANGELOG check skips the release PR (`release/next`); its expected red CI run is documented.

## [0.5.0]

### Automated releases
- Auto release workflow: keeps a release PR (`release: vX.Y.Z`, branch `release/next`) up to date with the
  Unreleased notes; merging it tags the version and publishes it through the Release workflow. Patch by default,
  `<!-- release: minor -->` / `major` under Unreleased for bigger bumps (`tools/release_pr.py`).
- Release workflow: callable with a tag (`workflow_call` / `workflow_dispatch`), re-runs replace the assets of an
  existing release, and every release ships `SHA256SUMS`.
- Switch builds record `profile_sha256` in `version.json`: the fingerprint of the game profile they were built from
  (`tools/game_profile.py hash`), so packagers can check a release matches their hooks.

### Versions you can compare
- Every build has a unique version: `0.4.0` at the release tag, `0.4.0+5.gab12cde` for a build 5 commits later
  (`.dirty` with uncommitted changes). `tools/fefw_version.py` and `cmake/FefwVersion.cmake` apply the same rule.
- Packages carry `FEFW_RuntimePatcher/version.json` (version, release, commit, dirty, platform, build time); the
  Windows DLL has a version resource (Explorer > Properties > Details).
- The last row of the in-game Options > Mods tab shows `RuntimePatcher <version>`, and the load log prints the full
  version on Switch and PC.
- Mod manifests can declare `"requires_runtime": ">=0.4.0"`. An older RuntimePatcher still applies the mod, logs a
  warning naming it and adds "(1 mod needs a newer version)" to the Mods tab row.
- New API: `fefw_foundation::runtime_version()` and `check_runtime_requirement()` (`version.h`),
  `VfsOverlayPlan::runtime_warnings`, `MenuHost::register_runtime_info_row()`. `FEFW_VERSION` stays the plain
  release (`VERSION`); only `src/version.cpp` sees the full build version.

### Releases and CI
- Releases also publish `FEFW_RuntimePatcher-pc-<version>.zip` (the generic x86-64 DLL), check that the build
  version is exactly `VERSION` and that `CHANGELOG.md` has its section, and say how to tell which copy is newer.
- CI: Windows DLL must have no AVX-512 code and carry its version resource; CMake and Python must agree on the
  version; `tests/test_fefw_version.py`; `tools/check_public.py` keeps absolute game addresses, hard-coded
  `FEFW_GAME_*` values and (optional secret `FEFW_PRIVATE_TERMS`) private names out of the repository; pull
  requests that change code must add a CHANGELOG line (label `no-changelog` to skip).
- README: "Which RuntimePatcher do I have?" and "For mod authors" sections, latest-release badge.

## [0.4.0]

Plugin API changes in this release: rebuild and redeploy plugins together with the runtime.

### Plugin API
- Added `register_mid_hook_ordered`: priority-ordered mid-hook lists (lock-free, double-buffered) with a per-thread
  re-entrancy guard on Switch. PC DLL dispatch uses the same ordering.
- Added `vfs_list_dir`, settings `read_blob` / `write_blob`, and a plugin service registry
  (`register_service` / `query_service`).
- Added a generic Options "Mods" tab provider API (`register_config_tab_provider`).
- Added Options-tab section headers (`menu_add_config_header`, `FefwApi` version 3, size-checked) and scroll-safe
  refresh: off-screen rows are marked dirty instead of refreshed, scrolled rows and headers reposition cleanly,
  and config-tab setup stays valid when PC plugin DLLs of different versions are mixed.

### Hooks and loader
- Added `--hook-mode dynamic` for the Switch/emulator build: the exefs IPS only redirects the PLT entries, and
  `runtime_patcher.nro` installs mid-function hooks at runtime from on-demand trampoline pools (no fixed site cap).
  Needs a KAC-patched `main.npdm`, generated by the new `tools/npdm_patcher.py`. `--hook-mode static` stays the
  default.
- Compacted Switch static mid-hook stubs to 20 bytes each and raised the static mode limit from 128 to 144 mid-hook sites.
- PC host: added inline hook mode and verification of lifted hook sites against the game profile.

### Data overlays
- Expanded the declarative table and asset operations of the VFS overlay engine and `bntx_patcher`, chained
  Stage-0 edits, and added discovery of script `data.json` files.
- The VFS overlay logs the `Skill.bin` row index range each mod adds when it synthesizes the table.

### Build
- `build_emulator_mod.py` builds incrementally (only changed sources and files are recompiled and synced), builds
  mods in parallel and prints progress.
- The Windows x64 code-mod DLL build fails at compile time when CPU-specific targets (SSE3+, AVX/AVX2/AVX-512, BMI,
  FMA...) are enabled, so a redistributed DLL cannot crash other PCs with `0xC000001D` (illegal instruction).
  Opt out for a machine-specific local build with `-DFEFW_REQUIRE_PORTABLE_X64=OFF` (#1, thanks @kazusa000).

### Fixes
- Table loader validates sheet root relocations, and BNTX string lookups are bounds-checked.
- `upsert_keyed_row` with a clone source gives the new row a line number after all existing rows instead of the
  donor's, so loaders that sort by line no longer insert cloned rows into the middle of the table.
- Fixed a save-data mount leak on Switch when settings are written.

### Asset overlays and staging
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
