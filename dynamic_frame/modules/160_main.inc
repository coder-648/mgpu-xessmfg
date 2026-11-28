// ============================================================================
//  dynamic_frame module: 160_main.inc
//
//  main: argument parsing, startup, capture/present loops.
//
//  Included by dynamic_frame/dynamic_frame.cpp as part of the single-translation-unit build.
//  Modules are in dependency order; a module may use only symbols declared above it.
// ============================================================================

// The producer only creates the shared mapping while this named event exists. The GUI
// creates it for its whole lifetime, but a direct dynamic_frame.exe launch (run_2x.bat) must
// create it too, otherwise the producer reports "no consumer present" and the consumer
// waits forever for Local\mgpu_df_mailbox_v1.
static HANDLE g_consumer_present_event = nullptr;

int main()
{
    // Must happen before any window is created: otherwise Windows virtualizes the
    // window size by the display DPI (175% here) and the client rect no longer
    // matches the 5120x2880 swap chain we ask XeSS-FG for.
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    logf_("[lock] dynamic_frame %s (shared protocol v%u)\n",
          DYNAMIC_FRAME_VERSION_STRING, mgpu::kSharedVersion);

    g_consumer_present_event = CreateEventW(nullptr, TRUE, FALSE,
                                            mgpu::kConsumerPresentEvent);
    if (g_consumer_present_event != nullptr) {
        SetEvent(g_consumer_present_event);
    } else {
        logf_("[lock] CreateEvent(%ls) FAILED err=%lu - the producer will not create"
              " the shared mapping\n", mgpu::kConsumerPresentEvent, GetLastError());
    }
    // df-v1: the producer waits on this instead of polling df_presented_seq every
    // millisecond inside the game's Present. Created before the mapping is opened so the
    // producer can find it from its first publication on.
    g_df_ack_event = CreateEventW(nullptr, FALSE, FALSE, mgpu::kDfAckEvent);
    logf_("[lock] df ack event %ls: %s\n", mgpu::kDfAckEvent,
          g_df_ack_event != nullptr ? "created" : "FAILED (producer falls back to polling)");

    if (wcsstr(GetCommandLineW(), L"--no-fg")) { g_no_fg = true; }
    if (wcsstr(GetCommandLineW(), L"--no-pair-key")) { g_pair_frame_key = false; }
    if (wcsstr(GetCommandLineW(), L"--no-inputs")) { g_no_inputs = true; }
    if (wcsstr(GetCommandLineW(), L"--streams=")) {
        // --streams=mv,depth   select exactly the streams the producer should transfer.
        // `--streams=none` then a later flag is not supported on purpose: one list wins.
        const wchar_t* p = wcsstr(GetCommandLineW(), L"--streams=") + 10;
        wchar_t buf[128] = {};
        int n = 0;
        while (p[n] != 0 && p[n] != L' ' && p[n] != L'"' && n < 127) { buf[n] = p[n]; ++n; }
        buf[n] = 0;
        uint32_t mask = 0;
        if (wcsicmp(buf, L"all") == 0) { mask = mgpu::kRequestAll; }
        else if (wcsicmp(buf, L"none") == 0) { mask = 0; }
        else {
            wchar_t* ctx = nullptr;
            for (wchar_t* t = wcstok(buf, L",", &ctx); t != nullptr; t = wcstok(nullptr, L",", &ctx)) {
                if (wcsicmp(t, L"mv") == 0)         { mask |= mgpu::kRequestMv; }
                else if (wcsicmp(t, L"depth") == 0) { mask |= mgpu::kRequestDepth; }
                else if (wcsicmp(t, L"color") == 0) { mask |= mgpu::kRequestColor; }
                else if (wcsicmp(t, L"ui") == 0)    { mask |= mgpu::kRequestUi; }
                else if (wcsicmp(t, L"meta") == 0)  { mask |= mgpu::kRequestMeta; }
                // v15 dumb-producer switches: the producer copies 1:1 at source resolution
                // and we do the resample/convert here instead (section 11 of TRANSFER_V2).
                else if (wcsicmp(t, L"rawmv") == 0)    { mask |= mgpu::kRequestRawMv; }
                else if (wcsicmp(t, L"rawdepth") == 0) { mask |= mgpu::kRequestRawDepth; }
            }
        }
        g_stream_mask = mask;
        g_stream_mask_explicit = true;
        logf_("[lock] --streams: mask=0x%X (mv=%d depth=%d color=%d ui=%d meta=%d)\n", mask,
              (mask & mgpu::kRequestMv) ? 1 : 0, (mask & mgpu::kRequestDepth) ? 1 : 0,
              (mask & mgpu::kRequestColor) ? 1 : 0, (mask & mgpu::kRequestUi) ? 1 : 0,
              (mask & mgpu::kRequestMeta) ? 1 : 0);
        logf_("[lock] --streams raw: mv=%d depth=%d\n",
              (mask & mgpu::kRequestRawMv) ? 1 : 0, (mask & mgpu::kRequestRawDepth) ? 1 : 0);
    }
    if (wcsstr(GetCommandLineW(), L"--link=")) {
        // Effective one-way bandwidth of the GPU-to-GPU link, in GB/s. Only used by the OSD's
        // occupancy figure; nothing throttles on it (a wrong value is a wrong readout, not a
        // wrong frame). 13.0 = PCIe 4.0 x8 after bifurcation.
        const wchar_t* p = wcsstr(GetCommandLineW(), L"--link=") + 7;
        const double v = _wtof(p);
        if (v > 0.5 && v < 200.0) {
            g_link_gbps = v;
            logf_("[lock] link budget declared as %.1f GB/s (OSD occupancy)\n", v);
        }
    }
    if (wcsstr(GetCommandLineW(), L"--no-depth")) { g_no_depth = true; }
    if (wcsstr(GetCommandLineW(), L"--no-mv")) { g_no_mv = true; }
    if (wcsstr(GetCommandLineW(), L"--mv-shadow")) { g_mv_shadow = true; }
    // --d3d-debug: D3D12 debug layer + validation messages in this log (diagnosis only).
    if (wcsstr(GetCommandLineW(), L"--d3d-debug")) { g_d3d_debug = true; }
    // --mv-verify: prove the codec round trip is bit-exact (3 samples, ~2 s apart).
    if (wcsstr(GetCommandLineW(), L"--mv-verify")) { g_mv_verify = true; }
    // --log-flush: fflush after every line (pre-change behaviour). Useful when watching
    // for a crash, where the last lines before the process dies are the interesting ones.
    if (wcsstr(GetCommandLineW(), L"--log-flush")) { g_log_flush_each = 1; }
    if (wcsstr(GetCommandLineW(), L"--capture-monitor")) { g_capture_monitor = true; }
    // --overlay-monitor N: present on the Nth display instead of the game window's display.
    // Parsed before the game window is found, because the consumer adapter is chosen by
    // "which adapter drives the overlay monitor".
    if (const wchar_t* om = wcsstr(GetCommandLineW(), L"--overlay-monitor ")) {
        const int n = _wtoi(om + 18);
        if (n >= 0) { g_overlay_monitor = n; }
    }
    // --overlay-hidden: keep presenting, never show the window (measurement only).
    if (wcsstr(GetCommandLineW(), L"--overlay-hidden")) { g_overlay_hidden = true; }

    // --pid N: target a process by id (the GUI knows the window's pid).
    if (const wchar_t* pp = wcsstr(GetCommandLineW(), L"--pid ")) {
        const int n = _wtoi(pp + 6);
        if (n > 0) { g_game_pid = static_cast<DWORD>(n); }
    }
    // --rs-pdh-ms N: R 组 GPU 计数器的采样周期（默认 250 ms）。放大它用来二分
    // "host 内存泄漏是否来自 PDH 数组格式化"（2026-11-28 04:50：+1.9 MB/s）。
    if (const wchar_t* rp = wcsstr(GetCommandLineW(), L"--rs-pdh-ms ")) {
        const int n = _wtoi(rp + 12);
        if (n >= 50 && n <= 5000) { g_rs_pdh_ms = static_cast<UINT>(n); }
    }
    // --df-no-interp: 0 插值 + 每 vblank 一张。见 020_state_overlay.inc 里的说明。
    if (wcsstr(GetCommandLineW(), L"--df-no-interp")) { g_df_no_interp = true; }
    // --hwnd H: target this exact window (decimal or 0x...). Most precise.
    if (const wchar_t* hp = wcsstr(GetCommandLineW(), L"--hwnd ")) {
        const wchar_t* p = hp + 7;
        while (*p == L' ') { ++p; }
        const unsigned long long v = wcstoull(p, nullptr, 0);
        if (v != 0) { g_game_hwnd = reinterpret_cast<HWND>(static_cast<UINT_PTR>(v)); }
    }
    // --game <exe>: the process whose window we capture and present over.
    if (const wchar_t* gp = wcsstr(GetCommandLineW(), L"--game ")) {
        const wchar_t* p = gp + 7;
        while (*p == L' ' || *p == L'"') { ++p; }
        const wchar_t* end = p;
        const bool quoted = (*(gp + 7) == L'"');
        while (*end && ((quoted && *end != L'"') || (!quoted && *end != L' '))) { ++end; }
        if (end > p) {
            g_game_exe.assign(p, end);
            // accept "PBZ" as well as "PBZ.exe"
            if (g_game_exe.find(L'.') == std::wstring::npos) { g_game_exe += L".exe"; }
            g_game_exe_set = true;
        }
    }
    // --game-quirks off|log|apply / --list-quirks: the FG-input rows of OptiScaler's
    // per-game table (modules/025_input_quirks.inc).
    if (const wchar_t* gq = wcsstr(GetCommandLineW(), L"--game-quirks ")) {
        const wchar_t* p = gq + 14;
        while (*p == L' ') { ++p; }
        if (wcsncmp(p, L"off", 3) == 0)        { g_input_quirk_mode = QUIRK_OFF; }
        else if (wcsncmp(p, L"apply", 5) == 0) { g_input_quirk_mode = QUIRK_APPLY; }
        else                                   { g_input_quirk_mode = QUIRK_LOG; }
    }
    if (wcsstr(GetCommandLineW(), L"--list-quirks")) { g_list_quirks = true; }
    // --gpu <spec>: which adapter runs XeSS-FG. Default is "the one that drives the
    // game window's monitor", which is also the only one the overlay can present on.
    //   --gpu 0 / 1                          adapter index (EnumAdapters1 order)
    //   --gpu nv / amd / intel               vendor alias
    //   --gpu 10de / 1002 / 8086 / 0x10de    vendor id
    //   --gpu luid:1:2A3B                    exact LUID
    //   --gpu 6750 / 3080                    description substring
    if (const wchar_t* gs = wcsstr(GetCommandLineW(), L"--gpu ")) {
        const wchar_t* p = gs + 6;
        while (*p == L' ') { ++p; }
        const wchar_t* end = p;
        while (*end && *end != L' ') { ++end; }
        if (end > p) { g_gpu_spec.assign(p, end); }
    }
    // --producer-luid HI:LO (hex): the GPU the game renders on, so the pick can avoid
    // it. Protocol v6 publishes this from the add-on; until then it is passed by hand.
    if (const wchar_t* pl = wcsstr(GetCommandLineW(), L"--producer-luid ")) {
        unsigned long long hi = 0, lo = 0;
        if (swscanf_s(pl + 16, L"%llx:%llx", &hi, &lo) == 2) {
            g_producer_luid = (hi << 32) | (lo & 0xFFFFFFFFull);
            g_have_producer = true;
        }
    }
    if (!g_gpu_spec.empty()) {
        logf_("[lock] --gpu %ls: consumer adapter forced by spec\n", g_gpu_spec.c_str());
    }
    if (g_have_producer) {
        logf_("[lock] --producer-luid %08lX:%08lX: the pick will avoid the producer's"
              " GPU\n",
              static_cast<unsigned long>(g_producer_luid >> 32),
              static_cast<unsigned long>(g_producer_luid & 0xFFFFFFFFull));
    }
    if (wcsstr(GetCommandLineW(), L"--xell")) { g_no_xell = false; }
    if (wcsstr(GetCommandLineW(), L"--no-xell")) { g_no_xell = true; }
    if (wcsstr(GetCommandLineW(), L"--fg-jitter-flip")) { g_fg_jitter_flip = true; }
    if (wcsstr(GetCommandLineW(), L"--fg-no-proj")) { g_fg_no_proj = true; }
    if (wcsstr(GetCommandLineW(), L"--fg-use-matrix")) { g_fg_use_matrix = true; }
    if (wcsstr(GetCommandLineW(), L"--fg-proj-rz")) { g_fg_proj_rz = true; }
    if (const wchar_t* fv = wcsstr(GetCommandLineW(), L"--fg-fov ")) {
        const float v = static_cast<float>(_wtof(fv + 9));
        if (v > 20.0f && v < 140.0f) { g_fg_fov_y = v; }
    }
    if (const wchar_t* nz = wcsstr(GetCommandLineW(), L"--fg-zn ")) {
        const float v = static_cast<float>(_wtof(nz + 8));
        if (v > 0.001f && v < 1000.0f) { g_fg_near_z = v; }
    }
    // --fg-far-finite <Z|auto>: replace an infinite far plane with a finite one, which is
    // what OptiScaler feeds UE titles (75000). Off by default (= today's infinite form).
    if (const wchar_t* ff = wcsstr(GetCommandLineW(), L"--fg-far-finite ")) {
        const wchar_t* p = ff + 16;
        if (wcsncmp(p, L"auto", 4) == 0) {
            g_fg_far_finite = 75000.0f;
        } else {
            const float v = static_cast<float>(_wtof(p));
            if (v > 1.0f && v < 1.0e7f) { g_fg_far_finite = v; }
        }
    }
    // --fg-gate N / --fg-gate-up M: MV gate de-bounce (see the globals).
    if (const wchar_t* gt = wcsstr(GetCommandLineW(), L"--fg-gate ")) {
        const int n = _wtoi(gt + 10);
        if (n >= 0 && n <= 60) { g_fg_gate_hold = n; }
    }
    if (const wchar_t* gu = wcsstr(GetCommandLineW(), L"--fg-gate-up ")) {
        const int n = _wtoi(gu + 13);
        if (n >= 1 && n <= 60) { g_fg_gate_up = n; }
    }
    // MFG. --interp N is the number of *interpolated* frames per real frame:
    // 1 = 2x, 2 = 3x, 3 = 4x. 0 (default) = the most the loaded DLL allows, which
    // is what we always did (XEFG_SWAPCHAIN_USE_MAX_SUPPORTED_INTERPOLATED_FRAMES).
    if (const wchar_t* it = wcsstr(GetCommandLineW(), L"--interp ")) {
        const int n = _wtoi(it + 9);
        if (n >= 0 && n <= 7) { g_fg_interp = n; g_fg_interp_set = (n > 0); }
    }
    // --interp-start M: capacity from --interp, first applied count from M (one shot).
    if (const wchar_t* ist = wcsstr(GetCommandLineW(), L"--interp-start ")) {
        const int n = _wtoi(ist + 15);
        if (n >= 1 && n <= 7) { g_fg_interp_start = n; }
    }
    if (const wchar_t* fl = wcsstr(GetCommandLineW(), L"--fg-lib ")) {
        const wchar_t* p = fl + 9;
        while (*p == L' ' || *p == L'"') { ++p; }
        const wchar_t* end = p;
        bool quoted = (*(fl + 9) == L'"');
        while (*end && ((quoted && *end != L'"') || (!quoted && *end != L' '))) { ++end; }
        if (end > p) { g_fg_lib.assign(p, static_cast<size_t>(end - p)); }
    }
    if (wcsstr(GetCommandLineW(), L"--fg-probe")) { g_fg_probe = true; }
    if (wcsstr(GetCommandLineW(), L"--unlock-mfg")) { g_unlock_mfg = true; }
    // MFG model route: auto (default) tries the ported model and falls back to
    // the 2x-model unlock, exactly like MFG-Unlocker's PreparePort().
    if (wcsstr(GetCommandLineW(), L"--mfg-replace-all")) { g_mfg_replace_all = true; }
    if (wcsstr(GetCommandLineW(), L"--mfg-model=port")) { g_mfg_model = 1; }
    else if (wcsstr(GetCommandLineW(), L"--mfg-model=keep2x")) { g_mfg_model = 2; }
    // XeFG tuning (see the globals above).
    if (const wchar_t* rt = wcsstr(GetCommandLineW(), L"--fg-rt ")) {
        if (wcsncmp(rt + 8, L"0", 1) == 0) { g_fg_rt_zero = true; }
    }
    if (wcsstr(GetCommandLineW(), L"--fg-rt-producer") != nullptr) {
        g_fg_rt_producer = true;
        logf_("[lock] --fg-rt-producer: frameRenderTime = the game's own present interval"
              " (A/B; default is our capture cadence)\n");
    }
    if (wcsstr(GetCommandLineW(), L"--fg-ui none")) { g_fg_ui_none = true; }
    // B mode 4 (UI stream + unblend) is not accepted yet: OFF by default, no user-facing
    // switch. These two flags are internal A/B only and are deliberately undocumented
    // (not in the UI, not in fakerFG.ini, not in the release notes).
    if (wcsstr(GetCommandLineW(), L"--ui-unblend")) { g_ui_unblend = true; }
    if (wcsstr(GetCommandLineW(), L"--no-ui-unblend")) { g_ui_unblend = false; }
    // v29: stream-3 source. `--ui-source` also enables the unblend path (there is no
    // reason to select a source and then leave the pass off).
    if (wcsstr(GetCommandLineW(), L"--ui-source game")) {
        g_ui_source_mode = 1; g_ui_unblend = true;
    } else if (wcsstr(GetCommandLineW(), L"--ui-source hudless")) {
        g_ui_source_mode = 2; g_ui_unblend = true;
    } else if (wcsstr(GetCommandLineW(), L"--ui-source off")) {
        g_ui_source_mode = 3; g_ui_unblend = false;
    } else if (wcsstr(GetCommandLineW(), L"--ui-source auto")) {
        g_ui_source_mode = 0; g_ui_unblend = true;
    }
    if (const wchar_t* ust = wcsstr(GetCommandLineW(), L"--ui-synth-threshold ")) {
        const long v = wcstol(ust + 21, nullptr, 10);
        if (v >= 0 && v <= 255) {
            g_ui_synth_threshold = static_cast<float>(v) / 255.0f;
        }
    }
    // P3: composition mode. 0/1 = mode 5 whenever the UI is full-res (all sources);
    // 2 = force mode 4. Default is 0.
    if (wcsstr(GetCommandLineW(), L"--ui-mode5-auto")) { g_ui_mode5 = 0; }
    else if (wcsstr(GetCommandLineW(), L"--no-ui-mode5")) { g_ui_mode5 = 2; }
    else if (wcsstr(GetCommandLineW(), L"--ui-mode5 ")) { g_ui_mode5 = 1; }
    // 2026-11-25: the hard edge (5x5 max dilation) won the A/B against the 7x7 box feather
    // on small moving UI (the box's weight changes in 1/49 steps as the UI slides), so it is
    // the default now. --ui-patch-box-feather restores the old behaviour.
    g_ui_patch_hard_edge = true;
    if (wcsstr(GetCommandLineW(), L"--ui-patch-box-feather")) {
        g_ui_patch_hard_edge = false;
        logf_("[lock] ui-patch: 7x7 box feather (old path)\n");
    }
    if (wcsstr(GetCommandLineW(), L"--ui-patch-hard-edge")) {
        g_ui_patch_hard_edge = true;
        logf_("[lock] ui-patch: hard edge (5x5 max dilation, no box feather)\n");
    }
    // --ui-lut-decay N: keep N% of the H->P histogram per frame (0 = clear every frame).
    if (const wchar_t* ld = wcsstr(GetCommandLineW(), L"--ui-lut-decay ")) {
        const int n = _wtoi(ld + 15);
        if (n >= 0 && n <= 99) { g_ui_lut_decay = static_cast<UINT>(n); }
        logf_("[lock] ui-patch: LUT histogram decay %u%%/frame (%s)\n", g_ui_lut_decay,
              g_ui_lut_decay == 0 ? "cleared every frame (old)"
                                  : "exponential average (stable LUT)");
    }
    // --ui-lut-stride N: sample every Nth clean pixel when building the LUT (4 = old).
    if (const wchar_t* ls = wcsstr(GetCommandLineW(), L"--ui-lut-stride ")) {
        const int n = _wtoi(ls + 15);
        if (n >= 1 && n <= 32) { g_ui_lut_stride = static_cast<UINT>(n); }
        logf_("[lock] ui-patch: LUT sample stride %u (%s)\n", g_ui_lut_stride,
              g_ui_lut_stride == 4 ? "default" : "sparser, relies on the decay");
    }
    if (g_ui_unblend) {
        // `--streams=mv,depth` replaces the request mask, so the UI bit has to be added
        // explicitly - otherwise the producer never copies stream 3 (log: streams -> ...
        // ui=0) and the unblend pass has nothing to read even with UiStream=1.
        // v34: the support patch travels on stream 4, so request it as well. It is
        // harmless when the producer is in legacy mode (UiPatch=0).
        g_stream_mask |= mgpu::kRequestUi | mgpu::kRequestHudless;
        const char* src = (g_ui_source_mode == 1) ? "game"
                        : (g_ui_source_mode == 2) ? "hudless"
                        : (g_ui_source_mode == 3) ? "off" : "auto";
        logf_("[lock] ui path: unblend=1 source=%s synth_threshold=%.3f (stream request"
              " adds ui)\n", src, static_cast<double>(g_ui_synth_threshold));
    }
    // v32: clean HUDless stream (stream 4). This is independent of the UI stream: with UI
    // off it tags HUDless only (mode 4); with UI on it tags both (mode 5).
    if (wcsstr(GetCommandLineW(), L"--hudless-stream")) {
        g_hudless_stream = true;
        g_stream_mask |= mgpu::kRequestHudless;
        logf_("[lock] hudless path: clean stream 4 requested\n");
    }
    if (const wchar_t* sc = wcsstr(GetCommandLineW(), L"--fg-scene ")) {
        const float v = static_cast<float>(_wtof(sc + 11));
        if (v > 0.0f && v <= 10.0f) { g_fg_scene = v; }
    }
    if (wcsstr(GetCommandLineW(), L"--fg-depth-inv")) { g_fg_depth_inv = true; }
    // --fg-jittered-mv / --fg-no-jittered-mv: XEFG_SWAPCHAIN_INIT_FLAG_JITTERED_MV ("remove
    // jitter from input velocity"). The add-on publishes the game's own DLSS MVJittered
    // declaration, so normally this turns itself on; these two force it for an A/B run.
    if (wcsstr(GetCommandLineW(), L"--fg-jittered-mv")) {
        g_fg_jittered_mv = true;
        g_fg_jittered_mv_forced = true;
    }
    if (wcsstr(GetCommandLineW(), L"--fg-no-jittered-mv")) {
        g_fg_jittered_mv = false;
        g_fg_jittered_mv_forced = true;
    }
    // --fg-mv-scale raw|px|<float>: see the globals above.
    if (const wchar_t* mvs = wcsstr(GetCommandLineW(), L"--fg-mv-scale ")) {
        const wchar_t* p = mvs + 14;
        while (*p == L' ') { ++p; }
        if (wcsncmp(p, L"px", 2) == 0) {
            g_fg_mv_scale_mode = 1;
        } else if (wcsncmp(p, L"raw", 3) == 0) {
            g_fg_mv_scale_mode = 0;
        } else {
            const float v = static_cast<float>(_wtof(p));
            if (v > 0.0f && v < 100000.0f) {
                g_fg_mv_scale_mode = 2;
                g_fg_mv_scale_force = v;
            }
        }
    }
    // --probe-colour N: log whether the captured colour is black every N frames.
    if (const wchar_t* pcx = wcsstr(GetCommandLineW(), L"--probe-colour ")) {
        const int n = _wtoi(pcx + 15);
        if (n > 0) { g_probe_colour = n; }
    }
    // --jbuf N: our own jitter buffer (see the comment next to g_jbuf).
    if (const wchar_t* jb = wcsstr(GetCommandLineW(), L"--jbuf ")) {
        const int n = _wtoi(jb + 7);
        if (n >= 0 && n <= 3) { g_jbuf = n; }
    }
    // --slack N: see the comment next to g_slack.
    if (const wchar_t* sl = wcsstr(GetCommandLineW(), L"--slack ")) {
        const int n = _wtoi(sl + 8);
        if (n >= 0 && n <= 3) { g_slack = static_cast<UINT>(n); }
    }
    if (wcsstr(GetCommandLineW(), L"--slack-auto")) {
        g_slack_auto = true;
        logf_("[lock] --slack-auto: a queued capture is held (instead of dropped) whenever"
              " the producer published new content since we consumed the last one - targeted at"
              " the occasional 'drop 1' in --interp-cadence runs, without --slack 1's constant"
              " +1 interval. Per-window counts: 'slack-auto: N held back / M still dropped'\n");
    }
    if (wcsstr(GetCommandLineW(), L"--tearing")) { g_tearing = true; }
    if (wcsstr(GetCommandLineW(), L"--overlay-layered")) { g_overlay_layered = true; }
    if (wcsstr(GetCommandLineW(), L"--relay-input")) { g_relay_input = true; }
    if (wcsstr(GetCommandLineW(), L"--no-osd")) { g_no_osd = true; }
    // --cpu-low: the bridge is a consumer; when the game's render thread is the limiter,
    // competing with it for CPU shows up as input jitter (arr 2/3/4) long before it shows
    // in any GPU counter. Below-normal still gets scheduled; it just yields first.
    if (wcsstr(GetCommandLineW(), L"--cpu-low")) {
        SetPriorityClass(GetCurrentProcess(), BELOW_NORMAL_PRIORITY_CLASS);
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        logf_("[lock] --cpu-low: bridge process below normal, main thread below normal"
              " (does not touch the game/producer process)\n");
    }
    if (const wchar_t* el = wcsstr(GetCommandLineW(), L"--exit-on-focus-loss ")) {
        const int n = _wtoi(el + 22);
        if (n >= 0 && n <= 3600) { g_exit_after_s = static_cast<UINT>(n); }
    }
    if (const wchar_t* dl = wcsstr(GetCommandLineW(), L"--depth-lag ")) {
        const int n = _wtoi(dl + 12);
        if (n >= 0 && n < static_cast<int>(mgpu::kMaxSlots)) { g_depth_lag = n; }
    }
    if (wcsstr(GetCommandLineW(), L"--fg-jitter-zero")) {
        g_fg_jitter_zero = true;
        logf_("[lock] --fg-jitter-zero: passing jitter = 0. Our colour is the post-upscaler"
              " image (the jitter is already resolved), so this is the A/B control for"
              " 'is XeFG shifting its history by a jitter that is no longer there?'\n");
    }
    if (wcsstr(GetCommandLineW(), L"--fg-debug-tag-interp")) { g_fg_tag_interp = true; }
    if (wcsstr(GetCommandLineW(), L"--fg-debug-only-interp")) { g_fg_only_interp = true; }
    if (wcsstr(GetCommandLineW(), L"--fg-debug-fail-black")) { g_fg_fail_black = true; }
    // --version: print the product and wire versions, then exit. Useful for support
    // ("which build is this?") and for the release check script.
    if (wcsstr(GetCommandLineW(), L"--version")) {
        printf("dynamic_frame %s (shared protocol v%u)\n",
               DYNAMIC_FRAME_VERSION_STRING, mgpu::kSharedVersion);
        return 0;
    }
    // --list-modes: print the refresh rates this output supports and the exact input
    // rate for every output multiplier, then exit. No game or shared memory needed.
    if (wcsstr(GetCommandLineW(), L"--list-modes")) { return list_display_modes(); }
    // --fg-rt-mode ema|raw|median|quant: which estimate of the input frame time goes
    // into frameRenderTime (XeFG's presentation-pacing sanity check).
    if (const wchar_t* rm = wcsstr(GetCommandLineW(), L"--fg-rt-mode ")) {
        const wchar_t* p = rm + 13;
        while (*p == L' ') { ++p; }
        if (wcsncmp(p, L"raw", 3) == 0)         { g_fg_rt_mode = kFgRtRaw; }
        else if (wcsncmp(p, L"median", 6) == 0) { g_fg_rt_mode = kFgRtMedian; }
        else if (wcsncmp(p, L"auto", 4) == 0)   { g_fg_rt_mode = kFgRtAuto; }
        else if (wcsncmp(p, L"quant", 5) == 0)  { g_fg_rt_mode = kFgRtQuant; }
        else                                    { g_fg_rt_mode = kFgRtEma; }
    }
    // --fg-rt-spike 0|1: absorb single-frame input spikes by reporting the real interval to
    // XeFG for that frame (default on; --fg-rt-spike 0 disables it for A/B).
    if (const wchar_t* sp = wcsstr(GetCommandLineW(), L"--fg-rt-spike ")) {
        g_fg_rt_spike = (_wtoi(sp + 14) != 0);
    }
    // --cadence-smooth N: EMA window (frames) for the interval that drives the cadence math.
    if (const wchar_t* cs = wcsstr(GetCommandLineW(), L"--cadence-smooth ")) {
        const int n = _wtoi(cs + 17);
        if (n >= 1 && n <= 240) { g_cad_smooth = n; }
    }
    // --cadence-hold N: frames to hold the interpolated count (0/1 = change every frame).
    if (const wchar_t* ch = wcsstr(GetCommandLineW(), L"--cadence-hold ")) {
        const int n = _wtoi(ch + 15);
        if (n >= 0 && n <= 240) { g_cad_hold_frames = n; }
    }
    // --fg-cad-rt 0|1: see fg_render_time_ms(). Default 1 (batch-derived frameRenderTime).
    if (const wchar_t* cr = wcsstr(GetCommandLineW(), L"--fg-cad-rt ")) {
        g_fg_cad_rt = (_wtoi(cr + 12) != 0);
    }
    // --fg-out-hz N: cap the output frame rate (only with --interp-cadence). 0 = panel.
    if (const wchar_t* oh = wcsstr(GetCommandLineW(), L"--fg-out-hz ")) {
        const int n = _wtoi(oh + 12);
        if (n >= 5 && n <= 1000) { g_fg_out_hz = n; }
    }
    // --interp-auto [floor|round]: pick the interpolation count from the measured
    // input cadence so the output stays on whole vblanks (dynamic frame times).
    if (wcsstr(GetCommandLineW(), L"--interp-auto")) {
        g_interp_auto = true;
        if (const wchar_t* ia = wcsstr(GetCommandLineW(), L"--interp-auto ")) {
            const wchar_t* p = ia + 14;
            while (*p == L' ') { ++p; }
            g_interp_auto_round = (wcsncmp(p, L"round", 5) == 0);
        }
    }
    // --interp-cadence: variable-rate generation - pick the multiplier per real frame
    // from the elapsed vblanks so the output keeps one frame per vblank (no lock, no VRR).
    if (wcsstr(GetCommandLineW(), L"--interp-cadence")) { g_interp_cadence = true; }
    // --dyn-mfg: OptiScaler-style Dynamic MFG (auto 1x..6x to hit a presented-fps target).
    if (wcsstr(GetCommandLineW(), L"--dyn-mfg")) { g_dyn_mfg = true; }
    if (const wchar_t* ft = wcsstr(GetCommandLineW(), L"--fg-target ")) {
        const double v = _wtof(ft + 12);
        if (v >= 10.0 && v <= 1000.0) { g_dyn_target = v; }
    }
    if (const wchar_t* dh = wcsstr(GetCommandLineW(), L"--fg-round ")) {
        const int n = _wtoi(dh + 11);
        if (n >= 0 && n <= 2) { g_dyn_rounding = n; }   // 0 at most, 1 nearest, 2 at least
    }
    if (wcsstr(GetCommandLineW(), L"--fg-allow-1x off")) { g_dyn_allow1x = false; }
    // --lock N: enforce the input rate at N fps by dropping captured frames.
    if (const wchar_t* lk = wcsstr(GetCommandLineW(), L"--lock ")) {
        const double v = _wtof(lk + 7);
        if (v >= 5.0 && v <= 1000.0) { g_lock_fps = v; }
    }
    // --lock-auto: solve (rate, multiplier) so that rate*(interp+1) divides the refresh.
    if (wcsstr(GetCommandLineW(), L"--lock-auto")) { g_lock_auto = true; }
    // v29: slot gate. On by default in --mode: the forwarded input rate is held at
    // refresh/(interp+1) by dropping the surplus *before* any copy, decided on the game's
    // own clock (frames[].frame_qpc_ms). --no-slot-gate restores the old forward-everything
    // behaviour (the panel then has to decimate, which it does not do evenly).
    if (wcsstr(GetCommandLineW(), L"--no-slot-gate")) { g_slot_gate = false; }
    if (wcsstr(GetCommandLineW(), L"--slot-gate")) { g_slot_gate = true; }
    // --mode 2x | 3x | 4x: 固定倍率（输出 = 输入 × N）。旧的 30x4 / 40x3 作为
    // 4x / 3x 的别名保留，老快捷方式/脚本不用改。
    // 注意：不在这里启用 --lock 的丢帧逻辑。WGC 的到达时间有 1-2 ms 抖动，
    // 用 GetTickCount64 做"早到就丢"会周期性丢掉真实帧（输入 30 接受成 20）。
    // 输入锁由游戏侧（RTSS/游戏限制器）完成；这里只固定插帧数。
    if (const wchar_t* md = wcsstr(GetCommandLineW(), L"--mode ")) {
        const wchar_t* p = md + 7;
        while (*p == L' ') { ++p; }
        int mul = 0;
        if (wcsncmp(p, L"30x4", 4) == 0 || wcsncmp(p, L"4x", 2) == 0) {
            mul = 4;
        } else if (wcsncmp(p, L"40x3", 4) == 0 || wcsncmp(p, L"3x", 2) == 0) {
            mul = 3;
        } else if (wcsncmp(p, L"2x", 2) == 0) {
            mul = 2;
        }
        if (mul >= 2 && mul <= 4) {
            g_fg_interp = mul - 1;      // 1 张插值 = 2x，2 张 = 3x，3 张 = 4x
            // MUST be set: --unlock-mfg picks its patch target from this flag, and when it
            // is false it defaults to 3 (4x) and overwrites g_fg_interp. That is exactly
            // why 40x3 used to run 4x: mode set 2, then the patch reset it to 3.
            g_fg_interp_set = true;
            logf_("[lock] mode: fixed %dx (output = input x%d; lock input = panel Hz / %d)\n",
                  mul, mul, mul);
        } else {
            logf_("[lock] mode: unrecognized '%.8ls' - keeping interp=%d\n", p, g_fg_interp);
        }
        // Do NOT force g_interp_cadence off here: --interp-cadence is parsed earlier and
        // the UI's optional low-fps mode must survive --mode. With no such flag it is
        // already false, so the fixed path stays fixed.
        g_dyn_mfg = false;
        g_lock_auto = false;
    }
    // Lock-frame fixed mode: keep the original direct path. The colour jitter buffer
    // trades latency for smoothing and is intentionally not enabled in the lock scenario.
    // --jbuf remains CLI-only for A/B.
    // Echo the cadence knobs before anything can fail, so the log always says which
    // cadence model ran (both default to the old behaviour and stay silent).
    if (g_fg_rt_mode != kFgRtEma) {
        const char* what = (g_fg_rt_mode == kFgRtQuant) ? "median, snapped to whole vblanks"
                          : (g_fg_rt_mode == kFgRtRaw)  ? "the raw last input interval"
                          : (g_fg_rt_mode == kFgRtAuto) ? "max(m vblanks, median), ramped 0.5 ms"
                                                          " per batch (never below m vblanks)"
                                                        : "median of the last 16 input intervals";
        logf_("[lock] --fg-rt-mode %s%s: frameRenderTime = %s (source: the game's own"
              " present clock, frames[].frame_qpc_ms)\n",
              (g_fg_rt_mode == kFgRtAuto) ? "auto" : fg_rt_mode_name(),
              (g_fg_rt_mode == kFgRtAuto) ? " (default)" : "", what);
    }
    if (g_interp_auto) {
        logf_("[lock] --interp-auto (%s): the interpolation count follows the measured"
              " input cadence so the output stays on whole vblanks\n",
              g_interp_auto_round ? "round" : "floor");
    }
    // Cadence + motion vectors are not a good pair on this DLL, and the two are easy to
    // combine by accident (the UI's MV dropdown sits right above the mode split).
    // Per FINAL_CONFIG 5.17 a 3x/4x count is "the 2x model run twice", and the second
    // generated frame reprojects with the same vectors for a different time fraction - the
    // result is self-inconsistent and shows as flicker/ghosting. Cadence makes it worse:
    // it changes the count *between* batches, so the fractions change per frame and XeFG's
    // per-count state is re-entered 20-30 times a second (measured switches/window: 29 raw,
    // 12 with --cadence-smooth). A constant count (fixed mode) does not do this - users
    // report MV fine there, cadence + MV not smooth at all.
    if (g_interp_cadence && (!g_no_mv || g_fg_of)) {
        if (g_fg_of) {
            logf_("[lock] NOTE: --interp-cadence with --fg-of. Optical flow is one more full"
                  " GPU pass on the same card that runs the generation, and cadence already"
                  " keeps it at 84-90%% load - measured 2026-11-09: drops become clearly more"
                  " frequent with it and almost disappear without it. Prefer --no-mv (smoothest)"
                  " or the game's vectors (cheaper, but flickers at 3x/4x - FINAL_CONFIG 5.17)\n");
        } else {
            logf_("[lock] NOTE: --interp-cadence with the game's motion vectors. This DLL's"
                  " 3x/4x path reuses one MV set for several time fractions and cadence changes"
                  " the count between batches, so expect flicker/ghosting that --no-mv does not"
                  " show. --no-mv is the smoothest of the three (FINAL_CONFIG 5.17.1);"
                  " --cadence-hold is measured worse, do not use it\n");
        }
    }
    if (g_lock_auto) {
        logf_("[lock] --lock-auto: solving (input lock, multiplier) so that"
              " input*(interp+1) divides the refresh - no RTSS, no VRR needed\n");
    }
    if (g_dyn_mfg) {
        static const char* roundings[] = { "at most", "nearest", "at least" };
        logf_("[lock] --dyn-mfg: OptiScaler's Dynamic MFG - target %s, rounding %s,"
              " 1X %s; the count follows the measured frame time and the learned cost of"
              " a generated frame\n",
              (g_dyn_target > 0.0) ? "from --fg-target" : "just under the refresh",
              roundings[(g_dyn_rounding < 0 || g_dyn_rounding > 2) ? 1 : g_dyn_rounding],
              g_dyn_allow1x ? "allowed" : "not allowed");
    }
    if (g_lock_fps > 1.0) {
        logf_("[lock] --lock %.2f fps: captured frames that arrive early are dropped so"
              " the forwarded input rate is exactly this\n", g_lock_fps);
    }
    if (g_interp_cadence) {
        logf_("[lock] --interp-cadence: variable-rate generation - the multiplier follows"
              " the vblanks between real frames (output runs at the panel refresh, no lock"
              " needed; the refresh is detected during FG init)\n");
        // The 2026-11-07 "cadence is worse" result (FINAL_CONFIG 9.18) was retracted: it
        // was the arrival-interval bug (GetTickCount64 truncated the 0 ms samples, so the
        // median read 31 ms instead of 25 ms and the count snapped to 4). With the WGC
        // SystemRelativeTime timestamp cadence measured 1.0-1.5% empty vblanks.
        logf_("[lock]   cadence: arrival smoothing %d frame(s), count hold %d,"
              " frameRenderTime %s\n",
              g_cad_smooth, g_cad_hold_frames, g_fg_cad_rt ? "batch*vblank" : "median");
    }
#if MGPU_FG_OF
    if (wcsstr(GetCommandLineW(), L"--fg-of")) { g_fg_of = true; }
    // Any explicit MV switch means manual control; otherwise the vector source is decided
    // per frame from the producer's record (the UI no longer offers the choice).
    if (wcsstr(GetCommandLineW(), L"--no-mv") ||
        wcsstr(GetCommandLineW(), L"--fg-of") ||
        wcsstr(GetCommandLineW(), L"--mv-shadow") ||
        wcsstr(GetCommandLineW(), L"--mv-flip") ||
        wcsstr(GetCommandLineW(), L"--mvscale")) {
        g_mv_auto = false;
    }
    if (wcsstr(GetCommandLineW(), L"--game-mv")) { g_game_mv_forced = true; }
    if (wcsstr(GetCommandLineW(), L"--vrr")) { g_vrr = true; }
    if (wcsstr(GetCommandLineW(), L"--cad-batch-rt")) { g_cad_batch_rt = true; }
    if (const wchar_t* mi = wcsstr(GetCommandLineW(), L"--wgc-minint ")) {
        g_wgc_minint_ms = _wtoi(mi + 13);
        // -1 = leave Windows' default (the start_wgc() branch logs it); 0 = no
        // throttle; N = N ms. Anything below -1 is a typo and means 0.
        if (g_wgc_minint_ms < -1) { g_wgc_minint_ms = 0; }
        if (g_wgc_minint_ms > 100) { g_wgc_minint_ms = 100; }
        logf_("[lock] --wgc-minint %d ms\n", g_wgc_minint_ms);
    }
    if (wcsstr(GetCommandLineW(), L"--no-of-fallback")) { g_of_fallback = false; }
    if (wcsstr(GetCommandLineW(), L"--of-miss-fallback")) { g_of_miss_fallback = true; }
    if (const wchar_t* fc = wcsstr(GetCommandLineW(), L"--fg-colour ")) {
        const wchar_t* p = fc + 12;
        while (*p == L' ') { ++p; }
        if (wcsncmp(p, L"shared", 6) == 0) {
            g_fg_colour_shared = true;
            // The colour arrives already PQ-encoded, so the convert pass must not encode
            // it again (mode 3 in k_conv_hlsl).
            g_colour_mode = 3;
            logf_("[lock] --fg-colour shared: colour comes from the add-on's stream[0]"
                  " (cross-adapter copy), not from WGC; frames are driven by the producer's"
                  " publications\n");
        }
    }
    if (const wchar_t* os_ = wcsstr(GetCommandLineW(), L"--fg-of-sign ")) {
        const double v = _wtof(os_ + 13);
        if (v == 1.0 || v == -1.0) { g_of_sign = static_cast<float>(v); }
    }
    if (const wchar_t* osc = wcsstr(GetCommandLineW(), L"--fg-of-scale ")) {
        const double v = _wtof(osc + 14);
        if (v > 0.0 && v < 1000.0) { g_of_scale = static_cast<float>(v); }
    }
    if (const wchar_t* ou = wcsstr(GetCommandLineW(), L"--fg-of-units ")) {
        const wchar_t* p = ou + 14;
        while (*p == L' ') { ++p; }
        if (wcsncmp(p, L"mvpx", 4) == 0) { g_of_units = 3; }
        else if (wcsncmp(p, L"uv", 2) == 0) { g_of_units = 1; }
        else if (wcsncmp(p, L"ndc", 3) == 0) { g_of_units = 2; }
        else { g_of_units = 0; }             // px
    }
    if (const wchar_t* oc = wcsstr(GetCommandLineW(), L"--fg-of-const ")) {
        double a = 0.0, b = 0.0;
        if (swscanf_s(oc + 14, L"%lf %lf", &a, &b) == 2) {
            g_of_const_x = static_cast<float>(a);
            g_of_const_y = static_cast<float>(b);
            g_of_const_on = true;
        }
    }
    if (const wchar_t* dk = wcsstr(GetCommandLineW(), L"--fg-of-depth-k ")) {
        const double v = _wtof(dk + 15);
        if (v >= 0.0 && v <= 100000.0) { g_of_depth_k = static_cast<float>(v); }
    }
    if (const wchar_t* od = wcsstr(GetCommandLineW(), L"--fg-of-deadzone ")) {
        const double v = _wtof(od + 17);
        if (v >= 0.0 && v <= 64.0) { g_of_deadzone = static_cast<float>(v); }
    }
    if (const wchar_t* og = wcsstr(GetCommandLineW(), L"--fg-of-guide ")) {
        const double v = _wtof(og + 14);
        if (v >= 0.0 && v < 10000.0) { g_of_guide = static_cast<float>(v); }
    }
#else
    // The flow pass is compiled out - say so instead of silently ignoring the switch
    // (a silent no-op is exactly how a dead input wastes a whole experiment round).
    if (wcsstr(GetCommandLineW(), L"--fg-of")) {
        logf_("[lock] --fg-of ignored: not compiled in (MV is a dead input for"
              " libxess_fg 1.3.1; rebuild with /DMGPU_FG_OF=1 to re-test)\n");
    }
#endif
    if (const wchar_t* dp = wcsstr(GetCommandLineW(), L"--dump ")) {
        const int n = _wtoi(dp + 7);
        if (n > 0 && n <= 64) { g_dump_frames = n; }
    }
    if (const wchar_t* da = wcsstr(GetCommandLineW(), L"--dump-after ")) {
        const int n = _wtoi(da + 13);
        if (n >= 0 && n <= 100000) { g_dump_after = n; }
    }
    if (const wchar_t* dd = wcsstr(GetCommandLineW(), L"--dump-dir ")) {
        const wchar_t* p = dd + 11;
        while (*p == L' ' || *p == L'"') { ++p; }
        const wchar_t* end = p;
        const bool quoted = (*(dd + 11) == L'"');
        while (*end && ((quoted && *end != L'"') || (!quoted && *end != L' '))) { ++end; }
        if (end > p) {
            const int len = WideCharToMultiByte(CP_ACP, 0, p, static_cast<int>(end - p),
                                                g_dump_dir, MAX_PATH - 1, nullptr, nullptr);
            if (len > 0) { g_dump_dir[len] = '\0'; }
        }
    }
    if (g_dump_frames > 0) {
        CreateDirectoryA(g_dump_dir, nullptr);
        logf_("[lock] --dump %d frame(s) to %s (colour/depth/MV raw + meta)\n",
              g_dump_frames, g_dump_dir);
        logf_("[lock]   run with real inputs (no --no-mv/--no-depth) or the dump"
              " cannot answer the pairing question\n");
    }
    // --ui-dump: visual reference for the HUDless-derived UI.
    if (const wchar_t* ud = wcsstr(GetCommandLineW(), L"--ui-dump ")) {
        const int n = _wtoi(ud + 10);
        if (n > 0 && n <= 64) { g_ui_dump_frames = n; }
    }
    if (const wchar_t* uda = wcsstr(GetCommandLineW(), L"--ui-dump-after ")) {
        const int n = _wtoi(uda + 16);
        if (n >= 0 && n <= 100000) { g_ui_dump_after = n; }
    }
    if (const wchar_t* udd = wcsstr(GetCommandLineW(), L"--ui-dump-dir ")) {
        const wchar_t* p = udd + 14;
        while (*p == L' ' || *p == L'"') { ++p; }
        const wchar_t* end = p;
        const bool quoted = (*(udd + 14) == L'"');
        while (*end && ((quoted && *end != L'"') || (!quoted && *end != L' '))) { ++end; }
        if (end > p) {
            const int len = WideCharToMultiByte(CP_ACP, 0, p, static_cast<int>(end - p),
                                                g_ui_dump_dir, MAX_PATH - 1, nullptr, nullptr);
            if (len > 0) { g_ui_dump_dir[len] = '\0'; }
        }
    }
    if (g_ui_dump_frames > 0) {
        CreateDirectoryA(g_ui_dump_dir, nullptr);
        logf_("[lock] --ui-dump %d frame(s) after %d -> %s (BMP: rgb/alpha/over)\n",
              g_ui_dump_frames, g_ui_dump_after, g_ui_dump_dir);
    }
    // --tag-dump: the exact three colour inputs XeFG is about to receive.
    if (const wchar_t* td = wcsstr(GetCommandLineW(), L"--tag-dump ")) {
        const int n = _wtoi(td + 11);
        // Full-res colour readbacks are ~33 MB each; 16 frames x 3 streams is already
        // ~1.6 GB, so keep the visual-check window small (5 is the recommended value).
        if (n > 0 && n <= 16) { g_tag_dump_frames = n; }
    }
    if (const wchar_t* tda = wcsstr(GetCommandLineW(), L"--tag-dump-after ")) {
        const int n = _wtoi(tda + 17);
        if (n >= 0 && n <= 100000) { g_tag_dump_after = n; }
    }
    if (const wchar_t* tdd = wcsstr(GetCommandLineW(), L"--tag-dump-dir ")) {
        const wchar_t* p = tdd + 15;
        while (*p == L' ' || *p == L'"') { ++p; }
        const wchar_t* end = p;
        const bool quoted = (*(tdd + 15) == L'"');
        while (*end && ((quoted && *end != L'"') || (!quoted && *end != L' '))) { ++end; }
        if (end > p) {
            const int len = WideCharToMultiByte(CP_ACP, 0, p, static_cast<int>(end - p),
                                                g_tag_dump_dir, MAX_PATH - 1, nullptr, nullptr);
            if (len > 0) { g_tag_dump_dir[len] = '\0'; }
        }
    }
    if (g_tag_dump_frames > 0) {
        CreateDirectoryA(g_tag_dump_dir, nullptr);
        logf_("[lock] --tag-dump %d frame(s) after %d -> %s"
              " (BMP: backbuffer/hudless/ui + meta)\n",
              g_tag_dump_frames, g_tag_dump_after, g_tag_dump_dir);
    }
    if (wcsstr(GetCommandLineW(), L"--no-throttle")) { g_no_throttle = true; }
    if (wcsstr(GetCommandLineW(), L"--no-sparse-unblend")) {
        g_ui_sparse_unblend_on = false;
        logf_("[lock] --no-sparse-unblend: the occupancy shortcut is off - the unblend runs"
              " the plain pass over the whole frame\n");
    }
    if (const wchar_t* rs = wcsstr(GetCommandLineW(), L"--run-sec ")) {
        const int n = _wtoi(rs + 10);
        if (n > 0 && n <= 3600) {
            g_run_sec = static_cast<UINT>(n);
            logf_("[lock] --run-sec %d: the consumer exits by itself after %d s\n", n, n);
        }
    }
    // --input-copy-queue: MV/depth copies on their own COPY queue so they run on the copy
    // engine at the same time as the colour convert draw (see the block next to
    // run_frame_ex()). Off by default: it is the first structural change to the submit
    // order, and its failure mode (XeFG refusing frames because the tags lost their
    // command list) has to be seen in an A/B run before it can be a default.
    if (wcsstr(GetCommandLineW(), L"--input-copy-queue")) {
        g_input_copy_queue = true;
        logf_("[lock] --input-copy-queue: MV/depth copies will use a COPY queue\n");
    }
    // --prefetch-inputs: copy the *next* frame's MV/depth during this frame's Present.
    // Implies --input-copy-queue (it needs the second queue to get the copies off the frame
    // in the first place). Off by default: it changes which frame each slot is read for.
    if (wcsstr(GetCommandLineW(), L"--prefetch-inputs")) {
        g_prefetch_inputs = true;
        g_input_copy_queue = true;
        logf_("[lock] --prefetch-inputs: MV/depth are copied one frame ahead (implies"
              " --input-copy-queue; this is the default)\n");
    }
    if (wcsstr(GetCommandLineW(), L"--no-prefetch-inputs")) {
        g_prefetch_inputs = false;
        g_pf_pub = false;
        g_input_copy_queue = false;
        logf_("[lock] --no-prefetch-inputs: copies run after WGC again (old order)\n");
    }
    if (wcsstr(GetCommandLineW(), L"--no-prefetch-publications")) {
        g_pf_pub = false;
        logf_("[lock] --no-prefetch-publications: one-slot-ahead prefetch instead of the"
              " publication cache\n");
    } else if (wcsstr(GetCommandLineW(), L"--prefetch-publications")) {
        g_pf_pub = true;
        logf_("[lock] --prefetch-publications: every new publication is copied into the"
              " local cache\n");
    }
    if (wcsstr(GetCommandLineW(), L"--pub-fifo")) {
        g_pub_fifo = true;
        g_pf_pub = true;
        logf_("[lock] --pub-fifo: copied publications are consumed in FIFO order (no slot"
              " key, no miss); queue holds at most %u, a reused slot drops its stale entry\n",
              mgpu::kMaxSlots);
    }
#if MGPU_FG_OF
    // Prefetch misses use the flow instead of a fallback copy. The FFX context keeps its
    // own history, so it must be fed every frame; the output is only tagged on a miss.
    // Opt-in: at 4K the flow costs ~2-3 ms on the render card, which alone exceeds the
    // 25 ms budget on this chain. The default miss path is the in-frame copy.
    if (g_of_miss_fallback && g_prefetch_inputs && g_of_fallback && !g_no_mv && !g_no_inputs) {
        g_of_track = true;
        logf_("[lock] of: tracking every frame for prefetch misses (no copy on miss,"
              " opt-in; expect ~2-3 ms at 4K)\n");
    }
#endif
    // --stream-auto: the consumer picks MV/depth StreamPercent per report window from the
    // measured WGC hop (p10) + the copy model, and writes it through protocol v15.
    // --stream-asym: MV stays 1:1, depth is scaled (ini value, or the auto choice). It
    // implies --upsample because XeFG needs the tagged MV/depth pair to be the same size.
    if (wcsstr(GetCommandLineW(), L"--stream-auto")) {
        g_stream_auto = true;
        logf_("[lock] --stream-auto: per-stream StreamPercent is chosen from the measured"
              " WGC age (p10) and the copy model, one step per window\n");
    }
    if (wcsstr(GetCommandLineW(), L"--stream-asym")) {
        g_stream_asym = true;
        logf_("[lock] --stream-asym: MV stays 1:1, depth is scaled; --upsample is implied"
              " (XeFG needs one size for both)\n");
    }
    // --upsample: rebuild MV+depth to the game's render size on this GPU after the
    // cross-adapter copy. Off by default (A/B): it costs one compute pass and changes the
    // tagged resources, so it has to be seen in a real run before it can be a default.
    // docs/design/UPSAMPLE_QUALITY.md. It records into the frame's own list, so the two
    // copy-queue experiments are turned off when it is enabled.
    // --up-target 必须**无条件**解析：`--upsample` 会在运行时被自动打开（MV 与 depth 尺寸
    // 不同时），命令行里通常不会写它。2026-11-28 第五轮 T3 就是因为解析写在这个 if 内部、
    // 而脚本没传 --upsample，导致整组配置与 T1 完全相同（日志里两边都是 3840x2160），
    // "画面更好" 无从归因 —— 这一组当时是无效数据。
    if (wcsstr(GetCommandLineW(), L"--up-target render")) { g_up_target_mode = 1; }
    else if (wcsstr(GetCommandLineW(), L"--up-target output")) { g_up_target_mode = 0; }
    // 无条件打一行：这一组的有效性全押在它上面（第五轮 T3 就是因为看不出它没生效而作废）。
    if (g_up_target_mode != 0) {
        logf_("[lock] --up-target render: joint MV/depth reconstruction targets the game"
              " render size (low-res pair) instead of the capture/output size\n");
    }
    if (wcsstr(GetCommandLineW(), L"--upsample") || g_stream_asym) {
        g_upsample = true;
        if (const wchar_t* uk = wcsstr(GetCommandLineW(), L"--upsample-k ")) {
            const double v = _wtof(uk + 13);
            if (v > 0.0 && v < 1.0e6) { g_upsample_k = static_cast<float>(v); }
        }
        logf_("[lock] --upsample: ON - MV/depth are rebuilt from the stream size to the"
              " %s size on this GPU (depth K=%.0f)\n",
              g_up_target_mode ? "game render" : "capture/output", g_upsample_k);
    }
    if (const wchar_t* wm = wcsstr(GetCommandLineW(), L"--wait-ms ")) {
        const int n = _wtoi(wm + 10);
        if (n >= 0 && n <= 200) { g_wait_ms = static_cast<DWORD>(n); }
    }
    if (const wchar_t* im = wcsstr(GetCommandLineW(), L"--input-ms ")) {
        const double v = _wtof(im + 11);
        if (v >= 1.0 && v <= 200.0) {
            g_input_ms_override = v;
            logf_("[lock] --input-ms %.2f: the pacing model treats the input interval as"
                  " %.2f ms (measured cadence is still reported as game=. This does not"
                  " create GPU time - it only changes the slow/load accounting and what"
                  " frameRenderTime XeFG sees)\n", v, v);
        }
    }
    if (const wchar_t* rp = wcsstr(GetCommandLineW(), L"--report ")) {
        const int n = _wtoi(rp + 9);
        if (n >= 5 && n <= 400) { g_report_every = static_cast<UINT>(n); }
    }
    if (const wchar_t* pc = wcsstr(GetCommandLineW(), L"--pace ")) {
        if (wcsncmp(pc + 7, L"auto", 4) == 0) {
            // Follow the source: pacing below the real arrival rate throws frames away,
            // which is worse than no pacing at all.
            g_pace_auto = true;
            g_pace_ms = 1.0;
        } else {
            const int hz = _wtoi(pc + 7);
            if (hz >= 10 && hz <= 240) { g_pace_ms = 1000.0 / static_cast<double>(hz); }
        }
    }
    // C2: fixed k*vblank presenter prototype (uses the paced path below).
    if (wcsstr(GetCommandLineW(), L"--df-presenter")) { g_df_presenter = true; }
    if (wcsstr(GetCommandLineW(), L"--df-gpu-wait")) { g_df_gpu_wait = true; }
    if (wcsstr(GetCommandLineW(), L"--df-vblank")) { g_df_vblank = true; }
    if (wcsstr(GetCommandLineW(), L"--df-probe")) { g_df_probe = true; }
    if (const wchar_t* pp = wcsstr(GetCommandLineW(), L"--df-probe-period-ms ")) {
        const int ms = _wtoi(pp + 21);
        if (ms >= 2000 && ms <= 300000) { g_df_probe_period_ms = static_cast<UINT>(ms); }
    }
    // 1b（2026-11-28）：校准周期必须在**启动那一刻**就可判定 —— 验收要拿它和日志里
    // probe 的间隔对比，而默认值 30 s 也得可见（否则"改没改生效"没法从数据判断）。
    // 这句放在参数解析处，所以即使游戏没起来（preflight 冒烟）也会打印。
    if (g_df_probe) {
        logf_("[lock] df probe: calibration every %u ms + one extra on intent change;"
              " opens while k>=2 and the credit stays pinned (350 ms each)\n",
              g_df_probe_period_ms);
    }
    // 目标函数讨论（2026-11-28）：k 的裁定策略要显式写在启动日志里，因为
    // "满帧平滑" 与 "原始帧优先" 是两种产品行为，光看 k 值分不出来。
    if (const wchar_t* bm = wcsstr(GetCommandLineW(), L"--df-beat-max ")) {
        const int n = _wtoi(bm + 14);
        if (n >= 1 && n <= 60) { g_df_beat_max = static_cast<UINT>(n); }
    }
    // 阶段 A：深度硬边界（1..8，0 = 关）。写进共享页给生产端。
    if (const wchar_t* kd = wcsstr(GetCommandLineW(), L"--df-kernel-depth ")) {
        const int n = _wtoi(kd + 18);
        if (n >= 1 && n <= 8) { g_df_kernel_depth = static_cast<UINT>(n); }
    }
    // 阶段 B1：允许 k=1（关掉帧生成）。
    if (wcsstr(GetCommandLineW(), L"--df-allow-1x")) { g_df_allow_1x = true; }
    // v3：延迟预算（>0 时 Q_max 由它反解）与画质下限 f_q
    if (const wchar_t* lb = wcsstr(GetCommandLineW(), L"--df-latency-budget-ms ")) {
        const int n = _wtoi(lb + 23);   // "--df-latency-budget-ms " = 23 chars
        if (n >= 8 && n <= 200) { g_df_latency_budget_ms = static_cast<UINT>(n); }
    }
    if (const wchar_t* qf = wcsstr(GetCommandLineW(), L"--df-quality-min ")) {
        const double v = _wtof(qf + 17);   // "--df-quality-min " = 17 chars
        if (v >= 20.0 && v <= 120.0) { g_df_quality_min = v; }
    }
    if (wcsstr(GetCommandLineW(), L"--df-force-1x")) { g_df_allow_1x = true; g_df_force_1x = true; }
    // V4：运动能量直方图（默认开，--no-mv-hist 关；步长可调，越大越省）
    if (wcsstr(GetCommandLineW(), L"--no-mv-hist")) { g_mv_hist_stride = 0; }
    if (const wchar_t* ms2 = wcsstr(GetCommandLineW(), L"--mv-hist-stride ")) {
        const int n = _wtoi(ms2 + 17);
        if (n >= 2 && n <= 64) { g_mv_hist_stride = static_cast<UINT>(n); }
    }
    logf_("[lock] df latency policy: kernel depth=%s, 1x=%s, budget=%s, f_q=%s\n",
          g_df_kernel_depth ? std::to_string(g_df_kernel_depth).c_str() : "off",
          g_df_allow_1x ? "allowed" : "disabled (k>=2 always)",
          g_df_latency_budget_ms ? std::to_string(g_df_latency_budget_ms).c_str() : "off",
          (g_df_quality_min > 0.0) ? std::to_string(g_df_quality_min).c_str() : "off");
    logf_("[lock] df k policy: %s%s\n",
          g_df_beat_max > 0 ? "beat-first" : "smooth-first",
          g_df_beat_max > 0
              ? " (accept up to --df-beat-max repeats/s instead of throttling)"
              : " (k=ceil(R/f), throttle the input to R/k so every vblank has a new frame)");
    if (const wchar_t* qa = wcsstr(GetCommandLineW(), L"--df-queue ")) {
        const int q = _wtoi(qa + 11);
        if (q >= 1 && q <= 2) { g_df_queue = static_cast<UINT>(q); }
    }
    if (const wchar_t* qc = wcsstr(GetCommandLineW(), L"--df-quality-cap ")) {
        const int q = _wtoi(qc + 17);
        if (q >= 2 && q <= 6) { g_df_quality_cap = static_cast<UINT>(q); }
    }
    if (const wchar_t* pl = wcsstr(GetCommandLineW(), L"--pool ")) {
        const int n = _wtoi(pl + 7);
        if (n >= 2 && n <= 8) { g_wgc_pool = static_cast<UINT>(n); }
    }
    if (const wchar_t* lm = wcsstr(GetCommandLineW(), L"--latency ")) {
        const int n = _wtoi(lm + 10);
        if (n >= 1 && n <= 4) { g_max_latency = static_cast<UINT>(n); }
    }
    if (const wchar_t* xm = wcsstr(GetCommandLineW(), L"--xell-mode ")) {
        const int n = _wtoi(xm + 12);
        if (n >= 0 && n <= 1) { g_xell_mode = n; }
    }
    if (const wchar_t* bu = wcsstr(GetCommandLineW(), L"--buffers ")) {
        const int n = _wtoi(bu + 10);
        if (n >= 2 && n <= 4) { g_swap_buffers = static_cast<UINT>(n); }
    }
    if (wcsstr(GetCommandLineW(), L"--sdr")) { g_colour_mode = 2; }
    if (wcsstr(GetCommandLineW(), L"--no-primaries")) { g_colour_mode = 1; }
    if (wcsstr(GetCommandLineW(), L"--half")) { g_half = true; g_out_den = 2; }
    if (wcsstr(GetCommandLineW(), L"--fg")) {
        g_fg_warp = wcsstr(GetCommandLineW(), L"--fg warp") != nullptr;
    }
    if (const wchar_t* mm = wcsstr(GetCommandLineW(), L"--mv-mul ")) {
        g_mv_mul = static_cast<float>(_wtof(mm + 9));
    }
    if (wcsstr(GetCommandLineW(), L"--mv-flip")) { g_mv_sign = -1.0f; }
    if (const wchar_t* wcf = wcsstr(GetCommandLineW(), L"--warp-conf ")) {
        g_warp_conf = static_cast<float>(_wtof(wcf + 12));
        if (g_warp_conf < 0.0f) { g_warp_conf = 0.0f; }
        if (g_warp_conf > 4000.0f) { g_warp_conf = 4000.0f; }
    }
    if (const wchar_t* wsr = wcsstr(GetCommandLineW(), L"--warp-search ")) {
        g_warp_search = static_cast<float>(_wtof(wsr + 14));
        if (g_warp_search < 0.0f) { g_warp_search = 0.0f; }
        if (g_warp_search > 16.0f) { g_warp_search = 16.0f; }
    }
    if (const wchar_t* wcl = wcsstr(GetCommandLineW(), L"--warp-clamp ")) {
        g_warp_clamp = static_cast<float>(_wtof(wcl + 13));
        if (g_warp_clamp < 0.0f) { g_warp_clamp = 0.0f; }
        if (g_warp_clamp > 1.0f) { g_warp_clamp = 1.0f; }
    }
    if (g_fg_warp) {
        // Our interpolator works at the captured size: no scaling anywhere.
        g_out_den = 1;
        g_scale = 0.0f;
        g_no_fg = true;   // XeSS-FG is replaced by the warp pass
    }
    if (const wchar_t* sp = wcsstr(GetCommandLineW(), L"--sharp")) {
        g_sharpen = static_cast<float>(_wtof(sp + 7));
        if (g_sharpen < 0.0f) { g_sharpen = 0.0f; }
        if (g_sharpen > 2.0f) { g_sharpen = 2.0f; }
    }
    // --down N: kernel used by the resize that runs before frame generation.
    if (const wchar_t* dn = wcsstr(GetCommandLineW(), L"--down ")) {
        const int n = _wtoi(dn + 7);
        if (n >= 0 && n <= 3) { g_down = n; }
    }
    if (const wchar_t* sp2 = wcsstr(GetCommandLineW(), L"--scale ")) {
        g_scale = static_cast<float>(_wtof(sp2 + 8));
        if (g_scale < 0.25f) { g_scale = 0.0f; }
        if (g_scale > 1.0f)  { g_scale = 1.0f; }
    }
    if (const wchar_t* d = wcsstr(GetCommandLineW(), L"--den ")) {
        const int n = _wtoi(d + 6);
        if (n >= 1 && n <= 8) { g_out_den = n; }
    }
    // Kernel support per --down mode (in output-pixel units). support 0 keeps the
    // single bilinear tap; the shader stretches whatever support it is given.
    switch (g_down) {
        case 1: g_down_support = 2.0f; break;   // Catmull-Rom      (support 2)
        case 2: g_down_support = 2.0f; break;   // Mitchell B=C=1/3 (support 2)
        case 3: g_down_support = 3.0f; break;   // Lanczos-3        (support 3)
        default: g_down = 0; g_down_support = 0.0f; break;
    }

    // ---- 这一版的固定选择 -------------------------------------------------
    // 颜色永远走 WGC（producer 用 ColourStream=0 不发布颜色）；MV/depth 只用
    // 精确 marker 配对，所以关闭所有"按时间/轮转猜下一个槽"的路径：
    //   --prefetch-inputs / --prefetch-publications / --pub-fifo 都会在颜色到达
    //   之前预先拷贝一个"猜的"槽，锁帧版不需要也不允许这种猜测。
    // StreamPercent 由 producer 的 fakerFG.ini 固定（默认 150），消费者不再自动调。
    // 以上都是强制项：这一版只为固定倍率 2x/3x/4x 服务，A/B 入口在命令行保留但不再生效。
    // 2026-11-21: --fg-colour shared is an explicit A/B now. It was forced off in
    // the locked build because the shipping default is WGC; when the producer
    // publishes ColourStream=1, taking stream[0] avoids WGC's DWM arrival jitter
    // (the 60 Hz input reading that wanders 51..60 on a 4K overlay).
    // g_fg_colour_shared stays false unless the command line asked for it.
    g_pair_frame_key   = false;
    g_prefetch_inputs  = false;
    g_pf_pub           = false;
    g_pub_fifo         = false;
    g_stream_auto      = false;
    g_stream_asym      = false;
    // 锁帧版固定开启：MV/depth 跨卡按 StreamPercent 传输（默认 150），到消费卡后
    // 用 080 模块的联合重建 pass 还原到 frames[].render_w/h（输入画面尺寸）再 tag。
    // 2026-11-21: --no-upsample is an explicit A/B for the ported MFG model. It tags the
    // producer's low-res MV/depth pair directly and lets XeFG do the resampling; model 15/16
    // is much more sensitive to reconstructed motion than the 2x model at screen edges.
    // 2026-11-25: the 1.3.2 default (100/100 + no rebuild) was reverted - the extra depth
    // bandwidth/codec cost did not buy a visible character-edge improvement.
    const bool no_upsample = wcsstr(GetCommandLineW(), L"--no-upsample") != nullptr;
    g_upsample         = !no_upsample;
    if (!g_stream_mask_explicit) {
        g_stream_mask = mgpu::kRequestMv | mgpu::kRequestDepth | mgpu::kRequestUi;
        if (g_fg_colour_shared) { g_stream_mask |= mgpu::kRequestColor; }
    }
    if (g_upsample) {
        logf_("[lock] --upsample: ON by default - MV/depth 150%% transfer, reconstructed to the"
              " %s size before tagging\n",
              g_up_target_mode ? "game render" : "capture/output");
    } else {
        logf_("[lock] --no-upsample: tagging the producer's MV/depth at their stream size"
              " (XeFG resamples internally)\n");
    }
    logf_("[lock] locked cadence: interp=%d (%dx per input), report every %d frames;"
          " slot gate: %s%s\n",
          g_fg_interp, g_fg_interp + 1, 40,
          g_slot_gate ? "on (drops the surplus on the game clock)" : "off",
          (g_lock_fps > 1.0) ? "; --lock also drops early captures" : "");

    logf_("[lock] mode: fg=%s den=%d scale=%.2f buffers=%u pool=%u latency=%u tearing=%d"
          " xell=%s(mode %d) inputs=%s sharp=%.2f colour=%d interp=%d unlock=%d down=%d\n",
          g_fg_warp ? "warp" : (g_no_fg ? "off" : "xess-fg"), g_out_den, g_scale,
          g_swap_buffers, g_wgc_pool, g_max_latency, g_tearing ? 1 : 0,
          g_no_xell ? "no-sleep" : "on", g_xell_mode,
          g_no_inputs ? "off" : "on", g_sharpen, g_colour_mode, g_fg_interp,
          g_unlock_mfg ? 1 : 0, g_down);
    if (g_overlay_monitor >= 0 || g_overlay_hidden) {
        logf_("[lock] overlay: monitor=%s hidden=%d (capture stays %s)\n",
              (g_overlay_monitor >= 0) ? "explicit" : "game window",
              g_overlay_hidden ? 1 : 0,
              g_capture_monitor ? "monitor" : "window");
    }

    if (g_game_hwnd != nullptr || g_game_pid != 0) {
        if (g_game_hwnd != nullptr) {
            logf_("[lock] target window %p (--hwnd)\n", (void*)g_game_hwnd);
            if (!IsWindow(g_game_hwnd)) { g_game_hwnd = nullptr; }
        } else {
            logf_("[lock] target process %lu (--pid)\n", (unsigned long)g_game_pid);
        }
    } else if (g_game_exe_set) {
        logf_("[lock] game process: %ls (--game)\n", g_game_exe.c_str());
    } else {
        logf_("[lock] no --game/--hwnd/--pid: using the foreground window\n");
    }

    {
        static const char* k_down_names[] = { "bilinear (1 tap)",
                                              "catmull-rom (support 2)",
                                              "mitchell B=C=1/3 (support 2)",
                                              "lanczos-3 (support 3)" };
        const int i = (g_down >= 0 && g_down <= 3) ? g_down : 0;
        if (g_down == 0) {
            logf_("[lock] resize filter: %s - add --down 1 (catmull-rom) for a real"
                  " low-pass; --down 2 soft/no ringing, --down 3 sharpest\n", k_down_names[i]);
        } else {
            logf_("[lock] resize filter: %s, taps follow the scale at draw time\n",
                  k_down_names[i]);
        }
    }

    if (g_fg_rt_zero || g_fg_ui_none || g_fg_scene > 0.0f || g_fg_depth_inv ||
        g_fg_jittered_mv_forced || g_fg_gate_hold > 0 || g_fg_gate_up > 1 ||
        g_fg_far_finite != 0.0f) {
        logf_("[lock] XeFG tuning: rt=%s ui=%s scene=%.2f depthInv=%d jitteredMV=%d%s"
              " gate=%d/%d farFinite=%.0f\n",
              g_fg_rt_zero ? "zero" : "input",
              g_fg_ui_none ? "none" : "auto",
              g_fg_scene, g_fg_depth_inv ? 1 : 0, g_fg_jittered_mv ? 1 : 0,
              g_fg_jittered_mv_forced ? (g_fg_jittered_mv ? " (forced ON)" : " (forced OFF)")
                                      : " (automatic: follows the producer's DLSS flag)",
              g_fg_gate_hold, g_fg_gate_up, g_fg_far_finite);
    }
    if (g_slack > 0) {
        logf_("[lock] --slack %u: holding up to %u captured frames, processing the oldest"
              " (adds up to %u input intervals of latency)\n", g_slack, g_slack + 1, g_slack);
        if (g_wgc_pool < g_slack + 2) {
            logf_("[lock]   note: --pool %u is smaller than slack+2; the WGC pool caps how"
                  " much can be held\n", g_wgc_pool);
        }
    }

    // libxess_fg.dll is loaded here rather than through an import library, so the
    // file can be chosen (--fg-lib) and its real version and MFG capability can be
    // reported before anything is initialised.
    //
    // This happens even for --fg warp: that path replaces the interpolator but still
    // presents through XeSS-FG's proxy swap chain, so the DLL is required either way.
    {
        std::string fg_err;
        if (xefg_dyn::Load(g_api, g_fg_lib, &fg_err)) {
            logf_("[lock] libxess_fg: %s\n", narrow_utf8(g_api.path).c_str());
            xefg_swapchain_version_t v{};
            if (g_api.GetVersion && g_api.GetVersion(&v) == XEFG_SWAPCHAIN_RESULT_SUCCESS) {
                logf_("[lock] libxess_fg version %u.%u.%u, SetNumInterpolatedFrames=%s\n",
                      v.major, v.minor, v.patch, g_api.has_mfg() ? "yes" : "NO");
            }
        } else {
            logf_("[lock] libxess_fg.dll NOT loaded: %s\n", fg_err.c_str());
            logf_("[lock]   the proxy swap chain needs it even with --fg warp;"
                  " pick a build with --fg-lib <path>\n");
            if (!g_fg_probe) { return 11; }
        }
    }

    // --unlock-mfg used to be applied right here. It moved after adapter selection
    // (apply_unlock_mfg(), see main()) because the patch must NOT run on an Intel
    // adapter: there the clamp is not in the way and the native MFG model exists, so
    // patching would replace real multi-frame generation with repeated 2x frames
    // (docs/findings/MFG.md 1). The vendor is only known once the consumer adapter is picked.

    if (g_list_quirks) { print_input_quirks(); return 0; }
    apply_input_quirks();

    if (FAILED(RoInitialize(RO_INIT_MULTITHREADED))) {
        logf_("[lock] RoInitialize FAILED\n");
        return 1;
    }
    enable_fine_timer();
    g_t0 = GetTickCount64() / 1000.0;

    // --fg-probe only asks the loaded DLL what it supports, so it needs neither the
    // game nor the shared memory - it can be run on its own to find out whether the
    // community MFG build is really in place. --fg-of-selftest is the same idea for
    // the optical-flow bring-up (only exists when MGPU_FG_OF=1).
#if MGPU_FG_OF
    const bool of_selftest_mode = (wcsstr(GetCommandLineW(), L"--fg-of-selftest") != nullptr);
#else
    const bool of_selftest_mode = false;
#endif
    HWND game_wnd = nullptr;
    if (!g_fg_probe && !of_selftest_mode) {
        if (g_game_hwnd != nullptr && IsWindow(g_game_hwnd)) {
            game_wnd = g_game_hwnd;
        } else if (g_game_pid != 0) {
            game_wnd = find_window_of_pid(g_game_pid);
        } else if (g_game_exe_set) {
            game_wnd = find_game_window(g_game_exe.c_str());
        } else {
            // Nothing was named: take whatever the user is looking at. This is what makes
            // a bare `dynamic_frame.exe` (or a double-clicked recipe) work; the old code fell
            // back to a hard-coded Cyberpunk2077.exe, which only worked on one machine.
            game_wnd = GetForegroundWindow();
            logf_("[lock] target: foreground window %p\n", (void*)game_wnd);
        }
        if (!game_wnd) {
            if (g_game_pid != 0) {
                logf_("[lock] no visible window for pid %lu\n", (unsigned long)g_game_pid);
            } else if (g_game_exe_set) {
                logf_("[lock] game window not found - is %ls running?\n", g_game_exe.c_str());
            } else {
                logf_("[lock] no foreground window - click into the game first,"
                      " or pass --game <exe> / --hwnd <hex>\n");
            }
            return 2;
        }
        logf_("[lock] game window %p\n", (void*)game_wnd);
        g_game_wnd = game_wnd;
        // R 组（渲染卡侧，013_render_side.inc）要用 `pid_<n>_luid_...` 的 PDH 实例名。
        // 在那之前只有 --pid 会写 g_game_pid，走 --game <exe> 时它一直是 0 —— 于是
        // PDH 初始化在 "pid 未就绪" 的静默分支里直接返回，R 组两轮都是空的
        // （2026-11-28 03:49 / 04:07 实测 R12_rs_samples=0）。
        if (g_game_pid == 0) {
            DWORD wpid = 0;
            GetWindowThreadProcessId(game_wnd, &wpid);
            if (wpid != 0) {
                g_game_pid = wpid;
                logf_("[lock] game pid %lu (adopted from the window; R group can use it)\n",
                      static_cast<unsigned long>(g_game_pid));
            }
        }

        // ---- UE detection and the XeFG far-plane rule ----
        // OptiScaler's XeFG output uses 75000 for Unreal's infinite far plane
        // (XeFG_Inputs_Dx12.cpp:464-478). Detect a UE shipping build independently of the
        // MV-source policy below, then apply the finite far plane if nothing explicit was
        // given. The value only replaces an INFINITE far plane (140_frame.inc).
        if (!g_game_is_unreal && g_game_exe_set &&
            wcs_ends_with_ci(g_game_exe.c_str(), L"-Win64-Shipping.exe")) {
            g_game_is_unreal = true;
        }
        if (g_game_is_unreal && g_fg_far_finite == 0.0f) {
            g_fg_far_finite = 75000.0f;
            logf_("[lock] Unreal shipping build - --fg-far-finite 75000 for XeFG"
                  " (OptiScaler's UE rule)\n");
        }

        // ---- MV source policy for Unreal titles ----
        // Measured on 2026-11-10 on this machine: with the game's own motion vectors both
        // Wuchang: Fallen Feathers and Phantom Blade Zero show edge ghosting that survives
        // --fg-jittered-mv, while our optical flow on the same frames is clean (the A/B bats
        // "A - jittered MV" vs "B - optical flow"). So an Unreal shipping build (exe name
        // *-Win64-Shipping.exe) defaults to optical flow; anything else keeps the game's MV,
        // which is free and usually better (docs/ops/USAGE.md 6). Explicit --fg-of / --game-mv
        // always wins.
        if (!g_fg_of && !g_game_mv_forced) {
            DWORD gpid = 0;
            GetWindowThreadProcessId(game_wnd, &gpid);
            wchar_t image[MAX_PATH]{};
            DWORD len = MAX_PATH;
            HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, gpid);
            if (hp != nullptr) {
                if (QueryFullProcessImageNameW(hp, 0, image, &len)) {
                    const wchar_t* bn = wcsrchr(image, L'\\');
                    bn = (bn != nullptr) ? bn + 1 : image;
                    if (wcs_ends_with_ci(bn, L"-Win64-Shipping.exe")) {
                        g_game_is_unreal = true;
                        g_fg_of = true;
                        logf_("[lock] %ls is an Unreal shipping build - using our optical flow"
                              " for the motion vectors (its own MVs ghosted here; override with"
                              " --game-mv)\n", bn);
                    }
                }
                CloseHandle(hp);
            }
        }

        {
            // If the game window itself is topmost, that explains why it covered us.
            const LONG_PTR ex = GetWindowLongPtrW(g_game_wnd, GWL_EXSTYLE);
            RECT gr{};
            GetWindowRect(g_game_wnd, &gr);
            logf_("[lock] game window style=0x%08lX ex=0x%08lX topmost=%d rect=(%ld,%ld)-(%ld,%ld)%s\n",
                  static_cast<unsigned long>(GetWindowLongPtrW(g_game_wnd, GWL_STYLE)),
                  static_cast<unsigned long>(ex), (ex & WS_EX_TOPMOST) ? 1 : 0,
                  gr.left, gr.top, gr.right, gr.bottom,
                  (ex & WS_EX_TOPMOST)
                      ? "   (already topmost: possibly left over from an earlier run,"
                        " cleared on exit)"
                      : "");
        }
    } else {
        logf_("[lock] --fg-probe: no game window needed\n");
    }

    // Protocol v6: if the add-on is already running it publishes the adapter it
    // renders on, so "pick the other GPU" works without --producer-luid. A command
    // line --producer-luid still wins (peek only runs when it was not given).
    if (!g_have_producer && !g_fg_probe) { peek_producer(); }

    // Which GPU runs XeSS-FG. Not "the AMD card" any more: XeFG is cross-vendor and
    // the only hard constraint is that the adapter drives the monitor the overlay
    // sits on (docs/design/VENDOR_COMPAT_PLAN.md M6.1). --gpu forces one; --producer-luid
    // says which card to avoid.
    const AdapterPick pick = find_consumer_adapter(game_wnd);
    if (!pick.adapter) {
        logf_("[lock] no usable consumer adapter (only software adapters, or --gpu"
              " matched nothing)\n");
        logf_("[lock]   choose one explicitly: --gpu <index|nv|amd|intel|"
              "luid:HI:LO|name substring>\n");
        return 3;
    }
    g_consumer_desc   = pick.desc;
    g_consumer_vendor = pick.desc.VendorId;
    g_consumer_adapter = pick.adapter;

    if (!init_devices(pick.adapter.Get())) { return 4; }

    // The vendor is known now, so the MFG patch can run - or deliberately not run on
    // an Intel adapter, where the native MFG model exists (docs/findings/MFG.md 1).
    if (g_unlock_mfg && !apply_unlock_mfg() && !g_fg_probe) { return 13; }

    if (g_fg_probe) { return fg_probe() ? 0 : 12; }
    // --fg-of-selftest: exercise the optical-flow bring-up without the game, so a
    // failure in ffxGetInterfaceDX12/ContextCreate can be diagnosed in one run.
