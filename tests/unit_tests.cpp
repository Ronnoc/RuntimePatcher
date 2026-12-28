// Unit tests for the FEFW RuntimePatcher host library. Self-contained: no game data required.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "fefw_foundation/asset_patcher.h"
#include "fefw_foundation/dynpatch_arm64.h"
#include "fefw_foundation/npdm_patcher.h"
#include "fefw_foundation/game_table.h"
#include "fefw_foundation/lifted_sites.h"
#include "fefw_foundation/msbt_patcher.h"
#include "fefw_foundation/plugin_host_core.h"
#include "fefw_foundation/reliance.h"
#include "fefw_foundation/vfs_overlay.h"
#include "fefw_foundation/version.h"

using namespace fefw_foundation;

static int g_failed = 0, g_passed = 0;
#define CHECK(cond)                                                              \
    do {                                                                         \
        if (cond) {                                                              \
            ++g_passed;                                                          \
        } else {                                                                 \
            ++g_failed;                                                          \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        }                                                                        \
    } while (0)

static GameTable make_table() {
    GameTable t;
    t.name = "Unit";
    t.version = 1;
    // Field offsets count from the start of the record, which begins with a 32-byte row header.
    t.fields = {
        {"Key", "string", 8, 32, 0, 0},
        {"Hp", "s32", 4, 40, 0, 0},
        {"Mov", "u8", 1, 44, 0, 0},
        {"Rate", "f32", 4, 48, 0, 0},
        {"Base", "ref", 8, 56, 0, 0},
    };
    t.row_size = 32 + 32;
    auto add = [&](const char* key, int hp, int mov, double rate, TableValue base) {
        TableRow r;
        r.key = key;
        r.index = static_cast<int>(t.rows.size());
        r.values = {TableValue::make_string(key), TableValue::make_int(hp), TableValue::make_int(mov),
                    TableValue::make_float(rate), std::move(base)};
        t.rows.push_back(std::move(r));
    };
    add("UID_A", 20, 5, 0.5, TableValue::make_null());
    add("UID_B", 30, 6, 1.25, TableValue::make_string("UID_A"));
    return t;
}

static bool roundtrip(const std::vector<GameTable>& in, std::vector<GameTable>& out, std::vector<uint8_t>& bytes) {
    bytes = GameTable::write_sheets(in);
    std::string err;
    bool ok = GameTable::read_sheets(bytes, out, true, &err);
    if (!ok) std::fprintf(stderr, "read_sheets: %s\n", err.c_str());
    return ok;
}

static void test_table_roundtrip() {
    std::vector<GameTable> out;
    std::vector<uint8_t> bytes;
    CHECK(roundtrip({make_table()}, out, bytes));
    CHECK(GameTable::is_table(bytes.data(), bytes.size()));
    if (out.size() != 1) {
        CHECK(out.size() == 1);
        return;
    }
    const GameTable& t = out[0];
    CHECK(t.name == "Unit");
    CHECK(t.rows.size() == 2);
    const TableRow* b = t.find_row("UID_B");
    CHECK(b != nullptr);
    if (b) {
        CHECK(b->values[1].int_val == 30);
        CHECK(b->values[2].int_val == 6);
        CHECK(b->values[3].float_val == 1.25);
        CHECK(b->values[4].str_val == "UID_A");
    }
    const TableRow* a = t.find_row("UID_A");
    CHECK(a && a->values[4].is_null());  // null ref stays null (not "")

    // write(read(x)) is stable
    std::vector<GameTable> out2;
    std::vector<uint8_t> bytes2;
    CHECK(roundtrip(out, out2, bytes2));
    CHECK(bytes == bytes2);
}

static void test_upsert_appends() {
    GameTable t = make_table();
    TableRow& r = t.upsert_keyed_row("UID_NEW", "UID_B");
    CHECK(r.key == "UID_NEW");
    CHECK(t.rows.size() == 3);
    CHECK(t.find_row_index("UID_NEW") == 2);  // appended, existing indices unchanged
    CHECK(t.find_row_index("UID_A") == 0);
    CHECK(t.find_row_index("UID_B") == 1);
    CHECK(t.find_row("UID_NEW")->values[1].int_val == 30);  // cloned values

    t.upsert_keyed_row("UID_NEW", "UID_A");  // existing key: no new row
    CHECK(t.rows.size() == 3);

    std::vector<GameTable> out;
    std::vector<uint8_t> bytes;
    CHECK(roundtrip({t}, out, bytes));
    CHECK(out.size() == 1 && out[0].rows.size() == 3);

    // Cloning an earlier row must NOT copy its header `line`: appended rows stay strictly past
    // the highest existing line so loaders that sort by `line` do not split adjacent rows.
    GameTable t2 = make_table();
    t2.rows[0].line = 0x00060000;
    t2.rows[1].line = 0x00070000;
    TableRow& c1 = t2.upsert_keyed_row("UID_CLONE_1", "UID_A");
    TableRow& c2 = t2.upsert_keyed_row("UID_CLONE_2", "UID_A");
    CHECK(c1.line == 0x00080000);
    CHECK(c2.line == 0x00090000);
    std::vector<GameTable> out2;
    std::vector<uint8_t> bytes2;
    CHECK(roundtrip({t2}, out2, bytes2));
    CHECK(out2.size() == 1 && out2[0].rows.size() == 4);
    CHECK(out2[0].rows[0].line == 0x00060000);
    CHECK(out2[0].rows[1].line == 0x00070000);
    CHECK(out2[0].rows[2].line == 0x00080000);
    CHECK(out2[0].rows[3].line == 0x00090000);
}

static void test_is_table_rejects_garbage() {
    std::vector<uint8_t> junk(256, 0xAB);
    CHECK(!GameTable::is_table(junk.data(), junk.size()));
    CHECK(!GameTable::is_table(nullptr, 0));
}

static void test_zstd_roundtrip() {
    std::string text;
    for (int i = 0; i < 1000; ++i) text += "FEFW runtime patcher " + std::to_string(i) + "\n";
    std::vector<uint8_t> packed, unpacked;
    CHECK(zstd_compress(reinterpret_cast<const uint8_t*>(text.data()), text.size(), packed));
    CHECK(packed.size() < text.size());
    CHECK(zstd_decompress(packed.data(), packed.size(), unpacked));
    CHECK(std::string(unpacked.begin(), unpacked.end()) == text);
}

static void put_u32(std::vector<uint8_t>& v, uint32_t x) {
    for (int i = 0; i < 4; ++i) v.push_back(static_cast<uint8_t>(x >> (8 * i)));
}
static uint32_t get_u32(const std::vector<uint8_t>& v, size_t p) {
    return v[p] | (v[p + 1] << 8) | (v[p + 2] << 16) | (static_cast<uint32_t>(v[p + 3]) << 24);
}
static void add_section(std::vector<uint8_t>& f, const char* magic, std::vector<uint8_t> body) {
    f.insert(f.end(), magic, magic + 4);
    put_u32(f, static_cast<uint32_t>(body.size()));
    put_u32(f, 0);
    put_u32(f, 0);
    body.resize((body.size() + 15) & ~size_t{15}, 0xAB);
    f.insert(f.end(), body.begin(), body.end());
}
static size_t find_sec(const std::vector<uint8_t>& f, const char* magic) {
    for (size_t p = 0x20; p + 16 <= f.size();) {
        if (std::memcmp(f.data() + p, magic, 4) == 0) return p;
        p += 16 + ((get_u32(f, p + 4) + 15) & ~size_t{15});
    }
    return 0;
}

// Adding labels must keep ATR1 and TSY1 at one entry per TXT2 string.
static void test_msbt_new_label_keeps_tsy1_parallel() {
    std::vector<uint8_t> f(0x20, 0);
    std::memcpy(f.data(), "MsgStdBn", 8);
    f[0x08] = 0xFF; f[0x09] = 0xFE; f[0x0C] = 1; f[0x0D] = 3; f[0x0E] = 4;
    std::vector<uint8_t> lbl;
    put_u32(lbl, 1);  // one hash group holding both labels
    put_u32(lbl, 2);
    put_u32(lbl, 12);
    for (const char* n : {"A", "B"}) {
        lbl.push_back(1);
        lbl.push_back(static_cast<uint8_t>(n[0]));
        put_u32(lbl, n[0] == 'A' ? 0 : 1);
    }
    add_section(f, "LBL1", lbl);
    std::vector<uint8_t> atr;
    put_u32(atr, 2);
    put_u32(atr, 4);
    put_u32(atr, 0);
    put_u32(atr, 0);
    add_section(f, "ATR1", atr);
    std::vector<uint8_t> tsy;
    put_u32(tsy, 7);
    put_u32(tsy, 9);
    add_section(f, "TSY1", tsy);
    std::vector<uint8_t> txt;
    put_u32(txt, 2);
    put_u32(txt, 12);
    put_u32(txt, 16);
    for (char c : {'a', 'b'}) { txt.push_back(c); txt.push_back(0); txt.push_back(0); txt.push_back(0); }
    add_section(f, "TXT2", txt);
    add_section(f, "AOCM", {2, 0, 0xFF, 0x05});
    uint32_t total = static_cast<uint32_t>(f.size());
    std::memcpy(f.data() + 0x12, &total, 4);

    std::map<std::string, MsbtAtrSpec> specs;
    specs["D"].template_label = "B";
    std::vector<uint8_t> out;
    std::string err;
    CHECK(patch_msbt_archive(f, {{"C", "c"}, {"D", "d"}}, out, &err, &specs));
    size_t txt2 = find_sec(out, "TXT2"), tsy1 = find_sec(out, "TSY1"), atr1 = find_sec(out, "ATR1");
    CHECK(txt2 && tsy1 && atr1);
    if (!txt2 || !tsy1 || !atr1) return;
    CHECK(get_u32(out, txt2 + 16) == 4);
    CHECK(get_u32(out, atr1 + 16) == 4);
    CHECK(get_u32(out, tsy1 + 4) == 16);
    CHECK(get_u32(out, tsy1 + 16) == 7 && get_u32(out, tsy1 + 20) == 9);
    CHECK(get_u32(out, tsy1 + 24) == 7);  // no template: most common style (tie: first)
    CHECK(get_u32(out, tsy1 + 28) == 9);  // template "B": its style
    size_t aocm = find_sec(out, "AOCM");
    CHECK(aocm && get_u32(out, aocm + 4) == 6);
    if (aocm) CHECK(out[aocm + 16] == 4 && out[aocm + 20] == 0xFF && out[aocm + 21] == 0x05);
    CHECK(get_u32(out, 0x12) == out.size());
}

static void test_settings_store() {
    SettingsStore s;
    const char* ini = "# comment\r\nalpha=1\r\nbeta=hello=world\n=bad\nbadline\nalpha=2\n";
    s.parse_ini(ini, std::strlen(ini));
    CHECK(s.count() == 2);
    char buf[64]{};
    CHECK(s.get("alpha", buf, sizeof(buf)) == 1 && std::strcmp(buf, "2") == 0);
    CHECK(s.get("beta", buf, sizeof(buf)) == 11 && std::strcmp(buf, "hello=world") == 0);
    CHECK(s.get("missing", buf, sizeof(buf)) == -1);

    CHECK(s.set("bad=key", "1") == -1);
    CHECK(s.set("bad\nkey", "1") == -1);
    CHECK(s.set("ok", "bad\nval") == -1);
    CHECK(s.set("gamma", "42") == 0);

    SettingsStore overrides;
    CHECK(overrides.set("alpha", "99") == 0);
    CHECK(overrides.set("delta", "yes") == 0);
    s.merge_from(overrides);
    CHECK(s.get("alpha", buf, sizeof(buf)) == 2 && std::strcmp(buf, "99") == 0);
    CHECK(s.get("delta", buf, sizeof(buf)) == 3 && std::strcmp(buf, "yes") == 0);

    char out[512]{};
    size_t n = s.format_ini(out, sizeof(out));
    CHECK(n > 0);
    SettingsStore round;
    round.parse_ini(out, n);
    CHECK(round.count() == s.count());
    CHECK(round.get("gamma", buf, sizeof(buf)) == 2 && std::strcmp(buf, "42") == 0);

    // Regression: multi-mod setups exceed the original 64-entry cap; verify >64 keys persist cleanly.
    SettingsStore many;
    for (int i = 0; i < 100; ++i) {
        char k[32], v[16];
        std::snprintf(k, sizeof(k), "mod.key_%03d", i);
        std::snprintf(v, sizeof(v), "%d", i);
        CHECK(many.set(k, v) == 0);
    }
    CHECK(many.count() == 100);
    std::vector<char> big_ini(SettingsStore::kMaxIniBytes);
    size_t big_n = many.format_ini(big_ini.data(), big_ini.size());
    CHECK(big_n > 0);
    SettingsStore many_round;
    many_round.parse_ini(big_ini.data(), big_n);
    CHECK(many_round.count() == 100);
    CHECK(many_round.get("mod.key_064", buf, sizeof(buf)) == 2 && std::strcmp(buf, "64") == 0);
    CHECK(many_round.get("mod.key_099", buf, sizeof(buf)) == 2 && std::strcmp(buf, "99") == 0);
}

struct FakeGameEnv {
    uint8_t mem[0x1000]{};
    void* fake_heap = nullptr;
    void* fake_heap_ptr = nullptr;
    std::vector<PluginMenuItem*> allocated;
    std::vector<std::pair<void*, PluginMenuItem*>> added;
    int refreshed = 0;
    int dtor_calls[2] = {0, 0};
    uint8_t fake_parent[0x100]{};
    uint8_t fake_submenu_a[0x40]{};
    uint8_t fake_submenu_b[0x40]{};
    int submenu_seq = 0;
    // Config tab fake calls
    int set_tab_count_calls = 0;
    int last_tab_count = -1;
    int last_initial_tab = -1;
    int orig_set_pane_calls = 0;
    struct VisCall {
        void* pane;
        uintptr_t child_va;
        uint64_t visible;
    };
    std::vector<VisCall> vis_calls;
    struct HelpCall {
        void* layout;
        uintptr_t pane_va;
        std::string text;
    };
    std::vector<HelpCall> help_calls;
    struct RawTextCall {
        void* pane;
        uintptr_t child_va;
        std::string text;
    };
    std::vector<RawTextCall> raw_text_calls;
    int header_build_pane_calls = 0;
    void* fake_header_pane = reinterpret_cast<void*>(0x9999);
    int64_t fake_header_ctrl[2] = {0, 0};  // [0]=vtable, [1]=shared_owners_ (>= 0 means alive, -1 means expired)
    std::vector<std::string> call_order;
};

static FakeGameEnv* g_fake_env = nullptr;

static uint64_t fake_call_game(uintptr_t addr, const uint64_t* args, int nargs) {
    auto* e = g_fake_env;
    uintptr_t base = reinterpret_cast<uintptr_t>(e->mem);
    if (addr == base + 0x100) {  // ui_alloc
        CHECK(nargs == 4 && args[1] == sizeof(PluginMenuItem));
        auto* item = new PluginMenuItem{};
        e->allocated.push_back(item);
        return reinterpret_cast<uint64_t>(item);
    }
    if (addr == base + 0x110) {  // ui_add_item
        auto* item = reinterpret_cast<PluginMenuItem*>(args[1]);
        *reinterpret_cast<void**>(item->native + 8) = e->fake_parent;
        e->added.push_back({reinterpret_cast<void*>(args[0]), item});
        return 0;
    }
    if (addr == base + 0x120) {  // ui_submenu
        return reinterpret_cast<uint64_t>((e->submenu_seq++ == 0) ? e->fake_submenu_a : e->fake_submenu_b);
    }
    if (addr == base + 0x130) {  // ui_refresh
        ++e->refreshed;
        return 0;
    }
    if (addr == base + 0x140) {  // config_set_tab_count(menu, count, initial_tab)
        ++e->set_tab_count_calls;
        e->last_tab_count = static_cast<int>(args[1]);
        e->last_initial_tab = static_cast<int>(args[2]);
        auto* m = reinterpret_cast<uint8_t*>(args[0]);
        *reinterpret_cast<int32_t*>(m + 0x40) = static_cast<int32_t>(args[1] - 1);
        *reinterpret_cast<int32_t*>(m + 0x44) = static_cast<int32_t>(args[2]);
        return 0;
    }
    if (addr == base + 0x150) {  // config_set_child_visible(pane, child_name, visible)
        e->vis_calls.push_back({reinterpret_cast<void*>(args[0]), static_cast<uintptr_t>(args[1]), args[2]});
        e->call_order.push_back(args[2] ? "vis_show" : "vis_hide");
        return 0;
    }
    if (addr == base + 0x160) {  // config_set_help_mid(layout, pane_path, text)
        const char* txt = reinterpret_cast<const char*>(args[2]);
        e->help_calls.push_back(
            {reinterpret_cast<void*>(args[0]), static_cast<uintptr_t>(args[1]), txt ? std::string(txt) : ""});
        return 0;
    }
    if (addr == base + 0x170) {  // config_header_build_pane(item)
        ++e->header_build_pane_calls;
        auto* item = reinterpret_cast<PluginMenuItem*>(args[0]);
        *reinterpret_cast<void**>(item->native + 0x30) = e->fake_header_pane;
        *reinterpret_cast<void**>(item->native + 0x38) = e->fake_header_ctrl;
        e->call_order.push_back("header_build_pane");
        return 0;
    }
    if (addr == base + 0x180) {  // config_set_text_raw(pane, child_name, utf8)
        const char* txt = reinterpret_cast<const char*>(args[2]);
        e->raw_text_calls.push_back(
            {reinterpret_cast<void*>(args[0]), static_cast<uintptr_t>(args[1]), txt ? std::string(txt) : ""});
        e->call_order.push_back("set_text_raw");
        return 0;
    }
    if (addr == 0xDEAD0001ull) {
        ++e->dtor_calls[0];
        return 0;
    }
    if (addr == 0xDEAD0002ull) {
        ++e->dtor_calls[1];
        return 0;
    }
    if (addr == 0xDEAD0003ull) {  // orig_set_pane
        ++e->orig_set_pane_calls;
        e->call_order.push_back("orig_set_pane");
        return 0;
    }
    return 0;
}

static void test_menu_host_groups_and_lifecycle() {
    FakeGameEnv env;
    g_fake_env = &env;
    env.fake_heap = reinterpret_cast<void*>(0x1234);
    env.fake_heap_ptr = &env.fake_heap;
    uintptr_t base = reinterpret_cast<uintptr_t>(env.mem);
    // Store &fake_heap_ptr at base + 0x200 (ui_heap_got)
    void** heap_got = reinterpret_cast<void**>(env.mem + 0x200);
    *heap_got = env.fake_heap_ptr;
    // Fake vtable at base + 0x300 (0x248 bytes): slots 0 & 1 are orig dtors
    uint64_t* fake_vt_prefix = reinterpret_cast<uint64_t*>(env.mem + 0x300);
    fake_vt_prefix[2] = 0xDEAD0001ull;
    fake_vt_prefix[3] = 0xDEAD0002ull;

    FefwMenuConfig cfg{};
    cfg.ui_heap_got = 0x200;
    cfg.ui_alloc = 0x100;
    cfg.ui_add_item = 0x110;
    cfg.ui_submenu = 0x120;
    cfg.ui_refresh = 0x130;
    cfg.ui_item_vtable = 0x300;
    cfg.ui_item_vtable_bytes = 0x248;
    cfg.vt_text = 0x10;
    cfg.vt_confirm = 0xC8;
    cfg.vt_right = 0x138;
    cfg.vt_left = 0x140;

    MenuPlatform plat{};
    plat.main_base = base;
    plat.call_game = &fake_call_game;
    plat.slot_text = 0xA001;
    plat.slot_confirm = 0xA002;
    plat.slot_left = 0xA003;
    plat.slot_right = 0xA004;
    plat.slot_dtor[0] = 0xA005;
    plat.slot_dtor[1] = 0xA006;

    MenuHost host;
    CHECK(host.init(cfg, plat));

    std::vector<std::string> log;
    auto push_provider = [](void* user, void*) {
        auto* p = static_cast<std::pair<std::vector<std::string>*, const char*>*>(user);
        p->first->push_back(p->second);
    };
    std::pair<std::vector<std::string>*, const char*> p_root{&log, "root"};
    std::pair<std::vector<std::string>*, const char*> p_late{&log, "late"};
    std::pair<std::vector<std::string>*, const char*> p_early{&log, "early"};
    std::pair<std::vector<std::string>*, const char*> p_sg_b{&log, "sg_b"};
    std::pair<std::vector<std::string>*, const char*> p_sg_a{&log, "sg_a"};
    std::pair<std::vector<std::string>*, const char*> p_sg_dup{&log, "sg_dup"};

    auto title_fn = [](void*, void*) -> const char* { return "OptionsTitle"; };

    CHECK(host.register_system_menu_provider(push_provider, &p_root) == 1);
    CHECK(host.register_menu_group_provider_ordered("@Ronnoc", 20, push_provider, &p_late) == 1);
    CHECK(host.register_menu_group_provider_ordered("@Ronnoc", -10, push_provider, &p_early) == 1);
    CHECK(host.register_menu_subgroup_provider("@Ronnoc", "opts", 10, nullptr, nullptr, 5, "k_b", push_provider,
                                               &p_sg_b) == 1);
    CHECK(host.register_menu_subgroup_provider("@Ronnoc", "opts", 0, title_fn, nullptr, 1, "k_a", push_provider,
                                               &p_sg_a) == 1);
    // Duplicate item_key "k_a" must be ignored and return 1
    CHECK(host.register_menu_subgroup_provider("@Ronnoc", "opts", 5, nullptr, nullptr, 0, "k_a", push_provider,
                                               &p_sg_dup) == 1);

    int closed_count = 0;
    CHECK(host.register_menu_closed_callback([](void* u) { ++*static_cast<int*>(u); }, &closed_count) == 1);

    void* root_menu = reinterpret_cast<void*>(0x5555);
    host.on_system_menu(root_menu);
    CHECK(log.size() == 1 && log[0] == "root");
    CHECK(env.added.size() == 1 && env.added[0].first == root_menu);
    PluginMenuItem* group_item = env.added[0].second;
    CHECK(std::strcmp(MenuHost::handle_text(group_item), "@Ronnoc") == 0);
    CHECK(host.live_rows() == 1);

    // Step handler on enabled vs disabled row
    int step_sum = 0;
    MenuHost::set_step(group_item, [](void*, void*, int dir) -> int { return dir; });
    CHECK(MenuHost::handle_step(group_item, 1) == 1);
    group_item->native[0x52] = 0;
    CHECK(MenuHost::handle_step(group_item, 1) == 0);
    group_item->native[0x52] = 1;
    (void)step_sum;

    // Opening @Ronnoc should invoke: early (-10), subgroup "opts" (min sub_order=0), late (20)
    log.clear();
    CHECK(MenuHost::handle_confirm(group_item) == FEFW_MENU_OPENED);
    CHECK(log.size() == 2 && log[0] == "early" && log[1] == "late");
    CHECK(env.added.size() == 2 && env.added[1].first == env.fake_submenu_a);
    PluginMenuItem* sg_item = env.added[1].second;
    CHECK(std::strcmp(MenuHost::handle_text(sg_item), "OptionsTitle") == 0);
    CHECK(host.live_rows() == 2);

    // Opening subgroup should invoke sg_a (order 1), sg_b (order 5), and skip sg_dup
    log.clear();
    CHECK(MenuHost::handle_confirm(sg_item) == FEFW_MENU_OPENED);
    CHECK(log.size() == 2 && log[0] == "sg_a" && log[1] == "sg_b");

    // Destroying all rows triggers menu_closed exactly once on next flush
    host.handle_dtor(sg_item, 1);
    CHECK(host.live_rows() == 1);
    host.flush_menu_closed();
    CHECK(closed_count == 0);
    host.handle_dtor(group_item, 0);
    CHECK(host.live_rows() == 0);
    CHECK(env.dtor_calls[0] == 1 && env.dtor_calls[1] == 1);
    host.flush_menu_closed();
    CHECK(closed_count == 1);
    host.flush_menu_closed();
    CHECK(closed_count == 1);

    for (auto* p : env.allocated) delete p;
    g_fake_env = nullptr;
}

