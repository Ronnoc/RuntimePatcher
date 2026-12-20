#!/usr/bin/env python3
"""Unit tests for builds that support several game versions (PC files, Switch patches and headers, bundles).

Every address below is made up."""
import copy
import os
import struct
import sys
import tempfile
import unittest

TOOLS = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "tools"))
sys.path.insert(0, TOOLS)
import build_emulator_mod as bem  # noqa: E402
import game_profile  # noqa: E402
import nro_bootstrap  # noqa: E402


def _make_profile(bid_hex: str, base_va: int):
    bid = (bid_hex * 64)[:64]
    return {
        "schema": game_profile.SCHEMA,
        "main": {
            "build_id": bid,
            "text_size": 0x2000000,
            "plt": {},
        },
        "mid_hooks": [],
        "game": {
            "PC_MAIN_BASE": 0x10000,
        },
        # Synthetic LDRSH words and spacing, as in test_reliance.py.
        "reliance_pair_loads": [[base_va + 8 * n, 0x79C00000 | n << 10 | n << 5 | n] for n in range(4)],
    }


class MultiProfilePcTests(unittest.TestCase):
    def test_single_profile_keeps_legacy_layout(self):
        with tempfile.TemporaryDirectory() as td:
            p1 = _make_profile("a", 0x100000)
            game_profile.write_pc_profile(p1, td)
            self.assertTrue(os.path.isfile(os.path.join(td, "reliance.pchtxt")))
            self.assertTrue(os.path.isfile(os.path.join(td, "reliance.sites")))
            with open(os.path.join(td, "fefw_pc_profile.h"), encoding="ascii") as f:
                hdr = f.read()
            self.assertIn("FEFW_RELIANCE_LOADS", hdr)
            self.assertIn("FEFW_RELIANCE_BUILD_ID", hdr)
            self.assertNotIn("FEFW_RELIANCE_PROFILES", hdr)

    def test_multi_profile_emits_per_build_files_and_table(self):
        with tempfile.TemporaryDirectory() as td:
            p1 = _make_profile("a", 0x100000)
            p2 = _make_profile("b", 0x200000)
            game_profile.write_pc_profile([p1, p2], td)
            self.assertFalse(os.path.exists(os.path.join(td, "reliance.pchtxt")))
            self.assertFalse(os.path.exists(os.path.join(td, "reliance.sites")))
            self.assertTrue(os.path.isfile(os.path.join(td, f"reliance_{'a' * 16}.pchtxt")))
            self.assertTrue(os.path.isfile(os.path.join(td, f"reliance_{'a' * 16}.sites")))
            self.assertTrue(os.path.isfile(os.path.join(td, f"reliance_{'b' * 16}.pchtxt")))
            self.assertTrue(os.path.isfile(os.path.join(td, f"reliance_{'b' * 16}.sites")))
            with open(os.path.join(td, f"reliance_{'a' * 16}.pchtxt"), encoding="ascii") as f:
                self.assertEqual(f.readline().strip(), f"@nsobid-{'a' * 40}")
            with open(os.path.join(td, f"reliance_{'a' * 16}.sites"), encoding="ascii") as f:
                self.assertEqual(f.readline().strip(), f"@nsobid {'a' * 40}")
            with open(os.path.join(td, "fefw_pc_profile.h"), encoding="ascii") as f:
                hdr = f.read()
            self.assertIn("FEFW_RELIANCE_PROFILES", hdr)
            self.assertIn("a" * 64, hdr)
            self.assertIn("b" * 64, hdr)

    def test_nsobid_trims_zero_padding_to_32_or_40(self):
        self.assertEqual(game_profile._nsobid_text("a" * 40 + "0" * 24), "a" * 40)
        self.assertEqual(game_profile._nsobid_text("b" * 32 + "0" * 32), "b" * 32)


NOP = 0xD503201F


def _make_nx_profile(bid_hex: str, text_size: int, hooks: int = 1):
    """Complete synthetic Switch profile; all offsets are derived from text_size."""
    pages = (text_size + 0xFFF) & ~0xFFF
    imports = nro_bootstrap.PLT_IMPORTS
    prof = _make_profile(bid_hex, 0x3000)
    prof["main"] = {
        "build_id": bid_hex * 64, "text_size": text_size, "text_pages": pages, "ro_va": pages,
        "mod0": pages + 0x10, "slot_va": pages + 0x8000, "malloc": 0x100,
        "got": {n: pages + 0x4000 + 8 * i for i, n in enumerate(imports)},
        "plt": {n: 0x200 + 16 * i for i, n in enumerate(imports)},
    }
    syms = dict.fromkeys(bem.SDK_FS_SYMBOLS + list(nro_bootstrap.SDK_SYMS.values()))
    prof["sdk"] = {"mod0": 0x5000, "syms": {n: 0x40 * i for i, n in enumerate(syms)}}
    prof["title_id"] = "0" * 16
    prof["exports"] = {}
    prof["mid_hooks"] = [[f"hook_{k}", 0x1000 + 4 * k, NOP] for k in range(hooks)]
    prof["game"].update({"MENU_RESUME": text_size - 0x100, "MENU_RESUME_INSN": NOP, "SYSTEM_MENU_REG": 19})
    prof["game"].update({key: 0x10 + i for i, (_f, key) in enumerate(bem.MENU_FIELDS)})
    return prof


