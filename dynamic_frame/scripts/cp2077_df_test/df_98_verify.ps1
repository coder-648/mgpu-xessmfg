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
if ($text -match 'dynamic_frame 0\.1\.8[0-9]') { Ok 'version 0.1.8x' }
else { Bad 'log is not 0.1.80' }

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

