// SPDX-License-Identifier: MIT
// FEFW RuntimePatcher — game-side services for plugins (NRO loader only).
//
//   * nn::hid::GetNpadState hooks  -> per-frame callbacks + button injection
//   * System menu hook             -> shared MenuHost (plugin_host_core.cpp)
//   * Plugin host                  -> <mount>:/fefw/plugins/*.nro loaded through nn::ro
//
// Game addresses come from the game profile (build/nx/gen/fefw_game_offsets.h, see tools/game_profile.py).
// The menu service checks a code signature before it touches anything.
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fefw_foundation/plugin_api.h"
#include "fefw_foundation/plugin_host_core.h"
#include "fefw_foundation/reliance.h"
#include "fefw_foundation/version.h"
#include "fefw_game_offsets.h"
#include "nx_dynpatch.h"
#include "nx_runtime.h"
#include "nx_settings.h"

namespace nn {
namespace hid {
struct NpadHandheldState;
struct NpadJoyDualState;
struct NpadFullKeyState;
#if FEFW_NX_NRO
void GetNpadState(NpadHandheldState*, const unsigned int&);
void GetNpadState(NpadJoyDualState*, const unsigned int&);
void GetNpadState(NpadFullKeyState*, const unsigned int&);
#endif
}  // namespace hid
#if FEFW_NX_NRO
// NRO mode: real imports, bound by nn::ro when the runtime is loaded (scanning modules for exports does not
// work under Eden's Switch 2 mode).
namespace ro {
struct RegistrationInfo;
struct Module;
uint32_t RegisterModuleInfo(RegistrationInfo*, const void*);
uint32_t GetBufferSize(unsigned long*, const void*);
uint32_t LoadModule(Module*, const void*, void*, unsigned long, int);
uint32_t LookupModuleSymbol(unsigned long*, const Module*, const char*);
}  // namespace ro
#endif
}  // namespace nn

namespace {

#ifdef FEFW_NX_PROFILES
struct NxGameProfile {
    const char* build_id;
    uintptr_t main_text_size;
    uintptr_t menu_resume;
    uint32_t menu_resume_insn;
    uint64_t system_menu_reg;
    FefwMenuConfig menu;
    FefwConfigTabConfig config_tab;
    uint8_t has_config_tab;
    uint8_t has_config_header;
    uint8_t has_fixed_pos;
    uint8_t has_reliance;
    fefw_foundation::RelianceLoad reliance_loads[4];
};
static const NxGameProfile kNxProfiles[] = {FEFW_NX_PROFILES};
const NxGameProfile* g_active_profile = nullptr;
#else
constexpr uintptr_t kSigMenuResume = FEFW_GAME_MENU_RESUME;  // instruction after the menu hook site
constexpr uint32_t kSigMenuResumeInsn = FEFW_GAME_MENU_RESUME_INSN;
#endif

uintptr_t g_main = 0;
fefw_foundation::MenuHost g_menu_host;
fefw_foundation::ServiceRegistry g_services;
fefw_foundation::ReadyRegistry g_ready;
volatile int g_plugins_loaded = 0;

volatile int g_reg_lock = 0;
void lock(volatile int* l) {
    while (__atomic_exchange_n(l, 1, __ATOMIC_ACQUIRE) != 0) fefw_nx::sleep_ns(100000);
}
void unlock(volatile int* l) { __atomic_store_n(l, 0, __ATOMIC_RELEASE); }
void reg_lock() { lock(&g_reg_lock); }
void reg_unlock() { unlock(&g_reg_lock); }

uint64_t api_call_game(uintptr_t addr, const uint64_t* args, int nargs) {
    uint64_t a[8] = {};
    for (int i = 0; i < nargs && i < 8; ++i) a[i] = args[i];
    // AAPCS64: unused argument registers are ignored by the callee
    using Fn = uint64_t (*)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
    return reinterpret_cast<Fn>(addr)(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7]);
}

// call_game with x8 = result (AAPCS64 indirect result location).
uint64_t api_call_game_sret(uintptr_t addr, void* result, const uint64_t* args, int nargs) {
    uint64_t a[8] = {};
    for (int i = 0; i < nargs && i < 8; ++i) a[i] = args[i];
    register uint64_t x0 asm("x0") = a[0];
    register uint64_t x1 asm("x1") = a[1];
    register uint64_t x2 asm("x2") = a[2];
    register uint64_t x3 asm("x3") = a[3];
    register uint64_t x4 asm("x4") = a[4];
    register uint64_t x5 asm("x5") = a[5];
    register uint64_t x6 asm("x6") = a[6];
    register uint64_t x7 asm("x7") = a[7];
    register uint64_t x8 asm("x8") = reinterpret_cast<uint64_t>(result);
    register uint64_t fn asm("x16") = addr;
    asm volatile("blr x16"
                 : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5), "+r"(x6), "+r"(x7), "+r"(x8), "+r"(fn)
                 :
                 : "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x17", "x30", "v0", "v1", "v2", "v3", "v4", "v5",
                   "v6", "v7", "v16", "v17", "v18", "v19", "v20", "v21", "v22", "v23", "v24", "v25", "v26", "v27",
                   "v28", "v29", "v30", "v31", "cc", "memory");
    return x0;
}

// Native ARM64 vtable slot targets forwarded to shared MenuHost.
const char* item_text(fefw_foundation::PluginMenuItem* item) { return fefw_foundation::MenuHost::handle_text(item); }
int item_confirm(fefw_foundation::PluginMenuItem* item) { return fefw_foundation::MenuHost::handle_confirm(item); }
int item_right(fefw_foundation::PluginMenuItem* item, int) { return fefw_foundation::MenuHost::handle_step(item, 1); }
int item_left(fefw_foundation::PluginMenuItem* item, int) { return fefw_foundation::MenuHost::handle_step(item, -1); }
void item_dtor_complete(fefw_foundation::PluginMenuItem* item) { g_menu_host.handle_dtor(item, 0); }
void item_dtor_deleting(fefw_foundation::PluginMenuItem* item) { g_menu_host.handle_dtor(item, 1); }
#if defined(FEFW_NX_PROFILES) || defined(FEFW_GAME_CONFIG_MENU_VTABLE)
void item_config_set_pane(fefw_foundation::PluginMenuItem* item) { g_menu_host.handle_config_set_pane(item); }
void item_config_header_pane(fefw_foundation::PluginMenuItem* item) { g_menu_host.handle_config_header_pane(item); }
uint32_t item_config_is_fixed_pos(fefw_foundation::PluginMenuItem*) { return 0; }
#endif

uintptr_t self_base() { return fefw_nx::find_module_base(reinterpret_cast<uintptr_t>(&self_base)); }

