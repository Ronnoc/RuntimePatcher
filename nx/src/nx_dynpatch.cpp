// SPDX-License-Identifier: MIT
// FEFW RuntimePatcher — Switch dynamic runtime code patching backend (Route B).
//
// Uses Horizon OS dual-mapping SVCs (svcMapProcessMemory + svcMapProcessCodeMemory / svcCreateCodeMemory)
// enabled by a patched exefs/main.npdm to allocate on-demand 64 KiB RW+RX trampoline pools within +-128 MiB
// of `main` and a two-level lock-free chunked slot directory, patching `main`'s .text lazily without ever
// revoking R-X permission from live `main` pages.
#include "nx_dynpatch.h"

#if defined(FEFW_HOOK_MODE_DYNAMIC) && FEFW_HOOK_MODE_DYNAMIC

#include <stdlib.h>
#include <string.h>

#include "fefw_foundation/dynpatch_arm64.h"
#include "nx_runtime.h"

namespace fefw_nx {
namespace dynpatch {

namespace {

using namespace fefw_foundation::dynpatch;

constexpr uint32_t kCurProcessHandle = 0xFFFF8001u;
constexpr uint32_t kInfoAliasRegionAddress = 2u;
constexpr uint32_t kInfoAliasRegionSize = 3u;
constexpr uint32_t kInfoHeapRegionAddress = 4u;
constexpr uint32_t kInfoHeapRegionSize = 5u;
constexpr uint32_t kInfoAslrRegionAddress = 12u;
constexpr uint32_t kInfoAslrRegionSize = 13u;
constexpr uint32_t kInfoMesosphereCurrentProcess = 65001u;

constexpr uint32_t kMemStateFree = 0u;
constexpr uint32_t kMemStateNormal = 5u;
constexpr uint32_t kPermRW = 3u;
constexpr uint32_t kPermRX = 5u;

constexpr uint32_t kCodeMapOpMapOwner = 0u;
constexpr uint32_t kCodeMapOpMapSlave = 1u;
constexpr uint32_t kCodeMapOpUnmapOwner = 2u;
constexpr uint32_t kCodeMapOpUnmapSlave = 3u;

constexpr uintptr_t kMaxBranchSpan = 0x07F00000ull;  // safe margin inside ARM64 +-128 MiB (0x08000000)
constexpr int kMaxActiveThreadsPerSite = 8;

// ------------------------------------------------------------------------------------------------
// Verified Horizon OS SVC wrappers (full x0..x7 clobber lists per Horizon kernel return ABI)
// ------------------------------------------------------------------------------------------------
uint32_t svc_close_handle(uint32_t handle) {
    register uint64_t x0 asm("x0") = handle;
    asm volatile("svc 0x16"
                 : "+r"(x0)
                 :
                 : "x1", "x2", "x3", "x4", "x5", "x6", "x7", "memory");
    return static_cast<uint32_t>(x0);
}

uint32_t svc_get_info(uint64_t* out, uint32_t info_type, uint32_t handle, uint64_t sub_id) {
    register uint64_t x0 asm("x0");
    register uint64_t x1 asm("x1") = info_type;
    register uint64_t x2 asm("x2") = handle;
    register uint64_t x3 asm("x3") = sub_id;
    asm volatile("svc 0x29"
                 : "=r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)
                 :
                 : "x4", "x5", "x6", "x7", "memory");
    if (out) *out = x1;
    return static_cast<uint32_t>(x0);
}

uint32_t svc_create_code_memory(uint32_t* out_handle, uintptr_t src_addr, size_t size) {
    register uint64_t x0 asm("x0");
    register uint64_t x1 asm("x1") = src_addr;
    register uint64_t x2 asm("x2") = size;
    asm volatile("svc 0x4b"
                 : "=r"(x0), "+r"(x1), "+r"(x2)
                 :
                 : "x3", "x4", "x5", "x6", "x7", "memory");
    if (out_handle) *out_handle = static_cast<uint32_t>(x1);
    return static_cast<uint32_t>(x0);
}

uint32_t svc_control_code_memory(uint32_t handle, uint32_t op, uintptr_t dst_addr, size_t size, uint32_t perm) {
    register uint64_t x0 asm("x0") = handle;
    register uint64_t x1 asm("x1") = op;
    register uint64_t x2 asm("x2") = dst_addr;
    register uint64_t x3 asm("x3") = size;
    register uint64_t x4 asm("x4") = perm;
    asm volatile("svc 0x4c"
                 : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4)
                 :
                 : "x5", "x6", "x7", "memory");
    return static_cast<uint32_t>(x0);
}

uint32_t svc_set_process_memory_permission(uint32_t proc, uintptr_t addr, size_t size, uint32_t perm) {
    register uint64_t x0 asm("x0") = proc;
    register uint64_t x1 asm("x1") = addr;
    register uint64_t x2 asm("x2") = size;
    register uint64_t x3 asm("x3") = perm;
    asm volatile("svc 0x73"
                 : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)
                 :
                 : "x4", "x5", "x6", "x7", "memory");
    return static_cast<uint32_t>(x0);
}

uint32_t svc_map_process_memory(uintptr_t dst_addr, uint32_t proc, uintptr_t src_addr, size_t size) {
    register uint64_t x0 asm("x0") = dst_addr;
    register uint64_t x1 asm("x1") = proc;
    register uint64_t x2 asm("x2") = src_addr;
    register uint64_t x3 asm("x3") = size;
    asm volatile("svc 0x74"
                 : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)
                 :
                 : "x4", "x5", "x6", "x7", "memory");
    return static_cast<uint32_t>(x0);
}

