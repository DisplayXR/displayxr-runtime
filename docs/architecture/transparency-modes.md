# Transparency modes — canonical vocabulary

How a transparent DisplayXR overlay window gets its see-through pixels is a
**2×2 of two independent axes**, not a single switch. Established 2026-08-03
with the #833/#837 decoupled-presentation work; the numbers below are the
gated iGPU A/B from that work (dxr-perf-study `BENCH-FINDINGS.md`,
2026-08-03 addendum).

## Axis 1 — composition: who completes the transparency

- **Live** (transparent present): DComp premultiplied swapchain; **DWM**
  alpha-blends the window over the live desktop every frame. Zero lag,
  expensive (per-pixel blend, never flip-promotes).
- **Baked** (opaque present, `DXR_PRESENT_OPAQUE=1`): opaque HWND flip-model
  swapchain; DWM blends nothing. The display processor **bakes the
  WGC-captured desktop** (~1 frame old) into every non-opaque pixel
  (compose-under-bg + flattened alpha-gate, leia-plugin#116).

## Axis 2 — shaping: what the window physically covers

- **Unshaped**: the window owns its full rect.
- **Shaped**: `SetWindowRgn` from per-frame content coverage carves the
  all-views-transparent pixels **out of the window** — the desktop there is
  real desktop, not our pixels (`dxr::ClickThroughRegion` in
  displayxr-common ≥ v2.6.0; the Unity provider pioneered the technique).

## The four combinations (measured on Intel UHD, 811×1421 window)

| | Unshaped | Shaped |
|---|---|---|
| **Live** | Classic transparency. Live punch-through everywhere. ~56 pts system GPU, dwm ~32 %, Composed: Flip. | Live everywhere (holes are real desktop; in-region blends DWM-live). dwm ∝ region area. Composed. |
| **Baked** | Bake everywhere the window covers. **Cheapest**: 12–15 pts, dwm ≈ 0, **Hardware Composed: Independent Flip**. | **Live punch-through in the carved holes**; bake only in the in-region blend band (silhouette edges, de-occluded pixels, kept chrome). Cheap region compose. Composed. |

## The default: live + shaped, hybrid composition, governor-paced late-weave

Settled 2026-08-10 (#906 + leia-plugin#139 + #905/#907; each arm eyeballed on
the panel). Transparent overlay apps ship:

- **Live + shaped** — punch-through holes are real desktop (no drag-behind
  smear, rule 5), `SetWindowRgn` carries click-through. **Hybrid** completes
  it: the runtime owns the transparent present, and the DP still bakes the
  **de-occlusion band** (silhouette fringe, partial-alpha pixels) from the
  WGC capture — that band physically cannot be DWM-blended (the weaver
  interlaces to opaque RGB; the post-weave alpha-gate reconstructs only the
  binary all-views-transparent mask), so the band is a ~1-frame-old bake or
  it is BLACK. In-process live passes `client_presents=false`;
  `client_presents=true` (DP composes nothing, gate only) is reserved for
  client-side presents / bandless content (#551). The WGC cost is contained
  by the capture-delivery throttle (`LEIA_DP_CAPTURE_MIN_INTERVAL_MS`,
  default 66 ms, `0` = uncapped) — free on a quiet desktop, ~9 pts saved
  under motion.
- **Late-weave pacing on the live path, all backends** (#905 D3D11/D3D12,
  #907 VK): the composition swapchain carries the frame-latency waitable
  (D3D chains get `bc=3`); on VK the DXGI **bridge** carries it, created
  exactly where `VK_KHR_present_wait` is absent (every Intel iGPU) —
  `DXR_VK_BRIDGE_PACING` unset = governor, `0` = off, N = pinned. The #850
  governor is the single owner of pacing state, extended with: slip-rate
  escalation (GPU-completion jitter the cost EMA can't see), a catch-up
  guard (an overrun frame skips the next tick-align instead of dropping a
  frame), an adaptive align-hold (chronic contention yields the constant
  phase — a dropped frame holds a *stale weave on glass*, the exact
  artifact late-weave prevents), drag-shallow (queue clamps to 1 while the
  present origin moves), and an occlusion guard (waitable timeout ≠
  saturation). Measured on the iGPU avatar: pacing on = 60.0 fps / 39.7 %
  GPU busy vs off = 60.0 / 39.3 % — pacing is free, and it buys the bounded
  weave→glass queue that late weave and app-rate throttling (#868 repaints
  hold panel-rate weave cadence; measured 39.7 % → 17.7 % GPU busy with the
  app idle-throttled) are built on.
- **Baked (`DXR_PRESENT_OPAQUE=1`) is demoted to full-cover content** (the
  cube-class apps, which keep the 3.7–4.7× Independent Flip win) and to
  A/B instrumentation. Launcher recipes for overlay apps no longer set it.

Live-path caveat: the weave→scanout residual is unmeasurable on composed
chains (frame statistics DISJOINT; the compositor clock gives *alignment*,
not a number), so `predictedDisplayTime` keeps the `period*2` fallback and
the stage-2 source is logged one-shot (`Late-weave: live-path stage-2
source = ...`).

### Product decision: shaped is the default; unshaped is not shipped

Overlay-class apps ship **shaped**. Unshaped was evaluated (it is the only
combination that reaches Independent Flip) and **rejected**, because dropping
the region costs two things at once:

1. **Background freshness.** Unshaped, the window covers its whole rectangle,
   so *every* transparent pixel is served by the ~1-frame-old bake — not just
   the silhouette fringe. For an avatar-class app that is most of the window.
   (It is only *visibly* wrong when background pixels change — see rule 5 —
   but that is a property of the content, not a guarantee.)
2. **Click-through.** `SetWindowRgn` *is* the hit-testing mechanism on this
   path. Per-pixel alpha gives see-through visually, but Windows does not
   hit-test on alpha for a flip-model / `WS_EX_NOREDIRECTIONBITMAP` window
   (alpha hit-testing exists only for `WS_EX_LAYERED` + `UpdateLayeredWindow`,
   which is incompatible with our swapchain). Unshaped, the full rectangle
   eats every click, scroll and hover.

Both are recovered by the same mechanism, so the two costs arrive together.
Schemes that enter unshaped conditionally (on cursor proximity, or on
background motion) were considered and are **not** being pursued.

**Consequence for the perf model:** Independent Flip is therefore unavailable
to overlay-class apps, so `DXR_PRESENT_OPAQUE` buys them **no DWM saving**
(measured: opaque gate on a shaped avatar 10.7 dwm vs 10.2 baseline). Its
value on a shaped app is that the opaque flip chain is what carries the
late-weave **waitable** — i.e. pacing and latency, not GPU. Quote it that way.
Full-cover unshaped content (the cube apps) is unaffected and keeps the
3.7–4.7× Independent Flip win.

This also reconciles two measurements that look contradictory. On a **shaped**
avatar, baked shows *no* dwm win (≈38 dwm, same as live) because the region
denies the flip. On a config that is effectively **unshaped** — region-on-hover
with the cursor parked — baked does win the flip (0.93 dwm vs live's 4.80). Same
mechanism, opposite headline, decided entirely by whether a region is set. So a
baked number quoted without stating the shaping state is unusable; always say
which. And since shaped is the product default (above), the flip is off the
table and the smear of rule 5 is the deciding factor.

## Capable is not active: lazy transparency (desktop Linux, Vulkan)

Transparency **capability** is fixed at session creation (window visual, swapchain
alpha mode). Whether the content is transparent is a per-frame fact that only the
pixels carry — an app with a transparency toggle submits identical layers, flags and
blend mode either way. So on desktop Linux the Vulkan compositor probes the atlas for
alpha < 1 every app frame and tells the display processor through
`set_transparency_active` (`docs/reference/xrt_plugin_iface.md`): active on the
first transparent frame, idle after 60 opaque ones. While idle the Leia DP runs no
desktop capture, no compose-under and no alpha-gate, so an opaque frame of a
transparency-capable app costs what an opaque app's frame costs. On the idle→active
edge exactly one frame weaves opaque (the probe reads back a frame late), then
silhouette intersection until the restarted capture's first trusted frame, then
compose-under-capture. Windows has the same always-on capture for capable-but-opaque
apps and is not covered yet (#1690). `DXR_LAZY_TRANSPARENCY=0` restores always-on.

## Opaque content presents on the opaque chain: the lazy present chain (Windows, D3D11 hub)

The rule: **a transparency-capable session presents on the composed chain (DComp +
`PREMULTIPLIED`) only while its content carries alpha; opaque content presents on the
opaque HWND flip chain** (the chain `DXR_PRESENT_OPAQUE=1` builds). The objection to
`DXR_PRESENT_OPAQUE` below is that the opaque chain bakes the captured desktop wherever
the window covers. That only holds while the content is transparent; while it is
opaque there is nothing to bake, and the display processor's transparency work is
already idle (lazy transparency).

On the D3D11 hub the chain follows the hub's lazy-transparency verdict, on both of its
ingresses: DIRECT (one adapter, the app's atlas sampled in place) and xbridge (across
adapters); before #3114 the DIRECT ingress ran no probe and stayed composed:

- The session starts on the composed chain, as before, so content that is see-through
  from its first frame never shows an opaque frame.
- After 120 consecutive opaque app frames (`COMP_LAZY_PRESENT_CHAIN_DWELL_FRAMES`, 2 s
  at 60 Hz) with lazy transparency IDLE, the target rebuilds itself as the opaque chain
  in place (`comp_d3d11_target_set_composed`: same window, device, size, present worker
  and watchdog; new swapchain, waitable and token ledger; the late-weave governor
  restarts at its base depth). A Local2D composite on that chain is flattened, as under
  `DXR_PRESENT_OPAQUE`, because nothing blends its alpha.
- On the app frame on which the verdict goes ACTIVE, the DP goes active and the target
  rebuilds as the composed chain, before that frame is woven: the verdict is read before
  the chain is chosen. Between the content turning transparent and that frame, the
  frames the probe has not yet judged present on the opaque chain with the DP still
  idle, so their transparent areas show the app's own background colour (normally
  black) instead of the desktop.
- The atlas is not all the window presents, so the chain also asks about the **Local2D
  plane** composited over the weave. In the `LERP` and `ZONES` composites a window pixel is
  see-through where the mask shows the 2D and the 2D is not opaque there, `(1 - mask) *
  (1 - alpha)`; in `ALPHA_OVER` a translucent 2D reveals the 3D, so the window stays opaque
  and the plane does not count. A second alpha probe measures exactly that, from the
  composite's own inputs, on both ingresses, and only when the plane, its mask or the
  region changed (at most every 4th frame for a plane that changes all the time). Until
  the first verdict the plane counts as see-through; an opaque HUD therefore still
  reaches the opaque chain after the dwell, and a plane that turns see-through brings
  the composed chain back on the frame its verdict is read, also on a repaint. Across
  adapters the frame woven may be swapped for a newer one after the chain was chosen
  (#2337), so a plane in any frame that can still be woven counts. The
  display processor does **not** follow this verdict: its transparency work puts the
  desktop behind see-through atlas pixels, and the 2D plane is composited after it, with
  its alpha blended by DWM on the composed chain.
- A repaint may switch back to the composed chain too (never to the opaque one), so a
  switch the chain deferred or that failed does not wait for an app frame: an app that
  stops submitting is repainted on the right chain.
- A frame woven per screen segment (a window that spans screens, or that is wholly on
  a screen other than the head panel, ADR-047) is probed and judged like any other
  (#3118). Whether the content is opaque is a property of the atlas, not of which
  display processor weaves a part of it, so the probe reads the whole content rect,
  before any segment's crop, and every DP that weaves the window follows the one
  verdict: the session's DP as before, and each segment DP, which the segment manager
  tells `set_transparency_active` on a change only and brings to the verdict before
  its first weave (lifecycle create, window-handle hand-off, the hub moving to another
  adapter). A segment DP without the slot keeps its transparency active (one WARN).
  The verdict reaches every DP in the same app frame, so see-through content is woven
  idle on a split frame for exactly as long as on a whole one (the probe's lag), never
  longer. The chain is one per window, also for a window that straddles two screens.
  Before #3118 such frames were not probed, counted as carrying alpha, and the segment
  DPs never got the verdict, so a transparency-capable window on a second display
  stayed on the composed chain with its segment DP's capture running all session.
- When the hub moves to the adapter of the window's new screen (re-home, #3118), the
  verdict is kept: the new DP starts ACTIVE or IDLE as the old one was, not IDLE by
  default, so see-through content is not woven idle while the new probe catches up;
  the new target is created on the composed chain, and if the session was on the
  opaque chain with opaque content it goes back to it after 12 opaque frames
  (`COMP_LAZY_PRESENT_CHAIN_CARRY_FRAMES`, enough for the new probe to have judged
  the content) instead of the full dwell. A frame with alpha in between resets that to
  the full dwell, as always.
- A switch builds the new chain while the old one still shows and retires the old one
  only once the new chain's first frame is on screen (make before break, #3096), so
  the window is never empty between them. A switch to the opaque chain that fails
  leaves the composed chain untouched and stops trying for the session. A switch back
  to the composed chain that fails leaves the opaque chain in place and is retried
  about once a second (`COMP_LAZY_PRESENT_CHAIN_RETRY_FRAMES`, one WARN at the first
  failure and one when a retry succeeds).
- The opaque chain is never bound to the app's own window. It is bound to a child window
  that covers the client area, made for that chain and destroyed when the chain is
  retired (#3129, `util/comp_child_window_win.h`). DWM keeps showing the last frame of a
  released HWND flip chain for as long as its window lives, and the composed chain above
  showed it wherever alpha is 0: a dark outline around a see-through model. Nothing done
  to the app's window clears it (redraw, resize, cloak, hide and show, a new DComp
  target). The session starts on the composed chain and every opaque chain a switch
  builds is on a child, so no sequence of switches leaves a frame behind. The child is
  disabled, so mouse and keyboard input reach the app's window as before; it lives on its
  own thread, which the compositor never waits for (while it is being created the
  composed chain keeps presenting); and the display processor keeps the app's window as
  its anchor. An opaque second composition swapchain on the same visual would also leave
  no frame, but it is never promoted to independent flip, which is why the opaque chain
  exists.
- Not engaged, so unchanged: sessions that did not ask for a transparent background,
  client-presents sessions, `DXR_LAZY_TRANSPARENCY=0`, a DP without
  `set_transparency_active`, a hub whose alpha probe cannot be created, `DXR_PRESENT_OPAQUE=1`, and the in-process D3D11
  compositor's own legs (they run no alpha probe). It is on by default; `DXR_LAZY_PRESENT_CHAIN=0` keeps the
  composed chain for the whole session.

Why it matters, measured on the hybrid laptop (RTX renders, Intel iGPU scans out a 4K
60 Hz Leia panel; the Vulkan model viewer in-process, woven on the D3D11 hub, full
screen 3840x2160, 40 s runs, same build). The app asks for a transparent background
and its frames are opaque almost all the time:

| chain | frames/s | queue depth | flip refresh predictable |
|---|---|---|---|
| composed, depth pinned to 1 | 30.6-31 | 1 | - |
| composed, default governor | - | 2-3 for 30 s | flips land on irregular refreshes; the weave-to-scanout horizon handed to the eye predictor is wrong by 2-3 refreshes for tens of seconds |
| opaque (`DXR_PRESENT_OPAQUE=1`) | 60.0-60.1 | 1, half a second after going full screen | 99.6 % of frames, from the start |

So the start-up lag on that box was opaque content presented through the composed
chain, and the lazy present chain moves it to the opaque chain after the 2 s dwell.

## Vulkan on a GPU without D3D↔VK interop: the CPU-readback route (#2708)

The live VK path on Windows presents through the **DComp bridge**
(`comp_vk_native_target.cpp`): the compositor renders into D3D11 NT-shared
textures imported into Vulkan, and a D3D11 premultiplied composition swapchain
carries the alpha to DWM. The Adreno X2 Vulkan driver (Windows on ARM64) cannot
import those textures (`vkAllocateMemory` -3 for every handle type), cannot open
VK-exported memory in D3D, exposes no shareable semaphore, and grants an OPAQUE
`compositeAlpha` only. Without the bridge a transparent VK app presented opaque:
black de-occlusions, and the Local2D bubble lost its alpha shape.

When the import is unavailable (no `VK_KHR_external_memory_win32`, or the first
real import fails) the bridge keeps its swapchain and DComp binding and moves the
pixels through the CPU instead: the ring images are plain VK-owned images, and
each present records `vkCmdCopyImageToBuffer` into one of three host-visible
(cached where offered) buffers with its own `VkFence` and hands the slot to a
present worker thread, which waits that fence, `UpdateSubresource`s the bytes into
the swapchain back buffer and presents (the newest finished slot only, if it ever
falls behind). The frame thread never host-waits the copy of the frame it just
rendered. The bytes are the same premultiplied BGRA the zero-copy route copies, so
DWM blends the **live** desktop with no capture lag. Cost measured on Adreno
X2-45: **+1.9 ms per frame at 1080p, +7.8 ms at 4K** (x64 under Prism; native
ARM64 1.3 / 6.0 ms), off the frame thread and with no extra frame of latency. One
WARN names the route; an INFO every 10 s reports the readback time.
`DXR_VK_TRANSPARENCY_READBACK=0` is the kill switch. A GPU whose import works never
takes it.

The DP is configured exactly as on the D3D11 live path (`client_presents=false`):
it composes the WGC desktop capture **under** the atlas before the weave, so the
de-occlusion band (pixels where only some views are transparent) carries desktop
pixels, and its post-weave alpha-gate zeroes the all-views-transparent holes so
DWM shows the live desktop there. On Adreno the Leia DP cannot import the
capture's D3D11 texture either, so this needs its CPU staging-upload of the
capture (leia-plugin#540) **without** forcing the gate to flatten the holes
(leia-plugin#543); a plug-in without it gates nothing and the window presents
opaque. Separately, a transparent request that still ends on an OPAQUE swapchain (the
kill switch, or the bridge failing outright) is now composited as opaque, like
`DXR_PRESENT_OPAQUE`: the Local2D/zones blend flattens instead of emitting alpha
nobody blends.

## Rules (each learned the hard way)

1. **Shaping only punches through what you carve.** Kept surface (OS frame,
   chrome bands/rects) shows the bake wherever it is not opaque content.
   Chrome in a baked+shaped app therefore has exactly three options: hide it
   while transparent (product default for the demos), keep it and accept
   bake in its transparent padding, or make it tight/opaque.
2. **Frame and shaping are exclusive per-moment.** A region suppresses the
   DWM themed frame, and a `WS_EX_NOREDIRECTIONBITMAP` window cannot paint
   the classic fallback — a shaped framed window shows *no* frame. Toggle
   between framed-unshaped (positioning) and borderless-shaped (product).
   Never change window styles while shaped (the flip-chain window vanishes).
3. **Independent Flip belongs to unshaped-baked only.** Any punch-through
   (shaped) window is Composed by construction: a flip surface scans out its
   full opaque rect, and per-pixel-alpha hardware planes are not reachable
   through HWND flip chains (#833, measured dead ends).
4. **Baked composition requires session adapter == the panel's scanout
   adapter** (`DXR_VK_FORCE_GPU=igpu` on Optimus boxes): cross-adapter WGC
   delivers black/no frames → holes flatten to black (the "opaque squared
   Local2D" failure; leia-plugin#119).
5. **Bake lag breaks ordinary desktop interaction — it is not a narrow
   residual.** *(Corrected 2026-08-10; the earlier wording claimed drags were
   clean and animated content behind was an edge case. That was wrong and it
   understated the failure.)* Moving **our own** window over a *static*
   desktop is clean, because the ~1-frame-old full-monitor capture is
   pixel-identical at any position given capture self-exclusion. But
   **dragging any other window behind ours makes the background visibly
   smear** — verified by hand on the panel — and that is ordinary desktop
   use, not a corner case. It is **not tunable**: bisected one knob at a
   time, a fresher capture (uncapped vs 66 ms) changes nothing and painting
   more often (61 Hz vs 22 Hz) is *worse*. It is bake or don't. True dynamic
   live↔baked switching on drag brackets would need runtime swapchain
   recreation — not implemented, by choice.
   **Consequence: live is the shippable composition mode for overlay apps**,
   and baked is only defensible for content with no meaningful background
   behind it. Measured cost of choosing live, cursor parked, six-lever
   avatar config: **+4.90 system points, essentially all dwm** (10.36 baked
   → 15.26 live) — the price of a correct background.
6. **Window-space-stamped chrome under baked composition needs plug-in
   ≥ v2.1.1** (leia-plugin#121, fixed): older DPs dropped it from the gated
   output (present in the input atlas, missing after the gate). Local2D
   chrome (post-weave composite) remains the most portable path.
7. **Late-weave latency-1 pacing halves a saturated pipeline** — governed
   since runtime v2.4.1 (#850/#851): the opaque flip chain enables the
   late-weave waitable (maxFrameLatency=1), which removes all frame
   overlap — measured on a GPU-saturated Unity app: ~4 ms better weave
   R p50 for **−63 % fps** (20 vs 54.5 fps), with the WGC bake exonerated
   by decomposition. The saturation auto-backoff (default-ON) drops to
   depth 2 when the pipeline can't make rate (one-shot WARN;
   `DXR_LATE_WEAVE_MAX_LATENCY=N` pins, `DXR_LATE_WEAVE_AUTOBACKOFF=0`
   opts out). The R metric alone hides this trade — always record fps
   beside it, and prefer trimming the app under one refresh over relying
   on the backoff (it is a safety net, not a target).

## What each app uses

| App | Transparent-mode combo | Notes |
|---|---|---|
| cube test apps | baked + unshaped | Full-cover content ⇒ no holes to punch; gets Independent Flip. `DISPLAYXR_TRANSPARENT_BG=1` + env. |
| avatar (`displayxr-demo-avatar`) | **live + shaped hybrid (the default above)**; framed `B` positioning mode is unshaped | Silhouette+bubble region; de-occlusion band baked by the DP. Known open: RMB-drag 3D stutter under live+shaped, bisected to NOT be the pacing (#908). |
| modelviewer (`displayxr-demo-modelviewer`) | opaque scene default; `Ctrl+T` = baked + shaped, chrome hidden, RMB-drag to move | Region from view-0 alpha via `dxr::ClickThroughRegion`; toast band kept in-region. |
| gaussiansplat (`displayxr-demo-gaussiansplat`) | baked + unshaped *(shaping wiring pending)* | Kit-cached HUD landed; punch-through follows the modelviewer recipe. |
| Unity provider overlay | shaped (region from rendered alpha); present path = whatever the runtime session uses | The origin of the shaping technique; gets baked composition with the same env, no plugin changes. Baked+shaped on the D3D12 DP requires plug-in ≥ v2.1.1 (leia-plugin#126 replaced the alpha-sentinel gate with the D3D11-style sentinel-free compose-under; halo + opaque-bubble defects on older plug-ins). Works on the default D3D11 path too — no `-force-d3d12` needed. |

Present-path env: `DXR_PRESENT_OPAQUE` (default off). App-side building
blocks: displayxr-common ≥ v2.6.0 (`vk_overlay_kit.h`,
`vk_clickthrough_region.h`, `win_window_drag.h`).

### `DXR_PRESENT_OPAQUE` stays opt-in — the default-on question is ANSWERED, not open

#833 landed the flag default-off and deferred the default flip "after HW soak
(drag/phase-snap, 2D/3D transitions, VK-bridge flip eligibility)". That soak ran
on 2026-09-02 and the answer is **no**. Do not re-open it as an oversight.

The mechanism works and reproduces. Four **alternating** runs on `cube_handle_d3d12`
(transparent session, per-process attribution, in-process) gave dwm **114.9 → 15.6
ms/s, −86.4%**, rank-separated with the worst pairing 96.2 ms/s apart; app iGPU
138.7 → 119.0 (−14.2%), also rank-separated; app dGPU unchanged. Alternation matters
here because the dwm term on the reference box is a documented **per-run** coin flip
(~0 ↔ ~150 ms/s regardless of arm, #1144) — within-arm spread was ≤4.5 against a
between-arm gap of 99.3, so it tracked the arm, not the toggle. Cadence is a **pacing**
result, not throughput: 60.00 with sd 0.000 versus 59.67 with sd 0.298, a mean gain of
0.33 weave/s that is not worth quoting as speed.

**It still must not ship on, because the benefit and the cost land on the same app
class** — which is exactly the matrix at the top of this file:

- **unshaped + opaque** → the whole win (Independent Flip, dwm ≈ 0) **and bakes
  everywhere the window covers**. Maintainer verdict on the live panel: *"not good —
  am seeing bg capture everywhere, should be only in deocclusions, rest should be
  punch through."* That is the *Baked × Unshaped* cell behaving exactly as documented.
- **shaped + opaque** → the correct look (live punch-through in the carved holes,
  bake only in the blend band) but the region denies flip promotion, so it stays
  `Composed` and buys **no dwm saving** (10.7 vs 10.2).

So the class that gains the performance is the class that loses the look. On a shaped
app the flag's value is that the opaque flip chain carries the late-weave **waitable**
— pacing and latency, not GPU. Quote it that way.

Not settled by that soak, and still open if anyone wants them: the **D3D11 service**
path (different code from the in-process compositor tested here; the default would
cover both), and **VK-bridge flip eligibility**.
