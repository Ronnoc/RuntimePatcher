// SPDX-License-Identifier: MIT
// FEFW RuntimePatcher — Universal Virtual RomFS Table Overlay Engine
#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "fefw_foundation/bntx_patcher.h"
#include "fefw_foundation/game_table.h"
#include "fefw_foundation/msbt_patcher.h"

namespace fefw_foundation {

// Callback provided by the host VFS (e.g. a PC port's RomFS layer) to read an existing
// RomFS file by its virtual path (e.g. "/GameData/Job.bin", "/Msg/CNzh/Job.msbt.zst").
// Note: If a third-party mod replaced "/GameData/Job.bin" in an overlay folder, `read_base_file`
// returns that third-party modded Job.bin! Our foundation then merges all modular class/skill patches
// directly on top of it so both coexist 100% out-of-the-box.
using ReadVirtualFileFn = std::function<bool(const std::string& virtual_path, std::vector<uint8_t>& out_bytes)>;

struct VfsOverlayResult {
    // Map from virtual RomFS path (e.g. "/GameData/Job.bin") to synthesized in-memory file bytes
    std::map<std::string, std::vector<uint8_t>> synthesized_files;
    // Names of modular mods discovered and applied
    std::vector<std::string> applied_mods;
};

// Result of the cheap first pass: which mods were found and which RomFS files they patch. The patched bytes are
// built later, one file at a time, by synthesize_vfs_file() (all mod resources are read while planning, so
// building only needs the base files).
struct VfsOverlayPlan {
    std::vector<std::string> applied_mods;
    // Mods whose manifest "requires_runtime" (e.g. ">=0.5.0") is newer than this RuntimePatcher, or unreadable:
    // one message per mod. The mods are still applied; hosts log these and show them in the Options "Mods" tab.
    std::vector<std::string> runtime_warnings;
    int runtime_too_old_count = 0;
    std::set<std::string> target_paths;  // virtual paths synthesize_vfs_file() can build
    // Files that file_aliases, bntx_aliases and zstd_deltas are built from: shipped by a mod, or the game's own.
    std::set<std::string> source_paths;
    struct Impl;
    Impl* impl = nullptr;  // owned (no shared_ptr: the Switch runtime has no libc++ shared-count support)
    bool targets(const std::string& vpath) const;
    // True iff `vpath` is targeted exclusively by Stage-0 bulk alias/delta maps (file_aliases, bntx_aliases,
    // zstd_deltas) and not by any structural table/MSBT/SARC/BNTX/voice patcher.
    bool is_bulk_target(const std::string& vpath) const;

    VfsOverlayPlan() = default;
    ~VfsOverlayPlan();
    VfsOverlayPlan(const VfsOverlayPlan&) = delete;
    VfsOverlayPlan& operator=(const VfsOverlayPlan&) = delete;
};

// Platform-neutral access to the storage that holds the mod packages (overlay dirs).
// Paths are UTF-8 strings joined with '/'. On PC this is backed by std::filesystem; inside the Switch
// subsdk module it is backed by nn::fs on the game's RomFS mount (e.g. "Contents:/GameData/Classes").
struct HostDirEntry {
    std::string name;
    bool is_dir = false;
};

struct HostFs {
    // Reads a whole file. Returns false if it does not exist / cannot be read.
    std::function<bool(const std::string& path, std::vector<uint8_t>& out_bytes)> read_file;
    // Lists the direct children of a directory. Returns false if `dir` is not a directory.
    std::function<bool(const std::string& dir, std::vector<HostDirEntry>& out_entries)> list_dir;
};

// Sheet a table patch targets: by `name` (GameTable::name) when non-empty, else the `index`-th sheet not
// counting unnamed empty placeholder sheets (one third-party Item.bin rewrite inserts one after sheet 0,
// which would otherwise move every patch on later sheets onto the wrong table). nullptr when none.
GameTable* resolve_patch_sheet(std::vector<GameTable>& sheets, int index, const std::string& name = {});

#ifndef FEFW_FOUNDATION_NO_STD_FILESYSTEM
// HostFs implementation backed by std::filesystem (PC builds).
HostFs make_std_host_fs();

// Scans `overlay_dirs` (or discovered `/GameData/Classes/*.json` inside the virtual tree) for modular
// FEFW RuntimePatcher mods (`<id>.json`, `manifest.json`, or legacy `.delta`), merges their patches onto
// the base RomFS files via `read_base_file`, and outputs the synthesized in-memory files into `out_result`.
bool apply_vfs_overlays(const std::vector<std::string>& overlay_dirs,
                        const ReadVirtualFileFn& read_base_file,
                        VfsOverlayResult& out_result,
                        std::string* err = nullptr);
#endif

// Same as above, but mod packages are read through `host_fs` instead of std::filesystem.
bool apply_vfs_overlays(const std::vector<std::string>& overlay_dirs,
                        const ReadVirtualFileFn& read_base_file,
                        const HostFs& host_fs,
                        VfsOverlayResult& out_result,
                        std::string* err = nullptr);

// First pass: discover mods under `overlay_dirs` (through `host_fs`) and collect their patches.
// Sets the RuntimePatcher row notice (version.h) from plan.runtime_too_old_count, e.g. "2 mods need a newer version".
void publish_runtime_notice(const VfsOverlayPlan& plan);

bool plan_vfs_overlays(const std::vector<std::string>& overlay_dirs,
                       const HostFs& host_fs,
                       VfsOverlayPlan& plan,
                       std::string* err = nullptr);

// Builds the patched bytes of one planned file. Returns false if `vpath` is not a target or its base is missing.
// When `notes` is non-null, appends human-readable diagnostic lines (e.g. per-mod Skill.bin row ranges).
// `skill_row_limit` is the active runtime Skill.bin row ceiling when already probed (e.g. 4096 for 12-bit,
// 32768 for 15-bit), or 0 when not yet probed at synthesis time.
// Only hosts that verified all four unsigned pair loads may serve a Reliance.bin above 256 rows.
bool synthesize_vfs_file(const VfsOverlayPlan& plan,
                         const std::string& vpath,
                         const ReadVirtualFileFn& read_base_file,
                         std::vector<uint8_t>& out,
                         std::string* err = nullptr,
                         std::vector<std::string>* notes = nullptr,
                         size_t skill_row_limit = 0,
                         bool unsigned_reliance_pairs = false);

}  // namespace fefw_foundation
