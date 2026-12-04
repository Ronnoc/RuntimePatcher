// SPDX-License-Identifier: MIT
// FEFW RuntimePatcher — Switch dynamic runtime code patching backend (Route B).
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "fefw_foundation/plugin_host_core.h"

namespace fefw_nx {
namespace dynpatch {

// Idempotently probes Horizon OS code-patching SVCs and allocates the 64 KiB dual-mapped (RW + RX)
// trampoline pool within +-128 MiB of [main_base, main_base + main_text_size).
// Returns true if dynamic patching is active and ready.
bool init(uintptr_t main_base, size_t main_text_size);

bool is_ready();

// Read-only pre-flight check (caller must hold g_reg_lock): returns true iff `install_site`
// would accept `main_rel_va` / `expected_insn` without mutating any slot or code page.
bool can_install_site(uintptr_t main_rel_va, uint32_t expected_insn);

// Installs (or retrieves an existing) dynamic mid-hook slot at `main_base + main_rel_va`.
// Caller must hold g_reg_lock. If `expected_insn != 0`, verifies the original instruction matches.
// On success writes the slot's OrderedMidHookList* to `*out_list` and returns the slot index (>= 0);
// on failure returns -1.
int install_site(uintptr_t main_rel_va, uint32_t expected_insn, fefw_foundation::OrderedMidHookList** out_list);

}  // namespace dynpatch
}  // namespace fefw_nx
