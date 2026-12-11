---
status: Design
owner: David Fattal
updated: 2026-10-09
adr: ADR-051
issues: []
code-paths: [src/xrt/targets/cli/, src/dashboard/, src/xrt/ipc/, src/xrt/include/xrt/xrt_plugin.h, src/xrt/drivers/sim_display/]
---

# Display dashboard — multi-screen status for the CLI, the Dashboard and agents

The decision record is [ADR-051](../adr/ADR-051-display-status-model-and-dashboard.md).
This document is the design: the snapshot schema, where each field comes from, the feed,
the CLI verbs, the panel pages with mockups, the plug-in slot, phasing, and the open
items that need the vendor side. Vendor names appear here where a concrete product is
meant; the ADR and the code stay neutral.

## 1. Why now, in one paragraph

Multi-screen M6 is on `main`: per-screen weave and look-around for in-process D3D11 /
D3D12 and for the service's direct clients, HWND following the majority screen, the SR
monitor join in the plug-in. The box this was verified on has two 3D panels from one
vendor, each with its own camera, and the only way to know which plug-in claimed which
monitor, whether the second panel's tracker is up, or where a window's seam sits, is to
read `%LOCALAPPDATA%\DisplayXR\*.log` with a grep. `displayxr-cli info` still prints one
"Display processor" block. The (since-removed) ImGui Control Panel rendered one display. Meanwhile the vendor's
own dashboard shipped a Displays page this week whose design — monitor list backbone,
2 s passive page-scoped feed, warnings as data — is exactly what the runtime needs, with
the runtime's facts instead of the vendor's.

## 2. What exists and where it lives today

| Fact | Where it is | Live? | Reachable from outside the service? |
|---|---|---|---|
| Screen registry: id, flags, confidence, desktop rect, native mode, scale, mm, plug-in, device name, metres, viewer, eye-tracking caps | `xrt_screen_list` (`target_screens_build`), served by `system_enumerate_displays` | re-probe on hotplug (Windows: tray `WM_DISPLAYCHANGE`; desktop Linux: the service's DRM uevent feeder), `topology` counter | yes (DIAG) |
| EDID identity, mm, connector, join diagnostics | `os_display_edid_enumerate` | on demand | in-process only |
| Claims: plug-in, confidence, APIs, serial | `target_plugin_resolve_displays` | static per probe | `displays --claims` (loads plug-ins) |
| Plug-in load result, platform state + hint, fallback, ProbeOrder | `target_plugin_get_status` | live in the service | **no** (tray tooltip only) |
| Rendering mode, `is_tracking` of the one service DP | `system_get_display_status` | live | yes, one DP only |
| Clients: id, pid, class, name, active / visible / focused, io, primary, z-order | `system_get_clients`, `get_client_info` | live | yes |
| A client's window rect | `system_get_client_window_metrics` | live | yes (D3D11 service; desktop-Linux comp_multi service: the shared-surface placement or the weave window geometry) |
| A client's segment table + per-segment eyes, `generation` | `compositor_get_segment_metrics` | live | own session; any DIAG caller via `system_get_client_segments` (desktop Linux: one segment = the whole window, no raw table) |
| Window-handle owner, hand-offs | `comp_segments_owner_*` | live | snapshot `owner_screen` (desktop Linux: the screen holding the window centre) |
| Panel lease holder, device REMOVED, DP backend state, swapchain / space counts | `[HEALTH]` every 10 s | live | **log only** |
| Present / skip / split decision and reason | `[RENDER]` every 10 s | live | snapshot `integrity` on Windows; desktop Linux has no counters (comp_multi keeps none) |
| GPU topology, settings with provenance, ActiveRuntime | `cli_query` headless | next-launch truth | in-process |
| Vendor per-screen facts: verified, calibrated, tracker alive, lens state, camera paired | vendor process tables / files | live | **vendor dashboard only** |

The first row is the backbone. The rows marked log-only or own-session-only are what the
service RPCs in §5 expose. The last row is what the plug-in slot in §6 carries.

## 3. The snapshot schema

`schema: 1`. Keys are only ever added. Every renderer reads this and nothing else.

```json
{
  "schema": 1,
  "source": "service",                       // "service" | "headless"
  "generation": { "topology": 17, "status": 2412 },
  "runtime": { "version": "2.32.0", "git_tag": "v2.32.0", "plugin_abi": 5,
               "active_openxr_runtime": "C:\\Program Files\\DisplayXR\\Runtime\\DisplayXR_win64.json" },
  "plugins": [
    { "id": "leia-sr", "name": "DisplayXR Leia SR", "vendor": "Leia Inc.", "version": "2.13.0",
      "load": "ACTIVE", "platform_state": "READY", "hint": "", "fallback": false, "enabled": true, "probe_order": 50,
      "licence": { "state": "licensed", "source": "hardware", "expires_unix": null } },
    { "id": "sim-display", "name": "DisplayXR Sim Display", "version": "2.32.0",
      "load": "NOT_ATTEMPTED", "platform_state": "UNKNOWN", "fallback": true, "enabled": true, "probe_order": 200,
      "licence": { "state": "not_applicable", "source": null, "expires_unix": null } }
  ],
  "screens": [
    { "id": "0x8c413a2f61152ce7", "index": 0,
      "device_name": "\\\\.\\DISPLAY1", "friendly_name": "AUO B194",
      "edid": { "manufacturer": "AUO", "product": "B194", "serial": 0 },
      "desktop": { "left": 0, "top": 0, "width": 3840, "height": 2160, "scale": 2.5, "source": "window_system" },
      "native": { "width": 3840, "height": 2160, "refresh_mhz": 60000, "is_native": true },
      "physical_mm": { "width": 344, "height": 194, "source": "plugin" },   // plugin | edid | none
      "roles": { "os_main": true, "runtime_default": true, "vendor_primary": true },
      "claim": { "plugin_id": "leia-sr", "confidence": "VERIFIED", "confidence_value": 100,
                 "serial": "QALA2137AL0011", "apis": ["d3d11", "d3d12", "vk", "gl"] },
      "layout": { "width_m": 0.3442, "height_m": 0.1936,
                  "nominal_viewer_m": { "x": 0.0, "y": 0.10, "z": 0.60 }, "source": "plugin" },
      "eye_tracking": { "supported": ["MANAGED"], "default": "MANAGED",
                        "state": "TRACKING" },                 // TRACKING | NOT_TRACKING | NO_DP | UNKNOWN
      "mode": { "index": 1, "name": "LeiaSR", "views": 2, "is_3d": true },
      "dps": [ { "client_id": 3, "api": "d3d11", "kind": "primary", "backend": "OK" } ],
      "vendor": { "present": true, "ready": true, "verified": true, "calibrated": true,
                  "tracker": "RUNNING", "lens": "3D", "model": "AL", "serial": "QALA2137AL0011",
                  "worst_warning": null, "dashboard_command": "LeiaSRDashboard.exe --page displays --display QALA2137AL0011" },
      "warnings": [] },
    { "id": "0xb72ea4c616544d01", "index": 1,
      "device_name": "\\\\.\\DISPLAY5", "friendly_name": "Acer SpatialLabs DS1",
      "desktop": { "left": 3840, "top": 0, "width": 3840, "height": 2160, "scale": 3.0 },
      "roles": { "os_main": false, "runtime_default": false, "vendor_primary": false },
      "claim": { "plugin_id": "leia-sr", "confidence": "VERIFIED", "confidence_value": 100,
                 "serial": "QI012321D10117", "apis": ["d3d11", "d3d12", "vk", "gl"] },
      "eye_tracking": { "supported": ["MANAGED"], "default": "MANAGED", "state": "TRACKING" },
      "dps": [ { "client_id": 3, "api": "d3d11", "kind": "segment", "backend": "OK" } ],
      "vendor": { "present": true, "ready": true, "verified": true, "calibrated": true,
                  "tracker": "RUNNING", "lens": "3D", "model": "D1", "serial": "QI012321D10117",
                  "worst_warning": null, "dashboard_command": "…" },
      "warnings": [ { "code": "SEGMENT_FLAT_2D", "level": "warn",
                      "text": "A window spans this screen but its segment has no display processor; that half is flat 2D." } ] }
  ],
  "clients": [
    { "id": 3, "pid": 24416, "class": "APP", "name": "cube_handle_d3d11_win.exe",
      "flags": { "active": true, "visible": true, "focused": true, "overlay": false, "input_focused": true },
      "presenter": "APP_HWND",                                   // APP_HWND | CLIENT_TEXTURE | NONE
      "lease": "slot",                                           // controller | slot | none
      "window": { "left": 3018, "top": 285, "width": 1664, "height": 2093 },
      "owner_screen": "0xb72ea4c616544d01",
      "segments": { "generation": 41, "split": true, "items": [
        { "screen": "0x8c413a2f61152ce7", "canvas": { "x": 0, "y": 0, "w": 822, "h": 1875 },
          "has_dp": true, "woven": true, "eye_source": "DP" },
        { "screen": "0xb72ea4c616544d01", "canvas": { "x": 822, "y": 0, "w": 842, "h": 1875 },
          "has_dp": true, "woven": true, "eye_source": "DP" } ] },
      "views": { "capacity": 2, "active": 2, "reported": 4 },
      "integrity": { "paint": 1811, "present": 1809, "skip": 2, "weave_placement": "scanout" } }
  ],
  "workspace": { "enabled": false, "controller": null, "screens": [] },
  "warnings": []
}
```

Field sources, by block:

| Block | Service source | Headless source |
|---|---|---|
| `runtime`, `plugins` | `target_plugin_get_status` in the service; `runtime.active_openxr_runtime` = the loader's `ActiveRuntime` (HKLM) on Windows, and off Windows the loader's POSIX chain (`XR_RUNTIME_JSON`, else `active_runtime[.<arch>].json` under `$XDG_CONFIG_HOME` (`~/.config`), each `$XDG_CONFIG_DIRS` (`/etc/xdg`), `/etc`, `/usr/local/share`, `/usr/share` — `+ /openxr/1/`), symlinks resolved (`util/u_openxr_runtime.h`) | same calls in the CLI process |
| `screens[*]` identity, desktop, native, claim, layout, eye-tracking caps | `xrt_screen_list` + `target_plugin_get_monitor_record`. `native`: on desktop Linux with a compositor that reports modes (Mutter DisplayConfig), its preferred mode, and `is_native` = its current mode equals its preferred mode (never the desktop rect, which is logical on a scaled desktop); else the registry's device mode (Windows: DisplayConfig's preferred mode) against the desktop rect. `physical_mm` and `layout.width_m/height_m`: the claiming plug-in's only under an EDID or VERIFIED claim; under a FALLBACK claim the EDID's (`source: edid`), the plug-in's only when there is no EDID size | same |
| `screens[*].eye_tracking.state`, `mode`, `dps[]` | the DPs bound to that screen: the service's primary DP and every client's segment DPs (`comp_*_segments_get_eyes`); desktop Linux: the shared surface's DP (`multi_compositor_status_get_shared_dp`) plus each `XR_DXR_weave` present-owner's own DP (listed, eyes not read) | `NO_DP` |
| `screens[*].vendor` | plug-in slot `get_screen_status` (§6) | same slot, from the CLI's instance |
| `screens[*].warnings` | derived in `u_status_snapshot_build` (§4) | same |
| `clients[*]` | `ipc_app_state`, `system_get_client_window_metrics`, the new `system_get_client_segments`, the `[HEALTH]` / `[RENDER]` structs; desktop Linux: `multi_compositor_status_get_client` (comp_multi) | empty |
| `generation` | service counters (§5) | 0 |
| `conv_providers[*]`, `conv_tasks[*]` (§3.2) | the conversion core's status source (`ipc_server_set_conv_status_source`; registered by the core's service object, #2003) | `target_conv_status`: enumerate → negotiate → probe → describe → select, never warm |

