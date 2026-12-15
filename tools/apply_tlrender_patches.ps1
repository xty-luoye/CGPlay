param(
    [string]$TlRenderSourceDir = ""
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
if ([string]::IsNullOrWhiteSpace($TlRenderSourceDir)) {
    if (-not [string]::IsNullOrWhiteSpace($env:TLRENDER_SOURCE_DIR)) {
        $TlRenderSourceDir = $env:TLRENDER_SOURCE_DIR
    } else {
        $TlRenderSourceDir = "E:\rj\CGV\tlRender-main"
    }
}
$source = [IO.Path]::GetFullPath($TlRenderSourceDir)
if (-not (Test-Path -LiteralPath (Join-Path $source "CMakeLists.txt"))) {
    throw "tlRender source was not found: $source"
}

$patches = @(
    (Join-Path $root "cmake\patches\tlrender_vp_slice_threading.patch"),
    (Join-Path $root "cmake\patches\tlrender_ffmpeg_common_extensions.patch"),
    (Join-Path $root "cmake\patches\tlrender_ivf_fit.patch"),
    (Join-Path $root "cmake\patches\tlrender_high_rate_preroll.patch"),
    (Join-Path $root "cmake\patches\tlrender_forward_start.patch"),
    (Join-Path $root "cmake\patches\tlrender_long_playback.patch")
)

# The 0.27.1 fork uses a different IO layout from the legacy SDK.
$versionHeader = Join-Path $source "lib/tlRender/Core/Version.h"
if (Test-Path -LiteralPath $versionHeader) {
    $versionText = Get-Content -LiteralPath $versionHeader -Raw
    if ($versionText -match 'TLRENDER_VERSION_MAJOR\s+0\b' -and
        $versionText -match 'TLRENDER_VERSION_MINOR\s+27\b' -and
        $versionText -match 'TLRENDER_VERSION_PATCH\s+1\b') {
        $patches = @((Join-Path $root "cmake/patches/tlrender_seek_skip_download.patch"))
    }
}

function Invoke-GitApply([string[]]$Arguments) {
    $process = Start-Process -FilePath "git.exe" -ArgumentList $Arguments -Wait -PassThru -WindowStyle Hidden
    return [int]$process.ExitCode
}

Push-Location $source
try {
    foreach ($patch in $patches) {
        $checkCode = Invoke-GitApply @("apply", "--check", "--unsafe-paths", $patch)
        if ($checkCode -eq 0) {
            $applyCode = Invoke-GitApply @("apply", "--unsafe-paths", $patch)
            if ($applyCode -ne 0) { throw "Could not apply patch: $patch" }
            Write-Host "Applied tlRender patch: $([IO.Path]::GetFileName($patch))"
            continue
        }

        $reverseCode = Invoke-GitApply @("apply", "--reverse", "--check", "--unsafe-paths", $patch)
        if ($reverseCode -ne 0) {
            # Existing folder builds may already carry the original 8K preroll patch.
            if ([IO.Path]::GetFileName($patch) -eq "tlrender_high_rate_preroll.patch") {
                $upgrade = Join-Path $root "cmake\patches\tlrender_high_rate_preroll_upgrade.patch"
                if ((Invoke-GitApply @("apply", "--check", "--unsafe-paths", $upgrade)) -eq 0) {
                    if ((Invoke-GitApply @("apply", "--unsafe-paths", $upgrade)) -ne 0) {
                        throw "Could not upgrade the tlRender preroll patch."
                    }
                    Write-Host "Upgraded tlRender preroll patch."
                    continue
                }
            }
            throw "tlRender source does not match patch baseline: $patch"
        }
        Write-Host "tlRender patch already applied: $([IO.Path]::GetFileName($patch))"
    }
} finally {
    Pop-Location
}
