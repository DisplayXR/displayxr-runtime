# Build commands per platform

Moved here from `CLAUDE.md`, which keeps only the rules every session needs and points here for the rest. The longer walkthrough is `docs/getting-started/building.md`.

Languages: C11 (core), C++17 (where needed), Python 3.6+ (build scripts).

## Windows (preferred on a Leia SR machine — iterate locally, not via CI)

**One-line dev environment (from source).** `scripts\dev-setup.bat` (elevated) is the dev mirror of the user bundle installer: it builds the runtime, registers the ABI-matched sim-display (and `--leia` builds+registers the Leia plug-in from source), points the machine's active OpenXR runtime at the dev build, and generates the VS solution — fresh clone to debuggable in one command. `--leia` / `--leia=release` / `--all` / `--no-vs` / `--no-active-runtime` / `--clean`. (Contrast `scripts\setup-displayxr.bat`, which *downloads released* installers instead of building.) The granular `build_windows.bat` targets below are what it orchestrates:
```bat
scripts\build_windows.bat all        REM generate + runtime + installer + test apps
scripts\build_windows.bat build      REM runtime only (fastest iteration)
scripts\build_windows.bat installer  REM runtime installer only
scripts\build_windows.bat test-apps  REM test apps only (uses existing runtime build)
scripts\build_windows.bat generate   REM CMake generate only
```
First run downloads deps (vcpkg, OpenXR loader). Requires VS 2022 (C++ workload), Ninja, Vulkan SDK, GitHub CLI. Outputs to `_package/` (runtime) and `test_apps/*/build/`. Always build through this script — never call cmake/ninja directly on Windows.

**Debugging in Visual Studio:** `scripts\build_windows.bat vs2022` generates `build_vs2022\XRT.sln`. The VS (Debug) build is a **separate tree** from the Ninja/`_package` (Release) one, so you must repoint the active OpenXR runtime at it (`scripts\setup-vs-runtime.bat`) before debugging. Full flow (generate → build → repoint `ActiveRuntime` → F5 `displayxr-service` or attach; `RelWithDebInfo --leia` for real Leia weaving): `docs/getting-started/building.md` § *Debugging in Visual Studio*.

## macOS
```bash
# brew install cmake ninja eigen vulkan-sdk
./scripts/build_macos.sh
```
Builds runtime, OpenXR loader, test apps. The macOS Vulkan native compositor runs via MoltenVK over a CAMetalLayer-backed surface (`cube_handle_vk_macos`); an earlier `VK_ERROR_EXTENSION_NOT_PRESENT` failure was a MoltenVK-era issue since resolved. The one dev gotcha is the two-`libvulkan` loader-image conflict (dev build vs installed runtime) — see `docs/getting-started/building.md` and pin `XR_RUNTIME_JSON` / share one loader image.

## Linux (shipping — Ubuntu 22.04/24.04/26.04; `.deb` on every release)
```bash
# apt deps listed in the script header (Vulkan, Wayland, D-Bus, XCB, glslang, …)
./scripts/build_linux.sh              # headless build + selftest
./scripts/build_linux.sh --service    # + displayxr-service / IPC (runtime is then IPC-only)
./scripts/build_linux.sh --hybrid     # + displayxr-service, hybrid runtime — what the .deb/tarball ship (#1744)
./scripts/build_linux.sh --apps       # + test apps (cube_hosted/handle vk_linux; --backend=x11|wayland|auto picks the window system)
./scripts/build_linux.sh --clean      # after installing a dependency into an already-configured tree (#1556)
./scripts/package_linux.sh            # dist/*.tar.gz + user-level install.sh (#705)
./scripts/test_deb_linux.sh           # Docker: build the .deb on 22.04, install+run it on 22.04/24.04/26.04
```
**Release artifacts are built on the OLDEST supported release (Ubuntu 22.04) — #1656.** The `.deb` and the tarball must install and run on 22.04, 24.04 and 26.04, and a binary's glibc floor is its build host's: v2.19.1 was built on 24.04, needed `GLIBC_2.38`, declared an unversioned `libc6`, and so installed on 22.04 and then failed at every `dlopen`. CI's `Deb` and `Package` jobs therefore run in an `ubuntu:22.04` container; `package_deb_linux.sh` derives versioned `Depends` with `dpkg-shlibdeps` and refuses both a `DT_NEEDED` outside its cross-release `STABLE_SONAMES` list and (with `DXR_DEB_MAX_GLIBC`) a floor above 22.04's; the `DebInstall` matrix installs + runs the package in pristine 22.04/24.04/26.04 containers before `DebRelease` attaches it. The tarball records the floor in `GLIBC_FLOOR` and `install.sh` enforces it. Newest-toolchain compile coverage lives in the `Newest` job (26.04).

