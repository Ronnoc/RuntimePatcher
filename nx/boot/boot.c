// SPDX-License-Identifier: MIT
// FEFW NRO bootstrap loader (lives in the subsdk9 module).
//
// Constraints: freestanding, every reference PC-relative (built -fno-pic, small code model; the build
// rejects absolute relocations, so the module needs no relocation by rtld). On startup (DT_INIT =
// fefw_boot_init), we locate main via svcQueryMemory and write our dispatch entry points into main's
// .bss boot slot, making the bootstrap independent of any extra subsdk3..8 modules between main and subsdk9.
#include "boot_config.h"  // generated: FEFW_BOOT_GAMES, FEFW_NRO_PATH, FEFW_NRR_PATH

typedef unsigned long u64;
typedef unsigned int u32;
typedef u32 Result;
typedef struct { void* handle; } FileHandle;
typedef struct {
    u64 addr;
    u64 size;
    u32 type;
    u32 attr;
    u32 perm;
    u32 ipc_ref;
    u32 dev_ref;
    u32 pad;
} MemInfo;

extern char fefw_boot_dispatch[];
extern char fefw_boot_mid_common[];

// One row per supported game version (main- and sdk-relative offsets). Plain integers: no relocations.
typedef struct {
    u64 text_pages;  // page-aligned .text extent; with `mod0` it identifies the version
    u64 mod0;
    u64 slot;        // 16-byte dispatch slot in the .bss tail
    u64 got_open;    // GOT entry of nn::fs::OpenFile
    u64 malloc_va;
    u64 orig_open, orig_read, orig_size, orig_close;  // copies of the original PLT entries
    u64 sdk_mod0;
    u64 sdk_open, ro_init, ro_register, ro_bufsize, ro_load, ro_lookup;
} GameMain;

static const GameMain kGames[] = {FEFW_BOOT_GAMES};

static u64 g_main_base;
static const GameMain* g_game;

static void dbg(const char* s) {
    u64 n = 0;
    while (s[n]) n++;
    register u64 x0 __asm__("x0") = (u64)s;
    register u64 x1 __asm__("x1") = n;
    __asm__ volatile("svc 0x27" : "+r"(x0), "+r"(x1) : : "memory");
}

static void dbg_rc(const char* what, u32 rc) {
    char buf[96];
    u32 i = 0;
    const char* p = "[FEFW-BOOT] ";
    while (*p) buf[i++] = *p++;
    while (*what && i < 70) buf[i++] = *what++;
    buf[i++] = ' ';
    buf[i++] = '0';
    buf[i++] = 'x';
    for (int s = 28; s >= 0; s -= 4) buf[i++] = "0123456789abcdef"[(rc >> s) & 0xF];
    buf[i] = 0;
    dbg(buf);
}

static u32 query_memory(MemInfo* out, u64 addr) {
    register u64 x0 __asm__("x0") = (u64)out;
    register u64 x1 __asm__("x1") = 0;
    register u64 x2 __asm__("x2") = addr;
    __asm__ volatile("svc 0x6" : "+r"(x0), "+r"(x1), "+r"(x2) : : "memory", "x3", "x4", "x5", "x6", "x7");
    return (u32)x0;
}

#define FEFW_MOD0_MAGIC ((u32)'M' | ((u32)'O' << 8) | ((u32)'D' << 16) | ((u32)'0' << 24))

// The game version whose main is mapped as this region, or 0.
static const GameMain* match_main(const MemInfo* mi) {
    if ((mi->perm & 7u) != 5u) return 0;
    for (u32 i = 0; i < sizeof(kGames) / sizeof(kGames[0]); i++) {
        const GameMain* g = &kGames[i];
        if (mi->size == g->text_pages && *(const u32*)(mi->addr + 4) == (u32)g->mod0 &&
            *(const u32*)(mi->addr + g->mod0) == FEFW_MOD0_MAGIC)
            return g;
    }
    return 0;
}

// Locate main's runtime base by scanning R-X regions around our own module for the exact
// text-page extent + MOD0 signature of a supported main. Sets g_game.
// Note: never start svcQueryMemory at 0 — on Horizon (39-bit address space starting at 0x8000000),
// addr=0 is below address_space_start, so the kernel returns a synthetic Inaccessible block
// {addr=address_space_end, size=-address_space_end} whose addr+size wraps to 0.
static u64 find_main_base(void) {
    u64 self = (u64)fefw_boot_dispatch;
    // 1. Scan downwards from our own code (main is mapped below subsdk9 in the static code region).
    u64 cur = self;
    for (u32 guard = 0; guard < 0x10000; guard++) {
        MemInfo mi;
        if (query_memory(&mi, cur) != 0) break;
        if (mi.addr > cur) break;  // stepped below address_space_start (synthetic Inaccessible)
        if ((g_game = match_main(&mi)) != 0) return mi.addr;
        if (mi.addr == 0) break;
        cur = mi.addr - 1;
    }
    // 2. Fallback: scan upwards from our own code in case a loader maps subsdk9 below main.
    cur = self;
    for (u32 guard = 0; guard < 0x10000; guard++) {
        MemInfo mi;
        if (query_memory(&mi, cur) != 0) break;
        if ((g_game = match_main(&mi)) != 0) return mi.addr;
        u64 next = mi.addr + mi.size;
        if (next <= cur) break;
        cur = next;
    }
    return 0;
}

