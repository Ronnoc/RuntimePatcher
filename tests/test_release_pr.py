#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""tools/release_pr.py: next version, CHANGELOG rewrite, pending-tag detection."""
import os
import subprocess
import sys
import tempfile

sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "tools"))
import release_pr  # noqa: E402

CHANGELOG = """# Changelog

Intro.

## [Unreleased]
{body}
## [0.4.0]

- Old entry.
"""


def main():
    failures = 0

    def check(cond, msg):
        nonlocal failures
        if not cond:
            failures += 1
            print("FAIL:", msg)

    check(release_pr.next_version("0.4.0", "patch") == "0.4.1", "patch")
    check(release_pr.next_version("0.4.3", "minor") == "0.5.0", "minor")
    check(release_pr.next_version("0.4.3", "major") == "0.5.0", "major before 1.0 bumps minor")
    check(release_pr.next_version("1.4.3", "major") == "2.0.0", "major")

    with tempfile.TemporaryDirectory() as repo:
        def setup(body, version="0.4.0"):
            with open(os.path.join(repo, "CHANGELOG.md"), "w", encoding="utf-8") as f:
                f.write(CHANGELOG.format(body=body))
            with open(os.path.join(repo, "VERSION"), "w", encoding="utf-8") as f:
                f.write(version + "\n")

        setup("\n")
        check(release_pr.plan(repo) is None, "empty Unreleased: nothing to release")
        setup("\n<!-- release: minor -->\n\n")
        check(release_pr.plan(repo) is None, "marker alone is not a release")

        setup("\n- Fixed a thing.\n\n")
        check(release_pr.plan(repo) == "0.4.1", "default patch")
        setup("\n### API\n- New call.\n<!-- release: minor -->\n\n")
        check(release_pr.plan(repo) == "0.5.0", "minor marker")
        check("release:" not in release_pr.notes(repo) and "New call." in release_pr.notes(repo), "notes drop marker")

        check(release_pr.apply(repo) == "0.5.0", "apply returns version")
        text = open(os.path.join(repo, "CHANGELOG.md"), encoding="utf-8").read()
        check(open(os.path.join(repo, "VERSION"), encoding="utf-8").read() == "0.5.0\n", "VERSION bumped")
        check("## [Unreleased]\n\n## [0.5.0]\n\n### API\n- New call.\n\n## [0.4.0]" in text, f"CHANGELOG moved:\n{text}")
        check(release_pr.plan(repo) is None, "after apply: nothing left")

        subprocess.run(["git", "-C", repo, "init", "-q"], check=True)
        check(release_pr.pending(repo) == "0.5.0", "released in CHANGELOG, no tag: pending")
        subprocess.run(["git", "-C", repo, "-c", "user.email=ci@example.invalid", "-c", "user.name=ci",
                        "commit", "-q", "--allow-empty", "-m", "x"], check=True)
        subprocess.run(["git", "-C", repo, "tag", "v0.5.0"], check=True)
        check(release_pr.pending(repo) is None, "tag exists: not pending")

    print("release_pr: " + ("ok" if not failures else f"{failures} failure(s)"))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
