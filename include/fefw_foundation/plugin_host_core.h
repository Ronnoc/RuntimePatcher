// SPDX-License-Identifier: MIT
// FEFW RuntimePatcher — platform-independent plugin host core (System menu service + settings store).
//
// Shared by both the Switch NRO runtime (nx/src/nx_game_hooks.cpp, nx/src/nx_settings.cpp) and the PC recompilation
// host (dll/nxmod_runtime_patcher.cpp). Contains no game addresses, no OS headers, and no platform-specific hooks.
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "fefw_foundation/plugin_api.h"

#ifdef __cplusplus
extern "C" {
#endif

// Game-specific UI offsets/sizes supplied by the platform host (from game profile / hooks_gen.h).
typedef struct FefwMenuConfig {
    uint64_t ui_heap_got;
    uint64_t ui_alloc;
    uint64_t ui_submenu;
    uint64_t ui_add_item;
    uint64_t ui_refresh;
    uint64_t ui_item_vtable;
    size_t ui_item_vtable_bytes;
    size_t vt_text;
    size_t vt_confirm;
    size_t vt_right;
    size_t vt_left;
} FefwMenuConfig;

// Game-specific Options/Config tabbed-menu offsets/addresses supplied by the platform host (from game profile).
typedef struct FefwConfigTabConfig {
    uint64_t config_menu_vtable;        // +0x00: Options/Config menu vtable (main-relative)
    uint64_t config_set_tab_count;      // +0x08: BasicMenu::SetTabCount (main-relative)
    uint64_t config_set_child_visible;  // +0x10: SetChildVisible(pane, child_name, visible) (main-relative)
    uint64_t config_set_help_mid;       // +0x18: SetHelpMid(layout, pane_path, text) (main-relative)
    uint64_t config_menu_reg;           // +0x20: register holding menu* at config_menu_items
    uint32_t config_tab_max_off;        // +0x28: int32_t max_tab_idx offset on menu
    uint32_t config_cur_tab_off;        // +0x2C: int32_t cur_tab offset on menu
    uint32_t config_layout_off;         // +0x30: menu layout object offset on menu
    uint32_t config_item_cat_off;       // +0x34: const uint8_t* category pointer offset on menu item
    uint32_t config_item_pane_off;      // +0x38: void* row pane pointer offset on menu item
    uint32_t vt_set_pane;               // +0x3C: OnSetPane vtable offset on menu item
    uint32_t vanilla_tab_count;         // +0x40: vanilla tab count (Mods tab index == vanilla_tab_count)
    uint32_t config_title_idx_reg;      // +0x44: register holding tab_idx at config_tab_title_pre
    uint32_t config_title_mid_reg;      // +0x48: register holding title MID ptr at config_tab_title_pre
    uint32_t config_title_out_reg;      // +0x4C: register holding resolved char* at config_tab_title_post
    uint64_t config_hide_pane_va;          // +0x50: main-relative rodata VA of right-side pane name to hide/restore
    uint64_t config_help_pane_va;          // +0x58: main-relative rodata VA of bottom help text pane path
    uint64_t config_header_build_pane;     // +0x60: optional section header post-attach builder (main-relative)
    uint64_t config_set_text_raw;          // +0x68: optional SetTextRaw(pane, child_name, utf8) (main-relative)
    uint64_t config_header_title_pane_va;  // +0x70: optional main-relative rodata VA of header title text pane name
    uint32_t vt_post_attach;               // +0x78: optional post-attach vtable offset on menu item
    uint32_t vt_is_fixed_pos;              // +0x7C: optional fixed-position query vtable offset (overridden to 0 on config tab)
} FefwConfigTabConfig;

#ifdef __cplusplus
}  // extern "C"

static_assert(sizeof(FefwConfigTabConfig) == 0x80, "FefwConfigTabConfig must have zero implicit padding");
static_assert(offsetof(FefwConfigTabConfig, config_hide_pane_va) == 0x50,
              "FefwConfigTabConfig::config_hide_pane_va layout check");
