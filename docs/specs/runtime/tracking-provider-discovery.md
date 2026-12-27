# Viewer-Tracking Provider Discovery Contract

**Status:** implemented (ADR-054 §4.1, N6 Part 2, #2144) — in-process, service and out-of-process hosting
(§4a, the N8 viewer pose page), per-screen routing (§4b), the per-screen viewer-tracking setting (§4c, ADR-066 Part B).
**ABI:** `src/xrt/include/xrt/xrt_tracking_plugin.h`, major 1 (`XRT_TRACKING_PLUGIN_API_VERSION_CURRENT`).
**Siblings:** [plugin-discovery.md](plugin-discovery.md) (display processors),
[input-provider-discovery.md](input-provider-discovery.md),
[conversion-provider-discovery.md](conversion-provider-discovery.md).

A **viewer-tracking provider** measures where the viewer is — head pose and the left / right eye
positions, in display space — from a sensor the display processor does not own: a colour webcam,
a depth camera, a wearable. It is the fourth component class of ADR-054. Eye tracking does two jobs
that used to be conflated: *weaving eyes* (internal to the display processor, phase-matched to its
optics) and *look-around eyes* (the eyes `xrLocateViews` renders for). A provider only ever serves
the second job, and only on a screen whose display does not track the viewer itself.

## 1. What a provider is

- **Session-free.** It never sees an OpenXR session, a compositor or a graphics device.
- **Owns its own thread.** `start()` opens the source and starts the provider's thread, which
  pushes timestamped samples into a runtime-owned sink; `stop()` joins it.
- **Publishes samples, not a latest value.** Each sample carries its *capture* time. The trunk
  keeps them in an eye-pair ring (`util/u_eye_history.h`, the same ring the DP eye query uses,
  N6 Part 1) and samples it at the caller's target time — the frame's `displayTime` for
  `xrLocateViews`: interpolated between samples, predicted a bounded distance past the newest
  (§4d), "last known, not tracking" when the newest is older than 500 ms.
- **Never pushes into a display processor.** There is no `set_viewer_eyes` slot on the DP; the
  trunk decides whose eyes the *views* follow, the DP keeps weaving from its own.

## 2. C ABI

Single exported symbol `xrtTrackingPluginNegotiate` (`XRT_TRACKING_PLUGIN_ENTRYPOINT_NAME`),
`xrt_tracking_plugin_negotiate_fn_t`. ADR-020 rules: `struct_size` first on every struct,
append-only vtables guarded by `XRT_TRACKING_PLUGIN_IFACE_HAS`, a major mismatch is rejected by the
shared loader's ABI gate before any dispatch.

| Slot | Meaning |
|---|---|
| `probe(&inst)` | Is there a **usable source** on this system? Cheap, opens nothing. `XRT_SUCCESS` = yes; `XRT_ERROR_PROBER_NOT_SUPPORTED` = cleanly no. This is the "usable source at system creation" §5 composes on. |
| `describe(inst, &info)` | What it tracks (`XRT_TRACKING_TRACKS_EYE_PAIR` / `HEAD_POSE` / `GAZE` / `CAMERA_SPACE`), typical latency, a human source string, the camera key. Optional. |
| `start(inst, sink)` | Start producing into `sink->push(sink, &sample)` from the provider's thread. Called **on demand** — the first time the trunk needs a viewer on a screen this provider serves — never at load. |
| `stop(inst)` | Stop and close the source; returns after the thread stopped pushing. |
| `get_status(inst)` | `STOPPED` / `RUNNING` / `NO_SOURCE` (camera unplugged). Non-blocking. Optional. |
| `destroy(inst)` | Free. |
| `describe_settings` | The settings it reads (ADR-054 decision 7). Optional. |
| `get_license_state` / `activate` | Licence state and activation (§3 *Licence state*). Optional, appended. |
| `get_availability(&out)` | ADR-066 Part B (§4c): could it serve a viewer here if a screen asked, and if not why (`NO_CAMERA`, `NO_ESTIMATOR`, `NO_CAPTURE_BACKEND`, `UNLICENSED`, `OTHER` + a detail string), and its own opt-in (`SERVE_BY_DEFAULT`). Enumerates, never opens a camera. Asked after `probe()` whether probe said yes or declined. Optional, appended (`XRT_TRACKING_PLUGIN_IFACE_HAS_GET_AVAILABILITY`); absent = "available if probe succeeded, reason unknown, serves by default". |

`struct xrt_tracking_viewer_sample` (display space: metres, origin at the centre of the display
surface, +X right, +Y up, +Z out of the glass toward the viewer):

| Field | |
|---|---|
| `flags` | `EYES_VALID`, `TRACKING` (lock right now; clear = last known), `HEAD_POSE_VALID`, `CAMERA_VALID` |
| `capture_ns` | Monotonic (`os_monotonic_get_ns`) time the sensor captured it |
| `left_eye[3]`, `right_eye[3]` | Eye positions |
| `head_position[3]`, `head_orientation[4]` | Head centre + orientation (x, y, z, w) |
| `confidence` | 0..1, provider scale |
| `screen_hint` | Reserved for per-screen providers (0 today) |
| `camera` | `struct xrt_tracking_camera_sample`, see §6 |

Host iface (`struct xrt_tracking_plugin_host_iface`, process-lifetime storage):
`get_setting` (the one options contract), `get_display_geometry` (panel size + nominal viewer of
the active display; `XRT_ERROR_INPUT_HOST_GEOMETRY_NOT_READY` before the runtime knows it), and
twelve reserved slots — the place an ADR-043 camera-consumer open and the N8 pose page land
without a major bump.

## 3. Discovery

### Windows — registry

`HKLM\Software\DisplayXR\TrackingProviders\<id>` with the shared row fields: `Binary` (required,
absolute), `DisplayName`, `Vendor`, `Version`, `ProbeOrder` (default 100, lower wins), `Enabled`
(DWORD, absent = 1) and a `Settings` subkey. The per-user overlay applies exactly as for the other
classes: `HKCU\Software\DisplayXR\TrackingProviders\<id>\Enabled` wins over HKLM unless
`HKLM\...\TrackingProviders\Policy\Lock` = 1. `Policy` is reserved (never a row).
`PreferredPlugin` (REG_SZ) at the root: HKCU, then HKLM (HKCU hidden under `Policy\Lock`).

### POSIX — JSON manifests

`NNN-<id>-tracking-provider.json` in the shared discovery roots (`XRT_PLUGIN_SEARCH_PATH`, then the
per-user dir, then the system dirs) — the suffix is the router (ADR-053), so the DP loader never
reads one. Schema as every class (`file_format_version` "1.0", `plugin.{id, display_name, vendor,
version, binary_path, probe_order, enabled, settings, settings_schema}`). `PreferredPlugin`:
`XRT_PREFERRED_TRACKING_PLUGIN_ID`, then the per-user `tracking-preferred` file. There is no
per-user `Enabled` store — the manifest's `enabled` is the switch.

### Android

Deferred: vendor components ship inside the runtime APK there and no Android tracking provider
exists yet (the class row has no Android prefix).

### Component settings

The one options contract (ADR-054 decision 7, `docs/specs/runtime/plugin-discovery.md`):
`DXR_TRACKING_<ID>_<KEY>` in the hosting process's environment (always wins), the per-user store,
the row's `Settings\<KEY>` / manifest `settings`. A provider never calls `getenv`. Reserved key
names for camera-based providers are listed in §6.

### Selection and lifetime

The scan is one-shot per process and **lazy**: it runs the first time the arbiter (§4) needs it,
which is only for a display that does not track, declares EXTERNAL_OK, in a process that hosts
providers. Each enabled row is loaded through the shared loader (path guard, provenance gate,
ABI gate) and probed; every provider whose probe claims a usable source stays resident, ranked
**`PreferredPlugin` first, then ProbeOrder** (ties by id). The rank-0 provider serves the screen.
`DXR_TRACKING_PROVIDERS=0` in the process skips the scan (CTS / test isolation).

The primary screen's viewer source is decided at system creation and is **static per instance**:
a provider enabled, disabled or preferred later takes effect at the next app launch (the same rule
as `dp set`) — in the service, at the next service start (§4a). Other screens follow the display
topology (§4b). The chosen provider is started on the first viewer request and stopped at system
teardown — or, when the service hosts it out of process, when nobody has asked for a viewer for
about 15 s (§4a idle stop), and started again on the next request.

### Licence state (ADR-054 N5)

A provider may report a licence state through the optional
`get_license_state` slot, appended after `describe_settings` with `activate`
(`XRT_TRACKING_PLUGIN_IFACE_HAS_GET_LICENSE_STATE`,
`XRT_TRACKING_PLUGIN_IFACE_HAS_ACTIVATE`; the contract every class shares:
plugin-discovery.md §2.4). The scan asks after a successful `probe()`: a
provider that says `unlicensed` or `expired` is **not resident**, exactly like
one that declined, so the next provider in rank serves the viewer, and with
none left the views stay on the nominal viewer. A provider without the slot
reads `not_applicable` and is never skipped for it.

The scan runs once per process, so a licence change takes effect at the next
one: the next process in-process, or the next spawn of
`displayxr-tracking-host`. The host re-reads the state every tick while it
serves; when it turns blocking the host stops the provider and exits, and the
service's next spawn scans again and falls through. `tracking list` shows a
`Licence` column and `tracking list --json` a `licence` object per row;
`tracking activate <id> <token | @file>` hands a token to the `activate` slot.

## 4. Arbitration (trunk policy)

Per screen, in this order (`target_viewer_arbitrate`, pure, `tests/tests_viewer_arbitration.cpp`):

1. **The display processor's own eyes, if it tracks** (`supported_eye_tracking_modes != 0`) — even
   while its tracker has lost the face. Weave and rendered views must come from the same eyes; the
   trunk never splices a second source into a screen whose weave uses tracked eyes. A provider is
   in **standby** there: enabled, outranked, no camera opened — reason "display tracks the viewer
   on this screen".
2. **The best enabled provider** — only when the display's **viewer policy** is `EXTERNAL_OK`.
3. **The nominal viewer.**

A display without tracking whose policy is `OWN` keeps its own (untracked) eyes; `FIXED` keeps the
nominal viewer ("display is FIXED"); `EXTERNAL_OK` with no usable provider gives "no source".

### The viewer-policy slot

`xrt_plugin_iface::get_viewer_policy(inst, display)` — appended after `get_claimed_cameras`
(ADR-020: `struct_size`-gated, `XRT_PLUGIN_IFACE_HAS_VIEWER_POLICY`, no ABI bump), returning
`XRT_PLUGIN_VIEWER_POLICY_OWN` (1), `EXTERNAL_OK` (2) or `FIXED` (3). A plug-in without the slot,
a NULL slot, 0 or an unknown value read as **FIXED**, so no installed display changes behaviour.
`display` is a runtime-built descriptor, NULL = the plug-in's active panel. `sim_display` declares
EXTERNAL_OK. Reference: `docs/reference/xrt_plugin_iface.md`.

### 4a. Hosting: in-process and in the service

The provider is hosted by **the process that computes the views**, once:

| Process | Hosts? | What it does |
|---|---|---|
| In-process runtime (`_handle` / `_texture` / `_hosted`) **with no service running** | yes | `oxr_session.c` splices the provider's eyes into `xrLocateViews` (the fallback) |
| In-process runtime **beside a running service** | **no — it reads the service's pose page** | finds a live page at system creation, loads no provider, posts demand on its first viewer request, drains the page into its own ring (§4a "Out-of-process hosting") |
| `displayxr-service` | **owns it — one provider for every client** | runs the provider in `displayxr-tracking-host` (or in itself without that binary), creates the pose page, splices the page's eyes into the IPC view paths with the same arbitration (`target_viewer_tracking.c`) |
| `displayxr-tracking-host` | **yes — the only process the provider's code runs in** | spawned and supervised by the service; the provider's sink IS the page writer |
| IPC client (any app under `XRT_FORCE_MODE=ipc`, a workspace session, a weave present-owner) | **never** | it never creates a native system, so `xrt_system_devices::viewer_tracking` is NULL and nothing is scanned or loaded; the service's answer is used as is |

A hybrid runtime is therefore in-process when it has no service and an IPC client when it has
one, and a provider is never loaded twice on one desktop: an in-process app *beside* a service
reads the same page the service's IPC clients are served from, so the camera is opened once.
(Before this release such an app hosted its own copy and the camera was opened twice.)

In the service, every place that hands an IPC client eyes **for its views** asks the arbitration
(`ipc_viewer_override_eyes` → `xrt_viewer_tracking_override_eyes`, `ipc_server_handler.c`):

- the locate — `ipc_try_get_sr_view_poses` (D3D11 service: the client's render pair and the
  `XR_DXR_view_rig` raw channel) and `ipc_try_get_oop_view_poses` (macOS / desktop Linux / Android
  null + comp_multi: the head set, DP or nominal, N-view shape kept and translated onto the pair);
- the zone-scoped locate re-framed onto another screen (ADR-047 Amendment 4 addendum) — that
  screen's id;
- `compositor_get_predicted_eye_positions` — the live `isTracking` and the tracking-state event;
- `compositor_get_segment_metrics` — the per-screen table an IPC client computes per-segment views
  from (§4b). That message carries no target time: the splice samples at "now".

The splice itself (`xrt_viewer_tracking_splice`, `xrt/xrt_viewer_tracking.h`) is shared with the
in-process locate, so both paths produce identical views. A screen whose display tracks, or whose
policy is not EXTERNAL_OK, answers false everywhere and the DP's eyes stand; the **weave** always
keeps the DP's own eyes (ADR-033).

The composed advertisement (§5) is composed in the service's own `xrt_system_compositor_info` and
head rendering modes, which is exactly what `system_compositor_get_info` and the shared-memory head
carry to every client — an IPC client sees MANAGED|MANUAL + HAS_TRACKING only because the service
will deliver it.

**Lifetime in the service.** The decision is made when the service creates its system and is
static for that service run (the scan is one-shot per process; the advertisement every client
reads is static per instance). The provider starts on the first IPC locate that needs it and stops
at system teardown, or earlier at the §4a idle stop (hosted out of process or in the service). The service subscribes the tracking class to its policy watch only to say,
once, that a registration / preference change applies at the next service start.

Not covered by the service splice yet: a workspace tile framed from **another presenter's** screen
(`comp_d3d11_service_get_client_workspace_view_frame`, ADR-052 D2) keeps that presenter DP's eyes,
and the `XR_DXR_weave` output eyes of a present-owner stay the DP's (they are weaving eyes).

#### Out-of-process hosting: `displayxr-tracking-host` and the viewer pose page (ADR-054 N8)

The provider's code runs in **its own small process**, so a provider crash takes down only that
process, and one camera open serves the whole desktop. The ABI is unchanged: the provider is
still started with an `xrt_tracking_sink` and pushes samples from its own thread — in the host the
sink is the page writer.

**The page** (`util/u_viewer_pose_page.h`, pure C, no OS calls; `os/os_shm.h` maps it). One 8 KiB
named shared-memory section per user desktop: Windows `Local\DisplayXR-ViewerPose-v1` (the
session namespace), POSIX `/dxr-vpose-<uid>`. The service creates it; `DXR_VIEWER_POSE_PAGE` in a
process's environment names another one (tests, dev boxes) and `none` disables it there.

| Offset | Block | Written by |
|---|---|---|
| 0 | geometry: magic `DVPP`, version 1, header / slot / sample sizes, ring size 16, owner pid + creation time | the owner, once (magic last) |
| 64 | `write_count` (samples published), `heartbeat_ns` | the producer |
| 128 | owner status (seqlock): supervisor state, restarts, generation, host pid, provider id | the service |
| 320 | producer status (seqlock): pid, generation, `get_status()`, `describe()` (tracks, source, camera key) | the host |
| 768 | `demand_ns`: the last time a reader needed a viewer | any reader |
| 1024 | 16 slots of `{seq, struct xrt_tracking_viewer_sample}` | the producer |

Each slot is a seqlock: sample number `k` has `seq = 2k + 2` once written, `2k + 1` while being
written; `write_count` is published after the slot. A reader keeps its own cursor, copies every
sample published since its last read, re-checks `seq` after the copy (torn → retried, lapped →
dropped and counted) and pushes the samples into its own `u_eye_history` ring — then samples it at
the target time with the unchanged rules (§1). A restarted host continues the count, so readers'
cursors stay valid. The producer is untrusted: the reader validates the geometry once and bounds
every index; page strings are re-terminated. A sample's `struct_size` is the page's (an older,
shorter sample is zero-extended), so an appended ABI field rides the page without a version bump.

**Security.** Windows: the creator sets an explicit DACL — SYSTEM, Administrators and the creating
user's SID, full access; nobody else — plus a Medium mandatory label (no-write-up), so a
non-elevated app of the same user can open a page a Medium-IL (or elevated) service created.
POSIX: mode 0600. Readers map it read-write only for the one `demand_ns` word; same-user code is
trusted with the page as it is with the IPC socket.

**Liveness = tracking.** A reader treats the page as live while the owner's pid is alive and the
producer's heartbeat (every 100 ms) is younger than 1.5 s with its pid alive (`os_process_is_alive`,
checked at most every 250 ms). Not live → the answer is the last known viewer with
`is_tracking = false` (the existing contract); no sample for over 500 ms reads the same through the
ring's stale rule. A reader whose service went away re-opens the page by name at most once a
second (a restarted service makes a new one).

