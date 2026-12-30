---
status: Accepted
date: 2026-12-29
deciders: project lead
issues: [3059, 2699]
related: [ADR-007, ADR-019, ADR-020, ADR-027, ADR-033, ADR-035, ADR-047, ADR-060, ADR-062]
---
# ADR-067: Several woven windows per present-owner

**Status:** Accepted (2026-12-29). Implemented for the Windows D3D11 service, off by default
(`DXR_WEAVE_MULTI_WINDOW=1` in the service's environment turns it on). The desktop-Linux
engine is in review (#3172); macOS and Android are not started. The header
(`XR_DXR_weave` v27) and `docs/specs/extensions/XR_DXR_weave.md` win over the sketches in
this document. Tracking issue: #3059.

## In one paragraph

A present-owner (`XR_DXR_weave`, for example the DisplayXR Browser) may show woven 3D in
several of its own windows at the same time. The session gets **window objects**
(`XrWeaveWindowDXR`); every existing per-session weave call gains a per-window form. The
service weaves each window when that window submits, into that window's own output, with a
display processor of its own. Each window declares its true 3D and 2D areas; the runtime
unites the visible ones of all windows per screen into **one screen-anchored mask** with one
writer, as ADR-027 Decision 6 and ADR-062 D5 require. A session that never creates a window
object behaves exactly as before.

## 1. What this builds on

The division of work is decided elsewhere and is not repeated as a decision here:

- **ADR-027 Decision 6** (with its amendment, in review on branch
  `docs/adr-027-declare-zones-dp-decides`): an application declares its true 3D and 2D areas;
  the runtime passes the true mask on; only the display processor decides what the lens does;
  the mask never touches pixels.
- **ADR-062 D1 and D5** (D5 as corrected by the same change): the runtime knows which part of
  every 3D region can be seen, and unites the visible parts per screen.

This ADR adds only the mechanism for **several windows of one present-owner**: the contract,
the union across windows, and how each window gets its own woven pixels back. Where it says
"the mask" it means the mask of those two decisions.

How much of that exists on `main` today (read at `77ab9d2a6`):

- `aux_util/u_window_visibility` gives one hidden / visible answer per window per screen, with
  the occluder walk and the rect subtraction it is built on (`u_wv_rect_uncovered_area`). It
  does not hand out the uncovered rects.
- The D3D11 service publishes a mask **per client, anchored on that client's window**, and
  only for the client that holds the panel lease (`service_weave_publish_wish`,
  `comp_d3d11_service.cpp:33841`, the gate at `:33858`).
- The per-screen union of visible regions (D5) is in an unmerged draft, #2683, last changed
  2026-11-16, and there it runs only on a zone grid larger than 1×1. It covers one window per
  client.
- The weave engines for Linux, macOS and Android never publish a mask: none of
  `comp_multi_weave_{linux,macos,android}.c` calls `publish_local_zone_mask`; they make
  whole-panel lens requests. ADR-027's amendment lists this as a known deviation; §9 gives its
  fix a work package of its own (R12).

Acceptance test taken over from those decisions (hardware-free, §10 T5): two simulated
display processors, one with a per-area lens grid and one with a whole-panel lens, are given
the same scene by the same client. The mask each receives is **byte-identical** (size, anchor,
content hash, generation sequence), and the client's calls are identical in both runs.

## 2. Context

Read in the code at `77ab9d2a6` unless marked otherwise.

- A weave session binds **one** window: `render.weave_hwnd`
  (`comp_d3d11_service.cpp:1010`), replaced by the next `xrWeaveBindWindowDXR`
  (`comp_d3d11_service_weave_bind_window`, `:34277`). The POSIX engines keep one geometry
  record per client (`comp_multi_weave_*.c`, `mc->weave`).
- A process has one `XrInstance` and an instance has one `XrSession`
  (`oxr_session.c:7977`, "Per instance multi-session not supported"), and one IPC connection
  carries one session. A sandboxed rendering process cannot open the service endpoint itself;
  a sibling process brokers each connection (`xrWeaveExportIpcConnectionDXR`, spec v9).
- All weave state of a session lives in the per-client `render` block of the D3D11 service
  (§6.1 lists it), including its own display processor (`render.weave_dp`, `:873`), which is
  windowless and phased from the window's origin when the plug-in can do that
  (`svc_make_windowless_weave_dp`, `:6485`; `svc_weave_push_present_origin`, `:6556`).
- The batch submit already turns the many 3D rects of one window into one weave: the service
  builds a window-sized two-view atlas (`weave_sbs_tex`, `:1046`, filled at `:36421`-`:36560`)
  and calls `process_atlas` once with the whole window as canvas (`:36581`).
- The lens is decided per client and gated on focus: a client may publish its wish only while
  it holds the panel lease (`client_holds_panel_lease`, `:6117`; the gate in
  `service_weave_publish_wish`, `:33858`). The wish mask is window-anchored.
- The admission quota for the present-owner class is 2 and counts **owner executables**, not
  connections (`ipc_server_handler.c:333`, `:425`-`:451`); connections of one executable are
  siblings.
- A weave submit holds `render_mutex` from its start (`:35466`) and the shared immediate
  context's `immediate_ctx_mutex` (`:35649`) to its end, so weaves of different clients never
  overlap.

## 3. Options

### 3.1 Contract: several windows per session, or one session per window

| | Several windows per session (chosen) | One session per window |
|---|---|---|
| Per-window phase and position | A window object carries its own geometry; the service reads or is told each one | Same, through today's per-session state |
| Sandboxed rendering process | A window is created with one message on the connection that is already open | Needs a second instance per process (refused today) and one brokered connection per window, at window-open time |
| Memory and threads | Per window: its textures. One connection, one server thread, one shared-memory block | Per window: a connection, a server thread, a shared-memory block, a client slot |
| Round trips per frame | One submit per window, as today | One submit per window, as today |
| Quota | Unchanged: one owner | Unchanged by count (siblings), but each window takes a client slot (24) and an IPC slot (32) |
| Refusal and recovery | A window can be refused or flat while the session stays up; one reconnect restores all | A refused window is a failed connect; N reconnect ladders |
| Lens union, occlusion | The service sees the windows of an owner together | The service must group connections by application first |
| Wire compatibility | New calls; a caller that never uses them is the implicit window, unchanged | No new API, but needs multi-instance support in the runtime |
| Service change | Per-window state must be split out of the per-client block (§6.1) | None for state; grouping logic for the lens |

Chosen: **several windows per session.** The deciding facts are the one-instance and
one-session limits, the brokered connection, and that a window refusal must not look like a
lost session.

### 3.2 Who weaves: three shapes

**A. One display processor per window; the lens owned by the runtime's one mask per screen
(chosen).** Each window keeps what a session has today: its own display processor instance,
used once per frame, which is the way a display processor is written to be used. Cost and
behaviour for one window are unchanged by construction. The known weak points, and what the
design does about each:

- *Lens.* Several instances must not each speak for the lens. The mask of §6.3 is published
  by one writer per screen; the other instances get no lens call. This works where the
  instances do not change the lens by themselves (§11 Q4).
- *Bring-up.* A new instance may take seconds. It is created off the session's thread; until
  it is ready the window reports `FLAT_NOT_READY` and is drawn flat, and the session's other
  windows are not delayed.
- *Per-instance judgement.* An instance that judges its own GPU cost or picks its own quality
  mode can pass alone while the sum does not, and two neighbours can differ. The service
  measures the sum per screen (§6.2); a screen-wide decision is a question for vendors (§11).
- *N instances on one device* is a configuration a vendor may not have tested. That is what
  the first work package measures.

**B. One weave per screen per frame, all windows composed into one screen-sized stereo pair**
(2D areas get the same picture in both views). This is how `XR_DXR_display_zones` works for an
application that owns its whole frame, and it gives one lens input, one eye prediction and
one cost limit. It does not fit present-owners, for one reason: **each window draws and
presents its own pixels at its own moment, and a submit must return that window's woven
pixels before it returns.** There is no moment at which all windows' pictures are in. So
either every submit re-weaves the whole screen (N windows cost N screen-sized weaves per
frame), or windows wait for a common tick and show a result that is one frame old, which puts
the woven tile a frame behind the page around it during a scroll. Further costs: the service
would need each window's last input after the client may have reused it; overlapping windows
would need the service to know the stacking order to produce correct pixels, which the
desktop compositor resolves for free today; inputs of several processes would share one
atlas; and two small windows would cost a screen-sized weave.

What B is right about is kept: the windows' 3D areas **are** zones of one screen, with one
mask and 2D everywhere else. Only the weave call is per window.

**C. One display processor per screen, shared; one weave per window submit, scissored to that
window, into the window's own output.** It keeps today's timing, fences and move handling,
needs no stacking order for pixels, and has no per-window bring-up. Its cost is that one
instance is then called N times per frame. Whatever an instance keeps per call is shared
between windows: eye prediction and its filter, any ring it keeps for late correction, its
GPU cost timer and the hysteresis of its mode choice. Two forms:

- `origin`: the instance is told each window's place on the screen before that window's
  weave, and weaves straight into the window's output.
- `screen-target`: the instance always weaves into one screen-sized scratch target at a fixed
  place, with the window's screen rect as canvas, and the service copies that rect out.

**A weaver bound to the display with a constant position and only a changing canvas does not
remove C's problem.** It removes one thing, the change of position between calls. The shared
per-call state is still advanced N times per frame, by calls that belong to different windows
with different sizes and present times. So `screen-target` is no safer than `origin` on those
points, and costs a copy and a screen-sized texture. C is therefore not the default. It stays
available behind the same internal seam as two further modes, because its gains are real if a
display processor turns out to tolerate it.

**The experiment that decides between A and C, and can prove A wrong** (work package R0, the
first one). On a real display, N copies of the existing weave probe (one executable, so one
owner) side by side, each showing a left-white / right-black pattern, with 1, 2, 4 and 6
copies:

1. *Arm A* needs no new code: each copy gets its own display processor today.
2. *Arm C* uses a test hook that makes every present-owner client on a screen use one shared
   instance (`origin`), and a second setting for `screen-target`.

Recorded per arm: is every window's pattern clean while all weave at once; the spread of the
returned eye positions against the one-window run; weave GPU time per window against the
one-window run, and the sum; bring-up time of the second to sixth window; memory of the
service; what the lens does when a copy opens, closes, is covered or leaves the screen.
A fails if a window's pattern breaks, an instance changes the lens by itself, or the sum of
weave times grows faster than the woven area. Then the default becomes the form of C that
passed, and nothing in the contract changes.

## 4. Decision

1. Several windows per session, as `XrWeaveWindowDXR` objects (§5).
2. One display processor per woven window, each woven at its own submit (§3.2 A, §6.2). One
   shared display processor per screen is kept as a measured alternative behind the same
   seam; R0 decides whether it ever becomes the default.
3. One screen-anchored mask per screen for all windows of all present-owners there, clipped
   by visibility, published by one writer (§6.3), under ADR-027 Decision 6 and ADR-062 D5.
4. Views and eyes per window (§6.4).
5. Off by default. `DXR_WEAVE_MULTI_WINDOW=1` in the service's environment turns it on until
   a run on a real display has passed; while off, `xrCreateWeaveWindowDXR` reports
   `XR_ERROR_FEATURE_UNSUPPORTED` and nothing else changes. A session that never creates a
   window object takes today's code path whatever the setting.

## 5. Contract: `XR_DXR_weave` window objects

**Spec version.** `main` is at v24. Two open drafts both take v25 (#3061, #3091; #3091 also
takes structure type `1004999296`). #2018 is an older draft whose numbers (v20, type
`…293`) are already used on `main` and must be re-numbered when it is rebased. This
extension therefore takes **the next free version at merge time, expected v27**, and
structure types `1004999297`-`299` plus the first values of a new decade. The numbers in the
sketches are placeholders until then.

### 5.1 Header sketch

```c
XR_DEFINE_HANDLE(XrWeaveWindowDXR)

#define XR_WEAVE_MAX_WINDOWS_DXR 8   // per session; normal use is 4 to 6

typedef enum XrWeaveWindowStateDXR {
    XR_WEAVE_WINDOW_STATE_WOVEN_DXR          = 1, // the output holds this submit's weave
    XR_WEAVE_WINDOW_STATE_FLAT_HIDDEN_DXR    = 2, // minimised, cloaked or covered: nothing woven
    XR_WEAVE_WINDOW_STATE_FLAT_NO_SCREEN_DXR = 3, // on no screen that has a display processor
    XR_WEAVE_WINDOW_STATE_FLAT_NOT_READY_DXR = 4, // the display processor is coming up
    XR_WEAVE_WINDOW_STATE_FLAT_BUDGET_DXR    = 5, // the runtime is not weaving this window now
    XR_WEAVE_WINDOW_STATE_FLAT_GONE_DXR      = 6, // the OS window no longer exists
} XrWeaveWindowStateDXR;

// Create info. Chain XrWeaveWindowGeometryDXR / XrWeaveWindowLogicalOriginDXR as on
// XrWeaveBindWindowInfoDXR; required where the runtime cannot read the window itself.
typedef struct XrWeaveWindowCreateInfoDXR {
    XrStructureType          type;
    const void* XR_MAY_ALIAS next;
    void*                    windowHandle; // as XrWeaveBindWindowInfoDXR::windowHandle
} XrWeaveWindowCreateInfoDXR;

// Names the window a call is about. Valid on the next chain of XrWeaveSubmitInfoDXR,
// XrWeaveBindWindowInfoDXR (new geometry for that window), XrWeaveSnapGridInfoDXR and
// XrViewLocateInfo (frame the views for that window).
typedef struct XrWeaveWindowSelectDXR {
    XrStructureType          type;
    const void* XR_MAY_ALIAS next;
    XrWeaveWindowDXR         window;
} XrWeaveWindowSelectDXR;

// Chain on XrWeaveOutputDXR. With it chained, a submit for a window that is not woven
// returns XR_SUCCESS and says why; without it, such a submit fails as it does today.
typedef struct XrWeaveOutputWindowStateDXR {
    XrStructureType       type;
    void* XR_MAY_ALIAS    next;
    XrWeaveWindowStateDXR state;
    uint64_t              geometryGeneration; // changes when the window moved, resized or changed screen
} XrWeaveOutputWindowStateDXR;

XrResult xrCreateWeaveWindowDXR(XrSession, const XrWeaveWindowCreateInfoDXR*, XrWeaveWindowDXR*);
XrResult xrDestroyWeaveWindowDXR(XrWeaveWindowDXR);
XrResult xrWeaveWindowSnapRectDXR(XrWeaveWindowDXR, const XrRect2Di* origin,
                                  const XrRect2Di* target, XrRect2Di* snapped);
XrResult xrWeaveWindowSetScreenFlatRegionsDXR(XrWeaveWindowDXR, uint32_t rectCount,
                                              const XrRect2Di* screenRects);
```

### 5.2 Rules

- **Implicit window.** A session that calls `xrWeaveBindWindowDXR` / `xrWeaveBindWindow2DXR`
  without a select has one implicit window, exactly as before v27. A session uses either the
  implicit window or window objects, never both: the second kind of call reports
  `XR_ERROR_VALIDATION_FAILURE`.
- **Submit.** With window objects, every `xrWeaveSubmitDXR` chains a select. The output
  texture, its size, the fence and the fence values belong to that window; the returned eyes
  are for the screen that window is on. Each window has its own `firstChunk` frame.
- **Declared areas.** The submitted rects are the window's 3D areas; the per-submit flat
  regions and `xrWeaveWindowSetScreenFlatRegionsDXR` are its 2D areas, as in v8. A window
  with no 3D area this frame submits zero rects (or does not submit); it then contributes
  nothing to the mask. The mask is the only lens channel a multi-window session has: the
  runtime ignores a hardware display-mode request from such a session and logs it once.
- **Input fence (v24).** One per session, as today. Its values rise across all the session's
  windows.
- **Limits.** `XR_WEAVE_MAX_WINDOWS_DXR` live windows per session; the service may refuse
  earlier. Both report `XR_ERROR_LIMIT_REACHED` from `xrCreateWeaveWindowDXR`, and the
  session and its other windows are unaffected. The class quota still counts owners.
- **Errors.** `XR_ERROR_FEATURE_UNSUPPORTED`: in-process session, a platform without the
  feature, or the feature switched off. `XR_ERROR_HANDLE_INVALID`: a destroyed or foreign
  window. `XR_ERROR_VALIDATION_FAILURE`: mixing kinds, a select missing where required, a
  select on a session without window objects. `XR_ERROR_RUNTIME_FAILURE` keeps its v9
  meaning (refused, retry) and is now reserved for session-wide refusals; per-window
  conditions are reported as a state.
- **A window that is not woven.** State other than `WOVEN`: nothing was woven, the output
  texture is not updated and must not be shown; the caller draws **one view, flat**. It must
  never show the side-by-side input or an output from an earlier state.
- **Destroy.** `xrDestroyWeaveWindowDXR` withdraws the window's areas from the mask before it
  returns and releases the runtime's side of its output and fence. Destroying the session
  destroys its windows.
- **The OS window is destroyed first.** Submits report `FLAT_GONE` until the object is
  destroyed. The handle is never re-bound: a new OS window is a new object.
- **Minimised, cloaked, covered.** The object stays. Submits report `FLAT_HIDDEN` and weave
  nothing; the mask loses the window's areas under the ADR-062 timing (at once for minimise,
  after the dwell for cover). The first submit after it is seen again weaves.
