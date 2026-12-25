param(
    [Parameter(Mandatory = $true)][string]$ToolchainBin,
    [ValidateRange(1, 128)][int]$Jobs = 4,
    [switch]$SystemMsvcrt
)

$ErrorActionPreference = 'Stop'
if ($env:VSCMD_ARG_TGT_ARCH -ne 'x86') {
    throw 'Start PowerShell from the x86 Native Tools Command Prompt for VS 2022.'
}
foreach ($tool in @('cmake.exe', 'nmake.exe', 'perl.exe', 'tar.exe')) {
    Get-Command $tool -CommandType Application -ErrorAction Stop | Out-Null
}

function Invoke-BuildTool {
    param([string]$Tool, [string[]]$Arguments)
    & $Tool @Arguments
    if ($LASTEXITCODE -ne 0) { throw "$Tool failed with exit code $LASTEXITCODE." }
}

function Assert-ArchiveHash {
    param([string]$Path, [string]$Sha256)
    if ((Get-FileHash -LiteralPath $Path -Algorithm SHA256).Hash -ne $Sha256) {
        throw "SHA-256 mismatch: $Path"
    }
}

function Get-SourceArchive {
    param([string]$Name, [string]$Url, [string]$Sha256)
    $archive = Join-Path $cache $Name
    if (-not (Test-Path -LiteralPath $archive)) {
        $partial = "$archive.partial"
        Invoke-WebRequest -UseBasicParsing -Uri $Url -OutFile $partial
        Assert-ArchiveHash -Path $partial -Sha256 $Sha256
        Move-Item -LiteralPath $partial -Destination $archive
    }
    Assert-ArchiveHash -Path $archive -Sha256 $Sha256
    return $archive
}

$root = Split-Path -Parent $PSScriptRoot
$toolchain = (Resolve-Path -LiteralPath $ToolchainBin).ProviderPath
$cache = Join-Path $root 'obj\windows-dependencies\downloads'
$work = Join-Path $root ('obj\windows-dependencies\build-' + [guid]::NewGuid().ToString('N'))
$runtime = Join-Path $root 'bin\windows-native'
New-Item -ItemType Directory -Force -Path $cache, $work, $runtime | Out-Null

$curlArchive = Join-Path $root 'third_party\curl\curl-8.20.0.tar.xz'
Assert-ArchiveHash -Path $curlArchive -Sha256 '63fe2dc148ba0ceae89922ef838f7e5c946272c2e78b7c59fab4b79d3ce2b896'
$opensslArchive = Get-SourceArchive -Name 'openssl-3.5.6.tar.gz' `
    -Url 'https://github.com/openssl/openssl/releases/download/openssl-3.5.6/openssl-3.5.6.tar.gz' `
    -Sha256 'deae7c80cba99c4b4f940ecadb3c3338b13cb77418409238e57d7f31f2a3b736'
$zlibArchive = Get-SourceArchive -Name 'zlib-1.3.1.tar.gz' `
    -Url 'https://zlib.net/fossils/zlib-1.3.1.tar.gz' `
    -Sha256 '9a93b2b7dfdac77ceba5a558a580e74667dd6fede4585b91eefb60f03b72df23'

foreach ($archive in @($curlArchive, $opensslArchive, $zlibArchive)) {
    Invoke-BuildTool tar.exe @('-xf', $archive, '-C', $work)
}

$opensslSource = Join-Path $work 'openssl-3.5.6'
$zlibSource = Join-Path $work 'zlib-1.3.1'
$curlSource = Join-Path $work 'curl-8.20.0'
$opensslPrefix = Join-Path $work 'openssl-install'
$zlibPrefix = Join-Path $work 'zlib-install'
$curlPrefix = Join-Path $work 'curl-install'
$zlibBuild = Join-Path $work 'zlib-build'
$curlBuild = Join-Path $work 'curl-build'
$generator = @('-G', 'Visual Studio 17 2022', '-A', 'Win32')

Push-Location -LiteralPath $opensslSource
try {
    Invoke-BuildTool perl.exe @('Configure', 'VC-WIN32', 'shared', 'no-asm', "--prefix=$opensslPrefix", "--openssldir=$opensslPrefix\ssl")
    Invoke-BuildTool nmake.exe @()
    Invoke-BuildTool nmake.exe @('install_sw')
}
finally {
    Pop-Location
}