### 3.1 `displays --claims --json` is a contract

The vendor dashboard reads `displayxr-cli displays --claims --json` every 5 s while its
Displays page is visible to show "claimed by DisplayXR". That shape is frozen: `schema: 1`
is added at the top, every existing key stays, `serial` is filled from the claim (today it
is empty because the claim's serial is not copied into the JSON), `physical_*_mm` comes
from the EDID reader on every platform (#1877), and new keys are only ever added. The
`status` verb does not replace it.

### 3.2 Conversion providers (ADR-053)

Added by ADR-053 (#2006); keys only added, so `schema` stays **1**. `generation` gains
`conversion` (the conversion core's counter: it moves on every readiness transition and
provider-table change), and the snapshot gains two arrays, appended after `warnings`:

```json
"generation": { "topology": 17, "status": 2412, "conversion": 9 },
"conv_providers": [
  { "id": "sim-conversion", "name": "DisplayXR Sim Conversion", "vendor": "DisplayXR", "version": "2.40.0",
    "load": "NEGOTIATED", "binary": "C:\\…\\DisplayXR-SimConversion.dll", "abi": 1, "probe_order": 250,
    "hosting": "in_service", "status": "READY", "hint": "", "enabled": true, "fallback": true, "hidden": false,
    "licence_exempt": false, "research_opt_in": false, "described": true, "host_pid": 0, "restarts": 0,
    "last_exit_code": 0, "adapter_luid": null, "backend": "cpu", "vram_used_mb": 0,
    "licence_class": "PERMISSIVE", "licence_spdx": "BSL-1.0", "cap_count": 7, "bad_descriptors": 0,
    "descriptor_error": null,
    "licence": { "state": "not_applicable", "source": null, "expires_unix": null } }
],
"conv_tasks": [
  { "provider_index": 0, "provider": "sim-conversion", "task": "views-mono", "cap_id": 3, "composed": false,
    "state": "READY", "reason": "none", "progress": 0, "selected": true, "order": 0, "verdict": "selected",
    "stream": true, "job": false, "min_views": 2, "max_views": 8, "licence_class": "PERMISSIVE",
    "backend": "cpu", "model_id": "sim", "typical_latency_ms": 4, "streams": 1, "jobs_queued": 0,
    "cpu_staging": false }
]
```

- `licence` (ADR-054 N5; on `plugins[]`, on `conv_providers[]`, and under a screen's
  `eye_tracking.viewer_host` for the serving tracking provider): what the component says about
  the user's entitlement — `state` (`not_applicable` / `licensed` / `trial` / `expired` /
  `unlicensed`), `source` (`hardware` / `key` / `trial` / `oem` or null) and `expires_unix`
  (seconds, UTC, or null). Not `licence_class`, which is the terms a model ships under. The
  message, the purchase URL and the activation methods are in `<class> list --json`, not in
  the feed (plugin-discovery.md §2.4).
- `conv_providers[]` (≤ 8): one row per registered provider plus the built-in `dp-lift`
  adapter row. `load` is the loader outcome upper-cased (`NEGOTIATED`, `ABI_MISMATCH`,
  `DISABLED`, `PROBE_DECLINED`, …; `BUILT_IN` for the adapter); `status` is the provider's
  `get_provider_status` platform state. `hidden` = superseded by another provider's
  `Supersedes`. `bad_descriptors` / `descriptor_error` are the selftest's exit-13 evidence.
- `conv_tasks[]` (≤ 32): one row per (provider capability or composed pipeline) × task,
  grouped by task, each group in **selection order** (`order` 0 = first; `null` = dropped by
  the filter, with the reason in `verdict`: `drop-disabled`, `drop-licence`, …). Exactly one
  row per served task has `selected: true`. `composed` = a depth capability + the reference
  view synthesis. `streams`, `jobs_queued`, `cpu_staging` are service-only (0 headless).
- **Wire.** The head carries only `conv_provider_count` / `conv_task_count`; each row
  crosses by index in its own DIAG reply — `system_get_conv_provider_row(index)` /
  `system_get_conv_task_row(index)`, each `{row, generation}` — so every reply stays under
  the 1 KB DIAG limit (`static_assert` in `ipc_server_handler.c`, `tests_conv_snapshot`).
  A reader refetches when a row's generation differs from the head's, as for screens.
- **Headless** (`source: headless`): `displayxr-cli status`, `conv list|status` and
  `selftest` describe providers in-process (no model load); states are the providers' own
  `get_state` answers (normally `INSTALLED`). The static `dp-lift` row appears when the
  active display plug-in exposes the lift-only factory (Windows).
- `displayxr-cli conv list|status --json` prints the same rows as one document:
  `{schema, source, generation, providers[], tasks[], warnings[] (CONV_* only), policy}`
  (MCP `get_conversion_status` reads it).

### 3.3 Model packs (ADR-053 P4, #2108)

The CLI appends the runtime-owned model store to every snapshot it prints (`status`,
`status --watch`, `conv list|status --json`), read **from disk** in the CLI's own process: the
store's state is what is on disk (blobs, stamps, `.part` files), so no DIAG call is needed and a
download in another process (the service, a satellite host, an installer) shows up as it
happens. Keys only added; `schema` stays 1.

```json
"conv_model_store": { "root": "C:\\ProgramData\\DisplayXR\\Models", "source": "HKLM Models\\Path" },
"conv_packs": [
  { "pack": "sim", "provider": "sim-conversion", "state": "downloading", "models": 1, "models_installed": 0,
    "research_models": 0, "bytes_total": 1024, "bytes_installed": 0, "download_done": 512,
    "download_total": 1024, "progress": 0.5 }
]
```

| `state` | when | dashboard chip |
|---|---|---|
| `installed` | every model of the pack's default set (its `prefetch` models; all of them when none is flagged) is stamped at the right size | green "installed" |
| `downloading` | a blob of the pack is in flight (a `.part` exists); `progress` = `download_done / download_total` | blue "downloading N%" |
| `evicted` | the store provisioned the pack (`packs/<pack>.models.json`) but default-set blobs are gone, e.g. wiped by an older browser uninstaller; the next use downloads them again | amber "evicted (re-downloads on use)" |
| `partial` | some blobs present | blue "partly installed" |
| `absent` | none present | plain "not installed (downloads on use)" |

`research_models` counts models whose licence AND is non-commercial (used only with
`AllowResearchOnly`). The packs are the registered providers' (`Packs` / `packs[]`), at most 8.
The dashboard's Components page shows them as the **Conversion models** section, one row per
pack; a CLI that predates the store sends neither key and the section is omitted.

### 3.4 Global display-driver preference

The per-screen preference is on each screen's `claim` (§12.4). The **global** one — `dp use
<id>` without `--screen` (per user or `--machine`), or an environment pin — is one top-level
object, appended last. Keys only added; `schema` stays 1.

```json
"dp_preference": { "plugin_id": "sim-display", "source": "user" }   // none set: both null
```

| Key | Values |
|---|---|
| `plugin_id` | the preferred display driver's id, or `null` when none is set |
| `source` | `"user"` / `"machine"` / `"env"` (the per-screen words), or `null` |

Precedence, as discovery applies it: `DXR_PLUGIN_EXCLUSIVE` (`env`; it outranks the preference),
then the `PreferredPlugin` store — Windows HKCU (`user`) then HKLM (`machine`); POSIX
`XRT_PREFERRED_PLUGIN_ID` (`env`) then the per-user `preferred` file (`user`). It says what is
*set*, not whether it won: a per-screen choice and a `DXR_SCREEN_PLUGIN` pin still outrank it on
their screen, and a preference for a driver that is not installed falls through to ProbeOrder.

Read **in the process that renders the snapshot** (the CLI), from its stores and its
environment, like the model store (§3.3): the DIAG head does not carry it, so no IPC message
changed, and a `dp use` shows at once, before the service's next start. `status --watch`
reprints when it moves (no service generation covers it), with or without a service: headless,
it re-reads the stores every poll and reprints the same snapshot with the new `dp_preference`
(the claims are not rebuilt). The `env` source is therefore the
CLI's environment, which a service started separately need not share. Text output: one line,
only when one is set — `DP PREF  sim-display for every screen (user); a per-screen choice still wins`.
A runtime that predates the key sends no `dp_preference`; the Dashboard then behaves as before.

**In the Dashboard** a global preference for the simulated driver makes a display it holds read
"3D display, chosen by you" only when a real display driver is installed **and usable**: `enabled`
(the plug-in row's `Enabled`, `dp enable|disable`; absent from an older runtime = true), a load that
is not a failure, `DISABLED` or `DECLINED`, and `platform_state` `READY`. A disabled driver, one
installed with no panel attached, or one that never reported a platform state does not count, so a
2D-only PC never reads "chosen". The rule is per PC: the snapshot's claim names only the winner,
so it cannot say which display the real driver would claim.

### 3.5 Why headless, the service process, the reporter

Three blocks a bug report needs on its first line. Keys only added; `schema` stays 1.

```json
"source": "headless",
"source_reason": "tag_mismatch",          // null from the service
"source_detail": "the running service is v2.74.0, this CLI is v2.74.1",
"service": { "pid": 9120, "start_unix": 1796380800, "start": "2026-12-02T08:00:00Z",
             "git_tag": "v2.74.1", "log_path": "C:\\Users\\u\\AppData\\Local\\DisplayXR\\DisplayXR_displayxr-service.exe.9120_2026-12-02_00-00-00.log" },
"reporter": { "git_tag": "v2.74.1", "pid": 4411, "matches_service": true }
```

| Key | Values |
|---|---|
| `source_reason` | why a service was asked for and the snapshot is headless: `not_running` (no pipe / socket and no service process), `pipe_not_found` (Windows: a service process is alive, its pipe is not open: starting, or stuck), `access_denied` (the pipe / socket refused this process: elevated, sandboxed, ACL), `busy` (every pipe instance stayed busy), `timeout` (connected, handshake not answered), `tag_mismatch` (the client/service version gate), `refused` (the service refused the DIAG read: a CLI not beside the service), `no_ipc` (a CLI built without IPC), `ipc_error` (anything else). `null` from the service, and from a command that asked for headless on purpose |
| `source_detail` | one human line for the reason, or `null`; `SERVICE_HEADLESS`'s text repeats it |
| `service` | the service process: `pid`, `start_unix` + `start` (when its IPC server came up), `git_tag`, `log_path` (Windows: the service's file log; `null` on POSIX, which logs to stdout / the journal). `null` when nothing is known (headless). On `tag_mismatch` the block carries the running service's `git_tag` only, so both builds show |
| `reporter` | the process that rendered the snapshot (the CLI): its `git_tag` and `pid`; `matches_service` compares its tag with the service's (`null` when either is unknown) |

Before this the reason only reached stderr, so `--json`, the Dashboard and a pasted report lost
it. The CLI derives it from the failed connect: the client library records a failure token at
the point it knows (`ipc_client_connection_last_failure`), the CLI's no-pipe pre-check adds
`not_running` / `pipe_not_found`. Text output: `source: headless (tag_mismatch)` on the header
line, and a `SERVICE  pid 9120  ·  since …  ·  v2.74.1 (this CLI: …)  ·  log …` line when a
service answered (or the version gate named it).

**Plug-in `installed_version`** (the `plugins[]` row's flat remedy keys, ADR-045 Amendment
2026-11-22) is now kept whenever the plug-in reports it, not only alongside an update notice: it
is the vendor platform build a report needs. The other remedy strings still travel only with an
`update_*` bit, and a row with `installed_version` but no bit is still no notice.

### 3.6 Failures: a client's last error, the service's ring, the pre-connect log

A client the service refused, or a weave call that failed, used to leave one WARN line in the
service log and nothing in the snapshot, and a client that never reached the service (the version
gate, an IPC connect failure) left nothing a user could see at all: a browser's GPU process has
no window to show it in. Three additions, keys only (the schema stays 1):

```jsonc
"clients": [{ /* … */, "last_error": {          // null = none
    "time_unix_ms": 1798761599000, "time": "2026-12-31T23:59:59Z",
    "pid": 9120, "client_id": 3, "exe": "browser.exe",
    "stage": "weave_bind_window", "code": "XRT_ERROR_NOT_AUTHORIZED", "result": -39,
    "text": "denied: client class is APP, not PRESENT_OWNER", "repeat": 0 } }],
"recent_failures": [ /* same row shape, newest first, ≤ 32, every client incl. gone ones */ ],
"client_failures": {
  "path": "C:\\Users\\u\\AppData\\Local\\DisplayXR\\client_failures.jsonl",
  "entries": [ { "stage": "xrCreateInstance", "code": "tag_mismatch", "client_id": 0,
                 "text": "client v2.74.1 refused by service v2.63.0 (versions must match)", … } ] }
```

- **Which calls record.** Those marked `"record_failure": true` in `proto.json`: `session_create`,
  `swapchain_create`, `swapchain_import`, `weave_bind_window`, `weave_submit`,
  `weave_submit_dmabuf`, `weave_submit_sync`, `weave_get_output`. The generated dispatch hands a
  non-success result to `ipc_server_note_call_failure` (no handler changes needed to add a call);
  a handler that knows *why* sets one line first with `ipc_server_set_failure_detail` (the
  present-owner gate, the session-class refusals and the weave engine's refusal do). `code` is the
  `xrt_result_t` name.
- **Bounded.** The ring holds 32 rows; a failure identical to the newest row (same client, call,
  result) only bumps its `repeat` and time, so a call that fails every frame costs one row and no
  status-generation bump. No logging is added: the handlers already log.
- **Over DIAG.** `system_get_recent_failure(index)`, one row per reply until "past the end", like
  `system_get_input_holders`; an older service has no such call and the array is empty. The
  per-client `last_error` rides the existing client row.
- **The pre-connect log** (`util/u_client_failure_log.h`). When `xrCreateInstance` fails (quota
  refusal, version skew, instance or system creation, no display device) the runtime appends ONE
  JSON line (the row above, `client_id` 0) to a per-user file, with the IPC client's failure token
  (`tag_mismatch`, `not_running`, `access_denied`, … — the §3.5 tokens) as `code` when it set one:
  `%LOCALAPPDATA%\DisplayXR\client_failures.jsonl` on Windows, `~/Library/Logs/DisplayXR/` on
  macOS, `$XDG_STATE_HOME/displayxr/` (`~/.local/state/displayxr/`) on Linux, none on Android.
  Rotated to `client_failures.jsonl.1` past 256 KB. Never on a hot path: failures at instance
  creation only. `displayxr-cli status` reads the newest 16 lines (across the rotation) into
  `client_failures` on every path, service or headless, so a report that embeds `status --json`
  carries them. Caveat: a sandboxed Windows process that cannot write to `%LOCALAPPDATA%\DisplayXR`
  falls back to its own `%TEMP%`, which the CLI does not read.

Text output: a `last error:` line under the client, then `FAILURES  N recent (service)` and
`CLIENT FAILURES  N before reaching the service (<path>)` blocks of up to five lines each.

## 4. Warnings as data

Each warning is `{code, level, text}` with `level ∈ info | warn | critical`. Only `warn`
and `critical` light the panel's tab badge; `info` shows in place. Runtime-derived codes
(vendor codes pass through verbatim under `screens[*].vendor`):

| Code | Level | Condition |
|---|---|---|
| `NOT_NATIVE` | critical | the desktop mode of a claimed screen is not its native mode (a lenticular panel at the wrong resolution never weaves right); on Linux, where the compositor reports its modes, the compositor's current mode is not its preferred mode |
| `CLAIM_FALLBACK` | warn | a 3D-capable monitor is claimed only at FALLBACK confidence (sim_display took it) |
| `CLAIM_EDID_ONLY` | info | claimed by EDID identity, not verified by the vendor |
| `NO_PHYSICAL_SIZE` | warn | no millimetres from plug-in or EDID: a segment on this screen gets one view set for the whole window (the 0 m trap) |
| `DESKTOP_ORIGIN_UNKNOWN` | critical | a claimed screen has no desktop position (`desktop.source` = `unknown`: no X11 display and no compositor layout reached, e.g. a `displayxr.service` whose environment lost DISPLAY / WAYLAND_DISPLAY); text names `systemctl --user import-environment DISPLAY WAYLAND_DISPLAY` |
| `DESKTOP_FROM_COMPOSITOR` | warn | desktop Linux: a claimed screen's position came from Mutter DisplayConfig because the reporting process has no X11 display (`desktop.source` = `compositor`); correct, but the environment wants the same fix |
| `SEGMENT_FLAT_2D` | warn | a live window spans this screen but its segment has no DP |
| `TRACKER_DOWN` | warn | the screen's claim says tracking is supported and a DP is bound, but no DP on it is tracking for more than 5 s while a viewer is tracked elsewhere |
| `PLUGIN_NOT_READY` | critical | the claiming plug-in's platform state is not READY (text = the plug-in's hint, verbatim) |
| `SERVICE_HEADLESS` | info | system-level: snapshot built without a service; live rows are absent (text names `source_detail` when the CLI knows why, §3.5) |
| `DP_DEGRADED` / `DP_STALE` | warn / critical | a bound DP's backend state |
| `CONV_CRASH_LOOP` | critical | system-level: a conversion capability is `FAILED(crash_loop)` (5 abnormal host exits in 10 min; retried after 30 min) |
| `CONV_RESEARCH_MODEL_ENABLED` | warn | system-level: a task is served by a `RESEARCH_ONLY` model, or by an `UNKNOWN`-licence one while `AllowResearchOnly` is on (the provider row's `research_opt_in`). An `UNKNOWN` row with the setting off is one nothing settled yet (a headless describe with no model loaded) and does not warn; the text says "AllowResearchOnly is on" only when it is. The grandfathered `dp-lift` adapter never raises it |
| `CONV_TASK_UNSERVED` | warn | system-level: a task had ordered candidates but every one is terminal (nothing selected) |
| `CONV_CPU_STAGING` | info | system-level: a live conversion stream copies through the CPU (no GPU-shared import) |

Texts are one sentence each and say what to do, following the vendor dashboard's
"Title: fix" pattern.

## 5. Service plumbing

Three session-free RPCs on the DIAG class, appended to `proto.json`:

| RPC | Returns | Notes |
|---|---|---|
| `system_get_status_generation` | `{topology, status}` | the poll; two `uint64` |
| `system_get_status_snapshot` | the fixed-size head: runtime, plugins[], screens[] (vendor cell included), workspace, client ids | crosses like `xrt_screen_list` does today |
| `system_get_client_segments(client_id)` | that client's `xrt_segment_metrics` + owner screen + window rect + presenter + lease + integrity counters | read-only; lifts the own-session restriction of `compositor_get_segment_metrics` for DIAG only |
| `system_get_conv_provider_row(index)` / `system_get_conv_task_row(index)` | one conversion row + the generation (§3.2) | ADR-053; appended to `proto.json`; one row per reply keeps each under 1 KB |

Generation bumps: `topology` on a screen-registry re-probe (the existing
`WM_DISPLAYCHANGE` / `WM_DEVICECHANGE` / registry-change path, the Linux DRM poll, the
macOS reconfigure callback, the fallback plug-in's 10 s re-probe timer) **only when the
re-probe changed the screen table** (the instance's display generation moved) **or the
active plug-in** (its id, or whether it is the fallback) — a re-probe that finds the world
as it was bumps nothing, so a watcher does not refetch an identical snapshot every 10 s —
and on a plug-in state change; `status` on any client
connect / disconnect / focus change, any segment table `generation` move, any owner
hand-off, any lease change, any `is_tracking` edge, any plug-in `change_counter` move, and
on a 2 s timer so a missed event costs at most 2 s. The snapshot is rebuilt lazily on the
first RPC after a bump, not on every bump. On desktop Linux the "DRM poll" is the service's
own feeder (`service_drm_hotplug_linux.c`): kernel `SUBSYSTEM=drm ACTION=change` uevents on
a raw `NETLINK_KOBJECT_UEVENT` socket (no libudev), or a 2 s poll of
`/sys/class/drm/card*-*/status` where the socket is unavailable; either posts
`ipc_server_request_display_reprobe("drm hotplug")`, whose world-event refresh always
re-resolves the screen registry.

A cable reseat can be re-probed while the compositor still lists the output at its old
rect but the kernel's EDID reads back empty. Such a monitor keeps the identity (EDID
triple, so the same monitor id and screen key) last read on the same output name /
connector and desktop rect, for up to 30 s (`target_plugin_edid_carry`, one WARN line),
and a follow-up re-probe is requested so the real EDID is read again — instead of the
screen table publishing a removal plus an `???-0000-00000000@<output>` screen and then
the reverse. A monitor with no EDID on an output never seen before still gets the `???`
key.

The `[HEALTH]` and `[RENDER]` emitters read from the same structs the snapshot reads, so
the log and the dashboard cannot drift (`emit_health_if_elapsed` becomes a formatter over
`struct service_health`).

Budget: one DIAG slot (quota 4) per live consumer; the panel and the CLI `--watch` are
one consumer each. An elevated consumer cannot connect and gets the headless fallback,
labelled as such.

## 6. The plug-in slot

```c
/*!
 * Vendor summary for ONE screen this plug-in claimed (ADR-051 D2). Appended per
 * ADR-020 (struct_size-gated, no ABI bump); announced by
 * XRT_PLUGIN_IFACE_HAS_GET_SCREEN_STATUS; NULL = "no vendor status".
 *
 * PASSIVE: this call must not create or touch a tracker, lens, display or
 * weaver handle, must not create a per-call vendor instance, and must return
 * in < 20 ms. It may be polled every 2 s by the service and by diagnostic
 * processes. Bump @ref change_counter on the vendor's own device / topology
 * events so a poller can skip an unchanged screen.
 */
xrt_result_t (*get_screen_status)(struct xrt_plugin_instance *inst,
                                  uint64_t monitor_id,
                                  struct xrt_plugin_screen_status *out);

struct xrt_plugin_screen_status {
	uint32_t struct_size;            // sizeof, set by the caller
	uint32_t version;                // 1
	uint64_t change_counter;
	bool ready, verified, calibrated;
	enum xrt_plugin_tracker_state tracker;   // NONE, OFF, STARTING, RUNNING, DOWN, UNSUPPORTED
	enum xrt_plugin_lens_state lens;         // L2D, L3D, UNKNOWN
	char model[32], serial[32];
	uint32_t warning_count;
	struct { char code[32]; uint8_t level; char text[96]; } warnings[8];
	char dashboard_command[160];     // "{serial}" / "{monitor_id}" placeholders; "" = none
};
```

`sim_display` fills `ready = verified = calibrated = true`, `tracker` from
`SIM_DISPLAY_FAKE_TRACKING` (RUNNING, square-waved to DOWN by `_PERIOD_MS`), `lens` from
the mode it is in, `model = "Sim"`, no dashboard command, and one `info` warning saying it
is the simulation. That gives every row of the UI a value on a two-monitor box with no
hardware.

The Leia plug-in would fill it from a handle-free vendor SDK query (§9, open) and bump
`change_counter` from the SDK's device-connected / disconnected / display-not-connected
events, keeping its one long-lived vendor instance.

## 7. The CLI

| Verb | Today | After |
|---|---|---|
| `info [--json]` | static bug-report dump, one display block | unchanged content plus `schema`; the display block is replaced by a pointer to `status` |
| `displays [--json] [--claims]` | EDID list, claims | unchanged shape, `schema: 1`, serial and mm filled |
| `clients [--json]` | client list over DIAG | unchanged; gains `presenter`, `lease`, `window`, `owner_screen` |
| **`status [--json]`** | — | the snapshot, once: service if reachable, else headless (labelled) |
| **`status --watch [--interval ms]`** | — | long-lived; one NDJSON line per generation change, 2 s floor, `--interval` raises it; text mode redraws a table in place |
| `selftest` | per-check PASS/FAIL | one added check: every VERIFIED claim has metres (the 0 m trap), warn not fail |

Text layout of `status` (the table the panel mirrors):

```
DisplayXR 2.32.0 (v2.32.0)  ·  source: service (gen 17/2412)  ·  plug-ins: leia-sr READY, sim-display fallback
SCREENS  2 monitors · 2 claimed (2 VERIFIED) · 2 tracking
 #  device        name                 desktop              mode          claim                 tracking   lens  vendor        warnings
 0  \\.\DISPLAY1  AUO B194             3840x2160 @0,0 x2.5  3840x2160@60  leia-sr VERIFIED      TRACKING   3D    AL  QALA…0011  —
    roles: OS main · runtime default · vendor primary · DPs: client 3 d3d11 primary (OK)
 1  \\.\DISPLAY5  Acer SpatialLabs DS1 3840x2160 @3840,0 x3  3840x2160@60  leia-sr VERIFIED      TRACKING   3D    D1  QI01…0117  —
    roles: — · DPs: client 3 d3d11 segment (OK)
WINDOWS  1 client
 3  cube_handle_d3d11_win.exe  APP  APP_HWND  lease slot  window 3018,285 1664x2093  owner DISPLAY5
    segments gen 41: [DISPLAY1 0,0 822x1875 woven eyes=DP] [DISPLAY5 822,0 842x1875 woven eyes=DP]
    views 2/2 (reported 4)   paint 1811 present 1809 skip 2   weave: scanout
```

## 8. The Control Panel — now the DXR Dashboard

**The panel is the Avalonia app `displayxr-dashboard.exe`** (`src/dashboard/`, .NET 10 /
Avalonia 11, the vendor dashboard's toolset and visual language: a left navigation rail
with badges, cards, chips and badges). It replaced the ImGui Control Panel, which has since been
removed from the tree and the installer (an in-place upgrade deletes the stale
`displayxr-control-panel.exe` and its Start Menu shortcut). Pages: **Home** (the Overview below), **Displays**,
**Windows**, **Components** (what is plugged in, by role: display processors, the workspace
controller and how it is launched, present owners, input providers, the conversion module,
a stereo camera source, diagnostics clients), **Performance**, **Developer**; the header carries the source pill
(`source: service · gen t/s` or headless), Refresh and Copy diagnostics (the snapshot
JSON). Build / run / debug and the exact feed cadence: [`src/dashboard/README.md`](../../src/dashboard/README.md).
**Linux ships it too:** the `.deb` and the tarball carry `displayxr-dashboard` (self-contained
.NET single file, beside `displayxr-cli`, with a menu entry), CI-smoked on Ubuntu 22.04 /
24.04 / 26.04 — see the README's Linux section.
The mockup below predates it and still describes the content; the desktop map is an
Avalonia custom-drawn control rather than an ImGui draw-list, and each Displays card
carries the phase-7 per-screen display-processor selector when the CLI offers it.

The panel keeps its rules (asInvoker, links no runtime code, spawns the CLI) and changes
how it spawns it: once, `displayxr-cli status --watch --json`, reading NDJSON from the
child's stdout on a thread, instead of re-running `info` on each click. `Refresh` stays as
a manual kick (`SIGUSR1`-style: the panel closes and respawns the child). The nine
sections become tabs, which the panel's own design already asked for:

```
┌ DisplayXR Control Panel ─────────────────────────────────────────────────────────────┐
│ [Overview] [Displays ●] [Windows] [Performance] [Developer]           source: service │
├──────────────────────────────────────────────────────────────────────────────────────┤
│ Displays   2 monitors · 2 claimed (2 verified) · 2 tracking                 Copy list │
│ ┌──────────────────────────────────────────────────────────────────────────────────┐ │
│ │ ● AUO B194                              [OS main] [runtime default] [vendor primary]│
│ │   \\.\DISPLAY1 · 3840×2160 @ 60 Hz · (0,0) · ×2.5 · 344×194 mm                   │ │
│ │   leia-sr · VERIFIED · QALA2137AL0011 · d3d11 d3d12 vk gl                        │ │
│ │   tracking TRACKING · lens 3D · DP: client 3 d3d11 primary OK                    │ │
│ │   vendor: ready · verified · calibrated · tracker RUNNING     [Open in vendor ↗] │ │
│ ├──────────────────────────────────────────────────────────────────────────────────┤ │
│ │ ▲ Acer SpatialLabs DS1                                                           │ │
│ │   \\.\DISPLAY5 · 3840×2160 @ 60 Hz · (3840,0) · ×3.0 · 340×190 mm                │ │
│ │   leia-sr · VERIFIED · QI012321D10117 · d3d11 d3d12 vk gl                        │ │
│ │   tracking TRACKING · lens 3D · DP: client 3 d3d11 segment OK                    │ │
│ │   vendor: ready · verified · calibrated · tracker RUNNING     [Open in vendor ↗] │ │
│ │   ▲ SEGMENT_FLAT_2D: A window spans this screen but its segment has no display … │ │
│ └──────────────────────────────────────────────────────────────────────────────────┘ │
│ Desktop                                                                               │
│ ┌────────────────────┐┌────────────────────┐   each monitor to scale; live windows  │
│ │ DISPLAY1      ┌────┼┼───┐                │   drawn as outlines with the seam and  │
│ │               │cube│┆   │                │   the owner screen highlighted          │
│ │               └────┼┼───┘                │                                         │
│ └────────────────────┘└────────────────────┘                                         │
└──────────────────────────────────────────────────────────────────────────────────────┘
```

**Overview** keeps today's runtime / DP / GPU-topology / self-test blocks, plus one line
per the vendor dashboard's Home rule: "2 screens · 2 tracking · 1 warning → Displays",
shown only with more than one claimed screen or a warn / critical warning.

**Displays** is the table above. Row order is registry order. The status dot is plain /
ok / warn / critical from the row's worst warning. Chips are the three roles. The badge is
the claim confidence. "Open in vendor" appears only when `dashboard_command` is set. The
desktop map is an ImGui draw-list: monitors to scale, client windows as outlines, the seam
as a dashed line, the owner screen tinted.

**Windows** lists `clients[]`: one card per client with the segment table, the owner, the
per-segment eye source, the view-set counts and, on the same row, the integrity triple
(paint / present / skip) and the weave-placement verdict, never a rate without them
(#1248). A card for a client whose segment has no DP shows the same `SEGMENT_FLAT_2D`
text as the screen row.

**Performance** and **Developer** are the shipped controls and the designed Phase-2 list,
unchanged.

Feed discipline in the panel: the child runs only while a status page (Home, Displays,
Windows) is on screen and the window is not minimised, the last snapshot is kept through a child restart, "no
service — headless" is a banner, and the tab badge counts warn / critical only.

## 9. Open items on the vendor side (proposals, not commitments)

Agreed with the vendor's runtime session on 2026-10-09; each needs David's go on that
side and is tracked here so the runtime work does not block on it:

1. **A handle-free per-display status query in the vendor SDK**, e.g.
   `srGetDisplayStatus(displayId) → {verified, calibrated, trackerState, lensState,
   warnings[], changeCounter}`, wrapping the vendor's Windows tables and Linux `/run`
   files. The plug-in fills §6 from it. Its dispatch slot must be reserved on
   `#tmp-multi-monitor` first (next-free rule). Until it exists the plug-in fills what it
   already knows (claim, FPC verified, tracker-per-device capability) and leaves
   `tracker` / `lens` UNKNOWN.
2. **The vendor dashboard forwards arguments to its running instance**:
   `LeiaSRDashboard.exe --page displays --display <serial>`; today a second launch only
   raises the existing window. That string is what the plug-in hands over as
   `dashboard_command`.
3. **The vendor's `DISPLAY_TOPOLOGY_CHANGED` event fires on Windows** so the plug-in's
   `change_counter` moves on hotplug without polling. The runtime keeps its own
   `WM_DISPLAYCHANGE` path regardless.
4. **The reverse read**: the vendor dashboard's planned "claimed by DisplayXR" column
   reads `displays --claims --json` (§3.1); the shape is frozen for it.

Polling rules the plug-in must follow, in its own words from the vendor session: one
long-lived SR instance (every instance is a client of the vendor service); only the
passive enumerate / capabilities / config-resolve calls on the 2 s tick; never a tracker,
lens or display handle per tick (a tracker handle wakes that screen's camera; a lens
enable is a shared vote that `destroy` does not withdraw); config resolve at most every
10 s.

## 10. Phasing

| Phase | Content | Depends on |
|---|---|---|
| **0** landed | `displays --claims --json`: `schema`, claim serial, mm; `selftest` metres check | — |
| **1** ✅ landed | `xrt_display_status.h`; headless builder `target_status_snapshot_build_headless` (targets/common) + pure `u_status_warnings_derive` / `u_status_snapshot_to_cjson` / `u_status_snapshot_format_text` (aux_util); `displayxr-cli status [--json]` (`status_fetch_service` stub for phase 2); warnings §4; `struct ipc_service_health` + `ipc_server_get_health` behind `[HEALTH]`, `struct comp_d3d11_render_diag` + `comp_d3d11_service_get_render_diag` behind `[RENDER]` (log lines byte-identical); `tests_status_snapshot` | — |
| **2** ✅ landed | the three DIAG-only RPCs (`system_get_status_generation`; `system_get_status_snapshot(screen_index)` = `xrt_status_head` + one screen row; `system_get_client_segments(client_id)` = one client row + its raw `xrt_segment_metrics`) — fixed-size by-value replies, each stamped with its generation; the service snapshot (`ipc_server_status.c` + `target_status_snapshot_build_service`, registered by the service target as `ipc_server_status_provider`) with `topology` / `status` counters bumped on connect / disconnect / re-probe and on whatever a status read finds moved (screen list, plug-in state, client flags, presenter, lease, window, segment generation, owner, DP backend, `is_tracking` edge, mode), 2 s floor, lazy rebuild; Windows `native` from DisplayConfig's preferred mode (`NOT_NATIVE` can fire); `status` over DIAG with labelled headless fallback, `status --watch [--interval ms]` (NDJSON with `--json`); `clients` gains presenter / lease / window / owner_screen; `tests_status_ipc` | 1 |
| **3** ✅ | plug-in slot `get_screen_status` + `sim_display` implementation + iface doc — **landed** (slot first; its consumer arrives with 1/2) | 1 |
| **4** | The DXR Dashboard (`src/dashboard/`, Avalonia): pages, long-lived `--watch` child, Displays + Windows pages, desktop map, Home summary line | 2 |
| **5** ✅ landed | MCP `get_status_snapshot` (session-free, returns `displayxr-cli status --json` verbatim) | 2 |
| **6** | the vendor plug-in fills the cell from the SDK query; "Open in vendor" | 3 + §9.1–9.2 |
| **8** ✅ landed | components by role + user-customizable launch settings (§13): `workspace list [--json]` (`active_id`, registration values, live `connected` / `pid`, `launch` {mode, hotkey, source}), `workspace set / reset / launch / hotkey-suspend`; `info --json` `workspace_controllers[]`; `service.json` `controllers` map; the combo grammar; the hook matches the configured combo exactly; DIAG `system_reload_service_config`, `system_workspace_launch`, `system_workspace_hotkey_suspend`; tray shows the configured combo; `tests_service_workspace_config`, `tests_ipc_proto` | 2 |
| **7** ✅ landed | per-screen display-processor preference (§12): stable screen `key`; `u_setting_get_preferred_plugin_for_screen` (env / per-user / HKLM); the resolver rule; `claim.forced` / `preferred_plugin` / `preferred_source` / `apply` + `CLAIM_FORCED`; `dp use|reset --screen`, `dp list` `screens[]`; DIAG `system_request_display_reprobe`; the service recreates a changed screen's segment DPs on re-probe; `tests_target_screen_pin`, `tests_u_setting_per_screen` | 2 |

Phases 1–3 are runtime PRs with CI coverage (`tests_ipc_proto.py` for the appended
messages, a `tests_status_snapshot` unit test over a synthetic registry, the headless
`selftest` gate). Phase 4 is a panel PR verified on the two-panel rig and on a two-monitor
sim_display box. Nothing in 0–5 waits on the vendor.

## 11. Non-goals

- Per-screen settings with provenance: that is the vendor dashboard's model and stays
  there; the runtime's own settings keep the Performance / Developer tabs.
- Inter-display pose or a space-graph view (display spatial model, #46).
- A web UI: the snapshot is the contract, so one can be added later without touching the
  service.
- Any action that wakes a camera or votes on a lens.

## 12. Per-screen display-processor preference (phase 7)

"Two Leia displays, sim-display on one and Leia on the other" — a per-screen override of
the claim resolution. Landed in phase 7; it lifts the §11 non-goal. The dashboard writes
the preference through the same store the CLI does and shows the result in the snapshot.

### 12.1 Screen key

Every screen has a `key` that survives a reboot, unlike the per-boot `monitor_id`:

```
<PNP>-<PROD>-<SERIAL>            e.g.  AUO-B194-0000ABCD
<PNP>-<PROD>-<SERIAL>@<device>   when the EDID serial is 0, or two screens would collide
<PNP>-<vendor serial>            a claim carries a vendor serial, whatever the EDID serial (#2250)
```

`<PNP>` is the 3-letter EDID manufacturer code, `<PROD>` the product code as 4 upper-case
hex digits, `<SERIAL>` the EDID serial as 8. `<device>` is the OS device name — Windows
`DISPLAYn` (the GDI name without its `\\.\` namespace, so the key needs no shell escaping),
the Linux connector, the macOS display UUID. On the two-panel rig both serials are 0:
`AUO-B194-00000000@DISPLAY1`, `ACR-0001-00000000@DISPLAY5`.

**Vendor serial (#2250).** A screen is keyed
`<PNP>-<vendor serial>` (e.g. `SAM-VN022513ET0212`, qualified with `@<device>` only on a
collision) when a plug-in's claim on it carries a serial — the highest-confidence claim
above `FALLBACK`, whichever plug-in wins the screen — because a panel can report a
different EDID product code per input and the device name can move with the port, while
the vendor serial names the panel. A preference stored under the EDID ("legacy") key keeps
matching: the service and the CLI re-key a per-user one in place with one WARN; an app, or an env / machine one, is WARNed
once per process, `dp use --screen <legacy key>` stores under the current key, and
`dp reset --screen` clears either spelling. Windows enumeration did not read the EDID serial
at first, so a screen there may have a preference stored under `<PNP>-<PROD>-00000000@<device>`;
that key is looked up and re-keyed the same way. Derivation: `target_screen_keys_build_ex`
(`targets/common/target_screen_pin.h`), unit-tested.

It appears as `screens[*].key` in the snapshot, `claims[*].key` in
`displays --claims --json` (additive, `schema` stays 1; `claims[*].legacy_key` is the
EDID form when it differs, else null — text output prints `legacy='…'`) and
`screens[*].key` in `dp list --json`. Treat it as an opaque string.

### 12.2 Store and precedence

| tier | where | who writes it |
|---|---|---|
| 1 env | `DXR_PREFERRED_PLUGIN_PER_SCREEN="<key>=<id>;<key>=<id>"` | a launcher / harness |
| 2 user | `"preferred_plugin_per_screen": { "<key>": "<id>" }` in `%LOCALAPPDATA%\DisplayXR\settings.json` (POSIX `$XDG_CONFIG_HOME/displayxr/settings.json`) | the dashboard, `dp use --screen` (no admin) |
| 3 machine | `HKLM\Software\DisplayXR\DisplayProcessors\PreferredPlugin`, value `<key>` (REG_SZ; Windows only) | `dp use --screen --machine` (admin) |

Env beats user beats machine, the `u_setting` philosophy. The accessor is
`u_setting_get_preferred_plugin_for_screen(key, buf, cap, &source)`: allow-listed by
construction (it reads those three places and nothing else), read once per process, every
failure = "not set". The service re-reads the stores before each display re-probe.
`perf reset` keeps the object; `dp reset --screen all` removes it.

### 12.3 Resolution

Per monitor, `target_plugin_resolve_displays` picks (`target_screen_pick_ex`): a
`DXR_SCREEN_PLUGIN` pin, then **the per-screen preference**, then the global
`PreferredPlugin`, then the active plug-in, then confidence / ProbeOrder. The preference
wins when its plug-in is loaded and its `probe_displays` claimed that monitor at any
confidence — sim-display claims every monitor at `FALLBACK`, so "sim on this screen"
always resolves. The active plug-in's "wins every monitor it claims" rule (#1521) yields
to it (logged). A preference for a plug-in that is not loaded or did not claim the
monitor is ignored with one WARN
(`plugin loader: per-screen preference '<key>' -> '<id>' ignored: <reason>`) and the
monitor resolves normally. The registry entry carries `forced` / `forced_source` and the
preference itself (`preferred_plugin` / `preferred_source`, honoured or not).

On the system-default screen the preference also moves that screen's DP — the session's
own (primary) DP: its entry is flagged `primary_override` (what
`xrt_dp_registry_primary_entry` returns) and the scalar `dp_factory_*` follow it. The head
device, eye tracking and rendering modes stay the active plug-in's; only the global
`dp use` changes those.

### 12.4 Snapshot fields

`xrt_status_screen.key` (JSON `screens[*].key`), and on `xrt_status_claim`:

| JSON | values |
|---|---|
| `claim.forced` | `true` when the preference won the screen |
| `claim.preferred_plugin` | the preference, or `null` |
| `claim.preferred_source` | `"user"` / `"machine"` / `"env"`, or `null` |
| `claim.apply` | `"live"` / `"next-session"` (§12.5) |

The global preference (`dp use <id>` without `--screen`) is the top-level `dp_preference` (§3.4).

Warning `CLAIM_FORCED` (info): "Plug-in forced by a per-screen preference (<source>)" —
the dashboard's amber state.

### 12.5 Hot vs next session

| screen / process | what happens after `dp use --screen` | `apply` |
|---|---|---|
| a secondary screen, service path (an IPC app's window spanning onto it) | the CLI asks the service to re-probe (`system_request_display_reprobe`, DIAG); the service re-reads the stores, rebuilds the registry and hands the new screens to every client's segment manager; a screen whose plug-in changed gets its segment DP released and recreated with the new plug-in on the next frames, with the lifecycle's hysteresis (WARN `segments: screen 0x… now claimed by '<id>' (was '<old>') — segment DP recreated`) | `live` |
| the system-default (primary) screen, service path | the registry changes at once, but the session's own DP never swaps live (plugin-discovery §4.2): the next session the service starts on it — or the service's next start — weaves with the new plug-in. Its 3D-mode table (`mode_3d`) stays the head device's at every time; `mode_3d.reason` says so (ADR-066 C1.3) | `next-session` |
| any screen, in-process app | in-process apps do not re-probe: every new session resolves the stores at instance create | `next-session` |

No reachable service (none running, or an elevated prompt on Windows): the CLI says
"applies on next launch".

### 12.6 CLI

```
displayxr-cli dp use <id> --screen <key> [--machine]   # per-user; --machine = HKLM (admin)
displayxr-cli dp reset --screen <key>|all [--machine]
displayxr-cli dp list [--json]                          # + screens[]
displayxr-cli displays --claims [--json]                # + key / forced / forced_source / preferred_plugin
```

`dp list --json` `screens[]`: `{key, device_name, friendly_name, effective_plugin,
preferred_plugin|null, preferred_source|null, forced, apply, candidates}`, from the headless
snapshot (what a process starting now resolves). `candidates` is
`[{plugin_id, confidence}]`: every plug-in whose `probe_displays` claimed that monitor, at
any confidence, in ProbeOrder (`target_plugin_get_monitor_candidates`, filled where the
resolver collects the claims, `target_screen_collect_candidates`). It is absent when the
resolve asked only the active plug-in (the POSIX claim-source shortcut), since the list
would then be incomplete. Additive; `schema` unchanged.

**In the dashboard** the per-screen selector on each Displays card is the one place a
screen's DP is chosen: "Auto (<effective>)" first, then only that screen's `candidates` —
the plug-ins that can actually drive it, so a box with Leia + sim on one panel and vendor2
+ sim on another offers each panel its own pair — falling back to every registered plug-in
when the CLI lists no `candidates` (older CLI). Home shows each screen's effective DP
read-only with a link to Displays. The global `PreferredPlugin` (`dp use <id>`, one plug-in
for every monitor) has no selector: when one is set, Developer (and Home) show it as an
amber notice — "A machine-wide display-processor override is set: <id> (applies to every
screen)" — with a "Clear machine-wide override" button (`dp reset`, admin; a failure shows
the CLI's message verbatim). Unset, nothing about it is shown.

## 13. Components and launch settings (phase 8)

The dashboard shows the connected components **by role**. A *workspace controller* is a
client class that hosts other apps' 3D windows; the runtime never knows a product name —
a controller is its registration (`WorkspaceControllers\<id>`, or the POSIX manifest) and,
while it runs, a `CONTROLLER`-class IPC client verified against that registration (#960).

### 13.1 What the dashboard reads

`displayxr-cli workspace list --json` — one object per registered controller (`id`,
`display_name`, `vendor`, `version`, `binary`, `registered`, `connected`, `pid`, `launch`),
plus `active_id` (the one the service spawns) and `dev_override`. `connected` / `pid` are
`null` when no service is reachable; the CLI never auto-starts the service for this read.
`info --json` carries the same objects headless as `workspace_controllers[]`.

### 13.2 What the dashboard writes

| control | CLI | applies |
|---|---|---|
| hotkey | `workspace set <id> --hotkey "<combo>"` / `--no-hotkey` | live (`system_reload_service_config`); hook re-installed with the new combo |
| mode | `workspace set <id> --mode auto\|disabled` | live; `disabled` removes the hook, stops future launches and — exactly like the tray's Disable — terminates a running controller |
| defaults | `workspace reset <id>` | live |
| launch now | `workspace launch <id>` | refused with a reason when disabled, already running, not the active controller, or no service |
| capture box | `workspace hotkey-suspend on` while capturing, `off` after | the hook is out so the box sees the current combo; 60 s safety timeout |

Combo grammar, store, precedence and the RPCs:
`docs/specs/runtime/workspace-controller-registration.md` § *Launch settings*.

### 13.3 What it does not do

No new controller registration from the dashboard (installers own the registry); no
multi-controller switching UI yet (`workspace_binary` stays the selector, and `active_id`
reports it); no per-controller settings on macOS beyond storage — there is no
service-owned global hook there yet.
