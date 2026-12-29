# DisplayXR Documentation

> **New to the project?** Read **[ORIENTATION.md](ORIENTATION.md)** first — a top-down, plain-language tour of what DisplayXR is, why it's built this way, and where every doc lives. This page below is the role-based jump table.

## Who are you?

| **App developer** | **OXR contributor** | **DXR core contributor** | **Vendor contributor** |
|---|---|---|---|
| Building apps that target DisplayXR | Working on the OpenXR state tracker / extensions | Working on compositors, IPC, shell contracts, build | Integrating a 3D-display vendor (driver + DP) |
| → [`getting-started/`](getting-started/) | → [`architecture/`](architecture/) | → [`architecture/`](architecture/) | → [`guides/vendor-plugin-onboarding.md`](guides/vendor-plugin-onboarding.md) |
| → [`specs/extensions/`](specs/extensions/) | → [`specs/extensions/`](specs/extensions/) | → [`specs/runtime/`](specs/runtime/) | → [`specs/vendor/`](specs/vendor/) |
| → [`reference/`](reference/) | → [`guides/implementing-extension.md`](guides/implementing-extension.md) | → [`adr/`](adr/), [`roadmap/`](roadmap/) | → [`vendors/`](vendors/) (your vendor's subfolder) |
| | → [`adr/`](adr/) | | → [`adr/`](adr/) (003, 007, 015) |

---

## For App Developers

Build apps for 3D displays using the OpenXR standard.

- **[Getting Started](getting-started/overview.md)** — what is DisplayXR, architecture, sim_display
- **[Building](getting-started/building.md)** — build instructions for Windows, macOS, and Linux
- **[Android Build Guide](getting-started/android-build-guide.md)** — Lume Pad-class hardware: vendor SDK setup, Gradle, install
- **[Android Bring-Up Checklist](getting-started/android-bringup-checklist.md)** — A→B→C→D step-by-step test plan for first hardware install
- **[App Classes](getting-started/app-classes.md)** — handle, texture, hosted, IPC — which one to use
- **[Your First Handle App](getting-started/first-handle-app.md)** — tutorial walkthrough
- **[Ship a Manifest](getting-started/ship-a-manifest.md)** — make your app discoverable on every workspace controller, OEM shell, and showcase in the ecosystem with a 30-second JSON file + optional 3D logo
- **[Depth and convergence](guides/depth-and-convergence.md)** — what to put on the screen plane and how much depth to use, for apps, engines, web pages and 2D-to-3D conversion
- **[Troubleshooting](getting-started/troubleshooting.md)** — symptom → cause → fix for the field-confirmed pitfalls (app hangs at startup / VPN Winsock LSP, "Failed to initialize OpenXR", Vulkan crashes, eye-tracking/camera, wrong runtime loads); start with `displayxr-cli selftest`
- **[FAQ](getting-started/faq.md)** — conceptual questions: what DisplayXR is, supported displays/OSes/graphics APIs, do I need hardware to develop, multiview vs stereo, engines, license, relation to Monado

### Extension Specs

- [XR_DXR_display_info](specs/extensions/XR_DXR_display_info.md) — display properties, eye tracking, rendering modes
- [XR_DXR_win32_window_binding](specs/extensions/XR_DXR_win32_window_binding.md) — app-provided Win32 HWND
- [XR_DXR_cocoa_window_binding](specs/extensions/XR_DXR_cocoa_window_binding.md) — app-provided Cocoa NSView
- [XR_DXR_xlib_window_binding](specs/extensions/XR_DXR_xlib_window_binding.md) — app-provided X11 window (desktop Linux)
- [XR_DXR_window_visibility](specs/extensions/XR_DXR_window_visibility.md) — the app is told when nobody can see its window, and may opt in to SYNCHRONIZED while hidden (ADR-062 tier 3)
- [XR_DXR_spatial_workspace](specs/extensions/XR_DXR_spatial_workspace.md) — workspace controller surface (shell-style apps)
- [XR_DXR_workspace_client_input](specs/extensions/XR_DXR_workspace_client_input.md) — a content app drains the keyboard / mouse the workspace routed to it (desktop Linux, macOS)
- [XR_DXR_display_zones](specs/extensions/XR_DXR_display_zones.md) — N 3D zones + 2D zones + wish mask (design sketch, ADR-027)
- [XR_DXR_depth_budget](specs/extensions/XR_DXR_depth_budget.md) — rear depth budget: how far behind the display plane a transparent app may render (ADR-040)
- [XR_EXT_view_configuration_views_change](specs/extensions/XR_EXT_view_configuration_views_change.md) — **Khronos** extension: adoption note for the live-`recommendedImageRect*` doorbell (move `subImage.imageRect`, never reallocate; kill switches; the two bespoke zone events it soft-deprecates)
- [Kooima Projection](architecture/kooima-projection.md) — N-view Kooima math and projection pipelines
- [Window Segments](architecture/comp-segments.md) — a window spanning screens, woven per screen by each screen's own DP (multi-screen M2)

---

## For OXR / DXR Core Contributors

Contribute to the DisplayXR runtime — compositors, state tracker, auxiliary code.

- **[Production Components](architecture/production-components.md)** — what ships, what runs, how the pieces connect (service, workspace controller, bridge, runtime DLL)
- **[Documentation by task](task-index.md)** — one row per question: what to read when you need to do X
- **[Code map](architecture/code-map.md)** — source tree, app classes, plug-in integration, extension list
- **[Build commands](getting-started/build-commands.md)** · **[Running and testing locally](reference/running-and-testing-locally.md)** · **[Capture and crash debugging](reference/capture-and-crash-debugging.md)**
- **[CI, merging, access and code review](reference/ci-and-merging.md)** · **[Releasing](reference/releasing.md)** · **[Repositories and issue routing](reference/repos-and-issue-routing.md)**
- **[Contributing Guide](guides/contributing.md)** — workflow, code style, CI expectations
- **[Separation of Concerns](architecture/separation-of-concerns.md)** — layer boundaries (authoritative)
- **[Project Structure](architecture/project-structure.md)** — source tree organization
- **[Compositor Pipeline](architecture/compositor-pipeline.md)** — end-to-end rendering pipeline (single-app)
- **[Transparency Modes](architecture/transparency-modes.md)** — canonical vocabulary: live/baked composition × shaped/unshaped windows, costs, rules, per-app table
- **[Rear depth budget (explainer)](architecture/rear-depth-budget.md)** — plain-language: how a transparent app decides whether it may draw behind the screen (the plug-in supplies a desktop thumbnail, the runtime measures horizontal cues under the app's content bounds and publishes a budget, the app moves its far plane; ADR-040)
- **[Service-Mode Multi-Compositor](architecture/multi-compositor.md)** — server-side N-client compositor (workspace + IPC apps + bridge)
- **[Extension vs Legacy Apps](architecture/extension-vs-legacy.md)** — how the runtime handles both app types
- **[Workspace Input Routing](architecture/workspace-input-routing.md)** — how pointer + keyboard reach a content app under a workspace controller, per platform (Windows PostMessage vs Linux/macOS queue + `XR_DXR_workspace_client_input`)
- **[Service Architecture](architecture/service-architecture.md)** — the service as built: processes, threads, locks, the two compositor modes, client classes, failure domains, limits
- **[One Compositor Pipeline (D3D11 service)](architecture/service-one-pipeline.md)** — #964 design note: always-on multi-comp, presenter kinds, default presenter policy, one DP per panel, legacy gate
- **[comp_multi One Pipeline (macOS/Linux/Android)](architecture/comp-multi-one-pipeline.md)** — #967 design note: bounded waits, shared-surface port to Android, issue split
- **[In-Process vs Service](architecture/in-process-vs-service.md)** — compositor deployment modes
- **[Implementing an Extension](guides/implementing-extension.md)** — how to add OpenXR extensions
- **[Stereo camera consent](guides/stereo-camera-consent.md)** — what gates `XR_DXR_stereo_camera` frames (consent prompt, delegating browsers, foreground rule, kill switches) and how an app or browser declares itself

### Internal Specs (`specs/runtime/`)

- [Swapchain Model](specs/runtime/swapchain-model.md) — two-swapchain architecture and canvas concept
- [Multiview Tiling](specs/runtime/multiview-tiling.md) — atlas layout algorithm for N-view rendering
- [Legacy App Support](specs/runtime/legacy-app-support.md) — compromise scaling for non-extension apps
- [Workspace Controller Registration](specs/runtime/workspace-controller-registration.md) — how shell-style apps register with the runtime
- [DisplayXR App Manifest](specs/runtime/displayxr-app-manifest.md) — sidecar JSON for app discovery
- [Component catalog](specs/runtime/component-catalog.md) — the signed index of installable components: schema 1 (what `dxr-get` reads today) and the proposed schema 2 for the public DisplayXR Catalog (publishers, item classes, per-platform assets, licence terms, external prerequisites, trust tiers; ADR-064)
- [dxr-get](specs/runtime/dxr-get.md) — the Windows tool that fetches, verifies and installs components from the catalog: commands, exit codes, trust rules, detection, and its command-line front end `displayxr-cli catalog`

---

## For Display Vendors

Integrate your 3D display hardware into DisplayXR.

- **[Vendor Plug-in Onboarding](guides/vendor-plugin-onboarding.md)** — zero-to-shipping guide for a new vendor's external plug-in repo (post-#263 model)
- **[`xrt_plugin_iface` reference](reference/xrt_plugin_iface.md)** — per-method contract for the plug-in vtable
- **[Plug-in discovery spec](specs/runtime/plugin-discovery.md)** — registry / JSON manifest formats, env-var overrides
- **[Component catalog](specs/runtime/component-catalog.md)** + **[ADR-064](adr/ADR-064-component-catalog-and-third-party-trust.md)** — how a third-party component is listed, verified, installed and (for paid plug-ins) licensed: schema 2, the Verified / Community tiers, per-publisher signers (proposed)
- **[Conversion-provider discovery spec](specs/runtime/conversion-provider-discovery.md)** — the third plug-in type (2D→3D models: depth, view synthesis, splats): C ABI summary, registry / manifest formats, selection, readiness, hosting rules, model packs (draft, ADR-053)
- **[ADR-019: Vendor Plug-in / Aux Boundary](adr/ADR-019-vendor-plugin-aux-boundary.md)** — why the runtime DLL holds zero vendor identifiers
- **[ADR-022: Per-Mode Capability Flags + Frozen Enumerated App Structs](adr/ADR-022-per-mode-capability-flags-frozen-enum-structs.md)** — `mode_flags` bits (no more rendering-mode ABI breaks) + `XrDisplayRenderingModeInfoDXR` frozen at v13 (all future per-mode fields chain)
- **[Display Processor Interface](specs/vendor/display-processor-interface.md)** — the DP vtable you'll implement
- **[Eye Tracking Modes](specs/vendor/eye-tracking-modes.md)** — MANAGED vs MANUAL contract
- **[Lens-preference ownership](specs/vendor/lens-preference-ownership.md)** — after its first explicit lens call DisplayXR owns the lens, so every hardware-2D path must pair with a restore of the app's own choice; audit of every desktop-Linux caller
- **[OEM Android platform requirements](specs/vendor/oem-android-platform-requirements.md)** — what an OEM/ODM must provide (or must not break) to bring up an Android 3D display: tiered REQUIRED / RECOMMENDED / NICE-TO-HAVE asks with mechanism, consequence, fallback and acceptance test
- **[ADR-003: Vendor Abstraction](adr/ADR-003-vendor-abstraction-via-display-processor-vtable.md)** — why vendor code is isolated
- **[ADR-007: Compositor Never Weaves](adr/ADR-007-compositor-never-weaves.md)** — compositor / DP boundary
- **[ADR-015: Multi-Display Routing](adr/ADR-015-displayxr-owns-multi-display-vendor-routing.md)** — how multiple vendors coexist
- **[Separation of Concerns](architecture/separation-of-concerns.md)** — what goes where
- [Legacy: in-tree integration model](archive/vendor-integration-historical.md) — historical reference for pre-#263 vendors who forked the runtime
- [Writing a Driver](guides/writing-driver.md) — driver framework basics
- **[ADR-034: Input-Provider Plug-ins](adr/ADR-034-input-provider-plugins.md)** — the second plug-in type: tracked motion controllers from an external DLL ([discovery contract](specs/runtime/input-provider-discovery.md) · [iface reference](reference/xrt_input_plugin_iface.md))
- [OpenVR titles via OpenComposite](guides/openvr-titles-via-opencomposite.md) — how SteamVR-era titles reach the runtime + its motion controllers
- [Porting a native Android game to the weave extension](guides/android-game-stereo-port.md) — real two-eye rendering for a game with no source: twins, replay, camera classification, the frame boundary, what is reusable

### Integrated vendors (`vendors/`)

- **[Vendors index](vendors/README.md)** — list of integrated vendors + how to add a new one
- [Leia SR](https://github.com/DisplayXR/displayxr-leia-plugin/blob/main/docs/README.md) (in [displayxr-leia-plugin](https://github.com/DisplayXR/displayxr-leia-plugin)) — D3D11 / D3D12 / OpenGL / Vulkan, weaver, transparency model
- [sim_display](vendors/sim_display/README.md) — reference simulation vendor (SBS / anaglyph on a 2D window)

---

## Architecture Decision Records

> Index below is generated by `scripts/gen_adr_index.py` (CI-checked). Add an ADR file, re-run the script. Full standalone index: [`adr/README.md`](adr/README.md).

<!-- BEGIN ADR INDEX -->
- [ADR-001](adr/ADR-001-native-compositors-per-graphics-api.md) — Native Compositors Per Graphics API
- [ADR-002](adr/ADR-002-ipc-layer-preserved-for-multi-app.md) — IPC Layer Preserved for Multi-App
- [ADR-003](adr/ADR-003-vendor-abstraction-via-display-processor-vtable.md) — Vendor Abstraction via Display Processor Vtable
- [ADR-004](adr/ADR-004-d3d11-native-over-vulkan-multi-compositor.md) — D3D11 Native Over Vulkan Multi-Compositor
- [ADR-005](adr/ADR-005-multiview-atlas-layout.md) — Multiview Atlas Layout
- [ADR-006](adr/ADR-006-legacy-app-compromise-view-scale.md) — Legacy App Compromise View Scale
- [ADR-007](adr/ADR-007-compositor-never-weaves.md) — Compositor Never Weaves
- [ADR-008](adr/ADR-008-display-as-spatial-entity.md) — Display as Spatial Entity
- [ADR-009](adr/ADR-009-upstream-cherry-pick-strategy.md) — Upstream Cherry-Pick Strategy
- [ADR-010](adr/ADR-010-shared-app-iosurface-worst-case-sized.md) — Shared App IOSurface Worst-Case Sized
- [ADR-011](adr/ADR-011-d3d11-typeless-swapchain-textures.md) — D3D11 Swapchain Textures Must Use TYPELESS Format
- [ADR-012](adr/ADR-012-window-relative-kooima-projection.md) — Window-Relative Kooima Projection
- [ADR-013](adr/ADR-013-universal-app-launch-model.md) — Universal App Launch Model (Hidden HWND Proxy)
- [ADR-014](adr/ADR-014-shell-owns-rendering-mode.md) — Shell Owns Rendering Mode Control
- [ADR-015](adr/ADR-015-displayxr-owns-multi-display-vendor-routing.md) — DisplayXR Owns Multi-Display Vendor Routing
- [ADR-016](adr/ADR-016-workspace-controllers-own-tray-surface-and-lifecycle.md) — Workspace Controllers Own Their Tray Surface and Lifecycle
- [ADR-017](adr/ADR-017-modal-dialogs-tiered-strategy.md) — Tiered strategy for Win32 modal dialogs under the workspace shell
- [ADR-018](adr/ADR-018-workspace-hit-test-plumbing-vs-policy.md) — Workspace Hit-Test Is Plumbing; Drag/Resize/Cursor Policy Is the Controller's
- [ADR-019](adr/ADR-019-vendor-plugin-aux-boundary.md) — Aux Library Boundary for Vendor Plug-in DLLs
- [ADR-020](adr/ADR-020-plugin-abi-compatibility-policy.md) — Plug-in ABI Compatibility Policy (versioning, `struct_size` negotiation, drift guards)
- [ADR-021](adr/ADR-021-color-management-encoding-state-invariant.md) — Color Management & the Encoding-State Invariant
- [ADR-022](adr/ADR-022-per-mode-capability-flags-frozen-enum-structs.md) — Per-Mode Capability Flags + Frozen Enumerated App Structs
- [ADR-023](adr/ADR-023-unified-atlas-capture.md) — Unified Atlas Capture (XR_DXR_atlas_capture)
- [ADR-024](adr/ADR-024-raw-vs-render-ready-views.md) — Raw vs Render-Ready Views (XR_DXR_view_rig)
- [ADR-025](adr/ADR-025-android-vendor-dp-out-of-process.md) — Android Vendor Display Processors Run Out-of-Process
- [ADR-026](adr/ADR-026-orientation-aware-view-scaling.md) — Orientation-Independent Rendering Modes, Config-Derived View Scale, Rotation-Aware Worst-Case Atlas
- [ADR-027](adr/ADR-027-display-zones.md) — Display Zones — decoupled mixed 2D/3D layout, per-zone rig, wish mask
- [ADR-028](adr/ADR-028-display-mode-recipe-vs-hardware-state.md) — The rendering mode is the content recipe; the hardware state is an orthogonal override
- [ADR-029](adr/ADR-029-client-owned-transparent-ipc-present.md) — The IPC client owns the transparent present; the DP reconstructs alpha, never bakes a background
- [ADR-030](adr/ADR-030-crop-before-dp-zero-copy-only-when-swapchain-equals-atlas.md) — Compositor Crops to Content; Zero-Copy Only When the Swapchain Equals the Mode Atlas
- [ADR-031](adr/ADR-031-remove-surround-output-rect-zones-sole-region-model.md) — Remove the 2D-surround / output-rect mechanism — display-zones is the sole region paradigm
- [ADR-032](adr/ADR-032-array-layered-swapchains-first-class.md) — Array (Layered) Swapchains Are First-Class Alongside the Tiled Atlas
- [ADR-033](adr/ADR-033-placement-reports-geometry-weaver-owns-phase.md) — The Party That Owns Placement Reports Geometry; the Weaver Owns Everything Phase
- [ADR-034](adr/ADR-034-input-provider-plugins.md) — Input Providers Are a Second Plug-in Type, Not a Display-Processor Extension
- [ADR-035](adr/ADR-035-service-owned-arbitration-single-pipeline-isolated-satellites.md) — The Service Owns Arbitration, Runs One Compositor Pipeline, and Isolates Its Satellites
- [ADR-036](adr/ADR-036-android-per-window-compositor-instances.md) — Android: per-window compositor instances; the workspace overlay is an optional mode
- [ADR-037](adr/ADR-037-adapter-placement-policy-hybrid-devices.md) — Adapter placement policy on hybrid-GPU devices
- [ADR-038](adr/ADR-038-android-vendor-plugin-ships-in-the-runtime-apk.md) — On Android the Vendor Plug-in Ships Inside the Runtime APK
- [ADR-039](adr/ADR-039-one-fill-engine-for-every-tier.md) — One fill engine for every tier (same-adapter split)
- [ADR-040](adr/ADR-040-rear-depth-budget.md) — Rear depth budget — the runtime owns the policy, the plug-in owns pixels, the app owns geometry
- [ADR-041](adr/ADR-041-fixed-view-count-with-per-frame-activity.md) — Fixed view count with per-frame activity — inactive views alias, they do not disappear
- [ADR-042](adr/ADR-042-vendor-2d3d-conversion-supersedes-default.md) — A vendor 2D→3D conversion module supersedes the open default — the runtime exposes it, weaving stays the DP's
- [ADR-043](adr/ADR-043-stereo-camera-source.md) — A display's stereo camera is a plug-in-provided source, owned by the service and privacy-gated by the runtime
- [ADR-044](adr/ADR-044-colour-contract-per-backend.md) — The colour contract, per backend and swapchain format
- [ADR-045](adr/ADR-045-plugins-always-loadable-and-report-platform-state.md) — Plug-ins are always loadable and report their platform state
- [ADR-046](adr/ADR-046-depth-aware-cursor.md) — Depth-aware cursor — opt-in only; the app knows the depth, the runtime places the cursor
- [ADR-047](adr/ADR-047-multi-screen-segments-and-per-screen-views.md) — Multi-screen — segments and per-screen views
- [ADR-048](adr/ADR-048-lift-viewpoint-policy.md) — Lift viewpoint policy — window-relative viewpoints, rig gains, axis mode and ease-back are runtime policy
- [ADR-049](adr/ADR-049-in-process-lift-rides-the-service.md) — In-process lift rides the service — one conversion module per machine, reached over a lift-only connection
- [ADR-050](adr/ADR-050-macos-runtime-owns-window-placement.md) — On macOS the runtime owns window placement — phase-snapped, atomic drag and resize by default
- [ADR-051](adr/ADR-051-display-status-model-and-dashboard.md) — Display status — one vendor-generic model, the service owns the truth, the panel stays dumb
- [ADR-052](adr/ADR-052-workspace-on-n-screens.md) — Workspace on N screens — one presenter per 3D screen, one desktop-space layout
- [ADR-053](adr/ADR-053-conversion-providers.md) — Conversion providers — 2D→3D models are a third plug-in type, the service composes them, apps see tasks
- [ADR-054](adr/ADR-054-component-model.md) — Component model — a trunk with peer component classes over versioned C ABIs
- [ADR-055](adr/ADR-055-weave-sync-gpu-side-semaphores-no-host-drains.md) — Weave synchronisation is GPU-side — semaphores at every layer, no host drains
- [ADR-056](adr/ADR-056-desktop-control-runs-in-the-app.md) — Desktop control is a first-class capability that runs in the app — the OS's consent belongs to the app, never to DisplayXR
- [ADR-057](adr/ADR-057-image-to-splat-providers.md) — Image → splat conversion — one provider per class, models are packs, local or remote hosting; the provider reports facts, the author owns the camera block
- [ADR-058](adr/ADR-058-late-view-synthesis-and-depth-reprojection.md) — Late view synthesis and depth reprojection — converted content is placed at the eyes of the frame it is shown in, not the frame it was converted for
- [ADR-059](adr/ADR-059-d3d11-hub-compositor-windows.md) — One D3D11 hub compositor on Windows; the per-API in-process compositors become import shims
- [ADR-060](adr/ADR-060-texture-target-reference-window-binding.md) — A texture target is named by a reference window and a rect; its display processor is windowless
- [ADR-061](adr/ADR-061-3d-screen-share.md) — 3D screen share — a running app's pre-weave views are a stereo-camera source of kind app
- [ADR-062](adr/ADR-062-window-visibility-drives-lens-weave-and-session-state.md) — Window visibility drives the lens, the weave and the session state — one runtime-owned signal
- [ADR-063](adr/ADR-063-input-provider-device-abi-hardening.md) — Harden the provider-device ABI — the devices an input provider returns get a versioned contract
- [ADR-064](adr/ADR-064-component-catalog-and-third-party-trust.md) — Component catalog and third-party trust
- [ADR-065](adr/ADR-065-two-runtime-rendering-modes.md) — Two run-time rendering modes per display driver; the 3D kind is a start-up setting
- [ADR-066](adr/ADR-066-live-display-driver-settings-envelope-sizing.md) — Display-driver settings apply live; envelope sizing first, swapchain recreation as the rare path
- [ADR-067](adr/ADR-067-several-woven-windows-per-present-owner.md) — Several woven windows per present-owner
<!-- END ADR INDEX -->

---

## Roadmap

Design docs, status trackers, and plans — some shipped, some in progress. After the 2026-05-13 cleanup, this folder holds only living docs (PRDs, in-progress plans, current contracts) — historical agent prompts and shipped-phase status snapshots are recoverable from git history.

### Shipped

- [3D Capture](roadmap/3d-capture.md) — capture pipeline (shipped in Shell Phase 8)
- [Catalog-driven installers](roadmap/catalog-driven-bundle.md) — the runtime installer's catalog component page (`/COMPONENTS=`), and the plan for the bundle and the POSIX packages (ADR-064 §8)
- [Workspace/Runtime Contract](roadmap/workspace-runtime-contract.md) — IPC between a workspace controller and the runtime
- **MCP** — framework extracted to [`DisplayXR/displayxr-mcp`](https://github.com/DisplayXR/displayxr-mcp). See the [MCP spec](https://github.com/DisplayXR/displayxr-mcp/blob/main/docs/mcp-spec.md) for the protocol; Phase A (handle-app introspection) and Phase B (workspace tools, hosted in `displayxr-shell-pvt`) both shipped.
- [Desktop Overlay Apps — Forward Work](roadmap/avatar-overlay-native.md) — follow-on work after the transparent HWND path shipped (#191)

### Planned / In Progress

- **[Roadmap Overview](roadmap/overview.md)** — milestone status and project trajectory
- [Spatial Desktop PRD](roadmap/spatial-desktop-prd.md) — product vision
- [PR FAQ](roadmap/prfaq.md) — press-release-style framing
- [Stereo Camera Source](roadmap/stereo-camera-source.md) — a display's (eye-tracking) stereo camera as a plug-in-provided, privacy-gated source for web calls: browser `getUserMedia` integration, Android, phased plan (design, ADR-043)
- [Conversion Providers](roadmap/conversion-providers.md) — plan for 2D→3D models as a third plug-in type: service-composed pipelines, satellite hosting, transport matrix, lift spec 4/5, consumer migration, phases P0–P6 (ADR-053) · [header drafts](roadmap/conversion-providers-headers-draft.md)
- [Spatial Workspace Extensions Plan](roadmap/spatial-workspace-extensions-plan.md) — three-phase plan to decouple the shell from the runtime: boundary rename (Phase 1, done), policy migration behind extensions (Phase 2), repo severance (Phase 3)
- [Workspace Extensions Header Sketch](roadmap/spatial-workspace-extensions-headers-draft.md) — `XR_DXR_spatial_workspace.h` C-level API draft (historical: the separate app-launcher extension sketched there was dropped; launcher tiles ship as `*.displayxr.json` manifests)
- [Workspace Controller Detection](roadmap/spatial-workspace-controller-detection.md) — Phase 2.0 prep: orchestrator detects installed controller via sidecar `.controller.json` manifest
- [Workspace Activation Auth Handshake](roadmap/spatial-workspace-auth-handshake.md) — Phase 2.0 prep: orchestrator-PID match replaces the brand-coupled `application_name == "displayxr-shell"` check
- [Phase 2 Audit](roadmap/spatial-workspace-extensions-phase2-audit.md) — line-by-line classification of the remaining `shell` mentions in `comp_d3d11_service.cpp`
- [Per-App MCP Tools & Workspace Aggregator](roadmap/per-app-mcp-tools.md) — apps register their own MCP tools via `XR_DXR_mcp_tools`; one-connection `--target workspace` aggregator with `<app-id>__<tool>` namespacing
- [WebXR Support — Status & Roadmap](roadmap/webxr-support.md) — shipped Bridge v2 metadata sideband + the inline-3D (`session.displayXR.weave()`) roadmap via Chromium patches
- [Display Zones](roadmap/display-zones.md) — N 3D zones + 2D zones + wish mask: avatar migration + phased plan (ADR-027)
- [Android Transparency — Compose-Under-Background](roadmap/android-transparency-compose-under.md) — why Android weaves-then-gates instead of compositing a captured background under the views, the Android capture landscape, and the T0/T1/T2 plan (#1031)
- [Display Spatial Model](roadmap/display-spatial-model.md) — displays in the spatial graph (#46)
- [Multi-screen plan](roadmap/multi-screen.md) — N screens, one DP each, segments + per-screen views; joint runtime × LeiaSR milestones (#69)
- [Multi-Display Single Machine](roadmap/multi-display-single-machine.md) — multiple displays, one machine (#69)
- [Multi-Display Networked](roadmap/multi-display-networked.md) — displays across the network (#70)
- [XR_VIEW_CONFIGURATION_PRIMARY_MULTIVIEW](roadmap/XR_VIEW_CONFIGURATION_PRIMARY_MULTIVIEW.md) — Khronos multiview proposal (#80)

---

## Reference

Cross-cutting references that don't belong to a single audience.

- [Conventions](reference/conventions.md) — code style and naming conventions
- [Understanding Targets](reference/understanding-targets.md) — build target structure
- [Windows Build](reference/winbuild.md) — Windows build instructions
- [Qwerty Device](reference/qwerty-device.md) — keyboard/mouse simulated controller
- [Window Drag Rendering](reference/window-drag-rendering.md) — rendering during window drag
- [Debug Logging](reference/debug-logging.md) — log level conventions
- [View-Configuration Model](reference/view-configuration-model.md) — `PRIMARY_STEREO` vs `PRIMARY_MULTIVIEW_DXR`: which view configuration an app begins, what each reports at `xrEnumerateViewConfigurationViews` / `xrLocateViews` / `xrEndFrame`, the under-submit contract, CTS status and the `DXR_VIEW_CONFIG_LEGACY` kill switch (#1486 / #80)
- [CTS interactive procedure](reference/cts-interactive-procedure.md) — operator runbook for the three human-evaluated CTS categories (`[composition]` / `[scenario]` / `[actions]` × `[interactive]`): which display processor a submission should use and why, the qwerty key map that stands in for controllers, a per-test judgement table, and stated verdict rules for the 3D-display ambiguities (#1523 § 4)
- [Motion-to-Photon Levers](reference/motion-to-photon-levers.md) — every latency knob (late weave, repaint, queue tiers, deferred present, late latching) with its default, and the defaults per GPU topology (dGPU / iGPU / hybrid)
- [Weave Cadence vs. Eye Prediction](reference/weave-cadence-vs-eye-prediction.md) — how late weave / repaint / slot partition / adapter split relate to vendor-side late latching and the eye predictor, which of them exist on Android, and the CNSDK prediction measurement plan
- [Vulkan Conversion Glue](reference/vulkan-conversion-glue.md) — the conversion core's Vulkan GPU glue on macOS / desktop Linux: what attaches where, which memory kinds are real (OPAQUE_FD / DMABUF on Linux, IOSurface on macOS), the CPU lane, sync, and the S5 parity test
- [Adapter Selection](reference/adapter-selection.md) — `DXR_D3D_FORCE_GPU` / `DXR_VK_FORCE_GPU` supported contract (hybrid iGPU/dGPU machines, in-process `getenv` caveat)
- [DPI Awareness](reference/dpi-awareness.md) — the DLL rule: Win32 geometry read inside the runtime answers in the HOST app's DPI space, so publish-worthy rects must pin a per-monitor-v2 thread context
- [Performance settings (Control Panel → Dashboard)](roadmap/control-panel-performance-settings.md) — census of all 71 `DXR_*` levers (read site, mechanism, default, tier) + the design for a persisted settings store the runtime reads inside the app process (design only)
- [Display dashboard](roadmap/display-dashboard.md) — multi-screen status for the CLI (`status --watch`), the DXR Dashboard (Displays + Windows pages) and agents: snapshot schema, warnings as data, the DIAG RPCs, the `get_screen_status` plug-in slot, phasing (design, ADR-051)
- [Workspace Stability](reference/workspace-stability.md) — the wedge family (lock starvation, fence jams, blocking presents, vendor-DP and MCP write wedges), the no-unbounded-work principle (#925), and the diagnostic toolkit ([RENDER] tell, PDBs, wedge captures, close gauntlet)

Vendor-specific reference docs now live in [`vendors/<vendor>/`](vendors/).

---

## Archive

Resolved or superseded documents — kept for historical reference.

- [Compositor vs Display Processor](archive/compositor-vs-display-processor.md) — resolved by ADR-007 + process_atlas
- [IPC Design](archive/ipc-design.md) — inherited from Monado
- [Design Spaces](archive/design-spaces.md) — inherited from Monado
- [Swapchains IPC](archive/swapchains-ipc.md) — inherited from Monado

## Legacy Monado

Inherited Monado documentation — kept for reference, not actively maintained.

- [Frame Pacing](legacy-monado/frame-pacing.md)
- [How to Release](legacy-monado/how-to-release.md)
- [Metrics](legacy-monado/metrics.md)
- [Packaging Notes](legacy-monado/packaging-notes.md)
- [Tracing](legacy-monado/tracing.md)
- [Tracing (Perfetto)](legacy-monado/tracing-perfetto.md)
- [Tracing (Tracy)](legacy-monado/tracing-tracy.md)
- [Vulkan Extensions](legacy-monado/vulkan-extensions.md)
