#!/usr/bin/env python3
"""Game profile: every game-build-specific value the runtime build needs, kept out of this repository.

A profile is JSON with:
  main        build id, .text size, rodata VA, GOT / PLT entries of the redirected imports, malloc
  sdk         MOD0 offset + offsets of the sdk exports the runtime calls before nn::ro binds it
  mid_hooks   [[export name, main offset, original instruction], ...]   (from the hooks file)
  reliance_pair_loads   optional [[main offset, original LDRSH], ...] for the support pair index fix
  game        {NAME: value}: main-relative addresses / sizes used by nx/src (FEFW_GAME_<NAME> macros)
  exports     {symbol: module} for the symbols the runtime / plugins import (link check without game files)

A local build with the game files (--game-exefs + --hooks <hand-written hooks file: {"mid_hooks", "game"}>) writes build/nx/game_profile.json. Turn it into one line for a CI secret (FEFW_GAME_PROFILE):

  python tools/game_profile.py encode build/nx/game_profile.json

The build reads a profile with --profile <file>, or FEFW_GAME_PROFILE (a path, or the encoded text).

Several game versions: one spec may hold a bundle {"schema": 2, "profiles": [<profile>, ...]}, first = primary
(`encode a.json b.json` writes one). `extract` makes the profile of another version without building:

  python tools/game_profile.py extract <its exefs> <its hooks file> <out.json> --base build/nx/game_profile.json
"""
import argparse
import base64
import json
import os
import re
import struct
import sys
import zlib

import nso_tool

SCHEMA = 1
BUNDLE_SCHEMA = 2   # {"schema": 2, "profiles": [...]}; older tools reject it instead of using one version
SDK_MODULES = ("main", "subsdk0", "subsdk1", "subsdk2", "subsdk3", "sdk")


def _hex(v):
    return int(v, 0) if isinstance(v, str) else int(v)


MAX_STATIC_MID_HOOKS = 144   # static IPS mode: number of fefw_mid_<k> entry points in the runtime


def load_hooks(path):
    with open(path, encoding="utf-8") as f:
        h = json.load(f)
    names = [e["name"] for e in h.get("mid_hooks", [])]
    bad = [n for n in names if not re.fullmatch(r"[A-Za-z_][A-Za-z0-9_]*", n)]
    if bad:
        raise SystemExit(f"[!] {path}: mid hook names must be identifiers: {bad}")
    raw_fb = h.get("static_fallback_plugins", [])
    if not isinstance(raw_fb, list) or not all(isinstance(x, str) for x in raw_fb):
        raise SystemExit(f"[!] {path}: static_fallback_plugins must be a list of plugin basenames")
    bad_fb = [x for x in raw_fb if not re.fullmatch(r"[A-Za-z0-9_.-]+", x) or ".." in x]
    if bad_fb:
        raise SystemExit(f"[!] {path}: invalid static_fallback_plugins entries: {bad_fb}")
    out = {
        "title_id": h.get("title_id"),
        "mid_hooks": [[e["name"], _hex(e["va"]), _hex(e["insn"])] for e in h.get("mid_hooks", [])],
        "game": {k: _hex(v) for k, v in h.get("game", {}).items()},
    }
    if raw_fb:
        out["static_fallback_plugins"] = list(dict.fromkeys(raw_fb))
    if "reliance_pair_loads" in h:
        out["reliance_pair_loads"] = [[_hex(e["va"]), _hex(e["insn"])] for e in h["reliance_pair_loads"]]
    return out


