param(
    [Parameter(Mandatory = $true)][string]$ToolchainBin,
    [Parameter(Mandatory = $true)][string]$CurlInclude,
    [string]$CurlDll,
    [ValidateRange(1, 128)][int]$Jobs = 4,
    [switch]$SystemMsvcrt
)

$ErrorActionPreference = 'Stop'
$toolchain = (Resolve-Path -LiteralPath $ToolchainBin).ProviderPath
$headers = (Resolve-Path -LiteralPath $CurlInclude).ProviderPath
$dll = if ($CurlDll) { (Resolve-Path -LiteralPath $CurlDll).ProviderPath }
$root = Split-Path -Parent $PSScriptRoot

if (-not (Test-Path -LiteralPath (Join-Path $headers 'curl\curl.h') -PathType Leaf)) {
    throw 'CurlInclude must be the directory containing curl\curl.h.'
}

$compiler = Join-Path $toolchain 'i686-w64-mingw32-g++.exe'
$make = Join-Path $toolchain 'mingw32-make.exe'
$windres = Join-Path $toolchain 'windres.exe'
foreach ($tool in @($compiler, $make, $windres)) {
    if (-not (Test-Path -LiteralPath $tool -PathType Leaf)) { throw "Tool missing: $tool" }
}

$previousPath = $env:Path
Push-Location -LiteralPath $root
try {
    $env:Path = "$toolchain;$previousPath"
    $target = & $compiler -dumpmachine
    if ($LASTEXITCODE -ne 0 -or $target -ne 'i686-w64-mingw32') {
        throw 'An i686-w64-mingw32 toolchain is required.'
    }

    New-Item -ItemType Directory -Force -Path obj, bin | Out-Null
    $makeArgs = @("-j$Jobs", 'WINDRES=windres.exe', "CURL_INCLUDE=$($headers.Replace('\', '/'))")
    if ($SystemMsvcrt) { $makeArgs += 'ARCH_MSVCRT=1' }
    # Mark translation units out of date without invoking the Makefile's Unix clean recipe.
    $sources = Get-ChildItem -LiteralPath src -Filter '*.cpp' | ForEach-Object { "src/$($_.Name)" }
    $sources += @('third_party/miniz/miniz.c', 'third_party/md4c.c', 'third_party/sqlite3.c', 'res/lunacatalog.rc')
    foreach ($source in $sources) { $makeArgs += @('-W', $source) }
    & $make @makeArgs
    if ($LASTEXITCODE -ne 0) { throw "LunaCatalog build failed with exit code $LASTEXITCODE." }

    if ($dll) {
        $destination = Join-Path $root 'bin\libcurl.dll'
        if ($dll -ne $destination) { Copy-Item -LiteralPath $dll -Destination $destination -Force }
    }
    Write-Output (Join-Path $root 'bin\LunaCatalog.exe')
}
finally {
    Pop-Location
    $env:Path = $previousPath
}
