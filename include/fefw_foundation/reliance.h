// SPDX-License-Identifier: MIT
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace fefw_foundation {

struct RelianceLoad {
    uint32_t va;
    uint32_t insn;
};

// Check the mapped instructions, not just the profile. Another patch may have overwritten one of them.
template <typename Readable>
bool unsigned_reliance_loads(uintptr_t base, const RelianceLoad (&loads)[4], Readable readable) {
    if (!base) return false;
    for (const auto& load : loads) {
        const uintptr_t addr = base + load.va;
        if (addr < base || !readable(addr, sizeof(uint32_t)) ||
            *reinterpret_cast<const uint32_t*>(addr) != load.insn) return false;
    }
    return true;
}

// The four loads of one game version.
struct RelianceProfile {
    const char* build_id;
    RelianceLoad loads[4];
};

// Which game version is mapped at `base`, or nullptr. The loads may be the original signed ones (LDRSH Wt) or the
// patched unsigned ones (LDRH Wt): the two differ in bit 23 only.
template <size_t N, typename Readable>
const char* identify_build(uintptr_t base, const RelianceProfile (&profiles)[N], Readable readable) {
    if (!base) return nullptr;
    constexpr uint32_t kSigned = 1u << 23;
    for (const auto& p : profiles) {
        bool match = true;
        for (const auto& load : p.loads) {
            const uintptr_t addr = base + load.va;
            match = match && addr >= base && readable(addr, sizeof(uint32_t)) &&
                    (*reinterpret_cast<const uint32_t*>(addr) | kSigned) == (load.insn | kSigned);
        }
        if (match) return p.build_id;
    }
    return nullptr;
}

}  // namespace fefw_foundation
