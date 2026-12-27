// SPDX-License-Identifier: MIT
// FEFW RuntimePatcher — structural patches for composite fonts, property archives, map layouts and voice banks.
#include "fefw_foundation/asset_patcher.h"

#include <algorithm>
#include <cstring>
#include <map>
#include <set>

#include "fefw_foundation/msbt_patcher.h"

namespace fefw_foundation {
namespace {

using Bytes = std::vector<uint8_t>;

bool fail(std::string* err, const std::string& msg) {
    if (err) *err = msg;
    return false;
}

bool in_range(const Bytes& b, uint64_t off, uint64_t len) { return off <= b.size() && len <= b.size() - off; }

template <typename T>
T get(const Bytes& b, uint64_t off) {
    T v{};
    if (in_range(b, off, sizeof(T))) std::memcpy(&v, b.data() + off, sizeof(T));
    return v;
}

template <typename T>
void set(Bytes& b, uint64_t off, T v) {
    if (in_range(b, off, sizeof(T))) std::memcpy(b.data() + off, &v, sizeof(T));
}

template <typename T>
void put(Bytes& b, T v) {
    const size_t at = b.size();
    b.resize(at + sizeof(T));
    std::memcpy(b.data() + at, &v, sizeof(T));
}

void align_to(Bytes& b, size_t a) {
    if (a > 1) b.resize((b.size() + a - 1) / a * a, 0);
}

bool cstr(const Bytes& b, uint64_t off, std::string& out) {
    if (off >= b.size()) return false;
    const void* e = std::memchr(b.data() + off, 0, b.size() - off);
    if (!e) return false;
    out.assign(reinterpret_cast<const char*>(b.data() + off), static_cast<const char*>(e));
    return true;
}

// Unpacks `base` when it is zstd data; `packed` says whether the result has to be compressed again.
bool unpack(const Bytes& base, Bytes& raw, bool& packed, std::string* err) {
    packed = base.size() >= 4 && base[0] == 0x28 && base[1] == 0xB5 && base[2] == 0x2F && base[3] == 0xFD;
    if (packed) return zstd_decompress(base.data(), base.size(), raw, err);
    raw = base;
    return true;
}

bool repack(Bytes&& raw, bool packed, Bytes& out, std::string* err) {
    if (packed) return zstd_compress(raw.data(), raw.size(), out, 1, err);
    out = std::move(raw);
    return true;
}

// ---------------------------------------------------------------------------------------------------------------
// .bfcpx
// ---------------------------------------------------------------------------------------------------------------
constexpr uint32_t kFontLeaf = 0, kFontPair = 2;

bool collect_fonts(const Bytes& b, uint64_t off, int depth, std::set<std::string>& names) {
    if (depth > 16 || !in_range(b, off, 12)) return false;
    const uint32_t type = get<uint32_t>(b, off);
    if (type == kFontPair) {
        return collect_fonts(b, off + get<uint32_t>(b, off + 4), depth + 1, names) &&
               collect_fonts(b, off + get<uint32_t>(b, off + 8), depth + 1, names);
    }
    if (type != kFontLeaf) return false;
    std::string n;
    if (!cstr(b, off + get<uint32_t>(b, off + 4), n)) return false;
    names.insert(n);
    return true;
}

}  // namespace

bool patch_bfcpx_fallback(const Bytes& base, const std::vector<std::string>& fonts, Bytes& out, std::string* err) {
    Bytes b;
    bool packed = false;
    if (!unpack(base, b, packed, err)) return false;
    const uint16_t header = get<uint16_t>(b, 6);
    if (b.size() < 0x1C || std::memcmp(b.data(), "FCPX", 4) != 0 || get<uint16_t>(b, 4) != 0xFEFF ||
        get<uint32_t>(b, 12) != b.size() || get<uint32_t>(b, 16) != 1) {
        return fail(err, "bfcpx: unexpected header");
    }
    const uint64_t root = header + static_cast<uint64_t>(get<uint32_t>(b, 20));
    std::set<std::string> have;
    if (!collect_fonts(b, root, 0, have)) return fail(err, "bfcpx: unsupported font tree");

    for (const auto& font : fonts) {
        if (font.empty() || !have.insert(font).second) continue;
        // Every offset in a node is relative to that node, so the old tree can move as one block.
        Bytes n(b.begin(), b.begin() + static_cast<std::ptrdiff_t>(root));
        const Bytes old_tree(b.begin() + static_cast<std::ptrdiff_t>(root), b.end());
        put<uint32_t>(n, kFontPair);
        put<uint32_t>(n, 12);
        put<uint32_t>(n, 0);
        n.insert(n.end(), old_tree.begin(), old_tree.end());
        align_to(n, 4);
        set<uint32_t>(n, root + 8, static_cast<uint32_t>(n.size() - root));
        // Leaf: name offset, range-list offset, then the character ranges (all except the extension-glyph area).
        put<uint32_t>(n, kFontLeaf);
        put<uint32_t>(n, 0x20);
        put<uint32_t>(n, 2);
        put<uint32_t>(n, 0x10);
        for (uint32_t r : {0x0000u, 0xDFFFu, 0xE240u, 0xFFFFu}) put<uint32_t>(n, r);
        n.insert(n.end(), font.begin(), font.end());
        n.push_back(0);
        align_to(n, 4);
        set<uint32_t>(n, 12, static_cast<uint32_t>(n.size()));
        b = std::move(n);
    }
    return repack(std::move(b), packed, out, err);
}

// ---------------------------------------------------------------------------------------------------------------
// .bprop: 32-byte header (+4 body size, +8 FNV-1 of the body), then a tree of nodes. A node starts with
// u32 (directory offset | child count << 24); the directory holds {u32 name hash, u32 value offset}. Offsets are
// from the start of the file.
// ---------------------------------------------------------------------------------------------------------------
namespace {

constexpr uint64_t kBpropRoot = 32;

uint32_t fnv1(const uint8_t* p, size_t n) {
    uint32_t h = 0x811C9DC5u;
    for (size_t i = 0; i < n; ++i) h = (h * 0x01000193u) ^ p[i];
    return h;
}
uint32_t fnv1(const std::string& s) { return fnv1(reinterpret_cast<const uint8_t*>(s.data()), s.size()); }

struct BpropDir {
    uint32_t index = 0;
    std::vector<std::pair<uint32_t, uint32_t>> entries;
    const uint32_t* find(const std::string& key) const {
        const uint32_t h = fnv1(key);
        for (const auto& e : entries) {
            if (e.first == h) return &e.second;
        }
        return nullptr;
    }
};

bool read_bprop_dir(const Bytes& b, uint64_t at, BpropDir& d) {
    if (!in_range(b, at, 4)) return false;
    const uint32_t v = get<uint32_t>(b, at);
    d.index = v & 0xFFFFFFu;
    const uint32_t n = v >> 24;
    if (!in_range(b, d.index, static_cast<uint64_t>(n) * 8)) return false;
    d.entries.clear();
    for (uint32_t i = 0; i < n; ++i) {
        d.entries.emplace_back(get<uint32_t>(b, d.index + i * 8), get<uint32_t>(b, d.index + i * 8 + 4));
    }
    return true;
}

bool write_bprop_object(Bytes& b, const std::vector<std::pair<std::string, BpropValue>>& fields, uint32_t& at);

bool write_bprop_value(Bytes& b, const BpropValue& v, uint32_t& at) {
    if (v.type == BpropValue::Type::kObject) return write_bprop_object(b, v.fields, at);
    at = static_cast<uint32_t>(b.size());
    if (v.type == BpropValue::Type::kString) {
        const size_t n = v.str.empty() ? 0 : v.str.size() + 1;
        if (n > 0xFFFF) return false;
        put<uint16_t>(b, static_cast<uint16_t>(n));
        if (n) {
            b.insert(b.end(), v.str.begin(), v.str.end());
            b.push_back(0);
        }
        return true;
    }
    put<uint32_t>(b, v.u32);
    return v.type == BpropValue::Type::kU32;
}

bool write_bprop_object(Bytes& b, const std::vector<std::pair<std::string, BpropValue>>& fields, uint32_t& at) {
    align_to(b, 4);
    at = static_cast<uint32_t>(b.size());
    put<uint32_t>(b, 0);
    std::vector<std::pair<uint32_t, uint32_t>> dir;
    auto add = [&](const std::string& key, const BpropValue& v) {
        uint32_t pos = 0;
        if (!write_bprop_value(b, v, pos)) return false;
        dir.emplace_back(fnv1(key), pos);
        return true;
    };
    for (const auto& [key, v] : fields) {
        if (v.type != BpropValue::Type::kList) {
            if (!add(key, v)) return false;
            continue;
        }
        BpropValue count;
        count.u32 = static_cast<uint32_t>(v.items.size());
        if (!add(key, count)) return false;
        for (size_t i = 0; i < v.items.size(); ++i) {
            if (!add(key + "[" + std::to_string(i) + "]", v.items[i])) return false;
        }
    }
    align_to(b, 4);
    if (b.size() > 0xFFFFFF || dir.size() > 0xFF) return false;
    set<uint32_t>(b, at, static_cast<uint32_t>(b.size()) | static_cast<uint32_t>(dir.size()) << 24);
    for (const auto& e : dir) {
        put<uint32_t>(b, e.first);
        put<uint32_t>(b, e.second);
    }
    return true;
}

}  // namespace

bool patch_bprop_lists(const Bytes& base, const std::vector<BpropListAppend>& appends, Bytes& out, std::string* err) {
    Bytes b;
    bool packed = false;
    if (!unpack(base, b, packed, err)) return false;
    if (b.size() < 36 || get<uint32_t>(b, 0) != 0xCDEFBCDDu || get<uint32_t>(b, 4) != b.size() - 32 ||
        get<uint32_t>(b, 8) != fnv1(b.data() + 32, b.size() - 32)) {
        return fail(err, "bprop: unexpected header or checksum");
    }
    for (const auto& ap : appends) {
        BpropDir root;
        if (!read_bprop_dir(b, kBpropRoot, root)) return fail(err, "bprop: bad root directory");
        const uint32_t* count_at = root.find(ap.list);
        if (!count_at || !in_range(b, *count_at, 4)) return fail(err, "bprop: no list named " + ap.list);
        const uint32_t count_off = *count_at;
        uint32_t count = get<uint32_t>(b, count_off);

        std::set<std::string> have;
        if (!ap.unique_key.empty()) {
            for (uint32_t i = 0; i < count; ++i) {
                const uint32_t* item = root.find(ap.list + "[" + std::to_string(i) + "]");
                BpropDir d;
                if (!item || !read_bprop_dir(b, *item, d)) return fail(err, "bprop: bad item in " + ap.list);
                const uint32_t* f = d.find(ap.unique_key);
                if (!f || !in_range(b, *f, 2)) continue;
                const uint16_t n = get<uint16_t>(b, *f);
                if (n && in_range(b, *f + 2ull, n)) {
                    have.emplace(reinterpret_cast<const char*>(b.data() + *f + 2), n - 1u);
                }
            }
        }
        // The root directory is rewritten behind the new records. When it is the last thing in the file its old
        // copy is dropped, otherwise it stays as unused bytes.
        if (root.index + root.entries.size() * 8 == b.size()) b.resize(root.index);
        bool added = false;
        for (const auto& rec : ap.records) {
            if (rec.type != BpropValue::Type::kObject) return fail(err, "bprop: a record must be an object");
            if (!ap.unique_key.empty()) {
                bool dup = false;
                for (const auto& [k, v] : rec.fields) {
                    if (k == ap.unique_key && v.type == BpropValue::Type::kString) dup = !have.insert(v.str).second;
                }
                if (dup) continue;
            }
            uint32_t at = 0;
            if (!write_bprop_object(b, rec.fields, at)) return fail(err, "bprop: record too large");
            root.entries.emplace_back(fnv1(ap.list + "[" + std::to_string(count++) + "]"), at);
            added = true;
        }
        if (added) align_to(b, 4);
        if (b.size() > 0xFFFFFF || root.entries.size() > 0xFF) return fail(err, "bprop: archive full");
        set<uint32_t>(b, kBpropRoot,
                      static_cast<uint32_t>(b.size()) | static_cast<uint32_t>(root.entries.size()) << 24);
        for (const auto& e : root.entries) {
            put<uint32_t>(b, e.first);
            put<uint32_t>(b, e.second);
        }
        set<uint32_t>(b, count_off, count);
        set<uint32_t>(b, 4, static_cast<uint32_t>(b.size() - 32));
        set<uint32_t>(b, 8, fnv1(b.data() + 32, b.size() - 32));
    }
    return repack(std::move(b), packed, out, err);
}

// ---------------------------------------------------------------------------------------------------------------
// Relocatable AArch64 ELF data files (.mapl, voice banks). Pointers are R_AARCH64_ABS64 relocations.
// To grow an array it is copied to the end of its section, and everything that points into it follows.
// ---------------------------------------------------------------------------------------------------------------
namespace {

constexpr uint32_t kShtRela = 4, kShtNobits = 8;
constexpr uint32_t kRelAbs64 = 257;
constexpr uint8_t kSttSection = 3, kSttObject = 1;

struct ElfSection {
    std::string name;
    uint32_t name_off = 0, type = 0, link = 0, info = 0;
    uint64_t flags = 0, addr = 0, offset = 0, size = 0, align = 0, entsize = 0;
    Bytes data;
};
struct ElfSymbol {
    uint32_t name = 0;
    uint8_t info = 0, other = 0;
    uint16_t shndx = 0;
    uint64_t value = 0, size = 0;
};
struct ElfReloc {
    uint64_t offset = 0, info = 0;
    int64_t addend = 0;
};

struct DataElf {
    Bytes header;
    std::vector<ElfSection> sections;
    std::vector<ElfSymbol> symbols;
    std::vector<ElfReloc> relocs;  // of `data_sec`
    std::map<uint64_t, size_t> reloc_at;
    std::map<std::string, uint64_t> new_strings;
    size_t data_sec = 0, str_sec = 0, sym_sec = 0, rela_sec = 0;
    uint32_t data_sym = 0, str_sym = 0;  // section symbols

