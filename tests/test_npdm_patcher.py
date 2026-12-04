#!/usr/bin/env python3
"""Self-contained unit tests for tools/npdm_patcher.py (Switch 1 & Switch 2 NPDM layouts).

No game files required. Optionally validates an external NPDM file when the generic environment
variable `FEFW_TEST_NPDM` is set (read-only; patched strictly in memory).
"""
import os
import struct
import sys
import tempfile

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "tools"))
import npdm_patcher as np  # noqa: E402


def _align16(n: int) -> int:
    return (n + 0xF) & ~0xF


def _build_synthetic_npdm(acid_magic_off: int, kac_words: list[int], *, kac_before_sac: bool = False) -> bytes:
    """Build a valid synthetic Switch 1 (0x200) or Switch 2 (0x300) NPDM."""
    assert acid_magic_off in (0x200, 0x300)
    sig_len = acid_magic_off // 2
    fac = b"\x01\x00\x00\x00" + b"\xAA" * 0x18
    sac = b"\x04fs-m\x03ro:\x00" + b"\xBB" * 0x10
    kac = struct.pack(f"<{len(kac_words)}I", *kac_words)

    def build_container(prefix: bytes, magic: bytes, header_extra: bytes) -> bytes:
        hdr = bytearray(prefix)
        base_magic = len(hdr)
        hdr.extend(magic)
        hdr.extend(header_extra)
        assert len(hdr) - base_magic == 0x40
        order = [("fac", fac), ("kac", kac), ("sac", sac)] if kac_before_sac else [("fac", fac), ("sac", sac), ("kac", kac)]
        locs = {}
        for name, data in order:
            pad = _align16(len(hdr)) - len(hdr)
            hdr.extend(b"\x00" * pad)
            locs[name] = (len(hdr), len(data))
            hdr.extend(data)
        struct.pack_into("<IIIIII", hdr, base_magic + 0x20, *locs["fac"], *locs["sac"], *locs["kac"])
        return bytes(hdr)

    # ACID: sig (sig_len) + pubkey (sig_len) + ACID header (0x40) + sub-sections
    acid_extra = struct.pack("<IIIQQ", 0, 0, 3, 0x0100000000010000, 0x01FFFFFFFFFFFFFF) + b"\x00" * 0x20
    acid_raw = bytearray(build_container(b"\x11" * acid_magic_off, b"ACID", acid_extra))
    struct.pack_into("<I", acid_raw, acid_magic_off + 4, len(acid_raw) - sig_len)
    acid = bytes(acid_raw)

    # ACI0: ACI0 header (0x40) + sub-sections
    aci_extra = struct.pack("<IIIQ", 0, 0, 0, 0x0100123456780000) + b"\x00" * 0x28
    aci = build_container(b"", b"ACI0", aci_extra)

    meta = bytearray(0x80)
    meta[0:4] = b"META"
    acid_off = 0x80
    aci_off = _align16(acid_off + len(acid))
    struct.pack_into("<IIII", meta, 0x70, aci_off, len(aci), acid_off, len(acid))
    out = bytearray(meta)
    out.extend(acid)
    out.extend(b"\x00" * (aci_off - len(out)))
    out.extend(aci)
    return bytes(out)


