param([string]$LogPath = '')

# ============================================================================
#  df_98_verify.ps1 - 0.1.80 acceptance checks (no game needed)
#
#  Reads the newest consumer log (or $LogPath), the newest metrics directory and
#  the game-side fakerFG log, and prints [ ok ] / [FAIL] / [info] per invariant.
#  Exit 0 = all checks passed, 1 = at least one FAIL, 2 = nothing to check.
# ============================================================================
$ErrorActionPreference = 'Continue'
$script:fails = 0

function Ok($m)   { Write-Host ('[ ok ] ' + $m) }
function Bad($m)  { Write-Host ('[FAIL] ' + $m); $script:fails++ }
function Info($m) { Write-Host ('[info] ' + $m) }

$dir  = $PSScriptRoot
$game = Split-Path -Parent $dir

if (-not $LogPath) {
    $cand = Get-ChildItem -LiteralPath (Join-Path $dir 'logs') -Filter '*.log' -File -ErrorAction SilentlyContinue |
            Sort-Object LastWriteTime -Descending | Select-Object -First 1
    if (-not $cand) { Write-Host '[verify] no logs under logs\ - run df_95 first'; exit 2 }
    $LogPath = $cand.FullName
}
if (-not (Test-Path -LiteralPath $LogPath)) { Write-Host ('[verify] missing ' + $LogPath); exit 2 }
Write-Host ('[verify] log : ' + $LogPath)
$text = Get-Content -LiteralPath $LogPath -Raw

# ---- 1. version -----------------------------------------------------------
if ($text -match 'dynamic_frame 0\.1\.(1[3-9][0-9])') { Ok 'version 0.1.1xx' }
elseif ($text -match 'dynamic_frame 0\.1\.(8[0-9]|9[0-9]|10[0-9]|11[0-9]|12[0-9])') {
    Info 'version 0.1.8x-0.1.12x (the 0.1.135 gate/decision log format differs - lines below may be [info] only)'
}
else { Bad 'log is not 0.1.80+' }

# ---- 1b. v0.1.135 决策核（K_df_*）-----------------------------------------
# 0.1.135 起 windows.jsonl 直接给决策中间量；没有它们说明读到的是旧包。
$mroot = Join-Path $dir 'metrics'
$wdir = Get-ChildItem -LiteralPath $mroot -Directory -ErrorAction SilentlyContinue |
        Sort-Object LastWriteTime -Descending | Select-Object -First 1
if ($wdir) {
    $win = Join-Path $wdir.FullName 'windows.jsonl'
    if (Test-Path -LiteralPath $win) {
        $w = Get-Content -LiteralPath $win -Raw
        if ($w -match 'K_df_c_ms' -and $w -match 'K_df_batch_ms') { Ok 'windows.jsonl has K_df_* (0.1.135 decision core)' }
        elseif ($w -match 'K_k_pin') { Bad 'windows.jsonl is pre-0.1.135 (K_k_pin present, K_df_* missing)' }
        else { Info 'windows.jsonl has no K_df_* (short run?)' }
        if ($w -match '"K_df_out_min"\s*:\s*0\.85') { Ok 'out_min = 0.85 (VRR mode)' }
        elseif ($w -match '"K_df_out_min"\s*:\s*1(\.0+)?\b') { Ok 'out_min = 1.00 (fill-panel mode)' }
    }
}

# ---- 2. state machine -----------------------------------------------------
if ($text -match 'df FSM OFF -> ARMED') { Ok 'OFF -> ARMED' }
else { Bad 'no OFF -> ARMED (the consumer never saw a publication)' }
if ($text -match 'df FSM ARMED -> RUN') { Ok 'ARMED -> RUN' }
else { Bad 'no ARMED -> RUN (FG never became ready)' }
if ($text -match 'XeFG enabled \(FSM RUN\)') { Ok 'SetEnabled(1) only on RUN entry' }
else { Bad 'no "XeFG enabled (FSM RUN)"' }

# ---- 3. hard failures -----------------------------------------------------
if ($text -match 'xefg error') { Bad 'log contains "xefg error"' }
else { Ok 'no "xefg error"' }
if ($text -match 'Failed to allocate memory for a copy of') { Bad 'BACKBUFFER/DEPTH allocation failure present' }
else { Ok 'no allocation failure' }
if ($text -match 'consumer DEVICE LOST') { Bad 'consumer device was REMOVED during the run (retry with --no-upsample / --df-k-max=3)' }
elseif ($text -match 'local input copy FAILED hr=0x887A') { Bad 'DXGI_ERROR_DEVICE_REMOVED seen (local input copy) - pre-0.1.81 log, same failure mode' }
else { Ok 'consumer device stayed alive' }
if ($text -match 'pres=(9[5-9][0-9]|1[0-9][0-9][0-9])\.[0-9]' -or
    $text -match 'present=(9[5-9][0-9]|1[0-9][0-9][0-9])\.[0-9]' -or
    $text -match 'gap=1[0-9][0-9][0-9]\.[0-9]') { Bad 'a ~1 s Present / 1 s gap is present' }
