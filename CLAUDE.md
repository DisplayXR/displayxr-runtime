# CLAUDE.md

Guidance for Claude Code (claude.ai/code) when working in this repository.

> **TRANSITION NOTE (delete once every dev box is migrated).** The bespoke extensions were renamed `XR_EXT_*` → `XR_DXR_*` and shipped 2026-07-12 as the **v2.0.0 train** (#734/#735; no aliasing — old-name apps get `XR_ERROR_EXTENSION_NOT_PRESENT`). If **this machine's Claude memories** still use the old names, migrate once: `python scripts/dxr_rename.py apply <memory-dir>` + `verify` (idempotent; never touches Khronos `EXT` names). Old memories saying the rename is "deferred/pending" are stale — it shipped, and the Khronos `DXR` author-ID registration is complete (OpenXR-Docs#201 merged 2026-07-31). Per-box instructions: #735.

## Overview

DisplayXR is a lightweight standalone OpenXR runtime purpose-built for 3D displays (originally forked from **Monado**). It implements the Khronos OpenXR API on Windows, macOS, Linux, and Android. The runtime is vendor-agnostic — any 3D display vendor integrates via a plug-in DLL; **Leia SR** is the first integration.

**Current state:** native compositors ship for all major graphics APIs (D3D11, D3D12, Metal, OpenGL, Vulkan). The display extensions and the vendor plug-in extraction are complete. The spatial shell ships on Windows, macOS and Linux (from `displayxr-shell-releases`: `DisplayXRShellSetup-*.exe`, `DisplayXRShell-*.pkg`, `displayxr-shell_*_amd64.deb`). Linux (Vulkan-only; native Wayland first, X11/XWayland as the legacy path) **ships** on Ubuntu 22.04/24.04/26.04 — code-complete on `main`, hardware-validated on real Vulkan+X11 hardware (24.04/26.04), and published as a `.deb` attached to every `v*` release (#781) plus a tarball via `scripts/package_linux.sh`. Full status: [milestone tracker](https://github.com/DisplayXR/displayxr-runtime/milestones) · [Linux Support](docs/roadmap/linux-support.md).

## Architecture

```
App (any graphics API)
        |
   OpenXR State Tracker
        |
   Core xrt interfaces
        |
   +----+-----+--------+--------+
   |    |     |        |        |
 D3D11 D3D12 Vulkan  Metal   OpenGL   <-- native compositors
   |    |     |        |        |
   Display Processor (vendor plug-in / sim_display)
        |
   Display
```

Each graphics API gets a native compositor — no Vulkan intermediary; on Windows the in-process tiers can weave + present through one D3D11 hub, importing their atlas at one shared-texture boundary (ADR-059).

- Layer boundaries, the vendor-isolation rule, and "must NOT contain" constraints: `docs/architecture/separation-of-concerns.md`
- Why per-API compositors: `docs/adr/ADR-001-native-compositors-per-graphics-api.md`. Compositor never weaves (that's the DP's job): `docs/adr/ADR-007-compositor-never-weaves.md`
- Compositor pipeline: `docs/architecture/compositor-pipeline.md`
- The service process as built (threads/locks, the two compositor modes, client classes, failure domains): `docs/architecture/service-architecture.md`; its target architecture (service-owned arbitration, one always-on pipeline, isolated satellites): `docs/adr/ADR-035-service-owned-arbitration-single-pipeline-isolated-satellites.md`
- Transparency modes (live/baked × shaped/unshaped vocabulary, per-app table): `docs/architecture/transparency-modes.md`
- Display processor vtable design (all 5 API variants): `docs/archive/vendor-integration-historical.md`

### Source tree (`src/xrt/`)
- **include/xrt/** — Core interface headers (`xrt_device.h`, `xrt_compositor.h`, `xrt_instance.h`, …)
- **auxiliary/** — Shared utilities: math (`m_*`), util (`u_*`), OS abstraction (`os_*`), Vulkan helpers (`vk_*`)
- **compositor/** — Native compositors: `d3d11`, `d3d12`, `metal`, `gl`, `vk_native`, plus `multi`, `client`, `null` (headless, for testing). See `docs/architecture/project-structure.md`.
- **drivers/** — `sim_display/` (vendor-neutral simulation + plug-in), `qwerty/` (keyboard/mouse), and the in-tree input providers (ADR-034 / ADR-054 class, plug-in DLLs): `sim_input/` (scripted reference), `net_input/` (loopback-TCP feeder), `ultraleap/` (SDK-gated hands), `gamepad/` (XInput / GameController pad → `/user/gamepad` role + rig navigation + optional emulated controllers; Linux stub), `sim_stylus/` (scripted reference stylus: MX Ink profile, dominant hand, glass-registered `RIG_LOCAL_PHYSICAL` poses, ADR-034 Amendment 8), and the viewer-tracking reference provider `sim_tracking/` (ADR-054 N6 Part 2, the fourth class: a scripted viewer that drives `xrLocateViews` on a display that does not track and declares `EXTERNAL_OK`; contract `xrt/xrt_tracking_plugin.h`, spec `docs/specs/runtime/tracking-provider-discovery.md`). Vendor plug-ins (Leia SR etc.) ship from their own repos per ADR-019.
- **state_trackers/oxr/** — OpenXR API implementation
- **ipc/** — IPC for service mode (preserve for `_ipc` apps, WebXR, multi-app workspace controllers)
- **targets/** — Build targets (runtime library, `displayxr-cli`, `displayxr-service`, and the service's two supervised satellites: `displayxr-conversion-host` (ADR-053) and `displayxr-tracking-host` (the viewer-tracking provider's process, writing the shared-memory viewer pose page — `docs/specs/runtime/tracking-provider-discovery.md` §4a))

### Key interfaces (C, vtable-style polymorphism)
`xrt_device`, `xrt_compositor`, `xrt_instance`, `xrt_prober`. Full catalog incl. display-processor vtables: `docs/archive/vendor-integration-historical.md`.

### App classes
Four classes (handle, texture, hosted, IPC) — full reference: `docs/getting-started/app-classes.md`.
- `_handle` / `_texture` / `_hosted` → in-process `compositor/{d3d11,d3d12,metal,gl,vk_native}/`
- `_ipc` → `compositor/client/` → `ipc/` → `compositor/multi/` → native compositor (out-of-process)
- **Window handle:** `_handle` and `_texture` pass the app's **real** HWND (texture also passes a shared texture; its HWND is used for DP position tracking); `_hosted` passes **NULL** → the runtime self-creates a window at native res. The display processor always gets a real HWND — the app's, or the runtime's for hosted. (Branch: window-handling block in `*_compositor_create`.)
- **Engine apps (Unity) — first-class Display Provider, NOT a hook.** The DisplayXR Unity plugin (`displayxr-unity`, ships `displayxr_unity.dll`) is a custom **`IUnityXRDisplay` display provider** (epic #166; the old `xrCreateSession`-hook + injected-overlay path was **hard-removed** in plugin v2.0.0 — notes mentioning `displayxr_hooks.cpp` / injected `WS_CHILD` overlays describe deleted code). The provider **itself** loads the runtime (`xrNegotiateLoaderRuntimeInterface`), creates the session on a **provider-owned D3D12 device/queue on the runtime's adapter LUID** (standalone D3D12: Unity renders into an NT-shared 2-slice bridge texture that the provider copies into the runtime swapchain, one `CopyTextureRegion` per slice per frame, synced by a shared fence — handing the runtime's raw `ID3D12Resource*` to Unity's device removes the device; **Unity's own device is used only under the shell**, IPC route; a D3D11 *built player* is the one true zero-copy case, a D3D11 *editor* uses an own device + bridge), enables `XR_DXR_display_info` + `view_rig` + `win32_window_binding`, and passes a provider-created top-level `WS_POPUP` overlay HWND as a first-class window binding — so Unity is an **extension app** (no legacy tile-scaling compromise), running on the in-process native `comp_d3d12_compositor` as a `_handle` app. It renders through one **SPI `arraySize=2` sliced swapchain** (eyes = array layers 0/1 via `subImage.imageArrayIndex`, ADR-032) and supports **multi-zone `XR_DXR_display_zones`** (up to 4 zones = Unity render passes, per-zone swapchains, live tile realloc) + Local2D — the `desktop-avatar` sample in `displayxr-unity-samples` is a shipping zones app (3D zone + Local2D). What survives from the old model: Unity's **stereo topology is fixed at 2** — no view synthesis exists anywhere, so Unity can only drive modes whose `view_count ≤ 2` (a `sim_display` 2×2 Quad, `view_count = 4`, cannot be filled; the runtime synthesises per-tile *viewer poses*, not pixels). The plugin computes no Kooima — it consumes `XR_DXR_view_rig` render-ready views. (Under a workspace controller, Unity takes the client→IPC→D3D11-service route instead.) Full trace: `docs/architecture/unity-d3d12-app-path.md`; provider internals: `displayxr-unity` repo, `docs~/architecture/xr-display-provider.md`.
- **Texture class = content-handoff, NOT a region mechanism (#696).** Handoff class (`handle`/`texture`/`hosted`/`ipc`) and region paradigm (display-zones) are **orthogonal axes** — every class mixes 2D/3D the same way (zones + mask). `_texture` is present-ownership handoff for a producer with no window the runtime can weave into (CEF, WebXR bridge, decode/capture target). **Verified:** in shared-texture mode the compositor creates **no swapchain and never presents** (`comp_d3d11_compositor.cpp:2103` `c->hwnd=nullptr`; `:2251-2257` DXGI target skipped, "offscreen shared texture mode") — the DP weaves **into the app's shared texture** and the **app presents it** (`:2326-2333`, #68). The app's HWND is a **position/phase anchor** the DP uses (`dp_hwnd = c->hwnd?c->hwnd:c->app_hwnd`, `:2313`), never a render target, and is **already optional in code** (NULL-HWND path at `:2107`) — dropping it costs drag phase-snap + canvas-scoped Kooima (`get_window_metrics` false at `:3920-3922` → display-scoped fallback, #396 W7). Decoupling that channel from the HWND = #697. The legacy output-rect/surround entry points and bespoke surround mechanism were **removed** (ADR-031); display-zones is the sole region paradigm (ADR-027). Current mechanism smoke-test apps (don't rename/prune yet, #696): `cube_zones_texture_{d3d11_win,d3d12_win,metal_macos}`.
- Test app naming: `cube_{class}_{api}_{platform}` (e.g. `cube_handle_metal_macos`, `cube_zones_texture_d3d11_win`).

### Extension vs legacy apps
Full reference: `docs/architecture/extension-vs-legacy.md`. `_handle` and `_texture` are always extension apps; `_hosted` can be either. Legacy-app compromise scaling is computed in `oxr_system_fill_in()`. The `legacy_app_tile_scaling` flag on `xrt_system_compositor_info` disables the 0/1 mode keys for legacy apps (V toggle only). Every display driver serves **two** rendering modes at run time, 0 = 2D and 1 = its 3D kind (a driver setting applied at start-up; ADR-065) — V toggles them, 0 / 1 select them, 2-8 do nothing. **sim_display starts in 2D**: set `dp set sim-display START_3D 1` (or `DXR_DP_SIM_DISPLAY_START_3D=1`) to open in its kind (`OUTPUT`), as the generated dev run scripts do; a capture taken before that is a 1x1 atlas.

### Key notes
- `struct xrt_compositor` has ~37 function-pointer slots (`xrt_compositor.h`). `comp_base` (`compositor/util/comp_base.{c,h}`) is a boilerplate helper used only by `compositor/main/` and `compositor/null/`; the five native compositors (`d3d11`, `d3d12`, `vk_native`, `gl`, `metal`) and the D3D11 service fill the vtable by hand (e.g. `c->base.base.create_swapchain = …` in each `*_compositor_create`) — copy the nearest native compositor, not `comp_base`.
- **Two distinct swapchains** and the **canvas concept** (view dims + Kooima projection use canvas size, not display size): `docs/specs/runtime/swapchain-model.md`.
- **Crop before the DP is the law; zero-copy is the rare exception.** The app swapchain is worst-case-sized across all modes (ADR-010), so the compositor must crop to the active mode's content dims before `process_atlas()` — *unless* the submission exactly fills the swapchain (`u_tiling_can_zero_copy()` is the *sole* gate; no per-call-site proxies like `view_count>1` or hardware-flag coupling). That coincidence only happens full-screen in the worst-case-filling mode (Windows Leia: 2D only; Android: never). ADR-030 + `docs/specs/runtime/multiview-tiling.md#zero-copy-eligibility--the-single-rule`.

### Vendor plug-in integration
Vendor display drivers ship as **plug-in DLLs** from their own repos (ADR-019). `DisplayXR-LeiaSR.dll` (from `displayxr-leia-plugin`'s `src/drv_leia/`, entry point `xrtPluginNegotiate`) loads at `xrCreateInstance` via registry-driven discovery on Windows / JSON-manifest discovery on POSIX (`target_plugin_loader.c`). The runtime DLL, `displayxr-service.exe` and `displayxr-cli.exe` have zero SR, `drv_sim_*`, Ultraleap/LeapC identifiers in their link lines or import tables (ADR-019 §2.1, ADR-054 §1; CI-asserted in `build-windows.yml` against both `dumpbin /dependents` and the Release link edges in `build/CMakeFiles/impl-Release.ninja`). The same job runs the ADR-054 N4 per-class conformance step: each `sim_*` reference is selected and an ABI-major-mismatched fixture (the `tests_conversion_loader_stub_*_abi.dll` test modules) is rejected and fallen through for every class; `Enabled=0` falls back (input, conversion; DP after N3 #2049) and Preferred wins (DP `PreferredPlugin`, conversion `PreferredProvider\<task>`; the input prefer case lands with N3 #2048). **Provenance gate (ADR-054 N4b, ENFORCING on Windows since PR B):** the shared loader classifies every component binary before loading it — `signed` (Authenticode, any trusted root) / `allowlisted` (SHA-256 under `HKLM\Software\DisplayXR\Trust\Allowlist`) / `platform-trusted` (APK, root-owned `.deb` path) / `dev-override` (`DXR_ALLOW_DEV_PLUGIN_PATHS`, **never on an elevated host**) / `unverified` — logs it, and on Windows **refuses** `unverified` (`UNTRUSTED`, falls through to the next candidate) unless `HKLM\Software\DisplayXR\Trust\Enforce` = 0 (DWORD, the one-release opt-out); POSIX audits unless `/etc/displayxr/trust/enforce` exists, because it has no signer check and the tarball's user-level install is unsigned. The runtime installer allowlists the sim-display DLL it ships (`installer/gen_allowlist_nsh.cmake`), so unsigned builds install cleanly. `register_dev_plugin.bat` and `push-runtime-pf.sh` allowlist what they register/copy, so a rebuilt dev DLL needs them re-run; `plugins[].provenance` in `selftest --json` says what the loader decided (spec: `docs/specs/runtime/plugin-discovery.md` §4.3). Eye tracking and display dimensions come through `iface->get_display_info` → `xrt_plugin_display_info` — no direct runtime → vendor call. **Licence state (ADR-054 N5, ADR-064 §5):** every class's vtable carries two optional appended slots, `get_license_state` and `activate` (`xrt/xrt_component_license.h`; `XRT_*_HAS_GET_LICENSE_STATE` / `XRT_*_HAS_ACTIVATE`, no ABI bump). The runtime holds **no licence or payment logic**: the vendor's binary decides, the runtime shows the state (`<class> list --json` → `licence`) and treats `unlicensed` / `expired` like "declined" (skip, fall through; a conversion provider's capabilities read `UNLICENSED`). A provider with neither slot reads `not_applicable` and is untouched. `displayxr-cli <class> activate <id> <token | @file>` hands over an opaque token the runtime never parses, logs or stores; a licence key can be a setting of type `secret` (same store, up to 2047 bytes, never printed). Reference: `sim-conversion` / `sim-tracking` with `LICENSE_SIM` + `LICENSE_KEY` (test key `DXR-SIM-TEST-KEY`). Spec: `docs/specs/runtime/plugin-discovery.md` §2.4.
- Discovery / registration contract: `docs/specs/runtime/plugin-discovery.md`
- Vendor onboarding: `docs/guides/vendor-plugin-onboarding.md`

### Custom OpenXR extensions
- `XR_DXR_win32_window_binding` — app passes HWND to runtime
- `XR_DXR_cocoa_window_binding` — app passes an NSView (CAMetalLayer-backed) to runtime
- `XR_DXR_wayland_surface_binding` — app passes its `wl_surface` (+ declared size/refresh) to runtime (desktop Linux, native Wayland — the primary Linux path)
- `XR_DXR_xlib_window_binding` — app passes X11 Display*/Window to runtime (desktop Linux, X11/XWayland legacy path)
- `XR_DXR_display_info` — display dimensions, eye-tracking modes
- `XR_DXR_android_surface_binding` — app passes its own Android Surface/`ANativeWindow`; `xrSetAndroidSurfaceDXR` republishes it across background/resume, `xrSetAndroidWindowGeometryDXR` feeds the per-frame window rect (ADR-036 D6), and `xrSubmitAndroidInputEventDXR` (spec v3) feeds the surface's touch to the runtime's touch input provider (#132: orbit / pinch / pan rig + emulated controller; the hosted SurfaceView feeds it by itself). **Required for multi-window on Android** — the runtime-spawned SurfaceView is `_hosted`-fullscreen-only
- `XR_DXR_mcp_tools` — app registers its own MCP tools (agent control surface); event-queue dispatch via `XrEventDataMCPToolCallDXR`
- `XR_DXR_depth_budget` — advisory **rear depth budget**: how far behind the display plane a transparent app may render (`farOffsetVH`, 0 = clip at the ZDP, 1000 = unrestricted), chained on `XrViewState` at `xrLocateViews`. The runtime owns the policy (it measures the background's horizontal-disparity cue), the DP owns pixels, the app owns geometry — ADR-040
- `XR_DXR_lift` — 2D→3D **conversion service**: a vendor plug-in's module (depth / SBS / N-view / photo→splats) exposed generically as async latest-wins streams (conversion always in the D3D11 service's lift thread — IPC sessions use their own connection, in-process D3D11/D3D12 sessions such as the Unity provider a lift-only connection, ADR-049); SBS/N-view results are woven on the ordinary weave path (a weave rect can be flagged "lift me"), and a READY module supersedes the browser/SDK open default — ADR-042

The list above is highlights, not the catalog — **`docs/specs/extensions/index.json` is the catalog**: one hand-written note (group, title, one-line summary) per published extension, joined to the `XR_DXR_*.h` headers by `scripts/gen_extensions_index.py`. It generates the `displayxr-extensions` mirror's `README.md` + machine-readable `extensions.json`, and `displayxr-website` merges its longer editorial prose onto that by name — so adding a header is all it takes for an extension to appear on every public surface. `lint.yml` runs `--check` on every PR, so a header with no note (or a note with no header) fails the build. That guard exists because the mirror's README was a frozen heredoc that documented 5 of 16 extensions for months (displayxr-extensions#2).

Specs: `docs/specs/extensions/`. Eye-tracking MANAGED vs MANUAL contract: `docs/specs/vendor/eye-tracking-modes.md`.

## Build

Languages: C11 (core), C++17 (where needed), Python 3.6+ (build scripts).

### Windows (preferred on a Leia SR machine — iterate locally, not via CI)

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

### macOS
```bash
# brew install cmake ninja eigen vulkan-sdk
./scripts/build_macos.sh
```
Builds runtime, OpenXR loader, test apps. The macOS Vulkan native compositor runs via MoltenVK over a CAMetalLayer-backed surface (`cube_handle_vk_macos`); an earlier `VK_ERROR_EXTENSION_NOT_PRESENT` failure was a MoltenVK-era issue since resolved. The one dev gotcha is the two-`libvulkan` loader-image conflict (dev build vs installed runtime) — see `docs/getting-started/building.md` and pin `XR_RUNTIME_JSON` / share one loader image.

### Linux (shipping — Ubuntu 22.04/24.04/26.04; `.deb` on every release)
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

### Standard CMake
```bash
mkdir build && cd build
cmake .. -DCMAKE_BUILD_TYPE=Debug -G Ninja && cmake --build .
```
Key options: `XRT_FEATURE_SERVICE` (out-of-process service mode), `BUILD_TESTING`. Vendor DP code is **not** a CMake option — all `drv_*` implementations ship as plug-in DLLs discovered at `xrCreateInstance`.

**DXR Dashboard** (`src/dashboard/`, Avalonia / .NET 10 — replaced the ImGui Control Panel, now removed): `scripts\build_windows.bat dashboard` (or `all`, which publishes it into `_package\bin` before the installer; no `dotnet` = WARN + skip), `dotnet test src\dashboard\DisplayXR.Dashboard.sln`; run it non-elevated. Ships on all three desktops: Windows beside `displayxr-cli.exe`, Linux in the `.deb`/tarball, macOS as `/Applications/DXR Dashboard.app` inside the `.pkg`'s runtime component (`installer/macos/create_dashboard_app.sh`, osx-arm64, needs the .NET 10 SDK; it runs the `displayxr-cli` beside the service). Details: `src/dashboard/README.md`.

### Tests & formatting
```bash
cd build && ctest
git clang-format          # format only your changes (preferred)
scripts/format-project.sh # format all
```

### Windows compile-check on macOS / Linux (MinGW-w64)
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

### CI
Public-repo CI is free, so `build-windows.yml` + `build-macos.yml` + `build-linux.yml` fire on every PR (drafts included), every push to `main`, and every `v*` tag. Guards:
- **Doc-only short-circuit** — `DetectChanges.outputs.docs_only` lets every required job (`Runtime`, `Build`, `shell-path-guard`, and Linux's `Selftest`/`Service`/`Package`/`Linux Packaging`) report success in ~30 s without building, so they can be required status checks without blocking doc PRs. **Any job promoted to required must implement this**, or a doc-only PR is permanently unmergeable — a worse failure than the gap being closed.
- **Cancel-in-progress** — rapid pushes cancel earlier runs.
- **`shell-path-guard`** — fails any push reintroducing `src/xrt/targets/shell/*` or `installer/DisplayXRShellInstaller.nsi` (those live in `displayxr-shell-pvt`).
- **`Linux Packaging` aggregator** (`build-linux.yml`) — one stable required context standing in for the whole packaging lane: `needs:` `Deb` + `Package` + the `DebInstall (Ubuntu 22.04|24.04|26.04)` matrix, runs `if: always()`, and fails if any leg is anything but `success`. It exists because **a matrix leg makes a bad required context** (its name moves when the supported-release list changes, and a ruleset demanding a context no job emits blocks every PR), and because `if: always()` is load-bearing — a *skipped* aggregator would count as green for the ruleset and silently stop gating exactly when a leg went red. Closes the #1656 class of bug: `DebRelease` already depended on `DebInstall`, so a broken `.deb` was caught at release time, but nothing stopped it merging.
- **Headless self-test gate** — the `Runtime` job registers the freshly-built sim-display plug-in in `HKLM\Software\DisplayXR\DisplayProcessors` and runs `displayxr-cli selftest` (see below). This is the only CI step that *executes* the runtime (every other job just builds); it gates on plug-in discovery + ABI + display-info validity, hardware-free.
- **No OneDrive mirror** — build artifacts stay on GitHub (`upload-artifact` for CI, release assets for tags). The bundle's OneDrive mirror was retired 2026-10-01: the GitHub release page is the single distribution point.

For tagged releases use `/release` — don't tag manually.

#### Org Actions billing — "public-repo CI is free" is load-bearing, and it stops being true the moment a repo goes private

The first line of this section is the whole reason CI here is unconstrained. **Only private
repos are metered.** The org is on **GitHub Team: 3,000 Actions minutes + 2 GB Actions
storage per month**, weighted **Linux ×1, Windows ×2, macOS ×10**, and it carries four
spending budgets pinned to **$0 with `prevent_further_usage: true`** (`actions`, `packages`,
`git_lfs`, `codespaces`) — so exhausting an allowance is a **hard stop across the org**, not
an overage. This repo's ~$700/month of gross usage is 100% discounted and always will be.

The three private repos share that one 3,000-unit pool:

| repo | typical draw | why |
|---|---|---|
| `displayxr-shell-pvt` | **~1,270 units/mo** | ~89 macOS min × 10 = 890 units. **Mac CI is the expensive one** — 89 Mac minutes cost more allowance than 800 Linux minutes. |
| `displayxr-browser-pvt` | ~310 units/mo (was ~11,400) | see below |
| `displayxr-ml-workers` | 0 | no workflows |

**The trap, and it will recur.** When `displayxr-browser` went private as
`displayxr-browser-pvt`, its `build-box` / `build-box-android` / `pipeline.build` jobs kept
`runs-on: ubuntu-latest` — but those jobs **compile nothing**; they start an EC2 box, SSM the
work onto it, and `sleep`-poll for up to two hours. Free when public, metered when private:
**3,052 units in eight days, 101% of the org's month, from one repo.** Fixed by moving them
to self-hosted runners (unmetered on private repos) on a small always-on orchestrator box —
`displayxr-browser-pvt`'s `scripts/aws/setup-orchestrator.sh` and
[`docs/orchestrator-runner.md`](https://github.com/DisplayXR/displayxr-browser-pvt/blob/main/docs/orchestrator-runner.md).

**So: before privatising any repo, or moving CI into a private one, audit what its jobs
actually *do* on the runner.** A job that waits on external hardware is the expensive shape.

**Which EC2 box to stop vs leave running** — three boxes, two opposite rules, both failing
silently (an idle builder burns ~$100/day; stopping the always-on orchestrator queues every
build lane forever with no error). The table lives with the boxes, in `displayxr-browser-pvt`'s
[`CLAUDE.md`](https://github.com/DisplayXR/displayxr-browser-pvt/blob/main/CLAUDE.md) §*Which
EC2 box to stop*. Rule of thumb: check the instance's `AlwaysOn` tag before stopping anything
to save money.

**Recognising a hard stop when it happens.** It does *not* surface as anything that says
"billing". The job comes back `conclusion: failure` with **`runner: ""`** (never assigned)
and **zero steps** — searching for `startup_failure` or `status: queued` correctly finds
nothing and still gives you the wrong answer. Match on the empty runner:

```bash
gh api /repos/<owner>/<repo>/actions/runs/<id>/jobs \
  --jq '.jobs[] | select(.conclusion=="failure" and (.runner_name // "")=="") | .name'
```

Confirmed against `displayxr-browser-pvt` run `34167402094`, whose `plan` job died this way
when the September allowance ran out. **Do not confuse it with the other silent stall:** a
job stuck in `queued` *with* `runs-on` pointing at a self-hosted label means the runner pool
is down, not that billing stopped — opposite cause, opposite fix (see the orchestrator doc).

Reading the numbers — `gh api /orgs/{org}/settings/billing/actions` is **410 Gone**; use
`/organizations/DisplayXR/settings/billing/usage?year=&month=`. **Query an explicit month:**
the no-arg default returns a rolled-up view whose per-repo attribution disagrees with the
explicit query. Budgets: `/organizations/DisplayXR/settings/billing/budgets`.

### Branch protection / merging PRs
`main` is governed by a `main-protection` ruleset (same policy across all DisplayXR repos): required CI checks (`Runtime`, `Build`, `shell-path-guard`, `cnsdk-pin-guard`, and Linux's `Selftest`, `Service`, `Package`, `Linux Packaging`) **+ 1 required review**, with the **repo-admin role** and the **publish-bot** App as bypass actors. Implications when merging:
- **Non-admin PRs need 1 approving review.** GitHub **auto-merge does not exercise the admin bypass** — enabling `--auto` on an admin PR just stalls on `REVIEW_REQUIRED` even with green CI (verified). So auto-merge only completes once a review lands.
- **Admins merge review-free via the manual path only:** wait for green CI, then `gh pr merge <n> --admin` (the bypass fires on explicit merge, not on `--auto`).
- **Merge method — by what the commits ARE, not a blanket rule:** **rebase** (`--rebase --admin`) when the PR's commits are each a meaningful, self-contained step — a feature progression worth preserving in `main`'s history; **squash** (`--squash --admin`) when they're mostly a sequence of fixups/iterations on one change. A clean single-commit fix squashes to itself either way. (E.g. #878's two `feat` commits — add the force var, then make it authoritative — were rebased; #880's lone fix was squashed.)
- The publish-bot bypasses everything, so `versions-bump` mirrors and `/release` marker-commit pushes to `main` keep working.
- **Agent sessions cannot satisfy the review requirement, and that does not license a bypass.** Every Claude session on a dev box acts as the same GitHub account, so a PR one session opened cannot be formally approved by another (`gh pr review --approve` fails with "Can not approve your own pull request"). The gate is therefore structurally unsatisfiable for agent work, and `--admin` there is not a convenience: it removes the review gate. The rule (David, 2026-12-12, replacing the per-PR say-so of 2026-09-13): a session may merge **its own** PR with `--admin` without asking when every check has finished and passed (the bypass skips them, so read them), every Copilot and reviewer comment is answered, there are no conflicts or unmerged dependencies, and the change does not need a person to test or look at it (what people see on a 3D display, behavior on real hardware, a design). If any of that is in doubt, ask David and say what to check. Releases and other people's PRs still need his go. A comment from another session is welcome as evidence, but is not an approval.

#### Org access model (since 2026-12-07)
- **Leia staff get write through the `leia` team, never per-person grants.** A new person = add them to the team (they must be an org member first; an outside collaborator cannot join a team). **Every new DisplayXR repo must get `leia` = write** (`gh api -X PUT orgs/DisplayXR/teams/leia/repos/DisplayXR/<repo> -f permission=push`) — GitHub never adds teams to a new repo by itself. Not on the team on purpose: `displayxr-website`, `.github`, `displayxr-glasses-plugin`, `glTF-Sample-Assets`, the `*-ghsa-*` advisory fork. Non-Leia people (outside collaborators) keep per-repo grants.
- **Write never reaches `main` without David.** Org ruleset "Leia review gate (main)" (id 28983781) on every repo's default branch: a PR with 1 approving review, approval dismissed by a later push (last push must be approved), no force-push, no deletion. Bypass: the repo **admin role** (David — this is how agent "admin merge N" and doc-only pushes still work) and the **publish-bot** App. It excludes the repos whose automation pushes to `main` with `GITHUB_TOKEN`, which cannot bypass a ruleset: `displayxr-website` (sync-org.yml), `.github` (sync-profile.yml), plus the glasses mirror, glTF fork and the advisory fork. **A new workflow that pushes to `main` must use the publish-bot App token**, or it will be rejected.
- **Release tags are admin + publish-bot only.** Org ruleset "Release tags" (id 28983782) blocks creating/moving/deleting `v*`, `preview-*`, `pro-v*` tags for everyone else, since a tag fires a release in most repos. A workflow that creates such a tag must use the publish-bot App token.
- Org-wide rulesets layer on top of each repo's own `main-protection`; the strictest rule wins.

#### Copilot code review (org-wide since 2026-12-07)
Every non-draft PR into a DisplayXR repo's default branch gets **one automatic GitHub Copilot review when it opens** (org ruleset "Automatic Copilot code review", id 28957821; `review_on_push=false`, drafts skipped). What a session must do with it:
- **Read and answer every Copilot comment before asking David to merge**: fix it, or reply in the thread saying why not. Its findings are usually concrete (file:line + a scenario) and worth checking, but verify each before acting: it is a reviewer, not an oracle. Report what you fixed vs declined when you ask for "admin merge N".
- **It does not count as the required review** and never satisfies the `main-protection` rule above; the admin-merge rule is unchanged.
- **Pushes do not re-trigger it.** After a material change (or for a PR opened as a draft, or one opened before 2026-12-07), request it by hand: `gh pr edit <N> --add-reviewer @copilot`. A review lands in ~5–10 min; wait with `gh event listen --resource <pr-url> --event com.github.pull_request.review.submitted.v1 --timeout 15m`. Don't re-request in a loop: each review spends org AI credits.
- **A review whose body says "Copilot encountered an error: Your billing is not configured…" is a billing setup fault, not a code finding.** The org bills reviews to itself (Copilot policies → code review → "Organization"); a member licensed through several orgs also needs a personal "Usage billed to" entity (github.com/settings/copilot/features). Report it to David; don't treat the PR as reviewed.
- Spend is capped by an org budget on `copilot_ai_credit` ($150/month, hard stop). Seats are assigned per member (Copilot Business, "selected members"); outside collaborators need org membership first.

## Releasing

This repo IS the public runtime (no private→public mirror). A release is a `vX.Y.Z` tag → parallel Windows + macOS CI → GitHub Release with both installers (`DisplayXRSetup-*.exe`, `DisplayXR-Installer-*.pkg`) attached. (Test apps aren't packaged — CI compiles them as a check on `test_apps/` changes only, no artifacts.)

```
/release v1.2.1   # explicit            /release patch
/release minor                          /release major
```
`/release` pushes an **empty "Release vX.Y.Z" marker commit** to `main` and tags it (so the graph shows an obvious release boundary; every build derives its version from `git describe` via `cmake/DisplayXRVersion.cmake` (#1790: exactly the tag on a tag build, last release + `-<n>-g<sha>` after it, on every platform) — the marker carries no version content, so PR #353's drift vector stays dead; the marker's main-push CI short-circuits via the empty-diff → docs_only rule in `DetectChanges`), watches both CI workflows, writes curated notes, then waits for `BumpVersionsJsonOnTag` (ABI gate + `versions.json` bump + mirror to `displayxr-installer`). `/dxr-release` and `/installer-release` push the same marker commit to their target repos. macOS `.pkg` is a soft requirement (warns, doesn't block). Auto-bump regex is strict (`^v[0-9]+\.[0-9]+\.[0-9]+$`) so non-canonical tags are skipped. See `.claude/skills/release/SKILL.md`.

**Sibling release flows (NOT `/release` in this repo):**

| Component | Repo | How |
|---|---|---|
| Shell | `displayxr-shell-pvt` → `displayxr-shell-releases` | `/dxr-release` or `git tag` → `publish-shell-releases.yml` builds + cross-publishes + dispatches `versions-bump`. Auth via `displayxr-publish-bot` GitHub App (`.secrets/displayxr-publish-bot.pem` backup; see `.secrets/NOTE.md`). |
| Leia SR plug-in | `displayxr-leia-plugin` | `/dxr-release` → builds DLL + installer + dispatches `versions-bump` with ABI gate (ADR-020). |
| MCP framework | `displayxr-mcp` | `/dxr-release` → matrix build + dual-platform installers (`DisplayXRMCPSetup-*.exe` NSIS + `DisplayXRMCP-*.pkg` productbuild) + dispatches `versions-bump`. |
| Extension headers | `displayxr-extensions` | Auto-syncs from `src/external/openxr_includes/` on every push to main. No tag. Its `README.md` + `extensions.json` are **generated** from the headers joined to `docs/specs/extensions/index.json` (see below). |
| Standalone demos | `displayxr-demo-*` | `/dxr-release` → builds installer + dispatches `versions-bump`. |
| Meta-installer bundle | `displayxr-installer` | `/installer-release` or `workflow_dispatch` (NOT auto-fired). Chains every component installer. |

`/dxr-release` handles every sibling repo; `/installer-release` handles the bundle. Neither applies to this repo (use `/release` here).

**Release skills are hub-homed and symlinked — one source of truth, globally invocable.** `dxr-release` + `installer-release` live git-tracked **only** in this repo at `.claude/skills/` (alongside `/release`). They are NOT copied into the sibling repos. Both are *parameterized*, not cwd-detecting, so they're driven from this runtime hub:
- `/dxr-release <component> <version>` — e.g. `/dxr-release mcp v0.3.4`. Resolves component → repo, clones it to a temp dir, tags, watches CI + the dispatched `versions-bump.yml`, reports. Components: `shell`, `leia-plugin`, `mcp`, `gauss`.
- `/installer-release <version>` — fires `publish-bundle.yml` via `gh workflow run` against `displayxr-installer`; no local checkout needed.
- `/sync-website [--dry-run] [focus]` — **editorial** sync pass for `displayxr-website`. Mechanical facts (versions, demo cards, repo list, extension names) auto-sync via the website's `sync-org.yml` (direct-commit to its `main`); this skill handles the class-B *narrative* — surfaces new ADRs / repos / extensions / closed milestones and authors the matching roadmap/architecture/ecosystem prose into the site's hand-written TSX, opening a PR. Design: `displayxr-website/docs/org-sync.md`.

To make them invocable from *any* directory (not just a runtime checkout), `scripts/link-dxr-skills.sh` symlinks `.claude/skills/{dxr-release,installer-release,sync-website}` into `~/.claude/skills/`. **`setup-displayxr.{sh,bat}` runs this automatically**, so a fresh dev box gets it for free; on an existing box, run `./scripts/link-dxr-skills.sh` once (`--check` to inspect, `--unlink` to undo). The symlink means the bytes stay git-tracked here while being reachable globally — edit the canonical copy in this repo, never the symlink target. Windows: the `.bat` orchestrator uses `mklink /D` (needs the elevated terminal it already requires, or Developer Mode).

### versions.json — single source of truth
`versions.json` at the repo root is the canonical pin matrix consumed by `scripts/setup-displayxr.{sh,bat}` and mirrored byte-for-byte by `displayxr-installer`. Membership means **"the desktop orchestrator can install it as a released asset, OR a platform bundle pins it"** — so `displayxr-browser` is in it (Windows NSIS installer, own `HKLM` marker) while the Unity and Unreal plug-ins are deliberately out (a UPM `.tgz` / plugin folder is not installable that way; the website unions their versions in from GitHub instead). The second clause exists for two fields today. `camera_app` (DXR Camera, `DisplayXR/displayxr-camera`) is Android-only: one APK, in the Android tablet bundle and the Android installer app by default, with no desktop installer. And **`cnsdk_services` is Android-only, comes from the private vendor repo `LeiaInc/CNSDK`, and `setup-displayxr.{sh,bat}` never fetches it** — it pins the pair of CNSDK Android service APKs (`device-service-release-*.apk`, `headTracking-service-release-*.apk`) for the CI-assembled Android tablet bundle, downloaded with the existing `LEIALOFT_GITHUB_TOKEN`. It pins the **tag** (`v0.10.68`), not the CNSDK build string (`0.10.68+192.4e2202b`); the consuming workflow derives the build string from the downloaded artifact's filename + its `com.leia.cnsdk.FULL_VERSION` manifest meta-data, deliberately, so the full version is never hand-typed. **It must equal `CNSDK_TAG` in `.github/workflows/build-android.yml`** (same repo, same release, different assets — the runtime's own leia APK variant takes `cnsdk-android-*.zip` from it), which in turn must match the CNSDK the pinned `leia_plugin` was built against. The `browser` field carries **one** carve-out: it is **opt-in** (`--with browser`), never default, because it is a separate ~200 MB browser a user asks for by name (moving it into the default install is out of scope — browser-pvt#120 D4). Its tags used to be the second carve-out — `preview-X.Y.Z`, hence `versions-bump.yml` validating tag shape **per field** — but browser-pvt#120 retires that channel: the browser ships `vX.Y.Z` from **v1.0.0**, and the per-field `browser)` case now accepts **both** shapes so `preview-*` history and any in-flight preview release keep bumping. Nothing ever read the prefix (the pin goes to `gh release download` verbatim; the feed's only consumer compares the Chromium build and ignores the channel). **A component with no release has no field**: `ultraleap` (`displayxr-ultraleap`) and `tracking_open` (`displayxr-tracking-open`) are wired everywhere else (opt-in `--with ultraleap` / `--with open-tracking`, `versions-bump` gates on the input ABI / on both the viewer-tracking and input ABIs, schema-2 catalog items, `downstream-pins.json` `layout` tracks) but absent from `versions.json` (`leia_conversion` was too, until its first release added it), because a pin naming a tag that does not exist breaks `setup-displayxr` and `displayxr-installer`'s coverage check; the first release's dispatch **adds** the field (`scripts/apply_versions_bump.py`, `FIRST_RELEASE_FIELDS`). A field's existence does *not* enroll it in `DisplayXRBundle-*.exe` — `build-bundle.{sh,bat}` reads five pins by name. **Auto-bumped on every component release** (the dispatch flow above updates the matching field on `main` and mirrors to `displayxr-installer/main` within ~30 s via the publish bot). Two safety nets:
- **ABI gate** (`scripts/check_plugin_abi.py`) — on any `leia_plugin` bump and every runtime self-bump; if the plug-in's reported ABI ≠ runtime's `XRT_PLUGIN_API_VERSION_CURRENT`, the bump is skipped and a tracking issue auto-opens on `displayxr-leia-plugin`.
- **Drift guard** in `displayxr-installer`'s `publish-bundle.yml` — `assert-versions-in-sync` diffs the mirror against `runtime/main` before any bundle build.

Full spec: `docs/specs/runtime/versions-json-autobump.md`.

### Downstream pins — the other direction
`versions.json` records what siblings released; **`downstream-pins.json`** records where
they pin *the runtime* in their own sources (`DXR_RUNTIME_GIT_TAG` / `RUNTIME_REF`).
On a `v*` tag, `runtime-pin-bump.yml` opens repin **PRs** (never direct commits — a source
pin changes what compiles, so downstream CI must gate it). Bumps are **gated, not
tag-chasing**, and each track's gate is data (`bump_when` in the manifest): `abi` repins only
when `XRT_PLUGIN_API_VERSION_CURRENT` changed; `features` repins when a DP feature macro
(`XRT_*_HAS_*`), a vtable slot, or the ABI changed in the track's headers (leia's Linux and Android tracks,
Vulkan headers only); `layout` repins when any byte changed in the include closure of the
track's `layout_headers` (the Ultraleap provider, which shares raw `struct xrt_device` with
the runtime, ADR-063: a new field moves no macro, slot or ABI major); `manual` is never touched. A release that trips neither is skipped,
because a vendor's `installer/CMakeLists.txt` derives `MIN_RUNTIME_VERSION` from the pin, so
chasing patches would make its installer reject a runtime it works fine against. The ABI gate
alone is blind to ADR-020's append-only slot + macro, which ships at an unchanged ABI: ABI has
been 5 since v2.16.0, yet leia-plugin#264's `XRT_DP_VK_HAS_TRANSPARENCY_ACTIVE` code compiled
out at the old Linux pin until it was repinned by hand. Dry-run any pair of tags with
`scripts/downstream_pin_bump.py verdict --from vA --to vB --repo R --track T`. `pin-rot-canary.yml` weekly-checks
each pinned third-party SDK still resolves **and still unpacks `Include/`+`Lib/`** — a URL
check alone passes a pin that cannot build.

A third block, **`consumer_floors`**, covers what neither pin does: the oldest runtime a
*shipped* consumer still works on. The browser and the engine plug-ins never compile against
the runtime — they meet it over the wire — so their real coupling is the extension
`SPEC_VERSION`s they were built for. `drift_audit.py::check_consumer_floors` re-derives that
weekly (binary-searching release tags for the first one shipping each required spec) and
compares it against whatever minimum the consumer advertises. **Record where to look, never
the numbers** — they are read live from the consumer's headers, which is why this can't rot
the way `displayxr-browser`'s hand-typed `MIN_RUNTIME_VERSION` did (it claimed 2.2.3 while
needing v2.8.0). Spec: `docs/specs/runtime/downstream-pin-bump.md`.

### Release code-signing
CI builds are **unsigned** (contributors need no signing access). Signed
releases are produced by a **signing provider** — a repo named by the
`DXR_SIGN_REPO` **local env var** (this public repo hardcodes no provider path;
`export DXR_SIGN_REPO=<owner/repo>` on the release machine) that owns the EV cert
on a self-hosted runner and exposes `build-signed-release.yml` (build+sign a component) and
`sign-artifact` (sign a folder). The `/release`, `/dxr-release`, and
`/installer-release` skills dispatch it, download the signed artifact, and
replace the unsigned CI asset — so they run from **any OS** (no local Windows,
no local secret). Signing never gates publishing: if the provider is unreachable
the release ships unsigned; swap providers by setting `DXR_SIGN_REPO`. Full
spec: `docs/specs/runtime/release-signing.md`.

## Repos & issue routing

| Repo | Visibility | Contents |
|---|---|---|
| `displayxr-runtime` | Public | Runtime source + dev issues + CI. **This repo.** |
| `displayxr-runtime-legacy-mirror` | Public (archived) | Pre-deprivatize history; read-only. Old links auto-redirect. |
| `displayxr-shell-pvt` | Private | Shell source, dev issues, CI. |
| `displayxr-shell-releases` | Public | Shell installer releases (auto-published on tags) + user-facing bug reports. |
| `displayxr-leia-plugin` | Public | Leia SR DP plug-in source + `DisplayXRLeiaSRSetup-*.exe`. |
| `displayxr-conversion-open` | Public | Open-model conversion provider (ADR-053 P4) + `DisplayXROpenConversionSetup-*.exe`; pinned as `conversion_open`. The converter every install gets by default. |
| `displayxr-leia-conversion` | Public | Leia 2D-to-3D conversion provider (was inside the Leia SR plug-in) + `DisplayXRLeiaConversionSetup-*.exe`. Needs the NeurD runtime, which has its own installer. **No release yet**; field `leia_conversion` is added by its first release. |
| `displayxr-ultraleap` | Public | Ultraleap hands input provider (was `src/xrt/drivers/ultraleap/`) + `DisplayXRUltraleapSetup-*.exe`. Built at one exact runtime release (ADR-063). **No release yet**; field `ultraleap` is added by its first release. |
| `displayxr-tracking-open` | Public | Open camera tracking provider: one binary registered as the viewer-tracking provider `open-tracking` and the hands input provider `open-tracking-hands` (webcam, open models) + `DisplayXR-OpenTracking-*.pkg` (macOS) / `DisplayXROpenTrackingSetup-*.exe` (Windows, coming). Opt-in (`--with open-tracking`): it opens a camera. Field `tracking_open` is added by its first release that dispatches a bump. |
| `displayxr-extensions` | Public | OpenXR extension headers, auto-synced from this repo. |
| `displayxr-demo-*` | Public | Standalone demos (independent evolution; no source-mirror). |
| `displayxr-browser-pvt` | Private | Chromium fork source that weaves glasses-free inline 3D (`XR_DXR_weave`): patch series, build lanes (`build-box*.yml`, `pipeline.yml`), scripts, internal docs, Android keystore. Windows + Android. Dev issues here. Mirrors the shell split (`displayxr-shell-pvt` → `displayxr-shell-releases`). |
| `displayxr-browser` | Public | **Keeps its name** (load-bearing: `versions.json[browser]`, `install-android-bundle.sh --links`, and tester install URLs all resolve against it). Holds the `v*` releases + assets (`DisplayXR-Browser-Setup-X.Y.Z.exe`, `DisplayXR-Browser-X.Y.Z-android-arm64.apk`), user-facing issues, public-safe docs. The Developer-Preview channel (`preview-*` pre-releases, `…-Browser-Preview-*` assets) is retired at **v1.0.0** — browser-pvt#120. Published by `displayxr-browser-pvt`'s tag-triggered `publish-browser-releases.yml` via `/dxr-release browser vX.Y.Z`; pinned in `versions.json` as `browser`. |
| `displayxr-unity` | Public | Unity engine plug-in (UPM package `com.displayxr.unity`); dev issues here. Coupled to the runtime only by the OpenXR extension wire protocol. |
| `displayxr-unity-samples` | Public | Unity sample projects (birp-multipass, urp/hdrp-singlepass-ui, desktop-avatar) + a single shared NSIS installer. Signed `v1.0.0` ships 4 per-sample installers. **Releases are NOT in `versions.json` / the meta-bundle / `/dxr-release`.** Consolidates the four **archived** `displayxr-unity-test*` repos (now redirect). |

**Issue rules:** runtime dev issues → this repo; shell dev issues → `displayxr-shell-pvt`; user-facing shell bugs → `displayxr-shell-releases` (triage → file dev issue on shell-pvt if actionable). Never dual-create across repos. External contributors PR directly against this repo.

**Demo-repo dev-build rule (when working in `displayxr-demo-*` from this hub).** Each demo's Windows/macOS dev-build scripts must **auto-provision the OpenXR loader**, pinned to the same spec rev as that repo's vendored `openxr_includes/` headers (`XR_CURRENT_API_VERSION`) — never hardcode an SDK path (`C:/dev/openxr_sdk`, `C:/VulkanSDK/<ver>`); Vulkan comes from the `VULKAN_SDK` env. Keep three pins equal per repo: CI (`build-windows.yml`) == dev script == header rev. This is a **dev clone-and-build** concern only — released installers always provisioned the loader via CI, so they were never affected. `displayxr-demo-mediaplayer` is the reference (CMake `FetchContent`); avatar/gaussiansplat/modelviewer/earthview were retrofitted (mid-2026) after shipping with hardcoded paths. Each demo's own `CLAUDE.md` carries this rule.

## Running & testing locally

### Running without installing
```bash
# Linux / macOS
XR_RUNTIME_JSON=./build/openxr_displayxr-dev.json ./your_openxr_app
```
```cmd
:: Windows — non-elevated terminal (see caveat)
_package\run_cube_handle_d3d11_win.bat
```
**Elevated-terminal caveat:** the bundled Khronos `openxr_loader.dll` (1.1.38 and 1.1.43) silently ignores `XR_RUNTIME_JSON` in elevated/admin processes and falls back to `HKLM\Software\Khronos\OpenXR\1\ActiveRuntime`. Use a non-elevated terminal, or push the rebuilt DLL to Program Files.

**In-process D3D11 weaves through the hub by default on a cross-adapter (hybrid) box (#2317 step 2, ADR-059).** A plain window-bound `_handle` D3D11 session presents from `comp_hub_d3d11` (on one adapter too since ADR-059 Amendment 4, with DIRECT ingress — on one GPU no in-process route copies a frame by default; a session that still does logs `SAME-ADAPTER BRIDGE`); `DXR_HUB=0` is the kill switch back to the tier's own legs (for A/B and oracle native arms — an old recipe that leaves `DXR_HUB` unset for its "native" arm now measures the hub). Each session logs one `hub placement: hub=1 … | hub=0 reason=<token>` line. **In-process D3D12 on a hybrid box follows since #2375** (the #1264 reroute onto the same hub, `reason=hybrid_reroute_default_on`); `DXR_SPLIT_D3D12_HYBRID_REROUTE=0` is its per-route kill switch back to the own-legs #918 split, and `DXR_HUB=0` kills it too unless the route knob is set.

**Which DLL loaded?** Every `xrCreateInstance` logs a WARN line near the top of `%LOCALAPPDATA%\DisplayXR\DisplayXR_<exe>.<pid>_<ts>.log` — search `loaded from:` for the authoritative path. Full dev-iteration reference: `docs/getting-started/building.md`.

After a rebuild, push binaries to `C:\Program Files\DisplayXR\Runtime` with **`scripts/push-runtime-pf.sh`** — never hand-copy. A *partial* copy (e.g. service exe updated, client DLLs not) arms a time bomb: the client↔service git-tag gate rejects every `xrCreateInstance` from the moment the service next restarts, and every app goes black with no obvious cause. The script copies the full set (excluding the shell + preserving the installed MCP adapter), verifies both tags match, and restarts the service immediately so a mismatch can never lie dormant. Only run the installer when the installer itself changed.

**From-source builds need a registered display processor (Windows).** Windows plug-in discovery is **registry-only** (`HKLM\Software\DisplayXR\DisplayProcessors`) — there's no adjacent-dir / `XRT_PLUGIN_SEARCH_PATH` fallback like POSIX has. `build_windows.bat` builds the sim-display plug-in DLL but does **not** register it, so a pure from-source runtime finds no DP and `xrt_instance_create_system` fails (`XRT_ERROR_DEVICE_CREATION_FAILED` / app "Failed to initialize OpenXR"). Register the freshly-built (ABI-matched) plug-in once, from an **elevated** prompt:
```bat
scripts\register_dev_plugin.bat            REM dev sim-display (fallback, no hardware)
scripts\register_dev_plugin.bat leia C:\path\to\DisplayXR-LeiaSR.dll   REM dev Leia plug-in (ProbeOrder 50)
scripts\register_dev_plugin.bat list       REM displayxr-cli dp list
```
A from-source runtime that's **ahead of the released ABI** will ABI-reject an *installed* (released) vendor plug-in — register your **dev-built** plug-in instead. (POSIX dev builds don't need this: the loader finds plug-ins next to the runtime.)

### Headless diagnostics (`displayxr-cli`)
`displayxr-cli` runs the runtime **without a compositor/GPU/window** — it exercises the real plug-in discovery + display-processor path in-process (`target_instance_no_comp`), so it's the fastest way to check "did the runtime start, find a DP, and get sane display info?" without launching an app.
- `displayxr-cli selftest` — asserts a DP-backed head device exists, a vendor plug-in is active (the loader rejects ABI-mismatched plug-ins, so this *is* an ABI check), and display dims are **proven** — equal to `EnumDisplaySettingsW`'s current mode, not just non-zero — plus that the process is per-monitor DPI aware (#1201; every DisplayXR executable embeds `src/xrt/targets/common/dpi_aware.manifest`, and an unaware process reads DPI-virtualised geometry). Strict exit code; this is what the CI gate runs.
- `displayxr-cli status [--json]` — the ADR-051 display status snapshot: one row per screen (claim, native vs desktop mode, metres, roles, live tracking, bound DPs, warnings as data) plus the live windows; from the service over DIAG IPC when reachable (non-elevated on Windows), else headless and labelled `source: headless`. `status --watch [--interval ms] [--json]` holds one DIAG connection and prints only when the service's `topology`/`status` generation moves (one NDJSON line per change with `--json` — what the DXR Dashboard and MCP `get_status_snapshot` consume).
- `displayxr-cli dp use <id> --screen <key>` — per-screen display-processor preference (per-user, no admin; `--machine` = HKLM): e.g. sim-display on one Leia panel, leia-sr on the other. Keys from `dp list` / `displays --claims` (`<PNP>-<PROD>-<SERIAL>[@DISPLAYn]`); `dp reset --screen <key>|all`. A running service re-probes at once: a secondary screen's segment DP follows live, the primary screen at the next session (display-dashboard §12). On the primary screen only the weaving DP moves: its 3D-mode table (`dp mode list`, `mode_3d`) stays the head device's (active plug-in's) even after a restart, and `mode_3d.reason` says so; only a global `dp use <id>` changes it (ADR-066 C1.3).
- `displayxr-cli report [--json] [--zip <path>]` — the one-click support report: `status` + `info` + `runtime status --json` + install markers (Leia SR platform, DisplayXR Browser) + `catalog list --installed` + every `<class> list --json` + the newest logs, built in-process and **redacted** (profile path, user, host, keys/tokens); `--zip` adds the log files, newest first, 5 MB in all. Pure half (redaction, budget, zip) in `cli_report.c`, unit-tested by `tests_cli_report`.
- `displayxr-cli info` — bug-report dump: runtime version/git-tag, plug-in ABI, active plug-in identity + display info (dims, viewer, eye-tracking modes), and the Windows `ActiveRuntime` value.
- `displayxr-cli catalog <list|show|install|uninstall|update|outdated> [--json]` — the DisplayXR Catalog (ADR-064), a thin front end over the install engine `dxr-get` (it holds no catalog, signature or download logic; the engine's exit codes pass through, plus 60 = no engine, 61/62/63 = did not start / timed out / unexpected output, 64 = not from this CLI, 65 = engine not trusted for an elevated start). Windows and Linux (ADR-064 step 5, #2961; macOS exits 60). `install`/`uninstall`/`update` hand every item to the engine in one call and start **the engine** elevated (one UAC prompt per command; Linux: one pkexec prompt, or run it as root with sudo) only for items that answered 50, only from a terminal or with `--elevate`, and only when the engine is trusted: on Windows `dxr-get.exe` Authenticode-signed by a first-party signer (the list in `src/xrt/targets/get/get_signers.h`), on Linux `dxr-get` a root-owned file only root can replace (the `.deb`'s `/usr/lib/displayxr/bin/dxr-get`); exit 65 otherwise; `--allow-unsigned-engine` is for dev builds, which CI's unsigned binaries are. On Linux the engine installs `installer.kind: deb` assets with `apt-get`, checks each asset's detached Ed25519 `<asset>.sig` against the publisher's `signers.linux-x86_64` (one first-party key, `ab667d39`, held by the signing provider; the model builder's `.deb` is the first Linux asset, and schema 2 is published, so a generator change merged to `main` goes live), and keeps receipts in `/var/lib/displayxr/catalog/`. The elevated engine's messages come back through a named pipe the CLI owns (`dxr-get --log-pipe <token>`; the engine takes no path to write to), and a several-item run whose per-item results cannot be read is refused (61) or reported as unknown (63), never guessed. **The runtime itself is never installed or updated from the CLI** (`--no-runtime` always; `install|update runtime` and `--allow-runtime` exit 64): `dxr-get.exe` runs from the directory the runtime installer must replace. The engine path is never taken from the environment. Reference: `docs/specs/runtime/dxr-get.md` § *displayxr-cli catalog*.
- `displayxr-cli runtime <status|list|activate|restore>` — the OpenXR runtime switcher (supersedes the retired `DisplayXRSwitcher.exe`, #378; an orphaned copy may still sit in Program Files on upgraded boxes — ignore it, the installer now sweeps it). `status` resolves the **full loader precedence chain** (`XR_RUNTIME_JSON` → HKCU → HKLM, × 64-bit/WOW6432Node) and flags each conflict; `list` enumerates every runtime on the box **including ones that never registered in `AvailableRuntimes`** (it sweeps the filesystem too — a registry-only switcher is blind to a competing runtime that grabbed `ActiveRuntime` without registering, which is exactly how a hijack goes undiagnosed); `activate [<manifest>]` writes **both registry views**, clears the HKCU shadow, and self-registers in `AvailableRuntimes`; `restore` hands the key back. **`selftest` fails with `active_runtime — HIJACKED` when another runtime holds the key** (absence never fails, so CI and from-source boxes stay green).

**ActiveRuntime is machine state the installers own, and re-asserting it is install-time only.** The runtime installer writes it (both views + `AvailableRuntimes`), and the **bundle re-asserts it unconditionally — including on the version-skip path**, because otherwise a repair run over an intact, current install never re-runs the runtime sub-installer and so never repairs a hijacked key (same failure shape as #1233: a registry marker is not evidence of correct state). DisplayXR deliberately does **not** re-assert at logon or on a timer — that is the SteamVR/Oculus land-grab pattern and it would break running a competing runtime on purpose. Detection + a one-click fix is the contract.

Both use registry discovery on Windows (so they pick up whatever plug-in is installed — Leia SR or sim-display), `XRT_PLUGIN_SEARCH_PATH` on POSIX.

### Simulating eye tracking without hardware
sim_display honestly advertises **no** eye tracking (per-mode `has_tracking=false`, `supportedModes=0`) — `displayxr-cli dp set sim-display TRACKING 1` (per user, next session; or `DXR_DP_SIM_DISPLAY_TRACKING=1` in the hosting process's env, which always wins) re-enables MANUAL_BIT + tracked 3D modes, and `TRACKING_PERIOD_MS` = N square-waves `is_tracking` to exercise tracking-loss edges + `XrEventDataEyeTrackingStateChangedDXR` (look for `OXR EVENT: Eye tracking state changed` WARN lines). Works in-process and via `XRT_FORCE_MODE=ipc`. The old `SIM_DISPLAY_FAKE_TRACKING=1` / `_PERIOD_MS` env names stay aliases for one release (N3c, ADR-054 decision 7 — every sim-display knob is now a setting: `dp options sim-display`). Contract: `docs/specs/vendor/eye-tracking-modes.md`; design: ADR-022.

**A moving viewer without hardware goes through the viewer-tracking provider class** (ADR-054 N6, spec `docs/specs/runtime/tracking-provider-discovery.md` §8): `displayxr-cli tracking set sim-tracking ENABLE 1` (or `DXR_TRACKING_SIM_TRACKING_ENABLE=1`) drives `xrLocateViews` from a scripted head (`SOURCE=script`, `SCRIPT=sweep|offset`), or with `SOURCE=webcam` from a real webcam face tracker (#1855, moved here from sim_display) that also publishes the camera-space block for calibration. The webcam needs a face estimator built in (`-DXRT_SIM_WEBCAM_ESTIMATOR=onnx`; the default build ships the stub and the provider declines). sim_display's own `WEBCAM_TRACKING` (legacy `SIM_DISPLAY_WEBCAM_TRACKING`) still works for **one release** as a deprecation alias over the same core — sim_display then tracks itself (OWN-like, MANAGED) and logs one WARN pointing to `sim-tracking SOURCE=webcam`.

**A stylus without hardware:** `sim-stylus` (MX Ink profile, dominant hand; `ENABLE 1`) scripts a pen (`MODE=draw|hover`) or, on Windows, `MODE=mouse` makes the desktop mouse the pen over the panel's monitor while Scroll Lock is on (`GATE=none` = always): left button = tip on the glass, PageUp/PageDown = hover height. Keys + settings: `displayxr-cli input options sim-stylus`, `docs/guides/input-provider-onboarding.md` §15.

### Windows test apps
`scripts\build_windows.bat test-apps` builds apps and generates run scripts in `_package/` that set `XR_RUNTIME_JSON` to the dev build.

| App | Run script |
|---|---|
| cube_handle_d3d11_win | `_package\run_cube_handle_d3d11_win.bat` |
| cube_hosted_d3d11_win | `_package\run_cube_hosted_d3d11_win.bat` |
| cube_handle_d3d12_win | `_package\run_cube_handle_d3d12_win.bat` |
| cube_handle_gl_win | `_package\run_cube_handle_gl_win.bat` |
| cube_handle_vk_win | `_package\run_cube_handle_vk_win.bat` |

**Forcing the IPC/service path (easiest way to exercise IPC without a workspace controller).**
By default `handle`/`hosted` apps run **in-process** (local compositor, app- or
runtime-owned window) — a running `displayxr-service.exe` does *not* by itself
make an app an IPC client. To put **any** existing app on the IPC path, start the
service and launch the app with `XRT_FORCE_MODE=ipc` (read by the runtime DLL):
```cmd
_package\bin\displayxr-service.exe                            REM D3D11 service compositor
set XRT_FORCE_MODE=ipc && test_apps\build\bin\cube_handle_d3d11_win.exe
```
The app then creates a `client_d3d11_compositor` (`server-creates-swapchain`
model), `is_service_mode` flips true, and `is_*_native_compositor` stays false —
so e.g. `xrCaptureAtlasDXR` routes through the IPC branch, not the in-process
one. (`XRT_FORCE_MODE=ipc` must be set process-level via the env, not the run
script, since the DLL has its own static-CRT environment block.)

**The service reads its OWN environment, not the client's.** Under forced IPC the
process doing the composition is `displayxr-service.exe`, which auto-starts from the
HKLM `Run` key with the *logon* environment — so any `DXR_*` knob you set on the
client (`DXR_LEGACY_CAMERA_RIG`, `DXR_ATLAS_CAPTURE_RAW_ALPHA`, `DXR_SPLIT_SAME_ADAPTER`,
…) silently does not reach it, and a forced-IPC CTS run is judged against the service's
default 60° rig while the client asked for 100°. Benign for a silhouette (QuadOcclusion),
wrong for anything judged on position or size (Subimage's grid, the gradient rects) — a
false FAIL there looks exactly like a compositor bug. To put a knob in the service, stop
it and relaunch it from a `.bat` that sets the env, via `explorer.exe <bat>` so it stays
Medium-integrity (an elevated harness's child would not match the clients). Same trap
class as the caveat above: a knob set on one process while another does the work. The
same holds for **sim_display's settings** (`DXR_DP_SIM_DISPLAY_*` / `SIM_DISPLAY_*`:
`OUTPUT`, `START_3D`, `FORCE_MODE`, …): in a client's environment they do not reach the
service's display driver — use `displayxr-cli dp set sim-display <KEY> <value>` and
restart the service.

### macOS test apps
Copy binaries to `_package/DisplayXR-macOS/bin/`. Generated `run_*.sh` set `XRT_PLUGIN_SEARCH_PATH=$DIR/lib/displayxr/plugins` so the dev tree's `DisplayXR-SimDisplay.dylib` (+ `200-sim-display.json`) is discovered without touching `~/Library/Application Support/`.

| App | Run script |
|---|---|
| cube_handle_vk_macos | `run_cube_handle_vk.sh` |
| cube_handle_metal_macos | `run_cube_handle_metal.sh` |
| cube_handle_gl_macos | `run_cube_handle_gl.sh` |
| cube_texture_metal_macos | `run_cube_texture_metal.sh` |
| cube_hosted_metal_macos | `run_cube_hosted_metal.sh` |
| cube_hosted_legacy_metal_macos | `run_cube_hosted_legacy_metal.sh` |

### Workspace controllers
A **workspace controller** is a separate process that owns the multi-app spatial workspace (window placement, focus, layouts, app launching) on top of the service's compose path. It is a *process contract over IPC*, not a component class (ADR-054 §2): it registers under `WorkspaceControllers\<id>` on Windows (HKLM) or as a per-user `WorkspaceControllers/<id>.json` manifest on macOS / Linux, and the service spawns it on demand. **This repo builds no controller binary and owns no specific workspace app** — the DisplayXR Shell is one registered controller, released as installers from `displayxr-shell-releases` (Windows, macOS, Linux); third-party verticals register the same way. Contract, discovery roots and lifecycle: `docs/specs/runtime/workspace-controller-registration.md`; an Android reference controller lives at `test_apps/workspace/workspace_controller_android`.

**Orchestration topology (who starts whom).** `displayxr-service` is the **always-on orchestrator** — on Windows it auto-starts at logon (`HKLM\…\Run\DisplayXR Service`) and runs as a tray daemon; on macOS a LaunchAgent starts it; on Linux it is socket-activated (`displayxr.socket`). *It* spawns the registered controller **on demand** via the configured hotkey, **Ctrl+Shift+Space** by default — Ctrl+Space until 2026-10-26, changed because the service's low-level hook beat every app that binds it; macOS: fixed Control+Shift+Space, Control not Command (`displayxr-cli workspace set <id> --hotkey …`, `workspace launch <id>`, `workspace list --json`; `src/xrt/targets/service/service_orchestrator.c`; POSIX: `posix_spawn("<binary> --service-managed")` with `DISPLAYXR_WORKSPACE_SESSION=1` in the environment). So the service is the long-lived root; the controller is an on-demand child. (**The WebXR bridge and its :9014 trampoline are gone** — retired with the bridge itself, #1180 / ADR-035 Amendment 1. `grep -rn 9014 src/` returns nothing; older notes describing that child are stale.) **Do not kill the service as part of test cleanup** — tearing down the controller + client apps is fine, but leaving the service down breaks on-demand orchestration until next logon (Windows: restart it non-elevated via `explorer.exe "…\displayxr-service.exe"`). A controller launched directly from a terminal may start the service itself as a *fallback*; that is the controller's behaviour, not the runtime's. Full as-built map incl. supervision gaps (no job objects on spawned children, #969): `docs/architecture/service-architecture.md`.

A controller's own launch flags, key bindings and launcher UI are that controller's documentation, not this repo's.

## Autonomous capture & debugging

### Windows compositor screenshot (preferred)
The D3D11 service compositor file-triggers a capture of what it is about to present (reads the D3D11 textures directly — no DPI/PrintWindow issues). One trigger, **two files**, on both the direct single-client path (`pipeline_default_policy_render()`) and the compose path under a workspace controller (`multi_compositor_render()`), each just before its `Present()`:

| file | what it is | device |
|---|---|---|
| `%TEMP%\workspace_screenshot.png` | the presenter's back buffer, **post-weave**, pre-Present — the pixels the panel scans out (lenticular pattern when a viewer is tracked in 3D; the DP's 2D fallback + view-cone halo when nobody is) | the **output** adapter (`svc_out_device`) — under the weave-on-scanout split that is the iGPU, not the render GPU |
| `%TEMP%\workspace_screenshot_atlas_<views>_<cols>x<rows>.png` (e.g. `_atlas_2_2x1.png`) | the composed atlas the DP consumed, **pre-weave** | the render adapter |

```bash
rm -f /c/Users/SPARKS~1/AppData/Local/Temp/workspace_screenshot*.png
touch "/c/Users/SPARKS~1/AppData/Local/Temp/workspace_screenshot_trigger"
sleep 3; ls /c/Users/SPARKS~1/AppData/Local/Temp/workspace_screenshot*.png   # then Read them
```
**The present-owner weave route (`XR_DXR_weave`, the DisplayXR Browser) never presents, so the trigger above never fires for it.** It has its own trigger (#2289, the Windows twin of the POSIX weave engines' #2207), same names as the macOS/Linux table below, read in the **service's** `%TEMP%`: `displayxr_atlas_trigger` or `displayxr_atlas_trigger.<client-exe>` (e.g. `.chrome`, checked first) → `displayxr_atlas[.<exe>].input.png` (the caller's submitted buffer, best effort), `displayxr_atlas[.<exe>].png` (the DP input with the lifted rects written in — the ADR-058 late-synthesis oracle) and `displayxr_atlas[.<exe>].woven.png` (the output the caller presents); a `.projection` trigger writes the DP input alone. One WARN `#2289 weave capture:` names the files; alpha is written as submitted.

**An in-process texture-class session (client-presents: `_texture`, the ADR-060 texture target) presents nothing either**, so the service trigger above never fires for it; it answers the in-process trigger instead (`%TEMP%` of the app, `displayxr_atlas_trigger[.<exe>]`): `displayxr_atlas[.<exe>].png` is the DP input (the atlas) and `displayxr_atlas[.<exe>].woven.png` the app's shared texture as the app is about to present it, on the D3D11, D3D12 and Vulkan tiers' own legs (#2421, one WARN `#2421 texture capture:`) and on the hub route (`DXR_HUB=1`, #2380, WARN `#2342 hub capture`). Before #2421 the native legs consumed the trigger and wrote nothing.

The post-weave file is presenter-sized: full panel under a workspace controller, but the app's **window** size for a windowed single client (a 1280×720 PNG from a 1312×808 window is correct, not a failure). Every outcome logs a WARN in the service log — `[dxr_diag_dump_tex] #73 diag: wrote …workspace_screenshot.png (WxH …)` and `[comp_d3d11_service_capture_frame] capture_frame: prefix=… written=0x… used=WxH (atlas=WxH)` on success, `workspace_screenshot: post-weave dump SKIPPED — …` when the compose path had no weave that tick. Those lines are the discriminator when "no screenshot appeared": present → you are looking for the wrong filename; absent → the pipeline never reached the capture site (the trigger is consumed before `Present()`, so a non-presenting pipeline writes nothing and logs nothing — treat that as a datum). Verified working with the weave-on-scanout split engaged on the hybrid box (2026-09-18). %TEMP% screenshot artifacts are pre-authorized for read/write. Screenshots taken during eye-tracking warmup may miss UI — when correctness depends on visuals, ask the user to eyeball the live display.

### macOS test-app pixels
`screencapture`/`CGWindowListCreateImage`/`osascript keystroke` all need TCC permissions the harness lacks. Instead dump from inside the app via `stbi_write_png` (forward-declare `extern "C" int stbi_write_png(...)` at file scope of the `.mm`, dump on a frame-counter gate ~120 — HUD strings are throttled to ~2 Hz so frame-0 dumps are blank). Preferred: the metal + GL compositors poll `/tmp/dxr_atlas_trigger` and write the composited content region (post per-tile, pre DP) to `/tmp/dxr_atlas.png`:
```bash
rm -f /tmp/dxr_atlas.png /tmp/dxr_atlas_trigger
_package/DisplayXR-macOS/run_cube_handle_metal.sh > /tmp/log 2>&1 &
sleep 4 && touch /tmp/dxr_atlas_trigger && sleep 2
pkill -f cube_handle_metal_macos   # then Read /tmp/dxr_atlas.png
```

**`vk_native` HAS a file-trigger capture too — but at a DIFFERENT path, and that
mismatch is the trap.** (This line used to read "vk_native has no trigger yet"; it
was stale, and it cost a session a redundant port before the existing one was
found. Verified working 2026-09-21: a 287,637-byte PNG from `cube_handle_vk_macos`.)
The Vulkan compositor goes through the shared `u_capture_intent` machinery
(`u_capture_intent_poll` → `vk_native_dispatch_capture`), which resolves its
directory from **`$TMPDIR`** — and on macOS `$TMPDIR` is a *per-user*
`/var/folders/...` path, **not** `/tmp`. So:

| backend | trigger | output |
|---|---|---|
| Metal, GL | `/tmp/dxr_atlas_trigger` | `/tmp/dxr_atlas.png` |
| vk_native | `$TMPDIR/displayxr_atlas_trigger` | `$TMPDIR/displayxr_atlas.png` |
| Linux service weave engine (`XR_DXR_weave`: the DisplayXR Browser, weave probes) | the **service's** `$TMPDIR/displayxr_atlas_trigger` (or `…_trigger.<client-exe>`) | `displayxr_atlas.input.png` (caller's buffer) + `displayxr_atlas.png` (DP input, lifted views in) + `displayxr_atlas.woven.png` (post-weave) |
| macOS service weave engine (`XR_DXR_weave`, vk and Metal backends) | same as Linux: the **service's** `$TMPDIR` (a `/var/folders/...` path unless you set it) | same three files |
| Android weave engine (`XR_DXR_weave`, #2501) | `/sdcard/Android/data/<runtime-pkg>/files/displayxr_atlas_trigger.<client-pkg>` (`adb shell touch`; `debug.dxr.capture_dir` overrides the dir, logged once as `weave capture (#2501): capture dir`) | the same three + `displayxr_atlas.<client-pkg>.overlay.png` (the v4 2D layer as received); `adb pull` them. Raw alpha: `setprop debug.xrt.DXR_ATLAS_CAPTURE_RAW_ALPHA 1` before the runtime starts |

```bash
rm -f "$TMPDIR/displayxr_atlas.png" "$TMPDIR/displayxr_atlas_trigger"
_package/DisplayXR-macOS/run_cube_handle_vk.sh > /tmp/log 2>&1 &
sleep 4 && touch "$TMPDIR/displayxr_atlas_trigger" && sleep 2
pkill -f cube_handle_vk_macos   # then Read "$TMPDIR/displayxr_atlas.png"
```
`vk_native` also honours `…_trigger.projection` (projection-only), the per-exe
suffixes, and MCP / `xrCaptureAtlasDXR` — see `u_capture_intent.h`. Touching the
Metal/GL path while running a Vulkan app looks exactly like a broken capture: the
trigger file simply stays on disk, unconsumed. **Do not unify the two paths
casually** — the Metal/GL names are baked into existing recipes and notes.

The **service weave engines** on desktop Linux (`comp_multi_weave_linux.c`, #2207)
and macOS (`comp_multi_weave_macos.c` over its vk / Metal backends, #2470)
use the same `u_capture_intent` names, but they run in `displayxr-service`, so
the trigger goes in the **service's** `$TMPDIR` (set it explicitly on a dev
service). A per-client trigger names the **client's** executable, not the
service's: `displayxr_atlas_trigger.chrome` / `.weave_probe_vk_linux` /
`.weave_present_vk_macos` → `displayxr_atlas.<exe>{.input,,.woven}.png`. A POST
trigger writes all three stages; `.projection` writes only the DP input
(`displayxr_atlas[.<exe>].projection.png`). One WARN per capture
(`weave capture (#2207)`; on macOS it also names `backend=vk|metal`). MCP /
`xrCaptureAtlasDXR` do **not** reach this route. Details:
`src/xrt/compositor/multi/comp_multi_weave_capture.h`.

**Alpha is forced opaque by default in every capture** (`u_image_force_opaque_rgba8`,
issue #425: undefined swapchain alpha otherwise renders the PNG black). That is right
for eyeballing and **wrong for an oracle** — any check on the atlas's alpha channel
(e.g. the OpenXR §10.6.2 opaque-cover rule, where 0 means unfixed and 255 means fixed)
reads 255 either way and cannot fail. Set **`DXR_ATLAS_CAPTURE_RAW_ALPHA=1`** to write
the true alpha (vk_native + Metal today).

### Crash debugging (procdump + cdb)
```bash
# Capture (download procdump64.exe from https://live.sysinternals.com/procdump64.exe)
procdump64.exe -accepteula -e -ma -x . path/to/app.exe
# Analyze (cdb ships with WinDbg)
CDB="/c/Program Files/WindowsApps/Microsoft.WinDbg_.../amd64/cdb.exe"
"$CDB" -z crash.dmp -c ".ecxr; kP 15; q"        # stack
"$CDB" -z crash.dmp -c ".ecxr; ub ADDR L15; q"  # disasm backwards from return addr
"$CDB" -z crash.dmp -c ".ecxr; dqs ADDR L20; q" # dump memory / vtable
```
Release builds lack PDBs — use `ub` to find the calling pattern (`mov rax,[rbx+offset]; call rax` = vtable call) and cross-reference the offset with struct defs. Common patterns: `call rax` with `rax=0` → null fn pointer in a vtable/dispatch table; VK dispatch nulls → app's device missing extension fns (use `submit_fallback`); `ACCESS_VIOLATION writing 0x0` at `0x0` → call through null fn pointer; crash in `DisplayXRClient.dll` without symbols → use `DisplayXRClient+OFFSET`.

## Conventions

### Debug logs (`docs/reference/debug-logging.md`)
- `U_LOG_W` (WARN) only for one-off init/error/lifecycle events.
- `U_LOG_I` (INFO) for recurring/throttled diagnostics — but aux INFO is dropped from the hot path, so its absence ≠ "didn't run".
- **Never** add per-frame `U_LOG_W` — massive log bloat.

### Other skills
- `/ask-gpt` — read-only code analysis report, and image generation (GPT-Image-2.5), via OpenAI (`~/.claude/skills/ask-gpt/SKILL.md`). Replaced `/ask-gemini`, removed 2026-09-15.
- `/new-displayxr-app <name> [class=] [api=] [platform=]` — scaffold a new app correct-by-construction (clones the nearest `cube_*` reference, drops manifest + per-app CLAUDE.md, wires CMake, lints). Backed by `docs/guides/displayxr-app-rules.md`.

### Writing / checking a DisplayXR app
The authoring invariants live in `docs/guides/displayxr-app-rules.md` (INV-* rules for views, swapchain tiling, color, capture, manifest/logos, workspace + the `F-*` OpenXR foundations). Lint any app against them with `python3 scripts/check_displayxr_app.py <app-dir>` (`--list-rules` for the catalog) — run it before calling an app done.

## Documentation index

See `docs/README.md` for the full index. By task:

| When you need to… | Read |
|---|---|
| Layer boundaries (what goes where) | `docs/architecture/separation-of-concerns.md` |
| Build a workspace controller (a spatial shell or a vertical) | `docs/specs/runtime/workspace-controller-registration.md` |
| Add a new display vendor | `docs/guides/vendor-plugin-onboarding.md` → `docs/reference/xrt_plugin_iface.md` + `docs/specs/runtime/plugin-discovery.md` |
| Add a new input device (controller, stylus, hands, tracker) as an input-provider plug-in | `docs/guides/input-provider-onboarding.md` → `docs/reference/xrt_input_plugin_iface.md` + `docs/specs/runtime/input-provider-discovery.md` |
| `xrt_plugin_iface` callbacks | `docs/reference/xrt_plugin_iface.md` |
| Multiview tiling / atlas layout | `docs/specs/runtime/multiview-tiling.md` |
| Array (layered/SPI) vs tiled swapchains — first-class on all backends | `docs/adr/ADR-032-array-layered-swapchains-first-class.md` → `docs/specs/runtime/swapchain-model.md` |
| Extension API (display_info, window bindings) | `docs/specs/extensions/XR_DXR_display_info.md` |
| Why an architectural decision was made | `docs/adr/` |
| Write / scaffold / lint a DisplayXR app | `docs/guides/displayxr-app-rules.md` (+ `/new-displayxr-app`, `scripts/check_displayxr_app.py`) |
| Change what the Windows installer offers or downloads (the catalog-driven component page, `/COMPONENTS=`, offline behaviour, the bundle plan) | `docs/roadmap/catalog-driven-bundle.md` -> `installer/Catalog.nsh` (its header is the contract) + `installer/catalog_plan.ps1` |
| Diagnose a runtime/hardware/environment failure (app hangs at startup, VPN Winsock LSP deadlock, "Failed to initialize OpenXR", Vulkan crash, eye-tracking/camera, Samsung Odyssey stays 2D or wrong colours at 60 Hz (OSD "3D PC selection" + HDMI 2.0), wrong runtime loads) | `docs/getting-started/troubleshooting.md` (triage with `displayxr-cli selftest`) |
| Diagnose a workspace freeze/wedge (close hangs, one app freezing everything, [RENDER] diag reading, unbounded-wait rules) | `docs/reference/workspace-stability.md` (epic #925; site-by-site audit in the issue) |
| Understand the service process (who spawns whom, threads/locks, the two compositor modes, client classes, `IPC_MAX_CLIENTS`, failure domains) | `docs/architecture/service-architecture.md` → target: `docs/adr/ADR-035-service-owned-arbitration-single-pipeline-isolated-satellites.md` |
| Conceptual "what is DisplayXR" questions (supported displays/OSes/APIs, multiview vs stereo, hardware-free dev, license, Monado lineage) | `docs/getting-started/faq.md` |
| Legacy vs extension app differences | `docs/architecture/extension-vs-legacy.md` |
| How Unity / engine D3D12 apps reach the runtime (hooked window-binding injection + overlay) | `docs/architecture/unity-d3d12-app-path.md` |
| How Unreal D3D12 apps reach the runtime (first-class HMD plugin, direct runtime load + zero-copy atlas handoff, adaptive N-view) | `docs/architecture/unreal-d3d12-app-path.md` |
| Eye-tracking MANAGED/MANUAL contract | `docs/specs/vendor/eye-tracking-modes.md` |
| Bring up a 3D-display Android device as an OEM/ODM (what the platform must provide or not break: capture exclude-uid, input passthrough, 1:1 freeform pixels, vendor-service contract, ADPF) | `docs/specs/vendor/oem-android-platform-requirements.md` |
| Why tracked hands follow WASD/mouse-look but NOT head parallax (rig rule — diverges from HMD VR) | `docs/adr/ADR-034-input-provider-plugins.md` § *Amendment 2* → `docs/specs/runtime/input-provider-discovery.md` §4a |
| Tune or reason about motion-to-photon latency (late weave, repaint, VK queue tiers, deferred present, late latching) — and what the defaults are per GPU topology | `docs/reference/motion-to-photon-levers.md` |
| Look up **any** `DXR_*` env var — what it does, where it's read, its default, and whether it could ever be a user-facing setting | `docs/roadmap/control-panel-performance-settings.md` (census of all 71 + the persisted-settings design the Dashboard drives) |
| GPU adapter selection on hybrid iGPU/dGPU machines (`DXR_D3D_FORCE_GPU`/`DXR_VK_FORCE_GPU`, in-process `getenv` caveat) | `docs/reference/adapter-selection.md` |
| Read or publish any Win32 screen/window geometry from runtime or plug-in code (`GetMonitorInfo`, `MonitorFromPoint`, `GetWindowRect`) — why a DLL inherits the HOST app's DPI space, and the `__COMPAT_LAYER` A/B that exposes it | `docs/reference/dpi-awareness.md` |
| Install / release DisplayXR on Android (released APKs, the two variants, the launch-once broker trap) | `docs/getting-started/android-build-guide.md` § *Installing from released artifacts* → `scripts/install-android.sh` |
| Why the Android vendor plug-in is bundled in the runtime APK rather than installed separately | `docs/adr/ADR-038-android-vendor-plugin-ships-in-the-runtime-apk.md` |
| Add a new OpenXR extension | `docs/guides/implementing-extension.md` |
| Write a device driver | `docs/guides/writing-driver.md` |
| Leia implementation internals (weaver, chroma-key fallback, phase-snapping, 2D/3D mode switching, and the **desktop-behind-the-window** capture that feeds transparency on Windows) | `displayxr-leia-plugin` repo, [`docs/`](https://github.com/DisplayXR/displayxr-leia-plugin/blob/main/docs/README.md) (migrated from `docs/vendors/leia/`) |
| Background / capture code **the runtime itself owns** (not plug-in-internal): `comp_bg2d` + `comp_bg2d_capture` (static or socket-fed Local2D backdrops for compose-under, selected by `DXR_BG2D` / `debug.dxr.bg2d`, feeding base DP slot 16 `set_background_2d`) and the WGC **window**-capture module in the D3D11 service (`src/xrt/compositor/d3d11_service/d3d11_capture.{h,cpp}`, captures an HWND as an SRV for the multi-compositor blit). Only the *desktop-behind-the-window* texture on Windows lives in the vendor DP | `src/xrt/compositor/util/comp_bg2d.h`, `src/xrt/compositor/d3d11_service/d3d11_capture.h`, `docs/roadmap/android-transparency-compose-under.md` |
| Let a transparent app render behind the display plane / rear depth budget (plain-language explainer first) | `docs/architecture/rear-depth-budget.md` → `docs/adr/ADR-040-rear-depth-budget.md` → `docs/specs/extensions/XR_DXR_depth_budget.md` |
| `PRIMARY_STEREO` vs `PRIMARY_MULTIVIEW_DXR` — which view configuration an app should begin, what each reports at `xrEnumerateViewConfigurationViews` / `xrLocateViews` / `xrEndFrame`, the under-submit contract, and the `DXR_VIEW_CONFIG_LEGACY` switch | `docs/reference/view-configuration-model.md` |
| Kooima projection math | `docs/architecture/kooima-projection.md` |
| Compositor pipeline | `docs/architecture/compositor-pipeline.md` |
| Swapchain model / canvas | `docs/specs/runtime/swapchain-model.md` |
| Mixed 2D/3D zones (N 3D zones + 2D zones + wish mask) | `docs/adr/ADR-027-display-zones.md` → `docs/specs/extensions/XR_DXR_display_zones.md`, `docs/roadmap/display-zones.md` |
| Route mouse/keyboard to a content app under a workspace controller (per platform) | `docs/architecture/workspace-input-routing.md` → `docs/specs/extensions/XR_DXR_workspace_client_input.md` |
| Workspace ↔ runtime contract / boundary | `docs/architecture/separation-of-concerns.md`, `docs/roadmap/workspace-runtime-contract.md` |
| Vendor-specific docs | `docs/vendors/README.md` (index) — internals live in each vendor's plug-in repo; `sim_display` docs stay in-tree |
| 3D capture pipeline | `docs/roadmap/3d-capture.md` |
| Workspace/runtime IPC contract | `docs/roadmap/workspace-runtime-contract.md` |
| Product vision | `docs/roadmap/spatial-desktop-prd.md` |