    int section(const char* n) const {
        for (size_t i = 0; i < sections.size(); ++i) {
            if (sections[i].name == n) return static_cast<int>(i);
        }
        return -1;
    }
    Bytes& data() { return sections[data_sec].data; }

    bool parse(const Bytes& b, const char* data_name, std::string* err) {
        if (b.size() < 64 || std::memcmp(b.data(), "\x7f" "ELF\x02\x01", 6) != 0 || get<uint16_t>(b, 0x10) != 1 ||
            get<uint16_t>(b, 0x3A) != 64) {
            return fail(err, "not a relocatable 64-bit ELF");
        }
        header.assign(b.begin(), b.begin() + 64);
        const uint64_t shoff = get<uint64_t>(b, 0x28);
        const uint16_t num = get<uint16_t>(b, 0x3C), names = get<uint16_t>(b, 0x3E);
        if (!in_range(b, shoff, num * 64ull) || names >= num) return fail(err, "ELF: bad section table");
        for (uint16_t i = 0; i < num; ++i) {
            const uint64_t o = shoff + i * 64ull;
            ElfSection s;
            s.name_off = get<uint32_t>(b, o);
            s.type = get<uint32_t>(b, o + 4);
            s.flags = get<uint64_t>(b, o + 8);
            s.addr = get<uint64_t>(b, o + 16);
            s.offset = get<uint64_t>(b, o + 24);
            s.size = get<uint64_t>(b, o + 32);
            s.link = get<uint32_t>(b, o + 40);
            s.info = get<uint32_t>(b, o + 44);
            s.align = get<uint64_t>(b, o + 48);
            s.entsize = get<uint64_t>(b, o + 56);
            if (s.type != 0 && s.type != kShtNobits) {
                if (!in_range(b, s.offset, s.size)) return fail(err, "ELF: section out of bounds");
                s.data.assign(b.begin() + static_cast<std::ptrdiff_t>(s.offset),
                              b.begin() + static_cast<std::ptrdiff_t>(s.offset + s.size));
            }
            sections.push_back(std::move(s));
        }
        for (auto& s : sections) {
            if (s.type != 0 && !cstr(sections[names].data, s.name_off, s.name)) return fail(err, "ELF: bad names");
        }
        const int d = section(data_name), st = section(".rodata.str1.1"), sy = section(".symtab");
        const int re = section((std::string(".rela") + data_name).c_str());
        if (d < 0 || st < 0 || sy < 0 || re < 0) return fail(err, "ELF: missing section");
        data_sec = static_cast<size_t>(d);
        str_sec = static_cast<size_t>(st);
        sym_sec = static_cast<size_t>(sy);
        rela_sec = static_cast<size_t>(re);
        const Bytes& sb = sections[sym_sec].data;
        for (uint64_t o = 0; o + 24 <= sb.size(); o += 24) {
            ElfSymbol s;
            s.name = get<uint32_t>(sb, o);
            s.info = sb[o + 4];
            s.other = sb[o + 5];
            s.shndx = get<uint16_t>(sb, o + 6);
            s.value = get<uint64_t>(sb, o + 8);
            s.size = get<uint64_t>(sb, o + 16);
            if ((s.info & 15) == kSttSection) {
                if (s.shndx == data_sec) data_sym = static_cast<uint32_t>(symbols.size());
                if (s.shndx == str_sec) str_sym = static_cast<uint32_t>(symbols.size());
            }
            symbols.push_back(s);
        }
        if (!str_sym) return fail(err, "ELF: missing string section symbol");
        const Bytes& rb = sections[rela_sec].data;
        for (uint64_t o = 0; o + 24 <= rb.size(); o += 24) {
            ElfReloc r{get<uint64_t>(rb, o), get<uint64_t>(rb, o + 8), get<int64_t>(rb, o + 16)};
            if ((r.info >> 32) >= symbols.size()) return fail(err, "ELF: bad relocation");
            relocs.push_back(r);
        }
        index_relocs();
        return true;
    }

