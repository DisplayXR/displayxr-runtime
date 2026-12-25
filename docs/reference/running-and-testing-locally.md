# Running and testing locally

Moved here from `CLAUDE.md`, which keeps only the rules every session needs and points here for the rest.

## Running without installing
```bash
# Linux / macOS
XR_RUNTIME_JSON=./build/openxr_displayxr-dev.json ./your_openxr_app
```
```cmd
:: Windows — non-elevated terminal (see caveat)
_package\run_cube_handle_d3d11_win.bat
```
**Elevated-terminal caveat:** the bundled Khronos `openxr_loader.dll` (1.1.38 and 1.1.43) silently ignores `XR_RUNTIME_JSON` in elevated/admin processes and falls back to `HKLM\Software\Khronos\OpenXR\1\ActiveRuntime`. Use a non-elevated terminal, or push the rebuilt DLL to Program Files.

**In-process D3D11 weaves through the hub by default on a cross-adapter (hybrid) box (#2317 step 2, ADR-059).** A plain window-bound `_handle` D3D11 session presents from `comp_hub_d3d11` (on one adapter too since ADR-059 Amendment 4, with DIRECT ingress — on one GPU no in-process route copies a frame by default; a session that still does logs `SAME-ADAPTER BRIDGE`); `DXR_HUB=0` is the kill switch back to the tier's own legs (for A/B and oracle native arms — an old recipe that leaves `DXR_HUB` unset for its "native" arm now measures the hub). Each session logs one `hub placement: hub=1 … | hub=0 reason=<token>` line. **In-process D3D12 on a hybrid box follows since #2375** (the #1264 reroute onto the same hub, `reason=hybrid_reroute_default_on`); `DXR_SPLIT_D3D12_HYBRID_REROUTE=0` is its per-route kill switch back to the own-legs #918 split, and `DXR_HUB=0` kills it too unless the route knob is set. **In-process OpenGL follows the D3D11 rule** (window-bound sessions on the hub by default on both topologies, `DXR_HUB=0` back to the GL compositor's own legs, `hub placement: hub=0 reason=disabled_by_env`); a GL session the hub cannot carry (`hosted_window`, `transparent_background`, `shared_texture_session`, `gl_no_luid`, `gl_no_interop`, …) stays on its own legs, and a Local2D / zones / authored-mask frame retires it mid-session (`planes_unsupported_gl`).

**Which DLL loaded?** Every `xrCreateInstance` logs a WARN line near the top of `%LOCALAPPDATA%\DisplayXR\DisplayXR_<exe>.<pid>_<ts>.log` — search `loaded from:` for the authoritative path. Full dev-iteration reference: `docs/getting-started/building.md`.

After a rebuild, push binaries to `C:\Program Files\DisplayXR\Runtime` with **`scripts/push-runtime-pf.sh`** — never hand-copy. A *partial* copy (e.g. service exe updated, client DLLs not) arms a time bomb: the client↔service git-tag gate rejects every `xrCreateInstance` from the moment the service next restarts, and every app goes black with no obvious cause. The script copies the full set (excluding the shell + preserving the installed MCP adapter), verifies both tags match, and restarts the service immediately so a mismatch can never lie dormant. Only run the installer when the installer itself changed.

**From-source builds need a registered display processor (Windows).** Windows plug-in discovery is **registry-only** (`HKLM\Software\DisplayXR\DisplayProcessors`) — there's no adjacent-dir / `XRT_PLUGIN_SEARCH_PATH` fallback like POSIX has. `build_windows.bat` builds the sim-display plug-in DLL but does **not** register it, so a pure from-source runtime finds no DP and `xrt_instance_create_system` fails (`XRT_ERROR_DEVICE_CREATION_FAILED` / app "Failed to initialize OpenXR"). Register the freshly-built (ABI-matched) plug-in once, from an **elevated** prompt:
```bat
scripts\register_dev_plugin.bat            REM dev sim-display (fallback, no hardware)
scripts\register_dev_plugin.bat leia C:\path\to\DisplayXR-LeiaSR.dll   REM dev Leia plug-in (ProbeOrder 50)
scripts\register_dev_plugin.bat list       REM displayxr-cli dp list
```
A from-source runtime that's **ahead of the released ABI** will ABI-reject an *installed* (released) vendor plug-in — register your **dev-built** plug-in instead. (POSIX dev builds don't need this: the loader finds plug-ins next to the runtime.)

