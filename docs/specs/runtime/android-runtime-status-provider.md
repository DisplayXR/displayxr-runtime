# Android runtime status provider

The runtime APK's read-only status source for the Android **DXR Dashboard**
(`com.displayxr.installer`). It is the Android counterpart of what the desktop dashboard reads
from `displayxr-cli` (ADR-051 D4): the dashboard stays dumb and renders the runtime's JSON.

Code: `src/xrt/targets/openxr_android/.../RuntimeStatusProvider.kt`.

## Authority and access

- Authority `com.displayxr.runtime.status`, declared by the runtime APK
  (`org.freedesktop.monado.openxr_runtime.out_of_process`), `exported="true"`.
- `ContentResolver.call()` only. `query()` returns null and every write throws: there is
  nothing to change through it.
- The provider refuses every caller except:
  - the runtime's own package;
  - `com.displayxr.installer` signed with the certificate in displayxr-installer
    `android-installer/release-signing-cert.sha256` (checked with
    `PackageManager.hasSigningCertificate(…, CERT_INPUT_SHA256)`);
  - on a **debug** runtime build only, `com.displayxr.installer` with any signer (installer
    debug builds are signed with throwaway CI keys, so there is no debug certificate to pin),
    and the adb shell (uid 2000, or 0 on a rooted adbd), for smoke tests:
    `adb shell content call --uri content://com.displayxr.runtime.status --method status`.
    CI fails a debuggable release runtime APK (`build-android.yml`), so neither relaxation can
    ship. A released runtime trusts neither a debug-signed dashboard nor adb.

  A signature permission cannot express this, because the two APKs are signed with
  different keys. Refusal is a `SecurityException`.
- The dashboard declares `<queries><package android:name="org.freedesktop.monado.openxr_runtime.out_of_process"/></queries>`.
- **Never opened:** while the runtime is still in the stopped state after install, or not
  installed, `acquireUnstableContentProviderClient("com.displayxr.runtime.status")` returns
  null. The dashboard shows "Open DisplayXR once" without calling anything.

Every reply is a `Bundle` with `json` (String) and `schema` (Int). Call it off the main thread.

## `call(…, "status", …)`: cheap

It never loads the display plug-in, never opens a camera and never binds or starts the
runtime service, so it is safe to call while a 3D app runs, on every dashboard open and
on Refresh.

```json
{
  "schema": 1,
  "generated_ms": 1796290000000,
  "runtime": {"version": "2.73.0", "version_code": 2073000},
  "cnsdk_loader": {"version": "0.10.104", "build": "0.10.104+223.6cfab43", "min_services": "0.10.104"},
  "android": {
    "service_running": true,
    "battery_unrestricted": true,
    "overlay_allowed": true,
    "camera_granted": true,
    "notifications_allowed": true
  },
  "satellites": [{"slot": 0, "package": "com.displayxr.model_viewer_vk_android"}],
  "sessions": [{"package": "com.displayxr.model_viewer_vk_android", "pid": 9043,
                "deployment": "in_process", "mode_index": 1, "display_3d": true,
                "tracking": true, "visible": true, "focused": true, "age_ms": 3244}],
  "last_selftest": {"at_ms": 1796289000000, "verdict": "PASS"}
}
```

- `cnsdk_loader` is `null` on a CNSDK-free build. `min_services` is the loader version the
  runtime was built against. Installed display services older than it are out of date.
- `satellites` lists the apps on a satellite compositor (ADR-036) right now. It is
  **partial**: an app that runs the runtime in-process (the hybrid default) never appears.
  Show it in Troubleshooting only, labelled as such.
