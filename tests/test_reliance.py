#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Synthetic private profile, with no game addresses or instructions from a dump."""
import json
from pathlib import Path
import struct
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import game_profile
import nro_bootstrap


class RelianceTests(unittest.TestCase):
    def setUp(self):
        self.loads = [[0x20 + 8 * n, 0x79c00000 | n << 10 | n << 5 | n] for n in range(4)]
        self.profile = {
            "schema": game_profile.SCHEMA,
            "main": {"build_id": "AB" * 32, "text_size": 0x80, "plt": {"test": 0x10}},
            "game": {"PC_MAIN_BASE": 0x10000},
            "mid_hooks": [["example", 0x14, 0]],
            "reliance_pair_loads": self.loads,
        }
        self.image = bytearray(0x80)
        for va, word in self.loads:
            struct.pack_into("<I", self.image, va, word)

    def test_pc_and_switch(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            hooks = root / "hooks.json"
            hooks.write_text(json.dumps({"reliance_pair_loads": [
                {"va": hex(va), "insn": hex(word)} for va, word in self.loads]}))
            self.assertEqual(game_profile.load_hooks(hooks)["reliance_pair_loads"], self.loads)
            profile = game_profile.load(game_profile.encode(self.profile))
            game_profile.write_pc_profile(profile, root)
            self.assertEqual((root / "reliance.sites").read_text().splitlines(),
                             ["@nsobid " + "ab" * 32, "inline 0x10024", "inline 0x1002c",
                              "inline 0x10034", "inline 0x1003c"])
            lines = (root / "reliance.pchtxt").read_text().splitlines()
            self.assertEqual(lines[:3], ["@nsobid-" + "ab" * 32, "@flag offset_shift 0x100", "@enabled"])
            expected = bytearray(b"IPS32")
            for i, (va, word) in enumerate(self.loads):
                data = struct.pack("<I", 0x79400000 | (word & 0x3fffff))
                self.assertEqual(lines[i + 3], f"{va:08X} {data.hex().upper()}")
                expected += struct.pack(">IH", va + 0x100, 4) + data
            records = nro_bootstrap.reliance_records(profile)
            self.assertEqual(nro_bootstrap.ips32(records), expected + b"EEOF")

            del profile["reliance_pair_loads"]
            game_profile.write_pc_profile(profile, root)
            self.assertFalse((root / "reliance.pchtxt").exists())
            self.assertFalse((root / "reliance.sites").exists())
            self.assertNotIn("FEFW_RELIANCE_LOADS", (root / "fefw_pc_profile.h").read_text())
            self.assertEqual(nro_bootstrap.reliance_records(profile), [])

    def test_reject_partial_or_mismatched_loads(self):
        self.assertEqual(len(game_profile.reliance_patches(self.profile, self.image)), 4)
        va, word = self.loads[-1]
        for bad in ([va + 1, word], [0x80, word], [0x10, word], [0x14, word], self.loads[0], [va, 0x79400000]):
            self.loads[-1] = bad
            with self.assertRaises(SystemExit):
                game_profile.reliance_patches(self.profile)
        self.loads[-1] = [va, word]
        self.image[va] ^= 1
        with self.assertRaises(SystemExit):
            game_profile.reliance_patches(self.profile, self.image)
        self.loads.pop()
        with self.assertRaises(SystemExit):
            game_profile.reliance_patches(self.profile)

    def test_require_build_identity(self):
        del self.profile["game"]["PC_MAIN_BASE"]
        with tempfile.TemporaryDirectory() as tmp, self.assertRaises(SystemExit):
            game_profile.write_pc_profile(self.profile, tmp)
        self.profile["main"]["build_id"] = ""
        with self.assertRaises(SystemExit):
            game_profile.reliance_patches(self.profile)


if __name__ == "__main__":
    unittest.main()
