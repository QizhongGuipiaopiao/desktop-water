# Generates assets/icon.png (1024px master) and src/app.ico (multi-size).
# Pure System.Drawing, no external dependencies. Run from anywhere:
#   powershell -ExecutionPolicy Bypass -File tools\make_icon.ps1
Add-Type -AssemblyName System.Drawing

$root = Split-Path -Parent $PSScriptRoot
$assetsDir = Join-Path $root 'assets'
$srcDir = Join-Path $root 'src'
New-Item -ItemType Directory -Force -Path $assetsDir | Out-Null

$S = 1024
$bmp = New-Object System.Drawing.Bitmap($S, $S, [System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
$g = [System.Drawing.Graphics]::FromImage($bmp)
$g.SmoothingMode = [System.Drawing.Drawing2D.SmoothingMode]::AntiAlias
$g.InterpolationMode = [System.Drawing.Drawing2D.InterpolationMode]::HighQualityBicubic
$g.Clear([System.Drawing.Color]::Transparent)

# rounded-square dark navy background
$rad = 224.0
$m = 20.0
$bgPath = New-Object System.Drawing.Drawing2D.GraphicsPath
$bgPath.AddArc($m, $m, $rad, $rad, 180, 90)
$bgPath.AddArc($S - $m - $rad, $m, $rad, $rad, 270, 90)
$bgPath.AddArc($S - $m - $rad, $S - $m - $rad, $rad, $rad, 0, 90)
$bgPath.AddArc($m, $S - $m - $rad, $rad, $rad, 90, 90)
$bgPath.CloseFigure()
$bgBrush = New-Object System.Drawing.Drawing2D.LinearGradientBrush(
    (New-Object System.Drawing.RectangleF(0, 0, $S, $S)),
    [System.Drawing.Color]::FromArgb(255, 24, 36, 60),
    [System.Drawing.Color]::FromArgb(255, 8, 12, 24),
    [System.Drawing.Drawing2D.LinearGradientMode]::ForwardDiagonal)
$g.FillPath($bgBrush, $bgPath)

# teardrop silhouette: pointed top, round belly
$drop = New-Object System.Drawing.Drawing2D.GraphicsPath
$drop.AddBezier(512, 176, 668, 392, 812, 528, 812, 668)
$drop.AddBezier(812, 668, 812, 838, 678, 920, 512, 920)
$drop.AddBezier(512, 920, 346, 920, 212, 838, 212, 668)
$drop.AddBezier(212, 668, 212, 528, 356, 392, 512, 176)
$drop.CloseFigure()

# soft outer glow
$glow = New-Object System.Drawing.Drawing2D.GraphicsPath
$glow.AddEllipse(172, 330, 680, 640)
$glowBrush = New-Object System.Drawing.Drawing2D.PathGradientBrush($glow)
$glowBrush.CenterColor = [System.Drawing.Color]::FromArgb(80, 70, 170, 255)
$glowBrush.SurroundColors = @([System.Drawing.Color]::FromArgb(0, 70, 170, 255))
$g.FillPath($glowBrush, $glow)

# droplet body: bright cyan top-left -> deep blue bottom-right
$bodyBrush = New-Object System.Drawing.Drawing2D.LinearGradientBrush(
    (New-Object System.Drawing.RectangleF(212, 176, 600, 744)),
    [System.Drawing.Color]::FromArgb(255, 150, 232, 255),
    [System.Drawing.Color]::FromArgb(255, 16, 92, 224),
    [System.Drawing.Drawing2D.LinearGradientMode]::ForwardDiagonal)
$g.FillPath($bodyBrush, $drop)

# specular highlight (upper-left ellipse, rotated)
$st = $g.Save()
$g.TranslateTransform(398, 430)
$g.RotateTransform(-32)
$hlPath = New-Object System.Drawing.Drawing2D.GraphicsPath
$hlPath.AddEllipse(-88, -148, 176, 296)
$hlBrush = New-Object System.Drawing.Drawing2D.PathGradientBrush($hlPath)
$hlBrush.CenterColor = [System.Drawing.Color]::FromArgb(225, 255, 255, 255)
$hlBrush.SurroundColors = @([System.Drawing.Color]::FromArgb(0, 255, 255, 255))
$g.FillPath($hlBrush, $hlPath)
$g.Restore($st)

# small secondary sparkle
$st2 = $g.Save()
$g.TranslateTransform(640, 730)
$spPath = New-Object System.Drawing.Drawing2D.GraphicsPath
$spPath.AddEllipse(-44, -64, 88, 128)
$spBrush = New-Object System.Drawing.Drawing2D.PathGradientBrush($spPath)
$spBrush.CenterColor = [System.Drawing.Color]::FromArgb(90, 255, 255, 255)
$spBrush.SurroundColors = @([System.Drawing.Color]::FromArgb(0, 255, 255, 255))
$g.FillPath($spBrush, $spPath)
$g.Restore($st2)

# rim light along the lower-right edge
$rimPen = New-Object System.Drawing.Pen([System.Drawing.Color]::FromArgb(110, 190, 235, 255), 10)
$g.DrawPath($rimPen, $drop)

$g.Dispose()
$pngPath = Join-Path $assetsDir 'icon.png'
$bmp.Save($pngPath, [System.Drawing.Imaging.ImageFormat]::Png)

# ---- pack multi-size ICO (PNG-compressed entries, Windows Vista+) ----
$sizes = @(16, 24, 32, 48, 64, 128, 256)
$blobs = @()
foreach ($sz in $sizes) {
    $nb = New-Object System.Drawing.Bitmap($sz, $sz, [System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
    $ng = [System.Drawing.Graphics]::FromImage($nb)
    $ng.InterpolationMode = [System.Drawing.Drawing2D.InterpolationMode]::HighQualityBicubic
    $ng.PixelOffsetMode = [System.Drawing.Drawing2D.PixelOffsetMode]::HighQuality
    $ng.DrawImage($bmp, 0, 0, $sz, $sz)
    $ng.Dispose()
    $ms = New-Object System.IO.MemoryStream
    $nb.Save($ms, [System.Drawing.Imaging.ImageFormat]::Png)
    $nb.Dispose()
    $blobs += , @($sz, $ms.ToArray())
    $ms.Dispose()
}
$bmp.Dispose()

$icoPath = Join-Path $srcDir 'app.ico'
$fs = [System.IO.File]::Create($icoPath)
$bw = New-Object System.IO.BinaryWriter($fs)
$bw.Write([UInt16]0)              # reserved
$bw.Write([UInt16]1)              # type: icon
$bw.Write([UInt16]$blobs.Count)
$offset = 6 + 16 * $blobs.Count
foreach ($b in $blobs) {
    $sz = $b[0]; $data = $b[1]
    $dim = if ($sz -ge 256) { 0 } else { $sz }
    $bw.Write([Byte]$dim)         # width
    $bw.Write([Byte]$dim)         # height
    $bw.Write([Byte]0)            # palette
    $bw.Write([Byte]0)            # reserved
    $bw.Write([UInt16]1)          # planes
    $bw.Write([UInt16]32)         # bpp
    $bw.Write([UInt32]$data.Length)
    $bw.Write([UInt32]$offset)
    $offset += $data.Length
}
foreach ($b in $blobs) { $bw.Write($b[1]) }
$bw.Close(); $fs.Close()
Write-Host "icon written: $pngPath , $icoPath"