**The host** (`src/xrt/targets/tracking_host/`, one binary for every provider):

```
displayxr-tracking-host --probe --page <name> --parent <pid> [--trust-enforce 0|1]
displayxr-tracking-host --serve --provider <id> --page <name> --parent <pid> --generation <n>
                        --channel <token> [--geometry w,h,x,y,z] [--trust-enforce 0|1]
```

Both modes run the tracking class scan through the shared loader exactly as an in-process runtime
does — path guard, the **ADR-054 N4b provenance gate**, the ABI gate, `probe()` — so the service
never loads a provider binary. `--probe` writes the rank-0 provider's id and `describe()` into the
producer block and exits 0 (10 = none usable); the service runs it once at system creation (≤ 5 s)
and composes the advertisement from it (§5). `--serve` starts the named provider with the page
sink, publishes its status + heartbeat every 100 ms, and stops the provider and exits 0 on the
service's stop byte or when its control channel closes. It refuses to run elevated (exit 13;
`DXR_TRACKING_HOST_ALLOW_ELEVATED=1` for elevated CI). Parent death: Windows job object
(`KILL_ON_JOB_CLOSE`), Linux `PR_SET_PDEATHSIG`, macOS kqueue `NOTE_EXIT` — plus the channel.
Exit codes (`target_viewer_host.h`): 0 orderly, 2 usage, 10 no provider, 11 start failed, 12 page,
13 elevated, 14 channel. Logs: Windows `%LOCALAPPDATA%\DisplayXR\DisplayXR_tracking-host.<pid>_<ts>.log`;
macOS `~/Library/Logs/DisplayXR/DisplayXR_tracking-host.log`; Linux
`$XDG_STATE_HOME/displayxr/DisplayXR_tracking-host.log` (appended across restarts).

**Supervision** (`targets/common/target_viewer_host.c`; the pure state machine is pinned by
`tests/tests_viewer_pose_page.cpp`). The service spawns the host **on demand** — the first viewer
request of an IPC client, or a reader's `demand_ns` on the page — never at load (the camera opens
only when somebody needs a viewer). Demand is renewed, not latched: the service re-asserts its own
at most once a second while it asks for viewers, and a reader's `demand_ns` counts while it is
younger than 5 s. **Idle stop:** once neither has been fresh for 10 s (about 15 s after the last
viewer request — the last app closed, an in-process app stopped asking) the host is stopped in
order, so a webcam provider frees the camera; the next demand spawns it again (owner state
`idle` meanwhile). Time the machine spent asleep counts neither as idle time nor as heartbeat
silence. A locate that chains `XrViewLocateFixedViewerDXR` (`XR_DXR_display_info` v25 — video
and other viewer-independent content) is not a viewer request: in-process it never asks the
arbitration, and an IPC client's hint reaches the service, which then asks nothing on its
behalf. Such an app alone never starts the provider. One supervisor thread,
one 100 ms tick: reap, the producer's hello (its pid + generation in the producer block), a
heartbeat watchdog (3 s silent → killed, counted as a crash; after a suspend the host first gets
3 s to beat). Restart after an abnormal exit with a
backoff of 0.5 s doubling to 30 s (reset after 60 s running); 5 abnormal exits within 2 min →
FAILED, retried after 10 min; exit 10 / 2 / 13 → FAILED at once (a respawn would say the same).
One WARN per spawn, exit, restart and idle stop — never per frame. Orderly stop (idle stop and
teardown): the stop byte, 3 s grace, then terminate; an idle stop that had to be killed is not a
crash.

**Fallbacks.** No host binary beside the service (`DXR_TRACKING_HOST_EXE` names another, `none`
forces this) → the provider runs **in the service** and its sink still writes the page, so
in-process apps beside it still share it (a 100 ms thread there beats the heartbeat and answers
readers' demand); `status` says `hosting: "service"`. The same idle stop applies there: the
service's own viewer requests and fresh reader demand renew it, and after 10 s without either
(time asleep not counted) the thread calls the provider's `stop()` and the page's owner state goes
back to idle, with one WARN; the next request calls `start()` again. No page (creation failed, Android) → the
pre-page behaviour: service and in-process apps host their own. No service → in-process load.

### 4b. Per screen: read the segment DP of THAT screen

The arbitration is a per-screen question and its inputs are per-screen: *whether the display on
this screen tracks* and *its viewer policy* are read from **the display processor bound to that
screen** — the plug-in that won the monitor in the DP registry (`owning_iface` /
`owning_instance`, the plug-in a segment DP is created from, which `dp use --screen` decides), its
`get_viewer_policy(inst, <that monitor's descriptor>)`, and the screen info's
`supported_eye_tracking_modes` (`get_display_info_for_monitor`). Two different vendors' displays on
one desk (one tracking, one not) get two different answers.

`target_viewer_arbitrate_screens` (pure, `tests/tests_viewer_arbitration.cpp` `[per_screen]`)
applies §4 to every screen with the one provider:

- a provider serves **every** EXTERNAL_OK screen that has no tracking DP;
- a tracking DP (or an OWN display) keeps its own screen — the provider is in **standby** there;
- FIXED screens stay nominal; a plain monitor (no DP) is nominal ("no display processor on this
  screen").

**Display space of a non-primary screen.** A provider reports in the display space of the screen
it is calibrated to — the **primary** screen: the host's `get_display_geometry` describes the
active panel, and the camera-pose calibration (§6) is keyed by screen. Another screen receives the
sample **translated** by the offset of the primary's centre in that screen's display space
(`target_viewer_map_offset`): the vector between the two centres in desktop pixels, each screen's
part of it read at that screen's own pixel pitch (`width_m / desktop_width`; a screen without a
physical size borrows the other's), z unchanged. This is the workspace's one-layout model
(ADR-052 D2, the same assumption `comp_ws_map_pose` makes): **exact for coplanar screens that abut
the way the OS desktop says they do**, an approximation for angled or spaced screens. A screen that
cannot be mapped (an empty desktop rect, no pitch anywhere) stays nominal with the reason "no
desktop geometry to map the provider's samples onto this screen". The sample's `screen_hint` stays
0 (= the calibrated screen); a provider that serves several screens natively is a follow-up.

**When it is evaluated.** The primary screen's decision is the one made at system creation (§3,
static per instance; it is the one the advertisement is composed from). Every other screen is
re-evaluated each time the runtime **publishes a display topology** — system creation, a display
hotplug sweep (ADR-047 Amendment 8), the service's display re-probe — in
`target_instance.c::publish_screens_locked`, with one WARN per screen whose answer changed. The
lazy scan runs then only if some screen can take a provider.

**Where it is used.** `xrt_viewer_tracking::get_source / get_eyes_at` take a screen id
(`XRT_VIEWER_SCREEN_PRIMARY` = 0, or a monitor id). In-process, a locate split across screens
(`oxr_session_locate_views`, the segment table) splices each segment's eyes by its `screen_id`;
over IPC the service splices the segment table it sends (§4a). The per-screen
`xrEnumerateDisplaysDXR` capabilities stay what each screen's DP reports (only the session's
advertisement is composed) — see §10.

