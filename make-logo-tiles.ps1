# make-logo-tiles.ps1 - Cuts the app logo into the 9x4 Stream Deck +XL key tiles
# (144x144 PNG each) shown by the plugin while the console is off.
# Output: <OutDir>\tile_<col>_<row>.png. Skipped when the tiles are up to date.
# -Theme Dark (default) turns the light logo into a dark one: the background goes
# almost black, text and pipes become light (hue kept) and the blue wave at the
# bottom is darkened, so the 36 keys do not glare. -Theme Light keeps the original.

param(
	[string]$Source = (Join-Path $PSScriptRoot 'x64\Release\Icons\AhlbornBridge.png'),
	[string]$OutDir = (Join-Path $PSScriptRoot 'StreamDeckPlugin\com.ahlbornbridge.organ.sdPlugin\images\logo'),
	[ValidateSet('Dark', 'Light')]
	[string]$Theme = 'Dark',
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
$themeStamp = Join-Path $OutDir 'theme.txt'
$newestInput = @((Get-Item $Source).LastWriteTime, (Get-Item $PSCommandPath).LastWriteTime) | Sort-Object | Select-Object -Last 1
if (-not $Force -and (Test-Path $lastTile) -and
	((Get-Item $lastTile).LastWriteTime -ge $newestInput) -and
	(Test-Path $themeStamp) -and ((Get-Content $themeStamp -Raw).Trim() -eq $Theme)) {
	Write-Host '[LogoTiles] Tiles up to date'
	exit 0
}

Add-Type -AssemblyName System.Drawing
New-Item -Path $OutDir -ItemType Directory -Force | Out-Null

if ($Theme -eq 'Dark' -and -not ('LogoDarkTheme' -as [type])) {
	Add-Type -ReferencedAssemblies System.Drawing -TypeDefinition @'
using System;
using System.Collections.Generic;
using System.Drawing;
using System.Drawing.Imaging;
using System.Runtime.InteropServices;

public static class LogoDarkTheme
{
	// Chroma above which a pixel belongs to the coloured parts (wave, blue text).
	const double WaveChroma = 0.12;

	static double Smooth(double e0, double e1, double x)
	{
		double t = Math.Max(0.0, Math.Min(1.0, (x - e0) / (e1 - e0)));
		return t * t * (3 - 2 * t);
	}

	static void ToHsl(double r, double g, double b, out double h, out double s, out double l)
	{
		double mx = Math.Max(r, Math.Max(g, b)), mn = Math.Min(r, Math.Min(g, b));
		l = (mx + mn) / 2;
		double d = mx - mn;
		if (d < 1e-6) { h = 0; s = 0; return; }
		s = d / (1 - Math.Abs(2 * l - 1));
		if (mx == r) h = ((g - b) / d) % 6;
		else if (mx == g) h = (b - r) / d + 2;
		else h = (r - g) / d + 4;
		h *= 60; if (h < 0) h += 360;
	}

	static void FromHsl(double h, double s, double l, out double r, out double g, out double b)
	{
		double c = (1 - Math.Abs(2 * l - 1)) * Math.Min(1.0, s);
		double x = c * (1 - Math.Abs((h / 60) % 2 - 1));
		double m = l - c / 2;
		double r1 = 0, g1 = 0, b1 = 0;
		if (h < 60) { r1 = c; g1 = x; }
		else if (h < 120) { r1 = x; g1 = c; }
		else if (h < 180) { g1 = c; b1 = x; }
		else if (h < 240) { g1 = x; b1 = c; }
		else if (h < 300) { r1 = x; b1 = c; }
		else { r1 = c; b1 = x; }
		r = r1 + m; g = g1 + m; b = b1 + m;
	}

	static byte ToByte(double v) { return (byte)Math.Round(Math.Max(0.0, Math.Min(1.0, v)) * 255); }

	public static void Apply(Bitmap bmp)
	{
		int w = bmp.Width, h = bmp.Height;
		Rectangle rect = new Rectangle(0, 0, w, h);
		BitmapData data = bmp.LockBits(rect, ImageLockMode.ReadWrite, PixelFormat.Format32bppArgb);
		int stride = data.Stride;
		byte[] px = new byte[stride * h];
		Marshal.Copy(data.Scan0, px, 0, px.Length);

		// The wave: coloured pixels connected to the bottom edge (the blue text is not).
		bool[] wave = new bool[w * h];
		Queue<int> queue = new Queue<int>();
		Func<int, double> chroma = i =>
		{
			int o = (i / w) * stride + (i % w) * 4;
			int mx = Math.Max(px[o], Math.Max(px[o + 1], px[o + 2]));
			int mn = Math.Min(px[o], Math.Min(px[o + 1], px[o + 2]));
			return (mx - mn) / 255.0;
		};
		// Seeds from the bottom strip: the fitted logo may leave a margin below it.
		int seedRows = Math.Max(2, h / 25);
		for (int y = h - seedRows; y < h; y++)
		{
			for (int x = 0; x < w; x++)
			{
				int i = y * w + x;
				if (!wave[i] && chroma(i) >= WaveChroma) { wave[i] = true; queue.Enqueue(i); }
			}
		}
		while (queue.Count > 0)
		{
			int i = queue.Dequeue();
			int x = i % w, y = i / w;
			int[] next = { x > 0 ? i - 1 : -1, x < w - 1 ? i + 1 : -1, y > 0 ? i - w : -1, y < h - 1 ? i + w : -1 };
			foreach (int n in next)
			{
				if (n < 0 || wave[n] || chroma(n) < WaveChroma) continue;
				wave[n] = true;
				queue.Enqueue(n);
			}
		}

		// Feathered mask (separable box blur) so the wave edge blends into the background.
		const int R = 4;
		double[] tmp = new double[w * h], mask = new double[w * h];
		for (int y = 0; y < h; y++)
		{
			double sum = 0; int cnt = 0;
			for (int x = -R; x < w; x++)
			{
				int add = x + R, rem = x - R - 1;
				if (add < w) { sum += wave[y * w + add] ? 1 : 0; cnt++; }
				if (rem >= 0) { sum -= wave[y * w + rem] ? 1 : 0; cnt--; }
				if (x >= 0) tmp[y * w + x] = sum / cnt;
			}
		}
		for (int x = 0; x < w; x++)
		{
			double sum = 0; int cnt = 0;
			for (int y = -R; y < h; y++)
			{
				int add = y + R, rem = y - R - 1;
				if (add < h) { sum += tmp[add * w + x]; cnt++; }
				if (rem >= 0) { sum -= tmp[rem * w + x]; cnt--; }
				if (y >= 0) mask[y * w + x] = sum / cnt;
			}
		}

		for (int y = 0; y < h; y++)
		{
			for (int x = 0; x < w; x++)
			{
				int o = y * stride + x * 4;
				double b = px[o] / 255.0, g = px[o + 1] / 255.0, r = px[o + 2] / 255.0;
				double hue, sat, lig;
				ToHsl(r, g, b, out hue, out sat, out lig);

				// Background, text and pipes: lightness inverted (white -> near black,
				// dark text -> light), compressed so nothing reaches full white.
				double inverted = 0.045 + Math.Pow(1 - lig, 1.6) * 0.875;
				// Wave: kept as a dark blue band instead of turning bright.
				double darkened = 0.05 + lig * 0.33;
				double m = Smooth(0.0, 1.0, mask[y * w + x]);
				double newL = m * darkened + (1 - m) * inverted;
				double newS = Math.Min(1.0, sat * (1 - 0.25 * m));

				double nr, ng, nb;
				FromHsl(hue, newS, newL, out nr, out ng, out nb);
				px[o] = ToByte(nb); px[o + 1] = ToByte(ng); px[o + 2] = ToByte(nr);
			}
		}

		Marshal.Copy(px, 0, data.Scan0, px.Length);
		bmp.UnlockBits(data);
	}
}
'@
}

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

	if ($Theme -eq 'Dark') {
		[LogoDarkTheme]::Apply($canvas)
	}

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

Set-Content -Path $themeStamp -Value $Theme -NoNewline
Write-Host "[LogoTiles] Created $($cols * $rows) tiles ($Theme) in $OutDir"
exit 0
