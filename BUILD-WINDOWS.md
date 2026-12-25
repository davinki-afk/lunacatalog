# Build LunaCatalog and its libraries on Windows

Use a Windows host. Build the client from PowerShell with standalone WinLibs. To build the network libraries from source, use Visual Studio Build Tools and CMake in an **x86 Native Tools Command Prompt**.

| Dependency | Where it comes from |
| --- | --- |
| SQLite, MD4C, miniz | Sources are in `third_party/`. The client Makefile compiles them and links them into the EXE. |
| nlohmann/json | Included as a header in `third_party/`. |
| Win32 libraries | Import libraries come with the MinGW-w64 compiler. Windows supplies the system DLLs. |
| libcurl with OpenSSL | The client compiles against the curl headers and loads a separate 32-bit `libcurl.dll` at runtime. Use the release DLL for XP or build one for current Windows using the steps below. |
| zlib | Optional compression support in libcurl. The XP release includes it. The example below builds it into libcurl. |

## One-command build for current Windows

Install **Visual Studio 2022 Build Tools** with the Desktop development with C++ workload and a Windows SDK, [CMake 3.24 or newer](https://cmake.org/download/), [Strawberry Perl](https://strawberryperl.com/), and [standalone WinLibs Win32 (i686), MSVCRT](https://winlibs.com/). Ensure CMake and Perl are on `PATH`. Open **x86 Native Tools Command Prompt for VS 2022**, then start PowerShell by typing `powershell -NoProfile`. From the repository directory, run:

```powershell
.\scripts\build-windows.ps1 -ToolchainBin 'C:\Tools\winlibs\mingw32\bin'
.\bin\windows-native\LunaCatalog.exe
```

The [full build script](scripts/build-windows.ps1) uses the [bundled curl source archive](third_party/curl/curl-8.20.0.tar.xz) and downloads pinned OpenSSL and zlib source archives on first run. It verifies all three SHA-256 hashes, builds the libraries and client, then stages the EXE, DLLs, and licenses in `bin\windows-native`. Cached downloads and intermediate builds are in `obj\windows-dependencies`. The output is for current 32-bit Windows targets. For XP, use the client-only build below with the DLL from the LunaCatalog XP release.

## Build the client

1. Download standalone [WinLibs Win32 (i686), MSVCRT](https://winlibs.com/). Extract it so the tools are under `C:\Tools\winlibs\mingw32\bin`, or substitute your own directory.
2. Extract the bundled curl source to obtain the headers. For example, from the project directory run `tar.exe -xf .\third_party\curl\curl-8.20.0.tar.xz -C C:\src`.
3. In PowerShell, open the repository and run the [build script](scripts/build-windows-client.ps1).

   ```powershell
   Set-Location 'C:\src\lunacatalog'
   .\scripts\build-windows-client.ps1 -ToolchainBin 'C:\Tools\winlibs\mingw32\bin' -CurlInclude 'C:\src\curl-8.20.0\include'
   ```

The script compiles the vendored libraries and the Windows resources and writes `bin\LunaCatalog.exe`. Pass `-CurlDll 'C:\path\to\libcurl.dll'` to copy a runtime DLL alongside the EXE in the same step. For XP testing, use the x86 DLL from the LunaCatalog XP release and verify the resulting EXE on XP SP3. If your toolchain needs explicit selection of system MSVCRT and supplies `libmsvcrt-os.a`, pass `-SystemMsvcrt`.

## Rebuild the help files

The client build copies the bundled CHM files for all five interface languages from `help/` to `bin/`. After editing the HTML topics or contents, use Python 3 and the Free Pascal CHM compiler (`chmcmd`) to regenerate them:

```powershell
python scripts/build-help.py
```

Run the client build again to copy the rebuilt help files alongside the executable.

## Build libcurl, OpenSSL, and zlib for current Windows

This recipe targets **current Windows x86**. The official XP release uses a patched dependency stack. See the [XP compatibility section](README.md#libcurl-and-windows-xp-compatibility) for the release DLL, versions, and patch provenance.

Install Visual Studio 2022 Build Tools with **Desktop development with C++**, a Windows SDK, [CMake 3.24 or later](https://cmake.org/download/), and [Strawberry Perl](https://strawberryperl.com/). Extract the [OpenSSL](https://openssl-library.org/source/), [zlib](https://zlib.net/), and [curl](https://curl.se/download.html) source archives. Use x86 for all three builds. The commands below assume OpenSSL 3.5.6, zlib 1.3.1, and curl 8.20.0, with sources and build outputs under `C:\src` and install prefixes under `C:\deps`.

1. In **x86 Native Tools Command Prompt for VS 2022**, build OpenSSL with the DLLs enabled. `no-asm` lets you build without NASM. [OpenSSL Windows build notes](https://github.com/openssl/openssl/blob/openssl-3.5.6/NOTES-WINDOWS.md)

   ```bat
   cd /d C:\src\openssl-3.5.6
   perl Configure VC-WIN32 shared no-asm --prefix=C:\deps\openssl-x86 --openssldir=C:\deps\openssl-x86\ssl
   nmake
   nmake install_sw
   ```

2. Build and install zlib.

   ```bat
   cmake -S C:\src\zlib-1.3.1 -B C:\src\build-zlib-x86 -G "Visual Studio 17 2022" -A Win32 -DCMAKE_INSTALL_PREFIX=C:/deps/zlib-x86
   cmake --build C:\src\build-zlib-x86 --config Release
   cmake --install C:\src\build-zlib-x86 --config Release
   ```

3. Build the libcurl DLL against OpenSSL and static zlib. The `^` at the end of each continued line is Command Prompt syntax. [curl CMake build reference](https://github.com/curl/curl/blob/curl-8_20_0/docs/INSTALL-CMAKE.md)

   ```bat
   cmake -S C:\src\curl-8.20.0 -B C:\src\build-curl-x86 -G "Visual Studio 17 2022" -A Win32 ^
     -DCMAKE_INSTALL_PREFIX=C:/deps/curl-x86 ^
     -DBUILD_SHARED_LIBS=ON -DBUILD_STATIC_LIBS=OFF -DBUILD_CURL_EXE=OFF -DBUILD_TESTING=OFF ^
     -DCURL_USE_OPENSSL=ON -DCURL_USE_SCHANNEL=OFF -DOPENSSL_ROOT_DIR=C:/deps/openssl-x86 ^
     -DCURL_ZLIB=ON -DZLIB_ROOT=C:/deps/zlib-x86 -DZLIB_USE_STATIC_LIBS=ON ^
     -DZLIB_LIBRARY_RELEASE=C:/deps/zlib-x86/lib/zlibstatic.lib -DLIBCURL_OUTPUT_NAME=libcurl ^
     -DCURL_USE_LIBPSL=OFF -DCURL_BROTLI=OFF -DCURL_ZSTD=OFF
   cmake --build C:\src\build-curl-x86 --config Release
   cmake --install C:\src\build-curl-x86 --config Release
   ```

4. In PowerShell, stage the DLLs beside the client. This build uses shared OpenSSL, so both OpenSSL DLLs are needed at runtime.

   ```powershell
   Set-Location 'C:\src\lunacatalog'
   .\scripts\build-windows-client.ps1 -ToolchainBin 'C:\Tools\winlibs\mingw32\bin' -CurlInclude 'C:\deps\curl-x86\include' -CurlDll 'C:\deps\curl-x86\bin\libcurl.dll'
   Copy-Item 'C:\deps\openssl-x86\bin\libssl-*.dll', 'C:\deps\openssl-x86\bin\libcrypto-*.dll' .\bin\
   .\bin\LunaCatalog.exe
   ```

Use a clean runtime folder if testing this DLL alongside a previous release. Run `dumpbin /dependents bin\libcurl.dll` from the developer prompt to confirm the imported DLL names. On a clean current Windows machine, the MSVC-built DLLs may require the x86 Visual C++ Redistributable. Test a live HTTPS catalog request once the client opens.
