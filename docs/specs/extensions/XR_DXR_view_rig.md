# XR_DXR_view_rig

| | |
|---|---|
| **Name** | `XR_DXR_view_rig` |
| **Spec version** | 6 |
| **Header** | [`src/external/openxr_includes/openxr/XR_DXR_view_rig.h`](../../../src/external/openxr_includes/openxr/XR_DXR_view_rig.h) |
| **Type values** | `1004999140`–`143` ([registry](../../../src/external/openxr_includes/openxr/README.md)) |
| **Decision** | [ADR-024](../../adr/ADR-024-raw-vs-render-ready-views.md) (raw vs render-ready views, W7 of #396); spec 4: #2189; spec 5: camera-rig joints at the convergence plane; spec 6: follow navigation ([ADR-034 Amendment 9](../../adr/ADR-034-input-provider-plugins.md)) |

## 1. What it is

The app **declares** a view rig and consumes render-ready `XrView{pose, fov}`;
the runtime owns the view math. It never re-implements Kooima from raw eyes.
Two rigs match the two canonical pipelines:

| Descriptor | Pipeline | Tunables |
|---|---|---|
| `XrDisplayRigDXR` | display-centric: the canvas is a portal into the scene | `pose` (the virtual display plane), `virtualDisplayHeight` (m2v = this / canvas height), `ipdFactor`, `parallaxFactor`, `perspectiveFactor` |
| `XrCameraRigDXR` | camera-centric: an app camera whose frustum eye tracking perturbs | `pose` (the camera), `ipdFactor`, `parallaxFactor` (absolute), `convergenceDiopters`, `verticalFov`, `metersToVirtual` (spec 3). Choose `metersToVirtual` from the gain rule in §3, not from the framing |

Chain exactly one on `XrViewLocateInfo::next`, on every locate it should
drive (the rig is strictly per-locate). Out-of-range values are clamped with
a one-shot WARN, never rejected. Descriptors carry no clip parameters and no
placement: the runtime owns the canvas (window client area, texture sub-rect,
zone, runtime window).

`XrViewDisplayRawDXR` on `XrViewState::next` returns the raw inputs for aware
consumers that do their own math: the DP's per-view eyes in physical display
space, the display-plane pose, the effective canvas (pixels and metres), the
sample time and the tracker lock.

`xrSetWorkspaceViewRigDXR` is for the workspace controller only: it can
impose a rig on its clients' locates, which the service applies server-side.

## 2. Rig-scoped hand joints (spec 4)

**Problem.** `xrLocateHandJointsEXT` returns joints in its base space (LOCAL
= physical panel metres). The views of an app that declares a rig are in the
rig frame: scaled and placed at the rig pose. So without spec 4, joints and
views coincide only for an unscaled rig centred on the panel. That breaks
inline elements, posed or camera rigs, and any scaled canvas. Re-deriving the
rig transform app-side would break the "declare, never compute" rule this
extension exists for.

**Rule.** The descriptor an app chains on `XrViewLocateInfo::next` may also be
chained on **`XrHandJointsLocateInfoEXT::next`**. The runtime then returns
each joint in the **rig frame**, applying exactly the transform the views get
for that descriptor:

| | Position | Radius, linear velocity | Orientation, angular velocity |
|---|---|---|---|
| Display rig | display space → canvas frame (minus the canvas centre, inverse canvas orientation) → × `perspectiveFactor` × `virtualDisplayHeight` / canvas height → placed at `pose` | × the same factor | rotated by `pose` × inverse(canvas orientation) × inverse(display plane) |
| Camera rig (spec 5) | canvas frame → × `V / canvas height` → placed on the **glass plane**: `pose` moved `1 / convergenceDiopters` along the camera's forward (−Z) axis, so the physical glass sits at zero parallax. `V = 2 · tan(verticalFov / 2) / convergenceDiopters` is the camera's virtual screen height at that plane | × `V / canvas height` | as above |
| Camera rig, `convergenceDiopters` = 0 | no glass plane at infinity: the spec-4 mapping, × `metersToVirtual` about the nominal viewer plane (`z` − nominal z) → placed at `pose` | × `metersToVirtual` | as above |
| Nothing chained | base-space metres, unchanged | unchanged | unchanged |

- The eye-pair tunables (`ipdFactor`, `parallaxFactor`) act on the eye pair, not
  on points, and do not apply. Under a camera rig `metersToVirtual` scales the
  eye, not the glass, so it does not move a joint either (except at infinite
  convergence).
- **Why the glass, not the viewer, anchors a camera rig (spec 5).** A hand
  touching the glass must show at zero parallax, over the pixel it covers —
  what the viewer actually sees — and that is how a display rig has always
  behaved: its glass is its `pose`, scaled by `virtualDisplayHeight` / canvas
  height. The camera rig's equivalent display rig is the shared core's
  camera → display conversion (`dxr_view_rig_camera_to_display`, the one a rig
  toggle uses): plane at the convergence distance, `virtualDisplayHeight = V`.
  Joints take exactly that plane and height with `perspectiveFactor` 1, so they
  can never disagree with the frustum the views get. Spec 4 instead mapped the
  joint as an eye — `metersToVirtual` about the nominal viewer — which put the
  glass at the **nominal viewer distance** (e.g. 0.6 m) in front of the camera
  at metric scale. In a camera-centric scene with convergence 0.5 and a
  ≈ 0.58 m virtual screen on a 0.19 m-tall panel, a hand in front of the glass
  rendered 6–10 cm behind zero parallax and about 3× too small.
- The rig `pose` is taken in `XrHandJointsLocateInfoEXT::baseSpace`. For views
  it is taken in `XrViewLocateInfo::space`, so use the same space for both.
- Hands stay rig-relative (ADR-034 Amendment 2: they follow the rig, never head
  parallax). The transform here is the app's *declared* rig: exactly the frame
  its views are in.
- One implementation: the point mapping is the shared `displayxr-common`
  core's eye mapping for an eye at the joint, with the eye-pair factors neutral
  (`m_view_rig_point.h`) — for a camera rig, through the core's own
  camera → display conversion. `tests_view_rig_point` pins it bit-for-bit
  against the core across a sweep of canvases, poses and tunables.
- **Display-relative (`RIG_LOCAL`) hand sources are canvas-relative**
  ([ADR-034 Amendment 7](../../adr/ADR-034-input-provider-plugins.md),
  2026-11-03; runtime spec: `input-provider-discovery.md` §4b.4). For such a
  source in a session that owns its canvas (an external window), the joint's
  display-plane pose `L` is read as fractions of the physical display height
  and applied to the canvas: the canvas-frame point fed to the row above is
  `s · L` with `s` = canvas height / physical display height, origin at the
  canvas centre, instead of `L` minus the canvas centre; radius and linear
  velocity are scaled by `s` as well, before the rig's own factor; orientation
  is unchanged. A hand on the scene full screen stays on it in a window, at the
  window's scale. A full-display canvas (`s` = 1, centred) is unchanged, and so
  is every session with no canvas of its own; stage-anchored hand sources keep
  the row above as written.

**Which canvas — joints are consistent with the most recent view locate.** The
canvas and the physical display plane come from the session's most recent
`xrLocateViews`: the one the runtime resolved for those views, through the
same helper (`locate_resolve_canvas`). That covers window, zone, the #499
portrait swap, and the majority segment of a stereo window split across
screens. In service mode it is the canvas the **service** resolved for that
locate, carried back in the view reply (`ipc_view_rig_canvas`, stamped with
the locate's predicted display time). It is never re-derived from window
rects in the app.

**Staleness is the consumer's contract, not bounded by the runtime.** The
runtime does not refuse or re-resolve an old canvas: joints follow the most
recent view locate, however long ago it ran. A consumer whose canvas can move
(window drag, zone rect, layout animation) must call `xrLocateViews` before
`xrLocateHandJointsEXT` **every frame**. The runtime logs the canvas age once
per verdict change per session.

So locate views before joints in a frame. Before a session's first view
locate, the runtime uses the session's own canvas in-process, and the full
display in service mode. The display plane is re-expressed in the joint
locate's base space at the joint time.

**Gate on the spec version, not on the extension's presence.** A runtime
older than spec 4 ignores a rig chained on `XrHandJointsLocateInfoEXT` and
returns base-space joints with no error. A consumer must read `XR_DXR_view_rig`'s
`extensionVersion` from `xrEnumerateInstanceExtensionProperties` and rely on
rig-frame joints only when it is **≥ 4**; below that, keep joints in base space
or skip rig-scoped hand features. **Camera rigs need ≥ 5**: a spec-4 runtime
(v2.47.1 – v2.59.x) returns camera-rig joints about the nominal viewer at
`metersToVirtual` scale (see above). Against spec 4, either chain only display
rigs and map camera-rig joints app-side with the spec-5 rule, or accept the old
placement. Display-rig joints are identical in 4 and 5.

**`RIG_LOCAL` action spaces follow.** A session that declares a rig sees the
display-relative (`RIG_LOCAL`) plane where the rig puts the physical plane
(`input-provider-discovery.md` §4b.4) — computed by the same point mapping. So
under a camera rig at spec 5 that plane, and the controllers and descriptor-less
hands placed on it, sit at the convergence plane rather than the nominal viewer
distance; they stay metric (unscaled), as under a display rig.

## 3. Camera-rig gain: `metersToVirtual`, `convergenceDiopters` and `verticalFov` (#2422)

**The gain.** A camera rig magnifies the viewer's physical angles and
disparity by one number:

```
f = metersToVirtual × convergenceDiopters × N
```

`N` is the nominal viewer distance the display reports, in metres. The
runtime takes the display's eye (tracked, or its nominal viewer when nothing
is tracked) relative to the **canvas centre**, multiplies its offset by
`metersToVirtual` and places it in the camera frame (the canvas-centre eye
`(0, 0, N)` maps to `pose`). It then shears the frustum by that offset times
`convergenceDiopters`. An eye `y` metres off the canvas axis sees the frustum
centre turned by `atan(f·y/N)`; the physical angle is `atan(y/N)`.

- **`f = 1` is angle-true.** A viewer offset keeps its physical angle, and the
  disparity matches what the physical window would show.
- **`f > 1` is a gain.** Head-motion parallax and disparity are both
  multiplied by `f`. The runtime does not clamp `f` for a chained rig.
- **`verticalFov` is not a scale.** It sets only the base frustum
  half-tangent, `tan(verticalFov/2)`. It does not enter `f`, and nothing the
  eye moves through is sized by it.

The display rig needs no such rule. It scales the eye and the canvas by the
same `virtualDisplayHeight / canvas height`, so it is angle-true by
construction. Converting a camera rig into a display rig carries `f` into the
display rig's `ipdFactor` and `parallaxFactor`. The full mapping between the
two rigs, in both directions, is §4.

### Choosing `metersToVirtual`

Derive it from the convergence distance, not from the framing:

```
metersToVirtual = 1 / (convergenceDiopters × N)        → f = 1
```

It maps the nominal distance `N` onto the convergence distance, so the
viewer-to-window geometry becomes a uniformly scaled copy of the
camera-to-convergence-plane geometry. The app's `verticalFov` still frames the
convergence plane exactly as the app asked.

The tempting value is the **framing scale at the convergence plane**, the
world height of the frustum there divided by the window height:
`2·tan(verticalFov/2) / (convergenceDiopters × canvas height)`. That is the
display rig's meaning of a metres-to-world scale. On a camera rig it gives
`f = tan(verticalFov/2) / tan(canvas vFOV/2)`, where the canvas vFOV is the
angle the window subtends from `N`. A wide app framing on a small window
therefore multiplies every angle, and it looks as if `verticalFov` lifts the
eyes.

### The axis is the canvas, not the viewer

The camera axis is the canvas normal through the canvas centre. Most displays
report a nominal viewer above the window centre, so even at `f = 1` the eye
sits `metersToVirtual × y` world units above `pose` and sees the frame centre
`atan(y/N)` below the camera axis. At `f = 1` that is the true viewing angle,
which is correct for a portal, but it is not "the app camera is the viewer".

An app that wants the nominal eye **on its camera axis** should chain
`XrDisplayRigDXR` instead:

| Field | Value |
|---|---|
| `pose.position` | the glass point: the camera position moved `1 / convergenceDiopters` along the camera's forward axis |
| `pose.orientation` | the camera orientation pitched up by `atan(viewerY / viewerZ)` about its local X axis |
| `virtualDisplayHeight` | `2·tan(verticalFov/2) / convergenceDiopters`, the frustum height at the glass point |
| `ipdFactor`, `parallaxFactor`, `perspectiveFactor` | 1 |

`viewerY` and `viewerZ` are the nominal eye relative to the canvas centre
(the raw eyes of `XrViewDisplayRawDXR`, rebased by `canvasRectPx`). The
direction from the glass point to the nominal eye is then the camera's
backward axis, and the app's framing holds at the glass point.

### Worked example (#2422)

A window 0.1049 m tall on a display that reports its nominal viewer at
`(0, 0.10, 0.60)` m, so `N = 0.6` m and the window subtends about 10°. The app
frames 40° (`verticalFov`) with the convergence plane at 375 cm
(`convergenceDiopters = 1/375` per cm).

| `metersToVirtual` | `f` | nominal eye vs. camera | frustum `tan` up / down | frame centre below the camera axis |
|---|---|---|---|---|
| 2601 cm/m (framing scale at the glass) | 4.16 | 260 cm along the camera's up axis (2.56 m above it in world space for a camera pitched 10.4° down) | −0.330 / 1.058 | 34.7° |
| 625 cm/m (`1 / (convergenceDiopters × N)`) | 1 | 62.5 cm along the camera's up axis | 0.197 / 0.531 | 9.46°, the true viewing angle |

With the first value the whole frustum lies below the camera axis, and
parallax and disparity run at 4.16 times the physical window. With the second
the 40° framing holds at the glass and the eye looks down at the real 9.46°.

To put the eye on the camera axis instead, use the display rig above:
`pose` at the glass point pitched up 9.46°, `virtualDisplayHeight` =
2 × 375 × tan 20° = 272.98 cm. The nominal eye then lands on the camera's
axis about 12 m behind the camera. That is a telephoto view that keeps the
40° framing at the glass.

## 4. One view state, two rigs: the correspondence

The display rig and the camera rig are two ways of writing the **same** set of
off-axis views. Any display rig has an exact camera-rig equivalent, and any
camera rig whose convergence is not at infinity has an exact display-rig
equivalent: for every viewer position the two produce the same eye poses and
the same frusta. An app (or a tool that decides the rig for a page) can
therefore switch rig with no visual change, and can move from one rig's
settings to another's as a continuous change of a few numbers instead of a cut.

The reference implementation is `displayxr-common`, `include/dxr_view_math.{h,c}`:
`dxr_view_rig_display_to_camera`, `dxr_view_rig_camera_to_display`,
`dxr_rig_toggle` and `dxr_rig_transition`. The runtime's `qwerty` driver uses
them for its rig toggle. This section is the contract they implement.

### Inputs

| Symbol | Meaning |
|---|---|
| `H` | physical height of the **canvas**, in metres (the window client area, texture sub-rect or zone the views are for; not the panel) |
| `N` | the display's nominal viewer distance, in metres (`XR_DXR_display_info`) |
| `t_phys = H / (2N)` | the half-tangent of the angle the canvas subtends from the nominal viewer |

### The mapping

| Display rig | | Camera rig |
|---|---|---|
| `pose` (the virtual display plane) | ⇄ | `pose` (the camera): the same orientation, `D` in front of the plane along its `+Z` |
| `virtualDisplayHeight` (`vH`) | ⇄ | `convergenceDiopters = 1 / D` |
| `perspectiveFactor` (`p`) | ⇄ | `verticalFov`, by `tan(verticalFov / 2) = t_phys / p` |
| `ipdFactor`, `parallaxFactor` | ⇄ | `ipdFactor`, `parallaxFactor`, scaled by the gain `f` of §3 |

with one shared scale, the display rig's **eye scale**

```
es = p × vH / H          (world units per metre of viewer motion)
D  = es × N              (the convergence distance, in world units)
```

**Display → camera** (always exact):

```
tan(verticalFov / 2) = t_phys / p
convergenceDiopters  = 1 / (es × N)
metersToVirtual      = 1
ipdFactor            = ipdFactor_display × es
parallaxFactor       = parallaxFactor_display × es
pose                 = display pose, moved es × N along its +Z
```

`metersToVirtual` is redundant with the two factors (all three only scale the
eye in the modelview), so the conversion emits the canonical
`metersToVirtual = 1` and carries the eye scale in the factors. That is what
makes a display → camera → display round trip return the original numbers
exactly, however often it is repeated.

**Camera → display** (exact for any convergence short of infinity):

```
p              = t_phys / tan(verticalFov / 2)
vH             = 2 × tan(verticalFov / 2) / convergenceDiopters
f              = metersToVirtual × convergenceDiopters × N        (the gain of §3)
ipdFactor      = ipdFactor_camera × f
parallaxFactor = parallaxFactor_camera × f
pose           = camera pose, moved es × N back along its −Z      (es = p × vH / H)
```

`vH` is the height of the camera's frustum at the convergence plane: what the
camera frames there is what the display rig's portal shows. `f` appears
because the display rig ties eye separation to the convergence distance through
`es`, while the camera rig sets them independently; the factors absorb the
difference.

### Limits

- **Convergence at infinity (0 diopters) has no display-rig equivalent.** The
  portal would be infinitely far and infinitely tall. Converters clamp
  `convergenceDiopters` to a small positive value; a caller should treat such a
  rig as camera-only.
- **A gain `f > 1` asks for factors above 1.** That is a camera rig converged
  nearer than its display-compatible distance. The display rig's documented
  factor range is `[0, 1]`, so a caller that clamps there falls short of exact.
  `f ≤ 1` (convergence at or beyond the compatible distance, the common case)
  is always exact.
- **`H` and `N` are needed.** A consumer that cannot read them (an environment
  that does not expose the nominal viewer or the canvas's physical size) cannot
  convert. It can still declare either rig.
- **The camera axis is the canvas normal** (§3, *The axis is the canvas, not
  the viewer*). A consumer that re-centres the eyes on its own camera after
  the locate must apply the same correction on both sides of a conversion, or
  blend it across a transition.

### Reading a camera rig as a display rig

Because of the mapping, "use the author's camera" and "use the viewer's true
perspective" differ in two numbers only. Written as a display rig, a camera rig
is the same portal on the convergence plane with

- `perspectiveFactor = t_phys / tan(verticalFov / 2)`: `1` is the viewer's own
  perspective (the angle-true portal); a wide authored field of view on a small
  canvas is a factor well below `1`;
- `ipdFactor = parallaxFactor = f` (times the camera rig's own factors).

What lies on the convergence plane keeps its size and position on the canvas
for every value of both.

### Moving between rigs

To change from rig A to rig B without a cut, convert A into B's form (exact,
so nothing moves at the start), then interpolate each parameter in the space
where equal steps look equal:

| Parameter | Interpolate |
|---|---|
| `convergenceDiopters` | linearly, in diopters (it passes through infinity safely) |
| `virtualDisplayHeight`, `perspectiveFactor` | geometrically (in log space) |
| `verticalFov` | linearly, in angle |
| `ipdFactor`, `parallaxFactor`, `metersToVirtual` | linearly |
| `pose` | position linearly, orientation by slerp |

`dxr_rig_transition(from, to, info, t, comfort_far_z, out)` does exactly this
and leaves timing and easing to the caller. When its output is a camera rig it
also bounds the convergence for comfort (`dxr_rig_clamp_for_comfort`: the
display-equivalent factor `ipdFactor × f` stays at or below 1, so far content
never asks the eyes to diverge).

## 5. Version history

| Spec | Change |
|---|---|
| 1–2 | `XrDisplayRigDXR`, `XrCameraRigDXR`, `XrViewDisplayRawDXR`, `xrSetWorkspaceViewRigDXR` (#396 W7; ADR-024). The version continues the pre-rename `XR_EXT_*` numbering (#738) |
| 3 | `XrCameraRigDXR::metersToVirtual` |
| 4 | The rig descriptors are valid on `XrHandJointsLocateInfoEXT::next`: rig-frame hand joints, radii and velocities (#2189) |
| 5 | Camera-rig hand joints put the physical glass on the convergence plane (zero parallax), scaled by the camera's virtual screen height / canvas height — the display rig's rule for the camera rig's own virtual screen. Spec 4 anchored them at the nominal viewer, metric. Behaviour change, so the version moves: a consumer can tell which placement it gets. Display rigs unchanged |
| 6 | `XrViewRigFollowDXR` + `XR_VIEW_RIG_FOLLOW_NAVIGATION_BIT_DXR`: a declared rig may follow the runtime's navigation (§5, ADR-034 Amendment 9). Additive: no existing struct changes |

## 5. Follow navigation (spec 6)

> **Accepted** ([ADR-034 Amendment 9](../../adr/ADR-034-input-provider-plugins.md)). Implemented in the
> runtime (in-process and both service paths) with #2973 / #2978. The browser, the web SDK and the
> engine plug-ins have not adopted it yet (§5.10).

### 5.1 What it is for

An app that declares a view rig owns its camera: the runtime uses the declared `pose` in
place of its own rig. So the runtime's **navigation** (the rig that the fly camera or a
navigating input provider moves, ADR-034 Amendment 4) never moves that app. Spec 6 lets an
app ask, per locate, for the rig's travel to be added to its own pose. The motivating use is a
spectator view: a 3D panel's camera follows the head pose of a person wearing video glasses,
which a navigating input provider publishes, in any app or web page that opts in.

Terms used below:

- `rig(t)`: the runtime's rig pose at time `t`, from the rig composer.
- `rig_initial`: the composer's home pose, where a recenter puts the rig.
- **Travelled rig** `L(t) = inv(rig_initial) ∘ rig(t)`: the rig's motion since home, in the
  rig's own starting frame.
- `P`: the `pose` of the chained `XrDisplayRigDXR` or `XrCameraRigDXR`.

### 5.2 The struct and the bit

A new input struct, chained on the same `next` chain as the descriptor
(`XrViewLocateInfo::next`, and `XrHandJointsLocateInfoEXT::next` for rig-frame joints):

```c
// XR_DXR_view_rig.h, spec 6. 1004999143 is claimed in openxr_includes/README.md.
#define XR_TYPE_VIEW_RIG_FOLLOW_DXR ((XrStructureType)1004999143)

typedef XrFlags64 XrViewRigFollowFlagsDXR;
static const XrViewRigFollowFlagsDXR XR_VIEW_RIG_FOLLOW_NAVIGATION_BIT_DXR = 0x00000001;
// Bits 1–63 reserved; a runtime ignores bits it does not know.

typedef struct XrViewRigFollowDXR {
    XrStructureType         type;  // XR_TYPE_VIEW_RIG_FOLLOW_DXR
    const void* XR_MAY_ALIAS next;
    XrViewRigFollowFlagsDXR flags;
} XrViewRigFollowDXR;
```

- It is a **new chained struct**, not a new field. `XrDisplayRigDXR` and `XrCameraRigDXR` do
  not change size, so no consumer's existing struct layout moves.
- It means something only next to a descriptor. Chained alone, it is ignored (one WARN per
  session).
- The flags field leaves room for later bits without another struct. v1 deliberately has no
  rotation-only bit and no pivot bit (ADR-034 Amendment 9, owner decisions 2 and 3): a provider
  that should publish rotation only (or yaw only) limits itself, and a display rig turns about
  the centre of its glass.

The header's doc comment on `XrViewRigFollowDXR` states the contract in §5.3–§5.5; the
`XrDisplayRigDXR::pose` and `XrCameraRigDXR::pose` comments point at it.

### 5.3 Composition

With the bit set and the kill switch not engaged, the pose the runtime uses is

```
P' = P ∘ S_k(L(t))
```

- **Order.** `L` multiplies on the **right** of `P`. It acts in the descriptor's own frame: the
  rig's turn turns the app's plane or camera about the pose's own origin, and the rig's forward
  step moves it along the pose's own forward. That is exactly how the composer's output moves the
  display plane of a hosted (runtime-window) session, where the plane *is* `rig(t) = rig_initial
  ∘ L(t)`.
- **Space.** `P` arrives in the locate space. Because `L` is on the right, the result does not
  depend on which space `P` is expressed in (a change of base multiplies on the left), so the
  runtime may compose before or after it re-expresses `P` in the tracking-origin space.
- **Units.** `S_k` keeps `L`'s rotation and multiplies its translation by `k`, the rig's own
  metres-to-app-units scale:

  | Descriptor | `k` |
  |---|---|
  | `XrDisplayRigDXR` | `virtualDisplayHeight / canvas height` (the glass scale, `m2v`), with the canvas this locate resolved |
  | `XrDisplayRigDXR`, one segment of a window spanning screens | `virtualDisplayHeight × (segment height / window height) / segment height`: the window's `m2v`, the one the segment's views use. Every segment gets the same `k`, so the travel meets at the seams |
  | `XrCameraRigDXR` | `metersToVirtual` (0 or unset → 1) |

- **Time.** `L` is sampled at the locate's `displayTime`, the same time as the views. No extra
  frame of latency: the composition happens inside the locate, not in the app.

### 5.4 When there is nothing to follow

| Situation | Result |
|---|---|
| Bit clear, or no `XrViewRigFollowDXR` | `P` unchanged. Bit-identical to spec 5 |
| The `DXR_VIEW_RIG_FOLLOW_NAV` setting is `0` in the applying process | `P` unchanged; one WARN per process |
| No rig composer in the process (no fly camera and no navigation device) | `L` = identity, so `P` unchanged; one WARN per session |
| The display processor lacks the `set_pose_source` hook | The composer still exists and `L` is read from it: the app follows. Hosted apps do not navigate on such a display (unchanged) |
| The rig is held by the fly camera (no navigating provider) | `L` follows the fly camera (WASD and mouse-look), as a hosted app does |
| A provider holds the role, its pose is invalid | The composer holds the rig, so `L` holds: the app's camera stops where it is, no snap |
| A provider takes or hands back the role | Continuous: the composer guarantees the first composed rig equals the last one |
| A workspace controller imposes a rig (`xrSetWorkspaceViewRigDXR`) | The client's bit is ignored for that locate |

### 5.5 Recenter

A recenter (the provider's `NAVIGATION_RECENTER`) puts the rig at `rig_initial`, so `L` becomes
the identity and every follower snaps back to its **own declared** pose. That is the one
deliberate jump, as in the composer. An app cannot recenter `L` on its own: it controls `P`.

### 5.6 Roles and clients

The rig remains **runtime-wide**. There is one composer per process (per system), and the
navigation role is arbitrated system-wide; per-client role resolution (#2181, ADR-034
Amendment 5) covers hands, controllers and the gamepad, and keeps the rig and the head
runtime-wide. This spec changes none of that. Only the decision to follow is per client, because
it rides the client's own locate. In a service, every following client follows the same rig.

### 5.7 Hand joints and `RIG_LOCAL` spaces

Everything that already uses "the frame the views were computed with" uses `P'`, not `P`:

- **Rig-frame hand joints (§2).** Chain the same `XrViewRigFollowDXR` on the joint locate. The
  runtime places joints at `P'`, using the scaled travelled rig of the session's most recent view
  locate (the same staleness contract as the canvas in §2). In service mode that is the one the
  service applied, returned in the reply. The travel is part of the same snapshot as the canvas
  and plane: a view locate publishes them together, and a joint locate reads them together, so
  joints never pair one locate's plane with another locate's travel. A view locate without a
  descriptor, or without the bit, publishes "not followed", so an older travel does not outlive
  the views it belonged to.
- **`RIG_LOCAL` action spaces** are placed on the rig plane recorded at the most recent view
  locate, which becomes the plane of `P'`.

Without this, hands would lag the camera by exactly `L`.

### 5.8 Service mode (IPC)

- `ipc_view_rig_info` gains one **appended** field, `uint64_t follow_flags` (the struct's
  existing append-only rule, `static_assert`-pinned). The client translates the bits it knows
  (`IPC_VIEW_RIG_FOLLOW_NAVIGATION_BIT`); the service applies the composition, because the
  composer and `rig_initial` live in the service.
- `ipc_info_locate_views_rig` gains an **appended** `uint32_t follow_applied` plus
  `struct xrt_pose follow_scaled` (the `S_k(L)` used). `RIG_LOCAL` planes already follow, because
  the reply's `raw.display_pose` is the composed `P'`; the client composes `follow_scaled` onto a
  following joint locate (§5.7). The existing `static_assert` that the reply fits one IPC message
  still holds.
- Both server paths apply it where the wire pose replaces the head pose:
  `ipc_try_get_sr_view_poses` (the Windows D3D11 service) and `ipc_try_get_oop_view_poses` (the
  POSIX and Android service).
- **Segmented windows.** A service-mode window split across screens (ADR-047 Amendment 3, the
  Windows D3D11 service), or a stereo window framed from a non-primary majority screen, is framed
  by the **client** from each segment's own eyes and canvas, and never takes the rig call. For
  those locates the client asks the service for its travelled rig with one extra message,
  `session_get_rig_travel` (once per display time, shared by every segment, and only when the bit
  is set), then scales and composes it with each segment's `k` (§5.3). The service answers "nothing
  to follow" when its kill switch is engaged, it has no rig, or a workspace override is in force
  for that client, so those rules are the service's, as for a whole-window locate.
- Client and service are already gated on the same git tag, so there is no mixed-version wire.

### 5.9 Compatibility and version

- **Spec version 5 → 6.** The struct is new behaviour an app must be able to detect: a spec-5
  runtime ignores the unknown chained struct with no error, and the camera simply does not move.
  An app reads `XR_DXR_view_rig`'s `extensionVersion` and relies on following only at **≥ 6**.
- **No change to existing structs.** The repo's extension-struct rule (a struct that grows must
  be synced to every consumer) does not trigger. Consumers that adopt the feature re-sync the
  header from `displayxr-extensions`; the others need nothing.
- `docs/specs/extensions/index.json`'s summary mentions following.

### 5.9a The kill switch

`DXR_VIEW_RIG_FOLLOW_NAV` is a persisted runtime setting (default on; `u_setting.c`'s
allow-list): `displayxr-cli perf set DXR_VIEW_RIG_FOLLOW_NAV 0` (per user, next launch; the
Dashboard drives the same verb), an HKLM machine default on Windows, and the environment variable
of the same name, which always wins. It is read once per process, where the follow is applied:
the app in-process, the service for IPC clients.

### 5.10 What consumers would change (listed, not edited)

| Consumer | Change |
|---|---|
| DisplayXR Browser (`displayxr-browser-pvt`) | Read `followNavigation` from the page's view-rig init and chain `XrViewRigFollowDXR` next to the `XrDisplayRigDXR` / `XrCameraRigDXR` it already chains on every locate (the `setViewRig` patch); gate on spec ≥ 6 |
| Web SDK `@displayxr/inline3d` (`displayxr-web`) | Add `followNavigation?: boolean` to `XRViewRigInit`, document it, and pass it through. Guidance only: the SDK never forces it |
| Unity plug-in (`displayxr-unity`) | Optional: a component toggle that chains the struct on the provider's locates; header re-sync |
| Unreal plug-in (`displayxr-unreal`) | Optional: the same, on its view-rig locate; header re-sync |
| Runtime test apps | Done: `cube_handle_metal_macos` sets the bit with `DXR_VIEW_RIG_FOLLOW=1` (spec ≥ 6 only) |

### 5.11 Test plan

**Unit tests (CI, no hardware).**

- `tests_view_rig_follow` (shipped) for the pure helper: identity `L` returns `P` bit for bit; a yaw-only
  `L` turns a camera rig about its own position; translation is scaled by `k` for each descriptor
  type and rotation is not; the result is the same in two locate spaces (`B ∘ (P ∘ L) =
  (B ∘ P) ∘ L`); `L` at `rig_initial` (after a recenter) returns `P` exactly; the segments of a
  window spanning screens all get the window's `k`, and a point on the seam lands in the same
  place from either segment.
- `tests_rig_composer` (shipped) reads `L` through `t_rig_composer_get_travel` across the fly
  camera, a handover, an invalid hold and a recenter, checking continuity of `L`.
- A state-tracker test in the `tests_oxr_view_space` style: a locate with no follow struct gives
  byte-identical views to spec 5; with the bit and a scripted `sim_input` navigation device, the
  views move; with `DXR_VIEW_RIG_FOLLOW_NAV=0` they do not; rig-frame joints move with the views.
- Wire: `static_assert` that the new fields are appended after the existing ones and that the
  reply still fits one message.

**Mac end to end (in-process).**

1. Enable the `net_input` provider with navigation:
   `displayxr-cli input set net-input NAVIGATION 1` (or `DXR_INPUT_NET_INPUT_NAVIGATION=1` in the
   app's environment).
2. Start `cube_handle_metal_macos` (`run_cube_handle_metal.sh`) with `DXR_VIEW_RIG_FOLLOW=1`,
   then `python3 scripts/net_input_feeder.py --nav` (a yaw sweep; `--nav-yaw-fixed`
   for a still angle, `--nav-recenter-every` for recenters).
3. Capture the atlas twice (`touch /tmp/dxr_atlas_trigger`, read `/tmp/dxr_atlas.png`) at two
   fixed yaws. Expect: the cube turns with the bit set; does not turn without it; does not turn
   with `DXR_VIEW_RIG_FOLLOW_NAV=0`; returns to its declared view after a recenter. Control: the
   legacy hosted Metal cube still turns as before #2971 showed. (`cube_hosted_metal_macos`
   chains no view rig, so it is not the app for this check.)
4. Repeat with `XRT_FORCE_MODE=ipc` against a dev service on macOS to cover
   `ipc_try_get_oop_view_poses`, setting the kill switch in the **service's** environment.

**Needs Windows.** The D3D11 service path (`ipc_try_get_sr_view_poses`): `cube_handle_d3d11_win`
with the bit, under `XRT_FORCE_MODE=ipc`, and the in-process D3D11 / D3D12 paths. The DisplayXR
Browser page with `followNavigation` (the browser is a service client). The workspace override
case under the shell (the bit must be ignored). A service-mode window dragged across two screens
(`session_get_rig_travel`): both segments must follow, and meet at the seam while navigating.

**Needs hardware.** The spectator setup: video glasses whose head tracker feeds a navigating
provider, and a real 3D panel's display processor weaving the following app. Check both a
display plug-in that honours `set_pose_source` and the case where the glasses' display plug-in is
active in the same process (the risk in ADR-034 Amendment 9). Android (touch provider) if the
feature is wanted there.

### 5.12 Future work

- **Report-back.** v1 does not tell the app whether the follow was applied. A state struct on
  `XrViewState::next` would let a page show "following" and let an app tell an old runtime from
  "no navigation present" (ADR-034 Amendment 9, owner decision 5).
- **Same-process stand-down.** A display processor that already turns its eyes with head rotation,
  in the same process as a navigation provider publishing that head pose, would see the rotation
  twice. The supported set-up is one process per display; making the follow stand down by itself
  in that case is future work.
- **A workspace override that follows**, if a controller ever needs a whole workspace to move with
  navigation.