def reliance_patches(profile, image=None):
    """Return all four (main offset, LDRH) pairs or none for an older profile."""
    if "reliance_pair_loads" not in profile:
        return []
    loads = profile["reliance_pair_loads"]
    main = profile["main"]
    if not isinstance(loads, list) or len(loads) != 4 or len({va for va, _ in loads}) != 4:
        raise SystemExit("[!] reliance_pair_loads needs four distinct sites")
    if not re.fullmatch(r"[0-9a-fA-F]{64}", main["build_id"]):
        raise SystemExit("[!] Reliance patch needs main.build_id")
    reserved = set(main["plt"].values()) | {va for _, va, _ in profile["mid_hooks"]}
    patches = []
    for va, insn in loads:
        if va % 4 or not 0 < va <= main["text_size"] - 4 or va in reserved:
            raise SystemExit("[!] invalid or conflicting Reliance load site")
        # LDRSH Wt, [Xn, #imm] -> LDRH Wt, [Xn, #imm]. Only opc<1> changes.
        if not 0 <= insn <= 0xffffffff or insn & 0xffc00000 != 0x79c00000:
            raise SystemExit("[!] expected an immediate LDRSH to a W register")
        if image is not None and struct.unpack_from("<I", image, va)[0] != insn:
            raise SystemExit("[!] Reliance load does not match main (other game build?)")
        patches.append((va, insn & ~(1 << 23)))
    return patches


def reliance_header(patches):
    if not patches:
        return ""
    sites = ", ".join(f"{{0x{va:x}u, 0x{word:x}u}}" for va, word in patches)
    return f"#define FEFW_RELIANCE_LOADS {sites}\n"


def _nsobid_text(bid: str) -> str:
    """Format a 64-hex-digit NSO build ID for @nsobid directives (32 or 40 hex digits without NSO header zero padding)."""
    low = bid.lower()
    if len(low) == 64:
        if low[32:] == "0" * 32:
            return low[:32]
        return low[:40]
    return low


def write_pc_profile(profiles, directory):
    """The launcher patches main before lifting. Request inline sites as evidence of a fresh Set up.

    Accepts either a single profile dict (legacy) or a list of profile dicts for multi-version PC builds.
    """
    prof_list = [profiles] if isinstance(profiles, dict) else list(profiles)
    os.makedirs(directory, exist_ok=True)

    # Clean up any previously generated reliance*.pchtxt / reliance*.sites in `directory`.
    for fname in os.listdir(directory):
        if fname.startswith("reliance") and (fname.endswith(".pchtxt") or fname.endswith(".sites")):
            os.remove(os.path.join(directory, fname))

    valid = []
    seen_bids = set()
    for profile in prof_list:
        patches = reliance_patches(profile)
        if not patches:
            continue
        bid = profile["main"]["build_id"].lower()
        if bid in seen_bids:
            continue
        seen_bids.add(bid)
        base = profile["game"].get("PC_MAIN_BASE")
        if not base or base % 4 or not 0 < base < (1 << 64) - profile["main"]["text_size"]:
            raise SystemExit("[!] PC Reliance patch needs game.PC_MAIN_BASE")
        valid.append((bid, base, patches))

    header = ""
    if len(valid) == 1:
        bid, base, patches = valid[0]
        nsobid = _nsobid_text(bid)
        header += reliance_header(patches)
        header += f'#define FEFW_RELIANCE_BUILD_ID "{bid}"\n'
        with open(os.path.join(directory, "reliance.pchtxt"), "w", encoding="ascii", newline="\n") as f:
            f.write(f"@nsobid-{nsobid}\n@flag offset_shift 0x100\n@enabled\n")
            for va, word in patches:
                f.write(f"{va:08X} {struct.pack('<I', word).hex().upper()}\n")
        with open(os.path.join(directory, "reliance.sites"), "w", encoding="ascii", newline="\n") as f:
            f.write(f"@nsobid {nsobid}\n")
            for va, _ in patches:
                f.write(f"inline 0x{base + va + 4:x}\n")
    elif len(valid) > 1:
        entries = []
        for bid, base, patches in valid:
            short = bid[:16]
            nsobid = _nsobid_text(bid)
            sites = ", ".join(f"{{0x{va:x}u, 0x{word:x}u}}" for va, word in patches)
            entries.append(f'{{"{bid}", {{{sites}}}}}')
            with open(os.path.join(directory, f"reliance_{short}.pchtxt"), "w", encoding="ascii", newline="\n") as f:
                f.write(f"@nsobid-{nsobid}\n@flag offset_shift 0x100\n@enabled\n")
                for va, word in patches:
                    f.write(f"{va:08X} {struct.pack('<I', word).hex().upper()}\n")
            with open(os.path.join(directory, f"reliance_{short}.sites"), "w", encoding="ascii", newline="\n") as f:
                f.write(f"@nsobid {nsobid}\n")
                for va, _ in patches:
                    f.write(f"inline 0x{base + va + 4:x}\n")
        header += "#define FEFW_RELIANCE_PROFILES " + ", ".join(entries) + "\n"
    with open(os.path.join(directory, "fefw_pc_profile.h"), "w", encoding="ascii") as f:
        f.write("// Generated from the game profile. Do not edit.\n#pragma once\n" + header)


