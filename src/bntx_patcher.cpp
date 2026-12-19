// SPDX-License-Identifier: MIT
// FEFW RuntimePatcher — In-Memory SARC.zst + BNTX Texture Cloner & Patricia Trie Builder
#include "fefw_foundation/bntx_patcher.h"
#include "fefw_foundation/msbt_patcher.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <map>

namespace fefw_foundation {
namespace {

uint16_t u16_le(const uint8_t* p) {
    uint16_t v = 0;
    std::memcpy(&v, p, 2);
    return v;
}
uint32_t u32_le(const uint8_t* p) {
    uint32_t v = 0;
    std::memcpy(&v, p, 4);
    return v;
}
int32_t s32_le(const uint8_t* p) {
    int32_t v = 0;
    std::memcpy(&v, p, 4);
    return v;
}
uint64_t u64_le(const uint8_t* p) {
    uint64_t v = 0;
    std::memcpy(&v, p, 8);
    return v;
}
int64_t s64_le(const uint8_t* p) {
    int64_t v = 0;
    std::memcpy(&v, p, 8);
    return v;
}

void put_u16(std::vector<uint8_t>& b, uint16_t v) {
    uint8_t t[2];
    std::memcpy(t, &v, 2);
    b.insert(b.end(), t, t + 2);
}
void put_u32(std::vector<uint8_t>& b, uint32_t v) {
    uint8_t t[4];
    std::memcpy(t, &v, 4);
    b.insert(b.end(), t, t + 4);
}
void put_s32(std::vector<uint8_t>& b, int32_t v) {
    uint8_t t[4];
    std::memcpy(t, &v, 4);
    b.insert(b.end(), t, t + 4);
}
void put_u64(std::vector<uint8_t>& b, uint64_t v) {
    uint8_t t[8];
    std::memcpy(t, &v, 8);
    b.insert(b.end(), t, t + 8);
}
void put_s64(std::vector<uint8_t>& b, int64_t v) {
    uint8_t t[8];
    std::memcpy(t, &v, 8);
    b.insert(b.end(), t, t + 8);
}

int64_t round_up(int64_t x, int64_t y) {
    if (y <= 1) return x;
    return ((x - 1) | (y - 1)) + 1;
}

// Byte offset of (x_bytes, y) in a block-linear (swizzled) Switch 2 texture.
// A GOB is 64 bytes x 8 rows (512 bytes); inside it the address bits are, from low to high,
// x[3:0] y[0] y[1] x[4] y[2] x[5]. GOBs stack (1 << block_height_log2) high into blocks, and blocks fill the
// surface left to right, then top to bottom.
int block_linear_offset(int x_bytes, int y, int row_bytes, int block_height_log2) {
    const int block_rows = 8 << block_height_log2;
    const int block_bytes = 512 << block_height_log2;
    const int blocks_across = (row_bytes + 63) / 64;
    const int block = (y / block_rows) * blocks_across + x_bytes / 64;
    const int gob = (y % block_rows) / 8;
    const int in_gob = (x_bytes & 15) | (y & 1) << 4 | ((y >> 1) & 1) << 5 | ((x_bytes >> 4) & 1) << 6 |
                       ((y >> 2) & 1) << 7 | ((x_bytes >> 5) & 1) << 8;
    return block * block_bytes + gob * 512 + in_gob;
}

// ============================================================================
// ResDict (Patricia trie) builder. Algorithm from BfresLibrary's ResDictUpdate.cs (MIT, see
// THIRD_PARTY_NOTICES.md).
// ============================================================================
struct BigBits {
    // Represents big-endian UTF-8 string bits as a vector of bits from LSB (bit 0) to MSB.
    // In the reference implementation:
    //   string bits = string.Join("", encoding.GetBytes(text).Select(n => Convert.ToString(n, 2).PadLeft(8, '0')));
    //   BigInteger data = bits.Aggregate(new BigInteger(), (b, c) => b * 2 + c - '0');
    // That means the last bit of the last byte is bit 0 (LSB), and the highest bit of the first byte is the MSB!
    std::vector<uint8_t> bytes_be;  // UTF-8 bytes in original order

    static BigBits from_utf8(const std::string& s) {
        BigBits b;
        b.bytes_be.assign(s.begin(), s.end());
        return b;
    }

    int bit_length() const {
        if (bytes_be.empty()) return 1;
        // Find first non-zero byte
        size_t first_nz = 0;
        while (first_nz < bytes_be.size() && bytes_be[first_nz] == 0) first_nz++;
        if (first_nz == bytes_be.size()) return 1;
        uint8_t top = bytes_be[first_nz];
        int top_bits = 0;
        while (top > 0) {
            top >>= 1;
            top_bits++;
        }
        return static_cast<int>((bytes_be.size() - 1 - first_nz) * 8 + top_bits);
    }

    int get_bit(int b) const {
        if (b < 0) return 0;
        size_t byte_from_end = static_cast<size_t>(b / 8);
        if (byte_from_end >= bytes_be.size()) return 0;
        uint8_t byte_val = bytes_be[bytes_be.size() - 1 - byte_from_end];
        return (byte_val >> (b % 8)) & 1;
    }

    int first_1bit() const {
        int bl = bit_length();
        for (int i = 0; i < bl; i++) {
            if (get_bit(i) == 1) return i;
        }
        return 0;
    }

    static int bit_mismatch(const BigBits& a, const BigBits& b) {
        int m = std::max(a.bit_length(), b.bit_length());
        for (int i = 0; i < m; i++) {
            if (a.get_bit(i) != b.get_bit(i)) return i;
        }
        return -1;
    }

    bool operator<(const BigBits& o) const {
        if (bytes_be.size() != o.bytes_be.size()) return bytes_be.size() < o.bytes_be.size();
        return bytes_be < o.bytes_be;
    }
    bool operator==(const BigBits& o) const {
        return bytes_be == o.bytes_be;
    }
};

struct DictNodeOut {
    uint32_t reference = 0xFFFFFFFFu;
    uint16_t left = 0;
    uint16_t right = 0;
    std::string key;
};

std::vector<DictNodeOut> build_res_dict(const std::vector<std::string>& keys) {
    struct TrieNode {
        int child[2] = {0, 0};
        int parent = 0;
        int bit_inx = -1;
        BigBits data;
        std::string key;
    };

    std::vector<TrieNode> pool;
    pool.reserve(keys.size() + 1);

    // Node 0 = root
    TrieNode root;
    root.child[0] = 0;
    root.child[1] = 0;
    root.parent = 0;
    root.bit_inx = -1;
    pool.push_back(root);

    auto search = [&](const BigBits& data, bool prev) -> int {
        if (pool[0].child[0] == 0) return 0;
        int node = pool[0].child[0];
        int prev_node = node;
        while (true) {
            prev_node = node;
            int dir = data.get_bit(pool[node].bit_inx);
            node = pool[node].child[dir];
            if (pool[node].bit_inx <= pool[prev_node].bit_inx) break;
        }
        return prev ? prev_node : node;
    };

    for (const auto& k : keys) {
        BigBits data = BigBits::from_utf8(k);
        int current = search(data, true);
        int bit_idx = BigBits::bit_mismatch(pool[current].data, data);

        while (bit_idx < pool[pool[current].parent].bit_inx) {
            current = pool[current].parent;
        }

        int new_idx = static_cast<int>(pool.size());
        TrieNode new_node;
        new_node.child[0] = new_idx;
        new_node.child[1] = new_idx;
        new_node.data = data;
        new_node.key = k;

        if (bit_idx < pool[current].bit_inx) {
            new_node.bit_inx = bit_idx;
            new_node.parent = pool[current].parent;
            new_node.child[data.get_bit(bit_idx) ^ 1] = current;
            int p = pool[current].parent;
            pool[p].child[data.get_bit(pool[p].bit_inx)] = new_idx;
            pool[current].parent = new_idx;
            pool.push_back(std::move(new_node));
        } else if (bit_idx > pool[current].bit_inx) {
            new_node.bit_inx = bit_idx;
            new_node.parent = current;
            if (pool[current].data.get_bit(bit_idx) == (data.get_bit(bit_idx) ^ 1)) {
                new_node.child[data.get_bit(bit_idx) ^ 1] = current;
            } else {
                new_node.child[data.get_bit(bit_idx) ^ 1] = 0;
            }
            pool[current].child[data.get_bit(pool[current].bit_inx)] = new_idx;
            pool.push_back(std::move(new_node));
        } else {
            int new_bit_idx = data.first_1bit();
            int c_next = pool[current].child[data.get_bit(bit_idx)];
            if (c_next != 0) {
                new_bit_idx = BigBits::bit_mismatch(pool[c_next].data, data);
            }
            new_node.bit_inx = new_bit_idx;
            new_node.parent = current;
            new_node.child[data.get_bit(new_bit_idx) ^ 1] = c_next;
            pool[current].child[data.get_bit(bit_idx)] = new_idx;
            pool.push_back(std::move(new_node));
        }
    }

    std::vector<DictNodeOut> out(pool.size());
    for (size_t i = 0; i < pool.size(); i++) {
        const auto& n = pool[i];
        int byte_idx = n.bit_inx / 8;
        int compact_bit = (byte_idx << 3) | (n.bit_inx - 8 * byte_idx);
        out[i].reference = static_cast<uint32_t>(compact_bit);
        out[i].left = static_cast<uint16_t>(n.child[0]);
        out[i].right = static_cast<uint16_t>(n.child[1]);
        out[i].key = (i == 0) ? "" : n.key;
    }
    return out;
}

// ============================================================================
// BNTX container structures (layout as documented by BNTX Editor, see THIRD_PARTY_NOTICES.md)
// ============================================================================
struct BntxTexture {
    uint8_t flags = 0;
    uint8_t dim = 0;
    uint16_t tile_mode = 0;
    uint16_t swizzle = 0;
    uint16_t num_mips = 1;
    uint16_t num_samples = 1;
    uint32_t format = 0;
    uint32_t access_flags = 0;
    int32_t width = 0;
    int32_t height = 0;
    int32_t depth = 1;
    uint32_t array_length = 1;
    uint32_t texture_layout = 0;
    uint32_t texture_layout2 = 0;
    uint32_t image_size = 0;
    uint32_t alignment = 512;
    uint32_t comp_sel = 0;
    uint8_t img_dim = 0;
    int64_t name_addr = 0;
    int64_t parent_addr = 0;
    int64_t ptrs_addr = 0;
    int64_t user_data_addr = 0;
    int64_t tex_ptr = 0;
    int64_t tex_view_ptr = 0;
    int64_t desc_slot_data_addr = 0;
    int64_t user_dict_addr = 0;

