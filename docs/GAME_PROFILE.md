# Game profile

Everything that depends on one particular version of the game lives outside this repository, in a **game
profile**. The source code only refers to values by name (`FEFW_GAME_UI_ALLOC`, the `system_menu` hook, ...); the
profile says where they are.

A build gets its profile in one of two ways:

| Inputs | Typical use |
| --- | --- |
| `--game-exefs <dir>` + `--hooks <hooks.json>` (or `FEFW_GAME_EXEFS` + `FEFW_GAME_HOOKS`) | local build with your own game dump |
| `--profile <file or encoded text>` (or `FEFW_GAME_PROFILE`) | CI / any machine without game files |

To support several game versions in one build, see [Several game versions](#several-game-versions).

## Hooks file

Hand-written JSON with the values that cannot be read from the game's symbol tables. Numbers may be JSON numbers
or `"0x..."` strings; keys starting with `_` and `note` fields are ignored.

```json
{
  "title_id": "<16 hex digits>",
  "mid_hooks": [
    {"name": "system_menu", "va": "0x1234560", "insn": "0x52800140", "note": "why this site"},
    {"name": "my_hook", "va": "0x...", "insn": "0x...", "note": "registers a plugin can use here"}
  ],
  "game": {
    "SYSTEM_MENU_REG": 19,
    "MENU_RESUME": "0x1234564",
    "MENU_RESUME_INSN": "0xA9454FF4",
    "UI_HEAP_GOT": "0x...",
    "UI_ALLOC": "0x...",
    "UI_SUBMENU": "0x...",
    "UI_ADD_ITEM": "0x...",
    "UI_REFRESH": "0x...",
    "UI_ITEM_VTABLE": "0x...",
    "UI_ITEM_VTABLE_BYTES": "0x...",
    "VT_TEXT": "0x...", "VT_CONFIRM": "0x...", "VT_RIGHT": "0x...", "VT_LEFT": "0x..."
  }
}
```

- `mid_hooks` (at most 144 in static/hybrid IPS mode, bounded by `.text` tail cave; unlimited via `register_mid_hook_at`
  in Switch hybrid/dynamic mode and PC):
  In default `--hook-mode hybrid`, the game profile only needs the runtime's own core menu hooks (`system_menu` plus
  the 5 optional `config_*` Options-tab sites). Plugins register their own hook sites directly with
  `api->register_mid_hook_at(main_rel_va, expected_insn, order, fn, user)` without modifying the game profile or
  rebuilding RuntimePatcher.
  `name` is any identifier; `va` is the `main`-relative offset of one instruction,
  `insn` its original encoding. The build checks `insn` against your `main` and rejects PC-relative instructions.
  At the site, the instruction is replaced by a jump into the runtime, which calls every callback registered for
  that name with the registers x0..x30 (callbacks may change them), then runs the original instruction.
  - Optional `"pc_kind"` controls PC recompilation site emission: `"inline"` (default — runs unconditionally before the
    instruction without splitting functions or colliding with external `midhook`/`entryhook` sites), `"mid"`, or `"entry"`.
  - Plugins subscribe with `api->register_mid_hook("my_hook", fn, user)`; several sites may share a name. A name
    that is not in the profile simply returns 0, so plugins can degrade gracefully.
  - `system_menu` is used by the runtime itself for the System menu service (`register_system_menu_provider`,
    `register_menu_group_provider`, and `register_menu_group_provider_ordered`); `game.SYSTEM_MENU_REG` names the register holding the menu there.
  - Optional tabbed Options/Config `Mods` tab service (`register_config_tab_provider`): when the profile provides
    `config_menu_items`, `config_tab_title_pre`, `config_tab_title_post`, `config_item_set_pane`, `config_select_help`
    plus `game.CONFIG_*` / `game.VT_SET_PANE` entries, plugins can add rows into an extra `Mods` tab in Options.
    When `game.CONFIG_HEADER_BUILD_PANE`, `game.CONFIG_SET_TEXT_RAW`, `game.CONFIG_HEADER_TITLE_PANE_VA`, and
    `game.VT_POST_ATTACH` are also present, plugins can additionally emit non-selectable native section headers via
    `menu_add_config_header` (matching the grouping headers on vanilla Options tabs). Optional `game.VT_IS_FIXED_POS`
    overrides the fixed-position vtable query to return `0` on config-tab rows and headers so cloned headers and
    scrolled rows reposition cleanly.
    Profiles without these keys build normally and the corresponding APIs simply return `0` / `NULL`.
- `static_fallback_plugins` (optional list of plugin basenames, e.g. `["my_qol"]`): in Switch `--hook-mode hybrid`,
  when `exefs/main.npdm` is unpatched and `dynpatch` is unavailable, only plugins listed here are loaded via `nn::ro`
  (using sites pre-compiled into `mid_hooks` within the 144-slot static IPS cave), while all other `.nro` code
  plugins are skipped cleanly. Omitting this key preserves the default behavior of skipping all `.nro` plugins when
  `dynpatch` is unavailable.
- `game`: becomes fields of that version's `FEFW_NX_PROFILES` entry in `build/nx/gen*/fefw_game_offsets.h`, used by
  `nx/src/nx_game_hooks.cpp`. The build stops if a required value is missing.