// Module DT_INIT entry point (called by rtld before nnMain).
void fefw_boot_init(void) {
    u64 mb = find_main_base();
    if (!mb) {
        dbg("[FEFW-BOOT] main module not found (unsupported game version?)");
        return;
    }
    g_main_base = mb;
    volatile u64* slot = (volatile u64*)(mb + g_game->slot);
    slot[0] = (u64)fefw_boot_dispatch;
    slot[1] = (u64)fefw_boot_mid_common;
    __asm__ volatile("dmb ishst" ::: "memory");
    dbg("[FEFW-BOOT] dispatch bound");
}

// sdk base, derived from the real nn::fs::OpenFile once main's lazy GOT slot has been bound.
// Unbound slots point back into main (PLT0 resolver), so "outside main's .text" means "bound".
static u64 bound_open_file(void) {
    u64 mb = g_main_base;
    if (!mb) return 0;
    u64 v = *(volatile u64*)(mb + g_game->got_open);
    if (v >= mb && v < mb + g_game->text_pages) return 0;
    return v;
}

// Export name of hook `idx` (order matches the stubs in nro_bootstrap.py): the PLT hooks by table (generated by
// tools/nro_bootstrap.py), mid hook k as "fefw_mid_<k>" built into `buf`. Returns 0 for an unknown index.
static const char* hook_name(u64 idx, char buf[24]) {
    switch (idx) {
        FEFW_HOOK_NAME_CASES
        default: break;
    }
    if (idx < FEFW_PLT_HOOK_COUNT || idx >= FEFW_PLT_HOOK_COUNT + FEFW_MID_HOOK_COUNT) return 0;
    u64 k = idx - FEFW_PLT_HOOK_COUNT;
    char* o = buf;
    for (const char* p = "fefw_mid_"; *p;) *o++ = *p++;
    if (k >= 100) *o++ = (char)('0' + k / 100);
    if (k >= 10) *o++ = (char)('0' + (k / 10) % 10);
    *o++ = (char)('0' + k % 10);
    *o = 0;
    return buf;
}

// sdk base: the real nn::fs::OpenFile (bound into main's GOT by rtld) minus its offset in sdk.
static u64 sdk(u64 off) { return bound_open_file() - g_game->sdk_open + off; }

// The sdk offsets are only usable on the sdk they were read from (an update may ship another one).
static int sdk_matches(void) {
    u64 base = sdk(0);
    MemInfo mi;
    return (base & 0xFFF) == 0 && query_memory(&mi, base) == 0 && mi.addr == base && (mi.perm & 7u) == 5u &&
           *(const u32*)(base + 4) == (u32)g_game->sdk_mod0;
}

static void* alloc_pages(u64 size) {
    size = (size + 0xFFF) & ~0xFFFul;
    u64 raw = (u64)((void* (*)(u64))(g_main_base + g_game->malloc_va))(size + 0x1000);
    if (!raw) return 0;
    char* p = (char*)((raw + 0xFFF) & ~0xFFFul);
    for (u64 i = 0; i < size; i++) p[i] = 0;
    return p;
}

// Reads a whole file through copies of main's original PLT entries (never through our redirect).
static void* read_whole(const char* path, u64* out_size) {
    typedef Result (*OpenFn)(FileHandle*, const char*, int);
    typedef Result (*ReadFn)(FileHandle, long, void*, u64);
    typedef Result (*SizeFn)(long*, FileHandle);
    typedef void (*CloseFn)(FileHandle);
    u64 mb = g_main_base;
    FileHandle h;
    if (((OpenFn)(mb + g_game->orig_open))(&h, path, 1) != 0) return 0;
    long size = 0;
    void* buf = 0;
    if (((SizeFn)(mb + g_game->orig_size))(&size, h) == 0 && size > 0) {
        buf = alloc_pages((u64)size);
        if (buf && ((ReadFn)(mb + g_game->orig_read))(h, 0, buf, (u64)size) != 0) buf = 0;
    }
    ((CloseFn)(mb + g_game->orig_close))(h);
    *out_size = (u64)size;
    return buf;
}

