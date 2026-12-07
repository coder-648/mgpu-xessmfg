// ============================================================================
//  mgpu_xessmfg / shell / ini_map.h
//
//  **配置的单一来源**（P6-1，20.3）：键名、默认值、范围、说明、回显规则都在这里。
//  生成 ini 模板、解析、校验、启动日志回显全部读同一张表 —— 不再出现
//  “代码默认 8 / 模板 2 / 日志写别的”。纯逻辑、可离线单测。
//
//  安全默认（P7-3）：OSD/Dump 默认关；DumpFrames 默认 0（只在显式开启时生效）。
// ============================================================================
#pragma once
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace mgpu::fg {

enum class IniType { Bool, Int, Enum, Str };

struct IniKey {
    const char* name;       // 键名（ini 里的大小写不敏感）
    IniType     type;
    const char* def;        // 默认值（字符串形式，唯一来源）
    int         min;        // Int 用
    int         max;
    const char* choices;    // Enum 用："Off|Game|Hudless|Synth"
    const char* desc;       // 回显/模板用
};

inline constexpr IniKey kIniKeys[] = {
    { "TransportSlots",     IniType::Int,  "16",   1,   32,  nullptr, "MV/depth 环深（12.2，目标 16）" },
    { "StreamPercentMv",    IniType::Int,  "100",  100, 400, nullptr, "MV 内容缩放（100..400）" },
    { "StreamPercentDepth", IniType::Int,  "100",  100, 400, nullptr, "depth 内容缩放（不同则 needs_rebuild）" },
    { "UiPatch",            IniType::Bool, "1",    0,   1,   nullptr, "UI 支撑域 patch（xm stream 2）" },
    { "UiSource",           IniType::Enum, "Off",  0,   0,   "Off|Game|Hudless|Synth", "UI 来源（默认 Off）" },
    { "Marker",             IniType::Bool, "0",    0,   1,   nullptr, "颜色帧 4x4 marker（P8 标定后再开）" },
    { "MvCodec",            IniType::Bool, "0",    0,   1,   nullptr, "MV 码流（P2-4 决策 B：默认关）" },
    { "DepthCodec",         IniType::Bool, "0",    0,   1,   nullptr, "depth 码流（P2-4 决策 B：默认关）" },
    { "Pace",               IniType::Bool, "1",    0,   1,   nullptr, "限帧器（只在 RUN+pace 有效时 engage）" },
    { "RefreshHz",          IniType::Int,  "120",  24,  480, nullptr, "面板标称刷新率（tick 常数来源）" },
    { "OSD",                IniType::Bool, "0",    0,   1,   nullptr, "OSD 覆盖（P7-3：默认关）" },
    { "Dump",               IniType::Bool, "0",    0,   1,   nullptr, "帧 dump（P7-3：默认关）" },
    { "DumpFrames",         IniType::Int,  "0",    0,   600, nullptr, "dump 帧数上限（0 = 不 dump）" },
    { "Quirks",             IniType::Enum, "log",  0,   0,   "off|log|apply", "输入 quirks 模式（P7-2：默认 log）" },
};

inline constexpr uint32_t kIniKeyCount =
    static_cast<uint32_t>(sizeof(kIniKeys) / sizeof(kIniKeys[0]));

inline bool ini_name_eq(const char* a, const char* b) {
    if (a == nullptr || b == nullptr) { return false; }
    while (*a != '\0' && *b != '\0') {
        const char ca = (*a >= 'A' && *a <= 'Z') ? static_cast<char>(*a - 'A' + 'a') : *a;
        const char cb = (*b >= 'A' && *b <= 'Z') ? static_cast<char>(*b - 'A' + 'a') : *b;
        if (ca != cb) { return false; }
        ++a; ++b;
    }
    return *a == '\0' && *b == '\0';
}

inline const IniKey* ini_find(const char* name) {
    for (uint32_t i = 0; i < kIniKeyCount; ++i) {
        if (ini_name_eq(kIniKeys[i].name, name)) { return &kIniKeys[i]; }
    }
    return nullptr;
}

inline bool ini_bool(const char* v) {
    if (v == nullptr || v[0] == '\0' || v[0] == '0') { return false; }
    if (v[0] == 'o' && (v[1] == 'f' || v[1] == 'F')) { return false; }   // "off"
    return true;
}

// 校验；错误写 err。返回 false 表示拒绝该值（不静默纠正）。
inline bool ini_validate(const IniKey& k, const char* value, std::string* err) {
    if (value == nullptr) { if (err) { *err = "null value"; } return false; }
    switch (k.type) {
    case IniType::Bool:
        if (!(ini_name_eq(value, "0") || ini_name_eq(value, "1") ||
              ini_name_eq(value, "off") || ini_name_eq(value, "on") ||
              ini_name_eq(value, "true") || ini_name_eq(value, "false"))) {
            if (err) { *err = std::string(k.name) + ": expect 0/1"; }
            return false;
        }
        return true;
    case IniType::Int: {
        char* end = nullptr;
        const long v = std::strtol(value, &end, 10);
        if (end == value || end == nullptr || *end != '\0') {
            if (err) { *err = std::string(k.name) + ": not an integer"; }
            return false;
        }
        if (v < k.min || v > k.max) {
            if (err) { *err = std::string(k.name) + ": out of range"; }
            return false;
        }
        return true;
    }
    case IniType::Enum: {
        if (k.choices == nullptr) { return true; }
        const std::string all(k.choices);
        size_t start = 0;
        while (start <= all.size()) {
            const size_t bar = all.find('|', start);
            const std::string item = all.substr(
                start, (bar == std::string::npos) ? std::string::npos : bar - start);
            if (ini_name_eq(value, item.c_str())) { return true; }
            if (bar == std::string::npos) { break; }
            start = bar + 1;
        }
        if (err) { *err = std::string(k.name) + ": not in choices"; }
        return false;
    }
    default:
        return true;
    }
}

// 生成 ini 模板（键=默认值 + 注释说明）。
inline std::string ini_template() {
    std::string out = "; mgpu_xessmfg config (generated from ini_map.h; single source)\n";
    for (uint32_t i = 0; i < kIniKeyCount; ++i) {
        const IniKey& k = kIniKeys[i];
        out += "; ";
        out += k.desc;
        if (k.type == IniType::Int) {
            out += " (range ";
            out += std::to_string(k.min);
            out += "..";
            out += std::to_string(k.max);
            out += ")";
        } else if (k.type == IniType::Enum && k.choices != nullptr) {
            out += " (";
            out += k.choices;
            out += ")";
        }
        out += "\n";
        out += k.name;
        out += "=";
        out += k.def;
        out += "\n";
    }
    return out;
}

// 启动日志回显一条（“实际生效值”，不是默认值）。
inline std::string ini_echo_line(const IniKey& k, const char* actual) {
    std::string s = "ini: ";
    s += k.name;
    s += "=";
    s += (actual != nullptr && *actual != '\0') ? actual : k.def;
    s += " (default ";
    s += k.def;
    s += ")";
    return s;
}

}  // namespace mgpu::fg