static void test_menu_host_nested_subgroups() {
    FakeGameEnv env;
    g_fake_env = &env;
    env.fake_heap = reinterpret_cast<void*>(0x1234);
    env.fake_heap_ptr = &env.fake_heap;
    uintptr_t base = reinterpret_cast<uintptr_t>(env.mem);
    *reinterpret_cast<void**>(env.mem + 0x200) = env.fake_heap_ptr;
    uint64_t* fake_vt_prefix = reinterpret_cast<uint64_t*>(env.mem + 0x300);
    fake_vt_prefix[2] = 0xDEAD0001ull;
    fake_vt_prefix[3] = 0xDEAD0002ull;

    FefwMenuConfig cfg{};
    cfg.ui_heap_got = 0x200;
    cfg.ui_alloc = 0x100;
    cfg.ui_add_item = 0x110;
    cfg.ui_submenu = 0x120;
    cfg.ui_refresh = 0x130;
    cfg.ui_item_vtable = 0x300;
    cfg.ui_item_vtable_bytes = 0x248;
    cfg.vt_text = 0x10;
    cfg.vt_confirm = 0xC8;
    cfg.vt_right = 0x138;
    cfg.vt_left = 0x140;

    MenuPlatform plat{};
    plat.main_base = base;
    plat.call_game = &fake_call_game;
    plat.slot_text = 0xA001;
    plat.slot_confirm = 0xA002;
    plat.slot_left = 0xA003;
    plat.slot_right = 0xA004;
    plat.slot_dtor[0] = 0xA005;
    plat.slot_dtor[1] = 0xA006;

    MenuHost host;
    CHECK(host.init(cfg, plat));

    std::vector<std::string> log;
    auto push_provider = [](void* user, void*) {
        auto* p = static_cast<std::pair<std::vector<std::string>*, const char*>*>(user);
        p->first->push_back(p->second);
    };
    std::pair<std::vector<std::string>*, const char*> p_qol{&log, "qol"};
    std::pair<std::vector<std::string>*, const char*> p_pack{&log, "pack"};
    std::pair<std::vector<std::string>*, const char*> p_direct_early{&log, "direct_early"};
    std::pair<std::vector<std::string>*, const char*> p_direct_late{&log, "direct_late"};

    auto ext_title = [](void*, void*) -> const char* { return "Expansions"; };
    auto packs_title = [](void*, void*) -> const char* { return "Packs"; };

    // Invalid paths must be rejected
    CHECK(host.register_menu_subgroup_provider("Grp", "/bad", 0, nullptr, nullptr, 0, nullptr, push_provider, &p_pack) == 0);
    CHECK(host.register_menu_subgroup_provider("Grp", "bad/", 0, nullptr, nullptr, 0, nullptr, push_provider, &p_pack) == 0);
    CHECK(host.register_menu_subgroup_provider("Grp", "a//b", 0, nullptr, nullptr, 0, nullptr, push_provider, &p_pack) == 0);

    // Child registered BEFORE parent is declared
    CHECK(host.register_menu_subgroup_provider("Grp", "ext/packs", 30, packs_title, nullptr, 10, nullptr, push_provider,
                                               &p_pack) == 1);
    // Parent declared metadata-only (fn == nullptr) with sub_order=100 after child
    CHECK(host.register_menu_subgroup_provider("Grp", "ext", 100, ext_title, nullptr, 0, nullptr, nullptr, nullptr) == 1);
    // Direct providers inside parent "ext" ordered before (10) and after (50) child subgroup "packs" (30)
    CHECK(host.register_menu_subgroup_provider("Grp", "ext", 100, nullptr, nullptr, 50, nullptr, push_provider,
                                               &p_direct_late) == 1);
    CHECK(host.register_menu_subgroup_provider("Grp", "ext", 100, nullptr, nullptr, 10, nullptr, push_provider,
                                               &p_direct_early) == 1);
    // Regular group provider at order 0 (before "ext" at 100)
    CHECK(host.register_menu_group_provider_ordered("Grp", 0, push_provider, &p_qol) == 1);

    // System menu -> Grp
    void* root_menu = reinterpret_cast<void*>(0x5555);
    host.on_system_menu(root_menu);
    CHECK(env.added.size() == 1);
    PluginMenuItem* grp_item = env.added[0].second;

    // Opening Grp must invoke qol (0), then add ONLY top-level subgroup "ext" (100), NOT "packs"
    log.clear();
    CHECK(MenuHost::handle_confirm(grp_item) == FEFW_MENU_OPENED);
    CHECK(log.size() == 1 && log[0] == "qol");
    CHECK(env.added.size() == 2);
    PluginMenuItem* ext_item = env.added[1].second;
    CHECK(std::strcmp(MenuHost::handle_text(ext_item), "Expansions") == 0);

    // Opening "ext" must invoke direct_early (10), add child subgroup "packs" (30), invoke direct_late (50)
    log.clear();
    CHECK(MenuHost::handle_confirm(ext_item) == FEFW_MENU_OPENED);
    CHECK(log.size() == 2 && log[0] == "direct_early" && log[1] == "direct_late");
    CHECK(env.added.size() == 3);
    PluginMenuItem* packs_item = env.added[2].second;
    CHECK(std::strcmp(MenuHost::handle_text(packs_item), "Packs") == 0);

    // Opening "packs" invokes p_pack
    log.clear();
    CHECK(MenuHost::handle_confirm(packs_item) == FEFW_MENU_OPENED);
    CHECK(log.size() == 1 && log[0] == "pack");

    for (auto* p : env.allocated) delete p;
    g_fake_env = nullptr;
}

static std::vector<uint8_t> make_fake_delta(const std::string& json_str) {
    std::vector<uint8_t> buf(64, 0);
    std::memcpy(buf.data(), "FWDL", 4);
    uint32_t j_off = 64;
    uint32_t j_sz = static_cast<uint32_t>(json_str.size());
    std::memcpy(buf.data() + 16, &j_off, 4);
    std::memcpy(buf.data() + 20, &j_sz, 4);
    buf.insert(buf.end(), json_str.begin(), json_str.end());
    return buf;
}

static void test_vfs_overlay_discovery() {
    // 1. Unified plain-text GameData/Classes/<id>.json wins over stale <id>.delta and parent manifest.json
    //    without reading either redundant file (prevents double JSON parsing on PC).
    std::map<std::string, std::vector<uint8_t>> files;
    std::map<std::string, std::vector<HostDirEntry>> dirs;
    std::map<std::string, int> reads;

    const std::string alpha_json = R"({"id":"alpha","enabled":true,"table_patches":{"/GameData/Job.bin":[]}})";
    const std::string legacy_json = R"({"id":"legacy","enabled":true,"table_patches":{"/GameData/Skill.bin":[]}})";
    const std::string src_json = R"({"id":"src_only","enabled":true,"table_patches":{"/GameData/Item.bin":[]}})";

    files["/pkg/romfs/GameData/Classes/alpha.json"].assign(alpha_json.begin(), alpha_json.end());
    files["/pkg/romfs/GameData/Classes/alpha.delta"] = make_fake_delta(alpha_json);
    files["/pkg/romfs/GameData/Classes/legacy.delta"] = make_fake_delta(legacy_json);
    files["/pkg/manifest.json"].assign(alpha_json.begin(), alpha_json.end());
    files["/src_mod/manifest.json"].assign(src_json.begin(), src_json.end());

    dirs["/pkg/romfs/GameData/Classes"] = {
        {"alpha.json", false},
        {"alpha.delta", false},
        {"legacy.delta", false},
    };

    HostFs fs;
    fs.read_file = [&](const std::string& p, std::vector<uint8_t>& out) {
        auto it = files.find(p);
        if (it == files.end()) return false;
        ++reads[p];
        out = it->second;
        return true;
    };
    fs.list_dir = [&](const std::string& d, std::vector<HostDirEntry>& out) {
        auto it = dirs.find(d);
        if (it == dirs.end()) return false;
        out = it->second;
        return true;
    };

    VfsOverlayPlan plan;
    std::string err;
    CHECK(plan_vfs_overlays({"/pkg/romfs", "/src_mod"}, fs, plan, &err));
    CHECK(plan.applied_mods.size() == 3);
    CHECK(plan.targets("/GameData/Job.bin"));
    CHECK(plan.targets("/GameData/Skill.bin"));
    CHECK(plan.targets("/GameData/Item.bin"));
    // Crucially: neither stale alpha.delta nor parent /pkg/manifest.json was read.
    CHECK(reads["/pkg/romfs/GameData/Classes/alpha.json"] == 1);
    CHECK(reads["/pkg/romfs/GameData/Classes/alpha.delta"] == 0);
    CHECK(reads["/pkg/manifest.json"] == 0);
    CHECK(reads["/pkg/romfs/GameData/Classes/legacy.delta"] == 1);
    CHECK(reads["/src_mod/manifest.json"] == 1);
}

static void test_service_registry() {
    ServiceRegistry reg;
    int svc_a = 42;
    int svc_b = 99;
    CHECK(reg.count() == 0);
    CHECK(reg.get_service("alpha") == nullptr);
    CHECK(reg.register_service(nullptr, &svc_a) == 0);
    CHECK(reg.register_service("", &svc_a) == 0);
    CHECK(reg.register_service("alpha", nullptr) == 0);
    CHECK(reg.register_service("alpha", &svc_a) == 1);
    CHECK(reg.register_service("alpha", &svc_b) == 0);  // duplicate rejected
    CHECK(reg.register_service("beta", &svc_b) == 1);
    CHECK(reg.count() == 2);
    CHECK(reg.get_service("alpha") == &svc_a);
    CHECK(reg.get_service("beta") == &svc_b);
    CHECK(reg.get_service("gamma") == nullptr);
    std::string too_long(ServiceRegistry::kNameLen, 'x');
    CHECK(reg.register_service(too_long.c_str(), &svc_a) == 0);
}

static void test_patch_sheet_skips_placeholder() {
    std::vector<GameTable> sheets(4);
    sheets[0].name = "item";
    sheets[0].rows.resize(1);
    sheets[2].name = "shop";  // sheets[1]: unnamed, empty placeholder
    sheets[3].name = "lottery";
    CHECK(resolve_patch_sheet(sheets, 0) == &sheets[0]);
    CHECK(resolve_patch_sheet(sheets, 1) == &sheets[2]);
    CHECK(resolve_patch_sheet(sheets, 2) == &sheets[3]);
    CHECK(resolve_patch_sheet(sheets, 3) == nullptr);
    CHECK(resolve_patch_sheet(sheets, 0, "lottery") == &sheets[3]);
    CHECK(resolve_patch_sheet(sheets, 0, "missing") == nullptr);
}

static std::vector<uint8_t> make_minimal_bntx(const std::vector<std::string>& tex_names,
                                            const std::vector<uint8_t>& pixel_payload) {
    // Build a valid minimal standalone BNTX with target "Ounc" and 1 mip per texture.
    auto put16 = [](std::vector<uint8_t>& b, uint16_t v) {
        uint8_t t[2];
        std::memcpy(t, &v, 2);
        b.insert(b.end(), t, t + 2);
    };
    auto put32 = [](std::vector<uint8_t>& b, uint32_t v) {
        uint8_t t[4];
        std::memcpy(t, &v, 4);
        b.insert(b.end(), t, t + 4);
    };
    auto put64 = [](std::vector<uint8_t>& b, int64_t v) {
        uint8_t t[8];
        std::memcpy(t, &v, 8);
        b.insert(b.end(), t, t + 8);
    };

    const uint32_t n = static_cast<uint32_t>(tex_names.size());
    const int64_t str_tbl_pos = 0x198 + 8 * static_cast<int64_t>(n) + 16;
    std::vector<uint8_t> str_tbl;
    put32(str_tbl, n);
    put32(str_tbl, 0);
    std::vector<int64_t> str_pos;
    int64_t cur = str_tbl_pos + 8;
    for (const auto& s : tex_names) {
        str_pos.push_back(cur);
        put16(str_tbl, static_cast<uint16_t>(s.size()));
        str_tbl.insert(str_tbl.end(), s.begin(), s.end());
        str_tbl.push_back(0);
        cur += static_cast<int64_t>(s.size()) + 3;
        int64_t aligned = ((cur - 1) | 1) + 1;
        str_tbl.insert(str_tbl.end(), static_cast<size_t>(aligned - cur), 0);
        cur = aligned;
    }

    int64_t info_pos = ((cur + 7) & ~7LL);
    std::vector<uint8_t> pad_to_info(static_cast<size_t>(info_pos - cur), 0);
    int64_t data_pos = (info_pos + static_cast<int64_t>(n) * (0x2A0 + 8) + 0xFFF) & ~0xFFFLL;

    std::vector<uint8_t> buf;
    buf.resize(static_cast<size_t>(data_pos) + static_cast<size_t>(n) * pixel_payload.size(), 0);
    std::memcpy(buf.data(), "BNTX\0\0\0\0", 8);
    auto set32 = [&](size_t off, uint32_t v) { std::memcpy(buf.data() + off, &v, 4); };
    auto set16 = [&](size_t off, uint16_t v) { std::memcpy(buf.data() + off, &v, 2); };
    auto set64 = [&](size_t off, int64_t v) { std::memcpy(buf.data() + off, &v, 8); };

    set32(8, 0x40101);
    set16(12, 0xFEFF);
    buf[14] = 0x0C;
    buf[15] = 0x40;
    set32(16, static_cast<uint32_t>(str_pos[0] + 2));
    set16(22, static_cast<uint16_t>(str_tbl_pos - 16));
    set32(28, static_cast<uint32_t>(buf.size()));

    std::memcpy(buf.data() + 32, "Ounc", 4);
    set32(36, n);
    set64(40, 0x198);

    std::memcpy(buf.data() + static_cast<size_t>(str_tbl_pos - 16), "_STR", 4);
    std::memcpy(buf.data() + static_cast<size_t>(str_tbl_pos), str_tbl.data(), str_tbl.size());
    (void)pad_to_info;

    for (uint32_t i = 0; i < n; ++i) {
        int64_t brti = info_pos + static_cast<int64_t>(i) * (0x2A0 + 8);
        set64(0x198 + 8 * i, brti);
        std::memcpy(buf.data() + static_cast<size_t>(brti), "BRTI", 4);
        size_t t = static_cast<size_t>(brti + 16);
        set16(t + 6, 1);  // num_mips
        set16(t + 8, 1);  // num_samples
        set32(t + 12, 0x2001);
        set32(t + 20, 64);
        set32(t + 24, 64);
        set32(t + 28, 1);
        set32(t + 32, 1);
        set32(t + 64, static_cast<uint32_t>(pixel_payload.size()));
        set32(t + 68, 512);
        set64(t + 80, str_pos[i]);
        int64_t ptrs = static_cast<int64_t>(t) + 0x290;
        set64(t + 96, ptrs);
        int64_t pix_off = data_pos + static_cast<int64_t>(i) * static_cast<int64_t>(pixel_payload.size());
        set64(static_cast<size_t>(ptrs), pix_off);
        std::memcpy(buf.data() + static_cast<size_t>(pix_off), pixel_payload.data(), pixel_payload.size());
    }
    return buf;
}

static void test_bntx_rename_and_vfs_aliases() {
    std::vector<uint8_t> payload(512);
    for (size_t i = 0; i < payload.size(); ++i) payload[i] = static_cast<uint8_t>((i * 37) & 0xFF);

    // 1. Standalone raw BNTX: wildcard rename (same length and longer name)
    std::vector<uint8_t> raw_bntx = make_minimal_bntx({"tex0"}, payload);
    std::vector<uint8_t> out_same, out_long;
    std::string err;
    CHECK(rename_bntx_textures(raw_bntx, {{"*", "tex1"}}, out_same, &err));
    std::vector<std::string> names;
    CHECK(list_bntx_textures(out_same, names, &err) && names.size() == 1 && names[0] == "tex1");

    CHECK(rename_bntx_textures(raw_bntx, {{"*", "long_texture_name_01"}}, out_long, &err));
    CHECK(list_bntx_textures(out_long, names, &err) && names.size() == 1 && names[0] == "long_texture_name_01");

    // 2. Zstd-compressed standalone .bntx.zst preserves zstd framing
    std::vector<uint8_t> zst_bntx, out_zst;
    CHECK(zstd_compress(raw_bntx.data(), raw_bntx.size(), zst_bntx, 3, &err));
    CHECK(rename_bntx_textures(zst_bntx, {{"*", "tex2"}}, out_zst, &err));
    CHECK(out_zst.size() >= 4 && out_zst[0] == 0x28 && out_zst[1] == 0xB5 && out_zst[2] == 0x2F && out_zst[3] == 0xFD);
    CHECK(list_bntx_textures(out_zst, names, &err) && names.size() == 1 && names[0] == "tex2");

    // 3. Multi-texture BNTX selective rename + duplicate collision rejection
    std::vector<uint8_t> multi = make_minimal_bntx({"tex_a", "tex_b"}, payload);
    std::vector<uint8_t> multi_out;
    CHECK(rename_bntx_textures(multi, {{"tex_a", "tex_x"}}, multi_out, &err));
    CHECK(list_bntx_textures(multi_out, names, &err) && names.size() == 2 && names[0] == "tex_x" && names[1] == "tex_b");
    CHECK(!rename_bntx_textures(multi, {{"tex_a", "tex_b"}}, multi_out, &err));

    // 4. VFS overlay plan + synthesize for file_aliases and bntx_aliases
    const std::string mod_json = R"({
        "id": "alias_test",
        "enabled": true,
        "file_aliases": {
            "Audio/B.opus": "/Audio/A.opus"
        },
        "bntx_aliases": {
            "/Textures/tex1.bntx.zst": {
                "source": "/Textures/tex0.bntx.zst",
                "rename_texture": "tex1"
            }
        }
    })";
    std::map<std::string, std::vector<uint8_t>> host_files;
    host_files["/mod/GameData/Classes/alias_test.json"].assign(mod_json.begin(), mod_json.end());
    std::map<std::string, std::vector<HostDirEntry>> host_dirs;
    host_dirs["/mod/GameData/Classes"] = {{"alias_test.json", false}};

    HostFs fs;
    fs.read_file = [&](const std::string& p, std::vector<uint8_t>& out) {
        auto it = host_files.find(p);
        if (it == host_files.end()) return false;
        out = it->second;
        return true;
    };
    fs.list_dir = [&](const std::string& d, std::vector<HostDirEntry>& out) {
        auto it = host_dirs.find(d);
        if (it == host_dirs.end()) return false;
        out = it->second;
        return true;
    };

    VfsOverlayPlan plan;
    CHECK(plan_vfs_overlays({"/mod"}, fs, plan, &err));
    CHECK(plan.targets("/Audio/B.opus"));
    CHECK(plan.targets("/Textures/tex1.bntx.zst"));

    const std::vector<uint8_t> opus_bytes = {1, 2, 3, 4, 5, 6, 7, 8};
    auto read_base = [&](const std::string& vp, std::vector<uint8_t>& out) {
        if (vp == "/Audio/A.opus") {
            out = opus_bytes;
            return true;
        }
        if (vp == "/Textures/tex0.bntx.zst") {
            out = zst_bntx;
            return true;
        }
        return false;
    };

    std::vector<uint8_t> synth_opus, synth_bntx;
    CHECK(synthesize_vfs_file(plan, "/Audio/B.opus", read_base, synth_opus, &err));
    CHECK(synth_opus == opus_bytes);
    CHECK(synthesize_vfs_file(plan, "/Textures/tex1.bntx.zst", read_base, synth_bntx, &err));
    CHECK(list_bntx_textures(synth_bntx, names, &err) && names.size() == 1 && names[0] == "tex1");
}

void test_voice_index_patches() {
    auto encode_index = [](const std::vector<std::tuple<std::string, std::string, uint16_t>>& recs) {
        std::vector<uint8_t> out;
        out.push_back(0x01);
        for (const auto& [name, path, ch] : recs) {
            for (unsigned char c : name) out.push_back(static_cast<uint8_t>(c ^ 0xFFu));
            out.push_back(0x00);
            for (unsigned char c : path) out.push_back(static_cast<uint8_t>(c ^ 0xFFu));
            out.push_back(0x00);
            out.push_back(static_cast<uint8_t>(ch & 0xFFu));
            out.push_back(static_cast<uint8_t>((ch >> 8) & 0xFFu));
        }
        out.insert(out.end(), {0, 0, 0, 0});
        return out;
    };

    const std::vector<uint8_t> base_idx = encode_index({
        {"V_JP_AV_Donor_00", "stream/V_JP/Donor_00.opus", 1},
        {"V_JP_AV_Other_00", "stream/V_JP/Other_00.opus", 2},
    });

    const std::string mod1_json = R"({
        "id": "voice_mod_a",
        "enabled": true,
        "voice_index_patches": {
            "/Sound/V_JP.bin": {
                "after": "_Donor_",
                "entries": [
                    ["V_JP_AV_A_00", "stream/V_JP/A_00.opus", 1],
                    {"name": "V_JP_AV_A_01", "path": "stream/V_JP/A_01.opus", "channels": 2},
                    ["V_JP_AV_Donor_00", "stream/V_JP/Dup.opus", 1]
                ]
            }
        }
    })";
    const std::string mod2_json = R"({
        "id": "voice_mod_b",
        "enabled": true,
        "voice_index_patches": {
            "Sound/V_JP.bin": [
                ["V_JP_AV_B_00", "stream/V_JP/B_00.opus"],
                ["V_JP_AV_A_00", "stream/V_JP/DupFromA.opus", 1]
            ]
        }
    })";

    std::map<std::string, std::vector<uint8_t>> host_files;
    host_files["/m1/GameData/Classes/voice_mod_a.json"].assign(mod1_json.begin(), mod1_json.end());
    host_files["/m2/GameData/Classes/voice_mod_b.json"].assign(mod2_json.begin(), mod2_json.end());
    std::map<std::string, std::vector<HostDirEntry>> host_dirs;
    host_dirs["/m1/GameData/Classes"] = {{"voice_mod_a.json", false}};
    host_dirs["/m2/GameData/Classes"] = {{"voice_mod_b.json", false}};

    HostFs fs;
    fs.read_file = [&](const std::string& p, std::vector<uint8_t>& out) {
        auto it = host_files.find(p);
        if (it == host_files.end()) return false;
        out = it->second;
        return true;
    };
    fs.list_dir = [&](const std::string& d, std::vector<HostDirEntry>& out) {
        auto it = host_dirs.find(d);
        if (it == host_dirs.end()) return false;
        out = it->second;
        return true;
    };

    VfsOverlayPlan plan;
    std::string err;
    CHECK(plan_vfs_overlays({"/m1", "/m2"}, fs, plan, &err));
    CHECK(plan.targets("/Sound/V_JP.bin"));

    auto read_base = [&](const std::string& vp, std::vector<uint8_t>& out) {
        if (vp == "/Sound/V_JP.bin") {
            out = base_idx;
            return true;
        }
        return false;
    };

    std::vector<uint8_t> synth;
    CHECK(synthesize_vfs_file(plan, "/Sound/V_JP.bin", read_base, synth, &err));

    const std::vector<uint8_t> expected = encode_index({
        {"V_JP_AV_Donor_00", "stream/V_JP/Donor_00.opus", 1},
        {"V_JP_AV_A_00", "stream/V_JP/A_00.opus", 1},
        {"V_JP_AV_A_01", "stream/V_JP/A_01.opus", 2},
        {"V_JP_AV_Other_00", "stream/V_JP/Other_00.opus", 2},
        {"V_JP_AV_B_00", "stream/V_JP/B_00.opus", 1},
    });
    CHECK(synth == expected);
}

void test_zstd_deltas() {
    // 128 KiB pseudo-random shared base + modified target (only 1 KiB changed)
    std::vector<uint8_t> base_raw(128 * 1024);
    uint32_t rng = 0x12345678u;
    for (auto& b : base_raw) {
        rng = rng * 1664525u + 1013904223u;
        b = static_cast<uint8_t>(rng >> 24);
    }
    std::vector<uint8_t> target_raw = base_raw;
    for (size_t i = 0; i < 1024; ++i) target_raw[4096 + i] ^= 0x5Au;

    std::string err;
    std::vector<uint8_t> base_zst, target_zst, delta;
    CHECK(zstd_compress(base_raw.data(), base_raw.size(), base_zst, 3, &err));
    CHECK(zstd_compress(target_raw.data(), target_raw.size(), target_zst, 3, &err));
    CHECK(zstd_compress_with_prefix(target_raw.data(), target_raw.size(), base_raw.data(), base_raw.size(), delta, 3,
                                    &err));
    CHECK(delta.size() < target_zst.size() / 4);

    std::vector<uint8_t> restored;
    CHECK(zstd_decompress_with_prefix(delta.data(), delta.size(), base_raw.data(), base_raw.size(), restored, &err));
    CHECK(restored == target_raw);

    // VFS overlay end-to-end: .bfres.zst target (recompress_zst default true) + .bin target (default false)
    const std::string mod_json = R"({
        "id": "delta_test",
        "enabled": true,
        "zstd_deltas": {
            "/Map/B/Terrain.bfres.zst": {
                "base": "/Map/A/Terrain.bfres.zst",
                "delta": "/Map/B/Terrain.bfres.zstd_delta"
            },
            "/Data/B.bin": {
                "base": "/Data/A.bin",
                "delta": "/Data/B.bin.zstd_delta"
            }
        }
    })";
    std::map<std::string, std::vector<uint8_t>> host_files;
    host_files["/m/GameData/Classes/delta_test.json"].assign(mod_json.begin(), mod_json.end());
    std::map<std::string, std::vector<HostDirEntry>> host_dirs;
    host_dirs["/m/GameData/Classes"] = {{"delta_test.json", false}};

    HostFs fs;
    fs.read_file = [&](const std::string& p, std::vector<uint8_t>& out) {
        auto it = host_files.find(p);
        if (it == host_files.end()) return false;
        out = it->second;
        return true;
    };
    fs.list_dir = [&](const std::string& d, std::vector<HostDirEntry>& out) {
        auto it = host_dirs.find(d);
        if (it == host_dirs.end()) return false;
        out = it->second;
        return true;
    };

    VfsOverlayPlan plan;
    CHECK(plan_vfs_overlays({"/m"}, fs, plan, &err));
    CHECK(plan.targets("/Map/B/Terrain.bfres.zst"));
    CHECK(plan.targets("/Data/B.bin"));
    // The PC DLL must collect these before the targets are built.
    CHECK(plan.source_paths == (std::set<std::string>{"/Data/A.bin", "/Map/A/Terrain.bfres.zst"}));

    auto read_base = [&](const std::string& vp, std::vector<uint8_t>& out) {
        if (vp == "/Map/A/Terrain.bfres.zst") { out = base_zst; return true; }
        if (vp == "/Map/B/Terrain.bfres.zstd_delta") { out = delta; return true; }
        if (vp == "/Data/A.bin") { out = base_raw; return true; }
        if (vp == "/Data/B.bin.zstd_delta") { out = delta; return true; }
        return false;
    };

    std::vector<uint8_t> synth_zst, synth_unpacked, synth_bin;
    CHECK(synthesize_vfs_file(plan, "/Map/B/Terrain.bfres.zst", read_base, synth_zst, &err));
    CHECK(synth_zst.size() >= 4 && synth_zst[0] == 0x28 && synth_zst[1] == 0xB5 && synth_zst[2] == 0x2F &&
          synth_zst[3] == 0xFD);
    CHECK(zstd_decompress(synth_zst.data(), synth_zst.size(), synth_unpacked, &err));
    CHECK(synth_unpacked == target_raw);

    CHECK(synthesize_vfs_file(plan, "/Data/B.bin", read_base, synth_bin, &err));
    CHECK(synth_bin == target_raw);
}

