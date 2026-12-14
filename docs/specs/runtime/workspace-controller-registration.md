# Workspace Controller Registration

**Status:** Stable on Windows (registry-backed). POSIX (macOS / Linux)
uses a parallel **JSON-manifest** discovery, implemented in the same
`src/xrt/targets/service/service_workspace_registry.{c,h}` behind the
`XRT_OS_WINDOWS` split. The *contract semantics* (id, binary, display
name, capabilities, actions, enumerate + lookup) are identical across
platforms; only the storage backend differs. See **POSIX discovery**
below for the macOS/Linux schema and search roots.

This document is the contract between the DisplayXR runtime and any
**workspace app** that wants to drive the multi-window spatial shell
experience — the DisplayXR Shell, third-party verticals (cockpits,
kiosks, branded shells), or experimental controllers built against
`XR_DXR_spatial_workspace`.

The runtime owns no specific workspace app. There is no
`displayxr-shell.exe` literal in any runtime binary. Workspace apps
**self-register** via the registry contract below; the runtime's
service orchestrator enumerates them at startup and spawns one.

## The contract

A workspace app's installer:

1. **Reads `HKLM\Software\DisplayXR\Runtime\InstallPath` (REG_SZ).**
   If the value is missing or empty, the runtime is not installed —
   the workspace app installer must abort with a clear error message.
   The runtime is a **hard prerequisite** because the workspace app's
   binary lives inside the runtime install tree.
2. **Installs its files into the runtime install directory.** The
   workspace exe (e.g. `displayxr-shell.exe`) sits next to
   `displayxr-service.exe`, `openxr_loader.dll`, and the runtime DLLs
   it binds against. No PATH gymnastics are required.
3. **Writes its registration at `HKLM\Software\DisplayXR\WorkspaceControllers\<id>`.**
   `<id>` is a short unique identifier; vendor-prefix it (e.g.
   `acme-shell`, `lenovo-cockpit`) unless you are DisplayXR's own
   shell. Subkey schema:

   | Value | Type | Required | Purpose |
   |---|---|---|---|
   | `Binary` | REG_SZ | yes | Absolute path to the controller exe. |
   | `DisplayName` | REG_SZ | yes | Tray submenu label, log strings. |
   | `Vendor` | REG_SZ | no | Publisher (reserved for future ecosystem use). |
   | `Version` | REG_SZ | no | Free-form version string (logged at spawn). |
   | `IconPath` | REG_SZ | no | Tray submenu icon (reserved). |
   | `UninstallString` | REG_SZ | yes | Used by the runtime uninstaller for cascade uninstall. **Must honor `/S` (silent).** |
   | `SupportsFileDialog` | REG_DWORD | no | Optional capability bit. `1` means this controller hosts `XR_DXR_workspace_file_dialog` Tier 1 (spawns a spatial picker exe on `xrRequestFilePickerDXR`). Missing or `0` means the runtime returns `XR_FILE_PICKER_FALLBACK_TIER0_DXR` and the app falls back to a flat OS dialog. |

   Capability flags are forward-compatible: future bits (`SupportsColorDialog`, …) are added as additional `REG_DWORD` values under this same subkey. Unknown values are ignored. Controllers never need to declare bits they don't implement.

4. **Writes its own Add/Remove Programs entry under
   `HKLM\Software\Microsoft\Windows\CurrentVersion\Uninstall\<ProductId>`.**
   Standard Windows-installer hygiene; lets the user uninstall the
   workspace app from Control Panel without touching the runtime.

The runtime never writes any of these keys.

## Optional: published menu actions

The service tray's workspace submenu (parented under the controller's
`DisplayName`) is rendered from a list of actions the controller
publishes. **The runtime does not hardcode menu items for any
controller.** A controller chooses what items to surface and what each
one does.

Schema — under the controller's `WorkspaceControllers\<id>` key:

```
Actions\
    <ordering>\
        Label = REG_SZ
        Type  = REG_SZ
```

`<ordering>` is the subkey name. The service enumerates via
`RegEnumKeyEx`, which returns subkeys in alphabetical order — use
sortable names like `01-enable`, `02-auto`, `03-disable` to control
menu ordering.

### Supported `Type` values

| Type | Meaning |
|---|---|
| `lifecycle:enable` | Service applies `SERVICE_CHILD_ENABLE` — controller is always running. |
| `lifecycle:auto` | Service applies `SERVICE_CHILD_AUTO` — the launch hotkey (Ctrl+Shift+Space by default) spawns on demand. |
| `lifecycle:disable` | Service applies `SERVICE_CHILD_DISABLE` — controller never auto-spawns. |
| `separator` | Renders an `MF_SEPARATOR`. Not a click target. `Label` is ignored. |
| `controller:<action-name>` | Service runs `CreateProcess` of `Binary` with `--workspace-action <action-name>`. The controller is responsible for singleton-aware forwarding (see below). |

The currently-active lifecycle mode is rendered with `MF_CHECKED` in
the tray submenu.

Unknown `Type` values are skipped silently — forward-compat for
future types like `ipc:<name>` (over the OpenXR session event drain)
or `exec:<cmd>` (raw shell-out without the singleton convention).
Don't invent a new prefix without coordinating with the runtime
maintainers.

### `--workspace-action <name>` command-line contract

When a `controller:<name>` action is clicked, the service runs the
controller binary as if it were:

```
"<Binary>" --workspace-action <name>
```

Controllers MUST honor this convention:

- On invocation with `--workspace-action`, look up an existing
  singleton (e.g., a named mutex). The DisplayXR Shell uses
  `Local\DisplayXR.Shell.Singleton` — third-party controllers should
  use a vendor-namespaced equivalent.
