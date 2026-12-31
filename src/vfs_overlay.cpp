// SPDX-License-Identifier: MIT
// FEFW RuntimePatcher — Universal Virtual RomFS Table Overlay Engine
#include "fefw_foundation/vfs_overlay.h"
#include "fefw_foundation/asset_patcher.h"
#include "fefw_foundation/version.h"

#include <cstdio>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#ifndef FEFW_FOUNDATION_NO_STD_FILESYSTEM
#include <filesystem>
#include <fstream>
#endif
#include <map>
#include <set>

namespace fefw_foundation {
namespace {

// ============================================================================
// Host path helpers ('/'-joined UTF-8 strings, see HostFs)
// ============================================================================
std::string path_join(const std::string& a, const std::string& b) {
    if (a.empty()) return b;
    if (a.back() == '/' || a.back() == '\\') return a + b;
    return a + "/" + b;
}

std::string path_parent(const std::string& p) {
    size_t end = p.size();
    while (end > 0 && (p[end - 1] == '/' || p[end - 1] == '\\')) --end;
    size_t pos = p.find_last_of("/\\", end == 0 ? 0 : end - 1);
    if (end == 0 || pos == std::string::npos) return {};
    if (pos > 0 && p[pos - 1] == ':') return p.substr(0, pos + 1);  // "C:/x" -> "C:/", "Contents:/x" -> "Contents:/"
    if (pos == 0) return p.substr(0, 1);
    return p.substr(0, pos);
}

bool path_has_ext(const std::string& p, const char* ext) {
    size_t n = std::strlen(ext);
    return p.size() >= n && p.compare(p.size() - n, n, ext) == 0;
}

// ============================================================================
// Minimal, Zero-Dependency JSON Parser (RFC 8259)
// ============================================================================
struct JsonVal {
    enum class Type { kNull, kBool, kNumber, kString, kArray, kObject };
    Type type = Type::kNull;
    bool b_val = false;
    double num_val = 0.0;
    int64_t int_val = 0;
    std::string str_val;
    std::vector<JsonVal> arr_val;
    std::map<std::string, JsonVal> obj_val;

    bool is_null() const { return type == Type::kNull; }
    bool is_obj() const { return type == Type::kObject; }
    bool is_arr() const { return type == Type::kArray; }
    bool is_str() const { return type == Type::kString; }
    bool is_num() const { return type == Type::kNumber; }
    bool is_bool() const { return type == Type::kBool; }

    const JsonVal* get(const std::string& k) const {
        if (type != Type::kObject) return nullptr;
        auto it = obj_val.find(k);
        return (it != obj_val.end()) ? &it->second : nullptr;
    }

    std::string str_or(const std::string& k, const std::string& def = "") const {
        const auto* v = get(k);
        return (v && v->type == Type::kString) ? v->str_val : def;
    }

    int64_t int_or(const std::string& k, int64_t def = 0) const {
        const auto* v = get(k);
        return (v && v->type == Type::kNumber) ? v->int_val : def;
    }

    bool bool_or(const std::string& k, bool def = false) const {
        const auto* v = get(k);
        return (v && v->type == Type::kBool) ? v->b_val : def;
    }
};

class JsonParser {
public:
    explicit JsonParser(const std::string& s) : s_(s) {}

    bool parse(JsonVal& out) {
        skip_ws();
        return parse_val(out);
    }

private:
    const std::string& s_;
    size_t p_ = 0;

    void skip_ws() {
        while (p_ < s_.size()) {
            unsigned char c = static_cast<unsigned char>(s_[p_]);
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
                p_++;
            } else if (c == '/' && p_ + 1 < s_.size() && s_[p_ + 1] == '/') {
                p_ += 2;
                while (p_ < s_.size() && s_[p_] != '\n') p_++;
            } else {
                break;
            }
        }
    }

    bool parse_val(JsonVal& out) {
        skip_ws();
        if (p_ >= s_.size()) return false;
        char c = s_[p_];
        if (c == '{') return parse_obj(out);
        if (c == '[') return parse_arr(out);
        if (c == '"') {
            out.type = JsonVal::Type::kString;
            return parse_str(out.str_val);
        }
        if (c == 't' && s_.compare(p_, 4, "true") == 0) {
            p_ += 4;
            out.type = JsonVal::Type::kBool;
            out.b_val = true;
            return true;
        }
        if (c == 'f' && s_.compare(p_, 5, "false") == 0) {
            p_ += 5;
            out.type = JsonVal::Type::kBool;
            out.b_val = false;
            return true;
        }
        if (c == 'n' && s_.compare(p_, 4, "null") == 0) {
            p_ += 4;
            out.type = JsonVal::Type::kNull;
            return true;
        }
        if (c == '-' || (c >= '0' && c <= '9')) {
            return parse_num(out);
        }
        return false;
    }