uint32_t svc_unmap_process_memory(uintptr_t dst_addr, uint32_t proc, uintptr_t src_addr, size_t size) {
    register uint64_t x0 asm("x0") = dst_addr;
    register uint64_t x1 asm("x1") = proc;
    register uint64_t x2 asm("x2") = src_addr;
    register uint64_t x3 asm("x3") = size;
    asm volatile("svc 0x75"
                 : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)
                 :
                 : "x4", "x5", "x6", "x7", "memory");
    return static_cast<uint32_t>(x0);
}

uint32_t svc_map_process_code_memory(uint32_t proc, uintptr_t dst_addr, uintptr_t src_addr, size_t size) {
    register uint64_t x0 asm("x0") = proc;
    register uint64_t x1 asm("x1") = dst_addr;
    register uint64_t x2 asm("x2") = src_addr;
    register uint64_t x3 asm("x3") = size;
    asm volatile("svc 0x77"
                 : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)
                 :
                 : "x4", "x5", "x6", "x7", "memory");
    return static_cast<uint32_t>(x0);
}

uint32_t svc_unmap_process_code_memory(uint32_t proc, uintptr_t dst_addr, uintptr_t src_addr, size_t size) {
    register uint64_t x0 asm("x0") = proc;
    register uint64_t x1 asm("x1") = dst_addr;
    register uint64_t x2 asm("x2") = src_addr;
    register uint64_t x3 asm("x3") = size;
    asm volatile("svc 0x78"
                 : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)
                 :
                 : "x4", "x5", "x6", "x7", "memory");
    return static_cast<uint32_t>(x0);
}

// ------------------------------------------------------------------------------------------------
// Cache maintenance (ARMv8 B2.4.4 self-modifying code sequence across dual RW/RX views)
// ------------------------------------------------------------------------------------------------
void flush_icache_dual(uintptr_t rw_addr, uintptr_t rx_addr, size_t len) {
    if (!len) return;
    uint64_t ctr = 0;
    asm volatile("mrs %0, ctr_el0" : "=r"(ctr));
    size_t dline = static_cast<size_t>(4u) << ((ctr >> 16) & 0xFu);
    size_t iline = static_cast<size_t>(4u) << (ctr & 0xFu);
    if (dline < 4) dline = 4;
    if (dline > 64) dline = 64;
    if (iline < 4) iline = 4;
    if (iline > 64) iline = 64;

    uintptr_t d_start = rw_addr & ~(dline - 1);
    uintptr_t d_end = rw_addr + len;
    for (uintptr_t p = d_start; p < d_end; p += dline) {
        asm volatile("dc cvau, %0" :: "r"(p) : "memory");
    }
    asm volatile("dsb ish" ::: "memory");

    uintptr_t i_start = rx_addr & ~(iline - 1);
    uintptr_t i_end = rx_addr + len;
    for (uintptr_t p = i_start; p < i_end; p += iline) {
        asm volatile("ic ivau, %0" :: "r"(p) : "memory");
    }
    asm volatile("dsb ish\nisb" ::: "memory");
}

