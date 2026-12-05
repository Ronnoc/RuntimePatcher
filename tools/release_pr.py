#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Release PR helper (used by .github/workflows/auto-release.yml; also works by hand).

  python tools/release_pr.py next     # prints the next version, or nothing when Unreleased is empty
  python tools/release_pr.py apply    # bumps VERSION and moves the Unreleased notes under "## [x.y.z]"
  python tools/release_pr.py notes    # prints the Unreleased notes (the release PR body)
  python tools/release_pr.py pending  # prints VERSION when it has a CHANGELOG section but no tag yet

The bump is patch by default. A line `<!-- release: minor -->` or `<!-- release: major -->` anywhere under
Unreleased asks for a bigger one (add it with the change that needs it: new API, new manifest keys, ...).
Before 1.0.0, "major" bumps the minor number, as SemVer allows for 0.x.
"""
import argparse
import os
import re
import subprocess
import sys

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
MARKER_RE = re.compile(r"^\s*<!--\s*release:\s*(patch|minor|major)\s*-->\s*$", re.IGNORECASE | re.MULTILINE)
UNRELEASED = "## [Unreleased]"


def _read(name, repo=REPO):
    with open(os.path.join(repo, name), encoding="utf-8") as f:
        return f.read()


def _write(name, text, repo=REPO):
    with open(os.path.join(repo, name), "w", encoding="utf-8", newline="\n") as f:
        f.write(text)


def split_changelog(text):
    """(head through the Unreleased heading, Unreleased body, rest starting at the next "## " heading)."""
    i = text.find(UNRELEASED)
    if i < 0:
        raise SystemExit("[!] CHANGELOG.md has no '## [Unreleased]' heading")
    j = i + len(UNRELEASED)
    m = re.search(r"^## ", text[j:], re.MULTILINE)
    k = j + m.start() if m else len(text)
    return text[:j], text[j:k], text[k:]


def has_notes(body):
    return bool(MARKER_RE.sub("", body).strip())


def bump_kind(body):
    kinds = [k.lower() for k in MARKER_RE.findall(body)]
    for k in ("major", "minor"):
        if k in kinds:
            return k
    return "patch"


def next_version(current, kind):
    m = re.match(r"^(\d+)\.(\d+)\.(\d+)", current)
    if not m:
        raise SystemExit(f"[!] VERSION is not semver: {current!r}")
    major, minor, patch = (int(x) for x in m.groups())
    if kind == "major" and major == 0:
        kind = "minor"
    if kind == "major":
        return f"{major + 1}.0.0"
    if kind == "minor":
        return f"{major}.{minor + 1}.0"
    return f"{major}.{minor}.{patch + 1}"


def plan(repo=REPO):
    """Next version for the current Unreleased notes, or None when there is nothing to release."""
    _, body, _ = split_changelog(_read("CHANGELOG.md", repo))
    if not has_notes(body):
        return None
    return next_version(_read("VERSION", repo).strip(), bump_kind(body))


def notes(repo=REPO):
    _, body, _ = split_changelog(_read("CHANGELOG.md", repo))
    return MARKER_RE.sub("", body).strip() + "\n"


def apply(repo=REPO):
    version = plan(repo)
    if not version:
        raise SystemExit("[!] nothing under '## [Unreleased]' to release")
    head, body, rest = split_changelog(_read("CHANGELOG.md", repo))
    released = MARKER_RE.sub("", body).strip("\n")
    _write("CHANGELOG.md", f"{head}\n\n## [{version}]\n\n{released.strip()}\n\n{rest}", repo)
    _write("VERSION", version + "\n", repo)
    return version


def pending(repo=REPO):
    """VERSION if it is released in CHANGELOG.md but its tag does not exist yet (a merged release PR)."""
    version = _read("VERSION", repo).strip()
    if f"## [{version}]" not in _read("CHANGELOG.md", repo):
        return None
    r = subprocess.run(["git", "-C", repo, "rev-parse", "-q", "--verify", f"refs/tags/v{version}"],
                       capture_output=True, text=True)
    return None if r.returncode == 0 else version


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("cmd", choices=["next", "apply", "notes", "pending"])
    ap.add_argument("--repo", default=REPO)
    a = ap.parse_args()
    if a.cmd == "next":
        print(plan(a.repo) or "")
    elif a.cmd == "apply":
        print(apply(a.repo))
    elif a.cmd == "notes":
        sys.stdout.write(notes(a.repo))
    else:
        print(pending(a.repo) or "")


if __name__ == "__main__":
    main()
