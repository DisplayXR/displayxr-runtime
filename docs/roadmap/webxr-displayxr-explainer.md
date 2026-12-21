# Inline 3D: glasses-free 3D elements in ordinary web pages

**Explainer. Status: draft for discussion** with the W3C Immersive Web Community Group. It builds on WebXR's `inline-stereo` feature ([webxr#1436](https://github.com/immersive-web/webxr/pull/1436)) and replaces our [earlier proposal](https://github.com/DisplayXR/displayxr-runtime/blob/35d1a3cc5242/docs/roadmap/webxr-displayxr-explainer.md) of a separate `inline-3d` session mode.

Authors: DisplayXR.

## Summary

Some laptops, monitors, tablets and phones show 3D without glasses. A web page should be able to show one element in 3D on them, while the rest of the page stays flat.

WebXR now has the base for this. A page asks for an ordinary `inline` session with the `inline-stereo` feature, gets a left and a right view, and draws both into its own canvas. We support that design and plan to add it to our Chromium-based browser.

Displays of this kind need a few things the spec does not settle yet. We ask for five small clarifications or additions. The first matters most: **the display decides how many views there are, and the page draws all of them.**

```js
const session = await navigator.xr.requestSession('inline', {
  requiredFeatures: ['inline-stereo'],
  optionalFeatures: ['secondary-views'],   // "I can draw more than two views"
});
session.updateRenderState({ baseLayer: new XRWebGLLayer(session, gl) });
const space = await session.requestReferenceSpace('viewer');

session.requestAnimationFrame(function draw(time, frame) {
  session.requestAnimationFrame(draw);
  const layer = session.renderState.baseLayer;
  const pose = frame.getViewerPose(space);
  if (!pose) return;
  for (const view of pose.views) {          // two today, more where the display has more
    const v = layer.getViewport(view);
    gl.viewport(v.x, v.y, v.width, v.height);
    drawScene(view.projectionMatrix, view.transform.inverse.matrix);
  }
});
```

By the spec's current rules this request needs a click: `inline-stereo` alone is exempt from the click rule, but together with `secondary-views` the whole request is refused, even when `secondary-views` is only optional. See request 1.

## The displays

A glasses-free display sends different pictures in different directions. Two kinds matter here:

- **Two views, with eye tracking.** The display finds the viewer's eyes and steers one picture to each.
- **Many views.** The display shows four, eight or more pictures side by side in space. Each eye sees the one it is in, and several people can watch.

Both need a last step that mixes the pictures for the optics of that one panel. This step ("weaving") belongs to the display maker's software. **It stays out of the browser and out of the standard.** The browser hands over the drawn views and gets a picture back.

## What we ask for

### 1. The number of views belongs to the display

The spec comes close to this already. `inline-stereo` gives two primary views. The list of views may also hold secondary views, and a page says with `secondary-views` that it draws those itself. For immersive sessions the spec names a CAVE, where every wall is a primary view.

These points are open for inline sessions:

- **May an inline session have secondary views?** In the [review of #1436](https://github.com/immersive-web/webxr/pull/1436) one reviewer named `secondary-views` as the way for displays with many views, and another assumed it should not be allowed in inline sessions. We found no answer. We suggest yes. (An earlier plan for a general "multiview" feature, noted in [webxr#1348](https://github.com/immersive-web/webxr/issues/1348), became `inline-stereo` in that review.)
- **The viewport rules contradict each other.** The list must hold a viewport for every view, "including secondary views", and then exactly two for a canvas with a left and a right view. Suggested: one for each view in the list.
- **The click rule.** Suggested: exempt `secondary-views` too when it comes with `inline-stereo`. It tells the page nothing about the viewer.
- A page that only draws left and right must keep working on such a panel. The browser or the display can make the other views from those two, or show plain stereo.

### 2. A screen is a window

The approval of #1436 also asked for more detail on the projection and view matrices, because browsers could easily differ here. This is our proposal.

In a headset each eye has its own picture. On a screen, both eyes look through the same rectangle. The projections must be off-axis and share the rectangle of the canvas, and content at one chosen distance then lies exactly on the glass. The spec says the projections use the canvas geometry, but not which distance lies on the glass. Suggested: say so, so that a page looks the same in every browser.

When tracking stops, the views should stay and go to a resting position, so that pages do not have to handle a changing number of views. Our own `inline-3d` drops to one view today; we would change that.

### 3. Depth control

The approval of #1436 left this open: a scene that should fit its canvas whatever its scale would be one of the first cases in WebXR where one unit is not one metre. "Do we need to do anything different to account for that?" Our answer, from working with such displays, is yes.

A page about a watch and a page about a mountain need different eye distances, and what is comfortable on a screen differs from a headset. Suggested: one small setting with two values, the distance in the scene that lies on the glass, and the strength of the depth. Any stereo screen needs this, with or without glasses.

### 4. Tell the page whether it is shown in 3D

A display can leave 3D at any time: nobody is in front of it, the user turned 3D off, or the window moved to another screen. The page may want to show a hint or save work. Suggested: a state with an event, without details of the hardware.

### 5. Flat content on top, and no raw pictures

Labels and menus above a 3D canvas should stay flat and sharp, in their normal place in the page. And when a browser cannot show the canvas in 3D, it should show one view, never the views side by side. Both are rules for browsers and need no new API.

## What we do not ask for

- No new session mode.
- No weaving, calibration or vendor code in the browser.
- No camera pictures and no gaze data. A page learns at most the positions of its views, after consent, as in WebXR today.
- No takeover of the screen. Immersive sessions stay as they are.

## Where this stands

| | State |
|---|---|
| Our browser, `inline-3d` (our own name) | working, one or two views, head-tracked |
| Our browser, `inline-stereo` | planned, first version behind a flag: fixed stereo, two views |
| More than two views on a web page | not built; a four-view demo on a simulated display is planned |
| State of the canvas (4) | can be read in our Windows browser; no event yet |
| One view instead of raw pictures (5) | most cases work; known gaps |

`inline-3d` stays in our browser until the standard covers the same uses, so that no page breaks.

## Privacy

Fixed stereo needs no tracking and tells the page nothing about the viewer. That a 3D display is present can help to identify a device, so browsers should reveal no more than that. Tracked views follow WebXR's existing consent rules.

## Open questions

- Should all views be equal there, or should one pair stay special for simple pages?
- `XREye` knows `left`, `right` and `none`. What should the views of a many-view panel report?
- Many views cost drawing time. Should the page be able to ask for fewer?
