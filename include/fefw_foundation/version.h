// SPDX-License-Identifier: MIT
#pragma once

// RuntimePatcher version and the `requires_runtime` check for mod manifests.
//
// runtime_version() is the full build version: "0.4.0" for a release build, "0.4.0+5.gab12cde" for a build 5 commits
// after v0.4.0 (".dirty" appended for uncommitted changes). The "+..." part is build metadata: a build is "at least
// 0.4.0" when its release part is >= 0.4.0, so development builds after a release satisfy that release's requirement.

#include <string>

namespace fefw_foundation {

const char* runtime_version();  // full build version (src/version.cpp, the only file that sees it)

struct SemVer {
    int major = 0, minor = 0, patch = 0;
};

// Parses the leading "X.Y.Z" of `s` (optional leading 'v'); ignores any "-pre" / "+build" suffix.
inline bool parse_semver(const char* s, SemVer& out) {
    if (!s) return false;
    if (*s == 'v' || *s == 'V') ++s;
    int parts[3] = {0, 0, 0};
    for (int i = 0; i < 3; ++i) {
        if (*s < '0' || *s > '9') return false;
        long v = 0;
        while (*s >= '0' && *s <= '9') {
            v = v * 10 + (*s++ - '0');
            if (v > 1000000) return false;
        }
        parts[i] = static_cast<int>(v);
        if (i < 2 && *s++ != '.') return false;
    }
    if (*s && *s != '-' && *s != '+' && *s != ' ') return false;
    out = {parts[0], parts[1], parts[2]};
    return true;
}

inline int compare_semver(const SemVer& a, const SemVer& b) {
    if (a.major != b.major) return a.major < b.major ? -1 : 1;
    if (a.minor != b.minor) return a.minor < b.minor ? -1 : 1;
    if (a.patch != b.patch) return a.patch < b.patch ? -1 : 1;
    return 0;
}

enum class RuntimeRequirement { Ok, TooOld, Invalid };

// `spec` is a manifest's "requires_runtime": ">=0.4.0" or "0.4.0" (same meaning: at least that release).
inline RuntimeRequirement check_runtime_requirement(const std::string& spec, const char* have = nullptr) {
    const char* p = spec.c_str();
    while (*p == ' ') ++p;
    if (p[0] == '>' && p[1] == '=') p += 2;
    while (*p == ' ') ++p;
    SemVer need, cur;
    if (!parse_semver(p, need)) return RuntimeRequirement::Invalid;
    if (!parse_semver(have ? have : runtime_version(), cur)) return RuntimeRequirement::Ok;  // unknown: don't warn
    return compare_semver(cur, need) < 0 ? RuntimeRequirement::TooOld : RuntimeRequirement::Ok;
}

// Text of the RuntimePatcher row in the Options "Mods" tab: "RuntimePatcher <version>" plus any notice/alert.
// `set_runtime_notice` is updated by the VFS overlay (e.g. "2 mods need a newer version"); `set_runtime_alert`
// holds a sticky host-level diagnostic (e.g. missing patched main.npdm) that is preserved across notice updates.
void set_runtime_notice(const char* text);  // nullptr clears the VFS notice
void set_runtime_alert(const char* text);   // nullptr clears the host alert
const char* runtime_info_text();

}  // namespace fefw_foundation