    static void append_utf8(std::string& out, uint32_t cp) {
        if (cp < 0x80) {
            out.push_back(static_cast<char>(cp));
        } else if (cp < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }

    bool parse_hex4(uint16_t& out) {
        if (p_ + 4 > s_.size()) return false;
        out = 0;
        for (int i = 0; i < 4; i++) {
            char c = s_[p_++];
            out <<= 4;
            if (c >= '0' && c <= '9') out |= (c - '0');
            else if (c >= 'a' && c <= 'f') out |= (c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') out |= (c - 'A' + 10);
            else return false;
        }
        return true;
    }

    bool parse_str(std::string& out) {
        out.clear();
        if (p_ >= s_.size() || s_[p_] != '"') return false;
        p_++;
        while (p_ < s_.size()) {
            char c = s_[p_++];
            if (c == '"') return true;
            if (c == '\\') {
                if (p_ >= s_.size()) return false;
                char esc = s_[p_++];
                switch (esc) {
                    case '"': out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/': out.push_back('/'); break;
                    case 'b': out.push_back('\b'); break;
                    case 'f': out.push_back('\f'); break;
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    case 'u': {
                        uint16_t u1 = 0;
                        if (!parse_hex4(u1)) return false;
                        uint32_t cp = u1;
                        if (u1 >= 0xD800 && u1 <= 0xDBFF && p_ + 2 <= s_.size() && s_[p_] == '\\' && s_[p_ + 1] == 'u') {
                            p_ += 2;
                            uint16_t u2 = 0;
                            if (!parse_hex4(u2)) return false;
                            cp = 0x10000 + (((u1 - 0xD800) << 10) | (u2 - 0xDC00));
                        }
                        append_utf8(out, cp);
                        break;
                    }
                    default: out.push_back(esc); break;
                }
            } else {
                out.push_back(c);
            }
        }
        return false;
    }

    bool parse_num(JsonVal& out) {
        size_t start = p_;
        if (s_[p_] == '-') p_++;
        while (p_ < s_.size() && s_[p_] >= '0' && s_[p_] <= '9') p_++;
        bool is_float = false;
        if (p_ < s_.size() && s_[p_] == '.') {
            is_float = true;
            p_++;
            while (p_ < s_.size() && s_[p_] >= '0' && s_[p_] <= '9') p_++;
        }
        if (p_ < s_.size() && (s_[p_] == 'e' || s_[p_] == 'E')) {
            is_float = true;
            p_++;
            if (p_ < s_.size() && (s_[p_] == '+' || s_[p_] == '-')) p_++;
            while (p_ < s_.size() && s_[p_] >= '0' && s_[p_] <= '9') p_++;
        }
        std::string sub = s_.substr(start, p_ - start);
        out.type = JsonVal::Type::kNumber;
        if (is_float) {
            out.num_val = std::strtod(sub.c_str(), nullptr);
            out.int_val = static_cast<int64_t>(out.num_val);
        } else {
            out.int_val = std::strtoll(sub.c_str(), nullptr, 10);
            out.num_val = static_cast<double>(out.int_val);
        }
        return true;
    }

    bool parse_arr(JsonVal& out) {
        out.type = JsonVal::Type::kArray;
        out.arr_val.clear();
        p_++;  // skip '['
        skip_ws();
        if (p_ < s_.size() && s_[p_] == ']') {
            p_++;
            return true;
        }
        while (p_ < s_.size()) {
            JsonVal elem;
            if (!parse_val(elem)) return false;
            out.arr_val.push_back(std::move(elem));
            skip_ws();
            if (p_ < s_.size() && s_[p_] == ',') {
                p_++;
                continue;
            }
            if (p_ < s_.size() && s_[p_] == ']') {
                p_++;
                return true;
            }
            return false;
        }
        return false;
    }

    bool parse_obj(JsonVal& out) {
        out.type = JsonVal::Type::kObject;
        out.obj_val.clear();
        p_++;  // skip '{'
        skip_ws();
        if (p_ < s_.size() && s_[p_] == '}') {
            p_++;
            return true;
        }
        while (p_ < s_.size()) {
            skip_ws();
            std::string key;
            if (!parse_str(key)) return false;
            skip_ws();
            if (p_ >= s_.size() || s_[p_] != ':') return false;
            p_++;
            JsonVal val;
            if (!parse_val(val)) return false;
            out.obj_val[std::move(key)] = std::move(val);
            skip_ws();
            if (p_ < s_.size() && s_[p_] == ',') {
                p_++;
                continue;
            }
            if (p_ < s_.size() && s_[p_] == '}') {
                p_++;
                return true;
            }
            return false;
        }
        return false;
    }
};

// ============================================================================
// High-Level Manifest & Generic Table Patch Applier
// ============================================================================
// Active HostFs for the current apply_vfs_overlays() call (set on entry, single-threaded use).
const HostFs* g_host_fs = nullptr;

bool read_host_file(const std::string& p, std::vector<uint8_t>& out) {
    out.clear();
    return g_host_fs && g_host_fs->read_file && g_host_fs->read_file(p, out);
}

TableValue json_to_table_value(const JsonVal& jv, const TableField& f) {
    if (jv.is_null()) return TableValue::make_null();
    if (f.is_2d() && jv.is_arr()) {
        TableArray2D arr2d;
        TableField elem_f = f;
        elem_f.type_name = f.element_type();
        for (const auto& row_j : jv.arr_val) {
            TableArray1D inner;
            if (row_j.is_arr()) {
                for (const auto& cell_j : row_j.arr_val) {
                    inner.push_back(json_to_table_value(cell_j, elem_f));
                }
            }
            arr2d.push_back(std::move(inner));
        }
        return TableValue::make_array2d(std::move(arr2d));
    }
    if (f.is_array() && jv.is_arr()) {
        TableArray1D arr1d;
        TableField elem_f = f;
        elem_f.type_name = f.element_type();
        for (const auto& cell_j : jv.arr_val) {
            arr1d.push_back(json_to_table_value(cell_j, elem_f));
        }
        return TableValue::make_array1d(std::move(arr1d));
    }

    std::string et = f.element_type();
    if (et == "b8" || et == "b16" || et == "b32") {
        int w = (et == "b8") ? 8 : ((et == "b16") ? 16 : 32);
        if (jv.is_num()) return TableValue::make_flags(static_cast<uint32_t>(jv.int_val), w);
        if (jv.is_str() && jv.str_val.rfind("0x", 0) == 0) {
            uint32_t bits = static_cast<uint32_t>(std::strtoul(jv.str_val.c_str() + 2, nullptr, 16));
            return TableValue::make_flags(bits, w);
        }
    }
    if (et == "f32" || et == "float") {
        if (jv.is_num()) return TableValue::make_float(jv.num_val);
    }
    if (et == "string" || et == "data" || et == "ref") {
        if (jv.is_str()) {
            if (jv.str_val.empty()) return TableValue::make_null();
            return TableValue::make_string(jv.str_val);
        }
        return TableValue::make_null();
    }
    if (jv.is_num()) return TableValue::make_int(jv.int_val);
    if (jv.is_bool()) return TableValue::make_int(jv.b_val ? 1 : 0);
    if (jv.is_str()) return TableValue::make_string(jv.str_val);
    return TableValue::make_null();
}

TableArray1D make_str_array(const JsonVal* arr_j) {
    TableArray1D res;
    if (arr_j && arr_j->is_arr()) {
        for (const auto& item : arr_j->arr_val) {
            if (item.is_str()) res.push_back(TableValue::make_string(item.str_val));
        }
    }
    return res;
}

void apply_class_manifest_to_job_table(GameTable& job_sheet, const JsonVal& manifest) {
    const auto* classes = manifest.get("classes");
    if (!classes || !classes->is_arr()) return;

    // 1. First pass: upsert all new class rows at the end of Job.bin so intra-mod `ref` targets exist
    for (const auto& cls : classes->arr_val) {
        if (!cls.is_obj()) continue;
        std::string key = cls.str_or("key");
        std::string clone_base = cls.str_or("clone_base", "JID_兵士");
        if (key.empty()) continue;

        TableRow& row = job_sheet.upsert_keyed_row(key, clone_base);
        if (row.values.size() < 134) continue;

        row.values[0] = TableValue::make_string(cls.str_or("name_id"));
        row.values[1] = TableValue::make_string(cls.str_or("help_id"));
        if (const auto* mv = cls.get("movement_type")) row.values[2] = TableValue::make_int(mv->int_val);
        int64_t rank = cls.int_or("rank", 2);
        row.values[3] = TableValue::make_int(rank);
        if (const auto* gen = cls.get("gender")) row.values[4] = TableValue::make_int(gen->int_val);
        row.values[5] = TableValue::make_int(0);

        // Col 7: Lower Class, Col 8: Upper Class, Col 9: Dismount Target Class
        std::string lower = cls.str_or("lower_class");
        std::string upper = cls.str_or("upper_class");
        std::string dismount = cls.str_or("dismount_target");
        row.values[7] = lower.empty() ? TableValue::make_null() : TableValue::make_string(lower);
        row.values[8] = upper.empty() ? TableValue::make_null() : TableValue::make_string(upper);
        row.values[9] = dismount.empty() ? TableValue::make_null() : TableValue::make_string(dismount);

        std::string mount_rid = cls.str_or("mount_rid");
        row.values[11] = mount_rid.empty() ? TableValue::make_null() : TableValue::make_string(mount_rid);
        row.values[12] = TableValue::make_int(1);

        row.values[13] = TableValue::make_array1d({});
        row.values[14] = TableValue::make_array1d(make_str_array(cls.get("innate_skills")));
        for (int c = 15; c <= 19; c++) row.values[c] = TableValue::make_array1d({});
        row.values[20] = TableValue::make_array1d(make_str_array(cls.get("attribute_skills")));
        row.values[21] = TableValue::make_array1d(make_str_array(cls.get("mastery_skills")));
        row.values[22] = TableValue::make_null();

        // Base Stats (Col 23..33)
        if (const auto* bs = cls.get("base_stats"); bs && bs->is_obj()) {
            const char* kStatKeys[11] = {"hp", "str", "mag", "dex", "spd", "lck", "def", "res", "cha", "vision", "mov"};
            for (int i = 0; i < 11; i++) {
                if (const auto* sv = bs->get(kStatKeys[i])) row.values[23 + i] = TableValue::make_int(sv->int_val);
            }
        }

        // Stat Modifiers (Col 34..44)
        if (const auto* sm = cls.get("stat_modifiers"); sm && sm->is_obj()) {
            const char* kStatKeys[11] = {"hp", "str", "mag", "dex", "spd", "lck", "def", "res", "cha", "vision", "mov"};
            for (int i = 0; i < 11; i++) {
                row.values[34 + i] = TableValue::make_int(sm->int_or(kStatKeys[i], 0));
            }
        }

        // Stat Caps (Col 45..55): always 99
        for (int c = 45; c <= 55; c++) row.values[c] = TableValue::make_int(99);

        // Enemy stat scaling columns (Col 56..66)
        if (const auto* es = cls.get("enemy_scalings"); es && es->is_arr()) {
            for (size_t i = 0; i < es->arr_val.size() && i < 11; i++) {
                row.values[56 + i] = TableValue::make_int(es->arr_val[i].int_val);
            }
        }

        // Growths % (Col 67..77)
        if (const auto* gr = cls.get("growths"); gr && gr->is_obj()) {
            const char* kGrowthKeys[9] = {"hp", "str", "mag", "dex", "spd", "lck", "def", "res", "cha"};
            for (int i = 0; i < 9; i++) {
                row.values[67 + i] = TableValue::make_int(gr->int_or(kGrowthKeys[i], 0));
            }
            row.values[76] = TableValue::make_int(0);
            row.values[77] = TableValue::make_int(0);
        }

        // Weapon EXP (Col 78..90)
        if (const auto* wexp = cls.get("weapon_exp"); wexp && wexp->is_obj()) {
            const char* kWepKeys[13] = {
                "sword", "lance", "axe", "bow", "brawling", "reason",
                "white_magic", "special", "infantry", "riding", "armored", "flying", "authority"
            };
            for (int i = 0; i < 13; i++) {
                if (const auto* wv = wexp->get(kWepKeys[i])) {
                    row.values[78 + i] = TableValue::make_int(wv->int_val);
                } else {
                    row.values[78 + i] = TableValue::make_int(-1);
                }
            }
        }

        // Mastery & Battle EXP (Col 91, 92)
        row.values[91] = TableValue::make_int(rank == 2 ? 60 : (rank == 3 ? 100 : 130));
        row.values[92] = TableValue::make_int(rank == 2 ? 15 : (rank == 3 ? 20 : 25));
        row.values[93] = TableValue::make_int(0);
        row.values[94] = TableValue::make_int(1);
        row.values[95] = TableValue::make_int(2);
        row.values[96] = TableValue::make_int(3);

        // Exam Requirements (Col 97..132)
        const auto* exam = cls.get("exam");
        if (exam && exam->is_obj()) {
            const char* kWepKeys[13] = {
                "sword", "lance", "axe", "bow", "brawling", "reason",
                "white_magic", "special", "infantry", "riding", "armored", "flying", "authority"
            };
            const auto* reqs = exam->get("requirements");
            for (int i = 0; i < 13; i++) {
                int64_t rv = (reqs && reqs->is_obj()) ? reqs->int_or(kWepKeys[i], 0) : 0;
                row.values[97 + i] = TableValue::make_int(rv);
            }
            if (rank == 2) {
                row.values[110] = TableValue::make_int(1);
                row.values[111] = TableValue::make_int(2);
                row.values[112] = TableValue::make_int(15);
            } else {
                row.values[110] = TableValue::make_int(0);
                row.values[111] = TableValue::make_int(1);
                row.values[112] = TableValue::make_int(15);
            }
            row.values[113] = TableValue::make_array1d({});
            row.values[114] = TableValue::make_array1d({});
            std::string seal = exam->str_or("seal");
            row.values[115] = seal.empty() ? TableValue::make_null() : TableValue::make_string(seal);
            row.values[117] = TableValue::make_int(rank == 2 ? 30 : 15);
            int64_t return_seal = (rank == 5) ? 1 : 0;
            if (const auto* rs = exam->get("return_seal")) {
                if (rs->is_bool()) return_seal = rs->b_val ? 1 : 0;
                else if (rs->is_num()) return_seal = rs->int_val ? 1 : 0;
            }
            row.values[118] = TableValue::make_int(return_seal);
            std::string wdisp = exam->str_or("weapon_display");
            row.values[120] = wdisp.empty() ? TableValue::make_null() : TableValue::make_string(wdisp);
            row.values[121] = TableValue::make_int(cls.int_or("system", 0));

            const char* kStatKeys[11] = {"hp", "str", "mag", "dex", "spd", "lck", "def", "res", "cha", "vision", "mov"};
            const auto* mins = exam->get("stat_minimums");
            for (int i = 0; i < 11; i++) {
                int64_t mv = (mins && mins->is_obj()) ? mins->int_or(kStatKeys[i], 0) : 0;
                row.values[122 + i] = TableValue::make_int(mv);
            }
        } else {
            // Dismounted / non-exam form
            for (int w = 97; w <= 109; w++) row.values[w] = TableValue::make_int(0);
            row.values[110] = TableValue::make_int(15);
            row.values[111] = TableValue::make_int(15);
            row.values[112] = TableValue::make_int(15);
            row.values[113] = TableValue::make_array1d({});
            row.values[114] = TableValue::make_array1d({});
            row.values[115] = TableValue::make_null();
            row.values[116] = TableValue::make_array1d({});
            row.values[117] = TableValue::make_int(0);
            row.values[118] = TableValue::make_int(0);
            row.values[120] = TableValue::make_null();
            row.values[121] = TableValue::make_int(0);
            for (int c = 122; c <= 132; c++) row.values[c] = TableValue::make_int(0);
        }

        // Assets (Col 119: Icon Name, Col 133: Model AID)
        if (const auto* assets = cls.get("assets"); assets && assets->is_obj()) {
            std::string icon_name = assets->str_or("icon_name");
            if (!icon_name.empty()) row.values[119] = TableValue::make_string(icon_name);
            std::string model_aid = assets->str_or("model_aid");
            if (!model_aid.empty()) row.values[133] = TableValue::make_string(model_aid);
        }

        // Direct column overrides if specified via "column_overrides"
        if (const auto* col_ov = cls.get("column_overrides"); col_ov && col_ov->is_obj()) {
            for (const auto& [col_str, jval] : col_ov->obj_val) {
                int col_i = std::atoi(col_str.c_str());
                if (col_i >= 0 && static_cast<size_t>(col_i) < job_sheet.fields.size()) {
                    row.values[static_cast<size_t>(col_i)] = json_to_table_value(jval, job_sheet.fields[static_cast<size_t>(col_i)]);
                }
            }
        }
    }

    // 2. Second pass: apply progression relinks (`relink_progression`) onto existing classes
    for (const auto& cls : classes->arr_val) {
        if (!cls.is_obj()) continue;
        const auto* relink = cls.get("relink_progression");
        if (!relink || !relink->is_obj()) continue;
        for (const auto& [target_jid, links] : relink->obj_val) {
            if (!links.is_obj()) continue;
            TableRow* target_row = job_sheet.find_row(target_jid);
            if (!target_row || target_row->values.size() < 10) continue;
            if (const auto* lo = links.get("lower"); lo && lo->is_str()) {
                target_row->values[7] = TableValue::make_string(lo->str_val);
            }
            if (const auto* up = links.get("upper"); up && up->is_str()) {
                target_row->values[8] = TableValue::make_string(up->str_val);
            }
        }
    }
}

void apply_skill_manifest_to_skill_table(GameTable& skill_sheet, const JsonVal& manifest) {
    const auto* skills = manifest.get("custom_skills");
    if (!skills || !skills->is_arr()) return;

    for (const auto& sk : skills->arr_val) {
        if (!sk.is_obj()) continue;
        std::string key = sk.str_or("key");
        std::string clone_from = sk.str_or("clone_from", "SID_高速飛行術");
        if (key.empty()) continue;

        TableRow& row = skill_sheet.upsert_keyed_row(key, clone_from);
        if (row.values.size() < 155) continue;

        row.values[0] = TableValue::make_string(sk.str_or("name_id"));
        row.values[1] = TableValue::make_null();
        row.values[2] = TableValue::make_string(sk.str_or("help_id"));
        std::string arg0 = sk.str_or("arg0");
        if (!arg0.empty()) {
            row.values[3] = TableValue::make_array1d({TableValue::make_string(arg0)});
        }
        row.values[8] = TableValue::make_int(1);     // Passive / Equippable skill
        row.values[12] = TableValue::make_int(1);    // Learn priority
        row.values[15] = TableValue::make_int(140);  // Equip priority
        if (const auto* tm = sk.get("timing")) row.values[19] = TableValue::make_int(tm->int_val);
        if (const auto* st = sk.get("stance")) row.values[20] = TableValue::make_int(st->int_val);
        row.values[30] = TableValue::make_array1d({});  // Clear required skill lock
        row.values[34] = TableValue::make_array2d({});  // Clear invalidating skill lock
        row.values[37] = TableValue::make_flags(0x0BFF, 16);

        // Reset inherited stat buffs from prototype before applying custom buffs
        for (int c = 56; c <= 65; c++) row.values[c] = TableValue::make_int(0);
        if (const auto* buffs = sk.get("buffs"); buffs && buffs->is_obj()) {
            if (const auto* v = buffs->get("atk")) row.values[56] = TableValue::make_int(v->int_val);
            if (const auto* v = buffs->get("phys_atk")) row.values[57] = TableValue::make_int(v->int_val);
            if (const auto* v = buffs->get("mag_atk")) row.values[58] = TableValue::make_int(v->int_val);
            if (const auto* v = buffs->get("def")) row.values[59] = TableValue::make_int(v->int_val);
            if (const auto* v = buffs->get("res")) row.values[60] = TableValue::make_int(v->int_val);
            if (const auto* v = buffs->get("hit")) row.values[61] = TableValue::make_int(v->int_val);
            if (const auto* v = buffs->get("avo")) row.values[62] = TableValue::make_int(v->int_val);
            if (const auto* v = buffs->get("crit")) row.values[63] = TableValue::make_int(v->int_val);
            if (const auto* v = buffs->get("ddg")) row.values[64] = TableValue::make_int(v->int_val);
            if (const auto* v = buffs->get("as")) row.values[65] = TableValue::make_int(v->int_val);
        }

        row.values[140] = TableValue::make_flags(0x000F, 16);
        std::string proto_icon = sk.str_or("proto_icon");
        if (!proto_icon.empty()) {
            row.values[154] = TableValue::make_string(proto_icon);
        } else {
            row.values[154] = TableValue::make_string("IconSkill_" + key);
        }

        // Direct column overrides if specified via "column_overrides"
        if (const auto* col_ov = sk.get("column_overrides"); col_ov && col_ov->is_obj()) {
            for (const auto& [col_str, jval] : col_ov->obj_val) {
                int col_i = std::atoi(col_str.c_str());
                if (col_i >= 0 && static_cast<size_t>(col_i) < skill_sheet.fields.size()) {
                    row.values[static_cast<size_t>(col_i)] = json_to_table_value(jval, skill_sheet.fields[static_cast<size_t>(col_i)]);
                }
            }
        }
    }
}

void apply_class_manifest_to_asset_table(std::vector<GameTable>& asset_sheets, const JsonVal& manifest) {
    if (asset_sheets.size() < 5) return;
    const auto* classes = manifest.get("classes");
    if (!classes || !classes->is_arr()) return;

    GameTable& s0 = asset_sheets[0];
    GameTable& s4 = asset_sheets[4];

    std::map<std::string, std::string> clause_replacements;
    for (const auto& cls : classes->arr_val) {
        if (!cls.is_obj()) continue;
        std::string key = cls.str_or("key");
        std::string clone_from = cls.str_or("clone_base");
        if (const auto* assets = cls.get("assets"); assets && assets->is_obj()) {
            std::string ac = assets->str_or("clone_from");
            if (!ac.empty()) clone_from = ac;
        }
        if (key.empty() || clone_from.empty()) continue;

        // 1. Sheet 4 (条件セット): clone row
        s4.upsert_keyed_row(key, clone_from);

        // 2. Register 2D clause replacements for Sheet 0
        clause_replacements[clone_from] = key;
        clause_replacements["!" + clone_from] = "!" + key;
    }

    if (!clause_replacements.empty()) {
        s0.clone_2d_array_clauses(0, clause_replacements);
    }
}

// Strict column resolver: accepts ASCII digits (0..fields.size()-1) OR exact field name.
// Returns -1 on miss (never silently falls back to column 0 like std::atoi).
int resolve_column_index(const GameTable& sheet, const std::string& col_spec) {
    if (col_spec.empty()) return -1;
    bool all_digits = true;
    for (char c : col_spec) {
        if (c < '0' || c > '9') {
            all_digits = false;
            break;
        }
    }
    if (all_digits) {
        size_t idx = 0;
        for (char c : col_spec) {
            idx = idx * 10u + static_cast<size_t>(c - '0');
            if (idx >= sheet.fields.size()) return -1;
        }
        return static_cast<int>(idx);
    }
    for (size_t i = 0; i < sheet.fields.size(); ++i) {
        if (sheet.fields[i].name == col_spec) return static_cast<int>(i);
    }
    return -1;
}

int resolve_column_val(const GameTable& sheet, const JsonVal* v, int def = -1) {
    if (!v) return def;
    if (v->is_num()) {
        int ci = static_cast<int>(v->num_val);
        return (ci >= 0 && static_cast<size_t>(ci) < sheet.fields.size()) ? ci : -1;
    }
    if (v->is_str()) return resolve_column_index(sheet, v->str_val);
    return def;
}

void apply_columns_to_row(const GameTable& sheet, TableRow& row, const JsonVal* cols) {
    if (!cols || !cols->is_obj()) return;
    if (row.values.size() < sheet.fields.size()) {
        row.values.resize(sheet.fields.size(), TableValue::make_null());
    }
    for (const auto& [c_str, jval] : cols->obj_val) {
        int ci = resolve_column_index(sheet, c_str);
        if (ci >= 0 && static_cast<size_t>(ci) < sheet.fields.size()) {
            row.values[static_cast<size_t>(ci)] = json_to_table_value(jval, sheet.fields[static_cast<size_t>(ci)]);
        }
    }
}

void apply_column_ops_to_row(const GameTable& sheet, TableRow& row, const JsonVal* ops_arr) {
    if (!ops_arr || !ops_arr->is_arr()) return;
    if (row.values.size() < sheet.fields.size()) {
        row.values.resize(sheet.fields.size(), TableValue::make_null());
    }
    for (const auto& cop : ops_arr->arr_val) {
        if (!cop.is_obj()) continue;
        int ci = resolve_column_val(sheet, cop.get("column"), -1);
        if (ci < 0 || static_cast<size_t>(ci) >= sheet.fields.size()) continue;
        const TableField& field = sheet.fields[static_cast<size_t>(ci)];
        TableValue& cell = row.values[static_cast<size_t>(ci)];
        std::string mode = cop.str_or("mode");
        if (mode.empty()) mode = cop.str_or("op");

        if (mode == "ARRAY_APPEND_UNIQUE" || mode == "ARRAY_APPEND") {
            const bool unique = (mode == "ARRAY_APPEND_UNIQUE");
            if (cell.kind != TableValue::Kind::kArray1D) {
                cell = TableValue::make_array1d({});
            }
            const JsonVal* vals = cop.get("values");
            TableField elem_field = field;
            elem_field.type_name = field.element_type();
            auto push_one = [&](const JsonVal& jv) {
                TableValue tv = json_to_table_value(jv, elem_field);
                if (unique) {
                    std::string s = tv.to_string();
                    for (const auto& ex : cell.arr_1d) {
                        if (ex.to_string() == s) return;
                    }
                }
                cell.arr_1d.push_back(std::move(tv));
            };
            if (vals && vals->is_arr()) {
                for (const auto& jv : vals->arr_val) push_one(jv);
            } else if (const JsonVal* single = cop.get("value")) {
                push_one(*single);
            }
        } else if (mode == "ARRAY_REMOVE") {
            if (cell.kind != TableValue::Kind::kArray1D) continue;
            std::set<std::string> targets;
            TableField elem_field = field;
            elem_field.type_name = field.element_type();
            if (const JsonVal* vals = cop.get("values"); vals && vals->is_arr()) {
                for (const auto& jv : vals->arr_val) {
                    targets.insert(json_to_table_value(jv, elem_field).to_string());
                }
            } else if (const JsonVal* single = cop.get("value")) {
                targets.insert(json_to_table_value(*single, elem_field).to_string());
            }
            if (!targets.empty()) {
                cell.arr_1d.erase(
                    std::remove_if(cell.arr_1d.begin(), cell.arr_1d.end(),
                                   [&](const TableValue& v) { return targets.count(v.to_string()) != 0; }),
                    cell.arr_1d.end());
            }
        } else if (mode == "FLAGS_OR" || mode == "FLAGS_AND_NOT") {
            uint32_t mask = static_cast<uint32_t>(cop.int_or("mask", cop.int_or("value", 0)));
            const bool is_or = (mode == "FLAGS_OR");
            if (cell.kind == TableValue::Kind::kNull) {
                std::string tn = field.type_name;
                if (tn == "b8" || tn == "b16" || tn == "b32" ||
                    tn.find("flag") != std::string::npos || tn.find("Flag") != std::string::npos ||
                    tn.find("bit") != std::string::npos || tn.find("Bit") != std::string::npos) {
                    int w = (tn == "b32") ? 32 : (tn == "b16") ? 16 : (tn == "b8") ? 8 : (field.size > 0 ? field.size * 8 : 8);
                    cell = TableValue::make_flags(0u, w);
                } else {
                    cell = TableValue::make_int(0);
                }
            }
            if (cell.kind == TableValue::Kind::kFlags) {
                if (is_or) cell.flags_val.bits |= mask;
                else cell.flags_val.bits &= ~mask;
            } else if (cell.kind == TableValue::Kind::kInt) {
                uint64_t u = static_cast<uint64_t>(cell.int_val);
                if (is_or) u |= static_cast<uint64_t>(mask);
                else u &= ~static_cast<uint64_t>(mask);
                cell.int_val = static_cast<int64_t>(u);
            }
        }
    }
}

void apply_generic_table_patches(std::vector<GameTable>& sheets, const JsonVal& patches_arr) {
    if (!patches_arr.is_arr()) return;
    for (const auto& op : patches_arr.arr_val) {
        if (!op.is_obj()) continue;
        GameTable* sheet_ptr = resolve_patch_sheet(sheets, static_cast<int>(op.int_or("sheet", 0)), op.str_or("sheet_name"));
        if (!sheet_ptr) continue;
        GameTable& sheet = *sheet_ptr;
        std::string type = op.str_or("op");

        if (type == "UPSERT_KEYED_ROW") {
            std::string key = op.str_or("key");
            std::string clone_from = op.str_or("clone_from");
            if (key.empty()) continue;
            TableRow& row = sheet.upsert_keyed_row(key, clone_from);
            apply_columns_to_row(sheet, row, op.get("columns"));
            apply_column_ops_to_row(sheet, row, op.get("column_ops"));
        } else if (type == "APPEND_MATRIX_ROW") {
            // Square "row x row" sheets where each row holds one array entry per row of the sheet, in row order
            // (e.g. a pair-affinity table stored as an upper triangle):
            //   { "op": "APPEND_MATRIX_ROW", "sheet": 0, "column": 0, "key": "<new row key>",
            //     "pair": { "default": 1, "<existing row key>": 3, ... } }
            // Appends the row (array of N+1 zeros) and pads every existing row's array to N+1 entries with its
            // pair value, so several mods can each append a row. Idempotent: skipped when the key exists.
            std::string key = op.str_or("key");
            int col = resolve_column_val(sheet, op.get("column"), 0);
            if (key.empty() || col < 0 || static_cast<size_t>(col) >= sheet.fields.size() || sheet.find_row(key)) continue;
            const auto* pair = op.get("pair");
            int64_t def = pair && pair->is_obj() ? pair->int_or("default", 0) : 0;
            size_t n = sheet.rows.size() + 1;
            for (auto& r : sheet.rows) {
                if (static_cast<size_t>(col) >= r.values.size()) continue;
                TableValue& v = r.values[static_cast<size_t>(col)];
                if (v.kind != TableValue::Kind::kArray1D) v = TableValue::make_array1d({});
                int64_t pv = (pair && pair->is_obj() && pair->get(r.key)) ? pair->int_or(r.key, def) : def;
                while (v.arr_1d.size() + 1 < n) v.arr_1d.push_back(TableValue::make_int(0));
                if (v.arr_1d.size() < n) v.arr_1d.push_back(TableValue::make_int(pv));
            }
            TableRow& row = sheet.upsert_keyed_row(key, "");
            row.values[static_cast<size_t>(col)] = TableValue::make_array1d(TableArray1D(n, TableValue::make_int(0)));
        } else if (type == "PATCH_EXISTING_ROW") {
            std::string key = op.str_or("target_key");
            TableRow* row = sheet.find_row(key);
            if (!row) continue;
            apply_columns_to_row(sheet, *row, op.get("columns"));
            apply_column_ops_to_row(sheet, *row, op.get("column_ops"));
        } else if (type == "PATCH_ROW_WHERE") {
            // Keyless rows matched by a column's value: { "op": "PATCH_ROW_WHERE", "sheet": 0, "match_column": 0,
            //   "equals": "...", "occurrence"?: 0, "columns": { "1": 1 } }
            int mc = resolve_column_val(sheet, op.get("match_column"), 0);
            std::string want = op.str_or("equals");
            int want_occ = static_cast<int>(op.int_or("occurrence", -1));
            int seen_occ = 0;
            if (mc < 0 || static_cast<size_t>(mc) >= sheet.fields.size()) continue;
            for (auto& r : sheet.rows) {
                if (static_cast<size_t>(mc) >= r.values.size() || r.values[static_cast<size_t>(mc)].to_string() != want) {
                    continue;
                }
                if (want_occ >= 0 && seen_occ++ != want_occ) continue;
                apply_columns_to_row(sheet, r, op.get("columns"));
                apply_column_ops_to_row(sheet, r, op.get("column_ops"));
                if (want_occ >= 0) break;
            }
        } else if (type == "PATCH_GROUP_ROW_WHERE") {
            std::string group = op.str_or("group");
            int mc = resolve_column_val(sheet, op.get("match_column"), 0);
            std::string want = op.str_or("equals");
            int want_occ = static_cast<int>(op.int_or("occurrence", -1));
            int seen_occ = 0;
            if (group.empty() || mc < 0 || static_cast<size_t>(mc) >= sheet.fields.size()) continue;
            for (auto& r : sheet.rows) {
                if (r.group != group || static_cast<size_t>(mc) >= r.values.size() ||
                    r.values[static_cast<size_t>(mc)].to_string() != want) {
                    continue;
                }
                if (want_occ >= 0 && seen_occ++ != want_occ) continue;
                apply_columns_to_row(sheet, r, op.get("columns"));
                apply_column_ops_to_row(sheet, r, op.get("column_ops"));
                if (want_occ >= 0) break;
            }
        } else if (type == "APPEND_GROUP_ROWS") {
            // Batched append into a grouped sheet (O(N) single vector insert + single renumber):
            // { "op": "APPEND_GROUP_ROWS", "sheet": 1, "group": "Shop_A", "create_if_missing"?: true,
            //   "clone_from_group"?: "...", "clone_group_index"?: 0, "rows": [ { "0": ..., ... }, ... ] }
            std::string group = op.str_or("group");
            const auto* rs = op.get("rows");
            if (group.empty() || !rs || !rs->is_arr() || rs->arr_val.empty()) continue;
            const bool create_if_missing = op.bool_or("create_if_missing", true);
            const TableRow* proto_ptr = nullptr;
            TableRow proto_copy;
            if (op.get("clone_group_index") != nullptr || !op.str_or("clone_from_group").empty()) {
                std::string src_group = op.str_or("clone_from_group", group);
                int ci_src = static_cast<int>(op.int_or("clone_group_index", 0));
                for (const auto& r : sheet.rows) {
                    if (r.group == src_group && r.sub == ci_src) {
                        proto_copy = r;
                        proto_ptr = &proto_copy;
                        break;
                    }
                }
            }
            size_t valid_count = 0;
            for (const auto& rj : rs->arr_val) {
                if (rj.is_obj()) ++valid_count;
            }
            if (valid_count == 0) continue;
            if (TableRow* base = sheet.append_group_rows(group, proto_ptr, valid_count, create_if_missing)) {
                size_t idx = 0;
                for (const auto& rj : rs->arr_val) {
                    if (!rj.is_obj()) continue;
                    apply_columns_to_row(sheet, base[idx], &rj);
                    if (const auto* rk = rj.get("_row_key"); rk && rk->is_str() && !rk->str_val.empty()) {
                        base[idx].key = rk->str_val;
                    }
                    ++idx;
                }
            }
        } else if (type == "INSERT_GROUP_ROW" || type == "UPSERT_GROUP_ROW") {
            // Grouped sheets (HubDispos, Shop, Learnsets, ...):
            // - INSERT_GROUP_ROW: requires existing group; skips when `unique_column` matches; clones row 0 by default.
            // - UPSERT_GROUP_ROW: creates group if missing; updates matching `unique_column` row in place; otherwise
            //   inserts a clean field-typed blank row (unless `clone_group_index` is explicitly specified) so multiple
            //   mods cooperatively appending to the same group are load-order independent.
            const bool is_upsert = (type == "UPSERT_GROUP_ROW");
            std::string group = op.str_or("group");
            if (group.empty()) continue;
            int uniq = resolve_column_val(sheet, op.get("unique_column"), -1);
            std::map<size_t, TableValue> new_vals;
            if (const auto* cols = op.get("columns"); cols && cols->is_obj()) {
                for (const auto& [c_str, jval] : cols->obj_val) {
                    int ci = resolve_column_index(sheet, c_str);
                    if (ci >= 0 && static_cast<size_t>(ci) < sheet.fields.size()) {
                        new_vals[static_cast<size_t>(ci)] = json_to_table_value(jval, sheet.fields[static_cast<size_t>(ci)]);
                    }
                }
            }
            TableRow* matched = nullptr;
            if (uniq >= 0) {
                auto it = new_vals.find(static_cast<size_t>(uniq));
                for (auto& r : sheet.rows) {
                    if (it != new_vals.end() && r.group == group && static_cast<size_t>(uniq) < r.values.size() &&
                        r.values[static_cast<size_t>(uniq)].to_string() == it->second.to_string()) {
                        matched = &r;
                        break;
                    }
                }
            }
            if (matched) {
                if (is_upsert) {
                    apply_columns_to_row(sheet, *matched, op.get("columns"));
                    apply_column_ops_to_row(sheet, *matched, op.get("column_ops"));
                    std::string rk = op.str_or("row_key");
                    if (!rk.empty()) matched->key = std::move(rk);
                }
                continue;
            }
            const TableRow* proto = nullptr;
            const bool has_explicit_clone = (op.get("clone_group_index") != nullptr || !op.str_or("clone_from_group").empty());
            if (!is_upsert || has_explicit_clone) {
                std::string src_group = op.str_or("clone_from_group", group);
                int ci_src = static_cast<int>(op.int_or("clone_group_index", 0));
                for (const auto& r : sheet.rows) {
                    if (r.group == src_group && r.sub == ci_src) {
                        proto = &r;
                        break;
                    }
                }
            }
            if (TableRow* row = sheet.insert_group_row(group, proto, is_upsert)) {
                for (auto& [ci, v] : new_vals) row->values[ci] = std::move(v);
                apply_column_ops_to_row(sheet, *row, op.get("column_ops"));
                std::string rk = op.str_or("row_key");
                if (!rk.empty()) row->key = std::move(rk);
            }
        } else if (type == "DELETE_ROW") {
            std::string key = op.str_or("target_key");
            if (!key.empty()) {
                sheet.delete_row_by_key(key);
            } else if (op.get("match_column") != nullptr) {
                int mc = resolve_column_val(sheet, op.get("match_column"), -1);
                if (mc >= 0) sheet.delete_rows_where(static_cast<size_t>(mc), op.str_or("equals"));
            }
        } else if (type == "DELETE_GROUP_ROW") {
            std::string group = op.str_or("group");
            int mc = resolve_column_val(sheet, op.get("match_column"), -1);
            if (!group.empty() && mc >= 0) {
                sheet.delete_group_rows_where(group, static_cast<size_t>(mc), op.str_or("equals"));
            }
        } else if (type == "SET_GROUP_ROWS") {
            // Grouped sheets (Growth learnsets ...): { "op": "SET_GROUP_ROWS", "sheet": 3,
            //   "group": "LID_new", "proto_group": "LID_existing", "rows": [ { "0": 1, "3": "SID_..." }, ... ] }
            // Replaces the group's rows (the group is created at the end when missing). Each row starts from a
            // field-typed blank row (or zeroed proto_group row), then gets its columns.
            std::string group = op.str_or("group");
            std::string pg = op.str_or("proto_group", group);
            if (group.empty()) continue;
            TableRow blank = sheet.make_blank_row();
            if (!pg.empty()) {
                for (const auto& r : sheet.rows) {
                    if (r.group == pg) {
                        blank = r;
                        for (auto& val : blank.values) {
                            if (val.kind == TableValue::Kind::kArray1D) val.arr_1d.clear();
                            else if (val.kind == TableValue::Kind::kArray2D) val.arr_2d.clear();
                            else val = TableValue::make_null();
                        }
                        break;
                    }
                }
            }
            std::vector<TableRow> new_rows;
            if (const auto* rs = op.get("rows"); rs && rs->is_arr()) {
                for (const auto& rj : rs->arr_val) {
                    if (!rj.is_obj()) continue;
                    TableRow nr = blank;
                    nr.key.clear();
                    apply_columns_to_row(sheet, nr, &rj);
                    if (const auto* rk = rj.get("_row_key"); rk && rk->is_str() && !rk->str_val.empty()) {
                        nr.key = rk->str_val;
                    }
                    new_rows.push_back(std::move(nr));
                }
            }
            sheet.set_group_rows(group, std::move(new_rows));
        } else if (type == "APPEND_ROW") {
            // Keyless/condition rows (AssetTable sheet 0 ...): { "op": "APPEND_ROW", "sheet": 0, "key": "",
            //   "clone_from_clause": { "column": 0, "clause": ["AID_..."] }, "columns": { "0": [["AID_new"]], ... } }
            // Idempotent: skipped when a row with identical column-0 value already exists, unless
            // "allow_duplicate": true (keyless rows of keyed groups, e.g. dated rows that all start with []).
            const TableRow* proto = nullptr;
            if (const auto* cf = op.get("clone_from_clause"); cf && cf->is_obj()) {
                std::vector<std::string> clause;
                if (const auto* cl = cf->get("clause"); cl && cl->is_arr()) {
                    for (const auto& s : cl->arr_val) {
                        if (s.is_str()) clause.push_back(s.str_val);
                    }
                }
                int ccol = resolve_column_val(sheet, cf->get("column"), 0);
                if (ccol >= 0) proto = sheet.find_row_by_clause(static_cast<size_t>(ccol), clause);
            }
            // "clone_from_where": { "column": 0, "equals": "<string>" } -- template = first row whose string column
            // equals the value; the new row is inserted right after it (same section of a sectioned sheet).
            if (const auto* cw = op.get("clone_from_where"); !proto && cw && cw->is_obj()) {
                int wc_i = resolve_column_val(sheet, cw->get("column"), 0);
                std::string want = cw->str_or("equals");
                if (wc_i >= 0) {
                    size_t wc = static_cast<size_t>(wc_i);
                    for (const auto& r : sheet.rows) {
                        if (wc < r.values.size() && r.values[wc].kind == TableValue::Kind::kString &&
                            r.values[wc].str_val == want) {
                            proto = &r;
                            break;
                        }
                    }
                }
            }
            std::map<size_t, TableValue> new_vals;
            if (const auto* cols = op.get("columns"); cols && cols->is_obj()) {
                for (const auto& [c_str, jval] : cols->obj_val) {
                    int ci = resolve_column_index(sheet, c_str);
                    if (ci >= 0 && static_cast<size_t>(ci) < sheet.fields.size()) {
                        new_vals[static_cast<size_t>(ci)] = json_to_table_value(jval, sheet.fields[static_cast<size_t>(ci)]);
                    }
                }
            }
            TableRow* duplicate_row = nullptr;
            if (const auto* match = op.get("match_clause"); match && match->is_arr()) {
                std::vector<std::string> want;
                for (const auto& x : match->arr_val) if (x.is_str()) want.push_back(x.str_val);
                for (auto& r : sheet.rows) {
                    if (r.values.empty() || r.values[0].kind != TableValue::Kind::kArray2D) continue;
                    for (const auto& inner : r.values[0].arr_2d) {
                        bool ok = true;
                        for (const auto& w : want)
                            if (std::find_if(inner.begin(), inner.end(), [&](const TableValue& v) { return v.kind == TableValue::Kind::kString && v.str_val == w; }) == inner.end()) { ok = false; break; }
                        if (ok) { duplicate_row = &r; break; }
                    }
                    if (duplicate_row) break;
                }
                if (duplicate_row) {
                    if (auto it = new_vals.find(0); it != new_vals.end() && it->second.kind == TableValue::Kind::kArray2D)
                        for (auto clause : it->second.arr_2d) duplicate_row->values[0].arr_2d.push_back(std::move(clause));
                    for (auto& [ci, v] : new_vals) if (ci != 0) duplicate_row->values[ci] = std::move(v);
                    continue;
                }
            }
            bool duplicate = false;
            const auto* ad = op.get("allow_duplicate");
            const bool allow_dup = ad && ad->is_bool() && ad->b_val;
            const auto* rd = op.get("replace_duplicate");
            const bool replace_dup = rd && rd->is_bool() && rd->b_val;
            if (auto it = new_vals.find(0); !allow_dup && it != new_vals.end() && it->second.kind == TableValue::Kind::kArray2D) {
                for (const auto& r : sheet.rows) {
                    if (!r.values.empty() && r.values[0].kind == TableValue::Kind::kArray2D &&
                        r.values[0].to_string() == it->second.to_string()) {
                        duplicate = true;
                        duplicate_row = const_cast<TableRow*>(&r);
                        break;
                    }
                }
            }
            if (duplicate && !replace_dup) continue;
            if (duplicate && duplicate_row) {
                for (auto& [ci, v] : new_vals) duplicate_row->values[ci] = std::move(v);
                apply_column_ops_to_row(sheet, *duplicate_row, op.get("column_ops"));
                continue;
            }
            TableRow& row = sheet.append_row(op.str_or("key"), proto);
            for (auto& [ci, v] : new_vals) {
                row.values[ci] = std::move(v);
            }
            apply_column_ops_to_row(sheet, row, op.get("column_ops"));
        } else if (type == "CLONE_2D_ARRAY_CLAUSES") {
            int col_idx = resolve_column_val(sheet, op.get("column"), 0);
            std::map<std::string, std::string> repl;
            if (const auto* r_obj = op.get("replacements"); r_obj && r_obj->is_obj()) {
                for (const auto& [k, v] : r_obj->obj_val) {
                    if (v.is_str()) repl[k] = v.str_val;
                }
            }
            if (!repl.empty() && col_idx >= 0) {
                sheet.clone_2d_array_clauses(static_cast<size_t>(col_idx), repl);
            }
        }
    }
}

void collect_localization_entries(const JsonVal& manifest,
                                  std::map<std::string, std::map<std::string, std::string>>& lang_to_job_msgs,
                                  std::map<std::string, std::map<std::string, std::string>>& lang_to_skill_msgs) {
    // 1. Class localizations -> Job.msbt.zst
    // Supports per-class "localization" (for multi-class packs) with fallback to top-level manifest "localization".
    const auto* classes = manifest.get("classes");
    const auto* top_loc = manifest.get("localization");
    if (classes && classes->is_arr()) {
        for (const auto& cls : classes->arr_val) {
            if (!cls.is_obj()) continue;
            const auto* loc = cls.get("localization");
            if (!loc || !loc->is_obj()) loc = top_loc;
            if (!loc || !loc->is_obj()) continue;
            std::string name_id = cls.str_or("name_id");
            std::string help_id = cls.str_or("help_id");
            for (const auto& [lang, l_obj] : loc->obj_val) {
                if (!l_obj.is_obj()) continue;
                if (!name_id.empty()) lang_to_job_msgs[lang][name_id] = l_obj.str_or("name");
                if (!help_id.empty()) lang_to_job_msgs[lang][help_id] = l_obj.str_or("help");
            }
        }
    }

    // 2. Skill localizations -> Skill.msbt.zst
    const auto* skills = manifest.get("custom_skills");
    if (skills && skills->is_arr()) {
        for (const auto& sk : skills->arr_val) {
            if (!sk.is_obj()) continue;
            std::string name_id = sk.str_or("name_id");
            std::string help_id = sk.str_or("help_id");
            const auto* sk_loc = sk.get("localization");
            if (!sk_loc || !sk_loc->is_obj()) continue;
            for (const auto& [lang, l_obj] : sk_loc->obj_val) {
                if (!l_obj.is_obj()) continue;
                if (!name_id.empty()) lang_to_skill_msgs[lang][name_id] = l_obj.str_or("name");
                if (!help_id.empty()) lang_to_skill_msgs[lang][help_id] = l_obj.str_or("help");
            }
        }
    }
}

bool unpack_delta_json(const std::vector<uint8_t>& delta_bytes, std::string& out_json) {
    if (delta_bytes.size() < 64 || std::memcmp(delta_bytes.data(), "FWDL", 4) != 0) return false;
    uint32_t j_off = 0, j_sz = 0;
    std::memcpy(&j_off, delta_bytes.data() + 16, 4);
    std::memcpy(&j_sz, delta_bytes.data() + 20, 4);
    if (static_cast<size_t>(j_off) + j_sz > delta_bytes.size()) return false;
    out_json.assign(reinterpret_cast<const char*>(delta_bytes.data() + j_off), j_sz);
    return true;
}

struct DiscoveredMod {
    std::string id;
    std::string mod_root;
    JsonVal manifest;
};

// Texture/icon data files ("data", "icon_texture", ...) named by a manifest. Looked up in order:
//   1. "resources_dir" in the manifest (relative to the manifest's folder), when given
//   2. <mod root>/resources                      (source layout; packaged mods: <Classes>/resources)
//   3. <mod root>/romfs/GameData/Classes/resources (packages read through a root manifest.json)
bool read_mod_res(const DiscoveredMod& m, const std::string& file_name, std::vector<uint8_t>& out) {
    std::vector<std::string> dirs;
    const std::string custom = m.manifest.str_or("resources_dir");
    if (!custom.empty()) dirs.push_back(path_join(m.mod_root, custom));
    dirs.push_back(path_join(m.mod_root, "resources"));
    dirs.push_back(m.mod_root);
    dirs.push_back(path_join(path_join(path_join(path_join(m.mod_root, "romfs"), "GameData"), "Classes"), "resources"));
    for (const auto& d : dirs) {
        if (read_host_file(path_join(d, file_name), out)) return true;
    }
    return false;
}

void try_register_manifest_json(const std::string& json_str,
                                const std::string& mod_root,
                                std::vector<DiscoveredMod>& out_mods,
                                std::set<std::string>& seen_ids,
                                const std::string& default_id = "") {
    JsonVal jv;
    if (JsonParser(json_str).parse(jv) && jv.is_obj()) {
        std::string id = jv.str_or("id");
        if (id.empty()) id = default_id;
        if (!id.empty() && jv.bool_or("enabled", true) && seen_ids.insert(id).second) {
            out_mods.push_back({id, mod_root, std::move(jv)});
        }
    }
}

void discover_script_data_manifests(const std::string& scripts_root,
                                    std::vector<DiscoveredMod>& out_mods,
                                    std::set<std::string>& seen_ids) {
    std::vector<HostDirEntry> dirs;
    if (!g_host_fs->list_dir || !g_host_fs->list_dir(scripts_root, dirs)) return;
    std::sort(dirs.begin(), dirs.end(),
              [](const HostDirEntry& a, const HostDirEntry& b) { return a.name < b.name; });
    for (const auto& d : dirs) {
        if (!d.is_dir || d.name.empty() || d.name[0] == '.') continue;
        std::string mod_dir = path_join(scripts_root, d.name);
        std::vector<uint8_t> data_raw;
        if (!read_host_file(path_join(mod_dir, "data.json"), data_raw)) continue;

        // If sibling script.json explicitly disables this script mod, skip its data.json too.
        std::vector<uint8_t> script_raw;
        if (read_host_file(path_join(mod_dir, "script.json"), script_raw)) {
            JsonVal sj;
            std::string ss(reinterpret_cast<const char*>(script_raw.data()), script_raw.size());
            if (JsonParser(ss).parse(sj) && sj.is_obj() && !sj.bool_or("enabled", true)) {
                continue;
            }
        }
        std::string ds(reinterpret_cast<const char*>(data_raw.data()), data_raw.size());
        try_register_manifest_json(ds, mod_dir, out_mods, seen_ids, d.name);
    }
}

void discover_mods_in_overlay(const std::string& ov_dir,
                              std::vector<DiscoveredMod>& out_mods,
                              std::set<std::string>& seen_ids) {
    // Check 1 (preferred, unified PC + Switch): GameData/Classes/*.json (plus legacy *.delta fallback).
    // Checking this first ensures both platforms read the exact same file and avoids double-parsing a
    // stale root manifest.json alongside romfs/GameData/Classes/<id>.json.
    std::string classes_sub = path_join(path_join(ov_dir, "GameData"), "Classes");
    std::vector<HostDirEntry> entries;
    bool classes_has_manifests = false;
    if (g_host_fs->list_dir && g_host_fs->list_dir(classes_sub, entries)) {
        std::sort(entries.begin(), entries.end(),
                  [](const HostDirEntry& a, const HostDirEntry& b) { return a.name < b.name; });
        std::set<std::string> json_stems;
        for (const auto& entry : entries) {
            if (!entry.is_dir && path_has_ext(entry.name, ".json")) {
                classes_has_manifests = true;
                json_stems.insert(entry.name.substr(0, entry.name.size() - 5));
                std::vector<uint8_t> raw;
                if (read_host_file(path_join(classes_sub, entry.name), raw)) {
                    std::string s(reinterpret_cast<const char*>(raw.data()), raw.size());
                    try_register_manifest_json(s, classes_sub, out_mods, seen_ids);
                }
            }
        }
        // Legacy *.delta fallback (only when no matching <stem>.json exists)
        for (const auto& entry : entries) {
            if (!entry.is_dir && path_has_ext(entry.name, ".delta")) {
                classes_has_manifests = true;
                std::string stem = entry.name.substr(0, entry.name.size() - 6);
                if (json_stems.count(stem) != 0) continue;
                std::vector<uint8_t> delta_raw;
                std::string json_str;
                if (read_host_file(path_join(classes_sub, entry.name), delta_raw) &&
                    unpack_delta_json(delta_raw, json_str)) {
                    try_register_manifest_json(json_str, classes_sub, out_mods, seen_ids);
                }
            }
        }
    }

    // Check 1b: unified script-mod co-located data manifests:
    //   <ov_dir>/fefw/scripts/<id>/data.json       (Switch Contents / PC <mod>/romfs)
    //   <ov_dir>/romfs/fefw/scripts/<id>/data.json (source-tree / offline tools)
    discover_script_data_manifests(path_join(path_join(ov_dir, "fefw"), "scripts"), out_mods, seen_ids);
    discover_script_data_manifests(path_join(path_join(path_join(ov_dir, "romfs"), "fefw"), "scripts"), out_mods, seen_ids);

    // Check 2: Mods/<mod_id>/manifest.json inside ov_dir
    std::vector<std::string> candidate_manifests;
    std::string mods_sub = path_join(ov_dir, "Mods");
    entries.clear();
    if (g_host_fs->list_dir && g_host_fs->list_dir(mods_sub, entries)) {
        std::sort(entries.begin(), entries.end(),
                  [](const HostDirEntry& a, const HostDirEntry& b) { return a.name < b.name; });
        for (const auto& entry : entries) {
            if (entry.is_dir) {
                candidate_manifests.push_back(path_join(path_join(mods_sub, entry.name), "manifest.json"));
            }
        }
    }

    // Check 3: manifest.json in ov_dir or its parent/grandparent (source-tree / legacy package layout).
    // Skipped when GameData/Classes already supplied manifests so PC never parses the same mod twice.
    if (!classes_has_manifests) {
        std::string dir = ov_dir;
        for (int depth = 0; depth < 4 && !dir.empty(); ++depth) {
            candidate_manifests.push_back(path_join(dir, "manifest.json"));
            std::string parent = path_parent(dir);
            if (parent == dir) break;
            dir = parent;
        }
    }

    for (const auto& mp : candidate_manifests) {
        std::vector<uint8_t> raw;
        if (read_host_file(mp, raw)) {
            std::string s(reinterpret_cast<const char*>(raw.data()), raw.size());
            try_register_manifest_json(s, path_parent(mp), out_mods, seen_ids);
        }
    }
}

}  // namespace

GameTable* resolve_patch_sheet(std::vector<GameTable>& sheets, int index, const std::string& name) {
    if (!name.empty()) {
        for (auto& s : sheets)
            if (s.name == name) return &s;
        return nullptr;
    }
    if (index < 0) return nullptr;
    for (auto& s : sheets) {
        if (s.name.empty() && s.rows.empty() && s.groups.empty()) continue;
        if (index-- == 0) return &s;
    }
    return nullptr;
}

#ifndef FEFW_FOUNDATION_NO_STD_FILESYSTEM
HostFs make_std_host_fs() {
    auto to_path = [](const std::string& s) {
        return std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(s.data()), s.size()));
    };
    HostFs fs;
    fs.read_file = [to_path](const std::string& p, std::vector<uint8_t>& out) {
        std::error_code ec;
        if (!std::filesystem::is_regular_file(to_path(p), ec)) return false;
        std::ifstream f(to_path(p), std::ios::binary | std::ios::ate);
        if (!f) return false;
        auto sz = f.tellg();
        if (sz < 0) return false;
        out.resize(static_cast<size_t>(sz));
        f.seekg(0);
        f.read(reinterpret_cast<char*>(out.data()), sz);
        return f.good();
    };
    fs.list_dir = [to_path](const std::string& dir, std::vector<HostDirEntry>& out) {
        std::error_code ec;
        if (!std::filesystem::is_directory(to_path(dir), ec)) return false;
        for (const auto& entry : std::filesystem::directory_iterator(to_path(dir), ec)) {
            auto u8 = entry.path().filename().u8string();
            out.push_back({std::string(reinterpret_cast<const char*>(u8.data()), u8.size()), entry.is_directory(ec)});
        }
        return true;
    };
    return fs;
}

