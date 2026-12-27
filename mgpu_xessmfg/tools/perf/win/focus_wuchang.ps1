param([double]$Delay = 3.0, [double]$Total = 22.0)
# Keep the Wuchang (UE5) window foreground while the mgpu consumer runs.
# UE disables DLSS Frame Generation when the game is not foreground; FgGovernor
# then reports game_fg=0 and the consumer supervisor stops its worker, so
# every focus loss costs a full worker re-init (~2-4s).
# Act only when the game is NOT already foreground. Use the ALT-tap + SetForeground
# Window trick: plain AttachThreadInput+SetForegroundWindow from a background
# process sets GetForegroundWindow but does NOT give UE a proper
# WM_ACTIVATEAPP (the game stayed in a bad "inactive" state and toggled
# DLSS-G off/on until the user clicked the window).
# NOTE: ASCII + CRLF only -- Windows PowerShell 5.1 reads BOM-less files as
# ANSI and mis-parses UTF-8 comments/strings.
Start-Sleep -Milliseconds ([int]($Delay * 1000))
Add-Type @"
using System;
using System.Runtime.InteropServices;
public static class PbzFg {
    [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr hWnd);
    [DllImport("user32.dll")] public static extern IntPtr GetForegroundWindow();
    [DllImport("user32.dll")] public static extern bool BringWindowToTop(IntPtr hWnd);
    [DllImport("user32.dll")] public static extern bool ShowWindow(IntPtr hWnd, int nCmdShow);
    [DllImport("user32.dll")] public static extern void keybd_event(byte bVk, byte bScan, uint dwFlags, UIntPtr dwExtraInfo);
    [DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr hWnd, out uint pid);
}
"@
$log = 'E:\mgpu_trackb_test\logs\focus_wuchang.log'
$last = ''
$deadline = (Get-Date).AddSeconds($Total)
$started = Get-Date
while ((Get-Date) -lt $deadline) {
    # only stay alive while the consumer (mgpu_vrr_host) runs; exit 5s after it goes away
    if (((Get-Date) - $started).TotalSeconds -gt 5) {
        if (-not (Get-Process -Name mgpu_vrr_host -ErrorAction SilentlyContinue)) { break }
    }
    $p = Get-Process -Name 'Project_Plague-Win64-Shipping' -ErrorAction SilentlyContinue | Where-Object { $_.MainWindowHandle -ne [IntPtr]::Zero } | Select-Object -First 1
    if ($p) {
        $h = $p.MainWindowHandle
        $fg = [PbzFg]::GetForegroundWindow()
        $pid2 = [uint32]0
        [void][PbzFg]::GetWindowThreadProcessId($fg, [ref]$pid2)
        $name = ''
        try { $name = (Get-Process -Id $pid2 -ErrorAction Stop).ProcessName } catch { $name = '?' }
        $note = ''
        # 2026-12-25: never steal focus from Task View (Win+Tab) / Start / Search / lock screen
        $quiet = @('ShellExperienceHost','SearchHost','SearchApp','StartMenuExperienceHost','LockApp','TextInputHost','SystemSettings')
        if ($name -ne 'Project_Plague-Win64-Shipping' -and ($quiet -notcontains $name)) {
            $note = ' was=' + $name
            [PbzFg]::ShowWindow($h, 5) | Out-Null
            [PbzFg]::keybd_event(0x12, 0, 0, [UIntPtr]::Zero)
            [PbzFg]::BringWindowToTop($h) | Out-Null
            [PbzFg]::SetForegroundWindow($h) | Out-Null
            [PbzFg]::keybd_event(0x12, 0, 2, [UIntPtr]::Zero)
            Start-Sleep -Milliseconds 80
            $fg = [PbzFg]::GetForegroundWindow()
            $pid2 = [uint32]0
            [void][PbzFg]::GetWindowThreadProcessId($fg, [ref]$pid2)
            $name = ''
            try { $name = (Get-Process -Id $pid2 -ErrorAction Stop).ProcessName } catch { $name = '?' }
        }
        $st = ('{0} fg={1} hwnd={2} pid={3} pbz_hwnd={4}{5}' -f (Get-Date -Format 'HH:mm:ss'), $name, $fg, $pid2, $h, $note)
        if ($st.Substring(9) -ne $last) { $last = $st.Substring(9); Add-Content -Path $log -Value $st }
    }
    Start-Sleep -Milliseconds 500
}
