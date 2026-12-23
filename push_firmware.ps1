<#
.SYNOPSIS
    Build and push Clean Slate ESP32 firmware to the OTA server.

.DESCRIPTION
    Loads the ESP-IDF v6.0.2 PowerShell environment automatically, optionally bumps
    CONFIG_CS_FIRMWARE_VERSION in sdkconfig and sdkconfig.defaults, builds the app,
    and uploads build/clean_slate_hw.bin via `idf.py push` (scripts/push_firmware.py).

    Admin token resolution order:
      1. -Token parameter
      2. $env:CS_OTA_ADMIN_TOKEN
      3. Optional gitignored `.env.ota` file in the repo root (CS_OTA_ADMIN_TOKEN=...)
      4. Interactive masked prompt (skipped when -Check is used)

.EXAMPLE
    .\push_firmware.ps1 -Bump -Notes "Top 25 rankings & OTA banner fix"

.EXAMPLE
    .\push_firmware.ps1 -Version "0.1.44" -Token "my-admin-token" -Notes "Release 0.1.44"

.EXAMPLE
    .\push_firmware.ps1 -NoBuild -Check
#>
[CmdletBinding()]
param(
    [string]$Notes = "",
    [string]$Token = "",
    [string]$Url = "",
    [string]$Version = "",
    [switch]$Bump,
    [switch]$NoBuild,
    [switch]$AllowDowngrade,
    [switch]$NoRotateSecret,
    [switch]$StageOnly,
    [string]$TargetDevice = "",
    [switch]$Check,
    [string]$IdfProfile = "C:\Espressif\tools\Microsoft.v6.0.2.PowerShell_profile.ps1"
)

$ErrorActionPreference = "Stop"

