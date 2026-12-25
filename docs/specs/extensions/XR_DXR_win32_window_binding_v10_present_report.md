# XR_DXR_win32_window_binding — SPEC_VERSION 10: texture target present report

> Additive to [v9](XR_DXR_win32_window_binding_v9_texture_target.md); [`XR_DXR_win32_window_binding` §3.7](XR_DXR_win32_window_binding.md#37-texture-target-present-report-v10)
> summarises it. The structure-type values 1004999480-481 are DisplayXR-provisional, recorded in
> `src/external/openxr_includes/openxr/README.md` and pinned by `tests/tests_dxr_abi_snapshot.cpp`.
> They are not Khronos-registered.

## 1. Summary

An in-process shared-texture session (`sharedTextureHandle` set, with or without the v9 texture
target binding) never presents: the display processor weaves into the app's shared texture and
the **app** presents it. So the runtime has no swapchain to measure, and until v10 it handed the
display processor's two timing slots (`set_frame_timing`, `set_predicted_scanout`) nothing at all.
The display processor then predicts the viewer's eyes across a rough default interval — measured
33 ms too long on a present-owner route, which shows as lag and over-shoot when the viewer moves.

v10 closes the loop the way `XR_DXR_weave` v21/v22 present feedback does for a present-owner
client: the app reports, per shown frame, **when it took the woven pixels** and **when that frame
was on screen**; the runtime joins each report to one of its weaves, measures weave-to-screen,
and publishes a horizon to the display processor before every weave. The runtime owns the
prediction; the app reports raw timestamps only.

## 2. New types and function

```c
#define XR_DXR_win32_window_binding_SPEC_VERSION 10

#define XR_TYPE_WIN32_TEXTURE_TARGET_PRESENT_REPORT_DXR ((XrStructureType)1004999480)
#define XR_TYPE_WIN32_TEXTURE_TARGET_WEAVE_TIME_DXR     ((XrStructureType)1004999481)
#define XR_WIN32_TEXTURE_TARGET_PRESENT_REPORT_MAX_ENTRIES_DXR 8

typedef enum XrWin32TextureTargetPresentKindDXR {
    XR_WIN32_TEXTURE_TARGET_PRESENT_KIND_VSYNC_LATCHED_DXR = 1, // flip latched at a vblank (SyncQPCTime)
    XR_WIN32_TEXTURE_TARGET_PRESENT_KIND_SWAP_RETURNED_DXR = 2, // the present call returned
    XR_WIN32_TEXTURE_TARGET_PRESENT_KIND_DRAW_ISSUED_DXR   = 3, // only the draw was issued
} XrWin32TextureTargetPresentKindDXR;

typedef struct XrWin32TextureTargetPresentEntryDXR {
    int64_t sampleTimeNs;   // the app took the woven pixels (its copy / the draw reading them)
    int64_t presentTimeNs;  // that frame was on screen
    XrWin32TextureTargetPresentKindDXR kind;
} XrWin32TextureTargetPresentEntryDXR;

typedef struct XrWin32TextureTargetPresentReportDXR {
    XrStructureType type;   // XR_TYPE_WIN32_TEXTURE_TARGET_PRESENT_REPORT_DXR
    const void *next;
    uint32_t entryCount;    // 1..8
    XrWin32TextureTargetPresentEntryDXR entries[8];
} XrWin32TextureTargetPresentReportDXR;

// Output, chained on XrFrameState::next at xrWaitFrame.
typedef struct XrWin32TextureTargetWeaveTimeDXR {
    XrStructureType type;   // XR_TYPE_WIN32_TEXTURE_TARGET_WEAVE_TIME_DXR
    void *next;
    int64_t lastWovenTimeNs; // newest COMPLETE weave, 0 = none yet
} XrWin32TextureTargetWeaveTimeDXR;

XrResult xrReportTextureTargetPresentDXR(XrSession session,
                                         const XrWin32TextureTargetPresentReportDXR *report);
```

No existing struct changed.

## 3. Clock

Every time in this API is **raw `QueryPerformanceCounter` in nanoseconds**:
`ticks * (1000000000 / QueryPerformanceFrequency)`, the ratio taken in integers (exact for the
10 MHz counter of current Windows). That is the clock of `DXGI_FRAME_STATISTICS::SyncQPCTime`
and of `XR_DXR_weave` present feedback.

These values are **not XrTime**. This runtime's XrTime is the same QPC-ns clock minus a
per-instance constant (the instance's creation time). Do not convert either way, and do not pass
them through `xrConvertWin32PerformanceCounterToTimeKHR`.

## 4. The join

The app cannot name the weave it showed (one texture, no frame id, and it copies out of it at
its own rate), so the runtime joins on time. For each entry it looks among its last 64 weaves for:

1. the weave whose completion time **equals** `sampleTimeNs` — an app that passes back
   `lastWovenTimeNs` from the `xrWaitFrame` before its copy gets exactly that weave;
2. otherwise the **newest weave completed at or before** `sampleTimeNs`.

The completion time is the moment the weave's GPU work was **submitted** (flushed) on D3D11,
and the moment it was **complete on the GPU** on D3D12 and Vulkan (their shared-texture path
waits for it). The runtime keeps the completion times strictly increasing, so equality always
names one weave.

An entry is counted and ignored (never an error) when:

| Rejection | Condition |
|---|---|
| bad | a time `<= 0`, or an unknown `kind` |
| present before sample | `presentTimeNs < sampleTimeNs` |
| no weave | no remembered weave completed at or before `sampleTimeNs` |
| duplicate | the joined weave was already reported |
| latency | `presentTimeNs` not after the weave's start, or more than 200 ms after it |

## 5. What the runtime publishes

Before every weave of the session:

- `set_predicted_scanout(dp, horizon)` — weave start to the screen, in ns;
- `set_frame_timing(dp, residual, period)` — the measured median weave-to-screen interval (the
  retrospective value), and the display period.

The horizon depends on the reported `kind`:

| kind | horizon |
|---|---|
| `VSYNC_LATCHED` | the service's default predictor for present feedback: the vblank grid; `DXR_WEAVE_PF_QUEUE=1` selects the queue predictor, `DXR_WEAVE_PF_GRID=0` the median |
| `SWAP_RETURNED`, `DRAW_ISSUED` | the median of the measured intervals (these times sit on no vblank grid) |
| no usable report for 1 s | 0 — the display processor's own default |

It takes 3 joined reports before anything is published. Until the first horizon was published —
and always under `DXR_TEXTURE_PRESENT_REPORT=0` — the D3D11, D3D12 and Vulkan own-legs paths call
neither slot, exactly as before v10. Once published, they call both every weave, so a stale stretch
hands the display processor an explicit 0. The D3D11 hub's client-presents arm always called both
(with zeros); it now calls them with these values.

A change of `kind` within a session restarts the estimate. Report the best kind the platform gives
and keep it.

`xrWaitFrame` lookahead: when nothing else measured it (a shared-texture session has no swapchain),
the predicted display time uses the same formula the window path uses (#867): the measured
`xrWaitFrame`-to-weave span plus the measured weave-to-screen median, clamped to [1, 8] periods.
Until both are measured it stays the two-period default.

## 6. Valid usage

- `session` must be valid, the extension enabled, `report->type` correct, and `entryCount` in
  1..8; otherwise `XR_ERROR_VALIDATION_FAILURE` (or the usual handle errors).
- Report only frames whose present time was actually measured. Gaps are fine (a few reports per
  second suffice); each shown frame at most once; order does not matter; a report may lag its
  frame by up to 64 weaves.
- **Threads.** Callable from any thread, also while the frame loop runs (`xrWaitFrame` /
  `xrEndFrame`): the session's report state sits behind its own lock. Not after
  `xrDestroySession` has begun.
- On a session that is not an in-process shared-texture session (a window-bound session, IPC,
  another platform's compositor) the call succeeds and the entries are ignored.

## 7. Diagnostics

In the app's runtime log (`%LOCALAPPDATA%\DisplayXR\DisplayXR_<exe>.<pid>_<ts>.log`):

- one WARN at the first accepted entry (`#206: [texture-target <tier>] present report - first entry accepted (kind …)`);
- one WARN at the first rejected entry, and one when the horizon first locks to the vblank grid;
- every 5 s an INFO summary in the `#206:` style
  (`#206: [texture-target <tier>] weave->scanout residual over 5 s (present report, <KIND>) …`),
  the published-versus-actual line, and the rejection counters.

## 8. Known open item: torn reads

The shared texture carries no keyed mutex or fence, so an app that copies it on another thread
can catch a weave in progress. `lastWovenTimeNs` tells the app which weave was the newest
complete one when `xrWaitFrame` returned; it does not lock the texture. Neither this version nor
the runtime changes the shared-texture type.

## 9. Implementation (as landed)

- One helper for every tier: `src/xrt/compositor/util/comp_texture_present_report.h` (the pure
  join, rejections and kind-to-predictor rule over `comp_weave_pf`) and
  `comp_texture_present_report_session.{h,c}` (per-session state, its lock, the kill switch and
  the log lines). Unit tests: `tests/tests_comp_texture_present_report.cpp`.
- Tiers: `comp_d3d11_compositor.cpp` (own legs, the default route of a shared-texture session),
  `hub_d3d11/comp_hub_d3d11.cpp` (`split_weave_client`, the client-presents arm under `DXR_HUB=1`),
  `comp_d3d12_compositor.cpp` (shared-texture branch; it lends the state to the hub too), and
  `comp_vk_native_compositor.c` (Windows shared-texture branch).
- API: `oxr_texture_target.c` (`xrReportTextureTargetPresentDXR`, the `XrFrameState` output).
- Reference app: `test_apps/texture/cube_zones_texture_d3d11_win`, `CUBE_TEXTURE_PRESENT_REPORT`
  = `vsync` | `swap`.
