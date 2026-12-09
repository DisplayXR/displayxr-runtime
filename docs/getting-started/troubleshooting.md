# Troubleshooting

Field-tested fixes for the problems most likely to bite you when running a DisplayXR
app on real hardware. Each entry is **symptom → cause → fix** — find the symptom you're
seeing and work down.

Every issue here has been reproduced and fixed on real hardware; the fixes are proven,
not speculative.

---

## Step 0 — Always run the self-test first

Before chasing anything else, run the headless self-test. It exercises the real
plug-in-discovery and display-processor path **without a compositor, GPU, or window**, so
it tells you in seconds whether the runtime itself is healthy:

```
"C:\Program Files\DisplayXR\Runtime\displayxr-cli.exe" selftest
```

A healthy run ends with `:: SELF-TEST PASSED` and asserts a display device exists, a
vendor plug-in is active (with a matching ABI), and the display dimensions are valid —
*valid* meaning **equal to the mode the adapter is actually scanning out**
(`EnumDisplaySettingsW`), not merely non-zero. Two checks carry that (#1201):

- `display_dims` fails when the plug-in's pixel size differs from the panel's current
  mode, and names the ratio when it is a round scaling step
  (`reported 2560x1440 px but \\.\DISPLAY1 is 3840x2160 — exactly 150% scaling`).
- `dpi_awareness` fails when the process is not per-monitor DPI aware, because a
  DPI-unaware process is handed virtualised coordinates and none of its geometry can be
  trusted. This one fires even at 100% scaling, where the numbers coincide and
  `display_dims` cannot see the problem.

A third check exists for the same reason — a green PASS that answers the wrong question
(#1212):

- `vendor_dp` fails when a **better-ranked plug-in was present at discovery and failed to
  load**, so the runtime silently fell back to a worse one (in practice the vendor-neutral
  sim-display). `active_plugin` cannot express this: it passes for *any* plug-in that wins
  discovery, which is why an Android device whose vendor plug-in had rotted against the
  ABI gate used to report a passing self-test over a black screen. The detail line names
  the rejected plug-in, its ProbeOrder and why it was rejected — an ABI mismatch says so
  explicitly.

  **A plug-in that loads and then declines its probe is not a failure** and never trips
  this check: declining is the correct answer on hardware that plug-in does not serve, so
  a dev box with a vendor plug-in registered but no panel attached stays green. Likewise
  a machine that legitimately has only sim-display: absence of a better-ranked candidate
  never fails.

**The single most useful diagnostic split:** the runtime ships a hardware-free
**sim-display** plug-in alongside the real vendor plug-in. Force each and compare:

```
displayxr-cli.exe dp use sim-display   &&  displayxr-cli.exe selftest   :: no camera/hardware
displayxr-cli.exe dp reset             &&  displayxr-cli.exe selftest   :: real vendor plug-in
```

- **Both pass** → the runtime is fine; your problem is in the app or the compositor path.
- **`sim` passes but the vendor plug-in hangs or fails** → the runtime is fine; the
  problem is **below the runtime** — the vendor SDK, the display hardware, or something in
  your environment (see *App hangs at startup*, below). Do **not** reinstall the runtime;
  it isn't the cause.
- **Both hang/fail** → runtime or install problem (see *Failed to initialize OpenXR*).

**One-shot support report.** `displayxr-cli.exe report` gathers everything below into one
JSON document — the CLI's version and git tag, the OS name and build, whether it ran
elevated, the `status --json` snapshot (and, when the service was not reached, why:
`status_fetch.reason`), the `info --json` dump (GPU adapters with their driver versions),
the OpenXR `ActiveRuntime` chain (`runtime status --json`), the installed components (the
installers' version markers — the Leia SR platform runtime and the DisplayXR Browser named
out — and `catalog list --installed --json`), every provider class's `list --json`
(versions, licence state), and the newest logs with their last ~200 lines. It needs no
elevation and works with the service down.

```
displayxr-cli.exe report --json > dxr-report.json          :: one document, log tails embedded
displayxr-cli.exe report --zip "%USERPROFILE%\Desktop\dxr-report.zip"   :: + the log files themselves
```

`--zip` writes `report.json` plus the newest service, browser and app logs, and the
satellite hosts' stdout / stderr files (`DisplayXR_conversion-host_<id>.stderr.log` and its
rotated `.stderr.log.1`, kind `host_stderr`: where a conversion provider's own messages,
such as a fall back to the CPU, land; they are served first from a 512 KB share, so a
busy service log cannot crowd them out), newest first,
5 MB in all: the log that crosses the limit keeps its newest lines and older ones are left
out (`report.json` lists every log with `included_bytes` / `truncated`). Everything is
redacted before it leaves the process: the profile path becomes `%USERPROFILE%`, the
user and machine names `<user>` / `<host>`, and anything that looks like a key or token
(the value after `token=`, `password:`, `licence_key=`, `Bearer `, a long base64/hex run
after `key=`, well-known token shapes) becomes `<redacted>`. Settings of type `secret` are
never printed in the first place. The DisplayXR Dashboard's **Copy report** (the JSON, to
the clipboard) and **Save report…** (the zip) run the same verb.

