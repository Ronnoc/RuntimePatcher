"""FEFW NRO bootstrap builder (`--loader nro`).

Produces
  * exefs/subsdk9: a small, layout-independent NSO holding nx/boot (dispatcher + freestanding C loader).
    Its DT_INIT (fefw_boot_init) locates `main` via svcQueryMemory and writes the dispatch entry points into
    a 16-byte slot in main's .bss tail. Neither main nor subsdk9 assumes a fixed distance between them, so
    extra subsdk3..8 modules cannot break boot.
  * one IPS32 patch per supported game version (named after its build id) for `main` that places tiny local stubs in main's .text tail padding and
    redirects nn::fs / nn::hid PLT entries and mid-function hook sites to those stubs (all branches stay
    inside `main`).
The first OpenFile after the romfs is mounted loads romfs:/fefw/runtime_patcher.nro through nn::ro; from then on
the stubs forward to the NRO's fefw_fs_* hooks (looked up statelessly with nn::ro::LookupSymbol).

The single subsdk9 carries one table row per game version and picks the row whose .text extent and MOD0 offset
match the mapped `main`.
"""
import argparse
import os
import struct
import subprocess

import game_profile
import nso_tool

FS_IMPORTS = [
    "_ZN2nn2fs8OpenFileEPNS0_10FileHandleEPKci",
    "_ZN2nn2fs8ReadFileENS0_10FileHandleElPvm",
    "_ZN2nn2fs8ReadFileEPmNS0_10FileHandleElPvm",
    "_ZN2nn2fs11GetFileSizeEPlNS0_10FileHandleE",
    "_ZN2nn2fs9CloseFileENS0_10FileHandleE",
]
# (main import, NRO export). Order == hook index == stub index == fefw_got_N. OpenFile must stay index 0
# (boot.c loads the NRO from it).
PLT_HOOKS = list(zip(FS_IMPORTS, ["fefw_fs_OpenFile", "fefw_fs_ReadFile", "fefw_fs_ReadFileEx",
                                  "fefw_fs_GetFileSize", "fefw_fs_CloseFile"])) + [
    ("_ZN2nn3hid12GetNpadStateEPNS0_17NpadHandheldStateERKj", "fefw_hid_GetNpadStateHandheld"),
    ("_ZN2nn3hid12GetNpadStateEPNS0_16NpadJoyDualStateERKj", "fefw_hid_GetNpadStateJoyDual"),
    ("_ZN2nn3hid12GetNpadStateEPNS0_16NpadFullKeyStateERKj", "fefw_hid_GetNpadStateFullKey"),
]
PLT_IMPORTS = [imp for imp, _ in PLT_HOOKS]
# Mid-function hooks come from the game profile (tools/game_profile.py): [name, main offset, original
# instruction]. Hook index = len(PLT_HOOKS) + position; mid hook k enters the runtime through export fefw_mid_<k>.
MAX_MID_HOOKS = 144  # = FEFW_MAX_MID_HOOKS (number of fefw_mid_<k> exports in nx/src/nx_game_hooks.cpp)


def mid_hook_exports(mid_hooks):
    return [f"fefw_mid_{k}" for k in range(len(mid_hooks))]


def _pc_relative(insn):
    """True for instructions that cannot be executed from another address unchanged."""
    return ((insn & 0x7C000000) == 0x14000000      # B / BL
            or (insn & 0xFF000000) == 0x54000000   # B.cond / BC.cond
            or (insn & 0x7E000000) == 0x34000000   # CBZ / CBNZ
            or (insn & 0x7E000000) == 0x36000000   # TBZ / TBNZ
            or (insn & 0x1F000000) == 0x10000000   # ADR / ADRP
            or (insn & 0x3B000000) == 0x18000000)  # LDR (literal)