    int name_idx = -1;
    std::string name;
    int64_t pos = 0;
    std::vector<int64_t> mip_offsets;
    std::vector<uint8_t> data;

    void load(const uint8_t* buf, size_t pos_in) {
        pos = static_cast<int64_t>(pos_in);
        // Format: '2B4H2x2I3i3I20x3IB3x8q' (total 0x90 = 144 bytes)
        flags = buf[pos_in + 0];
        dim = buf[pos_in + 1];
        tile_mode = u16_le(buf + pos_in + 2);
        swizzle = u16_le(buf + pos_in + 4);
        num_mips = u16_le(buf + pos_in + 6);
        num_samples = u16_le(buf + pos_in + 8);
        // 2x padding at +10..12
        format = u32_le(buf + pos_in + 12);
        access_flags = u32_le(buf + pos_in + 16);
        width = s32_le(buf + pos_in + 20);
        height = s32_le(buf + pos_in + 24);
        depth = s32_le(buf + pos_in + 28);
        array_length = u32_le(buf + pos_in + 32);
        texture_layout = u32_le(buf + pos_in + 36);
        texture_layout2 = u32_le(buf + pos_in + 40);
        // 20x padding at +44..64
        image_size = u32_le(buf + pos_in + 64);
        alignment = u32_le(buf + pos_in + 68);
        comp_sel = u32_le(buf + pos_in + 72);
        img_dim = buf[pos_in + 76];
        // 3x padding at +77..80
        name_addr = s64_le(buf + pos_in + 80);
        parent_addr = s64_le(buf + pos_in + 88);
        ptrs_addr = s64_le(buf + pos_in + 96);
        user_data_addr = s64_le(buf + pos_in + 104);
        tex_ptr = s64_le(buf + pos_in + 112);
        tex_view_ptr = s64_le(buf + pos_in + 120);
        desc_slot_data_addr = s64_le(buf + pos_in + 128);
        user_dict_addr = s64_le(buf + pos_in + 136);

        int64_t first_mip = s64_le(buf + static_cast<size_t>(ptrs_addr));
        mip_offsets.assign(1, 0);
        for (int i = 1; i < num_mips; i++) {
            mip_offsets.push_back(s64_le(buf + static_cast<size_t>(ptrs_addr + 8 * i)) - first_mip);
        }
        data.assign(buf + static_cast<size_t>(first_mip), buf + static_cast<size_t>(first_mip + image_size));
    }

    std::vector<uint8_t> save() const {
        std::vector<uint8_t> out;
        out.reserve(144);
        out.push_back(flags);
        out.push_back(dim);
        put_u16(out, tile_mode);
        put_u16(out, swizzle);
        put_u16(out, num_mips);
        put_u16(out, num_samples);
        put_u16(out, 0);  // 2x
        put_u32(out, format);
        put_u32(out, access_flags);
        put_s32(out, width);
        put_s32(out, height);
        put_s32(out, depth);
        put_u32(out, array_length);
        put_u32(out, texture_layout);
        put_u32(out, texture_layout2);
        out.insert(out.end(), 20, 0);  // 20x
        put_u32(out, image_size);
        put_u32(out, alignment);
        put_u32(out, comp_sel);
        out.push_back(img_dim);
        out.insert(out.end(), 3, 0);  // 3x
        put_s64(out, name_addr);
        put_s64(out, parent_addr);
        put_s64(out, ptrs_addr);
        put_s64(out, user_data_addr);
        put_s64(out, tex_ptr);
        put_s64(out, tex_view_ptr);
        put_s64(out, desc_slot_data_addr);
        put_s64(out, user_dict_addr);
        return out;
    }
};

struct RelocEntry {
    uint32_t pos = 0;
    uint16_t struct_count = 0;
    uint8_t offset_count = 0;
    uint8_t padding_count = 0;
};

struct RelocBlock {
    uint64_t base_ptr = 0;
    uint32_t pos = 0;
    uint32_t size = 0;
    int32_t entry_idx = 0;
    int32_t entry_count = 0;
};

std::vector<uint8_t> build_sarc(const std::vector<uint8_t>& bntx_bytes) {
    const char fn[] = "timg/__Combined.bntx";
    uint32_t data_offset = 0x1000;
    uint32_t file_size = data_offset + static_cast<uint32_t>(bntx_bytes.size());

    std::vector<uint8_t> out;
    out.reserve(file_size);
    // SARC header (0x14 bytes)
    out.insert(out.end(), {'S', 'A', 'R', 'C'});
    put_u16(out, 0x14);
    put_u16(out, 0xFEFF);
    put_u32(out, file_size);
    put_u32(out, data_offset);
    put_u16(out, 0x0100);
    put_u16(out, 0x0000);

    // SFAT header (0x0C bytes)
    out.insert(out.end(), {'S', 'F', 'A', 'T'});
    put_u16(out, 0x0C);
    put_u16(out, 1);
    put_u32(out, 0x65);

    // SFAT node (0x10 bytes)
    put_u32(out, 0xc3525d09u);
    put_u32(out, 0x01000000u);
    put_u32(out, 0u);
    put_u32(out, static_cast<uint32_t>(bntx_bytes.size()));

    // SFNT header (0x08 bytes)
    out.insert(out.end(), {'S', 'F', 'N', 'T'});
    put_u16(out, 0x08);
    put_u16(out, 0x00);

    out.insert(out.end(), fn, fn + sizeof(fn));  // includes null terminator
    if (out.size() < data_offset) {
        out.resize(data_offset, 0);
    }
    out.insert(out.end(), bntx_bytes.begin(), bntx_bytes.end());
    return out;
}

struct StrEntry {
    int64_t pos = 0;
    std::string str;
};

struct ParsedBntx {
    char target[4] = {'N', 'X', ' ', ' '};
    std::vector<StrEntry> str_entries;
    int header_name_idx = -1;
    std::vector<BntxTexture> textures;

    int find_str_idx_by_pos(int64_t p) const {
        for (size_t i = 0; i < str_entries.size(); i++) {
            if (str_entries[i].pos == p) return static_cast<int>(i);
        }
        return -1;
    }

