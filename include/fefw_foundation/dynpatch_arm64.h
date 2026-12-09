// SPDX-License-Identifier: MIT
// FEFW RuntimePatcher — portable ARM64 dynamic mid-hook validator & trampoline codegen.
//
// Shared by the Switch dynamic hooking backend (nx/src/nx_dynpatch.cpp) and host unit tests
// (tests/unit_tests.cpp) so every emitted AArch64 opcode and boundary condition is verified on host.
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace fefw_foundation {
namespace dynpatch {

constexpr size_t kPoolSize = 0x10000;        // 64 KiB (16 pages) per on-demand pool
constexpr size_t kStubsOffset = 0x200;       // shared dispatcher occupies [0x000, 0x200)
constexpr size_t kStubStride = 20;           // 5 instructions per site stub
constexpr size_t kMaxPhysicalStubs = (kPoolSize - kStubsOffset) / kStubStride;  // 3,251 stubs per 64 KiB pool

// Two-level lock-free slot directory (chunks allocated lazily on demand; never moves existing chunks).
// 1,024 pointers = 8 KiB .bss -> 262,144 lock-free slots across up to 81 on-demand 64 KiB pools.
constexpr uint32_t kChunkShift = 8u;
constexpr uint32_t kChunkSize = 1u << kChunkShift;   // 256 slots per chunk
constexpr uint32_t kChunkMask = kChunkSize - 1u;
constexpr uint32_t kMaxChunks = 1024u;
constexpr uint32_t kMaxDynSlots = kMaxChunks * kChunkSize;  // 262,144
constexpr uint32_t kMaxPools =
    static_cast<uint32_t>((kMaxDynSlots + kMaxPhysicalStubs - 1u) / kMaxPhysicalStubs);  // 81

// True for AArch64 instructions whose meaning depends on their PC address and therefore cannot be
// relocated verbatim into an out-of-line stub.
inline constexpr bool is_pc_relative_insn(uint32_t insn) {
    return ((insn & 0x7C000000u) == 0x14000000u)    // B / BL
        || ((insn & 0xFF000000u) == 0x54000000u)    // B.cond / BC.cond (ARMv8.8)
        || ((insn & 0x7E000000u) == 0x34000000u)    // CBZ / CBNZ
        || ((insn & 0x7E000000u) == 0x36000000u)    // TBZ / TBNZ
        || ((insn & 0x1F000000u) == 0x10000000u)    // ADR / ADRP
        || ((insn & 0x3B000000u) == 0x18000000u);   // LDR / LDRSW / PRFM (literal)
}

// True for AArch64 Load/Store-Exclusive instructions (LDXR/LDAXR/STXR/STLXR/LDXP/LDAXP/STXP/STLXP).
// Executing hook callbacks between an LL/SC pair clears the local exclusive monitor and can livelock.
// Encoding: bits[29:23] == 0b0010000 (0x08000000 under mask 0x3F800000); does NOT match LDAR/STLR/CAS (bit 23 == 1).
inline constexpr bool is_exclusive_mem_insn(uint32_t insn) {
    return (insn & 0x3F800000u) == 0x08000000u;
}

inline constexpr bool is_unsafe_displaced_insn(uint32_t insn) {
    return insn == 0u || is_pc_relative_insn(insn) || is_exclusive_mem_insn(insn);
}

// Encode unconditional relative branch `B` (link=false) or `BL` (link=true) from `src` to `dst`.
// Valid range: [-0x08000000, +0x07FFFFFC] (signed 26-bit word offset, +-128 MiB).
inline bool encode_b(uint64_t src, uint64_t dst, bool link, uint32_t* out_insn) {
    if (!out_insn || (src & 3u) != 0 || (dst & 3u) != 0) return false;
    int64_t delta = static_cast<int64_t>(dst) - static_cast<int64_t>(src);
    if (delta < -0x08000000ll || delta >= 0x08000000ll) return false;
    uint32_t imm26 = static_cast<uint32_t>(delta >> 2) & 0x03FFFFFFu;
    *out_insn = (link ? 0x94000000u : 0x14000000u) | imm26;
    return true;
}

namespace detail {

inline void put_u32(uint8_t* buf, size_t& off, uint32_t w) {
    memcpy(buf + off, &w, 4);
    off += 4;
}

inline void put_u64(uint8_t* buf, size_t& off, uint64_t v) {
    memcpy(buf + off, &v, 8);
    off += 8;
}

// STP/LDP Xt1, Xt2, [SP, #imm] (signed 7-bit scaled by 8, imm in [-0x200, +0x1F8]).
inline constexpr uint32_t enc_stp_x_sp(uint32_t rt1, uint32_t rt2, int32_t imm) {
    uint32_t imm7 = static_cast<uint32_t>(imm / 8) & 0x7Fu;
    return 0xA9000000u | (imm7 << 15) | ((rt2 & 31u) << 10) | (31u << 5) | (rt1 & 31u);
}

inline constexpr uint32_t enc_ldp_x_sp(uint32_t rt1, uint32_t rt2, int32_t imm) {
    uint32_t imm7 = static_cast<uint32_t>(imm / 8) & 0x7Fu;
    return 0xA9400000u | (imm7 << 15) | ((rt2 & 31u) << 10) | (31u << 5) | (rt1 & 31u);
}

// STP/LDP Qt1, Qt2, [SP, #imm] (128-bit SIMD pair; signed 7-bit scaled by 16, imm in [-0x400, +0x3F0]).
inline constexpr uint32_t enc_stp_q_sp(uint32_t qt1, uint32_t qt2, int32_t imm) {
    uint32_t imm7 = static_cast<uint32_t>(imm / 16) & 0x7Fu;
    return 0xAD000000u | (imm7 << 15) | ((qt2 & 31u) << 10) | (31u << 5) | (qt1 & 31u);
}

inline constexpr uint32_t enc_ldp_q_sp(uint32_t qt1, uint32_t qt2, int32_t imm) {
    uint32_t imm7 = static_cast<uint32_t>(imm / 16) & 0x7Fu;
    return 0xAD400000u | (imm7 << 15) | ((qt2 & 31u) << 10) | (31u << 5) | (qt1 & 31u);
}

// LDR/STR Xt, [SP, #imm] (unsigned 12-bit scaled by 8, imm in [0, 0x7FF8]).
inline constexpr uint32_t enc_ldr_x_sp(uint32_t rt, uint32_t imm) {
    return 0xF9400000u | (((imm >> 3) & 0xFFFu) << 10) | (31u << 5) | (rt & 31u);
}

inline constexpr uint32_t enc_str_x_sp(uint32_t rt, uint32_t imm) {
    return 0xF9000000u | (((imm >> 3) & 0xFFFu) << 10) | (31u << 5) | (rt & 31u);
}

// ADR Xd, label (signed 21-bit byte offset).
inline constexpr uint32_t enc_adr(uint32_t rd, int32_t delta) {
    uint32_t imm = static_cast<uint32_t>(delta);
    return 0x10000000u | ((imm & 3u) << 29) | (((imm >> 2) & 0x7FFFFu) << 5) | (rd & 31u);
}

// LDR Wt, literal (32-bit PC-relative literal load; zero-extends into Xt; signed 19-bit word offset).
inline constexpr uint32_t enc_ldr_lit_w(uint32_t rt, int32_t delta) {
    uint32_t imm19 = static_cast<uint32_t>(delta >> 2) & 0x7FFFFu;
    return 0x18000000u | (imm19 << 5) | (rt & 31u);
}

// LDR Xt, literal (64-bit PC-relative literal load; signed 19-bit word offset).
inline constexpr uint32_t enc_ldr_lit_x(uint32_t rt, int32_t delta) {
    uint32_t imm19 = static_cast<uint32_t>(delta >> 2) & 0x7FFFFu;
    return 0x58000000u | (imm19 << 5) | (rt & 31u);
}

}  // namespace detail

// Emit the shared dynamic mid-hook dispatcher into `rw_buf[0 .. kStubsOffset)` for a pool starting at `base_slot`.
// Preserves x0..x30, NZCV, q0..q31, and SP across calls to `dispatch_fn(uint32_t slot, uint64_t* ctx)`.
// Computes `slot = base_slot + (x30 - (stubs_base + 8)) / 20`, supporting multiple on-demand 64 KiB pools.
// Propagates mutations to ctx[0..30] (including ctx[30] back to stub's post-ldr slot).
// Returns total bytes written (0x160 <= kStubsOffset), or 0 on invalid arguments.
inline size_t emit_dyn_common_tramp(uint8_t* rw_buf, uint64_t rx_base, uint64_t dispatch_fn_addr,
                                    uint32_t base_slot = 0) {
    if (!rw_buf || !dispatch_fn_addr || (rx_base & 7u) != 0) return 0;

    constexpr uint32_t kFrameSize = 0x310;  // 784 bytes (16-byte aligned)
    size_t off = 0;

    // 1. Allocate stack frame without modifying NZCV (`sub sp, sp, #0x310`).
    detail::put_u32(rw_buf, off, 0xD10003FFu | ((kFrameSize & 0xFFFu) << 10));

    // 2. Save x0..x29 into ctx[0..29] at [sp + 0x00 .. 0xE8].
    for (uint32_t r = 0; r < 30; r += 2) {
        detail::put_u32(rw_buf, off, detail::enc_stp_x_sp(r, r + 1, static_cast<int32_t>(r * 8)));
    }

    // 3. Copy original x30 (pushed by stub at [sp + 0x310]) into ctx[30] ([sp + 0xF0]),
    //    save stub return address x30 into [sp + 0xF8], and save NZCV into [sp + 0x100].
    detail::put_u32(rw_buf, off, detail::enc_ldr_x_sp(1, kFrameSize));  // ldr x1, [sp, #0x310]
    detail::put_u32(rw_buf, off, detail::enc_str_x_sp(1, 0xF0));        // str x1, [sp, #0xf0]
    detail::put_u32(rw_buf, off, detail::enc_str_x_sp(30, 0xF8));       // str x30, [sp, #0xf8]
    detail::put_u32(rw_buf, off, 0xD53B4210u);                          // mrs x16, nzcv
    detail::put_u32(rw_buf, off, detail::enc_str_x_sp(16, 0x100));      // str x16, [sp, #0x100]

    // 4. Save all SIMD/FP registers q0..q31 into [sp + 0x110 .. 0x30F].
    for (uint32_t q = 0; q < 32; q += 2) {
        detail::put_u32(rw_buf, off, detail::enc_stp_q_sp(q, q + 1, static_cast<int32_t>(0x110 + q * 16)));
    }

    // 5. Compute global slot index: slot = base_slot + (x30 - (stubs_base + 8)) / 20.
    //    Pass (x0 = slot, x1 = sp = &ctx[0]) to dispatch_fn_addr.
    int32_t adr_delta = static_cast<int32_t>(kStubsOffset + 8) - static_cast<int32_t>(off);
    detail::put_u32(rw_buf, off, detail::enc_adr(0, adr_delta));        // adr  x0, stubs_base + 8
    detail::put_u32(rw_buf, off, 0xCB0003C0u);                          // sub  x0, x30, x0
    detail::put_u32(rw_buf, off, 0xD2800001u | (static_cast<uint32_t>(kStubStride) << 5));  // mov x1, #20
    detail::put_u32(rw_buf, off, 0x9AC10800u);                          // udiv x0, x0, x1
    size_t ldr_base_off = off;
    detail::put_u32(rw_buf, off, 0xD503201Fu);                          // placeholder for ldr w1, literal_base_slot
    detail::put_u32(rw_buf, off, 0x8B010000u);                          // add  x0, x0, x1
    detail::put_u32(rw_buf, off, 0x910003E1u);                          // add  x1, sp, #0  (mov x1, sp)
    size_t ldr_lit_off = off;
    detail::put_u32(rw_buf, off, 0xD503201Fu);                          // placeholder for ldr x16, literal_dispatch_fn
    detail::put_u32(rw_buf, off, 0xD63F0200u);                          // blr  x16

    // 6. Restore q30..q0.
    for (int32_t q = 30; q >= 0; q -= 2) {
        detail::put_u32(rw_buf, off,
                        detail::enc_ldp_q_sp(static_cast<uint32_t>(q), static_cast<uint32_t>(q + 1), 0x110 + q * 16));
    }

    // 7. Restore NZCV, propagate ctx[30] back to [sp + 0x310], reload stub return addr x30.
    //    None of the following ldr/ldp/add/ret instructions modify NZCV.
    detail::put_u32(rw_buf, off, detail::enc_ldr_x_sp(16, 0x100));      // ldr x16, [sp, #0x100]
    detail::put_u32(rw_buf, off, 0xD51B4210u);                          // msr nzcv, x16
    detail::put_u32(rw_buf, off, detail::enc_ldr_x_sp(1, 0xF0));        // ldr x1, [sp, #0xf0]
    detail::put_u32(rw_buf, off, detail::enc_str_x_sp(1, kFrameSize));  // str x1, [sp, #0x310]
    detail::put_u32(rw_buf, off, detail::enc_ldr_x_sp(30, 0xF8));       // ldr x30, [sp, #0xf8]

    // 8. Restore x28..x0 (including any callback writes to ctx[0..29]), release frame, return to stub+8.
    for (int32_t r = 28; r >= 0; r -= 2) {
        detail::put_u32(rw_buf, off,
                        detail::enc_ldp_x_sp(static_cast<uint32_t>(r), static_cast<uint32_t>(r + 1), r * 8));
    }
    detail::put_u32(rw_buf, off, 0x910003FFu | ((kFrameSize & 0xFFFu) << 10));  // add sp, sp, #0x310
    detail::put_u32(rw_buf, off, 0xD65F03C0u);                                  // ret

    // 9. Emit 4-byte `base_slot` literal (4B-aligned) and 8-byte `dispatch_fn_addr` literal (8B-aligned).
    size_t base_lit_off = off;
    detail::put_u32(rw_buf, off, base_slot);
    if (off & 7u) detail::put_u32(rw_buf, off, 0xD503201Fu);  // nop pad if needed for 8B alignment
    size_t fn_lit_off = off;
    detail::put_u64(rw_buf, off, dispatch_fn_addr);

    if (off > kStubsOffset) return 0;

    // Backpatch literal loads.
    uint32_t ldr_base =
        detail::enc_ldr_lit_w(1, static_cast<int32_t>(base_lit_off) - static_cast<int32_t>(ldr_base_off));
    uint32_t ldr_fn = detail::enc_ldr_lit_x(16, static_cast<int32_t>(fn_lit_off) - static_cast<int32_t>(ldr_lit_off));
    memcpy(rw_buf + ldr_base_off, &ldr_base, 4);
    memcpy(rw_buf + ldr_lit_off, &ldr_fn, 4);
    return off;
}

// Emit a 20-byte per-site dynamic stub into `rw_buf[0..20)`.
//   +0x00: str x30, [sp, #-0x10]!
//   +0x04: bl  common_rx
//   +0x08: ldr x30, [sp], #0x10
//   +0x0C: <displaced_insn>
//   +0x10: b   resume_va
inline bool emit_dyn_site_stub(uint8_t* rw_buf, uint64_t stub_rx, uint64_t common_rx, uint32_t displaced_insn,
                               uint64_t resume_va) {
    if (!rw_buf || is_unsafe_displaced_insn(displaced_insn)) return false;
    uint32_t bl_common = 0;
    uint32_t b_resume = 0;
    if (!encode_b(stub_rx + 0x04, common_rx, true, &bl_common)) return false;
    if (!encode_b(stub_rx + 0x10, resume_va, false, &b_resume)) return false;

    size_t off = 0;
    detail::put_u32(rw_buf, off, 0xF81F0FFEu);     // str x30, [sp, #-0x10]!
    detail::put_u32(rw_buf, off, bl_common);       // bl  common_rx
    detail::put_u32(rw_buf, off, 0xF84107FEu);     // ldr x30, [sp], #0x10
    detail::put_u32(rw_buf, off, displaced_insn);  // <displaced_insn>
    detail::put_u32(rw_buf, off, b_resume);        // b   resume_va
    return off == kStubStride;
}

// Half-open virtual address interval [lo, hi).
struct VaSpan {
    uint64_t lo;
    uint64_t hi;
};

// Subtract `excludes[0..nexcl)` from page-aligned `avail`, writing surviving page-aligned sub-spans
// into `out[0..max_out)` and returning the count. Used by the Switch dynamic hooking backend to keep
// SharedCode / AliasCode / CodeMemory mappings inside AslrRegion and strictly outside AliasRegion
// and HeapRegion (per Horizon OS KPageTableBase::CanContain).
inline size_t subtract_va_spans(VaSpan avail, const VaSpan* excludes, size_t nexcl, VaSpan* out, size_t max_out) {
    if (!out || max_out == 0) return 0;
    uint64_t lo = (avail.lo + 0xFFFull) & ~uint64_t(0xFFFull);
    uint64_t hi = avail.hi & ~uint64_t(0xFFFull);
    if (hi <= lo) return 0;

    constexpr size_t kCap = 16;
    VaSpan cur[kCap];
    cur[0] = {lo, hi};
    size_t ncur = 1;

    for (size_t e = 0; e < nexcl && ncur > 0; ++e) {
        if (!excludes || excludes[e].hi <= excludes[e].lo) continue;
        VaSpan next[kCap];
        size_t nnext = 0;
        for (size_t s = 0; s < ncur; ++s) {
            uint64_t slo = cur[s].lo;
            uint64_t shi = cur[s].hi;
            if (shi <= excludes[e].lo || slo >= excludes[e].hi) {
                if (nnext < kCap) next[nnext++] = {slo, shi};
            } else {
                if (excludes[e].lo > slo && nnext < kCap) {
                    uint64_t cut = excludes[e].lo & ~uint64_t(0xFFFull);
                    if (cut > slo) next[nnext++] = {slo, cut};
                }
                if (shi > excludes[e].hi && nnext < kCap) {
                    uint64_t cut = (excludes[e].hi + 0xFFFull) & ~uint64_t(0xFFFull);
                    if (cut >= excludes[e].hi && shi > cut) next[nnext++] = {cut, shi};
                }
            }
        }
        for (size_t s = 0; s < nnext; ++s) cur[s] = next[s];
        ncur = nnext;
    }

    size_t count = ncur < max_out ? ncur : max_out;
    for (size_t i = 0; i < count; ++i) out[i] = cur[i];
    return count;
}

// Pick the lowest (`prefer_high == false`) or highest (`prefer_high == true`) page-aligned address
// of size `size` from `spans[0..nspans)`, or 0 if none fits.
inline uint64_t pick_va_gap(const VaSpan* spans, size_t nspans, size_t size, bool prefer_high) {
    if (!spans || size == 0 || (size & 0xFFFu) != 0) return 0;
    uint64_t best = 0;
    for (size_t i = 0; i < nspans; ++i) {
        if (spans[i].hi > spans[i].lo && spans[i].hi - spans[i].lo >= size) {
            if (!prefer_high) return spans[i].lo;
            uint64_t cand = spans[i].hi - size;
            if (cand > best) best = cand;
        }
    }
    return best;
}

}  // namespace dynpatch
}  // namespace fefw_foundation
