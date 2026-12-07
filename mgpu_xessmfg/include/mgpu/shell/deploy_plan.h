// ============================================================================
//  mgpu_xessmfg / shell / deploy_plan.h
//
//  **可逆部署的纯规划**（P6-2/P6-5）：只产出 action 序列，不碰文件系统。
//   · 安装：先备份已存在的同名文件 -> 拷贝新文件 -> 写 ini -> 写 manifest；
//   · 还原：按安装的逆序恢复备份、删除新增文件；
//   · 游戏运行中拒绝安装/还原（避免占用）；
//   · manifest（版本/flavor/文件 hash）不匹配 -> 拒绝启动（P6-5）。
//  真正的执行在 Windows 侧（scripts/deploy_*），这里保证“顺序/内容/hash”可单测。
// ============================================================================
#pragma once
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace mgpu::fg {

inline uint64_t fnv1a64(const void* data, size_t n) {
    const auto* p = static_cast<const uint8_t*>(data);
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < n; ++i) {
        h ^= static_cast<uint64_t>(p[i]);
        h *= 1099511628211ull;
    }
    return h;
}

inline uint64_t fnv1a64_str(const std::string& s) {
    return fnv1a64(s.data(), s.size());
}

struct FileEntry {
    std::string path;     // 相对路径（部署目录内）
    uint64_t    hash = 0; // fnv1a64 内容
    uint64_t    size = 0;
};

struct Manifest {
    std::string version;             // 组件版本（部署包）
    std::string flavor;              // 例 "trackb/xm1"
    std::vector<FileEntry> files;
};

enum class DeployKind { Backup, Copy, WriteIni, WriteManifest, Remove, Restore };

struct DeployAction {
    DeployKind  kind;
    std::string from;   // 源（Copy/Backup 用；Restore 为备份路径）
    std::string to;     // 目标（部署目录内的相对/绝对路径）
};

struct DeployPlan {
    std::vector<DeployAction> actions;
    bool        ok = true;
    std::string error;
};

inline std::string join_path(const std::string& a, const std::string& b) {
    if (a.empty()) { return b; }
    const char last = a.back();
    if (last == '\\' || last == '/') { return a + b; }
    return a + "/" + b;
}

inline DeployPlan plan_install(const std::vector<FileEntry>& files,
                               const std::string& target_dir,
                               const std::string& backup_dir,
                               const std::string& ini_name,
                               bool game_running) {
    DeployPlan p;
    if (game_running) { p.ok = false; p.error = "game is running: refuse to install"; return p; }
    if (target_dir.empty()) { p.ok = false; p.error = "empty target dir"; return p; }
    for (const auto& f : files) {
        if (f.path.empty()) { p.ok = false; p.error = "empty file path in manifest"; return p; }
        p.actions.push_back(DeployAction{ DeployKind::Backup, join_path(target_dir, f.path),
                                          join_path(backup_dir, f.path) });
        p.actions.push_back(DeployAction{ DeployKind::Copy, f.path, join_path(target_dir, f.path) });
    }
    if (!ini_name.empty()) {
        p.actions.push_back(DeployAction{ DeployKind::WriteIni, "", join_path(target_dir, ini_name) });
    }
    p.actions.push_back(DeployAction{ DeployKind::WriteManifest, "", join_path(target_dir, "mgpu_manifest.txt") });
    return p;
}

inline DeployPlan plan_restore(const std::vector<FileEntry>& installed,
                               const std::string& target_dir,
                               const std::string& backup_dir,
                               const std::string& ini_name,
                               bool game_running) {
    DeployPlan p;
    if (game_running) { p.ok = false; p.error = "game is running: refuse to restore"; return p; }
    if (!ini_name.empty()) {
        p.actions.push_back(DeployAction{ DeployKind::Remove, "", join_path(target_dir, ini_name) });
    }
    // 逆序：最后装的最先还。
    for (auto it = installed.rbegin(); it != installed.rend(); ++it) {
        p.actions.push_back(DeployAction{ DeployKind::Restore, join_path(backup_dir, it->path),
                                          join_path(target_dir, it->path) });
    }
    p.actions.push_back(DeployAction{ DeployKind::Remove, "", join_path(target_dir, "mgpu_manifest.txt") });
    return p;
}

// manifest 校验（P6-5）：版本/flavor/每个文件 hash 与大小。
inline bool manifest_matches(const Manifest& want, const Manifest& have, std::string* why) {
    if (want.version != have.version) {
        if (why) { *why = "version mismatch: want " + want.version + ", have " + have.version; }
        return false;
    }
    if (want.flavor != have.flavor) {
        if (why) { *why = "flavor mismatch: want " + want.flavor + ", have " + have.flavor; }
        return false;
    }
    for (const auto& w : want.files) {
        bool found = false;
        for (const auto& h : have.files) {
            if (h.path != w.path) { continue; }
            found = true;
            if (h.hash != w.hash || h.size != w.size) {
                if (why) { *why = "file hash/size mismatch: " + w.path; }
                return false;
            }
        }
        if (!found) {
            if (why) { *why = "missing file: " + w.path; }
            return false;
        }
    }
    return true;
}

inline std::string manifest_text(const Manifest& m) {
    std::string s = "version=" + m.version + "\n";
    s += "flavor=" + m.flavor + "\n";
    char b[128];
    for (const auto& f : m.files) {
        std::snprintf(b, sizeof(b), "%016llx %llu ", static_cast<unsigned long long>(f.hash),
                      static_cast<unsigned long long>(f.size));
        s += b;
        s += f.path;
        s += "\n";
    }
    return s;
}

}  // namespace mgpu::fg