static int try_load(void) {
    static int bad_sdk;
    if (bad_sdk) return 0;
    if (!sdk_matches()) {
        bad_sdk = 1;
        dbg("[FEFW-BOOT] sdk differs from the one in the game profile; runtime not loaded");
        return 0;
    }
    u64 nro_size = 0, nrr_size = 0;
    void* nro = read_whole(FEFW_NRO_PATH, &nro_size);
    if (!nro) return 0;  // romfs not mounted yet (or file missing): retry on a later OpenFile
    void* nrr = read_whole(FEFW_NRR_PATH, &nrr_size);
    if (!nrr) {
        dbg("[FEFW-BOOT] runtime_patcher.nrr missing");
        return 0;
    }
    dbg("[FEFW-BOOT] loading runtime_patcher.nro");
    Result r = ((Result (*)(void))sdk(g_game->ro_init))();
    dbg_rc("nn::ro::Initialize", r);
    void* reg = alloc_pages(0x1000);
    void* mod = alloc_pages(0x1000);
    r = ((Result (*)(void*, const void*))sdk(g_game->ro_register))(reg, nrr);
    dbg_rc("nn::ro::RegisterModuleInfo", r);
    if (r) return 0;
    u64 bss_size = 0;
    r = ((Result (*)(u64*, const void*))sdk(g_game->ro_bufsize))(&bss_size, nro);
    if (r) {
        dbg_rc("nn::ro::GetBufferSize", r);
        return 0;
    }
    void* bss = bss_size ? alloc_pages(bss_size) : 0;
    r = ((Result (*)(void*, const void*, void*, u64, int))sdk(g_game->ro_load))(mod, nro, bss, bss_size, 1);
    dbg_rc("nn::ro::LoadModule", r);
    return r == 0;
}

static u64 lookup(const char* name) {
    u64 addr = 0;
    Result r = ((Result (*)(u64*, const char*))sdk(g_game->ro_lookup))(&addr, name);
    return r == 0 ? addr : 0;
}

// True if `path` starts with "<FEFW_MOUNT>:" — the game itself is opening a file on the mounted romfs,
// so reading our NRO from the same mount cannot hit an unmounted volume (which nn::fs may abort on).
static int on_romfs(const char* path) {
    const char* m = FEFW_MOUNT ":";
    if (!path) return 0;
    while (*m)
        if (*path++ != *m++) return 0;
    return 1;
}

// Resolved NRO hook targets (0 = unresolved, 1 = missing, else function address).
// Read lock-free by boot_stubs.S so hot hooks never re-enter nn::ro::LookupSymbol.
u64 fefw_hook_cache[FEFW_PLT_HOOK_COUNT + FEFW_MID_HOOK_COUNT];
int fefw_nro_loaded;
static volatile int g_load_state;  // 0 = unloaded, 1 = loading, 2 = loaded

// x0 = stub index, x1 = the caller's original x1 (the path, for OpenFile).
// Returns the NRO hook to jump to, or 0 to run the original PLT entry / skip mid hook.
u64 fefw_boot_resolve(u64 idx, const char* open_path) {
    if (idx >= FEFW_PLT_HOOK_COUNT + FEFW_MID_HOOK_COUNT) return 0;
    u64 cached = __atomic_load_n(&fefw_hook_cache[idx], __ATOMIC_ACQUIRE);
    if (cached) return cached == 1ul ? 0 : cached;
    if (!bound_open_file()) return 0;  // nothing loaded yet and sdk not locatable: first OpenFile binds it
    int state = __atomic_load_n(&g_load_state, __ATOMIC_ACQUIRE);
    if (state != 2) {
        // Only OpenFile (idx == 0) on the mounted romfs triggers NRO loading; skip LookupSymbol before that.
        if (idx != 0 || state != 0 || !on_romfs(open_path)) return 0;
        int expected = 0;
        if (!__atomic_compare_exchange_n(&g_load_state, &expected, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            return 0;
        if (!try_load()) {
            __atomic_store_n(&g_load_state, 0, __ATOMIC_RELEASE);
            return 0;
        }
        __atomic_store_n(&g_load_state, 2, __ATOMIC_RELEASE);
        __atomic_store_n(&fefw_nro_loaded, 1, __ATOMIC_RELEASE);
    }
    char buf[24];
    const char* name = hook_name(idx, buf);
    if (!name) return 0;
    u64 hook = lookup(name);
    __atomic_store_n(&fefw_hook_cache[idx], hook ? hook : 1ul, __ATOMIC_RELEASE);
    if (hook) return hook;
    if (idx == 0) dbg("[FEFW-BOOT] NRO loaded but hook symbol not found");
    return 0;
}
