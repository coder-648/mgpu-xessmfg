// ============================================================================
//  dynamic_frame module: 040_cadence.inc
//
//  Cadence estimation, render-time feeds, MFG count controller, smoothness
//  helpers.
//
//  Included by dynamic_frame/dynamic_frame.cpp as part of the single-translation-unit build.
//  Modules are in dependency order; a module may use only symbols declared above it.
// ============================================================================

// ------------------------------------------------- cadence (smoothness) helpers
//
// Why this exists: XeSS-FG paces generated frames into the panel's vblanks, so the
// output is only *evenly* spaced when the output interval T_in/(N+1) is a whole
// number of vblanks. 4x of a locked 30 fps on a 120 Hz panel is exactly 8.33 ms =
// one vblank (smooth). A *dynamic* 38 fps gives 6.6 ms = 1.26 vblanks, and the
// pacer can only alternate 1,1,1,2 - no stutter, but visibly uneven. That is the
// "dynamic frame time looks unsmooth" symptom, and it is arithmetic, not MV/depth.
//
// Two knobs, both off by default (docs/findings/FINAL_CONFIG.md 4.2):
//   --fg-rt-mode ema|raw|median|quant   what we hand XeFG as frameRenderTime
//   --interp-auto [floor|round]         keep the output on a whole-vblank cadence
enum { kFgRtEma = 0, kFgRtRaw = 1, kFgRtMedian = 2, kFgRtQuant = 3, kFgRtAuto = 4 };
// v30: auto is the default and it is a CONTINUOUS feed, not a mode (see rt_auto_feed_ms):
//   - never below m*vblank, so the panel is never asked for more than one output per vblank
//     (asking for less is what makes the panel drop, which is worse than any hold);
//   - a 2% deadband keeps the 39-40 fps working point on the plan;
//   - when a scene is slower, the feed ramps up by at most 0.5 ms per batch, so a scene
//     change is a 0.15 s ramp instead of a visible step.
// Measured on Wuchang: individual intervals of 17-39 ms around a 25 ms median must never be
// fed raw (17 ms asks for 0.68 vblank per output); the median + ramp handles that.
static int g_fg_rt_mode = kFgRtAuto;   // see fg_render_time_ms / rt_* below
// The legacy WGC fast/slow pair, kept as auto's fallback until the game clock has a sample
// (and as the fast/slow flag in the report). Two EMAs; when they disagree by more than a
// quarter of a vblank the rate is moving (unlocked / GPU-bound).
static double g_rt_ema_fast = 0.0;
static double g_rt_ema_slow = 0.0;
static int    g_rt_auto_state = 0;      // 0 = rate is steady (quant), 1 = rate is moving (raw)
static int    g_rt_auto_agree = 0;      // consecutive frames agreeing to flip (hysteresis)
static UINT   g_rt_auto_flips = 0;
// --fg-out-hz N: cap the output rate (0 = the panel refresh, i.e. fill every vblank).
// Only meaningful together with --interp-cadence, where the per-frame frame count is ours
// to choose: "120 Hz panel but I only want 60 fps" then comes out as 2x for a 30 fps input
// instead of 4x. The floor is 2x (libxess_fg cannot generate zero frames); if the target
// needs fewer, bridge warns once and says what rate it will actually run at.
static double g_fg_out_hz = 0.0;
// --fg-cad-rt 0|1 (default 1): in --interp-cadence mode derive frameRenderTime from the
// batches themselves (k * vblank) instead of from the median interval.
//
// This is the fix for "the picture judders while the input rate fluctuates": cadence asks
// XeFG for k frames because k vblanks actually elapsed, but the pacer was still being told
// the *median* length. Whenever the two disagree (a 33.3 ms gap while the median is 25 ms)
// the pacer budgets the wrong time for the batch and has to hold or rush a frame, which is
// visible. Feeding k * vblank makes the two agree by construction - it is exactly the
// interval those k frames have to cover.
static UINT   g_cad_last_k = 0;
static double g_cad_last_tin = 0.0;   // the smoothed input interval behind that batch
// Measured in a heavily fluctuating scene (2..6 vblanks between inputs): feeding k*vblank
// raised the empty-refresh rate from 1.0% to 2.6% and produced one 37-vblank hole, while the
// median feed stayed at 1.0%. So this is OFF by default and exists only for A/B.
// OFF by default (2026-11-09 eye test): feeding k * vblank looks right on paper - the budget
// then matches the batch - but Present() blocks on the pacer's budget, and we measure the
// input interval at the *next* WGC arrival, so a longer budget inflates the very measurement
// that chooses k. With queue depth 1 the input rate is our own throttle, i.e. the loop has no
// fixed point. Measured: xN drifted 3.00 -> 3.05/3.38 while the input median stayed at
// 25.0 ms, and the picture surged. The median feed holds xN at exactly 3.00. Keep this as an
// A/B switch only (bin/6 - cadence batch feed (A-B).bat).
static bool   g_fg_cad_rt = false;
static bool   g_cad_rt_logged = false;
// --cadence-hold N (default 15 frames, 0/1 = off): how long to keep the interpolated-frame
// count before the cadence logic is allowed to change it again.
//
// Why: changing that count is expensive (the guide says it may reload the model / recompile
// shaders), and with a fluctuating input the phase accumulator asks for a different count
// almost every frame - measured 24-32 switches per 1 s window (40 fps input), which is
// exactly the "stutters even though no vblank is empty" the ear sees. Holding the count for
// ~15 frames and then stepping by at most one keeps the long-run average (the phase keeps
// accumulating) while making the picture's rhythm steady.
// --cadence-smooth N (default 8 frames, 1 = raw): smooth the arrival interval feeding the
// phase accumulator over ~N frames.
//
// Why: feeding the *raw* per-frame interval makes the batch size follow the jitter 1:1 - one
// late frame asks for 4-5 generated frames, the next fast one asks for 2. The long-run average
// stays right, but the picture's rhythm changes on almost every frame (measured 17-32 count
// switches per 1 s window while the input fluctuates 2..6 vblanks), and that is what reads as
// "一卡一卡".
//
// Default 0 since 2026-11-10: stability now comes from the *median* (arr_median_ms, 16 samples)
// alone. Stacking an EMA on top of a median added ~0.5-0.8 s of lag, so a real rate change
// (60 -> 40 fps) kept the count too low for about a second - visible as the picture running
// slightly slow before it caught up. Set >1 only to damp a title whose median still moves.
static int    g_cad_smooth = 0;
static double g_cad_arr_s = 0.0;
static int    g_cad_hold_frames = 0;
static int    g_cad_hold = 0;
static bool   g_out_hz_floor_warned = false;
// A longer ring for the "slow" rate. Per-sample EMAs could not tell a locked 40 fps (which
// arrives as 2/3/4 vblanks) from a rate that is actually moving: the +-1 vblank jitter of a
// locked input drives a fast EMA just as much as a real step does - measured, it flipped a
// locked 40 fps to "raw". Medians are immune to that jitter (it is exactly why quant uses
// one), so the decision compares a short median against a long one.
#define kArrSlowRing 64
static double g_arr_slow_ring[kArrSlowRing] = {};
static UINT   g_arr_slow_n = 0;
static UINT   g_arr_slow_i = 0;

static double arr_slow_median_ms()
{
    if (g_arr_slow_n == 0) { return 0.0; }
    static double v[kArrSlowRing];
    const UINT n = g_arr_slow_n;
    for (UINT i = 0; i < n; ++i) { v[i] = g_arr_slow_ring[i]; }
    for (UINT i = 1; i < n; ++i) {
        const double key = v[i];
        int j = static_cast<int>(i) - 1;
        while (j >= 0 && v[j] > key) { v[j + 1] = v[j]; --j; }
        v[j + 1] = key;
    }
    return v[n / 2];
}

// --fg-rt-spike 0/1 (default 1): when ONE input frame arrives much later than the plan
// (a fast camera turn, a streamed asset), report the real length to XeFG for that frame so
// the pacer spreads its batch over the gap instead of laying it out too short and leaving an
// empty refresh period. This is the difference between "the game dipped to 57 fps" and "the
// picture juddered". See fg_render_time_ms().
static bool   g_fg_rt_spike = true;
static const double kSpikeRatio = 1.35;   // last interval this much longer than the plan
static int    g_spike_logs_left = 8;      // log the first few, then stay quiet
static UINT   g_spike_count = 0;          // spikes this report window
// How often we processed two captured frames closer together than 0.6x the input interval.
// That happens after a stall: WGC has several frames queued and the loop drains them back to
// back (each one with its own Present). It is what made `show` read 148 fps on a 120 Hz panel,
// so it is worth counting explicitly instead of guessing.
static UINT   g_burst_count = 0;

// v30 auto: ONE continuous, slew-limited feed instead of a quant/raw mode.
//
// The physical constraint: XeFG lays m outputs over whatever we report, so asking for less
// than m*vblank makes the panel drop, and asking for more than the real gap leaves a hold.
// A mode switch (quant <-> raw) is itself a step, which is what a scene change made visible.
//
//   target = max(m*vblank, median)   // never below the plan: 1 output per vblank
//   a 2% deadband keeps a 39-40 fps working point on the plan
//   feed grows at most 0.5 ms per batch, shrinks immediately (a smaller feed never over-asks)
//
// So a scene that drops from 40 to 36 fps ramps 25.0 -> 27.8 ms over ~6 batches (0.15 s)
// instead of flipping mode: spacing stays <= 1 output per vblank the whole time, and the
// residual is a constant, bounded motion-speed error instead of per-batch jitter.
static double game_median_ms();   // defined in 140_frame.inc, declared before its first use
static double game_rate_span_hz();  // v0.1.10: 时间戳跨度估计（比 1 ms 中位数细 8 倍）
static double rt_quant_value();   // defined below, before fg_render_time_ms()

static double rt_auto_feed_ms()
{
    const double vb = refresh_ms();
    const int m = static_cast<int>(g_fg_interp_actual) + 1;
    if (!(vb > 0.5) || m < 2) { return rt_quant_value(); }
    const double plan = vb * static_cast<double>(m);
    const double med = game_median_ms();

    double target = plan;
    if (med > 0.5 && med < 200.0) { target = (med > plan) ? med : plan; }
    if (target < plan * 1.02) { target = plan; }        // deadband at the working point

    static double s_feed = 0.0;
    if (s_feed <= 0.0) { s_feed = plan; }
    if (target <= s_feed) { s_feed = target; }          // recover instantly
    else { s_feed = (target < s_feed + 0.5) ? target : s_feed + 0.5; }
    return s_feed;
}

static const char* fg_rt_mode_name()
{
    switch (g_fg_rt_mode) {
    case kFgRtRaw:    return "raw";
    case kFgRtMedian: return "median";
    case kFgRtAuto:   return "auto";
    case kFgRtQuant:  return "quant";
    default:          return "ema";
    }
}
// Last input intervals, for a median that is robust against WGC's own +-1 vblank
// quantization (a game at 35 fps on 120 Hz reaches us as 25/33/25 ms, not 28.6).
#define kArrRing 16
static double g_arr_ring[kArrRing] = {};
static UINT   g_arr_ring_n = 0;
static UINT   g_arr_ring_i = 0;
static double g_arr_last_raw = 0.0;

// Interval between WGC frame arrivals (i.e. the game's own frame time), EMA'd.
// Declared here because the cadence helpers need it; the frame-loop section below
// still owns updating it (note_arrival).
static double g_arrival_ms_ema = 26.0;

static void arr_push(double dt_ms)
{
    if (!(dt_ms > 0.0) || dt_ms > 1000.0) { return; }
    g_arr_ring[g_arr_ring_i] = dt_ms;
    g_arr_ring_i = (g_arr_ring_i + 1) % kArrRing;
    if (g_arr_ring_n < kArrRing) { ++g_arr_ring_n; }
    g_arr_last_raw = dt_ms;
}

// ============ --interp-cadence: variable-rate (per-frame) generation ========
//
// The problem this solves: a *constant* multiplier only lands on whole vblanks when
// the input rate divides the refresh exactly, so with UE5's wandering frame time the
// choice is either "lock the game (throws GPU headroom away)" or "accept judder".
//
// The multiplier does not have to be constant. The pacer shows at most one frame per
// vblank, so if the number of vblanks between two real frames is k, asking XeFG for
// k-1 generated frames makes every output frame land on its own vblank - whatever the
// input rate is. The output then runs at the refresh rate and the input is free to
// wander. A phase accumulator (Bresenham) keeps the long-run average exact:
//
//     phase += T_in / vblank
//     k     = round(phase)                 frames to output for this real frame
//     phase -= k                           carry the remainder into the next frame
//     interp = clamp(k - 1, 1, max)
//
// So 26 fps on 120 Hz alternates 5x/5x/4x/5x... (avg 4.615 frames per input frame =
// 120 fps), 35 fps alternates 4x/3x, and nothing is locked: 20..60 fps input all
// land on exactly one vblank per output frame.
//
// Cost to watch (this is why the counter exists): the XeSS-FG guide says changing the
// count "may be expensive (may switch to a different model and trigger shader
// compilation)". In this build every generated frame uses the 2x model, so a count
// change may only change the number of dispatches - but that is an assumption, and
// `switch_fail`/`gpu`/`HITCH` in the log is how we find out. If it turns out to be
// expensive, use --interp-auto instead (it changes the count at most every 2 windows).
static bool   g_interp_cadence = false;
static double g_cad_phase = 0.0;
static UINT   g_cad_hist[8] = {};        // how often each count was asked for
static UINT   g_cad_switches = 0;        // count changes actually issued
static UINT   g_cad_fail = 0;            // ... that the DLL refused
// (g_dyn_mfg is declared above, next to fg_apply_interp.)

// Mean of the same ring, with each sample clamped to 3x the median so one alt-tab or asset
// stream does not buy a dozen generated frames.
//
// Why the cadence needs the *mean* and not the median (2026-11-10): the input distribution is
// right-skewed - mostly 25 ms with frequent 33-42 ms frames. The median therefore always reads
// 25.0 ms (3.00 vblanks) while the real average was 28.1 ms (3.375 vblanks), so the accumulator
// asked for 3 frames per input and left ~12% of refresh periods showing a duplicate:
//
//   out: presents=120  expected=120  vblanks=135      <- 40 inputs x 3 frames, but 135 vblanks
//
// XeFG emitted every frame it was asked for; the count was simply too low for the elapsed time.
// Averaging the ring gives "how many vblanks per input on average", which is exactly what
// "fill every vblank" needs. Stability still comes from the bounded phase + one-step slew.
static double arr_mean_ms()
{
    if (g_arr_ring_n == 0) { return g_arrival_ms_ema; }
    const double med = arr_median_ms();
    const double cap = (med > 0.5) ? (3.0 * med) : 0.0;
    double sum = 0.0;
    for (UINT i = 0; i < g_arr_ring_n; ++i) {
        double v = g_arr_ring[i];
        if (cap > 0.0 && v > cap) { v = cap; }
        sum += v;
    }
    return sum / static_cast<double>(g_arr_ring_n);
}

// --cad-batch-rt: in cadence mode, pace each batch over the vblanks it actually covers
// (k * vblank) instead of over the measured arrival interval, and take the input rate from the
// *producer's own present interval* (FrameShared.frame_time_ms) rather than from our WGC
// arrival times.
//
// Why both changes together (measured 2026-11-10): a batch of 3 frames spread over a 28.3 ms
// mean gives 9.4 ms per frame while a batch of 4 gives 7.1 ms - the spacing alternates instead
// of being one frame per vblank, which is the residual judder in dynamic mode. k*vblank fixes
// the spacing, but on 2026-11-08 it drifted (xN 3.00 -> 3.38) because our own Present blocking
// inflates the arrival interval we measure - a feedback loop. Measuring on the producer's clock
// removes that coupling: the game's present interval does not depend on what we do.
static bool g_cad_batch_rt = false;

// Newest published frame's present interval, in ms (0 = unusable). Slot-agnostic on purpose:
// the bridge picks its slot after this decision, and the interval is the same for all of them.
static double producer_interval_ms()
{
    if (!g_ctl) { return 0.0; }
    uint64_t newest = 0;
    double ms = 0.0;
    for (UINT i = 0; i < mgpu::kMaxSlots; ++i) {
        const mgpu::FrameShared& f = g_ctl->frames[i];
        if (f.published == 0) { continue; }
        if (f.frame_id >= newest) { newest = f.frame_id; ms = static_cast<double>(f.frame_time_ms); }
    }
    return (ms > 3.0 && ms < 100.0) ? ms : 0.0;
}

// Phase-accumulator step; returns the count to use for this real frame.

