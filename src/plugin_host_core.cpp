// SPDX-License-Identifier: MIT
// FEFW RuntimePatcher — platform-independent plugin host core (System menu service + settings store).
#include "fefw_foundation/plugin_host_core.h"
#include "fefw_foundation/version.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>
#endif

namespace fefw_foundation {

namespace {

#if defined(_MSC_VER) && !defined(__clang__)
inline int atomic_load_acq(const volatile int* p) {
    int v = *p;
    _ReadWriteBarrier();
    return v;
}
inline void atomic_store_rel(volatile int* p, int v) {
    _ReadWriteBarrier();
    *p = v;
}
inline int atomic_add_fetch(volatile int* p, int d) {
    return static_cast<int>(_InterlockedExchangeAdd(reinterpret_cast<volatile long*>(p), d) + d);
}
inline int atomic_sub_fetch(volatile int* p, int d) {
    return static_cast<int>(_InterlockedExchangeAdd(reinterpret_cast<volatile long*>(p), -d) - d);
}
inline int atomic_exchange_acq_rel(volatile int* p, int v) {
    return static_cast<int>(_InterlockedExchange(reinterpret_cast<volatile long*>(p), v));
}
#else
inline int atomic_load_acq(const volatile int* p) { return __atomic_load_n(p, __ATOMIC_ACQUIRE); }
inline void atomic_store_rel(volatile int* p, int v) { __atomic_store_n(p, v, __ATOMIC_RELEASE); }
inline int atomic_add_fetch(volatile int* p, int d) { return __atomic_add_fetch(p, d, __ATOMIC_ACQ_REL); }
inline int atomic_sub_fetch(volatile int* p, int d) { return __atomic_sub_fetch(p, d, __ATOMIC_ACQ_REL); }
inline int atomic_exchange_acq_rel(volatile int* p, int v) { return __atomic_exchange_n(p, v, __ATOMIC_ACQ_REL); }
#endif

template <typename T>
void insertion_sort_by_order(T* items, int n) {
    for (int i = 1; i < n; ++i) {
        T key = items[i];
        int j = i - 1;
        while (j >= 0 && items[j].order > key.order) {
            items[j + 1] = items[j];
            --j;
        }
        items[j + 1] = key;
    }
}

bool has_invalid_ini_char(const char* s, bool disallow_eq) {
    for (const char* p = s; *p; ++p) {
        if (*p == '\r' || *p == '\n' || (disallow_eq && *p == '=')) return true;
    }
    return false;
}

}  // namespace

// ------------------------------------------------------------------------------------------------
// SettingsStore
// ------------------------------------------------------------------------------------------------
void SettingsStore::clear() { count_ = 0; }

SettingsStore::Entry* SettingsStore::find(const char* key) {
    for (int i = 0; i < count_; ++i) {
        if (std::strcmp(entries_[i].key, key) == 0) return &entries_[i];
    }
    return nullptr;
}

const SettingsStore::Entry* SettingsStore::find(const char* key) const {
    for (int i = 0; i < count_; ++i) {
        if (std::strcmp(entries_[i].key, key) == 0) return &entries_[i];
    }
    return nullptr;
}

bool SettingsStore::put(const char* key, size_t klen, const char* value, size_t vlen) {
    if (!key || !value || klen == 0 || klen >= kKeyLen) return false;
    if (vlen >= kValueLen) vlen = kValueLen - 1;
    char k[kKeyLen];
    std::memcpy(k, key, klen);
    k[klen] = 0;
    Entry* e = find(k);
    if (!e) {
        if (count_ >= kMaxEntries) return false;
        e = &entries_[count_++];
        std::memcpy(e->key, k, klen + 1);
    }
    std::memcpy(e->value, value, vlen);
    e->value[vlen] = 0;
    return true;
}

int SettingsStore::get(const char* key, char* out, size_t out_size) const {
    if (!key || !out || !out_size) return -1;
    const Entry* e = find(key);
    if (!e) return -1;
    size_t len = std::strlen(e->value);
    if (len >= out_size) len = out_size - 1;
    std::memcpy(out, e->value, len);
    out[len] = 0;
    return static_cast<int>(len);
}

int SettingsStore::set(const char* key, const char* value) {
    if (!key || !value || !key[0] || std::strlen(key) >= kKeyLen || has_invalid_ini_char(key, true) ||
        has_invalid_ini_char(value, false)) {
        return -1;
    }
    return put(key, std::strlen(key), value, std::strlen(value)) ? 0 : -1;
}

void SettingsStore::parse_ini(const char* data, size_t size) {
    if (!data || !size) return;
    for (size_t i = 0; i < size;) {
        size_t end = i;
        while (end < size && data[end] != '\n') ++end;
        size_t len = end;
        if (len > i && data[len - 1] == '\r') --len;
        const char* eq = static_cast<const char*>(std::memchr(data + i, '=', len - i));
        if (eq && data[i] != '#') {
            put(data + i, static_cast<size_t>(eq - (data + i)), eq + 1,
                static_cast<size_t>((data + len) - (eq + 1)));
        }
        i = end + 1;
    }
}

size_t SettingsStore::format_ini(char* out, size_t out_size) const {
    if (!out || !out_size) return 0;
    size_t n = 0;
    for (int i = 0; i < count_ && n < out_size; ++i) {
        int written = std::snprintf(out + n, out_size - n, "%s=%s\n", entries_[i].key, entries_[i].value);
        if (written < 0) break;
        size_t w = static_cast<size_t>(written);
        if (w >= out_size - n) {
            n = out_size - 1;
            break;
        }
        n += w;
    }
    out[n] = 0;
    return n;
}

void SettingsStore::merge_from(const SettingsStore& overrides) {
    for (int i = 0; i < overrides.count_; ++i) {
        put(overrides.entries_[i].key, std::strlen(overrides.entries_[i].key), overrides.entries_[i].value,
            std::strlen(overrides.entries_[i].value));
    }
}

// ------------------------------------------------------------------------------------------------
// MenuHost
// ------------------------------------------------------------------------------------------------
void MenuHost::lock() const {
    if (plat_.lock_fn) plat_.lock_fn();
}

void MenuHost::unlock() const {
    if (plat_.unlock_fn) plat_.unlock_fn();
}

bool MenuHost::init(const FefwMenuConfig& cfg, const MenuPlatform& plat) {
    if (!plat.main_base || !plat.call_game || !plat.slot_text || !plat.slot_confirm || !plat.slot_left ||
        !plat.slot_right || !plat.slot_dtor[0] || !plat.slot_dtor[1]) {
        ready_ = false;
        return false;
    }
    if (cfg.ui_item_vtable_bytes < 24 || cfg.ui_item_vtable_bytes > kMaxUiItemVtableBytes ||
        (cfg.ui_item_vtable_bytes % 8) != 0) {
        ready_ = false;
        return false;
    }
    const size_t max_slot = (cfg.ui_item_vtable_bytes / 8) - 2;
    if ((cfg.vt_text / 8) >= max_slot || (cfg.vt_confirm / 8) >= max_slot || (cfg.vt_right / 8) >= max_slot ||
        (cfg.vt_left / 8) >= max_slot) {
        ready_ = false;
        return false;
    }
    cfg_ = cfg;
    plat_ = plat;
    ready_ = true;
    return true;
}

bool MenuHost::init_config_tab(const FefwConfigTabConfig& cfg, uint64_t slot_set_pane, uint64_t slot_header_pane,
                               uint64_t slot_is_fixed_pos) {
    // Validate all inputs before mutating state so a failed re-init never tears down an active config tab.
    if (!ready_ || !slot_set_pane || !cfg.config_menu_vtable || !cfg.config_set_tab_count) {
        return false;
    }
    if (cfg.vanilla_tab_count == 0 || cfg.vanilla_tab_count >= 16) {
        return false;
    }
    const size_t max_slot = (cfg_.ui_item_vtable_bytes / 8) - 2;
    if ((cfg.vt_set_pane % 8) != 0 || (cfg.vt_set_pane / 8) >= max_slot) {
        return false;
    }
    if (cfg.config_item_cat_off > sizeof(PluginMenuItem::native) - 8 ||
        cfg.config_item_pane_off > sizeof(PluginMenuItem::native) - 16) {
        return false;
    }
    if (cfg.config_menu_reg > 30 || cfg.config_title_idx_reg > 30 || cfg.config_title_mid_reg > 30 ||
        cfg.config_title_out_reg > 30) {
        return false;
    }
    if (cfg.vt_post_attach != 0 && ((cfg.vt_post_attach % 8) != 0 || (cfg.vt_post_attach / 8) >= max_slot)) {
        return false;
    }
    if (cfg.vt_is_fixed_pos != 0 && ((cfg.vt_is_fixed_pos % 8) != 0 || (cfg.vt_is_fixed_pos / 8) >= max_slot)) {
        return false;
    }
    const bool header_ok = (slot_header_pane != 0 && cfg.config_header_build_pane != 0 &&
                            cfg.config_set_text_raw != 0 && cfg.config_header_title_pane_va != 0 &&
                            cfg.vt_post_attach != 0);
    const uint64_t fixed_pos_slot = (slot_is_fixed_pos != 0 && cfg.vt_is_fixed_pos != 0) ? slot_is_fixed_pos : 0;

    lock();
    const bool was_ready = config_tab_ready_;
    const FefwConfigTabConfig prev_cfg = config_cfg_;
    const uint64_t prev_header_slot = config_slot_header_pane_;
    const uint64_t prev_fixed_slot = config_slot_is_fixed_pos_;
    const bool prev_header_ready = config_header_ready_;

    config_cfg_ = cfg;
    config_slot_set_pane_ = slot_set_pane;
    config_tab_category_ = static_cast<uint8_t>(cfg.vanilla_tab_count);
    if (header_ok) {
        config_slot_header_pane_ = slot_header_pane;
        config_header_ready_ = true;
    } else if (was_ready && prev_header_ready) {
        // Keep already-enabled header capability on monotonic re-init.
        config_cfg_.config_header_build_pane = prev_cfg.config_header_build_pane;
        config_cfg_.config_set_text_raw = prev_cfg.config_set_text_raw;
        config_cfg_.config_header_title_pane_va = prev_cfg.config_header_title_pane_va;
        config_cfg_.vt_post_attach = prev_cfg.vt_post_attach;
        config_slot_header_pane_ = prev_header_slot;
        config_header_ready_ = true;
    } else {
        config_slot_header_pane_ = 0;
        config_header_ready_ = false;
    }
    if (fixed_pos_slot) {
        config_slot_is_fixed_pos_ = fixed_pos_slot;
    } else if (was_ready && prev_fixed_slot && prev_cfg.vt_is_fixed_pos) {
        config_cfg_.vt_is_fixed_pos = prev_cfg.vt_is_fixed_pos;
        config_slot_is_fixed_pos_ = prev_fixed_slot;
    } else {
        config_slot_is_fixed_pos_ = 0;
    }
    if (!was_ready) {
        orig_set_pane_ = 0;
        config_header_seq_ = 0;
        config_provider_emitted_ = false;
        config_other_header_emitted_ = false;
        active_config_menu_ = nullptr;
        pending_config_tab_title_ = nullptr;
    }
    config_tab_ready_ = true;
    unlock();
    return true;
}

void MenuHost::disable() {
    ready_ = false;
    config_tab_ready_ = false;
    config_header_ready_ = false;
    config_slot_is_fixed_pos_ = 0;
}

const char* MenuHost::subgroup_menu_text(void* user, void* item) {
    auto* sg = static_cast<MenuSubgroup*>(user);
    if (sg->title_fn) {
        const char* s = sg->title_fn(sg->title_user, item);
        if (s && s[0]) return s;
    }
    return sg->id;
}

int MenuHost::subgroup_menu_confirm(void* user, void* item) {
    auto* sg = static_cast<MenuSubgroup*>(user);
    MenuHost* self = sg->host;
    int si = static_cast<int>(sg - self->menu_subgroups_);
    void* sub = self->open_submenu(item);
    if (!sub) return FEFW_MENU_IGNORED;
    int n = atomic_load_acq(&sg->count);
    if (n > kMaxCallbacks) n = kMaxCallbacks;
    GroupProvider sorted[kMaxCallbacks + kMaxMenuSubgroups];
    int total = 0;
    for (int i = 0; i < n; ++i) sorted[total++] = sg->providers[i];
    int sn = atomic_load_acq(&self->menu_subgroup_count_);
    if (sn > kMaxMenuSubgroups) sn = kMaxMenuSubgroups;
    for (int i = 0; i < sn; ++i) {
        if (self->menu_subgroups_[i].group_idx == sg->group_idx &&
            self->menu_subgroups_[i].parent_sub_idx == si) {
            GroupProvider p{};
            p.fn = &provide_subgroup_entry;
            p.user = &self->menu_subgroups_[i];
            p.order = self->menu_subgroups_[i].order;
            sorted[total++] = p;
        }
    }
    insertion_sort_by_order(sorted, total);
    for (int i = 0; i < total; ++i) sorted[i].fn(sorted[i].user, sub);
    return FEFW_MENU_OPENED;
}

void MenuHost::provide_subgroup_entry(void* user, void* menu) {
    auto* sg = static_cast<MenuSubgroup*>(user);
    sg->host->add_entry(menu, &sg->entry);
}

const char* MenuHost::group_menu_text(void* user, void*) { return static_cast<MenuGroup*>(user)->name; }

int MenuHost::group_menu_confirm(void* user, void* item) {
    auto* g = static_cast<MenuGroup*>(user);
    MenuHost* self = g->host;
    int gi = static_cast<int>(g - self->menu_groups_);
    void* sub = self->open_submenu(item);
    if (!sub) return FEFW_MENU_IGNORED;
    int n = atomic_load_acq(&g->count);
    if (n > kMaxCallbacks) n = kMaxCallbacks;
    GroupProvider sorted[kMaxCallbacks + kMaxMenuSubgroups];
    int total = 0;
    for (int i = 0; i < n; ++i) sorted[total++] = g->providers[i];
    int sn = atomic_load_acq(&self->menu_subgroup_count_);
    if (sn > kMaxMenuSubgroups) sn = kMaxMenuSubgroups;
    for (int i = 0; i < sn; ++i) {
        if (self->menu_subgroups_[i].group_idx == gi && self->menu_subgroups_[i].parent_sub_idx == -1) {
            GroupProvider p{};
            p.fn = &provide_subgroup_entry;
            p.user = &self->menu_subgroups_[i];
            p.order = self->menu_subgroups_[i].order;
            sorted[total++] = p;
        }
    }
    insertion_sort_by_order(sorted, total);
    for (int i = 0; i < total; ++i) sorted[i].fn(sorted[i].user, sub);
    return FEFW_MENU_OPENED;
}

int MenuHost::register_system_menu_provider(FefwMenuProviderFn fn, void* user) {
    if (!fn) return 0;
    lock();
    int n = menu_provider_count_;
    int ok = n < kMaxCallbacks;
    if (ok) {
        menu_providers_[n] = {fn, user};
        atomic_store_rel(&menu_provider_count_, n + 1);
    }
    unlock();
    return ok;
}

int MenuHost::register_menu_group_provider_ordered(const char* group_name, int order, FefwMenuProviderFn fn,
                                                   void* user) {
    if (!group_name || !group_name[0] || std::strlen(group_name) >= kKeyLen || !fn) return 0;
    lock();
    int gi = -1;
    int gn = menu_group_count_;
    for (int i = 0; i < gn; ++i) {
        if (std::strcmp(menu_groups_[i].name, group_name) == 0) {
            gi = i;
            break;
        }
    }
    int ok = 0;
    if (gi < 0) {
        if (gn < kMaxMenuGroups) {
            gi = gn;
            MenuGroup& g = menu_groups_[gi];
            g.host = this;
            std::snprintf(g.name, sizeof(g.name), "%s", group_name);
            g.providers[0] = {fn, user, order, ""};
            g.entry = {&group_menu_text, &group_menu_confirm, &g};
            atomic_store_rel(&g.count, 1);
            atomic_store_rel(&menu_group_count_, gn + 1);
            ok = 1;
        }
    } else {
        MenuGroup& g = menu_groups_[gi];
        int c = g.count;
        if (c < kMaxCallbacks) {
            g.providers[c] = {fn, user, order, ""};
            atomic_store_rel(&g.count, c + 1);
            ok = 1;
        }
    }
    unlock();
    return ok;
}

int MenuHost::register_menu_group_provider(const char* group_name, FefwMenuProviderFn fn, void* user) {
    return register_menu_group_provider_ordered(group_name, 0, fn, user);
}

int MenuHost::register_menu_subgroup_provider(const char* group_name, const char* sub_id, int sub_order,
                                              const char* (*title_fn)(void* user, void* item), void* title_user,
                                              int item_order, const char* item_key, FefwMenuProviderFn fn, void* user) {
    if (!group_name || !group_name[0] || std::strlen(group_name) >= kKeyLen || !sub_id || !sub_id[0] ||
        std::strlen(sub_id) >= kKeyLen) {
        return 0;
    }
    if (item_key && std::strlen(item_key) >= kKeyLen) return 0;
    // Validate `/`-separated segments (no empty segments).
    {
        const char* p = sub_id;
        while (true) {
            const char* slash = std::strchr(p, '/');
            size_t len = slash ? static_cast<size_t>(slash - p) : std::strlen(p);
            if (len == 0 || len >= kKeyLen) return 0;
            if (!slash) break;
            p = slash + 1;
        }
    }
    lock();
    int gi = -1;
    int gn = menu_group_count_;
    for (int i = 0; i < gn; ++i) {
        if (std::strcmp(menu_groups_[i].name, group_name) == 0) {
            gi = i;
            break;
        }
    }
    if (gi < 0) {
        if (gn >= kMaxMenuGroups) {
            unlock();
            return 0;
        }
        gi = gn;
        MenuGroup& g = menu_groups_[gi];
        g.host = this;
        std::snprintf(g.name, sizeof(g.name), "%s", group_name);
        g.entry = {&group_menu_text, &group_menu_confirm, &g};
        atomic_store_rel(&g.count, 0);
        atomic_store_rel(&menu_group_count_, gn + 1);
    }

    int parent_si = -1;
    int si = -1;
    const char* p = sub_id;
    while (true) {
        const char* slash = std::strchr(p, '/');
        size_t len = slash ? static_cast<size_t>(slash - p) : std::strlen(p);
        char seg[kKeyLen];
        std::memcpy(seg, p, len);
        seg[len] = '\0';

        int found = -1;
        int sn = menu_subgroup_count_;
        for (int i = 0; i < sn; ++i) {
            if (menu_subgroups_[i].group_idx == gi && menu_subgroups_[i].parent_sub_idx == parent_si &&
                std::strcmp(menu_subgroups_[i].id, seg) == 0) {
                found = i;
                break;
            }
        }
        if (found < 0) {
            if (sn >= kMaxMenuSubgroups) {
                unlock();
                return 0;
            }
            found = sn;
            MenuSubgroup& sg = menu_subgroups_[found];
            sg.host = this;
            std::snprintf(sg.id, sizeof(sg.id), "%s", seg);
            sg.group_idx = gi;
            sg.parent_sub_idx = parent_si;
            sg.order = 0x7FFFFFFF;
            sg.has_order = false;
            sg.title_fn = nullptr;
            sg.title_user = nullptr;
            sg.entry = {&subgroup_menu_text, &subgroup_menu_confirm, &sg};
            atomic_store_rel(&sg.count, 0);
            atomic_store_rel(&menu_subgroup_count_, sn + 1);
        }
        if (!slash) {
            si = found;
            break;
        }
        parent_si = found;
        p = slash + 1;
    }

    MenuSubgroup& sg = menu_subgroups_[si];
    if (!sg.has_order || sub_order < sg.order) {
        sg.order = sub_order;
        sg.has_order = true;
    }
    if (!sg.title_fn && title_fn) {
        sg.title_fn = title_fn;
        sg.title_user = title_user;
    }

    int ok = 1;
    if (fn) {
        int c = sg.count;
        if (item_key && item_key[0]) {
            for (int i = 0; i < c; ++i) {
                if (std::strcmp(sg.providers[i].item_key, item_key) == 0) {
                    unlock();
                    return 1;
                }
            }
        }
        if (c < kMaxCallbacks) {
            GroupProvider& pr = sg.providers[c];
            pr = {fn, user, item_order, ""};
            if (item_key && item_key[0]) std::snprintf(pr.item_key, sizeof(pr.item_key), "%s", item_key);
            atomic_store_rel(&sg.count, c + 1);
            ok = 1;
        } else {
            ok = 0;
        }
    }
    unlock();
    return ok;
}

int MenuHost::register_config_tab_provider(int order, FefwMenuProviderFn fn, void* user) {
    if (!fn || !config_tab_ready_) return 0;
    lock();
    int n = config_tab_provider_count_;
    int ok = n < kMaxCallbacks;
    if (ok) {
        config_tab_providers_[n] = {fn, user, order};
        atomic_store_rel(&config_tab_provider_count_, n + 1);
    }
    unlock();
    return ok;
}

bool MenuHost::has_config_tab_providers() const { return atomic_load_acq(&config_tab_provider_count_) > 0; }

int MenuHost::register_runtime_info_row() {
    static const FefwMenuEntry kInfoEntry = {[](void*, void*) -> const char* { return runtime_info_text(); },
                                             nullptr, nullptr};
    auto provider = [](void* user, void* menu) {
        auto* host = static_cast<MenuHost*>(user);
        if (!host->config_header_ready_ || !host->add_config_header(menu, &kInfoEntry)) host->add_entry(menu, &kInfoEntry);
    };
    if (runtime_row_registered_) return 1;  // hosts may re-run init_config_tab
    const int ok = register_config_tab_provider(0x7FFFFFFF, provider, this);  // last: after every plugin's rows
    if (ok) runtime_row_registered_ = true;
    return ok;
}

int MenuHost::register_menu_closed_callback(FefwMenuClosedFn fn, void* user) {
    if (!fn) return 0;
    lock();
    int n = menu_closed_count_;
    int ok = n < kMaxCallbacks;
    if (ok) {
        menu_closed_[n] = {fn, user};
        atomic_store_rel(&menu_closed_count_, n + 1);
    }
    unlock();
    return ok;
}

void* MenuHost::add_entry(void* menu, const FefwMenuEntry* entry) {
    if (!menu || !entry || !ready_) return nullptr;
    const bool in_config_tab = (config_tab_ready_ && menu == active_config_menu_);
    if (in_config_tab && !config_provider_emitted_) {
        config_provider_emitted_ = true;
        // If an earlier provider emitted section headers, separate subsequent ungrouped providers under an "Other"
        // header once so their rows are not visually attributed to the previous provider's last section.
        if (config_header_ready_ && config_header_seq_ > 0 && !config_other_header_emitted_) {
            config_other_header_emitted_ = true;
            static const FefwMenuEntry kOtherHeaderEntry = {
                [](void*, void*) -> const char* { return "Other"; }, nullptr, nullptr};
            add_config_header_internal(menu, &kOtherHeaderEntry, true);
        }
    }
    void* heap = **reinterpret_cast<void***>(plat_.main_base + cfg_.ui_heap_got);
    const uint64_t alloc_args[4] = {reinterpret_cast<uint64_t>(heap), sizeof(PluginMenuItem), 16, 0};
    auto* item =
        reinterpret_cast<PluginMenuItem*>(plat_.call_game(plat_.main_base + cfg_.ui_alloc, alloc_args, 4));
    if (!item) return nullptr;
    std::memset(item->native, 0, sizeof(item->native));
    std::memcpy(item->table, reinterpret_cast<const void*>(plat_.main_base + cfg_.ui_item_vtable),
                cfg_.ui_item_vtable_bytes);
    uint64_t* vt = item->table + 2;  // skip offset-to-top + typeinfo
    vt[cfg_.vt_text / 8] = plat_.slot_text;
    vt[cfg_.vt_confirm / 8] = plat_.slot_confirm;
    vt[cfg_.vt_right / 8] = plat_.slot_right;
    vt[cfg_.vt_left / 8] = plat_.slot_left;
    orig_dtor_[0] = vt[0];
    orig_dtor_[1] = vt[1];
    vt[0] = plat_.slot_dtor[0];
    vt[1] = plat_.slot_dtor[1];
    if (in_config_tab) {
        orig_set_pane_ = vt[config_cfg_.vt_set_pane / 8];
        vt[config_cfg_.vt_set_pane / 8] = config_slot_set_pane_;
        if (config_slot_is_fixed_pos_ && config_cfg_.vt_is_fixed_pos) {
            vt[config_cfg_.vt_is_fixed_pos / 8] = config_slot_is_fixed_pos_;
        }
        *reinterpret_cast<const uint8_t**>(item->native + config_cfg_.config_item_cat_off) = &config_tab_category_;
    }
    atomic_add_fetch(&live_rows_, 1);
    atomic_store_rel(&menu_closed_pending_, 0);
    *reinterpret_cast<uint64_t**>(item->native) = vt;
    *reinterpret_cast<uint32_t*>(item->native + 0x50) = 0x00010101;  // visible / enabled flags
    item->owner = item;
    item->entry = entry;
    item->step = nullptr;
    item->is_config_header = 0;
    std::memset(item->header_pad, 0, sizeof(item->header_pad));
    item->header_meta = {};
    item->header_pane_name[0] = '\0';
    const uint64_t add_args[2] = {reinterpret_cast<uint64_t>(menu), reinterpret_cast<uint64_t>(item)};
    plat_.call_game(plat_.main_base + cfg_.ui_add_item, add_args, 2);
    return item;
}

void* MenuHost::add_config_header(void* menu, const FefwMenuEntry* entry) {
    return add_config_header_internal(menu, entry, false);
}

void* MenuHost::add_config_header_internal(void* menu, const FefwMenuEntry* entry, bool is_fallback) {
    if (!menu || !entry || !ready_ || !config_tab_ready_ || !config_header_ready_ || menu != active_config_menu_) {
        return nullptr;
    }
    void* heap = **reinterpret_cast<void***>(plat_.main_base + cfg_.ui_heap_got);
    const uint64_t alloc_args[4] = {reinterpret_cast<uint64_t>(heap), sizeof(PluginMenuItem), 16, 0};
    auto* item =
        reinterpret_cast<PluginMenuItem*>(plat_.call_game(plat_.main_base + cfg_.ui_alloc, alloc_args, 4));
    if (!item) return nullptr;
    std::memset(item->native, 0, sizeof(item->native));
    std::memcpy(item->table, reinterpret_cast<const void*>(plat_.main_base + cfg_.ui_item_vtable),
                cfg_.ui_item_vtable_bytes);
    uint64_t* vt = item->table + 2;  // skip offset-to-top + typeinfo
    vt[cfg_.vt_text / 8] = plat_.slot_text;
    vt[cfg_.vt_confirm / 8] = plat_.slot_confirm;
    vt[cfg_.vt_right / 8] = plat_.slot_right;
    vt[cfg_.vt_left / 8] = plat_.slot_left;
    orig_dtor_[0] = vt[0];
    orig_dtor_[1] = vt[1];
    vt[0] = plat_.slot_dtor[0];
    vt[1] = plat_.slot_dtor[1];
    vt[config_cfg_.vt_post_attach / 8] = config_slot_header_pane_;
    if (config_slot_is_fixed_pos_ && config_cfg_.vt_is_fixed_pos) {
        vt[config_cfg_.vt_is_fixed_pos / 8] = config_slot_is_fixed_pos_;
    }

    item->is_config_header = 1;
    std::memset(item->header_pad, 0, sizeof(item->header_pad));
    std::snprintf(item->header_pane_name, sizeof(item->header_pane_name), "FEFW_HDR_%03u", config_header_seq_++);
    item->header_meta = {};
    item->header_meta.category = config_tab_category_;
    item->header_meta.pane_name = item->header_pane_name;
    *reinterpret_cast<const ConfigHeaderMeta**>(item->native + config_cfg_.config_item_cat_off) = &item->header_meta;

    config_provider_emitted_ = true;
    if (!is_fallback) config_other_header_emitted_ = false;

    atomic_add_fetch(&live_rows_, 1);
    atomic_store_rel(&menu_closed_pending_, 0);
    *reinterpret_cast<uint64_t**>(item->native) = vt;
    // [0x50] = 0 (non-selectable, cursor skips header), [0x51] = 1 (visible), [0x52] = 0 (disabled)
    *reinterpret_cast<uint32_t*>(item->native + 0x50) = 0x00000100;
    item->owner = item;
    item->entry = entry;
    item->step = nullptr;
    const uint64_t add_args[2] = {reinterpret_cast<uint64_t>(menu), reinterpret_cast<uint64_t>(item)};
    plat_.call_game(plat_.main_base + cfg_.ui_add_item, add_args, 2);
    return item;
}

void* MenuHost::open_submenu(void* item) {
    if (!item || !ready_) return nullptr;
    void* parent = *reinterpret_cast<void**>(static_cast<uint8_t*>(item) + 8);
    if (parent) {
        void* bound = *reinterpret_cast<void**>(static_cast<uint8_t*>(parent) + 0x98);
        if (bound) parent = bound;
    }
    if (!parent) return nullptr;
    uint64_t info[3] = {reinterpret_cast<uint64_t>(item), 1, 0};
    const uint64_t args[2] = {reinterpret_cast<uint64_t>(parent), reinterpret_cast<uint64_t>(info)};
    return reinterpret_cast<void*>(plat_.call_game(plat_.main_base + cfg_.ui_submenu, args, 2));
}

void MenuHost::refresh(void* item) {
    if (!item || !ready_) return;
    auto* pi = static_cast<PluginMenuItem*>(item);
    if (pi->is_config_header) {
        update_config_header_text(pi);
        return;
    }
    // Off-screen rows share recycled row panes with on-screen rows; calling ui_refresh while
    // native[0x4d] (shown flag) == 0 would overwrite whichever visible row currently owns that pane.
    if (pi->native[0x4d] != 1) {
        pi->native[0x4e] = 1;  // mark dirty so the row redraws when scrolled back into view
        return;
    }
    const uint64_t arg = reinterpret_cast<uint64_t>(item);
    plat_.call_game(plat_.main_base + cfg_.ui_refresh, &arg, 1);
}

int MenuHost::set_step(void* item, FefwMenuStepFn fn) {
    if (!item) return -1;
    static_cast<PluginMenuItem*>(item)->step = fn;
    return 0;
}

void MenuHost::on_system_menu(void* menu) {
    if (!ready_ || !menu) return;
    int n = atomic_load_acq(&menu_provider_count_);
    if (n > kMaxCallbacks) n = kMaxCallbacks;
    for (int i = 0; i < n; ++i) menu_providers_[i].fn(menu_providers_[i].user, menu);
    int gn = atomic_load_acq(&menu_group_count_);
    if (gn > kMaxMenuGroups) gn = kMaxMenuGroups;
    for (int i = 0; i < gn; ++i) add_entry(menu, &menu_groups_[i].entry);
}

void MenuHost::on_config_menu_items(void* menu) {
    if (!ready_ || !config_tab_ready_ || !menu || !has_config_tab_providers()) return;
    const uintptr_t expected_vt = plat_.main_base + static_cast<uintptr_t>(config_cfg_.config_menu_vtable);
    if (*reinterpret_cast<const uintptr_t*>(menu) != expected_vt) return;

    auto* base = static_cast<uint8_t*>(menu);
    const int32_t vanilla = static_cast<int32_t>(config_cfg_.vanilla_tab_count);
    const int32_t max_tab = *reinterpret_cast<const int32_t*>(base + config_cfg_.config_tab_max_off);
    if (max_tab < vanilla) {
        int32_t cur_tab = *reinterpret_cast<const int32_t*>(base + config_cfg_.config_cur_tab_off);
        if (cur_tab < 0 || cur_tab >= vanilla) cur_tab = 0;
        const uint64_t args[3] = {
            reinterpret_cast<uint64_t>(menu),
            static_cast<uint64_t>(vanilla + 1),
            static_cast<uint64_t>(cur_tab),
        };
        plat_.call_game(plat_.main_base + static_cast<uintptr_t>(config_cfg_.config_set_tab_count), args, 3);
    }

    struct ActiveScope {
        void** slot;
        void* prev;
        ActiveScope(void** s, void* cur) : slot(s), prev(*s) { *s = cur; }
        ~ActiveScope() { *slot = prev; }
    } scope(&active_config_menu_, menu);

    config_header_seq_ = 0;
    config_other_header_emitted_ = false;

    int n = atomic_load_acq(&config_tab_provider_count_);
    if (n > kMaxCallbacks) n = kMaxCallbacks;
    ConfigTabProvider sorted[kMaxCallbacks];
    for (int i = 0; i < n; ++i) sorted[i] = config_tab_providers_[i];
    insertion_sort_by_order(sorted, n);
    for (int i = 0; i < n; ++i) {
        config_provider_emitted_ = false;
        sorted[i].fn(sorted[i].user, menu);
    }
}

void MenuHost::on_config_tab_title_pre(uint64_t* regs) {
    pending_config_tab_title_ = nullptr;
    if (!ready_ || !config_tab_ready_ || !regs || !has_config_tab_providers()) return;
    const uint32_t tab_idx = static_cast<uint32_t>(regs[config_cfg_.config_title_idx_reg]);
    if (tab_idx == config_cfg_.vanilla_tab_count) {
        static const char kEmpty[] = "";
        regs[config_cfg_.config_title_mid_reg] = reinterpret_cast<uint64_t>(kEmpty);
        pending_config_tab_title_ = "Mods";
    }
}

void MenuHost::on_config_tab_title_post(uint64_t* regs) {
    const char* title = pending_config_tab_title_;
    pending_config_tab_title_ = nullptr;
    if (!title || !ready_ || !config_tab_ready_ || !regs) return;
    regs[config_cfg_.config_title_out_reg] = reinterpret_cast<uint64_t>(title);
}

void MenuHost::on_config_item_set_pane(void* pane) {
    if (!ready_ || !config_tab_ready_ || !pane || !has_config_tab_providers()) return;
    if (!config_cfg_.config_set_child_visible || !config_cfg_.config_hide_pane_va) return;
    const uint64_t args[3] = {
        reinterpret_cast<uint64_t>(pane),
        static_cast<uint64_t>(plat_.main_base + static_cast<uintptr_t>(config_cfg_.config_hide_pane_va)),
        1,
    };
    plat_.call_game(plat_.main_base + static_cast<uintptr_t>(config_cfg_.config_set_child_visible), args, 3);
}

void MenuHost::on_config_select_help(void* menu) {
    if (!ready_ || !config_tab_ready_ || !menu || !has_config_tab_providers()) return;
    if (!config_cfg_.config_set_help_mid || !config_cfg_.config_help_pane_va) return;
    const uintptr_t expected_vt = plat_.main_base + static_cast<uintptr_t>(config_cfg_.config_menu_vtable);
    if (*reinterpret_cast<const uintptr_t*>(menu) != expected_vt) return;
    auto* base = static_cast<uint8_t*>(menu);
    const uint32_t cur_tab = *reinterpret_cast<const uint32_t*>(base + config_cfg_.config_cur_tab_off);
    if (cur_tab != config_cfg_.vanilla_tab_count) return;
    static const char kEmpty[] = "";
    const uint64_t args[3] = {
        reinterpret_cast<uint64_t>(base + config_cfg_.config_layout_off),
        static_cast<uint64_t>(plat_.main_base + static_cast<uintptr_t>(config_cfg_.config_help_pane_va)),
        reinterpret_cast<uint64_t>(kEmpty),
    };
    plat_.call_game(plat_.main_base + static_cast<uintptr_t>(config_cfg_.config_set_help_mid), args, 3);
}

void MenuHost::flush_menu_closed() {
    if (atomic_load_acq(&live_rows_) == 0 && atomic_exchange_acq_rel(&menu_closed_pending_, 0)) {
        int m = atomic_load_acq(&menu_closed_count_);
        if (m > kMaxCallbacks) m = kMaxCallbacks;
        for (int i = 0; i < m; ++i) menu_closed_[i].fn(menu_closed_[i].user);
    }
}

const char* MenuHost::handle_text(PluginMenuItem* item) {
    const FefwMenuEntry* e = item ? item->entry : nullptr;
    const char* s = (e && e->text) ? e->text(e->user, item) : nullptr;
    return s ? s : "";
}

int MenuHost::handle_confirm(PluginMenuItem* item) {
    if (!item || item->native[0x52] != 1) return FEFW_MENU_IGNORED;  // row disabled
    const FefwMenuEntry* e = item->entry;
    return (e && e->confirm) ? e->confirm(e->user, item) : FEFW_MENU_IGNORED;
}

int MenuHost::handle_step(PluginMenuItem* item, int dir) {
    if (!item || item->native[0x52] != 1 || !item->step) return 0;
    const FefwMenuEntry* e = item->entry;
    return item->step(e ? e->user : nullptr, item, dir) ? 1 : 0;
}

void MenuHost::handle_dtor(PluginMenuItem* item, int which) {
    if (atomic_sub_fetch(&live_rows_, 1) == 0) {
        atomic_store_rel(&menu_closed_pending_, 1);
    }
    if (which >= 0 && which < 2 && orig_dtor_[which] && plat_.call_game) {
        const uint64_t arg = reinterpret_cast<uint64_t>(item);
        plat_.call_game(static_cast<uintptr_t>(orig_dtor_[which]), &arg, 1);  // which = 1 frees `item`
    }
}

void MenuHost::handle_config_set_pane(PluginMenuItem* item) {
    if (!item || !ready_ || !config_tab_ready_ || !plat_.call_game) return;
    if (orig_set_pane_) {
        const uint64_t arg = reinterpret_cast<uint64_t>(item);
        plat_.call_game(static_cast<uintptr_t>(orig_set_pane_), &arg, 1);
    }
    if (!config_cfg_.config_set_child_visible || !config_cfg_.config_hide_pane_va) return;
    void* pane = *reinterpret_cast<void**>(item->native + config_cfg_.config_item_pane_off);
    if (!pane) return;
    const uint64_t args[3] = {
        reinterpret_cast<uint64_t>(pane),
        static_cast<uint64_t>(plat_.main_base + static_cast<uintptr_t>(config_cfg_.config_hide_pane_va)),
        0,
    };
    plat_.call_game(plat_.main_base + static_cast<uintptr_t>(config_cfg_.config_set_child_visible), args, 3);
}

void MenuHost::update_config_header_text(PluginMenuItem* item) {
    if (!item || !ready_ || !config_tab_ready_ || !config_header_ready_ || !plat_.call_game) return;
    const uint8_t* slot = item->native + config_cfg_.config_item_pane_off;
    void* pane = *reinterpret_cast<void* const*>(slot);
    const uint8_t* ctrl = *reinterpret_cast<const uint8_t* const*>(slot + 8);
    // Validate the weak_ptr control block before dereferencing `pane` (libc++ __shared_weak_count stores
    // strong owner count - 1 at +8, so < 0 means the underlying layout pane has expired).
    if (!pane || !ctrl || *reinterpret_cast<const int64_t*>(ctrl + 8) < 0) return;
    const char* txt = handle_text(item);
    const uint64_t args[3] = {
        reinterpret_cast<uint64_t>(pane),
        static_cast<uint64_t>(plat_.main_base + static_cast<uintptr_t>(config_cfg_.config_header_title_pane_va)),
        reinterpret_cast<uint64_t>(txt ? txt : ""),
    };
    plat_.call_game(plat_.main_base + static_cast<uintptr_t>(config_cfg_.config_set_text_raw), args, 3);
}

void MenuHost::handle_config_header_pane(PluginMenuItem* item) {
    if (!item || !ready_ || !config_tab_ready_ || !config_header_ready_ || !plat_.call_game) return;
    const uint64_t build_arg = reinterpret_cast<uint64_t>(item);
    plat_.call_game(plat_.main_base + static_cast<uintptr_t>(config_cfg_.config_header_build_pane), &build_arg, 1);
    update_config_header_text(item);
}

int MenuHost::live_rows() const { return atomic_load_acq(&live_rows_); }

bool MenuHost::has_menu_closed_callbacks() const { return atomic_load_acq(&menu_closed_count_) > 0; }

// ------------------------------------------------------------------------------------------------
// ServiceRegistry
// ------------------------------------------------------------------------------------------------
int ServiceRegistry::register_service(const char* name, void* ptr) {
    if (!name || !name[0] || !ptr) return 0;
    size_t nlen = std::strlen(name);
    if (nlen == 0 || nlen >= static_cast<size_t>(kNameLen)) return 0;
    if (lock_fn_) lock_fn_();
    int n = atomic_load_acq(&count_);
    for (int i = 0; i < n; ++i) {
        if (std::strcmp(entries_[i].name, name) == 0) {
            if (unlock_fn_) unlock_fn_();
            return 0;
        }
    }
    if (n >= kMaxServices) {
        if (unlock_fn_) unlock_fn_();
        return 0;
    }
    std::memcpy(entries_[n].name, name, nlen + 1);
    entries_[n].ptr = ptr;
    atomic_store_rel(&count_, n + 1);
    if (unlock_fn_) unlock_fn_();
    return 1;
}

void* ServiceRegistry::get_service(const char* name) const {
    if (!name || !name[0]) return nullptr;
    int n = atomic_load_acq(&count_);
    if (n > kMaxServices) n = kMaxServices;
    for (int i = 0; i < n; ++i) {
        if (std::strcmp(entries_[i].name, name) == 0) return entries_[i].ptr;
    }
    return nullptr;
}

int ServiceRegistry::count() const { return atomic_load_acq(&count_); }

// ------------------------------------------------------------------------------------------------
// VFS path & Blob name validation
// ------------------------------------------------------------------------------------------------
bool validate_vfs_path(const char* path) {
    if (!path || path[0] != '/') return false;
    size_t len = 0;
    for (const char* p = path; *p; ++p, ++len) {
        if (len >= 511) return false;
        unsigned char c = static_cast<unsigned char>(*p);
        if (c < 0x20 || c == 0x7F || c == ':' || c == '\\') return false;
        if (c == '.' && p[1] == '.') return false;
    }
    return len > 0;
}

bool validate_blob_name(const char* name) {
    if (!name || !name[0]) return false;
    if (name[0] == '.' && name[1] == '\0') return false;
    size_t len = 0;
    for (const char* p = name; *p; ++p, ++len) {
        if (len >= BlobStore::kNameBufSize - 1) return false;
        char c = *p;
        bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-';
        if (!ok) return false;
        if (c == '.' && p[1] == '.') return false;
    }
    return len > 0;
}

// ------------------------------------------------------------------------------------------------
// BlobStore
// ------------------------------------------------------------------------------------------------
void BlobStore::reset() {
    for (int i = 0; i < count_; ++i) {
        if (slots_[i].data) {
            std::free(slots_[i].data);
            slots_[i].data = nullptr;
        }
        std::memset(&slots_[i], 0, sizeof(slots_[i]));
    }
    count_ = 0;
}

int BlobStore::find_index(const char* name) const {
    if (!name || !name[0]) return -1;
    for (int i = 0; i < count_; ++i) {
        if (std::strcmp(slots_[i].name, name) == 0) return i;
    }
    return -1;
}

BlobStore::Slot* BlobStore::find(const char* name) {
    int idx = find_index(name);
    return idx >= 0 ? &slots_[idx] : nullptr;
}

const BlobStore::Slot* BlobStore::find(const char* name) const {
    int idx = find_index(name);
    return idx >= 0 ? &slots_[idx] : nullptr;
}

int BlobStore::register_blob(const char* name, size_t max_bytes) {
    if (!validate_blob_name(name) || max_bytes == 0 || max_bytes > kMaxBlobBytes) return 0;
    if (Slot* existing = find(name)) {
        return existing->max_bytes >= max_bytes ? 1 : 0;
    }
    if (count_ >= kMaxBlobs) return 0;
    auto* mem = static_cast<uint8_t*>(std::malloc(max_bytes));
    if (!mem) return 0;
    std::memset(mem, 0, max_bytes);
    Slot& s = slots_[count_++];
    std::memset(&s, 0, sizeof(s));
    std::snprintf(s.name, sizeof(s.name), "%s", name);
    s.data = mem;
    s.max_bytes = max_bytes;
    s.size = 0;
    s.loaded = false;
    s.dirty = false;
    s.failures = 0;
    return 1;
}

void BlobStore::mark_loaded(int idx, const void* src, size_t src_size) {
    Slot* s = slot(idx);
    if (!s) return;
    if (!s->dirty) {
        if (src && src_size > 0) {
            size_t n = src_size > s->max_bytes ? s->max_bytes : src_size;
            std::memcpy(s->data, src, n);
            s->size = n;
        } else {
            s->size = 0;
        }
    }
    s->loaded = true;
}

int BlobStore::read_blob(const char* name, void* buf, size_t cap, size_t* out_size) const {
    if (!validate_blob_name(name)) return -1;
    const Slot* s = find(name);
    if (!s) return -1;
    if (!s->loaded) return FEFW_SETTINGS_NOT_READY;
    if (out_size) *out_size = s->size;
    if (!buf) return 0;
    if (cap < s->size) return -1;
    if (s->size > 0) std::memcpy(buf, s->data, s->size);
    return 0;
}

int BlobStore::write_blob(const char* name, const void* data, size_t size) {
    if (!validate_blob_name(name)) return -1;
    Slot* s = find(name);
    if (!s) return -1;
    if (size > s->max_bytes) return -1;
    if (size > 0 && !data) return -1;
    if (size > 0) std::memcpy(s->data, data, size);
    s->size = size;
    s->dirty = true;
    s->failures = 0;
    return 0;
}

// ------------------------------------------------------------------------------------------------
// ReadyRegistry
// ------------------------------------------------------------------------------------------------
int ReadyRegistry::register_callback(int order, FefwReadyFn fn, void* user) {
    if (!fn) return 0;
    if (lock_fn_) lock_fn_();
    if (atomic_load_acq(&fired_) || count_ >= kMaxReadyCallbacks) {
        if (unlock_fn_) unlock_fn_();
        return 0;
    }
    int n = count_;
    entries_[n] = {order, fn, user};
    atomic_store_rel(&count_, n + 1);
    if (unlock_fn_) unlock_fn_();
    return 1;
}

bool ReadyRegistry::fire_once() {
    if (atomic_load_acq(&fired_)) return false;
    if (lock_fn_) lock_fn_();
    if (atomic_exchange_acq_rel(&fired_, 1) != 0) {
        if (unlock_fn_) unlock_fn_();
        return false;
    }
    int n = count_;
    if (n > kMaxReadyCallbacks) n = kMaxReadyCallbacks;
    Entry sorted[kMaxReadyCallbacks];
    for (int i = 0; i < n; ++i) sorted[i] = entries_[i];
    if (unlock_fn_) unlock_fn_();
    insertion_sort_by_order(sorted, n);
    for (int i = 0; i < n; ++i) sorted[i].fn(sorted[i].user);
    return true;
}

bool ReadyRegistry::has_fired() const { return atomic_load_acq(&fired_) != 0; }

int ReadyRegistry::count() const { return atomic_load_acq(&count_); }

// ------------------------------------------------------------------------------------------------
// OrderedMidHookList
// ------------------------------------------------------------------------------------------------
void OrderedMidHookList::clear() {
    counts_[0] = 0;
    counts_[1] = 0;
    next_seq_ = 0;
    atomic_store_rel(&active_, 0);
}

int OrderedMidHookList::insert(int32_t order, FefwMidHookFn fn, void* user) {
    if (!fn) return 0;
    int cur = active_;
    int n = counts_[cur];
    if (n >= kMaxCallbacks) return 0;
    int next = cur ^ 1;
    uint32_t seq = next_seq_++;
    int pos = 0;
    while (pos < n) {
        const Entry& e = bufs_[cur][pos];
        if (e.order > order || (e.order == order && e.seq > seq)) break;
        bufs_[next][pos] = e;
        ++pos;
    }
    bufs_[next][pos] = {fn, user, order, seq};
    for (int i = pos; i < n; ++i) {
        bufs_[next][i + 1] = bufs_[cur][i];
    }
    counts_[next] = n + 1;
    atomic_store_rel(&active_, next);
    return 1;
}

int OrderedMidHookList::count() const {
    int idx = atomic_load_acq(&active_);
    return counts_[idx];
}

const OrderedMidHookList::Entry* OrderedMidHookList::entries() const {
    int idx = atomic_load_acq(&active_);
    return bufs_[idx];
}

void OrderedMidHookList::dispatch(uint64_t* ctx) const {
    int idx = atomic_load_acq(&active_);
    const Entry* e = bufs_[idx];
    int n = counts_[idx];
    for (int i = 0; i < n; ++i) e[i].fn(e[i].user, ctx);
}

}  // namespace fefw_foundation
