// SPDX-License-Identifier: MIT
#pragma once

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

}  // namespace fefw_foundation
