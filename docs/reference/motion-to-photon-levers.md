# Motion-to-photon levers and their defaults

Every runtime knob that changes how long it takes a head movement to reach the panel, what each
one actually does, and what it is set to out of the box on each GPU topology.

**The short version:** late weave and repaint are the levers that carry the product. Everything
else is either a fallback for hardware that cannot do those, a probe, or an experiment that has
not paid off yet. If you are reading this to decide what to turn on: turn nothing on. The defaults
are the tuned configuration.

**Scope.** This covers the *runtime* side only. A display processor may also do pose re-sampling
of its own inside the weave — that is DP-internal behaviour, it varies by vendor, and it is
documented in the vendor's own plug-in repo (see [`docs/vendors/README.md`](../vendors/README.md)).
The only thing the runtime guarantees a DP is a well-paced weave with a fresh pose; what the DP
does with it is the DP's business.

## Terminology — present, repaint, weave (agreed 2026-09-03)

Three rates, defined from the app outward. Use these words in issues, reports and reviews;
since #1339 the `[WITNESS]` log line names its columns the same way.

| term | meaning | ideal | `[WITNESS]` column |
|---|---|---|---|
| **present rate** | app frames per second — what the app produces | the app's own cadence (under `DXR_APP_FRAME_DIVISOR=D`: refresh ÷ D, exactly) | `present/s` |
| **repaint rate** | extra re-weaves of the *last* app frame at a fresh eye pose (#868) — no new app content | fills the refresh slots the app does not use | `repaint/s` |
| **weave rate** | present + repaint — everything that reaches the panel | ≈ display refresh, and **steady** | `weave/s` |

`present/s + repaint/s == weave/s` holds to 0.00/s in the witness (the two weave counters are
stamped at the weave mark, the panel-flip counter after a `SUCCEEDED` present — two instruments
that agree, so nothing is lost between them).

**Transition, one release only (#1339).** The line used to name two of these the other way
round: its `weaves/s` was the present rate and its `presents/s` the weave rate, because the
panel flip was named after the DXGI `Present` call. That collision cost a review.
For **one release** the `[WITNESS]` line is emitted in its **old shape verbatim** — `presents/s=… weaves/s=… repaints/s=… mode=…` — with the agreed keys **appended after `mode=`**: `present/s=… repaint/s=… weave/s=…`. Every existing parser anchors contiguously from `[WITNESS]` through `mode=`, so the new keys can live nowhere *inside* that span without silently zeroing it (a mirror's ladder proved this against an earlier draft that put a `(legacy keys: …)` tail after `mode=`). Old regexes keep matching unchanged; new parsers read the three new keys from the tail. Next release the old trio is removed and the new keys move to the front.

Two rules that follow from the definitions:

- **Never quote the weave rate alone.** It can read 58/s while the present rate is 0.4/s — a
  repainted still image at panel rate, indistinguishable from health in that column. Report
  all three.
- **A fill that lowers the present rate is a defect, not a trade.** Under the partition the app
  is paced to an exact schedule; if repaints cost it frames, they are landing in the slot its
  next frame needs (queue theft — `u_repaint_gate.h`). Measured on the hybrid reroute in #1339.

## The central trade

There are two ways to stop the viewer seeing a stale eye position, and they are alternatives, not
a stack:

| | Approach | What it costs |
|---|---|---|
| **A** | Let frames queue (`DXR_DEFER_PRESENT`, since **removed** — see below) so that a DP capable of re-sampling the pose at submit time has something to correct | +1 frame of eye-pose staleness, which the DP-side correction is supposed to pay back. Measured null twice. |
| **B** | Never let the weave go stale in the first place — **repaint** re-weaves the last atlas at display rate with a **fresh** eye pose | A repaint costs GPU time even when the app has produced nothing new |

**We ship B.** Repaint runs at the display rate, so the woven pose is at most one refresh old
regardless of how slow the app is. That plausibly makes DP-side submit-time correction redundant
*by construction*: the staleness it exists to remove is already being removed every refresh.

That is the reasoning behind the defaults below — repaint and late weave on, deferred present off.

## Latency levers

### `DXR_LATE_WEAVE` — **default ON** (all paths)

Weave as late as possible before scanout rather than at submit time. This is the single largest
win we have, and it is the product behaviour on every path:

```
VK         96 -> 17 ms
D3D12      62 -> 17 ms
D3D11      32 -> 17 ms
workspace  29 -> 17 ms
```

`DXR_LATE_WEAVE=0` opts out, for A/B or triage only. It is also a **settable** lever: the
Dashboard's Developer settings ("Turn off") or `displayxr-cli perf set DXR_LATE_WEAVE 0` stores
it per user, so it reaches apps the Dashboard never launched; `perf reset DXR_LATE_WEAVE` undoes it.
Each read site caches it once per process, so it applies to apps started afterwards — restart the
service for workspace apps. An environment variable still outranks the stored value.

| Companion | Default | Effect |
|---|---|---|
| `DXR_LATE_WEAVE_MAX_LATENCY` | `1` | Frame-latency depth, clamped to `1..LATE_WEAVE_MAX_DEPTH`. On the desktop-Linux present_wait tier an explicit value **pins** the depth and turns the #2119 governor off for the session |
| `DXR_LATE_WEAVE_AUTOBACKOFF` | on (`0` disables) | Backs the depth off when probes fail; dwell 30 s, doubling per failure, capped at 5 min. On the desktop-Linux present_wait tier `0` holds the depth at 1 (no lag floor, no slip escalation) |
| `DXR_LATE_WEAVE_SLIP_CAP` | on (`0` restores the pre-2026-09 policy) | Caps slip-rate escalation at `needed_depth() + 1`, requires three clean slip windows before a return probe, and doubles the probe dwell when a slip escalation follows a probe within two dwells (30 → 60 → 120 → 300 s; measured: the 2↔3 cycle converges instead of running forever) |
| `DXR_LATE_WEAVE_SLIP_ESCALATION` | on (`0` switches it off) | Slip-rate escalation on the Windows governor: 10 slow frames in a 120-frame window add a queue level. On the Leia panel a few slow frames at take start held depth 2 for 60 s, which left the lens right (the horizon follows) but lengthened every `xrLocateViews` eye ask from about 32 to 48 ms, and look-around error is the larger term. With it off a jittering app drops the odd frame at depth 1, and an app that truly misses frames loses frame rate; an app whose frame cost needs the depth still gets it through the starvation path. Off stays opt-in until that trade was judged by eye. |
| `DXR_IPC_PREDICT_GRID` | off (`1` switches it on) | Windows service: `xrWaitFrame` promises an IPC client the vblank its frame will be scanned out at, instead of now + 2 periods. Opt-in: a client that waits for frame N+1 before it commits N, and a workspace window on a secondary screen, do not get the right vblank yet. |
| `DXR_LATE_WEAVE_SCANOUT_WAIT` | auto (`0` forces off, `1` forces on) | The D3D11 in-process / hub chain and the D3D12 tier's own chain (`late_weave_stage2_gate`; the D3D12 chain exposes no `IDXGISwapChainMedia`, so there it stays off unless forced). The stage-2 scanout wait (weave only once the previous present is on the glass) runs only when DXGI reports the chain scanning out directly (`OVERLAY` / independent flip, confirmed over 30 frames); it is off while DWM composes the window (`COMPOSED`) and while the mode is unknown. On a composed chain DWM picks presents up at the vblank, so a present made just after scanout always misses it: depth 1 ran at 30 fps, the governor churned between depths, and every change moved weave→scanout by a refresh, which showed as 3D stutter (#2564). Off on such a chain: depth 1 holds 60 fps at a constant ~33 ms on the 8K box |

Late weave depends on present-timing feedback from the swapchain. Where the platform does not
provide it, it is **dormant** rather than wrong — see the topology table.

**Desktop Linux (Vulkan, #2059).** Two sources, chosen per session, both behind `DXR_LATE_WEAVE`:

| Tier | Source | Covers | Log line when it engages |
|---|---|---|---|
| present_wait (#2060) | `VK_KHR_present_wait` — acquire blocks until present id N−(depth−1) hit glass; depth governed since #2119 (below) | **enable2 apps** (Unity and anything using `xrCreateVulkanDeviceKHR`: the runtime chains `presentId`/`presentWait` itself) | `#902: late weave on VK_KHR_present_wait — pacing on present id N-0 hitting glass (depth governed (#2119) …)` |
| measured grid (#2062) — **opt-in, `DXR_LATE_WEAVE_LINUX_GRID=1`** (#2068) | the window system's presentation feedback anchors `comp_vblank_grid.h`: native Wayland `wp_presentation` (`presented`: timestamp, refresh, seq, `vsync`/`hw_clock`), X11 Present `CompleteNotify` (`ust`/`msc`) | **enable1 apps** that did not chain the features, and any session where present_wait never resolves | `#902: late weave on the measured grid — period …, … (grid source: wp_presentation \| x11-present)` |

**present_wait depth governor (#2119).** Depth 1 is only free when a present reaches glass within
one refresh of its commit. A windowed surface on a composited desktop (GNOME/Wayland) reaches it
about two refreshes later, so at depth 1 the next weave waits a whole extra refresh and the app
runs at half rate — measured on ds1-linux (Intel PTL, GNOME 50, in-process Unity player, 60 Hz):
**30.0 present/s at depth 1, 58.0 at depth 2, 55.5 with `DXR_LATE_WEAVE=0`**; the GPU clock is
not involved (33.6 with it pinned at 2.5 GHz). So the depth is derived from measurements, base 1
everywhere, ceiling 4:

- **effective depth = max(lag floor, slip level).**
- **Floor** (`util/comp_late_weave_depth.h`) — every signal is one the pacer already measures:
  - **Raised by lag.** EMA of commit-to-glass (`wp_presentation` presented − `vkQueuePresentKHR`
    return; on X11 the return of a present wait that blocked), taken **only from presents committed
    with 0 of ours outstanding**, each sample clamped to EMA ± 0.5 period. The floor rises to
    round(EMA) once the EMA reaches floor + 0.5 periods: 2 on a composited window, 1 on direct
    scanout. Never lowered by lag — how much of a sample taken behind our own queue is queueing is
    not observable (a FIFO that withholds the frame adds a period per present ahead; GNOME's
    pipelined compositor adds nothing).
  - **Raised by starvation.** In a 30-frame window, ≥ 24 frames that both waited ≥ 0.8 period in
    the pacer and took ≥ 1.5 periods → one level up. This is the depth-1 serialisation signature,
    and it catches a wrong lowering within about a second.
  - **Lowered by slack.** At depth d the pacer waits on present N−(d−1). If over a dwell ≥ 95 % of
    those waits return in < 0.1 period (the present was already on glass), the pipeline has a period
    to spare → one level down, no probe. On a 2-period compositor the wait on N−1 stays ~0.7 period,
    so depth 2 holds; on a 1-period target it is ~0, so depth 1 follows after the dwell. The dwell
    starts at 5 s and doubles (to 300 s) when a raise follows a lowering within two dwells; the lag
    EMA is re-learned after a lowering.
  - **Drain.** After any raise, a frame is not admitted while more than depth − 1 of ours are
    outstanding (Wayland: committed − answered feedback tags; bounded wait of 1.5 periods), so a
    slot filled at the lower depth cannot stay queued — round 4 left the residual at 2.97 periods for
    ~50 s after a revert.
  - History: subtracting nothing from the lag ran away to depth 4 (residual 1.99 → 3.99 periods);
    subtracting depth − 1 or the outstanding count misread the pipelined compositor and dropped to
    depth 1 (30 present/s for two minutes); a 1 s throughput probe worked but cost a second at half
    rate per probe plus the leftover queue. Depth 2 is cheap: the #206 weave→scanout horizon measured
    the same at depth 1 and 2, while mutter flips its own buffering between 1 and 2 periods within a
    run (5 s windows at depth 1: 59, 34, 97, 60, 61, 60, 58, 24, 98, 61 presents/s).
- **Slip level** — the shared slip machine `util/comp_feedback_pace.h` (the Windows governor's
  rules, also used by feedback pacing) fed with "paced frame interval > 1.55 periods". On this tier
  it banks **no** level above the floor (`banked = 0`; feedback pacing keeps 1): measured on the
  second CI build, a 58 fps app slipping from GPU jitter escalated 2 → 3, ran at 58 fps either way,
  and paid a full period of residual. A slipping window at the cap logs
  `#2119: slip window at the depth cap …` (at most every 30 s) instead.
- The app's predicted display time follows the depth: at depth > 1 `xrWaitFrame` returns the
  measured `wait_frame → weave + weave → scanout` lookahead (#867's formula) instead of `2 × period`.
- `DXR_LATE_WEAVE_MAX_LATENCY` set = pinned depth, governor off; `DXR_LATE_WEAVE_AUTOBACKOFF=0` =
  depth 1. Inert when the tier latches off. Every change logs one WARN (unthrottled) naming the
  signal: `#2119: late-weave depth 1 -> 2 (commit-to-glass lag; … floor 2, slip level 1, …)`.
  With `DXR_WEAVE_CADENCE_TRACE=1` the 5 s `#206` residual line carries the governor state:
  `| depth 2 (floor 2, slip level 1, governed), lag at 0 outstanding 1.98 periods, outstanding at last commit 1, drains 0`.

`VK_GOOGLE_display_timing` stays the grid source wherever a driver has it. The feeder ignores
samples without `vsync`, counts `discarded` / `SKIP`, refuses a feed whose timestamps are not in
`CLOCK_MONOTONIC`, derives the period from the vblank counter when no refresh value is given, and
logs one `#902: <source> feed — …` line per state change. `DXR_VK_PRESENT_FEEDBACK=0` turns the
feeder off.

**Measured (Intel, GNOME, 60 Hz, window 1:1 on the panel, #2068):** the present_wait tier costs
nothing (59.2–60.0 presents/s on vs 59.4–60.0 with `DXR_LATE_WEAVE=0`, Unity). The grid tier at
the fixed 1.5 ms margin cost a quarter of the frames (40.5–43.4 vs 52.9–56.7, native enable1
app): a composited desktop latches client buffers *before* the vblank, so a weave aimed just
before it is shown a refresh late. **Feedback pacing (#2068, opt-in `DXR_LATE_WEAVE_LINUX_PACE=1`).** The present_wait latency-1
behaviour for enable1 apps: before weaving frame N the compositor waits, bounded at 1.5 periods,
until the `wp_presentation` feedback for commit N−latency has arrived (it is on glass, or was
discarded). Rationale: same compositor, same runtime FIFO swapchain, an enable2 app paced by
present_wait measured a 0.90-period weave→scanout residual and an unpaced enable1 app 2.5–3.1 —
the difference reads as frames queued in FIFO, which pacing removes. `DXR_LATE_WEAVE_LINUX_PACE_MAX_LATENCY`
(1..4, default 1) mirrors `DXR_LATE_WEAVE_MAX_LATENCY`; slip rules mirror the Windows governor
(`util/comp_feedback_pace.h`: a wait that times out is a slip, ≥ 10 slips per 120 waits escalates one
level capped at base + 1, three clean windows plus a 30 s dwell probe back, a failed probe doubles
the dwell up to 300 s, `DXR_LATE_WEAVE_AUTOBACKOFF=0` holds it; three slips before any success turn
it off). Wayland only — X11 Present carries no tag of ours yet. Logs: `#902: pacing enable1 weaves
on wp_presentation feedback (latency 1)`, and under `DXR_WEAVE_CADENCE_TRACE=1` every 5 s
`#2068: feedback pacing — waits N, slips M, mean wait X ms (latency D)` next to the `#206` residual.
The swapchain's real depth is logged once per target: `#2068: VK native swapchain — N images
(surface minImageCount M, …), FIFO`.

**Measured on a composited Wayland desktop (GNOME, Intel, 60 Hz, `DXR_WEAVE_CADENCE_TRACE=1`): the
weave→scanout residual is 46.0 ms — 2.76 refresh periods** (`#206: last measured weave->scanout
residual 46.01 ms (2.76 refresh periods, n=102)`). That is the real latency budget behind a
desktop compositor, which composes on one refresh and scans out on a later one, and it is the
number any late-weave benefit on Linux must be judged against. Late weave can only move the weave
*within* a period; the whole-vblank pipeline delay is the compositor's.

So on desktop Linux the grid tier **learns the compositor's latch** (`util/comp_late_weave_adapt.h`),
in units of *vblanks from commit to glass*. The desktop's pipeline sets a floor (the fewest any
commit has needed); an aimed frame that takes one vblank more committed after the latch and is a
miss. Before aiming anything the gate watches 30 frames it did not delay, and starts the lead at
the smallest commit-to-vblank gap that still made the floor (less the wake margin) — a lead known
to hit — then probes it down 0.5 ms per 120 hits and adds 2 ms per miss. When lead + weave +
margin no longer fit in a period it turns itself off for the session (`#902: grid late weave OFF
for this session — …`). (The first cut called every frame landing after its aimed vblank a miss,
which behind a compositor is every frame: the panel log was `lead 12.17 ms, aimed hits 0, misses
4 [OFF]`.) The tier is **opt-in** behind `DXR_LATE_WEAVE_LINUX_GRID=1` until a panel A/B shows it
holds the present rate. Without the opt-in an enable1 session logs `#902: grid late weave NOT
engaged — opt-in on desktop Linux …` and the grid is still fed. `DXR_WEAVE_CADENCE_TRACE=1` logs
the `#206` residual — as per-5 s window statistics (n, mean, p50, p95, max, % above 1.5 periods), not
a single sample, because early samples are transients — and `#2068: grid late weave — desktop floor N vblank(s) commit-to-glass; …
lead …, aimed hits …, misses …` every 5 s.

**The governor's depth is a lever on the eye predictor, not just on fps (measured 2026-09-10).**
Every queue level the governor adds moves the flip one whole period later, and #1437's learned
pipeline offset follows it with ~0.5 s of lag — so every depth change is ~0.5 s of a
whole-period-wrong horizon plus a 16.7 ms step in what the predictor extrapolates over. On a
sub-60 app the governor *flaps*: slip-rate escalation adds a level per 2 s window with ≥ 8%
vsync-doubled frames, the return probe removes one after 300 calm frames, and a ~50 fps app
sits on exactly that boundary. The 3DLuma Unity avatar on this box (48 fps on either GPU,
agent off, untracked, 90–150 s legs, `DXR_DP_FORWARD_HORIZON_TRACE`):

| governor | depth changes / 90 s | depth range | wrong-slot (pooled) | app fps |
|---|---|---|---|---|
| old policy | 8–10 | 1–4 | 23% | ~56 |
| `SLIP_CAP` policy (this default) | ~4 | 1–3 | 20% | ~55 |
| `DXR_LATE_WEAVE_AUTOBACKOFF=0` (depth held at 1) | **0** | 1 | **2.3%**, 0.2 ms mean error | ~44–48 |

The governor buys ~8–12 fps on an app that cannot make rate and pays for it with a 10× worse
slot call — the trade its own comment names as wrong for a 3D display. `SLIP_CAP` damps the
flap (the slip path stops at `needed_depth()+1`; the starvation path is uncapped and can still
reach 4; converging dwell) but cannot remove it while slip escalation exists; whether
slip escalation should be **off by default** (keeping only the starvation backoff for genuinely
serialized pipelines) is the open product decision, recorded on the issue.

**Android (Vulkan, grid tier) — FIFO queue drain (#2629).** Android has no `VK_KHR_present_wait`,
so its late weave is the grid tier on `VK_GOOGLE_display_timing`: it sleeps toward the next
predicted vblank but never waits on a previous present, so nothing bounds the FIFO queue except the
image count. The period is re-read every ~500 ms; when the panel drops (90 → 60 Hz) the tier keeps
the faster cadence until then and fills the queue, and producing at the display rate never empties
it again (measured on a phone-class device: weave→present ~2.2 periods at 90 Hz, ~4 at 60 Hz). The
drain (`util/comp_queue_drain.h`) sleeps **one extra period** before one weave when the queue is
provably deep — a longer period was just measured, the #206 residual sat above threshold (floor +
0.75 periods, 2.5 while none is known) for 3 samples, or acquire blocked > ¼ period 3 times
in a row (with a floor known, only together with a residual above it) — then judges it on the min of
the first 3 residuals of presents at or after the drained one against the min of the last 3 before it
(minima, because queue depth is a floor effect and the residual jitters ~6-7 ms, about the bar
itself). Min down ≥ ½ period: it was queue, and the next drain
may follow at once (one slot per settle). Otherwise the residual is the pipeline's floor: the floor
is raised to it (probed), backoff 5 s doubling to 60 s. **The floor is also learned passively**
(device round 2): a one-frame backlog sits ~1 period above the floor (36 ms on a 19 ms floor at
60 Hz, 2.15 periods) — under any absolute threshold — so the floor is the lowest level the residual
has held this refresh period, a level being the min of a block of 3 samples that two consecutive,
disjoint blocks both reached (one lucky low sample cannot set it; nothing under 0.5 period counts).
While the floor is only passive the threshold never exceeds 2.5 periods, because a passive floor
may have been learned on an already-full queue; a later sustained lower level lowers a probed floor
again. The floor resets on any period change. Logs are events only:
`#2629: queue drain: skipping one vblank (…)`, `#2629: queue drain: drained — …`,
`#2629: queue drain: not queue — … floor learned …`. Kill switch `setprop debug.dxr.queue_drain 0`
(and off whenever late weave is). A no-op drain whose post-drain min is above 3.5 periods learns
nothing (`not drained (N periods is not a plausible floor; not learned)`; measured floors are
1.4–3.4) and just backs off.

**One frame per vblank (#2629, `util/comp_grid_rate_cap.h`).** On device the drain worked at 90 Hz
but the queue refilled, and at 60 Hz it could not drain at all: the tier slept only while the next
vblank was further than its budget, the budget (a high-water of the weave cost) included a blocking
acquire, so on a full queue the budget reached a period, the tier stopped pacing and the producer
free-ran into the queue. With the cap the tier books, at every present, the vblank that frame will
be SHOWN at (FIFO, from where its present actually returned), and each weave takes the usual
late-weave aim when the next vblank is reachable, and is pushed past the booked vblank only when,
at its budget, it would land on it (that sleep may reach 2 periods: the producer is ahead of the
panel there, and a shorter cap left it weaving early forever after one overrun). A **late** weave
(next vblank out of reach) depends on the pacing mode (`util/comp_grid_pace_mode.h`): **AIM**, the
default, sleeps toward the vblank after (19 ms at 60 Hz on an app that fits the period, but an app
whose render + weave exceeds the period is held to one weave per two vblanks — 65.7 weaves/s at
90 Hz); **THROUGHPUT** weaves at once (80.9 weaves/s there, but each weave up to a period early: on
the 60 Hz app it put the residual at 20/36 ms alternating and fed a drain loop). Over 1 s windows
the controller moves AIM → THROUGHPUT only when weaves/vblank < 0.9 **and** > 10 % of weaves took
the late sleep; the probe's first window must beat that AIM rate by 5 % or it returns to AIM with a
backoff (5 s doubling to 60 s); a proven THROUGHPUT stays until the refresh period changes. Each
change logs one `#2629: grid pacing …` WARN. The drain's floor is per mode (forgotten on a mode
change), and in THROUGHPUT only the absolute 2.5-period threshold (or a probed floor above it)
applies, so early weaves never read as a backlog; as a backstop, more than 3 drains in 5 s whose
level does not stay down back off (`#2629: queue drain: more than 3 drains in 5 s …`). With the cap
on, the weave budget is the **p90 of the last 32 weave costs** rather than a decaying high-water
(which one long frame tripled: 3.45 → 12.80 ms in one 60 Hz phase). Booking from the actual present return is what keeps an overrun from colliding
with the next weave — the media player at 30 fps with repaint filling every other vblank regained a
queued frame ~7 s in on round 1. The acquire's duration, and on a repaint (runtime-owned queue) the
host wait on the acquired image, are subtracted from the weave cost. App frames and repaints share
the cap; a producer slower than the panel never meets the push. With `DXR_WEAVE_CADENCE_TRACE=1` /
`debug.dxr.weave_cadence_trace 1` the 5 s `#206` line carries `pacing AIM|THROUGHPUT (weaves/vblank
AIM … THROUGHPUT …, probes N) | cap aimed N late N now N pushed N skipped N, budget …, acquire …,
repaint wait … | drain floor … (passive|probed), threshold …, drains N`.
Kill switch `setprop debug.dxr.grid_rate_cap 0` restores the old aim **and** the old weave cost
exactly, so `queue_drain 0` + `grid_rate_cap 0` pace like v2.66.15 (only the reported #206
residual differs). Also from #2629: the published #206 horizon on Android starts
**after** `vkAcquireNextImageKHR` returns (post-acquire weave start → actual present), since a
blocking acquire precedes the eye sample; and `setprop debug.dxr.vk_min_images 1` (default off,
an A/B knob) requests `minImageCount` instead of `+1` under late weave, visible in the
`#2068: VK native swapchain — N images …, requested …` line.

### `DXR_WEAVE_REPAINT` — **default ON** (#868)

Re-weaves the last atlas at the display rate while the app is between frames, **with a fresh eye
pose each time**. This is what keeps 3D solid when the app runs below refresh: at 15 fps the app
produces 15 atlases a second but the panel still gets ~60 correctly-phased weaves.

A repaint replays *rendering state only* — it never touches app-owned state.

**The quiet gate is cadence-aware, in vblank counts (#1257).** A repaint must never
compete with an imminent app frame, and the loops originally enforced that with a fixed
constant: repaint only after ≥ 2 panel periods of app silence. That constant made panel
rate structurally unreachable for a present-capped app — at 20 Hz it forbids repainting
the first missed vblank of *every* app frame, and at 30 Hz (interval = exactly 2 periods)
the gate never opens at all (measured repaint/s 0.0). Two rounds of ms-domain
"EMA ± jitter" prediction also failed measurably: a vsynced capped app's intervals are
quantized to period multiples, so honest jitter reads 12–23 ms on a metronomic app, and
repaints presented late in the gap steal the app's own FIFO queue slot — inflating the
jitter the gate was reading (a feedback loop). Since #1257 the gate (`u_repaint_gate.h`)
estimates the cadence in vblank counts — "the app presents every N vblanks", via a
mode-majority / coherent-mean ladder over round(interval/period). An adaptive N = 2 window
exists behind `DXR_WEAVE_REPAINT_GATE=adaptive` (one repaint fills the one missed vblank,
governor-guarded) but is **not the default**: its perf win was real (hz30: 0.0 → ~15-17
repaint/s) yet the trust ladder engages intermittently, the panel cadence breathes
28-50 updates/s, and the eyeball verdict was judder — **the eye grades cadence stability,
not average rate**; a steady 33 beats an oscillating 28-50. At **N ≥ 3 five schedule
variants lost to the legacy gate on hardware** — fires collide with displaced-early
commits, each ~5 ms replay lock hold vsync-snaps into a 16.7 ms app slip, and the loop's
ticks starve on the convoy. The route to panel-rate weaving under a slow app is a **slot
partition** (app every Nth vblank, repaints the rest — the app vsync-quantizes onto its
own slots, so the fire/commit collision never exists by construction, and the schedule is
steady, which is what the eye wants; this is why the FORCE probe succeeds where every
gap-filling schedule failed, measured independently on Arc at −9.5 GPU pts "really crisp"
and on Unity at −14.5 GPU pts with the display rate untouched). Evidence chain: #1257. An app whose predicted frame goes a full period
overdue is hitching, not pacing — the gate then falls open at panel-rate spacing (the
original #868 case). Without a trusted cadence (startup, erratic app, N = 1 — e.g. the
measured 46.7 fps case the old constant protected) it degrades to the legacy 2-period
behavior.

| Probe | Purpose |
|---|---|
| `DXR_WEAVE_REPAINT_GATE=legacy` | Pin the pre-#1257 fixed 2-period quiet gate, for A/B. |
| `DXR_WEAVE_REPAINT_TRACE=1` | One WARN row per ~5 s per loop: real tick cadence, replay/pace durations, per-gate bail counts (#1257 instrumentation). |
| `DXR_WEAVE_REPAINT_FORCE=1` | Repaint every refresh regardless of app rate. Correctness probe; it **will** cost frame rate. |
| `_DIAG`, `_HASH`, `_NO2D`, `_DRAIN`, `_REFLATTEN`, `_APPTHREAD` | Bisect probes from the #868 investigation. Not for production. |

**A fill that loses its fence-park race must hand its image back (#1748).** Since #1264 S1 a
vk_native fill releases the compositor lock while it waits on its GPU fence, and drops its present
if an app frame presented meanwhile. The drop used to return without presenting the swapchain image
the fill had acquired, and Vulkan only returns an acquired image through a present, so every lost
race leaked one image for the life of the swapchain. A few leaks and the next `vkAcquireNextImageKHR`
blocked forever, with the app thread holding the compositor lock: this is why
`DXR_WEAVE_REPAINT_FORCE=1` (which makes the race constant) hung a native-Wayland app within seconds.
The dropped image is now held by the target and handed to the next acquire
(`comp_vk_native_target_hold_unpresented`); a recreate drops the hold. Rare races under the default
gate leaked the same way, so long sessions were exposed too.

**Move fill on native Wayland (#1748, `DXR_WL_MOVE_SYNC_FILL`).** While a move-synced window is
being dragged, the window advances on screen only when a frame woven for its new position is
presented, so the vk repaint loop re-weaves the last atlas at the new position whenever no weave has
chosen an origin for 7/8 of a refresh period. It bypasses the quiet gate and the phase hold (they
keep fills out of a paced app's slots; during a drag the empty slot is the point) but never
`app_frame_in_progress` or the submit window, and adds at most one weave per period, so the FIFO
queue does not deepen. An app that already fills every refresh (FIFO-bound) gets nothing from it,
and in the headless harness even a 30 Hz app was re-woven by the ordinary repaint gate often enough
that the fill's effect stayed within run-to-run noise; the large cadence gain came from the GNOME
extension publishing a move-synced window's geometry every frame instead of every other frame. See
`docs/specs/runtime/wayland-window-geometry.md` §9.

**Repaint weaves outside the app's frame loop, and a DP may not expect that.** A display processor
is entitled to assume a weave cadence tied to app frames, and one that does may degrade — possibly
silently — when repaint drives extra weaves. That is a per-vendor contract question, not a runtime
one; if you change repaint's cadence, re-check it against each vendor's documented constraints.

### `DXR_WAKE_DELAY` — **default off** (adaptive wake delay)

Late weave makes the *display processor's* eyes young. This lever does the same for the *app's*:
an in-process app is woken by `xrWaitFrame` right after the previous weave, locates its views,
renders, and then idles inside `xrEndFrame` until the next weave. A light app's frame therefore
carries eyes that are older than they need to be by all of that idle time. `DXR_WAKE_DELAY=1`
moves the idle time to before the wake; the weave, the present and the promised display time do
not move.

```
cost   = ready - wake - waited for the hub  over the last 64 frames
margin = max(3 ms, p95(cost) - p50(cost))
delay  = (next weave tick - now) - p95(cost) - margin
```

never negative, at most half a refresh period (and `DXR_WAKE_DELAY_MAX_US`), growing by at most 0.25
ms per frame. The wake is stamped after the delay, so the cost does not contain it; the tick is the
end of the weave wait. *Waited for the hub*: on one GPU (DIRECT ingress) a frame that rewrites what
the hub reads (the D3D11 atlas, the 2D planes of a D3D12 or Vulkan frame) first waits on the GPU for
the hub's previous weave. An app woken at once spends milliseconds in that wait, one woken later
none, so it is taken out of the cost; it is timed on the hub's consumer fence. *Ready* is when the
frame can be woven:

| route | ready |
|---|---|
| hub, cross-adapter bridge | this frame's copy landed on the output device (its fence, timed by the thread pool) |
| hub, DIRECT ingress | the producer's fence completed; the submit's return says nothing about the GPU work |
| hub, DIRECT keyed-mutex deposit | arrival at the weave wait; the producer waited for its GPU before the submit |
| a tier's own chain (D3D11, D3D12, Vulkan on Windows) | arrival at the weave wait; GPU cost is **not** in it, so a GPU-bound app is caught by a miss, not predicted |

The cost follows the picture size: on the bridge it holds two copies of the whole atlas, so a
light app has much less idle time full screen than in a small window.

**A miss** sets the delay to 0 at once and holds it for 120 frames, doubling to at most 960 when it
repeats; under a delay below 1 ms it is not held against the delay and doubles nothing. A miss is:
the late slot pick did not weave this frame (its copy was not there, or the pick had fallen back to
the previous one); no present; a weave more than 1.5 periods after the last tick; a flip after the
vblank it was on course for (hub). In short, a lost refresh; and one the frame would have lost
without the delay too is not held against the delay. A frame that landed in the pick's own short
wait after the tick (`DXR_HUB_PICK_WAIT_US`) was woven, so it is no miss. Neither is a weave wait
that did not block (the frame came just after the tick, or the token was there early): the weave
still has most of a period, and it is counted on the tick grid, for at most 8 frames in a row. Nor,
on DIRECT, is a frame ready after its weave started: the hub weaves it anyway, and the vblank check
says whether that cost a refresh. Both raise the p95 cost, which shrinks the delay. **No delay, and
no penalty**, while the app runs below the refresh rate, the present queue is deeper than 1,
repaints are flowing, `DXR_APP_FRAME_DIVISOR` paces the app, a resize or drag runs, the weave tick
is unknown, two frames are in flight, or the app did not call `xrLocateViews` between the wake and
that frame's `xrEndFrame`. Routes that are never delayed: the client-presents (texture) sessions,
the D3D11 and D3D12 tiers' own cross-adapter legs, OpenGL off the hub, and every platform but
Windows.

**IPC clients** (the D3D11 service). The service decides, from its **own** environment; the client
needs nothing. The state is per client. There the weave runs on the service's render thread, once per
refresh, and takes the newest frame the client has committed. By default nothing ties the client to
those ticks: its commit is held to one nominal period per frame on a schedule that starts whenever
the first commit came, so the moment `xrWaitFrame` wakes it is arbitrary and drifts. With
`DXR_WAKE_DELAY=1` the commit is released on the weave tick that takes its frame instead
(`DXR_COMMIT_PACE=3`, which an explicit `DXR_COMMIT_PACE` overrides; the delay is then off), and the
delay is counted from there.

| | IPC client |
|---|---|
| wake | the time the service asked for, or the client's report if it woke earlier; oversleep is part of the cost |
| ready | the end of the commit's work: the client's GPU was waited for, the views are in its atlas. Time behind the render thread's lock is taken out of the cost and shown as `wake_hub_wait_p50_us` |
| tick | the render thread takes the frame; what it does after that does not depend on the client |
| miss | the frame came after its tick, so that weave showed the one before; or the client's GPU was not done within `DXR_FENCE_WAIT_MS`. Not a miss: a tick the render thread skipped with the frame there |
| promise | the scan-out of the weave that will show the frame, on the vblank grid of its chain, with the adapter bridge's extra tick where there is one; now + 2 periods while the client is not in step or no grid is measured |

Only the client that is presented has ticks. The others, a hidden one, one that presents or weaves
itself, and every client under a workspace controller (one compose shows them all) keep the schedule
and get no delay.

Log (WARN): the first engage with its target and the measured cost, the first 8 back-offs with the
reason and the frame's own numbers, and one line when a session never got a delay in its first 600
frames. The hub's 10 s `[RENDER]` line has `wake_delay_us=`, `wake_cost_p50_us=` /
`wake_cost_p95_us=`, `wake_slack_p50_us=` / `wake_slack_p05_us=` (from ready to the end of the weave
wait, negative = ready after it), `wake_hub_wait_p50_us=` (the part taken out of the cost),
`wake_tick_err_p95_us=` (how far weaves were from the tick predicted for them) and `wake_backoffs=`;
the percentiles are over the last 64 frames. The service writes the same fields on a line of its own
per client, `[RENDER] client=… pid=…`, after one with `commit_on_tick=` (in time), `commit_after_tick=`
(missed its tick), `commit_unanchored=` and `slot_lag=` (ticks from taking a frame to weaving it), and
names the client in the other lines: `Wake delay (service, client pid … '…')`. It also logs when a
client goes on or off the tick, with the reason. A fixed extra sleep
(`OXR_DEBUG_WAIT_FRAME_EXTRA_SLEEP_MS`) is no proof of idle time by itself: once the late pick has
fallen back, weaves and flips stay on time while every frame woven is the previous one. Rule and
tests: `src/xrt/compositor/util/comp_wake_pace.h`, `tests/tests_comp_wake_pace.cpp`; the release on
the tick: `src/xrt/compositor/util/comp_commit_anchor.h`, `tests/tests_comp_commit_anchor.cpp`.

### `DXR_APP_FRAME_DIVISOR` — **default off** (#1257 slot partition)

The productized form of what five gap-filling repaint schedules could not do: a SLOW app
with a PANEL-RATE weave. `D` (2..8) makes xrWaitFrame — the spec's throttle point — block
until the app's next slot, releasing the app every Dth vblank; the repaint loop fills the
other D−1 slots per frame with a **known** N=D schedule (no cadence estimation, so the
output cadence is steady — the visual requirement) and commits are phase-locked to the
runtime's own schedule, so the fire/commit collision that sank the gap-filling variants
never exists by construction. Pacing lives in the throttle **alone**: `predictedDisplayPeriod`
deliberately stays the panel period (reporting D × period made well-behaved apps pace
themselves on top of the throttle — double pacing; on vsync-blocking tiers the app slid
off its slots to cycle + stride, measured 14/s on a 20/s schedule), and animation steps
by `predictedDisplayTime` deltas, which stride honestly. Releases sit on a fixed grid —
never re-anchored — so a late app converges back onto its slots. Measured precursors
**Supported tier: the #918 split's d3d11 fill arm (now `comp_hub_d3d11`, ADR-059) — hybrid AND, since ADR-039 Phase A,
same-adapter** — the hybrid acceptance record is steady 60.0 presents across long runs,
exact weave/repaint pair, GPU 25.5→19.0%, and the eyeball verdicts "tracking is great no
stutter very good experience" / "looks great this run"; the same-adapter record (#1264,
2026-08-29) adds the 68-window ≥5-min leg flat through the ~105 s events with weaves
exactly 20/s in every window, and the eyeball "what i see on screen now holds well" on
the configuration that opened #1257. A VK session on a single-adapter box now takes the
same-adapter split by default (`DXR_SPLIT_SAME_ADAPTER=0` kills it) and is therefore a
supported partition tier — the gate keys on the split being active, so the two flip
together. Purely in-process tiers (a VK session that refused the split, d3d12, gl)
**refuse the throttle cleanly** (app runs unthrottled) rather than collapse the panel:
their fill loops tick at 100–175/s with 17–19 ms intervals against the fill arm's
~400–585/s at 1.4–2.9 ms — same build, same box — and cannot sustain the fill schedule.
That tick starvation was the strongest single correlate in the whole dataset, and
ADR-039's answer is to stop fixing it in place: every tier moves onto the one fill
engine rather than growing its own cadence remedies. The in-process d3d11 tier joined
with Phase C (its partition gate keys on `split_active`, same structural coupling);
d3d12 remains bring-up (Phase B) and gl proposed. `DXR_APP_FRAME_DIVISOR_ANY_TIER=1`
re-enables refused tiers for bring-up. Measured precursors
(the FORCE probe, which is this mechanism minus the
deliberate release): render-30/weave-60 on Arc at −9.5 GPU pts "really crisp"; Unity
iGPU-pinned at −14.5 GPU pts with the display rate untouched — and it paces runtime-side,
so it works where an app-side cap (`targetFrameRate`) is box-dependent. The repaint
governor stays armed underneath as the acceptance-pair enforcement (app weave rate must
hold at panel/D). Not wired into Metal (no repaint loop — throttling there would slow the
app with nothing filling the panel) or the IPC/service path yet. The future face-tracking
correlation (drop D when no face is tracked, restore on face) drives exactly this one
lever.

### `DXR_VK_QUEUE_MODE` — **default `auto`** (#902)

Repaint needs somewhere to submit from. Three tiers, resolved automatically:

| Tier | Condition | Behaviour |
|---|---|---|
| 1 | Driver gave us a dedicated queue | Runtime-owned queue, no layer involved |
| 2 | Single queue only, `VK_LAYER_DXR_queue_lock` live | Shares the app's queue, serialised by the layer |
| 3 | Neither | **Repaint off**, pacing only |

Tier 2 is not assumed to work — the runtime resolves `vkGetQueueLockMarkerDXR` to confirm the
layer is actually in *this* device's chain. The layer had never been packaged until #917, which
meant tier 2 was unreachable on every single-queue GPU and those machines silently fell to tier 3.
On Linux the same gap lasted until #2036: the `.deb` and the tarball built the layer but did not
install it. They now install it (manifest in `/usr/share/vulkan/explicit_layer.d/`, or
`$XDG_DATA_HOME/vulkan/explicit_layer.d/` for a user-level tarball install). Run `displayxr-cli info`
to check that the loader can reach it.

Overrides: `queue` = tier 1 only · `layer` = force tier 2 even where a queue exists, so the layer
path is testable on multi-queue GPUs · `off` = no layer injection, no repaint.

#### `vulkan_enable1` apps — getting the layer into a chain the runtime does not create (#886)

Tier 1 needs a queue the runtime asked for, and tier 2's layer is *injected* at
`xrCreateVulkanInstanceKHR` — both exist only under `XR_KHR_vulkan_enable2`, where the runtime creates
the `VkInstance` and `VkDevice`. Under `XR_KHR_vulkan_enable1` (every shipped native demo: avatar,
modelviewer, gaussiansplat, earthview, mediaplayer) the **app** creates both, so there is never a
runtime-owned queue — on any GPU — and the layer tier is the *only* repaint tier. The layer must
reach the app's chain by a route the app or its environment controls:

| Route | How | Verdict |
|---|---|---|
| **(a) implicit manifest** | The same layer, same name and library, also installed as an **implicit** layer: `/usr/share/vulkan/implicit_layer.d/VkLayer_DXR_queue_lock.json` (`.deb`) or `$XDG_DATA_HOME/vulkan/implicit_layer.d/` (tarball). Gated by `enable_environment` **`DXR_VK_QUEUE_LOCK=1`**; `disable_environment` **`DXR_VK_QUEUE_LOCK_DISABLE=1`** vetoes it. | **Shipped, desktop Linux.** No app change; a launcher or a user sets one env var. Inert without it — an ungated implicit layer would load into every Vulkan process on the box, which `displayxr-cli info` and the DebInstall gate both refuse. |
| (b) runtime requirement list | Advertise the layer through `xrGetVulkanInstanceExtensionsKHR` / `xrGetVulkanGraphicsRequirementsKHR`. | **Not possible.** enable1 returns instance/device *extension* names and an API-version range only; the spec has no channel for layers, and a layer name in the extension string makes `vkCreateInstance` fail with `VK_ERROR_EXTENSION_NOT_PRESENT`. |
| (c) app enables it | The app checks `vkEnumerateInstanceLayerProperties` and appends `VK_LAYER_DXR_queue_lock` to its own `ppEnabledLayerNames` (a native port did this behind `DXR_VK_QUEUE_LOCK=1` and the marker handshake worked: `repaint loop start ret=0`). | Works everywhere the explicit manifest is installed, including Windows; needs a change per app (tracked on `displayxr-common` for the demo template). |
| (d) runtime arms (a) in-process | The runtime `setenv("DXR_VK_QUEUE_LOCK","1")` from `xrGetVulkanInstanceExtensionsKHR` (enable1 only) when the user has not set it. | **Viable, not enabled yet.** Verified: the Vulkan loader re-reads the environment on every `vkCreateInstance`, even after an earlier instance in the same process. Ordering requirement: the app's `VkInstance` must be created *after* that call — which the enable1 flow already implies, because the app needs that call's extension list to create the instance. An engine that creates its `VkInstance` before touching OpenXR misses it. `setenv` is process-wide and not thread-safe against concurrent `getenv`, so it belongs in that early, single-threaded call. Held back until runtime#2039 is re-measured on the fixed native app. |

**Recommended default:** (a) is the mechanism and ships now, **opt-in** (`DXR_VK_QUEUE_LOCK=1`) — the
same knob a native port already uses for its own app-side opt-in, so one variable means "give this
app the layer" whichever route honours it. (c) is the belt-and-braces for apps that must work without
the env var (and on Windows, where no implicit manifest is installed). (d) is the follow-up that makes
it default-on with no app change, once runtime#2039's re-measurement shows no per-call serialisation
cost for an enable1 app.

*Experiment, not a product path:* Intel ANV honours `ANV_QUEUE_OVERRIDE=gc=2`, which exposes **two**
graphics queues (measured on an Intel PTL laptop). That hands an **enable2** app tier 1 — the runtime
asks for its own queue — and no layer is needed. It does nothing for enable1 (the app creates the
device and asks for one queue), it is a driver debug knob, and it changes what every Vulkan process on
the box sees; use it only to A/B tier 1 against tier 2 on the same iGPU.

**The field log names the route.** The layer reports how it entered the chain through a second
handshake entry point, `vkGetQueueLockActivationDXR(VkDevice)` — named in `ppEnabledLayerNames`,
implicit (not named, `DXR_VK_QUEUE_LOCK=1`), or loader env (`VK_INSTANCE_LAYERS` /
`VK_LOADER_LAYERS_ENABLE`) — and the runtime adds whether *it* named it. One line per session:

```
#886: VK_LAYER_DXR_queue_lock route=<injected|app-enabled|implicit|loader-env|absent|unknown> (...) —
      <app-created (vulkan_enable1) | runtime-created (vulkan_enable2)> device,
      graphics family has N queue(s), repaint tier: <runtime-owned queue | shared app queue | none>
```

`unknown` = a layer older than the query (the installed `.so` predates #886). The loader dedupes the
explicit and implicit manifests by name, so a runtime-injected (enable2) session and an enable1 app
run with `DXR_VK_QUEUE_LOCK=1` both get exactly one copy in the chain
(`tests/tests_vk_queue_lock_activation.sh` pins this against the real loader).

**Cost guard — log only (runtime#2039).** When an enable1 app on a single-graphics-queue GPU runs
with the layer live, the repaint on its queue and app swapchains deeper than two images (more than
one app frame can be queued on the shared queue), the compositor logs one `#868: per-call queue
serialisation in effect …` line naming `DXR_WEAVE_REPAINT=0` as the A/B switch for the loop. Nothing
is disabled automatically: the collapse first reported in #2039 reproduced *without* the layer and was
later attributed to a tracked viewer plus a low GPU clock.

**Single weave-thread ownership is the default there (#2393).** With the repaint sharing an
enable1 app's queue, legacy ownership (`DXR_WEAVE_SINGLE_THREAD` off — the desktop default) has two
threads weaving into the one `VkSwapchainKHR`: the app thread inside `xrEndFrame`, and the repaint
thread. A field report (an enable1 app, hosted, Windows) saw every app-frame
`vkAcquireNextImageKHR` time out and the session return `XR_ERROR_RUNTIME_FAILURE` from then on,
cleared by `DXR_WEAVE_SINGLE_THREAD=1`. So when the device is app-created (enable1) **and** the
shared-queue tier engaged, the compositor turns single ownership on and logs one
`#2393: vulkan_enable1 app with the repaint sharing its queue …` WARN ahead of the usual `#1196:
weave thread ownership` line. An explicit `DXR_WEAVE_SINGLE_THREAD=0` restores the legacy
ownership; enable2 sessions and Android are unchanged.

### `DXR_DEFER_PRESENT` — **REMOVED from the code; kept here as the measurement record** (#837)

> **The variable no longer exists.** `grep -rn DEFER_PRESENT src/` returns nothing — the
> mechanism was measured as a null twice (below) and deleted. Setting it does nothing.
> The section stays because the *result* is what stops someone re-deriving it; do not
> read it as a lever you can turn on.

Return from the weave without waiting on the submit fence, parking the frame's command buffer,
framebuffer and fence and retiring exactly that predecessor at the top of the next call. Net
effect: one frame genuinely in flight instead of zero.

It does **not** change the latency horizon handed to the DP. It is a fence-discipline change.

**Measured as a null twice** — once unloaded (60→60 fps) and once under load with the mechanism
proven live (`#837: first frame PARKED`), 15 fps and identical results either way. It only touches
app frames (`!is_repaint`), so with repaint on it affects roughly 15 of every 60 weaves. Keep it
off.

### The recurring bug: a fixed constant standing in for a platform-varying quantity

`DXR_DP_FORWARD_HORIZON` below is one instance of a defect shape that has now been
found independently **four times in this stack**, three of them in a single week
(2026-08). Recording it here because each discovery cost days, and each was found by
measurement after being invisible to review:

| instance | the constant | what actually varies |
|---|---|---|
| leia-plugin#206 | an EMA of weave cadence | per-weave present-to-photon time |
| CNSDK `facePredictLatencyMs` | hardcoded 40 ms prediction horizon | real weave→photon time, per frame |
| leia-plugin#211 | a 100 ms eye-pair holdover window | the tier asymmetry it compensates for |
| CNSDK filter `R` | a synthetic noise prior | real, correlated detector noise |
| #868 repaint loop (Android) | a hardcoded 60 Hz panel period | a variable-refresh panel the platform moves 59.86 ⇄ 119.71 Hz mid-session |

**The shape.** A quantity that genuinely varies gets replaced by a constant (or a
smoothed estimate, which is a constant that lies more slowly). The code is correct
at the calibration point and wrong everywhere else, proportionally to how far the
real value has drifted.

**Why it survives review.** The failure is not a crash or a wrong answer — it is a
*breathing* output: judder, stutter, an intermittent geometry error. That reads as
noise from the layer below, so it is attributed to tracking jitter, thermals, or the
panel, and never investigated. leia-plugin#211's worst case was a fallback tier that
only runs during dropouts, which is the most hostile version of this: an intermittent
error in a rarely-exercised path, blamed on the sensor.

**What to do instead.** Consume the per-sample value **raw**, and when it is
unavailable report that honestly (0, `false`) so the consumer can take a documented
fallback — rather than substituting a plausible number. If a constant is genuinely
unavoidable, its comment must say what varies, what the constant was calibrated
against, and what breaks when the platform moves — so the next person measuring a
breathing output has somewhere to look.

#### CAVEAT: finding the constant is not the same as it being the constraint

The list above identifies a real defect class. It does **not** establish that any
given instance is what limits the system — and the fifth instance is the cautionary
data, because most of the work that followed from it measured null.

The repaint loop's hardcoded 60 Hz *was* genuinely wrong: the panel is
variable-refresh and the platform re-rates it on interaction. Replacing it with a
measured vblank grid (`comp_vblank_grid.h`, fed from `VK_GOOGLE_display_timing`) was
correct and paid: 34.0 → 59.9 fps against a steady panel, with a human verdict of
"fluid, tracking feels faster". That is the pattern working as advertised.

Then everything built on top of it measured null:

| follow-on | result |
|---|---|
| grid-based late-weave tier | **null** — the weave budget already exceeds a refresh period, so there is no slack to weave late into |
| slot partition on Android | **null** — CoV 34.9 / 33.5 / 33.2% at D=1/2/3, inside the D=1 run-to-run spread |
| repaint phase hold (aim the fill at the midpoint) | **null** — a hold can only delay a fire, and the fire was already late |
| `setFrameRate` / `preferredDisplayModeId` panel pin | **null** — accepted by the platform and ignored, twice, on two different APIs |
| "fill" gate mode (budget repaints off the measured interval) | **harmful** — see the mode-4 comment in `u_repaint_gate.h` |

The binding constraint was none of them. It was the **GPU governor**: at the default
governor this device runs its GPU at 295 MHz of a possible 680, and pinning the clock
moved the app from 51.53 ms to 28.45 ms per frame, took on-screen interval CoV from
61% to 16%, and made the repaint loop stop firing entirely — because an app that fast
never opens the quiet gate. The 41/18 ms alternation everything above was trying to
schedule around **does not exist at adequate clock.**

Note the shape: CNSDK's 40 ms `facePredictLatencyMs` is a genuine instance of the
defect *and* was not what limited this device — the measured weave→scanout residual is
28–47 ms, so 40 ms is a well-chosen centre whose defect is that it cannot move. Both
things are true at once, and only measurement separates them.

**So: identify the constant, then measure whether it is load-bearing before building
on it.** The pattern is a hypothesis generator, not a work queue.

#### And beware the metric that hides the answer

"Fill" mode improved every panel statistic it was graded on — 34.4 → 39.7 fps, interval
CoV 46.8% → 33.2%, SD 13.60 → 8.35 ms — while the app had stopped submitting frames
entirely and the compositor was re-weaving a frozen atlas. Panel-interval statistics
cannot distinguish a well-paced live stream from a well-paced dead one. Only a
per-kind census (how many weaves carried a *new* app frame) can, and any scheduling
change here must be graded on that rather than on smoothness.

### `DXR_DP_FORWARD_HORIZON` — **default on** (#206 per-weave forward horizon)

The vendor eye predictor extrapolates to whatever horizon the DP feeds it, and it consumes
that value raw and per-call — so a smoothed retrospective estimate is the wrong feed the
moment weave cadence varies (the leia-plugin#206 stutter: an EMA of a non-constant
quantity puts ±~8 ms of horizon error on every weave at 28–50 Hz breathing). The runtime
therefore computes each weave's **forward** present-to-photon time from the vsync-locked
vblank grid — DXGI frame statistics give a vblank timestamp and a **measured** refresh
period (59.94 vs 60.00 is measured, not assumed; the #1257 partition v3 post-mortem shows
what an open-loop nominal-rate clock does) — and hands it to the DP via the appended
`set_predicted_scanout` slot, per weave, immediately before `process_atlas`. The DP feeds
it raw: no smoothing, no deadband. When no trusted grid exists (statistics unavailable on
a composition swapchain, stalled >500 ms, warm-up), the value is 0 and the DP falls back
to the retrospective `set_frame_timing` heuristic — the pre-#206 behavior. Wired on the
split/bridge, d3d11, and d3d12 weave paths; the in-process VK dcomp path has no vblank
source (no statistics, no `present_wait` on Intel) and honestly reports 0.

The horizon is "first vblank after now + headroom", where the headroom is last frame's
mark→present-return cost — a **step function** of that cost that legitimately jumps a whole
period when the weave will land one vblank later. Three things were measured against the
vblank DXGI reports for the same present (`DXR_DP_FORWARD_HORIZON_TRACE=1`, exact
`PresentCount` join; #1432, #1434, #1435):

- **The grid snap itself is exact where nothing sits between the present and the flip.** An
  opaque flip chain at queue depth 1 reads `+0 periods`, 0.00 ms error, 300 of 302 frames.
- **Whole periods sit between them on other pipelines, and the terms do not simply add.** A
  DComp (transparent-HWND) chain reads `+1` — the composition frame — at governor depth 1 *and*
  at depth 2. An opaque chain reads `+1` once the late-weave governor backs off to depth 2 (the
  queued frame), `+2` at depth 3. Until #1435 the DP was handed the un-offset value, i.e. a
  horizon one whole refresh short on every transparent-overlay app, every frame.
- **The offset is a constant that changes on rare state transitions**, so it is *learned*, not
  modelled: `po_observe` takes the residual `round((realised − handed) / period)` of the last 32
  resolved weaves and, when a non-zero value is the mode of ≥ 24 of them, folds it into the
  horizon (`DXR_DP_FORWARD_HORIZON_LOOP=0` pins it at 0). Locks in ~0.5 s at 60 weaves/s;
  follows the governor's depth changes; the per-weave grid snap stays raw. Measured on the
  Unity avatar: locked `+1` in the first window, then 0.00 ms error and 0% wrong-slot in 9 of
  11 quiet windows; under CPU starvation it tracked the governor to `+2` and back, wrong-slot
  1–9% locked versus 6–58% before.

**Two of those periods are now known, not learned.** The loop's first decision comes about
17 s after a chain starts (one 1024-weave coverage epoch), so every chain used to begin a
period short. The composition frame is read from the chain (`IDXGISwapChainMedia`, after each
present) and the present queue from the present counters, on the in-process D3D11 and D3D12
targets and the D3D11 service's chains (`DXR_DP_FORWARD_HORIZON_COMPOSED`,
`DXR_DP_FORWARD_HORIZON_QUEUE`; `0` turns each off). Both belong to one chain: a new chain, by
its generation and never by its address, starts from "unknown". The loop scores the sum and
learns only what is left. Three rules keep the sum right when something changes:

- **The horizon reads the mode itself**, 4 shown presents in a row, the same in both directions.
  The stage-2 gate's verdict is not usable here: one composed reading sets it, and it then takes
  about 1.5 s to go back, so an opaque chain whose first frames were composed was handed a period
  too much for that long.
- **A learned offset belongs to a presentation mode and a queue depth.** When the governor changes
  depth, the offset last verified at the new depth comes back at once; a depth not seen before
  keeps the offset and may correct it by one step without the 1024-weave wait.
- **A queue the owner keeps full counts from the first weave.** The service's app-window chain at
  frame latency 2 starts one period later until the present counters have qualified (30 weaves),
  and again on a weave where they are out of range (resize, focus change). It never adds to the
  composition frame: the later of the two counts.

**The join is the instrument, and it does not reach every arm (Arc-box leg, 2026-09-11).** Both
feedback loops — the always-on `measured_r_ns` residual behind `set_frame_timing`, and the
#1437 learned offset — join a weave to its flip by exact `PresentCount` into an 8-entry ring.
On the Unity avatar over the `#1264` same-adapter reroute onto the d3d11 fill arm,
`GetLastPresentCount` runs **10–14 presents ahead of `stats.PresentCount`** for the whole
session, so the ring never joins (0.00% of ~14,000 sampled weaves, two independent replays);
on this box's chains it joins 67–100% (avatar 72–73% median, cube 100%). Three consequences, all fixed in the same change:
the always-on residual was never refreshed there yet was handed to the DP as fresh every
frame (the getter now reports 0 = unknown once the value is 250 ms old); the learned offset
learned from the few frames whose queue momentarily fell inside the ring — a sub-population
the instrument selected — and latched +3 (a 66 ms horizon, clamped to 60 by the DP) in 3 of
5 legs (coverage is judged over a fixed epoch of **1024 armed horizons**, never on an observation
count — the Arc-box round on v2.16.27 (25 legs) showed that a verdict closing at 32 observations
takes ~0.6 s on a bursty arm against ~17 s for a bad one, so one 5 s burst minted five covered
verdicts and latched +3 in 5 of 10 legs; at 1024 armed per verdict no epoch on that arm reaches
50% while every cube epoch covers, at the cost of a healthy chain's first decision moving from
~0.5 s to ~17 s;
two consecutive verdicts under 50% **refuse** (sticky): the loop unlearns to +0, drops its
window and needs three consecutive covered verdicts to decide again — and an edge in either
direction needs 30 s since the opposite edge, so a chain flapping across the 50% line steps
the DP's value at most once per 30 s (a second, higher threshold for recovery was tried and
left a steady 50-66% chain refused for the life of the struct). The trace row carries
`refused N (bad N, good N)` as the standing witness, and the gate resets with the chain. The
row also splits join, `|err|` and bias **by weave kind** (`by kind: app … repaint …`): the #1339
shiver's dose is repaints and its locus the d3d11 fill arm. The column answered it on the
reference box: app frames and repaints land the SAME 3 periods late on the fill arm under
forced repaints — the flip queue runs 4-5 deep at max frame latency 1, because the cap only
binds presenters that wait on the waitable and repaints never did (the d3d12 reroute has no
app-side pacer at all; the arm's `Present` throttles by filling). On a chain where the join
sees the pipeline the offset loop learns the +3 and the horizon stays right; on an arm where
it cannot (Suki's, refused) the eye predictor runs ~50 ms short exactly while repaints flow,
which is the dose-response and the on/off cycling she measured. Fix: a repaint takes a
frame-latency token non-blockingly before it weaves and skips the tick when none is free
(`comp_d3d11_target_repaint_admit`, `DXR_WEAVE_REPAINT_QUEUE_CAP=0` for A/B); the trace row
counts refusals as `(refused N)`. **The admit is skipped under an engaged frame partition** at all
three call sites (`partition.next_release_ns == 0` guards it) — a decision that shipped with the cap
on the argument that the grid owns its slots, never measured, and which leaves `DXR_APP_FRAME_DIVISOR=3`
uncapped. The cap is the governor's depth, and the governor raised it
to 3 within ~10 s under forced repaints (the app's interval under repaint load reads as
saturation), after which repaints filled 3 deep again — so while repaints are flowing the
governor now holds the initialised depth and walks any escalation back
(`DXR_LATE_WEAVE_REPAINT_HOLD=0` for A/B). Measured on the reference box with both: pre-lock
error 50.9 → 16.7 ms, present gap mean 4.9 → 2.5–3.0, app 30 → 51–53 fps under FORCE.

**#1482 — the app's own surplus drain under the partition.** With `DXR_APP_FRAME_DIVISOR=3` the app
lost slots (`forfeit` climbing, `wait_max` 100 ms under load, 14–16 ms quiet) while `lock_max` read
0.00 ms everywhere — so not lock contention, and not a full flip queue either (a full queue produces
instant waits or the `frame dropped after 50 ms` WARN, which is absent from every partition leg). The
mechanism is the #868 surplus drain at the top of `comp_d3d11_target_weave_mark`: it empties the
frame-latency semaphore of *every* token, and tokens are fungible, so it also takes the app's own
credit; the app then blocks on that semaphore under `c->mutex`, and the repaint thread — the only
other presenter — bails on `app_frame_in_progress`. If a present is still in flight the wait ends
at its retirement (~one period, the quiet floor); if none is, nothing can ever signal and the wait
runs to its 100 ms bound. Fix: the drain is skipped while the compositor's own grid is engaged
(`comp_d3d11_target_set_app_paced`, pushed beside `u_app_partition_throttle` on the d3d11 and VK
split tiers) — the grid is the pacer there, so an instant stage-1 return is the wanted state — and
the blocking wait itself is untouched, since it is what binds the app to the cap when a token is
genuinely unavailable. The `app{…}` row gained `s2_max=` (peak stage-2 scanout wait, bounded at
three periods = a whole stride at D=3, previously unmeasured), `drain=` (tokens the drain removed;
must read 0 while paced), `to=` (full-bound timeouts; the #1482 signature) and `inst=` (waits under
2 ms; the #868 signature). A stride clamp on the timeout was tried first and withdrawn: it bounded
the damage but capped `wait_max`, the very instrument the defect was diagnosed with.

**Confirmed on the Arc box (v2.16.34, 2026-09-15):** blind forced-repaint pair, sealed order, 6 of 6
("no shiver" with the cap, "shivers" without, both orders), and a sealed shipping-defaults pair
v2.16.27 "shivers" vs v2.16.34 "no shiver". The cap also **un-blinds the join** there — 0% → 95–97%,
present gap 14–15 → ~3, and the offset loop learns on that arm for the first time — so the 10..14
present gap of the earlier rounds was a real flip-queue depth, not a statistics artefact: the arm
was blind *because* repaints filled the queue past the 8-entry ring. The governor hold is a null on
that box (its governor never escalated) and load-bearing on the reference box; both stay. Still
unmeasured then, since measured: the cap is **free in the shipping condition** (median +0.03 app iGPU,
mixed signs) and costs +15 under forced repaints only because the uncapped arm was starving the app
(20 fps vs 59) — so `DXR_WEAVE_REPAINT_QUEUE_CAP=0` is not a performance lever, it is an app-starvation
mechanism that lowers the counter. The cheap-and-smooth lever remains `DXR_APP_FRAME_DIVISOR`.

The learned offset's step rate limit is measured **from the last step**, not from the epoch boundary. A
per-epoch flag was tried first and leaked at the boundary: an epoch whose budget went unused lets a step
land just before its close and the next epoch grants a fresh one milliseconds later (measured on the Arc
box, two steps 416 armed apart against a 1024 bound). It reads as a direction asymmetry — a climb fires
late in its epoch, and the correction it provokes is ready within one window refill, so the step-back is
the one waiting at the boundary.

The first, per-epoch version of the **coverage** gate (a different mechanism from the step limiter
above, and an earlier bug) re-qualified on bursts — measured on the Arc box: `applied` left +0 in 5 of 8 legs, once
+0 → +3 in 1.7 s — which is why it is cumulative and sticky now); and a window that resolved nothing printed as
a flawless one (it now prints `NO JOIN (armed N, resolved 0)`). The row carries
`join N/M (P%)` and `present gap min..max (mean)` so an unreachable arm is visible in the
log itself. Whether that arm's 13-present-deep counter lag is a real 13-frame pipeline or a
statistics artefact of the composition swapchain is the open question on the Arc box; a
deeper ring is *not* the answer (measured: ring 32 resolves and reports 9–13 periods of error,
worse than blind).

This is the levers-table shape from above with the sign reversed — a *missing* constant rather
than a stale one — and the fix is the one the table recommends: measure the platform quantity
and consume it, do not assume it. What the loop does **not** do is smooth the per-frame slot
call: under load the headroom genuinely straddles a vblank boundary frame to frame, and a flip
that matches reality must reach the predictor. **That was then tested, not assumed** (#1432,
branch `feat/1432-slot-call-candidates` @ `86d48dce6`, never merged): a Schmitt-style deadband that
holds the steady-cadence slot when the snap lands within 0.2–0.35 period of a boundary, and an
adaptive headroom margin nudged ±P/16 by the sign of each resolved residual. Under 8 CPU hogs the
un-touched snap read **16.8% / 17.1%** pooled wrong-slot across two reps; the deadband **25.4%**,
the margin **34.0%** (and 3× the flips, its margin pinned at the clamp). The deadband cuts flips
by holding slots reality has moved; the margin hunts. The residual per-frame error under
starvation is genuine cost volatility, and the next lever is upstream of the horizon — the
governor's depth flapping (each leg sampled a different `applied` mix) or the app's frame cost. (Keeping headroom per weave population — app
vs repaint, the #868 split — was also landed in #1433; measured, it was hygiene rather than the
lever: the bistability reproduces only under CPU load, on app weaves alone.)

### Android per-session (IPC client) route — scan-out target, repaint, phase lock — **default on**

An Android app that reaches the runtime over IPC is woven by the runtime's own process, one
compositor target per session (`comp_multi_system.c`). Until these levers that route wove only
when the client delivered a frame, published no scan-out target to the display processor (the
DP used its fixed default horizon), and ran its loop at the nominal refresh rate, unlocked from
the panel. Five switches, all default on, each a `debug.xrt.<NAME>` system property read once
per runtime process (set it, then restart the runtime process and the app):

| Lever | On (default) | `0` |
|---|---|---|
| `DXR_ANDROID_OOP_PREDICTED_SCANOUT` | `set_predicted_scanout` before every weave, as the in-process compositor does (#206). A session's first frame is not taken as a measurement | nothing published; the DP keeps its own fixed default horizon (and a vendor SDK that corrects for the panel's raster may turn that correction off by itself) |
| `DXR_ANDROID_OOP_SCANOUT_GRID` | the target is the vsync this present will get, on the panel's vsync grid: consecutive targets are a whole number of refresh periods apart | "now + the residual last measured": the residual belongs to a present two or three frames back, so targets come out at uneven spacing |
| `DXR_ANDROID_OOP_REPAINT` | the delivered frame is kept and woven again on every tick without a new one, with fresh eyes and a fresh target (frames whose swapchains all have two or more images) | one weave per delivered frame |
| `DXR_ANDROID_PIPELINE_WEAVE` | the wait for a weave's GPU completion is deferred to the top of the next frame (#663), so the weave overlaps the pacing sleep and the GPU stays clocked; pipeline depth stays exactly 1 | the render thread blocks on the weave's fence before presenting, every frame (the older, synchronous form) |
| `DXR_ANDROID_OOP_PHASE_LOCK` | the loop wakes on the panel's grid, at a phase steered so the present margin sits at `DXR_ANDROID_OOP_PHASE_LOCK_MARGIN_MS` (4.0) | the loop free-runs at the nominal rate; against a 59.84 Hz panel its phase slides through a whole period every ~6 s and the weave-to-scan-out time breathes 16 to 33 ms |

How the grid target is formed (`comp_target_swapchain_predict_scanout_ns`): the first vsync at or
after weave start + the **weave-cost floor**, with half a millisecond of tolerance; behind a
backed-up present queue, one vsync per present queued. The floor is learned from display timing
(each present's weave-to-scan-out time minus its present margin): it falls a quarter of the way to
a lower sample and rises a sixteenth of the way to a higher one, and a sample more than half a
period above it is read as a backed-up queue rather than a cost. The target itself is not
smoothed: it is a whole vsync, per weave. Without a grid (no display timing yet, or its anchor
more than 1 s old) the route falls back to the residual last measured, and to 0 = unknown (the
DP's own default) when nothing was measured in the last second.

`DXR_ANDROID_OOP_TIMING_TRACE=1` adds one WARN every 5 s with the route's timing.

Measured on one tablet at 60 Hz (camera app, front pair): scan-out targets on the grid 895 of
1667 before, 2003 of 2013 after; weave to scan-out 17-46 ms before, 22.6-24.8 ms after.

**A display pipeline one frame behind, and the drain.** With the loop locked, a session could sit
at 40.5 ms weave to scan-out where 23.8 ms is expected, exactly one refresh period more, for as
long as it lived. The frame does not wait in this route's swapchain: the system compositor latches
each buffer at the usual time and finishes its composition on time, and the display shows that
composition one refresh late (Android's frame timeline reads "late present, on-time finish", late
by one period, for every frame). It starts with a single late composition, typically while the
app's own window and the system UI are still drawing, and it lasts for as long as the system
compositor has something to compose on **every** vsync. A loop locked to the panel gives it
exactly that. The free-running loop lost one vsync every ~6 s and so recovered by itself.

It ends on the first vsync with nothing to compose, so the locked loop skips one tick on purpose
when the measured time sits a period above the shortest this swapchain showed. A skipped tick
only helps when no other layer updates on that vsync, which the runtime cannot know: each skip
is checked 12 ticks later, and one that changed nothing is repeated (three times at once, then
after 40, 80, ... 600 ticks, and every 600 ticks from there on). A session that starts behind a
pipeline already a frame deep (an app coming back to the front) has no shorter time to compare
against; there the sign is a weave to scan-out floor of 1.75 periods or more. Measured over 10 cold starts of 20 s: every one ends at 23.6-23.8 ms;
the first 2-3 s of a session (the app's window and the system UI animating) can stay a period
long, and each later relapse is drained in about 130 ms. With the lock off the same take reads a
mean of 22.5-26.9 ms, range 14.5-34.4 ms, moving with the loop's phase.

**The phase lock and the repaint change the pacing of every IPC client on Android**, not only the
app they were measured with: the predicted display time handed to clients moves with the wake.
That is why each has its own switch. The lock takes its grid from the last per-session target
that rendered in the tick.

### Prediction horizon — computed by the DP, no runtime env var

The runtime feeds the DP a **measured weave→scanout residual** through its frame-timing loop. A DP
that predicts eye position can use that instead of assuming a fixed pipeline depth, which means a
change in real present latency is largely self-correcting without any runtime knob.

**Moot since the removal:** the open question used to be whether that residual still means what
the DP thinks it means when `DXR_DEFER_PRESENT` moves the present into the following call. Nothing
moves the present any more. Re-open it only if a deferred-present mechanism is ever reintroduced.

**Look-around eyes are asked for at the display time (ADR-054 N6 Part 1, #2144).** The eyes an
app renders for used to be "the vendor's latest prediction" — now + a horizon the caller could not
see — so the rendered pair and the woven pair could disagree by however far the app's
`displayTime` was from that horizon. `xrLocateViews` now passes the frame's `displayTime`
(monotonic) down to the DP's optional `get_eye_positions_at` slot — in-process, and over IPC to the
service, which answers from that client's DP. **A DP without the slot keeps today's latest-answer
behaviour; implementing the slot opts in to display-time sampling** — the runtime never
re-extrapolates an answer the vendor already predicted (that would double the horizon). The
trunk's eye ring (`u_eye_history`) is read only when an implemented slot fails, and then clamped
to its newest sample. No env var: the target is the app's own `displayTime`, so anything that
moves `xrWaitFrame`'s predicted display time moves a slot-implementing DP's eyes with it. Server-side
weave-time queries (the weave engines' own per-frame eye reads) still use "latest" — Part 1b.

### Present-owner route (`XR_DXR_weave`) — the horizon comes from the caller's present feedback (v21)

The DisplayXR Browser route weaves in the service and **the browser presents**, so the runtime
never sees the frame reach the screen and, until `XR_DXR_weave` v21, never called
`set_predicted_scanout` there: the DP predicted across its own fixed default while the real
weave-to-present interval on Android was measured at about 33 ms at 90 Hz and 61 ms at 60 Hz
(several refresh periods, and different per refresh rate — the "fixed constant standing in for a
platform-varying quantity" shape above).

From v21 the caller chains `XrWeaveSubmitPresentFeedbackDXR` ("the frame with `fenceValue` F was
presented at `CLOCK_MONOTONIC` time T"). The Android weave engine pairs F with the weave start it
stamped for it (immediately before `process_atlas`, the same anchor the in-process Vulkan route
uses for its #206 residual) and, before every weave, publishes **the vsync this weave is predicted
to hit**, on a grid learned from the reports themselves (#2896), as the per-session route does
with `DXR_ANDROID_OOP_SCANOUT_GRID`:

- **Period.** The reported present times are vsyncs, so they anchor the grid, and their spacings
  are whole multiples of the refresh period. The period is estimated once at least 6 spacings exist
  (of the last 16): the lower quartile is taken as one period, every spacing within 1/8 of 1-4 times
  it is divided down, and the median of those is the period; fewer than half agreeing = no period.
  A platform refresh change (60 ⇄ 90 Hz) is followed as soon as the new spacings dominate.
- **Deadline offset D.** A weave starting at s makes the first vsync at or after s + D. A frame
  that landed r after its weave start made that vsync and missed the one a period earlier, so D
  lies in (r − period, r]. Over the last 32 frames, D is the **middle** of the range shared by the
  most of those intervals: a frame that landed a period late is outvoted, and a drifting weave
  phase has half the range of margin on either side.
- **Target.** The first vsync at or after s + D, with no tolerance (the deadline is already the
  middle of its range, so slack would only push it toward one edge); the horizon handed to the DP
  is target − s. Consecutive targets are whole refresh periods apart.

Until the grid is established (no period yet, no deadline offset yet, or no report anchoring the
grid in the last 500 ms) the engine publishes the **median of the last 9** accepted residuals
instead, the pre-#2896 rule. The median is one number for every weave, which is only right while
the weave start keeps one phase against the vsync; on one tablet at 60 Hz the residual
was bimodal one period apart (minimum ~23 ms, median ~40 ms) and the published median flipped
between the two modes. Nothing is published (0 = unknown, the DP falls back to its own default)
before 3 reports were accepted, when no report was accepted for 1 s (the window then restarts
with the next report, grid inputs included, rather than mixing eras), or when the horizon would
exceed 200 ms (a wrong `fenceValue`/present-time correlation, logged once on the edge). The
runtime owns the prediction; the caller only reports timestamps.

**Queue-aware target (default on, `debug.dxr.weave_pf_queue=0` switches it off).** It is tried
first; the grid and the median above are its fallbacks. The grid judges each weave alone, but the
caller's frames wait in a present queue, one per vsync. When a frame is late every later one lands
one refresh later, until the caller leaves a swap out; D, shared by 32 frames, follows each such
step only about 17 frames later. The queue-aware predictor starts at the **newest reported
frame**, whose landing is known, and replays the weaves after it: each lands one refresh after the
one before, or on the first vsync at or after its own start + D, whichever is later. So it follows
a step as soon as a frame from after the step is reported (2 to 4 weaves). Its D is the time an
unqueued frame needs: only a frame with an empty vsync before it gives a lower limit, the others
may have waited. Such frames can be rare and the time varies a little from frame to frame, so this
D is learned over 128 frames; leaving the queue out, it has no step to follow. Submits that split
one frame (`firstChunk` unset) share a vsync. While the grid was exact on more of the last 32
reported frames (by at least 2), the replay is held back and the grid's target is stated: a queue
that changes depth faster than reports return is better not followed. It cannot foresee a slow
frame or a left-out swap that no report shows yet.

**Comparing them.** Every predictor is evaluated on every weave and scored against the same
reports, whichever is published, so one run of one build compares all three: read the
`weave predictors over 5 s` line. For the order of events, `debug.dxr.weave_pf_trace=1` writes one
line per 32 weaves with each weave's start, what each predictor stated and where the frame landed;
`scripts/weave_pf_replay.sh <log>` prints the sequence and run lengths and runs the predictors of
the current checkout on the same weaves.

**What the three Android routes state.** The in-process Vulkan route (`comp_vk_native_target`)
publishes the **last measured residual**, raw: one past present's weave-to-scan-out time, not a
forward vsync. The per-session IPC route (`DXR_ANDROID_OOP_SCANOUT_GRID`) and this route state a
**forward vsync** on the panel's grid. None of them puts an EMA on the horizon; what is learned is
an input to the grid snap (this route's deadline offset over 32 frames; the per-session route's
weave-cost floor), and the snap itself is per weave.

Every stated target is checked against the present time that comes back (exact = within half a
period), in both modes, so the grid and the median are graded on the same numbers.
**Measured** (one Android 13 tablet, one sitting, a mirror test): about **94 %** of stated
targets exact at 60 Hz and about **83 %** at 90 Hz.

| | |
|---|---|
| Default | on, but inert until the caller reports (a caller that never chains the struct gets the pre-v21 frame) |
| Kill switch | `debug.dxr.weave_present_feedback=0` (Android system property, read once per process): nothing published |
| Grid A/B | `debug.dxr.weave_pf_grid=0` together with `debug.dxr.weave_pf_queue=0` publishes the median for every weave (the v21 rule before #2896); alone it only removes the grid as the queue-aware target's fallback. Read per weave, so it can be flipped live within one sitting; each change is logged (`#206: weave present feedback horizon = …`) |
| Queue-aware A/B | Default on: the queue-aware target, falling back to what `weave_pf_grid` selects. `debug.dxr.weave_pf_queue=0` publishes only what `weave_pf_grid` selects (the rule before #3034). Read per weave; each change is logged |
| Per-weave trace | `debug.dxr.weave_pf_trace=1` (default off, read per weave): one INFO line per 32 weaves, `#206: weave-pf-trace v1 …` (format: `compositor/util/comp_weave_pf_trace.h`; replay: `scripts/weave_pf_replay.sh`) |
| Where | `compositor/multi/comp_multi_weave_android.c` (`weave_pf_publish`); filter, grid and queue `compositor/util/comp_weave_present_feedback.h`; tests `tests/tests_comp_weave_present_feedback.cpp` |
| Log | WARN once when a weave is first published from the grid (with the queue-aware target on this may never happen): `#206: weave present feedback — horizon now on the panel's vsync grid: period … ms, deadline offset … ms, …`. INFO every 5 s: `#206: weave->scanout residual over 5 s (present feedback) — n=… median … min … max … rejected …`, `#206: weave horizon over 5 s — mode queue\|grid\|median, published grid N / median N / none N; landed on vsync #1 … #4+ …`, and `… stated minus actual scan-out of N weaves …: exact …% late …% early …%, median …, \|err\| p50 … p95 … max …; period …, deadline …, period changes N`, and `#206: weave predictors over 5 s — the same N weaves, exact/late/early: median … grid … queue …; published queue N, queue held back N, queue period … ms, unqueued deadline … ms` |
| Stage trace | `debug.xrt.DXR_ANDROID_WEAVE_STAGE_TRACE=1` (default off; set before the service starts, #2915): one WARN every 5 s while a client weaves, `weave stages (5 s)`, with p50 / p95 / max of each stage of the synchronous submit handler, the client's IPC calls per weave and the handler thread's nice value. The caller's own submit time minus the handler's `total` is the time spent before the handler runs |
| Platforms | Android and Windows. The macOS / desktop-Linux weave engines accept the struct and ignore it |
| Windows | The D3D11 service (`comp_d3d11_service.cpp`, `svc_weave_pf_*`) applies the reports on both present-owner routes (the service presents, and the client presents). It publishes the **grid** predictor by default, not the queue-aware one; `DXR_WEAVE_PF_QUEUE=1` publishes the queue-aware target, `DXR_WEAVE_PF_GRID=0` the median; all three are scored in the same INFO lines (service started with `XRT_LOG=info`). Kill switch `DXR_WEAVE_PRESENT_FEEDBACK=0` on the service. Without reports the weave keeps its pre-feedback horizon. Measured on a Leia laptop panel with a reporting browser: published grid exact 97 % in the first 5 s, then 100 %; a mirror-camera run put the browser weave on the eyes (about −2.5 / +1.9 ms) against 12–16 ms behind without reports |
| Display time back to the caller (v23) | The submit's reply can carry the published prediction back (`XrWeaveOutputDisplayTimeDXR`: this frame's and the next frame's predicted scan-out as XrTime), so a present-owner hands its content the real display time instead of a fixed look-ahead; `valid` is false whenever nothing is published, and the caller keeps its own horizon (Windows and Android; §5b-display-time) |
| Spec | `docs/specs/extensions/XR_DXR_weave.md` §5b-feedback |

### Adjacent levers that change the picture

| Lever | Default | Note |
|---|---|---|
| `DXR_VK_BRIDGE_PACING` | governor | `0..3` pins the queue depth and disables governor transitions (#912) |
| `DXR_PRESENT_OPAQUE` | `false` | Opaque flip chain instead of the composed chain. Different pacing source: `GetFrameStatistics` vs the DComp compositor clock |
| `DXR_D3D_FORCE_GPU` / `DXR_VK_FORCE_GPU` | unset | Which adapter renders and weaves (#821). See [adapter-selection.md](adapter-selection.md) |
| `DXR_WEAVE_ON_SCANOUT` | **on (kill switch)** | **DEFAULT ON since #918 Phase 3 (ADR-037 §1).** The output-device split engages automatically wherever the scanout adapter differs from the render adapter **and the path implements it**: in-process D3D11, the D3D11 service (eligible presenter kinds only — `SERVICE_WINDOW` / `APP_HWND`; `CLIENT_TEXTURE` and self-presenting clients are structurally ineligible), in-process D3D12 (**all layer kinds** as of D12-4/D12-5), and **in-process Vulkan** (**all layer kinds** as of #1178 VK-0/VK-1a/VK-1b, shipped v2.12.1/v2.13.0). Vulkan reaches it without any cross-adapter Vulkan work: the compositor renders its atlas directly into a same-adapter D3D11 deposit texture (zero copies — the atlas IS the deposit slot, `COLOR_ATTACHMENT`), ordered by a shared `ID3D11Fence` imported as a VK timeline semaphore, and the existing D3D11-ends `comp_xbridge` carries it from there — so the bridge needed **no** Vulkan support. A VK session refuses the split only when the deposit can stand up no GPU-side sync at all: fence mode needs `VK_KHR_timeline_semaphore` on the app's `VkDevice` (`reason=no_timeline_semaphore`), and on a driver with no D3D12_FENCE import the deposit falls back to KEYED-MUTEX mode (ADR-039 Phase A; requires `VK_KHR_win32_keyed_mutex`; plane deposits run timing-only per #1274). **OpenGL** has no split and cannot have one — it exposes no adapter-selection API, so the runtime cannot place a GL context — and takes ADR-037 §3 rung 2, logged as `split=0 reason=api_unsupported`; its D3D interop devices do now follow the GL context's own adapter (#1159). Set `DXR_WEAVE_ON_SCANOUT=0` (or `f…`/`n…`/`off`) to KILL it and force the old single-adapter behaviour; `=1` still works and is now a no-op restatement of the default. What it does: the app keeps rendering on its own adapter while the swapchain, the display processor, the HUD and the repaint loop move to the adapter that scans out the panel, with the composited atlas crossing once per app frame through a D3D12 cross-adapter heap. Removes the cross-adapter present, so the weave→scanout residual drops from ~2.5 frame periods to one. Covers **zones, Local2D, authored masks and the 2D-under backdrop** as of Phase 2a on the D3D11 legs (the four mask rasterizers take pure CPU rects and are built on the output device, while the Local2D flatten, the backdrop and a Tier-3 app-drawn mask ride the same egress slot as the atlas as extra planes — dirty-box + change-skip; measured 3 copies per session at rest, zero bridge traffic per repaint tick). The D3D12 leg covered projection only until D12-4/D12-5; it now transports zones, Local2D, the backdrop and app-authored masks too, so `layers_unsupported` is a **retired token** that nothing emits (kept so pre-D12-4 field logs still resolve). The VK leg likewise covers all layer kinds; its only remaining retire triggers are machine failures (`authored_mask` on an R8 plane allocation failure, `dp_refused_scanout`). On the SERVICE it covers **both** paths — direct (the focused client's cropped atlas) and compose (the crop of the combined atlas) — with the panel DP staying on the scanout adapter across a shell attach/detach, the zones wish mask following the DP's device rather than the output half, and unfocused app-HWND flat repaints skipped while it is on. When the scanout adapter already is the app's, ALL THREE accepted tiers now ENGAGE by default (`DXR_SPLIT_SAME_ADAPTER=0` is the shared kill switch back to the old `reason=same_adapter` decline — the fill-engine headroom, not the removed copy, is the property): VK (ADR-039 Phase A), the in-process D3D11 tier (Phase C — all layer kinds, planes eyeball-verified), and the D3D12 tier **via the heavy-d3d12 reroute** — its engage routes through the d3d11 fill arm (its own-legs arm serializes under real app load; `DXR_SPLIT_D3D12_ROUTE=own` keeps it as the A/B control), with Local2D/backdrop/zone planes transported and live window-resize followed. Refused outright under `DXR_LEGACY_STANDALONE`. Every fallback names itself on the one `weave placement:` line. `DXR_WEAVE_ON_SCANOUT_DEPTH=1` forces the deterministic seq−1 slot instead of the opportunistic newest-ready pick; `DXR_TEST_SPLIT_FAIL_STAGEA=1` forces Stage A to fail and `DXR_TEST_FAKE_DP_REFUSE=1` forces a DP refusal on the scanout adapter (both in-process legs: D3D12 retires the engaged split, D3D11 fails Stage A before it engages — ADR-037 §3a), for exercising the two halves of the fallback matrix. **#1172:** an ineligible SERVICE client (`CLIENT_TEXTURE` / present-owner) does not merely stay off the scanout adapter — it gets a display processor of its **own** on the render device, bound to its **own** window, because the shared panel DP follows whichever presenter owns the panel and weaving a render-adapter texture through a scanout-adapter weaver faults inside the vendor SDK. Logged as `split=0 reason=presenter_ineligible,weave_on_ingest`. `DXR_TEST_FORCE_WEAVE_INGEST_DP=1` forces that path on with no split at all (so it is exercisable on a single-adapter box, with `test_apps/probes/weave_rpc_probe_d3d11_win`), `=2` forces the DP creation to fail so the refusal guard runs instead of the weave |
| `DXR_SPLIT_INGRESS` | `adaptive` | **#918 Phase 2b PR 6, service only.** What the bridge does with the app-device source texture. `adaptive` reads a source that has held still IN PLACE and stages only the frame a source CHANGE lands on (a focus change, a controller attaching, a crop texture reallocating), with a 250 ms settle before it re-binds so a resize drag cannot drive one shared-handle re-open per frame. `staged` pins the PR 3-5 behaviour — one extra full-content app-device copy every frame — and exists as the A/B control, not as tuning. A source the render thread does not exclusively own is never read in place regardless: a client's own atlas is written by that client's IPC thread and always stages |
| `DXR_HUB` | **on (kill switch)** | **#2317 step 2 (ADR-059):** the in-process D3D11 leg weaves and presents through the D3D11 hub (`comp_hub_d3d11`) by default **on a cross-adapter box** (`comp_xbridge` ingress); on one adapter (DIRECT ingress, 0 transport copies) only with `=1` until the single-dGPU desktop run. `=0` restores the tier's own #918 split / single-device legs; one `hub placement:` line per session names the rung. Hosted, transparent, texture-class and PQ-atlas sessions stay on the tier's own legs by name |
| `DXR_HUB_PICK_AFTER_WAIT` | **on (kill switch)** | **#2337 (ADR-059 Amendment 5):** on a cross-adapter box the D3D11 hub picks the bridge slot again after its weave wait, so the frame woven is the one just submitted instead of the one before it: one refresh less content age, and D of `DXR_WEAVE_LATENCY_CSV` goes from about +16.7 ms to about 0 at 60 Hz (measured with light apps). A guard keeps it off while copies do not land in time on consecutive frames, because alternating between the two picks judders; resizes and layout changes are not judged. Log: one `#2337 hub slot pick:` WARN per bridge, and an `after the weave wait (#2337): re-picked= held= early= not-landed= …` line beside the bridge's pick distribution (INFO every 1000 weaves, WARN at the end), with how late missed copies landed and how much time the weave had left. No effect on DIRECT ingress or on a same-adapter bridge |
| `DXR_HUB_PICK_WAIT_US` | **2000** (0 = no wait, at most 5000) | **#2337 (ADR-059 Amendment 5):** with the pick after the weave wait, how long an app frame may wait for its own cross-adapter copy when that is just late. Never longer than the time left before the weave would miss its vblank, minus a quarter of a refresh (at least 2 ms) for the weave's GPU work; no wait when that is unknown. Stops by itself for a while when the waits do not bring the copy or when frames that waited miss their vblank more often than the others; an app below the refresh rate waits for at most 1 % of the time. Runs under the compositor lock. Log: the `copy wait (#2337): rescued= wait-expired= …` line beside the bridge's pick distribution |
| `DXR_SPLIT_D3D12_HYBRID_REROUTE` | **on (kill switch)** on a cross-adapter box | **#2375 (ADR-059):** an in-process D3D12 session on a hybrid box weaves and presents through the D3D11 hub (the #1264 reroute, `comp_xbridge` ingress) instead of the tier's own-legs #918 split. Hybrid-laptop record: #2374, #2375 (open legs listed there: single-dGPU #2371, Unreal, part of the mode switch, eye-tracking state change). A false spelling restores the own-legs split (`hub=0 reason=hybrid_reroute_disabled_by_env`); unset, `DXR_HUB=0` does too (`hub_disabled_by_env`); any non-false value engages it even under `DXR_HUB=0`. A failed hub Stage A falls back to the own-legs split on its own (#2376) |
| `DXR_FRAME_STAGE_TIMING` | off | Per-stage CPU timing of the windowed commit. `composite=` is the GPU wait |

## Defaults by GPU topology

| | dGPU (discrete, multi-queue) | iGPU (integrated) | Hybrid laptop |
|---|---|---|---|
| Late weave | **on**, fully effective | **on**; on Windows *dormant on VK* where the driver exposes no VK present-timing extensions — on desktop Linux fed by `VK_KHR_present_wait` or the window system (above) | on; effective on whichever adapter owns the present |
| Repaint | **on**, tier 1 dedicated queue (enable2); enable1 apps: tier 2 only, opt-in `DXR_VK_QUEUE_LOCK=1` (#886) | **on**, tier 2 via `VK_LAYER_DXR_queue_lock` (single queue family) — injected for enable2; enable1 apps opt in with `DXR_VK_QUEUE_LOCK=1` (#886) | on; follows the adapter the session was created on |
| `DXR_DEFER_PRESENT` | *removed from the code* | *removed* | *removed* |
| `DXR_PRESENT_OPAQUE` | off | off — **pure cost on VK** without timing extensions to exploit; the opposite has been observed for engine apps | off |

**Hybrid is the one still being settled — but the answer is now measured.** On this class of laptop
the panel is frequently **scanned out by the integrated adapter** — it holds the active mode — while
the app renders on the discrete one, which makes today's weave a cross-adapter operation: every
woven frame, and every repaint tick, crosses inside `Present`. Measured on the reference box
([hybrid-igpu-weave.md](../investigations/hybrid-igpu-weave.md)): 42 ms present-to-display against
16 ms for a scanout-local pipeline, and a forced repaint burning 327 ms/s of dGPU copy engine
purely on re-transfer.

The **output-device split** (above) is that scanout-local pipeline, and since #918 Phase 3 it is
the DEFAULT rather than a flag. In-process, a window-bound D3D11 or D3D12 session on a hybrid box
weaves and presents through the D3D11 hub, `comp_hub_d3d11` (ADR-059: D3D11 since #2363, D3D12
since #2375), and the Vulkan tier's split is the same hub. Sessions the hub refuses (on D3D11,
a `_hosted` window or a transparent session) and sessions under a kill switch run the tier's own-legs split. The
service runs its own split on **both** of the
D3D11 service's paths — the DIRECT path (PR 3) and the COMPOSE path with a workspace controller
attached (PR 4). So a forced-IPC `_handle` app, a hosted client presenting through the service
window, and the shell composing several of them all weave and present on the scanout adapter, and
the panel display processor stays on that adapter across a shell attach and detach: PR 3's
suspend-under-a-controller is deleted.

Under the service the eligible presenters are exactly the two the runtime owns the surface of
(`SERVICE_WINDOW`, `APP_HWND`); `CLIENT_TEXTURE` and present-owner (`SELF`) clients are
structurally ineligible — the weave destination is a texture the client opened on the app adapter
and presents itself — so the panel DP's bind key carries the device alongside the window, and
migrates (dwell-limited) when focus crosses that boundary. The zones **wish mask** follows the DP's
device rather than the output half (PR 5): it is a CPU-rect raster handed to the vendor as a
hardware control signal, so it wants whichever device the DP is on, which for an ineligible
presenter is still the app device.

`DXR_APP_HWND_LATENCY` **stays at 2** on split sessions: the expectation was that a scanout-local
chain no longer needs depth 2's slack, and the 2x2 said the opposite — off the split depth makes no
difference (16.56 / 16.57 ms p50), on the split depth 1 costs a whole extra refresh (32.70 ms p50)
because the weave consumes a slot the bridge landed a frame ago and a single buffer serialises the
present against the copy legs. A chain on the **render device** defaults to **1** since #3118: on a
60 Hz second screen of the render adapter, full screen at 4K, present-to-display was 15.8 ms at
depth 1 and 31.8 ms at depth 2, both at 60 presents per second without a gap. That covers a window
that followed its screen to the render adapter and every one-adapter PC.

`DXR_SPLIT_INGRESS` (PR 6) is the split's own second lever, and the only one that changes what it
COSTS rather than where it runs. Default `adaptive`: a source texture that has held still is read in
place by the bridge's producer, and only a source CHANGE (focus, a controller attaching, a crop
texture reallocating) stages through the app-device ring for a frame. `=staged` pins the PR 3-5
behaviour — one extra full-content app-device copy on every frame — and is the A/B control, not a
tuning knob.

Cross-adapter sharing has its own traps: D3D11 has no cross-adapter texture path at all on this
stack (all six share flavours fail at the open call, both directions), so the transport is a D3D12
`SHARED | SHARED_CROSS_ADAPTER` heap with D3D11 on both ends; KMT handles share no pixels on some
integrated drivers, so use NT handles.

So the hybrid column has its own default: the scanout-local pipeline, with no flag. #918 is
closed: its Phase 3 made the split the default, and #2363 / #2375 then moved the in-process half
onto the D3D11 hub. The split still needs **SR Platform ≥ 1.37.0+1498** on Leia hardware. Below
that the scanout weave emits transparent-black bursts while nobody is tracked (#1134, closed — a
non-monotonic pulse-animation clock in the vendor weavers, fixed as LeiaSR#190 and verified 0/40
against 8/40 pre-fix). To tell which pipeline a session got, read its `hub placement:` line
(in-process) or its `weave placement:` / `[RENDER] split=` lines; `DXR_HUB=0` and
`DXR_WEAVE_ON_SCANOUT=0` are the A/B controls.

## Measuring any of this

Two traps that have each produced a wrong answer here, both worth more than any advice above:

1. **An unfocused window throttles.** The same load reads ~15 fps unfocused and ~35 focused. Take
   every reading, *and* every load calibration, with the app window focused.
2. **Counters are not pixels.** Present counts and frame rates prove nothing reached the panel.
   Confirm on the display.

Synthetic GPU contention is a poor lever for reaching a target frame rate: presents are
vsync-quantised, so the rate steps 60/N rather than sliding, and enough contention to force a low
step starts destabilising the app under test. Prefer an app that is genuinely heavy in its own
render loop.

Vendor-specific verification recipes — debug overlays, forced-off switches, purpose-built load
demos — live in the vendor plug-in repos, not here.

R is unobtainable on the DComp-bridge (transparent VK) presentation path — DXGI frame statistics
are unavailable there (#1044); the plain-swapchain paths are the instrumented ones.

## See also

- [`docs/roadmap/control-panel-performance-settings.md`](../roadmap/control-panel-performance-settings.md) — the full census of **every** `DXR_*` lever (read site, mechanism, default, tier), and the design for surfacing a small subset in the Control Panel
- [`weave-cadence-vs-eye-prediction.md`](weave-cadence-vs-eye-prediction.md) — how these levers relate to vendor-side late latching and the eye predictor, what exists on Android (short version: #206, the split and the slot partition do not), and the CNSDK prediction measurement plan
- [`docs/adr/ADR-007`](../adr/ADR-007-compositor-never-weaves.md) — the compositor never weaves; the DP does
- [`docs/architecture/compositor-pipeline.md`](../architecture/compositor-pipeline.md)
- [`docs/reference/adapter-selection.md`](adapter-selection.md) — GPU placement on hybrid machines
- [`docs/vendors/README.md`](../vendors/README.md) — index; DP-internal behaviour lives in each vendor's repo