//
// This is the feature that exists for an **unlocked, fluctuating** frame rate, so the two
// things that matter are (a) one trustworthy estimate of "what rate is the input running at"
// and (b) never scheduling more output frames than the panel has vblanks to show.
//
// 2026-11-10 (Wuchang/PBZ, 120 Hz panel, 35-50 fps input) it did neither: it accumulated a
// *single-sample* interval (8-sample EMA) while the log line printed a 16-sample median, and
// the count was capped only by the DLL's ceiling. The log said it plainly:
//
//   input=25.0ms = 3.00 vblanks -> avg 5.00x, 200.0 fps out = 0.60 vblank/frame NOT-EXACT
//   input=16.7ms = 2.00 vblanks -> avg 2.98x, 178.5 fps out = 0.67 vblank/frame NOT-EXACT
//   input=25.0ms = 3.00 vblanks -> avg 3.00x, 120.0 fps out = 1.00 vblank/frame   (correct)
//
// 200 fps on a 120 Hz panel means XeFG spreads its batch over more time than it has: some
// refresh periods show two frames, others none. That is the judder.
static UINT cadence_next_slots()
{
    const double vb = refresh_ms();
    // The *mean*, not the median: this accumulator answers "how many output frames is the time
    // since the last input frame worth", and on a right-skewed distribution the median
    // under-counts by ~12% (see arr_mean_ms). A single long frame is clamped inside the mean so
    // it cannot buy a dozen frames.
    double t_in = arr_mean_ms();
    if (t_in < 0.5) { t_in = (g_arr_last_raw > 0.5) ? g_arr_last_raw : (1000.0 / 60.0); }
    // --cad-batch-rt: measure on the game's clock, not on ours (see producer_interval_ms).
    static bool prod_logged = false;
    if (g_cad_batch_rt) {
        const double p = producer_interval_ms();
        if (p > 0.0) {
            t_in = p;
            if (!prod_logged) {
                prod_logged = true;
                logf_("[lock] --cad-batch-rt: input rate from the producer's own present"
                      " interval (%.2f ms), batch paced over k vblanks\n", p);
            }
        }
    }
    // Optional extra smoothing (g_cad_smooth > 1) on top of the median.
    if (g_cad_smooth > 1) {
        if (g_cad_arr_s <= 0.5) { g_cad_arr_s = t_in; }
        else {
            const double a = 2.0 / (static_cast<double>(g_cad_smooth) + 1.0);
            g_cad_arr_s += (t_in - g_cad_arr_s) * a;
        }
        t_in = g_cad_arr_s;
    }

    // Target output rate. Without --fg-out-hz this is the panel refresh, i.e. "fill every
    // vblank". `want` is how many output frames this input interval is worth - fractional.
    const double panel_hz = (vb > 0.5) ? 1000.0 / vb : 120.0;
    const double out_hz = (g_fg_out_hz > 1.0) ? g_fg_out_hz : panel_hz;
    const double want = t_in * out_hz / 1000.0;

    g_cad_phase += want;
    int k = static_cast<int>(g_cad_phase + 0.5);

    // --vrr: stable count from the moving average, plus a one-shot fill for a genuinely
    // late input.
    //
    // History matters here, because two simpler versions were both worse:
    //   * k = round(mean/vb), rt = mean            -> smooth normally, but a dropped input
    //     (56 ms instead of 28.6) was told "this batch covers 28.6 ms" and the picture sat
    //     still for the rest = a stall ("一 drop 就跳").
    //   * k = floor(raw_gap/vb), rt = raw_gap      -> follows drops, but 40 fps sits exactly on
    //     25.0 ms = 3.000 vblanks, so 24.9 ms floors to 2 and 25.1 ms to 3: k and the budget
    //     wiggled every frame and it was visibly *worse* ("反而变得更卡").
    //
    // So: the normal path is driven by the mean (stable), and only a gap that is clearly
    // abnormal (> 1.4x the mean) is treated as a dropped frame and filled proportionally.
    if (g_vrr) {
        int k = static_cast<int>(t_in / vb + 0.5);
        if (k < 2) { k = 2; }
        const int vmax = static_cast<int>(g_fg_interp_max) + 1;
        if (k > vmax) { k = vmax; }

        // Over-refresh guard *only*. An earlier version capped k by floor(gap / vblank) from the
        // instantaneous gap, which is the wrong quantity: about half of the individual gaps are
        // shorter than the mean, so the cap kept pulling the count down and the picture fell
        // back to leaving holes ("变成和之前取中值的时候一样了", 2026-11-10). The guard now only
        // triggers when the batch would exceed the panel rate by more than 10% (e.g. 240 Hz panel,
        // 10.5 ms gap, k=3 -> 285 fps); normal alternation (3/4 at 28.1 ms on 120 Hz) is untouched.
        const double gap = (g_arr_last_raw > 1.0) ? g_arr_last_raw : t_in;
        auto over_refresh = [&](int kk) {
            return (static_cast<double>(kk) * vb) > (gap * 1.10);
        };
        if (over_refresh(k)) {
            int kf = static_cast<int>(gap / vb);
            if (kf < 2) { kf = 2; }
            k = kf;
        }

        double rt = t_in;                       // the paced budget for this batch
        const double ratio = (t_in > 0.5) ? (gap / t_in) : 1.0;
        // ---- fast path for a load change ------------------------------------------------
        // The count comes from a ~400 ms moving average, which is right for jitter but wrong
        // for a *step*: entering a heavy scene (40 -> 20 fps) or leaving it (20 -> 45) leaves
        // the average stale for about half a second, and every batch in that window is the
        // wrong size - too small (holes, the picture stalls) or too large (over-generated, the
        // picture surges). So when the last gap is clearly off (slower or *faster*), size this
        // one batch from the gap itself. In range (0.7..1.4x) nothing changes: that is the
        // hysteresis band that keeps 25.0 ms vs 25.1 ms from wiggling the count.
        // Without this a dropped input keeps the old count and the last generated frame is shown
        // for the whole extra gap - the stall reported as "一 drop 就跳". Measured again
        // 2026-11-10: switching it off only made it worse, so the fill is not optional.
        if (ratio > 1.4 || ratio < 0.7) {
            int kd = static_cast<int>(gap / vb + 0.5);
            if (kd < 2) { kd = 2; }
            if (kd > vmax) {
                static bool capped = false;
                if (!capped) {
                    capped = true;
                    logf_("[lock] --vrr: the input just needed %d frames (%.1f ms = %.1f vblanks)"
                          " but this DLL allows %d - the output will run slower for a moment"
                          " (raise --interp)\n", kd, gap, gap / vb, vmax);
                }
                kd = vmax;
            }
            // Same over-refresh guard as above, so a burst of fast frames cannot push the
            // output over the refresh rate either.
            if (over_refresh(kd)) {
                int kf = static_cast<int>(gap / vb);
                if (kf < 2) { kf = 2; }
                if (kf < kd) { kd = kf; }
            }
            if (kd != k) {
                static int logs = 8;
                if (logs > 0) {
                    --logs;
                    logf_("[lock] --vrr: load change (%.1f ms vs %.1f ms average, %.2fx) ->"
                          " %d frames over %.1f ms (%.2f ms apart)%s\n",
                          gap, t_in, ratio, kd, gap, gap / static_cast<double>(kd),
                          (logs == 0) ? " (further changes not logged)" : "");
                }
            }
            k = kd;
            rt = gap;                       // this batch really covers this gap
        }

        static bool once = false;
        if (!once) {
            once = true;
            logf_("[lock] --vrr: %d frame(s) per %.1f ms = %.2f ms apart (%.1f fps out);"
                  " vblank=%.2fms vmax=%d; late inputs get proportionally more frames\n",
                  k, t_in, t_in / static_cast<double>(k),
                  1000.0 * static_cast<double>(k) / t_in, vb, vmax);
        }
        g_cad_phase = 0.0;
        g_cad_last_k = static_cast<UINT>(k);
        g_cad_last_tin = rt;            // frameRenderTime = the interval this batch covers
        return static_cast<UINT>(k);
    }

    // Hard cap: never schedule more frames than the vblanks that actually elapsed (rounded up,
    // because a fraction of a vblank still needs one frame). Without this the accumulator ran
    // ahead and the output overshot the panel - the 0.60/0.67 vblank/frame lines above.
    int cap = static_cast<int>(want + 0.999);
    if (cap < 2) { cap = 2; }                   // libxess_fg cannot generate zero frames
    const int kmax = static_cast<int>(g_fg_interp_max) + 1;
    const bool capped_by_dll = (cap > kmax);
    if (capped_by_dll) { cap = kmax; }
    if (k > cap) { k = cap; }

    if (k < 2) {
        if (!g_out_hz_floor_warned) {
            g_out_hz_floor_warned = true;
            logf_("[lock] --fg-out-hz %.0f: a %.1f ms input needs %u generated frame(s),"
                  " but 2x is the minimum here - the output will run at ~%.0f Hz instead."
                  " Use --no-fg for 1:1.\n",
                  out_hz, t_in, (want < 1.0) ? 1u : static_cast<UINT>(want), 2000.0 / t_in);
        }
        k = 2;
    }

    // Bresenham carry, bounded to one frame: a bounded phase means the *next* k can only move
    // by one step, so a rate change walks 2->3->4 instead of jumping (the caller additionally
    // rate-limits the DLL re-configuration, see g_cad_hold_frames).
    g_cad_phase -= static_cast<double>(k);
    if (g_cad_phase > 0.5) { g_cad_phase = 0.5; }
    if (g_cad_phase < -0.5) { g_cad_phase = -0.5; }

    g_cad_last_k = static_cast<UINT>(k);      // frameRenderTime follows this (see fg_render_time_ms)
    g_cad_last_tin = t_in;
    return static_cast<UINT>(k);
}

static double arr_median_ms()
{
    if (g_arr_ring_n == 0) { return g_arrival_ms_ema; }
    double v[kArrRing];
    const UINT n = g_arr_ring_n;
    for (UINT i = 0; i < n; ++i) { v[i] = g_arr_ring[i]; }
    for (UINT i = 1; i < n; ++i) {              // n <= 16: insertion sort is fine
        const double k = v[i];
        int j = static_cast<int>(i) - 1;
        while (j >= 0 && v[j] > k) { v[j + 1] = v[j]; --j; }
        v[j + 1] = k;
    }
    return v[n / 2];
}

static double refresh_ms()
{
    return (g_refresh_hz > 0) ? 1000.0 / static_cast<double>(g_refresh_hz) : 1000.0 / 120.0;
}

// What goes into xefg_swapchain_frame_constant_data_t::frameRenderTime. The guide:
// "On non-Intel GPUs, XeSS-FG can use frameRenderTime to sanity-check presentation
// pacing" - this is the one number that tells the pacer what we think the input
// cadence is, so an EMA with a ~330 ms tail (alpha 0.1 at 30 fps) is exactly wrong
// when the frame time moves. OptiScaler feeds the game's raw value and only
// auto-detects seconds vs milliseconds.
// --input-ms X: pretend the input interval is X ms instead of the measured arrival gap.
// Two uses: (a) a game whose frame pacing is erratic (22-28 ms jitter) can be treated as a
// steady 25 ms; (b) it decides when `slow`/`load` complain and what frameRenderTime XeFG
// sees. It does NOT create GPU time - if the work genuinely needs 27 ms in a 25 ms slot the
// frames still arrive late, they are just no longer reported as "slow".
static double g_input_ms_override = 0.0;

static double input_interval_ms()
{
    return (g_input_ms_override > 1.0) ? g_input_ms_override : g_arrival_ms_ema;
}

// Raw: the interval the producer actually delivered. Most responsive, and the noisiest -
// it feeds one sample of jitter straight into the pacer's plan.
//
// v29: "delivered" now means the *game's* clock (frames[].frame_qpc_ms, 1 ms resolution),
// not the WGC arrival (SystemRelativeTime, quantised to whole vblanks). The WGC value is
// only a fallback for the first frames and for the - no-producer case.
// The game-clock helpers live in 140_frame.inc (this module is earlier in the TU), so they
// are forward-declared here. They return 0 until a sample exists.
static double game_raw_ms();
static double game_ema_ms();
static double game_median_ms();
static double game_rate_span_hz();
static int    game_rate_moving();   // 1 = rate moving, 0 = steady, -1 = no data yet

static double rt_raw_value()
{
    const double g = game_raw_ms();
    if (g > 0.5) { return g; }
    return (g_arr_last_raw > 0.0) ? g_arr_last_raw : g_arrival_ms_ema;
}

// Quant: 16-sample median snapped to whole vblanks (plus the single-frame spike handling
// below). This is the cadence the pacer can actually lay out, so its sanity check stops
// fighting the real pacing.
static double rt_quant_value()
{
    const double vb = refresh_ms();
    // v29: snap the *game's* median; the WGC median is vblank-quantised already, which
    // is exactly the information loss that made 39 fps look like a locked 40.
    const double gm = game_median_ms();
    const double base_ms = (gm > 0.5) ? gm : arr_median_ms();
    const double last_ms = (game_raw_ms() > 0.5) ? game_raw_ms() : g_arr_last_raw;
    int k = static_cast<int>(base_ms / vb + 0.5);
    if (k < 1) { k = 1; }
    const double plan = static_cast<double>(k) * vb;

    // ---- single-frame spikes -------------------------------------------------
    // A fast camera turn (or a streamed asset) makes the game miss its slot once: the
    // input arrives 2 vblanks late instead of 1. Telling XeFG the *plan* length for that
    // frame is what turns one late input into an empty refresh period - it lays its batch
    // out as if it had `plan` ms and the rest of the gap shows nothing (measured:
    // `out: vblanks > presents`, the picture hitches).
    // Feeding the real, vblank-snapped length instead lets the same batch be spread over
    // the longer gap: motion is a touch slower for that one interval, but there is no
    // hitch. That is the difference between "the game dipped to 57 fps" and "the picture
    // juddered".
    //
    // NOT in cadence mode (2026-11-10). There the batch size comes from the phase accumulator,
    // and this branch would hand XeFG a *different* interval than the one the batch covers -
    // the log showed exactly that:
    //     rt=41.7ms (5 vblanks)  input=25.0ms (3 vblanks)  interp=2 (batch of 3 frames)
    // i.e. 3 frames told to fill 5 vblanks: some refresh periods get two frames, others none,
    // and the eye sees the picture "jump". Under an unlocked, fluctuating frame rate this
    // branch fires on almost every frame (any single extra vblank), so it is not a rare-case
    // fix any more - the accumulator itself already absorbs rate changes (bounded phase, one
    // count step per frame). A genuinely isolated hitch in cadence mode is left to
    // `--fg-rt-spike 1 --fg-cad-rt 0`.
    if (g_fg_rt_spike && !g_interp_cadence && last_ms > plan * kSpikeRatio &&
        last_ms < 100.0) {
        int kr = static_cast<int>(last_ms / vb + 0.5);
        if (kr < k) { kr = k; }
        const int kcap = k * 3;              // never chase a real hitch (>3x the plan)
        if (kr > kcap) { kr = kcap; }
        if (kr > k) {
            const double rt = static_cast<double>(kr) * vb;
            if (g_spike_logs_left > 0) {
                --g_spike_logs_left;
                logf_("[lock] rt spike: last input %.1fms (%.1f vblanks) > plan %.1fms"
                      " - frameRenderTime %.1fms for this frame (%.1f vblanks)%s\n",
                      last_ms, last_ms / vb, plan, rt, rt / vb,
                      (g_spike_logs_left == 0) ? " (further spikes not logged)" : "");
            }
            ++g_spike_count;
            return rt;
        }
    }
    return plan;
}

// What the pacer is actually being fed (the breakdown line prints this). In cadence mode
// fg_render_time_ms() returns a batch-derived value, so the --fg-rt-mode name alone would
// read "quant" while something else is what XeFG got.
static const char* fg_rt_feed_name()
{
    if (g_interp_cadence && g_fg_cad_rt && g_cad_last_k >= 2) {
        const bool capped = (g_fg_out_hz > 1.0)
                         && (g_fg_out_hz < 0.999 * (1000.0 / refresh_ms()));
        return capped ? "cad:gap" : "cad:batch";
    }
    return fg_rt_mode_name();
}

static double fg_render_time_ms()
{
    if (g_fg_rt_zero) { return 0.0; }
    // Cadence mode: feed the *same* interval the batch size was derived from.
    //
    // This is the one invariant that matters: `k` frames are handed to XeFG, so the budget it
    // is told must be the interval those k frames cover - not a snapped plan that can be
    // several vblanks longer. The 2026-11-10 log had "rt=41.7ms (5 vblanks), input=25.0ms
    // (3 vblanks), batch of 3 frames": 3 frames told to fill 5 vblanks, so the pacer puts two
    // in one refresh period and leaves the next empty - the eye reads that as a jump.
    //
    // Note this is *not* k*vblank (which was measured to drift: Present() blocks on the
    // pacer's budget, which inflates the very interval we measure, and the loop has no fixed
    // point - see the g_fg_cad_rt comment). g_cad_last_tin is the measured median the count
    // was chosen from, so feeding it back changes nothing about the measurement.
    if (g_interp_cadence && g_cad_last_k >= 2 && g_cad_last_tin > 0.5) {
        // --cad-batch-rt: k frames fill exactly k vblanks, so tell XeFG exactly that. Safe now
        // because the count came from the *producer's* clock (g_cad_batch_rt), so this budget
        // cannot feed back into the measurement.
        if (g_cad_batch_rt) {
            static bool onceb = false;
            if (!onceb) {
                onceb = true;
                logf_("[lock] cadence: frameRenderTime = %u x %.2f ms (the vblanks this batch"
                      " fills) - --cad-batch-rt\n", g_cad_last_k, refresh_ms());
            }
            return static_cast<double>(g_cad_last_k) * refresh_ms();
        }
        static bool once = false;
        if (!once) {
            once = true;
            logf_("[lock] cadence: frameRenderTime = the interval the batch covers"
                  " (measured %.1fms for %u frames) - --fg-cad-rt 1 switches to k*vblank,"
                  " --fg-rt-mode applies when cadence is off\n",
                  g_cad_last_tin, g_cad_last_k);
        }
        return g_cad_last_tin;
    }
    if (g_interp_cadence && g_fg_cad_rt && g_cad_last_k >= 2) {
        // The batch must be paced over the time it actually covers. Filling every vblank
        // means k frames occupy k vblanks, so the budget is k * vblank - not the median
        // input interval, which contradicts the batch whenever the count is not the one the
        // median implies (a 4-frame batch told "25 ms" squeezes 4 frames into 3 vblanks and
        // then idles for one, i.e. a visible hitch on every such batch).
        //
        // With --fg-out-hz the frames do *not* fill every vblank (fewer frames than there
        // are vblanks), so the whole batch is spread over the real input gap instead.
        const bool capped = (g_fg_out_hz > 1.0) && (g_fg_out_hz < 0.999 * (1000.0 / refresh_ms()));
        const double rt = capped
            ? ((g_cad_last_tin > 0.5) ? g_cad_last_tin : g_cad_last_k * refresh_ms())
            : static_cast<double>(g_cad_last_k) * refresh_ms();
        if (!g_cad_rt_logged) {
            g_cad_rt_logged = true;
            logf_("[lock] cadence: frameRenderTime = batch * vblank (%.1fms for %u frames);"
                  " --fg-cad-rt 0 restores the median feed\n", rt, g_cad_last_k);
        }
        return rt;
    }
    switch (g_fg_rt_mode) {
    case kFgRtRaw:
        return rt_raw_value();
    case kFgRtEma:
        // The forwarded interval as an EMA (alpha 0.1, i.e. ~10 frames) - the historical
        // default before quant existed. Now only an A/B option: in fixed-multiplier mode it
        // measured *worse* than auto in all three paired rounds (0.2/0.4/0.5% empty vblanks
        // vs 0.1/0.1/0.3%, max hole 4-6 vblanks vs 2), because a smooth estimate lags the
        // step when the throttled input rate actually moves. See PERF_BASELINE 3.23.
        //
        // v29: prefer the game-clock EMA (accepted-to-accepted). The old source was
        // g_frame_ms_ema, which is measured with GetTickCount64 and quantised to 1 ms on a
        // 15.6 ms clock - it cannot see a 3.6 ms step at all.
        {
            const double ge = game_ema_ms();
            if (ge > 0.5) { return ge; }
            return (g_arrival_ms_ema > 0.5) ? g_arrival_ms_ema : rt_quant_value();
        }
    case kFgRtMedian:
        {
            const double gm = game_median_ms();
            return (gm > 0.5) ? gm : arr_median_ms();
        }
    case kFgRtAuto:
        // v30: no quant/raw decision any more - that switch was itself a step, and a scene
        // change (40 -> 36 fps) flipped it while the eye was watching.
        //
        // rt_auto_feed_ms() returns max(m*vblank, median), ramped: spacing is never worse
        // than one output per vblank (no drops), and a slower scene widens the batch over
        // ~0.15 s. The residual is a constant motion-speed error proportional to the deficit,
        // which reads as "the game is a bit slower", not as judder.
        return rt_auto_feed_ms();
    case kFgRtQuant:
    default:
        return rt_quant_value();
    }
}

// --interp-auto: choose N so that (N+1) output frames per input frame land on whole
// vblanks, i.e. N + 1 ~= T_in / vblank.
//
// "round" (default) sits closest to a whole vblank count; "floor" never asks for
// more frames than the panel can show in one input interval. Measured 2026-11-07
// (PBZ, 120 Hz, input 26/32/47 ms): floor dropped to 3x at 32 ms (3.84 vblanks,
// 93.8 fps = 1.28 vblank/frame) while round kept 4x (125 fps, 4% over-subscribed
// but only ~0.16 vblanks of error) - the round answer was measurably smoother and
// stopped the 3x/4x churn. Keep floor only for A/B.
static bool g_interp_auto = false;
static bool g_interp_auto_round = true;
static int  g_auto_pending = -1;
static UINT g_auto_hits = 0;
static bool g_auto_capped_logged = false;

static double dabs_(double v) { return (v < 0.0) ? -v : v; }

// ================= --dyn-mfg: OptiScaler 的 Dynamic MFG（完整控制器）===========
//
// Uses the verbatim ported state machine in src/xefg_dynamic_count.h (819 lines, from
// OptiScaler, MIT). Unlike my earlier hand-written version - which computed
// floor(target / input fps), oscillated 2x<->3x every 2 s on this game and could not
// recover from a 6x start (docs/findings/FINAL_CONFIG.md 9.17/9.18) - this one:
//   * keeps the presented rate nearest the target from the measured frame time and a
//     LEARNED cost of one generated frame, instead of the (poisoned) input fps;
//   * holds every step (0.3 s up, 1 s down) and verifies the 1.5 s after a change,
//     undoing a step that did not pay off;
//   * doubles its back-off while a step stays blocked, and requires every generated
//     frame to earn 30% of the rate a free frame would add;
//   * supports 1X (generation off) as a normal state.
//
// Called once per REAL frame (its holds count frames, not report windows), before the
// resources are tagged. now_ms/wait_ms come from the caller, where both are in scope.
static double g_dyn_target = 0.0;        // --fg-target N (0 = refresh - 4)
static int    g_dyn_rounding = 1;        // --fg-round 0 at most / 1 nearest / 2 at least
static bool   g_dyn_allow1x = true;      // --fg-allow-1x off => 2x is the floor
static bool   g_dyn_fg_off = false;      // is FG currently switched off by us?
static XeFG_DynamicCount g_dyn_ctrl;     // the ported controller
static double g_dyn_log_ms = 0.0;        // last state log

static double dyn_target_fps()
{
    if (g_dyn_target > 0.0) { return g_dyn_target; }
    const double r = static_cast<double>(g_refresh_hz);
    if (r < 1.0) { return 0.0; }
    return (r > 60.0) ? (r - 4.0) : r;    // 116 at 120 Hz, as OptiScaler defaults to
}