// ------------------------------------------------------------------------------------------------
// Runtime state (lock-free two-level chunked slot directory + on-demand 64 KiB trampoline pools)
// ------------------------------------------------------------------------------------------------
struct DynSlot {
    uintptr_t va;
    uint32_t orig_insn;
    fefw_foundation::OrderedMidHookList* list;  // published __ATOMIC_RELEASE before patching main
    volatile uintptr_t active_tid[kMaxActiveThreadsPerSite];
};

struct DynPool {
    uintptr_t rx_base;
    uintptr_t rw_base;
    uint32_t code_mem_handle;
};

bool g_inited = false;
bool g_ready = false;
uint32_t g_proc = kCurProcessHandle;
uintptr_t g_main_base = 0;
size_t g_main_text_size = 0;
uintptr_t g_alias_base = 0;
uintptr_t g_alias_end = 0;
uintptr_t g_heap_base = 0;
uintptr_t g_heap_end = 0;
uintptr_t g_aslr_base = 0;
uintptr_t g_aslr_end = 0;

uint32_t g_pool_count = 0;
DynPool g_pools[kMaxPools];

uint32_t g_slot_count = 0;
DynSlot* g_slot_chunks[kMaxChunks];  // 8 KiB .bss -> 262,144 lock-free slots allocated 256 at a time

// ------------------------------------------------------------------------------------------------
// Virtual address free-gap search (never queries addr == 0).
// Horizon OS KPageTableBase::CanContain requires SharedCode / AliasCode / CodeMemory mappings
// to lie inside AslrRegion (m_alias_code_region) and STRICTLY OUTSIDE both AliasRegion and
// HeapRegion (which are carved out of AslrRegion).
// ------------------------------------------------------------------------------------------------
uintptr_t find_free_aslr_range(uintptr_t region_lo, uintptr_t region_hi, size_t size, bool prefer_high,
                               uintptr_t excl_lo = 0, uintptr_t excl_hi = 0) {
    if (region_lo == 0 || region_hi <= region_lo || size == 0 || (size & 0xFFFu) != 0) return 0;
    if (region_hi - region_lo < size) return 0;

    const VaSpan excludes[3] = {
        {g_alias_base, g_alias_end},
        {g_heap_base, g_heap_end},
        {excl_lo, excl_hi},
    };

    uintptr_t best = 0;
    uintptr_t cur = region_lo;
    for (uint32_t guard = 0; guard < 0x10000 && cur < region_hi; ++guard) {
        // Fast-skip if `cur` already lies inside an excluded sub-region.
        bool skipped = false;
        for (int e = 0; e < 3; ++e) {
            if (excludes[e].hi > excludes[e].lo && cur >= excludes[e].lo && cur < excludes[e].hi) {
                cur = static_cast<uintptr_t>(excludes[e].hi);
                skipped = true;
                break;
            }
        }
        if (skipped) continue;
        if (cur >= region_hi) break;

        MemoryInfo mi{};
        if (svc_query_memory(&mi, cur) != 0) break;
        uintptr_t blk_lo = static_cast<uintptr_t>(mi.addr);
        uintptr_t blk_hi = blk_lo + static_cast<uintptr_t>(mi.size);
        if (blk_hi <= cur) break;

        if ((mi.type & 0xFFu) == kMemStateFree) {
            VaSpan avail{blk_lo > region_lo ? blk_lo : region_lo, blk_hi < region_hi ? blk_hi : region_hi};
            VaSpan segs[16];
            size_t nseg = subtract_va_spans(avail, excludes, 3, segs, 16);
            uintptr_t cand = static_cast<uintptr_t>(pick_va_gap(segs, nseg, size, prefer_high));
            if (cand) {
                if (!prefer_high) return cand;
                if (cand > best) best = cand;
            }
        }
        cur = blk_hi;
    }
    return best;
}

uintptr_t current_thread_id() {
    uintptr_t tid = 0;
    asm volatile("mrs %0, tpidrro_el0" : "=r"(tid));
    return tid;
}