bool apply_vfs_overlays(const std::vector<std::string>& overlay_dirs,
                        const ReadVirtualFileFn& read_base_file,
                        VfsOverlayResult& out_result,
                        std::string* err) {
    HostFs fs = make_std_host_fs();
    return apply_vfs_overlays(overlay_dirs, read_base_file, fs, out_result, err);
}
#endif

struct BntxAliasSpec {
    std::string source;
    std::map<std::string, std::string> renames;
};

struct ZstdDeltaSpec {
    std::string base;
    std::string delta;
    bool recompress_zst = false;
};

struct VoiceIndexEntry {
    std::string name;
    std::string path;
    uint16_t channels = 1;
};

struct VoiceIndexPatchBlock {
    std::string after;
    std::vector<VoiceIndexEntry> entries;
};

static bool patch_voice_index_bytes(const std::vector<uint8_t>& base,
                                    const std::vector<VoiceIndexPatchBlock>& blocks,
                                    std::vector<uint8_t>& out,
                                    std::string* err) {
    if (base.size() < 5 || base[0] != 0x01 || base[base.size() - 4] != 0 || base[base.size() - 3] != 0 ||
        base[base.size() - 2] != 0 || base[base.size() - 1] != 0) {
        if (err) *err = "unexpected voice index layout";
        return false;
    }
    const size_t body_end = base.size() - 4;
    std::vector<VoiceIndexEntry> recs;
    recs.reserve(base.size() / 64);
    std::set<std::string> have;

    size_t p = 1;
    while (p < body_end) {
        size_t e = p;
        while (e < body_end && base[e] != 0) ++e;
        if (e >= body_end) {
            if (err) *err = "truncated voice index record name";
            return false;
        }
        size_t f = e + 1;
        while (f < body_end && base[f] != 0) ++f;
        if (f + 2 >= body_end) {
            if (err) *err = "truncated voice index record path/channels";
            return false;
        }
        VoiceIndexEntry rec;
        rec.name.resize(e - p);
        for (size_t i = 0; i < e - p; ++i) rec.name[i] = static_cast<char>(base[p + i] ^ 0xFFu);
        rec.path.resize(f - (e + 1));
        for (size_t i = 0; i < f - (e + 1); ++i) rec.path[i] = static_cast<char>(base[e + 1 + i] ^ 0xFFu);
        rec.channels = static_cast<uint16_t>(base[f + 1]) | (static_cast<uint16_t>(base[f + 2]) << 8);
        have.insert(rec.name);
        recs.push_back(std::move(rec));
        p = f + 3;
    }

    for (const auto& blk : blocks) {
        std::vector<VoiceIndexEntry> added;
        added.reserve(blk.entries.size());
        for (const auto& entry : blk.entries) {
            if (entry.name.empty() || entry.path.empty()) continue;
            if (have.insert(entry.name).second) {
                added.push_back(entry);
            }
        }
        if (added.empty()) continue;
        size_t pos = recs.size();
        if (!blk.after.empty()) {
            for (size_t i = recs.size(); i > 0; --i) {
                if (recs[i - 1].name.find(blk.after) != std::string::npos) {
                    pos = i;
                    break;
                }
            }
        }
        recs.insert(recs.begin() + static_cast<std::ptrdiff_t>(pos), added.begin(), added.end());
    }

    size_t total = 1 + 4;
    for (const auto& rec : recs) total += rec.name.size() + 1 + rec.path.size() + 1 + 2;
    out.clear();
    out.reserve(total);
    out.push_back(0x01);
    for (const auto& rec : recs) {
        for (unsigned char c : rec.name) out.push_back(static_cast<uint8_t>(c ^ 0xFFu));
        out.push_back(0x00);
        for (unsigned char c : rec.path) out.push_back(static_cast<uint8_t>(c ^ 0xFFu));
        out.push_back(0x00);
        out.push_back(static_cast<uint8_t>(rec.channels & 0xFFu));
        out.push_back(static_cast<uint8_t>((rec.channels >> 8) & 0xFFu));
    }
    out.push_back(0x00);
    out.push_back(0x00);
    out.push_back(0x00);
    out.push_back(0x00);
    return true;
}