static void test_reliance_pair_indices() {
    uint32_t code[] = {1, 2, 3, 4};
    const uintptr_t base = reinterpret_cast<uintptr_t>(code);
    const RelianceLoad sites[] = {{0, 1}, {4, 2}, {8, 3}, {12, 4}};
    auto readable = [](uintptr_t, size_t) { return true; };
    CHECK(unsigned_reliance_loads(base, sites, readable));
    CHECK(!unsigned_reliance_loads(0, sites, readable));
    CHECK(!unsigned_reliance_loads(base, sites, [=](uintptr_t addr, size_t) { return addr != base + 8; }));
    for (auto& word : code) {
        ++word;
        CHECK(!unsigned_reliance_loads(base, sites, readable));
        --word;
    }

    // A site list without @nsobid: the version is told by the code, patched (LDRH) or not (LDRSH)
    using fefw_foundation::identify_build;
    const fefw_foundation::RelianceProfile profiles[] = {
        {"old", {{0, 0x794012a8}, {4, 0x794012a8}, {8, 0x79401028}, {12, 0x79401028}}},
        {"new", {{4, 0x794012a8}, {8, 0x794012a8}, {12, 0x79401028}, {16, 0x79401028}}}};
    uint32_t game[] = {0, 0x79c012a8, 0x79c012a8, 0x79c01028, 0x79c01028};
    const uintptr_t main_base = reinterpret_cast<uintptr_t>(game);
    auto identified = [&](auto can_read) {
        const char* id = identify_build(main_base, profiles, can_read);
        return std::string(id ? id : "");
    };
    CHECK(identified(readable) == "new");
    for (auto& word : game) word &= ~(1u << 23);
    CHECK(identified(readable) == "new");
    CHECK(identified([=](uintptr_t addr, size_t) { return addr != main_base + 8; }).empty());
    game[4] = 0;
    CHECK(identified(readable).empty());
    CHECK(identify_build(0, profiles, readable) == nullptr);

    const std::string path = "/GameData/Reliance.bin";
    std::string manifest = R"({"id":"support","table_patches":{"/GameData/Reliance.bin":[
        {"op":"APPEND_ROW","sheet":0,"key":"RID_New","clone_from":"UID_A","columns":{"0":"RID_New"}}
    ]}})";
    HostFs fs;
    fs.list_dir = [](const std::string& dir, std::vector<HostDirEntry>& out) {
        if (dir != "/m/GameData/Classes") return false;
        out = {{"support.json", false}};
        return true;
    };
    fs.read_file = [&](const std::string& p, std::vector<uint8_t>& out) {
        if (p != "/m/GameData/Classes/support.json") return false;
        out.assign(manifest.begin(), manifest.end());
        return true;
    };
    auto table = [](size_t rows) {
        GameTable t = make_table();
        while (t.rows.size() < rows) {
            TableRow r = t.rows[0];
            r.index = static_cast<int>(t.rows.size());
            r.key = "RID_" + std::to_string(r.index);
            r.values[0] = TableValue::make_string(r.key);
            t.rows.push_back(std::move(r));
        }
        return t;
    };
    VfsOverlayPlan plan;
    CHECK(plan_vfs_overlays({"/m"}, fs, plan));
    std::vector<uint8_t> input, out;
    auto read = [&](const std::string&, std::vector<uint8_t>& dst) { dst = input; return true; };
    std::string err;
    for (size_t total : {256, 257, 327, 362, 363}) {
        input = GameTable::write_sheets({table(total - 1)});
        CHECK(synthesize_vfs_file(plan, path, read, out, &err) == (total <= 256));
        if (total > 256) CHECK(out.empty() && err.find("256") != std::string::npos);
        CHECK(synthesize_vfs_file(plan, path, read, out, &err, nullptr, 0, true) == (total <= 362));
        if (total <= 362) {
            std::vector<GameTable> sheets;
            CHECK(GameTable::read_sheets(out, sheets, true));
            CHECK(!sheets.empty() && sheets[0].rows.size() == total && sheets[0].rows.back().key == "RID_New");
        } else {
            CHECK(out.empty() && err.find("362") != std::string::npos);
        }
    }

    manifest = R"({"id":"alias","file_aliases":{"/GameData/Reliance.bin":"/GameData/Other.bin"}})";
    VfsOverlayPlan alias;
    CHECK(plan_vfs_overlays({"/m"}, fs, alias));
    GameTable other = table(400);
    other.name = "Other";
    input = GameTable::write_sheets({make_table(), other});
    CHECK(synthesize_vfs_file(alias, path, read, out) && out == input);
    input = GameTable::write_sheets({other});
    CHECK(!synthesize_vfs_file(alias, path, read, out, nullptr, nullptr, 0, true) && out.empty());
    input.clear();
    CHECK(!synthesize_vfs_file(alias, path, read, out));
}

static void test_skill_row_range_notes() {
    std::vector<uint8_t> base_skill = GameTable::write_sheets({make_table()});

    const std::string m_a = R"({
      "id": "mod_a",
      "table_patches": {
        "/GameData/Skill.bin": [
          {"op": "APPEND_ROW", "sheet": 0, "key": "SID_A1", "clone_from_where": {"column": 0, "equals": "UID_A"}, "columns": {"0": "SID_A1"}},
          {"op": "APPEND_ROW", "sheet": 0, "key": "SID_A2", "clone_from_where": {"column": 0, "equals": "UID_B"}, "columns": {"0": "SID_A2"}}
        ]
      }
    })";
    const std::string m_b = R"({
      "id": "mod_b",
      "table_patches": {
        "/GameData/Skill.bin": [
          {"op": "APPEND_ROW", "sheet": 0, "key": "SID_B1", "clone_from_where": {"column": 0, "equals": "UID_A"}, "columns": {"0": "SID_B1"}}
        ]
      }
    })";

    std::map<std::string, std::string> files = {
        {"/m/GameData/Classes/a.json", m_a},
        {"/m/GameData/Classes/b.json", m_b},
    };
    HostFs fs;
    fs.read_file = [&](const std::string& p, std::vector<uint8_t>& out) {
        auto it = files.find(p);
        if (it == files.end()) return false;
        out.assign(it->second.begin(), it->second.end());
        return true;
    };
    fs.list_dir = [&](const std::string& dir, std::vector<HostDirEntry>& out) {
        if (dir == "/m/GameData/Classes") {
            out = {{"a.json", false}, {"b.json", false}};
            return true;
        }
        return false;
    };

    VfsOverlayPlan plan;
    std::string err;
    CHECK(plan_vfs_overlays({"/m"}, fs, plan, &err));
    CHECK(plan.targets("/GameData/Skill.bin"));

    auto read_base = [&](const std::string& vp, std::vector<uint8_t>& out) {
        if (vp == "/GameData/Skill.bin") { out = base_skill; return true; }
        return false;
    };

    std::vector<uint8_t> synth;
    std::vector<std::string> notes;
    CHECK(synthesize_vfs_file(plan, "/GameData/Skill.bin", read_base, synth, &err, &notes));
    CHECK(notes.size() == 3);
    if (notes.size() == 3) {
        CHECK(notes[0] == "Skill.bin rows: base=2 -> total=5 (+3)");
        CHECK(notes[1] == "  Skill.bin [+2] rows [2..3] <- mod_a");
        CHECK(notes[2] == "  Skill.bin [+1] rows [4..4] <- mod_b");
    }

    // Regression: >4096 rows respect active skill_row_limit (no false [WARN] when widened or unprobed).
    GameTable big = make_table();
    big.rows.reserve(4096);
    while (big.rows.size() < 4096) {
        TableRow r = big.rows[0];
        r.index = static_cast<int>(big.rows.size());
        r.key = "UID_" + std::to_string(big.rows.size());
        r.values[0] = TableValue::make_string(r.key);
        big.rows.push_back(std::move(r));
    }
    std::vector<uint8_t> big_skill = GameTable::write_sheets({big});
    auto read_big = [&](const std::string& vp, std::vector<uint8_t>& out) {
        if (vp == "/GameData/Skill.bin") { out = big_skill; return true; }
        return false;
    };

    // 1) Unprobed (limit=0): informational note only, no [WARN].
    notes.clear();
    CHECK(synthesize_vfs_file(plan, "/GameData/Skill.bin", read_big, synth, &err, &notes, 0));
    CHECK(notes.size() == 4);
    if (notes.size() == 4) {
        CHECK(notes[3].find("[WARN]") == std::string::npos);
        CHECK(notes[3].find("exceed vanilla 12-bit limit (4096)") != std::string::npos);
    }

    // 2) Active 15-bit widened limit (32768): informational confirmation, no [WARN].
    notes.clear();
    CHECK(synthesize_vfs_file(plan, "/GameData/Skill.bin", read_big, synth, &err, &notes, 32768));
    CHECK(notes.size() == 4);
    if (notes.size() == 4) {
        CHECK(notes[3].find("[WARN]") == std::string::npos);
        CHECK(notes[3].find("within active widened skill-index limit (32768)") != std::string::npos);
    }

    // 3) Confirmed 12-bit limit (4096): real [WARN] emitted.
    notes.clear();
    CHECK(synthesize_vfs_file(plan, "/GameData/Skill.bin", read_big, synth, &err, &notes, 4096));
    CHECK(notes.size() == 4);
    if (notes.size() == 4) {
        CHECK(notes[3].find("[WARN]") == 0);
        CHECK(notes[3].find("exceed active skill-index limit (4096)") != std::string::npos);
    }
}

static void test_table_ignores_bogus_sheet_root_in_data_row() {
    // Regression: a keyed data row whose non-relocated scalar fields at +32/+40 happen to point
    // at bytes mimicking a sheet info block ([+16]=record_size>0, [+20]=fields=0, [+24]=fields_ptr==rows_ptr)
    // must NOT be mistaken for a sheet root by GameTable::load_sheets().
    GameTable t;
    t.name = "AssetLike";
    t.version = 0x0000000120251201ull;
    t.row_size = 64;

    TableField f0; f0.name = "A"; f0.type_name = "s64"; f0.size = 8; f0.offset = 32;
    TableField f1; f1.name = "B"; f1.type_name = "s64"; f1.size = 8; f1.offset = 40;
    TableField f2; f2.name = "C"; f2.type_name = "s32"; f2.size = 4; f2.offset = 48;
    TableField f3; f3.name = "D"; f3.type_name = "s32"; f3.size = 4; f3.offset = 52;
    TableField f4; f4.name = "E"; f4.type_name = "s64"; f4.size = 8; f4.offset = 56;
    t.fields = {f0, f1, f2, f3, f4};

    // Row 0 sits at body offset = 5 descriptors * 32 = 160; its payload at +32 sits at body offset 192.
    // Its payload lays out: [+0..15]=0, [+16]=64 (record_size), [+20]=0 (fields), [+24]=0 (fields_ptr).
    TableRow bait;
    bait.key = "ROW_INFO_BAIT";
    bait.header_index = 0;
    bait.line = 1;
    bait.values = {TableValue::make_int(0), TableValue::make_int(0), TableValue::make_int(64),
                   TableValue::make_int(0), TableValue::make_int(0)};

    // Row 1 is indexed, has u64(+0)==0, non-relocated scalar +32 == 192 (points to bait+32), +40 == 0 (rows_ptr).
    TableRow trap;
    trap.key = "ROW_BOGUS_ROOT";
    trap.header_index = 1;
    trap.line = 2;
    trap.values = {TableValue::make_int(192), TableValue::make_int(0), TableValue::make_int(0),
                   TableValue::make_int(0), TableValue::make_int(0)};

    t.rows = {bait, trap};

    std::vector<uint8_t> bytes = GameTable::write_sheets({t});
    std::vector<GameTable> loaded;
    std::string err;
    CHECK(GameTable::read_sheets(bytes, loaded, true, &err));
    CHECK(loaded.size() == 1);
    if (loaded.size() == 1) {
        CHECK(loaded[0].name == "AssetLike");
        CHECK(loaded[0].rows.size() == 2);
        CHECK(loaded[0].rows[1].key == "ROW_BOGUS_ROOT");
    }
}

static void test_bntx_padded_string_table_fallback() {
    // Regression: if a third-party patcher places a texture's name string past alignment padding
    // outside the sequential str_count walk, parse_bntx_raw() must still resolve it by name_addr.
    std::vector<uint8_t> payload(64, 0x5A);
    std::vector<uint8_t> bntx = make_minimal_bntx({"tex_a", "tex_b"}, payload);

    // Append a valid length-prefixed NUL-terminated string after padding at the end of the BNTX.
    const std::string extra = "tex_padded";
    bntx.resize((bntx.size() + 7) & ~size_t(7), 0);
    const int64_t new_name_pos = static_cast<int64_t>(bntx.size());
    const uint16_t slen = static_cast<uint16_t>(extra.size());
    bntx.push_back(static_cast<uint8_t>(slen & 0xFF));
    bntx.push_back(static_cast<uint8_t>(slen >> 8));
    bntx.insert(bntx.end(), extra.begin(), extra.end());
    bntx.push_back(0);

    // Redirect texture[1]'s BRTI name_addr (+16+80) to new_name_pos.
    int64_t info_ptrs_addr = 0;
    std::memcpy(&info_ptrs_addr, bntx.data() + 40, 8);
    int64_t brti1_pos = 0;
    std::memcpy(&brti1_pos, bntx.data() + info_ptrs_addr + 8, 8);
    std::memcpy(bntx.data() + brti1_pos + 16 + 80, &new_name_pos, 8);

    std::vector<std::string> names;
    std::string err;
    CHECK(list_bntx_textures(bntx, names, &err));
    CHECK(names.size() == 2 && names[0] == "tex_a" && names[1] == "tex_padded");

    std::vector<uint8_t> renamed;
    CHECK(rename_bntx_textures(bntx, {{"tex_padded", "tex_ok"}}, renamed, &err));
    CHECK(list_bntx_textures(renamed, names, &err));
    CHECK(names.size() == 2 && names[0] == "tex_a" && names[1] == "tex_ok");
}

static void test_validate_vfs_path() {
    CHECK(validate_vfs_path("/"));
    CHECK(validate_vfs_path("/fefw/scripts"));
    CHECK(validate_vfs_path("/fefw/scripts/my_mod/main.lua"));
    CHECK(validate_vfs_path("/a.b/c-d_e.txt"));
    CHECK(validate_vfs_path("/foo/"));

    CHECK(!validate_vfs_path(nullptr));
    CHECK(!validate_vfs_path(""));
    CHECK(!validate_vfs_path("fefw/scripts"));
    CHECK(!validate_vfs_path("save:/foo"));
    CHECK(!validate_vfs_path("/C:/Windows"));
    CHECK(!validate_vfs_path("/fefw/../secret"));
    CHECK(!validate_vfs_path("/a..b"));
    CHECK(!validate_vfs_path("/fefw\\scripts"));
    CHECK(!validate_vfs_path("/fefw\nscripts"));
    CHECK(!validate_vfs_path("/fefw\x01/a"));
    CHECK(!validate_vfs_path("/fefw\x7f/a"));

    std::string too_long(512, 'a');
    too_long[0] = '/';
    CHECK(!validate_vfs_path(too_long.c_str()));
}

static void test_blob_store() {
    CHECK(validate_blob_name("plugin_cfg.json"));
    CHECK(validate_blob_name("a"));
    CHECK(validate_blob_name("a-b_0.9"));
    CHECK(validate_blob_name(std::string(47, 'x').c_str()));

    CHECK(!validate_blob_name(nullptr));
    CHECK(!validate_blob_name(""));
    CHECK(!validate_blob_name("."));
    CHECK(!validate_blob_name(".."));
    CHECK(!validate_blob_name("a..b"));
    CHECK(!validate_blob_name("Upper.json"));
    CHECK(!validate_blob_name("dir/file.bin"));
    CHECK(!validate_blob_name("save:file"));
    CHECK(!validate_blob_name("has space"));
    CHECK(!validate_blob_name(std::string(48, 'x').c_str()));

    BlobStore store;
    CHECK(store.register_blob(nullptr, 16) == 0);
    CHECK(store.register_blob("bad..name", 16) == 0);
    CHECK(store.register_blob("slot_a.bin", 0) == 0);
    CHECK(store.register_blob("slot_a.bin", BlobStore::kMaxBlobBytes + 1) == 0);

    CHECK(store.register_blob("slot_a.bin", 16) == 1);
    CHECK(store.register_blob("slot_a.bin", 16) == 1);  // same size ok
    CHECK(store.register_blob("slot_a.bin", 8) == 1);   // smaller request fits existing slot
    CHECK(store.register_blob("slot_a.bin", 32) == 0);  // larger request rejected
    CHECK(store.register_blob("slot_b.bin", 8) == 1);
    CHECK(store.register_blob("slot_c.bin", 16) == 1);
    CHECK(store.register_blob("slot_d.bin", 16) == 1);
    CHECK(store.register_blob("slot_e.bin", 16) == 0);  // kMaxBlobs == 4 cap
    CHECK(store.count() == 4);

    // Unregistered / not ready checks
    size_t sz = 999;
    char buf[32]{};
    CHECK(store.read_blob("missing.bin", buf, sizeof(buf), &sz) == -1);
    CHECK(store.read_blob("slot_a.bin", buf, sizeof(buf), &sz) == FEFW_SETTINGS_NOT_READY);
    CHECK(store.read_blob("slot_b.bin", nullptr, 0, &sz) == FEFW_SETTINGS_NOT_READY);

    // Independent per-slot loaded flags: marking slot 0 loaded leaves slot 1 NOT_READY
    store.mark_loaded(0, nullptr, 0);
    CHECK(store.read_blob("slot_a.bin", nullptr, 0, &sz) == 0 && sz == 0);
    CHECK(store.read_blob("slot_a.bin", buf, sizeof(buf), &sz) == 0 && sz == 0);
    CHECK(store.read_blob("slot_b.bin", buf, sizeof(buf), &sz) == FEFW_SETTINGS_NOT_READY);

    // Load slot 1 with data exceeding max_bytes (8) -> truncated to 8
    store.mark_loaded(1, "0123456789", 10);
    CHECK(store.read_blob("slot_b.bin", nullptr, 0, &sz) == 0 && sz == 8);
    CHECK(store.read_blob("slot_b.bin", buf, 4, &sz) == -1 && sz == 8);  // cap < size reports required size
    CHECK(store.read_blob("slot_b.bin", buf, 8, &sz) == 0 && sz == 8 && std::memcmp(buf, "01234567", 8) == 0);

    // Write validation + update
    CHECK(store.write_blob("missing.bin", "hi", 2) == -1);
    CHECK(store.write_blob("slot_b.bin", "123456789", 9) == -1);  // exceeds max_bytes
    CHECK(store.write_blob("slot_b.bin", nullptr, 3) == -1);
    store.slot(1)->failures = 2;
    CHECK(store.write_blob("slot_b.bin", "abc", 3) == 0);
    CHECK(store.slot(1)->dirty == true && store.slot(1)->failures == 0);
    CHECK(store.read_blob("slot_b.bin", buf, sizeof(buf), &sz) == 0 && sz == 3 && std::memcmp(buf, "abc", 3) == 0);
    CHECK(store.write_blob("slot_b.bin", nullptr, 0) == 0);  // zero-length clear allowed
    CHECK(store.read_blob("slot_b.bin", buf, sizeof(buf), &sz) == 0 && sz == 0);

    // Write-before-load preservation: dirty in-memory write must survive subsequent mark_loaded
    CHECK(store.write_blob("slot_c.bin", "fresh", 5) == 0);
    CHECK(store.slot(2)->dirty == true && store.slot(2)->loaded == false);
    store.mark_loaded(2, "stale", 5);
    CHECK(store.slot(2)->loaded == true && store.slot(2)->dirty == true);
    CHECK(store.read_blob("slot_c.bin", buf, sizeof(buf), &sz) == 0 && sz == 5 && std::memcmp(buf, "fresh", 5) == 0);

    store.reset();
    CHECK(store.count() == 0);
}

static void test_ready_registry() {
    ReadyRegistry reg;
    CHECK(!reg.has_fired());
    CHECK(reg.count() == 0);
    CHECK(reg.register_callback(0, nullptr, nullptr) == 0);

    struct Ctx {
        std::vector<std::string>* log;
        const char* tag;
        ReadyRegistry* reg;
        int* reentrant_rc;
    };
    std::vector<std::string> log;
    int reentrant_rc = -1;
    auto cb = [](void* u) {
        auto* c = static_cast<Ctx*>(u);
        c->log->push_back(c->tag);
        if (c->reentrant_rc) {
            *c->reentrant_rc = c->reg->register_callback(0, [](void*) {}, nullptr);
        }
    };

    Ctx c1{&log, "c1", &reg, nullptr};
    Ctx a1{&log, "a1", &reg, &reentrant_rc};
    Ctx b1{&log, "b1", &reg, nullptr};
    Ctx a2{&log, "a2", &reg, nullptr};
    Ctx b2{&log, "b2", &reg, nullptr};

    CHECK(reg.register_callback(10, cb, &c1) == 1);
    CHECK(reg.register_callback(-10, cb, &a1) == 1);
    CHECK(reg.register_callback(0, cb, &b1) == 1);
    CHECK(reg.register_callback(-10, cb, &a2) == 1);
    CHECK(reg.register_callback(0, cb, &b2) == 1);
    CHECK(reg.count() == 5);

    CHECK(reg.fire_once() == true);
    CHECK(reg.has_fired());
    CHECK(reentrant_rc == 0);
    CHECK(log.size() == 5);
    if (log.size() == 5) {
        CHECK(log[0] == "a1");
        CHECK(log[1] == "a2");
        CHECK(log[2] == "b1");
        CHECK(log[3] == "b2");
        CHECK(log[4] == "c1");
    }

    // Second fire is a no-op; late registrations fail.
    CHECK(reg.fire_once() == false);
    CHECK(log.size() == 5);
    CHECK(reg.register_callback(0, cb, &b1) == 0);

    // Capacity boundary: exactly kMaxReadyCallbacks allowed.
    ReadyRegistry full;
    for (int i = 0; i < ReadyRegistry::kMaxReadyCallbacks; ++i) {
        CHECK(full.register_callback(i, [](void*) {}, nullptr) == 1);
    }
    CHECK(full.register_callback(99, [](void*) {}, nullptr) == 0);
}

