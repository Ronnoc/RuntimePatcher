# FEFW RuntimePatcher

[![CI](https://github.com/Ronnoc/RuntimePatcher/actions/workflows/ci.yml/badge.svg)](https://github.com/Ronnoc/RuntimePatcher/actions/workflows/ci.yml)
[![Latest release](https://img.shields.io/github/v/release/Ronnoc/RuntimePatcher?sort=semver)](https://github.com/Ronnoc/RuntimePatcher/releases/latest)

A runtime data patcher for **_Fire Emblem: Fortune's Weave_** on Switch 2 emulators (Eden / Citron).

It loads after boot, hooks the game's file access and patches game data in memory, so mods ship small
declarative deltas instead of whole replacement `GameData/*.bin`, `Msg/*/*.msbt.zst` or `Layout/Textures/*.arc.zst` files.

> **Disclaimer.** This is an unofficial fan project, not affiliated with or endorsed by Nintendo or Intelligent
> Systems. It contains no game code or assets. Use it only with a copy of the game you own, dumped from your own
> console, and don't share game files. Provided as is, without warranty: back up your saves. See [LEGAL.md](LEGAL.md).

## Install (prebuilt)

Download `FEFW_RuntimePatcher-<version>.zip` from [Releases](https://github.com/Ronnoc/RuntimePatcher/releases),
unzip it into `<emulator>/load/<title id>/` and enable `FEFW_RuntimePatcher` in the emulator's add-on list.
Each release is built for one game version (noted in the release); other versions need a source build.
PC recompilation runtimes: use `FEFW_RuntimePatcher-pc-<version>.zip` (see [PC recompilation runtimes](#pc-recompilation-runtimes-dll)).

### Which RuntimePatcher do I have?

Several mod packages may bring their own copy of RuntimePatcher. Only one can be installed, so keep the **newest**:

- `FEFW_RuntimePatcher/version.json` in every package (`"version"`, plus the git `"commit"` it was built from);
- in game: the last row of Options > **Mods** reads `RuntimePatcher 0.4.0`;
- Windows: right-click `fefw_runtime_patcher.dll` > Properties > Details > Product version;
- the log: `[FEFW] RuntimePatcher 0.4.0 (NRO) loaded` (Switch) or `FEFW RuntimePatcher 0.4.0` (PC).

Compare the part before `+`: `0.4.1` is newer than `0.4.0+12.gab12cde`, which is newer than `0.4.0`. A version like
`0.4.0+12.gab12cde` is a build made 12 commits after the 0.4.0 release (`.dirty`: with uncommitted local changes).
Releases are backwards compatible with mods made for older ones, so the newest version is always the right choice.
If a mod needs a newer RuntimePatcher than the installed one, the Mods tab row says
`RuntimePatcher 0.4.0 (1 mod needs a newer version)` and the log names the mod and the version it needs.

To hear about new releases: on GitHub, **Watch > Custom > Releases**.

## Features

- **Multiple mods side by side, no merging.** Each mod ships a `manifest.json`, packaged as
  `romfs/GameData/Classes/<mod_id>.json` (plain-text JSON shared by PC and emulator; legacy `.delta` is still
  supported) or directly alongside script mods as `romfs/fefw/scripts/<mod_id>/data.json` (respecting sibling
  `script.json` `"enabled": false`). At runtime `Job.bin`, `Skill.bin`, `AssetTable.bin`,
  `Msg/<lang>/*.msbt.zst`, `Layout/Textures/Icon_*.arc.zst`, and standalone `.bntx`/`.bntx.zst` assets are read from
  the active RomFS (including any other mod's replacement files), patched and served from memory.
- **Rich declarative table ops & field-name addressing.** `table_patches` supports `APPEND_ROW`, `PATCH_ROW`,
  `DELETE_ROW`, `INSERT_GROUP_ROW`, `UPSERT_GROUP_ROW`, `PATCH_GROUP_ROW_WHERE`, and `DELETE_GROUP_ROW`. Columns may
  be addressed either by numeric index or exact BDAT field name, and `column_ops` supports cooperative multi-mod
  mutations (`ARRAY_APPEND_UNIQUE`, `ARRAY_APPEND`, `ARRAY_REMOVE`, `FLAGS_OR`, `FLAGS_AND_NOT`) so multiple mods
  can modify the same row without overwriting each other.
- **Stage-0 asset chaining (`file_aliases`, `bntx_aliases`, `zstd_deltas`).** Manifests can map multiple virtual
  RomFS paths to a single shared source file (`file_aliases`, up to depth 4 with cycle detection), share one
  standalone `.bntx`/`.bntx.zst` while renaming its internal texture name (`bntx_aliases`), or reconstruct assets
  from prefix-compressed deltas (`zstd_deltas`). All Stage-0 outputs materialize before later stages, so cloned
  tables or assets can be patched cleanly by `table_patches` / `bntx_patches` / `bntx_replace`.
- **In-place texture replacement (`bntx_patches` & `bntx_replace`).** `bntx_patches` supports in-place texture
  replacement (`replace`, `linear` `"rgba8"`/`"bc7"` with automatic Switch 2 block-linear swizzling and multi-file
  SARC sibling preservation); `bntx_replace` replaces standalone `.bntx`/`.bntx.zst` textures directly.
- **Generic SARC member patching (`sarc_patches`).** Manifests can replace or insert arbitrary members inside
  SARC / `.arc.zst` archives (`"member": "file"` or `{"file": "...", "base_size"?: N, "base_crc32"?: "0x..."}`),
  emitting `[WARN]` diagnostics when two mods overwrite the same member or when an incoming base member has already
  been modified by an earlier mod. `"variants": [{"file", "base_size"?, "base_crc32"?}]` adds replacements for other
  game versions of the same member; the one whose guard matches the running game's member is used.
- **Incremental voice stream index (`voice_index_patches`).** Manifests can register new audio clips into
  `Sound/V_*.bin` stream indices at runtime instead of shipping full copies of the index files.
- **Structural asset patches.** For files that used to need a full copy. Each one adds to whatever the game would
  read, so several mods can extend one file; an entry that does not fit is skipped with a `[WARN]`.
  - `bfcpx_patches`: `{"/Font/X.bfcpx": {"fallback_fonts": ["__Y.bffnt"]}}` appends fonts that supply missing glyphs.
  - `bprop_patches`: `{"/Path/X.bprop": {"append": {"Item": [{...}]}, "unique_key"?: "Name", "key_order"?: [...]}}`
    appends records to a list. Integers are raw u32, `{"f32": 1.5}` is a float, arrays are counted lists.
  - `mapl_patches`: `{"/Map/X.mapl.zst": {"append_objects": [{"name", "model", "clone_from_model", "pos", "rot"?,
    "scale"?}]}}` places objects; parent, flags and quality tags come from the first object with `clone_from_model`.
  - `voice_bank_patches`: `{"/Sound/Data/Voice/X.elf.zst": [{"clone_from": "Abc0", "name": "Xyz0"}]}` copies a
    character's voice entries to a new id.
- **Vanilla data stays intact.** New table rows are appended; existing rows and indices are never moved.
- **No game file changes.** The default loader is a small `main` IPS that loads `runtime_patcher.nro` through
  the game's own `nn::ro`. A static `subsdk9` loader is available as a fallback.
- **Plugins.** Mods can ship native code plugins (see [`include/fefw_foundation/plugin_api.h`](include/fefw_foundation/plugin_api.h)
  and [`docs/PLUGIN_ABI.md`](docs/PLUGIN_ABI.md) for ABI guarantees, version history, and minimal examples).
- **Host library.** The C++20 core (`fefw_class_foundation`) also builds on PC for tooling, e.g. `fefw_table_dump`.

---

## Quick start (tested on Eden)

Prerequisites: Python 3.10+ (`pip install zbic lz4`), LLVM (`clang`, `ld.lld`; `winget install LLVM.LLVM`), CMake 3.25+ (host library only),
your own extracted game `exefs` (set `FEFW_GAME_EXEFS` or pass `--game-exefs`) and a hooks file
(`FEFW_GAME_HOOKS` / `--hooks`), or a saved game profile instead of both (`FEFW_GAME_PROFILE` / `--profile`).

```
python tools/fetch_third_party.py                 # once: musl + libc++ headers
python tools/build_emulator_mod.py all --deploy   # build foundation (NRO loader) + mods in ./mods, install
```

- **NRO loader (default):** `FEFW_RuntimePatcher` ships `exefs/<main build id>.ips`, `exefs/subsdk9` (the small
  unified bootstrap those branch into) and `romfs/fefw/runtime_patcher.nro|nrr`, loaded after boot through the game's
  own `nn::ro`. Three mid-hook installation modes are supported:
  - `--hook-mode hybrid` (default): `exefs/<main build id>.ips` keeps the profile's static hooks (core runtime menu
    hooks plus any optional fallback plugin sites, up to 144 total) static, while all code plugins install unlimited
    mid-function hooks lazily at runtime via `api->register_mid_hook_at()` (up to 262,144 sites across on-demand
    64 KiB RW+RX pools, decoupled from `FEFW_GAME_PROFILE`). **Works out of the box on emulators (Eden, Citron,
    Ryujinx, Yuzu forks) with no `exefs/main.npdm` patch required** (so Windows, macOS, Linux, and Steam Deck
    players need zero extra steps and avoid multi-mod `main.npdm` conflicts). Only strict Horizon kernels that enforce
    KAC SVC masks (such as real Switch CFW Atmosphere when `.nro` code plugins are installed) need a KAC-patched
    `exefs/main.npdm` — use `--with-npdm` / `--npdm <path>` when building locally, or run the bundled clean-room
    `fefw_npdm_patcher` / `tools/npdm_patcher.py` on your own dumped vanilla `main.npdm`. If `dynpatch` is
    unavailable on a strict kernel, data mods, the Options > Mods menu, and any plugin listed in
    `static_fallback_plugins` still work while remaining dynamic code plugins are skipped cleanly.
  - `--hook-mode dynamic`: `exefs/<main build id>.ips` redirects the 8 PLT entries and leaves all mid-hooks
    to be installed dynamically at runtime (no `main.npdm` needed on emulators;
    requires KAC-patched `exefs/main.npdm` on Atmosphere).
  - `--hook-mode static`: legacy IPS-only mode (up to 144 static mid-hook sites in `main`'s `.text` tail cave; no
    dynamic SVCs or `main.npdm` required on any target).
  All three modes share the exact same unified `exefs/subsdk9` and plugin `.nro` files.
- **Several game versions:** `--extra-profile <file>` (repeatable) adds more game versions to the same package: one
  `.ips` per build id, and `subsdk9` and the runtime pick the running version. See
  [docs/GAME_PROFILE.md](docs/GAME_PROFILE.md#several-game-versions).
  Atmosphere loads `subsdk9` from the add-on's exefs; Eden started from a loose exefs folder does not layer new exefs
  files, so deploy also copies `subsdk9` next to the game's `main` (`FEFW_GAME_EXEFS`). No rtld patch.
- **Static loader (fallback):** `--loader static` installs `subsdk9` into the game's `exefs/`.
- `--deploy` copies the packages into `<emulator user folder>/load/<title id>/` for every installed
  emulator (`%APPDATA%/eden` on Windows, `~/.local/share/eden` on Linux, `~/Library/Application Support/eden`
  on macOS; same for citron and others). Set `FEFW_EMU_DIR` to choose the folders yourself.
- Eden log filter: `*:Info Debug.Emulated:Debug` to see `[FEFW]` / `[FEFW-BOOT]` messages.
- Targets: `all` | `foundation` | `mods` | `probe` (NRO diagnostic). `--clean` wipes `build/nx`.

Mods kept outside this repo (e.g. when it is used as a git submodule):

```
python tools/build_emulator_mod.py all --mods-dir ../my_mods --out-dir .. --deploy
```

`FEFW_MODS_DIR` / `FEFW_OUT_DIR` / `FEFW_GAME_EXEFS` env vars do the same.

Host library (also usable via `add_subdirectory`, target `fefw_class_foundation`):

```
cmake -S . -B build/host && cmake --build build/host --config Release
ctest --test-dir build/host -C Release       # unit tests (no game data needed)
```

To add a new class, follow [`docs/ADDING_A_NEW_CLASS.md`](docs/ADDING_A_NEW_CLASS.md).

---

## PC recompilation runtimes (DLL)

On PC runtimes that load code mods as DLLs from a mod's `exefs/` folder (exports `nxmod_early` / `nxmod_init`,
interface version 3 or later), the data overlay runs as `fefw_runtime_patcher.dll` instead of the NRO loader:

```
cmake -S . -B build/host -A x64   # Visual Studio generator, default x64 (SSE2) code generation
cmake --build build/host --config Release --target fefw_runtime_patcher
```

The Visual Studio build produces `build/host/Release/fefw_runtime_patcher.dll`.
For redistribution, target generic x86-64 when compiling **and linking** the Windows DLL and its dependencies.
A DLL built for the packager's CPU can fail at startup with `0xC000001D` (illegal instruction) on another PC.
With GCC or Clang, use `-march=x86-64` instead of `-march=native`. With Zig, pass
`-target x86_64-windows-gnu -mcpu=baseline` to both `zig cc` and `zig c++` (including the final link).
The Windows DLL build rejects common above-baseline compiler targets by default. If you supply a prebuilt
`FEFW_ZSTD_TARGET`, check its CPU target separately. For an intentionally machine-specific local build,
configure with `-DFEFW_REQUIRE_PORTABLE_X64=OFF`.

Install it as `<mods>/FEFW_RuntimePatcher/exefs/fefw_runtime_patcher.dll` and put the class mods beside it as usual
(`<mods>/<mod>/romfs/GameData/Classes/<id>.json`, or legacy `.delta` / `manifest.json`). At load it scans every
installed mod's `romfs/` and registers a file edit for each file the mods patch; the runtime hands over each file as
it stands (the game's or another RomFS mod's) and serves the patched bytes. The base DLL needs no game profile.
For more than 256 support rows, see [Reliance pair indices](docs/GAME_PROFILE.md#reliance-pair-indices).
Native plugins (`romfs/fefw/plugins/*.nro`) are Switch code and are not loaded on PC.
PC code plugins attach to the singleton `FefwApi` host via `fefw_nxmod_host_attach` (see
[`docs/PLUGIN_ABI.md`](docs/PLUGIN_ABI.md)). Standalone PC DLLs that call `NxModApi` directly do not depend on
RuntimePatcher's host ABI. Whenever you update the PC recompilation runtime or add/update a mod with `.sites` files,
re-run the launcher's **Set up** step so all hook sites are lifted.

## Repository layout

```
include/fefw_foundation/   public C++ API (GameTable, MSBT, BNTX patchers, VFS overlay)
src/                       portable C++20 implementation (host + Switch)
nx/                        runtime: crt0.S (MOD0, NRO header gap), link.ld, src/nx_fs_hook.cpp (nn::fs hooks,
                           static + NRO), src/nx_runtime.cpp (svc glue, sdk lookup), src/nx_cxx_support.cpp
nx/boot/                   NRO bootstrap placed in main: PLT redirect stubs + nn::ro loader (boot_stubs.S, boot.c)
nx/probe/                  minimal NRO used by the `probe` target
mods/<id>/                 your mods (not included): manifest.json, resources/, optional plugin src/
tools/build_emulator_mod.py  cross-compile the runtime, package mods, deploy
tools/nso_tool.py          NSO/NRO utility: elf2nso, elf2nro, mknrr (Switch 2 NRR), dynamic symbol dump
tools/nro_bootstrap.py     builds the main bootstrap IPS (PLT/GOT analysis, nx/boot link, IPS32)
tools/fetch_third_party.py fetches pinned musl / libc++ headers into third_party/
tests/unit_tests.cpp       host unit tests (ctest)
docs/ADDING_A_NEW_CLASS.md step-by-step class authoring guide + pitfalls
docs/TABLE_FORMAT.md       GameData table (.bin) container format
docs/GAME_PROFILE.md       game-version-specific values: hooks file, saved profile, CI secret
docs/PLUGIN_ABI.md         plugin & PC host ABI guarantees, version matrix, migration examples
tools/game_profile.py      game profile helpers (encode a profile for the CI secret)
```

Generated (git-ignored): `build/` (`build/nx` module objects + `gen/fefw_sdk_offsets.h`, `build/host` CMake),
`release/emulator_ready/` (packages), `third_party/`.

---

## Game profile

Addresses that depend on the game version are not in this repository. A build reads them from your game files plus
a hooks file, or from a saved profile: see [docs/GAME_PROFILE.md](docs/GAME_PROFILE.md).

---

## For mod authors

- **Depend on RuntimePatcher, don't fork it.** Link the [latest release](https://github.com/Ronnoc/RuntimePatcher/releases/latest)
  from your mod page and say which version you need. If you bundle it, ship the release zip's `FEFW_RuntimePatcher`
  folder unchanged (with its `version.json`), so players can compare copies.
- **Declare the version you need** in your mod's manifest (`romfs/GameData/Classes/<id>.json` or `manifest.json`):
  ```json
  { "id": "my_mod", "requires_runtime": ">=0.4.0", ... }
  ```
  An older RuntimePatcher still applies the mod but names it in the log and in the Options > Mods tab row, so
  players know to update. `"0.4.0"` means the same as `">=0.4.0"`. Plugins (`.nro` / `.dll`) are checked by the
  plugin API version instead (`FEFW_PLUGIN_API_VERSION`).
- **Building your own DLL?** Target generic x86-64 (see [PC recompilation runtimes](#pc-recompilation-runtimes-dll)),
  or use the release's `FEFW_RuntimePatcher-pc-<version>.zip`.
- Fixes and features are welcome as pull requests. CI checks that game-specific values stay in the private game
  profile (`tools/check_public.py`) and that code changes add a line to [`CHANGELOG.md`](CHANGELOG.md) under
  `Unreleased` (label a PR `no-changelog` for docs/CI-only changes).

## Versioning and releases

The release version lives in [`VERSION`](VERSION) ([SemVer](https://semver.org/)). The build version adds
`git describe` ([`tools/fefw_version.py`](tools/fefw_version.py), mirrored by [`cmake/FefwVersion.cmake`](cmake/FefwVersion.cmake)):
`0.4.0` at the `v0.4.0` tag, `0.4.0+5.gab12cde` five commits later, `.dirty` with uncommitted changes, and plain
`VERSION` for a build without git (the source zip). Every build writes it to `version.json` next to the runtime, the
DLL's version resource, the load log line and the Options > Mods tab. In code: `fefw_foundation::runtime_version()`
([`include/fefw_foundation/version.h`](include/fefw_foundation/version.h)); only `src/version.cpp` sees the full
string, so a new commit recompiles one file.

Releases are automated (`.github/workflows/auto-release.yml`, [`tools/release_pr.py`](tools/release_pr.py)):

1. Every change adds a line under `## [Unreleased]` in [`CHANGELOG.md`](CHANGELOG.md) (CI asks for it). A change
   that needs a minor version (new API, new manifest key, behaviour change) also adds `<!-- release: minor -->`
   there; otherwise the next release is a patch. (`major` = breaking; before 1.0 it bumps the minor number. Any
   ABI-breaking release must also include a `### Breaking changes` subsection — see
   [`docs/PLUGIN_ABI.md`](docs/PLUGIN_ABI.md).)
2. On every push to `main` the Auto release workflow opens or updates the **release PR** `release: vX.Y.Z`
   (branch `release/next`): `VERSION` bumped and the Unreleased notes moved under `## [X.Y.Z]`.
3. **Merge the release PR when you want to release.** The workflow then tags `vX.Y.Z` and runs the Release workflow:
   it checks the tag, `VERSION`, the build version and the changelog section agree, runs the tests, builds the
   runtime from the `FEFW_GAME_PROFILE` secret and publishes the release: emulator zip, PC DLL zip (`-pc-`), source
   archive, `SHA256SUMS` and that version's changelog. Versions like `1.0.0-rc.1` become pre-releases.

The emulator zip's `version.json` lists the supported game versions (`game_build_ids`) and records
`profile_sha256`, the fingerprint of the game profile (or bundle of several versions) it was built from
(`python tools/game_profile.py hash <profile>`), so a consumer can check a release matches its own hooks without the
profile being published. A manual release still works: bump `VERSION` and the changelog, commit, push a `vX.Y.Z`
tag. The Release workflow can also be run from the Actions tab (with a tag: re-publish it; without: artifact only).

CI (every push and pull request): host build + unit tests on Windows, Linux and macOS; on Windows, the DLL must
contain no AVX-512 code and carry its version resource; CMake and Python must compute the same version; Python tool
tests; `tools/check_public.py` (no absolute game addresses or hard-coded `FEFW_GAME_*` values; with the optional
`FEFW_PRIVATE_TERMS` repository secret, also a list of private names); and, for pull requests, a CHANGELOG entry.

Before the first release, after every game update and after hook changes, refresh the secret (see
[docs/GAME_PROFILE.md](docs/GAME_PROFILE.md)); compare `profile_sha256` in the last release with
`python tools/game_profile.py hash build/nx/game_profile.json` to see whether it is current.

---

## License

MIT, see [LICENSE](LICENSE). Third-party code and credits: [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
Trademarks, what releases contain and how to contact the maintainer:
[LEGAL.md](LEGAL.md).