def all_exports(exefs):
    """{symbol: module} for every symbol the game's modules export (first module wins)."""
    out = {}
    for mod in SDK_MODULES:
        p = os.path.join(exefs, mod)
        if os.path.isfile(p):
            for name, defined, _v, _i in nso_tool.dynamic_symbols(nso_tool.load_nso_image(p)):
                if defined:
                    out.setdefault(name, mod)
    return out


def from_exefs(exefs, hooks, sdk_symbols):
    """Builds a profile (without `exports`) from the game exefs and a loaded hooks file."""
    import nro_bootstrap

    main = nro_bootstrap.analyze_main(os.path.join(exefs, "main"), hooks)
    img = nso_tool.load_nso_image(os.path.join(exefs, "sdk"))
    found = {n: v for n, d, v, _i in nso_tool.dynamic_symbols(img) if d}
    missing = [n for n in sdk_symbols if n not in found]
    if missing:
        raise SystemExit(f"[!] sdk does not export: {missing}")
    sdk = {"mod0": struct.unpack_from("<I", img, 4)[0], "syms": {n: found[n] for n in sdk_symbols}}
    return _assemble(main, sdk, hooks)


def _assemble(main, sdk, hooks):
    prof = {
        "schema": SCHEMA,
        "main": main,
        "sdk": sdk,
        "title_id": hooks["title_id"],
        "mid_hooks": hooks["mid_hooks"],
        "game": hooks["game"],
        "exports": {},
    }
    if hooks.get("static_fallback_plugins"):
        prof["static_fallback_plugins"] = list(hooks["static_fallback_plugins"])
    if "reliance_pair_loads" in hooks:
        prof["reliance_pair_loads"] = hooks["reliance_pair_loads"]
    return prof


def _as_list(profiles):
    return [profiles] if isinstance(profiles, dict) else list(profiles)


def _payload(profiles):
    """What is stored / hashed: a single profile stays as it always was, several become a bundle."""
    profs = _as_list(profiles)
    return profs[0] if len(profs) == 1 else {"schema": BUNDLE_SCHEMA, "profiles": profs}


def validate_set(profiles):
    """One package covers these versions: the bootstrap and the runtime must be able to tell them apart."""
    if not profiles:
        raise SystemExit("[!] no game profile")
    for what, key in (("main.build_id", lambda p: p["main"]["build_id"].lower()),
                      ("main.mod0", lambda p: p["main"]["mod0"])):
        vals = [key(p) for p in profiles]
        if len(set(vals)) != len(vals):
            raise SystemExit(f"[!] two game profiles have the same {what}")
    if len({(p.get("title_id") or "").upper() for p in profiles} - {""}) > 1:
        raise SystemExit("[!] the game profiles are for different title ids")


def encode(profiles):
    profile = _payload(profiles)
    return base64.b64encode(zlib.compress(json.dumps(profile, separators=(",", ":")).encode(), 9)).decode()


def fingerprint(profiles):
    """sha256 of the profile's content (key order and formatting ignored). Builds record it in version.json as
    "profile_sha256", so a package can be checked against the hooks it should have been built from without
    revealing them."""
    import hashlib
    profile = _payload(profiles)
    text = json.dumps(profile, sort_keys=True, separators=(",", ":"), ensure_ascii=True)
    return hashlib.sha256(text.encode("utf-8")).hexdigest()


