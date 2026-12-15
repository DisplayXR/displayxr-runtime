# CLAUDE.md

Guidance for Claude Code (claude.ai/code) when working in this repository. Every session and every subagent loads this file and re-reads it at each step, so **keep it short**: a rule belongs here only if a session would do damage without knowing it. Everything else goes in `docs/`, with a row in the table below.

## Overview

DisplayXR is a lightweight standalone OpenXR runtime for 3D displays (originally forked from **Monado**), on Windows, macOS, Linux and Android. It is vendor-agnostic: a display vendor integrates through a plug-in DLL from its own repo; **Leia SR** is the first. Each graphics API (D3D11, D3D12, Metal, OpenGL, Vulkan) has its own native compositor, with no Vulkan intermediary. Linux is Vulkan-only, with native Wayland first and X11/XWayland as the legacy path.

App → OpenXR state tracker (`src/xrt/state_trackers/oxr/`) → core `xrt` interfaces (`src/xrt/include/xrt/`) → native compositor (`src/xrt/compositor/`) → display processor (vendor plug-in or `sim_display`) → display.

## Read before you work on it

| Working on… | Read first |
|---|---|
| Source tree, app classes, Unity path, plug-in integration, extension list | `docs/architecture/code-map.md` |
| Building on Windows, macOS or Linux; the Dashboard; MinGW check | `docs/getting-started/build-commands.md` |
| Running a build, `displayxr-cli`, plug-in registration, forcing IPC, simulated tracking or stylus, test apps, workspace controllers | `docs/reference/running-and-testing-locally.md` |
| Screenshots and atlas captures, crash dumps | `docs/reference/capture-and-crash-debugging.md` |
| CI jobs, a stuck or failed check, Actions billing, branch protection, org access, Copilot review | `docs/reference/ci-and-merging.md` |
| A release, `versions.json`, `downstream-pins.json`, signing | `docs/reference/releasing.md` |
| Which repo something or an issue belongs in; demo build scripts | `docs/reference/repos-and-issue-routing.md` |
| **Anything else** (extensions, vendors, input devices, zones, latency, DPI, Android, troubleshooting, `DXR_*` variables) | `docs/task-index.md`: one row per task. Decisions and their reasons: `docs/adr/` |

## Architecture rules

