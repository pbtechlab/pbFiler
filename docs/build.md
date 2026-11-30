# Building and packaging pbFiler

Release builds target Windows 11 x64 (Visual Studio 2022/MSVC v143) and macOS 13+ arm64 (Apple Clang). Both use CMake 3.24 or newer. pbFiler uses C++20; QuickJS-NG is compiled as C11. Python is a runtime-only option and is not required to configure, compile, test, or package pbFiler. Material Icon Theme 5.39.0 and OpenMoji 17.0.0 artwork is excluded from the source tree and application packages. Only catalogs, author notices, and their MIT and CC BY-SA 4.0 licenses are shipped. No npm, Node.js, or network access is required to build. Users explicitly download either library in Tools → Settings → Icon libraries. The installer invokes OS-provided curl and tar (System32 on Windows, /usr/bin on macOS), verifies the pinned upstream npm archive with SHA-512 before extracting artwork, and atomically installs it in the per-user data directory. Cancellation and failures leave the previous installation intact. Both Windows and macOS production download paths are verified against the pinned archives.

## Toolchain

Install:

- Visual Studio 2022 with **Desktop development with C++**, MSVC v143, and a Windows 11 SDK.
- CMake 3.24 or newer. The Visual Studio installer's CMake or a current standalone CMake both work.
- Git and an archive extractor for acquiring the untracked dependencies.

Run commands from an **x64 Native Tools Command Prompt for VS 2022** or a PowerShell session where the MSVC environment is available. The documented generator selects x64 explicitly.

## Pinned dependencies

The release configuration is audited against these exact sources:

