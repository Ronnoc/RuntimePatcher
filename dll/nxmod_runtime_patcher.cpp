// SPDX-License-Identifier: MIT
// FEFW RuntimePatcher as a code mod (DLL) for PC recompilation runtimes.
//
// Install: <mods>/FEFW_RuntimePatcher/exefs/fefw_runtime_patcher.dll.
//   * nxmod_early: scans every installed mod's romfs/ for RuntimePatcher packages and registers VFS overlay edits.
//   * fefw_nxmod_host_attach: provides the single process-wide FefwApi host (shared MenuHost + SettingsStore, mid-hook
//     dispatcher, frame tick, and guest-call context) so code-plugin DLLs do not duplicate the host or use IPC.
#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "fefw_foundation/lifted_sites.h"
#include "fefw_foundation/plugin_host_core.h"
#include "fefw_foundation/reliance.h"
#include "fefw_foundation/vfs_overlay.h"
#include "fefw_foundation/version.h"
#include "nxmod_abi.h"
#include "nxmod_host_abi.h"
#ifdef FEFW_PC_PROFILE
#include "fefw_pc_profile.h"
#endif

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#define NXMOD_EXPORT extern "C" __declspec(dllexport)
#else
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#define NXMOD_EXPORT extern "C" __attribute__((visibility("default")))
#endif

