<#
	New-TestProfile.ps1
	Generates a Stream Deck profile (.streamDeckProfile) at runtime for the
	20GBX9901 device (Keypad grid + Encoders/dials).

	The profile structure mirrors what the Elgato software exports:

		<name>.streamDeckProfile            (zip archive)
		+- package.json                      global metadata
		+- Profiles/<profileGuid>.sdProfile/
		   +- manifest.json                  device + page list
		   +- Profiles/<pageGuid>/
			  +- manifest.json               controllers + actions
			  +- Images/                      (optional per-key images)

	Keys are numbered 1..36. The last 9 keys are flagged as reserved for the
	fixed hardware functions. Six dials (Encoder controller) are created.
#>

[CmdletBinding()]
param(
	[string]$OutputDir   = "$PSScriptRoot\out",
	[string]$ProfileName = "Test 36 Keys",
	[int]   $Columns     = 9,
	[int]   $Rows        = 4,
	[int]   $Dials       = 6,
	[int]   $ReservedTail = 9,
	# Step applied to the dial value per encoder tick. OSC Remote needs a numeric
	# incrementBy, otherwise turning the knob does not change the value/display.
	[int]   $DialIncrement = 1,
	# Dial action type: 'osc' (OSC Remote Fade bar) or 'gauge' (our semicircle).
	[ValidateSet('osc','gauge')]
	[string]$DialType = "osc",
	# Device identity. Reuse the UUID of the physically connected unit so the
	# Elgato software auto-assigns the profile; Model drives the layout.
	[string]$DeviceModel = "20GBX9901",
	[string]$DeviceUUID  = "@(1)[4057/198/AD4MA62510SOJA]"
)

$ErrorActionPreference = 'Stop'

function New-Guid-Lower { [guid]::NewGuid().ToString() }

# Write text as UTF-8 WITHOUT a BOM. Windows PowerShell's Set-Content -Encoding
# UTF8 prepends a BOM (EF BB BF), which breaks the Elgato profile importer's
# JSON parser and makes the imported profile invisible.
function Write-TextNoBom([string]$path, [string]$content) {
    $enc = New-Object System.Text.UTF8Encoding($false)
    [System.IO.File]::WriteAllText($path, $content, $enc)
}

# --- GUIDs for this generated profile -----------------------------------
# Mirror Elgato's own export: a separate (empty) Default page plus one page
# that actually holds the actions. The Default page is NOT listed in Pages.
$profileGuid   = (New-Guid-Lower).ToUpper()
$defaultGuid   = (New-Guid-Lower).ToUpper()
$pageGuid      = (New-Guid-Lower).ToUpper()

# --- Working/staging folder ---------------------------------------------
$stage = Join-Path $env:TEMP ("sdprofilegen_" + [guid]::NewGuid().ToString('N'))
$sdProfileDir = Join-Path $stage "Profiles\$profileGuid.sdProfile"
$defaultDir   = Join-Path $sdProfileDir "Profiles\$defaultGuid"
$pageDir      = Join-Path $sdProfileDir "Profiles\$pageGuid"
New-Item -ItemType Directory -Path (Join-Path $defaultDir 'Images') -Force | Out-Null
New-Item -ItemType Directory -Path (Join-Path $pageDir 'Images') -Force | Out-Null

# --- package.json --------------------------------------------------------
$package = [ordered]@{
	AppVersion      = "7.6.1.23033"
	DeviceModel     = $DeviceModel
	DeviceSettings  = $null
	FormatVersion   = 1
	OSType          = "Windows"
	OSVersion       = "10.0.26200"
	RequiredPlugins = if ($DialType -eq 'gauge') { @("com.ahlbornbridge.organ") } else { @("com.animapix.oscremote", "com.ahlbornbridge.organ") }
}
Write-TextNoBom (Join-Path $stage 'package.json') ($package | ConvertTo-Json -Depth 10 -Compress)

# --- top-level profile manifest (device + pages) ------------------------
$profileManifest = [ordered]@{
	Device  = [ordered]@{ Model = $DeviceModel; UUID = $DeviceUUID }
	Name    = $ProfileName
	Pages   = [ordered]@{
		Current = "00000000-0000-0000-0000-000000000000"
		Default = $defaultGuid
		Pages   = @($pageGuid)
	}
	Version = "3.0"
}
Write-TextNoBom (Join-Path $sdProfileDir 'manifest.json') ($profileManifest | ConvertTo-Json -Depth 10 -Compress)

# --- empty default page manifest ----------------------------------------
$defaultManifest = [ordered]@{
	Controllers = @(
		[ordered]@{ Actions = $null; Type = "Keypad"  }
		[ordered]@{ Actions = $null; Type = "Encoder" }
	)
	Icon = ""
	Name = ""
}
Write-TextNoBom (Join-Path $defaultDir 'manifest.json') ($defaultManifest | ConvertTo-Json -Depth 10 -Compress)