    void index_relocs() {
        reloc_at.clear();
        for (size_t i = 0; i < relocs.size(); ++i) reloc_at[relocs[i].offset] = i;
    }

    ElfSymbol* symbol(const char* n) {
        const Bytes& names = sections[sections[sym_sec].link < sections.size() ? sections[sym_sec].link : 0].data;
        std::string s;
        for (auto& y : symbols) {
            if (y.name && y.shndx == data_sec && cstr(names, y.name, s) && s == n) return &y;
        }
        return nullptr;
    }

    // Where the pointer at `off` leads, when it leads into section `sec`.
    bool target(uint64_t off, size_t sec, uint64_t& to) const {
        auto it = reloc_at.find(off);
        if (it == reloc_at.end()) return false;
        const ElfReloc& r = relocs[it->second];
        const ElfSymbol& s = symbols[r.info >> 32];
        if (s.shndx != sec) return false;
        to = s.value + static_cast<uint64_t>(r.addend);
        return true;
    }
    bool string_at(uint64_t off, std::string& out) const {
        uint64_t to = 0;
        return target(off, str_sec, to) && cstr(sections[str_sec].data, to, out);
    }

    void add_reloc(uint64_t off, uint32_t sym, uint64_t to) {
        auto it = reloc_at.find(off);
        if (it != reloc_at.end()) {
            relocs[it->second] = {off, static_cast<uint64_t>(sym) << 32 | kRelAbs64, static_cast<int64_t>(to)};
            return;
        }
        reloc_at[off] = relocs.size();
        relocs.push_back({off, static_cast<uint64_t>(sym) << 32 | kRelAbs64, static_cast<int64_t>(to)});
    }
    void point_to_data(uint64_t off, uint64_t to) { add_reloc(off, data_sym, to); }
    void point_to_string(uint64_t off, const std::string& s) {
        auto it = new_strings.find(s);
        if (it == new_strings.end()) {
            Bytes& d = sections[str_sec].data;
            it = new_strings.emplace(s, d.size()).first;
            d.insert(d.end(), s.begin(), s.end());
            d.push_back(0);
        }
        add_reloc(off, str_sym, it->second);
    }

