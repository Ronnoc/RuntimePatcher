// SPDX-License-Identifier: MIT
// Generic Nintendo Switch (Switch 1 & Switch 2) NPDM Kernel Access Control (KAC) SVC patcher.
//
// Clean-room C++ port of tools/npdm_patcher.py (byte-for-byte identical output).
// Enables the 7 privileged memory-management SVCs required for Route B runtime dynamic code patching
// in both ACI0 and ACID KAC tables without containing any game data or keys:
//   0x4B (svcCreateCodeMemory), 0x4C (svcControlCodeMemory),
//   0x73 (svcSetProcessMemoryPermission), 0x74 (svcMapProcessMemory),
//   0x75 (svcUnmapProcessMemory), 0x77 (svcMapProcessCodeMemory),
//   0x78 (svcUnmapProcessCodeMemory).
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace fefw_foundation {
namespace npdm {

inline constexpr size_t kMaxNpdmBytes = 16u << 20;  // 16 MiB sanity cap (real NPDMs are ~1-64 KiB)

inline constexpr std::array<uint32_t, 7> kDynpatchRequiredSvcs = {
    0x4Bu,  // svcCreateCodeMemory
    0x4Cu,  // svcControlCodeMemory
    0x73u,  // svcSetProcessMemoryPermission
    0x74u,  // svcMapProcessMemory
    0x75u,  // svcUnmapProcessMemory
    0x77u,  // svcMapProcessCodeMemory
    0x78u,  // svcUnmapProcessCodeMemory
};

namespace detail {

inline size_t align16(size_t n) { return (n + 0xFu) & ~size_t(0xFu); }

inline uint32_t rd_u32(const uint8_t* p, size_t off) {
    uint32_t v = 0;
    std::memcpy(&v, p + off, 4);
    return v;
}

inline void wr_u32(uint8_t* p, size_t off, uint32_t v) { std::memcpy(p + off, &v, 4); }

inline bool is_svc_access_desc(uint32_t w) { return (w & 0x1Fu) == 0x0Fu; }
inline uint32_t svc_desc_group(uint32_t w) { return (w >> 29) & 0x7u; }
inline uint32_t svc_desc_mask(uint32_t w) { return (w >> 5) & 0xFFFFFFu; }

inline uint32_t make_svc_desc(uint32_t group, uint32_t mask) {
    return ((group & 7u) << 29) | ((mask & 0xFFFFFFu) << 5) | 0x0Fu;
}

inline bool check_slice(size_t buf_len, uint64_t off, uint64_t sz, const char* label, std::string* err) {
    if (off > buf_len || sz > buf_len || off + sz > buf_len) {
        if (err) *err = std::string(label) + " range out of bounds";
        return false;
    }
    return true;
}

inline bool locate_acid_magic(const uint8_t* acid, size_t acid_len, size_t* out_magic_off, size_t* out_sig_len,
                              std::string* err) {
    constexpr std::array<std::pair<size_t, size_t>, 2> kLayouts = {{{0x200u, 0x100u}, {0x300u, 0x180u}}};
    for (const auto& [magic_off, sig_len] : kLayouts) {
        if (magic_off + 0x40u <= acid_len && std::memcmp(acid + magic_off, "ACID", 4) == 0) {
            *out_magic_off = magic_off;
            *out_sig_len = sig_len;
            return true;
        }
    }
    if (err) *err = "ACID magic not found at expected Switch 1 (0x200) or Switch 2 (0x300) offset";
    return false;
}

}  // namespace detail

inline bool parse_kac_svcs(const uint8_t* kac, size_t len, std::set<uint32_t>* out_svcs, std::string* err = nullptr) {
    if (len % 4 != 0) {
        if (err) *err = "KAC size is not 4-byte aligned";
        return false;
    }
    std::set<uint32_t> seen_groups;
    std::set<uint32_t> svcs;
    for (size_t off = 0; off < len; off += 4) {
        uint32_t w = detail::rd_u32(kac, off);
        if (detail::is_svc_access_desc(w)) {
            uint32_t g = detail::svc_desc_group(w);
            if (!seen_groups.insert(g).second) {
                if (err) *err = "duplicate SvcAccess descriptor for group " + std::to_string(g);
                return false;
            }
            uint32_t mask = detail::svc_desc_mask(w);
            for (uint32_t bit = 0; bit < 24; ++bit) {
                if (mask & (1u << bit)) svcs.insert(g * 24u + bit);
            }
        }
    }
    if (out_svcs) *out_svcs = std::move(svcs);
    return true;
}

inline bool patch_kac_bytes(const uint8_t* kac, size_t len, const std::vector<uint32_t>& required_svcs,
                            std::vector<uint8_t>* out, std::string* err = nullptr) {
    if (!parse_kac_svcs(kac, len, nullptr, err)) return false;
    std::vector<uint32_t> words;
    words.reserve(len / 4 + 8);
    for (size_t off = 0; off < len; off += 4) words.push_back(detail::rd_u32(kac, off));

    std::map<uint32_t, uint32_t> need_by_group;
    for (uint32_t svc : required_svcs) {
        if (svc >= 192u) {
            if (err) *err = "SVC number out of KAC range";
            return false;
        }
        need_by_group[svc / 24u] |= (1u << (svc % 24u));
    }

    std::map<uint32_t, size_t> existing_groups;
    for (size_t i = 0; i < words.size(); ++i) {
        if (detail::is_svc_access_desc(words[i])) {
            existing_groups[detail::svc_desc_group(words[i])] = i;
        }
    }

    for (const auto& [g, add_mask] : need_by_group) {
        auto it = existing_groups.find(g);
        if (it != existing_groups.end()) {
            uint32_t cur_mask = detail::svc_desc_mask(words[it->second]);
            words[it->second] = detail::make_svc_desc(g, cur_mask | add_mask);
        } else {
            words.push_back(detail::make_svc_desc(g, add_mask));
        }
    }

    out->resize(words.size() * 4);
    for (size_t i = 0; i < words.size(); ++i) detail::wr_u32(out->data(), i * 4, words[i]);
    return true;
}

namespace detail {

inline bool rebuild_container(const uint8_t* container, size_t len, size_t hdr_magic_off,
                              const std::vector<uint32_t>& required_svcs, std::vector<uint8_t>* out,
                              std::string* err) {
    const size_t hdr_end = hdr_magic_off + 0x40u;
    if (hdr_end > len) {
        if (err) *err = "NPDM container truncated before sub-section table";
        return false;
    }
    const uint32_t fs_off = rd_u32(container, hdr_magic_off + 0x20u);
    const uint32_t fs_sz = rd_u32(container, hdr_magic_off + 0x24u);
    const uint32_t sac_off = rd_u32(container, hdr_magic_off + 0x28u);
    const uint32_t sac_sz = rd_u32(container, hdr_magic_off + 0x2Cu);
    const uint32_t kac_off = rd_u32(container, hdr_magic_off + 0x30u);
    const uint32_t kac_sz = rd_u32(container, hdr_magic_off + 0x34u);
    if (!check_slice(len, fs_off, fs_sz, "FAC", err) || !check_slice(len, sac_off, sac_sz, "SAC", err) ||
        !check_slice(len, kac_off, kac_sz, "KAC", err)) {
        return false;
    }

    std::vector<uint8_t> new_kac;
    if (!patch_kac_bytes(container + kac_off, kac_sz, required_svcs, &new_kac, err)) return false;

    struct Span {
        uint32_t start;
        uint32_t end;
        const char* name;
    };
    std::vector<Span> non_empty;
    if (fs_sz > 0) non_empty.push_back({fs_off, fs_off + fs_sz, "fac"});
    if (sac_sz > 0) non_empty.push_back({sac_off, sac_off + sac_sz, "sac"});
    if (kac_sz > 0) non_empty.push_back({kac_off, kac_off + kac_sz, "kac"});
    std::sort(non_empty.begin(), non_empty.end(), [](const Span& a, const Span& b) {
        if (a.start != b.start) return a.start < b.start;
        return a.end < b.end;
    });
    size_t prev_end = hdr_end;
    for (const auto& sp : non_empty) {
        if (sp.start < prev_end) {
            if (err) *err = std::string("NPDM sub-section ") + sp.name + " overlaps preceding data";
            return false;
        }
        prev_end = sp.end;
    }

    if (new_kac.size() == kac_sz && (kac_sz == 0 || std::memcmp(new_kac.data(), container + kac_off, kac_sz) == 0)) {
        out->assign(container, container + len);
        return true;
    }

    struct Section {
        int id;  // 0=fac, 1=sac, 2=kac (stable tie-break order)
        uint32_t orig_off;
        std::vector<uint8_t> data;
    };
    std::vector<Section> sections;
    sections.push_back({0, fs_off, std::vector<uint8_t>(container + fs_off, container + fs_off + fs_sz)});
    sections.push_back({1, sac_off, std::vector<uint8_t>(container + sac_off, container + sac_off + sac_sz)});
    sections.push_back({2, kac_off, std::move(new_kac)});
    std::stable_sort(sections.begin(), sections.end(),
                     [](const Section& a, const Section& b) { return a.orig_off < b.orig_off; });

    std::vector<uint8_t> buf(container, container + hdr_end);
    uint32_t new_off[3] = {0, 0, 0};
    uint32_t new_sz[3] = {0, 0, 0};
    for (const auto& s : sections) {
        if (s.data.empty()) {
            new_off[s.id] = static_cast<uint32_t>(buf.size());
            new_sz[s.id] = 0;
            continue;
        }
        size_t padded = align16(buf.size());
        buf.resize(padded, 0u);
        new_off[s.id] = static_cast<uint32_t>(buf.size());
        new_sz[s.id] = static_cast<uint32_t>(s.data.size());
        buf.insert(buf.end(), s.data.begin(), s.data.end());
    }

    wr_u32(buf.data(), hdr_magic_off + 0x20u, new_off[0]);
    wr_u32(buf.data(), hdr_magic_off + 0x24u, new_sz[0]);
    wr_u32(buf.data(), hdr_magic_off + 0x28u, new_off[1]);
    wr_u32(buf.data(), hdr_magic_off + 0x2Cu, new_sz[1]);
    wr_u32(buf.data(), hdr_magic_off + 0x30u, new_off[2]);
    wr_u32(buf.data(), hdr_magic_off + 0x34u, new_sz[2]);
    *out = std::move(buf);
    return true;
}

}  // namespace detail

inline bool inspect_npdm_svcs(const uint8_t* data, size_t len, std::set<uint32_t>* out_aci0,
                              std::set<uint32_t>* out_acid, std::string* err = nullptr) {
    if (!data || len < 0x80u || len > kMaxNpdmBytes || std::memcmp(data, "META", 4) != 0) {
        if (err) *err = (!data || len > kMaxNpdmBytes) ? "invalid NPDM buffer or size exceeds 16 MiB limit"
                                                       : "not a valid NPDM (missing META header)";
        return false;
    }
    const uint32_t aci_off = detail::rd_u32(data, 0x70u);
    const uint32_t aci_sz = detail::rd_u32(data, 0x74u);
    const uint32_t acid_off = detail::rd_u32(data, 0x78u);
    const uint32_t acid_sz = detail::rd_u32(data, 0x7Cu);
    if (!detail::check_slice(len, aci_off, aci_sz, "ACI0", err) ||
        !detail::check_slice(len, acid_off, acid_sz, "ACID", err)) {
        return false;
    }
    const uint8_t* aci = data + aci_off;
    const uint8_t* acid = data + acid_off;
    if (aci_sz < 0x40u || std::memcmp(aci, "ACI0", 4) != 0) {
        if (err) *err = "invalid ACI0 magic";
        return false;
    }
    size_t acid_magic_off = 0, sig_len = 0;
    if (!detail::locate_acid_magic(acid, acid_sz, &acid_magic_off, &sig_len, err)) return false;

    const uint32_t aci_fac_off = detail::rd_u32(aci, 0x20u);
    const uint32_t aci_fac_sz = detail::rd_u32(aci, 0x24u);
    const uint32_t aci_sac_off = detail::rd_u32(aci, 0x28u);
    const uint32_t aci_sac_sz = detail::rd_u32(aci, 0x2Cu);
    const uint32_t aci_kac_off = detail::rd_u32(aci, 0x30u);
    const uint32_t aci_kac_sz = detail::rd_u32(aci, 0x34u);
    const uint32_t acid_fac_off = detail::rd_u32(acid, acid_magic_off + 0x20u);
    const uint32_t acid_fac_sz = detail::rd_u32(acid, acid_magic_off + 0x24u);
    const uint32_t acid_sac_off = detail::rd_u32(acid, acid_magic_off + 0x28u);
    const uint32_t acid_sac_sz = detail::rd_u32(acid, acid_magic_off + 0x2Cu);
    const uint32_t acid_kac_off = detail::rd_u32(acid, acid_magic_off + 0x30u);
    const uint32_t acid_kac_sz = detail::rd_u32(acid, acid_magic_off + 0x34u);
    if (!detail::check_slice(aci_sz, aci_fac_off, aci_fac_sz, "ACI0.FAC", err) ||
        !detail::check_slice(aci_sz, aci_sac_off, aci_sac_sz, "ACI0.SAC", err) ||
        !detail::check_slice(aci_sz, aci_kac_off, aci_kac_sz, "ACI0.KAC", err) ||
        !detail::check_slice(acid_sz, acid_fac_off, acid_fac_sz, "ACID.FAC", err) ||
        !detail::check_slice(acid_sz, acid_sac_off, acid_sac_sz, "ACID.SAC", err) ||
        !detail::check_slice(acid_sz, acid_kac_off, acid_kac_sz, "ACID.KAC", err)) {
        return false;
    }
    if (!parse_kac_svcs(aci + aci_kac_off, aci_kac_sz, out_aci0, err)) return false;
    if (!parse_kac_svcs(acid + acid_kac_off, acid_kac_sz, out_acid, err)) return false;
    return true;
}

inline bool patch_npdm_bytes(const uint8_t* data, size_t len, std::vector<uint8_t>* out,
                             std::string* err = nullptr,
                             const std::vector<uint32_t>& required_svcs =
                                 std::vector<uint32_t>(kDynpatchRequiredSvcs.begin(), kDynpatchRequiredSvcs.end())) {
    if (!data || len < 0x80u || len > kMaxNpdmBytes || std::memcmp(data, "META", 4) != 0) {
        if (err) *err = (!data || len > kMaxNpdmBytes) ? "invalid NPDM buffer or size exceeds 16 MiB limit"
                                                       : "not a valid NPDM (missing META header)";
        return false;
    }
    const uint32_t aci_off = detail::rd_u32(data, 0x70u);
    const uint32_t aci_sz = detail::rd_u32(data, 0x74u);
    const uint32_t acid_off = detail::rd_u32(data, 0x78u);
    const uint32_t acid_sz = detail::rd_u32(data, 0x7Cu);
    if (!detail::check_slice(len, aci_off, aci_sz, "ACI0", err) ||
        !detail::check_slice(len, acid_off, acid_sz, "ACID", err)) {
        return false;
    }
    if (aci_off < 0x80u || acid_off < 0x80u) {
        if (err) *err = "ACI0/ACID overlaps META header";
        return false;
    }
    if (uint64_t(aci_off) < uint64_t(acid_off) + acid_sz && uint64_t(acid_off) < uint64_t(aci_off) + aci_sz) {
        if (err) *err = "ACI0 and ACID overlap";
        return false;
    }

    const uint8_t* aci = data + aci_off;
    const uint8_t* acid = data + acid_off;
    if (aci_sz < 0x40u || std::memcmp(aci, "ACI0", 4) != 0) {
        if (err) *err = "invalid ACI0 magic";
        return false;
    }
    size_t acid_magic_off = 0, sig_len = 0;
    if (!detail::locate_acid_magic(acid, acid_sz, &acid_magic_off, &sig_len, err)) return false;

    std::vector<uint8_t> new_aci;
    std::vector<uint8_t> new_acid;
    if (!detail::rebuild_container(aci, aci_sz, 0, required_svcs, &new_aci, err)) return false;
    if (!detail::rebuild_container(acid, acid_sz, acid_magic_off, required_svcs, &new_acid, err)) return false;

    const bool aci_same = (new_aci.size() == aci_sz && std::memcmp(new_aci.data(), aci, aci_sz) == 0);
    const bool acid_same = (new_acid.size() == acid_sz && std::memcmp(new_acid.data(), acid, acid_sz) == 0);

    std::vector<uint8_t> result;
    if (aci_same && acid_same) {
        result.assign(data, data + len);
    } else {
        // ACID.size covers bytes after the RSA signature (pubkey + ACID body).
        detail::wr_u32(new_acid.data(), acid_magic_off + 4u, static_cast<uint32_t>(new_acid.size() - sig_len));

        struct Container {
            int id;  // 0=aci, 1=acid
            uint32_t orig_off;
            std::vector<uint8_t>* blob;
        };
        std::array<Container, 2> containers = {{{0, aci_off, &new_aci}, {1, acid_off, &new_acid}}};
        std::stable_sort(containers.begin(), containers.end(),
                         [](const Container& a, const Container& b) { return a.orig_off < b.orig_off; });

        result.assign(data, data + 0x80u);
        uint32_t n_off[2] = {0, 0};
        uint32_t n_sz[2] = {0, 0};
        for (const auto& c : containers) {
            result.resize(detail::align16(result.size()), 0u);
            n_off[c.id] = static_cast<uint32_t>(result.size());
            n_sz[c.id] = static_cast<uint32_t>(c.blob->size());
            result.insert(result.end(), c.blob->begin(), c.blob->end());
        }
        detail::wr_u32(result.data(), 0x70u, n_off[0]);
        detail::wr_u32(result.data(), 0x74u, n_sz[0]);
        detail::wr_u32(result.data(), 0x78u, n_off[1]);
        detail::wr_u32(result.data(), 0x7Cu, n_sz[1]);
    }

    // Post-patch invariant verification.
    std::set<uint32_t> aci_svcs, acid_svcs;
    if (!inspect_npdm_svcs(result.data(), result.size(), &aci_svcs, &acid_svcs, err)) return false;
    for (uint32_t svc : required_svcs) {
        if (!aci_svcs.count(svc) || !acid_svcs.count(svc)) {
            if (err) *err = "post-patch NPDM verification failed: missing required SVCs";
            return false;
        }
    }

    *out = std::move(result);
    return true;
}

inline bool has_all_required_svcs(const std::set<uint32_t>& aci_svcs, const std::set<uint32_t>& acid_svcs) {
    for (uint32_t svc : kDynpatchRequiredSvcs) {
        if (!aci_svcs.count(svc) || !acid_svcs.count(svc)) return false;
    }
    return true;
}

}  // namespace npdm
}  // namespace fefw_foundation