static void test_menu_host_live_rows_and_api_layout() {
    // Verify FefwApi v3 append-only contract
    CHECK(FEFW_PLUGIN_API_VERSION == 3u);
    CHECK(offsetof(FefwApi, vfs_list_dir) > offsetof(FefwApi, get_service));
    CHECK(offsetof(FefwApi, vfs_read_file) > offsetof(FefwApi, vfs_list_dir));
    CHECK(offsetof(FefwApi, blob_register) > offsetof(FefwApi, vfs_read_file));
    CHECK(offsetof(FefwApi, blob_read) > offsetof(FefwApi, blob_register));
    CHECK(offsetof(FefwApi, blob_write) > offsetof(FefwApi, blob_read));
    CHECK(offsetof(FefwApi, register_plugins_ready_callback) > offsetof(FefwApi, blob_write));
    CHECK(offsetof(FefwApi, host_realloc) > offsetof(FefwApi, register_plugins_ready_callback));
    CHECK(offsetof(FefwApi, menu_is_open) > offsetof(FefwApi, host_realloc));
    CHECK(offsetof(FefwApi, register_mid_hook_ordered) > offsetof(FefwApi, menu_is_open));

    FakeGameEnv env;
    g_fake_env = &env;
    env.fake_heap = reinterpret_cast<void*>(0x1234);
    env.fake_heap_ptr = &env.fake_heap;
    uintptr_t base = reinterpret_cast<uintptr_t>(env.mem);
    *reinterpret_cast<void**>(env.mem + 0x200) = env.fake_heap_ptr;
    uint64_t* fake_vt_prefix = reinterpret_cast<uint64_t*>(env.mem + 0x300);
    fake_vt_prefix[2] = 0xDEAD0001ull;
    fake_vt_prefix[3] = 0xDEAD0002ull;

    FefwMenuConfig cfg{};
    cfg.ui_heap_got = 0x200;
    cfg.ui_alloc = 0x100;
    cfg.ui_add_item = 0x110;
    cfg.ui_submenu = 0x120;
    cfg.ui_refresh = 0x130;
    cfg.ui_item_vtable = 0x300;
    cfg.ui_item_vtable_bytes = 0x248;
    cfg.vt_text = 0x10;
    cfg.vt_confirm = 0xC8;
    cfg.vt_right = 0x138;
    cfg.vt_left = 0x140;

    MenuPlatform plat{};
    plat.main_base = base;
    plat.call_game = &fake_call_game;
    plat.slot_text = 0xA001;
    plat.slot_confirm = 0xA002;
    plat.slot_left = 0xA003;
    plat.slot_right = 0xA004;
    plat.slot_dtor[0] = 0xA005;
    plat.slot_dtor[1] = 0xA006;

    MenuHost host;
    CHECK(host.init(cfg, plat));
    CHECK(host.live_rows() == 0);

    static const FefwMenuEntry kRootEntry = {
        [](void*, void*) -> const char* { return "RootRow"; },
        [](void*, void*) -> int { return FEFW_MENU_HANDLED; },
        nullptr,
    };
    CHECK(host.register_system_menu_provider(
              [](void* u, void* m) { static_cast<MenuHost*>(u)->add_entry(m, &kRootEntry); }, &host) == 1);

    void* root_menu = reinterpret_cast<void*>(0x6666);
    host.on_system_menu(root_menu);
    CHECK(host.live_rows() == 1);  // menu_is_open() == 1
    host.handle_dtor(env.added[0].second, 1);
    CHECK(host.live_rows() == 0);  // menu_is_open() == 0

    for (auto* p : env.allocated) delete p;
    g_fake_env = nullptr;
}

static void test_ordered_mid_hook_list() {
    OrderedMidHookList list;
    CHECK(list.count() == 0);
    CHECK(list.insert(0, nullptr, nullptr) == 0);
    uint64_t ctx[31]{};
    list.dispatch(ctx);  // empty no-op
    CHECK(ctx[0] == 0);

    struct HookCtx {
        std::vector<std::string>* log;
        const char* tag;
        uint64_t expected_x0;
        uint64_t next_x0;
    };
    std::vector<std::string> log;
    auto cb = [](void* u, uint64_t* regs) {
        auto* c = static_cast<HookCtx*>(u);
        c->log->push_back(c->tag);
        CHECK(regs[0] == c->expected_x0);
        regs[0] = c->next_x0;
    };

    // Expected execution order: early1 (-100), early2 (-100), def1 (0), def2 (0), late (1000)
    HookCtx h_late{&log, "late", 4, 5};
    HookCtx h_def1{&log, "def1", 2, 3};
    HookCtx h_early1{&log, "early1", 0, 1};
    HookCtx h_def2{&log, "def2", 3, 4};
    HookCtx h_early2{&log, "early2", 1, 2};

    CHECK(list.insert(1000, cb, &h_late) == 1);
    CHECK(list.insert(0, cb, &h_def1) == 1);
    CHECK(list.insert(-100, cb, &h_early1) == 1);
    CHECK(list.insert(0, cb, &h_def2) == 1);
    CHECK(list.insert(-100, cb, &h_early2) == 1);
    CHECK(list.count() == 5);

    ctx[0] = 0;
    list.dispatch(ctx);
    CHECK(ctx[0] == 5);
    CHECK(log.size() == 5);
    if (log.size() == 5) {
        CHECK(log[0] == "early1");
        CHECK(log[1] == "early2");
        CHECK(log[2] == "def1");
        CHECK(log[3] == "def2");
        CHECK(log[4] == "late");
    }

    // Verify stored metadata order & seq stability
    const auto* e = list.entries();
    CHECK(e[0].order == -100 && e[1].order == -100 && e[0].seq < e[1].seq);
    CHECK(e[2].order == 0 && e[3].order == 0 && e[2].seq < e[3].seq);
    CHECK(e[4].order == 1000);

    // Clear and test capacity boundary (kMaxCallbacks) + extreme int32 orders
    list.clear();
    CHECK(list.count() == 0);
    auto noop = [](void*, uint64_t*) {};
    CHECK(list.insert(INT32_MAX, noop, nullptr) == 1);
    CHECK(list.insert(INT32_MIN, noop, nullptr) == 1);
    for (int i = 2; i < OrderedMidHookList::kMaxCallbacks; ++i) {
        CHECK(list.insert(OrderedMidHookList::kMaxCallbacks - i, noop, nullptr) == 1);
    }
    CHECK(list.count() == OrderedMidHookList::kMaxCallbacks);
    CHECK(list.insert(0, noop, nullptr) == 0);  // full
    const auto* full_e = list.entries();
    CHECK(full_e[0].order == INT32_MIN);
    CHECK(full_e[OrderedMidHookList::kMaxCallbacks - 1].order == INT32_MAX);
    for (int i = 1; i < OrderedMidHookList::kMaxCallbacks; ++i) {
        CHECK(full_e[i - 1].order <= full_e[i].order);
    }
}

static void test_dynpatch_arm64() {
    using namespace fefw_foundation::dynpatch;

    // 1. PC-relative instruction classifier (all 6 classes + ARMv8.8 BC.cond)
    CHECK(is_pc_relative_insn(0x14000010u));   // b +0x40
    CHECK(is_pc_relative_insn(0x94000010u));   // bl +0x40
    CHECK(is_pc_relative_insn(0x54000040u));   // b.eq +8
    CHECK(is_pc_relative_insn(0x54000050u));   // bc.eq +8 (bit 4 set)
    CHECK(is_pc_relative_insn(0xB4000040u));   // cbz x0, +8
    CHECK(is_pc_relative_insn(0x35000040u));   // cbnz w0, +8
    CHECK(is_pc_relative_insn(0x36000040u));   // tbz w0, #0, +8
    CHECK(is_pc_relative_insn(0xB7000040u));   // tbnz x0, #32, +8
    CHECK(is_pc_relative_insn(0x10000020u));   // adr x0, +4
    CHECK(is_pc_relative_insn(0x90000020u));   // adrp x0, +0x1000
    CHECK(is_pc_relative_insn(0x58000040u));   // ldr x0, literal
    CHECK(is_pc_relative_insn(0x18000040u));   // ldr w0, literal
    CHECK(is_pc_relative_insn(0x98000040u));   // ldrsw x0, literal
    CHECK(is_pc_relative_insn(0xD8000040u));   // prfm literal

    // 2. Exclusive load/store classifier (reject LL/SC, allow LDAR/STLR/CAS/ordinary)
    CHECK(is_exclusive_mem_insn(0xC85F7C01u));  // ldxr x1, [x0]
    CHECK(is_exclusive_mem_insn(0xC85FFC01u));  // ldaxr x1, [x0]
    CHECK(is_exclusive_mem_insn(0xC8027C01u));  // stxr w2, x1, [x0]
    CHECK(is_exclusive_mem_insn(0xC802FC01u));  // stlxr w2, x1, [x0]
    CHECK(is_exclusive_mem_insn(0xC87F0801u));  // ldxp x1, x2, [x0]
    CHECK(is_exclusive_mem_insn(0xC8238801u));  // stlxp w3, x1, x2, [x0]
    CHECK(is_exclusive_mem_insn(0x885F7C01u));  // ldxr w1, [x0]
    CHECK(!is_exclusive_mem_insn(0xC8DFFC01u)); // ldar x1, [x0] (bit 23 == 1)
    CHECK(!is_exclusive_mem_insn(0xC89FFC01u)); // stlr x1, [x0] (bit 23 == 1)
    CHECK(!is_exclusive_mem_insn(0xC8A27C01u)); // cas x2, x1, [x0] (bit 23 == 1)

    // 3. Safe relocatable instructions
    CHECK(!is_unsafe_displaced_insn(0xD503201Fu));  // nop
    CHECK(!is_unsafe_displaced_insn(0xA9BF7BFDu));  // stp x29, x30, [sp, #-0x10]!
    CHECK(!is_unsafe_displaced_insn(0xF9400000u));  // ldr x0, [x0]
    CHECK(!is_unsafe_displaced_insn(0x910003FDu));  // mov x29, sp
    CHECK(is_unsafe_displaced_insn(0x00000000u));   // zero / UDF

    // 4. encode_b boundary tests (+-128 MiB)
    uint32_t insn = 0;
    CHECK(encode_b(0x100000000ull, 0x100000004ull, false, &insn) && insn == 0x14000001u);
    CHECK(encode_b(0x100000000ull, 0x100000004ull, true, &insn) && insn == 0x94000001u);
    CHECK(encode_b(0x100000000ull, 0x100000000ull + 0x07FFFFFCull, false, &insn) && insn == 0x15FFFFFFu);
    CHECK(encode_b(0x100000000ull, 0x100000000ull - 0x08000000ull, false, &insn) && insn == 0x16000000u);
    CHECK(!encode_b(0x100000000ull, 0x100000000ull + 0x08000000ull, false, &insn));  // +128 MiB out of range
    CHECK(!encode_b(0x100000000ull, 0x100000000ull - 0x08000004ull, false, &insn));  // < -128 MiB out of range
    CHECK(!encode_b(0x100000002ull, 0x100000004ull, false, &insn));                  // unaligned src
    CHECK(!encode_b(0x100000000ull, 0x100000006ull, false, &insn));                  // unaligned dst

    // 5. Shared dyn_common_tramp verification (pool 0 base_slot=0 and multi-pool base_slot=kMaxPhysicalStubs)
    std::vector<uint8_t> pool(kPoolSize, 0);
    const uint64_t rx_base = 0x7102000000ull;
    const uint64_t disp_fn = 0x7109876540ull;
    auto rd32 = [&](size_t off) {
        uint32_t w = 0;
        std::memcpy(&w, pool.data() + off, 4);
        return w;
    };
    auto rd64 = [&](size_t off) {
        uint64_t v = 0;
        std::memcpy(&v, pool.data() + off, 8);
        return v;
    };

    const uint32_t test_base_slots[] = {0u, static_cast<uint32_t>(kMaxPhysicalStubs), 0x123456u};
    for (uint32_t base_slot : test_base_slots) {
        size_t tramp_sz = emit_dyn_common_tramp(pool.data(), rx_base, disp_fn, base_slot);
        CHECK(tramp_sz == 0x160u && tramp_sz <= kStubsOffset);

        // Frame alloc (`sub sp, sp, #0x310`), GPR save, NZCV save, Q0..Q31 save
        CHECK(rd32(0x00) == 0xD10C43FFu);        // sub sp, sp, #0x310
        CHECK(rd32(0x04) == 0xA90007E0u);        // stp x0, x1, [sp, #0x00]
        CHECK(rd32(0x4C) == 0xD53B4210u);        // mrs x16, nzcv
        CHECK(rd32(0x50) == 0xF90083F0u);        // str x16, [sp, #0x100]
        CHECK(rd32(0x54) == 0xAD0887E0u);        // stp q0, q1, [sp, #0x110]
        CHECK(rd32(0x90) == 0xAD17FFE0u + 30u);  // stp q30, q31, [sp, #0x2f0]

        // Slot calc & call: `adr x0, stubs_base+8`, `ldr w1, base_slot`, `add x0, x0, x1`, `add x1, sp, #0`, `ldr x16, fn`, `blr x16`
        uint32_t adr_w = rd32(0x94);
        CHECK((adr_w & 0x9F00001Fu) == 0x10000000u);  // adr x0, ...
        int32_t adr_imm = static_cast<int32_t>((((adr_w >> 5) & 0x7FFFFu) << 2) | ((adr_w >> 29) & 3u));
        if (adr_imm & (1 << 20)) adr_imm -= (1 << 21);
        CHECK(0x94 + adr_imm == static_cast<int32_t>(kStubsOffset + 8));

        uint32_t ldr_base = rd32(0xA4);
        CHECK((ldr_base & 0xFF00001Fu) == 0x18000001u);  // ldr w1, literal_base_slot
        int32_t base_delta = static_cast<int32_t>((ldr_base >> 5) & 0x7FFFFu) << 2;
        if (base_delta & (1 << 20)) base_delta -= (1 << 21);
        size_t base_lit_off = static_cast<size_t>(0xA4 + base_delta);
        CHECK((base_lit_off & 3u) == 0u && rd32(base_lit_off) == base_slot);
        CHECK(rd32(0xA8) == 0x8B010000u);  // add x0, x0, x1
        CHECK(rd32(0xAC) == 0x910003E1u);  // add x1, sp, #0 (NEVER orr x1, xzr, x31!)

        uint32_t ldr_lit = rd32(0xB0);
        CHECK((ldr_lit & 0xFF00001Fu) == 0x58000010u);  // ldr x16, literal_dispatch_fn
        int32_t lit_delta = static_cast<int32_t>((ldr_lit >> 5) & 0x7FFFFu) << 2;
        if (lit_delta & (1 << 20)) lit_delta -= (1 << 21);
        size_t lit_off = static_cast<size_t>(0xB0 + lit_delta);
        CHECK((lit_off & 7u) == 0u && lit_off + 8 == tramp_sz);
        CHECK(rd64(lit_off) == disp_fn);
        CHECK(rd32(0xB4) == 0xD63F0200u);  // blr x16

        // Epilogue: `msr nzcv, x16`, `add sp, sp, #0x310`, `ret`
        CHECK(rd32(0xFC) == 0xD51B4210u);   // msr nzcv, x16
        CHECK(rd32(0x148) == 0x910C43FFu);  // add sp, sp, #0x310
        CHECK(rd32(0x14C) == 0xD65F03C0u);  // ret
    }

    // 6. Per-site dynamic stubs across local slot 0, 1, 3 (crosses 64B cache line 0x23C..0x24F), and last stub of pool
    const uint64_t main_base = 0x7100000000ull;
    const uint32_t test_slots[] = {0u, 1u, 3u, static_cast<uint32_t>(kMaxPhysicalStubs - 1u)};
    for (uint32_t s : test_slots) {
        size_t off = kStubsOffset + static_cast<size_t>(s) * kStubStride;
        uint64_t stub_rx = rx_base + off;
        uint64_t resume = main_base + 0x10000ull + static_cast<uint64_t>(s) * 8ull + 4ull;
        CHECK(emit_dyn_site_stub(pool.data() + off, stub_rx, rx_base, 0xF9400F29u, resume));
        CHECK(rd32(off + 0x00) == 0xF81F0FFEu);  // str x30, [sp, #-0x10]!
        uint32_t want_bl = 0, want_b = 0;
        CHECK(encode_b(stub_rx + 0x04, rx_base, true, &want_bl) && rd32(off + 0x04) == want_bl);
        CHECK(rd32(off + 0x08) == 0xF84107FEu);  // ldr x30, [sp], #0x10
        CHECK(rd32(off + 0x0C) == 0xF9400F29u);  // displaced insn
        CHECK(encode_b(stub_rx + 0x10, resume, false, &want_b) && rd32(off + 0x10) == want_b);
    }
    // Reject unsafe displaced instruction in emit_dyn_site_stub
    CHECK(!emit_dyn_site_stub(pool.data() + kStubsOffset, rx_base + kStubsOffset, rx_base, 0x14000004u,
                              main_base + 0x10004ull));
    CHECK(!emit_dyn_site_stub(pool.data() + kStubsOffset, rx_base + kStubsOffset, rx_base, 0xC85F7C01u,
                              main_base + 0x10004ull));

    // Verify FefwApi::register_mid_hook_at sits after register_mid_hook_ordered (ABI append-only invariant)
    CHECK(offsetof(FefwApi, register_mid_hook_at) > offsetof(FefwApi, register_mid_hook_ordered));
    CHECK(offsetof(FefwApi, register_config_tab_provider) > offsetof(FefwApi, register_mid_hook_at));
    CHECK(offsetof(FefwApi, menu_add_config_header) > offsetof(FefwApi, register_config_tab_provider));
}