static_assert(offsetof(FefwConfigTabConfig, config_header_build_pane) == 0x60,
              "FefwConfigTabConfig::config_header_build_pane layout check");

namespace fefw_foundation {

// ------------------------------------------------------------------------------------------------
// SettingsStore: in-memory key=value store + INI parser/formatter shared by Switch & PC hosts.
// ------------------------------------------------------------------------------------------------
class SettingsStore {
public:
    static constexpr int kMaxEntries = 256;
    static constexpr int kKeyLen = 64;
    static constexpr int kValueLen = 128;
    static constexpr size_t kMaxIniBytes = kMaxEntries * (kKeyLen + kValueLen + 2);

    struct Entry {
        char key[kKeyLen];
        char value[kValueLen];
    };

    void clear();
    int count() const { return count_; }
    const Entry* entries() const { return entries_; }

    // Copies the value (NUL-terminated, truncated to out_size) and returns its length, or -1 if missing.
    int get(const char* key, char* out, size_t out_size) const;

    // Validates and stores key=value. Returns 0 on success, -1 on invalid key/value or full table.
    int set(const char* key, const char* value);

    // Low-level insert/update without validation (used by INI parsing and merge).
    bool put(const char* key, size_t klen, const char* value, size_t vlen);

    // Parses `key=value` lines (ignoring `#` comments and blank/malformed lines) into this store.
    void parse_ini(const char* data, size_t size);

    // Serializes all entries as `key=value\n` into `out`. Returns bytes written (excluding NUL).
    size_t format_ini(char* out, size_t out_size) const;

    // Copies all entries from `overrides` on top of this store (keys in `overrides` win).
    void merge_from(const SettingsStore& overrides);

private:
    Entry* find(const char* key);
    const Entry* find(const char* key) const;

    Entry entries_[kMaxEntries]{};
    int count_ = 0;
};

// ------------------------------------------------------------------------------------------------
// MenuHost: native ConfigMenuItem vtable cloning, root/group/subgroup registries, and menu_closed
// lifecycle tracking. Platform code only supplies call_game and the 6 vtable slot addresses.
// ------------------------------------------------------------------------------------------------
constexpr size_t kMaxUiItemVtableBytes = 0x248;

struct ConfigHeaderMeta {
    uint8_t category;
    uint8_t pad[7];
    const char* pane_name;
};

struct PluginMenuItem {
    uint8_t native[0xA0];       // engine ConfigMenuItem header
    PluginMenuItem* owner;      // 0xA0: always self
    const FefwMenuEntry* entry; // 0xA8
    uint64_t table[kMaxUiItemVtableBytes / 8];
    FefwMenuStepFn step;        // Left / Right, set by menu_set_step
    uint8_t is_config_header;   // 1 if created by add_config_header
    uint8_t header_pad[7];
    ConfigHeaderMeta header_meta;
    char header_pane_name[24];  // unique pane name, e.g. "FEFW_HDR_000"
};
static_assert(offsetof(PluginMenuItem, owner) == 0xA0, "native ConfigMenuItem prefix");
static_assert(sizeof(PluginMenuItem) <= 0x340, "menu item size sanity check");

struct MenuPlatform {
    uintptr_t main_base = 0;
    uint64_t (*call_game)(uintptr_t addr, const uint64_t* args, int nargs) = nullptr;
    uint64_t slot_text = 0;
    uint64_t slot_confirm = 0;
    uint64_t slot_left = 0;
    uint64_t slot_right = 0;
    uint64_t slot_dtor[2] = {0, 0};
    void (*lock_fn)() = nullptr;    // optional
    void (*unlock_fn)() = nullptr;  // optional
};

class MenuHost {
public:
    static constexpr int kMaxCallbacks = 32;
    static constexpr int kMaxMenuGroups = 8;
    static constexpr int kMaxMenuSubgroups = 16;
    static constexpr int kKeyLen = 64;