extern "C" void fefw_dyn_mid_dispatch(uint32_t slot, uint64_t* ctx) {
    uint32_t cidx = slot >> kChunkShift;
    if (cidx >= kMaxChunks) return;
    DynSlot* chunk = __atomic_load_n(&g_slot_chunks[cidx], __ATOMIC_ACQUIRE);
    if (!chunk) return;
    DynSlot& s = chunk[slot & kChunkMask];
    auto* list = __atomic_load_n(&s.list, __ATOMIC_ACQUIRE);
    if (!list || list->count() == 0) return;

    uintptr_t tid = current_thread_id();
    int claimed = -1;
    if (tid != 0) {
        volatile uintptr_t* tids = s.active_tid;
        for (int i = 0; i < kMaxActiveThreadsPerSite; ++i) {
            if (__atomic_load_n(&tids[i], __ATOMIC_RELAXED) == tid) return;
        }
        for (int i = 0; i < kMaxActiveThreadsPerSite; ++i) {
            uintptr_t expected = 0;
            if (__atomic_compare_exchange_n(&tids[i], &expected, tid, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
                claimed = i;
                break;
            }
        }
    }
    list->dispatch(ctx);
    if (claimed >= 0) {
        __atomic_store_n(&s.active_tid[claimed], 0, __ATOMIC_RELEASE);
    }
}

DynSlot* ensure_slot_chunk(uint32_t slot) {
    uint32_t cidx = slot >> kChunkShift;
    if (cidx >= kMaxChunks) return nullptr;
    DynSlot* chunk = g_slot_chunks[cidx];
    if (!chunk) {
        chunk = static_cast<DynSlot*>(malloc(sizeof(DynSlot) * kChunkSize));
        if (!chunk) return nullptr;
        memset(chunk, 0, sizeof(DynSlot) * kChunkSize);
        __atomic_store_n(&g_slot_chunks[cidx], chunk, __ATOMIC_RELEASE);
    }
    return &chunk[slot & kChunkMask];
}

bool probe_map_process_memory(uintptr_t main_base) {
    if (!g_aslr_base || g_aslr_end <= g_aslr_base) return false;
    uintptr_t search_lo = g_aslr_base;
    uint32_t last_rc = 0;
    for (int attempt = 0; attempt < 8; ++attempt) {
        uintptr_t map_va = find_free_aslr_range(search_lo, g_aslr_end, 0x1000, false);
        if (!map_va) break;
        uint32_t rc = svc_map_process_memory(map_va, g_proc, main_base, 0x1000);
        if (rc == 0) {
            uint32_t w_orig = *reinterpret_cast<const uint32_t*>(main_base);
            uint32_t w_alias = *reinterpret_cast<const uint32_t*>(map_va);
            svc_unmap_process_memory(map_va, g_proc, main_base, 0x1000);
            if (w_orig == w_alias) return true;
            log("dynpatch: map probe readback mismatch (%08x != %08x)", w_alias, w_orig);
            return false;
        }
        last_rc = rc;
        search_lo = map_va + 0x1000;
    }
    log("dynpatch: unavailable (svcMapProcessMemory rc=0x%x; on strict KAC kernels check exefs/main.npdm)", last_rc);
    return false;
}

bool allocate_pool(uint32_t pool_idx, const char** out_kind) {
    if (pool_idx >= kMaxPools) return false;

    // 1. Allocate guard-page-isolated Normal Heap backing pages (never freed; kernel locks them Inaccessible).
    void* raw_mem = malloc(kPoolSize + 0x2000);
    if (!raw_mem) {
        log("dynpatch: pool %u heap allocation failed", pool_idx);
        return false;
    }
    uintptr_t heap_src = (reinterpret_cast<uintptr_t>(raw_mem) + 0x1FFFull) & ~uintptr_t(0xFFFull);
    MemoryInfo hmi{};
    if (svc_query_memory(&hmi, heap_src) != 0 || hmi.addr > heap_src ||
        hmi.addr + hmi.size < heap_src + kPoolSize || (hmi.type & 0xFFu) != kMemStateNormal ||
        (hmi.perm & 7u) != kPermRW || hmi.attr != 0 || hmi.ipc_refcount != 0 || hmi.device_refcount != 0) {
        log("dynpatch: pool %u heap_src %p failed Normal/RW/unlocked check (type=0x%x perm=%u attr=%u)", pool_idx,
            reinterpret_cast<void*>(heap_src), hmi.type, hmi.perm, hmi.attr);
        return false;
    }
    memset(reinterpret_cast<void*>(heap_src), 0, kPoolSize);

    // 2. Locate a 64 KiB free gap in ASLR strictly within +-128 MiB of the entire main .text.
    uintptr_t main_end = g_main_base + g_main_text_size;
    uintptr_t win_lo = (main_end > kMaxBranchSpan) ? (main_end - kMaxBranchSpan) : g_aslr_base;
    if (win_lo < g_aslr_base) win_lo = g_aslr_base;
    uintptr_t win_hi = g_main_base + kMaxBranchSpan;
    if (win_hi < g_main_base || win_hi > g_aslr_end) win_hi = g_aslr_end;

    uintptr_t rx_va = 0;
    if (main_end < win_hi) {
        uintptr_t above_lo = (main_end > win_lo) ? main_end : win_lo;
        rx_va = find_free_aslr_range(above_lo, win_hi, kPoolSize, false);
    }
    if (!rx_va && win_lo < g_main_base) {
        uintptr_t below_hi = (g_main_base < win_hi) ? g_main_base : win_hi;
        rx_va = find_free_aslr_range(win_lo, below_hi, kPoolSize, true);
    }
    if (!rx_va) {
        log("dynpatch: pool %u: no 64 KiB ASLR gap within +-128 MiB of main %p", pool_idx,
            reinterpret_cast<void*>(g_main_base));
        return false;
    }

    // 3. Map persistent dual-mapped (RW + RX) trampoline pool.
    const char* pool_kind = nullptr;
    uintptr_t rw_va = 0;
    uint32_t code_h = 0;

    // Method 1: svcMapProcessCodeMemory (0x77) + RX perm (0x73) + persistent SharedCode RW map (0x74, in ASLR).
    uint32_t rc = svc_map_process_code_memory(g_proc, rx_va, heap_src, kPoolSize);
    if (rc == 0) {
        rc = svc_set_process_memory_permission(g_proc, rx_va, kPoolSize, kPermRX);
        if (rc == 0) {
            rw_va = find_free_aslr_range(g_aslr_base, g_aslr_end, kPoolSize, false, rx_va, rx_va + kPoolSize);
            if (rw_va) {
                rc = svc_map_process_memory(rw_va, g_proc, rx_va, kPoolSize);
            } else {
                rc = 0xFFFFFFFFu;
            }
        }
        if (rc == 0) {
            pool_kind = "MapProcessCodeMemory+SharedCode";
        } else {
            svc_unmap_process_code_memory(g_proc, rx_va, heap_src, kPoolSize);
            rw_va = 0;
        }
    }

    // Method 2 fallback: svcCreateCodeMemory (0x4B) + svcControlCodeMemory (0x4C) (both rw_va and rx_va in ASLR).
    if (!pool_kind) {
        rc = svc_create_code_memory(&code_h, heap_src, kPoolSize);
        if (rc == 0) {
            rw_va = find_free_aslr_range(g_aslr_base, g_aslr_end, kPoolSize, false, rx_va, rx_va + kPoolSize);
            uint32_t rc_rw = rw_va ? svc_control_code_memory(code_h, kCodeMapOpMapOwner, rw_va, kPoolSize, kPermRW)
                                   : 0xFFFFFFFFu;
            uint32_t rc_rx =
                (rc_rw == 0) ? svc_control_code_memory(code_h, kCodeMapOpMapSlave, rx_va, kPoolSize, kPermRX) : rc_rw;
            if (rc_rx == 0) {
                pool_kind = "CodeMemory";
            } else {
                if (rc_rw == 0) svc_control_code_memory(code_h, kCodeMapOpUnmapOwner, rw_va, kPoolSize, 0);
                svc_close_handle(code_h);
                code_h = 0;
                rw_va = 0;
                rc = rc_rx;
            }
        }
    }

    if (!pool_kind) {
        log("dynpatch: pool %u mapping failed (rc=0x%x; on strict KAC kernels check exefs/main.npdm)", pool_idx, rc);
        return false;
    }

    // 4. Emit pool's shared dispatcher carrying base_slot = pool_idx * kMaxPhysicalStubs and flush I-cache.
    uint32_t base_slot = pool_idx * static_cast<uint32_t>(kMaxPhysicalStubs);
    size_t tramp_sz = emit_dyn_common_tramp(reinterpret_cast<uint8_t*>(rw_va), rx_va,
                                            reinterpret_cast<uint64_t>(&fefw_dyn_mid_dispatch), base_slot);
    if (tramp_sz == 0 || tramp_sz > kStubsOffset) {
        log("dynpatch: pool %u trampoline codegen failed (%zu bytes)", pool_idx, tramp_sz);
        return false;
    }
    flush_icache_dual(rw_va, rx_va, kStubsOffset);

    g_pools[pool_idx].rx_base = rx_va;
    g_pools[pool_idx].rw_base = rw_va;
    g_pools[pool_idx].code_mem_handle = code_h;
    if (pool_idx >= g_pool_count) g_pool_count = pool_idx + 1;
    if (out_kind) *out_kind = pool_kind;
    return true;
}

bool patch_main_u32(uintptr_t main_rel_va, uint32_t expected_cur, uint32_t new_insn) {
    uintptr_t target_va = g_main_base + main_rel_va;
    uintptr_t page_va = target_va & ~uintptr_t(0xFFFu);
    size_t page_off = static_cast<size_t>(target_va & 0xFFFu);

    uintptr_t search_lo = g_aslr_base;
    uint32_t last_rc = 0;
    for (int attempt = 0; attempt < 8; ++attempt) {
        uintptr_t alias_va = find_free_aslr_range(search_lo, g_aslr_end, 0x1000, false);
        if (!alias_va) break;
        uint32_t rc = svc_map_process_memory(alias_va, g_proc, page_va, 0x1000);
        if (rc == 0) {
            auto* dst = reinterpret_cast<uint32_t*>(alias_va + page_off);
            uint32_t cur = __atomic_load_n(dst, __ATOMIC_ACQUIRE);
            if (cur != expected_cur) {
                svc_unmap_process_memory(alias_va, g_proc, page_va, 0x1000);
                log("dynpatch: main+0x%lx changed concurrently (%08x != %08x)",
                    static_cast<unsigned long>(main_rel_va), cur, expected_cur);
                return false;
            }
            __atomic_store_n(dst, new_insn, __ATOMIC_RELEASE);
            // Flush D-cache on alias VA BEFORE unmapping, and invalidate I-cache on main VA.
            flush_icache_dual(alias_va + page_off, target_va, 4);
            svc_unmap_process_memory(alias_va, g_proc, page_va, 0x1000);
            return true;
        }
        last_rc = rc;
        search_lo = alias_va + 0x1000;
    }
    log("dynpatch: failed to map main+0x%lx (rc=0x%x)", static_cast<unsigned long>(main_rel_va), last_rc);
    return false;
}

}  // namespace

