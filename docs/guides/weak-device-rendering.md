# Rendering on weak devices

**Status:** agreed design. The native and the web controller are released. See *Where it lives*.

An app or a page built with DisplayXR tools should keep up with the display on a weak device without code of its
own. The user gets slightly softer 3D content instead of stutter. On a device that keeps up, nothing changes.

## Rules

1. **Measure, never look up.** No list of chips or devices decides quality. The signal is the mean interval between
   the app's finished frames, over half a second or more, against the display's current refresh period. GPU time is not
   used: mobile GPUs lower their clock under light load, so it says little about the room left.
2. **Never above the recommended view scale.** Rendering more than the display asks for is a bug in the app, not a
   quality setting.
3. **The content decides what goes first.** Meshes: render scale. Gaussian splats: render scale too, by default. The
   splat count is lowered at run time only for a scene whose lighter levels a person has looked at and accepted: levels
   made by dropping splats look blurry or leave dark specks. A tester with a slow tablet kept every splat at half scale
   over a quarter of the splats at a clearly higher frame rate. A lighter version made ahead of time is another matter
   (see *A lighter splat scene*): the same tester preferred one to its full scene. Never save time with fewer views, a flat picture, less
   depth or tracking.
4. **Lowering should pay (a goal, not yet a rule).** If the frame interval does not improve although work was removed,
   the GPU's pixels are not the limit (CPU, video decoding, a display paced at 30 Hz), and softer and still slow is the
   worst result. Automatic judgements of this kept failing in simulation: windows measured during a load ramp or just
   after a scroll, and several small gains in a row read as no gain. So they stay off by default until a device shows
   that they help. The proven rule is the default: lower on repeated misses, raise only by trial.
5. **Floor.** The render scale never goes below 0.5 of the window per axis. Below that the fine disparity is lost
   before the picture looks soft.
6. **Target.** 60 Hz, also on a faster panel. If the lowest render scale does not reach it, aim for an even 30 and give
   back the scale that this allows: a steady rate is better than alternating between one and two refreshes. Only the
   render scale may be spent on this. If 30 is out of reach too, keep the detail and take the rate as it comes.
7. **Calm.** A large miss takes one large step, so that the first impression is right. Otherwise down after repeated misses; up only as a trial, with a wait that doubles after each failure. Both eyes
   change in the same frame. Text, menus and 2D stay at full resolution.
8. **Do not measure** while loading or streaming, during a reveal or transition, while covered or in the background,
   just after a resume, a 2D/3D switch, a refresh-rate change or a scroll, and drop single hitches.
9. **Remember, but not forever.** The state survives a scene change and an app restart, and expires after a day: a
   device that was hot must not stay soft when it is cool. Only a scale that held the target for a while is
   remembered, never the lowest one tried, and nothing from the first half minute after a load: a mobile GPU can take
   that long to reach its clock, and lowering the scale then helps but says nothing about the device's steady limit.
10. **One controller per window or page**, not one per 3D tile: tiles share one frame rate.
11. **An explicit choice wins.** A scale or detail level set by the app or the user is never overridden.
12. **No back doors.** No GPU clock requests and no system settings.

Every change reports `{scale, detail, previous, reason}`, so that a slow device can be diagnosed from one line.

## First remove what buys nothing

Before quality is lowered, check what a frame costs with **nothing in it**: an empty scene in the same 3D mode. On a
mobile GPU a render pass has a price of its own, paid for the size and the format of its targets, not for what is
drawn. Two finds in one viewer, neither visible in the picture:

- **Targets of the size of one view.** The app swapchain is sized for the largest mode, as it should be. The app's own
  multisampled colour and depth targets are not: one view of the active mode is enough.
- **No target that nobody reads.** A second multisampled or high-precision target (for glass, blur or bloom) belongs
  in the frame only while something on screen uses it.

Compare before and after at the same GPU clock. The clock falls when the load does, so the frame rate alone can hide
the gain.

## Where it lives

| Layer | Does | State |
|---|---|---|
| `displayxr-common` | a content-neutral controller in plain C++, taken from the splat viewer's `gs_adaptive_scale.h`; the app may supply one extra step below the floor | released in displayxr-common v2.45.0; the viewers move onto it |
| Web SDK (`@displayxr/inline3d`) | the same controller, built into the SDK's own viewers; an event and a hook for pages that draw themselves | released in Web SDK 1.74.0 (`autoQuality`), scale only, off by default |
| Shared test cases (one JSON file in `displayxr-common`) | simulated devices with expected results; both versions must pass them | in displayxr-common v2.45.0 |
| Runtime and browser | a recommendation for engines and pages that use neither library. Native: an optional output, compare `XR_META_recommended_layer_resolution`. Web: the standard `XRView.recommendedViewportScale` and `requestViewportScale()` | later, needs an ADR |

The runtime cannot lower an app's resolution by itself, because the app draws the pixels. It can only recommend.

## A lighter splat scene

A second, smaller file next to the full scene does more for a weak device than anything at run time. With
`splat-transform` 3.13.1 (3.6.1 left dark specks in bright skies), always from the full scene:

```bash
splat-transform -q -w scene.sog --decimate-adaptive 35% lite.ply
splat-transform -q -w lite.ply --sog-extras extras.json scene-lite.sog
```

Decimation writes PLY only, hence two steps. `extras.json` is the `extras` object of the source's `meta.json`; without
it the camera is lost. Evidence so far: scenes lifted from one photo and seen from near its camera, 35 % chosen against
50 % and 25 % on six of them. A scene to walk around in may need more. Look at each result on a 3D display.

## What no library can fix

These belong to the runtime, not to apps:

- **Weaving again when the app is slow.** The eyes should be fresh at every refresh even if the app draws half as
  often. This is not true on every route today; until it is, the app's frame rate is also the tracking rate.
- **A steady refresh rate.** Some panels switch between 60 and 120 Hz during a session, and every switch is a step in
  the weave's schedule (#3162). The runtime follows the true period, but only the platform can hold it.
- **The weave's own GPU time.** App and weave share one GPU, so the app must leave room for one weave per refresh.

## Testing a device

On battery, 3D on, a person tracked, head moving slowly from side to side: jitter while following does not show in
the frame rate alone.

| Case | Expected |
|---|---|
| Light scene | stays at the start scale |
| Heavy scene | settles within about 10 s, then no visible change |
| Forced scale change every 5 s | no flash, no flat frame |
| Video or call | unchanged |
| Open another scene, restart the app | no sharp, stuttering start |
| Heavy scene for 10 minutes | no pumping as the device gets warm |
| Automatic against fixed full quality | the tester prefers automatic |