class BundleTests(unittest.TestCase):
    def setUp(self):
        self.a, self.b = _make_nx_profile("a", 0x10200), _make_nx_profile("b", 0x20200)

    def test_round_trip_and_fingerprint(self):
        text = game_profile.encode([self.a, self.b])
        self.assertEqual(game_profile.load_all(text), [self.a, self.b])
        with self.assertRaises(SystemExit):
            game_profile.load(text)  # never silently drop a version
        # A single profile keeps the format and fingerprint it had before bundles existed.
        self.assertEqual(game_profile.encode([self.a]), game_profile.encode(self.a))
        self.assertEqual(game_profile.fingerprint([self.a]), game_profile.fingerprint(self.a))
        self.assertNotEqual(game_profile.fingerprint([self.a, self.b]), game_profile.fingerprint(self.a))

    def test_rejects_versions_that_cannot_be_told_apart(self):
        game_profile.validate_set([self.a, self.b])
        same_mod0 = copy.deepcopy(self.b)
        same_mod0["main"]["mod0"] = self.a["main"]["mod0"]
        other_title = dict(self.b, title_id="1" * 16)
        for bad in ([self.a, self.a], [self.a, same_mod0], [self.a, other_title], []):
            with self.assertRaises(SystemExit):
                game_profile.validate_set(bad)


class SwitchTests(unittest.TestCase):
    def test_one_patch_and_boot_row_per_version(self):
        for prof, n in ((_make_nx_profile("a", 0x10200, 5), 5), (_make_nx_profile("b", 0x20200, 2), 2)):
            records, row = nro_bootstrap.plan_main(prof)
            m = prof["main"]
            # PLT redirects + mid hooks + cave + Reliance loads, each inside this version's own .text
            self.assertEqual(len(records), len(nro_bootstrap.PLT_IMPORTS) + n + 1 + 4)
            self.assertTrue(all(0 <= va and va + len(data) <= m["text_pages"] for va, data in records))
            self.assertEqual((row["text_pages"], row["mod0"], row["slot"]), (m["text_pages"], m["mod0"], m["slot_va"]))
            self.assertEqual(row["sdk_mod0"], prof["sdk"]["mod0"])
            cave = dict(records)[m["text_size"]]
            self.assertEqual(struct.unpack_from("<I", cave, row["orig_open"] - m["text_size"] + 12)[0], 0xD61F0220)

    def test_full_cave_names_the_version_and_the_limit(self):
        prof = _make_nx_profile("b", 0x10C00, 60)
        with self.assertRaises(SystemExit) as e:
            nro_bootstrap.plan_main(prof)
        self.assertIn("B" * 16, str(e.exception).upper())
        fit = int(str(e.exception).split("at most ")[1].split()[0])
        prof["mid_hooks"] = prof["mid_hooks"][:fit]
        nro_bootstrap.plan_main(prof)
        nro_bootstrap.plan_main(_make_nx_profile("b", 0x10C00, 60), "dynamic")

    def _headers(self, profiles):
        old = bem.PROFILES, bem.BUILD_DIR
        with tempfile.TemporaryDirectory() as td:
            bem.PROFILES, bem.BUILD_DIR = profiles, td
            try:
                bem.generate_headers()
                gen = bem._gen_dir()
                return [open(os.path.join(gen, n), encoding="utf-8").read()
                        for n in ("fefw_game_offsets.h", "fefw_sdk_offsets.h")]
            finally:
                bem.PROFILES, bem.BUILD_DIR = old

    def test_headers_cover_every_version(self):
        a, b = _make_nx_profile("a", 0x10200, 5), _make_nx_profile("b", 0x20200, 2)
        b["static_fallback_plugins"] = ["my_qol"]
        game, sdk = self._headers([a, b])
        for prof in (a, b):
            self.assertIn(f'.build_id = "{prof["main"]["build_id"]}"', game)
            self.assertIn(f".main_mod0 = 0x{prof['main']['mod0']:x}u", game)
        self.assertIn("#define FEFW_PROFILE_MID_HOOKS 5\n", game)
        self.assertIn("#define FEFW_PROFILE_FALLBACK_PLUGINS 2\n", game)
        self.assertEqual(game.count('{"my_qol", nullptr}'), 1)
        self.assertEqual(sdk.count("{0x5000u, "), 1)  # shared sdk: one row
        b["sdk"]["mod0"] = 0x6000
        self.assertIn("{0x6000u, ", self._headers([a, b])[1])

    def test_headers_reject_incomplete_or_ambiguous_profiles(self):
        a, b = _make_nx_profile("a", 0x10200), _make_nx_profile("b", 0x20200)
        b["sdk"] = copy.deepcopy(b["sdk"])
        b["sdk"]["syms"][bem.SDK_FS_SYMBOLS[0]] += 4  # same MOD0 offset, other layout
        with self.assertRaises(SystemExit):
            self._headers([a, b])
        del a["game"]["UI_ALLOC"]
        with self.assertRaises(SystemExit):
            self._headers([a])


if __name__ == "__main__":
    unittest.main()