std::string normalize_vpath(std::string p) {
    for (char& c : p) {
        if (c == '\\') c = '/';
    }
    if (!p.empty() && p[0] != '/') p.insert(p.begin(), '/');
    return p;
}

// JSON -> .bprop value. Integers are stored as raw u32, {"f32": x} as a float, arrays as counted lists. Fields named
// in `order` come first, in that order (JSON objects do not keep theirs).
static BpropValue json_to_bprop(const JsonVal& j, const std::vector<std::string>& order) {
    BpropValue v;
    if (j.is_str()) {
        v.type = BpropValue::Type::kString;
        v.str = j.str_val;
    } else if (j.is_arr()) {
        v.type = BpropValue::Type::kList;
        for (const auto& e : j.arr_val) v.items.push_back(json_to_bprop(e, order));
    } else if (j.is_obj()) {
        if (const auto* f = j.get("f32"); f && f->is_num() && j.obj_val.size() == 1) {
            const float x = static_cast<float>(f->num_val);
            std::memcpy(&v.u32, &x, sizeof(x));
            return v;
        }
        v.type = BpropValue::Type::kObject;
        for (const auto& k : order) {
            if (const auto* f = j.get(k)) v.fields.emplace_back(k, json_to_bprop(*f, order));
        }
        for (const auto& [k, f] : j.obj_val) {
            if (std::find(order.begin(), order.end(), k) == order.end()) v.fields.emplace_back(k, json_to_bprop(f, order));
        }
    } else {
        v.u32 = j.is_bool() ? (j.b_val ? 1u : 0u) : static_cast<uint32_t>(j.int_val);
    }
    return v;
}

