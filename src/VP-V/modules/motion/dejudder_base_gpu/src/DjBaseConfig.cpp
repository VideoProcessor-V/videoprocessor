// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include "../include/DjBaseConfig.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <sstream>
#include <utility>
#include <vector>

namespace VpV::DejudderBaseGpu {

namespace {

constexpr uint64_t kFnv1aOffset64 = 14695981039346656037ULL;
constexpr uint64_t kFnv1aPrime64 = 1099511628211ULL;

uint64_t HashFnv1a64(const std::string& text) {
    uint64_t h = kFnv1aOffset64;
    for (unsigned char c : text) {
        h ^= static_cast<uint64_t>(c);
        h *= kFnv1aPrime64;
    }
    return h;
}

std::string FormatFloat4(float value) {
    char buf[64] = {};
    std::snprintf(buf, sizeof(buf), "%.4f", static_cast<double>(value));
    // Normalize "-0.0000" to "0.0000" for deterministic cross-language hashing.
    std::string out(buf);
    if (out == "-0.0000") {
        out = "0.0000";
    }
    return out;
}

std::string EscapeJsonString(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 2);
    out.push_back('"');
    for (char ch : s) {
        if (ch == '\\' || ch == '"') {
            out.push_back('\\');
        }
        out.push_back(ch);
    }
    out.push_back('"');
    return out;
}

std::string ToLowerTrim(const std::string& raw) {
    size_t b = 0;
    while (b < raw.size() && std::isspace(static_cast<unsigned char>(raw[b]))) {
        ++b;
    }
    size_t e = raw.size();
    while (e > b && std::isspace(static_cast<unsigned char>(raw[e - 1]))) {
        --e;
    }
    std::string s = raw.substr(b, e - b);
    for (char& ch : s) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return s;
}

bool ParseBoolString(const std::string& raw, bool* out_val) {
    const std::string s = ToLowerTrim(raw);
    if (s == "1" || s == "true" || s == "yes" || s == "on") {
        *out_val = true;
        return true;
    }
    if (s == "0" || s == "false" || s == "no" || s == "off") {
        *out_val = false;
        return true;
    }
    return false;
}

bool ParseFloatString(const std::string& raw, float* out_val) {
    const std::string s = ToLowerTrim(raw);
    if (s.empty()) {
        return false;
    }
    char* end_ptr = nullptr;
    const double v = std::strtod(s.c_str(), &end_ptr);
    if (end_ptr == s.c_str() || *end_ptr != '\0' || !std::isfinite(v)) {
        return false;
    }
    *out_val = static_cast<float>(v);
    return true;
}

// Minimal strict JSON DOM strictly for parsing dj-base/settings.json.
struct JsonVal {
    enum class Kind { Null, Bool, Number, String, Array, Object };
    Kind kind = Kind::Null;
    bool bval = false;
    double nval = 0.0;
    std::string sval;
    std::vector<JsonVal> arr;
    std::map<std::string, JsonVal> obj;
};

class MiniJsonParser {
public:
    explicit MiniJsonParser(std::string text) : s_(std::move(text)) {}

    bool Parse(JsonVal* out, std::string* err) {
        SkipWs();
        if (!ParseValue(out, err)) {
            return false;
        }
        SkipWs();
        if (pos_ != s_.size()) {
            if (err) {
                *err = "Trailing characters after JSON root";
            }
            return false;
        }
        return true;
    }

private:
    std::string s_;
    size_t pos_ = 0;

    void SkipWs() {
        while (pos_ < s_.size() && std::isspace(static_cast<unsigned char>(s_[pos_]))) {
            ++pos_;
        }
    }

    bool Match(const char* lit) {
        size_t i = 0;
        while (lit[i] != '\0') {
            if (pos_ + i >= s_.size() || s_[pos_ + i] != lit[i]) {
                return false;
            }
            ++i;
        }
        pos_ += i;
        return true;
    }

