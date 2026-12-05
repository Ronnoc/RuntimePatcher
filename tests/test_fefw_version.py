#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""tools/fefw_version.py against a throwaway git repository: release, dev, dirty and no-git builds."""
import os
import subprocess
import sys
import tempfile

sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "tools"))
import fefw_version  # noqa: E402


def run(repo, *args):
    subprocess.run(["git", "-C", repo, *args], check=True, capture_output=True)


def write(repo, name, text):
    with open(os.path.join(repo, name), "w", encoding="utf-8") as f:
        f.write(text)


def main():
    failures = 0

    def check(cond, msg):
        nonlocal failures
        if not cond:
            failures += 1
            print("FAIL:", msg)

    with tempfile.TemporaryDirectory() as repo:
        write(repo, "VERSION", "1.2.3\n")
        check(fefw_version.version_string(repo) == "1.2.3", "no git -> plain VERSION")

        run(repo, "init", "-q")
        run(repo, "config", "user.email", "ci@example.invalid")
        run(repo, "config", "user.name", "ci")
        run(repo, "add", "VERSION")
        run(repo, "commit", "-q", "-m", "one")
        v = fefw_version.version_string(repo)
        check(v.startswith("1.2.3+g") and len(v) == len("1.2.3+g") + 7, f"untagged commit -> 1.2.3+g<sha>: {v}")

        run(repo, "tag", "v1.2.3")
        check(fefw_version.version_string(repo) == "1.2.3", "tagged release -> 1.2.3")
        info = fefw_version.describe(repo, "pc")
        check(info["release"] == "1.2.3" and info["dirty"] is False and info["platform"] == "pc", f"info: {info}")
        check(info["commit"] and len(info["commit"]) == 40, "full commit hash")

        write(repo, "a.txt", "x")
        check(fefw_version.version_string(repo) == "1.2.3", "untracked file does not make it dirty")
        run(repo, "add", "a.txt")
        v = fefw_version.version_string(repo)
        check(v.startswith("1.2.3+0.g") and v.endswith(".dirty"), f"staged change at tag -> dirty: {v}")

        run(repo, "commit", "-q", "-m", "two")
        write(repo, "a.txt", "y")
        run(repo, "commit", "-q", "-am", "three")
        v = fefw_version.version_string(repo)
        check(v.startswith("1.2.3+2.g") and not v.endswith(".dirty"), f"2 commits after tag: {v}")
        check(fefw_version.release_tuple(v) == (1, 2, 3), "release part of a dev build")

        write(repo, "VERSION", "1.3.0\n")
        run(repo, "commit", "-q", "-am", "bump")
        v = fefw_version.version_string(repo)
        check(v.startswith("1.3.0+3.g"), f"bumped VERSION before its tag: {v}")
        run(repo, "tag", "v1.3.0")
        check(fefw_version.version_string(repo) == "1.3.0", "new release tag")

    check(fefw_version.release_tuple("0.10.2+5.gabc") == (0, 10, 2), "release_tuple parses")
    check(fefw_version.release_tuple("junk") is None, "release_tuple rejects junk")

    print("fefw_version: " + ("ok" if not failures else f"{failures} failure(s)"))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
