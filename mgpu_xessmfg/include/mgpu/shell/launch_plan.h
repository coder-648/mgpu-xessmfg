// ============================================================================
//  mgpu_xessmfg / shell / launch_plan.h
//
//  **启动规划**（P6-3）：exe / args / cwd / env 的纯逻辑 + Windows 引号规则。
//  只生成命令行文本与参数表，不创建进程（执行在 Windows 侧）。
//  stdout 一律后台读（redirect_stdout=true），避免管道写满把游戏卡住。
// ============================================================================
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace mgpu::fg {

struct LaunchPlan {
    std::string exe;
    std::vector<std::string> args;
    std::string cwd;                  // 空 = 继承
    std::vector<std::string> env;     // "K=V"（只追加/覆盖，不清理）
    bool redirect_stdout = true;
};

// Windows CRT 的参数引号规则：
//   · 空串 -> ""；
//   · 含空格/制表/引号 -> 用 " 包起来；
//   · 引号前的反斜杠要翻倍；结尾的反斜杠也要翻倍（否则吃掉收尾引号）。
inline std::string quote_arg(const std::string& a) {
    if (!a.empty() && a.find_first_of(" \t\n\v\"") == std::string::npos) { return a; }
    std::string out = "\"";
    for (size_t i = 0; i < a.size(); ++i) {
        size_t backslashes = 0;
        while (i < a.size() && a[i] == '\\') { ++backslashes; ++i; }
        if (i == a.size()) {
            out.append(backslashes * 2, '\\');          // 结尾反斜杠翻倍
            break;
        }
        if (a[i] == '"') {
            out.append(backslashes * 2 + 1, '\\');      // 转义引号
            out.push_back('"');
        } else {
            out.append(backslashes, '\\');
            out.push_back(a[i]);
        }
    }
    out.push_back('"');
    return out;
}

inline std::string command_line(const LaunchPlan& p) {
    std::string s = quote_arg(p.exe);
    for (const auto& a : p.args) {
        s += " ";
        s += quote_arg(a);
    }
    return s;
}

// 基本校验：exe 非空；env 必须是 K=V 且 K 非空。
inline bool build_launch_plan(const std::string& exe,
                              const std::vector<std::string>& args,
                              const std::string& cwd,
                              const std::vector<std::string>& env,
                              LaunchPlan* out, std::string* err) {
    if (out == nullptr) { return false; }
    if (exe.empty()) { if (err) { *err = "empty exe"; } return false; }
    for (const auto& e : env) {
        const size_t eq = e.find('=');
        if (eq == std::string::npos || eq == 0) {
            if (err) { *err = "env must be K=V: " + e; }
            return false;
        }
    }
    out->exe = exe;
    out->args = args;
    out->cwd = cwd;
    out->env = env;
    out->redirect_stdout = true;
    return true;
}

}  // namespace mgpu::fg