    bool ParseString(std::string* out, std::string* err) {
        if (pos_ >= s_.size() || s_[pos_] != '"') {
            if (err) {
                *err = "Expected '\"' in JSON string";
            }
            return false;
        }
        ++pos_;
        std::string res;
        while (pos_ < s_.size()) {
            const char c = s_[pos_++];
            if (c == '"') {
                *out = std::move(res);
                return true;
            }
            if (c == '\\') {
                if (pos_ >= s_.size()) {
                    if (err) {
                        *err = "Unterminated escape in JSON string";
                    }
                    return false;
                }
                const char esc = s_[pos_++];
                switch (esc) {
                case '"': res.push_back('"'); break;
                case '\\': res.push_back('\\'); break;
                case '/': res.push_back('/'); break;
                case 'b': res.push_back('\b'); break;
                case 'f': res.push_back('\f'); break;
                case 'n': res.push_back('\n'); break;
                case 'r': res.push_back('\r'); break;
                case 't': res.push_back('\t'); break;
                case 'u':
                    if (pos_ + 4 > s_.size()) {
                        if (err) {
                            *err = "Incomplete \\uXXXX escape";
                        }
                        return false;
                    }
                    pos_ += 4;
                    res.push_back('?');
                    break;
                default:
                    if (err) {
                        *err = "Unknown escape sequence in JSON string";
                    }
                    return false;
                }
            } else {
                res.push_back(c);
            }
        }
        if (err) {
            *err = "Unterminated JSON string";
        }
        return false;
    }

    bool ParseNumber(JsonVal* out, std::string* err) {
        const size_t start = pos_;
        if (pos_ < s_.size() && s_[pos_] == '-') {
            ++pos_;
        }
        while (pos_ < s_.size() && (std::isdigit(static_cast<unsigned char>(s_[pos_]))
            || s_[pos_] == '.' || s_[pos_] == 'e' || s_[pos_] == 'E'
            || s_[pos_] == '+' || s_[pos_] == '-')) {
            ++pos_;
        }
        const std::string tok = s_.substr(start, pos_ - start);
        char* endp = nullptr;
        const double v = std::strtod(tok.c_str(), &endp);
        if (endp == tok.c_str() || *endp != '\0' || !std::isfinite(v)) {
            if (err) {
                *err = "Invalid JSON number: " + tok;
            }
            return false;
        }
        out->kind = JsonVal::Kind::Number;
        out->nval = v;
        return true;
    }