    // Moves [at, at+size) to the end of the data section and adds `extra` zero bytes behind it.
    // If the array is already at the end of the section, extends it in-place without moving relocations.
    uint64_t grow_array(uint64_t at, uint64_t size, uint64_t extra) {
        Bytes& d = data();
        if (at + size == d.size()) {
            d.resize(d.size() + extra, 0);
            for (auto& s : symbols) {
                if (s.shndx == data_sec && (s.info & 15) == kSttObject && s.value == at && s.size == size) {
                    s.size += extra;
                }
            }
            return at;
        }
        align_to(d, 8);
        const uint64_t to = d.size();
        d.resize(to + size + extra, 0);
        std::memcpy(d.data() + to, d.data() + at, size);
        std::memset(d.data() + at, 0, size);
        auto inside = [&](uint64_t v) { return v >= at && v < at + size; };
        for (auto& r : relocs) {
            if (inside(r.offset)) r.offset += to - at;
            const ElfSymbol& s = symbols[r.info >> 32];
            if (s.shndx == data_sec && (s.info & 15) == kSttSection && inside(static_cast<uint64_t>(r.addend))) {
                r.addend += static_cast<int64_t>(to - at);
            }
        }
        for (auto& s : symbols) {
            if (s.shndx != data_sec || (s.info & 15) != kSttObject || s.size == 0 || !inside(s.value)) continue;
            if (s.value == at && s.size == size) s.size += extra;
            s.value += to - at;
        }
        index_relocs();
        return to;
    }

