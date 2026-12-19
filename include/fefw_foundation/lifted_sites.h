// SPDX-License-Identifier: MIT
#pragma once

#include <algorithm>
#include <string>
#include <vector>

namespace fefw_foundation {

// Where a PC recompilation runtime may have written the list of hook sites it was lifted with, best match first.
// It sits next to the executable. Most runtimes name it after the game id ("fefw.sites"), ObeliskChamber after
// itself. The running executable's own name comes first, so a list left behind by another runtime in the same folder
// does not win. `exe_path` is the full path of the executable.
inline std::vector<std::string> lifted_site_table_paths(const std::string& exe_path, const std::string& game_id) {
    std::vector<std::string> out;
    const size_t slash = exe_path.find_last_of("\\/");
    if (slash == std::string::npos) return out;
    const std::string dir = exe_path.substr(0, slash);
    std::string stem = exe_path.substr(slash + 1);
    const size_t dot = stem.find_last_of('.');
    if (dot != std::string::npos && dot != 0) stem.resize(dot);
    for (const std::string& name : {stem, game_id, std::string("ObeliskChamber")}) {
        if (name.empty()) continue;
        const std::string path = dir + "/" + name + ".sites";
        if (std::find(out.begin(), out.end(), path) == out.end()) out.push_back(path);
    }
    return out;
}

}  // namespace fefw_foundation
