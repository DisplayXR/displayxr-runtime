# Depth and convergence: the shared rules

Every DisplayXR project that places 3D content decides two things: **what sits on the glass**
(convergence, the zero-disparity plane) and **how much depth there is** around it. This page is the
common rule for both: apps, engine plug-ins, the web SDK, the browser's automatic 3D, and 2D-to-3D
conversion. A project may differ on purpose; it then says so in its own docs and links here.

These are defaults for automatic placement, not limits. An app or a user who sets a value wins.

## 1. Which rule applies

| You have | Put on the glass | Rule |
|---|---|---|
| One object to look at (a model, a product, an avatar) | a point one third into the object's depth, from the front | [§2](#2-one-object) |
| A world with a camera, and a known target | the target | [§3](#3-a-world-with-a-camera) |
| A world with a camera, and no target | a fixed distance, or the picture rule on scene depth | [§3](#3-a-world-with-a-camera) |
| A picture or video with a depth map (2D-to-3D) | the picture rule | [§4](#4-pictures-video-and-free-cameras-the-picture-rule) |
| A stereo pair (photo, video, stereo game) | the picture rule on measured disparity | [§4](#4-pictures-video-and-free-cameras-the-picture-rule) |
| A video call or a user-chosen focus point | the eyes of the person, or the chosen point | known subject: no estimate needed |

A known subject always beats an estimate. Never take convergence from the viewer's gaze: whatever
they look at would land on the glass and go flat.

## 2. One object

- **One third in front, two thirds behind.** Measure the object's depth along the view axis, between
  the 5th and 95th percentile of its surface **by area**, so a thin tail or antenna does not count.
  The glass goes one third of the way in from the near end.
- **At every angle.** If the object or the camera turns, the split should still hold.
- **Everything behind the glass is a choice, not a default**, for example under flat 2D controls.
- **Use a display rig** (`XrDisplayRigDXR`) at natural eye separation. Fit the object with room for
  its turning width.

*Shortcut:* the 75th percentile of surface depth **by area** on the glass (a quarter of the surface
in front) needs no view-dependent work. It leaves less in front than the rule: about 22 % of the
depth range for a sphere, 12 % for a cube, and near 0 % for a thin slab or an object whose area is
concentrated at the front. See [open points](#7-open-points).

## 3. A world with a camera

- **Use a camera rig** (`XrCameraRigDXR`) with convergence at the distance to the centre of interest.
- Set it once per scene, or move it slowly. Follow an explicit target in the same frame.
- With no target, keep a fixed distance, or run the picture rule on the scene's depth buffer.
- On a camera rig, convergence only *moves* the depth; it does not change its amount. A scene that
  looks flat needs more eye separation relative to its size, or a display rig, not new convergence.

## 4. Pictures, video and free cameras: the picture rule

The reference implementation is `src/xrt/auxiliary/util/u_lift_autoconv.{h,c}` (depth maps), and
`u_stereo_auto.{h,c}` for stereo pairs. Vendor those files unchanged where you can; port them with
the same numbers where you cannot.

1. **Work in nearness, `q = 1 / depth`, never in depth.** Disparity on the glass is linear in `q`.
   For a stereo pair, the measured disparity already plays this role.
2. **Weight the samples:** Gaussian centre prior, sigma 0.35 of width and height; weight falling
   linearly from 1 at the top to 0.5 at the bottom.
3. **Percentile:** the weighted 80th percentile of nearness.
4. **Main cluster:** the highest peak of a 64-bin histogram (smoothed, sigma 1.5 bins), leaving out
   the farthest 15 % of the range.
5. **Glass = half percentile + half cluster.** If only the far background has a peak, use the
   percentile alone.

Do not use the mean depth or the tallest histogram peak: both land on the far background and push
most of the picture out of the screen.

**Over time**

| Case | Behaviour |
|---|---|
| Inside a shot | critically damped follower, time constant 1.0 to 1.2 s; ignore changes under 4 % of the range |
| Scene cut | two agreeing measurements, then a ramp of about 0.2 s; never a one-frame jump |
| Low confidence, or no depth | hold the last value |

A time constant of 0.6 s visibly pumped on a panel.

### Metric and relative depth models

| | Relative model | Metric model |
|---|---|---|
| Output | nearness with unknown scale and shift | distance in metres |
| Before the rule | use as is | convert to `1 / z` |
| What goes on the glass | **the same rule, the same place** | **the same rule, the same place** |
| How much depth | unknown: choose an amount (§5) | known shape and size, but still fit it to §5 |

Shift and scale do not change a percentile or a histogram peak taken over the frame's own range, so
the rule needs no metric scale. Two consequences:

- **A metric model should not change where the glass goes** for the same picture, apart from
  differences between the models themselves. If it clearly does, check that nearness was used and
  not metres.
- **Metric depth is not a comfort limit.** A real scene is metres deep; shown at full scale in a
  small window it exceeds the comfort zone. Fit it like any other content.
- **Metric depth can also give too little.** A mapping that keeps real proportions gives depth in
  proportion to the scene's range in diopters (`1/nearest - 1/farthest`). A room has about one
  diopter; a street seen from 5 m has under 0.2, and comes out nearly flat. Check both ends.

A provider must declare what its depth is (`XRT_CONV_DEPTH_*`). A relative depth that is not nearness
cannot be converted, and must not be passed off as nearness.

## 5. How much depth

Say it in **millimetres of disparity on the glass** or in **diopters**, not in percent of the width: the same
percentage is a different depth on another screen. With `V` the viewing distance and 63 mm eyes:
`disparity = 63 mm × V × diopters`.

**Outer limit:** the Shibata zone, as reported by
[`XR_DXR_stereo_comfort`](../specs/extensions/XR_DXR_stereo_comfort.md) and the web SDK's
`comfortZone()`.

| Viewing distance | In front, at most | Behind, at most |
|---|---|---|
| 0.4 m | 14 mm (7 cm out) | 18 mm (16 cm in) |
| 0.6 m | 21 mm (15 cm out) | 24 mm (37 cm in) |
| 1.0 m | 37 mm (37 cm out) | 35 mm (125 cm in) |

- **It is a limit, not a target.** Bright objects on dark ghost well inside it, and moving content
  tolerates less.
- **Keep the front smaller than the back**, about 1 to 2, as in §2.
- **Too little is also a defect.** Near-zero disparity reads as a flat picture.
- **The user's depth preference scales everything.** Read it from `XR_DXR_stereo_comfort`.
- If content exceeds the limit, reduce its depth (eye separation or relief). Do not push it all
  behind the glass.

## 6. Checks

- An object placed slightly toward the viewer from the glass must appear in front. This catches a
  reversed sign.
- Keep objects in front of the glass away from the left and right edges.
- Keep text and controls on the glass, and the pointer never behind it.
- The same content through two paths (a page and the native viewer, or two conversion providers)
  should put the same thing on the glass.
- A capture can prove placement and amount. Comfort and ghosting need a person at a panel.

**The checker.** [`displayxr-depth-check`](../../src/xrt/targets/depth_check/README.md) takes a depth
map, a stereo pair or a model and a screen, and reports what lands on the glass and how much depth
is in front and behind, in millimetres and diopters, against the zone of §5. It runs this
repository's own code, so its answer is the reference. `tests/vectors/depth_vectors.json` holds
small inputs with that reference's answers: an implementation in another language or repository
runs them to show it still agrees.

## 7. Open points

1. **Object placement.** One third of the depth range (§2) and the 75th area percentile are both in
   use, and both were accepted on panels, on different objects. They need one side-by-side test.
   Measured with the checker on 14 models: on compact models the two differ by 1 to 3 mm of
   disparity; on a model with a large flat face toward the viewer (a watch) the percentile puts
   that face on the glass. A plane read once at load drifts as the object turns, and this moves the
   share in front more than the choice between the two rules does.
2. **Amount for metric conversion.** With a provider's metric mapping the amount follows the scene,
   where a relative model gives every picture the same. Measured on 7 photographs: somewhat more
   than relative indoors (1.3 to 1.5 times), much less for distant outdoor scenes (0.15 to 0.35
   times, nearly flat). These numbers come from public depth models run through the provider's
   mapping, not from the shipped converter. The default for both should come from §5.
3. **Default amount for conversion.** The runtime's view synthesis defaults to a total of 2.5 % of
   the width, whatever the screen. It should follow the viewing distance and the user's preference.

## Where each project implements this

| Project | Files | Covers |
|---|---|---|
| Runtime | `u_lift_autoconv`, `u_stereo_auto`, `u_stereo_comfort`, `u_conv_viewsyn` (`src/xrt/auxiliary/util/`) | §4, §5 |
| Checker | `src/xrt/targets/depth_check/` (`dc_mesh.c` is the reference for §2), `tests/vectors/depth_vectors.json` | §2, §4, §5 |
| [Web SDK](https://github.com/DisplayXR/displayxr-web/blob/main/docs/making-3d-look-right.md) | `js/inline3d-model-frame.js` (§2 shortcut), `js/inline3d-depth-budget.js` (§5), `./depth` `glassDistance()` (§2 rule) | §2, §3, §5 |
| Browser automatic 3D | `tools/auto3d-shim/core.js` in the web SDK repository | §2 rule, §3 |
| Model Viewer | `common/model_fit.h`, with `robust_frame.h` from displayxr-common | §2 shortcut |
| [Unity plug-in](https://github.com/DisplayXR/displayxr-unity/blob/main/docs~/architecture/auto-convergence.md) | `Runtime/DisplayXRAutoConvergence.cs` | §4 on scene depth, §5 |

When you change a number here, change the implementations too, and name the panel test that supports it.
