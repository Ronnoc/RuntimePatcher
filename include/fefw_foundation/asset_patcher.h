// SPDX-License-Identifier: MIT
// FEFW RuntimePatcher — structural patches for assets that are neither tables, messages, archives nor textures.
//
// Each patch edits the bytes the game would have read (vanilla, or another mod's whole-file replacement) and only
// adds to them, so several mods can extend the same file. Input may be raw or zstd-compressed; output matches it.
#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace fefw_foundation {

// Composite font (.bfcpx): adds `fonts` after the current font tree, so they only supply glyphs it lacks.
// A font already named in the tree is skipped.
bool patch_bfcpx_fallback(const std::vector<uint8_t>& base, const std::vector<std::string>& fonts,
                          std::vector<uint8_t>& out, std::string* err = nullptr);

// Hashed property archive (.bprop). A list `K` is stored as the properties `K` (u32 count), `K[0]`, `K[1]`, ...
struct BpropValue {
    enum class Type { kU32, kString, kObject, kList };
    Type type = Type::kU32;
    uint32_t u32 = 0;                                         // kU32 (raw bits; floats are bit-cast by the caller)
    std::string str;                                          // kString
    std::vector<std::pair<std::string, BpropValue>> fields;   // kObject, in directory order
    std::vector<BpropValue> items;                            // kList
};

struct BpropListAppend {
    std::string list;        // top-level list name, e.g. "Item"
    std::string unique_key;  // optional string field: records whose value already exists in the list are skipped
    std::vector<BpropValue> records;
};

bool patch_bprop_lists(const std::vector<uint8_t>& base, const std::vector<BpropListAppend>& appends,
                       std::vector<uint8_t>& out, std::string* err = nullptr);

// Map layout (.mapl): appends placed objects. `clone_from_model` names an object model already in the layout that
// supplies parent, flags, tag set and quality tags. An object whose name already exists is skipped.
struct MaplObject {
    std::string name;
    std::string model;
    std::string clone_from_model;
    float pos[3] = {0, 0, 0};
    float rot[3] = {0, 0, 0};
    float scale[3] = {1, 1, 1};
};

bool patch_mapl_objects(const std::vector<uint8_t>& base, const std::vector<MaplObject>& objects,
                        std::vector<uint8_t>& out, std::string* err = nullptr);

// Voice bank (data_sound_V_*.elf): copies every entry of one character id to a new id. Skipped when the new id
// already has entries.
struct VoiceBankClone {
    std::string clone_from;
    std::string name;
};

bool patch_voice_bank(const std::vector<uint8_t>& base, const std::vector<VoiceBankClone>& clones,
                      std::vector<uint8_t>& out, std::string* err = nullptr);

// Effect registry (Effect/Data/data_effect.elf): appends particle categories (`.ptcl` stems) to `s_category` and
// clones `s_data` entries under new names, optionally overriding ESET name, category bitmask, SE, flags, and scale.
struct EffectDataEntry {
    std::string name;        // new effect name (+0x000)
    std::string clone_from;  // existing effect name to copy defaults from
    std::string eset;        // optional: ESET name inside the .ptcl (+0x008); defaults to `name`
    std::string category;    // optional: .ptcl category name; replaces the +0x078..0x0F7 category bitmask
    std::string se;          // optional: sound effect name (+0x060)
    std::string flags;       // optional: flags string (+0x070)
    bool has_scale = false;
    float scale[3] = {1.0f, 1.0f, 1.0f};  // optional: scale XYZ (+0x0FC..0x104)
};

struct EffectDataPatch {
    std::vector<std::string> categories;
    std::vector<EffectDataEntry> effects;
};

bool patch_effect_data(const std::vector<uint8_t>& base, const std::vector<EffectDataPatch>& patches,
                       std::vector<uint8_t>& out, std::string* err = nullptr);

}  // namespace fefw_foundation