SDK_SYMS = {
    "sdk_open": "_ZN2nn2fs8OpenFileEPNS0_10FileHandleEPKci",
    "ro_init": "_ZN2nn2ro10InitializeEv",
    "ro_register": "_ZN2nn2ro18RegisterModuleInfoEPNS0_16RegistrationInfoEPKv",
    "ro_bufsize": "_ZN2nn2ro13GetBufferSizeEPmPKv",
    "ro_load": "_ZN2nn2ro10LoadModuleEPNS0_6ModuleEPKvPvmi",
    "ro_lookup": "_ZN2nn2ro12LookupSymbolEPmPKc",
}
FORBIDDEN_RELOCS = {257, 258, 259}  # R_AARCH64_ABS64/ABS32/ABS16: would hard-code a link-time address


def _dyn_tags(img):
    mod0 = struct.unpack_from("<I", img, 4)[0]
    dyn = mod0 + struct.unpack_from("<i", img, mod0 + 4)[0]
    tags, i = {}, dyn
    while True:
        t, v = struct.unpack_from("<qQ", img, i)
        i += 16
        if t == 0:
            return tags
        tags.setdefault(t, v)


def analyze_main(main_path, hooks):
    raw = open(main_path, "rb").read()
    img = nso_tool.load_nso_image(main_path)
    text_size = struct.unpack_from("<I", raw, 0x18)[0]
    ro_va = struct.unpack_from("<I", raw, 0x24)[0]
    build_id = raw[0x40:0x60].hex().upper()
    tags = _dyn_tags(img)
    symtab, strtab = tags[6], tags[5]

    def sym(idx):
        st_name, = struct.unpack_from("<I", img, symtab + 24 * idx)
        end = img.index(b"\0", strtab + st_name)
        return img[strtab + st_name:end].decode("latin1")

    got = {}
    for base, size in ((tags[0x17], tags[2]), (tags.get(7, 0), tags.get(8, 0))):
        for k in range(size // 24):
            off, info, _add = struct.unpack_from("<QQq", img, base + 24 * k)
            if info >> 32:
                name = sym(info >> 32)
                if name in PLT_IMPORTS:
                    got[name] = off
    missing = [n for n in PLT_IMPORTS if n not in got]
    if missing:
        raise SystemExit(f"[!] main does not import: {missing}")

    # PLT stub = adrp x16, GOT@page ; ldr x17, [x16, GOT@lo] ; add x16, x16, GOT@lo ; br x17
    plt = {}
    want = {v: k for k, v in got.items()}
    for a in range(0, text_size - 8, 4):
        i1 = struct.unpack_from("<I", img, a)[0]
        if (i1 & 0x9F00001F) != 0x90000010:
            continue
        i2 = struct.unpack_from("<I", img, a + 4)[0]
        if (i2 & 0xFFC003FF) != 0xF9400211:
            continue
        imm = (((i1 >> 5) & 0x7FFFF) << 2 | ((i1 >> 29) & 3)) << 12
        if imm & (1 << 32):
            imm -= 1 << 33
        target = (a & ~0xFFF) + imm + ((i2 >> 10) & 0xFFF) * 8
        if target in want:
            plt[want[target]] = a
            if len(plt) == len(PLT_IMPORTS):
                break
    if len(plt) != len(PLT_IMPORTS):
        raise SystemExit(f"[!] PLT stubs not found for: {[n for n in PLT_IMPORTS if n not in plt]}")

    for name, va, insn in hooks["mid_hooks"]:
        cur = struct.unpack_from("<I", img, va)[0]
        if cur != insn:
            raise SystemExit(f"[!] mid hook {name}: main+0x{va:x} is {cur:08x}, expected {insn:08x} (other game build?)")
        if _pc_relative(insn):
            raise SystemExit(f"[!] mid hook {name}: displaced instruction {insn:08x} is PC-relative")

    malloc = next((v for n, d, v, _i in nso_tool.dynamic_symbols(img) if d and n == "malloc"), None)
    if malloc is None:
        raise SystemExit("[!] main does not export malloc")
    data_va, data_size, bss_size = struct.unpack_from("<III", raw, 0x34)
    mod0 = struct.unpack_from("<I", img, 4)[0]
    if img[mod0:mod0 + 4] != b"MOD0":
        raise SystemExit(f"[!] main: invalid MOD0 header at 0x{mod0:x}")
    bss_end = mod0 + struct.unpack_from("<i", img, mod0 + 12)[0]
    text_pages = (text_size + 0xFFF) & ~0xFFF
    rw_end = (data_va + data_size + bss_size + 0xFFF) & ~0xFFF
    slot_va = (bss_end + 0xF) & ~0xF
    if slot_va + 16 > rw_end:
        raise SystemExit(f"[!] main: no 16-byte .bss tail slot (bss_end=0x{bss_end:x}, rw_end=0x{rw_end:x})")
    main = {
        "build_id": build_id,
        "text_size": text_size,
        "text_pages": text_pages,
        "ro_va": ro_va,
        "mod0": mod0,
        "slot_va": slot_va,
        "got": got,
        "plt": plt,
        "malloc": malloc,
    }
    game_profile.reliance_patches(dict(hooks, main=main), img)
    return main


def _nso_extent(path):
    """Bytes the loader maps for an NSO: data end + bss, page aligned."""
    with open(path, "rb") as f:
        hdr = f.read(0x40)
    data_va, data_size = struct.unpack_from("<II", hdr, 0x34)
    bss, = struct.unpack_from("<I", hdr, 0x3C)
    return (data_va + data_size + bss + 0xFFF) & ~0xFFF


def subsdk9_offset(exefs):
    """Distance main -> subsdk9: the loader (Atmosphere ldr, yuzu/Eden) maps main, subsdk0..8 back to back."""
    if os.path.isfile(os.path.join(exefs, "subsdk9")) and not _is_boot_module(os.path.join(exefs, "subsdk9")):
        raise SystemExit("[!] the game exefs already has a subsdk9; the bootstrap needs that slot")
    off = 0
    for mod in ["main"] + [f"subsdk{i}" for i in range(9)]:
        p = os.path.join(exefs, mod)
        if os.path.isfile(p):
            off += _nso_extent(p)
    return off


def _is_boot_module(path):
    try:
        return any(n == BOOT_MARKER for n, _d, _v, _i in nso_tool.dynamic_symbols(nso_tool.load_nso_image(path)))
    except Exception:
        return False


BOOT_MARKER = "fefw_boot_module"  # exported by our subsdk9


def _elf_rel_types(obj_path):
    elf = open(obj_path, "rb").read()
    shoff, = struct.unpack_from("<Q", elf, 0x28)
    shentsize, shnum, _ = struct.unpack_from("<HHH", elf, 0x3A)
    types = set()
    for i in range(shnum):
        sh = struct.unpack_from("<IIQQQQIIQQ", elf, shoff + i * shentsize)
        if sh[1] == 4:  # SHT_RELA
            for k in range(sh[5] // 24):
                _o, info, _a = struct.unpack_from("<QQq", elf, sh[4] + k * 24)
                types.add(info & 0xFFFFFFFF)
    return types


def _enc_b(src, dst, link=False):
    delta = dst - src
    if not -0x8000000 <= delta < 0x8000000 or (delta & 3):
        raise SystemExit(f"[!] branch 0x{src:x} -> 0x{dst:x} out of range")
    return (0x94000000 if link else 0x14000000) | ((delta >> 2) & 0x3FFFFFF)


def _enc_adrp(pc, target, rd):
    imm = (target >> 12) - (pc >> 12)
    if not -(1 << 20) <= imm < (1 << 20):
        raise SystemExit(f"[!] adrp 0x{pc:x} -> 0x{target:x} out of range")
    return 0x90000000 | ((imm & 3) << 29) | (((imm >> 2) & 0x7FFFF) << 5) | rd


def _enc_adr(pc, target, rd):
    imm = target - pc
    if not -(1 << 20) <= imm < (1 << 20):
        raise SystemExit(f"[!] adr 0x{pc:x} -> 0x{target:x} out of range")
    return 0x10000000 | ((imm & 3) << 29) | (((imm >> 2) & 0x7FFFF) << 5) | rd


def _enc_cbz(rt, pc, target):
    delta = target - pc
    if not -(1 << 20) <= delta < (1 << 20) or (delta & 3):
        raise SystemExit(f"[!] cbz 0x{pc:x} -> 0x{target:x} out of range")
    return 0xB4000000 | (((delta >> 2) & 0x7FFFF) << 5) | rt


def _enc_ldr_u64(rn, rt, imm):
    if (imm & 7) or not 0 <= imm < 32768:
        raise SystemExit(f"[!] ldr_u64 invalid offset 0x{imm:x}")
    return 0xF9400000 | (((imm >> 3) & 0xFFF) << 10) | (rn << 5) | rt


def _enc_str_u64(rn, rt, imm):
    if (imm & 7) or not 0 <= imm < 32768:
        raise SystemExit(f"[!] str_u64 invalid offset 0x{imm:x}")
    return 0xF9000000 | (((imm >> 3) & 0xFFF) << 10) | (rn << 5) | rt


def _enc_add_imm(rn, rd, imm12):
    if not 0 <= imm12 < 4096:
        raise SystemExit(f"[!] add_imm invalid offset 0x{imm12:x}")
    return 0x91000000 | ((imm12 & 0xFFF) << 10) | (rn << 5) | rd


def _enc_movz_x(rd, imm16):
    return 0xD2800000 | ((imm16 & 0xFFFF) << 5) | rd


def _enc_br(rn):
    return 0xD61F0000 | (rn << 5)


def plan_main(profile, hook_mode="hybrid"):
    """Patch of one game version's `main`: (IPS records, boot_config.h table row)."""
    m = profile["main"]
    bid = m["build_id"][:16]
    mid_hooks = profile["mid_hooks"] if hook_mode in ("static", "hybrid") else []
    if mid_hooks and len(mid_hooks) > MAX_MID_HOOKS:
        raise SystemExit(f"[!] too many static mid hooks ({len(mid_hooks)} > {MAX_MID_HOOKS}); "
                         f"keep only runtime hooks in the profile or use --hook-mode dynamic")
    for key in ("mod0", "text_pages", "slot_va"):
        if key not in m:
            raise SystemExit(f"[!] game profile missing main.{key}; rebuild it from the game exefs (--game-exefs + --hooks)")

    cave_va = (m["text_size"] + 3) & ~3
    cave_end = m["text_pages"]
    slot_va = m["slot_va"]
    cave = []

    def emit(word):
        va = cave_va + len(cave) * 4
        cave.append(word)
        return va

    # 1. Local PLT stubs + original PLT copies in main's .text tail (zero cross-module branches).
    plt_stub_vas = []
    orig_plt_vas = []
    for i, name in enumerate(PLT_IMPORTS):
        stub_va = cave_va + len(cave) * 4
        orig_va = stub_va + 6 * 4
        got_va = m["got"][name]
        plt_stub_vas.append(stub_va)
        orig_plt_vas.append(orig_va)
        emit(_enc_adrp(stub_va + 0x00, slot_va, 16))
        emit(_enc_ldr_u64(16, 16, slot_va & 0xFFF))
        emit(_enc_cbz(16, stub_va + 0x08, orig_va))
        emit(_enc_movz_x(9, i))
        emit(_enc_adr(stub_va + 0x10, orig_va, 10))
        emit(_enc_br(16))
        # Exact copy of main's original PLT entry (handles lazy binding + subsdk9-absent fallback).
        emit(_enc_adrp(orig_va + 0x00, got_va, 16))
        emit(_enc_ldr_u64(16, 17, got_va & 0xFFF))
        emit(_enc_add_imm(16, 16, got_va & 0xFFF))
        emit(_enc_br(17))

    mid_stub_vas = []
    if mid_hooks:
        # 2. Shared mid-hook trampoline: computes hook index k from return address x30 (stubs are fixed 20B stride),
        #    forwards to subsdk9::fefw_boot_mid_common via slot[1], propagates any ctx[30] modification, or no-ops if 0.
        mid_tramp_va = cave_va + len(cave) * 4
        mid_tramp_insns = 22
        stubs_base = mid_tramp_va + mid_tramp_insns * 4
        fallback_va = mid_tramp_va + 20 * 4
        emit(0xA9B007E0)                                       # +0x00: stp  x0, x1, [sp, #-0x100]!
        emit(_enc_ldr_u64(31, 1, 0x100))                       # +0x04: ldr  x1, [sp, #0x100]      ; orig x30 saved by stub
        emit(_enc_str_u64(31, 1, 0xF0))                        # +0x08: str  x1, [sp, #0xf0]       ; ctx[30] = orig x30
        emit(_enc_adr(mid_tramp_va + 0x0C, stubs_base + 8, 0)) # +0x0C: adr  x0, stubs_base + 8    ; &stub[0] + 8
        emit(0xCB0003C0)                                       # +0x10: sub  x0, x30, x0           ; k * 20
        emit(_enc_movz_x(1, 20))                               # +0x14: mov  x1, #20
        emit(0x9AC10800)                                       # +0x18: udiv x0, x0, x1            ; k
        emit(_enc_add_imm(0, 0, len(PLT_HOOKS)))               # +0x1C: add  x0, x0, #PLT_COUNT    ; hook index
        emit(_enc_adrp(mid_tramp_va + 0x20, slot_va, 1))       # +0x20: adrp x1, slot_va
        emit(_enc_ldr_u64(1, 1, (slot_va + 8) & 0xFFF))        # +0x24: ldr  x1, [x1, #(slot_va+8)&0xfff]
        emit(_enc_cbz(1, mid_tramp_va + 0x28, fallback_va))    # +0x28: cbz  x1, fallback_va
        emit(_enc_str_u64(31, 30, 0x108))                      # +0x2C: str  x30, [sp, #0x108]     ; save stub return addr
        emit(0xD63F0020)                                       # +0x30: blr  x1                    ; fefw_boot_mid_common
        emit(_enc_ldr_u64(31, 30, 0xF0))                       # +0x34: ldr  x30, [sp, #0xf0]      ; final ctx[30]
        emit(_enc_str_u64(31, 30, 0x100))                      # +0x38: str  x30, [sp, #0x100]     ; for stub's post-ldr
        emit(_enc_ldr_u64(31, 30, 0x108))                      # +0x3C: ldr  x30, [sp, #0x108]     ; reload stub return addr
        emit(0x910403FF)                                       # +0x40: add  sp, sp, #0x100        ; release ctx frame
        emit(0xD65F03C0)                                       # +0x44: ret                        ; -> stub + 8
        emit(0xD503201F)                                       # +0x48: nop                        ; align pad
        emit(0xD503201F)                                       # +0x4C: nop                        ; align pad
        assert cave_va + len(cave) * 4 == fallback_va
        emit(0xA8D007E0)                                       # +0x50: ldp  x0, x1, [sp], #0x100  ; subsdk9-absent fallback
        emit(0xD65F03C0)                                       # +0x54: ret                        ; -> stub + 8
        assert cave_va + len(cave) * 4 == stubs_base

        # 3. Compact 20-byte per-site mid-hook stubs (5 insns each): save x30, call shared trampoline, restore x30,
        #    run displaced insn with original sp & x0..x30, resume at va+4.
        for k, (_name, va, insn) in enumerate(mid_hooks):
            stub_va = cave_va + len(cave) * 4
            assert stub_va == stubs_base + k * 20
            mid_stub_vas.append(stub_va)
            emit(0xF81F0FFE)                                   # +0x00: str  x30, [sp, #-0x10]!
            emit(_enc_b(stub_va + 0x04, mid_tramp_va, link=True))  # +0x04: bl mid_tramp_va
            emit(0xF84107FE)                                   # +0x08: ldr  x30, [sp], #0x10
            emit(insn)                                         # +0x0C: <displaced insn>
            emit(_enc_b(stub_va + 0x10, va + 4))               # +0x10: b    va + 4

    cave_bytes = struct.pack(f"<{len(cave)}I", *cave)
    if cave_va + len(cave_bytes) > cave_end:
        fit = (cave_end - cave_va - (len(cave_bytes) - 20 * len(mid_hooks))) // 20
        raise SystemExit(
            f"[!] main {bid}: .text tail cave overflow: need 0x{len(cave_bytes):x} bytes at 0x{cave_va:x}, "
            f"available 0x{cave_end - cave_va:x} bytes ({len(mid_hooks)} mid hooks, at most {max(fit, 0)} fit). Keep only the "
            f"runtime's own menu hooks in this version's hooks file"
        )

    records = []
    for i, name in enumerate(PLT_IMPORTS):
        records.append((m["plt"][name], struct.pack("<I", _enc_b(m["plt"][name], plt_stub_vas[i]))))
    for k, (_name, va, _insn) in enumerate(mid_hooks):
        records.append((va, struct.pack("<I", _enc_b(va, mid_stub_vas[k]))))
    records.append((cave_va, cave_bytes))
    records.extend(reliance_records(profile))

    row = {
        "text_pages": m["text_pages"], "mod0": m["mod0"], "slot": slot_va, "got_open": m["got"][PLT_IMPORTS[0]],
        "malloc_va": m["malloc"], "orig_open": orig_plt_vas[0], "orig_read": orig_plt_vas[1],
        "orig_size": orig_plt_vas[3], "orig_close": orig_plt_vas[4], "sdk_mod0": profile["sdk"]["mod0"],
    }
    row.update((field, profile["sdk"]["syms"][name]) for field, name in SDK_SYMS.items())
    print(f"[+] NRO bootstrap ({hook_mode}) main {bid}: cave 0x{len(cave_bytes):x}/0x{cave_end - cave_va:x} bytes, "
          f"{len(PLT_IMPORTS)} PLT redirects, {len(mid_hooks)} static mid hooks")
    return records, row


def build(nx_dir, out_dir, profiles, clang, lld, mount="Contents", hook_mode="hybrid"):
    """Returns ([(build id, ips bytes, records), ...] per game version, path of the shared subsdk9)."""
    if hook_mode not in ("hybrid", "static", "dynamic"):
        raise SystemExit(f"[!] invalid hook_mode: {hook_mode}")
    boot_dir = os.path.join(nx_dir, "boot")
    os.makedirs(out_dir, exist_ok=True)
    patches, rows = [], []
    for profile in profiles:
        records, row = plan_main(profile, hook_mode)
        patches.append((profile["main"]["build_id"].upper(), ips32(records), records))
        rows.append(row)

    with open(os.path.join(out_dir, "boot_config.h"), "w", encoding="utf-8") as f:
        f.write("// Generated by tools/nro_bootstrap.py. Do not edit.\n#pragma once\n")
        f.write("// One row per game version (struct GameMain in nx/boot/boot.c).\n#define FEFW_BOOT_GAMES \\\n")
        f.write("".join("    {" + ", ".join(f".{k} = 0x{v:x}ul" for k, v in row.items()) + "}, \\\n" for row in rows))
        f.write("\n")
        f.write(f'#define FEFW_MOUNT "{mount}"\n')
        f.write(f'#define FEFW_NRO_PATH "{mount}:/fefw/runtime_patcher.nro"\n')
        f.write(f'#define FEFW_NRR_PATH "{mount}:/fefw/runtime_patcher.nrr"\n')
        # Keep subsdk9 unified across static and dynamic installs: always reserve MAX_MID_HOOKS (128)
        # cache slots in subsdk9 (~1 KiB .bss, unused in dynamic mode) so one game-exefs subsdk9 serves both.
        f.write(f"#define FEFW_PLT_HOOK_COUNT {len(PLT_HOOKS)}ul\n#define FEFW_MID_HOOK_COUNT {MAX_MID_HOOKS}ul\n")
        f.write("#define FEFW_HOOK_NAME_CASES \\\n")
        f.write("".join(f'    case {i}: return "{exp}"; \\\n' for i, (_, exp) in enumerate(PLT_HOOKS)) + "\n")

    flags = ["--target=aarch64-none-elf", "-march=armv8-a", "-Os", "-g0", "-ffreestanding", "-fno-builtin",
             "-fno-pic", "-mcmodel=small", "-mgeneral-regs-only", "-fno-stack-protector", "-fno-unwind-tables",
             "-fno-asynchronous-unwind-tables", "-fno-jump-tables", "-nostdinc", "-I", out_dir]
    objs = []
    for src in (os.path.join(nx_dir, "crt0.S"), os.path.join(boot_dir, "boot_stubs.S"), os.path.join(boot_dir, "boot.c")):
        obj = os.path.join(out_dir, os.path.basename(src) + ".o")
        p = subprocess.run([clang] + flags + ["-c", src, "-o", obj], capture_output=True, text=True)
        if p.returncode != 0:
            raise SystemExit(f"[!] bootstrap compile failed ({src}):\n{p.stderr}")
        bad = _elf_rel_types(obj) & FORBIDDEN_RELOCS
        if bad:
            raise SystemExit(f"[!] {src}: absolute relocations {sorted(bad)} are not allowed in the bootstrap")
        objs.append(obj)

    vscript = os.path.join(out_dir, "boot_exports.map")
    with open(vscript, "w", encoding="utf-8") as f:
        f.write("{\n  global:\n    " + BOOT_MARKER + ";\n  local: *;\n};\n")
    elf = os.path.join(out_dir, "subsdk9.elf")
    p = subprocess.run([lld, "-shared", "-T", os.path.join(nx_dir, "link.ld"), "--version-script", vscript,
                        "--init=fefw_boot_init", "--hash-style=sysv", "-z", "now", "-z", "noexecstack",
                        "-z", "max-page-size=0x1000", "-Bsymbolic", "-soname", "subsdk9", "-o", elf] + objs,
                       capture_output=True, text=True)
    if p.returncode != 0:
        raise SystemExit(f"[!] bootstrap link failed:\n{p.stdout}{p.stderr}")
    nso_path = os.path.join(out_dir, "subsdk9")
    nso_tool.cmd_elf2nso(argparse.Namespace(elf=elf, out=nso_path))

    print(f"[+] NRO bootstrap: one layout-independent subsdk9 for {len(patches)} game version(s)")
    return patches, nso_path


def reliance_records(profile):
    return [(va, struct.pack("<I", word)) for va, word in game_profile.reliance_patches(profile)]


def ips32(records):
    ips = bytearray(b"IPS32")
    for va, data in records:
        for k in range(0, len(data), 0xFFFF):
            chunk = data[k:k + 0xFFFF]
            ips += struct.pack(">IH", va + 0x100 + k, len(chunk)) + chunk
    ips += b"EEOF"
    return bytes(ips)


def ips_ranges(path):
    d = open(path, "rb").read()
    if d[:5] != b"IPS32":
        return []
    i, out = 5, []
    while d[i:i + 4] != b"EEOF":
        off = int.from_bytes(d[i:i + 4], "big") - 0x100
        size = int.from_bytes(d[i + 4:i + 6], "big")
        out.append((off, off + size))
        i += 6 + size
    return out