    bool init(const FefwMenuConfig& cfg, const MenuPlatform& plat);
    bool init_config_tab(const FefwConfigTabConfig& cfg, uint64_t slot_set_pane, uint64_t slot_header_pane = 0,
                         uint64_t slot_is_fixed_pos = 0);
    void disable();
    bool is_ready() const { return ready_; }
    bool is_config_tab_ready() const { return config_tab_ready_; }
    bool is_config_header_ready() const { return config_header_ready_; }
    bool has_config_is_fixed_pos() const { return config_slot_is_fixed_pos_ != 0 && config_cfg_.vt_is_fixed_pos != 0; }
    const FefwConfigTabConfig& config_tab_cfg() const { return config_cfg_; }

    int register_system_menu_provider(FefwMenuProviderFn fn, void* user);
    int register_menu_group_provider(const char* group_name, FefwMenuProviderFn fn, void* user);
    int register_menu_group_provider_ordered(const char* group_name, int order, FefwMenuProviderFn fn, void* user);
    int register_menu_subgroup_provider(const char* group_name, const char* sub_id, int sub_order,
                                        const char* (*title_fn)(void* user, void* item), void* title_user,
                                        int item_order, const char* item_key, FefwMenuProviderFn fn, void* user);
    int register_config_tab_provider(int order, FefwMenuProviderFn fn, void* user);
    bool has_config_tab_providers() const;
    // Adds "RuntimePatcher <version>" (plus any notice, see version.h) as the last row of the Options "Mods" tab:
    // a section header when the game profile supports headers, otherwise a plain row. Call after init_config_tab.
    int register_runtime_info_row();
    int register_menu_closed_callback(FefwMenuClosedFn fn, void* user);

    void* add_entry(void* menu, const FefwMenuEntry* entry);
    void* add_config_header(void* menu, const FefwMenuEntry* entry);
    void* open_submenu(void* item);
    void refresh(void* item);
    static int set_step(void* item, FefwMenuStepFn fn);

    // Invoked from the game's system_menu mid-hook with the menu container pointer.
    void on_system_menu(void* menu);

    // Invoked from the game's Options/Config menu mid-hooks when the generic "Mods" tab is enabled.
    void on_config_menu_items(void* menu);
    void on_config_tab_title_pre(uint64_t* regs);
    void on_config_tab_title_post(uint64_t* regs);
    void on_config_item_set_pane(void* pane);
    void on_config_select_help(void* menu);

    // Invoked once per frame tick; runs registered menu_closed callbacks once live_rows reaches 0.
    void flush_menu_closed();

    // Vtable dispatch helpers called by the platform's native functions or make_function thunks.
    static const char* handle_text(PluginMenuItem* item);
    static int handle_confirm(PluginMenuItem* item);
    static int handle_step(PluginMenuItem* item, int dir);
    void handle_dtor(PluginMenuItem* item, int which);
    void handle_config_set_pane(PluginMenuItem* item);
    void handle_config_header_pane(PluginMenuItem* item);

    int live_rows() const;
    bool has_menu_closed_callbacks() const;

private:
    struct MenuProvider {
        FefwMenuProviderFn fn;
        void* user;
    };
    struct GroupProvider {
        FefwMenuProviderFn fn;
        void* user;
        int order;
        char item_key[kKeyLen];
    };
    struct MenuSubgroup {
        MenuHost* host;
        char id[kKeyLen];
        int group_idx;
        int parent_sub_idx;
        int order;
        bool has_order;
        const char* (*title_fn)(void* user, void* item);
        void* title_user;
        GroupProvider providers[kMaxCallbacks];
        volatile int count;
        FefwMenuEntry entry;
    };
    struct MenuGroup {
        MenuHost* host;
        char name[kKeyLen];
        GroupProvider providers[kMaxCallbacks];
        volatile int count;
        FefwMenuEntry entry;
    };
    struct MenuClosedCallback {
        FefwMenuClosedFn fn;
        void* user;
    };
    struct ConfigTabProvider {
        FefwMenuProviderFn fn;
        void* user;
        int order;
    };