def test_switch1_and_switch2():
    # Baseline KAC: group 0 (0x01..0x17), group 1 (0x18..0x29), group 5 (0x80 only), plus non-SVC descriptors.
    base_kac = [
        0x050073B7,
        np._make_svc_desc(0, 0xFFFFFE),
        np._make_svc_desc(1, 0x03FFFF),
        np._make_svc_desc(5, 1 << (0x80 - 5 * 24)),
        0x00005FFF,
    ]
    for acid_magic_off, label in ((0x200, "Switch 1"), (0x300, "Switch 2")):
        for kac_before_sac in (False, True):
            raw = _build_synthetic_npdm(acid_magic_off, base_kac, kac_before_sac=kac_before_sac)
            aci0_before, acid_before = np.inspect_npdm_svcs(raw)
            for s in np.DYNPATCH_REQUIRED_SVCS:
                assert s not in aci0_before and s not in acid_before, f"{label}: unexpected pre-set SVC 0x{s:x}"

            patched = np.patch_npdm_bytes(raw)
            aci0_after, acid_after = np.inspect_npdm_svcs(patched)
            assert set(np.DYNPATCH_REQUIRED_SVCS).issubset(aci0_after), f"{label}: missing ACI0 SVCs"
            assert set(np.DYNPATCH_REQUIRED_SVCS).issubset(acid_after), f"{label}: missing ACID SVCs"
            # Original SVCs preserved
            assert aci0_before.issubset(aci0_after) and acid_before.issubset(acid_after)

            # Verify ACID.size invariant == new_acid_sz - sig_len
            aci_off, aci_sz, acid_off, acid_sz = struct.unpack_from("<IIII", patched, 0x70)
            assert aci_off % 16 == 0 and acid_off % 16 == 0
            assert aci_off + aci_sz <= len(patched) and acid_off + acid_sz <= len(patched)
            acid_hdr_sz, = struct.unpack_from("<I", patched, acid_off + acid_magic_off + 4)
            assert acid_hdr_sz == acid_sz - (acid_magic_off // 2), f"{label}: ACID.size mismatch"

            # Verify FAC and SAC payloads survived intact even when KAC preceded SAC
            aci_blob = patched[aci_off:aci_off + aci_sz]
            f_off, f_sz, s_off, s_sz, k_off, k_sz = struct.unpack_from("<IIIIII", aci_blob, 0x20)
            assert f_off % 16 == 0 and s_off % 16 == 0 and k_off % 16 == 0
            assert aci_blob[f_off:f_off + f_sz] == b"\x01\x00\x00\x00" + b"\xAA" * 0x18
            assert aci_blob[s_off:s_off + s_sz] == b"\x04fs-m\x03ro:\x00" + b"\xBB" * 0x10
            assert k_sz == (len(base_kac) + 2) * 4  # added group 3 & group 4; updated group 5 in place

            # Strict idempotency
            patched2 = np.patch_npdm_bytes(patched)
            assert patched2 == patched, f"{label}: patch_npdm_bytes is not idempotent"


def test_error_cases():
    # Reject duplicate SvcAccess groups
    dup_kac = [np._make_svc_desc(0, 0x2), np._make_svc_desc(0, 0x4)]
    bad_dup = _build_synthetic_npdm(0x300, dup_kac)
    try:
        np.patch_npdm_bytes(bad_dup)
        raise AssertionError("expected ValueError for duplicate SvcAccess group")
    except ValueError:
        pass

    # Reject bad magic
    try:
        np.patch_npdm_bytes(b"NOPE" + b"\x00" * 0x200)
        raise AssertionError("expected ValueError for bad META magic")
    except ValueError:
        pass

    # Reject in-place overwrite in patch_npdm_file
    raw = _build_synthetic_npdm(0x300, [np._make_svc_desc(0, 0x2)])
    with tempfile.TemporaryDirectory() as td:
        p = os.path.join(td, "main.npdm")
        with open(p, "wb") as f:
            f.write(raw)
        try:
            np.patch_npdm_file(p, p)
            raise AssertionError("expected ValueError for same-file overwrite")
        except ValueError:
            pass
        out = os.path.join(td, "out", "main.npdm")
        patched = np.patch_npdm_file(p, out)
        assert open(out, "rb").read() == patched
        assert open(p, "rb").read() == raw  # source untouched


def test_optional_external_npdm():
    ext = os.environ.get("FEFW_TEST_NPDM", "").strip()
    if not ext:
        return
    with open(ext, "rb") as f:
        raw = f.read()
    patched = np.patch_npdm_bytes(raw)
    aci_svcs, acid_svcs = np.inspect_npdm_svcs(patched)
    assert set(np.DYNPATCH_REQUIRED_SVCS).issubset(aci_svcs)
    assert set(np.DYNPATCH_REQUIRED_SVCS).issubset(acid_svcs)
    assert np.patch_npdm_bytes(patched) == patched
    print(f"[+] external NPDM test passed ({len(raw)} -> {len(patched)} bytes)")


if __name__ == "__main__":
    test_switch1_and_switch2()
    test_error_cases()
    test_optional_external_npdm()
    print("[+] test_npdm_patcher: ALL PASSED")