// count = interpolated frames (1 = 2x ... 5 = 6x); 0 = 1X, generation off.
static void fg_dyn_mfg_apply(int count)
{
    if (g_df_1x_mode) { return; }   // v0.1.71：1X 门控优先于 dyn-mfg
    if (count <= 0) {
        if (!g_dyn_fg_off) {
            const xefg_swapchain_result_t r = g_api.SetEnabled(g_fg, 0);
            logf_("[lock] dyn-mfg: 1X (frame generation off): %s (%d)\n", xefg_str(r), (int)r);
            if (r == XEFG_SWAPCHAIN_RESULT_SUCCESS) { g_dyn_fg_off = true; }
        }
        return;
    }
    if (g_dyn_fg_off) {
        const xefg_swapchain_result_t r = g_api.SetEnabled(g_fg, 1);
        logf_("[lock] dyn-mfg: back on: %s (%d)\n", xefg_str(r), (int)r);
        if (r != XEFG_SWAPCHAIN_RESULT_SUCCESS) { return; }
        g_dyn_fg_off = false;
    }
    fg_set_interp(static_cast<UINT>(count), "dyn-mfg");
}

static void fg_dyn_mfg_frame(double now_ms, double wait_ms)
{
    if (!g_dyn_mfg || g_refresh_hz < 1) { return; }
    const double target = dyn_target_fps();
    if (target <= 0.0) { return; }

    XeFG_DynamicCount::Sample s{};
    s.nowMs = now_ms;
    // The game's own frame interval: the raw last arrival (the controller keeps its own
    // EMA and rejects anything above 250 ms as a hitch).
    s.frameMs = (g_arr_last_raw > 0.5) ? g_arr_last_raw : g_arrival_ms_ema;
    // The part of the interval spent waiting inside the present path.
    s.waitMs = wait_ms;
    s.targetFps = target;
    s.refreshFps = static_cast<double>(g_refresh_hz);
    s.limitFps = 0.0;                       // no in-process limiter
    s.maxCount = static_cast<int>(g_fg_interp_max);
    s.currentCount = g_dyn_fg_off ? 0 : static_cast<int>(g_fg_interp_actual);
    s.rounding = g_dyn_rounding;
    s.minCount = g_dyn_allow1x ? 0 : 1;

    const int want = g_dyn_ctrl.Update(s);
    const int have = s.currentCount;
    if (want == have) {
        // A state line every 5 s, so a log always shows what the controller thinks.
        if (now_ms - g_dyn_log_ms >= 5000.0) {
            g_dyn_log_ms = now_ms;
            logf_("[lock] dyn-mfg: %dx held: presented %.1f fps, target %.1f, lower %.1f,"
                  " wait %.0f%%, frame cost %.2f ms, back-off %.0f s, %s\n",
                  have + 1, g_dyn_ctrl.PresentedFps(), g_dyn_ctrl.TargetFps(),
                  g_dyn_ctrl.LowerFps(), g_dyn_ctrl.WaitShare() * 100.0,
                  g_dyn_ctrl.FrameCostMs(), g_dyn_ctrl.BackoffMs() / 1000.0,
                  g_dyn_ctrl.Uncapped() ? "uncapped" : "capped");
        }
        return;
    }

    static const char* reasons[] = { "", "up", "down", "try down", "undo", "no gain, back" };
    const auto reason = g_dyn_ctrl.LastReason();
    const char* why = (reason != XeFG_DynamicCount::Reason::None)
                    ? reasons[static_cast<int>(reason)] : "";
    logf_("[lock] dyn-mfg: %dx -> %dx (%s): presented %.1f fps, target %.1f, lower %.1f,"
          " wait %.0f%%, frame cost %.2f ms, back-off %.0f s\n",
          have + 1, want + 1, why, g_dyn_ctrl.PresentedFps(), g_dyn_ctrl.TargetFps(),
          g_dyn_ctrl.LowerFps(), g_dyn_ctrl.WaitShare() * 100.0,
          g_dyn_ctrl.FrameCostMs(), g_dyn_ctrl.BackoffMs() / 1000.0);
    fg_dyn_mfg_apply(want);
    g_dyn_log_ms = now_ms;
}

static void fg_auto_interp_tick(const char* why)
{
    if (!g_interp_auto || g_refresh_hz == 0 || g_fg_interp_max < 2) { return; }
    const double t_in = arr_median_ms();
    if (t_in < 1.0) { return; }
    const double slots = t_in / refresh_ms();          // vblanks per input frame
    int k = g_interp_auto_round ? static_cast<int>(slots + 0.5)
                                : static_cast<int>(slots);
    if (k < 2) { k = 2; }                              // 1 frame = no generation
    const int kmax = static_cast<int>(g_fg_interp_max) + 1;
    bool capped = false;
    if (k > kmax) { k = kmax; capped = true; }
    const int want = k - 1;

    if (capped && !g_auto_capped_logged) {
        g_auto_capped_logged = true;
        logf_("[lock] --interp-auto: input %.1fms wants %dx for a whole-vblank cadence"
              " but this DLL caps at %ux - staying at %ux (VRR or a faster game frame"
              " rate are the only ways to 120 here)\n",
              t_in, static_cast<int>(slots + 0.5), g_fg_interp_max + 1,
              g_fg_interp_actual + 1);
    }

    if (want == static_cast<int>(g_fg_interp_actual)) {
        g_auto_pending = -1;
        g_auto_hits = 0;
        return;
    }
    // Only move when the new count is meaningfully closer to a whole number of
    // vblanks than the current one: a 0.1 vblank difference is not worth a model
    // switch (and the switch costs a visible hitch).
    const double err_want = dabs_(slots - static_cast<double>(k));
    const double err_have = dabs_(slots - static_cast<double>(g_fg_interp_actual + 1));
    if (err_want + 0.15 > err_have) {
        g_auto_pending = -1;
        g_auto_hits = 0;
        return;
    }

    if (want == g_auto_pending) {
        if (++g_auto_hits >= 2) {                      // stable for two windows
            g_auto_pending = -1;
            g_auto_hits = 0;
            fg_set_interp(static_cast<UINT>(want), why);
        }
    } else {
        g_auto_pending = want;
        g_auto_hits = 1;
    }
}

// The overlay has to fill the monitor the game is on, NOT the capture size.
//
// Those differ as soon as VSR/DSR is in play: the game renders and presents at
// 5120x2880 while the panel is 3840x2160. Sizing the window from the capture
// pixels would make a 4K output get stretched to 5K by DXGI and then downscaled
// to 4K by the driver - two resamples for nothing. Sized to the monitor, a 4K
// output lands exactly 1:1 on a 4K desktop (and a 5K output still fills a 5K
// desktop as before).
static void overlay_size(UINT* x, UINT* y, UINT* w, UINT* h)
{
    RECT r{};
    overlay_rect(&r);
    *x = static_cast<UINT>(r.left);
    *y = static_cast<UINT>(r.top);
    *w = static_cast<UINT>(r.right - r.left);
    *h = static_cast<UINT>(r.bottom - r.top);

    logf_("[lock] overlay fits the monitor %ux%u at (%u,%u) (capture %ux%u)\n",
          *w, *h, *x, *y, g_full_w, g_full_h);
    if (*w != g_full_w || *h != g_full_h) {
        logf_("[lock]   captured %ux%u will be resampled once by us to the output size;"
              " pick it with --scale/--den so it matches the panel for a 1:1 present\n",
              g_full_w, g_full_h);
    }
}