bool init(uintptr_t main_base, size_t main_text_size) {
    if (g_inited) return g_ready;
    g_inited = true;

    if (!main_base || main_text_size < 0x1000) {
        log("dynpatch: invalid main bounds (%p, 0x%zx)", reinterpret_cast<void*>(main_base), main_text_size);
        return false;
    }
    g_main_base = main_base;
    g_main_text_size = main_text_size;

    // 1. Self process handle: InfoType_MesosphereCurrentProcess (65001), fallback CUR_PROCESS_HANDLE.
    uint64_t proc_val = 0;
    if (svc_get_info(&proc_val, kInfoMesosphereCurrentProcess, 0, 0) == 0 && proc_val != 0) {
        g_proc = static_cast<uint32_t>(proc_val);
    } else {
        g_proc = kCurProcessHandle;
    }

    // 2. Discover Alias, Heap, and ASLR virtual address regions.
    uint64_t alias_addr = 0, alias_size = 0;
    if (svc_get_info(&alias_addr, kInfoAliasRegionAddress, kCurProcessHandle, 0) == 0 &&
        svc_get_info(&alias_size, kInfoAliasRegionSize, kCurProcessHandle, 0) == 0 && alias_addr != 0 &&
        alias_size >= 0x1000) {
        g_alias_base = static_cast<uintptr_t>(alias_addr);
        g_alias_end = g_alias_base + static_cast<uintptr_t>(alias_size);
    }
    uint64_t heap_addr = 0, heap_size = 0;
    if (svc_get_info(&heap_addr, kInfoHeapRegionAddress, kCurProcessHandle, 0) == 0 &&
        svc_get_info(&heap_size, kInfoHeapRegionSize, kCurProcessHandle, 0) == 0 && heap_addr != 0 &&
        heap_size >= 0x1000) {
        g_heap_base = static_cast<uintptr_t>(heap_addr);
        g_heap_end = g_heap_base + static_cast<uintptr_t>(heap_size);
    }
    uint64_t aslr_addr = 0, aslr_size = 0;
    if (svc_get_info(&aslr_addr, kInfoAslrRegionAddress, kCurProcessHandle, 0) == 0 &&
        svc_get_info(&aslr_size, kInfoAslrRegionSize, kCurProcessHandle, 0) == 0 && aslr_addr != 0 &&
        aslr_size >= kPoolSize) {
        g_aslr_base = static_cast<uintptr_t>(aslr_addr);
        g_aslr_end = g_aslr_base + static_cast<uintptr_t>(aslr_size);
    } else {
        g_aslr_base = 0x08000000ull;
        g_aslr_end = 0x7FFFFFF000ull;
    }

    // 3. Non-destructive probe for zero-fault main .text patching via svcMapProcessMemory (0x74).
    if (!probe_map_process_memory(main_base)) {
        return false;
    }

    // 4. Allocate initial 64 KiB trampoline pool (additional pools grow lazily on demand).
    const char* pool_kind = nullptr;
    if (!allocate_pool(0, &pool_kind)) {
        return false;
    }

    g_ready = true;
    log("dynpatch: ready (pool0=%s, rx=%p, rw=%p, per_pool=%zu, max_slots=%u)", pool_kind,
        reinterpret_cast<void*>(g_pools[0].rx_base), reinterpret_cast<void*>(g_pools[0].rw_base), kMaxPhysicalStubs,
        kMaxDynSlots);
    return true;
}

