// ============================================================================
//  mgpu_xessmfg / shell / input_quirks.h
//
//  **输入语义 quirks**（P7-2，22）：按 exe 名给“矩阵/深度/MV 约定”的修正。
//  三种模式（ini `Quirks`）：
//    · off   ：不查表、不打印（默认之外显式关闭）；
//    · log   ：查表并**逐项回显**，但不改行为（发布默认，I10 只读）；
//    · apply ：应用修正（现场标定后才用）。
//  未知 exe 一律“不修正”（宁可不动，也不要猜错）。
// ============================================================================
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace mgpu::fg {

enum class QuirksMode { Off, Log, Apply };

struct QuirkProfile {
    const char* exe;            // 大小写不敏感匹配
    bool        depth_inverted;
    bool        mv_invert_x;
    bool        mv_invert_y;
    float       mv_scale_x;
    float       mv_scale_y;
    const char* note;
};

inline constexpr QuirkProfile kQuirks[] = {
    { "Cyberpunk2077.exe", true,  false, false, 1.0f, 1.0f, "reverse-Z depth (default apply=false until S3)" },
};

inline constexpr uint32_t kQuirkCount =
    static_cast<uint32_t>(sizeof(kQuirks) / sizeof(kQuirks[0]));

inline bool quirk_exe_eq(const char* a, const char* b) {
    if (a == nullptr || b == nullptr) { return false; }
    while (*a != '\0' && *b != '\0') {
        const char ca = (*a >= 'A' && *a <= 'Z') ? static_cast<char>(*a - 'A' + 'a') : *a;
        const char cb = (*b >= 'A' && *b <= 'Z') ? static_cast<char>(*b - 'A' + 'a') : *b;
        if (ca != cb) { return false; }
        ++a; ++b;
    }
    return *a == '\0' && *b == '\0';
}

struct EffectiveQuirks {
    bool  known = false;
    bool  depth_inverted = false;
    bool  mv_invert_x = false;
    bool  mv_invert_y = false;
    float mv_scale_x = 1.0f;
    float mv_scale_y = 1.0f;
};

// exe = 进程可执行文件名（不含路径也可）。echo 收集逐项回显行。
inline EffectiveQuirks resolve_quirks(const char* exe, QuirksMode mode,
                                      std::vector<std::string>* echo) {
    EffectiveQuirks out;
    if (mode == QuirksMode::Off) { return out; }

    const QuirkProfile* hit = nullptr;
    for (uint32_t i = 0; i < kQuirkCount; ++i) {
        if (quirk_exe_eq(kQuirks[i].exe, exe)) { hit = &kQuirks[i]; break; }
    }
    if (echo != nullptr) {
        echo->push_back(std::string("quirks: mode=") +
                        (mode == QuirksMode::Log ? "log" : "apply") +
                        " exe=" + (exe != nullptr ? exe : "?") +
                        (hit != nullptr ? " profile=hit" : " profile=unknown"));
    }
    if (hit == nullptr) { return out; }     // 未知 exe：不修正

    out.known = true;
    if (echo != nullptr) {
        const auto b = [](bool v) -> const char* { return v ? "1" : "0"; };
        echo->push_back(std::string("quirks: depth_inverted=") + b(hit->depth_inverted) +
                        " mv_invert_x=" + b(hit->mv_invert_x) +
                        " mv_invert_y=" + b(hit->mv_invert_y) +
                        " note=" + (hit->note != nullptr ? hit->note : ""));
    }
    if (mode == QuirksMode::Apply) {
        out.depth_inverted = hit->depth_inverted;
        out.mv_invert_x = hit->mv_invert_x;
        out.mv_invert_y = hit->mv_invert_y;
        out.mv_scale_x = hit->mv_scale_x;
        out.mv_scale_y = hit->mv_scale_y;
    }
    return out;
}

inline QuirksMode quirks_mode_from_string(const std::string& s) {
    if (s == "apply") { return QuirksMode::Apply; }
    if (s == "off") { return QuirksMode::Off; }
    return QuirksMode::Log;   // 默认 log（I10）
}

}  // namespace mgpu::fg
