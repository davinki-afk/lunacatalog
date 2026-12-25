# LunaCatalog 1.6

LunaCatalog is a native desktop client for [LunaStore](https://lunastore.app/). It targets **Windows XP SP3 (32-bit x86)** and lets you browse the catalog, read reviews, choose compatible releases, and manage downloads from one window.

[Русская версия](README.ru.md)

## Credits

- Creator and icon design — **Nordy**
- Assistance with icon adaptation — **Daniel Myslivets**
- Created with the assistance of **GPT-6.2 Sol**

## Run LunaCatalog

Extract the complete portable ZIP to a folder and run `LunaCatalog.exe`. Keep the supplied **32-bit `libcurl.dll`** next to the executable. For a regular installation, use the Windows installer built from the included Inno Setup script.

Open **Help → Help contents** or press **F1** for the built-in Windows HTML Help guide. Keep the five `LunaCatalog-*.chm` help files next to the executable. Help opens in the active interface language.

HTTPS uses the supplied `cacert.pem`, a [Mozilla public root CA bundle from curl](https://curl.se/docs/caextract.html), together with the Windows certificate stores by default. This also covers HTTPS resources referenced by an HTTP API. In Settings → Server, clear the Windows trusted roots option to use the supplied bundle alone or select your own PEM file. HTTPS checks the certificate chain and hostname. The computer needs a correct date and time. The client loads libcurl directly. Private or internal CA certificates must be provided separately.

## Features

| Area | What you can do |
| --- | --- |
| Browse and search | Explore the home page, editor's picks, featured apps, and categories. Search by app name, filter by platform, and choose between Icons, List, Details, Details with larger icons, Explorer tiles, and LunaStore cards. |
| App pages | See screenshots, formatted descriptions, requirements, badges, ratings, reviews, and publisher profiles. Preview add-ons, open their full catalog in the selected view, or return from an add-on to its parent application. Open the developer's website or copy the app link from the context menu. |
| Releases and downloads | See each distribution’s version, platforms, language, LunaStore ID and release date, then read its release notes. Start a download immediately or add it to a persistent queue. Pause, resume, cancel, retry, and open the download folder from the Downloads page. |
| Handling downloaded files | Save files, open their folder, or follow the distribution type supplied by LunaStore. Executables and installers can run in sequence while later files download. For ZIP distributions with a configured entry point, LunaCatalog extracts the archive into a separate folder and launches that entry. A paused download resumes when the server accepts the saved range, otherwise it restarts. |
| Account and reviews | Sign in with your LunaStore account, including a six-digit authenticator code when required. Set a star rating, write or update a review, and delete your own review directly from the app page. Sign-in survives restarts through a refresh token protected by Windows DPAPI for the current user. Signing out clears the stored token. |
| Profiles and collections | Open publisher and reviewer profiles to see their avatar, bio, contacts, recent published apps, and public collections. **My collections** includes your private collections. Collection pages show creation and update dates and use your selected catalog view for their apps. The Notifications shortcut opens your inbox inside the client. |
| Settings and offline browsing | Choose English, Russian, Ukrainian, Belarusian or Kazakh for the interface, select the catalog language separately, and pick a Windows XP or LunaStore loading indicator in General settings. Browse cached categories and app lists while offline. Configure cache retention and the download folder. The Server tab accepts a compatible HTTP or HTTPS instance, provides HTTP and SOCKS5 proxy settings, and can check API health using the selected certificates. HTTP sends data, including account credentials, without transport encryption. Server changes take effect after restart. |

Use **Settings → Updates** to choose LunaStore or GitHub and enable startup checks. **Tools → Check for updates** starts a manual check. When you accept an update, the client downloads the installer, verifies it, and closes to let the installer run.

## Automated releases on GitHub

The [release workflow](.github/workflows/release.yml) builds the x86 client, recompiles all five CHM help files, downloads and verifies the current Mozilla CA bundle, creates both ZIP archives and compiles the installer with Inno Setup 5.6.1 Unicode. It uses the repository's existing [XP libcurl runtime](third_party/curl/xp-runtime-8.20.0.zip), including its license notices and compatibility patches.

Open **Actions → Build LunaCatalog release → Run workflow**, select the branch to build, and enter the desired version in `release_tag` (for example, `1.6` or `v1.6`). The workflow sets the version in the EXE, application manifest and installer, and publishes both ZIP archives and the installer. Versions may contain one to four numeric components (0–65535 each). The tag uses exactly the entered value. If it does not exist, GitHub creates it at the commit that was built. If the release already exists, its build files are updated using the selected branch. Leaving `release_tag` empty builds the source version and saves artifacts only.

Publishing a release with a numeric tag in the GitHub interface also starts a build from that tag’s commit, using its version. The build triggers are manual dispatch and release publication.

To create the two archives locally, build the executable and CHM files, place a current `cacert.pem` in `bin/`, then run `python3 scripts/package-release.py`. The script stages the bundled XP libcurl runtime and generates the portable ZIP and installer kit.

## Build directly on Windows

For a single PowerShell command that builds the client, libcurl, OpenSSL, and zlib, see [Build LunaCatalog and its libraries on Windows](BUILD-WINDOWS.md).

Use Windows PowerShell or a PowerShell tab in Windows Terminal. The build runs native Windows compiler executables from the standalone [WinLibs MinGW-w64 distribution](https://winlibs.com/).

1. Download a **Win32 (i686), MSVCRT** archive from WinLibs, such as the GCC 14.2.0 MSVCRT release. Extract it to a folder such as `C:\Tools\winlibs`. Locate its `mingw32\bin` directory, which contains `i686-w64-mingw32-g++.exe`, `windres.exe`, and `mingw32-make.exe`.
2. Unpack the [bundled curl source archive](third_party/curl/curl-8.20.0.tar.xz) for the release DLL. [curl license](third_party/curl/COPYING). The resulting `include` folder must contain `curl\curl.h`.
3. In PowerShell, run the following from the project directory. Replace the example paths with your own.

   ```powershell
   Set-Location 'C:\src\lunacatalog'
   $env:Path = 'C:\Tools\winlibs\mingw32\bin;' + $env:Path
   $curlInclude = 'C:/src/curl-8.20.0/include'

   i686-w64-mingw32-g++.exe -dumpmachine
   New-Item -ItemType Directory -Force -Path obj, bin | Out-Null
   mingw32-make.exe -j4 WINDRES=windres "CURL_INCLUDE=$curlInclude"
   ```

   The compiler should report `i686-w64-mingw32`. PowerShell creates the output directories ahead of time so the build can use the native Windows Make executable. For a clean rebuild after changing the toolchain or curl headers, delete the generated `obj` directory and rerun the commands.

4. Place the XP-compatible `libcurl.dll` next to the newly built EXE. For example, copy it from an extracted LunaCatalog XP release.

   ```powershell
   Copy-Item 'C:\Downloads\LunaCatalog-XP-x86\libcurl.dll' '.\bin\libcurl.dll'
   .\bin\LunaCatalog.exe
   ```

The same `bin\LunaCatalog.exe` and DLL can be staged for the [Windows installer](#build-the-installer-on-windows). To release for XP, use the [compatibility checks below](#libcurl-and-windows-xp-compatibility).

## Cross-compile on Linux

You need GNU Make and MinGW-w64 tools targeting Windows x86 with MSVCRT. On Debian or Ubuntu, install them with:

```bash
sudo apt install make gcc-mingw-w64-i686 g++-mingw-w64-i686 binutils-mingw-w64-i686
```

From the project directory, point the build at the `include` directory in the unpacked curl source tree:

```bash
make -j4 CURL_INCLUDE=/path/to/curl-8.20.0/include
```

For the Arch Linux MinGW-w64 toolchain, select system MSVCRT with the Makefile's `ARCH_MSVCRT` option:

```bash
make -j4 ARCH_MSVCRT=1 CURL_INCLUDE=/path/to/curl-8.20.0/include
```

Both commands build `bin/LunaCatalog.exe`. Copy the matching Windows x86 DLL beside it before running or packaging the client. The default compiler prefix is `i686-w64-mingw32-`, and the default curl include path is `third_party/curl/include`. This path must contain `curl/curl.h`. On Linux, run `make clean` before rebuilding with a different compiler, CRT, or curl header set.

### libcurl and Windows XP compatibility

The application Makefile compiles against the curl headers and dynamically loads `libcurl.dll` from the executable directory. It does not build the DLL or require a curl import library. The runtime checks for **libcurl 8.6 or newer with OpenSSL**. Use an x86 build that supports XP SP3 and native Windows CA lookup with the OpenSSL backend. The LunaCatalog XP release uses libcurl 8.20.0 with OpenSSL 3.5.6 and zlib 1.3.1 linked into the DLL. Its `legal/` and `patch/` folders record the bundled components and [XP compatibility patches](https://github.com/lordmulder/cURL-build-win32).

When preparing an XP release, inspect the imports of **both** binaries and run the packaged client on Windows XP SP3. Check startup and a live HTTPS catalog request. A DLL compiled for newer Windows releases can fail to load even when the executable itself targets XP.

### Build the installer on Windows

Use **Inno Setup 5.6.1 Unicode**, the version expected by [LunaCatalog.iss](installer/LunaCatalog.iss). Extract the installer kit, or stage the following under `bin/installer-files/` in the source tree:

- The freshly built `LunaCatalog.exe`, the matching `libcurl.dll`, `cacert.pem`, the five `LunaCatalog-*.chm` files from `bin/`, and `README.md` and `README.ru.md`.
- The `legal/` and `patch/` directories from the matching release payload.

Open `installer\LunaCatalog.iss` in the Inno Setup compiler, or run this from the project directory with `ISCC.exe` on your `PATH`:

```bat
ISCC.exe installer\LunaCatalog.iss
```

The output is `bin\LunaCatalog-XP-x86-Setup.exe`. Setup requires administrator rights, installs to Program Files by default, creates a Start menu shortcut, and offers a desktop shortcut. Uninstalling leaves per-user settings, cache, and downloaded files in place.

## Implementation and resources

| Component | Role |
| --- | --- |
| C++14, Win32, Common Controls 6 | Native Unicode windows, dialogs, tree and list controls. GDI draws the custom buffered panels, and GDI+ decodes catalog images. See [the Windows manifest](res/lunacatalog.manifest). |
| LunaStore API v3 and libcurl | The default API is `https://api.lunastore.app/v3/`. Related catalog data can be loaded together through the batch API. Images and distributions are fetched from the URLs supplied by the store. [LunaStore API documentation](https://docs.lunastore.app/en/api/v3/) |
| SQLite 3.50.4 | Compiled from the vendored amalgamation. Stores catalog data, cached media, and download history and queue entries under `%LOCALAPPDATA%\LunaCatalog`. Catalog lists are separated by language, and alternate instances use separate cache namespaces. |
| nlohmann/json 3.12.0, MD4C, and miniz | Vendored JSON parser, Markdown parser for formatted descriptions, and ZIP reader for distributions. See [third_party](third_party/). |
| Windows shell and theme assets | The Explorer-style sidebar reads the active theme's `ShellStyle.dll` where available and uses UxTheme and system fallbacks. Some toolbar and action art comes from Windows shell resources, including `shell32.dll`. |
| Bundled artwork | [LunaCat.ico](LunaCat.ico) is the app and setup icon. [res/](res/) contains the Home and Downloads toolbar icons, the animated menu indicator, download action icons, search arrows, the rating-star and account sprites, and the resource script. [installer/](installer/) contains the two setup wizard bitmaps. App icons, screenshots, banners, avatars, and collection previews come from the configured LunaStore instance. |

Preserve the vendored license notices and the matching runtime's `legal/` and `patch/` directories when redistributing the release files.