    bool ParseValue(JsonVal* out, std::string* err) {
        SkipWs();
        if (pos_ >= s_.size()) {
            if (err) {
                *err = "Unexpected end of JSON input";
            }
            return false;
        }
        const char c = s_[pos_];
        if (c == '{') {
            ++pos_;
            out->kind = JsonVal::Kind::Object;
            SkipWs();
            if (pos_ < s_.size() && s_[pos_] == '}') {
                ++pos_;
                return true;
            }
            while (true) {
                SkipWs();
                std::string key;
                if (!ParseString(&key, err)) {
                    return false;
                }
                SkipWs();
                if (pos_ >= s_.size() || s_[pos_] != ':') {
                    if (err) {
                        *err = "Expected ':' in JSON object";
                    }
                    return false;
                }
                ++pos_;
                JsonVal val;
                if (!ParseValue(&val, err)) {
                    return false;
                }
                out->obj[key] = std::move(val);
                SkipWs();
                if (pos_ < s_.size() && s_[pos_] == ',') {
                    ++pos_;
                    continue;
                }
                if (pos_ < s_.size() && s_[pos_] == '}') {
                    ++pos_;
                    return true;
                }
                if (err) {
                    *err = "Expected ',' or '}' in JSON object";
                }
                return false;
            }
        }
        if (c == '[') {
            ++pos_;
            out->kind = JsonVal::Kind::Array;
            SkipWs();
            if (pos_ < s_.size() && s_[pos_] == ']') {
                ++pos_;
                return true;
            }
            while (true) {
                JsonVal elem;
                if (!ParseValue(&elem, err)) {
                    return false;
                }
                out->arr.push_back(std::move(elem));
                SkipWs();
                if (pos_ < s_.size() && s_[pos_] == ',') {
                    ++pos_;
                    continue;
                }
                if (pos_ < s_.size() && s_[pos_] == ']') {
                    ++pos_;
                    return true;
                }
                if (err) {
                    *err = "Expected ',' or ']' in JSON array";
                }
                return false;
            }
        }
        if (c == '"') {
            out->kind = JsonVal::Kind::String;
            return ParseString(&out->sval, err);
        }
        if (Match("true")) {
            out->kind = JsonVal::Kind::Bool;
            out->bval = true;
            return true;
        }
        if (Match("false")) {
            out->kind = JsonVal::Kind::Bool;
            out->bval = false;
            return true;
        }
        if (Match("null")) {
            out->kind = JsonVal::Kind::Null;
            return true;
        }
        return ParseNumber(out, err);
    }
};

std::string JsonValToOverrideString(const JsonVal& v) {
    switch (v.kind) {
    case JsonVal::Kind::Bool: return v.bval ? "true" : "false";
    case JsonVal::Kind::String: return v.sval;
    case JsonVal::Kind::Number: {
        char buf[64] = {};
        std::snprintf(buf, sizeof(buf), "%.9g", v.nval);
        return std::string(buf);
    }
    default: return "";
    }
}

bool ApplyOneSwitch(DjBaseSwitches* sw, const std::string& key, const std::string& val_raw, std::string* err) {
    auto parse_b = [&](bool* dst) -> bool {
        if (!ParseBoolString(val_raw, dst)) {
            if (err) {
                *err = "Invalid bool value '" + val_raw + "' for switch '" + key + "'";
            }
            return false;
        }
        return true;
    };
    auto parse_f = [&](float* dst) -> bool {
        if (!ParseFloatString(val_raw, dst)) {
            if (err) {
                *err = "Invalid float value '" + val_raw + "' for switch '" + key + "'";
            }
            return false;
        }
        return true;
    };

    if (key == "time_tolerance_ms") return parse_f(&sw->time_tolerance_ms);
    if (key == "motion_source") {
        const std::string v = ToLowerTrim(val_raw);
        if (v == "raw") {
            sw->motion_source = MotionSourceKind::Raw;
            return true;
        }
        if (v == "repaired") {
            sw->motion_source = MotionSourceKind::Repaired;
            return true;
        }
        if (err) {
            *err = "Invalid motion_source '" + val_raw + "'; choices are 'raw' or 'repaired'";
        }
        return false;
    }
    if (key == "opt4_unsure_no_vote") return parse_b(&sw->opt4_unsure_no_vote);
    if (key == "opt4_scale") return parse_f(&sw->opt4_scale);
    if (key == "opt4_hold") return parse_b(&sw->opt4_hold);
    if (key == "opt6_v5c_check_a") return parse_b(&sw->opt6_v5c_check_a);
    if (key == "opt6b_piece_checks") return parse_b(&sw->opt6b_piece_checks);
    if (key == "opt6b_scale") return parse_f(&sw->opt6b_scale);
    if (key == "opt6f_fold_rule") return parse_b(&sw->opt6f_fold_rule);
    if (key == "opt6f_scale") return parse_f(&sw->opt6f_scale);
    if (key == "opt6n_borrow") return parse_b(&sw->opt6n_borrow);
    if (key == "opt6n_thr") return parse_f(&sw->opt6n_thr);
    if (key == "opt3_water_alone") return parse_b(&sw->opt3_water_alone);
    if (key == "opt3_scale") return parse_f(&sw->opt3_scale);
    if (key == "opt3_hold") return parse_b(&sw->opt3_hold);
    if (key == "thing_outlier_rule") return parse_b(&sw->thing_outlier_rule);
    if (key == "bg_no_vote_in_thing") return parse_b(&sw->bg_no_vote_in_thing);
    if (key == "thing_stiff_referee") return parse_b(&sw->thing_stiff_referee);
    if (key == "bend_smooth") return parse_b(&sw->bend_smooth);
    if (key == "bend_smooth_scale") return parse_f(&sw->bend_smooth_scale);
    if (key == "bg_frame_agreement") return parse_b(&sw->bg_frame_agreement);
    if (key == "bg_covered_stays_bg") return parse_b(&sw->bg_covered_stays_bg);
    if (key == "soft_share") return parse_b(&sw->soft_share);
    if (key == "opt5_rim_limits") return parse_b(&sw->opt5_rim_limits);
    if (key == "opt5_scale") return parse_f(&sw->opt5_scale);
    if (key == "outline_pull") return parse_b(&sw->outline_pull);
    if (key == "outline_smoothing") return parse_b(&sw->outline_smoothing);
    if (key == "opt2_black_bar") return parse_b(&sw->opt2_black_bar);
    if (key == "opt2_scale") return parse_f(&sw->opt2_scale);
    if (key == "opt1_check_marks") return parse_b(&sw->opt1_check_marks);
    if (key == "opt1_scale") return parse_f(&sw->opt1_scale);
    if (key == "fallback") return parse_b(&sw->fallback);
    if (key == "part_pixel_luma") return parse_b(&sw->part_pixel_luma);

    // Future Station 2..4 switches hashed into switch_hash_s1_s4 cleanly.
    if (key == "rounds" || key == "front_fixed" || key == "see_through") {
        sw->future_s1_s4_switches[key] = ToLowerTrim(val_raw);
        return true;
    }

    if (err) {
        *err = "Unknown switch '" + key + "' not in dj-base/settings.json registry";
    }
    return false;
}

} // namespace

