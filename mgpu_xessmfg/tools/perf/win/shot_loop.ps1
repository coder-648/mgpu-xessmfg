# shot_loop.ps1 - periodic full-screen JPEG screenshots + shots.csv manifest
#   usage: powershell -NoProfile -ExecutionPolicy Bypass -File shot_loop.ps1 -OutDir <dir> -IntervalMs 750 -DurationSec 52
param(
    [Parameter(Mandatory=$true)][string]$OutDir,
    [int]$IntervalMs = 750,
    [int]$DurationSec = 50,
    [int]$Width = 1280,
    [int]$Quality = 85
)
Add-Type -AssemblyName System.Windows.Forms
Add-Type -AssemblyName System.Drawing
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null
$screen = [System.Windows.Forms.Screen]::PrimaryScreen.Bounds
$enc = [System.Drawing.Imaging.ImageCodecInfo]::GetImageEncoders() | Where-Object { $_.MimeType -eq 'image/jpeg' } | Select-Object -First 1
$manifest = Join-Path $OutDir 'shots.csv'
"idx,elapsed_ms,utc_ticks,file,width,height" | Set-Content -Encoding ASCII $manifest
$sw = [System.Diagnostics.Stopwatch]::StartNew()
$i = 0
while ($sw.Elapsed.TotalSeconds -lt $DurationSec) {
    $t0 = $sw.ElapsedMilliseconds
    $i++
    $bmp = New-Object System.Drawing.Bitmap $screen.Width, $screen.Height
    $g = [System.Drawing.Graphics]::FromImage($bmp)
    $g.CopyFromScreen($screen.Location, [System.Drawing.Point]::Empty, $screen.Size)
    $tw = $Width
    $th = [int]($Width * $screen.Height / $screen.Width)
    $out = New-Object System.Drawing.Bitmap $tw, $th
    $g2 = [System.Drawing.Graphics]::FromImage($out)
    $g2.InterpolationMode = [System.Drawing.Drawing2D.InterpolationMode]::HighQualityBicubic
    $g2.DrawImage($bmp, 0, 0, $tw, $th)
    $ep = New-Object System.Drawing.Imaging.EncoderParameters 1
    $ep.Param[0] = New-Object System.Drawing.Imaging.EncoderParameter ([System.Drawing.Imaging.Encoder]::Quality, [long]$Quality)
    $name = ('shot_{0:D4}.jpg' -f $i)
    $out.Save((Join-Path $OutDir $name), $enc, $ep)
    "$i,$([int]$sw.Elapsed.TotalMilliseconds),$([DateTime]::UtcNow.Ticks),$name,$tw,$th" | Add-Content -Encoding ASCII $manifest
    $g2.Dispose(); $out.Dispose(); $g.Dispose(); $bmp.Dispose(); $ep.Dispose()
    $dt = $IntervalMs - [int]($sw.ElapsedMilliseconds - $t0)
    if ($dt -gt 0) { Start-Sleep -Milliseconds $dt }
}
"done=$i" | Add-Content -Encoding ASCII $manifest