#if MGPU_FG_OF
    if (wcsstr(GetCommandLineW(), L"--fg-of-selftest")) {
        const bool ok = of_selftest();
        logf_("[lock] --fg-of-selftest: %s (%ux%u field)\n", ok ? "OK" : "FAILED", g_of_w, g_of_h);
        return ok ? 0 : 13;
    }
#else
    if (wcsstr(GetCommandLineW(), L"--fg-of-selftest")) {
        logf_("[lock] --fg-of-selftest: not compiled in (MGPU_FG_OF=0)\n");
        return 13;
    }
#endif
    if (!open_shared()) { return 5; }
    // The capture item comes first: its size is the only trustworthy one, and the colour
    // sink / frame pool / FG swap chain all have to be built at that size.
    //
    // WGC refuses a window that is not capturable *yet* - the game is usually still
    // switching to its present mode when the transport appears, and CreateForWindow then
    // answers E_ILLEGAL_METHOD_CALL ("exclusive fullscreen?"). That is a startup race, not
    // a fatal error: retry for up to 10 s and re-resolve the window if the game recreated
    // it, instead of exiting with code 7 (measured 2026-11-21 with protocol v30).
    {
        bool item_ok = create_capture_item(game_wnd);
        for (int attempt = 1; !item_ok && attempt <= 40; ++attempt) {
            Sleep(250);
            if (!IsWindow(game_wnd)) {
                HWND again = (g_game_pid != 0) ? find_window_of_pid(g_game_pid)
                           : (g_game_exe_set ? find_game_window(g_game_exe.c_str()) : nullptr);
                if (again != nullptr && again != game_wnd) {
                    game_wnd = again;
                    logf_("[lock] capture: the game window moved -> %p, retrying\n",
                          (void*)game_wnd);
                }
            }
            item_ok = create_capture_item(game_wnd);
            if (item_ok) {
                logf_("[lock] capture item ready after %d retries\n", attempt);
            }
        }
        if (!item_ok) {
            logf_("[lock] capture item could not be created in 10 s - is the game window"
                  " capturable (not exclusive fullscreen)?\n");
            return 7;
        }
    }
    adopt_capture_size();
    if (!create_colour_sink(g_width, g_height)) { return 6; }
    if (!init_convert()) { return 9; }
    if (!g_fg_colour_shared && !start_wgc()) { return 7; }
    if (g_fg_colour_shared) {
        logf_("[lock] --fg-colour shared: WGC is not started; the producer's stream[0]"
              " carries the colour\n");
    }
    if (g_pace_ms > 1.0 && !g_fg_warp && !g_df_presenter) {
        logf_("[lock] note: --pace pins our Present times, but XeSS-FG already paces"
              " itself from the XeLL markers and blocks ~15 ms inside Present, so the two"
              " serialise (load rises, ticks get missed). Leave --pace off for XeSS-FG.\n");
    }
    if (!init_fg()) { return 8; }
    if (g_fg_warp && (!init_warp() || !init_warp_pso())) { return 10; }

    logf_("\n[lock] running - close the window or press Ctrl+C to stop\n\n");

    // --jbuf helpers: take/return a colour copy from our own pool.
    auto jbuf_take = [](ID3D11Texture2D* src) -> ComPtr<ID3D11Texture2D> {
        if (!g_jbuf_free.empty()) {
            ComPtr<ID3D11Texture2D> t = g_jbuf_free.back();
            g_jbuf_free.pop_back();
            return t;
        }
        D3D11_TEXTURE2D_DESC d{};
        src->GetDesc(&d);
        d.Usage          = D3D11_USAGE_DEFAULT;
        d.BindFlags      = D3D11_BIND_SHADER_RESOURCE;
        d.CPUAccessFlags = 0;
        d.MiscFlags      = 0;
        ComPtr<ID3D11Texture2D> t;
        if (FAILED(g_d3d11->CreateTexture2D(&d, nullptr, &t))) { return nullptr; }
        return t;
    };
    auto jbuf_give_back = [](ComPtr<ID3D11Texture2D>& t) {
        if (!t) { return; }
        if (g_jbuf > 0) { g_jbuf_pending.push_back(t); }   // ours: recycle through the pool
        t.Reset();                                          // WGC frame: let go of it now
    };

    // Frame timing bookkeeping shared by both paths: arrival EMA, jitter extremes and
    // the count of gaps (frames that never reached us at all).
    //
    // The interval comes from the capture frame's SystemRelativeTime, NOT from the wall
    // clock at the moment we dequeued it. That difference is load-bearing:
    //   * the compositor's stamp is the game's own cadence, quantised to vblanks;
    //   * GetTickCount64 has 1 ms resolution, so two frames drained in one loop iteration
    //     land in the same millisecond, the second delta is 0, and arr_push() drops it.
    //     That biased the median upward (31.0 ms for a locked 40 fps input) and made
    //     --fg-rt-mode quant snap frameRenderTime to 4 vblanks instead of 3, so the output
    //     ran at 96.8 fps on a 120 Hz panel and the cadence line said NOT-EXACT.
    // The wall clock is kept only as the fallback for a frame with no usable timestamp.
    auto note_arrival = [](IDirect3D11CaptureFrame* f) {
        const ULONGLONG now = GetTickCount64();
        double dt_arr = 0.0;                  // measured interval, compositor clock first

        ABI::Windows::Foundation::TimeSpan wts{};
        if (SUCCEEDED(f->get_SystemRelativeTime(&wts))) {
            const double ts_ms = static_cast<double>(wts.Duration) / 10000.0;
            g_wgc_ts_ms = ts_ms;
            if (g_arr_prev > 0.0) {
                const double d = ts_ms - g_arr_prev;
                if (d > 0.0 && d < 1000.0) {
                    dt_arr = d;
                    if (d < g_arr_min) { g_arr_min = d; }
                    if (d > g_arr_max) { g_arr_max = d; }
                    if (d > g_arrival_ms_ema * 1.6) { ++g_arr_drops; }
                    ++g_arr_count;
                    // Bucket it in vblanks: 3 = a 40 fps game on a 120 Hz panel.
                    const double vb = refresh_ms();
                    if (vb > 0.5) {
                        int k = static_cast<int>(d / vb + 0.5);
                        if (k < 1) { k = 1; }
                        if (k > 8) { k = 8; }
                        ++g_arr_hist[k];
                    }
                }
            }
            // How old is this frame when it reaches us? That is the WGC/DWM delay the
            // pipeline pays before any of our work starts.
            const double age = qpc_ms() - ts_ms;
            if (age > 0.0 && age < 500.0) {
                g_ms_age = g_ms_age * 0.9 + age * 0.1;
                if (age > g_max_age) { g_max_age = age; }
                age_push(age);          // --stream-auto budget (low percentile)
            }

            g_arr_prev = ts_ms;
        }

        if (dt_arr <= 0.0 && g_last_arrival) {
            const double dw = static_cast<double>(now - g_last_arrival);
            if (dw > 0.0 && dw < 1000.0) { dt_arr = dw; }
        }
        g_last_arrival = now;

        if (dt_arr > 0.0) {
            g_arrival_ms_ema = g_arrival_ms_ema * 0.9 + dt_arr * 0.1;
            arr_push(dt_arr);            // --fg-rt-mode median/quant + --interp-auto
            g_arr_wc_ring[g_arr_wc_i] = dt_arr;
            g_arr_wc_i = (g_arr_wc_i + 1) % kArrRing;
            if (g_arr_wc_n < kArrRing) { ++g_arr_wc_n; }

            // --fg-rt-mode auto: only collect here. The decision itself is taken once per
            // report window (see the report block): a 16-sample median jumps between the
            // quantised values 25.0 / 33.3 while an unlocked rate wobbles, so deciding per
            // frame made the pacer's input flap (measured: 4 flips in 18 s).
            g_arr_slow_ring[g_arr_slow_i] = dt_arr;
            g_arr_slow_i = (g_arr_slow_i + 1) % kArrSlowRing;
            if (g_arr_slow_n < kArrSlowRing) { ++g_arr_slow_n; }
            g_rt_ema_fast = arr_median_ms();          // short median (16 samples)
            // g_rt_ema_slow is only read by the --fg-rt-mode auto decision, which runs once
            // per report window; computing a 64-sample median per frame here was waste.
        }
    };

    auto frame_to_texture = [](IDirect3D11CaptureFrame* f,
                               ComPtr<ID3D11Texture2D>& tex) -> bool {
        ComPtr<IDirect3DSurface> surface;
        f->get_Surface(&surface);
        ComPtr<IDirect3DDxgiInterfaceAccess> access;
        if (FAILED(surface.As(&access))) { return false; }
        return SUCCEEDED(access->GetInterface(IID_PPV_ARGS(&tex)));
    };

    ComPtr<IDirect3D11CaptureFrame> pending;   // newest frame, waiting for its tick
    ComPtr<ID3D11Texture2D> pending_tex;

    // Frames we captured but have not processed yet. Only --slack > 0 lets this
    // hold more than one; every extra frame is an input interval of latency we
    // trade for absorbing a late one (see g_slack).
    std::deque<std::pair<ComPtr<IDirect3D11CaptureFrame>, ComPtr<ID3D11Texture2D>>> slack_q;

    // Escape hatch that does not depend on mgpu_ui.exe. If the UI hangs, lost the
    // hotkey or was closed, Ctrl+Alt+End still tears the overlay down.
    constexpr int kEscapeHotkeyId = 0x4D47;   // 'MG'
    // Ctrl+Alt+1..5 / 0: live stream switches. They write the same request_mask the CLI
    // does, so the producer reacts within one frame - no restart, no re-layout.
    constexpr int kStreamHkBase = 0x4D50;
    const uint32_t hk_bits[5] = { mgpu::kRequestMv, mgpu::kRequestDepth, mgpu::kRequestUi,
                                  mgpu::kRequestColor, mgpu::kRequestRawMv };
    bool stream_hk[6] = {};
    stream_hk[0] = RegisterHotKey(nullptr, kStreamHkBase + 0, MOD_CONTROL | MOD_ALT, '1') != FALSE;
    stream_hk[1] = RegisterHotKey(nullptr, kStreamHkBase + 1, MOD_CONTROL | MOD_ALT, '2') != FALSE;
    stream_hk[2] = RegisterHotKey(nullptr, kStreamHkBase + 2, MOD_CONTROL | MOD_ALT, '3') != FALSE;
    stream_hk[3] = RegisterHotKey(nullptr, kStreamHkBase + 3, MOD_CONTROL | MOD_ALT, '4') != FALSE;
    stream_hk[4] = RegisterHotKey(nullptr, kStreamHkBase + 4, MOD_CONTROL | MOD_ALT, '5') != FALSE;
    stream_hk[5] = RegisterHotKey(nullptr, kStreamHkBase + 5, MOD_CONTROL | MOD_ALT, '0') != FALSE;
    logf_("[lock] hotkeys: Ctrl+Alt+1 mv, +2 depth, +3 ui, +4 color, +5 rawmv, +0 all"
          " (reg %d%d%d%d%d%d)\n", stream_hk[0], stream_hk[1], stream_hk[2], stream_hk[3],
          stream_hk[4], stream_hk[5]);

    auto handle_bridge_hotkey = [&](int id) -> bool {
        if (id == kStreamHkBase + 5) {
            const bool idle = (g_stream_mask & (mgpu::kRequestMv | mgpu::kRequestDepth)) == 0;
            apply_stream_mask(idle ? (mgpu::kRequestMv | mgpu::kRequestDepth | mgpu::kRequestMeta)
                                   : mgpu::kRequestMeta,
                              idle ? "hotkey: on" : "hotkey: off");
            return true;
        }
        for (int i = 0; i < 5; ++i) {
            if (id == kStreamHkBase + i) {
                apply_stream_mask(g_stream_mask ^ hk_bits[i], "hotkey");
                return true;
            }
        }
        return false;
    };
    const bool escape_hotkey =
        RegisterHotKey(nullptr, kEscapeHotkeyId, MOD_CONTROL | MOD_ALT, VK_END) != FALSE;
    logf_("[lock] escape hotkey Ctrl+Alt+End registered=%d\n", static_cast<int>(escape_hotkey));



    if (g_fg_colour_shared) {
        // Slot-driven loop: one bridge frame per published producer frame.
        //
        // Why not WGC: the producer publishes exactly one slot per *real* frame (its
        // upscaler/FG declaration cadence), which is the cadence XeSS-FG must interpolate.
        // With the game's own FG cut (FgSuppressNgx=1) the game still presents at 2x and
        // half of those presents carry nothing, so a window capture both mistimes us and
        // samples empty frames. Here the colour arrives through stream[0]
        // (copy_inputs_local), and the producer's publication is the clock.
        const UINT slots = (g_ctl->slots != 0) ? g_ctl->slots : 1;
        UINT64 last_pub = 0;
        logf_("[lock] --fg-colour shared: driving frames from the producer's publications"
              " (%u slots)\n", slots);
        for (;;) {
            MSG msg{};
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                if (msg.message == WM_QUIT) { hard_exit("WM_QUIT (launcher request)"); }
                if (msg.message == WM_HOTKEY && static_cast<int>(msg.wParam) == kEscapeHotkeyId) {
                    UnregisterHotKey(nullptr, kEscapeHotkeyId);
                    hard_exit("escape hotkey Ctrl+Alt+End");
                }
                if (msg.message == WM_HOTKEY &&
                    handle_bridge_hotkey(static_cast<int>(msg.wParam))) { continue; }
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            UINT pick = mgpu::kMaxSlots;
            UINT64 best = last_pub;
            for (UINT s = 0; s < slots; ++s) {
                const uint64_t pub = g_ctl->frames[s].published;
                if (pub > best) { best = pub; pick = s; }
            }
            if (pick >= mgpu::kMaxSlots) {
                // Nothing to do: say WHY once every ~2 s instead of spinning silently, which
                // is what made "no OSD" look like a crash (2026-11-11).
                static int idle = 0;
                if (++idle == 2000) {
                    idle = 0;
                    logf_("[lock] waiting for a publication: published=[%llu %llu %llu %llu]"
                          " last=%llu magic=0x%X last_pub=%llu\n",
                          (unsigned long long)g_ctl->frames[0].published,
                          (unsigned long long)g_ctl->frames[1].published,
                          (unsigned long long)g_ctl->frames[2].published,
                          (unsigned long long)g_ctl->frames[3].published,
                          (unsigned long long)g_ctl->frame_published, g_ctl->magic,
                          (unsigned long long)last_pub);
                }
                Sleep(1);
                keep_game_focus();
                continue;
            }
            g_mv_slot = pick;
            last_pub = best;
            run_frame(nullptr);
            assert_topmost();
        }
    }

    // C2.1 post-pair ready queue. Capture-side pairing is done before the frame is
    // queued, so a queued frame can be dropped/aged without losing its identity.
    struct DfReadyFrame {
        ComPtr<IDirect3D11CaptureFrame> frame;
        ComPtr<ID3D11Texture2D>         tex;
        LockPairResult                   lp{};
        bool                             has_pair = false;
    };
    static std::deque<DfReadyFrame> g_df_ready;
    static double g_df_next_tick = 0.0;
    static double g_df_last_present_ms = 0.0;   // v3.6/A6：上一次 Present 的锚点（QPC 毫秒）
    static double g_df_wake_ms = 0.0;           // v3.10/A19a：本拍等待结束的时刻

    // C4: slow C-target controller. One decision per second. Two rules learned from
    // the 2026-11-27 runs:
    //
    //  1) STEP UP only when the CURRENT k is >5% short of C (`f*cur < C*0.95`).
    //     The old rule compared f against C/cur*0.97, but the credit throttle holds the
    //     input at exactly C/cur, where a 1 ms game-clock quantum (25 vs 26 ms) reads as
    //     40 vs 38.5 fps and tripped a step to k+1. Measured: every band (30/35/45/60)
    //     ended at k=4 because of this, i.e. a 25% input-rate cut for a ~4% output gain.
    //
    //  2) Do not trust the first ~3 s: the consumer is still warming up (first XeFG
    //     dispatch, shader compile) and the credit wait is slamming the title
    //     (measured pending=14, 11 timeouts, input 30 ms at the first decision).
    //     Also skip a decision while the backlog is still above the target.
    auto df_control_tick = [&]() {
        if (g_ctl == nullptr || !g_df_presenter) { return; }
        // v3.8/A10：`--dyn-mfg` 用的是另一套控制器（OptiScaler 的状态机移植版），
        // 它按帧改 interp，和 C4 共用同一个 k 会互相打架（credit 速率与生成张数不一致）。
        // 两者同时出现时以 --dyn-mfg 为准，这里直接让路。
        if (g_dyn_mfg) {
            static bool told = false;
            if (!told) { told = true; logf_("[lock] df C-target: disabled (--dyn-mfg owns k)\n"); }
            return;
        }
        // --df-no-interp: the controller must not touch k at all (fg_set_interp would
        // clamp it back to >= 1 and undo the 1X request).
        if (g_df_no_interp) { return; }
        static ULONGLONG next_ms = 0;
        static UINT last_k = 0;
        static UINT warm_ticks = 0;
        static ULONGLONG probe_until = 0;   // running free-rate window
        static ULONGLONG probe_last = 0;    // last window start
        static UINT pinned = 0;             // consecutive ticks with the credit at target
        static bool probe_result = false;   // a free rate was measured this tick
        static uint64_t probe_pub0 = 0;     // sync->pub_seq when the window opened
        static uint64_t probe_qpc0 = 0;     // QPC ticks when the window opened
        static double probe_f_free = 0.0;   // measured free input rate
        // Fix 2: after a real k change, let the input rate settle before deciding again.
        // 2026-11-28 measured 3 -> 2 -> 3 within 1 s: the next tick still saw the old
        // (backpressure-shaped) median and re-raised k. 3 s covers the 16-sample median
        // plus the credit response.
        static ULONGLONG dwell_until = 0;
        // Fix 3: a recent probe tells us what the input can do without our throttle.
        static ULONGLONG probe_free_ms = 0;
        const ULONGLONG now_ms = GetTickCount64();
        if (next_ms == 0) { next_ms = now_ms + 1000; }
        if (now_ms < next_ms) { return; }
        next_ms = now_ms + 1000;

        const double c_hz = (g_refresh_hz > 0) ? static_cast<double>(g_refresh_hz) : 120.0;
        UINT kmax = (g_fg_interp_max >= 1) ? (g_fg_interp_max + 1) : 2;
        if (g_df_quality_cap >= 2 && g_df_quality_cap < kmax) { kmax = g_df_quality_cap; }
        // A5: the capacity belongs to the provider, not to the CLI. g_fg_interp_max is the
        // loaded DLL's maxSupportedInterpolations (the apply layer already clamps --interp to
        // it), and --unlock-mfg raises the DLL-side value - so kmax follows whichever is
        // real instead of trusting the command line. Say it once, and assert every decision.
        {
            static bool told_cap = false;
            if (!told_cap) {
                told_cap = true;
                logf_("[lock] df cap: provider max=%ux, --interp=%d, --df-quality-cap=%d"
                      " -> kmax=%ux\n", g_fg_interp_max + 1,
                      static_cast<int>(g_fg_interp), static_cast<int>(g_df_quality_cap), kmax);
            }
            if (kmax > g_fg_interp_max + 1) { kmax = g_fg_interp_max + 1; }
            if (kmax < 2) { kmax = 2; }
        }

        auto set_bp = [&](bool on) {
            const uint32_t bit = mgpu::kDfFlagBackpressure;
            if (on) { g_ctl->df_flags |= bit; } else { g_ctl->df_flags &= ~bit; }
            if (df_sync_ok()) {
                if (on) { g_df_sync->flags |= bit; } else { g_df_sync->flags &= ~bit; }
            }
        };

        // ---- C4.1 --df-probe: measure the FREE rate with the credit released ---------
        // The credit holds the input at exactly C/k, so "the game could run faster" is
        // invisible. Every ~8 s, when the credit is clearly pinned and k > 2, release
        // backpressure for 350 ms and let the next decision use the resulting f.
        // 350 ms (was 600): the game runs ~20 fps faster than the consumer drains during
        // the window, so every extra 50 ms pushes the producer further past the colour
        // watermark and turns probe windows into publication skips (2026-11-28: 600 ms
        // produced 17 gaps/1k and 18 hitches in a probe run).
        // v3.8/A11：显示模式变了 -> 旧校准作废（它是按旧 R 测出来的）。
        // 之前它挂在 metrics 窗口里，不开 --df-metrics 就永不重读。
        if (g_df_probe_invalidate) {
            g_df_probe_invalidate = false;
            probe_free_ms = 0;
            probe_f_free = 0.0;
            g_df_probe_free_hz = 0.0;
            logf_("[lock] df probe: invalidated (display mode changed)\n");
        }
        if (probe_until != 0) {
            if (now_ms < probe_until) { return; }      // measuring
            probe_until = 0;
            set_bp(true);
            // The free rate must come from the PUBLICATION counter: the producer stamps
            // every publish whether or not we consume it, while game_median_ms() is built
            // from frames we accepted - and we only accept at our own tick rate, so the
            // median would just repeat the throttled interval.
            const uint64_t dpub = (df_sync_ok() && g_df_sync->pub_seq > probe_pub0)
                                ? (g_df_sync->pub_seq - probe_pub0) : 0;
            const uint32_t dt_us = df_qpc_us_since(probe_qpc0);
            // v3.8/A8：探针是**单点 350 ms 样本**，却要负责 30 s 的决策 —— 它必须过三关：
            //   1) 至少 8 个发布（350 ms @25 fps 应有 ~9 个；2 个就是 5.7 fps 的假数据）
            //   2) 窗口真的被守住（300–500 ms；短了说明 tick 被别的东西拖走）
            //   3) 与上一次相差 >15% 时**不立刻采信**，等下一次相符的样本（连续两次才接受）；
            //      第一次没有参照，总是接受（否则启动要多等一个周期）。
            // 以前只有 `dpub >= 2 && dt_us > 0`：一次着色器编译就能把 f_cap 钉在 5.7 fps 上 45 s。
            const double f_meas = (dt_us > 0 && dpub > 0)
                                      ? static_cast<double>(dpub) * 1e6 / static_cast<double>(dt_us)
                                      : 0.0;
            const bool window_ok = (dpub >= 8) && (dt_us >= 300000u) && (dt_us <= 500000u);
            static double s_probe_pend = 0.0;      // 可疑样本（等一次相符的）
            bool accept = false;
            if (window_ok && f_meas > 1.0) {
                if (probe_f_free <= 0.0) {
                    accept = true;                                  // 第一次：没有参照
                } else if (std::fabs(f_meas - probe_f_free) <= 0.15 * probe_f_free) {
                    accept = true;                                  // 与上次一致（±15%）
                } else if (s_probe_pend > 0.0 &&
                           std::fabs(f_meas - s_probe_pend) <= 0.15 * s_probe_pend) {
                    accept = true;                                  // 连续两次一致 -> 相信新的
                }
                if (!accept) {
                    s_probe_pend = f_meas;
                    // 3 s 后重测（不等到下一个周期）
                    probe_last = (now_ms > g_df_probe_period_ms)
                                     ? (now_ms - g_df_probe_period_ms + 3000) : 0;
                }
            }
            if (accept) {
                probe_f_free = f_meas;
                probe_result = true;
                probe_free_ms = now_ms;
                s_probe_pend = 0.0;
                g_df_probe_free_hz = probe_f_free;   // -> windows.jsonl K_probe_free_hz
            }
            logf_("[lock] df probe: window closed, free=%.2f fps over %u us (%llu pubs)%s\n",
                  accept ? f_meas : probe_f_free, dt_us,
                  static_cast<unsigned long long>(dpub),
                  accept ? "" : (window_ok ? " - suspicious, retrying in 3 s"
                                           : " - rejected (window too short / too few pubs)"));
        }
        // ============ v3.5：换档裁决 = 输出侧（审计 A1 + A2），每 tick 都跑、且在 dwell 之前 ====
        // A1：旧判据问"游戏能不能喂到新 k 的**输入**目标"，而换档真正的失败是**输出没变好**
        //     （多插一张把 GPU 压垮、或降档后游戏喂不动）。这两件事都不改变"游戏能跑多快"，
        //     输入速率对它们不敏感 —— 旧判据在多数情况下还恒真（见 AUDIT A1 的表）。
        // A2：旧裁决写在 dwell 之后，而 dwell = 3 s > 裁决窗 1.5 s → 最早也要 3 s 后的那个
        //     tick，且只取一个瞬时值。现在放在这里：dwell 只挡"新决策"，不挡裁决。
        //
        // 判据只用 DXGI frame statistics（= M10 的那两个数，已用 df_smooth 交叉验证）：
        //   out_hz = present_delta / vblank_delta × R      ← 面板这一秒实际收到多少张
        //   err    = max(0, R − out_hz)
        //   兑现  iff  err_after ≤ max(0.02·R, 0.93·err_before)     // 至少靠近 7%
        // 两类失败都灵：降档后喂不动 → C 掉 → out 掉；升档后 GPU 排不下 → 帧被丢 → out 不升。
        // 统计冻结/不支持时**不裁决**（宁可多保持一次，也不凭坏数据回滚）。
        struct DfPendingChange {
            UINT from_k, to_k;
            ULONGLONG start_ms, end_ms;
            double target_hz;
            double out_before;          // 换档前那一秒的输出率（<0 = 无数据）
            UINT pc0, rc0;              // 换档瞬间的 DXGI 计数
            bool active, has_stats;
        };
        static DfPendingChange s_pending{0, 0, 0, 0, 0.0, 0.0, 0, 0, false, false};
        static UINT      s_revert_to = 0;
        // v3.7/A5：**按档位**的失败记忆。旧版是三个全局量，于是"在 k=4 上失败"会封住任何
        // 别的目标，换限帧（新目标）也照样封 —— 第六轮 T7 的第二段台阶正好踩这条。
        // OptiScaler 的做法是每一档各自记等待与"失败时的 presented"（xefg_dynamic_count.h:57-69），
        // 并且"新目标清空 waits"。这里照做，只是把 presented 换成我们的输出率（A1 的口径）。
        struct DfStep {
            double    out_at_fail;   // 该档失败时的输出 fps（0 = 没有失败记忆）
            ULONGLONG until;         // 这一档封到什么时候
            UINT      backoff_ms;    // 该档当前的退避
        };
        static DfStep   s_steps[8];      // 下标 = to_k（2..kmax）
        static uint32_t s_intent_seen = 0;

        // v3.7/A5：游戏意图（限帧/VSync）一变，所有失败记忆作废 —— 旧的等待与
        // "失败时的输出"对新目标没有意义。
        if (g_df_intent_hz != s_intent_seen) {
            bool had = false;
            for (int i = 0; i < 8; ++i) { had = had || (s_steps[i].out_at_fail > 0.0); }
            s_intent_seen = g_df_intent_hz;
            if (had) {
                logf_("[lock] df judge: intent changed (%u Hz) - clearing all step memories\n",
                      g_df_intent_hz);
            }
            for (int i = 0; i < 8; ++i) { s_steps[i] = DfStep{0.0, 0, 3000}; }
        }
        static UINT      s_opc = 0, s_orc = 0;      // 上一 tick 的 DXGI 计数
        static bool      s_ostats = false;
        double out_hz_now = -1.0;                   // 本 tick 的输出率（横幅给登记处用）

        auto df_judge_tick = [&]() {
            DXGI_FRAME_STATISTICS fs{};
            const bool got = (g_swapchain != nullptr) &&
                             SUCCEEDED(g_swapchain->GetFrameStatistics(&fs));
            if (got && s_ostats && fs.PresentCount >= s_opc && fs.SyncRefreshCount >= s_orc) {
                const UINT dpc = fs.PresentCount - s_opc;
                const UINT drc = fs.SyncRefreshCount - s_orc;
                if (drc >= 30 && dpc <= drc + 2) {     // 窗口够长、且每刷新最多一张
                    out_hz_now = static_cast<double>(dpc) / static_cast<double>(drc) * c_hz;
                }
            }
            if (got) { s_opc = fs.PresentCount; s_orc = fs.SyncRefreshCount; s_ostats = true; }
            else { s_ostats = false; }
            // v3.9/A18：消费卡每**输出帧**的 GPU 时间（含 XeFG 的插值，因为它跑在我们的
            // 进程里，PDH 按 pid 过滤时就含着）。这是 V3 的在线近似：1 Hz 窗口平均。
            g_df_cons_ms_per_out = (out_hz_now > 1.0 && g_rs_cons_busy > 0.0)
                                       ? (1000.0 * g_rs_cons_busy / out_hz_now) : 0.0;

            const bool judge_on = (g_df_state != 3) && !g_df_force_1x;
            if (!judge_on) { s_pending.active = false; return; }
            if (!s_pending.active || now_ms < s_pending.end_ms) { return; }

            double out_after = -1.0;
            if (s_pending.has_stats && got && fs.PresentCount >= s_pending.pc0 &&
                fs.SyncRefreshCount >= s_pending.rc0) {
                const UINT dpc = fs.PresentCount - s_pending.pc0;
                const UINT drc = fs.SyncRefreshCount - s_pending.rc0;
                if (drc >= 30 && dpc <= drc + 2) {
                    out_after = static_cast<double>(dpc) / static_cast<double>(drc) * c_hz;
                }
            }
            if (out_after < 0.0 || s_pending.out_before < 0.0) {
                if (now_ms - s_pending.start_ms < 4000) {
                    s_pending.end_ms = now_ms + 1000;      // 数据还没到：延长一次
                } else {
                    logf_("[lock] df judge: k=%u -> %u not adjudicated (no output data)\n",
                          s_pending.from_k, s_pending.to_k);
                    s_pending.active = false;
                }
                return;
            }
            // 非对称（OptiScaler 的语义）：
            //   升档 k+1：多插的一张必须**赚到缺口的 30%** —— 否则就是白烧 GPU 时间。
            //     只看"靠近了 7%"对升档太松：96→100 只补 4 fps（缺口 24 的 17%）也会被判兑现。
            //   降档 k−1：要求至少靠近 7%（或已经落在 2% 以内），因为它的目的是**补满**面板。
            const double err_before = std::max(0.0, c_hz - s_pending.out_before);
            const double err_after  = std::max(0.0, c_hz - out_after);
            const bool   is_up      = (s_pending.to_k > s_pending.from_k);
            const bool   earned = is_up
                ? (err_before <= 0.02 * c_hz ||
                   (out_after - s_pending.out_before) >= 0.30 * err_before)
                : (err_after <= std::max(0.02 * c_hz, err_before * 0.93));
            if (earned) {
                logf_("[lock] df judge: k=%u -> %u earned it (out %.1f fps, err %.1f -> %.1f)\n",
                      s_pending.from_k, s_pending.to_k, out_after,
                      err_before, err_after);
                DfStep& ok_step = s_steps[s_pending.to_k & 7];
                ok_step.out_at_fail = 0.0;      // 这一档兑现了 -> 清掉它的失败记忆
                ok_step.until = 0;
                ok_step.backoff_ms = 3000;
                s_pending.active = false;
            } else {
                logf_("[lock] df judge: k=%u -> %u did not earn it (out %.1f fps, err %.1f ->"
                      " %.1f, target %.1f) - reverting, next try in %u ms\n",
                      s_pending.from_k, s_pending.to_k, out_after, err_before,
                      err_after, s_pending.target_hz, s_steps[s_pending.to_k & 7].backoff_ms);
                dm_event("k_revert", "warn", "did_not_earn", out_after, true);
                s_revert_to = s_pending.from_k;
                DfStep& bad_step = s_steps[s_pending.to_k & 7];
                bad_step.out_at_fail = out_after;              // 记"这一档在多少输出上失败"
                bad_step.until = now_ms + bad_step.backoff_ms;  // 只封这一档
                if (bad_step.backoff_ms < 60000) { bad_step.backoff_ms *= 2; }
                s_pending.active = false;
            }
        };
        df_judge_tick();                            // ← 在 warm-up / dwell 之前

        if (++warm_ticks <= 3) { return; }          // consumer warm-up / startup backlog
        // Fix 2: let the input rate settle after a real k change before deciding again.
        if (now_ms < dwell_until) { return; }

        // Credit state from the hot page when available: one cache line instead of a scan.
        uint64_t newest = 0;
        uint64_t presented = g_ctl->df_presented_seq;
        if (df_sync_ok()) {
            newest = g_df_sync->pub_seq;
            presented = g_df_sync->presented_seq;
        } else {
            for (UINT s = 0; s < mgpu::kMaxSlots; ++s) {
                if (g_ctl->frames[s].pub_seq > newest) { newest = g_ctl->frames[s].pub_seq; }
            }
        }
        const uint64_t pending = (newest > presented) ? newest - presented : 0;
        // A backlog gate here used to be `queue + 2`, which deadlocked startup: the credit
        // needs `df_k` (this controller writes it) while the controller refuses to decide
        // until the backlog shrinks - and the backlog only shrinks once the credit runs.
        // Measured 2026-11-28 03:20 (df_09): pending stuck at 10, `df_k` never written,
        // credit disabled, `F_xn` fell to 1.0 and the output to ~40 fps. Only refuse on a
        // grossly abnormal backlog now (the ring is 32 slots).
        if (pending > static_cast<uint64_t>(g_df_queue) + 12) {
            pinned = 0;
            // Make "the controller never decided" visible: without this the only symptom
            // was `df credit ... k=0` buried in a per-window log line.
            static int stuck_ticks = 0;
            if (last_k == 0 && ++stuck_ticks <= 3) {
                logf_("[lock] df C-target: no decision yet (pending=%llu > queue+12=%llu)"
                      " - the credit is running in depth mode\n",
                      static_cast<unsigned long long>(pending),
                      static_cast<unsigned long long>(g_df_queue + 12));
            }
            return;                                  // still draining: f_est is the throttle
        }
        if (pending >= g_df_queue) { ++pinned; } else { pinned = 0; }

        const double med = game_median_ms();
        const double f_est = (med > 0.5) ? 1000.0 / med
                                        : ((g_game_in_ema > 0.5) ? 1000.0 / g_game_in_ema : 0.0);
        if (f_est < 1.0) { return; }

        // v3.2/A16（第六轮 R1 实测）：`cur` 必须反映**实际生效**的 k。
        // FG 关掉时 XeFG 的 g_fg_interp_actual 仍停在最后一档（1），于是 cur 恒为 2、
        // 而决策恒为 k=1 → 每 3 s 一次假的 "2->1" 换档（60 s 里 20 次），
        // 把 K_k_switches、k_switch 事件流和 dwell 全部污染。
        UINT cur = (g_df_no_interp || g_df_fg_off)
                       ? 1u
                       : ((g_fg_interp_actual >= 1) ? (g_fg_interp_actual + 1) : 2u);
        if (cur < 1) { cur = 1; }
        if (cur > kmax) { cur = kmax; }
        UINT k = cur;

        if (probe_result) { probe_result = false; }   // f_free / probe_free_ms already stored

        // P3 (2026-11-28): ONE source of truth for the input rate.
        //
        // The probe is the only measurement taken with the credit released; the 16-sample
        // median is taken from frames WE throttled. Mixing them made our own backpressure
        // look like "the game is slow": at k=3 the credit pins the input to 40 fps, the
        // median of 25/27 ms reads 37-40 fps, and `f*cur < C*0.95` raised k to 4 - after
        // which the next probe said k=3 again. df_18 measured 15 switches in 180 s.
        //
        // So while a probe is fresh k is a pure function of it. The median branch
        // survives only as the fallback without a probe, with a wider deadband (0.90)
        // because a 1 ms game clock quantises 25 ms into a 7.5% rate error.
        //
        // 2026-11-28（清装第 1b 步）：probe 从"每 8 s 无条件"降级为**校准**（默认 30 s，
        // `--df-probe-period-ms`），于是有效期必须跟着周期走：周期 + 15 s。太短会让决策
        // 大部分时间落回被 credit 塑形的中位数（那就是当初 3->4->3 震荡的来源）。
        const ULONGLONG probe_ttl_ms = static_cast<ULONGLONG>(g_df_probe_period_ms) + 15000;
        const bool probe_fresh = (probe_free_ms != 0 && now_ms - probe_free_ms < probe_ttl_ms);
        // ---- A11 / cost guard 的成本口径（2026-11-28 第三次踩到，这次它真的挡了决策）----
        // 必须只算**我们自己的非阻塞开销**：g_ms_work + colour + inputs + fg + xell。
        // g_ms_total 含 Present 内的 XeFG 节拍等待与 credit 等待，而那两个等待存在的理由
        // 就是我们在节流；用它会让健康的 3x 稳态读到 97% 占用（06:17 实测），并在 T6
        // 里真的挡住了 k=2 -> k=3 的爬升（out_cap 113 Hz < 120*0.98）。
        // 真正的判据应当是"每个输出的 GPU 时间"（V3），现在没有，所以宁可让它接近失效，
        // 也不要用一个把等待算进去的数去挡住换档。
        const double c_own_ms = g_ms_work + g_ms_colour + g_ms_inputs + g_ms_fg + g_ms_xell;
        auto own_cost_per_output = [&](UINT kk) -> double {
            return (kk >= 2) ? (c_own_ms / static_cast<double>(kk)) : 0.0;
        };

        // 2026-11-28（第五轮 T6）：`pinned` 把两件事混成一个 —— "队列在目标深度" 与
        // "我们在限流"。T6 实测：限帧从 60 改到 45 之后我们消费得比游戏快（60/s > 45/s），
        // pending 掉到 0–1 → pinned 恒 0 → probe 的 `pinned>=3` 门永远打不开 → 校准再也
        // 不刷新 → 决策落回中位数分支；而那里 `we_limit`（旧口径 pinned>=3）此时为 false、
        // 却被 cost_limited 挡住。正确的"我们在限流"判据是速率比较：游戏能不能产出比我们
        // 的目标更多。有校准就用校准值，没有才退回 depth 代理。
        // 2026-11-28（OptiScaler 参考）：`waitShare` = 我们让游戏等的时间 / 游戏的帧间隔。
        // 数据：A(df_33,k=3,限帧50) 0.49、B(台阶) 0.44（我们在限流）vs C(df_34,限帧25) 0.10
        // （游戏自己是瓶颈）。生产者已经把 EMA 写进共享页（producer.cpp:5234），我们以前没读。
        // 它替代了 `pinned>=3` 那条 —— 而那条正是 T6 卡在 2x 的根因（队列在目标深度 ≠ 我们在限流）。
        const double f_now = 1000.0 / std::max(1.0, input_interval_ms());
        const double wait_share = df_sync_ok()
                                      ? (static_cast<double>(g_df_sync->bp_wait_us_ema) * 1e-6 * f_now)
                                      : -1.0;
        // v3/A3.1（2026-11-28 第二轮审计）：**单一权威 = 状态机**。
        // 以前这里有三个分支（probe 比速率 / wait_share>0.15 / pinned>=3），阈值与 S2 的
        // 0.30–0.10 不一致，而且 `wait_share > 0.0` 这个浮点边界会让一个亚毫秒的令牌
        // 等待把判据从 pinned 切到"0.02 < 0.15"，反过来又放开被自己塑形的中位数。
        // 现在只有一句话：状态机说我们在限流（S2），中位数就不可用。
        auto we_are_the_limiter = [&](UINT /*kk*/) -> bool {
            return g_df_state == 2;
        };

        // ===================== v3 §4：四态状态机 ==================================
        // 同一个测得的速率在不同状态下含义完全不同：
        //   S0 无任何速率（启动/生产者重启）      -> 保持 k，只等校准
        //   S1 FREE        waitShare 低           -> 测得的 f 就是游戏能力
        //   S2 CAPPED_US   waitShare 高           -> 测得的 f 是我们的目标，用 f_free
        //   S3 CAPPED_OUT  低 waitShare + 长期低于目标 -> 外部限帧/V-Sync，只能靠释放探针
        // 滞回：进 S2 用 0.30，出 S2 用 0.10（非对称，避免在边界抖）。
        {
            const bool have_rate = (f_est > 1.0);
            const bool have_probe = (probe_fresh && probe_f_free > 1.0);
            const double target = c_hz / static_cast<double>(std::max<UINT>(2, cur));
            // v3/A3.1：判 S2 不再要求 `have_probe`。waitShare 被引进来的理由就是"不依赖
            // 校准"，而旧条件让它只有在开了 --df-probe 时才生效（默认配置里 S2 永不进入，
            // 我们明明在限流，`df mode:` 却一直报 S1 free）。
            // 阈值取 0.15/0.10（而不是 0.30/0.10）：0.15 是原来 `we_are_the_limiter` 用的
            // "中位数可信度"界线，现在状态机是唯一权威，两者必须是同一个数。实测限流时
            // waitShare = 0.44–0.49、游戏自己瓶颈时 0.10，中间这段没有数据，带宽不是关键。
            const bool limiting = (wait_share >= 0.0) &&
                                  (wait_share > ((g_df_state == 2) ? 0.10 : 0.15));
            int st;
            if (!have_rate && !have_probe) {
                st = 0;
            } else if (limiting) {
                st = 2;
            } else if (have_rate && !have_probe && wait_share >= 0.0 && wait_share < 0.15 &&
                       f_est < 0.95 * target) {
                st = 3;
            } else {
                st = 1;
            }
            if (st != g_df_state) {
                static const char* const kStName[4] = {"S0 unmeasurable", "S1 free",
                                                       "S2 capped-us", "S3 capped-outside"};
                logf_("[lock] df mode: %s -> %s (waitShare=%.2f, f_est=%.1f, probe=%.1f)\n",
                      kStName[g_df_state & 3], kStName[st], wait_share, f_est, probe_f_free);
                dm_event("df_mode", "info", kStName[st], static_cast<double>(st), true);
                if (st == 0) { g_df_s0_ms = now_ms; }
                g_df_state = st;
            }
            static bool told_unmeas = false;      // v3.8/A12：离开 S0 时复位（每个 episode 报一次）
            if (st != 0) { told_unmeas = false; }
            if (g_df_state == 0 && g_df_s0_ms != 0 && now_ms - g_df_s0_ms > 5000) {
                if (!told_unmeas) {
                    told_unmeas = true;
                    logf_("[lock] df mode: no rate for 5 s (probe and median both empty) -"
                          " holding k=%u and waiting for a calibration\n", cur);
                    dm_event("unmeasurable", "warn", "no_rate_5s", 0.0, false);
                }
            }
        }

        // ===================== 决策：闭式三选一（2026-11-28 第 2 步）=================
        // 固定刷新面板上"平滑" = 每个 vblank 都有新帧，即 k·f = C = R，于是 k 只有三选一：
        //     k = ceil(R / f_cap)    f_cap = min(游戏能给的 f_cpu, 渲染卡能给的 1/c_in_p95)
        // 这里不再有死区、单步限幅、探针/中位数两条分支。依据（第五轮真机数据）：
        //   * 单步限幅（DF-INV-6）当初是压 3<->4 震荡的，而那个震荡的根因是拿"被我们
        //     回压塑形的中位数"当 f_cpu；现在 f_cpu 只来自校准，根因没了；
        //   * 死区/驻留只是给错误输入加阻尼。输入正确时它们只拖慢收敛：T6 实测限帧
        //     60->45 之后过了一分多钟才爬回 k=3（还是靠中位数分支偶然放行）。
        // f_cap 未知时**保持当前 k** —— 宁可不动，也不要用我们自己的回压去算 k。
        double f_cap = 0.0;
        const char* f_src = "none";
        if (g_df_state == 0) {
            // S0：没有任何速率可用 -> 保持当前 k（下面 f_cap<=1 分支会跳过求解）
            f_src = "none";
        } else if (probe_fresh && probe_f_free > 1.0) {
            f_cap = probe_f_free;
            f_src = "probe";
        } else if (f_est > 1.0 && !we_are_the_limiter(cur)) {
            // 没有校准、且当前速率不是我们压出来的：中位数可以当 f_cpu 的**下界**
            f_cap = f_est;
            f_src = "median";
        }
        // 渲染卡容量：c_in_p95 · f ≤ 1（R 组 p95 口径；没采到就不参与）
        // v3.2/A15（第六轮实测）：它只能**夹**一个已有的 f_cap，**不能凭空造**一个。
        // 以前 `f_cap <= 0.0 ||` 让它成为兜底来源：启动时 probe 还没有、中位数又被
        // "我们在限流"否掉，于是 f_cap 直接等于渲染卡容量（实测 139–147 fps）→ k 被算成
        // 1/2（低于正确值），再靠裁决 3.4 s 后回滚。渲染卡能收多少输入帧，和游戏能给多少
        // 帧是两个量，后者未知时正确的动作是"保持 k"，不是拿前者顶替。
        if (f_cap > 0.0 && g_df_state != 0 && g_rs_c_in_p95_ms > 0.05) {
            const double gpu_cap = 1000.0 / g_rs_c_in_p95_ms;
            if (gpu_cap < f_cap) {
                f_cap = gpu_cap;
                f_src = "gpu_p95";
            }
        }

        g_df_f_cap_hz = f_cap;
        g_df_f_cap_src = (f_src[0] == 'p') ? 1 : (f_src[0] == 'm') ? 2 : (f_src[0] == 'g') ? 3 : 0;

        // v3/D8：容量两条来源互校。PDH 的 GPU Engine 计数器我们踩过坑（差 1.99x），
        // 差 >20% 时以 probe 为准并打事件 —— 否则一个错误的 GPU 上限会静默绑住决策。
        if (g_rs_c_in_p95_ms > 0.05 && probe_fresh && probe_f_free > 1.0) {
            const double gpu_cap = 1000.0 / g_rs_c_in_p95_ms;
            static bool told_mismatch = false;
            if (std::fabs(gpu_cap - probe_f_free) / probe_f_free > 0.20 && !told_mismatch) {
                told_mismatch = true;
                logf_("[lock] df capacity: PDH says %.1f Hz, probe says %.1f Hz (%.0f%% apart)"
                      " - trusting the probe\n",
                      gpu_cap, probe_f_free,
                      100.0 * std::fabs(gpu_cap - probe_f_free) / probe_f_free);
                dm_event("capacity_mismatch", "warn", "pdh_vs_probe", gpu_cap, true);
            }
        }

        UINT k_new = cur;
        UINT k_closed = cur;        // 无死区的闭式解（诊断用；v3.4/A7）
        UINT k_band = cur;          // 死区给出的档位（A1：只有它算"速率决策"，可裁决）
        bool k_is_revert = false;   // A14：这次变化来自回滚（不是新假设，不登记裁决）
        if (f_cap > 1.0) {
            k_closed = static_cast<UINT>(std::ceil(c_hz / f_cap));
            if (k_closed < 1) { k_closed = 1; }
            // ---- v3.4/A7：k 的死区（第六轮 R3 现场证据）---------------------------
            // 闭式解 `k = ceil(R/f)` 在边界上是**悬崖**：限帧 40 fps 时 R/f = 3.000，
            // probe 在 40.02 ↔ 39.84（差 0.5%）之间抖一下，k 就在 3/4 之间翻（实测 15 s
            // 内 3→4→3）。所以决策不再直接用 k_closed，而是在 k 上做非对称死区：
            //   上调：当前档连 97% 都撑不满   k·f < 0.97R
            //   下调：少一档仍能填满 ≥98%     (k-1)·f ≥ 0.98R
            // 两者之间保持 —— 这就是"别为 1% 换档"。
            // 为什么不是 0.92/0.995（初版取值）：那会在 2↔3 边界留下
            // [0.92R/2, 0.995R/2] = [55.2, 59.7] fps 的"两态都稳"窗口，
            // 58 fps 停 k=2 就是 116/120 = 96.7% 填充（4 repeats/s，正是我们判"差"的 alt）；
            // 而 0.995 的下调门槛又让 39.5 fps 一旦上了 k=4 就回不来。0.97/0.98 把
            // 每个边界的模糊带压到 ~1%，位置落在"填充差 ≤2%、肉眼看不出来"的地方。
            // 决策 tick 是 1 s，所以 OptiScaler 式的 0.3/1 s 驻留在这里自然满足
            // （1 s ≥ 0.3 s），换档后的 3 s dwell 仍照旧。
            UINT kb = (cur >= 2) ? cur : 2;
            if (kb > kmax) { kb = kmax; }
            if (static_cast<double>(kb) * f_cap < c_hz * 0.97) {
                k_new = kb + 1;
            } else if (kb > 2 && static_cast<double>(kb - 1) * f_cap >= c_hz * 0.98) {
                k_new = kb - 1;
            } else {
                k_new = kb;
            }
            // v3.9/A18b：升档的**事前**闸门（A9 缺的那一半）。
            // 消费卡忙时 b 与"每批输出张数"成正比：k→k+1 就是 b·(k+1)/k。
            // 超过 95% 就不要升 —— 升上去只会把 GPU 排满、输出反而掉。
            // 本机实测 b≈0.60，3→4 只到 0.80，所以不会误拦；换弱一点的消费卡就会拦。
            if (k_new > kb && g_rs_cons_busy > 0.0 &&
                g_rs_cons_busy * (static_cast<double>(k_new) / static_cast<double>(kb)) > 0.95) {
                static UINT told_gpu = 0;
                if (told_gpu != k_new) {
                    told_gpu = k_new;
                    logf_("[lock] df gpu: k=%u -> %u refused - consumer card %.0f%% busy"
                          " (would need %.0f%%); staying at %u\n",
                          kb, k_new, g_rs_cons_busy * 100.0,
                          g_rs_cons_busy * 100.0 * k_new / kb, kb);
                }
                k_new = kb;
            }
            // k_closed<=1 是"游戏自己能跑满面板"，仍交给下面 D10 的 1.05R/0.95R 判据；
            // 死区只负责 k>=2 的档位。
            if (k_closed <= 1) { k_new = k_closed; }
            k_band = k_new;             // 记下"速率决策"的结论（A1：后面被约束改掉就不裁决）
            if (k_new < 1) { k_new = 1; }
            // D10：1x 用非对称阈值（进 1.05R、出 0.95R）——否则 f_cap 在 R 附近抖时
            // 会反复 SetEnabled(0/1)，而每次重新启用都会重置 XeFG 的历史（画面明显）。
            if (k_new <= 1) {
                const bool enter_1x = (f_cap >= c_hz * 1.05);
                const bool stay_1x  = (g_df_fg_off && f_cap >= c_hz * 0.95);
                k_new = (g_df_allow_1x && (enter_1x || stay_1x)) ? 1u : 2u;
            }
            // B1（2026-11-28）：k=1 只在 f_cap >= R 时出现 —— 游戏自己能跑满面板，插帧只会
            // 把 130 fps 压到 60 再插 60 张假帧。默认关（`--df-allow-1x` 才打开），因为
            // 切换 FG 状态是架构级动作（SetEnabled 会重置历史，恢复时要一帧）。
            if (k_new == 1 && !g_df_allow_1x) { k_new = 2; }
            if (g_df_force_1x) { k_new = 1; }   // 调试：验证 1x 路径用
            if (k_new > kmax) { k_new = kmax; }
            // ---- v3 约束 ⑤：画质下限 + 降级阶梯（缺陷 D1）--------------------------
            // f = R/k_new 低于 f_q，说明这个场景喂不饱插帧（AMD：<60 输入质量下降、
            // <30 显著伪影）。两条出路，由**运动能量**（V4）选，而不是拍一个常数：
            //   L1 运动小 → 保留 k_new：cadence 仍然 smooth，静止画面里伪影看不出
            //   L2 运动大 → 关掉 FG 走 1x：C = f_cap < R（有节拍），但没有插帧伪影
            // L3（f_cap 连 kmax 都撑不住）由下面的 ceiling 报告负责。
            if (g_df_quality_min > 0.0 &&
                (c_hz / static_cast<double>(k_new)) < g_df_quality_min - 1e-9) {
                uint64_t mv_tot = 0, mv_fast = 0;
                for (int i = 0; i < 8; ++i) { mv_tot += g_dm_mv_hist[i]; }
                for (int i = 5; i < 8; ++i) { mv_fast += g_dm_mv_hist[i]; }
                const bool fast_motion = (mv_tot > 0) &&
                                         (100.0 * static_cast<double>(mv_fast) /
                                              static_cast<double>(mv_tot) > 2.0);
                static int told_ladder = 0;
                if (fast_motion) {
                    k_new = 1;                      // L2
                    if (told_ladder != 2) {
                        told_ladder = 2;
                        logf_("[lock] df ladder: L2 - f=%.1f < f_q=%.1f and motion is high"
                              " (%.1f%% of samples), so FG goes off (1x) instead of"
                              " interpolating low-rate frames\n",
                              c_hz / static_cast<double>(k_new), g_df_quality_min,
                              (mv_tot > 0) ? 100.0 * static_cast<double>(mv_fast) /
                                                 static_cast<double>(mv_tot) : 0.0);
                    }
                } else if (told_ladder != 1) {
                    told_ladder = 1;
                    logf_("[lock] df ladder: L1 - f=%.1f < f_q=%.1f but motion is low, so"
                          " keeping k=%u (cadence wins; artifacts are invisible when still)\n",
                          c_hz / static_cast<double>(k_new), g_df_quality_min, k_new);
                }
            }
            // beat-first（--df-beat-max N>0）：允许 k = floor(R/f)，不节流，代价是每秒
            // (R − k·f) 个 vblank 是重复帧；只有 repeats ≤ N 才接受（DESIGN_OBJECTIVE §5.2）。
            if (g_df_beat_max > 0 && probe_fresh && probe_f_free > 1.0) {
                UINT k_lo = static_cast<UINT>(std::floor(c_hz / probe_f_free));
                if (k_lo < 2) { k_lo = 2; }
                if (k_lo > kmax) { k_lo = kmax; }
                if (k_lo < k_new) {
                    const double repeats = c_hz - static_cast<double>(k_lo) * probe_f_free;
                    if (repeats <= static_cast<double>(g_df_beat_max) + 1e-9) {
                        k_new = k_lo;
                        static UINT told_beat = 0;
                        if (told_beat != k_lo) {
                            told_beat = k_lo;
                            logf_("[lock] df beat: free=%.2f fps, k=%u keeps %.1f content fps"
                                  " and costs %.1f repeats/s (<= %u) - not throttling\n",
                                  probe_f_free, k_lo, k_lo * probe_f_free, repeats,
                                  g_df_beat_max);
                        }
                    }
                }
            }
            // 120 Hz 无解：连 kmax 都撑不住 → 诚实报上限，不假装均匀（§2.5.1）
            if (static_cast<double>(kmax) * f_cap < c_hz * 0.995) {
                static double told_ceiling = -1.0;
                if (std::fabs(told_ceiling - static_cast<double>(kmax) * f_cap) > 0.5) {
                    told_ceiling = static_cast<double>(kmax) * f_cap;
                    logf_("[lock] df cap: %.0f Hz is unreachable here - f_cap=%.2f fps (%s)"
                          " x k=%u = %.1f Hz; keeping k=%u and reporting the ceiling\n",
                          c_hz, f_cap, f_src, kmax, static_cast<double>(kmax) * f_cap, kmax);
                }
            }
            // A11：一个输出就超过一个 vblank 时，没有任何 k 能填满面板（口径已修：只算
            // 我们自己的非阻塞开销，见 own_cost_per_output）
            const double c_out = own_cost_per_output(k_new);
            if (c_out > 0.05 && c_out > refresh_ms()) {
                static double told_a11 = -1.0;
                if (std::fabs(told_a11 - c_out) > 0.2) {
                    told_a11 = c_out;
                    logf_("[lock] df cost: one output costs %.2f ms > %.2f ms vblank - no k"
                          " can fill the panel; keeping k=%u\n",
                          c_out, refresh_ms(), cur);
                }
                k_new = cur;
            }
            // 诊断（2026-11-28）：每 15 s 打一行状态。否则"整场没换档"的组（如 best_config）
            // 在日志里看不到 f_cap 与它的来源，离线无法确认决策依据。
            {
                static ULONGLONG told_state_ms = 0;
                if (told_state_ms == 0 || now_ms - told_state_ms >= 15000) {
                    told_state_ms = now_ms;
                    const double f_run = c_hz / static_cast<double>(k_new);
                    const double l_r = (g_rs_c_in_p95_ms > 0.05)
                                    ? (g_rs_c_in_p95_ms * f_run / 1000.0) : 0.0;
                    logf_("[lock] df state: f_cap=%.2f fps (%s) k=%u%s closed=%u f=%.2f L_r=%.3f"
                          " pending=%llu pinned=%u kd=%u wait=%.2f g1=%.2fms gpu=%.0f%% g2=%.2fms\n",
                          f_cap, f_src, k_new, (k_new == 1 ? " (1x)" : ""), k_closed, f_run, l_r,
                          static_cast<unsigned long long>(pending), pinned,
                          g_df_kernel_depth_eff, wait_share, g_gpu_ours_ms,
                          g_rs_cons_busy * 100.0, g_df_cons_ms_per_out);
                }
            }
            // v3.7/A5：失败记忆期间"输出没变轻"不再重试（回滚已搬到这个 if 外面，见下）
            if (k_new != cur && (s_steps[k_new & 7].out_at_fail > 0.0) &&
                       now_ms < s_steps[k_new & 7].until && out_hz_now >= 0.0 &&
                       out_hz_now < s_steps[k_new & 7].out_at_fail * 1.08) {
                // v3.7/A5：这一档自己失败过，而且**输出没变好**（< 失败时 ×1.08）-> 不重试。
                // 旧版拿 f_cap（输入）×1.08 比，正是 A1 的口径问题；现在两边都是输出。
                static UINT told_block = 0;
                if (told_block != k_new) {
                    told_block = k_new;
                    logf_("[lock] df judge: k=%u blocked - failed at out %.1f fps, now %.1f"
                          " (not lighter), waiting %llu ms\n",
                          k_new, s_steps[k_new & 7].out_at_fail, out_hz_now,
                          static_cast<unsigned long long>(s_steps[k_new & 7].until - now_ms));
                }
                k_new = cur;
            }

            if (k_new != cur) {
                static UINT told_src = 0xFFFFFFFFu;
                if (told_src != k_new) {
                    told_src = k_new;
                    logf_("[lock] df solve: f_cap=%.2f fps (%s) -> k=%u (was %u), C=%.0f"
                          " (input target %.2f fps)\n",
                          f_cap, f_src, k_new, cur, c_hz, c_hz / static_cast<double>(k_new));
                }
            }
            k = k_new;
        } else {
            // v3.2/A15：速率未知（f_cap=0）-> 保持 k，等校准。
            // 这里必须可见：`df state:` 的诊断行在 f_cap>1 的分支里，否则启动前
            // 30 s 一行都不打，看起来像"控制器死了"（第六轮就是这样，只能从
            // `df solve` 的缺席反推）。
            static ULONGLONG told_hold_ms = 0;
            if (told_hold_ms == 0 || now_ms - told_hold_ms >= 15000) {
                told_hold_ms = now_ms;
                logf_("[lock] df state: no rate yet (%s) - holding k=%u, waiting for a probe"
                      " (f_cap=0, probe %s)\n",
                      g_df_state == 0 ? "S0" : (g_df_state == 2 ? "S2 capped-us" : "S1/S3"),
                      cur, g_df_probe ? "pending" : "disabled - add --df-probe");
            }
        }
        // v3.8/A4：回滚**立即生效**，不再依赖"这一拍有没有测量"。
        // 以前它是在 `if (f_cap > 1.0)` 里面被消费的：S0 / 正在限流的 tick 里 f_cap=0，
        // 于是回滚既不执行也不清除，几十秒后某次有测量时才突然把当时算出来的、
        // 可能正确的 k 覆盖掉 —— 一个延迟的、无主的地雷。
        if (s_revert_to != 0) {
            if (k != s_revert_to) {
                logf_("[lock] df revert applied: k=%u -> %u (immediate, f_cap=%.2f)\n",
                      k, s_revert_to, f_cap);
            }
            k = s_revert_to;
            s_revert_to = 0;
            k_is_revert = true;             // A14：回滚不是假设 -> 登记处跳过裁决
            // 若这一拍 k 真的变了，下面的登记处会把 dwell 统一设成 3 s（覆盖这里）；
            // 这里那 1 s 只在"回滚目标恰好等于当前 k"时生效（极端情况，但不留空档）。
            dwell_until = now_ms + 1000;
        }
        if (k < 1) { k = 1; }
        // k=1 只在 --df-allow-1x 下合法（它就是关帧生成）；否则夹到 2。
        if (k < 2 && !g_df_allow_1x) { k = 2; }
        if (k > kmax) { k = kmax; }

        // 阶段 B1：k=1 就是"关掉帧生成"，presenter 的 tick 会跟着变成 1 个 vblank。
        const bool want_fg_off = (k == 1);
        if (want_fg_off != g_df_fg_off) {
            g_df_fg_off = want_fg_off;
            if (g_api.SetEnabled) {
                const xefg_swapchain_result_t r = g_api.SetEnabled(g_fg, want_fg_off ? 0u : 1u);
                logf_("[lock] df 1x: frame generation %s (SetEnabled -> %s); C=%.0f, f=%.2f\n",
                      want_fg_off ? "OFF" : "ON", xefg_str(r), c_hz,
                      c_hz / static_cast<double>(k));
            }
        }

        // 决策轨迹：每秒一条进 events.jsonl（f_cap/来源/k/pending/waitShare/kd/fg）。
        // 以前只有换档才留痕，"稳定的一场"离线看不出控制器在算什么。
        {
            static ULONGLONG told_dec_ms = 0;
            if (now_ms - told_dec_ms >= 1000) {
                told_dec_ms = now_ms;
                dm_event_decision(g_df_f_cap_hz,
                                  (g_df_f_cap_src == 1) ? "probe" :
                                  (g_df_f_cap_src == 2) ? "median" :
                                  (g_df_f_cap_src == 3) ? "gpu_p95" : "none",
                                  static_cast<int>(k),
                                  static_cast<double>(pending),
                                  wait_share,
                                  static_cast<int>(g_df_kernel_depth),
                                  g_df_fg_off ? 1 : 0);
            }
        }

        // ---- v3 约束 ④：深度上限由**延迟预算**反解（缺陷 D3）--------------------------
        // Q_max = floor( (budget − 一个 tick) / 一个输入间隔 )，夹到 1..4。
        // 这样"面板 120 Hz + k=3 + 预算 50 ms" 直接得到 2，不需要再手拍一个常数；
        // --df-kernel-depth 退化为手动覆盖（预算为 0 时才用它）。
        g_df_kernel_depth_eff = g_df_kernel_depth;
        if (g_df_latency_budget_ms > 0) {
            const double tick_ms = static_cast<double>(k) * refresh_ms();
            const double in_ms = (f_cap > 1.0) ? (1000.0 / f_cap)
                                               : (tick_ms / static_cast<double>(k));
            const double room = static_cast<double>(g_df_latency_budget_ms) - tick_ms;
            int q = (in_ms > 0.5) ? static_cast<int>(room / in_ms) : 1;
            if (q < 1) { q = 1; }
            if (q > 4) { q = 4; }
            g_df_kernel_depth_eff = static_cast<UINT>(q);
        }

        g_ctl->df_target_out = static_cast<uint32_t>(c_hz + 0.5);
        g_ctl->df_k = k;
        g_ctl->df_m = 1;
        g_ctl->df_input_target_x100 = static_cast<uint32_t>(c_hz * 100.0 / k + 0.5);
        g_ctl->df_policy = mgpu::kDfPolicyCTarget;
        g_ctl->df_queue_target = g_df_queue;   // --df-queue
        // df-v2: mirror the request into the hot page (line 3). The producer reads these
        // instead of walking SharedControl once per Present.
        if (df_sync_ok()) {
            g_df_sync->target_out   = g_ctl->df_target_out;
            g_df_sync->k            = k;
            g_df_sync->m            = 1;
            g_df_sync->queue_target = g_ctl->df_queue_target;
            g_df_sync->kernel_depth = g_df_kernel_depth_eff;   // 预算算出或手动给的
            g_df_sync->flags        = g_ctl->df_flags;
            g_df_sync->policy       = g_ctl->df_policy;
        }

        if (k != cur || last_k == 0) {
            last_k = k;
            // v3.2/A16：首帧（last_k==0）只是"应用一次当前档"，不算换档 —— 否则
            // 每组都会多出一次假的 `k_switch 3->3`（K_k_switches 从 0 变成 1）。
            const bool really_changed = (k != cur);
            if (really_changed) { ++g_df_k_switches; }
            const UINT prev_k = cur;
            // Fix 2: dwell after a real change (the next tick would otherwise decide on the
            // rate the previous k produced and bounce back within 1 s).
            if (k != cur) {
                dwell_until = now_ms + 3000;
                // v3 §7：登记这次变更，窗口到期后按**输出**裁决它是否兑现
                // v3.2/A14：回滚不是假设；S3 与 --df-force-1x 下也没有可裁决的假设
                // （这两个状态下"目标喂不到"是定义，裁决必然失败并把 k 推回去）。
                // v3.5/A1：只有出自"速率决策"（死区/闭式解）的变化才裁决 —— 画质阶梯 L1/L2、
                //   beat 分支、A11 成本闸门都是**约束**，它们的目的是故意让 C < R，用
                //   "靠不靠近 R"去裁决它们会自相矛盾。
                const bool rate_decision = (k_band == k) && (k_closed > 1);
                if (!k_is_revert && rate_decision && g_df_state != 3 && !g_df_force_1x) {
                    s_pending.from_k     = cur;
                    s_pending.to_k       = k;
                    s_pending.start_ms   = now_ms;
                    s_pending.end_ms     = now_ms + 1500;
                    s_pending.target_hz  = c_hz / static_cast<double>(k);
                    s_pending.out_before = out_hz_now;
                    s_pending.pc0        = s_opc;      // 本 tick 刚更新的快照
                    s_pending.rc0        = s_orc;
                    s_pending.has_stats  = s_ostats;
                    s_pending.active     = true;
                } else {
                    s_pending.active = false;
                    logf_("[lock] df judge: k=%u -> %u not adjudicated (%s)\n", cur, k,
                          k_is_revert ? "revert"
                                      : (!rate_decision ? "constraint, not a rate decision"
                                                        : (g_df_force_1x ? "force-1x" : "S3")));
                }
            }
            // Applied count (k-1 interpolated frames); the log shows the transition so a
            // steady 3x at a 60 fps limiter is visible as "was 3" instead of looking unchanged.
            fg_set_interp(k - 1, "df c-target", /*quiet=*/true);
            // 事件流：控制面每一次换档都留痕（kind=k_switch），便于离线看 k 的轨迹。
            if (really_changed) {
                char why[64]{};
                _snprintf_s(why, sizeof(why), _TRUNCATE, "%u->%u", prev_k, k);
                dm_event("k_switch", "info", why, static_cast<double>(k), true);
                logf_("[lock] df C-target: f=%.2f fps median=%.2f -> k=%u (was %u, C=%.0f,"
                      " input_target=%.2f, intent=%u); applied=%ux max=%ux\n",
                      f_est, med, k, prev_k, c_hz, c_hz / static_cast<double>(k),
                      g_df_intent_hz, g_fg_interp_actual + 1, kmax);
            }
        }

        // Start a probe only after the decision, so the decision itself is not disturbed.
        //
        // 2026-11-28（清装第 1b 步）：校准节奏。周期 30 s（`--df-probe-period-ms`），
        // 另外在**游戏意图变化**时（限帧/VSync 换档，I_intent_hz 变了）立刻补一次 ——
        // 换了限帧就等于换了 f_cpu，等 30 s 太久。probe 仍然只在"我们正在限流"
        // （cur>2 且 credit 连续 3 个 tick 钉在目标）时才做：只有这时"放开 350 ms"
        // 才等于"看游戏自己能跑多快"。
        static uint32_t probe_intent = 0;
        const bool intent_changed = (g_df_intent_hz != probe_intent);
        const bool probe_due = intent_changed || probe_last == 0 ||
                               (now_ms - probe_last >= g_df_probe_period_ms);
        // 2026-11-28（控制逻辑审计）：`cur > 2` 这个条件会让控制器**永久卡在 2x**。
        // 理由链：probe 只在 k>2 时打开 → k 掉到 2 之后 probe 不再打开 → probe 在
        // 45 s（周期+15 s）后过期 → 决策落回中位数分支 → 那里 `we_limit = pinned>=3`
        // 因为 pending 恒在 4-5（生产端是 token bucket 按速率发牌，不按深度）而恒为真
        // → 升 k 的分支永远进不去 → 场景变重（f_cpu 掉到 45）时仍停在 k=2，只能欠供。
        // 而 k=2 恰恰是"我们没有在限流"的状态，此时放开 350 ms 测得的就是游戏真实速率，
        // 正是决策最需要的那个数。所以条件应当是 k>=2。
        const bool probe_allowed = (cur >= 2);
        // 校准过期时必须允许刷新：T6 实测限帧 60->45 之后 pending 掉到 0-1，pinned 恒 0，
        // 旧的 `pinned>=3` 门就此把 probe 永久关掉（整场只剩 1 次校准）。
        const bool probe_gate = (pinned >= 3) || !probe_fresh;
        if (g_df_probe && probe_until == 0 && probe_allowed && probe_gate && df_sync_ok() &&
            probe_due) {
            probe_last = now_ms;
            probe_intent = g_df_intent_hz;
            probe_until = now_ms + 350;
            g_df_probe_until_ms = probe_until;   // 013：让 R 组知道这段是"自由跑"
            // The decision tick is 1 s, so probe_until alone never shortened the window
            // (measured "over 999285 us" with both 600 and 350). Move the next tick to the
            // end of the window so the measurement really lasts 350 ms - that is what
            // keeps the producer from running past the colour watermark.
            next_ms = now_ms + 350;
            probe_pub0 = g_df_sync->pub_seq;
            probe_qpc0 = df_qpc_now_ticks();
            probe_f_free = 0.0;
            pinned = 0;
            set_bp(false);
            logf_("[lock] df probe: releasing backpressure for 350 ms (k=%u, pending=%llu,"
                  " trigger=%s, period=%u ms)\n",
                  cur, static_cast<unsigned long long>(pending),
                  intent_changed ? "intent-changed" : "calibration", g_df_probe_period_ms);
        }
    };

    // ---- E 组：运行清单 -----------------------------------------------------------
    // 一次写入：版本、生效配置、预期。`expect` 是**运行前**的算法意图；没有它，统计
    // 只能比大小、判断不了对错（docs/design/SYSTEM_METRICS_INVENTORY.md §9.1）。
    {
        char args_narrow[1024]{};
        WideCharToMultiByte(CP_UTF8, 0, GetCommandLineW(), -1, args_narrow,
                            static_cast<int>(sizeof(args_narrow)) - 1, nullptr, nullptr);
        args_narrow[sizeof(args_narrow) - 1] = '\0';
        DmRunInfo ri;
        ri.args         = args_narrow;
        ri.consumer_ver = DYNAMIC_FRAME_VERSION_STRING;
        ri.protocol     = "df-v2";
        ri.gpu          = g_consumer_desc.Description;
        ri.driver       = g_consumer_driver;      // E4: DXGI UMD version
        ri.cores        = dm_cpu_cores();         // E9: filled here, cpu string from cpuid
        ri.colour_mode  = g_colour_mode;          // E6: 0 HDR10+2020 / 1 HDR10 / 2 SDR
        ri.refresh_hz   = static_cast<double>(g_refresh_hz);
        if (g_ctl != nullptr) {
            ri.render_w = static_cast<int>(g_ctl->producer.render_w);
            ri.render_h = static_cast<int>(g_ctl->producer.render_h);
            ri.out_w    = static_cast<int>(g_ctl->producer.output_w);
            ri.out_h    = static_cast<int>(g_ctl->producer.output_h);
        }
        ri.k_start      = static_cast<int>(g_fg_interp_actual) + 1;
        ri.k_max        = static_cast<int>(g_fg_interp_max) + 1;
        ri.quality_cap  = static_cast<int>(g_df_quality_cap);
        ri.queue        = static_cast<int>(g_df_queue);
        ri.intent_hz    = static_cast<int>(g_df_intent_hz);
        ri.vblank_anchor = g_df_vblank;
        ri.gpu_wait      = g_df_gpu_wait;
        ri.probe         = g_df_probe;
        ri.backpressure  = g_df_presenter;
        dm_run_json(ri);
    }

    for (;;) {
        // Copy any new producer publication into the local cache while we poll for WGC.
        // This is the copy-on-publication step: it runs during the publisher's own window,
        // so the WGC lookup never has to copy. No-op when --no-prefetch-publications.
        prefetch_publications();

        // The window must be pumped or it goes blank and Windows marks the process
        // as not responding.
        MSG msg{};
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) { hard_exit("WM_QUIT (launcher request)"); }
            if (msg.message == WM_HOTKEY && static_cast<int>(msg.wParam) == kEscapeHotkeyId) {
                UnregisterHotKey(nullptr, kEscapeHotkeyId);
                hard_exit("escape hotkey Ctrl+Alt+End");
            }
            if (msg.message == WM_HOTKEY &&
                handle_bridge_hotkey(static_cast<int>(msg.wParam))) { continue; }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }

        // C2.1 post-pair presenter. Capture-side pairing is done before queueing; the
        // presenter consumes the oldest prepared frame at a fixed k*vblank tick.
        if (g_df_presenter && !g_fg_colour_shared) {
            df_control_tick();
            // df-v2 telemetry: age of the newest publication when we first notice it. This
            // is bounded by OUR poll/tick (the ready queue is usually full, so this branch
            // runs once per tick) - it measures "how far ahead the producer is", not a
            // producer->consumer latency. Logged as `pub_age` for that reason.
            if (df_sync_ok()) {
                static uint64_t s_last_sync_pub = 0;
                const uint64_t p = g_df_sync->pub_seq;
                if (p != s_last_sync_pub) {
                    s_last_sync_pub = p;
                    const uint32_t us = df_qpc_us_since(g_df_sync->pub_qpc);
                    if (us > 0 && us < 200000u) {
                        g_df_sync->link[mgpu::kDfLinkPubSeen].add(us);
                    }
                }
            }
            const double k = (g_df_no_interp || g_df_fg_off)
                           ? 1.0
                           : ((g_fg_interp_actual >= 1)
                                  ? static_cast<double>(g_fg_interp_actual + 1) : 3.0);
            const double slot = k * refresh_ms();
            // The tick follows g_fg_interp_actual, which the C4 controller changes once per
            // second. Logging it only at startup made a 4x run read "25.000 ms (3x)" forever,
            // so re-log whenever the tick actually moves.
            static double    s_tick_logged_slot = 0.0;
            static ULONGLONG s_tick_logged_ms = 0;
            const ULONGLONG tick_now = GetTickCount64();
            if (!g_df_pace_logged) {
                g_df_pace_logged = true;
                g_df_next_tick = 0.0;
                s_tick_logged_slot = slot;
                s_tick_logged_ms = tick_now;
                logf_("[lock] C2.1 presenter: fixed tick %.3f ms (%ux, %.2f vblanks);"
                      " post-pair ready queue Q=%u; producer Present credit = C3,"
                      " C-target controller = C4%s%s\n",
                      slot, static_cast<unsigned>(k + 0.5), slot / refresh_ms(),
                      g_df_queue, g_df_vblank ? ", vblank-anchored" : "",
                      g_df_probe ? ", free-rate probe (calibration)" : "");
            } else if (fabs(slot - s_tick_logged_slot) > 0.5 &&
                       (s_tick_logged_ms == 0 || tick_now - s_tick_logged_ms > 300)) {
                s_tick_logged_slot = slot;
                s_tick_logged_ms = tick_now;
                logf_("[lock] C2.1 presenter: tick -> %.3f ms (%ux, %.2f vblanks)\n",
                      slot, static_cast<unsigned>(k + 0.5), slot / refresh_ms());
            }

            const double t_poll = qpc_ms();
            while (g_df_ready.size() < g_df_queue) {
                ComPtr<IDirect3D11CaptureFrame> f;
                if (FAILED(g_pool->TryGetNextFrame(&f)) || !f) { break; }
                ComPtr<ID3D11Texture2D> tex;
                if (!frame_to_texture(f.Get(), tex)) { continue; }
                note_arrival(f.Get());
                DfReadyFrame r;
                r.frame = f;
                r.tex = tex;
                if (g_ctl != nullptr) {
                    r.lp = lock_pair_colour(tex.Get());
                    r.has_pair = true;
                }
                if (r.lp.duplicate) {
                    jbuf_give_back(tex);
                    continue;
                }
                g_df_ready.push_back(r);
            }
            g_ms_capture = g_ms_capture * 0.9 + (qpc_ms() - t_poll) * 0.1;
            g_df_ready_depth = static_cast<int>(g_df_ready.size());
            dm_note_queue_depth(static_cast<uint32_t>(g_df_ready_depth));   // P3 分布

            const double now = qpc_ms();
            if (g_df_next_tick == 0.0) { g_df_next_tick = now + slot; }
            if (now < g_df_next_tick) {
                // v3 §6：精确等待（高精度定时器 + 2 ms 自旋 + 残差补偿）。
                // 原来 `Sleep(1)` 的 1 ms 量化正是 tick 抖动的主要来源。
                df_wait_until_ms(g_df_next_tick);
                // v3.10/A19a：**醒来这一刻才是本拍的起点**。以前锚点取在 t_present（这一圈
                // 循环体跑完之后），于是 prefetch/poll 的 body 成本（depth-2 下每拍 ~0.3 ms）
                // 变成了周期偏置：实测 T2 的 tick 中位 25.31、late_p50 0.303，而 T1/T3 是
                // 25.0 / 0.005（它们的 body 成本≈0）。改锚点后 body 落在 slot **内部**。
                g_df_wake_ms = qpc_ms();
                keep_game_focus();
                continue;
            }
            // v3.6/A6：这里**不再**累加 `next_tick += slot`。旧写法把"迟到的唤醒"留在网格里：
            // now 比目标晚 8 ms 时，下一拍的目标只比 now 晚 17 ms（而不是 25 ms），于是
            // 一次迟到被下一拍的"追赶"吸收 —— 显示侧就变成 4 vb 然后 2 vb 交替。
            // 实测 df_33：117 s 里 885 次这样的成对错位（每 133 ms 一次）。
            // 现在下一拍在 Present 之后重新锚定（见本分支末尾），迟到只影响这一拍。

            // --df-vblank: align our submission with DWM composition instead of a free
            // running QPC timer. One call, A/B only: it removes the beat between our tick
            // and the panel, at the cost of up to one vblank of added latency.
            if (g_df_vblank) { DwmFlush(); }

            // v3.6/A6：锚点取这次 Present 的**开始**时刻（FSR3 的 previousPresentQpc）。
            // 不能取在 run_frame 之后：XeFG 的 Present 内部有自己的节拍等待（实测 ~14.7 ms），
            // 若锚在它结束之后，周期会变成 `14.7 + slot`，输出率直接砍半。
            const double t_present = (g_df_wake_ms > 0.0) ? g_df_wake_ms : qpc_ms();
            g_df_wake_ms = 0.0;
            g_df_tick_late_ms = t_present - g_df_next_tick;   // v3.9/A17d：>0 = 这一拍迟到了
            if (!g_df_ready.empty()) {
                DfReadyFrame r = g_df_ready.front();
                g_df_ready.pop_front();
                g_df_prep_valid = r.has_pair;
                g_df_prep_lp = r.lp;
                const uint64_t df_before = g_frames;
                if (g_fg_warp) { run_frame_warp(r.tex.Get()); }
                else           { run_frame(r.tex.Get()); }
                g_df_prep_valid = false;
                if (g_frames != df_before) {
                    // Credit the publication the colour was actually paired with. The
                    // snapshot survives capture->present; re-reading frames[slot].pub_seq
                    // here would release credit for a newer publication if the producer
                    // recycled that slot while the frame sat in the ready queue.
                    if (r.has_pair && r.lp.verified && r.lp.pub_seq != 0) {
                        df_note_presented_seq(r.lp.pub_seq);
                    } else {
                        df_note_presented();
                    }
                }
                jbuf_give_back(r.tex);
            } else if (g_have_last) {
                const uint64_t df_before = g_frames;
                g_reuse_frame = true;
                dm_ledger_add(kDmLedCoast);   // P4: no new publication, reused the batch
                if (g_fg_warp) { run_frame_warp(nullptr); }
                else           { run_frame(nullptr); }
                g_reuse_frame = false;
                if (g_frames != df_before) { df_note_presented(); }
                g_represents += 1.0;
            }
            assert_topmost();
            // v3.6/A6：Present 之后重新锚定下一拍 —— 这是 FSR3 的做法
            // (`targetQpc = previousPresentQpc + presentQpcDelta`)。好处有三：
            //   1) 迟到不累积、也不会被下一拍"追赶"（4/2 交替的根因）；
            //   2) k 变化时 slot 跟着变，相位自动跟上，不需要额外重锚；
            //   3) 与面板的相对相位保持在一个稳定偏移（实测 ~1.3 ms 提前）。
            // 两种分支（新帧 / reuse 上一帧）都走过了 run_frame，所以这里一定刚 Present 过。
            g_df_last_present_ms = t_present;
            g_df_next_tick = g_df_last_present_ms + slot;
            continue;
        }

        if (g_pace_ms > 0.0) {
            // Paced path: keep the newest frame that has arrived, present on a fixed
            // cadence. Frames arriving early simply wait; if none arrived by the tick
            // the previous frame is presented again, so the output rate never wobbles.
            const double t_poll = qpc_ms();
            for (;;) {
                ComPtr<IDirect3D11CaptureFrame> f;
                if (FAILED(g_pool->TryGetNextFrame(&f)) || !f) { break; }
                ComPtr<ID3D11Texture2D> tex;
                if (!frame_to_texture(f.Get(), tex)) { continue; }
                note_arrival(f.Get());
                if (pending) { ++g_pace_skips; }
                pending = f;
                pending_tex = tex;
            }
            // QPC, not GetTickCount64: the latter ticks in 15.6 ms steps, so this field used
            // to read 0 / 16 / 31 ms no matter what actually happened (the same defect that
            // was fixed for work/gpu/present/colour in PERF_BASELINE 3.1).
            g_ms_capture = g_ms_capture * 0.9 + (qpc_ms() - t_poll) * 0.1;

            if (g_pace_auto) {
                const double target = (g_arrival_ms_ema > 2.0) ? g_arrival_ms_ema : 25.0;
                g_pace_ms = g_pace_ms * 0.9 + target * 0.1;
            }
            const double now = qpc_ms();
            if (g_pace_next == 0.0) { g_pace_next = now + g_pace_ms; }
            if (now < g_pace_next) {
                // Sleep while there is real time left, spin for the last couple of ms:
                // a Sleep(0) this close to the deadline is what overshot the tick.
                if (g_pace_next - now > 2.0) { Sleep(1); }
                keep_game_focus();
                continue;
            }
            if (now - g_pace_next > g_pace_ms) { g_pace_next = now; }  // fell behind: resync
            g_pace_next += g_pace_ms;

            if (pending) {
                const uint64_t df_before = g_frames;
                if (g_fg_warp) { run_frame_warp(pending_tex.Get()); }
                else           { run_frame(pending_tex.Get()); }
                if (g_frames != df_before) { df_note_presented(); }
                pending.Reset();
                pending_tex.Reset();
            } else if (g_have_last) {
                const uint64_t df_before = g_frames;
                g_reuse_frame = true;
                dm_ledger_add(kDmLedCoast);   // P4: no new publication, reused the batch
                if (g_fg_warp) { run_frame_warp(nullptr); }
                else           { run_frame(nullptr); }
                g_reuse_frame = false;
                if (g_frames != df_before) { df_note_presented(); }
                g_represents += 1.0;
            }
            assert_topmost();
            continue;
        }

        const double t_poll = qpc_ms();
        // Keep a bounded queue of captured frames.
        //
        // --slack 0 (default) drains the pool and keeps only the NEWEST frame: an
        // over-budget frame costs an input frame, which is what keeps latency at one
        // input interval. Taking the oldest one unconditionally (what TryGetNextFrame
        // returns first) turns pool depth into latency and was what made the 5K 2x
        // pipeline slower and slower.
        //
        // --slack N keeps up to N+1 frames and processes the OLDEST, so a late frame
        // is absorbed by the next one instead of being thrown away. The cap is what
        // bounds the added latency: the (N+2)th frame in the queue drops the oldest.
        //
        // --slack-auto: the same absorption, but only while the queued frame is *new
        // content*. The OSD's "drop 1" is a capture we discard; whether that costs a real
        // input frame depends on whether the producer published something new in between.
        // With the game at ~44 fps on a 120 Hz panel WGC/DWM hands over more captures than the
        // game produces (arr(vb) alternates 2x/4x while game(vb) alternates 2x/3x - measured
        // 2026-11-09), and those duplicates are free to drop. Only when the producer's
        // publication counter moved do we hold the extra frame instead (one interval of
        // latency, once) so the real frame is not lost. `--slack 1` holds unconditionally.
        {
            // --jbuf N owns the queue depth in its own mode (N+1 in flight, oldest
            // processed first); --slack N is the legacy variant that holds WGC frames.
            // Promote last frame's returns now that their copies have retired.
            if (!g_jbuf_pending.empty()) {
                for (auto& t : g_jbuf_pending) { g_jbuf_free.push_back(t); }
                g_jbuf_pending.clear();
            }
            size_t cap = static_cast<size_t>((g_jbuf > 0) ? g_jbuf : g_slack) + 1;
            const bool new_content = g_ctl && (g_ctl->frame_published != g_last_content_pub);
            if (g_slack_auto && g_jbuf == 0 && g_slack == 0 && new_content) { cap = 2; }
            for (;;) {
                ComPtr<IDirect3D11CaptureFrame> f;
                if (FAILED(g_pool->TryGetNextFrame(&f)) || !f) { break; }
                ComPtr<ID3D11Texture2D> tex;
                if (!frame_to_texture(f.Get(), tex)) { continue; }
                note_arrival(f.Get());
                if (g_jbuf > 0) {
                    // Copy the colour out now and let the capture frame go, so the WGC
                    // pool is never held (that is the difference to --slack).
                    ComPtr<ID3D11Texture2D> own = jbuf_take(tex.Get());
                    if (!own) { continue; }
                    g_ctx11->CopyResource(own.Get(), tex.Get());
                    slack_q.emplace_back(nullptr, own);
                    tex.Reset();
                    f.Reset();
                } else {
                    slack_q.emplace_back(f, tex);
                }
                while (slack_q.size() > cap) {
                    // An input frame we will never process. With --jbuf the colour is ours
                    // (recycle it); without it the texture belongs to the capture frame and
                    // simply dropping the reference returns it to the WGC pool.
                    if (g_jbuf > 0) { jbuf_give_back(slack_q.front().second); }
                    slack_q.pop_front();
                    ++g_pace_skips;
                    if (g_slack_auto) {
                        ++g_slack_auto_drops;
                        // Re-check at the moment of the drop: if the producer has published a
                        // new frame since we consumed the last one, this capture carried real
                        // content and the drop costs a frame of motion. Otherwise it is a
                        // duplicate the compositor produced (WGC hands over more captures than
                        // the game presents) and dropping it is free.
                        const bool nc = g_ctl && (g_ctl->frame_published != g_last_content_pub);
                        if (nc) { ++g_slack_auto_real; }
                    }
                }
            }
            // --slack-auto bookkeeping: a frame was held back (= would have been dropped
            // with the default cap) when the queue still has one left after the drain.
            if (g_slack_auto && cap > 1 && slack_q.size() > 1) { ++g_slack_auto_holds; }
        }

        if (slack_q.empty()) {
            // Idle poll: keep the game focused so input never goes to the overlay.
            keep_game_focus();
            assert_topmost();
            Sleep(1);
            continue;
        }

        g_ms_capture = g_ms_capture * 0.9 + (qpc_ms() - t_poll) * 0.1;
        // Take the oldest frame in the queue. With --slack 0 the queue only ever
        // holds one frame, so this is the same "process the newest" behaviour.
        ComPtr<IDirect3D11CaptureFrame> frame = slack_q.front().first;
        ComPtr<ID3D11Texture2D> texture = slack_q.front().second;
        slack_q.pop_front();
        // --jbuf textures belong to our own pool and are returned after the frame has
        // been submitted (see the explicit call at the end of this iteration). Do NOT do
        // that with a scope guard: a guard with a reference member released the texture
        // before run_frame() saw it, which made every frame black while all counters
        // stayed healthy.
        // --lock N / --lock-auto: drop captured frames so the *accepted* input rate is
        // exactly N fps.
        //
        // Why this is the root fix (rather than re-implementing XeSS-FG's
        // presentation): the proxy swap chain can only place frames into vblanks, so
        // motion is even exactly when input * (interp+1) spans an integer number of
        // vblanks. XeFG cannot invent a vblank, and without VRR the panel cannot
        // follow the output either - so the *input* has to be quantised. Doing it
        // here instead of with RTSS means no extra tool, no phase drift (every accept
        // advances the schedule by exactly one period) and it works for any game.
        // Dropping is cheap: the frame is already captured, we simply never tag it.
        if (g_lock_fps > 1.0) {
            const ULONGLONG now = GetTickCount64();
            const ULONGLONG period = static_cast<ULONGLONG>(1000.0 / g_lock_fps + 0.5);
            if (g_lock_next == 0) { g_lock_next = now; }
            if (now + 1 < g_lock_next) {
                ++g_lock_drops;          // too early: this frame is not used
                // With --jbuf the texture belongs to our own pool, not to the WGC frame:
                // skipping jbuf_give_back() here leaked one full-resolution colour texture
                // per dropped frame (docs/SELF_AUDIT_2026-11-25.md F).
                if (g_jbuf > 0) { jbuf_give_back(texture); }
                continue;
            }
            g_lock_next += (period > 0) ? period : 1;
            if (g_lock_next <= now) { g_lock_next = now + 1; }   // fell behind: resync
        }
        if (g_fg_warp) { run_frame_warp(texture.Get()); }
        else           { run_frame(texture.Get()); }
        // Return the colour texture: with --jbuf it goes back to our pool, otherwise this
        // just drops our reference and hands the buffer back to the WGC frame pool.
        jbuf_give_back(texture);
    }
}