struct ModTablePatch {
    std::string mod_id;
    JsonVal ops;
};

struct VfsOverlayPlan::Impl {
    std::vector<DiscoveredMod> mods;
    bool touches_job = false;
    bool touches_skill = false;
    bool touches_asset = false;
    std::map<std::string, std::vector<ModTablePatch>> custom_table_patches;
    std::map<std::string, std::map<std::string, std::string>> lang_to_job_msgs;
    std::map<std::string, std::map<std::string, std::string>> lang_to_skill_msgs;
    std::vector<BntxTexturePatch> job_icon_patches;
    std::vector<BntxTexturePatch> skill_icon_patches;
    // Generic message patches: file stem (e.g. "Person", "LG_Common") -> lang -> label -> text, plus ATR specs.
    std::map<std::string, std::map<std::string, std::map<std::string, std::string>>> msbt_text;
    std::map<std::string, std::map<std::string, MsbtAtrSpec>> msbt_atr;
    // Generic texture additions/replacements in SARC/BNTX archives: vpath -> patches
    std::map<std::string, std::vector<BntxTexturePatch>> bntx_patches;
    // Generic SARC archive member replacements/insertions: vpath -> { member_path -> spec }
    std::map<std::string, std::map<std::string, SarcFilePatch>> sarc_patches;
    // Standalone BNTX (.bntx / .bntx.zst) pixel replacements: vpath -> patches
    std::map<std::string, std::vector<BntxTexturePatch>> bntx_replace;
    // Generic pass-through file aliases: target_vpath -> source_vpath
    std::map<std::string, std::string> file_aliases;
    // Standalone BNTX (.bntx / .bntx.zst) aliases with optional texture renaming: target_vpath -> spec
    std::map<std::string, BntxAliasSpec> bntx_aliases;
    // Incremental voice/stream index patches (XOR-0xFF null-terminated record lists): vpath -> patch blocks
    std::map<std::string, std::vector<VoiceIndexPatchBlock>> voice_index_patches;
    // Zstd prefix-compressed deltas against a shared base file: target_vpath -> spec
    std::map<std::string, ZstdDeltaSpec> zstd_deltas;
    // Structural asset patches (asset_patcher.h): vpath -> additions of every mod, in mod order
    std::map<std::string, std::vector<std::string>> bfcpx_patches;
    std::map<std::string, std::vector<BpropListAppend>> bprop_patches;
    std::map<std::string, std::vector<MaplObject>> mapl_patches;
    std::map<std::string, std::vector<VoiceBankClone>> voice_bank_patches;
    std::map<std::string, std::vector<EffectDataPatch>> effect_data_patches;
    // Paths targeted by structural patchers (everything outside Stage-0 aliases/deltas).
    std::set<std::string> structural_paths;
};

bool VfsOverlayPlan::targets(const std::string& vpath) const { return target_paths.count(vpath) != 0; }
bool VfsOverlayPlan::is_bulk_target(const std::string& vpath) const {
    if (!impl) return false;
    return target_paths.count(vpath) != 0 && impl->structural_paths.count(vpath) == 0;
}

void publish_runtime_notice(const VfsOverlayPlan& plan) {
    if (plan.runtime_too_old_count <= 0) {
        set_runtime_notice(nullptr);
        return;
    }
    char buf[64];
    std::snprintf(buf, sizeof(buf), plan.runtime_too_old_count == 1 ? "%d mod needs a newer version"
                                                                    : "%d mods need a newer version",
                  plan.runtime_too_old_count);
    set_runtime_notice(buf);
}
VfsOverlayPlan::~VfsOverlayPlan() { delete impl; }

