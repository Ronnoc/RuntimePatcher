// SPDX-License-Identifier: MIT
// FEFW NRO bootstrap — PLT dispatch and mid-hook common handler, linked into subsdk9 (see tools/nro_bootstrap.py).
//
// Layout-independent: main's IPS places tiny stubs inside main's own .text tail that jump here through a
// 16-byte function-pointer slot in main's .bss populated by subsdk9's DT_INIT (fefw_boot_init). Neither
// main nor subsdk9 assumes a fixed distance between them, so extra subsdk3..8 modules cannot break boot.
//
//   main PLT stub N  ->  fefw_boot_dispatch: x9 = N, x10 = &orig_plt_N (in main)
//   main MID stub K  ->  fefw_boot_mid_common: x0 = PLT_COUNT + K, sp = &ctx[0], x30 = return in main stub
    .section .text.boot_stubs, "ax", %progbits

// Exported marker: identifies a subsdk9 built by tools/nro_bootstrap.py.
    .global fefw_boot_module
    .type   fefw_boot_module, %function
fefw_boot_module:
    ret

// Shared body of the MID stubs: the main stub has reserved ctx (0x100 bytes) at sp and stored x0, x1, x30 in it;
// x0 = hook index. Fast-paths cached targets directly from fefw_hook_cache without calling fefw_boot_resolve
// (or nn::ro::LookupSymbol), and skips saving x2..x29 entirely before the NRO is loaded or for missing slots.
    .global fefw_boot_mid_common
    .type   fefw_boot_mid_common, %function
fefw_boot_mid_common:
    adrp    x1, fefw_hook_cache
    add     x1, x1, :lo12:fefw_hook_cache
    add     x1, x1, x0, lsl #3
    ldar    x1, [x1]
    cmp     x1, #1
    b.hi    2f                    // > 1: cached NRO hook address in x1
    b.eq    4f                    // == 1: resolved missing -> fast return
    adrp    x1, fefw_nro_loaded
    add     x1, x1, :lo12:fefw_nro_loaded
    ldar    w1, [x1]
    cbnz    w1, 3f                // NRO loaded, slot not cached yet -> resolve once
4:  ldp     x0, x1, [sp, #0x00]
    ret

2:  stp     x2, x3, [sp, #0x10]
    stp     x4, x5, [sp, #0x20]
    stp     x6, x7, [sp, #0x30]
    stp     x8, x9, [sp, #0x40]
    stp     x10, x11, [sp, #0x50]
    stp     x12, x13, [sp, #0x60]
    stp     x14, x15, [sp, #0x70]
    stp     x16, x17, [sp, #0x80]
    stp     x18, x19, [sp, #0x90]
    stp     x20, x21, [sp, #0xa0]
    stp     x22, x23, [sp, #0xb0]
    stp     x24, x25, [sp, #0xc0]
    stp     x26, x27, [sp, #0xd0]
    stp     x28, x29, [sp, #0xe0]
    str     x30, [sp, #0xf8]
    mov     x16, x1
    mov     x0, sp
    blr     x16
    b       1f

3:  stp     x2, x3, [sp, #0x10]
    stp     x4, x5, [sp, #0x20]
    stp     x6, x7, [sp, #0x30]
    stp     x8, x9, [sp, #0x40]
    stp     x10, x11, [sp, #0x50]
    stp     x12, x13, [sp, #0x60]
    stp     x14, x15, [sp, #0x70]
    stp     x16, x17, [sp, #0x80]
    stp     x18, x19, [sp, #0x90]
    stp     x20, x21, [sp, #0xa0]
    stp     x22, x23, [sp, #0xb0]
    stp     x24, x25, [sp, #0xc0]
    stp     x26, x27, [sp, #0xd0]
    stp     x28, x29, [sp, #0xe0]
    str     x30, [sp, #0xf8]
    mov     x1, xzr
    bl      fefw_boot_resolve
    cbz     x0, 1f
    mov     x16, x0
    mov     x0, sp
    blr     x16
1:  ldr     x30, [sp, #0xf8]
    ldp     x0, x1, [sp, #0x00]
    ldp     x2, x3, [sp, #0x10]
    ldp     x4, x5, [sp, #0x20]
    ldp     x6, x7, [sp, #0x30]
    ldp     x8, x9, [sp, #0x40]
    ldp     x10, x11, [sp, #0x50]
    ldp     x12, x13, [sp, #0x60]
    ldp     x14, x15, [sp, #0x70]
    ldp     x16, x17, [sp, #0x80]
    ldp     x18, x19, [sp, #0x90]
    ldp     x20, x21, [sp, #0xa0]
    ldp     x22, x23, [sp, #0xb0]
    ldp     x24, x25, [sp, #0xc0]
    ldp     x26, x27, [sp, #0xd0]
    ldp     x28, x29, [sp, #0xe0]
    ret

    .global fefw_boot_dispatch
    .type   fefw_boot_dispatch, %function
fefw_boot_dispatch:
    adrp    x16, fefw_hook_cache
    add     x16, x16, :lo12:fefw_hook_cache
    add     x16, x16, x9, lsl #3
    ldar    x16, [x16]
    cmp     x16, #1
    b.eq    1f                    // 1: resolved missing -> original PLT
    cbz     x16, 2f               // 0: unresolved -> slow path
    br      x16                   // cached NRO hook (zero spills, zero LookupSymbol)
2:  stp     x29, x30, [sp, #-0x60]!
    mov     x29, sp
    stp     x0, x1, [sp, #0x10]
    stp     x2, x3, [sp, #0x20]
    stp     x4, x5, [sp, #0x30]
    stp     x6, x7, [sp, #0x40]
    stp     x8, x10, [sp, #0x50]
    mov     x0, x9                // x1 still holds the caller's x1 (the path, for OpenFile)
    bl      fefw_boot_resolve
    mov     x16, x0
    ldp     x8, x10, [sp, #0x50]
    ldp     x6, x7, [sp, #0x40]
    ldp     x4, x5, [sp, #0x30]
    ldp     x2, x3, [sp, #0x20]
    ldp     x0, x1, [sp, #0x10]
    ldp     x29, x30, [sp], #0x60
    cbz     x16, 1f
    br      x16                   // NRO hook
1:  br      x10                   // original PLT entry (handles lazy binding)