else { Ok 'no ~1 s Present' }

# ---- 4. 1X evidence -------------------------------------------------------
$gate = ([regex]::Matches($text, 'FG off -> 1X passthrough')).Count
Info ('gate entries (FG off -> 1X): ' + $gate)
if ($text -match 'df FSM (RUN|ARMED) -> (OFF|FAULT)') { Ok '1X transition(s) present' }
else { Info 'no 1X transition in this run (pure gameplay) - fine' }

# ---- 4b. window / DWM compatibility (0.1.82) ------------------------------
if ($text -match '--overlay-layered') {
    Bad 'the overlay is WS_EX_LAYERED: a layered window can never be independent-flip -> VRR flicker'
} else { Ok 'overlay is not layered (flip-capable)' }
if ($text -match 'overlay hidden') {
    Bad 'the overlay was hidden/shown during the run (each ShowWindow is a DWM set change -> flash)'
} else { Ok 'overlay never hidden/shown' }
if ($text -match 'OSD suppressed under VRR') { Info 'OSD suppressed under VRR (expected; --osd forces it)' }
# v0.1.85：谁盖在 overlay 上面
if ($text -match 'visible window\(s\) above the overlay') {
    Bad 'a visible window was above the overlay at some point (DWM composes -> VRR flash); the log line names it'
} elseif ($text -match 'overlay is the topmost visible window on the monitor') {
    Ok 'overlay stayed the topmost visible window (independent flip possible)'
}
if ($text -match 'z-order: game window re-placed') { Info 'z-order: the game window had to be re-placed below the overlay (composition churn)' }
if ($text -match 'marker repair: ON') { Ok 'marker repair is ON (our picture has no corner markers)' }
elseif ($text -match '1X|FG') { Info 'no "marker repair: ON" line - check whether the corners you see are the game window itself' }
if ($text -match 'skipping the 4K rebuild') { Ok 'upsample skipped the 4K rebuild (0.1.81 low-load path)' }
if ($text -match 'WGC sees') { Info 'log contains the "WGC sees N fps but the game renders M" duplicate warning' }

# ---- 5. metrics -----------------------------------------------------------
$mdir = Get-ChildItem -LiteralPath (Join-Path $dir 'metrics') -Directory -ErrorAction SilentlyContinue |
        Sort-Object LastWriteTime -Descending | Select-Object -First 1
