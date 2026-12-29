# sim_display Integration

`sim_display` is the reference simulation vendor that ships with DisplayXR. It renders to a normal 2D window using side-by-side / anaglyph / blend modes, so contributors can develop and test the runtime without 3D-display hardware. It also serves as the canonical example of a minimal display processor implementation.

## Source layout

`src/xrt/drivers/sim_display/`:

| File | Purpose |
|---|---|
| `sim_display_device.c` | Device enumeration + init |
| `sim_display_interface.h` | Public driver interface |
| `sim_display_macos.m` | macOS-specific window setup |
| `sim_display_monitor_geometry.{h,c}` | Which real monitor the simulated panel adopts (pure; desktop Linux) |
| `sim_display_processor.c` | Base display processor (mode logic) |
| `sim_display_processor_d3d11.cpp` | D3D11 DP variant |
| `sim_display_processor_d3d12.cpp` | D3D12 DP variant |
| `sim_display_processor_gl.c` | OpenGL DP variant |
| `sim_display_processor_metal.m` | Metal DP variant |
| `sim_display_webcam.c` | The DEPRECATED `WEBCAM_TRACKING` alias (#1855): process glue only (refcounted tracker for the DPs, eye override, advertised caps, camera claim). The tracker core it runs lives in `../sim_tracking/` (`sim_webcam_*`: geometry + smoothing, capture worker, host-agnostic source + settings seam; `sim_face_*`: the estimator slot — `_none` by default, `_onnx` + `sim_webcam_onnx.cmake` with `XRT_SIM_WEBCAM_ESTIMATOR=onnx` — and YuNet pre/post-processing) |
| `shaders/` | Side-by-side / anaglyph compositing shaders |

## Rendering modes and the 3D mode

Like every display driver, sim_display shows apps **two rendering modes**
([ADR-065](../../adr/ADR-065-two-runtime-rendering-modes.md)), but it declares its **full list**
and the runtime keeps all of it as the sizing envelope
(ADR-066 (design PR #2792) C1):

| Slot | Mode |
|---|---|
| 0 | 2D — one view, full resolution (never configurable) |
| 1 | the screen's **3D mode**: one entry of the list below |

**The 3D mode applies live.** Change it and every running app (in-process or IPC) is remapped
within about a second: same slot index, no swapchain recreation, no restart. The app gets
`XrEventDataRenderingModeTableChangedDXR` and re-reads the table. Who decides it, first match wins:

1. the per-screen choice — `displayxr-cli dp mode set <name> --screen <key>` (per user, or
   `--machine`); what the Dashboard's "3D mode" picker writes. `dp mode list` shows the choices;
2. sim_display's own default, its `OUTPUT` setting (`displayxr-cli dp set sim-display OUTPUT
   <value>`), also live;
3. with neither: **Same as 2D**.

**The device starts in slot 1, and the app picks its mode** ([ADR-065](../../adr/ADR-065-two-runtime-rendering-modes.md)
Amendment 1): sim_display no longer decides an app's start mode. Like every hardware driver it
starts in its 3D slot, and an app that wants 2D asks for it (`xrRequestDisplayRenderingModeDXR`),
or the user presses **V** / **0**. With the default Same-as-2D config slot 1 is one full-resolution
view, so a PC with no 3D display still shows a normal picture.

| Setting | Default | Meaning |
|---|---|---|
| `OUTPUT` | `default` | The default 3D mode for a screen with no per-screen choice, applied live: `default` / `same_as_2d` (aliases `2d`, `passthrough`), `anaglyph`, `sbs`, `squeezed` (`squeezed_sbs`), `interlaced`, `blend`, `quad` (see below). |
| `START_3D` | `0` | **Deprecated, no effect** (ADR-065 Amendment 1): the device always starts in slot 1. Logs one WARN when set. |
| `FORCE_MODE` | `-1` | Developer pin: `0` (2D) or `1` (slot 1), held against every request from every app. Any other value is ignored with a WARN. |

Set them with `displayxr-cli dp set sim-display <KEY> <value>` (per user), or
`DXR_DP_SIM_DISPLAY_<KEY>` in the hosting process's environment; the legacy
`SIM_DISPLAY_<KEY>` names (`SIM_DISPLAY_OUTPUT`, `SIM_DISPLAY_START_3D`,
`SIM_DISPLAY_FORCE_MODE`) still work for one release.

**Behaviour change (ADR-066, 2026-11-23).** The default 3D mode was anaglyph and is now **Same as
2D**: most apps ask for 3D at start, and an anaglyph on an ordinary screen reads as broken, so a 3D
look is chosen on purpose. `OUTPUT=2d` / `passthrough` used to mean "anaglyph, start in 2D"; they
are now aliases of Same as 2D.

**Behaviour change (ADR-065 Amendment 1, 2026-11-26).** The device used to start in 2D unless
`START_3D=1`; it now starts in slot 1 and the app decides. `START_3D` is a deprecated no-op.

The declared list (choice names are what `dp mode set` takes; labels are what apps enumerate):

| Choice name | Label (`modeName`) | `OUTPUT` | Views | Per-view scale | Tiles |
|---|---|---|---|---|---|
| `same_as_2d` (default) | Same as 2D | `default` | 1 | 1.0 x 1.0 | 1x1 |
| `anaglyph` | Anaglyph | `anaglyph` | 2 | 0.5 x 0.5 | 2x1 |
| `cropped_sbs` | Cropped SBS | `sbs` | 2 | 0.5 x 0.5 | 1x2 |
| `squeezed_sbs` | Squeezed SBS | `squeezed` | 2 | 0.5 x 1.0 | 2x1 |
| `interlaced` | Interlaced | `interlaced` | 2 | 0.5 x 0.5 | 2x1 |
| `blend` | Blend | `blend` | 2 | 0.5 x 0.5 | 2x1 |
| `quad` | Quad | `quad` | 4 | 0.5 x 0.5 | 2x2 |

**Same as 2D** is a *passthrough* 3D entry (`XRT_RENDERING_MODE_FLAG_3D_PASSTHROUGH`): the app is
in its 3D slot, the screen shows one sharp full-resolution view, and the lens state stays 2D
(`hardwareDisplay3D` false). It is position-preserving, like anaglyph, interlaced and blend, so
display zones compose with it.

**`quad` is an inspection kind, declared only at start-up (interim rule).** A 4-view entry in the
declared list would make every `PRIMARY_MULTIVIEW_DXR` session locate 4 views on a box with no 3D
display, and an app that submits only the active count would be refused at the default
`DXR_UNDER_SUBMIT`. So Quad is part of the envelope only when it is the 3D mode at start-up — `OUTPUT=quad`, or the
screen's stored `dp mode set quad` choice (then it behaves as before); otherwise it is listed last
as start-up-only (`XRT_RENDERING_MODE_FLAG_START_UP_ONLY`) and `dp mode list` reports it
`applies: restart_app`. `dp mode set quad` then **stores** the choice and exits 0 ("stored; applies
the next time the app starts"): running apps keep drawing their current 3D mode (`mode_3d.active`),
`mode_3d.setting` is `quad`, and the next start declares Quad for that screen. In that started
instance `mode_3d.active` is `quad` and its row reads `applies: now` with a null reason; every other
entry is `now` too (the located view count stays 4, so switching away from Quad and back is live).
A stored name the driver does not list is reported with a top-level `mode_3d.reason` and cleared by
`dp mode reset --screen <key>`. A stereo session (`PRIMARY_STEREO`, every legacy app, the engine
plug-ins, the browser) cannot fill four tiles: the session-begin floor drops it to 2D, a request
for slot 1 is denied, and a live switch to Quad while it is in 3D floors it to 2D with an index
1 → 0 event. A `PRIMARY_MULTIVIEW_DXR` session fills all four. To hold a stereo app in Quad anyway
(the under-submit path), pin it: `OUTPUT=quad FORCE_MODE=1`. Whether Quad stays out of the default
list is the project lead's decision (ADR-066 open question 2).

**Tracking.** With `TRACKING=1` (or webcam tracking) every 3D entry is marked tracked; slot 0
never is. The per-entry decision goes through one seam (`sim_display_entry_tracked()`), which the
per-screen tracking setting (ADR-066 Part B) will drive.

The kinds draw as follows:

- **Side-by-side (SBS)** — left view in left half, right view in right half.
- **Same as 2D** — the first view at full resolution (the default 3D mode).
- **Anaglyph (red/cyan)** — for use with red/cyan glasses (`OUTPUT=anaglyph`, or
  `dp mode set anaglyph`): red from the left view, green and blue from the right one. Without glasses that reads as
  red and cyan fringes, wider the further content sits from the display plane.
  In a transparent session (Vulkan) a transparent app keeps one silhouette over
  the desktop: the output alpha is where **both** views cover (#2121), so the
  strip of a silhouette's edge that only one view covers shows the desktop
  instead of a red or cyan copy. A feature thinner than its disparity (a line
  well off the display plane) vanishes the same way. An opaque session keeps the
  alpha of either view, so an opaque app that writes alpha 0 keeps its colours.
- **Squeezed SBS** — the two views side by side at full height, placed as-is.
- **Quad** — four views in a 2x2 grid.
- **Blend** — the two views mixed 50/50, for quick visual sanity checks.
- **Interlaced** — 1-pixel-period column interlace: view 0 on even panel
  columns, view 1 on odd, both sampled at the same UV. The only
  phase-sensitive kind — see the next section.

`sim_display_modes.h` holds the table of kinds and the start-up rule (pinned by
`tests/tests_sim_display_modes.cpp`); `sim_display_processor.c` has the per-kind
dispatch and `shaders/` the compositing kernels.

## Panel geometry

The simulated panel takes the pixel size and physical size of a real monitor,
so the display-info pixel density matches the screen the window actually lands
on. Built-in defaults (1920x1080 px, 0.344x0.194 m) apply only when nothing can
be detected.

| Platform | Pixels | Physical size |
|---|---|---|
| Windows | Primary monitor's current mode (`EnumDisplaySettingsW`, true pixels at any DPI awareness; #369) | default |
| macOS | Main display's backing pixels | `CGDisplayScreenSize` |
| Desktop Linux | The connector's **device** mode (DRM sysfs `modes`), else the desktop mode | EDID millimetres |

On desktop Linux the monitor records come from `os_display_edid_enumerate`
(aux_os, statically linked into the plug-in): the same RandR <-> DRM-sysfs join
the plug-in loader logs as `monitor N output=... connector=...`. The picked
monitor is the **primary** one; with no X server (pure Wayland, where DRM-only
records carry no primary flag) it is the **internal panel** (`eDP` / `LVDS` /
`DSI` connector); else the first. Device pixels, not the scaled logical size,
because the service window presents device pixels 1:1: on the ds1-linux laptop
(eDP-1, 2880x1800, 300x190 mm EDID, 167 % desktop) the panel is 2880x1800 /
0.300x0.190 m, not 3456x2160 and not 1920x1080. A one-shot WARN names the pick:

```
sim_display: adopting monitor 0 (primary) output='eDP-1' connector='card1-eDP-1'
  2880x1800 px (connector mode) 300x190 mm -> panel 2880x1800 px, 0.300x0.190 m
```

`SIM_DISPLAY_PIXEL_W` / `SIM_DISPLAY_PIXEL_H` / `SIM_DISPLAY_WIDTH_M` /
`SIM_DISPLAY_HEIGHT_M` each still win over the detected value, per variable.
The nominal viewer (`SIM_DISPLAY_NOMINAL_Z_M`, default 0.60 m; 10 cm eye
height) is not derived from the panel size on any platform.

Per-monitor descriptions (multi-screen, `get_display_info_for_monitor` /
`create_dp_vk_for_screen`) already used each monitor's own EDID mm and device
mode; this is the head device's (the system-default panel's) geometry.

## What sim_display does NOT validate — weave geometry

With the one exception of **interlaced** (below), none of the output modes
above is column-interlaced, so **none of them is sensitive to the woven
texture's exact physical pixel size, or to where that texture lands on the
panel**. A fullscreen triangle renders correctly at any size and any offset, so
sim_display produces a plausible image whether or not the geometry is right.

A real lenticular weaver is sensitive to both. Its interlacing phase is a
function of the target's absolute physical-pixel origin, and any resample
between the woven texture and scanout destroys the pattern outright — a
half-pixel error is visible.

What is fatal is the *resample*, not the scale setting as such. A desktop at
non-100% scale is the usual way to get one, and it is also the usual way to get
a wrong origin, because the geometry the display server reports is then in
logical rather than device pixels (#1596). But a surface that declares a buffer
equal to the region the compositor paints it into still reaches scanout 1:1 on a
scaled desktop, which is why desktop Linux now measures the buffer against its
destination and refuses to weave when they differ, rather than gating on the
scale factor (#1595, `vk_linux_update_surface_not_1to1`).

So a green sim_display run establishes plug-in discovery, the display-processor
path, session and swapchain creation, the frame loop, and that the compositor
hands the DP an atlas. It establishes **nothing** about geometric correctness.
Do not conclude from it that weaving will work.

### `SIM_DISPLAY_OUTPUT=interlaced` — making size and phase errors visible

`SIM_DISPLAY_OUTPUT=interlaced` is a phase-sensitive *proxy* for a lenticular
weave. The output pixel at panel column `X` shows view 0 when
`(X + phase) % 2 == 0` and view 1 otherwise, both sampled at the same
normalized UV — position-preserving like anaglyph, not a rearranging layout
like SBS. `phase` is the weave target's panel-relative X origin
(`canvas_offset_x`, as handed to `process_atlas`).

That gives it the same two failure modes as the real thing:

- **Any resample** — a mis-sized swapchain, a compositing display server
  scaling the surface, a buffer declared in logical rather than device pixels —
  smears the alternating columns into flat grey or a moire beat. A correct 1:1
  path stays crisp at any desktop scale.
- **A wrong origin** flips which eye lands on the even columns, so the image
  goes pseudoscopic (inverted depth) rather than merely shifting.

`SIM_DISPLAY_INTERLACE_PERIOD=N` widens the stripes to `N` pixels so the
pattern — and the phase shift as the window moves — is visible by eye. The
default is 1, because 1 is what a lenticular actually needs and what makes the
mode sensitive.

It is still a proxy. There is **no lens model** here: no slant, no pitch, no
per-view crosstalk, no per-vendor calibration. Interlaced can show you that the
geometry is wrong; it can never show you that a real vendor weave is right.
That still needs vendor hardware, or a measurement that is itself
phase-sensitive.

Backend support: implemented on the **Vulkan** and **OpenGL** display
processors. The **D3D11**, **D3D12** and **Metal** processors fall back to
anaglyph and log a one-shot warning — they share a shader-constant-buffer
layout that the phase would have to be threaded through, which has not been
done yet.

`SIM_DISPLAY_STRICT_PANEL=1` narrows that gap. It makes the Vulkan DP report,
whenever the geometry changes, the weave target it received against the panel
dimensions the driver declared (`SIM_DISPLAY_PIXEL_W`/`SIM_DISPLAY_PIXEL_H`),
plus the canvas rect the compositor asked for:

```
sim_display STRICT PANEL (#817): weave target 2880x1800, panel 2880x1800 (0.300x0.190 m)
  — target is EXACTLY panel-sized (a real weaver gets 1:1 pixels)
sim_display STRICT PANEL (#817): canvas offset (0,0) size 0x0 (panel origin);
  atlas view 1440x900 grid 2x1. ...
```

Because `SIM_DISPLAY_PIXEL_W/H` propagates all the way through (app window →
swapchain → atlas → weave target), this lets a target panel's exact geometry be
staged and verified before that hardware exists.

Two limits are worth stating plainly. The audit compares the target against the
**declared** panel, which is not the same as the **physical** panel — under a
scaled desktop the two diverge, and only the runtime's own desktop-rect resolver
(`display_desktop_rect_is_panel`, surfaced to apps as `isPanelConfirmed`) sees
it. And sim_display implements no `set_present_origin` slot at all, so in every
mode *except* interlaced a phase error is invisible in what it draws — the
audit reports the offset, and the interlaced output is what actually reacts to
it. The option is diagnostic only; it never changes what is rendered.

## Eye tracking

By default sim_display has **no tracker**: it advertises no eye-tracking mode,
leaves every rendering mode untracked, and its display processors report the
nominal viewer with `is_tracking = false`. Two opt-in environment toggles change
that. The MANAGED/MANUAL contract they follow is in
[`docs/specs/vendor/eye-tracking-modes.md`](../../specs/vendor/eye-tracking-modes.md);
the advertisement rules are in ADR-022 (Amendment 1).

- `TRACKING` = 1 (+ `TRACKING_PERIOD_MS` = N): a synthetic MANUAL tracker for
  exercising the tracking-state event. The positions stay nominal.
- `WEBCAM_TRACKING` = 1: real head tracking from a plain webcam (MANAGED),
  described below. **Deprecated (one release):** the tracker moved to the
  `sim-tracking` viewer-tracking provider as `SOURCE=webcam`.

Both are **settings** read through the host iface (ADR-054 decision 7, N3c):
`displayxr-cli dp set sim-display TRACKING 1` (per user; next session), or
`DXR_DP_SIM_DISPLAY_TRACKING=1` in the environment of the process loading the
runtime, which always wins. `dp options sim-display` lists every key with its
effective value and source. The former `SIM_DISPLAY_FAKE_TRACKING` /
`SIM_DISPLAY_WEBCAM_TRACKING` (and every other `SIM_DISPLAY_*`) environment
name keeps working for one release as an alias, with a deprecation WARN.

### Webcam eye tracking (#1855)

The goal is look-around on an ordinary monitor with no vendor hardware: a worker
thread reads a webcam, a face estimator finds the two pupils, and the viewer's
eye positions are reported in the panel's frame.

> **Moved: use `sim-tracking SOURCE=webcam`.** The tracker is now the
> `SOURCE=webcam` mode of the in-tree viewer-tracking provider
> (`docs/specs/runtime/tracking-provider-discovery.md` §8):
> `displayxr-cli tracking set sim-tracking ENABLE 1` +
> `displayxr-cli tracking set sim-tracking SOURCE webcam` (or
> `DXR_TRACKING_SIM_TRACKING_ENABLE=1 DXR_TRACKING_SIM_TRACKING_SOURCE=webcam`
> in the hosting process). Since ADR-066 Part B a user turns it on per screen
> instead: `displayxr-cli tracking set --screen <key> 3d` (or `always`); with
> `SOURCE` unset and `ENABLE` off the provider then uses the webcam, and
> `tracking list` says when it is unavailable ("no face estimator in this
> build" on the default build). The provider also publishes the camera-space
> measurement the camera-pose calibration consumes. The `WEBCAM_*` knobs below
> keep their names there (`DXR_TRACKING_SIM_TRACKING_WEBCAM_DEVICE`, …), and
> `WEBCAM_ESTIMATOR` (`auto` / `none` / `yunet-onnx`) is new in both hosts.
>
> sim_display's `WEBCAM_TRACKING` stays working for **one release** as a
> deprecation alias: it runs the same core (one copy of the code, reached through
> a `get_setting(key)` callback that sim_display satisfies from its settings
> shim), keeps today's behaviour — sim_display tracks, OWN-like, advertising
> MANAGED — and logs one WARN pointing to `sim-tracking SOURCE=webcam`. The
> rest of this section describes that shared core.

> **Status: the estimator is a developer opt-in.** Default and release builds
> carry none (`-DXRT_SIM_WEBCAM_ESTIMATOR=stub`), so setting the toggle there
> logs one WARN (`... no usable face estimator in this build ... camera NOT opened ...`)
> and nothing else changes: no camera opens and the advertised capability does
> not change. A build configured with `-DXRT_SIM_WEBCAM_ESTIMATOR=onnx` gets a
> real one, YuNet run through ONNX Runtime; see *Building the estimator* below.
> The estimator is one interface (`sim_tracking/sim_face_estimator.h`), so another
> one can replace it without touching anything around it.

Settings keys (the same in both hosts; sim_display also still honours the
legacy `SIM_DISPLAY_<KEY>` environment names for one release):

| Key | Default | Meaning |
|---|---|---|
| `WEBCAM_TRACKING` (sim_display only, deprecated) | unset | `1` turns the alias on. Unset means no thread, no camera, and the capture DLLs are never loaded. The provider's equivalent is `SOURCE=webcam` (+ `ENABLE=1`). |
| `WEBCAM_ESTIMATOR` | `auto` | `auto` = the estimator built into this binary; `none` = never open the camera; `yunet-onnx` = require that one (any name not built in WARNs once and does not track). |
| `WEBCAM_DEVICE` | first camera | A device index (`0`, `1`, …) or a case-insensitive substring of the camera's name. |
| `WEBCAM_HFOV_DEG` | `70` | The camera's horizontal field of view. Distance accuracy depends on this value, so set it from the camera's spec sheet. |
| `WEBCAM_OFFSET_MM` | `0,0,0` | The camera position relative to the top-centre of the panel's active area, as `x,y,z` in mm (+x right, +y up, +z towards the viewer). A typical bezel camera is about `0,8,0`. |
| `WEBCAM_IPD_MM` | `63` | The inter-pupillary distance prior that the depth estimate uses. |
| `WEBCAM_MIRROR` | unset | `1` if the source delivers a mirrored (selfie) image. Media Foundation does not. |
| `WEBCAM_MODEL` | next to the plug-in | `onnx` builds only: the path of the face model to load instead of the one copied next to the plug-in. It must be a YuNet export with dynamic input dimensions. |

**Pipeline.** The camera is captured through the runtime's existing UVC
source: Media Foundation on Windows, with the same backend as the
`XR_DXR_stereo_camera` UVC source, and the capture DLLs are delay-loaded.
Desktop Linux uses the same source's V4L2 backend (MJPEG decoded on the CPU
by libturbojpeg when it is installed, else a slower built-in decoder); the
webcam-tracking path itself has not been run against a Linux camera yet.
With the alias on, sim_display declares that webcam through
`get_claimed_cameras` (ADR-043 Amendment 5), so the service's UVC stereo
source never claims it. On the provider path (`SOURCE=webcam`) the provider
reports the camera in `describe().camera_key`, but the trunk does not yet fold
that into the claim set (tracking-provider spec, follow-up 8): do not also opt
the same webcam into `stereo-cameras.json`.
The tracker picks the capture mode closest to 640 px wide at up to 60 fps and
runs the estimator on every frame on its own thread. Each result is mapped,
smoothed with one-euro filters (the eyes' midpoint and the vector between them
separately, depth and that vector more heavily than x and y) and stored as the
latest state. The display
processors read that state through a mutex that is held only for a
small-struct update, so they never wait on the camera.

**Building the estimator.** Configure with
`-DXRT_SIM_WEBCAM_ESTIMATOR=onnx` (for example
`cmake -B build -DXRT_SIM_WEBCAM_ESTIMATOR=onnx`, or add it to the configure
line `build_windows.bat` runs). Configure then downloads two pinned files into
`<build>/_deps/sim_webcam/`, verifying each SHA256, and the plug-in builds copy
the runtime library and the model next to `DisplayXR-SimDisplay` and
`DisplayXR-SimTracking` (on Linux, into `_plugins/` too; `cmake --install` puts
both in the plug-in directory).
Nothing is committed, and default builds fetch nothing.

| What | Pinned source | Licence | SHA256 |
|---|---|---|---|
| ONNX Runtime 1.30.0, CPU, prebuilt | `github.com/microsoft/onnxruntime/releases/download/v1.30.0/`: `onnxruntime-win-x64-1.30.0.zip` / `onnxruntime-linux-x64-1.30.0.tgz` / `onnxruntime-osx-arm64-1.30.0.tgz` | MIT | `c6ba983b…ba949` / `a5ed5a3c…b3fd` / `6ebb5062…a7012` (full values in `sim_tracking/sim_webcam_onnx.cmake`) |
| YuNet face detector, `face_detection_yunet_2026may.onnx` (dynamic input shape) | `github.com/opencv/opencv_zoo/raw/26cc381e4d2594bb9f47a26eb8fd96c94a13660d/models/face_detection_yunet/face_detection_yunet_2026may.onnx` (opencv_zoo, from Shiqi Yu's libfacedetection.train) | MIT (`models/face_detection_yunet/LICENSE`) | `ebafce4e3c118d6554634be5c27ab333b4c047a9a8c3faf1d7cf93101c22f0f0` |

Only the headers, the one runtime library (`onnxruntime.dll`,
`libonnxruntime.so.1.30.0` or `libonnxruntime.1.30.0.dylib`) and ONNX Runtime's
`LICENSE` are extracted. The plug-in does **not** link ONNX Runtime. It loads it
on the worker's first frame, by full path from its own directory, so the
plug-in still loads when the library is missing, and Windows' own
`System32\onnxruntime.dll` (an older Windows ML copy) is never picked up. If the
library or the model is missing, the estimator reports itself unavailable with
one WARN, and the camera is not opened. If either fails to load, one WARN is
logged and every frame then counts as "no face". Inference never logs per
frame.

YuNet is a face *detector* that also returns five landmarks, two of them the
eye centres. It does not locate the iris, so the "pupils" are the eye centres.
For a viewer looking at the screen the difference is a millimetre or two, well
inside the depth error the IPD prior already adds. The frame's luma is reduced
to 320 px wide (aspect kept, padded to a multiple of 32) and copied into all
three input channels. The single most confident face with a score of at least
0.6 wins. On the win box a 640 x 480 frame takes a few milliseconds on two CPU
threads. The pre- and post-processing (`sim_tracking/sim_face_yunet.c`) has no
ONNX Runtime dependency, so `tests_sim_webcam_tracking` covers it in every build;
`tests_sim_tracking_webcam` drives the provider end to end on a synthetic camera.

Platforms: Windows x64, Linux x64 and macOS arm64 have pinned packages, and any
other platform fails at configure time. Only Windows has a working camera
source today, so the Linux and macOS builds compile and load the estimator but
do not track. **macOS camera permission:** there is no macOS capture backend yet
(`aux_os_uvc` builds stubs). When an AVFoundation backend lands, access is gated
by the hosting process's `NSCameraUsageDescription` + TCC grant — in-process
(both hosts today) that is the app's own permission; a standalone provider
process will need its own usage string (follow-up).

**Geometry.** The model is a pinhole camera mounted at the top-centre of the
panel (plus the offset) and looking straight out, with no tilt. Depth comes
from the pupils' pixel distance under the IPD prior:
`Z = f · IPD / d_px`, where `f = (W/2) / tan(hfov/2)`. Each pupil ray is then
scaled to that depth and expressed in the display frame, in metres, with the
origin at the panel centre. The output keeps the processor's view layout: one
view gets the midpoint, two views get the pair, and four views get the pair
32 mm below and above.

**Tracking loss (MANAGED).** If no face has been seen for more than 300 ms,
`is_tracking` goes false and the eyes ease back to the nominal viewer over
500 ms instead of jumping. When the face comes back, the eyes ease from
wherever the blend was to the tracked position over 300 ms. The per-screen
status (ADR-051) reports the tracker as RUNNING or DOWN, and its change
counter moves on every tracking edge.

**Accuracy expectations.** A single plain webcam gives about a centimetre
laterally at 60 cm. Depth is the weak axis:

- a 5 mm IPD error is about an 8 % depth error;
- a yawed head shortens the pupil distance and so reads farther away;
- a wrong field of view scales all three axes;
- camera tilt is not modelled, so a camera that looks down biases the height.

That is good enough for look-around parallax on anaglyph, SBS or interlaced
output. It does not replace a calibrated vendor tracker.

**Privacy.** The camera opens only when `WEBCAM_TRACKING` (alias) or
`SOURCE=webcam` (provider) is set. Under the alias it opens when the first
session display processor asks for eye positions and closes when the last such
processor is destroyed; under the provider it opens on the provider's `start()`
(on demand, the first time the trunk needs a viewer) and closes on `stop()`.
Neither opens it at plug-in load, so a process that never renders never opens it. sim_display logs one WARN
when the camera opens (name, mode, estimator) and one when it closes. Frames
never leave the worker: they are not stored, logged or sent anywhere. The
toggle is per process and is read from that process's own environment / the
store, so for the IPC path it has to be set on `displayxr-service`.

**Limits.**

- Only MANAGED is offered.
- Multi-screen segment display processors keep their nominal viewer, because
  the camera's pose is known relative to one panel only.
- On a machine that also has a vendor tracking camera, name the webcam with
  `WEBCAM_DEVICE`, because index 0 may be the vendor's camera.

## When to use

- Local development on machines without a 3D display
- CI builds and headless tests
- Reference implementation when writing a new vendor — `sim_display_processor.c` is the smallest complete DP implementation in the tree.

For the generic vendor contract, see [`docs/guides/vendor-plugin-onboarding.md`](../../guides/vendor-plugin-onboarding.md) and [`docs/specs/vendor/display-processor-interface.md`](../../specs/vendor/display-processor-interface.md).