DjBaseSwitches MakeL12Switches(bool part_pixel_luma) {
    DjBaseSwitches sw{};
    sw.time_tolerance_ms = 4.0f;
    sw.motion_source = MotionSourceKind::Raw;
    sw.opt4_unsure_no_vote = false;
    sw.opt4_scale = 1.0f;
    sw.opt4_hold = false;
    sw.opt6_v5c_check_a = false;
    sw.opt6b_piece_checks = false;
    sw.opt6b_scale = 1.0f;
    sw.opt6f_fold_rule = false;
    sw.opt6f_scale = 1.0f;
    sw.opt6n_borrow = false;
    sw.opt6n_thr = 0.5f;
    sw.opt3_water_alone = false;
    sw.opt3_scale = 1.0f;
    sw.opt3_hold = false;
    sw.thing_outlier_rule = true;
    sw.bg_no_vote_in_thing = true;
    sw.thing_stiff_referee = true;
    sw.bend_smooth = false;
    sw.bend_smooth_scale = 1.0f;
    sw.bg_frame_agreement = true;
    sw.bg_covered_stays_bg = true;
    sw.soft_share = true;
    sw.opt5_rim_limits = false;
    sw.opt5_scale = 1.0f;
    sw.outline_pull = true;
    sw.outline_smoothing = true;
    sw.opt2_black_bar = false;
    sw.opt2_scale = 1.0f;
    sw.opt1_check_marks = false;
    sw.opt1_scale = 1.0f;
    sw.fallback = false;
    sw.part_pixel_luma = part_pixel_luma;
    return sw;
}

DjBaseSwitches MakeBestSwitches(bool part_pixel_luma) {
    // Governance: BEST starts identical to L12, with part_pixel_luma=true for clips/judging.
    return MakeL12Switches(part_pixel_luma);
}

DjBaseSwitches MakeAllOffSwitches(bool part_pixel_luma) {
    DjBaseSwitches sw = MakeL12Switches(part_pixel_luma);
    sw.time_tolerance_ms = 0.0f;
    sw.thing_outlier_rule = false;
    sw.bg_no_vote_in_thing = false;
    sw.thing_stiff_referee = false;
    sw.bg_frame_agreement = false;
    sw.bg_covered_stays_bg = false;
    sw.soft_share = false;
    sw.outline_pull = false;
    sw.outline_smoothing = false;
    return sw;
}