if (-not $mdir) { Bad 'no metrics directory (was --metrics-frames passed?)' }
else {
    $w = Join-Path $mdir.FullName 'windows.jsonl'
    if (-not (Test-Path -LiteralPath $w)) { Bad ('no windows.jsonl in ' + $mdir.Name) }
    else {
        $rows = @()
        foreach ($ln in Get-Content -LiteralPath $w) {
            if (-not $ln.Trim()) { continue }
            try { $rows += (ConvertFrom-Json $ln) } catch { }
        }
        Ok ('metrics ' + $mdir.Name + ' rows=' + $rows.Count)
        if ($rows.Count -gt 0) {
            $names = @($rows[0].PSObject.Properties.Name)
            foreach ($k in 'K_fg_state','K_pair_work','K_fg_flag_valid','K_fg_flag','K_1x_mode') {
                if ($names -contains $k) { Ok ('metric ' + $k + ' present') }
                else { Bad ('metric ' + $k + ' missing') }
            }
            foreach ($k in 'K_sys_cpu_pct','K_loading_safe','K_loading_enters','K_safe_frames','K_pace_60') {
                if ($names -contains $k) { Bad ('retired metric still present: ' + $k) }
            }
            $mx = ($rows | ForEach-Object { [int]$_.K_fg_flag_valid } | Measure-Object -Maximum).Maximum
            if ($mx -ge 1) { Ok 'K_fg_flag_valid=1 (explicit fg_enabled seen)' }
            else { Info 'K_fg_flag_valid stayed 0 -> game-side fakerFG/producer is still the old build (silence fallback)' }
            if (($names -contains 'K_1x_mode') -and ($names -contains 'k')) {
                $bad = @($rows | Where-Object { [int]$_.K_1x_mode -eq 1 -and [int]$_.k -ne 1 })
                if ($bad.Count -eq 0) { Ok 'every 1X window reports k=1' }
                else { Bad ('' + $bad.Count + ' 1X window(s) still report k>1') }
            }
            if ($names -contains 'K_pair_work') {
                # ARMED(1) 里配对是设计（正在凑 verified pair）；只有 OFF(0)/FAULT(3) 才必须停。
                $pw = @($rows | Where-Object {
                    [int]$_.K_pair_work -ne 0 -and ([int]$_.K_fg_state -eq 0 -or [int]$_.K_fg_state -eq 3)
                })
                if ($pw.Count -eq 0) { Ok 'K_pair_work=0 in every OFF/FAULT window' }
                else { Bad ('' + $pw.Count + ' OFF/FAULT window(s) still run marker pairing') }
            }
            $states = @(($rows | ForEach-Object { [int]$_.K_fg_state }) | Sort-Object -Unique)
            Info ('K_fg_state values seen: ' + ($states -join ','))
            $flags = @(($rows | ForEach-Object { [int]$_.K_fg_flag }) | Sort-Object -Unique)
            Info ('K_fg_flag values seen: ' + ($flags -join ','))

            # ---- v0.1.99: 生产端能力区间 ------------------------------------
            if ($names -contains 'K_cap_lo_hz') {
                Ok 'capability metrics present (K_cap_*)'
                $bad_i2 = 0; $no_sample = 0; $hi_lt_lo = 0
                foreach ($r in $rows) {
                    $b = [double]$r.K_cap_busy_ms
                    $p = [double]$r.K_cap_period_ms
                    $lo = [double]$r.K_cap_lo_hz
                    $hi = [double]$r.K_cap_hi_hz
                    if ($b -le 0 -or $p -le 0 -or $lo -le 0) { $no_sample++ ; continue }
                    # I2: busy <= period  =>  hi >= lo. 2% tolerance for p50/p90 rounding.
                    if ($b -gt ($p * 1.02)) { $bad_i2++ }
                    if ($hi -gt 0 -and $hi -lt ($lo * 0.98)) { $hi_lt_lo++ }
                }
                if ($bad_i2 -eq 0) { Ok 'I2 holds: K_cap_busy_ms <= K_cap_period_ms in every window' }
                else { Bad ('' + $bad_i2 + ' window(s) violate I2 (busy > period) - check the frame-begin timestamps') }
                if ($hi_lt_lo -eq 0) { Ok 'K_cap_hi_hz >= K_cap_lo_hz in every window' }
                else { Bad ('' + $hi_lt_lo + ' window(s) report hi < lo') }
                if ($no_sample -gt 0) {
                    Info ('' + $no_sample + ' window(s) had no capability samples (startup or ECL hook missing)')
                }
                $binds = @(($rows | ForEach-Object { [int]$_.K_cap_bind }) | Sort-Object -Unique)
                Info ('K_cap_bind values seen: ' + ($binds -join ',') + '  (1=gpu 2=cpu 3=limiter)')
                $w = @($rows | Where-Object { $_.PSObject.Properties.Name -contains 'K_cap_wait_pct' } |
                       ForEach-Object { [int]$_.K_cap_wait_pct })
                if ($w.Count -gt 0) {
                    $wmax = ($w | Measure-Object -Maximum).Maximum
                    $wavg = [math]::Round((($w | Measure-Object -Average).Average), 1)
                    Info ('K_cap_wait_pct avg=' + $wavg + '% max=' + $wmax + '%  (0 = we never throttle)')
                }
                $g = @(($rows | ForEach-Object { [int]$_.K_cap_gen }) | Sort-Object -Unique)
                if ($g.Count -gt 1) { Ok ('K_cap_gen advances (' + $g.Count + ' distinct values)') }
                else { Bad 'K_cap_gen never changed -> the producer is not updating cap' }
                # v0.1.104：自由样本环（与 k 无关、无塑形）
                if ($names -contains 'K_cap_free_hz') {
                    $fr = @($rows | Where-Object {
                        $_.PSObject.Properties.Name -contains 'K_cap_free_n' -and
                        [int]$_.K_cap_free_n -ge 16 -and
                        [double]$_.K_cap_free_age_ms -ge 0 -and
                        [double]$_.K_cap_free_age_ms -lt 5000 })
                    if ($fr.Count -gt 0) { Ok ('free samples available in ' + $fr.Count + '/' + $rows.Count + ' windows') }
                    else { Info 'no window had >=16 fresh free samples (credit always binding) - probe is the only unshaped source' }
                } else { Info 'K_cap_free_hz missing -> producer is older than 0.1.104' }
                # v0.1.116：三个时间戳的恒等式（work + wait + outside == period）
                if ($names -contains 'K_cap_work_ms') {
                    $bad_id = 0; $seen = 0
                    foreach ($r in $rows) {
                        if (-not ($r.PSObject.Properties.Name -contains 'K_cap_work_ms')) { continue }
                        $wk = [double]$r.K_cap_work_ms
                        $wt = [double]$r.K_cap_wait_ms
                        $ou = [double]$r.K_cap_outside_ms
                        $pe = [double]$r.K_cap_period_ms
                        if ($pe -le 0.1 -or ($wk + $wt) -le 0.05) { continue }
                        $seen++
                        $sum = $wk + $wt + $ou
                        if ([math]::Abs($sum - $pe) -gt (0.12 * $pe)) { $bad_id++ }
                    }
                    if ($seen -eq 0) { Info 'K_cap_work_ms present but no samples (run shorter than one window?)' }
                    elseif ($bad_id -eq 0) { Ok ('identity holds: work + wait + outside == period in ' + $seen + ' window(s)') }
                    else { Bad ('' + $bad_id + '/' + $seen + ' window(s) break work+wait+outside == period') }
                    $wk = @($rows | Where-Object { $_.PSObject.Properties.Name -contains 'K_cap_work_ms' } |
                            ForEach-Object { [double]$_.K_cap_work_ms })
                    if ($wk.Count -gt 0) {
                        $med = ($wk | Sort-Object)[[int]($wk.Count / 2)]
                        Info ('K_cap_work_ms median=' + [math]::Round($med, 2) + ' ms -> render-card work_' +
                              [math]::Round($(if ($med -gt 0.05) { 1000.0 / $med } else { 0 }), 1) + ' Hz')
                    }
                }
            } else {
                Bad 'no K_cap_* metrics: consumer/producer is not 0.1.99, or the run had no --report/metrics'
            }
        }
    }
}