static void test_menu_host_config_tab() {
    FakeGameEnv env;
    g_fake_env = &env;
    env.fake_heap = reinterpret_cast<void*>(0x1234);
    env.fake_heap_ptr = &env.fake_heap;
    uintptr_t base = reinterpret_cast<uintptr_t>(env.mem);
    *reinterpret_cast<void**>(env.mem + 0x200) = env.fake_heap_ptr;
    uint64_t* fake_vt_prefix = reinterpret_cast<uint64_t*>(env.mem + 0x300);
    fake_vt_prefix[2] = 0xDEAD0001ull;             // dtor[0]
    fake_vt_prefix[3] = 0xDEAD0002ull;             // dtor[1]
    fake_vt_prefix[2 + 0x70 / 8] = 0xDEAD0004ull;  // orig IsFixedPos
    fake_vt_prefix[2 + 0x80 / 8] = 0xDEAD0003ull;  // orig OnSetPane

    FefwMenuConfig cfg{};
    cfg.ui_heap_got = 0x200;
    cfg.ui_alloc = 0x100;
    cfg.ui_add_item = 0x110;
    cfg.ui_submenu = 0x120;
    cfg.ui_refresh = 0x130;
    cfg.ui_item_vtable = 0x300;
    cfg.ui_item_vtable_bytes = 0x248;
    cfg.vt_text = 0x10;
    cfg.vt_confirm = 0xC8;
    cfg.vt_right = 0x138;
    cfg.vt_left = 0x140;

    MenuPlatform plat{};
    plat.main_base = base;
    plat.call_game = &fake_call_game;
    plat.slot_text = 0xA001;
    plat.slot_confirm = 0xA002;
    plat.slot_left = 0xA003;
    plat.slot_right = 0xA004;
    plat.slot_dtor[0] = 0xA005;
    plat.slot_dtor[1] = 0xA006;

    MenuHost host;
    CHECK(host.init(cfg, plat));
    CHECK(!host.is_config_tab_ready());

    FefwConfigTabConfig ccfg{};
    ccfg.config_menu_vtable = 0x600;
    ccfg.config_set_tab_count = 0x140;
    ccfg.config_set_child_visible = 0x150;
    ccfg.config_set_help_mid = 0x160;
    ccfg.config_menu_reg = 19;
    ccfg.config_tab_max_off = 0x40;
    ccfg.config_cur_tab_off = 0x44;
    ccfg.config_layout_off = 0x50;
    ccfg.config_item_cat_off = 0x58;
    ccfg.config_item_pane_off = 0x30;
    ccfg.vt_set_pane = 0x80;
    ccfg.vanilla_tab_count = 3;
    ccfg.config_title_idx_reg = 8;
    ccfg.config_title_mid_reg = 1;
    ccfg.config_title_out_reg = 20;
    ccfg.config_hide_pane_va = 0x700;
    ccfg.config_help_pane_va = 0x720;

    // Validation checks in init_config_tab()
    CHECK(!host.init_config_tab(ccfg, 0));
    {
        FefwConfigTabConfig bad = ccfg;
        bad.vanilla_tab_count = 0;
        CHECK(!host.init_config_tab(bad, 0xB001));
    }
    {
        FefwConfigTabConfig bad = ccfg;
        bad.vt_set_pane = 0x84;  // unaligned
        CHECK(!host.init_config_tab(bad, 0xB001));
    }
    {
        FefwConfigTabConfig bad = ccfg;
        bad.config_item_cat_off = sizeof(PluginMenuItem::native) - 4;  // OOB
        CHECK(!host.init_config_tab(bad, 0xB001));
    }
    {
        FefwConfigTabConfig bad = ccfg;
        bad.config_title_out_reg = 31;  // invalid reg
        CHECK(!host.init_config_tab(bad, 0xB001));
    }

    CHECK(host.init_config_tab(ccfg, 0xB001));
    CHECK(host.is_config_tab_ready());
    CHECK(!host.has_config_tab_providers());

    // Prepare fake config menu and fake wrong-vtable menu
    uint8_t config_menu[0x80]{};
    *reinterpret_cast<uintptr_t*>(config_menu) = base + 0x600;
    *reinterpret_cast<int32_t*>(config_menu + 0x40) = 2;  // max_tab_idx = 2
    *reinterpret_cast<int32_t*>(config_menu + 0x44) = 1;  // cur_tab = 1

    uint8_t other_menu[0x80]{};
    *reinterpret_cast<uintptr_t*>(other_menu) = base + 0x680;  // wrong vtable
    *reinterpret_cast<int32_t*>(other_menu + 0x40) = 2;
    *reinterpret_cast<int32_t*>(other_menu + 0x44) = 3;

    // Zero providers -> no-op everywhere
    host.on_config_menu_items(config_menu);
    CHECK(env.set_tab_count_calls == 0);
    {
        uint64_t regs[31]{};
        regs[8] = 3;
        regs[1] = 0x1111;
        regs[20] = 0x2222;
        host.on_config_tab_title_pre(regs);
        host.on_config_tab_title_post(regs);
        CHECK(regs[1] == 0x1111 && regs[20] == 0x2222);
    }

    // Register 3 providers out of order: verify ascending order + add_entry patching
    struct ProvCtx {
        MenuHost* host;
        std::vector<std::string>* order_log;
        const char* tag;
        FefwMenuEntry entry;
    };
    std::vector<std::string> order_log;
    auto prov_fn = [](void* u, void* menu) {
        auto* c = static_cast<ProvCtx*>(u);
        c->order_log->push_back(c->tag);
        c->host->add_entry(menu, &c->entry);
    };
    auto text_fn = [](void* u, void*) -> const char* { return static_cast<const char*>(u); };
    ProvCtx p_late{&host, &order_log, "late", {text_fn, nullptr, const_cast<char*>("late")}};
    ProvCtx p_early{&host, &order_log, "early", {text_fn, nullptr, const_cast<char*>("early")}};
    ProvCtx p_mid{&host, &order_log, "mid", {text_fn, nullptr, const_cast<char*>("mid")}};

    CHECK(host.register_config_tab_provider(10, prov_fn, &p_late) == 1);
    CHECK(host.register_config_tab_provider(-5, prov_fn, &p_early) == 1);
    CHECK(host.register_config_tab_provider(0, prov_fn, &p_mid) == 1);
    CHECK(host.has_config_tab_providers());

    // Wrong vtable menu is rejected cleanly
    host.on_config_menu_items(other_menu);
    CHECK(env.set_tab_count_calls == 0 && env.added.empty());
    host.on_config_select_help(other_menu);
    CHECK(env.help_calls.empty());

    // First open on config menu with cur_tab = 1 -> SetTabCount(4, 1) and rows added in sorted order
    host.on_config_menu_items(config_menu);
    CHECK(env.set_tab_count_calls == 1 && env.last_tab_count == 4 && env.last_initial_tab == 1);
    CHECK(order_log.size() == 3 && order_log[0] == "early" && order_log[1] == "mid" && order_log[2] == "late");
    CHECK(env.added.size() == 3 && host.live_rows() == 3);

    // Verify category_ptr points to byte 3 and vt[vt_set_pane/8] == 0xB001 on config-tab rows
    PluginMenuItem* row0 = env.added[0].second;
    const uint8_t* cat_ptr = *reinterpret_cast<const uint8_t**>(row0->native + 0x58);
    CHECK(cat_ptr != nullptr && *cat_ptr == 3);
    uint64_t* vt0 = *reinterpret_cast<uint64_t**>(row0->native);
    CHECK(vt0[0x80 / 8] == 0xB001ull);

    // Submenu opened from a config-tab row must NOT get category_ptr or vt_set_pane patched
    void* sub = host.open_submenu(row0);
    CHECK(sub == env.fake_submenu_a);
    static const FefwMenuEntry kSubEntry = {[](void*, void*) -> const char* { return "Sub"; }, nullptr, nullptr};
    auto* sub_row = static_cast<PluginMenuItem*>(host.add_entry(sub, &kSubEntry));
    CHECK(sub_row != nullptr);
    CHECK(*reinterpret_cast<const uint8_t**>(sub_row->native + 0x58) == nullptr);
    uint64_t* sub_vt = *reinterpret_cast<uint64_t**>(sub_row->native);
    CHECK(sub_vt[0x80 / 8] == 0xDEAD0003ull);

    // handle_config_set_pane chains orig_set_pane first, then hides pane child
    void* fake_pane = reinterpret_cast<void*>(0x8888);
    *reinterpret_cast<void**>(row0->native + 0x30) = fake_pane;
    host.handle_config_set_pane(row0);
    CHECK(env.orig_set_pane_calls == 1);
    CHECK(env.vis_calls.size() == 1 && env.vis_calls[0].pane == fake_pane &&
          env.vis_calls[0].child_va == base + 0x700 && env.vis_calls[0].visible == 0);
    CHECK(env.call_order.size() == 2 && env.call_order[0] == "orig_set_pane" && env.call_order[1] == "vis_hide");

    // on_config_item_set_pane restores visibility to 1
    host.on_config_item_set_pane(fake_pane);
    CHECK(env.vis_calls.size() == 2 && env.vis_calls[1].visible == 1);

    // Tab title pre/post: tabs 0..2 untouched; tab 3 -> "" (pre) and "Mods" (post)
    for (uint64_t t = 0; t < 3; ++t) {
        uint64_t regs[31]{};
        regs[8] = t;
        regs[1] = 0x3333;
        regs[20] = 0x4444;
        host.on_config_tab_title_pre(regs);
        host.on_config_tab_title_post(regs);
        CHECK(regs[1] == 0x3333 && regs[20] == 0x4444);
    }
    {
        uint64_t regs[31]{};
        regs[8] = 3;
        regs[1] = 0x3333;
        regs[20] = 0x4444;
        host.on_config_tab_title_pre(regs);
        CHECK(regs[1] != 0x3333 && std::strcmp(reinterpret_cast<const char*>(regs[1]), "") == 0);
        host.on_config_tab_title_post(regs);
        CHECK(std::strcmp(reinterpret_cast<const char*>(regs[20]), "Mods") == 0);
    }

    // on_config_select_help ignores vanilla tabs 0..2 and clears help text on tab 3
    *reinterpret_cast<int32_t*>(config_menu + 0x44) = 2;
    host.on_config_select_help(config_menu);
    CHECK(env.help_calls.empty());
    *reinterpret_cast<int32_t*>(config_menu + 0x44) = 3;
    host.on_config_select_help(config_menu);
    CHECK(env.help_calls.size() == 1 && env.help_calls[0].layout == config_menu + 0x50 &&
          env.help_calls[0].pane_va == base + 0x720 && env.help_calls[0].text.empty());

    // cur_tab out-of-range clamp on SetTabCount
    *reinterpret_cast<int32_t*>(config_menu + 0x40) = 2;
    *reinterpret_cast<int32_t*>(config_menu + 0x44) = 99;
    int closed_count = 0;
    CHECK(host.register_menu_closed_callback([](void* u) { ++*static_cast<int*>(u); }, &closed_count) == 1);

    // P0-1 RebuildItems regression: destroy all 4 live rows -> live_rows == 0 -> immediately rebuild same frame
    for (auto& pair : env.added) host.handle_dtor(pair.second, 1);
    CHECK(host.live_rows() == 0);
    env.added.clear();
    host.on_config_menu_items(config_menu);
    CHECK(env.set_tab_count_calls == 2 && env.last_initial_tab == 0);  // 99 clamped to 0
    CHECK(host.live_rows() == 3);
    host.flush_menu_closed();
    CHECK(closed_count == 0);  // must NOT fire menu_closed on RebuildItems!

    // True menu close: destroy all rebuilt rows -> flush_menu_closed fires once
    for (auto& pair : env.added) host.handle_dtor(pair.second, 1);
    CHECK(host.live_rows() == 0);
    host.flush_menu_closed();
    CHECK(closed_count == 1);
    host.flush_menu_closed();
    CHECK(closed_count == 1);

    // Config section headers (add_config_header / handle_config_header_pane / refresh)
    CHECK(!host.is_config_header_ready());
    static const FefwMenuEntry kHdrEntry = {[](void* u, void*) -> const char* { return static_cast<const char*>(u); },
                                            [](void*, void*) -> int { return FEFW_MENU_HANDLED; },
                                            const_cast<char*>("Section 0")};
    CHECK(host.add_config_header(config_menu, &kHdrEntry) == nullptr);

    // Failed re-init (bad vt_post_attach, bad vt_is_fixed_pos, or OOB pane_off) must NOT tear down active config tab
    {
        FefwConfigTabConfig bad = ccfg;
        bad.vt_post_attach = 0x84;  // unaligned
        CHECK(!host.init_config_tab(bad, 0xB001, 0xB002, 0xB003));
        CHECK(host.is_config_tab_ready());
        CHECK(!host.is_config_header_ready());
    }
    {
        FefwConfigTabConfig bad = ccfg;
        bad.vt_is_fixed_pos = 0x74;  // unaligned
        CHECK(!host.init_config_tab(bad, 0xB001, 0xB002, 0xB003));
        CHECK(host.is_config_tab_ready());
    }
    {
        FefwConfigTabConfig bad = ccfg;
        bad.config_item_pane_off = sizeof(PluginMenuItem::native) - 8;  // needs 16 bytes for weak_ptr
        CHECK(!host.init_config_tab(bad, 0xB001, 0xB002, 0xB003));
        CHECK(host.is_config_tab_ready());
    }

    // Re-init with header fields + vt_is_fixed_pos enabled (and preserve orig_set_pane_)
    ccfg.config_header_build_pane = 0x170;
    ccfg.config_set_text_raw = 0x180;
    ccfg.config_header_title_pane_va = 0x740;
    ccfg.vt_post_attach = 0x88;
    ccfg.vt_is_fixed_pos = 0x70;
    CHECK(host.init_config_tab(ccfg, 0xB001, 0xB002, 0xB003));
    CHECK(host.is_config_header_ready());
    CHECK(host.has_config_is_fixed_pos());

    // Monotonic re-init from an older config without header/fixed_pos must keep both enabled
    {
        FefwConfigTabConfig older = ccfg;
        older.config_header_build_pane = 0;
        older.config_set_text_raw = 0;
        older.config_header_title_pane_va = 0;
        older.vt_post_attach = 0;
        older.vt_is_fixed_pos = 0;
        CHECK(host.init_config_tab(older, 0xB001, 0, 0));
        CHECK(host.is_config_header_ready());
        CHECK(host.has_config_is_fixed_pos());
    }

    // Calling add_config_header outside on_config_menu_items must return nullptr
    CHECK(host.add_config_header(config_menu, &kHdrEntry) == nullptr);

    // Register a provider that emits two section headers before the 3 ungrouped providers
    struct HeaderProvCtx {
        MenuHost* host;
        const FefwMenuEntry* hdr_a;
        const FefwMenuEntry* hdr_b;
        PluginMenuItem* item_a;
        PluginMenuItem* item_b;
    };
    const char* dynamic_hdr = "Group A";
    FefwMenuEntry hdr_a_entry = {[](void* u, void*) -> const char* { return *static_cast<const char**>(u); },
                                 [](void*, void*) -> int { return FEFW_MENU_HANDLED; }, &dynamic_hdr};
    FefwMenuEntry hdr_b_entry = {[](void*, void*) -> const char* { return "Group B"; }, nullptr, nullptr};
    HeaderProvCtx hctx{&host, &hdr_a_entry, &hdr_b_entry, nullptr, nullptr};
    CHECK(host.register_config_tab_provider(
              -10,
              [](void* u, void* menu) {
                  auto* c = static_cast<HeaderProvCtx*>(u);
                  c->item_a = static_cast<PluginMenuItem*>(c->host->add_config_header(menu, c->hdr_a));
                  c->item_b = static_cast<PluginMenuItem*>(c->host->add_config_header(menu, c->hdr_b));
              },
              &hctx) == 1);

    env.added.clear();
    env.call_order.clear();
    env.raw_text_calls.clear();
    env.header_build_pane_calls = 0;
    host.on_config_menu_items(config_menu);
    CHECK(hctx.item_a != nullptr && hctx.item_b != nullptr);
    CHECK(hctx.item_a->is_config_header == 1 && hctx.item_b->is_config_header == 1);
    CHECK(hctx.item_a->native[0x50] == 0 && hctx.item_a->native[0x51] == 1 && hctx.item_a->native[0x52] == 0);
    CHECK(std::strcmp(hctx.item_a->header_pane_name, "FEFW_HDR_000") == 0);
    CHECK(std::strcmp(hctx.item_b->header_pane_name, "FEFW_HDR_001") == 0);
    auto* meta_a = *reinterpret_cast<const ConfigHeaderMeta**>(hctx.item_a->native + 0x58);
    CHECK(meta_a == &hctx.item_a->header_meta && meta_a->category == 3 &&
          std::strcmp(meta_a->pane_name, "FEFW_HDR_000") == 0);
    uint64_t* hdr_vt = *reinterpret_cast<uint64_t**>(hctx.item_a->native);
    CHECK(hdr_vt[0x88 / 8] == 0xB002ull);
    CHECK(hdr_vt[0x70 / 8] == 0xB003ull);          // IsFixedPos overridden to return 0 on headers
    CHECK(hdr_vt[0x80 / 8] == 0xDEAD0003ull);      // OnSetPane untouched on headers
    CHECK(MenuHost::handle_confirm(hctx.item_a) == FEFW_MENU_IGNORED);
    CHECK(MenuHost::handle_step(hctx.item_a, 1) == 0);

    // Ungrouped providers running after a header-emitting provider get ONE automatic "Other" header before them:
    // [0]=Group A, [1]=Group B, [2]=Other (auto-header), [3]=early, [4]=mid, [5]=late.
    CHECK(env.added.size() == 6);
    PluginMenuItem* auto_other = env.added[2].second;
    CHECK(auto_other->is_config_header == 1);
    CHECK(std::strcmp(MenuHost::handle_text(auto_other), "Other") == 0);
    CHECK(std::strcmp(auto_other->header_pane_name, "FEFW_HDR_002") == 0);

    // Config-tab normal rows also get vt[vt_is_fixed_pos/8] == 0xB003, while popup submenu rows stay untouched
    PluginMenuItem* normal_row = env.added[3].second;
    CHECK(normal_row->is_config_header == 0);
    uint64_t* normal_vt = *reinterpret_cast<uint64_t**>(normal_row->native);
    CHECK(normal_vt[0x70 / 8] == 0xB003ull);
    auto* sub_row2 = static_cast<PluginMenuItem*>(host.add_entry(sub, &kSubEntry));
    CHECK(sub_row2 != nullptr);
    uint64_t* sub_vt2 = *reinterpret_cast<uint64_t**>(sub_row2->native);
    CHECK(sub_vt2[0x70 / 8] == 0xDEAD0004ull);
    host.handle_dtor(sub_row2, 1);
    env.added.pop_back();  // remove sub_row2 so the cleanup loop below does not double-destroy it

    // handle_config_header_pane runs build_pane then set_text_raw with header text
    env.fake_header_ctrl[1] = 0;  // alive weak_ptr (1 strong owner -> shared_owners_ == 0)
    host.handle_config_header_pane(hctx.item_a);
    CHECK(env.header_build_pane_calls == 1);
    CHECK(env.raw_text_calls.size() == 1 && env.raw_text_calls[0].pane == env.fake_header_pane &&
          env.raw_text_calls[0].child_va == base + 0x740 && env.raw_text_calls[0].text == "Group A");
    CHECK(env.call_order.size() == 2 && env.call_order[0] == "header_build_pane" &&
          env.call_order[1] == "set_text_raw");

    // refresh() on a header updates header title text via set_text_raw without calling ui_refresh
    int prev_refreshed = env.refreshed;
    dynamic_hdr = "Group A (Updated)";
    host.refresh(hctx.item_a);
    CHECK(env.refreshed == prev_refreshed);
    CHECK(env.raw_text_calls.size() == 2 && env.raw_text_calls[1].text == "Group A (Updated)");

    // Expired or null weak_ptr control block on header must NOT dereference dangling pane
    env.fake_header_ctrl[1] = -1;  // expired
    host.refresh(hctx.item_a);
    CHECK(env.raw_text_calls.size() == 2);
    *reinterpret_cast<void**>(hctx.item_a->native + 0x38) = nullptr;
    host.refresh(hctx.item_a);
    CHECK(env.raw_text_calls.size() == 2);

    // Off-screen normal row refresh must NOT call ui_refresh (which would clobber a shared on-screen pane),
    // and must instead set dirty flag native[0x4e] = 1; on-screen row (native[0x4d] == 1) calls ui_refresh.
    normal_row->native[0x4d] = 0;
    normal_row->native[0x4e] = 0;
    host.refresh(normal_row);
    CHECK(env.refreshed == prev_refreshed);
    CHECK(normal_row->native[0x4e] == 1);
    normal_row->native[0x4d] = 1;
    host.refresh(normal_row);
    CHECK(env.refreshed == prev_refreshed + 1);

    // Destroy all rows + headers -> menu_closed fires once more
    for (auto& pair : env.added) host.handle_dtor(pair.second, 1);
    CHECK(host.live_rows() == 0);
    host.flush_menu_closed();
    CHECK(closed_count == 2);

    for (auto* p : env.allocated) delete p;
    g_fake_env = nullptr;
}

static void test_v13_table_ops_and_column_ops() {
    // 1. Inline table with array + flags + continuation row for column_ops & DELETE_ROW.
    GameTable t;
    t.name = "Hero";
    t.version = (1ULL << 32) | 0x20251201ULL;
    t.fields = {
        {"Name", "string", 8, 32},
        {"Tags", "string[]", 16, 40},
        {"Flags", "b8", 1, 56},
    };
    t.row_size = 64;
    auto mk_row = [&](const std::string& k, const std::string& nm, std::vector<std::string> tags, uint32_t fl) {
        TableRow r;
        r.key = k;
        r.group = k;
        TableArray1D arr;
        for (const auto& s : tags) arr.push_back(TableValue::make_string(s));
        r.values = {TableValue::make_string(nm), TableValue::make_array1d(std::move(arr)),
                    TableValue::make_flags(fl, 8)};
        return r;
    };
    t.rows.push_back(mk_row("H_1", "Alpha", {"T_A"}, 0x01u));
    t.rows.push_back(mk_row("", "AlphaCont", {}, 0x00u));
    t.rows.push_back(mk_row("H_2", "Beta", {}, 0x02u));
    t.renumber_inline();

    // 2. Grouped table for UPSERT_GROUP_ROW, PATCH_GROUP_ROW_WHERE, DELETE_GROUP_ROW & empty-group null ptr.
    GameTable g;
    g.name = "Shop";
    g.version = (2ULL << 32) | 0x20251201ULL;
    g.grouped = true;
    g.fields = {
        {"Item", "string", 8, 32},
        {"Price", "s32", 4, 40},
        {"Stock", "s32", 4, 44},
    };
    g.row_size = 48;
    TableGroup g0;
    g0.key = "Shop_A";
    g0.index = 0;
    g0.count = 1;
    g.groups.push_back(g0);
    {
        TableRow r = g.make_blank_row();
        r.key = "Shop_A";
        r.group = "Shop_A";
        r.values[0] = TableValue::make_string("IID_1");
        r.values[1] = TableValue::make_int(100);
        r.values[2] = TableValue::make_int(5);
        g.rows.push_back(std::move(r));
    }
    g.renumber_group(0);

    std::vector<uint8_t> base_bytes = GameTable::write_sheets({t, g});

    // Two mods cooperatively patching Hero & Shop via VFS overlay (using field names, column_ops, UPSERT_GROUP_ROW).
    std::map<std::string, std::string> files;
    files["/ov/GameData/Classes/mod_a.json"] = R"({
      "id": "mod_a",
      "table_patches": {
        "GameData/Test.bin": [
          { "op": "PATCH_EXISTING_ROW", "sheet_name": "Hero", "target_key": "H_2",
            "columns": { "Name": "BetaRenamed" },
            "column_ops": [
              { "column": "Tags", "mode": "ARRAY_APPEND_UNIQUE", "values": ["T_X", "T_Y", "T_X"] },
              { "column": "Flags", "mode": "FLAGS_OR", "mask": 4 }
            ] },
          { "op": "DELETE_ROW", "sheet_name": "Hero", "target_key": "H_1" },
          { "op": "UPSERT_GROUP_ROW", "sheet_name": "Shop", "group": "Shop_Custom", "unique_column": "Item",
            "columns": { "Item": "IID_ModA", "Price": 500, "Stock": 3 } },
          { "op": "DELETE_GROUP_ROW", "sheet_name": "Shop", "group": "Shop_A", "match_column": "Item", "equals": "IID_1" }
        ]
      }
    })";
    files["/ov/GameData/Classes/mod_b.json"] = R"({
      "id": "mod_b",
      "table_patches": {
        "/GameData/Test.bin": [
          { "op": "PATCH_EXISTING_ROW", "sheet_name": "Hero", "target_key": "H_2",
            "column_ops": [
              { "column": "Tags", "mode": "ARRAY_APPEND_UNIQUE", "values": ["T_Y", "T_Z"] },
              { "column": "Tags", "mode": "ARRAY_REMOVE", "values": ["T_X"] },
              { "column": "Flags", "mode": "FLAGS_AND_NOT", "mask": 2 }
            ] },
          { "op": "UPSERT_GROUP_ROW", "sheet_name": "Shop", "group": "Shop_Custom", "unique_column": "Item",
            "columns": { "Item": "IID_ModB", "Price": 900 } },
          { "op": "PATCH_GROUP_ROW_WHERE", "sheet_name": "Shop", "group": "Shop_Custom",
            "match_column": "Item", "equals": "IID_ModA", "columns": { "Price": 450 } }
        ]
      }
    })";

    HostFs fs{};
    fs.read_file = [&](const std::string& p, std::vector<uint8_t>& out) {
        auto it = files.find(p);
        if (it == files.end()) return false;
        out.assign(it->second.begin(), it->second.end());
        return true;
    };
    fs.list_dir = [&](const std::string& d, std::vector<HostDirEntry>& out) {
        out.clear();
        if (d == "/ov/GameData/Classes") {
            out.push_back({"mod_a.json", false});
            out.push_back({"mod_b.json", false});
            return true;
        }
        return false;
    };

    VfsOverlayPlan plan;
    CHECK(plan_vfs_overlays({"/ov"}, fs, plan));
    CHECK(plan.targets("/GameData/Test.bin"));
    std::vector<uint8_t> synth;
    std::string err;
    CHECK(synthesize_vfs_file(plan, "/GameData/Test.bin",
                              [&](const std::string& p, std::vector<uint8_t>& b) {
                                  if (p != "/GameData/Test.bin") return false;
                                  b = base_bytes;
                                  return true;
                              },
                              synth, &err));
    std::vector<GameTable> res;
    CHECK(GameTable::read_sheets(synth, res, true, &err));
    CHECK(res.size() == 2);
    if (res.size() == 2) {
        // Hero: H_1 + its continuation row both deleted; only H_2 remains.
        CHECK(res[0].rows.size() == 1);
        const TableRow* h2 = res[0].find_row("H_2");
        CHECK(h2 != nullptr);
        if (h2) {
            CHECK(h2->values[0].str_val == "BetaRenamed");
            CHECK(h2->values[1].arr_1d.size() == 2);
            CHECK(h2->values[1].arr_1d[0].str_val == "T_Y");
            CHECK(h2->values[1].arr_1d[1].str_val == "T_Z");
            // Started 0x02 | 0x04 = 0x06, then & ~0x02 = 0x04
            CHECK(h2->values[2].flags_val.bits == 0x04u);
        }
        // Shop: Shop_A emptied cleanly (count == 0, roundtripped); Shop_Custom has both ModA (patched price 450) & ModB (blank Stock -> null, NOT ModA's Stock=3!).
        CHECK(res[1].groups.size() == 2);
        if (res[1].groups.size() == 2) {
            CHECK(res[1].groups[0].key == "Shop_A" && res[1].groups[0].count == 0);
            CHECK(res[1].groups[1].key == "Shop_Custom" && res[1].groups[1].count == 2);
        }
        CHECK(res[1].rows.size() == 2);
        if (res[1].rows.size() == 2) {
            CHECK(res[1].rows[0].values[0].str_val == "IID_ModA" && res[1].rows[0].values[1].int_val == 450);
            CHECK(res[1].rows[1].values[0].str_val == "IID_ModB" && res[1].rows[1].values[1].int_val == 900);
            CHECK(res[1].rows[1].values[2].is_null() || res[1].rows[1].values[2].int_val == 0);
        }
    }
}

static void test_v13_stage0_alias_and_script_data_discovery() {
    GameTable base_t = make_table();
    std::vector<uint8_t> base_bytes = GameTable::write_sheets({base_t});

    std::map<std::string, std::string> files;
    // Active script mod with co-located data.json (id defaulted from folder name), aliasing + patching a brand-new .bin
    files["/ov/fefw/scripts/my_stage/script.json"] = R"({"id":"my_stage","enabled":true})";
    files["/ov/fefw/scripts/my_stage/data.json"] = R"({
      "file_aliases": {
        "/GameData/Dispos/NewStage.bin": "/GameData/Dispos/BaseStage.bin",
        "/GameData/CycleA.bin": "/GameData/CycleB.bin",
        "/GameData/CycleB.bin": "/GameData/CycleA.bin"
      },
      "table_patches": {
        "GameData/Dispos/NewStage.bin": [
          { "op": "UPSERT_KEYED_ROW", "sheet": 0, "key": "UID_BOSS", "clone_from": "UID_A",
            "columns": { "1": 99 } }
        ]
      }
    })";
    // Disabled script mod: sibling script.json enabled=false must skip data.json
    files["/ov/fefw/scripts/disabled_mod/script.json"] = R"({"id":"disabled_mod","enabled":false})";
    files["/ov/fefw/scripts/disabled_mod/data.json"] = R"({
      "file_aliases": { "/GameData/ShouldNotExist.bin": "/GameData/Dispos/BaseStage.bin" }
    })";

    HostFs fs{};
    fs.read_file = [&](const std::string& p, std::vector<uint8_t>& out) {
        auto it = files.find(p);
        if (it == files.end()) return false;
        out.assign(it->second.begin(), it->second.end());
        return true;
    };
    fs.list_dir = [&](const std::string& d, std::vector<HostDirEntry>& out) {
        out.clear();
        if (d == "/ov/fefw/scripts") {
            out.push_back({"disabled_mod", true});
            out.push_back({"my_stage", true});
            return true;
        }
        return false;
    };

    VfsOverlayPlan plan;
    CHECK(plan_vfs_overlays({"/ov"}, fs, plan));
    CHECK(plan.applied_mods.size() == 1 && plan.applied_mods[0] == "my_stage");
    CHECK(plan.targets("/GameData/Dispos/NewStage.bin"));
    CHECK(!plan.targets("/GameData/ShouldNotExist.bin"));

    std::vector<uint8_t> synth;
    std::string err;
    CHECK(synthesize_vfs_file(plan, "/GameData/Dispos/NewStage.bin",
                              [&](const std::string& p, std::vector<uint8_t>& b) {
                                  if (p != "/GameData/Dispos/BaseStage.bin") return false;
                                  b = base_bytes;
                                  return true;
                              },
                              synth, &err));
    std::vector<GameTable> res;
    CHECK(GameTable::read_sheets(synth, res, true, &err));
    CHECK(res.size() == 1 && res[0].find_row("UID_BOSS") != nullptr);
    if (res.size() == 1 && res[0].find_row("UID_BOSS")) {
        CHECK(res[0].find_row("UID_BOSS")->values[1].int_val == 99);
    }

    // Cycle in file_aliases must fail cleanly without infinite loop
    std::vector<uint8_t> cyc;
    std::string cyc_err;
    CHECK(!synthesize_vfs_file(plan, "/GameData/CycleA.bin",
                               [&](const std::string&, std::vector<uint8_t>&) { return false; }, cyc, &cyc_err));
    CHECK(cyc_err.find("Cycle") != std::string::npos);
}

static void test_v13_bntx_swizzle_and_replace() {
    // Non-aligned dimensions must allocate full GOB-padded Switch 2 buffers without dropping pixels.
    std::vector<uint8_t> lin_rgba(20u * 10u * 4u, 0xCC);
    auto sw_rgba = swizzle_rgba_switch2(lin_rgba.data(), 20, 10, 2);
    // row_bytes=80 -> blocks_across=2; block_rows=32 -> blocks_down=1; block_bytes=2048 => 4096 bytes.
    CHECK(sw_rgba.size() == 4096u);

    std::vector<uint8_t> lin_bc7(5u * 3u * 16u, 0x77);
    auto sw_bc7 = swizzle_bc7_switch2(lin_bc7.data(), 20, 12, 1);
    // bw=5, row_bytes=80 -> blocks_across=2; bh=3, block_rows=16 -> blocks_down=1; block_bytes=1024 => 2048 bytes.
    CHECK(sw_bc7.size() == 2048u);
}

