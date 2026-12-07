#!/usr/bin/env python3
"""Generic Nintendo Switch (Switch 1 & Switch 2) NPDM Kernel Access Control (KAC) SVC patcher.

Adds the privileged memory-management SVC bits required for runtime dynamic code patching
(Route B) to both the ACID and ACI0 KAC tables of an application's `main.npdm`:
  - Group 3 (0x48..0x5F): 0x4B (svcCreateCodeMemory), 0x4C (svcControlCodeMemory)
  - Group 4 (0x60..0x77): 0x73 (svcSetProcessMemoryPermission), 0x74 (svcMapProcessMemory),
                          0x75 (svcUnmapProcessMemory), 0x77 (svcMapProcessCodeMemory)
  - Group 5 (0x78..0x8F): 0x78 (svcUnmapProcessCodeMemory)

Supports both Switch 1 (RSA-2048, ACID header at acid_off + 0x200) and Switch 2 (RSA-3072,
ACID header at acid_off + 0x300) NPDMs, rebuilds (FAC, SAC, KAC) sub-sections cleanly with
16-byte alignment, is idempotent, and refuses to overwrite the source file in place.
"""
import argparse
import os
import struct
import sys

DYNPATCH_REQUIRED_SVCS = (
    0x4B,  # svcCreateCodeMemory
    0x4C,  # svcControlCodeMemory
    0x73,  # svcSetProcessMemoryPermission
    0x74,  # svcMapProcessMemory
    0x75,  # svcUnmapProcessMemory
    0x77,  # svcMapProcessCodeMemory
    0x78,  # svcUnmapProcessCodeMemory
)


def _align16(n: int) -> int:
    return (n + 0xF) & ~0xF


def _is_svc_access_desc(word: int) -> bool:
    return (word & 0x1F) == 0x0F


def _svc_desc_group(word: int) -> int:
    return (word >> 29) & 0x7


def _svc_desc_mask(word: int) -> int:
    return (word >> 5) & 0xFFFFFF


def _make_svc_desc(group: int, mask: int) -> int:
    if not (0 <= group <= 7) or not (0 <= mask <= 0xFFFFFF):
        raise ValueError(f"invalid SvcAccess group={group} mask=0x{mask:x}")
    return ((group & 7) << 29) | ((mask & 0xFFFFFF) << 5) | 0x0F


def parse_kac_svcs(kac_bytes: bytes) -> set[int]:
    """Return the set of permitted SVC numbers in a KAC byte buffer.

    Raises ValueError on misaligned size or duplicate SvcAccess group words.
    """
    if len(kac_bytes) % 4 != 0:
        raise ValueError(f"KAC size 0x{len(kac_bytes):x} is not 4-byte aligned")
    seen_groups: set[int] = set()
    svcs: set[int] = set()
    for off in range(0, len(kac_bytes), 4):
        w, = struct.unpack_from("<I", kac_bytes, off)
        if _is_svc_access_desc(w):
            g = _svc_desc_group(w)
            if g in seen_groups:
                raise ValueError(f"duplicate SvcAccess descriptor for group {g}")
            seen_groups.add(g)
            mask = _svc_desc_mask(w)
            for bit in range(24):
                if mask & (1 << bit):
                    svcs.add(g * 24 + bit)
    return svcs


def patch_kac_bytes(kac_bytes: bytes, required_svcs=DYNPATCH_REQUIRED_SVCS) -> bytes:
    """Enable `required_svcs` in a KAC descriptor list without duplicating group words."""
    # Validate existing KAC first (also catches misalignment / duplicate groups).
    parse_kac_svcs(kac_bytes)
    words = [struct.unpack_from("<I", kac_bytes, off)[0] for off in range(0, len(kac_bytes), 4)]

    need_by_group: dict[int, int] = {}
    for svc in required_svcs:
        if not (0 <= svc < 192):
            raise ValueError(f"SVC number out of KAC range: 0x{svc:x}")
        g, bit = divmod(svc, 24)
        need_by_group[g] = need_by_group.get(g, 0) | (1 << bit)

    existing_groups: dict[int, int] = {}
    for idx, w in enumerate(words):
        if _is_svc_access_desc(w):
            existing_groups[_svc_desc_group(w)] = idx

    for g in sorted(need_by_group):
        add_mask = need_by_group[g]
        if g in existing_groups:
            i = existing_groups[g]
            cur_mask = _svc_desc_mask(words[i])
            words[i] = _make_svc_desc(g, cur_mask | add_mask)
        else:
            words.append(_make_svc_desc(g, add_mask))

    return struct.pack(f"<{len(words)}I", *words)


def _check_slice(buf_len: int, off: int, sz: int, label: str) -> None:
    if off < 0 or sz < 0 or off + sz > buf_len:
        raise ValueError(f"{label} range [0x{off:x}, 0x{off + sz:x}) out of bounds (len=0x{buf_len:x})")