uintptr_t main_base() {
    if (g_main) return g_main;
#if FEFW_NX_NRO
    // malloc is imported from main (see the build's import report): its address lies in main's .text.
    uintptr_t m = reinterpret_cast<uintptr_t>(&malloc);
#else
    uintptr_t m = fefw_nx::lookup_symbol_in_other_modules(self_base(), "malloc");
#endif
    uintptr_t base = m ? fefw_nx::find_module_base(m) : 0;
    bool menu_ok = false;
#ifdef FEFW_NX_PROFILES
    if (base) {
        for (const auto& p : kNxProfiles) {
            if (fefw_nx::is_readable(base + p.menu_resume, 4) &&
                *reinterpret_cast<const uint32_t*>(base + p.menu_resume) == p.menu_resume_insn) {
                g_active_profile = &p;
                break;
            }
        }
    }
    if (base && g_active_profile) {
        fefw_foundation::MenuPlatform plat{};
        plat.main_base = base;
        plat.call_game = &api_call_game;
        plat.slot_text = reinterpret_cast<uint64_t>(&item_text);
        plat.slot_confirm = reinterpret_cast<uint64_t>(&item_confirm);
        plat.slot_left = reinterpret_cast<uint64_t>(&item_left);
        plat.slot_right = reinterpret_cast<uint64_t>(&item_right);
        plat.slot_dtor[0] = reinterpret_cast<uint64_t>(&item_dtor_complete);
        plat.slot_dtor[1] = reinterpret_cast<uint64_t>(&item_dtor_deleting);
        plat.lock_fn = &reg_lock;
        plat.unlock_fn = &reg_unlock;
        menu_ok = g_menu_host.init(g_active_profile->menu, plat);
        if (menu_ok && g_active_profile->has_config_tab) {
            uint64_t header_slot =
                g_active_profile->has_config_header ? reinterpret_cast<uint64_t>(&item_config_header_pane) : 0;
            uint64_t fixed_pos_slot =
                g_active_profile->has_fixed_pos ? reinterpret_cast<uint64_t>(&item_config_is_fixed_pos) : 0;
            if (g_menu_host.init_config_tab(g_active_profile->config_tab,
                                            reinterpret_cast<uint64_t>(&item_config_set_pane), header_slot,
                                            fixed_pos_slot)) {
                g_menu_host.register_runtime_info_row();
            }
        }
    }
#else
    if (base && fefw_nx::is_readable(base + kSigMenuResume, 4) &&
        *reinterpret_cast<const uint32_t*>(base + kSigMenuResume) == kSigMenuResumeInsn) {
        FefwMenuConfig cfg{};
        cfg.ui_heap_got = FEFW_GAME_UI_HEAP_GOT;
        cfg.ui_alloc = FEFW_GAME_UI_ALLOC;
        cfg.ui_submenu = FEFW_GAME_UI_SUBMENU;
        cfg.ui_add_item = FEFW_GAME_UI_ADD_ITEM;
        cfg.ui_refresh = FEFW_GAME_UI_REFRESH;
        cfg.ui_item_vtable = FEFW_GAME_UI_ITEM_VTABLE;
        cfg.ui_item_vtable_bytes = FEFW_GAME_UI_ITEM_VTABLE_BYTES;
        cfg.vt_text = FEFW_GAME_VT_TEXT;
        cfg.vt_confirm = FEFW_GAME_VT_CONFIRM;
        cfg.vt_right = FEFW_GAME_VT_RIGHT;
        cfg.vt_left = FEFW_GAME_VT_LEFT;

        fefw_foundation::MenuPlatform plat{};
        plat.main_base = base;
        plat.call_game = &api_call_game;
        plat.slot_text = reinterpret_cast<uint64_t>(&item_text);
        plat.slot_confirm = reinterpret_cast<uint64_t>(&item_confirm);
        plat.slot_left = reinterpret_cast<uint64_t>(&item_left);
        plat.slot_right = reinterpret_cast<uint64_t>(&item_right);
        plat.slot_dtor[0] = reinterpret_cast<uint64_t>(&item_dtor_complete);
        plat.slot_dtor[1] = reinterpret_cast<uint64_t>(&item_dtor_deleting);
        plat.lock_fn = &reg_lock;
        plat.unlock_fn = &reg_unlock;
        menu_ok = g_menu_host.init(cfg, plat);
#if defined(FEFW_GAME_CONFIG_MENU_VTABLE)
        if (menu_ok) {
            FefwConfigTabConfig ccfg{};
            ccfg.config_menu_vtable = FEFW_GAME_CONFIG_MENU_VTABLE;
            ccfg.config_set_tab_count = FEFW_GAME_CONFIG_SET_TAB_COUNT;
            ccfg.config_set_child_visible = FEFW_GAME_CONFIG_SET_CHILD_VISIBLE;
            ccfg.config_set_help_mid = FEFW_GAME_CONFIG_SET_HELP_MID;
            ccfg.config_menu_reg = FEFW_GAME_CONFIG_MENU_REG;
            ccfg.config_tab_max_off = FEFW_GAME_CONFIG_TAB_MAX_OFF;
            ccfg.config_cur_tab_off = FEFW_GAME_CONFIG_CUR_TAB_OFF;
            ccfg.config_layout_off = FEFW_GAME_CONFIG_LAYOUT_OFF;
            ccfg.config_item_cat_off = FEFW_GAME_CONFIG_ITEM_CAT_OFF;
            ccfg.config_item_pane_off = FEFW_GAME_CONFIG_ITEM_PANE_OFF;
            ccfg.vt_set_pane = FEFW_GAME_VT_SET_PANE;
            ccfg.vanilla_tab_count = FEFW_GAME_CONFIG_VANILLA_TABS;
            ccfg.config_title_idx_reg = FEFW_GAME_CONFIG_TITLE_IDX_REG;
            ccfg.config_title_mid_reg = FEFW_GAME_CONFIG_TITLE_MID_REG;
            ccfg.config_title_out_reg = FEFW_GAME_CONFIG_TITLE_OUT_REG;
            ccfg.config_hide_pane_va = FEFW_GAME_CONFIG_HIDE_PANE_VA;
            ccfg.config_help_pane_va = FEFW_GAME_CONFIG_HELP_PANE_VA;
            uint64_t header_slot = 0;
            uint64_t fixed_pos_slot = 0;
#if defined(FEFW_GAME_CONFIG_HEADER_BUILD_PANE) && defined(FEFW_GAME_CONFIG_SET_TEXT_RAW) && \
    defined(FEFW_GAME_CONFIG_HEADER_TITLE_PANE_VA) && defined(FEFW_GAME_VT_POST_ATTACH)
            ccfg.config_header_build_pane = FEFW_GAME_CONFIG_HEADER_BUILD_PANE;
            ccfg.config_set_text_raw = FEFW_GAME_CONFIG_SET_TEXT_RAW;
            ccfg.config_header_title_pane_va = FEFW_GAME_CONFIG_HEADER_TITLE_PANE_VA;
            ccfg.vt_post_attach = FEFW_GAME_VT_POST_ATTACH;
            header_slot = reinterpret_cast<uint64_t>(&item_config_header_pane);
#endif
#if defined(FEFW_GAME_VT_IS_FIXED_POS)
            ccfg.vt_is_fixed_pos = FEFW_GAME_VT_IS_FIXED_POS;
            fixed_pos_slot = reinterpret_cast<uint64_t>(&item_config_is_fixed_pos);
#endif
            if (g_menu_host.init_config_tab(ccfg, reinterpret_cast<uint64_t>(&item_config_set_pane), header_slot,
                                            fixed_pos_slot)) {
                g_menu_host.register_runtime_info_row();
            }
        }
#endif
    }
#endif
    g_main = base;
    fefw_nx::log("game services: main @ %p, menu service %s", reinterpret_cast<void*>(base),
                 menu_ok ? "enabled" : "DISABLED (unknown game build)");
    return base;
}