# --- helper to build a keypad action with a numeric title ---------------
function New-KeyAction([string]$title, [bool]$reserved) {
	$color = if ($reserved) { "#ffd166" } else { "#ffffff" }
	$state = [ordered]@{
		FontFamily       = ""
		FontSize         = 11
		FontStyle        = ""
		FontUnderline    = $false
		OutlineThickness = 2
		ShowTitle        = $true
		Title            = $title
		TitleAlignment   = "middle"
		TitleColor       = $color
	}
	[ordered]@{
		ActionID     = (New-Guid-Lower)
		LinkedTitle  = $false
		Name         = "Ahlborn Switches"
		Plugin       = [ordered]@{ Name = "AhlbornBridge"; UUID = "com.ahlbornbridge.organ"; Version = "1.4.31" }
		Resources    = $null
		Settings     = [ordered]@{}
		State        = 0
		States       = @($state, $state)
		UUID         = "com.ahlbornbridge.switch"
	}
}

function New-DialAction([string]$title) {
	if ($DialType -eq 'gauge') {
		# Our own test Encoder action: a semicircular gauge drawn by the plugin.
		return [ordered]@{
			ActionID     = (New-Guid-Lower)
			LinkedTitle  = $false
			Name         = "Gauge Dial"
			Plugin       = [ordered]@{ Name = "AhlbornBridge"; UUID = "com.ahlbornbridge.organ"; Version = "1.4.31" }
			Resources    = $null
			Settings     = [ordered]@{}
			State        = 0
			States       = @([ordered]@{})
			UUID         = "com.ahlbornbridge.gauge"
		}
	}
	# Default: OSC Remote "Fade" dial (horizontal bar).
	[ordered]@{
		ActionID     = (New-Guid-Lower)
		LinkedTitle  = $true
		Name         = "Fade"
		Plugin       = [ordered]@{ Name = "OSC Remote"; UUID = "com.animapix.oscremote"; Version = "2.0.0.0" }
		Resources    = $null
		Settings     = [ordered]@{ clientAddress = "127.0.0.1"; clientPort = 5000; incrementBy = $DialIncrement; maxValue = 100; minValue = 0; oscPath = "/Dial/$title"; value = 0 }
		State        = 0
		States       = @([ordered]@{})
		UUID         = "com.animapix.oscremote.fade"
	}
}

# --- build keypad actions (numbered 1..N) -------------------------------
$keypadActions = [ordered]@{}
$total = $Columns * $Rows
$reservedStart = $total - $ReservedTail + 1
for ($row = 0; $row -lt $Rows; $row++) {
	for ($col = 0; $col -lt $Columns; $col++) {
		$index = $row * $Columns + $col + 1
		$isReserved = ($index -ge $reservedStart)
		$title = if ($isReserved) { "HW$index" } else { "$index" }
		$keypadActions["$col,$row"] = New-KeyAction $title $isReserved
	}
}

# --- build encoder (dial) actions ---------------------------------------
$encoderActions = [ordered]@{}
for ($d = 0; $d -lt $Dials; $d++) {
	$encoderActions["$d,0"] = New-DialAction ("D" + ($d + 1))
}

# --- page manifest (controllers) ----------------------------------------
$pageManifest = [ordered]@{
	Controllers = @(
		[ordered]@{ Actions = $keypadActions;  Type = "Keypad"  }
		[ordered]@{ Actions = $encoderActions; Type = "Encoder" }
	)
	Icon = ""
	Name = ""
}
Write-TextNoBom (Join-Path $pageDir 'manifest.json') ($pageManifest | ConvertTo-Json -Depth 10 -Compress)

# --- zip + rename to .streamDeckProfile ---------------------------------
# Build the archive manually so entry paths use forward slashes ('/').
# Compress-Archive writes backslashes, which the Elgato importer does not
# recognize, producing an "empty"/invisible profile after import.
New-Item -ItemType Directory -Path $OutputDir -Force | Out-Null
$profilePath = Join-Path $OutputDir "$ProfileName.streamDeckProfile"
if (Test-Path $profilePath) { Remove-Item $profilePath -Force }

Add-Type -AssemblyName System.IO.Compression
Add-Type -AssemblyName System.IO.Compression.FileSystem

$stageFull = (Resolve-Path $stage).Path.TrimEnd('\')
$zip = [System.IO.Compression.ZipFile]::Open($profilePath, [System.IO.Compression.ZipArchiveMode]::Create)
try {
    # Include explicit directory entries (trailing '/') and files, all with
    # forward-slash separators, matching Elgato's own export layout.
    foreach ($dir in Get-ChildItem -Path $stage -Recurse -Directory) {
        $rel = $dir.FullName.Substring($stageFull.Length + 1).Replace('\','/') + '/'
        $zip.CreateEntry($rel) | Out-Null
    }
    foreach ($file in Get-ChildItem -Path $stage -Recurse -File) {
        $rel = $file.FullName.Substring($stageFull.Length + 1).Replace('\','/')
        [System.IO.Compression.ZipFileExtensions]::CreateEntryFromFile($zip, $file.FullName, $rel) | Out-Null
    }
} finally {
    $zip.Dispose()
}

Remove-Item $stage -Recurse -Force

Write-Host "Profile generated:" -ForegroundColor Green
Write-Host "  $profilePath"
Write-Host ("  Keys: {0} ({1}x{2}), reserved tail: {3}, dials: {4}" -f $total, $Columns, $Rows, $ReservedTail, $Dials)
Write-Host ("  Profile GUID: {0}" -f $profileGuid)
Write-Host ("  Page GUID:    {0}" -f $pageGuid)
