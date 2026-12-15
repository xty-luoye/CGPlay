param(
    [Parameter(Mandatory=$true)][string]$BuildDir,
    [switch]$Rebuild
)
$ErrorActionPreference = 'Stop'
function Read-EngineCacheValue([string]$Directory, [string]$Key) {
    $cache = Join-Path $Directory 'CMakeCache.txt'
    $line = Get-Content -LiteralPath $cache | Where-Object { $_ -match "^$Key\:[^=]+=" } | Select-Object -First 1
    if (!$line) { throw "Missing $Key in $cache" }
    return ($line -split '=', 2)[1]
}
$source = [IO.Path]::GetFullPath((Read-EngineCacheValue $BuildDir TLRENDER_SOURCE_DIR))
if ($env:TLRENDER_SOURCE_DIR -and [IO.Path]::GetFullPath($env:TLRENDER_SOURCE_DIR) -ne $source) {
    throw 'TLRENDER_SOURCE_DIR does not match the configured release tree.'
}
$header = Join-Path $source 'lib/tlRender/Core/Version.h'
if (!(Test-Path -LiteralPath (Join-Path $source 'CMakeLists.txt'))) { throw "Invalid engine source $source" }
Write-Host "Configured engine source $source"
if (!(Test-Path -LiteralPath $header)) { Write-Host 'Legacy engine layout'; return }
$version = Get-Content -LiteralPath $header -Raw
if ($version -notmatch 'TLRENDER_VERSION_MAJOR\s+0\b' -or
    $version -notmatch 'TLRENDER_VERSION_MINOR\s+27\b' -or
    $version -notmatch 'TLRENDER_VERSION_PATCH\s+1\b') { Write-Host 'Legacy patch set'; return }
$build = Read-EngineCacheValue $BuildDir TLRENDER_BUILD_DIR
$engineHome = [IO.Path]::GetFullPath((Read-EngineCacheValue $build CMAKE_HOME_DIRECTORY))
if ($engineHome -ne $source) { throw "tlIO is built from $engineHome instead of $source" }
if ($Rebuild) {
    $patch = Join-Path $PSScriptRoot '../cmake/patches/tlrender_seek_skip_download.patch'
    & git -C $source apply --reverse --check $patch
    if ($LASTEXITCODE) { throw 'Seek patch is absent from the configured source' }
    & cmake --build $build --config Release --target tlIO
    if ($LASTEXITCODE) { throw 'tlIO rebuild failed' }
    $library = Get-Item -LiteralPath (Join-Path $build 'lib/tlRender/IO/Release/tlIO.lib')
    $decoder = Get-Item -LiteralPath (Join-Path $source 'lib/tlRender/IO/FFmpegReadVideo.cpp')
    if ($library.LastWriteTimeUtc -lt $decoder.LastWriteTimeUtc) { throw 'tlIO.lib is stale' }
    Get-FileHash -LiteralPath $library.FullName
}