static void test_runtime_version_and_requirements() {
    // Versions: leading X.Y.Z only; "+build" / "-pre" suffixes ignored, 'v' prefix accepted.
    SemVer v;
    CHECK(parse_semver("0.4.0", v) && v.major == 0 && v.minor == 4 && v.patch == 0);
    CHECK(parse_semver("v1.12.3+5.gab12cde.dirty", v) && v.major == 1 && v.minor == 12 && v.patch == 3);
    CHECK(parse_semver("2.0.0-rc.1", v) && v.major == 2);
    CHECK(!parse_semver("0.4", v));
    CHECK(!parse_semver("abc", v));
    CHECK(!parse_semver("0.4.0x", v));
    CHECK(parse_semver(runtime_version(), v));  // the compiled-in version is valid semver

    CHECK(check_runtime_requirement(">=0.4.0", "0.4.0") == RuntimeRequirement::Ok);
    CHECK(check_runtime_requirement("0.4.0", "0.4.0+5.gab12cde") == RuntimeRequirement::Ok);  // dev build after 0.4.0
    CHECK(check_runtime_requirement(">= 0.3.9", "0.4.0") == RuntimeRequirement::Ok);
    CHECK(check_runtime_requirement(">=0.4.1", "0.4.0+9.gab12cde") == RuntimeRequirement::TooOld);
    CHECK(check_runtime_requirement(">=1.0.0", "0.10.0") == RuntimeRequirement::TooOld);
    CHECK(check_runtime_requirement(">=0.10.0", "0.9.9") == RuntimeRequirement::TooOld);
    CHECK(check_runtime_requirement("latest", "0.4.0") == RuntimeRequirement::Invalid);
    CHECK(check_runtime_requirement(">=0.4.0", "dev") == RuntimeRequirement::Ok);  // unknown own version: no warning

    // Plan: one mod too new for this runtime, one fine, one unreadable; all still applied.
    std::map<std::string, std::vector<uint8_t>> files;
    auto put = [&](const std::string& p, const std::string& s) { files[p] = std::vector<uint8_t>(s.begin(), s.end()); };
    put("/mod/GameData/Classes/future.json", R"({"id":"future","requires_runtime":">=999.0.0"})");
    put("/mod/GameData/Classes/fine.json", R"({"id":"fine","requires_runtime":">=0.0.1"})");
    put("/mod/GameData/Classes/typo.json", R"({"id":"typo","requires_runtime":"newest"})");
    std::map<std::string, std::vector<HostDirEntry>> dirs;
    dirs["/mod/GameData/Classes"] = {{"fine.json", false}, {"future.json", false}, {"typo.json", false}};
    HostFs fs;
    fs.read_file = [&](const std::string& p, std::vector<uint8_t>& out) {
        auto it = files.find(p);
        if (it == files.end()) return false;
        out = it->second;
        return true;
    };
    fs.list_dir = [&](const std::string& d, std::vector<HostDirEntry>& out) {
        auto it = dirs.find(d);
        if (it == dirs.end()) return false;
        out = it->second;
        return true;
    };
    VfsOverlayPlan plan;
    std::string err;
    CHECK(plan_vfs_overlays({"/mod"}, fs, plan, &err));
    CHECK(plan.applied_mods.size() == 3);
    CHECK(plan.runtime_too_old_count == 1);
    CHECK(plan.runtime_warnings.size() == 2);
    bool saw_future = false, saw_typo = false;
    for (const auto& w : plan.runtime_warnings) {
        saw_future |= w.find("future") != std::string::npos && w.find(">=999.0.0") != std::string::npos;
        saw_typo |= w.find("typo") != std::string::npos && w.find("unreadable") != std::string::npos;
    }
    CHECK(saw_future && saw_typo);

    // Options "Mods" tab row text (notice + sticky host alert)
    publish_runtime_notice(plan);
    const std::string info = runtime_info_text();
    CHECK(info == std::string("RuntimePatcher ") + runtime_version() + " (1 mod needs a newer version)");
    set_runtime_alert("patch main.npdm for code mods");
    CHECK(std::string(runtime_info_text()) ==
          std::string("RuntimePatcher ") + runtime_version() +
              " (patch main.npdm for code mods; 1 mod needs a newer version)");
    set_runtime_notice(nullptr);
    CHECK(std::string(runtime_info_text()) ==
          std::string("RuntimePatcher ") + runtime_version() + " (patch main.npdm for code mods)");
    set_runtime_alert(nullptr);
    CHECK(std::string(runtime_info_text()) == std::string("RuntimePatcher ") + runtime_version());

    // The row needs a ready config tab; without one registration fails cleanly.
    MenuHost host;
    CHECK(host.register_runtime_info_row() == 0);
}

void test_npdm_patcher_cpp() {
    auto wr32 = [](std::vector<uint8_t>& buf, size_t off, uint32_t v) {
        std::memcpy(buf.data() + off, &v, 4);
    };
    auto build_npdm = [&](size_t acid_magic_off) {
        const size_t sig_len = (acid_magic_off == 0x200u) ? 0x100u : 0x180u;
        const uint32_t g0 = fefw_foundation::npdm::detail::make_svc_desc(0, 0x2u);
        const uint32_t g5 = fefw_foundation::npdm::detail::make_svc_desc(5, 0x2u);
        auto make_container = [&](size_t magic_off, const char* magic) {
            std::vector<uint8_t> c(magic_off + 0x40u, 0u);
            std::memcpy(c.data() + magic_off, magic, 4);
            size_t fac_off = c.size();
            std::vector<uint8_t> fac(0x1Cu, 0xAAu);
            c.insert(c.end(), fac.begin(), fac.end());
            c.resize((c.size() + 0xFu) & ~size_t(0xFu), 0u);
            size_t sac_off = c.size();
            std::vector<uint8_t> sac(0x18u, 0xBBu);
            c.insert(c.end(), sac.begin(), sac.end());
            c.resize((c.size() + 0xFu) & ~size_t(0xFu), 0u);
            size_t kac_off = c.size();
            c.resize(kac_off + 8u, 0u);
            wr32(c, kac_off, g0);
            wr32(c, kac_off + 4u, g5);
            wr32(c, magic_off + 0x20u, static_cast<uint32_t>(fac_off));
            wr32(c, magic_off + 0x24u, static_cast<uint32_t>(fac.size()));
            wr32(c, magic_off + 0x28u, static_cast<uint32_t>(sac_off));
            wr32(c, magic_off + 0x2Cu, static_cast<uint32_t>(sac.size()));
            wr32(c, magic_off + 0x30u, static_cast<uint32_t>(kac_off));
            wr32(c, magic_off + 0x34u, 8u);
            if (magic_off > 0) {
                wr32(c, magic_off + 4u, static_cast<uint32_t>(c.size() - sig_len));
            }
            return c;
        };
        auto aci = make_container(0, "ACI0");
        auto acid = make_container(acid_magic_off, "ACID");
        std::vector<uint8_t> out(0x80u, 0u);
        std::memcpy(out.data(), "META", 4);
        size_t aci_off = out.size();
        out.insert(out.end(), aci.begin(), aci.end());
        out.resize((out.size() + 0xFu) & ~size_t(0xFu), 0u);
        size_t acid_off = out.size();
        out.insert(out.end(), acid.begin(), acid.end());
        wr32(out, 0x70u, static_cast<uint32_t>(aci_off));
        wr32(out, 0x74u, static_cast<uint32_t>(aci.size()));
        wr32(out, 0x78u, static_cast<uint32_t>(acid_off));
        wr32(out, 0x7Cu, static_cast<uint32_t>(acid.size()));
        return out;
    };

    for (size_t magic_off : {size_t(0x200u), size_t(0x300u)}) {
        auto raw = build_npdm(magic_off);
        std::set<uint32_t> aci0, acid0;
        std::string err;
        CHECK(fefw_foundation::npdm::inspect_npdm_svcs(raw.data(), raw.size(), &aci0, &acid0, &err));
        CHECK(!fefw_foundation::npdm::has_all_required_svcs(aci0, acid0));

        std::vector<uint8_t> patched;
        CHECK(fefw_foundation::npdm::patch_npdm_bytes(raw.data(), raw.size(), &patched, &err));
        std::set<uint32_t> aci1, acid1;
        CHECK(fefw_foundation::npdm::inspect_npdm_svcs(patched.data(), patched.size(), &aci1, &acid1, &err));
        CHECK(fefw_foundation::npdm::has_all_required_svcs(aci1, acid1));

        // Strict idempotency
        std::vector<uint8_t> patched2;
        CHECK(fefw_foundation::npdm::patch_npdm_bytes(patched.data(), patched.size(), &patched2, &err));
        CHECK(patched2 == patched);
    }

    // Empty FAC with a high offset in a loosely-padded container must stay in-bounds after compaction
    {
        const uint32_t g0 = fefw_foundation::npdm::detail::make_svc_desc(0, 0x2u);
        auto make_padded = [&](size_t magic_off, const char* magic) {
            const size_t sig_len = (magic_off == 0x200u) ? 0x100u : 0x180u;
            const size_t hdr_end = magic_off + 0x40u;
            const size_t kac_off = hdr_end;
            const size_t sac_off = (kac_off + 4u + 0xFu) & ~size_t(0xFu);
            const size_t sac_sz = 0x10u;
            const size_t pad_end = sac_off + sac_sz + 0x200u;
            std::vector<uint8_t> c(pad_end, 0u);
            std::memcpy(c.data() + magic_off, magic, 4);
            wr32(c, kac_off, g0);
            std::memset(c.data() + sac_off, 0xBB, sac_sz);
            wr32(c, magic_off + 0x20u, static_cast<uint32_t>(pad_end));  // empty FAC at high offset
            wr32(c, magic_off + 0x24u, 0u);
            wr32(c, magic_off + 0x28u, static_cast<uint32_t>(sac_off));
            wr32(c, magic_off + 0x2Cu, static_cast<uint32_t>(sac_sz));
            wr32(c, magic_off + 0x30u, static_cast<uint32_t>(kac_off));
            wr32(c, magic_off + 0x34u, 4u);
            if (magic_off > 0) wr32(c, magic_off + 4u, static_cast<uint32_t>(c.size() - sig_len));
            return c;
        };
        auto aci = make_padded(0, "ACI0");
        auto acid = make_padded(0x300u, "ACID");
        std::vector<uint8_t> raw(0x80u, 0u);
        std::memcpy(raw.data(), "META", 4);
        size_t aci_off = raw.size();
        raw.insert(raw.end(), aci.begin(), aci.end());
        raw.resize((raw.size() + 0xFu) & ~size_t(0xFu), 0u);
        size_t acid_off = raw.size();
        raw.insert(raw.end(), acid.begin(), acid.end());
        wr32(raw, 0x70u, static_cast<uint32_t>(aci_off));
        wr32(raw, 0x74u, static_cast<uint32_t>(aci.size()));
        wr32(raw, 0x78u, static_cast<uint32_t>(acid_off));
        wr32(raw, 0x7Cu, static_cast<uint32_t>(acid.size()));

        std::vector<uint8_t> p1, p2;
        std::string perr;
        CHECK(fefw_foundation::npdm::patch_npdm_bytes(raw.data(), raw.size(), &p1, &perr));
        CHECK(fefw_foundation::npdm::patch_npdm_bytes(p1.data(), p1.size(), &p2, &perr));
        CHECK(p2 == p1);
    }

    // Reject garbage input and null buffer
    std::vector<uint8_t> bad(0x100u, 0x42u);
    std::vector<uint8_t> out;
    std::string err;
    CHECK(!fefw_foundation::npdm::patch_npdm_bytes(bad.data(), bad.size(), &out, &err));
    CHECK(!fefw_foundation::npdm::patch_npdm_bytes(nullptr, 0x100u, &out, &err));
}

static void test_sarc_file_patches() {
    // Build a minimal uncompressed SARC containing one BNTX member and one layout member,
    // compress it with zstd, then replace the existing member and insert a new member via sarc_patches.
    auto make_sarc = [](const std::vector<std::pair<std::string, std::vector<uint8_t>>>& items) {
        const uint32_t key = 0x65;
        auto hash_fn = [&](const std::string& s) {
            uint32_t h = 0;
            for (unsigned char c : s) h = h * key + c;
            return h;
        };
        struct Rec { uint32_t h; std::string name; std::vector<uint8_t> data; uint32_t attr; uint32_t b, e; };
        std::vector<Rec> recs;
        for (const auto& kv : items) recs.push_back({hash_fn(kv.first), kv.first, kv.second, 0, 0, 0});
        std::sort(recs.begin(), recs.end(), [](const Rec& a, const Rec& b) { return a.h < b.h; });
        std::vector<uint8_t> sfnt;
        for (auto& r : recs) {
            r.attr = 0x01000000u | static_cast<uint32_t>(sfnt.size() / 4);
            sfnt.insert(sfnt.end(), r.name.begin(), r.name.end());
            sfnt.push_back(0);
            while (sfnt.size() & 3u) sfnt.push_back(0);
        }
        uint32_t data_off = 0x1000;
        std::vector<uint8_t> blob;
        for (auto& r : recs) {
            size_t align = (r.data.size() >= 8 && std::memcmp(r.data.data(), "BNTX\0\0\0\0", 8) == 0) ? 0x1000 : 0x100;
            size_t pos = (blob.size() + align - 1) & ~(align - 1);
            blob.resize(pos, 0);
            r.b = static_cast<uint32_t>(blob.size());
            blob.insert(blob.end(), r.data.begin(), r.data.end());
            r.e = static_cast<uint32_t>(blob.size());
        }
        std::vector<uint8_t> out;
        auto p16 = [&](uint16_t v) { out.push_back(v & 0xFF); out.push_back(v >> 8); };
        auto p32 = [&](uint32_t v) { for (int i = 0; i < 4; ++i) out.push_back((v >> (i * 8)) & 0xFF); };
        out.insert(out.end(), {'S','A','R','C'}); p16(0x14); p16(0xFEFF);
        p32(data_off + static_cast<uint32_t>(blob.size())); p32(data_off); p16(0x0100); p16(0);
        out.insert(out.end(), {'S','F','A','T'}); p16(0x0C); p16(static_cast<uint16_t>(recs.size())); p32(key);
        for (const auto& r : recs) { p32(r.h); p32(r.attr); p32(r.b); p32(r.e); }
        out.insert(out.end(), {'S','F','N','T'}); p16(0x08); p16(0);
        out.insert(out.end(), sfnt.begin(), sfnt.end());
        out.resize(data_off, 0);
        out.insert(out.end(), blob.begin(), blob.end());
        return out;
    };

    std::vector<uint8_t> dummy_bntx = {'B','N','T','X',0,0,0,0,1,2,3,4};
    std::vector<uint8_t> orig_lyt = {'F','L','Y','T',0xFF,0xFE,0x14,0x00};
    std::vector<uint8_t> base_raw = make_sarc({
        {"timg/__Combined.bntx", dummy_bntx},
        {"blyt/Orig.bflyt", orig_lyt},
    });
    std::vector<uint8_t> base_zst;
    std::string err;
    CHECK(zstd_compress(base_raw.data(), base_raw.size(), base_zst, 1, &err));

    std::vector<uint8_t> repl_lyt = {'F','L','Y','T',0x11,0x22,0x33,0x44};
    std::vector<uint8_t> added_anim = {'F','L','A','N',0xAA,0xBB,0xCC,0xDD};

    // Exercise through VfsOverlayPlan ("sarc_patches")
    const std::string manifest = R"({
      "id": "sarc_ut",
      "sarc_patches": {
        "/Layout/Test.arc.zst": {
          "blyt/Orig.bflyt": "Orig.bflyt",
          "anim/New.bflan": "New.bflan"
        }
      }
    })";
    HostFs fs;
    fs.list_dir = [&](const std::string& dir, std::vector<HostDirEntry>& out) {
        if (dir == "/m/GameData/Classes") {
            out = {{"sarc_ut.json", false}};
            return true;
        }
        return false;
    };
    fs.read_file = [&](const std::string& p, std::vector<uint8_t>& out) {
        if (p == "/m/GameData/Classes/sarc_ut.json") { out.assign(manifest.begin(), manifest.end()); return true; }
        if (p == "/m/GameData/Classes/resources/Orig.bflyt") { out = repl_lyt; return true; }
        if (p == "/m/GameData/Classes/resources/New.bflan") { out = added_anim; return true; }
        return false;
    };

    VfsOverlayPlan plan;
    CHECK(plan_vfs_overlays({"/m"}, fs, plan, &err));
    CHECK(plan.targets("/Layout/Test.arc.zst"));
    auto read_base = [&](const std::string& vp, std::vector<uint8_t>& out) {
        if (vp == "/Layout/Test.arc.zst") { out = base_zst; return true; }
        return false;
    };
    std::vector<uint8_t> synth_zst;
    CHECK(synthesize_vfs_file(plan, "/Layout/Test.arc.zst", read_base, synth_zst, &err));

    std::vector<uint8_t> synth_raw;
    CHECK(zstd_decompress(synth_zst.data(), synth_zst.size(), synth_raw, &err));
    CHECK(synth_raw.size() >= 0x30 && std::memcmp(synth_raw.data(), "SARC", 4) == 0);
    auto u16 = [&](size_t o) { uint16_t v = 0; std::memcpy(&v, synth_raw.data() + o, 2); return v; };
    auto u32 = [&](size_t o) { uint32_t v = 0; std::memcpy(&v, synth_raw.data() + o, 4); return v; };
    uint32_t data_off = u32(12);
    uint16_t cnt = u16(0x14 + 6);
    CHECK(cnt == 3);
    size_t sfnt_off = 0x14 + 0x0C + cnt * 0x10;
    std::map<std::string, std::vector<uint8_t>> got;
    uint32_t prev_h = 0;
    for (uint16_t i = 0; i < cnt; ++i) {
        size_t no = 0x14 + 0x0C + i * 0x10;
        uint32_t h = u32(no);
        uint32_t attr = u32(no + 4);
        uint32_t b = u32(no + 8);
        uint32_t e = u32(no + 12);
        CHECK(i == 0 || h >= prev_h);
        prev_h = h;
        const char* nm = reinterpret_cast<const char*>(synth_raw.data() + sfnt_off + 8 + (attr & 0xFFFFFFu) * 4u);
        got[nm] = std::vector<uint8_t>(synth_raw.begin() + data_off + b, synth_raw.begin() + data_off + e);
        if (std::string(nm) == "timg/__Combined.bntx") CHECK(((data_off + b) & 0xFFFu) == 0);
    }
    CHECK(got["timg/__Combined.bntx"] == dummy_bntx);
    CHECK(got["blyt/Orig.bflyt"] == repl_lyt);
    CHECK(got["anim/New.bflan"] == added_anim);
}

static void test_bulk_target_and_sarc_conflict_warnings() {
    // 1. Standard IEEE 802.3 CRC32 check vector
    const uint8_t check_vec[] = {'1','2','3','4','5','6','7','8','9'};
    CHECK(crc32_ieee(check_vec, sizeof(check_vec)) == 0xCBF43926u);

    // 2. is_bulk_target() guard on empty plan + alias-only vs structural vs mixed
    VfsOverlayPlan empty_plan;
    CHECK(!empty_plan.is_bulk_target("/Any/File.bin"));

    auto make_simple_sarc = [&](const std::vector<std::pair<std::string, std::vector<uint8_t>>>& files) {
        struct Rec { std::string name; std::vector<uint8_t> data; uint32_t h, attr, b, e; };
        const uint32_t key = 0x65;
        std::vector<Rec> recs;
        for (const auto& [nm, dt] : files) {
            uint32_t h = 0;
            for (unsigned char c : nm) h = h * key + c;
            recs.push_back({nm, dt, h, 0, 0, 0});
        }
        std::stable_sort(recs.begin(), recs.end(), [](const Rec& a, const Rec& b) { return a.h < b.h; });
        std::vector<uint8_t> sfnt;
        for (auto& r : recs) {
            r.attr = (1u << 24) | static_cast<uint32_t>(sfnt.size() / 4u);
            sfnt.insert(sfnt.end(), r.name.begin(), r.name.end());
            sfnt.push_back(0);
            while (sfnt.size() & 3u) sfnt.push_back(0);
        }
        uint32_t data_off = 0x1000;
        std::vector<uint8_t> blob;
        for (auto& r : recs) {
            size_t pos = (blob.size() + 0xFFu) & ~size_t(0xFFu);
            blob.resize(pos, 0);
            r.b = static_cast<uint32_t>(blob.size());
            blob.insert(blob.end(), r.data.begin(), r.data.end());
            r.e = static_cast<uint32_t>(blob.size());
        }
        std::vector<uint8_t> out;
        auto p16 = [&](uint16_t v) { out.push_back(v & 0xFF); out.push_back(v >> 8); };
        auto p32 = [&](uint32_t v) { for (int i = 0; i < 4; ++i) out.push_back((v >> (i * 8)) & 0xFF); };
        out.insert(out.end(), {'S','A','R','C'}); p16(0x14); p16(0xFEFF);
        p32(data_off + static_cast<uint32_t>(blob.size())); p32(data_off); p16(0x0100); p16(0);
        out.insert(out.end(), {'S','F','A','T'}); p16(0x0C); p16(static_cast<uint16_t>(recs.size())); p32(key);
        for (const auto& r : recs) { p32(r.h); p32(r.attr); p32(r.b); p32(r.e); }
        out.insert(out.end(), {'S','F','N','T'}); p16(0x08); p16(0);
        out.insert(out.end(), sfnt.begin(), sfnt.end());
        out.resize(data_off, 0);
        out.insert(out.end(), blob.begin(), blob.end());
        return out;
    };

    const std::vector<uint8_t> orig_lyt = {'F','L','Y','T',0x01,0x02,0x03,0x04};
    const std::vector<uint8_t> third_party_lyt = {'F','L','Y','T',0x99,0x88,0x77,0x66};
    const std::vector<uint8_t> repl_a = {'F','L','Y','T',0xAA,0xBB,0xCC,0xDD};
    const std::vector<uint8_t> repl_b = {'F','L','Y','T',0xDE,0xAD,0xBE,0xEF};
    const uint32_t orig_crc = crc32_ieee(orig_lyt.data(), orig_lyt.size());
    char crc_hex[16];
    std::snprintf(crc_hex, sizeof(crc_hex), "0x%08x", orig_crc);

    const std::vector<uint8_t> base_arc = make_simple_sarc({{"blyt/Orig.bflyt", orig_lyt}});
    const std::vector<uint8_t> modified_arc = make_simple_sarc({{"blyt/Orig.bflyt", third_party_lyt}});

    // Manifest with bulk alias, structural sarc_patches (object form), missing-member guard, and malformed hex
    const std::string man_a = std::string(R"({
      "id": "mod_a",
      "file_aliases": {
        "/Effect/BulkOnly.elf.zst": "/Effect/Base.elf.zst",
        "/Layout/Mixed.arc.zst": "/Layout/Base.arc.zst"
      },
      "sarc_patches": {
        "/Layout/Mixed.arc.zst": {
          "blyt/Orig.bflyt": { "file": "OrigA.bflyt", "base_size": 8, "base_crc32": ")") + crc_hex + R"(" },
          "blyt/Missing.bflyt": { "file": "OrigA.bflyt", "base_size": 8 },
          "blyt/BadHex.bflyt": { "file": "OrigA.bflyt", "base_crc32": "not_hex" }
        }
      }
    })";
    const std::string man_b = R"({
      "id": "mod_b",
      "sarc_patches": {
        "/Layout/Mixed.arc.zst": {
          "blyt/Orig.bflyt": "OrigB.bflyt",
          "blyt/MissingRes.bflyt": "DoesNotExist.bflyt"
        }
      }
    })";

    HostFs fs;
    fs.list_dir = [&](const std::string& dir, std::vector<HostDirEntry>& out) {
        if (dir == "/m1/GameData/Classes") { out = {{"mod_a.json", false}}; return true; }
        if (dir == "/m2/GameData/Classes") { out = {{"mod_b.json", false}}; return true; }
        return false;
    };
    fs.read_file = [&](const std::string& p, std::vector<uint8_t>& out) {
        if (p == "/m1/GameData/Classes/mod_a.json") { out.assign(man_a.begin(), man_a.end()); return true; }
        if (p == "/m1/GameData/Classes/resources/OrigA.bflyt") { out = repl_a; return true; }
        if (p == "/m2/GameData/Classes/mod_b.json") { out.assign(man_b.begin(), man_b.end()); return true; }
        if (p == "/m2/GameData/Classes/resources/OrigB.bflyt") { out = repl_b; return true; }
        return false;
    };

    // Single-mod plan: check is_bulk_target, malformed hex warning, matching vs mismatched base CRC32, missing member
    VfsOverlayPlan plan_a;
    std::string err;
    CHECK(plan_vfs_overlays({"/m1"}, fs, plan_a, &err));
    CHECK(plan_a.is_bulk_target("/Effect/BulkOnly.elf.zst"));
    CHECK(!plan_a.is_bulk_target("/Layout/Mixed.arc.zst"));  // both alias + sarc_patches => structural
    CHECK(!plan_a.is_bulk_target("/Not/Targeted.bin"));
    bool saw_bad_hex = false;
    for (const auto& w : plan_a.runtime_warnings) {
        if (w.find("malformed base_crc32") != std::string::npos) saw_bad_hex = true;
    }
    CHECK(saw_bad_hex);

    // Matching base member: Orig.bflyt warns 0 times, Missing.bflyt warns once (expected existing member)
    std::vector<uint8_t> out_match;
    std::vector<std::string> notes_match;
    auto read_orig = [&](const std::string& vp, std::vector<uint8_t>& out) {
        if (vp == "/Layout/Base.arc.zst") { out = base_arc; return true; }
        return false;
    };
    CHECK(synthesize_vfs_file(plan_a, "/Layout/Mixed.arc.zst", read_orig, out_match, &err, &notes_match));
    bool orig_warn_on_match = false, missing_warn = false;
    for (const auto& n : notes_match) {
        if (n.find("Orig.bflyt") != std::string::npos && n.find("[WARN]") != std::string::npos) orig_warn_on_match = true;
        if (n.find("Missing.bflyt") != std::string::npos && n.find("missing in base archive") != std::string::npos) missing_warn = true;
    }
    CHECK(!orig_warn_on_match);
    CHECK(missing_warn);

    // "variants": the replacement made for the incoming version of the member is used, without a warning
    {
        char crc2_hex[16];
        std::snprintf(crc2_hex, sizeof(crc2_hex), "0x%08x", crc32_ieee(third_party_lyt.data(), third_party_lyt.size()));
        const std::string man_v = std::string(R"({ "id": "mod_v", "sarc_patches": { "/Layout/V.arc.zst": {
          "blyt/Orig.bflyt": { "file": "A.bflyt", "base_size": 8, "base_crc32": ")") + crc_hex + R"(",
            "variants": [ { "file": "B.bflyt" }, { "file": "B.bflyt", "base_size": 8, "base_crc32": ")" + crc2_hex + R"(" } ] } } } })";
        HostFs vfs;
        vfs.list_dir = [&](const std::string& dir, std::vector<HostDirEntry>& out) {
            if (dir == "/v/GameData/Classes") { out = {{"mod_v.json", false}}; return true; }
            return false;
        };
        vfs.read_file = [&](const std::string& p, std::vector<uint8_t>& out) {
            if (p == "/v/GameData/Classes/mod_v.json") { out.assign(man_v.begin(), man_v.end()); return true; }
            if (p == "/v/GameData/Classes/resources/A.bflyt") { out = repl_a; return true; }
            if (p == "/v/GameData/Classes/resources/B.bflyt") { out = repl_b; return true; }
            return false;
        };
        VfsOverlayPlan plan_v;
        CHECK(plan_vfs_overlays({"/v"}, vfs, plan_v, &err));
        CHECK(plan_v.runtime_warnings.size() == 1);  // the variant without a guard is refused
        const std::vector<uint8_t> other_lyt = {'F','L','Y','T',0x55,0x55,0x55,0x55};
        const struct { const std::vector<uint8_t>& in; const std::vector<uint8_t>& want; size_t warns; } cases[] = {
            {orig_lyt, repl_a, 0}, {third_party_lyt, repl_b, 0}, {other_lyt, repl_a, 1}};
        for (const auto& c : cases) {
            const std::vector<uint8_t> arc = make_simple_sarc({{"blyt/Orig.bflyt", c.in}});
            auto rd = [&](const std::string&, std::vector<uint8_t>& out) { out = arc; return true; };
            std::vector<uint8_t> out_v;
            std::vector<std::string> notes_v;
            CHECK(synthesize_vfs_file(plan_v, "/Layout/V.arc.zst", rd, out_v, &err, &notes_v));
            CHECK(std::search(out_v.begin(), out_v.end(), c.want.begin(), c.want.end()) != out_v.end());
            size_t warns = 0;
            for (const auto& n : notes_v) warns += n.find("[WARN]") != std::string::npos;
            CHECK(warns == c.warns);
        }
    }

    // Mismatched incoming member (modified by earlier mod): warns and still applies replacement
    std::vector<uint8_t> out_mismatch;
    std::vector<std::string> notes_mismatch;
    auto read_mod = [&](const std::string& vp, std::vector<uint8_t>& out) {
        if (vp == "/Layout/Base.arc.zst") { out = modified_arc; return true; }
        return false;
    };
    CHECK(synthesize_vfs_file(plan_a, "/Layout/Mixed.arc.zst", read_mod, out_mismatch, &err, &notes_mismatch));
    bool orig_warn_on_mismatch = false;
    for (const auto& n : notes_mismatch) {
        if (n.find("Orig.bflyt") != std::string::npos && n.find("already modified") != std::string::npos) orig_warn_on_mismatch = true;
    }
    CHECK(orig_warn_on_mismatch);

    // Multi-mod duplicate sarc_patches member emits plan-time overwrite warning
    VfsOverlayPlan plan_ab;
    CHECK(plan_vfs_overlays({"/m1", "/m2"}, fs, plan_ab, &err));
    bool saw_dup_warn = false;
    for (const auto& w : plan_ab.runtime_warnings) {
        if (w.find("Orig.bflyt") != std::string::npos && w.find("overwritten by 'mod_b'") != std::string::npos &&
            w.find("previous: 'mod_a'") != std::string::npos) {
            saw_dup_warn = true;
        }
    }
    CHECK(saw_dup_warn);
}