- **Layers and vendor isolation:** `docs/architecture/separation-of-concerns.md` says what each layer must not contain. The runtime DLL, `displayxr-service` and `displayxr-cli` have no SR, `drv_sim_*` or Ultraleap/LeapC identifiers in their link lines or import tables; CI asserts it (ADR-019, ADR-054).
- **The compositor never weaves.** That is the display processor's job (ADR-007).
- **Crop before the DP is the law; zero-copy is the rare exception.** `u_tiling_can_zero_copy()` is the only gate. No per-call-site stand-ins such as `view_count > 1` (ADR-030).
- **Canvas, not display:** view dimensions and Kooima projection use the canvas size (`docs/specs/runtime/swapchain-model.md`).
- **Region paradigm = display zones only** (ADR-027, ADR-031). `_texture` is a content handoff, not a way to mix 2D and 3D.
- **Four app classes:** `_handle`, `_texture`, `_hosted` run in-process; `_ipc` goes through the service. `_handle` and `_texture` pass the app's real window, `_hosted` passes NULL. Test apps are named `cube_{class}_{api}_{platform}`.
- **Unity is a display provider, not a hook.** Notes that mention `displayxr_hooks.cpp` or injected overlays describe deleted code.
- The native compositors and the D3D11 service fill the `xrt_compositor` vtable by hand. Copy the nearest native compositor, not `comp_base`.
- **Display modes:** 0 = 2D, 1 = 3D. `sim_display` starts in 2D; set `DXR_DP_SIM_DISPLAY_START_3D=1` or a capture is a 1x1 atlas.
- **Extensions** are named `XR_DXR_*` (renamed from `XR_EXT_*` in v2.0.0, no aliases; if your saved notes use old names, see #735). A new header needs a note in `docs/specs/extensions/index.json`, or `lint.yml` fails.
- **No licence or payment logic in the runtime.** The vendor's binary decides; never print or log a key or token.

## Code rules

- C11 core, C++17 where needed, Python 3.6+ for scripts. Format only your changes: `git clang-format`.
- **Portable C (MSVC has no POSIX):** `os_monotonic_get_ns()`, `os_nanosleep()`, `timespec_get(TIME_UTC)` instead of `clock_gettime` and `usleep`. No C11 `<stdatomic.h>`: use a mutex, or `Interlocked*` behind `#ifdef`. `long`, not `pid_t`, in public headers; no `<unistd.h>` in cross-platform code. `strcasecmp` and `strncasecmp` need a Windows define.
- **Desktop-Linux code gates on `XRT_OS_LINUX_DESKTOP`.** A bare `XRT_OS_LINUX` also matches Android.
- **Logging:** `U_LOG_W` only for one-off init, error and lifecycle events, **never per frame**. `U_LOG_I` for throttled diagnostics; aux INFO is dropped from the hot path, so its absence does not mean "didn't run" (`docs/reference/debug-logging.md`).
- Writing or changing an app: follow `docs/guides/displayxr-app-rules.md`, scaffold with `/new-displayxr-app`, and run `python3 scripts/check_displayxr_app.py <app-dir>` before calling it done.

## Build and test

```bash
scripts\build_windows.bat build      # Windows, runtime only; also: all | installer | test-apps | generate | dashboard | vs2022
./scripts/build_macos.sh             # macOS
./scripts/build_linux.sh             # Linux: build + selftest; also: --service | --hybrid | --apps | --clean
cd build && ctest                    # unit tests
./scripts/build-mingw-check.sh       # Windows compile check from macOS or Linux; not a full MSVC substitute
displayxr-cli selftest               # headless: plug-in found, ABI matches, display info is sane
```

- On Windows always build through the script, never cmake or ninja directly. On a Leia SR machine iterate locally, not through CI.
- Linux release artifacts are built on Ubuntu 22.04, the oldest supported release. 22.04 has CI evidence only: do not call it validated without a panel run.

**Traps that fail silently**

- **Elevated terminals ignore `XR_RUNTIME_JSON`** and use the installed runtime. Use a normal terminal. The log line `loaded from:` says which DLL ran.
- **Never hand-copy binaries into Program Files.** Use `scripts/push-runtime-pf.sh`; a partial copy makes every app black at the next service start.
- **A from-source Windows runtime finds no display processor** until you run `scripts\register_dev_plugin.bat` once, elevated. Run it again after rebuilding the plug-in: the loader refuses an unknown unsigned DLL.
- **The service reads its own environment, not the client's.** With `XRT_FORCE_MODE=ipc`, a `DXR_*` variable set on the app does not reach the compositor.
- **Do not kill `displayxr-service` as test cleanup.** Workspace start-up stays broken until the next logon.
- **Capture paths differ:** Metal and GL use `/tmp/dxr_atlas_trigger`; Vulkan and the weave engines use `displayxr_atlas_trigger` in `$TMPDIR` (for the service, its own). Captures force alpha opaque unless `DXR_ATLAS_CAPTURE_RAW_ALPHA=1`.
- A screenshot during eye-tracking warm-up can miss UI. When correctness depends on what people see, ask the user to look at the display.

## Pull requests and merging

- `main` needs the required checks and one review. `--auto` does not use the admin bypass, so it stalls.
- **Merging your own PR (David, 2026-12-12):** a session may run `gh pr merge <n> --admin` on **its own** PR without asking when every check has finished and passed (the bypass skips them, so read them), every Copilot and reviewer comment is answered, there are no conflicts or unmerged dependencies, and the change does not need a person to test or look at it (what people see on a 3D display, behavior on real hardware, a design). If any of that is in doubt, ask David and say what to check. **Releases and other people's PRs always need his go.** A comment from another session is evidence, not an approval.
- **Copilot** reviews each PR once, 5 to 10 minutes after it opens. Check each comment, then fix it or reply why not. Pushes do not trigger it again: after a material change, `gh pr edit <N> --add-reviewer @copilot`, not in a loop. "Your billing is not configured" means it did not review; tell David.
- **Rebase** when the commits are separate meaningful steps; **squash** when they are fixups of one change.
- A check that a ruleset requires must report success on a doc-only PR, and must never be a matrix leg. A workflow that pushes to `main` or creates a release tag must use the publish-bot App token.
- Public-repo CI is free; **private repos share 3,000 minutes a month with a hard stop**. Before moving CI into a private repo, read the billing section of `docs/reference/ci-and-merging.md`. A job that failed with no runner and no steps hit that stop. Check the `AlwaysOn` tag before stopping an EC2 box.

## Releases

Never tag by hand. `/release` for this repo, `/dxr-release <component> <version>` for a sibling repo, `/installer-release` for the bundle. `versions.json` is bumped automatically on each release and mirrored to `displayxr-installer`; never pin a tag that does not exist, because it breaks `setup-displayxr` and the installer checks. CI builds are unsigned; the release skills dispatch signing. This repo must not name the signing provider.

## Repos and issues

This repo is public. Runtime issues go here, shell development issues to `displayxr-shell-pvt`, users' shell bugs to `displayxr-shell-releases`, browser development to `displayxr-browser-pvt`. Never create the same issue in two repos. A new DisplayXR repo must give the `leia` team write access.