def load_all(spec):
    """Loads every profile of a file path or of encode() output: one, or the members of a bundle."""
    if os.path.isfile(spec):
        with open(spec, encoding="utf-8") as f:
            p = json.load(f)
    else:
        try:
            p = json.loads(zlib.decompress(base64.b64decode(spec.strip(), validate=True)))
        except Exception:
            raise SystemExit("[!] game profile is neither a file nor valid encoded profile text")
    profs = p.get("profiles") if p.get("schema") == BUNDLE_SCHEMA else [p]
    if not isinstance(profs, list) or not profs:
        raise SystemExit("[!] game profile bundle is empty")
    for one in profs:
        if one.get("schema") != SCHEMA:
            raise SystemExit(f"[!] game profile schema {one.get('schema')} != {SCHEMA}; re-export it")
    return profs


def load(spec):
    """Loads the profile of a spec that holds exactly one."""
    profs = load_all(spec)
    if len(profs) != 1:
        raise SystemExit(f"[!] expected one game profile, found a bundle of {len(profs)}")
    return profs[0]


def extract(exefs, hooks, base):
    """Profile of another game version, from its exefs. Updates often leave out modules they did not change, so
    without an `sdk` there the sdk offsets come from `base` (the bootstrap checks the sdk before using them)."""
    import nro_bootstrap

    if os.path.isfile(os.path.join(exefs, "sdk")):
        prof = from_exefs(exefs, hooks, list(base["sdk"]["syms"]))
    else:
        print("[i] no sdk in this exefs: using the sdk offsets of the base profile")
        prof = _assemble(nro_bootstrap.analyze_main(os.path.join(exefs, "main"), hooks), base["sdk"], hooks)
    present = [m for m in SDK_MODULES if os.path.isfile(os.path.join(exefs, m))]
    found = all_exports(exefs)
    gone = sorted(n for n, mod in base["exports"].items() if mod in present and n not in found)
    if gone:
        raise SystemExit(f"[!] this version no longer exports: {gone}")
    prof["exports"] = {n: found.get(n, mod) for n, mod in base["exports"].items()}
    return prof


def save(profiles, path):
    profile = _payload(profiles)
    os.makedirs(os.path.dirname(os.path.abspath(path)), exist_ok=True)
    with open(path, "w", encoding="utf-8") as f:
        json.dump(profile, f, indent=1, sort_keys=True)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    c = sub.add_parser("encode", help="print a profile as one line of text for a CI secret")
    c.add_argument("profile", nargs="+", help="profile file(s); several become one bundle, first = primary")
    x = sub.add_parser("extract", help="make the profile of another game version from its exefs")
    x.add_argument("exefs", help="that version's exefs (main; sdk and subsdk* only if the update has them)")
    x.add_argument("hooks", help="that version's hooks file")
    x.add_argument("out")
    x.add_argument("--base", required=True, help="saved profile of a version already built")
    h = sub.add_parser("hash", help="print the profile fingerprint recorded as profile_sha256 in version.json")
    h.add_argument("profile", help="profile file or encoded text")
    pc = sub.add_parser("pc", help="generate PC patch files and the DLL header")
    pc.add_argument("directory")
    pc.add_argument("--profile", action="append", default=None,
                    help="profile file or encoded text (repeatable for multi-version PC builds)")
    args = ap.parse_args()
    if args.cmd == "pc":
        specs = args.profile or ([os.environ["FEFW_GAME_PROFILE"]] if os.environ.get("FEFW_GAME_PROFILE") else [])
        if not specs:
            ap.error("pass --profile or set FEFW_GAME_PROFILE")
        write_pc_profile([p for s in specs for p in load_all(s)], args.directory)
    elif args.cmd == "hash":
        print(fingerprint(load_all(args.profile)))
    elif args.cmd == "extract":
        prof = extract(args.exefs, load_hooks(args.hooks), load_all(args.base)[0])
        save(prof, args.out)
        print(f"[+] game profile saved: {args.out} (main {prof['main']['build_id'][:16]}...)")
    else:
        profs = [p for s in args.profile for p in load_all(s)]
        if len(profs) > 1:
            validate_set(profs)
        print(encode(profs))


if __name__ == "__main__":
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    main()
