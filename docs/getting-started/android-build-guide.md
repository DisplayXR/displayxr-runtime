# Android Build & Test Guide

> **Just want to install and run it?** You do not need this document. See
> [android-install-demos.md](android-install-demos.md) for the end-to-end path from published
> release artifacts to five running demos, no build environment required.


Build and deploy DisplayXR on an Android device with a Leia 3D display.

> **You probably do not need this page.** Since #1212 the runtime ships
> **released APKs**, so installing is no longer a build exercise — see
> [Installing from released artifacts](#installing-from-released-artifacts)
> immediately below. Everything after that is the from-source bring-up
> path, for people changing the runtime itself.

## Installing from released artifacts

Every `v*` release carries two Android APKs:

| asset | contents | use it when |
|---|---|---|
| `DisplayXR-Runtime-<ver>-android-arm64.apk` | sim-display only | no vendor display; hardware-free testing |
| `DisplayXR-Runtime-Leia-<ver>-android-arm64.apk` | + the Leia CNSDK plug-in | **a Leia device** |

**There is no separate vendor plug-in APK on Android.** On Windows the Leia plug-in
is its own installer; on Android it is compiled *into* the runtime APK, which is why
the choice is a choice of APK rather than a second install ([ADR-038](../adr/ADR-038-android-vendor-plugin-ships-in-the-runtime-apk.md)).
Pick by what the device has:

- **Device with the Leia/CNSDK on-device services** (NP02J, LPD-20W …) → the **Leia**
  APK. This is the installer's default; it is what weaves glasses-free 3D.
- **Any other device, or hardware-free testing** → `--neutral`. The runtime comes up
  and OpenXR apps run against `sim-display`, but nothing weaves — there is no vendor
  display to drive.

Installing the Leia APK on a device *without* those services does not give you
weaving; the plug-in has nothing to bind to and the runtime falls back to
sim-display. Check which one is actually live from the DisplayXR app's dashboard
(below) — on a vendor display the active plug-in must not read `sim-display`.

### The one-command install (what you almost always want)

There is no `DisplayXRBundle-*.exe` for Android — every component ships as its own
APK on its own GitHub release. `install-android-bundle.sh` is that missing
counterpart: it reads the pins from `versions.json`, **downloads** every component
at those versions, and hands them to `install-android.sh`.

```bash
curl -sSLO https://raw.githubusercontent.com/DisplayXR/displayxr-runtime/main/scripts/install-android-bundle.sh
bash install-android-bundle.sh --with-browser
```

No clone needed — it fetches `versions.json` from GitHub when run outside a
checkout. Requires `gh` (authenticated), `adb`, and a connected device.

| flag | effect |
|---|---|
| *(none)* | runtime (**Leia** variant) + Model Viewer, Media Player, Splat Viewer |
| `--with-avatar`, `--with-earthview` | also installs that optional demo |
| `--with-browser` | also installs the DisplayXR Browser APK |
| `--with-all` | all three opt-ins above |
| `--neutral` | installs the vendor-neutral runtime instead of the Leia one |
| `--list` | print what *would* install and exit — no device writes |
| `--force-reinstall` | uninstall first. **Wipes app data**, including EarthView's saved Google Maps API key. Without it installs are `adb install -r` upgrades and the key survives. |

Start with `--list`; it resolves every pin and prints the exact versions, so a
wrong `versions.json` is visible before anything touches the device.

**Browser fallback.** The browser's Android APK is not published on every
release — several previews have been Windows-only. When the pinned tag carries
no APK the script scans back through recent releases for the newest one that
does, says so, and installs that instead. So `--with-browser` keeps working, but
the browser version you get may lag the pin; the line it prints tells you when
that happened.

### Sending someone else an install list (non-developers)

The people who most need a correct install are the ones who cannot run any of
the above: a colleague holding only a tablet, who gets a list of links pasted
into chat and taps them. **Generate that list, never retype it:**

```bash
./scripts/install-android-bundle.sh --links
```

It needs no device and no adb — it resolves every `versions.json` pin to its
real release asset and prints tap-ready URLs in install order, with the
launch-once and overlay-permission steps in place. It deliberately reads the
**published** pins rather than the local checkout, because a stale branch would
emit stale links that look perfectly correct at the far end.

**Why this matters more than it looks.** The runtime and the browser must come
from a *matched pair*: the client↔service check in
`ipc_client_connection.c::ipc_client_check_git_tag` is an exact string compare,
not a minimum-version floor. A hand-assembled list that pairs, say, runtime
v2.14.10 with browser v1.0.0 fails every `xrCreateInstance` from the
browser — and because Android demo apps run **in-process** and never cross that
IPC boundary, the demos keep weaving while only the browser goes black. It reads
as "the browser is broken", not "these two builds disagree". Two testers hit
exactly this (runtime#1302).

Also tell them the device floor: the Android plug-in needs on-device **Leia
services 0.10.54+** (0.10.56+ is what we test). An older services generation
gives the same black-3D-in-the-browser symptom from a completely different
cause.

### Installing APKs you already have

Install the runtime **and** an app with:

```bash
./scripts/install-android.sh \
    DisplayXR-Runtime-Leia-2.13.5-android-arm64.apk \
    DisplayXRModelViewer-0.24.2.apk
```

Use the script rather than `adb install`. Two device-state requirements are
invisible, are dropped by every reinstall, and both fail with symptoms that
point somewhere else:

- **The runtime app must be launched once.** Uninstalling it deregisters its
  `OpenXRRuntimeBroker` ContentProvider, and Android's `FLAG_STOPPED` keeps
  that provider unresolvable by other packages until the app is opened. Every
  OpenXR app then dies at instance creation with
  `Failed to find provider info for org.khronos.openxr.runtime_broker` /
  `XR_ERROR_RUNTIME_UNAVAILABLE` — which reads as a broken runtime rather
  than "nobody opened it". There is no `BOOT_COMPLETED` receiver to clear it.
- **`SYSTEM_ALERT_WINDOW` must be re-granted.** It is an app-op, never granted
  at install, and dropped by uninstall+install. Without it see-through apps
  render on a **black background** while 3D and weaving keep working, so it
  looks like a content bug.

Then open the **DisplayXR** app on the device: its dashboard runs the same
self-test as `displayxr-cli selftest`. On a vendor display the active plug-in
must not be `sim-display`; a failing `vendor_dp` check means a vendor plug-in
was present but could not load, usually an ABI mismatch between the APK and
the plug-in inside it.

Which plug-in is inside a given APK is determined by `versions.json`'s
`leia_plugin` field at the runtime tag, so the whole stack is reproducible
from a version string. Why the vendor plug-in is bundled rather than
separately installed:
[ADR-038](../adr/ADR-038-android-vendor-plugin-ships-in-the-runtime-apk.md).

---

## Building from source

Everything below is the from-source path.

> **Plug-in split (post-#268):** the CNSDK display-processor plug-in
> now lives in [`displayxr-leia-plugin`](https://github.com/DisplayXR/displayxr-leia-plugin)
> and builds to `libdxrp050_leia_cnsdk.so`, which is dropped into the
> runtime APK's `jniLibs/<ABI>/` for the runtime's plug-in loader to
> discover at `xrCreateInstance`. That repo builds it in CI now
> (`build-android.yml`) and attaches it to its own `v*` releases, so a
> hand build is only needed when you are changing the plug-in.

Companion docs:
- [`android-bringup-checklist.md`](android-bringup-checklist.md) — A→B→C→D step-by-step test procedure once both APKs are built.
- [`displayxr-leia-plugin/docs/cnsdk-android-calibration.md`](https://github.com/DisplayXR/displayxr-leia-plugin/blob/main/docs/cnsdk-android-calibration.md) — symptom→fix table for the three CNSDK convention assumptions (face axes, view mapping, UV flip).

## Prerequisites

### Host machine (Windows or macOS)

| Tool | Version | Notes |
|------|---------|-------|
| Android Studio | 2024.1+ | Optional but recommended for first-time setup |
| Android SDK | API 35 | `sharedCompileSdk` in `build.gradle` |
| Android NDK | **26.3.11579264** | Pinned via `ndk_version` in root `build.gradle`. Newer NDKs may work but aren't tested. |
| CMake (Android) | 3.22.1 | Ships with Android SDK; pinned via `cmake_version` |
| Java JDK | 17 | `winget install Microsoft.OpenJDK.17` (Windows) / `brew install openjdk@17` (macOS) |
| Python | 3.6+ | For build scripts |
| ADB | latest | From Android SDK platform-tools |

### On the device

- **Lume Pad 2 or Nubia Pad 2** (Lume Pad-class — has a Leia 3D display + lightfield hardware)
- **Developer options enabled** (Settings → About → tap Build Number 7 times)
- **USB debugging enabled** (Settings → Developer options)
- **Leia Display Service** + **Leia Face Tracking Service** pre-installed (factory image)

Verify:
```bash
adb devices
# Should show your device as "device" (not "unauthorized")
```

## Step 1: CNSDK setup (plug-in repo only)

> This step happens in your [`displayxr-leia-plugin`](https://github.com/DisplayXR/displayxr-leia-plugin)
> checkout, **not** the runtime repo — the runtime APK builds without
> CNSDK in scope (see the plug-in-split note at the top). If you only
> need the runtime APK, skip to Step 2; CNSDK is pulled in when you
> build the plug-in's `libdxrp050_leia_cnsdk.so`.

The plug-in's CMake build expects CNSDK as an extracted release tree; point `CNSDK_ROOT` at it. Minimum **0.10.54** — 0.7.28 predates the loader architecture the plug-in compiles against and fails at runtime with "Missing required service: InterlacingService".

### Fetch CNSDK

> The public `leiainc.github.io` copy is stuck at **0.7.28 and no longer
> works**. Fetch a current build from the private `LeiaInc/CNSDK` repo
> (needs LeiaInc org read access) — this is the same source CI uses:
```bash
gh release download v0.10.61 -R LeiaInc/CNSDK -p 'cnsdk-android-*.zip'
unzip cnsdk-android-*.zip -d cnsdk
```

Result: `cnsdk/` contains
```
cnsdk/
  VERSION.txt                                       # e.g. "0.10.61"
  android/
    sdk-<ver>.aar                                   # Java glue + the two transitive .so
  include/leia/{common,device,headTracking,sdk}/    # C headers
  lib/arm64-v8a/
    libleiaCore-loader.so                           # the shim the plug-in DT_NEEDEDs
    libleiaSDK-jni.so                               # Java<->native bridge
  share/cmake/CNSDK/                                # find_package(CNSDK CONFIG) target
```

The `.gitignore` already excludes `/cnsdk/`, so don't commit it.

**CNSDK is a build-time dependency, not a redistributable engine.**
`libleiaCore-loader.so` is a shim: at runtime it builds a `DexClassLoader`
over the on-device package `com.leialoft.display.config`, reads its
`nativeLibraryDir`, and `dlopen`s `libleiaCore-impl.so` **from there**. The
real core, face tracking and per-device calibration live on the device — the
same relationship Windows has with an installed `LeiaSR_runtime.dll`. What
must ship in the APK is only the shim plus the AAR's Java glue, because
Android has no system-wide search path for third-party natives. See
[ADR-038](../adr/ADR-038-android-vendor-plugin-ships-in-the-runtime-apk.md).

Never republish the CNSDK zip: Leia's Creator Toolkit licence permits
distribution "as incorporated into your Products" (§3) but forbids
distributing the materials standalone (§4b).

### Other CNSDK versions

The build reads `cnsdk/VERSION.txt` and substitutes it into the AAR path, and
`find_package(CNSDK 0.10.54 ...)` enforces the floor via the SDK's own
`CNSDKConfigVersion.cmake`. The runtime APK's gradle AAR lookup falls back
through `sdk-faceTrackingInApp-<ver>.aar` → `sdk-faceTrackingService-<ver>.aar`
→ `sdk-<ver>.aar`, so newer packagings work without code changes.

## Step 2: Configure `local.properties`

Create or edit `local.properties` in the repo root:
```properties
# Android SDK location
sdk.dir=C:/Users/<you>/AppData/Local/Android/Sdk          # Windows
# sdk.dir=/Users/<you>/Library/Android/sdk                # macOS
```

## Step 3: Build the runtime APK

```bash
./gradlew :src:xrt:targets:openxr_android:assembleDebug

# APK output:
# src/xrt/targets/openxr_android/build/outputs/apk/debug/openxr_android-debug.apk
```

### APK version stamps — `versionName` / `versionCode` (#1379)

Both stamps are derived from `git describe` in
`src/xrt/targets/openxr_android/build.gradle`. **The clone must have the `v*`
tags** — a shallow or `--no-tags` fetch now *fails the build* with an explicit
message instead of silently stamping a bare SHA and a null `versionCode`
(which is what v2.14.0 shipped, #1226).

```bash
git fetch --tags        # if `git describe --tags --match 'v[0-9]*'` finds nothing
```

**`versionName`** = `git describe --tags --dirty --match 'v[0-9]*'` — `vX.Y.Z`
on the release commit itself, `vX.Y.Z-N-g<sha>` after it, `-dirty` appended for
an uncommitted tree. `--tags` is load-bearing: DisplayXR release tags are
**lightweight** (`git tag`, not `git tag -a` — see `.claude/skills/release/SKILL.md`
Phase 2.1) and bare `git describe` walks only *annotated* tags. Without it every
APK from v2.14.5 to v2.16.14 named itself `v2.14.5-<n>-g<sha>` while being built
from a v2.16.x commit.

The runtime `.so` inside the APK reports the same release: its `runtimeName` tag
is the same describe as `versionName` (minus `-dirty`), and its
`xrGetInstanceProperties` `runtimeVersion` is that describe's `X.Y.Z`
(`cmake/DisplayXRVersion.cmake`; before #1790 it said `1.6.0` in every APK).
build-android.yml's "Inspect APK" step checks the `.so` for that string.

**`versionCode`** is positional arithmetic over
`git describe --tags --long`, *not* string concatenation:

```
code = major × 100,000,000     (≤ 20)
     + minor ×   1,000,000     (≤ 99)
     + patch ×      10,000     (≤ 99)
     + commits                 (≤ 9999)
```

Every field is strictly narrower than its weight, so ordering by `code` **is**
lexicographic ordering by `(major, minor, patch, commits)` — monotonic forever.

| release | `versionCode` | note |
|---|---|---|
| `v2.14.5-291` | `214,500,291` | **old** format; what retail units carry today |
| `v2.16.12-291` | `216,120,291` | > the floor ⇒ upgrades in place |
| `v2.16.14-4` | `216,140,004` | |
| `v2.99.99-9999` | `299,999,999` | worst case in the v2 series |
| `v3.0.0-0` | `300,000,000` | beats every possible v2 value |
| `v20.99.99-9999` | `2,099,999,999` | absolute max — under `Integer.MAX_VALUE` (2,147,483,647) *and* Google Play's 2,100,000,000 cap |

Two hard constraints the scheme satisfies:

1. **Monotonic vs the field.** Android refuses downgrades, and installed units
   report `214500291`. Anything ≤ that would make in-place upgrade impossible,
   once, irreversibly, on every pad already out there.
2. **No overflow.** `versionCode` is a signed 32-bit int. The *old*
   `"%02d%01d%01d%05d"` format used **minimum** field widths, so a two-digit
   minor or patch widened the string: `v2.16.12-291` rendered as the 11-digit
   `"02161200291"` = 2,161,200,291 > `Integer.MAX_VALUE`. `Integer.parseInt`
   threw, a bare `catch (ignored) { return null }` swallowed it, and the APK
   would have shipped with an **empty** `versionCode`. This is why adding
   `--tags` alone was not the fix, and why making release tags annotated is not
   one either — it feeds the same real numbers into the same overflow.

Field widths that don't fit (major > 20, minor/patch > 99, commits > 9999) fail
the build loudly. `getVersionCode()` never returns null.

**Verifying an APK:**

```bash
$ANDROID_HOME/build-tools/34.0.0/aapt2 dump badging path/to.apk | head -1
# package: name='org.freedesktop.monado.openxr_runtime.out_of_process'
#          versionCode='216140004' versionName='v2.16.14-4-gdcd9c22e8' ...

# on device
adb shell dumpsys package org.freedesktop.monado.openxr_runtime.out_of_process \
  | grep -E 'versionCode|versionName'
```

`scripts/android_version_code.py` is a host-side twin of the gradle arithmetic
(`--selftest` runs its unit tests; `--describe <str>` / `--git <repo>` compute a
code or name). CI's *Inspect APK* step runs the selftest, reads the stamps back
out of the **built APK** with `aapt2 dump badging`, and fails if the
`versionCode` is empty, non-numeric, ≤ `214500291`, or disagrees with the
arithmetic — the same prove-it-from-the-artifact pattern as the CNSDK
loader ↔ plug-in pair gate.

### Build variants

There is **one** runtime APK (#1031). The `inProcess` / `outOfProcess` product
flavors are gone: the merged build carries both the in-process native compositor
and the service + satellite slots, and each app lands on one or the other at
`xrCreateInstance`. So the only axis left is debug vs release.

| Variant | Use case |
|---------|---------|
| `debug` | Everything — first-time bring-up, single app, multi-app, weave. **Use this.** |
| `release` | Performance testing / production |

### Which deployment does my app get?

**In-process by default** — the app's own process hosts the compositor and the
vendor display processor (ADR-036 D2, Architecture A). An app opts into the IPC
path, where the runtime service hands it a satellite compositor process (ADR-036
D3, Architecture C), by any one of:

| Opt-in | How | Notes |
|---|---|---|
| Env / sysprop | `XRT_FORCE_MODE=ipc`, or `adb shell setprop debug.dxr.force_ipc 1` | Overrides everything, both directions — `XRT_FORCE_MODE=native` forces back in-process. `1` is device-wide, so unset it when you are done; name packages instead to target one app (below). |
| Manifest | `<meta-data android:name="com.displayxr.force_ipc" android:value="true"/>` | The per-app switch. Pair with `com.displayxr.satellite_slot` to pin a slot. |
| Capability | enable `XR_DXR_weave` | Present-owners (the browser, `weave_client_vk_android`). Weave lives only in the service compositor, so this is automatic — no configuration. |
| Adopted socket | `ipc_client_connection_adopt_fd()` or `DXR_IPC_FD=<n>` | Embedders with no `Context` (Chromium's GPU process, #1056). |

**Targeting one app without rebuilding it** (#1277 P2). `debug.dxr.force_ipc`
also takes an allow-list of process names, so a *shipped, unmodified* APK can be
routed onto the service:

```bash
adb shell setprop debug.dxr.force_ipc com.displayxr.modelviewer            # one app
adb shell setprop debug.dxr.force_ipc 'com.displayxr.modelviewer,com.displayxr.mediaplayer'
adb shell setprop debug.dxr.force_ipc 'com.displayxr.*'                    # prefix
adb shell setprop debug.dxr.force_ipc ''                                   # back to normal
adb logcat -d | grep 'Hybrid mode:\|force_ipc'                             # confirm which arm ran
```

Names are matched against `/proc/self/cmdline` — the package for a normal
process, `<pkg>:dxrN` for a satellite slot, which also matches its package.
Separators are `,`, `;`, space or tab; a trailing `*` is a prefix. Property
values are capped at 92 characters, so a long list needs prefixes. If the
process name cannot be read the list matches **nothing** — it never widens to
the whole device.

`ro.dxr.force_ipc` takes the same allow-list and is the OEM/device-policy tier
(read-only property, set by the device build, not settable by adb on a locked
device). It deliberately **refuses** the device-wide `1`/`*` forms: a device-wide
deployment decision is exactly what ADR-036's Gradle-flavor merge removed. The
`debug.` property wins over it, and `XRT_FORCE_MODE` wins over both.

### Migrating an existing app to the merged runtime

Before #1031 every app on the device was pushed out of process, because the
installed `outOfProcess` flavor left it no choice. In-process is now the
default, so an app that was never ported to Architecture A gets the in-process
path for the first time — and if it is not ready for it, that shows up as a
`xrCreateSession` failure rather than a graceful fallback.

The known failure shape, seen with the `native_app_glue` demos (`android_main`
render thread, no first-class Activity/surface binding): the vendor core loader
aborts under CheckJNI with a **null jobject in `GetObjectClass`**, inside
`libleiaCore-loader.so` reached from `leia_cnsdk_create` →
`leia_dp_factory_cnsdk` → `comp_vk_native_compositor_create` →
`oxr_session_populate_vk_native`. The app has no Activity-typed Context to hand
the vendor Java glue in its own process. This is the Architecture-A gap noted
in ADR-036 D2 Amendment 1, not a regression — those apps simply never ran
in-process before.

Until such an app is ported (real `XR_DXR_android_surface_binding`, an Activity
the runtime can reach — the `cube_handle_vk_android` shape), keep it on the IPC
path with one line in its own manifest:

```xml
<application>
    <meta-data android:name="com.displayxr.force_ipc" android:value="true" />
</application>
```

That is a per-app change in the app's repo; it needs nothing from the runtime
and does not affect any other app on the device.

Check which one an app got:

```bash
adb logcat -d | grep "Hybrid mode:"
# "using in-process native compositor"  -> Architecture A
# "... forcing IPC ..." / "using IPC/service compositor" -> Architecture C
adb shell ps -A -o PID,NAME | grep :dxr   # satellites, one per IPC client
```

### The queue-lock layer ships in the client AAR (#1919)

The DisplayXR client AAR (`DisplayXR-Client-<ver>.aar`, attached to every
runtime `v*` release — the library Android apps already depend on for the
runtime wake/broker visibility) also carries
`jni/arm64-v8a/libVkLayer_DXR_queue_lock.so`, the per-queue Vulkan layer from
#1905.

**Why it has to ride in the app.** On Adreno, unsynchronised `vkQueue*` calls
from the app and the runtime corrupt the GSL context timestamp; the layer
serialises them. Only a layer sits in the app's dispatch chain, and Android's
Vulkan loader only looks for layers on the **app's own** library search path
(plus the debug-only paths below). A copy inside the runtime APK is invisible
to a shipped app. When the layer is live, the vk_native compositor's marker
handshake (`vkGetQueueLockMarkerDXR`) auto-enables mid-frame fills (#1910), so
the weave refreshes at panel rate instead of app rate. When it is absent,
everything still works, just at app rate. The AAR copy is built from the same
commit, NDK and flags as the runtime APK's, and CI asserts the two are
byte-identical.

**What an app must do: depend on the AAR, nothing else.** The runtime's
`xrCreateVulkanInstanceKHR` (`XR_KHR_vulkan_enable2`) appends
`VK_LAYER_DXR_queue_lock` to the app's layer list itself, and retries without
it if the loader cannot find it.

- Do **not** enable the layer yourself, ship a manifest or JSON for it, or
  rename the `.so`. The loader discovers it by the `libVkLayer*.so` file name.
- An app on `XR_KHR_vulkan_enable` (v1) creates its own `VkInstance`, so the
  runtime cannot inject the layer. That app must add `VK_LAYER_DXR_queue_lock`
  to `ppEnabledLayerNames` itself, or move to enable2.
- The layer is `arm64-v8a` only, like the runtime. Other ABIs simply do not get
  it.
- Letting your build strip it, as it strips any other native lib, is fine.

**Uncompressed native libs (`extractNativeLibs=false`, AGP's default
`useLegacyPackaging false`).** AOSP supports this: verified in `android11-release`,
`android13-release`, `android14-release` and `main`. `LoadedApk.makePaths()` adds
both `nativeLibraryDir` and `<base.apk>!/lib/<abi>` to the class loader's
library search path. `GraphicsEnvironment.setupGpuLayers()` appends that whole
search path to the layer path "in all cases" (outside the debug gate). The
loader's `DiscoverLayersInPathList()` walks `apk!/` zip paths and accepts
entries that are **stored and page-aligned**, which is how AGP packages
uncompressed libs. It then opens them through the app's linker namespace. What
is *not* verified is the exact OEM builds our devices run. If a device does not
find the layer with uncompressed libs, the fallback is to extract them:

```gradle
android { packagingOptions { jniLibs { useLegacyPackaging true } } }
// equivalently: <application android:extractNativeLibs="true"> in the manifest
```

(The DisplayXR demos already set `useLegacyPackaging true`.)

**Verify.**

```bash
unzip -l app-release.apk | grep VkLayer
#   lib/arm64-v8a/libVkLayer_DXR_queue_lock.so
adb logcat -d | grep -E "DXR-queue-lock|#1905: mid-frame fill"
#   DXR-queue-lock: VK_LAYER_DXR_queue_lock: device 0x... registered, lock scope per-queue
#   #1905: mid-frame fill ON — auto: VK_LAYER_DXR_queue_lock is live on this device ...
```

If you see `#902: VK_LAYER_DXR_queue_lock not found by the Vulkan loader —
retrying without` followed by `mid-frame fill OFF — auto: ... absent`, the
layer did not reach the app's lib path. Check the APK listing first, then
`extractNativeLibs`. `setprop debug.dxr.midframe_fill 0|1` forces the policy
either way for A/B testing.

**Apps without the AAR (userdebug only).** The runtime APK also carries the
layer, so a debug setup can load it into any app from there:

```bash
adb shell settings put global enable_gpu_debug_layers 1
adb shell settings put global gpu_debug_app <app.package>
adb shell settings put global gpu_debug_layers VK_LAYER_DXR_queue_lock
adb shell settings put global gpu_debug_layer_app org.freedesktop.monado.openxr_runtime.out_of_process
# undo: for k in enable_gpu_debug_layers gpu_debug_app gpu_debug_layers gpu_debug_layer_app; do adb shell settings delete global $k; done
```

This path is debug-gated (`GraphicsEnvironment.debugLayerEnabled()` requires a
debuggable build or app). It is a test path, not a delivery path. Background:
`docs/roadmap/vk-late-weave-queue-serialization.md` §7.

## Step 4: Build the test app APK

```bash
# Switch to the test-app branch
git checkout feat/cube-handle-vk-android-frame-loop

./gradlew :test_apps:cube_handle_vk_android:assembleDebug

# APK output:
# test_apps/handle/cube_handle_vk_android/build/outputs/apk/debug/cube_handle_vk_android-debug.apk
```

The test app does loader init → `xrCreateInstance` → `xrGetSystem` → `xrCreateVulkanInstanceKHR` → `xrCreateVulkanDeviceKHR` → `xrCreateSession` → per-view swapchains → frame loop with red/blue clear color. It's the canonical OpenXR-runtime smoke test.

## Step 5: Install on device

```bash
adb uninstall org.freedesktop.monado.openxr_runtime.out_of_process 2>/dev/null
adb uninstall com.displayxr.cube_handle_vk_android 2>/dev/null

adb install -r src/xrt/targets/openxr_android/build/outputs/apk/debug/openxr_android-debug.apk
adb install -r test_apps/handle/cube_handle_vk_android/build/outputs/apk/debug/cube_handle_vk_android-debug.apk
```

Verify the runtime is registered:
```bash
adb shell pm list packages | grep monado
# package:org.freedesktop.monado.openxr_runtime.out_of_process

adb shell dumpsys package org.freedesktop.monado.openxr_runtime.out_of_process | grep -A3 OpenXR
# Should show org.khronos.openxr.OpenXRRuntimeService
# and SoFilename=libopenxr_displayxr.so
```

### Re-grant the overlay permission after EVERY reinstall

`SYSTEM_ALERT_WINDOW` ("display over other apps") is a **special app-op
permission**: it is never granted at install time, and an `adb uninstall` +
`adb install` **drops** any previous grant. The runtime needs it for **overlay
mode** (#558) — the service-owned `TYPE_APPLICATION_OVERLAY` that see-through
apps (`displayxr-demo-avatar`) weave into.

```bash
adb shell appops set org.freedesktop.monado.openxr_runtime.out_of_process SYSTEM_ALERT_WINDOW allow
# verify: should print "SYSTEM_ALERT_WINDOW: allow"
adb shell appops get org.freedesktop.monado.openxr_runtime.out_of_process SYSTEM_ALERT_WINDOW
```

`scripts/build-android.sh install` now does this for you; the manual command is
for the hand-installed / released-APK case. **Symptom when it's missing:** a
see-through app renders on a **BLACK** background and nothing else looks wrong —
the 3D weave keeps working, so it is easily mistaken for a transparency
regression in the runtime or the demo. Confirm with:

```bash
adb logcat | grep SURFACE_FMT
# lost grant : ... compositeAlpha=0x8 transparent=0 overlay=0
# granted    : ... compositeAlpha=0x8 transparent=1 overlay=1
```

## Step 6: Smoke test

See `android-bringup-checklist.md` for the full A→B→C→D procedure. Quick check:
```bash
adb shell am start -n com.displayxr.cube_handle_vk_android/android.app.NativeActivity
adb logcat -s cube_handle_vk_android:V DisplayXR:V leia:V monado:V
```

Expected log markers:
```
android_main entered
xrInitializeLoaderKHR -> XR_SUCCESS
xrCreateInstance -> XR_SUCCESS
Runtime: "DisplayXR" v...
xrGetSystem(...) -> XR_SUCCESS
xrCreateSession -> XR_SUCCESS
Bring-up chain complete
frame 60
frame 120
...
```

## Multi-app testing (satellite compositor processes)

Two or more DisplayXR apps weave at the same time on Android either **in-process**
(each app hosts its own compositor and vendor core — the default since #1031) or
**out-of-process**, where the runtime hands an IPC client its own **satellite
compositor process** — `MonadoServiceSlot0..3`,
declared with `android:process=":dxr0"` … `":dxr3"`, assigned by a broker in the runtime's main
process (ADR-036 D3, #1031; mechanism in
[`service-architecture.md` §7a](../architecture/service-architecture.md)). Nothing needs
enabling: any out-of-process client gets a satellite, and the fifth concurrent app falls back to
the single main-process service. Since #1031 the two deployments coexist on one device — see
"Which deployment does my app get?" above for how an app lands on each.

**Build a second copy of the cube** (same source, different `applicationId`, so two clients can
be installed at once):
```bash
./gradlew :src:xrt:targets:openxr_android:assembleDebug
./gradlew :test_apps:cube_handle_vk_android:assembleDebug                      # A
./gradlew :test_apps:cube_handle_vk_android:assembleDebug -PdxrAppIdSuffix=b   # B → ....b
```
Both cubes run **in-process** by default. To put one of them on a satellite instead
(the mixed case), force just that package:
```bash
adb shell am start -n com.displayxr.cube_handle_vk_android.b/....MainActivity  # in-process
adb shell setprop debug.dxr.force_ipc com.displayxr.cube_handle_vk_android.b  # that one goes IPC

```
(The two builds write the same APK path, so copy A aside before building B. On a host with a
system cJSON — `brew install cjson` — add `-PdxrForceVendoredCjson`; see #496.)

**Run them side by side:**
```bash
scripts/android-sidebyside.sh                 # freeform, left = A, right = B
scripts/android-sidebyside.sh --kill          # tear down apps + satellites first
scripts/android-sidebyside.sh --no-stage      # let the first app take the relayout bounce
```
The script SIGSTOPs each app until its task bounds are final, so no window is resized after its
OpenXR session is live, and prints one status line per app: task, window frame, satellite pid and
`:dxrN`, the broker's decision verbatim, whether that satellite is presenting, its content mode,
and its swapchain surface format.

**Checking slot assignment by hand:**
```bash
adb logcat -s dxr-slot-broker            # acquire/release decisions + occupancy
adb shell ps -A -o PID,NAME | grep :dxr  # one process per live client
adb shell setprop debug.dxr.slot 2       # dev pin: every client asks for slot 2
adb shell setprop debug.dxr.slot -1      # back to broker-assigned
```
An app can also pin itself with `<meta-data android:name="com.displayxr.satellite_slot"
android:value="N"/>`. Both are only *preferences* — the broker still decides, so two apps
pinning the same slot cannot collide.

**Raising the slot count.** `dxrSatelliteSlots` in `src/xrt/ipc/android/build.gradle` (default 4)
is the single source of truth: it generates the `MonadoServiceSlotN` classes. Add the matching
`<service android:name=".MonadoServiceSlotN" android:process=":dxrN"/>` entries to that module's
`AndroidManifest.xml` — `:src:xrt:ipc:checkSatelliteSlotManifest` fails the build if you forget.
Each extra live satellite costs ~30–60 MB and one GPU context.

### Workspace overlay mode (one shared surface, #1006)

The opt-in alternative to satellites: a verified workspace controller composites every IPC
client that joins after it into its own fullscreen surface, through one display processor
(ADR-036 D4; contract in `docs/specs/runtime/workspace-controller-registration.md`). The test
controller is `test_apps/workspace/workspace_controller_android`; it must be signed with the
**same key as the runtime** (build both on one box), or set
`debug.xrt.DXR_ALLOW_UNVERIFIED_CONTROLLER 1`.

```bash
./gradlew :test_apps:workspace_controller_android:assembleDebug
adb shell setprop debug.dxr.force_ipc 'com.displayxr.cube_handle_vk_android*'
adb shell am start -n com.displayxr.workspace_controller_android/android.app.NativeActivity
adb shell am start -n com.displayxr.cube_handle_vk_android/.MainActivity      # joins the overlay
adb shell am start -n com.displayxr.workspace_controller_android/android.app.NativeActivity  # back in front
adb logcat | grep -E '#1006|dxr-workspace|dxr-slot-broker|shared (surface|display processor)'
adb shell setprop debug.dxr.test_controller.mode 0   # controller asks for 2D (1 = 3D)
adb shell setprop debug.dxr.test_controller.active 0 # end the overlay; per-window resumes
```

A Leia device needs the Leia variant built as **release** (the released plug-in is built with
`NDEBUG`; a debug runtime logs `vk_bundle ABI mismatch` and refuses its DP, so nothing weaves).

## Troubleshooting

**Before chasing a runtime bug, check the platform underneath it.**
`scripts/android-oem-probe.sh` (`--list` for the sub-checks, `--only r6` for one)
is a read-only, one-minute adb probe of the platform asks in
[`docs/specs/vendor/oem-android-platform-requirements.md`](../specs/vendor/oem-android-platform-requirements.md)
— 1:1 panel pixels in a mini window, container-scale visibility, the runtime
service's process/freezer policy, ADPF hint sessions — and it prints the device,
Android version, panel geometry and CNSDK loader stamps as a header, which is
also the fastest way to capture an environment for a bug report.

### Build fails: "No CNSDK AAR found"

The Gradle build expects the CNSDK release tree at `cnsdk/` in the repo root. Re-read Step 1.

If you have CNSDK but a different version, edit `cnsdk/VERSION.txt` to match the AAR filename.

### Build fails: "Eigen3Config.cmake not found"

The Gradle `unpackEigen` task auto-downloads Eigen 3.4.0 and writes a header-only config. If you have Eigen locally, set `eigenCMakeDir=/path/to/cmake` in `local.properties`.

### Build fails: "cmake target target_instance not found"

Should be fixed by `fix/cmake-android-target-guards`. If you see this on an old branch, rebase onto a branch that includes that fix.

### APK installs but runtime not discovered

```bash
adb shell dumpsys package org.freedesktop.monado.openxr_runtime.out_of_process \
    | grep -A10 OpenXRRuntimeService
```

Should show:
```
filter:
  action: org.khronos.openxr.OpenXRRuntimeService
meta-data:
  org.khronos.openxr.OpenXRRuntime.SoFilename = libopenxr_displayxr.so
  org.khronos.openxr.OpenXRRuntime.MajorVersion = 1
```

If `SoFilename` shows `libopenxr_monado.so` instead, your branch predates day-3 part 2 (`9271ebd29`). Rebase onto a branch that includes the rename.

### Black screen / no 3D interlacing

1. Check Leia Display Service is running:
   ```bash
   adb shell dumpsys activity services | grep -i leia
   ```
2. Check CNSDK initialization in logcat:
   ```bash
   adb logcat | grep -iE "leia|cnsdk|interlacer"
   ```
3. Verify the runtime DP factory succeeded:
   ```bash
   adb logcat | grep "Leia CNSDK DP created"
   # Should log: "Leia CNSDK DP created (atlas mode)"  (or "(self-submitting, per-tile blit + CNSDK weave)" on per-tile-blit branches)
   ```

### See-through app (demo-avatar) renders on a BLACK background

The weave is fine; overlay mode is off. Almost always the runtime package lost
`SYSTEM_ALERT_WINDOW` on a reinstall — see *Re-grant the overlay permission*
under Step 5. Check the gate in order:

```bash
# 1. the permission (the usual culprit)
adb shell appops get org.freedesktop.monado.openxr_runtime.out_of_process SYSTEM_ALERT_WINDOW
# 2. the app's opt-in: its manifest must carry
#    <meta-data android:name="com.displayxr.overlay_mode" android:value="true"/>
adb logcat | grep -E "canDrawOverOtherApps|creating service overlay"
# 3. what the compositor actually built
adb logcat | grep -E "SURFACE_FMT|set_transparent_background|alpha-gate"
```

A healthy overlay session logs `canDrawOverOtherApps (overlay mode) = true`,
`connect: overlay mode — creating service overlay`, `transparent=1 overlay=1`,
and `Leia CNSDK DP: alpha-gate pipeline ready`.

### Low frame rate with an idle-looking GPU: the clock never ramps (#1917)

ADPF hint sessions are **unsupported** on the Lume phone and the NP02J (Android 13, Adreno 740): `dumpsys performance_hint` reports `HAL Support: false`, so every app logs `ADPF: createSession failed` (the line now carries `APerformanceHint_getPreferredUpdateRateNanos` — `-1` confirms the HAL, `>0` would mean our arguments). Without hints the msm-adreno-tz governor parks the GPU near **220 MHz** (floor 124.8, max 680) at ~50% busy; pinning 680 MHz gave the model viewer +60% fps, while `cmd power set-fixed-performance-mode-enabled` changed nothing.
Experiment knob, default **off** until measured: `adb shell setprop debug.dxr.sustained_perf 1` makes `MonadoView` request `Window.setSustainedPerformanceMode(true)` on the host Activity (one WARN line reports supported / applied / Activity class; service-owned overlays skip it).
**App rule:** keep **≥2 frames in flight**. A strictly serialised submit → `vkWaitForFences` → submit loop never looks busy to the governor and runs the GPU at about a third of its max clock. The full rule (one submit per frame, no per-frame drains or command-buffer allocation), the shared `dxr::VkFrameRing` helper and the lint check: [INV-4.10](../guides/displayxr-app-rules.md) in the app-authoring rules.

### Device not found by ADB

```bash
adb kill-server && adb start-server
```

If using USB-C: try a different cable/port. If wireless: `adb connect <device-ip>:5555` with developer-options wireless debugging on.

### vkCreateAndroidSurfaceKHR fails

The Vulkan native compositor needs `VK_KHR_android_surface`. The runtime enables it; if creation still fails, check the device's Vulkan driver reports it via `adb shell dumpsys SurfaceFlinger | grep -i vulkan`.

## Architecture on Android

```
OpenXR App (Vulkan)              ← cube_handle_vk_android test app
       |
  OpenXR Loader for Android
  (libopenxr_loader.so, bundled by app)
       |  (binds via org.khronos.openxr.OpenXRRuntimeService intent)
       |
  DisplayXR Runtime APK
  (libopenxr_displayxr.so)
       |
  Vulkan Native Compositor (VK_KHR_android_surface, ANativeWindow)
       |
  CNSDK Display Processor (self_submitting, atlas mode)
       |
  leia_interlacer_vulkan_do_post_process()
       |
  Leia Display (interlaced lightfield output)
       |
  Leia Face Tracking Service (head position via leia_core_get_primary_face)
```

The runtime APK registers as an OpenXR runtime service via `org.khronos.openxr.OpenXRRuntimeService`. The Khronos OpenXR loader (bundled with the test app via the `openxr_loader_for_android` Maven AAR) discovers it at `xrCreateInstance` time.

## Related runtime issues

- [#125](https://github.com/DisplayXR/displayxr-runtime/issues/125) — CNSDK Vulkan display processor
- [#127](https://github.com/DisplayXR/displayxr-runtime/issues/127) — Vulkan compositor Android support
- [#130](https://github.com/DisplayXR/displayxr-runtime/issues/130) — `XR_DXR_android_surface_binding`
- [#131](https://github.com/DisplayXR/displayxr-runtime/issues/131) — Android CI workflow
- [#133](https://github.com/DisplayXR/displayxr-runtime/issues/133) — Gradle build integration
- [#134](https://github.com/DisplayXR/displayxr-runtime/issues/134) — Android test app (`cube_handle_vk_android`)