static bool init_fg()
{
    // --overlay-monitor must name a display the *consumer* adapter drives, otherwise every
    // CreateSwapChainForHwnd attempt returns E_ACCESSDENIED and bridge would exit with no
    // picture - the opposite of a useful fallback. Validate it here and fall back to the
    // game window's display instead.
    if (g_overlay_monitor >= 0 && g_consumer_adapter) {
        const HMONITOR want = overlay_monitor(g_game_wnd);
        if (!drives_monitor(g_consumer_adapter.Get(), want)) {
            logf_("[lock] WARNING: --overlay-monitor %d is not driven by the consumer"
                  " adapter (%ls), so the swap chain cannot be created there - presenting"
                  " on the game window's display instead. Put both displays on one GPU, or"
                  " use --gpu to move frame generation to the card that drives that"
                  " display.\n", g_overlay_monitor, g_consumer_desc.Description);
            g_overlay_monitor = -1;
        }
    }

    UINT ox = 0, oy = 0, ow = 0, oh = 0;
    overlay_size(&ox, &oy, &ow, &oh);
    g_bridge_wnd = create_bridge_window(ow, oh);
    if (!g_bridge_wnd) { logf_("[lock] window creation FAILED\n"); return false; }

    xefg_swapchain_result_t r = g_api.D3D12CreateContext(g_device.Get(), &g_fg);
    logf_("[lock] xefgSwapChainD3D12CreateContext: %s (%d)\n", xefg_str(r), (int)r);
    if (r != XEFG_SWAPCHAIN_RESULT_SUCCESS) { return false; }

    // Let the library explain itself. Without this the only symptom of a refused
    // interpolation is frameGenResult = ERR_INVALID_ARGUMENT.
    g_api.SetLoggingCallback(g_fg, XEFG_SWAPCHAIN_LOGGING_LEVEL_DEBUG, fg_log_cb, nullptr);

    // How many interpolated frames this DLL adds on THIS device. 1 means the
    // vendor check won: 2x only, whatever --interp says.
    {
        xefg_swapchain_properties_t props{};
        if (g_api.GetProperties(g_fg, &props) == XEFG_SWAPCHAIN_RESULT_SUCCESS) {
            g_fg_interp_max = props.maxSupportedInterpolations ? props.maxSupportedInterpolations : 1;
            logf_("[lock] maxSupportedInterpolations = %u (descriptors=%u)\n",
                  g_fg_interp_max, props.requiredDescriptorCount);
        } else {
            g_fg_interp_max = 1;
            logf_("[lock] GetProperties FAILED - assuming 1 interpolated frame\n");
        }
    }

    // Only a *request* above what the DLL allows means the patch failed. With --interp 1
    // (2x) the patch code deliberately does nothing ("nothing to patch"), so warning here
    // was a false alarm - it fired on every plain 2x run and made people distrust the log.
    if (g_unlock_mfg && g_fg_interp_max <= 1 &&
        (g_fg_interp > 1 || g_interp_cadence || g_interp_auto || g_dyn_mfg)) {
        logf_("[lock] WARNING: --unlock-mfg is on and more than 2x was requested, but the"
              " DLL still reports 1 interpolated frame. The patch did not take - do not"
              " expect MFG.\n");
    }

    UINT want_interp = (g_fg_interp > 0) ? static_cast<UINT>(g_fg_interp) : g_fg_interp_max;
    // --interp-cadence starts at the maximum so the count can go either way per frame
    // without a re-init; cadence_next_slots() then sets 1..max every frame.
    if (g_interp_cadence) { want_interp = g_fg_interp_max; }
    // --dyn-mfg starts at 4x even when the ceiling is 6x: starting at 6x at 4K measured
    // 45 ms of GPU wait per real frame and collapsed the loop to 13 fps
    // (bridge_pbz_dynmfg.txt). The controller now only climbs with evidence.
    if (g_dyn_mfg) { want_interp = (g_fg_interp_max >= 3) ? 3u : g_fg_interp_max; }
    if (want_interp < 1) { want_interp = 1; }
    if (want_interp > g_fg_interp_max) {
        logf_("[lock] --interp %d above this DLL's limit (%u) - using %u\n",
              g_fg_interp, g_fg_interp_max, g_fg_interp_max);
        want_interp = g_fg_interp_max;
    }
    g_fg_interp_actual = want_interp;

    if (g_fg_interp_max <= 1) {
        logf_("[lock] MFG unavailable: libxess_fg.dll allows 1 interpolated frame here,"
              " so the output is 2x.\n");
        logf_("[lock]   a community MFG build (plus a matching libxell.dll) raises this;"
              " select it with --fg-lib <path>\n");
        if (g_fg_interp > 1) {
            logf_("[lock]   --interp %d ignored, running 2x\n", g_fg_interp);
        }
    } else {
        logf_("[lock] MFG available: up to %ux (%u interpolated frames per real frame)\n",
              g_fg_interp_max + 1, g_fg_interp_max);
        logf_("[lock]   running %ux (%u interpolated)\n", want_interp + 1, want_interp);
    }
    if (!g_api.has_mfg()) {
        logf_("[lock] note: DLL has no SetNumInterpolatedFrames, so the count cannot be"
              " changed at runtime\n");
    }

    // XeLL must be attached BEFORE the proxy swap chain is initialized: without
    // it InitFromSwapChain fails with ERR_LATENCY_REDUCTION_UNSUPPORTED (-15).
    const xell_result_t xr = xellD3D12CreateContext(g_device.Get(), &g_xell);
    logf_("[lock] xellD3D12CreateContext: %d\n", (int)xr);
    if (xr == XELL_RESULT_SUCCESS) {
        // Creating the context is not enough - XeLL has to be *enabled*, and
        // xefgSwapChainSetEnabled returns ERR_LATENCY_REDUCTION_UNSUPPORTED (-15)
        // until bLowLatencyMode is on.
        xell_sleep_params_t sp{};
        sp.minimumIntervalUs = 0;
        sp.bLowLatencyMode = g_xell_mode;
        const xell_result_t sr = xellSetSleepMode(g_xell, &sp);
        logf_("[lock] xellSetSleepMode(lowLatency): %d\n", (int)sr);

        const xefg_swapchain_result_t lr =
            g_api.SetLatencyReduction(g_fg, reinterpret_cast<void*>(g_xell));
        logf_("[lock] SetLatencyReduction: %s (%d)\n", xefg_str(lr), (int)lr);
    } else {
        logf_("[lock] no XeLL context - XeSS-FG cannot initialize\n");
        return false;
    }

    DXGI_SWAP_CHAIN_DESC1 sc{};
    if (g_scale > 0.0f) {
        sc.Width  = (static_cast<UINT>(g_full_w * g_scale)) & ~1u;
        sc.Height = (static_cast<UINT>(g_full_h * g_scale)) & ~1u;
    } else if (g_out_den > 1) {
        sc.Width  = g_full_w / static_cast<UINT>(g_out_den);
        sc.Height = g_full_h / static_cast<UINT>(g_out_den);
    } else {
        sc.Width  = g_full_w;
        sc.Height = g_full_h;
    }
    sc.Format = DXGI_FORMAT_R10G10B10A2_UNORM;      // HDR10, the only format XeSS-FG accepts
    sc.SampleDesc.Count = 1;
    sc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    if (g_tearing) { sc.Flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING; }
    sc.BufferCount = g_swap_buffers;    // two presents per input frame out of this ring
    sc.Scaling = DXGI_SCALING_STRETCH;
    sc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    sc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;

    DXGI_SWAP_CHAIN_FULLSCREEN_DESC fs{};
    fs.Windowed = TRUE;

    // D3D12 devices do not implement IDXGIDevice (E_NOINTERFACE), so the factory
    // must be found through the device adapter LUID.
    ComPtr<IDXGIFactory2> factory;
    ComPtr<IDXGIFactory4> f4;
    {
        const LUID luid = g_device->GetAdapterLuid();
        logf_("[lock] device LUID %08lX:%08lX\n",
              static_cast<unsigned long>(luid.HighPart),
              static_cast<unsigned long>(luid.LowPart));

        HRESULT h = CreateDXGIFactory2(0, IID_PPV_ARGS(&f4));
        logf_("[lock] CreateDXGIFactory2: hr=0x%08lX\n", static_cast<unsigned long>(h));
        if (FAILED(h)) { return false; }

        ComPtr<IDXGIAdapter1> ad;
        h = f4->EnumAdapterByLuid(luid, IID_PPV_ARGS(&ad));
        logf_("[lock] EnumAdapterByLuid: hr=0x%08lX\n", static_cast<unsigned long>(h));
        if (SUCCEEDED(h) && ad) {
            h = ad->GetParent(IID_PPV_ARGS(&factory));
            logf_("[lock] Adapter->GetParent(IDXGIFactory2): hr=0x%08lX\n",
                  static_cast<unsigned long>(h));
        }
        if (!factory) { f4.As(&factory); }
        if (!factory) { logf_("[lock] no DXGI factory\n"); return false; }

        // Which adapter drives the monitor our window sits on? A mismatch here is
        // one way CreateSwapChainForHwnd ends in E_ACCESSDENIED.
        const HMONITOR mon = MonitorFromWindow(g_bridge_wnd, MONITOR_DEFAULTTOPRIMARY);
        logf_("[lock] window monitor %p\n", reinterpret_cast<void*>(mon));
        for (unsigned i = 0;; ++i) {
            ComPtr<IDXGIAdapter1> a;
            if (f4->EnumAdapters1(i, &a) == DXGI_ERROR_NOT_FOUND) { break; }
            DXGI_ADAPTER_DESC1 d{};
            a->GetDesc1(&d);
            for (unsigned j = 0;; ++j) {
                ComPtr<IDXGIOutput> out;
                if (a->EnumOutputs(j, &out) == DXGI_ERROR_NOT_FOUND) { break; }
                DXGI_OUTPUT_DESC od{};
                out->GetDesc(&od);
                const bool ours = (od.Monitor == mon);
                logf_("[lock]   '%ls' output %u %p%s\n", d.Description, j,
                      reinterpret_cast<void*>(od.Monitor), ours ? "  <== our window" : "");

                // HDR state decides how the frame has to be handed to the display.
                ComPtr<IDXGIOutput6> o6;
                if (ours && SUCCEEDED(out.As(&o6))) {
                    DXGI_OUTPUT_DESC1 od1{};
                    if (SUCCEEDED(o6->GetDesc1(&od1))) {
                        DEVMODEW dm{};
                        // The mode of the display we present on, not of the primary one:
                        // with --overlay-monitor they are different monitors, and quant
                        // would otherwise snap frameRenderTime to the wrong vblank.
        if (overlay_display_mode(&dm)) {
            logf_("[lock] display mode: %lux%lu @ %lu Hz%s\n",
                  dm.dmPelsWidth, dm.dmPelsHeight, dm.dmDisplayFrequency,
                  (g_overlay_monitor >= 0) ? " (overlay monitor)" : "");

            g_refresh_hz = dm.dmDisplayFrequency;
            // A fixed multiplier needs the panel to actually run at the target output
            // rate. 4K HDR over a link without DSC lands on 59/60 Hz, and then 4x can
            // never show more than ~60 fps no matter what the generator does.
            if (g_refresh_hz > 0 && g_refresh_hz < 100) {
                const unsigned mul = static_cast<unsigned>(g_fg_interp + 1);
                logf_("[lock] WARNING: panel runs at %lu Hz - fixed %ux needs %lu Hz for"
                      " %.1f fps input; the output will cap near %lu fps. Check the display"
                      " mode and the cable (4K HDR 120 Hz needs DP 1.4 + DSC or HDMI 2.1).\n",
                      dm.dmDisplayFrequency, mul,
                      static_cast<unsigned long>(dm.dmDisplayFrequency * mul),
                      static_cast<double>(dm.dmDisplayFrequency) / static_cast<double>(mul),
                      dm.dmDisplayFrequency);
            }
        }
        logf_("[lock]   colour space %d (%s) bits=%u maxLum=%.0f maxFull=%.0f\n",
                              (int)od1.ColorSpace,
                              (od1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020)
                                  ? "HDR10 active" : "SDR (no HDR10)",
                              od1.BitsPerColor, od1.MaxLuminance, od1.MaxFullFrameLuminance);
                    }
                }
            }
        }
    }

    xefg_swapchain_d3d12_init_params_t ip{};
    // Last chance to learn what the game declared: the add-on only knows MVJittered (and the
    // depth sign) once the game has created its DLSS feature, which can easily be after
    // peek_producer()/open_shared() ran. Re-read the freshest flags here - after this point
    // the init flags are frozen for the whole run.
    if (g_ctl != nullptr) {
        g_producer_flags = g_ctl->producer.input_flags;
        adopt_producer_hints(g_producer_flags);
    }
    // The count asked for here is the CAPACITY (SDK: maxInterpolatedFrames is an upper
    // bound; xefg_swapchain_d3d12.h:41-55). The live count is applied with
    // SetNumInterpolatedFrames after SetEnabled. Older DLLs without that export can only
    // use the init value, so they keep the current request.
    ip.maxInterpolatedFrames = (g_api.has_mfg() && g_fg_interp_max > 0)
                                   ? g_fg_interp_max : want_interp;
    ip.initFlags = g_fg_depth_inv ? XEFG_SWAPCHAIN_INIT_FLAG_INVERTED_DEPTH
                                  : XEFG_SWAPCHAIN_INIT_FLAG_NONE;
    // NDC velocity must be *declared*: without the flag XeFG reads the field as UV (0..1) and
    // a [-1,1] source comes out wrong. OptiScaler does exactly this pair - the flag plus
    // mvScaleY *= size.y * -0.5 (inputs/FG/XeFG_Inputs_Dx12.cpp:521); our producer publishes
    // the matching (w/2, -h/2) scale along with the kInputFlagMvNdc bit
    // (docs/findings/OPTISCALER_QUIRKS.md 3.1).
    const bool ndc_mv = (g_producer_flags & mgpu::kInputFlagMvNdc) != 0;
    if (ndc_mv) { ip.initFlags |= XEFG_SWAPCHAIN_INIT_FLAG_USE_NDC_VELOCITY; }
    // JITTERED_MV makes the library take the frame's jitter back out of the velocity
    // ("Remove jitter from input velocity", xefg_swapchain.h:95). OptiScaler sets it from
    // the game's DLSS MVJittered flag; UE5 titles do report that flag, so their vectors keep
    // the +-0.5 px Halton offset and XeFG read it as real motion (= model-edge smear).
    // HIGH_RES_MV deliberately stays out: the SDK marks it
    // "Deprecated. Setting this flag has no effect." (xefg_swapchain.h:91).
    if (g_fg_jittered_mv) { ip.initFlags |= XEFG_SWAPCHAIN_INIT_FLAG_JITTERED_MV; }
    // P1-F: UI alpha convention is frozen at context creation. The producer publishes
    // kUiFlagPremultiplied for the game/synth UI plane; only an explicit "not
    // premultiplied" needs the XeFG flag. Patch-only chains tag H' alone (mode 4), so
    // this is inert there; it matters for a title that tags UIColorAndAlpha late.
    const uint32_t ui_flags = (g_ctl != nullptr) ? g_ctl->streams[3].ui_flags : 0u;
    if (ui_flags != 0u && (ui_flags & mgpu::kUiFlagPremultiplied) == 0u) {
        ip.initFlags |= XEFG_SWAPCHAIN_INIT_FLAG_UITEXTURE_NOT_PREMUL_ALPHA;
        logf_("[lock] UI stream declares straight alpha - UITEXTURE_NOT_PREMUL_ALPHA set\\n");
    }
    if (ip.initFlags != XEFG_SWAPCHAIN_INIT_FLAG_NONE) {
        logf_("[lock] initFlags=0x%x (inverted_depth=%d jittered_mv=%d ndc_velocity=%d)\n",
              static_cast<unsigned>(ip.initFlags), g_fg_depth_inv ? 1 : 0,
              g_fg_jittered_mv ? 1 : 0, ndc_mv ? 1 : 0);
    }
    // AUTO needs to be set whenever stream 3 or the stream-4 support patch is *reserved*,
    // not only when a source is already selected: the producer picks its source after the
    // first P/H records (late FG tags), and v34's patch is only known later. With
    // composition still DISABLED, AUTO + no tags behaves exactly like NONE; once a source
    // appears, SetUiCompositionState(ENABLED) can actually take effect. --fg-ui-none still
    // forces NONE.
    const bool ui_source_on = g_ctl != nullptr && g_ctl->ui_source != mgpu::kUiSourceOff;
    const bool ui_cli_optin = (g_ui_unblend && g_ui_source_mode != 0) || g_hudless_stream;
    const bool have_ui_stream = g_ctl && g_ctl->streams[3].slot_size != 0 &&
                                g_ctl->streams[3].width >= 64;
    const bool have_patch_stream = g_ctl && g_ctl->streams[4].slot_size != 0 &&
                                   g_ctl->streams[4].width >= 64;
    if (g_ctl && ((g_ctl->streams[3].slot_size != 0 && g_ctl->streams[3].width >= 64) ||
                  (g_ctl->streams[4].slot_size != 0 && g_ctl->streams[4].width >= 64)) &&
        !ui_source_on && !ui_cli_optin) {
        logf_("[lock] note: stream 3/4 reserved but no producer source is selected yet"
              " - AUTO is set so a late source (HUDless patch / synth) can enable"
              " composition without re-init\n");
    }
    ip.uiMode = (!g_fg_ui_none && (have_ui_stream || have_patch_stream))
                    ? XEFG_SWAPCHAIN_UI_MODE_AUTO
                    : XEFG_SWAPCHAIN_UI_MODE_NONE;
    ip.creationNodeMask = 1;
    ip.visibleNodeMask  = 1;

    if (g_out_den > 1 || g_scale > 0.0f) {
        // XeSS-FG creates the native swap chain from our description but does not keep
        // DXGI_SCALING_STRETCH, so a smaller back buffer is shown 1:1 in the corner.
        // Creating the swap chain here (with STRETCH) and handing it over fixes that.
        r = XEFG_SWAPCHAIN_RESULT_ERROR_INVALID_ARGUMENT;
        logf_("[lock] InitFromSwapChainDesc: skipped (output %ux%u), creating it ourselves\n",
              sc.Width, sc.Height);
    } else {
        r = g_api.D3D12InitFromSwapChainDesc(g_fg, g_bridge_wnd, &sc, &fs,
                                             g_queue.Get(), factory.Get(), &ip);
        logf_("[lock] InitFromSwapChainDesc: %s (%d)\n", xefg_str(r), (int)r);
    }

    if (r != XEFG_SWAPCHAIN_RESULT_SUCCESS) {
        // The description route was rejected, so create the swap chain ourselves
        // and hand it over. Every attempt is logged, so one run shows exactly what
        // this machine accepts. app_swap is the global g_app_swap so the reference
        // survives past this block.
        ComPtr<IDXGISwapChain1>& app_swap = g_app_swap;

        struct Combo { DXGI_FORMAT format; DXGI_SWAP_EFFECT effect; const char* name; };
        const Combo combos[] = {
            { DXGI_FORMAT_R10G10B10A2_UNORM,   DXGI_SWAP_EFFECT_FLIP_DISCARD,    "10bit FLIP_DISCARD" },
            { DXGI_FORMAT_R10G10B10A2_UNORM,   DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL, "10bit FLIP_SEQ" },
            { DXGI_FORMAT_R8G8B8A8_UNORM,      DXGI_SWAP_EFFECT_FLIP_DISCARD,    "8bit FLIP_DISCARD" },
            { DXGI_FORMAT_R16G16B16A16_FLOAT,  DXGI_SWAP_EFFECT_FLIP_DISCARD,    "FP16 FLIP_DISCARD" },
        };

        auto hwnd_attempts = [&](HWND wnd, const char* where) {
            for (const Combo& c : combos) {
                DXGI_SWAP_CHAIN_DESC1 d = sc;
                d.Format = c.format;
                d.SwapEffect = c.effect;
                ComPtr<IDXGISwapChain1> tmp;
                const HRESULT h = factory->CreateSwapChainForHwnd(g_queue.Get(), wnd, &d, &fs,
                                                                 nullptr, &tmp);
                logf_("[lock] hwnd %-8s %-18s hr=0x%08lX\n", where, c.name,
                      static_cast<unsigned long>(h));
                if (SUCCEEDED(h)) { app_swap = tmp; g_sc_wnd = wnd; return true; }
            }
            return false;
        };

        // 1) our own overlay window
        if (hwnd_attempts(g_bridge_wnd, "popup")) {
            logf_("[lock] using hwnd swap chain on the overlay window\n");
        }

        // 2) a plain window in case the popup style is the reason for E_ACCESSDENIED.
        //    It must carry the same click-through / never-activate styles: without them
        //    this fallback swallows the mouse and the keyboard of the game (measured on
        //    a UE5 title where route 1 failed - the overlay is a separate process, so
        //    HTTRANSPARENT alone does not pass input through).
        HWND plain = nullptr;
        if (!app_swap) {
            plain = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE |
                                        WS_EX_TOOLWINDOW,
                                    L"STATIC", L"MGPU Bridge SC", WS_POPUP,
                                    0, 0, static_cast<int>(g_full_w), static_cast<int>(g_full_h),
                                    nullptr, nullptr, nullptr, nullptr);
            logf_("[lock] probe window %p (click-through)\n", reinterpret_cast<void*>(plain));
            if (plain) { hwnd_attempts(plain, "plain"); }
        }

        // 3) composition swap chain + DirectComposition: needs no hwnd ownership
        if (!app_swap) {
            DXGI_SWAP_CHAIN_DESC1 d = sc;
            d.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
            ComPtr<IDXGISwapChain1> tmp;
            const HRESULT h = factory->CreateSwapChainForComposition(g_queue.Get(), &d, nullptr,
                                                                     &tmp);
            logf_("[lock] CreateSwapChainForComposition: hr=0x%08lX\n",
                  static_cast<unsigned long>(h));
            if (SUCCEEDED(h)) {
                ComPtr<IDXGIDevice> d11_dxgi;
                HRESULT hc = g_d3d11.As(&d11_dxgi);
                if (SUCCEEDED(hc)) { hc = DCompositionCreateDevice(d11_dxgi.Get(),
                                                                    IID_PPV_ARGS(&g_dcomp)); }
                if (SUCCEEDED(hc)) { hc = g_dcomp->CreateTargetForHwnd(g_bridge_wnd, TRUE,
                                                                       &g_dcomp_target); }
                if (SUCCEEDED(hc)) { hc = g_dcomp->CreateVisual(&g_dcomp_visual); }
                if (SUCCEEDED(hc)) { hc = g_dcomp_visual->SetContent(tmp.Get()); }
                if (SUCCEEDED(hc)) { hc = g_dcomp_target->SetRoot(g_dcomp_visual.Get()); }
                if (SUCCEEDED(hc)) { hc = g_dcomp->Commit(); }
                logf_("[lock] DirectComposition attach: hr=0x%08lX\n",
                      static_cast<unsigned long>(hc));
                if (SUCCEEDED(hc)) { app_swap = tmp; }
            }
        }

        if (!app_swap) {
            logf_("[lock] no swap chain could be created on this system\n");
            return false;
        }

        xefg_swapchain_d3d12_init_params_t ip2{};
        // Ownership is transferred: the guide says the passed swap chain is
        // released, and any extra outstanding reference makes re-creating the
        // native swap chain fail.
        ip2.pApplicationSwapChain = app_swap.Detach();
        ip2.maxInterpolatedFrames = (g_api.has_mfg() && g_fg_interp_max > 0)
                                        ? g_fg_interp_max : want_interp;
        ip2.initFlags = ip.initFlags;
        ip2.uiMode = ip.uiMode;
        ip2.creationNodeMask = 1;
        ip2.visibleNodeMask  = 1;

        r = g_api.D3D12InitFromSwapChain(g_fg, g_queue.Get(), &ip2);
        logf_("[lock] InitFromSwapChain: %s (%d)\n", xefg_str(r), (int)r);
        if (r != XEFG_SWAPCHAIN_RESULT_SUCCESS) { return false; }
    }

    // What the library really applied (it may clamp the capacity request).
    if (g_api.D3D12GetInitParams) {
        xefg_swapchain_d3d12_init_params_t got{};
        if (g_api.D3D12GetInitParams(g_fg, &got) == XEFG_SWAPCHAIN_RESULT_SUCCESS &&
            got.maxInterpolatedFrames > 0) {
            if (g_api.has_mfg()) {
                g_fg_interp_max = got.maxInterpolatedFrames;
                logf_("[lock] applied maxInterpolatedFrames (capacity) = %u -> up to %ux;"
                      " live count %u (%ux)\n",
                      g_fg_interp_max, g_fg_interp_max + 1,
                      g_fg_interp_actual, g_fg_interp_actual + 1);
            } else {
                g_fg_interp_actual = got.maxInterpolatedFrames;
                logf_("[lock] applied maxInterpolatedFrames = %u -> %ux output"
                      " (no SetNumInterpolatedFrames export)\n",
                      g_fg_interp_actual, g_fg_interp_actual + 1);
            }
        }
    }

    r = g_api.D3D12GetSwapChainPtr(g_fg, IID_PPV_ARGS(&g_swapchain));
    logf_("[lock] GetSwapChainPtr: %s (%d) ptr=%p\n", xefg_str(r), (int)r,
          reinterpret_cast<void*>(g_swapchain.Get()));
    if (r != XEFG_SWAPCHAIN_RESULT_SUCCESS || !g_swapchain) {
        logf_("[lock] GetSwapChainPtr FAILED\n");
        return false;
    }

    {
        DXGI_SWAP_CHAIN_DESC1 real{};
        if (SUCCEEDED(g_swapchain->GetDesc1(&real))) {
            logf_("[lock] FG swap chain: %ux%u format=%u buffers=%u flags=0x%X\n",
                  real.Width, real.Height, static_cast<unsigned>(real.Format),
                  real.BufferCount, real.Flags);
        }
    }

    // Present was blocking 31-47 ms, which capped the loop at ~24 fps (below the
    // game's own rate) and let stale frames pile up: that is where the huge input
    // latency came from. One queued frame instead of three.
    {
        ComPtr<IDXGISwapChain2> sc2;
        if (SUCCEEDED(g_swapchain.As(&sc2))) {
            const HRESULT h = sc2->SetMaximumFrameLatency(g_max_latency);
            logf_("[lock] SetMaximumFrameLatency(%u): hr=0x%08lX\n", g_max_latency,
                  static_cast<unsigned long>(h));
        }
    }

    // which reports HDR10 active. scRGB cannot be used here - XeSS-FG rejects it.
    const DXGI_COLOR_SPACE_TYPE want_cs =
        (g_colour_mode == 2) ? DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709
                             : DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
    const HRESULT cs = g_swapchain->SetColorSpace1(want_cs);
    logf_("[lock] SetColorSpace1(%s): hr=0x%08lX\n",
          (g_colour_mode == 2) ? "SDR" : "HDR10", static_cast<unsigned long>(cs));

    // The swap chain exists now, so the window that owns it becomes the visible
    // overlay. Our own window stays hidden unless it was the one that won, which
    // avoids a blank white window sitting on top of the picture.
    make_borderless(overlay_wnd(), static_cast<int>(ox), static_cast<int>(oy), ow, oh);
    if (g_overlay_layered) {
        const LONG_PTR ex = GetWindowLongPtrW(overlay_wnd(), GWL_EXSTYLE);
        SetWindowLongPtrW(overlay_wnd(), GWL_EXSTYLE, ex | WS_EX_LAYERED);
        const BOOL ok = SetLayeredWindowAttributes(overlay_wnd(), 0, 255, LWA_ALPHA);
        logf_("[lock] --overlay-layered: WS_EX_LAYERED + alpha 255 (ok=%d)\n",
              static_cast<int>(ok));
        // v0.1.82（R80）：分层窗口只能走 DWM 合成 —— 和 VRR/independent flip 互斥。
        logf_("[lock] WARNING: --overlay-layered: a layered window can never be an"
              " independent-flip surface, so the panel follows DWM instead of our presents"
              " (this is the black-flash mechanism). Drop the flag.\n");
    }

    if (g_no_fg) {
        logf_("[lock] --no-fg: proxy swap chain only, frame generation left off\n");
        return true;
    }

    if (g_fg_scene > 0.0f) {
        if (g_api.SetSceneChangeThreshold) {
            const xefg_swapchain_result_t sc = g_api.SetSceneChangeThreshold(g_fg, g_fg_scene);
            logf_("[lock] SetSceneChangeThreshold(%.2f): %s (%d)\n",
                  g_fg_scene, xefg_str(sc), static_cast<int>(sc));
        } else {
            logf_("[lock] --fg-scene ignored: DLL has no SetSceneChangeThreshold\n");
        }
    }

    // Debug views (2026-11-22): --fg-debug-tag-interp marks generated frames,
    // --fg-debug-only-interp shows ONLY generated frames. They are the only way to see
    // whether count=3 really produces three distinct phases (true MFG) or repeats one.
    if (g_api.EnableDebugFeature != nullptr &&
        (g_fg_tag_interp || g_fg_only_interp || g_fg_fail_black)) {
        const auto a = g_api.EnableDebugFeature(g_fg, XEFG_SWAPCHAIN_DEBUG_FEATURE_TAG_INTERPOLATED_FRAMES,
                                                g_fg_tag_interp ? 1u : 0u, nullptr);
        const auto b = g_api.EnableDebugFeature(g_fg, XEFG_SWAPCHAIN_DEBUG_FEATURE_SHOW_ONLY_INTERPOLATION,
                                                g_fg_only_interp ? 1u : 0u, nullptr);
        const auto c = g_api.EnableDebugFeature(g_fg, XEFG_SWAPCHAIN_DEBUG_FEATURE_PRESENT_FAILED_INTERPOLATION,
                                                g_fg_fail_black ? 1u : 0u, nullptr);
        logf_("[lock] debug views: tag-interp=%d (%d) only-interp=%d (%d) fail-black=%d (%d)\n",
              g_fg_tag_interp ? 1 : 0, static_cast<int>(a),
              g_fg_only_interp ? 1 : 0, static_cast<int>(b),
              g_fg_fail_black ? 1 : 0, static_cast<int>(c));
    }

    // v0.1.74（R71）：init 先 SetEnabled(0)，**首次 publication 后再启用**。
    // 之前 init 直接 SetEnabled(1)，加载/启动时 XeFG 会在没有 producer 数据的情况下
    // 先尝试分配 BACKBUFFER/DEPTH，失败后 Present 卡 ~1 s（03:13 日志）。
    r = g_api.SetEnabled(g_fg, 0);
    logf_("[lock] SetEnabled(0) at init (deferred; enabled on first publication): %s (%d)\n",
          xefg_str(r), (int)r);
    if (r == XEFG_SWAPCHAIN_RESULT_SUCCESS) { g_df_fg_enabled = false; }
    else { return false; }

    // UI composition gate: the UI stream existence is the only switch for XeFG composition.
    // unblend success tags HUDless (mode 4); failure tags UI (mode 2). If the producer has
    // no UI stream there is nothing to compose, so keep the library default (DISABLED).
    {
        const bool ui_source_on = g_ctl != nullptr && g_ctl->ui_source != mgpu::kUiSourceOff;
        const bool ui_cli_optin = (g_ui_unblend && g_ui_source_mode != 0) || g_hudless_stream;
        const bool have_ui_stream = g_ctl &&
            ((g_ctl->streams[3].slot_size != 0 && g_ctl->streams[3].width >= 64 &&
              (ui_source_on || ui_cli_optin)) ||
             (g_ctl->streams[4].slot_size != 0 && g_ctl->streams[4].width >= 64));
        if (g_api.has_ui_composition()) {
            const auto st = (have_ui_stream && !g_fg_ui_none)
                                ? XEFG_SWAPCHAIN_UI_COMPOSITION_STATE_ENABLED
                                : XEFG_SWAPCHAIN_UI_COMPOSITION_STATE_DISABLED;
            const xefg_swapchain_result_t ur = g_api.SetUiCompositionState(g_fg, st);
            logf_("[lock] SetUiCompositionState(%s): %s (%d) (ui_stream=%d unblend=%d)\n",
                  st == XEFG_SWAPCHAIN_UI_COMPOSITION_STATE_ENABLED ? "ENABLED" : "DISABLED",
                  xefg_str(ur), (int)ur, have_ui_stream ? 1 : 0, g_ui_unblend ? 1 : 0);
        } else if (have_ui_stream) {
            logf_("[lock] UI stream present but this libxess_fg has no SetUiCompositionState -"
                  " composition stays off\n");
        }
    }

    // If the init parameter could not express the request (older DLL, or a
    // mismatch after the library clamped it) try the runtime call as well.
    // The init value is now the CAPACITY, so always force one SetNumInterpolatedFrames
    // with the live count (otherwise a 6x-capacity context would start at 7x).
    if (g_api.has_mfg()) { g_fg_interp_force = true; }
    fg_apply_interp("after SetEnabled");
    return true;
}

