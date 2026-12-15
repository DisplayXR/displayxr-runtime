# Autonomous capture and crash debugging

Moved here from `CLAUDE.md`, which keeps only the rules every session needs and points here for the rest.

## Windows compositor screenshot (preferred)
The D3D11 service compositor file-triggers a capture of what it is about to present (reads the D3D11 textures directly — no DPI/PrintWindow issues). One trigger, **two files**, on both the direct single-client path (`pipeline_default_policy_render()`) and the compose path under a workspace controller (`multi_compositor_render()`), each just before its `Present()`:

| file | what it is | device |
|---|---|---|
| `%TEMP%\workspace_screenshot.png` | the presenter's back buffer, **post-weave**, pre-Present — the pixels the panel scans out (lenticular pattern when a viewer is tracked in 3D; the DP's 2D fallback + view-cone halo when nobody is) | the **output** adapter (`svc_out_device`) — under the weave-on-scanout split that is the iGPU, not the render GPU |
| `%TEMP%\workspace_screenshot_atlas_<views>_<cols>x<rows>.png` (e.g. `_atlas_2_2x1.png`) | the composed atlas the DP consumed, **pre-weave** | the render adapter |

```bash
rm -f /c/Users/SPARKS~1/AppData/Local/Temp/workspace_screenshot*.png
touch "/c/Users/SPARKS~1/AppData/Local/Temp/workspace_screenshot_trigger"
sleep 3; ls /c/Users/SPARKS~1/AppData/Local/Temp/workspace_screenshot*.png   # then Read them
```
**The present-owner weave route (`XR_DXR_weave`, the DisplayXR Browser) never presents, so the trigger above never fires for it.** It has its own trigger (#2289, the Windows twin of the POSIX weave engines' #2207), same names as the macOS/Linux table below, read in the **service's** `%TEMP%`: `displayxr_atlas_trigger` or `displayxr_atlas_trigger.<client-exe>` (e.g. `.chrome`, checked first) → `displayxr_atlas[.<exe>].input.png` (the caller's submitted buffer, best effort), `displayxr_atlas[.<exe>].png` (the DP input with the lifted rects written in — the ADR-058 late-synthesis oracle) and `displayxr_atlas[.<exe>].woven.png` (the output the caller presents); a `.projection` trigger writes the DP input alone. One WARN `#2289 weave capture:` names the files; alpha is written as submitted.

**An in-process texture-class session (client-presents: `_texture`, the ADR-060 texture target) presents nothing either**, so the service trigger above never fires for it; it answers the in-process trigger instead (`%TEMP%` of the app, `displayxr_atlas_trigger[.<exe>]`): `displayxr_atlas[.<exe>].png` is the DP input (the atlas) and `displayxr_atlas[.<exe>].woven.png` the app's shared texture as the app is about to present it, on the D3D11, D3D12 and Vulkan tiers' own legs (#2421, one WARN `#2421 texture capture:`) and on the hub route (`DXR_HUB=1`, #2380, WARN `#2342 hub capture`). Before #2421 the native legs consumed the trigger and wrote nothing.

The post-weave file is presenter-sized: full panel under a workspace controller, but the app's **window** size for a windowed single client (a 1280×720 PNG from a 1312×808 window is correct, not a failure). Every outcome logs a WARN in the service log — `[dxr_diag_dump_tex] #73 diag: wrote …workspace_screenshot.png (WxH …)` and `[comp_d3d11_service_capture_frame] capture_frame: prefix=… written=0x… used=WxH (atlas=WxH)` on success, `workspace_screenshot: post-weave dump SKIPPED — …` when the compose path had no weave that tick. Those lines are the discriminator when "no screenshot appeared": present → you are looking for the wrong filename; absent → the pipeline never reached the capture site (the trigger is consumed before `Present()`, so a non-presenting pipeline writes nothing and logs nothing — treat that as a datum). Verified working with the weave-on-scanout split engaged on the hybrid box (2026-09-18). %TEMP% screenshot artifacts are pre-authorized for read/write. Screenshots taken during eye-tracking warmup may miss UI — when correctness depends on visuals, ask the user to eyeball the live display.

## macOS test-app pixels
`screencapture`/`CGWindowListCreateImage`/`osascript keystroke` all need TCC permissions the harness lacks. Instead dump from inside the app via `stbi_write_png` (forward-declare `extern "C" int stbi_write_png(...)` at file scope of the `.mm`, dump on a frame-counter gate ~120 — HUD strings are throttled to ~2 Hz so frame-0 dumps are blank). Preferred: the metal + GL compositors poll `/tmp/dxr_atlas_trigger` and write the composited content region (post per-tile, pre DP) to `/tmp/dxr_atlas.png`:
```bash
rm -f /tmp/dxr_atlas.png /tmp/dxr_atlas_trigger
_package/DisplayXR-macOS/run_cube_handle_metal.sh > /tmp/log 2>&1 &
sleep 4 && touch /tmp/dxr_atlas_trigger && sleep 2
pkill -f cube_handle_metal_macos   # then Read /tmp/dxr_atlas.png
```

**`vk_native` HAS a file-trigger capture too — but at a DIFFERENT path, and that
mismatch is the trap.** (This line used to read "vk_native has no trigger yet"; it
was stale, and it cost a session a redundant port before the existing one was
found. Verified working 2026-09-21: a 287,637-byte PNG from `cube_handle_vk_macos`.)
The Vulkan compositor goes through the shared `u_capture_intent` machinery
(`u_capture_intent_poll` → `vk_native_dispatch_capture`), which resolves its
directory from **`$TMPDIR`** — and on macOS `$TMPDIR` is a *per-user*
`/var/folders/...` path, **not** `/tmp`. So:

| backend | trigger | output |
|---|---|---|
| Metal, GL | `/tmp/dxr_atlas_trigger` | `/tmp/dxr_atlas.png` |
| vk_native | `$TMPDIR/displayxr_atlas_trigger` | `$TMPDIR/displayxr_atlas.png` |
| Linux service weave engine (`XR_DXR_weave`: the DisplayXR Browser, weave probes) | the **service's** `$TMPDIR/displayxr_atlas_trigger` (or `…_trigger.<client-exe>`) | `displayxr_atlas.input.png` (caller's buffer) + `displayxr_atlas.png` (DP input, lifted views in) + `displayxr_atlas.woven.png` (post-weave) |
| macOS service weave engine (`XR_DXR_weave`, vk and Metal backends) | same as Linux: the **service's** `$TMPDIR` (a `/var/folders/...` path unless you set it) | same three files |
| Android weave engine (`XR_DXR_weave`, #2501) | `/sdcard/Android/data/<runtime-pkg>/files/displayxr_atlas_trigger.<client-pkg>` (`adb shell touch`; `debug.dxr.capture_dir` overrides the dir, logged once as `weave capture (#2501): capture dir`) | the same three + `displayxr_atlas.<client-pkg>.overlay.png` (the v4 2D layer as received); `adb pull` them. Raw alpha: `setprop debug.xrt.DXR_ATLAS_CAPTURE_RAW_ALPHA 1` before the runtime starts |

```bash
rm -f "$TMPDIR/displayxr_atlas.png" "$TMPDIR/displayxr_atlas_trigger"
_package/DisplayXR-macOS/run_cube_handle_vk.sh > /tmp/log 2>&1 &
sleep 4 && touch "$TMPDIR/displayxr_atlas_trigger" && sleep 2
pkill -f cube_handle_vk_macos   # then Read "$TMPDIR/displayxr_atlas.png"
```
`vk_native` also honours `…_trigger.projection` (projection-only), the per-exe
suffixes, and MCP / `xrCaptureAtlasDXR` — see `u_capture_intent.h`. Two copies of
one program race the per-exe trigger (and every Python-hosted app is `python`): add
the process id, `…_trigger.<exe>.<pid>[.projection]` → `displayxr_atlas.<exe>.<pid>[.projection].png`
(#2351; in-process compositors and the IPC client, not the service weave engines). Touching the
Metal/GL path while running a Vulkan app looks exactly like a broken capture: the
trigger file simply stays on disk, unconsumed. **Do not unify the two paths
casually** — the Metal/GL names are baked into existing recipes and notes.

The **service weave engines** on desktop Linux (`comp_multi_weave_linux.c`, #2207)
and macOS (`comp_multi_weave_macos.c` over its vk / Metal backends, #2470)
use the same `u_capture_intent` names, but they run in `displayxr-service`, so
the trigger goes in the **service's** `$TMPDIR` (set it explicitly on a dev
service). A per-client trigger names the **client's** executable, not the
service's: `displayxr_atlas_trigger.chrome` / `.weave_probe_vk_linux` /
`.weave_present_vk_macos` → `displayxr_atlas.<exe>{.input,,.woven}.png`. A POST
trigger writes all three stages; `.projection` writes only the DP input
(`displayxr_atlas[.<exe>].projection.png`). One WARN per capture
(`weave capture (#2207)`; on macOS it also names `backend=vk|metal`). MCP /
`xrCaptureAtlasDXR` do **not** reach this route. Details:
`src/xrt/compositor/multi/comp_multi_weave_capture.h`.

**Alpha is forced opaque by default in every capture** (`u_image_force_opaque_rgba8`,
issue #425: undefined swapchain alpha otherwise renders the PNG black). That is right
for eyeballing and **wrong for an oracle** — any check on the atlas's alpha channel
(e.g. the OpenXR §10.6.2 opaque-cover rule, where 0 means unfixed and 255 means fixed)
reads 255 either way and cannot fail. Set **`DXR_ATLAS_CAPTURE_RAW_ALPHA=1`** to write
the true alpha (vk_native + Metal today).

## Crash debugging (procdump + cdb)
```bash
# Capture (download procdump64.exe from https://live.sysinternals.com/procdump64.exe)
procdump64.exe -accepteula -e -ma -x . path/to/app.exe
# Analyze (cdb ships with WinDbg)
CDB="/c/Program Files/WindowsApps/Microsoft.WinDbg_.../amd64/cdb.exe"
"$CDB" -z crash.dmp -c ".ecxr; kP 15; q"        # stack
"$CDB" -z crash.dmp -c ".ecxr; ub ADDR L15; q"  # disasm backwards from return addr
"$CDB" -z crash.dmp -c ".ecxr; dqs ADDR L20; q" # dump memory / vtable
```
Release builds lack PDBs — use `ub` to find the calling pattern (`mov rax,[rbx+offset]; call rax` = vtable call) and cross-reference the offset with struct defs. Common patterns: `call rax` with `rax=0` → null fn pointer in a vtable/dispatch table; VK dispatch nulls → app's device missing extension fns (use `submit_fallback`); `ACCESS_VIOLATION writing 0x0` at `0x0` → call through null fn pointer; crash in `DisplayXRClient.dll` without symbols → use `DisplayXRClient+OFFSET`.