- **Partly covered.** Woven as a whole; the mask holds only the visible part (§6.3).
- **Moved to another screen.** No call is needed where the runtime reads the window; elsewhere
  the caller sends new geometry. `geometryGeneration` changes; the eyes and views switch to the
  new screen; a window across two screens is woven per screen as in v19. On a screen without a
  display processor the state is `FLAT_NO_SCREEN`.
- **Old and new.** A caller checks `extensionVersion` and resolves the new entry points; if
  either is missing, or `xrCreateWeaveWindowDXR` reports `FEATURE_UNSUPPORTED`, it keeps its
  single-window behaviour. An older caller on a newer runtime never names a window and is the
  implicit window.

### 5.3 Wire sketch

The IPC protocol is matched by build between client and service, so it needs no
compatibility of its own.

```jsonc
"weave_window_create":  { "in":  [{"name":"hwnd","type":"uint64_t"},
                                  {"name":"geometry","type":"struct ipc_weave_window_geometry"}],
                          "out": [{"name":"window_id","type":"uint32_t"}] },
"weave_window_destroy": { "in":  [{"name":"window_id","type":"uint32_t"}] }
```

`window_id` (0 = the implicit window) is appended to `ipc_arg_weave_submit`,
`weave_bind_window`, `weave_set_window_geometry`, `weave_set_screen_flat_regions`,
`weave_snap_window_rect`, `weave_snap_window_grid`, `weave_get_output`, `weave_get_fence`,
`weave_get_output_dmabuf`, `weave_get_segments`, `weave_present_feedback`, the
`weave_cursor_*` calls, `lift_weave_rects` and `ipc_view_rig_info`. Submit replies gain
`window_state` and `geometry_generation`. `ipc_arg_weave_submit` plus the dma-buf arguments
must stay within `IPC_BUF_SIZE`; the existing static asserts cover it. A new result code
`XRT_ERROR_WEAVE_WINDOW_LIMIT` maps to `XR_ERROR_LIMIT_REACHED`.

