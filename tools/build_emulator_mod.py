#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
FEFW RuntimePatcher — Emulator Build (runtime patcher + dependent class mods)
=================================================================================
One command builds everything an emulator (Eden / Citron) needs:

  release/emulator_ready/<title id>/
    FEFW_RuntimePatcher/
      exefs/<main build id>.ips      <- [nro, default] main patch: PLT redirects + mid hook branches into subsdk9
      exefs/subsdk9                  <- [nro, default] bootstrap module: hook stubs + nn::ro loader
      romfs/fefw/runtime_patcher.nro|nrr <- [nro, default] the runtime, loaded after boot
      exefs/subsdk9                  <- [static] the foundation as a static module (instead of the bootstrap)
    FEFW_<Mod>/romfs/GameData/Classes/...   <- every mods/*/manifest.json (data only, no IPS)

Usage
  python tools/build_emulator_mod.py [all|foundation|mods] [--deploy] [--loader nro|static]
                                     [--game-exefs DIR] [--clean]
                                     [--mods-dir DIR ...] [--out-dir DIR]
  --mods-dir: folders holding <id>/manifest.json (repeatable; default ./mods, or $FEFW_MODS_DIR, ';'/':'-separated)
  --out-dir:  root for release/emulator_ready/... (default: this repo, or $FEFW_OUT_DIR)
  nro (default): ships the bootstrap as exefs/subsdk9 in the add-on (Atmosphere loads it from contents/<title>/exefs);
                 deploy also copies it into the game exefs, since Eden started from a loose exefs folder does
                 not layer new exefs files. Nothing else in the game files or other mods is modified.
  static:        deploy installs subsdk9 into the game exefs;
  See docs/ADDING_A_NEW_CLASS.md for the class-authoring guide.

How it works
  * clang (--target=aarch64-none-elf) + header-only libc++ + musl headers (third_party/), no SDK.
  * nro: tools/nro_bootstrap.py builds nx/boot as the subsdk9 module and patches main's nn::fs PLT entries (and the
    mid hook sites) to branch into it; on the first romfs OpenFile it loads runtime_patcher.nro via nn::ro and forwards to its fefw_fs_*
    hooks. static: the module exports the nn::fs symbols main imports, so rtld binds main to it.
  * Either way Job.bin / Skill.bin / AssetTable.bin / msbt / icon archives are synthesized in memory.
  * Every undefined symbol of the module is checked against the game's real module exports.
"""

import argparse
import concurrent.futures
import glob
import hashlib
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import threading
import time

FOUNDATION_DIR = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TOOLS_DIR = os.path.join(FOUNDATION_DIR, "tools")
NX_DIR = os.path.join(FOUNDATION_DIR, "nx")
THIRD_PARTY = os.path.join(FOUNDATION_DIR, "third_party")
BUILD_DIR = os.path.join(FOUNDATION_DIR, "build", "nx")
SYSROOT = os.path.join(BUILD_DIR, "sysroot")
OBJ_DIR = os.path.join(BUILD_DIR, "obj")
# Game exefs (main, sdk, ... ): read for import validation + sdk offsets, and subsdk9 is installed here.
# Override with --game-exefs or the FEFW_GAME_EXEFS environment variable.
GAME_EXEFS = os.environ.get("FEFW_GAME_EXEFS", "")  # your extracted game exefs (main, sdk, ...)
# Game title id (16 hex digits): --title-id, $FEFW_TITLE_ID, or "title_id" in the hooks file / game profile.
TITLE_ID = None
with open(os.path.join(FOUNDATION_DIR, "VERSION"), encoding="utf-8") as _f:
    VERSION = _f.read().strip()
# Game-build-specific values (addresses, hooks): from --game-exefs + --hooks, or a saved --profile.
HOOKS_FILE = os.environ.get("FEFW_GAME_HOOKS")
PROFILE_SPEC = os.environ.get("FEFW_GAME_PROFILE")
PROFILE = None           # loaded game profile (tools/game_profile.py)
PROFILE_FROM_EXEFS = False
_ALL_EXPORTS = None      # every export of the game modules (only with the game exefs)
_ARGS = None             # parsed command line (profile options), for on-demand profile loading
RECORDED_IMPORTS = {}    # symbol -> module, for every import of the modules built in this run
MODS_DIRS = [d for d in os.environ.get("FEFW_MODS_DIR", "").split(os.pathsep) if d] or [os.path.join(FOUNDATION_DIR, "mods")]
OUT_ROOT = os.environ.get("FEFW_OUT_DIR") or FOUNDATION_DIR
RELEASE_DIR = None  # <out root>/release/emulator_ready/<title id>, set once the title id is known
FOUNDATION_PKG = "FEFW_RuntimePatcher"   # emulator add-on folder name
NRO_BASENAME = "runtime_patcher"         # romfs/fefw/runtime_patcher.nro + .nrr
MODULE_NAME = "subsdk9"
# Loader mode: "nro"    = runtime_patcher.nro loaded through nn::ro by a main bootstrap IPS (default; no game
#                         exefs changes, no rtld patch)
#              "static" = subsdk9 NSO in the game exefs (fallback)
LOADER = "nro"
# Mid-hook mode (NRO loader):
#   "static"  = legacy IPS mid-hook stubs in main's .text tail (no main.npdm needed; <= 128 hooks)
#   "dynamic" = Route B runtime dynamic code patching via patched exefs/main.npdm (PLT-only IPS; on-demand multi-pool)
HOOK_MODE = "static"
NPDM_PATH = None                # optional explicit path to vanilla main.npdm (defaults to GAME_EXEFS/main.npdm)
NRO_ROMFS_DIR = "fefw"          # <pkg>/romfs/fefw/<NRO_BASENAME>.nro + .nrr

sys.path.insert(0, TOOLS_DIR)
import nso_tool
import nro_bootstrap  # noqa: E402
import game_profile  # noqa: E402
import npdm_patcher  # noqa: E402

LLVM_BIN_CANDIDATES = [r"C:\Program Files\LLVM\bin", "/usr/bin", "/usr/local/bin"]

_PRINT_LOCK = threading.Lock()
_IMPORTS_LOCK = threading.Lock()
_WORKTREE_LOCK = threading.Lock()
_CLANG_RES_INC_CACHE = {}


def _log(msg: str):
    with _PRINT_LOCK:
        print(msg, flush=True)


def _same_file_stat(src_st, dst_path: str) -> bool:
    try:
        dst_st = os.stat(dst_path)
    except OSError:
        return False
    return dst_st.st_size == src_st.st_size and abs(dst_st.st_mtime_ns - src_st.st_mtime_ns) <= 2_000_000


def _copy_if_changed(src: str, dst: str) -> bool:
    """Copy `src` to `dst` only if `dst` is missing or differs in size/mtime. Returns True if copied."""
    src_st = os.stat(src)
    if _same_file_stat(src_st, dst):
        return False
    os.makedirs(os.path.dirname(dst), exist_ok=True)
    shutil.copy2(src, dst)
    return True


def _write_text_if_changed(path: str, text: str) -> bool:
    """Write UTF-8 LF text only if `path` is missing or content differs (preserves mtime when unchanged)."""
    data = text.encode("utf-8")
    try:
        with open(path, "rb") as f:
            if f.read() == data:
                return False
    except OSError:
        pass
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "wb") as f:
        f.write(data)
    return True


def _sync_tree(src: str, dst: str):
    """Incrementally mirror `src` into `dst`, copying only added/changed files and removing stale entries.

    Returns (updated_count, unchanged_count).
    """
    updated = 0
    unchanged = 0
    kept_files = set()
    os.makedirs(dst, exist_ok=True)
    for root_dir, _, files in os.walk(src):
        rel_dir = os.path.relpath(root_dir, src)
        dst_dir = dst if rel_dir == "." else os.path.join(dst, rel_dir)
        os.makedirs(dst_dir, exist_ok=True)
        for fn in files:
            s = os.path.join(root_dir, fn)
            d = os.path.join(dst_dir, fn)
            rel_key = os.path.normcase(fn if rel_dir == "." else os.path.join(rel_dir, fn))
            kept_files.add(rel_key)
            if _copy_if_changed(s, d):
                updated += 1
            else:
                unchanged += 1
    for root_dir, dirs, files in os.walk(dst, topdown=False):
        rel_dir = os.path.relpath(root_dir, dst)
        for fn in files:
            rel_key = os.path.normcase(fn if rel_dir == "." else os.path.join(rel_dir, fn))
            if rel_key not in kept_files:
                try:
                    os.remove(os.path.join(root_dir, fn))
                except OSError:
                    pass
        if rel_dir != ".":
            try:
                if not os.listdir(root_dir):
                    os.rmdir(root_dir)
            except OSError:
                pass
    return updated, unchanged


def _flags_digest(clang: str, flags) -> str:
    h = hashlib.sha256()
    h.update(clang.encode("utf-8", errors="surrogateescape"))
    for f in flags:
        h.update(b"\0")
        h.update(str(f).encode("utf-8", errors="surrogateescape"))
    return h.hexdigest()[:16]


def _parse_depfile(dep_path: str):
    """Parse a GNU Make depfile generated by `clang -MMD -MF`, returning dependency file paths."""
    try:
        raw = open(dep_path, encoding="utf-8", errors="surrogateescape").read()
    except OSError:
        return None
    joined = re.sub(r"\\\r?\n", " ", raw)
    # Find target separator ':' followed by whitespace (avoiding Windows drive letter 'C:\').
    m = re.search(r":(?:\s|$)", joined)
    if not m:
        return None
    rest = joined[m.end():]
    deps = []
    buf = []
    i = 0
    n = len(rest)
    while i < n:
        ch = rest[i]
        if ch == "\\" and i + 1 < n and rest[i + 1] in (" ", "#", "\\"):
            buf.append(rest[i + 1])
            i += 2
        elif ch == "$" and i + 1 < n and rest[i + 1] == "$":
            buf.append("$")
            i += 2
        elif ch in (" ", "\t", "\r", "\n"):
            if buf:
                deps.append("".join(buf))
                buf = []
            i += 1
        else:
            buf.append(ch)
            i += 1
    if buf:
        deps.append("".join(buf))
    return deps


def _obj_is_up_to_date(obj: str, src: str, clang: str, flags) -> bool:
    """Return True if `obj` matches `flags` and is newer than `src` and every dep in `<obj>.d`."""
    try:
        obj_mtime = os.stat(obj).st_mtime_ns
        src_mtime = os.stat(src).st_mtime_ns
    except OSError:
        return False
    if src_mtime > obj_mtime:
        return False
    hash_path = obj + ".hash"
    try:
        if open(hash_path, encoding="utf-8").read().strip() != _flags_digest(clang, flags):
            return False
    except OSError:
        return False
    deps = _parse_depfile(obj + ".d")
    if not deps:
        return False
    for dep in deps:
        try:
            if os.stat(dep).st_mtime_ns > obj_mtime:
                return False
        except OSError:
            return False
    return True


def _write_obj_hash(obj: str, clang: str, flags):
    try:
        with open(obj + ".hash", "w", encoding="utf-8") as f:
            f.write(_flags_digest(clang, flags))
    except OSError:
        pass


# ----------------------------------------------------------------------------------------------
# Toolchain
# ----------------------------------------------------------------------------------------------
def find_tool(name: str) -> str:
    exe = name + (".exe" if os.name == "nt" else "")
    found = shutil.which(exe)
    if found:
        return found
    for d in LLVM_BIN_CANDIDATES:
        p = os.path.join(d, exe)
        if os.path.isfile(p):
            return p
    raise SystemExit(f"[!] {name} not found (install LLVM: winget install LLVM.LLVM)")


def clang_resource_include(clang: str) -> str:
    if clang not in _CLANG_RES_INC_CACHE:
        out = subprocess.check_output([clang, "-print-resource-dir"], text=True).strip()
        _CLANG_RES_INC_CACHE[clang] = os.path.join(out, "include")
    return _CLANG_RES_INC_CACHE[clang]


# ----------------------------------------------------------------------------------------------
# Sysroot: musl headers + libc++ __config_site
# ----------------------------------------------------------------------------------------------
CONFIG_SITE = """\
// Generated by build_emulator_mod.py — libc++ configuration for the FEFW subsdk9 module.
#ifndef _LIBCPP___CONFIG_SITE
#define _LIBCPP___CONFIG_SITE
#define _LIBCPP_ABI_VERSION 1
#define _LIBCPP_ABI_NAMESPACE __fefw
#define _LIBCPP_ABI_FORCE_ITANIUM 0
#define _LIBCPP_ABI_FORCE_MICROSOFT 0
#define _LIBCPP_HAS_THREADS 0
#define _LIBCPP_HAS_MONOTONIC_CLOCK 0
#define _LIBCPP_HAS_MUSL_LIBC 1
#define _LIBCPP_HAS_THREAD_API_PTHREAD 0
#define _LIBCPP_HAS_THREAD_API_EXTERNAL 0
#define _LIBCPP_HAS_THREAD_API_WIN32 0
#define _LIBCPP_HAS_THREAD_API_C11 0
#define _LIBCPP_HAS_VENDOR_AVAILABILITY_ANNOTATIONS 0
#define _LIBCPP_HAS_FILESYSTEM 0
#define _LIBCPP_HAS_RANDOM_DEVICE 0
#define _LIBCPP_HAS_LOCALIZATION 0
#define _LIBCPP_HAS_UNICODE 1
#define _LIBCPP_HAS_WIDE_CHARACTERS 0
#define _LIBCPP_HAS_TIME_ZONE_DATABASE 0
#define _LIBCPP_INSTRUMENTED_WITH_ASAN 0
#define _LIBCPP_PSTL_BACKEND_SERIAL
#define _LIBCPP_HARDENING_MODE_DEFAULT _LIBCPP_HARDENING_MODE_NONE
#define _LIBCPP_ASSERTION_SEMANTIC_DEFAULT _LIBCPP_ASSERTION_SEMANTIC_HARDENING_DEPENDENT
#define _LIBCPP_LIBC_PICOLIBC 0
#define _LIBCPP_LIBC_NEWLIB 0
#define _LIBCPP_LIBC_LLVM_LIBC 0
#endif
"""


def mkalltypes(arch_in: str, generic_in: str) -> str:
    out = []
    for path in (arch_in, generic_in):
        for line in open(path, encoding="utf-8").read().splitlines():
            m = re.match(r"^TYPEDEF (.*) ([^ ]*);$", line)
            if m:
                t, n = m.groups()
                out.append(f"#if defined(__NEED_{n}) && !defined(__DEFINED_{n})\ntypedef {t} {n};\n#define __DEFINED_{n}\n#endif\n")
                continue
            m = re.match(r"^(STRUCT|UNION) * ([^ ]*) (.*);$", line)
            if m:
                kw, n, body = m.groups()
                kw = kw.lower()
                out.append(f"#if defined(__NEED_{kw}_{n}) && !defined(__DEFINED_{kw}_{n})\n{kw} {n} {body};\n#define __DEFINED_{kw}_{n}\n#endif\n")
                continue
            out.append(line)
    return "\n".join(out) + "\n"


def ensure_sysroot():
    musl = os.path.join(THIRD_PARTY, "musl")
    libcxx = os.path.join(THIRD_PARTY, "llvm-project", "libcxx", "include")
    if not os.path.isdir(musl) or not os.path.isdir(libcxx):
        raise SystemExit("[!] third_party headers missing. Run: python tools/fetch_third_party.py")
    stamp = os.path.join(SYSROOT, ".stamp")
    if os.path.isfile(stamp):
        return
    if os.path.isdir(SYSROOT):
        shutil.rmtree(SYSROOT)
    inc = os.path.join(SYSROOT, "include")
    shutil.copytree(os.path.join(musl, "include"), inc, ignore=shutil.ignore_patterns("*.in"))
    bits = os.path.join(inc, "bits")
    os.makedirs(bits, exist_ok=True)
    for src in (os.path.join(musl, "arch", "generic", "bits"), os.path.join(musl, "arch", "aarch64", "bits")):
        for fn in os.listdir(src):
            if not fn.endswith(".in"):
                shutil.copy2(os.path.join(src, fn), os.path.join(bits, fn))
    with open(os.path.join(bits, "alltypes.h"), "w", encoding="utf-8", newline="\n") as f:
        f.write(mkalltypes(os.path.join(musl, "arch", "aarch64", "bits", "alltypes.h.in"),
                           os.path.join(musl, "include", "alltypes.h.in")))
    sc_in = open(os.path.join(musl, "arch", "aarch64", "bits", "syscall.h.in"), encoding="utf-8").read()
    sc = sc_in + "".join(l.replace("__NR_", "SYS_") + "\n" for l in sc_in.splitlines() if "__NR_" in l)
    with open(os.path.join(bits, "syscall.h"), "w", encoding="utf-8", newline="\n") as f:
        f.write(sc)

    cxxcfg = os.path.join(SYSROOT, "cxxcfg")
    os.makedirs(cxxcfg, exist_ok=True)
    with open(os.path.join(cxxcfg, "__config_site"), "w", encoding="utf-8", newline="\n") as f:
        f.write(CONFIG_SITE)
    shutil.copy2(os.path.join(THIRD_PARTY, "llvm-project", "libcxx", "vendor", "llvm", "default_assertion_handler.in"),
                 os.path.join(cxxcfg, "__assertion_handler"))
    open(stamp, "w").close()
    print(f"[+] sysroot generated: {SYSROOT}")


# ----------------------------------------------------------------------------------------------
# Compile & link
# ----------------------------------------------------------------------------------------------
ZSTD_URL = "https://github.com/facebook/zstd/releases/download/v1.5.7/zstd-1.5.7.tar.gz"
ZSTD_SHA256 = "eb33e51f49a15e023950cd7825ca74a4a2b43db8354825ac24fc1b7ee09e6fa3"  # same pin as CMakeLists.txt


def deps_cache_dir() -> str:
    """Download cache shared with the CMake build: $FEFW_DEPS_DIR, else the platform's user cache folder."""
    if os.environ.get("FEFW_DEPS_DIR"):
        return os.environ["FEFW_DEPS_DIR"]
    if os.name == "nt" and os.environ.get("LOCALAPPDATA"):
        base = os.environ["LOCALAPPDATA"]
    elif sys.platform == "darwin":
        base = os.path.expanduser("~/Library/Caches")
    else:
        base = os.environ.get("XDG_CACHE_HOME") or os.path.expanduser("~/.cache")
    return os.path.join(base, "fefw", "deps")


def zstd_lib_dir() -> str:
    lib = os.path.join(BUILD_DIR, "zstd-1.5.7", "lib")
    if os.path.isfile(os.path.join(lib, "zstd.h")):
        return lib
    import hashlib
    import tarfile
    import urllib.request
    tarball = os.path.join(deps_cache_dir(), "zstd-1.5.7.tar.gz")
    if not os.path.isfile(tarball):
        os.makedirs(os.path.dirname(tarball), exist_ok=True)
        print(f"[+] downloading {ZSTD_URL}")
        urllib.request.urlretrieve(ZSTD_URL, tarball + ".part")
        os.replace(tarball + ".part", tarball)
    with open(tarball, "rb") as f:
        if hashlib.sha256(f.read()).hexdigest() != ZSTD_SHA256:
            raise SystemExit(f"[!] {tarball}: SHA-256 mismatch; delete it and retry")
    os.makedirs(BUILD_DIR, exist_ok=True)
    with tarfile.open(tarball) as tf:
        tf.extractall(BUILD_DIR, filter="data")
    return lib


def collect_sources():
    zlib = zstd_lib_dir()
    cxx = [os.path.join(FOUNDATION_DIR, "src", f) for f in
           ("game_table.cpp", "msbt_patcher.cpp", "bntx_patcher.cpp", "vfs_overlay.cpp", "plugin_host_core.cpp")]
    cxx += sorted(glob.glob(os.path.join(NX_DIR, "src", "*.cpp")))
    c = []
    for sub in ("common", "compress", "decompress"):
        c += sorted(glob.glob(os.path.join(zlib, sub, "*.c")))
    asm = [os.path.join(NX_DIR, "crt0.S")]
    return cxx, c, asm, zlib


def common_flags(clang: str, zlib: str):
    return [
        "--target=aarch64-none-elf", "-march=armv8-a", "-mcpu=cortex-a57",
        "-fPIC", "-O2", "-g0", "-ffunction-sections", "-fdata-sections",
        "-fvisibility=hidden", "-fno-stack-protector", "-fno-unwind-tables", "-fno-asynchronous-unwind-tables",
        "-fno-common", "-nostdinc", "-D__SWITCH__", "-DFEFW_NX_MODULE=1", f'-DFEFW_VERSION="{VERSION}"',
        "-DZSTD_DISABLE_ASM", "-DZSTD_NO_TRACE", "-DDEBUGLEVEL=0", "-DZSTD_LEGACY_SUPPORT=0",
        "-DZSTDLIB_VISIBILITY=", "-DZSTDERRORLIB_VISIBILITY=", "-DZSTDLIB_VISIBLE=", "-DZSTDERRORLIB_VISIBLE=",
        "-DZSTDLIB_HIDDEN=", "-DZSTDERRORLIB_HIDDEN=",
    ], [
        "-isystem", clang_resource_include(clang),
        "-isystem", os.path.join(SYSROOT, "include"),
        "-I", zlib,
    ]


def _mode_suffix() -> str:
    return "_dyn" if (LOADER == "nro" and HOOK_MODE == "dynamic") else ""


def _gen_dir() -> str:
    return os.path.join(BUILD_DIR, "gen" + _mode_suffix())


def compile_all(clang: str, jobs: int):
    cxx, c, asm, zlib = collect_sources()
    flags, sys_inc = common_flags(clang, zlib)
    cxx_flags = flags + [
        "-std=c++20", "-fno-exceptions", "-fno-rtti", "-fno-threadsafe-statics", "-fvisibility-inlines-hidden",
        "-nostdinc++", "-D_LIBCPP_DISABLE_EXTERN_TEMPLATE", "-D_LIBCPP_HAS_NO_PRAGMA_SYSTEM_HEADER_DISABLED",
        "-DFEFW_FOUNDATION_NO_STD_FILESYSTEM=1", "-Wno-unused-command-line-argument",
        "-isystem", os.path.join(SYSROOT, "cxxcfg"),
        "-isystem", os.path.join(THIRD_PARTY, "llvm-project", "libcxx", "include"),
    ] + sys_inc + ["-I", os.path.join(FOUNDATION_DIR, "include"), "-I", os.path.join(NX_DIR, "src"), "-I", _gen_dir()]
    if LOADER == "nro":
        dyn_flag = f"-DFEFW_HOOK_MODE_DYNAMIC={1 if HOOK_MODE == 'dynamic' else 0}"
        cxx_flags += ["-DFEFW_NX_NRO=1", dyn_flag]
        flags = flags + ["-DFEFW_NX_NRO=1", dyn_flag]
    else:
        cxx_flags += ["-DFEFW_HOOK_MODE_DYNAMIC=0"]
        flags = flags + ["-DFEFW_HOOK_MODE_DYNAMIC=0"]
    c_flags = flags + ["-std=c11", "-w"] + sys_inc
    obj_dir = OBJ_DIR if LOADER == "static" else OBJ_DIR + "_nro" + _mode_suffix()
    os.makedirs(obj_dir, exist_ok=True)
    tasks = []
    for src in cxx:
        tasks.append((src, cxx_flags))
    for src in c:
        tasks.append((src, c_flags))
    for src in asm:
        tasks.append((src, flags))

    def obj_name(src):
        rel = os.path.relpath(src, os.path.dirname(FOUNDATION_DIR)) if src.startswith(FOUNDATION_DIR) else src
        return os.path.join(obj_dir, re.sub(r"[\\/:. ]+", "_", rel) + ".o")

    def run(task):
        src, fl = task
        obj = obj_name(src)
        if _obj_is_up_to_date(obj, src, clang, fl):
            return obj, None, False
        dep = obj + ".d"
        cmd = [clang] + fl + ["-MMD", "-MF", dep, "-c", src, "-o", obj]
        p = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace")
        if p.returncode != 0:
            return obj, f"{os.path.basename(src)}:\n{p.stderr}", True
        _write_obj_hash(obj, clang, fl)
        return obj, None, True

    _log(f"[>] compiling runtime ({len(tasks)} translation units, jobs={jobs})...")
    objs, errors = [], []
    compiled = 0
    with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as ex:
        for obj, err, did_compile in ex.map(run, tasks):
            objs.append(obj)
            if did_compile:
                compiled += 1
            if err:
                errors.append(err)
    if errors:
        for e in errors:
            _log(e[:6000])
        raise SystemExit(f"[!] {len(errors)} compile error(s)")
    cached = len(objs) - compiled
    _log(f"[+] compiled {compiled} runtime object(s) ({cached} cached)")
    return objs


def link(lld: str, objs, out_elf: str):
    suf = _mode_suffix()
    vscript = os.path.join(BUILD_DIR, f"exports{suf}.map")
    if LOADER == "nro":
        # every entry point the main bootstrap looks up by name (PLT redirects + static mid-function hooks)
        mid_exps = nro_bootstrap.mid_hook_exports(PROFILE["mid_hooks"]) if HOOK_MODE == "static" else []
        exports = [exp for _imp, exp in nro_bootstrap.PLT_HOOKS] + mid_exps + ["fefw_nx_module_init"]
    else:
        exports = ["_ZN2nn2fs8OpenFileEPNS0_10FileHandleEPKci", "_ZN2nn2fs8ReadFileENS0_10FileHandleElPvm",
                   "_ZN2nn2fs8ReadFileEPmNS0_10FileHandleElPvm", "_ZN2nn2fs11GetFileSizeEPlNS0_10FileHandleE",
                   "_ZN2nn2fs9CloseFileENS0_10FileHandleE", "fefw_nx_module_init"]
    with open(vscript, "w", encoding="utf-8") as f:
        f.write("{\n  global:\n" + "".join(f"    {e};\n" for e in exports) + "  local: *;\n};\n")
    rsp = os.path.join(BUILD_DIR, f"link{suf}.rsp")
    with open(rsp, "w", encoding="utf-8") as f:
        f.write("\n".join('"' + o.replace("\\", "/") + '"' for o in objs))
    cmd = [lld, "-shared", "--gc-sections", "-T", os.path.join(NX_DIR, "link.ld"),
           "--version-script", vscript, "--hash-style=sysv", "-z", "now", "-z", "noexecstack",
           "-z", "max-page-size=0x1000", "-Bsymbolic", "--init=fefw_nx_module_init",
           "--no-undefined-version", "--allow-shlib-undefined",
           "-soname", MODULE_NAME if LOADER == "static" else "fefw_foundation",
           "-o", out_elf, "@" + rsp]
    p = subprocess.run(cmd, capture_output=True, text=True)
    if p.returncode != 0:
        print(p.stdout + p.stderr)
        raise SystemExit("[!] link failed")
    print(f"[+] linked {out_elf} ({os.path.getsize(out_elf):,} bytes)")


# ----------------------------------------------------------------------------------------------
# Validation: every import must be exported by a real game module
# ----------------------------------------------------------------------------------------------
def elf_dynsyms(path: str):
    elf = open(path, "rb").read()
    shoff, = struct.unpack_from("<Q", elf, 0x28)
    shentsize, shnum, shstrndx = struct.unpack_from("<HHH", elf, 0x3A)
    secs = [struct.unpack_from("<IIQQQQIIQQ", elf, shoff + i * shentsize) for i in range(shnum)]
    dynsym = next(s for s in secs if s[1] == 11)
    strtab = secs[dynsym[6]]
    out = []
    for k in range(1, dynsym[5] // 24):
        name, info, other, shndx, value, size = struct.unpack_from("<IBBHQQ", elf, dynsym[4] + k * 24)
        end = elf.index(b"\0", strtab[4] + name)
        out.append((elf[strtab[4] + name:end].decode("latin1"), shndx != 0, info >> 4))
    return out


def validate_imports(out_elf: str, *, quiet: bool = False):
    global _ALL_EXPORTS
    with _IMPORTS_LOCK:
        load_profile(_ARGS)
        if PROFILE_FROM_EXEFS:
            if _ALL_EXPORTS is None:
                _ALL_EXPORTS = game_profile.all_exports(GAME_EXEFS)
            exports = _ALL_EXPORTS
        else:
            exports = PROFILE["exports"]
    syms = elf_dynsyms(out_elf)
    missing, used = [], {}
    rec_updates = {}
    for name, defined, bind in syms:
        if defined:
            continue
        if name in exports:
            used.setdefault(exports[name], []).append(name)
            rec_updates[name] = exports[name]
        elif bind != 2:  # STB_WEAK may stay unresolved
            missing.append(name)
    with _IMPORTS_LOCK:
        RECORDED_IMPORTS.update(rec_updates)
    exported = sorted(n for n, d, _ in syms if d)
    if not quiet:
        lines = [f"[+] module exports: {', '.join(exported)}"]
        for mod, names in sorted(used.items()):
            lines.append(f"    imports from {mod}: {len(names)} ({', '.join(sorted(names)[:12])}{' ...' if len(names) > 12 else ''})")
        _log("\n".join(lines))
    if missing:
        lines = ["[!] unresolved imports (not exported by any game module):"] + [f"      {n}" for n in sorted(missing)]
        _log("\n".join(lines))
        if not PROFILE_FROM_EXEFS:
            raise SystemExit("[!] these imports are not in the game profile: rebuild locally with the game files "
                             "and update the profile (tools/game_profile.py)")
        raise SystemExit("[!] module would fail to link at boot")
    need = {"_ZN2nn2fs8OpenFileEPNS0_10FileHandleEPKci", "_ZN2nn2fs9CloseFileENS0_10FileHandleE"}
    if LOADER == "static" and not need.issubset(exported):
        raise SystemExit("[!] nn::fs interposer symbols are not exported")


# ----------------------------------------------------------------------------------------------
# Packaging
# ----------------------------------------------------------------------------------------------
# ----------------------------------------------------------------------------------------------
# Static fallback: offsets of the real nn::fs entry points inside the game's sdk module.
# ----------------------------------------------------------------------------------------------
SDK_FS_SYMBOLS = [
    "_ZN2nn2fs8OpenFileEPNS0_10FileHandleEPKci",
    "_ZN2nn2fs8ReadFileENS0_10FileHandleElPvm",
    "_ZN2nn2fs8ReadFileEPmNS0_10FileHandleElPvm",
    "_ZN2nn2fs11GetFileSizeEPlNS0_10FileHandleE",
    "_ZN2nn2fs9CloseFileENS0_10FileHandleE",
    "_ZN2nn2fs12GetEntryTypeEPNS0_18DirectoryEntryTypeEPKc",
    "_ZN2nn2fs13OpenDirectoryEPNS0_15DirectoryHandleEPKci",
    "_ZN2nn2fs22GetDirectoryEntryCountEPlNS0_15DirectoryHandleE",
    "_ZN2nn2fs13ReadDirectoryEPlPNS0_14DirectoryEntryENS0_15DirectoryHandleEl",
    "_ZN2nn2fs14CloseDirectoryENS0_15DirectoryHandleE",
    # nn::ro (NRO loading; used by the NRO probe / future dynamic foundation loader)
    "_ZN2nn2ro10InitializeEv",
    "_ZN2nn2ro13GetBufferSizeEPmPKv",
    "_ZN2nn2ro18RegisterModuleInfoEPNS0_16RegistrationInfoEPKv",
    "_ZN2nn2ro10LoadModuleEPNS0_6ModuleEPKvPvmi",
    "_ZN2nn2ro18LookupModuleSymbolEPmPKNS0_6ModuleEPKc",
]
GEN_DIR = os.path.join(BUILD_DIR, "gen")


def generate_headers():
    """Writes build/nx/gen[_dyn]/fefw_sdk_offsets.h and fefw_game_offsets.h from the game profile."""
    sdk = PROFILE["sdk"]
    missing = [n for n in SDK_FS_SYMBOLS if n not in sdk["syms"]]
    if missing:
        raise SystemExit(f"[!] game profile lacks sdk symbols: {missing}")
    gdir = _gen_dir()
    os.makedirs(gdir, exist_ok=True)
    sdk_lines = [
        "// Generated from the game profile. Do not edit.",
        "#pragma once",
        f"#define FEFW_SDK_MOD0_OFFSET 0x{sdk['mod0']:x}u",
        "struct FefwSdkSym { const char* name; unsigned long long offset; };",
        "static const FefwSdkSym kFefwSdkSyms[] = {",
    ]
    for n in SDK_FS_SYMBOLS:
        sdk_lines.append(f'    {{"{n}", 0x{sdk["syms"][n]:x}ull}},')
    sdk_lines.append("};")
    _write_text_if_changed(os.path.join(gdir, "fefw_sdk_offsets.h"), "\n".join(sdk_lines) + "\n")

    game_lines = [
        "// Generated from the game profile. Do not edit.",
        "#pragma once",
        f"#define FEFW_MAIN_TEXT_SIZE 0x{PROFILE['main']['text_size']:x}ull",
    ]
    for k, v in sorted(PROFILE["game"].items()):
        game_lines.append(f"#define FEFW_GAME_{k} 0x{v:x}ull")
    names = "".join(f'"{name}", ' for name, _va, _insn in PROFILE["mid_hooks"])
    sites = "".join(f'{{"{name}", 0x{va:x}ull, 0x{insn:x}u}}, ' for name, va, insn in PROFILE["mid_hooks"])
    game_lines.append(f"#define FEFW_MAX_MID_HOOKS {nro_bootstrap.MAX_MID_HOOKS}")
    game_lines.append(f'#define FEFW_MID_HOOK_NAMES {names}""')
    game_lines.append(f"#define FEFW_MID_HOOK_SITES {sites}")
    _write_text_if_changed(os.path.join(gdir, "fefw_game_offsets.h"), "\n".join(game_lines) + "\n")


def load_profile(args):
    """Resolves the game profile: --profile / FEFW_GAME_PROFILE, else game exefs + hooks file."""
    global PROFILE, PROFILE_FROM_EXEFS
    if PROFILE is not None:
        return
    spec = args.profile or PROFILE_SPEC
    hooks = args.hooks or HOOKS_FILE
    if spec:
        PROFILE = game_profile.load(spec)
        print(f"[+] game profile loaded (main {PROFILE['main']['build_id'][:16]}...)")
    elif hooks and os.path.isfile(os.path.join(GAME_EXEFS, "sdk")):
        sdk_syms = SDK_FS_SYMBOLS + [n for n in nro_bootstrap.SDK_SYMS.values() if n not in SDK_FS_SYMBOLS]
        PROFILE = game_profile.from_exefs(GAME_EXEFS, game_profile.load_hooks(hooks), sdk_syms)
        PROFILE_FROM_EXEFS = True
        print(f"[+] game profile read from the game exefs + {os.path.basename(hooks)}")
    else:
        raise SystemExit("[!] no game profile: pass --profile <file> (or FEFW_GAME_PROFILE), or --game-exefs <dir> "
                         "with --hooks <file> (or FEFW_GAME_HOOKS)")


def resolve_title_id(args) -> str:
    tid = args.title_id or os.environ.get("FEFW_TITLE_ID")
    if not tid:
        if PROFILE is None and (args.profile or PROFILE_SPEC or args.hooks or HOOKS_FILE):
            load_profile(args)
        tid = (PROFILE or {}).get("title_id")
    if not tid or not re.fullmatch(r"[0-9A-Fa-f]{16}", tid):
        raise SystemExit("[!] game title id unknown or invalid: pass --title-id, set FEFW_TITLE_ID, or add "
                         '"title_id" to the hooks file')
    return tid.upper()


def save_recorded_profile():
    if PROFILE_FROM_EXEFS:
        PROFILE["exports"] = dict(sorted(RECORDED_IMPORTS.items()))
        out = os.path.join(BUILD_DIR, "game_profile.json")
        game_profile.save(PROFILE, out)
        print(f"[+] game profile saved: {out}\n    (one line for CI: python tools/game_profile.py encode <that file>)")


def resolve_vanilla_npdm() -> str:
    cand = NPDM_PATH or (os.path.join(GAME_EXEFS, "main.npdm") if GAME_EXEFS else "")
    if cand and os.path.isfile(cand):
        return cand
    raise SystemExit("[!] --hook-mode dynamic requires vanilla main.npdm: pass --npdm <path> or --game-exefs <dir>")


def build_foundation(jobs: int):
    src_npdm = resolve_vanilla_npdm() if (LOADER == "nro" and HOOK_MODE == "dynamic") else None
    clang = find_tool("clang")
    lld = find_tool("ld.lld")
    ensure_sysroot()
    generate_headers()
    objs = compile_all(clang, jobs)
    out_elf = os.path.join(BUILD_DIR, (MODULE_NAME if LOADER == "static" else NRO_BASENAME + _mode_suffix()) + ".elf")
    link(lld, objs, out_elf)
    validate_imports(out_elf)
    pkg = os.path.join(RELEASE_DIR, FOUNDATION_PKG)
    if os.path.isdir(pkg):
        shutil.rmtree(pkg)
    if LOADER == "nro":
        dst = os.path.join(pkg, "romfs", NRO_ROMFS_DIR)
        nro = os.path.join(dst, NRO_BASENAME + ".nro")
        nso_tool.cmd_elf2nro(argparse.Namespace(elf=out_elf, out=nro))
        nso_tool.cmd_mknrr(argparse.Namespace(out=os.path.join(dst, NRO_BASENAME + ".nrr"), nro=[nro],
                                              program_id=TITLE_ID, format=1))
        build_id, ips, _records, boot_nso = nro_bootstrap.build(
            NX_DIR, os.path.join(BUILD_DIR, "boot" + _mode_suffix()), PROFILE,
            find_tool("clang"), find_tool("ld.lld"), hook_mode=HOOK_MODE,
        )
        os.makedirs(os.path.join(pkg, "exefs"), exist_ok=True)
        with open(os.path.join(pkg, "exefs", build_id + ".ips"), "wb") as f:
            f.write(ips)
        shutil.copy2(boot_nso, os.path.join(pkg, "exefs", MODULE_NAME))
        if src_npdm:
            dst_npdm = os.path.join(pkg, "exefs", "main.npdm")
            patched = npdm_patcher.patch_npdm_file(src_npdm, dst_npdm)
            print(f"[+] patched exefs/main.npdm ({len(patched)} bytes; KAC code-patch SVCs enabled)")
        with open(os.path.join(pkg, "README.txt"), "w", encoding="utf-8") as f:
            if HOOK_MODE == "dynamic":
                f.write(f"FEFW RuntimePatcher {VERSION} (NRO loader, dynamic hook mode)\n"
                        "exefs/<main build id>.ips redirects only main's 8 nn::fs / nn::hid PLT entries to the\n"
                        "unified bootstrap in exefs/subsdk9. exefs/main.npdm enables runtime code-patching SVCs so\n"
                        "romfs/fefw/runtime_patcher.nro installs mid-function hooks lazily at runtime with no 128-slot\n"
                        "IPS cave limit. Required by every FEFW mod; enable it in the emulator's add-on list.\n")
            else:
                f.write(f"FEFW RuntimePatcher {VERSION} (NRO loader, static IPS hook mode)\n"
                        "exefs/<main build id>.ips redirects main's nn::fs PLT entries and hook sites to the bootstrap in\n"
                        "exefs/subsdk9, which loads romfs/fefw/runtime_patcher.nro through nn::ro. No rtld/npdm patch required.\n"
                        "Required by every FEFW class mod; enable it in the emulator's add-on list.\n")
        return nro
    out_nso = os.path.join(pkg, "exefs", MODULE_NAME)
    nso_tool.cmd_elf2nso(argparse.Namespace(elf=out_elf, out=out_nso))
    with open(os.path.join(pkg, "README.txt"), "w", encoding="utf-8") as f:
        f.write(f"FEFW RuntimePatcher {VERSION} (static subsdk9 loader)\n"
                "Required by every FEFW class mod. Copy this folder next to the class mod folders in\n"
                f"<emulator>/load/{TITLE_ID}/ and enable it in the emulator's add-on list.\n")
    return out_nso


def discover_mods():
    mods = []
    manifests = sorted(mp for d in MODS_DIRS for mp in glob.glob(os.path.join(d, "*", "manifest.json")))
    if not manifests:
        print(f"[i] no mods found in {os.pathsep.join(MODS_DIRS)}")
    for mp in manifests:
        with open(mp, encoding="utf-8") as f:
            m = json.load(f)
        if not m.get("enabled", True):
            continue
        m["_mod_dir"] = os.path.dirname(mp)
        mods.append(m)
    return mods


def package_name(mod_id: str, manifest=None) -> str:
    if isinstance(manifest, dict):
        override = manifest.get("package_name")
        if isinstance(override, str) and re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9_\-]{0,63}", override):
            return override
    return "FEFW_" + "_".join(w.capitalize() for w in re.split(r"[_\-\s]+", mod_id) if w) + "_Mod"


PLUGIN_ROMFS_DIR = "fefw/plugins"   # <pkg>/romfs/fefw/plugins/<name>.nro + .nrr, loaded by the runtime


def build_plugin(m, pkg, inner_jobs=None):
    """Builds a mod's code plugin (manifest "plugin": {"name", "sources", ...}) into an NRO + NRR."""
    spec = m["plugin"]
    name = spec["name"]
    clang = find_tool("clang")
    lld = find_tool("ld.lld")
    out_dir = os.path.join(BUILD_DIR, "plugins", name)
    os.makedirs(out_dir, exist_ok=True)
    mod_dir = m["_mod_dir"]
    use_sysroot = bool(spec.get("use_sysroot", False))
    if use_sysroot:
        ensure_sysroot()
    base = ["--target=aarch64-none-elf", "-march=armv8-a", "-mcpu=cortex-a57", "-fPIC", "-O2", "-g0",
            "-ffunction-sections", "-fdata-sections", "-fvisibility=hidden", "-fno-stack-protector",
            "-fno-unwind-tables", "-fno-asynchronous-unwind-tables", "-ffreestanding", "-nostdinc",
            "-Wno-unused-command-line-argument", "-DFEFW_NX_NRO=1"]
    for d in spec.get("defines", []):
        base.append("-D" + str(d))
    base += ["-isystem", clang_resource_include(clang)]
    if use_sysroot:
        base += ["-isystem", os.path.join(SYSROOT, "include")]
    base += ["-I", os.path.join(FOUNDATION_DIR, "include")]
    for inc in spec.get("include_dirs", []):
        base += ["-I", os.path.join(mod_dir, inc)]
    c_flags = ["-std=c11"]
    cxx_flags = ["-std=c++20", "-fno-exceptions", "-fno-rtti", "-fno-threadsafe-statics", "-nostdinc++"]

    rel_sources = list(spec.get("sources", [])) + list(spec.get("nx_sources", []))
    src_entries = [(os.path.join(mod_dir, s), s) for s in rel_sources] + [(os.path.join(NX_DIR, "crt0.S"), "__crt0.S")]

    def _compile_one(entry):
        src, rel_key = entry
        norm_rel = re.sub(r"[\\/:. ]+", "_", rel_key.lstrip("\\/"))
        obj = os.path.join(out_dir, norm_rel + ".o")
        ext = os.path.splitext(src)[1]
        if ext in (".cpp", ".cc", ".cxx"):
            fl = base + cxx_flags
        elif ext == ".c":
            fl = base + c_flags
        else:  # .S / .s assembly
            fl = base
        if _obj_is_up_to_date(obj, src, clang, fl):
            return obj, None, False
        dep = obj + ".d"
        p = subprocess.run([clang] + fl + ["-MMD", "-MF", dep, "-c", src, "-o", obj],
                           capture_output=True, text=True, encoding="utf-8", errors="replace")
        if p.returncode != 0:
            return obj, f"[!] plugin {name}: compile failed ({rel_key}):\n{p.stderr[:6000]}", True
        _write_obj_hash(obj, clang, fl)
        return obj, None, True

    objs = []
    compiled = 0
    max_w = inner_jobs if inner_jobs is not None else (os.cpu_count() or 4)
    if len(src_entries) <= 2 or max_w <= 1:
        for entry in src_entries:
            obj, err, did = _compile_one(entry)
            if err:
                raise SystemExit(err)
            objs.append(obj)
            if did:
                compiled += 1
    else:
        workers = max(1, min(len(src_entries), max_w))
        with concurrent.futures.ThreadPoolExecutor(max_workers=workers) as ex:
            for obj, err, did in ex.map(_compile_one, src_entries):
                if err:
                    raise SystemExit(err)
                objs.append(obj)
                if did:
                    compiled += 1
    vscript = os.path.join(out_dir, "exports.map")
    _write_text_if_changed(vscript, "{ global: fefw_plugin_main; local: *; };\n")
    link_ld = os.path.join(NX_DIR, "link.ld")
    elf = os.path.join(out_dir, name + ".elf")
    dst = os.path.join(pkg, "romfs", *PLUGIN_ROMFS_DIR.split("/"))
    nro = os.path.join(dst, name + ".nro")
    nrr = os.path.join(dst, name + ".nrr")

    need_link = compiled > 0 or not (os.path.isfile(elf) and os.path.isfile(nro) and os.path.isfile(nrr))
    if not need_link:
        try:
            elf_m = os.stat(elf).st_mtime_ns
            nro_m = min(os.stat(nro).st_mtime_ns, os.stat(nrr).st_mtime_ns)
            inputs_m = max(os.stat(p).st_mtime_ns for p in objs + [vscript, link_ld])
            if inputs_m > elf_m or elf_m > nro_m:
                need_link = True
        except OSError:
            need_link = True

    if need_link:
        p = subprocess.run([lld, "-shared", "--gc-sections", "-T", link_ld,
                            "--version-script", vscript, "--hash-style=sysv", "-z", "now", "-z", "noexecstack",
                            "-z", "max-page-size=0x1000", "-Bsymbolic", "--allow-shlib-undefined",
                            "-soname", "fefw_plugin_" + name, "-o", elf] + objs, capture_output=True, text=True)
        if p.returncode != 0:
            raise SystemExit(f"[!] plugin {name}: link failed:\n{p.stdout}{p.stderr}")
        validate_imports(elf, quiet=True)
        nso_tool.cmd_elf2nro(argparse.Namespace(elf=elf, out=nro))
        nso_tool.cmd_mknrr(argparse.Namespace(out=nrr, nro=[nro], program_id=TITLE_ID, format=1))
    else:
        validate_imports(elf, quiet=True)
    return [os.path.relpath(nro, pkg), os.path.relpath(nrr, pkg)], compiled, len(objs) - compiled


def _write_overlay_manifest(m, classes_dir):
    """Write a single plain-text JSON manifest into romfs/GameData/Classes/<id>.json.

    Both PC and Switch/emulator read this exact file, so players can edit class stats on either platform
    and startup never parses a duplicate root manifest.json. Large machine-generated data-only manifests
    (> 256 KiB without `classes`) are written compactly to reduce disk size and startup parse time.
    """
    clean = {k: v for k, v in m.items() if not k.startswith("_")}
    pretty = json.dumps(clean, ensure_ascii=False, indent=2)
    if not clean.get("classes") and len(pretty.encode("utf-8")) > 256 * 1024:
        text = json.dumps(clean, ensure_ascii=False, separators=(",", ":"))
    else:
        text = pretty + "\n"
    out_path = os.path.join(classes_dir, f"{m['id']}.json")
    _write_text_if_changed(out_path, text)
    return out_path


def _emit_virtual_placeholders(m, pkg_romfs, existing_rel=None):
    """Create 0-byte placeholder files in `<pkg>/romfs/` for every virtual VFS target
    (`file_aliases`, `bntx_aliases`, `zstd_deltas`) that is not already on disk.

    PC recompilation runtimes only invoke `edit_file` callbacks for paths present in the base
    RomFS or a mod's `romfs/` overlay tree, and Switch titles that probe `nn::fs::GetEntryType`
    before `OpenFile` also require an entry to exist. At runtime, RuntimePatcher replaces the
    0-byte placeholder in memory with the synthesized bytes.
    """
    existing_rel = existing_rel or set()
    targets = set()
    for key in ("file_aliases", "bntx_aliases", "zstd_deltas"):
        section = m.get(key)
        if isinstance(section, dict):
            targets.update(k for k in section if isinstance(k, str) and k)
    created = 0
    kept_rels = []
    for vpath in sorted(targets):
        rel = vpath.lstrip("/")
        if not rel:
            continue
        rel_os = os.path.join(*rel.split("/"))
        norm_romfs_rel = os.path.normcase(os.path.join("romfs", rel_os))
        if norm_romfs_rel in existing_rel:
            continue
        dst = os.path.join(pkg_romfs, rel_os)
        kept_rels.append(os.path.join("romfs", rel_os))
        if not (os.path.isfile(dst) and os.path.getsize(dst) == 0):
            os.makedirs(os.path.dirname(dst), exist_ok=True)
            open(dst, "wb").close()
        created += 1
    return created, kept_rels


_WORKTREE_ROOT_CACHE = {}


def _find_git_main_worktree(path):
    """If `path` lives inside a linked git worktree, return `(worktree_root, main_root)`.
    Otherwise return `(None, None)`. Results are cached per directory."""
    key = os.path.normcase(os.path.abspath(path))
    with _WORKTREE_LOCK:
        if key in _WORKTREE_ROOT_CACHE:
            return _WORKTREE_ROOT_CACHE[key]
    res = (None, None)
    try:
        top = subprocess.check_output(
            ["git", "-C", path, "rev-parse", "--show-toplevel"],
            stderr=subprocess.DEVNULL, text=True,
        ).strip()
        common = subprocess.check_output(
            ["git", "-C", path, "rev-parse", "--git-common-dir"],
            stderr=subprocess.DEVNULL, text=True,
        ).strip()
        if top and common:
            wt_root = os.path.abspath(top)
            common_abs = os.path.abspath(os.path.join(path, common))
            main_root = os.path.dirname(common_abs)
            if os.path.normcase(main_root) != os.path.normcase(wt_root) and os.path.isdir(main_root):
                res = (wt_root, main_root)
    except (OSError, subprocess.SubprocessError):
        pass
    with _WORKTREE_LOCK:
        _WORKTREE_ROOT_CACHE[key] = res
    return res


def _copy_main_worktree_ignored_romfs(mod_dir, pkg_romfs, existing_rel=None):
    """When building from a linked git worktree, copy any gitignored files under `romfs/` from the
    main checkout (e.g. large local audio/media assets excluded from git) into `pkg_romfs` without
    overwriting files already staged from the worktree."""
    existing_rel = existing_rel or set()
    wt_root, main_root = _find_git_main_worktree(mod_dir)
    if not main_root:
        return 0, []
    rel_mod = os.path.relpath(os.path.abspath(mod_dir), wt_root)
    if rel_mod.startswith(".."):
        return 0, []
    rel_romfs_posix = os.path.join(rel_mod, "romfs").replace("\\", "/")
    main_romfs = os.path.join(main_root, rel_mod, "romfs")
    if not os.path.isdir(main_romfs):
        return 0, []
    try:
        out = subprocess.check_output(
            ["git", "-C", main_root, "ls-files", "-z", "--others", "--ignored", "--exclude-standard",
             "--", rel_romfs_posix],
            stderr=subprocess.DEVNULL,
        )
    except (OSError, subprocess.SubprocessError):
        return 0, []
    prefix = rel_romfs_posix.rstrip("/") + "/"
    staged = 0
    kept_rels = []
    for raw in out.split(b"\x00"):
        if not raw:
            continue
        rel_git = raw.decode("utf-8", errors="surrogateescape")
        if not rel_git.startswith(prefix):
            continue
        inner = rel_git[len(prefix):]
        rel_os = os.path.join(*inner.split("/"))
        pkg_rel = os.path.join("romfs", rel_os)
        if os.path.normcase(pkg_rel) in existing_rel:
            continue
        src = os.path.join(main_root, *rel_git.split("/"))
        dst = os.path.join(pkg_romfs, rel_os)
        if os.path.isfile(src):
            _copy_if_changed(src, dst)
            kept_rels.append(pkg_rel)
            staged += 1
    return staged, kept_rels


def _prune_stale_pkg_files(pkg: str, kept_norm: set):
    for root_dir, _, files in os.walk(pkg, topdown=False):
        rel_dir = os.path.relpath(root_dir, pkg)
        for fn in files:
            rel_key = os.path.normcase(fn if rel_dir == "." else os.path.join(rel_dir, fn))
            if rel_key not in kept_norm:
                try:
                    os.remove(os.path.join(root_dir, fn))
                except OSError:
                    pass
        if rel_dir != ".":
            try:
                if not os.listdir(root_dir):
                    os.rmdir(root_dir)
            except OSError:
                pass


def build_mods(jobs: int = None):
    mods = discover_mods()
    if not mods:
        return []
    jobs = max(1, jobs or os.cpu_count() or 4)
    # Pre-initialize shared state once before worker threads start.
    if any((m.get("plugin") or {}).get("use_sysroot") for m in mods):
        ensure_sysroot()
    if any(m.get("plugin") for m in mods):
        clang_resource_include(find_tool("clang"))
        with _IMPORTS_LOCK:
            load_profile(_ARGS)
            global _ALL_EXPORTS
            if PROFILE_FROM_EXEFS and _ALL_EXPORTS is None:
                _ALL_EXPORTS = game_profile.all_exports(GAME_EXEFS)

    t0 = time.monotonic()
    _log(f"[>] building {len(mods)} mod package(s) (jobs={jobs})...")
    inner_jobs = max(1, jobs // min(4, len(mods))) if jobs > 1 else 1

    def _build_one(m):
        pkg_name = package_name(m["id"], m)
        pkg = os.path.join(RELEASE_DIR, pkg_name)
        os.makedirs(pkg, exist_ok=True)
        kept = set()
        classes_dir = os.path.join(pkg, "romfs", "GameData", "Classes")
        # Both PC and Switch discover mod manifests through romfs/GameData/Classes/<id>.json.
        has_overlay = bool(
            m.get("classes") or m.get("table_patches") or m.get("msbt_patches") or m.get("bntx_patches")
            or m.get("file_aliases") or m.get("bntx_aliases") or m.get("voice_index_patches")
            or m.get("zstd_deltas")
        )
        if has_overlay:
            os.makedirs(classes_dir, exist_ok=True)
            mf_out = _write_overlay_manifest(m, classes_dir)
            kept.add(os.path.normcase(os.path.relpath(mf_out, pkg)))
        plug_info = ""
        if m.get("plugin"):
            plug_rels, compiled, cached = build_plugin(m, pkg, inner_jobs=inner_jobs)
            for rel in plug_rels:
                kept.add(os.path.normcase(rel))
            if compiled == 0:
                plug_info = "plugin cached"
            else:
                plug_info = f"plugin compiled {compiled}/{compiled + cached}"
        # Plain romfs files shipped by the mod (new models, ...): mods/<id>/romfs/** -> <pkg>/romfs/**
        own_romfs = os.path.join(m["_mod_dir"], "romfs")
        pkg_romfs = os.path.join(pkg, "romfs")
        updated_romfs = 0
        if os.path.isdir(own_romfs):
            for root_dir, _, files in os.walk(own_romfs):
                rel_dir = os.path.relpath(root_dir, own_romfs)
                dst_dir = pkg_romfs if rel_dir == "." else os.path.join(pkg_romfs, rel_dir)
                os.makedirs(dst_dir, exist_ok=True)
                for fn in files:
                    s = os.path.join(root_dir, fn)
                    d = os.path.join(dst_dir, fn)
                    pkg_rel = os.path.join("romfs", fn) if rel_dir == "." else os.path.join("romfs", rel_dir, fn)
                    kept.add(os.path.normcase(pkg_rel))
                    if _copy_if_changed(s, d):
                        updated_romfs += 1
        wt_ignored, wt_rels = _copy_main_worktree_ignored_romfs(m["_mod_dir"], pkg_romfs, existing_rel=kept)
        for rel in wt_rels:
            kept.add(os.path.normcase(rel))
        placeholders, ph_rels = _emit_virtual_placeholders(m, pkg_romfs, existing_rel=kept)
        for rel in ph_rels:
            kept.add(os.path.normcase(rel))
        res_src = os.path.join(m["_mod_dir"], "resources")
        if os.path.isdir(res_src) and has_overlay:  # resources/*.swizzled (icons, faces, ...)
            res_dst = os.path.join(classes_dir, "resources")
            for fn in os.listdir(res_src):
                if fn.endswith(".swizzled"):
                    os.makedirs(res_dst, exist_ok=True)
                    dst_f = os.path.join(res_dst, fn)
                    _copy_if_changed(os.path.join(res_src, fn), dst_f)
                    kept.add(os.path.normcase(os.path.relpath(dst_f, pkg)))
        _prune_stale_pkg_files(pkg, kept)
        extras = []
        if plug_info:
            extras.append(plug_info)
        if wt_ignored:
            extras.append(f"{wt_ignored} gitignored from main worktree")
        if placeholders:
            extras.append(f"{placeholders} virtual placeholder(s)")
        extra = f", {', '.join(extras)}" if extras else ""
        _log(f"[+] {pkg_name}: {len(kept)} file(s){extra}, romfs only (requires {FOUNDATION_PKG})")
        return pkg_name

    workers = max(1, min(jobs, len(mods)))
    if workers <= 1:
        built = [_build_one(m) for m in mods]
    else:
        built_by_idx = {}
        with concurrent.futures.ThreadPoolExecutor(max_workers=workers) as ex:
            futs = {ex.submit(_build_one, m): idx for idx, m in enumerate(mods)}
            for fut in concurrent.futures.as_completed(futs):
                built_by_idx[futs[fut]] = fut.result()
        built = [built_by_idx[i] for i in range(len(mods))]
    _log(f"[+] built {len(built)} mod package(s) ({time.monotonic() - t0:.1f}s)")
    return built


def install_into_game_exefs(nso_path: str):
    """Eden only lets add-ons *replace* NSOs the title already has; the base game has no subsdk9, so
    load/<title>/FEFW_RuntimePatcher/exefs/subsdk9 is silently ignored. Install it next to main."""
    if not GAME_EXEFS or not os.path.isdir(GAME_EXEFS):
        print(f"    [!] game exefs not found at {GAME_EXEFS}; copy subsdk9 there manually")
        return
    dst = os.path.join(GAME_EXEFS, MODULE_NAME)
    if os.path.isfile(dst) and not is_our_module(dst):
        print(f"    [!] the game exefs already has a {MODULE_NAME} that is not ours; not overwriting it")
        return
    shutil.copy2(nso_path, os.path.join(GAME_EXEFS, MODULE_NAME))
    print(f"[+] installed {MODULE_NAME} into game exefs: {GAME_EXEFS}")


def check_main_ips_overlap(load_dir: str):
    ours = glob.glob(os.path.join(load_dir, FOUNDATION_PKG, "exefs", "*.ips"))
    if not ours:
        return
    mine = nro_bootstrap.ips_ranges(ours[0])
    name = os.path.basename(ours[0])
    for other in glob.glob(os.path.join(load_dir, "*", "exefs", name)):
        if os.path.dirname(os.path.dirname(other)) == os.path.join(load_dir, FOUNDATION_PKG):
            continue
        hits = [(a, b) for a, b in nro_bootstrap.ips_ranges(other) for c, d in mine if a < d and c < b]
        mod = os.path.basename(os.path.dirname(os.path.dirname(other)))
        if hits:
            print(f"    [!] main IPS of '{mod}' overlaps ours at {[hex(a) for a, _ in hits[:5]]}")
        else:
            print(f"    [=] no overlap with main IPS of '{mod}'")


def check_main_npdm_overlap(load_dir: str):
    ours = os.path.join(load_dir, FOUNDATION_PKG, "exefs", "main.npdm")
    if not os.path.isfile(ours):
        return
    for other in sorted(glob.glob(os.path.join(load_dir, "*", "exefs", "main.npdm"))):
        if os.path.normcase(os.path.abspath(other)) == os.path.normcase(os.path.abspath(ours)):
            continue
        mod = os.path.basename(os.path.dirname(os.path.dirname(other)))
        print(f"    [!] '{mod}' also ships exefs/main.npdm — emulators do NOT merge main.npdm; "
              f"disable it or merge KAC SVC bits so dynamic hooks stay active")


LOADER_MARKER = ".fefw_loader"  # in each emulator load/<title>/: which loader mode was deployed last


def note_loader_switch(load_dir: str):
    marker = os.path.join(load_dir, LOADER_MARKER)
    prev = open(marker, encoding="utf-8").read().strip() if os.path.isfile(marker) else None
    if prev and prev != LOADER:
        print(f"    [!] loader switched {prev} -> {LOADER} in {load_dir} "
              f"(another build may have deployed {prev}; deploy from one place only)")
    with open(marker, "w", encoding="utf-8") as f:
        f.write(LOADER + "\n")


def is_our_module(path: str) -> bool:
    """True only for a subsdk9 built by this tool (it exports fefw_nx_module_init)."""
    try:
        return any(d and n == "fefw_nx_module_init"
                   for n, d, _v, _i in nso_tool.dynamic_symbols(nso_tool.load_nso_image(path)))
    except Exception:
        return False


EMULATORS = ("eden", "citron", "yuzu", "suyu", "sudachi")


def emulator_dirs():
    """Emulator user folders to deploy into: $FEFW_EMU_DIR (path list), else every installed emulator's data
    folder (%APPDATA% on Windows, ~/Library/Application Support on macOS, $XDG_DATA_HOME or ~/.local/share)."""
    if os.environ.get("FEFW_EMU_DIR"):
        return [d for d in os.environ["FEFW_EMU_DIR"].split(os.pathsep) if d]
    if os.name == "nt":
        base = os.environ.get("APPDATA", "")
    elif sys.platform == "darwin":
        base = os.path.expanduser("~/Library/Application Support")
    else:
        base = os.environ.get("XDG_DATA_HOME") or os.path.expanduser("~/.local/share")
    dirs = [os.path.join(base, e) for e in EMULATORS if base and os.path.isdir(os.path.join(base, e))]
    if not dirs:
        print("    [!] no emulator user folder found; set FEFW_EMU_DIR to e.g. <path>/eden")
    return dirs


def deploy(packages, jobs: int = None):
    # Only files this tool created are ever replaced or removed; anything else is reported and left alone.
    jobs = max(1, jobs or os.cpu_count() or 4)
    if FOUNDATION_PKG in packages and LOADER == "static":
        install_into_game_exefs(os.path.join(RELEASE_DIR, FOUNDATION_PKG, "exefs", MODULE_NAME))
    elif FOUNDATION_PKG in packages and GAME_EXEFS:
        # Eden started from a loose exefs folder does not layer new exefs files from load/, so the bootstrap
        # module goes next to main (replacing only a static subsdk9 or bootstrap of ours).
        dst = os.path.join(GAME_EXEFS, MODULE_NAME)
        if os.path.isfile(dst) and not (is_our_module(dst) or nro_bootstrap._is_boot_module(dst)):
            _log(f"    [!] the game exefs has a {MODULE_NAME} that is not ours; left untouched")
        elif os.path.isdir(GAME_EXEFS):
            shutil.copy2(os.path.join(RELEASE_DIR, FOUNDATION_PKG, "exefs", MODULE_NAME), dst)
            _log(f"[+] NRO loader: installed the bootstrap {MODULE_NAME} into the game exefs: {GAME_EXEFS}")
    for emu_dir in emulator_dirs():
        load = os.path.join(emu_dir, "load", TITLE_ID)
        os.makedirs(load, exist_ok=True)
        t0 = time.monotonic()
        _log(f"[>] syncing {len(packages)} package(s) to {load}...")

        def _sync_one(name):
            return _sync_tree(os.path.join(RELEASE_DIR, name), os.path.join(load, name))

        workers = max(1, min(jobs, len(packages)))
        if workers > 1:
            with concurrent.futures.ThreadPoolExecutor(max_workers=workers) as ex:
                results = list(ex.map(_sync_one, packages))
        else:
            results = [_sync_one(name) for name in packages]
        updated = sum(u for u, _ in results)
        unchanged = sum(c for _, c in results)
        _log(
            f"[+] deployed {len(packages)} package(s) to {load} "
            f"({updated} updated, {unchanged} unchanged, {time.monotonic() - t0:.1f}s)"
        )
        if FOUNDATION_PKG in packages:
            note_loader_switch(load)
        if LOADER != "static":
            check_main_ips_overlap(load)
            check_main_npdm_overlap(load)


PROBE_PKG = "FEFW_NRO_Probe"


def build_nro_probe():
    """Diagnostic package: a tiny NRO + NRR that subsdk9 loads through nn::ro (see nx/src/nx_nro_probe.cpp)."""
    clang = find_tool("clang")
    lld = find_tool("ld.lld")
    probe_dir = os.path.join(NX_DIR, "probe")
    out_dir = os.path.join(BUILD_DIR, "probe")
    os.makedirs(out_dir, exist_ok=True)
    flags = ["--target=aarch64-none-elf", "-march=armv8-a", "-fPIC", "-O2", "-g0", "-fvisibility=hidden",
             "-ffreestanding", "-fno-exceptions", "-fno-rtti", "-fno-stack-protector",
             "-fno-unwind-tables", "-fno-asynchronous-unwind-tables", "-nostdinc", "-nostdinc++"]
    objs = []
    for src in ("nro_crt0.S", "probe.cpp"):
        obj = os.path.join(out_dir, src + ".o")
        cmd = [clang] + flags + ["-isystem", clang_resource_include(clang), "-c", os.path.join(probe_dir, src), "-o", obj]
        p = subprocess.run(cmd, capture_output=True, text=True)
        if p.returncode != 0:
            raise SystemExit(f"[!] probe compile failed: {p.stderr}")
        objs.append(obj)
    vscript = os.path.join(out_dir, "exports.map")
    with open(vscript, "w", encoding="utf-8") as f:
        f.write("{ global: fefw_probe_hello; local: *; };")
    elf = os.path.join(out_dir, "probe.elf")
    cmd = [lld, "-shared", "--gc-sections", "-T", os.path.join(NX_DIR, "link.ld"), "--version-script", vscript,
           "--hash-style=sysv", "-z", "now", "-z", "max-page-size=0x1000", "-Bsymbolic", "-soname", "fefw_probe",
           "-o", elf] + objs
    p = subprocess.run(cmd, capture_output=True, text=True)
    if p.returncode != 0:
        raise SystemExit(f"[!] probe link failed: {p.stdout}{p.stderr}")
    pkg = os.path.join(RELEASE_DIR, PROBE_PKG)
    if os.path.isdir(pkg):
        shutil.rmtree(pkg)
    dst = os.path.join(pkg, "romfs", "fefw_probe")
    nro = os.path.join(dst, "probe.nro")
    nso_tool.cmd_elf2nro(argparse.Namespace(elf=elf, out=nro))
    nso_tool.cmd_mknrr(argparse.Namespace(out=os.path.join(dst, "probe.nrr"), nro=[nro], program_id=TITLE_ID, format=1))
    print(f"[+] {PROBE_PKG}: romfs/fefw_probe/probe.nro + probe.nrr (diagnostic; remove after testing)")
    return PROBE_PKG


def main():
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("target", nargs="?", default="all", choices=["all", "foundation", "mods", "probe"])
    ap.add_argument("--deploy", "-d", action="store_true", help="copy packages into the emulator load/ directories")
    ap.add_argument("--game-exefs", help="your extracted game exefs directory (default: $FEFW_GAME_EXEFS)")
    ap.add_argument("--loader", choices=["nro", "static"], default="nro",
                    help="nro (default): runtime_patcher.nro via nn::ro + main bootstrap IPS; "
                         "static: subsdk9 in game exefs (fallback)")
    ap.add_argument("--hook-mode", choices=["static", "dynamic"], default="static",
                    help="static (default): legacy IPS mid-hooks (no main.npdm needed, <= 128 hooks); "
                         "dynamic: Route B runtime code patching via patched exefs/main.npdm (PLT-only IPS, on-demand multi-pool)")
    ap.add_argument("--npdm", help="path to vanilla main.npdm for --hook-mode dynamic (default: <game-exefs>/main.npdm)")
    ap.add_argument("--foundation-pkg", help="override foundation package folder name (default: FEFW_RuntimePatcher)")
    ap.add_argument("--mods-dir", action="append", help="mod source folder (repeatable; default ./mods)")
    ap.add_argument("--out-dir", help="root for release/emulator_ready/ (default: this repo)")
    ap.add_argument("--hooks", help="game hooks file used with --game-exefs (default: $FEFW_GAME_HOOKS)")
    ap.add_argument("--profile", help="saved game profile, file or encoded text (default: $FEFW_GAME_PROFILE); "
                                      "replaces --game-exefs/--hooks")
    ap.add_argument("--title-id", help="game title id, 16 hex digits (default: $FEFW_TITLE_ID, else the game "
                                       "profile / hooks file)")
    ap.add_argument("--clean", action="store_true", help="remove build/nx before building")
    ap.add_argument("-j", "--jobs", type=int, default=os.cpu_count() or 4)
    args = ap.parse_args()
    global GAME_EXEFS, LOADER, HOOK_MODE, NPDM_PATH, FOUNDATION_PKG, MODS_DIRS, RELEASE_DIR, TITLE_ID, _ARGS
    _ARGS = args
    if args.mods_dir:
        MODS_DIRS = [os.path.abspath(d) for d in args.mods_dir]
    LOADER = "static" if args.target == "probe" else args.loader  # the NRO probe runs inside static subsdk9
    HOOK_MODE = args.hook_mode
    if LOADER == "static" and HOOK_MODE == "dynamic":
        raise SystemExit("[!] --hook-mode dynamic is only supported with --loader nro")
    if args.npdm:
        NPDM_PATH = os.path.abspath(args.npdm)
    if args.foundation_pkg:
        FOUNDATION_PKG = args.foundation_pkg
    if args.game_exefs:
        GAME_EXEFS = os.path.abspath(args.game_exefs)
    if args.target in ("all", "foundation", "probe") or args.deploy:
        load_profile(args)
    TITLE_ID = resolve_title_id(args)
    RELEASE_DIR = os.path.join(os.path.abspath(args.out_dir) if args.out_dir else OUT_ROOT,
                               "release", "emulator_ready", TITLE_ID)

    if args.clean and os.path.isdir(BUILD_DIR):
        shutil.rmtree(BUILD_DIR)
    os.makedirs(RELEASE_DIR, exist_ok=True)

    packages = []
    if args.target in ("all", "foundation"):
        build_foundation(args.jobs)
        packages.append(FOUNDATION_PKG)
    if args.target in ("all", "mods"):
        packages += build_mods(args.jobs)
    if args.target == "probe":
        build_foundation(args.jobs)
        packages.append(FOUNDATION_PKG)
        packages.append(build_nro_probe())
    save_recorded_profile()
    if args.deploy:
        deploy(packages, args.jobs)
    print(f"\n[✓] FEFW RuntimePatcher {VERSION}: emulator-ready output: {RELEASE_DIR}")


if __name__ == "__main__":
    main()