Everything else (main's build id, `.text` extent, `MOD0` offset, `.bss` tail boot-slot address, PLT/GOT slots of
the redirected imports, `malloc`, and the sdk symbol offsets) is read from the game files. The NRO bootstrap does
not store or depend on a fixed `main -> subsdk9` distance, so extra `subsdk3..8` modules in a player's `exefs/`
cannot shift or break boot. A profile saved before `main.slot_va` existed must be rebuilt from the game exefs.

## Reliance pair indices

The game stores one 16-bit index per unordered pair of rows in sheet 0 of `Reliance.bin`. At 257 rows some
indices exceed 32,767. Four signed halfword loads can then turn a valid index into a negative one during
post-battle support processing. Reading the same halfwords unsigned allows 362 rows (65,341 pairs).
363 rows would require 65,703 pairs. The patch leaves the table layout, IDs and save format unchanged.

To enable the fix, add `reliance_pair_loads` to the private hooks file alongside `mid_hooks`. Supply four
`{"va": "0x...", "insn": "0x..."}` entries with the main-relative offsets and original `LDRSH Wt` words.
On 1.1.1, look for the four loads of the pair index that spill it as a 32-bit argument to the same lookup
function. Three sites call it directly and one branches to a shared call. Verify the callers against your dump.
For PC packages also set `game.PC_MAIN_BASE` to the guest base the launcher uses for `main`.

Rebuild from the game exefs and refresh the saved profile below. The build checks all four original words
and changes only the sign extension. Both Switch loaders include the replacements in the build-ID IPS,
independently of the mid-hook mode. The PC release workflow generates the matching DLL header and launcher
files. For a local PC build, use the saved profile from the NRO build.

```
python tools/game_profile.py pc build/pc --profile build/nx/game_profile.json
cmake -S . -B build/host -A x64 -DFEFW_PC_PROFILE_DIR=build/pc
cmake --build build/host --config Release --target fefw_runtime_patcher
```

To build a single PC DLL covering multiple game updates, pass `--profile` more than once (or one bundle):

```
python tools/game_profile.py pc build/pc --profile profile_v1.json --profile profile_v2.json
```

This emits `FEFW_RELIANCE_PROFILES` in `fefw_pc_profile.h` plus per-build `reliance_<build_id16>.pchtxt` and
`reliance_<build_id16>.sites` files tagged with `@nsobid`, so the launcher and DLL automatically select the entry
matching the active build.

Install `build/pc/reliance.pchtxt` and `build/pc/reliance.sites` next to the DLL in `exefs/` and run **Set up**.
The launcher applies the patch before lifting. The DLL checks the build ID and the four inline sites just after
the loads in the launcher's site table. Both hosts check all four mapped instructions before accepting more
than 256 rows. Older profiles still build with the 256-row limit. Above the active limit the overlay logs the
error and leaves the base file in place, so reduce the mod list or fix the installation before playing.

## Several game versions

One package can support several versions of the game. Each needs its own hooks file, because the addresses differ.

1. Build the first version as usual. This writes `build/nx/game_profile.json`; keep a copy as `v1.json`.
2. Make the profile of the next version from its `exefs`:

   ```
   python tools/game_profile.py extract <exefs of v2> <hooks file of v2> v2.json --base v1.json
   ```

   Every instruction in the hooks file is checked against that `main`. An update may come without an `sdk`. Then
   the sdk offsets are taken from `--base`, and the bootstrap checks at boot that the sdk really is that one.
3. Build with all of them, primary version first:

   ```
   python tools/build_emulator_mod.py foundation --game-exefs <v1> --hooks <v1 hooks> --extra-profile v2.json
   python tools/build_emulator_mod.py foundation --profile v1.json --profile v2.json
   ```

   `FEFW_EXTRA_PROFILES` is the same as `--extra-profile` (several files separated like `PATH`).

The package then has one `exefs/<main build id>.ips` per version and a single `subsdk9` and `runtime_patcher.nro`.
The loader applies the `.ips` that matches the game. `subsdk9` recognises `main` by its `.text` size and `MOD0`
offset, the runtime by its `MOD0` offset and the `MENU_RESUME` instruction. On a version that is not in the build
no patch is applied, so the game runs without the runtime. Plugins read the running version from
`api->get_main_build_id()` and must bring addresses for it themselves.

The room for static hooks differs per version: it is what is left of the last `.text` page. If a version's hooks do
not fit, the build says how many do. Keep the runtime's own menu hooks (`system_menu`, `config_*`) and leave out the
`static_fallback_plugins` sites for that version; plugins still install their hooks dynamically there.
`mid_hooks` and `static_fallback_plugins` may therefore differ between versions.

## Saving a profile for CI

A local build with `--game-exefs` + `--hooks` writes `build/nx/game_profile.json`. It also records which game
module exports every symbol the runtime and plugins import, so builds from the profile can still check linking.
Convert it to one line and store that as the repository secret `FEFW_GAME_PROFILE`:

```
python tools/game_profile.py encode build/nx/game_profile.json | gh secret set FEFW_GAME_PROFILE
```

For several versions pass every profile; they are stored together as one bundle:

```
python tools/game_profile.py encode v1.json v2.json | gh secret set FEFW_GAME_PROFILE
```

(A build with `--extra-profile` already saves such a bundle as `build/nx/game_profile.json`.) The release workflow
then builds the Switch and PC packages for all of them.

Do this again after a game update, after changing the hooks file, or when a profile build fails with
"imports are not in the game profile".

Build logs never print profile addresses. The release files do contain them (the `.ips` patch writes to them), as
any binary patch for a game must.