    Bytes write() {
        std::stable_sort(relocs.begin(), relocs.end(),
                         [](const ElfReloc& a, const ElfReloc& b) { return a.offset < b.offset; });
        Bytes& rb = sections[rela_sec].data;
        rb.clear();
        rb.reserve(relocs.size() * 24);
        for (const auto& r : relocs) {
            put(rb, r.offset);
            put(rb, r.info);
            put(rb, r.addend);
        }
        Bytes& sb = sections[sym_sec].data;
        for (size_t i = 0; i < symbols.size(); ++i) {
            set(sb, i * 24 + 8, symbols[i].value);
            set(sb, i * 24 + 16, symbols[i].size);
        }
        std::vector<size_t> order;
        for (size_t i = 0; i < sections.size(); ++i) {
            if (sections[i].type != 0) order.push_back(i);
        }
        std::stable_sort(order.begin(), order.end(),
                         [&](size_t a, size_t b) { return sections[a].offset < sections[b].offset; });
        Bytes out = header;
        for (size_t i : order) {
            ElfSection& s = sections[i];
            align_to(out, static_cast<size_t>(s.align));
            s.offset = out.size();
            if (s.type != kShtNobits) s.size = s.data.size();
            out.insert(out.end(), s.data.begin(), s.data.end());
        }
        align_to(out, 8);
        set<uint64_t>(out, 0x28, out.size());
        for (const auto& s : sections) {
            put(out, s.name_off);
            put(out, s.type);
            put(out, s.flags);
            put(out, s.addr);
            put(out, s.offset);
            put(out, s.size);
            put(out, s.link);
            put(out, s.info);
            put(out, s.align);
            put(out, s.entsize);
        }
        return out;
    }
};

constexpr uint64_t kMaplObject = 48, kMaplSrt = 56;
constexpr uint64_t kVoiceGroup = 560, kVoiceEntry = 528;

}  // namespace

// s_data[n]: +0 name, +8 parent, +16 model, +24 flags[12] (last u32 = tag set), +36 u32 transform count, +40 ptr to
// transforms {+0 quality tag, +8 quality tag, +16 f32 pos[3] rot[3] scale[3]}.
bool patch_mapl_objects(const Bytes& base, const std::vector<MaplObject>& objects, Bytes& out, std::string* err) {
    Bytes raw;
    bool packed = false;
    DataElf e;
    if (!unpack(base, raw, packed, err) || !e.parse(raw, ".rodata", err)) return false;
    const ElfSymbol* num = e.symbol("_ZN5world4data9s_dataNumE");
    const ElfSymbol* arr = e.symbol("_ZN5world4data6s_dataE");
    if (!num || !arr) return fail(err, "mapl: missing object table");
    const uint64_t num_off = num->value, old_off = arr->value;
    const uint32_t n = get<uint32_t>(e.data(), num_off);
    if (n == 0 || arr->size != n * kMaplObject || !in_range(e.data(), old_off, arr->size)) {
        return fail(err, "mapl: unexpected object table");
    }

    std::set<std::string> have;
    std::map<std::string, uint32_t> by_model;
    std::string s;
    for (uint32_t i = 0; i < n; ++i) {
        const uint64_t o = old_off + i * kMaplObject;
        if (e.string_at(o, s)) have.insert(s);
        if (e.string_at(o + 16, s)) by_model.emplace(s, i);
    }
    std::vector<std::pair<const MaplObject*, uint32_t>> todo;
    for (const auto& ob : objects) {
        if (have.count(ob.name)) continue;
        auto it = by_model.find(ob.clone_from_model);
        if (it == by_model.end()) return fail(err, "mapl: no object with model " + ob.clone_from_model);
        const uint32_t donor = it->second;
        have.insert(ob.name);
        by_model.emplace(ob.model, n + static_cast<uint32_t>(todo.size()));  // later objects may clone this one
        todo.emplace_back(&ob, donor);
    }
    if (todo.empty()) {
        out = base;
        return true;
    }
    const uint64_t at = e.grow_array(old_off, n * kMaplObject, todo.size() * kMaplObject);
    for (size_t k = 0; k < todo.size(); ++k) {
        const MaplObject& ob = *todo[k].first;
        const uint64_t src = at + todo[k].second * kMaplObject, dst = at + (n + k) * kMaplObject;
        std::string parent;
        uint64_t src_srt = 0;
        const uint32_t cnt = get<uint32_t>(e.data(), src + 36);
        if (!e.string_at(src + 8, parent) || !e.target(src + 40, e.data_sec, src_srt) || cnt == 0 || cnt > 16 ||
            !in_range(e.data(), src_srt, cnt * kMaplSrt)) {
            return fail(err, "mapl: unsupported donor object " + ob.clone_from_model);
        }
        align_to(e.data(), 8);
        const uint64_t srt = e.data().size();
        e.data().resize(srt + cnt * kMaplSrt, 0);
        for (uint32_t i = 0; i < cnt; ++i) {
            const uint64_t q = srt + i * kMaplSrt;
            for (uint64_t t : {0, 8}) {
                std::string tag;
                if (e.string_at(src_srt + i * kMaplSrt + t, tag)) e.point_to_string(q + t, tag);
            }
            for (int c = 0; c < 3; ++c) {
                set<float>(e.data(), q + 16 + c * 4, ob.pos[c]);
                set<float>(e.data(), q + 28 + c * 4, ob.rot[c]);
                set<float>(e.data(), q + 40 + c * 4, ob.scale[c]);
            }
        }
        std::memcpy(e.data().data() + dst + 24, e.data().data() + src + 24, 16);  // flags, tag set, count
        e.point_to_string(dst, ob.name);
        e.point_to_string(dst + 8, parent);
        e.point_to_string(dst + 16, ob.model);
        e.point_to_data(dst + 40, srt);
    }
    set<uint32_t>(e.data(), num_off, n + static_cast<uint32_t>(todo.size()));
    return repack(e.write(), packed, out, err);
}

namespace {

uint32_t crc32_of(const std::string& s, bool reversed) {
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < s.size(); ++i) {
        c ^= static_cast<uint8_t>(reversed ? s[s.size() - 1 - i] : s[i]);
        for (int k = 0; k < 8; ++k) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
    }
    return ~c;
}
uint64_t voice_key(const std::string& s) {
    return static_cast<uint64_t>(crc32_of(s, true)) << 32 | crc32_of(s, false);
}

}  // namespace