static HANDLE g_map = nullptr;

// Places our views of the producer's MV/depth slots inside the shared heap.
//
// Protocol v9: the slots are placed at their *capacity* (StreamShared.slot_w/h) and never
// move, so this runs exactly once. The pitch comes from the capacity - placing with the
// live content size instead would read a different memory layout. What the producer
// publishes per frame is only the live rectangle (`width x height`), which copy_inputs_local
// copies out of these views.
static bool place_shared_views()
{
    if (!g_ctl || !g_shared_heap) { return false; }
    g_ui_slots = g_ctl->streams[3].slots ? g_ctl->streams[3].slots : mgpu::kMaxSlots;
    g_hudless_slots = g_ctl->streams[4].slots ? g_ctl->streams[4].slots : mgpu::kMaxSlots;
    for (UINT s = 0; s < mgpu::kMaxSlots; ++s) {
        for (int k = 0; k <= 4; ++k) {                 // 0 colour, 1 MV, 2 depth, 3 UI, 4 HUDless
            const mgpu::StreamShared& st = g_ctl->streams[k];
            if (st.slot_size == 0) { continue; }
            const UINT nslots = st.slots ? st.slots : mgpu::kMaxSlots;
            if (s >= nslots) { continue; }
            ComPtr<ID3D12Resource>& dst = (k == 0) ? g_colour[s]
                                          : (k == 1) ? g_mv[s]
                                          : (k == 2) ? g_depth[s]
                                          : (k == 3) ? g_ui[s]
                                                     : g_hudless[s];
            if (dst) { continue; }                     // already placed (v9: never moves)
            const UINT pw = st.slot_w ? st.slot_w : st.width;
            const UINT ph = st.slot_h ? st.slot_h : st.height;
            D3D12_RESOURCE_DESC rd{};
            if (st.codec != 0) {
                // v30: the stream carries fr-codec bytes in a raw buffer. slot_size is the
                // byte size; slot_w/slot_h stay the content capacity, so tile counts and the
                // TileLen[] layout are derivable on both sides.
                rd.Dimension        = D3D12_RESOURCE_DIMENSION_BUFFER;
                rd.Width            = st.slot_size;
                rd.Height           = 1;
                rd.DepthOrArraySize = 1;
                rd.MipLevels        = 1;
                rd.Format           = DXGI_FORMAT_UNKNOWN;
                rd.SampleDesc.Count = 1;
                rd.Layout           = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                // The two adapters place the SAME memory: the resource description (size,
                // format and flags) must be identical on both sides, otherwise the driver
                // treats the view as mismatched and removes the device. The producer needs
                // ALLOW_UNORDERED_ACCESS for the encode pass, so this side carries it too
                // (measured 2026-11-21: producer had it, this side did not).
                rd.Flags            = D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER |
                                      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
                const UINT64 boff = st.offset + st.slot_size * s;
                // A buffer cannot be created in COMMON (E_INVALIDARG, measured in
                // tests/gpu_codec); the decode pass transitions it back afterwards.
                if (FAILED(g_device->CreatePlacedResource(
                        g_shared_heap.Get(), boff, &rd, D3D12_RESOURCE_STATE_COPY_DEST,
                        nullptr, IID_PPV_ARGS(&dst)))) {
                    logf_("[lock] placed BUFFER FAILED (stream %d slot %u, %llu B)\n", k, s,
                          static_cast<unsigned long long>(st.slot_size));
                    return false;
                }
                continue;
            }
            rd.Dimension        = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            rd.Width            = pw;
            rd.Height           = ph;
            rd.DepthOrArraySize = 1;
            rd.MipLevels        = 1;
            rd.Format           = static_cast<DXGI_FORMAT>(st.format);
            rd.SampleDesc.Count = 1;
            rd.Layout           = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            rd.Flags            = D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER;

            const UINT64 off = st.offset + st.slot_size * s;
            if (FAILED(g_device->CreatePlacedResource(g_shared_heap.Get(), off, &rd,
                                                      D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                      IID_PPV_ARGS(&dst)))) {
                logf_("[lock] placed resource FAILED (stream %d slot %u)\n", k, s);
                return false;
            }
        }
    }
    return true;
}

static const char* input_api_name(UINT api)
{
    switch (api) {
        case mgpu::kInputApiNgx:   return "ngx/dlss";
        case mgpu::kInputApiFfx:   return "ffx/fsr";
        case mgpu::kInputApiXess:  return "xess";
        case mgpu::kInputApiSl:    return "sl/streamline";
        case mgpu::kInputApiNvngxFg: return "ngx/dlssg";
        case mgpu::kInputApiXefg:  return "xefg/xess-fg";
        case mgpu::kInputApiFfxFg: return "ffx/fsr-fg";
        case mgpu::kInputApiFaker: return "fakerFG";
        case mgpu::kInputApiDepth: return "reshade-depth";
        default:                   return "none";
    }
}

// Protocol v6 peek: read the producer's identity out of an *existing* mapping
// without waiting for it. The bridge is normally started after the game, so this
// usually answers immediately and the adapter pick can avoid the producer's GPU
// without --producer-luid. When the mapping is not there yet, the pick falls back to
// the monitor rule and open_shared() logs the same information later.
static bool peek_producer()
{
    HANDLE m = OpenFileMappingA(FILE_MAP_READ, FALSE, mgpu::kMappingName);
    if (!m) { return false; }

    bool ok = false;
    auto* c = static_cast<const mgpu::SharedControl*>(
        MapViewOfFile(m, FILE_MAP_READ, 0, 0, sizeof(mgpu::SharedControl)));
    if (c) {
        if (c->magic == mgpu::kSharedMagic && c->version == mgpu::kSharedVersion &&
            c->producer.device_luid != 0) {
            g_producer_luid     = c->producer.device_luid;
            g_producer_api      = c->producer.input_api;
            g_producer_flags    = c->producer.input_flags;
            g_producer_render_w = c->producer.render_w;
            g_producer_render_h = c->producer.render_h;
            g_producer_output_w = c->producer.output_w;
            g_producer_output_h = c->producer.output_h;
            g_have_producer     = true;
            ok = true;
            adopt_producer_hints(g_producer_flags);

            int32_t hi = 0;
            uint32_t lo = 0;
            mgpu::unpack_luid(g_producer_luid, &hi, &lo);
            logf_("[lock] shared block present: producer pid=%u luid=%08lX:%08lX"
                  " api=%s flags=0x%X render=%ux%u output=%ux%u\n",
                  c->producer_pid, static_cast<unsigned long>(static_cast<uint32_t>(hi)),
                  static_cast<unsigned long>(lo), input_api_name(g_producer_api),
                  g_producer_flags, g_producer_render_w, g_producer_render_h,
                  g_producer_output_w, g_producer_output_h);
        }
        UnmapViewOfFile(const_cast<mgpu::SharedControl*>(c));
    }
    CloseHandle(m);
    return ok;
}

// ---------------------------------------------------------------- df knobs / sync page
// df-v2: opt-in GPU-completion wait in the D3D12 copy path. The shipping lane reads the
// shared MV/depth slots WITHOUT waiting for the producer's fence (wait_slot() is only
// called by the WARP path); it works because we run ~1 publication behind, but it is
// best-effort. With this flag the read is correct-by-construction and the `gpu->wait`
// telemetry link becomes meaningful (SetEventOnCompletion + Wait, ~10 us/frame).
static bool   g_df_gpu_wait = false;
// df-v3 knobs (all default-off / default-safe so an A/B stays comparable):
//   --df-vblank        anchor the presenter tick to DWM composition (DwmFlush).
//   --df-probe         periodically release backpressure to measure the game's FREE rate
//                      (C4.1: the credit otherwise pins the input at C/k, which makes a
//                      game that could run faster look identical to one that cannot).
//   --df-queue N       ready-queue depth / df_queue_target (1 = low latency, 2 = default).
//   --df-quality-cap N never use more than N outputs per input (k <= N).
static bool   g_df_vblank = false;
static bool   g_df_probe = false;
// 2026-11-28（清装第 1b 步）：probe 从"每 8 s 无条件"降级为**校准**：
//   - 常规周期默认 30 s（`--df-probe-period-ms N`，2..300 s）
//   - 另外在游戏意图（限帧/VSync）变化时立刻补一次
// 理由：回放显示 f_cpu 不可省（不给它 8/10 组会选错 k），但每 8 s 放开 350 ms 会
// 自己制造 gap（实测 17/1k）。f_cpu 是场景级量，30 s 的采样率足够。
static UINT   g_df_probe_period_ms = 30000;
// 2026-11-28（目标函数讨论）：固定刷新面板上，k 的裁定有两种策略，这是一个显式的取舍：
//   0   = smooth（默认，现行）：k = ceil(R/f)，节流把输入钉到 R/k，每个 vblank 都有新帧
//   N>0 = beat：允许 k = floor(R/f)、不节流，只要"每秒 N 个 vblank 没有新帧"能接受
// 实测 f=50：smooth → k=3（40 fps 内容，hold 3vb 97.9%）；beat → k=2（50 fps 内容，
// hold 2vb 55%/3vb 41%、alt 749/1k）。详见 docs/DESIGN_OBJECTIVE_2026-11-28.md。
// 阶段 A（2026-11-28）：发布侧深度硬边界（0 = 关）。写进共享页的 kernel_depth，
// 生产端用它把"领先量"限制在 N 帧以内（默认关闭，保持旧行为）。
static UINT   g_df_kernel_depth = 0;
// v3（2026-11-28）：延迟预算。>0 时 Q_max 由它反解（缺陷 D3），--df-kernel-depth 退化为手动覆盖。
static UINT   g_df_latency_budget_ms = 0;
// v3：画质下限 f_q（Hz，0=关）。f = R/k 低于它时走降级阶梯 L1/L2（缺陷 D1）。
// v3.8/A11：显示模式变了 -> 旧 probe 是按旧 R 测的，必须作废（控制器每 tick 消费一次）
static bool   g_df_probe_invalidate = false;
// v3.9/A17d/A18：tick 的迟到量（t_present − next_tick，ms）与"消费卡每输出帧的 GPU 时间"
static double g_df_tick_late_ms = 0.0;
// v0.1.42（R40）：**自己的 vblank 契约**。presenter 每拍的目标是 `last_present + k*vblank`，
// 它是我们拥有的节拍（不依赖 XeFG 的内部 pacer）。这里把它的两个违约量显式化：
//   late > 1.5 x vblank  -> 这一拍**漏了一个 vblank**（画面会顿一下）
//   late 的均值/最大值    -> 节拍精度
static uint32_t g_df_vb_miss = 0;        // 本窗口漏 vblank 的拍数
static double   g_df_vb_late_sum = 0.0;  // 本窗口 late 之和（ms）
static uint32_t g_df_vb_ticks = 0;       // 本窗口的拍数
static double   g_df_vb_late_max = 0.0;
// v0.1.17：控制器的**运动能量快照**。`g_dm_mv_hist` 是 012 的指标缓冲，它会在
// dm_emit_derived() 末尾清零（1440 写、012 清），于是画质阶梯 L2 永远读不到运动
// （ROUND10 §3.1：`fast_motion` 恒 false，`--df-quality-min` 等于空操作）。
// 这里另存一份只给控制器用，012 的指标行为不受影响。
static uint32_t g_df_mv_hist[8] = {};
// v0.1.17：**实测**的游戏限帧（Hz）。`I_intent_hz` 是游戏自己声明的 TargetFrameRate，
// 我们所有历史数据里它都是 0（游戏没报）。S3（游戏自己是瓶颈）时观测到的输入速率
// 就等于它的限帧，可以当实测值；S2（我们在限流）时不可测，置 0。
static double g_df_cons_ms_per_out = 0.0;
// 实际发布给生产端的深度（预算算出或手动给的）
static UINT   g_df_kernel_depth_eff = 0;
// v0.1.10：输入速率估计器。true = 时间戳跨度（默认），false = 旧的 16 点中位数（A/B 用）。
// 依据：`frame_qpc_ms` 只有 1 ms 分辨率，55 fps 上中位数在 18/19 ms 之间跳（±2.7%），
// 而 2↔3 的死区只有 1%。跨度估计把量化误差摊到整个窗口（±0.34%），见 140_frame.inc。
static bool   g_df_rate_est_span = true;
// v0.1.11：逐帧自由速率（pframe）—— **v0.1.99 已删除**。
// 它把 `Δt_pub − wait` 当"游戏本来要用的帧时间"，而 wait 与渲染在这条管线里不是可加的
// （R54 实测高估 ~2×）。能力现在由生产端的每帧 GPU 忙时（对 credit 免疫）给出。
// v0.1.14（dev-only）：--df-force-k-cycle a,b,ms —— 按固定周期在 a/b 之间强制切 k。
// 唯一用途是**测切档代价**：正常策略下 k 只在速率变化时动，于是"切档 ±2 s"里永远混着
// 场景变化（见 replay_gate 的 G2a N/A）。这个开关让速率保持不变、k 自己来回切，
// 切档代价（alt/hold 的打散）才能被单独量出来。生产不使用。
// v3 §4：四态（0 无测 / 1 free / 2 capped-us / 3 capped-outside）与 S0 的起始时刻
static ULONGLONG g_df_s0_ms = 0;
// 阶段 B1：允许 k=1（关掉帧生成）。只在 f_cap >= 面板刷新率时有意义。
static bool   g_df_allow_1x = false;
static bool   g_df_force_1x = false;   // 调试：强制走 1x（验证 SetEnabled(0)+tick=1vb 这条路径）
// 当前是否处于 1x（FG 关闭）。由控制器写，presenter 用它把 tick 改成 1 个 vblank。
static bool   g_df_fg_off = false;
// 2026-11-28：控制面镜像给指标（windows.jsonl 的 K_f_cap_hz / K_f_cap_src），
// 这样离线能把"决策"和"实测 hold/延迟"画在同一时间轴上。
// src: 0 none / 1 probe / 2 median / 3 gpu_p95 / 4 pframe / 5 capped（v0.1.19）
// ---------------------------------------------------------------------------
// v0.1.19（R16）：把「能力」改成「可达速率」。四处状态都在这里，因为 epoch 重置
// （producer 重启）要能把它们一起清掉。
// =========================================================================
// v0.1.43（R41）：**自有呈现时钟**。
//
// 目标：把"每拍什么时候 present"从 XeFG 的内部 pacer 手里拿回来，由这里算出
// 一个**周期**（ms），presenter 只做两件事：等到周期到、出一张（没有新帧就 repeat）。
//
// 两种面板：
//   vrr（**0.1.66 起的基线默认**）：周期 = 1000/(k × 输入率)，夹到面板的 VRR 窗口
//                  [vmin, vmax]；面板跟着我们刷新，所以不需要（也不应该）贴着固定网格。
//   fixed         ：周期 = k × vblank —— k 张输出正好铺满 k 个 vblank。
//                  `--df-pace=fixed` 显式退回（同时把 k 交回 AIMD/legacy，见 160）。
// idle（菜单/加载/存档：超过 idle_ms 没有新输入）：周期 ×2 —— 静止画面不需要 120，
// 省 GPU 也让"FG 门控"有确定的节拍，而不是靠 repeat 硬撑。
//
// v0.1.66（R63）：**实测达标的形态必须是默认**。之前默认 fixed 只是历史遗留：
// 真机 88 的 0 重复帧 / 0 冻结 / 117 张不同画面，全部要求 vrr + k-pin + arrival-driven。
// 非 VRR 面板请显式 `--df-pace=fixed`（启动日志会提示硬件前提）。
//
// vmin / vmax 的默认值是**哨兵**：0 = auto。vmin 取当前面板刷新率（120 Hz 屏 -> 120，
// 240 Hz 屏 -> 240），所以不再需要 `--df-vrr-min=120`；vmax 取 48 Hz（面板 VRR 下沿）。
// =========================================================================
static int    g_df_pace_mode    = 1;      // 0 fixed / 1 vrr（v0.1.66：默认 vrr）
static double g_df_vrr_min_ms   = 0.0;              // 0 = auto（= 当前面板刷新率）
static double g_df_vrr_max_ms   = 1000.0 / 48.0;    // 面板 VRR 上限（=48 Hz）
static double g_df_pace_idle_ms = 200.0;            // 多久没新输入算 idle
static double g_df_pace_period_ms = 0.0;            // 本拍实际用的周期（诊断）
// v0.1.164：DWM 报的 vblank（VRR 下 = 当前实际刷新率），只用于诊断与 ±0.5% 门。
static double g_df_dwm_vb_us = 0.0;

// v0.1.62（R59）：VRR 下 Present 必须交给扫描输出（SyncInterval 1），让 FreeSync
// 把刷新率拉长/缩短；非 VRR 保持 0（不阻塞、我们自己定时）。
// 注意 DXGI 规定 ALLOW_TEARING 只能配 SyncInterval 0，所以 tearing 打开时永远是 0。
// v0.1.162：`--df-vrr-arrival` = 旧的 VRR 呈现方式（arrival-driven + SyncInterval 1）。
//
// 默认改为 **与 fixed 相同的网格呈现**（slot = k*vblank，SyncInterval 0）：
// 真机 0.1.160/0.1.161 的掉帧全部来自"到帧晚 1 个 vblank 就被同步 Present 吃掉"，
// 而 `--df-pace=fixed --mode 2x` 在同样的场景里从未掉帧、且画面更顺
// （那个模式就是网格 + SyncInterval 0）。VRR 与 fixed 的差别只剩一件事：
// 没有新输入时 **跳过**（面板保持上一帧），而不是补一张重复帧。
static bool      g_df_vrr_arrival = false;
// v0.1.166：空拍是否用"上一批"补齐（默认不补：欠供交给 VRR）。
static bool      g_df_reuse_fill = false;
// v0.1.169：面板的**最大**刷新率（枚举所有模式取最大值）。
//
// 为什么不能用 dmDisplayFrequency：它是"当前模式"。VRR 面板上它可能是 117 或 60
// （真机 02:07 拿到 117、02:37 拿到 60），而我们要的是面板的能力上限（120）——
// 网格必须钉在能力上，不是"此刻是什么"。
static inline UINT df_panel_max_refresh()
{
    UINT best = 0;
    for (DWORD i = 0; ; ++i) {
        DEVMODEW m{};
        m.dmSize = sizeof(m);
        if (!EnumDisplaySettingsW(nullptr, i, &m)) { break; }
        if (m.dmPelsWidth < 640u || m.dmPelsHeight < 480u) { continue; }
        if (m.dmBitsPerPel != 0u && m.dmBitsPerPel < 24u) { continue; }
        if (m.dmDisplayFrequency > best && m.dmDisplayFrequency < 500u) {
            best = m.dmDisplayFrequency;
        }
    }
    return best;
}
// v0.1.172：**唯一的 C**。消费者每 500 ms 把吸附后的标称刷新率写进来，
// 决策(c_hz/vb_ms)与生产者(pace.refresh_hz)都必须读它 —— 之前决策读的是
// g_refresh_hz（VRR 面板上可能是 117 或 60），而生产者读吸附后的值，两者会不一致。
static double    g_df_c_nominal = 0.0;
// v0.1.168：显式标称刷新率（0 = 自动吸附到标准档位）。
static UINT      g_df_refresh_hz = 0;
// v0.1.182：--df-no-bp：整体关闭反压（A/B 用）。
static bool      g_df_no_bp = false;