Round trips: one submit per window per frame, as today; creation, destruction and geometry
are rare.

## 6. Windows D3D11 service

### 6.1 State that moves from per client to per window

A new `struct svc_weave_window`, an array of `1 + XR_WEAVE_MAX_WINDOWS_DXR` per client; entry
0 is the implicit window. Lines are in `comp_d3d11_service.cpp`.

| Group | Fields | Lines |
|---|---|---|
| Bound window | `weave_hwnd` (and the dead-window state of #2824) | 1010 |
| Own display processor (mode `window`, and today's path) | `weave_dp`, `weave_dp_hwnd`, `weave_dp_refused`, `weave_dp_client_presents`, `weave_dp_encoding`, `weave_dp_windowless`, `weave_dp_screen_x/y`, `weave_dp_origin_valid/x/y`, `weave_dp_mutex`, `weave_dp_missing_logged` | 873-905, 1681-1696 |
| Woven origin (v12) | `weave_origin_pending*`, `weave_woven_valid/x/y`, `weave_woven_serial`, `weave_woven_next` | 916-923 |
| Output and fence | `weave_output_texture/rtv/handle`, `weave_fence`, `weave_fence_handle`, `weave_fence_value`, `weave_output_w/h`, `weave_output_woven`, `weave_frame_skip`, `weave_frame_woven`, `weave_gen_count`, `weave_gen_inputs`, `weave_saw_frame_first` | 1011-1033, 1111-1113 |
| Present feedback | `weave_pf_weave`, `weave_pf_reports` | 1021-1024 |
| Atlas and crop scratch | `weave_sbs_tex/rtv/srv`, `weave_sbs_w/h`, `weave_crop_tex/srv/rtv`, `weave_crop_w/h/format` | 1046-1088, 1125 |
| Inputs | `weave_input_handle_cached`, `weave_input_cached_is_dxgi`, `weave_input_tex/srv/km`, the fenced ring `weave_in_ring_*` | 1097-1101, 1204-1209 |
| Overlay | `weave_overlay_handle_cached`, `weave_overlay_cached_is_dxgi`, `weave_overlay_tex/srv/km`, `weave_overlay_in_dp`, `weave_overlay_route_logged`, `weave_overlay_dirty`, `weave_overlay_unchanged_next`, `weave_overlay_filter_strength_next` | 1036, 1179-1193 |
| Lift and cursor | `lift_rects`, the `wc_*` cursor request, state, memo and sprite | 1122, 1141-1170 |
| Segments | `weave_offered_screens`, `weave_seg_rebuild`, `weave_wish_withheld`, `weave_segs`, `weave_seg_outcomp`, `weave_seg_device`, `weave_seg_pub`, `weave_seg_out`, `weave_seg_out_ns` | 1516, 1572-1588 |
| View size | `view_size` (the mode table follows the window's screen) | around 1600 |
| Idle | `weave_last_submit_ns`, `weave_idle_released`, `weave_idle_rebind_panel` | 1677-1685 |
| Declared areas | `wish_rects`, `wish_rect_count`, `wish_flat_rects`, `wish_flat_rect_count`, `weave_screen_flat_rects`, `weave_screen_flat_rect_count`, `weave_screen_flat_suspended_until_ns`, `wish_win_w/h` | 2031-2090 |

Stays per client: the input fence (`weave_in_fence*`, 1198-1201), the capture tag and poll
(1065-1075), the timing statistics (1221-1244, with a window index added to their log line),
`declared_present_owner`, the class and the slot.

Moves from per client to **per screen** (§6.3): `zone_published`, `zone_publish_seq`,
`zone_mask_dp_rejected`, `weave_asked_3d_dp`, `weave_ask_under_override`, `wish_replay`,
`wish_flat`, `wish_mask_device`, the watchdog counters (2031-2060).

Functions that take a window instead of reading the client: `svc_client_weave_dp` (6360),
`svc_ensure_client_weave_dp` (6609), `svc_weave_push_present_origin` (6556),
`service_weave_publish_wish` (33841), `comp_d3d11_service_weave_set_screen_flat_regions`
(34183), `comp_d3d11_service_weave_bind_window` (34277), `svc_weave_snap_owner` (35017),
`comp_d3d11_service_weave_submit` (35253), the export, origin, segment and display-time
getters (36792-37125), `pipeline_weave_idle_release_if_due` (13954),
`pipeline_primary_lens_tick` (17439), and the zone-scoped locate
(`ipc_try_get_sr_view_poses`, `ipc_server_handler.c:914`).

This split is a pure refactor and lands first, alone, with the implicit window as the only
window.

### 6.2 Display processors

- **Default: one per window** (`DXR_WEAVE_WINDOW_DP=window`). It is today's per-client
  instance (`svc_ensure_client_weave_dp`, `:6609`), moved to the window with the rest of
  §6.1: windowless and phased from the window's origin where the plug-in can, bound to the
  window otherwise.
- **Bring-up.** Today the instance is created on the client's own thread, outside
  `render_mutex`. With several windows on one session that would stall the session's other
  windows, so a window's instance is created on a service worker; submits for that window
  report `FLAT_NOT_READY` until it is there. The implicit window keeps today's behaviour.
  Destruction happens on the render thread's idle path, with `try_lock` only, as today.
- **Alternatives** `origin` and `screen-target` (§3.2 C): one instance per screen, made with
  the per-screen factory and no window, created on the first submit that needs it under a
  per-screen creation lock and released when every window on the screen has been idle. In
  `screen-target` the service clears the canvas rect before the weave, so no pixel of
  another window or client woven there earlier can reach this window's output, and composites
  the overlay itself after the weave.
- **Locking.** Unchanged in kind. A window's weave holds `render_mutex` and
  `immediate_ctx_mutex` for its whole length, so the weaves of all windows and all clients on
  the shared immediate context are already serialised, and an instance is only ever used
  under `render_mutex`. A client's window table is written on that client's IPC thread under
  `render_mutex` and read under it. The order stays `c->mutex` → `render_mutex` → leaf locks;
  creation locks are taken with nothing held.
- **Cost.** Woven pixels are the sum of the visible windows' areas; a hidden window is not
  woven. The service already times each weave; it adds the sum per screen per frame interval
  to its periodic log. A budget that holds back the least visible unfocused windows with
  `FLAT_BUDGET` (R7) is off until measured.
- **Schedule.** There is no service-side tick. Each window is woven at its own submit and
  keeps its own present-feedback predictor, because each has its own presents.

### 6.3 The lens: one mask per screen

This is ADR-062 D5 carried to several windows. A per-screen arbiter (pure logic in
`compositor/util`, host-tested; it starts from draft #2683's region code rather than beside
it) holds, for every woven window on the screen, its declared 3D rects and 2D rects in screen
pixels and its uncovered region. On any change it rasters

    mask = union over windows of ( uncovered(window) ∩ (3D areas − 2D areas) )

over the whole screen and publishes it, anchored on the screen. Rules, each a direct
consequence of ADR-027 Decision 6:

- **Every visible woven window contributes, focused or not.** The lease gate on the wish
  (`:33858`) does not apply to present-owner windows. Under a workspace controller the
  controller still owns the panel (ADR-035), unchanged.
- **One writer per screen.** The arbiter publishes through one carrier instance per screen
  and gives the other instances no lens call at all. The carrier is the oldest live window's
  instance; it changes make-before-break (publish to the new one, then clear the old one),
  and the arbiter publishes again after any instance on the screen is created or destroyed.
- **"None" is published, not withdrawn.** When no window on the screen has a visible 3D area,
  the carrier publishes an all-zero mask with its own generation (also on a screen that starts
  with zero areas). An empty mask means "no 3D area"; the display processor decides what the
  panel does with it. A clear means "this instance no longer speaks for the screen, back to the
  display mode" and goes only to a former carrier (after the new one holds the mask) and at
  teardown. Turning "no 3D area" into a clear would let a display processor that maps a clear to
  its display mode keep the lens in 3D while every window declares nothing (seen on a DS1 in
  R8). Desktop Linux: `u_wsm_sync_decide` (`u_weave_screen_mask.h`), host-tested in
  `tests_aux_weave_screen_mask`.
- **The same mask on every display processor.** The arbiter never asks whether a lens is
  per area. A partly covered window contributes its uncovered part. The grid condition of
  #2683 is dropped.
- **Needs from the visibility helper.** The uncovered rects, not only the hidden answer, and
  occluders of the same process counted (one browser window over another).
- **A display processor without a mask entry** cannot be given the mask. One shared adapter
  at the display-processor boundary turns the mask into that interface's whole-panel request.
  It is the only place that does so, and it is retired per platform by R12.

### 6.4 Views and eyes per window

Eye tracking is per screen and shared. What differs per window is the framing. A zone-scoped
locate with a window select is framed from that window's rect on its screen, with that
screen's eyes and nominal viewer; without a select it is framed from the implicit window as
today. The per-screen split of v19 and the mode table that follows the window's screen
(ADR-047 Amendment 10) are kept per window.

**Every woven window has a tracked viewer, whichever instance writes the mask.** "One writer
per screen" means that all instances but one never make a lens request. A display processor
that starts its tracking with its first lens request, or rests it when its own lens is not
shown, then weaves those windows for nobody: found on hardware with two windows, where only
the mask's writer had a tracked viewer (a simulated viewer hides it). The contract is
therefore stated outright: a display processor that is asked to weave is asked to weave for a
viewer and must track that viewer even if it makes no lens request and publishes no mask. The
service says so through the existing appended slot `set_keep_tracking` (ADR-061, D3D11 slot
37, no interface change): true for a window object's instance from its first woven submit,
false when the window has not been woven for the weave idle time (hidden, covered, held in
2D, empty, a silent caller) and at once when the window or its instance goes away (closed,
instance given back, client gone), each change followed by one eye read of that instance so
that a display processor which applies the request at an eye read does so before anything is
destroyed. It is sent on change only, is the same for every window (no branch on the vendor,
the panel or on who carries the mask, so a hand-over sends nothing), and is the OR of its
reasons where an instance has more than one (woven window, 3D share). Because the request
keeps a camera awake, taking it back is part of the rule, not an optimisation. A display
processor without the slot is left to its own rules. Pure logic
`comp_weave_window_tracking_*` (`comp_weave_windows.h`), host-tested; one
`[weave_tracking]` log line per window and change.

### 6.5 Interface addition for display processors (append-only, ADR-020)

The existing mask entry is described as one client's window. A display processor that is to
decide for several windows needs one thing it cannot know today: that the mask it is given is
the **complete truth for its screen**, and that no other lens call will follow. Proposed for
the ADR-027 amendment to adopt or reject, in every graphics-API variant of the vtable:

```c
/*!
 * Publish the screen's 3D-area mask. The mask covers the whole screen the display
 * processor is bound to (R8, any resolution, 1 = a visible 3D area, 0 = 2D), and is the
 * union for every window the runtime weaves there. While a screen mask is live the
 * runtime makes no request_display_mode call on this screen: the display processor alone
 * maps the mask to its lens. @p seq changes only when the content changes.
 * Optional. Absent: the runtime publishes the same bytes through publish_local_zone_mask
 * with the screen as anchor.
 */
bool (*publish_screen_zone_mask)(struct xrt_display_processor_d3d11 *xdp, void *d3d11_context,
                                 void *mask_srv, uint32_t mask_width, uint32_t mask_height,
                                 uint64_t seq);
bool (*clear_screen_zone_mask)(struct xrt_display_processor_d3d11 *xdp);
```

with feature macros `XRT_DP_*_HAS_PUBLISH_SCREEN_ZONE_MASK`, no ABI bump. No capability is
added for the runtime to read.

## 7. Other platforms

The Linux part summarises an audit of the Linux path made for this ADR (same commit); the
claims this decision rests on were checked again here and are marked.

- **Desktop Linux.**
  - All weave state is one block per session in the weave engine, as on Windows; windows per
    session is the same split there. The rendering process's one session is created before
    its sandbox, and desktop Linux has no way to adopt a brokered connection (the adopt paths
    are compiled for two other platforms only), so one session per window is not possible
    there at all. *Checked: the one-session limit.*
  - Each window has its own dma-buf output, release sync and woven origin.
  - X11: each window has an id; the contract maps directly.
  - Native Wayland: **several windows cannot be placed today.** A client is not told where
    its surfaces are, and the window-geometry source (the desktop-shell extension) cannot say
    which of its entries is which window of the application; today the feed follows the
    focused window. It needs a per-window identity that the application sets and the
    extension reports, a stated stacking order, occlusion that counts windows of the same
    process and reports the uncovered part, and a window argument on every call that is keyed
    by process today. That is work package R8b and it gates Wayland.
  - The audit suggests the shared-instance form (§3.2 C, `origin`) for Linux. This ADR does
    not take that as the default, for the reason given in §3.2, but keeps it selectable; on
    Linux one fact weighs for it and R0 should be repeated there: the reference plug-in on
    Linux keeps one lens owner per process whatever the number of instances, so the
    one-writer rule of §6.3 is already how it behaves.
- **macOS.** Geometry comes from the caller per window, so the contract maps directly. The
  engine keeps one record per client and must keep one per window. *Read at outline level
  only.*
- **Android.** Split screen is two surfaces of one application. Geometry is caller-supplied
  per window already (v7). The engine has single-window state to split. Whether the vendor
  path there can weave two surfaces in one frame is unknown (§11 Q6). *Read at outline level
  only.*
- None of the three engines publishes a mask today (§1); R12.

## 8. Lens decisions on this path that are made outside a display processor today

Listed for the ADR-027 amendment, with the package that removes each. Lines are in
`comp_d3d11_service.cpp` unless a file is named. Not on the list: the wish watchdog
(`service_weave_wish_watchdog`, 33770); it reads the grid after a publish, to check that the
display processor acted, and decides nothing before it.

| # | Where | What it decides | Package |
|---|---|---|---|
| 1 | `service_weave_publish_wish`, 33891-33903 and 34013-34025 | No mask entry, or a rejected publish: the service makes a whole-panel 3D request | R4 (the adapter of §6.3) |
| 2 | `weave_force_3d_if_needed`, 33403 | The service turns the lens on for a present-owner by itself | R4 |
| 3 | `service_weave_publish_wish`, 33905-33920 (#2579) | Withholds the mask because a panel-wide lens would turn any mask into 3D | R4 (the per-screen mask is empty there by construction) |
| 4 | `comp_panel_vote_wish_is_flat` at 34002; `g_svc_panel_vote_yielded_dp`, 5930 | Reduces a wish to flat / not flat to silence another instance | R4 (one writer per screen) |
| 5 | 33885 and `service_apply_pending_mode`, 15812 | A hardware 2D request from the application withdraws its mask | R4 + browser B3 |
| 6 | `g_svc_presenter_hidden`, 5908, applied in `dp_request_display_mode_checked`, 5953 | A hidden presenter becomes a 2D request instead of an empty area in the mask | R4 |
| 7 | `client_holds_panel_lease`, 6117; the gate at 33858 | Only the focused client's areas reach the lens | R4 |
| 8 | Sticky-flat suspension, 33938-33950 (#939) | Edits the declared 2D areas around one vendor's evaluation timing | R4 |
| 9 | Draft #2683 | Publishes the visible part only on grids larger than 1×1 | R4 |
| 10 | `comp_multi_weave_linux.c:2400`-`2412` | Paints 2D areas flat, with a lens capability given as the reason | R12 (the painting is a pixel rule and may stay; the reason may not) |
| 11 | `comp_multi_weave_linux.c:1352`-`1407` and `:4648`, `comp_multi_weave_macos.c:381` and `:1270`, `comp_multi_weave_android.c:861`-`891` and `:1080` | Whole-panel lens requests; no mask is ever published | R12 |
| 12 | `oxr_local_3d_zone.c:156`-`221` | Tells applications the lens grid (advisory by its spec) | R1 (spec text: a present-owner does not read it) |
| 13 | The browser's foreground-demand lens request, its whole-panel flat latch and its menu hold | The application asks for the lens itself | browser B3 |

## 9. Work packages (runtime)

| ID | Scope | Owns | Needs | Accepted when | Model |
|---|---|---|---|---|---|
| R0 | **First.** The experiment of §3.2: script for N probe copies; test-only hook for a shared instance in both forms; report | `scripts/`, a test-only hook in `comp_d3d11_service.cpp` | none | The table of §3.2 is recorded on a real display for 1, 2, 4 and 6 windows in all three modes, with a stated verdict | opus |
| R1 | Contract: header, spec text, registry, `oxr_weave.c` entry points and validation, `proto.json`, handlers, engine entry points that refuse | `XR_DXR_weave.h`, `XR_DXR_weave.md`, `oxr_weave.c`, `ipc/`, `xrt_compositor.h` | none | CI green; proto and validation tests; an old probe runs unchanged; create reports `FEATURE_UNSUPPORTED` | opus |
| R2 | Per-window state split in the D3D11 service (§6.1), implicit window only, no behaviour change | `comp_d3d11_service.cpp` (state and the listed functions) | none | Windows CI; captures of the single-window probe equal before and after; no new lock | fable |
| R3 | Window objects in the service: create, destroy, submit per window, bring-up off the session thread, states, idle | `comp_d3d11_service.cpp` (bind, submit, instance lifetime, idle) | R1, R2 | T1-T4 pass on the simulated display | fable |
| R4 | Screen mask arbiter on top of #2683; uncovered rects and same-process occluders in the visibility helper; removal of §8 items 1-9; the adapter; `publish_screen_zone_mask` | `compositor/util/comp_screen_mask.{h,c}` (new), `u_window_visibility*`, the wish code, the vtable headers, the simulated display processor | R2 | T5, T6 pass; a lens request can no longer be applied after the lease moved (the 20 ms flat blip in browser-pvt#473) | fable for the service part, opus for the pure logic |
| R5 | Views per window: locate select, segments and mode table per window | `ipc_server_handler.c` locate path, `oxr_session.c` locate chain | R1, R2 | T7 passes | opus |
| R6 | Test client with N windows in one session, captures per window, scripted moves | `test_apps/probes/` (new) | R1 | Runs headless on the simulated display in CI | opus |
| R7 | Limits, budget, `displayxr-cli status` rows per window | `u_status_snapshot.c`, cli, service | R3 | T8 passes | opus |
| R8 | Desktop Linux engine: per-window state, window objects, X11 | `comp_multi_weave_linux.c` | R1 | T1-T4, T7 on Linux with the simulated display | opus |
| R8b | Wayland: per-window identity, stacking order, uncovered part and window-addressed calls in the window-geometry source | the desktop-shell extension and its spec | none | Two windows of one process are told apart with focus elsewhere | opus |
| R9 | macOS engine | `comp_multi_weave_macos*.c` | R1 | T1-T4, T7 on macOS | opus |
| R10 | Android engine | `comp_multi_weave_android.c` | R1 | two surfaces woven on a device | opus |
| R11 | Cause of #2699 | none (analysis), then a fix | none | A reproduction with a dump, or a reasoned close; required before the default changes | fable |
| R12 | The Linux, macOS and Android engines publish the screen mask and stop making whole-panel lens requests; §8 items 10 and 11 | `comp_multi_weave_{linux,macos,android}.c`, the Vulkan and Metal vtable headers | R4 (the arbiter and the adapter) | T5 and T6 pass on each platform's simulated display | opus |

Order. R0, R1, R2, R6, R8b and R11 start at once and do not touch the same code (R0's hook
is removed by R3). The first slice that can be shown is **R1 + R2 + R3 + R6**: two windows
of one session woven on the simulated display, then on a panel with the browser's first
packages. R4 follows and is what makes the lens right; R5 makes look-around right per window.
R7 to R10 and R12 are independent of each other.

## 10. Tests

Hardware-free, on the simulated display, with the R6 client. Each window paints its own
index as a colour in the left view and a second colour in the right view, so a capture names
the window and the eye it came from.

- **T1 Windows.** Two, three and six windows; each window's woven capture holds its own
  colours and no other's.
- **T2 Refusal.** The ninth window reports `LIMIT_REACHED`; the other eight still weave. With
  the feature off, create reports `FEATURE_UNSUPPORTED` and the implicit window weaves.
- **T3 Lifecycle.** Destroy, minimise, restore, cover, uncover and close-without-destroy give
  the states of §5.2; a state other than `WOVEN` never changes the output texture.
- **T4 Old caller.** The existing single-window probe gives the same captures as on `main`.
- **T5 Same mask on every lens (ADR-027 Decision 6).** The same scene on a simulated display processor with a per-area grid and
  on one with a whole-panel lens: identical mask (size, anchor, hash, sequence), identical
  client calls. The simulated display processor logs the hash.
- **T6 Mask content.** Two windows side by side: the mask is exactly their 3D areas. One
  window moved over the other: the covered part leaves the mask after the dwell, and returns.
  Focus on a window with no 3D: the mask does not change.
- **T7 Right window's views.** Move window B; A's located views do not change and B's do.
  Swap the two windows' positions; the views swap.
- **T8 Status.** `displayxr-cli status --json` lists each window with its screen and state.

Mutation checks. Each of these one-line faults must make a named test fail, and is run once
when the test is written: use window 0's rect for every window (T7, T1); use the last
submitter's origin for the next window's weave (T1 by a phase stripe the simulated display
draws from the origin); return window A's output handle to B (T1); take the mask from the
focused window only (T6); ignore the visibility clip (T6); skip the canvas clear in
`screen-target` (T1 with a moved window).

On a real display, after the above: the R0 run; two and six windows side by side and
overlapping with the left-white / right-black pattern; drag one window while the others
stay; a 3D window next to a text window that has focus; two applications; two screens;
minimise and close; GPU time per window against one window.

## 11. Risks and open questions

Only a run on hardware can settle:

- **Q1.** Do several display processor instances on one graphics device weave cleanly in the
  same frame, each for its own window? (R0, arm A)
- **Q2.** Does one shared instance, called once per window per frame, keep a clean weave, its
  one-window eye noise and its one-window cost per pixel, in either form of §3.2 C? (R0, arm C)
- **Q3.** On a display whose lens is panel-wide, what does a 2D window look like next to a 3D
  one? This is the display processor's decision; it is listed because people will see it.
- **Q4.** Does any instance change the lens by itself when it is created, destroyed, covered
  or leaves the screen, against the one-writer rule of §6.3? (R0)
- **Q5.** Bring-up time and memory per instance; GPU time with six windows on an integrated
  GPU. (R0)
- **Q6.** Android: can the vendor path weave two surfaces in one frame?

Can be settled without hardware:

- #2699 has no cause yet; it happened at a third bind on a two-screen system. R11.
- Wayland placement of several toplevels (§7).
- Whether `XR_WEAVE_MAX_WINDOWS_DXR = 8` should be a limit of the service rather than the
  header.
- Spec-number order with #3061, #3091 and #2018.

Questions for display-processor vendors, in neutral words:

1. Is it supported to run several weaver instances on one graphics device and one screen,
   each called once per frame for its own window, with the calls serialised?
1b. Is it supported to call one weaver several times per frame for different regions of the
   same screen? Does it matter whether the region's place changes between calls, or only the
   viewport inside a fixed screen-sized target?
2. Does each weave call advance tracking prediction or filter state, so that N calls per
   frame change its behaviour?
3. If several weaver instances exist on one graphics device, what is shared and what is per
   instance (tracking, lens state, cost limits, quality mode)?
4. Can the lens be driven only by an explicit call or mask from the host, with weavers never
   changing it on creation, destruction, occlusion or leaving the screen?
5. Can a quality or cost decision be made once for the screen rather than per instance?

## 12. What was verified, and what is assumed

- Read in code: everything cited with a line number; the one-session limit; the quota rule;
  that the batch path composes one atlas per window and weaves it in one call; that weaves are
  serialised under two locks; the zone limits (32 zones per frame, `oxr_objects.h:163`) and
  the mask entry's signature; that the simulated display processors implement the mask entry
  with a configurable grid.
- Not run: nothing in this document was built or executed.
- Read in the reference plug-in (not this repository): each display processor instance on
  Windows owns its own vendor context and makes its own explicit lens calls, and a per-screen
  windowless instance is created so that the weaver itself never changes the lens.
- Taken from the Linux audit without re-reading: the Wayland identity gaps and the list of
  per-session state in the Linux engine.
- Assumed: that several instances on one device work (by design of the reference plug-in, not
  tested by anyone); that a canvas-scoped weave into a larger target is phased correctly (the
  legacy single-rect path relies on it); how any vendor weaver behaves with several calls per
  frame; that separate vendor contexts do not overwrite each other's lens state.
