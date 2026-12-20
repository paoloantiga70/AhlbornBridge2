# make-logo-tiles.ps1 - Cuts the app logo into the 9x4 Stream Deck +XL key tiles
# (144x144 PNG each) shown by the plugin while the console is off.
# Output: <OutDir>\tile_<col>_<row>.png. Skipped when the tiles are up to date.

param(
	[string]$Source = (Join-Path $PSScriptRoot 'x64\Release\Icons\AhlbornBridge.png'),
	[string]$OutDir = (Join-Path $PSScriptRoot 'StreamDeckPlugin\com.ahlbornbridge.organ.sdPlugin\images\logo'),
	[switch]$Force
)

$ErrorActionPreference = 'Stop'

$cols = 9
$rows = 4
$tile = 144

if (-not (Test-Path $Source)) {
	Write-Host "[LogoTiles] Source logo not found: $Source - skipped"
	exit 0
}

$lastTile = Join-Path $OutDir ("tile_{0}_{1}.png" -f ($cols - 1), ($rows - 1))
if (-not $Force -and (Test-Path $lastTile) -and
	((Get-Item $lastTile).LastWriteTime -ge (Get-Item $Source).LastWriteTime)) {
	Write-Host '[LogoTiles] Tiles up to date'
	exit 0
}

Add-Type -AssemblyName System.Drawing
New-Item -Path $OutDir -ItemType Directory -Force | Out-Null

$src = [System.Drawing.Image]::FromFile($Source)
try {
	$canvasW = $cols * $tile
	$canvasH = $rows * $tile

	# Fit the whole logo (no cropping); fill the margins with the logo's corner colour.
	$scale = [Math]::Min($canvasW / $src.Width, $canvasH / $src.Height)
	$drawW = [int][Math]::Round($src.Width * $scale)
	$drawH = [int][Math]::Round($src.Height * $scale)
	$offX = [int](($canvasW - $drawW) / 2)
	$offY = [int](($canvasH - $drawH) / 2)

	$bg = ([System.Drawing.Bitmap]$src).GetPixel(0, 0)
	if ($bg.A -lt 255) { $bg = [System.Drawing.Color]::Black }

	$canvas = New-Object System.Drawing.Bitmap $canvasW, $canvasH
	$g = [System.Drawing.Graphics]::FromImage($canvas)
	$g.InterpolationMode = [System.Drawing.Drawing2D.InterpolationMode]::HighQualityBicubic
	$g.SmoothingMode = [System.Drawing.Drawing2D.SmoothingMode]::HighQuality
	$g.PixelOffsetMode = [System.Drawing.Drawing2D.PixelOffsetMode]::HighQuality
	$g.Clear($bg)
	$g.DrawImage($src, $offX, $offY, $drawW, $drawH)
	$g.Dispose()

	for ($r = 0; $r -lt $rows; $r++) {
		for ($c = 0; $c -lt $cols; $c++) {
			$rect = New-Object System.Drawing.Rectangle ($c * $tile), ($r * $tile), $tile, $tile
			$part = $canvas.Clone($rect, [System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
			$part.Save((Join-Path $OutDir ("tile_{0}_{1}.png" -f $c, $r)), [System.Drawing.Imaging.ImageFormat]::Png)
			$part.Dispose()
		}
	}
	$canvas.Dispose()
}
finally {
	$src.Dispose()
}

Write-Host "[LogoTiles] Created $($cols * $rows) tiles in $OutDir"
exit 0