namespace {

// ------------------------------------------------------------------------------------------------
// VFS Overlay (nxmod_early)
// ------------------------------------------------------------------------------------------------
const NxModApi* g_api = nullptr;
fefw_foundation::VfsOverlayPlan* g_plan = nullptr;
std::vector<std::string> g_overlays;  // <mod_folder>/romfs in load order (last = highest priority)
std::deque<std::string> g_targets;    // stable storage: the user pointer of an edit is its virtual path
// The game's own files that aliases and deltas are built from. The host has no call that reads the game's data, but it hands
// every edited file to its editor in path order: on_source keeps these until a later file needs them.
std::map<std::string, std::vector<uint8_t>> g_sources;
std::atomic<size_t> g_structural_patched_count{0};
std::atomic<size_t> g_bulk_patched_count{0};
std::atomic<size_t> g_last_skill_rows{0};

int classify_log_level(const char* text) {
    if (!text) return 2;
    const char* p = text;
    while (*p == ' ' || *p == '\t') ++p;
    // Allow optional leading "[TAG]" before "[ERR]"/"[ERROR]"/"[WARN]" (e.g. "[MOD][WARN] ...").
    for (int i = 0; i < 2; ++i) {
        if (std::strncmp(p, "[ERROR]", 7) == 0 || std::strncmp(p, "[ERR]", 5) == 0) return 0;
        if (std::strncmp(p, "[WARN]", 6) == 0) return 1;
        if (*p != '[') break;
        const char* close = std::strchr(p, ']');
        if (!close) break;
        p = close + 1;
        while (*p == ' ' || *p == '\t') ++p;
    }
    return 2;
}

void logv(int level, const char* fmt, va_list ap) {
    if (!g_api || !g_api->log) return;
    char buf[1024];
    std::vsnprintf(buf, sizeof buf, fmt, ap);
    g_api->log(g_api, level, buf);
}

void logf(int level, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    logv(level, fmt, ap);
    va_end(ap);
}

bool host_read(const std::string& path, std::vector<uint8_t>& out) {
    const int64_t n = g_api->read_file(path.c_str(), nullptr, 0);
    if (n < 0) return false;
    out.resize(static_cast<size_t>(n));
    if (n == 0) return true;
    return g_api->read_file(path.c_str(), out.data(), out.size()) == n;
}

// The runtime offers no directory listing, so folders are listed with the OS.
#ifdef _WIN32
std::wstring widen(const std::string& s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}
std::string narrow(const wchar_t* w) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<size_t>(n > 0 ? n - 1 : 0), '\0');
    if (n > 1) WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
    return s;
}
bool host_list(const std::string& dir, std::vector<fefw_foundation::HostDirEntry>& out) {
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((widen(dir) + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return false;
    do {
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
        out.push_back({narrow(fd.cFileName), (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0});
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return true;
}
#else
bool host_list(const std::string& dir, std::vector<fefw_foundation::HostDirEntry>& out) {
    DIR* d = opendir(dir.c_str());
    if (!d) return false;
    while (dirent* e = readdir(d)) {
        std::string name = e->d_name;
        if (name == "." || name == "..") continue;
        struct stat st {};
        bool is_dir = stat((dir + "/" + name).c_str(), &st) == 0 && S_ISDIR(st.st_mode);
        out.push_back({name, is_dir});
    }
    closedir(d);
    return true;
}
#endif

size_t probed_skill_row_limit();
bool reliance_patch_active();

void on_source(const NxModFile* file, void* user) {
    if (file->data) static_cast<std::vector<uint8_t>*>(user)->assign(file->data, file->data + file->size);
}

void on_edit(const NxModFile* file, void* user) {
    const std::string& vpath = *static_cast<const std::string*>(user);
    auto read_base = [&](const std::string& vp, std::vector<uint8_t>& out) {
        if (vp == vpath && file->data) {
            out.assign(file->data, file->data + file->size);
            return true;
        }
        // Cross-file lookup (e.g. file_aliases / bntx_aliases): search mod overlays from highest priority first.
        std::string rel = (!vp.empty() && vp[0] == '/') ? vp : ("/" + vp);
        for (auto it = g_overlays.rbegin(); it != g_overlays.rend(); ++it) {
            if (host_read(*it + rel, out)) return true;
        }
        if (auto src = g_sources.find(rel); src != g_sources.end() && !src->second.empty()) {
            out = src->second;
            return true;
        }
        return false;
    };
    std::vector<uint8_t> out;
    std::string err;
    std::vector<std::string> notes;
    const size_t skill_limit = (vpath == "/GameData/Skill.bin") ? probed_skill_row_limit() : 0u;
    const bool unsigned_pairs = vpath == "/GameData/Reliance.bin" && reliance_patch_active();
    if (fefw_foundation::synthesize_vfs_file(*g_plan, vpath, read_base, out, &err, &notes, skill_limit,
                                             unsigned_pairs)) {
        file->replace(file, out.data(), out.size());
        if (g_plan->is_bulk_target(vpath)) {
            g_bulk_patched_count.fetch_add(1, std::memory_order_relaxed);
        } else {
            g_structural_patched_count.fetch_add(1, std::memory_order_relaxed);
            // Log per-file structural edits at DEBUG so large mod stacks do not exhaust the runtime's
            // per-10s INFO repeat_limit bucket before plugin init and warning summaries are printed.
            logf(3, "patched %s (%llu -> %zu bytes)", vpath.c_str(), static_cast<unsigned long long>(file->size),
                 out.size());
        }
        for (const auto& line : notes) {
            if (vpath == "/GameData/Skill.bin" && line.rfind("Skill.bin rows:", 0) == 0) {
                const size_t pos = line.find("total=");
                if (pos != std::string::npos) {
                    const size_t total = static_cast<size_t>(std::strtoull(line.c_str() + pos + 6, nullptr, 10));
                    if (total > 0) g_last_skill_rows.store(total, std::memory_order_release);
                }
            }
            logf(classify_log_level(line.c_str()), "%s", line.c_str());
        }
    } else {
        logf(1, "%s left as it is (%s)", vpath.c_str(), err.empty() ? "nothing to apply" : err.c_str());
    }
}

// ------------------------------------------------------------------------------------------------
// Singleton FefwApi plugin host (shared by all PC recompilation plugin DLLs in the process)
// ------------------------------------------------------------------------------------------------
const NxModApi* g_host_nx = nullptr;
uint64_t g_main = 0;
uint64_t g_system_menu_reg = 0;
bool g_host_initialized = false;
bool g_on_frame_registered = false;
bool g_system_menu_hooked = false;
int g_config_tab_hook_state = 0;  // 0 = unattempted, 1 = ok, -1 = failed
uint64_t g_slot_config_pane = 0;
uint64_t g_slot_config_header_pane = 0;
uint64_t g_slot_config_is_fixed_pos = 0;
FefwApi g_fefw_api{};
fefw_foundation::MenuHost g_menu_host;
fefw_foundation::ServiceRegistry g_services;

size_t probed_skill_row_limit() {
    const auto* mask = static_cast<const uint32_t*>(g_services.get_service("fefw.skill_mask_logged"));
    if (mask && *mask >= 0xFFFu && *mask <= 0xFFFFu) {
        return static_cast<size_t>(*mask) + 1u;
    }
    return 0;
}
fefw_foundation::ReadyRegistry g_ready;
fefw_foundation::BlobStore g_blobs;
std::string g_mods_dir;
std::string g_settings_path;
std::chrono::steady_clock::time_point g_t0;

thread_local NxCtx* t_ctx = nullptr;  // guest CPU context of the active runtime callback

struct CtxScope {
    NxCtx* saved;
    explicit CtxScope(NxCtx* c) : saved(t_ctx) { t_ctx = c; }
    ~CtxScope() { t_ctx = saved; }
};

void set_settings_path_from_mod_dir(const char* mod_dir) {
    if (!g_settings_path.empty() || !mod_dir || !mod_dir[0]) return;
    std::string dir(mod_dir);
    while (!dir.empty() && (dir.back() == '\\' || dir.back() == '/')) dir.pop_back();
    size_t slash = dir.find_last_of("\\/");
    if (slash != std::string::npos) {
        g_mods_dir = dir.substr(0, slash);
        g_settings_path = g_mods_dir + "/fefw_settings.ini";
    }
}

void pc_ensure_dir(const std::string& dir) {
#ifdef _WIN32
    CreateDirectoryW(widen(dir).c_str(), nullptr);
#else
    mkdir(dir.c_str(), 0755);
#endif
}

FILE* pc_open_file(const std::string& path, const char* mode) {
#ifdef _WIN32
    return _wfopen(widen(path).c_str(), widen(mode).c_str());
#else
    return std::fopen(path.c_str(), mode);
#endif
}

bool pc_atomic_replace(const std::string& tmp, const std::string& dst) {
#ifdef _WIN32
    return MoveFileExW(widen(tmp).c_str(), widen(dst).c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
#else
    return std::rename(tmp.c_str(), dst.c_str()) == 0;
#endif
}

// Returns true if `path` exists on disk as a regular file. Sets `*out_ok` to 1 on success, 0 on cap < size or I/O error.
bool pc_try_read_disk_file(const std::string& path, void* buf, size_t cap, size_t* out_size, int* out_ok) {
#ifdef _WIN32
    std::wstring w = widen(path);
    DWORD attrs = GetFileAttributesW(w.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) return false;
    FILE* f = _wfopen(w.c_str(), L"rb");
    if (!f) return false;
    if (_fseeki64(f, 0, SEEK_END) != 0) {
        std::fclose(f);
        *out_ok = 0;
        return true;
    }
    __int64 fsz = _ftelli64(f);
    if (fsz < 0 || _fseeki64(f, 0, SEEK_SET) != 0) {
        std::fclose(f);
        *out_ok = 0;
        return true;
    }
#else
    struct stat st {};
    if (stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) return false;
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    int64_t fsz = static_cast<int64_t>(st.st_size);
    if (fsz < 0) {
        std::fclose(f);
        *out_ok = 0;
        return true;
    }
#endif
    size_t sz = static_cast<size_t>(fsz);
    if (out_size) *out_size = sz;
    if (!buf) {
        std::fclose(f);
        *out_ok = 1;
        return true;
    }
    if (cap < sz) {
        std::fclose(f);
        *out_ok = 0;
        return true;
    }
    bool ok = (sz == 0) || (std::fread(buf, 1, sz, f) == sz);
    std::fclose(f);
    *out_ok = ok ? 1 : 0;
    return true;
}

void api_log(const char* fmt, ...) {
    if (!g_api || !g_api->log || !fmt) return;
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    g_api->log(g_api, classify_log_level(buf), buf);
}

// Isolate guest calls from the active hook's link register (x30): call_guest preserves x30,
// which would otherwise leak the hook site's return address into callee entry-hooks that inspect
// the caller LR. Recompiled RET returns via host C++ flow and never reads x30.
struct GuestCallLrGuard {
    NxCtx* ctx;
    uint64_t saved_lr;
    explicit GuestCallLrGuard(NxCtx* c) : ctx(c), saved_lr(NxModRegs(c)[30]) { NxModRegs(c)[30] = 0; }
    ~GuestCallLrGuard() { NxModRegs(ctx)[30] = saved_lr; }
};

uint64_t api_call_game(uintptr_t addr, const uint64_t* args, int nargs) {
    if (!t_ctx) {
        logf(1, "call_game(0x%llx) outside a runtime callback: not called", static_cast<unsigned long long>(addr));
        return 0;
    }
    GuestCallLrGuard lr_guard(t_ctx);
    return g_host_nx->call_guest(t_ctx, addr, args, nargs);
}

uint64_t api_call_game_sret(uintptr_t addr, void* result, const uint64_t* args, int nargs) {
    if (!t_ctx) {
        logf(1, "call_game_sret(0x%llx) outside a runtime callback: not called",
             static_cast<unsigned long long>(addr));
        return 0;
    }
    GuestCallLrGuard lr_guard(t_ctx);
    uint64_t saved = NxModRegs(t_ctx)[8];
    NxModRegs(t_ctx)[8] = reinterpret_cast<uint64_t>(result);
    uint64_t r = g_host_nx->call_guest(t_ctx, addr, args, nargs);
    NxModRegs(t_ctx)[8] = saved;
    return r;
}

int api_is_readable(uintptr_t addr, size_t size) { return addr && g_host_nx->is_mapped(addr, size) ? 1 : 0; }

const char* api_get_language() { return ""; }  // not tracked here: plugins fall back to English

void api_inject_buttons(uint64_t, uint32_t) {}  // not supported on this host

// ---- mid / inline / entry hooks -------------------------------------------------------------------------------------
struct StoredSite {
    std::string name;
    uint64_t va;
    int entry;  // FEFW_SITE_KIND_MID (0), FEFW_SITE_KIND_ENTRY (1), FEFW_SITE_KIND_INLINE (2)
};
std::vector<StoredSite> g_sites;

bool g_lifted_sites_attempted = false;
bool g_lifted_sites_loaded = false;
std::string g_lifted_build_id;
std::vector<uint64_t> g_lifted_inline;
std::vector<uint64_t> g_lifted_mid;
std::vector<uint64_t> g_lifted_entry;

std::string pc_get_exe_path() {
#ifdef _WIN32
    std::vector<wchar_t> buf(4096, L'\0');
    DWORD len = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
    if (len == 0 || len >= buf.size()) return {};
    return narrow(buf.data());
#else
    char buf[4096];
    ssize_t len = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (len <= 0) return {};
    buf[len] = '\0';
    return std::string(buf);
#endif
}

void load_lifted_sites(const NxModApi* nx_api) {
    if (g_lifted_sites_attempted) return;
    g_lifted_sites_attempted = true;
    const char* gid = (nx_api && nx_api->game_id && nx_api->game_id[0]) ? nx_api->game_id : nullptr;
    if (!gid) return;

    std::string path, tried;
    FILE* f = nullptr;
    for (const std::string& candidate : fefw_foundation::lifted_site_table_paths(pc_get_exe_path(), gid)) {
        f = pc_open_file(candidate, "rb");
        if (f) {
            path = candidate;
            break;
        }
        tried += (tried.empty() ? "" : ", ") + candidate;
    }
    if (!f) {
        if (!tried.empty()) {
            logf(1, "lifted site table not found, inline hooks are unavailable (tried %s)", tried.c_str());
        }
        return;
    }

    char line[512];
    while (std::fgets(line, sizeof(line), f)) {
        char* hash = std::strchr(line, '#');
        if (hash) *hash = '\0';
        char* p = line;
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') ++p;
        if (!*p) continue;

        char* tok1 = p;
        while (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') ++p;
        if (!*p) continue;
        *p++ = '\0';
        while (*p == ' ' || *p == '\t') ++p;
        if (!*p) continue;

        if (std::strcmp(tok1, "@nsobid") == 0) {
            g_lifted_build_id.assign(p, std::strcspn(p, " \t\r\n"));
            // The launcher writes the 20-byte ID without the NSO header's zero padding.
            if (g_lifted_build_id.size() == 40) g_lifted_build_id.resize(64, '0');
            for (char& ch : g_lifted_build_id) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            continue;
        }
        char* endp = nullptr;
        unsigned long long va = std::strtoull(p, &endp, 16);
        if (endp == p) continue;

        if (std::strcmp(tok1, "inline") == 0) {
            g_lifted_inline.push_back(static_cast<uint64_t>(va));
        } else if (std::strcmp(tok1, "midhook") == 0) {
            g_lifted_mid.push_back(static_cast<uint64_t>(va));
        } else if (std::strcmp(tok1, "entryhook") == 0) {
            g_lifted_entry.push_back(static_cast<uint64_t>(va));
        }
    }
    std::fclose(f);

    auto finalize = [](std::vector<uint64_t>& v) {
        std::sort(v.begin(), v.end());
        v.erase(std::unique(v.begin(), v.end()), v.end());
    };
    finalize(g_lifted_inline);
    finalize(g_lifted_mid);
    finalize(g_lifted_entry);
    g_lifted_sites_loaded = true;
    logf(2, "loaded lifted sites from %s (inline=%zu, midhook=%zu, entryhook=%zu)", path.c_str(),
         g_lifted_inline.size(), g_lifted_mid.size(), g_lifted_entry.size());
}

#if defined(FEFW_RELIANCE_PROFILES)
#define FEFW_HAS_RELIANCE_PROFILES
constexpr fefw_foundation::RelianceProfile kRelianceProfiles[] = {FEFW_RELIANCE_PROFILES};
#elif defined(FEFW_RELIANCE_LOADS)
#define FEFW_HAS_RELIANCE_PROFILES
constexpr fefw_foundation::RelianceProfile kRelianceProfiles[] = {{FEFW_RELIANCE_BUILD_ID, {FEFW_RELIANCE_LOADS}}};
#endif

// The build ID of the running main: the list's @nsobid line or, for launchers that do not write one, the game version
// whose instructions are mapped. Empty when neither is known (yet).
const std::string& main_build_id(const NxModApi* nx_api) {
#if defined(FEFW_HAS_RELIANCE_PROFILES)
    if (g_lifted_build_id.empty() && nx_api && nx_api->is_mapped) {
        const char* id = fefw_foundation::identify_build(
            nx_api->main_base, kRelianceProfiles,
            [nx_api](uintptr_t addr, size_t size) { return nx_api->is_mapped(addr, size) != 0; });
        if (id) {
            g_lifted_build_id = id;
            logf(2, "the lifted site list names no build ID; the game code is %.16s", id);
        }
    }
#endif
    return g_lifted_build_id;
}

bool is_site_lifted(uint64_t addr, int kind) {
    if (kind == FEFW_SITE_KIND_INLINE) {
        if (!g_lifted_sites_loaded) return false;
        return std::binary_search(g_lifted_inline.begin(), g_lifted_inline.end(), addr);
    }
    if (g_lifted_sites_loaded) {
        const auto& vec = (kind == FEFW_SITE_KIND_ENTRY) ? g_lifted_entry : g_lifted_mid;
        if (std::binary_search(vec.begin(), vec.end(), addr)) return true;
        return false;
    }
    return g_host_nx && g_host_nx->is_function && g_host_nx->is_function(addr) != 0;
}

// File edits can precede nxmod_init and plugin attachment. Use the early API and the launcher's
// lifted site table to distinguish a fresh Set up from a new guest image with stale host code.
bool reliance_patch_active() {
#if defined(FEFW_HAS_RELIANCE_PROFILES)
    load_lifted_sites(g_api);
    if (!g_api->is_mapped) return false;
    const std::string& id = main_build_id(g_api);
    for (const auto& p : kRelianceProfiles) {
        if (id == p.build_id) {
            return fefw_foundation::unsigned_reliance_loads(g_api->main_base, p.loads, [](uintptr_t addr, size_t size) {
                return is_site_lifted(addr + 4, FEFW_SITE_KIND_INLINE) && g_api->is_mapped(addr, size);
            });
        }
    }
#endif
    return false;
}

struct MidSiteSlot {
    uint64_t va = 0;
    int entry = 0;
    fefw_foundation::OrderedMidHookList list;
};
// Heap-allocated per-site slots: pointers remain stable across vector growth (no artificial site cap).
std::vector<std::unique_ptr<MidSiteSlot>> g_mid_sites;

bool has_live_mid_site(uint64_t va) {
    for (const auto& up : g_mid_sites) {
        if (up->va == va) return true;
    }
    return false;
}

void merge_sites(const FefwHostSite* sites, int count) {
    if (!sites || count <= 0) return;
    for (int i = 0; i < count; ++i) {
        if (!sites[i].name || !sites[i].name[0]) continue;
        bool exists = false;
        for (auto& s : g_sites) {
            if (s.va == sites[i].va && s.name == sites[i].name) {
                exists = true;
                if (s.entry != sites[i].entry && g_main != 0 && !has_live_mid_site(s.va)) {
                    uint64_t addr = g_main + s.va;
                    if (sites[i].entry == FEFW_SITE_KIND_INLINE && is_site_lifted(addr, FEFW_SITE_KIND_INLINE)) {
                        s.entry = FEFW_SITE_KIND_INLINE;
                    } else if (!is_site_lifted(addr, s.entry) && is_site_lifted(addr, sites[i].entry)) {
                        s.entry = sites[i].entry;
                    }
                }
                break;
            }
        }
        if (!exists) g_sites.push_back({sites[i].name, sites[i].va, sites[i].entry});
    }
}

// A game call a hook makes can reach the same hook again.
// Skip a hook site that is already running on this thread to prevent infinite recursion.
thread_local std::vector<const MidSiteSlot*> t_active_mid_sites;

void dispatch_site_slot(NxCtx* c, MidSiteSlot* slot) {
    for (const MidSiteSlot* active : t_active_mid_sites) {
        if (active == slot) return;
    }
    t_active_mid_sites.push_back(slot);
    {
        CtxScope scope(c);
        slot->list.dispatch(NxModRegs(c));
    }
    t_active_mid_sites.pop_back();
}

void inline_trampoline(NxCtx* c, uint64_t, void* user) {
    dispatch_site_slot(c, static_cast<MidSiteSlot*>(user));
}

int mid_trampoline(NxCtx* c, uint64_t, void* user) {
    dispatch_site_slot(c, static_cast<MidSiteSlot*>(user));
    return 0;  // the instruction at the site runs as usual
}

MidSiteSlot* find_or_create_mid_site(const StoredSite& s, const char* name) {
    for (const auto& up : g_mid_sites) {
        if (up->va == s.va) {
            return up.get();
        }
    }
    uint64_t addr = g_main + s.va;
    if (!is_site_lifted(addr, s.entry)) {
        logf(1, "hook site %s (0x%llx, kind=%d) was not lifted: run Set up with this mod installed", name,
             static_cast<unsigned long long>(addr), s.entry);
        return nullptr;
    }
    auto up = std::make_unique<MidSiteSlot>();
    up->va = s.va;
    up->entry = s.entry;
    up->list.clear();
    MidSiteSlot* slot = up.get();
    uint32_t id = 0;
    if (s.entry == FEFW_SITE_KIND_INLINE) {
        id = g_host_nx->hook_inline ? g_host_nx->hook_inline(addr, &inline_trampoline, slot) : 0;
    } else if (s.entry == FEFW_SITE_KIND_ENTRY) {
        id = g_host_nx->hook_entry(addr, &mid_trampoline, slot);
    } else {
        id = g_host_nx->hook_mid(addr, &mid_trampoline, slot);
    }
    if (!id) return nullptr;
    g_mid_sites.push_back(std::move(up));
    return slot;
}

int api_register_mid_hook_ordered(const char* name, int32_t order, FefwMidHookFn fn, void* user) {
    if (!name || !fn) return 0;
    int placed = 0;
    for (const auto& s : g_sites) {
        if (s.name != name) continue;
        MidSiteSlot* slot = find_or_create_mid_site(s, name);
        if (!slot) continue;
        if (slot->list.insert(order, fn, user)) {
            ++placed;
        } else {
            logf(1, "mid hook callback limit (%d) reached on '%s'",
                 fefw_foundation::OrderedMidHookList::kMaxCallbacks, name);
        }
    }
    return placed;
}

int api_register_mid_hook_at(uintptr_t main_rel_va, uint32_t expected_insn, int32_t order, FefwMidHookFn fn,
                             void* user) {
    if (!fn || !g_host_nx) return 0;
    const uint64_t rel_va = static_cast<uint64_t>(main_rel_va);
    const uint64_t addr = g_main + rel_va;
    if (expected_insn != 0) {
        if (!g_host_nx->is_mapped(addr, 4)) {
            logf(1, "hook site 0x%llx is not mapped", static_cast<unsigned long long>(rel_va));
            return 0;
        }
        uint32_t actual = *reinterpret_cast<const uint32_t*>(addr);
        if (actual != expected_insn) {
            logf(1, "hook site 0x%llx insn mismatch (have 0x%08x, expected 0x%08x)",
                 static_cast<unsigned long long>(rel_va), actual, expected_insn);
            return 0;
        }
    }
    // 1. Reuse an already-attached live slot at this VA so multiple plugins share one ordered list.
    for (const auto& up : g_mid_sites) {
        if (up->va == rel_va) {
            if (up->list.insert(order, fn, user)) return 1;
            logf(1, "mid hook callback limit (%d) reached on 0x%llx",
                 fefw_foundation::OrderedMidHookList::kMaxCallbacks, static_cast<unsigned long long>(rel_va));
            return 0;
        }
    }
    // 2. Honor any explicit site metadata registered via hooks_gen.h / g_sites.
    bool matched_g_sites = false;
    for (const auto& s : g_sites) {
        if (s.va != rel_va) continue;
        matched_g_sites = true;
        MidSiteSlot* slot = find_or_create_mid_site(s, s.name.c_str());
        if (!slot) continue;
        if (slot->list.insert(order, fn, user)) return 1;
        logf(1, "mid hook callback limit (%d) reached on 0x%llx",
             fefw_foundation::OrderedMidHookList::kMaxCallbacks, static_cast<unsigned long long>(rel_va));
        return 0;
    }

    // 3. Decoupled direct attach: probe lifted inline / mid / entry tables without requiring g_sites pre-registration.
    const int probe_order[3] = {FEFW_SITE_KIND_INLINE, FEFW_SITE_KIND_MID, FEFW_SITE_KIND_ENTRY};
    for (int kind : probe_order) {
        if (!is_site_lifted(addr, kind)) continue;
        StoredSite direct{"", rel_va, kind};
        MidSiteSlot* slot = find_or_create_mid_site(direct, "direct");
        if (!slot) continue;  // e.g. when !g_lifted_sites_loaded, hook_mid may return 0 and hook_entry succeed
        if (slot->list.insert(order, fn, user)) return 1;
        logf(1, "mid hook callback limit (%d) reached on 0x%llx",
             fefw_foundation::OrderedMidHookList::kMaxCallbacks, static_cast<unsigned long long>(rel_va));
        return 0;
    }
    if (!matched_g_sites) {
        logf(1, "hook site 0x%llx was not lifted: run Set up with this mod installed",
             static_cast<unsigned long long>(addr));
    }
    return 0;
}

int api_register_mid_hook(const char* name, FefwMidHookFn fn, void* user) {
    return api_register_mid_hook_ordered(name, 0, fn, user);
}

// ---- frame callbacks ------------------------------------------------------------------------------------------------
constexpr int kMaxFrameCallbacks = 32;
struct FrameCb {
    FefwFrameFn fn;
    void* user;
};
FrameCb g_frame_cbs[kMaxFrameCallbacks];
int g_frame_cb_count = 0;

void on_frame(NxCtx* c, void*) {
    CtxScope scope(c);
    g_ready.fire_once();
    auto elapsed_us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - g_t0);
    uint64_t frame = static_cast<uint64_t>(elapsed_us.count() * 125 / 1000000) + 1;
    for (int i = 0; i < g_frame_cb_count; ++i) g_frame_cbs[i].fn(g_frame_cbs[i].user, frame);
    g_menu_host.flush_menu_closed();
}

void ensure_on_frame() {
    if (!g_on_frame_registered && g_host_nx) {
        g_host_nx->on_frame(&on_frame, nullptr);
        g_on_frame_registered = true;
    }
}

int api_register_frame_callback(FefwFrameFn fn, void* user) {
    if (!fn || g_frame_cb_count >= kMaxFrameCallbacks) return 0;
    g_frame_cbs[g_frame_cb_count++] = {fn, user};
    ensure_on_frame();
    return 1;
}

int api_register_plugins_ready_callback(int order, FefwReadyFn fn, void* user) {
    int ok = g_ready.register_callback(order, fn, user);
    if (ok) ensure_on_frame();
    return ok;
}

void* api_host_realloc(void* ptr, size_t /*old_size*/, size_t new_size) {
    if (new_size == 0) {
        if (ptr) std::free(ptr);
        return nullptr;
    }
    if (!ptr) return std::malloc(new_size);
    return std::realloc(ptr, new_size);
}

int api_menu_is_open() { return g_menu_host.live_rows() > 0 ? 1 : 0; }

int api_vfs_list_dir(const char* vdir, FefwVfsDirFn cb, void* user) {
    if (!cb || !fefw_foundation::validate_vfs_path(vdir)) return 0;
    std::string rel(vdir);
    while (!rel.empty() && rel.back() == '/') rel.pop_back();
    std::map<std::string, int> merged;
    bool found_any = false;
    for (const auto& ov : g_overlays) {
        std::vector<fefw_foundation::HostDirEntry> entries;
        if (host_list(ov + rel, entries)) {
            found_any = true;
            for (const auto& e : entries) {
                merged[e.name] = e.is_dir ? 1 : 0;  // later overlay has higher priority
            }
        }
    }
    if (!found_any) return 0;
    for (const auto& kv : merged) {
        cb(kv.first.c_str(), kv.second, user);
    }
    return 1;
}

int api_vfs_read_file(const char* vpath, void* buf, size_t cap, size_t* out_size) {
    if (!fefw_foundation::validate_vfs_path(vpath)) return 0;
    // Search overlays in reverse (highest priority first), reading directly from disk to support live hot-reload.
    for (auto it = g_overlays.rbegin(); it != g_overlays.rend(); ++it) {
        int ok = 0;
        if (pc_try_read_disk_file(*it + vpath, buf, cap, out_size, &ok)) {
            return ok;
        }
    }
    // Fallback to base RomFS via NxModApi::read_file.
    const NxModApi* fs_api = g_api ? g_api : g_host_nx;
    if (fs_api && fs_api->version >= 3 && fs_api->size >= sizeof(NxModApi) && fs_api->read_file) {
        const char* rel = vpath + 1;  // strip leading '/'
        if (!rel[0]) return 0;
        const int64_t n = fs_api->read_file(rel, nullptr, 0);
        if (n < 0) return 0;
        size_t sz = static_cast<size_t>(n);
        if (out_size) *out_size = sz;
        if (!buf) return 1;
        if (cap < sz) return 0;
        if (sz == 0) return 1;
        return fs_api->read_file(rel, buf, sz) == n ? 1 : 0;
    }
    return 0;
}

void pc_load_blob_slot(int idx) {
    auto* s = g_blobs.slot(idx);
    if (!s || s->loaded) return;
    if (g_mods_dir.empty()) {
        g_blobs.mark_loaded(idx, nullptr, 0);
        return;
    }
    std::string path = g_mods_dir + "/fefw_storage/" + s->name;
    FILE* f = pc_open_file(path, "rb");
    if (!f) {
        g_blobs.mark_loaded(idx, nullptr, 0);
        return;
    }
    std::vector<uint8_t> tmp(s->max_bytes);
    size_t got = std::fread(tmp.data(), 1, tmp.size(), f);
    std::fclose(f);
    g_blobs.mark_loaded(idx, tmp.data(), got);
}

int api_blob_register(const char* name, size_t max_bytes) {
    int ok = g_blobs.register_blob(name, max_bytes);
    if (ok) {
        int idx = g_blobs.find_index(name);
        if (idx >= 0) pc_load_blob_slot(idx);
    }
    return ok;
}

int api_blob_read(const char* name, void* buf, size_t cap, size_t* out_size) {
    int idx = g_blobs.find_index(name);
    if (idx < 0) return -1;
    pc_load_blob_slot(idx);
    return g_blobs.read_blob(name, buf, cap, out_size);
}

int api_blob_write(const char* name, const void* data, size_t size) {
    if (g_blobs.write_blob(name, data, size) != 0) return -1;
    auto* s = g_blobs.find(name);
    if (!s) return -1;
    s->loaded = true;
    if (!g_mods_dir.empty()) {
        std::string dir = g_mods_dir + "/fefw_storage";
        pc_ensure_dir(dir);
        std::string dst = dir + "/" + s->name;
        std::string tmp = dst + ".tmp";
        FILE* f = pc_open_file(tmp, "wb");
        if (!f) {
            logf(1, "blob: cannot write %s", tmp.c_str());
            return 0;
        }
        bool ok = (s->size == 0) || (std::fwrite(s->data, 1, s->size, f) == s->size);
        std::fclose(f);
        if (!ok || !pc_atomic_replace(tmp, dst)) {
            logf(1, "blob: cannot replace %s", dst.c_str());
        } else {
            s->dirty = false;
        }
    }
    return 0;
}

// ---- System menu service (shared MenuHost + make_function vtable thunks) --------------------------------------------
void slot_text(NxCtx* c, void*) {
    CtxScope scope(c);
    auto* item = reinterpret_cast<fefw_foundation::PluginMenuItem*>(NxModRegs(c)[0]);
    NxModRegs(c)[0] = reinterpret_cast<uint64_t>(fefw_foundation::MenuHost::handle_text(item));
}

void slot_confirm(NxCtx* c, void*) {
    CtxScope scope(c);
    auto* item = reinterpret_cast<fefw_foundation::PluginMenuItem*>(NxModRegs(c)[0]);
    NxModRegs(c)[0] = static_cast<uint32_t>(fefw_foundation::MenuHost::handle_confirm(item));
}

void slot_step(NxCtx* c, void* dir_p) {
    CtxScope scope(c);
    auto* item = reinterpret_cast<fefw_foundation::PluginMenuItem*>(NxModRegs(c)[0]);
    int dir = static_cast<int>(reinterpret_cast<intptr_t>(dir_p));
    NxModRegs(c)[0] = static_cast<uint32_t>(fefw_foundation::MenuHost::handle_step(item, dir));
}

void slot_dtor(NxCtx* c, void* which) {
    CtxScope scope(c);
    auto* item = reinterpret_cast<fefw_foundation::PluginMenuItem*>(NxModRegs(c)[0]);
    int k = static_cast<int>(reinterpret_cast<intptr_t>(which));
    g_menu_host.handle_dtor(item, k);
}

void slot_config_set_pane(NxCtx* c, void*) {
    CtxScope scope(c);
    auto* item = reinterpret_cast<fefw_foundation::PluginMenuItem*>(NxModRegs(c)[0]);
    g_menu_host.handle_config_set_pane(item);
}

void slot_config_header_pane(NxCtx* c, void*) {
    CtxScope scope(c);
    auto* item = reinterpret_cast<fefw_foundation::PluginMenuItem*>(NxModRegs(c)[0]);
    g_menu_host.handle_config_header_pane(item);
}

void slot_config_is_fixed_pos(NxCtx* c, void*) { NxModRegs(c)[0] = 0; }

void on_system_menu(void*, uint64_t* regs) {
    g_menu_host.on_system_menu(reinterpret_cast<void*>(regs[g_system_menu_reg]));
}

void on_config_menu_items(void*, uint64_t* regs) {
    g_menu_host.on_config_menu_items(reinterpret_cast<void*>(regs[g_menu_host.config_tab_cfg().config_menu_reg]));
}

void on_config_tab_title_pre(void*, uint64_t* regs) { g_menu_host.on_config_tab_title_pre(regs); }

void on_config_tab_title_post(void*, uint64_t* regs) { g_menu_host.on_config_tab_title_post(regs); }

void on_config_item_set_pane(void*, uint64_t* regs) {
    g_menu_host.on_config_item_set_pane(reinterpret_cast<void*>(regs[0]));
}

void on_config_select_help(void*, uint64_t* regs) {
    g_menu_host.on_config_select_help(reinterpret_cast<void*>(regs[0]));
}

bool ensure_system_menu_hook() {
    if (!g_menu_host.is_ready()) return false;
    if (g_system_menu_hooked) return true;
    if (!api_register_mid_hook("system_menu", &on_system_menu, nullptr)) {
        logf(1, "no System menu: its hook site was not lifted");
        g_menu_host.disable();
        return false;
    }
    g_system_menu_hooked = true;
    return true;
}

bool ensure_config_tab_hooks() {
    if (g_config_tab_hook_state != 0) return g_config_tab_hook_state > 0;
    if (!g_host_nx || !g_menu_host.is_config_tab_ready()) {
        g_config_tab_hook_state = -1;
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

    // Phase 1: zero-side-effect pre-flight check (all 5 sites must be present and lifted).
    for (int i = 0; i < 5; ++i) {
        bool lifted = false;
        for (const auto& s : g_sites) {
            if (s.name != kSpecs[i].name) continue;
            if (!is_site_lifted(g_main + s.va, s.entry)) {
                lifted = false;
                break;
            }
            lifted = true;
        }
        if (!lifted) {
            logf(1, "no Options Mods tab: hook site '%s' was not lifted", kSpecs[i].name);
            g_config_tab_hook_state = -1;
            return false;
        }
    }

    // Phase 2: commit all 5 hook registrations.
    for (int i = 0; i < 5; ++i) {
        if (!api_register_mid_hook(kSpecs[i].name, kSpecs[i].fn, nullptr)) {
            logf(1, "no Options Mods tab: failed to hook '%s'", kSpecs[i].name);
            g_config_tab_hook_state = -1;
            return false;
        }
    }
    g_config_tab_hook_state = 1;
    return true;
}

int api_register_config_tab_provider(int order, FefwMenuProviderFn fn, void* user) {
    if (!fn || !ensure_config_tab_hooks()) return 0;
    return g_menu_host.register_config_tab_provider(order, fn, user);
}

int api_register_system_menu_provider(FefwMenuProviderFn fn, void* user) {
    if (!fn || !ensure_system_menu_hook()) return 0;
    return g_menu_host.register_system_menu_provider(fn, user);
}

int api_register_menu_group_provider(const char* group_name, FefwMenuProviderFn fn, void* user) {
    if (!ensure_system_menu_hook()) return 0;
    return g_menu_host.register_menu_group_provider(group_name, fn, user);
}

int api_register_menu_group_provider_ordered(const char* group_name, int order, FefwMenuProviderFn fn, void* user) {
    if (!ensure_system_menu_hook()) return 0;
    return g_menu_host.register_menu_group_provider_ordered(group_name, order, fn, user);
}

int api_register_menu_subgroup_provider(const char* group_name, const char* sub_id, int sub_order,
                                        const char* (*title_fn)(void* user, void* item), void* title_user,
                                        int item_order, const char* item_key, FefwMenuProviderFn fn, void* user) {
    if (!ensure_system_menu_hook()) return 0;
    return g_menu_host.register_menu_subgroup_provider(group_name, sub_id, sub_order, title_fn, title_user,
                                                       item_order, item_key, fn, user);
}

int api_register_menu_closed_callback(FefwMenuClosedFn fn, void* user) {
    if (!fn || !g_menu_host.is_ready()) return 0;
    int ok = g_menu_host.register_menu_closed_callback(fn, user);
    if (ok) ensure_on_frame();
    return ok;
}

void* api_menu_add_entry(void* menu, const FefwMenuEntry* entry) { return g_menu_host.add_entry(menu, entry); }
void* api_menu_add_config_header(void* menu, const FefwMenuEntry* entry) {
    return g_menu_host.add_config_header(menu, entry);
}
const char* api_get_main_build_id() { return main_build_id(g_api).c_str(); }
void* api_menu_open_submenu(void* item) { return g_menu_host.open_submenu(item); }
void api_menu_refresh(void* item) { g_menu_host.refresh(item); }
int api_menu_set_step(void* item, FefwMenuStepFn fn) { return fefw_foundation::MenuHost::set_step(item, fn); }
int api_register_service(const char* name, void* ptr) {
    const int ok = g_services.register_service(name, ptr);
    if (ok && name && std::strcmp(name, "fefw.skill_mask_logged") == 0 && ptr) {
        const size_t rows = g_last_skill_rows.load(std::memory_order_acquire);
        const uint32_t mask = *static_cast<const uint32_t*>(ptr);
        if (rows > 4096u && mask >= 0xFFFu && mask <= 0xFFFFu) {
            const size_t limit = static_cast<size_t>(mask) + 1u;
            if (rows > limit) {
                logf(1, "[WARN] Skill.bin rows (%zu) exceed active skill-index limit (%zu); widened skill-index patch required",
                     rows, limit);
            } else {
                logf(2, "Skill.bin rows (%zu) verified within active widened skill-index limit (%zu)", rows, limit);
            }
        }
    }
    return ok;
}
void* api_get_service(const char* name) { return g_services.get_service(name); }

// ---- settings: <mods>/fefw_settings.ini via shared SettingsStore ----------------------------------------------------
void load_settings_file(fefw_foundation::SettingsStore& store) {
    store.clear();
    if (g_settings_path.empty()) return;
    FILE* f = pc_open_file(g_settings_path, "rb");
    if (!f) return;
    static char buf[fefw_foundation::SettingsStore::kMaxIniBytes];
    size_t got = std::fread(buf, 1, sizeof(buf), f);
    std::fclose(f);
    store.parse_ini(buf, got);
}

int api_settings_get(const char* key, char* out, size_t out_size) {
    if (!key || !out || !out_size) return -1;
    static fefw_foundation::SettingsStore store;
    load_settings_file(store);
    return store.get(key, out, out_size);
}

int api_settings_set(const char* key, const char* value) {
    if (!key || !value) return -1;
    static fefw_foundation::SettingsStore store;
    load_settings_file(store);
    if (store.set(key, value) != 0) {
        logf(1, "settings: cannot store '%s' (count=%d/%d)", key, store.count(),
             fefw_foundation::SettingsStore::kMaxEntries);
        return -1;
    }
    if (g_settings_path.empty()) return 0;
    static char buf[fefw_foundation::SettingsStore::kMaxIniBytes];
    size_t n = store.format_ini(buf, sizeof(buf));
    std::string tmp = g_settings_path + ".tmp";
    FILE* f = pc_open_file(tmp, "wb");
    if (!f) {
        logf(1, "settings: cannot write %s", tmp.c_str());
        return 0;
    }
    bool ok = (n == 0) || (std::fwrite(buf, 1, n, f) == n);
    std::fclose(f);
    if (!ok || !pc_atomic_replace(tmp, g_settings_path)) {
        logf(1, "settings: cannot replace %s", g_settings_path.c_str());
    }
    return 0;
}

}  // namespace

NXMOD_EXPORT int nxmod_early(const NxModApi* api, const char* mod_dir) {
    set_settings_path_from_mod_dir(mod_dir);
    if (!api || api->version < NXMOD_MIN_VERSION || api->size < sizeof(NxModApi)) return 1;
    g_api = api;
    logf(2, "FEFW RuntimePatcher %s", fefw_foundation::runtime_version());

    g_overlays.clear();
    for (uint32_t i = 0, n = api->mod_count(); i < n; ++i) {
        if (const char* f = api->mod_folder(i)) g_overlays.push_back(std::string(f) + "/romfs");
    }
    fefw_foundation::HostFs fs;
    fs.read_file = host_read;
    fs.list_dir = host_list;

    g_plan = new fefw_foundation::VfsOverlayPlan();
    std::string err;
    if (!fefw_foundation::plan_vfs_overlays(g_overlays, fs, *g_plan, &err)) {
        logf(0, "planning failed: %s", err.empty() ? "unknown error" : err.c_str());
        return 1;
    }
    if (!g_plan->applied_mods.empty()) {
        std::string joined;
        for (size_t i = 0; i < g_plan->applied_mods.size(); ++i) {
            if (i > 0) joined += ", ";
            joined += g_plan->applied_mods[i];
        }
        logf(2, "mods (%zu): %s", g_plan->applied_mods.size(), joined.c_str());
    }
    for (const auto& w : g_plan->runtime_warnings) logf(1, "%s", w.c_str());
    fefw_foundation::publish_runtime_notice(*g_plan);
    if (g_plan->applied_mods.empty()) {
        logf(2, "no RuntimePatcher mods installed");
        return 0;
    }
    g_structural_patched_count.store(0, std::memory_order_relaxed);
    g_bulk_patched_count.store(0, std::memory_order_relaxed);
    // Before the edits themselves, so that a source which is patched too is kept as the game has it.
    for (const auto& vpath : g_plan->source_paths) {
        const bool from_mod = std::any_of(g_overlays.begin(), g_overlays.end(), [&](const std::string& ov) {
            return api->read_file((ov + vpath).c_str(), nullptr, 0) >= 0;
        });
        if (from_mod) continue;
        std::vector<uint8_t>& bytes = g_sources[vpath];  // std::map: the address stays
        if (!api->edit_file(vpath.c_str() + 1, &on_source, &bytes)) logf(1, "cannot read %s", vpath.c_str());
    }
    for (const auto& vpath : g_plan->target_paths) {
        g_targets.push_back(vpath);
        if (!api->edit_file(vpath.c_str() + (vpath[0] == '/' ? 1 : 0), &on_edit, &g_targets.back())) {
            logf(1, "cannot edit %s", vpath.c_str());
        }
    }
    logf(2, "%zu mod(s), %zu file(s) to patch", g_plan->applied_mods.size(), g_targets.size());
    return 0;
}

// Required: a DLL without nxmod_init is unloaded.
NXMOD_EXPORT int nxmod_init(const NxModApi* api, const char* mod_dir) {
    g_sources.clear();  // every file is built by now
    set_settings_path_from_mod_dir(mod_dir);
    if (api) {
        if (!g_api) g_api = api;
        if (!g_host_nx) g_host_nx = api;
    }
    const size_t s = g_structural_patched_count.load(std::memory_order_relaxed);
    const size_t b = g_bulk_patched_count.load(std::memory_order_relaxed);
    if (s > 0 || b > 0) {
        logf(2, "VFS overlay applied: %zu structural file(s), %zu alias/delta file(s)", s, b);
    }
    return 0;
}

// Pre-attach query so multi-version plugin DLLs can select the matching game config and sites for the lifted build.
NXMOD_EXPORT const char* fefw_nxmod_host_build_id(const NxModApi* nx_api) {
    if (nx_api) {
        if (!g_api) g_api = nx_api;
        if (!g_host_nx) g_host_nx = nx_api;
        load_lifted_sites(nx_api);
    }
    return main_build_id(g_api).c_str();
}

// Single process-wide FefwApi host entry point called by every code-plugin DLL's nxmod_init().
NXMOD_EXPORT const FefwApi* fefw_nxmod_host_attach(const NxModApi* nx_api, const char* mod_dir,
                                                   const FefwHostGameConfig* game_cfg, const FefwHostSite* sites,
                                                   int site_count) {
    if (!nx_api || nx_api->version < 2 || nx_api->size < offsetof(NxModApi, edit_file)) return nullptr;
    if (!game_cfg || game_cfg->abi_version != FEFW_NXMOD_HOST_ABI_VERSION ||
        game_cfg->size < offsetof(FefwHostGameConfig, config_tab)) {
        return nullptr;
    }
    set_settings_path_from_mod_dir(mod_dir);
    if (!g_main) g_main = nx_api->main_base;
    if (!g_api) g_api = nx_api;
    if (!g_host_nx) g_host_nx = nx_api;
    load_lifted_sites(nx_api);
    merge_sites(sites, site_count);

    if (!g_host_initialized) {
        g_host_nx = nx_api;
        if (!g_api) g_api = nx_api;
        if (g_overlays.empty() && nx_api->version >= 3 && nx_api->size >= sizeof(NxModApi) && nx_api->mod_count &&
            nx_api->mod_folder) {
            for (uint32_t i = 0, n = nx_api->mod_count(); i < n; ++i) {
                if (const char* f = nx_api->mod_folder(i)) g_overlays.push_back(std::string(f) + "/romfs");
            }
        }
        g_main = nx_api->main_base;
        g_system_menu_reg = game_cfg->system_menu_reg;
        g_t0 = std::chrono::steady_clock::now();

        bool menu_ok = nx_api->is_mapped(g_main + game_cfg->menu_resume, 4) &&
                       *reinterpret_cast<const uint32_t*>(g_main + game_cfg->menu_resume) == game_cfg->menu_resume_insn;
        if (menu_ok) {
            fefw_foundation::MenuPlatform plat{};
            plat.main_base = static_cast<uintptr_t>(g_main);
            plat.call_game = &api_call_game;
            plat.slot_text = nx_api->make_function(&slot_text, nullptr);
            plat.slot_confirm = nx_api->make_function(&slot_confirm, nullptr);
            plat.slot_left = nx_api->make_function(&slot_step, reinterpret_cast<void*>(static_cast<intptr_t>(-1)));
            plat.slot_right = nx_api->make_function(&slot_step, reinterpret_cast<void*>(static_cast<intptr_t>(1)));
            plat.slot_dtor[0] = nx_api->make_function(&slot_dtor, reinterpret_cast<void*>(0));
            plat.slot_dtor[1] = nx_api->make_function(&slot_dtor, reinterpret_cast<void*>(1));
            menu_ok = g_menu_host.init(game_cfg->menu, plat);
        }
        if (!menu_ok) logf(1, "menu service off (unknown game build or no function slots)");

        g_fefw_api.version = FEFW_PLUGIN_API_VERSION;
        g_fefw_api.size = sizeof(FefwApi);
        g_fefw_api.main_base = static_cast<uintptr_t>(g_main);
        g_fefw_api.log = &api_log;
        g_fefw_api.register_system_menu_provider = &api_register_system_menu_provider;
        g_fefw_api.register_frame_callback = &api_register_frame_callback;
        g_fefw_api.inject_buttons = &api_inject_buttons;
        g_fefw_api.menu_add_entry = &api_menu_add_entry;
        g_fefw_api.menu_open_submenu = &api_menu_open_submenu;
        g_fefw_api.menu_refresh = &api_menu_refresh;
        g_fefw_api.is_readable = &api_is_readable;
        g_fefw_api.register_mid_hook = &api_register_mid_hook;
        g_fefw_api.get_language = &api_get_language;
        g_fefw_api.call_game = &api_call_game;
        g_fefw_api.register_menu_closed_callback = &api_register_menu_closed_callback;
        g_fefw_api.call_game_sret = &api_call_game_sret;
        g_fefw_api.settings_get = &api_settings_get;
        g_fefw_api.settings_set = &api_settings_set;
        g_fefw_api.menu_set_step = &api_menu_set_step;
        g_fefw_api.register_menu_group_provider = &api_register_menu_group_provider;
        g_fefw_api.register_menu_group_provider_ordered = &api_register_menu_group_provider_ordered;
        g_fefw_api.register_menu_subgroup_provider = &api_register_menu_subgroup_provider;
        g_fefw_api.register_service = &api_register_service;
        g_fefw_api.get_service = &api_get_service;
        g_fefw_api.vfs_list_dir = &api_vfs_list_dir;
        g_fefw_api.vfs_read_file = &api_vfs_read_file;
        g_fefw_api.blob_register = &api_blob_register;
        g_fefw_api.blob_read = &api_blob_read;
        g_fefw_api.blob_write = &api_blob_write;
        g_fefw_api.register_plugins_ready_callback = &api_register_plugins_ready_callback;
        g_fefw_api.host_realloc = &api_host_realloc;
        g_fefw_api.menu_is_open = &api_menu_is_open;
        g_fefw_api.register_mid_hook_ordered = &api_register_mid_hook_ordered;
        g_fefw_api.register_mid_hook_at = &api_register_mid_hook_at;
        g_fefw_api.register_config_tab_provider = &api_register_config_tab_provider;
        g_fefw_api.menu_add_config_header = &api_menu_add_config_header;
        g_fefw_api.get_main_build_id = &api_get_main_build_id;

        g_host_initialized = true;
    }

    static FefwRuntimeStatusV1 s_pc_runtime_status = {
        1u, static_cast<uint32_t>(sizeof(FefwRuntimeStatusV1)), 0u, 1u, 0u, 0u, 0u, nullptr,
    };
    if (!g_services.get_service(FEFW_RUNTIME_STATUS_SERVICE_V1)) {
        g_services.register_service(FEFW_RUNTIME_STATUS_SERVICE_V1, &s_pc_runtime_status);
    }
    ++s_pc_runtime_status.loaded_plugin_count;

    constexpr size_t kMinConfigTabHostSize =
        offsetof(FefwHostGameConfig, config_tab) + offsetof(FefwConfigTabConfig, config_header_build_pane);
    if (g_menu_host.is_ready() && game_cfg->size >= kMinConfigTabHostSize &&
        game_cfg->config_tab.config_menu_vtable != 0) {
        const bool has_header_fields = game_cfg->size >= sizeof(FefwHostGameConfig) &&
                                       game_cfg->config_tab.config_header_build_pane != 0 &&
                                       game_cfg->config_tab.config_set_text_raw != 0 &&
                                       game_cfg->config_tab.config_header_title_pane_va != 0 &&
                                       game_cfg->config_tab.vt_post_attach != 0;
        const bool has_fixed_pos =
            game_cfg->size >= sizeof(FefwHostGameConfig) && game_cfg->config_tab.vt_is_fixed_pos != 0;
        const bool need_init = !g_menu_host.is_config_tab_ready() ||
                               (has_header_fields && !g_menu_host.is_config_header_ready()) ||
                               (has_fixed_pos && !g_menu_host.has_config_is_fixed_pos());
        if (need_init) {
            if (!g_slot_config_pane) {
                g_slot_config_pane = g_host_nx->make_function(&slot_config_set_pane, nullptr);
            }
            if (has_header_fields && !g_slot_config_header_pane) {
                g_slot_config_header_pane = g_host_nx->make_function(&slot_config_header_pane, nullptr);
            }
            if (has_fixed_pos && !g_slot_config_is_fixed_pos) {
                g_slot_config_is_fixed_pos = g_host_nx->make_function(&slot_config_is_fixed_pos, nullptr);
            }
            FefwConfigTabConfig ccfg{};
            const size_t avail = game_cfg->size - offsetof(FefwHostGameConfig, config_tab);
            const size_t copy_bytes = avail < sizeof(FefwConfigTabConfig) ? avail : sizeof(FefwConfigTabConfig);
            std::memcpy(&ccfg, &game_cfg->config_tab, copy_bytes);
            if (g_slot_config_pane &&
                g_menu_host.init_config_tab(ccfg, g_slot_config_pane,
                                            has_header_fields ? g_slot_config_header_pane : 0,
                                            has_fixed_pos ? g_slot_config_is_fixed_pos : 0)) {
                if (g_config_tab_hook_state < 0) g_config_tab_hook_state = 0;
                g_menu_host.register_runtime_info_row();
            }
        }
    }
    return &g_fefw_api;
}
