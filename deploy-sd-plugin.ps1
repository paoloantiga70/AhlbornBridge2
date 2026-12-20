# deploy-sd-plugin.ps1 - Post-build: patch ISS, stop Stream Deck, deploy plugin, restart
# Called by StreamDeckPlugin post-build event with:
#   deploy-sd-plugin.ps1 -ProjectDir <dir> -OutDir <dir>

param(
    [Parameter(Mandatory)][string]$ProjectDir,
    [Parameter(Mandatory)][string]$OutDir
)

$ErrorActionPreference = 'Stop'

function Get-PluginVersion {
    param([Parameter(Mandatory)][string]$VersionFile)

    $match = Select-String -Path $VersionFile -Pattern '#define PLUGIN_VERSION "(.+?)"'
    if (-not $match.Matches.Count) {
        throw "Could not read plugin version from $VersionFile"
    }

    return $match.Matches[0].Groups[1].Value
}

function Get-StreamDeckExecutablePath {
    $sdProc = Get-Process StreamDeck -ErrorAction SilentlyContinue | Select-Object -First 1
    if ($sdProc -and $sdProc.Path -and (Test-Path $sdProc.Path)) {
        return $sdProc.Path
    }

    foreach ($candidate in @(
        "$env:ProgramFiles\Elgato\StreamDeck\StreamDeck.exe",
        "${env:ProgramFiles(x86)}\Elgato\StreamDeck\StreamDeck.exe",
        "$env:LOCALAPPDATA\Elgato\StreamDeck\StreamDeck.exe"
    )) {
        if ($candidate -and (Test-Path $candidate)) {
            return $candidate
        }
    }

    return ""
}

function Get-InnoSetupCompilerPath {
    foreach ($candidate in @(
        "${env:ProgramFiles(x86)}\Inno Setup 6\ISCC.exe",
        "$env:ProgramFiles\Inno Setup 6\ISCC.exe"
    )) {
        if ($candidate -and (Test-Path $candidate)) {
            return $candidate
        }
    }

    return ""
}

function Copy-PluginPackage {
    param(
        [Parameter(Mandatory)][string]$SourceBase,
        [Parameter(Mandatory)][string]$BuiltExe,
        [Parameter(Mandatory)][string]$DestinationRoot
    )

    # The bridge generates "AhlbornBridge*.streamDeckProfile" at runtime inside
    # the deployed plugin folder. Keep them across redeploys: if Stream Deck
    # restarts without them it drops those profiles from the plugin for good
    # ("dropped embedded profile ... not found on disk").
    $preserved = @()
    if (Test-Path $DestinationRoot) {
        $keepDir = Join-Path $env:TEMP ('sdprofiles_keep_' + [guid]::NewGuid().ToString('N'))
        Get-ChildItem -Path $DestinationRoot -Filter '*.streamDeckProfile' -File -ErrorAction SilentlyContinue | ForEach-Object {
            if (-not (Test-Path (Join-Path $SourceBase $_.Name))) {
                New-Item -Path $keepDir -ItemType Directory -Force | Out-Null
                Copy-Item $_.FullName $keepDir -Force
                $preserved += (Join-Path $keepDir $_.Name)
            }
        }
        Remove-Item $DestinationRoot -Recurse -Force
    }

    New-Item -Path $DestinationRoot -ItemType Directory -Force | Out-Null
    Copy-Item $BuiltExe $DestinationRoot -Force
    Copy-Item (Join-Path $SourceBase 'manifest.json') $DestinationRoot -Force
    Copy-Item (Join-Path $SourceBase 'property_inspector.html') $DestinationRoot -Force
    Copy-Item (Join-Path $SourceBase 'images') (Join-Path $DestinationRoot 'images') -Recurse -Force

    # Copy the Altiverb IR church thumbnails so the IR Church action can load
    # them at runtime from <plugin dir>\IR_thumbnails. Stream Deck reinstalls
    # the plugin from this package, so the images must live here to survive.
    $irThumbs = Join-Path $SourceBase 'IR_thumbnails'
    if (Test-Path $irThumbs) {
        Copy-Item $irThumbs (Join-Path $DestinationRoot 'IR_thumbnails') -Recurse -Force
    }

    # Copy the custom Encoder layout(s) (e.g. layouts\gauge.json) so the Gauge
    # Dial action renders its SVG via setFeedback instead of the default layout.
    # Without these the display falls back to the standard Stream Deck rendering.
    $layouts = Join-Path $SourceBase 'layouts'
    if (Test-Path $layouts) {
        Copy-Item $layouts (Join-Path $DestinationRoot 'layouts') -Recurse -Force
    }

    # Copy churches.json so the host app can generate the OrganLoaded profile
    # dynamically at runtime (reading church names, OSC values and thumbnails).
    $churchesJson = Join-Path $SourceBase 'churches.json'
    if (Test-Path $churchesJson) {
        Copy-Item $churchesJson $DestinationRoot -Force
    }

    # Copy any bundled .streamDeckProfile packages (e.g. OrganLoaded) so the
    # switchToProfile API can activate them. These are exported from the Stream
    # Deck app to guarantee the exact format Stream Deck expects.
    Get-ChildItem -Path $SourceBase -Filter '*.streamDeckProfile' -File -ErrorAction SilentlyContinue | ForEach-Object {
        Copy-Item $_.FullName $DestinationRoot -Force
    }

    foreach ($f in $preserved) {
        Copy-Item $f $DestinationRoot -Force
        Write-Host "Preserved generated profile package $(Split-Path $f -Leaf)"
    }
    if ($preserved.Count) {
        Remove-Item (Split-Path $preserved[0] -Parent) -Recurse -Force -ErrorAction SilentlyContinue
    }
}

