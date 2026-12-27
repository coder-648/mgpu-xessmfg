// ============================================================================
//  mgpu_xessmfg / shim / sl_xefg_bridge.h
//
//  Produced-side fakerFG (lock_frame faker_fg shape): feed the SL tag lane's staged
//  inputs (MV / depth / HUDless + camera constants) into the in-process XeFG backend so
//  the game's window chain is driven as a complete FG pipeline (1X: generation off).
//  sl_proxy_win.cpp snapshots the last published frame; dxgi_hook_win.cpp tags it into
//  XessFgBackend right before SetPresentId.
// ============================================================================
#pragma once
#include <cstdint>

struct MgpuSlXefgTag {
    void*    mv = nullptr;  uint32_t mv_w = 0, mv_h = 0;
    void*    dp = nullptr;  uint32_t dp_w = 0, dp_h = 0;
    void*    hud = nullptr; uint32_t hud_w = 0, hud_h = 0;
    uint32_t col_w = 0, col_h = 0;
    float    jitter_x = 0.0f, jitter_y = 0.0f;
    float    mv_scale_x = 1.0f, mv_scale_y = 1.0f;
    float    near_plane = 0.1f, far_plane = 10000.0f, fov_y = 1.0471976f, aspect = 1.777778f;
    int      depth_inverted = 0;
    int      reset_history = 0;
    float    view[16] = { 1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1 };
    int      has_view = 0;
};

extern "C" bool mgpu_sl_xefg_tag(MgpuSlXefgTag* out);
