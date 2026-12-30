# Documentation by task

Moved here from `CLAUDE.md`. Add a row when a new document answers a question that people ask.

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
| Keep an app or page smooth on a weak device (automatic render scale, floor, what the runtime must do) | `docs/guides/weak-device-rendering.md` |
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
| Decide what sits on the screen plane and how much depth to use: convergence for objects, worlds, stereo pairs and 2D-to-3D conversion (metric or relative depth) | `docs/guides/depth-and-convergence.md` |
| Check a depth map, a stereo pair or a model against those rules (what lands on the glass, mm and diopters in front and behind); test vectors for ports of the rules | `src/xrt/targets/depth_check/README.md` |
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
