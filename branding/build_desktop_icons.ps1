# Native Windows icon sources for the nane desktop tools.
# Run with Windows PowerShell. Consumers carry their own ICO for standalone builds.
param([string]$OutputDirectory = (Join-Path $PSScriptRoot "icons"))
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Drawing

function Get-Ink([string]$hex) {
    [Drawing.ColorTranslator]::FromHtml("#$hex")
}

function Add-Facet([string]$from, [string]$to, [float[]]$xy) {
    $points = for ($i=0; $i -lt $xy.Length; $i+=2) {
        [Drawing.PointF]::new($xy[$i], $xy[$i+1])
    }
    $brush = [Drawing.Drawing2D.LinearGradientBrush]::new(
        [Drawing.PointF]::new(36,10), [Drawing.PointF]::new(64,90), (Get-Ink $from), (Get-Ink $to))
    try { $canvas.FillPolygon($brush, [Drawing.PointF[]]$points) } finally { $brush.Dispose() }
}

function Add-Tile([float]$inset, [string]$top, [string]$bottom) {
    $path = [Drawing.Drawing2D.GraphicsPath]::new()
    $brush = [Drawing.Drawing2D.LinearGradientBrush]::new(
        [Drawing.PointF]::new(0,0), [Drawing.PointF]::new(0,100), (Get-Ink $top), (Get-Ink $bottom))
    try {
        $r = 36 - 2*$inset
        $far = 64 + $inset
        $path.AddArc($inset,$inset,$r,$r,180,90)
        $path.AddArc($far,$inset,$r,$r,270,90)
        $path.AddArc($far,$far,$r,$r,0,90)
        $path.AddArc($inset,$far,$r,$r,90,90)
        $path.CloseFigure()
        $canvas.FillPath($brush,$path)
    } finally { $brush.Dispose(); $path.Dispose() }
}

function Add-Emblem([string]$tool) {
    switch ($tool) {
        'nane-project-manager' {
            Add-Facet '2F74BD' '84D5FF' (20,20, 38,20, 38,80, 20,80)
            Add-Facet '7BD5FF' '2066AD' (62,20, 80,20, 80,80, 62,80)
            Add-Facet 'F3FBFF' '7EC5FF' (20,20, 41,20, 80,80, 59,80)
        }
        'nane-editor' {
            Add-Facet 'FFF4D5' 'FFAC39' (50,14, 83,32, 50,50, 17,32)
            Add-Facet 'FFD071' 'F38930' (17,37, 48,54, 48,87, 17,69)
            Add-Facet 'FFE698' 'CF5921' (52,54, 83,37, 83,69, 52,87)
            Add-Facet '924219' 'FFB047' (52,54, 83,37, 52,87)
        }
        'nane-character-studio' {
            Add-Facet 'E9E5FF' '9773E7' (32,25, 45,15, 57,15, 69,25, 66,47, 55,59, 45,59, 34,47)
            Add-Facet 'BDA6FA' '7555CA' (50,35, 69,25, 66,47, 55,59, 50,59)
            Add-Facet 'F8F5FF' 'CBB4FF' (32,25, 45,15, 57,15, 69,25, 50,35)
            Add-Facet 'DED0FF' 'AD8AFF' (17,81, 22,67, 37,58, 50,68, 63,58, 78,67, 83,81)
            Add-Facet 'B393F3' '7553CD' (50,68, 63,58, 78,67, 83,81, 50,81)
            Add-Facet 'FAF6FF' 'C9B6FF' (17,81, 22,67, 37,58, 50,68)
        }
        'nane-vegetation-studio' {
            Add-Facet 'CEFFA1' '64BF60' (23,67, 22,46, 31,30, 49,22, 82,16, 50,37)
            Add-Facet '85DA72' '26956D' (23,67, 50,37, 82,16, 54,38)
            Add-Facet '99EC81' '3DAD63' (29,73, 57,43, 82,16, 78,48, 68,65, 51,74)
            Add-Facet '3DA768' '237F59' (51,74, 78,48, 68,65)
            Add-Facet 'C2F694' '82D679' (16,81, 30,64, 55,41, 33,69, 21,85)
        }
    }
}

function New-IconFrame([string]$tool,[int]$size) {
    # Supersample the same geometry for every DPI, including 16px title bars.
    $large = $size * 6
    $source = [Drawing.Bitmap]::new($large,$large)
    $canvas = [Drawing.Graphics]::FromImage($source)
    try {
        $canvas.ScaleTransform($large/100.0,$large/100.0)
        $canvas.SmoothingMode = 'AntiAlias'
        Add-Tile 2 '747E88' '0A0C0F'
        Add-Tile 3.5 '303943' '0D1116'
        Add-Emblem $tool
        $small = [Drawing.Bitmap]::new($size,$size)
        $g = [Drawing.Graphics]::FromImage($small)
        $stream = [IO.MemoryStream]::new()
        try {
            $g.InterpolationMode = 'HighQualityBicubic'
            $g.PixelOffsetMode = 'Half'
            $g.DrawImage($source,0,0,$size,$size)
            $small.Save($stream,[Drawing.Imaging.ImageFormat]::Png)
            return ,$stream.ToArray()
        } finally { $stream.Dispose(); $g.Dispose(); $small.Dispose() }
    } finally { $canvas.Dispose(); $source.Dispose() }
}

$sizes = 16,20,24,32,40,48,64,128,256
foreach ($tool in 'nane-project-manager','nane-editor','nane-character-studio','nane-vegetation-studio') {
    $frames = foreach ($size in $sizes) { New-IconFrame $tool $size }
    $buffer = [IO.MemoryStream]::new()
    $writer = [IO.BinaryWriter]::new($buffer)
    try {
        $writer.Write([uint16]0)
        $writer.Write([uint16]1)
        $writer.Write([uint16]$sizes.Count)
        $offset = 6 + 16*$sizes.Count
        for ($i=0; $i -lt $sizes.Count; ++$i) {
            $side = [byte]($sizes[$i] % 256)
            $writer.Write([byte[]]@($side,$side,0,0))
            $writer.Write([uint16]1)
            $writer.Write([uint16]32)
            $writer.Write([uint32]$frames[$i].Length)
            $writer.Write([uint32]$offset)
            $offset += $frames[$i].Length
        }
        foreach ($frame in $frames) { $writer.Write([byte[]]$frame) }
        $writer.Flush()
        [IO.File]::WriteAllBytes((Join-Path $OutputDirectory "$tool.ico"),$buffer.ToArray())
    } finally { $writer.Dispose(); $buffer.Dispose() }
}