## Headless diagnostics (`displayxr-cli`)
`displayxr-cli` runs the runtime **without a compositor/GPU/window** — it exercises the real plug-in discovery + display-processor path in-process (`target_instance_no_comp`), so it's the fastest way to check "did the runtime start, find a DP, and get sane display info?" without launching an app.
- `displayxr-cli selftest` — asserts a DP-backed head device exists, a vendor plug-in is active (the loader rejects ABI-mismatched plug-ins, so this *is* an ABI check), and display dims are **proven** — equal to `EnumDisplaySettingsW`'s current mode, not just non-zero — plus that the process is per-monitor DPI aware (#1201; every DisplayXR executable embeds `src/xrt/targets/common/dpi_aware.manifest`, and an unaware process reads DPI-virtualised geometry). Strict exit code; this is what the CI gate runs.
- `displayxr-cli status [--json]` — the ADR-051 display status snapshot: one row per screen (claim, native vs desktop mode, metres, roles, live tracking, bound DPs, warnings as data) plus the live windows; from the service over DIAG IPC when reachable (non-elevated on Windows), else headless and labelled `source: headless`. `status --watch [--interval ms] [--json]` holds one DIAG connection and prints only when the service's `topology`/`status` generation moves (one NDJSON line per change with `--json` — what the DXR Dashboard and MCP `get_status_snapshot` consume).
- `displayxr-cli dp use <id> --screen <key>` — per-screen display-processor preference (per-user, no admin; `--machine` = HKLM): e.g. sim-display on one Leia panel, leia-sr on the other. Keys from `dp list` / `displays --claims` (`<PNP>-<PROD>-<SERIAL>[@DISPLAYn]`); `dp reset --screen <key>|all`. A running service re-probes at once: a secondary screen's segment DP follows live, the primary screen at the next session (display-dashboard §12). On the primary screen only the weaving DP moves: its 3D-mode table (`dp mode list`, `mode_3d`) stays the head device's (active plug-in's) even after a restart, and `mode_3d.reason` says so; only a global `dp use <id>` changes it (ADR-066 C1.3).
- `displayxr-cli report [--json] [--zip <path>]` — the one-click support report: `status` + `info` + `runtime status --json` + install markers (Leia SR platform, DisplayXR Browser) + `catalog list --installed` + every `<class> list --json` + the newest logs, built in-process and **redacted** (profile path, user, host, keys/tokens); `--zip` adds the log files, newest first, 5 MB in all. Pure half (redaction, budget, zip) in `cli_report.c`, unit-tested by `tests_cli_report`.
- `displayxr-cli info` — bug-report dump: runtime version/git-tag, plug-in ABI, active plug-in identity + display info (dims, viewer, eye-tracking modes), and the Windows `ActiveRuntime` value.
- `displayxr-cli catalog <list|show|install|uninstall|update|outdated> [--json]` — the DisplayXR Catalog (ADR-064), a thin front end over the install engine `dxr-get` (it holds no catalog, signature or download logic; the engine's exit codes pass through, plus 60 = no engine, 61/62/63 = did not start / timed out / unexpected output, 64 = not from this CLI, 65 = engine not trusted for an elevated start). Windows and Linux (ADR-064 step 5, #2961; macOS exits 60). `install`/`uninstall`/`update` hand every item to the engine in one call and start **the engine** elevated (one UAC prompt per command; Linux: one pkexec prompt, or run it as root with sudo) only for items that answered 50, only from a terminal or with `--elevate`, and only when the engine is trusted: on Windows `dxr-get.exe` Authenticode-signed by a first-party signer (the list in `src/xrt/targets/get/get_signers.h`), on Linux `dxr-get` a root-owned file only root can replace (the `.deb`'s `/usr/lib/displayxr/bin/dxr-get`); exit 65 otherwise; `--allow-unsigned-engine` is for dev builds, which CI's unsigned binaries are. On Linux the engine installs `installer.kind: deb` assets with `apt-get`, checks each asset's detached Ed25519 `<asset>.sig` against the publisher's `signers.linux-x86_64` (one first-party key, `ab667d39`, held by the signing provider; the model builder's `.deb` is the first Linux asset, and schema 2 is published, so a generator change merged to `main` goes live), and keeps receipts in `/var/lib/displayxr/catalog/`. The elevated engine's messages come back through a named pipe the CLI owns (`dxr-get --log-pipe <token>`; the engine takes no path to write to), and a several-item run whose per-item results cannot be read is refused (61) or reported as unknown (63), never guessed. **The runtime itself is never installed or updated from the CLI** (`--no-runtime` always; `install|update runtime` and `--allow-runtime` exit 64): `dxr-get.exe` runs from the directory the runtime installer must replace. The engine path is never taken from the environment. Reference: `docs/specs/runtime/dxr-get.md` § *displayxr-cli catalog*.
- `displayxr-cli runtime <status|list|activate|restore>` — the OpenXR runtime switcher (supersedes the retired `DisplayXRSwitcher.exe`, #378; an orphaned copy may still sit in Program Files on upgraded boxes — ignore it, the installer now sweeps it). `status` resolves the **full loader precedence chain** (`XR_RUNTIME_JSON` → HKCU → HKLM, × 64-bit/WOW6432Node) and flags each conflict; `list` enumerates every runtime on the box **including ones that never registered in `AvailableRuntimes`** (it sweeps the filesystem too — a registry-only switcher is blind to a competing runtime that grabbed `ActiveRuntime` without registering, which is exactly how a hijack goes undiagnosed); `activate [<manifest>]` writes **both registry views**, clears the HKCU shadow, and self-registers in `AvailableRuntimes`; `restore` hands the key back. **`selftest` fails with `active_runtime — HIJACKED` when another runtime holds the key** (absence never fails, so CI and from-source boxes stay green).

**ActiveRuntime is machine state the installers own, and re-asserting it is install-time only.** The runtime installer writes it (both views + `AvailableRuntimes`), and the **bundle re-asserts it unconditionally — including on the version-skip path**, because otherwise a repair run over an intact, current install never re-runs the runtime sub-installer and so never repairs a hijacked key (same failure shape as #1233: a registry marker is not evidence of correct state). DisplayXR deliberately does **not** re-assert at logon or on a timer — that is the SteamVR/Oculus land-grab pattern and it would break running a competing runtime on purpose. Detection + a one-click fix is the contract.

Both use registry discovery on Windows (so they pick up whatever plug-in is installed — Leia SR or sim-display), `XRT_PLUGIN_SEARCH_PATH` on POSIX.

## Simulating eye tracking without hardware
sim_display honestly advertises **no** eye tracking (per-mode `has_tracking=false`, `supportedModes=0`) — `displayxr-cli dp set sim-display TRACKING 1` (per user, next session; or `DXR_DP_SIM_DISPLAY_TRACKING=1` in the hosting process's env, which always wins) re-enables MANUAL_BIT + tracked 3D modes, and `TRACKING_PERIOD_MS` = N square-waves `is_tracking` to exercise tracking-loss edges + `XrEventDataEyeTrackingStateChangedDXR` (look for `OXR EVENT: Eye tracking state changed` WARN lines). Works in-process and via `XRT_FORCE_MODE=ipc`. The old `SIM_DISPLAY_FAKE_TRACKING=1` / `_PERIOD_MS` env names stay aliases for one release (N3c, ADR-054 decision 7 — every sim-display knob is now a setting: `dp options sim-display`). Contract: `docs/specs/vendor/eye-tracking-modes.md`; design: ADR-022.

**A moving viewer without hardware goes through the viewer-tracking provider class** (ADR-054 N6, spec `docs/specs/runtime/tracking-provider-discovery.md` §8): `displayxr-cli tracking set sim-tracking ENABLE 1` (or `DXR_TRACKING_SIM_TRACKING_ENABLE=1`) drives `xrLocateViews` from a scripted head (`SOURCE=script`, `SCRIPT=sweep|offset`), or with `SOURCE=webcam` from a real webcam face tracker (#1855, moved here from sim_display) that also publishes the camera-space block for calibration. The webcam needs a face estimator built in (`-DXRT_SIM_WEBCAM_ESTIMATOR=onnx`; the default build ships the stub and the provider declines). sim_display's own `WEBCAM_TRACKING` (legacy `SIM_DISPLAY_WEBCAM_TRACKING`) still works for **one release** as a deprecation alias over the same core — sim_display then tracks itself (OWN-like, MANAGED) and logs one WARN pointing to `sim-tracking SOURCE=webcam`.

**A stylus without hardware:** `sim-stylus` (MX Ink profile, dominant hand; `ENABLE 1`) scripts a pen (`MODE=draw|hover`) or, on Windows, `MODE=mouse` makes the desktop mouse the pen over the panel's monitor while Scroll Lock is on (`GATE=none` = always): left button = tip on the glass, PageUp/PageDown = hover height. Keys + settings: `displayxr-cli input options sim-stylus`, `docs/guides/input-provider-onboarding.md` §15.

## Windows test apps
`scripts\build_windows.bat test-apps` builds apps and generates run scripts in `_package/` that set `XR_RUNTIME_JSON` to the dev build.

| App | Run script |
|---|---|
| cube_handle_d3d11_win | `_package\run_cube_handle_d3d11_win.bat` |
| cube_hosted_d3d11_win | `_package\run_cube_hosted_d3d11_win.bat` |
| cube_handle_d3d12_win | `_package\run_cube_handle_d3d12_win.bat` |
| cube_handle_gl_win | `_package\run_cube_handle_gl_win.bat` |
| cube_handle_vk_win | `_package\run_cube_handle_vk_win.bat` |

**Forcing the IPC/service path (easiest way to exercise IPC without a workspace controller).**
By default `handle`/`hosted` apps run **in-process** (local compositor, app- or
runtime-owned window) — a running `displayxr-service.exe` does *not* by itself
make an app an IPC client. To put **any** existing app on the IPC path, start the
service and launch the app with `XRT_FORCE_MODE=ipc` (read by the runtime DLL):
```cmd
_package\bin\displayxr-service.exe                            REM D3D11 service compositor
set XRT_FORCE_MODE=ipc && test_apps\build\bin\cube_handle_d3d11_win.exe
```
The app then creates a `client_d3d11_compositor` (`server-creates-swapchain`
model), `is_service_mode` flips true, and `is_*_native_compositor` stays false —
so e.g. `xrCaptureAtlasDXR` routes through the IPC branch, not the in-process
one. (`XRT_FORCE_MODE=ipc` must be set process-level via the env, not the run
script, since the DLL has its own static-CRT environment block.)

**The service reads its OWN environment, not the client's.** Under forced IPC the
process doing the composition is `displayxr-service.exe`, which auto-starts from the
HKLM `Run` key with the *logon* environment — so any `DXR_*` knob you set on the
client (`DXR_LEGACY_CAMERA_RIG`, `DXR_ATLAS_CAPTURE_RAW_ALPHA`, `DXR_SPLIT_SAME_ADAPTER`,
…) silently does not reach it, and a forced-IPC CTS run is judged against the service's
default 60° rig while the client asked for 100°. Benign for a silhouette (QuadOcclusion),
wrong for anything judged on position or size (Subimage's grid, the gradient rects) — a
false FAIL there looks exactly like a compositor bug. To put a knob in the service, stop
it and relaunch it from a `.bat` that sets the env, via `explorer.exe <bat>` so it stays
Medium-integrity (an elevated harness's child would not match the clients). Same trap
class as the caveat above: a knob set on one process while another does the work. The
same holds for **sim_display's settings** (`DXR_DP_SIM_DISPLAY_*` / `SIM_DISPLAY_*`:
`OUTPUT`, `START_3D`, `FORCE_MODE`, …): in a client's environment they do not reach the
service's display driver — use `displayxr-cli dp set sim-display <KEY> <value>` and
restart the service.

## macOS test apps
Copy binaries to `_package/DisplayXR-macOS/bin/`. Generated `run_*.sh` set `XRT_PLUGIN_SEARCH_PATH=$DIR/lib/displayxr/plugins` so the dev tree's `DisplayXR-SimDisplay.dylib` (+ `200-sim-display.json`) is discovered without touching `~/Library/Application Support/`.

| App | Run script |
|---|---|
| cube_handle_vk_macos | `run_cube_handle_vk.sh` |
| cube_handle_metal_macos | `run_cube_handle_metal.sh` |
| cube_handle_gl_macos | `run_cube_handle_gl.sh` |
| cube_texture_metal_macos | `run_cube_texture_metal.sh` |
| cube_hosted_metal_macos | `run_cube_hosted_metal.sh` |
| cube_hosted_legacy_metal_macos | `run_cube_hosted_legacy_metal.sh` |

## Workspace controllers
A **workspace controller** is a separate process that owns the multi-app spatial workspace (window placement, focus, layouts, app launching) on top of the service's compose path. It is a *process contract over IPC*, not a component class (ADR-054 §2): it registers under `WorkspaceControllers\<id>` on Windows (HKLM) or as a per-user `WorkspaceControllers/<id>.json` manifest on macOS / Linux, and the service spawns it on demand. **This repo builds no controller binary and owns no specific workspace app** — the DisplayXR Shell is one registered controller, released as installers from `displayxr-shell-releases` (Windows, macOS, Linux); third-party verticals register the same way. Contract, discovery roots and lifecycle: `docs/specs/runtime/workspace-controller-registration.md`; an Android reference controller lives at `test_apps/workspace/workspace_controller_android`.

**Orchestration topology (who starts whom).** `displayxr-service` is the **always-on orchestrator** — on Windows it auto-starts at logon (`HKLM\…\Run\DisplayXR Service`) and runs as a tray daemon; on macOS a LaunchAgent starts it; on Linux it is socket-activated (`displayxr.socket`). *It* spawns the registered controller **on demand** via the configured hotkey, **Ctrl+Shift+Space** by default — Ctrl+Space until 2026-10-26, changed because the service's low-level hook beat every app that binds it; macOS: fixed Control+Shift+Space, Control not Command (`displayxr-cli workspace set <id> --hotkey …`, `workspace launch <id>`, `workspace list --json`; `src/xrt/targets/service/service_orchestrator.c`; POSIX: `posix_spawn("<binary> --service-managed")` with `DISPLAYXR_WORKSPACE_SESSION=1` in the environment). So the service is the long-lived root; the controller is an on-demand child. (**The WebXR bridge and its :9014 trampoline are gone** — retired with the bridge itself, #1180 / ADR-035 Amendment 1. `grep -rn 9014 src/` returns nothing; older notes describing that child are stale.) **Do not kill the service as part of test cleanup** — tearing down the controller + client apps is fine, but leaving the service down breaks on-demand orchestration until next logon (Windows: restart it non-elevated via `explorer.exe "…\displayxr-service.exe"`). A controller launched directly from a terminal may start the service itself as a *fallback*; that is the controller's behaviour, not the runtime's. Full as-built map incl. supervision gaps (no job objects on spawned children, #969): `docs/architecture/service-architecture.md`.

A controller's own launch flags, key bindings and launcher UI are that controller's documentation, not this repo's.