- **If the singleton exists**, forward the action to the running
  instance over a controller-internal channel — `WM_COPYDATA` to a
  known message-only HWND, a named pipe, a file marker, etc. (the
  author's choice). Then exit.
- **If no instance is running**, become the singleton and handle the
  action — typically by spawning the full controller (loading the
  same code paths used in normal startup) and dispatching to the
  newly-loaded handler.

The service does not wait on the spawned process and does not
inspect its exit code. Fire-and-forget.

### Example registrations

**DisplayXR Shell (default install):**

| Subkey | Label | Type |
|---|---|---|
| `Actions\01-enable` | Enable | `lifecycle:enable` |
| `Actions\02-auto` | Auto | `lifecycle:auto` |
| `Actions\03-disable` | Disable | `lifecycle:disable` |

**Hypothetical kiosk-mode controller** (only "Always On" needed):

| Subkey | Label | Type |
|---|---|---|
| `Actions\01-on` | Always On | `lifecycle:enable` |

**Future shell extension** (lifecycle + custom actions):

| Subkey | Label | Type |
|---|---|---|
| `Actions\01-enable` | Enable | `lifecycle:enable` |
| `Actions\02-auto` | Auto | `lifecycle:auto` |
| `Actions\03-disable` | Disable | `lifecycle:disable` |
| `Actions\04-sep` | — | `separator` |
| `Actions\05-launcher` | Show Launcher | `controller:show-launcher` |
| `Actions\06-save` | Save Workspace... | `controller:save-workspace` |

### Fallback

If `Actions\` is **absent** or **empty**, the service falls back to
its hardcoded default workspace submenu — `Enable / Auto / Disable`,
all `lifecycle:*` semantics. This preserves the menu for any
controller that hasn't yet adopted the `Actions` contract.

## Cascade uninstall

When the user uninstalls the runtime via Add/Remove Programs:

1. The runtime's uninstaller enumerates
   `HKLM\Software\DisplayXR\WorkspaceControllers\*`, collecting each
   subkey's `UninstallString` value.
2. For each collected string, it executes `<UninstallString> /S`
   (silent uninstall) **before** removing any runtime files.
3. Each chained workspace app uninstaller removes only the files and
   registry keys it owns — never the runtime's.
4. An NSIS uninstaller relaunches itself from `%TEMP%` and returns at once,
   so the runtime then waits, bounded (30 s), for the `<id>` subkeys to go.
5. The runtime then deletes the `WorkspaceControllers` key **only if it is
   empty** (`DeleteRegKey /ifempty`): a controller whose uninstaller failed
   keeps its files and Add/Remove Programs entry, so it keeps its
   registration too (#1803). It then proceeds with its own cleanup.
6. After its file sweep, the runtime removes every remaining `<id>` subkey
   whose `Binary` no longer exists (or names none), then the parent key if
   it is empty. A registration whose binary is still on disk stays.

This pattern mirrors how OS package managers handle dependent
products. It is the workspace app's responsibility to:

- Honor `/S` so the cascade does not block on UI.
- Remove the workspace app's own
  `WorkspaceControllers\<id>` registration key in its uninstall
  section.
- Remove its own Add/Remove Programs entry.
- Remove only the files it installed (its exe, its assets, its own
  uninstaller).
- Never touch shared runtime files (e.g.
  `DisplayXRClient.dll`, `displayxr-service.exe`).

If a workspace app's uninstaller fails or never runs, step 6 removes its
registration once its binary is gone; a controller that is still installed
keeps it.

## Launch settings (user-customizable)

How the service launches a registered controller is the **user's** setting, not the
controller's: the runtime knows a controller only by its role and its registration (the
`<id>` subkey), and the user picks the chord that summons it and whether it may be
launched at all. Display dashboard phase 8; the dashboard reads and writes these through
`displayxr-cli`, never the file directly.

**Store.** `service.json` (per-user: `%LOCALAPPDATA%\DisplayXR\service.json`, POSIX
`$XDG_CONFIG_HOME/displayxr/service.json`) carries a `controllers` map keyed by the
registration `<id>`:

```json
{
  "workspace": "auto",
  "workspace_binary": "",
  "start_on_login": true,
  "controllers": {
    "shell": { "hotkey": "Ctrl+Shift+F9", "mode": "auto" }
  }
}
```

| key | absent | values |
|---|---|---|
| `hotkey` | `Ctrl+Shift+Space` | a combo (below), or `null` = no hotkey (launch from the tray / `workspace launch` only) |
| `mode` | `auto` | `auto` (on demand) or `disabled` (never launched, no hook) |

An entry exists only while it differs from the defaults (the CLI prunes it back), so
"an entry exists" is what `source: "user"` reports. The top-level `workspace` keeps its
old meaning — **the active controller's** mode (`auto` / `disable` / the legacy
always-on `enable`) — and every writer (CLI, tray menu) keeps it and the active
controller's `mode` in step. In a hand-edited file where they disagree, the
per-controller entry wins. `enable` has no per-controller spelling and reports as `auto`.

**Default combo, and upgrades (2026-10-26).** The default is `Ctrl+Shift+Space`
(`SERVICE_HOTKEY_DEFAULT`). It was `Ctrl+Space` until 2026-10-26 and changed because the
service's hook sees a key before any application: `Ctrl+Space` is a common application
binding (editor / IDE completion, "maximize area" in DCC tools, the Windows IME switch), and
the old default took it from all of them. Because the default is never written to
`service.json` (a setter prunes an entry equal to it), the change needs no migration step:

| `service.json` before the upgrade | after |
|---|---|
| no entry for the controller, or no `hotkey` key (every box that never customised it) | `Ctrl+Shift+Space`, `source: "default"` |
| `"hotkey": "Ctrl+Space"` (only by hand: the old setters pruned it) | kept — `Ctrl+Space`, `source: "user"` |
| any other combo, or `null` | unchanged |

To go back to the old combo: `displayxr-cli workspace set <id> --hotkey ctrl+space` (or
the dashboard's capture box); `workspace reset <id>` returns to the current default.

**Combo grammar.** `[Ctrl+][Shift+][Alt+][Win+]<Key>`, at least one modifier.
`<Key>` is `Space`, `A`-`Z`, `0`-`9`, `F1`-`F24`, `Tab`, `Enter`, `Backquote`, `Minus`,
`Equals`, `BracketLeft`, `BracketRight`, `Semicolon`, `Quote`, `Comma`, `Period`, `Slash`,
`Backslash`, `Insert`, `Delete`, `Home`, `End`, `PageUp`, `PageDown`, `Left`, `Up`,
`Right`, `Down`. The parser is case-insensitive, takes the modifiers in any order (each
once) and also accepts `ArrowLeft`/`ArrowUp`/`ArrowRight`/`ArrowDown`; everything is
stored and reported in the canonical spelling (modifiers in the order above, keys as
listed). Anything else is rejected. Implementation: `service_hotkey.c`, unit-tested in
`tests_service_workspace_config`.

**Matching.** (Windows; Linux: see *Linux* below.) The service's `WH_KEYBOARD_LL` hook fires on the configured key with
**exactly** the configured modifier set down — every required modifier down, every other
modifier up — so the default `Ctrl+Shift+Space` leaves plain `Ctrl+Space` (an application's
binding) and the `Win+Space` IME switch untouched, and a user-set `Ctrl+Space` does not
swallow `Ctrl+Shift+Space`. As before (#344) the hook is installed only in `auto` mode while the controller is
**not** running; `disabled` or `hotkey: null` installs no hook at all.

**macOS.** The service registers one global Carbon hotkey, **Control+Shift+Space**
(`controlKey | shiftKey` — Control, not Command, so it is the same physical chord as on
Windows and Linux), as a toggle: it launches the controller when none is running and
SIGTERMs it when one is. It is fixed — the per-controller `hotkey` in `service.json` is
stored and reported but not applied on macOS yet. Until 2026-10-26 it was Control+Space,
plus a Control+Option+Space fallback for boxes where macOS owns Control+Space ("Select the
previous input source"); the fallback is gone too, since Control+Shift+Space has no system
binding and Control+Option+Space is macOS's own "Select next source in Input menu".

**Active controller.** `active_id` is the controller the service spawns — the selection
rule of *Service-side discovery* below (`service_config_pick_controller`, shared by the
service and the CLI). Only the active controller is launched by the hotkey or
`workspace launch`; settings for the others are stored and apply once one is active.

**CLI.**

```
displayxr-cli workspace list [--json]
displayxr-cli workspace set <id> --hotkey "<combo>" | --no-hotkey | --mode auto|disabled
displayxr-cli workspace reset <id>                 # back to Ctrl+Shift+Space, auto
displayxr-cli workspace get <id> --hotkey          # the combo in effect, or "none"; nothing else
displayxr-cli workspace check-hotkey "<combo>" [--json]   # validate without storing
displayxr-cli workspace launch <id>                # spawn now, through the running service
displayxr-cli workspace hotkey-suspend on|off      # take the hook out / put it back
```

`workspace list --json`:

```json
{ "active_id": "<id>" | null,
  "dev_override": "<path>" | null,
  "controllers": [ { "id", "display_name", "vendor", "version", "binary",
                     "registered": true,
                     "connected": bool | null, "pid": int | null,
                     "launch": { "mode": "auto" | "disabled",
                                 "hotkey": "<combo>" | null,
                                 "source": "default" | "user" } } ] }
```

`id` is the registration subkey; `display_name` / `vendor` / `version` / `binary` are the
registration values verbatim. `connected` / `pid` come from the running service over DIAG
IPC (a `CONTROLLER`-class client whose executable is the controller's `binary`); both are
`null` when no service is reachable. `dev_override` is the `workspace_binary` path override,
when set (no registered controller is then active). `info --json` carries the same objects
as `workspace_controllers[]`, headless (`connected` / `pid` null). The CLI checks that the
service pipe exists before connecting, so a settings read never auto-starts the service.

**Validating a combo (`check-hotkey`).** For an installer or a settings box that takes a
free-form combo. Nothing is stored. Line 1 of the output is the canonical spelling.

| exit | meaning | what a caller does |
|---|---|---|
| `0` | usable | accept |
| `2` | not a combo of the grammar | refuse, ask again |
| `3` | valid, and a well-known application or OS binding uses it (`service_hotkey_known_conflict`) | **warn, then accept if the user insists** |
| `4` | valid, and another program holds it as a global hotkey right now (Windows: a `RegisterHotKey` probe) | warn, then accept |
| `1` | this `displayxr-cli` has no `check-hotkey` (a runtime before it existed), or a usage error | the combo was not checked; `workspace set` still validates the grammar |

`3` wins over `4`. Both are advice: the combo is the user's to choose, and `workspace set`
accepts it (printing the same warning). The reason for the warning is the *Matching* rule
above: the hook is global and runs before every application, so a combo an application binds
stops working there. That is what happened with the old `Ctrl+Space` default, and it is what
`Ctrl+Tab` or `Ctrl+Shift+Tab` (tab switching in browsers, editors and terminals) would do.
The known list is short and table-driven (the old default, the Tab and Alt+Tab family,
`Alt+F4`, `Alt+Space`, `Win+Space`, and the single-modifier rules: `Ctrl` or `Alt` plus a
letter or digit, `Shift` plus a typing key, `Win` plus a non-function key). No entry means
"nothing known", not "free". The `RegisterHotKey` probe sees global registrations only, never
an application's own accelerators, and it also reports a running controller that registered
the same combo as its dismiss chord. `--json`: `{ "combo", "valid", "canonical" | null,
"known_conflict": "<text>" | null, "registered_elsewhere": bool | null, "is_default" }`
(`registered_elsewhere` is `null` where there is no probe: macOS, Linux).

**Choosing the hotkey when a controller is installed.** A controller's installer may ask for
the launch hotkey. The setting stays the user's, in `service.json`, and the installer goes
through the CLI like every other writer:

- pre-fill the field with `workspace get <id> --hotkey` (the combo in effect, also for an id
  that is not registered yet: a stored setting outlives an uninstall), falling back to the
  default when that command is not there;
- validate with `check-hotkey`: refuse on `2`, warn and let the user keep it on `3` / `4`;
- write with `workspace set <id> --hotkey "<combo>"` (or `--no-hotkey`) **after** the
  registration row exists, and **only when the user changed the field or a silent switch
  asked for a value**. An upgrade and an unattended install with no switch write nothing, so
  they never reset a choice;
- `service.json` is per-user and an installer runs elevated: the write lands in the profile
  of the account the installer runs as. That is the logged-on user under an ordinary UAC
  consent prompt. Under over-the-shoulder elevation (a standard user typing an
  administrator's credentials) or a deployment tool running as SYSTEM it is a different
  profile, and the logged-on user keeps the default until they set it themselves (CLI or
  Dashboard). A per-machine default a controller's registration could carry is not part of
  this contract today.

**"No hotkey" is a valid choice** (`--no-hotkey`): no hook is installed, and the controller
is started from the tray menu, `workspace launch <id>`, or its own application entry (below).

**An application entry for a controller.** A Start menu, Launchpad or `.desktop` entry
should have the same result as the hotkey: the *service* launches the registered controller
(`workspace launch <id>`, `system_workspace_launch`), so the controller gets
`DISPLAYXR_WORKSPACE_SESSION=1` and `DISPLAYXR_WORKSPACE_HOTKEY`, the service's watcher and
hook handling apply, and a second activation is a no-op (`status 3`, already running)
instead of a second process. An entry that runs the controller binary directly bypasses all
of that: the controller does not learn the user's combo (or that the user chose none) and
falls back to its own default dismiss chord. A controller that keeps a direct entry should
hand off to the service itself when it is started without `--service-managed`, and only run
standalone when no service can be reached.

**Live apply.** Three session-free, DIAG-only RPCs (appended to `proto.json`):

| RPC | what the service does |
|---|---|
| `system_reload_service_config` | re-reads `service.json` on the tray thread and applies it through the same function the tray menu uses: a changed combo re-installs the hook, a changed mode applies the mode (`disabled` terminates a running controller, exactly as the tray's Disable does); a hotkey change never restarts a running controller. `workspace set` / `reset` call it, and print "applies on next service start" when no service is reachable |
| `system_workspace_launch(controller)` → `status` | the hotkey's own spawn path. `status`: `0` started, `1` not the active controller, `2` disabled, `3` already running (the orchestrator's child, or a controller started outside it), `4` no controller, `5` no orchestrator |
| `system_workspace_hotkey_suspend(suspend)` | `true`: take the hook out of the input pipeline so a hotkey-capture box (the dashboard's) sees the **current** combo — config and a running controller untouched; `false`: re-install it from the current config. Not tied to the caller's connection (the caller is a one-shot CLI); it resumes on an explicit `false` or after a **60 s** safety timeout that every `true` re-arms. One WARN on suspend, one on resume with the reason (`explicit` / `timeout`) |

**Advisory to the controller.** The service exports `DISPLAYXR_WORKSPACE_HOTKEY=<combo>`
(unset when there is none) into the environment the controller is spawned with. While the
controller runs, dismissing it is the controller's own binding (it owns its toggle chord,
#344); a controller that wants the summon and dismiss chords to agree reads this variable.
Nothing requires it to.

**Tray.** The active controller's submenu shows a greyed `Launch hotkey: <combo>` (or
`none`) line, and the tray tooltip names the combo — never a hard-coded one.

## Linux: orchestration, launch hotkey, lifecycle

The desktop-Linux `displayxr-service` orchestrates the active controller like macOS
(`service_orchestrator.c`, the shared POSIX block): manifest discovery (*POSIX discovery*
below), `posix_spawn("<binary> --service-managed")` with the service's environment plus
`DISPLAYXR_WORKSPACE_SESSION=1` and `DISPLAYXR_WORKSPACE_HOTKEY=<combo>` (unset with no
hotkey), a `waitpid` watcher that respawns the controller after a crash **only in the
legacy `enable` mode** (1 s settle; in `auto` an exit or crash returns to the off state and
the next launch brings it back — Windows and macOS behave the same), and the four DIAG
providers: `system_workspace_launch` (the dashboard's *Launch now*),
`system_reload_service_config`, `system_workspace_hotkey_suspend`, and the workspace PID
provider, so `workspace_activate` is accepted only from the controller the service spawned
(before this, Linux fell to manual first-claim mode). CONTROLLER-class verification
compares the peer's executable with the manifest `binary` after `realpath()` of both sides,
so a manifest may name the binary through a symlink.

**Launch hotkey.** Linux has no `WH_KEYBOARD_LL`; `service_hotkey_linux.c` picks one of two
backends each time the combo is (re)applied, and re-picks when the extension comes or goes:

1. **GNOME Shell extension** `window-geometry@displayxr.org` **version 13+**
   (`org.displayxr.WorkspaceHotkey1` on the `org.displayxr.WindowGeometry` bus name;
   `wayland-window-geometry.md` §10). Works under Wayland *and* X11 GNOME, through
   mutter's own `grab_accelerator`. The service pushes the combo it resolved from
   `service.json` in GTK syntax (`Ctrl+Shift+Space` → `<Control><Shift>space`) together with its own
   systemd user unit (parsed from `/proc/self/cgroup`, `displayxr.service`):
   `Configure(accelerator, unit)`. `service.json` stays authoritative — the extension only
   caches the last pushed value. A disabled controller, `hotkey: null` or no registered
   controller pushes `""`, which releases the grab (no controller, no grab — the combo is
   never taken from other apps on a box without one).
2. **X11 root-window grab** (`DISPLAY` set, no `WAYLAND_DISPLAY`, no v13 extension):
   `xcb_grab_key` of the combo's keysym (with and without CapsLock / NumLock) on the root
   window, **only while the service process runs**.

Neither → one WARN; *Launch now* and `displayxr-cli workspace launch <id>` still work.
Matching is the exact modifier set, as on Windows. `Win` is X11 `Mod4` / GTK `<Super>`.

**Lifecycle: the service is not resident, the extension is.** The `.deb`'s service is
socket-activated and exits 30 s after its last client (`IPC_EXIT_WHEN_IDLE`), because it
holds a Vulkan device and the display processor (a vendor plug-in may run an eye
tracker). Keeping it resident just to hold a chord would cost exactly that for every user
with a controller installed, so the chord lives in the extension instead:

- *Service running* — a press makes the extension emit `Activated`; the service hears it
  and spawns the controller through the launch path (`ALREADY_RUNNING` is a no-op).
- *Service not running* — the extension sees that its configuring client's bus connection
  is gone, so a press also calls `org.freedesktop.systemd1.Manager.StartUnit(unit,
  "replace")` and remembers the press for 30 s. The starting service connects, pushes its
  combo (`Configure`), and the reply's `pending = true` makes it spawn the controller. The
  controller is an IPC client, so the service stays up while it runs and idle-exits 30 s
  after it closes.
- *Extension restarted* (shell restart, re-enable; the lock screen too before extension
  version 14) — it reloads the cached combo from
  `$XDG_STATE_HOME/displayxr/workspace-hotkey.json`; a running service sees the bus name
  re-appear and pushes again.
- *Screen locked* (extension version 14+, #2071) — the extension stays enabled, so the bus
  name and the client's registration survive the lock, but the **grab is released** while
  locked (a press is never acted on there, and the bootstrap waits for the unlock) and
  re-taken on unlock. Nothing for the service to do.

- *Controller just installed, service never ran* (bootstrap) — 5 s after it is enabled,
  and 2 s after any change in a manifest root it watches (inotify on the roots that exist),
  the extension lists the manifest roots above (same list, same order) and compares the
  `*.json` set with the one recorded at the last `Configure`. A different, non-empty set
  makes it `StartUnit` the service **once** (the last configured unit, else
  `displayxr.service`); the service connects and pushes the combo — or `""` when it finds
  no usable controller, which is recorded too, so an unchanged set never starts it again.
  Cost when nothing changed: a few `readdir`s at login.

Consequences: the X11-only fallback works only while some client keeps the service up
(set `IPC_EXIT_WHEN_IDLE=0` in a `systemctl --user edit displayxr.service` drop-in to keep
it resident on such a desktop).

**While the controller runs.** Windows uninstalls the hook while the controller runs
because the controller registers its own toggle chord (#344). A Wayland client cannot
grab a chord, so on Linux the grab **stays armed**. A press while the controller runs is
**forwarded to it by the service** as a controller key over IPC (the configured combo's
virtual-key code and modifiers, `ipc_server_input_queue_push_controller_key`; modifier bits
bit0 Shift, bit1 Ctrl, bit2 Alt — no Win bit), through either backend (extension or X11
grab). That is its dismiss/toggle chord. The extension's `Activated(u timestamp)` signal
(sender `org.displayxr.WindowGeometry`, path `/org/displayxr/WorkspaceHotkey`, interface
`org.displayxr.WorkspaceHotkey1`) carries the same press; a controller should act on ONE of
the two — the forwarded key is the contract, the signal is informational.

**App discovery directories (Linux).** The registered-mode `.displayxr.json` drop-in
directories (`displayxr-app-manifest.md` §2.2 / §5) on Linux, scanned in this order, the
first manifest for a given `exe_path` winning:

1. `$XDG_DATA_HOME/DisplayXR/apps/` (default `~/.local/share/DisplayXR/apps/`) — per-user
2. `/usr/local/share/displayxr/apps/` — locally installed
3. `/usr/share/displayxr/apps/` — distribution packages (`.deb`)

The casing mirrors the controller roots below (per-user `DisplayXR`, system `displayxr`).
The runtime does not scan these; workspace controllers do (the DisplayXR Shell's Linux
port implements it).

## Android workspace controllers (#1006)

Android has no registry, no manifest directory and no orchestrator: the OS launches apps,
and the runtime's service is a bound `Service`. A workspace controller there is an ordinary
APK the user (or a launcher) starts, and the runtime recognises it by **package identity**.

**Registration = two facts about the package, both checked at connect by UID.**

1. The manifest declares
   ```xml
   <meta-data android:name="com.displayxr.workspace_controller" android:value="true"/>
   ```
2. The APK is signed with **the same certificate as the runtime APK**
   (`PackageManager.checkSignatures(<runtime>, <controller>) == SIGNATURE_MATCH`).

Both together are what a CONTROLLER claim needs (`XR_DXR_spatial_workspace` enabled at
`xrCreateInstance`); either alone demotes the client to APP, as on every platform (#960).
The same-signer rule is deliberate: a controller decides what every app on the panel looks
like, so a third-party controller needs the runtime vendor's signature, not just a manifest
flag. Dev override, for a controller signed with a local debug key against a released
runtime: `adb shell setprop debug.xrt.DXR_ALLOW_UNVERIFIED_CONTROLLER 1` (loud by design).

**What the controller must do.**

- Force the IPC path (`<meta-data android:name="com.displayxr.force_ipc" android:value="true"/>`):
  the overlay lives in the runtime's main-process service, and the slot broker routes a
  verified controller there.
- Own a **fullscreen Activity**. Its IPC client publishes the Activity's surface as any
  client does; that surface becomes the shared output while the overlay is on.
- Create a session with **no graphics binding** and call `xrActivateSpatialWorkspaceDXR`;
  place clients with `xrEnumerateWorkspaceClientsDXR` / `xrSetWorkspaceClientWindowPoseDXR`;
  drive 2D/3D with `xrRequestDisplayRenderingModeDXR` (the controller is the display-mode
  authority, below). `xrDeactivateSpatialWorkspaceDXR`, or the controller process dying,
  ends the overlay.
- Lay windows out against the panel **as currently held**: `XR_DXR_display_info` reports the
  vendor's natural orientation, and a device can be portrait-native.

**Which apps join.** Every IPC client that connects while the overlay is on (the slot broker
hands it the main-process service instead of a satellite). Clients already on a satellite stay
per-window. A joining client keeps its session running while its own Activity is paused behind
the controller, and should keep rendering while the runtime reports it VISIBLE / FOCUSED even
with no window of its own — otherwise it shows a frozen frame. **And the OS will freeze it
anyway** once it is a cached background process (the cached-app freezer): a member that must
keep animating behind the controller needs to stay visible (split-screen / freeform where the
device supports it) or run a foreground service of its own. The runtime cannot raise a
client's importance from the service side.

Reference: `test_apps/workspace/workspace_controller_android` (forced IPC, places every client
side by side; `debug.dxr.test_controller.active|focus|mode` test knobs). Mechanism:
[service-architecture.md §7b](../../architecture/service-architecture.md#7b-android-workspace-overlay-mode-adr-036-d4-1006).

## Service-side discovery

At service startup, the orchestrator (`service_orchestrator.c`):

1. If `service.json::workspace_binary` contains a path separator
   (`\` or `/`) → dev-mode absolute-path override; spawn that exact
   binary, skip registry.
2. Else, call `service_workspace_registry_enumerate()` to read all
   `WorkspaceControllers\*` subkeys. Stale entries (whose `Binary`
   does not exist on disk) are skipped silently.
3. If `service.json::workspace_binary` is non-empty, treat it as the
   preferred `<id>`; pick that entry. Fall through to first available
   if not registered.
4. Else, pick the first enumerated entry.
5. If no entries exist, the runtime runs in standalone-platform mode
   — no workspace submenu in the tray, no launch hotkey.

Steps 1, 3 and 4 are `service_config_pick_controller()`, the one selection rule the
service and `displayxr-cli workspace list` (`active_id`) share.

Tray UI (when one or more controllers are registered) shows the
active controller's `DisplayName` as the submenu parent. A future
multi-controller chooser (when more than one is registered) will live
in the tray and toggle `service.json::workspace_binary` between
registered ids.

## POSIX discovery (macOS / Linux)

There is no registry on POSIX, so a controller registers by dropping a
`<id>.json` **manifest** into a well-known directory — exactly the model
the display-processor plug-in loader uses (`target_plugin_loader.c`).
`service_workspace_registry_enumerate()` / `_lookup()` scan these dirs,
parse each `*.json`, and skip any whose `binary` does not exist on disk.

### Manifest schema (`file_format_version` `"1.0"`)

```json
{
  "file_format_version": "1.0",
  "controller": {
    "id": "shell",
    "binary": "/Applications/DisplayXR Shell.app/Contents/MacOS/displayxr-shell",
    "display_name": "DisplayXR Shell",
    "vendor": "DisplayXR",
    "version": "1.2.3",
    "uninstall_string": "",
    "supports_file_dialog": true,
    "actions": [
      { "label": "Enable Workspace", "type": "lifecycle:enable" },
      { "label": "",                 "type": "separator" },
      { "label": "Disable Workspace", "type": "lifecycle:disable" }
    ]
  }
}
```

- `id` is optional; it defaults to the manifest filename minus `.json`
  (so `shell.json` → id `shell`), mirroring the plug-in loader's
  `<probe_order>-<id>.json` convention.
- `binary` is required and must be an absolute path to an existing
  regular file, or the entry is skipped.
- `supports_file_dialog` maps to `WORKSPACE_CAPABILITY_FILE_DIALOG`.
- `actions[]` follows the same keep/skip rules as Windows: a
  `"separator"` needs no label; every other `type` needs both `label`
  and `type`. `Type` values are identical to the Windows table above.

### Search roots (priority order; per-user shadows system)

1. `$XRT_WORKSPACE_CONTROLLER_PATH` — dev override, colon-separated list
   of dirs (like `XRT_PLUGIN_SEARCH_PATH`).
2. **macOS:** `~/Library/Application Support/DisplayXR/WorkspaceControllers/`
   **Linux:** `$XDG_DATA_HOME/DisplayXR/WorkspaceControllers/` (or
   `~/.local/share/DisplayXR/WorkspaceControllers/`).
3. **macOS:** `/Library/Application Support/DisplayXR/WorkspaceControllers/`
   **Linux:** `/usr/local/share/displayxr/WorkspaceControllers/`,
   `/usr/share/displayxr/WorkspaceControllers/`.

The first manifest seen for a given `id` wins, so a per-user install
shadows a system-wide one. A macOS `.pkg` installer drops its manifest
into root #3; a dev build can point `XRT_WORKSPACE_CONTROLLER_PATH` at a
build-tree dir.

## Reference implementation

Everything a third-party controller needs is in this section; no private
repository is required. The examples register a fictional controller
`acme-cockpit` whose binary is `acme-cockpit.exe` / `acme-cockpit`. Replace
the id, names and paths; keep the structure.

### Windows — NSIS installer skeleton

```nsis
; acme-cockpit.nsi — installs a workspace controller INTO the runtime tree.
!include "LogicLib.nsh"
Name "Acme Cockpit"
OutFile "AcmeCockpitSetup.exe"
RequestExecutionLevel admin
SetCompressor /SOLID lzma

!define CTRL_ID   "acme-cockpit"
!define CTRL_EXE  "acme-cockpit.exe"
!define ARP_KEY   "Software\Microsoft\Windows\CurrentVersion\Uninstall\AcmeCockpit"
!define REG_KEY   "Software\DisplayXR\WorkspaceControllers\${CTRL_ID}"

Function .onInit
  SetRegView 64
  ; 1. The runtime is a hard prerequisite: its install tree hosts the binary.
  ReadRegStr $INSTDIR HKLM "Software\DisplayXR\Runtime" "InstallPath"
  ${If} $INSTDIR == ""
    MessageBox MB_ICONSTOP|MB_OK "DisplayXR Runtime is not installed. Install it first."
    Abort
  ${EndIf}
FunctionEnd

Section "Install"
  SetRegView 64
  ; 2. Files go next to displayxr-service.exe / the runtime DLLs.
  SetOutPath "$INSTDIR"
  File "${CTRL_EXE}"
  ; A self-uninstaller with a DISTINCT name — never Uninstall.exe (that is the runtime's).
  WriteUninstaller "$INSTDIR\Uninstall-AcmeCockpit.exe"
  ; 3. Registration. Required: Binary, DisplayName, UninstallString (must honor /S).
  WriteRegStr   HKLM "${REG_KEY}" "Binary"          "$INSTDIR\${CTRL_EXE}"
  WriteRegStr   HKLM "${REG_KEY}" "DisplayName"     "Acme Cockpit"
  WriteRegStr   HKLM "${REG_KEY}" "Vendor"          "Acme"
  WriteRegStr   HKLM "${REG_KEY}" "Version"         "1.0.0"
  WriteRegStr   HKLM "${REG_KEY}" "UninstallString" '"$INSTDIR\Uninstall-AcmeCockpit.exe"'
  WriteRegDWORD HKLM "${REG_KEY}" "SupportsFileDialog" 0
  ; Optional tray actions (see "Optional: published menu actions").
  WriteRegStr   HKLM "${REG_KEY}\Actions\01-open" "Label" "Open Cockpit"
  WriteRegStr   HKLM "${REG_KEY}\Actions\01-open" "Type"  "controller:open"
  ; 4. Own Add/Remove Programs entry — never the runtime's.
  WriteRegStr   HKLM "${ARP_KEY}" "DisplayName"     "Acme Cockpit"
  WriteRegStr   HKLM "${ARP_KEY}" "UninstallString" '"$INSTDIR\Uninstall-AcmeCockpit.exe"'
  WriteRegStr   HKLM "${ARP_KEY}" "Publisher"       "Acme"
  WriteRegDWORD HKLM "${ARP_KEY}" "NoModify" 1
  WriteRegDWORD HKLM "${ARP_KEY}" "NoRepair" 1
SectionEnd

Section "Uninstall"
  SetRegView 64
  ; Remove ONLY what this installer wrote. $INSTDIR is the runtime's directory: never RMDir it.
  Delete "$INSTDIR\${CTRL_EXE}"
  Delete "$INSTDIR\Uninstall-AcmeCockpit.exe"
  DeleteRegKey HKLM "${REG_KEY}"
  DeleteRegKey HKLM "${ARP_KEY}"
SectionEnd
```

Rules the skeleton encodes, and why: the runtime's uninstaller runs every
registered `UninstallString` with `/S` before removing its own files
(*Cascade uninstall*), so the uninstaller must be silent-capable and must
not touch the runtime tree; `SetRegView 64` because the service reads the
64-bit view; the Add/Remove entry is the controller's own so a user can
remove it without removing the runtime.

**Dev registration without an installer** (elevated prompt; the service
picks it up at its next spawn):

```bat
reg add "HKLM\Software\DisplayXR\WorkspaceControllers\acme-cockpit" /v Binary /t REG_SZ /d "C:\dev\acme\build\acme-cockpit.exe" /f
reg add "HKLM\Software\DisplayXR\WorkspaceControllers\acme-cockpit" /v DisplayName /t REG_SZ /d "Acme Cockpit (dev)" /f
reg add "HKLM\Software\DisplayXR\WorkspaceControllers\acme-cockpit" /v UninstallString /t REG_SZ /d "cmd /c exit 0" /f
displayxr-cli workspace list --json
reg delete "HKLM\Software\DisplayXR\WorkspaceControllers\acme-cockpit" /f   REM to unregister
```

A dev binary is subject to the provenance gate like any other component
(`plugin-discovery.md` §4.3): on an enforcing box an unsigned controller
exe needs the allowlist or `DXR_ALLOW_DEV_PLUGIN_PATHS`.

### macOS / Linux — manifest + package hooks

The manifest (schema above) is a plain file; the installer's only jobs are
to drop the binary somewhere stable and to write the manifest into a search
root. `acme-cockpit.json`:

```json
{
  "file_format_version": "1.0",
  "controller": {
    "id": "acme-cockpit",
    "binary": "/usr/libexec/acme-cockpit/acme-cockpit",
    "display_name": "Acme Cockpit",
    "vendor": "Acme",
    "version": "1.0.0",
    "uninstall_string": "",
    "supports_file_dialog": false,
    "actions": [ { "label": "Open Cockpit", "type": "controller:open" } ]
  }
}
```

- **Linux `.deb`:** ship the manifest as a package file at
  `/usr/share/displayxr/WorkspaceControllers/acme-cockpit.json` (root #3) and
  the binary under `/usr/libexec/<id>/` (or `/usr/bin`). No postinst is
  needed for registration; dpkg's own file removal unregisters it. Declare
  `Depends: displayxr-runtime` so the service exists. The binary must accept
  `--service-managed` (§ *Linux*) and read `DISPLAYXR_WORKSPACE_SESSION` /
  `DISPLAYXR_WORKSPACE_HOTKEY` from its environment.
- **macOS `.pkg`:** install the app bundle under `/Applications` and the
  manifest at `/Library/Application Support/DisplayXR/WorkspaceControllers/acme-cockpit.json`
  (root #3) with `binary` pointing inside the bundle
  (`/Applications/Acme Cockpit.app/Contents/MacOS/acme-cockpit`). A
  `postinstall` that writes the manifest is acceptable when the path must be
  computed; delete the manifest in your uninstall script.
- **Dev registration:** put the manifest in a build-tree directory and run the
  service with `XRT_WORKSPACE_CONTROLLER_PATH=<dir>` (root #1), or drop it in
  the per-user root #2 — it shadows a system-wide install of the same `id`.
  `displayxr-cli workspace list --json` shows what the service resolved.

### Conformance checklist

1. Registered key / manifest resolves: `displayxr-cli workspace list --json`
   lists the id with the right `binary`.
2. Hotkey spawn: with the default `Ctrl+Shift+Space` (or `displayxr-cli workspace set
   <id> --hotkey ctrl+shift+f9`), press it, the controller starts with `DISPLAYXR_WORKSPACE_SESSION=1` and, on
   POSIX, `--service-managed`; a second press dismisses it; `workspace launch
   <id>` starts it without the hotkey.
3. Lifecycle: killing the controller leaves the service running; the next
   hotkey press respawns it; `workspace set <id> --mode disabled` stops the
   service from spawning it.
4. Uninstall: Windows `<UninstallString> /S` exits 0 and leaves the runtime
   tree intact; on POSIX removing the package removes the manifest and the
   service no longer lists the id.
5. Event handling per § *Required runtime → controller event handling*.

The reference Android controller (`test_apps/workspace/workspace_controller_android`,
§ *Android workspace controllers*) is the in-tree example of the controller
side of the contract.

## Versioning

`Version` is informational. The compatibility contract between
runtime and workspace app is enforced by the OpenXR extension layer:
each workspace app declares the minimum runtime `XR_DXR_spatial_workspace`
spec_version it requires (typically in its README — the same
"Requires the DisplayXR runtime ≥ vX.Y.Z" covenant the standalone
demo repos state in theirs). When
that version is unavailable, the workspace app fails at
`xrCreateInstance` and the user sees a clean OpenXR error rather than
a runtime-crash mystery.

## Required runtime → controller event handling

Beyond registration, controllers consume the existing
`workspace_enumerate_input_events` poll for runtime → controller
notifications (`POINTER`, `KEY`, `SCROLL`, `FRAME_TICK`,
`FOCUS_CHANGED`, `WINDOW_POSE_CHANGED`; `POINTER_HOVER` is **no longer
emitted** — the runtime stopped raycasting in spec_version 22 (#370) and
the enum value survives only for wire compatibility). Two more
event types were added with the GH #227 modal-dialog work:

- `IPC_WORKSPACE_INPUT_EVENT_MODAL_OPEN` — a client just spawned a
  Win32 modal popup (file dialog, MessageBox, …). The recommended
  controller response is to drop the workspace swap chain from
  topmost / fullscreen to windowed, trigger
  `xrRequestDisplayModeDXR(XR_DISPLAY_MODE_2D_DXR)` for the focused
  client, dim its focus glow, and suspend cursor raycast hit-tests
  against it. Without these the dialog still works but z-order /
  focus-stealing UX is degraded.
- `IPC_WORKSPACE_INPUT_EVENT_MODAL_CLOSE` — the reverse transition.

Controllers that ignore both events get reduced UX (flat dialog over
a still-3D workspace) but the runtime side (re-parenting onto a
visible owner HWND, focus restoration) works regardless. Mechanism
spec: `docs/specs/runtime/modal-dialog-handling.md`.

How the service forwards the rest of the input to the content apps (and which keys the
controller keeps with `xrSetWorkspaceReservedKeysDXR`) is described per platform in
[workspace-input-routing.md](../../architecture/workspace-input-routing.md).

## What this contract is NOT

- **Not a plugin system.** The workspace app runs in its own process
  and talks IPC to the runtime via the public OpenXR extension. The
  runtime does not load any workspace app code.
- **Not a Windows-Service registration.** The runtime's service
  orchestrator (`displayxr-service.exe`) is the parent process; the
  workspace app is just a managed child. No SCM involvement.
- **Not coupled to `service.json`.** That file persists user
  preferences (lifecycle mode, preferred controller id). It is not the
  source of truth for which controllers are installed — the registry
  is.
- **Not a code-signing or trust mechanism.** Any installer with admin
  rights can register a workspace app. If trust gating is needed in
  the future, a separate signature verification step would gate
  enumeration; for now, registration is open.

## Workspace output is opaque

Workspace apps composite client tiles with per-pixel alpha against the
workspace's own background. Each client's projection layer flags
(`XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT`,
`XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT`) are honored at the
per-tile blit so transparent regions of one client tile reveal the
workspace background, not the desktop.

The workspace's **final atlas to the display processor is opaque** —
the workspace itself cannot present a transparent window to the
desktop. Standalone apps that want a transparent output window must
run outside workspace mode (using the in-process D3D11 compositor
with `XR_DXR_win32_window_binding::transparentBackgroundEnabled`).

This is not a temporary limitation; it is a deliberate consequence of
the multi-compositor pipeline. A transparent workspace output would
require punching the chroma-key trick through the combined atlas, which
would let any client paint an effective hole in the desktop — a
trust-boundary regression. Per-tile alpha against an opaque workspace
background covers the realistic use case (transparent window contents
inside a workspace) without that risk.

## Display mode authority

The workspace controller is the sole authority on display rendering mode
(2D vs 3D, tile layout) **for the clients it hosts**. App-driven attempts
to change mode from a workspace client are silently no-opped.

That authority does **not** extend past its own clients. A *standalone*
IPC client — one connected to the same service with no workspace active,
or alongside one — re-asserts its own mode on every weave submit
(`weave_force_3d_if_needed` in `comp_d3d11_service.cpp`), and nothing
arbitrates between the two. That is the hole tracked as
[#939](https://github.com/DisplayXR/displayxr-runtime/issues/939) and
decided in
[ADR-035](../../adr/ADR-035-service-owned-arbitration-single-pipeline-isolated-satellites.md).

**Enforcement (single point):** `oxr_api_session.c::oxr_xrRequestDisplayRenderingModeDXR`
returns `XR_SUCCESS` without state change when the calling session is a
workspace client (`sys->xsysc->info.is_service_mode && sess->compositor != NULL`).
`xrRequestDisplayModeDXR` is a thin wrapper and inherits the gate.
Headless bridge-relay sessions are exempt and may drive mode (they act
as mode controller on behalf of an out-of-process WebXR page).

**Non-enforcement (deliberate):** `xrEnumerateDisplayRenderingModesDXR`
continues to return the FULL mode list to workspace clients. Apps index
their local rendering-mode arrays by VENDOR-ASSIGNED `mode_index`
delivered via `XrEventDataRenderingModeChangedDXR` — filtering the
enumerator to `count=1` causes apps to read `renderingModeViewCounts[active_idx]=0`
and submit `view[1]` with zero orientation, triggering `XR_ERROR_POSE_INVALID`
at `xrEndFrame`. Authority is enforced by REQUEST-gating, not enumeration-filtering.

**Transition protocol (#234):** When the workspace decides to flip mode
(focus-adaptive, modal-open, qwerty V-toggle, vendor-initiated), the
workspace D3D11 compositor (`comp_d3d11_service.cpp::multi_compositor_request_mode_flip`)
broadcasts `XrEventDataRenderingModeChangedDXR` immediately and enters a
WAITING_ACK phase with a "curtain" that flattens the per-tile blit pass
to a uniform mono frame. Per-slot ack is detected at `compositor_layer_commit`
when a slot submits a projection layer whose extent matches the target
mode's `view_width_pixels` / `view_height_pixels`. Once all active IPC
slots have acked (or a fairness timeout fires), the DP / device state /
tile layout are flipped in lockstep; the curtain stays on through the
vendor's hardware transition (bounded by `get_hardware_3d_state` polling
plus a safety frame ceiling). Eliminates the historical raw-atlas glitch
visible to users on every IPC-mode flip.

## Future evolution

The live problem is not two *workspace* apps — it is a workspace
controller, a browser, a standalone IPC client, and the bridge all live
against one service at once. That is
[#939](https://github.com/DisplayXR/displayxr-runtime/issues/939), decided
in
[ADR-035](../../adr/ADR-035-service-owned-arbitration-single-pipeline-isolated-satellites.md)
(service-owned arbitration, one always-on pipeline, isolated satellites);
read that before designing against this section.

For the narrower case of two workspace apps coexisting (one user has the
DisplayXR Shell + a third-party cockpit installed simultaneously):

- Tray submenu grows a controller chooser ("Switch workspace
  controller →") that flips `service.json::workspace_binary` between
  registered ids.
- Runtime restart picks up the new selection on next boot.

Live-switching while the service is running is out of scope; the user
restarts the service via the tray.