// s_voiceDataList / s_seqVoiceDataList: {ptr array, u64 count}.
//   single / variant, 528 bytes: +0 key(name, or name without _NN), +24 name, +32 key(name)
//   group, 560 bytes:            +0 +16 +48 key(name), +40 name, +544 ptr variants, +552 u64 variant count
bool patch_voice_bank(const Bytes& base, const std::vector<VoiceBankClone>& clones, Bytes& out, std::string* err) {
    Bytes raw;
    bool packed = false, changed = false;
    DataElf e;
    if (!unpack(base, raw, packed, err) || !e.parse(raw, ".data", err)) return false;
    const ElfSymbol* single_sym = e.symbol("_ZN3snd4data15s_voiceDataListE");
    const ElfSymbol* group_sym = e.symbol("_ZN3snd4data18s_seqVoiceDataListE");
    if (!single_sym || !group_sym) return fail(err, "voice bank: missing voice lists");
    const uint64_t single_list = single_sym->value, group_list = group_sym->value;

    for (const auto& c : clones) {
        if (c.clone_from.empty() || c.name.empty() || c.clone_from == c.name) continue;
        uint64_t groups = 0, singles = 0;
        const uint64_t n_groups = get<uint64_t>(e.data(), group_list + 8);
        const uint64_t n_singles = get<uint64_t>(e.data(), single_list + 8);
        const uint64_t limit = e.data().size();
        if (!e.target(group_list, e.data_sec, groups) || !e.target(single_list, e.data_sec, singles) ||
            n_groups > limit / kVoiceGroup || n_singles > limit / kVoiceEntry ||
            !in_range(e.data(), groups, n_groups * kVoiceGroup) ||
            !in_range(e.data(), singles, n_singles * kVoiceEntry)) {
            return fail(err, "voice bank: unexpected voice lists");
        }
        const std::string from = "_" + c.clone_from, to = "_" + c.name;
        const std::string from_id = from + "_", to_id = to + "_";
        auto renamed = [&](std::string s) {
            for (size_t p = 0; (p = s.find(from, p)) != std::string::npos; p += to.size()) s.replace(p, from.size(), to);
            return s;
        };
        std::vector<uint64_t> src_groups, src_singles;
        bool exists = false;
        std::string s;
        auto scan = [&](uint64_t at, uint64_t count, uint64_t size, uint64_t name, std::vector<uint64_t>& hits) {
            for (uint64_t i = 0; i < count; ++i) {
                if (!e.string_at(at + i * size + name, s)) continue;
                if (s.find(to_id) != std::string::npos) exists = true;
                if (s.find(from_id) != std::string::npos) hits.push_back(i);
            }
        };
        scan(groups, n_groups, kVoiceGroup, 40, src_groups);
        scan(singles, n_singles, kVoiceEntry, 24, src_singles);
        if (exists) continue;
        if (src_groups.empty() && src_singles.empty()) {
            return fail(err, "voice bank: " + c.clone_from + " is not in this bank");
        }

        // Copies the bytes and pointers of one entry; strings that carry the donor id are renamed.
        auto copy_entry = [&](uint64_t src, uint64_t dst, uint64_t size) {
            std::memcpy(e.data().data() + dst, e.data().data() + src, size);
            for (uint64_t o = 0; o < size; o += 8) {
                std::string str;
                uint64_t t = 0;
                if (e.string_at(src + o, str)) {
                    e.point_to_string(dst + o, renamed(str));
                } else if (e.target(src + o, e.data_sec, t)) {
                    e.point_to_data(dst + o, t);
                }
            }
        };

        singles = e.grow_array(singles, n_singles * kVoiceEntry, src_singles.size() * kVoiceEntry);
        for (size_t k = 0; k < src_singles.size(); ++k) {
            const uint64_t src = singles + src_singles[k] * kVoiceEntry, dst = singles + (n_singles + k) * kVoiceEntry;
            copy_entry(src, dst, kVoiceEntry);
            if (!e.string_at(dst + 24, s)) return fail(err, "voice bank: entry without a name");
            std::string stem = s;
            const bool numbered = get<uint64_t>(e.data(), src) != get<uint64_t>(e.data(), src + 32);
            const size_t us = s.rfind('_');
            if (numbered && us != std::string::npos && us + 1 < s.size() &&
                s.find_first_not_of("0123456789", us + 1) == std::string::npos) {
                stem = s.substr(0, us);
            }
            set<uint64_t>(e.data(), dst, voice_key(stem));
            set<uint64_t>(e.data(), dst + 32, voice_key(s));
        }
        // `groups` is read again: growing the singles never moves it, but its list pointer is the authority.
        if (!e.target(group_list, e.data_sec, groups)) return fail(err, "voice bank: lost group list");
        groups = e.grow_array(groups, n_groups * kVoiceGroup, src_groups.size() * kVoiceGroup);
        for (size_t k = 0; k < src_groups.size(); ++k) {
            const uint64_t src = groups + src_groups[k] * kVoiceGroup, dst = groups + (n_groups + k) * kVoiceGroup;
            uint64_t variants = 0;
            const uint64_t cnt = get<uint64_t>(e.data(), src + 552);
            if (!e.target(src + 544, e.data_sec, variants) || cnt > e.data().size() / kVoiceEntry ||
                !in_range(e.data(), variants, cnt * kVoiceEntry)) {
                return fail(err, "voice bank: bad variant list");
            }
            copy_entry(src, dst, kVoiceGroup);
            if (!e.string_at(dst + 40, s)) return fail(err, "voice bank: group without a name");
            for (uint64_t f : {0, 16, 48}) set<uint64_t>(e.data(), dst + f, voice_key(s));
            align_to(e.data(), 8);
            const uint64_t copy = e.data().size();
            e.data().resize(copy + cnt * kVoiceEntry, 0);
            for (uint64_t i = 0; i < cnt; ++i) {
                const uint64_t vd = copy + i * kVoiceEntry;
                copy_entry(variants + i * kVoiceEntry, vd, kVoiceEntry);
                if (!e.string_at(vd + 24, s)) return fail(err, "voice bank: variant without a name");
                set<uint64_t>(e.data(), vd, voice_key(s));
                set<uint64_t>(e.data(), vd + 32, voice_key(s));
            }
            e.relocs[e.reloc_at[dst + 544]].addend = static_cast<int64_t>(copy);
        }
        set<uint64_t>(e.data(), single_list + 8, n_singles + src_singles.size());
        set<uint64_t>(e.data(), group_list + 8, n_groups + src_groups.size());
        changed = true;
    }
    if (!changed) {
        out = base;
        return true;
    }
    return repack(e.write(), packed, out, err);
}