bool ValidateSwitches(
    const DjBaseSwitches& sw,
    bool rule_comparison,
    const std::string& target_preset,
    std::string* out_error) {
    if (sw.opt6_v5c_check_a) {
        if (out_error) {
            *out_error = "Switch 'opt6_v5c_check_a' has state='out' (zero active code) and cannot be enabled.";
        }
        return false;
    }
    if (sw.fallback) {
        if (out_error) {
            if (target_preset == "BEST" || rule_comparison) {
                *out_error = "Switch 'fallback' is hard-blocked from BEST and rule comparisons (hides faults).";
            } else {
                *out_error = "Switch 'fallback' has state='planned' (NotImplemented) and cannot be enabled yet.";
            }
        }
        return false;
    }
    if (!std::isfinite(sw.time_tolerance_ms) || sw.time_tolerance_ms < 0.0f) {
        if (out_error) {
            *out_error = "time_tolerance_ms must be finite and >= 0.";
        }
        return false;
    }
    const float scales[8] = {
        sw.opt4_scale, sw.opt6b_scale, sw.opt6f_scale, sw.opt3_scale,
        sw.bend_smooth_scale, sw.opt5_scale, sw.opt2_scale, sw.opt1_scale
    };
    const char* names[8] = {
        "opt4_scale", "opt6b_scale", "opt6f_scale", "opt3_scale",
        "bend_smooth_scale", "opt5_scale", "opt2_scale", "opt1_scale"
    };
    for (int i = 0; i < 8; ++i) {
        if (!std::isfinite(scales[i]) || scales[i] <= 0.0f) {
            if (out_error) {
                *out_error = std::string(names[i]) + " must be finite and > 0.";
            }
            return false;
        }
    }
    if (!std::isfinite(sw.opt6n_thr) || sw.opt6n_thr <= 0.0f || sw.opt6n_thr > 1.0f) {
        if (out_error) {
            *out_error = "opt6n_thr must be finite, > 0, and <= 1.";
        }
        return false;
    }
    return true;
}

bool ApplySwitchOverrides(
    DjBaseSwitches* sw,
    const std::unordered_map<std::string, std::string>& overrides,
    bool rule_comparison,
    const std::string& target_preset,
    std::string* out_error) {
    if (!sw) {
        if (out_error) {
            *out_error = "Null DjBaseSwitches pointer";
        }
        return false;
    }
    for (const auto& kv : overrides) {
        if (!ApplyOneSwitch(sw, kv.first, kv.second, out_error)) {
            return false;
        }
    }
    return ValidateSwitches(*sw, rule_comparison, target_preset, out_error);
}

DjBaseConfigResult LoadPresetFromSettingsJson(
    const std::string& settings_json_path,
    const std::string& preset_name,
    const std::unordered_map<std::string, std::string>& overrides,
    bool rule_comparison,
    bool part_pixel_luma) {
    DjBaseConfigResult res{};
    std::ifstream fh(settings_json_path, std::ios::binary);
    if (!fh) {
        res.error = "Unable to open settings JSON: " + settings_json_path;
        return res;
    }
    std::ostringstream ss;
    ss << fh.rdbuf();

    JsonVal root;
    MiniJsonParser parser(ss.str());
    if (!parser.Parse(&root, &res.error)) {
        return res;
    }
    if (root.kind != JsonVal::Kind::Object || root.obj.find("rules") == root.obj.end()
        || root.obj.find("presets") == root.obj.end()) {
        res.error = "Invalid settings.json: missing 'rules' or 'presets'";
        return res;
    }

    // Initialize defaults from rules[] array.
    DjBaseSwitches sw = MakeL12Switches(part_pixel_luma);
    const JsonVal& rules = root.obj.at("rules");
    if (rules.kind == JsonVal::Kind::Array) {
        for (const JsonVal& r : rules.arr) {
            if (r.kind != JsonVal::Kind::Object) {
                continue;
            }
            auto it_name = r.obj.find("name");
            auto it_def = r.obj.find("default");
            if (it_name != r.obj.end() && it_def != r.obj.end() && it_name->second.kind == JsonVal::Kind::String) {
                if (!ApplyOneSwitch(&sw, it_name->second.sval, JsonValToOverrideString(it_def->second), &res.error)) {
                    return res;
                }
            }
        }
    }

    const JsonVal& presets = root.obj.at("presets");
    if (presets.kind != JsonVal::Kind::Object || presets.obj.find(preset_name) == presets.obj.end()) {
        res.error = "Unknown preset '" + preset_name + "' in " + settings_json_path;
        return res;
    }

    // Resolve preset inheritance chain (bounded depth to reject cycles).
    std::vector<const JsonVal*> chain;
    std::string cur_name = preset_name;
    for (int depth = 0; depth < 8; ++depth) {
        auto it = presets.obj.find(cur_name);
        if (it == presets.obj.end() || it->second.kind != JsonVal::Kind::Object) {
            res.error = "Broken preset inheritance target: " + cur_name;
            return res;
        }
        chain.push_back(&it->second);
        auto it_inh = it->second.obj.find("inherits");
        if (it_inh == it->second.obj.end() || it_inh->second.kind != JsonVal::Kind::String) {
            break;
        }
        cur_name = it_inh->second.sval;
    }

    for (auto rit = chain.rbegin(); rit != chain.rend(); ++rit) {
        const JsonVal& p = **rit;
        auto it_eng = p.obj.find("engine");
        if (it_eng != p.obj.end() && it_eng->second.kind == JsonVal::Kind::String) {
            res.engine = it_eng->second.sval;
        }
        auto it_sw = p.obj.find("switches");
        if (it_sw != p.obj.end() && it_sw->second.kind == JsonVal::Kind::Object) {
            for (const auto& kv : it_sw->second.obj) {
                if (!ApplyOneSwitch(&sw, kv.first, JsonValToOverrideString(kv.second), &res.error)) {
                    return res;
                }
            }
        }
    }

    sw.part_pixel_luma = part_pixel_luma;
    if (!ApplySwitchOverrides(&sw, overrides, rule_comparison, preset_name, &res.error)) {
        return res;
    }

    res.switches = sw;
    res.ok = true;
    return res;
}