    void lock() const;
    void unlock() const;
    void* add_config_header_internal(void* menu, const FefwMenuEntry* entry, bool is_fallback);
    void update_config_header_text(PluginMenuItem* item);

    static const char* subgroup_menu_text(void* user, void* item);
    static int subgroup_menu_confirm(void* user, void* item);
    static void provide_subgroup_entry(void* user, void* menu);
    static const char* group_menu_text(void* user, void* item);
    static int group_menu_confirm(void* user, void* item);

    FefwMenuConfig cfg_{};
    FefwConfigTabConfig config_cfg_{};
    MenuPlatform plat_{};
    bool ready_ = false;
    bool config_tab_ready_ = false;
    bool config_header_ready_ = false;
    bool runtime_row_registered_ = false;

    MenuProvider menu_providers_[kMaxCallbacks]{};
    volatile int menu_provider_count_ = 0;

    MenuGroup menu_groups_[kMaxMenuGroups]{};
    volatile int menu_group_count_ = 0;

    MenuSubgroup menu_subgroups_[kMaxMenuSubgroups]{};
    volatile int menu_subgroup_count_ = 0;

    MenuClosedCallback menu_closed_[kMaxCallbacks]{};
    volatile int menu_closed_count_ = 0;

    ConfigTabProvider config_tab_providers_[kMaxCallbacks]{};
    volatile int config_tab_provider_count_ = 0;

    volatile int live_rows_ = 0;
    volatile int menu_closed_pending_ = 0;
    uint64_t orig_dtor_[2] = {0, 0};
    uint64_t config_slot_set_pane_ = 0;
    uint64_t config_slot_header_pane_ = 0;
    uint64_t config_slot_is_fixed_pos_ = 0;
    uint64_t orig_set_pane_ = 0;
    uint32_t config_header_seq_ = 0;
    uint8_t config_tab_category_ = 0;
    bool config_provider_emitted_ = false;
    bool config_other_header_emitted_ = false;
    void* active_config_menu_ = nullptr;
    const char* pending_config_tab_title_ = nullptr;
};

// ------------------------------------------------------------------------------------------------
// ServiceRegistry: inter-plugin named pointer registry shared by Switch & PC hosts.
// ------------------------------------------------------------------------------------------------
class ServiceRegistry {
public:
    static constexpr int kMaxServices = 32;
    static constexpr int kNameLen = 64;

    void set_lock(void (*lock_fn)(), void (*unlock_fn)()) {
        lock_fn_ = lock_fn;
        unlock_fn_ = unlock_fn;
    }

    int register_service(const char* name, void* ptr);
    void* get_service(const char* name) const;
    int count() const;

private:
    struct Entry {
        char name[kNameLen];
        void* ptr;
    };

    Entry entries_[kMaxServices]{};
    volatile int count_ = 0;
    void (*lock_fn_)() = nullptr;
    void (*unlock_fn_)() = nullptr;
};

// ------------------------------------------------------------------------------------------------
// VFS path validation & BlobStore / ReadyRegistry (platform-independent, unit-tested).
// ------------------------------------------------------------------------------------------------
// Returns true iff `path` starts with '/', has length 1..511, and contains no "..", ':', '\\', or control chars.
bool validate_vfs_path(const char* path);

// Returns true iff `name` has length 1..47, uses only [a-z0-9_.-], is not ".", and contains no "..".
bool validate_blob_name(const char* name);

// Pre-registered bounded persistent binary blob store (trivial destructor: safe as static global in NX NROs).
class BlobStore {
public:
    static constexpr int kMaxBlobs = 4;
    static constexpr size_t kNameBufSize = 48;  // max 47 chars + NUL
    static constexpr size_t kMaxBlobBytes = 65536;

    struct Slot {
        char name[kNameBufSize];
        uint8_t* data;
        size_t max_bytes;
        size_t size;
        bool loaded;
        bool dirty;
        int failures;
    };

