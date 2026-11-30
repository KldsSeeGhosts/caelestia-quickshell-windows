# Build instructions

This fork ships the Windows backend, enabled by default on Windows. It does
not include the upstream Wayland, X11, D-Bus or Linux service integrations.
Windows still provides the compatibility QML modules under `src/windows/`.
Non-Windows builds contain only the shared modules.

## Windows backend

Use a Visual Studio developer PowerShell with the Windows SDK, LLVM's `clang-cl`,
Ninja, CMake, CLI11 headers and a matching Qt installation with private headers.
Windows does not require libdrm or pkg-config. The shared IPC code requires
Qt Network even when `SOCKETS` is off.

For a complete Caelestia build, use `windows/scripts/Build-Prototype.ps1` from the
parent shell repository. For a standalone build, run from this repository with
your dependency locations and a short build path:

```powershell
cmake -S . -B C:\b-quickshell -G Ninja `
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=clang-cl `
  -DCMAKE_CXX_COMPILER=clang-cl -DCMAKE_LINKER_TYPE=MSVC `
  "-DCMAKE_PREFIX_PATH=$QtPrefix" "-DCLI11_INCLUDE_DIR=$Cli11Include" `
  -DBUILD_TESTING=OFF -DINSTALL_QMLDIR=qml
cmake --build C:\b-quickshell --target quickshell quickshell-gui brightness-probe
cmake --install C:\b-quickshell --prefix C:\quickshell-install
```

Set `$QtPrefix` to your Qt prefix and `$Cli11Include` to the directory
containing `CLI/CLI.hpp`. The production executables are `qs.exe`, `qsw.exe`
and `caelestia-elevated-helper.exe`. The parent build stages `brightness-probe`
separately from CMake's runtime install.

### Public Windows regression tests

To build the public fixtures alongside the backend, use a separate build
directory and the same prerequisites as above, plus the Qt Test module and
Qt 6.11:

```powershell
cmake -S . -B C:\b-quickshell-tests -G Ninja `
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=clang-cl `
  -DCMAKE_CXX_COMPILER=clang-cl -DCMAKE_LINKER_TYPE=MSVC `
  "-DCMAKE_PREFIX_PATH=$QtPrefix" "-DCLI11_INCLUDE_DIR=$Cli11Include" `
  -DCRASH_HANDLER=ON -DBUILD_TESTING=ON -DINSTALL_QMLDIR=qml
cmake --build C:\b-quickshell-tests --parallel 4
$env:PATH = "$QtPrefix\bin;$env:PATH"
$env:QT_QPA_PLATFORM = 'offscreen'
$env:QT_QUICK_BACKEND = 'software'
ctest --test-dir C:\b-quickshell-tests -L '^portable$' --show-only
ctest --test-dir C:\b-quickshell-tests -L '^portable$' `
  --no-tests=error --output-on-failure --output-junit C:\b-quickshell-tests\portable.xml
if ($LASTEXITCODE -ne 0) { throw 'Portable regression tests failed.' }
```

All fixtures are compiled, but only the explicitly selected `portable` tier
runs here. Do not run unfiltered CTest on a personal desktop. Other tiers
require native windows, GPU, installed-app metadata or a stopped shell. See
[the fixture guide](src/windows/test/README.md) for tier boundaries,
standalone builds, optional prerequisites and reasons for skips.
Read the captured Qt Test output for individual case skips. `--no-tests=error`
prevents an empty suite from counting as a pass.

No fixture is installed, and production targets do not acquire test-only
definitions. `BUILD_TESTING` defaults to `OFF` and is available only on Windows.

### Windows crash handler

The handler uses the system's `dbghelp.dll` and is enabled by default. Disable
it with `-DCRASH_HANDLER=OFF`. A supervisor can set `QS_DISABLE_CRASH_RELAUNCH`
to keep local dumps and desktop cleanup without spawning a replacement
process. The next handler-enabled start keeps the newest three recognized
crash sets. Dumps contain process memory and cannot be redacted.
See [Windows crash diagnostics and privacy](src/windows/crash/README.md).

## Shared modules and packaging

The shared modules require CMake, Ninja, CLI11, Qt 6.6 or newer with Qt Quick
private headers, and Qt Shader Tools. Non-Windows builds also require
pkg-config and libdrm. Quickshell uses private Qt APIs, so rebuild it against
each Qt release. Install Qt SVG if you need SVG icons and images.

Use `-DDISTRIBUTOR="your distribution platform"` when packaging. All QML
modules are statically linked. `-DINSTALL_QMLDIR=/path/to/qml` sets the tooling
output location directly; `-DINSTALL_QML_PREFIX=path/to/qml` makes it relative
to `CMAKE_INSTALL_PREFIX`.

Set `-DSOCKETS=OFF` to omit the shared `Quickshell.Io` socket types.
Disabling them does not sandbox QML.

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
cmake --install build
```
