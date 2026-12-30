# `xrt_plugin_iface` Reference

Per-method reference for the vendor plug-in vtable returned from `xrtPluginNegotiate`. For the higher-level onboarding flow (how to package, install, register), see [`vendor-plugin-onboarding.md`](../guides/vendor-plugin-onboarding.md). The C ABI is declared in [`src/xrt/include/xrt/xrt_plugin.h`](../../src/xrt/include/xrt/xrt_plugin.h).

## Lifecycle

```
runtime startup
  └── walks HKLM\Software\DisplayXR\DisplayProcessors\*
       (Windows; POSIX uses JSON manifests — see plugin-discovery.md)
       sorted by ProbeOrder, ascending
       │
       └── for each registered plug-in:
            LoadLibraryExW(plugin.dll)
            GetProcAddress("xrtPluginNegotiate")
            ├── xrtPluginNegotiate(rt_ver, host, &iface, &plugin_ver)
            │     returns XRT_SUCCESS + iface
            │     OR XRT_ERROR_PROBER_NOT_SUPPORTED + skip
            │
            ├── iface->probe(&instance)
            │     returns XRT_SUCCESS + instance handle → claim the system
            │     OR XRT_ERROR_PROBER_NOT_SUPPORTED + skip (try next plug-in)
            │
            ├── iface->create_device(instance, &xdev)
            │
            ├── iface->get_display_info(instance, xdev, &info)
            │
            ├── iface->set_pose_source(instance, xdev, qwerty_xdev)
            │     [optional binding for WASD/mouse pose source]
            │
            ├── iface->create_dp_<api>(...)   per app session, per graphics API
            │
            └── iface->destroy(instance)       runtime shutdown
```

Once a plug-in's `probe()` succeeds, the runtime stops scanning — subsequent plug-ins are not loaded. The first plug-in to claim the system wins.

## Entry point

### `xrtPluginNegotiate`

```c
XRT_PLUGIN_EXPORT xrt_result_t
xrtPluginNegotiate(uint32_t runtime_api_version,
                   const struct xrt_plugin_host_iface *host,
                   struct xrt_plugin_iface **out_iface,
                   uint32_t *out_plugin_api_version);
```

The single C-ABI symbol your plug-in DLL must export. Called once per process at first `xrCreateInstance`.