static void test_sarc_bnsh_alignment_and_batch_group_ops() {
    // 1. SARC patching must keep BNSH and FFNT members 4 KiB aligned even when preceding members resize.
    std::vector<uint8_t> dummy_lyt(123, 0x41);
    std::vector<uint8_t> dummy_bnsh = {'B','N','S','H',0,0,0,0, 1,2,3,4, 5,6,0x0C,0};
    std::vector<uint8_t> dummy_ffnt = {'F','F','N','T', 0x10,0x20,0x30,0x40};
    std::vector<uint8_t> resized_lyt(555, 0x42);

    auto make_arc = [&](const std::vector<std::pair<std::string, std::vector<uint8_t>>>& files) {
        struct Rec { std::string name; std::vector<uint8_t> data; uint32_t h, attr, b, e; };
        const uint32_t key = 0x65;
        std::vector<Rec> recs;
        for (const auto& [nm, dt] : files) {
            uint32_t h = 0;
            for (unsigned char c : nm) h = h * key + c;
            recs.push_back({nm, dt, h, 0, 0, 0});
        }
        std::stable_sort(recs.begin(), recs.end(), [](const Rec& a, const Rec& b) { return a.h < b.h; });
        std::vector<uint8_t> sfnt;
        for (auto& r : recs) {
            r.attr = (1u << 24) | static_cast<uint32_t>(sfnt.size() / 4u);
            sfnt.insert(sfnt.end(), r.name.begin(), r.name.end());
            sfnt.push_back(0);
            while (sfnt.size() & 3u) sfnt.push_back(0);
        }
        uint32_t data_off = 0x1000;
        std::vector<uint8_t> blob;
        for (auto& r : recs) {
            while (blob.size() & 0xFFFu) blob.push_back(0);
            r.b = static_cast<uint32_t>(blob.size());
            blob.insert(blob.end(), r.data.begin(), r.data.end());
            r.e = static_cast<uint32_t>(blob.size());
        }
        std::vector<uint8_t> arc;
        auto pu16 = [&](uint16_t v) { arc.push_back(v & 0xFF); arc.push_back((v >> 8) & 0xFF); };
        auto pu32 = [&](uint32_t v) { for (int i = 0; i < 4; ++i) arc.push_back((v >> (i * 8)) & 0xFF); };
        uint32_t fsz = data_off + static_cast<uint32_t>(blob.size());
        arc.insert(arc.end(), {'S','A','R','C'}); pu16(0x14); pu16(0xFEFF); pu32(fsz); pu32(data_off); pu16(0x0100); pu16(0);
        arc.insert(arc.end(), {'S','F','A','T'}); pu16(0x0C); pu16(static_cast<uint16_t>(recs.size())); pu32(key);
        for (const auto& r : recs) { pu32(r.h); pu32(r.attr); pu32(r.b); pu32(r.e); }
        arc.insert(arc.end(), {'S','F','N','T'}); pu16(0x08); pu16(0);
        arc.insert(arc.end(), sfnt.begin(), sfnt.end());
        arc.resize(data_off, 0);
        arc.insert(arc.end(), blob.begin(), blob.end());
        return arc;
    };

    std::vector<uint8_t> base_arc = make_arc({
        {"blyt/A.bflyt", dummy_lyt},
        {"bgsh/__ArchiveShader.bnsh", dummy_bnsh},
        {"font/Main.bffnt", dummy_ffnt},
    });
    std::vector<uint8_t> out_arc;
    std::string err;
    CHECK(patch_sarc_files(base_arc, {{"blyt/A.bflyt", resized_lyt}, {"blyt/B.bflyt", {1,2,3,4,5}}}, out_arc, &err));
    auto u16 = [&](size_t o) { return static_cast<uint16_t>(out_arc[o] | (out_arc[o+1] << 8)); };
    auto u32 = [&](size_t o) {
        return static_cast<uint32_t>(out_arc[o] | (out_arc[o+1] << 8) | (out_arc[o+2] << 16) | (out_arc[o+3] << 24));
    };
    uint32_t data_off = u32(0x0C);
    uint16_t cnt = u16(0x14 + 6);
    CHECK(cnt == 4);
    size_t sfnt_off = 0x14 + 0x0C + cnt * 0x10;
    bool checked_bnsh = false, checked_ffnt = false;
    for (uint16_t i = 0; i < cnt; ++i) {
        size_t no = 0x14 + 0x0C + i * 0x10;
        uint32_t attr = u32(no + 4), b = u32(no + 8), e = u32(no + 12);
        const char* nm = reinterpret_cast<const char*>(out_arc.data() + sfnt_off + 8 + (attr & 0xFFFFFFu) * 4u);
        std::vector<uint8_t> payload(out_arc.begin() + data_off + b, out_arc.begin() + data_off + e);
        if (std::string(nm) == "bgsh/__ArchiveShader.bnsh") {
            CHECK(((data_off + b) & 0xFFFu) == 0);
            CHECK(payload == dummy_bnsh);
            checked_bnsh = true;
        } else if (std::string(nm) == "font/Main.bffnt") {
            CHECK(((data_off + b) & 0xFFFu) == 0);
            CHECK(payload == dummy_ffnt);
            checked_ffnt = true;
        }
    }
    CHECK(checked_bnsh && checked_ffnt);

    // 2. PATCH_GROUP_ROW_WHERE "occurrence" filter + batched APPEND_GROUP_ROWS
    GameTable shop;
    shop.name = "Shop";
    shop.version = (2ULL << 32) | 0x20251201ULL;
    shop.grouped = true;
    shop.row_size = 48;
    shop.fields = {
        {"Item", "string", 8, 32},
        {"Stock", "s32", 4, 40},
        {"Flag", "s32", 4, 44},
    };
    TableGroup sg0;
    sg0.key = "Shop_A";
    sg0.index = 0;
    sg0.count = 2;
    shop.groups.push_back(sg0);
    auto mk_shop_row = [&](int idx, int sub, const std::string& item, int stock, int flag) {
        TableRow r;
        r.key = "Shop_A"; r.group = "Shop_A"; r.index = idx; r.sub = sub;
        r.values = {TableValue::make_string(item), TableValue::make_int(stock), TableValue::make_int(flag)};
        return r;
    };
    // Duplicate item IID_Seal in Shop_A (occurrence 0 = tier 1, occurrence 1 = tier 2)
    shop.rows = {mk_shop_row(0, 0, "IID_Seal", 3, 1), mk_shop_row(1, 1, "IID_Seal", 5, 2)};
    shop.renumber_group(0);
    std::vector<uint8_t> shop_bytes = GameTable::write_sheets({shop});

    std::map<std::string, std::string> files;
    files["/ov/GameData/Classes/batch_mod.json"] = R"({
      "id": "batch_mod",
      "table_patches": {
        "/GameData/ShopTest.bin": [
          { "op": "PATCH_GROUP_ROW_WHERE", "sheet": 0, "group": "Shop_A",
            "match_column": "Item", "equals": "IID_Seal", "occurrence": 0,
            "columns": { "Stock": 99 } },
          { "op": "APPEND_GROUP_ROWS", "sheet": 0, "group": "Shop_A",
            "clone_group_index": 0,
            "rows": [
              { "Item": "IID_New1", "Stock": 10 },
              { "_row_key": "CustomRow_Tag2", "Item": "IID_New2", "Stock": 20, "Flag": 7 }
            ] },
          { "op": "APPEND_GROUP_ROWS", "sheet": 0, "group": "Shop_New",
            "rows": [
              { "Item": "IID_Fresh", "Stock": 1, "Flag": 3 }
            ] },
          { "op": "SET_GROUP_ROWS", "sheet": 0, "group": "Shop_CustomKeys", "proto_group": "Shop_A",
            "rows": [
              { "_row_key": "SpecialKey_01", "Item": "IID_Custom1", "Stock": 2, "Flag": 4 },
              { "Item": "IID_DefaultKey", "Stock": 3, "Flag": 5 }
            ] }
        ]
      }
    })";
    HostFs fs;
    fs.read_file = [&](const std::string& p, std::vector<uint8_t>& out) {
        auto it = files.find(p);
        if (it == files.end()) return false;
        out.assign(it->second.begin(), it->second.end());
        return true;
    };
    fs.list_dir = [&](const std::string& d, std::vector<HostDirEntry>& out) {
        if (d == "/ov/GameData/Classes") { out.push_back({"batch_mod.json", false}); return true; }
        return false;
    };

    VfsOverlayPlan plan;
    CHECK(plan_vfs_overlays({"/ov"}, fs, plan, &err));
    CHECK(plan.targets("/GameData/ShopTest.bin"));
    std::vector<uint8_t> synth;
    CHECK(synthesize_vfs_file(plan, "/GameData/ShopTest.bin",
                              [&](const std::string& p, std::vector<uint8_t>& b) {
                                  if (p != "/GameData/ShopTest.bin") return false;
                                  b = shop_bytes; return true;
                              },
                              synth, &err));
    std::vector<GameTable> res;
    CHECK(GameTable::read_sheets(synth, res, true, &err));
    CHECK(res.size() == 1 && res[0].groups.size() == 3 && res[0].rows.size() == 7);
    if (res.size() == 1 && res[0].rows.size() == 7) {
        // Occurrence 0 patched to Stock=99; occurrence 1 untouched at Stock=5!
        CHECK(res[0].rows[0].values[0].str_val == "IID_Seal" && res[0].rows[0].values[1].int_val == 99);
        CHECK(res[0].rows[1].values[0].str_val == "IID_Seal" && res[0].rows[1].values[1].int_val == 5);
        // Batched APPEND_GROUP_ROWS cloned Flag=1 from group row 0 for IID_New1 and overrode Flag=7 + custom _row_key for IID_New2
        CHECK(res[0].rows[2].key == "Shop_A" && res[0].rows[2].values[0].str_val == "IID_New1" && res[0].rows[2].values[1].int_val == 10 && res[0].rows[2].values[2].int_val == 1);
        CHECK(res[0].rows[3].key == "CustomRow_Tag2" && res[0].rows[3].group == "Shop_A" && res[0].rows[3].values[0].str_val == "IID_New2" && res[0].rows[3].values[1].int_val == 20 && res[0].rows[3].values[2].int_val == 7);
        // New group Shop_New created cleanly
        CHECK(res[0].groups[1].key == "Shop_New" && res[0].groups[1].count == 1);
        CHECK(res[0].rows[4].key == "Shop_New" && res[0].rows[4].group == "Shop_New" && res[0].rows[4].values[0].str_val == "IID_Fresh" && res[0].rows[4].values[2].int_val == 3);
        // SET_GROUP_ROWS preserves optional per-row _row_key and defaults omitted keys to group name
        CHECK(res[0].groups[2].key == "Shop_CustomKeys" && res[0].groups[2].count == 2);
        CHECK(res[0].rows[5].key == "SpecialKey_01" && res[0].rows[5].group == "Shop_CustomKeys" && res[0].rows[5].values[0].str_val == "IID_Custom1");
        CHECK(res[0].rows[6].key == "Shop_CustomKeys" && res[0].rows[6].group == "Shop_CustomKeys" && res[0].rows[6].values[0].str_val == "IID_DefaultKey");
    }
}

static void test_runtime_status_service_abi() {
    static_assert(sizeof(FefwRuntimeStatusV1) == 24, "FefwRuntimeStatusV1 ABI size");
    static_assert(offsetof(FefwRuntimeStatusV1, version) == 0, "version offset");
    static_assert(offsetof(FefwRuntimeStatusV1, size) == 4, "size offset");
    static_assert(offsetof(FefwRuntimeStatusV1, dynpatch_required) == 8, "dynpatch_required offset");
    static_assert(offsetof(FefwRuntimeStatusV1, dynpatch_available) == 9, "dynpatch_available offset");
    static_assert(offsetof(FefwRuntimeStatusV1, skipped_plugin_count) == 10, "skipped_plugin_count offset");
    static_assert(offsetof(FefwRuntimeStatusV1, loaded_plugin_count) == 12, "loaded_plugin_count offset");
    static_assert(offsetof(FefwRuntimeStatusV1, static_mid_hook_count) == 14, "static_mid_hook_count offset");
    static_assert(offsetof(FefwRuntimeStatusV1, runtime_alert) == 16, "runtime_alert offset");

    FefwRuntimeStatusV1 st{};
    st.version = 1u;
    st.size = sizeof(FefwRuntimeStatusV1);
    st.dynpatch_required = 1u;
    st.dynpatch_available = 0u;
    st.skipped_plugin_count = 7u;
    st.loaded_plugin_count = 1u;
    st.static_mid_hook_count = 74u;
    st.runtime_alert = "patch main.npdm for code mods";

    fefw_foundation::ServiceRegistry reg;
    CHECK(reg.register_service(FEFW_RUNTIME_STATUS_SERVICE_V1, &st) == 1);
    auto* got = static_cast<const FefwRuntimeStatusV1*>(reg.get_service(FEFW_RUNTIME_STATUS_SERVICE_V1));
    CHECK(got == &st);
    CHECK(got->version == 1u);
    CHECK(got->size == sizeof(FefwRuntimeStatusV1));
    CHECK(got->dynpatch_required == 1u && got->dynpatch_available == 0u);
    CHECK(got->skipped_plugin_count == 7u && got->loaded_plugin_count == 1u);
    CHECK(got->static_mid_hook_count == 74u);
    CHECK(std::string(got->runtime_alert) == "patch main.npdm for code mods");
}

static void test_dynpatch_aslr_span_exclusion() {
    using namespace fefw_foundation::dynpatch;

    // 1. Typical 39-bit Horizon OS layout: AslrRegion contains AliasRegion and HeapRegion carved out of it.
    //    SharedCode / AliasCode / CodeMemory mappings MUST avoid both AliasRegion and HeapRegion.
    const VaSpan aslr_block{0x08000000ull, 0x4000000000ull};
    const VaSpan excl_alias{0x1000000000ull, 0x2000000000ull};
    const VaSpan excl_heap{0x2000000000ull, 0x2800000000ull};
    const VaSpan excl_rx{0x08000000ull, 0x08010000ull};
    const VaSpan excludes[3] = {excl_alias, excl_heap, excl_rx};

    VaSpan out[16];
    size_t n = subtract_va_spans(aslr_block, excludes, 3, out, 16);
    CHECK(n == 2);
    if (n == 2) {
        CHECK(out[0].lo == 0x08010000ull && out[0].hi == 0x1000000000ull);
        CHECK(out[1].lo == 0x2800000000ull && out[1].hi == 0x4000000000ull);
    }
    CHECK(pick_va_gap(out, n, 0x1000, false) == 0x08010000ull);
    CHECK(pick_va_gap(out, n, 0x10000, true) == 0x4000000000ull - 0x10000ull);

    // 2. Regression: a free block wholly inside AliasRegion or HeapRegion must yield 0 valid spans
    //    (passing AliasRegion to svcMapProcessMemory triggers ResultInvalidMemoryRegion 0xDC01 on HOS/Eden/Ryujinx).
    CHECK(subtract_va_spans({0x1000000000ull, 0x1000200000ull}, excludes, 2, out, 16) == 0);
    CHECK(subtract_va_spans({0x2000000000ull, 0x2000200000ull}, excludes, 2, out, 16) == 0);

    // 3. Unaligned exclusion boundaries must round defensively (lower cut down, upper cut up) to 4 KiB pages.
    const VaSpan unaligned_excl[1] = {{0x08001234ull, 0x08002ABCull}};
    n = subtract_va_spans({0x08000000ull, 0x08005000ull}, unaligned_excl, 1, out, 16);
    CHECK(n == 2);
    if (n == 2) {
        CHECK(out[0].lo == 0x08000000ull && out[0].hi == 0x08001000ull);
        CHECK(out[1].lo == 0x08003000ull && out[1].hi == 0x08005000ull);
    }
    CHECK(pick_va_gap(out, n, 0x2000, false) == 0x08003000ull);
    CHECK(pick_va_gap(out, n, 0x3000, false) == 0ull);
}

static void test_lifted_site_table_paths() {
    using fefw_foundation::lifted_site_table_paths;
    using Paths = std::vector<std::string>;
    CHECK((lifted_site_table_paths("C:\\g\\fefw.exe", "fefw") ==
           Paths{"C:\\g/fefw.sites", "C:\\g/ObeliskChamber.sites"}));
    // ObeliskChamber names the list after itself; a fefw.sites beside it belongs to another runtime
    CHECK((lifted_site_table_paths("C:\\g\\ObeliskChamber.exe", "fefw") ==
           Paths{"C:\\g/ObeliskChamber.sites", "C:\\g/fefw.sites"}));
    CHECK((lifted_site_table_paths("/opt/g.v2/renamed", "fefw") ==
           Paths{"/opt/g.v2/renamed.sites", "/opt/g.v2/fefw.sites", "/opt/g.v2/ObeliskChamber.sites"}));
    CHECK(lifted_site_table_paths("", "fefw").empty());
}

// Two mods extend one file through the overlay; `third_party` stands for a whole-file replacement below them.
static std::vector<uint8_t> overlay_two_mods(const std::string& target, const std::string& json_a,
                                             const std::string& json_b, const std::vector<uint8_t>& third_party) {
    HostFs fs;
    fs.read_file = [&](const std::string& p, std::vector<uint8_t>& out) {
        const std::string* s = p == "/m1/GameData/Classes/a.json" ? &json_a
                             : p == "/m2/GameData/Classes/b.json" ? &json_b : nullptr;
        if (!s) return false;
        out.assign(s->begin(), s->end());
        return true;
    };
    fs.list_dir = [&](const std::string& d, std::vector<HostDirEntry>& out) {
        out.clear();
        if (d == "/m1/GameData/Classes") out.push_back(HostDirEntry{"a.json", false});
        if (d == "/m2/GameData/Classes") out.push_back(HostDirEntry{"b.json", false});
        return !out.empty();
    };
    VfsOverlayPlan plan;
    std::string err;
    std::vector<uint8_t> out;
    CHECK(plan_vfs_overlays({"/m1", "/m2"}, fs, plan, &err));
    CHECK(plan.targets(target) && !plan.is_bulk_target(target));
    auto read_base = [&](const std::string& vp, std::vector<uint8_t>& o) {
        o = third_party;
        return vp == target;
    };
    CHECK(synthesize_vfs_file(plan, target, read_base, out, &err));
    return out;
}

static bool contains(const std::vector<uint8_t>& b, const std::string& s) {
    return std::search(b.begin(), b.end(), s.begin(), s.end()) != b.end();
}

static void test_bfcpx_patches_stack() {
    std::vector<uint8_t> base = {'F', 'C', 'P', 'X', 0xFF, 0xFE, 0x14, 0, 0, 0, 3, 9};
    for (uint32_t v : {0u, 1u, 4u, 0u, 0x20u, 2u, 0x10u, 0u, 0xDFFFu, 0xE240u, 0xFFFFu}) put_u32(base, v);
    for (char c : std::string("__A.bffnt")) base.push_back(static_cast<uint8_t>(c));
    base.resize(base.size() + 3, 0);
    for (int i = 0; i < 4; ++i) base[12 + i] = static_cast<uint8_t>(base.size() >> (8 * i));

    const auto out = overlay_two_mods("/Font/X.bfcpx",
        R"({"id":"a","bfcpx_patches":{"/Font/X.bfcpx":{"fallback_fonts":["__B.bffnt"]}}})",
        R"({"id":"b","bfcpx_patches":{"/Font/X.bfcpx":{"fallback_fonts":["__B.bffnt","__C.bffnt"]}}})", base);
    CHECK(get_u32(out, 12) == out.size());
    // root pair {pair {A, B}, C}: A keeps priority, the duplicate B is added once.
    const size_t root = 0x18;
    CHECK(get_u32(out, root) == 2);
    const size_t inner = root + get_u32(out, root + 4), c = root + get_u32(out, root + 8);
    CHECK(get_u32(out, inner) == 2 && get_u32(out, c) == 0);
    const size_t a = inner + get_u32(out, inner + 4), b = inner + get_u32(out, inner + 8);
    auto name = [&](size_t n) { return std::string(reinterpret_cast<const char*>(out.data() + n + get_u32(out, n + 4))); };
    CHECK(name(a) == "__A.bffnt" && name(b) == "__B.bffnt" && name(c) == "__C.bffnt");
    std::vector<uint8_t> bad(base.begin(), base.begin() + 0x30), x;
    CHECK(!patch_bfcpx_fallback(bad, {"__B.bffnt"}, x));
}

static uint32_t ut_fnv1(const uint8_t* p, size_t n) {
    uint32_t h = 0x811C9DC5u;
    while (n--) h = (h * 0x01000193u) ^ *p++;
    return h;
}