// Effect/Data/data_effect.elf:
//   .data:   eft::data::s_category[] (const char*, 8 bytes each)
//   .rodata: eft::data::s_data[] (336 bytes each: +0x00 name, +0x08 eset, +0x60 se, +0x70 flags,
//            +0x78..0xF7 category bitmask [1024 bits], +0xFC..0x104 float scale[3]),
//            eft::data::s_dataCount (u32), eft::data::s_categoryCount (u32).
bool patch_effect_data(const Bytes& base, const std::vector<EffectDataPatch>& patches, Bytes& out, std::string* err) {
    constexpr uint64_t kEffectEntry = 336;
    constexpr uint64_t kCatMaskOff = 0x78;
    constexpr uint64_t kCatMaskBytes = 0x80;  // 1024 bits max
    constexpr size_t kMaxCategories = kCatMaskBytes * 8;

    Bytes raw;
    bool packed = false;
    if (!unpack(base, raw, packed, err)) return false;

    // Pass 1: .data (s_category)
    std::map<std::string, size_t> cat_index;
    size_t total_cats = 0;
    bool cats_changed = false;
    {
        DataElf ed;
        if (!ed.parse(raw, ".data", err)) return false;
        const ElfSymbol* cat_sym = ed.symbol("_ZN3eft4data10s_categoryE");
        if (!cat_sym) return fail(err, "effect data: missing s_category");
        const uint64_t cat_off = cat_sym->value;
        const uint64_t n_cats = cat_sym->size / 8;
        if (!in_range(ed.data(), cat_off, n_cats * 8)) return fail(err, "effect data: bad s_category bounds");
        std::string s;
        for (uint64_t i = 0; i < n_cats; ++i) {
            if (ed.string_at(cat_off + i * 8, s)) cat_index[s] = static_cast<size_t>(i);
        }

        std::vector<std::string> new_cats;
        auto want_cat = [&](const std::string& c) {
            if (c.empty() || cat_index.count(c)) return;
            cat_index[c] = static_cast<size_t>(n_cats) + new_cats.size();
            new_cats.push_back(c);
        };
        for (const auto& p : patches) {
            for (const auto& c : p.categories) want_cat(c);
            for (const auto& e : p.effects) want_cat(e.category);
        }
        total_cats = static_cast<size_t>(n_cats) + new_cats.size();
        if (total_cats > kMaxCategories) return fail(err, "effect data: category limit (1024) exceeded");
        if (!new_cats.empty()) {
            const uint64_t arr = ed.grow_array(cat_off, n_cats * 8, new_cats.size() * 8);
            for (size_t k = 0; k < new_cats.size(); ++k) {
                ed.point_to_string(arr + (n_cats + k) * 8, new_cats[k]);
            }
            raw = ed.write();
            cats_changed = true;
        }
    }

    // Pass 2: .rodata (s_data, s_dataCount, s_categoryCount)
    bool data_changed = false;
    {
        DataElf er;
        if (!er.parse(raw, ".rodata", err)) return false;
        const ElfSymbol* data_sym = er.symbol("_ZN3eft4data6s_dataE");
        const ElfSymbol* data_cnt_sym = er.symbol("_ZN3eft4data11s_dataCountE");
        const ElfSymbol* cat_cnt_sym = er.symbol("_ZN3eft4data15s_categoryCountE");
        if (!data_sym || !data_cnt_sym || !cat_cnt_sym) return fail(err, "effect data: missing s_data symbols");
        const uint64_t data_off = data_sym->value;
        const uint64_t data_cnt_off = data_cnt_sym->value;
        const uint64_t cat_cnt_off = cat_cnt_sym->value;
        const uint32_t n_data = get<uint32_t>(er.data(), data_cnt_off);
        if (!in_range(er.data(), data_off, static_cast<uint64_t>(n_data) * kEffectEntry)) {
            return fail(err, "effect data: bad s_data bounds");
        }

        std::map<std::string, uint64_t> name_to_idx;
        std::string s;
        for (uint64_t i = 0; i < n_data; ++i) {
            if (er.string_at(data_off + i * kEffectEntry, s)) name_to_idx[s] = i;
        }

        std::vector<const EffectDataEntry*> to_add;
        std::map<std::string, uint64_t> planned = name_to_idx;
        for (const auto& p : patches) {
            for (const auto& e : p.effects) {
                if (e.name.empty() || e.clone_from.empty()) continue;
                if (planned.count(e.name)) continue;
                if (!planned.count(e.clone_from)) {
                    return fail(err, "effect data: clone_from '" + e.clone_from + "' not found");
                }
                planned[e.name] = static_cast<uint64_t>(n_data) + to_add.size();
                to_add.push_back(&e);
            }
        }

        if (cats_changed) {
            set<uint32_t>(er.data(), cat_cnt_off, static_cast<uint32_t>(total_cats));
            data_changed = true;
        }
        if (!to_add.empty()) {
            const uint64_t arr = er.grow_array(data_off, static_cast<uint64_t>(n_data) * kEffectEntry,
                                               to_add.size() * kEffectEntry);
            for (size_t k = 0; k < to_add.size(); ++k) {
                const EffectDataEntry& eff = *to_add[k];
                const uint64_t src_idx = planned[eff.clone_from];
                const uint64_t src = arr + src_idx * kEffectEntry;
                const uint64_t dst = arr + (n_data + k) * kEffectEntry;
                std::memcpy(er.data().data() + dst, er.data().data() + src, kEffectEntry);
                for (uint64_t o = 0; o < kEffectEntry; o += 8) {
                    if (er.string_at(src + o, s)) er.point_to_string(dst + o, s);
                }
                er.point_to_string(dst + 0x00, eff.name);
                er.point_to_string(dst + 0x08, eff.eset.empty() ? eff.name : eff.eset);
                if (!eff.se.empty()) er.point_to_string(dst + 0x60, eff.se);
                if (!eff.flags.empty()) er.point_to_string(dst + 0x70, eff.flags);
                if (!eff.category.empty()) {
                    const size_t cidx = cat_index[eff.category];
                    std::memset(er.data().data() + dst + kCatMaskOff, 0, kCatMaskBytes);
                    const uint64_t woff = dst + kCatMaskOff + (cidx / 32) * 4;
                    set<uint32_t>(er.data(), woff, 1u << (cidx % 32));
                }
                if (eff.has_scale) {
                    for (int i = 0; i < 3; ++i) {
                        uint32_t bits = 0;
                        std::memcpy(&bits, &eff.scale[i], sizeof(bits));
                        set<uint32_t>(er.data(), dst + 0xFC + i * 4, bits);
                    }
                }
            }
            const uint64_t total_data = static_cast<uint64_t>(n_data) + to_add.size();
            // eft::data::s_data is binary-searched by name at runtime: sort all entries (bytes + relocs) by +0x00 name.
            struct SortRow {
                std::string name;
                uint64_t old_idx;
            };
            std::vector<SortRow> order;
            order.reserve(static_cast<size_t>(total_data));
            for (uint64_t i = 0; i < total_data; ++i) {
                std::string nm;
                er.string_at(arr + i * kEffectEntry, nm);
                order.push_back({std::move(nm), i});
            }
            std::stable_sort(order.begin(), order.end(),
                             [](const SortRow& a, const SortRow& b) { return a.name < b.name; });
            std::vector<uint64_t> old_to_new(static_cast<size_t>(total_data), 0);
            for (uint64_t ni = 0; ni < total_data; ++ni) old_to_new[static_cast<size_t>(order[ni].old_idx)] = ni;

            Bytes sorted_bytes(static_cast<size_t>(total_data * kEffectEntry), 0);
            for (uint64_t ni = 0; ni < total_data; ++ni) {
                const uint64_t oi = order[ni].old_idx;
                std::memcpy(sorted_bytes.data() + ni * kEffectEntry, er.data().data() + arr + oi * kEffectEntry,
                            kEffectEntry);
            }
            std::memcpy(er.data().data() + arr, sorted_bytes.data(), sorted_bytes.size());
            const uint64_t arr_end = arr + total_data * kEffectEntry;
            for (auto& r : er.relocs) {
                if (r.offset >= arr && r.offset < arr_end) {
                    const uint64_t rel = r.offset - arr;
                    const uint64_t oi = rel / kEffectEntry;
                    const uint64_t field = rel % kEffectEntry;
                    r.offset = arr + old_to_new[static_cast<size_t>(oi)] * kEffectEntry + field;
                }
            }
            er.index_relocs();

            set<uint32_t>(er.data(), data_cnt_off, static_cast<uint32_t>(total_data));
            data_changed = true;
        }
        if (data_changed) raw = er.write();
    }

    if (!cats_changed && !data_changed) {
        out = base;
        return true;
    }
    return repack(std::move(raw), packed, out, err);
}

}  // namespace fefw_foundation