**Supported releases: Ubuntu 22.04, 24.04 and 26.04. Native Wayland on GNOME is the primary, hardware-validated target (24.04 and 26.04); X11/XWayland is the legacy path; on 22.04, recommend an X11 session.** GNOME 42 has no `wp_fractional_scale_v1`, so a native-Wayland window on a scaled 22.04 desktop cannot present a 1:1 buffer and `vk_linux_update_surface_not_1to1()` degrades it to flat 2D (#1595). Everything 22.04 is CI evidence — build, package, install, headless `selftest`; **no panel has been run on 22.04 against the current artifacts**, and the GNOME 42 extension entry point (#1677) has never run on a GNOME 42 desktop. Hardware validation to date is 24.04 + 26.04. Don't upgrade those to "validated" without a panel run.

Linux is **Vulkan-only** (no D3D/Metal/GL backend), and **native Wayland is the default window system**, not X11. In-process apps bind their own `wl_surface` with `XR_DXR_wayland_surface_binding` (the vk_native Wayland present path, `VK_KHR_wayland_surface` + `wp_presentation`; windowed weaving gets its geometry from the GNOME Shell extension over D-Bus, #817) or, on X11/XWayland, their window with `XR_DXR_xlib_window_binding` (`comp_vk_native_window_xcb.c`). The service's own window (`compositor/main/comp_window_linux.c`) picks native Wayland (`comp_window_linux_wayland.c`) whenever the compositor offers xdg-shell + `wp_viewporter` + `wp_fractional_scale_v1`, and falls back to X11 otherwise (`DXR_SERVICE_WINDOW_BACKEND=x11|wayland` overrides). An X11 window weaves only at an integer scale with the panel 1:1 — a fractionally scaled XWayland window is resampled and presents 2D — which is why Wayland is primary. Full walkthrough: `docs/getting-started/building.md` § *Linux*; status + phases: `docs/roadmap/linux-support.md`. **Guard convention:** desktop-Linux code must gate on **`XRT_OS_LINUX_DESKTOP`** (`= XRT_OS_LINUX && !XRT_OS_ANDROID`) — a bare `XRT_OS_LINUX` also matches Android and will pull desktop-only symbols into the Android build.

## Standard CMake
```bash
mkdir build && cd build
cmake .. -DCMAKE_BUILD_TYPE=Debug -G Ninja && cmake --build .
```
Key options: `XRT_FEATURE_SERVICE` (out-of-process service mode), `BUILD_TESTING`. Vendor DP code is **not** a CMake option — all `drv_*` implementations ship as plug-in DLLs discovered at `xrCreateInstance`.

**DXR Dashboard** (`src/dashboard/`, Avalonia / .NET 10 — replaced the ImGui Control Panel, now removed): `scripts\build_windows.bat dashboard` (or `all`, which publishes it into `_package\bin` before the installer; no `dotnet` = WARN + skip), `dotnet test src\dashboard\DisplayXR.Dashboard.sln`; run it non-elevated. Ships on all three desktops: Windows beside `displayxr-cli.exe`, Linux in the `.deb`/tarball, macOS as `/Applications/DXR Dashboard.app` inside the `.pkg`'s runtime component (`installer/macos/create_dashboard_app.sh`, osx-arm64, needs the .NET 10 SDK; it runs the `displayxr-cli` beside the service). Details: `src/dashboard/README.md`.

## Tests & formatting
```bash
cd build && ctest
git clang-format          # format only your changes (preferred)
scripts/format-project.sh # format all
```

## Windows compile-check on macOS / Linux (MinGW-w64)
```bash
brew install mingw-w64                       # one-time
./scripts/build-mingw-check.sh               # default: aux_util displayxr_mcp
./scripts/build-mingw-check.sh aux_util drv_qwerty
```
Cross-compiles a curated subset to catch Win32 typos, missing `#ifdef XRT_OS_WINDOWS` guards, and wrong-platform symbols **before CI**. Toolchain `cmake/toolchain-mingw-w64.cmake`; output `build-mingw/` (gitignored); ~30 s after first configure.

**MinGW is NOT a full MSVC substitute** — it can't cross-compile WIL (`wil::com_ptr` in `comp_d3d11_service.cpp`) or Vulkan/vcpkg-only targets, and winpthreads adds POSIX extensions MSVC lacks. To stay portable:
- Use `os_monotonic_get_ns()` (not `clock_gettime(CLOCK_MONOTONIC,…)`); C11 `timespec_get(TIME_UTC)` (not `clock_gettime(CLOCK_REALTIME,…)`); `os_nanosleep()` (not `usleep()`).
- Use `long` not `pid_t` in public headers; avoid `<unistd.h>`/`<sys/types.h>` in cross-platform code. For PIDs, wrap (`getpid()` / `GetCurrentProcessId()`).
- Avoid C11 `<stdatomic.h>` — use a `pthread_mutex_t` or `Interlocked*` behind `#ifdef`.
- `strncasecmp`/`strcasecmp` are POSIX — add `#ifdef _WIN32 #define strncasecmp _strnicmp #endif`.
