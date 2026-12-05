# Plug-in Discovery Contract

**Audience:** Vendor integrators shipping a display-processor plug-in DLL,
and runtime engineers maintaining the discovery path.

**Status:** v1. Windows shipping. macOS shipping as of issue #267 —
runtime dylib has zero `sim_display_*` symbols in its link line, the
`DisplayXR-SimDisplay.dylib` plug-in is discovered via the JSON
manifest path described in §3, and `scripts/build_macos.sh` packages
+ wires up the plug-in for dev runs via `XRT_PLUGIN_SEARCH_PATH`.
Linux **ships** as well: the same loader code (POSIX branch in
`target_plugin_loader.c`), hardware-validated on Vulkan + X11, with the
plug-in installed from the `.deb` attached to every `v*` release (#781).

The loader also runs inside `displayxr-service.exe`, not only inside apps:
a display processor is an **in-process, shared-fate component of the
service** (see `docs/architecture/service-architecture.md` §1.4 / §5) —
if it hangs, calls `exit()`, or corrupts the heap, the service and every
connected client go with it. For the same reason a development build must
never register a plug-in DLL living in a worktree or build directory under
a live service (#943): the service holds the DLL and its stale code for its
whole lifetime.

The ADR-054 component verbs are **implemented** for this class (N3b,
#2049): the optional `Enabled` value (§2), the per-user HKCU overlay for
`Enabled` and `PreferredPlugin` (§2.1), the manifest's `enabled` (§3.1),
and `displayxr-cli dp list | enable | disable | use | reset`; a change to
either value under a running service is picked up live (§4.2a, #2051).

This document is the **runtime ↔ plug-in discovery contract**. The
C-ABI side — the negotiation entry point, the `xrt_plugin_iface` vtable,
the `xrt_plugin_display_info` struct — lives in `xrt/xrt_plugin.h`. The
architectural rationale lives in
`docs/adr/ADR-019-vendor-plugin-aux-boundary.md`. The broader plan is in
`docs/roadmap/vendor-plugin-architecture.md`.

---

## 1. Lifecycle

For each process that loads `DisplayXRClient.dll` (any OpenXR app, the
DisplayXR shell, …):

1. **First call to `xrCreateInstance`** triggers the runtime-side loader
   (`target_plugin_loader.c`).
2. Loader **enumerates registered plug-ins** from the platform's
   discovery root (Windows registry / POSIX manifest dir; see §2-3).
3. Entries are **sorted by `ProbeOrder` ascending** (lower runs first;
   missing defaults to 100). Vendors publish at **50**, the
   sim-display fallback at **200**.
   - **`PreferredPlugin` override (§2.1 / §3.3):** if the user has pinned a
     plug-in id, the loader tries that entry **first**, before the sorted
     order. A stale or failed preference falls through to the normal order,
     so it can never brick discovery. The override is **sticky for the
     process** — the mid-install re-scan (step 5 below / `refresh_active`)
     will not auto-adopt a different plug-in while a preference is set.
     Because the loader is **one-shot per process**, changing the
     preference takes effect on the **next** process: a running service must
     be **restarted** for the switch to apply to live sessions.
   - **`Enabled` (§2 / §2.1 / §3.1, N3b):** an entry whose `Enabled` is 0
     (per user or machine-wide) or whose manifest says `"enabled": false`
     is **never tried, by any scan** — not here, not by the display-claim
     collection (§3.4 / ADR-015, so the per-monitor registry stops
     offering it), not by the mid-install re-scan or the hotplug rescan.
     It is still listed by `dp list` (so it can be re-enabled). A disabled
     `PreferredPlugin` falls through to the ProbeOrder sort with one WARN:
     `Enabled=0` is the stronger verb.
4. For each entry, in order:
   - `LoadLibraryExW` / `dlopen` the DLL/`.dylib`.
   - Resolve the single exported symbol `xrtPluginNegotiate`.
   - Call it with `XRT_PLUGIN_API_VERSION_CURRENT` + a host iface. The
     plug-in returns its own `xrt_plugin_iface *` and the API version
     it speaks. Version mismatch → `XRT_ERROR_PROBER_NOT_SUPPORTED`,
     skip.
   - If the iface carries `get_platform_state` (§4.1), call it and record
     the plug-in's platform state + hint against the entry — **before**
     `probe()`, so a plug-in about to decline can still say why. The state
     is advisory: it never stops the loader from calling `probe()`.
   - Call `iface->probe(&inst)`. `XRT_ERROR_PROBER_NOT_SUPPORTED` is a
     clean "no matching device" decline (logged at INFO); any other
     `XRT_ERROR_*` is a hard failure (logged at WARN). Either way, the
     loader skips to the next entry.
   - First plug-in whose `probe()` returns `XRT_SUCCESS` **wins**. The
     loader caches `(iface, inst)` for the process lifetime; subsequent
     registry entries are not attempted.
5. The DLL handle is intentionally leaked. The cached iface's function
   pointers feed into `xrt_system_compositor_info`'s
   `dp_factory_*` fields, which the compositor calls on `xrCreateSession`
   (potentially long after `xrCreateInstance` returned). Unloading the
   plug-in would invalidate those pointers; one process, one plug-in,
   for the process's lifetime.
6. If no entries claim the system (registry empty, every probe declined),
   `target_plugin_get_active()` returns `NULL` and the sim_display
   builder fails `XRT_ERROR_DEVICE_CREATION_FAILED` — apps see
   `xrCreateSession` fail. The runtime no longer has any in-tree
   static-link fallback (removed in #287); install at least one
   DisplayProcessor plug-in DLL (e.g. the in-tree
   `DisplayXR-SimDisplay.dll`) for the runtime to be usable.

### 1.1 The per-monitor DP registry follows the active plug-in

Two things pick the display processor: the scalar `dp_factory_*` fields
(always the **active** plug-in from step 4) and the per-monitor
`xrt_dp_factory_registry` built from every registered plug-in's
`probe_displays()` claims. In-process D3D11/D3D12/VK/Metal read the scalar;
in-process GL and the D3D11 service compositor read the registry. So the
**active plug-in wins any monitor it claims** in the registry too
(`target_plugin_resolve_displays`, #1521) — which means `ProbeOrder`
forcing (`scripts\run_cts.ps1 -Plugin <id>`, `register_dev_plugin.bat`) and
`displayxr-cli dp use <id>` both force the *weaving* DP, not just the head
device. Claim **confidence** decides only among the monitors the active
plug-in does **not** claim, so the sim-display `FALLBACK` backstop and
future multi-vendor routing are unaffected. `PreferredPlugin` (§2.1) is
resolved first and outranks both.

**Per-screen preference (display dashboard phase 7).** A per-screen
preference (`displayxr-cli dp use <id> --screen <key>`; env
`DXR_PREFERRED_PLUGIN_PER_SCREEN` > per-user `settings.json` > HKLM
`DisplayProcessors\PreferredPlugin\<key>`) outranks, for that one monitor,
the global `PreferredPlugin`, the active-plug-in rule and confidence — only a
`DXR_SCREEN_PLUGIN` pin outranks it. It wins when its plug-in is loaded and
claimed the monitor at **any** confidence (sim-display's `FALLBACK` claim
included); otherwise it is ignored with one WARN and the monitor resolves as
above. The entry is marked `forced` with its source. On the system-default
screen it also moves the primary DP (`primary_override`, scalars follow); the
head device stays the active plug-in's, and so do its rendering modes: the
screen's 3D-mode table (`status --json` `screens[i].mode_3d`, ADR-066 C1.3)
stays the head device's at every time, now, at the next session and after a
service restart, and says so (`mode_3d.driver` names the head's plug-in, the
top-level `reason` that the chosen plug-in only weaves the screen). Only a
global `dp use <id>` changes it. The service re-reads the preference on
every re-probe (§4.2) and recreates a changed **secondary** screen's segment
DPs; the primary DP never swaps live, so the primary screen's choice applies at
the next session / service start. The screen key is the EDID form
`<PNP>-<PROD>-<SERIAL>[@<device>]`, except that a screen
is keyed `<PNP>-<vendor serial>` as soon as any plug-in's claim on it (above
`FALLBACK`) carries a serial — the product code and device name can change
with the cable or port, the vendor serial cannot (#2250). A preference stored
under a screen's EDID-form ("legacy") key still matches it: the service and the CLI re-key
a per-user one in place (one WARN; an app only WARNs, as for an env / machine one),
and `dp reset --screen` accepts either spelling. Key format, store and the
hot/next-session matrix: `docs/roadmap/display-dashboard.md` §12.

---

## 2. Windows: registry-driven discovery

**Discovery root:** `HKLM\Software\DisplayXR\DisplayProcessors`

The runtime reads from the 64-bit view (NSIS is 32-bit, which would
otherwise redirect into `HKLM\Software\WOW6432Node\DisplayXR\…`).
Vendor installers MUST use the 64-bit view too — `SetRegView 64` in NSIS,
`KEY_WOW64_64KEY` in Win32 calls.

**Per-plug-in subkey:** `<id>` is a vendor-prefixed short identifier in
kebab-case ASCII. Example layout:

```
HKLM\Software\DisplayXR\DisplayProcessors
├── sim-display           (ProbeOrder=200, ships in runtime installer)
└── <vendor-id>           (ProbeOrder=50,  ships in the vendor's own plug-in installer)
```

**Subkey values:**

| Value             | Type        | Required | Purpose                                                                                                                                  |
| ----------------- | ----------- | -------- | ---------------------------------------------------------------------------------------------------------------------------------------- |
| `Binary`          | `REG_SZ`    | yes      | Absolute path to the plug-in DLL (`C:\…` or `\\server\…`; anything else makes the row malformed). Spaces allowed; no shell-style splitting. |
| `DisplayName`     | `REG_SZ`    | yes      | Human-readable name; logged at probe attempt and at successful negotiate.                                                                |
| `Vendor`          | `REG_SZ`    | no       | Publisher name (e.g. `"Leia Inc."`). Logged at probe attempt.                                                                            |
| `Version`         | `REG_SZ`    | no       | Free-form vendor version string. Logged at successful negotiate.                                                                         |
| `UninstallString` | `REG_SZ`    | no       | Optional, informational (mirrors the plug-in's Add/Remove Programs entry). The runtime never executes it — see §5.                       |
| `ProbeOrder`      | `REG_DWORD` | no       | Lower runs first. Missing defaults to 100. Vendors should use 50; sim-display uses 200 so it's always the fallback.                      |
| `Enabled`         | `REG_DWORD` | no       | 0 = the loader never tries this plug-in, in any scan (§1 step 3). Absent (or any non-zero) = enabled. Installers **do not write it** — it is the user's / administrator's switch (`displayxr-cli dp enable\|disable`, §2.1), and a per-user HKCU value overrides it. |
| `Settings\<KEY>`  | `REG_SZ` / `REG_DWORD` | no | The plug-in's own settings, read by the plug-in ONLY through `host->get_setting` (§2.3, the one options contract — ADR-054 decision 7). Written by `displayxr-cli dp set <id> <KEY> <value> --machine`; a per-user HKCU `Settings\<KEY>` overrides it, and `DXR_DP_<ID>_<KEY>` in the hosting process's environment overrides both. |

**ProbeOrder convention:**

| Range | Use                                                                                  |
| ----- | ------------------------------------------------------------------------------------ |
| `0`   | Reserved for future "highest priority override" plug-ins.                            |
| `50`  | Vendor display plug-ins (real hardware).                                             |
| `100` | Default when `ProbeOrder` is missing. Use only if you genuinely don't care.          |
| `200` | The sim-display fallback. No real-hardware plug-in should use this or higher.        |

**Sample install (PowerShell)** — `acme-panel` is a placeholder vendor id.
Vendor plug-ins install into a **sibling** of the runtime directory,
`C:\Program Files\DisplayXR\Plugins\<Vendor>\`, never inside
`C:\Program Files\DisplayXR\Runtime\`:

```powershell
$dir = "C:\Program Files\DisplayXR\Plugins\Acme"
$key = "HKLM:\Software\DisplayXR\DisplayProcessors\acme-panel"
New-Item -Path $key -Force | Out-Null   # also creates DisplayProcessors if no runtime is installed yet
New-ItemProperty -Path $key -Name "Binary"          -Value "$dir\DisplayXR-Acme.dll"  -PropertyType String -Force
New-ItemProperty -Path $key -Name "DisplayName"     -Value "DisplayXR Acme Panel"     -PropertyType String -Force
New-ItemProperty -Path $key -Name "Vendor"          -Value "Acme Displays"            -PropertyType String -Force
New-ItemProperty -Path $key -Name "Version"         -Value "1.0.0"                    -PropertyType String -Force
New-ItemProperty -Path $key -Name "UninstallString" -Value "`"$dir\Uninstall.exe`""   -PropertyType String -Force
New-ItemProperty -Path $key -Name "ProbeOrder"      -Value 50                         -PropertyType DWord  -Force
```

**Sample install (NSIS)** (`InstallDir "$PROGRAMFILES64\DisplayXR\Plugins\Acme"`):

```nsi
SetRegView 64
WriteRegStr   HKLM "Software\DisplayXR\DisplayProcessors\acme-panel" "Binary"          "$INSTDIR\DisplayXR-Acme.dll"
WriteRegStr   HKLM "Software\DisplayXR\DisplayProcessors\acme-panel" "DisplayName"     "DisplayXR Acme Panel"
WriteRegStr   HKLM "Software\DisplayXR\DisplayProcessors\acme-panel" "Vendor"          "Acme Displays"
WriteRegStr   HKLM "Software\DisplayXR\DisplayProcessors\acme-panel" "Version"         "${VERSION}"
WriteRegStr   HKLM "Software\DisplayXR\DisplayProcessors\acme-panel" "UninstallString" "$\"$INSTDIR\Uninstall.exe$\""
WriteRegDWORD HKLM "Software\DisplayXR\DisplayProcessors\acme-panel" "ProbeOrder"      50
```

The registration may be written before the runtime is installed; the
runtime adopts it when present (§5).

The runtime installer's reference implementation (sim-display, no
`UninstallString`) lives in
`installer/DisplayXRInstaller.nsi` — the section labeled "Vendor
plug-in: sim-display".

### 2.1 `PreferredPlugin` override and the per-user overlay

A single **root-level** value selects a plug-in to try before the
`ProbeOrder` sort. It is **not** a per-subkey value — it lives directly
under the discovery root:

| Location                                              | Value            | Type     | Purpose                                                                                   |
| ----------------------------------------------------- | ---------------- | -------- | ----------------------------------------------------------------------------------------- |
| `HKCU\Software\DisplayXR\DisplayProcessors` (root), then `HKLM\…\DisplayProcessors` (root) | `PreferredPlugin`| `REG_SZ` | The `<id>` of the plug-in to attempt first. Empty / absent = normal `ProbeOrder` discovery. |

Semantics: if the named id is registered, **enabled**, and its `probe()`
succeeds, it wins regardless of `ProbeOrder`. If the id is unregistered or
fails to load, discovery silently falls back to the normal `ProbeOrder`
order; if it is **disabled** (`Enabled` = 0, below) it falls back with one
WARN — `Enabled=0` is the stronger verb. The override is **sticky** — the
mid-install re-scan never swaps it out. A change reaches a running service
through the live re-select path (§4.2a): a secondary screen's segment DP
follows at once, the primary screen's DP at the next session; in-process
apps read it at their next launch.

**Per-user policy (N3b, ADR-054 verbs `enable|disable` and `prefer`).** Two
values are also read from **HKCU**, where they win over HKLM; they are what
`displayxr-cli dp …` writes without admin (`--machine` writes the HKLM
64-bit view instead). **Nothing else is ever read from HKCU** — the plug-in
rows themselves (`Binary`, `ProbeOrder`, …) are HKLM-only, so a per-user key
can never inject a DLL. (The per-screen preference of `dp use --screen` is a
separate store — the per-user `settings.json`, or machine-wide
`DisplayProcessors\PreferredPlugin\<key>` under HKLM, §1.1 — and is
unchanged; the `PreferredPlugin` and `Policy` *subkeys* are reserved and
never read as plug-in rows.)

| Location | Value | Type | Purpose | Written by |
|---|---|---|---|---|
| `HKCU\…\DisplayProcessors\<id>` (overrides `HKLM\…\DisplayProcessors\<id>`) | `Enabled` | DWORD | 0 = the loader skips `<id>` in every scan (logged once per process: `disabled (Enabled=0, user\|machine)`); absent = the HKLM value; HKLM absent = enabled | `displayxr-cli dp enable\|disable <id> [--machine]` |
| `HKCU\…\DisplayProcessors` root, then `HKLM\…\DisplayProcessors` root | `PreferredPlugin` | REG_SZ | as above | `displayxr-cli dp use <id> [--machine]` / `dp reset [--machine]` |

The `Enabled` overlay is the shared component loader's
(`target_component_apply_user_overlay`, ADR-054 N2), so the conversion
root's kiosk rule applies here too: HKLM `DisplayProcessors\Policy\Lock` =
1 makes the machine value win for every row
(conversion-provider-discovery.md §3.1); the `Policy` subkey is reserved
and never read as a plug-in row. `dp enable|disable` refuses an id that is
not registered (HKLM row / manifest) — non-zero exit, nothing written — since
a per-user `Enabled` for it would be an orphan row `dp list` can never show.

This is the non-destructive replacement for the old "delete the vendor
registry key to force sim-display" workaround. Manage it with
`displayxr-cli dp use <id>` / `dp reset` (or the DXR Dashboard); the
default writes HKCU (no admin), `--machine` writes the 64-bit HKLM view
(administrator rights required). `FORCE_SIM_DISPLAY` is unrelated — it only
nudges *builder* priority, not which *plug-in* loads.

```powershell
# Force sim-display for this user, then restore normal discovery:
New-ItemProperty -Path "HKCU:\Software\DisplayXR\DisplayProcessors" -Name "PreferredPlugin" -Value "sim-display" -PropertyType String -Force
Remove-ItemProperty -Path "HKCU:\Software\DisplayXR\DisplayProcessors" -Name "PreferredPlugin"
# Turn a registered plug-in off for this user (what `dp disable acme-panel` writes):
New-ItemProperty -Path "HKCU:\Software\DisplayXR\DisplayProcessors\acme-panel" -Name "Enabled" -Value 0 -PropertyType DWord -Force
```

`displayxr-cli dp list [--json]` shows every registered plug-in with its
`Enabled` and where it came from (the JSON `enabled_source`: `user` = a
per-user HKCU `Enabled` is in force, whatever its value; `machine` =
disabled by HKLM `Enabled` = 0; `manifest` = disabled by the POSIX
manifest; `default` = enabled with no per-user value), the `PreferredPlugin`
override, the N4b provenance verdict, and `*` on the plug-in the loader
would select — a disabled one is never `*`. The JSON also carries
`policy.policy_lock` (bool; the same key `conv list --json` emits): HKLM
`DisplayProcessors\Policy\Lock` = 1, so no row is `user` and a per-user
`dp enable|disable` is ignored — the CLI says so in a `note:` line, and the
dashboard disables its per-user Enabled control (a `PreferredPlugin` is not
under the lock). Always false on POSIX. `displayxr-cli selftest` reports
the better-ranked plug-ins discovery skipped because they are disabled
(`display_processor.skipped_disabled` in `--json`; the `active_plugin`
check's detail in text), so "sim-display is active" on a box with a vendor
panel is never a mystery; a disabled plug-in is never a failure.

### 2.2 `DXR_PLUGIN_EXCLUSIVE` — load one plug-in and nothing else

`PreferredPlugin` and `ProbeOrder` decide which plug-in **wins**. Neither
decides which plug-ins are **loaded**: the per-display claim registry
(§ADR-015 / #69) asks *every* registered plug-in for its claims, so on a box
with a vendor plug-in installed that DLL — and its whole dependency chain — is
`LoadLibrary`d into the process even when sim-display is the active DP.

`DXR_PLUGIN_EXCLUSIVE=<id>` (process environment, all platforms) makes
discovery skip every entry whose id is not `<id>`, **before** any
`LoadLibrary`/`dlopen`. It applies to the active-plug-in walk, the
display-claim collection and the mid-install refresh, and it outranks
`PreferredPlugin` (honoring a preference would load the very DLL the caller
asked to keep out).

This exists for the CTS lanes (#1545, #1523). A `-G d3d11` conformance run on
a box with the Leia SR plug-in installed pulls `SimulatedRealityOpenGL.dll` →
`opengl32` → the NVIDIA GL ICD into the process purely through claim
collection, and the `multithreading` case then faults in an NV ICD worker
thread. `scripts/run_cts.ps1 -Plugin <name>` sets it for the run.

Semantics differing from `PreferredPlugin`, deliberately:

- **No fallback on a miss.** An id nothing is registered under loads *nothing*;
  the loader emits one WARN naming the value and every registered id. A
  silent fallback would defeat the only purpose of the variable.
- **Exact match** on the id (registry subkey name on Windows, manifest `id` on
  POSIX), same comparison `PreferredPlugin` uses.
- **Skipped ≠ rejected.** Excluded entries are not counted by the #1212
  better-ranked-candidate tally, so `displayxr-cli selftest` stays green.
- **Not machine state.** Unset = today's behaviour; nothing is written
  anywhere, and a killed run leaves no trace. `displayxr-cli dp list` still
  enumerates everything that is registered.

Read with CRT `getenv`, like `XRT_PLUGIN_SEARCH_PATH` and
`XRT_PREFERRED_PLUGIN_ID` — set it in the environment the process **inherits**
(a launcher, or the parent shell before `Start-Process`). An in-process client
calling `SetEnvironmentVariableW` after startup is silently ignored; see
[adapter selection](../../reference/adapter-selection.md) § *The `getenv()`
caveat*.

---

### 2.3 Component settings — the one options contract (ADR-054 decision 7, N3c)

Every component class — display processors, input providers
(input-provider-discovery.md § *Component settings*), conversion providers
(conversion-provider-discovery.md §3.9) — carries its per-component settings
the same way, and a component reads them **only through its host iface**,
never from its own environment or an ad-hoc vendor key
(`xrt/xrt_component_settings.h`; the display-processor slot is
`xrt_plugin_host_iface::get_setting(id, key, buf, cap)`, announced by
`XRT_PLUGIN_HOST_HAS_GET_SETTING`, carved from `reserved[]` at an unchanged
ABI). In a satellite or the service the environment is the host's, not the
user's shell, which is why a `getenv` in a plug-in can never be reached by a
CLI verb.

| Tier | Where | Wins over |
|---|---|---|
| 1 — environment | `DXR_DP_<ID>_<KEY>` in the **hosting** process's environment; `<ID>` = the id upper-cased, `-` → `_` (`DXR_DP_SIM_DISPLAY_TRACKING`). Android: the `debug.xrt.` system property of the same name. A set-but-empty variable is unset. | everything — the `u_setting` rule: a launcher, a `.bat` or a harness can always take control back from a setting somebody left behind |
| 2 — user | Windows: `HKCU\Software\DisplayXR\DisplayProcessors\<id>\Settings\<KEY>` (`REG_SZ` or `REG_DWORD`). POSIX: `<id>.settings.json` in the per-user manifest dir (a flat object `{"KEY": "value"}`), next to `preferred`. | tier 3 — unless HKLM `DisplayProcessors\Policy\Lock` = 1, the kiosk rule `Enabled` already follows (§2.1), which hides the user tier (never the environment) |
| 3 — machine / manifest | Windows: `HKLM\Software\DisplayXR\DisplayProcessors\<id>\Settings\<KEY>` (64-bit view). POSIX: the manifest's `plugin.settings` object (§3.1). | the plug-in's compiled default |

Values are strings; the plug-in parses. Keys are `[A-Za-z0-9_]`, not
digit-first, matched case-insensitively (they are registry value names) and
conventionally upper-case. **Only `Settings\*` is ever read from HKCU / the
per-user file**: a per-user store can change what a registered plug-in is
*told*, never which binary loads — the §2.1 rule. `u_setting_is_managed`'s
allow-list (the runtime-policy `DXR_*` levers of
`docs/roadmap/control-panel-performance-settings.md`) is a different store
this contract never touches: a component-owned key is `DXR_<CLASS>_<ID>_<KEY>`,
a runtime-policy lever is a bare `DXR_*`, and neither resolves through the
other.

**Verbs** — one spelling across `dp` / `input` / `conv`
(`cli_component_options.c`):

| Verb | What |
|---|---|
| `displayxr-cli dp options <id> [--json]` | Every key the plug-in declares (`xrt_plugin_iface::describe_settings`, `XRT_PLUGIN_IFACE_HAS_DESCRIBE_SETTINGS`; or the POSIX manifest's `plugin.settings_schema` array `[{"key","type","default","help"}, …]`) unioned with every key the stores hold: key, type (`bool` / `int` / `float` / `string` / `enum` / `secret`), default, effective value and its source (`environment` / `user` / `machine` / `manifest` / `absent`), plus the environment prefix and both store paths. Loads + negotiates the registered binary (no probe) to ask it — the same exposure as `dp list`'s status snapshot. In `--json` every row also carries `values`: for a declared `enum`, the accepted words as an array, else `null` (see *Enum values* below). and `status`: whether the value in force takes effect on this machine (see *Setting status* below). |
| `dp set <id> <KEY> <value> [--machine]` | Writes the per-user store (no admin) or, with `--machine`, the HKLM 64-bit view (admin). Refused on POSIX with `--machine` — the manifest's `settings` object is the machine store there and is edited by hand. An unregistered id or an invalid key is refused with nothing written (the `enable\|disable` rule). After the write the CLI reads the key back and prints *Effective now:* the value the plug-in will actually see and why — including when the environment or `Policy\Lock` overrides what was just written. |
| `dp set <id> <KEY> --stdin [--machine]` | The same write, the value read from standard input instead of the command line: ONE line, the trailing newline (and a CR before it) dropped, nothing after the first line read. An empty line, or one that does not fit the store (255 bytes; 2047 for a `secret`), is refused with nothing written. A value argument and `--stdin` together are refused. Works for any type; it is the way to set a `secret`, since a command line is visible to other processes and kept in shell history. Same verb on `input`, `conv` and `tracking`. |
| `dp unset <id> <KEY> [--machine]` | Removes it from that store; absent is success (POSIX: the per-user file is deleted once empty). |

**Enum values (interim).** The descriptor (`xrt_component_setting_desc`) has
no field for an enum's values; its `help` is documented as "for an enum, the
accepted words". Until a richer descriptor declares them as data, `options
--json` derives `values` from the leading run of an enum's help: two or more
words of `[A-Za-z0-9_.-]` separated by `|` (blanks around a `|` allowed, a
word's trailing `.` dropped), ending at the end of the help, a blank no `|`
follows, or `,` `;` `:` `(` `)` — `sog | ply: ...` gives `["sog", "ply"]`,
`a|b|c -- ...` gives `["a", "b", "c"]`. Anything else, prose first included
(`the 3D kind mode 1 draws: anaglyph, sbs, ...`), gives `"values": null`; at
most 16 words of under 32 bytes (`cli_option_parse.h`,
`tests_cli_option_parse`). A component that wants a drop-down in every front
end writes its enum help as `word|word|word -- explanation`. The descriptor,
the plug-in ABI and the human table are unchanged.

**Setting status — does the value take effect *here*?** A stored value is
not always one the component can honour on this machine: a display-driver
option may need a capability the vendor platform installed here lacks. A
display processor says so, per declared key, through the optional
`xrt_plugin_iface::get_setting_status` slot
(`xrt_component_get_setting_status_fn_t`, announced by
`XRT_PLUGIN_IFACE_HAS_SETTING_STATUS`; the struct and states are in
`xrt/xrt_component_settings.h`, `XRT_COMPONENT_SETTINGS_HAS_SETTING_STATUS`).
It fills an `xrt_component_setting_status` the runtime zero-filled and sized:

| `state` | Meaning |
|---|---|
| `unknown` (0) | Not reported — no slot, an older plug-in, a key it does not report on, or it returned false. Front ends show the stored value alone, as before. |
| `applies` (1) | The value in force takes effect on this machine. |
| `not_supported` (2) | It cannot take effect here. `effective_value` names the value the component uses instead (a value of the setting, e.g. `system`), `note` says why in one sentence. The stored value is kept and still editable: it takes effect on a machine that supports it. |
| `restart_required` (3) | Optional: it differs from what the running process read at init and takes effect after a restart. |

The slot is called on a **negotiated-only** plug-in — no `probe()`, no
instance, no device — once per declared key, by `options` (one load for the
whole list). It may run a bounded capability probe (≤ ~500 ms for the first
key of a process, cached for the rest), must be thread-safe, and must never
open a device, take a camera, change display state or show UI. Strings are
UTF-8, NUL-terminated (the runtime forces it), shown verbatim, never parsed.
An unknown state reads as `unknown`. Input, conversion and tracking providers
do not carry the slot yet; the typedef is shared so they can append it the
same way.

`options` prints one line under the table per reported key that has
something to say:

```
	MULTI_VIEWER             status: NOT SUPPORTED here — <note> (using 'system')
	SOME_KEY                 status: takes effect after a restart — <note>
	OTHER_KEY                status: applies — <note>          (only when a note is given)
```

and every `options --json` row carries a `status` object, always present
(other keys unchanged):
`"status": {"state": "applies" | "not_supported" | "restart_required" | "unknown", "effective_value": "<word>" | null, "note": "<sentence>" | null}`
— `effective_value` is non-null only for `not_supported`.

**Secrets.** A setting declared with type `secret`
(`XRT_COMPONENT_SETTING_TYPE_SECRET`, announced by
`XRT_COMPONENT_SETTINGS_HAS_SECRET_TYPE`) is a credential: a licence key, an
API token. It is stored through this same store, in the same tiers (per user
by default), written with the same `set` verb and read by the component
through the same host slot. What differs:

- **It is never shown.** `options` prints `<set>` or `<unset>`; in
  `options --json` its row has `"secret": true`, `"value": null` and
  `"set": true|false`; `set` and `unset` confirm without echoing the value;
  nothing in the runtime logs a setting value. Every row of `options --json`
  carries `secret`.
- **It is set through standard input.** `set <id> <KEY> --stdin` reads the
  value from standard input (the Dashboard writes it there), so it never
  appears on a command line. A secret given as an argument is still accepted,
  so existing scripts keep working, with one warning line on stderr
  recommending `--stdin`.
- **It may be longer.** An ordinary value is capped at 255 bytes. A secret
  may be up to 2047 bytes (`XRT_COMPONENT_SETTING_SECRET_MAX` = 2048 with the
  terminator), because a licence key is often a signed token rather than a
  product key: an RS256 JWT's signature alone is 342 characters. 2048 is also
  the practical ceiling of a deep-link URL and the size of an activation
  token, and it fits one frame of the satellite channels. The component reads
  it into a buffer of that size. The per-user tier, the environment and the
  Windows machine tier carry the full length; a POSIX manifest's `settings`
  object keeps the 255-byte cap, and a manifest is no place for a secret.
- **The per-user file is owner-only.** On POSIX `<id>.settings.json` is
  written with mode 0600, whatever it holds.
- **Redaction follows the declaration.** The store holds strings and does not
  know which are secret: every reader that shows values redacts by the
  declared type (the binary's `describe_settings`, or the manifest's
  `settings_schema`). When there is no declaration for a key (the binary could
  not be loaded to declare, or the key is stored but not declared), a key
  whose name is, or ends in `_` and, `KEY`, `TOKEN`, `SECRET`, `PASSWORD` or
  `PASSPHRASE` is redacted too. Hiding an undeclared key costs a redacted
  cell; the other mistake prints a licence key.
- **Its default is empty.** A default is not a secret.

**When it applies.** A display processor reads its settings at init through
the host iface (sim-display resolves each key once per process and caches
it), so a write reaches the **next session / service start**; the verbs
never poke the running service — restart it, or launch a fresh app. (Input
providers: the same. Conversion providers differ: the running service
re-describes on its registry watch, conversion-provider-discovery.md §4.1, so
a `conv set` reaches the next re-describe.)

**Reference implementation and the guard.** `drivers/sim_display/sim_display_settings.c`
is the one place sim-display reads a knob: `dp options sim-display` lists all
of them (`TRACKING`, `TRACKING_PERIOD_MS`, `OUTPUT`, `FORCE_MODE`, `WIDTH_M`,
`HEIGHT_M`, `NOMINAL_Z_M`, `PIXEL_W`/`PIXEL_H`, `STRICT_PANEL`,
`INTERLACE_PERIOD`, `METAL_SNAP_PERIOD`, `LENS`, `WEAVE_SCOPE`, `ZONE_*`,
`WISH_QUANTIZE`, `LIFT*`, `STEREO_CAMERA*`, `WEBCAM_*`). The former
`SIM_DISPLAY_<X>` / `SIM_DISPLAY_FAKE_<X>` environment names stay aliases for
**one release** (a deprecation WARN once per key), read in that shim and
nowhere else: `lint.yml`'s `sim-plugin-getenv-guard` fails any `getenv` under
the three reference plug-ins outside their shims. A vendor plug-in follows
the same shape (vendor-plugin-onboarding.md § *Settings*).

```powershell
# What the plug-in would read, and from where:
displayxr-cli dp options sim-display
# Fake eye tracking for this user (next session), then undo it:
displayxr-cli dp set sim-display TRACKING 1
displayxr-cli dp unset sim-display TRACKING
```

### 2.4 Licence state and activation — the one licence contract (ADR-054 N5)

A component may be licensed. **Install is free; the vendor gates only the
licence, and gates it inside its own binary.** The runtime carries no licence
logic and no payment logic: it asks the component for a state, shows it, and
treats a component that is not entitled like any other that cannot serve. Any
hardware or entitlement check lives in the vendor's binary, never in the
runtime ([ADR-064](../../adr/ADR-064-component-catalog-and-third-party-trust.md) §5).

Every class carries the contract the same way (`xrt/xrt_component_license.h`):
two optional vtable slots, appended under `struct_size` at an unchanged ABI
(ADR-020), each announced by a feature macro.

| Class | Slots | Feature macros |
|---|---|---|
| Display processor (`xrt_plugin.h`) | `get_license_state`, `activate`, after `get_viewer_policy` | `XRT_PLUGIN_IFACE_HAS_GET_LICENSE_STATE`, `XRT_PLUGIN_IFACE_HAS_ACTIVATE` |
| Input provider (`xrt_input_plugin.h`) | the same two, after `describe_settings` | `XRT_INPUT_PLUGIN_IFACE_HAS_GET_LICENSE_STATE`, `XRT_INPUT_PLUGIN_IFACE_HAS_ACTIVATE` |
| Conversion provider (`xrt_conversion_plugin.h`) | the same two, after `describe_settings` | `XRT_CONVERSION_PLUGIN_HAS_GET_LICENSE_STATE`, `XRT_CONVERSION_PLUGIN_HAS_ACTIVATE` |
| Viewer-tracking provider (`xrt_tracking_plugin.h`) | the same two, after `describe_settings` | `XRT_TRACKING_PLUGIN_IFACE_HAS_GET_LICENSE_STATE`, `XRT_TRACKING_PLUGIN_IFACE_HAS_ACTIVATE` |

**A component that fills neither slot has no licence to report.** Its state
reads `not_applicable` and nothing about it changes: this is every component
that existed before the slots.

**The state** (`struct xrt_component_license_state`; the caller zero-fills it
and sets `struct_size`, the component writes within that size):

| Field | Values |
|---|---|
| `state` | `not_applicable` (0, nothing to report), `licensed`, `trial`, `expired`, `unlicensed` |
| `source` (optional) | `hardware` (the connected display entitles the user: no key, no purchase), `key`, `trial`, `oem` (came with the machine) |
| `expiry_unix_s` (optional) | when a trial or a term licence ends or ended, seconds since the Unix epoch, UTC |
| `message` | one short line for a human, shown verbatim, never parsed |
| `purchase_url` | the vendor's purchase or information page |
| `activation` | flags: `KEY` (a pasted key is accepted: a `secret` setting, or the `activate` slot), `DEEP_LINK` (the vendor's checkout can return a token) |

`get_license_state` answers **from memory**: no I/O, no network, no allocation,
any thread, no instance. It is called on a negotiated-only binary by the CLI
(before `probe()`), and after a successful `probe()` by the loader; a component
whose entitlement depends on hardware answers what it knows at each point.
Whatever a third-party binary writes is sanitised before it is used (an
unknown state or source reads as "nothing stated", both strings are
terminated).

**Selection.** `unlicensed` and `expired` are the two states that keep a
component from serving. Each class treats them like its existing "declined"
case, and falls through to the next candidate:

| Class | What a blocking state does | Live change |
|---|---|---|
| Display processor | asked after a successful `probe()`: the instance is destroyed, the row is recorded `DECLINED` with the reason `licence: unlicensed` / `licence: expired`, and discovery tries the next plug-in (the fallback last). It contributes no display claims either | at the next session: the active plug-in is never swapped under a live session (§4.2) |
| Input provider | asked after a successful `probe()`: not loaded, counted as declined, the roles go to the next provider (or stay with the keyboard pair) | a **resident** provider whose state turns blocking stops being a candidate at the next policy re-read, and comes back when its state does (the §4.2a re-rank). One that was unlicensed at the scan is not resident and joins at the next service start |
| Conversion provider | every capability reads `XRT_CONV_STATE_UNLICENSED` (`XRT_CONV_FAIL_LICENCE`), which selection already falls through (conversion-provider-discovery.md §3.4) | live, through the readiness path the class already has: the provider calls `notify_changed`, and a satellite host re-describes on its own when the state crosses the line (§4.4 there) |
| Viewer-tracking provider | asked after a successful `probe()`: not resident, the next provider in rank serves; none left means the nominal viewer | at the next scan: the next process, or the next spawn of `displayxr-tracking-host` (which stops serving when the licence lapses under it) |

A component that reports `not_applicable`, `licensed` or `trial` is never
skipped for its licence.

**Activation.** `activate(token, token_size, out_state, out_error, error_size)`
hands the component an opaque UTF-8 token of at most 2047 bytes
(`XRT_COMPONENT_ACTIVATION_TOKEN_MAX`): a key the user pasted, or the token a
vendor's checkout returned through a deep link. **The runtime does not
interpret, log or store it.** The component returns the new state, or refuses
with one line of text. Keeping the activation across processes is the
component's business. The slot may block for a few seconds.

`displayxr-cli <class> activate <id> <token | @file> [--json]` calls the slot
on the registered binary in the CLI's own process (negotiate only) and prints
the new state or the component's line; `@file` reads the token from the first
line of a file, so it need not appear on a command line. Exit 0 means
accepted. The JSON form is
`{"id", "class", "result": "ok|refused|unsupported|bad-token|not-loaded", "accepted", "error", "licence": {…}}`.

**Where the state shows.**

| Surface | What |
|---|---|
| `displayxr-cli dp\|input\|conv\|tracking list` | a `Licence` column: `-` (nothing to report), `licensed (hardware)`, `trial until 2100-01-01`, `UNLICENSED`, `EXPIRED 2026-10-01` |
| `… list --json` | every row carries `licence`: `{"state", "source", "expires_unix", "expires", "message", "purchase_url", "activation": {"key", "deep_link"}, "blocks"}`. `source`, `expires_unix` and `expires` (ISO 8601) are null when not stated; `blocks` is true for `unlicensed` and `expired`. The lister asks the registered binary (negotiate only), like `options` |
| `displayxr-cli selftest --json`, `info --json` | `plugins[].licence` (the same object, as the load path recorded it), `conversion_providers.providers[].licence`, and `input_providers.licences[]` / `tracking_providers.licences[]` (`{"id", "licence"}` per registered provider). An unlicensed component never fails the self-test |
| `displayxr-cli status --json` (the feed) | compact `licence` `{"state", "source", "expires_unix"}` on `plugins[]`, on the conversion provider rows, and under a screen's `eye_tracking.viewer_host` for the serving tracking provider. The message and the URL are not in the feed |

**Hosted classes.** A provider that runs in a satellite reports through the
channel the satellite already has, so the service never loads the binary to
ask: `displayxr-conversion-host` sends `LICENSE_STATE` (and answers
`ACTIVATE`), and `displayxr-tracking-host` writes the state into the producer
block of the pose page (conversion-provider-discovery.md §4.4,
tracking-provider-discovery.md §4a).

**Reference implementation.** `sim-conversion` and `sim-tracking` script the
contract through two settings (`drivers/sim_common/sim_license.h`):
`LICENSE_SIM` = `licensed` / `trial` / `expired` / `unlicensed` (unset = no
licence to report), and `LICENSE_KEY`, a `secret` setting whose fixed test
value `DXR-SIM-TEST-KEY` turns `unlicensed` / `expired` into `licensed` by
key; their `activate` slot accepts the same value. The Windows conformance
job asserts, on the real loaders: the state is reported, an unlicensed
provider falls through, activation flips the state, and a secret appears in
no output.

**Not yet (documented gaps).**

- The `displayxr://activate` deep-link handler and the service-side delivery
  of a token to a provider that is already running (ADR-064 step 7). Today
  `activate` reaches the binary in the CLI's process; the satellite channel
  already carries `ACTIVATE` for that step to use.
- Live re-selection of a display processor or a tracking provider on a
  licence change (table above): next session / next scan.
- Entitlement detail in the app-facing `XR_DXR_lift` task enumeration (trial,
  expiry): apps still see `XR_LIFT_TASK_STATE_UNLICENSED_DXR` only.

```powershell
displayxr-cli conv list                                  # the Licence column
displayxr-cli conv activate acme-convert @licence.txt    # hand over a token
displayxr-cli conv set acme-convert LICENSE_KEY <key>    # or store a key (a secret setting)
displayxr-cli conv options acme-convert                  # LICENSE_KEY shows as <set>
```

## 3. Per-platform filesystem discovery

POSIX (macOS / Linux) and Android both `dlopen` plug-in `.so`s from the
filesystem but use different shapes for the per-entry metadata.

### 3.1 POSIX: JSON-manifest discovery (macOS / Linux)

> **Implementation status:** shipping on macOS (issue #267) and on Linux
> (same code path; hardware-validated, `.deb` on every release, #781).
> The `XRT_PLUGIN_SEARCH_PATH`
> env var (colon-separated directory list) overrides the default
> search roots — used by `scripts/build_macos.sh`-generated
> `run_*.sh` scripts to point at the dev tree's
> `_package/DisplayXR-macOS/lib/displayxr/plugins/` without polluting
> `~/Library/Application Support/`.

**Discovery root (macOS):**
`~/Library/Application Support/DisplayXR/DisplayProcessors/`

**Discovery root (Linux):**
`${XDG_DATA_HOME:-~/.local/share}/DisplayXR/DisplayProcessors/`

Each plug-in publishes a single JSON manifest file in that directory.
**Filename convention:** `<probe_order>-<id>.json`, three-digit
zero-padded probe-order prefix. The runtime sorts filenames
lexicographically (no JSON parsing for ordering), so `050-leia-sr.json`
runs before `200-sim-display.json`. The probe-order field inside the
JSON is the source of truth; the filename prefix is the discovery hint
that lets the loader avoid round-tripping JSON parses just to sort.

**Manifest shape:**

```json
{
  "file_format_version": "1.0",
  "plugin": {
    "id":           "leia-sr",
    "display_name": "DisplayXR Leia SR",
    "vendor":       "Leia Inc.",
    "version":      "1.35.0.2011",
    "binary_path":  "/usr/local/lib/displayxr/plugins/DisplayXR-LeiaSR.so",
    "probe_order":  50,
    "uninstall_command": "/usr/local/lib/displayxr/plugins/uninstall-leia-sr.sh"
  }
}
```

Fields mirror the Windows registry schema:

| JSON field            | Windows analogue   | Required | Purpose                                                                              |
| --------------------- | ------------------ | -------- | ------------------------------------------------------------------------------------ |
| `file_format_version` | n/a                | yes      | `"1.0"` for v1 manifests. Loader rejects unknown versions.                            |
| `plugin.id`           | `<subkey>`         | yes      | Vendor-prefixed short identifier; matches the filename's `<id>` segment.              |
| `plugin.display_name` | `DisplayName`      | yes      | Logged at probe / negotiate.                                                          |
| `plugin.vendor`       | `Vendor`           | no       | Publisher name.                                                                       |
| `plugin.version`      | `Version`          | no       | Free-form version string.                                                             |
| `plugin.binary_path`  | `Binary`           | yes      | Absolute path to the `.so` / `.dylib` (a relative one makes the manifest malformed — nothing resolves it against the manifest's directory). Spaces allowed. |
| `plugin.probe_order`  | `ProbeOrder`       | no       | Default 100. Sim-display=200, vendors=50.                                             |
| `plugin.enabled`      | `Enabled`          | no       | Boolean; `false` = the loader never tries this plug-in, in any scan (§1 step 3), and `dp list` shows it `no (manifest)`. A non-boolean rejects the manifest as malformed (the shared component loader's parser, ADR-054 N2). This is the POSIX switch — there is no per-user `Enabled` store, so `displayxr-cli dp enable\|disable` is refused here and points at this field. |
| `plugin.uninstall_command` | `UninstallString` | no     | Informational only; the runtime never runs it (§5).                                   |
| `plugin.settings`     | `Settings\*`       | no       | Object of `"KEY": "value"` (strings; numbers and booleans are accepted and read as strings, `true` = `"1"`) — the machine tier of the plug-in's own settings (§2.3). Overridden per user by `<id>.settings.json` in the per-user manifest dir (what `dp set` writes), and by `DXR_DP_<ID>_<KEY>` in the hosting process's environment. |
| `plugin.settings_schema` | n/a (the binary's `describe_settings`) | no | Array of `{"key", "type", "default", "help"}` declaring the keys for `dp options`; merged with what the binary itself declares. |
| `plugin.sandbox`      | n/a                | no       | Object: what the plug-in needs when the process that hosts the runtime runs **inside a container** (§3.1a). Absent = the plug-in has not said, and a container host leaves it out. A wrongly shaped block makes the manifest malformed. |

Discovery roots are searched in priority order — the per-user root
above first, then the packaged system roots below. Per-user entries with
the same `<id>` shadow system entries.

**System roots (Linux), searched after the per-user root:**

| Root                                       | Who writes it                                                                 |
| ------------------------------------------ | ----------------------------------------------------------------------------- |
| `/usr/lib/displayxr/plugins/`              | The **built-in default** for packaged installs. The runtime `.deb` drops the sim-display `.so` + `200-sim-display.json` here; vendor plug-in `.deb`s drop their `.so` + `050-*.json` alongside. This is the POSIX analogue of the Windows `DisplayProcessors` registry root, and it is what makes an installed box need **no `XRT_PLUGIN_SEARCH_PATH`** (#781). |
| `/usr/local/share/displayxr/DisplayProcessors/` | A distro/local packager convention.                                      |
| `/usr/share/displayxr/DisplayProcessors/`  | A distro packager convention.                                                 |

When `XRT_PLUGIN_SEARCH_PATH` is set it is prepended (highest priority), so
a dev build still overrides an installed one; when it is unset, discovery
falls through to `/usr/lib/displayxr/plugins/` and the install is
self-sufficient.

Prepending does not hide the installed roots. `DXR_PLUGIN_SEARCH_PATH_ONLY=1`
(test / dev only) does: discovery then searches `XRT_PLUGIN_SEARCH_PATH` and
nothing else, neither the per-user root nor any machine-wide one. Every POSIX
ctest runs with it and a build-tree search path, so a box with a vendor
plug-in installed never has that plug-in loaded (and its panel bound) by a
unit test.

### 3.1a `plugin.sandbox`: what a plug-in needs inside a container (POSIX)

A runtime can run inside a container that is not the host: a Windows game under Proton runs in the Steam Linux
Runtime container (pressure-vessel), and a Flatpak app runs in its sandbox. The container has its own `/usr`, sees
only some host paths, and has a different set of system libraries. A container host (for example a Steam
compatibility tool that starts the game with the installed runtime in-process) then has to make the installed
plug-ins work there, **without knowing which plug-ins are installed or who made them**. The plug-in is the only party
that knows what it needs, so it says so in its own manifest:

```json
"sandbox": {
    "filesystems":    ["/opt/acme", "/run/acme", "/var/lib/acme"],
    "env":            { "ACME_RUNTIME_PATH": "/opt/acme/lib/libacme_runtime.so" },
    "host_libraries": ["libfoo.so.2"]
}
```

| Key              | Type                          | Meaning |
| ---------------- | ----------------------------- | ------- |
| `filesystems`    | array of absolute paths       | Host paths the plug-in reads at run time (its vendor runtime, a state directory with sockets or a service port, a device store with the panel's identity and calibration). The container host shows them **read-only at the same path**. Paths that do not exist on the host are skipped. |
| `env`            | object, string values         | Environment the plug-in needs in the hosting process, typically where to find a vendor library that the container's `ld.so` cache does not list. Values are literal. |
| `host_libraries` | array of library file names   | Libraries (file names / sonames, no path) the plug-in's dependencies need from the **host's** system library path and a container runtime may lack. The container host resolves each through the host's `ld.so` cache, copies it to a private directory and appends that directory to the library path. |

`{}` is a complete answer: the plug-in needs nothing beyond its own binary (the sim-display reference plug-in).
Unknown keys are ignored, so the block can grow without a format version bump. The runtime's loader checks the
shape (`filesystems` absolute paths, `env` string values with valid names, `host_libraries` names without `/`) and
marks the manifest malformed otherwise, so a manifest the runtime accepts is one every container host can read; it
records that the block is present (`TARGET_COMPONENT_FLAG_SANDBOX`) and applies nothing itself.

**What a container host does** (the rule a host must follow to keep the runtime's choice the runtime's):

1. Read the manifests from the discovery roots of §3.1, in that order (per-user first; an id seen in an earlier
   root shadows later ones), skipping `"enabled": false`.
2. Bring a plug-in into the container only if its manifest has a `sandbox` object. Copy its manifest to a directory
   the container sees and point `XRT_PLUGIN_SEARCH_PATH` at it, with `binary_path` rewritten to where the container
   sees the file (pressure-vessel shows the host's `/usr` at `/run/host/usr`; a binary elsewhere is exposed
   read-only at its own path). Apply `filesystems`, `env` and `host_libraries` for every plug-in it brings in.
3. Run the runtime **in-process** in the container only if **every enabled display processor** (manifests without a
   `-provider.json` suffix) has a `sandbox` object. Otherwise a plug-in the host would have picked is missing in the
   container and the runtime there would choose differently; the host must instead connect the app to the host's
   service over IPC (`XRT_FORCE_MODE=ipc`, the service socket exposed), where the host's choice stands.
4. Never choose a plug-in itself. The per-user root (where `preferred` and `<id>.settings.json` live, §2.3 / §3.3)
   is under `$HOME`, which containers share, so `displayxr-cli dp use` and `dp set` keep working inside.

The runtime the container loads must be the installed one (its library from the host, through the container's
OpenXR runtime import), so its plug-in ABI and Vulkan helpers match the installed plug-ins; over IPC it must match
the service's version anyway (the client/service git-tag gate).

### 3.2 Android: convention-driven discovery

> **Implementation status:** shipping (initial Android branch landed
> with the Android M7 milestone). Single-vendor case: the plug-in
> ships in the runtime APK's `jniLibs/<ABI>/`. Multi-APK discovery
> (separate vendor APKs each shipping plug-ins) is a v2 problem; see
> "Non-goals" below.

**Why convention, not JSON manifests:** Android's package installer
extracts only `.so` files from a APK's `jniLibs/<ABI>/` into the
on-disk `lib/<ABI>/`. Any `.json` shipped in `jniLibs/` stays trapped
inside `base.apk` and would need `AAssetManager` + a `JNIEnv` to read —
JNI plumbing the runtime loader has no access to at `xrCreateInstance`
time. The `xrt_plugin_iface` returned by `xrtPluginNegotiate` already
carries `id` / `display_name` / `vendor`; the only load-bearing field
manifests add is `ProbeOrder`, which we encode in the filename.

**Filename convention:** `libdxrp<NNN>_<id>.so` — `<NNN>` is the
three-digit zero-padded ProbeOrder, `<id>` matches `iface->id` the
plug-in returns at negotiate. Examples:

```
libdxrp050_leia_cnsdk.so   (vendor plug-in, ProbeOrder=50)
libdxrp200_sim_display.so  (fallback, ProbeOrder=200)
```

Lexicographic sort on filename gives probe-order ascending for free —
same trick the POSIX `050-leia-sr.json` filename convention uses (§3.1).
`<id>` is an alphanumeric / underscore identifier; the loader strips
`libdxrp<NNN>_` and `.so` from the basename to recover it. Plug-ins
**must** match the iface's `id` to the filename's `<id>` segment for
log correlation; mismatch is allowed but produces a confusing
"id=foo path=libdxrp050_bar.so" log line.

**Discovery root (priority order):**

1. `$XRT_PLUGIN_SEARCH_PATH` — single dir, dev/emulator override
   (no colon splitting on Android — single root is sufficient and
   removes a footgun on a platform where `:` does appear in paths).
2. `dirname(dladdr(&loader_internal_symbol))` — the runtime `.so`'s
   own lib dir, which on a real device is
   `/data/app/<runtime-pkg>-<hash>/lib/<ABI>/`. Plug-ins shipped in
   the runtime APK's `jniLibs/<ABI>/` land here automatically.

The loader uses `dladdr` on a static symbol inside itself to recover
its loaded path, then takes the dirname — there is no
hardcoded `/data/app/...` path and no dependency on a known package
name.

**Field source-of-truth:**

| Field         | Source                                                                 |
| ------------- | ---------------------------------------------------------------------- |
| `id`          | filename `<id>` segment, surfaced via `iface->id` after negotiate.     |
| `probe_order` | filename `<NNN>` segment.                                              |
| `display_name`, `vendor` | `iface->display_name`, `iface->vendor` (post-negotiate).    |
| `version`     | Not surfaced in v1 (no install record to compare against).             |

**Host iface on Android.** Beyond discovery, the loader hands each plug-in a
`struct xrt_plugin_host_iface` carrying the host's `JavaVM`, its
Activity/Service `Context`, and — since #1037 / ADR-036 D2 — a **class-host
`Context`** whose `getClassLoader()` resolves classes shipped in the *runtime's*
APK, so a plug-in running in the **app's** process can load vendor Java glue the
app does not bundle. The runtime package is derived from the same
`dladdr`-recovered lib dir used as the discovery root above. Contract:
[`docs/reference/xrt_plugin_iface.md` § The host iface](../../reference/xrt_plugin_iface.md#the-host-iface).

**Non-goals (v1):**

- Multi-APK discovery: scanning `PackageManager` for separate vendor
  APKs that each ship a plug-in. Requires JNI plumbing
  (`AAssetManager`, `getPackageInfo(GET_META_DATA)`) and likely a
  metadata convention on `<service>`/`<receiver>` tags in
  `AndroidManifest.xml`. Open question for when a second Android
  vendor materializes.
- Separate uninstall (§5): each plug-in `.so` shipped in the runtime
  APK is uninstalled by the OS as part of the APK uninstall. Vendor
  APK plug-ins (v2) are uninstalled by the OS with their own APK.

### 3.3 `PreferredPlugin` override (POSIX)

The §2.1 override has a POSIX equivalent with the same "try this id first,
fall through on miss/failure, sticky for the process" semantics:

1. **`XRT_PREFERRED_PLUGIN_ID` env var** — wins when set; a dev/CI override
   that needs no writable filesystem (mirrors `XRT_PLUGIN_SEARCH_PATH`).
2. **A `preferred` file** in the per-user manifest dir
   (`~/Library/Application Support/DisplayXR/DisplayProcessors/preferred`
   on macOS; `${XDG_DATA_HOME:-~/.local/share}/DisplayXR/DisplayProcessors/preferred`
   on Linux) — a single line containing the plug-in id. This is what
   `displayxr-cli dp use <id>` / `dp reset` write (`--machine` is refused:
   there is no machine-wide store on POSIX).

A disabled preferred id (`"enabled": false`, §3.1) falls through to the
ProbeOrder sort with one WARN, exactly as on Windows (§2.1).

Android exposes only the env-var read (the writable override and `dp list`
are not shipped there in v1; see Non-goals above).

### 3.4 Desktop Linux: monitor enumeration and display claims (multi-screen M0)

The per-monitor registry (§1.1, #69 / ADR-015) is populated on desktop Linux
as on Windows. Two pieces make that possible.

**Monitor enumeration** (`os_display_edid_enumerate`,
`src/xrt/auxiliary/os/os_display_edid_linux.c`). No single source is a monitor
record: RandR knows where each monitor sits on the desktop and which one is
primary, but XWayland publishes no EDID property; DRM sysfs
(`/sys/class/drm/card*-*/{status,enabled,edid,modes}`) has the EDID and the
connector name but no desktop position. The enumerator takes the RandR
monitors from `os_display_desktop_enumerate` and ties each one to a connected
DRM connector, first rule that fires:

0. **randr-edid** — the X server publishes the output's own `EDID` property
   (native X does; XWayland does not). That is the monitor's identity. The
   connector is the one enabled connector carrying the same EDID (vendor,
   product, serial), or, among several identical ones, the one whose name
   agrees.
1. **name** — RandR output name equals the connector name with the card prefix
   and the kernel's subtype letter dropped (`card1-HDMI-A-1` → `HDMI-1`), and
   the connector agrees physically: its modes hold the monitor's device mode,
   or its EDID size is within 10 mm of RandR's. A bare name is not enough: the
   NVIDIA X driver numbers outputs from 0 (`DP-0`) while nvidia-drm numbers
   connectors from 1, and two GPUs can each have an `HDMI-A-1`. This is the
   normal case on Mutter's XWayland.
2. **mm** — exactly one unused, enabled connector whose EDID physical size is
   within 10 mm of RandR's (EDID stores cm in the base block and mm in the
   detailed timing; 340 vs 344 mm is the same panel).
3. **mode** — exactly one unused, enabled connector with the monitor's device
   mode among its modes.

"Device mode" is the compositor's current mode when Mutter reports it, else
the RandR rect. It is never the DRM-derived mode, which was itself found by
connector name.

Ambiguity is never guessed: a monitor no rule ties uniquely is listed with
its placement and no EDID identity. A connector is used at most once, and a
connected-but-disabled connector never joins by mm or mode. The record keeps
the card prefix (`card1-HDMI-A-1`). Connectors are read in name order, so
DRM-only records come out in the same order on every boot. From
the EDID the enumerator reads the manufacturer and product id (bytes 8–11),
the serial (12–15), the size in cm (21/22) and the first detailed timing's
pixels, mm and refresh. With **no reachable X server** (pure Wayland,
headless) every connected, enabled connector becomes a DRM-only record flagged
`origin_unknown` at (0, 0). The join method per monitor is logged once at INFO
(`plugin loader: monitor N … join=randr-edid|name|mm|mode|drm-only|none`), and
`displayxr-cli displays` prints it.

The plug-in-facing `xrt_display_descriptor` is unchanged (no ABI change). The
connector name, mm and device mode stay runtime-side (`os_display_edid_monitor`
plus a loader side table keyed by `monitor_id`). Where the platform names the
connector, the `monitor_id` hash is EDID manufacturer + product + serial + the
connector name **with its card prefix** (`card1-HDMI-A-1`), with no desktop
position (multi-screen M1): the connector is unique per machine, so the id
survives a monitor rearrangement — it is the `displayId` apps hold via
`xrEnumerateDisplaysDXR` — DRM-only records at (0, 0) stay distinct, and two GPUs
that both expose an `HDMI-A-1` do not collide. The id changes when a different
panel is plugged into the port, the panel moves port, or the kernel renumbers
the card (GPU added/removed, probe order across boots). Windows ids (no
connector name) are unchanged: manufacturer + product + position.

**Claims from every plug-in.** `target_plugin_resolve_displays` now loads every
manifest plug-in on POSIX as a claim source (`collect_display_sources_platform`,
the twin of the Windows one): same roots and order as discovery,
`DXR_PLUGIN_EXCLUSIVE` honoured, the active plug-in reused rather than loaded
twice. The other plug-ins are claim sources only. No device is created from
them, and active-plug-in selection is unchanged.

Unlike Windows, POSIX loads the others **only when they could matter**. The
active plug-in wins every monitor it claims (#1521), at any confidence, and
only a different PreferredPlugin or a `DXR_SCREEN_PLUGIN` pin naming a
different plug-in for that monitor outranks it. So when the active plug-in
claims every monitor, no other plug-in is preferred, and no pin for a
connected monitor names another plug-in, the source set is the active plug-in
alone, and nothing else is `dlopen`ed or probed
(`target_screen_active_decides_every_monitor`, unit-tested). The pin clause is
what keeps `XRT_PREFERRED_PLUGIN_ID=sim-display DXR_SCREEN_PLUGIN=HDMI-1=leia-sr`
(below) working: leia-sr must be loaded for the pin to find its claim. Without a pin, the shortcut covers
`XRT_PREFERRED_PLUGIN_ID=sim-display` (sim-display claims every monitor), so
pinning sim-display does not load the Leia plug-in or touch the SR service.
The check is repeated on every resolve.

Plug-in instances loaded only as claim sources are released with the
`xrt_instance` (`target_plugin_release_claim_sources`, from
`t_instance_destroy`): `destroy()` is called on each, the source cache is
dropped, and the next resolve re-collects. The `dlopen` handles stay loaded,
as for every plug-in. Windows is unchanged and keeps its claim sources for
the process lifetime. `DXR_PLUGIN_EXCLUSIVE` (§2.2) still keeps every other
plug-in out of the process entirely.

**Back-compat claim for a plug-in without `probe_displays`.** Such a plug-in
gets one synthesized `EDID`-confidence claim. On Windows that claim stays on
the primary monitor. Off-Windows, the **active** plug-in's claim goes to the
monitor its panel matches once the runtime has read `get_display_info`
(`target_plugin_note_active_panel`, called by the builder at system create and
on every display-info apply). The matching uses the ADR-033 resolver's rules:
the plug-in's origin when non-zero, then the connector's device mode, then the
pixel size, with ties broken on physical size. Without this, a laptop with the
3D panel on an external connector would route the laptop screen (the primary)
to the vendor DP and the panel to the fallback, because the active plug-in
wins every monitor it claims (#1521). A plug-in that implements
`probe_displays` never reaches the synthesized path, so its own claims always
decide. `displayxr-cli displays --claims` brings the system up headlessly
first, so it reports the same placement the runtime uses.

Example from a laptop (eDP-1, primary) with an Acer DS1 on HDMI, with
`leia-sr` active and no `probe_displays` in the plug-in yet:

```
monitor …  3456x2160 @ (0,0)      SDC 423F  300x190 mm  output=eDP-1   → sim-display  FALLBACK
monitor …  3840x2160 @ (3456,0)   ACR 0001  344x193 mm  output=HDMI-1  → leia-sr      EDID
```

On Linux nothing in the compositors reads the registry yet. The Vulkan
compositor uses the scalar `dp_factory_*`, so this milestone changes no
weaving. macOS and Android still enumerate no monitors. (Since multi-screen M2/M3
the Vulkan compositor does read it for a window spanning screens: each segment's DP
comes from that screen's registry entry, mixed vendors included —
`docs/architecture/comp-segments.md`.)

**The winner per monitor**, in order (`target_screen_pick`,
`src/xrt/targets/common/target_screen_pin.{h,c}`, unit-tested by
`tests/tests_target_screen_pin.cpp`):

1. a **per-screen pin** (`DXR_SCREEN_PLUGIN`, below) whose plug-in claims the monitor;
2. the **PreferredPlugin** override (#791, §2.1/§3.3), if that plug-in claims it;
3. the **active** plug-in, if it claims it (#1521) — unless its claim is `FALLBACK` and a plug-in
   ranked before it (lower ProbeOrder) claims the monitor above `FALLBACK`: then rule 4 decides.
   That source can only appear after instance create (display hotplug, ADR-047 Amendment 8 — a
   better-ranked plug-in that probed at discovery would be the active one), so ProbeOrder forcing
   and every create-time resolve are unchanged;
4. the highest **confidence**, ties to the lower ProbeOrder.

A winning claim at **`XRT_DISPLAY_CLAIM_PRESENT_NOT_READY`** (20) marks the registry entry
`not_ready` and clears its DP factories: the plug-in owns the panel, nobody weaves it, and the
compositors show it flat 2D until the plug-in claims it for real (ADR-047 Amendment 8).

**Display hotplug (ADR-047 Amendment 8).** The registry is re-resolved while the process runs
(OS display reconfiguration, a monitor-list poll, or a plug-in's `request_display_rescan`). Each
sweep first calls `target_plugin_rescan_claim_sources`: every manifest plug-in that is not a claim
source yet is loaded and probed again — a vendor plug-in that declined at instance create because
its panel was absent gets its chance — and inserted in ProbeOrder; existing sources are never
re-probed or released. A PreferredPlugin naming the active plug-in keeps the shortcut above (nothing
else loads). macOS/Linux; the Windows twin is a TODO.

**`DXR_SCREEN_PLUGIN` — pin one monitor to a plug-in** (multi-screen M4, #793 phase 3).
`DXR_SCREEN_PLUGIN=<match>=<plugin-id>[,<match>=<plugin-id>…]`, where `<match>` is
the monitor's RandR output name (`HDMI-1`), its DRM connector (`HDMI-A-1`) — both
case-insensitive — or its monitor id in hex (`0x886e4475353b22b9`, `0x` optional).
For that monitor only, the pin outranks rules 2–4; every other monitor resolves
exactly as before. The global PreferredPlugin pin makes sim-display win every
monitor it claims — on `ds1-linux` that includes the DS1, which sim claims at
FALLBACK while leia-sr claims it VERIFIED — so a sim-display session with the DS1
still woven by leia-sr is:

```
XRT_PREFERRED_PLUGIN_ID=sim-display DXR_SCREEN_PLUGIN=HDMI-1=leia-sr <app>
```

Logging: one INFO line per applied pin (`… → 'leia-sr' by DXR_SCREEN_PLUGIN`); a
WARN when a pin names a plug-in with no claim on that monitor (the pin is ignored
there), when the pinned plug-in offers no display-processor factory for it, when an
entry names no known monitor, and for malformed entries. Read at every registry
resolve (session/system create), like the other loader env overrides. The pinned
plug-in must be loaded as a claim source, so `DXR_PLUGIN_EXCLUSIVE` naming another
plug-in defeats it.

---

## 4. Plug-in DLL contract

Each plug-in DLL exports **exactly one** symbol: `xrtPluginNegotiate`.
The signature is in `xrt/xrt_plugin.h`; the linkage decoration macro
is `XRT_PLUGIN_EXPORT` from the same header.

```c
XRT_PLUGIN_EXPORT xrt_result_t
xrtPluginNegotiate(uint32_t runtime_api_version,
                   const struct xrt_plugin_host_iface *host,
                   struct xrt_plugin_iface **out_iface,
                   uint32_t *out_plugin_api_version);
```

Build-side enforcement: plug-ins set the linker target's visibility to
`hidden` so any accidentally-non-static symbol stays private. The CI
assertion in `.github/workflows/build-windows.yml` runs
`dumpbin /exports DisplayXR-SimDisplay.dll | findstr xrtPluginNegotiate`
to catch regressions; vendor plug-in pipelines should run the
equivalent.

The vtable returned via `*out_iface` is owned by the plug-in DLL.
Lifetime: it must remain valid until the runtime calls
`iface->destroy(inst)`, which happens at process shutdown (or never,
since the DLL is intentionally leaked).

**See:** `src/xrt/drivers/sim_display/sim_display_plugin.c` (in-tree,
vendor-neutral) and the Leia plug-in's entry point in
[`displayxr-leia-plugin`](https://github.com/DisplayXR/displayxr-leia-plugin)
(`src/drv_leia/`, ADR-019) — reference plug-in implementations. Each
delegates to per-API DP factories and device-creation functions in its own
tree; the entry-point TU is short (~150 lines).

### 4.1 Loadable without the platform; `probe()` is cheap; report platform state (ADR-045)

A registered plug-in is a fact, not a decision: the runtime may enumerate
it on a machine where the vendor platform it drives is missing, not yet
running, or has no display attached — and the order in which the user
installs the runtime, the plug-in and the vendor platform is arbitrary.
Every plug-in therefore MUST:

1. **Load without its platform.** `LoadLibraryExW` / `dlopen` of the plug-in
   binary must succeed when the vendor platform runtime is not installed.
   Resolve vendor libraries lazily (delay-load / `dlopen` by a path the
   plug-in derives itself) rather than as static imports the OS loader
   must satisfy — and never rely on the host process's `PATH`, which in the
   long-lived service is frozen at logon.
2. **Keep `probe()` and `get_platform_state()` within ~100 ms**, and never
   block on the vendor platform becoming ready. Both run on the
   `xrCreateInstance` hot path and on every re-probe (§4.2). Presence
   checks only — a registry value, a named kernel object, an EDID table
   lookup. A readiness wait belongs in `create_device` / the DP factory
   (or a background thread the plug-in owns), not in `probe()`.
3. **Report its platform state** through the optional
   `xrt_plugin_iface::get_platform_state` slot (`XRT_PLUGIN_HAS_PLATFORM_STATE`,
   appended per ADR-020 at unchanged ABI):

   | `xrt_plugin_platform_state` | Meaning |
   |---|---|
   | `UNKNOWN` (0) | Not reported (slot absent, older plug-in, call returned false). Runtime behaves as before. |
   | `READY` | Platform installed, running, display attached. |
   | `PLATFORM_ABSENT` | The vendor platform runtime is not installed. |
   | `PLATFORM_NOT_RUNNING` | Installed, its service/daemon is not running. |
   | `NO_DISPLAY` | Platform up, none of its displays attached. |
   | `INCOMPATIBLE` | Platform present but unusable (version, OS, GPU, …). |

   plus `hint` — a short (≤ 127 bytes UTF-8) vendor-written sentence the
   runtime shows verbatim and never parses ("install the … runtime",
   "connect the display"), and `flags`. `XRT_PLUGIN_PLATFORM_FLAG_FALLBACK`
   marks a plug-in that claims any system (the in-tree sim-display); vendor
   plug-ins MUST NOT set it.

   **Platform remedy** (ADR-045 Amendment 1, `XRT_PLUGIN_HAS_PLATFORM_REMEDY`):
   `XRT_PLUGIN_PLATFORM_FLAG_UPDATE_RECOMMENDED` / `_UPDATE_REQUIRED` plus
   `installed_version`, `required_version`, `action_label` and an `https://`
   `action_url`, appended after `reserved` and written only when
   `XRT_PLUGIN_PLATFORM_STATUS_HAS(out_status, field)`. Advisory: shown by the
   cli, tray and Dashboard, never acted on. A platform too old to run reports
   `INCOMPATIBLE` as well.

   Call sequence: **load → negotiate → `get_platform_state` → `probe`**.
   The slot takes no instance, is thread-safe, and may also be called at any
   time after selection (diagnostics poll it while the plug-in is active).

### 4.2 Re-probe and the no-live-swap rule

The long-lived service re-evaluates selection on world events — display
topology change, device-node change, a change under the
`DisplayProcessors` registry key, and a slow timer while the active plug-in
is the fallback — debounced to at most one refresh per second. A refresh
adopts a better (lower `ProbeOrder`) plug-in **only while the active one
carries `XRT_PLUGIN_PLATFORM_FLAG_FALLBACK`** (or, for a plug-in that does
not report state, has id `sim-display`). An active vendor plug-in that
reports `NO_DISPLAY` is kept: the runtime surfaces the state (tray,
`displayxr-cli info` / `selftest`) and the DP passes pixels through
unwoven. In-process apps do not re-probe on world events.

**Adoption is complete via a restart when idle.** On adoption the weaving DP
and display info follow the new plug-in at once, but the head device (mode
table, eye tracking) was created by the fallback and is held by the system
compositor and every client's shared-memory snapshot, so it cannot be swapped
live. The system marks it stale (`xrt_system_compositor_info::head_device_stale`);
once no IPC client has been connected for 2 s the Windows service ends its main
loop and starts a successor (`--adoption-restart-after-pid <pid>`), which waits
for the old process to exit and builds its system on the new plug-in. A
successor never restarts itself for adoption again (no loop on a flapping
probe).

### 4.2a Live `Enabled` / `PreferredPlugin` change (ADR-054 N3d, #2051)

A policy write — the root `PreferredPlugin` (§2.1 / §3.3), a row's `Enabled`
(N3b) — is a world event of the same class as a registration change, and it
is delivered the same way whether the CLI made it or a registry / file edit
did:

| Who | How the service learns | What happens |
|---|---|---|
| `displayxr-cli dp use|reset` (and `dp enable|disable`, N3b) | the DIAG call `system_request_display_reprobe` right after the write (`dp use --screen` has always done this) | the debounced re-probe worker runs at once |
| a dashboard / `reg.exe` / editor write | the service's one component-policy watch thread (`service_component_watch.c`): `RegNotifyChangeKeyValue` on HKLM **and HKCU** `DisplayProcessors`, debounced 500 ms; on POSIX a 2 s mtime poll of the per-user dir (`preferred`, the manifests) | the same re-probe, within ~1 s |

The re-probe is bound by the no-live-swap rule above: a **secondary screen's
segment DP** is re-resolved against the new policy and follows within ~1 s
(the segment manager recreates it); the **primary screen's DP** — held by the
system compositor and every client's shared-memory snapshot — changes at the
next session, and the log says so. `Enabled` = 0 for a plug-in that is
already loaded as a display-claim source **withdraws its claims** at that
re-resolve (`'<id>' withdrawn from the display claims (Enabled=0, user)` in
the log, `re-admitted` on the way back), so the screen table — what
`status` reports as each screen's claim — follows the policy at once even
though the primary's live DP does not. Nothing is unloaded. **In-process apps**
(`_handle` / `_hosted` / `_texture` without the service) run the loader once
at `xrCreateInstance` and are unaffected until their next launch — the watch
exists only in the service process, which is the only one that outlives a
policy edit. The CLI's post-write message states exactly this (now / next
session / next launch); "restart the service" is no longer the answer.

### 4.3 Provenance: signed, allowlisted or admitted (ADR-054 N4b)

A registration row needs administrator rights once; the binary it points at
does not, and until ADR-054 nothing looked at the file. Every class loader now
runs one **provenance check** on the binary, in the shared load path, after the
#952 path guard and before `LoadLibrary` / `dlopen`. The verdict is one of
these, first match wins (`target_component_provenance_classify`):

| Verdict | Means | Where it comes from |
|---|---|---|
| `signed` | valid Authenticode chain to a trusted root | Windows, `WinVerifyTrust` (no UI, no network revocation) — any trusted root in v1, no publisher pinning; a valid chain whose leaf has no subject CN is `signed` by `(unknown subject)` |
| `allowlisted` | the file's SHA-256 is in the **admin-only** allowlist | Windows: a value named `<sha256-hex>` under `HKLM\Software\DisplayXR\Trust\Allowlist` (data = a note); POSIX: a `<sha256-hex>` line in `/etc/displayxr/trust/allowlist` (honoured only if the file and every parent directory are root-owned and not group/world-writable) |
| `platform-trusted` | the platform already vouches for it | Android: anything inside the runtime APK; `.deb`/`.pkg` installs: the `realpath()`-resolved path under `/usr/`, `/opt/` or `/Library/Application Support/DisplayXR/`, and the file **and every directory up to `/`** root-owned and not group/world-writable |
| `dev-override` | unsigned and unlisted, admitted by `DXR_ALLOW_DEV_PLUGIN_PATHS` | **non-elevated hosts only** — an elevated process (the installer-restarted service, CI runners, an admin prompt) gets no override |
| `unverified` | none of the above | what the gate refuses once enforcing |

The digest, signer and one-line reason (for `unverified`: the exact allowlist row
to write) are kept on the registration and shown by `displayxr-cli info`,
`selftest --json` (`plugins[].provenance` / `signer` / `provenance_reason`) and,
through the N3 CLI passes, the `dp|input|conv list` tables.

**Uninstall.** The Windows runtime uninstaller deletes the whole
`HKLM\Software\DisplayXR\Trust` key (every allowlist row, whoever wrote it, and the
`Enforce` opt-out): the gate is the runtime's loader, so with the runtime gone no row admits
anything, and an admin's opt-out must not carry over silently to the next install. A signed
component left installed loads again once the runtime is back; an unsigned (dev) one needs
its row written again (`register_dev_plugin.bat`, or its own installer). An upgrade never runs
the uninstaller, so rows survive it.

**Signature policy, stated plainly.** Revocation is not checked
(`WTD_REVOKE_NONE`, cache-only URL retrieval, so a load never waits on the
network), and any code-signing certificate that chains to a trusted root
passes — the gate does not yet pin a publisher (future work). `signed` means
"some trusted publisher signed these bytes", not "DisplayXR or a known vendor
signed them".

**The same file, start to finish.** The load path opens the binary once and
judges and loads *that* file. Windows: `CreateFileW(GENERIC_READ,
FILE_SHARE_READ)`; the SHA-256 is read through the handle, `WinVerifyTrust`
receives it as `WINTRUST_FILE_INFO.hFile`, and the handle stays open until
`LoadLibraryExW` returns — the share mode refuses every writer, renamer and
deleter meanwhile — and the mapped module is then compared to the handle by
volume serial + file index (mismatch → `FreeLibrary`, `UNTRUSTED`). POSIX:
`open(O_RDONLY|O_CLOEXEC)` + `fstat`, hashed through the descriptor, and the
path must still name that descriptor's `st_dev`/`st_ino`/size/mtime just
before and just after `dlopen` (else `dlclose`, `UNTRUSTED`). POSIX does not
`dlopen("/proc/self/fd/N")`: that names the module `/proc/self/fd/N`, which
breaks `$ORIGIN` and the `dladdr()` own-directory lookups plug-ins use for
their resources. The residual POSIX window is a swap-and-swap-back during the
`dlopen` call itself by someone who can write the file or its directory —
which the `platform-trusted` rule's root-owned chain excludes. The listers
(`dp|input|conv list`, `selftest`, `info`) run the same evaluation on a
handle they open and close without loading.

**What is cached.** The digest is recomputed through the open handle on every
check (cheap next to `LoadLibrary`). Only the Authenticode result is cached
for the process, keyed on the file's identity (volume serial + file index /
`st_dev` + `st_ino`), size, mtime **and** that digest, so a file rewritten in
place with its size and mtime restored is judged afresh; the allowlist and
platform facts are re-evaluated every time (an admin may remove a row at any
moment). One lock guards the cache: the DP refresh, the service's IPC status
snapshots and the input / conversion loaders all reach it from their own
threads.

**A relative `Binary` is malformed.** A registry `Binary` that is not a
drive-letter or UNC path, or a manifest `plugin.binary_path` that is not
absolute, marks the row MALFORMED; it is never handed to `LoadLibrary` /
`dlopen`, which would resolve it against the host's search order or cwd.

**Dependencies are not provenance-gated.** Only the component binary itself
is checked. The DLLs / shared objects it imports load by the platform's normal
rules from wherever its installer put them — a vendor that wants its
dependencies covered ships them signed, or in the root-owned / admin-only
locations the platform already protects. One runtime mechanism used to stage
copies of dependencies: the #434 sanitized pre-load copies a dependency with
tracer-unsafe unwind data into the per-user, user-writable
`%LOCALAPPDATA%\DisplayXR\ThirdParty\…` and loads it from there. Under UAC an
elevated process shares that directory, so **on an elevated host the
sanitized pre-load is skipped** (dependencies load normally); on a
non-elevated host a staged copy is reused only if its SHA-256 equals the
source's (re-copied otherwise) and is held open share-read-only until its
load returns.

**Enforcing on Windows (ADR-054 N4b PR B).** The gate shipped in audit mode in
v2.44.2 and has **enforced by default on Windows** since the release after it:
an `unverified` binary is refused (`TARGET_COMPONENT_LOAD_UNTRUSTED`, plug-in
status `UNTRUSTED`, one ERROR line naming the allowlist row to write) and
discovery falls through to the next candidate. The escape hatch for one
release is `HKLM\Software\DisplayXR\Trust` value `Enforce` (DWORD) = **0**,
which puts the gate back in audit mode (`provenance UNVERIFIED — … (audit
mode: loading anyway)`); `Enforce` = 1 says enforcing explicitly and is the
same as absent. **POSIX stays in audit mode by default**: it has no signer check
(no Authenticode equivalent is wired, so nothing can read `signed`), and the
tarball's user-level install (`install.sh` without `--system`) puts an unsigned
plug-in in a user-owned directory the platform rule cannot vouch for.
`/etc/displayxr/trust/enforce` enforces unless its first non-blank byte is
`0` (like the allowlist, it counts only if it and every parent directory are
root-owned and not group/world-writable — otherwise it is ignored with one
WARN and the platform default applies); the `.deb` (`/usr/lib/displayxr/plugins`) and the macOS `.pkg`
(`/Library/Application Support/DisplayXR/…`) are root-owned and read
`platform-trusted` either way. Android never enforces (everything is inside
the APK). The pure decision is `target_component_trust_policy(knob_present,
knob_zero, platform_default)`: an explicit knob wins, else the platform
default.

**What an installer must do.** A signed binary passes on its signature. An
unsigned one — a CI build, a dev `build_windows.bat installer`, a release the
signing provider missed — must have its SHA-256 written by the installer that
ships it: the runtime installer does this for `DisplayXR-SimDisplay.dll`
(`installer/gen_allowlist_nsh.cmake` hashes the exact bytes being packed into
`!macro DXR_ALLOWLIST_WRITE` / `DXR_ALLOWLIST_REMOVE`; the uninstaller removes
only the rows it wrote). Its row data is `<dll> (DisplayXR runtime installer
<version>)`, and before writing a build's rows — and again at uninstall —
it deletes every value whose data carries `(DisplayXR runtime installer `, so
an in-place upgrade does not leave the previous build's digests admitting
DLLs the box no longer ships; rows with any other note are never touched. A vendor installer that ships unsigned builds does the
same under its own row data (see the vendor onboarding guide §5). Rows are
value names under `HKLM\Software\DisplayXR\Trust\Allowlist`, data = a
human note saying which installer wrote it and for what.

**Dev lane.** `scripts\register_dev_plugin.bat` allowlists the SHA-256 of every
DLL it registers in the same elevated run (a rebuilt DLL has a new digest: re-run
it), `push-runtime-pf.sh` does the same for what it copies, and CI allowlists the
just-built `sim_*` references before the per-class conformance step asserts
`allowlisted` on them. Nothing else changes for a from-source box: the override
still works in a normal prompt; it only stops working in an elevated one, where
the allowlist is the right tool.

What this is **not**: licensing or DRM (that is ADR-045 / ADR-053 vocabulary,
N5), and not a path rule — on Windows a path is never a provenance, which is why
`Program Files` alone does not make a binary `signed`.

---

## 5. Registration lifetime (no cascade-uninstall)

A registration under `HKLM\Software\DisplayXR\DisplayProcessors\<id>` is
owned by the installer that wrote it, for its whole lifetime. Nothing may
depend on the order in which the runtime and a plug-in are installed or
uninstalled (epic #1803).

**The runtime never removes a vendor registration.** Its uninstaller
(`installer/DisplayXRInstaller.nsi`, Section "Uninstall"):

1. deletes only its own `sim-display` subkey;
2. deletes the root `PreferredPlugin` value only when it names
   `sim-display` or a plug-in that is no longer registered (a pin to a
   still-registered vendor plug-in is the user's choice and survives);
3. deletes the `DisplayProcessors` key itself only if it is then empty
   (`DeleteRegKey /ifempty`);
4. never runs a plug-in's `UninstallString`, never deletes files outside
   its own install directory, and removes the shared
   `C:\Program Files\DisplayXR` parent only non-recursively, so vendor
   plug-in directories (`C:\Program Files\DisplayXR\Plugins\<Vendor>`)
   survive.

Vendor plug-ins are separate products with their own Add/Remove Programs
entries; the runtime uninstaller says so in its log. (Earlier runtimes
ran every registered `UninstallString /S` and then deleted the whole key.
A plug-in whose uninstaller failed was left installed, with its files and
Add/Remove Programs entry, but **unregistered** — invisible to the
runtime, and version-skipped by a later bundle. That cascade is gone.)

**A plug-in may be installed before the runtime.** Its subkey can
pre-exist the runtime, and the runtime installer adopts it: install,
repair and upgrade write only the `sim-display` subkey and never rewrite
or delete another one. A runtime uninstall followed by a reinstall
therefore picks a vendor plug-in up again without reinstalling it.

**Vendor installer / uninstaller contract:**

- Honor `/S` (silent mode) and never show a modal under it (NSIS:
  `MessageBox ... /SD <default>`).
- Do not require the runtime. Install your files and write your own
  `<id>` subkey (64-bit view) whether or not a runtime is present; if you
  enforce a minimum runtime version, do it only when a runtime is
  installed.
- Release your DLL from a running `displayxr-service.exe` with Windows
  Restart Manager (`RmGetList` / `RmShutdown(RmForceShutdown)` /
  `RmRestart`), not by killing it; if you start the service yourself,
  start it through `explorer.exe`, never elevated (an elevated service
  cannot be reached by normal-integrity apps).
- On uninstall, delete your own `<id>` subkey and your own files, with or
  without the runtime present. Don't touch the runtime's files or any
  other subkey.
- **Never touch HKCU** (N3b). The per-user `Enabled` / `PreferredPlugin`
  overlay (§2.1) belongs to the user, not to your installer: an installer
  runs elevated under one account and cannot enumerate every user's hive
  anyway, and a per-user `Enabled` = 0 that outlives your registration is
  harmless — the loader only overlays rows that exist in HKLM, and `dp
  list` shows nothing for an id with no row. Likewise, do not write
  `Enabled` on your own HKLM row at install time: a user who disabled your
  plug-in before upgrading expects it to stay disabled.
- `UninstallString` is optional and informational; the runtime does not
  execute it.

Workspace controllers are different: they require the runtime, so the
runtime uninstaller still cascades into each registered controller's
`UninstallString` (see
[workspace-controller-registration.md](workspace-controller-registration.md)),
but it too deletes the `WorkspaceControllers` key only if it is empty
afterwards, so a controller whose uninstaller failed keeps its
registration.

POSIX: `uninstall_command` in a JSON manifest is likewise informational —
no runtime packaging step runs it. A plug-in package removes its own
manifest + binary and leaves the runtime alone.

---

## 6. Version negotiation

`XRT_PLUGIN_API_VERSION_CURRENT` is defined in `xrt/xrt_plugin.h`. The current major is
`XRT_PLUGIN_API_VERSION_5` (`xrt_plugin.h:311`; ADR-020, ADR-022).
History:

- v1 → v2 (runtime v1.6.0): the one-time break that introduced the
  `struct_size` header on the display-processor vtables; ABI-v1
  plug-ins are rejected by the loader and must rebuild against v2
  headers.
- v2 → v3 (runtime v1.13.0, #441): `xrt_rendering_mode` gained
  `mode_flags` (bit 0 = `XRT_RENDERING_MODE_FLAG_HAS_TRACKING`) +
  `reserved[3]` — an element-stride change in the `xrt_device`-embedded
  array, so ABI-v2 plug-ins are rejected. The flags word + reserved
  padding make v3 the intended **last** rendering-mode layout break
  (ADR-022): future per-mode capabilities are new bits, not new fields.
- v3 → v4 (transparency): `set_chroma_key` is removed from all five DP
  vtables, shifting every slot after it — a layout break. The D3D12 and
  GL DP vtables gain `set_transparent_background`, and the extension
  struct drops `chromaKeyColor` (`XR_DXR_win32_window_binding`
  SPEC_VERSION 7 → 8). True transparency (alpha-capable swapchain +
  transparent present) becomes the sole path.
- v4 → v5 (#757): `struct vk_bundle` — whose raw pointer crosses the
  runtime → plug-in boundary via the VK DP factory — gained ABI-parity
  `#else` placeholder members for every `VK_USE_PLATFORM_*`-conditional
  PFN slot, so its layout no longer varies with configure-time feature
  detection. That inserts members versus v4 binaries (a layout break),
  but it is the **last** such break: the layout is now identical across
  configs by construction. The Linux VK DP contract also newly
  guarantees the dma-buf import extension set on the app device
  (`VK_EXT_external_memory_dma_buf` + `VK_EXT_image_drm_format_modifier`).

Both the runtime and the plug-in pass their own version through
`xrtPluginNegotiate`. The runtime enforces a strict major match — a
plug-in reporting any version other than the runtime's
`XRT_PLUGIN_API_VERSION_CURRENT` is rejected at the loader (`ABI major
mismatch — plugin_api=%u, runtime expects %u`) and discovery falls back
to the next plug-in / `sim_display`. ADR-020 rule 3.

**Forward-compat for vtable additions within a major:** new methods on
`xrt_plugin_iface`, the DP vtables (`xrt_display_processor`,
`xrt_display_processor_<api>`), and new fields on
`xrt_plugin_display_info` MUST be appended at the end. Plug-ins built
against an older header report `struct_size = sizeof(struct …)` at
their compile time; the runtime guards each new vtable call on
`XRT_DP_HAS_SLOT(xdp, <new field>)` (DP vtables) or
`iface->struct_size > offsetof(struct xrt_plugin_iface, <new field>)`
(plug-in iface / display info) before dereferencing. See
`oxr_plugin_stub.c` for the structural asserts that enforce the
append-only rule at compile time.

Versioned struct bumps (the next would be `XRT_PLUGIN_API_VERSION_6`)
are reserved for non-additive changes (reordering, renaming, signature
changes on existing fields). Each major commits to the field order documented in
the header.

---

## 7. Empty-set behavior

If the registry/manifest root is absent, or every registered plug-in
declines `probe()`:

- `target_plugin_get_active()` returns `NULL`.
- The runtime has **no static-link fallback** (removed in #287 alongside
  the now-defunct `XRT_PLUGIN_BUILD_INPROC_FALLBACK` CMake option).
  Every display-processor implementation must come from a plug-in DLL.
- `target_builder_sim_display.c::open_system_impl` returns
  `XRT_ERROR_DEVICE_CREATION_FAILED` and apps see `xrCreateSession` fail.
- The expected install state is at least one DisplayProcessor plug-in DLL
  registered — typically the in-tree `DisplayXR-SimDisplay.dll` (shipped
  by the runtime installer) plus optionally vendor plug-ins (e.g.
  `DisplayXR-LeiaSR.dll` from `displayxr-leia-plugin`).

---

## 8. Logging

The runtime emits these one-shot lines at instance creation, all at
`WARN` level so they appear in the default-level log without enabling
`XRT_LOG=info`:

| Line                                                                                                                 | Meaning                                                                                                   |
| -------------------------------------------------------------------------------------------------------------------- | --------------------------------------------------------------------------------------------------------- |
| `plugin loader: <N> registered plug-in(s); attempting in ProbeOrder ascending.`                                      | INFO — entry count after enumeration. Suppressed at default WARN level.                                   |
| `plugin loader:   [i/N] <id> (ProbeOrder=<order>, <path>)`                                                            | INFO — per-entry attempt trace. Suppressed at default WARN level.                                         |
| `plugin loader:   <id>: probe declined (no matching device).`                                                         | INFO — clean decline from probe (`XRT_ERROR_PROBER_NOT_SUPPORTED`). Suppressed at default WARN level.     |
| `plugin loader:   <id>: LoadLibrary(<path>) failed (err=<n>).`                                                       | WARN — DLL load failure. `err=126` with the binary present adds "a library the plug-in imports is missing" (`DEPENDENCY_MISSING`). |
| `plugin loader:   <id>: registered Binary '<path>' does not exist — skipping (orphan registration).`                  | WARN — `BINARY_MISSING` (ADR-045).                                                                        |
| `plugin loader:   <id> disabled (Enabled=0, user\|machine\|manifest; ProbeOrder=<n>) — never tried.`                  | WARN once per process per id (INFO on later scans) — `DISABLED` (N3b, §2.1 / §3.1).                      |
| `plugin loader: PreferredPlugin '<id>' is disabled (Enabled=0, …) — falling through to ProbeOrder.`                  | WARN once — the preferred plug-in is disabled; `Enabled=0` is the stronger verb (N3b).                    |
| `plugin loader:   <id>: platform state <STATE>[ — <hint>]`                                                           | WARN on change — what `get_platform_state` reported, before `probe()` (ADR-045).                          |
| `plugin loader:   <id>: platform update <required\|recommended>[ <installed>][ -> <required>]`                       | WARN on change — the platform remedy (ADR-045 Amendment 1). Advisory; nothing re-routes.                  |
| `plug-in adoption: '<old>' -> '<new>' — weaving DP and display info follow now; …`                                   | WARN — a refresh adopted a better plug-in under the fallback's head device (service).                     |
| `plug-in adoption: no client connected — restarting the service so the head device follows '<id>'.`                 | WARN — the adoption restart (Windows service).                                                            |

| `plugin loader:   <id>: missing entry point 'xrtPluginNegotiate' — skipping.`                                        | WARN — DLL has no negotiate symbol. Plug-in DLL is structurally invalid.                                  |
| `plugin loader:   <id>: negotiate returned <code> (iface=<ptr>) — skipping.`                                         | WARN — negotiate failure. Usually version mismatch.                                                       |
| `plugin loader:   <id>: probe returned <code> — skipping.`                                                            | WARN — probe failure other than the clean `XRT_ERROR_PROBER_NOT_SUPPORTED` decline.                       |
| `plugin loader: active plug-in: id=<id> name='<name>' vendor='<vendor>' version='<version>' plugin_api=<v> probe_order=<n> path=<path>` | WARN — the winning plug-in. Authoritative line for "which DP shipped this session."                       |
| `plugin loader: no registered plug-in claimed the system — falling back to static drivers.`                          | WARN — every entry failed / declined. **The message is stale**: the static-link fallback was removed in #287 (see §7), so nothing loads and instance creation fails.  |
| `plugin loader: registry root HKLM\Software\DisplayXR\DisplayProcessors absent (rc=<n>) — no plug-ins to try.`       | INFO — no plug-ins registered. Same stale "static" wording as above; there is no fallback. Suppressed at default WARN.  |

Load failures, the `loading plug-in binary` breadcrumb, and the #461 skew check WARN on the **first**
attempt per plug-in per process (or when the outcome changes); repeats from re-probes log at INFO.

Vendor support flows checking "is the plug-in actually loading"
should look for the `active plug-in:` line in
`%LOCALAPPDATA%\DisplayXR\DisplayXR_<exe>.<pid>_<ts>.log` (Windows) or
the corresponding POSIX log directory.

---

## 9. References

- `xrt/xrt_plugin.h` — the C ABI: negotiate signature, vtable shape,
  display-info struct, version macros.
- `docs/adr/ADR-019-vendor-plugin-aux-boundary.md` — why the runtime
  DLL exports aux's stateful TUs and the plug-in iface uses an import
  library to consume them.
- `docs/roadmap/vendor-plugin-architecture.md` — the original plan, the
  source of the design decisions this spec implements.
- `src/xrt/targets/common/target_plugin_loader.c` — runtime-side
  implementation.
- `src/xrt/drivers/sim_display/sim_display_plugin.c` — reference
  fallback plug-in.
- [`displayxr-leia-plugin`](https://github.com/DisplayXR/displayxr-leia-plugin) (`src/drv_leia/`) — reference vendor plug-in (ships from its own repo, ADR-019).
- `installer/DisplayXRInstaller.nsi` — reference installer flow
  (sim-display registration; uninstall removes only its own
  registration — §5).
