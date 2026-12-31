# Runtime performance settings in the Control Panel — census + design

> **Note:** the ImGui Control Panel described here has been removed; its successor is the
> DXR Dashboard (`src/dashboard/`, Performance page), which drives the same
> `displayxr-cli perf` verbs. References to "the Control Panel" / "the panel" below are
> historical; the design and the census stand.

> **Status: Phases 0, 1 and 2A SHIPPED** (#1252; 2A = the read-only Developer settings list,
> `displayxr-cli perf list --all` + the Dashboard's Developer page); **Phase 2B is in progress**
> one lever at a time (first: `DXR_LATE_WEAVE`); Phase 3 is still design. This doc answers "can the
> runtime's performance levers be exposed as toggles in the DisplayXR Control Panel",
> censuses every lever, and proposes the mechanism. Related: #378 (panel
> architecture — *the GUI is dumb, `displayxr-cli` is the brain*), #793 (make the
> panel's override state loud), #918 /
> [ADR-037](../adr/ADR-037-adapter-placement-policy-hybrid-devices.md),
> [`motion-to-photon-levers.md`](../reference/motion-to-photon-levers.md),
> [`adapter-selection.md`](../reference/adapter-selection.md).

## The problem, stated precisely

Every runtime performance lever is an **environment variable**. The Control Panel is a
thin, non-elevated SDL+cimgui front-end that shells out to `displayxr-cli` and links
zero runtime code (`src/xrt/targets/control_panel/CMakeLists.txt:5-11`). The runtime
DLL loads into the **app's** process.

Three consequences kill the obvious design:

1. **The panel cannot set an env var for a running app.** Different process; the value
   was latched at first read anyway.
2. **The panel cannot set one for an app it never launches** — and it never launches
   any. The service orchestrator spawns only the workspace controller
   (`service_orchestrator.c`); an app started from Explorer, Steam or the Unity editor
   inherits nothing from the panel.
3. **Even in-process, `getenv` is not what you think.** On Windows it reads the CRT's
   cached environment table; `SetEnvironmentVariableW` does not refresh it. This is
   already documented for `DXR_D3D_FORCE_GPU` (`adapter-selection.md` §*The `getenv()`
   caveat*) and cost displayxr-unity#243 a native shim.

**Therefore: the only channel that reaches an arbitrary app process is a persisted store
that the runtime DLL reads from inside that process.** Any design phrased as "the panel
sets an env var" is wrong on Windows unless it also says who launches the app.

## How options are read today — three patterns, one seam

| Pattern | Example | Seam? |
|---|---|---|
| `DEBUG_GET_ONCE_*_OPTION` (`u_debug.h:95-166`) → `debug_get_*_option` → **`get_option_raw()`** (`u_debug.c:39-97`) | `DEBUG_GET_ONCE_BOOL_OPTION(weave_on_scanout, "DXR_WEAVE_ON_SCANOUT", true)` | **Yes** — one function, three platform bodies, covers every macro-based option in every process linking `aux_util` |
| Hand-rolled `static int x = -1; if (x < 0) x = parse(getenv("DXR_…"));` at the call site | `comp_d3d11_target.cpp:43-55`, `comp_split_gate.c:47-55`, `comp_d3d11_service.cpp:19741` | No — bypasses `get_option_raw` entirely. **~2/3 of the perf levers.** |
| A name-taking helper doing property-then-env | `bg2d_int_knob(prop, env, dflt)` (`comp_bg2d.c:190-205`) | Prior art for exactly the shape we want |

Three facts that constrain any redesign:

- **`get_option_raw` has an out-of-process channel on Android**: it reads the
  system property `debug.xrt.<NAME>` rather than the environment (`u_debug.c:66-78`).
  **But it is NOT "already solved" — see the name-length trap below; 34 of the 81
  option knobs are silently unreachable through it.**
- **The parsers are deliberately not unified.** `comp_split_gate.c:20-44` carries an
  explicit note — the leading-character test is *"deliberately NOT
  `debug_string_to_bool`"*. A design that re-parses centrally silently changes
  purpose-built semantics. **The store must supply strings and let each site parse as it
  does today.**
- **`DEBUG_GET_ONCE_*` caches are per translation unit.** `DXR_PRESENT_OPAQUE` has six
  independent caches, `DXR_LATE_WEAVE` five. Harmless for next-launch semantics; fatal
  for any naive "live update" of those names.

## The four tiers

The decisive question is **not** "is the read site on the per-frame path" — most of them
are. It is **what the value is consumed into.**

### Tier 1 — next-launch (the large majority)

The value is baked into an object at creation: an adapter is picked, a device is made, a
thread is spawned, a swapchain `AlphaMode` is set, a `VkInstance` layer list is finalized,
a client cap is sized. Changing these requires a new session, and often a new process.

`DXR_WEAVE_ON_SCANOUT` (Stage A stands up a second D3D device,
`comp_d3d11_compositor.cpp:4011`) · `DXR_WEAVE_REPAINT` (spawns, or does not spawn, the
repaint thread — `:4450-4463`) · `DXR_VK_QUEUE_MODE` (layer injection at `VkInstance`
create, `oxr_vulkan.c:353`) · `DXR_PRESENT_OPAQUE` (swapchain `AlphaMode`) ·
`DXR_D3D_FORCE_GPU` / `DXR_VK_FORCE_GPU` (adapter selection) · `DXR_MAX_CLIENTS`
(service start only, `ipc_server_process.c:541-551`) · `DXR_SPLIT_INGRESS` ·
`DXR_APP_HWND_LATENCY` (uncached `getenv`, but consumed at `SetMaximumFrameLatency`) ·
`DXR_VK_DEPOSIT` · `DXR_CMD_QUEUE` · `DXR_COMPOSE_FROM_COPY` · `DXR_LATE_WEAVE`.

### Tier 2 — service-scoped, could be live

Consumed fresh on the service's own render/commit tick; the *only* thing latching them is
a `static … = -1` cache in a process that already runs continuously. Making them live
means deleting the static and reading a service-held snapshot — mechanically cheap.

`DXR_COMMIT_PACE` · `DXR_FENCE_WAIT_MS` · `DXR_EVICT_IDLE_MS` · `DXR_EVICT_ENDED_MS` ·
`DXR_DP_GRAVEYARD_MS` · `DXR_DEVICE_REMOVED_EXIT_MS` · `DXR_HEALTH_MS` ·
`DXR_IDLE_QUIESCE_MS` · `DXR_WEAVE_IDLE_MS` · `DXR_WEAVE_REFUSE_DEAD_WINDOW` · `DXR_LIFT_MAX_INPUT_EDGE` · `DXR_LIFT_LETTERBOX` ·
`DXR_LIFT_AUTO_CONVERGENCE`.

Semantic caveat: `DXR_COMMIT_PACE` changes backpressure discipline; flipping it under a
live client is a behaviour change mid-flight, not just a number change.

### Tier 3 — genuinely live

The honest members are `DXR_LATE_WEAVE_MAX_LATENCY` / `_AUTOBACKOFF`: the governor
(`comp_weave_latency_win.h:167-229`) **already** mutates its `effective` depth at runtime
— only `base` is latched. Plus the pure observers (`DXR_FRAME_WITNESS`,
`DXR_FRAME_STAGE_TIMING`, `DXR_WEAVE_LATENCY_CSV`), which change nothing but logging.

**But an in-process app has no IPC back to the panel.** "Live" in an app process could
only mean polling the store on a cadence. Not recommended for v1. Read Tier 3 as *live in
the service, next-launch in-app*.

### Tier 4 — must never be a toggle

All `DXR_TEST_*` · every `_DIAG` / `_DUMP` / `_PROBE` / `_JIGGLE` / `_REFLATTEN` /
`_DRAIN` / `_NO2D` bisect probe · `DXR_WEAVE_REPAINT_FORCE` (documented as *"it **will**
cost frame rate"*) · `DXR_SIM_INPUT` (+ `DXR_SIM_INPUT_NAV*`) · `DXR_LEGACY_STANDALONE` · `DXR_IPC_FD` /
`DXR_IPC_HANDLE` · `DXR_ALLOW_UNVERIFIED_CONTROLLER` · `DXR_PLUGIN_EXCLUSIVE` /
`DXR_INPUT_PROVIDERS=0` (the #1545 CTS-lane exclusivity pair — they *remove* hardware support
from a run on purpose) · `DXR_PLUGIN_SEARCH_PATH_ONLY` (the ctest hermeticity switch, same
reason).

Plus the **rear-depth-budget A/B kill switches** — `DXR_REAR_BUDGET` (`clip`/`open`/`auto`),
`DXR_REAR_BUDGET_OPEN_DWELL_MS` / `_CLOSE_MS` / `_RAMP_OPEN_MS` / `_RAMP_CLOSE_MS` /
`_OPEN_CUE_MAX`, `DXR_REAR_BUDGET_ROI=0`, `DXR_REAR_BUDGET_MASK=0`,
`DXR_REAR_BUDGET_MASK_RATCHET=0` and `DXR_REAR_BUDGET_DUMP=1`. They are read once per
session in `comp_rear_budget.c` / `u_rear_budget.c` and every one of them turns off or
detunes a **correctness** guard rather than trading frames for quality — `_MASK_RATCHET=0`
in particular restores the #1470 open/clip oscillation by design, which is the only reason
it exists. Perceptual policy is the runtime's (ADR-040); none of these is a user setting.

### Runtime policy vs component-owned (ADR-054 decision 7, N3c)

Two stores, two name shapes, never crossed:

| | Runtime policy | Component-owned |
|---|---|---|
| What | A lever the **runtime** reads — everything in Appendix A (`DXR_WEAVE_REPAINT`, `DXR_LATE_WEAVE_*`, the rear-budget switches, …) | A knob a **component** (display processor, input provider, conversion provider) reads about itself |
| Name | bare `DXR_<NAME>` | `DXR_<CLASS>_<ID>_<KEY>` — `DXR_DP_SIM_DISPLAY_TRACKING`, `DXR_INPUT_SIM_INPUT_ENABLE`, `DXR_CONV_SIM_CONVERSION_ENABLE` |
| Store | `u_setting`: the allow-list in `u_setting.c`, the per-user `settings.json`, HKLM `Software\DisplayXR\Settings`; `displayxr-cli perf` | the component's registration row: `HKLM\…\<Root>\<id>\Settings\<KEY>` + an HKCU overlay (POSIX: the manifest's `settings` object + a per-user `<id>.settings.json`); `displayxr-cli <class> options\|set\|unset` |
| Read by | the runtime, in whichever process, through `u_setting_get_raw` | the component, **only** through its host iface `get_setting` — never `getenv` (`lint.yml` guards the reference plug-ins) |
| Spec | this document | `docs/specs/runtime/plugin-discovery.md` §2.3 (and its input / conversion twins) |

The environment wins in both (the rule above), and neither store resolves the
other's names: `u_setting_is_managed` is untouched by the component contract,
so a per-user component file can never flip a runtime-policy lever, and a
`perf set` can never reach a plug-in. Every `DXR_*` in Appendix A is therefore
runtime policy by construction; the rows that are *really* component knobs
wearing a runtime-shaped name are marked **component-owned** in their table
and now live behind the component contract — `DXR_SIM_INPUT*` (→ `input set
sim-input ENABLE|NAV|NAV_HOLD_MS|NAV_RECENTER_MS`, alias for one release) and
the whole `SIM_DISPLAY_*` family (→ `dp set sim-display <KEY>`, alias for one
release). A vendor plug-in's knobs (Leia's, say) never appear here at all:
they are `dp options leia-sr`.

> **Security carve-out — `DXR_ALLOW_DEV_PLUGIN_PATHS`.** It is read via
> `GetEnvironmentVariableW` in `target_plugin_path_guard.c:91`, deliberately outside the
> `u_debug` machinery, and it **disables the #943 plug-in-path guard** — i.e. it decides
> whether the runtime will load a DLL out of a build tree. A per-user settings file that
> could turn off a code-loading guard is a privilege-escalation vector. It stays
> environment-only; the resolution chain below must never be plumbed into it.

## Design

### 1. A resolution chain with provenance

New `src/xrt/auxiliary/util/u_setting.{h,c}` in `aux_util` (which already links cJSON
publicly — `auxiliary/util/CMakeLists.txt:172-176`):

```
u_setting_get_raw(name, buf, cap, &provenance)
  1. environment          getenv_s / getenv / debug.xrt.<NAME>      <-- ALWAYS WINS
  2. per-user file        %LOCALAPPDATA%\DisplayXR\settings.json
                          $XDG_CONFIG_HOME/displayxr/settings.json
  3. machine default      HKLM\Software\DisplayXR\Settings  (REG_SZ per name)
  4. not found            -> the call site's own compiled default, unchanged
```

**Env outranks everything, deliberately.** `scripts/perf-ladder/config.json` sets
`DXR_WEAVE_REPAINT`, `DXR_VK_FORCE_GPU` and friends per A/B arm in the launcher
environment. If a stale panel setting could outrank that, every measurement the perf
ladder produces would silently lie. The same rule defuses half the "a stale panel setting
pins someone to a bad configuration" trap: a launcher, a `.bat` file or a harness can
always take control back without touching the panel.

**Who writes what:**

| Store | Writer | Elevation |
|---|---|---|
| per-user `settings.json` | the Control Panel, via a new CLI verb | none — this is why it exists |
| `HKLM\Software\DisplayXR\Settings` | an elevated `displayxr-cli`, or an installer | admin, same story as `PreferredPlugin` |

The panel is `asInvoker` — there is no `requestedExecutionLevel` anywhere in the repo, and
the only manifest it embeds is `common/dpi_aware.manifest`. Today that is why
`displayxr-cli dp use` reports *"run from an elevated terminal (HKLM needs admin)"*
(`cli_cmd_dp.c:124-129`). The per-user file gives the panel a store it can actually write.

**Only allow-listed names resolve from the stores — a safety property, not
tidiness.** `u_setting_is_managed()` gates steps 2 and 3; an unmanaged name
resolves from the environment alone, exactly as before. This exists because
several `DXR_*` variables gate authorization rather than performance
(`DXR_ALLOW_UNVERIFIED_CONTROLLER`), and wiring `get_option_raw` to a per-user
file would otherwise have made every one of them settable from a GUI-writable
file. `DXR_ALLOW_DEV_PLUGIN_PATHS` is doubly safe: it reads via
`GetEnvironmentVariableW`, outside this machinery entirely. The list starts as
exactly the six levers the three controls drive; extending it is a deliberate
act (Phase 2B, one lever per PR — `DXR_LATE_WEAVE` is the first), and the Tier-4
names below must never appear on it.

**Robustness.** Parsed lazily, exactly once per process, behind `InitOnceExecuteOnce` /
`pthread_once`. Every failure — file absent, unreadable, malformed, or a low-integrity /
AppContainer process denied `%LOCALAPPDATA%` — returns "not found" silently and falls
through to the next source. It must never fail an app, and must never log per option.
Model it on `service_config_load()` (`targets/service/service_config.c:162-200`), which is
documented as *"Returns defaults if the file is absent or contains errors — never fails."*

### 2. Wiring it in — two steps, in this order

1. **`u_debug.c`'s `get_option_raw()` calls `u_setting_get_raw` instead of reading the
   environment directly.** ~15 lines. Every `DEBUG_GET_ONCE_*` option on all three
   platforms inherits the chain, in every process that links `aux_util` — the runtime DLL
   inside the app, `displayxr-service.exe`, `displayxr-cli.exe`.
2. **For the chosen subset only**, convert hand-rolled `getenv("DXR_…")` call sites to
   `u_setting_get_raw`, handing the string to **each site's existing parser, unchanged**.
   Do not convert Tier-4 sites, and never `target_plugin_path_guard.c`.

### 3. What the panel shows

**"Performance" — always visible, three controls.**

- **Target GPU** — `Auto (recommended)` / `Panel's adapter (scanout)` / `Discrete` /
  `Integrated`, writing `DXR_D3D_FORCE_GPU` + `DXR_VK_FORCE_GPU`. This is the one
  genuinely user-meaningful lever: it is a **documented supported contract** (#845,
  `adapter-selection.md`), the correct answer differs per machine, and `displayxr-unity`
  already ships a user-facing *Target GPU* setting over it.
- **Mode** — `Balanced (default)` / `Compatibility`. Compatibility is a named bundle of
  the kill switches (`DXR_WEAVE_ON_SCANOUT=0`, `DXR_WEAVE_REPAINT=0`, `DXR_LATE_WEAVE=0`)
  for the "3D looks wrong — is it the pipeline?" triage. **Presets, not forty checkboxes.**
- **Effective state readout** — read-only, and the most valuable half of this feature.

**"Developer settings" — collapsed, off by default, does not persist across panel
launches.** Lists Tier 1 + Tier 2 levers with name, current value, **provenance**
(env / user / machine / default), compiled default, and a per-row Reset, plus one
"Reset all performance settings". Tier 4 never appears here. *As shipped in Phase 2A the
list is read-only and honest about reach:* only allow-listed (managed) levers have a
provenance beyond env/default and a Reset; every other row is labelled "environment only"
and names the variable to set, since writing it to the settings file would do nothing.

### 4. Effective state — and why the CLI is misleading today

`displayxr-cli` reads `DXR_WEAVE_ON_SCANOUT` and `DXR_SPLIT_INGRESS` from **its own
process environment** (`cli_query.c:194,356`) and re-derives the split verdict itself
(deliberately — it is headless and links no compositor). Launched from the panel as a
child process, that reports the **panel's** environment: not the app's, not the service's.

Introducing the store is what makes that report truthful for the first time, because every
process resolves the same chain. Three surfaces, in order of value:

1. **Headless — `displayxr-cli info --json`.** Extend the existing `GPU topology` block
   with a `performance` block: per lever, the resolved value **and its provenance**. That
   is "what a process starting right now would get". The panel renders it.
2. **Live service.** `displayxr-cli clients` already connects to the running service over
   IPC as class `DIAG`, verified by exe path (`cli_cmd_clients.c`). Return the service's
   *resolved* lever values over that same path. ADR-035 D7 already plans a per-client
   health RPC — fold into it rather than adding a second channel.
3. **A running in-process app — not reachable, and the panel must say so.** Label
   app-side levers *"applies on next launch"* and point at the authoritative artifact: the
   single `weave placement:` WARN in `%LOCALAPPDATA%\DisplayXR\DisplayXR_<exe>.*.log`.

### 5. Anti-stale, four mechanisms