static UINT g_df_present_sync()
{
    // v0.1.176：**VRR 下回到 SyncInterval=1**。
    //
    // 真机（04:30 那轮，k=2、grid 16.67、sync=0）逐帧 sync_qpc 差的中位数是 **16.5 ms**
    // —— 也就是说一批的 2 帧里只有 1 帧真的上了屏（另一帧被合成器合并掉了），
    // 而 M1_mean_vb 从 sync=1 时的 2.00 变成 2.22~2.37。
    // 这就是"持续性卡顿"的直接来源：sync=0 允许同一 vblank 内连提两帧，
    // 合成器只显示一帧；sync=1 让每个 Present 等自己的 vblank，正好每帧 1 vb。
    // 节奏仍然由我们的标称网格给（slot = k·vblank），不是 arrival-driven。
    if (g_df_pace_mode == 1) { return g_tearing ? 0u : 1u; }
    return 0u;
}
// =========================================================================
// v0.1.58（R55）：**--df-beat** —— 非 VRR（固定刷新）面板的分数平均。
//
// 问题（真机 81 @0.1.57 实测）：k=3、面板 120 Hz、输入 39.2 fps（25.5 ms）。
// 一次 Present 出 k 张，所以每批必须占**整数**个 vblank：3 个 = 25.0 ms < 25.5 ms
// -> 每约 50 批就有一次找不到新输入，而那次要整批静止 25 ms（run_frame(nullptr)
// 用同一输入重跑插值 = k 张完全相同的帧）。账面 119/122，但每秒 1 次 25 ms 冻结。
//
// 做法：让**每批的张数**跟着输入的 vblank 数走（Bresenham）：
//     平均张数 = T_in / vblank = 3.06  ->  3,3,3,3,4,3,3,3,3,4,...
//     Σ张数 = Σ输入间隔，平均输出 = 面板刷新率，且**零重复帧**。
// 代价：4 张的批相位是 1/4 间距（其余 1/3）—— 1/12 的速度抖动，
// 而不是"整批冻结 k 个 vblank"（k=3 是 25 ms、k=4 是 33 ms）。
//
// 上限：XeFG 的 MFG 最多 4x（3 个插值帧）-> n ≤ 4。所以
//     x3 @ 35-40 可行（n∈{3,4}）；x2 @ 50-60 可行（n∈{2,3}）；
//     x4 @ 25-30 **不行**（25 fps 需要 n=4.8 -> 5x，库不支持）：
//     那一档的物理天花板是 4x -> 100 fps，想要 120 只能重复帧（VRR 才能解）。
// =========================================================================
static bool      g_df_beat = false;            // --df-beat
// v0.1.59（R56）：**--df-k-pin** —— "输入优先"的 k 策略。
// k = round(C/f_cap)：让 credit 目标贴着游戏的自然速率，既不掐它（渲染卡跑满）
// 也不逼它。与 --df-beat 共用这段逻辑，但不需要逐批改张数（不会踩 17.7 ms 的切换代价）。
//
// v0.1.66（R63）：**默认 ON**（基线 = VRR + k-pin）。它关掉的是 AIMD/legacy 两个 k
// 控制器，所以任何想研究控制器的实验必须显式 `--df-k-pin=0`（或 `--df-pace=fixed`，
// 后者会自动回到控制器）。
// v0.1.101：**控制器想要的档位**（与 actuator 解耦）。
//   · 1X / OFF 期间 `df_k` 必须是 1（让 producer 走深度模式，游戏自由跑 —— 否则菜单/
//     加载被 credit 压到 C/k，我们拿不到"自由速率"样本）；
//   · 但"恢复 FG 时该用哪一档"必须记着 —— FSM 以前用 `interp_actual+1` 恢复，
//     而 1X 期间 fg_set_interp 是 early-return，于是 96_cap 里 k=2 的决策被丢掉，
//     恢复后永远回 x4。
static UINT      g_df_k_want = 0;              // 0 = 还没有决策
// v0.1.134：`g_df_k_pin` / `g_df_k_pin_holds` / `g_df_k_pin_band` 已删除。
// k-pin 是 0.1.59–0.1.113 的"输入优先"策略（round(C/f_cap) + 可选迟滞带），
// 0.1.114 之后没有任何决策读它，只剩 `--df-k-pin` 解析与三个指标字段 ——
// 但真机脚本仍带着 `--df-k-pin`，现场看起来"这个开关在起作用"。现在它只是
// 一个被识别并提示已退役的参数（见 160 的参数解析）。
// v0.1.66（R63）：**k 的硬上限**（0 = 提供方上限，通常是 4）。
// 用途：低输入（<30 fps）时 round(C/f_cap) 会把 k 推回 4（= 30x4 塌陷）。
// `--df-k-max=3` 就是"任何情况下都保 x3、把渲染卡留给游戏"的开关。
static UINT      g_df_k_max = 0;               // --df-k-max=N（2..8）
static UINT      g_df_beat_n = 0;              // 本批张数（诊断）
static UINT      g_df_beat_kmin = 0;           // 基准档（控制器给的是"最少张数"）
static uint32_t  g_df_beat_switches = 0;       // 累计切换次数
// v0.1.190：presenter 每条"丢弃/跳过"路径都要有独立计数器（少跑几次真机也能定位）。
//   g_df_drop_oldest : 队列满时丢最旧的（0.188 起的新路径）
//   g_df_skip_empty  : 该拍没有新帧 -> 不提交（= 欠供，交给 VRR）
//   g_df_reuse_hold  : 用上一批补齐（--df-reuse-fill / floor）
static uint32_t  g_df_drop_oldest = 0;
static uint32_t  g_df_skip_empty  = 0;
static uint32_t  g_df_reuse_hold  = 0;
static uint32_t  g_df_vrr_skips = 0;           // v0.1.63：VRR 下"没有新批次就不 Present"的次数
static double    g_df_beat_acc = 0.0;          // Bresenham 累加器
static double    g_df_interp_switch_us_max = 0.0;   // SetNumInterpolatedFrames 最坏耗时
static bool      g_df_beat_warmed = false;     // 预热（把每个档都切一遍，暴露一次性编译代价）
// v0.1.59（R56）：**实测每批张数**。--df-beat 下 n 是 3/4 交替，所以"交付了多少帧"
// 必须用 Σn/批数，不能用 k —— 真机 86 的 content 就是拿错了基准。
static uint64_t  g_df_beat_frames = 0;   // Σ n（每批张数）
static uint64_t  g_df_beat_batches = 0;  // 批数
static double    g_df_beat_n_avg = 0.0;  // 上一拍的平均张数

// 纯函数（离线可验）：返回本批应该出几张。
//   acc       : 跨批保留的小数余额（调用方持有）
//   t_in_ms   : 当前输入间隔的估计（ms）
//   vblank_ms : 一个 vblank（ms）
//   kmin/kmax : 张数上下限（kmin = 控制器选的档，kmax = 提供方上限）
static inline UINT df_beat_pick(double* acc, double t_in_ms, double vblank_ms,
                                UINT kmin, UINT kmax)
{
    if (acc == nullptr) { return kmin; }
    if (!(vblank_ms > 0.1) || !(t_in_ms > 0.1) || t_in_ms > 1000.0) {
        *acc = 0.0;
        return kmin;
    }
    if (kmax < kmin) { kmax = kmin; }
    const double v = (t_in_ms / vblank_ms) + *acc;    // 本批"应付"的 vblank 数
    UINT n = static_cast<UINT>(v);                    // floor
    if (n < kmin) { n = kmin; *acc = 0.0; }           // 输入比 kmin 还快：不欠账
    else if (n > kmax) { n = kmax; *acc = 0.0; }      // 触到提供方上限：欠账不累积
    else { *acc = v - static_cast<double>(n); }       // 余额留给后面的批
    if (*acc < 0.0) { *acc = 0.0; }
    if (*acc >= 1.0) { *acc = 0.999; }
    return n;
}

// =========================================================================
// v0.1.76（R73）：**双卡 FG 链路的显式状态机**（OFF / ARMED / RUN / FAULT）。
//
// 设计目标只有一条：**producer 侧受 fakerFG 门控中止 FG 时，后续链路整体切到 1X 通道** ——
// 必要的环节（WGC 捕获、真实颜色上屏、Present、credit/ACK、地板节拍）继续；
// 不必要的环节（XeFG SetEnabled、tag/present id、interp 变更、跨卡预取/拷贝、
// upsample/UI unblend、XeLL、marker 配对）关闭。
//
// 为什么必须是状态机而不是几个 bool：
//   · 0.1.75 的 `1x = gate_off || !pair_ready` 是**每拍重算的表达式**，没有
//     “进入/退出”这个边沿，于是 flush / 重置 / SetEnabled / 恢复 interp 只能散落在调用点，
//     漏一处就出现“先启用再发现没有输入”的窗口（03:19 的 8 条分配失败正是这个窗口）。
//   · 每个下游环节都必须知道“现在处于哪个通道”，而不是各自拼 1x/gate。
//
// 状态与真源：
//   OFF      producer 没有 publication（游戏 DLSS-G off / 菜单 / 启动），或强制 1X。
//   ARMED    有新 publication，但还没有 N 个连续 verified pair；保持 1X，只做配对检测。
//   RUN      verified pair 达成，XeFG enabled，正常 FG。
//   FAULT    XeFG 启用/Present 失败：强制 1X，默认不再重试（重启或 --df-fault-retry）。
//
// 转移优先级：FAULT > force_off > 门控 off(OFF) > pair(RUN/ARMED)。
//
// v0.1.78（R75）：**没有 SUSPEND（CPU 高压）这个状态了**。判定“渲染卡还能不能生成”
// 的地方只有渲染卡的 FG 门控一处；加载/菜单由 fakerFG 自己反应（DLSS-G off -> producer
// 停发 -> 显式 fg_enabled -> OFF）。消费卡用系统 CPU 去“反控”渲染卡的 FG 门控，
// 本质上是用一个不相关的信号去猜另一个进程的状态 —— 之前需要它，是因为 1X 链路还不完整。
//
// 纯函数（离线可验）：tests/df_beat 把这段原文抽出来编译，与 Python 复述逐例对照。
// =========================================================================
enum DfFgState {
    kDfFgOff = 0,
    kDfFgArmed = 1,
    kDfFgRun = 2,
    kDfFgFault = 3,
};

struct DfFgIn {
    bool pub_alive;        // 本会话收到过 publication
    bool pub_fresh;        // 门控认为 FG 正在跑（显式 fg_enabled 或老 producer 的停发推断）
    bool fault;            // XeFG 启用/Present 失败（粘性）
    bool force_off;        // --df-force-1x / 控制器 k=1
    bool retry;            // FAULT 允许重试（--df-fault-retry=ms）
    bool rearm_ok;         // 重试冷却已过（调用方负责清 fault）
    int  pair_run;         // 连续 verified pair 数
    int  miss_run;         // 连续 miss 数
    int  pair_run_need;    // 进入 RUN 所需连续 verified pair
    int  miss_drop;        // RUN -> ARMED 的连续 miss 阈值
};

struct DfFgOut {
    int  state;            // 下一状态
    bool onex;             // 下游是否走 1X 通道
    bool pair_work;        // 是否做 marker 配对检测
    bool xefg_on;          // 期望的 XeFG SetEnabled 状态
    bool tag;              // 是否打 tag / present id
    bool prefetch;         // 是否允许跨卡预取/拷贝
    bool changed;          // 状态发生了变化（调用方做一次性 flush/log/SetEnabled）
};

static inline DfFgOut df_fg_fsm(int state, const DfFgIn& in)
{
    const int need = (in.pair_run_need >= 1) ? in.pair_run_need : 1;
    const int drop = (in.miss_drop >= 1) ? in.miss_drop : 1;
    const bool pub_ok = in.pub_alive && in.pub_fresh;

    int next = state;
    if (state == kDfFgFault) {
        // 默认 sticky：只有显式开重试、冷却结束、且又拿到 verified pair 才回 ARMED。
        next = (in.retry && in.rearm_ok && pub_ok && in.pair_run >= need)
                   ? kDfFgArmed : kDfFgFault;
    } else if (in.fault) {
        next = kDfFgFault;
    } else if (in.force_off) {
        next = kDfFgOff;
    } else if (!pub_ok) {
        next = kDfFgOff;
    } else if (state == kDfFgRun) {
        next = (in.miss_run >= drop) ? kDfFgArmed : kDfFgRun;
    } else {
        next = (in.pair_run >= need) ? kDfFgRun : kDfFgArmed;
    }

    DfFgOut o{};
    o.state = next;
    o.changed = (next != state);
    o.onex = (next != kDfFgRun);
    o.xefg_on = (next == kDfFgRun);
    o.pair_work = (next == kDfFgRun) || (next == kDfFgArmed) ||
                  (next == kDfFgFault && in.retry);
    o.tag = (next == kDfFgRun);
    o.prefetch = (next == kDfFgRun);
    return o;
}

static const char* df_fg_state_name(int st)
{
    switch (st) {
        case kDfFgOff:     return "OFF";
        case kDfFgArmed:   return "ARMED";
        case kDfFgRun:     return "RUN";
        case kDfFgFault:   return "FAULT";
        default:           return "?";
    }
}

static int       g_df_fg_state = kDfFgOff;     // 当前状态（初始 OFF = 启动即 1X）
static bool      g_df_pair_work = false;       // 本拍是否做 marker 配对（OFF/FAULT 关掉）
// v0.1.77：游戏侧 FG 门控的显式真源（producer 转发 fakerFG 的 DLSS-G 开关）。
// fg_flag_valid=0 表示对端是老 producer -> 退回“停发 > gate_ms”的推断。
static bool      g_df_fg_flag_valid = false;
static bool      g_df_fg_flag_on = false;
static uint32_t  g_df_fg_flag_epoch = 0;
static bool      g_df_fault = false;           // 粘性故障：XeFG 启用/Present 失败
static ULONGLONG g_df_fault_ms = 0;            // 进入 FAULT 的时刻（重试冷却用）
static uint32_t  g_df_fault_enters = 0;        // 累计进入 FAULT 次数
static uint32_t  g_df_fault_retry_ms = 0;      // --df-fault-retry=ms（0 = 不重试，sticky）
static double    g_df_fault_present_ms = 250.0;// --df-fault-present-ms=：Present 超时即故障
static uint32_t  g_df_pair_verified_run = 0;   // 连续 verified pair 数
static uint32_t  g_df_pair_miss_run = 0;       // 连续 miss 数
static uint32_t  g_df_pair_run_need = 2;       // --df-pair-run=N：进入 RUN 的连续 pair 数
static uint32_t  g_df_pair_drop = 30;          // --df-pair-drop=N：RUN -> ARMED 的 miss 阈值
// v0.1.81（R79）：**消费卡设备被移除**（DXGI_ERROR_DEVICE_REMOVED/RESET/DRIVER_INTERNAL）。
// 0.1.80 的 120 s 实测：4K upsample + 4x 的第一帧就把 AMD 卡打进移除状态，随后每次
// Present 卡 ~1 s、却仍然跑满 --run-sec —— 那 2 分钟的数据全是垃圾，而且看起来像
// “黑屏闪烁”。这里把它变成一个**立刻终止**的失败态（配合 140 的 hard_exit）。
static bool      g_df_device_lost = false;
static uint32_t  g_df_device_lost_hr = 0;
static bool df_note_device_lost(HRESULT hr, const char* where)
{
    if (hr != static_cast<HRESULT>(DXGI_ERROR_DEVICE_REMOVED) &&
        hr != static_cast<HRESULT>(DXGI_ERROR_DEVICE_RESET) &&
        hr != static_cast<HRESULT>(DXGI_ERROR_DRIVER_INTERNAL_ERROR)) {
        return false;
    }
    if (g_df_device_lost) { return true; }
    g_df_device_lost = true;
    g_df_device_lost_hr = static_cast<uint32_t>(hr);
    const HRESULT rr = (g_device != nullptr) ? g_device->GetDeviceRemovedReason() : E_FAIL;
    logf_("[lock] consumer DEVICE LOST at %s: hr=0x%08lX reason=0x%08lX - stopping this run\n",
          where, static_cast<unsigned long>(hr), static_cast<unsigned long>(rr));
    logf_("[lock]   the AMD render target is gone; restart game+consumer. If it repeats on the\n"
          "[lock]   first tagged frame, rerun with --no-upsample (and/or --df-k-max=3): the\n"
          "[lock]   4K MV/depth rebuild is what pushes this 12 GB card over.\n");
    return true;
}

static uint32_t g_df_pace_idle = 0;                 // 本拍是否 idle（诊断）
// v0.1.68（R65）：**consumer 侧 FG 门控**。
// fakerFG 的语义：游戏把 DLSS-G 关掉（菜单/设置/加载）时，`slDLSSGSetOptions(mode=eOff)`
// -> `xefg_capture_disable()` -> producer **停止发布**。consumer 不需要知道“菜单”这个
// 场景，只需要知道“没有新发布”：这时必须走已有的一帧 1X 路径（未配对，但真实颜色照常
// 上屏），而不是把重复帧全部丢掉、让 overlay 冻在上一帧。
//   g_df_gate_off     : 当前是否处于 FG gate off（无新发布 > idle_ms）
//   g_df_gate_enters  : 进入 gate off 的次数（每窗增量上报）
//   g_df_gate_frames  : gate off 期间实际上屏的 1X 帧数
static bool      g_df_gate_off = false;
static uint32_t  g_df_gate_enters = 0;
static uint32_t  g_df_gate_frames = 0;
// v0.1.68：producer 的 generation 变化次数（render/MV/depth 尺寸变化，黑闪排查用）
static uint32_t  g_df_layout_changes = 0;
// v0.1.69（R66）：gate off 时的 VRR 刷新率地板（LFC 风格）。
// 1X 透传的真实帧率会低于面板 VRR 下限（48 Hz）并波动，OLED 会出现明显的亮度闪烁。
// 没有新帧时按 >=60 Hz 重复上一帧，让面板稳定在 60 Hz。
static double    g_df_vrr_floor_hz = 60.0;   // --df-vrr-floor=（0 = 关）
static double    g_df_vrr_floor_ms = 1000.0 / 60.0;
static uint32_t  g_df_floor_frames = 0;     // gate off 期间的地板上屏次数
// v0.1.78（R75）：**v0.1.70 的“加载安全模式（CPU>90% -> 1X + 60 Hz）”已删除**。
// 它在 1X 链路还不完整时是兜底；现在加载/菜单由渲染卡的 FG 门控自己反应
// （DLSS-G off -> producer 停发 -> fg_enabled=0 -> OFF），不需要消费卡用系统 CPU
// 去猜、更不应该从消费卡反控渲染卡的 FG 门控。--df-loading-60 / --df-loading-cpu
// 仍被识别（只打一行“已停用”），历史脚本不需要改。
// g_df_1x_mode 在 020 声明（030 的 fg_set_interp 需要它）

// v0.1.134：k-pin 的可选迟滞带（--df-k-pin-band）已随 k-pin 一起删除；
// 边界滞回已全部删除（0.1.160）：决策只在事件发生，事件之间不换档。
static uint32_t  g_df_probe_starts = 0;       // 累计探针窗口数（140 报本窗增量）
static uint32_t  g_df_probe_interval_ms = 0;  // 当前自适应探针间隔（诊断）
// v0.1.134：presenter 观察到"多久没有新发布"（ms）。决策用它区分
// "菜单/加载（真的没有数据）" 与 "一次 200 ms 的卡顿"—— 后者不该取消 SHIFT。
static double    g_df_silent_ms = 0.0;

// v0.1.160：**周期只由面板决定**（VRR / fixed 不再分支）。
//
// VRR 下 `slot = 0`（呈现是到达驱动），这个函数**不参与循环**；它只在
// `--df-pace=fixed` 时给出网格周期，并在两种模式下提供同一个上报值。
// 历史上这里的 VRR 分支写过 `p = 1/f_in`（跟实测输入间隔走），与 credit 的 C/k
// 形成自引用，真机把输出锁到 71 fps；0.149 起改成 k·vblank，0.160 直接合并分支，
// 取消"VRR 有一套自己的周期公式"这个灰区。
static inline double df_pace_period(int mode, double k, double f_in_hz,
                                    double refresh_ms_, double vmin, double vmax,
                                    bool idle)
{
    (void)mode;
    (void)f_in_hz;
    if (vmin <= 0.0) { vmin = refresh_ms_; }
    if (vmax <= 0.0) { vmax = 1000.0 / 48.0; }
    double p = (k >= 2.0) ? (k * refresh_ms_) : refresh_ms_;
    if (idle) { p *= 2.0; }
    if (k >= 2.0) {
        if (p < k * vmin) { p = k * vmin; }
        if (p > k * vmax) { p = k * vmax; }
    } else {
        if (p < vmin) { p = vmin; }
        if (p > vmax) { p = vmax; }
    }
    return p;
}

