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
    // --wait-window=<sec>: wait for the game window before giving up (start the bridge
    // first, then the game). 0 = the old behaviour (fail immediately).
    if (const wchar_t* wp = wcsstr(GetCommandLineW(), L"--wait-window=")) {
        const int n = _wtoi(wp + 14);
        if (n > 0 && n <= 900) { g_wait_window_sec = n; }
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
    // v0.1.82（R80）：旧的“空闲隐藏 overlay”行为改成 opt-in。
    if (wcsstr(GetCommandLineW(), L"--overlay-hide-on-idle")) { g_overlay_hide_on_idle = true; }
    if (wcsstr(GetCommandLineW(), L"--relay-input")) { g_relay_input = true; }
    if (wcsstr(GetCommandLineW(), L"--no-osd")) { g_no_osd = true; }
    // v0.1.82（R80）：VRR 下 OSD 默认不显示（第二个 topmost 窗口会破坏 overlay 的
    // independent flip）；--osd 显式打开，用于视觉验收。
    if (wcsstr(GetCommandLineW(), L"--osd")) {
        if (wcsstr(GetCommandLineW(), L"--no-osd") == nullptr) { g_osd_explicit = true; }
    }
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
    // v0.1.134：--df-k-round / --df-beat-max / --df-quality-min 已退役。
    //   · --df-k-round 从未被任何决策读（0.1.126 引入，A/B 也没做）；
    //   · --df-beat-max / --df-quality-min 解析到局部变量后就丢弃（0.1.114 的清理漏网）。
    // 仍被识别（生产脚本里有历史调用），但只打一行提示，不改变任何行为。
    if (wcsstr(GetCommandLineW(), L"--df-k-round") != nullptr ||
        wcsstr(GetCommandLineW(), L"--df-beat-max ") != nullptr ||
        wcsstr(GetCommandLineW(), L"--df-quality-min ") != nullptr) {
        logf_("[lock] --df-k-round / --df-beat-max / --df-quality-min are retired (0.1.134):"
              " k is chosen by   c <= k*vblank/out_min   (--df-out-min / --df-fill-panel)\n");
    }
    if (wcsstr(GetCommandLineW(), L"--df-fill-panel")) { g_df_out_min = 1.00; }
    if (const wchar_t* om = wcsstr(GetCommandLineW(), L"--df-out-min=")) {
        const double v = _wtof(om + 13);
        if (v >= 0.70 && v <= 1.00) { g_df_out_min = v; }
    }
    // v0.1.150：换档时做重型 XeFG 重置（默认软重置）。
    if (wcsstr(GetCommandLineW(), L"--df-xefg-reset=full") != nullptr) {
        g_df_xefg_reset_full = true;
        logf_("[lock] --df-xefg-reset=full: every gear change re-inits the XeFG context\n");
    }
    // v0.1.137：`--df-probe` / `--df-probe-period-ms` 已退役。探针唯一的作用是周期性
    // 放开 credit 去填"自由样本环"，而决策只读 `w`；留着它只会每 15–20 s 扰动一次网格。
    if (wcsstr(GetCommandLineW(), L"--df-probe") != nullptr) {
        logf_("[lock] --df-probe is retired (0.1.137): the gear decision reads w only"
              " and needs no unthrottled window\n");
    }
    // v0.1.10：估计器 A/B。默认用时间戳跨度；`--df-rate-est median` 回到 0.1.9 的行为，
    // 用于在同一波形上做前后对照（B1/R4）。
    if (wcsstr(GetCommandLineW(), L"--df-rate-est median")) { g_df_rate_est_span = false; }
    // v0.1.99：--df-pframe / --df-no-pframe 已删除（逐帧自由速率被证伪，R54）。
    // 仍然识别这两个参数是为了老脚本不报错，但不再有任何作用。
    if (wcsstr(GetCommandLineW(), L"--df-pframe")) { }
    if (wcsstr(GetCommandLineW(), L"--df-no-pframe")) { }
    // 1b（2026-11-28）：校准周期必须在**启动那一刻**就可判定 —— 验收要拿它和日志里
    // probe 的间隔对比，而默认值 30 s 也得可见（否则"改没改生效"没法从数据判断）。
    // 这句放在参数解析处，所以即使游戏没起来（preflight 冒烟）也会打印。
    // 目标函数讨论（2026-11-28）：k 的裁定策略要显式写在启动日志里，因为
    // "满帧平滑" 与 "原始帧优先" 是两种产品行为，光看 k 值分不出来。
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
    if (wcsstr(GetCommandLineW(), L"--df-force-1x")) { g_df_allow_1x = true; g_df_force_1x = true; }
    // v0.1.66（R63）：**基线默认 = VRR**（真机 88 的实测形态：0 重复帧 / 0 冻结）。
    //   （默认）        ：pace=vrr（到达驱动，slot=0）
    //   --df-pace=fixed ：固定刷新网格（k*vblank），历史脚本显式带这个开关，保证数据可对比
    // v0.1.134：`--df-k-pin` 已退役 —— 它自 0.1.114 起不改变任何行为（k 由 df_k_from_w
    // 决定），但仍被真机脚本传递，现场容易误以为"这个开关在起作用"。见下面的解析。
    // v0.1.66：DF_EXTRA 是**追加**在命令行末尾的，所以这里取**最后一次出现** ——
    // 否则 `DF_EXTRA=--df-pace=fixed` 覆盖不了 df_88 里的显式 `--df-pace=vrr`。
    const wchar_t* cmdline = GetCommandLineW();
    auto last_wcs = [](const wchar_t* hay, const wchar_t* needle) -> const wchar_t* {
        const wchar_t* last = nullptr;
        const wchar_t* p = hay;
        while ((p = wcsstr(p, needle)) != nullptr) { last = p; ++p; }
        return last;
    };
    const wchar_t* p_fixed = last_wcs(cmdline, L"--df-pace=fixed");
    const wchar_t* p_vrr   = last_wcs(cmdline, L"--df-pace=vrr");
    if (p_fixed != nullptr || p_vrr != nullptr) {
        g_df_pace_mode = (p_fixed != nullptr && (p_vrr == nullptr || p_fixed > p_vrr)) ? 0 : 1;
    }
    // v0.1.58（R55）：非 VRR 的分数平均（每批可变张数，见 040 的说明）。
    // 注意不能匹配到 `--df-beat-max`（已退役，但历史脚本仍可能带）。
    if (const wchar_t* bm = wcsstr(cmdline, L"--df-beat")) {
        if (bm[9] != L'-' && bm[9] != L'=') { g_df_beat = true; }
    }
    // v0.1.134：--df-k-pin[=0] / --df-no-k-pin / --df-k-pin-band= 已退役（自 0.1.114
    // 起没有任何决策读它们）。仍被识别，只提示一次。
    if (last_wcs(cmdline, L"--df-k-pin") != nullptr ||
        last_wcs(cmdline, L"--df-no-k-pin") != nullptr ||
        last_wcs(cmdline, L"--df-k-pin-band=") != nullptr) {
        logf_("[lock] --df-k-pin / --df-no-k-pin / --df-k-pin-band= are retired (0.1.134):"
              " the gear comes from   c <= k*vblank/out_min   plus a 2-tick vote confirm\n");
    }
    if (const wchar_t* kM = wcsstr(cmdline, L"--df-k-max=")) {
        const int n = _wtoi(kM + 11);
        if (n >= 2 && n <= 8) { g_df_k_max = static_cast<UINT>(n); }
    }
    // v0.1.69：gate off 的 VRR 地板（Hz；0 = 关）。默认 60，避免 OLED 在低于 48 Hz
    // 的加载阶段亮度闪烁。
    if (const wchar_t* vf = last_wcs(cmdline, L"--df-vrr-floor=")) {
        const double hz = _wtof(vf + 15);
        if (hz >= 0.0 && hz <= 240.0) {
            g_df_vrr_floor_hz = hz;
            g_df_vrr_floor_ms = (hz > 0.1) ? (1000.0 / hz) : 0.0;
        }
    }
    // v0.1.78（R75）：**加载安全模式（--df-loading-60 / --df-loading-cpu=）已停用**。
    // 它用系统 CPU 去猜加载场景，再从消费卡反控渲染卡的 FG 门控 —— 信号不相关，
    // 而且加载/菜单本来就会让 fakerFG 关掉 DLSS-G（-> producer 停发 / fg_enabled=0）。
    // 两个开关仍被识别（只打一行提示），历史脚本（df_94 等）不需要改。
    if (wcsstr(cmdline, L"--df-loading-60") != nullptr ||
        wcsstr(cmdline, L"--df-loading-cpu=") != nullptr) {
        logf_("[lock] --df-loading-60 / --df-loading-cpu= are retired (0.1.78): the render"
              " card's FG gate already reacts to loading; CPU sampling is no longer used\n");
    }
    // v0.1.76（R73）：FG 链路状态机的参数。
    //   --df-pair-run=N     连续 N 个 verified pair 才进 RUN（默认 2；1 = 0.1.75 的行为）
    //   --df-pair-drop=N    RUN 里连续 N 次 pair miss 退回 ARMED（默认 30；gate 停发 200 ms
    //                       会先触发 OFF，所以它只是“还在发布但配不上”的兜底）
    //   --df-fault-retry=ms Present 故障后允许重试的冷却（默认 0 = sticky，直到重启）
    //   --df-fault-present-ms=ms  Present 超过它算 XeFG 故障（默认 250）
    if (const wchar_t* pr = last_wcs(cmdline, L"--df-pair-run=")) {
        const int n = _wtoi(pr + 14);
        if (n >= 1 && n <= 16) { g_df_pair_run_need = static_cast<uint32_t>(n); }
    }
    if (const wchar_t* pd = last_wcs(cmdline, L"--df-pair-drop=")) {
        const int n = _wtoi(pd + 15);
        if (n >= 1 && n <= 600) { g_df_pair_drop = static_cast<uint32_t>(n); }
    }
    if (const wchar_t* fr = last_wcs(cmdline, L"--df-fault-retry")) {
        if (fr[16] == L'=') {
            const int n = _wtoi(fr + 17);
            if (n >= 100 && n <= 600000) { g_df_fault_retry_ms = static_cast<uint32_t>(n); }
        } else {
            g_df_fault_retry_ms = 5000;
        }
    }
    if (const wchar_t* fp = last_wcs(cmdline, L"--df-fault-present-ms=")) {
        const int n = _wtoi(fp + 22);
        if (n >= 50 && n <= 5000) { g_df_fault_present_ms = static_cast<double>(n); }
    }
    logf_("[lock] df FSM: pair-run=%u pair-drop=%u fault-present=%.0fms fault-retry=%ums"
          " (states: OFF/ARMED/RUN/FAULT; no CPU/loading heuristic)\n",
          g_df_pair_run_need, g_df_pair_drop, g_df_fault_present_ms, g_df_fault_retry_ms);
    // v0.1.66（R63）：**默认 VRR 只属于 DF presenter 路径**。
    // `g_df_present_sync()` 也被普通 Present（run_*.bat / --fg-colour shared）调用；
    // 那些路径没有 arrival-driven 循环，若沿用 SyncInterval 1 会变成阻塞式 Present，
    // 等于悄悄改了多年验证过的普通链路。没有 presenter 就保持 fixed（Present 0）。
    if (!g_df_presenter || g_fg_colour_shared) {
        if (g_df_pace_mode == 1 && wcsstr(GetCommandLineW(), L"--df-pace=vrr") != nullptr) {
            logf_("[lock] df pace: VRR needs --df-presenter (the arrival-driven loop);"
                  " staying fixed and keeping Present sync 0\n");
        }
        g_df_pace_mode = 0;
    }
    if (const wchar_t* vm = wcsstr(GetCommandLineW(), L"--df-vrr-min=")) {
        const double hz = _wtof(vm + 13);
        if (hz >= 30.0 && hz <= 500.0) { g_df_vrr_min_ms = 1000.0 / hz; }
    }
    if (const wchar_t* vM = wcsstr(GetCommandLineW(), L"--df-vrr-max=")) {
        const double hz = _wtof(vM + 13);
        if (hz >= 30.0 && hz <= 500.0) { g_df_vrr_max_ms = 1000.0 / hz; }
    }
    // v0.1.82（R80）：pace 已经定下来了，这时再报“layered + VRR”才是准确判断。
    if (g_overlay_layered && g_df_pace_mode == 1) {
        logf_("[lock] WARNING: --overlay-layered with --df-pace=vrr - drop the flag, a layered"
              " window can never be independent-flip (VRR black flash)\n");
    }
    // v0.1.160：`--df-headroom` 退役 —— 生产者只读 k（网格），不读目标速率。
    if (wcsstr(GetCommandLineW(), L"--df-headroom=") != nullptr) {
        logf_("[lock] --df-headroom is retired (0.1.160): the grid (k*vblank) owns the"
              " input rate; out_min is the only output knob\n");
    }
    // V4：运动能量直方图（默认开，--no-mv-hist 关；步长可调，越大越省）
    if (wcsstr(GetCommandLineW(), L"--no-mv-hist")) { g_mv_hist_stride = 0; }
    if (const wchar_t* ms2 = wcsstr(GetCommandLineW(), L"--mv-hist-stride ")) {
        const int n = _wtoi(ms2 + 17);
        if (n >= 2 && n <= 64) { g_mv_hist_stride = static_cast<UINT>(n); }
    }
    logf_("[lock] df latency policy: kernel depth=%s, 1x=%s, budget=%s\n",
          g_df_kernel_depth ? std::to_string(g_df_kernel_depth).c_str() : "off",
          g_df_allow_1x ? "allowed" : "disabled (k>=2 always)",
          g_df_latency_budget_ms ? std::to_string(g_df_latency_budget_ms).c_str() : "off");
    // v0.1.117：节流执行器改为**槽位信用**（生产端只保证"在飞批次 <= slots"），
    // 速率不再由我们积分，而是消费者按面板节拍释放槽位的结果（= C/k，自动落在网格上）。
    // --df-headroom 只剩诊断意义。
    logf_("[lock] df pacing: PANEL GRID owns the rate (due = phase + n*k*vblank);"
          " no other limiter on the input rate\n");
    // v0.1.58（R55）：beat 与其它"每档"控制器互斥（它们也在改 interp 张数）。
    if (g_df_beat && (g_interp_cadence || g_interp_auto || g_dyn_mfg)) {
        logf_("[lock] df beat: DISABLED (--interp-cadence/--interp-auto/--dyn-mfg also own the"
              " interpolated count; pick one)\n");
        g_df_beat = false;
    }
    // v0.1.66（R63）：beat 是**固定刷新**的填充机制（n*vblank 的网格），和 VRR 的
    // arrival-driven 互相矛盾。VRR 现在是默认，所以 --df-beat 必须把它按回 fixed，
    // 否则 slot 与 skip-present 会同时生效（不变量 3 被破坏）。
    if (g_df_beat && g_df_pace_mode == 1) {
        g_df_pace_mode = 0;
        logf_("[lock] df beat: pace forced to fixed (beat fills a fixed-refresh grid;"
              " VRR is arrival-driven - do not mix them)\n");
    }
    // v0.1.160：唯一的档位核 = 040 的 df_k_from_w（k = ceil(out_min·C·w/1000)），
    // 唯一凭据 = w。没有滞回、没有第二个方向、没有预算窗。
    logf_("[lock] df k: k = ceil(out_min * C * w / 1000), out_min=%.2f%s\n",
          g_df_out_min, (g_df_k_max >= 2) ? " [hard cap: --df-k-max]" : "");
    if (g_df_beat) {
        logf_("[lock] df beat: ON (per-batch frame count = Bresenham(T_in/vblank),"
              " clamped to [k, %ux]; zero duplicate frames on a fixed-refresh panel)\n",
              (g_fg_interp_max >= 1) ? (g_fg_interp_max + 1) : 2);
    }
    if (g_df_pace_mode == 1) {
        logf_("[lock] df pace: mode=vrr - panel grid (slot=k*vblank, like fixed),"
              " Present sync=%u, skip when no new input,%s needs a FreeSync/Adaptive-Sync"
              " panel (OSD + driver + Windows VRR on, and the panel fed by this GPU)."
              "\n", g_df_present_sync(),
              g_df_vrr_arrival ? " ARRIVAL-DRIVEN (--df-vrr-arrival)" : "");
    } else {
        logf_("[lock] df pace: mode=fixed - k*vblank grid, reuse the last batch when empty,"
              " Present sync=%u\n", g_df_present_sync());
    }
    logf_("[lock] df pace: VRR window = %s..%.1f Hz (auto = the panel's current refresh),"
          " idle after %.0f ms, vmin=%.3f ms, vmax=%.3f ms\n",
          (g_df_vrr_min_ms > 0.5) ? std::to_string(1000.0 / g_df_vrr_min_ms).c_str() : "auto",
          (g_df_vrr_max_ms > 0.5) ? (1000.0 / g_df_vrr_max_ms) : 48.0,
          g_df_pace_idle_ms, g_df_vrr_min_ms, g_df_vrr_max_ms);
    // v0.1.10：把估计器写进启动日志 —— 验收要靠它区分"改没改生效"（与 probe 周期同理）。
    logf_("[lock] df rate est: input=%s, probe=endpoint (span-anchored, 1 us qpc);"
          " capability = producer interval (v0.1.99: per-frame GPU busy, credit-invariant)\n",
          g_df_rate_est_span ? "timestamp-span(16)" : "median-16");
    // v0.1.162：退回旧的 VRR 呈现方式（arrival-driven + SyncInterval 1），A/B 用。
    if (wcsstr(GetCommandLineW(), L"--df-vrr-arrival") != nullptr) { g_df_vrr_arrival = true; }
    // v0.1.166：空拍补上一批（只在 A/B 时用；默认交给 VRR 吸收）。
    if (wcsstr(GetCommandLineW(), L"--df-reuse-fill") != nullptr) { g_df_reuse_fill = true; }
    // v0.1.182：**完全关闭反压**（A/B 用）。用来验证"基础管线（固定倍率 FG）本来就该正常"：
    // 如果关掉 credit 后画面变顺，那问题就在我们的反压/节拍，而不在采集/配对/FG。
    if (wcsstr(GetCommandLineW(), L"--df-no-bp") != nullptr) { g_df_no_bp = true; }
    if (const wchar_t* rh = wcsstr(GetCommandLineW(), L"--df-refresh=")) {
        const int n = _wtoi(rh + 13);
        if (n >= 20 && n <= 500) { g_df_refresh_hz = static_cast<UINT>(n); }
    }
    if (const wchar_t* qa = wcsstr(GetCommandLineW(), L"--df-queue ")) {
        const int q = _wtoi(qa + 11);
        if (q >= 1 && q <= 4) { g_df_queue = static_cast<UINT>(q); }
    }
    // v0.1.161：ready 深度 = **采集抖动的缓冲**。
    // WGC 只在合成节拍上交付帧，实测 I_jitter_min 恰好是 1 个 vblank（8.3 ms），
    // 而我们的每批预算是 k*vblank（k=2 时 16.67），余量只有 4~5 ms。深度 1 意味着
    // "没有预取"：一帧晚到 1 个 vblank 就直接把这一批推成 3 vb（输出 120 -> 100）。
    if (g_df_queue < 2u) {
        logf_("[lock] df queue: depth 1 has no capture-jitter buffer (WGC delivers on"
              " vblank boundaries; a late frame becomes a lost vblank). depth 2 ="
              " one batch of lookahead.\n");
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
        // --wait-window=<sec>（v0.1.90）：推荐顺序是"先桥接、再游戏"（faker_fg 只在桥接
        // 在跑时才回答 FG 可用，没有桥接就没有 FG 模式，也就没有那圈黑闪）。所以这里等
        // 游戏窗口出现，最多等这么久，再照常走下面的查找（幂等：找到后下面会再取一次）。
        if (g_wait_window_sec > 0) {
            const ULONGLONG deadline =
                GetTickCount64() + static_cast<ULONGLONG>(g_wait_window_sec) * 1000ULL;
            logf_("[lock] waiting up to %d s for the game window - start the game now\n",
                  g_wait_window_sec);
            for (;;) {
                if (g_game_hwnd != nullptr && IsWindow(g_game_hwnd)) { break; }
                if (g_game_pid != 0) { game_wnd = find_window_of_pid(g_game_pid); }
                else if (g_game_exe_set) { game_wnd = find_game_window(g_game_exe.c_str()); }
                if (game_wnd != nullptr) {
                    logf_("[lock] game window found while waiting: %p\n", (void*)game_wnd);
                    break;
                }
                if (GetTickCount64() >= deadline) {
                    logf_("[lock] no game window after %d s - continuing without it\n",
                          g_wait_window_sec);
                    break;
                }
                Sleep(250);
            }
        }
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
    // v0.1.76（R73）：**非 presenter 路径没有状态机步进**（run_*.bat / --fg-colour shared）。
    // init_fg 现在把 XeFG 置成 SetEnabled(0)，是为了让 presenter 路径“有 verified pair
    // 才启用”；这些路径必须立刻回到 0.1.73 之前的语义（XeFG enabled + 正常配对），
    // 否则它们会永久停在 1X（0.1.74/0.1.75 的实际行为）。
    if (!g_df_presenter || g_fg_colour_shared) {
        g_df_fg_state  = kDfFgRun;
        g_df_1x_mode   = false;
        g_df_pair_work = true;
        if (fg_set_enabled(true, "legacy present path (no FSM)")) {
            g_fg_interp_force = true;
            fg_apply_interp("legacy present path");
        }
        logf_("[lock] df FSM: not stepped (no --df-presenter) - XeFG enabled, no 1X gating"
              " (0.1.73 behaviour)\n");
    }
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
            // v0.1.78：1X 不配对（没有 frames[slot].frame_qpc_ms 可用），输入节奏只能在这里
            // 喂 —— 否则 OSD 的 `in fps` / `game ms` 会停在最后一次 RUN 的值上（假数）。
            if (g_df_1x_mode) { note_game_input(static_cast<uint64_t>(ts_ms)); }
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
        static UINT pinned = 0;             // consecutive ticks with the credit at target
        // （1.5 s），过渡门由 `s_phase == kSettle` 承担（等一个 64 帧同质窗口）。
        const ULONGLONG now_ms = GetTickCount64();
        if (next_ms == 0) { next_ms = now_ms + 1000; }
        if (now_ms < next_ms) { return; }
        // v0.1.108：exact 核 500 ms 一拍（决策延迟减半）；legacy 保持 1 s。
        next_ms = now_ms + 500ull;                      // 500 ms 一拍
        // v0.1.56（R53）：记录**实际**拍间隔（假定 1 s，但退出/跳拍时会变长）。
        // 所有"每拍"计数与阈值都隐含这个 1 s，离线分析必须能验证它。
        {
            static ULONGLONG s_prev_tick_ms = 0;
            if (s_prev_tick_ms != 0 && now_ms > s_prev_tick_ms) {
                g_df_tick_gap_ms = static_cast<double>(now_ms - s_prev_tick_ms);
            }
            s_prev_tick_ms = now_ms;
        }

        // v0.1.19（R16/P2）：epoch / prepare。producer 重启或重新连接时，它会把
        // `generation`（传输重建）和 `producer_start_qpc`（进程启动）写成新值；
        // 上一会话的探针 TTL、dwell、裁决、失败记忆对新会话全部无意义。
        // 这里只负责"发现并计数"，各状态块看到 g_df_epoch 变化自己清零。
        {
            static uint32_t s_ep_gen = 0;
            static uint64_t s_ep_start = 0;
            static bool     s_ep_have = false;
            if (df_sync_ok()) {
                const uint32_t gen = g_df_sync->generation;
                const uint64_t ps  = g_df_sync->producer_start_qpc;
                if (!s_ep_have) {
                    s_ep_have = true; s_ep_gen = gen; s_ep_start = ps;
                } else if (gen != s_ep_gen || ps != s_ep_start) {
                    s_ep_gen = gen; s_ep_start = ps;
                    ++g_df_epoch;
                    logf_("[lock] df epoch: producer restart (pid=%u gen=%u) -"
                          " decision state reset\n", g_df_sync->producer_pid, gen);
                    dm_event("epoch", "warn", "producer_restart",
                             static_cast<double>(gen), true);
                }
            }
        }

        // v0.1.172：C 必须与生产者用的那个完全一致（吸附后的标称，不是 DEVMODE 当前值）。
        const double c_hz = (g_df_c_nominal > 1.0)
                                ? g_df_c_nominal
                                : ((g_refresh_hz > 0) ? static_cast<double>(g_refresh_hz) : 120.0);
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

        // v0.1.10：一致性读一次 (pub_seq, pub_qpc)。生产者先写 pub_qpc 再放 pub_seq
        // （mgpu_shared.h 的注释），所以两次读 seq 相同才说明 qpc 与它配对；
        // 否则端点估计会差一帧（350 ms 上就是 5%，正好是我们要消掉的量级）。
        auto read_pub = [&](uint64_t& seq, uint64_t& qpc) {
            seq = 0;
            qpc = 0;
            if (!df_sync_ok()) { return false; }
            for (int i = 0; i < 3; ++i) {
                const uint64_t a = g_df_sync->pub_seq;
                const uint64_t q = g_df_sync->pub_qpc;
                const uint64_t b = g_df_sync->pub_seq;
                if (a == b) { seq = a; qpc = q; return true; }
            }
            seq = g_df_sync->pub_seq;
            qpc = g_df_sync->pub_qpc;
            return true;
        };

        // v0.1.137：**探针整套删除**。它唯一的作用是周期性放开 500 ms credit 去填生产端的
        // 自由样本环，而决策只读 `w`（每帧 GPU 工作，对 credit 免疫）。去掉之后每 15–20 s
        // 不再有一次 500 ms 的无节流窗口 —— 面板网格不再被自己扰动。

        if (++warm_ticks <= 3) { return; }          // consumer warm-up / startup backlog
        // v0.1.99a：**dwell 只挡改 k，不挡整拍**。
        // 以前这里 `if (now_ms < dwell_until) return;` 会在换档后 3 s 内冻结整条控制链，
        // 于是 credit 目标（df_k）停在**上一档**，3 s 后第一次测量看到的正是被旧 credit
        // 塑形过的周期 -> 立刻反向。96_cap 实测：k_switch 间隔精确 3.0 s、共 20 次，
        // 输出在 61/245 fps 之间来回跳。dwell 现在在 pin 里判断。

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

        // v0.1.10：优先用时间戳跨度（`frame_qpc_ms` 只有 1 ms 分辨率，中位数在 18/19 ms
        // 之间跳 = ±2.7%，而 2↔3 的死区只有 1%）。`--df-rate-est median` 可回到旧行为。
        // v0.1.56（R53）：中位数的 16 元素排序只在回退路径上做 —— 默认路径以前白算了。
        const double f_span = game_rate_span_hz();
        double f_est = 0.0;
        if (g_df_rate_est_span && f_span > 1.0) {
            f_est = f_span;
        } else {
            const double med = game_median_ms();
            const double f_med = (med > 0.5) ? 1000.0 / med : 0.0;
            f_est = (f_med > 1.0) ? f_med
                  : ((g_game_in_ema > 0.5) ? 1000.0 / g_game_in_ema : 0.0);
        }
        if (f_est < 1.0) { return; }

        // ===================== v0.1.99：生产端能力区间 =========================
        // 生产者每 500 ms 发布一次（mgpu_shared.h 的 DfCapability）：
        //   work_p50  = 每帧**纯渲染工作**（endw-begin，对 credit 免疫）→ 决策的电平
        //   k_measured/settled = throttled 窗口是否同质（验收与 w 表的准入依据）
        // 读取纪律：gen -> 字段 -> gen 一致（producer 最后写 gen）。
        // v0.1.134：删掉了 cap_hi / cap_bind 两个只赋值不消费的中间量（I2 的钳位
        // 只影响 cap_hi 自己，等于空操作）。
        bool   cap_ok = false;
        double cap_lo = 0.0;
        UINT   cap_wait_pct = 100u;
        // v0.1.137：`cap.free_*`（自由速率）已从协议里删除 —— 决策只读 work。
        double cap_busy_ms = 0.0;
        double cap_work_ms = 0.0, cap_wait_ms = 0.0, cap_out_ms = 0.0;
        UINT   cap_work_n = 0;
        UINT   cap_k_meas = 0;
        UINT   cap_settled = 0;
        uint32_t cap_pub_qpc = 0;      // v0.1.145：这一版 cap 的发布时刻（QPC ms）
        if (df_sync_ok() && g_df_sync->cap.valid == mgpu::kDfSyncCapability) {
            const uint32_t g0     = g_df_sync->cap.gen;
            const uint32_t cap_q  = g_df_sync->cap.qpc_ms;
            const uint32_t lo100  = g_df_sync->cap.lo_hz_x100;
            const uint32_t wf     = g_df_sync->cap.wait_frac_pct;
            const uint32_t busyp50 = g_df_sync->cap.busy_p50_us;
            const uint32_t kmeas   = g_df_sync->cap.k_measured;
            const uint32_t settled = g_df_sync->cap.settled_ms;
            // v0.1.116：work / wait / outside（三个时间戳的分解）
            const uint32_t workus  = g_df_sync->cap.work_p50_us;
            const uint32_t waitus  = g_df_sync->cap.wait_p50_us;
            const uint32_t outus   = g_df_sync->cap.outside_p50_us;
            const uint32_t workn   = g_df_sync->cap.work_n;
            const uint32_t g1     = g_df_sync->cap.gen;
            if (g0 == g1 && lo100 > 0u) {
                const double now_q = qpc_ms();
                const double age = (now_q >= static_cast<double>(cap_q))
                                       ? (now_q - static_cast<double>(cap_q)) : 1.0e9;
                if (age < 3000.0) {                  // >3 s 的样本当过期（场景已变）
                    cap_lo = static_cast<double>(lo100) / 100.0;
                    cap_wait_pct = wf;
                    cap_busy_ms = static_cast<double>(busyp50) / 1000.0;
                    cap_k_meas = kmeas;
                    cap_settled = settled;
                    cap_work_ms = static_cast<double>(workus) / 1000.0;
                    cap_wait_ms = static_cast<double>(waitus) / 1000.0;
                    cap_out_ms  = static_cast<double>(outus) / 1000.0;
                    cap_work_n  = workn;
                    cap_pub_qpc = cap_q;       // v0.1.145：样本的发布时间
                    cap_ok = (cap_lo > 1.0);
                }
            }
        }


        // v3.2/A16（第六轮 R1 实测）：`cur` 必须反映**实际生效**的 k。
        // FG 关掉时 XeFG 的 g_fg_interp_actual 仍停在最后一档（1），于是 cur 恒为 2、
        // 而决策恒为 k=1 → 每 3 s 一次假的 "2->1" 换档（60 s 里 20 次），
        // 把 K_k_switches、k_switch 事件流和 dwell 全部污染。
        UINT cur = (g_df_no_interp || g_df_fg_off || g_df_1x_mode)
                       ? 1u
                       : ((g_fg_interp_actual >= 1) ? (g_fg_interp_actual + 1) : 2u);
        // v0.1.58（R55）：--df-beat 下 `g_fg_interp_actual` 是**每批变**的张数（3/4 交替），
        // 拿它当 k 会让 content = k x f_est 跟着 ±33% 抖，short/full 计数全乱。
        // 控制器的 k 是**基准档**（= beat 的下限），所以这里用它。
        if (g_df_beat && g_df_beat_kmin >= 1) { cur = g_df_beat_kmin; }
        // v0.1.59（R56）：**交付量用实测平均张数**。beat 下 n 是 3/4 交替，`k x f_est`
        // 会错（k=3 但实际每批 3.43 张）。真机 86 里这两种错法都出现过：
        //   kmin 棘轮 -> content 恒 120（"永远满"）-> 一直想降档；
        //   修掉棘轮后 content 会变成 3x35=105（"永远饿"）-> 又想升到 4（=30x4，用户不要）。
        // 用 Σn/批数 才是真值：3.43 x 35 = 120 = 满。
        {
            static uint64_t s_bf = 0, s_bb = 0;
            const uint64_t dbf = g_df_beat_frames - s_bf;
            const uint64_t dbb = g_df_beat_batches - s_bb;
            s_bf = g_df_beat_frames; s_bb = g_df_beat_batches;
            if (g_df_beat && dbb >= 8) {
                g_df_beat_n_avg = static_cast<double>(dbf) / static_cast<double>(dbb);
            }
        }
        if (cur < 1) { cur = 1; }
        if (cur > kmax) { cur = kmax; }
        static uint64_t s_pn = 0, s_pr = 0, s_pres = 0;
        static ULONGLONG s_ms = 0;
        static bool s_seeded = false;
        if (!s_seeded) {
            s_seeded = true;
            s_pn = g_df_pres_new; s_pr = g_df_pres_rep;
            s_pres = g_frames;    s_ms = now_ms;
        }
        const uint64_t dn    = g_df_pres_new - s_pn;
        const uint64_t dr    = g_df_pres_rep - s_pr;
        const uint64_t dpres = g_frames - s_pres;
        const ULONGLONG dt_ms = (now_ms > s_ms) ? (now_ms - s_ms) : 0;
        s_pn = g_df_pres_new; s_pr = g_df_pres_rep;
        s_pres = g_frames;    s_ms = now_ms;
        double rep = std::min(0.95, std::max(0.0, g_df_rep_frac));
        // 门槛 8：探针之后那一拍只有 ~350 ms（`next_ms = now_ms + 350`），
        // 34 fps 下约 12 个样本、23 fps 下约 8 个 —— 门槛 20 会让这些拍退回 EMA。
        if ((dn + dr) >= 8 && dt_ms >= 300 && dpres > 0) {
            rep = static_cast<double>(dr) / static_cast<double>(dn + dr);
            g_df_rep_exact  = rep;
            g_df_k_meas     = static_cast<double>(dpres) /
                              static_cast<double>(dn + dr);
        } else {
            // 样本不足（菜单/加载/刚启动）：清掉"精确值"，让下游回退 EMA
            g_df_rep_exact = -1.0;
        }
        // v0.1.60（R57）：distinct 也在这里算 —— 原来它在 AIMD 块里，k-pin/beat 下
        // AIMD 被短路，K_rep_exact_pct 就恒为 -1、K_distinct_hz 恒为 0（真机 87 里
        // 所有窗都是 -1，分析时看不到重复帧）。dn = 出新批次的 Present 次数，
        // 每批出 cur 张。
        if ((dn + dr) >= 8 && dt_ms >= 300) {
            const double out_per_batch = g_df_1x_mode ? 1.0 : static_cast<double>(cur);
            g_df_distinct_hz = static_cast<double>(dn) * out_per_batch *
                               1000.0 / static_cast<double>(dt_ms);
        } else {
            g_df_distinct_hz = 0.0;
        }
        (void)rep;
        UINT k = cur;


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
        // v0.1.67（R64）：TTL 必须跟**实际**间隔走。旧代码用基准周期（8 s）+15 s，
        // 一旦自适应退避到 20–60 s，f_cap 会在两次探针之间过期，决策退回被 credit
        // 塑形的中位数。现在用当前探针间隔（max(实际, 基准)）+15 s。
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
        // v0.1.56（R53）：分母换成 `f_est`（游戏时钟跨度，±0.34%）。
        // 旧代码用 `input_interval_ms()` = WGC `SystemRelativeTime` 的 EMA，那个时间戳
        // **量化到整 vblank**：43 fps 的 23.3 ms 会被读成 25.0（120 Hz 面板），
        // 于是 waitShare 有 ±7% 的系统偏差，正好落在 0.15 / 0.30 两个阈值上。
        // `--input-ms` 显式覆盖时仍尊重覆盖值（那是用户故意造假数据做实验）。
        const double f_now = (f_est > 1.0 && g_input_ms_override <= 1.0)
                                 ? f_est
                                 : (1000.0 / std::max(1.0, input_interval_ms()));
        const double wait_share = df_sync_ok()
                                      ? (static_cast<double>(g_df_sync->bp_wait_us_ema) * 1e-6 * f_now)
                                      : -1.0;
        // v0.1.30（R28）：把 waitShare 交给 140（frameRenderTime 的等待修正）与欠供归因。
        g_df_wait_share = wait_share;

        // ====================================================================
        // v0.1.56（R53）原计划：**机会式能力采样**（游戏没在等我们时把 f_est 当能力）。
        // v0.1.57（R54）**实测证伪，已删除**：
        //   真机 81（0.1.56）117 窗里 `K_f_cap_opp_n` 恒为 **0** —— 因为 credit 一旦在
        //   节流，`pending` 就稳定在目标深度（实测 2-4），`waitShare` 也恒在 0.4-0.6
        //   （`K_bp_wait_us` 12-31 ms / I_game 25 ms）。**不存在"我们没在限流"的时刻**，
        //   所以也**不存在**零扰动的无删失样本。想拿到能力，只能靠探针（主动放开 credit）。
        //   这条结论同时解释了为什么 `df_free_rate_frame_hz`（1/(Δt−wait)）会给出 91 fps
        //   而探针实测只有 45：`wait` 不是可加的空闲时间，扣掉它就是纯高估。
        // ====================================================================
        if (k < 1) { k = 1; }
        // k=1 只在 --df-allow-1x 下合法（它就是关帧生成）；否则夹到 2。
        // v0.1.18：画质阶梯 L2 在 !allow_1x 时已整条跳过（见上面约束 ⑤），所以这里
        // 不再承担“把 1 夹成 2”的语义，只作为最后一道防御（其它路径也不许请求 1x）。
        if (k < 2 && !g_df_allow_1x) { k = 2; }
        if (k > kmax) { k = kmax; }

        // 阶段 B1：k=1 就是"关掉帧生成"，presenter 的 tick 会跟着变成 1 个 vblank。
        // v0.1.76（R73）：k=1 统一成状态机的 force_off -> OFF，所以这里只维护标志。
        //   · 允许在 1X 里**清除**它：否则菜单期间置上的 fg_off 会把状态钉死在 OFF
        //     （force_off 一直为 true，回来也进不了 RUN）。
        //   · **置位**只在非 1X 做，并用 fg_set_enabled，让 g_df_fg_enabled 与真实的
        //     SetEnabled 状态一致（否则状态机进出 OFF/RUN 时会重复调用一次）。
        const bool want_fg_off = (k == 1);
        if (!want_fg_off) {
            g_df_fg_off = false;
        } else if (!g_df_1x_mode && !g_df_fg_off) {
            g_df_fg_off = true;
            const bool ok = fg_set_enabled(false, "df k=1");
            logf_("[lock] df 1x: frame generation OFF (k=1 -> %s); C=%.0f, f=%.2f\n",
                  ok ? "applied" : "FAILED", c_hz, c_hz / static_cast<double>(k));
        }

        // 决策轨迹：每秒一条进 events.jsonl（f_cap/来源/k/pending/waitShare/kd/fg）。
        // 以前只有换档才留痕，"稳定的一场"离线看不出控制器在算什么。
        {
            static ULONGLONG told_dec_ms = 0;
            if (now_ms - told_dec_ms >= 1000) {
                told_dec_ms = now_ms;
                dm_event_decision((cap_work_n >= 8u) ? (1000.0 / cap_work_ms) : 0.0,
                                  (cap_work_n >= 8u) ? "w" : "none",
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
            const double level_hz = (cap_work_n >= 8u && cap_work_ms > 0.2)
                                        ? (1000.0 / cap_work_ms) : cap_lo;
            const double in_ms = (level_hz > 1.0) ? (1000.0 / level_hz)
                                                  : (tick_ms / static_cast<double>(k));
            const double room = static_cast<double>(g_df_latency_budget_ms) - tick_ms;
            int q = (in_ms > 0.5) ? static_cast<int>(room / in_ms) : 1;
            if (q < 1) { q = 1; }
            if (q > 4) { q = 4; }
            g_df_kernel_depth_eff = static_cast<UINT>(q);
        }
        // v0.1.39（R37）：**k=2 时关掉深度门**。
        // 真机 df_36 的 k=2 段：credit 已经放宽到 61.2（> 游戏自己的 60），但深度门
        // （pending<=2）仍会在 pending 触顶的那一帧扣住 Present —— 游戏错过 vblank，
        // 掉进 30 fps 半速并自稳（实测 4.6-9.3 s 一直是 31 fps、rep=19-20）。
        // 关掉它以后，领先量由槽位信用的 slots 兜住（不会被门扣，也不会跑飞）。
        if (k <= 2) { g_df_kernel_depth_eff = 0; }
        // v0.1.101：1X / FG-off 里深度门也不该存在（1X 是纯透传）。
        if (g_df_1x_mode || g_df_fg_off) { g_df_kernel_depth_eff = 0; }

        // v0.1.99a：actuator 写盘**移到 pin/apply 之后**（见本函数下方）。
        // 旧位置在这里：先写 df_k 再 pin -> credit 永远比 interp 晚一档；配合 dwell
        // 冻结整拍，就形成"3 s 一跳、输出在 61/245 fps 之间"的极限环（96_cap）。

        // v0.1.118：**面板网格时钟**。速率只能由面板定义（槽位 ack 是"消费确认"，
        // 会 145/s 也会 5/s）。这里每 500 ms 发布一次：一个刷新周期 + 一个 vblank 相位。
        // 生产者据此做绝对网格（due = phase + n*k*period），槽位降级为安全边界。
        {
            static ULONGLONG s_pace_ms = 0;
            static uint32_t  s_pace_gen = 0;
            // v0.1.194：DwmGetCompositionTimingInfo 是**同步 COM 调用**，跑在呈现线程上。
            // 每 500 ms 一次会在菜单/合成繁忙时卡住上屏（周期性掉帧 + 菜单迟滞）。
            // 生产者只用 refresh_hz（本地重算 period，且不用 phase），所以这里降为 10 s 碰一次 DWM，
            // 其余时间复用缓存值。要彻底消除，可把这次查询挪到独立线程（本工程未用 std::thread）。
            static ULONGLONG s_dwm_ms = 0ull;
            static uint64_t  s_dwm_per = 0ull, s_dwm_phase = 0ull;
            if (df_sync_ok() && (s_pace_ms == 0 || now_ms - s_pace_ms >= 500ull)) {
                s_pace_ms = now_ms;
                if (s_dwm_ms == 0ull || now_ms - s_dwm_ms >= 10000ull) {
                    s_dwm_ms = now_ms;
                    DWM_TIMING_INFO ti{};
                    ti.cbSize = sizeof(ti);
                    if (SUCCEEDED(DwmGetCompositionTimingInfo(nullptr, &ti)) &&
                        ti.qpcRefreshPeriod != 0ull) {
                        s_dwm_per   = static_cast<uint64_t>(ti.qpcRefreshPeriod);
                        s_dwm_phase = static_cast<uint64_t>(ti.qpcVBlank);
                    }
                }
                uint64_t per = s_dwm_per, phase = s_dwm_phase;
                // v0.1.119：**必须钉在标称刷新率上**。VRR 下 DWM 的 qpcRefreshPeriod 会跟着
                // 内容变（96_cap 实测 8333 -> 12255 -> 8842 µs），拿它当网格会让 tick 抖动、
                // 甚至算出一个 490 ms 的"一拍"把游戏冻住。DWM 只在 ±5% 内被采纳（更精细）。
                // v0.1.168：**"标称"必须是面板的最大刷新率，不是当前 DEVMODE。**
                //
                // `g_refresh_hz` 来自 EnumDisplaySettings.dmDisplayFrequency。VRR 面板上它
                // 返回的是**当前**刷新率 —— 真机 02:07 那轮它拿到了 **117 Hz**，于是
                //   per_nom = 8531 µs（而不是 8333）→ tick = 2×8531 = 17.06 ms
                //   → I_game_ms 17.20、批间距 18.7、输出 105.9、20% 的批变 3 vb
                // 而我的 ±0.5% 门以为 8531 就是标称，照单全收。这就是"掉帧回来了"。
                //
                // 现在：把报告的刷新率**吸附到标准档位**（117 → 120，59.9 → 60），
                // 并允许 `--df-refresh=N` 显式指定。
                double hz = (g_refresh_hz > 0u) ? static_cast<double>(g_refresh_hz) : 120.0;
                if (g_df_refresh_hz > 0u) { hz = static_cast<double>(g_df_refresh_hz); }
                else {
                    // v0.1.169：优先用"面板能力上限"（枚举所有模式的最大刷新率）。
                    // dmDisplayFrequency 在 VRR 面板上是**当前**值（真机拿到过 117 和 60），
                    // 把它当标称会让网格跟着内容走。
                    const UINT mx = df_panel_max_refresh();
                    if (mx >= 20u) { hz = static_cast<double>(mx); }
                }
                {
                    static const double kStd[] = { 24, 30, 48, 50, 60, 72, 75, 90, 100,
                                                   120, 144, 165, 180, 240, 360 };
                    double best = kStd[0];
                    double best_d = 1e9;
                    for (double s : kStd) {
                        const double d = (s > hz) ? (s - hz) : (hz - s);
                        if (d < best_d) { best_d = d; best = s; }
                    }
                    // 只在 5% 以内吸附（117→120 是 2.5%）；更远的说明是自定义时序，保留原值。
                    if (best_d <= 0.05 * hz) { hz = best; }
                    static double s_told_hz = 0.0;
                    if (s_told_hz != hz) {
                        s_told_hz = hz;
                        logf_("[lock] df pace: nominal refresh = %.0f Hz (current mode %u Hz,"
                              " panel max %u Hz)\n",
                              hz, g_refresh_hz, df_panel_max_refresh());
                    }
                }
                const double freq_now = static_cast<double>(df_qpc_freq());
                // v0.1.121：**一个刷新的 QPC ticks = freq / hz**（原来写成 freq*1000/hz，
                // 把 8.33 ms 算成 8.33 s；生产者的 2–50 ms 合法性检查把它挡掉，于是
                // grid 永远为 0、退回 34 ms 超时的槽位信用 -> 96_cap 里 21 fps 抖动）。
                const uint64_t per_nom = (freq_now > 0.0 && hz > 1.0)
                                             ? static_cast<uint64_t>(freq_now / hz + 0.5)
                                             : 0ull;
                // v0.1.164：**网格周期不能跟着 VRR 漂**。
                //
                // DWM 的 qpcRefreshPeriod 在 VRR 下等于"当前实际刷新率"，而实际刷新率又
                // 是**我们的内容速率**塑造出来的 —— 于是形成第二层反馈：
                //   网格 16.667 -> 内容 120.0 -> 面板 120.0 -> DWM 8.333（稳定）
                //   但只要有 1% 扰动：内容 118.4 -> 面板 118.4 -> DWM 8446 µs
                //   -> 网格 16.89（0.1.162 实测 I_game_ms p50 = 16.89）-> 内容 118.4 固定住
                // 那就是"内容 118.4 fps 贴在 120 Hz 面板上"的 beat（每 50 帧多 1 个 vblank）。
                // 0.1.119 的 ±5% 窗口允许这个漂移（114–126 Hz 全收），等于把面板的抖动
                // 灌进了渲染卡的节拍。
                //
                // 现在：只在 ±0.5%（≈0.04 ms）内采纳 DWM 的值（用来吸收 EDID 的 119.88 vs 120
                // 这类静态误差），否则**钉回标称**。VRR 的"吸收欠供"由呈现侧的补齐负责
                // （0.1.163 的 reuse），不该由渲染卡的输入速率承担。
                const double per_nom_d = static_cast<double>(per_nom);
                if (per_nom != 0ull) {
                    const double ratio = (per != 0ull)
                                             ? (static_cast<double>(per) / per_nom_d)
                                             : 0.0;
                    g_df_dwm_vb_us = (per != 0ull)
                        ? (static_cast<double>(per) * 1e6 / freq_now) : 0.0;
                    if (ratio < 0.995 || ratio > 1.005) {
                        per = per_nom;
                        static ULONGLONG s_told_vrr_ms = 0;
                        if (s_told_vrr_ms == 0 || now_ms - s_told_vrr_ms >= 10000ull) {
                            s_told_vrr_ms = now_ms;
                            logf_("[lock] df pace: DWM vblank %.3f ms (%.1f Hz) is outside"
                                  " +-0.5%% of nominal - keeping the grid at %.3f ms"
                                  " (VRR follows the content; the grid must not)\n",
                                  g_df_dwm_vb_us / 1000.0,
                                  (g_df_dwm_vb_us > 0.0) ? (1e6 / g_df_dwm_vb_us) : 0.0,
                                  static_cast<double>(per_nom) * 1000.0 / freq_now);
                        }
                    }
                } else {
                    per = 0ull;
                }
                // v0.1.134：**批间距来自我们的 Present 序列**，不是"每 500 ms 采一次
                // presented_qpc"。旧写法把 500 ms 的采样间隔当成批间距，又被
                // `d < 100000`（按 µs 写的阈值，实际比较 QPC ticks）挡掉 ——
                // 于是 measured_batch / K_pace_meas_us 恒为 0，而它本来是
                // "网格有没有真的落到面板上"的唯一自检。
                const uint64_t meas = df_batch_p50_us(df_qpc_freq());
                ++s_pace_gen;
                g_df_c_nominal = hz;
                g_df_sync->pace.state           = g_df_pub_state;
                g_df_sync->pace.k               = g_df_pub_k;
                g_df_sync->pace.refresh_hz      = static_cast<uint32_t>(hz + 0.5);
                g_df_sync->pace.qpc_period      = per;
                g_df_sync->pace.qpc_phase       = phase;
                g_df_sync->pace.measured_batch  = meas;
                g_df_sync->pace.gen             = s_pace_gen;
                g_df_sync->pace.valid           = mgpu::kDfPaceClockValid;
                g_df_pace_period_us = static_cast<double>(per) * 1e6 /
                                      static_cast<double>(df_qpc_freq());
                g_df_pace_meas_us = static_cast<double>(meas);
                g_df_batch_ms = static_cast<double>(meas) / 1000.0;
            }
        }

        // v0.1.116：三个时间戳的恒等式自检（work + wait + outside == period）。
        // 这是节流与测量"解耦成功"的判据：偏离 >10% 说明某个标记没落在预期位置。
        if (cap_ok && cap_work_n >= 8u) {
            static ULONGLONG s_id_ms = 0;
            if (s_id_ms == 0 || now_ms - s_id_ms >= 15000ull) {
                s_id_ms = now_ms;
                const double sum = cap_work_ms + cap_wait_ms + cap_out_ms;
                const double per = cap_busy_ms + cap_out_ms;   // busy 已含 work+wait
                const double dev = (per > 0.1) ? (100.0 * (sum - per) / per) : 0.0;
                logf_("[lock] df cap: work=%.2f wait=%.2f out=%.2f (sum=%.2f, period=%.2f,"
                      " %+.1f%%) -> work_hz=%.1f, k=%u%s\n",
                      cap_work_ms, cap_wait_ms, cap_out_ms, sum, per, dev,
                      (cap_work_ms > 0.05) ? (1000.0 / cap_work_ms) : 0.0, k,
                      (dev > 10.0 || dev < -10.0) ? "  <== identity broken" : "");
            }
        }

        // ===================== v0.1.125：k = FIFO 的众数 ==========================
        // 能力已经可以准确测出（cap = 1000/w_med），所以**直接算最优 k**，投票只负责去抖：
        //     k_opt = clamp(round(C/cap), 2, kmax)
        //     若 k_opt·cap < 0.90·C  ->  k_opt += 1        （欠供不超过 10%）
        // 每个控制拍（0.5 s）产出一个 k_opt 压入 FIFO（**容量 8 = 4 s**），k = mode(FIFO)；
        // mode ≠ 当前 k 连续 2 拍才换档。
        // v0.1.134：FIFO 从 32 改成 8。32 票 × 500 ms 意味着众数翻转要 17 票 ≈ **8.5 s**，
        // 而 c 的精度是 ~1% —— 那个滤波器滤掉的不只是抖动，还有整段响应。
        {
            // ================= v0.1.148：整体时态 ==================================
            // 手工流程：关 consumer → 调画质 → **等画面稳定** → 选档 → 开 consumer 持续。
            // 这里把它变成一个三态机（消费者唯一拥有，生产者只读 `pace.state`）：
            //   kMeasure : 测量窗 —— k=1（FG 关、无反压），生产者**只在此态采集 w**。
            //              退出条件 = 游戏自身帧率**稳定**（== 手工的"等画面稳定"）。
            //   kRun     : 持续态 —— k 已应用、反压开、不采集。直到下一个事件。
            //   kState1x : 直通    —— 菜单/加载（FSM 决定）。
            // 事件（启动 / render-size 变）→ MEASURE；普通 1X 退出且 render-size 没变
            // → 直接回 RUN（不测量、不换档、不触发 XeFG 重编译）。
            enum { kRun = 0, kMeasure = 1, kState1x = 2 };
            static UINT      s_phase = kState1x;
            static ULONGLONG s_meas_ms = 0;        // 进入 MEASURE 的时刻（超时用）
            static double    s_fin[4] = {};        // 最近 4 个游戏帧间隔（稳定性判据）
            static UINT      s_fin_n = 0, s_fin_i = 0;
            static UINT      s_was_1x = 0;         // 1X 边沿检测
            static uint64_t  s_regime = 0xFFFFFFFFFFFFFFFFull;
            static ULONGLONG s_told = 0;           // RUN 行的限流
            static UINT      s_had_real = 0;       // 是否已拿到过真实渲染尺寸
            static UINT      s_grid_gen = 0;   // 网格世代（换档或清环时 +1，生产者据此重锚）
            static ULONGLONG s_run_since = 0;
            // v0.1.134：`s_cap_k` / `s_cap_k_ms` 已删除（只写不读，注释自认"历史遗留"）。

            // regime：**用户改画质 / 渲染尺寸**的变化（真正的"场景重建"）。
            const UINT rw = (g_df_frame_render_w >= 256u) ? g_df_frame_render_w
                                                          : g_ctl->producer.render_w;
            const UINT rh = (g_df_frame_render_h >= 256u) ? g_df_frame_render_h
                                                          : g_ctl->producer.render_h;
            const bool have_real = (g_df_frame_render_w >= 256u);
            const uint64_t regime =
                static_cast<uint64_t>(rw & 0xFFFFu) |
                (static_cast<uint64_t>(rh & 0xFFFFu) << 20);

            // ======== v0.1.173：**三态机，所有权只在本函数** ========
            //
            // 输入（只是输入，不是状态）：
            //   want_1x      游戏门控要求直通（g_df_1x_mode，门控侧已去抖 300 ms）
            //   size_event   渲染尺寸变化
            //
            // 规则（全部在这里，别处不再写 s_phase）：
            //   1) want_1x -> 立刻进 1X（k 冻结）
            //   2) 退出 1X 需连续 100 ms 不再 want_1x（去抖），然后
            //        · 距上次决策 >= 3 s -> MEASURE（重新测量）
            //        · 否则              -> RUN（保持 k，不重测：菜单抖动不触发 2 s 冻结）
            //   3) size_event -> MEASURE（真实重建，不受 3 s 限制）
            //   4) MEASURE 内：游戏帧率稳定（4 拍极差 <5%）或 8 s 超时 -> DECIDE 一次 -> RUN
            //
            // 生产者读到的只有三态：1X / MEASURE / RUN（pace.state），它据此决定
            // "等不等"（只有 RUN 等）与"采不采"（只有 MEASURE 采）。
            {
                const UINT     want_1x = g_df_1x_mode ? 1u : 0u;
                const uint64_t meass = 3000ull;      // 最小重测间隔
                static ULONGLONG s_fg_quiet_ms = 0;

                auto enter_measure = [&](const char* why) {
                    s_phase    = kMeasure;
                    s_meas_ms  = now_ms;
                    s_fin_n    = 0; s_fin_i = 0;
                    ++s_grid_gen;
                    df_batch_reset();
                    if (df_sync_ok()) { g_df_sync->pace.shift_gen = s_grid_gen; }
                    logf_("[lock] df k: MEASURE (%s) - k stays %u, no backpressure\n",
                          why, g_df_k_applied);
                };

                // (3) 渲染尺寸变化 = 真实重建
                if (regime != s_regime) {
                    const bool first = (s_regime == 0xFFFFFFFFFFFFFFFFull);
                    const bool adopt_only = (s_had_real == 0u) && have_real;
                    if (have_real) { s_had_real = 1u; }
                    s_regime = regime;
                    if (!first && !adopt_only && !want_1x) {
                        logf_("[lock] df k: event - render %ux%u changed\n", rw, rh);
                        enter_measure("render size");
                    }
                }

                // (1)(2) 1X 输入 + 去抖 + 是否值得重测
                if (want_1x) {
                    s_phase = kState1x;
                    s_fg_quiet_ms = 0ull;
                } else if (s_phase == kState1x) {
                    if (s_fg_quiet_ms == 0ull) { s_fg_quiet_ms = now_ms; }
                    if (now_ms - s_fg_quiet_ms >= 100ull) {
                        const bool due = (g_df_last_decide_ms == 0ull) ||
                                         (now_ms - g_df_last_decide_ms >= meass);
                        if (due) {
                            enter_measure("1X->FG");
                        } else {
                            s_phase = kRun;
                            static ULONGLONG s_told_skip = 0;
                            if (s_told_skip == 0 || now_ms - s_told_skip >= 10000ull) {
                                s_told_skip = now_ms;
                                logf_("[lock] df k: 1X->FG within %llu ms of the last"
                                      " decision - keeping k=%u (no re-measure)\n",
                                      static_cast<unsigned long long>(meass),
                                      g_df_k_applied);
                            }
                        }
                    }
                }
            }

            const bool run_mode = (!g_df_1x_mode && g_df_fg_state == kDfFgRun) &&
                                  (g_df_pace_idle == 0) && !g_df_fg_off;
            const UINT kkmax = static_cast<UINT>(kmax);
            const double vb_ms = (c_hz > 1.0) ? (1000.0 / c_hz) : 8.333;

            // ================= 决策核：`w` 是唯一凭据（0.1.128/0.1.133 的形态）=========
            // 依据（DECISION_CORE_AUDIT §7.3 / CAPABILITY_INTERVAL §2 的 I1）：
            //   节流只让 GPU 在**帧间**空转，帧内工作量不变
            // 所以 `w = endw − begin` 在节流中依然在测同一个物理量，而
            // `f_est` / `1/(Δt−wait)` / 交付率 / PDH / 自由速率 都被我们自己的塑形污染
            // （R54：`1/(Δt−wait)` 高估 ~2×；PDH 有 1.99× 前科）。
            //
            //   可行 ⇔ 这一帧的活能塞进 k' 格的预算   w(k') ≤ k'·vblank/out_min
            //   k_opt = min{ k' ∈ [2,kmax] : 上式成立 }
            //   k = mode(FIFO(k_opt))，众数连续 2 拍且过 dwell 才改
            //
            // **除了这个判据，没有任何第二个凭据**：不再有"输出欠供就升档"、不再有
            // "定期试降"。它们在真机上会与 w 的结论打架（0.1.135 的 60x2↔40x3 抖动、
            // DLAA 的 2 s x2 凹陷都是这么来的）。去抖只由**众数 + 2 拍确认 + dwell** 承担。
            const double w_med = (cap_work_n >= 8u) ? cap_work_ms : 0.0;
            const bool w_ok = (w_med > 0.2);
            if (run_mode) { if (s_run_since == 0ull) { s_run_since = now_ms; } }
            else          { s_run_since = 0ull; }

            // ================= v0.1.148：MEASURE 态（= 手工流程的"等画面稳定"）======
            // 启动 / render-size 变化 → 进入 MEASURE：**k=1、无反压**，等游戏自身帧率
            // 稳定后再采样。k=1 的两个好处：① 输出 = 游戏自身帧率（不会过请求面板）；
            // ② w 只含游戏帧的成本，与"我们选了几档"无关 —— 这正是手工流程里
            // "关掉 consumer、调画质、等到画面稳定、再选档"的自动化。
            // 启动时的第一次 FSM RUN 本身就是一次 1X→FG 切换（`g_df_1x_mode` 启动即 true），
            // 所以不需要单独的"启动测量"分支 —— 决策时点只有一处，避免两套流程打架。
            // 游戏自身帧间隔（k=1 时与我们的 credit 无关）：用 cap.lo_hz 反推。
            const double game_per_ms = (cap_lo > 1.0) ? (1000.0 / cap_lo) : 0.0;
            if (s_phase == kMeasure && game_per_ms > 0.5) {
                s_fin[s_fin_i] = game_per_ms;
                s_fin_i = (s_fin_i + 1u) & 3u;
                if (s_fin_n < 4u) { ++s_fin_n; }
            }
            bool meas_stable = false;
            // v0.1.153：**3 个样本**就够（1.5 s），不必等 4 个（2.0 s）。
            // 生产端 500 ms 发布一次，4 个样本是 2.0 s —— 启动爬升与每次切档都白等
            // 0.5 s（真机日志里每次都是 `settled 2000ms`，说明稳定判据一直是约束项）。
            // 判据本身不放宽：仍是"极差/中位 < 5%"。
            if (s_fin_n >= 3u) {
                double lo = s_fin[0], hi = s_fin[0];
                for (UINT i = 1; i < s_fin_n && i < 4u; ++i) {
                    if (s_fin[i] < lo) { lo = s_fin[i]; }
                    if (s_fin[i] > hi) { hi = s_fin[i]; }
                }
                const double mid = 0.5 * (lo + hi);
                meas_stable = (mid > 0.5) && ((hi - lo) <= 0.05 * mid);
            }
            const bool meas_timeout = (s_meas_ms != 0ull) && (now_ms - s_meas_ms >= 8000ull);
            const bool meas_ready = (s_phase == kMeasure) && (meas_stable || meas_timeout);
            // 样本：MEASURE 态生产者才会填这个环（DfPaceClock::state）
            const bool meas_sample = (s_phase == kMeasure) && w_ok && (cap_work_n >= 16u) &&
                                     !g_df_gate_starved;
            g_df_c_ms = w_med;                        // 本拍用于选档的成本（= w）
            const double out_hz = (g_df_batch_ms > 0.5 && k >= 1u)
                                      ? (static_cast<double>(k) * 1000.0 / g_df_batch_ms)
                                      : 0.0;

            // v0.1.173：SHIFT 已删除；这个镜像只表示"正在 MEASURE"。
            g_df_shift = (s_phase == kMeasure) ? 1u : 0u;
            // v0.1.160：每档 w 表已删除（它是"用当前档的 w 判断别的档"的产物，
            // 而现在的决策只读 MEASURE 态那一份 w）。

            // ================= v0.1.148：MEASURE -> DECIDE -> RUN ===================
            //
            // 决策只在 MEASURE 退出时做一次，用 MEASURE 态采到的 w（k=1，纯游戏成本）：
            //     可行   w ≤ k' · vblank / out_min      ⇔  k' ≥ out_min·C·w/1000
            //     k_opt = min{ k' : 可行 }  = ceil(out_min·C·w/1000)
            // 这一条同时把"插值成本"隐含掉了：多插一帧虽然让每输入帧更贵，但输出也多
            // 一帧 —— 实测 DLAA k=1→k=2 输出 117~119、Quality k=2 输出 ~110，都与它一致。
            //
            // RUN 期间**不换档**：事件之间没有新的干净 w；每次换档代价 0.7 s 的 66% 凹陷；
            // 突然变重的场景交给 VRR。
            int  k_new = static_cast<int>(k);
            const char* why = "run";
            {
                if (!run_mode) {
                    why = "1x";
                    g_df_k_opt = 0u;
                    s_phase = kState1x;
                } else if (s_phase == kMeasure) {
                    why = "measure";
                    if (meas_ready) {
                        if (!meas_sample) {
                            // 稳定了但还没有样本（超时才会走到）：不改档，只留一行。
                            if (meas_timeout) {
                                logf_("[lock] df k: MEASURE gave up after %llums without a"
                                      " sample (k stays %u)\n",
                                      static_cast<unsigned long long>(now_ms - s_meas_ms), k);
                                s_phase = kRun;
                            }
                        } else {
                            // **唯一判据**：k 只由 w 决定（040 的 df_k_from_w）
                            const int kopt = static_cast<int>(
                                df_k_from_w(w_med, c_hz, g_df_out_min, 2u, kkmax));
                            why = "decide";
                            g_df_k_opt = static_cast<UINT>(kopt);
                            logf_("[lock] df k: DECIDE k=%u -> %d (w=%.1fms, game %.1fms=%.1ffps,"
                                  " settled %llums%s, samples=%u) -> k=%d\n",
                                  k, kopt, w_med, game_per_ms,
                                  (game_per_ms > 0.5) ? 1000.0 / game_per_ms : 0.0,
                                  static_cast<unsigned long long>(now_ms - s_meas_ms),
                                  meas_stable ? "" : " TIMEOUT", cap_work_n, kopt);
                            if (kopt != static_cast<int>(k)) { k_new = kopt; }
                            g_df_last_decide_ms = now_ms;
                            s_phase = kRun;
                        }
                    }
                } else {
                    why = "run";      // RUN：什么都不做，直到下一个事件
                }
            }


            // v0.1.148：把本拍的时态发布出去（0=RUN 1=MEASURE 2=1X，与协议常量同值）
            g_df_state = static_cast<uint32_t>(s_phase);

            // v0.1.127：进入 SHIFT 时态（决策冻结、网格重锚）
            // v0.1.134：同时清空批间距环 —— 换档后的显示节奏是新的。
            // v0.1.173：SHIFT 态删除 —— 换档只剩这一件事：作废旧批间距 + 网格重锚。
            auto apply_k = [&]() {
                ++s_grid_gen;
                df_batch_reset();
                if (df_sync_ok()) { g_df_sync->pace.shift_gen = s_grid_gen; }
            };

            // ---- v0.1.160：执行。决策只由 w 得出，这里只做夹取 + 跳档 ----------------
            // （预算窗 / 冷却 / 滞回 全部删除：决策只在事件发生，事件之间不换档，
            //   所以"限制换档频率"这类机制没有存在必要，只会变成第二个判据。）
            if (!run_mode) {
                k_new = static_cast<int>(k);      // 1X / 菜单：档位保持不动
            } else {
                if (k_new > static_cast<int>(kkmax)) { k_new = static_cast<int>(kkmax); }
                if (k_new < 2) { k_new = 2; }
            }
            if (k_new != static_cast<int>(k)) {
                logf_("[lock] df k: %u -> %d (%s, w=%.1fms b%d=%.1f out=%.1f)\n",
                      k, k_new, why, w_med, k_new,
                      df_k_budget_ms(static_cast<UINT>(k_new), vb_ms, g_df_out_min), out_hz);
                k = static_cast<UINT>(k_new);
                apply_k();                        // 清批间距环 + 网格重锚
                s_phase = kRun;                   // 一个事件只决策一次
                if (df_sync_ok()) { g_df_sync->pace.k_target = 0u; }
            } else if (s_told == 0 || now_ms - s_told >= 5000ull) {
                s_told = now_ms;
                // b = 这一档每输入帧的预算（k·vblank/out_min）；w 超过它才该升档
                logf_("[lock] df k: hold k=%u (w=%.1fms b%u=%.1f out=%.1f kopt=%u"
                      " phase=%s pending=%llu %s)\n",
                      k, w_med, k,
                      df_k_budget_ms(k, vb_ms, g_df_out_min),
                      out_hz, g_df_k_opt,
                      (s_phase == kMeasure) ? "measure" : "run",
                      static_cast<unsigned long long>(pending), why);
            }
        }
        // 硬上限与 1X 合法性，只在决策之后夹取。
        // v0.1.134：`g_df_seal2_until_ms`（k<=2 半速封印）已删除 —— 它从不置位。
        if (g_df_k_max >= 2u && k > g_df_k_max) { k = g_df_k_max; }
        if (k < 2u && !g_df_allow_1x) { k = 2u; }
        if (k > kmax) { k = kmax; }
        // v0.1.101：记下"想要的档位"。1X 里 actuator 是 1（让 producer 自由跑），
        // 但恢复 FG 时必须回到这一档 —— FSM 以前用 interp_actual+1，于是 96_cap 里
        // 1X 期间做出的 k=2 决策被静默丢掉，之后永远是 x4。
        // v0.1.108：**1X/FG-off 时不要覆盖它**。1X 里 `cur` 是 1，写进去会把 k_want
        // 冲成 1/2，于是每次开菜单回来都先掉到 x2、再花 1–2 s 爬回去（真机 96_cap
        // 里 6 次 2->3 全是这个原因，用户体感就是"升降档慢"）。
        if (!g_df_1x_mode && !g_df_fg_off) { g_df_k_want = k; }

        // v0.1.101：1X / FG-off 时不要走 apply 路径（actuator 就是 1，改了也会被
        // fg_set_interp 拒绝）；否则 `k != cur` 每拍都成立，会刷爆 k_switch 事件与 dwell。
        if ((k != cur || last_k == 0) && !g_df_1x_mode && !g_df_fg_off) {
            last_k = k;
            // v3.2/A16：首帧（last_k==0）只是"应用一次当前档"，不算换档 —— 否则
            // 每组都会多出一次假的 `k_switch 3->3`（K_k_switches 从 0 变成 1）。
            const bool really_changed = (k != cur);
            if (really_changed) { ++g_df_k_switches; }
            const UINT prev_k = cur;
            // Applied count (k-1 interpolated frames); the log shows the transition so a
            // steady 3x at a 60 fps limiter is visible as "was 3" instead of looking unchanged.
            // --df-beat 自己按批设张数；c-target 再设一次会互相打架。
            if (!g_df_beat) { fg_set_interp(k - 1, "df c-target", /*quiet=*/true); }
            // ================= v0.1.150：换档 = 一次**整体 reset** =====================
            // 依据（22:41）：MEASURE 期是 credit=1、游戏 86 fps、interp 3；决策后 credit 变
            // C/k、interp 变 k-1 —— 但 XeFG 内部"每批占几个 vblank"的 plan 是从 MEASURE
            // 的输入间隔算出来的，没有重置；实测 k=2 时每批占 3.4 vblank（应该 2.0）→
            // 输出 71 fps、渲染卡闲置；k=3 恰好落在 3.0 才看起来正常。
            // 手工流程里"关 consumer → 选档 → 开 consumer"本来就是一次整体重置；
            // 我们要自动化它，就必须在决策点把管线也归零：
            //   · 丢弃 ready 里 MEASURE 期抓的批次（它们是旧 interp/旧 plan 的）；
            //   · 清空 presenter 锚点与批间距环；
            //   · 插值张数强制重写（fg_set_interp 带 force，库会按新输入间隔重新规划）；
            //   · 网格重锚（shift_gen 已在决策侧 bump）。
            if (really_changed) {
                const size_t drained = g_df_ready.size();
                // v0.1.160：换档 = **一次整体 reset**（等同手工流程的"关/开 consumer"）。
                //   ① 作废在飞帧：MEASURE 期 credit=1，发布队列里积了 2–3 帧，切到 RUN 后
                //      presenter 是到达驱动，会把这批"上个时态的帧"连着播出去（真机
                //      t=96.4：batch 18.71ms、out 读数 160）。把 presented_seq 推到
                //      pub_seq 就相当于"这批不要了"。
                //   ② 丢弃 ready 里旧 interp 的批次、清 presenter 锚点与批间距环；
                //   ③ **重型重置 XeFG**（SetEnabled(false/true) + force interp）：1 档切换
                //      软重置就够，但跨 2 档（启动那次 3→1）库的 plan 不会重新规划
                //      （mean_vb 3.4 而正常 2.0）。一律重型 —— 每个事件只付一次。
                if (df_sync_ok()) { g_df_sync->presented_seq = g_df_sync->pub_seq; }
                if (g_ctl != nullptr && g_df_sync != nullptr) {
                    g_ctl->df_presented_seq = g_df_sync->pub_seq;
                    g_ctl->df_copied_seq    = g_df_sync->pub_seq;
                }
                for (auto& rq : g_df_ready) { jbuf_give_back(rq.tex); }
                g_df_ready.clear();
                g_df_prep_valid = false;
                g_df_next_tick = 0.0;
                g_df_last_present_ms = 0.0;
                df_batch_reset();
                if (g_fg != nullptr) {
                    fg_set_enabled(false, "df decision reset");
                    if (fg_set_enabled(true, "df decision reset")) {
                        g_fg_interp_force = true;
                        fg_set_interp(k - 1, "df decision reset");
                    }
                }
                logf_("[lock] df reset: k=%u->%d drained=%u batch-ring cleared,"
                      " interp=%ux, XeFG re-init, presenter re-anchored\n",
                      prev_k, k, static_cast<unsigned>(drained),
                      static_cast<unsigned>(g_fg_interp_actual + 1));
            }
            // 事件流：控制面每一次换档都留痕（kind=k_switch），便于离线看 k 的轨迹。
            if (really_changed) {
                dm_event_k_switch(static_cast<int>(prev_k), static_cast<int>(k),
                                  (cap_work_n >= 8u) ? (1000.0 / cap_work_ms) : 0.0,
                                  (cap_work_n >= 8u) ? "w" : "none",
                                  0, f_est, static_cast<double>(cap_wait_pct) / 100.0,
                                  "capability");
                logf_("[lock] df C-target: f=%.2f fps -> k=%u (was %u, C=%.0f,"
                      " input_target=%.2f); applied=%ux max=%ux\n",
                      f_est, k, prev_k, c_hz, c_hz / static_cast<double>(k),
                      g_fg_interp_actual + 1, kmax);
            }
        }

        // v0.1.101：**1X 里 producer 必须完全自由**。
        // 1X 链路只该做「色彩转换 + 码修复」，不该有任何反压。之前的两条耦合：
        //   · df_k=1 虽然不走速率发牌，但仍走 depth 模式（queue_target=1）-> 卡 Present；
        //   · 更早 df_k=4 时直接按 C/k 速率节流 -> 菜单被压到 30 fps（96_cap 实测
        //     igame=35.3ms、1X 窗口 k_credit=4）。
        // 每拍幂等写一次：进入/离开 1X、探针关闭、epoch 重置都不会漏。
        {
            const bool want_bp = !g_df_no_bp &&        // v0.1.182：A/B 可整体关闭反压
                                 !(g_df_1x_mode || g_df_fg_off) &&
                                 (g_df_state == mgpu::kDfStateRun);  // v0.1.148：只在 RUN 反压
            const uint32_t bit = mgpu::kDfFlagBackpressure;
            const bool have = (g_ctl->df_flags & bit) != 0;
            if (have != want_bp) { set_bp(want_bp); }
        }

        // v0.1.99a：**actuator 写盘在这里**（pin/apply 之后、同一个 tick 内）。
        //   以前它写在 pin 之前，credit 目标永远是上一档；再叠加 dwell 冻结整拍，
        //   就得到 96_cap 的 3 s 极限环（interp 与 df_k 永久差 2 档、输出 61↔245）。
        //   现在每一拍都用**本拍最终生效的 k** 写，credit 与 interp 始终一致。
        {
            const double c_eff = c_hz;        // v0.1.160：headroom 已删（生产者不读它）
            // v0.1.101：1X / FG-off 时 credit 必须是 1（producer 走深度模式 -> 游戏自由跑）。
            // 否则菜单/加载期间我们仍按 C/k 节流，拿不到"自由速率"样本（96_cap 实测）。
            const UINT   k_act = (g_df_1x_mode || g_df_fg_off ||
                                  g_df_state != mgpu::kDfStateRun)
                                     ? 1u
                                     : ((g_df_k_want >= 1u) ? g_df_k_want
                                                             : ((k >= 1u) ? k : 1u));
            g_ctl->df_target_out = static_cast<uint32_t>(c_eff + 0.5);
            g_ctl->df_k = k_act;
            g_ctl->df_m = 1;
            g_ctl->df_input_target_x100 = static_cast<uint32_t>(c_eff * 100.0 / k_act + 0.5);
            g_df_k_applied = k_act;
            g_df_pub_state    = g_df_state;
            g_df_pub_k        = k_act;
            g_ctl->df_policy = mgpu::kDfPolicyCTarget;
            if (df_sync_ok()) {
                g_df_sync->target_out   = g_ctl->df_target_out;
                g_df_sync->k            = k_act;
                g_df_sync->m            = 1;
                g_df_sync->kernel_depth = g_df_kernel_depth_eff;   // 诊断
                g_df_sync->flags        = g_ctl->df_flags;
                g_df_sync->policy       = g_ctl->df_policy;
                // v0.1.173：时态与档位**只在这里定稿**，由 pacing 块随 gen 一起发布。
            }
            // 一致性诊断：写进 credit 的 k 必须等于**实际生效**的 interp。
            // 96_cap 的 61↔245 fps 极限环就是这两者长期差 2 档造成的。
            if (!g_df_1x_mode && (g_fg_interp_actual + 1u) != k_act) {
                static ULONGLONG s_told_mis = 0;
                if (s_told_mis == 0 || now_ms - s_told_mis >= 10000) {
                    s_told_mis = now_ms;
                    logf_("[lock] df k: applied=%ux but controller k=%u (credit/interp mismatch)\n",
                          static_cast<unsigned>(g_fg_interp_actual + 1u), k_act);
                }
            }
            // v0.1.160：**在飞上限（Little 定律）已删除** —— 它会成为唯一限定输入速率
            // 的东西，把 credit 网格旁路掉（真机 00:20：K_pending == in_flight_max == 6，
            // 输入率因此被"消费者 present 的时长"钉住，形成 16.67↔25 ms 的双吸引子）。
            // 现在只保留"环容量"作为安全边界，速率由 credit 网格唯一决定。
        }

        // v0.1.137：探针整套已删除（调度、放开 credit、headroom 触发、自由样本环）。
        // 决策只读 `w`，不再需要任何无节流的观测窗口。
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
        if (!g_df_1x_mode) { prefetch_publications(); }   // v0.1.71：1X 不做跨卡预取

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
            const double k = (g_df_no_interp || g_df_fg_off || g_df_1x_mode)
                           ? 1.0
                           : ((g_df_k_want >= 2u)
                                  ? static_cast<double>(g_df_k_want)
                                  : ((g_fg_interp_actual >= 1)
                                         ? static_cast<double>(g_fg_interp_actual + 1) : 3.0));
            // v0.1.43（R41）：周期由**我们自己的时钟**决定（fixed / vrr 两种面板）。
            // idle 判定：超过 g_df_pace_idle_ms 没有新发布 -> 菜单/加载/存档。
            {
                static uint64_t s_last_pub_seen = 0;
                static double   s_last_pub_ms = 0.0;
                const uint64_t ps = df_sync_ok() ? g_df_sync->pub_seq : 0;
                if (ps != s_last_pub_seen) { s_last_pub_seen = ps; s_last_pub_ms = qpc_ms(); }
                // v0.1.73（R70）：**首个 publication 之前直接 1X**，不要先让 XeFG Present
                // 一次（加载/启动时它会尝试分配 BACKBUFFER 并卡 ~1 s）。有发布了再回到配对。
                const double gate_now_ms = qpc_ms();
                const double silent_ms = (s_last_pub_ms > 0.0)
                                             ? (gate_now_ms - s_last_pub_ms) : 1.0e9;
                const bool idle = (silent_ms > g_df_pace_idle_ms);
                g_df_pace_idle = idle ? 1u : 0u;
                g_df_silent_ms = silent_ms;      // v0.1.134：决策用它区分"卡顿"与"没数据"
                // v0.1.77：**门控真源 = 游戏侧 DLSS-G 的显式广播**。
                // fakerFG 在 slDLSSGSetOptions(mode=eOff) 里经 producer 写
                // DfSync::fg_enabled；producer 每次发布时自己置 1。consumer 只在
                // fg_valid(magic) 被写过之后才相信它：
                //   · 老 producer/游戏内 0.1.67 -> fg_valid 不成立 -> 退回“停发 > gate_ms”；
                //   · OFF 立即生效（不再等 200 ms）；
                //   · ON 时仍保留 500 ms 的“producer 挂了”兜底，避免一次卡顿就掉 FG。
                g_df_fg_flag_valid = df_sync_ok() &&
                                     g_df_sync->fg_valid == mgpu::kDfFgFlagValid;
                if (g_df_fg_flag_valid) {
                    g_df_fg_flag_on = (g_df_sync->fg_enabled != 0);
                    g_df_fg_flag_epoch = g_df_sync->fg_epoch;
                }
                static double s_off_since = 0.0;
                // v0.1.135（真机反馈 #2：开菜单冻 4–6 s）：**"没数据"必须按发布间隔判**。
                // 0.1.134 用 `silent > 1500 ms`：实测开菜单时游戏每秒只挤 ~1 帧，silent 在
                // 1.4 s 附近来回抖 → raw_off 抖 → gate_off 的 1 s 去抖被反复重置 → FSM 停在
                // RUN，我们按面板节拍重放同一帧（frames.jsonl：同一 pub_seq 上屏 536 次 = 6 s）。
                // 现在：silent 超过 max(250 ms, 3 批) 就算缺数据（画面立刻交给地板），
                // 持续 300 ms 就真正切 1X —— 1X 上屏的是游戏自己的帧，不再是静止画面。
                const double starve_ms = std::max(250.0, 3.0 * k * refresh_ms());
                const bool starved = (silent_ms > starve_ms);
                const bool raw_off = g_df_fg_flag_valid
                    ? (!g_df_fg_flag_on || starved)
                    : idle;
                g_df_gate_starved = raw_off;      // 立即：presenter 按面板节拍复用上一帧
                bool gate_off_now = false;
                if (!raw_off) { s_off_since = 0.0; }
                else if (!g_df_fg_flag_valid) { gate_off_now = true; }
                else {
                    if (s_off_since == 0.0) { s_off_since = gate_now_ms; }
                    // 标志位说 off 是权威（菜单/加载），但仍给 300 ms 去抖：
                    // 一次 300 ms 的卡顿不值得整条 FSM 重启。
                    gate_off_now = (gate_now_ms - s_off_since >= 300.0);
                }
                if (gate_off_now != g_df_gate_off) {
                    g_df_gate_off = gate_off_now;
                    if (g_df_gate_off) { ++g_df_gate_enters; }
                    logf_("[lock] df gate: %s (%s)\n",
                          g_df_gate_off
                              ? (g_df_fg_flag_valid && !g_df_fg_flag_on
                                     ? "FG off -> 1X passthrough (flag=off)"
                                     : "FG off -> 1X passthrough (silent)")
                              : "FG on -> pairing",
                          g_df_fg_flag_valid
                              ? (g_df_gate_off
                                     ? (g_df_fg_flag_on ? "producer silent >500 ms"
                                                        : "game DLSS-G flag = off")
                                     : "game DLSS-G flag = on")
                              : (g_df_gate_off
                                     ? "no producer publication (menu/loading)"
                                     : "producer publication resumed"));
                }
                // v0.1.78（R75）：**取消 CPU 高压检测**。
                // 之前用“系统 CPU > 90% 持续 500 ms”去猜加载场景，是 1X 链路还不完整时的
                // 兜底；现在加载场景由 fakerFG 的门控自己反应（DLSS-G off -> producer 停发
                // -> 显式 fg_enabled -> OFF），消费卡不需要也不应该反控渲染卡的 FG 门控。
                // 判定“渲染卡还能不能生成”的地方只有渲染卡的 FG 门控一处。
                // v0.1.76（R73）：**一次状态机步进**取代每拍重算的 1X 表达式。
                // 输入全部是这一拍已经知道的事实；输出决定下游八个环节的启停，
                // 并且只有 changed 的那一拍才做 flush / SetEnabled / 恢复 interp。
                {
                    const ULONGLONG now_fsm = GetTickCount64();
                    const bool retry_enabled = (g_df_fault_retry_ms > 0);
                    const bool rearm_ok = g_df_fault && retry_enabled &&
                        g_df_fault_ms != 0 &&
                        now_fsm - g_df_fault_ms >=
                            static_cast<ULONGLONG>(g_df_fault_retry_ms);
                    DfFgIn fin{};
                    fin.pub_alive = (s_last_pub_ms > 0.0);
                    // v0.1.77：门控已经由"显式 fg_enabled（老 producer 退回停发）"决定，
                    // 状态机只消费它，不再自己判停发。
                    fin.pub_fresh = (s_last_pub_ms > 0.0) && !g_df_gate_off;
                    fin.fault = g_df_fault;
                    fin.force_off = g_df_fg_off || g_df_force_1x;
                    fin.retry = retry_enabled;
                    fin.rearm_ok = rearm_ok;
                    fin.pair_run = static_cast<int>(g_df_pair_verified_run);
                    fin.miss_run = static_cast<int>(g_df_pair_miss_run);
                    fin.pair_run_need = static_cast<int>(g_df_pair_run_need);
                    fin.miss_drop = static_cast<int>(g_df_pair_drop);

                    const int st_before = g_df_fg_state;
                    const DfFgOut fo = df_fg_fsm(g_df_fg_state, fin);
                    g_df_fg_state = fo.state;
                    g_df_1x_mode = fo.onex;
                    g_df_pair_work = fo.pair_work;

                    if (fo.changed) {
                        // 离开 FAULT 只可能来自“显式重试 + 冷却结束 + 新 verified pair”。
                        if (st_before == kDfFgFault && fo.state != kDfFgFault) {
                            g_df_fault = false;
                            g_df_fault_ms = 0;
                        }
                        if (fo.state == kDfFgFault && g_df_fault_ms == 0) {
                            g_df_fault_ms = now_fsm;
                        }
                        if (fo.state == kDfFgFault) { ++g_df_fault_enters; }
                        // 进/出 1X 都要把 ready/配对/节拍清干净：恢复后最忌讳
                        // “旧配对帧 + 新 WGC 帧”交替（R65 的闪烁）。
                        if (fo.onex) {
                            g_df_pair_verified_run = 0;
                            g_df_pair_miss_run = 0;
                            g_df_pair_ready = false;
                        }
                        for (auto& rq : g_df_ready) { jbuf_give_back(rq.tex); }
                        g_df_ready.clear();
                        g_df_prep_valid = false;
                        g_df_next_tick = 0.0;
                        g_df_last_present_ms = 0.0;
                        // v0.1.134：进出 1X / 换状态都会换掉显示节奏 —— 批间距环必须清空，
                        // 否则 1X 的 4 ms 样本会让回到 RUN 后的第一次验收算出假的 out。
                        df_batch_reset();
                        if (fo.state == kDfFgRun) {
                            // 启用 XeFG 的前提是 verified pair（0.1.75 的不变量）。
                            // interp 的恢复分两步：**首次**进 RUN 走 fg_apply_interp，
                            // 把 --interp / --dyn-mfg / --interp-start / --df-no-interp
                            // 这套初始化配置补上（init 那次在 1X 里被 fg_set_interp
                            // 拒绝了，actual 还停在默认 1）；之后再恢复控制器当前的 k。
                            static bool s_fsm_interp_applied = false;
                            if (g_fg == nullptr) {
                                // 没有 XeFG 上下文（测量模式）：RUN 只是“没有 1X 门控”。
                            } else if (!fg_set_enabled(true, "FSM RUN")) {
                                g_df_fault = true;
                                g_df_fault_ms = now_fsm;
                                logf_("[lock] XeFG FAULT: SetEnabled(1) failed -> 1X\n");
                            } else if (!s_fsm_interp_applied) {
                                s_fsm_interp_applied = true;
                                g_fg_interp_force = true;
                                fg_apply_interp("FSM RUN (first)");
                            } else if (g_df_no_interp) {
                                if (g_api.SetNumInterpolatedFrames) {
                                    g_api.SetNumInterpolatedFrames(g_fg, 0);
                                }
                            } else {
                                // v0.1.101：按**控制器想要的档位**恢复。用 `interp_actual+1`
                                // 会把 1X 期间做出的决策丢掉（fg_set_interp 在 1X 里 early-return）。
                                g_fg_interp_force = true;
                                const UINT want_k = (g_df_k_want >= 2u)
                                                        ? g_df_k_want
                                                        : static_cast<UINT>(k > 1.0 ? k : 2.0);
                                fg_set_interp(want_k - 1u, "FSM RUN");
                            }
                        } else {
                            fg_set_enabled(false,
                                (fo.state == kDfFgFault) ? "FSM FAULT" : "FSM OFF");
                        }
                        logf_("[lock] df FSM %s -> %s (pub=%d pair_run=%u/%u) -> %s\n",
                              df_fg_state_name(st_before), df_fg_state_name(fo.state),
                              fin.pub_fresh ? 1 : 0,
                              g_df_pair_verified_run, g_df_pair_run_need,
                              fo.onex ? "1X passthrough" : "FG on");
                    }
                }
                g_df_pace_period_ms = df_pace_period(g_df_pace_mode, k,
                    (g_game_in_ema > 0.5) ? (1000.0 / g_game_in_ema) : 0.0,
                    refresh_ms(), g_df_vrr_min_ms, g_df_vrr_max_ms, idle);
            }
            // ---- v0.1.58（R55）：--df-beat（非 VRR 的分数平均，见 040 的说明）----
            // 每批张数 = Bresenham(T_in / vblank)：输入 3.06 vblank/批 -> 3,3,3,3,4,...
            // 于是 Σ张数 = Σ输入间隔，平均输出 = 面板刷新率，且不再有"整批冻结"。
            double beat_period_ms = 0.0;
            // v0.1.59（R56）：**一次性预热**。真机 86 实测：`SetNumInterpolatedFrames(2)`
            // 启动时 5 us，而第一次切到 (3) 花了 **16368 us**（厂商说的"可能换模型/编译
            // shader"）。所以 16 ms 很可能是**每档一次**，不是每次。这里把 1..max 每个
            // 档都切一遍并让 fg_set_interp 记耗时，`K_interp_switch_us_max` 才是稳态值。
            if (g_df_beat && !g_df_beat_warmed) {
                g_df_beat_warmed = true;
                const UINT top = (g_fg_interp_max >= 1) ? g_fg_interp_max : 1u;
                for (UINT c = top + 1; c-- > 1;) { fg_set_interp(c, "df beat warm-up"); }
                for (UINT c = 1; c <= top; ++c) { fg_set_interp(c, "df beat warm-up"); }
                logf_("[lock] df beat: warmed every interp count 1..%u - the numbers above are"
                      " the one-time cost per count, the next switches are the real price\n", top);
            }
            if (g_df_beat && g_df_pace_idle == 0 && k >= 2.0) {
                const double vb = refresh_ms();
                const double f_span = game_rate_span_hz();
                const double t_in = (f_span > 1.0)
                                        ? (1000.0 / f_span)
                                        : ((g_game_in_ema > 0.5) ? g_game_in_ema : 0.0);
                const UINT kmaxu = (g_fg_interp_max >= 1)
                                       ? static_cast<UINT>(g_fg_interp_max + 1) : 2u;
                // v0.1.59（R56）：kmin 必须是**控制器决定的 k**（g_ctl->df_k），不能是
                // `k`（= g_fg_interp_actual+1）—— 后者会被 beat 自己写的 n 覆盖，于是
                // "n>=kmin" 变成棘轮：一旦升到 4，输入回到 36 fps 也永远回不到 3。
                // 真机 86 实测：I_game 27.8 ms（36 fps）时 K_beat_n 仍然是 4，就是这个。
                const UINT kminu = (g_ctl != nullptr && g_ctl->df_k >= 2)
                                       ? static_cast<UINT>(g_ctl->df_k)
                                       : static_cast<UINT>(k + 0.5);
                const UINT n = df_beat_pick(&g_df_beat_acc, t_in, vb, kminu, kmaxu);
                g_df_beat_n = n;
                g_df_beat_kmin = kminu;
                ++g_df_beat_batches;
                g_df_beat_frames += n;
                if (n >= 1 && n != static_cast<UINT>(g_fg_interp_actual + 1)) {
                    // 只有真的变了才调（厂商说这次调用"may be expensive"）。
                    // fg_set_interp 自己会把耗时记进 g_df_interp_call_us。
                    fg_set_interp(n - 1, "df beat", /*quiet=*/true);
                    ++g_df_beat_switches;
                    // v0.1.59：**稳态**切换 > 2 ms 就自动放弃（预热已经把一次性编译代价
                    // 付掉了，这里再贵就是每次都要付）。放弃后回到固定张数，不再抖动。
                    if (g_df_beat_warmed && g_df_interp_call_us > 2000) {
                        g_df_beat = false;
                        // 关键：退回到 k 的"输入优先"策略，而不是让控制器把 k 推到 4
                        // （那会把游戏压到 30 fps，正是用户不要的 30x4）。
                        // v0.1.134：k-pin 的强制置位已删除（该开关已退役）。
                        logf_("[lock] df beat: DISABLED - a steady-state switch cost %u us (> 2 ms);"
                              " keeping the fixed count %ux; k keeps using the closed form"
                              " (c <= k*vblank/out_min)\n", g_df_interp_call_us,
                              static_cast<unsigned>(g_fg_interp_actual + 1));
                    }
                    if (static_cast<double>(g_df_interp_call_us) > g_df_interp_switch_us_max) {
                        g_df_interp_switch_us_max =
                            static_cast<double>(g_df_interp_call_us);
                    }
                }
                beat_period_ms = static_cast<double>(n) * vb;
            }
            // v0.1.63（R60）：**VRR 必须 arrival-driven**。真机 88 实测：用
            // `p = 1000/f_in` 当节拍会形成正反馈环 —— credit 是"每 Present 一个"，
            // 所以消费率本身就是 credit 释放率：输入抖一下（43.8 ms）-> 节拍跟着变慢
            // -> 我们消费更慢 -> credit 释放更慢 -> **锁死在 23 fps**（K_pending 3-7
            // 说明生产方其实想跑更快）。
            // 正确做法：slot = 0，有新批次就立刻 Present（Present sync=1 会被面板上限
            // 120 Hz 压住），没有新批次就不 Present，让面板自己保持上一帧。
            // v0.1.77：**1X（OFF/FAULT）也走 arrival-driven**。0.1.76 曾在 SUSPEND
            // （CPU 高压）里锁 16.7 ms 固定 60 Hz —— 实测固定节拍会引入别的抖动
            // （相位、Present 队列、LFC 切换）；那个状态已在 0.1.78 删除。
            // 现在 1X 直接按真实帧率上屏，没有新帧时由 `--df-vrr-floor` 的地板
            // （floor_due）兜底，避免掉进面板 VRR 下沿以下。
            // v0.1.162：**VRR 也用面板网格**（slot = k*vblank），与 fixed 相同的呈现纪律。
            //
            // 旧写法（v0.1.63 起）是 slot=0 + SyncInterval 1：每个 Present 阻塞到下一个
            // vblank，于是"到帧晚 1 个 vblank"就直接变成"这一批少 1 个 vblank"
            // （真机 0.1.160：I_arrival 17.5 vs 16.85，输出 120 -> 100 -> 91）。
            // 而 `--df-pace=fixed --mode 2x`（网格 + sync 0）在同样场景里从未掉帧。
            // 现在两者统一：我们给节拍，DWM 按 vblank 取帧；没有新输入时仍然**跳过**
            // （不补重复帧），所以 VRR 的"面板保持上一帧"这一优点保留。
            // `--df-vrr-arrival` 可退回旧行为做 A/B。
            const double slot = (beat_period_ms > 0.5)
                                    ? beat_period_ms
                                    : ((g_df_pace_mode == 1 && g_df_vrr_arrival)
                                           ? 0.0 : g_df_pace_period_ms);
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
                if (g_df_pace_mode == 1) {
                    logf_("[lock] C2.1 presenter: VRR arrival-driven (slot=0, %ux batches);"
                          " post-pair ready queue Q=%u; producer Present credit = C3,"
                          " C-target controller = C4%s%s\n",
                          static_cast<unsigned>(k + 0.5), g_df_queue,
                          g_df_vblank ? ", vblank-anchored" : "",
                          g_df_probe ? ", free-rate probe (calibration)" : "");
                } else {
                    logf_("[lock] C2.1 presenter: fixed tick %.3f ms (%ux, %.2f vblanks);"
                          " post-pair ready queue Q=%u; producer Present credit = C3,"
                          " C-target controller = C4%s%s\n",
                          slot, static_cast<unsigned>(k + 0.5), slot / refresh_ms(),
                          g_df_queue, g_df_vblank ? ", vblank-anchored" : "",
                          g_df_probe ? ", free-rate probe (calibration)" : "");
                }
            } else if (g_df_pace_mode == 0 && !g_df_beat && fabs(slot - s_tick_logged_slot) > 0.5 &&
                       (s_tick_logged_ms == 0 || tick_now - s_tick_logged_ms > 300)) {
                // v0.1.58：--df-beat 每批的周期都在 25/33.3 之间跳，别按"换档"打日志
                // （状态在 metrics 的 K_beat_n / K_hold_frames 里）。
                s_tick_logged_slot = slot;
                s_tick_logged_ms = tick_now;
                logf_("[lock] C2.1 presenter: tick -> %.3f ms (%ux, %.2f vblanks)\n",
                      slot, static_cast<unsigned>(k + 0.5), slot / refresh_ms());
            }

            const double t_poll = qpc_ms();
            // v0.1.188：**始终把 WGC 池抽干**（不再"队列满就停"）。
            //
            // 真机（07:51 那轮）：`content_ms` p90 = 8632 ms、max = 13090 ms —— 1X 里我们
            // 停在 `ready.size() < queue` 就不再取帧，WGC 池（--pool 4）被我们堵住，
            // **游戏自己的 Present 被 WGC 反压**，于是开菜单/点选项/关菜单时整机长卡、
            // 鼠标要好几秒才追上（= 游戏被我们冻住了，不是我们慢）。
            // 现在：一直取到池空；队列满时丢**最旧**的、留最新的 —— 既不给游戏反压，
            // 也把呈现延迟压到最小。
            for (;;) {
                ComPtr<IDirect3D11CaptureFrame> f;
                if (FAILED(g_pool->TryGetNextFrame(&f)) || !f) { break; }
                ComPtr<ID3D11Texture2D> tex;
                if (!frame_to_texture(f.Get(), tex)) { continue; }
                note_arrival(f.Get());
                DfReadyFrame r;
                r.frame = f;
                r.tex = tex;
                if (g_df_pair_work && g_ctl != nullptr) {
                    r.lp = lock_pair_colour(tex.Get());
                    r.has_pair = true;
                    // v0.1.76（R73）：连续 N 个 verified pair 才允许 RUN。单个 pair 可能是
                    // 冻结/1x 帧（03:19 的教训）；连续计数同时给出 RUN -> ARMED 的 miss 依据。
                    if (r.lp.verified) {
                        ++g_df_pair_verified_run;
                        g_df_pair_miss_run = 0;
                    } else if (!r.lp.duplicate) {
                        g_df_pair_verified_run = 0;
                        ++g_df_pair_miss_run;
                    }
                    g_df_pair_ready = (g_df_pair_verified_run >= g_df_pair_run_need);
                }
                if (r.lp.duplicate && !g_df_1x_mode) {
                    jbuf_give_back(tex);
                    continue;
                }
                while (g_df_ready.size() >= g_df_queue) {     // 队列满：丢最旧的
                    jbuf_give_back(g_df_ready.front().tex);
                    g_df_ready.pop_front();
                    ++g_arr_drops;
                    ++g_df_drop_oldest;          // v0.1.189：**丢帧必须可见**（之前是静默的，
                                            // 导致 07:59 那轮 out 掉到 98.75 却查不到原因）
                }
                g_df_ready.push_back(r);
            }
            g_ms_capture = g_ms_capture * 0.9 + (qpc_ms() - t_poll) * 0.1;
            // v0.1.70：1X 模式下不消费 producer 的批次，但仍要 ACK/释放 credit，
            // 否则 producer 会在 credit 等待里卡住，退出 1X 时没有新发布可配对。
            if (g_df_1x_mode && g_ctl != nullptr) {
                static double s_drain_ms = 0.0;
                const double now_d = qpc_ms();
                if (now_d - s_drain_ms >= 100.0) {
                    s_drain_ms = now_d;
                    ack_window_except(mgpu::kMaxSlots);
                    df_note_presented_seq(g_ctl->frame_published);
                }
            }
            g_df_ready_depth = static_cast<int>(g_df_ready.size());
            dm_note_queue_depth(static_cast<uint32_t>(g_df_ready_depth));   // P3 分布

            const double now = qpc_ms();
            if (g_df_next_tick == 0.0) { g_df_next_tick = now + slot; }
            // v0.1.183：**VRR 下按"到达"提交，tick 只当地板**。
            //
            // 旧写法：即使手上已有新帧，也要等到 next_tick 才提交。当输入周期 ≈ tick
            // （例如 DLAA 锁 40 fps、k=3、tick=25.0）时，约一半的帧"错过槽位"，present
            // 序列退化成 25/50 交替 —— 这就是"从头卡到尾"的直接来源；单卡固定倍率集成
            // 没有这个门（帧到就交），所以它不卡。
            // 现在：有帧就提交，只保证距上次提交 ≥ 0.6×vblank（避免同一 vblank 双提交）。
            bool wait_tick = (now < g_df_next_tick);
            if (g_df_pace_mode == 1 && !g_df_ready.empty()) {
                const double floor_ms = 0.6 * refresh_ms();
                if (g_df_last_present_ms > 0.0 &&
                    now < g_df_last_present_ms + floor_ms) {
                    df_wait_until_ms(g_df_last_present_ms + floor_ms);
                    g_df_wake_ms = qpc_ms();
                    keep_game_focus();
                    continue;
                }
                wait_tick = false;                 // 有新帧且已过地板 -> 立即提交
            }
            if (wait_tick) {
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
            // v0.1.63（R60）：VRR 下 tick 是 arrival-driven（slot=0），"迟到"没有意义
            // —— next_tick 就是上一帧完成的时刻。固定刷新的 vblank 契约只在 fixed 下统计。
            g_df_tick_late_ms = (g_df_pace_mode == 1)
                                    ? 0.0 : (t_present - g_df_next_tick);
            // v0.1.42：把"我们自己有没有守住 vblank"记账（重写后的显式契约）。
            {
                const double late = g_df_tick_late_ms;
                const double vb_ms = refresh_ms();
                ++g_df_vb_ticks;
                if (late > 0.0) { g_df_vb_late_sum += late; }
                if (late > g_df_vb_late_max) { g_df_vb_late_max = late; }
                if (vb_ms > 0.5 && late > 1.5 * vb_ms) { ++g_df_vb_miss; }
            }
            // v0.1.63（R60）：**VRR 下没有新批次就根本不 Present**。
            // 固定刷新时"补一帧"是为了填满 vblank 网格；VRR 上面板会自己保持上一帧，
            // 重复上屏只多一张重复帧。真机 88（0.1.62）把它写进了 paced 路径
            // （g_pace_ms=0，永远不执行）-> K_vrr_skips=0、K_hold_frames 48/s。
            const bool hold_now = (g_df_1x_mode || g_df_gate_starved);
            const bool floor_due = hold_now && g_have_last &&
                g_df_last_present_ms > 0.0 && g_df_vrr_floor_ms > 0.1 &&
                (qpc_ms() - g_df_last_present_ms >= g_df_vrr_floor_ms);
            // v0.1.163：网格模式下**不再跳过** —— 没有新输入时用上一批（reuse）补齐。
            //
            // 真机的残留抖动是"节拍"而不是"缺帧"：XeFG 自己的日志算得很清楚
            //   input=17.0ms = 2.04 vblanks -> out = 1.02 vblank/frame
            // 即每 50 帧多出 1 个 vblank（≈0.42 s 一次顿挫）。k·vblank 是 16.667，
            // 而游戏实际只能给 16.89（I_game_ms p50），于是内容永远是 118.4 fps
            // 贴在 120 Hz 面板上 —— 只要不补齐，就会一直 beat。
            // fixed 模式（--mode 2x）之所以从不掉帧：它按网格 Present，空的时候重复上一批，
            // 输出恒等于 120.000。现在 VRR 网格模式照它做；跳过只保留在 --df-vrr-arrival。
            // v0.1.166：**默认不补帧**（用户的原则：欠供时有多少交多少，让 VRR 去吸收）。
            // 顶上 120 需要"补上一批"（重复对），那会把内容速率硬拉满、和面板的 120 相互
            // beat；而 VRR 存在的意义就是让面板跟着内容走。只有 `--df-reuse-fill` 才补。
            const bool allow_skip = !g_df_reuse_fill || hold_now || !g_have_last;
            if (g_df_pace_mode == 1 && g_df_ready.empty() && !floor_due && allow_skip) {
                ++g_df_vrr_skips;
                ++g_df_skip_empty;
                // v0.1.69：有地板时精确等到下一拍，避免 Sleep(8) 把 60 Hz 量化成 40–60。
                if (hold_now && g_df_vrr_floor_ms > 0.1 && g_have_last &&
                    g_df_last_present_ms > 0.0) {
                    df_wait_until_ms(g_df_last_present_ms + g_df_vrr_floor_ms);
                } else {
                    Sleep(g_df_pace_idle ? 8 : 1);
                }
                // v0.1.162：网格模式下**保持网格**，不要在这里把 tick 拉到 now+1
                // （那会让"跳过的这一拍"变成相位漂移，下一拍又与 vblank 错开）。
                {
                    const double nowx = qpc_ms();
                    g_df_next_tick += slot;                      // 绝对网格推进
                    if (g_df_next_tick < nowx + 0.2) { g_df_next_tick = nowx + 0.2; }
                }
                continue;
            }
            if (!g_df_ready.empty()) {
                DfReadyFrame r = g_df_ready.front();
                g_df_ready.pop_front();
                g_df_prep_valid = r.has_pair;
                g_df_prep_lp = r.lp;
                const uint64_t df_before = g_frames;
                if (g_fg_warp) { run_frame_warp(r.tex.Get()); }
                else           { run_frame(r.tex.Get()); }
                if (g_df_gate_off) { ++g_df_gate_frames; }   // v0.1.68：1X 上屏计数
                g_df_prep_valid = false;
                g_df_rep_frac = g_df_rep_frac * 0.98;             // 这一拍有新帧
                if (g_frames != df_before) {
                    ++g_df_pres_new;      // v0.1.56：整数计数（这一拍真的出了一批新帧）
                    // v0.1.134：**面板侧的批间距**（验收用的输出证据）。
                    // 只在"新批次真的上屏"时记；超过 4 拍的空隙（hitch/加载）丢弃样本，
                    // 否则一次卡顿就会把整档判成不可行。
                    {
                        const uint64_t freq = df_qpc_freq();
                        const uint64_t max_span = (freq != 0ull)
                            ? (static_cast<uint64_t>(4.0 * k *
                                 static_cast<double>(freq) /
                                 std::max(1.0, static_cast<double>(g_refresh_hz))))
                            : 0ull;
                        df_note_batch_qpc(df_qpc_now_ticks(), max_span);
                    }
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
                if (g_df_gate_off) { ++g_df_floor_frames; }   // v0.1.69：地板上屏
                const uint64_t df_before = g_frames;
                g_reuse_frame = true;
                ++g_df_reuse_hold;
                dm_ledger_add(kDmLedCoast);   // P4: no new publication, reused the batch
                if (g_fg_warp) { run_frame_warp(nullptr); }
                else           { run_frame(nullptr); }
                g_reuse_frame = false;
                if (g_frames != df_before) { df_note_presented(); ++g_df_pres_rep; }
                g_represents += 1.0;
                g_df_rep_frac = g_df_rep_frac * 0.98 + 0.02;      // 这一拍是重复
                if (g_df_rep_frac > 1.0) { g_df_rep_frac = 1.0; }
            }
            assert_topmost();
            // v3.6/A6：Present 之后重新锚定下一拍 —— 这是 FSR3 的做法
            // (`targetQpc = previousPresentQpc + presentQpcDelta`)。好处有三：
            //   1) 迟到不累积、也不会被下一拍"追赶"（4/2 交替的根因）；
            //   2) k 变化时 slot 跟着变，相位自动跟上，不需要额外重锚；
            //   3) 与面板的相对相位保持在一个稳定偏移（实测 ~1.3 ms 提前）。
            // 两种分支（新帧 / reuse 上一帧）都走过了 run_frame，所以这里一定刚 Present 过。
            g_df_last_present_ms = t_present;
            // v0.1.165：呈现也改用**绝对标称网格**（与生产者的 credit 同一原则）。
            //
            // 旧写法 `next_tick = last_present + slot` 是"相对重锚"：每一拍都把上一拍的
            // 唤醒/呈现耗时继承进周期（+0.1~0.3 ms），于是批间距变成 16.67+ε。
            // XeFG 按实测间隔摊帧（日志：input=17.0ms -> out = 1.02 vblank/frame），
            // ε 每 50 帧累积成 1 个 vblank —— 真机 k=2 的 9.3% 批变成 3 vb 就是这么来的。
            // 现在：next_tick += slot（常数累加），落后超过半拍才重锚（避免追赶爆发）。
            if (slot > 0.5) {
                g_df_next_tick += slot;
                if (g_df_next_tick < t_present + 0.5 * slot) {
                    g_df_next_tick = t_present + 0.5 * slot;   // 落后：重锚，不追赶
                }
            } else {
                g_df_next_tick = g_df_last_present_ms + slot;
            }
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
                if (g_frames != df_before) { df_note_presented(); ++g_df_pres_new; }
                pending.Reset();
                pending_tex.Reset();
            } else if (g_have_last) {
                const uint64_t df_before = g_frames;
                g_reuse_frame = true;
                dm_ledger_add(kDmLedCoast);   // P4: no new publication, reused the batch
                if (g_fg_warp) { run_frame_warp(nullptr); }
                else           { run_frame(nullptr); }
                g_reuse_frame = false;
                if (g_frames != df_before) { df_note_presented(); ++g_df_pres_rep; }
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

