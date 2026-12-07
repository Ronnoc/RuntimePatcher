// SPDX-License-Identifier: MIT
// FEFW RuntimePatcher — standalone clean-room NPDM KAC patcher CLI (drag-and-drop friendly).
//
// Reads a user's own dumped vanilla `main.npdm` (never modifies it in place), enables the 7
// memory-management KAC SVCs required for dynamic runtime code patching, and writes the patched
// copy into `FEFW_RuntimePatcher/exefs/main.npdm` (or an explicit output path).
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <string>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#include "fefw_foundation/npdm_patcher.h"

namespace fs = std::filesystem;

namespace {

std::string path_to_utf8(const fs::path& p) {
    auto u8 = p.u8string();
    return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
}

fs::path utf8_to_path(const std::string& s) {
    return fs::path(std::u8string(reinterpret_cast<const char8_t*>(s.data()), s.size()));
}

bool launched_from_explorer() {
#ifdef _WIN32
    DWORD pids[2] = {};
    DWORD count = GetConsoleProcessList(pids, 2);
    return count == 1;
#else
    return false;
#endif
}

void maybe_pause(bool should_pause) {
    if (!should_pause) return;
    std::printf("\nPress Enter to close... / 按回车键关闭...");
    std::fflush(stdout);
    int ch = std::getchar();
    (void)ch;
}

fs::path executable_dir(const char* argv0) {
#ifdef _WIN32
    wchar_t buf[MAX_PATH * 4] = {};
    DWORD n = GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(std::size(buf)));
    if (n > 0 && n < std::size(buf)) {
        return fs::path(buf).parent_path();
    }
#endif
    std::error_code ec;
    fs::path p = fs::absolute(fs::path(argv0 ? argv0 : "."), ec);
    return ec ? fs::current_path() : p.parent_path();
}

void print_usage(const char* prog) {
    std::printf(
        "FEFW RuntimePatcher — NPDM KAC Patcher (clean-room, Switch 1 & Switch 2)\n"
        "\n"
        "Usage:\n"
        "  %s <vanilla main.npdm | game exefs folder> [output main.npdm]\n"
        "  %s --check <main.npdm>\n"
        "\n"
        "Drag-and-drop (Windows):\n"
        "  Drag your dumped vanilla main.npdm (or the game's exefs folder) onto\n"
        "  fefw_npdm_patcher.exe. The patched file is written to:\n"
        "    <this folder>/exefs/main.npdm\n"
        "  Your original dumped main.npdm is NEVER modified.\n"
        "\n"
        "用法（中文）:\n"
        "  将你自行 dump 的原版 main.npdm（或游戏 exefs 文件夹）直接拖到本程序上，\n"
        "  程序会自动在当前目录的 exefs/main.npdm 生成补丁文件（绝不修改原版文件）。\n",
        prog, prog);
}

bool read_file_bytes(const fs::path& p, std::vector<uint8_t>* out, std::string* err) {
    std::ifstream in(p, std::ios::binary | std::ios::ate);
    if (!in) {
        if (err) *err = "failed to open input file: " + path_to_utf8(p);
        return false;
    }
    std::streamsize sz = in.tellg();
    if (sz < 0) {
        if (err) *err = "failed to query file size: " + path_to_utf8(p);
        return false;
    }
    if (static_cast<uint64_t>(sz) < 0x80u || static_cast<uint64_t>(sz) > fefw_foundation::npdm::kMaxNpdmBytes) {
        if (err) {
            *err = "input file is not a valid main.npdm (size must be 128 B .. 16 MiB; did you drag an NSP/XCI or "
                   "main binary instead of main.npdm?): " +
                   path_to_utf8(p);
        }
        return false;
    }
    in.seekg(0, std::ios::beg);
    out->resize(static_cast<size_t>(sz));
    if (sz > 0 && !in.read(reinterpret_cast<char*>(out->data()), sz)) {
        if (err) *err = "failed to read input file: " + path_to_utf8(p);
        return false;
    }
    return true;
}

bool write_file_bytes(const fs::path& p, const std::vector<uint8_t>& data, std::string* err) {
    std::error_code ec;
    if (p.has_parent_path()) fs::create_directories(p.parent_path(), ec);
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    if (!out) {
        if (err) *err = "failed to open output file for writing: " + path_to_utf8(p);
        return false;
    }
    if (!data.empty() && !out.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()))) {
        if (err) *err = "failed to write output file: " + path_to_utf8(p);
        return false;
    }
    return true;
}

bool resolve_input_npdm(const fs::path& input, fs::path* out_file, std::string* err) {
    std::error_code ec;
    if (fs::is_regular_file(input, ec)) {
        *out_file = input;
        return true;
    }
    if (fs::is_directory(input, ec)) {
        fs::path direct = input / "main.npdm";
        if (fs::is_regular_file(direct, ec)) {
            *out_file = direct;
            return true;
        }
        fs::path nested = input / "exefs" / "main.npdm";
        if (fs::is_regular_file(nested, ec)) {
            *out_file = nested;
            return true;
        }
        if (err) *err = "no main.npdm found inside folder: " + path_to_utf8(input);
        return false;
    }
    if (err) *err = "input path not found: " + path_to_utf8(input);
    return false;
}

fs::path resolve_default_output(const fs::path& exe_dir) {
    std::error_code ec;
    if (fs::is_directory(exe_dir / "exefs", ec)) {
        return exe_dir / "exefs" / "main.npdm";
    }
    if (fs::is_directory(exe_dir / "FEFW_RuntimePatcher" / "exefs", ec)) {
        return exe_dir / "FEFW_RuntimePatcher" / "exefs" / "main.npdm";
    }
    return exe_dir / "main.npdm";
}