# ---- 6. game side ---------------------------------------------------------
$fgLog = Join-Path $game 'Cyberpunk2077_fakerFG.log'
$prLog = Join-Path $game 'Cyberpunk2077_mfg_producer.log'
if (Test-Path -LiteralPath $fgLog) {
    $fg = Get-Content -LiteralPath $fgLog -Raw
    if ($fg -match 'borderless rewrite removed in 0\.1\.80') { Ok 'fakerFG: FSE chain kept as-is (rewrite removed)' }
    elseif ($fg -match 'FG chain created windowed') { Bad 'fakerFG still rewrites FSE -> windowed (old build or explicit ForceBorderless=1)' }
    else { Info 'fakerFG log has no fullscreen decision line (borderless game - expected)' }
    # v0.1.82：capture lane 应该挂在标题自己的链上，而不是替换成 libxess 的链。
    if ($fg -match 'capture lane - the title keeps its own swap chain') {
        Ok 'fakerFG: capture lane hooks the title chain (no replacement) - 0.1.82'
    } elseif ($fg -match 'handed the game XeFG.s swap chain') {
        Bad 'fakerFG still REPLACES the title swap chain (old build, or OwnSwapchain=2)'
    } else { Info 'no swap chain decision line in the fakerFG log' }
    # v0.1.99：能力区间需要帧首时间戳 -> ExecuteCommandLists 观察者。
    if ($fg -match 'capability hooks - ExecuteCommandLists observer') {
        Ok 'fakerFG: ECL observer installed (frame-begin GPU timestamps)'
    } elseif ($fg -match 'cap ECL hook failed') {
        Bad 'fakerFG: the ExecuteCommandLists hook FAILED - K_cap_hi will be missing (interval falls back to lo)'
    } else {
        Info 'no "capability hooks" line in the fakerFG log (old fakerFG build?)'
    }
} else { Info ('no ' + $fgLog) }
# df-gate 是 **producer** 打印的（fakerFG 只负责在 set_options 时调用它的入口）。
if (Test-Path -LiteralPath $prLog) {
    $pr = Get-Content -LiteralPath $prLog -Raw
    $on  = ([regex]::Matches($pr, 'df-gate: game DLSS-G ON')).Count
    $off = ([regex]::Matches($pr, 'df-gate: game DLSS-G OFF')).Count
    if (($on + $off) -gt 0) { Ok ('fg_enabled broadcast present in the producer log (ON=' + $on + ' OFF=' + $off + ')') }
    else { Info 'no df-gate line in the producer log -> old producer build' }
} else { Info ('no ' + $prLog) }

Write-Host ''
if ($script:fails -eq 0) { Write-Host '[verify] all checks passed'; exit 0 }
Write-Host ('[verify] ' + $script:fails + ' check(s) failed'); exit 1