| Dependency | Pinned version | License | Upstream source |
| --- | --- | --- | --- |
| Slint C++ SDK | 1.18.1 Windows x64 MSVC / 1.18.1 Darwin arm64 | Slint Royalty-free License 2.0 | [Slint v1.18.1 release](https://github.com/slint-ui/slint/releases/tag/v1.18.1) |
| JSON for Modern C++ | 3.11.3 | MIT | [nlohmann/json v3.11.3](https://github.com/nlohmann/json/releases/tag/v3.11.3) |
| PCRE2 | 10.47 | BSD-3-Clause with PCRE2 exception | [PCRE2 10.47](https://github.com/PCRE2Project/pcre2/releases/tag/pcre2-10.47) |
| Lua | 5.4.8 | MIT | [official Lua 5.4.8 archive](https://www.lua.org/ftp/lua-5.4.8.tar.gz) |
| QuickJS-NG | 0.15.1, commit `fd0a0210b7be00957751871e7e01b8291268fc29` | MIT | [QuickJS-NG v0.15.1](https://github.com/quickjs-ng/quickjs/releases/tag/v0.15.1) |

Selected license texts are tracked under `licenses/` and copied into every runnable/package tree. The Slint SDK's complete generated dependency notice is preserved as `licenses/Slint-THIRDPARTY.md`. Keep each dependency's upstream notice in its checkout as well. The root [third-party notice](../THIRD-PARTY-LICENSES.md) records what is actually linked or loaded.

## Required source layout

`third_party/` is intentionally untracked. Populate it before the first CMake configure:

```text
third_party/
  slint/
    bin/slint-compiler.exe
    include/slint/slint.h
    lib/slint_cpp.dll
    lib/slint_cpp.dll.lib
    lib/cmake/Slint/SlintConfig.cmake
  nlohmann/
    include/nlohmann/json.hpp
  pcre2/
    CMakeLists.txt
    LICENCE.md
    src/pcre2.h.generic
  lua/
    README
    src/lua.h
    src/lapi.c
  quickjs/
    LICENSE
    quickjs.h
    quickjs.c
    dtoa.c
    libregexp.c
    libunicode.c
```

Do not place another directory level between these paths and the extracted contents. In particular, `third_party/pcre2/CMakeLists.txt` and `third_party/lua/src/lua.h` must exist exactly as shown.

### Slint

Download the official **1.18.1 Windows x64 MSVC C++ SDK** from the release page and extract/install the SDK root directly to `third_party/slint`. CMake automatically prepends this local SDK when `third_party/slint/lib/cmake/Slint/SlintConfig.cmake` exists. The release build dynamically links `slint_cpp.dll`; the post-build and install rules copy that DLL beside `pbFiler.exe`.

Confirm the installed version before configuring:

```powershell
Select-String third_party/slint/lib/cmake/Slint/SlintConfigVersion.cmake `
  -Pattern 'set\(PACKAGE_VERSION "1\.18\.1"\)'
```

Windows and macOS require Slint 1.18.1 or newer; the audited SDK is 1.18.1 on both platforms. This avoids the Windows accessibility focus panic during inline rename and the macOS native-menu shutdown crash observed with 1.17.1. Verify the Windows installer `Slint-cpp-1.18.1-win64-MSVC-AMD64.exe` against SHA-256 `eea71789a54982bc1c164d9e1d2c7f00fead1415e9ac396ccb48676f2f66a7a9` before installing it. After changing SDK versions, perform a clean build so generated UI code and C++ headers match the runtime DLL.

### JSON for Modern C++

Extract release 3.11.3 and copy its `single_include/nlohmann` directory to `third_party/nlohmann/include/nlohmann`. The build consumes the single header directly and creates no separate library target. `json.hpp` must define major/minor/patch as 3/11/3.

### PCRE2

Extract the official 10.47 source archive directly into `third_party/pcre2`. Verify `third_party/pcre2/src/config.h.generic` contains `PACKAGE_VERSION "10.47"`.

pbFiler's top-level CMake configures only the static 8-bit library with Unicode enabled. The 16-bit and 32-bit libraries, shared libraries, `pcre2grep`, upstream tests, and JIT are disabled. `PCRE2_MAX_VARLOOKBEHIND` is 255; the rename engine applies the same bound when compiling patterns. Do not silently substitute a system PCRE2 build, because that would change the audited feature and license set.

### Lua

Download the official archive and verify it before extraction. The expected SHA-256 is:

```text
4f18ddae154e793e46eeab727c59ef1c0c0c2b744e7b94219710d76f530629ae
```

For example, after downloading to a temporary location:

```powershell
Get-FileHash .\lua-5.4.8.tar.gz -Algorithm SHA256
```

Extract the archive's contents so that `third_party/lua/src/lua.h` exists. CMake builds the Lua 5.4.8 core and standard libraries as the static `pbfiler_lua` target. It deliberately omits the `lua.c` and `luac.c` command-line programs. Runtime restrictions are installed by pbFiler when the Lua engine first initializes, not by removing source files from this build.

### QuickJS-NG

Clone and detach at the audited 0.15.1 commit:

```powershell
git clone https://github.com/quickjs-ng/quickjs.git third_party/quickjs
git -C third_party/quickjs checkout --detach fd0a0210b7be00957751871e7e01b8291268fc29
git -C third_party/quickjs rev-parse HEAD
```

CMake builds only `quickjs.c`, `dtoa.c`, `libregexp.c`, and `libunicode.c` into the static `pbfiler_quickjs` target. It does not build `qjs`, `qjsc`, or `quickjs-libc.c`. The embedded adapter creates the VM lazily and applies its memory, stack, and interrupt limits.

## Configure and build

Use a fresh multi-configuration build directory:

```powershell
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release --parallel
```

Tests are enabled by default through CTest and `PBFILER_BUILD_TESTS=ON`. A minimal build without test executables may be configured explicitly with:

```powershell
cmake -S . -B build-no-tests -G "Visual Studio 17 2022" -A x64 `
  -DBUILD_TESTING=OFF -DPBFILER_BUILD_TESTS=OFF
cmake --build build-no-tests --config Release --parallel
```

The normal Release build creates the runnable directory `build/bin/Release/`. Its post-build rule copies the Slint DLL plus `themes/`, `lang/`, `macros/`, `licenses/`, `docs/`, the README icon under `resources/app_icon/`, both READMEs, and the license notices beside the executable.

Slint embeds UI image resources in the executable, so menu and group icons do not depend on absolute paths to the source checkout.

## Test

Build Release first, then run the registered suites:

```powershell
ctest --test-dir build -C Release --output-on-failure
```

The expected CTest names are:

- `pbfiler_core` — paths, settings, themes, models, operations, and core regressions, including the 100,000-entry list/sort/filter workload.
- `pbfiler_bookmarks` — bookmark JSON round trips, legacy arrays, import ID remapping, hierarchy validation, UTF-16/UTF-8 Hidemaru text, atomic export failures, and merging settings across windows. On Windows it also verifies PNG/ICO transparency, fully transparent pixels, resizing, and cancellation through the production image decoder.
- `pbfiler_advanced` — asynchronous workers, watches, scripting, search/grep/rename, portable drop-payload validation, and integration regressions.
- `pbfiler_marquee_geometry` — actual file-list UI in a headless software renderer; name bounds, disjoint hits, expansion/shrink, release, Ctrl selection, reordered columns, virtualized scrolling, and left/right file-drag thresholds. It creates no native window and sends no desktop input.
- `pbfiler_shell_namespace` (Windows only) — asynchronous This PC / Control Panel enumeration, localized metadata, native applet classification, aliases, virtual-tab history/reuse, cancellation, invalid identifiers, and native icon loading without opening system settings.
- `pbfiler_file_drop` (Windows only) — production OLE receivers and data objects; actual EXE/COM/BAT/CMD/program-shortcut argument receipt, folder-shortcut copies, ordinary folder copy/move, modifier negotiation, cancellation, rejection, recursion guards, and private tab references that preserve bookmark drops without exposing file-copy formats to Explorer. The test launches itself on an unswitched desktop so batch consoles cannot interrupt desktop work; it injects no input.
- `pbfiler_window_messages` (Windows only) — taskbar recovery without backend lock re-entry, wheel scaling, and native popup destruction.
- `pbfiler_default_filer` (Windows only) — default folder/drive verbs, exact command verification, legacy migration, restoration, and failed-write rollback in a private registry subtree. Headless ShellExecute recorders verify Japanese/spaced paths and trailing separators without changing real associations or sending desktop input.
- `pbfiler_update_metadata` — numeric release-tag comparison, strict relay JSON validation, file-size/SHA-256 validation, distribution classification, signature rejection, and rejection of link-bearing archives before extraction. Run the executable with `--online` for an explicit relay/download pass that also exercises communication failure, missing-version download, cancellation, hash mismatch, and released-package validation.
- `pbfiler_updater` — an isolated portable update through the real helper, including a Unicode path on Windows, installed-version verification, status handoff, preservation of files that are not part of the distribution, and rollback after a deliberately mismatched version.

The advanced suite checks drop payload decoding and recursive-destination rejection, but it does not synthesize an interactive native OLE or AppKit drag session. Keep end-to-end pointer drag/drop in the platform manual acceptance pass.

To verify registration without running tests:

```powershell
ctest --test-dir build -C Release -N
```

## Package

The application checks `https://pbtechlab.com/update/index.php` only after its main window is usable and only when the startup setting is enabled. It never embeds a GitHub token. Metadata selects the current platform and distribution suffix; downloads pin the returned release version, follow HTTPS-only redirects, and must match both the reported byte count and SHA-256 before preparation. Windows rejects a present-but-invalid Authenticode signature (published Windows packages are currently unsigned). macOS requires Gatekeeper acceptance for PKGs and verifies the signed/notarized app inside portable ZIPs. Installer and portable installs are never switched automatically.

`pbFilerUpdater` is a required package file. It waits for the application to exit, applies a same-format update, verifies the installed version, writes an update result, and restarts pbFiler. Portable Windows files use per-file backups and replacement; the macOS bundle uses a same-volume staged rename and rollback. User settings and caches are outside the packaged file list. Portable updates require write access to the installation directory. For a protected location, use the release installer or move the portable copy to a writable directory. Old staging directories are retained only long enough for recovery diagnostics and are cleaned after seven days.

The Windows installer uses NSIS 3 (tested with 3.11). Install NSIS, then run from the source root after a Release build:

```powershell
powershell -ExecutionPolicy Bypass -File tools/package_windows.ps1 -BuildDirectory build -OutputDirectory build/dist
```

Pass `-Makensis` if `makensis.exe` is installed outside its default location. The script stages only CMake install files and creates `pbFiler-0.1.49-win-x64-setup.exe` and its `.sha256`. Setup runs without elevation, installs in `%LOCALAPPDATA%/Programs/pbFiler` by default, creates Start menu shortcuts, and registers the current-user uninstaller in Windows Settings. Updates retain settings and user files. Uninstall restores folder associations only when commands belong to this installed copy, removes the packaged files, and leaves settings, caches, and user macros intact. Close the installed app before updating or uninstalling. The installer does not enable default-file-manager registration automatically.

A portable Windows ZIP remains available through CPack:

```powershell
cmake --build build --config Release --target package
```

For project version 0.1.49, the output is:

```text
build/dist/pbFiler-0.1.49-win-x64.zip
```

The archive has no enclosing top-level directory and contains a portable runnable tree:

```text
pbFiler.exe
slint_cpp.dll
concrt140.dll
msvcp140.dll
msvcp140_1.dll
msvcp140_2.dll
msvcp140_atomic_wait.dll
msvcp140_codecvt_ids.dll
vcruntime140.dll
vcruntime140_1.dll
themes/
lang/
macros/
licenses/
docs/
resources/app_icon/pbfiler.png
resources/material-icon-theme/
resources/openmoji/
README.md
README.ja.md
LICENSE
THIRD-PARTY-LICENSES.md
```

The MSVC redistributable DLLs are installed at the ZIP root beside `pbFiler.exe`; they are not placed in a nested `bin/` directory. `settings.json`, `settings.json.bak`, logs, and `cache/` are runtime data and must not be added to the package. A Python runtime is neither copied nor required; the optional adapter dynamically discovers a user-installed compatible CPython only when a Python macro runs.

## macOS build

Use the official **Slint 1.18.1 Darwin arm64 C++ SDK**, extracted directly into `third_party/slint`, and the same pinned JSON/PCRE2/Lua/QuickJS sources. The SDK archive `Slint-cpp-1.18.1-Darwin-arm64.tar.gz` is available from the [official release](https://github.com/slint-ui/slint/releases/tag/v1.18.1); its SHA-256 is `5a1a42fe622e1f51d4a57e31046c7e3437a4c05a7888511a9f0bdbc2585b32d3`. The Mac SDK contains `bin/slint-compiler`, `lib/libslint_cpp.dylib`, and `lib/cmake/Slint/SlintConfig.cmake`. It requires Apple Clang and the AppKit, CoreGraphics, CoreServices, Foundation, ImageIO, and QuickLookThumbnailing system frameworks.

```sh
cmake -S . -B build-mac -DCMAKE_BUILD_TYPE=Release -DCMAKE_OSX_DEPLOYMENT_TARGET=13.0
cmake --build build-mac --parallel
ctest --test-dir build-mac --output-on-failure
cmake --build build-mac --target install-local-macos
open /Applications/pbFiler.app
```

The local deployment target signs a staged copy with the existing Developer ID
Application identity (team `6GW827S8YG`) and preserves bundle ID
`com.pbtechlab.pbFiler`. Set `PBFILER_SIGN_IDENTITY` and, if needed,
`PBFILER_SIGN_KEYCHAIN` for that identity. Before quitting or replacing the
installed app, it verifies both directions of designated-requirement
compatibility, retains a verified backup, and rolls back a failed install.
Signing/keychain failures leave the existing app untouched; there is no ad-hoc
fallback. This prevents local rebuilds from changing the identity associated
with saved macOS privacy permissions. User/OS permission revocations still
require the user to authorize access.

For an already signed app use
`bash tools/install_macos_local.sh /path/to/pbFiler.app`; add `--check-only` for
read-only preflight or `--restart` for an explicitly requested relaunch.
`cmake --install` remains available for package/isolated QA staging. Do not copy
or launch an ad-hoc staging bundle as the normal user-facing application.

The Mac configuration also registers `pbfiler_macos_file_management` and `pbfiler_macos_controller`. The former uses isolated folder-handler/preferences adapters and temporary files; it does not change the user's actual default file viewer. The latter launches the real app with `--qa-file-manager` in a temporary profile and checks settings apply/cancel/persistence, hidden files/folders and selection, filtering/sorting, Command+A, tabs, navigation, and layouts. Run these tests in a logged-in macOS GUI session.

The Mac build also registers `pbfiler_finder_bridge_policy`,
`pbfiler_finder_bridge_ipc`, `pbfiler_finder_bridge_controller`, and
`pbfiler_macos_identity_guard`. They verify routing races, exact-folder
acknowledgements, real-controller folder opening through private test endpoints,
and rejection of ad-hoc/tampered deployment candidates. Controller QA also
checks recursive folder totals and nested live updates. These tests use private
profiles and never grant Accessibility, change real associations, or close real
Finder windows. Actual Desktop/Finder handoff requires the signed helper and a
manual Accessibility grant; see [setup and acceptance checks](macos-finder-integration.md).

The install is self-contained: the executable lives in `Contents/MacOS`, the Slint library in `Contents/Frameworks` (resolved by bundle-relative RPATH), and themes, languages, macros, catalogs, documentation, and licenses in `Contents/Resources`. User data stays outside the signed bundle. The complete Mac SDK license directory is included in `Contents/Resources/licenses/slint-sdk`. Optional Material/OpenMoji artwork is excluded from both source and release archives.

For a signed/notarized arm64 PKG installer, configure existing Developer ID Application and Developer ID Installer identities plus a `notarytool` keychain profile, then run:

```sh
export PBFILER_SIGN_IDENTITY='Developer ID Application: Your Organization (TEAMID)'
export PBFILER_INSTALLER_IDENTITY='Developer ID Installer: Your Organization (TEAMID)'
export PBFILER_NOTARY_PROFILE='your-notary-profile'
bash tools/package_macos.sh build-mac dist
```

The script stages the install, signs the dylib and app with a secure timestamp and Hardened Runtime, and creates an installer signed with Developer ID Installer. The PKG installs only `/Applications/pbFiler.app`; bundle relocation is disabled so another copy is not chosen as an installation target. It requires macOS 13+ arm64, upgrades the app bundle, and leaves user data outside the bundle intact. No installer scripts change default folder associations or user settings. It submits the PKG for notarization, staples and validates the ticket, checks the installer signature and Gatekeeper, and writes `pbFiler-0.1.49-mac-arm64.pkg` with its `.sha256`. Credentials remain in the keychain; no passwords are command-line parameters. Set `PBFILER_SIGN_KEYCHAIN` to use an explicit unlocked keychain. Library validation is disabled only to allow optional user-installed CPython loading; Python is neither bundled nor required. This release is arm64, not Universal. macOS 13 is the configured minimum; actual execution is verified on macOS 26.1 Apple Silicon. Set `PBFILER_PACKAGE_FORMAT=zip` to generate a signed/notarized app ZIP instead. See [platform status](../README.md#platform-status) for manual checks and OS-specific differences.

An explicitly requested signed preview can be produced without notarization credentials:

```sh
PBFILER_ALLOW_UNNOTARIZED=1 bash tools/package_macos.sh build-mac dist
```

This still requires both signing identities for PKG output. It emits `pbFiler-0.1.49-mac-arm64-signed-unnotarized.pkg` and its SHA-256; it does not claim notarization or Gatekeeper approval. Publish this archive as a clearly labelled prerelease. The default packaging path continues to require notarization.

## Performance benchmark

Configure with `-DPBFILER_BUILD_BENCHMARKS=ON` to build the optional `pbfiler_benchmark` target. It only reads a supplied directory and prints CSV for native directory enumeration, filename search, content search, and line grep, comparing one worker with an eight-worker limit. The benchmark executable is excluded from release packages. See [measurement method and results](performance.md).

## Common failures

- **`Could not find a package configuration file provided by "Slint"`:** verify the local `SlintConfig.cmake` path and x64 SDK architecture, or supply a correct external `CMAKE_PREFIX_PATH`.
- **PCRE2/Lua/QuickJS missing message during configure:** an archive was extracted with an extra directory level or the wrong source version was used. Compare against the required layout above.
- **`slint_cpp.dll` missing at launch:** run the `pbFiler` target, not only a static dependency target, and launch from `build/bin/Release/` so the post-build copy is present.
- **Tests are not found:** configure with `BUILD_TESTING=ON` and `PBFILER_BUILD_TESTS=ON`, then build the same `Release` configuration passed to CTest.
- **Python macro reports no runtime:** this is not a build failure. Configure `pythonRuntime` or install CPython 3.11+ with a loadable shared library; see the [macro API](macro-api.md#python-runtime-discovery).