// ------------------------------------------------------------------------------------------------
// Menu API wrappers -> shared MenuHost
// ------------------------------------------------------------------------------------------------
int register_system_menu_provider(FefwMenuProviderFn fn, void* user) {
    return g_menu_host.register_system_menu_provider(fn, user);
}
int register_menu_group_provider(const char* group_name, FefwMenuProviderFn fn, void* user) {
    return g_menu_host.register_menu_group_provider(group_name, fn, user);
}
int register_menu_group_provider_ordered(const char* group_name, int order, FefwMenuProviderFn fn, void* user) {
    return g_menu_host.register_menu_group_provider_ordered(group_name, order, fn, user);
}
int register_menu_subgroup_provider(const char* group_name, const char* sub_id, int sub_order,
                                    const char* (*title_fn)(void* user, void* item), void* title_user,
                                    int item_order, const char* item_key, FefwMenuProviderFn fn, void* user) {
    return g_menu_host.register_menu_subgroup_provider(group_name, sub_id, sub_order, title_fn, title_user,
                                                       item_order, item_key, fn, user);
}
int register_menu_closed_callback(FefwMenuClosedFn fn, void* user) {
    return g_menu_host.register_menu_closed_callback(fn, user);
}
void* menu_add_entry(void* menu, const FefwMenuEntry* entry) { return g_menu_host.add_entry(menu, entry); }
void* menu_add_config_header(void* menu, const FefwMenuEntry* entry) { return g_menu_host.add_config_header(menu, entry); }
void* menu_open_submenu(void* item) { return g_menu_host.open_submenu(item); }
void menu_refresh(void* item) { g_menu_host.refresh(item); }
int menu_set_step(void* item, FefwMenuStepFn fn) { return fefw_foundation::MenuHost::set_step(item, fn); }
int api_register_service(const char* name, void* ptr) { return g_services.register_service(name, ptr); }
void* api_get_service(const char* name) { return g_services.get_service(name); }
int api_register_plugins_ready_callback(int order, FefwReadyFn fn, void* user) {
    return g_ready.register_callback(order, fn, user);
}
void* api_host_realloc(void* ptr, size_t /*old_size*/, size_t new_size) {
    if (new_size == 0) {
        if (ptr) free(ptr);
        return nullptr;
    }
    if (!ptr) return malloc(new_size);
    return realloc(ptr, new_size);
}
int api_menu_is_open() { return g_menu_host.live_rows() > 0 ? 1 : 0; }

// ------------------------------------------------------------------------------------------------
// Mid-function hooks & frame callbacks
// ------------------------------------------------------------------------------------------------
constexpr int kMaxCallbacks = 32;
struct FrameCallback {
    FefwFrameFn fn;
    void* user;
};
FrameCallback g_frame_callbacks[kMaxCallbacks];
int g_frame_callback_count = 0;

// Mid-function hook sites from the game profile (FEFW_MID_HOOK_SITES).
struct MidHookSiteDef {
    const char* name;
    uintptr_t va;
    uint32_t insn;
};
const MidHookSiteDef kMidHookSites[] = {FEFW_MID_HOOK_SITES{"", 0, 0}};
constexpr int kMidHookCount = static_cast<int>(sizeof(kMidHookSites) / sizeof(kMidHookSites[0])) - 1;

#if defined(FEFW_HOOK_MODE_DYNAMIC) && FEFW_HOOK_MODE_DYNAMIC
#define FEFW_HAS_DYN_HOOKS 1
#else
#define FEFW_HAS_DYN_HOOKS 0
#endif

#if !FEFW_HAS_DYN_HOOKS || (defined(FEFW_HOOK_MODE_HYBRID) && FEFW_HOOK_MODE_HYBRID)
#define FEFW_HAS_STATIC_HOOKS 1
#else
#define FEFW_HAS_STATIC_HOOKS 0
#endif

#if FEFW_HAS_STATIC_HOOKS

constexpr int kMidSlots = FEFW_MAX_MID_HOOKS;
constexpr int kMaxActiveThreadsPerSite = 8;
static_assert(kMidHookCount <= kMidSlots, "game profile has more mid hooks than static slots");
fefw_foundation::OrderedMidHookList g_mid_hooks[kMidSlots];
volatile uintptr_t g_mid_active_tid[kMidSlots][kMaxActiveThreadsPerSite];

uintptr_t current_thread_id() {
    uintptr_t tid = 0;
    asm volatile("mrs %0, tpidrro_el0" : "=r"(tid));
    return tid;
}