| Param | Contract |
|---|---|
| `runtime_api_version` | The `XRT_PLUGIN_API_VERSION_*` the runtime speaks. Compare against `XRT_PLUGIN_API_VERSION_CURRENT` from your headers; return `XRT_ERROR_PROBER_NOT_SUPPORTED` if you can't handle the runtime's version. |
| `host` | Read-only callback table from the runtime — struct-size header, then host-supplied callbacks carved out of the reserved space (see [The host iface](#the-host-iface) below). Lifetime: valid for the duration of this call AND for the plug-in's lifetime. **Don't dereference past `host->struct_size`,** and NULL-check every callback. |
| `out_iface` | You return your vtable here. Storage is plug-in-owned; the runtime treats it as a read-only borrow until `destroy()`. Must remain valid until `destroy()` returns. Set `(*out_iface)->struct_size = sizeof(struct xrt_plugin_iface)` at YOUR compile time so the runtime can forward-version-detect. |
| `out_plugin_api_version` | The `XRT_PLUGIN_API_VERSION_*` you implement. Runtime compares; mismatch → plug-in skipped with a logged warning. |

**Returns:**
- `XRT_SUCCESS` → runtime proceeds to call `(*out_iface)->probe()`
- `XRT_ERROR_PROBER_NOT_SUPPORTED` → clean decline (e.g. version mismatch), runtime logs an info line and skips
- Other `XRT_ERROR_*` → hard failure, runtime logs a warning and skips

## The host iface

`struct xrt_plugin_host_iface` is the runtime→plug-in direction: things only
the host can supply. Every slot after the header was **carved out of the
original `reserved[]` block**, so `struct_size` never grew and no
`XRT_PLUGIN_API_VERSION_CURRENT` bump was needed — which is exactly why
**every callback must be NULL-checked** before use. A plug-in loaded by an
older runtime sees a zeroed slot.

| Slot | Platform | What it is |
|---|---|---|
| `struct_size`, `host_api_version` | all | Header. Read-clamp + a structural cross-check of the `runtime_api_version` argument. |
| `get_android_vm` | Android | The host's `JavaVM *`. A plug-in that statically links `aux_android` gets its own private, never-populated copy of the VM globals, so it MUST come through here rather than calling `android_globals_get_vm()`. |
| `get_android_activity` | Android | The host's Activity `jobject` when there is one, else the Service `Context` (the out-of-process runtime service has no Activity). Use for anything Activity-typed — orientation limiting, permission dialogs — and as the generic `android.content.Context` for `bindService`. |
| `get_android_class_host_context` | Android | A `Context` whose `getClassLoader()` can resolve classes shipped in the **runtime's** APK. **Class loading only.** See below. |

### `get_android_class_host_context` (ADR-036 D2, #1037)
| `request_display_rescan` | all | "My displays may have changed": the runtime re-runs the per-monitor claim sweep (ADR-047 Amendment 8) — re-enumerates the monitors, probes every plug-in that is not a claim source yet (so one whose `probe()` declined is asked again), calls `probe_displays` on every source and publishes the new screen table to live sessions. Debounced, served on a runtime thread, returns at once; callable from any thread (a vendor SDK's event thread, under the plug-in's own locks) and after `probe()` declined — copy the pointer at negotiate time. Call it when the vendor backend recognises or loses a panel (Leia SR: `SR_EVENT_TYPE_DISPLAY_TOPOLOGY_CHANGED`). `XRT_PLUGIN_HOST_HAS_DISPLAY_RESCAN`. |
| `get_setting` | all | The one options contract (ADR-054 decision 7, N3c): `get_setting(iface->id, "KEY", buf, cap)` resolves the plug-in's own setting through the runtime's chain — `DXR_DP_<ID>_<KEY>` in the hosting process's environment (always wins) → the per-user store (HKCU `…\DisplayProcessors\<id>\Settings\<KEY>` / POSIX `<id>.settings.json`) → the row's HKLM `Settings\<KEY>` / manifest `settings` → false (keep your compiled default). Strings; you parse. The ONLY way a plug-in reads a knob — never `getenv`. Process-lifetime pointer (copy it at negotiate); read at init and cache. `xrt/xrt_component_settings.h`; `XRT_PLUGIN_HOST_HAS_GET_SETTING`. Pair it with the optional `describe_settings` vtable slot below so `displayxr-cli dp options <id>` can list the keys. |
| `android_camera_access` | Android | "May THIS process open a camera now?" for a plug-in that opens a camera inside the runtime's service process (ADR-043): the camera app-op of the runtime's uid, evaluated for the uid state the platform has COMMITTED, as `XRT_PLUGIN_ANDROID_CAMERA_ACCESS_{UNKNOWN,ALLOWED,WAITING,DENIED}`. `WAITING` = "only while in use" and not allowed yet: up to Android 13 the app-op service applies the state a binding top app gives the runtime only after a settle time (5 s by default) when the uid was a foreground service, and every `openCamera` in that window is refused with `CAMERA_DISABLED`. `wait_ms` > 0 blocks while `WAITING` and returns as soon as the answer changes (the host watches the app-op); keep it short and call again. No side effect on the camera service. `UNKNOWN` (in-process, older OS, JNI trouble) = behave as without the slot. Bound any wait by your own retry budget and open anyway at its end. `XRT_PLUGIN_HOST_HAS_ANDROID_CAMERA_ACCESS`. |

```c
void *(*get_android_class_host_context)(void);   /* jobject, or NULL */
```

Under [ADR-036 D2](../adr/ADR-036-android-per-window-compositor-instances.md)
the compositor and the vendor plug-in run **in the app's own process**, and
[ADR-025](../adr/ADR-025-android-vendor-dp-out-of-process.md)'s requirement still
stands: the app carries no vendor `.so`, no vendor `<queries>` and **no vendor
Java glue**. So the glue ships in the runtime APK, and a vendor SDK that builds
its own `DexClassLoader` has to be pointed at the runtime's classloader —
which it takes from the `Context` it is handed.

The runtime therefore returns a Context created with

```java
context.createPackageContext(<runtime pkg>, CONTEXT_INCLUDE_CODE | CONTEXT_IGNORE_SECURITY)
```

the same mechanism the runtime already uses to host
`org.freedesktop.monado.ipc.Client` (`loadClassFromRuntimeApk`,
`src/xrt/ipc/android/ipc_client_android.cpp`). The runtime package is derived
from the directory the runtime `.so` was loaded from — no runtime Java class is
involved, which matters because in-process there is no runtime Java at all,
only the `dlopen`'d `.so`.

**Contract:**

- **Use it ONLY for class loading.** It is a class-*hosting* Context: it still
  runs under the app's uid, so `getPackageManager()` visibility and
  `bindService()` identity remain the app's. It is not an Activity.
- **Activity-typed calls keep using `get_android_activity`.** Orientation
  limiting, permission dialogs and anything else needing a real Activity must
  not be routed here.
- **Out-of-process** (the runtime service) the runtime package *is* the calling
  process, so the host returns its own Context — the slot costs the plug-in
  nothing and needs no special-casing on the plug-in side.
- **NULL is normal** and means "older runtime, or the host could not make one".
  Fall back to `get_android_activity` (today's behaviour) rather than failing.
- The returned reference is a **host-owned JNI global ref**, cached for the
  process lifetime. Don't delete it.

Plug-ins that must also compile against an older runtime header can guard on
the feature macro, the same coupled-ABI-addition pattern the DP slots use:

```c
#ifdef XRT_PLUGIN_HOST_HAS_CLASS_HOST_CONTEXT
	vendor_set_class_context_accessor(host->get_android_class_host_context);
#endif
```

## Required vtable methods

### `probe`

```c
xrt_result_t (*probe)(struct xrt_plugin_instance **out_inst);
```

"Do you want to claim the current system?"

Called on the `xrCreateInstance` hot path for every registered plug-in until one succeeds — **sub-millisecond budget**. May consult the vendor SDK to check for connected hardware (e.g. EDID lookup, device enumeration), but if your check is expensive, cache the result statically on first call.

**Returns:**
- `XRT_SUCCESS` + populate `*out_inst` → you claim the system. The runtime owns the lifetime of the returned handle and frees it via `destroy()`.
- `XRT_ERROR_PROBER_NOT_SUPPORTED` → clean decline ("no device of this type on this system"). Runtime logs an info line and tries the next plug-in.
- Other `XRT_ERROR_*` → hard probe failure. Logged at warning level. Runtime skips this plug-in.

The plug-in defines the concrete layout of `xrt_plugin_instance`; the runtime treats it as an opaque `void *` keyed off this call's out-param and passes it back to every subsequent vtable call.

### `create_device`

```c
xrt_result_t (*create_device)(struct xrt_plugin_instance *inst,
                              struct xrt_device **out_dev);
```

Construct the plug-in's `xrt_device` — the head / HMD-equivalent device for the runtime's prober + system-builder. Called only after a successful `probe()`.

Ownership of `*out_dev` is transferred to the runtime, which destroys the device via the usual `xrt_device::destroy` vtable method (not through this iface's `destroy`).

**The device's rendering-mode table: two slots at run time
([ADR-065](../adr/ADR-065-two-runtime-rendering-modes.md),
[ADR-066](../adr/ADR-066-live-display-driver-settings-envelope-sizing.md) C1).** Declare
`rendering_modes[0]` = the flat 2D mode (1 view, `hardware_display_3d = false`) and
`rendering_modes[1]` = your 3D mode, `mode_index` = the array position. If your display
supports several 3D *kinds* (layouts, weaver variants the user picks between), declare each as
a further 3D entry: the full list is the sizing envelope, apps still see two slots, and slot 1
is the entry the screen's 3D mode names (a stored per-screen choice, else your
`XRT_DEVICE_PROPERTY_CONFIGURED_3D_MODE` answer), switched live. A weaver variant with no
geometry of its own qualifies (the Leia plug-in's "Multi-viewer", ADR-066 Amendment 1). You do
not choose the mode apps start in: whatever `active_rendering_mode_index` you set, the runtime
starts every app in mode 1 right after the trim and calls your `set_property(OUTPUT_MODE, 1)`
(ADR-065 Amendment 1; only a developer pin, `OUTPUT_MODE_PINNED`, keeps yours). The runtime enforces the contract
where it takes the table (right after `create_device`, again when your display info is
applied): a longer table is presented as mode 0 plus one 3D mode (the stored choice, else your
`CONFIGURED_3D_MODE`, else the one active at creation if it is 3D, else the first 3D one) with
the rest kept behind `rendering_mode_count` for sizing and live remaps, a WARN naming your
plug-in, and `hmd->view_count` taken over the declared envelope (every entry but the `START_UP_ONLY` ones). A table whose mode 0 is not the 1-view
2D mode is kept as declared, with a WARN — it does not meet the contract. When the 3D mode
kept is not your index 1, `XRT_DEVICE_PROPERTY_OUTPUT_MODE` still reaches your
`set_property` / `get_property` in your own numbering, and for the duration of that call
(under a lock the runtime owns) your device shows your own `rendering_mode_count`, so an
index check and a `rendering_modes[index]` read still work. The head screen's entry reaches
you only this way: `set_output_entry` is called on non-primary segment DPs alone (ADR-066
Amendment 1, note 1), and the first `OUTPUT_MODE` of a session, not instance creation, tells
you which entry slot 1 maps to (note 2).
`XRT_MAX_RENDERING_MODES` and the struct layout are unchanged; this is not an ABI change.

### Per-API DP factories

```c
xrt_dp_factory_vk_fn_t    create_dp_vk;
xrt_dp_factory_d3d11_fn_t create_dp_d3d11;
xrt_dp_factory_d3d12_fn_t create_dp_d3d12;
xrt_dp_factory_gl_fn_t    create_dp_gl;
xrt_dp_factory_metal_fn_t create_dp_metal;
```

Construct the per-graphics-API display processor. Called per app session, per graphics API, and in the service once per woven window: several instances of one plug-in can be alive in a process.

**Threads: one call at a time per display processor, from any thread.** The runtime never makes two calls into the same DP instance at once. Successive calls may come from different threads: an instance may be created on one thread, weave on a second, get a `request_display_mode` or a zone mask from a third between two weaves, and be destroyed on a fourth. Calls into *different* instances run at the same time, the creation or destruction of one included while another weaves. So: guard whatever your instances share (an SDK context, the lens, the tracker), and if your backend has thread affinity, hand the work over inside the plug-in; never rely on the caller's thread. A slot that says "on the frame thread, before the next `process_atlas`" says when the call is made, not which OS thread makes it. Normative text: the *Threads* block on `struct xrt_display_processor` in `xrt_display_processor.h`.

`NULL` means your plug-in doesn't support that graphics API on this platform — the runtime gracefully falls back to the sim-display DP for that API. **At least one** of the five must be non-NULL — a plug-in whose probe succeeds but offers no DP factory is rejected (it'd have nothing the compositor can drive).

Each factory's signature is owned by `xrt_display_processor_<api>.h` and is unchanged from the pre-plug-in shape — see those headers for the exact contracts. The plug-in iface just hands one back per supported API.

**DP semantic contract — hardware vs processing (ADR-028, #542):**
- `request_display_mode(enable_3d)` is **hardware-only**: drive the physical
  switchable element (lens, backlight, …) and nothing else. It must NOT
  select your weave-vs-flat path.
- Select **weave vs flat-blit from the per-frame atlas grid** handed to
  `process_atlas` (`tile_columns × tile_rows > 1` ⇒ weave, `1×1` ⇒ flat).
  The same grid should drive any mono-content special-casing (e.g.
  eye-position centering). The runtime guarantees the grid is the active
  mode's recipe (submissions are clamped to it), so a hardware override
  leaves your weave running — the panel shows the woven atlas flat, which is
  the app-authored transition state (MANUAL tracking-loss: element off
  instantly, parallax fades to zero, the image converges back to sharp).
  Per-vendor mechanisms are documented in each vendor's plug-in repo.

**Optional DP-vtable extensions a vendor can implement** (appended slots, gated by the DP `struct_size` per ADR-020 — an older plug-in simply doesn't have them):
- `get_handoff_color_capability` / `set_atlas_encoding` — ADR-021 color contract.
- `get_local_zone_caps` / `publish_local_zone_mask` / `clear_local_zone_mask` (D3D11, slots 12–14) — the local 2D/3D-zone hardware leg (#224, `docs/roadmap/local-3d-zones.md`): the runtime publishes the authored `XR_DXR_local_3d_zone` mask (R8 SRV + physical-pixel screen anchor, per frame while active) so switchable-lens panels can track per-window 3D. Report `zone_grid = 1×1` to OR-collapse to a global on/off panel — bit-compatible with today's `request_display_mode` arbitration. Caps struct: `xrt_display_zones.h`.
  With several weave windows on one screen (`XR_DXR_weave` v27, ADR-067 §6.3) the mask is **per screen**: the union of every window's visible 3D areas, published to one instance per screen, anchored at the screen's rect in that screen's physical pixels (in the coordinate space the caller uses for its window geometry), and cleared on every other instance. The mask is then the only 3D wish such a session sends: its windows make no `request_display_mode` call, so a plug-in that drives its lens from `request_display_mode` alone must also take the mask as a vote (non-empty = 3D, clear = 2D).

### `destroy`

```c
void (*destroy)(struct xrt_plugin_instance *inst);
```

Free `inst` and all plug-in-owned resources hanging off it. Called by the runtime at instance teardown, or after a negotiated plug-in is superseded by a later registration.

After `destroy()` returns, the runtime stops dereferencing both `inst` and the vtable; you can safely tear down DLL-static state here too.

## Optional vtable methods

### `get_display_info`

```c
bool (*get_display_info)(struct xrt_plugin_instance *inst,
                         struct xrt_device *xdev,
                         struct xrt_plugin_display_info *out_info);
```

Fill in vendor-neutral physical-display info. Lets the runtime populate `xrt_system_compositor_info` without calling any vendor-specific symbol directly — the headline ADR-019 goal.

**Forward-compat:** the runtime sets `out_info->struct_size` to its own `sizeof(struct xrt_plugin_display_info)` before the call; the plug-in **must not** write past that offset. Field additions append at the end with no API version bump.

Fields to populate:

| Field | Units / type | Notes |
|---|---|---|
| `display_width_m`, `display_height_m` | meters (float) | Physical panel dimensions |
| `nominal_viewer_x_m`, `nominal_viewer_y_m`, `nominal_viewer_z_m` | meters (float) | Default viewer position relative to display center. Drives Kooima projection defaults when the app has no head tracking. |
| `display_pixel_width`, `display_pixel_height` | pixels (uint32) | Native panel resolution |
| `recommended_view_scale_x`, `recommended_view_scale_y` | float, 1.0 = native | Vendor-recommended per-view scaling. <1.0 means downscale. **Baseline hint only** — see the rule below. |
| `display_screen_left`, `display_screen_top` | virtual-screen coords (int32) | Display top-left in Windows-style virtual-screen pixels. Used to position workspace windows. Both 0 = "no preference" (sim-display picks this) unless `display_flags` carries `XRT_PLUGIN_DISPLAY_FLAG_SCREEN_ORIGIN_VALID`. |
| `supported_eye_tracking_modes` | bitmask | bit 0 = MANAGED, bit 1 = MANUAL, `0` = no eye tracking. A typical hardware DP is MANAGED-only; the reference simulator (sim_display) declares `0` — its positions are nominal, not tracked (`SIM_DISPLAY_FAKE_TRACKING=1` dev toggle re-enables MANUAL for testing). Must be non-zero iff at least one `xrt_rendering_mode` sets `XRT_RENDERING_MODE_FLAG_HAS_TRACKING` in `mode_flags` (ABI v3, #441). |
| `default_eye_tracking_mode` | enum | 0 = MANAGED, 1 = MANUAL. |
| `refresh_mhz` | milli-Hz (uint32) | Panel refresh rate; `0` = unknown. |
| `display_flags` | bitmask (uint32) | `XRT_PLUGIN_DISPLAY_FLAG_SCREEN_ORIGIN_VALID` (bit 0): `display_screen_left/top` is a real position **even when it is (0, 0)** — set it whenever the origin came from an identified monitor. Without it (0, 0) reads as "no preference" and the runtime picks the panel's monitor by claim / size heuristics, which with two panels of one vendor and the primary at the desktop origin chose the wrong one (#2577). `#ifdef XRT_PLUGIN_HAS_DISPLAY_ORIGIN_VALID`. |

**The view-scale rule — one derivation, never two.**
`xrt_rendering_mode::view_scale_x/y` (your device's mode table) is the **single
source of truth** for view, tile and atlas sizing; `recommended_view_scale_*` is
a **baseline hint only**, so leave it at `0` (the runtime derives it from the
mode table) or derive it from the *same* numbers as the 3D mode's (mode 1's) scale —
never compute it independently.

The two feed different consumers, which is why a disagreement is a bug and not a
rounding difference:

| Consumer | Reads |
|---|---|
| `XrViewConfigurationView.recommended*` | the **scalar** (`oxr_system_fill_in`, frozen at `xrCreateInstance`) |
| `XrDisplayRenderingModeInfoDXR.viewScale*` / `viewWidthPixels` | the **mode table** |
| per-mode view dims + worst-case atlas (`u_tiling_compute_mode`, `u_tiling_compute_system_atlas_oriented`) | the **mode table** |
| the compositor's tile grid (`u_tiling_compute_canvas_view`) | the **mode table** |

A scalar *larger* than the mode's scale is the dangerous direction: the app is
sized per view from the scalar while the declared atlas was sized from the mode
table, so the atlas cannot hold the tiles the app was told to render. The runtime
also overwrites the scalar from the mode table on every rendering-mode change, so
a disagreeing value does not survive the first mode switch anyway.

**Returns:**
- `true` → struct populated, runtime uses your values
- `false` → plug-in couldn't produce info (e.g. vendor SDK declined). Runtime keeps the defaults already in `xsysc->info`.

**NULL is allowed.** A NULL pointer is treated as if the call returned `false`. Required to be non-NULL for plug-ins that ship a `create_device` implementation, otherwise the runtime has no source of display dimensions and falls back to OpenXR defaults.

**Called again after startup — keep it cheap.** A long-lived service can start before the vendor backend has identified the panel (an unattended reboot with the panel asleep; even a healthy boot needs a few seconds after the vendor platform service is up). The runtime therefore calls `get_display_info` not only at instance create but again on every client connect / per-client compositor create (`xrt_system_compositor_info::refresh_display_processors`), and — while the answer is still unknown — about once a second from the service's main loop (#1721), so identification is picked up even when no client connects afterwards; it re-applies the answer whenever the reported geometry (physical size, pixel size, nominal viewer, screen origin) differs from what it last applied — logging one `display info refreshed from plug-in after startup` WARN. IPC clients that connected *before* the first real answer keep the startup snapshot of the head's mode table (`rendering_modes[]` tiling, per-view pixel dims) they were created with — the client copies it out of shared memory once at device create — until they reconnect; their head poses/geometry are already right because you update your own `xrt_device` in place. The contract for the repeat calls: return `false` **fast** while the panel is still unknown (no blocking retry — spend any startup budget once, in `create_device`), and `true` with the real numbers once it is; keep your own head `xrt_device` (views, FOV, `hmd->views[].display`) correct in place, because the runtime re-derives only its own tiling / atlas / `xsysc->info` from the struct. Return values must be stable between calls for the same panel so the refresh stays a no-op.

### `get_display_info_for_monitor` (multi-screen M1)

```c
bool (*get_display_info_for_monitor)(struct xrt_plugin_instance *inst,
                                     const struct xrt_display_descriptor *display,
                                     const struct xrt_display_physical *physical,
                                     struct xrt_plugin_display_info *out_info);
```

The per-monitor twin of `get_display_info`: describe ONE monitor your plug-in won in the
per-monitor registry (your `probe_displays` claim beat everyone else's). Same out struct,
same field meanings — physical size, nominal viewer (display-centred, metres), native
pixels, recommended view scale (`0` = let the runtime decide), desktop origin, eye-tracking
modes supported/default — but keyed by the monitor, with no head device. It feeds
`XR_DXR_display_info` v22 `xrEnumerateDisplaysDXR` (`docs/specs/extensions/XR_DXR_display_info.md`)
and `displayxr-cli info`'s `:: Displays` block.

- `display` is the descriptor `probe_displays` saw for the monitor. `physical` carries what the
  descriptor does not — EDID millimetres and the connector's device mode — and may be NULL;
  its fields are 0 when unknown. Clamp reads to `physical->struct_size`.
- The runtime sets `out_info->struct_size` and zero-fills the rest; never write past it.
- Cheap, non-blocking, any thread: it runs on every `xrEnumerateDisplaysDXR` and in diagnostics.
- Return `false` for a monitor you cannot describe.

**Which monitor gets which source.** The system-default monitor (the one the scalar
`get_display_info` describes, i.e. `XrSystemProperties`) always reports the system info, so
the two can never disagree — this slot is asked only about your *other* monitors. With the
slot absent (NULL, or a `struct_size` that predates it) those monitors get runtime defaults
from EDID: physical size from the millimetres, view scale 1, no eye tracking, nominal viewer
centred at the distance that matches the system panel's vertical FOV.

**ABI.** Appended after `stereo_camera_close` per ADR-020 (append-only, `struct_size`-gated,
no `XRT_PLUGIN_API_VERSION_CURRENT` bump). Guard an implementation with
`#ifdef XRT_PLUGIN_IFACE_HAS_DISPLAY_INFO_FOR_MONITOR` to keep building against older
headers. `xrt_display_physical` is a separate struct passed by pointer **on purpose**:
`probe_displays` receives descriptors as an array, so appending to `xrt_display_descriptor`
would change the array stride under every existing plug-in — a layout break, not a free
append. Reference implementation: `sim_display_plugin.c` (EDID mm, else its
`SIM_DISPLAY_WIDTH_M/HEIGHT_M` defaults; its usual nominal viewer; `SIM_DISPLAY_FAKE_TRACKING`
semantics unchanged).

**Where claims surface.** `displayxr-cli displays --claims --json` publishes each winning claim (plug-in id, confidence, your claim's `serial` verbatim, EDID mm) and is polled by vendor dashboards, so its shape is a contract versioned by a top-level `"schema"` (keys only ever added; ADR-051).

### `create_dp_vk_for_screen` (multi-screen M2)

```c
xrt_result_t (*create_dp_vk_for_screen)(struct xrt_plugin_instance *inst,
                                        void *vk_bundle,
                                        void *vk_cmd_pool,
                                        void *window_handle,
                                        int32_t target_format,
                                        const struct xrt_screen_binding *binding,
                                        struct xrt_display_processor **out_xdp);
```

Make a Vulkan DP for ONE screen your plug-in won. A window that spans screens is woven per
**segment** (canvas ∩ screen, [`comp-segments.md`](../architecture/comp-segments.md)); the
session's own DP keeps the system-default screen's segment and this slot makes the DP for each
other screen. Same contract as `create_dp_vk`, plus:

- `binding` names the screen: monitor id, desktop rect, native (device-mode) pixels, EDID mm,
  desktop scale, your claim's serial, a vendor display id (0 until SR-P1/P2 supply one), the
  output name. Clamp reads to `binding->struct_size`. Answer `get_display_dimensions` /
  `get_display_pixel_info` for THAT screen, with the screen origin = the binding's desktop
  origin.
- `window_handle` is NULL on desktop Linux: a segment DP is windowless, its phase comes from
  `set_present_origin` (ADR-033) — the window's origin relative to THIS screen, to which you add
  the canvas offset. On **Windows** (multi-screen M6, ADR-047 Amendments 2 + 5) it is the
  session's real HWND for the DP of the screen holding the MAJORITY of the window (it keeps your
  drag phase-snap; phase from the window) and NULL for every other screen's DP — the same rule as
  `create_dp_d3d11_for_screen`. The runtime may also ask this slot for a windowless DP for the
  system-default screen while another screen holds the window.
- Each `process_atlas` hands you `canvas = the segment` (a sub-rect of the target) and an atlas
  that holds exactly that segment's views (the runtime crops per segment — crop before the DP is
  the law). **Confine render area, viewport AND scissor to the canvas** (a windowless weaver's
  default scissor is its panel rect — multi-screen plan risk 7), and **do not assume you are the
  first writer** to the target this frame: the target arrives in `COLOR_ATTACHMENT_OPTIMAL`
  holding other segments' pixels; leave it in `PRESENT_SRC_KHR` like any VK DP.
- Several instances coexist in one process, one per screen.

NULL (or an older `struct_size`) → your screens other than the session's primary one get a
flat 2D view. There is deliberately no fallback to `create_dp_vk`: that DP describes your one
panel, not the screen, and nothing binds it to the canvas / not-first-writer contract above, so
it could clear the segment the primary DP just wove.
Appended after `get_display_info_for_monitor` per ADR-020 (`struct_size`-gated, no
`XRT_PLUGIN_API_VERSION_CURRENT` bump; ABI stays 5); guard with
`#ifdef XRT_PLUGIN_IFACE_HAS_CREATE_DP_FOR_SCREEN`. M2 only segments a window whose screens all
belong to the ACTIVE plug-in; mixed vendors are M4. Reference implementation:
`sim_display_dp_factory_vk_for_screen` (`drivers/sim_display/sim_display_processor.c`).

### `create_dp_d3d11_for_screen` / `create_dp_d3d12_for_screen` (multi-screen M6, Windows)

```c
xrt_result_t (*create_dp_d3d11_for_screen)(struct xrt_plugin_instance *inst, void *d3d11_device,
                                           void *d3d11_context, void *window_handle,
                                           const struct xrt_screen_binding *binding,
                                           struct xrt_display_processor_d3d11 **out_xdp);
xrt_result_t (*create_dp_d3d12_for_screen)(struct xrt_plugin_instance *inst, void *d3d12_device,
                                           void *d3d12_command_queue, void *window_handle,
                                           const struct xrt_screen_binding *binding,
                                           struct xrt_display_processor_d3d12 **out_xdp);
```

The Windows twins of `create_dp_vk_for_screen`, for the in-process D3D11 and D3D12 compositors.
Same `binding` rules; `window_handle` is the session's real HWND only for the DP that keeps the
vendor's drag phase-snap and NULL for every other screen's DP, whose phase comes from the
appended per-API `set_present_origin` slot (`xrt_display_processor_d3d11::set_present_origin`,
`xrt_display_processor_d3d12::set_present_origin`, both `struct_size`-gated, announced by
`XRT_DP_D3D11_HAS_PRESENT_ORIGIN` / `XRT_DP_D3D12_HAS_PRESENT_ORIGIN`), called before every weave,
plus the canvas offset. `process_atlas` gets `canvas = the segment` and a pre-cropped atlas
holding exactly that segment's views; confine viewport AND scissor to the canvas and do not
assume you are the first writer. On D3D12 every segment records onto ONE command list, which
carries no viewport/scissor a DP could inherit — the DP sets both itself from the canvas; the
atlas arrives as a plain 2D texture in `COMMON` with its own SRV descriptor. Appended after
`create_dp_vk_for_screen` (D3D11) and `create_dp_metal_for_screen` (D3D12) per ADR-020 (ABI stays
5); guard with `#ifdef XRT_PLUGIN_IFACE_HAS_CREATE_DP_D3D11_FOR_SCREEN` /
`XRT_PLUGIN_IFACE_HAS_CREATE_DP_D3D12_FOR_SCREEN`. Reference implementations:
`sim_display_dp_factory_d3d11_for_screen` / `sim_display_dp_factory_d3d12_for_screen`.

### `create_dp_gl_for_screen` (multi-screen M6, Windows OpenGL)

```c
xrt_result_t (*create_dp_gl_for_screen)(struct xrt_plugin_instance *inst, void *window_handle,
                                        const struct xrt_screen_binding *binding,
                                        struct xrt_display_processor_gl **out_xdp);
```

The OpenGL twin, for the in-process GL compositor (`cube_handle_gl_win`, GL demos). Same `binding`
and `window_handle` rules as the D3D11 slot, plus the GL factory's own: the compositor's GL context
is current on the calling thread, every later call into the DP happens on that one context, and
several per-screen DPs share it (load your own GLAD table — the per-DLL trap the plain factory
already has). Phase from the appended `xrt_display_processor_gl::set_present_origin`
(`struct_size`-gated, `XRT_DP_GL_HAS_PRESENT_ORIGIN`) plus the canvas offset. What is GL-specific:

- `process_atlas` draws into the bound framebuffer (the window, or the transparent path's
  transit FBO), and the runtime has set `glViewport` **and** `glScissor` (`GL_SCISSOR_TEST` on) to
  the segment. The canvas you are handed is top-left origin like every backend's; in GL's
  bottom-left framebuffer coordinates the segment is
  `(canvas_x, target_height − canvas_y − canvas_height, canvas_width, canvas_height)`. Do not
  re-state a whole-target viewport and do not disable the scissor.
- The atlas is a `GL_TEXTURE_2D` holding exactly the segment's views in the usual GL tile order
  (view 0 in the top row of `v`, #1625).
- **The session's own DP (from the plain `create_dp_gl`) weaves the primary screen's segment the
  same way**, so a plug-in that implements this slot must also honour a non-empty canvas on its
  plain GL DP. The GL compositor therefore segments a window only when the primary screen's
  plug-in implements this slot: a pre-M6 GL DP re-states a whole-target viewport inside
  `process_atlas` (the old GL contract said "the caller sets the viewport", and DPs re-stated it),
  which would weave the primary segment's crop across the whole window.

Appended after `get_screen_status` per ADR-020 (ABI stays 5); guard with
`#ifdef XRT_PLUGIN_IFACE_HAS_CREATE_DP_GL_FOR_SCREEN`, test with
`xrt_plugin_iface_has_create_dp_gl_for_screen()`. Reference implementation:
`sim_display_dp_factory_gl_for_screen` (`drivers/sim_display/sim_display_processor_gl.c`).

**The 1:1 capability.** Report through the existing `get_scanout_caps` slot whether your output
survives a display-server resample: `XRT_DP_SCANOUT_FLAG_TOLERATES_RESAMPLE` in
`xrt_dp_scanout_caps::flags` (carved from the former `reserved[0]`, so an older plug-in reads
as "needs 1:1"). A lenticular weave leaves it clear; the runtime then paints flat 2D on a
segment whose screen is resampled, and the #1595 / #1831 session gates degrade as before.
sim_display sets it for every output but INTERLACED.

### `create_dp_metal_for_screen` (multi-screen on macOS)

```c
xrt_result_t (*create_dp_metal_for_screen)(struct xrt_plugin_instance *inst,
                                           void *metal_device,     // id<MTLDevice>
                                           void *command_queue,    // id<MTLCommandQueue>
                                           void *window_handle,    // NSView*, NULL today
                                           const struct xrt_screen_binding *binding,
                                           struct xrt_display_processor_metal **out_xdp);
```

The Metal twin of `create_dp_vk_for_screen` / `create_dp_d3d11_for_screen`, used by the
in-process Metal compositor (`compositor/metal/comp_metal_segments.m`). Appended after
`create_dp_d3d11_for_screen` (`struct_size`-gated, no ABI bump); guard with
`#ifdef XRT_PLUGIN_IFACE_HAS_CREATE_DP_METAL_FOR_SCREEN`. **Exactly what a plug-in implements:**

1. **The factory.** Same as `create_dp_metal`, plus `binding`: on macOS `desktop_*` is the
   display's `CGDisplayBounds` in top-down **points**, `native_pixel_*` its current mode in
   backing px, `desktop_scale` its backing scale, `device_name` the CoreGraphics display UUID,
   `serial` your claim's serial. Resolve it to your SDK's display (`binding->display_id`, else
   your per-monitor claim) and bind the weaver to THAT display. Answer
   `get_display_dimensions` / `get_display_pixel_info` for it. `window_handle` is NULL: the DP
   is windowless and must weave without a view.
2. **`xrt_display_processor_metal::set_present_origin`** (new Metal DP slot, appended after
   `get_background_preview`; guard with `#ifdef XRT_DP_METAL_HAS_PRESENT_ORIGIN`). The runtime
   calls it every frame before `process_atlas` with the window content view's top-left in
   **backing pixels of that display, relative to its `CGDisplayBounds` origin** (top-down) —
   exactly what the Leia SR Metal weaver's `srWeaverSetPresentOrigin` takes. Forward it; do NOT
   recompute it from a window (you were not given one). Phase = origin + `canvas_offset`; the
   runtime guarantees that sum is the segment's top-left on the panel even when the window's
   backing scale differs from the display's (the origin absorbs the difference). It is sent
   only where the window's pixels reach the panel 1:1.
3. **`process_atlas` with `canvas = the segment`** (drawable px) and a pre-cropped atlas
   holding exactly that segment's views, on the frame's shared command buffer. You encode your
   own render pass, so: **`MTLLoadActionLoad` on the target, never `Clear`** (other segments are
   already there), and **viewport AND scissor rect = the canvas**.
4. **`get_scanout_caps`**: set `XRT_DP_SCANOUT_FLAG_TOLERATES_RESAMPLE` only if the output
   survives a WindowServer resample (a lenticular weave does not). The runtime counts a display
   as 1:1 when its backing scale equals the window's and points × scale equal its native mode.
5. `request_display_mode` follows the session; `set_background_2d(NULL)` is sent once.

The session's own DP (from `create_dp_metal`, with the app's NSView) keeps weaving the
system-default display's segment; it runs FIRST each split frame, so it may still clear. A
plug-in without this slot gets flat 2D on its other displays. Reference implementation:
`sim_display_dp_factory_metal_for_screen` (`drivers/sim_display/sim_display_processor_metal.m`).

### `get_screen_status` (display dashboard, ADR-051 D2)

```c
xrt_result_t (*get_screen_status)(struct xrt_plugin_instance *inst, uint64_t monitor_id,
                                  struct xrt_plugin_screen_status *out);
```

The vendor summary cell for ONE screen the plug-in claimed (`monitor_id` is a
`xrt_display_descriptor::monitor_id` it returned a claim for). The dashboard (`displayxr-cli
status`, the DXR Dashboard's Displays page) shows the values and strings; the runtime never
learns what they mean for a vendor. `struct xrt_plugin_screen_status` (caller sets `struct_size`
and zero-fills; the plug-in sets `version = 1` and never writes past `struct_size`):

| Field | Meaning |
|---|---|
| `change_counter` | Moves whenever anything below may have changed; a poller skips a screen whose counter did not move. |
| `ready` / `verified` / `calibrated` | Platform up for this screen / positively identified as the vendor's hardware / a valid calibration exists (vendor-defined). |
| `tracker` | `XRT_PLUGIN_TRACKER_STATE_{NONE, OFF, STARTING, RUNNING, DOWN, UNSUPPORTED}`. |
| `lens` | `XRT_PLUGIN_LENS_STATE_{2D, 3D, UNKNOWN}`. |
| `model[32]` / `serial[32]` | UTF-8, `""` = unknown. |
| `warning_count` + `warnings[8]` | `{code[32], level (INFO/WARN/CRITICAL), text[96]}`, shown verbatim, never parsed. |
| `dashboard_command[160]` | Command line opening the vendor's dashboard on this screen, with `{serial}` / `{monitor_id}` placeholders; `""` = none. Launched on request, never parsed. |

**The call must be PASSIVE** — the vendor dashboard learned these the hard way:

- no tracker, lens, display or weaver handle (a tracker handle wakes the screen's camera; a lens
  enable is a shared vote that `destroy` does not withdraw);
- no per-call vendor instance — keep the one long-lived instance you already have;
- return in < 20 ms; expect to be polled every 2 s by the service and by diagnostic processes;
- bump `change_counter` on your own device / topology events, never by polling hardware.

NULL (or a `struct_size` that predates the slot) reads as "no vendor status", never an error;
so does an error return for one screen. Appended after `create_dp_d3d12_for_screen` per ADR-020
(`struct_size`-gated, no `XRT_PLUGIN_API_VERSION_CURRENT` bump; ABI stays 5); guard with
`#ifdef XRT_PLUGIN_IFACE_HAS_GET_SCREEN_STATUS`, test with
`xrt_plugin_iface_has_get_screen_status()`. Reference implementation:
`sim_display_plugin_get_screen_status` (`drivers/sim_display/sim_display_plugin.c`), whose
`tracker` follows `SIM_DISPLAY_FAKE_TRACKING` / `_PERIOD_MS` so the live UI is testable with no
hardware.

### `set_pose_source`

```c
void (*set_pose_source)(struct xrt_plugin_instance *inst,
                        struct xrt_device *xdev,
                        struct xrt_device *source);
```

Bind an external pose source to the device returned by `create_device`. Used to wire the qwerty HMD (WASD/mouse camera controls) into your vendor device.

Each vendor's driver owns a private cast from `xrt_device *` back to its container struct; this iface method lets the runtime invoke that vendor-private binding without the runtime DLL knowing the vendor's struct layout.

Passing `source = NULL` clears the binding (the device falls back to its static pose).

**NULL is allowed.** NULL means your plug-in doesn't support external pose binding — the caller skips silently. If you support it, the canonical pattern (lifted from `drv_leia` / `drv_sim_display`):

```c
static void
my_plugin_set_pose_source(struct xrt_plugin_instance *inst,
                          struct xrt_device *xdev,
                          struct xrt_device *source)
{
    if (xdev == NULL) return;
    struct my_device *m = container_of(xdev, struct my_device, base);
    m->external_pose_source = source;
}
```

### `describe_settings` (the one options contract, ADR-054 decision 7 / N3c)

```c
uint32_t (*describe_settings)(const struct xrt_component_setting_desc **out_descs);
```

Declare the keys your plug-in reads through the host's `get_setting` so `displayxr-cli dp options <id>` can list them with type, default, help, the effective value and where it came from. Write the address of a plug-in-owned `static const struct xrt_component_setting_desc[]` (`{key, type, default_value, help}`, every string valid for the plug-in's lifetime; `xrt/xrt_component_settings.h`) to `*out_descs` and return its length. Pure, callable from any thread, with no instance: it runs on a negotiated-only plug-in.

**NULL is allowed** — the store's keys are still listed, just undeclared. Appended per ADR-020 after `create_dp_gl_for_screen` (gated by `struct_size`, no API bump): `#ifdef XRT_PLUGIN_IFACE_HAS_DESCRIBE_SETTINGS`, test with `xrt_plugin_iface_has_describe_settings()`. Reference implementation: `sim_display_describe_settings` (`drivers/sim_display/sim_display_settings.c`, 36 keys — the same table the shim resolves them from).

### `get_claimed_cameras` (tracker-camera denylist, ADR-043 Amendment 5)

```c
uint32_t (*get_claimed_cameras)(struct xrt_plugin_instance *inst, uint32_t capacity,
                                char (*out_ids)[XRT_PLUGIN_CLAIMED_CAMERA_ID_MAX]);
```

Declare the capture devices your display owns — above all the camera your eye tracker reads — so the service's own UVC side-by-side stereo webcam source (ADR-043 Amendment 4) never claims or opens them. The denylist wins over every `stereo-cameras.json` entry, an explicit `vid_pid` included; a refused match logs one WARN naming the device. Fill up to `capacity` NUL-terminated ids (≤ 256 bytes) and return how many you claim; each is a USB `"vvvv:pppp"` (preferred: it names every unit of the model, needs no enumeration) or the OS device id (Windows device interface / MF symbolic link, Linux `/dev/videoN`) — the same forms as `platform_device_hint`. It is a **declaration**, not a resolution: list every camera the tracker may use, attached or not, running or not; no ambiguity rule. Pure, cheap (called on every camera rescan, ~2 s while a client listens), any thread, `inst` may be NULL, and it **must not open any capture device**.

**NULL is allowed** (declares nothing). The runtime still refuses every plug-in camera's `platform_device_hint` and its own small built-in list (`u_stereo_uvc_builtin_tracker_refusal`: a few VID:PIDs plug-ins already reported as tracker cameras, and the generic names "tracking camera" / "eye track"), so an older plug-in is covered conservatively. Appended per ADR-020 after `describe_settings` (gated by `struct_size`, no API bump): `#ifdef XRT_PLUGIN_IFACE_HAS_CLAIMED_CAMERAS`, test with `xrt_plugin_iface_has_claimed_cameras()`. Reference implementation: sim_display returns the webcam its opt-in eye tracker would read (`sim_display_webcam_claimed_cameras`). Today the service asks the **active** plug-in only.

### `get_viewer_policy` (may the views follow an external viewer? ADR-054 N6 Part 2)

```c
uint32_t (*get_viewer_policy)(struct xrt_plugin_instance *inst, const struct xrt_display_descriptor *display);
```

Say whether the views on your display may follow a viewer measured by someone else — a
viewer-tracking provider (`xrt/xrt_tracking_plugin.h`, the fourth component class) — when your
display does **not** track the viewer itself. Return one of `enum xrt_plugin_viewer_policy`:

| Value | Meaning |
|---|---|
| `XRT_PLUGIN_VIEWER_POLICY_OWN` (1) | The display owns the viewer; a provider is never used on it. |
| `XRT_PLUGIN_VIEWER_POLICY_EXTERNAL_OK` (2) | When you report no eye tracking, the trunk may drive your views from the best enabled provider, and composes the `XR_DXR_display_info` tracking advertisement for you (MANAGED\|MANUAL + `HAS_TRACKING` on your 3D modes). |
| `XRT_PLUGIN_VIEWER_POLICY_FIXED` (3) | Never viewer-coupled (an N-view panel whose optics supply the parallax): views stay nominal whatever providers are installed. |

A display that **tracks** (`supported_eye_tracking_modes != 0`) always wins on its own screen,
whatever this returns: the trunk never splices a second eye source into a screen whose weave uses
tracked eyes, and it never pushes eyes into your DP. Keep reporting only what **your** display does
in `get_display_info` — honest zero when you have no tracker.

`display` is a runtime-built descriptor (as for `get_display_info_for_monitor`), or NULL for your
active panel; answer per screen when you drive several. Pure, cheap, any thread, `inst` may be NULL.

**NULL is allowed** and, like a `struct_size` that predates the slot, 0 or any unknown value, reads
as **FIXED** — so no installed display changes behaviour. Appended per ADR-020 after
`get_claimed_cameras` (gated by `struct_size`, no API bump): `#ifdef
XRT_PLUGIN_IFACE_HAS_VIEWER_POLICY`, read it with `xrt_plugin_iface_viewer_policy()` (the rule
above, applied). Reference implementation: sim_display returns `EXTERNAL_OK`
(`sim_display_plugin_get_viewer_policy`). Contract:
[tracking-provider-discovery.md](../specs/runtime/tracking-provider-discovery.md) §4–5.

### `get_license_state` / `activate` (licensed plug-ins, ADR-054 N5)

```c
bool (*get_license_state)(struct xrt_component_license_state *out);
bool (*activate)(const char *token, uint32_t token_size, struct xrt_component_license_state *out_state,
                 char *out_error, uint32_t error_size);
```

The licence-state contract every component class shares (`xrt/xrt_component_license.h`; spec: plugin-discovery.md §2.4). Install is free and the runtime carries no licence logic: **your binary decides whether this user is entitled, by whatever check you own** (the connected panel, a key, a licence server), and reports the result. The runtime shows it and acts on it.

`get_license_state` fills `out` (zero-filled by the caller, `struct_size` preset; write within it) and returns true, or returns false for "nothing to report":

| Field | What to write |
|---|---|
| `state` | `XRT_COMPONENT_LICENSE_LICENSED`, `_TRIAL`, `_EXPIRED` or `_UNLICENSED` |
| `source` | `_SOURCE_HARDWARE` when the connected display entitles the user (the Dashboard then says "included with your display", not "buy"), `_SOURCE_KEY`, `_SOURCE_TRIAL`, `_SOURCE_OEM` |
| `expiry_unix_s` | when a trial or term licence ends or ended (UTC seconds); 0 = none |
| `message` | one short line for a human |
| `purchase_url` | where to buy or learn more |
| `activation` | `XRT_COMPONENT_LICENSE_ACTIVATION_KEY` and / or `_DEEP_LINK`: how you can be activated |

Answer **from memory**: no I/O, no network, no allocation; no instance; any thread. The CLI calls it on a negotiated-only plug-in, the loader after a successful `probe()`. That second answer is the one discovery acts on: with `unlicensed` or `expired` your instance is destroyed and the loader moves to the next plug-in, exactly as if you had declined (your row reads `DECLINED`, reason `licence: unlicensed`). Decide your state at `probe()` at the latest.

`activate` receives an opaque token (a pasted key, or what your checkout returned): at most `XRT_COMPONENT_ACTIVATION_TOKEN_MAX - 1` bytes, also NUL-terminated. The runtime never parses, logs or stores it. Return true with the new state in `out_state`, or false with one line in `out_error`. It may block for a few seconds. Persisting the activation is yours.

A licence **key** can also be an ordinary setting of type `secret` (`XRT_COMPONENT_SETTING_TYPE_SECRET`, plugin-discovery.md §2.3): `displayxr-cli dp set <id> LICENSE_KEY <key>` stores it per user, your `get_setting` reads it (up to 2047 bytes, so use a buffer of `XRT_COMPONENT_SETTING_SECRET_MAX`), and no CLI or Dashboard surface ever prints it.

**Both slots are optional.** NULL (or a plug-in built before them) has no licence to report: its state reads `not_applicable` and nothing changes. Appended per ADR-020 after `get_viewer_policy` (gated by `struct_size`, no API bump): `#ifdef XRT_PLUGIN_IFACE_HAS_GET_LICENSE_STATE` / `XRT_PLUGIN_IFACE_HAS_ACTIVATE`; the runtime reads through `xrt_plugin_iface_license_state()`. A reference implementation of both slots is `drivers/sim_common/sim_license.h`, used by the sim conversion and tracking providers.

### `get_setting_status` (does a stored setting take effect here, ADR-054 Amendment 3)

```c
bool (*get_setting_status)(const char *key, struct xrt_component_setting_status *out);
```

Say, per setting you declare, whether the value in force can take effect **on this machine**.
`displayxr-cli dp options <id>` (and so the Dashboard) asks once per declared key; without it a
setting your platform cannot honour is shown as if it applied. `out` is zero-filled with
`struct_size` preset (264 bytes today; write within it):

| Field | What to write |
|---|---|
| `state` | `XRT_COMPONENT_SETTING_STATE_APPLIES` (1), `_NOT_SUPPORTED` (2) or `_RESTART_REQUIRED` (3); `_UNKNOWN` (0) = say nothing |
| `effective_value[64]` | with `NOT_SUPPORTED`: the value you use instead, as a value of the setting (`"system"`), so a UI can label it like any other value |
| `note[160]` | one short sentence for a human: why it cannot apply, or what to restart |

Return false (writing nothing) for a key you do not report on. Match the key without regard to
case. Resolve the value you report on through `get_setting`, exactly as you would at init.

Contract: called on a **negotiated-only** plug-in (no `probe()`, no instance, no device), from any
thread. A bounded capability probe is allowed — at most ~500 ms for the first key in a process,
then cached — but never open a device, take a camera, change display state or show UI.

The stored value is never rewritten: the Dashboard keeps the control editable and shows a
"Not supported here" chip, your note and "Using: <label of effective_value>".

**NULL is allowed** (every key reads `unknown`, as before). Appended per ADR-020 after `activate`
(`offsetof == 296`, `sizeof(struct xrt_plugin_iface) == 304` on 64-bit; gated by `struct_size`,
no API bump): `#ifdef XRT_PLUGIN_IFACE_HAS_SETTING_STATUS`; the runtime reads through
`xrt_plugin_iface_setting_status()`. Spec: plugin-discovery.md §2.3 *Setting status*.

### `get_rendering_modes_for_monitor` (a screen's own mode list, ADR-047 Amendment 10)

```c
bool (*get_rendering_modes_for_monitor)(struct xrt_plugin_instance *inst,
                                        const struct xrt_display_descriptor *display,
                                        const struct xrt_display_physical *physical,
                                        struct xrt_rendering_mode *out_modes,
                                        uint32_t capacity,
                                        uint32_t *out_count,
                                        uint32_t *out_default_3d);
```

Declare the rendering modes you can show on ONE monitor you won (the per-monitor twin of your head
device's `rendering_modes`), so a screen other than the head's gets its own 3D entries, view
counts, tile grids and view scales, and its own per-screen 3D mode (`displayxr-cli dp mode set
--screen <key>`). Same rules as a device table: entry 0 is the flat full-screen 2D entry; the rest
are 3D entries, each with `view_count`, `view_scale_x/y` in the monitor's native axes,
`tile_columns/rows`, `hardware_display_3d`, `mode_name` and `mode_flags` (`HAS_TRACKING`,
`3D_PASSTHROUGH`, `START_UP_ONLY`, `CAN_ROTATE`). Leave the pixel fields 0: the runtime fills them.
`*out_default_3d` is the entry your own configuration puts in the 3D slot when the user chose
nothing. Cheap, any thread, re-callable.

The runtime keeps the list for that screen, sizes the instance's worst case over it (and every
other claimed screen's), and tells a DP made by your `create_dp_vk_for_screen` factory which entry
to draw through `set_output_entry` (`xrt_display_processor_vk`, and its D3D11 / D3D12 / GL twins
for a DP made by `create_dp_d3d11_for_screen` / `_d3d12_` / `_gl_`; each gated by `struct_size` and
announced by `XRT_DP_{VK,D3D11,D3D12,GL}_HAS_OUTPUT_ENTRY`), in THIS list's numbering, before the
`process_atlas` that hands it an atlas laid out as that entry's tiles. That is a non-primary
segment's DP only: the head screen's DP is never told through this slot, and follows the entry
the head device receives through `set_property(OUTPUT_MODE)` (ADR-066 Amendment 1, note 1).

On macOS a DP made by your `create_dp_metal_for_screen` factory is told the same through
`xrt_display_processor_metal::set_output_entry` (appended after `get_eye_positions_at`, gated by
`struct_size`, `#ifdef XRT_DP_METAL_HAS_OUTPUT_ENTRY`). A DP without the slot draws its default for
the atlas it is handed.

**NULL is allowed**: the screen's list is then the head device's (the behaviour before the slot).
Appended per ADR-020 after `get_setting_status` (`offsetof == 304` on 64-bit; the stereo camera v8
slots follow it; gated by `struct_size`, no API bump):
`#ifdef XRT_PLUGIN_IFACE_HAS_RENDERING_MODES_FOR_MONITOR`; the runtime reads through
`xrt_plugin_iface_has_rendering_modes_for_monitor()`. Reference implementation: sim_display.

### `get_platform_state` and the platform remedy (ADR-045, Amendment 1)

```c
bool (*get_platform_state)(struct xrt_plugin_platform_status *out_status);
```

Report whether your vendor platform is installed, running and has its display attached
(`state` + a short `hint`), from memory, in about 100 ms, before `probe()` and without an instance.
See [ADR-045](../adr/ADR-045-plugins-always-loadable-and-report-platform-state.md) D2.

**Platform remedy (`XRT_PLUGIN_HAS_PLATFORM_REMEDY`).** When your platform has an update, set
`XRT_PLUGIN_PLATFORM_FLAG_UPDATE_RECOMMENDED` or `_UPDATE_REQUIRED` in `flags` and fill the strings
that come after `reserved`. Write each one only when the runtime's `struct_size` covers it:

```c
#ifdef XRT_PLUGIN_HAS_PLATFORM_REMEDY
out_status->flags |= XRT_PLUGIN_PLATFORM_FLAG_UPDATE_RECOMMENDED;
if (XRT_PLUGIN_PLATFORM_STATUS_HAS(out_status, installed_version))
	snprintf(out_status->installed_version, sizeof(out_status->installed_version), "%s", installed);
if (XRT_PLUGIN_PLATFORM_STATUS_HAS(out_status, required_version))
	snprintf(out_status->required_version, sizeof(out_status->required_version), "%s", latest);
if (XRT_PLUGIN_PLATFORM_STATUS_HAS(out_status, action_label))
	snprintf(out_status->action_label, sizeof(out_status->action_label), "%s", "Download the update");
if (XRT_PLUGIN_PLATFORM_STATUS_HAS(out_status, action_url))
	snprintf(out_status->action_url, sizeof(out_status->action_url), "%s", "https://example.com/update");
#endif
```

| Field | Size | What to write |
|---|---|---|
| `installed_version` | `XRT_PLUGIN_PLATFORM_VERSION_MAX` (32) | the platform version installed now |
| `required_version` | `XRT_PLUGIN_PLATFORM_VERSION_MAX` (32) | the version the update brings, or the minimum you need |
| `action_label` | `XRT_PLUGIN_PLATFORM_ACTION_LABEL_MAX` (64) | a short label, e.g. "Download the update" |
| `action_url` | `XRT_PLUGIN_PLATFORM_ACTION_URL_MAX` (256) | an absolute `https://` URL; anything else is dropped |

The remedy is **advisory**. The runtime shows it in `displayxr-cli` (`info`, `selftest`, `status`,
and `--json`), in the service tray and in the Dashboard. It never changes loading, selection or the
self-test verdict, for `UPDATE_REQUIRED` too. If your platform is too old to run at all, also report
`XRT_PLUGIN_PLATFORM_STATE_INCOMPATIBLE` and decline `probe()`. Keep your own wording in these
strings: the runtime adds only neutral text ("Update recommended", "Update required").

## Forward-compatibility rules

The iface is designed to evolve without breaking older plug-ins:

1. **New fields are only appended at the end.** Reordering or redefining an existing field bumps `XRT_PLUGIN_API_VERSION_CURRENT`.
2. **`struct_size` is the read-clamp.** The runtime sets `host->struct_size` to its own `sizeof(struct xrt_plugin_host_iface)`; plug-ins must not dereference past that. Plug-ins set `iface->struct_size` to their own compile-time size; the runtime must not dereference past that. Either side can detect a "newer than I know about" peer and clamp cleanly.
3. **Pure-additive struct changes do NOT bump the API version.** Only non-additive layout changes do.
4. **Optional methods are NULL-safe.** Adding a new optional method is a pure-additive change; old plug-ins return NULL for the new slot, the runtime handles NULL.

## Where the window is: `set_window_screen_rect` (ADR-036 D6)

A compositor instance weaves into **one window**, so the interlacing phase has
to be referenced to that window's origin on the panel. The Vulkan DP variant
therefore carries an optional appended slot:

```c
void (*set_window_screen_rect)(struct xrt_display_processor_vk *xdp,
                               int32_t x, int32_t y,
                               uint32_t w, uint32_t h,
                               int32_t display_id);
```

- **Units.** The platform's own screen pixels for `display_id` — on Android the
  *current*-orientation coordinates `View.getLocationOnScreen()` returns. A
  vendor SDK that rotates into the panel's natural orientation internally (CNSDK
  does) takes them unchanged. `x`/`y` may be negative.
- **Composition.** Any per-atlas canvas (zone) offset is *added to* this origin
  by the DP: `phase = window origin + canvas offset`. It is therefore the base
  the `set_viewport` / zone rect stacks onto, not a replacement for it.
- **Cadence.** Sticky; the compositor re-asserts it every frame before
  `process_atlas`. Cache the last rect and skip the vendor call when unchanged.
- **Absent slot** (older plug-in `struct_size`) or NULL ⟹ display-scoped weaving,
  exactly today's behaviour. Never calling it is also legal.
- **ADR-033 is unchanged.** This *reports geometry*; the weaver still owns all
  phase, including snapping.
- Relationship to `set_present_origin` (Linux windowed weaving, #757): this is
  its platform-neutral successor — the same origin, plus size and display id. A
  DP implementing both takes whichever arrived most recently as authoritative.

Why it lives on `xrt_display_processor_vk` and not on the base
`xrt_display_processor`: the variant embeds the base **by value**, so growing the
base moves every variant slot and would misdispatch calls into an already-built
VK-variant plug-in — the exact silent break ADR-020 exists to prevent. The base
*is* the Vulkan interface, so appending to the variant costs no reach, and D3D11
carries its own placement slot (`xrt_display_processor_d3d11::set_window`,
#1008). **Appending to the base vtable is no longer ABI-neutral now that a
variant embeds it.**

## What is behind the window: `get_background_preview` (ADR-040)

The runtime decides how far behind the display plane a transparent app may
render ([ADR-040](../adr/ADR-040-rear-depth-budget.md)), and to decide it needs
to see the desktop under the app's canvas. On Windows the display processor
already captures those pixels for compose-under transparency, so this optional
appended slot lets it hand back a cheap preview:

```c
struct xrt_dp_background_preview {
	uint32_t struct_size;      /* sizeof(*this), set by the RUNTIME before the call */
	uint32_t generation;       /* monotonic; changes only when the capture advanced */
	uint32_t width, height;    /* preview dims, both <= 512; 0,0 = no preview */
	uint32_t stride_bytes;     /* >= width*4 */
	const uint8_t *bgra;       /* BGRA8, top-down */
	/* Monitor region the preview covers, in CANVAS-normalised coords:
	   (0,0) = canvas top-left, (1,1) = canvas bottom-right. Normally 0,0,1,1
	   (the desktop region under the app canvas); a DP may include a margin. */
	float canvas_u0, canvas_v0, canvas_u1, canvas_v1;
	uint32_t flags;            /* bit0 XRT_DP_BG_PREVIEW_STALE: source KNOWS the preview is invalid (unchanged desktop is NOT stale) */
	uint32_t reserved[7];
};

bool (*get_background_preview)(struct xrt_display_processor_d3d11 *xdp,
                               struct xrt_dp_background_preview *out);
```

- **Slot 24 on D3D11** (after `set_predicted_scanout` = 23), **appended at the
  end on every per-API variant** (`d3d11`, `d3d12`, `gl`, `vk`, `metal`) — never
  on the base vtable, for the reason given in the section above. Guarded the same
  way `set_frame_timing` is: `XRT_DP_HAS_SLOT` (the `struct_size` read-clamp) plus
  a NULL check, an `XRT_DP_<API>_HAS_*` define, and an `offsetof` `static_assert`.
- **Optional.** A NULL slot or a `false` return means *no source* — the runtime
  reports `CLIPPED_NO_SOURCE` and the app clips at the display plane, which is
  exactly the pre-ADR-040 behaviour. Failing closed is always safe, so return
  `false` freely: capture disabled, client-present mode, a cross-monitor drag,
  the capture API unavailable, HWND NULL.
- **Pixels only, never a verdict.** The plug-in returns an image and a
  generation; the runtime owns the perceptual policy. A DP that returned
  "background is busy" would put perception in vendor code — explicitly rejected
  in ADR-040.
- **Lifetime.** `bgra` is *borrowed*: it must stay valid until the next
  `process_atlas()` on the same DP (render thread). The runtime analyses
  immediately and never retains the pointer.
- **Cadence.** The runtime polls at most every 66 ms and re-analyses only when
  `generation` advanced, so a plug-in should produce the preview at its existing
  capture throttle (<= 15 Hz) and never per weave.
- **`struct_size` is the runtime's, not yours.** The runtime sets it before the
  call; write only the fields that fit within it.
- **The canvas rect became load-bearing in `XR_DXR_depth_budget` v2.** The slot
  itself is unchanged, but the runtime now maps the app's reported content
  bounds through `canvas_u0..v1` to narrow the analysis region. A plug-in that
  includes a margin around the canvas MUST say so there; one that leaves the
  four floats zeroed is read as the documented normal case, `0,0,1,1`.
- **Purely additive**, so no `XRT_PLUGIN_API_VERSION_CURRENT` bump (ADR-020).

## Turning 2D into 3D: the lift slots (ADR-042, `XR_DXR_lift`)

A vendor may ship a **2D→3D conversion module** — monocular depth, stereo or N-view synthesis,
photo → Gaussian splats. The runtime exposes it to apps generically as
[`XR_DXR_lift`](../specs/extensions/XR_DXR_lift.md), and, per
[ADR-042](../adr/ADR-042-vendor-2d3d-conversion-supersedes-default.md), a READY vendor module
supersedes the open default a browser or the web SDK would otherwise run. The plug-in side is
five optional slots appended to `xrt_display_processor_d3d11` and one optional factory appended
to `xrt_plugin_iface`, all announced by `XRT_DP_D3D11_HAS_LIFT` /
`XRT_PLUGIN_IFACE_HAS_D3D11_LIFT_FACTORY`:

```c
/* xrt_dp_lift.h */
struct xrt_dp_lift_caps { uint32_t struct_size; uint32_t modes; /* 1 DEPTH, 2 SBS, 4 NVIEW, 8 GAUSSIANS */
                          uint32_t max_streams; uint32_t max_views;
                          uint32_t depth_semantics; /* 0 relative, 1 metric */
                          uint32_t state;           /* 0 unavailable, 1 activating, 2 ready */
                          uint64_t typical_latency_ns; char backend[32]; };
struct xrt_dp_lift_stream_info { uint32_t struct_size; uint32_t mode; uint32_t content_hint; /* 0 video, 1 photo */
                                 float input_scale; };
struct xrt_dp_lift_params { uint32_t struct_size; float convergence; /* [0,1] relative depth at the glass; <0 AUTO */
                            float strength; uint32_t inpaint; uint32_t view_count;
                            float focal_px; /* appended: input focal length in px; <=0 unknown (GAUSSIANS) */
                            /* appended, XRT_DP_LIFT_HAS_VIEWPOINT_POLICY (ADR-048): */
                            float rect_width_m, rect_height_m; /* lifted region size; 0 unknown */
                            float baseline_m;      /* first-to-last viewpoint distance; 0 = none */
                            uint32_t axis_mode;    /* 1 X, 2 XY, 3 XYZ: components that follow the viewer */
                            float max_offset_m;    /* x/y clamp the runtime applied; 0 none */
                            uint32_t viewpoint_frame; /* 0 DISPLAY (panel centre), 1 RECT (lifted rect centre) */
                            /* appended, XRT_DP_LIFT_HAS_APP_RIG (ADR-048 Addendum A): */
                            uint32_t viewpoint_source; /* 0 TRACKED, 1 EXPLICIT, 2 DISPLAY_RIG, 3 CAMERA_RIG */
                            float nominal_z_m; };
/* appended to caps / stream_info, XRT_DP_LIFT_HAS_AUX_DEPTH: caps.aux_outputs + aux_depth_semantics,
   stream_info.aux_outputs (XRT_DP_LIFT_AUX_DEPTH) + aux_depth_format (DXGI hint) */
struct xrt_dp_lift_depth { uint32_t struct_size; uint32_t format; /* R32_FLOAT / R16_FLOAT */
                           void *resource; /* DP-owned, valid until the next lift_convert on the stream */
                           uint32_t width, height, units /* 0 relative, 1 metric */, encoding /* 0 linear, 1 inverse */;
                           float value_scale, value_offset; /* d = scale * sample + offset */
                           uint32_t source_width, source_height;
                           float focal_x_px, focal_y_px, principal_x_px, principal_y_px; /* depth-map px */
                           float near_depth, far_depth, convergence_depth; /* decoded units; <=0 unknown */
                           uint32_t same_inference; uint64_t vendor_frame_id; };

/* xrt_display_processor_d3d11, slots 25..29 */
bool (*lift_get_caps)(xdp, struct xrt_dp_lift_caps *out);
bool (*lift_stream_create)(xdp, const struct xrt_dp_lift_stream_info *info, uint64_t *out_id);
void (*lift_stream_destroy)(xdp, uint64_t id);
bool (*lift_convert)(xdp, uint64_t id, void *d3d11_context, void *input_resource /* RGBA8, w x h */,
                     uint32_t w, uint32_t h, const struct xrt_dp_lift_params *p,
                     const float *viewpoints_xyz, uint32_t viewpoint_floats,
                     void **out_resource /* valid until the next call on this stream */,
                     uint32_t *out_w, uint32_t *out_h, uint32_t *out_format /* DXGI_FORMAT */);
bool (*lift_convert_blob)(xdp, uint64_t id, void *d3d11_context, void *input_resource, uint32_t w, uint32_t h,
                          const struct xrt_dp_lift_params *p, uint32_t *out_format /* 1 PLY_3DGS, 2 SOG */,
                          const void **out_bytes /* valid until the next call */, size_t *out_size);
/* slot 33, XRT_DP_D3D11_HAS_LIFT_DEPTH: the depth of the conversion lift_convert just returned */
bool (*lift_get_depth)(xdp, uint64_t id, void *d3d11_context, struct xrt_dp_lift_depth *out);

/* xrt_plugin_iface, appended */
xrt_dp_factory_d3d11_fn_t create_dp_d3d11_lift; /* a DP that serves ONLY the lift slots */
```

- **Who calls, from where.** Exactly one runtime thread — the D3D11 service's *lift thread* —
  on exactly one DP instance per service process, created through **`create_dp_d3d11_lift`**
  on a **dedicated device** on the service's adapter (its immediate context has
  `ID3D11Multithread` protection on, so a module may flush / signal it from its own worker).
  Window handle NULL, never `process_atlas`, never a mode request. **That DP must build no
  weaver and open no tracker session.** Without the lift-only factory the runtime falls back to
  `create_dp_d3d11` with a NULL window, and destroys the instance at once if it has no lift
  slots — which is why a plug-in with a module should provide the explicit factory.
- **Why not the weaving DP.** A conversion blocks for tens of milliseconds (seconds for
  GAUSSIANS); the weaving DP is driven on the service's single shared immediate context under
  the render lock and is recreated on presenter/focus changes. Sharing it would stall every
  weave for the length of a conversion.
- **Synchronous, stateless in time.** One call converts one frame. The plug-in never queues,
  drops, timestamps or schedules: the runtime owns the latest-wins mailbox, the output ring
  (it copies `out_resource` / `out_bytes` before the next call), fences, per-stream priority
  (`XrLiftPriorityDXR`) and timestamps. A `false` return means "no output this frame"; the
  runtime keeps the previous result.
- **Viewpoints are always explicit.** For SBS/N-view the runtime passes `viewpoints_xyz` —
  the app's EXPLICIT viewpoints, else the panel DP's predicted tracked eye pair (metres). Give
  them precedence over any tracker of your own; the lift DP has none. NULL/0 only while no eyes
  are known.
- **Viewpoints are rect-relative and already shaped (ADR-048).** With
  `viewpoint_frame == RECT` (every runtime that fills the field) they are relative to the
  lifted rect's centre, and the runtime has already applied the viewpoint policy — ipd /
  parallax factors, axis mask, ease-back, clamp. Translate units only: normalise by
  `baseline_m` (not a fixed eye distance), honour every component you are sent (`axis_mode`
  says which ones are live), and use `max_offset_m` + the rect size to map onto your module's
  range. A `struct_size` that stops before these fields means panel-centred viewpoints (an
  older runtime).
- **App-rig viewpoints (ADR-048 Addendum A).** With `viewpoint_source` DISPLAY_RIG /
  CAMERA_RIG the viewpoints are the app's own rig eyes (the `xrLocateViews` math, the rect as the
  screen) — the eyes the app renders its 3D from. Reproduce them as given: no extra view gain.
- **Auxiliary depth (ADR-048 Addendum A).** A stream whose `stream_info.aux_outputs` has
  `XRT_DP_LIFT_AUX_DEPTH` gets a `lift_get_depth` call right after each successful
  `lift_convert`. Return that conversion's depth — ideally from the same inference
  (`same_inference`) — as an R32F / R16F texture you own until the next convert, with its
  encoding, units, intrinsics and `convergence_depth` (the decoded depth you put at zero
  disparity). The runtime copies it out and derives the display transform itself; report, don't
  align. Advertise it in `caps.aux_outputs` / `aux_depth_semantics`. No slot ⟹ no depth.
- **Output layout.** SBS = two views side by side; NVIEW = `view_count` views in one row, view 0
  leftmost; DEPTH = one channel (any single-channel or RGBA format — say which in
  `out_format`). The runtime weaves SBS/NVIEW results itself on the ordinary weave path
  (ADR-007) — the plug-in never weaves a lift result.
- **Caps are polled.** `lift_get_caps` at DP creation, then ≤ 1 Hz while not READY, so an
  ACTIVATING module (licence check, model load) shows up as READY without an app restart.
  Modes 0 / a NULL slot / an older `struct_size` all read as "no module".
- **Knobs live in the SERVICE's environment.** A vendor module that reads env vars (backend
  choice, gains) reads them in `displayxr-service.exe`'s process, not the app's.
- **sim_display** fills the slots, and exports the lift-only factory, only with its test
  converter on (setting `LIFT`, legacy `SIM_DISPLAY_FAKE_LIFT=1`: shifted SBS/N-view, gradient
  depth, a two-layer 3DGS PLY) so the whole path runs hardware-free. Off by default: a default
  sim_display offers no lift and the runtime lists no `dp-lift` row for it (#2769).
- **Purely additive**, so no `XRT_PLUGIN_API_VERSION_CURRENT` bump (ADR-020).

## Where the window may LAND: `snap_window_rect`

A windowed weave takes its interlace phase from the window's absolute position on the panel.
Move the window a few pixels and the phase walks across the lens pitch, the subpixels shift
under the lenses, and the 3D dissolves into crosstalk jitter for the length of the drag. The
fix is not to correct the phase afterwards; it is to make sure the window only ever lands on
positions where the phase is the same. So the runtime asks:

```c
bool (*snap_window_rect)(struct xrt_display_processor_vk *xdp, /* or _d3d11 */
                         int32_t origin_x, int32_t origin_y,   /* drag-start top-left */
                         int32_t target_x, int32_t target_y,   /* proposed top-left */
                         int32_t *out_x, int32_t *out_y);      /* snapped top-left */
```

- **Slot 18 on D3D11** (#625), and **appended at the end of the Vulkan variant** (#1588,
  `XRT_DP_VK_HAS_SNAP_WINDOW_RECT`) with the identical signature, so a plug-in can share one
  body across both. Guarded exactly like every other appended slot: the `struct_size`
  read-clamp plus a NULL check, an `XRT_DP_<API>_HAS_*` define, and an `offsetof`
  `static_assert`. **Purely additive**, so no `XRT_PLUGIN_API_VERSION_CURRENT` bump (ADR-020).
- **The pitch never leaves the plug-in.** Two points go in, one comes back. The runtime holds
  no lens parameter and derives none; that is the ADR-019 line, and it is the reason this is
  a slot rather than a `get_lens_pitch()`.
- **Both coordinates.** A lenticular lattice is slanted, so the invariant is generally
  `x + slant·y`, not `x`. Snap on the invariant and return the `x` it implies for the given
  `y`; the runtime does no arithmetic of its own on the result.
- **One frame, and it does not matter which.** Only `target - origin` is used: the vendor
  canonicalises the displacement, snaps from (0,0) and re-adds the origin, and the phase
  search minimises `remainder(ph - ph0, 1.0)` — so a constant added to both points cancels.
  The lattice is anchored to the **drag origin**, not the panel or the desktop.
  Desktop-absolute and panel-relative give the identical answer, so **the runtime performs
  no conversion, on any platform**. The only thing that breaks this call is *mixing* frames
  between the two arguments.
- **Device pixels, never logical/scaled ones.** Translation cancels; a scale factor does
  not. A displacement in logical pixels on a fractionally-scaled output arrives multiplied
  and snaps to the wrong lattice point while still looking plausible.
- **A snap preserves the phase the window already had** — it does not search for a good one.
  Success on a badly-phased window keeps it badly phased. A correct result also never moves
  more than ~2 px in canonical space (the vendor search radius is 2); further than that means
  mixed frames or scaled pixels, not a large pitch.
- Only the top-left is snapped — the caller keeps the size (on an edge-resize the caller
  compensates the extent itself).
- **A pure query.** It must not move a window, re-phase a live weaver, or touch the hardware
  lens state, and it must be cheap and non-blocking: on Windows it runs inside the window
  proc's `WM_WINDOWPOSCHANGING`, and on Linux it can be called once per pointer-motion event.
- **Optional.** An absent slot or a `false` return means "no lattice to snap to" and the
  caller keeps its proposed position — which is what every platform did before the slot
  existed, and what `sim_display` does today (anaglyph has no lattice).
- **Who calls it — the window owner, and nobody else.** The runtime's own window proc for a
  runtime-owned window, the D3D11 service for a cross-process present owner, and — on
  desktop Linux, where a client cannot hook the window manager's drag — the **app**, through
  `xrWeaveSnapWindowRectDXR`. Always *before* the window moves.
- **macOS / Metal (ADR-050): the runtime is the window owner.** Appended after
  `set_present_origin` on `xrt_display_processor_metal` with the identical signature
  (`XRT_DP_METAL_HAS_SNAP_WINDOW_RECT`). The in-process Metal compositor owns every eligible
  window's drag and resize: it calls the slot once per drag step with the content origin at
  **gesture start** and the proposed content origin, in **backing (device) px**, top-down, and
  moves the window to the answer in the same Core Animation transaction that presents the frame
  woven for it. On an edge resize by the left / top edge the far edges stay put and the size
  absorbs your correction; a right / bottom-only resize never calls you. On Retina the runtime
  only offers you reachable positions (`origin + scale·Z`) and keeps your answer only if it is
  one. With multiple 3D screens it asks the DP of the screen holding the content origin.
  **What a Leia Metal DP implements:** `srWeaverSnapToPhase(weaver, origin_x, origin_y,
  target_x, target_y, &x, &y)` — `SR_SUCCESS` → write `x, y`, return true; `SR_DECLINED` (no
  viewer tracked yet) or any other result → return false (the runtime keeps the target and the
  move stays atomic, just unsnapped).
  **And `set_present_origin` wins:** for a runtime-placed window the compositor calls
  `set_present_origin` every frame with the origin the window was actually moved to *for this
  frame*. A DP that also derives its origin from its NSView (polling the view's frame) must use
  the runtime's value for that frame — the view still reports the pre-move position until the
  transaction commits.

  **The runtime feeds the weaver the window's TRUE origin and never quantises it.** This is
  a rule hardware established, not a style preference. A Vulkan build briefly re-snapped the
  origin it fed `set_present_origin`, on the theory that it could only ever correct a
  metrics read that caught an already-snapped window mid-flight. Measured on the DS1 with a
  real Leia DP, a 16-step drag: the fed origin diverged from the true window origin on **12
  of 13 moves, by up to 2 px** — window at panel-relative (726, 314), weaver told (726,
  316). Snapping an origin without moving the window to match *is* phase error against the
  lens; and a second snap chain anchored on its own previous output drifts away from the
  owner's, which is anchored on the drag origin. Only the party that knows where the window
  is going may snap it.

## Whether the content is transparent NOW: `set_transparency_active`

`set_transparent_background` is a **session capability**: it is declared at
`xrCreateSession`, because the window visual and the swapchain alpha mode are fixed
there. An app that *can* go transparent (an opaque scene with a transparency toggle)
therefore declares it from its first frame, and a DP that starts a desktop capture on
that call pays for the capture, the compose-under and the alpha-gate on every opaque
frame. Measured before this slot: a transparency-capable Linux app, opaque, cost the
same as a transparent one.

```c
void (*set_transparency_active)(struct xrt_display_processor_vk *xdp, bool active);
```

- **The runtime measures, the DP decides.** Every app frame the Vulkan compositor
  probes the atlas it is about to hand `process_atlas` for any alpha < 1 (a compute
  pass sampling one texel per 4x4 block, read back one frame later without a stall)
  and debounces the verdict: **ACTIVE on the first transparent frame, IDLE after 60
  consecutive opaque frames** (`comp_lazy_transparency.h`). The DP only hears
  transitions. What "idle" releases is the DP's business.
- **Default ACTIVE.** A runtime that predates the slot never calls it, so a DP must
  behave exactly as before until told otherwise. The runtime may call it once with
  `false` *before* `set_transparent_background(true)`, so a DP that starts a capture
  on enable can defer it until the content is transparent.
- **While IDLE the output must be opaque** — which it already is when the alpha-gate
  is skipped, because the content has no transparent pixel for it to punch.
- **The first transparent frame after an idle stretch weaves with the DP still idle**
  (the probe reads back one frame late). After that, the DP runs whatever it runs for
  a frame without a trusted background — on Leia/Linux, silhouette intersection —
  until its restarted capture delivers. Nothing captured before the idle stretch is
  reused: the desktop behind the window has had all that time to change.
- **Do not block the frame thread.** Starting a capture can take a large fraction of
  a second; start and stop it off-thread.
- **Scope today: desktop Linux, windowed `vk_native` sessions.** The shared-texture
  path and the Windows #918 split weave through call sites that do not run the probe,
  so the runtime never engages the policy there (a DP told "idle" there would never
  hear "active" again). `DXR_LAZY_TRANSPARENCY=0` disables it for A/B.
- Appended at the end of the Vulkan variant, `XRT_DP_VK_HAS_TRANSPARENCY_ACTIVE`,
  guarded like every other appended slot. **Purely additive** — no
  `XRT_PLUGIN_API_VERSION_CURRENT` bump (ADR-020). `sim_display` implements it as a
  logging test double (`SIM TRANSPARENCY ACTIVE/IDLE`), which is how the runtime half
  is verified without vendor hardware.

## Joining the runtime's GPU chain: `set_weave_sync` (Vulkan slot 17)

```c
bool (*set_weave_sync)(struct xrt_display_processor_vk *xdp,
                       VkSemaphore_XDP wait_sem, uint64_t wait_value,
                       VkSemaphore_XDP signal_sem, uint64_t signal_value);
```

For a **self-submitting** Vulkan DP (`is_self_submitting` true: `process_atlas` submits its own
batches rather than recording into the given command buffer — the Leia CNSDK weaver). Without it
the runtime cannot hand such a DP a wait or a signal, so it must CPU-wait the whole frame before
it can tell anyone the target is complete. First consumer: the Android XR_DXR_weave engine, so the
browser's inline-3D weave can return a release `sync_file` instead of blocking (XR_DXR_weave v20).

- **Per call.** Called before the `process_atlas` it applies to (only `set_target_color_view` may
  come between), for that call only. A runtime that armed the pair and could not reach
  `process_atlas` clears it with a NULL/NULL call.
- **true** = for that `process_atlas` the DP waits `wait_sem` on the GPU before its first read of
  the atlas (or the `set_overlay_2d` layer) — with a `dstStageMask` that covers the stage that
  reads it, not only `COLOR_ATTACHMENT_OUTPUT` — and signals `signal_sem` after its last target
  write. Either handle may be `VK_NULL_HANDLE`. **false** / absent slot = the runtime keeps its
  CPU waits for that frame.
- **Values**: 0 = binary semaphores (the only form used today). Non-zero is reserved for
  timeline semaphores; return false for a value you do not support.
- **Drops**: after returning true, wait and signal even on a dropped frame (an early return, a
  failed vendor submit — LeiaInc/CNSDK#734: a failed `vkQueueSubmit` never signals), e.g. with an
  empty submit. The runtime still treats `get_last_frame_dropped` == true as "signal not
  guaranteed": no GPU wait on `signal_sem` that frame, CPU completion, queue drained, and BOTH
  semaphores destroyed and recreated before any later `process_atlas` — so a DP that cannot tell
  whether its vendor weaver consumed `wait_sem` on the drop must not wait it a second time.
- Appended after `set_overlay_2d_filter_strength`, `XRT_DP_VK_HAS_WEAVE_SYNC`, wrapper
  `xrt_display_processor_vk_set_weave_sync`. **Purely additive** — no
  `XRT_PLUGIN_API_VERSION_CURRENT` bump (ADR-020). `sim_display` records into the command buffer
  and leaves it NULL.

## Eyes at a target time: `get_eye_positions_at` (ADR-054 §4.1 / N6 Part 1)

`bool (*get_eye_positions_at)(xdp, int64_t target_ns, struct xrt_eye_positions *out)` — an
optional slot appended (ADR-020; ABI unchanged) to **every** per-API vtable: D3D11 after
`lift_get_depth`, D3D12 and GL after `set_present_origin`, Metal after `snap_window_rect`, and
Vulkan on `xrt_display_processor_vk` after `set_weave_sync` (the variant embeds the base by value,
so appending to the base would have moved every variant slot). Each header defines
`XRT_DP_<API>_HAS_EYE_POSITIONS_AT` for `#ifdef`-guarding, and
`xrt_display_processor_<api>_has_eye_positions_at()` / `_get_eye_positions_at()` helpers (the
latter falls back to `get_predicted_eye_positions` when the slot is absent or NULL).

`target_ns` is when the caller's pixels will be **seen**, on the `os_monotonic_get_ns()` clock —
`xrLocateViews` passes the frame's `displayTime`. Fill `out` exactly as
`get_predicted_eye_positions` does; set `out->timestamp_ns` to the tracker sample the answer is
based on. The old slot keeps meaning "now + your default horizon". A DP without the slot keeps
today's latest-answer behaviour — every path returns its `get_predicted_eye_positions` answer
unchanged; implementing the slot opts in to display-time sampling. Full contract: [eye-tracking-modes.md § Target-time query](../specs/vendor/eye-tracking-modes.md#target-time-query-adr-054-41--n6-part-1-2144).

## PQ atlases: `accepts_atlas_encoding` (D3D11 #2273, Vulkan #2340)

`bool (*accepts_atlas_encoding)(xdp, enum xrt_atlas_encoding encoding)` — an optional slot appended to
the D3D11 vtable after `get_eye_positions_at` (ADR-020, ABI unchanged, `#ifdef
XRT_DP_D3D11_HAS_ATLAS_ENCODING_QUERY`; helper `xrt_display_processor_d3d11_accepts_atlas_encoding()`,
false for an absent slot or NULL). The runtime asks it before it sends any encoding beyond the
ENCODED/LINEAR pair that `get_color_capability` negotiates; today that is `XRT_ATLAS_ENCODING_PQ` (SMPTE
ST 2084 code values, 1.0 linear = 203 cd/m², primaries passed through), under the experimental
`DXR_ATLAS_ENCODING=pq` + `DXR_ATLAS_FORMAT=rgb10a2` knobs. Keep reporting `get_color_capability` as
before: the runtime compares it with `== XRT_DP_COLOR_EITHER`, which is why PQ is a query and not a
new capability value.

**Vulkan (#2340).** The same slot, same signature (taking `struct xrt_display_processor_vk *`), appended
to the **`xrt_display_processor_vk` variant** after its `get_eye_positions_at` — not to the embedded base,
whose growth would move every variant slot (ADR-020, ABI unchanged, `#ifdef
XRT_DP_VK_HAS_ATLAS_ENCODING_QUERY`; helper `xrt_display_processor_vk_accepts_atlas_encoding()`, false for
an absent slot per `base.struct_size`, or NULL). A DP that answers true for `XRT_ATLAS_ENCODING_PQ` then
receives PQ through the base's existing `set_atlas_encoding` (slot 14) before `process_atlas`. Under the
Windows weave-on-scanout split the Vulkan atlas is woven by the D3D11 DP on the output adapter, so there
the D3D11 slot above is the one asked.

## A DP that weaves tracks its viewer: `set_keep_tracking` (D3D11)

**The rule: a DP that is asked to weave is asked to weave for a viewer, and must know where that viewer
is, even if it makes no lens request and publishes no mask.** The runtime does not promise that the DP
that weaves is the DP that switches the lens. With several woven windows on one screen (ADR-067) each
window has its own DP, the screen's one mask is written through one of them, and the others get no lens
call at all. A DP that starts tracking at its first lens request, or rests it when its own lens is not
shown, would weave those windows for nobody. `set_keep_tracking` is how the runtime says so explicitly.

The runtime passes true while it needs the DP's viewer for a reason the DP cannot see from its lens
calls, and false when the last such reason ended. One DP gets the OR of its reasons, on change only:

- **It weaves a window object** (ADR-067): from the window's first woven frame, whether or not it writes
  the mask, until the window is hidden, covered, held in 2D, empty or silent for the weave idle time
  (`DXR_WEAVE_IDLE_MS`), or is closed, or its client is gone. A mask that moves to another window's DP
  changes nothing.
- **A 3D screen share** (ADR-061 arm 2) is fed from the session, as below.

The request also keeps a camera awake, so the runtime takes it back whenever nothing needs the viewer;
after false the DP's own rules apply again and its camera should rest as it otherwise would. A true is
followed by the eye read of the same frame, and a false by one `get_predicted_eye_positions` while the DP
still exists, so a DP that applies the request at its next eye read applies both. With
`DXR_WEAVE_MULTI_WINDOW` on, each change writes `[weave_tracking] window=0x<hwnd> tracking=on|off
reason=<why> valid= tracked= eyes=` to the service log (`DXR_WEAVE_TRACKING_LOG=1` adds eye-state changes).

`void (*set_keep_tracking)(xdp, bool keep)` — an optional slot appended to the D3D11 vtable after
`set_output_entry` (ADR-020, ABI unchanged, `#ifdef XRT_DP_D3D11_HAS_KEEP_TRACKING`; helper
`xrt_display_processor_d3d11_set_keep_tracking()`, a no-op for an absent slot or NULL). The D3D11 hub
passes true while a 3D screen share (ADR-061 arm 2) is fed from the session and false when it stops. The
shared window is then often covered or in the background, and a vendor that rests the tracking of a weaver
whose lens it is not showing collapses the eye pair, so the share goes flat. A DP whose tracking never
rests can leave it NULL.

**The Vulkan vtable has no such slot, on purpose (ADR-067 R8).** On desktop Linux the Leia plug-in's weavers are
routed externally: none of them votes the lens, all weavers of the process share one eye tracker and one
tracking state, and rest is decided for the whole process, which never rests while the plug-in holds its
tracker open. Every woven window therefore has a tracked viewer without a per-window keep call (read from
the vendor runtime's weaver code, 1.39.1; a real-face check with two windows on a panel is still open).
Add a Vulkan `set_keep_tracking` only if a Vulkan DP is found whose tracking follows a single display
processor's own lens state.

## Frame-timing inputs are an offer, never a requirement

The runtime does a lot of work to make each frame reach the panel as late and
as predictably as possible, and it hands the results to the display processor.
**All of it is an offer.** A display processor that ignores every one of these
inputs must still render correctly; it simply forgoes the accuracy they enable.
Nothing in the runtime's frame path assumes a plug-in predicts anything.

Concretely, and verified rather than assumed:

| Input | How it reaches the plug-in | What happens if the plug-in ignores it |
|---|---|---|
| Measured weave→scanout residual and panel period | `set_frame_timing`, an **optional appended slot** on each per-API vtable | Guarded by both `XRT_DP_HAS_SLOT` (a `struct_size` read-clamp, so a plug-in compiled against older headers is safe) and a NULL check. The runtime skips the call. |
| Presentation paced to the previous frame's real scanout | Nothing — the runtime simply presents later | The plug-in sees an ordinary `process_atlas` call. Pacing changes *when* it is called, never *what* it must do. |
| Fresh viewer position at weave time | The plug-in's own `get_predicted_eye_positions`, if it chooses to re-predict | A plug-in that samples once, or not at all, produces a correct frame with a staler viewer position. No runtime path requires re-prediction. |
| The display time the eyes are wanted for | `get_eye_positions_at(target_ns)`, an **optional appended slot** on each per-API vtable (N6 Part 1) | The runtime uses `get_predicted_eye_positions` unchanged — exactly the pre-slot behaviour. |

The corollary matters for anyone writing a plug-in: **do not treat late
presentation as a contract that you will be called at a particular time.** The
runtime may present earlier or later as the pipeline changes, and on Vulkan the
pacing depends on device features the *application* may not have enabled (see
below), in which case it is dormant and every frame still arrives.

The one place this asymmetry shows up in application code is Vulkan device
creation. Pacing needs `VK_KHR_present_id` + `VK_KHR_present_wait`, which can
only be enabled by whoever calls `vkCreateDevice`. Under
`XR_KHR_vulkan_enable2` that is the runtime, which requests both when the
driver reports support and proceeds without them when it does not. Under
`XR_KHR_vulkan_enable` it is the application, and if it does not enable them
the runtime logs one warning and runs unpaced. Either way nothing fails — the
difference is accuracy, not correctness. Application-side guidance:
[INV-5.9](../guides/displayxr-app-rules.md).

## A stereo camera: the `stereo_camera_*` slots (ADR-043)

Optional, appended per ADR-020, announced by `XRT_PLUGIN_IFACE_HAS_STEREO_CAMERA`; the runtime
uses them only when `struct_size` covers `stereo_camera_close` **and** all six are non-NULL
(`xrt_plugin_iface_has_stereo_camera()`). They let a plug-in expose the display's own stereo
camera — usually the one its eye tracker looks through — as a runtime source
([`XR_DXR_stereo_camera`](../specs/extensions/XR_DXR_stereo_camera.md)). The service opens each
camera once and fans frames out to every authorised client; the plug-in only produces frames.

```c
uint32_t     (*stereo_camera_enumerate)(inst, capacity, struct xrt_plugin_stereo_camera_info *out);
xrt_result_t (*stereo_camera_get_calibration)(inst, index, struct xrt_plugin_stereo_camera_calibration *out);
xrt_result_t (*stereo_camera_open)(inst, index, struct xrt_plugin_stereo_camera **out_cam);
uint32_t     (*stereo_camera_wait_frame)(cam, int64_t timeout_ns, struct xrt_plugin_stereo_camera_frame *out);
void         (*stereo_camera_release_frame)(cam);
void         (*stereo_camera_close)(cam);
```

| Rule | Why |
|---|---|
| **Never take the device from the tracker.** Read the frames the tracker already publishes (shared memory, a vendor camera service); never open, reconfigure or re-time the device. | The whole point: while tracking runs the device is exclusive (Windows `NotReadableError`), and on Android opening the front pair evicts the tracker (roadmap §C) |
| `stereo_camera_open` is a **tracker keep-alive**: while any camera is open, keep the tracker running. | Frames only exist while tracking runs |
| `wait_frame` is called from **one runtime-owned thread per open camera**, may block up to `timeout_ns`, and returns an `enum xrt_plugin_stereo_camera_wait` (`OK` / `TIMEOUT` / `SUSPENDED` / `ERROR`). Planes stay valid until `release_frame`. | The service maps `TIMEOUT` → `WAITING` (then `SUSPENDED` after 1 s without frames), `SUSPENDED` → `SUSPENDED`, `ERROR` → close + retry in 1 s |
| **Never wait on a wake object shared with other readers** of the vendor channel — poll it. | An auto-reset event wakes exactly one waiter: two readers steal each other's frames (ADR-043) |
| Decode your transport (JPEG, YUY2, …) to `GRAY8`, `NV12` or `BGRA8` yourself; always deliver **one side-by-side image**, `2·eye_width × eye_height`, left eye left, unmirrored, even extents. | The runtime owns format conversion, decimation, rectification (R2) and transport; one SBS layout for every vendor |
| Calibration is **per camera index**: the device behind that camera (one camera per device; several devices = several cameras), keyed by its own identity (serial). RAW, OpenCV convention: `k[eye] = fx fy cx cy`, `distortion_model` + coefficients, and `R`, `T` with **`x_R = R·x_L + T`** (T in mm; a right camera at +x of the left has `T = (−B, 0, 0)`). The runtime converts it to the client's pose-of-the-right-camera form. Return `XRT_ERROR_FEATURE_NOT_SUPPORTED` and do **not** set `CALIBRATED` if you cannot resolve it. `image_width/height` = the size the intrinsics were calibrated at; the service rescales them to the frame's eye size when the two differ. Unless you set `NATIVELY_RECTIFIED`, the service rectifies from exactly these numbers (R2, `u_stereo_rectify`), so a wrong calibration shows up as misaligned rows in `displayxr-cli camera probe --rectified`. | One test box carried eleven calibration folders; "the first one" is the wrong camera |
| `device_identity` is private: the service hashes it per consumer (`persistentId`) and never exports it. | Fingerprinting (spec §7.5) |
| `enumerate` is called **again** during your life — on a client's enumerate (≤ 1/s) and every ~2 s while a client listens — so keep it cheap and log only when the set changes. Keep an index on the same device while it is listed; append new devices; a gone device may be dropped (the service reports it `UNAVAILABLE`, never opens its index) or kept at its index. | The service keys cameras by `device_identity` to keep client ids stable and raise `XrEventDataStereoCamerasChangedDXR` (spec v4, #1961) — no change-counter slot needed |
| Nothing throws across the boundary. | C ABI |
| `info.frame_orientation` (appended, spec v7, `XRT_PLUGIN_STEREO_CAMERA_INFO_HAS_FRAME_ORIENTATION`; write it only when `struct_size` covers it): the clockwise turn that makes the frame you deliver upright in the device's **natural** orientation, after any turn you applied yourself — `XRT_PLUGIN_STEREO_CAMERA_FRAME_ORIENTATION_0/_90/_180/_270`, or leave it 0 (`UNKNOWN`). E.g. unturned frames from a sensor mounted at `SENSOR_ORIENTATION` 270 → `_270`; eyes you already turned by that 270 → `_0`. | Apps see it as `XrStereoCameraOrientationDXR::frameOrientationDegrees` (0 is offset on purpose: a plug-in that predates the field reads as unknown, and the consumer keeps its fallback) |

Flags (`XRT_PLUGIN_STEREO_CAMERA_*`) mirror the XR bits: `SHARED_WITH_EYE_TRACKING`,
`USER_FACING`, `CALIBRATED`, `NATIVELY_RECTIFIED`, `MONOCHROME`. The reference implementation is
`sim_display`'s fake (`drivers/sim_display/sim_display_stereo_camera.c`, enabled with
`SIM_DISPLAY_FAKE_STEREO_CAMERA=1` in the **service** environment).

**Slot order.** The six slots are the LAST members of the iface, appended (ADR-020) after
everything that was on `main` before them: `… vk_bundle_fn_table_offset` → `create_dp_d3d11_lift`
(ADR-042) → `get_platform_state` (ADR-045) → `stereo_camera_enumerate … stereo_camera_close`
→ `get_display_info_for_monitor` (multi-screen M1) → `create_dp_vk_for_screen` (multi-screen M2)
→ `create_dp_d3d11_for_screen` (M6, D3D11) → `create_dp_metal_for_screen` (macOS) →
`create_dp_d3d12_for_screen` (M6, D3D12) → `get_screen_status` (ADR-051 dashboard) →
`create_dp_gl_for_screen` (M6, OpenGL, now the last member).
`tests_stereo_camera` pins that order (lift right after the vk fingerprint, platform-state right
after lift, the camera block right after platform-state and ending the struct), so a reorder or a
slot squeezed in between fails on the host, not on a vendor box.

### Stereo camera v8: modes, controls, stills (spec v8 §9b)

Eight more optional slots, appended after `get_rendering_modes_for_monitor` (now the last members; gated by
`struct_size`, no API bump; `XRT_PLUGIN_IFACE_HAS_STEREO_CAMERA_MODES` / `_CONTROLS` / `_STILL`):

```c
uint32_t     (*stereo_camera_enumerate_modes)(inst, index, capacity, struct xrt_plugin_stereo_camera_mode *out);
xrt_result_t (*stereo_camera_set_mode)(cam, uint32_t mode_index);
xrt_result_t (*stereo_camera_get_control_caps)(inst, index, struct xrt_plugin_stereo_camera_control_caps *out);
xrt_result_t (*stereo_camera_set_controls)(cam, const struct xrt_plugin_stereo_camera_controls *controls);
xrt_result_t (*stereo_camera_get_capture_result)(cam, struct xrt_plugin_stereo_camera_capture_result *out);
xrt_result_t (*stereo_camera_request_still)(cam, const struct xrt_plugin_stereo_camera_still_request *req);
uint32_t     (*stereo_camera_poll_still)(cam, struct xrt_plugin_stereo_camera_still *out,
                                         struct xrt_plugin_stereo_camera_capture_result *out_result);
void         (*stereo_camera_release_still)(cam);
```

Each is optional on its own (NULL = that feature as in v7). Slots taking `cam` run on the camera's
own runtime thread, never concurrently with `wait_frame`. The rules — mode 0 = the default, one
field of view per camera, lazy session setup because `set_mode` follows `open` before the first
frame, the whole control state on every `set_controls`, AF edge-triggered by `focus_trigger`, the
metering point in the raw left eye, at most one still in flight, frames paused ≤ 1 s around a still
— are in [spec §9b](../specs/extensions/XR_DXR_stereo_camera.md#9b-plug-in-contract-spec-v8-modes-controls-stills).
`sim_display`'s fake implements all eight. `tests_stereo_camera` pins the order;
`sizeof(struct xrt_plugin_iface)` grew by 64 bytes on 64-bit.

One more after them, now the last member: `uint32_t (*stereo_camera_get_calibration_generation)(inst,
index)` (`XRT_PLUGIN_IFACE_HAS_STEREO_CAMERA_CALIB_GENERATION`) — the plug-in moves it whenever
`stereo_camera_get_calibration` would return different numbers or a different source; the service
re-reads the calibration and moves the frames' `calibrationGeneration` (spec §9b).

Four more after it, now the last members (XR_DXR_stereo_camera v9 GPU frames; gated by `struct_size`,
no API bump; `XRT_PLUGIN_IFACE_HAS_STEREO_CAMERA_GPU_FRAMES`):

```c
xrt_result_t (*stereo_camera_get_gpu_caps)(inst, index, struct xrt_plugin_stereo_camera_gpu_caps *out);
xrt_result_t (*stereo_camera_set_delivery)(cam, uint32_t delivery, uint32_t flags);   // CPU / GPU, NEW_BUFFER_SET
xrt_result_t (*stereo_camera_take_gpu_frame)(cam, struct xrt_plugin_stereo_camera_gpu_frame *out);
void         (*stereo_camera_release_gpu_frame)(cam, uint64_t token);                // any thread, before close
```

They come as a set (`xrt_plugin_iface_has_stereo_camera_gpu_frames()`): a camera whose caps advertise
`XRT_PLUGIN_STEREO_CAMERA_GPU_PAIRS` can be switched by the runtime, and only by the runtime, to GPU
delivery. Its frames are then `XRT_PLUGIN_STEREO_CAMERA_FORMAT_GPU_PAIR` (no pixels); the runtime takes
each frame's per-eye buffers (AHardwareBuffer on Android), crop, turn, acquire fences and Y'CbCr model
and range, holds at most `max_frames_out` of them, and gives each back exactly once, from any thread,
before it closes the camera. `NEW_BUFFER_SET` (implied by any change of delivery and by `set_mode`)
stops all writes into buffers handed out so far before the call returns. Rules: [spec
§9c](../specs/extensions/XR_DXR_stereo_camera.md#9c-plug-in-contract-spec-v9-gpu-frames--in-xrt_pluginh).
`tests_stereo_camera` pins the order and the descriptor layout (112 bytes on 64-bit).

## Aux surface — separate from the iface

Logging, debug-variable tracking, frame metrics, Perfetto tracing, and unique-ID generation are **not** plumbed through this iface. Plug-ins reach them by linking the runtime DLL's import library (`DisplayXRClient.lib`) and getting `__declspec(dllimport)`'d symbols. See [ADR-019](../adr/ADR-019-vendor-plugin-aux-boundary.md) for the rationale.

In practice your plug-in's CMakeLists looks like:

```cmake
target_compile_definitions(DisplayXR-MyVendor PRIVATE XRT_USING_RUNTIME_DLL)
target_link_libraries(DisplayXR-MyVendor PRIVATE
    $<TARGET_LINKER_FILE:${RUNTIME_TARGET}>    # DisplayXRClient.lib
    xrt-interfaces aux_util aux_os aux_math    # for non-exported helpers
)
```

And in any plug-in TU:

```c
#include "aux/util/u_logging.h"

void my_plugin_init(void) {
    U_LOG_W("plug-in version 1.0.0 init");  // resolves to DisplayXRClient.dll
}
```

### Log levels — the one rule that matters

**Never call `U_LOG_W` (or `U_LOG_E`) on a per-frame path.** A plug-in shares the
application's log file, so a warning on a hot path becomes a flood at frame rate:
observed twice in shipping plug-in code, once at ~22 Hz producing 6,429 lines /
1.17 MB in six minutes, and once as ~2,900 lines in 14 seconds while a window
handle was being re-matched. Both were real hot-path I/O, and both buried
everything else in the log at the moment someone needed to read it.

The example above is correct precisely because init runs once.

- `U_LOG_W` / `U_LOG_E` — one-off init, error and lifecycle events **only**.
- `U_LOG_I` and below — anything recurring, and throttle it as well.
- For a condition that can persist across many frames (a lost window, a
  disconnected tracker, an unavailable device), log the **first occurrence** and
  then a **count on recovery**. That turns a flood into a signal, and it is the
  shape to reach for whenever a per-frame `U_LOG_W` feels tempting.

This is the same convention the runtime holds itself to — see
[debug logging](debug-logging.md).

## Related

- [Vendor plug-in onboarding](../guides/vendor-plugin-onboarding.md) — high-level guide for building + shipping a plug-in
- [Plug-in discovery spec](../specs/runtime/plugin-discovery.md) — registry / manifest formats, env-var overrides
- [ADR-019](../adr/ADR-019-vendor-plugin-aux-boundary.md) — vendor / aux boundary rationale
- [`xrt_plugin.h`](../../src/xrt/include/xrt/xrt_plugin.h) — the C ABI header itself