Invoke-BuildTool cmake.exe (@('-S', $zlibSource, '-B', $zlibBuild, "-DCMAKE_INSTALL_PREFIX=$zlibPrefix") + $generator)
Invoke-BuildTool cmake.exe @('--build', $zlibBuild, '--config', 'Release', '--parallel', $Jobs)
Invoke-BuildTool cmake.exe @('--install', $zlibBuild, '--config', 'Release')

$curlOptions = @(
    "-DCMAKE_INSTALL_PREFIX=$curlPrefix", '-DBUILD_SHARED_LIBS=ON', '-DBUILD_STATIC_LIBS=OFF',
    '-DBUILD_CURL_EXE=OFF', '-DBUILD_TESTING=OFF',
    '-DCURL_USE_OPENSSL=ON', '-DCURL_USE_SCHANNEL=OFF', "-DOPENSSL_ROOT_DIR=$opensslPrefix",
    '-DCURL_ZLIB=ON', "-DZLIB_ROOT=$zlibPrefix", '-DZLIB_USE_STATIC_LIBS=ON',
    "-DZLIB_LIBRARY_RELEASE=$zlibPrefix/lib/zlibstatic.lib", '-DLIBCURL_OUTPUT_NAME=libcurl',
    '-DCURL_USE_LIBPSL=OFF', '-DCURL_BROTLI=OFF', '-DCURL_ZSTD=OFF'
)
Invoke-BuildTool cmake.exe (@('-S', $curlSource, '-B', $curlBuild) + $generator + $curlOptions)
Invoke-BuildTool cmake.exe @('--build', $curlBuild, '--config', 'Release', '--parallel', $Jobs)
Invoke-BuildTool cmake.exe @('--install', $curlBuild, '--config', 'Release')

$curlDll = Join-Path $curlPrefix 'bin\libcurl.dll'
$sslBin = Join-Path $opensslPrefix 'bin'
$sslDll = Get-ChildItem -LiteralPath $sslBin -Filter 'libssl-*.dll' -File | Select-Object -First 1
$cryptoDll = Get-ChildItem -LiteralPath $sslBin -Filter 'libcrypto-*.dll' -File | Select-Object -First 1
if (-not (Test-Path -LiteralPath $curlDll -PathType Leaf) -or -not $sslDll -or -not $cryptoDll) {
    throw 'The dependency build did not install libcurl and both OpenSSL DLLs.'
}

& (Join-Path $PSScriptRoot 'build-windows-client.ps1') -ToolchainBin $toolchain `
    -CurlInclude (Join-Path $curlPrefix 'include') -Jobs $Jobs -SystemMsvcrt:$SystemMsvcrt
Copy-Item -LiteralPath @((Join-Path $root 'bin\LunaCatalog.exe'), $curlDll, $sslDll.FullName, $cryptoDll.FullName) -Destination $runtime -Force
$helpFiles = 'ru', 'en', 'uk', 'be', 'kk' | ForEach-Object { Join-Path $root "bin\LunaCatalog-$_.chm" }
Copy-Item -LiteralPath $helpFiles -Destination $runtime -Force
$legal = Join-Path $runtime 'legal'
New-Item -ItemType Directory -Force -Path $legal | Out-Null
Copy-Item -LiteralPath (Join-Path $curlSource 'COPYING') -Destination (Join-Path $legal 'curl.COPYING.txt') -Force
Copy-Item -LiteralPath (Join-Path $opensslSource 'LICENSE.txt') -Destination (Join-Path $legal 'openssl.LICENSE.txt') -Force
Copy-Item -LiteralPath (Join-Path $zlibSource 'LICENSE') -Destination (Join-Path $legal 'zlib.LICENSE.txt') -Force
Copy-Item -LiteralPath @(
    (Join-Path $root 'third_party\md4c.LICENSE.md'),
    (Join-Path $root 'third_party\nlohmann-json.LICENSE')
) -Destination $legal -Force
Copy-Item -LiteralPath (Join-Path $root 'third_party\miniz\LICENSE') -Destination (Join-Path $legal 'miniz.LICENSE') -Force
Write-Output (Join-Path $runtime 'LunaCatalog.exe')
