# DisplayXR Window Geometry (GNOME Shell extension)

Wayland deliberately never tells a client where its window sits on the desktop
— but windowed weaving needs exactly that: the lenticular interlacing phase is
anchored to the window's absolute panel position. The compositor (Mutter) is
the one component that authoritatively knows every window's global geometry,
so this extension publishes it over the session D-Bus for the DisplayXR
runtime to consume (`comp_vk_native_wl_geom` provider, runtime#817).

On X11 this is unnecessary — the runtime queries `xcb_translate_coordinates`
directly. This extension only matters for Wayland sessions with apps using
`XR_DXR_wayland_surface_binding`.

**Version 2 adds capture exclusion** — the GNOME equivalent of Windows'
`WDA_EXCLUDEFROMCAPTURE`. A process can ask for its own windows to be left out
of every off-screen stage paint (mutter ScreenCast `RecordArea`, screenshots)
while they keep drawing on screen. The Leia Linux display processor uses it to
capture the desktop *behind* a transparent 3D window, which is what removes the
double image and the halo and gives the rear depth budget a real background to
measure. Without version 2 the display processor refuses to capture and falls
back to silhouette intersection. Full contract:
`docs/specs/runtime/wayland-window-geometry.md` §6.

**Version 3 adds window placement** — `org.displayxr.WindowPlacement1`, one
method that moves a window of the *calling process* to a given logical
position, plus a `moving` flag on every published window. A Wayland client
cannot position itself, but a weaving window has to land on the interlace
lattice after a drag or the 3D shimmers, and only the compositor can put it
there. Without version 3 the runtime keeps whatever phase the window was
dropped on. Full contract:
`docs/specs/runtime/wayland-window-geometry.md` §7.

## Two entry points, one set of logic

GNOME Shell 45 changed how an extension is loaded. From 45 it is an **ES
module** (`import Clutter from 'gi://Clutter'`, `export default class extends
Extension`); before that — GNOME 40 to 44, which is what Ubuntu 22.04's GNOME
42 is — it is the **legacy importer** (`imports.gi`, a top-level `init()`),
and ESM syntax is a parse error there. Every mutter and Clutter API this
extension uses exists in both, so the only obstacle is the module system.

| File | Loaded by | What it is |
|---|---|---|
| `lib.js` | both | **All** of the logic: the three D-Bus objects, the capture-exclusion effect, the snapshot. |
| `extension.js` | GNOME 45+ | ~20 lines: imports `gi://…`, loads `lib.js`, subclasses `Extension`. |
| `extension-gnome42.js` | GNOME 40–44 | ~20 lines: `imports.gi`, loads `lib.js`, returns the service from `init()`. |

`lib.js` is shared verbatim because it contains **no `import` and no `export`
statement**, which makes it simultaneously a valid (side-effect-only) ES
module and a valid legacy GJS module. It cannot export in either idiom, so it
publishes itself on `globalThis` and takes the GI namespaces as an argument —
only the entry point knows which spelling its shell understands. CI compiles
it under both goals (`scripts/check_gnome_extension.py`), so that property
cannot quietly rot.

A GNOME extension directory holds exactly one `extension.js`, so **the
installer picks**: `scripts/linux/displayxr-gnome-extension-enable` reads
`gnome-shell --version` and, below 45, puts `extension-gnome42.js` in that
slot — in place for a user-writable install, or in a per-user *shadow* copy
(which GNOME prefers over the system one) when the files belong to root. On a
45+ shell it undoes that again, so a distribution upgrade repairs itself. Both
forms declare themselves in one `metadata.json`, whose `shell-version` is the
union `42`–`50`; CI asserts that list covers every release the `.deb` is
installed into.

## Install

Both Linux packages install it. Only GNOME Shell loads it, so it has no effect
on other desktops.

| Package | Installs to | Enabled for |
|---|---|---|
| `displayxr-runtime` `.deb` | `/usr/share/gnome-shell/extensions/window-geometry@displayxr.org/` | Every user, at their next GNOME login, by `/etc/xdg/autostart/displayxr-gnome-extension-enable.desktop`. It never re-enables the extension for a user who disabled it. |
| Tarball, `./install.sh` | `~/.local/share/gnome-shell/extensions/window-geometry@displayxr.org/` | The installing user, straight away (in their settings). |
| Tarball, `sudo ./install.sh --system` | `/usr/local/share/gnome-shell/extensions/window-geometry@displayxr.org/` | Every user at their next login, as for the `.deb`. |

**Then log out and back in.** A Wayland session cannot reload GNOME Shell, so
a newly installed extension, or a new version of an installed one, loads only
at the next login. Until then the runtime logs that the extension is installed
but not active, and falls back to display-scoped weaving (and, for
transparent apps on a 3D panel, silhouette intersection).

**On a pre-45 shell (Ubuntu 22.04 / GNOME 42) that is TWO logins, not one.**
The entry-point swap runs from `/etc/xdg/autostart`, which fires *after* GNOME
Shell has already loaded its extensions — so the first login after installing
still tries the ES module, logs a JS parse error, and leaves the extension
inactive; the swap it performs takes effect at the **second** login. Nothing is
wrong; log out and back in once more. (`displayxr-gnome-extension-enable
--install` does the swap up front if you would rather not spend the login.)

**How "enabled for every user" works, and why this way.** GNOME keeps the list
of enabled extensions per user (`org.gnome.shell enabled-extensions`). A dconf
system default for that key reaches only users who have never written it, and
anyone who has ever toggled an extension has, so for most people it would do
nothing. The package therefore runs
`/usr/lib/displayxr/bin/displayxr-gnome-extension-enable` at each GNOME login.
The script:

- acts **once per user**. After the first time it records a stamp in
  `~/.local/state/displayxr/` and does nothing more, so the extension is never
  re-added once the user has removed it, however they removed it;
- does nothing for a user whose `disabled-extensions` lists the UUID. That is
  GNOME's own record of "I switched this off";
- does nothing while the user has switched off all extensions
  (`disable-user-extensions`), and tries again at a later login;
- does nothing if an administrator has locked the key;
- writes the setting directly instead of calling `gnome-extensions enable`,
  because a running shell refuses to enable an extension it did not see at
  startup.

No dconf lock is involved. Users can always disable it.

To turn it back on after disabling it:

```bash
gnome-extensions enable window-geometry@displayxr.org   # then log out and back in
```

Manual install from this directory (development):

```bash
UUID=window-geometry@displayxr.org
mkdir -p ~/.local/share/gnome-shell/extensions/$UUID
cp extension.js extension-gnome42.js lib.js metadata.json \
   ~/.local/share/gnome-shell/extensions/$UUID/
# On GNOME 40-44 only, put the legacy entry point in the slot GNOME reads
# (or run displayxr-gnome-extension-enable --install, which does it for you):
#   cp extension-gnome42.js ~/.local/share/gnome-shell/extensions/$UUID/extension.js
# Log out/in (Wayland cannot hot-reload the shell), then:
gnome-extensions enable $UUID
# Updating an already-enabled copy: copy the files, then log out/in. A running
# shell keeps the old code until then (`gnome-extensions info $UUID` shows the
# version it loaded).
```

A copy in `~/.local/share` takes precedence over the system one, so a leftover
manual install shadows a packaged update. Remove it when switching to a
package.

Verify it's live:

```bash
gdbus call --session --dest org.displayxr.WindowGeometry \
  --object-path /org/displayxr/WindowGeometry \
  --method org.displayxr.WindowGeometry1.GetWindows
```

## Diagnostics (`DISPLAYXR_DEBUG=1`)

With `DISPLAYXR_DEBUG=1` in **the shell's** environment, the extension logs a
per-move placement line and, after each phase-snapped drag, one summary. The
summary includes a per-frame paint check that confirms each corrected position
was painted before the frame:

```
displayxr: drag lattice done — N compositor move(s), C corrected (largest P logical px), …; PAINTED on-lattice A frame(s), OFF-lattice B
```

The shell is started by the **systemd user manager**
(`org.gnome.Shell@*.service`), and that manager usually outlives a logout.
So `~/.config/environment.d/` is read only when the manager itself starts, and
editing it followed by logging out has no effect. Set the variable in the
running manager instead, then log out and back in:

```bash
systemctl --user set-environment DISPLAYXR_DEBUG=1
# log out, log in, drag, then:
journalctl --user -b -o cat /usr/bin/gnome-shell | grep displayxr
# check it reached the shell:
tr '\0' '\n' < /proc/$(pgrep -u "$USER" -xo gnome-shell)/environ | grep DISPLAYXR
# afterwards:
systemctl --user unset-environment DISPLAYXR_DEBUG   # then log out/in again
```

## D-Bus surface

**Rule: other apps' windows are read-only here.** Every member that changes a
window acts on the caller's own window only, and no member that controls
another app's window will be added — not even behind a flag. An app that must
act on other windows uses `XR_DXR_desktop_control` (ADR-056), which asks the
user through the RemoteDesktop portal. See the spec, §12.4. Since version 18
other apps' window **titles** go only to a caller authorised for them (the
DisplayXR runtime while the user's grant lasts); see version 18 below and the
spec, §12.5.

- Service `org.displayxr.WindowGeometry`, object
  `/org/displayxr/WindowGeometry`, interface `org.displayxr.WindowGeometry1`.
- `GetWindows() -> (s)`: JSON snapshot of all normal windows.
- `WindowsChanged(s)`: same JSON, emitted (coalesced per redraw) on any
  position/size/focus/lifetime change — except a move of a window in move
  sync, which is emitted at once (a coalesced emit reached the runtime only
  every other frame).
- Version 2: object `/org/displayxr/CaptureExclusion`, interface
  `org.displayxr.CaptureExclusion1` — `Exclude(u pid) -> (u windows)` (pid 0 =
  the caller; only your own PID), `Release(u pid)`, `GetState() -> (s)`. The
  exclusion lasts as long as the caller's bus connection, and `disable()`
  (including the lock screen) removes every effect.

- Version 3: object `/org/displayxr/WindowPlacement`, interface
  `org.displayxr.WindowPlacement1` — `MoveWindow(u pid, i x, i y) -> (b)`
  (only your own window; refused during a grab).
- Version 6, same interface: the **drag lattice** (#1609) —
  `GetPlacementCapabilities() -> (u)` (bit 0),
  `SetDragLattice(u pid, b extend, i cell, i minDx, i minDy, i maxDx, i maxDy, ai dx, ai dy) -> (b, i startX, i startY)`,
  `ClearDragLattice(u pid)`, signal `DragLatticeNeeded(u pid, i dx, i dy)`.
  During the caller's next compositor drag, every position is moved on to the
  nearest table entry before it is painted. See the spec, §8.
- Version 7, same interface: signal
  `DragLatticeDone(u pid, u moves, u corrected, u misses, u maxCorrection, u tables, b landedOnTable)`
  at the end of every drag that had a table. A table may now arrive
  mid-grab, and the next piece is requested ahead of the drag. Every window
  in the geometry snapshot gains `lattice_drop`. See the spec, §8.5.
- Version 9, no interface change: which table entry a drag move lands on.
  Instead of the plain nearest entry, a move lands on the entry that keeps the
  window closest to the drag line; it may lead or lag the pointer by up to
  6 device px to do so. `DISPLAYXR_LATTICE_NEAREST=1` in the shell's
  environment restores plain nearest, for A/B comparison. See the spec, §8.8.
- Version 9, same interface: **move sync** (#1748) — `EnableMoveSync(u pid) -> (b)`,
  capability bit 3 (value 8), GNOME 45+ only (the GNOME 40–44 entry point
  answers false and leaves the bit clear). While the caller's window is moved
  — by mutter's grab (title bar, Super+drag) or by the pointer drag below —
  its actor is painted only where the frame on screen was woven for: the
  runtime tags each commit with a 1x1 synchronised subsurface at the woven
  position, and the extension places the actor there before every paint. Such
  a window needs no drag lattice (`SetDragLattice*` refuses it), and the
  snapshot gains `move_sync`. The DisplayXR runtime registers by default
  whenever the extension offers it (`DXR_WL_MOVE_SYNC=0` opts out) and
  registers again whenever the extension comes back (a shell restart, a re-enable;
  the lock screen too before version 14). See
  the spec, §9. Measurement hook: `DISPLAYXR_STAMP_AUDIT=1` in the shell's
  environment, with the runtime's `DXR_WL_ORIGIN_STAMP=1` (which overwrites
  pixels — never in a real session).
- Version 9, same interface: the **pointer drag** —
  `BeginPointerDrag(u pid, u button) -> (b started)`, `EndPointerDrag(u pid)`,
  capability bit 2 (value 4). The extension moves the caller's window with the
  pointer while `button` is held, with no grab, and stops the moment the button
  is up. It exists because mutter's own move grab (`xdg_toplevel.move`) ends
  only on the release of button 1, so an app's right-button content drag kept
  following the pointer after the release. The drag table applies to it as to
  a compositor drag, and it is reported like one (`moving`,
  `DragLatticeDone`). See the spec, §8.9.
- Version 10, no interface change: the move-sync hold is **tag-gated**,
  capability bit 4 (value 16, only ever set with bit 3). `EnableMoveSync` is
  per process, but a window is now held only while a tag subsurface is
  *mapped*: a synced process that shows nothing woven (a browser on a 2D page)
  drags as a plain window, with no stall; a tag appearing mid-drag starts the
  hold then; a tag going away ends it on that frame, the actor snapping to the
  window. An app that always keeps its tag mapped (every in-process DisplayXR
  app) behaves exactly as with version 9. See the spec, §9.9.
- Version 11, no interface change: the snapshot says **which space its
  coordinates are in**. mutter has two monitor layout modes. In LOGICAL
  (fractional scaling; mutter 50's default) the stage is logical px. In PHYSICAL
  (Ubuntu 24.04 / GNOME 46 at an integer scale, out of the box) the stage
  *is* device px. There `monitor.scale` is 2 for a 3840x2160 monitor at 200 %,
  and its rect is still 3840x2160. The snapshot gains a top-level
  `layout_mode` (`"logical"` / `"physical"`) and `monitor.device_scale`, the
  factor that converts stage px to device px (the stage view's scale: the
  monitor scale in LOGICAL, 1 in PHYSICAL). A consumer must convert by
  `device_scale`, never by `scale`. Both are left out when they cannot be told
  (every monitor at scale 1, where the two modes agree). The drag-lattice
  choice and the stamp audit weigh device px by the same factor. The schema
  stays `version: 1`, because no field changed meaning. See the spec, §4.1.
- Version 12, no interface change: the move-sync tag is decoded against the
  window's **main surface found by its texture** (`MetaWindowActor.get_texture()`
  is the toplevel surface actor's content), no longer against the largest
  surface actor. Under libdecor-gtk — GLFW 3.4's and SDL2/SDL3's stock
  decorations on GNOME — the shadow subsurface is larger than the content, so
  versions 9–11 decoded every tag against the shadow, resolved nothing, and
  timed out on every title-bar drag (stale frames, visible 3D stutter; found
  on the LeiaSR OpenGL example). Apps that draw their own chrome, the test
  apps and the browser among them, were never affected. See the spec, §9.2.
- Version 13, new interface: the **workspace hotkey**,
  `org.displayxr.WorkspaceHotkey1` at `/org/displayxr/WorkspaceHotkey` —
  `Configure(s accelerator, s unit) -> (b pending)`, `Suspend(b, u timeoutMs)`,
  `GetState() -> (s)`, signal `Activated(u timestamp)`. A client hands the
  extension one global accelerator (GTK syntax) and, optionally, a systemd
  *user* unit. The extension grabs it with `Meta.Display.grab_accelerator`
  (Wayland and X11 GNOME alike), caches it in
  `$XDG_STATE_HOME/displayxr/workspace-hotkey.json` so it survives the client's
  exit and a shell restart, and emits `Activated` on every press. A press while
  the client's bus connection is gone also starts the unit and is handed back
  as `pending` by the client's next `Configure` (within 30 s). The DisplayXR
  service uses it for the workspace-controller launch chord: it pushes the
  combo from `service.json` and its own unit (`displayxr.service`), and since
  that service is socket-activated and exits when idle, the extension is what
  lets the chord start it. (A running controller gets the press forwarded by
  the service; `Activated` is informational for it.) Nothing is grabbed until
  a client configures — but when the set of workspace-controller manifests
  (`*/DisplayXR/WorkspaceControllers/*.json`, `/usr/share/displayxr/
  WorkspaceControllers/*.json`, …) differs from the one recorded at the last
  `Configure`, checked 5 s after enable and on any change in those
  directories, the extension starts the unit once so a freshly installed
  controller is armed without the service having run since. See
  `docs/specs/runtime/workspace-controller-registration.md` § Linux.
- Version 14, no interface change: the extension **stays enabled on the lock
  screen** (`"session-modes": ["user", "unlock-dialog"]`, displayxr-runtime#2071).
  Before it, GNOME disabled the extension at every lock — on a laptop, every
  suspend — so the bus name vanished and a weaving window that lived across
  the suspend lost its placement / phase anchor (seen once as inverted 3D
  after resume). On the lock screen the geometry snapshot, `WindowsChanged`,
  capture exclusion, window placement / move sync and the `WorkspaceHotkey1`
  object keep running; the workspace hotkey's **grab** does not — it is
  released while locked (a press there is never acted on, and the manifest
  bootstrap waits for the unlock) and re-taken on unlock (`GetState` reports
  `locked`). The extension draws nothing, so it adds nothing to the lock
  screen. The runtime additionally re-syncs whenever the bus name reappears
  (`wl_geom: publisher reappeared — re-syncing geometry (#2071)`), so an
  older extension still recovers a correct phase after unlock.
- Version 15, same `WindowPlacement1` interface: the caller's **own window
  state** — `SetKeepAbove(u pid, b above) -> (b ok)` (capability bit 5, value
  32), `ActivateWindow(u pid) -> (b ok)` (bit 6, 64), `SetMinimized(u pid, b
  minimized) -> (b ok)` (bit 7, 128). What an app does to its own window with
  EWMH on X11 and a Wayland client has no protocol for: keep it above other
  windows, bring it to the front with focus (from the background, minimized or
  another workspace), minimize and restore it. MoveWindow's gate and window
  choice (only your own window; the call must come from your own process);
  refused during a grab of that window or an extension pointer drag, and on the lock screen. Keep-above
  the extension set is undone when the caller's bus connection goes away and
  when the extension is disabled — never a user's own "Always on Top". No
  maximize: it fights an app that places its own window. Every window in the
  geometry snapshot gains `minimized` and `above`, so an app reads its window's
  state back, including what the user changed from the dock or the window menu
  (`WindowsChanged` follows both). See the spec, §11.
- Version 16, `WindowGeometry1`: `GetPointer() -> (s json)` — where the pointer
  is and what is under it: `{"version": 1, "x", "y", "layout_mode", "over":
  "window" | "desktop" | "shell" | "outside", "window": <a snapshot entry> | null,
  "window_type"}` (`window_type`: mutter's `Meta.WindowType` number). A Wayland
  client only learns the pointer while it is over its own surface, so an app
  could not answer "what is under my mouse?". The hit is what mutter's pick finds
  there, so stacking, a click-through window (empty input region) and shell UI on
  top count as they do for a click; the desktop background and a desktop-icons
  window (Ubuntu's) are `desktop`. `GetWindowAt(i x, i y) -> (s json)` answers the
  same for any stage point; a point on no monitor is `outside`. `GetAllWindows()
  -> (s json)` is `GetWindows`' snapshot with the app's dialogs and utility windows
  too, each with its `window_type`. Read-only, like
  `GetWindows`; while the screen is locked both answer only
  `{"version": 1, "locked": true}`. Every window entry gains `id` (mutter's window
  id: unsigned 64-bit, often above INT32_MAX — read it as int64 or double),
  `maximized` and `fullscreen`, and, for a transient window such as a popup menu,
  `parent_id`. See the spec, §12.
- Version 17, `WindowPlacement1`: **`ActivateWindow`'s focus policy.** It takes
  focus only when the user's latest key press or click went to the app and the
  user has not left it since (Alt+Tab, Super+H, the dock, a click elsewhere);
  the app minimizing itself through `SetMinimized` does not count as the user
  leaving, and a newly created window of the app earns nothing. Otherwise focus
  stays where it is, the window stays minimized if it was, and the reply is
  `false`; mutter flags the window as demanding attention if it is covered,
  minimized or on another workspace (GNOME shows "… is ready") — what GNOME
  does for any app that asks from the background. Version 15 took focus even while the user
  typed in another app. Not covered: an app summoned by a global shortcut while
  the user is in another app (the press is stamped on that app's window). Same
  method, no new capability bit. See the spec, §11.6.
- Version 18, `WindowGeometry1`: **window titles only for an authorised
  caller** — `SetTitleAccess(u pid, b allow) -> (b titles)`. Following the
  maintainer's direction on DisplayXR/displayxr-unity#389, the extension stops
  handing other apps' window titles to callers that have not been authorised.
  `GetWindows`, `GetAllWindows`, `GetPointer`, `GetWindowAt` and
  `CaptureExclusion1.GetState` put `title` in a window entry only for a bus
  connection that called `SetTitleAccess(0, true)`; for every other caller the
  key is absent (`""` still means an untitled window). `WindowsChanged` reaches
  every listener, so it never carries titles, and no caller gets a title while
  the screen is locked. `pid` names the caller (0 or its own PID, from the bus
  daemon); the access is for that one connection, is refused on the lock
  screen, and ends with `SetTitleAccess(0, false)`, with the connection or with
  the extension. The DisplayXR runtime asks for it on its desktop-control
  connection while the user's grant (`XR_DXR_desktop_control`) is GRANTED and
  hands it back when the grant ends. **Behaviour change:** a runtime older than
  this one never asks, so its desktop control sees no titles from this version
  (and its text-at-a-point reads, which find a window by its title, come back
  empty); an older extension simply has no `SetTitleAccess` and keeps giving
  titles to everyone. See the spec, §12.5.
- Version 19, no interface change: a window entry's `monitor` gains
  **`work_area`**, `[x, y, w, h]` in stage coordinates (the same space as the
  monitor's `x`, `y`, `w`, `h`): the part of that monitor that the top bar and a
  dock that stays visible leave to windows (mutter's work area, on the window's
  workspace). Absent when it cannot be told. An app that places its own window
  (the Unity plug-in's side-step steps into a corner, DisplayXR/displayxr-unity#399)
  uses it to keep the window out from under the top bar and the dock. A change
  of the work area alone (the dock switched to auto-hide or back) also emits
  `WindowsChanged`. Additive; the schema stays `version: 1`. See the spec, §4.2.
- Version 20, no interface change: every window entry gains **`hidden`**: `""`
  when the window can be seen, else why not: `"locked"` (the screen is locked),
  `"minimized"`, `"workspace"` (not on the active workspace) or `"covered"` (its
  frame rect (not the buffer rect, which holds a client-side shadow), clipped to its monitor, is under other apps' opaque windows, all
  but 2 % of it). Docks, the desktop, notifications, menus, tooltips,
  translucent windows, the app's own windows and the shell's own chrome (top
  bar, dash) never cover. A Wayland client cannot learn any of this; the
  DisplayXR runtime reads it for its own window so the lens goes 2D while a 3D
  window cannot be seen (ADR-062, DisplayXR/displayxr-runtime#2689).
  `WindowsChanged` is now also emitted on a restack, a workspace switch, the
  lock screen coming or going and a monitor change (coalesced, never per
  frame). Additive; the schema stays `version: 1`. See the spec, §4.3.
- Version 21, for an app with **several windows**. Until now a Wayland app
  could not tell which window entry is which of its windows, and every request
  went to "the caller's window" (focused, else largest). Additive throughout:
  - **`token`** in a window entry: a number 1..65535 the app itself puts on the
    window with a *token surface*, a 1x2 logical px `wl_subsurface` of the
    toplevel's own surface at `(token mod 256, token div 256)` from that
    surface's origin (the move-sync tag's mechanism; the tag is 1x1, so the two
    never mix, also under versions 9-20). Absent when the window carries none.
    The last token read stays while the surface is unmapped. **`tag`**: the
    window's `xdg_toplevel_tag_v1` tag where the shell has that protocol
    (mutter 49+) and the app set one.
  - **`z`**: the stacking order (index bottom to top among all window actors).
  - **`visible`**: the part of the frame rect that is on a monitor and under no
    other window, as `[x, y, w, h]` rects in stage coordinates; `[]` when
    nothing of it can be seen; absent when it cannot be told. Windows of the
    **same process** count as cover here, and there is no 2 % tolerance.
    `hidden` keeps its version 20 meaning (same-process windows do not cover).
  - **`WindowGeometry1.RefreshTokens() -> (b changed)`**: read the tokens again
    and emit `WindowsChanged` if one changed, for an app that mapped its token
    surface on a window that was already up.
  - **`org.displayxr.WindowPlacement2`** on `/org/displayxr/WindowPlacement`:
    `MoveWindow`, `SetDragLattice`, `SetDragLatticeAt`, `ClearDragLattice`,
    `BeginPointerDrag`, `EndPointerDrag`, `SetKeepAbove`, `ActivateWindow` and
    `SetMinimized` with a `u window` argument after `pid`: the token of the
    caller's window the request is for (0 = WindowPlacement1's choice). A token
    none of the caller's windows carries is refused; a token never reaches
    another process's window. Its `DragLatticeNeeded` / `DragLatticeDone`
    carry `u window, t id` after `pid`. `WindowPlacement1` is unchanged and
    both interfaces' signals are emitted. Capability bit 8 (256) says all of
    this is there.
  See the spec, §4.4.

Verify the extension survives the lock screen (version 14+): lock from another
terminal (`loginctl lock-session`) or a remote shell, then

```bash
gnome-extensions info window-geometry@displayxr.org | grep -E 'State|Version'   # ACTIVE, 14
gdbus call --session --dest org.displayxr.WindowGeometry \
  --object-path /org/displayxr/WindowGeometry \
  --method org.displayxr.WindowGeometry1.GetWindows    # still answers while locked
```

Verify capture exclusion is live:

```bash
gdbus call --session --dest org.displayxr.WindowGeometry \
  --object-path /org/displayxr/CaptureExclusion \
  --method org.displayxr.CaptureExclusion1.GetState
```

Inspect the workspace hotkey (version 13+):

```bash
gdbus call --session --dest org.displayxr.WindowGeometry \
  --object-path /org/displayxr/WorkspaceHotkey \
  --method org.displayxr.WorkspaceHotkey1.GetState
```

Schema and coordinate-space notes are documented at the top of
`extension.js` and in `docs/specs/runtime/wayland-window-geometry.md`.

## Packaging (for distributors — including vendor runtime packages)

This extension is a **shared asset, not a DisplayXR-private component**: it
reports window rectangles and knows nothing about weaving, lenses, or any
runtime, so a **vendor SDK runtime package may ship it** (that runtime needs
the same geometry to serve its own non-DisplayXR apps). The full contract is in
[`docs/specs/runtime/wayland-window-geometry.md`](../../../docs/specs/runtime/wayland-window-geometry.md)
§4; the short version:

- **Keep the identifiers.** UUID `window-geometry@displayxr.org`, bus name
  `org.displayxr.WindowGeometry`, interface `org.displayxr.WindowGeometry1`.
  The prefix names who defines the schema, not who ships it. Renaming forks
  the ecosystem.
- **Exactly one installed owner** — a D-Bus well-known name is singly owned, so
  a second publisher binds nothing and silently strands consumers. Any package
  shipping this extension `Provides:` the virtual package
  `displayxr-window-geometry-publisher` and declares `Provides:` +
  `Conflicts:` + `Replaces:` on `displayxr-window-geometry-publisher-gnome`.
  Consumers depend on the generic name rather than on any vendor's package; a
  publisher for another compositor (KWin) uses its own suffix and installs
  alongside.
- **Ship the whole file set** — `metadata.json`, `lib.js` and **both** entry
  points (`extension.js`, `extension-gnome42.js`) — and select between them by
  the running shell's version, as described under *Two entry points*. Shipping
  only the ES module silently drops every pre-45 desktop; shipping only the
  legacy one drops every 45+ desktop.
- **Install system-wide** to
  `/usr/share/gnome-shell/extensions/window-geometry@displayxr.org/` (the
  per-user path above is for manual dev installs). Enabling is still per user.
  A dconf default for `org.gnome.shell enabled-extensions` reaches only users
  who never set that key. The runtime `.deb` enables it at each user's login
  instead, as described under *Install*.
- **Schema is additive within a version.** Add fields freely; bump `version` in
  the payload only when the *meaning* of an existing field changes (e.g.
  logical → physical pixels). Consumers refuse a version they don't understand
  and fall back to display-scoped rather than weave at a wrong phase.
- **No reverse dependency** — keep it pure GNOME Shell JS, with no import from
  or dependency on DisplayXR or any vendor stack.

## Constraints

- **On 22.04, an X11 session is the recommendation anyway, and this extension
  is not what fixes that.** GNOME 42 predates `wp_fractional_scale_v1`, so a
  native-Wayland client on a scaled 22.04 desktop cannot present a buffer at
  its device extent; the runtime sees buffer ≠ device extent and degrades the
  session to flat 2D rather than weave into a resample (runtime#1595). This
  extension supplies the *position*, which is a different missing piece — it
  cannot make a resampled surface 1:1. On X11 none of this applies, and the
  runtime reads the geometry itself.
- Coordinates are logical pixels; windowed weaving requires monitor scale 1.0.
  The provider reports the scale, and at anything other than 1.0 the runtime
  **refuses** the rect and stays display-scoped rather than weave at a phase it
  knows is wrong (runtime#1557) — the compositor also resamples the surface at
  non-unit scale, which destroys an interlace regardless of phase.
- GNOME Shell versions 42–50 (`shell-version` in `metadata.json`), covering
  every supported release: **Ubuntu 22.04 (GNOME 42), 24.04 (GNOME 46) and
  26.04 (GNOME 50)**. Validated live on GNOME 50.1 / Ubuntu 26.04
  (runtime#817). **The GNOME 42 path is not hardware-validated yet** — the APIs are all present in mutter 42.9 and the
  form is syntax-checked in CI, but nobody has watched it run; see
  *Validating on GNOME 42* below. A newly installed extension, or a newly
  selected entry point, is only picked up at the next login — Wayland cannot
  restart the shell.
- The entry-point swap happens at login, from `/etc/xdg/autostart`, which runs
  *after* GNOME Shell has already loaded its extensions. So the first login
  after installing on a pre-45 shell logs a JS parse error (the shell tried the
  ES module) and the extension is inactive; the swap it makes takes effect at
  the second login. Same "log out and back in" story as any other install here,
  one login later.
- Runtime matches windows by PID → works for in-process apps; IPC/service
  mode needs the client PID plumbed (tracked in runtime#817).

## Validating on GNOME 42

No CI machine and no dev box here runs GNOME 42, so this is the by-hand pass
that an Ubuntu 22.04 box (Wayland session) has to go through. Steps 4 and 5 are
the ones that prove the two non-obvious mechanisms actually work on mutter 42,
rather than merely loading.

1. Install the `.deb`, log out, log back in, log out and back in once more
   (the first login is when the autostart script swaps the entry point; see
   *Constraints*).
2. `gnome-extensions info window-geometry@displayxr.org` — state `ACTIVE`, and
   `journalctl --user -b -u org.gnome.Shell@wayland` free of JS errors from the
   extension.
3. Geometry:
   `gdbus call --session --dest org.displayxr.WindowGeometry --object-path /org/displayxr/WindowGeometry --method org.displayxr.WindowGeometry1.GetWindows`
   returns JSON listing the open windows with plausible `frame`/`buffer`
   rectangles, and they change as a window is dragged.
4. Capture exclusion — the measurement that proves the trick:
   have a process call `CaptureExclusion1.Exclude(0)`, then
   `gdbus call --session --dest org.displayxr.WindowGeometry --object-path /org/displayxr/CaptureExclusion --method org.displayxr.CaptureExclusion1.GetState`
   and read `paints`. **`skipped` must be non-zero** (and growing while
   something records the screen area) with `onscreen` also growing: that is the
   off-screen paints being dropped while the on-screen ones are forwarded. A
   `skipped` stuck at 0 means the `before-paint`/`after-paint` bracket is not
   the discriminator it is on 45+, and the exclusion silently does nothing.
   The window must stay visible on screen throughout.
5. Placement: `WindowPlacement1.MoveWindow(0, x, y)` returns `true` and the
   window moves, and returns without moving while the window is being dragged.