    int find_str_idx_by_val(const std::string& s) const {
        for (size_t i = 0; i < str_entries.size(); i++) {
            if (str_entries[i].str == s) return static_cast<int>(i);
        }
        return -1;
    }
};

bool is_zstd_magic(const std::vector<uint8_t>& buf) {
    return buf.size() >= 4 && buf[0] == 0x28 && buf[1] == 0xB5 && buf[2] == 0x2F && buf[3] == 0xFD;
}

bool parse_bntx_raw(const uint8_t* bntx, size_t bntx_len, ParsedBntx& out, std::string* err) {
    if (bntx_len < 64 || std::memcmp(bntx, "BNTX\0\0\0\0", 8) != 0) {
        if (err) *err = "Invalid BNTX magic";
        return false;
    }

    uint32_t file_name_addr = u32_le(bntx + 16);
    uint16_t first_blk_addr = u16_le(bntx + 22);

    std::memcpy(out.target, bntx + 32, 4);
    uint32_t tex_count = u32_le(bntx + 36);
    int64_t info_ptrs_addr = s64_le(bntx + 40);

    int64_t str_tbl_pos = static_cast<int64_t>(first_blk_addr) + 16;
    if (str_tbl_pos < 0 || static_cast<size_t>(str_tbl_pos + 8) > bntx_len) {
        if (err) *err = "Invalid BNTX string table offset";
        return false;
    }
    uint32_t str_count = u32_le(bntx + static_cast<size_t>(str_tbl_pos));
    out.str_entries.clear();
    out.str_entries.reserve(str_count);
    int64_t cur_str_pos = str_tbl_pos + 8;
    for (uint32_t i = 0; i < str_count; i++) {
        if (cur_str_pos < 0 || static_cast<size_t>(cur_str_pos + 2) > bntx_len) {
            if (err) *err = "Truncated BNTX string table";
            return false;
        }
        uint16_t slen = u16_le(bntx + static_cast<size_t>(cur_str_pos));
        if (static_cast<size_t>(cur_str_pos + 2 + slen) > bntx_len) {
            if (err) *err = "Truncated BNTX string entry";
            return false;
        }
        std::string s(reinterpret_cast<const char*>(bntx + static_cast<size_t>(cur_str_pos + 2)), slen);
        out.str_entries.push_back({cur_str_pos, std::move(s)});
        cur_str_pos += slen + 3;
        cur_str_pos = ((cur_str_pos - 1) | 1) + 1;
    }

    auto resolve_str_idx = [&](int64_t pos) -> int {
        int idx = out.find_str_idx_by_pos(pos);
        if (idx >= 0) return idx;
        // Fallback for string tables with internal alignment padding between entries:
        // read the length-prefixed NUL-terminated string directly from its referenced offset.
        if (pos < 0 || static_cast<size_t>(pos + 3) > bntx_len) return -1;
        uint16_t slen = u16_le(bntx + static_cast<size_t>(pos));
        if (static_cast<size_t>(pos + 2 + slen + 1) > bntx_len) return -1;
        if (bntx[static_cast<size_t>(pos + 2 + slen)] != 0) return -1;
        std::string s(reinterpret_cast<const char*>(bntx + static_cast<size_t>(pos + 2)), slen);
        out.str_entries.push_back({pos, std::move(s)});
        return static_cast<int>(out.str_entries.size() - 1);
    };

    out.header_name_idx = resolve_str_idx(static_cast<int64_t>(file_name_addr) - 2);

    out.textures.resize(tex_count);
    for (uint32_t i = 0; i < tex_count; i++) {
        if (info_ptrs_addr < 0 || static_cast<size_t>(info_ptrs_addr + 8 * (i + 1)) > bntx_len) {
            if (err) *err = "Truncated BNTX texture pointer table";
            return false;
        }
        int64_t tpos = s64_le(bntx + static_cast<size_t>(info_ptrs_addr + 8 * i));
        if (tpos < 0 || static_cast<size_t>(tpos + 16 + 144) > bntx_len) {
            if (err) *err = "Truncated BNTX BRTI header";
            return false;
        }
        out.textures[i].load(bntx, static_cast<size_t>(tpos + 16));
        out.textures[i].name_idx = resolve_str_idx(out.textures[i].name_addr);
        if (out.textures[i].name_idx >= 0) {
            out.textures[i].name = out.str_entries[static_cast<size_t>(out.textures[i].name_idx)].str;
        }
    }
    return true;
}

std::vector<uint8_t> serialize_bntx_raw(ParsedBntx& doc) {
    auto& str_entries = doc.str_entries;
    auto& textures = doc.textures;

    // Rebuild Patricia trie dictionary
    std::vector<std::string> all_keys;
    all_keys.reserve(textures.size());
    for (const auto& t : textures) all_keys.push_back(t.name);
    std::vector<DictNodeOut> dict_nodes = build_res_dict(all_keys);

    uint32_t total_tex = static_cast<uint32_t>(textures.size());
    std::vector<RelocEntry> reloc_entries;
    reloc_entries.push_back({0x28, 2, 1, 1});
    reloc_entries.push_back({0x40, 1, 1, 0});

    uint32_t rpos = 0x198;
    uint32_t rcount = total_tex;
    while (rcount > 0) {
        uint8_t step = static_cast<uint8_t>(std::min<uint32_t>(rcount, 0xFF));
        reloc_entries.push_back({rpos, 1, step, 0});
        rpos += step * 8;
        rcount -= step;
    }

    uint8_t align_shift =
        (std::memcmp(doc.target, "NX  ", 4) == 0 || std::memcmp(doc.target, "Ounc", 4) == 0) ? 0x0C : 3;
    int64_t new_str_tbl_pos = 0x198 + 8 * static_cast<int64_t>(total_tex) + 16;

    std::vector<uint8_t> str_tbl_bytes;
    put_u32(str_tbl_bytes, static_cast<uint32_t>(str_entries.size()));
    put_u32(str_tbl_bytes, 0);
    int64_t entries_cursor = new_str_tbl_pos + 8;
    for (auto& se : str_entries) {
        se.pos = entries_cursor;
        uint16_t slen = static_cast<uint16_t>(se.str.size());
        put_u16(str_tbl_bytes, slen);
        str_tbl_bytes.insert(str_tbl_bytes.end(), se.str.begin(), se.str.end());
        str_tbl_bytes.push_back(0);
        entries_cursor += slen + 3;
        int64_t aligned_cursor = ((entries_cursor - 1) | 1) + 1;
        if (aligned_cursor > entries_cursor) {
            str_tbl_bytes.insert(str_tbl_bytes.end(), static_cast<size_t>(aligned_cursor - entries_cursor), 0);
            entries_cursor = aligned_cursor;
        }
    }

    auto get_pos_from_idx = [&](int idx) -> int64_t {
        if (idx < 0) return new_str_tbl_pos + 4;
        return str_entries[static_cast<size_t>(idx)].pos;
    };

    uint32_t new_file_name_addr = static_cast<uint32_t>(get_pos_from_idx(doc.header_name_idx) + 2);
    uint16_t new_first_blk_addr = static_cast<uint16_t>(new_str_tbl_pos - 16);

    int64_t dict_unaligned_pos = new_str_tbl_pos + static_cast<int64_t>(str_tbl_bytes.size());
    int64_t dict_pos = round_up(dict_unaligned_pos, 8);
    std::vector<uint8_t> tex_name_dict_bytes(static_cast<size_t>(dict_pos - dict_unaligned_pos), 0);
    tex_name_dict_bytes.insert(tex_name_dict_bytes.end(), {'_', 'D', 'I', 'C'});
    put_u32(tex_name_dict_bytes, total_tex);
    for (size_t i = 0; i < dict_nodes.size(); i++) {
        put_u32(tex_name_dict_bytes, dict_nodes[i].reference);
        put_u16(tex_name_dict_bytes, dict_nodes[i].left);
        put_u16(tex_name_dict_bytes, dict_nodes[i].right);
        int s_idx = (i == 0) ? -1 : doc.find_str_idx_by_val(dict_nodes[i].key);
        put_s64(tex_name_dict_bytes, get_pos_from_idx(s_idx));
    }

    // Each _DIC node is 16 bytes: {u32 ref, u16 left, u16 right, s64 key_ptr}.
    // Starting at node 0's key_ptr (dict_pos + 16), each node has 1 pointer + 1 8-byte pad.
    rpos = static_cast<uint32_t>(dict_pos + 16);
    rcount = total_tex + 1;
    while (rcount > 0) {
        uint16_t step = static_cast<uint16_t>(std::min<uint32_t>(rcount, 0xFFFFu));
        reloc_entries.push_back({rpos, step, 1, 1});
        rpos += static_cast<uint32_t>(step) * 16u;
        rcount -= step;
    }

    uint32_t str_blk_size = static_cast<uint32_t>(str_tbl_bytes.size() + tex_name_dict_bytes.size() + 16);
    std::vector<uint8_t> str_tbl_hdr_bytes;
    str_tbl_hdr_bytes.insert(str_tbl_hdr_bytes.end(), {'_', 'S', 'T', 'R'});
    put_u32(str_tbl_hdr_bytes, str_blk_size);
    put_u32(str_tbl_hdr_bytes, str_blk_size);
    put_u32(str_tbl_hdr_bytes, 0);

    int64_t info_blks_pos = new_str_tbl_pos - 16 + str_blk_size;
    std::vector<uint8_t> info_blks;

    int64_t data_blk_pos = info_blks_pos + 16;
    for (uint32_t i = 0; i < total_tex; i++) {
        data_blk_pos += 0x2A0 + 8 * textures[i].num_mips;
    }

    uint32_t block0_size = static_cast<uint32_t>(data_blk_pos - 16);
    int64_t data_alignment = 1LL << align_shift;
    int64_t aligned_data_blk_pos = round_up(data_blk_pos, data_alignment);
    size_t data_blk_align_len = static_cast<size_t>(aligned_data_blk_pos - data_blk_pos);
    data_blk_pos = aligned_data_blk_pos;
    int64_t container_data_blk_addr = data_blk_pos - 16;

    std::vector<uint8_t> data_blk_body;
    for (uint32_t i = 0; i < total_tex; i++) {
        auto& tex = textures[i];
        tex.pos = info_blks_pos + static_cast<int64_t>(info_blks.size()) + 16;
        tex.name_addr = get_pos_from_idx(tex.name_idx);
        tex.parent_addr = 0x20;
        tex.ptrs_addr = tex.pos + 0x290;
        tex.user_data_addr = 0;
        tex.tex_ptr = tex.pos + 0x90;
        tex.tex_view_ptr = tex.pos + 0x190;
        tex.desc_slot_data_addr = 0;
        tex.user_dict_addr = 0;

        reloc_entries.push_back({static_cast<uint32_t>(tex.pos + 0x50), 1, 3, 0});
        reloc_entries.push_back({static_cast<uint32_t>(tex.pos + 0x70), 1, 2, 0});

        uint32_t brti_size = 0x2A0 + 8 * tex.num_mips;
        if (i == total_tex - 1) {
            brti_size += static_cast<uint32_t>(data_blk_align_len);
        }
        info_blks.insert(info_blks.end(), {'B', 'R', 'T', 'I'});
        put_u32(info_blks, brti_size);
        put_u32(info_blks, brti_size);
        put_u32(info_blks, 0);

        auto saved_tex = tex.save();
        info_blks.insert(info_blks.end(), saved_tex.begin(), saved_tex.end());
        info_blks.insert(info_blks.end(), 0x200, 0);

        int64_t cur_data_pos = data_blk_pos + static_cast<int64_t>(data_blk_body.size());
        int64_t aligned_tex_data_pos = round_up(cur_data_pos, tex.alignment);
        if (aligned_tex_data_pos > cur_data_pos) {
            data_blk_body.insert(data_blk_body.end(), static_cast<size_t>(aligned_tex_data_pos - cur_data_pos), 0);
            cur_data_pos = aligned_tex_data_pos;
        }

        for (int64_t m_off : tex.mip_offsets) {
            put_s64(info_blks, cur_data_pos + m_off);
        }
        data_blk_body.insert(data_blk_body.end(), tex.data.begin(), tex.data.end());
    }

    int64_t unaligned_reloc_addr = data_blk_pos + static_cast<int64_t>(data_blk_body.size());
    int64_t reloc_addr = round_up(unaligned_reloc_addr, data_alignment);
    if (reloc_addr > unaligned_reloc_addr) {
        data_blk_body.insert(data_blk_body.end(), static_cast<size_t>(reloc_addr - unaligned_reloc_addr), 0);
    }

    uint32_t brtd_block_size = static_cast<uint32_t>(data_blk_body.size() + 16);
    std::vector<uint8_t> data_blk;
    data_blk.insert(data_blk.end(), data_blk_align_len, 0);
    data_blk.insert(data_blk.end(), {'B', 'R', 'T', 'D'});
    put_u32(data_blk, 0);
    put_u32(data_blk, brtd_block_size);
    put_u32(data_blk, 0);
    data_blk.insert(data_blk.end(), data_blk_body.begin(), data_blk_body.end());

    int32_t blk0_entry_count = static_cast<int32_t>(reloc_entries.size());
    reloc_entries.push_back({0x30, 1, 1, 0});
    for (const auto& tex : textures) {
        rpos = static_cast<uint32_t>(tex.pos + 0x290);
        rcount = tex.num_mips;
        while (rcount > 0) {
            uint8_t step = static_cast<uint8_t>(std::min<uint32_t>(rcount, 0xFF));
            reloc_entries.push_back({rpos, 1, step, 0});
            rpos += step * 8;
            rcount -= step;
        }
    }
    int32_t blk1_entry_count = static_cast<int32_t>(reloc_entries.size()) - blk0_entry_count;

    std::vector<uint8_t> reloc_tbl_bytes;
    reloc_tbl_bytes.insert(reloc_tbl_bytes.end(), {'_', 'R', 'L', 'T'});
    put_u32(reloc_tbl_bytes, static_cast<uint32_t>(reloc_addr));
    put_u32(reloc_tbl_bytes, 2);
    put_u32(reloc_tbl_bytes, 0);

    // Block 0
    put_u64(reloc_tbl_bytes, 0);
    put_u32(reloc_tbl_bytes, 0);
    put_u32(reloc_tbl_bytes, block0_size);
    put_s32(reloc_tbl_bytes, 0);
    put_s32(reloc_tbl_bytes, blk0_entry_count);

    // Block 1
    put_u64(reloc_tbl_bytes, 0);
    put_u32(reloc_tbl_bytes, static_cast<uint32_t>(container_data_blk_addr));
    put_u32(reloc_tbl_bytes, brtd_block_size);
    put_s32(reloc_tbl_bytes, blk0_entry_count);
    put_s32(reloc_tbl_bytes, blk1_entry_count);

    for (const auto& re : reloc_entries) {
        put_u32(reloc_tbl_bytes, re.pos);
        put_u16(reloc_tbl_bytes, re.struct_count);
        reloc_tbl_bytes.push_back(re.offset_count);
        reloc_tbl_bytes.push_back(re.padding_count);
    }

    // Assemble fileData (TexContainer + 0x140 zero pad + infoPtrs + blocks)
    std::vector<uint8_t> file_data;
    file_data.insert(file_data.end(), doc.target, doc.target + 4);
    put_u32(file_data, total_tex);
    put_s64(file_data, 0x198);
    put_s64(file_data, container_data_blk_addr);
    put_s64(file_data, dict_pos);
    put_s64(file_data, 0x58);
    put_s64(file_data, 0);
    put_u32(file_data, 0);
    put_u32(file_data, 0);  // 4x

    file_data.insert(file_data.end(), 0x140, 0);
    for (uint32_t i = 0; i < total_tex; i++) {
        put_s64(file_data, textures[i].pos - 16);
    }
    file_data.insert(file_data.end(), str_tbl_hdr_bytes.begin(), str_tbl_hdr_bytes.end());
    file_data.insert(file_data.end(), str_tbl_bytes.begin(), str_tbl_bytes.end());
    file_data.insert(file_data.end(), tex_name_dict_bytes.begin(), tex_name_dict_bytes.end());
    file_data.insert(file_data.end(), info_blks.begin(), info_blks.end());
    file_data.insert(file_data.end(), data_blk.begin(), data_blk.end());
    file_data.insert(file_data.end(), reloc_tbl_bytes.begin(), reloc_tbl_bytes.end());

    uint32_t total_bntx_size = static_cast<uint32_t>(file_data.size() + 32);
    std::vector<uint8_t> final_bntx;
    final_bntx.reserve(total_bntx_size);
    final_bntx.insert(final_bntx.end(), {'B', 'N', 'T', 'X', 0, 0, 0, 0});
    put_u32(final_bntx, 0x40101);
    put_u16(final_bntx, 0xFEFF);
    final_bntx.push_back(align_shift);
    final_bntx.push_back(0x40);
    put_u32(final_bntx, new_file_name_addr);
    put_u16(final_bntx, 0);
    put_u16(final_bntx, new_first_blk_addr);
    put_u32(final_bntx, static_cast<uint32_t>(reloc_addr));
    put_u32(final_bntx, total_bntx_size);
    final_bntx.insert(final_bntx.end(), file_data.begin(), file_data.end());
    return final_bntx;
}

}  // namespace

std::vector<uint8_t> swizzle_rgba_switch2(const uint8_t* linear_rgba, int width, int height, int block_height_log2) {
    if (!linear_rgba || width <= 0 || height <= 0) return {};
    int bh = std::max(0, std::min(block_height_log2, 5));
    const int bpp = 4;
    const int row_bytes = width * bpp;
    const int block_rows = 8 << bh;
    const int block_bytes = 512 << bh;
    const int blocks_across = (row_bytes + 63) / 64;
    const int blocks_down = (height + block_rows - 1) / block_rows;
    const size_t total_size = static_cast<size_t>(blocks_across) * static_cast<size_t>(blocks_down) *
                              static_cast<size_t>(block_bytes);
    std::vector<uint8_t> swizzled(total_size, 0);
    for (int y = 0; y < height; y++) {
        for (int x = 0; x < width; x++) {
            int addr = block_linear_offset(x * bpp, y, row_bytes, bh);
            int src_off = (y * width + x) * bpp;
            if (addr >= 0 && static_cast<size_t>(addr + bpp) <= swizzled.size()) {
                std::memcpy(swizzled.data() + addr, linear_rgba + src_off, static_cast<size_t>(bpp));
            }
        }
    }
    return swizzled;
}

std::vector<uint8_t> swizzle_bc7_switch2(const uint8_t* linear_bc7, int width, int height, int block_height_log2) {
    if (!linear_bc7 || width <= 0 || height <= 0) return {};
    int bh_log2 = std::max(0, std::min(block_height_log2, 5));
    const int bw = (width + 3) / 4;
    const int bh = (height + 3) / 4;
    const int row_bytes = bw * 16;
    const int block_rows = 8 << bh_log2;
    const int block_bytes = 512 << bh_log2;
    const int blocks_across = (row_bytes + 63) / 64;
    const int blocks_down = (bh + block_rows - 1) / block_rows;
    const size_t total_size = static_cast<size_t>(blocks_across) * static_cast<size_t>(blocks_down) *
                              static_cast<size_t>(block_bytes);
    std::vector<uint8_t> swizzled(total_size, 0);
    for (int by = 0; by < bh; by++) {
        for (int bx = 0; bx < bw; bx++) {
            int off = block_linear_offset(bx * 16, by, row_bytes, bh_log2);
            int src_off = (by * bw + bx) * 16;
            if (off >= 0 && static_cast<size_t>(off + 16) <= swizzled.size()) {
                std::memcpy(swizzled.data() + off, linear_bc7 + src_off, 16);
            }
        }
    }
    return swizzled;
}

namespace {

bool apply_pixel_payload(BntxTexture& target, const BntxTexturePatch& patch, std::string* err) {
    if (patch.custom_swizzled_data.empty()) return true;

    int bh_log2 = (patch.block_height_log2 >= 0) ? (patch.block_height_log2 & 7)
                                                 : static_cast<int>(target.texture_layout & 7u);
    if (patch.linear_format != BntxLinearFormat::kNone) {
        int w = (patch.width > 0) ? patch.width : target.width;
        int h = (patch.height > 0) ? patch.height : target.height;
        if (w <= 0 || h <= 0 || w > 16384 || h > 16384) {
            if (err) *err = "Invalid linear texture dimensions for '" + target.name + "'";
            return false;
        }
        std::vector<uint8_t> swizzled;
        if (patch.linear_format == BntxLinearFormat::kRgba8) {
            size_t expected = static_cast<size_t>(w) * static_cast<size_t>(h) * 4u;
            if (patch.custom_swizzled_data.size() != expected) {
                if (err) *err = "RGBA8 linear byte size mismatch for '" + target.name + "'";
                return false;
            }
            swizzled = swizzle_rgba_switch2(patch.custom_swizzled_data.data(), w, h, bh_log2);
            if ((target.format >> 8) != 0x0Bu) target.format = 0x0B01u;
        } else {
            size_t bw = static_cast<size_t>((w + 3) / 4);
            size_t bh = static_cast<size_t>((h + 3) / 4);
            size_t expected = bw * bh * 16u;
            if (patch.custom_swizzled_data.size() != expected) {
                if (err) *err = "BC7 linear byte size mismatch for '" + target.name + "'";
                return false;
            }
            swizzled = swizzle_bc7_switch2(patch.custom_swizzled_data.data(), w, h, bh_log2);
            if ((target.format >> 8) != 0x20u) target.format = 0x2001u;
        }
        target.width = w;
        target.height = h;
        target.texture_layout = (target.texture_layout & ~7u) | static_cast<uint32_t>(bh_log2 & 7);
        target.data = std::move(swizzled);
    } else {
        if (patch.width > 0) target.width = patch.width;
        if (patch.height > 0) target.height = patch.height;
        if (patch.block_height_log2 >= 0) {
            target.texture_layout = (target.texture_layout & ~7u) | static_cast<uint32_t>(bh_log2 & 7);
        }
        target.data = patch.custom_swizzled_data;
    }

    // Replacing a texture's pixel buffer with single-mip data must collapse multi-mip metadata so
    // mip_offsets[1..N-1] never point past the new image buffer on GPU.
    target.num_mips = 1;
    target.mip_offsets.assign(1, 0);
    target.image_size = static_cast<uint32_t>(target.data.size());
    return true;
}

bool apply_texture_patches_to_doc(ParsedBntx& doc,
                                  const std::vector<BntxTexturePatch>& patches,
                                  std::string* err) {
    for (const auto& patch : patches) {
        auto it_existing = doc.textures.end();
        if ((patch.new_name == "*" || patch.new_name.empty()) && doc.textures.size() == 1) {
            it_existing = doc.textures.begin();
        } else if (!patch.new_name.empty()) {
            it_existing = std::find_if(doc.textures.begin(), doc.textures.end(),
                                       [&](const BntxTexture& t) { return t.name == patch.new_name; });
        }
        if (it_existing != doc.textures.end()) {
            if (!apply_pixel_payload(*it_existing, patch, err)) return false;
            continue;
        }

        if (patch.clone_from_name.empty()) {
            if (err) *err = "Target texture '" + patch.new_name + "' not found for replacement";
            return false;
        }

        auto it_src = std::find_if(doc.textures.begin(), doc.textures.end(),
                                   [&](const BntxTexture& t) { return t.name == patch.clone_from_name; });
        if (it_src == doc.textures.end()) {
            if (err) *err = "Source texture '" + patch.clone_from_name + "' not found in BNTX";
            return false;
        }

        BntxTexture cloned = *it_src;
        doc.str_entries.push_back({0, patch.new_name});
        cloned.name_idx = static_cast<int>(doc.str_entries.size()) - 1;
        cloned.name = patch.new_name;
        if (!apply_pixel_payload(cloned, patch, err)) return false;
        doc.textures.push_back(std::move(cloned));
    }
    return true;
}

struct SarcEntryView {
    uint32_t name_hash = 0;
    uint32_t file_attrs = 0;
    std::string name;
    const uint8_t* view_ptr = nullptr;
    size_t view_size = 0;
    std::vector<uint8_t> bytes;  // non-empty only when replaced/inserted

