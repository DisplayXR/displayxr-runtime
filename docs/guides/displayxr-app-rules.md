# DisplayXR App Authoring Rules

> **Audience:** anyone (human or coding agent) writing a DisplayXR OpenXR app against this
> runtime. These are the **invariants** that the test apps and shipping demos follow but
> that are easy to get wrong from first principles. Each rule states the invariant, the
> common wrong pattern, the right pattern, and a real `file:line` reference you can open.
>
> **Authoritative source = shipped code, not prose.** Where this doc and an inline spec
> example disagree, the test apps under `test_apps/` win (several spec examples predate the
> multiview model — see [§13 Discrepancy resolutions](#13-discrepancy-resolutions-history)).
>
> **Tooling that consumes this doc:**
> - **Scaffold** a new app correct-by-construction: the `/new-displayxr-app` skill clones the
>   nearest `cube_*` reference, drops a manifest + per-app `CLAUDE.md`, wires CMake, and lints.
> - **Lint** an existing app against these invariants: `python3 scripts/check_displayxr_app.py
>   <app-dir>` (`--list-rules` prints the catalog). It flags the INV-* anti-patterns mechanically —
>   run it before declaring an app done.

---

## 0. The mental model (read this first)

There is **one** window-binding extension per platform
(`XR_DXR_win32_window_binding` / `XR_DXR_cocoa_window_binding`) with **one knob**: whether
you hand the runtime a *window* or a *shared GPU surface*. That knob defines the three app
classes:

| Class | window handle | shared texture | regions |
|---|---|---|---|
| `_handle` | **real** HWND/NSView | NULL | implicitly the full window (one full-window 3D zone) |
| `_texture` | real HWND/NSView | **non-NULL** | declared via display-zones (3D zones + Local2D zones) |
| `_hosted` | **NULL** (runtime creates one) | NULL | full window |

**On the "handle = special case of texture" framing you asked about:** the *visual/geometric*
claim is correct and worth teaching — _a single full-window 3D zone is exactly the weave a
handle app produces._ But the *architectural* subset claim is backwards: in code a handle app
does **less** (renders straight into its window), while a texture app does **more** (adds a
shared-surface round-trip + display-zones region declaration). So teach it as:

> "All classes use the same binding struct. **Handle**: give the runtime your window, it
> renders into it. **Texture**: give the runtime a shared surface, it composites your
> display-zones (3D zones + Local2D zones) into it, you blit that back into your own window —
> which unlocks confining 3D to a sub-rect and filling the 2D area around it. **Hosted**: give
> it no window at all. The single-full-window-3D-zone texture config *is* the handle case,
> geometrically."

The compositor's 3-way branch makes this concrete:
`src/xrt/compositor/d3d11/comp_d3d11_compositor.cpp:1613-1648` — handle **and** texture both
keep the app's real HWND; only the presence of `shared_texture_handle` separates them; hosted
is the only class with no app window.

---

## 0.5 Foundations — standard OpenXR you still must do

This doc is a list of **DisplayXR-specific invariants**, not a from-scratch OpenXR tutorial. It
assumes you also get the baseline OpenXR mechanics right. They're easy to bungle when bootstrapping
a new app, so they're listed here with pointers — the canonical working reference for all of them is
the tutorial [`docs/getting-started/first-handle-app.md`](../getting-started/first-handle-app.md)
and the shared session code `test_apps/common/xr_session_common.cpp` (reuse it rather than
re-implementing — see [INV-8.1](#8-app-folder-layout--what-to-include)).

- **F-1 — Session lifecycle & frame loop.** Drive the `xrPollEvent` session-state machine
  (`IDLE → READY → SYNCHRONIZED → VISIBLE → FOCUSED → … → STOPPING → IDLE`): call `xrBeginSession`
  on `READY`, `xrEndSession` on `STOPPING`. Each frame: `xrWaitFrame` → `xrBeginFrame` → render →
  `xrEndFrame`, using `frameState.predictedDisplayTime` for `xrLocateViews`/submission and skipping
  rendering when `frameState.shouldRender` is false. Exit gracefully via `xrRequestExitSession`
  (→ `SESSION_STATE_EXITING`). Reference loop: `test_apps/cube_handle_*`
  (`poll_xr_events` / `handle_session_state` / `render_frame`).
  - **Run the frame loop from `READY`, gated on a "session running" flag — never on
    `SYNCHRONIZED`/`VISIBLE`/`FOCUSED`.** A spec-compliant runtime only advances
    `READY → SYNCHRONIZED` on your **first `xrBeginFrame`** (the CTS rule: it may not synchronize
    without a submitted frame). If you withhold the frame loop until the session is already
    `SYNCHRONIZED+`, you deadlock at `READY` and never render (black screen). Correct shape: gate the
    loop on a boolean set true on `READY` / false on `STOPPING` (plus a live window/surface) and let
    `frameState.shouldRender` decide whether to actually draw — the runtime then walks you
    `SYNCHRONIZED → VISIBLE → FOCUSED` as you submit frames. (This is the #507 Android lesson:
    `cube_handle_vk_android` had drifted to a `SYNCHRONIZED+` gate and showed black on a compliant
    runtime.)
- **F-2 — Swapchain image lifecycle.** Per frame, per swapchain: `xrAcquireSwapchainImage` →
  `xrWaitSwapchainImage` (with a real timeout) → render into the returned image →
  `xrReleaseSwapchainImage` **before** `xrEndFrame`. Releasing late or submitting an unreleased
  image is a common stall/validation error.
- **F-3 — Graphics binding & adapter matching.** Call the API's graphics-requirements query
  (`xrGetD3D11GraphicsRequirementsKHR` / `xrGetD3D12GraphicsRequirementsKHR` /
  `xrGetVulkanGraphicsDeviceKHR` / `xrGetOpenGLGraphicsRequirementsKHR`) **before** creating your
  device, and create the device on the **adapter/LUID the runtime requires** — mismatching it
  causes failures or silent cross-adapter copies. (This adapter/loader mismatch is the root of the
  macOS two-`libvulkan` gotcha in [building.md](../getting-started/building.md).) Chain the matching
  graphics binding (`XrGraphicsBinding*`) into `XrSessionCreateInfo.next` at `xrCreateSession`.
- **F-4 — Reference space.** Create one `LOCAL` reference space
  (`xrCreateReferenceSpace`, `XR_REFERENCE_SPACE_TYPE_LOCAL`) and use it for **both** `xrLocateViews`
  and layer submission. Render-ready views (legacy, or an `XR_DXR_view_rig` rig chained) come back
  **in that space**, like on any OpenXR runtime, and a chained rig pose is read in it. In RAW mode
  (`XR_DXR_display_info` enabled, no rig chained) the eyes are **relative to the display plane**;
  `XrViewDisplayRawDXR::displayPlanePose` gives that plane in the locate space, which is how you
  rebase anything else you located there (grips, hand joints) — see
  [INV-6.1](#6-kooima-projection).
- **F-5 — Enable the extensions you use.** Check availability with
  `xrEnumerateInstanceExtensionProperties`, then list each in
  `XrInstanceCreateInfo.enabledExtensionNames` at `xrCreateInstance`, and resolve its functions via
  `xrGetInstanceProcAddr` (e.g. `xrCaptureAtlasDXR`, the window-binding setters). Header set:
  [INV-8.3](#8-app-folder-layout--what-to-include).
- **F-6 — Optional: window-space HUD overlay.** To draw a flat 2D overlay (HUD, labels) on top of
  the weaved 3D, submit an `XrCompositionLayerWindowSpaceDXR` layer (window-relative `[0,1]`
  coordinates) after your projection layer — see `XR_DXR_win32_window_binding` §3 and
  `xr_session_common.cpp` (`EndFrameWithWindowSpaceHud`). Not required for a basic app.
- **F-7 — A layer without `XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT` is OPAQUE.** Per
  OpenXR §10.6.2 its alpha is *treated as one*: a quad (or any later layer) submitted without the
  flag covers what is under it and writes alpha 1, whatever its texture's alpha channel holds. A
  translucent overlay must set the flag deliberately (plus `UNPREMULTIPLIED_ALPHA_BIT` for straight
  alpha). The one exception is the **first** layer into a view: its alpha reaches the atlas
  verbatim, which is what a transparent-window app relies on. Layers are composited in submission
  order, and a quad's back face is never drawn.

---

## 1. Window binding & app class

- **INV-1.1 — Pass a real window for handle/texture; NULL for hosted.** Create your window
  *before* OpenXR init and pass it at session creation via the binding struct for your
  platform — `XrWin32WindowBindingCreateInfoDXR` (HWND),
  `XrCocoaWindowBindingCreateInfoDXR` (NSView), `XrXlibWindowBindingCreateInfoDXR`
  (X11 `Display*` + `Window`), or `XrWaylandSurfaceBindingCreateInfoDXR`
  (`wl_display*` + `wl_surface*`). Hosted apps pass NULL and the runtime self-creates a
  native-resolution window. On desktop Linux a single binary can carry both legs and pick
  at runtime — see displayxr-common's `displayxr::linux_window` (`common/linux/dxr_linux_window.{h,cpp}`) and `cube_handle_vk_linux`
  (`--backend=x11|wayland|auto`).
  Ref: `test_apps/handle/cube_handle_d3d11_win/main.cpp:675`, `xr_session.cpp:193-194`.

- **INV-1.2 — The texture vs handle difference is one field.** A texture app sets
  `sharedTextureHandle` (D3D11/D3D12) / `sharedIOSurface` (Cocoa) **and still passes its real
  window** (used by the display processor for position/phase tracking). Don't drop the HWND
  when you go texture-mode. Ref: `test_apps/cube_texture_d3d11_win/xr_session.cpp:193-194`.

- **INV-1.3 (advisory) — Create your window ON the 3D panel, not wherever the OS defaults.**
  On multi-monitor systems (laptop + external 3D panel — the deployment shape) a
  `CW_USEDEFAULT` window opens on the primary monitor, where the weave cannot produce 3D.
  Chain `XrDisplayDesktopPositionDXR` (spec v16) onto `XrSystemProperties` and create your
  window at the returned `left/top` (virtual-desktop pixels, top-down; `(0,0)` = primary or
  unknown — either way a safe create position). This refines the INV-1.1 ordering: create
  instance → get system → `xrGetSystemProperties` → **create window at the reported
  position** → create session with the binding. Hosted apps need none of this — the runtime
  places its own window (#715).

  **X11/XWayland: create-at-the-panel-position is not enough for a panel-sized window.**
  mutter (GNOME, the Ubuntu default, X11 apps via XWayland) **discards every client
  geometry signal** for a toplevel that size — create-time x/y, `WM_NORMAL_HINTS`
  `USPosition`, and the post-map `XMoveWindow`/ConfigureRequest alike — **and decorates it**.
  Observed on a 3456×2160 primary + 3840×2160 panel at `+3456+0`: the app asked for
  3840×2160 at (3456, 0) and got a 3840×**2086** client at (3456, **74**), reparented under
  `mutter-x11-frames` — 74 px of title bar eaten out of the weave (#729). So when your
  window size equals the panel size, **place it by going fullscreen on the panel's monitor**,
  in this order (each step is load-bearing):

  1. `_MOTIF_WM_HINTS` with `decorations = 0` **before** the map, so no frame is ever created.
  2. `XMapWindow` — a position request before the map is discarded.
  3. `XMoveWindow` to the panel's `left/top`, then **pump events briefly** (bounded: a few
     hundred ms, or until the window's root origin lands inside the target monitor — never
     an unbounded wait). mutter fullscreens onto whichever output the window *currently*
     occupies, so it has to arrive there first.
  4. `_NET_WM_STATE` ClientMessage to the **root** window adding `_NET_WM_STATE_FULLSCREEN`
     (`_NET_WM_STATE_ADD`, source = 1, mask `SubstructureRedirect|SubstructureNotify`), then
     `_NET_WM_FULLSCREEN_MONITORS` with the panel's RandR monitor index on all four edges
     (`XRRGetMonitors`, matching the monitor whose origin is — or that contains — the
     reported `left/top`). Without Xrandr, the plain fullscreen request alone still works,
     because step 3 already put the window on the right output.

  Result: client `3840x2160+3456+0`, no frame, window origin ≡ panel origin — which is what
  the weave phase depends on. Reference implementation:
  displayxr-common's `common/linux/dxr_linux_window.cpp` (`DxrLinuxWindow::create_x11`,
  `DXR_X11_NO_FULLSCREEN=1` opts out); the runtime's hosted window does the XCB equivalent in
  `src/xrt/compositor/vk_native/comp_vk_native_window_xcb.c` (#723).

  **X11 windowed: own your drag, and snap it through `xrWeaveSnapWindowRectDXR` (#1588).**
  A *windowed* handle app is free to sit off-centre (a deliberate off-centre-Kooima run),
  but it is not free to let the window manager move it. The interlace phase is a function
  of the window's absolute position in physical panel pixels, so a WM-owned drag re-lands
  the phase on an arbitrary pixel every frame and the 3D shimmers; and a mutter
  `_NET_WM_MOVERESIZE` grab cannot be intercepted by the client, which is where Windows
  hooks the same problem (`WM_WINDOWPOSCHANGING` → the DP's `snap_window_rect`). So a
  windowed X11 app should go undecorated (`_MOTIF_WM_HINTS decorations = 0`, as in step 1
  above) and **own the drag itself**: button-1 press → latch the pointer position and the
  window's root origin as the drag origin; motion → target = origin + pointer delta,
  coalescing the queued `MotionNotify` and acting on the last; pass (origin, target) to
  `xrWeaveSnapWindowRectDXR` and `XMoveWindow` to the returned point; release → ungrab.
  Snapping, not correcting, is the cure — the window only ever lands on the lens lattice,
  so the woven pattern is identical at every position the drag visits. The lattice (pitch,
  slant) is the vendor's and never leaves the display processor; the app only asks where it
  may land. Where the DP has no lattice snap the call returns the target unchanged and the
  drag is merely unsnapped, so wire it unconditionally. Reference implementation:
  `DxrLinuxWindow::set_snap_provider` + displayxr-common's `common/linux/dxr_weave_snap.h`
  (`DXR_X11_WM_DECORATIONS=1` restores the decorated, WM-dragged window).

  **Wayland substitute.** A Wayland client is never told where it is and cannot place
  itself, so there is no position to create at. The compliant substitute is
  `xdg_toplevel_set_fullscreen()` on the `wl_output` matched to the reported panel rect;
  fall back to `set_fullscreen(NULL)` and log when nothing matches. **Match in DEVICE
  pixels.** `wl_output.geometry(x,y)` is *logical* and the runtime's panel rect
  (`XrDisplayDesktopPositionDXR` `left/top` + `XrDisplayInfoDXR`
  `displayPixelWidth/Height`) is *device* pixels, so comparing them directly cannot
  succeed on a scaled desktop — measured 2026-09-20, nothing matched `3840x2160+3456+0`
  and the surface fullscreened on the laptop. The recipe: take each output's logical rect
  from `zxdg_output_v1.logical_position`/`logical_size`, derive its scale as
  `wl_output.mode ÷ logical_size` (**never** `wl_output.scale` — an integer by protocol,
  it reports 2 for a 1.6667 output), match **size** first (`wl_output.mode` and
  `displayPixelWidth/Height` are both device pixels, so they compare with no conversion at
  all) — take an unambiguous single size match even when the converted origin disagrees,
  with a warning — and use the converted device origin (`logical_position × scale`) as the
  tie-break when several outputs share the panel's mode size. A fractionally-scaled desktop is workable this way; what is not is a buffer
  the compositor has to resample — the runtime degrades such a session to flat 2D rather
  than weave into it (`NOT_1TO1:` in the log, #1595).

  **Also declare your size, in device pixels.** A `wl_surface` has no intrinsic size —
  the buffer the runtime attaches is what *defines* it — so chain
  `XrWaylandSurfaceGeometryDXR` (spec v2) with the **matched output's `wl_output.mode`
  size**, not the logical size from the configure you just acked (they are equal only at
  scale 1.0), plus that output's `wl_output.mode` refresh, and call
  `xrSetWaylandSurfaceGeometryDXR` on every later configure that changes the size. Omit it and the runtime falls back to sizing the
  swapchain to the panel, which on Wayland does not mis-size your window — it *resizes*
  it to the panel. Windowed Wayland additionally needs the compositor geometry service
  (`docs/specs/runtime/wayland-window-geometry.md`) for the phase anchor: the size comes
  from you, the position comes from the compositor. Reference implementation:
  displayxr-common's `common/linux/dxr_linux_window.cpp` (`DxrLinuxWindow::create_wayland`); full
  contract: `docs/specs/extensions/XR_DXR_wayland_surface_binding.md`.

  **macOS: read in-window mouse gestures on your NSView, not in the event pump.** A
  Metal handle session's window is placed by the runtime (ADR-050): it installs an
  `NSEvent` local monitor that takes the title-bar drag and an 8 pt band either side of
  each edge as a snapped move/resize, and swallows those events. A local monitor runs
  inside `-[NSApp sendEvent:]`, so an app that inspects `LeftMouseDown`/`LeftMouseDragged`
  as it dequeues them (`nextEventMatchingMask:` loop) sees every edge-band press **before**
  the runtime does, and a resize started a few points inside the content also rotates the
  camera. Override `mouseDown:` / `mouseDragged:` / `mouseUp:` on the content view instead
  (keep forwarding every non-key event through `[NSApp sendEvent:]`): AppKit delivers to a
  view only the presses that survive the monitor, the title bar and its own native resize
  band, and delivers drags only for a press the view took. This is a convention, not a
  lint rule. The same applies to the GL and Vulkan compositors (AppKit owns the resize
  there): a view-based handler also stops a native edge resize from rotating the scene.
  Reference: the `AppMetalView` / `AppGLView` mouse methods in `test_apps/*/cube_*_macos`.

- **INV-1.4 (Android) — Opt out of view-bounds sandboxing in YOUR manifest.** The runtime
  anchors the weave's interlace phase to your window's on-screen origin, which it learns by
  sampling `View.getLocationOnScreen()` once per frame (ADR-036 D6, #1033 — a pure window
  *move* on Android raises no resize and SurfaceFlinger repositions the layer with the old
  buffer, so there is no other signal). An OEM that applies the
  `OVERRIDE_SANDBOX_VIEW_BOUNDS_APIS` compat change makes that call return **window-relative**
  coordinates: every window then reports `(0,0)`, two side-by-side windows weave at the same
  wrong phase, and nothing anywhere errors. The opt-out is per-app, so it must be in the app's
  own `<application>` block:

  ```xml
  <property
      android:name="android.window.PROPERTY_COMPAT_ALLOW_SANDBOXING_VIEW_BOUNDS_APIS"
      android:value="false" />
  ```

  Ref: `test_apps/handle/cube_handle_vk_android/src/main/AndroidManifest.xml`. This is one of
  the Android pixel-exactness rules — the rest live in
  [§11 Android — pixel-exactness rules](#11-android--pixel-exactness-rules).

---

## 2. Display info & rendering modes (`XR_DXR_display_info`)

- **INV-2.1 — Query display info once, by chaining to `XrSystemProperties`.** Chain
  `XrDisplayInfoDXR` onto `XrSystemProperties` at `xrGetSystemProperties` time (before session
  creation). It returns static properties: `displaySizeMeters`,
  `nominalViewerPositionInDisplaySpace` (~`{0,0,0.65}`), `recommendedViewScaleX/Y`,
  `displayPixelWidth/Height`. These are **static** — do **not** re-query or change them on
  resize. Ref: `test_apps/handle/cube_handle_d3d11_win/xr_session.cpp:173-185`; header
  `src/external/openxr_includes/openxr/XR_DXR_display_info.h:46-55` (SPEC_VERSION 13).

- **INV-2.2 — `hardwareDisplay3D` is per-mode, not on `XrDisplayInfoDXR`.** It moved to
  `XrDisplayRenderingModeInfoDXR` (`XR_DXR_display_info.h:237`). Reading it off the display-info
  struct (as an older spec example shows) won't compile against current headers.

- **INV-2.3 — Enumerate rendering modes with the two-call idiom.** Use
  `xrEnumerateDisplayRenderingModesDXR`. Each `XrDisplayRenderingModeInfoDXR` carries
  `modeIndex`, `viewCount`, `viewScaleX/Y`, `tileColumns`, `tileRows`, `viewWidthPixels`,
  `viewHeightPixels`, `hardwareDisplay3D`, and (v13) `isActive` + `isRequestable`. Read
  `isActive` at startup to learn the runtime's current mode without waiting for an event.
  Ref: `test_apps/handle/cube_handle_d3d11_win/xr_session.cpp:324-327`.

- **INV-2.4 — The runtime owns the active mode; you *request*, never *set*.** Key presses are
  requests via `xrRequestDisplayRenderingModeDXR`. Update your local `currentModeIndex` **only**
  when `XrEventDataRenderingModeChangedDXR` arrives. Optimistically mutating local state
  desyncs you from the runtime.
  - Wrong: `xr.currentModeIndex = next;` then render with assumed view count.
  - Right: request, then react. Ref: request `main.cpp:300-319`; event handler
    `test_apps/common/xr_session_common.cpp:375-381`.

- **INV-2.5 — Gate your mode-toggle UI on `isRequestable`.** It's false for non-controller
  workspace clients (the shell owns mode there). HUD does this at `main.cpp:579`.

- **INV-2.6 — Re-derive per-mode state every frame.** Because the mode can change at runtime,
  recompute (don't cache across frames): `modeViewCount`, `tileColumns`, `tileRows`,
  `monoMode = !renderingModeDisplay3D[currentModeIndex]`, and refresh
  `recommendedViewScaleX/Y` from the **active** mode. Ref: `main.cpp:404-415`.

- **INV-2.7 — Eye tracking: `xrLocateViews` always returns populated views.** Query
  `XrEyeTrackingModeCapabilitiesDXR` (chained to `XrSystemProperties`) for supported modes
  (MANAGED=1, MANUAL=2, 0=none). Per-frame, chain `XrViewEyeTrackingStateDXR` to `XrViewState`;
  `isTracking` tells you whether poses are live or a vendor fallback — it does **not** mean the
  views are unpopulated. Ref: `XR_DXR_display_info.h:141-165`.

- **INV-2.8 (advisory) — MANUAL mode: handle the tracking-state event.** If you request
  `XR_EYE_TRACKING_MODE_MANUAL_DXR` you've told the vendor *not* to run its grace
  period / collapse animation / auto 2D fallback — tracking loss is **your** problem. React to
  `XrEventDataEyeTrackingStateChangedDXR` (v14, edge-triggered on every `isTracking` flip;
  also fires on mode switches into/out of untracked modes) instead of polling
  `XrViewEyeTrackingStateDXR.isTracking` per frame: run your own transition, then
  `xrRequestDisplayRenderingModeDXR` a 2D mode when ready. MANAGED apps may ignore the event
  (the vendor handles the lifecycle). Per-mode tracking capability is queryable by chaining
  `XrDisplayRenderingModeTrackingInfoDXR` at enumerate time (opt-in handshake — pre-set each
  element's `type` and `next`; reference: `cube_handle_d3d11_win/xr_session.cpp`). Ref:
  `XR_DXR_display_info.h` v14 block, `docs/specs/vendor/eye-tracking-modes.md`.

- **INV-2.9 (advisory) — Ease every mode switch through `dxr::ModeSwitch`.** The runtime
  switches a rendering mode in **one frame**: the atlas recipe, the DP's weave-vs-flat choice and
  the switchable lens follow the mode the moment it lands (ADR-028), on every platform and every
  graphics API. It never ramps the stereo disparity; that is app content. An app that calls
  `xrRequestDisplayRenderingModeDXR` straight from a key press therefore snaps between full
  parallax and flat. Route V / 0 / 1 through displayxr-common's `mode_switch.h` (a driver
  exposes two rendering modes at run time, mode 0 = 2D and mode 1 = its 3D mode, ADR-065;
  digits 2-8 select nothing). Call
  `dxr::ModeSwitch::step(dt, want, modeCount, modeViewCounts, currentMode, steadyIpd)` once per
  frame, submit the returned `ipd` as the rig's `ipdFactor` (zones apps multiply each zone's
  `ipdFactor` by it, with `steadyIpd = 1`), and call the request only on the frame it returns
  `fire`. The sequencer flattens **before** requesting 2D, and requests 3D **before** growing
  the depth back. Windows `XrSessionManager` apps call `XrSessionUpdateModeSwitch()`, a wrapper
  over the same function.
  - Wrong: `if (vPressed) xrRequestDisplayRenderingModeDXR(session, next);`
  - Right: `test_apps/handle/cube_handle_metal_macos/main.mm` (search `ModeSwitch::step`);
    zones: `test_apps/handle/cube_zones_metal_macos/main.mm` (`g_modeRamp`).
  - Contract and wiring: displayxr-common README, *Smooth 2D↔3D transitions*.
    `DXR_TEST_MODE_TOGGLE_S=<s>` makes the in-tree macOS cube apps toggle 3D↔2D by themselves
    every `<s>` seconds and log each ramp frame (`ModeSwitch trace:`), so you can verify the ramp
    without pressing keys.

- **INV-2.10 — Re-read the rendering-mode table on `XrEventDataRenderingModeTableChangedDXR`.**
  A screen's 3D mode can change while your app runs (ADR-066): the user picks another 3D mode in
  the Dashboard or the CLI, and the runtime remaps slot 1 under an **unchanged** active index. So
  `XrEventDataRenderingModeChangedDXR` (sent on an index change) says nothing; the runtime queues
  `XrEventDataRenderingModeTableChangedDXR` instead (`XR_DXR_display_info` v27). On it, run the
  same `xrEnumerateDisplayRenderingModesDXR` read you do at start-up, adopt the event's
  `activeModeIndex`, and retile: the active mode's view count, tile grid and scale are what moved.
  Re-read the table on `XrEventDataRenderingModeChangedDXR` too. **Never recreate the swapchain
  here** (INV-4.9): it was sized once at the stated worst case (INV-4.2), which fits every table.
  - Wrong: enumerate once after `xrCreateSession` and keep that copy. An app that began in a
    1-view slot 1 ("Same as 2D") then renders one eye into every tile after a switch to Anaglyph
    (#2852, fixed in the in-tree apps by #2875).
  - Right: one enumerate function, called after `xrCreateSession` and from both events'
    handlers — `EnumerateRenderingModes()` in `test_apps/handle/cube_handle_metal_macos/main.mm`;
    Android: `enumerate_rendering_modes()` in `test_apps/zones/cube_zones_vk_android`. With
    displayxr-common, `dxr::ModeTable::refresh()` on `dxr::DecodeRenderingModeTableChanged()`, or
    drain events through `PollEvents()` (v2.37.0 and later), which does all of it.
  - **Lint.** `check_displayxr_app.py` checks every leg that reads the table: **error** when the
    leg never handles the event (no type constant, struct or `DecodeRenderingModeTableChanged`,
    and no displayxr-common `PollEvents()` call; an app whose own CMake pins displayxr-common
    below v2.37.0 does not get the `PollEvents()` credit); **warning** when it handles the event
    but no enumerate, `refresh()`, or call of a function that enumerates appears in the handler
    (a heuristic over the handler region, the same one INV-4.9 uses).

---

## 3. Views — the locate-views gotcha

- **INV-3.1 — Begin the right view configuration; locate over a MAX-sized buffer (8); render
  and submit the *active mode's* count.** Which half of this applies to you is decided by one
  question: **does your app render more than two views of content?**

  - **A stereo-fixed app** (Unity-style, and every app that renders exactly one left/right
    pair) begins `XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO`, which reports **exactly 2**
    views and rejects a projection layer with `viewCount > 2`. `XrView views[2]` is correct
    here, and there is nothing to opt into.
  - **An N-view app** enables `XR_DXR_display_info`, finds
    `XR_VIEW_CONFIGURATION_TYPE_PRIMARY_MULTIVIEW_DXR` in `xrEnumerateViewConfigurations`,
    and **begins its session with that type**. Only then does the runtime report (and
    accept) the device's max view count across modes. Under `PRIMARY_STEREO` the runtime
    reports 2 no matter what the device can do. Full model:
    [`docs/reference/view-configuration-model.md`](../reference/view-configuration-model.md).

  Then two distinct counts are in play, and conflating them is the single most common bug:
  1. `xrLocateViews` fills an array sized to `XRT_MAX_VIEWS` (8, max across all modes); only the
     first `viewCountOutput` entries are valid.
  2. The number of views you actually **render and submit** is the **active mode's**
     `viewCount`, *not* the locate output and *not* a hardcoded 2.

  - **Right** — pick the view configuration once, at startup (before `xrBeginSession`):
    ```cpp
    uint32_t n = 0;
    xrEnumerateViewConfigurations(instance, systemId, 0, &n, nullptr);
    std::vector<XrViewConfigurationType> types(n);
    xrEnumerateViewConfigurations(instance, systemId, n, &n, types.data());

    XrViewConfigurationType viewConfig = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    if (appRendersNViewModes) {                       // false for a stereo-fixed app
        for (auto t : types)
            if (t == XR_VIEW_CONFIGURATION_TYPE_PRIMARY_MULTIVIEW_DXR) { viewConfig = t; break; }
    }
    // use `viewConfig` for xrEnumerateViewConfigurationViews, XrSessionBeginInfo
    // ::primaryViewConfigurationType AND XrViewLocateInfo::viewConfigurationType.
    ```
    Never hardcode the DXR type: it is only enumerated when `XR_DXR_display_info` is enabled,
    and naming it otherwise is `XR_ERROR_VALIDATION_FAILURE`. In-tree that probe is packaged
    as a one-call header-only helper — `DxrSelectViewConfigType(instance, systemId)` in
    `test_apps/common/dxr_view_config.h` — which returns `PRIMARY_MULTIVIEW_DXR` when the
    runtime enumerates it and degrades to `PRIMARY_STEREO` otherwise, so it is safe to call
    unconditionally. Store the result once and feed **that same variable** to every
    view-configuration-typed call.
  - **Wrong for an N-view app** (has shipped as `XR_ERROR_SIZE_INSUFFICIENT` — quad mode =
    4 views). Perfectly fine for a stereo-fixed app on `PRIMARY_STEREO`:
    ```cpp
    XrView views[2];
    xrLocateViews(session, ..., 2, &count, views);   // too small under MULTIVIEW_DXR
    for (int eye = 0; eye < 2; eye++) { ... }          // hardcoded 2
    ```
    Documented at `docs/specs/runtime/multiview-tiling.md:176`.
  - **Wrong, and the one the linter now flags as an error:** deriving `eyeCount` from
    `xrEnumerateDisplayRenderingModesDXR`'s per-mode `viewCount` while still beginning
    `PRIMARY_STEREO`. The runtime reports 2 and rejects a `viewCount > 2` submission, so the
    app breaks the first time it lands in a 4-view mode. Enumerate rendering modes **and**
    opt into `PRIMARY_MULTIVIEW_DXR`, or stay stereo-fixed on both.
  - **Right** — locate into 8:
    ```cpp
    uint32_t viewCount = 8;  XrView views[8];
    for (uint32_t i = 0; i < 8; i++) views[i] = {XR_TYPE_VIEW};
    xrLocateViews(xr.session, &locateInfo, &viewState, 8, &viewCount, views);
    ```
    (`test_apps/common/xr_session_common.cpp:444-451`)
  - **Right** — bound the render loop by the active mode's count, clamp array reads:
    ```cpp
    uint32_t modeViewCount = (renderingModeCount > 0 && idx < renderingModeCount)
        ? renderingModeViewCounts[idx] : 2;
    int eyeCount = monoMode ? 1 : (int)modeViewCount;
    // ...
    int safeIdx = (eye < (int)viewCount) ? eye : 0;        // never read past valid region
    EndFrame(..., projectionViews.data(), eyeCount);        // submit eyeCount, not 2
    ```
    (`test_apps/handle/cube_handle_d3d11_win/main.cpp:404-415,719,761,791-793`)
  - **Rendering** fewer views than the begun configuration reports is normal — that is what
    a 2D or stereo mode means. **Submitting** fewer is not: see INV-3.4.

- **INV-3.2 — Use dynamic/`XRT_MAX_VIEWS`-sized arrays for projection views.** Allocate
  `std::vector<XrCompositionLayerProjectionView>(locatedCount, ...)` each frame — sized to
  the **located** count, not the rendered one (INV-3.4). Ref:
  `main.cpp:412`; VK equivalent `test_apps/handle/cube_handle_vk_win/main.cpp:537,566`.
  A stereo-fixed app on `PRIMARY_STEREO` may use a fixed 2-element array — the located count
  there is always 2 — but the dynamic form costs nothing and survives a later opt-in to
  `PRIMARY_MULTIVIEW_DXR`.

- **INV-3.4 — Submit the LOCATED view count; alias the inactive tail.** (ADR-041)
  `xrEndFrame` requires `XrCompositionLayerProjection::viewCount` to equal what
  `xrLocateViews` returned, for **every** view configuration type. That is core OpenXR, not
  a DisplayXR rule: *"`viewCount` must be equal to the number of view poses returned by
  `xrLocateViews`"* and *"all views associated with projection layers must be supplied"*.

  You still **render** only the active mode's views. You close the gap by pointing each
  inactive view at content you already rendered this frame:

  ```c
  XrViewActivityStateDXR activity = {XR_TYPE_VIEW_ACTIVITY_STATE_DXR};
  XrViewState viewState = {XR_TYPE_VIEW_STATE, &activity};
  uint32_t located = 0;
  xrLocateViews(session, &locateInfo, &viewState, 8, &located, views);

  for (uint32_t i = 0; i < eyeCount; i++) { /* render + fill projViews[i] */ }

  // [eyeCount, located): keep each view's OWN located pose/fov, alias view 0's subImage.
  DxrAliasInactiveViews(projViews.data(), views.data(), located, eyeCount);
  projLayer.viewCount = located;
  ```

  `DxrAliasInactiveViews()` lives in `test_apps/common/dxr_view_config.h` and every in-tree
  app uses it; apps outside this repo take the same helper from displayxr-common's
  `dxr_view_config.h` (`displayxr::rules`) rather than pasting a copy.
  `activity.activeViewCount` is the runtime's own answer for how many views are
  live this frame — prefer it to deriving the number from the rendering mode.
  Under `PRIMARY_MULTIVIEW_DXR` it can be LARGER than the mode's view count: a window
  spanning two displays gets one view set per display (multi-screen M3, `XR_DXR_display_info`
  v22), so `activeViewCount` is the sum and, on a system that can split a window (desktop
  Linux with two DP-backed screens), the reported count is the device max times 2. An app that renders `[0, activeViewCount)`, each view into its own
  subImage, is correct without knowing why. To render each display's views at that
  display's resolution, chain `XrViewDisplayBindingsDXR` beside `XrViewActivityStateDXR`:
  each binding names a display, its `segmentRect` (window px) and its contiguous view
  range; render local view `j` of a binding into tile `j` at the segment's position
  (`cube_handle_vk_linux` does exactly this). INV-3.1 and INV-3.4 already lint the rest
  (begin multiview, submit the located count, alias the tail), so there is no separate rule.

  **Every leg of a multi-platform app needs its own call.** `check_displayxr_app.py` checks
  INV-3.4 per top-level platform directory (`windows/`, `macos/`, `linux/`, `android/`, …):
  one leg adopting the helper does not cover another that still under-submits (#1612).

  Two consequences that catch people:
  - **A 3D zone layer is a projection layer.** `XR_DXR_display_zones` submits each 3D zone as
    an `XR_TYPE_COMPOSITION_LAYER_PROJECTION`, so every zone layer carries the located count
    too, aliased **within that zone** (zone tile 0's subimage, not the display's).
  - **An `XrWeaveSubmitLayoutDXR::viewCount` is NOT this.** A weave-RPC probe that never calls
    `xrEndFrame` is out of scope; mark it `DXR_STEREO_FIXED_APP` and move on.

  The old under-submit allowance is staged out through `DXR_UNDER_SUBMIT` (default `1`, which
  still accepts a 1-view layer in a 1-view mode — `PRIMARY_STEREO` or `PRIMARY_MULTIVIEW_DXR`,
  #1612 — and logs it once per session). Do not build on it: the window closes once every demo
  aliases its inactive views.

- **INV-3.5 (advisory) — Viewer-independent content chains `XrViewLocateFixedViewerDXR`.**
  (`XR_DXR_display_info` v25.) Asking `xrLocateViews` for a viewer is what starts a
  viewer-tracking provider — on a display that does not track the viewer itself, a webcam
  tracker opens its camera on the first such locate. A video player (2D, side-by-side,
  top-bottom), a stereo photo viewer or a flat UI renders the same picture wherever the viewer
  is, so it should say so and get the nominal viewer's fixed views instead:

  ```c
  XrViewLocateFixedViewerDXR fixedViewer = {XR_TYPE_VIEW_LOCATE_FIXED_VIEWER_DXR};
  fixedViewer.fixedViewer = contentIsViewerIndependent ? XR_TRUE : XR_FALSE;
  locateInfo.next = &fixedViewer; // beside any XR_DXR_view_rig descriptor
  ```

  Per call, so an app that shows both kinds sets it only while the viewer-independent content
  is on screen. Never for content rendered from a 3D scene (a model, a splat, a game):
  look-around is the point there. Gate on the extension's spec version (`>= 25`); an older
  runtime ignores the struct. Spec: `docs/specs/extensions/XR_DXR_display_info.md`
  § *Fixed-viewer locates*.

---

## 4. Swapchain sizing & tiling

- **INV-4.1 — There are two swapchains; you only render into one.** The **app swapchain**
  (`xrCreateSwapchain`) holds your tiled atlas; the **target swapchain** holds the weaved output
  and is owned by the compositor — never touch it. They never share images. Ref:
  `docs/specs/runtime/swapchain-model.md:6-21`.

- **INV-4.2 — Size the app swapchain once, to the worst-case atlas across all modes.** Do not
  resize it on window resize or mode change. This is unchanged by which view configuration you
  begin (INV-3.1): the atlas geometry comes from the **rendering mode's** tile grid, which a
  stereo-fixed app can still be placed into — it just paints the first two tiles.
  ```cpp
  for (mode i) {
      aw = tileColumns[i] * scaleX[i] * displayPixelWidth;
      ah = tileRows[i]    * scaleY[i] * displayPixelHeight;
      maxAtlasW = max(maxAtlasW, aw);  maxAtlasH = max(maxAtlasH, ah);
  }
  ```
  Ref: `test_apps/common/xr_session_common.cpp:200-225`.

  **Since `XR_DXR_display_info` v28, size at the worst case the runtime states**
  (`XrDisplayRenderingWorstCaseDXR`, chained on `XrSystemProperties`): the loop above covers only
  the session screen's two slots, but the table follows the window to other screens and other 3D
  modes (ADR-047 Amendment 10), so a window moved to a larger screen would overflow a swapchain
  sized from it. Take `max(maxAtlasWidthPixels, loop)` × `max(maxAtlasHeightPixels, loop)`; keep the
  loop as the fallback for an older runtime (the struct then stays zero). A layered (array)
  swapchain takes the `maxView*` fields. The same applies to a live 3D-mode change (ADR-066): the
  runtime never asks you to recreate the swapchain (Amendment 2, the `RECREATE_SWAPCHAINS` bit is
  reserved and never set), so the size you pick at start-up must already cover every table it can
  switch to. displayxr-common's `CreateSwapchain(xr, arraySize)` does this from v2.37.0
  (`dxr::SizeFromWorstCase`).

  **Lint (WARN, advisory).** `check_displayxr_app.py` flags a leg that reads the rendering-mode
  table, submits a projection layer and calls `xrCreateSwapchain` without naming
  `XrDisplayRenderingWorstCaseDXR` (or `dxr::SizeFromWorstCase`), unless it creates the swapchain
  through displayxr-common's `CreateSwapchain(XrSessionManager&, ...)`. It is a warning because a
  text match cannot tell which `xrCreateSwapchain` is the projection one or whether the struct it
  names reaches the size, and because an app sized from the table still runs (the runtime
  resamples a view that overflows); it is wrong only on a larger screen or 3D mode.

- **INV-4.3 — Per-tile render size = window (canvas) × scaleXY, NEVER display size.** This is
  the one you called out. `scaleX/Y` is the **active mode's** `viewScaleX/Y`.
  - **Wrong:** `renderW = displayPixelWidth / 2;` (the legacy hardcoded hack —
    `multiview-tiling.md:13`).
  - **Right** (clamp to the swapchain's per-tile capacity):
    ```cpp
    uint32_t maxTileW = tileColumns ? swapchain.width  / tileColumns : swapchain.width;
    uint32_t maxTileH = tileRows    ? swapchain.height / tileRows    : swapchain.height;
    renderW = (uint32_t)(g_windowWidth  * recommendedViewScaleX);
    renderH = (uint32_t)(g_windowHeight * recommendedViewScaleY);
    if (renderW > maxTileW) renderW = maxTileW;
    if (renderH > maxTileH) renderH = maxTileH;
    ```
    (`test_apps/handle/cube_handle_d3d11_win/main.cpp:705-717`; VK `cube_handle_vk_win/main.cpp:368-382`)
    For a `_texture` app, substitute **canvas** size for window size.
  - **Pre-rendered pairs** (a stereo file, an offline render) follow the same rule: resample each
    eye to `renderW × renderH`, letterboxing if the aspect differs, and submit that rect. An eye
    submitted at window size when the active mode's view scale is below 1 makes the runtime log
    `VIEW SIZE MISMATCH`.

- **INV-4.4 — Lay tiles top-left, report the exact subImage rect.** Tile `(col,row) = (eye %
  tileColumns, eye / tileColumns)`; viewport at `(col*renderW, row*renderH)`; set
  `projectionViews[eye].subImage.imageRect` to that offset+extent. The compositor crops to the
  content region before the display processor. Ref: `main.cpp:720-758`.

- **INV-4.5 — Mono (2D) mode: 1 view, tile (0,0), full window res.** When `monoMode`,
  `eyeCount = 1`, render at full window resolution, center-eye = average of the located eyes.
  The runtime accepts `viewCount == 1` only in a 2D/non-3D mode. Ref: `main.cpp:415,632-644,707-711`.

- **INV-4.6 — Color space: request an sRGB swapchain.** The display panel is sRGB, and the
  runtime reads a swapchain the way OpenXR says to: an `*_SRGB` format holds **encoded** colour and
  reaches the panel as stored; every other format "will be treated as linear values" and is
  **sRGB-encoded** on the way to the panel (#1589). So what you store must match the format you
  asked for.
  - **Do this — request an sRGB swapchain format:** `..._UNORM_SRGB` (D3D11/D3D12),
    `GL_SRGB8_ALPHA8` (GL), `..._SRGB` (Vulkan), `MTLPixelFormat*sRGB` (Metal). Then you are
    correct **either way you render into it**:
    - render in linear and let the GPU encode on write — `GL_FRAMEBUFFER_SRGB` on / an `_SRGB`
      RTV / an sRGB color attachment, *or*
    - write display-referred (already gamma-encoded) bytes directly with GPU sRGB-write off.
    Don't do both (double-encode → washed out).
  - **Vulkan: "GPU sRGB-write off" means a raw copy, not a blit or a clear.** Since v2.18.0
    (#1559) the `VkImage` you get back is really `*_SRGB`, as `XR_KHR_vulkan_enable` requires
    (earlier runtimes handed back an UNORM image, which hid the mistakes below). On an `*_SRGB`
    image, `vkCmdBlitImage` encodes on write (and decodes an `*_SRGB` source on read), and clear
    values (`vkCmdClearColorImage`, render-pass `loadOp` clears) are linear and get encoded. So:
    - to move display-referred bytes from an UNORM intermediate into the swapchain, blit into a
      scratch image of the swapchain's UNORM sibling, then `vkCmdCopyImage` into the swapchain
      (a copy never converts). This is byte-exact on any runtime;
    - clear with the linearized colour (sRGB EOTF), not the display-referred one.
  - **A linear / UNORM swapchain (`R8G8B8A8_UNORM`, `GL_RGBA8`, …) holds LINEAR values** and the
    runtime encodes it. Display-referred (already gamma-encoded) bytes stored in one are encoded a
    **second** time → **washed out**: lifted blacks, desaturated colour (a splat demo's authored
    `(229,182,127)` reaches the atlas as `(243,220,187)`). This is the #1589/#1610 format-honest
    colour model, shipped per backend — D3D11 in v2.21.0, D3D12 v2.21.1, GL v2.21.2, **Vulkan
    (`vk_native`, incl. Android) v2.21.7**, and **Metal** in the first release after v2.32.0
    (ADR-044 §1 — the last backend that still passed UNORM bytes through). Before those
    releases a UNORM swapchain *was* a byte passthrough, which is why an app that picked UNORM and
    wrote display-referred bytes looked right until it met a newer runtime — including a leg that
    lagged its siblings (an Android leg that still preferred `{R8G8B8A8_UNORM, B8G8R8A8_UNORM}`
    after the desktop legs had moved to `_SRGB`). **Every leg of a multi-platform app must make the
    same `_SRGB`-first choice** — route it through one shared helper rather than a per-leg
    preference list; `scripts/check_displayxr_app.py` flags a UNORM-first preference per leg.
  - **A/B on a runtime:** `DXR_COLOR_LEGACY_UNORM_ENCODED=1` restores the old passthrough reading
    of UNORM (on Android: `adb shell setprop debug.xrt.DXR_COLOR_LEGACY_UNORM_ENCODED 1`, then
    relaunch the app). If that makes a washed-out app look right, the app is storing
    display-referred bytes in UNORM — fix the app, the knob is a diagnostic, not a setting.
  - **Data textures (normal, AO, roughness, metalness) are ALWAYS linear — never sRGB.** Only
    albedo/color is sRGB; sample those through an `_SRGB` texture view (or decode in-shader) so
    lighting runs in linear, then write your result into the sRGB swapchain per above.
  - **In-process vs service:** this is the in-process native-compositor contract. The D3D11
    *service* (workspace) path color-manages differently (it linearizes app swapchains into a
    linear atlas — see the canonical reference). As an app author you don't depend on which path
    runs you: request an sRGB swapchain and write a correctly-encoded image, and both paths are
    correct.
  - **The per-backend contract** (enumerated order, what each backend does with `_SRGB` vs UNORM
    vs float, what the DP receives, which CTS test pins it, which rows are not CTS-covered):
    [ADR-044](../adr/ADR-044-colour-contract-per-backend.md).
  - Reference: PRs [#407](https://github.com/DisplayXR/displayxr-runtime/pull/407) (GL) and
    [#408](https://github.com/DisplayXR/displayxr-runtime/pull/408) (D3D11/D3D12/Vulkan/Metal),
    which established the cross-API sRGB-passthrough contract, plus
    `docs/architecture/compositor-pipeline.md#color-space-handling-d3d11-service-compositor`.
    As of #408 **all five in-process native compositors pass sRGB swapchains through correctly**;
    the broader color-management design is tracked in
    [#409](https://github.com/DisplayXR/displayxr-runtime/issues/409).

- **INV-4.7 — Clear the WHOLE `imageRect` you declare — every pixel the runtime blits must be
  written.** The compositor copies the *entire* `subImage.imageRect` you report (INV-4.4) into the
  atlas; it does **not** know which sub-region you actually drew. Any pixel inside that rect you
  leave unwritten is undefined GPU memory — on MoltenVK that reads as **opaque magenta**, and in
  transparent-background mode it becomes an opaque fill where you expected the desktop to show.
  - If you render into only part of a tile (e.g. an avatar confined to the bottom band, the rest
    meant to be see-through), **clear the full tile to `(0,0,0,0)` first** (a load-op clear, a
    `vkCmdClearColorImage`, or a full-viewport clear pass) before drawing — exactly as you already
    clear the rendered region. Don't rely on the runtime to mask it.
  - Alternatively, **shrink `imageRect` to cover only the pixels you wrote** — then the unwritten
    area is outside the declared rect and never blitted. (Prefer the clear when the layer's
    placement/aspect must stay fixed.)
  - This bites hardest with transparent backgrounds + flat-2D zones (`XR_DXR_local_3d_zone`
    Local2D): a transparent 2D pixel reveals whatever is woven beneath it, so an unwritten
    projection band shows through as garbage instead of the desktop. (Runtime hardening for the
    macOS alpha-native path landed in #568, but clearing the full rect is the portable fix and the
    app's responsibility.) Ref: `#568`, `#392`.

- **INV-4.8 — Layered (array) swapchains are allowed; address views by `imageArrayIndex`, and
  clear depth PER SLICE.** Instead of the tiled atlas (INV-4.4), an app MAY submit a single
  `arraySize = N` swapchain and render view `vi` into array slice `vi` — the single-pass-instanced
  layout engines use. Then set `subImage.imageArrayIndex = vi` and `imageRect` to the whole slice
  (offset `{0,0}`); do **not** also tile by `imageRect`. The runtime honors either layout on every
  backend ([ADR-032](../adr/ADR-032-array-layered-swapchains-first-class.md)); a layered swapchain
  only drives modes whose `view_count <= arraySize` (arrays don't scale to N-view light-field —
  that stays tiled).
  - **Depth must be cleared per slice.** Every slice renders full-viewport into the *same* depth
    buffer, so a once-per-frame clear lets slice 1 z-test against slice 0's depth and the other
    eye's geometry punches a shadow through (a subtle right-eye shadow). Clear depth at the start of
    **each** slice's render (D3D11/D3D12 `ClearDepthStencilView`, GL `glClear(GL_DEPTH_BUFFER_BIT)`,
    VK render-pass `loadOp = CLEAR` per per-slice framebuffer). Tiled views are immune — their tile
    viewports occupy disjoint depth regions and share one clear. Ref: `#613`, `#681`.

- **INV-4.9 — On a view-size change, MOVE `subImage.imageRect`. Never reallocate from the event
  handler.** An app that enables the Khronos
  [`XR_EXT_view_configuration_views_change`](../specs/extensions/XR_EXT_view_configuration_views_change.md)
  gets `XrEventDataViewConfigurationViewsChangedEXT` whenever
  `xrEnumerateViewConfigurationViews` would return different `recommendedImageRect*` values.
  **Do not call `xrCreateSwapchain` from that handler.** Re-enumerate, recompute your tile rects,
  and keep the swapchain you already have.

  Why this is safe rather than merely allowed: the extension forbids the runtime from ever moving
  `maxImageRect*` or either sample count — **only the two `recommended*` fields change** — and
  INV-4.2 already requires you to size at the worst case. So, in the spec's own words, *an app that
  sized at `maxImageRect*` never needs to reallocate*. No VU ties the event to swapchain lifetime:
  `xrCreateSwapchain` is a `should:` and ignoring the event entirely is an explicit `may:`.

  The anti-pattern is real and has a name — LÖVR's handler calls `createSwapchains()`
  unconditionally on the event. Copying that shape reintroduces exactly the reallocation stutter
  the worst-case swapchain exists to prevent. Filter on **both** `systemId` and
  `viewConfigurationType` (the event is instance-level and carries no `XrSession`), and expect at
  most one event per view configuration per second — the runtime coalesces, as the spec requires.
  Advisory rule (WARN). Ref: `#1488`.

  **The same holds, with no exception, for `XR_DXR_display_info`'s mode events**
  (`XrEventDataRenderingModeTableChangedDXR`, `XrEventDataRenderingModeChangedDXR`). ADR-066
  Amendment 2 dropped swapchain recreation (C2/C3 are not planned): the
  `XR_RENDERING_MODE_TABLE_CHANGE_RECREATE_SWAPCHAINS_BIT_DXR` flag is reserved and never set, so
  there is no case in which these handlers create a swapchain. Re-read the table (INV-2.10) and
  move the rects inside the swapchain you sized at the stated worst case (INV-4.2). The linter
  reports `xrCreateSwapchain` in one of these handlers as an **error**, and code that branches on
  the reserved bit as a warning (a recreate path that can never run).

- **INV-4.10 — Vulkan: keep ≥2 frames in flight, ONE `vkQueueSubmit` per frame, never wait the
  frame you just submitted.** How you feed the GPU is part of rendering correctly into the
  swapchain, not an optimisation, because on mobile it decides the GPU clock. The rule is
  platform-neutral:
  1. **≥2 frames in flight** (3 is the measured default) — a ring of command buffers + fences
     indexed by frame slot, not one of each.
  2. **Exactly one `vkQueueSubmit` per frame per queue.** All tiles/views of the atlas go into
     one command buffer, ordered by a barrier between tiles — never one submit per tile or per eye
     (with or without a wait in between).
  3. **Never wait the fence of the frame you just submitted.** The only wait on the hot path is on
     the slot's fence from N frames ago (normally long signalled).
  4. **No `vkQueueWaitIdle` / `vkDeviceWaitIdle` on the steady-state frame path.**
  5. **Command buffers are allocated once and reset** (`vkResetCommandBuffer` / a per-slot pool
     reset) — never `vkAllocateCommandBuffers` + `vkFreeCommandBuffers` per frame.

  **Why.** Mobile GPU governors pick the clock from GPU *busy %*. A loop that submits, waits, then
  submits again leaves the GPU idle while the CPU waits, so the governor reads ~50 % busy and parks
  the GPU at about a third of its clock — every frame is then slower, which keeps it idle. Measured
  on Adreno 740 (`msm-adreno-tz`, ADPF hint sessions unsupported): the GPU sits near 220 MHz of
  680, ~10 fps ([#1917](https://github.com/DisplayXR/displayxr-runtime/issues/1917); see
  [android-build-guide § Low frame rate with an idle-looking GPU](../getting-started/android-build-guide.md#low-frame-rate-with-an-idle-looking-gpu-the-clock-never-ramps-1917)).
  Per-frame command-buffer allocation adds a fresh zeroed allocation in the Adreno driver every
  frame ([#1935](https://github.com/DisplayXR/displayxr-runtime/issues/1935) /
  [#1936](https://github.com/DisplayXR/displayxr-runtime/pull/1936) — the runtime's own `vk_native`
  compositor was fixed the same way). On a desktop dGPU the same mistake costs only the lost
  CPU↔GPU overlap, which is why it survives desktop testing.

  **Evidence.** `displayxr-demo-modelviewer` on the Leia phone went **13 → 30 fps** by keeping 3
  frames in flight with one submit per frame and nothing else changed
  ([modelviewer#170](https://github.com/DisplayXR/displayxr-demo-modelviewer/pull/170)).

  **Sanctioned pattern — `dxr::VkFrameRing`** (displayxr-common `common/vk_frame_ring.h`,
  ≥ v2.28.0, header-only; [displayxr-common#74](https://github.com/DisplayXR/displayxr-common/pull/74)):
  ```cpp
  dxr::VkFrameRing ring;                       // init(device, physDevice, queue, family, cfg) once
  // per frame:
  xrWaitFrame / xrBeginFrame / xrLocateViews
  xrAcquireSwapchainImage + xrWaitSwapchainImage
  VkCommandBuffer cmd = ring.beginFrame();     // waits only the slot from N frames ago
  for (uint32_t i = 0; i < viewCount; ++i) {
      if (i > 0) dxr::VkFrameRing::tileBarrier(cmd);   // shared targets between tiles
      // ... record tile i into its atlas sub-rect (per-slot UBO via ring.viewUbo(i, &dynOff)) ...
  }
  ring.endFrame();                             // the ONE vkQueueSubmit; never waits
  xrReleaseSwapchainImage                      // AFTER endFrame: the runtime composes on the same queue
  xrEndFrame
  ```
  **Allowed exceptions:** genuine one-off uploads (textures, meshes, a static quad-layer fill) go
  through `ring.submitImmediate()` — the one named blocking escape hatch; resize and teardown drain
  with `ring.waitAll()`; a resource the GPU may still be reading is released with
  `ring.deferDestroy()`. `DXR_VK_FRAMES_IN_FLIGHT=1` reproduces the anti-pattern for an A/B
  (desktop only — Android processes pass `Config::framesInFlight` explicitly).

  **Lint (WARN, advisory).** `scripts/check_displayxr_app.py` finds the enclosing function of every
  `vkQueueSubmit` in a `.c/.cc/.cpp/.cxx/.mm` source by brace matching (falling back to a ±60-line
  window when no function body can be delimited) and judges it only if it is on the **frame path**
  — it records a draw / render pass / dispatch, calls `xrWaitFrame`/`xrBeginFrame`/`xrEndFrame`, or
  is named `*render*` (not `*Renderer*`) / `*draw*` / `*frame*` / `*present*`. Any other function is
  treated as a one-off upload and left alone. In a frame-path function it flags: (a)
  `vkQueueWaitIdle`/`vkDeviceWaitIdle` anywhere in the body; (b) `vkWaitForFences` *after* the
  submit on the same handle passed as its fence; (c) `vkAllocateCommandBuffers` **and**
  `vkFreeCommandBuffers` both in the body. As INFO only, (d) one un-indexed fence waited at the top
  of the function and signalled by its submit (at most one frame in flight — a fence reached through
  a slot pointer looks the same to a text matcher). A deliberate blocking submit (a capture
  readback tool, a single-shot test) is exempted with `// dxr-lint: allow-blocking-submit <reason>`
  on the submit line or on the function's signature line. It does not see a per-frame drain hidden
  behind a helper call in another function, and does not count submits per frame. Ref: `#1917`,
  `#1935`, `modelviewer#170`, `displayxr-common#74`.

---

## 5. Texture apps: express regions via display-zones

A `_texture`-class app hands the runtime a shared GPU surface (shared texture / IOSurface) and a
real HWND/NSView. The runtime composites its **multi-zone result** into that surface and the app
blits the full composite to its window. Where the 3D content lives, and what 2D content surrounds
it, is expressed entirely through [`XR_DXR_display_zones`](../specs/extensions/XR_DXR_display_zones.md)
— **not** the legacy output-rect/surround entry points, which were **removed** (ADR-031; see
[`docs/roadmap/surround-zones-deprecation.md`](../roadmap/surround-zones-deprecation.md)).

Authoring pattern: one `XrDisplayZoneDXR` per 3D region (chained onto the projection layer for
that zone), one `XrCompositionLayerLocal2DDXR` per 2D region, and an optional per-pixel `wishMask`.
Both 3D-zone projection layers and Local2D layers are submitted **transparent** — a zone confines
its own content by definition, so there is no full-window backer. Reference apps:
`cube_zones_texture_d3d11_win`, `cube_zones_texture_d3d12_win`, `cube_zones_texture_metal_macos`.

- **INV-5.1 — Express the 3D region as a zone, not an output rect.** Declare the canvas sub-rect
  where weaved 3D appears with an `XrDisplayZoneDXR` (client-area pixels), one per 3D zone. The
  zone's offset/size flow to the DP as `canvas_offset_x/y` + `canvas_width/height`; vendor weavers
  compute lenticular phase from that screen-space position, so the offset is load-bearing. A
  single full-window 3D zone is the degenerate handle-app geometry. Ref:
  [`XR_DXR_display_zones.md`](../specs/extensions/XR_DXR_display_zones.md); reference app
  `cube_zones_texture_d3d11_win`.

- **INV-5.2 — The shared surface is worst-case-sized (ADR-010); present the full composite.**
  Allocate the shared surface **once** at the worst-case atlas size (INV-4.2 formula:
  `max over modes of tileColumns×viewScale×displayPixels`), never resize it — a 2560×1440 BGRA8
  surface is ~14 MB. The runtime composites every zone into it and the app reads it back / blits
  it to its window. The zone rects (not the surface) are what change on resize. Ref: `ADR-010`.

- **INV-5.3 — Express 2D regions as Local2D zones, submitted transparent.** Each 2D region
  outside (or beside) a 3D zone is one `XrCompositionLayerLocal2DDXR`, written with correct alpha
  so it composites over/under weaved content per the zone-layer rules. There is no separate
  "surround" surface and no strip-blit — the runtime composites Local2D and 3D zones together.
  Ref: `cube_zones_texture_d3d11_win`; zone-layer composition rules in
  [`XR_DXR_display_zones.md`](../specs/extensions/XR_DXR_display_zones.md).

- **INV-5.4 — Whole `imageRect` written, esp. for transparent Local2D.** As in INV-4.7, clear the
  full declared rect (or shrink the rect) so no undefined pixels reach a transparent 2D zone and
  reveal woven content beneath. Ref: `#568`, `#392`.

- **INV-5.5 — View dims & Kooima use the 3D zone's canvas size, not the full window.** Feeding the
  full window/display size into Kooima for a zoned `_texture` app gives wrong perspective/aspect.
  Ref: `multiview-tiling.md`; `swapchain-model.md`.

- **INV-5.6 — Zones-by-default: NEW apps should submit zones frames even with a single full-window
  canvas** (the degenerate single-zone case, `XR_DXR_display_zones` §6 / ADR-027). Chain one
  full-window `XrDisplayZoneDXR` on locate + projection every frame. Why: on a *legacy* frame the
  #439 supersede rule keys canvas authority on Local2D presence, so a transient Local2D overlay
  (toast, chip) flips frame classification each time it appears, and the implicit mask can flick a
  physical panel region 2D/3D for a 2-second toast; window-space overlays are stamped into the atlas
  and get silhouette-clipped in transparent mode. A zones frame makes overlay presence and canvas
  authority orthogonal — Local2D composites post-weave. Apps consuming `displayxr-common` get this
  via `dxr::FullWindowZone` (`zone_default.h`, ≥ v2.4.0): `FullWindowZoneInit` once, then
  `FullWindowZoneLocateChain` / `FullWindowZoneSubmitChain`; both return NULL on unsupported
  sessions (headless), degrading to plain frames with no branching. Known trade: zones frames
  forfeit zero-copy (only ever bites full-screen 2D on Windows Leia). **Existing `cube_handle_*`
  test apps stay on the legacy path deliberately** — it can never be deleted (third-party apps),
  so it keeps regression coverage. Ref: `displayxr-common#23`.

- **INV-5.10 — Declare the areas that are really 3D; never decide for the lens.** Submit the true 3D
  zones and 2D areas of each window and stop there. Don't read `hardwareZoneGridWidth/Height`, a panel
  model or a vendor name to decide whether to declare a zone, enlarge it or drop it, and don't turn the
  whole panel 2D or 3D because one of your windows changed. The display processor alone decides what the
  hardware does, so the same app works unchanged on a panel that switches locally. The capability fields
  are for diagnostics. Ref: ADR-027 Decision 6, amendment of 2026-12-29.

- **INV-5.9 — VK apps MUST use `XR_KHR_vulkan_enable2`.** Two runtime features hang off who
  creates the `VkDevice`, and both are lost under enable1:
  - **Weave-rate decoupling (#868) is enable2-only, full stop.** The repaint needs a `VkQueue`
    the runtime owns exclusively, which it obtains by requesting one extra graphics-family
    queue **at device creation** (`xrCreateVulkanDeviceKHR`). An enable1 app creates its own
    device, no runtime queue can exist, and the repaint silently stays off — the app weaves at
    its render rate no matter how far that falls below panel rate. The runtime logs a one-shot
    `#886:` WARN at session create naming this.
  - **Late-weave pacing** (default-on) vsync-locks the weave by waiting on the previous present
    hitting glass via `vkWaitForPresentKHR` — measured 95.8 → 16.6 ms of weave→scanout eye
    staleness. Under enable1 this survives only if the app enables
    `VK_KHR_present_id`/`present_wait` itself.
  The features must be enabled by whoever creates the `VkDevice`:
  - **enable2 (preferred)**: the app calls `xrCreateVulkanInstanceKHR` /
    `xrGetVulkanGraphicsDevice2KHR` / `xrCreateVulkanDeviceKHR` and the **runtime** enables the
    features (and appends its extensions) automatically — zero app-side feature code, and less
    boilerplate than enable1. Note the v2 proc names throughout: the v1 names
    (`xrGetVulkanGraphicsRequirementsKHR` etc.) are not dispatchable under enable2-only.
    Reference: `cube_handle_vk_win/xr_session.cpp`.
  - **enable1 (legacy)**: the app queries `VkPhysicalDevicePresentIdFeaturesKHR` +
    `PresentWaitFeaturesKHR` via `vkGetPhysicalDeviceFeatures2` and, when supported, chains them
    into `VkDeviceCreateInfo` and appends both extension names.
  Without either, the runtime silently falls back to stock pacing (no error — just ~6 refreshes of
  extra weave latency). Lint: WARN when a `vkCreateDevice` call is present with no
  `PresentWaitFeatures` token anywhere in the app (enable2 apps have no `vkCreateDevice` call, so
  they pass by construction).

  **Nothing errors under enable1 — that is the trap.** Both losses are silent degradations
  (staler eyes, weave locked to render rate), not failures, which is exactly why enable1 keeps
  looking acceptable until a heavy scene meets a fast panel. A display processor that ignores
  the timing inputs renders exactly as before, and a driver that does not expose the extensions
  is simply not asked for them — so enable2 costs nothing where it cannot help. The plug-in side
  of that contract:
  [`xrt_plugin_iface.md` § Frame-timing inputs are an offer](../reference/xrt_plugin_iface.md).

---

## 6. Kooima projection

- **INV-6.1 — With `XR_DXR_display_info` enabled and no rig chained, `xrLocateViews` is RAW mode
  and YOU own the camera.** It returns eye positions (meters) **relative to the display plane**,
  identity orientation, advisory FOV (pass LOCAL). The runtime applies no convergence/comfort
  ([depth-and-convergence.md](depth-and-convergence.md) says what to aim for); you
  build your own asymmetric off-axis frustum. The plane itself is
  `XrViewDisplayRawDXR::displayPlanePose`, reported in the locate space: compose it in when you draw
  something you located in that space through a RAW view (`cube_handle_d3d11_win` rebases its
  grip / joint markers this way). RAW `XrView.pose` needs a session that binds its own window (or a
  bridge relay); a hosted session without a window binding gets render-ready poses and reads the
  tracked eyes from `XrViewDisplayRawDXR` on `XrViewState::next` instead (ADR-024 Amendment 1,
  item 3). Ref: `XR_DXR_display_info.md:976-989`.

- **INV-6.2 — Without the extension (legacy/RENDER_READY), the runtime returns converged poses +
  FOV; you still build the matrix from `XrFovf`** (the runtime never returns a matrix).

- **INV-6.3 — Use window-relative (canvas-relative) Kooima, not full-panel.** Feeding full
  `displaySizeMeters` + display-center eyes into Kooima for a windowed app gives wrong
  perspective/aspect. Convert: `pxSize = displaySizeMeters / swapchainPixels`, screen =
  `windowPixels × pxSize`, shift eyes to window center (flip Y: screen Y-down → eye Y-up). Ref:
  `main.cpp:443-474`; math `docs/architecture/kooima-projection.md:148-176`; helper
  `display3d_compute_projection()` in `xr_session_common.cpp:113-138`.

- **INV-6.4 — Matrices are column-major (GL/VK/Metal); DirectX callers transpose.** Ref:
  `ColumnMajorToXMMatrix` `xr_session_common.h:223`; `kooima-projection.md:360-363`.

- **INV-6.5 — One camera per view per frame, whatever the layer type.** The compositor projects a
  quad / cylinder / equirect / cube layer through the SAME `{pose, fov}` `xrLocateViews` returned
  for that view as it uses for your projection layer: both layer poses are resolved into one
  head-relative space, and the projection layer is blitted with an identity MVP, so the view tile
  IS that frustum. Practically — a quad you place at a world pose registers with projection content
  at the same pose, and you must NOT pre-compensate for some other overlay camera. On a quad-only
  frame (no projection layer to borrow the camera from) the runtime synthesises the same camera
  from the tracked eye and your canvas size. Ref: #1580;
  `src/xrt/compositor/util/comp_layer_view_camera.h`.

---

## 7. Frame capture — `XR_DXR_atlas_capture` (`xrCaptureAtlasDXR`)

> This replaced the old per-API app-side readback (`CaptureAtlasRegion{D3D11,D3D12,GL,VK,Metal}`),
> deleted in the #396 W6 refactor. **Do not reintroduce app-side staging-texture readback.**

- **INV-7.1 — Capture is runtime-owned and fire-and-forget.** Call `xrCaptureAtlasDXR` from your
  render loop on a user trigger; it *latches* the request and the readback runs at your next
  `xrEndFrame`. `XR_SUCCESS` means "accepted," not "file on disk yet." It must be non-blocking
  (in-process it shares the compositor thread).
  ```c
  XrResult xrCaptureAtlasDXR(XrSession, const XrAtlasCaptureInfoDXR*, XrAtlasCaptureResultDXR* /*may be NULL*/);
  ```
  Header `src/external/openxr_includes/openxr/XR_DXR_atlas_capture.h`; impl
  `src/xrt/state_trackers/oxr/oxr_capture.c`; design `docs/adr/ADR-023-unified-atlas-capture.md`.

- **INV-7.2 — `pathPrefix` is an in-struct char[256] with NO extension.** The runtime appends
  `_atlas.png`. Pass a path prefix only.
  ```c
  XrAtlasCaptureInfoDXR info = {XR_TYPE_ATLAS_CAPTURE_INFO_DXR};
  info.stage = XR_ATLAS_CAPTURE_STAGE_PROJECTION_ONLY_DXR;   // app content, no chrome
  strncpy_s(info.pathPrefix, prefix.c_str(), _TRUNCATE);     // no ".png"
  xr.pfnCaptureAtlasEXT(xr.session, &info, nullptr);
  ```
  Stages: `PROJECTION_ONLY_EXT` (0) = your tile content only (what test apps use);
  `POST_COMPOSE_EXT` (1) = full composed frame incl. HUD/quad/cursor/chrome.

- **INV-7.3 — Guard mono layouts.** Skip capture when `tileColumns <= 1 && tileRows <= 1`.
  Ref: helper `test_apps/common/atlas_capture.cpp:168-197`; Windows call site
  `cube_handle_d3d11_win/main.cpp:772-776`; macOS inline `cube_handle_vk_macos/main.mm:3161-3187`.

- **INV-7.4 — In-process vs IPC routing is automatic, but stage support differs over IPC.**
  In-process → runtime reads its own atlas. Over IPC/service: `PROJECTION_ONLY` works for a
  single client; `POST_COMPOSE` requires workspace (shell) mode and otherwise returns
  `XR_ERROR_FEATURE_UNSUPPORTED`. The optional result's `tileColumns/Rows` and `eyeLeftM/RightM`
  are zero on the in-process path. Ref: `oxr_capture.c:179-187,140-148`.

- **INV-7.5 (rendering, not capture) — Upload a full mip chain + trilinear sampler on every
  backend.** "Mip parity" in W6 means your texture must look identical across GL/Metal/VK/D3D so
  captures are comparable. GL `glGenerateMipmap`; Metal `generateMipmapsForTexture`; VK
  `vkCmdBlitImage` chain; D3D equivalents. (The compositor's own staging texture is single-level
  — it captures whatever you rendered.)

---

## 8. App folder layout — what to include

A DisplayXR app is a normal OpenXR client app + distribution machinery. Canonical layout
(union of in-tree test app and shipping demo):

```
my_app/
├── CMakeLists.txt          # find OpenXR loader, link common, embed manifest, copy loader DLL + assets + sidecar
├── main.cpp / main.mm      # window + render loop + input + HUD glue (write fresh)
├── xr_session.{cpp,h}      # instance/session creation, graphics binding + window-binding ext (write fresh)
│                           #   #define XR_USE_GRAPHICS_API_* and XR_USE_PLATFORM_* BEFORE including openxr.h
├── <renderer>.{cpp,h}      # per-API renderer (D3D11 apps reuse common/d3d11_renderer)
├── resource.rc             # Windows VERSIONINFO (Windows only)
├── *.manifest              # Win32 app manifest: PerMonitorV2 DPI, supportedOS, asInvoker (Windows only)
├── displayxr/              # shell sidecar bundle (see §9) — copied next to exe by displayxr_install_manifest()
│   ├── <exe_basename>.displayxr.json
│   ├── icon.png            # 512×512 (2D tile)
│   └── icon_sbs.png        # 1024×512 (3D tile)
└── assets/ textures/       # bundled content
```

Shipping demos add, on top of that: vendored `openxr_includes/openxr/`, a synced copy of
`common/`, an `installer/` (NSIS `.exe` on Windows, `.pkg` on macOS), `.github/workflows/`
(PR compile-check + tag → installer + `versions-bump` dispatch), a `README.md` with a
**runtime-compat covenant** ("Requires DisplayXR runtime vX.Y.Z or newer"), a `CLAUDE.md`
restating "couple to the runtime only via the OpenXR extension wire protocol — never include
runtime-internal source," and `scripts/dev_register.bat`.

- **INV-8.1 — Reuse `common/`, don't reinvent it.** Two libs are built from `test_apps/common/`:
  `sr_common_base` (API-agnostic: `xr_session_common`, `display3d_view`/`camera3d_view` (the only
  files that build on **both** Windows and macOS), `input_handler`, `window_manager`, `logging`,
  `atlas_capture`, `stb_*`) and `sr_common` (Windows/D3D11-only: `d3d11_renderer`, HUD). **Always**
  use `displayxr_manifest.cmake`'s `displayxr_install_manifest(target dir)`. Write fresh only:
  `main.*`, `xr_session.*`, your non-D3D11 renderer, the sidecar+icons, `resource.rc`/`.manifest`.
  macOS apps are self-contained in `main.mm` and cherry-pick a few `common/*.c/.mm` files rather
  than linking `sr_common`. `displayxr-demo-mediaplayer` is a clean from-scratch model that
  avoids `common/` entirely.

- **INV-8.2 — Ship the OpenXR loader with your app; never compile in a runtime path.** Runtime
  selection is the `XR_RUNTIME_JSON` env var (dev) or registry/ActiveRuntime (installed). Copy
  the loader next to the exe using `$<TARGET_FILE:OpenXR::openxr_loader>` (not
  `IMPORTED_LOCATION`, which Khronos CONFIG leaves NOTFOUND).

- **INV-8.3 — Extension-header include set.** Always: `openxr/openxr.h`,
  `openxr/openxr_platform.h`, `openxr/XR_DXR_display_info.h`. Platform window binding:
  `XR_DXR_win32_window_binding.h` (Win) / `XR_DXR_cocoa_window_binding.h` (mac). Optional:
  `XR_DXR_atlas_capture.h`, `XR_DXR_workspace_file_dialog.h`, `XR_DXR_spatial_workspace.h`,
  `XR_DXR_macos_gl_binding.h`. Vendor a pinned copy from `src/external/openxr_includes/` (or the
  `displayxr-extensions` repo), record the source commit, never edit in place.

- **INV-8.4 — Run wrappers set two env knobs.** `XR_RUNTIME_JSON` (which runtime DLL the loader
  loads) and, on POSIX, `XRT_PLUGIN_SEARCH_PATH` (where the runtime finds the DP plug-in; Windows
  uses the registry). Non-Vulkan Windows apps also set `VK_LOADER_LAYERS_DISABLE=*` (issue #105).
  These are generated by `scripts/build_windows.bat` / `build_macos.sh`, not hand-written.

---

## 9. Manifest & logos (workspace discovery)

Discovery is **manifest-gated**: an OpenXR exe with no sidecar never appears in any workspace
launcher. The bare runtime ignores manifests — discovery is the workspace layer.

- **INV-9.1 — Ship a `<exe_basename>.displayxr.json` (schema v1).** Full field reference:

  | Field | Type | Req | Meaning | Default |
  |---|---|---|---|---|
  | `schema_version` | int | **yes** | must be exactly `1` | — |
  | `name` | string | **yes** | tile name, 1–64 chars UTF-8 | — |
  | `type` | string | **yes** | `"3d"` (OpenXR session) or `"2d"` (legacy Win32, HWND-captured) | — |
  | `exe_path` | string | cond. | absolute exe path — **required** in registered mode, **must be absent** in sidecar mode | — |
  | `icon` | string | no | rel. path to 2D icon (PNG/JPEG), **512×512** | text tile |
  | `icon_3d` | string | no | rel. path to stereo icon, **1024×512**; **requires `icon` too** | — |
  | `icon_3d_layout` | string | no | `"sbs-lr"` / `"sbs-rl"` / `"tb"` / `"bt"` | `"sbs-lr"` |
  | `category` | string | no | `test` / `demo` / `app` / `tool` (free-form ok) | `"app"` |
  | `display_mode` | string | no | `"auto"` or forwarded to runtime | `"auto"` |
  | `description` | string | no | tooltip, ≤256 chars | `""` |

  Reserved (do NOT use for custom data): `version`, `publisher`, `homepage`, `min_runtime`,
  `required_extensions`, `screenshots`, `trailer`, `pose`, `window_size`, `args`, `working_dir`.
  Real example: `displayxr-demo-gaussiansplat/windows/displayxr/gaussian_splatting_handle_vk_win.displayxr.json`.
  Minimum valid: `{ "schema_version": 1, "name": "My App", "type": "3d" }`. Spec:
  `docs/specs/runtime/displayxr-app-manifest.md`; validator (authoritative):
  `displayxr-shell-pvt/src/shell_app_scan.c`.

- **INV-9.2 — The 512×512 is the 2D logo (`icon`); the 1024×512 is the 3D logo (`icon_3d`).**
  The 3D logo is two 512×512 eye views packed side-by-side (left eye left for `sbs-lr`) → 1024×512.
  PNG (RGBA) or JPEG. `icon_3d` **requires** `icon` to be set (used as the flat fallback). Paths
  resolve **relative to the manifest file**, never the exe/CWD. (The scanner checks the files
  exist + are readable PNG/JPEG but does **not** enforce pixel dimensions — 512×512/1024×512 are
  authoring conventions, and what every real asset uses.)

- **INV-9.3 — Author the 3D icon from the stereo camera pair.** Two viewpoints at ~0.5–1.0 m
  convergence, **parallax budget ±2% of image width**, one static snapshot, composited per
  `icon_3d_layout`. The shell currently fully renders only `sbs-lr` — author SBS-LR for now
  (`shell_launcher.cpp:133`). Embed the same source as your PE/Start-Menu icon so the taskbar
  matches the tile.

- **INV-9.4 — Sidecar vs registered placement.** *Sidecar* (dev / self-bundled): manifest +
  icons next to the `.exe`, **omit** `exe_path`. *Registered* (3rd-party install outside Program
  Files): drop into `%LOCALAPPDATA%\DisplayXR\apps\` (per-user) or `%ProgramData%\DisplayXR\apps\`
  (system, elevated), **set** `exe_path`. Don't hand-edit `registered_apps.json` (that's shell UI
  state — poses/MRU/hide — not the source of truth). How-to: `docs/getting-started/ship-a-manifest.md`.

- **INV-9.5 — Workspace-CONTROLLER registration is a different thing.** If you're building a
  *shell/controller* (drives the workspace, not just appears in it), that's registry keys under
  `HKLM\Software\DisplayXR\WorkspaceControllers\<id>` — see
  `docs/specs/runtime/workspace-controller-registration.md`. Most apps do **not** do this.

---

## 10. Being a good workspace citizen

- **INV-10.1 — Under a workspace, the controller owns the display mode.** When
  `DISPLAYXR_WORKSPACE_SESSION=1`, your `xrRequestDisplayRenderingModeDXR` calls are silently
  no-opped and `isRequestable` is false. Don't fight it; gate your mode UI (INV-2.5).

- **INV-10.2 — File picking goes through `XR_DXR_workspace_file_dialog` when available.** Call
  `xrRequestFilePickerDXR`. `XR_FILE_PICKER_FALLBACK_TIER0_DXR` → fall back to a flat OS dialog
  (the controller handles z-order). `XR_ERROR_FEATURE_UNSUPPORTED` → not under a workspace, call
  the OS dialog directly. The *app* declares nothing in its manifest for this; the controller
  advertises `SupportsFileDialog=1`. Windows-only today. Spec:
  `docs/specs/extensions/XR_DXR_workspace_file_dialog.md`.

- **INV-10.3 — Know which compositor you're talking to.** In-process (`_handle`/`_texture`/
  `_hosted`) you drive a **native per-API compositor** in your own process. Under a workspace or
  `XRT_FORCE_MODE=ipc` you drive a **client compositor → IPC → the D3D11 service multi-compositor**
  (Metal on macOS), which imports each app's shared texture and composites N apps at their window
  poses, then hands the atlas to the display processor. Every path is native to the graphics API —
  there is no cross-API intermediary. Authoritative: `docs/architecture/multi-compositor.md`; live
  code `src/xrt/compositor/d3d11_service/comp_d3d11_service.cpp` (`multi_compositor_render`).

- **INV-10.4 — Never expose desktop control through your MCP tools.** `XR_DXR_desktop_control`
  runs in your process under a grant the OS (or DisplayXR's own prompt, on Windows) gave to
  **your app**, by name. Your app's MCP tools (`XR_DXR_mcp_tools`) are served on an endpoint that
  **any local process** of the same user can call, unauthenticated. A tool whose handler lists
  windows, reads UI text, types, clicks or moves windows hands your grant to every program on the
  machine — exactly the hole ADR-056 D2 closes. MCP stays **inbound**: agents operate *your app*;
  only your app's own agent (in your process) operates the desktop. The runtime itself exposes no
  desktop-control MCP tools either. If a future case needs it, it requires per-client
  authorisation in the MCP framework first, and its own ADR (ADR-056 D4). The linter flags an
  app that uses both APIs (WARN); after checking that no tool handler reaches an
  `xr*Desktop*DXR` call, exempt it with `// dxr-lint: allow-mcp-desktop <reason>`.
  Spec: `docs/specs/extensions/XR_DXR_desktop_control.md`.

---

## 11. Android — pixel-exactness rules

Weaving is **pixel-exact**: the display processor interlaces on the assumption that the pixel it
wrote at surface coordinate `(x, y)` lands on panel pixel `(origin_x + x, origin_y + y)`. Any
scale, crop, or rotate applied *after* the app between the buffer and the panel destroys the
interlace — the image does not "look slightly soft", it loses 3D and ghosts.

Android is the one platform that can insert such a transform **invisibly to the client**:
`WindowState.mGlobalScale = mCompatScale * mOverrideScale` (size-compat scaling for
non-resizable / fixed-aspect activities, letterboxing, and `DOWNSCALED` compat overrides) is
applied server-side, and the app's `Surface` reports the pre-scale size with no callback and no
error. Desktop windowing went GA in Android 16 QPR3 **with** "compatibility treatments to scale
windows", so this is a shipping code path, not a theoretical one. Sources and the full platform
survey: [`docs/roadmap/android-concurrent-multi-app.md` §6b](../roadmap/android-concurrent-multi-app.md)
(finding **F9**: every rule here is architecture-neutral — it holds for ADR-036 Architecture A,
Architecture C, and the workspace overlay mode alike).

**Who enforces what.** For a `_handle` app the **runtime** owns the `VkSurfaceKHR`, the swapchain,
and the present — INV-11.3 and INV-11.5 are runtime invariants you inherit for free. They become
**app** rules only if your app owns the presentation itself: an `XR_DXR_weave` client
(`test_apps/weave/weave_client_vk_android`) creates its own `VkSwapchainKHR` on its own
SurfaceView and presents the woven frame, so it must satisfy them itself. Each rule below is
tagged **[app]**, **[runtime]**, or **[app if present-owner]**.

Lint an Android app dir with `python3 scripts/check_displayxr_app.py <app-dir>` — the Android
checks parse `AndroidManifest.xml` and grep Java/Kotlin/native sources; they no-op on a Windows or
macOS app (no manifest → no Android findings).

- **INV-11.1 [app] — Declare the activity resizable, with no fixed orientation and no fixed aspect
  ratio.** A non-resizable, fixed-orientation, or fixed-aspect activity is exactly what makes the
  window manager reach for size-compat / letterbox scaling (`mCompatScale`), and the scaling is
  invisible on the client side. Also keep `targetSdkVersion` current — old target SDKs opt an app
  into legacy compat treatments by default.

  ```xml
  <activity android:name=".MainActivity"
            android:resizeableActivity="true"
            ...>   <!-- and NO android:screenOrientation, NO android:maxAspectRatio/minAspectRatio -->
  ```

  Programmatic locking counts too: `requestedOrientation = SCREEN_ORIENTATION_PORTRAIT` is the same
  mistake in Kotlin. `SCREEN_ORIENTATION_FULL_SENSOR` / `UNSPECIFIED` / `USER` are fine — they don't
  fix an orientation. Ref: `test_apps/handle/cube_handle_vk_android/src/main/AndroidManifest.xml`,
  `.../MainActivity.kt` (`SCREEN_ORIENTATION_FULL_SENSOR`, with the "do NOT lock orientation"
  comment). **Error** in the linter.

- **INV-11.2 [app] — Never call `SurfaceHolder.setFixedSize()`, and never rely on
  `setSizeFromLayout()` to mean "native resolution".** `setFixedSize(w, h)` decouples
  `SurfaceView.mSurfaceWidth/mSurfaceHeight` from `mScreenRect`; SurfaceFlinger then **scales** the
  buffer onto the view rect. A weave produced at the fixed size is resampled onto the panel and the
  interlace is gone. Let the surface be whatever size the layout gives it and render at exactly
  that size. **Error** in the linter.

- **INV-11.3 [runtime; app if present-owner] — Recreate the swapchain with
  `imageExtent == surfaceCapabilities.currentExtent`, every time.** Vulkan will happily create a
  swapchain whose `imageExtent` differs from `currentExtent` — presentation then scales. The
  runtime does this for you: `select_extent()` returns `caps.currentExtent` verbatim
  (`src/xrt/compositor/main/comp_target_swapchain.c:215-241`) and the target re-queries live and
  rebuilds when the surface extent moves (`:1251-1300`). A weave client that owns its own
  swapchain must do the same — re-query `vkGetPhysicalDeviceSurfaceCapabilitiesKHR` on every
  `OUT_OF_DATE`/`SUBOPTIMAL` and on every configuration change, and never cache a "designed"
  resolution.

- **INV-11.4 [app] — SurfaceView only, never TextureView; and never `lockCanvas()` on your own
  SurfaceView.** A `TextureView` is composited through the view hierarchy as a GL texture (it is
  not a SurfaceFlinger layer), so it is transformable, filterable, and a frame behind — all three
  are fatal to a weave. Worse, a single `SurfaceHolder.lockCanvas()` connects the CPU producer to
  the BufferQueue (`BufferQueueProducer::connect`) and **permanently poisons it for GL/Vulkan**
  (every later GL/VK connect returns `BAD_VALUE "already connected"`) — the app must never draw on
  its own SurfaceView. AOSP: `source.android.com/docs/core/graphics/arch-tv` and `.../arch-sh`.
  **Error** in the linter.

- **INV-11.5 [runtime; app if present-owner] — Honour the buffer transform hint, or the composer
  rotates the buffer under you.** `AttachedSurfaceControl.getBufferTransformHint()` (API 31+) —
  and its Vulkan equivalent `VkSurfaceCapabilitiesKHR::currentTransform` — tell you the transform
  the composer will otherwise apply. Ignore it and you pay a rotate + resample, which is a weave
  killer, plus a latency spike. The runtime pins `preTransform` on Android to
  `VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR` so the buffer scans out 1:1 and handles orientation
  upstream in the Kooima aspect + the DP weave (`comp_target_swapchain.c:860-880`, LOXR-730/733).
  Present-owners: do the same — pin IDENTITY (or apply the hint yourself into your own render
  transform), never leave `currentTransform` to be applied by the composer.

- **INV-11.6 [app] — Opaque, sRGB, non-HDR buffers.** Ask for a plain 8-bit sRGB surface and leave
  the dataspace alone. A wide-gamut or HDR dataspace (`setBuffersDataSpace`,
  `DATASPACE_BT2020_*`/`SCRGB`/`DISPLAY_P3`, `Window.setColorMode(COLOR_MODE_HDR)`,
  `isWideColorGamut`) puts a **colour-management pass** between your buffer and the panel; the
  per-subpixel values the interlace depends on are then remapped, and on some devices the whole
  layer takes a GPU composition detour. This is the Android statement of the same rule as INV-4.6.
  **Warning** in the linter.

- **INV-11.7 [app] — Don't float translucent app UI over the SurfaceView region.** A SurfaceView is
  a separate SurfaceFlinger layer punched through the view hierarchy; by default it sits **below**
  the window (Z-order "media"), and any semi-transparent view drawn over the hole is alpha-blended
  onto the *woven* pixels, which are per-subpixel interlaced — the blend smears neighbouring views
  into each other. Keep app chrome outside the weave rect. If you genuinely need UI on top,
  `setZOrderOnTop(true)` puts the surface above the window instead (an opaque overlay on top of a
  weave is fine; a translucent one over it is not) — a deliberate choice you should comment.
  **Warning** in the linter (translucent theme detected / `setZOrderOnTop` flagged as INFO to be
  confirmed).

- **INV-1.4 (recap) [app] — Opt out of view-bounds sandboxing.** The interlace phase is anchored to
  the window's on-screen origin, sampled from `View.getLocationOnScreen()`; the
  `OVERRIDE_SANDBOX_VIEW_BOUNDS_APIS` compat change silently makes that window-relative, so every
  window reports `(0, 0)` and side-by-side windows weave at the same wrong phase. The opt-out is
  per-app, so it must be in *your* `<application>` block — see
  [INV-1.4](#1-window-binding--app-class) for the property snippet (ADR-036 D6, #1033).

- **INV-11.8 [app] — Declare a full `configChanges` set so relayout doesn't recreate the activity
  mid-session.** Every default-handled configuration change tears the Activity (and its
  `NativeActivity` native thread, and therefore the OpenXR session and the vendor display
  processor) down and builds it back up. On a 3D panel that is a visible mode reset and a
  tracking/backlight re-acquisition; in a multi-window/desktop-windowing session, where relayouts
  are frequent, it is a session churn loop. Declare at least:

  ```xml
  android:configChanges="orientation|keyboardHidden|screenSize|screenLayout|smallestScreenSize|density|uiMode|navigation|keyboard|layoutDirection"
  ```

  and handle `onConfigurationChanged` instead (the surface resizes; the session survives). This is
  what the PoC-0 side-by-side runs needed (#1032/#1053). Ref:
  `test_apps/handle/cube_handle_vk_android/src/main/AndroidManifest.xml`. **Warning** in the linter.

- **INV-11.9 [app] — Declare a `<queries>` block so the vendor display services are visible to
  YOUR uid.** Android 11+ enforces package visibility **per calling uid**, and when the runtime
  runs in-process the vendor display-processor plug-in calls
  `PackageManager.getPackageInfo()` on the vendor services from *your* process. The runtime APK
  declaring them does not help — visibility does not inherit. Declare either the neutral action
  (preferred; needs no vendor package names) or, on a platform that hasn't adopted it, the two
  literal packages the vendor documents:

  ```xml
  <queries>
    <intent><action android:name="org.displayxr.action.VENDOR_DISPLAY_SERVICE"/></intent>
    <!-- fallback while the platform lacks the neutral action: -->
    <package android:name="<vendor display-configuration service package>"/>
    <package android:name="<vendor head-tracking service package>"/>
  </queries>
  ```

  Miss it and the process **aborts ~150 ms after the plug-in loads**, inside closed vendor code,
  with a CheckJNI `java_object == null` in `GetObjectClass` and no package or manifest named
  anywhere in the stack. Out-of-process (satellite) apps are unaffected. Three demos shipped this
  bug (modelviewer#97, mediaplayer#49, earthview#42). Platform-side requirement + acceptance test:
  [`docs/specs/vendor/oem-android-platform-requirements.md` §R1](../specs/vendor/oem-android-platform-requirements.md#r1--vendor-display-services-must-be-discoverable-by-a-neutral-intent-action)
  (L7 / ADR-036 D5). Ref:
  `test_apps/handle/cube_handle_vk_android/src/main/AndroidManifest.xml` (declares both vendor
  packages today, alongside the Khronos-loader entries). **Info** in the linter.

---

## 12. Quick checklist (paste into a PR description)

- [ ] Window passed for handle/texture, NULL for hosted (INV-1.1); HWND kept even in texture mode (INV-1.2)
- [ ] Display info queried once via `XrSystemProperties`, treated as static (INV-2.1)
- [ ] Modes enumerated; active mode tracked via the *event*, not set locally (INV-2.4); per-mode state re-derived each frame (INV-2.6)
- [ ] Table re-read on `XrEventDataRenderingModeTableChangedDXR` (and on the mode-changed event), adopting its `activeModeIndex` — or events drained through displayxr-common >= v2.37.0 `PollEvents()` (INV-2.10)
- [ ] (MANUAL eye tracking) `XrEventDataEyeTrackingStateChangedDXR` handled — own transition + 2D mode request on loss (INV-2.8)
- [ ] View configuration chosen at startup: N-view app begins `PRIMARY_MULTIVIEW_DXR` (when enumerated), stereo-fixed app stays on `PRIMARY_STEREO`; `xrLocateViews` into an 8-wide buffer; **render** `eyeCount` from the active mode, not 2 (INV-3.1)
- [ ] Projection layer **submits the LOCATED count**, with the inactive tail aliased via `DxrAliasInactiveViews()` — including every 3D zone layer (INV-3.4)
- [ ] App swapchain sized once at the worst case the runtime states (`XrDisplayRenderingWorstCaseDXR`, mode loop as the fallback), never recreated (INV-4.2); per-tile = window/canvas × scaleXY, never display (INV-4.3)
- [ ] Color space: request an **sRGB swapchain** and write a correctly-encoded image (linear render + GPU sRGB-write, or display-referred bytes — not both); a linear/UNORM swapchain is read as LINEAR and encoded by the runtime (display-referred bytes in it wash out); same `_SRGB`-first choice on every leg; data textures always linear (INV-4.6)
- [ ] Whole declared `imageRect` is written — partial-tile renders clear the full tile to `(0,0,0,0)` first (or shrink the rect); no undefined pixels reach the atlas, esp. transparent-bg (INV-4.7)
- [ ] No `xrCreateSwapchain` from any event handler: the rendering-mode / mode-table events re-read and retile; (if `XR_EXT_view_configuration_views_change` is enabled) its handler re-enumerates and **moves `subImage.imageRect`**, filtering on `systemId` **and** `viewConfigurationType` (INV-4.9)
- [ ] (Vulkan) ≥2 frames in flight, ONE `vkQueueSubmit` per frame, no wait on the frame just submitted, no `vkQueueWaitIdle`/`vkDeviceWaitIdle` on the frame path, command buffers allocated once — `dxr::VkFrameRing` (INV-4.10)
- [ ] (texture) regions declared via display-zones — 3D zones + Local2D zones, not output-rect/surround (INV-5.1/5.3)
- [ ] (texture) shared surface sized once to worst-case; full composite presented (INV-5.2)
- [ ] (video / stereo-photo / flat content) `XrViewLocateFixedViewerDXR` chained on the locate while it is on screen, so no viewer tracker starts for it (INV-3.5)
- [ ] Window-relative Kooima; matrices transposed for DirectX (INV-6.3/6.4)
- [ ] (agent apps) no MCP tool handler reaches an `xr*Desktop*DXR` call — desktop control is never re-exported (INV-10.4)
- [ ] Capture via `xrCaptureAtlasDXR`, prefix without extension, mono-guarded; no app-side readback (INV-7.1/7.2/7.3)
- [ ] Full mip chain + trilinear on every backend (INV-7.5)
- [ ] Loader DLL shipped next to exe; no compiled-in runtime path (INV-8.2)
- [ ] `.displayxr.json` (schema 1) + `icon.png` (512×512) + `icon_sbs.png` (1024×512, sbs-lr) shipped (INV-9.1/9.2)
- [ ] (Android) activity `resizeableActivity="true"`, no `screenOrientation`, no min/maxAspectRatio, current targetSdk (INV-11.1)
- [ ] (Android) no `SurfaceHolder.setFixedSize()`; SurfaceView only, never TextureView; no `lockCanvas()` on it (INV-11.2/11.4)
- [ ] (Android, present-owner) swapchain `imageExtent == currentExtent` on every recreate; buffer transform hint honoured / preTransform pinned IDENTITY (INV-11.3/11.5)
- [ ] (Android) plain sRGB non-HDR surface — no wide-gamut dataspace / `setBuffersDataSpace` (INV-11.6); no translucent UI over the SurfaceView (INV-11.7)
- [ ] (Android) `PROPERTY_COMPAT_ALLOW_SANDBOXING_VIEW_BOUNDS_APIS=false` (INV-1.4) + full `configChanges` (INV-11.8)
- [ ] (Android) `<queries>` declares the vendor display services — neutral action, or the documented package names (INV-11.9)

---

## 13. Discrepancy resolutions (history)

The spec-vs-code discrepancies found during research have been resolved (or made moot by the
surround→display-zones removal):

1. **Output-rect + 2D-surround mechanism — REMOVED (ADR-031), supersedes the old surround
   discrepancies.** Earlier research had surfaced two surround-specific discrepancies (Windows
   surround-texture sizing vs. the spec, and the macOS `cube_texture_metal_macos` window-clamped
   fill divergence under [#464](https://github.com/DisplayXR/displayxr-runtime/issues/464)). Both
   are moot: the entire output-rect/surround API (`xrSetSharedTextureOutputRectDXR`,
   `xrSetSharedTextureSurround2DEXT`, `xrSetSharedTextureSurround2DFenceEXT`) was **removed** in
   favour of [`XR_DXR_display_zones`](../specs/extensions/XR_DXR_display_zones.md) — see §5,
   ADR-031, and [`docs/roadmap/surround-zones-deprecation.md`](../roadmap/surround-zones-deprecation.md).
   The canonical texture-class parity apps are now `cube_zones_texture_{d3d11_win,d3d12_win,metal_macos}`.

2. **Stale `XR_DXR_display_info.md` examples — RESOLVED, plus a full v13 spec refresh.** The
   view-count hardcoding (`XrView views[2]` / `for (eye<2)`) was fixed to the `XRT_MAX_VIEWS`(8)-wide
   / active-mode-count pattern across all example blocks, with banners pointing here + to the test
   apps as authoritative. Beyond the examples, the spec was brought up to the v13 header: bumped
   "Spec version: 6" → 13; **formally documented the previously-undocumented v8 enumeration API**
   (`XrDisplayRenderingModeInfoDXR` + `xrEnumerateDisplayRenderingModesDXR`, incl. the v13 `isActive`
   / `isRequestable` fields); corrected every `hardwareDisplay3D`-on-`XrDisplayInfoDXR` reference
   (it's per-mode + event now); fixed the version history (corrected the misleading v12 "event-only"
   entry, removed the wrong "header frozen at v12" claim, added the v13 row dated from #234). The
   eye-tracking (v6) section already matched the header.