void run_mid_hooks(int slot, uint64_t* ctx) {
    if (g_mid_hooks[slot].count() == 0) return;
    // Per-site same-thread re-entrancy guard (tpidrro_el0): blocks recursive re-entry on the same thread
    // while allowing distinct worker threads to execute the same hook site concurrently.
    uintptr_t tid = current_thread_id();
    int claimed = -1;
    if (tid != 0) {
        volatile uintptr_t* tids = g_mid_active_tid[slot];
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
    g_mid_hooks[slot].dispatch(ctx);
    if (claimed >= 0) {
        __atomic_store_n(&g_mid_active_tid[slot][claimed], 0, __ATOMIC_RELEASE);
    }
}

#endif  // FEFW_HAS_STATIC_HOOKS

int register_mid_hook_at(uintptr_t main_rel_va, uint32_t expected_insn, int32_t order, FefwMidHookFn fn, void* user) {
    if (!fn) return 0;
    int added = 0;
    lock(&g_reg_lock);
#if FEFW_HAS_STATIC_HOOKS
    // Static IPS sites (all sites in static mode; runtime menu sites in hybrid mode) take priority so we never
    // patch over an IPS branch with a dynamic trampoline (even when the static site's callback list is full).
    bool matched_static = false;
    for (int k = 0; k < kMidHookCount; ++k) {
        if (kMidHookSites[k].va != main_rel_va) continue;
        matched_static = true;
        if (expected_insn != 0 && kMidHookSites[k].insn != expected_insn) {
            unlock(&g_reg_lock);
            return 0;
        }
        if (g_mid_hooks[k].insert(order, fn, user)) ++added;
    }
    if (matched_static) {
        unlock(&g_reg_lock);
        return added > 0 ? 1 : 0;
    }
#endif
#if FEFW_HAS_DYN_HOOKS
    fefw_foundation::OrderedMidHookList* list = nullptr;
    int slot = fefw_nx::dynpatch::install_site(main_rel_va, expected_insn, &list);
    if (slot >= 0 && list && list->insert(order, fn, user)) ++added;
#endif
    unlock(&g_reg_lock);
    return added > 0 ? 1 : 0;
}

int register_mid_hook_ordered(const char* name, int32_t order, FefwMidHookFn fn, void* user) {
    if (!name || !fn) return 0;
    int added = 0;
    lock(&g_reg_lock);
    for (int k = 0; k < kMidHookCount; ++k) {
        if (strcmp(kMidHookSites[k].name, name) != 0) continue;
#if FEFW_HAS_STATIC_HOOKS
        if (g_mid_hooks[k].insert(order, fn, user)) ++added;
#elif FEFW_HAS_DYN_HOOKS
        fefw_foundation::OrderedMidHookList* list = nullptr;
        int slot = fefw_nx::dynpatch::install_site(kMidHookSites[k].va, kMidHookSites[k].insn, &list);
        if (slot >= 0 && list && list->insert(order, fn, user)) ++added;
#endif
    }
    unlock(&g_reg_lock);
    return added > 0;
}

int register_mid_hook(const char* name, FefwMidHookFn fn, void* user) {
    return register_mid_hook_ordered(name, 0, fn, user);
}

// The System menu service: the profile's "system_menu" hook site, where the menu container is in register
// FEFW_GAME_SYSTEM_MENU_REG.
void on_system_menu(void*, uint64_t* ctx) {
    if (!main_base() || !g_menu_host.is_ready()) return;
#ifdef FEFW_NX_PROFILES
    if (!g_active_profile) return;
    g_menu_host.on_system_menu(reinterpret_cast<void*>(ctx[g_active_profile->system_menu_reg]));
#else
    g_menu_host.on_system_menu(reinterpret_cast<void*>(ctx[FEFW_GAME_SYSTEM_MENU_REG]));
#endif
}

void on_config_menu_items(void*, uint64_t* ctx) {
    if (!main_base() || !g_menu_host.is_config_tab_ready()) return;
    g_menu_host.on_config_menu_items(reinterpret_cast<void*>(ctx[g_menu_host.config_tab_cfg().config_menu_reg]));
}

void on_config_tab_title_pre(void*, uint64_t* ctx) {
    if (!main_base() || !g_menu_host.is_config_tab_ready()) return;
    g_menu_host.on_config_tab_title_pre(ctx);
}

void on_config_tab_title_post(void*, uint64_t* ctx) {
    if (!main_base() || !g_menu_host.is_config_tab_ready()) return;
    g_menu_host.on_config_tab_title_post(ctx);
}

void on_config_item_set_pane(void*, uint64_t* ctx) {
    if (!main_base() || !g_menu_host.is_config_tab_ready()) return;
    g_menu_host.on_config_item_set_pane(reinterpret_cast<void*>(ctx[0]));
}

void on_config_select_help(void*, uint64_t* ctx) {
    if (!main_base() || !g_menu_host.is_config_tab_ready()) return;
    g_menu_host.on_config_select_help(reinterpret_cast<void*>(ctx[0]));
}

volatile int g_config_tab_hook_state = 0;  // 0 = unattempted, 1 = ok, -1 = failed

bool ensure_config_tab_hooks() {
    int st = __atomic_load_n(&g_config_tab_hook_state, __ATOMIC_ACQUIRE);
    if (st != 0) return st > 0;
    if (!main_base() || !g_menu_host.is_config_tab_ready()) {
        __atomic_store_n(&g_config_tab_hook_state, -1, __ATOMIC_RELEASE);
        return false;
    }

    struct HookSpec {
        const char* name;
        FefwMidHookFn fn;
    };
    static const HookSpec kSpecs[5] = {
        {"config_menu_items", &on_config_menu_items},
        {"config_tab_title_pre", &on_config_tab_title_pre},
        {"config_tab_title_post", &on_config_tab_title_post},
        {"config_item_set_pane", &on_config_item_set_pane},
        {"config_select_help", &on_config_select_help},
    };

    // Phase 1: zero-side-effect pre-flight check across all 5 hook sites.
    bool all_ok = true;
    lock(&g_reg_lock);
    for (int i = 0; i < 5; ++i) {
        bool found = false;
        for (int k = 0; k < kMidHookCount; ++k) {
            if (strcmp(kMidHookSites[k].name, kSpecs[i].name) != 0) continue;
#if FEFW_HAS_DYN_HOOKS && !FEFW_HAS_STATIC_HOOKS
            if (!fefw_nx::dynpatch::can_install_site(kMidHookSites[k].va, kMidHookSites[k].insn)) {
                found = false;
                break;
            }
#endif
            found = true;
        }
        if (!found) {
            all_ok = false;
            break;
        }
    }
    unlock(&g_reg_lock);

    if (!all_ok) {
        fefw_nx::log("config tab: pre-flight failed (missing or unpatchable hook site)");
        __atomic_store_n(&g_config_tab_hook_state, -1, __ATOMIC_RELEASE);
        return false;
    }

    // Phase 2: commit all 5 hook registrations (never holding g_reg_lock across register_mid_hook).
    for (int i = 0; i < 5; ++i) {
        if (!register_mid_hook(kSpecs[i].name, kSpecs[i].fn, nullptr)) {
            fefw_nx::log("config tab: failed to register '%s'", kSpecs[i].name);
            __atomic_store_n(&g_config_tab_hook_state, -1, __ATOMIC_RELEASE);
            return false;
        }
    }
    __atomic_store_n(&g_config_tab_hook_state, 1, __ATOMIC_RELEASE);
    return true;
}

int register_config_tab_provider(int order, FefwMenuProviderFn fn, void* user) {
    if (!fn || !ensure_config_tab_hooks()) return 0;
    return g_menu_host.register_config_tab_provider(order, fn, user);
}

const char* api_get_main_build_id() {
#if defined(FEFW_NX_PROFILES)
    return g_active_profile ? g_active_profile->build_id : "";
#elif defined(FEFW_MAIN_BUILD_ID)
    return g_menu_host.is_ready() ? FEFW_MAIN_BUILD_ID : "";
#else
    return "";
#endif
}

int register_frame_callback(FefwFrameFn fn, void* user) {
    lock(&g_reg_lock);
    int ok = fn && g_frame_callback_count < kMaxCallbacks;
    if (ok) {
        g_frame_callbacks[g_frame_callback_count].fn = fn;
        g_frame_callbacks[g_frame_callback_count].user = user;
        __atomic_store_n(&g_frame_callback_count, g_frame_callback_count + 1, __ATOMIC_RELEASE);
    }
    unlock(&g_reg_lock);
    return ok;
}

// ------------------------------------------------------------------------------------------------
// Frame tick + button injection (from the game's npad polling)
// ------------------------------------------------------------------------------------------------
volatile uint64_t g_inject_buttons = 0;
volatile uint32_t g_inject_frames = 0;
volatile uint64_t g_buttons_accum = 0;
volatile uint64_t g_last_buttons = 0;
volatile int g_tick_busy = 0;
uint64_t g_last_tick = 0;
uint64_t g_frame = 0;

uint64_t api_v2_get_buttons() { return __atomic_load_n(&g_last_buttons, __ATOMIC_ACQUIRE); }

void inject_buttons(uint64_t buttons, uint32_t frames) {
    __atomic_store_n(&g_inject_buttons, buttons, __ATOMIC_RELEASE);
    __atomic_store_n(&g_inject_frames, frames, __ATOMIC_RELEASE);
}

uint64_t counter_ticks() {
    uint64_t v;
    asm volatile("mrs %0, cntpct_el0" : "=r"(v));
    return v;
}

// The game polls several npad ids / styles per frame: coalesce into one tick per >= 8 ms.
void frame_tick() {
    if (__atomic_exchange_n(&g_tick_busy, 1, __ATOMIC_ACQUIRE) != 0) return;
    uint64_t now = counter_ticks();
    if (now - g_last_tick >= 19200000ull / 125) {  // 19.2 MHz system counter
        g_last_tick = now;
        ++g_frame;
        uint64_t btns = __atomic_exchange_n(&g_buttons_accum, 0, __ATOMIC_ACQ_REL);
        __atomic_store_n(&g_last_buttons, btns, __ATOMIC_RELEASE);
        uint32_t f = __atomic_load_n(&g_inject_frames, __ATOMIC_ACQUIRE);
        if (f) __atomic_store_n(&g_inject_frames, f - 1, __ATOMIC_RELEASE);
        if (__atomic_load_n(&g_plugins_loaded, __ATOMIC_ACQUIRE)) {
            g_ready.fire_once();
        }
        int n = __atomic_load_n(&g_frame_callback_count, __ATOMIC_ACQUIRE);
        for (int i = 0; i < n; ++i) g_frame_callbacks[i].fn(g_frame_callbacks[i].user, g_frame);
        g_menu_host.flush_menu_closed();
        fefw_nx::settings_flush();
    }
    __atomic_store_n(&g_tick_busy, 0, __ATOMIC_RELEASE);
}

// nn::hid::Npad*State: { s64 sampling_number; NpadButtonSet buttons; AnalogStick l, r; attributes; }
void post_npad(void* state) {
    if (state) {
        uint64_t btns = reinterpret_cast<const uint64_t*>(state)[1];
        __atomic_fetch_or(&g_buttons_accum, btns, __ATOMIC_RELAXED);
    }
    frame_tick();
    if (__atomic_load_n(&g_inject_frames, __ATOMIC_ACQUIRE) && state) {
        reinterpret_cast<uint64_t*>(state)[1] |= __atomic_load_n(&g_inject_buttons, __ATOMIC_ACQUIRE);
    }
}

// ------------------------------------------------------------------------------------------------
// Plugin host
// ------------------------------------------------------------------------------------------------
void api_log(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fefw_nx::vlog(fmt, ap);
    va_end(ap);
}

int api_is_readable(uintptr_t addr, size_t size) { return fefw_nx::is_readable(addr, size) ? 1 : 0; }

char g_language[8] = "";

const char* api_get_language() { return g_language; }

// Backwards-compatibility table for plugins compiled against legacy FefwApi v2
// (which check api->version == 2 strictly and may read an optional get_buttons() slot at +0x60).
struct FefwApiV2Compat {
    uint32_t version;
    uint32_t size;
    uintptr_t main_base;
    void (*log)(const char* fmt, ...);
    int (*register_system_menu_provider)(FefwMenuProviderFn fn, void* user);
    int (*register_frame_callback)(FefwFrameFn fn, void* user);
    void (*inject_buttons)(uint64_t buttons, uint32_t frames);
    void* (*menu_add_entry)(void* menu, const FefwMenuEntry* entry);
    void* (*menu_open_submenu)(void* item);
    void (*menu_refresh)(void* item);
    int (*is_readable)(uintptr_t addr, size_t size);
    int (*register_mid_hook)(const char* name, FefwMidHookFn fn, void* user);
    const char* (*get_language)(void);
    uint64_t (*get_buttons)(void);
};
static_assert(offsetof(FefwApiV2Compat, get_language) == offsetof(FefwApi, get_language),
              "FefwApiV2Compat prefix must match FefwApi");
static_assert(offsetof(FefwApiV2Compat, get_buttons) == 0x60, "FefwApiV2Compat::get_buttons must sit at +0x60");
static_assert(sizeof(FefwApiV2Compat) == 0x68, "FefwApiV2Compat must be 0x68 bytes");

FefwApi g_api{};
FefwApiV2Compat g_api_v2{};

using Result = uint32_t;
void* alloc_pages(size_t size) {
    size = (size + 0xFFF) & ~size_t(0xFFF);
    auto raw = reinterpret_cast<uintptr_t>(malloc(size + 0x1000));
    if (!raw) return nullptr;
    void* p = reinterpret_cast<void*>((raw + 0xFFF) & ~uintptr_t(0xFFF));
    memset(p, 0, size);
    return p;
}

struct ListCtx {
    static constexpr int kMaxPlugins = 64;
    char names[kMaxPlugins][64];
    int count;
};

void collect_nro(void* ctx, const char* name) {
    auto* c = static_cast<ListCtx*>(ctx);
    size_t n = strlen(name);
    if (c->count < ListCtx::kMaxPlugins && n > 4 && n < 60 && strcmp(name + n - 4, ".nro") == 0) {
        memcpy(c->names[c->count], name, n - 4);
        c->names[c->count][n - 4] = 0;
        ++c->count;
    }
}

void sort_plugin_names(ListCtx& list) {
    for (int i = 1; i < list.count; ++i) {
        char key[64];
        memcpy(key, list.names[i], sizeof(key));
        int j = i - 1;
        while (j >= 0 && strcmp(list.names[j], key) > 0) {
            memcpy(list.names[j + 1], list.names[j], sizeof(key));
            --j;
        }
        memcpy(list.names[j + 1], key, sizeof(key));
    }
}

}  // namespace