    const uint8_t* data_ptr() const { return !bytes.empty() ? bytes.data() : view_ptr; }
    size_t data_size() const { return !bytes.empty() ? bytes.size() : view_size; }
};

int64_t sarc_member_align(const uint8_t* data, size_t size) {
    if (data && size >= 8 &&
        (std::memcmp(data, "BNTX\0\0\0\0", 8) == 0 || std::memcmp(data, "BNSH\0\0\0\0", 8) == 0)) {
        return 0x1000;
    }
    if (data && size >= 4 && std::memcmp(data, "FFNT", 4) == 0) {
        return 0x1000;
    }
    return 0x100;
}

uint32_t sarc_name_hash(const std::string& name, uint32_t key) {
    uint32_t h = 0;
    for (unsigned char c : name) {
        h = h * key + c;
    }
    return h;
}

bool parse_sarc_entries(const std::vector<uint8_t>& arc_data,
                        uint32_t& out_hash_key,
                        std::vector<uint8_t>& out_sfnt_tail,
                        std::vector<SarcEntryView>& out_entries,
                        int& out_bntx_index,
                        std::string* err,
                        bool require_bntx = true) {
    out_entries.clear();
    out_bntx_index = -1;
    if (arc_data.size() < 0x28 || std::memcmp(arc_data.data(), "SARC", 4) != 0) {
        if (err) *err = "Invalid SARC header in .arc.zst";
        return false;
    }
    uint16_t header_len = u16_le(arc_data.data() + 0x04);
    uint16_t bom = u16_le(arc_data.data() + 0x06);
    uint32_t data_offset = u32_le(arc_data.data() + 0x0C);
    if (bom != 0xFEFFu || header_len < 0x14 || data_offset > arc_data.size()) {
        if (err) *err = "Unsupported SARC header";
        return false;
    }
    size_t sfat_off = header_len;
    if (sfat_off + 0x0C > data_offset || std::memcmp(arc_data.data() + sfat_off, "SFAT", 4) != 0) {
        if (err) *err = "Missing SFAT section in SARC";
        return false;
    }
    uint16_t sfat_hdr_len = u16_le(arc_data.data() + sfat_off + 0x04);
    uint16_t node_count = u16_le(arc_data.data() + sfat_off + 0x06);
    out_hash_key = u32_le(arc_data.data() + sfat_off + 0x08);
    size_t nodes_off = sfat_off + sfat_hdr_len;
    size_t sfnt_off = nodes_off + static_cast<size_t>(node_count) * 0x10u;
    if (sfnt_off + 0x08 > data_offset || std::memcmp(arc_data.data() + sfnt_off, "SFNT", 4) != 0) {
        if (err) *err = "Missing SFNT section in SARC";
        return false;
    }
    uint16_t sfnt_hdr_len = u16_le(arc_data.data() + sfnt_off + 0x04);
    size_t sfnt_names_off = sfnt_off + sfnt_hdr_len;
    if (sfnt_names_off > data_offset) {
        if (err) *err = "Invalid SFNT bounds in SARC";
        return false;
    }
    out_sfnt_tail.assign(arc_data.begin() + static_cast<std::ptrdiff_t>(sfnt_names_off),
                         arc_data.begin() + static_cast<std::ptrdiff_t>(data_offset));

    int first_bntx_idx = -1;
    int bntx_count = 0;
    for (uint16_t i = 0; i < node_count; ++i) {
        size_t n_off = nodes_off + static_cast<size_t>(i) * 0x10u;
        SarcEntryView ev;
        ev.name_hash = u32_le(arc_data.data() + n_off + 0x00);
        ev.file_attrs = u32_le(arc_data.data() + n_off + 0x04);
        uint32_t begin = u32_le(arc_data.data() + n_off + 0x08);
        uint32_t end = u32_le(arc_data.data() + n_off + 0x0C);
        if (begin > end || static_cast<size_t>(data_offset) + end > arc_data.size()) {
            if (err) *err = "SARC entry out of bounds";
            return false;
        }
        ev.view_ptr = arc_data.data() + static_cast<size_t>(data_offset) + begin;
        ev.view_size = static_cast<size_t>(end - begin);
        if ((ev.file_attrs & 0x01000000u) != 0) {
            size_t name_off = static_cast<size_t>(ev.file_attrs & 0x00FFFFFFu) * 4u;
            if (name_off < out_sfnt_tail.size()) {
                const char* s = reinterpret_cast<const char*>(out_sfnt_tail.data() + name_off);
                size_t max_len = out_sfnt_tail.size() - name_off;
                size_t slen = 0;
                while (slen < max_len && s[slen] != '\0') ++slen;
                ev.name.assign(s, slen);
            }
        }
        bool is_bntx = (ev.data_size() >= 8 && std::memcmp(ev.data_ptr(), "BNTX\0\0\0\0", 8) == 0);
        if (ev.name == "timg/__Combined.bntx" && is_bntx) {
            out_bntx_index = static_cast<int>(i);
        }
        if (is_bntx) {
            if (first_bntx_idx < 0) first_bntx_idx = static_cast<int>(i);
            ++bntx_count;
        }
        out_entries.push_back(std::move(ev));
    }
    if (out_bntx_index < 0 && bntx_count == 1) {
        out_bntx_index = first_bntx_idx;
    }
    if (require_bntx && out_bntx_index < 0) {
        if (err) *err = "No BNTX entry found in SARC archive";
        return false;
    }
    return true;
}

std::vector<uint8_t> rebuild_sarc_preserving_entries(uint32_t hash_key,
                                                     const std::vector<uint8_t>& sfnt_tail,
                                                     const std::vector<SarcEntryView>& entries,
                                                     int bntx_index) {
    // Trim trailing zero padding from sfnt_tail so header stays compact before 0x1000 alignment.
    size_t trimmed_sfnt = sfnt_tail.size();
    while (trimmed_sfnt > 0 && sfnt_tail[trimmed_sfnt - 1] == 0) --trimmed_sfnt;
    if (trimmed_sfnt < sfnt_tail.size()) ++trimmed_sfnt;  // keep terminating NUL

    size_t header_end = 0x14 + 0x0C + entries.size() * 0x10u + 0x08 + trimmed_sfnt;
    uint32_t data_offset = static_cast<uint32_t>(round_up(static_cast<int64_t>(header_end), 0x1000));
    if (data_offset < 0x1000u) data_offset = 0x1000u;

    std::vector<std::pair<uint32_t, uint32_t>> ranges(entries.size());
    size_t data_size_total = 0;
    for (size_t i = 0; i < entries.size(); ++i) {
        int64_t align = (static_cast<int>(i) == bntx_index)
                            ? 0x1000
                            : sarc_member_align(entries[i].data_ptr(), entries[i].data_size());
        size_t aligned = static_cast<size_t>(round_up(static_cast<int64_t>(data_size_total), align));
        uint32_t begin = static_cast<uint32_t>(aligned);
        uint32_t end = static_cast<uint32_t>(aligned + entries[i].data_size());
        ranges[i] = {begin, end};
        data_size_total = end;
    }

    uint32_t file_size = data_offset + static_cast<uint32_t>(data_size_total);
    std::vector<uint8_t> out;
    out.reserve(file_size);
    out.insert(out.end(), {'S', 'A', 'R', 'C'});
    put_u16(out, 0x14);
    put_u16(out, 0xFEFF);
    put_u32(out, file_size);
    put_u32(out, data_offset);
    put_u16(out, 0x0100);
    put_u16(out, 0x0000);

    out.insert(out.end(), {'S', 'F', 'A', 'T'});
    put_u16(out, 0x0C);
    put_u16(out, static_cast<uint16_t>(entries.size()));
    put_u32(out, hash_key);
    for (size_t i = 0; i < entries.size(); ++i) {
        put_u32(out, entries[i].name_hash);
        put_u32(out, entries[i].file_attrs);
        put_u32(out, ranges[i].first);
        put_u32(out, ranges[i].second);
    }

    out.insert(out.end(), {'S', 'F', 'N', 'T'});
    put_u16(out, 0x08);
    put_u16(out, 0x00);
    out.insert(out.end(), sfnt_tail.begin(), sfnt_tail.begin() + static_cast<std::ptrdiff_t>(trimmed_sfnt));
    if (out.size() < data_offset) out.resize(data_offset, 0);
    for (size_t i = 0; i < entries.size(); ++i) {
        size_t abs_begin = static_cast<size_t>(data_offset) + ranges[i].first;
        if (out.size() < abs_begin) out.resize(abs_begin, 0);
        const uint8_t* ptr = entries[i].data_ptr();
        size_t sz = entries[i].data_size();
        if (ptr && sz > 0) out.insert(out.end(), ptr, ptr + sz);
    }
    return out;
}

}  // namespace

bool patch_sarc_bntx_archive(const std::vector<uint8_t>& input_arc_zst,
                             const std::vector<BntxTexturePatch>& patches,
                             std::vector<uint8_t>& output_arc_zst,
                             std::string* err) {
    if (patches.empty()) {
        output_arc_zst = input_arc_zst;
        return true;
    }

    std::vector<uint8_t> arc_data;
    if (!zstd_decompress(input_arc_zst.data(), input_arc_zst.size(), arc_data, err)) return false;

    uint32_t hash_key = 0x65;
    std::vector<uint8_t> sfnt_tail;
    std::vector<SarcEntryView> entries;
    int bntx_idx = -1;
    if (!parse_sarc_entries(arc_data, hash_key, sfnt_tail, entries, bntx_idx, err)) {
        return false;
    }

    ParsedBntx doc;
    const auto& bntx_ev = entries[static_cast<size_t>(bntx_idx)];
    if (!parse_bntx_raw(bntx_ev.data_ptr(), bntx_ev.data_size(), doc, err)) {
        return false;
    }

    if (!apply_texture_patches_to_doc(doc, patches, err)) {
        return false;
    }

    std::vector<uint8_t> final_bntx = serialize_bntx_raw(doc);
    std::vector<uint8_t> new_sarc;
    if (entries.size() == 1 && entries[0].name == "timg/__Combined.bntx") {
        new_sarc = build_sarc(final_bntx);
    } else {
        entries[static_cast<size_t>(bntx_idx)].view_ptr = nullptr;
        entries[static_cast<size_t>(bntx_idx)].view_size = 0;
        entries[static_cast<size_t>(bntx_idx)].bytes = std::move(final_bntx);
        new_sarc = rebuild_sarc_preserving_entries(hash_key, sfnt_tail, entries, bntx_idx);
    }
    return zstd_compress(new_sarc.data(), new_sarc.size(), output_arc_zst, 3, err);
}

bool list_sarc_bntx_textures(const std::vector<uint8_t>& input_arc_zst,
                             std::vector<std::string>& out_texture_names,
                             std::string* err) {
    out_texture_names.clear();
    std::vector<uint8_t> arc_data;
    if (!zstd_decompress(input_arc_zst.data(), input_arc_zst.size(), arc_data, err)) return false;
    uint32_t hash_key = 0x65;
    std::vector<uint8_t> sfnt_tail;
    std::vector<SarcEntryView> entries;
    int bntx_idx = -1;
    if (!parse_sarc_entries(arc_data, hash_key, sfnt_tail, entries, bntx_idx, err)) return false;

    ParsedBntx doc;
    const auto& bntx_ev = entries[static_cast<size_t>(bntx_idx)];
    if (!parse_bntx_raw(bntx_ev.data_ptr(), bntx_ev.data_size(), doc, err)) return false;
    for (const auto& t : doc.textures) out_texture_names.push_back(t.name);
    return true;
}

bool patch_standalone_bntx(const std::vector<uint8_t>& input_bntx_or_zst,
                           const std::vector<BntxTexturePatch>& patches,
                           std::vector<uint8_t>& output_bntx_or_zst,
                           std::string* err) {
    if (patches.empty()) {
        output_bntx_or_zst = input_bntx_or_zst;
        return true;
    }
    const bool compressed = is_zstd_magic(input_bntx_or_zst);
    std::vector<uint8_t> raw;
    const uint8_t* bntx_ptr = input_bntx_or_zst.data();
    size_t bntx_len = input_bntx_or_zst.size();
    if (compressed) {
        if (!zstd_decompress(input_bntx_or_zst.data(), input_bntx_or_zst.size(), raw, err)) return false;
        bntx_ptr = raw.data();
        bntx_len = raw.size();
    }
    ParsedBntx doc;
    if (!parse_bntx_raw(bntx_ptr, bntx_len, doc, err)) return false;
    if (!apply_texture_patches_to_doc(doc, patches, err)) return false;
    std::vector<uint8_t> final_bntx = serialize_bntx_raw(doc);
    if (compressed) {
        return zstd_compress(final_bntx.data(), final_bntx.size(), output_bntx_or_zst, 1, err);
    }
    output_bntx_or_zst = std::move(final_bntx);
    return true;
}

bool rename_bntx_textures(const std::vector<uint8_t>& input_bntx_or_zst,
                          const std::map<std::string, std::string>& renames,
                          std::vector<uint8_t>& output_bntx_or_zst,
                          std::string* err) {
    if (renames.empty()) {
        output_bntx_or_zst = input_bntx_or_zst;
        return true;
    }

    const bool compressed = is_zstd_magic(input_bntx_or_zst);
    std::vector<uint8_t> raw;
    const uint8_t* bntx_ptr = input_bntx_or_zst.data();
    size_t bntx_len = input_bntx_or_zst.size();
    if (compressed) {
        if (!zstd_decompress(input_bntx_or_zst.data(), input_bntx_or_zst.size(), raw, err)) return false;
        bntx_ptr = raw.data();
        bntx_len = raw.size();
    }

    ParsedBntx doc;
    if (!parse_bntx_raw(bntx_ptr, bntx_len, doc, err)) return false;

    // Convenience wildcard ("*" or "") for single-texture BNTX files.
    auto wildcard_it = renames.find("*");
    if (wildcard_it == renames.end()) wildcard_it = renames.find("");

    bool any_changed = false;
    for (size_t i = 0; i < doc.textures.size(); ++i) {
        auto& tex = doc.textures[i];
        std::string new_name;
        if (auto it = renames.find(tex.name); it != renames.end()) {
            new_name = it->second;
        } else if (wildcard_it != renames.end() && doc.textures.size() == 1) {
            new_name = wildcard_it->second;
        }
        if (new_name.empty() || new_name == tex.name) continue;

        const std::string old_name = tex.name;
        // If another texture shares this string-table slot, allocate a new slot for the renamed texture.
        bool shared_with_other_tex = false;
        for (size_t j = 0; j < doc.textures.size(); ++j) {
            if (j != i && doc.textures[j].name_idx == tex.name_idx) {
                shared_with_other_tex = true;
                break;
            }
        }
        if (tex.name_idx >= 0 && !shared_with_other_tex) {
            doc.str_entries[static_cast<size_t>(tex.name_idx)].str = new_name;
        } else {
            doc.str_entries.push_back({0, new_name});
            tex.name_idx = static_cast<int>(doc.str_entries.size()) - 1;
        }
        if (doc.header_name_idx >= 0 && doc.header_name_idx != tex.name_idx &&
            doc.str_entries[static_cast<size_t>(doc.header_name_idx)].str == old_name) {
            doc.str_entries[static_cast<size_t>(doc.header_name_idx)].str = new_name;
        }
        tex.name = new_name;
        any_changed = true;
    }

    // Check for duplicate texture names after renaming (ResDict keys must be unique).
    for (size_t i = 0; i < doc.textures.size(); ++i) {
        for (size_t j = i + 1; j < doc.textures.size(); ++j) {
            if (doc.textures[i].name == doc.textures[j].name) {
                if (err) *err = "Duplicate texture name '" + doc.textures[i].name + "' after rename";
                return false;
            }
        }
    }

    if (!any_changed) {
        output_bntx_or_zst = input_bntx_or_zst;
        return true;
    }

    std::vector<uint8_t> final_bntx = serialize_bntx_raw(doc);
    if (compressed) {
        return zstd_compress(final_bntx.data(), final_bntx.size(), output_bntx_or_zst, 1, err);
    }
    output_bntx_or_zst = std::move(final_bntx);
    return true;
}

bool list_bntx_textures(const std::vector<uint8_t>& input_bntx_or_zst,
                        std::vector<std::string>& out_texture_names,
                        std::string* err) {
    out_texture_names.clear();
    const bool compressed = is_zstd_magic(input_bntx_or_zst);
    std::vector<uint8_t> raw;
    const uint8_t* bntx_ptr = input_bntx_or_zst.data();
    size_t bntx_len = input_bntx_or_zst.size();
    if (compressed) {
        if (!zstd_decompress(input_bntx_or_zst.data(), input_bntx_or_zst.size(), raw, err)) return false;
        bntx_ptr = raw.data();
        bntx_len = raw.size();
    }
    ParsedBntx doc;
    if (!parse_bntx_raw(bntx_ptr, bntx_len, doc, err)) return false;
    for (const auto& t : doc.textures) out_texture_names.push_back(t.name);
    return true;
}

uint32_t crc32_ieee(const uint8_t* data, size_t size) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < size; ++i) {
        crc ^= static_cast<uint32_t>(data[i]);
        for (int b = 0; b < 8; ++b) {
            uint32_t mask = -(crc & 1u);
            crc = (crc >> 1) ^ (0xEDB88320u & mask);
        }
    }
    return ~crc;
}

