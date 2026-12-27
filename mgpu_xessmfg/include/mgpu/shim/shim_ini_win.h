#pragma once
// ============================================================================
//  mgpu_xessmfg / include / mgpu / shim / shim_ini_win.h
//
//  MGPU_* config fallback to an ini file next to the running exe.
//
//  Why: Steam-launched games inherit the Steam client's environment, not the
//  launcher's, so env vars set by prod_*.bat never reach the game process.
//  When an env var is absent we read the same key from "mgpu_shim.ini" in the
//  exe directory (e.g. the game folder next to PBZ.exe).
//
//  Precedence: environment variable (if set and non-empty) > mgpu_shim.ini > default.
//  Ini format: one "Key=Value" per line; ';' or '#' start a comment; [sections]
//  are ignored. Keys are matched case-insensitively (use the full MGPU_* names).
// ============================================================================
#include <windows.h>
#include <cstdio>
#include <cstring>
#include <cstdlib>

namespace mgpu::shimini {

// Apply MGPU_* keys from mgpu_shim.ini into the CRT process environment (_putenv_s) for
// any key not already set, so existing std::getenv() paths (producer, etc.) see them too.
// Steam-launched games do not inherit the launcher's env, so this is the only reliable way.
inline void apply_env_from(const char* p) {
    if (p == nullptr) { return; }
    while (*p != '\0') {
        const char* line = p;
        const char* nl = std::strchr(p, '\n');
        const size_t len = (nl != nullptr) ? static_cast<size_t>(nl - line) : std::strlen(line);
        p = (nl != nullptr) ? (nl + 1) : (line + len);
        size_t i = 0;
        while (i < len && (line[i] == ' ' || line[i] == '\t')) { ++i; }
        if (i >= len) { continue; }
        const char c0 = line[i];
        if (c0 == ';' || c0 == '#' || c0 == '[') { continue; }
        size_t eq = i;
        while (eq < len && line[eq] != '=') { ++eq; }
        if (eq >= len) { continue; }
        size_t kend = eq;
        while (kend > i && (line[kend - 1] == ' ' || line[kend - 1] == '\t' ||
                            line[kend - 1] == '\r')) { --kend; }
        const size_t klen = kend - i;
        if (klen < 5 || _strnicmp(line + i, "MGPU_", 5) != 0) { continue; }
        char key[128];
        if (klen >= sizeof(key)) { continue; }
        std::memcpy(key, line + i, klen); key[klen] = '\0';
        const char* v = line + eq + 1;
        while (*v == ' ' || *v == '\t') { ++v; }
        size_t vlen = 0;
        const size_t avail = len - static_cast<size_t>(v - line);
        while (vlen < avail && v[vlen] != '\r' && v[vlen] != '\n') { ++vlen; }
        while (vlen > 0 && (v[vlen - 1] == ' ' || v[vlen - 1] == '\t')) { --vlen; }
        char val[512];
        if (vlen >= sizeof(val)) { continue; }
        std::memcpy(val, v, vlen); val[vlen] = '\0';
        const char* cur = std::getenv(key);
        if (cur == nullptr || cur[0] == '\0') {
            _putenv_s(key, val);
        }
    }
}

inline const char* buffer() {
    static char buf[16384];
    static bool loaded = false;
    if (!loaded) {
        loaded = true;
        buf[0] = '\0';
        char exe[MAX_PATH] = {0};
        if (GetModuleFileNameA(nullptr, exe, MAX_PATH) > 0) {
            char path[MAX_PATH];
            std::snprintf(path, sizeof(path), "%s", exe);
            char* slash = std::strrchr(path, '\\');
            if (slash != nullptr) {
                slash[1] = '\0';
                const size_t used = std::strlen(path);
                std::snprintf(path + used, sizeof(path) - used, "mgpu_shim.ini");
                if (FILE* f = std::fopen(path, "rb")) {
                    const size_t n = std::fread(buf, 1, sizeof(buf) - 1, f);
                    buf[n] = '\0';
                    std::fclose(f);
                }
            }
        }
        if (buf[0] != '\0') { apply_env_from(buf); }
    }
    return buf;
}

// Returns a pointer to the trimmed value for `name` in mgpu_shim.ini, or nullptr.
inline const char* find_value(const char* name) {
    if (name == nullptr || name[0] == '\0') { return nullptr; }
    const char* p = buffer();
    if (p[0] == '\0') { return nullptr; }
    const size_t nlen = std::strlen(name);
    while (*p != '\0') {
        const char* line = p;
        const char* nl = std::strchr(p, '\n');
        const size_t len = (nl != nullptr) ? static_cast<size_t>(nl - line) : std::strlen(line);
        p = (nl != nullptr) ? (nl + 1) : (line + len);
        size_t i = 0;
        while (i < len && (line[i] == ' ' || line[i] == '\t')) { ++i; }
        if (i >= len) { continue; }
        const char c0 = line[i];
        if (c0 == ';' || c0 == '#' || c0 == '[') { continue; }
        size_t eq = i;
        while (eq < len && line[eq] != '=') { ++eq; }
        if (eq >= len) { continue; }
        size_t kend = eq;
        while (kend > i && (line[kend - 1] == ' ' || line[kend - 1] == '\t' ||
                            line[kend - 1] == '\r')) {
            --kend;
        }
        if ((kend - i) != nlen) { continue; }
        if (_strnicmp(line + i, name, nlen) != 0) { continue; }
        const char* v = line + eq + 1;
        while (*v == ' ' || *v == '\t') { ++v; }
        return v;
    }
    return nullptr;
}

inline int parse_bool(const char* v, int dflt) {
    if (v == nullptr) { return dflt; }
    while (*v == ' ' || *v == '\t') { ++v; }
    if (*v == '\0' || *v == '\r' || *v == '\n') { return dflt; }
    const char c = *v;
    if (c == '1' || c == 't' || c == 'T' || c == 'y' || c == 'Y') { return 1; }
    if (c == '0' || c == 'f' || c == 'F' || c == 'n' || c == 'N') { return 0; }
    return dflt;
}

// Boolean flag: env (first char != '0' when set) > ini > dflt.
inline int cfg_flag(const char* name, int dflt) {
    if (name == nullptr || name[0] == '\0') { return dflt; }
    if (const char* e = std::getenv(name)) {
        if (e[0] != '\0') { return (e[0] != '0') ? 1 : 0; }
    }
    const char* v = find_value(name);
    return (v != nullptr) ? parse_bool(v, dflt) : dflt;
}

// Integer config: env (atoi when set/non-empty) > ini > dflt.
inline int cfg_int(const char* name, int dflt) {
    if (name == nullptr || name[0] == '\0') { return dflt; }
    if (const char* e = std::getenv(name)) {
        if (e[0] != '\0') { return std::atoi(e); }
    }
    const char* v = find_value(name);
    if (v == nullptr || *v == '\0' || *v == '\r' || *v == '\n') { return dflt; }
    return std::atoi(v);
}

}  // namespace mgpu::shimini