def _rebuild_container(container: bytes, hdr_magic_off: int, required_svcs) -> bytes:
    """Rebuild an ACID or ACI0 container with patched KAC and 16-byte aligned (FAC, SAC, KAC)."""
    hdr_end = hdr_magic_off + 0x40
    if hdr_end > len(container):
        raise ValueError("NPDM container truncated before sub-section table")
    fs_off, fs_sz, sac_off, sac_sz, kac_off, kac_sz = struct.unpack_from("<IIIIII", container, hdr_magic_off + 0x20)
    _check_slice(len(container), fs_off, fs_sz, "FAC")
    _check_slice(len(container), sac_off, sac_sz, "SAC")
    _check_slice(len(container), kac_off, kac_sz, "KAC")

    sections = [
        ("fac", fs_off, container[fs_off:fs_off + fs_sz]),
        ("sac", sac_off, container[sac_off:sac_off + sac_sz]),
        ("kac", kac_off, patch_kac_bytes(container[kac_off:kac_off + kac_sz], required_svcs)),
    ]
    # Check that existing non-empty sections do not overlap each other or the fixed header.
    non_empty = sorted((off, off + len(raw), name) for name, off, raw in [
        ("fac", fs_off, container[fs_off:fs_off + fs_sz]),
        ("sac", sac_off, container[sac_off:sac_off + sac_sz]),
        ("kac", kac_off, container[kac_off:kac_off + kac_sz]),
    ] if len(raw) > 0)
    prev_end = hdr_end
    for start, end, name in non_empty:
        if start < prev_end:
            raise ValueError(f"NPDM sub-section {name} overlaps preceding data (0x{start:x} < 0x{prev_end:x})")
        prev_end = end

    # Preserve original relative ordering of (FAC, SAC, KAC), placing each at a 16-byte aligned offset.
    # If every sub-section size is unchanged AND KAC bytes are unchanged, preserve container byte-for-byte
    # for strict idempotency.
    orig_kac = container[kac_off:kac_off + kac_sz]
    new_kac = sections[2][2]
    if new_kac == orig_kac:
        return container

    out = bytearray(container[:hdr_end])
    # Order sections by original offset (stable tie-break: fac, sac, kac).
    ordered = sorted(sections, key=lambda item: item[1])
    new_locs: dict[str, tuple[int, int]] = {}
    for name, orig_off, data in ordered:
        if not data:
            new_locs[name] = (len(out), 0)
            continue
        pad = _align16(len(out)) - len(out)
        if pad:
            out.extend(b"\x00" * pad)
        off = len(out)
        out.extend(data)
        new_locs[name] = (off, len(data))

    nf_off, nf_sz = new_locs["fac"]
    ns_off, ns_sz = new_locs["sac"]
    nk_off, nk_sz = new_locs["kac"]
    struct.pack_into("<IIIIII", out, hdr_magic_off + 0x20, nf_off, nf_sz, ns_off, ns_sz, nk_off, nk_sz)
    return bytes(out)


def _locate_acid_magic(acid: bytes) -> tuple[int, int]:
    """Return `(acid_magic_off, sig_len)` for Switch 1 (0x200 / 0x100) or Switch 2 (0x300 / 0x180)."""
    for magic_off, sig_len in ((0x200, 0x100), (0x300, 0x180)):
        if magic_off + 0x40 <= len(acid) and acid[magic_off:magic_off + 4] == b"ACID":
            return magic_off, sig_len
    raise ValueError("ACID magic not found at expected Switch 1 (0x200) or Switch 2 (0x300) offset")


def inspect_npdm_svcs(data: bytes) -> tuple[set[int], set[int]]:
    """Return `(aci0_svcs, acid_svcs)` from a raw NPDM image."""
    if len(data) < 0x80 or data[:4] != b"META":
        raise ValueError("not a valid NPDM (missing META header)")
    aci_off, aci_sz, acid_off, acid_sz = struct.unpack_from("<IIII", data, 0x70)
    _check_slice(len(data), aci_off, aci_sz, "ACI0")
    _check_slice(len(data), acid_off, acid_sz, "ACID")

    aci = data[aci_off:aci_off + aci_sz]
    acid = data[acid_off:acid_off + acid_sz]
    if len(aci) < 0x40 or aci[:4] != b"ACI0":
        raise ValueError("invalid ACI0 magic")
    acid_magic_off, _sig_len = _locate_acid_magic(acid)

    aci_fac_off, aci_fac_sz, aci_sac_off, aci_sac_sz, aci_kac_off, aci_kac_sz = struct.unpack_from("<IIIIII", aci, 0x20)
    acid_fac_off, acid_fac_sz, acid_sac_off, acid_sac_sz, acid_kac_off, acid_kac_sz = struct.unpack_from(
        "<IIIIII", acid, acid_magic_off + 0x20
    )
    _check_slice(len(aci), aci_fac_off, aci_fac_sz, "ACI0.FAC")
    _check_slice(len(aci), aci_sac_off, aci_sac_sz, "ACI0.SAC")
    _check_slice(len(aci), aci_kac_off, aci_kac_sz, "ACI0.KAC")
    _check_slice(len(acid), acid_fac_off, acid_fac_sz, "ACID.FAC")
    _check_slice(len(acid), acid_sac_off, acid_sac_sz, "ACID.SAC")
    _check_slice(len(acid), acid_kac_off, acid_kac_sz, "ACID.KAC")

    return (
        parse_kac_svcs(aci[aci_kac_off:aci_kac_off + aci_kac_sz]),
        parse_kac_svcs(acid[acid_kac_off:acid_kac_off + acid_kac_sz]),
    )