bool is_ready() { return g_ready; }

bool can_install_site(uintptr_t main_rel_va, uint32_t expected_insn) {
    if (!g_ready) return false;
    for (uint32_t i = 0; i < g_slot_count; ++i) {
        DynSlot* chunk = g_slot_chunks[i >> kChunkShift];
        if (!chunk) continue;
        const DynSlot& s = chunk[i & kChunkMask];
        if (s.va == main_rel_va) {
            return expected_insn == 0 || s.orig_insn == expected_insn;
        }
    }
    if (g_slot_count >= kMaxDynSlots) return false;
    if ((main_rel_va & 3u) != 0 || main_rel_va < 8u || g_main_text_size < 4u ||
        main_rel_va > g_main_text_size - 4u) {
        return false;
    }
    uint32_t cur_insn = *reinterpret_cast<const uint32_t*>(g_main_base + main_rel_va);
    if (expected_insn != 0 && cur_insn != expected_insn) return false;
    if (is_unsafe_displaced_insn(cur_insn)) return false;
    return true;
}

int install_site(uintptr_t main_rel_va, uint32_t expected_insn, fefw_foundation::OrderedMidHookList** out_list) {
    if (!g_ready || !out_list) return -1;
    *out_list = nullptr;

    // 1. Check for an existing dynamic slot at the same VA (verifying expected_insn if provided).
    for (uint32_t i = 0; i < g_slot_count; ++i) {
        DynSlot* chunk = g_slot_chunks[i >> kChunkShift];
        if (!chunk) continue;
        DynSlot& s = chunk[i & kChunkMask];
        if (s.va == main_rel_va) {
            if (expected_insn != 0 && s.orig_insn != expected_insn) {
                log("dynpatch: duplicate site main+0x%lx insn mismatch (%08x != %08x)",
                    static_cast<unsigned long>(main_rel_va), s.orig_insn, expected_insn);
                return -1;
            }
            *out_list = s.list;
            return static_cast<int>(i);
        }
    }

    // 2. Validate slot capacity, VA bounds, and displaced instruction safety.
    if (g_slot_count >= kMaxDynSlots) {
        log("dynpatch: dynamic slot directory exhausted (%u)", kMaxDynSlots);
        return -1;
    }
    if ((main_rel_va & 3u) != 0 || main_rel_va < 8u || g_main_text_size < 4u ||
        main_rel_va > g_main_text_size - 4u) {
        log("dynpatch: invalid hook VA main+0x%lx", static_cast<unsigned long>(main_rel_va));
        return -1;
    }
    uint32_t cur_insn = *reinterpret_cast<const uint32_t*>(g_main_base + main_rel_va);
    if (expected_insn != 0 && cur_insn != expected_insn) {
        log("dynpatch: main+0x%lx is %08x, expected %08x (skipping)", static_cast<unsigned long>(main_rel_va),
            cur_insn, expected_insn);
        return -1;
    }
    if (is_unsafe_displaced_insn(cur_insn)) {
        log("dynpatch: main+0x%lx (%08x) is unsafe to relocate (zero / PC-relative / exclusive)",
            static_cast<unsigned long>(main_rel_va), cur_insn);
        return -1;
    }

    // 3. Ensure target trampoline pool and chunk exist (grow lazily on demand).
    uint32_t slot = g_slot_count;
    uint32_t pool_idx = slot / static_cast<uint32_t>(kMaxPhysicalStubs);
    uint32_t local_idx = slot % static_cast<uint32_t>(kMaxPhysicalStubs);
    if (pool_idx >= g_pool_count) {
        const char* kind = nullptr;
        if (!allocate_pool(pool_idx, &kind)) return -1;
        log("dynpatch: expanded pool %u (%s, rx=%p)", pool_idx, kind ? kind : "?",
            reinterpret_cast<void*>(g_pools[pool_idx].rx_base));
    }
    DynSlot* dst_slot = ensure_slot_chunk(slot);
    if (!dst_slot) return -1;

    const DynPool& pool = g_pools[pool_idx];
    size_t stub_off = kStubsOffset + static_cast<size_t>(local_idx) * kStubStride;
    uintptr_t stub_rx = pool.rx_base + stub_off;
    uintptr_t stub_rw = pool.rw_base + stub_off;

    uint32_t b_to_stub = 0;
    if (!encode_b(g_main_base + main_rel_va, stub_rx, false, &b_to_stub)) {
        log("dynpatch: main+0x%lx -> stub %p out of +-128 MiB range", static_cast<unsigned long>(main_rel_va),
            reinterpret_cast<void*>(stub_rx));
        return -1;
    }

    // 4. Allocate OrderedMidHookList using plain malloc (avoids _ZnwmRKSt9nothrow_t import on Switch NRO).
    auto* list = static_cast<fefw_foundation::OrderedMidHookList*>(malloc(sizeof(fefw_foundation::OrderedMidHookList)));
    if (!list) return -1;
    memset(list, 0, sizeof(*list));
    list->clear();

    // 5. Emit 20B site stub into RW pool and flush cache BEFORE patching live main.
    if (!emit_dyn_site_stub(reinterpret_cast<uint8_t*>(stub_rw), stub_rx, pool.rx_base, cur_insn,
                            g_main_base + main_rel_va + 4u)) {
        free(list);
        return -1;
    }
    flush_icache_dual(stub_rw, stub_rx, kStubStride);

    // 6. Publish slot metadata with release semantics BEFORE patching main so concurrent threads see valid state.
    dst_slot->va = main_rel_va;
    dst_slot->orig_insn = cur_insn;
    for (int t = 0; t < kMaxActiveThreadsPerSite; ++t) dst_slot->active_tid[t] = 0;
    __atomic_store_n(&dst_slot->list, list, __ATOMIC_RELEASE);

    // 7. Atomically patch main + main_rel_va via zero-fault Alias mapping.
    if (!patch_main_u32(main_rel_va, cur_insn, b_to_stub)) {
        __atomic_store_n(&dst_slot->list, nullptr, __ATOMIC_RELEASE);
        dst_slot->va = 0;
        dst_slot->orig_insn = 0;
        free(list);
        return -1;
    }

    ++g_slot_count;
    *out_list = list;
    return static_cast<int>(slot);
}

}  // namespace dynpatch
}  // namespace fefw_nx

#endif  // FEFW_HOOK_MODE_DYNAMIC