void fefw_nx::note_game_file(const char* vpath) {
    if (!vpath || strncmp(vpath, "/Msg/", 5) != 0) return;
    const char* lang = vpath + 5;
    const char* slash = strchr(lang, '/');
    size_t n = slash ? static_cast<size_t>(slash - lang) : 0;
    if (n == 0 || n >= sizeof(g_language) || (strncmp(g_language, lang, n) == 0 && g_language[n] == 0)) return;
    char tmp[sizeof(g_language)] = {};
    memcpy(tmp, lang, n);
    memcpy(g_language, tmp, sizeof(g_language));  // whole-buffer copy: readers never see a half-written code
    log("game language: %s", g_language);
}

bool fefw_nx::reliance_patch_active() {
#if defined(FEFW_NX_PROFILES)
    if (!g_active_profile || !g_active_profile->has_reliance) return false;
    return fefw_foundation::unsigned_reliance_loads(main_base(), g_active_profile->reliance_loads, is_readable);
#elif defined(FEFW_RELIANCE_LOADS)
    constexpr fefw_foundation::RelianceLoad loads[] = {FEFW_RELIANCE_LOADS};
    return fefw_foundation::unsigned_reliance_loads(main_base(), loads, is_readable);
#else
    return false;
#endif
}

size_t fefw_nx::probed_skill_row_limit() {
    const auto* mask = static_cast<const uint32_t*>(g_services.get_service("fefw.skill_mask_logged"));
    if (mask && *mask >= 0xFFFu && *mask <= 0xFFFFu) {
        return static_cast<size_t>(*mask) + 1u;
    }
    return 0;
}