bool plan_vfs_overlays(const std::vector<std::string>& overlay_dirs,
                       const HostFs& host_fs,
                       VfsOverlayPlan& plan,
                       std::string* err) {
    (void)err;
    plan.applied_mods.clear();
    plan.target_paths.clear();
    plan.source_paths.clear();
    plan.runtime_warnings.clear();
    plan.runtime_too_old_count = 0;
    delete plan.impl;
    plan.impl = new VfsOverlayPlan::Impl();
    auto& I = *plan.impl;

    struct HostFsScope {
        explicit HostFsScope(const HostFs* fs) { g_host_fs = fs; }
        ~HostFsScope() { g_host_fs = nullptr; }
    } host_fs_scope(&host_fs);

    std::set<std::string> seen_ids;
    for (const auto& ov : overlay_dirs) {
        discover_mods_in_overlay(ov, I.mods, seen_ids);
    }
    for (const auto& m : I.mods) {
        const std::string need = m.manifest.str_or("requires_runtime");
        if (need.empty()) continue;
        switch (check_runtime_requirement(need)) {
            case RuntimeRequirement::Ok:
                break;
            case RuntimeRequirement::TooOld:
                ++plan.runtime_too_old_count;
                plan.runtime_warnings.push_back("mod " + m.id + " requires RuntimePatcher " + need + ", this is " +
                                                runtime_version() + ": update RuntimePatcher");
                break;
            case RuntimeRequirement::Invalid:
                plan.runtime_warnings.push_back("mod " + m.id + ": unreadable requires_runtime \"" + need +
                                                "\" (expected e.g. \">=0.4.0\")");
                break;
        }
    }
    const auto& mods = I.mods;
    auto& touches_job = I.touches_job;
    auto& touches_skill = I.touches_skill;
    auto& touches_asset = I.touches_asset;
    auto& custom_table_patches = I.custom_table_patches;
    auto& lang_to_job_msgs = I.lang_to_job_msgs;
    auto& lang_to_skill_msgs = I.lang_to_skill_msgs;
    auto& job_icon_patches = I.job_icon_patches;
    auto& skill_icon_patches = I.skill_icon_patches;
    auto& msbt_text = I.msbt_text;
    auto& msbt_atr = I.msbt_atr;

    for (const auto& m : mods) {
        plan.applied_mods.push_back(m.id);
        if (const auto* c = m.manifest.get("classes"); c && c->is_arr() && !c->arr_val.empty()) {
            touches_job = true;
            touches_asset = true;

        }
        // Class icons: "job_icons": [{"key": "JID_X女", "clone_from": "JID_Y女", "texture": "x.swizzled" | [candidates]}]
        // The first texture file that exists in the mod's resources is used; none -> the donor icon is cloned as is.
        if (const auto* ji = m.manifest.get("job_icons"); ji && ji->is_arr()) {
            touches_job = true;
            for (const auto& e : ji->arr_val) {
                std::string key = e.str_or("key"), donor = e.str_or("clone_from");
                if (key.empty() || donor.empty()) continue;
                std::vector<uint8_t> tex;
                if (const auto* t = e.get("texture")) {
                    if (t->is_arr()) {
                        for (const auto& cand : t->arr_val) {
                            if (!tex.empty()) break;
                            read_mod_res(m, cand.str_val, tex);
                        }
                    } else if (!t->str_val.empty()) {
                        read_mod_res(m, t->str_val, tex);
                    }
                }
                job_icon_patches.push_back({key, donor, tex});
            }
        }
        if (const auto* sk = m.manifest.get("custom_skills"); sk && sk->is_arr() && !sk->arr_val.empty()) {
            touches_skill = true;
            for (const auto& s_entry : sk->arr_val) {
                std::string sk_key = s_entry.str_or("key");
                std::string proto_icon = s_entry.str_or("proto_icon");
                if (proto_icon.empty() && !sk_key.empty()) {
                    std::vector<uint8_t> sw_bc7;
                    std::string tex_fn = s_entry.str_or("icon_texture");
                    if (!tex_fn.empty()) {
                        std::string base = tex_fn;
                        if (base.size() > 4 && base.rfind(".png") == base.size() - 4) {
                            base = base.substr(0, base.size() - 4);
                        }
                        read_mod_res(m, base + ".bc7.swizzled", sw_bc7);
                        if (sw_bc7.empty()) {
                            read_mod_res(m, base + ".swizzled", sw_bc7);
                        }
                    }
                    // Donor icon (layout / format template): "icon_clone_from", default a stock skill icon.
                    std::string clone_target = s_entry.str_or("icon_clone_from", "IconSkill_SID_はやぶさ");
                    skill_icon_patches.push_back({"IconSkill_" + sk_key, clone_target, sw_bc7});
                }
            }
        }

        // Generic arbitrary `.bin` table patches ("table_patches": { "/GameData/Item.bin": [ ... ] })
        if (const auto* tp = m.manifest.get("table_patches"); tp && tp->is_obj()) {
            for (const auto& [vpath_raw, ops] : tp->obj_val) {
                if (ops.is_arr() && !vpath_raw.empty()) {
                    custom_table_patches[normalize_vpath(vpath_raw)].push_back({m.id, ops});
                }
            }
        }

        // Generic message patches:
        // "msbt_patches": { "<file stem>": { "labels": { "<label>": {
        //      "text": { "USen": "...", "JPja": "...", ... },            (missing languages fall back to USen)
        //      "atr": { "template": "<existing label>", "strings": { "12": "speaker", ... } } } } } }
        if (const auto* mp = m.manifest.get("msbt_patches"); mp && mp->is_obj()) {
            static const char* kLangs[] = {"CNzh", "EUde", "EUen", "EUes", "EUfr", "EUit", "JPja",
                                           "KRko", "TWzh", "USen", "USes", "USfr"};
            for (const auto& [stem, spec] : mp->obj_val) {
                const auto* labels = spec.get("labels");
                if (!labels || !labels->is_obj()) continue;
                for (const auto& [label, lv] : labels->obj_val) {
                    if (const auto* tx = lv.get("text"); tx && tx->is_obj()) {
                        for (const char* lang : kLangs) {
                            std::string t = tx->str_or(lang);
                            if (t.empty()) t = tx->str_or("USen");
                            if (t.empty() && !tx->obj_val.empty() && tx->obj_val.begin()->second.is_str()) {
                                t = tx->obj_val.begin()->second.str_val;
                            }
                            msbt_text[stem][lang][label] = t;
                        }
                    }
                    if (const auto* at = lv.get("atr"); at && at->is_obj()) {
                        MsbtAtrSpec s;
                        s.template_label = at->str_or("template");
                        if (const auto* ss = at->get("strings"); ss && ss->is_obj()) {
                            for (const auto& [k, v] : ss->obj_val) {
                                if (v.is_str()) s.string_overrides[std::atoi(k.c_str())] = v.str_val;
                            }
                        }
                        msbt_atr[stem][label] = std::move(s);
                    }
                }
            }
        }

        auto parse_bntx_patch_entry = [&](const JsonVal& e, BntxTexturePatch& tp, bool allow_replace_only) -> bool {
            if (!e.is_obj()) return false;
            tp.new_name = e.str_or("name");
            tp.clone_from_name = e.str_or("clone_from");
            tp.replace = e.bool_or("replace", allow_replace_only || (!tp.new_name.empty() && tp.new_name == tp.clone_from_name));
            std::string lin = e.str_or("linear");
            if (lin == "rgba8" || lin == "rgba") tp.linear_format = BntxLinearFormat::kRgba8;
            else if (lin == "bc7") tp.linear_format = BntxLinearFormat::kBc7;
            tp.width = static_cast<int>(e.int_or("width", 0));
            tp.height = static_cast<int>(e.int_or("height", 0));
            tp.block_height_log2 = static_cast<int>(e.int_or("block_height_log2", -1));
            std::string data = e.str_or("data");
            if (!data.empty()) read_mod_res(m, data, tp.custom_swizzled_data);
            if (allow_replace_only) {
                return !tp.custom_swizzled_data.empty();
            }
            return !tp.new_name.empty() && (!tp.clone_from_name.empty() || tp.replace);
        };

        // Generic texture additions & in-place replacements in SARC+BNTX archives:
        // "bntx_patches": { "/Layout/Textures/Face.arc.zst": [
        //      { "name": "FID_X", "clone_from": "FID_Y", "data": "<file in resources/>",
        //        "replace"?: true, "linear"?: "rgba8"|"bc7", "width"?: W, "height"?: H, "block_height_log2"?: N } ] }
        if (const auto* bp = m.manifest.get("bntx_patches"); bp && bp->is_obj()) {
            for (const auto& [vpath_raw, list] : bp->obj_val) {
                if (!list.is_arr() || vpath_raw.empty()) continue;
                std::string vpath = normalize_vpath(vpath_raw);
                for (const auto& e : list.arr_val) {
                    BntxTexturePatch tp;
                    if (parse_bntx_patch_entry(e, tp, false)) {
                        I.bntx_patches[vpath].push_back(std::move(tp));
                    }
                }
            }
        }

        // Generic SARC archive member replacements/insertions:
        // "sarc_patches": { "/Layout/Common.arc.zst": {
        //      "blyt/Foo.bflyt": "<file in resources/>" | { "file": "<file>", "base_size"?: N, "base_crc32"?: "0x..."|N,
        //                         "variants"?: [ { "file", "base_size"?, "base_crc32"? } ] } } }
        // "variants" holds replacements for other versions of the base member; the one whose guard matches is used.
        if (const auto* sp = m.manifest.get("sarc_patches"); sp && sp->is_obj()) {
            for (const auto& [vpath_raw, members] : sp->obj_val) {
                if (!members.is_obj() || vpath_raw.empty()) continue;
                std::string vpath = normalize_vpath(vpath_raw);
                for (const auto& [member_name, res_val] : members.obj_val) {
                    if (member_name.empty()) continue;
                    std::string res_file;
                    SarcFilePatch patch;
                    patch.mod_id = m.id;
                    // Optional guard: which version of the base member a replacement was made for.
                    auto read_guard = [&](const auto& spec, SarcFilePatch& out) {
                        if (const auto* bs = spec.get("base_size"); bs && bs->is_num() && bs->int_val >= 0) {
                            out.has_base_size = true;
                            out.base_size = static_cast<size_t>(bs->int_val);
                        }
                        if (const auto* bc = spec.get("base_crc32")) {
                            if (bc->is_num() && bc->int_val >= 0 && bc->int_val <= 0xFFFFFFFFll) {
                                out.has_base_crc32 = true;
                                out.base_crc32 = static_cast<uint32_t>(bc->int_val);
                            } else if (bc->is_str()) {
                                const std::string& s = bc->str_val;
                                bool ok_hex = false;
                                // Freestanding hex parser: avoid strtoull/isxdigit/errno (not exported on Switch).
                                if (s.size() >= 3 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
                                    uint64_t v = 0;
                                    ok_hex = true;
                                    for (size_t k = 2; k < s.size(); ++k) {
                                        unsigned char ch = static_cast<unsigned char>(s[k]);
                                        uint64_t digit = 0;
                                        if (ch >= '0' && ch <= '9') {
                                            digit = static_cast<uint64_t>(ch - '0');
                                        } else if (ch >= 'a' && ch <= 'f') {
                                            digit = static_cast<uint64_t>(ch - 'a' + 10);
                                        } else if (ch >= 'A' && ch <= 'F') {
                                            digit = static_cast<uint64_t>(ch - 'A' + 10);
                                        } else {
                                            ok_hex = false;
                                            break;
                                        }
                                        v = (v << 4) | digit;
                                        if (v > 0xFFFFFFFFull) {
                                            ok_hex = false;
                                            break;
                                        }
                                    }
                                    if (ok_hex) {
                                        out.has_base_crc32 = true;
                                        out.base_crc32 = static_cast<uint32_t>(v);
                                    }
                                }
                                if (!ok_hex) {
                                    plan.runtime_warnings.push_back(
                                        "[WARN] sarc_patches: mod '" + m.id + "' has malformed base_crc32 \"" + s +
                                        "\" for " + vpath + "::" + member_name + " (expected \"0x...\" uint32)");
                                }
                            } else {
                                plan.runtime_warnings.push_back(
                                    "[WARN] sarc_patches: mod '" + m.id + "' has invalid base_crc32 for " + vpath +
                                    "::" + member_name);
                            }
                        }
                    };
                    if (res_val.is_str()) {
                        res_file = res_val.str_val;
                    } else if (res_val.is_obj()) {
                        res_file = res_val.str_or("file");
                        read_guard(res_val, patch);
                    } else {
                        continue;
                    }
                    if (res_file.empty()) continue;
                    std::vector<uint8_t> bytes;
                    if (read_mod_res(m, res_file, bytes) && !bytes.empty()) {
                        patch.bytes = std::move(bytes);
                        if (const auto* vars = res_val.is_obj() ? res_val.get("variants") : nullptr; vars && vars->is_arr()) {
                            for (const auto& vv : vars->arr_val) {
                                SarcFilePatch alt;
                                alt.mod_id = m.id;
                                if (vv.is_obj()) read_guard(vv, alt);
                                if (!alt.has_guard() || !read_mod_res(m, vv.str_or("file"), alt.bytes) || alt.bytes.empty()) {
                                    plan.runtime_warnings.push_back(
                                        "[WARN] sarc_patches: mod '" + m.id + "' has a variant without a usable file or guard for " +
                                        vpath + "::" + member_name);
                                    continue;
                                }
                                patch.variants.push_back(std::move(alt));
                            }
                        }
                        auto& slot_map = I.sarc_patches[vpath];
                        auto prev_it = slot_map.find(member_name);
                        if (prev_it != slot_map.end() && prev_it->second.mod_id != m.id) {
                            plan.runtime_warnings.push_back(
                                "[WARN] sarc_patches: " + vpath + "::" + member_name + " overwritten by '" + m.id +
                                "' (previous: '" + prev_it->second.mod_id + "')");
                        }
                        slot_map[member_name] = std::move(patch);
                    }
                }
            }
        }

        // Standalone BNTX (.bntx / .bntx.zst) pixel replacements:
        // "bntx_replace": { "/Path/Tex.bntx.zst": [
        //      { "name": "*" | "TexName", "data": "<file in resources/>", "linear"?: "rgba8"|"bc7", "width"?: W, "height"?: H } ] }
        if (const auto* br = m.manifest.get("bntx_replace"); br && br->is_obj()) {
            for (const auto& [vpath_raw, list] : br->obj_val) {
                if (vpath_raw.empty()) continue;
                std::string vpath = normalize_vpath(vpath_raw);
                if (list.is_arr()) {
                    for (const auto& e : list.arr_val) {
                        BntxTexturePatch tp;
                        if (parse_bntx_patch_entry(e, tp, true)) {
                            I.bntx_replace[vpath].push_back(std::move(tp));
                        }
                    }
                } else if (list.is_obj()) {
                    BntxTexturePatch tp;
                    if (parse_bntx_patch_entry(list, tp, true)) {
                        I.bntx_replace[vpath].push_back(std::move(tp));
                    }
                }
            }
        }

        // Generic pass-through file aliases:
        // "file_aliases": { "/Path/To/Alias.bin": "/Path/To/Source.bin" }
        if (const auto* fa = m.manifest.get("file_aliases"); fa && fa->is_obj()) {
            for (const auto& [target_raw, src_val] : fa->obj_val) {
                if (!src_val.is_str() || target_raw.empty() || src_val.str_val.empty()) continue;
                std::string target = normalize_vpath(target_raw);
                std::string src = normalize_vpath(src_val.str_val);
                if (target != src) I.file_aliases[target] = std::move(src);
            }
        }

        // Standalone BNTX (.bntx / .bntx.zst) aliases with optional texture renaming:
        // "bntx_aliases": {
        //   "/Path/Alias.bntx.zst": { "source": "/Path/Base.bntx.zst", "rename_texture": "Alias" },
        //   "/Path/Multi.bntx.zst": { "source": "/Path/Base.bntx.zst", "renames": { "old": "new" } }
        // }
        if (const auto* ba = m.manifest.get("bntx_aliases"); ba && ba->is_obj()) {
            for (const auto& [target_raw, spec_val] : ba->obj_val) {
                if (target_raw.empty()) continue;
                BntxAliasSpec spec;
                if (spec_val.is_str()) {
                    spec.source = normalize_vpath(spec_val.str_val);
                } else if (spec_val.is_obj()) {
                    spec.source = normalize_vpath(spec_val.str_or("source"));
                    std::string single = spec_val.str_or("rename_texture");
                    if (!single.empty()) spec.renames["*"] = single;
                    if (const auto* rn = spec_val.get("renames"); rn && rn->is_obj()) {
                        for (const auto& [old_k, new_v] : rn->obj_val) {
                            if (new_v.is_str() && !new_v.str_val.empty()) {
                                spec.renames[old_k] = new_v.str_val;
                            }
                        }
                    }
                }
                if (!spec.source.empty()) {
                    I.bntx_aliases[normalize_vpath(target_raw)] = std::move(spec);
                }
            }
        }

        // Incremental voice/stream index patches:
        // "voice_index_patches": {
        //   "/Sound/V_JP.bin": {
        //     "after": "_Donor_",
        //     "entries": [ ["clip_name", "stream/path.opus", 1], { "name": "...", "path": "...", "channels": 2 } ]
        //   }
        // }
        if (const auto* vp = m.manifest.get("voice_index_patches"); vp && vp->is_obj()) {
            auto parse_entries = [](const JsonVal& arr, std::vector<VoiceIndexEntry>& out_entries) {
                if (!arr.is_arr()) return;
                for (const auto& item : arr.arr_val) {
                    VoiceIndexEntry e;
                    if (item.is_arr() && item.arr_val.size() >= 2 && item.arr_val[0].is_str() &&
                        item.arr_val[1].is_str()) {
                        e.name = item.arr_val[0].str_val;
                        e.path = item.arr_val[1].str_val;
                        if (item.arr_val.size() >= 3 && item.arr_val[2].is_num()) {
                            e.channels = static_cast<uint16_t>(item.arr_val[2].num_val);
                        }
                    } else if (item.is_obj()) {
                        e.name = item.str_or("name");
                        e.path = item.str_or("path");
                        if (const auto* ch = item.get("channels"); ch && ch->is_num()) {
                            e.channels = static_cast<uint16_t>(ch->num_val);
                        }
                    }
                    if (!e.name.empty() && !e.path.empty()) {
                        out_entries.push_back(std::move(e));
                    }
                }
            };
            for (const auto& [target_raw, spec_val] : vp->obj_val) {
                if (target_raw.empty()) continue;
                std::string target = normalize_vpath(target_raw);
                if (spec_val.is_obj()) {
                    VoiceIndexPatchBlock blk;
                    blk.after = spec_val.str_or("after");
                    if (const auto* en = spec_val.get("entries")) parse_entries(*en, blk.entries);
                    if (!blk.entries.empty()) I.voice_index_patches[target].push_back(std::move(blk));
                } else if (spec_val.is_arr()) {
                    VoiceIndexPatchBlock blk;
                    parse_entries(spec_val, blk.entries);
                    if (!blk.entries.empty()) I.voice_index_patches[target].push_back(std::move(blk));
                }
            }
        }

        // Zstd prefix-compressed deltas against a shared base file:
        // "zstd_deltas": {
        //   "/Path/Target.bfres.zst": {
        //     "base": "/Path/Base.bfres.zst",
        //     "delta": "/Path/Target.bfres.zstd_delta"
        //   }
        // }
        if (const auto* zd = m.manifest.get("zstd_deltas"); zd && zd->is_obj()) {
            for (const auto& [target_raw, spec_val] : zd->obj_val) {
                if (target_raw.empty() || !spec_val.is_obj()) continue;
                std::string target = normalize_vpath(target_raw);
                ZstdDeltaSpec spec;
                spec.base = normalize_vpath(spec_val.str_or("base"));
                spec.delta = normalize_vpath(spec_val.str_or("delta"));
                bool default_recomp = target.size() >= 4 && target.compare(target.size() - 4, 4, ".zst") == 0;
                if (const auto* rc = spec_val.get("recompress_zst"); rc && rc->is_bool()) {
                    spec.recompress_zst = rc->b_val;
                } else {
                    spec.recompress_zst = default_recomp;
                }
                if (!spec.base.empty() && !spec.delta.empty() && target != spec.base && target != spec.delta) {
                    I.zstd_deltas[target] = std::move(spec);
                }
            }
        }

        // Structural asset patches: they add to the file the game would read, so several mods can share one file.
        // "bfcpx_patches": { "/Font/X.bfcpx": { "fallback_fonts": ["__Y.bffnt"] } }
        if (const auto* fp = m.manifest.get("bfcpx_patches"); fp && fp->is_obj()) {
            for (const auto& [target, spec] : fp->obj_val) {
                const auto* fonts = spec.get("fallback_fonts");
                if (target.empty() || !fonts || !fonts->is_arr()) continue;
                for (const auto& f : fonts->arr_val) {
                    if (f.is_str() && !f.str_val.empty()) I.bfcpx_patches[normalize_vpath(target)].push_back(f.str_val);
                }
            }
        }
        // "bprop_patches": { "/Path/X.bprop": { "append": { "Item": [ {...} ] }, "unique_key"?: "Name",
        //                                       "key_order"?: ["Name", ...] } }
        if (const auto* bp = m.manifest.get("bprop_patches"); bp && bp->is_obj()) {
            for (const auto& [target, spec] : bp->obj_val) {
                const auto* append = spec.get("append");
                if (target.empty() || !append || !append->is_obj()) continue;
                std::vector<std::string> order;
                if (const auto* ko = spec.get("key_order"); ko && ko->is_arr()) {
                    for (const auto& k : ko->arr_val) {
                        if (k.is_str()) order.push_back(k.str_val);
                    }
                }
                for (const auto& [list, records] : append->obj_val) {
                    if (!records.is_arr() || records.arr_val.empty()) continue;
                    BpropListAppend ap;
                    ap.list = list;
                    ap.unique_key = spec.str_or("unique_key");
                    for (const auto& r : records.arr_val) ap.records.push_back(json_to_bprop(r, order));
                    I.bprop_patches[normalize_vpath(target)].push_back(std::move(ap));
                }
            }
        }
        // "mapl_patches": { "/Map/.../X.mapl.zst": { "append_objects": [ { "name", "model", "clone_from_model",
        //                   "pos": [x,y,z], "rot"?: [deg], "scale"?: [1,1,1] } ] } }
        if (const auto* mp = m.manifest.get("mapl_patches"); mp && mp->is_obj()) {
            for (const auto& [target, spec] : mp->obj_val) {
                const auto* objs = spec.get("append_objects");
                if (target.empty() || !objs || !objs->is_arr()) continue;
                for (const auto& o : objs->arr_val) {
                    MaplObject ob;
                    ob.name = o.str_or("name");
                    ob.model = o.str_or("model");
                    ob.clone_from_model = o.str_or("clone_from_model");
                    auto vec3 = [&](const char* key, float* dst) {
                        const auto* v = o.get(key);
                        if (!v || !v->is_arr() || v->arr_val.size() != 3) return;
                        for (int i = 0; i < 3; ++i) dst[i] = static_cast<float>(v->arr_val[i].num_val);
                    };
                    vec3("pos", ob.pos);
                    vec3("rot", ob.rot);
                    vec3("scale", ob.scale);
                    if (!ob.name.empty() && !ob.model.empty() && !ob.clone_from_model.empty()) {
                        I.mapl_patches[normalize_vpath(target)].push_back(std::move(ob));
                    }
                }
            }
        }
        // "voice_bank_patches": { "/Sound/Data/Voice/X.elf.zst": [ { "clone_from": "Abc0", "name": "Xyz0" } ] }
        if (const auto* vb = m.manifest.get("voice_bank_patches"); vb && vb->is_obj()) {
            for (const auto& [target, list] : vb->obj_val) {
                if (target.empty() || !list.is_arr()) continue;
                for (const auto& c : list.arr_val) {
                    VoiceBankClone vc{c.str_or("clone_from"), c.str_or("name")};
                    if (!vc.clone_from.empty() && !vc.name.empty()) {
                        I.voice_bank_patches[normalize_vpath(target)].push_back(std::move(vc));
                    }
                }
            }
        }
        // "effect_data_patches": { "/Effect/Data/data_effect.elf.zst": { "categories": [...], "effects": [...] } }
        if (const auto* ep = m.manifest.get("effect_data_patches"); ep && ep->is_obj()) {
            for (const auto& [target, spec] : ep->obj_val) {
                if (target.empty() || !spec.is_obj()) continue;
                EffectDataPatch patch;
                if (const auto* cats = spec.get("categories"); cats && cats->is_arr()) {
                    for (const auto& c : cats->arr_val) {
                        if (c.is_str() && !c.str_val.empty()) patch.categories.push_back(c.str_val);
                    }
                }
                if (const auto* effs = spec.get("effects"); effs && effs->is_arr()) {
                    for (const auto& e : effs->arr_val) {
                        if (!e.is_obj()) continue;
                        EffectDataEntry entry;
                        entry.name = e.str_or("name");
                        entry.clone_from = e.str_or("clone_from");
                        entry.eset = e.str_or("eset");
                        entry.category = e.str_or("category");
                        entry.se = e.str_or("se");
                        entry.flags = e.str_or("flags");
                        if (const auto* sc = e.get("scale"); sc && sc->is_arr() && sc->arr_val.size() == 3) {
                            entry.has_scale = true;
                            for (int i = 0; i < 3; ++i) entry.scale[i] = static_cast<float>(sc->arr_val[i].num_val);
                        }
                        if (!entry.name.empty() && !entry.clone_from.empty()) {
                            patch.effects.push_back(std::move(entry));
                        }
                    }
                }
                if (!patch.categories.empty() || !patch.effects.empty()) {
                    I.effect_data_patches[normalize_vpath(target)].push_back(std::move(patch));
                }
            }
        }

        collect_localization_entries(m.manifest, lang_to_job_msgs, lang_to_skill_msgs);
    }


    // Every file some mod patches (built on demand by synthesize_vfs_file).
    auto& T = plan.target_paths;
    auto& S = I.structural_paths;
    auto add_structural = [&](const std::string& p) {
        T.insert(p);
        S.insert(p);
    };
    if (touches_job) add_structural("/GameData/Job.bin");
    if (touches_skill) add_structural("/GameData/Skill.bin");
    if (touches_asset) add_structural("/GameData/AssetTable.bin");
    for (const auto& kv : custom_table_patches) add_structural(kv.first);
    for (const auto& kv : lang_to_job_msgs) add_structural("/Msg/" + kv.first + "/Job.msbt.zst");
    for (const auto& kv : lang_to_skill_msgs) add_structural("/Msg/" + kv.first + "/Skill.msbt.zst");
    for (const auto& [stem, per_lang] : msbt_text) {
        for (const auto& kv : per_lang) add_structural("/Msg/" + kv.first + "/" + stem + ".msbt.zst");
    }
    if (!job_icon_patches.empty()) add_structural("/Layout/Textures/Icon_Job.arc.zst");
    if (!skill_icon_patches.empty()) add_structural("/Layout/Textures/Icon_Skill.arc.zst");
    for (const auto& kv : I.bntx_patches) add_structural(kv.first);
    for (const auto& kv : I.sarc_patches) add_structural(kv.first);
    for (const auto& kv : I.bntx_replace) add_structural(kv.first);
    for (const auto& kv : I.voice_index_patches) add_structural(kv.first);
    for (const auto& kv : I.bfcpx_patches) add_structural(kv.first);
    for (const auto& kv : I.bprop_patches) add_structural(kv.first);
    for (const auto& kv : I.mapl_patches) add_structural(kv.first);
    for (const auto& kv : I.voice_bank_patches) add_structural(kv.first);
    for (const auto& kv : I.effect_data_patches) add_structural(kv.first);
    for (const auto& kv : I.file_aliases) T.insert(kv.first);
    for (const auto& kv : I.bntx_aliases) T.insert(kv.first);
    for (const auto& kv : I.zstd_deltas) T.insert(kv.first);
    for (const auto& kv : I.file_aliases) plan.source_paths.insert(kv.second);
    for (const auto& kv : I.bntx_aliases) plan.source_paths.insert(kv.second.source);
    for (const auto& kv : I.zstd_deltas) plan.source_paths.insert(kv.second.base);
    return true;
}

