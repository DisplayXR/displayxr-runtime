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
  "last_selftest": {"at_ms": 1796289000000, "verdict": "PASS"}
}
```

- `cnsdk_loader` is `null` on a CNSDK-free build. `min_services` is the loader version the
  runtime was built against. Installed display services older than it are out of date.
- `satellites` lists the apps on a satellite compositor (ADR-036) right now. It is
  **partial**: an app that runs the runtime in-process (the hybrid default) never appears.
  Show it in Troubleshooting only, labelled as such.
- `last_selftest` is `null` until a `selftest` has run since the runtime process started.

### What `status` deliberately does not carry

- **3D on / Sees you.** On Android an app runs the runtime in-process or on its own
  satellite server. The main-process service's `system_get_display_status` and client list
  see neither, so a reading from it would say "nothing rendering" while an app draws in 3D
  (verified on a Lume phone with DXR Model Viewer, runtime 2.72.0). The dashboard shows
  "not known yet", as desktop does with no app drawing. A per-session status registry that
  every runtime instance reports to is the follow-up that would make these true.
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