$RepoRoot = Split-Path -Parent $MyInvocation.MyCommand.Path
Push-Location $RepoRoot
try {
    # 1. Load optional gitignored .env.ota defaults (KEY=VALUE) without overriding explicit env vars
    $EnvFile = Join-Path $RepoRoot ".env.ota"
    if (Test-Path -LiteralPath $EnvFile) {
        foreach ($line in Get-Content -LiteralPath $EnvFile) {
            $trimmed = $line.Trim()
            if (-not $trimmed -or $trimmed.StartsWith("#")) { continue }
            $eqIdx = $trimmed.IndexOf("=")
            if ($eqIdx -le 0) { continue }
            $k = $trimmed.Substring(0, $eqIdx).Trim()
            $v = $trimmed.Substring($eqIdx + 1).Trim().Trim("'`"")
            if ($k -and -not (Get-Item -Path "Env:$k" -ErrorAction SilentlyContinue)) {
                Set-Item -Path "Env:$k" -Value $v
            }
        }
    }

    if (-not $env:IDF_PYTHON_CHECK_CONSTRAINTS) {
        $env:IDF_PYTHON_CHECK_CONSTRAINTS = "0"
    }

    # 2. Load ESP-IDF PowerShell environment if idf.py isn't already available
    if (-not (Get-Command idf.py -ErrorAction SilentlyContinue)) {
        if (-not (Test-Path -LiteralPath $IdfProfile)) {
            throw "ESP-IDF PowerShell profile not found at '$IdfProfile'. Pass -IdfProfile <path>."
        }
        Write-Host "Loading ESP-IDF environment..." -ForegroundColor Cyan
        . $IdfProfile | Out-Null
    }

    # 3. Resolve & optionally bump CONFIG_CS_FIRMWARE_VERSION in sdkconfig + sdkconfig.defaults
    $SdkConfigPath = Join-Path $RepoRoot "sdkconfig"
    $SdkDefaultsPath = Join-Path $RepoRoot "sdkconfig.defaults"

    function Get-FirmwareVersion([string]$Path) {
        if (-not (Test-Path -LiteralPath $Path)) { return "" }
        foreach ($line in Get-Content -LiteralPath $Path) {
            if ($line -match '^CONFIG_CS_FIRMWARE_VERSION="([^"]+)"\s*$') {
                return $Matches[1]
            }
        }
        return ""
    }

    function Set-FirmwareVersion([string]$Path, [string]$NewVer) {
        if (-not (Test-Path -LiteralPath $Path)) { return }
        $content = Get-Content -LiteralPath $Path -Raw
        $pattern = '(?m)^CONFIG_CS_FIRMWARE_VERSION="[^"]*"\s*$'
        if ($content -match $pattern) {
            $updated = [regex]::Replace($content, $pattern, "CONFIG_CS_FIRMWARE_VERSION=`"$NewVer`"")
            Set-Content -LiteralPath $Path -Value $updated -NoNewline -Encoding UTF8
        }
    }

    function Set-BuildSecret([string]$Path, [string]$Secret) {
        if (-not (Test-Path -LiteralPath $Path)) { return }
        $content = Get-Content -LiteralPath $Path -Raw
        $pattern = '(?m)^CONFIG_CS_BUILD_SECRET="[^"]*"\s*$'
        $line = "CONFIG_CS_BUILD_SECRET=`"$Secret`""
        if ($content -match $pattern) {
            $updated = [regex]::Replace($content, $pattern, $line)
        } else {
            $sep = if ($content.EndsWith("`n")) { "" } else { "`n" }
            $updated = "$content$sep$line`n"
        }
        Set-Content -LiteralPath $Path -Value $updated -NoNewline -Encoding UTF8
    }

    $currentVer = Get-FirmwareVersion $SdkConfigPath
    if (-not $currentVer) {
        $currentVer = Get-FirmwareVersion $SdkDefaultsPath
    }

    if ($Version -and $Bump) {
        throw "Specify either -Version or -Bump, not both."
    }

    $targetVer = $currentVer
    if ($Version) {
        if ($Version -notmatch '^\d+\.\d+\.\d+([\-+][0-9A-Za-z.\-]+)?$') {
            throw "Invalid semantic version '$Version' (expected e.g. 0.1.44)."
        }
        $targetVer = $Version.Trim()
    } elseif ($Bump) {
        if ($currentVer -notmatch '^(\d+)\.(\d+)\.(\d+)') {
            throw "Cannot auto-bump current version '$currentVer'. Pass -Version explicitly."
        }
        $targetVer = "$($Matches[1]).$($Matches[2]).$([int]$Matches[3] + 1)"
    }

    if ($targetVer -and $targetVer -ne $currentVer) {
        if ($NoBuild) {
            throw "Cannot change firmware version ($currentVer -> $targetVer) with -NoBuild set."
        }
        Write-Host "Updating CONFIG_CS_FIRMWARE_VERSION: $currentVer -> $targetVer" -ForegroundColor Yellow
        Set-FirmwareVersion $SdkConfigPath $targetVer
        Set-FirmwareVersion $SdkDefaultsPath $targetVer
    } elseif ($currentVer) {
        Write-Host "Firmware version: $currentVer" -ForegroundColor Cyan
    }

    # 3b. Automatically rotate per-release CONFIG_CS_BUILD_SECRET in sdkconfig (never sdkconfig.defaults)
    if (-not $NoBuild -and -not $NoRotateSecret -and -not $Check) {
        $rng = [System.Security.Cryptography.RandomNumberGenerator]::Create()
        $bytes = New-Object byte[] 16
        try {
            $rng.GetBytes($bytes)
        } finally {
            $rng.Dispose()
        }
        $newSecret = ($bytes | ForEach-Object { $_.ToString("x2") }) -join ""
        Set-BuildSecret $SdkConfigPath $newSecret
        Write-Host "Rotated CONFIG_CS_BUILD_SECRET ($($newSecret.Substring(0,6))...)" -ForegroundColor Yellow
    }

    # 4. Resolve admin token (prompt securely if missing and not running a dry-run)
    $resolvedToken = if ($Token) { $Token.Trim() } elseif ($env:CS_OTA_ADMIN_TOKEN) { $env:CS_OTA_ADMIN_TOKEN.Trim() } else { "" }
    if (-not $resolvedToken -and -not $Check) {
        $sec = Read-Host "Enter Clean Slate OTA Admin Token (X-Admin-Token)" -AsSecureString
        $bstr = [Runtime.InteropServices.Marshal]::SecureStringToBSTR($sec)
        try {
            $resolvedToken = [Runtime.InteropServices.Marshal]::PtrToStringAuto($bstr).Trim()
        } finally {
            [Runtime.InteropServices.Marshal]::ZeroFreeBSTR($bstr)
        }
        if (-not $resolvedToken) {
            throw "Admin token is required to push firmware (or pass -Check for a dry-run)."
        }
    }

    # 5. Invoke idf.py push
    $idfArgs = @("push")
    if ($Url)            { $idfArgs += @("--url", $Url) }
    if ($resolvedToken)  { $idfArgs += @("--token", $resolvedToken) }
    if ($Notes)          { $idfArgs += @("--notes", $Notes) }
    if ($AllowDowngrade) { $idfArgs += "--allow-downgrade" }
    if ($StageOnly)      { $idfArgs += "--stage-only" }
    if ($TargetDevice)   { $idfArgs += @("--target-device", $TargetDevice) }
    if ($NoBuild)        { $idfArgs += "--no-build" }
    if ($Check)          { $idfArgs += "--check" }

    Write-Host ("Running: idf.py " + (($idfArgs | ForEach-Object { if ($_ -eq $resolvedToken -and $resolvedToken) { "***" } else { $_ } }) -join " ")) -ForegroundColor Cyan
    & idf.py @idfArgs
    if ($LASTEXITCODE -ne 0) {
        throw "idf.py push failed with exit code $LASTEXITCODE"
    }
}
finally {
    Pop-Location
}
