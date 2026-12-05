#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Fail when tracked files carry game-specific data that must stay out of this public repository.

Game addresses and hook sites belong in the private game profile (docs/GAME_PROFILE.md), never in source.
Checks every git-tracked text file for:
  * absolute main-module addresses (0x71xxxxxxxx)
  * FEFW_GAME_* macros defined to a numeric literal (they must come from the game profile)
  * extra terms from $FEFW_PRIVATE_TERMS (comma or newline separated, case-insensitive; set as a CI secret,
    so the list itself stays private)
A line ending in the comment `public-check: allow` is skipped.

  python tools/check_public.py              # whole tree
  python tools/check_public.py --diff BASE  # only lines added since BASE (e.g. origin/main)
"""
import argparse
import os
import re
import subprocess
import sys

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
ALLOW = "public-check: allow"
RULES = [
    ("absolute game address", re.compile(r"\b0x71[0-9A-Fa-f]{8}\b")),
    ("hard-coded FEFW_GAME_* value", re.compile(r"#\s*define\s+FEFW_GAME_\w+\s+\(?\s*(0x[0-9A-Fa-f]+|\d+)")),
]
SKIP_EXT = {".png", ".jpg", ".zip", ".bin", ".nso", ".nro", ".dll", ".ico", ".zst", ".bntx"}


def private_terms():
    raw = os.environ.get("FEFW_PRIVATE_TERMS", "")
    return [t.strip() for t in re.split(r"[,\n]", raw) if t.strip()]


def git(*args):
    return subprocess.run(["git", "-C", REPO, *args], capture_output=True, text=True, encoding="utf-8",
                          errors="replace", check=True).stdout


def lines_whole_tree():
    for path in git("ls-files").splitlines():
        if os.path.splitext(path)[1].lower() in SKIP_EXT or path == "tools/check_public.py":
            continue
        try:
            with open(os.path.join(REPO, path), encoding="utf-8", errors="replace") as f:
                for no, line in enumerate(f, 1):
                    yield path, no, line.rstrip("\n")
        except OSError:
            continue


def lines_added_since(base):
    path, no = None, 0
    for line in git("diff", "-U0", "--no-color", f"{base}...HEAD").splitlines():
        if line.startswith("+++ "):
            path = line[6:] if line.startswith("+++ b/") else None
        elif line.startswith("@@"):
            m = re.search(r"\+(\d+)", line)
            no = int(m.group(1)) if m else 0
        elif line.startswith("+") and path:
            if os.path.splitext(path)[1].lower() not in SKIP_EXT and path != "tools/check_public.py":
                yield path, no, line[1:]
            no += 1


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--diff", metavar="BASE", help="check only lines added since BASE")
    a = ap.parse_args()
    terms = [(t, re.compile(re.escape(t), re.IGNORECASE)) for t in private_terms()]
    problems = 0
    for path, no, text in (lines_added_since(a.diff) if a.diff else lines_whole_tree()):
        if text.rstrip().endswith(ALLOW):
            continue
        for what, rx in RULES:
            if rx.search(text):
                print(f"{path}:{no}: {what}: {text.strip()[:120]}")
                problems += 1
        for _term, rx in terms:
            if rx.search(text):
                print(f"{path}:{no}: private term (FEFW_PRIVATE_TERMS)")  # never echo the term itself
                problems += 1
    if problems:
        print(f"\n{problems} problem(s): move game-specific values into the game profile (docs/GAME_PROFILE.md).")
        return 1
    print(f"public check passed ({len(terms)} private term(s) checked)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