// v0.1.38（R36）：游戏**自己**的上限（限帧器/vsync 能给出的最高输入率）。
// 这是唯一一个"卡之外"的约束：真机 df_36 里 GPU 只忙 28-42%（gpu_cap 130-155），
// 但游戏在 60 上抖（偶尔 3 vblank），k=2 时 content 只有 105-119 且 AIMD 会误判
// 成锁。规则：**不要贴着游戏自己的上限**——目标输入 ≤ 0.90 × ceiling。
// 学习方式：取观测到的最高输入率（探针的自由速率也算）；锁逃逸时用当拍实测覆盖。
static ULONGLONG g_df_in_ceil_ms = 0;  // v0.1.37：credit **高于**目标 2%（不是低于！）
static ULONGLONG g_df_aimd_dwell_until = 0;
static ULONGLONG g_df_aimd_seal[8] = {0};
static uint32_t  g_df_aimd_lock_ticks = 0;
static uint32_t  g_df_aimd_short_ticks = 0;   // v0.1.41：连续深缺口（<0.90 C_eff）拍数
static uint32_t  g_df_aimd_full_ticks = 0;    // v0.1.49：连续"喂饱"（>=0.97 面板）拍数
static UINT      g_df_aimd_revert_k = 0;      // v0.1.54：升档试错失败要回退到的档（0 = 无）
static int       g_df_aimd_pending_dir = 0;    // 0 / 1 up / 2 down
static UINT      g_df_aimd_pending_k = 0;
static ULONGLONG g_df_aimd_pending_ms = 0;

// v0.1.30（R28）：生产者"被我们扣住"的比例（bp_wait / 发布间隔），每拍更新。
// frameRenderTime 与"欠供归因"都靠它区分"游戏慢"和"我们在扣着它"。
static double    g_df_wait_share = -1.0;
// v0.1.53（R50）：**实际交付**的比例。`content = k x 发布帧数` 假设每帧都被消费；
// 真机 81 里 presenter 每窗重复 17/40 批（42%）-> 声称 120、实际只有 ~69。
// AIMD 用 content_eff = content x (1 - rep_frac) 才不会"看不见欠供"。
static double    g_df_rep_frac = 0.0;

// ============================================================================
// v0.1.56（R53）：**整数计数**取代 EMA 估计。
//
// `g_df_rep_frac` 是 0.98 衰减的 EMA，且"一拍"在 paced / beat / 1x 三种模式下
// 时长不同 —— 它的时间常数不是秒，而是拍数。在 p≈0.42 时 1σ ≈ ±7%，而 AIMD 的
// 判据门槛是 3%（0.97）和 10%（0.90）：**判据比测量噪声还细**。
//
// 这里改成两个单调计数器，在 presenter 的每条出帧分支里各 +1（只在真的
// Present 成功时），决策拍取差：
//     rep_frac   = dr / (dn + dr)          <- 精确比例
//     distinct_hz = dn × k_meas / dt       <- 实测的"每秒多少张**不同**画面"
// 其中 k_meas = Δpresents / (dn+dr) 是**实测**的每批张数（不用 `cur` 推导），
// 所以 XeFG 自降级时也不会算错。
// ============================================================================
static uint64_t  g_df_pres_new = 0;      // 本拍内"消费了新批次"的 Present 次数
static uint64_t  g_df_pres_rep = 0;      // 本拍内"复用上一批"的 Present 次数
static double    g_df_rep_exact = -1.0;  // <0 = 样本不足（调用方回退 EMA）
static double    g_df_distinct_hz = 0.0; // 实测 distinct 输出速率（0 = 未知）
static double    g_df_k_meas = 0.0;      // 实测的每批张数 Δpresents/(dn+dr)

// v0.1.56（R53）：探针窗口的 GPU/CPU 绑定判定 —— **v0.1.99 已删除**。
// 它是假信号（0.1.56 实测比值恒 ≈1 -> bind 恒为 1）；绑定关系现在由生产端的
// `DfSync::cap.bind`（每帧 GPU 忙时 / 交付间隔）直接给出。
static double    g_df_tick_gap_ms  = 0.0;  // 相邻两次控制拍的实际间隔（假定 1 s）

// =========================================================================
// v0.1.99（**已被 v0.1.134 取代，仅作历史记录**）：能力区间 -> 档位区间。
//
// 生产者每秒发布一次"渲染卡能力区间"（DfSync::cap）：
//   lo = 1e6 / period_p50   <- 交付率。未节流时它就是能力本身（限帧/CPU 受限，
//                              credit 不等待 -> 交付率 == 能力）；
//   hi = 1e6 / busy_p50     <- GPU 忙时反推的上界。GPU 满载（含我们节流造成的空闲
//                              之外的忙时）时 hi == lo；CPU 受限时 hi > cap。
// I2 保证 hi >= lo（忙时永远 <= 周期），所以区间不会倒挂。
//
// 这里把它翻译成**档位区间**。k 是整数，`cap ∈ [lo, hi]` 等价于
//   want = C / cap ∈ [C/hi, C/lo]   ->   k ∈ [round(C/hi), round(C/lo)]
// 两个端点各有物理含义：
//   k_lo = round(C/hi)：连**乐观**能力都只够这一档 -> 更大的档必然欠供
//   k_hi = round(C/lo)：**悲观**能力也能喂满这一档 -> 更大的档就是纯过度节流
// 区间内**保持不动**（迟滞就在这里，不需要 band 参数）；塌缩成单点时精确跟随。
// 关键性质：只有"未节流"时 lo 才等于能力，此时区间是单点、决策精确；
// 一旦我们正在节流（lo 是被我们塑形的交付率），区间只会**允许降档**、
// 不会允许升档 —— 升档永远需要一个新的、未被塑形的样本。
// =========================================================================
// =========================================================================
// v0.1.134：**档位规则**（纯函数、唯一实现；离线可验：tests/df_cap/check_gear.py）
//
// 0.1.99–0.1.133 的演进：能力从"探针测"→"cap 区间"→"自由样本"→"每帧 GPU 工作"，
// 规则也简化成一句话，但**实现留在了 160 的决策块里**，而 040 这一节还留着旧核
// （df_exact_pick / df_cap_gear_pick / df_gear_round，零调用点），测试又只校验旧核 ——
// 于是"离线 75 项全绿"校验的是一个没人调用的函数。这一版把规则本身放回这里，
// 让它成为唯一实现；160 只负责采样、状态机与执行。
//
//   c     每帧的 **GPU 工作量**（ms）= endw − begin，**不是**输入间隔。
//         见 DECISION_CORE_AUDIT §7.3 / CAPABILITY_INTERVAL §2 的不变量 I1：
//         节流只让 GPU 在帧间空转，帧内工作量不变 ⇒ w 在节流中仍测同一个物理量。
//   可行   w <= k' · vblank / out_min      ⇔  1/w >= out_min·C/k'
//   k_opt  min{ k' ∈ [kmin,kmax] : 可行 }
//
// ⚠ 这一节曾经写成 `c = max(work_p50, free_period)`（0.1.134 的第一版），那是**错的**，
//   已经回退（0.1.135）。留个墓碑，防止第三次走这条错路：
//     · free_period 是"wait≈0 的实测间隔"，只在**没在节流**时存在；一旦我们节流，
//       它要么消失、要么变成我们自己的目标（自证）。真机上它冻结在旧值
//       （free_age 涨到 219 s），取 max 等于把"陈本"当上界。
//     · 它还把 1 个凭据变成 2 个，而第二个的实际效果是**放大**偏差：
//       DLAA Quality 的每帧成本因此被高估 ~25%，Quality 永远判成 x2 不可行。
//     · "CPU/限帧绑定 ⇒ w 小 ⇒ 选小 k ⇒ 欠供"这个担心是真的，但解法不是第二个
//       量：涨的是**输入间隔**，而 k_opt 用的是"每输出帧成本 w/k"。限帧绑定下
//       输出 = k·f_in，只要 f_in 由限帧器决定，w 不参与也不需要参与。
//   结论：决策核只有 w 一个输入；1X 不采集、SHIFT 不记录、菜单帧不可信，
//   这三条**输入有效性**规则在 160 与 producer 里，不在这个纯函数里。
//
// out_min 是输出目标：0.85 = VRR 吸收欠供与抖动；1.00 = 贴满（--df-fill-panel）。
// 只有一个边界：k = ceil(out_min·C·w/1000)。
// =========================================================================

// 一档能容纳的输入间隔（ms）：k · vblank / out_min。
static inline double df_k_budget_ms(UINT k_cand, double vb_ms, double out_min)
{
    if (k_cand < 1u || !(vb_ms > 0.0)) { return 0.0; }
    double budget = static_cast<double>(k_cand) * vb_ms;
    if (out_min > 0.01) { budget /= out_min; }
    return budget;
}

// v0.1.160：**唯一的决策式**（k 只依赖 w）。
//
//   k = clamp( ceil(out_min · C · w / 1000), kmin, kmax )
//
// w = 渲染卡每输入帧占用 GPU 的时长（ms，MEASURE 态无节流下实测）。
// 1/w 就是这一档每输入帧的可持续速率，k/w 就是输出率；要求 ≥ out_min·C。
// C、vblank 是面板常数，不参与"另一个凭据"。
static inline UINT df_k_from_w(double w_ms, double c_hz, double out_min,
                               UINT kmin, UINT kmax)
{
    if (kmin < 2u) { kmin = 2u; }
    if (kmax < kmin) { kmax = kmin; }
    if (!(w_ms > 0.0) || !(c_hz > 1.0) || !(out_min > 0.01)) { return kmin; }
    const double k = std::ceil(out_min * c_hz * w_ms / 1000.0);
    if (!(k > 0.0)) { return kmin; }
    UINT kk = static_cast<UINT>(k);
    if (kk < kmin) { kk = kmin; }
    if (kk > kmax) { kk = kmax; }
    return kk;
}

// ---------------------------------------------------------------------------
// v0.1.134：**批间距**（我们自己的 Present 之间）的 16 点中位。
//
// 这是唯一"面板侧"的速率证据：一次 Present 出 k 张，XeFG 的内部 pacer 在进程内
// 不可见，所以能测的是"批与批之间隔了多久"。验收用它 —— 而不是输入率：
// 输入率已经被我们自己的网格钉死在 C/k，拿它验收等于自证（0.1.126 的教训）。
// ---------------------------------------------------------------------------
static uint64_t g_df_batch_qpc[16] = {};   // 相邻两次"新批次上屏"的 QPC 差
static uint32_t g_df_batch_n = 0;          // 有效样本数（<8 = 不可用）
static uint32_t g_df_batch_i = 0;          // 环形下标
static uint64_t g_df_batch_last = 0;       // 上一次新批次的 QPC
static uint32_t g_df_batch_skips = 0;      // 被丢弃的异常样本（>4 拍，hitch/加载）

static void df_batch_reset()
{
    g_df_batch_n = 0;
    g_df_batch_i = 0;
    g_df_batch_last = 0;
    g_df_batch_skips = 0;
}

// 由 presenter 在"新批次真的上屏"时调用（1X 的 ACK 排空不算）。
static void df_note_batch_qpc(uint64_t qpc, uint64_t max_span_qpc)
{
    if (qpc == 0ull) { return; }
    if (g_df_batch_last != 0ull && qpc > g_df_batch_last) {
        const uint64_t d = qpc - g_df_batch_last;
        if (max_span_qpc != 0ull && d > max_span_qpc) {
            // 一次卡顿/加载不该把整档判成不可行：丢掉样本，并重新起算。
            g_df_batch_n = 0;
            g_df_batch_i = 0;
            ++g_df_batch_skips;
        } else {
            g_df_batch_qpc[g_df_batch_i] = d;
            g_df_batch_i = (g_df_batch_i + 1u) & 15u;
            if (g_df_batch_n < 16u) { ++g_df_batch_n; }
        }
    }
    g_df_batch_last = qpc;
}

// 批间距中位（µs；0 = 样本不足）。16 个元素的插入排序，2 Hz 调一次。
static uint64_t df_batch_p50_us(uint64_t freq)
{
    if (g_df_batch_n < 8u || freq == 0ull) { return 0ull; }
    uint64_t tmp[16] = {};
    const uint32_t n = g_df_batch_n;
    for (uint32_t i = 0; i < n && i < 16u; ++i) {
        tmp[i] = g_df_batch_qpc[i] * 1000000ull / freq;
    }
    for (uint32_t a = 1; a < n; ++a) {
        const uint64_t v = tmp[a];
        uint32_t b = a;
        while (b > 0u && tmp[b - 1u] > v) { tmp[b] = tmp[b - 1u]; --b; }
        tmp[b] = v;
    }
    return tmp[n / 2u];
}

// =========================================================================
// v0.1.134：**已删除** df_exact_pick / DfExactOut / df_cap_gear_pick / df_gear_round。
//
// 它们是 0.1.99–0.1.106 的"能力区间 -> 档位"核（round(C/level) + 非对称迟滞）。
// 0.1.128 起 160 已经不再调用它们（判据换成 w <= k'·vblank），但它们仍留在这里，
// 而 tests/df_cap/check_gear.py 仍在逐例校验 —— 离线套件因此对真实决策**零覆盖**。
// 现在规则由上面的 df_k_from_w / df_k_budget_ms 承担，测试也改校它们。
//
// 保留这两项历史结论，避免同一条错路再走一次：
//   · 减少 k 的方向在"只看节流期的交付率"时**不可观测**（交付率被我们塑形了）；
//   · "降档探路"会 2->3->2 无限振（cap=45、k=3 时目标 40.8 本来就把面板填满了）。
// 这两条现在的解法是 free_period（wait≈0 的实测间隔，见 df_k_budget_ms 的说明），
// 而不是周期性放开 credit。
// =========================================================================

// v0.1.11：逐帧自由速率（1/(Δt_pub − wait)），以及它这一拍是否被采用。
static double g_df_f_free_frame_hz = 0.0;
static UINT   g_df_queue = 2;
static UINT   g_df_quality_cap = 0;      // 0 = no cap
// v0.1.118：面板网格时钟（发布给生产者；metrics 里也能看到）
static double    g_df_pace_period_us = 0.0;   // 一个刷新的周期（µs）
static double    g_df_pace_meas_us   = 0.0;   // 用 presented_qpc 实测的**批**间隔（µs）
// v0.1.134：决策核的诊断镜像（140 上报）。没有它们，"为什么选这一档"
// 在 windows.jsonl 里只能靠 5 s 一行的 hold 日志猜。
static UINT      g_df_k_opt = 0;      // 本拍闭式解（未过众数）
// v0.1.173：SHIFT 态已删除；这个值现在只表示"正在 MEASURE（还没决策）"。
static uint32_t  g_df_shift = 0;
// v0.1.173：本拍真正写进 credit 的档位（与 pace.state 同一次发布）。
static uint32_t  g_df_k_applied = 1;
// v0.1.173：**定稿快照** (state,k) —— 与 pace.gen 同一次发布，生产者做 gen 双读。
static uint32_t  g_df_pub_state = 2u;   // 启动即 1X
static uint32_t  g_df_pub_k     = 1u;
// v0.1.177：**XeFG 自己的插值结果码**（GetLastPresentStatus.frameGenResult）。
// 这一格我们一直没读过 —— 它直接回答"这一批库为什么只出 1 帧"。
//   0 = SUCCESS
//   2 = OLD_DRIVER            3 = TOO_FEW_FRAMES
//   4 = FRAMES_ID_MISMATCH    5 = MISSING_PRESENT_STATUS
//   6 = RESOURCE_SIZES_MISMATCH（插值被跳过）
//   <0 = 各类 ERROR
static int32_t   g_df_fgr[8] = {};      // 索引 = code+4，范围 -4..3；<0 归到 0 号桶
static inline void df_note_fgr(int32_t code)
{
    int i = static_cast<int>(code) + 4;
    if (i < 0) { i = 0; }
    if (i > 7) { i = 7; }
    ++g_df_fgr[i];
}
// v0.1.174：**逐帧 1X 早退的原因分解**（诊断）。
//   mv_missing    : pair_ok 为真但 (producer_mv || flow_mv) 为假 —— MV/深度没就绪
//   pair_miss     : pair_ok 为假 —— 颜色/MV 配对这一帧没验证通过（hard_miss）
//   onex_static   : g_df_1x_mode 为真（真正的 1X）
static uint32_t  g_df_1x_mv   = 0u;
static uint32_t  g_df_1x_pair = 0u;
// v0.1.173：上一次 DECIDE 的时刻（用于"1X 抖动不重复测量"的 3 s 间隔）。
static inline unsigned long long g_df_last_decide_ms = 0ull;
static double    g_df_c_ms = 0.0;     // 本拍用于选档的每帧成本 c = max(w, free)
static double    g_df_batch_ms = 0.0; // 实测批间距（面板侧，验收用）
// v0.1.143：**upscaler 的输入尺寸**（= 游戏的内部渲染分辨率）。
// 这是"用户改了画质档位"唯一可靠的信号：生产端 `producer.render_w` 是**流尺寸**
// （真机实测恒为 2560x1440，画质 DLAA↔Quality 时不变），而 `frames[].render_w`
// 是游戏真的渲染尺寸（DLAA 3840x2160 / Quality 2560x1440）。
// 由 140 的帧路径每帧缓存，决策 tick 只读。
// v0.1.148：**整体时态**（消费者唯一拥有，发布给生产者 `pace.state`）。
//   0 = RUN    ：k 已应用、反压开、生产者不采集
//   1 = MEASURE：k=1、无反压、生产者**只在此态采集 w**（= 手工流程的"关 consumer、调画质"）
//   2 = 1X     ：直通（菜单/加载）
// 旧写法靠"k != 1 就采集"这种值判断 + wait%/samples/settled 四个推断去凑采样有效性，
// 结果 22:04 那轮 `wait` 冻结、环没清、三次窗口全失败。现在时态是显式的。
static uint32_t  g_df_state = 0u;          // 0 = mgpu::kDfStateRun
static UINT      g_df_frame_render_w = 0;
static UINT      g_df_frame_render_h = 0;
// v0.1.133：门控"缺数据"（立即）与"拆 XeFG"（去抖）分开：
// 菜单打开时前者立刻生效（按面板节拍重复上一帧），后者 1 s 后才拆，避免 1 s 冻结。
static bool      g_df_gate_starved = false;
// v0.1.130：输出目标下限。两种模式：
//   0.85（默认）= VRR 模式：输出 >= 85% 面板即可，欠供/抖动由 VRR 吸收；
//   1.00          = 贴满模式（--df-fill-panel）：k*f 必须填满 C，选档更激进。
static double    g_df_out_min = 0.85;
// v0.1.150：换档时是否做**重型** XeFG 重置（--df-xefg-reset=full）。
// 默认关闭：软重置 = 丢弃 ready 里旧 interp 的批次 + 清 presenter 锚点 + 强制重写插值。
// 重型版额外 SetEnabled(false/true) 换掉库上下文（更贴近手工流程，但会让配对短暂中断）。
static bool      g_df_xefg_reset_full = false;
// producer 重启/重连的纪元（每次变化 +1）
static uint32_t  g_df_epoch = 0;
// v0.1.134：`g_df_seal2_until_ms`（k<=2 的半速封印）已删除 —— 它**从来没有被置位过**
// （只有一个读点），所以"60 = vsync 半速塌陷"这条历史约束实际上一直不存在。
// 现在由规则自身承载：半速塌陷时 free_period = 2·vblank，c 会把它算进可行性。
// Diagnostics shared with the report in 140_frame.inc (the ready queue itself is local
// to the presenter loop in 160_main.inc).
static int    g_df_ready_depth = 0;
static UINT   g_df_k_switches = 0;

// A dedicated one-page section whose hot counters live on their own cache lines (see
// mgpu_shared.h). Either side may create it; the producer initialises the header, so
// `magic` can legitimately be 0 until its first publication - df_sync_ok() re-checks.
static mgpu::DfSync* g_df_sync = nullptr;
static HANDLE        g_df_sync_map = nullptr;

static uint64_t df_qpc_now_ticks()
{
    LARGE_INTEGER q{};
    QueryPerformanceCounter(&q);
    return static_cast<uint64_t>(q.QuadPart);
}

// Microseconds since a timestamp taken on the same machine (QPC is system wide).
static uint64_t df_qpc_freq()
{
    static uint64_t freq = 0;
    if (freq == 0) {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        freq = static_cast<uint64_t>(f.QuadPart);
    }
    return freq;
}