std::string CanonicalSwitchJsonS1ToS4(const DjBaseSwitches& sw) {
    // Sorted key map ensuring exact byte-for-byte parity with Python tools/export_djpack.py.
    std::map<std::string, std::string> fields;
    fields["bend_smooth"] = sw.bend_smooth ? "true" : "false";
    fields["bend_smooth_scale"] = FormatFloat4(sw.bend_smooth_scale);
    fields["bg_no_vote_in_thing"] = sw.bg_no_vote_in_thing ? "true" : "false";
    fields["motion_source"] = (sw.motion_source == MotionSourceKind::Repaired) ? "\"repaired\"" : "\"raw\"";
    fields["opt3_hold"] = sw.opt3_hold ? "true" : "false";
    fields["opt3_scale"] = FormatFloat4(sw.opt3_scale);
    fields["opt3_water_alone"] = sw.opt3_water_alone ? "true" : "false";
    fields["opt4_hold"] = sw.opt4_hold ? "true" : "false";
    fields["opt4_scale"] = FormatFloat4(sw.opt4_scale);
    fields["opt4_unsure_no_vote"] = sw.opt4_unsure_no_vote ? "true" : "false";
    fields["opt6b_piece_checks"] = sw.opt6b_piece_checks ? "true" : "false";
    fields["opt6b_scale"] = FormatFloat4(sw.opt6b_scale);
    fields["opt6f_fold_rule"] = sw.opt6f_fold_rule ? "true" : "false";
    fields["opt6f_scale"] = FormatFloat4(sw.opt6f_scale);
    fields["opt6n_borrow"] = sw.opt6n_borrow ? "true" : "false";
    fields["opt6n_thr"] = FormatFloat4(sw.opt6n_thr);
    fields["thing_outlier_rule"] = sw.thing_outlier_rule ? "true" : "false";
    fields["thing_stiff_referee"] = sw.thing_stiff_referee ? "true" : "false";
    fields["time_tolerance_ms"] = FormatFloat4(sw.time_tolerance_ms);

    for (const auto& kv : sw.future_s1_s4_switches) {
        if (!kv.second.empty()) {
            fields[ToLowerTrim(kv.first)] = EscapeJsonString(kv.second);
        }
    }

    std::string json = "{";
    bool first = true;
    for (const auto& kv : fields) {
        if (!first) {
            json.push_back(',');
        }
        first = false;
        json += EscapeJsonString(kv.first);
        json.push_back(':');
        json += kv.second;
    }
    json.push_back('}');
    return json;
}

uint64_t ComputeSwitchHashS1ToS4(const DjBaseSwitches& sw) {
    return HashFnv1a64(CanonicalSwitchJsonS1ToS4(sw));
}

} // namespace VpV::DejudderBaseGpu
