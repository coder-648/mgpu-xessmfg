// ============================================================================
//  mgpu_xessmfg / core / env_flag.h
//
//  环境变量**按值解析**（不是 `getenv != nullptr`）。
//  20.3 记录的缺陷：`MGPU_CODEC=0` / `MGPU_PACE=0` 也会被当成“开”，因为旧代码只判
//  指针非空。这里给出单一来源的解析规则，producer / consumer / probe 共用：
//
//    未设置 / 空串        -> 默认值
//    "0" "off" "false" "no" "disable"（大小写不敏感） -> false
//    其它任何非空串       -> true
//
//  纯函数、无平台依赖、可离线单测（tests/test_xm_session.cpp）。
// ============================================================================
#pragma once

namespace mgpu {

inline char env_flag_lower(char c) {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

// 大小写不敏感的整串比较（与给定小写字面量比）。
inline bool env_flag_equals(const char* v, const char* lower_literal) {
    if (v == nullptr || lower_literal == nullptr) { return false; }
    while (*v != '\0' && *lower_literal != '\0') {
        if (env_flag_lower(*v) != *lower_literal) { return false; }
        ++v;
        ++lower_literal;
    }
    return *v == '\0' && *lower_literal == '\0';
}

inline bool env_flag_value(const char* v, bool def = false) {
    if (v == nullptr || *v == '\0') { return def; }
    if (env_flag_equals(v, "0") || env_flag_equals(v, "off") ||
        env_flag_equals(v, "false") || env_flag_equals(v, "no") ||
        env_flag_equals(v, "disable")) {
        return false;
    }
    return true;
}

}  // namespace mgpu