bool synthesize_vfs_file(const VfsOverlayPlan& plan,
                         const std::string& vpath,
                         const ReadVirtualFileFn& read_base_file,
                         std::vector<uint8_t>& out,
                         std::string* err,
                         std::vector<std::string>* notes,
                         size_t skill_row_limit,
                         bool unsigned_reliance_pairs) {
    out.clear();
    if (!plan.impl || !plan.targets(vpath)) return false;
    const auto& I = *plan.impl;
    const auto& mods = I.mods;
    bool have = false;  // `out` holds this file's bytes so far (later stages build on earlier ones)

    // Stage 0: materialize base bytes from file_aliases (up to depth 4 with cycle check),
    // bntx_aliases, or zstd_deltas before any table/msbt/bntx/voice patch stage runs.
    auto materialize_stage0 = [&](const std::string& target, std::vector<uint8_t>& dst) -> bool {
        // 0a. file_aliases (bounded chain with cycle detection)
        if (I.file_aliases.count(target) != 0) {
            std::string cur = target;
            std::set<std::string> visited;
            visited.insert(cur);
            for (int depth = 0; depth < 4; ++depth) {
                auto fa = I.file_aliases.find(cur);
                if (fa == I.file_aliases.end()) break;
                if (!visited.insert(fa->second).second) {
                    if (err) *err = "Cycle detected in file_aliases for " + target;
                    return false;
                }
                cur = fa->second;
            }
            if (I.file_aliases.count(cur) != 0) {
                if (err) *err = "file_aliases chain depth > 4 for " + target;
                return false;
            }
            return read_base_file(cur, dst);
        }
        // 0b. standalone BNTX aliases (with optional in-memory texture renaming)
        if (auto ba = I.bntx_aliases.find(target); ba != I.bntx_aliases.end()) {
            std::vector<uint8_t> src_bytes, renamed;
            if (read_base_file(ba->second.source, src_bytes) &&
                rename_bntx_textures(src_bytes, ba->second.renames, renamed, err)) {
                dst = std::move(renamed);
                return true;
            }
            return false;
        }
        // 0c. zstd prefix-compressed deltas against a shared base file
        if (auto zd = I.zstd_deltas.find(target); zd != I.zstd_deltas.end()) {
            std::vector<uint8_t> base_bytes, delta_bytes;
            if (!read_base_file(zd->second.base, base_bytes) || !read_base_file(zd->second.delta, delta_bytes)) {
                return false;
            }
            std::vector<uint8_t> base_raw;
            bool base_ok = true;
            if (base_bytes.size() >= 4 && base_bytes[0] == 0x28 && base_bytes[1] == 0xB5 &&
                base_bytes[2] == 0x2F && base_bytes[3] == 0xFD) {
                base_ok = zstd_decompress(base_bytes.data(), base_bytes.size(), base_raw, err);
            } else {
                base_raw = std::move(base_bytes);
            }
            base_bytes.clear();
            base_bytes.shrink_to_fit();
            std::vector<uint8_t> target_raw;
            if (!base_ok || !zstd_decompress_with_prefix(delta_bytes.data(), delta_bytes.size(), base_raw.data(),
                                                          base_raw.size(), target_raw, err)) {
                return false;
            }
            base_raw.clear();
            base_raw.shrink_to_fit();
            delta_bytes.clear();
            delta_bytes.shrink_to_fit();
            if (zd->second.recompress_zst) {
                return zstd_compress(target_raw.data(), target_raw.size(), dst, 1, err);
            }
            dst = std::move(target_raw);
            return true;
        }
        return false;
    };

    const bool has_stage0 = (I.file_aliases.count(vpath) != 0 || I.bntx_aliases.count(vpath) != 0 ||
                             I.zstd_deltas.count(vpath) != 0);
    if (has_stage0) {
        if (materialize_stage0(vpath, out)) {
            have = true;
        }
    }

    auto resolve_input_bytes = [&](std::vector<uint8_t>& base) -> bool {
        if (have) {
            base = out;
            return true;
        }
        return read_base_file(vpath, base);
    };

    struct SkillRowRange {
        std::string mod_id;
        size_t start = 0;
        size_t count = 0;
    };
    const bool track_skill_rows = (notes != nullptr && vpath == "/GameData/Skill.bin");
    bool skill_base_recorded = false;
    size_t skill_base_rows = 0;
    size_t skill_total_rows = 0;
    std::vector<SkillRowRange> skill_ranges;

    // 1-3. class / skill manifests on Job.bin, Skill.bin, AssetTable.bin
    if (vpath == "/GameData/Job.bin" && I.touches_job) {
        std::vector<uint8_t> base;
        std::vector<GameTable> sheets;
        if (resolve_input_bytes(base) && GameTable::read_sheets(base, sheets, true, err) && !sheets.empty()) {
            for (const auto& m : mods) apply_class_manifest_to_job_table(sheets[0], m.manifest);
            out = GameTable::write_sheets(sheets);
            have = true;
        }
    } else if (vpath == "/GameData/Skill.bin" && I.touches_skill) {
        std::vector<uint8_t> base;
        std::vector<GameTable> sheets;
        if (resolve_input_bytes(base) && GameTable::read_sheets(base, sheets, true, err) && !sheets.empty()) {
            if (track_skill_rows) {
                skill_base_rows = sheets[0].rows.size();
                skill_base_recorded = true;
            }
            for (const auto& m : mods) {
                size_t before = sheets[0].rows.size();
                apply_skill_manifest_to_skill_table(sheets[0], m.manifest);
                size_t after = sheets[0].rows.size();
                if (track_skill_rows && after > before) {
                    skill_ranges.push_back({m.id, before, after - before});
                }
            }
            if (track_skill_rows) skill_total_rows = sheets[0].rows.size();
            out = GameTable::write_sheets(sheets);
            have = true;
        }
    } else if (vpath == "/GameData/AssetTable.bin" && I.touches_asset) {
        std::vector<uint8_t> base;
        std::vector<GameTable> sheets;
        if (resolve_input_bytes(base) && GameTable::read_sheets(base, sheets, true, err) && sheets.size() >= 5) {
            for (const auto& m : mods) apply_class_manifest_to_asset_table(sheets, m.manifest);
            out = GameTable::write_sheets(sheets);
            have = true;
        }
    }

    // Every i < j in sheet 0 gets a 16-bit index, including pairs with no support conversation.
    // C(256,2) = 32640, C(257,2) = 32896. With unsigned loads C(362,2) = 65341 still fits.
    const bool reliance = vpath == "/GameData/Reliance.bin";
    auto check_reliance = [&](const std::vector<GameTable>& sheets) {
        const size_t limit = unsigned_reliance_pairs ? 362 : 256;
        if (sheets.empty() || sheets[0].fields.empty()) {
            if (err) *err = "Cannot read Reliance.bin sheet 0";
        } else if (sheets[0].rows.size() > limit) {
            if (err) *err = "Reliance.bin rows (" + std::to_string(sheets[0].rows.size()) +
                            ") exceed the " + std::to_string(limit) + "-row limit " +
                            (unsigned_reliance_pairs ? "for 16-bit pair indices" : "without the unsigned pair patch");
        } else {
            return true;
        }
        out.clear();
        return false;
    };

    // 4. generic table patches (Item.bin, Person.bin, ...), on top of Stage 0-3 when they share a file
    if (auto it = I.custom_table_patches.find(vpath); it != I.custom_table_patches.end()) {
        std::vector<uint8_t> base;
        if (!resolve_input_bytes(base)) {
            return false;
        }
        std::vector<GameTable> sheets;
        if (GameTable::read_sheets(base, sheets, true, err)) {
            if (track_skill_rows && !skill_base_recorded && !sheets.empty()) {
                skill_base_rows = sheets[0].rows.size();
                skill_base_recorded = true;
            }
            for (const auto& entry : it->second) {
                size_t before = !sheets.empty() ? sheets[0].rows.size() : 0;
                apply_generic_table_patches(sheets, entry.ops);
                size_t after = !sheets.empty() ? sheets[0].rows.size() : 0;
                if (track_skill_rows && after > before) {
                    skill_ranges.push_back({entry.mod_id, before, after - before});
                }
            }
            if (track_skill_rows && !sheets.empty()) skill_total_rows = sheets[0].rows.size();
            if (reliance && !check_reliance(sheets)) return false;
            out = GameTable::write_sheets(sheets);
            have = true;
        } else if (reliance) {
            out.clear();
            return false;
        }
    } else if (reliance && have) {
        // A Stage-0 alias or delta can supply the entire table without any table_patches.
        std::vector<GameTable> sheets;
        if (!GameTable::read_sheets(out, sheets, true, err) || !check_reliance(sheets)) {
            out.clear();
            return false;
        }
    }

    if (track_skill_rows && skill_base_recorded) {
        size_t added = (skill_total_rows > skill_base_rows) ? (skill_total_rows - skill_base_rows) : 0;
        notes->push_back("Skill.bin rows: base=" + std::to_string(skill_base_rows) +
                         " -> total=" + std::to_string(skill_total_rows) +
                         " (+" + std::to_string(added) + ")");
        for (const auto& r : skill_ranges) {
            notes->push_back("  Skill.bin [+" + std::to_string(r.count) + "] rows [" +
                             std::to_string(r.start) + ".." + std::to_string(r.start + r.count - 1) +
                             "] <- " + r.mod_id);
        }
        if (skill_total_rows > 4096) {
            if (skill_row_limit > 0 && skill_total_rows <= skill_row_limit) {
                notes->push_back("Skill.bin rows (" + std::to_string(skill_total_rows) +
                                 ") within active widened skill-index limit (" +
                                 std::to_string(skill_row_limit) + ")");
            } else if (skill_row_limit > 0) {
                notes->push_back("[WARN] Skill.bin rows (" + std::to_string(skill_total_rows) +
                                 ") exceed active skill-index limit (" +
                                 std::to_string(skill_row_limit) + "); widened skill-index patch required");
            } else {
                notes->push_back("Skill.bin rows (" + std::to_string(skill_total_rows) +
                                 ") exceed vanilla 12-bit limit (4096); widened skill-index patch required "
                                 "(live width verified after plugins attach)");
            }
        }
    }

    // 5. messages: /Msg/<lang>/<stem>.msbt.zst (Job/Skill names first, generic msbt_patches on top)
    const std::string msg_prefix = "/Msg/";
    const std::string msg_suffix = ".msbt.zst";
    if (vpath.compare(0, msg_prefix.size(), msg_prefix) == 0 && vpath.size() > msg_suffix.size() &&
        vpath.compare(vpath.size() - msg_suffix.size(), msg_suffix.size(), msg_suffix) == 0) {
        size_t slash = vpath.find('/', msg_prefix.size());
        if (slash != std::string::npos) {
            std::string lang = vpath.substr(msg_prefix.size(), slash - msg_prefix.size());
            std::string stem = vpath.substr(slash + 1, vpath.size() - msg_suffix.size() - slash - 1);
            const std::map<std::string, std::string>* fixed = nullptr;
            if (stem == "Job") {
                if (auto j = I.lang_to_job_msgs.find(lang); j != I.lang_to_job_msgs.end()) fixed = &j->second;
            } else if (stem == "Skill") {
                if (auto k = I.lang_to_skill_msgs.find(lang); k != I.lang_to_skill_msgs.end()) fixed = &k->second;
            }
            if (fixed) {
                std::vector<uint8_t> base, patched;
                if (resolve_input_bytes(base) && patch_msbt_archive(base, *fixed, patched, err)) {
                    out = std::move(patched);
                    have = true;
                }
            }
            if (auto st = I.msbt_text.find(stem); st != I.msbt_text.end()) {
                if (auto lt = st->second.find(lang); lt != st->second.end()) {
                    const auto atr_it = I.msbt_atr.find(stem);
                    const std::map<std::string, MsbtAtrSpec>* atr =
                        atr_it != I.msbt_atr.end() ? &atr_it->second : nullptr;
                    std::vector<uint8_t> base, patched;
                    if (resolve_input_bytes(base) && patch_msbt_archive(base, lt->second, patched, err, atr)) {
                        out = std::move(patched);
                        have = true;
                    }
                }
            }
        }
    }

    // 5b. generic SARC archive member patches (sarc_patches)
    if (auto sp = I.sarc_patches.find(vpath); sp != I.sarc_patches.end()) {
        std::vector<uint8_t> base, patched;
        if (resolve_input_bytes(base) && patch_sarc_files(base, sp->second, patched, err, notes, vpath)) {
            out = std::move(patched);
            have = true;
        }
    }

    // 6. texture archives: class/skill icons + generic bntx_patches
    std::vector<BntxTexturePatch> textures;
    if (vpath == "/Layout/Textures/Icon_Job.arc.zst") textures = I.job_icon_patches;
    if (vpath == "/Layout/Textures/Icon_Skill.arc.zst") textures = I.skill_icon_patches;
    if (auto bt = I.bntx_patches.find(vpath); bt != I.bntx_patches.end()) {
        textures.insert(textures.end(), bt->second.begin(), bt->second.end());
    }
    if (!textures.empty()) {
        std::vector<uint8_t> base, patched;
        if (resolve_input_bytes(base) && patch_sarc_bntx_archive(base, textures, patched, err)) {
            out = std::move(patched);
            have = true;
        }
    }

    // 6b. standalone BNTX (.bntx / .bntx.zst) pixel replacements
    if (auto br = I.bntx_replace.find(vpath); br != I.bntx_replace.end()) {
        std::vector<uint8_t> base, patched;
        if (resolve_input_bytes(base) && patch_standalone_bntx(base, br->second, patched, err)) {
            out = std::move(patched);
            have = true;
        }
    }

    // 9. incremental voice/stream index patches
    if (auto vi = I.voice_index_patches.find(vpath); vi != I.voice_index_patches.end()) {
        std::vector<uint8_t> base, patched;
        if (resolve_input_bytes(base) && patch_voice_index_bytes(base, vi->second, patched, err)) {
            out = std::move(patched);
            have = true;
        }
    }

    // 10. structural asset patches (composite fonts, property archives, map layouts, voice banks)
    // One entry at a time: an entry that does not fit this file is reported and skipped, the other mods' still apply.
    auto apply_asset = [&](const auto& patches, auto patch) {
        auto it = patches.find(vpath);
        if (it == patches.end()) return;
        for (const auto& entry : it->second) {
            std::vector<uint8_t> base, patched;
            std::string why;
            if (!resolve_input_bytes(base)) return;
            if (patch(base, {entry}, patched, &why)) {
                out = std::move(patched);
                have = true;
            } else {
                if (err) *err = why;
                if (notes) notes->push_back("[WARN] " + vpath + ": patch skipped (" + why + ")");
            }
        }
    };
    apply_asset(I.bfcpx_patches, patch_bfcpx_fallback);
    apply_asset(I.bprop_patches, patch_bprop_lists);
    apply_asset(I.mapl_patches, patch_mapl_objects);
    apply_asset(I.voice_bank_patches, patch_voice_bank);
    apply_asset(I.effect_data_patches, patch_effect_data);
    return have;
}

bool apply_vfs_overlays(const std::vector<std::string>& overlay_dirs,
                        const ReadVirtualFileFn& read_base_file,
                        const HostFs& host_fs,
                        VfsOverlayResult& out_result,
                        std::string* err) {
    out_result.synthesized_files.clear();
    out_result.applied_mods.clear();
    VfsOverlayPlan plan;
    if (!plan_vfs_overlays(overlay_dirs, host_fs, plan, err)) return false;
    out_result.applied_mods = plan.applied_mods;
    for (const auto& vpath : plan.target_paths) {
        std::vector<uint8_t> bytes;
        if (synthesize_vfs_file(plan, vpath, read_base_file, bytes, err)) {
            out_result.synthesized_files[vpath] = std::move(bytes);
        }
    }
    return true;
}

}  // namespace fefw_foundation
