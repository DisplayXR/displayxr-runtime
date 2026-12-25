# 2D→3D conversion on Android: the `:conversion` service (ADR-053 P5)

**Status (2026-12-22):** slice 1 is in review on `feat/android-conversion-p5`: the
`:conversion` service skeleton, the conversion link with its AHardwareBuffer
transport, and the sim provider built into the runtime APK. **Nothing in this plan
has run on a device.** The `:dxrN` client, the GPU path and the weave-rect lifting
are not started.

Decision record: [ADR-053](../adr/ADR-053-conversion-providers.md) decision 5. Plan:
[conversion-providers.md](conversion-providers.md) §4.3 and P5. Discovery contract:
[conversion-provider-discovery.md](../specs/runtime/conversion-provider-discovery.md) §3.6.

This replaces the step-1 notes of the September branch `feat/lift-android` (tip
`c07e0fa2`). That branch ran `XR_DXR_lift` on the NP02J with the real weaver: 300
frames submitted, 299 results, 30 fps, 12.6 ms latency. Its design was a lift thread
in each service process, behind new Vulkan slots on the display processor. ADR-053
replaced that design, so the branch is not merged. The audit below says what still
carries over.

## Goal

The DisplayXR Browser on the Leia Android tablet converts inline 2D video (for
example YouTube) to 3D through the runtime, the same way the Windows browser does:
it asks for `XR_DXR_lift`, sees a READY task, and flags its weave rect "lift me". The
first converter is the sim provider. Leia's provider follows: Leia's team delivers
an Android NeurD package, loaded in-process by a `libdxrc` provider.

## Shape

```
 app / browser                 :dxrN satellite (one per client)          :conversion (one per device)
 ─────────────                 ────────────────────────────────          ────────────────────────────
 XR_DXR_lift / XR_DXR_weave ─▶ ipc_server_conv (spec-4 handlers)          ConversionService.kt
   IPC (existing)                   │                                      libdisplayxr-conversion.so
                                    │ conv_link client ── socket ──────▶   conv_link server
                                    │   (binder: IConversion.connect        conv_core (policy, streams)
                                    │    → one end of a socketpair)          libdxrc<NNN>_<id>.so providers
                                    │   AHardwareBuffer in / out + sync_fd
                                    ▼
                               weave engine: snapshot rect → submit,
                               latest result → stretch into the rect
```

- **One core and one model per device.** Every `:dxrN` satellite and in-process
  session reaches the same `:conversion`. Hosting per `:dxrN` would load one model
  per app, which ADR-049 rejected.
- **Binder only bootstraps.** `IConversion.connect(wireVersion)` returns the client
  end of a socketpair. Every call after that uses the socket, in the conversion link
  wire (`src/xrt/conversion/conv_link_wire.h`). AHardwareBuffers cross with
  `AHardwareBuffer_sendHandleToUnixSocket`; a sync_fd rides as `SCM_RIGHTS`.
- **The policy stays in the core.** The link is a transport. Selection,
  readiness, latest-wins, eyes, convergence and the watchdog are `conv_core`'s, as
  on desktop.
- **Providers ship in the runtime APK** as `libdxrc<NNN>_<id>.so` (ADR-038 shape).
  Only `:conversion` loads them. The app-side runtime and the satellites never map
  one (`target_plugin_loader.c` already skips the prefix when preloading).
