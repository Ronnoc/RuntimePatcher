#!/usr/bin/env python3
"""Unit tests for multi-version PC profile generation in tools/game_profile.py."""
import os
import sys
import tempfile
import unittest

TOOLS = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "tools"))
sys.path.insert(0, TOOLS)
import game_profile  # noqa: E402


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
            with open(os.path.join(td, "fefw_pc_profile.h"), encoding="ascii") as f:
                hdr = f.read()
            self.assertIn("FEFW_RELIANCE_PROFILES", hdr)
            self.assertIn("a" * 64, hdr)
            self.assertIn("b" * 64, hdr)


if __name__ == "__main__":
    unittest.main()