void fefw_nx::load_plugins(const char* mount, PluginReadFn read_file, PluginListFn list_dir) {
    uintptr_t mb = main_base();
#if FEFW_HAS_STATIC_HOOKS
    // Static / Hybrid mode: always arm the core runtime menu hooks (System menu + Options > Mods info row)
    // unconditionally, even for data-only setups (0 .nro plugins) or when code plugins don't register a Mods tab.
    register_mid_hook("system_menu", &on_system_menu, nullptr);
    ensure_config_tab_hooks();
#endif

    g_services.set_lock(&reg_lock, &reg_unlock);
    g_ready.set_lock(&reg_lock, &reg_unlock);

    static FefwRuntimeStatusV1 g_runtime_status = {};
    g_runtime_status.version = 1u;
    g_runtime_status.size = sizeof(FefwRuntimeStatusV1);
#if FEFW_HAS_STATIC_HOOKS
    g_runtime_status.static_mid_hook_count = static_cast<uint16_t>(kMidHookCount);
#else
    g_runtime_status.static_mid_hook_count = 0u;
#endif
#if FEFW_HAS_DYN_HOOKS
    g_runtime_status.dynpatch_required = 1u;
    g_runtime_status.dynpatch_available = 0u;
#else
    g_runtime_status.dynpatch_required = 0u;
    g_runtime_status.dynpatch_available = 1u;
#endif
    g_runtime_status.skipped_plugin_count = 0u;
    g_runtime_status.loaded_plugin_count = 0u;
    g_runtime_status.runtime_alert = nullptr;
    g_services.register_service(FEFW_RUNTIME_STATUS_SERVICE_V1, &g_runtime_status);

    char dir[96];
    snprintf(dir, sizeof(dir), "%s:/fefw/plugins", mount);
    static ListCtx list;  // large: keep off the (game) stack
    list.count = 0;
    if (!list_dir(dir, &collect_nro, &list) || list.count == 0) {
        __atomic_store_n(&g_plugins_loaded, 1, __ATOMIC_RELEASE);
        return;
    }
    sort_plugin_names(list);

    bool static_fallback_only = false;
#if defined(FEFW_STATIC_FALLBACK_PLUGINS) && FEFW_HAS_STATIC_HOOKS
    static const char* const kStaticFallbackPlugins[] = {FEFW_STATIC_FALLBACK_PLUGINS};
    auto is_static_fallback_plugin = [](const char* pname) -> bool {
        if (!pname) return false;
        for (size_t i = 0; kStaticFallbackPlugins[i] != nullptr; ++i) {
            if (strcmp(kStaticFallbackPlugins[i], pname) == 0) return true;
        }
        return false;
    };
#else
    auto is_static_fallback_plugin = [](const char*) -> bool { return false; };
#endif

#if FEFW_HAS_DYN_HOOKS
#ifdef FEFW_NX_PROFILES
    const size_t main_text_sz = g_active_profile ? static_cast<size_t>(g_active_profile->main_text_size)
                                                 : static_cast<size_t>(FEFW_MAIN_TEXT_SIZE);
#else
    const size_t main_text_sz = static_cast<size_t>(FEFW_MAIN_TEXT_SIZE);
#endif
    if (!fefw_nx::dynpatch::init(mb, main_text_sz)) {
        static const char kAlert[] = "dynamic hooks unavailable";
        fefw_foundation::set_runtime_alert(kAlert);
        g_runtime_status.dynpatch_available = 0u;
        g_runtime_status.runtime_alert = kAlert;

        int allowed_count = 0;
        for (int i = 0; i < list.count; ++i) {
            if (is_static_fallback_plugin(list.names[i])) ++allowed_count;
        }
        int skipped_count = list.count - allowed_count;
        g_runtime_status.skipped_plugin_count = static_cast<uint16_t>(skipped_count);

        if (allowed_count == 0) {
            log("dynpatch: unavailable; skipping %d code plugin(s) to avoid partial initialization "
                "(on Atmosphere/strict KAC kernels, patch exefs/main.npdm with npdm_patcher)",
                list.count);
            __atomic_store_n(&g_plugins_loaded, 1, __ATOMIC_RELEASE);
            return;
        }
        log("dynpatch: unavailable; static-fallback mode active: loading %d allowlisted plugin(s), "
            "skipping %d code plugin(s) (on Atmosphere/strict KAC kernels, patch exefs/main.npdm with npdm_patcher)",
            allowed_count, skipped_count);
        static_fallback_only = true;
    } else {
        g_runtime_status.dynpatch_available = 1u;
        g_runtime_status.runtime_alert = nullptr;
    }
#if !FEFW_HAS_STATIC_HOOKS
    // Pure dynamic mode: arm the runtime menu hooks once dynpatch is ready.
    register_mid_hook("system_menu", &on_system_menu, nullptr);
    ensure_config_tab_hooks();
#endif
#endif
    g_api.version = FEFW_PLUGIN_API_VERSION;
    g_api.size = sizeof(FefwApi);
    g_api.main_base = mb;
    g_api.log = &api_log;
    g_api.register_system_menu_provider = &register_system_menu_provider;
    g_api.register_frame_callback = &register_frame_callback;
    g_api.inject_buttons = &inject_buttons;
    g_api.menu_add_entry = &menu_add_entry;
    g_api.menu_open_submenu = &menu_open_submenu;
    g_api.menu_refresh = &menu_refresh;
    g_api.is_readable = &api_is_readable;
    g_api.register_mid_hook = &register_mid_hook;
    g_api.get_language = &api_get_language;
    g_api.call_game = &api_call_game;
    g_api.register_menu_closed_callback = &register_menu_closed_callback;
    g_api.call_game_sret = &api_call_game_sret;
    g_api.settings_get = &fefw_nx::settings_get;
    g_api.settings_set = &fefw_nx::settings_set;
    g_api.menu_set_step = &menu_set_step;
    g_api.register_menu_group_provider = &register_menu_group_provider;
    g_api.register_menu_group_provider_ordered = &register_menu_group_provider_ordered;
    g_api.register_menu_subgroup_provider = &register_menu_subgroup_provider;
    g_api.register_service = &api_register_service;
    g_api.get_service = &api_get_service;
    g_api.vfs_list_dir = &fefw_nx::vfs_list_dir;
    g_api.vfs_read_file = &fefw_nx::vfs_read_file;
    g_api.blob_register = &fefw_nx::blob_register;
    g_api.blob_read = &fefw_nx::blob_read;
    g_api.blob_write = &fefw_nx::blob_write;
    g_api.register_plugins_ready_callback = &api_register_plugins_ready_callback;
    g_api.host_realloc = &api_host_realloc;
    g_api.menu_is_open = &api_menu_is_open;
    g_api.register_mid_hook_ordered = &register_mid_hook_ordered;
    g_api.register_mid_hook_at = &register_mid_hook_at;
    g_api.register_config_tab_provider = &register_config_tab_provider;
    g_api.menu_add_config_header = &menu_add_config_header;
    g_api.get_main_build_id = &api_get_main_build_id;

    memcpy(&g_api_v2, &g_api, offsetof(FefwApiV2Compat, get_buttons));
    g_api_v2.version = 2u;
    g_api_v2.size = sizeof(FefwApiV2Compat);
    g_api_v2.get_buttons = &api_v2_get_buttons;

#if FEFW_NX_NRO
    auto ro_init = static_cast<Result (*)()>(nullptr);
    auto ro_register = reinterpret_cast<Result (*)(void*, const void*)>(&nn::ro::RegisterModuleInfo);
    auto ro_bufsize = reinterpret_cast<Result (*)(size_t*, const void*)>(&nn::ro::GetBufferSize);
    auto ro_load = reinterpret_cast<Result (*)(void*, const void*, void*, size_t, int)>(&nn::ro::LoadModule);
    auto ro_lookup = reinterpret_cast<Result (*)(uintptr_t*, const void*, const char*)>(&nn::ro::LookupModuleSymbol);
    if (!ro_register || !ro_bufsize || !ro_load || !ro_lookup) {
        log("plugins: nn::ro entry points not found");
        return;
    }
#else
    auto ro_init = reinterpret_cast<Result (*)()>(resolve_sdk_symbol("_ZN2nn2ro10InitializeEv"));
    auto ro_register = reinterpret_cast<Result (*)(void*, const void*)>(
        resolve_sdk_symbol("_ZN2nn2ro18RegisterModuleInfoEPNS0_16RegistrationInfoEPKv"));
    auto ro_bufsize = reinterpret_cast<Result (*)(size_t*, const void*)>(
        resolve_sdk_symbol("_ZN2nn2ro13GetBufferSizeEPmPKv"));
    auto ro_load = reinterpret_cast<Result (*)(void*, const void*, void*, size_t, int)>(
        resolve_sdk_symbol("_ZN2nn2ro10LoadModuleEPNS0_6ModuleEPKvPvmi"));
    auto ro_lookup = reinterpret_cast<Result (*)(uintptr_t*, const void*, const char*)>(
        resolve_sdk_symbol("_ZN2nn2ro18LookupModuleSymbolEPmPKNS0_6ModuleEPKc"));
    if (!ro_init || !ro_register || !ro_bufsize || !ro_load || !ro_lookup) {
        log("plugins: nn::ro entry points not found");
        return;
    }
    ro_init();  // static loader only; the NRO bootstrap already initialized nn::ro
#endif

    for (int i = 0; i < list.count; ++i) {
        const char* name = list.names[i];
        if (static_fallback_only && !is_static_fallback_plugin(name)) {
            log("plugin %s: skipped (dynpatch unavailable)", name);
            continue;
        }
        char path[160];
        void* nro = nullptr;
        void* nrr = nullptr;
        size_t nro_size = 0, nrr_size = 0;
        snprintf(path, sizeof(path), "%s/%s.nro", dir, name);
        bool ok = read_file(path, &nro, &nro_size);
        snprintf(path, sizeof(path), "%s/%s.nrr", dir, name);
        ok = ok && read_file(path, &nrr, &nrr_size);
        if (!ok) {
            log("plugin %s: missing .nro or .nrr", name);
            continue;
        }
        void* reg = alloc_pages(0x1000);
        void* mod = alloc_pages(0x1000);
        Result r = ro_register(reg, nrr);
        size_t bss_size = 0;
        if (r == 0) r = ro_bufsize(&bss_size, nro);
        void* bss = (r == 0 && bss_size) ? alloc_pages(bss_size) : nullptr;
        if (r == 0) r = ro_load(mod, nro, bss, bss_size, 1 /* BindFlag_Now */);
        uintptr_t entry = 0;
        if (r == 0) r = ro_lookup(&entry, mod, "fefw_plugin_main");
        if (r != 0 || !entry) {
            log("plugin %s: load failed (0x%x)", name, r);
            continue;
        }
        auto main_fn = reinterpret_cast<FefwPluginMainFn>(entry);
        int rc = main_fn(&g_api);
        if (rc != 0) {
            int rc_v2 = main_fn(reinterpret_cast<const FefwApi*>(&g_api_v2));
            if (rc_v2 == 0) {
                ++g_runtime_status.loaded_plugin_count;
                log("plugin %s: loaded via legacy API v2 fallback", name);
                continue;
            }
        } else {
            ++g_runtime_status.loaded_plugin_count;
        }
        log("plugin %s: loaded, fefw_plugin_main -> %d", name, rc);
    }
    __atomic_store_n(&g_plugins_loaded, 1, __ATOMIC_RELEASE);
}