// v0.1.10：两个 QPC 戳之间的微秒数。探针的端点估计要用它 —— 窗口两端的发布时刻都是
// 生产者写的 QPC（µs 精度），所以 f = dpub / (t_last − t_first) 不再被"整数个发布"量化。
static uint64_t df_qpc_us_between(uint64_t a, uint64_t b)
{
    const uint64_t freq = df_qpc_freq();
    if (freq == 0 || a == 0 || b <= a) { return 0; }
    return ((b - a) * 1000000ull) / freq;
}

static uint32_t df_qpc_us_since(uint64_t then_qpc)
{
    const uint64_t now = df_qpc_now_ticks();
    const uint64_t us = df_qpc_us_between(then_qpc, now);
    return static_cast<uint32_t>(us > 0xFFFFFFFFull ? 0xFFFFFFFFull : us);
}

static bool df_sync_ok()
{
    return g_df_sync != nullptr &&
           g_df_sync->magic   == mgpu::kDfSyncMagic &&
           g_df_sync->version == mgpu::kDfSyncVersion &&
           g_df_sync->flavor  == mgpu::kFlavorId;
}

// v0.1.11：逐帧自由速率 f_free ≈ 1/(Δt_pub − wait) —— **v0.1.99 已删除**。
// 原因（R54 实测）：credit 等待与游戏渲染不是可加的两段时间，减掉 wait 会系统性高估
// （91 fps vs 真实 45）。能力现在来自生产端每帧 GPU 忙时（DfSync::cap），对 credit 免疫。

static bool df_sync_attach()
{
    if (g_df_sync != nullptr) { return true; }
    std::wstring name(mgpu::kDfSyncName);
    g_df_sync_map = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                       mgpu::kDfSyncBytes, name.c_str());
    if (g_df_sync_map == nullptr) {
        logf_("[lock] df-sync: CreateFileMapping FAILED err=%lu - credit uses the mailbox\n",
              GetLastError());
        return false;
    }
    void* view = MapViewOfFile(g_df_sync_map, FILE_MAP_ALL_ACCESS, 0, 0, mgpu::kDfSyncBytes);
    if (view == nullptr) {
        logf_("[lock] df-sync: MapViewOfFile FAILED err=%lu\n", GetLastError());
        CloseHandle(g_df_sync_map);
        g_df_sync_map = nullptr;
        return false;
    }
    g_df_sync = static_cast<mgpu::DfSync*>(view);
    logf_("[lock] df-sync: attached (magic=0x%08X version=%u) - %s\n",
          g_df_sync->magic, g_df_sync->version,
          df_sync_ok() ? "ready" : "waiting for the producer to initialise it");
    return true;
}

static bool open_shared()
{
    logf_("[lock] waiting for '%s' ...\n", mgpu::kMappingName);

    void* view = nullptr;
    bool version_mismatch = false;
    for (int i = 0; i < 1200 && !view && !version_mismatch; ++i) {
        g_map = OpenFileMappingA(FILE_MAP_ALL_ACCESS, FALSE, mgpu::kMappingName);
        if (g_map) {
            view = MapViewOfFile(g_map, FILE_MAP_ALL_ACCESS, 0, 0, 0);
            if (view) {
                const auto* c = reinterpret_cast<const mgpu::SharedControl*>(view);
                if (c->magic == mgpu::kSharedMagic) {
                    if (c->version == mgpu::kSharedVersion && c->flavor == mgpu::kFlavorId) {
                        g_ctl = const_cast<mgpu::SharedControl*>(c);
                        // A new consumer process owns a new session. The producer
                        // compares this token and clears all per-session ACK/frame
                        // state before publishing, so an old colour_seq can never
                        // hold the new session at a stale watermark.
                        // R: the producer reads the consumer pid from the high 32 bits to
                        // decide whether the consumer process is still alive, so keep the
                        // layout exact: (pid << 32) | tick (low 32). A plain XOR could
                        // carry the tick into the pid half after a long uptime.
                        const uint64_t session =
                            (static_cast<uint64_t>(GetCurrentProcessId()) << 32) |
                            static_cast<uint64_t>(static_cast<uint32_t>(GetTickCount64()));
                        const uint64_t session_token = (session != 0) ? session : 1;
                        // df-v1: sample the watermark BEFORE announcing the session. The
                        // producer detects a new `consumer_session` and clears frames[] /
                        // frame_published; if it did that between our sample and our store,
                        // newest_pub would read 0 and the producer would keep waiting on a
                        // stale watermark for the first frames. Publishing the session last
                        // makes the reset strictly happen after the sample.
                        uint64_t newest_pub = 0;
                        for (UINT s = 0; s < mgpu::kMaxSlots; ++s) {
                            if (g_ctl->frames[s].pub_seq > newest_pub) {
                                newest_pub = g_ctl->frames[s].pub_seq;
                            }
                        }
                        // df-v2: attach the dedicated sync page before advertising the
                        // session, so the producer can find our request line.
                        df_sync_attach();
                        g_ctl->df_session          = session_token;
                        g_ctl->df_flags            = mgpu::kDfFlagBackpressure;
                        g_ctl->df_queue_target     = g_df_queue;   // C2.1 ready queue depth
                        g_ctl->df_policy           = mgpu::kDfPolicyCTarget;
                        g_ctl->df_target_out       = (g_refresh_hz > 0.0)
                                                   ? static_cast<uint32_t>(g_refresh_hz + 0.5) : 0;
                        g_ctl->df_k                = 0;
                        g_ctl->df_m                = 1;
                        g_ctl->df_input_target_x100 = 0;
                        g_ctl->df_copied_seq       = newest_pub;
                        g_ctl->df_presented_seq    = newest_pub;
                        g_ctl->df_heartbeat_qpc_ms = GetTickCount64();
                        MemoryBarrier();
                        g_ctl->consumer_session = session_token;
                        // df-v2: mirror the request into the hot page (line 3) and seed the
                        // consumer's hot line. The producer prefers these when the block is
                        // valid and falls back to the mailbox fields otherwise.
                        if (df_sync_ok()) {
                            g_df_sync->consumer_pid  = GetCurrentProcessId();
                            g_df_sync->flags         = mgpu::kDfFlagBackpressure;
                            g_df_sync->k             = 0;
                            g_df_sync->m             = 1;
                            g_df_sync->target_out    = g_ctl->df_target_out;
                            g_df_sync->policy        = mgpu::kDfPolicyCTarget;
                            g_df_sync->presented_qpc = df_qpc_now_ticks();
                            MemoryBarrier();
                            g_df_sync->presented_seq = newest_pub;
                            g_df_sync->copied_seq    = newest_pub;
                            g_df_sync->hb_consumer_ms = GetTickCount64();
                        }
                        logf_("[lock] df-v1: session 0x%llX queue_target=%u policy=%u"
                              " target_out=%u\n",
                              static_cast<unsigned long long>(g_ctl->df_session),
                              g_ctl->df_queue_target, g_ctl->df_policy,
                              g_ctl->df_target_out);
                        logf_("[lock] new consumer session 0x%llX - producer state will reset\n",
                              static_cast<unsigned long long>(g_ctl->consumer_session));
                        break;
                    }
                    // A live mapping that speaks another protocol: waiting cannot
                    // fix that, and silently reading it would pair the wrong fields
                    // (v5 had no `producer`, so the LUID would be garbage).
                    if (c->version == mgpu::kSharedVersion && c->flavor != mgpu::kFlavorId) {
                        logf_("[lock] shared block flavor 0x%08X, this consumer needs 0x%08X -"
                              " lock_frame/dynamic_frame components are mixed; reinstall one flavor\n",
                              c->flavor, mgpu::kFlavorId);
                    } else {
                        logf_("[lock] shared block version %u, this bridge speaks %u -"
                              " rebuild/redeploy BOTH sides (add-on + bridge) so they match\n",
                              c->version, mgpu::kSharedVersion);
                    }
                    version_mismatch = true;
                }
                UnmapViewOfFile(view);
                view = nullptr;
            }
            CloseHandle(g_map);
            g_map = nullptr;
        }
        if (i == 100) {
            // 10 s in: the game window exists, so the missing piece is the in-game FG.
            logf_("[lock] still waiting after 10 s. The producer only publishes when the game"
                  " requests DLSS Frame Generation. Check: (1) in-game Frame Generation ="
                  " DLSS-G (NOT FSR FG - the FSR-FG stub swallows it), (2) DLSS Super"
                  " Resolution = ON, (3) a save is loaded (the main menu does not request"
                  " DLSS-G), (4) the game-side Cyberpunk2077_mfg_producer.log grows"
                  " 'producer: t=... publish=...' lines.\n");
            logf_("[lock] the shared mapping is created on the first captured DLSS-G frame,"
                  " so if it never appears the game never asked us for frame generation.\n");
        }
        Sleep(100);
    }
    if (version_mismatch) { return false; }
    if (!g_ctl) { logf_("[lock] shared block never appeared\n"); return false; }

    g_width  = g_ctl->streams[0].width;
    g_height = g_ctl->streams[0].height;
    logf_("[lock] shared: pid=%u %ux%u slots=%u\n",
          g_ctl->producer_pid, g_width, g_height, g_ctl->slots);

    // v6: producer identity and input semantics. `peek_producer()` usually filled
    // these before the adapter pick; when the mapping appeared only now, adopt it here.
    // kInputFlagInvertedDepth has to be known before init_fg(), which is why this is
    // read here rather than per frame.
    {
        g_producer_luid     = g_ctl->producer.device_luid;
        g_producer_api      = g_ctl->producer.input_api;
        g_producer_flags    = g_ctl->producer.input_flags;
        g_producer_render_w = g_ctl->producer.render_w;
        g_producer_render_h = g_ctl->producer.render_h;
        g_producer_output_w = g_ctl->producer.output_w;
        g_producer_output_h = g_ctl->producer.output_h;
        // v14: pacing/shape of the FG declaration (append-only producer fields).
        const uint32_t declared_frames = g_ctl->producer.declared_frames;
        const uint32_t harvest_flags   = g_ctl->producer.harvest_flags;
        if (g_producer_luid != 0) { g_have_producer = true; }

        int32_t hi = 0;
        uint32_t lo = 0;
        mgpu::unpack_luid(g_producer_luid, &hi, &lo);
        logf_("[lock] shared: producer luid=%08lX:%08lX api=%s flags=0x%X"
              " render=%ux%u output=%ux%u\n",
              static_cast<unsigned long>(static_cast<uint32_t>(hi)),
              static_cast<unsigned long>(lo), input_api_name(g_producer_api),
              g_producer_flags, g_producer_render_w, g_producer_render_h,
              g_producer_output_w, g_producer_output_h);

        if (declared_frames != 0 || harvest_flags != 0) {
            static bool logged_v14 = false;
            if (!logged_v14) {
                logged_v14 = true;
                logf_("[lock]   producer declaration: framesToGenerate=%u%s harvest=0x%X"
                      " (mv=%c depth=%c cam=%c clip=%c token=%c reset=%c hudless=%c ui=%c)\n",
                      declared_frames,
                      declared_frames >= 1 ? "  <== the game itself is generating frames" : "",
                      harvest_flags,
                      (harvest_flags & (1u << 0)) ? 'y' : 'n',
                      (harvest_flags & (1u << 1)) ? 'y' : 'n',
                      (harvest_flags & (1u << 2)) ? 'y' : 'n',
                      (harvest_flags & (1u << 3)) ? 'y' : 'n',
                      (harvest_flags & (1u << 4)) ? 'y' : 'n',
                      (harvest_flags & (1u << 5)) ? 'y' : 'n',
                      (harvest_flags & (1u << 6)) ? 'y' : 'n',
                      (harvest_flags & (1u << 7)) ? 'y' : 'n');
            }
        }

        if (g_producer_flags & mgpu::kInputFlagHasCamera) {
            logf_("[lock]   producer supplies the camera (near/far/vfov) - the"
                  " projection no longer depends on --fg-fov\n");
        }
        adopt_producer_hints(g_producer_flags);
        if (g_have_producer) {
            const uint64_t consumer_luid =
                mgpu::pack_luid(g_consumer_desc.AdapterLuid.HighPart,
                                static_cast<uint32_t>(g_consumer_desc.AdapterLuid.LowPart));
            if (consumer_luid == g_producer_luid) {
                logf_("[lock] WARNING: producer and consumer are the SAME GPU - there is"
                      " no cross-adapter transfer, frame generation competes with the game\n");
            }
        }
    }
    // The colour stream is a placeholder (the add-on does not allocate it with Color=0);
    // MV and depth are the ones that actually matter. Their size follows the game's
    // render resolution - DLSS Quality at 4K is 1440p, DLAA is 2160p - narrowed by the
    // add-on's [capture] StreamPercent (100 = full, 200 = half, 400 = quarter).
    logf_("[lock] MV %ux%u, depth %ux%u (stream size)\n",
          g_ctl->streams[1].width, g_ctl->streams[1].height,
          g_ctl->streams[2].width, g_ctl->streams[2].height);
    // Read-only advice for the add-on's side of the bus. The add-on and the bridge are
    // separate deployments (the add-on lives in the game folder, possibly for several games,
    // and reads its ini only at load), so the bridge must not touch that file - but it can
    // see the stream size, so it can say whether narrowing is in effect at all. Traffic
    // grows with the square of the height, and the measured cost is bytes / ~13 GB/s.
    {
        const UINT sh = g_ctl->streams[1].height;
        if (sh > 1440u) {
            const double mb = static_cast<double>(g_ctl->streams[1].width) * sh * 4.0 / (1024.0 * 1024.0) * 2.0;
            const double capped = mb * static_cast<double>(1440u) * static_cast<double>(1440u)
                                / (static_cast<double>(sh) * static_cast<double>(sh));
            logf_("[lock] NOTE: the stream is %ux%u (%.0f MB/frame with depth). The same"
                  " session with a smaller stream would send ~%.0f MB/frame - the new producer sends"
                  " 1:1 full size (StreamPercent has not been ported to xess_mfg_producer yet)\n",
                  g_ctl->streams[1].width, sh, mb, capped);
        }
    }

    g_full_w = g_width;
    g_full_h = g_height;

    // Capture stays at the full window size and only the presented image is divided:
    // a smaller WGC frame pool crops instead of scaling, which zoomed the picture.
    // The size printed here is what the *shared block declares*; adopt_capture_size()
    // replaces it with the real window size before anything is built from it.
    if (g_scale > 0.0f) {
        logf_("[lock] shared block declares %ux%u, present at scale %.2f\n",
              g_width, g_height, g_scale);
    } else if (g_out_den > 1) {
        logf_("[lock] shared block declares %ux%u, present at 1/%d\n",
              g_width, g_height, g_out_den);
    } else {
        logf_("[lock] shared block declares %ux%u, present at the same size\n",
              g_width, g_height);
    }

    if (g_no_inputs) {
        logf_("[lock] --no-inputs: not importing the cross-adapter heap\n");
        return true;
    }
    if (g_no_depth) {
        logf_("[lock] --no-depth: depth stream skipped, XeFG gets a dummy depth"
              " (disocclusion quality will drop, transfer halves)\n");
    }
    if (g_no_mv) {
        logf_("[lock] --no-mv: motion vectors are zeroed, the real depth is kept\n");
    }
#if MGPU_FG_OF
    if (g_fg_of) {
        logf_("[lock] --fg-of: motion vectors come from FidelityFX optical flow on the"
              " captured colour (the producer's MV stream is not copied)\n");
        if (g_of_const_on) {
            logf_("[lock]   DIAGNOSTIC: constant MV (%.1f, %.1f) px on every frame\n",
                  static_cast<double>(g_of_const_x), static_cast<double>(g_of_const_y));
        }
        logf_("[lock]   units=%s sign=%.0f scale=%.3f guide=%.0f deadzone=%.2fpx max=%.0fpx\n",
              (g_of_units == 3) ? "mvpx" : ((g_of_units == 0) ? "px"
                                           : ((g_of_units == 1) ? "uv" : "ndc")),
              static_cast<double>(g_of_sign), static_cast<double>(g_of_scale),
              static_cast<double>(g_of_guide), static_cast<double>(g_of_deadzone),
              static_cast<double>(g_of_maxlen));
    }
#endif

    ComPtr<ID3D12Device3> device3;
    if (FAILED(g_device.As(&device3))) { return false; }

    if (FAILED(device3->OpenExistingHeapFromFileMapping(g_map, IID_PPV_ARGS(&g_shared_heap)))) {
        logf_("[lock] OpenExistingHeapFromFileMapping FAILED\n");
        return false;
    }

    if (!place_shared_views()) { return false; }
    // Read the published stream geometry once here: service_shared_layout() only re-reads
    // it when `generation` changes, so this is the first and possibly only time. If the
    // producer has not published a size yet, that path keeps retrying (mv_w == 0).
    g_seen_generation = g_ctl->generation;
    g_seen_geo_generation = 0xFFFFFFFFu;    // force the geometry read below
    refresh_input_geo();
    g_seen_geo_generation = g_ctl->generation;

    HANDLE producer = OpenProcess(PROCESS_DUP_HANDLE, FALSE, g_ctl->producer_pid);
    if (!producer) { logf_("[lock] OpenProcess FAILED\n"); return false; }
    for (UINT s = 0; s < g_ctl->slots && s < mgpu::kMaxSlots; ++s) {
        HANDLE lh = nullptr;
        if (!DuplicateHandle(producer, reinterpret_cast<HANDLE>(g_ctl->fence_forward[s]),
                             GetCurrentProcess(), &lh, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
            logf_("[lock] DuplicateHandle FAILED\n");
            CloseHandle(producer);
            return false;
        }
        const HRESULT hr = g_device->OpenSharedHandle(lh, IID_PPV_ARGS(&g_fwd[s]));
        CloseHandle(lh);
        if (FAILED(hr)) {
            logf_("[lock] fence OpenSharedHandle FAILED\n");
            CloseHandle(producer);
            return false;
        }
    }
    CloseHandle(producer);

    logf_("[lock] MV/depth placed, fences duplicated\n");
    return true;
}

// df-v1: consumer liveness for the producer's Present credit. C1 only touches these
// fields; the presenter advances df_presented_seq in C2/C3 and signals the ack event.
static void df_heartbeat_tick()
{
    if (g_ctl != nullptr) {
        g_ctl->df_heartbeat_qpc_ms = GetTickCount64();
    }
}

static ComPtr<IDXGIKeyedMutex> g_colour_mutex;

// ============================ HDR10 output path =============================
//
// XeSS-FG refuses an FP16 back buffer ("Backbuffer format is not valid. Found
// 40"), so the output side must be R10G10B10A2_UNORM in HDR10 / BT.2100 colour
// space. The capture stays FP16 scRGB and is converted here: BT.709 -> BT.2020
// primaries, then PQ (SMPTE ST 2084) encoding. scRGB 1.0 is defined as 80 nits,
// hence the sdrWhiteNits constant.

static ComPtr<ID3D12RootSignature> g_conv_root;
static ComPtr<ID3D12PipelineState> g_conv_pso;
static ComPtr<ID3D12DescriptorHeap> g_srv_heap;
static ComPtr<ID3D12DescriptorHeap> g_rtv_heap;
static ComPtr<ID3D12Resource>       g_rtv_res[4];

// XeSS-FG's swap chain is created once at a fixed size - nothing in here calls
// ResizeBuffers - so the buffers behind it never change identity. GetBuffer() per frame is
// a QueryInterface plus an AddRef/Release round trip for nothing; cache them. One COM
// reference per buffer is held for the life of the process, which is exactly what a
// FLIP_DISCARD swap chain allows.
static ComPtr<ID3D12Resource>       g_bb_cache[4];

static bool back_buffer(UINT index, ID3D12Resource** out)
{
    if (out) { *out = nullptr; }
    if (index > 3 || !g_swapchain || !g_device) { return false; }
    if (!g_bb_cache[index]) {
        if (FAILED(g_swapchain->GetBuffer(index, IID_PPV_ARGS(&g_bb_cache[index])))) {
            logf_("[lock] swap chain GetBuffer(%u) FAILED\n", index);
            return false;
        }
    }
    if (out) { *out = g_bb_cache[index].Get(); }
    return true;
}
static UINT g_rtv_stride = 0;