$versionFile = Join-Path $ProjectDir 'PluginVersion.h'
$srcBase = Join-Path $ProjectDir 'com.ahlbornbridge.organ.sdPlugin'
$builtExe = Join-Path $OutDir 'AhlbornBridgeSD.exe'
$packagedPluginDir = Join-Path $OutDir 'com.ahlbornbridge.organ.sdPlugin'
$zipPath = Join-Path $OutDir 'AhlbornBridgeSD2.sdPlugin.zip'
$issSource = Join-Path $ProjectDir 'AhlbornBridgeSD.iss'
$issPatched = Join-Path $OutDir 'AhlbornBridgeSD.iss'

if (-not (Test-Path $versionFile)) { throw "Missing $versionFile" }
if (-not (Test-Path $srcBase)) { throw "Missing plugin package source folder $srcBase" }
if (-not (Test-Path $builtExe)) { throw "Missing built plugin executable $builtExe" }

$v = Get-PluginVersion -VersionFile $versionFile

# --- 0. Refresh the +XL logo tiles (images\logo) from the app logo ---
try {
    & (Join-Path $PSScriptRoot 'make-logo-tiles.ps1') -OutDir (Join-Path $srcBase 'images\logo')
}
catch {
    Write-Warning "Logo tiles not refreshed: $($_.Exception.Message)"
}

# --- 1. Patch ISS installer script ---
$iss = Get-Content $issSource -Raw
$iss = $iss -replace '@PLUGIN_VERSION@', $v
$iss = $iss.Replace('{#SourceBase}', $srcBase)
Set-Content $issPatched $iss -NoNewline
Write-Host "Patched ISS with plugin version $v"

# --- 2. Create deployable plugin package in the build output ---
Copy-PluginPackage -SourceBase $srcBase -BuiltExe $builtExe -DestinationRoot $packagedPluginDir
Write-Host "Created deployable package folder $packagedPluginDir"

if (Test-Path $zipPath) {
    Remove-Item $zipPath -Force
}
Compress-Archive -Path $packagedPluginDir -DestinationPath $zipPath -CompressionLevel Optimal
Write-Host "Created plugin archive $zipPath"

# --- 3. Compile installer if Inno Setup is available ---
$isccPath = Get-InnoSetupCompilerPath
if ($isccPath) {
    Write-Host "Building Inno Setup package with $isccPath"
    & $isccPath $issPatched | Out-Host
} else {
    Write-Host 'Inno Setup compiler not found - skipped installer build'
}

# --- 4. Deploy to the local Stream Deck plugin folder if available ---
$pluginsRoot = Join-Path ([Environment]::GetFolderPath('ApplicationData')) 'Elgato\StreamDeck\Plugins'
$dest = Join-Path $pluginsRoot 'com.ahlbornbridge.organ.sdPlugin'
if (-not (Test-Path $pluginsRoot)) {
    Write-Host "Stream Deck plugins folder not found at $pluginsRoot - skipped local deployment"
    exit 0
}

$sdPath = Get-StreamDeckExecutablePath
$wasRunning = $false
if (Get-Process StreamDeck -ErrorAction SilentlyContinue) {
    Write-Host 'Stopping Stream Deck...'
    Stop-Process -Name StreamDeck -Force -ErrorAction SilentlyContinue
    $wasRunning = $true
    Start-Sleep -Seconds 2
}
if (Get-Process AhlbornBridgeSD -ErrorAction SilentlyContinue) {
    Stop-Process -Name AhlbornBridgeSD -Force -ErrorAction SilentlyContinue
    Start-Sleep -Milliseconds 500
}

$deployed = $false
try {
    Copy-PluginPackage -SourceBase $srcBase -BuiltExe $builtExe -DestinationRoot $dest
    Write-Host "Deployed plugin v$v to $dest"
    $deployed = $true
}
catch {
    Write-Warning "Local Stream Deck deployment skipped: $($_.Exception.Message)"
}

if ($wasRunning -and $sdPath -and (Test-Path $sdPath)) {
    Write-Host "Restarting Stream Deck from $sdPath"
    Start-Process $sdPath
}

if (-not $deployed) {
    Write-Host 'Build artifacts were created successfully; only local plugin copy was skipped.'
}

exit 0
