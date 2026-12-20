# install-sd-profile.ps1 - (Re)installs a plugin-bundled Stream Deck profile
# (e.g. "AhlbornBridge XL") directly into ProfilesV3, exactly as Stream Deck
# does when it imports a plugin profile (InstalledByPluginUUID +
# PreconfiguredName), so the plugin's switchToProfile can activate it.
#
# Use it when Stream Deck no longer offers the profile after it was deleted
# (Stream Deck drops a plugin profile whose package was missing on disk).
# Stream Deck is stopped during the install and restarted afterwards.
#
#   install-sd-profile.ps1 -Name "AhlbornBridge XL"

param(
	[string]$Name = 'AhlbornBridge XL',
	[string]$PluginUUID = 'com.ahlbornbridge.organ'
)

$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.IO.Compression.FileSystem

$sdRoot = Join-Path $env:APPDATA 'Elgato\StreamDeck'
$profilesRoot = Join-Path $sdRoot 'ProfilesV3'
$package = Join-Path $sdRoot "Plugins\$PluginUUID.sdPlugin\$Name.streamDeckProfile"

if (-not (Test-Path $package)) { throw "Profile package not found: $package (start AhlbornBridge once to generate it)" }
if (-not (Test-Path $profilesRoot)) { throw "Stream Deck profiles folder not found: $profilesRoot" }

# Stop Stream Deck so it does not overwrite ProfilesV3 while we write it.
$sdPath = ''
$sdProcs = @(Get-Process StreamDeck -ErrorAction SilentlyContinue)
foreach ($p in $sdProcs) {
	if (-not $sdPath -and $p.Path) { $sdPath = $p.Path }
	Stop-Process -Id $p.Id -Force
}
if (-not $sdPath) { $sdPath = Join-Path $env:ProgramFiles 'Elgato\StreamDeck\StreamDeck.exe' }
if ($sdProcs.Count) { Start-Sleep -Seconds 2 }

# Remove any existing copy (same name or "<name> copy...").
Get-ChildItem $profilesRoot -Directory -Filter '*.sdProfile' | ForEach-Object {
	$m = Join-Path $_.FullName 'manifest.json'
	if (Test-Path $m) {
		$n = (Get-Content $m -Raw | ConvertFrom-Json).Name
		if ($n -eq $Name -or $n -like "$Name copy*") {
			Write-Host "Removing existing profile '$n' ($($_.Name))"
			Remove-Item $_.FullName -Recurse -Force
		}
	}
}

$tmp = Join-Path $env:TEMP ("sdprofile_" + [guid]::NewGuid().ToString('N'))
try {
	[IO.Compression.ZipFile]::ExtractToDirectory($package, $tmp)
	$src = Get-ChildItem (Join-Path $tmp 'Profiles') -Directory -Filter '*.sdProfile' | Select-Object -First 1
	if (-not $src) { throw "No .sdProfile folder inside $package" }

	$destDir = Join-Path $profilesRoot $src.Name
	if (Test-Path $destDir) {
		$destDir = Join-Path $profilesRoot ([guid]::NewGuid().ToString().ToUpper() + '.sdProfile')
	}
	Copy-Item $src.FullName $destDir -Recurse -Force

	$manifestPath = Join-Path $destDir 'manifest.json'
	$manifest = Get-Content $manifestPath -Raw | ConvertFrom-Json
	$manifest | Add-Member -NotePropertyName InstalledByPluginUUID -NotePropertyValue $PluginUUID -Force
	$manifest | Add-Member -NotePropertyName PreconfiguredName -NotePropertyValue $Name -Force
	$manifest | Add-Member -NotePropertyName ReadOnly -NotePropertyValue $false -Force
	$utf8 = New-Object System.Text.UTF8Encoding($false)
	[IO.File]::WriteAllText($manifestPath, ($manifest | ConvertTo-Json -Depth 20 -Compress), $utf8)
	Write-Host "Installed '$Name' into $destDir"
}
finally {
	if (Test-Path $tmp) { Remove-Item $tmp -Recurse -Force }
}

if (Test-Path $sdPath) {
	Write-Host "Restarting Stream Deck from $sdPath"
	Start-Process $sdPath
}