**Status.** `displayxr-cli status --json` reports, per screen, `eye_tracking.viewer_source`
(`dp` / `provider:<id>` / `nominal`), `viewer_reason`, and **`viewer_provider`** — what the
provider is doing for that screen:

| `viewer_provider` | Meaning |
|---|---|
| `serving` | the views follow it and it produces fresh samples |
| `idle` | chosen, not started yet (it starts on the first viewer request) |
| `paused` | chosen and started, but its source is gone (`get_status` NO_SOURCE) or its samples are stale: the views hold the last known viewer, `isTracking` false |
| `standby` | enabled but **outranked**: the display tracks (or owns) the viewer on this screen |
| `no_source` | the screen would take one (EXTERNAL_OK, no tracker) but no provider is usable |
| `none` | no provider involved (FIXED, no DP, nothing enabled) |

"standby" is never "paused": the first is a display that tracks, the second a provider that lost
its source. `off` (ADR-066 Part B, §4c): a provider could serve, the screen's viewer-tracking
setting keeps it off.

### 4c. The per-screen viewer-tracking setting (ADR-066 Part B)

Step 2 of §4 is **gated per screen** by a setting the user owns: `off` / `3d` / `always`, or no
value (`default`). It is a runtime setting, not a display-processor option.

| Setting | Step 2 on this screen |
|---|---|
| `off` | never: no provider, and no viewer request is made for it, so the camera stays closed |
| `3d` | the provider drives the views only while the session is in the **3D slot**; in the 2D slot the views keep the display processor's answer and no viewer is requested |
| `always` | 2D and 3D: head-coupled look-around in 2D too |
| no value (`default`) | **off**, unless the provider opts in by itself (`SERVE_BY_DEFAULT`, sim-tracking's legacy `ENABLE=1`, or any provider without the availability slot): then `always`, what a provider did before the setting existed |

**"Same as 2D" is the 2D slot for viewer tracking** (decided 2026-11-24, ADR-066 decision note).
The principle: unless the user turns on a 3D feature, the screen looks the same as 2D. A
passthrough 3D entry in slot 1 (`XRT_RENDERING_MODE_FLAG_3D_PASSTHROUGH`, sim-display's default
"Same as 2D") is one full-resolution view at scale 1x1, untracked, exactly like mode 0, so viewer
tracking treats it as 2D: a screen set to `3d` does not track while its 3D mode is Same as 2D (no
viewer is requested, the camera stays closed, its per-entry tracked flag is clear), and only an
explicit `always` tracks there. Pinned by `tests_viewer_tracking_per_screen` ("'Same as 2D' counts
as 2D for viewer tracking").

Steps 1 and 3 are unchanged: a display that tracks the viewer itself (or owns it, or is FIXED) is
never routed to a provider whatever its setting, and the setting is **not offered** there. A
tracking display's camera never drives another screen's views: each screen's views come from its
own DP's eyes, or from the provider, or nominal (§4b) — the per-screen table is the only path, in
process (`oxr_session_locate_views`, per segment and for the whole-window locate on the window's
screen, #2757) and over IPC (the service splices each segment by its `screen_id`).

**Stores** (the same keys and chain as `dp use --screen`, `util/u_setting.h`):

1. environment `DXR_VIEWER_TRACKING_PER_SCREEN="<key>=<off|3d|always>;..."` (always wins);
2. per-user settings file, object `viewer_tracking_per_screen: { "<key>": "off" | "3d" | "always" }`;
3. machine (Windows, admin): `HKLM\Software\DisplayXR\ViewerTracking\Screens`, one REG_SZ per key.

`on` is read as `3d`; an unknown value is no value. The key is the screen's stable key (as
`dp list` / `tracking list` print it); a value stored under a screen's legacy EDID key still applies.

**Availability** (B2). The setting is offered on a screen only when that screen does not track,
is EXTERNAL_OK, and the rank-0 provider is **available**. The provider says so through
`get_availability` (§2), which enumerates and never opens a camera; with no provider resident the
runtime says why: `no viewer-tracking provider installed` / `… enabled` / `… failed to load`, or
the first declining provider's own reason (`no face estimator in this build`, `no camera`, `the
viewer-tracking provider is not licensed`). The default Linux build compiles the stub estimator,
so there sim-tracking's webcam source reads `unavailable: no face estimator in this build`. In the
service the host's `--probe` carries the answer on the pose page (producer block, offsets 688–760,
formerly zero), also on its no-provider exit, so the service never loads the provider to say why.

**Camera ↔ screen association** is ADR-066 open question 7 and is not decided here: an available
provider is offered on every EXTERNAL_OK screen without a tracker, and its samples are mapped from
the primary's display space as in §4b.

**When it applies.**
- *Service (IPC clients):* `tracking set --screen` writes the store and asks the running service
  for a display re-probe over DIAG (as `dp use --screen` does). The re-probe reloads the stores and
  `target_viewer_tracking_settings_changed` re-runs the per-screen arbitration on the published
  table (cheap when the stores did not move), so running clients' views follow **within a frame**;
  the status snapshot follows within its 2 s floor.
- *In-process app with no service:* it reads the setting when its system is created — the next
  launch.
- *The composed advertisement* (§5) is still static per instance: the primary screen's setting is
  applied when the first screen table is published at system creation (before any session reads
  the system, `target_viewer_tracking_recompose`), and a later change moves only the views. An app
  told "no tracking" can therefore receive tracked views after a toggle, and one told "tracking" sees
  `isTracking` false after `off`. No `XrEventDataEyeTrackingStateChangedDXR` is invented for the
  toggle itself (ADR-066 open question 6).

**The camera closes again** when a `3d` screen's session goes back to 2D, or a screen is turned
`off`, and nothing else asks for a viewer: no viewer request is made any more, so the service's
host stops on its idle stop (§4a, ~15 s), and an in-process runtime that loaded the provider
(LOCAL) now stops it the same way — after the host's idle-stop time (10 s) without a request,
checked on the locate path's own calls. The debounce keeps a quick 2D/3D flip from cycling the
camera.

**The seam for the rendering-mode code** (C1 owns the slot tables): `target_viewer_tracking_tracked_modes(screen,
&out)` — also `xrt_viewer_tracking::get_tracked_modes` on `xrt_system_devices::viewer_tracking` —
answers `{provider, tracked_2d, tracked_3d}` for a screen; `provider` false means "no provider
here, keep the display's own per-mode flags". The composed advertisement marks HAS_TRACKING on the
3D modes when the provider drives them, and on the 2D mode only for an explicit `always`.

**Status.** Each screen row of `status --json` (and `tracking list --json` `screens[]`) carries
`viewer_tracking`:

```json
"viewer_tracking": {
  "setting": "3d", "setting_source": "user", "effective": "3d",
  "tracked": { "2d": false, "3d": true },
  "current_mode": "3d", "active": true,
  "provider": "sim-tracking",
  "available": true, "reason": null, "detail": "webcam 'Integrated Camera'"
}
```

`setting` is what is stored (`default` = no value), `effective` what it resolved to, `tracked` per
slot, `current_mode` / `active` the state in the screen's current mode (null without a session on
it), `reason` why it is not offered (null when it is), `detail` what the provider tracks from.
`null` for the whole object where the snapshot's builder did not evaluate it.
### 4d. Prediction past the newest sample

A camera's samples are always older than the frame they are used for, so a view's target time is
nearly always past the newest one. The trunk then predicts (`u_eye_history_get_fit`), in the process
that computes the views, from the samples alone: the same samples and target give the same answer in
every process, however often it is asked.

- **Speed** is the slope of a least-squares line over the newest samples, by *capture* time, per
  axis: 110 ms for x and y (at least 3 samples), 220 ms for depth (at least 4), at most 14 samples.
  The window restarts at a tracking loss, a layout change, or a gap over 150 ms. After a restart the
  first sample is held and the second counts half. A slope that the newest motion contradicts, since
  the head just stopped or turned, is cut back to it.
- **Position** is the newest sample plus that speed, applied to the midpoint of the eyes. The eye
  separation is the newest sample's, unchanged.
- **Reach.** The motion is carried in full for 40 ms, levels off below 70 ms, and from 150 ms returns
  to the newest sample, which it reaches at 500 ms, when the answer turns "not tracking". Speed is
  limited to 1.5 m/s and the distance to 60 mm. The answer is continuous in the target time.
- **The price.** On a still or slowly moving head this is steadier than a speed from two samples; on
  a fast oscillation (about 1 Hz and up at 15 or 30 samples per second) and just after a stop or a
  reversal it is somewhat further off. `tests_u_eye_history "[report]"` prints both, case by case.

**What a provider should send.** Each sample is a *measurement* at its capture time. A provider that
already predicts must stamp the sample with the time it predicted *for*, or the runtime predicts
again on top.

**Kill switch.** `DXR_VIEWER_PREDICT_FIT=0` restores the velocity of the newest two samples, carried
at most 50 ms. It is a persisted setting (`displayxr-cli perf set DXR_VIEWER_PREDICT_FIT 0`, next
launch), because the app reads it in-process and the service reads it for IPC clients.

A display processor's own eyes are never predicted by this: its answers are already predicted, and
the compositors read their ring without extrapolation (`u_eye_history_get_clamped`). sim_display's
deprecated webcam alias keeps the two-sample prediction.

## 5. The composed `XR_DXR_display_info` advertisement

The display plug-in reports only what **it** does; `sim_display` stays honest (0 modes, no
`HAS_TRACKING`) unless its own dev toggles are on. The runtime composes what the app sees:

```
advertised(screen) = DP tracks
                     OR (DP viewer policy == EXTERNAL_OK
                         AND an enabled provider has a usable source at system creation)
```

When the composed answer comes from a provider the runtime reports
`supportedModes = MANAGED | MANUAL`, `defaultMode = MANAGED`, and sets
`XRT_RENDERING_MODE_FLAG_HAS_TRACKING` on the display's 3D modes (`hardware_display_3d` or
`view_count > 1`) — which is what `isTracking` is gated on. Static per instance. **Live state**
rides `XrViewEyeTrackingStateDXR::isTracking` and `XrEventDataEyeTrackingStateChangedDXR`: no face,
camera unplugged, provider stopped or samples older than 500 ms → `is_tracking` false.

The service composes it too, in its own system compositor info, because it hosts the provider and
splices its eyes into every IPC client's views (§4a) — an IPC client is told about tracking only
because the service delivers it. The composed answer is the **primary** screen's; the per-screen
`xrEnumerateDisplaysDXR` capabilities stay each screen's DP's own (§10).

## 6. Camera-space samples and camera pose calibration

A camera-based provider MAY report, beside the display-space sample, what it measured in its
**camera** frame — `sample.camera` with `XRT_TRACKING_SAMPLE_CAMERA_VALID`:

| Field | |
|---|---|
| `camera_key` | Stable key of the camera (USB `"vvvv:pppp"`, OS device id, or a provider-chosen name) |
| `left_dir[3]`, `right_dir[3]` | Unit direction from the optical centre to each eye point (the landmarker's accurate part) |
| `left_distance_m`, `right_distance_m` | Estimated distance along it (iris-size depth, ±5–10 %) |

Same `capture_ns` as the display-space sample. Camera frame: origin at the optical centre, +X right
as the user sees it (un-mirrored), +Y up, +Z out of the lens toward the viewer. `describe()` sets
`XRT_TRACKING_TRACKS_CAMERA_SPACE` when it fills the block. Its one consumer is the camera pose
calibration below. Any provider that reports camera-space samples gets calibration for free: the
method and the solver belong to the class, not to a provider.

### Camera pose calibration

Design: `displayxr-tracking-open` `docs/design.md` §10 (mirror alignment). Solver:
`src/xrt/auxiliary/math/m_mirror_calib.{h,c}` (pure C11, `tests/tests_mirror_calib.cpp`).

**Method.** The display's front surface is a weak mirror: an eye that sees a dot overlap its own
reflection is on the display normal through that dot (closed-eye variant: the *midpoint* of the
two eyes is). Each such alignment pins the aligned eye point's display-space `(x, y)` to the dot's
known position `D_i` — pixel offset × pixel pitch from the display's reported metres — with no
depth.

**Model.** Camera pose `(R, T)`: display point = `T + R · camera point`. Sample `i` has the eye
point's camera-space unit direction `u_i`, its estimated distance `s̃_i`, and an unknown true
distance `s_i`:

```
xy( T + s_i · R · u_i ) = D_i          (two equations, one new unknown per sample)
```

For a given pose each `s_i` is eliminated in closed form (the 1-D least-squares foot,
`s_i = a·(D_i − T_xy) / |a|²` with `a = xy(R u_i)`), so the iteration runs over the pose
parameters only. The residual is the in-plane distance between the fitted eye point and its dot.

| Mode | Unknowns | Minimum | Solve |
|---|---|---|---|
| `a` | `R = I`: `T_x, T_y` | 2 samples at 2 distinct dots | closed form: each sample is a line through `D_i` along `xy(u_i)`; `T` is their least-squares meet |
| `b` | + pitch (`R = Rx(θ)`) | 3 samples; two head distances to condition θ | Levenberg–Marquardt from (a) |
| `c` | full `R` (rotation vector) + `T_x, T_y`, optional focal scale `k` | 7 samples at 3 distinct dots, at two head distances (the Dashboard: a near and a far pass, sized from the geometry) | LM from (b) |

`k` = the camera's true focal length / the one its directions were computed with; the corrected
direction is `normalize(u_x, u_y, k·u_z)`. The reported angles follow
`R = Rz(roll)·Ry(yaw)·Rx(pitch)` (positive pitch = optical axis tilted down); the quaternion is
authoritative.

**Observability.**
- **`T_z` never enters the `x, y` equations, in any mode** — not only under `R = I`. The solver
  reports the assumed value (`--tz-mm`, default 0 = on the glass plane), which biases the viewer
  distance one-for-one by a few millimetres. Pinned by a test: data generated with `T_z = 25 mm`
  fits exactly at any assumed `T_z`.
- **One dot is degenerate** (scale ambiguity: the dot baseline is what fixes the scale). The
  solver refuses — `status: "degenerate"` with a reason — when the samples cover fewer distinct
  dots (≥ 10 mm apart) than the mode needs, when the in-plane rays are parallel, or when the
  column-scaled normal matrix at the solution is rank deficient. Above condition 10⁶ it still
  solves but flags `ill_conditioned`.
- **A fit that puts an eye point behind the camera is refused** (`behind_camera`): typically a
  wrong model (mode `a` on a strongly pitched camera) or a mirrored camera frame.
- **Accuracy is geometry-limited.** With a top-bezel camera the centre / top / bottom dots lie on
  one line through the camera, so `T_y` comes from where the left and right rays cross it. With
  0.2° direction noise and 2 mm alignment noise, five samples in mode `a` land at a median 2.3 mm
  (p95 ≈ 6 mm) over random bezel poses; ten samples, median 1.8 mm. The procedure's live check
  (and arrow-key nudge) closes the tail; rejection (`--reject-mm`, the procedure's 5 mm) drops a
  sample captured before the head settled.
- **Iris scale.** `iris_scale = median(s_i / s̃_i)` over the used samples: the user's own iris
  size against the landmarker's model, which removes the largest depth error. It is a property of
  the **user**, not of the camera: `--depth-scale` commits it as the one per-user viewer iris
  scale (below), which every face-based provider multiplies its iris-size depth by.

- **Two head distances, or a rotation reads as a translation.** The fit uses only the directions
  (every `s_i` is free), so at one head distance a small camera yaw — or a principal point off the
  image centre — is indistinguishable from a sideways offset of `T`, and a pitch from a vertical
  one. Mode `b` has no yaw at all: a 4° yaw on a laptop's centred camera lands as a `T_x` of
  tens of millimetres with a small RMS, and a pitch / `T_y` / depth-scale trade-off at one distance
  makes the live-check dot drift as the head moves back. With the same dots aligned leaning in
  (~35 cm) and sitting back (~65 cm), mode `c` is well conditioned: in simulation (0.2° direction,
  2 mm alignment noise) a median 7 mm of `T` error and 0.2° of yaw, against a refusal (rank
  deficient) noise-free at one distance. The **focal scale is not solved** in that layout: with five
  dots it trades off against the rotation (half the noisy fits flag `ill_conditioned`).

**Dashboard.** Components → Tracking providers → **Calibrate camera…** on a provider-served screen
opens the calibration window (`src/dashboard/README.md` § *Camera calibration window*): full screen on
that screen, two passes of targets — a **near pass** (about 40 cm) and a **far pass** (about 70 cm,
at least 1.75× the near distance).

- **Layout from the geometry** (`CalibLayout`). The eye midpoint sits on the normal through the
  dot, so a dot is only usable where the face stays inside the camera's view at that distance. Ideal
  targets: near — the five central dots (centre; left, right, top, bottom at a 30 % inset); far — a
  3 × 3 grid at a 12 % inset, whose wider lever is what pins roll and yaw. Each is checked from the
  **prior pose** — the watch `hello`'s `camera_pose` (the camera's current answer: user calibration,
  placement hint or the default prior `T = (0, H/2 + 8 mm, 0)`, `R = I`) — against the camera's
  view: no provider reports a field of view yet, so a conservative **60° horizontal at 16:9**
  (18° half-height). "In view" means the eye midpoint and the face around it — 70 mm up to the
  forehead, 70 mm down to the mouth, 75 mm to each side — inside the view less a **2° margin**. (The
  chin is not required: a laptop camera tracked a near-pass eye midpoint 19° below its axis at
  42 cm, with the chin ~31° below, and with the chin required no target on a laptop screen fits at
  40 cm under the conservative view.) A dot that does not fit moves toward the camera's axis —
  vertically first, so it keeps its sideways lever; dots that end within 15 mm of another in their
  pass are dropped; a pass where nothing fits moves back in 5 cm steps. On a laptop (0.30 × 0.20 m,
  camera 106 mm above centre) that gives a near pass of three dots at +61 mm (centre, left, right;
  top and bottom merge into them) and the far grid with its bottom row moved up to −25 mm: 12
  targets. The layout and every adjustment go to `dashboard.log`.
- **Live guard.** While aligning, a sample without a face lock, or whose measured face (the same
  box, around the camera-space eye midpoint, at the view's edge with no margin) leaves the assumed
  view, shows "move so your face stays in the camera's view" and holds the capture until it clears.
  The view is an assumption, so a second Space captures anyway.
- **Distance check.** Before solving, the far pass's mean estimated eye distance must be ≥ 1.5× the
  near pass's (the iris estimate's per-user scale cancels in the ratio; a provider without distance
  estimates skips the check), else the far pass is retaken.
- **Solve** with mode `c` (no `--focal`) and `--reject-mm 5`; only if that is refused as
  `degenerate` does it re-solve with mode `b` and say so on the result. Then retake of the flagged
  samples, the live-check dot (computed client-side from the camera block through the solved pose
  and iris scale) checked near **and** far, with 1 mm arrow-key nudges, then `apply`. The last
  solve's input is kept (overwritten each time) at
  `<LocalApplicationData>/DisplayXR/calibration-last-solve.json` beside `dashboard.log`, which
  records each solve's pose (T, pitch / yaw / roll, focal and iris scale, RMS, mode, sample count) —
  so a run can be re-solved with `calibrate solve --in` afterwards.
- **What the layout buys** (simulation, the live laptop pose T (4.2, 98.1) mm, roll −2.1°; 0.2°
  direction and 2 mm alignment noise; median over 300 seeds): the 5 + 5 layout at 40 / 70 cm,
  |ΔT| 6.9 mm, pitch 0.55°, yaw 0.19°, **roll 1.00°**; the clamped 3 + 3 × 3 layout, |ΔT| 5.6 mm,
  pitch 0.27°, yaw 0.33°, **roll 0.44°**. With one sample 15 mm off its normal, fits more than
  15 mm out (or refused) drop from 90 to 39 of 300. The near pass being a single row is its cost:
  an outlier there is harder to reject than one in the far grid.

**CLI** (the Dashboard drives these; it links no runtime code, ADR-051 D4):

```
displayxr-cli tracking calibrate --screen <key> --watch --json [--provider <id>] [--count N] [--interval-ms N]
displayxr-cli tracking calibrate solve --in <file|-> [--mode a|b|c] [--eye mid|left|right] [--focal]
                                       [--reject-mm X] [--tz-mm X] [--json]
displayxr-cli tracking calibrate apply --screen <key> --camera <key> --pose tx,ty,tz,qx,qy,qz,qw
                                       [--provider <id>] [--depth-scale X] [--focal-scale X] [--slot N] [--machine] [--json]
```

- **Watch** hosts the provider headlessly in-process (the `selftest` path: discovery, display
  info, the arbitration; the provider is started with a CLI-owned sink), and prints NDJSON: one
  `hello` line, then one `sample` line per pushed sample (latest-wins; `--interval-ms` throttles).
  It stops on Ctrl-C, on EOF of a *piped* stdin (the Dashboard closing its end), or after
  `--count` samples; without `--watch`, after one. Exit 3 with an `error` line when no provider is
  resident (`no_provider`), it fails to start (`start_failed`), or it pushes nothing in 5 s
  (`no_samples`). Reading the service's provider instead is a follow-up (§10 item 5).

```json
{"type":"hello","screen":"<key>","provider":"sim-tracking","source":"scripted sweep (simulated webcam)",
 "camera_key":"sim-tracking:webcam0","tracks_camera_space":true,"viewer_source":"provider:sim-tracking",
 "viewer_reason":"","display":{"width_m":0.60,"height_m":0.34,"pixel_width":3840,"pixel_height":2160},
 "camera_pose":{"t_m":[0,0.178,0],"q":[0,0,0,1],"source":"default-prior"},"note":"..."}
{"type":"sample","seq":12,"capture_ns":270407621817000,"tracking":true,"confidence":1,
 "display":{"left_eye":[x,y,z],"right_eye":[x,y,z]},
 "camera":{"key":"sim-tracking:webcam0","left_dir":[x,y,z],"left_distance_m":0.60,"right_dir":[x,y,z],"right_distance_m":0.60}}
{"type":"error","error":"no_provider","reason":"..."}
```

  `camera` is `null` on a sample without the camera-space block; `display` in `hello` is `null`
  when the display info could not be read. `hello.camera_pose` is the camera's current pose answer
  for (`camera_key`, `--screen`) — what the runtime would hand the provider: display-declared >
  user calibration > placement hint > default prior, `source` naming which — and the Dashboard's
  layout prior; `null` when no camera key or no panel size.
- **Solve** input: an array of pairs, or `{"mode","eye","camera_key","screen","samples":[...]}`
  (flags override the file). A pair is `{"dot_m":[x,y], "sample": <a watch sample line>}` (the
  Dashboard records the line it captured on Space), or `"sample": <its camera object>`, or an
  already-chosen eye point `{"dot_m":[x,y], "dir":[x,y,z], "distance_m": d}`. `eye` picks the
  aligned point from the per-eye block (default `mid`, the closed-eye variant). Output (exit 0 ok,
  2 refused, 1 bad input):

```json
{"ok":true,"status":"ok","reason":"","mode":"b","eye":"mid","camera_key":"sim-tracking:webcam0","screen":"<key>",
 "pose":{"t_m":[0.035,0.183,0],"q":[0.0785,0,0,0.9969],"pitch_deg":9.0,"yaw_deg":0,"roll_deg":0,"focal_scale":1,
         "tz_observable":false},
 "setting":"0.035000,0.183000,0.000000,0.078459,0.000000,0.000000,0.996917",
 "rms_mm":0.0,"max_mm":0.0,"iris_scale":1.0,"params":3,"rank":3,"condition":115.4,"ill_conditioned":false,
 "iterations":7,"sample_count":10,"used_count":10,"distinct_dots":5,
 "samples":[{"index":0,"dot_m":[0,0],"residual_mm":0.0,"distance_m":0.534,"estimated_distance_m":0.534,"rejected":false}]}
```

  On refusal `ok` is false, `status` is `invalid_input` / `too_few_samples` / `degenerate` /
  `behind_camera`, `pose` is `null`, `samples` is empty and `reason` says why.
- **Apply** writes the **camera calibration store** (below): one `user-calibration` record for
  (`--camera`, `--screen`), replacing the previous one; `--machine` writes the machine layer
  (HKLM / root). `--rms-mm`, `--samples`, `--mode` record the solve's quality (the Dashboard passes
  them; the "calibrated (rms 2.1 mm)" label reads them). `--focal-scale` is stored with the pose;
  `--depth-scale` writes the per-user viewer iris scale. `--provider` and `--slot` (the #2303
  shape, which the Dashboard still sends) are **accepted and ignored** with a one-line `note` on
  stderr and in the JSON. Output:

```json
{"ok":true,"camera":"sim-tracking:webcam0","screen":"<key>","source":"user-calibration","layer":"user",
 "store":"/home/me/.config/displayxr/camera-calibration.json","t_m":[0.035,0.183,0],"q":[0.0785,0,0,0.9969],
 "focal_scale":1,"rms_mm":2.1,"sample_count":10,"solver_mode":"b","timestamp_unix":1792754595,
 "viewer_iris_scale":0.926,"provider":"sim-tracking","note":"--provider / --slot ignored: ..."}
```

  On failure `ok` is false, `failed` is `camera_pose` or `iris_scale`, and `reason` says why
  (`denied: the machine layer needs an elevated terminal / root`, `store write failed`, ...).

### Mirror pattern calibration

**Status: solver, markers, detector and guide exist; for users there is no capture yet.**
`displayxr-cli tracking calibrate mirror solve --in <file>` solves an **observation file** (format
below) and prints the pose, the intrinsics and every gate; it opens no camera and **stores nothing**
(the store has no intrinsics fields yet). The marker set and detector (`math/m_mirror_marker.h`) and
the guided capture (`math/m_mirror_guide.h`) are plain C without a camera or a window. What runs them
today is a **developer tool** for macOS, `tools/tracking_rig/mirror_capture` (not shipped); the other
source of observation files is the ray-traced simulation `tools/tracking_rig/mirror_sim.py`. There is
no ABI slot. The reflected-eye method above stays the method a user can run, and the fallback for a
user without a mirror.

**Why a second method.** The reflected-eye method uses the face tracker, cannot observe `T_z`, and
yields a pose and one focal scale only. Here the camera sees the **screen itself** in a real
mirror, showing a known pattern: no face, no judgement by eye, and the result is the full camera
pose (6 DoF, `T_z` included) plus the camera's intrinsics for one stream mode.

**Set-ups.** *Hand mirror* (desktop monitor or laptop): the user holds a flat mirror about 15 cm or
larger, 20 to 35 cm in front of the camera, facing the screen, and tilts it as asked. *Wall mirror*
(laptop): the laptop faces a wall mirror at 30 to 50 cm and the user turns and tilts the laptop.
The screen is in **2D mode** (on a 3D panel: lens off, nothing interlaced) and draws, 1:1 in device
pixels, mid-grey square markers on black, each carrying its own ID, so a view that shows only part
of the screen is still usable. The file below only needs IDs and corners.

#### Markers and detector

A marker is 6 x 6 cells: a bright border one cell wide around 4 x 4 cells of code, on black with at
least one dark cell all round (the quiet zone). The set is DisplayXR's own, 36 codes, generated by
`tools/tracking_rig/gen_mirror_markers.py` into `math/m_mirror_marker_table.h`: any two codes differ
in 4 bits or more in every rotation and in every rotation of the mirror image, and so does each code
from its own other seven orientations. That is what tells a mirror view from a direct one.

The detector takes one 8-bit grey picture and returns, per marker, the ID, four corners in the order
of the observation file (TL, TR, BR, BL **as drawn**, so a mirror view winds the other way), and a
sharpness. Its rules:

- a code must match exactly; nothing is corrected, a doubtful marker is left out;
- a marker seen directly, not in a mirror, is counted and never returned; an ID seen twice is dropped;
- the edges inside the marker must lie where its corners say, otherwise something covers one side
  (the rim of the mirror) and it is dropped;
- memory is allocated once for the largest picture, and the work per picture is bounded: at most 512
  shapes are looked at, and more than that is reported as `truncated`.

It finds markers down to **5 pixels per cell**; the guide asks for 6. On rendered pictures (lens,
glass, blur, noise, camera tone curve) the corners are within 0.04 to 0.1 px RMS at 7 pixels per cell
and more, and 0.15 px at 5.

#### Guided capture

A view is taken by itself when at least 6 markers cover 17 % of the picture's width and height, are
sharp and not washed out, and hold still (under 1.2 px of movement per 1/30 s, at 640 wide) for
0.4 s; the sharpest picture of that time counts. The guide measures the mirror's real tilt and
distance in every picture and asks for the next view that is missing: square on, five tilts of 11
degrees or more near, the same farther back. A tilt nobody manages is passed over and asked again
at the end. 12 views are the aim; when the solver refuses the set, more are asked for, up to 24.

#### Frames

| Frame | Definition |
|---|---|
| Display | As everywhere in this spec: metres, origin at the centre of the active area, +X right, +Y up, +Z out of the glass toward the viewer. A marker corner at display pixel `(px, py)` (x right, y down, `(0, 0)` = the top-left corner of the active area) is at `x = (px − W_px/2) · width_m / W_px`, `y = (H_px/2 − py) · height_m / H_px`, `z = 0`. |
| Camera | As in §6 above: origin at the optical centre, +X right **as the user sees it**, +Y up, +Z out of the lens toward the viewer. `display point = T + R · camera point`. |
| Pixel | The frame **as the sensor delivers it**, never a selfie-mirrored preview (a provider whose stream is mirrored un-mirrors the corners before writing them). `u` right, `v` down, `(0, 0)` = the top-left corner of the top-left pixel (pixel centres at `+0.5`). |
| Mirror `j` | The plane `n_j · p = d_j` in the camera frame, `n_j` the unit normal pointing **from the camera toward the mirror**, `d_j > 0` its distance. |

The camera frame is the usual vision frame (x right in the picture, y down, z forward) turned
180° about z, so a point in front of the camera at `p = (X, Y, Z)` has normalized picture
coordinates `x = −X / Z`, `y = −Y / Z`.

#### Observation model

A display point `X` is `p = Rᵀ (X − T)` in the camera frame. Mirror `j` shows it at

```
p' = (I − 2 n_j n_jᵀ) p + 2 d_j n_j
```

projected by the solver's camera model (`radial2`):

```
x = −p'_x / p'_z,  y = −p'_y / p'_z,  r² = x² + y²,  s = 1 + k1 r² + k2 r⁴
u = cx + fx · x · s,  v = cy + fy · y · s            (fx = fy = f until the data frees them)
```

Residual = detected corner − `(u, v)`, in pixels. The inverse a provider uses for a pixel without
distortion is `dir ∝ (−(u − cx)/fx, −(v − cy)/fy, 1)`.

**Sign invariant (the first test of any implementation).** The map `X → p'` has determinant −1: the
screen is seen mirrored once. Concretely:

- Camera on the top bezel, `R = I`, mirror square on (`n = (0, 0, 1)`): a display point right of
  the camera (+X) lands **left** of `cx` in the raw picture, a point above the camera **above**
  `cy`, and the provider's pixel → direction of that pixel points at `p'`.
- Take a marker's corners in the pattern's order (top-left, top-right, bottom-right, bottom-left as
  drawn; clockwise on the screen). In every **mirror** view their signed area
  `½ Σ (u_i v_{i+1} − u_{i+1} v_i)` is **negative**; in a direct view (the camera looking at the
  screen, or at a print-out) it is positive. A view whose markers decode as direct is not a mirror
  view (a print-out, or a second reflection) and is refused. A detector therefore expects mirrored
  codes on the frame as captured.

**Glass.** A household mirror is silvered on the back of a few millimetres of glass. Each view's
plane is a free unknown, so the constant shift (about thickness / index behind the front surface
near normal incidence) is absorbed; what remains changes with the angle of incidence.
`mirror_sim.py --glass-report` measures that residual on the simulated rig instead of assuming it.
The faint front-surface reflection is below the marker threshold and is not modelled.

#### Unknowns

| Shared by all views | Per view `j` |
|---|---|
| Camera pose `R`, `T` (6) | Mirror plane `n_j`, `d_j` (3) |
| Intrinsics for one stream mode: `f`, `cx`, `cy`, `k1`, `k2` (5); `fx ≠ fy` only if the data asks | |

11 + 3N values; each visible marker gives 8 numbers. Minimum 3 views whose normals are not
parallel; target 8 to 12, with real tilt about both axes and two mirror distances. Unlike the
reflected-eye method **`T_z` is observable**: the tilted mirror planes bring the camera's distance
from the panel plane into the equations. It is still the weakest component and is reported on its
own line (below). A wrong panel size scales `T` and the planes and leaves the intrinsics alone.

**Freeing order.** Pose + planes with the intrinsics fixed (focal length from a planar calibration
of the virtual views, or the provider's field of view) → `f` → `k1` → `cx, cy` → `k2`. Each step is
kept only if the leave-one-view-out error improves, not merely the residual. `cx, cy` stay at the
image centre unless leave-one-out improves clearly **and** their subset spread is under about 1 % of
the image width. `k2` is freed only for a wide lens (above about 80° horizontal) with markers
reaching the picture's corners. Distortion terms are stored only if two runs agree within their
spread; otherwise they are stored as zero and the fit is redone without them.

#### Quality gates

Per view, at capture: at least 6 markers decoded covering at least 15 % of the picture's width or
height; every marker decodes mirrored; sharp, with motion bounded per frame (a hand-held mirror
wobbles: the gate is edge sharpness plus a per-frame motion bound that covers rolling-shutter skew,
taking the sharpest frame of a short window; a still bound over several frames applies to the
wall-mirror set-up only); new information (refused when its normal is within 5° and its distance
within 15 % of a view already taken); no clipped marker whites.

For the set, before a solve is offered: at least 8 views; a measured virtual-screen tilt of 20° or
more in at least 3 views, in two directions that are not opposite (a mirror tilt of θ tilts the
virtual screen by 2θ, so 10° of real mirror tilt; people tilt less than they are asked, so the tilt
is measured, never trusted); two distances, the far one at least 1.4 × the near one.

After the solve, the **gates are computed from the data**:

1. **Leave-one-view-out:** each view predicted from a solve without it, against the in-sample RMS.
2. **Subset spread:** re-solve on view subsets (each view dropped; random halves) and take the
   spread of every component of `T`, of `f` and of the three angles.

The formal covariance (`σ² (JᵀJ)⁻¹`) is **reported, never gated on**: it is known to be optimistic
for this problem, and the simulator reports its ratio to the subset spread. Starting values, to be
tuned on simulated sets (`mirror_sim.py`), at 640 × 480 (scale the pixel values with the image):

| Measure | Reject | Warn |
|---|---|---|
| Reprojection RMS | > 0.6 px | > 0.3 px |
| Leave-one-out RMS / in-sample RMS | > 2 × | > 1.5 × |
| Subset spread of `T_x`, `T_y` | > 3 mm | > 1.5 mm |
| Subset spread of **`T_z`** (own line: several times worse than `T_x`, `T_y`) | > 12 mm | > 6 mm |
| Subset spread of `f` / `f` | > 1.5 % | > 0.7 % |
| Subset spread of any angle | > 0.5° | > 0.25° |
| Views dropped as outliers | more than a quarter | any |
| Correlation of `f` with `T_z`, and of `f` with the mean mirror distance | > 0.98 | > 0.95 |
| Refocus check: focal length of the far views against the near views (one more fit) | > 1.5 % | > 1 % |

A small residual alone never passes. **Reported, never used as inputs:** for a built-in camera, `R`
within 3° of identity, `|T_z|` under 10 mm, `T` within 20 mm of the bezel prior; outside these the
result says "this does not look like a built-in camera — check the panel size" and is still shown.

#### Capture conditions (stated on screen or checked)

- **A glass mirror.** Acrylic is not flat and can give a clean residual with a wrong pose. The file
  records the material; a solver refuses `acrylic`.
- **Focus locked** where the OS allows it (refocusing changes the focal length). On an autofocus
  camera that cannot be locked, a two-distance set is refused, or near and far are solved with two
  `f` values and compared.
- **No automatic framing, digital zoom or electronic stabilisation.** The stream mode is recorded at
  capture and checked again at solve; every view must carry the same mode.
- **Intrinsics belong to one stream mode** (width, height, crop). Prefer the camera's largest mode
  during calibration (at least about 10 px per marker cell at the far distance); converting to
  another mode by a known crop and scale is an explicit, tested path, never implicit.
- **Ruler check.** The reported panel size is often rounded. The result page shows the size one
  marker should have ("one square should measure 30.0 mm") and records what the user measured.

#### Observation file (`displayxr-mirror-observations`, version 1)

One JSON object. Corners only: **no camera frames, ever.** Lengths in metres unless the name says
otherwise. A reader refuses an unknown `format` or `version` and ignores unknown keys.

```json
{"format":"displayxr-mirror-observations","version":1,
 "synthetic":true,"generator":"tools/tracking_rig/mirror_sim.py seed=1",
 "camera_key":"sim:mirror-webcam","screen":"SIM-0000-MIRROR","setup":"hand-mirror",
 "display":{"pixel_width":2560,"pixel_height":1600,"width_m":0.3016,"height_m":0.1885,"size_source":"reported"},
 "stream":{"width":1280,"height":720,"crop":null,"mode":"1280x720","line_ns":30000.0,
           "focus":"locked","auto_framing":"off"},
 "conditions":{"mirror":"glass","ruler_check":{"marker_id":0,"expected_mm":42.4,"measured_mm":null}},
 "pattern":{"cells":6,"markers":[{"id":0,"corners_px":[[140,140],[500,140],[500,500],[140,500]]}]},
 "views":[{"index":0,"capture_ns":1000000000000,"mode":"1280x720",
           "markers":[{"id":0,"corners_px":[[700.1,512.3],[641.9,512.8],[642.4,571.0],[700.6,570.4]]}]}],
 "truth":{"note":"simulation truth; a solver must not read this block"}}
```

(Values made up for illustration.)

| Key | Meaning |
|---|---|
| `synthetic`, `generator` | Optional. `true` + the tool for simulated sets |
| `camera_key`, `screen` | The calibration store's key pair (§6 store below) |
| `setup` | `hand-mirror` or `wall-mirror` (picks the stillness gate) |
| `display` | Panel pixels and metres as used for the pattern; `size_source` `reported` (the display's own answer) or `ruler` (corrected by the user) |
| `stream` | The stream mode the intrinsics belong to: `width`, `height`, `crop` (`[x, y, w, h]` in sensor pixels, or `null`), `mode` (the provider's name for it), `line_ns` (row readout time if known, else `null`), `focus` (`locked` / `fixed` / `auto` / `unknown`), `auto_framing` (`off` / `on` / `unknown`) |
| `conditions` | `mirror` (`glass` / `acrylic` / `unknown`); `ruler_check` `null` or `{marker_id, expected_mm, measured_mm}` (`measured_mm` `null` until the user enters it) |
| `pattern` | `cells` (marker side in cells, border included) and every marker shown: `id` (unique), `corners_px` = 4 corners in **display pixels**, in the order top-left, top-right, bottom-right, bottom-left as drawn (clockwise on the screen; a reader refuses another winding) |
| `views[]` | `index` (unique), `capture_ns` (the provider's capture time, or `null`), `mode` (must equal `stream.mode`), `markers[]` = `{id, corners_px}` with the 4 detected corners in **raw-picture pixels**, in the pattern's corner order (corner `k` of a view is the same physical corner as corner `k` of the pattern) |
| `truth` | Simulation only: the hidden values a scorer compares against. **A solver never reads it** |

The last real run's file would live, overwritten each time, beside the reflected-eye method's at
`<LocalApplicationData>/DisplayXR/calibration-last-mirror.json`, so a run can be re-solved. Files
from real machines stay local; files in this repo's tests are synthetic.

#### The solver as built (`mirror solve`)

`math/m_mirror_pose.{h,c}` (pure C11) and the file reader `util/u_mirror_observations.{h,c}`;
tests in `tests/tests_mirror_pose.cpp` on synthetic sets and on simulator files
(`tests/fixtures/mirror_pose/`).

```
displayxr-cli tracking calibrate mirror solve --in <file | -> [--hfov-deg <deg>] [--no-distortion] [--json]
```

Exit code 0 when every gate passed, 2 when the set or the result was refused, 1 for usage. With
`--json`: `ok`, `status`, `reason`, `gates` (`reject[]`, `warn[]`), and for a passed result `pose`
(`t_m`, `q`, angles), `intrinsics` (`width`, `height`, `crop`, `mode`, `fx`, `fy`, `cx`, `cy`,
`model: "radial2"`, `k`, `sigma`, which values were refined), `pose_sigma`, `rms_px`, `view_count`,
`solver_mode: "m"`, then the evidence: `leave_one_out`, `spread`, `correlation`, `focus_check`,
`built_in_check`, `set`, `ruler_check` and one row per view. A result that was solved and then
rejected is printed under `estimate`, never under the names a store would read.

How it reads the rules above, where they left room:

- **Start.** A homography per view gives a focal length from the planar constraints and each
  view's virtual pose; the mirror normals come from the pairwise rotations between views, then one
  linear solve for `T` and the distances. No pose prior of any kind: a set whose normals do not
  span two directions is refused as degenerate.
- **`fx = fy`.** One focal length; the aspect is not freed.
- **"Improves"** means the leave-one-out error drops by 0.5 %; for `cx, cy`, "clearly" means 10 %.
  A step that was refused is tried again after a later step is kept (a focal length cannot improve
  the prediction while the distortion is still unmodelled).
- **Subset spread** is the larger of the jackknife standard error over the drop-one solves and the
  standard deviation over 12 random halves (fixed seed: the same file gives the same result).
- **Coverage** asks for 15 % of the width **and** of the height. A view that repeats an earlier one
  is left out of the solve; a view is an outlier when a solve without it misses it by more than
  2.5 × the median view and by more than the RMS warn line.
- **Set gates** are measured from a first pose-only fit: tilt is the angle of the virtual screen to
  the display plane; "two distances" compares the second farthest with the second nearest view.
- **Pixel thresholds** scale with `width / 640`. The leave-one-out ratio is taken against a floor
  of 0.05 px so that a noise-free set is not rejected for a ratio of two tiny numbers.
- **Focal length.** A result whose focal length is still the field-of-view guess is rejected; one
  that kept the planar start is flagged.
- **Autofocus.** `focus: "auto"` is refused outright. The refocus check runs on every set that has
  two distances, whatever the file says: it is the only gate that sees a camera that refocused,
  because the common-`f` fit hides that in `T_z` and `f` and leaves the residual clean.
- **Distortion.** "Two runs agree" needs two captures and is not checked here; `--no-distortion`
  is the redo without the radial terms.
- **Not checked from a file:** sharpness, motion, exposure, and "the sharpest frame of a short
  window" belong to the capture.

What the simulator says about it (synthetic rig, lens richer than the model): `T_x`, `T_y`, the
angles and `f` land inside their spread. **`T_z` carries a bias the gates do not see**: a lens
whose principal point is off-centre by less than the data can resolve, or whose `fx` and `fy`
differ slightly, moves `T_z` by more than its subset spread while every view agrees. The `T_z` of a
passed result is therefore good to the `T_z` reject line, not to its reported spread; a later
stage that needs it tighter has to bring more information (more views, a larger tilt, or known
intrinsics), not a tighter threshold.

**Not here yet:** a capture for users (how a provider's camera frames reach the detector, on every
platform), the store and `xrt_camera_pose` fields for intrinsics and their uncertainty (the solver
prints, nothing is written), converting intrinsics to another stream mode, and the timing
measurement for look-around. Each comes with its own change.

### Camera calibration store (runtime-owned, shared by every class)

A camera's pose relative to a screen is a property of the **camera and the screen**, not of a
provider. The runtime owns it (`util/u_camera_calib.h`), keyed by `(camera_key, screen_key)`, per
user with an optional machine-wide layer; the user layer wins for the same key. One calibration,
done once for head tracking, serves **every provider that reads that camera, whatever its class**:
a viewer-tracking provider and a hand-tracking input provider (ADR-034) on the same webcam get the
identical answer (pinned by `tests_camera_calib`).

| | User layer | Machine layer |
|---|---|---|
| Windows | `HKCU\Software\DisplayXR\Cameras\Calibration\<camera>@<screen>` (calibrations), `...\Cameras\Placement\<camera>@<screen>` (placement hints) | same paths under HKLM (elevated writes) |
| Linux | `$XDG_CONFIG_HOME/displayxr/camera-calibration.json`, else `~/.config/monado/camera-calibration.json` | `/etc/displayxr/camera-calibration.json` |
| macOS | same as Linux (the runtime's user config dir, like `camera_consent.json`) | `/Library/Application Support/DisplayXR/camera-calibration.json` |

On Windows each subkey holds REG_SZ values `Camera`, `Screen`, `Timestamp`, and `Pose`
(`"tx,ty,tz,qx,qy,qz,qw"`), `FocalScale`, `RmsMm`, `SampleCount`, `SolverMode` for a calibration,
or `Edge`, `OffsetMm`, `MarginMm` for a placement hint; `\` in a key becomes `#` in the subkey
name, and lookups match the `Camera` / `Screen` values. Writes **create missing directories**
(the first apply on a fresh macOS account used to fail `ok:false`). The POSIX file:

```json
{"version":1,"records":[
 {"camera":"046d:085e","screen":"SAM-7303-H4ZR","source":"user-calibration","t_m":[0.01,0.105,0],
  "q":[0,0,0,1],"focal_scale":1,"rms_mm":2.1,"sample_count":10,"solver_mode":"b","timestamp_unix":1792754595},
 {"camera":"046d:085e","screen":"SAM-7303-H4ZR","source":"placement-hint",
  "placement":{"edge":"bottom","offset_mm":0,"margin_mm":0},"timestamp_unix":1792754595}]}
```

**Iris scale is per user.** One value, apart from every camera record: `viewer.json`
`{"iris_scale":0.926}` beside the user file (Windows `HKCU\Software\DisplayXR\Viewer` `IrisScale`).
Any face-based provider may multiply its iris-size depth by it; the host answer carries it
(`viewer_iris_scale`) so a provider needs one call.

**The answer — never "not found".** Both host ifaces carry `get_camera_pose(host, camera_key,
screen_key, &pose)` (`xrt/xrt_camera_pose.h`; the tracking host iface's former `reserved[0]`, the
input host iface's former `reserved[3]` — ADR-020: size and offsets unchanged, no major bump,
announced by `XRT_TRACKING_PLUGIN_HOST_HAS_GET_CAMERA_POSE` / `XRT_INPUT_PLUGIN_HOST_HAS_GET_CAMERA_POSE`,
NULL on an older runtime). Both point at one runtime function (`target_camera_pose_host_get`).
Precedence, highest first; every answer reports its `source`:

| `source` | When | Pose |
|---|---|---|
| `display-declared` | the display declares its own camera | the declared pose. **Not wired yet**: the planned ADR-043 field (runtime #2296) feeds `target_camera_pose_set_declared_hook`; today only tests install it |
| `user-calibration` | a stored calibration for this camera + screen | the solved pose, `rms_mm`, `sample_count`, `solver_mode`, `focal_scale` |
| `placement-hint` | a stored hint (`camera calibration set-placement`) | from the panel size, `R = I`, `m = 8 mm + margin_mm`: top `(o, H/2 + m, 0)`, bottom `(o, −(H/2 + m), 0)`, left `(−(W/2 + m), o, 0)`, right `(W/2 + m, o, 0)`; `o` = `offset_mm` along the edge (+X right on top / bottom, +Y up on left / right) |
| `default-prior` | nothing stored | the top centre of the bezel, `R = I`, `T = (0, H/2 + 8 mm, 0)` (`XRT_CAMERA_POSE_BEZEL_MARGIN_M`) |

`H` / `W` are the physical panel size from the display geometry the host already publishes
(`get_display_geometry`); with nothing stored and no geometry yet the call returns
`XRT_ERROR_INPUT_HOST_GEOMETRY_NOT_READY`. `screen_key` NULL / `""` means "the screen I serve"
(providers serve the primary screen, §4) and matches a stored record for the camera on any screen,
the newest winning. `generation` (a hash of the answer + the iris scale) moves whenever the
answer changes, so a provider can re-read it on `start()` or a slow timer and re-apply a new
calibration without a restart. A provider applies it as display eye =
`T + R · (iris_scale · s̃ · normalize(u_x, u_y, k·u_z))`.

**CLI** (local, no service):

```
displayxr-cli camera calibration list  [--camera K] [--screen S] [--json]
displayxr-cli camera calibration show  --camera K [--screen S] [--panel-mm WxH] [--json]
displayxr-cli camera calibration set-placement --camera K --screen S --edge top|bottom|left|right
                                       [--offset-mm X] [--margin-mm X] [--machine] [--json]
displayxr-cli camera calibration reset [--camera K] [--screen S] [--source user-calibration|placement-hint]
                                       [--iris] [--machine] [--json]
```

`show` resolves exactly what a provider gets (panel from `--panel-mm`, else the screen's row in the
headless status snapshot). Each record / answer in JSON carries `source`, a display `label` —
`"calibrated (rms 2.1 mm)"`, `"uncalibrated (placed on the bottom edge)"`,
`"uncalibrated (assumed top centre)"`, `"declared by the display"` — `t_m`, `q`, `rms_mm`,
`timestamp_unix` and `age_s`. `status --json` adds `camera_calibrations` (the stored records for that
screen) to every `screens[i]` and a root `camera_calibration` `{store, viewer}`; `info --json` adds the
root `camera_calibration` with every record, so the Dashboard can show "calibrated" on both the
tracking card and the input card.

**Legacy provider settings (one release).** #2303 stored the pose as the provider's own
`CAMERA_POSE_<n>` / `_CAMERA` / `_SCREEN` / `_DEPTH_SCALE` / `_FOCAL_SCALE` settings. `sim_tracking`
still reads them when the host has no calibration or placement hint for the camera — with one WARN
naming the fix (re-run `apply`) — and they are **removed in the next release**.

**Test bed.** `sim_tracking` with `CAMERA=1` simulates a webcam (§8): it measures the scripted eyes
from the hidden `CAMERA_TRUE_POSE` and reports them through the host's `get_camera_pose` answer.
`tests_tracking_calibrate_e2e` loads the real plug-in with a hidden pose (35, 183, 0) mm + 9° pitch,
places the eye midpoint on the normals of five dots at two distances, solves, commits through the
real `displayxr-cli tracking calibrate apply` (with `--provider`, as the Dashboard sends it) into a
fresh, not-yet-existing per-user config dir, and checks that the reported eyes equal the scripted
ones (105 mm off through the default prior, under 0.2 mm after); then that the legacy
`CAMERA_POSE_0` fallback still applies with the store cleared, and that a placement hint moves the
reported eyes by exactly its translation. `tests_camera_calib` covers the store (round trip,
directory creation, user over machine, reset, iris scale), the prior for two panel sizes, the hint
geometry per edge, the full precedence, and the input and tracking host ifaces answering
identically. `tracking_calibrate_cli_solve`, `tracking_calibrate_cli_watch` and
`camera_calibration_cli_show_prior` run the CLI verbs (POSIX: manifest discovery).

## 7. Cameras: what a provider may open

- A provider on a **plain colour webcam** opens it itself, on demand (§3), subject to the OS camera
  permission and the runtime's tracker-camera denylist (ADR-043 Amendment 5: never a display's
  claimed tracker camera).
- A provider on **the display's shared stereo camera** is an ADR-043 camera consumer (§10 item 2;
  as built, an **input** provider through the input host iface, `input-provider-discovery.md`
  §4d). Whether a consumer keeps the display's camera running is the **vendor's** behaviour, and it
  has changed between versions: an older Leia SR delivered frames **only while the display
  itself was tracking a viewer** (a 3D session on that screen; WAITING otherwise), while LeiaSR
  3054 with plug-in 2.19.2 streams from the moment a consumer opens the camera, with no 3D
  session at all (measured 2026-11-01). A provider on it must follow the stream's state rather
  than assume either. On a display of the first kind it works only during 3D sessions on that
  screen — exactly where the display's own eyes win the viewer role anyway. That makes the shared camera a hands source, not a viewer source:
  the viewer role is served from a plain webcam (on a display that does not track, there is no
  shared tracker stream to consume).

## 8. In-tree reference provider: `sim_tracking`

`src/xrt/drivers/sim_tracking/` → `DisplayXR-SimTracking.{dll,dylib,so}`, id `sim-tracking`,
ProbeOrder 200. Two sources, picked by `SOURCE`:

- `script` (default) — a scripted viewer with **no camera**, the hardware-free CI source; with
  `CAMERA=1` it also simulates a webcam for the §6 calibration (the test bed);
- `webcam` — the #1855 webcam eye tracker (moved here from `sim_display`): a plain colour webcam,
  a face estimator for the two pupils, a pinhole + IPD-prior depth model, one-euro smoothing
  (the eyes' midpoint and the vector between them separately, depth and that vector more heavily than
  x and y, by capture time) and the MANAGED loss collapse. It pushes display-space eye samples **and** the camera-space block
  (`XRT_TRACKING_SAMPLE_CAMERA_VALID`: camera key — USB `vvvv:pppp`, else the OS device id —
  per-eye unit direction and distance from the optical centre, the raw unsmoothed measurement of
  the newest face frame), so it is the reference input for the §6 calibration. `describe()`
  reports `XRT_TRACKING_TRACKS_CAMERA_SPACE` and the `camera_key`. Like the test bed, it maps every
  measurement through the host's §6 `get_camera_pose` answer for its camera —
  `T + R · (iris_scale · s̃ · normalize(u_x, u_y, k·u_z))` before smoothing — so an uncalibrated
  camera uses the runtime's default prior or the user's placement hint, never a prior of its own.
  Its old bezel-offset model runs only as a legacy fallback: when `WEBCAM_OFFSET_MM` is set
  explicitly (and nothing better is stored), or on an older runtime without the host slot.

Opt-in (ADR-066 Part B, §4c): `probe()` says yes whenever the selected source is **available**,
and `ENABLE` = 1 only makes it serve the screens that have no per-screen viewer-tracking value
(`SERVE_BY_DEFAULT`). A screen set to `3d` / `always` is served without it. The selected source:
`SOURCE` when it is set; unset, the scripted viewer under `ENABLE=1` (the legacy behaviour), else
the **webcam** (a screen that asks for viewer tracking wants a real camera, never a scripted head).
The scripted source is a test source and is available whenever it is the selected one; the webcam
source is available only with a face estimator built in **and** a camera matching `WEBCAM_DEVICE`
enumerated — `get_availability` says which is missing. Neither probe nor `get_availability` opens
the camera (enumeration only: sysfs + udev on Linux, `MFEnumDeviceSources` on Windows); it opens on
`start()`, on the provider's own worker thread, the first time a screen routed to it asks for a
viewer (`tests_sim_tracking_webcam` counts zero mode listings / opens through both calls).
Settings (`displayxr-cli tracking options sim-tracking`):

| Key | Default | |
|---|---|---|
| `ENABLE` | 0 | serve every screen with no per-screen value (the legacy opt-in; §4c) |
| `SOURCE` | unset | `script` / `webcam` / `rig`; unset = `script` under `ENABLE=1`, else `webcam`. `rig` is only ever chosen by name |
| `SCRIPT` | sweep | `sweep` (head sweeps left-right) / `offset` (holds still) |
| `PERIOD_MS`, `AMPLITUDE_M` | 4000, 0.10 | sweep |
| `OFFSET_X_M` / `_Y_M` / `_Z_M` | 0 | from the nominal viewer (host geometry) |
| `IPD_MM` | 63 | |
| `LOSS_PERIOD_MS` | 0 | > 0: tracking off for half of every period (exercises the state event) |
| `RATE_HZ` | 60 | push rate (webcam: how often the tracker is polled; one push per analysed frame while tracking, every tick while lost so the collapse animates) |
| `CAMERA` | 0 | 1: simulate a webcam — camera-space samples + display output through the host's camera pose (§6) |
| `CAMERA_KEY` | `sim-tracking:webcam0` | the simulated camera's key |
| `LICENSE_SIM` | — | the scripted licence state (§3 *Licence state*): `licensed` / `trial` / `expired` / `unlicensed`; unset = no licence to report. `unlicensed` and `expired` make the scan skip the provider |
| `LICENSE_KEY` | — | a `secret` setting: the fixed test key `DXR-SIM-TEST-KEY` turns `unlicensed` / `expired` into `licensed` by key. `tracking options` shows it as `<set>` / `<unset>` |
| `CAMERA_TRUE_POSE` | the bezel prior | hidden ground truth `"tx,ty,tz,qx,qy,qz,qw"` the camera measures from |
| `CAMERA_DEPTH_BIAS` | 1 | reported distance = true × this (a simulated per-user iris error) |
| `WEBCAM_ESTIMATOR` | auto | `auto` (the built-in estimator) / `none` / the built-in name (`yunet-onnx`) |
| `WEBCAM_MODEL` | beside the plug-in | face model path (onnx builds) |
| `WEBCAM_DEVICE` | first camera | index (`0`, `1`, …) or a case-insensitive substring of the name |
| `WEBCAM_HFOV_DEG` | 70 | horizontal field of view (distance accuracy depends on it) |
| `WEBCAM_IPD_MM` | 63 | IPD prior for the monocular depth |
| `WEBCAM_OFFSET_MM` | unset | **deprecated**: when set, the legacy bezel-offset model (top-centre of the panel + `x,y,z` mm) replaces the runtime's default prior; a stored calibration or placement hint still wins. Use `camera calibration set-placement` instead (§6) |
| `WEBCAM_MIRROR` | 0 | the source delivers a mirrored image |
| `RIG_PORT` | 6790 | `SOURCE=rig`: the loopback UDP port (bound on 127.0.0.1 only) |
| `RIG_TIMEOUT_MS` | 250 | `SOURCE=rig`: a pose older than this is reported as tracking lost; the eyes hold the last pose |

**`SOURCE=rig`: a viewer whose position is known.** A test rig (a stereo camera on a robot arm
or a stage, a tripod at a measured spot, or a script) sends one ASCII datagram per pose to
`127.0.0.1:RIG_PORT`: `DXRRIG1 <seq> <tracking 0|1> lx ly lz rx ry rz [t_ns]` — the two eyes (a
stereo camera's two lenses) in display space, metres, and optionally when the rig measured them
on the host's monotonic clock (`os_monotonic_get_ns`; an implausible time falls back to the
arrival time). Out-of-order datagrams are dropped (the first drop is logged once); a restarted
sender is taken when it counts from 0/1 again or when it was quiet longer than `RIG_TIMEOUT_MS`
first, and a rig that goes quiet is reported as tracking lost after `RIG_TIMEOUT_MS`. The rig is the
vendor-neutral **ground truth**: it drives the views of a display that accepts an external viewer,
and it is what `tools/tracking_rig/tracking_accuracy.py` scores any tracker's reported eyes
against: error in mm at the tracker's own time stamps and as served at arrival; end-to-end lag from
when samples reached the host, kept apart from the tracker's timestamp error; coverage and false
tracking on a fixed time grid, where silence counts as lost; error per screen zone. With no limit
given, or none with a number to judge (a lag limit on a still rig, which reports no lag), the
verdict is `UNGATED`, not `PASS`; a limit left without a number is listed as not judged, and
the tools then exit 2 (1 = `FAIL`, 0 = judged and passed, or no limit given), so a script that
gates on the exit code never reads an unjudged limit as a pass. `tools/tracking_rig/rig_feed.py` sends sweeps / steps / holds and logs the truth;
`measure.py` runs a rig trajectory against a tracker command and scores it;
`provider_host.py` hosts a provider binary straight from a path (no HKLM registration) and prints
the same NDJSON as `tracking calibrate --watch --json`. Wire format and sample rule:
`src/xrt/drivers/sim_tracking/sim_tracking_rig.h`; tests: `tests_sim_tracking_rig`,
`scripts/tests/test_tracking_rig.py`.

**Which estimator is built in is a build-time choice.** The default build (and every release)
compiles the stub estimator and fetches nothing, so `SOURCE=webcam` declines in probe with one
WARN. `-DXRT_SIM_WEBCAM_ESTIMATOR=onnx` fetches ONNX Runtime + the YuNet face model (both pinned
by SHA256), loads them at run time from the plug-in's own directory (never linked) and copies
them next to both plug-ins. Details: `docs/vendors/sim_display/README.md` § *Webcam eye tracking*.

**One core, two hosts.** The camera worker, estimator and geometry
(`sim_tracking/sim_webcam_*`, `sim_face_*`) read their settings only through a small callback,
`sim_webcam_settings::get(key) -> string`. `sim_tracking` satisfies it from its host iface;
`sim_display` satisfies it from its settings shim for the **one-release deprecation alias**
`WEBCAM_TRACKING` (and the legacy `SIM_DISPLAY_WEBCAM_*` names): with it on, sim_display keeps
the old behaviour — it tracks in-process, OWN-like, advertising MANAGED, and so wins its own
screen over any provider (§4 rule 1) — and logs one WARN pointing to `sim-tracking SOURCE=webcam`.
Both hosts use the same `WEBCAM_*` key names.

**Camera claims (ADR-043 Amendment 5).** sim_display's `get_claimed_cameras` declares the webcam
whenever its alias is on, as before. On the provider path the camera is declared by the provider
itself (`describe().camera_key`); the trunk does not yet fold an active provider's camera into the
service's claim set (§10 item 10), so with only `SOURCE=webcam` on, the service's UVC SBS
source is not told the webcam is taken. Do not opt the same webcam into `stereo-cameras.json`.

**macOS camera permission.** Access is gated by the TCC grant and the `NSCameraUsageDescription`
of the process macOS holds **responsible** for the one opening the camera. In-process that is the
app (or, for a binary started from a terminal, the terminal app — a test app run from Terminal uses
Terminal's grant). `aux_os_uvc` has no macOS capture backend, so `SOURCE=webcam` declines on macOS;
an out-of-tree provider with its own AVFoundation capture (the open camera tracking provider) runs
there today. `displayxr-tracking-host` carries its own usage string, embedded in the bare executable
as a `__TEXT,__info_plist` section (`src/xrt/targets/tracking_host/Info.plist.in`, bundle id
`com.displayxr.tracking-host`). The service spawns the host with its responsibility **disclaimed**
(`os_process_spawn_info.disclaim_responsibility`: `posix_spawn` +
`responsibility_spawnattrs_setdisclaim`, macOS only), so TCC asks about the host itself — the prompt
names it and shows its string. Without that, a fork + exec child inherits the service's
responsibility, and a LaunchAgent-started service (no usage string) is denied without a prompt. In
the `.pkg` both the host and `displayxr-cli` (whose `tracking calibrate` hosts a provider) are
signed with `installer/macos/entitlements/camera-host.entitlements`: the hardened runtime refuses
AVFoundation capture without `com.apple.security.device.camera`. A dev build is ad-hoc signed, so
macOS asks again for the host after each rebuild.

Dev trees stage it next to sim-input (`scripts/build_macos.sh`, `scripts/build_linux.sh`); the CI
end-to-end arm is `tests_oxr_view_space_viewer_tracking`.

## 9. Diagnostics

- `displayxr-cli tracking list [--json]` — rows, Enabled (+ source), provenance, PreferredPlugin,
  the row ranked first, then every screen's viewer-tracking setting, its effect and availability
  (`screens[]` with the §4c `viewer_tracking` object in JSON; from the service when reachable, else
  headless). `tracking enable|disable|use|prefer|reset|options|set|unset` mirror `input`.
- `displayxr-cli tracking set --screen <key> off|3d|always [--machine]` (`on` = `3d`; shorthands
  `tracking on|off --screen <key>`) and `tracking reset --screen <key>|all [--machine]` — the
  per-screen setting (§4c); per user by default, `--machine` = HKLM (Windows, admin). They poke a
  running service over DIAG, so its clients' views follow at once.
- `displayxr-cli selftest --json` → `tracking_providers`: `registered`, `enabled`,
  `scan_declined`, `scan_failed`, `scan_untrusted`, `ranked` (registration ids), `active_id`,
  `viewer_source` (`dp` / `provider:<id>` / `nominal`), `viewer_reason`, `display_viewer_policy`,
  `composed_eye_tracking_modes`. Never a verdict: a provider in standby or absent is normal. The
  Windows N4 conformance step asserts selected / Enabled=0 falls back / Preferred wins / ABI
  fixture rejected / a tracking display wins.
- `displayxr-cli info --json` → the same `tracking_providers` object (the Dashboard's Components page reads it).
- `displayxr-cli status --json` → per screen `eye_tracking.viewer_source`, `viewer_reason`,
  `viewer_policy` (the display's policy for that screen) and `viewer_provider` (§4b) — from the service over DIAG when it is reachable (its live provider
  state), else headless (evaluated, nothing started) — and, where the views follow a provider,
  `viewer_host`: `{"hosting": "host" | "service" | "in_process" | "page", "pid", "state":
  "idle" | "starting" | "running" | "backoff" | "failed" | "stopped", "restarts"}` (§4a; `null` otherwise).
  A headless CLI beside a running service reports the page's view (`hosting: "page"`).
- Logs: one WARN per process for the primary decision (`viewer tracking (ADR-054 N6): primary screen
  viewer source = ...`, plus "hosted in the service, shared by every IPC client" there), one WARN
  per screen whose answer changed at a topology publish (`screen 0x... viewer source = ...`, with
  the mapping offset for a non-primary screen), one when the provider starts on demand, and in the
  service one the first time an IPC client's views come from it.

## 10. Follow-ups

Done since the first release: **service hosting** (§4a), **per-screen routing** through each
screen's own DP with the desktop-geometry mapping (§4b), and **out-of-process hosting** (§4a):
`displayxr-tracking-host` supervised by the service, the N8 seqlock pose page as the sink, in-process
apps beside a service reading the page instead of opening the camera again.

1. **Out-of-process hosting — open ends**: the service's host is spawned per service run, so a
   tracking registration change still applies at the next service start (item 5); the macOS host
   carries its own `NSCameraUsageDescription` (embedded `__info_plist`) and is spawned with
   responsibility disclaimed, so the grant is the host's (§8);
   `tracking calibrate --watch` still hosts its own provider rather than reading the page (item 4);
   an in-process app that starts *before* the service has created the page keeps its own
   provider for its instance (the decision is static per instance).
2. ~~**Provider as an ADR-043 camera consumer** (with the §7 constraint) — through a reserved host
   slot~~ — **done**: the shared camera is an **input**-provider source, through the input host
   iface's shared-camera slots (`input-provider-discovery.md` §4d) under the `component` consent
   verdict of ADR-043 Amendment 6; a viewer provider on this camera stays out per §7, and the
   tracking host iface's reserved slots are untouched.
3. **`screen_hint` contract** for a provider that measures several screens natively (one camera per
   screen, or a calibrated multi-screen rig): today every sample is in the primary's display space
   and the trunk maps it (§4b); a provider-supplied hint would bypass the mapping for its screen.
4. **Camera-pose calibration** (§6): the solver, `tracking calibrate [solve|apply]`, `--watch
   --json`, the `sim_tracking` camera test bed and the Dashboard calibration window are **done**;
   open: the service-side watch (read the service's pose page, §4a, rather than hosting a second
   provider),
   `_SCREEN` matching once providers are passed their screen key (item 3), and replacing the
   coplanar desktop-layout assumption of §4b with a per-screen pose.
   **Mirror pattern calibration** (§6): the solver and `tracking calibrate mirror solve` exist,
   and so do the marker set, the detector and the guided capture, run by a macOS developer tool
   (`tools/tracking_rig/mirror_capture`); open: a capture for users, and the intrinsics in the store
   and `xrt_camera_pose`.
5. **Service live re-selection**: today a tracking policy change applies at the next service start
   (the scan is one-shot, the advertisement static per instance).
6. **Per-screen composed `xrEnumerateDisplaysDXR` caps** for a non-primary screen a provider serves
   (today only the session advertisement is composed; `XRT_SCREEN_FLAG_TRACKED` feeds workspace
   policy, so composing it is a separate decision).
7. **Workspace tiles on a secondary presenter** (`comp_d3d11_service_get_client_workspace_view_frame`)
   and the controller's FRAME_TICK viewer: still the presenter DP's eyes.
8. ~~`sim_tracking` webcam source~~ — **done**: `SOURCE=webcam` (§8), through the host's camera pose (§6);
   sim_display's `WEBCAM_TRACKING` is a one-release alias over the same core, removed next release.
9. Installer rows: the Windows runtime installer ships `DisplayXR-SimTracking.dll` (allowlisted, N4b)
   but writes no `TrackingProviders` row yet; the Linux / macOS packages do not ship it yet.
   `versions.json` for the open provider. (The Dashboard card landed: Components → Tracking providers.)
10. **Provider camera claims**: fold the active provider's `describe().camera_key` into the
    service's ADR-043 Amendment 5 refusal set (today only the display plug-in's
    `get_claimed_cameras` feeds it).
11. **Display-declared camera pose** (runtime #2296, the ADR-043 field): feed
   `target_camera_pose_set_declared_hook` from the display processor so a display that knows its
   own camera outranks a user calibration (§6). The hook and the precedence are in place.
12. **Remove the legacy `CAMERA_POSE_<n>` provider settings** and `WEBCAM_OFFSET_MM` (one release
   after the camera calibration store, §6).
13. **Per-screen camera-pose routing**: the host answers "the screen I serve" from any stored screen
   for the camera; once a provider is told the key of the screen it serves, pass it.
14. **Per-screen setting (ADR-066 Part B, §4c) — open ends**: camera ↔ screen association (ADR-066
   open question 7: today an available provider is offered on every EXTERNAL_OK screen); a policy
   watch on the per-screen store for edits made without the CLI (the service picks them up at its
   next re-probe); the eye-tracking-state event for a toggle (open question 6); Windows / macOS
   camera enumeration reasons are as sim-tracking's webcam source reports them (macOS: no capture
   backend → "no camera capture on this platform"); an in-process app with no service reads the
   setting at its next launch; the IPC path judges `3d` by the service head's active mode (a
   client's own mode does not cross IPC).

