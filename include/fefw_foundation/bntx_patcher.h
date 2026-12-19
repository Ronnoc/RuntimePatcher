// SPDX-License-Identifier: MIT
// FEFW RuntimePatcher — In-Memory SARC.zst + BNTX Texture Cloner & Patricia Trie Builder
#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace fefw_foundation {

enum class BntxLinearFormat : uint8_t {
    kNone = 0,
    kRgba8 = 1,
    kBc7 = 2,
};

struct BntxTexturePatch {
    std::string new_name;
    std::string clone_from_name;
    std::vector<uint8_t> custom_swizzled_data;  // empty = keep cloned texture's pixel data (or linear input when linear_format != kNone)
    bool replace = false;                       // allow in-place replacement of existing texture without clone_from_name
    BntxLinearFormat linear_format = BntxLinearFormat::kNone;
    int width = 0;                              // required when linear_format != kNone (or overrides texture width)
    int height = 0;                             // required when linear_format != kNone (or overrides texture height)
    int block_height_log2 = -1;                 // -1 = inherit target's texture_layout & 7
};

// Swizzles linear 32-bit RGBA pixels (width x height x 4 bytes) into Switch 2 Morton tiled layout
std::vector<uint8_t> swizzle_rgba_switch2(const uint8_t* linear_rgba, int width, int height, int block_height_log2 = 2);

// Swizzles linear BC7 blocks ((width/4) x (height/4) x 16 bytes) into Switch 2 Morton tiled layout
std::vector<uint8_t> swizzle_bc7_switch2(const uint8_t* linear_bc7, int width, int height, int block_height_log2 = 0);

// Patches a SARC.zst (such as Icon_Job.arc.zst or Icon_Skill.arc.zst) in-memory:
// 1. Decompresses .arc.zst
// 2. Extracts timg/__Combined.bntx
// 3. Clones/injects all `patches` into the BNTX container
// 4. Rebuilds the Nintendo Patricia trie (ResDict) and relocation table (_RLT)
// 5. Wraps in SARC and compresses back to .arc.zst
bool patch_sarc_bntx_archive(const std::vector<uint8_t>& input_arc_zst,
                             const std::vector<BntxTexturePatch>& patches,
                             std::vector<uint8_t>& output_arc_zst,
                             std::string* err = nullptr);

// Inspects a SARC.zst containing a BNTX and returns all texture names present in its StringTable / ResDict.
bool list_sarc_bntx_textures(const std::vector<uint8_t>& input_arc_zst,
                             std::vector<std::string>& out_texture_names,
                             std::string* err = nullptr);

// Renames textures inside a standalone BNTX container (either raw BNTX or zstd-compressed .bntx.zst).
// `renames` maps old texture name -> new texture name. As a convenience for single-texture BNTX files,
// a key of "*" (or "") renames the sole texture to the mapped value. If the BNTX header file name matched
// the renamed texture's old name, it is updated too. Preserves whether the input was zstd-compressed.
bool rename_bntx_textures(const std::vector<uint8_t>& input_bntx_or_zst,
                          const std::map<std::string, std::string>& renames,
                          std::vector<uint8_t>& output_bntx_or_zst,
                          std::string* err = nullptr);

// Replaces or injects textures inside a standalone BNTX container (raw BNTX or zstd-compressed .bntx.zst).
// Supports wildcard "*" / "" for single-texture BNTX replacement, linear RGBA8/BC7 auto-swizzle, and
// single-mip metadata updates (num_mips = 1, mip_offsets = {0}). Preserves zstd compression.
bool patch_standalone_bntx(const std::vector<uint8_t>& input_bntx_or_zst,
                           const std::vector<BntxTexturePatch>& patches,
                           std::vector<uint8_t>& output_bntx_or_zst,
                           std::string* err = nullptr);

// Inspects a standalone BNTX container (raw BNTX or zstd-compressed .bntx.zst) and returns its texture names.
bool list_bntx_textures(const std::vector<uint8_t>& input_bntx_or_zst,
                        std::vector<std::string>& out_texture_names,
                        std::string* err = nullptr);

// Computes standard IEEE 802.3 CRC32 (polynomial 0xEDB88320, reflected) over raw bytes.
uint32_t crc32_ieee(const uint8_t* data, size_t size);

// Member replacement/insertion spec for patch_sarc_files(), with optional base-member conflict guard.
struct SarcFilePatch {
    std::vector<uint8_t> bytes;
    bool has_base_size = false;
    size_t base_size = 0;
    bool has_base_crc32 = false;
    uint32_t base_crc32 = 0;
    std::string mod_id;
    // Replacements made for other versions of the base member. When the incoming member does not match the guard above
    // but matches a variant's guard, that variant's bytes are used (no warning).
    std::vector<SarcFilePatch> variants;

    bool has_guard() const { return has_base_size || has_base_crc32; }
    bool matches(size_t size, uint32_t crc32) const {
        return (!has_base_size || size == base_size) && (!has_base_crc32 || crc32 == base_crc32);
    }
};

// Replaces or inserts arbitrary member files inside a SARC archive (raw SARC or zstd-compressed .arc.zst).
// `file_patches` maps internal SARC member paths (e.g. "blyt/Foo.bflyt") to replacement/new file bytes.
// Rebuilds SFAT (sorted by SARC hash with collision counts) and SFNT, preserving 0x1000 alignment for BNTX
// members and 0x100 alignment for other members. Preserves whether the input was zstd-compressed.
bool patch_sarc_files(const std::vector<uint8_t>& input_sarc_or_zst,
                      const std::map<std::string, std::vector<uint8_t>>& file_patches,
                      std::vector<uint8_t>& output_sarc_or_zst,
                      std::string* err = nullptr);

// Overload accepting SarcFilePatch specs; emits "[WARN] ..." diagnostic lines to `notes` (if non-null)
// when an expected base member's size/CRC32 mismatches or when an expected base member is missing.
bool patch_sarc_files(const std::vector<uint8_t>& input_sarc_or_zst,
                      const std::map<std::string, SarcFilePatch>& file_patches,
                      std::vector<uint8_t>& output_sarc_or_zst,
                      std::string* err = nullptr,
                      std::vector<std::string>* notes = nullptr,
                      const std::string& vpath_label = {});

}  // namespace fefw_foundation
