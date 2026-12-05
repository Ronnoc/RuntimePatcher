#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""RuntimePatcher build version: VERSION plus `git describe`, the same rule CMakeLists.txt applies.

  release build (HEAD is tag v<VERSION>, clean tree)  ->  0.4.0
  any other commit                                    ->  0.4.0+5.gab12cde        (5 commits after the last tag)
  uncommitted changes                                 ->  0.4.0+5.gab12cde.dirty
  no git (source zip)                                 ->  0.4.0

The part before '+' is the release the build is based on; compare that part to tell which build is newer
(semver ignores '+build' metadata). `requires_runtime` in mod manifests is checked against it.

  python tools/fefw_version.py            # prints the version string
  python tools/fefw_version.py --json     # prints the version.json written into packages
"""
import argparse
import datetime
import json
import os
import re
import subprocess

REPO_DIR = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SEMVER_RE = re.compile(r"^(\d+)\.(\d+)\.(\d+)(?:-[0-9A-Za-z.-]+)?$")


def read_base_version(repo_dir=REPO_DIR):
    with open(os.path.join(repo_dir, "VERSION"), encoding="utf-8") as f:
        v = f.read().strip()
    if not SEMVER_RE.match(v):
        raise ValueError(f"VERSION is not semver: {v!r}")
    return v


def _git(repo_dir, *args):
    try:
        r = subprocess.run(["git", "-C", repo_dir, *args], capture_output=True, text=True, timeout=30)
    except (OSError, subprocess.SubprocessError):
        return None
    return r.stdout.strip() if r.returncode == 0 else None


def describe(repo_dir=REPO_DIR, platform=None):
    """Return the version info dict (also the content of version.json)."""
    base = read_base_version(repo_dir)
    info = {"name": "FEFW RuntimePatcher", "version": base, "release": base, "commit": None, "dirty": False}
    desc = _git(repo_dir, "describe", "--tags", "--match", "v[0-9]*", "--long", "--dirty", "--abbrev=7")
    commit = _git(repo_dir, "rev-parse", "HEAD")
    if commit:
        info["commit"] = commit
    m = re.match(r"^(v.+)-(\d+)-g([0-9a-f]+)(-dirty)?$", desc or "")
    if m:
        tag, n, sha, dirty = m.group(1), int(m.group(2)), m.group(3), bool(m.group(4))
    elif commit:  # git checkout without a reachable tag (shallow clone)
        tag, n, sha = None, -1, commit[:7]
        dirty = bool(_git(repo_dir, "status", "--porcelain", "--untracked-files=no"))
    else:
        tag = None
        n, sha, dirty = 0, None, False
    info["dirty"] = dirty
    if sha and not (tag == "v" + base and n == 0 and not dirty):
        build = f"{n}.g{sha}" if n >= 0 else f"g{sha}"
        info["version"] = f"{base}+{build}" + (".dirty" if dirty else "")
    if platform:
        info["platform"] = platform
    info["built_utc"] = datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
    return info


def version_string(repo_dir=REPO_DIR):
    return describe(repo_dir)["version"]


def release_tuple(version):
    """(major, minor, patch) of a version string, ignoring pre-release and '+build' parts; None if malformed."""
    m = re.match(r"^\s*(\d+)\.(\d+)\.(\d+)", version or "")
    return tuple(int(x) for x in m.groups()) if m else None


def write_version_json(path, repo_dir=REPO_DIR, platform=None, extra=None):
    info = describe(repo_dir, platform)
    info.update(extra or {})
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        json.dump(info, f, indent=2)
        f.write("\n")
    return info


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--json", action="store_true", help="print the full version.json")
    ap.add_argument("--platform", help="platform field for --json (switch / pc)")
    ap.add_argument("--repo", default=REPO_DIR, help="RuntimePatcher checkout (default: this one)")
    a = ap.parse_args()
    info = describe(a.repo, a.platform)
    print(json.dumps(info, indent=2) if a.json else info["version"])


if __name__ == "__main__":
    main()