1. **Env always wins** (above).
2. **Panel-written overrides are session-scoped by default**, with an explicit "keep
   across restarts" checkbox. This is exactly what #793 Phase 2 asked for on the DP
   override after that one turned out to be a footgun ("persists across reboots until
   reset").
3. **A loud persistent banner whenever any lever is non-default**, styled on the existing
   amber DP-override banner (`control_panel_main.c:550-567`), with one-click reset-all.
4. **`displayxr-cli info` / `selftest` print a "non-default performance settings" line**,
   so every bug report carries it. `selftest` reports it; it must not fail on it.

## Risks

1. **The #1248 class: broken output reads as a performance win.** A NULL-swapchain guard
   made every Windows Vulkan app on the DComp bridge present nothing, and it measured as a
   ~12-point GPU *improvement* (app GPU 8.91 → 4.12, with `dwm ≈ 0.00` as the only tell).
   It shipped in five releases. **A surface that lets users change these levers must never
   show a performance number without an output-integrity number beside it** — present
   count, weave count, and the `weave placement:` verdict. Safest v1: the panel shows
   configuration and integrity, and makes no "faster" claim at all.
2. **The levers interact, and the defaults are computed rather than fixed.** Repaint ×
   late-weave × pacing depth × the scanout split are not independent. The render adapter
   is ranked by dedicated VRAM (`d3d_render_adapter.cpp:189-199`), the scanout adapter is
   resolved from real display topology, and the split engages *automatically* when they
   differ. A checkbox per lever invites combinations nobody has ever measured — which is
   the argument for presets.
3. **Doc drift already exists.** 32 of the 72 `DXR_*` names appear nowhere in `docs/`, and
   `motion-to-photon-levers.md` documents `DXR_DEFER_PRESENT` in four places although it
   exists nowhere in `src/`. Exposing a name in a GUI is a commitment to it; document
   first.
4. **Low-integrity / AppContainer app processes** (the browser's GPU process) may be
   denied `%LOCALAPPDATA%`. The chain must degrade to HKLM, then to compiled defaults,
   without a word.
5. **A settings file must never gate code loading** — see the `DXR_ALLOW_DEV_PLUGIN_PATHS`
   carve-out above.
6. **Per-TU caching** means a "live" toggle on a `DEBUG_GET_ONCE_*` name would update some
   read sites and not others. Tier 1 must present in the UI as *next launch*, never as a
   checkbox that looks instant.

## Phasing

| Phase | Content | Status |
|---|---|---|
| **0** | GPU topology + provenance in `displayxr-cli info --json`, rendered by the panel. No behaviour change. | **SHIPPED** |
| **1** | `u_setting` chain + allow-list; the three user controls; `displayxr-cli perf`; the anti-stale banner. | **SHIPPED** |
| **2A** | **Read-only** "Developer settings" list (Tier 1 + Tier 2, with provenance) on the Dashboard's Developer page, over `displayxr-cli perf list --all [--json]`. Collapsed on every launch, read only while expanded and on Refresh, never polled; search + tier + process filters; non-default rows highlighted and counted. Managed levers (the `u_setting_is_managed()` six) get a per-row Reset and one "Reset all"; **every other lever is labelled environment-only** and names the variable to set, because it is read by its own `getenv` at its call site and a stored value would do nothing. No write path, no allow-list change, no runtime read site touched. The list is generated from Appendix A (see Appendix B). | **SHIPPED** |
| **2B** | Per-lever settable: move one lever at a time onto the resolution chain (convert its call site to `u_setting_get_raw`, add it to the allow-list), **one PR per lever**, each with its own justification and measurement. The Developer list then grows a Reset for that row automatically, and a **Turn off / Turn on** switch when the lever is on/off (its compiled default starts with `on` or `off`) and no Performance-page control owns it. The switch writes the value that moves the lever off its default (`perf set NAME 0` or `1`); Reset is the way back, and an env-sourced value disables both. **Shipped levers:** `DXR_LATE_WEAVE` (all five read sites; the bisecting switch §"The three controls" keeps out of Compatibility). | **in progress** |
| **3** | Tier-2 live service settings over the existing `DIAG` IPC path. | design |

### The three controls, as shipped

Deliberately three, not one dropdown: they are unrelated axes, and folding them
together produces a combinatorial menu that is both larger and less clear. There
is **no quality-versus-performance dial** in this runtime — the defaults *are*
the tuned configuration — so a Quality/Balanced/Performance menu would be
fiction.

| Control | Levers | Notes |
|---|---|---|
| **Target GPU** — Auto / Panel's display adapter / High performance / Power saving | `DXR_D3D_FORCE_GPU` + `DXR_VK_FORCE_GPU` | Hidden entirely on single-adapter boxes; there is nothing to choose. A documented supported contract (#845) |
| **Mode** — Balanced / Compatibility | `DXR_WEAVE_ON_SCANOUT=0` + `DXR_WEAVE_REPAINT=0` | Both change **what the display processor is asked to do**, which is where compatibility problems actually live |
| **Diagnostics** — Off / On | `DXR_FRAME_WITNESS=5` + `DXR_FRAME_STAGE_TIMING=1` | Pure observers; they change no behaviour, which is what makes them safe to hand a user |

**`DXR_LATE_WEAVE` is deliberately *not* in the Compatibility bundle.** It only
changes *when* we present on our own swapchain, it already self-disables where
the platform gives no present-timing feedback ("dormant rather than wrong"), and
it is the single largest latency win we have (96 → 17 ms on VK). Bundling it
would charge every Compatibility click a ~5× latency regression on the lever
least likely to be the culprit. It belongs in the Phase-2 developer list, for
bisecting.

**Compatibility's repaint half is in-process only, and cannot be otherwise.**
`DXR_WEAVE_REPAINT` has no reader in `comp_d3d11_service.cpp`, and adding one
would be *wrong* rather than merely missing: the service's render thread weaves
on **its own** clock, which is exactly why the code defines a service repaint as
*"a weave with no new paint behind it"* (`comp_d3d11_service.cpp`,
`witness_paint_seq`). Repaint is what the service pipeline **is**, not a feature
it opts into, so no flag can switch it off without redesigning the pacing. Under
a workspace controller, only the split half of the preset takes effect — the UI
says so rather than quietly over-promising.

This also bounds **Phase 3**: of the levers the service actually reads
(`DXR_WEAVE_ON_SCANOUT`, `DXR_D3D_FORCE_GPU` for its ingest device per #1153,
and `DXR_FRAME_WITNESS`), only the first and last are candidates for going live.
`DXR_D3D_FORCE_GPU` selects a device at service startup and can never be live.

Compatibility mode is **derived from the resolved lever values**, not stored as
its own key: a preset that stored its own name would drift from what the levers
say the moment anything else wrote one of them. Deriving it means the UI can
never claim a mode the runtime is not in, and "Custom" falls out for free.

---

## Appendix A — census

Every `DXR_*` name read at runtime under `src/xrt`, with its read site, mechanism, default
and tier. **116 distinct names**; the two `DXR_BG2D_*` knobs reach the environment through
`bg2d_int_knob()` rather than a literal `getenv` at the listed line.

Process column: **App** = the runtime DLL, loaded into the OpenXR app's process ·
**Svc** = `displayxr-service.exe` · **Both** = a shared `auxiliary/` or `targets/common/`
library linked into both · **CLI** = `displayxr-cli.exe` (reporting only, controls nothing).

### Legacy camera profiles

| Var | Read site | Mechanism | Default | Proc | Tier | What it does |
|---|---|---|---|---|---|---|
| `DXR_LEGACY_CAMERA_RIG` | `auxiliary/util/u_camera_profile.c` | Process environment at the first eligible session per instance (Windows: `GetEnvironmentVariableW`) | Per-executable JSON profile, otherwise qwerty defaults | App | 1 | Inline camera-rig JSON or a UTF-8 file path; seeds instance-wide native legacy camera tuning and Space reset. [Profile contract](../specs/runtime/legacy-camera-profile.md). Excludes display-aware and headless-only/external-only/workspace-only instances; headless siblings of an eligible native session share its tuning |
| `DXR_LEGACY_AUTO_2D` | `auxiliary/util/u_camera_profile.c` (`u_legacy_stereo_auto_load_for_process`, called from the D3D11 / D3D12 compositors' `set_legacy_app_tile_scaling`) | Process environment at session create (Windows: `GetEnvironmentVariableW`), wins over the profile's `auto2d` | off (the per-executable profile's `auto2d`, default false) | App | 1 | #2639: `1` / `0` turns automatic 2D on / off for a LEGACY session on the D3D11 hub: while both eyes show one flat picture (identical, or identical up to one horizontal shift) the lens goes 2D and the left eye alone is woven; 3D again when the eyes differ. Measured a few times per second on a GPU mip with an asynchronous readback; 2D after 5 flat probes, 3D on the 2nd probe with depth; one WARN per edge. The session's own mode is held and restored, never forced. Display-aware sessions are never touched. [Profile contract](../specs/runtime/legacy-camera-profile.md#automatic-2d-and-automatic-re-convergence) |
| `DXR_LEGACY_AUTO_CONVERGENCE` | `auxiliary/util/u_camera_profile.c` (as above) | Process environment at session create, wins over the profile's `autoConvergence` | off (the profile's `autoConvergence`, default false) | App | 1 | #2640: `1` / `0` turns automatic re-convergence on / off for a LEGACY session on the D3D11 hub: a horizontal image shift of the two views before the display processor puts the scene's centre-weighted screen-plane estimate at zero disparity, within the profile's `maxShiftFraction` / `maxBehindFraction` / `maxFrontFraction`, smoothed, snapped on scene cuts. Works for an app that ignores field-of-view updates (it moves the pictures, not the frustum). [Profile contract](../specs/runtime/legacy-camera-profile.md#automatic-2d-and-automatic-re-convergence) |
| `DXR_LEGACY_VIEW_SIZE_FROM_WINDOW` | `state_trackers/oxr/oxr_system.c` (`oxr_system_fill_in`, via `comp_d3d11_window_predict_adopt`) | `DEBUG_GET_ONCE_BOOL` at `xrCreateInstance` | **on** | App | 1 | #2641: a legacy instance with a D3D11 / D3D12 binding whose process already owns the window a hosted session will adopt (`DXR_WIN32_ADOPT_OWN_WINDOW`, #2637) is told to render views sized from that window's client area at the 3D mode's own per-view scale, the size an extension app in that window renders (e.g. a 1280x720 window, 0.5x0.5: 640x360 per view; not the legacy compromise scale, which keeps full height for a 2D mode this session only reaches by showing one eye), never above the panel-derived size, instead of the panel's (1920x2160 per view on a 4K panel). `0` keeps the panel size. The size is fixed for the instance: a window enlarged later shows upscaled views, and a session that then declines adoption (the window moved off the panel) presents them full-screen upscaled. One WARN states the decision |
| `DXR_HOSTED_RAW_VIEWS` | `state_trackers/oxr/oxr_session.c` (`oxr_session_create`, sets `oxr_session::hosted_raw_views`; read through `oxr_session_views_display_relative()`) | `DEBUG_GET_ONCE_BOOL` | off | App | 4 | #2322 opt-in: an **in-process hosted** session of an app that enabled `XR_DXR_display_info` takes the RAW view contract of an external-window session, so `XrView.pose` is the display processor's eyes relative to the display plane (identity orientation) instead of the render-ready `T_base_head` chain, and the display plane space / RIG_LOCAL hands follow it. For a launcher that runs a display-aware Windows app under a translation layer: the app does its own view math but cannot hand over a native window. Ignored (one WARN) for a legacy app, a bridge relay and an IPC session. Tier 4 because it changes an app's view contract: only the launcher of an app known to consume RAW views may set it. Default hosted behaviour and its rationale: [ADR-024](../adr/ADR-024-raw-vs-render-ready-views.md) Amendment 1 point 3 |

### Weave / present pipeline

| Var | Read site | Mechanism | Default | Proc | Tier | What it does |
|---|---|---|---|---|---|---|
| `DXR_WEAVE_ON_SCANOUT` | `compositor/d3d11/comp_d3d11_compositor.cpp:128`; `compositor/xbridge/comp_split_gate.c:52`; (CLI report `targets/cli/cli_query.c:356`) | `DEBUG_GET_ONCE_BOOL` + hand-rolled `static` | **on** (kill switch) | App | 1 | Kill switch for the ADR-037 output-device split. Stage A creates a second D3D device on the scanout adapter |
| `DXR_WEAVE_ON_SCANOUT_DEPTH` | `compositor/xbridge/comp_xbridge.cpp:1986` | `getenv`, per-session | off | App | 4 | Forces the deterministic seq−1 slot instead of newest-ready. Diagnostic |
| `DXR_HUB_PICK_AFTER_WAIT` | `compositor/hub_d3d11/comp_hub_d3d11.cpp` (`split_late_pick_setup`) | `getenv`, once per bridge | **on** (kill switch) | App | 4 | #2337: on a cross-adapter bridge the D3D11 hub looks for a newer landed egress slot after its weave wait and weaves that one, one refresh fresher than the slot it picked before the wait. Engages only while copies land in time on consecutive frames, not counting resizes (`util/comp_late_pick.h`). `0` always weaves the slot picked before the wait. No effect on DIRECT ingress, on a same-adapter bridge, or under `DXR_WEAVE_ON_SCANOUT_DEPTH=1` |
| `DXR_HUB_PICK_WAIT_US` | `compositor/hub_d3d11/comp_hub_d3d11.cpp` (`split_late_pick_setup`; policy in `compositor/util/comp_copy_wait.h`) | `getenv`, once per bridge | `2000` | App | 4 | #2337: the most an app frame waits, in microseconds, for its own cross-adapter copy when that has not landed at the end of the weave wait. `0` = no wait; clamped to 5000; not a whole number = default. Also bounded by the time left before the vblank. No effect under `DXR_HUB_PICK_AFTER_WAIT=0`, on DIRECT ingress or on a same-adapter bridge |
| `DXR_WEAVE_REPAINT` | `compositor/d3d11/comp_d3d11_compositor.cpp:4450`; `d3d12/…:5014`; `gl/…:6039`; `vk_native/…:6151` | `getenv` at compositor create | **on** | App | 1 | Master switch for #868 repaint. Decides whether the repaint thread is spawned |
| `DXR_WEAVE_REPAINT_FORCE` | same four files, next line (`:4452`, `:5016`, `:6041`, `:6274`) | `getenv` at create | off | App | 4 | Repaint every refresh regardless of app rate. Correctness probe; **will** cost frame rate. Since the #1339 queue cap it fills every FREE slot, not every refresh — pair with `DXR_WEAVE_REPAINT_QUEUE_CAP=0` to reproduce the old fill-the-queue probe |
| `DXR_WEAVE_REPAINT_QUEUE_CAP` | `compositor/d3d11/comp_d3d11_target.cpp` (`comp_d3d11_target_repaint_admit`; called by the d3d11 repaint loop, the d3d12 reroute fill and the VK tier's split fill) | `getenv` on first repaint | **on** | App | 3 | #1339: a repaint takes a frame-latency token non-blockingly and skips the tick when none is free, so repaints share the present-queue cap with app frames instead of filling the flip queue behind them (measured 4-5 deep, every weave 3 periods late). `0` = old behaviour, for A/B. Covers the tiers that present through `comp_d3d11_target` (d3d11 in-process, the d3d12 reroute, the VK split); the d3d12 own arm has the same waitable and is not capped yet. **Not active under an engaged frame partition:** all three call sites guard on `partition.next_release_ns == 0`, so at `DXR_APP_FRAME_DIVISOR>=2` repaints present without taking a token. That bypass shipped with the cap itself (#1473) on a code argument and has never been measured; the D=3 arithmetic with the governor holding depth 1 is 60 tokens/s of supply against 20 app + 40 fill of demand, zero headroom, so restoring it is an A/B at `DXR_LATE_WEAVE_MAX_LATENCY>=D`, not a flag flip (#1482) |
| `DXR_WEAVE_REPAINT_GATE` | `auxiliary/util/u_repaint_gate.h` (`u_repaint_gate_open`, consumed by all four repaint loops) | `getenv`, cached in gate state | legacy | App | 4 | `adaptive` opts in to the EXPERIMENTAL N=2 window ("app presents every N vblanks" estimator; governor-guarded; N≥3 always legacy — five schedule variants lost on hardware). Not default: its intermittent engagement failed the hz30 visual check — panel cadence oscillating 28-50 reads as judder where a steady 33 does not (#1257) |
| `DXR_WEAVE_REPAINT_TRACE` | `auxiliary/util/u_repaint_gate.h` (`u_repaint_trace_*`, wired into the vk_native + d3d11 repaint loops) | `getenv`, cached | off | App | 4 | #1257 verification instrumentation: one WARN row per ~5 s per loop with real tick cadence, replay/pace durations, and per-gate bail counts. Says where missing repaints went; the witness only says how many landed |
| `DXR_APP_FRAME_DIVISOR` | `auxiliary/util/u_app_partition.h` (`u_app_partition_throttle` in each in-process wait_frame; engagement read by the repaint gate + loop tick) | `getenv`, cached | off (1) | App | 2 | #1257 slot partition: xrWaitFrame releases the app every Dth vblank (D=2..8) and the repaint loop fills the other slots at panel rate with a KNOWN N=D schedule — steady output cadence, no fire/commit collision by construction. **Supported tier: the #918 split (d3d11 bridge / hybrid) only** — verified steady 60 with eyeball sign-off; in-process vk_native/d3d12/gl tiers REFUSE cleanly (fill-loop tick starvation, 17-19 ms vs 1.8-2.3 ms on the bridge; follow-up). The natural Control Panel "smooth motion, lower app rate" control and the hook for face-tracking-driven rate later. Not wired into Metal or the IPC/service path |
| `DXR_APP_FRAME_DIVISOR_ANY_TIER` | `auxiliary/util/u_app_partition.h` (`u_app_partition_throttle` tier gate) | `getenv`, cached | off | App | 4 | Bring-up override: lets the partition throttle engage on an UNSUPPORTED tier (which collapses the panel there today). For the in-process-tier follow-up work only |
| `DXR_CURSOR_DEFAULT_LOOK` | `compositor/util/comp_cursor_look.c` (`force_arrow`, shared by the Metal, vk_native, GL, D3D11 and D3D12 compositors, and by the D3D11 service for IPC clients - read from the SERVICE's environment there) | `getenv`, `static` cached | unset (mirror the OS cursor on macOS and Windows; the arrow elsewhere) | App, Svc | 4 | `arrow` forces the classic-arrow fallback for the runtime-drawn depth cursor's default look (XR_DXR_cursor_depth v5, ADR-046 Amendment 2 B) instead of mirroring the OS cursor (`[NSCursor currentCursor]` on macOS, `GetCursorInfo` on Windows). Verification only |
| `DXR_CURSOR_MEASURE` | `state_trackers/oxr/oxr_session.c` (`oxr_session_cursor_depth_measured`) | `DEBUG_GET_ONCE_BOOL`, `static` cached | on | App | 4 | `0` declines every measured-disparity request as "no content": no patch copy, readback or CPU match, and the app keeps the OS cursor. Read in the app process, also for IPC clients. The kill switch for the measured source only; other cursor sources are untouched |
| `DXR_CURSOR_DRAW_REFUSE` | `compositor/util/comp_cursor_look.c` (`comp_cursor_draw_debug_refuse`, called by the Metal, vk_native, GL, D3D11 and D3D12 compositors when they consume a cursor request, and by the D3D11 service for IPC clients - its own environment, ADR-046 Phase 4) | `getenv`, `static` cached | off | App, Svc | 4 | `1` makes every compositor refuse the runtime-drawn depth cursor (reason FORCED), so the state tracker reports `willDraw = false` and the app shows its OS cursor (#1952). Verification only |
| `DXR_CURSOR_DRAW_REFUSE_PERIOD_MS` | same as above | `getenv`, `static` cached | off | App, Svc | 4 | `N` (> 1) refuses during the first half of every N ms: a square wave that shows `willDraw` flipping both ways in one run (#1952). Verification only |
| `DXR_WEAVE_CURSOR_POINTER` | `compositor/multi/comp_multi_weave_cursor.c` (`comp_multi_weave_cursor_pointer_is_caller`, the desktop-Linux and macOS weave engines - the SERVICE's environment) | `debug_get_option`, once | `auto` | Svc | 4 | Where the weave-rect cursor's pointer comes from (ADR-046 Amendment 6): `auto` = the OS pointer where the service can read it (macOS, an X11 session), else the weave caller's `sampleUV` (Wayland); `os` / `caller` force one. The weave probes script the pointer through `caller`. Verification only |
| `DXR_CURSOR_SOFTEN` | `compositor/util/comp_cursor_look.c` (`comp_cursor_soften_params`, parsed by `u_cursor_soften_params_parse`; used by the Metal, D3D11 in-process and vk_native compositors, and by the D3D11 service - IPC clients, the workspace cursor lifted onto content, lifted rects - from the SERVICE's environment, ADR-046 Phase 4) | `getenv`, `static` cached (first cursor frame) | `both` | App, Svc | 1 | `off` \| `alpha` \| `blur` \| `both`: the lifted runtime-drawn cursor's crosstalk softening (ADR-046 Amendment 2 B.7) - edge blur ∝ ghost offset and opacity easing with lift, both exactly off on the glass. A/B for the panel check today; a candidate "cursor softness" setting later. One WARN line on first use prints the effective values |
| `DXR_CURSOR_SOFTEN_BLUR_K` | same as above | `getenv`, `static` cached | `0.1` | App, Svc | 1 | Blur radius in panel px per panel px of ghost offset (the on-screen disparity between neighbouring drawn views). `0` disables the blur. Invalid / negative = default |
| `DXR_CURSOR_SOFTEN_BLUR_MAX_FRAC` | same as above | `getenv`, `static` cached | `0.06` | App, Svc | 1 | Blur radius cap as a fraction of the drawn sprite height, in `[0, 0.5]` (0 = only the px ceiling) |
| `DXR_CURSOR_SOFTEN_BLUR_MAX_PX` | same as above | `getenv`, `static` cached | `8` | App, Svc | 1 | Hard ceiling on the blur radius, panel px, in `[0, 8]` |
| `DXR_CURSOR_SOFTEN_ALPHA_MIN` | same as above | `getenv`, `static` cached | `0.5` | App, Svc | 1 | Opacity at full lift, in `[0, 1]` (1 disables the fade) |
| `DXR_CURSOR_SOFTEN_FULL_D` | same as above | `getenv`, `static` cached | `0.03` | App, Svc | 1 | Cursor disparity magnitude (eye baselines) at which the opacity reaches `ALPHA_MIN`; smoothstep from 0. Must be > 0 |
| `DXR_DP_FORWARD_HORIZON` | `compositor/util/comp_weave_latency_win.h` (`predict_weave_to_scanout_ns`, feeds the DP `set_predicted_scanout` slot from the split + d3d11 + d3d12 weave paths) | `getenv`, cached | **on** (kill switch) | App | 1 | #206: per-weave FORWARD horizon for the vendor eye predictor, computed from the vsync-locked vblank grid (DXGI frame statistics — measured period, not nominal). `0` disables → the DP falls back to its retrospective smoothed heuristic, the pre-#206 behavior |
| `DXR_DP_FORWARD_HORIZON_LOOP` | `compositor/util/comp_weave_latency_win.h` (`predict_weave_to_scanout_ns` probes it; `po_observe`, fed from `after_present`'s resolve pass, learns the value) | `getenv`, cached | **on** (kill switch) | App | 1 | #1435: learns the pipeline's whole-period offset (composition frame on DComp chains, queued frame at governor depth ≥ 2) from realised flips — mode of the last 32 resolved weaves, ≥ 24 agreeing — and adds it to the forward horizon. `0` pins the offset at 0, the pre-#1435 feed |
| `DXR_DP_FORWARD_HORIZON_COMPOSED` | `compositor/util/comp_weave_latency_win.h` (`note_chain_mode`, called after every present by the D3D11 and D3D12 in-process targets and by the D3D11 service; `po_known`, `po_enter_state`) | `getenv`, cached | **on** (kill switch) | App, Svc | 1 | Adds the composition frame to the forward horizon as a known term: one period while DWM composes the chain, none while it scans out directly, read from the chain on every present. Without it the offset loop has to learn that period and its first decision comes about 17 s after the chain starts. A mode counts after 4 shown presents in a row said so, in both directions; a new chain starts without the term. Also the switch for the rest of the known-terms model: an app window's chain in the service starts at its queue depth minus one until the queue can be read, and the learned offset is kept per presentation mode and queue depth. `0` leaves all of it to the loop |
| `DXR_DP_FORWARD_HORIZON_QUEUE` | `compositor/util/comp_weave_latency_win.h` (`q_bound_qpc`, used by `predict_weave_to_scanout_ns`; armed through `q_set_direct` by the D3D11 and D3D12 in-process targets and by the D3D11 service) | `getenv`, cached | **on** (kill switch) | App, Svc | 1 | On a chain that scans out directly and presents vsynced, the forward horizon is never earlier than the vblank the present queue leaves for this frame (last shown present plus one period per present issued since). A frame queued behind another is aimed at its own vblank at once, instead of after the offset loop has learned the depth. Needs a count gap of 1..4 for 30 weaves in a row; after that a single gap out of range only suspends it for that weave. `0` leaves the depth to the loop |
| `DXR_WEAVE_SYNC_INPROC` | `compositor/vk_native/comp_vk_native_compositor.c` (`dxr_weave_sync_inproc_enabled`) | `getenv` (+ `debug.dxr.weave_sync_inproc`), cached | **on** (kill switch) | App | 4 | #2095 / ADR-055: the in-process weave against a self-submitting DP (Android CNSDK) runs as a GPU semaphore chain — pre batch → `set_weave_sync(pre_sem, post_sem)` → post batch → present, frame fences in a ring, no host wait on the commit thread (the acquire dummy-submit + idle, the pre-DP idle, the #837 post-weave drain and the synchronous frame fence are gone; app swapchain images are protected at `xrWaitSwapchainImage` by the fence of the commit that read them). `0` restores the host-wait path for the session, logged once (`#2095: in-process weave sync = …`). A per-device A/B diagnostic, not a configuration; ADR-055 removes it once the vendor fence ring ships. Replaces `DXR_WEAVE_POSTWAIT_QUEUE` / `debug.dxr.weave_postwait_queue`, which are deleted |
| `DXR_FILL_FENCE_PARK` | `compositor/vk_native/comp_vk_native_compositor.c` (fill path of `vk_dp_weave_and_present`) | `getenv`, cached | **on** (kill switch) | App | 1 | #1264 S1: a fill's GPU fence wait releases the compositor lock (re-validated on retake; superseded fills are dropped). `0` restores the lock-held synchronous wait |
| `DXR_FILL_MMCSS` | `auxiliary/util/u_fill_thread_win.h` (`u_fill_thread_join_mmcss`, all four fill threads) | `getenv` at thread start | **off** (opt-in) | App | 4 | #1264 S2: fill threads join MMCSS "Pro Audio" on `1`. Default off: measured NEGATIVE interaction with the S1 fence-park (combined, the tier collapsed below strikes-off — a park/wake-heavy thread is what MMCSS deprioritizes); neutral alone |
| `DXR_SPLIT_SAME_ADAPTER` | `compositor/xbridge/comp_split_gate.c` (`comp_split_gate_env_same_adapter`; consulted by the VK tier — ADR-039 Phase A — and the in-process D3D11 tier — Phase C, both accepted) | `getenv`, latched | **on** (`=0` kills) | App | 2 | ADR-039: engages the #918 split when render == scanout — one fill engine for every tier. Default flipped on the #1264 Phase A acceptance record (2026-08-29); the D3D11 tier joined on its Phase C record (its `DXR_SPLIT_SAME_ADAPTER_D3D11` bring-up env retired with the acceptance); `=0` restores the same-adapter decline on both tiers |
| `DXR_FILL_SHED_FIRE_MS` | `auxiliary/util/u_repaint_gate.h` (`u_fill_shed`; wired in the d3d11 + d3d12 fill loops) | `getenv`, latched per loop | off (`=<n>` arms an n-ms threshold; 6 = measured onset gap) | App | 2 | #1264 event-absorption shed: after a fill whose fire exceeded the threshold, fills are skipped for 2 panel periods then one probes — breaking the ~105 s event's phase-1 (GPU-slow) → phase-2 (race feedback) coupling. Keyed on measured fire= (leading indicator; the trailing-indicator governors limit-cycled). App frames never consult it |
| `DXR_SPLIT_D3D12_ROUTE` | `compositor/d3d12/comp_d3d12_compositor.cpp` (`d3d12_reroute_route_d3d11`; consulted at the same-adapter engage fork) | `getenv`, latched | d3d11 (`=own` keeps the tier's own out-arm) | App | 2 | #1264 heavy-d3d12 reroute: which arm a same-adapter d3d12 engage runs on. Default is the d3d11 fill arm (measured winner under real app load — 2.2–2.9 ms fires where the d3d12 arm serializes at 8–9 ms); `own` is the A/B control and the cube-class own-legs arm (its event record did not pass the matrix, so the partition refuses on it). Default-reachable since the d3d12 acceptance — the tier consults `DXR_SPLIT_SAME_ADAPTER` and its bring-up env retired |
| `DXR_SPLIT_D3D12_HYBRID_REROUTE` | `compositor/d3d12/comp_d3d12_compositor.cpp` (`d3d12_reroute_hybrid_policy`, via `comp_split_gate_setting_policy`; consulted at the d3d12 split gate; CLI report `targets/cli/cli_query.c`) | `u_setting_get_raw` (settings chain, managed), split-gate parse, latched | **on** on a cross-adapter box (a false spelling kills; `DXR_HUB=0` also kills it when this is unset) | App | 1 | #2375: hybrid d3d12 sessions weave through the D3D11 hub by default, with legs still open (single-dGPU #2371, Unreal, 2D-to-3D and view-count keys, eye-tracking change). #1310 / #2317: a HYBRID (cross-adapter) d3d12 session weaves and presents through the D3D11 hub (the #1264 reroute, `hub placement: hub=1 ... ingress=xbridge ingress_reason=cross_adapter reason=hybrid_reroute_default_on`) instead of the tier's own-legs #918 split. Default on as of #2375 on the hybrid-laptop record in #2374 / #2375. Open legs of that record, stated plainly: the single-dGPU desktop run (#2371) is open; the Unreal engine check is deferred; the mode switch is partial (3D→2D verified; 2D→3D and the 1/2/3 view-count keys unexercised); the eye-tracking state change is unexercised; the ADR-044 raw-alpha oracle is open. Precedence: this setting, when set, decides for the route (a false spelling `0` / `f...` / `n...` / `off` -> `hub=0 reason=hybrid_reroute_disabled_by_env`; any non-false value -> engaged with `reason=hybrid_reroute_opt_in`, even under `DXR_HUB=0`); unset, `DXR_HUB` killed -> `hub=0 reason=hub_disabled_by_env` (one hub, one kill switch); otherwise the default. Engages at any frame divisor since #2317 (before, it also needed `DXR_APP_FRAME_DIVISOR>=2`, #1309). A hub Stage A1 refusal prints `hub=0 reason=<the hub's token>`; a stand-up failure after it prints `CHANGED hub=0 reason=hybrid_reroute_stage_a_failed` (#2376); both fall back to the own-legs split. `hybrid_reroute_default_off` is a retired token (pre-flip logs) |
| `DXR_SPLIT_D3D12_HYBRID_REROUTE_REQUIRE_DIVISOR` | `compositor/d3d12/comp_d3d12_compositor.cpp` (`d3d12_reroute_hybrid_require_divisor`) | `getenv`, latched | off | App | 4 | #2317 A/B control: `=1` restores the #1309 gate, so the hybrid reroute engages only with `DXR_APP_FRAME_DIVISOR>=2` (`hub=0 reason=hybrid_reroute_needs_divisor` otherwise) |
| `DXR_D3D12_RELEASE_DRAIN_TIMEOUT_MS` | `compositor/d3d12/comp_d3d12_compositor.cpp` (`d3d12_app_drain_deferred` → `d3d12_app_release_fence_degrade`) | `debug_get_num_option`, cached | 2000 | App | 4 | #2362: the bound on a hub-route deferred drain (the `xrEndFrame`-side wait for the previous frame's work on the app-device queue). Past it the drain names the stall once (the app's release-fence Wait, which it releases from the CPU, or other queue work such as the xbridge copy, #1017) and the session drops to the no-fence path (immediate idle-wait at frame exit). It used to wait `INFINITE`. Tier 4: a recovery bound, not a tuning knob |
| `DXR_HUB` | `compositor/d3d11/comp_d3d11_compositor.cpp` (`d3d11_hub_policy`, decided first in `comp_d3d11_compositor_create`; CLI report `targets/cli/cli_query.c`) | `u_setting_get_raw` (settings chain, managed) + `comp_split_gate_parse_requested`, latched | **on** (cross-adapter and single adapter; `=0` kills) | App | 1 | #2317 step 2 (ADR-059 decision 4): the in-process D3D11 leg weaves and presents through the D3D11 hub (`comp_hub_d3d11`) for every session that passes its create-time checks, **on the cross-adapter (hybrid) topology and, since ADR-059 Amendment 4 (#2371 accepted), on a single adapter** (DIRECT ingress there; before, a single adapter declined with `same_adapter_opt_in` and the tier's own split bridged every frame). `=1` historically engaged it there. `=0` (and the split gate's other false spellings) is the kill switch (`hub placement: hub=0 reason=disabled_by_env`) and restores the tier's own legs exactly as before the flip; `=1` forces nothing past a refusal. `DXR_WEAVE_ON_SCANOUT=0` refuses the hub too, through the split gate (`reason=killed_by_env`). Since #2375 `=0` also kills the D3D12 hybrid reroute onto the same hub (`hub=0 reason=hub_disabled_by_env`) unless `DXR_SPLIT_D3D12_HYBRID_REROUTE` is set, which overrides it for that route. **OpenGL is opt-in again (`=1`): its default is withdrawn until a crash at window resize on the hub is fixed; unset reads `reason=not_requested`.** The in-process OpenGL shim (#2317 P3, `gl_hub_policy` in `compositor/gl/comp_gl_compositor.cpp`) reads the same setting with the same parse and follows the same rule: on by default, `=0` kills (`reason=disabled_by_env`); it was opt-in (exactly `=1`, `reason=not_requested` otherwise) until that flip |
| `DXR_HUB_FOLLOW_WINDOW_SCREEN` | `compositor/xbridge/comp_hub_follow.c` (`comp_hub_follow_enabled`; read by `comp_hub_d3d11_stage_a` and the d3d12 split gate) | `u_setting_get_raw` (settings chain, managed) + split-gate parse, latched | **on** (a false spelling kills) | App | 1 | #3118: the in-process D3D11 hub lives on the adapter that scans out the screen holding most of the window (ADR-047 Amendment 2's majority rule; an exact tie goes to the head panel), at create and, on the VK and D3D11 tiers, when the window moves to a screen on another adapter (a 500 ms dwell, not during a move/size loop; `hub placement: CHANGED hub=1 hub_dev=<old> -> <new> home=window_screen reason=window_screen_adapter`). Every `hub placement: hub=1` line names `home=window_screen` or `home=head_panel`. `=0` (or `off` / `f...` / `n...`) restores the pre-#3118 rule: the head panel's screen decides the adapter for the whole session and the hub never moves (`home=head_panel` on every line). A window on the head panel's screen behaves identically either way |
| `DXR_SERVICE_FOLLOW_WINDOW_SCREEN` | `compositor/d3d11_service/comp_d3d11_service.cpp` (`svc_follow_window_screen_enabled`; rule in `compositor/xbridge/comp_service_placement.c`) | `getenv`, latched | **on** (a false spelling kills) | Svc | 1 | #3118: under the output-device split, an app window whose screen the RENDER adapter scans out has its swapchain and weaver on the render device, at create and after a move (500 ms dwell; `presenter placement: CHANGED split=1 -> split=0 reason=window_screen_adapter`). `=0` keeps every app window on the output device. No effect on one adapter, on the head panel, or under a workspace controller |
| `DXR_SPLIT_FLAT_REPAINT` | `compositor/d3d11_service/comp_d3d11_service.cpp` (`svc_split_flat_repaint_enabled`, consumed by `pipeline_flat_present_split`; rules in `comp_flat_repaint_policy.h`) | `getenv`, latched | **on** (`0` kills) | Svc | 1 | #3200: under the output-device split, a visible app window that does not hold the panel keeps showing view 0 of its live content, flat, on a cross-adapter bridge of its own (at most about 30 pictures a second, only when the app painted). `=0` makes no bridge and leaves such a window with its last frame, or white if it never held the panel (`[RENDER] flat_skip` counts the ticks). No effect with the split off, or for a window on a screen of the render adapter |
| `DXR_HUB_INGRESS` | `compositor/hub_d3d11/comp_hub_d3d11.cpp` (`comp_hub_d3d11_wire_bridge` ingress policy) | `getenv`, per-wire | `direct` on one adapter for the D3D11 shim, the D3D12 reroute (#2518) and the VK deposit (since #2371's single-dGPU acceptance) | App | 4 | #2317 P2a: the hub's ingress A/B control. `xbridge` forces the cross-adapter bridge on a single adapter for every producer; `direct` opts the VK deposit into the in-place open; the D3D12 reroute takes it by default since #2518 (on a same-adapter hybrid laptop the staged ring's per-frame app-queue copy stalled the #2362 drain on ~96 % of frames and the weave picked the previous slot ~99 %, the #2375 Unreal data point). Cross-adapter sessions always take `xbridge` |
| `DXR_SPLIT_QUEUE_HIGH` | `compositor/d3d12/comp_d3d12_compositor.cpp` (Stage A out-queue creation; same-adapter engage only) | `getenv`, per-create | on under same-adapter (`=0` forces NORMAL) | App | 2 | #1264 Phase B: the same-adapter out queue is created at `D3D12_COMMAND_QUEUE_PRIORITY_HIGH` so weave submissions preempt the app's NORMAL direct queue (measured: NORMAL-vs-NORMAL balloons fire= 3.5–5× under a real app). Hybrid always NORMAL. A/B lever; refusal falls back to NORMAL with one WARN |
| `DXR_WEAVE_REPAINT_HASH` | `compositor/d3d11/comp_d3d11_compositor.cpp:4454` | `getenv` at create | off | App | 4 | Content-identity hash probe on repainted frames |
| `DXR_WEAVE_OUTPUT_LINEAR` | `compositor/multi/comp_multi_weave_linux.c` (`weave_create_output_dmabuf`) | `DEBUG_GET_ONCE_BOOL` | off | Svc | 2 | Desktop-Linux XR_DXR_weave stage B (#1699): the woven dma-buf output's DRM modifier. Default = the driver picks from every modifier the service's device can export (on an Intel Xe2 iGPU a compressed CCS layout, which a same-device GL consumer re-imports bit-exact); `1` forces `DRM_FORMAT_MOD_LINEAR`, the one layout every importer (another GPU, the CPU) can read, at a bandwidth cost. Only the dma-buf output is affected; the stage-A OPAQUE_FD output is unchanged |
| `DXR_SPAN_2D` (alias `DXR_WAYLAND_SPAN_2D`) | `compositor/multi/comp_multi_weave_linux.c` (`weave_span_2d_enabled`); `compositor/vk_native/comp_vk_native_compositor.c` (`vk_composite_offpanel_2d`, Wayland) | hand-rolled `static`, `getenv` once | **on** (kill switch) | Both | 4 | #1654: the part of a window that is off the 3D panel is painted flat 2D (one view of the atlas) instead of woven — in-process on Wayland, and in the desktop-Linux `XR_DXR_weave` service engine (X11 and Wayland alike, from the caller-published geometry; a window wholly off the panel skips the weave). `0` weaves the whole window, the pre-#1654 behaviour. Diagnostic |
| `DXR_WEAVE_FLAT_2D` | `compositor/multi/comp_multi_weave_linux.c` (`weave_flat_2d_enabled`) | hand-rolled `static`, `getenv` once | **on** (kill switch) | Svc | 4 | XR_DXR_weave spec v8 on desktop Linux (#1699): the caller's flat regions (per-submit `XrWeaveSubmitFlatRegionsDXR` + the sticky `xrWeaveSetScreenFlatRegionsDXR` latch) are painted flat in the woven output — the input page 1:1 for a batch submit, the centre view for v6 — because no Linux DP has a per-region lens to wish to. `0` accepts and ignores them (fully woven), the pre-change behaviour and the literal Windows/§2c "pixels unaffected" contract. Diagnostic |
| `DXR_TEST_SPAN_2D_INSET` | same two sites | hand-rolled `static`, `getenv` once | off | Both | 4 | Test hook for the above: pretends the panel is N px narrower and shorter, so the off-panel path is reachable with no second monitor. Paints 2D over real panel pixels — never for users |
| `DXR_LINUX_WEAVE_SPLIT` | `compositor/multi/comp_multi_weave_linux.c` (`weave_run_frame`) | `DEBUG_GET_ONCE_BOOL` | **on** (kill switch) | Svc | 4 | Desktop-Linux XR_DXR_weave (#1699): for a DP that submits its own command buffer during `process_atlas`, flush the pre-weave batch first so the DP's batch runs after this frame's blits (the Android #1036 ordering fix). `0` records everything in one buffer. Diagnostic |
| `DXR_LINUX_WEAVE_SYNC_FD` | `compositor/multi/comp_multi_weave_linux.c` (`weave_ensure_engine`) | `DEBUG_GET_ONCE_TRISTATE` | **auto** (off on NVIDIA, on elsewhere) | Svc | 4 | Desktop-Linux XR_DXR_weave stage B (#1699): whether the engine uses SYNC_FD semaphores for the caller's acquire sync_file and the per-frame release sync_file. Auto turns them off on an NVIDIA service device (vendor 0x10de) — the EGL native fence <-> Vulkan SYNC_FD hand-off is the suspect for ~2 fps / `VK_ERROR_DEVICE_LOST` on an RTX 4080 Laptop — and stage B then CPU-polls the acquire fence and completes synchronously (release fd -1). `1` forces fences on, `0` forces them off. The engine-init WARN `sync_file fences: …` names the path and why. Diagnostic / driver A/B |
| `DXR_WEAVE_REPAINT_APPTHREAD` | `compositor/gl/comp_gl_compositor.cpp:4788` | `getenv`, cached | off | App | 4 | #885 bisect: replay the repaint path on the app thread to separate "replay broken" from "DP is thread-affine" |
| `DXR_WEAVE_REPAINT_DIAG` | `compositor/gl/comp_gl_compositor.cpp:3117, 3324, 3434` | `getenv`, cached per site | off | App | 4 | #885 per-thread FBO / blit-error / texel probe |
| `DXR_WEAVE_REPAINT_NO2D` | `compositor/vk_native/comp_vk_native_compositor.c:3849` | `getenv`, cached | off | App | 4 | Skip the zones/Local2D composite on a repaint (#868 bisect) |
| `DXR_WEAVE_REPAINT_REFLATTEN` | `compositor/gl/comp_gl_compositor.cpp:3388` | `getenv`, cached | off | App | 4 | Force a repaint to re-run deposit/flatten. Source comment: "must never be a default" |
| `DXR_WEAVE_REPAINT_DRAIN` | `compositor/vk_native/comp_vk_native_compositor.c:4219` | `getenv`, cached | off | App | 4 | Force `vkDeviceWaitIdle` around a repaint (cross-queue race probe) |
| `DXR_WEAVE_SINGLE_THREAD` | `compositor/vk_native/comp_vk_native_compositor.c:6169` | `getenv` (+ `debug.dxr.weave_single_thread`) | on (Android; and vulkan_enable1 apps whose repaint shares the app's queue, #2393), off elsewhere | App | 1 | #1196 pins the DP weave to one thread where the DP is proven thread-affine |
| `DXR_WEAVE_APP_SUBMIT_GUARD` | `compositor/vk_native/comp_vk_native_compositor.c` (`dxr_weave_app_submit_guard`) | `getenv` (+ `debug.dxr.weave_app_submit_guard`), cached | **off** | App | 2 | #1394. Stops a fill weave running between the app's `xrBeginFrame` and `xrEndFrame`, i.e. across the app's own `vkQueueSubmit` calls. On Adreno every VkQueue in the process shares one GSL submission context and no `VK_LAYER_DXR_queue_lock` can load on Android, so a fill can lose the queue-timestamp race against the app and take the vendor weaver's own submit down with it. Measured on an NP02J: mini-window wedges 6/21 off vs 2/23 on, fullscreen weave rate 40-47 Hz off vs 17.6 Hz on. Off by default because that is more than half the weave rate for a partial fix, and it is a quality call. Tier 2 rather than 1: a user would only ever reach for it on a device showing the wedge |
| `DXR_LATE_WEAVE` | `compositor/d3d11/comp_d3d11_target.cpp:56`; `d3d11_service/…:215`; `d3d12/comp_d3d12_target.cpp:73`; `gl/…:3329`; `vk_native/comp_vk_native_target.cpp:2346` | `u_setting_get_raw` (managed, Phase 2B), cached per site | **on** | App + Svc | 1 | Weave as late as possible before scanout. The largest single latency win |
| `DXR_LATE_WEAVE_LINUX_PACE` | `compositor/vk_native/comp_vk_native_target.cpp` (`dxr_late_weave_linux_pace`) | `getenv`, cached | **off** | App | 3 | #2068 opt-in: pace enable1 weaves on the previous commit's `wp_presentation` feedback (present_wait latency-1 behaviour without present_wait). Wayland only |
| `DXR_LATE_WEAVE_LINUX_PACE_MAX_LATENCY` | `compositor/vk_native/comp_vk_native_target.cpp` (`dxr_late_weave_linux_pace_latency`) | `getenv`, cached | 1 | App | 3 | Latency for feedback pacing, 1..4; mirrors `DXR_LATE_WEAVE_MAX_LATENCY` |
| `DXR_LATE_WEAVE_LINUX_GRID` | `compositor/vk_native/comp_vk_native_target.cpp` (`dxr_late_weave_linux_grid_optin`) | `getenv`, cached | **off** | App | 3 | #2068 opt-in for the grid-paced late-weave tier on desktop Linux (enable1 apps). Off by default: at a fixed margin it cost presents on a composited desktop; the adaptive lead awaits a panel A/B |
| `DXR_VK_PRESENT_FEEDBACK` | `compositor/vk_native/comp_vk_native_target.cpp` (`target_present_feedback_create`) | `getenv`, per target | **on** (desktop Linux) | App | 4 | #2062 kill switch for the window-system vblank-grid feeder (Wayland `wp_presentation` / X11 Present). Triage only |
| `DXR_LATE_WEAVE_MAX_LATENCY` | `compositor/util/comp_weave_latency_win.h:221`; `vk_native/comp_vk_native_target.cpp` (`vk_late_weave_max_latency`) | `getenv` into a file-scope governor | 1 | App + Svc | 3 | Frame-latency depth, clamped `1..LATE_WEAVE_MAX_DEPTH`. Only `base` is latched; `effective` already moves at runtime. On the desktop-Linux present_wait tier the depth is governed (max of the commit-to-glass lag floor and the slip level, #2119) and an explicit value pins it, governor off |
| `DXR_LATE_WEAVE_REPAINT_HOLD` | `compositor/util/comp_weave_latency_win.h` (`late_weave_governor::on_mark`, stamped from `comp_d3d11_target_weave_mark_repaint`) | `getenv` in the governor | **on** | App | 3 | #1339: while a repaint presented in the last second the governor holds the initialised depth and walks any escalation back one level per app mark — the queue levels a saturated app earns are what repaints fill, and on a blind-join arm that depth is latency the eye predictor never sees. `0` = old behaviour |
| `DXR_LATE_WEAVE_AUTOBACKOFF` | `compositor/util/comp_weave_latency_win.h:224`; `vk_native/comp_vk_native_target.cpp` (`dxr_late_weave_autobackoff`) | `getenv` into the same governor | on | App + Svc | 3 | Backs the depth off on saturation; 30 s dwell, doubling, capped at 5 min. `0` also holds the desktop-Linux present_wait tier at depth 1 (#2119) |
| `DXR_LATE_WEAVE_SLIP_CAP` | `compositor/util/comp_weave_latency_win.h` (`late_weave_governor::base_latency` probes; `on_mark` applies) | `getenv` into the same governor | **on** (`0` = pre-2026-09 policy) | App + Svc | 1 | Damps governor depth flapping: slip-rate escalation capped at `needed_depth()+1`, return probe needs 3 clean slip windows, slip re-escalation within two dwells of a probe doubles the dwell (30 → 60 → 120 → 300 s). Every depth change is a whole-period step in the eye-predictor horizon (#1437 follows with ~0.5 s lag). Measured on a 48 fps app: 8–10 changes/90 s → ~4; `AUTOBACKOFF=0` → 0 and 10× fewer wrong slot calls |
| `DXR_LATE_WEAVE_SCANOUT_WAIT` | `compositor/util/comp_weave_latency_win.h` (`late_weave_stage2_gate`, consulted by `comp_d3d11_target_weave_mark` and the D3D12 target's weave + repaint pacers) | `getenv`, latched once | **auto**: stage 2 on only for a chain DXGI reports scanning out directly (`OVERLAY`/independent flip, 30 consecutive frames), off while `COMPOSED` or unknown; `0` forces off, `1` forces on | App | 1 | #2564: the stage-2 scanout wait cannot help a DWM-composed window (the present after scanout always misses DWM's vblank pickup) and was the source of depth-1 30 fps, governor churn and resize-drag stutter on the 8K Leia box. An A/B / triage override, not a user setting |
| `DXR_PREDICT_LEGACY` | `compositor/util/comp_late_weave_lookahead.h:56` | `getenv` | off | App | 4 | Restores the pre-#867 `period x 2` lookahead constant, for A/B |
| `DXR_VK_BRIDGE_PACING` | `compositor/vk_native/comp_vk_native_target.cpp:99` | `getenv`, cached | governor (auto) | App | 1 | `0..3` pins the VK bridge queue depth and disables governor transitions (#912) |
| `DXR_VK_TRANSPARENCY_READBACK` | `compositor/vk_native/comp_vk_native_target.cpp` (`dcomp_setup`, `dcomp_build_ring`) | `DEBUG_GET_ONCE_BOOL` | **on** | App | 4 | #2708 kill switch. When the DComp bridge cannot import its D3D11 shared textures into Vulkan (Adreno X2: `vkAllocateMemory` -3 for every handle type), the bridge reads the woven image back to the CPU and `UpdateSubresource`s it into the same premultiplied DComp swapchain, so a transparent VK app keeps live per-pixel alpha. Never engages where the import works. `0` restores the opaque-WSI fallback. Triage only |
| `DXR_VK_QUEUE_MODE` | `compositor/vk_native/comp_vk_native_compositor.c:6200`; `state_trackers/oxr/oxr_vulkan.c:353` | `getenv`, uncached | `auto` | App | 1 | #902 repaint queue tier. The `oxr_vulkan` read decides layer injection at `VkInstance` create — irreversible for that instance |
| `DXR_VK_QUEUE_LOCK` / `DXR_VK_QUEUE_LOCK_DISABLE` | read by the **Vulkan loader**, not the runtime: `enable_environment` / `disable_environment` of `/usr/share/vulkan/implicit_layer.d/VkLayer_DXR_queue_lock.json` (desktop Linux); also read by `queue_lock_layer.c` to report the route | loader, per `vkCreateInstance` | unset (implicit layer inert) | App (its env) | 1 | #886: `=1` puts `VK_LAYER_DXR_queue_lock` into a vulkan_enable1 app's chain so the #868 repaint can share its queue; `_DISABLE=1` vetoes the implicit layer |
| `DXR_VK_DEPOSIT` | `compositor/vk_native/comp_vk_native_deposit.cpp:42` | `DEBUG_GET_ONCE_BOOL` | off | App | 1 | VK-0 same-adapter D3D11 deposit for the atlas (#1178) |
| `DXR_VK_DEPOSIT_PROBE` | `compositor/vk_native/comp_vk_native_deposit.cpp:43` | `DEBUG_GET_ONCE_BOOL` | off | App | 4 | One-shot readback proof of the deposit. Diagnostic |
| `DXR_VK_REQUIRE_WIN32_EXTERNAL` | `state_trackers/oxr/oxr_vulkan.c` | `DEBUG_GET_ONCE_BOOL` | off | App | 4 | Kill switch for #1539. `=1` puts `VK_KHR_external_{memory,semaphore,fence}_win32` and the base `VK_KHR_external_{semaphore,fence}` (optional on Windows since the Adreno X fix) back in the REQUIRED device-extension set for every Windows Vulkan app (both `xrGetVulkanDeviceExtensionsKHR` and `xrCreateVulkanDeviceKHR`). Diagnostic / rollback only |
| `DXR_VK_REQUIRE_LINUX_EXTERNAL` | `state_trackers/oxr/oxr_vulkan.c` | `DEBUG_GET_ONCE_BOOL` | off | App | 4 | Kill switch for #1576, the desktop-Linux sibling of the Win32 one above. `=1` puts `VK_EXT_external_memory_dma_buf`, `VK_EXT_image_drm_format_modifier`, `VK_KHR_external_semaphore_fd` and `VK_KHR_external_fence_fd` back in the verbatim `xrGetVulkanDeviceExtensionsKHR` answer. Deliberately a separate variable so the two platform arms roll back independently. Diagnostic / rollback only |
| `DXR_PRESENT_OPAQUE` | `d3d11/comp_d3d11_compositor.cpp:104`; `d3d11/comp_d3d11_target.cpp:32`; `d3d12/comp_d3d12_compositor.cpp:94`; `d3d12/comp_d3d12_target.cpp:33`; `vk_native/comp_vk_native_compositor.c:138`; `vk_native/comp_vk_native_target.cpp:75` | `DEBUG_GET_ONCE_BOOL` ×6 **independent TU caches** | off | App | 1 | Opaque flip chain instead of the composed chain. Sets swapchain `AlphaMode` |
| `DXR_APP_HWND_LATENCY` | `compositor/d3d11_service/comp_d3d11_service.cpp:263` | `getenv`, **uncached** | 2 on the split, 1 on the render device | Svc | 1 | Frame-latency depth on the app-HWND present path. Consumed at `SetMaximumFrameLatency` |
| `DXR_COMMIT_PACE` | `compositor/d3d11_service/comp_d3d11_service.cpp:19741` | `getenv`, `static` cached | on (1; 0/1/2) | Svc | 2 | Commit backpressure. `=0` lets a client run free; `=2` is the legacy tick-align shape |
| `DXR_LIFT_MAX_INPUT_EDGE` | `compositor/d3d11_service/d3d11_lift.cpp` (`d3d11_lift_create`, parsed by `u_lift_max_input_edge_parse`; applied per snapshot in `submit_locked` via `u_lift_cap_dims`) | `getenv` once at lift-module create | **1920** (`0` = off; 1-255 clamp to 256) | Svc | 2 | XR_DXR_lift (ADR-042): caps the long edge of a lift-flagged weave rect's snapshot before the vendor module (aspect kept, dims even, box-filtered). The module synthesizes views at INPUT resolution and the result is stretched back into the rect, so a device-pixel snapshot only costs time: measured on an 8K Leia panel (NeurD DirectML) a fullscreen 7680x4319 player converted at 132 ms (~6.5 Hz) vs 48 ms at 1080p-class input. Never applied to an app's explicit `xrSubmitLiftFrameDXR` frame. Latched only by the create-time read — could go live. **User-facing: yes** — the natural "Convert-to-3D quality" tier (e.g. Fast 1280 / Balanced 1920 / Sharp 3840 / Native 0) |
| `DXR_LIFT_LETTERBOX` | `compositor/d3d11_service/d3d11_lift.cpp` (`d3d11_lift_create`, parsed by `u_lift_letterbox_parse`; measured per snapshot in `letterbox_step`, decided by `u_lift_letterbox_update`, applied in `submit_locked`; recomposed in `comp_d3d11_service.cpp` `lift_weave_rect_batch` / `lift_weave_rects_nview`) | `getenv` once at lift-module create | **on** (`0` = off) | Svc | 2 | XR_DXR_lift (ADR-042): crops a lift-flagged weave rect's snapshot to its ACTIVE area when it holds black letterbox/pillarbox bars (GPU row/column non-black profile, async readback, ~45-frame settle, instant un-crop, symmetry rule so subtitles in a bar stay in it), before the `DXR_LIFT_MAX_INPUT_EDGE` cap. The bars (subtitles included) are woven FLAT, identical in both views. Measured on the 8K Leia panel: 3386x1904 rect with a 2.39:1 still + subtitle → active 3386x1422, bars |L-R| = 0.00, module input 1920x806 instead of 1920x1080. Never applied to an app's explicit `xrSubmitLiftFrameDXR` frame. **User-facing: maybe** — an on/off "Crop black bars" toggle next to the Convert-to-3D quality tier |
| `DXR_LIFT_AUTO_CONVERGENCE` | `compositor/d3d11_service/d3d11_lift.cpp` (`d3d11_lift_create`, parsed by `u_lift_autoconv_source_parse`; measured in `autoconv_poll` / `autoconv_issue`, applied in `lift_convert_one`) | `getenv` once at lift-module create | **`runtime`** (`module` / `off` / `0` = the module's own) | Svc | 2 | XR_DXR_lift (epic #1858): who picks the convergence of a lifted SBS / N-view stream whose app leaves it AUTO, on a provider that does not declare XRT_CONV_CAP_AUTO_CONVERGENCE. `runtime` = the centre-weighted foreground mode of the conversion's own depth (sampled ~8 Hz), smoothed (tau 0.6 s, dead band, median of 3, scene cuts ramp in ~0.2 s) and passed as a caller-set convergence; the module is asked for its auxiliary depth for it. `module` = AUTO passes through (pre-#1858 behaviour), for A/B. A conversion provider that declares `XRT_CONV_CAP_AUTO_CONVERGENCE` owns AUTO regardless of this lever, and its streams never run the runtime observer (ADR-053 Amendment 1). Spec: XR_DXR_lift.md section 4.4 | **User-facing: maybe** - an A/B switch only today |
| `DXR_FENCE_WAIT_MS` | `compositor/d3d11_service/comp_d3d11_service.cpp:15911` | `getenv`, `static` cached | 4 (clamped 0..16) | Svc | 2 | Budget for the workspace-sync fence wait on a client's IPC thread |
| `DXR_CMD_QUEUE` | `compositor/d3d11_service/comp_d3d11_service.cpp:2341` | `getenv`, `static` cached | on | Svc | 1 | Command-queue submission path vs. the fair-lock path (A/B) |
| `DXR_COMPOSE_FROM_COPY` | `compositor/d3d11_service/comp_d3d11_service.cpp:2328` | `getenv`, `static` cached | **off** ("until soaked") | Svc | 1 | Compose from a service-owned `CopyResource` instead of sampling the shared handle |
| `DXR_SPLIT_INGRESS` | `compositor/xbridge/comp_split_gate.c:71`; (CLI report `cli_query.c:194`) | `getenv`, **uncached** | `adaptive` | App | 1 | `adaptive` reads a still source in place; `staged` pins the PR 3-5 per-frame copy. A/B control, not tuning |
| `DXR_XB_PLANE_DAMAGE` | `compositor/xbridge/comp_xbridge.cpp` (`comp_xbridge_create`; decisions in `comp_xbridge_plane_policy.h`) | `getenv`, once per bridge | **on** (`0` = off) | App | 4 | Pixel-true damage for the #918 bridge planes on a cross-adapter bridge. When a plane's content seq changes, the bridge compares the new source with a producer-local copy of the last accepted pixels in 32 px tiles (compute pass on the render GPU, CPU wait bounded at 8 ms) before it records the copies: identical pixels cost no transport (the slots are relabelled), different pixels cost the bounding box of the differing tiles instead of the caller's layer-rect union. No answer (first frame, after an invalidate, timeout, failure) = the old rule. Same-adapter bridges never probe. Counters on the `[RENDER] plane=` line (`probes`, `identical`, `probe_timeouts`, `probe_wait_us_mean/max`) and the `#918 DIAG` line. `=0` restores the previous behaviour for A/B. Diagnostic / rollback only |
| `DXR_BG2D` | `compositor/util/comp_bg2d.c:102` | `getenv` (+ `debug.dxr.bg2d`) | disabled | App | 1 | De-occlusion backdrop: `grad`, `solid:RRGGBB`, `capture[:socket]`, … |
| `DXR_BG2D_SYNC` | `comp_bg2d.c:219` via `bg2d_int_knob` | `getenv` (+ sysprop), cached | **on** | App | 4 | #1120 slot-16 lifetime sync. `=0` restores the racy behaviour for a one-binary A/B |
| `DXR_BG2D_JIGGLE` | `comp_bg2d.c:850` via `bg2d_int_knob` | `getenv` (+ sysprop), cached | 0 (off) | App | 4 | Deliberate canvas churn at N Hz to force the #1120 race. Test-only |
| `DXR_L2D_CLIP` | `compositor/vk_native/comp_vk_native_compositor.c:143` | `DEBUG_GET_ONCE_BOOL` | **on** | App | 1 | #862 clips the Local2D composite to non-identity pixels |
| `DXR_LAZY_TRANSPARENCY` | `compositor/vk_native/comp_vk_native_compositor.c` (`vk_lazy_transparency_setup`) | `DEBUG_GET_ONCE_BOOL` | **on** | App | 4 | Lazy transparency (desktop Linux): a transparency-capable session runs the DP's desktop capture, compose-under and alpha-gate only while its content carries alpha < 1. `=0` keeps them on for the whole session (the pre-slot behaviour), for A/B. Only engages when the DP implements `set_transparency_active` |
| `DXR_LAZY_PRESENT_CHAIN` | `compositor/hub_d3d11/comp_hub_d3d11.cpp` (`lazy_chain_frame`) | `getenv`, read once per session | **on** (`=0` turns it off; the switch makes the new chain before it breaks the old one, so no empty window shows between them) | App | 4 | Lazy present chain (Windows, D3D11 hub): while lazy transparency is engaged and the target was created composed, content opaque for `COMP_LAZY_PRESENT_CHAIN_DWELL_FRAMES` (120) consecutive app frames moves the session to the opaque HWND flip chain that `DXR_PRESENT_OPAQUE` builds, and the first app frame with alpha < 1 moves it back to the composed chain (`comp_d3d11_target_set_composed`). A failed switch keeps the previous chain for the session. `=0` keeps the composed chain for the whole session (the previous behaviour), for A/B. Never engages when `DXR_LAZY_TRANSPARENCY=0`, under `DXR_PRESENT_OPAQUE=1`, or on a DP without `set_transparency_active` |
| `DXR_LINUX_DIRECT_SCANOUT` | `compositor/vk_native/comp_vk_native_compositor.c:5845` | `getenv` | off | App | 1 | Opt-in RandR direct-scanout present path on Linux |
| `DXR_WINDOW_POS` | `compositor/vk_native/comp_vk_native_compositor.c:5248` | `getenv` | plug-in reported | App | 1 | `"x,y"` override for the self-owned window position (#715) |
| `DXR_WINDOW_FULLSCREEN` | `compositor/vk_native/comp_vk_native_window_xcb.c:273` | `getenv` | on | App | 1 | `=0` opts out of EWMH fullscreen placement (Linux XCB) |
| `DXR_LENS_VISIBILITY` | `auxiliary/util/u_window_visibility_win32.c` (`u_window_visibility_create`, called by every in-process native compositor and the D3D11 service's default policy) | `DEBUG_GET_ONCE_BOOL` (settings chain, managed) | **on** (kill switch) | App + Svc | 1 | ADR-062 D1/D2: a 3D window that is minimized, cloaked, hidden after it was shown, behind a locked session or an off display, or covered (bar 2% of its area) for 1.5 s stops holding the panel's lens in 3D; `0` keeps the lens wish of hidden windows (and turns tier 2 off with it) |
| `DXR_LENS_OVERLAY_PROCESSES` | `auxiliary/util/u_window_visibility_win32.c` (`u_window_visibility_create`) | `debug_get_option` (settings chain, managed) | unset (built-in list) | App + Svc | 1 | ADR-062 D1: comma-separated process image names (`foo.exe,bar.exe`) whose windows never count as occluders, added to the built-in overlay list |
| `DXR_HIDDEN_SKIP_PRESENT` | `auxiliary/util/u_window_visibility.c` (`u_window_visibility_skip_present_enabled`, consulted by the in-process compositors' weave paths and the D3D11 service's default policy) | `DEBUG_GET_ONCE_BOOL` (settings chain, managed) | **on** (kill switch) | App + Svc | 1 | ADR-062 D3 (tier 2): a window hidden on every screen is neither woven nor presented (the weaver, swapchains and target stay alive; the app's pacing is unchanged); `0` keeps weaving and presenting it, e.g. for window-capture sharing of a covered window |
| `DXR_HIDDEN_DEMOTE_FORCE` | `auxiliary/util/u_window_visibility_report.c` (`u_wv_demote_force_get`, read by the state tracker at session create) | `debug_get_option` (settings chain, managed) | minimize | App | 1 | ADR-062 D4: a session that did not opt in (or out) through XR_DXR_window_visibility moves to SYNCHRONIZED (`shouldRender` false) while its window is minimized: `minimize` (default) / `off` (kill switch) / `all` (compatibility-test lever: any hidden reason). Never while it is the foreground window, never before it was first shown; one WARN per session names the value in effect. A candidate user setting ("pause minimized 3D apps") |
| `DXR_MONO_AUTO_2D` | `state_trackers/oxr/oxr_session.c` (`mono_auto_2d_eligible`, consulted by `oxr_session_mono_auto_2d_frame` at every `xrEndFrame`) | `DEBUG_GET_ONCE_BOOL` | **on** (kill switch) | App | 1 | Kill switch for automatic hardware 2D when a stereo session submits one flat picture (every projection view on the same swapchain, `imageArrayIndex` and `imageRect`; projection layers only) for 0.5 s; the first differing frame returns to 3D. Never engages for a session that called `xrRequestDisplayModeDXR` or `xrRequestDisplayRenderingModeDXR`. `0` keeps such frames woven. Enacted by the in-process Vulkan compositor on desktop Linux; rule in `util/u_mono_auto_2d.h`, spec in [XR_DXR_display_info](../specs/extensions/XR_DXR_display_info.md) § *Automatic 2D on a flat stereo submission* |
| `DXR_XCB_ADOPT_OWN_WINDOW` | `compositor/vk_native/comp_vk_native_window_xcb.c` | `getenv` | auto (on when the app's VkInstance has no `VK_KHR_xcb_surface`) | App | 1 | Hosted window becomes an input-transparent child of the process's own top-level X11 window instead of a second top-level: one presenting surface for a hosted Windows app under a translation layer (#2322); `=1` forces, `=0` disables |
| `DXR_WIN32_ADOPT_OWN_WINDOW` | `compositor/d3d11/comp_d3d11_window.cpp` (`comp_d3d11_window_create_hosted`; policy `compositor/util/comp_adopt_window_policy.h`) | `debug_get_option` (env, read once) | auto (on for an in-process hosted D3D11 / D3D12 session whose process owns exactly one visible, unowned, non-tool top-level window on the 3D panel's monitor that is not exclusive full-screen) | App | 1 | Windows twin of `DXR_XCB_ADOPT_OWN_WINDOW` (#2637): the hosted window becomes an owned, non-activating, click-through popup tracking the app's own window's client area (WinEvent hooks; no subclassing, no `AttachThreadInput`), sized to it, instead of a second full-screen top-level, so the 3D picture and the app's input focus are one window; `=1` forces (foreground, else largest window, any monitor), `=0` disables. One WARN names the decision and the rect |

### Native-Wayland window drag (#1748)

| Var | Read site | Mechanism | Default | Proc | Tier | What it does |
|---|---|---|---|---|---|---|
| `DXR_WL_MOVE_SYNC` | `compositor/vk_native/comp_vk_native_compositor.c` (`comp_vk_native_compositor_create`, the app-provided Wayland surface branch) | `getenv` at compositor create | **on** whenever the `window-geometry@displayxr.org` extension supports it (version 9+, GNOME 45+) | App | 1 | Move-synchronised re-weave: every commit carries a 1x1 subsurface tag of the position its frame was woven for, and the extension paints each frame of a compositor drag (title bar, Super+drag, the right-button pointer drag) only there, so no frame is ever shown off its woven origin — no drag lattice, no drop snap. `0` keeps the drag-lattice path (§8 of `docs/specs/runtime/wayland-window-geometry.md`), which is also what runs with an older extension, on GNOME 40–44, on X11/XWayland, or with no extension. Spec §9 |
| `DXR_WL_MOVE_SYNC_FILL` | `compositor/vk_native/comp_vk_native_compositor.c` (`vk_wl_move_fill_due`, consulted by the vk repaint loop) | `getenv`, `static` cached | **on** (kill switch) | App | 4 | While a move-synced window is being dragged, the repaint loop re-weaves the last atlas at the window's new position whenever no weave has chosen an origin for most of a refresh period, so the window advances on paints the app itself does not fill. Never more than one weave per period, never across the app's frame. With an app that already weaves ~50/s (FIFO-bound) it rarely fires; its effect with a 30 Hz app was within run-to-run noise in the headless harness (spec §9.5). `0` for A/B |

### GPU placement

| Var | Read site | Mechanism | Default | Proc | Tier | What it does |
|---|---|---|---|---|---|---|
| `DXR_D3D_FORCE_GPU` | `auxiliary/d3d/d3d_render_adapter.cpp:303` (`env_forced_adapter`); (CLI report `cli_query.c:272`) | `getenv`, uncached; call site runs once per app | unset | Both | 1 | **Supported contract** (#845). `scanout` / `igpu` / `dgpu` / index. Read at `xrGetD3D11GraphicsRequirementsKHR` / `…D3D12…` time |
| `DXR_VK_FORCE_GPU` | `auxiliary/vk/vk_bundle_init.c:625` (`env_forced_gpu_index`); LUID resolved in `targets/common/target_instance.c:191` | `getenv`, uncached | unset | Both | 1 | Same contract for the Vulkan physical device |

### Android

All five also accept `debug.xrt.<NAME>` as a system property via
`get_option_raw`'s Android branch — but **not for free, and not for every knob.**

#### TRAP: the `debug.xrt.` prefix strands long names, silently

Android's `PROP_NAME_MAX` is 32 *including* the NUL, so a property name has 31
usable characters. The `debug.xrt.` prefix consumes 10 of them, leaving 21 for the
knob — and **33 of the runtime's 80 option knobs are longer than that**, so they
cannot be reached through this channel at all. `__system_property_get` simply does
not find them; nothing logs, nothing errors, and the knob reads as unset.

Observed: setting `debug.xrt.DXR_FRAME_STAGE_TIMING` (32 chars prefixed) produced no
`[FRAME_STAGES]` rows whatsoever. The name-length arithmetic is the likely mechanism
and matches every symptom, but a direct `getprop` round-trip on the long name has not
been run — confirm that before quoting this as settled.

Stranded knobs include several that matter most for on-device tuning:
`DXR_FRAME_STAGE_TIMING`, `DXR_VBLANK_GRID_PACING`, `DXR_WEAVE_REPAINT_TRACE` /
`_FORCE` / `_GATE`, `DXR_SPLIT_SAME_ADAPTER`, `DXR_DP_FORWARD_HORIZON`,
`DXR_LATE_WEAVE_MAX_LATENCY`, `DXR_APP_FRAME_DIVISOR_ANY_TIER`.

**The workaround already in use, and the pattern to copy:** give the knob an explicit
SHORT sysprop alias under `debug.dxr.*` at its own read site, with the environment
variable still winning when set. `debug.dxr.weave_repaint_trace` (29) fits where
`debug.xrt.DXR_WEAVE_REPAINT_TRACE` (33) cannot. Every knob wired that way this
cycle — `weave_repaint_{trace,force,gate}`, `vblank_grid_pacing`, `repaint_phase`,
`app_frame_divisor`, `pin_frame_rate`, `late_weave` — works on device; the ones left
on the generic path do not.

A general fix would be a shorter prefix (`dxr.` leaves 27) or a hash/alias table, but
either changes the documented contract, so it wants its own decision rather than a
drive-by.

| Var | Read site | Mechanism | Default | Proc | Tier | What it does |
|---|---|---|---|---|---|---|
| `DXR_ANDROID_ADPF` | `compositor/multi/comp_multi_system.c:125` | `DEBUG_GET_ONCE_BOOL` | **on** | App | 1 | ADPF hint session on the render thread; avoids the ~13 ms core-park stall (#646) |
| `DXR_ANDROID_PIPELINE_WEAVE` | `compositor/multi/comp_multi_system.c:144` | `DEBUG_GET_ONCE_BOOL` | **on** | App | 1 | Pipelines the weave by one frame so it overlaps the pacing sleep (#663) |
| `DXR_ANDROID_PRESENT_TS` | `compositor/multi/comp_multi_system.c:124` | `DEBUG_GET_ONCE_BOOL` | **on** | App | 1 | Phase-split present loop with per-phase timestamps |
| `DXR_ANDROID_VSYNC_PACING` | `compositor/main/comp_target_swapchain.c:116` | `DEBUG_GET_ONCE_BOOL` | **on** | App | 1 | Feeds AChoreographer vsync timestamps into the pacer (closed loop) |
| `DXR_ANDROID_WEAVE_SPLIT` | `compositor/multi/comp_multi_weave_android.c:75` | `DEBUG_GET_ONCE_BOOL` | **on** | App | 1 | Kill switch for the self-submitting-DP split submission path |
| `DXR_MULTI_MODE_WISH_KEEP` | `compositor/multi/comp_multi_compositor.c` (`multi_compositor_request_display_mode`, `multi_compositor_init_session_render`; rule in `comp_multi_mode_wish.h`) | `DEBUG_GET_ONCE_BOOL` (Android: `debug.xrt.DXR_MULTI_MODE_WISH_KEEP`), read by the service | **on** (kill switch) | Service | 1 | A session's hardware 2D/3D request that arrives while its render path is down (between `xrEndSession` and the rebuild after `xrBeginSession`) is kept as the standing wish, and a reused (cached, #528) display processor is told that wish when the render path comes back. Without it an app paused by a dialog came back with a 3D mode active and the lens off. `0` restores the old rule |
| `DXR_MULTI_MODE_REQUEST_EVENT` | `compositor/multi/comp_multi_compositor.c` (`multi_compositor_client_request_rendering_mode`, called by `ipc_handle_compositor_request_rendering_mode` on Android) | `DEBUG_GET_ONCE_BOOL` (Android: `debug.xrt.DXR_MULTI_MODE_REQUEST_EVENT`), read by the service | **on** (kill switch) | Service | 1 | The Android service answers a service-mode session's `xrRequestDisplayRenderingModeDXR`: when the mode differs from the session's previous one, the hardware 2D/3D state follows the mode and the session gets `XrEventDataRenderingModeChangedDXR`. Without it the app was never told that its own switch took (a 2D/3D key worked once). `0` restores the old rule: the mode is recorded and nothing is sent |
| `DXR_ANDROID_OOP_PREDICTED_SCANOUT` | `compositor/multi/comp_multi_system.c` (`debug_get_bool_option_android_oop_predicted_scanout`) | `DEBUG_GET_ONCE_BOOL` | **on** (kill switch) | Svc | 4 | The per-session (IPC client) route hands the display processor a weave-to-scan-out target before every weave (`set_predicted_scanout`), as the in-process compositor does (#206). `0` publishes nothing, as before: the DP then uses its own fixed default horizon (40 ms on the Leia tablet DP), and a vendor SDK that corrects for the panel's raster may switch that correction off by itself. Set as `debug.xrt.DXR_ANDROID_OOP_PREDICTED_SCANOUT`, read once per runtime process |
| `DXR_ANDROID_OOP_REPAINT` | `compositor/multi/comp_multi_system.c` (`debug_get_bool_option_android_oop_repaint`) | `DEBUG_GET_ONCE_BOOL` | **on** (kill switch) | Svc | 4 | The per-session route keeps a client's delivered frame and weaves it again on every display tick the client delivers no new one, with fresh eyes and a fresh target (this route's #868). Only for a frame whose swapchains all have at least two images. `0` = weave only when a frame is delivered, as before. Changes the weave cadence of every IPC client slower than the panel |
| `DXR_ANDROID_OOP_SCANOUT_GRID` | `compositor/multi/comp_multi_system.c` (`debug_get_bool_option_android_oop_scanout_grid`) | `DEBUG_GET_ONCE_BOOL` | **on** (kill switch) | Svc | 4 | What the per-session route publishes as the weave's scan-out: the vsync this present will get, on the panel's vsync grid (`comp_target_swapchain_predict_scanout_ns`). `0` = "now + the residual last measured", the first version's rule, whose consecutive targets are not a whole number of refresh periods apart |
| `DXR_ANDROID_OOP_PHASE_LOCK` | `compositor/multi/comp_multi_system.c` (`debug_get_bool_option_android_oop_phase_lock`) | `DEBUG_GET_ONCE_BOOL` | **on** (kill switch) | Svc | 4 | Locks the runtime's service loop to the panel's vsync while a per-session target reports display timing: the loop wakes on the panel's own grid at a phase steered to a constant present margin. `0` restores the free-running loop at the nominal rate. **Changes the pacing of every IPC client on Android** (the predicted display time handed to clients moves with the wake). While locked, the loop skips one tick whenever the display pipeline is measured one frame behind (a state a locked loop cannot leave by itself), and repeats the skip until it took |
| `DXR_ANDROID_OOP_PHASE_LOCK_MARGIN_MS` | `compositor/multi/comp_multi_system.c` (`debug_get_float_option_android_oop_phase_lock_margin_ms`) | `DEBUG_GET_ONCE_FLOAT` | 4.0 | Svc | 4 | The present margin the phase lock steers to, in ms: how long a woven frame waits for its composition. Smaller = a shorter weave-to-scan-out time and less room before a present misses its vsync |
| `DXR_ANDROID_OOP_TIMING_TRACE` | `compositor/multi/comp_multi_system.c` (`debug_get_bool_option_android_oop_timing_trace`) | `DEBUG_GET_ONCE_BOOL` | off | Svc | 4 | One WARN every 5 s with the per-session route's timing: weaves, new frames and repaints, the weave-to-scan-out time, layer_commit to weave, the present margin. A measurement aid |
| `DXR_ANDROID_WEAVE_STAGE_TRACE` | `compositor/multi/comp_multi_weave_android.c` (`debug_get_bool_option_android_weave_stage_trace`) | `DEBUG_GET_ONCE_BOOL` | off | Svc | 4 | One WARN every 5 s while a present-owner (`XR_DXR_weave`) client weaves, `weave stages (5 s)`: p50 / p95 / max of each stage of the synchronous submit handler, the client's IPC calls per weave and the handler thread's nice value (#2915). The caller's own submit time minus the handler's `total` is the time spent before the handler runs. A measurement aid; set `debug.xrt.DXR_ANDROID_WEAVE_STAGE_TRACE` before the service starts |
| `DXR_ASYNC_HANDOFF` (sysprop alias `debug.dxr.async_handoff`) | `compositor/vk_native/comp_vk_native_compositor.c:8193` (`dxr_async_handoff_resolve`) | `getenv`, then `__system_property_get`; env wins when non-empty; read once at compositor create | **auto** | App | 1 | Non-blocking in-process `xrEndFrame` hand-off (#1905 ask 2): the frame returns once committed and the weave thread serves it, at most one frame behind. `1` = forced on with **no** fallback (the A/B switch), `0` = always blocking, anything else = auto: on when `VK_LAYER_DXR_queue_lock` is live, single weave ownership is on and a runtime-owned queue exists, with a **harm-scored** fallback to blocking (#1962) that trips only when non-blocking measurably costs the app throughput and re-probes over a window. Trip / recovery / probe lines are WARN; the `#1905 trace` row's `handoff{mode=auto|fallback|probe|async|blocking … trips= recovered= probe_fails=}` is the live state. Design: `vk-late-weave-queue-serialization.md` §7.1 |

#### Android routing properties — deployment, not performance

These are **not** `DXR_*` environment variables and never will be: an Android
app is launched by the system, so there is no parent process to export an env
var, and the decision they make (in-process Architecture A vs a service client,
Architecture C) happens once at `xrt_instance_create`, before a window exists.
They are listed here because the census is meant to be the place you can look up
*any* `debug.dxr.*` name, and because a Control Panel on a large-format Android
device would plausibly surface the device tier.

| Property | Read site | Grammar | Default | Tier | What it does |
|---|---|---|---|---|---|
| `debug.xrt.XRT_FORCE_MODE` | `auxiliary/util/u_sandbox.c` (`u_sandbox_should_use_ipc`) | `ipc` / `native` | unset | 4 | The sysprop spelling of `XRT_FORCE_MODE`. Both directions. Device-wide |
| `debug.dxr.force_ipc` | same | `1`/`true`/`all`/`*` (whole device) **or** an allow-list of process names, `,`/`;`/space separated, `pkg*` prefixes allowed | unset | 4 | Dev routing. Routes a **shipped, unmodified** APK onto the service with no rebuild — the way to exercise #1277 P2(b) on a demo without touching its repo. Matched against `/proc/self/cmdline` (a satellite slot `<pkg>:dxrN` matches its package) |
| `ro.dxr.force_ipc` | same | allow-list **only** — a bare `1`/`*` is deliberately refused | unset | 2 | Device-class policy: "on this panel, these apps run out of process." Read-only, so OEM-build-set and not adb-settable on a locked device. Refusing the device-wide form is the ADR-036 rule (a device-wide deployment decision is what the Gradle flavor merge deleted) |

`XRT_FORCE_MODE` in the environment wins over all three, in both directions, and
is checked first. The app's own `<meta-data android:name="com.displayxr.force_ipc">`
is a separate, earlier signal in `targets/openxr/target.c` that a sysprop cannot
override back to native. Grammar is `u_sandbox_route_prop_selects()`, unit-tested
host-side in `tests/tests_aux_route_policy.cpp`.

#### Android weave-satellite properties (#1277) — sysprop-only, no `DXR_*` twin

The Architecture-C weave satellite is driven entirely by `debug.dxr.*` with no
environment-variable counterpart, for the same reason the routing properties
above have none: an Android app is launched by the system, so nothing exports an
env var into it. Until now **none of them appeared in this census at all**,
which made the census wrong about its own promise (`the place you can look up
*any* debug.dxr.* name`). All are read in
`compositor/multi/comp_multi_weave_android.c` unless noted; all default to the
pre-satellite behaviour when unset.

| Property | Read site | Grammar | Default | Tier | What it does |
|---|---|---|---|---|---|
| `debug.dxr.weave_satellite` | `comp_multi_weave_android.c:626` | `1` = on; anything else off | off | 4 | Master gate for the whole satellite. The woven output is presented by the SERVICE on a full-panel `TYPE_APPLICATION_OVERLAY` instead of returned to the client, so the weave lands *after* the platform's window transform. **Read once per client and cached** (`sat_checked`/`sat_enabled`, `:621`) — changing it mid-run needs a client restart. Any bring-up failure latches `sat_failed` and falls back bit-for-bit |
| `debug.dxr.satellite_scale` | `:639` | float, clamped `(0.05, 4.0]` | `1.0` | 4 | P0 diagnostic override of the global placement scale. **Demoted by P1** (`e777fc6b2`) to a diagnostic — the per-window derivation below is the real path. Set globally it mis-scales fullscreen windows |
| `debug.dxr.satellite_miniwindow_scale` | `:881` **and** `:1211` | float `(0.05, 1.0]` | `0.67` | 4 | The per-device OEM mini-window leash factor the P1 hybrid-bounds tell selects once it has decided a window *is* container-scaled. `0.67` is field-measured on the reference tablet. **Parsed independently at two sites** (client scale, occluder-rect correction), each with its own `0.67f` default — collapse when next touched |
| `debug.dxr.satellite_opaque` | `:708` | `1` = opaque | off (pre-multiplied alpha) | 4 | Forces `VK_COMPOSITE_ALPHA_OPAQUE_BIT` on the overlay swapchain. Diagnostic: the overlay is normally pre-multiplied so everything outside the woven rect is transparent and the desktop shows through |
| `debug.dxr.satellite_shift_x` / `_y` | `:1447` / `:1451` | signed integer pixels | `0` | 4 | Phase meter. Nudges the blit destination by whole pixels. A left/right-asymmetric crosstalk that a ±1–3 px x-nudge cures **is** a sub-lens-pitch displacement, and the curing value measures it directly |
| `debug.dxr.weave_present_feedback` | `comp_multi_weave_android.c` (`weave_present_feedback_enabled`) | `0` = ignore; anything else (incl. unset) = on; read once per process | **on** (kill switch) | 3 | `XR_DXR_weave` v21. `0` ignores the present feedback a present-owner chains on its submits (`XrWeaveSubmitPresentFeedbackDXR`), so the engine never publishes a measured weave-to-scanout horizon and the display processor predicts the viewer's eyes across its own default, as before v21. Not a satellite property; listed here because it is read in the same file. A/B control for the #206 horizon on the browser route |
| `debug.dxr.weave_pf_grid` | `comp_multi_weave_android.c` (`weave_pf_grid_enabled`) | `0` = off; anything else (incl. unset) = on; read per weave, each change logged | **on** | 3 | #2896. What the present-feedback horizon is: on = the vsync each weave is predicted to hit, on a grid learned from the caller's reported present times (period from the present spacings, deadline offset = the middle of the feasible range over 32 frames), falling back to the median of the last 9 residuals until that grid exists; `0` = the median for every weave, the v21 rule before #2896. Since #3034 this applies only to weaves `debug.dxr.weave_pf_queue` does not decide; set both to `0` for the median on every weave. Live A/B within one sitting; only matters while `debug.dxr.weave_present_feedback` is on |
| `debug.dxr.weave_pf_queue` | `comp_multi_weave_android.c` (`weave_pf_queue_enabled`) | `0` = off; anything else (incl. unset) = on; read per weave, each change logged | **on** | 3 | Publishes the queue-aware target: the vsync each weave is predicted to hit counting the frames woven before it and not yet on screen, replayed from the newest reported frame. Falls back to what `debug.dxr.weave_pf_grid` selects. All predictors are scored on every weave whatever this says (`weave predictors over 5 s`), so `0` is needed only to look at the result without it |
| `debug.dxr.weave_pf_trace` | `comp_multi_weave_android.c` (`weave_pf_trace_enabled`) | `1` = on; anything else (incl. unset) = off; read per weave, each change logged | off | 4 | Diagnostic: one INFO line per 32 weaves with every weave start, what each predictor stated and the actual landing. Replay with `scripts/weave_pf_replay.sh` |
| `debug.dxr.weave_idle_release_ms` | `compositor/multi/comp_multi_system.c:5901` | integer ms; `0` disables | `2000` | 3 | #1278. How long a weaving client may be idle before the runtime releases its lens vote (the OEM backlight service logs `Disable`) **and** clears the satellite overlay, so a stopped client's last woven frame is not left painted over whoever now owns the panel (`91f071770`). Re-read every ~256 ticks |
| `debug.dxr.transparent` | `auxiliary/android/android_custom_surface.cpp:40`; also `compositor/multi/comp_multi_compositor.c:94`, `compositor/main/comp_target_swapchain.c:61`, `MonadoView.java` | `1` = translucent | off | 4 | Makes a runtime-created Android surface `PixelFormat.TRANSLUCENT`. Predates the satellite (#558 overlay mode) but applies to the satellite overlay too |
| `debug.dxr.miniwindow_1to1` | `MonadoView.java` (`isMiniWindow1to1Enabled`) | `0`/`false`/`no` = off; anything else (incl. unset) = on | **on** | 3 | #1367 S9. In an OEM "window reply" mini-window the hosted view re-sizes its surface buffer to `round(logical x container_scale)` and publishes the PHYSICAL rect, so SurfaceFlinger's `buffer->layer` scale times the task leash composes to identity and the vendor's strict 1:1 weave survives. The scale comes from the OEM `getDefaultWindowParamByTaskForNormalWr` test-API, or from the raw-vs-local ratio of a real touch. Set `0` to A/B against the honest 2D fallback (`CONTAINER_SCALED ... presenting 2D`). **Read once per process and cached** — the A/B needs an app relaunch, like `debug.dxr.weave_satellite`. Flipping it live re-sizes the surface underneath an in-flight weave and the vendor's `leia_cnsdk_weave` then hangs forever in `vkWaitForFences` (measured, NP02J) |

**Not a property, and the single most important thing to set before any satellite
run:** `settings put global maximum_obscuring_opacity_for_touch 1.0`. Android's
anti-tapjacking clamp composites an overlay window at **α ≤ 0.80** (measured
`alpha: 204` in the HWC layer list), blending 20 % of the under-content through
the weave as per-eye crosstalk. Screenshots cannot see it — it is HWC-level
blending. The shipping fix is a trusted-overlay or per-package exemption, filed
as `docs/specs/vendor/oem-android-platform-requirements.md` §R6.

#### Android vk_native grid late-weave properties (#2629) — sysprop-only

Read once per process in `compositor/vk_native/comp_vk_native_target.cpp`, and inert
whenever late weave is off (`DXR_LATE_WEAVE` / `debug.dxr.late_weave` = 0). Exception:
`debug.dxr.vk_scanout_forecast` is read per weave and does not depend on late weave.

| Property | Read site | Grammar | Default | Tier | What it does |
|---|---|---|---|---|---|
| `debug.dxr.queue_drain` | `comp_vk_native_target.cpp` (`dxr_queue_drain_enabled`) | `0` = off; anything else (incl. unset) = on | **on** | 4 | Kill switch for the grid tier's FIFO queue drain (`util/comp_queue_drain.h`): skip one vblank when the present queue is provably deep (a slower refresh period, the #206 residual above the learned floor, or acquire blocking), verify the residual fell, raise the floor to it and back off when it did not. The floor is also learned passively (the lowest level the residual has held, per refresh period), so a one-frame backlog under the absolute 2.5-period threshold is drained too. `0` logs `#2629: queue drain OFF` once. Diagnostic / rollback only |
| `debug.dxr.grid_rate_cap` | `comp_vk_native_target.cpp` (`dxr_grid_rate_cap_enabled`) | `0` = off; anything else (incl. unset) = on | **on** | 4 | One frame per vblank in the grid tier (`util/comp_grid_rate_cap.h`): the vblank each present will be shown at is booked from where it returned; a weave takes the usual aim when the next vblank is reachable and is pushed past the booked vblank only when it would land on it; a late weave sleeps toward the vblank after (AIM) or, once a measured probe shows it raises the weave rate, starts at once (THROUGHPUT, `util/comp_grid_pace_mode.h`). With the cap on, the weave budget is the p90 of the last 32 weave costs, and a blocking acquire (and a repaint's host wait on the acquired image) is kept out of it. `0` restores the old pacing exactly (sleep only while the next vblank is further than the budget; budget includes the acquire), logged once as `#2629: grid rate cap OFF`. `debug.dxr.queue_drain 0` + `debug.dxr.grid_rate_cap 0` pace like v2.66.15; only the reported #206 residual differs (post-acquire start, unconditional) |
| `debug.dxr.glue_pump` | `auxiliary/android/android_glue_pump.c` (`android_glue_pump_enabled`) | `0` = off; anything else (incl. unset) = on | **on** | 4 | Kill switch for servicing the app's `native_app_glue` command queue while `xrCreateSession` waits for the hosted surface (#2087). Without it, an activity pause/resume that lands during that wait (the first launch after the runtime process starts cold, a dialog, the lockscreen) blocks the UI thread inside the glue, the posted view add never runs and the session fails after 5 s. `0` restores the single blocking wait and logs `glue pump (#2087): DISABLED` once. Diagnostic / rollback only |
| `debug.dxr.vk_min_images` | `comp_vk_native_target.cpp` (`dxr_vk_min_images_enabled`) | `1` = on; anything else off | off | 4 | A/B knob: the target swapchain requests `minImageCount` instead of `minImageCount + 1` — one fewer FIFO slot to fill. Off because the `+1` is acquire throughput and its cost on a GPU-bound app is unmeasured. The choice is in the `#2068: VK native swapchain — N images …, requested …` line |
| `debug.dxr.vk_scanout_forecast` | `comp_vk_native_target.cpp` (`dxr_vk_scanout_forecast_enabled`) | `0` = off; anything else (incl. unset) = on; read per weave, each change logged | **on** | 3 | #3197. The scan-out time given to the display processor for each weave: on = the refresh this weave is predicted to hit, from the queue-aware present-feedback predictor (`util/comp_weave_present_feedback.h`) fed with the `VK_GOOGLE_display_timing` records; `0` = the last measured weave-to-scan-out time for every weave, which is also the fallback while there is no forecast. Applies with late weave off too. Both rules are scored on the same weaves whatever this says (`#3197: weave scan-out over 5 s`, INFO) |

### Input (ADR-034 / ADR-054) — runtime policy, registry / file gates, not env vars

Class gates the **runtime** reads about the input class (never a component
setting, never `getenv`): `displayxr-cli input …` surfaces both.

| Var | Read site | Mechanism | Default | Proc | Tier | What it does |
|---|---|---|---|---|---|---|
| `InputProviders\Policy\EmulatedControllers` (POSIX: the per-user `emulated_controllers` file) | `targets/common/target_input_plugin_loader.c` (`target_input_plugin_get_emulated_controllers`, the shared loader's `target_component_read_policy_dword`); consumed by `target_builder_qwerty_input.c` at system build and by `target_input_plugin_reread_policy` live | registry DWORD, HKCU over HKLM 64-bit under `InputProviders\Policy\Lock`; POSIX first-byte file | absent = 1 | Both | 2 | ADR-054 N7 (#2143): `0` withholds the qwerty emulated controller **pair** — no qwerty left/right device, no hand-role floor, the hands sit at -1 (`XR_NULL_PATH`) whenever no provider holds them; the qwerty head (look-around) stays. Live in the service as a withdrawal / re-admission of a pair that exists (the policy watch covers the root); a pair not created at start, or a box with no provider resident, applies at the next start. Orthogonal to `Input\ForceQwerty` (skip the providers); both = no hand devices, one WARN. `displayxr-cli input emulated on\|off [--machine]`; `input list` / `selftest --json` → `emulated_controllers: {value, source}`. The CTS prep (`run_cts.ps1`) asserts it is absent or 1 and never writes it. A Dashboard toggle is N3e's (`ComponentSection`) |

Runtime-policy **settings** of the input class (persisted, managed in `u_setting.c`; the
environment still wins):

| Var | Read site | Mechanism | Default | Proc | Tier | What it does |
|---|---|---|---|---|---|---|
| `DXR_VIEW_RIG_FOLLOW_NAV` | `state_trackers/oxr/oxr_session.c` (`session_view_rig_follow`, in-process) and `ipc/server/ipc_server_handler.c` (`ipc_view_rig_follow`, the service for IPC clients) | `DEBUG_GET_ONCE_BOOL` (settings chain, managed) | **on** (kill switch) | App + Svc | 1 | ADR-034 Amendment 9 (XR_DXR_view_rig spec 6): an app that chains `XrViewRigFollowDXR` with the NAVIGATION bit next to its view-rig descriptor has the rig's travel (fly camera or navigating input provider) composed onto its declared pose. `0` ignores the bit (one WARN per process); the bit does nothing unless an app sets it. For IPC clients only the service's value counts. `displayxr-cli perf set DXR_VIEW_RIG_FOLLOW_NAV 0` |
| `DXR_VIEWER_PREDICT_FIT` | `targets/common/target_viewer_tracking.c` (`sample_ring`: the app in-process, the service for IPC clients) | `DEBUG_GET_ONCE_BOOL` (settings chain, managed) | **on** (kill switch) | App + Svc | 1 | A viewer-tracking provider's eyes past its newest sample are predicted from a line fitted over a short window of samples (`u_eye_history_get_fit`). `0` restores the velocity of the newest two samples (one WARN per process). It never touches a display processor's own eyes. For IPC clients only the service's value counts. `displayxr-cli perf set DXR_VIEWER_PREDICT_FIT 0` |

### Diagnostics / observers

| Var | Read site | Mechanism | Default | Proc | Tier | What it does |
|---|---|---|---|---|---|---|
| `DXR_FRAME_STAGE_TIMING` | `compositor/vk_native/comp_vk_native_compositor.c:148` | `DEBUG_GET_ONCE_BOOL` | off | App | 3 | Per-stage CPU timing of the windowed commit; `composite=` is the GPU wait |
| `DXR_FRAME_WITNESS` | `compositor/util/comp_frame_witness.h:62` | `getenv`, atomic cached | 0 (secs) | App | 3 | Windowed count of app weaves vs. repaints vs. presents vs. 3D weaves |
| `DXR_WEAVE_LATENCY_CSV` | `compositor/util/comp_weave_latency_win.h:82`; `vk_native/comp_vk_native_target.cpp:1860, 1878` | `getenv` | unset | App | 3 | Filename prefix for latency CSV output |
| `DXR_DP_FORWARD_HORIZON_TRACE` | `compositor/util/comp_weave_latency_win.h` (`note_horizon`, called from `predict_weave_to_scanout_ns` on the split + d3d11 + d3d12 weave paths) | `getenv`, cached | off | App | 3 | #206 horizon-jitter probe: one throttled WARN per ~5 s with min/mean/max of the forward horizon, its spread in refresh periods, the count of vblank-boundary flips (consecutive-weave deltas ≥ half a period), and (#1432) the closed loop — resolved weaves, wrong-slot calls (|predicted − realised| ≥ half a period) and mean |error|. Pure observer — changes nothing but logging |
| `DXR_WEAVE_GPU_TIMING` | `compositor/d3d11_service/comp_d3d11_service.cpp` (`weave_gpu_timing_enabled`); also read by the Leia plug-in's D3D11 DP (`leia_dp_timing_enabled`, alias `DXR_LEIA_DP_WEAVE_TIMING`) | `getenv`, `static` cached | off | Svc | 3 | Per-stage cost of the XR_DXR_weave present-owner path (`comp_d3d11_service_weave_submit`): one WARN `weave timing [...]` line per client per 5 s with GPU avg/max for the #1058 output clear, the v6 crop copy / batch SBS clear+blit, the DP weave (`set_overlay_2d` + `process_atlas`), the post-weave overlay fallback blit and the epilogue; CPU avg/max for the `render_mutex` + `immediate_ctx_mutex` waits, the input and overlay keyed-mutex acquires and the whole synchronous submit; and accepted/refused submits by path and by 2D-overlay route (DP / fallback / none / unchanged). Non-blocking timestamp queries, read frames late. The plug-in adds its own `Leia D3D11 DP timing` line (SR weave vs alpha gate GPU time, 2D-layer compose + strength). Set it in the **service's** environment. Pure observer |
| `DXR_WEAVE_MASK_LOG` | `compositor/d3d11_service/comp_d3d11_service.cpp` (`svc_weave_mask_log_enabled`; the line is built by the pure `comp_weave_mask_log.h`) | `getenv`, `static` cached | off | Svc | 4 | ADR-067 R4, with `DXR_WEAVE_MULTI_WINDOW`: what the one mask per screen holds, for a test driver that cannot read a display processor's mask. One WARN line `[weave_mask] seq=N screen=x,y,w,h cell=P 3d=x,y,w,h@0xWINDOW;... flat=x,y,w,h;... writer=0xWINDOW` when the published mask's content or its writer changes: the 3D cells as rects in desktop pixels, each with the OS window whose client area it lies in (`@none` = in no woven window's; a woven window with no rect has no 3D cell), the cells that are not 3D inside the 3D cells' bounding box, and the window whose display processor holds the mask (`none` = no display processor holds it). Read from the mask's bytes as uploaded, not from what the windows declared; edges are multiples of `cell`. At most four lines per second (a drag), and the last state is always written. Pure observer |
| `DXR_WEAVE_TRACKING_LOG` | `compositor/d3d11_service/comp_d3d11_service.cpp` (`svc_weave_tracking_log_enabled`; the decision is the pure `comp_weave_window_tracking_*` in `comp_weave_windows.h`) | `getenv`, `static` cached | off | Svc | 4 | ADR-067, with `DXR_WEAVE_MULTI_WINDOW`: every window object's display processor is asked to keep following the viewer while the window is woven (`set_keep_tracking`), whichever window writes the screen's mask, and the request is taken back after `DXR_WEAVE_IDLE_MS` without a woven submit or when the window or its display processor goes. One WARN line `[weave_tracking] window=0x<hwnd> tracking=on\|off reason=<woven \| share \| woven+share \| not_woven \| display_processor_released \| window_destroyed> valid=0\|1 tracked=0\|1 eyes=N` is written whenever the request or its reason changes, with what that window's own display processor answered to the eye read. `=1` also writes the line when that eye state changes (at most four per second and window), so a test can prove a tracked viewer for each window. The runtime cannot tell a simulated viewer from a real one: the display-processor interface does not say |
| `DXR_WEAVE_PROBE` | `compositor/d3d11/comp_d3d11_compositor.cpp:2383` | `getenv`, cached | off | App | 4 | One-shot dump of the back buffer as the DP left it, pre-composite |
| `DXR_WEAVE_TAP` | `compositor/d3d12/comp_d3d12_compositor.cpp:4122` | `getenv`, cached | 0 | App | 4 | #727 dual-tap PNG dump around the composite. GPU flush + readback; costly |
| `DXR_PHASE_DEBUG` | `compositor/d3d12/comp_d3d12_compositor.cpp:767` | `getenv`, magic static | off | App | 4 | #740 corner-vs-centre phase seed dump |
| `DXR_XBRIDGE_DIAG` | `d3d11/comp_d3d11_compositor.cpp:4264`; `d3d11/comp_d3d11_outcomp.cpp:395`; `d3d12/comp_d3d12_outcomp.cpp:540` | `getenv` per site | off | App | 4 | #918 split diagnostics (e.g. weave-scratch grow events) |
| `DXR_SPLIT_CONTENT_PROBE` | `compositor/xbridge/comp_xbridge.cpp:1994` | `getenv`, per-session | off | App | 4 | #1178 content probe on the split ingress path |
| `DXR_SPLIT_COVER_DIAG` | `compositor/d3d11_service/comp_d3d11_service.cpp:10802` | `getenv`, cached | 0 (1=observe, 2=+sentinel) | Svc | 4 | Split-cover (post-black-frame) diagnostic mode |
| `DXR_SPLIT_COVER_DUMP` | `compositor/d3d11_service/comp_d3d11_service.cpp:12725` | `getenv`, one-shot | unset | Svc | 4 | One-shot dump of back buffer + source atlas on the first black frame |
| `DXR_ATLAS_CAPTURE_RAW_ALPHA` | `auxiliary/util/u_image_capture.h` (`u_image_capture_raw_alpha()`), gating the capture in every backend | `debug_get_once` | opaque | App / Service | 4 | keep the atlas's TRUE alpha in a PNG capture (default stamps 255, #425) — the only way to test compose-under / opaque-cover alpha |
| `DXR_ATLAS_FORMAT` | `compositor/vk_native/comp_vk_native_renderer.c` (`atlas_format_from_env`), `compositor/d3d11/comp_d3d11_renderer.cpp` (`renderer_atlas_format`) | `debug_get_once` (VK) / cached `getenv` (D3D11) | unset (8-bit) | App | 4 | EXPERIMENTAL 10-bit path to the panel: `rgb10a2` or `rgba16f` makes the in-process atlas that deep and tells the DP its real format. Pair with an 8-bit or 10-bit present. The D3D11 #918 split carries the deep atlas across adapters (`rgba16f` doubles the bridge's bandwidth); vk_native's split retires cold; the zone compose target stays 8-bit |
| `DXR_ATLAS_ENCODING` | `compositor/d3d11/comp_d3d11_compositor.cpp` (`d3d11_maybe_encode_atlas_pq`), `compositor/vk_native/comp_vk_native_compositor.c` (`vk_maybe_encode_atlas_pq`, `vk_split_encode_atlas_pq`) | cached `getenv` | unset (sRGB-encoded atlas) | App | 4 | EXPERIMENTAL HDR10 weave (#2273): `pq` re-encodes the composed D3D11 atlas as SMPTE ST 2084 PQ (1.0 = 203 cd/m²) and declares `XRT_ATLAS_ENCODING_PQ`, only when the DP accepts it through the appended `accepts_atlas_encoding` slot; needs `DXR_ATLAS_FORMAT=rgb10a2`. Otherwise one WARN and the atlas is left as it was. Vulkan too (#2340): vk_native encodes its `A2B10G10R10` atlas the same way, asking the split's D3D11 DP (weave-on-scanout split) or the Vulkan DP's appended `accepts_atlas_encoding` slot (no split) |
| `DXR_CAPTURE_KEEP_ALPHA` | `compositor/d3d12/comp_d3d12_compositor.cpp` (`d3d12_capture_keep_alpha()`) | `getenv`, uncached | opaque | App | 4 | #672 older D3D12-only alias of `DXR_ATLAS_CAPTURE_RAW_ALPHA` |
| `DXR_QTRACE` | `drivers/qwerty/qwerty_device.c:36`; `drivers/qwerty/qwerty_win32.c:33`; `state_trackers/oxr/oxr_space.c:36` | `DEBUG_GET_ONCE_BOOL` ×3 | off | Both / App | 4 | Qwerty device + space tracing |
| `DXR_KEY_DEBUG` | `ipc/server/ipc_server_macos_appkit.m:215` | `getenv`, cached | off | Svc | 4 | macOS AppKit key-forwarding diagnostic |
| `DXR_VK_ATLAS_ENCODING` | `compositor/vk_native/comp_vk_native_compositor.c` (`dxr_vk_atlas_encoding_override`) | `getenv`, `static` cached | unset (⟹ the compositor's own answer, `ENCODED`) | App | 4 | #1484 / ADR-021. `off` stops the VK weave sites calling base slot 14 `set_atlas_encoding` at all, restoring the pre-#1484 behaviour (the DP then assumes ENCODED); `encoded` / `linear` force the declared value for a one-binary A/B against a DP that has a conversion knob (Leia Linux drives `srWeaverSetShaderSRGBConversion` off it). **Diagnostic-only and must never become a user setting** — vk_native never linearizes, so the only thing this knob can do is make a true declaration false, i.e. ask the weaver to encode already-encoded bytes (the washed-out result) |
| `DXR_VK_SWAPCHAIN_TRUE_FORMAT` | `compositor/vk_native/comp_vk_native_swapchain.c` (`vk_swapchain_true_format_enabled`) | `getenv`, `static` cached | on (⟹ the app's `VkImage` really is the `*_SRGB` format it asked for) | App | 4 | #1559 kill switch. The runtime must READ an sRGB swapchain as UNORM (a compose `vkCmdBlitImage` converts in the image's format, and the atlas is UNORM/`ENCODED`, Model A) — but it used to get that by handing the app the UNORM sibling, which deviates from `XR_KHR_vulkan_enable[2]` and the CTS conformance layer flags on every sRGB swapchain. Default-on creates the image in the requested format (`MUTABLE_FORMAT` + a `{_SRGB, UNORM}` format list) and the compositor reads it through a UNORM view — see `DXR_VK_SRGB_MUTABLE_VIEW` (zero-copy stays off for those swapchains). `0` restores the substitution for a one-binary A/B. **Diagnostic-only** — the encoding declared to the DP is `ENCODED` either way; only the format the app sees differs. Env-only (no Android property) |
| `DXR_VK_SRGB_MUTABLE_VIEW` (Android: `debug.dxr.vk_srgb_mutable_view`) | `compositor/vk_native/comp_vk_native_swapchain.c` (`comp_vk_native_srgb_mutable_view_enabled`), consumed by `comp_vk_native_renderer.c` (`raw_view_frame_wanted` / `draw_raw_view_pass`) | `getenv`, then (Android) `__system_property_get`; `static` cached; env wins when non-empty | on | App | 4 | #1935 kill switch for how the compose FAST PATH reads a truthful-sRGB swapchain (only meaningful while `DXR_VK_SWAPCHAIN_TRUE_FORMAT` is on). Default-on: one REPLACE draw per view straight into the atlas, sampling the swapchain's UNORM mutable-format view — the stored ENCODED bytes, no decode, no copy, no scratch image. `0` restores #1559's per-frame raw `vkCmdCopyImage` into a UNORM scratch + `vkCmdBlitImage`, which on Adreno was the whole frame (NP02J mediaplayer xrEndFrame 52–54 ms of 53 ms). Atlas bytes are identical either way (verified pixel-for-pixel on MoltenVK). **Diagnostic / rollback only** |
| `DXR_VK_ZONES_COPY_TO_DRAW` (Android: `debug.dxr.vk_zones_copy_to_draw`) | `compositor/vk_native/comp_vk_native_swapchain.c` (`comp_vk_native_zones_copy_to_draw_enabled`), consumed by `comp_vk_native_renderer.c` (`zones_handoff_draw`, the compose target's `_SRGB`/UNORM views + render-pass `finalLayout`), `comp_vk_native_compositor.c` (`vk_composite_local_2d` weave snapshot) and `comp_vk_native_target.cpp` (WSI swapchain `SAMPLED` usage) | `getenv`, then (Android) `__system_property_get`; `static` cached; env wins when non-empty; logged once at compositor create | on | App | 4 | Kill switch for the two per-frame `vkCmdCopyImage`s on the display-zones + Local2D path, which on Adreno allocate and zero driver memory inside the call and capped the avatar demo at ~35 fps (phone) / ~32 (NP02J). Default-on: (1) the zones compose pass hands its private target to the atlas with one REPLACE draw sampling the target's UNORM view (NEAREST, 1:1 — the same ENCODED bytes, no decode); (2) the post-weave Local2D composite snapshots the woven target into `weave_scratch` with a 1:1 point-sampled draw over the same #862 clip rects (needs `SAMPLED` on the target images: added to the WSI swapchain when the surface supports it, always present on the DComp ring). `0` restores both copies and drops the extra usage bits. Atlas bytes are identical either way (verified on MoltenVK); the snapshot draw additionally keeps R/B intact on an `R8G8B8A8` target where the raw copy into the `B8G8R8A8` scratch swapped them in the weave term. **Diagnostic / rollback only** |
| `DXR_VIEWS_CHANGE_EVENT` | `state_trackers/oxr/oxr_session_frame_end.c` (`DEBUG_GET_ONCE_BOOL_OPTION`, one TU) | `DEBUG_GET_ONCE_BOOL` | on | App | 1 | #1488 kill switch. `0` never emits `XrEventDataViewConfigurationViewsChangedEXT`. `XR_EXT_view_configuration_views_change` stays advertised and enableable; an app that enables it simply never gets a doorbell, which the spec explicitly permits (`may:` ignore). Live enumerate values are unaffected — that is the other switch |
| `DXR_VIEWS_CHANGE_LIVE` | `state_trackers/oxr/oxr_system.c` (`DEBUG_GET_ONCE_BOOL_OPTION`, one TU; `oxr_session_frame_end.c` reads it through `oxr_system_views_change_live_enabled()`) | `DEBUG_GET_ONCE_BOOL` | on | App | 1 | #1488 kill switch. `0` makes `xrEnumerateViewConfigurationViews` always answer from the frozen `xrCreateInstance`-time snapshot, i.e. exactly the pre-#1488 behaviour, regardless of enablement — **and suppresses the doorbell too**, because a notification for a value that cannot move is the reallocation hazard the design exists to prevent. Both vars `0` ⇒ behaviour bit-identical to pre-#1488 with no rebuild and no reinstall |

### Lifecycle

| Var | Read site | Mechanism | Default | Proc | Tier | What it does |
|---|---|---|---|---|---|---|
| `DXR_EVICT_IDLE_MS` | `compositor/d3d11_service/comp_d3d11_service.cpp:13554` | `getenv`, `static` cached | 0 | Svc | 2 | Grace before an idle client slot is evicted; stretches to 4× a capped client's own cadence |
| `DXR_EVICT_ENDED_MS` | `compositor/d3d11_service/comp_d3d11_service.cpp:13505` | `getenv`, `static` cached | 2000 | Svc | 2 | Grace before an ended-session slot is evicted (0 disables) |
| `DXR_DP_GRAVEYARD_MS` | `compositor/d3d11_service/comp_d3d11_service.cpp:10086` | `getenv`, `static` cached | 2000 | Svc | 2 | How long a torn-down DP is kept alive to outlive an in-flight swap |
| `DXR_IDLE_QUIESCE_MS` | `compositor/d3d11_service/comp_d3d11_service.cpp:10136` | `getenv`, `static` cached | 5000 | Svc | 2 | #1319 grace after the last client leaves before the panel DP is released (freeing the vendor SR context and the tracking camera) and the render thread parks; 0 disables |
| `DXR_WEAVE_MULTI_WINDOW` | `ipc/server/ipc_server_handler.c` (`weave_window_check`) | `DEBUG_GET_ONCE_BOOL` | **off** (kill switch, bring-up) | Svc | 4 | ADR-067, XR_DXR_weave v27: several weave windows per session. Off: `xrCreateWeaveWindowDXR` answers `XR_ERROR_FEATURE_UNSUPPORTED` and a caller keeps its one window. A session that makes no window object never reads it |
| `DXR_WEAVE_MASK_DIV` | `compositor/multi/comp_multi_weave_linux.c` (`weave_mask_report`) | `DEBUG_GET_ONCE_NUM` | 4 | Svc | 4 | ADR-067 §6.3 on desktop Linux: the cell size, in panel pixels, of the screen's 3D-area mask that the window objects of all present-owners are united into and that one display processor per screen is given (`publish_local_zone_mask`). 1 = one byte per pixel (exact); larger = a smaller image, rounded so that a partly 3D cell stays 3D. Clamped to 1..64. Not tuning: a diagnostic for a display processor that reads the mask per pixel |
| `DXR_WEAVE_WINDOW_ASYNC_DP` | `compositor/multi/comp_multi_weave_linux.c` (`weave_window_bringup_start`) | `DEBUG_GET_ONCE_BOOL` | **on** | Svc | 4 | ADR-067 on desktop Linux: a window object's engine (above all its display processor, 0.1 to 0.2 s with a vendor weaver) is brought up by a thread started at the window's first submit that could be woven (never at `xrCreateWeaveWindowDXR`: a window that is only located for gets no display processor), and its submits are answered `FLAT_NOT_READY` until it is handed over, so opening a window does not hold the frames of the client's other windows. `=0`: brought up inside that first submit on the client's connection thread, as the implicit window's always is (no `FLAT_NOT_READY`). A/B control for a display processor that misbehaves when created on another thread than it weaves on; not tuning |
| `DXR_TEST_WEAVE_WINDOW_BRINGUP_MS` | `compositor/multi/comp_multi_weave_linux.c` (`weave_window_bringup_thread`) | `getenv`, per bring-up | off | Svc | 4 | Test hook for the above: holds a window object's bring-up thread N ms (1..10000), so `FLAT_NOT_READY` and a window destroyed during its bring-up can be exercised with sim-display, whose display processor is created in about a millisecond. Diagnostics only |
| `DXR_WEAVE_IDLE_MS` | `compositor/d3d11_service/comp_d3d11_service.cpp` (`dxr_weave_idle_ns`, consumed by `pipeline_weave_idle_release_if_due`) | `getenv`, `static` cached | 5000 | Svc | 2 | #2582 grace before a connected weave present-owner (the DisplayXR Browser) that has stopped submitting has its display processors released, so the tracking camera turns off between 3D pages; the next submit rebuilds them. 0 disables this release only (the #1319 no-client release keeps `DXR_IDLE_QUIESCE_MS`) |
| `DXR_WEAVE_REFUSE_DEAD_WINDOW` | `compositor/d3d11_service/comp_d3d11_service.cpp` (`svc_weave_refuse_dead_window`, consumed by `svc_weave_bound_window_dead`) | `getenv`, `static` cached | 1 | Svc | 2 | browser-pvt#378: refuse a weave present-owner's submits and sticky flat latches once its bound window has died, so a client that never rebinds reconnects and re-resolves its window. 0 keeps accepting them (pre-#378 behaviour); the once-per-binding WARN is logged either way |
| `DXR_REARM_2D_GRACE_MS` | `compositor/d3d11_service/comp_d3d11_service.cpp` (`dxr_rearm_2d_grace_ns`, consumed by `pipeline_rearm_focus_wish` / `pipeline_apply_deferred_rearm`) | `getenv`, `static` cached | 750 | Svc | 2 | #939 how long a REPLAYED hardware-2D wish is held back when a slot regains the panel, so a client that re-asks (the browser, ~300 ms after its tab is uncovered) wins and the SR lens does not round-trip 3D→2D→3D on every focus trade; at the deadline the slot's then-current wish is applied. 0 = replay immediately (pre-#939) |
| `DXR_DEVICE_REMOVED_EXIT_MS` | `compositor/d3d11_service/comp_d3d11_service.cpp:10279` | `getenv`, `static` cached | 2000 | Svc | 2 | Delay before the service exits on an unrecoverable `DEVICE_REMOVED` |
| `DXR_HEALTH_MS` | `ipc/server/ipc_server_process.c:82` | `DEBUG_GET_ONCE_NUM` | 10000 | Svc | 2 | #951 `[HEALTH]` telemetry cadence; 0 disables |
| `DXR_MAX_CLIENTS` | `ipc/server/ipc_server_process.c:87` | `DEBUG_GET_ONCE_NUM`, consumed `:541-551` | 0 = auto | Svc | 1 | #959 admitted-client cap. Read once at service start |
| `DXR_STEREO_CAMERA` | `ipc/server/ipc_server_stereo_camera.c` (`DEBUG_GET_ONCE_BOOL_OPTION`, read at camera-manager create) | on | Svc | 1 | ADR-043 admin/dev kill switch: `0` = the service enumerates zero stereo cameras (indistinguishable from "none", on purpose) and every start returns `XR_ERROR_STEREO_CAMERA_DISABLED_DXR`. The user-facing twin shipped in R3: the tray / menu-bar "Share the 3D camera with apps" toggle, persisted in the consent store — a privacy control, not a performance lever |
| `DXR_STEREO_CAMERA_D3D11` | `ipc/server/ipc_server_stereo_camera.c` (`DEBUG_GET_ONCE_BOOL_OPTION`, settings chain, managed; read once at camera-manager create) | off | Svc | 1 | `XR_DXR_stereo_camera` spec v10: `1` = a camera advertises `XR_STEREO_CAMERA_TRANSPORT_D3D11_TEXTURE_BIT_DXR` and a `D3D11_TEXTURE` stream gets its frames in shared D3D11 textures on the client's adapter. Off = such a stream starts on shared memory with `fallbackReason` DISABLED (never a start failure). Windows only. Managed, so `displayxr-cli perf set DXR_STEREO_CAMERA_D3D11 1` (or HKLM) persists it for the service |
| `DXR_STEREO_CAMERA_GPU_BUFFERS` | `ipc/server/ipc_server_stereo_camera.c` (`gpu_kill_switch_on`, `getenv`, else the Android property `debug.dxr.scam_gpu_buffers`; the environment wins; read once at camera-manager create) | off | Svc | 1 | `XR_DXR_stereo_camera` spec v9 §5.10 stage 1 kill switch: `1` = a camera whose plug-in can pass its own frames through as hardware buffers advertises `XR_STEREO_CAMERA_TRANSPORT_AHARDWAREBUFFER_BIT_DXR`, and an `AHARDWAREBUFFER` stream gets them (zero copy). Off = every such stream starts on shared memory with `fallbackReason` DISABLED (never a start failure). Android only; a rollout gate, not a setting |
| `DXR_STEREO_CAMERA_VK_REMAP` | `ipc/server/ipc_server_stereo_camera.c` (`debug_get_bool_option`, read each time a camera source opens) | on (Android) | Svc | 1 | The service rectifies the NV12 frames of RECTIFIED streams in a Vulkan compute pass on its own low-priority device instead of on the CPU; the output is bit-identical. `0` = kill switch, back to the CPU. Needs grid maps (the arm64 default). Any failure falls back to the CPU until the camera reopens. Android only (`debug.xrt.DXR_STEREO_CAMERA_VK_REMAP`) |
| `DXR_STEREO_CAMERA_UVC` | `auxiliary/util/u_stereo_uvc.c` (`u_stereo_uvc_config_load`, `getenv` at camera-manager create) | unset (= on when configured) | Svc | 1 | ADR-043 Amendment 4: `0` = the service's vendor-neutral UVC side-by-side stereo webcam source claims nothing, whatever `stereo-cameras.json` says. The source is opt-in per device by that file; this is the admin/dev override |
| `DXR_STEREO_CAMERA_UVC_CONFIG` | `auxiliary/util/u_stereo_uvc.c` (`u_stereo_uvc_config_path`, `getenv`) | `%LOCALAPPDATA%\DisplayXR\stereo-cameras.json` / `$XDG_CONFIG_HOME/displayxr/stereo-cameras.json` | Svc | 1 | ADR-043 Amendment 4: path of the UVC stereo webcam config the service reads at start (the per-user file is the normal channel; the service reads ITS OWN environment, so this only helps a service launched with it) |
| `DXR_STEREO_CAMERA_UVC_DECODER` | `auxiliary/os/os_uvc_capture_mf.cpp`, `auxiliary/os/os_uvc_capture_v4l2.c` (`read_decoder_pref`, `getenv` per open) | `auto` | Svc | 1 | ADR-043 Amendment 4: MJPEG decode path of the UVC stereo webcam source — `auto` (hardware MJPEG decoder MFT on a GPU, else software, one WARN), `hardware` (never fall back: the open fails), `software`. Linux V4L2 decodes MJPEG on the CPU only (libturbojpeg, else built-in), so there `hardware` refuses MJPEG modes and `auto` = `software`. A diagnosis / A-B lever, not a setting |
| `DXR_STEREO_CAMERA_UVC_ADAPTER` | `auxiliary/os/os_uvc_capture_mf.cpp` (`choose_adapter`, `getenv` per open) | unset (= the capable adapter with the most dedicated memory) | Svc | 1 | ADR-043 Amendment 4: description substring of the adapter the hardware MJPEG decode runs on (e.g. `Intel` for the iGPU) |
| `DXR_DISPLAY_HOTPLUG` | `targets/common/target_display_hotplug.c` (`target_display_hotplug_enabled`, at system create) | `getenv` once per system | **on** in-process on macOS, Windows and desktop Linux (#2305); off on Android and in the Windows / desktop-Linux service, which re-probes on its own OS events | App | 1 | Opt-out (`0`) / force-on (`1`) for the in-process display-hotplug sweep (ADR-047 Amendment 8): a monitor or panel plugged, unplugged, moved or re-moded while the app runs re-resolves the per-screen claim registry, re-binds segment DPs, refreshes the `XR_DXR_display_info` panel rect and raises `XrEventDataDisplaysChangedDXR`. The session's own DP is never swapped |
| `DXR_DISPLAY_HOTPLUG_POLL_MS` | same file (`target_display_hotplug_start`) | `getenv` once per system | 500 | App | 4 | Period of the cheap topology-signature poll (Windows `EnumDisplayDevicesW`, Linux DRM connector state, the macOS / X11 monitor list — never an EDID read); `0` = no poll (macOS keeps its CoreGraphics notification). A change must hold for two polls before it triggers a sweep (cable-blink filter) |
| `DXR_SERVICE_EXIT_FAST` | `targets/service/main.c` (`DEBUG_GET_ONCE_BOOL_OPTION`, read once at the end of the POSIX `main()`) | on | Svc | 4 | #2515, desktop Linux only: after the orderly teardown the service flushes stdio and leaves with `_exit()`, so no `atexit` handler or shared-object destructor (a vendor plug-in's ELF destructor, run from `_dl_fini`) can crash or deadlock the exit and leave systemd holding the activated socket for a dead process. `0` = return from `main()` as before. A safety lever for diagnosis, not a setting |
| `DXR_CLI_IPC_TIMEOUT_MS` | `targets/cli/cli_ipc.c` (`DEBUG_GET_ONCE_NUM_OPTION`, applied to every CLI service connect) | 5000 | CLI | 4 | #2515, desktop Linux only: bound on the DIAG connect + IPC handshake (per socket call, `SO_SNDTIMEO`/`SO_RCVTIMEO`, cleared once the handshake succeeds). On expiry the CLI names the wedged service and the recovery (`systemctl --user restart displayxr.service`) instead of hanging. `0` = wait forever |
| `DXR_IPC_HANDSHAKE_TIMEOUT_MS` | `ipc/client/ipc_client_connection.c` (`DEBUG_GET_ONCE_NUM_OPTION`, read at the first connect unless the process set a bound through `ipc_client_connection_set_handshake_timeout_ms`) | 5000 | App | 4 | browser#205, Windows only: bound on each pipe read of the IPC connect handshake (setup_shm, describe_client; polled with `PeekNamedPipe`, cleared once the handshake succeeds). A service that accepted the pipe and never answers then fails `xrCreateInstance` with `XR_ERROR_RUNTIME_FAILURE` and one WARN naming the wedged service, instead of blocking it forever. Linux app clients stay unbounded (systemd's watchdog restarts a wedged service, #2515). `0` = wait forever. A safety lever, not a setting |
| `DXR_ULTRALEAP_SETTLE_MS` | `drivers/ultraleap/ultraleap_provider.cpp:1023` | `getenv` at provider init | `UL_SETTLE_DEFAULT_MS` | Both | 1 | How long to wait for a definitive Leap "attached" answer before role arbitration |

### Test / dev — never exposed

| Var | Read site | Default | Proc | Why not |
|---|---|---|---|---|
| `DXR_TEST_SPLIT_FAIL_STAGEA` | `compositor/xbridge/comp_split_gate.c:62` | off | App | Forces Stage A to fail |
| `DXR_TEST_HUB_PLANE_FAIL` | `d3d11/comp_d3d11_compositor.cpp` (`d3d11_hub_stage_planes`) | off | App | Under the D3D11 hub (the default since #2317 step 2), refuses the first frame that needs a plane so the `plane_unavailable` retire can be exercised (#2317 P2b) |
| `DXR_TEST_HUB_STAGE_A_FAIL` | `d3d12/comp_d3d12_compositor.cpp` (`d3d12_test_hub_stage_a_fail`, read in `d3d12_reroute_stage_a`) | off | App | Fails the d3d12 #1264 reroute's Stage A at its last step (after the hub and the deposit ring stood up, before the bridge is wired), so the fallback can be exercised: a HYBRID session (the reroute is the default there since #2375) falls back to the own-legs split with `hub placement: CHANGED hub=0 reason=hybrid_reroute_stage_a_failed` (a stand-up failure; an A1 policy refusal prints `hub=0 reason=<the hub's token>` instead); a same-adapter one keeps the stock path (#2317) |
| `DXR_HUB_GL_IMPORT` | `compositor/gl/comp_gl_deposit.cpp` (`comp_gl_deposit_create`) | unset (= `GL_EXT_memory_object_win32` + `GL_EXT_semaphore_win32` when the driver has both, else `WGL_NV_DX_interop2`) | App | On a GL session on the hub (the default; `DXR_HUB=0` takes GL off it): `interop` forces the `WGL_NV_DX_interop2` deposit import (the A/B control for the fallback path, `import_reason=forced_by_env`), `memory_object` forbids the fallback (a driver without the memory-object path then refuses with `gl_no_interop`). Placement-line oracle only (#2317 P3) |
| `DXR_TEST_FAKE_DP_REFUSE` | `d3d11/comp_d3d11_compositor.cpp:3684`; `d3d12/…:1136`; `vk_native/hub_d3d11/comp_hub_d3d11.cpp:269` | off | App | Forces a DP refusal on the scanout adapter |
| `DXR_TEST_FORCE_WEAVE_INGEST_DP` | `compositor/d3d11_service/comp_d3d11_service.cpp:4269` | 0 | Svc | Forces the #1172 weave-on-ingest arm |
| `DXR_TEST_FAKE_DEVICE_REMOVED` | `compositor/d3d11_service/comp_d3d11_service.cpp:3633` | 0 | Svc | Simulates device loss |
| `DXR_TEST_EXIT_ON_DISCONNECT` | `ipc/server/ipc_server_per_client_thread.c:19` | 0 | Svc | #950 fault injection |
| `DXR_ALLOW_DEV_PLUGIN_PATHS` | `targets/common/target_plugin_path_guard.c:91` (`GetEnvironmentVariableW`) | unset | Both | **Disables the #943 plug-in-path guard.** Env-only, permanently — see the carve-out above |
| `DXR_ALLOW_UNVERIFIED_CONTROLLER` | `ipc/server/ipc_server_handler.c:167` | off | Svc | Accepts an unverified `CONTROLLER` claim. "Never set on a production box" |
| `DXR_PLUGIN_EXCLUSIVE` | `targets/common/target_plugin_loader.c` (`plugin_exclusive_id` / `plugin_id_excluded`; applied in all three platforms' `discover_active_plugin` and in `collect_display_sources_platform`) | unset | Both | Loads ONLY the named display plug-in — every other registered one is skipped **before** `LoadLibrary`/`dlopen`, which `ProbeOrder` and `PreferredPlugin` never do (claim collection loads them all, #69/ADR-015). For the CTS lanes: on a box with the Leia SR plug-in installed, a `-G d3d11` run otherwise drags `SimulatedRealityOpenGL.dll` → `opengl32` → the NVIDIA GL ICD into the process and the `multithreading` case faults in an ICD worker (#1545). **No fallback on a miss** — a typo loads nothing and logs one WARN listing the registered ids. Excluded entries bypass the #1212 reject tally so `selftest` stays green. Set by `scripts/run_cts.ps1 -Plugin <name>`; not a user setting |
| `DXR_PLUGIN_SEARCH_PATH_ONLY` | `targets/common/target_component_loader.c` (`tc_search_path_only`, consulted by `target_plugin_build_discovery_roots`; desktop POSIX) | unset | Both | `1` makes manifest discovery search **only** `XRT_PLUGIN_SEARCH_PATH`: the per-user root (`$XDG_DATA_HOME/DisplayXR/DisplayProcessors`, macOS `~/Library/…`) and the machine-wide roots (`/usr/lib/displayxr/plugins`, `/usr/{local/,}share/displayxr/DisplayProcessors`, macOS `/Library/…`) are skipped, for every component class (display, input, tracking, conversion). Exists because the search path only *adds* a directory: on a dev box with a vendor plug-in installed system-wide, a test that creates an instance would load the installed plug-in and bind the real panel headless. `tests/CMakeLists.txt` sets it (with a build-tree search path and build-tree `XDG_*` dirs) for every POSIX ctest. One WARN per process. Windows discovery is registry-only and ignores it. Not a user setting |
| `DXR_INPUT_PROVIDERS` | `targets/common/target_input_plugin_loader.c` (`input_providers_disabled_by_env`, at the one-shot discovery site in `target_input_plugin_get_iface`) | unset (= discover) | Both | `0` skips input-provider discovery entirely: no provider DLL is loaded, `get_count()` is 0, `create_devices` is never called, hands stay on qwerty. Process-scoped twin of `HKLM\…\Input\ForceQwerty` — an env var precisely so a killed CTS run cannot leave input disabled machine-wide (the N7 `EmulatedControllers` gate has the same hazard, which is why `run_cts.ps1` asserts it and never writes it). Second half of the #1545 fix (the Ultraleap provider re-spins its LeapC thread pool per `xrCreateInstance`). One WARN per process |
| `DXR_SIM_INPUT` | `drivers/sim_input/sim_input_settings.c` (legacy alias only) | off | Both | **Component-owned** (N3c): the sim-input provider's `ENABLE` setting — `displayxr-cli input set sim-input ENABLE 1` / `DXR_INPUT_SIM_INPUT_ENABLE=1`. This name is a one-release alias with a deprecation WARN, not a runtime lever |
| `DXR_SIM_INPUT_NAV` | `drivers/sim_input/sim_input_settings.c` (legacy alias only) | off | Both | **Component-owned**: sim-input `NAV`. With `ENABLE`: adds the scripted "Sim navigation" device (rig role, ADR-034 Amendment 4) and puts the sim controllers on `RIG_LOCAL` origins. Test/CI only |
| `DXR_SIM_INPUT_NAV_HOLD_MS` | `drivers/sim_input/sim_input_settings.c` (legacy alias only) | 0 (never) | Both | **Component-owned**: sim-input `NAV_HOLD_MS`. Every *n* ms the scripted navigation pose reports invalid for 500 ms — exercises the composer's hold / re-align path |
| `DXR_SIM_INPUT_NAV_RECENTER_MS` | `drivers/sim_input/sim_input_settings.c` (legacy alias only) | 0 (never) | Both | **Component-owned**: sim-input `NAV_RECENTER_MS`. Every *n* ms the scripted device publishes a durable RECENTER timestamp together with a phase jump — exercises recenter alignment; CI runs 400 |
| `DXR_LEGACY_STANDALONE` | `compositor/d3d11_service/comp_d3d11_service.cpp:286` | off | Svc | Reverts the service to the pre-hybrid standalone path (ADR-035 D3, slated for deletion) |
| `DXR_COLOR_LEGACY_UNORM_ENCODED` | `auxiliary/util/u_color_encoding.h` (`u_color_legacy_unorm_encoded`, read once; consulted by every compose site that writes the atlas and by both zero-copy gates) | off | Both | #1589/#1610 transitional escape hatch: restores the pre-flip reading that a UNORM colour swapchain holds ALREADY-ENCODED bytes. With it on, sources are sampled through non-decoding views, no private `_SRGB`-view compose target is created, and layers blend in encoded space — i.e. the old behaviour WHOLESALE, one switch. **Never a Control Panel candidate** (a correctness/compat override, not a performance lever) and **to be deleted two releases after the flip ships**. Each component logs one `U_LOG_W` at init stating which regime it is in. See [ADR-021](../adr/ADR-021-color-management-encoding-state-invariant.md) |
| `DXR_VIEW_CONFIG_LEGACY` | `state_trackers/oxr/oxr_system.c` (`oxr_system_fill_in`, `DEBUG_GET_ONCE_BOOL_OPTION`) | off | App | #1486 kill switch: restores the pre-#1486 single view configuration — `PRIMARY_STEREO` for any `view_count >= 2`, reporting the max across modes (4 on sim-display), and no `PRIMARY_MULTIVIEW_DXR`. Reintroduces the spec deviation and the CTS red on purpose, for one round of field bisection. Logs one `U_LOG_W` when active. 22 characters, so `debug.xrt.DXR_VIEW_CONFIG_LEGACY` is **stranded on Android** by the `PROP_NAME_MAX` trap above — env-only in practice. See [View-Configuration Model](../reference/view-configuration-model.md) |
| `DXR_MODE_FLOOR` | `state_trackers/oxr/oxr_session.c` (`DEBUG_GET_ONCE_BOOL_OPTION`, one TU; `oxr_api_session.c` reads it through `oxr_session_mode_floor_enabled()`) | on | App | #1499 kill switch. `0` restores the pre-#1499 behaviour for EXTENSION sessions: `xrBeginSession` leaves the display in whatever rendering mode it found, and `xrRequestDisplayRenderingModeDXR` honours a request whose `viewCount` exceeds the session's view configuration — so the compositor's under-submit clamp paints the first tiles and the rest stay at the clear colour, which is exactly the state the issue objected to. It also silences the two #1499 log lines (the begin-time `UNFILLABLE` warning and the observation warning on a display-global mode change), because `0` promises pre-#1499 behaviour and a line the runtime never used to print is part of that promise. **One switch for BOTH halves on purpose**: a floor without the denial lets an app walk straight back into the mode the floor removed it from, and a denial without the floor refuses a mode the session is already in — half of this feature is not a state anyone should be able to bisect into. #1510's LEGACY floor is deliberately NOT affected (a legacy app was sized for its floored mode at `xrGetSystem`, so leaving it in a wider one would make the compromise view scale and the mode disagree). See [View-Configuration Model](../reference/view-configuration-model.md) |
| `DXR_UNDER_SUBMIT` | `state_trackers/oxr/oxr_session_frame_end.c` (`DEBUG_GET_ONCE_NUM_OPTION`, one TU; the value→enum map is the pure `oxr_under_submit_from_setting()` in `oxr_view_config_rule.h`) | `1` | App | ADR-041 staging switch for the fixed-view-count submission contract. `0` = strict: every view configuration must submit exactly the count `xrLocateViews` returned. `1` (default) = strict **plus** the deprecated `PRIMARY_STEREO` 1-view arm (an `XR_DXR_display_info` instance submitting 1 while the active rendering mode is 1-view), which is accepted and logged **once per session** with a line naming the fix — released demos submit one view in 2D mode and need the compat window. `2` = kill switch: the pre-ADR-041 rules, `PRIMARY_MULTIVIEW_DXR` under-submit included. Out-of-range values **clamp to an end** rather than falling back to the default, so a typo cannot silently land on the default. The default flips to `0` in the first runtime release after `displayxr-common` and the five `displayxr-demo-*` demos ship the alias submission — the trigger is that shipment, not a date. Not a user-facing setting: it is a compat bisect knob with no performance dimension. Unreachable from a CTS run at any value (a conformance session never enables `XR_DXR_display_info`, which the compat arm requires). Distinct from `DXR_VIEW_CONFIG_LEGACY`, which restores the pre-#1486 *reporting*. See [ADR-041](../adr/ADR-041-fixed-view-count-with-per-frame-activity.md) and [View-Configuration Model](../reference/view-configuration-model.md) |
| `DXR_STEREO_CAMERA_DEV_ALLOW` | `ipc/server/ipc_server_stereo_camera.c` (fed into `u_camera_consent::dev_override`, `DEBUG_GET_ONCE_BOOL_OPTION`) | off | Svc | ADR-043 R3 **development override**: every stream start and calibration read is ALLOWED without consent — no prompt, no store entry — with one WARN per service run. Sharing-off (`DXR_STEREO_CAMERA=0` or the user toggle) still wins over it. Never on a user's machine; never a setting |
| `DXR_STEREO_CAMERA_PROMPT` | `ipc/server/ipc_server_stereo_camera.c` (`u_camera_consent::prompt_enabled`, `DEBUG_GET_ONCE_BOOL_OPTION`) | on | Svc | ADR-043 R3: `0` = never show the tray consent prompt; an app with no stored decision and no delegating registration is then refused with `XR_ERROR_STEREO_CAMERA_CONSENT_REFUSED_DXR` (headless / CI services, kiosks that pre-seed the store with `displayxr-cli camera allow`). Not a setting |
| `DXR_STEREO_CAMERA_PROMPT_TIMEOUT_MS` | `ipc/server/ipc_server_stereo_camera.c` (`u_camera_consent::prompt_timeout_ms`, `DEBUG_GET_ONCE_NUM_OPTION`, read once at service start) | 60000 | Svc | #1842 **development only**: how long the consent prompt waits before the request is refused as unanswered (clamped 1000–600000 ms; logs a WARN when set). Exists to reproduce the late-click race on hardware without waiting a minute. Not a setting |
| `DXR_APP_SHARE` | `ipc/server/ipc_server_stereo_camera.c` (`DEBUG_GET_ONCE_BOOL_OPTION`, read at camera-manager create); **and the app process on Windows** (`state_trackers/oxr/oxr_conv_gpu_d3d.c`, `DEBUG_GET_ONCE_BOOL_OPTION`, read when a D3D11 / D3D12 / Vulkan in-process session first creates its service link — ADR-061 arm 2: `0` = it never declares the share capability, so its link opens only for lift, lazily, as before; macOS / Linux / GL sessions never declare it) | on | Svc + App | ADR-061 admin/dev switch: `0` = the service lists no running app as a stereo source (app entries count 0, indistinguishable from "no shareable app") and every app-share start is `XR_ERROR_STEREO_CAMERA_DISABLED_DXR`. Cameras are unaffected; the camera kill switches stop shares too. The user-facing controls are the `share.prompt` / `share.resolution` settings in the consent store (`displayxr-cli share settings`), not this. Not a setting |
| `DXR_APP_SHARE_DEV` | `ipc/server/ipc_server_stereo_camera.c` (`DEBUG_GET_ONCE_BOOL_OPTION`, read at camera-manager create; loud WARN) | off | Svc | ADR-061 **development gate**: app entries are listed to EVERY camera consumer (no `XR_DXR_app_share` needed — a shipping browser sees them as 3D cameras) and app shares start WITHOUT the share prompt. `DXR_STEREO_CAMERA_DEV_ALLOW` never does this. Never on a user's machine; never a setting |
| `DXR_APP_SHARE_SPLIT_TAP` | `compositor/d3d11/comp_d3d11_compositor.cpp` (`DEBUG_GET_ONCE_BOOL_OPTION`, read at the first split deposit) | on | App | ADR-061 arm 2 kill switch: `0` = an in-process D3D11 session on its own legs under the ADR-039 / #918 split (a `_hosted` window, or any session the hub declines) makes no share-tap call, so it is not listed as a share source, exactly as before. Default on: the split's deposit half offers the app-device atlas. Not a setting |
| `DXR_APP_SHARE_FAKE` | `ipc/server/ipc_server_stereo_camera.c` (`DEBUG_GET_ONCE_OPTION`, read at camera-manager create) | off | Svc | ADR-061: a truthy value lists a service-owned SYNTHETIC app source (`util/u_app_share_fake.h`: SBS NV12 with a horizontal disparity ramp and a zero-disparity band) so enumerate -> consent -> start -> acquire -> frame metadata run hardware-free (`tests_stereo_camera_manager`, `displayxr-cli share probe`). `link` instead starts a synthetic **in-process registrant** (arm 2): it registers over the share-link core and answers `SHARE_REQUESTED` with a CPU NV12 ring + `frame_ready`, listed as an `app-link` entry; `both` = both. Diagnostics / CI only |
| `DXR_IPC_FD` | `auxiliary/util/u_sandbox.c:181`; `ipc/client/ipc_client_connection.c:211, 234` | unset | Both / App | #1056 adopts an embedder-supplied service socket. Not a setting |
| `DXR_IPC_HANDLE` | `ipc/client/ipc_client_connection.c:437, 456` | unset | App | Windows analogue of the above |
| `DXR_WL_ORIGIN_STAMP` | `compositor/vk_native/comp_vk_native_compositor.c` (`vk_debug_origin_stamp`, Linux + Wayland) | off | App | #1748 measurement hook: writes a barcode of each frame's present origin into its top-left 352x8 device px — it **overwrites content**. Read back by the extension's `DISPLAYXR_STAMP_AUDIT=1` (shell environment) in `scripts/linux/move_sync/`. Never for a real session |
| `DXR_WL_TEST_STALL` | `compositor/vk_native/comp_vk_native_compositor.c` (`vk_update_present_origin`) | off | App | `N:MS` sleeps MS ms (under the compositor lock) on every N-th frame whose origin moved — a slow frame or a stalled app in the middle of a drag, for the move-sync harness |
| `DXR_WL_TEST_TAG` | `compositor/vk_native/comp_vk_native_compositor.c` (`vk_wl_move_sync_test_tag_allowed`, consulted by `vk_wl_move_sync_note_weave`) | off | App | `off` never maps the move-sync frame tag (a synced process that tags no commit); `toggle:ON_MS:OFF_MS` maps it for ON_MS then unmaps it for OFF_MS, repeating — for the extension-v10 tag-gate harness (spec §9.9). Registration unchanged; test-only |

### Adjacent, out of scope but worth knowing

`XRT_FORCE_MODE` (`auxiliary/util/u_sandbox.c:145`, with a Windows-only second read via
`GetEnvironmentVariableA` for exactly the split-CRT reason described in *The problem*) ·
`XRT_PRINT_OPTIONS` (logs every `debug_get_*_option` read — the closest thing to a
provenance tool that exists today) · `XRT_PREFERRED_PLUGIN_ID` / `XRT_PLUGIN_SEARCH_PATH` ·
`XRT_LOG` / `XRT_JSON_LOG` · the `OXR_*`, `IPC_*` and `DISPLAYXR_*` families · the
`SIM_DISPLAY_*` family, which is **component-owned** since N3c (`dp options sim-display`
lists every key; `SIM_DISPLAY_<X>` / `SIM_DISPLAY_FAKE_<X>` are one-release aliases of
`dp set sim-display <X>` / `DXR_DP_SIM_DISPLAY_<X>`).

## Appendix B — keeping this table honest

The table above is the artifact most likely to rot. Re-derive the name list with:

```bash
grep -rhoE '"DXR_[A-Z0-9_]+"' src/xrt \
  --include=*.c --include=*.cpp --include=*.h --include=*.hpp --include=*.m --include=*.mm \
  | sort -u
```

As of this writing that yields **80** names, all present above. Read sites and mechanisms
were machine-derived by intersecting that list with lines containing `getenv`,
`GetEnvironmentVariable` or `DEBUG_GET_ONCE`, then spot-verified line by line. If the
count changes, the table is stale.

**The Tier 1 + Tier 2 rows are also machine-read.** `scripts/gen_lever_catalog.py` parses
the tables above (every table with a `Var` and a `Tier` column; a multi-name Var cell
yields one entry per `DXR_*` name; Tier 3 / 4 rows and non-`DXR_` properties are skipped)
into `src/xrt/targets/cli/cli_lever_catalog.h`, which is what `displayxr-cli perf list
--all` and the Dashboard's Developer settings list show. `lint.yml` runs it with
`--check`: it fails when the checked-in header differs from what this appendix generates,
and when a Tier 1/2 name no longer occurs as a string literal under `src/xrt` (the grep
above), naming each stale row. So editing a row's tier, default or first sentence here
means re-running `python3 scripts/gen_lever_catalog.py` in the same PR.