bool same_target_path(const fs::path& a, const fs::path& b) {
    std::error_code ec;
    if (fs::exists(b, ec) && fs::equivalent(a, b, ec)) return true;
    fs::path ca = fs::weakly_canonical(a, ec);
    if (ec) ca = fs::absolute(a, ec);
    fs::path cb = fs::weakly_canonical(b, ec);
    if (ec) cb = fs::absolute(b, ec);
    return ca == cb;
}

int run_main(int argc, char** argv) {
    const bool pause = launched_from_explorer();
    if (argc < 2) {
        print_usage("fefw_npdm_patcher");
        maybe_pause(pause);
        return 1;
    }

    std::string arg1 = argv[1];
    if (arg1 == "-h" || arg1 == "--help") {
        print_usage("fefw_npdm_patcher");
        return 0;
    }

    if (arg1 == "--check") {
        if (argc < 3) {
            std::fprintf(stderr, "[!] --check requires a path to main.npdm\n");
            return 1;
        }
        fs::path src;
        std::string err;
        if (!resolve_input_npdm(utf8_to_path(argv[2]), &src, &err)) {
            std::fprintf(stderr, "[!] %s\n", err.c_str());
            return 1;
        }
        std::vector<uint8_t> raw;
        if (!read_file_bytes(src, &raw, &err)) {
            std::fprintf(stderr, "[!] %s\n", err.c_str());
            return 1;
        }
        std::set<uint32_t> aci_svcs, acid_svcs;
        if (!fefw_foundation::npdm::inspect_npdm_svcs(raw.data(), raw.size(), &aci_svcs, &acid_svcs, &err)) {
            std::fprintf(stderr, "[!] %s\n", err.c_str());
            return 1;
        }
        bool ready = fefw_foundation::npdm::has_all_required_svcs(aci_svcs, acid_svcs);
        std::printf("[%c] %s (%zu bytes; ACI0=%zu SVCs, ACID=%zu SVCs; dynamic hooks %s)\n",
                    ready ? '+' : '!', path_to_utf8(src).c_str(), raw.size(), aci_svcs.size(), acid_svcs.size(),
                    ready ? "ENABLED" : "NOT ENABLED");
        return ready ? 0 : 2;
    }

    fs::path src;
    std::string err;
    if (!resolve_input_npdm(utf8_to_path(arg1), &src, &err)) {
        std::fprintf(stderr, "[!] %s\n", err.c_str());
        maybe_pause(pause);
        return 1;
    }

    fs::path dst = (argc >= 3) ? utf8_to_path(argv[2]) : resolve_default_output(executable_dir(argv[0]));
    {
        std::error_code ec;
        if (fs::is_directory(dst, ec)) dst /= "main.npdm";
    }
    if (same_target_path(src, dst)) {
        std::fprintf(stderr, "[!] refusing to overwrite source NPDM in place: %s\n", path_to_utf8(src).c_str());
        maybe_pause(pause);
        return 1;
    }

    std::vector<uint8_t> raw;
    if (!read_file_bytes(src, &raw, &err)) {
        std::fprintf(stderr, "[!] %s\n", err.c_str());
        maybe_pause(pause);
        return 1;
    }

    std::vector<uint8_t> patched;
    if (!fefw_foundation::npdm::patch_npdm_bytes(raw.data(), raw.size(), &patched, &err)) {
        std::fprintf(stderr, "[!] %s\n", err.c_str());
        maybe_pause(pause);
        return 1;
    }

    if (!write_file_bytes(dst, patched, &err)) {
        std::fprintf(stderr, "[!] %s\n", err.c_str());
        maybe_pause(pause);
        return 1;
    }

    std::set<uint32_t> aci_svcs, acid_svcs;
    fefw_foundation::npdm::inspect_npdm_svcs(patched.data(), patched.size(), &aci_svcs, &acid_svcs);
    std::string dst_utf8 = path_to_utf8(dst);
    std::printf("[+] Patched NPDM written to: %s\n", dst_utf8.c_str());
    std::printf("    Size: %zu bytes | ACI0: %zu SVCs | ACID: %zu SVCs | Dynamic hooks: ENABLED\n",
                patched.size(), aci_svcs.size(), acid_svcs.size());
    std::printf("[+] 补丁已生成至: %s（原版文件未修改）\n", dst_utf8.c_str());
    maybe_pause(pause);
    return 0;
}

}  // namespace

#ifdef _WIN32
int wmain(int argc, wchar_t** wargv) {
    SetConsoleOutputCP(CP_UTF8);
    std::vector<std::string> storage;
    storage.reserve(static_cast<size_t>(argc));
    for (int i = 0; i < argc; ++i) {
        int needed = WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, nullptr, 0, nullptr, nullptr);
        std::string s(needed > 0 ? static_cast<size_t>(needed - 1) : 0, '\0');
        if (needed > 1) WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, s.data(), needed, nullptr, nullptr);
        storage.push_back(std::move(s));
    }
    std::vector<char*> argv_ptrs;
    argv_ptrs.reserve(storage.size());
    for (auto& s : storage) argv_ptrs.push_back(s.data());
    return run_main(argc, argv_ptrs.data());
}
#else
int main(int argc, char** argv) { return run_main(argc, argv); }
#endif