- `last_selftest` is `null` until a `selftest` has run since the runtime process started.
- `sessions` (P2b) is every running OpenXR session, wherever it runs, as it last reported
  itself (see *Session registry* below). `[]` when none is running.
  - `deployment`: `in_process` or `ipc` (a satellite or the main service).
  - `mode_index` is the session's rendering mode (0 = 2D). `display_3d` says whether the panel
    is in its 3D state for it: the session asked for 3D, a weaver exists for it, and neither
    auto-2D nor a hidden window holds the panel in 2D. It is never just the request. A session
    whose vendor weaver was refused (e.g. a plug-in/runtime build skew, #1243) shows black or
    flat content and reports `false` even though it asked for 3D.
  - `tracking`: `true`/`false`, or `null` when not known (the app did not enable
    `XR_DXR_display_info`, or no sample yet).
  - `visible`: the session is VISIBLE or FOCUSED.
  - `focused`: the session is FOCUSED, the OpenXR state for the app the user is looking at
    and giving input to. On a phone or tablet that is the foreground app, so this is how
    the dashboard finds it without a usage-stats permission. It follows the app window's
    input focus, so in split screen or freeform only the window the user last touched or
    opened is `focused`; the other stays `visible`. With no focused window at all (the
    notification shade or a system dialog is on top) no session is `focused`. Missing on
    runtimes before this field was added, and on runtimes before the focus fix it equals
    `visible`; treat a missing key, or no `focused` session, as "not known" and fall back
    to the newest visible session.
  - `age_ms` is the time since its last report. Reports are sent on change only, so a large
    age is normal for a steady session.

### Home's facts from `sessions`

- **3D on** = the `focused` session has `display_3d`. Without a `focused` key (older
  runtime), use the visible session with the smallest `age_ms` (see *Trust* below).
- **Sees you** = that session's `tracking` is `true`. `null` means "not known yet".
- With no visible session, both are "not known yet", and the headline never says 3D is on.

The main-process service cannot answer these itself: on Android an app runs the runtime
in-process or on its own satellite server, and `system_get_display_status` and the client
list see neither (verified on a Lume phone with DXR Model Viewer, runtime 2.72.0: "nothing
rendering, clients: none"). Hence the registry.

### What `status` deliberately does not carry

- **A "running" runtime version.** Android kills every process of a package when it is
  updated, so a live runtime always runs the installed build. The restart a user may need
  is the device reboot after a display-services update, which the dashboard tracks itself.

## `call(…, "selftest", …)`: "Check my setup" only

Runs the `:diag` query that the DisplayXR screen uses (`DiagQueryService`, the
`displayxr-cli info` + `selftest` core with real plug-in discovery, in a short-lived
process). Blocks for up to 15 s.

```json
{"schema": 1, "generated_ms": 1796289000000, "info": { … }, "selftest": { … }}
```

`info` and `selftest` are the exact shapes of `displayxr-cli info --json` and
`selftest --json` (fixture: `src/dashboard/DisplayXR.Dashboard.Tests/Data/selftest.json`).
On failure the reply is `{"schema":1,"generated_ms":…,"error":"timeout"}`, or
`"diag service unavailable"`. The query initialises the display plug-in, so on a device
whose tracking camera is exclusive it can briefly take the camera from a running 3D app.
The dashboard says so under the button.

## Versioning

`schema` is an integer and only grows: fields are added, never renamed or removed.
Readers ignore unknown fields and treat a missing field as "not known yet".

## The DisplayXR screen

The runtime's launcher screen (`DashboardActivity`) has **Open DXR Dashboard** under its
header. It launches `com.displayxr.installer`, or, when that is not installed, opens the
DisplayXR release page that carries its APK. Installs and updates never happen in the
runtime: a runtime replacing itself would kill its own process and every connected 3D app
mid-update.

## Session registry (P2b)

Every OpenXR session reports its own state to `SessionRegistryService` in the runtime's
main process, through the oneway `ISessionRegistry`:

- **Who reports:** the OpenXR state tracker in the process that runs the session
  (`oxr_session_status.c`). That is the app's process in every deployment: in-process, IPC
  to a satellite, or IPC to the main service. The native side calls
  `org.freedesktop.monado.ipc.SessionStatusReporter`, loaded from the runtime APK the way
  `MiniWindowLayout` is (`android_session_status.cpp`), so apps ship nothing for it.
- **When:** a compare of five values in each `xrEndFrame`. A change is sent at most once a
  second from the frame path, and at once on a session state change (an app that stops
  rendering stops ticking). `xrEndSession` and session destroy remove the session.
- **Never blocking:** the Java side hands every call to one background thread, and the
  interface is oneway. A busy or frozen runtime process cannot stall a 3D app; a lost
  report leaves the dashboard briefly stale, and `age_ms` shows it.
- **No importance boost:** the reporter binds with `BIND_AUTO_CREATE | BIND_WAIVE_PRIORITY`.
  The registry service exists only while some process reports.
- **Liveness:** one Binder token per reporting process. The registry links to its death
  and drops that process's sessions at once.
- **Trust:** the registry takes the package from the calling uid, so an app can describe
  only its own sessions. The data leaves the runtime only through this provider, to the
  DXR Dashboard.
  - The values come from the runtime's own OpenXR code running in the app's process, not
    from app code. But an app could call the exported service directly and claim
    `visible`/`focused`/`display_3d`/`tracking` for itself, so Home's facts are only as
    honest as the app. A forged `focused` from a background app is the case to bound: the
    reported values come from the runtime's state machine, which Android drives to
    VISIBLE only for a resumed activity and FOCUSED only for the window with input focus, so only an app that calls the service by
    hand can lie, and it can describe only its own package.
  - `pid` is reported by the caller (oneway calls carry no calling pid). It is for display
    only; the dashboard never acts on it (no kill by pid).
- **Bounded:** the service is exported, so the table is capped at 8 sessions per calling
  uid and 64 in total, evicting the oldest (`SessionTable`, unit-tested). A misbehaving app
  can churn its own entries but cannot grow the runtime's main process or bloat this JSON.