- **Access:** an exported service behind the signature permission
  `org.displayxr.permission.CONVERSION`. See the open question in
  [Risks](#risks) about in-process apps.

## Audit: `feat/lift-android` against `main` (2026-12-22)

29 commits ahead of the merge base, about 2,300 behind `main`. The first 16 are the
desktop lift as it stood in September. All of it reached `main` in another form
(ADR-042, then the ADR-053 core).

| Commit | What | Verdict |
|---|---|---|
| `391edb93` | `XR_DXR_lift` header, type block, catalog note | Superseded: on `main`, now spec 7 |
| `c5f3fa4d` | `u_lift_mailbox` + tests | Superseded: on `main` |
| `fd2f0a10` | D3D11 DP lift slots, lift-only factory, sim fake | Superseded: legacy `dp-lift` adapter + `sim-conversion` provider |
| `9441563f` | D3D11 service lift thread, mailbox, IPC, entry points | Superseded: conversion core (P1) |
| `7a72a786` | Weave-rect lift chain, priority scheduling, `focal_px` | Superseded |
| `f807f9c6` | `displayxr-cli lift caps / probe`, selftest check | Superseded: `conv` CLI |
| `b1042037` | clang-format, flat-fallback wording | Superseded |
| `cb5a8607` | Lift spec, ADR-042, iface docs | Superseded |
| `78720ca3` | CLI probe timing, `--no-write` | Superseded |
| `05bcae1c` | Windows probing notes | Superseded |
| `422457d8` | sim_display D3D11 alpha (#1742) | Superseded: on `main` as `6f69d48e` |
| `11f558b0` | Cap the snapshot's long edge (`DXR_LIFT_MAX_INPUT_EDGE`) | Superseded: on `main`, D3D11 and `vk_conv_weave` |
| `73a87cee`, `4d3ba8cc`, `d148017d`, `d9e2e27f` | Letterbox crop and its fixes | Superseded: on `main`, also on POSIX (`u_lift_letterbox_profile_from_lines`) |
| `41f977dc` | Vulkan DP lift slots (`XRT_DP_VK_HAS_LIFT`), `create_dp_vk_lift` | **Superseded by design. Do not port.** A converter is a `libdxrc` provider (ADR-053), not a display-processor slot |
| `c2a99a93` | sim_display FAKE lift on the Vulkan slots | **Superseded:** `libdxrc250_sim_conversion.so` (slice 1) |
| `46e8e884` | Android lift thread, AHB mailbox/ring, weave-rect lifting, IPC + extension gate | **Reshape.** Lift thread → the core in `:conversion` (slice 1). AHB mailbox → the link's AHB transport (slice 1). IPC + extension gate → the `:dxrN` link client (slice 2). Weave-rect lifting in `comp_multi_weave_android.c` → onto `vk_conv_weave` (slice 3) |
| `7da1f415` | Lift probe in `weave_client_vk_android` | **Needed, reshape:** port the probe to the spec-4 calls (slice 2) |
| `5035287a` | Docs: spec § Android, roadmap, slot reference | Replaced by this page; the spec's Android section is rewritten with slice 2 |
| `95bf24b1` | Probe paced on its own thread, weave dump, fake CPU log | Probe half **needed** with the probe; fake half superseded |
| `39a9add4` | Leia-variant dev build recipe, dev-install reset cost | **Needed as is:** folded into [Device checks](#device-checks) |
| `036e611b` | Fake CPU-cost log at WARN | Superseded |
| `15800d41` | `install-android.sh` identifies the variant from the APK contents | **Needed as is:** `main` still goes by file name. Independent; its own small PR |
| `d9ddf826` | DEPTH results CPU-readable, probe `depth` mode | **Reshape:** the link's export buffers are CPU-readable already (slice 1); probe mode with the probe (slice 2) |
| `88005ff3` | One queue lock for every submitter on the service device | **Needed, reshape.** `main` has the split submission for a self-submitting DP, but `comp_bg2d`'s upload and the `vkDeviceWaitIdle` sites are still unlocked. Re-audit against `main` and port the rest (slice 3, before weave-rect lifting adds submits) |
| `21f9f697` | Docs: `debug.dxr.weave.dump` is the probe's | **Needed as is:** folded into [Device checks](#device-checks) |
| `c07e0fa2` | Fake GAUSSIANS PLY camera-consistent (OpenCV, 1.8 m / 2.6 m) | **Needed:** re-apply to `sim_conv_fake_ply.c` (the file moved). Independent |

### What P5 still lacks on `main` for Android

Before this branch:

- **No conversion core in any Android process.** `service_conversion.c` is
  desktop-only, so `ipc_server_get_conv()` is NULL in every `:dxrN`. Lift reports
  modes 0 / UNAVAILABLE.
- **No `:conversion` service** in the manifest, and no binder bootstrap.
- **No Android transport:** no AHardwareBuffer image kind and no sync_fd on the
  conversion path. The POSIX CPU glue (`ipc_server_conv_cpu`) uses shm sections
  between an app and its own service.
- **No Android provider build.** The sim provider was `if(NOT ANDROID)`. The
  loader's `libdxrc` scan already existed (#1999).
- **No GPU glue on Android:** `vk_conv` is attached on macOS and desktop Linux
  only. The view synthesis (S5) for a depth-only provider needs it.
- **No weave-rect lifting** in `comp_multi_weave_android.c`.
- **No model store** on Android (§5 of the discovery spec: out of scope so far).

Slice 1 closes the first four.

## Steps

Each slice is one PR. A slice is done when its CI is green and its device check
(if any) has passed on the NP02J.

1. **Slice 1: skeleton + transport (this branch).**
   - `src/xrt/conversion/conv_link_*`: the wire (framing, `SCM_RIGHTS`), the server
     over `conv_core` (one thread per connection, per-connection stream ownership,
     one export buffer per stream re-sent only when it is replaced), the client,
     and two buffer kinds: AHardwareBuffer (Android) and shm (desktop, tests).
   - `src/xrt/targets/conversion-lib`: `libdisplayxr-conversion.so`. It creates the
     core with a CPU allocator, finds and probes `libdxrc*` providers through the
     shared loader, and starts the link server. A provider's settings come from
     `debug.xrt.DXR_CONV_<ID>_<KEY>`.
   - `ConversionService.kt` (`:conversion`, exported, signature permission),
     `ConversionNative.kt`, `IConversion.aidl`.
   - `libdxrc250_sim_conversion.so` in both APK variants. Inert unless
     `debug.xrt.DXR_CONV_SIM_CONVERSION_ENABLE=1`.
   - v1 copies on the CPU on the service side: AHB → the core's CPU slot, and the
     CPU result → the export AHB. That is enough for the sim provider and to
     measure the transport. It is not the zero-copy path.
2. **Slice 2: the `:dxrN` client.** Each satellite binds `:conversion`
   (`BIND_ABOVE_CLIENT`), connects, and installs a link-backed implementation under
   the existing spec-4 handlers (`ipc_server_conv`), so `XR_DXR_lift` answers from
   the remote core. The core's events and readiness come over the link (add an
   event message; the client re-reads on a generation change). Port the
   `weave_client_vk_android` probe (`7da1f415`, `95bf24b1`, `d9ddf826`) to the
   spec-4 calls. A frozen or dead `:conversion` gives WARMING(`restarting`), never a
   blocked render (§4.3).
3. **Slice 3: weave-rect lifting on Android.** Snapshot the flagged rect in the
   Android weave engine and stretch the latest result into it, through
   `vk_conv_weave` (the desktop-Linux / macOS twin) with an AHB export from the
   satellite's device. Port the rest of `88005ff3` (queue lock) first. This is the
   slice the browser needs.
4. **Slice 4: GPU path.** AHB-backed `VkImage` slots in `:conversion` (a GPU
   allocator for the core) and the `vk_conv` S5 view synthesis there, so a
   depth-only provider serves `VIEWS_MONO`. Results hand over on a sync_fd instead
   of `CPU_COMPLETE`. Only if the measurements allow GPU work in `:conversion` at
   all (see the first risk).
5. **Slice 5: Leia's provider.** A `libdxrc<NNN>_leia_*.so` (in the Leia plug-in
   repo) that loads Leia's Android NeurD package in-process. It should run on the
   NPU. The runtime side only needs the provider ABI it already has.

Not planned here: providers in a separate vendor APK (deferred by the ADR), the
model store on Android, the job lane (splats) over the link.

## Tests

**Unit tests (host, every PR):**

- `tests_conv_link` (Linux CI lane, `build-linux.yml`; also builds on macOS):
  - the wire's framing, descriptor passing, zero-extension and bad-magic refusal;
  - a whole round trip, client → socketpair → server → `conv_core` → the shipping
    sim provider → back, with shm buffers in place of AHardwareBuffers;
  - stream ownership across connections, sync_fd wait and timeout, export-buffer
    reuse, `conv_core_client_gone` on disconnect, version refusal, and a request
    before HELLO.
- Slice 2 adds the link-backed `ipc_server_conv` against the same fixture, the same
  way `tests_ipc_conv_v4` drives the desktop core.

**Android CI (`build-android.yml`, both variants):**

- The APK carries `libdisplayxr-conversion.so` and `libdxrc250_sim_conversion.so`.
- The provider exports exactly `xrtConversionPluginNegotiate`. The conversion library
  exports the three `ConversionNative` JNI entries.
- The manifest declares `ConversionService` in `:conversion` behind
  `org.displayxr.permission.CONVERSION`.
- CI cannot run the AHB path: there is no emulator lane, and AHB socket transfer
  needs a real gralloc. That is what the device checks cover.

## Device checks

Run these on the NP02J (tablet serial `327343950099`, not the LPD-20W phone). Take
the device lock first (`hub_device claim`, device `tablet`). Put the released
runtime back afterwards. Use a recorded face where the check needs a tracked viewer.

**Slice 1** (a dev build of this branch, neutral or Leia variant):

1. Install. `adb shell setprop debug.xrt.DXR_CONV_SIM_CONVERSION_ENABLE 1`, then bind
   the service once from a shell-signed test client, or wait for slice 2's
   satellite. Expected logcat: `DXR-Conversion: conversion core: up`, and the
   summary `providers=1 usable=1 ... [sim-conversion negotiated]`.
2. `adb shell ps -A | grep :conversion` shows its own process.
3. **Process and freezer.** With no client bound, the process may die; that is
   correct. With a client bound and its app in the foreground for 10 minutes, the
   process must not be frozen. Check `/sys/fs/cgroup/.../cgroup.freeze` or
   `dumpsys activity processes` (frozen state).

**Slice 2** (probe app, sim provider): `weave_client_vk_android` in lift mode, 300
frames at 30 fps. Pass: at least 295 results, average latency at or below the
September figure (12.6 ms) plus the link's copies, and no `VkResult -3` in
logcat. Repeat with the Leia variant and a tracked face to check that the weave is
not delayed. The weave frame time must not grow by more than 1 ms with conversion
on.

**Slice 3** (browser, sim then Leia): YouTube inline in the DisplayXR Browser, lift
menu on. A person checks on the panel that the video is 3D, that the letterbox bars
stay flat, and that there is no tearing or stall for 10 minutes. Done through
`hub_request_person` on the tablet.

**Dev build of the Leia variant** (carried over from `39a9add4`): build the APK with
the pinned plug-in and the CNSDK that matches the device's services, as the `leia`
leg of `build-android.yml` does. Build type RELEASE (the #1243 `vk_bundle` ABI guard
refuses a Release plug-in in a Debug runtime). Sign with the local debug key. A
debug-signed runtime cannot update the released one: `install-android.sh
--force-reinstall` uninstalls it first, which resets the runtime's data, the overlay
grant and the broker state, and restores them. Buffer dumps
(`debug.dxr.weave.dump`) come from the probe app, not the runtime (`21f9f697`).

## Risks

From the 2026-12-22 measurements on the NP02J:

- **Use the NPU, not the GPU, for conversion.** A GPU job in another process
  delayed the CNSDK Vulkan weave and failed it with `VkResult -3`
  (`VK_ERROR_INITIALIZATION_FAILED`) on Adreno. Adreno time-slices processes on one
  GPU, and the weave has a hard per-frame deadline. So:
  - Leia's provider should run its network on the NPU (slice 5).
  - Slice 4's GPU view synthesis in `:conversion` must be measured against the
    weave before it is enabled. If it costs the weave, do S5 in the `:dxrN`
    satellite's own submit instead, after the weave, or not at all.
  - Slice 1 does no GPU work in `:conversion`: CPU copies only.
- **The retail vendor cgroup freezer may freeze `:conversion`.** It is a bound
  background service with no UI. The runtime already works around an OEM freezer
  for its main service (#1245, the idle-foreground policy). If `BIND_ABOVE_CLIENT`
  importance inheritance does not keep `:conversion` thawed while its client is
  foreground, the fallback is a foreground service type for `:conversion`, or the
  same freezer whitelist the main service uses. The client must survive a freeze
  either way: it keeps the last result or the flat source and never blocks its
  render (§4.3). Slice 1 device check 3 answers this.
- **DSP access from a new service process is untested.** An NPU runtime reaches the
  DSP through vendor libraries and device nodes, with SELinux rules per app domain.
  `:conversion` runs in the runtime app's domain, like `:dxrN`, so it should get
  what the app gets, but nobody has opened the NPU from a secondary process of this
  APK yet. Test it with Leia's package before slice 5 depends on it.
- **Two NPU clients at once are untested.** On a retail tablet the vendor's own
  media service may already hold the NPU. Two sessions may serialise, fail, or evict
  each other. The provider must report this as a state (WARMING or FAILED with a
  reason), not hang. One core per device helps, because the runtime opens the NPU
  once.

Others:

- **In-process apps and the signature permission.** An in-process app (a third-party
  APK) cannot hold a signature permission of the runtime's key. So either
  in-process sessions reach conversion through their `:dxrN` / a runtime process, or
  the permission's protection level changes. §4.3 says "in-process apps can bind
  it"; the two statements conflict. Decide in slice 2. Today every lift client is a
  satellite, so slice 1 does not depend on it.
- **CPU copies on 4K video.** v1 copies each submitted frame twice on the CPU
  (lock + copy into the slot, result into the export) and allocates AHBs with CPU
  usage. The browser's snapshot is capped at 1920 on the long edge, which bounds
  this. Slice 4 removes it.
- **Process death.** If `:conversion` dies, every satellite's streams die with it.
  The client reconnects and recreates streams. The core is stateless across a
  restart except for warm-up time.