`displayxr-cli.exe info` prints a fuller dump for bug reports: runtime version/git tag,
plug-in ABI, the active plug-in's identity and display info, and the Windows
`ActiveRuntime` value. Its `panel mode:` and `DPI aware:` lines are the evidence behind
the `pixels:` line above them — quote all three when reporting a resolution.

On a hybrid iGPU/dGPU machine, `info`'s **`GPU topology`** section (and the matching
one-line `weave placement:` WARN **every** session logs — D3D11, D3D12, the service,
Vulkan and OpenGL alike) tells you whether the weave runs on the adapter that scans out
the panel or has to cross adapters to reach it, and when it does not, a
`split=0 reason=<token>` naming why. The split is ON by default since #918 Phase 3;
`DXR_WEAVE_ON_SCANOUT=0` is the kill switch. See
[Adapter selection](../reference/adapter-selection.md#checking-where-the-weave-actually-runs).

**Which runtime DLL actually loaded?** Every `xrCreateInstance` logs it. Open the newest
log in `%LOCALAPPDATA%\DisplayXR\` (named `DisplayXR_<exe>.<pid>_<timestamp>.log`) and
search for `loaded from:` — that's the authoritative path.

---

## App hangs at startup / freezes right after "Created Leia 3D display"

**Symptom.** An app (or `displayxr-cli selftest` with the real vendor plug-in) launches,
the log reaches the line where the 3D display is created, and then it **hangs forever**
with the process pinned near 0% CPU. `dp use sim-display` + `selftest` **passes**, so the
runtime is healthy.

**Cause — a VPN or endpoint-security tool has injected a Winsock LSP.** Some VPNs and
security suites install a **Winsock Layered Service Provider (LSP)** — a DLL that Windows
loads into *every* process that touches the network and that hooks all socket traffic. The
vendor display SDK opens a small loopback connection to its local service; when that
connection's worker thread is tangled in the LSP's hook, the SDK's context teardown blocks
forever waiting to join the thread. The result is a hard deadlock at session-create that
takes down every DisplayXR app on the machine.

This has been confirmed with **Astrill VPN** (its `ASProxy64.dll` LSP), and the same class
of failure applies to any LSP-injecting product — some enterprise antivirus, Cisco
AnyConnect-style clients, and other "transparent proxy" VPN modes.

Why it's easy to misdiagnose: a plain loopback connection still *connects* (the deadlock is
in thread teardown, not the connect), there's no kernel driver to find, and stopping the
VPN's background service or disconnecting it does **not** remove a DLL that's already
injected.

**Diagnose.** Check the Winsock catalog for third-party providers:

```
netsh winsock show catalog | findstr /i "asproxy proxy lsp"
```

Standard Windows entries are all `MSAFD ...`. Any provider path pointing at a VPN/AV
install directory is a third-party LSP and a prime suspect. To be certain, capture a stack
of the hung process — a thread parked in `_Thrd_join` inside the vendor SDK's context
destructor, with the VPN's proxy DLL also loaded, is the signature.

**Fix.** Remove the LSP and reboot:

```
netsh winsock reset      :: elevated; restores the default Winsock catalog
```

Then **restart the computer** (required — already-running processes keep the injected DLL
until reboot). After the reboot the LSP no longer injects and DisplayXR apps start
normally.

**Keep it from coming back.** The VPN's transparent-proxy mode (e.g. Astrill's "OpenWeb")
re-registers the LSP whenever it's enabled, and some clients re-register it on launch. To
avoid a relapse:

- Use the VPN only in **tunnel modes** (OpenVPN / WireGuard / StealthVPN), which route
  through a virtual network adapter and do **not** install an LSP.
- If you don't need the proxy mode, leave it off, or set the VPN's helper service to
  **manual** start so it can't silently re-register.
- After ever connecting the VPN, spot-check with the `netsh winsock show catalog` command
  above; if the LSP is back, reset + reboot again.

---

## "Failed to initialize OpenXR" / app can't find the runtime / no display found

**Symptom.** The app exits immediately reporting it can't initialize OpenXR, or the runtime
reports `XRT_ERROR_DEVICE_CREATION_FAILED`.

**Causes & fixes:**

- **Another OpenXR runtime took the key.** This is the single most common cause, and
  `displayxr-cli selftest` names it directly — the `active_runtime` check fails with
  `HIJACKED — apps resolve to '<their manifest>'`. `ActiveRuntime` is one machine-wide
  value with exactly one winner, so *any* runtime installed after DisplayXR simply
  overwrites it and every DisplayXR app silently starts loading that one instead. Fix
  from an elevated prompt:

  ```bat
  displayxr-cli runtime list        :: everything on the box, and who holds the key
  displayxr-cli runtime activate    :: take it back
  displayxr-cli runtime restore     :: hand it back to whoever had it
  ```

  Use `runtime list` rather than another vendor's switcher: it sweeps the filesystem as
  well as the registry, so it also finds runtimes that grabbed `ActiveRuntime` without
  ever registering in `AvailableRuntimes` — which a registry-only switcher cannot show
  you, including when that runtime is the one currently active.

- **The 64-bit and 32-bit views disagree.** 32-bit apps read
  `HKLM\Software\WOW6432Node\Khronos\OpenXR\1\ActiveRuntime`, a *different* value. An
  installer that writes only one view leaves the box running two different runtimes
  depending on app bitness. `displayxr-cli runtime status` prints both and flags the
  mismatch (`--json` for the same as a document: `chain[]`, `effective`, `conflicts[]`);
  `runtime activate` writes both.

- **A per-user value is shadowing the machine one.** `HKCU\...\Khronos\OpenXR\1\ActiveRuntime`
  outranks `HKLM`, so a stale per-user value makes a machine-wide installer look like it had
  no effect. `runtime status` flags it; `runtime activate` clears it.

- **A SteamVR (or other OpenXR runtime) uninstall blanked the key.** Uninstalling another
  OpenXR runtime can clear `ActiveRuntime` instead of restoring the previous one. Re-point
  it at `DisplayXR_win64.json` with `displayxr-cli runtime activate`, or re-run the bundle
  installer — which re-asserts the registration even when it skips every component as
  already current.

> **Do not use `DisplayXRSwitcher.exe`.** It was retired in #378 and is swept by the
> installer, but an upgraded box may still have the orphaned binary in
> `C:\Program Files\DisplayXR\Runtime`. It lists only runtimes registered in
> `AvailableRuntimes`, so it cannot see — and will not report — a competing runtime that
> took the key without registering. `displayxr-cli runtime` replaces it.

- **No display processor is registered (from-source / dev installs).** On Windows, vendor
  and sim display plug-ins are discovered **only** from the registry
  (`HKLM\Software\DisplayXR\DisplayProcessors`). A packaged install registers one
  automatically; a hand-built runtime does not. If `selftest` reports no active plug-in,
  install the runtime bundle (which registers a display processor), or — for dev builds —
  register one manually (see *Building* → dev-iteration notes).

---

## 3D doesn't weave — the image is flat and the active plug-in is `sim-display`

**Symptom.** Apps launch and `selftest` **passes**, but the picture is flat 2D with no
weaving, and `displayxr-cli info` reports `active plug-in: id=sim-display` even though the
vendor plug-in is installed and its key exists under
`HKLM\Software\DisplayXR\DisplayProcessors`.

**Cause — the vendor SDK isn't reachable on `PATH`, so the plug-in never loads.** The
vendor plug-in DLL links its platform's DLLs, which live in the vendor platform's own
install directory and resolve at load time through the `PATH` entry that the *vendor
platform* installer adds. If they can't be found, `LoadLibrary` fails, the loader logs a
**warning** and falls through to the next plug-in by probe order — the hardware-free
`sim-display`. Nothing reports an error; you just silently get 2D.

Two ways in:

- **The vendor platform was never installed.**
- **The vendor platform was installed *after* DisplayXR.** `PATH` is captured in a
  process's environment block when that process starts. `displayxr-service.exe`
  auto-starts at logon and is long-lived, so it keeps the *pre-install* `PATH` and keeps
  failing the load — even though a freshly-started process would succeed.

**Diagnose.** Open the newest log in `%LOCALAPPDATA%\DisplayXR\` and search for
`plugin loader:`:

```
plugin loader:   <id>: LoadLibrary(...) failed (err=126).
```

`err=126` is `ERROR_MOD_NOT_FOUND` — a *dependency* DLL is missing, i.e. the vendor
platform isn't on `PATH`. (A different error code points elsewhere; an ABI rejection logs
a version mismatch instead, not a load failure.)

**Fix.**

1. Install the vendor platform runtime.
2. Restart the service so it picks up the new `PATH` — or just reboot:

```
taskkill /IM displayxr-service.exe /F
explorer.exe "C:\Program Files\DisplayXR\Runtime\displayxr-service.exe"
```

(Relaunch via `explorer.exe` so the service runs **non-elevated**, matching how it starts
at logon.)

3. Re-run `displayxr-cli.exe selftest` and confirm the active plug-in is the vendor one.

You do **not** need to reinstall DisplayXR — discovery is registry-driven at
`xrCreateInstance`, so the plug-in is adopted as soon as its dependencies resolve.

**If the `DisplayProcessors\<vendor>` key is missing entirely,** the plug-in was never
installed: the end-user meta-installer auto-selects the vendor component only when it
detects the vendor platform on disk at startup, and installing the platform later does not
retroactively add it. Re-run `DisplayXRBundle-*.exe` (ARP → *Modify*) and tick the vendor
component, or run its standalone installer — which requires only the DisplayXR runtime.

---

## Plug-in refused: `REFUSING unverified binary` / `UNTRUSTED` (ADR-054 N4b)

**Symptom.** `displayxr-cli selftest` fails (or an app falls back to `sim-display`,
or finds no display processor at all) and the log has one ERROR line per refused
DLL:

```
plugin loader:   leia-sr: REFUSING unverified binary C:\...\DisplayXR-LeiaSR.dll — unsigned and not allowlisted (to allow: Trust\Allowlist\<sha256>) (enforcing; Trust\Enforce = 0 opts out, ADR-054 N4b).
```

`displayxr-cli dp list` / `input list` / `conv list` show the row with
`provenance=unverified` and `UNTRUSTED`; `selftest --json` has the same under
`plugins[].provenance` / `provenance_reason`.

**Cause — the provenance gate enforces by default on Windows.** A component
binary must be Authenticode-signed (any trusted root) or have its SHA-256 under
`HKLM\Software\DisplayXR\Trust\Allowlist`. Released installers satisfy this
(signed release, or the installer writes the row for what it ships). What trips
it:

- **A dev-built DLL registered before the gate existed, or rebuilt since.** Every
  rebuild is a new digest. Re-run `scripts\register_dev_plugin.bat …` (elevated) for
  the DLL — it registers *and* allowlists — or `scripts/push-runtime-pf.sh`, which
  allowlists everything it copies into Program Files.
- **`DXR_ALLOW_DEV_PLUGIN_PATHS=1` set, but the process is elevated.** The dev
  override is deliberately refused on an elevated host (an admin prompt, an
  installer-restarted service, a CI runner). Allowlist the file instead, or run the
  app from a normal prompt.
- **A vendor installer that ships unsigned builds and writes no row.** The vendor's
  bug: its installer must write the row (vendor onboarding guide §5), or ship signed.

**Fixes, most to least specific.**

1. Write the row the log names: `reg add HKLM\Software\DisplayXR\Trust\Allowlist /v <sha256> /t REG_SZ /d "why" /f /reg:64` (get the digest with `certutil -hashfile <dll> SHA256`), then restart the service.
2. Re-run the component's installer (released installers write their rows).
3. Opt out for this box, one release only: `reg add HKLM\Software\DisplayXR\Trust /v Enforce /t REG_DWORD /d 0 /f /reg:64` — the gate goes back to audit (logs `unverified`, loads anyway). Delete the value to enforce again.

---

## Vulkan app crashes immediately on launch

**Symptom.** A Vulkan-backed app crashes at or just after startup (often a null-pointer
dereference deep in Vulkan dispatch), while D3D apps run fine.

**Cause.** A stray `vulkan-1.dll` on the system (dropped next to an app, or a second Vulkan
loader on the `PATH`) collides with the real Vulkan loader — two loader images fight over
dispatch and one resolves to null.

**Fix.** Remove the stray `vulkan-1.dll` so only the system Vulkan loader
(`C:\Windows\System32\vulkan-1.dll`) is in play. Check the app's own folder and any
directory you've added to `PATH`.

---

## Panel stuck in 3D after an app crashed

**Symptom.** An app crashed (rather than exiting cleanly) and the panel is still latched in
3D / weaving mode, indefinitely. Every place you would naturally look is clean:

```
> displayxr-cli clients
service: connected, workspace_mode=off, clients=1
id    pid     class          name                             session  io
6     6676    DIAG           displayxr-cli                    ---      y  (self)
```

No app client, `workspace_mode=off`, and `displayxr-cli selftest` passes. The service is
idle and healthy — because it is not the thing holding the panel.

**Cause.** The `SwitchableLensHint` lives in the **SR platform** (`SRService.exe`), not in
the DisplayXR runtime. A clean app teardown releases it; an access violation never does, so
the platform keeps the lens enabled with no owner left to release it. For an **in-process**
app (`_handle` class — every standalone demo) the runtime service was never involved at
all: the app process created the display processor itself, and the only code that could
have released the hint died with the app.

**What does NOT fix it — try neither of these first:**

- **Restarting `displayxr-service` does nothing.** The runtime never held the hint. This is
  the first instinct and it is wrong.
- **Killing orphaned app processes does nothing** — there are none; the app is already gone.

**Fix.** Restart the SR platform services, elevated. Stop `displayxr-service` first so it is
not holding an SR context across the restart, then bring it back:

```bat
taskkill /IM displayxr-service.exe /F
net stop "SR Eye Tracker"  &  net stop "SR Service"
net start "SR Service"     &  net start "SR Eye Tracker"
start "" "C:\Program Files\DisplayXR\Runtime\displayxr-service.exe"
```

Bring the service back **non-elevated** (`start ""` from a normal prompt, or via
`explorer.exe`) — it is the on-demand orchestrator for the shell and the WebXR bridge, and
leaving it down or elevated breaks those until next logon.

> If you are measuring anything after this, treat the panel as a fresh baseline: a latched
> lens is exactly the kind of state that makes a later run look inexplicably different.

Tracked as [#1205](https://github.com/DisplayXR/displayxr-runtime/issues/1205).

---

## 3D is wrong after an unattended reboot (panel asleep at logon) until the service is restarted

**Symptom.** After a reboot nobody was sitting at (Windows Update overnight is the classic),
every IPC client — the browser, shell apps — gets wrong view poses / flat or mis-converged 3D,
and restarting `displayxr-service.exe` by hand fixes it instantly. The service log
(`%LOCALAPPDATA%\DisplayXR\DisplayXR_displayxr-service.exe.<pid>_*.log`) shows the boot-time
plug-in query failing and a later client falling over the stale cache:

```
[ERROR] [leiasr_query_recommended_view_dimensions] Failed to query SR recommended dimensions within 2.0 seconds
[WARN]  [leia_hmd_create] Created Leia 3D display: 3840x2160 px, 0.3440x0.1940 m ... (geometry from hardcoded defaults)
...
[WARN]  [ipc_try_get_sr_view_poses] ipc_try_get_sr_view_poses: get_display_dimensions FAILED, skipping SR poses
```

**Cause.** The service auto-starts at logon in the same second as the SR platform's own
session process, and the SR platform has no readiness signal: until it has read the panel's
serial (over the panel's USB/serial link — which is *down* while the panel sleeps) it reports a
placeholder "default display". The plug-in's startup query therefore fails (or, on a healthy
boot, needs 4–7 s the first budget doesn't cover), and older runtimes copied display info into
the service's `xrt_system_compositor_info` **once**, at startup, never asking again — so the
service carried 0/fallback geometry for the life of the process, even though the panel was
identified the moment someone woke it. The SR side of the timeline is in
`C:\ProgramData\Simulated Reality\Server\Log\SRService*.txt` ("Device is suspending on Monitor
Power Event" right after boot, "Device resumed" when the panel wakes) and
`C:\ProgramData\Simulated Reality\Applications\SR Session\Log\` ("Active display changed to
default display" → later "Active display changed to serial number: …").

**Fix.** Self-healing on current runtimes: the service re-asks the plug-in on every client
connect *and* about once a second while the geometry is still unknown, and re-applies it once
the panel is identified — look for `display info refreshed from plug-in after startup` in the
service log within ~1 s of the plug-in's own "re-derived after late SR identification" line,
whether or not a new client connects (#1721). Clients that connected *before* that line keep
the per-mode tiling snapshot they were created with until they reconnect (their head geometry
itself is already correct). On older runtimes, or if that line never appears while the panel is
demonstrably awake, restart the service (non-elevated):

```bat
taskkill /IM displayxr-service.exe /F
start "" "C:\Program Files\DisplayXR\Runtime\displayxr-service.exe"
```

To reproduce deliberately: `net stop "SR Service"` (elevated), start `displayxr-service.exe`,
`net start "SR Service"`, wait for the SR Session log to show the serial-number line, and expect
the `display info refreshed` WARN within ~1 s of it with no client connected; a client connected
afterwards gets correct poses and tiling.

---

## Eye tracking doesn't work, or the app hangs waiting for tracking

**Symptom.** 3D looks wrong / doesn't follow your head, tracking never engages, or the app
stalls during tracking warm-up. (This is distinct from the VPN hang above — here the SDK
connects but the *tracking hardware* never delivers data.)

**Note the two cameras.** These displays have a dedicated **infrared tracking camera**
(e.g. "SpatialLabs Tracking Camera") that is **separate** from any regular webcam. A
working webcam feed does **not** mean the tracking camera is healthy — check the tracking
camera specifically.

**Causes & fixes:**

- **Cold-boot USB enumeration failure.** The tracking camera intermittently fails to
  enumerate on a cold boot. A **reboot** usually brings it back.
- **Device disabled (Device Manager "Code 22").** If the tracking camera shows a device
  error, open Device Manager, and **disable then re-enable** it (or reboot). This clears
  the disabled state.
- **A Windows update broke the camera pipeline.** A camera/imaging (IPU) driver regression
  from a Windows Update can stop the tracking camera from streaming. Roll back the offending
  update or update the imaging driver.
- **Verify with the vendor's own tools.** The vendor's dashboard/diagnostic app is the
  quickest way to confirm live eye tracking independent of DisplayXR. If it works there but
  not in an app, the tracking hardware is fine and the problem is elsewhere.

---

## Samsung Odyssey 3D: the panel stays 2D, or the 3D colours are wrong at 60 Hz

The Samsung Odyssey 3D (e.g. the G90XF) is a common DisplayXR panel, and two of its
**on-screen-menu (OSD) settings** can defeat 3D while every piece of software reports
success. Check both before debugging the runtime or the plug-in. Both apply to every OS
and every app, because the monitor itself decides.

**1. "3D PC selection" must match the video port the computer is on.**

- **Symptom.** The panel never switches to 3D: the app weaves and eye tracking works, but
  the image stays flat. Power-cycling or unplugging the other cable doesn't help.
- **How to recognise it.** The DisplayXR side looks healthy: the log shows the vendor DP
  weaving and fresh eye positions. The vendor service keeps re-requesting the lens. LeiaSR's
  SR Service logs `LensSwitchBehavior: switching the lens mode to enable three-dimensional
  viewing` about once a second, indefinitely. The board accepts the command, but the
  monitor's firmware holds the lens off.
- **Fix.** In the Odyssey's OSD, set **3D PC selection** to the input the computer is
  connected to (the HDMI or the DisplayPort input). The lens switches within a second; no
  restart is needed.
- **Watch out when swapping units.** The setting is per monitor, so it is the first thing
  to check on a newly connected unit.

**2. On HDMI, the input must be set to HDMI 2.0, not HDMI 1.4.**

- **Symptom.** 3D works, but the woven image is full of colour. This shows up at 4K
  **60 Hz**; at 30 Hz the colours are correct. Seen on Windows and macOS alike.
- **Cause.** In HDMI 1.4 mode the input can't carry full-colour (RGB) 4K60, so the signal
  arrives chroma-subsampled. Subsampling averages colour across neighbouring pixels, which
  destroys the per-subpixel view interleave the weave relies on.
- **Fix.** Set that HDMI input to **HDMI 2.0** in the Odyssey's OSD. If you can't, fall
  back to 4K at 30 Hz. DisplayPort doesn't have this limit and also allows refresh rates
  above 60 Hz.
- **macOS note.** Changing the HDMI mode re-enumerates the monitor, and macOS may bring it
  back **mirroring** the laptop. Turn mirroring off again in *System Settings → Displays*
  (the runtime handles the change live; ADR-047 Amendment 8).
- **How to judge it.** Use a woven left-white / right-black pattern with a fixed viewer
  rather than app content. On the macOS Metal path, set
  `DXR_DEBUG_ATLAS_PATTERN=lr_white_black`; with LeiaSR, also set
  `SR_SIMULATED_VIEWER="0,100,600,63"`. Each eye should see a clean white or a clean black.
  A colourful mix in both means the link is the problem, not the runtime.

---

## Wrong runtime loads, or `XR_RUNTIME_JSON` is ignored

**Symptom.** You set `XR_RUNTIME_JSON` to point at a specific (e.g. dev) runtime, but the
app loads a different one anyway.

**Cause.** The Khronos OpenXR loader **silently ignores `XR_RUNTIME_JSON` in elevated
(administrator) processes** and falls back to the machine-wide
`HKLM\Software\Khronos\OpenXR\1\ActiveRuntime`.

**Fix.** Launch the app from a **non-elevated** terminal, or point the machine's
`ActiveRuntime` at the runtime you want. Confirm which DLL actually loaded via the
`loaded from:` line in the log (see *Step 0*).

---

## Hand tracking reports unsupported even though a provider claimed the roles

**Symptom.** `displayxr-cli selftest` shows the provider claimed the hand-tracking
roles, but in an app `XrSystemHandTrackingPropertiesEXT.supportsHandTracking` is 0
and `xrCreateHandTrackerEXT` fails — and everything else (controllers, actions)
works.

**Cause.** An **implicit OpenXR API layer** is intercepting `XR_EXT_hand_tracking`
before it reaches the runtime. The usual culprit is the Ultraleap Gemini / LeapSDK
install, which registers `XR_APILAYER_ULTRALEAP_hand_tracking`
(`HKLM\SOFTWARE\Khronos\OpenXR\1\ApiLayers\Implicit` →
`C:\Program Files\Ultraleap\OpenXR\UltraleapHandTracking.json`). The layer
advertises and claims the extension itself, answers the system-properties query
from its *own* device detection (0 with no Leap camera), and never forwards any of
it to DisplayXR — so the runtime's parse never even sees the extension. Note the
selftest does NOT catch this: `displayxr-cli` talks to the runtime directly (no
OpenXR loader, so no layers), which is exactly why the two disagree.

**Fix.** Disable the layer for the process (each implicit layer JSON names its
`disable_environment` variable — for Ultraleap:
`set DISABLE_XR_APILAYER_ULTRALEAP_HAND_TRACKING_1=1`), or machine-wide by setting
the layer's registry value to 1. Keep the layer enabled only if you *want* Leap
hand tracking delivered by Ultraleap's layer instead of a DisplayXR input
provider.

---

## Leap hands come back left/right-swapped, or moving a hand sideways moves it in depth

**Symptom:** with the `ultraleap` input provider and a Leap Motion on the desk,
the left hand drives the right one, and a sideways move shows up as depth. The
Ultraleap Control Panel says Head-mounted mode even after you set Desktop.

**Cause:** Ultraleap's installer registers its own OpenXR API layer,
`XR_APILAYER_ULTRALEAP_hand_tracking`, as an **implicit** layer
(`HKLM`/`HKCU\Software\Khronos\OpenXR\1\ApiLayers\Implicit`). The Khronos
loader puts implicit layers in *every* OpenXR app, whichever runtime is active,
so it loads into DisplayXR apps (and the DisplayXR Browser) too, and each load
resets the Leap tracking service to Head-mounted mode. `displayxr-cli selftest`
runs without the loader, so it cannot see the layer act. It reads the
registration instead and prints `WARN: ULTRALEAP_OPENXR_LAYER` (never a
failure). `displayxr-cli info` and the provider's own log do the same.

**Fix:**
1. Set `DISABLE_XR_APILAYER_ULTRALEAP_HAND_TRACKING_1=1` in the **user**
   environment. This is the layer manifest's own `disable_environment` switch.
2. Close every OpenXR app that already loaded the layer (browsers included).
3. Set Desktop mode again in the Ultraleap Control Panel.

## Sampling a client window's Win32 state — key on the HWND the runtime names

When diagnosing "the app went dark / stopped weaving" with `IsWindowVisible`,
`IsIconic`, `GetWindowRect` or `DwmGetWindowAttribute`, sample the **HWND the
service log prints** (`hwnd=…` on the `presenter=` / `weave_bind_window` /
`init_client_render_resources` lines), not the process's `MainWindowHandle`.
Chromium and other multi-window apps have several top-level windows, and
`MainWindowHandle` returns whichever one Windows considers "main" — on one box
that was a normal, visible window while the runtime's presenter window
(`0x72041A`) was minimised. Reading `IsIconic = FALSE` off the wrong window
sent an investigation looking for a nonexistent move-and-resize (#1323).

Two related traps:
- A minimised window reports its rect as roughly `(-32000,-32000)`, 160×28
  physical. From a DPI-unaware PowerShell on a 250 %-scaled box that reads as
  `(-12800,-12800)`, 156×24. That is the standard minimised rect, not an
  off-screen park — check `GetWindowPlacement().showCmd == 2` before
  concluding anything from geometry.
- The compositor screenshot trigger (`%TEMP%\workspace_screenshot_trigger`) is
  read just before `Present()` on both service render paths — the direct
  single-client path (`pipeline_default_policy_render()`) and the
  compose/shell path (`multi_compositor_render()`) — and writes **two** files:
  `%TEMP%\workspace_screenshot.png`, the presenter's back buffer **post-weave**
  (read from the output adapter, so it is what the panel scans out — sized to
  the presenter, i.e. the app window for a windowed client), and
  `%TEMP%\workspace_screenshot_atlas_<views>_<cols>x<rows>.png` (e.g.
  `_atlas_2_2x1.png`), the composed atlas **pre-weave**. Glob
  `workspace_screenshot*.png`, not a fixed name. Before concluding anything
  from a missing file, grep the service log: `#73 diag: wrote …` /
  `capture_frame: … written=0x…` mean the PNGs exist under a name you did not
  look for; `workspace_screenshot: post-weave dump SKIPPED — …` means the
  compose path had nothing woven that tick and deliberately did not dump a
  stale buffer. If none of those lines is there and the pipeline is not
  presenting — which is exactly the state you are usually diagnosing — the
  trigger produces **no file at all**. Fall back to a desktop
  `CopyFromScreen`, and treat "no screenshot appeared" as a datum (the
  pipeline is idle), not as a capture failure. The trigger works with the
  weave-on-scanout split engaged; a post-weave PNG showing a plain 2D view
  with the view-cone halo means no viewer was tracked at that instant, not a
  capture fault.

## Installer or bundle fails with "exited with code 6" (or a bare "code 2")

**Symptom.** The runtime installer, or the bundle running it, stops with *"DisplayXR
Runtime installer exited with code 6. Aborting bundle."* Runtime installers before
v2.21.5 gave a bare **code 2** in the same situation. It usually happens on one machine
while the same bundle installs fine elsewhere.

**Cause.** A running program still has `DisplayXRClient.dll` loaded, and the installer
refuses to replace it rather than leave the client and service on different builds
(#1268). Every OpenXR application loads that DLL, including ones nobody thinks of as
OpenXR apps. On the machine behind #1733 it was **Google Chrome's WebXR helper
process**, which keeps the runtime loaded after the WebXR page that started it has
closed. Unity or Unreal editors and DisplayXR demos left open do the same.

The installer closes only what it owns: the service, anything running from the runtime
folder, the DisplayXR Browser, and (from v2.21.5) any Chromium browser's WebXR helper.
It never force-closes your other programs.

**Fix.**
- **Run interactively** (double-click the runtime installer). It names the programs
  holding the DLL and offers to close them normally, to check again after you have
  closed them yourself, or to cancel. Nothing is changed until the DLL is free.
- **Silent runs** (`/S`, as the bundle does) exit with code 6 and record the program
  names in the registry:
  ```
  reg query "HKLM\Software\DisplayXR\Runtime" /v LastInstallBlockers
  ```
  Close those programs and run the installer or bundle again. The value is cleared on
  the next successful install.
- **Unattended deploys** can add `/CLOSEAPPS` to a silent run. The installer then asks
  the holders to close normally, once, and continues if they did.
- To see the holders yourself from an admin prompt: `tasklist /m DisplayXRClient.dll`.

## An app's Ctrl+Space (or Ctrl+Shift+Space) does nothing — the workspace hotkey took it

**Symptom.** A keyboard shortcut works in an app until DisplayXR is installed, then pressing
it does nothing in the app (and may open the workspace controller instead). Typical
victims of the old default: Blender's *Toggle Maximize Area* (Ctrl+Space), IDE / editor
completion, the Windows IME switch.

**Cause.** The service's workspace **launch hotkey** is a low-level keyboard hook, so it
sees the combo before any application and consumes it while no workspace controller is
running. Until 2026-10-26 the default was **Ctrl+Space**; it is now **Ctrl+Shift+Space**.
A box that never changed the setting picks up the new default when the runtime is
upgraded. A box where someone explicitly set `Ctrl+Space` (by hand, or later through the
CLI or dashboard) keeps it — that is treated as a user choice.

**Check.** `displayxr-cli workspace list` prints each controller's launch hotkey and
whether it is the `default` or a `user` setting. The tray's Workspace submenu shows the
same combo (greyed *Launch hotkey: …* line).

**Fix.** Pick a combo your apps do not use, or none:

```
displayxr-cli workspace set <id> --hotkey ctrl+shift+f9   # any combo
displayxr-cli workspace reset <id>                        # back to the default (Ctrl+Shift+Space, auto)
displayxr-cli workspace set <id> --no-hotkey              # no hotkey; launch from the tray or 'workspace launch'
```

or use the DXR Dashboard (*Components* → workspace controller → *Launch*). A running
service applies the change immediately. The workspace controller itself (e.g. the
DisplayXR Shell) claims its own toggle chord only while it is running. Spec:
`docs/specs/runtime/workspace-controller-registration.md` §*Launch settings*.

## After an upgrade every app fails: "client library version … does not match service version …" (Linux)

**Symptom.** Right after upgrading DisplayXR, every service client (the browser, the
workspace controller, any `XRT_FORCE_MODE=ipc` app) fails to start, and its log says
`DisplayXR client library version vB does not match service version vA`. `displayxr-cli`
says *a DisplayXR service is running, but it is version vA and this displayxr-cli is vB*
and shows a headless snapshot.

**Cause.** A `displayxr.service` that was already running when the package was upgraded
keeps running the old binaries, and the client/service version gate refuses every client of
the new version. Since #2811 the runtime `.deb`'s postinst restarts a running user service
in every logged-in session (`/usr/lib/displayxr/bin/displayxr-restart-service`), and the
tarball's `install.sh` stops it before copying. Older packages did neither, and an install
run with `DXR_NO_SERVICE_RESTART=1` skips it on purpose.

**Fix.**

```bash
systemctl --user restart displayxr.service
```

Clients that were attached to the old service carry the old client library and must be
relaunched too.

## Still stuck?

Make a support report and open an issue on the
[runtime repo](https://github.com/DisplayXR/displayxr-runtime/issues):

```
displayxr-cli.exe report --zip dxr-report.zip
```

Attach `dxr-report.zip`: it holds the redacted `report.json` and the newest
`%LOCALAPPDATA%\DisplayXR\DisplayXR_*.log` files (see *One-shot support report*, above).
In the DisplayXR Dashboard, **Save report…** does the same.