def patch_npdm_bytes(data: bytes, required_svcs=DYNPATCH_REQUIRED_SVCS) -> bytes:
    """Return a patched copy of `data` with `required_svcs` enabled in both ACID and ACI0."""
    if len(data) < 0x80 or data[:4] != b"META":
        raise ValueError("not a valid NPDM (missing META header)")
    aci_off, aci_sz, acid_off, acid_sz = struct.unpack_from("<IIII", data, 0x70)
    _check_slice(len(data), aci_off, aci_sz, "ACI0")
    _check_slice(len(data), acid_off, acid_sz, "ACID")
    if aci_off < 0x80 or acid_off < 0x80:
        raise ValueError("ACI0/ACID overlaps META header")
    if (aci_off < acid_off + acid_sz) and (acid_off < aci_off + aci_sz):
        raise ValueError("ACI0 and ACID overlap")

    aci = data[aci_off:aci_off + aci_sz]
    acid = data[acid_off:acid_off + acid_sz]
    if len(aci) < 0x40 or aci[:4] != b"ACI0":
        raise ValueError("invalid ACI0 magic")
    acid_magic_off, sig_len = _locate_acid_magic(acid)

    new_aci = _rebuild_container(aci, 0, required_svcs)
    new_acid_raw = _rebuild_container(acid, acid_magic_off, required_svcs)
    if new_aci == aci and new_acid_raw == acid:
        # Already satisfies all required SVCs: return byte-identical copy.
        out_bytes = bytes(data)
    else:
        new_acid = bytearray(new_acid_raw)
        # ACID.size covers bytes after the RSA signature (pubkey + ACID body).
        struct.pack_into("<I", new_acid, acid_magic_off + 4, len(new_acid) - sig_len)

        meta = bytearray(data[:0x80])
        containers = sorted(
            [("aci", aci_off, new_aci), ("acid", acid_off, bytes(new_acid))],
            key=lambda item: item[1],
        )
        out = bytearray(meta)
        locs: dict[str, tuple[int, int]] = {}
        for name, _orig_off, blob in containers:
            pad = _align16(len(out)) - len(out)
            if pad:
                out.extend(b"\x00" * pad)
            off = len(out)
            out.extend(blob)
            locs[name] = (off, len(blob))

        n_aci_off, n_aci_sz = locs["aci"]
        n_acid_off, n_acid_sz = locs["acid"]
        struct.pack_into("<IIII", out, 0x70, n_aci_off, n_aci_sz, n_acid_off, n_acid_sz)
        out_bytes = bytes(out)

    # Post-patch invariant verification.
    aci_svcs, acid_svcs = inspect_npdm_svcs(out_bytes)
    want = set(required_svcs)
    if not want.issubset(aci_svcs) or not want.issubset(acid_svcs):
        raise RuntimeError("post-patch NPDM verification failed: missing required SVCs")
    return out_bytes


def patch_npdm_file(src_path: str, dst_path: str, required_svcs=DYNPATCH_REQUIRED_SVCS) -> bytes:
    """Read `src_path` (read-only), patch KAC SVCs, and write to `dst_path` (refuses in-place overwrite)."""
    src_abs = os.path.abspath(src_path)
    dst_abs = os.path.abspath(dst_path)
    if os.path.normcase(src_abs) == os.path.normcase(dst_abs):
        raise ValueError(f"refusing to overwrite source NPDM in place: {src_abs}")
    if os.path.exists(dst_abs) and os.path.samefile(src_abs, dst_abs):
        raise ValueError(f"refusing to overwrite source NPDM in place: {src_abs}")
    with open(src_abs, "rb") as f:
        raw = f.read()
    patched = patch_npdm_bytes(raw, required_svcs=required_svcs)
    os.makedirs(os.path.dirname(dst_abs) or ".", exist_ok=True)
    with open(dst_abs, "wb") as f:
        f.write(patched)
    return patched


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("src", help="input vanilla main.npdm (read-only)")
    ap.add_argument("dst", help="output patched main.npdm (must differ from src)")
    args = ap.parse_args()
    patched = patch_npdm_file(args.src, args.dst)
    aci_svcs, acid_svcs = inspect_npdm_svcs(patched)
    print(f"[+] patched NPDM: {args.dst} ({len(patched)} bytes; ACI0={len(aci_svcs)} SVCs, ACID={len(acid_svcs)} SVCs)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