static void test_bprop_patches_stack() {
    // Empty list "Item": root node -> directory {hash("Item"), count}
    std::vector<uint8_t> base;
    const std::string item = "Item";
    for (uint32_t v : {0xCDEFBCDDu, 16u, 0u, 0u, 0u, 0u, 0u, 0u, 40u | 1u << 24, 0u}) put_u32(base, v);
    put_u32(base, ut_fnv1(reinterpret_cast<const uint8_t*>(item.data()), item.size()));
    put_u32(base, 36);
    const uint32_t sum = ut_fnv1(base.data() + 32, base.size() - 32);
    for (int i = 0; i < 4; ++i) base[8 + i] = static_cast<uint8_t>(sum >> (8 * i));

    const auto out = overlay_two_mods("/P/X.bprop",
        R"({"id":"a","bprop_patches":{"/P/X.bprop":{"unique_key":"Name","append":{"Item":[
            {"Name":"FromA","Speed":{"f32":1.5},"Hit":{"Signals":[{"Command":6}]}}]}}}})",
        R"({"id":"b","bprop_patches":{"/P/X.bprop":{"unique_key":"Name","append":{"Item":[
            {"Name":"FromA"},{"Name":"FromB"}]}}}})", base);
    CHECK(get_u32(out, 4) == out.size() - 32);
    CHECK(get_u32(out, 8) == ut_fnv1(out.data() + 32, out.size() - 32));
    CHECK(get_u32(out, 36) == 2);                 // duplicate name skipped
    CHECK(get_u32(out, 32) >> 24 == 3);           // Item, Item[0], Item[1]
    CHECK(contains(out, "FromA") && contains(out, "FromB"));
    std::vector<uint8_t> broken = out, x;
    broken.back() ^= 1;
    CHECK(!patch_bprop_lists(broken, {BpropListAppend{"Item", "", {}}}, x));  // checksum
    CHECK(!patch_bprop_lists(out, {BpropListAppend{"Nope", "", {}}}, x));
}

// Minimal relocatable ELF: one data section, .rodata.str1.1, one global OBJECT symbol per entry of `syms`.
struct UtSym { std::string name; uint64_t value, size; };
struct UtRel { uint64_t offset; bool to_string; uint64_t addend; };
static std::vector<uint8_t> make_data_elf(const std::string& sec, const std::vector<uint8_t>& data,
                                          const std::string& strings, const std::vector<UtSym>& syms,
                                          const std::vector<UtRel>& rels) {
    auto put64 = [](std::vector<uint8_t>& v, uint64_t x) { for (int i = 0; i < 8; ++i) v.push_back(uint8_t(x >> (8 * i))); };
    auto put16 = [](std::vector<uint8_t>& v, uint16_t x) { v.push_back(uint8_t(x)); v.push_back(uint8_t(x >> 8)); };
    std::string names(1, '\0');
    auto name = [&](const std::string& s) { uint32_t o = uint32_t(names.size()); names += s; names += '\0'; return o; };
    std::vector<uint8_t> sym(24, 0), rela;
    auto add_sym = [&](uint32_t n, uint8_t info, uint16_t shndx, uint64_t v, uint64_t sz) {
        put_u32(sym, n); sym.push_back(info); sym.push_back(0); put16(sym, shndx); put64(sym, v); put64(sym, sz);
    };
    add_sym(0, 3, 1, 0, 0);
    add_sym(0, 3, 2, 0, 0);
    for (const auto& s : syms) add_sym(name(s.name), 0x11, 1, s.value, s.size);
    for (const auto& r : rels) { put64(rela, r.offset); put64(rela, uint64_t(r.to_string ? 2 : 1) << 32 | 257); put64(rela, r.addend); }
    const uint32_t n1 = name(sec), n2 = name(".rodata.str1.1"), n3 = name(".rela" + sec), n4 = name(".symtab"), n5 = name(".strtab");
    std::vector<uint8_t> out(64, 0), sh(64, 0);
    auto section = [&](uint32_t n, uint32_t type, const std::vector<uint8_t>& body, uint32_t link, uint32_t info, uint64_t align) {
        while (out.size() % align) out.push_back(0);
        put_u32(sh, n); put_u32(sh, type); put64(sh, 0); put64(sh, 0); put64(sh, out.size()); put64(sh, body.size());
        put_u32(sh, link); put_u32(sh, info); put64(sh, align); put64(sh, 0);
        out.insert(out.end(), body.begin(), body.end());
    };
    section(n1, 1, data, 0, 0, 8);
    section(n2, 1, {strings.begin(), strings.end()}, 0, 0, 1);
    section(n3, 4, rela, 4, 1, 8);
    section(n4, 2, sym, 5, 3, 8);
    section(n5, 3, {names.begin(), names.end()}, 0, 0, 1);
    while (out.size() % 8) out.push_back(0);
    const uint64_t shoff = out.size();
    out.insert(out.end(), sh.begin(), sh.end());
    std::memcpy(out.data(), "\x7f" "ELF\x02\x01\x01", 7);
    out[0x10] = 1; out[0x12] = 183; out[0x34] = 64; out[0x3A] = 64; out[0x3C] = 6; out[0x3E] = 5;
    std::memcpy(out.data() + 0x28, &shoff, 8);
    return out;
}

static uint64_t ut_u64(const std::vector<uint8_t>& b, uint64_t o) {
    uint64_t v = 0;
    CHECK(o + 8 <= b.size());
    if (o + 8 <= b.size()) std::memcpy(&v, b.data() + o, 8);
    return v;
}

// Reads back what a loader sees: data bytes with every relocation resolved to (section, offset).
struct UtElfView {
    std::vector<uint8_t> data, strings;
    std::map<uint64_t, std::pair<bool, uint64_t>> ptr;
    std::map<std::string, std::pair<uint64_t, uint64_t>> sym;
    explicit UtElfView(const std::vector<uint8_t>& b) {
        const uint64_t sh = ut_u64(b, 0x28);
        auto body = [&](int i) {
            const uint64_t o = ut_u64(b, sh + i * 64 + 24), n = ut_u64(b, sh + i * 64 + 32);
            return std::vector<uint8_t>(b.begin() + std::ptrdiff_t(o), b.begin() + std::ptrdiff_t(o + n));
        };
        data = body(1); strings = body(2);
        const auto rela = body(3), st = body(4), names = body(5);
        for (size_t o = 0; o < rela.size(); o += 24) {
            CHECK(ptr.emplace(ut_u64(rela, o), std::make_pair((ut_u64(rela, o + 8) >> 32) == 2, ut_u64(rela, o + 16))).second);
        }
        for (size_t o = 72; o < st.size(); o += 24) {
            sym[reinterpret_cast<const char*>(names.data() + get_u32(st, o))] = {ut_u64(st, o + 8), ut_u64(st, o + 16)};
        }
    }
    std::string str(uint64_t off) const {
        auto it = ptr.find(off);
        return it != ptr.end() && it->second.first ? reinterpret_cast<const char*>(strings.data() + it->second.second) : "?";
    }
};

static MaplObject ut_object(const char* name, const char* model, const char* donor) {
    MaplObject o;
    o.name = name;
    o.model = model;
    o.clone_from_model = donor;
    return o;
}

static void test_mapl_patches_stack() {
    // version, groups, count = 1, pad | one 56-byte transform | s_data[1] | 8 bytes behind it (s_mapInfo)
    std::vector<uint8_t> rd(16 + 56 + 48 + 8, 0);
    rd[0] = 7; rd[8] = 1; rd[72 + 24] = 0xFF; rd[72 + 36] = 1; rd[120] = 0x55;
    const std::string strs = std::string("Orig") + '\0' + "Root" + '\0' + "M_A" + '\0' + "High" + '\0';
    const auto base = make_data_elf(".rodata", rd, strs,
        {{"_ZN5world4data9s_dataNumE", 8, 4}, {"_ZN5world4data6s_dataE", 72, 48}, {"_ZN5world4data9s_mapInfoE", 120, 8}},
        {{16, true, 14}, {24, true, 14}, {72, true, 0}, {80, true, 5}, {88, true, 10}, {112, false, 16}});
    const auto out = overlay_two_mods("/Map/X.mapl",
        R"({"id":"a","mapl_patches":{"/Map/X.mapl":{"append_objects":[
            {"name":"NewA","model":"M_B","clone_from_model":"M_A","pos":[1,2.5,-3]}]}}})",
        R"({"id":"b","mapl_patches":{"/Map/X.mapl":{"append_objects":[
            {"name":"Bad","model":"M_X","clone_from_model":"Missing"},
            {"name":"NewA","model":"M_B","clone_from_model":"M_A"},
            {"name":"NewB","model":"M_C","clone_from_model":"M_B","rot":[0,90,0]}]}}})", base);
    const UtElfView v(out);
    CHECK(get_u32(v.data, 8) == 3);
    const auto arr = v.sym.at("_ZN5world4data6s_dataE");
    CHECK(arr.second == 3 * 48);
    const char* want[3][2] = {{"Orig", "M_A"}, {"NewA", "M_B"}, {"NewB", "M_C"}};
    for (int i = 0; i < 3; ++i) {
        const uint64_t o = arr.first + i * 48;
        CHECK(v.str(o) == want[i][0] && v.str(o + 8) == "Root" && v.str(o + 16) == want[i][1]);
        CHECK(v.data[o + 24] == 0xFF && get_u32(v.data, o + 36) == 1);
        const uint64_t srt = v.ptr.at(o + 40).second;
        CHECK(v.str(srt) == "High");
        float f[9];
        std::memcpy(f, v.data.data() + srt + 16, sizeof(f));
        if (i == 1) CHECK(f[0] == 1.0f && f[1] == 2.5f && f[2] == -3.0f && f[6] == 1.0f);
        if (i == 2) CHECK(f[4] == 90.0f);
    }
    CHECK(v.sym.at("_ZN5world4data9s_mapInfoE").first == 120 && v.data[120] == 0x55);  // neighbours stay
    std::vector<uint8_t> x;
    CHECK(!patch_mapl_objects(base, {ut_object("N", "M", "Missing")}, x));
    CHECK(!patch_mapl_objects(std::vector<uint8_t>(base.begin(), base.begin() + 80), {ut_object("N", "M", "M_A")}, x));
}

static void test_voice_bank_patches_stack() {
    // {ptr singles, 1} | group[1] | {ptr groups, 1} | single[1] | variants[1]
    const uint64_t g = 16, gl = 576, s = 592, var = 1120;
    std::vector<uint8_t> d(var + 528, 0);
    d[8] = 1; d[gl + 8] = 1; d[g + 552] = 1; d[s] = 1; d[s + 32] = 2; d[s + 100] = 0x77;
    const std::string strs = std::string("V_Abc0_Hit") + '\0' + "V_Abc0_Hit_00" + '\0' + "V_Abc0_Hurt_01" + '\0';
    const auto base = make_data_elf(".data", d, strs,
        {{"_ZN3snd4data15s_voiceDataListE", 0, 16}, {"_ZN3snd4data18s_seqVoiceDataListE", gl, 16}},
        {{0, false, s}, {g + 40, true, 0}, {g + 544, false, var}, {gl, false, g}, {s + 24, true, 25}, {var + 24, true, 11}});
    const auto out = overlay_two_mods("/S/X.elf",
        R"({"id":"a","voice_bank_patches":{"/S/X.elf":[{"clone_from":"Abc0","name":"Xyz0"}]}})",
        R"({"id":"b","voice_bank_patches":{"/S/X.elf":[{"clone_from":"Abc0","name":"Xyz0"},{"clone_from":"Abc0","name":"Qrs0"}]}})",
        base);
    const UtElfView v(out);
    CHECK(ut_u64(v.data, 8) == 3 && ut_u64(v.data, gl + 8) == 3);
    const uint64_t singles = v.ptr.at(0).second, groups = v.ptr.at(gl).second;
    const char* ids[3] = {"Abc0", "Xyz0", "Qrs0"};
    std::set<uint64_t> keys;
    for (int i = 0; i < 3; ++i) {
        const uint64_t so = singles + i * 528, go = groups + i * 560;
        CHECK(v.str(so + 24) == std::string("V_") + ids[i] + "_Hurt_01" && v.data[so + 100] == 0x77);
        CHECK(v.str(go + 40) == std::string("V_") + ids[i] + "_Hit" && ut_u64(v.data, go + 552) == 1);
        CHECK(v.str(v.ptr.at(go + 544).second + 24) == std::string("V_") + ids[i] + "_Hit_00");
        CHECK(keys.insert(ut_u64(v.data, so + 32)).second);
        if (i) CHECK(ut_u64(v.data, so) != ut_u64(v.data, so + 32) && ut_u64(v.data, go) == ut_u64(v.data, go + 48));
    }
    std::vector<uint8_t> x;
    CHECK(!patch_voice_bank(base, {VoiceBankClone{"None", "New0"}}, x));
}

static void test_effect_data_patches_stack() {
    // Build a minimal data_effect.elf matching the real section layout:
    //   .rodata.str1.1 (sec 1), .rodata (sec 2), .data (sec 3), .rela.rodata (sec 4),
    //   .rela.data (sec 5), .symtab (sec 6), .strtab (sec 7), .shstrtab (sec 8).
    auto put32 = [](std::vector<uint8_t>& b, uint32_t v) {
        for (int i = 0; i < 4; ++i) b.push_back(static_cast<uint8_t>(v >> (i * 8)));
    };
    auto put64 = [](std::vector<uint8_t>& b, uint64_t v) {
        for (int i = 0; i < 8; ++i) b.push_back(static_cast<uint8_t>(v >> (i * 8)));
    };
    std::string strs = std::string("Eff_Base") + '\0' + "Cat_Base" + '\0' + "SE_Base" + '\0';
    std::vector<uint8_t> ro(336 + 8, 0);
    ro[0x78] = 1;  // category bit 0
    uint32_t one_f = 0x3f800000u;
    std::memcpy(ro.data() + 0xFC, &one_f, 4);
    std::memcpy(ro.data() + 0x100, &one_f, 4);
    std::memcpy(ro.data() + 0x104, &one_f, 4);
    uint32_t one = 1;
    std::memcpy(ro.data() + 336, &one, 4);      // s_dataCount = 1
    std::memcpy(ro.data() + 340, &one, 4);      // s_categoryCount = 1
    std::vector<uint8_t> da(8, 0);

    std::vector<uint8_t> rela_ro, rela_da;
    auto add_rel = [&](std::vector<uint8_t>& r, uint64_t off, uint32_t sym, int64_t add) {
        put64(r, off);
        put64(r, (static_cast<uint64_t>(sym) << 32) | 257ull);
        put64(r, static_cast<uint64_t>(add));
    };
    // sym 1 = .rodata.str1.1 section sym
    add_rel(rela_ro, 0x00, 1, 0);   // name = "Eff_Base"
    add_rel(rela_ro, 0x08, 1, 0);   // eset = "Eff_Base"
    add_rel(rela_ro, 0x60, 1, 18);  // se = "SE_Base"
    add_rel(rela_da, 0x00, 1, 9);   // cat[0] = "Cat_Base"

    std::string symstr(1, '\0');
    auto add_symstr = [&](const char* s) -> uint32_t {
        uint32_t o = static_cast<uint32_t>(symstr.size());
        symstr.append(s);
        symstr.push_back('\0');
        return o;
    };
    std::vector<uint8_t> symtab;
    auto add_sym = [&](uint32_t name, uint8_t info, uint16_t shndx, uint64_t val, uint64_t sz) {
        put32(symtab, name);
        symtab.push_back(info);
        symtab.push_back(0);
        symtab.push_back(static_cast<uint8_t>(shndx & 0xFF));
        symtab.push_back(static_cast<uint8_t>(shndx >> 8));
        put64(symtab, val);
        put64(symtab, sz);
    };
    add_sym(0, 0, 0, 0, 0);                                                      // 0: null
    add_sym(0, 3, 1, 0, 0);                                                      // 1: STT_SECTION .rodata.str1.1
    add_sym(add_symstr("_ZN3eft4data6s_dataE"), 0x11, 2, 0, 336);                // 2
    add_sym(add_symstr("_ZN3eft4data11s_dataCountE"), 0x11, 2, 336, 4);          // 3
    add_sym(add_symstr("_ZN3eft4data15s_categoryCountE"), 0x11, 2, 340, 4);      // 4
    add_sym(add_symstr("_ZN3eft4data10s_categoryE"), 0x11, 3, 0, 8);             // 5

    std::string shstr(1, '\0');
    auto add_shstr = [&](const char* s) -> uint32_t {
        uint32_t o = static_cast<uint32_t>(shstr.size());
        shstr.append(s);
        shstr.push_back('\0');
        return o;
    };
    struct S { uint32_t n, t, l, i; uint64_t f, al, es; std::vector<uint8_t> d; };
    std::vector<S> secs = {
        {0, 0, 0, 0, 0, 0, 0, {}},
        {add_shstr(".rodata.str1.1"), 1, 0, 0, 0x32, 1, 1, std::vector<uint8_t>(strs.begin(), strs.end())},
        {add_shstr(".rodata"), 1, 0, 0, 0x02, 8, 0, ro},
        {add_shstr(".data"), 1, 0, 0, 0x03, 8, 0, da},
        {add_shstr(".rela.rodata"), 4, 6, 2, 0x40, 8, 24, rela_ro},
        {add_shstr(".rela.data"), 4, 6, 3, 0x40, 8, 24, rela_da},
        {add_shstr(".symtab"), 2, 7, 2, 0, 8, 24, symtab},
        {add_shstr(".strtab"), 3, 0, 0, 0, 1, 0, std::vector<uint8_t>(symstr.begin(), symstr.end())},
        {add_shstr(".shstrtab"), 3, 0, 0, 0, 1, 0, {}},
    };
    secs.back().d.assign(shstr.begin(), shstr.end());

    std::vector<uint8_t> base(64, 0);
    std::memcpy(base.data(), "\x7f" "ELF\x02\x01\x01", 7);
    base[0x10] = 1; base[0x12] = 183; base[0x14] = 1;
    base[0x34] = 64; base[0x3A] = 64; base[0x3C] = static_cast<uint8_t>(secs.size()); base[0x3E] = 8;
    std::vector<uint64_t> offs(secs.size(), 0);
    for (size_t i = 1; i < secs.size(); ++i) {
        while (base.size() % 8) base.push_back(0);
        offs[i] = base.size();
        base.insert(base.end(), secs[i].d.begin(), secs[i].d.end());
    }
    while (base.size() % 8) base.push_back(0);
    uint64_t shoff = base.size();
    std::memcpy(base.data() + 0x28, &shoff, 8);
    for (size_t i = 0; i < secs.size(); ++i) {
        put32(base, secs[i].n); put32(base, secs[i].t); put64(base, secs[i].f); put64(base, 0);
        put64(base, offs[i]); put64(base, secs[i].d.size()); put32(base, secs[i].l); put32(base, secs[i].i);
        put64(base, secs[i].al); put64(base, secs[i].es);
    }

    const auto out = overlay_two_mods("/Effect/Data/data_effect.elf",
        R"({"id":"a","effect_data_patches":{"/Effect/Data/data_effect.elf":{"categories":["Cat_A"],"effects":[{"name":"Eff_A","clone_from":"Eff_Base","eset":"ESET_A","category":"Cat_A","scale":[1.5,1.5,1.5]}]}}})",
        R"({"id":"b","effect_data_patches":{"/Effect/Data/data_effect.elf":{"effects":[{"name":"Eff_A","clone_from":"Eff_Base"},{"name":"Eff_B","clone_from":"Eff_A","category":"Cat_B","se":"SE_B"}]}}})",
        base);

    // Verify .rodata (s_data, s_dataCount, s_categoryCount) and .data (s_category)
    auto read_u32 = [](const std::vector<uint8_t>& b, uint64_t o) -> uint32_t {
        uint32_t val = 0;
        std::memcpy(&val, b.data() + o, 4);
        return val;
    };
    const uint64_t sh = ut_u64(out, 0x28);
    auto sec_body = [&](int i) {
        const uint64_t o = ut_u64(out, sh + i * 64 + 24), n = ut_u64(out, sh + i * 64 + 32);
        return std::vector<uint8_t>(out.begin() + std::ptrdiff_t(o), out.begin() + std::ptrdiff_t(o + n));
    };
    const auto out_str = sec_body(1), out_ro = sec_body(2), out_da = sec_body(3);
    const auto out_rro = sec_body(4), out_rda = sec_body(5), out_st = sec_body(6), out_sn = sec_body(7);
    auto parse_rel = [&](const std::vector<uint8_t>& rb) {
        std::map<uint64_t, uint64_t> m;
        for (size_t o = 0; o < rb.size(); o += 24) CHECK(m.emplace(ut_u64(rb, o), ut_u64(rb, o + 16)).second);
        return m;
    };
    const auto rro = parse_rel(out_rro), rda = parse_rel(out_rda);
    auto str_at = [&](const std::map<uint64_t, uint64_t>& rm, uint64_t o) {
        auto it = rm.find(o);
        CHECK(it != rm.end());
        return it == rm.end() ? std::string() : std::string(reinterpret_cast<const char*>(out_str.data() + it->second));
    };
    std::map<std::string, uint64_t> sym_val;
    for (size_t o = 0; o < out_st.size(); o += 24) {
        uint32_t no = read_u32(out_st, o);
        if (no) sym_val[reinterpret_cast<const char*>(out_sn.data() + no)] = ut_u64(out_st, o + 8);
    }
    const uint64_t data_cnt_off = sym_val.at("_ZN3eft4data11s_dataCountE");
    const uint64_t cat_cnt_off = sym_val.at("_ZN3eft4data15s_categoryCountE");
    const uint64_t data_off = sym_val.at("_ZN3eft4data6s_dataE");
    const uint64_t cat_off = sym_val.at("_ZN3eft4data10s_categoryE");
    // Verify s_data is strictly sorted by name (binary-searched by the engine):
    //   "Eff_A" < "Eff_B" < "Eff_Base"
    CHECK(read_u32(out_ro, data_cnt_off) == 3);
    CHECK(read_u32(out_ro, cat_cnt_off) == 3);
    CHECK(str_at(rda, cat_off + 0) == "Cat_Base");
    CHECK(str_at(rda, cat_off + 8) == "Cat_A");
    CHECK(str_at(rda, cat_off + 16) == "Cat_B");
    CHECK(str_at(rro, data_off + 0 * 336) == "Eff_A");
    CHECK(str_at(rro, data_off + 0 * 336 + 8) == "ESET_A");
    CHECK(read_u32(out_ro, data_off + 0 * 336 + 0x78) == (1u << 1));  // Cat_A = bit 1
    CHECK(str_at(rro, data_off + 1 * 336) == "Eff_B");
    CHECK(str_at(rro, data_off + 1 * 336 + 0x60) == "SE_B");
    CHECK(read_u32(out_ro, data_off + 1 * 336 + 0x78) == (1u << 2));  // Cat_B = bit 2
    CHECK(str_at(rro, data_off + 2 * 336) == "Eff_Base");

    std::vector<uint8_t> x;
    EffectDataPatch bad;
    bad.effects.push_back(EffectDataEntry{"Eff_Bad", "NoSuchEffect", "", "", "", "", false, {1, 1, 1}});
    CHECK(!patch_effect_data(base, {bad}, x));
}

int main() {
    test_bfcpx_patches_stack();
    test_bprop_patches_stack();
    test_mapl_patches_stack();
    test_voice_bank_patches_stack();
    test_effect_data_patches_stack();
    test_lifted_site_table_paths();
    test_table_roundtrip();
    test_upsert_appends();
    test_is_table_rejects_garbage();
    test_table_ignores_bogus_sheet_root_in_data_row();
    test_zstd_roundtrip();
    test_msbt_new_label_keeps_tsy1_parallel();
    test_settings_store();
    test_menu_host_groups_and_lifecycle();
    test_menu_host_nested_subgroups();
    test_vfs_overlay_discovery();
    test_service_registry();
    test_patch_sheet_skips_placeholder();
    test_bntx_rename_and_vfs_aliases();
    test_bntx_padded_string_table_fallback();
    test_voice_index_patches();
    test_zstd_deltas();
    test_reliance_pair_indices();
    test_skill_row_range_notes();
    test_validate_vfs_path();
    test_blob_store();
    test_ready_registry();
    test_menu_host_live_rows_and_api_layout();
    test_ordered_mid_hook_list();
    test_dynpatch_arm64();
    test_menu_host_config_tab();
    test_v13_table_ops_and_column_ops();
    test_v13_stage0_alias_and_script_data_discovery();
    test_v13_bntx_swizzle_and_replace();
    test_runtime_version_and_requirements();
    test_npdm_patcher_cpp();
    test_sarc_file_patches();
    test_bulk_target_and_sarc_conflict_warnings();
    test_sarc_bnsh_alignment_and_batch_group_ops();
    test_runtime_status_service_abi();
    test_dynpatch_aslr_span_exclusion();
    std::printf("%d passed, %d failed\n", g_passed, g_failed);
    return g_failed ? EXIT_FAILURE : EXIT_SUCCESS;
}