bool patch_sarc_files(const std::vector<uint8_t>& input_sarc_or_zst,
                      const std::map<std::string, std::vector<uint8_t>>& file_patches,
                      std::vector<uint8_t>& output_sarc_or_zst,
                      std::string* err) {
    std::map<std::string, SarcFilePatch> wrapped;
    for (const auto& [name, bytes] : file_patches) {
        SarcFilePatch sp;
        sp.bytes = bytes;
        wrapped.emplace(name, std::move(sp));
    }
    return patch_sarc_files(input_sarc_or_zst, wrapped, output_sarc_or_zst, err, nullptr, {});
}

bool patch_sarc_files(const std::vector<uint8_t>& input_sarc_or_zst,
                      const std::map<std::string, SarcFilePatch>& file_patches,
                      std::vector<uint8_t>& output_sarc_or_zst,
                      std::string* err,
                      std::vector<std::string>* notes,
                      const std::string& vpath_label) {
    if (file_patches.empty()) {
        output_sarc_or_zst = input_sarc_or_zst;
        return true;
    }

    const bool compressed = is_zstd_magic(input_sarc_or_zst);
    std::vector<uint8_t> arc_data;
    if (compressed) {
        if (!zstd_decompress(input_sarc_or_zst.data(), input_sarc_or_zst.size(), arc_data, err)) return false;
    } else {
        arc_data = input_sarc_or_zst;
    }

    uint32_t hash_key = 0x65;
    std::vector<uint8_t> sfnt_tail;
    std::vector<SarcEntryView> entries;
    int bntx_idx = -1;
    if (!parse_sarc_entries(arc_data, hash_key, sfnt_tail, entries, bntx_idx, err, false)) {
        return false;
    }

    auto hex32 = [](uint32_t v) {
        char buf[16];
        std::snprintf(buf, sizeof(buf), "0x%08x", v);
        return std::string(buf);
    };

    bool added_new = false;
    for (const auto& [member_name, sp] : file_patches) {
        auto it = std::find_if(entries.begin(), entries.end(),
                               [&](const SarcEntryView& ev) { return ev.name == member_name; });
        const std::string target_label = vpath_label.empty() ? member_name : (vpath_label + "::" + member_name);
        const std::string mod_suffix = sp.mod_id.empty() ? std::string() : (" from '" + sp.mod_id + "'");
        if (it != entries.end()) {
            const std::vector<uint8_t>* new_bytes = &sp.bytes;
            if (sp.has_guard() || !sp.variants.empty()) {
                const size_t inc_size = it->data_size();
                bool wants_crc = sp.has_base_crc32;
                for (const auto& v : sp.variants) wants_crc = wants_crc || v.has_base_crc32;
                const uint32_t inc_crc = wants_crc ? crc32_ieee(it->data_ptr(), inc_size) : 0;
                bool matched = sp.has_guard() && sp.matches(inc_size, inc_crc);
                for (size_t i = 0; !matched && i < sp.variants.size(); ++i) {
                    if (!sp.variants[i].has_guard() || !sp.variants[i].matches(inc_size, inc_crc)) continue;
                    new_bytes = &sp.variants[i].bytes;
                    matched = true;
                }
                if (!matched && notes && sp.has_guard()) {
                    std::string msg = "[WARN] sarc_patches: " + target_label +
                                      " was already modified by an earlier mod (incoming size=" +
                                      std::to_string(inc_size);
                    if (sp.has_base_crc32) msg += ", crc32=" + hex32(inc_crc);
                    msg += "; expected";
                    if (sp.has_base_size) msg += " size=" + std::to_string(sp.base_size);
                    if (sp.has_base_crc32) msg += (sp.has_base_size ? ", crc32=" : " crc32=") + hex32(sp.base_crc32);
                    msg += "); overwriting" + mod_suffix;
                    notes->push_back(std::move(msg));
                }
            }
            it->bytes = *new_bytes;
            it->view_ptr = nullptr;
            it->view_size = 0;
        } else {
            if (notes && (sp.has_base_size || sp.has_base_crc32)) {
                notes->push_back("[WARN] sarc_patches: " + target_label +
                                 " missing in base archive (expected existing member); inserting" + mod_suffix);
            }
            SarcEntryView ev;
            ev.name = member_name;
            ev.name_hash = sarc_name_hash(member_name, hash_key);
            ev.file_attrs = 0x01000000u;
            ev.bytes = sp.bytes;
            entries.push_back(std::move(ev));
            added_new = true;
        }
    }

    // Rebuild SFAT (sorted by hash) and SFNT whenever new members were inserted.
    std::vector<uint8_t> final_sfnt;
    if (added_new) {
        std::stable_sort(entries.begin(), entries.end(),
                         [](const SarcEntryView& a, const SarcEntryView& b) { return a.name_hash < b.name_hash; });
        uint32_t prev_hash = 0;
        uint32_t same_count = 0;
        for (size_t i = 0; i < entries.size(); ++i) {
            auto& ev = entries[i];
            if (i > 0 && ev.name_hash == prev_hash) {
                ++same_count;
            } else {
                prev_hash = ev.name_hash;
                same_count = 1;
            }
            if (!ev.name.empty()) {
                uint32_t name_off_words = static_cast<uint32_t>(final_sfnt.size() / 4u);
                ev.file_attrs = (same_count << 24) | (name_off_words & 0x00FFFFFFu);
                final_sfnt.insert(final_sfnt.end(), ev.name.begin(), ev.name.end());
                final_sfnt.push_back(0);
                while ((final_sfnt.size() & 3u) != 0) final_sfnt.push_back(0);
            } else {
                ev.file_attrs = 0;
            }
        }
    } else {
        final_sfnt = std::move(sfnt_tail);
    }

    // Recompute BNTX alignment index after any sort (or align every BNTX member to 0x1000).
    size_t trimmed_sfnt = final_sfnt.size();
    while (trimmed_sfnt > 0 && final_sfnt[trimmed_sfnt - 1] == 0) --trimmed_sfnt;
    if (trimmed_sfnt < final_sfnt.size()) ++trimmed_sfnt;

    size_t header_end = 0x14 + 0x0C + entries.size() * 0x10u + 0x08 + trimmed_sfnt;
    uint32_t data_offset = static_cast<uint32_t>(round_up(static_cast<int64_t>(header_end), 0x1000));
    if (data_offset < 0x1000u) data_offset = 0x1000u;

    std::vector<std::pair<uint32_t, uint32_t>> ranges(entries.size());
    size_t data_size_total = 0;
    for (size_t i = 0; i < entries.size(); ++i) {
        int64_t align = sarc_member_align(entries[i].data_ptr(), entries[i].data_size());
        size_t aligned = static_cast<size_t>(round_up(static_cast<int64_t>(data_size_total), align));
        uint32_t begin = static_cast<uint32_t>(aligned);
        uint32_t end = static_cast<uint32_t>(aligned + entries[i].data_size());
        ranges[i] = {begin, end};
        data_size_total = end;
    }

    uint32_t file_size = data_offset + static_cast<uint32_t>(data_size_total);
    std::vector<uint8_t> new_sarc;
    new_sarc.reserve(file_size);
    new_sarc.insert(new_sarc.end(), {'S', 'A', 'R', 'C'});
    put_u16(new_sarc, 0x14);
    put_u16(new_sarc, 0xFEFF);
    put_u32(new_sarc, file_size);
    put_u32(new_sarc, data_offset);
    put_u16(new_sarc, 0x0100);
    put_u16(new_sarc, 0x0000);

    new_sarc.insert(new_sarc.end(), {'S', 'F', 'A', 'T'});
    put_u16(new_sarc, 0x0C);
    put_u16(new_sarc, static_cast<uint16_t>(entries.size()));
    put_u32(new_sarc, hash_key);
    for (size_t i = 0; i < entries.size(); ++i) {
        put_u32(new_sarc, entries[i].name_hash);
        put_u32(new_sarc, entries[i].file_attrs);
        put_u32(new_sarc, ranges[i].first);
        put_u32(new_sarc, ranges[i].second);
    }

    new_sarc.insert(new_sarc.end(), {'S', 'F', 'N', 'T'});
    put_u16(new_sarc, 0x08);
    put_u16(new_sarc, 0x00);
    new_sarc.insert(new_sarc.end(), final_sfnt.begin(), final_sfnt.begin() + static_cast<std::ptrdiff_t>(trimmed_sfnt));
    if (new_sarc.size() < data_offset) new_sarc.resize(data_offset, 0);
    for (size_t i = 0; i < entries.size(); ++i) {
        size_t abs_begin = static_cast<size_t>(data_offset) + ranges[i].first;
        if (new_sarc.size() < abs_begin) new_sarc.resize(abs_begin, 0);
        const uint8_t* ptr = entries[i].data_ptr();
        size_t sz = entries[i].data_size();
        if (ptr && sz > 0) new_sarc.insert(new_sarc.end(), ptr, ptr + sz);
    }

    if (compressed) {
        return zstd_compress(new_sarc.data(), new_sarc.size(), output_sarc_or_zst, 1, err);
    }
    output_sarc_or_zst = std::move(new_sarc);
    return true;
}

}  // namespace fefw_foundation