    // Frees all heap buffers and resets count to 0 (call in tests; global instances stay alive until process exit).
    void reset();

    int count() const { return count_; }
    Slot* slot(int idx) { return (idx >= 0 && idx < count_) ? &slots_[idx] : nullptr; }
    const Slot* slot(int idx) const { return (idx >= 0 && idx < count_) ? &slots_[idx] : nullptr; }
    int find_index(const char* name) const;
    Slot* find(const char* name);
    const Slot* find(const char* name) const;

    // Allocates/registers a blob slot. Returns 1 on success (including already-registered slot with
    // existing max_bytes >= requested max_bytes), 0 on invalid args, full table, or allocation failure.
    int register_blob(const char* name, size_t max_bytes);

    // Marks slot `idx` loaded from backing storage. If the slot is already dirty (written in memory before storage
    // became ready), preserves the in-memory bytes and only marks `loaded = true`. Otherwise copies up to `max_bytes`
    // from `src` (or sets size = 0 when `src == nullptr || src_size == 0`).
    void mark_loaded(int idx, const void* src, size_t src_size);

    // Reads a registered blob:
    //   0 on success (if `buf == nullptr`, writes current size to `*out_size` if non-null; if `buf != nullptr &&
    //     cap >= size`, copies bytes and writes size to `*out_size`),
    //   FEFW_SETTINGS_NOT_READY (-2) if registered but not loaded yet,
    //   -1 on invalid/unregistered name or `buf != nullptr && cap < size` (still writes required size to `*out_size`).
    int read_blob(const char* name, void* buf, size_t cap, size_t* out_size) const;

    // Updates the in-memory image for a registered blob (`size <= max_bytes`), setting `dirty = true` and
    // resetting `failures = 0`. Returns 0 on success, -1 on invalid/unregistered name, null data with size > 0,
    // or size > max_bytes.
    int write_blob(const char* name, const void* data, size_t size);

private:
    Slot slots_[kMaxBlobs]{};
    int count_ = 0;
};

// One-shot "all plugins loaded" callback registry executed at the start of the first game frame tick.
class ReadyRegistry {
public:
    static constexpr int kMaxReadyCallbacks = 32;

    void set_lock(void (*lock_fn)(), void (*unlock_fn)()) {
        lock_fn_ = lock_fn;
        unlock_fn_ = unlock_fn;
    }

    int register_callback(int order, FefwReadyFn fn, void* user);
    bool fire_once();
    bool has_fired() const;
    int count() const;

private:
    struct Entry {
        int order;
        FefwReadyFn fn;
        void* user;
    };

    Entry entries_[kMaxReadyCallbacks]{};
    volatile int count_ = 0;
    volatile int fired_ = 0;
    void (*lock_fn_)() = nullptr;
    void (*unlock_fn_)() = nullptr;
};

// Ordered per-site mid-hook callback list (trivial destructor: safe as static global in NX NROs).
// Callbacks are stored in stable ascending `(order, seq)` order using a double buffer so lock-free
// dispatch readers never observe partially shifted entries during registration.
class OrderedMidHookList {
public:
    static constexpr int kMaxCallbacks = 32;

    struct Entry {
        FefwMidHookFn fn;
        void* user;
        int32_t order;
        uint32_t seq;
    };

    void clear();

    // Inserts `{fn, user, order}` in stable ascending `(order, seq)` order.
    // Callers must serialize concurrent calls to `insert` (e.g. under a registration lock).
    // Returns 1 on success, 0 if `fn == nullptr` or full.
    int insert(int32_t order, FefwMidHookFn fn, void* user);

    int count() const;
    const Entry* entries() const;
    void dispatch(uint64_t* ctx) const;

private:
    Entry bufs_[2][kMaxCallbacks]{};
    int counts_[2]{};
    volatile int active_ = 0;
    uint32_t next_seq_ = 0;
};

}  // namespace fefw_foundation
#endif