// ------------------------------------------------------------------------------------------------
// Bootstrap entry points (looked up by name with nn::ro::LookupSymbol, see nx/boot/boot.c)
// ------------------------------------------------------------------------------------------------
extern "C" {

#if FEFW_NX_NRO
FEFW_EXPORT void fefw_hid_GetNpadStateHandheld(nn::hid::NpadHandheldState* s, const unsigned int* id) {
    nn::hid::GetNpadState(s, *id);
    post_npad(s);
}
FEFW_EXPORT void fefw_hid_GetNpadStateJoyDual(nn::hid::NpadJoyDualState* s, const unsigned int* id) {
    nn::hid::GetNpadState(s, *id);
    post_npad(s);
}
FEFW_EXPORT void fefw_hid_GetNpadStateFullKey(nn::hid::NpadFullKeyState* s, const unsigned int* id) {
    nn::hid::GetNpadState(s, *id);
    post_npad(s);
}
#endif

#if FEFW_HAS_STATIC_HOOKS
// Mid-function hook entry points, one per profile slot (the bootstrap looks them up by name).
#define FEFW_MID_ENTRY(k) \
    FEFW_EXPORT void fefw_mid_##k(uint64_t* ctx) { if ((k) < kMidHookCount) run_mid_hooks((k), ctx); }
FEFW_MID_ENTRY(0) FEFW_MID_ENTRY(1) FEFW_MID_ENTRY(2) FEFW_MID_ENTRY(3) FEFW_MID_ENTRY(4) FEFW_MID_ENTRY(5) FEFW_MID_ENTRY(6) FEFW_MID_ENTRY(7)
FEFW_MID_ENTRY(8) FEFW_MID_ENTRY(9) FEFW_MID_ENTRY(10) FEFW_MID_ENTRY(11) FEFW_MID_ENTRY(12) FEFW_MID_ENTRY(13) FEFW_MID_ENTRY(14) FEFW_MID_ENTRY(15)
FEFW_MID_ENTRY(16) FEFW_MID_ENTRY(17) FEFW_MID_ENTRY(18) FEFW_MID_ENTRY(19) FEFW_MID_ENTRY(20) FEFW_MID_ENTRY(21) FEFW_MID_ENTRY(22) FEFW_MID_ENTRY(23)
FEFW_MID_ENTRY(24) FEFW_MID_ENTRY(25) FEFW_MID_ENTRY(26) FEFW_MID_ENTRY(27) FEFW_MID_ENTRY(28) FEFW_MID_ENTRY(29) FEFW_MID_ENTRY(30) FEFW_MID_ENTRY(31)
FEFW_MID_ENTRY(32) FEFW_MID_ENTRY(33) FEFW_MID_ENTRY(34) FEFW_MID_ENTRY(35) FEFW_MID_ENTRY(36) FEFW_MID_ENTRY(37) FEFW_MID_ENTRY(38) FEFW_MID_ENTRY(39)
FEFW_MID_ENTRY(40) FEFW_MID_ENTRY(41) FEFW_MID_ENTRY(42) FEFW_MID_ENTRY(43) FEFW_MID_ENTRY(44) FEFW_MID_ENTRY(45) FEFW_MID_ENTRY(46) FEFW_MID_ENTRY(47)
FEFW_MID_ENTRY(48) FEFW_MID_ENTRY(49) FEFW_MID_ENTRY(50) FEFW_MID_ENTRY(51) FEFW_MID_ENTRY(52) FEFW_MID_ENTRY(53) FEFW_MID_ENTRY(54) FEFW_MID_ENTRY(55)
FEFW_MID_ENTRY(56) FEFW_MID_ENTRY(57) FEFW_MID_ENTRY(58) FEFW_MID_ENTRY(59) FEFW_MID_ENTRY(60) FEFW_MID_ENTRY(61) FEFW_MID_ENTRY(62) FEFW_MID_ENTRY(63)
FEFW_MID_ENTRY(64) FEFW_MID_ENTRY(65) FEFW_MID_ENTRY(66) FEFW_MID_ENTRY(67) FEFW_MID_ENTRY(68) FEFW_MID_ENTRY(69) FEFW_MID_ENTRY(70) FEFW_MID_ENTRY(71)
FEFW_MID_ENTRY(72) FEFW_MID_ENTRY(73) FEFW_MID_ENTRY(74) FEFW_MID_ENTRY(75) FEFW_MID_ENTRY(76) FEFW_MID_ENTRY(77) FEFW_MID_ENTRY(78) FEFW_MID_ENTRY(79)
FEFW_MID_ENTRY(80) FEFW_MID_ENTRY(81) FEFW_MID_ENTRY(82) FEFW_MID_ENTRY(83) FEFW_MID_ENTRY(84) FEFW_MID_ENTRY(85) FEFW_MID_ENTRY(86) FEFW_MID_ENTRY(87)
FEFW_MID_ENTRY(88) FEFW_MID_ENTRY(89) FEFW_MID_ENTRY(90) FEFW_MID_ENTRY(91) FEFW_MID_ENTRY(92) FEFW_MID_ENTRY(93) FEFW_MID_ENTRY(94) FEFW_MID_ENTRY(95)
FEFW_MID_ENTRY(96) FEFW_MID_ENTRY(97) FEFW_MID_ENTRY(98) FEFW_MID_ENTRY(99) FEFW_MID_ENTRY(100) FEFW_MID_ENTRY(101) FEFW_MID_ENTRY(102) FEFW_MID_ENTRY(103)
FEFW_MID_ENTRY(104) FEFW_MID_ENTRY(105) FEFW_MID_ENTRY(106) FEFW_MID_ENTRY(107) FEFW_MID_ENTRY(108) FEFW_MID_ENTRY(109) FEFW_MID_ENTRY(110) FEFW_MID_ENTRY(111)
FEFW_MID_ENTRY(112) FEFW_MID_ENTRY(113) FEFW_MID_ENTRY(114) FEFW_MID_ENTRY(115) FEFW_MID_ENTRY(116) FEFW_MID_ENTRY(117) FEFW_MID_ENTRY(118) FEFW_MID_ENTRY(119)
FEFW_MID_ENTRY(120) FEFW_MID_ENTRY(121) FEFW_MID_ENTRY(122) FEFW_MID_ENTRY(123) FEFW_MID_ENTRY(124) FEFW_MID_ENTRY(125) FEFW_MID_ENTRY(126) FEFW_MID_ENTRY(127)
FEFW_MID_ENTRY(128) FEFW_MID_ENTRY(129) FEFW_MID_ENTRY(130) FEFW_MID_ENTRY(131) FEFW_MID_ENTRY(132) FEFW_MID_ENTRY(133) FEFW_MID_ENTRY(134) FEFW_MID_ENTRY(135)
FEFW_MID_ENTRY(136) FEFW_MID_ENTRY(137) FEFW_MID_ENTRY(138) FEFW_MID_ENTRY(139) FEFW_MID_ENTRY(140) FEFW_MID_ENTRY(141) FEFW_MID_ENTRY(142) FEFW_MID_ENTRY(143)
#undef FEFW_MID_ENTRY
#endif

}  // extern "C"
