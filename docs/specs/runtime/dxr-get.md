# dxr-get — fetch, verify, install and remove DisplayXR components

Epic [#2702](https://github.com/DisplayXR/displayxr-runtime/issues/2702) · P1 [#2704](https://github.com/DisplayXR/displayxr-runtime/issues/2704) · P2 [#2705](https://github.com/DisplayXR/displayxr-runtime/issues/2705) · [ADR-064](../../adr/ADR-064-component-catalog-and-third-party-trust.md) steps 2, 3 and 5 (Linux, [#2961](https://github.com/DisplayXR/displayxr-runtime/issues/2961)) · catalog: [component-catalog.md](component-catalog.md)

`dxr-get.exe` is the install engine of the DisplayXR Catalog. It reads the signed catalog,
works out what a component needs, downloads and verifies it, runs the installers in order,
and records what it installed. Its first user is the DisplayXR Browser installer, which calls
it to bring in a missing or too-old runtime.

It is a small standalone executable (`src/xrt/targets/get/`, links nothing from the runtime),
so any installer can embed it and run it on a machine that has no DisplayXR yet. On Windows
(`dxr-get.exe`, static CRT) the runtime installer installs it into the runtime directory; on
Linux (since ADR-064 step 5) the runtime `.deb` installs it as
`/usr/lib/displayxr/bin/dxr-get` (and `/usr/bin/dxr-get`), and the tarball as `bin/dxr-get`.
macOS has no engine yet. § Linux has what differs there.

The code:

| File | What it holds |
|---|---|
| `get_core.c` | every decision: the catalog model, the plan, compatibility, signer delegation (Authenticode subject or Ed25519 key), the inventory. No operating-system calls. Unit-tested on every platform (`tests/tests_get_catalog.cpp`) |
| `get_sig.c` | the detached Ed25519 signature of a Linux asset, streamed (portable; same tests) |
| `get_main.c` | the verbs and the order of work, the same on every platform |
| `get_os.h` | the platform interface: elevation, the download cache, receipts, serials, who signed a download, the installer, the service |
| `get_os_win.c`, `get_http_win.c`, `get_verify_win.c`, `get_detect_win.c` | Windows: the registry, WinHTTP, Authenticode, the `exe` installers, the service |
| `get_os_posix.c`, `get_store_posix.c`, `get_http_curl.c`, `get_verify_posix.c`, `get_detect_posix.c` | Linux: root, `/var/cache` and `/var/lib`, libcurl, `apt-get`, dpkg (`tests/tests_get_posix.cpp` covers the store) |

## Commands

```
dxr-get [--catalog <url|file>] plan --for <item> | --default [--min-runtime X.Y.Z] [--json]
dxr-get [--catalog <url|file>] ensure-for <item> [--min-runtime X.Y.Z] [--yes] [--no-start-service]
dxr-get [--catalog <url|file>] install <item>... | --default [--yes] [--json] [--no-start-service]
dxr-get [--catalog <url|file>] fetch <item> [--out <dir>]
dxr-get [--catalog <url|file>] detect [--json]
dxr-get [--catalog <url|file>] catalog
dxr-get [--catalog <url|file>] list [--json]
dxr-get [--catalog <url|file>] outdated [--json]
dxr-get list --installed [--json]
dxr-get uninstall <id>... [--json] [--no-start-service]
dxr-get [--catalog <url|file>] terms <prerequisite name> [--json]
dxr-get [--catalog <url|file>] vendor-setup <id>
```

`ensure-for` and `install` also take `--accept-license <name>=<sha256>` (repeatable),
`--front-end <name>` and `--accepted-by <DOMAIN\user>` (a hint, recorded apart as
`ClaimedBy`): § Third-party licence acceptance.

Every verb also takes `--log-pipe <token>` (§ --log-pipe).

**On Windows the command line is read as UTF-16** (`GetCommandLineW`) and handled as UTF-8, so a
`--catalog` or `--out` path outside the ANSI code page works (Linux takes `argv` as it is). An argument that holds a control
character is refused (§ --log-pipe).

Options for callers that are themselves installers:

| Option | Verbs | Meaning |
|---|---|---|
| `--again` | `install`, one item | run the item's installer again although it is current: the same verified package over itself, elevated like any install. Never a downgrade (40), never the runtime, nothing but the named item |
| `--no-runtime` | `plan`, `ensure-for`, `install`, `list` | never install or upgrade the runtime itself. § The runtime installer |
| `--assume-runtime X.Y.Z` | `list`, `plan` (accepted by `ensure-for` and `install` too) | answer as if runtime `X.Y.Z` were installed, whatever the machine has |
| `--assume-abi <class>=<major>` | with `--assume-runtime` | the assumed runtime implements that major of that class ABI. Repeatable |
| `--default` | `plan`, `install` | stands in for the item: the catalog's recommended set plus hardware matches. § install --default |
| `--update-prerequisites` | `install <item>...` | also update a present prerequisite of which the catalog has a newer public build. Usage error (2) with `--default`, `--again` or another verb. § Updating a present prerequisite |
| `--no-probe` | any | never download or start a catalog `probe` detect program; detection uses the other rules only. § The probe rule |
| `--probe` | `list`, `outdated` | run the `probe` detect program as well (they do not by default; `plan`, `ensure-for`, `install` and `detect` do). § The probe rule |

`<item>` is a catalog id (`dxr-get list` shows them) or one of an item's `aliases`. The
schema-1 names `runtime`, `leia_plugin` and `browser` keep working, with either schema.

The human-readable log goes to stderr. stdout carries only results: the plan, the `fetch`
path, `detect`, `catalog`, `list`, `outdated` and the `--json` documents.

| Verb | Needs the catalog | Needs elevation | What it does |
|---|---|---|---|
| `plan --for X` | yes | no | prints what `ensure-for X` would do. Changes nothing |
| `ensure-for X` | yes | when something must be installed | installs what X **needs**, not X itself |
| `install X` | yes | when something must be installed | installs X **and** what it needs |
| `install --default` | yes | when something must be installed | installs the recommended set and the hardware matches |
| `fetch X` | yes | no | downloads and verifies X's installer, prints its path |
| `detect` | yes | no | shows the monitor EDID ids and which items' detect rules match |
| `catalog` | yes | no | prints the catalog document as fetched |
| `list` | yes | no | every catalog item with its installed version and state |
| `outdated` | yes | no | the items whose installed version is behind the catalog's |
| `list --installed` | **no** | no | the install receipts on this machine |
| `uninstall <id>` | **no** | yes | removes an item that `dxr-get` installed |
| `terms <name>` | yes | no | fetches the licence text of an external prerequisite, checks it against the catalog's hash, prints it (§ Third-party licence acceptance) |
| `vendor-setup <id>` | yes | **must not be elevated** | downloads a vendor's own installer from the vendor, checks it and opens it (§ A vendor's own installer). Windows only |

### ensure-for

This is what installers call. It makes sure the prerequisites of item `X` are present, then
stops. It does not install `X` itself (the caller is doing that), and it is not an updater.

- **Runtime.** Installed if it is missing or older than the floor. The floor is
  `--min-runtime` when given, else `X`'s own (`requires` kind `runtime`, or `runtime.min`).
  It is raised to the floor of every other item this pass installs.
- **Items `X` requires** (`requires` kind `item`). Installed if missing or below the stated
  floor, before anything that needs them. They are not brought to the catalog's version
  when they already satisfy the floor.
- **External prerequisites of `X`** (`requires` kind `external`). Detected with the catalog's
  rules and reported as present or missing. One that carries its own installer asset is
  installed when it is absent. A present one is left alone, unless the entry's `replace`
  rule says the copy is an edition the catalog replaces (§ Replacing an existing
  prerequisite): then its installer runs too, before `X`.
- **Hardware items.** Any other item whose `detect` rules match this machine with **high**
  confidence (§ Detection) is installed if missing. It is also brought to the catalog's
  version when the runtime is being installed or upgraded in the same pass, because the
  catalog's pins are an ABI-matched set. Today that is the Leia display plug-in on a Leia
  panel. A hardware item that cannot be installed never fails the pass.
- **Order.** Everything is downloaded and verified first. Then the DisplayXR service and its
  satellites (`displayxr-conversion-host`, `displayxr-tracking-host`) are stopped, the
  installers run (the runtime first, then prerequisites before what needs them), and the
  service starts once at the end.
- **Starting the service.** Through the user's `explorer.exe`, so it runs at Medium integrity
  (#1478). `--no-start-service` skips this, for a caller that restarts the service itself
  (the bundle). A plan that installs only applications does not stop or start the service.

### install

`install X` is `ensure-for X` plus `X` itself: the same prerequisites in the same order, then
`X`, brought to the catalog's version. It never reinstalls or downgrades `X` when `X` is
installed at or above the catalog's version. Hardware detection plays no part: only what `X`
requires is installed with it.

**A current `X` with a missing prerequisite.** When `X` is current but an external prerequisite
it needs is **missing** and installable (typically its licence was declined in a setup program,
which installed `X` without it), `install X` installs **that prerequisite only**, through the
licence gate like any other run (exit 44 until `--accept-license`). This is what "accept it later
in the Dashboard or with `displayxr-cli catalog install`" relies on. It never *replaces* a
present copy on the way (an edition the catalog replaces is replaced only when `X` itself is
installed or updated), and `install --default`, `ensure-for` and `plan` are unchanged. It is
told apart from "nothing to do": the plan carries **`prerequisites_only: true`**, the result
word is **`prerequisite_installed`** (`prerequisite_installed_unrecorded` with exit 45), and
the exit code is 0 as for any install. `list --json` plans each row the same way, so a current
item's row shows that prerequisite with `action: "install"` (and `needs_acceptance`), which is
what the Dashboard's **Install <prerequisite>** button reads.

### install --default

For a bundle or a setup program that has no component page of its own. One call installs:

- every item the catalog marks `recommended` (the open conversion provider), and
- every item whose `detect` rules match this machine with **high** confidence (the display
  processor for the panel that is attached),

each with what it requires, in the usual order. The runtime item itself is never part of the
set; it is installed or upgraded only as a prerequisite, and not at all with `--no-runtime`.

Every candidate is judged alone first. One that cannot be installed here (not compatible with
the runtime, nothing fetchable, needs a runtime upgrade that `--no-runtime` forbids) is listed
in the plan as skipped, with the reason, and **does not fail the rest**: the exit code is 0
when everything that could be installed was. Skip-if-current applies to each item, so a
second run downloads nothing. With no connection the result is the offline one (exit 10, what
was skipped, the command to run later). A schema-1 catalog has no `recommended` flag, so on
the fallback only hardware matches are selected. A `research: true` item (the model builder,
component-catalog.md § Item) is never in the set, nor in an `ensure-for` hardware pass, even
if its entry carries `recommended` or a matching `detect` rule: it installs only when named.

`plan --default [--json]` prints the same plan without installing. `install … --json` prints
the plan as JSON instead of text, for both forms of `install`.

### Several items

`install` and `uninstall` accept several items on one command line, so that a front end asks
for elevation once (`displayxr-cli catalog`). **One item is the verb as it always was: its
stdout, its messages and its exit code are unchanged.** What follows applies only when two or
more are given (at most 32). The other verbs still take one.

- **Order.** The items are handled one after the other, in the order given.
- **Each is judged alone.** Every item gets its own plan, made when its turn comes, so it sees
  what the items before it installed (skip-if-current applies to each). Its verdict is the
  single-item verb's, in the same order: 41, nothing to do, 50, 40, then the plan runs. One
  that cannot be installed or removed is reported and skipped, and **the rest proceed**.
- **Exit code:** the first item exit code that is not 0, in the order given; 0 when none failed.
- **Unchanged:** `--no-runtime` (it applies to every item), receipts (one per installed item,
  written as each finishes), the trust rules, downloads, and the service being stopped and
  started around each item that needs it.
- **Messages.** The single-item messages, and one line per item when it ends:
  `result: <id>: <exit code> <word>`. The word is `installed`, `prerequisite_installed` (the item
  was current; only a missing prerequisite was installed, § install), `installed_unrecorded` /
  `prerequisite_installed_unrecorded` (exit 45), `nothing_to_do`, `incompatible`,
  `needs_acceptance`, `needs_elevation`, `not_fetchable` or `failed` for `install`, and `uninstalled` or
  `not_uninstalled` for `uninstall`. A front end that cannot read the exit code of each item
  (an elevated run) reads these lines from `--log-pipe`.
- **`--json`.** One document, printed at the end, instead of one per item:

```json
{"exit":41,"items":[
  {"id":"open-conv","exit":0,"result":"installed","plan":{"for":"open-conv","schema":2,"gate":0,"actions":[…]}},
  {"id":"leia-sr","exit":41,"result":"incompatible","plan":{"for":"leia-sr","gate":41,"gate_reason":"…","actions":[…]}}]}
```

  For `install`, `plan` is the item's single-item `--json` document. For `uninstall`, each entry
  is the single-item object (`{"id","result","exit","detail"}`).
- **Offline.** The catalog is read once, before the first item: exit 10 with the offline
  document, as for one item, and nothing is attempted.
- `install --default` takes no items, as before.

### --log-pipe

`--log-pipe <token>` also sends every message `dxr-get` writes to stderr to a **named pipe the
caller owns**: `\\.\pipe\dxr-get-log-<token>` on Windows, the FIFO `/tmp/dxr-get-log-<token>` on
Linux (§ Linux has the checks the engine makes before writing to it). It exists for a front end
that started `dxr-get` elevated and has to read each item's result from it.

`dxr-get` takes **no path to write a log to**. It may be running elevated on a command line
that came from a process that is not, so anything the caller could aim would be an elevated
write to a place the caller chose. With the pipe, the elevated process writes to no file:

- **The token is 32 lowercase hex digits and nothing else.** Anything else is a usage error
  (exit 2). `dxr-get` builds the pipe name itself, so it always lies in the named-pipe
  namespace and can never name a file, a device or a directory.
- **The caller creates the pipe**, under a random token, before it starts `dxr-get`, and reads
  it while `dxr-get` runs. `dxr-get` only connects. What it opened must be a pipe.
- **The caller cannot impersonate `dxr-get`** through it: the pipe is opened with an anonymous
  impersonation level (`SECURITY_SQOS_PRESENT | SECURITY_ANONYMOUS`).
- **A write waits at most 2 seconds.** A reader that stops reading costs one such wait; the
  channel is then closed and the run goes on with stderr only. No unbounded wait.
- When nothing listens on the pipe, one message says so and the run goes on with stderr only.
- stdout (the plan, the `--json` documents) is not copied to it.
- Nothing `dxr-get` logs is a secret: it handles no credentials, keys or tokens.

**Control characters.** An argument that holds an ASCII control character (0x00-0x1F, 0x7F) is
a usage error, exit 2, before anything else is done: a line feed in an item id would otherwise
put a second, forged `result:` line into what the front end reads. And in everything
`dxr-get` logs, to stderr and to the pipe, a control character other than the line feed and the
tab is replaced by `?`, whatever text it came from (an argument, the registry, a catalog).

The code is `src/xrt/targets/get/get_log_channel.h` (the writer; header only, so the unit
test's stand-in engine uses the same code) and, for the reader, `cli_catalog_os.c`.

### plan

`plan --for X` prints the `ensure-for X` plan. The text form has one line per component,
including the ones that need nothing:

```
DisplayXR Runtime: 2.64.0 is too old -> update to 2.70.0 (47.7 MB)
Leia SR display processor: 2.23.0 is installed and is the catalog's version -> not downloaded
Prerequisite MISSING: Handco Tracking Service (needed by handco.hands). DisplayXR does not install it; get it from https://…
Total download: 47.7 MB
Already downloaded: 12.0 MB, still to fetch: 35.7 MB
```

`--json`:

```json
{"for":"browser","schema":2,"gate":0,"total_size":50034808,"total_download":50034808,
 "actions":[
  {"component":"runtime","installed":"2.64.0","state":"too_old","required":">=2.66.8","target":"2.70.0",
   "size":50034808,"id":"runtime","kind":"item","action":"upgrade","current":false,"download":50034808},
  {"component":"leia_plugin","installed":"2.23.0","state":"ok","target":"2.23.0","size":31457280,
   "reason":"detected: display EDID 44048/16711 DELL_8K32 (high confidence)",
   "id":"leia-sr","kind":"item","action":"none","current":true,"hash_match":true,"download":0}],
 "prerequisites":[{"name":"Handco Tracking Service","for":"handco.hands","met":false,"installable":false,"info_url":"https://…"}]}
```

| Field | Meaning |
|---|---|
| `gate` | `0`, `40` (a needed component cannot be had) or `41` (not compatible). `gate_reason` says why. `ensure-for` and `install` exit with it |
| `total_size` | bytes of every asset the plan would install |
| `total_download` | the same, minus what the download cache already holds |
| `actions[].component` | the schema-1 name of the item (its first alias, else its id); for an external prerequisite, its name |
| `actions[].state` | `ok`, `missing`, `too_old`, `not_fetchable`, `incompatible` |
| `actions[].action` | `none` (nothing to do), `install`, `upgrade`, `reinstall` (same version, another build), `skip` (cannot be installed) |
| `actions[].current` | installed at exactly the catalog's version |
| `actions[].hash_match` | present when a receipt exists for the installed version: whether the installed asset's SHA-256 equals the catalog's |
| `actions[].download` | bytes still to fetch for this action; `0` when nothing is downloaded |
| `actions[].kind` | `item`, or `external` for a prerequisite's own installer. An external action that replaces a present copy has `state` `too_old`, `action` `upgrade`, `installed` = the copy's version, and its `reason` says so |
| `prerequisites[]` | every external prerequisite, met or not, whether it carries an installer, `replaceable` and `action` (as in `list`, below) |

**The action objects are flat, and `component` is their first key.** Deployed installers scan
this output with a string search, from `"component":"` to the first `}`, and read `state`,
`target` and `size` from that span (the DisplayXR Browser installer does). New fields are
added after the schema-1 ones, and nothing is ever nested in an action. A unit test
reproduces that scan.

### Skip-if-current

An item installed at the catalog's version is not downloaded again. The check is the
installed version (read the way the catalog says, § Receipts) against the asset's version,
and, when a receipt exists for that version, the receipt's SHA-256 against the asset's.

| Installed | Receipt hash | `ensure-for` | `install` |
|---|---|---|---|
| older than the floor | any | upgraded | upgraded |
| satisfies the floor, older than the catalog | any | left alone | upgraded |
| equal to the catalog | equal, or no receipt | not downloaded | not downloaded |
| equal to the catalog | **differs** | left alone | re-installed (`action: reinstall`) |
| newer than the catalog | any | left alone | left alone (never downgraded) |

A download that is already in the cache is not fetched again either; see § Downloads.

### list, outdated

`list` shows every item of the catalog whose class this build knows: id, class, installed
version, the catalog's version and a state (`not_installed`, `current`, `outdated`, `newer`,
`rebuilt` = same version but another build than the receipt records, `installed` = present
but the catalog has no build to compare with). It includes components that were installed by
their own installers, because the installed version is read from the machine, not from a
receipt. `outdated` is the same list filtered to `outdated` and `rebuilt`. Both exit 0.

`--json` gives `{"schema":2,"items":[…]}` or `{"schema":2,"outdated":[…]}`. One call answers
a setup page: no second fetch is needed for detection, sizes or compatibility.

| Field | Meaning |
|---|---|
| `id`, `name`, `class`, `registered_id`, `publisher`, `tier` | from the catalog item |
| `installed`, `available` | the installed version and the catalog's, or null |
| `state` | as above |
| `installable` | the catalog has a signed Windows build of it |
| `receipt` | `dxr-get` installed it |
| `can_uninstall` | `uninstall <id>` has a command to run: there is a receipt and it recorded an uninstall command. `false` with `receipt: true` is an item installed from a catalog entry that names no `uninstall` rule (every schema-1 item): `uninstall` refuses it with exit 43. A front end offers removal only when this is `true`, and treats a list without the field (an older engine) as `false` |
| `listing` | for a link-out: where to get it |
| `summary` | the catalog's one-line description, when it has one |
| `aliases` | other names the item answers to (the schema-1 name). Always an array |
| `recommended` | the catalog's flag; always `false` for a `research` item |
| `research`, `badge` | `research` is the catalog's flag (`false` when absent); a research item also carries `badge`: `"Research preview (non-commercial)"`, and its `detected` is always `none` |
| `detected` | `high`, `low` or `none`: the best confidence among the item's detect rules that match this machine. `evidence` says what matched |
| `size` | bytes of the item's own asset |
| `download` | bytes `install <id>` would still fetch **for this item**: its asset plus the installer assets of its external prerequisites that are absent or replaced (`action` `install` / `update`), minus what the download cache holds. `0` when nothing would be installed, **and** when everything is already in the cache. The runtime and other required items are not included; they have rows of their own |
| `install_size` | the same installers as `download`, with the cache **not** deducted: the bytes of every installer `install <id>` would run for this item (its asset plus the assets of its external prerequisites that are absent or replaced). `0` when nothing would be installed. It is `plan --for <id>`'s `total_size` less the runtime and other items, and what a front end shows when `download` is `0` but the item is not installed: `size` alone leaves a prerequisite's installer out |
| `compatible` | whether `install <id>` would be allowed by the runtime range and class ABI rules (§ Compatibility gating). `incompatible_reason` is the message when it is not |
| `prerequisites` | one entry per external prerequisite: `name`, `met`, `installable` (it carries its own installer), `replaceable`, `action`, `info_url`, and `terms_url`, `terms_sha256`, `terms_size` (the licence of the build its installer lays down; https only, only on an entry with an asset), `terms_accepted` (that exact text is accepted on this machine or on this command line) and `needs_acceptance` (its installer would run and its licence is not accepted). The plan text says "<item> requires accepting <name>'s licence: <url>" for such a step (or "<name>'s licence must be accepted" when the item and the prerequisite share the name) |
| `prerequisites[].vendor_setup` | `{id, vendor, version, size, after}`: the prerequisite is missing and `vendor-setup <id>` can open its vendor's own installer (§ A vendor's own installer). `size` is in bytes; `after` is one line on what the user still does, when there is something. Only present when this engine would run it. `installable` stays `false` and `action` `none`: no install includes it, and its size is in no total |
| `prerequisites[].update` | `{installed, available, installed_build, available_build, incomplete, size, download, needs_acceptance}`: the prerequisite is present and the catalog has a newer public build (§ Updating a present prerequisite). `installed` and `available` are for a person (`0.5.2-rc6`), the `_build` pair is whole. `incomplete`: an update was started here and never verified. `size` and `download` are its own installer's and in no total; `needs_acceptance` is about this update. Absent when there is nothing to offer. `action` stays `none` and the item's `state` is unchanged |
| `needs_acceptance` | top level: some step of the plan waits for a licence acceptance |
| `prerequisites[].replaceable` | the copy on this machine is an edition the catalog replaces (§ Replacing an existing prerequisite), whether or not this install would do it |
| `prerequisites[].action` | what `install <id>` does with it: `install` (absent; its installer runs before the item's), `update` (present and replaceable; its installer runs before the item's), `keep` (present and replaceable, kept by `KeepExistingPrerequisites`), `none` (present and kept, no installer of its own, or the item is current so nothing is installed). An engine from before this field sends none; read it as `none` |

`compatible` is judged the way `install` judges it, so by default a runtime that is too old
for the item is not a reason: `install` would upgrade it. With `--no-runtime` or
`--assume-runtime` the runtime is taken as fixed, and an item that needs a newer one is not
compatible. The fields that existed before these were added are unchanged.

`list --installed` reads the install receipts. It needs no catalog and no network. `--json`
gives `{"installed":[…]}` with `id`, `name`, `class`, `publisher`, `version`, `installed`,
`source_url`, `sha256`, `install_time`, `can_uninstall` and `uninstall_command`.

`version` is what the receipt recorded at install time. `installed` is what is on the machine
now, read from the place the receipt says the component keeps its version: the version string,
or `null` when that value is gone. A component removed by its own uninstaller leaves its
receipt behind, so `null` means "there is a receipt and the component is not installed". A
receipt that does not record where the version is kept has no `installed` field: nothing was
checked. A front end must not show a row whose `installed` is `null` as installed.

### uninstall

`uninstall <id>` removes an item that `dxr-get` installed (several ids: § Several items). It needs no catalog and no
network: everything comes from the receipt.

The checks run in this order, and the first that fails is the answer. What elevation cannot
fix comes first, so a caller is told to elevate only when elevating is all that is missing
(otherwise it would elevate, run again, and only then learn it could never work):

1. No receipt for that id: exit 42. A component installed by its own installer is removed
   from Windows Settings.
2. The receipt holds no uninstall command (the catalog gave none): exit 43, elevated or not.
   The message names the item and says what to do instead: remove it from Windows Settings >
   Apps > Installed apps, or run its own uninstaller. **This is the answer for every item
   installed from the schema-1 catalog**, which carries no uninstall rules; so until schema 2
   is published, `uninstall` can only ever answer 42 or 43.
3. Another receipt lists this id in its requirements: exit 43, naming them.
4. Not elevated: exit 50.
5. The service and its satellites are stopped when the item's class is one the runtime or
   the service loads. The receipt's command runs. `dxr-get` waits for it, then waits up to
   two minutes for the item's installed-version value to disappear, because an NSIS
   uninstaller copies itself to `%TEMP%` and returns at once.
6. On success the receipt is deleted and the service is started again (not after removing
   the runtime). If the uninstaller fails, or the component still reports a version, the
   receipt is kept and the exit code is 30.

`--json` prints `{"id","result","exit","detail"}`; `result` is `uninstalled`,
`not_installed`, `no_uninstall_command`, `required_by_others`, `needs_elevation` or `failed`.

External prerequisites installed on the way are not uninstalled and get no receipt: they
have their own licences and other software may depend on them.

## The runtime installer

The runtime installer shows catalog items on its component page and installs the chosen ones
after its own files are in place. Two options exist for it.

**`--assume-runtime X.Y.Z`** makes `list` and `plan` answer for the runtime that is about to
be installed instead of the one on the machine: the runtime's installed version is taken to
be `X.Y.Z`, and the class ABI values in the registry, which describe the runtime installed
*now*, are ignored. The class ABI of the assumed runtime comes from `--assume-abi
<class>=<major>` (the installer has those numbers; it writes the same ones to
`Runtime\Abi`), else from the catalog's runtime item when `X.Y.Z` is exactly the version it
describes, else it is not checked.

```
dxr-get list --json --assume-runtime 2.70.0 --assume-abi display_processor=5 --assume-abi conversion_provider=1
```

**`--no-runtime`** forbids installing or upgrading the runtime itself. `dxr-get` must not
start a second runtime installer from inside the first. A plan that would need to move the
runtime is refused instead: exit **41**, with a message that names the version needed, the
version present and the switch. Nothing is downloaded. An item the present runtime already
satisfies installs normally. `install runtime --no-runtime` is refused the same way unless
the runtime is already at the catalog's version.

## Which catalog

With `--catalog` or `DXR_GET_CATALOG`, that one document is used, whichever schema it is.

Otherwise `dxr-get` fetches schema 2 (`catalog/v2/stable.json`) and **falls back to schema 1**
(`catalog/v1/stable.json`) when the schema-2 document is not published (any HTTP error),
unreadable, of an unknown schema, or expired. It does not fall back when the schema-2
signature or serial is refused (exit 11: that is a refusal, not an absence), and it does not
try schema 1 when the host could not be reached at all (same host, and the second attempt
would only double the wait).

A schema-1 catalog is converted to the schema-2 model when it is parsed, so every verb
behaves the same on both. That conversion is the only place the three schema-1 component
names appear in the code. What schema 1 does not carry is simply absent: no class ABI, no
uninstall command, no external prerequisites.

## Compatibility gating

An item is refused, with exit **41** and a message naming the versions, when:

- its `runtime.max` is below the runtime this machine has, or would have after the plan. The
  runtime is never downgraded, or held back, to fit;
- its `runtime.min` is above what the machine has and the catalog's runtime cannot reach it;
- its `abi` range for a class does not contain the major the runtime implements for that
  class. The loader would reject the plug-in (ADR-020), so it is not installed.

The runtime's class ABI majors come from `HKLM\Software\DisplayXR\Runtime\Abi\<class>`
(DWORD values `display_processor`, `input_provider`, `conversion_provider`,
`tracking_provider`), which the runtime installer writes from the class headers. Next to
them it writes `Abi\RuntimeVersion`, the version that wrote them, and `dxr-get` uses the
values **only while that stamp equals `Runtime\Version`**. An older runtime installed over a
newer one does not know the key and leaves it behind; without the stamp the gate would read
the newer runtime's ABI for the older one. A stamp that is absent or names another version
means the same as no values at all: not checked. When the
runtime is being replaced in the same plan, the catalog's runtime item says what the new one
implements (its own `abi` object). When neither source has the number, the ABI is **not
checked** and the plan says so (`… ABI not checked: the runtime does not publish it`): an
unknown ABI is not a refusal. Runtimes released before this change do not write the values.

The refusal applies to the item asked for and to the items it requires. A hardware item
picked up by detection that is out of range is reported as `incompatible` and skipped; it
does not fail the pass. `plan` exits 41 too, so an installer can tell the user before it asks
for consent.

A floor that comes from `requires` (or `--min-runtime`) and cannot be satisfied keeps the
schema-1 result, exit 40.

## Prerequisites

`requires` entries are resolved before the item, depth first:

| Kind | What happens |
|---|---|
| `runtime` | raises the runtime floor. The runtime is planned first |
| `item` | that item is planned before this one, with its own requirements before it. An unknown id or a cycle fails the plan (exit 40) instead of looping |
| `external`, no asset | detected and reported. A missing one is shown with its `info_url`; the item is still installed |
| `external`, with an asset for `windows-x64` | detected. When absent, its installer is downloaded, verified and run **immediately before the item**. Its size is part of the total. It must be signed by a signer delegated to the item's publisher, like any asset |

Detect rules for an external prerequisite are the catalog's `detect` kinds (§ Detection); the
prerequisite is met when any rule matches.

### A vendor's own installer

ADR-064 §6 Amendment 2. Some prerequisites may not be passed on by us, and their installer has
to show the vendor's licence. For those the catalog entry carries `vendor_setup`
(component-catalog.md § Requires) instead of an `asset`, and the user starts it on its own:
`vendor-setup <id>`. **No other verb runs it**: not `install`, `ensure-for` or `--default`.
Windows only; elsewhere the answer is 40.

Which installers may be started is **compiled into dxr-get** (`get_vendor_setup.c`): the id, the
catalog item and prerequisite it belongs to, the signer, and the URL pattern. Adding one takes a
code review and a release. The catalog supplies only the version, size and SHA-256. The one entry
today is `ultraleap-tracking`, for the `ultraleap` item.

In order; any failure stops there:

1. An elevated `dxr-get` refuses (51). The vendor's installer asks for permission itself, so the
   Windows prompt names the vendor, and nothing of ours passes elevation on to it.
2. Already there: nothing to do (0). "There" means the prerequisite's `detect` rules match **and**
   Windows does not say the software's service (`UltraleapTracking`, in the compiled rule) is
   absent: an uninstaller can leave a file in use behind. If Windows cannot be asked, the rules
   alone decide. `list` judges the same way.
3. The file is downloaded to `%LOCALAPPDATA%\DisplayXR\VendorSetup`, never to the machine's
   download cache. The catalog's URL must **equal** the compiled pattern filled in with the
   catalog's version (digits and dots). A redirect is refused, not followed. A broken download is
   resumed by the next try.
4. The file is moved to a new empty folder and opened without write or delete sharing. Size,
   SHA-256 and Authenticode are read through that handle. The signer's common name **and**
   organisation must each equal the compiled ones in full. A file that fails is deleted (21).
5. With the handle still held, the file is opened through the shell: window shown, no arguments.
6. When it ends, the same is asked again, for up to ten seconds, and must match twice in
   a row. **The exit code alone never means installed.** A download that was not used is kept for
   the next try.

| code | meaning |
|---|---|
| 0 | found on this machine afterwards (or before) and the installer ended with 0 |
| 20, 21 | not downloaded; not the expected file, deleted |
| 30 | Windows could not start the installer |
| 40 | the catalog names no such installer that this `dxr-get` runs |
| 46 | not there afterwards: cancelled, declined or failed |
| 47 | its installer is still open (four hours at most), or another `vendor-setup` of it is at work |
| 48 | found afterwards, but the installer ended with another code than 0 |
| 51 | `dxr-get` is elevated |

A front end starts it as the signed-in user, outside any job that kills its children, shows whose
software it is and its size, and keeps `info_url` on screen. It shows no licence box of its own.
While it runs, the front end ends its own `displayxr-cli` processes and starts none: each loads the
hands plug-in, and so `LeapC.dll`, which the vendor's installer then cannot replace.

**The last step, for an item that was installed first.** The hands installer turns off Ultraleap's
OpenXR layer (it swaps the hands of a camera on the desk), but only when that layer is registered
already. So after a success the front end runs `install ultraleap --again`, with its own permission
prompt. Declined or failed: the vendor's software counts as installed, the message says what may be
wrong, and the step can be run again. An item installed afterwards needs no such step.

A vendor installer that some process still held when its run ended stays in `VendorSetup\run-*`. The
next `list` (the Dashboard runs one at every start) or `vendor-setup` by a process that is not
elevated removes it, except while a `vendor-setup` is at work.

### Replacing an existing prerequisite

ADR-064 §6 Amendment 1. A met prerequisite is left as it is, with one exception: the entry
carries a `replace` rule (component-catalog.md § Requires) and **all** of these hold:

1. it carries an asset for `windows-x64` that passes the trust rules (a replace whose asset
   is refused is dropped: the copy that is there stays, and nothing is reported missing);
2. the item that requires it is being installed or updated in this plan (`install`,
   `install --default`, `ensure-for`). A `list` of an item that is current reports the copy
   `replaceable` with `action` `none` and plans nothing; the catalog never reaches for a
   prerequisite on its own;
3. the installed version, read from the asset's `installed.path`, is readable and **not
   newer** than the asset's `version` (numeric `X.Y.Z` compare, anything after `-` or `+`
   ignored). Equal is replaced: an internal and a public build can share a number;
4. one `replace.when` group holds in full. A condition that cannot be read (a key, a value,
   a directory) never holds, so a copy nobody can identify is never replaced;
5. the machine has not opted out (below).

The step then runs the asset's installer over the copy, before the item's, and is counted
in `download`, `install_size` and the plan's totals like an absent one. The text plan prints
`<name>: <installed> is an edition the catalog replaces -> update to <version>`.

**Opt-out: `HKLM\SOFTWARE\DisplayXR\Catalog\KeepExistingPrerequisites`** (DWORD, non-zero).
For a test machine that runs another edition on purpose (for example the internal build with
the research opt-in, below). With it set nothing present is replaced: `list` and `plan`
report the prerequisite with `action` `keep`, and the text plan says
`(an edition the catalog would replace; kept as it is by this machine's setting)`. It lives
on the key that holds the install receipts (one subkey per item), as a value, so it is never
read as a receipt. Windows only: the Linux engine reads no registry and has no such setting.

**The research opt-in is not touched.** `displayxr-cli conv research on` (the
`AllowResearchOnly` value, conversion-provider-discovery.md §3.1) is not read or changed by
the replacement. After the public build replaces an internal one, the conversion rows it
offers are commercial, so the opt-in simply no longer matters for them; it keeps applying to
whatever else is research-only.

The one catalog entry that uses it today is the leia-conversion item's prerequisite
(component-catalog.md § Generating it): an `Edition` value of `internal`, or no
`Edition`, no licensing library in the install directory and no `-leia` in `Version`, is
replaced; `Edition` `leia` (the public build) or any other value (a vendor-licensed edition)
is not, nor is a public build from before `Edition` existed (its `Version` reads like
`0.5.1-v0.5.1-leia1-DEV+214.4278742`). Without that last condition such a copy, at the
catalog's own number, would be reinstalled on every install or update of the item.

### Updating a present prerequisite

ADR-064 §6 Amendment 3. A front end can offer a newer **public** build of a prerequisite that is
already there, also when the item that needs it is current. `list` reports it
(`prerequisites[].update`), and **only `install <item> --update-prerequisites` does it**: a plain
`install`, `install --default`, `ensure-for`, `displayxr-cli catalog`, the runtime installer and
the bundle never do. The Dashboard passes the switch when its user presses that update.

It is offered only when **all** of this is established:

1. the entry has an `update` rule (component-catalog.md § Requires) and an asset that passes the
   trust rules and names its licence;
2. one group of `update.when` holds in full. The one entry that has the rule asks for the public
   edition, so another edition is never offered one. A copy `replace` covers is left to `replace`;
3. the installed build (the asset's `installed.path`) and `update.build` both read as
   `<A.B.C>-v<A.B.C>[-rcN|-leiaN][-CHANNEL]+<counter>.<commit>`, and the catalog's is **newer**;
4. the directory of its files (`update.files_in`) reads as an absolute path;
5. `KeepExistingPrerequisites` is not set.

**Which build is newer.** By `A.B.C`; inside one, release candidates by number, then the release.
The counter, the commit and the channel order nothing: the counter is per platform and not proven to
rise. Equal, older, a branch build, a build with no release tag, and two builds with no defined
order (`-leiaN` against anything else of its `A.B.C`) mean **no offer**. Never a downgrade.

**The run.** The licence is accepted first (44), then everything is downloaded and verified, then:

1. the service is stopped, then the hosts it starts, looking again until none is left. The service
   first: it starts a host that ended again within seconds;
2. every `.exe` and `.dll` in the directory is opened for writing (nothing is written). One that
   another program holds, after ten looks half a second apart, ends it with **49** and nothing changed: a silent
   installer can skip a file it cannot replace and still report success;
3. the build is written to `HKLM\SOFTWARE\DisplayXR\Catalog\PendingUpdates` (a REG_SZ named after
   the prerequisite). If that fails, the installer is not started (52);
4. the installer runs (it can take minutes). A failure is **30**. Either way the service and its hosts
   are stopped once more: an app can have started them meanwhile, on the old files or a mix;
5. the installed build is read again. Anything but the release that was asked for is **52**;
6. the mark is removed, and the licence acceptance recorded.

The service is started again at every ending, a failure too, if one was running before or during the
update. A service that lives through the installer would keep a dead converter (`warming`, then
`failed reason=load`) until it is restarted, which is why it is stopped and not left alone.

**What 0 does not say.** It says that the new build is on the machine and the service was started, not
that it converts. `dxr-get` loads no plug-in, so the front end asks the service: the Dashboard reports
success only after `conv status --json` from the **service** shows a capability of the item `ready`
(it warms one first with `conv warm <id> <task>`). When it fails, or cannot be asked, it says so.
The Dashboard also runs no `displayxr-cli` of its own while the update runs: with the service stopped
those would load the conversion plug-ins themselves and could hold the files.

The mark is why a half-done update is never
shown as done: while it is there, `list` keeps offering the build with `incomplete: true`, also when
the installer had already written the new version, and the same command repairs it. It never widens
the rules above. An ordinary install or replacement of the prerequisite removes it too.

## Downloads

Every asset of a plan is fetched and verified **before the first installer runs**: the item's
own asset and the assets of its external prerequisites. The total size is printed before any
download starts.

What the downloader already did (P1), unchanged:

- the finished file is named by its hash (`%ProgramData%\DisplayXR\Downloads\<sha256>-<file>`)
  and a cached copy is used only if it hashes to the catalog's digest;
- an interrupted download is kept as `<name>.part` and resumed with an HTTP `Range` request;
  when the server ignores the range (answers 200) the download starts over;
- transport errors and 5xx answers are retried with backoff, four attempts per URL, then the
  next URL is tried (the release URL, then the GitHub API asset URL: the 504 case);
- only a complete file of exactly `size` bytes is accepted, its SHA-256 is compared, and a
  mismatch discards the file (exit 21). There is no override for the hash check.

What ADR-064 step 2 added:

- several assets per plan, each resumed and verified on its own, in plan order;
- the total size, and how much of it the cache already holds, known before the first byte
  (`total_size`, `total_download`, and `download` per action);
- a 206 answer whose `Content-Range` does not start at the offset asked for restarts the
  download, instead of appending the bytes at the wrong offset and failing the hash check at
  the end;
- the same size, hash and signer rules for an external prerequisite's asset.

## Receipts

After an item's installer exits 0, `dxr-get` writes a receipt under
`HKLM\Software\DisplayXR\Catalog\<id>` (64-bit view, `REG_SZ` values):

| Value | Content |
|---|---|
| `Name`, `Class`, `Publisher` | from the catalog item |
| `Version` | the version of the asset that was installed |
| `SourceUrl` | the asset's first URL |
| `Sha256`, `File` | the asset's digest and file name |
| `InstallTime` | UTC, `YYYY-MM-DDTHH:MM:SSZ` |
| `UninstallCommand` | the complete command line `uninstall` runs. Read **at install time** from where the catalog's `uninstall` rule points (`registry_command`: the registry value, then its `args`). The value is looked for in the 64-bit registry view, then in the 32-bit one, because a 32-bit installer writes its Add/Remove Programs entry there. Empty when the catalog gives no `uninstall` rule |
| `VersionPath` | the registry value that holds the item's installed version |
| `Requires` | comma-separated ids of the items this one required (`runtime` for a runtime floor) |

The installed version of an item is read, in this order: from the asset's `installed` rule
(`registry_sz`: a registry value; `registration_row`: the `Version` value of the item's own
class row, `HKLM\Software\DisplayXR\<ClassRoot>\<registered_id>\Version`); for an item with
no asset here, from the runtime's version value or the class row; and only when the catalog
gives nothing to read, from the receipt.

A receipt exists only for what `dxr-get` installed. A component installed by its own
installer or by the bundle has none: it shows in `list` and `outdated`, not in
`list --installed`, and `uninstall` answers 42 for it. The generator emits an `uninstall`
rule for the Leia plug-in, the browser and the demo apps (`V2_ITEMS` in `scripts/gen_catalog.py`), with the
values their installers write, below. It emits none for the runtime, and none yet for the
schema-2-only providers (open conversion, Leia conversion, Ultraleap, open tracking): a receipt for one of
those carries no uninstall command, and `uninstall` answers 43 for it.

| Item | `uninstall.path` | `args` |
|---|---|---|
| `leia-sr` | `HKLM\Software\Microsoft\Windows\CurrentVersion\Uninstall\DisplayXRLeiaSR\UninstallString` | `["/S"]` |
| `browser` | `HKLM\Software\Microsoft\Windows\CurrentVersion\Uninstall\DisplayXR Browser\UninstallString` | `["/S"]` |
| `splat-viewer`, `model-viewer`, `media-player`, `avatar`, `earthview` (the demo apps) | `HKLM\Software\Microsoft\Windows\CurrentVersion\Uninstall\DisplayXR<X>\UninstallString` (`GaussianSplat`, `ModelViewer`, `MediaPlayer`, `Avatar`, `EarthView`) | `["/S"]` |

## Exit codes

| code | meaning |
|---|---|
| 0 | done, or nothing to do |
| 2 | usage |
| 10 | offline: catalog unreachable, unparsable, unsupported schema, or **expired** |
| 11 | catalog signature invalid, or its serial is older than one this machine already accepted |
| 20 | download failed (after retries on every URL) |
| 21 | verification failed: size, SHA-256, Authenticode signer (Windows), the detached Ed25519 signature (Linux: missing, malformed, not verifying, or by a key the publisher was not delegated), a signer the publisher was not delegated, or a revoked build |
| 30 | a component installer or uninstaller exited non-zero, was still running after an hour, or left the component installed |
| 40 | a needed component has no signed build for this platform in the catalog that satisfies the floor. A catalog-side trust refusal found **before** any download (a signer or key the publisher was not delegated, an asset with no `signature`) makes the plan `not_fetchable`, so `install` answers 40 and `fetch` answers 21 |
| 41 | the item's runtime range or class ABI excludes this machine's runtime |
| 42 | `uninstall`: `dxr-get` has no receipt for that id |
| 43 | `uninstall`: no uninstall command was recorded, or other installed items require it |
| 44 | a prerequisite's installer would run, and its licence is not accepted (§ Third-party licence acceptance). Nothing was installed. Judged before 50, so a front end asks before it asks for elevation |
| 45 | installed, but the evidence of a licence acceptance (`AcceptedTerms`) could not be fully recorded (§ Third-party licence acceptance). The text will be asked for again |
| 46, 47, 48, 51 | `vendor-setup` only: § A vendor's own installer |
| 49 | `--update-prerequisites`: another program holds the prerequisite's files. Nothing was changed |
| 52 | `--update-prerequisites`: the installer reported no error, and the new build is not what the machine records (or the update could not be tracked). Not updated |
| 50 | installing or uninstalling needs an elevated process. For `uninstall` it is given only when nothing else stands in the way: 42 and 43 are answered first, elevated or not |

Codes 0 to 40 and 50 mean what they meant for the schema-1 tool. `dxr-get` does not relaunch
itself elevated; a front end that wants that does it: [`displayxr-cli catalog`](#displayxr-cli-catalog).

## Trust rules

- **Catalog signature.** Ed25519 over the exact bytes of `stable.json`, checked against the
  keys compiled into dxr-get (key id `9b762f9a`), for both schemas. The catalog's `expires`
  must lie in the future. An expired catalog is treated as **offline**: it can make dxr-get
  do nothing, never install.
- **Rollback guard.** The highest serial accepted is kept under
  `HKLM\SOFTWARE\DisplayXR\Update`, in `CatalogSerialV2` for schema 2 and `CatalogSerial` for
  schema 1, and an older serial is refused. The two values are separate so that a schema-1
  catalog accepted by an older `dxr-get` on the machine cannot make this one refuse a
  schema-2 catalog.
- **Every installable binary is signed.** An asset without a `signature` is not installable
  (state `not_fetchable`). There is no hash-pinned-only form.
- **Signers are per publisher.** The signed catalog names each publisher's signers
  (`publishers.<id>.signers.windows-x64`, by certificate subject). A payload is accepted only
  when (1) its asset's `signature.signer` is one of **its own item's publisher's** signers,
  and (2) `WinVerifyTrust` reports a valid Authenticode signature whose leaf subject equals
  that signer. One publisher's signer cannot vouch for another publisher's item. An unknown
  `signature.kind` is refused, not skipped.
- **Schema 1 keeps the compiled-in signer list.** A schema-1 catalog names no publishers, so
  for it the delegation is the list compiled into dxr-get (`Leia, Inc.`, in `get_signers.h`),
  exactly as before. `displayxr-cli catalog` reads the same list before an elevated start.
  For schema 2 the only thing compiled in is the catalog keys.
- **Linux: a detached Ed25519 signature instead of Authenticode.** A `linux-x86_64` asset says
  `signature: {kind: ed25519, key_id}`. The key is the entry of **its own item's publisher's**
  `signers.linux-x86_64` with that `key_id`; the engine recomputes the id from the entry's
  `public_key` (first 8 hex of its SHA-256) and refuses an entry whose label is not its key's.
  After the size and SHA-256 match, it fetches `<url>.sig` for each of the asset's URLs (an
  `api.github.com` URL is skipped: it has no `.sig` beside it) and checks the signature over
  the file's exact bytes, streamed. The hash and the signature are both required: the hash
  binds which bytes are installed, the signature who vouched for them. No `.sig`, a malformed
  one (anything but one base64 signature of 64 bytes, padding and white space), one that does
  not verify, or a key of another publisher: exit 21. A `.sig` that could not be fetched for a
  network reason (no answer from any URL): exit 20. Two keys may be listed at once (a
  rotation); an asset names the one that signed it.
- **A vendor's own installer** (`vendor-setup`) is the one case where the signer is not a
  publisher's: it is compiled in and bound to one prerequisite. § A vendor's own installer.
- **Revoked builds.** An asset whose SHA-256 is in the catalog's `revoked` list is refused.
- **Every payload is checked:** size and SHA-256 must equal the catalog's, then the signer
  rule above. This holds for an external prerequisite's asset too.
- **What dxr-get never does:**
  - downgrade a component;
  - write `Trust\Allowlist`;
  - touch `ActiveRuntime` (the runtime installer owns it; see below);
  - follow a redirect to plain HTTP, or fetch a plain-HTTP URL;
  - ask for an account, a key or a payment. Installing is anonymous.
- **Nothing the calling user can set weakens verification in a build that ships.** A signed
  `dxr-get.exe` is started elevated behind a consent prompt that shows its publisher, so no
  environment variable or argument may make it install something the signed catalog does not
  name. The switches:

  | Switch | What it does | Exists in |
  |---|---|---|
  | `--catalog <url\|file>`, `DXR_GET_CATALOG=<url\|file>` | another catalog **location**. That catalog must still carry a valid signature under a compiled-in key, and the serial guard applies, so it grants nothing | every build |
  | `DXR_GET_DEV=1` plus `--no-verify-catalog` | the catalog signature (and the serial guard) is not checked | a **test-root-key build only** |
  | `DXR_GET_ALLOW_UNSIGNED=1` | the Authenticode check (Linux: the detached signature check) of a downloaded file is skipped. The size and hash checks and the catalog-side signer delegation stay on | a **test-root-key build only** |

  A test-root-key build is one compiled with `DXR_GET_TEST_ROOT_KEY` (§ Validating on a test
  machine): it is never installed or attached to a release, and it prints a banner on every
  run. In every other build `--no-verify-catalog` is a usage error (exit 2) and the two
  environment variables are **ignored**, with one log line saying so. The decision is one
  function, `dxr_dev_switches_resolve` (`get_core.c`), unit-tested for both kinds of build;
  the Windows CI also runs the built `dxr-get.exe` with all three set against an unsigned
  catalog file and requires exit 2 and exit 10.

## Offline, and no unbounded wait

- **No catalog** (no network, a captive portal, an expired document): exit 10, before
  anything is changed. stderr says what was skipped and the command to run later; with
  `--json`, stdout carries `{"offline":true,"reason":…,"skipped":[…],"retry":"dxr-get …"}`.
  What is already installed keeps working. `list --installed` and `uninstall` do not need the
  catalog and work offline.
- **A download fails after the catalog was read:** exit 20, nothing is installed (downloads
  come before installers), the log names what was not installed, and the partial file is kept
  so the same command resumes it.
- **Bounds.** Each HTTP request has connect, send and receive timeouts (15 s, 15 s, 30 s,
  60 s) and at most four attempts with 1 s, 4 s and 15 s between them. A child installer or
  uninstaller is waited for at most one hour; one still running after that is reported as
  failed (exit 30) and is not killed. Stopping the service waits at most 5 s per process.
  While a child runs, the log gets a line every 30 s (`<item>: the installer is still running
  (N s)`): a component's `/S` installer prints nothing, and a caller that bounds its wait by
  time without output (the runtime installer's nsExec `/TIMEOUT`, #2841) needs that line to
  tell a live install from a hung one.

## Detection (P2)

Detect rules are data in the signed catalog: an item's `detect` array, and the `detect` array
of an external prerequisite. Supporting a new panel therefore needs a catalog change, not a
new dxr-get. A display plug-in's rules come from its own release asset,
`displayxr-detect.json` (#2737, `component-catalog.md` § Display plug-in detect manifest); the
Leia plug-in generates it from its EDID table (`src/drv_leia/leia_edid_table.h` in
displayxr-leia-plugin).

| Kind | Matches when |
|---|---|
| `edid` | `man` and `prod` (exact) or `prod_min`..`prod_max` (inclusive) match a present monitor's EDID ids. Both 16-bit words are read little-endian, the plug-in table's convention: Dell shows as `man` 44048 (`0xAC10`). A Leia panel can carry another brand's manufacturer id (the 8K Leia display enumerates as Dell `DEL4147`), which is why a product id is part of every high-confidence rule. The full EDID value is read, because 8K panels carry DisplayID extension blocks well past 256 bytes |
| `usb` | `vid` and `pid` (exact) or `pid_min`..`pid_max` match a present USB device (SetupAPI's `USB` enumerator, interface children included), e.g. a vendor's tracking camera |
| `registry_dword_min` | the DWORD `key`\\`value` is at least `min` (the SR platform's `NConnectedDevices >= 1`) |
| `registry_sz_min` | the string `key`\\`value` is a dotted version at or above `min` |
| `registry_key_exists` | the `HKLM` key exists |
| `file_exists` | `path` exists. An absolute path only; a path with `%` or without a drive is never matched |
| `service_exists` | a Windows service named `name` is installed (running or not) |
| `probe` | the vendor's signed probe program, run as a last resort, finds its device. § The probe rule |

Registry rules read the 64-bit view. An `edid` rule with only `man`, or a `usb` rule with only
`vid`, is always treated as **low** confidence, whatever the catalog says. A malformed rule (half
or inverted range, exact and range together, a value outside 16 bits or not an integer, such as
`16711.9`) matches nothing. A rule of an unknown kind is not matched, and evaluation goes on to
the next rule. The EDID and USB evidence is gathered once per run, however many items' rules are
evaluated. At most 32 distinct monitor EDIDs and 128 distinct USB VID:PIDs are gathered. When
more are present, `dxr-get` logs one line to stderr saying so and uses the first ones found.

`detect` evaluates the rules of **every** item that has some. `--json`:
`{"edids":[{man,prod}], "usb":[{vid,pid}], "detected_items":[{id, component, label, class,
match, high_confidence, evidence}], "display_plugins":[...], "<schema-1 name>":{match,
high_confidence, evidence, id}, ...}`. `detected_items` has one entry per item with detect rules,
of any class: a display processor, or any other item, such as the owner of an external
prerequisite (#2742). `component` is the item's schema-1 name. `display_plugins` holds the same
entries, filtered to `class` `display_processor`. The per-name objects (so the Leia plug-in's key
is still `leia_plugin`) are kept for one release. Low-confidence rules (the generic Acer product ids 0–3) are reported and never trigger
an install.

### The `probe` rule

A `probe` rule names a small program, signed by the display vendor, that asks the hardware
directly. It recognises a panel before any of the vendor's software is installed, which the
registry rule cannot (the SR platform writes `NConnectedDevices` only once it is installed)
and which an EDID rule cannot for a panel whose EDID is not in the table yet. The catalog
generator adds one to the Leia display plug-in item (`leia-sr`) from the vendor's
`probe-vX.Y.Z` releases; the rule shape is in `component-catalog.md` § The probe rule.

**Which verbs run it.** Only the ones that decide something, plus `detect`:

| Verb | Probe |
|---|---|
| `plan`, `ensure-for`, `install` (incl. `--default`: the bundle's path) | yes, in the hardware pass |
| `detect` | yes |
| `list`, `outdated` | **no**, unless `--probe` is given. Front ends (the Dashboard, the runtime installer's component listing) call `list` often and decide nothing from it, so a machine without the vendor's software would otherwise pay a download, a serial-port open and up to `timeout_s` on every refresh. Without `--probe` an item that only the probe would recognise is listed as not detected, exactly as before the kind existed |
| any, with `--no-probe` | no (wins over `--probe`) |

**When it runs.** Never first:

1. The item's other rules are evaluated as before. If any matches at the confidence asked for
   (a `high` question for `install --default` and an `ensure-for` hardware pass), the probe is
   not run. In particular a machine where the SR platform already reports
   `NConnectedDevices >= 1` never runs it.
2. Otherwise the probe's asset for this machine is chosen: `windows-arm64` first when the
   machine's native architecture is ARM64 (the x64 engine runs emulated there and asks
   `IsWow64Process2`), then `windows-x64`; on Linux `linux-x86_64`. No asset for the machine:
   no match.
3. A **definitive** answer (`found` or `none`) is kept for the rest of the invocation, so the
   probe runs once however many times the run asks. An answer that says nothing about the
   hardware (`busy`, `failed`, `timeout`, `bad_output`, `unavailable`) is not trusted as one:
   a later question in the same run tries again, at most twice per rule in all, after which
   the last result stands (a hung probe costs a run at most two timeouts). Nothing is kept
   on disk: a panel plugged in between two runs must be seen by the second, and a stored
   result would need a trusted location and an invalidation rule for little gain, since only
   a deciding run starts the probe. The prerequisite checks of an external requirement never
   run a probe.

**What it answers.** The probe prints one JSON object on stdout,
`{"schema":1,"probe":"X.Y.Z","leia":true|false|null,"busy":bool,"devices":[{"vid","pid","port","serial","product_code","fw","identified"}]}`,
and exits 0 (found), 1 (none), 2 (busy: the vendor's own service holds the device) or 3
(error). The rule matches **only** on exit 0 with `"leia":true`; the evidence names the
product codes, serials and `vid:pid` it reported (`identified:false` means the device answered
but its identity could not be read: it still matches, as `device V:P (identity not read)`).
Everything else is **no match, never an install failure**, logged in one line on stderr:

| Outcome | When |
|---|---|
| `none` | exit 1 with `"leia":false` |
| `busy` | exit 2 or `"busy":true`: the vendor's service is running and owns the port. On such a machine the SR platform is installed, so its registry rule normally matched first |
| `failed` | exit 3, any other exit code, or an answer that contradicts its exit code |
| `timeout` | still running after `timeout_s` (default 15, 1–60): the probe and anything it started are killed |
| `bad_output` | not one schema-1 JSON object, or more than 64 KiB on stdout (the read stops there and the probe is killed) |
| `unavailable` | not run: no asset for this machine, offline, the download or a trust check failed, or it could not be started |

Device fields are copied with every control character replaced, so a probe cannot inject
lines into the log or the `--json` document.

**Trust.** The probe runs with the engine's rights, and the runtime installer and the bundle
run the engine elevated, so the probe is held to the same rules as an installer, and both
checks are mandatory:

- **pinned**: the signed catalog carries its size and SHA-256 (§ Trust rules: the catalog
  signature covers them), and the file is downloaded into the ordinary download cache and
  checked like any asset (§ Downloads);
- **signed**: on Windows an Authenticode signature whose subject is a signer the item's
  publisher was delegated **for that platform** (`publishers.<id>.signers.windows-x64` /
  `windows-arm64`) and that the rule names; on Linux a detached Ed25519 signature carried
  **inline in the rule** (`signature.sig`) by a key delegated for `linux-x86_64`, checked
  with the same code as every other Linux asset (§ Linux). A rule whose signer is not
  delegated, an asset in the `revoked` list, a non-https URL or a malformed digest is refused
  before anything is downloaded.

What closes the gap between checking the file and running it:

- **Windows**: the file is opened read-only with only read sharing (nobody can write or
  replace it while it is open), hashed and Authenticode-checked **through that handle**, and
  started while the handle is held. When the engine is elevated it is first copied into a new
  directory under `%ProgramData%\DisplayXR` whose ACL gives write access to SYSTEM and
  Administrators only, so a DLL planted beside the cached file in a user-writable folder cannot
  be loaded into an elevated probe; the copy is checked again and deleted afterwards. The
  process starts suspended in a job object (killed with the job, so a timeout takes its
  children too), with no window, stdin and stderr on `NUL`, stdout on a pipe that is the only
  handle it inherits, and `System32` as its working directory.
- **Linux**: the cached file (root-owned when the engine runs as root, § Linux) is opened without following a
  symbolic link, hashed through that descriptor and run with `fexecve` on the same
  descriptor, in its own process group with a fixed minimal environment; a timeout or an
  oversized answer kills the group.

The Linux probe opens the panel's serial port. Run as root (the bundle's case) it can always
read the device's identity; run by a user who is not in `dialout` it may report
`"leia":true` with `identified:false`. When `leiasr.service` is active the probe answers busy.

`detect` shows what happened under `"probe"`: `{"ran":bool, "outcome":"found|none|busy|failed|timeout|bad_output|unavailable|not_run",
"reason", "item", "platform", "exit_code", "probe_version", "devices":[{vid, pid, port,
serial, product_code, fw, identified}]}` (`exit_code` and `probe_version` only when it ran).
When it did not run, `reason` says why: `skipped: a cheaper detect rule of the item matched
first` or `skipped: the catalog has no probe rule`. The human output is one line, `probe:
<outcome> -- <reason>`. `probe` is a reserved item id for that reason.

**Old engines.** Every `dxr-get` since the first (v2.68.3's `detect_match`) skips a rule of a
kind it does not know and goes on to the next one, and none validates `detect` rules when it
loads a catalog. A catalog that carries a `probe` rule therefore reads to an older engine
exactly as the same catalog without it (`tests_get_catalog.cpp` pins that the plans are
identical). The generator writes the rule into the schema-2 document only; the schema-1
document's bytes are unchanged.

**macOS.** No `dxr-get` runs on macOS. The catalog carries the `macos-arm64` asset (a zip
holding the universal binary, `signature.kind` `developer_id`) for the macOS bundle to use the
same way: download, check size and SHA-256 against the signed catalog, unzip into a
root-owned directory, check the Developer ID signature and notarisation (`codesign --verify
--strict` and `spctl --assess`, and the team id when the rule names one) before running it,
and read busy as "the launchd daemon `com.leia.srservice` is running".

## What changed for the three first-party components

Their behaviour and exit codes are the schema-1 tool's, with these deliberate differences:

| Verb | Before | Now |
|---|---|---|
| `install X` | installed X only | installs what X requires first (a missing or too-old runtime; `--no-runtime` turns that into exit 41), and stops and restarts the service around a component the runtime loads |
| `plan` (text) | printed only what needed work | also prints one line per component that needs nothing |
| `plan --json` | the schema-1 fields | the same fields in the same order, plus new ones after them |
| `plan`: `reason` of a hardware item | `Leia display: <evidence>` | `detected: <evidence>`, for any item. Intentional: the text was Leia-specific. `reason` is free text for people; the DisplayXR Browser installer, the Leia plug-in installer and the runtime installer's listing shim were checked and none reads it (they read `component`, `state`, `target`, `size` and exit codes) |
| `ensure-for`, `install` | no record | write a receipt per installed item |
| `detect --json` | one `leia_plugin` object | the same object (plus its `id`), and one per other item with detect rules; plus `usb` evidence, a `display_plugins` list (#2737) and a `detected_items` list (#2742) |
| any | waited for a child installer without limit | waits at most one hour |
| `install`, `uninstall` | exactly one item; a second was a usage error (exit 2) | several items (§ Several items). One item behaves as before |

## Linux

What the Linux engine does differently (ADR-064 step 5). Everything not named here (the
verbs, the plan, compatibility, the order of work, the exit codes, the receipts' fields,
`--log-pipe`, offline behaviour) is the same code as on Windows.

| | Linux |
|---|---|
| assets read | `linux-x86_64` only; an item with no Linux asset is `not_fetchable` here (`no signed build for this platform in the catalog`) |
| elevation | root (effective uid 0). Not root and something must be installed or removed: exit 50, as on Windows |
| download cache | as root `/var/cache/displayxr/catalog/<sha256>-<file>` (`.part` while downloading). Both directories must be root-owned and writable by nobody else (checked before use, never followed through a symbolic link), so the file that was verified is the file `apt-get` installs. Not root (`fetch`, the sizes of a `plan`): `$XDG_CACHE_HOME/displayxr/catalog`, else `~/.cache/displayxr/catalog` |
| HTTP | libcurl (`libcurl.so.4`): https only, redirects too; 15 s to connect, a transfer that moves nothing for 60 s fails; Range resume; four attempts (1 s, 4 s, 15 s) on transport errors, 408 and 5xx. The proxy is libcurl's (`https_proxy` / `no_proxy`); an engine started through pkexec has a clean environment, so none |
| who signed it | the detached Ed25519 `<asset>.sig` (§ Trust rules); then the file's own `Package:` (`/usr/bin/dpkg-deb -f <file> Package`, fixed argv) must be the asset's `installed.package`, or exit 21, before any installer runs |
| package rules | a `deb` asset's `file` ends in `.deb`, `uninstall.name` equals `installed.package`, and that package is not `displayxr-runtime` unless the item is the runtime (which `displayxr-cli catalog` never installs); otherwise the asset is refused (`not_fetchable` in a plan) |
| `fetch --out <dir>` | as root only into a directory that is root-owned, not a symbolic link and not writable by group or others; every file the engine writes (`.part`, the finished file, receipts) is opened without following a symbolic link, and a new one exclusively |
| installer | `installer.kind: deb` only (any other kind is `not_fetchable`): `/usr/bin/apt-get install -y -q -o DPkg::Lock::Timeout=300 -o Dpkg::Options::=--force-confdef -o Dpkg::Options::=--force-confold [--reinstall] <the verified file>`, so dependencies resolve from the system's repositories. `--reinstall` for a rebuild (the same version, other bytes). A fixed argv started with `execve`, environment `PATH=/usr/sbin:/usr/bin:/sbin:/bin DEBIAN_FRONTEND=noninteractive LANG=C.UTF-8`, stdin `/dev/null`, its output to dxr-get's stderr; waited at most an hour with a line every 30 s |
| installed version | `installed: {kind: dpkg, package}`: the version in `/var/lib/dpkg/status` when that package's status is `<any selection> ok installed` (`install`, `hold`, `deinstall`; epoch dropped). The runtime's own version, when the catalog does not say, is the `displayxr-runtime` package's |
| uninstall | `uninstall: {kind: package, name}`: the receipt records `apt-get remove -y <name>`; `uninstall` runs exactly `apt-get remove -y -q -o DPkg::Lock::Timeout=300 <name>` and refuses any other recorded command. The item is gone when dpkg no longer reports the package |
| receipts | `/var/lib/displayxr/catalog/<id>.json` (root, 0644, written through a temporary file and a rename): one object with the Windows value names (`Name`, `Class`, `Publisher`, `Version`, `SourceUrl`, `Sha256`, `File`, `InstallTime`, `UninstallCommand`, `VersionPath`, `Requires`). `VersionPath` is `dpkg:<package>` |
| rollback guard | `/var/lib/displayxr/catalog/CatalogSerialV2.serial` / `CatalogSerial.serial`, written by root only |
| the service | not stopped or started: on Linux it is a per-user unit (socket-activated). For an item of a class the service loads, the log says to run `systemctl --user restart displayxr.service`; a package's own postinst may do it (`displayxr-restart-service`). The model builder is not loaded by the service |
| detection | `file_exists` with an absolute POSIX path (no `$`, `%`, `..`); registry and service rules never match; no EDID or USB evidence is gathered yet (`detect` lists none) |
| `--log-pipe` | a FIFO the front end creates, `/tmp/dxr-get-log-<token>` (removed at exit and on SIGINT / SIGTERM / SIGHUP / SIGQUIT, so a killed CLI leaves none); the engine opens it without creating anything, never through a symbolic link, and only when it is a FIFO owned by the user who asked for elevation (`PKEXEC_UID`, else `SUDO_UID`, else its real uid) |

**A test-root-key build** (CMake `DXR_GET_TEST_ROOT_KEY`, § Validating on a test machine) of the
Linux engine also accepts `file:///<absolute path>` asset URLs, and reads `<path>.sig` beside
them, so a fixture can name a local package. No other build accepts them. CI
(`build-linux.yml`) fails on a cache with the option set or a `dxr-get` that carries the banner,
and `package_deb_linux.sh` / `package_linux.sh` refuse to package one.

### Validating the Linux engine on a test machine

Needs root for the install steps, so it is run by a person on the test box. Keys are throwaway:
`test-root` stands in for the catalog key, `asset` for the signing provider's Linux key.

```
cd <runtime checkout>
python3 scripts/make_test_catalog.py keygen --out ~/dxr-e2e/keys                 # test-root.seed, prints the 64-hex key
python3 scripts/make_test_catalog.py keygen --out ~/dxr-e2e/keys --name asset    # asset.seed
cmake -B build-e2e -S . -G Ninja -DCMAKE_BUILD_TYPE=Debug -DXRT_MODULE_CLI=ON -DBUILD_TESTING=OFF \
      -DDXR_GET_TEST_ROOT_KEY=<64 hex printed by the first keygen>
cmake --build build-e2e --target dxr-get
python3 scripts/make_test_catalog.py build-linux --key ~/dxr-e2e/keys/test-root.seed \
      --asset-key ~/dxr-e2e/keys/asset.seed --deb <dir>/displayxr-model-builder_<v>_amd64.deb --out ~/dxr-e2e/fx
G=$PWD/build-e2e/src/xrt/targets/get/dxr-get; C=~/dxr-e2e/fx/stable.json
```

The fixture holds the real model builder item, signed with the asset key, and three fixture
items on the same package: `fixture.linux-tampered` (one byte changed, so its hash is its own,
with the original's `.sig`), `fixture.linux-unsigned` (no `.sig` beside it) and
`fixture.linux-other-key` (a key delegated only to another publisher). The package must not be
installed already (`sudo apt-get remove displayxr-model-builder` first), or every row is
`current` and nothing is downloaded.

| Case | Command | Expected |
|---|---|---|
| Not root | `$G --catalog $C install open-conversion-model-builder` | the plan, then `installing needs an elevated process`, exit 50 |
| Install | `sudo $G --catalog $C install open-conversion-model-builder` | `verified (sha256 ok, Ed25519 signed with key <asset id>)`, `apt-get install` runs, `installed`, `receipt written`; exit 0. `dpkg -s displayxr-model-builder` says installed; `/var/lib/displayxr/catalog/open-conversion-model-builder.json` exists |
| Receipt | `$G list --installed --json` | the receipt, `installed` = the dpkg version, `can_uninstall: true`, `uninstall_command` `apt-get remove -y displayxr-model-builder` |
| Again | `sudo $G --catalog $C install open-conversion-model-builder` | `nothing to do (never downgrades)`, exit 0 |
| Uninstall | `sudo $G uninstall open-conversion-model-builder` | `apt-get remove` runs, `uninstalled`, receipt gone; exit 0 |
| Tampered | `sudo $G --catalog $C install fixture.linux-tampered` | downloads, `its Ed25519 signature does not verify under key <asset id> -- refusing`, `Nothing was installed`; exit 21. The package is not installed |
| Unsigned | `sudo $G --catalog $C install fixture.linux-unsigned` | downloads, `no detached signature was published beside it (<asset URL>.sig) -- refusing`; exit 21 |
| Another publisher's key | `sudo $G --catalog $C install fixture.linux-other-key` | refused before any download, `catalog names signing key <id>, which is not delegated to publisher "displayxr"`; exit 40 (`fetch` answers 21) |
| Front end | `displayxr-cli catalog install open-conversion-model-builder --catalog $C --allow-unsigned-engine` with this `dxr-get` beside `displayxr-cli` | one pkexec prompt; the engine's progress in the terminal; the CLI's summary line for the item |

Afterwards: delete `~/dxr-e2e` (the seeds and the copies), `build-e2e`, and
`/var/cache/displayxr/catalog` if you want the downloads gone.

## Validating on a test machine

Schema 2 is not published, and a test catalog must be signed to be read. Test content is
never signed with the production catalog key. Instead, `dxr-get` can be **compiled** to trust
one throwaway key, and a script signs a fixture catalog with it.

**The test build.** CMake option `DXR_GET_TEST_ROOT_KEY` (64 hex digits of an Ed25519 public
key, empty by default). It is compile time only: no environment variable, registry value or
argument turns it on in a normal build. A binary built with it:

- prints `TEST ROOT KEY BUILD -- not for distribution` on every run, before anything else;
- trusts that one key **instead of** the catalog keys, so it cannot verify the real catalog;
- reads a local catalog file only: without `--catalog <file>`, or with a URL, it exits 2;
- is not installed into `_package\bin`, and makes the `installer` target fail.

Everything else is the shipping code path: the serial guard, expiry, publisher signers,
hashes, Authenticode. It is also the only build in which `DXR_GET_DEV=1` with
`--no-verify-catalog` (an unsigned fixture, `make_test_catalog.py build --no-sign`) and
`DXR_GET_ALLOW_UNSIGNED=1` (an unsigned test payload) do anything (§ Trust rules); the recipe
below needs neither, because the fixture is signed with the test key and its payloads are the
real, signed installers. CI asserts that the option is unset and that no `dxr-get.exe` it builds
contains the banner text (`build-windows.yml`); `attach-dxr-get.yml` refuses to attach one.

**The fixture.** `scripts/make_test_catalog.py` (needs Python with `cryptography` for signing):

```
python scripts/make_test_catalog.py keygen --out C:\dxr-fixture
   -> C:\dxr-fixture\test-root.seed, and prints the public key and the CMake flag
cmake -DDXR_GET_TEST_ROOT_KEY=<64 hex> build
scripts\build_windows.bat build
python scripts/make_test_catalog.py build --key C:\dxr-fixture\test-root.seed --out C:\dxr-fixture\cat
build\src\xrt\targets\get\Release\dxr-get.exe --catalog C:\dxr-fixture\cat\stable.json list --json
```

Afterwards: `cmake -UDXR_GET_TEST_ROOT_KEY build`, rebuild, and delete the seed.

The fixture takes the three real first-party installers, with their sizes, hashes and URLs,
from the live schema-1 catalog (`--v1` names another). They are really signed, so a fetch
really verifies, and nothing has to be built, hosted or signed for the test. Around them it
adds items whose ids start with `fixture.`. A fixture item's installed-version value is one
nothing writes, so it always reads as not installed and its plan is the same on every run.
Each fixture item stands on the browser's installer (`fixture.abi-mismatch` on the Leia
plug-in's): installing one really runs that installer.

| Case | Command (after `--catalog <file>`) | Expected |
|---|---|---|
| Schema 2 is read, serial guard | `list --json` | `"schema":2`; `CatalogSerialV2` is written under `HKLM\SOFTWARE\DisplayXR\Update` when elevated |
| Every detector, met | `plan --for fixture.detectors-met --json` | four `prerequisites`, all `"met":true` (`registry_key_exists`, `file_exists`, `service_exists`, `registry_sz_min` against Windows' own key, file and service) |
| Every detector, unmet | `plan --for fixture.detectors-unmet` | three `Prerequisite MISSING` lines with their links; nothing is planned for them |
| Runtime range, maximum | `install fixture.runtime-too-new` | exit 41, naming `1.0.0` and the installed runtime |
| Runtime range, minimum | `install fixture.runtime-too-old` | exit 41, naming `99.0.0` |
| Class ABI | `install fixture.abi-mismatch` | exit 41 (`display_processor ABI 99`) when the runtime's ABI is known: a runtime that wrote `Runtime\Abi` with its stamp, a plan that moves the runtime to the catalog's version, or `list --json --assume-runtime <catalog runtime version>` for `"compatible":false`. On a runtime that never wrote the values and is newer than the catalog's, the plan says `ABI not checked` |
| Stale ABI values | install an older runtime over one that wrote `Runtime\Abi`, then the row above | `ABI not checked`: the stamp names another version |
| Several assets | `plan --for fixture.multi-asset --json`, then `install fixture.multi-asset` on a machine without the Leia plug-in | two actions with a `download`, `total_size` their sum; the prerequisite's installer runs before the item's |
| Default set | `plan --default`, `install --default` | the browser (`recommended`); also the Leia plug-in on a Leia panel |
| Wrong signer | `fetch fixture.wrong-signer` | downloads, hash ok, then exit 21: the file's signer is not the one the catalog names |
| Signer of another publisher | `install fixture.undelegated-signer` (elevated) | exit 40 before any download: `not delegated to publisher "fixture-other"` |
| Link-out | `list`, `install fixture.link-out` | `installable: false` with its `listing`; exit 40 |
| Uninstall with a rule | `install browser`, `list --installed`, `uninstall browser` | the receipt carries an `uninstall_command`; exit 0 and the receipt is gone |
| Offline | `--catalog C:\no\such\file plan --for browser --json` | exit 10, `{"offline":true,…}` |

## Third-party licence acceptance

An external prerequisite (a vendor runtime that an item needs) is installed by its own
installer, run silently, so its own licence page never appears. Its catalog entry names the
licence: `terms_url`, and `terms_sha256`, the hash of the exact text
(component-catalog.md § Item). **The rule: `dxr-get` never runs that installer, for an
install, an update or a replacement of an edition already present (ADR-064 §6 Amendment 1),
until that exact text is accepted.** Merely showing or linking the terms is not acceptance.

- **How it is accepted.** `--accept-license "<name>=<sha256>"` on `install` / `ensure-for`
  (repeatable, at most 8; the name may contain spaces and `=`, split at the last `=`). A
  front end passes it only after a person read the text and agreed: `displayxr-cli catalog`
  shows it and asks for "I agree" typed at the terminal, the Dashboard shows it with an
  unticked "I agree" box and keeps Install disabled until it is ticked, the runtime installer
  shows a licence page with the whole text of each licence in a read-only scrolling box and an
  unticked box that is enabled only once that text is in view, one page per licence
  (`catalog-terms.ps1`, the same script as the bundle installer's, gets it from
  `terms <name> --json` and checks hash, strict decoding and control characters again; the
  page is a Unicode edit control, so the text shown is the text accepted; a text that cannot
  be fetched, verified or shown leaves the box disabled with the reason in its place). Nothing accepts on anyone's
  behalf; a silent installer accepts only what its command line names (`/ACCEPT_LICENSES=`,
  installer/Catalog.nsh).
- **What a person reads is exactly what is accepted.** The hash is over the bytes served at
  `terms_url`; every front end shows those bytes, decoded without loss, or offers nothing. A
  licence text must be **UTF-8 (with or without a BOM) or UTF-16 LE / BE with its BOM**,
  strictly valid (no overlong or truncated UTF-8, no surrogate in UTF-8, no unpaired surrogate
  or odd length in UTF-16), and free of characters a screen does not show as themselves: NUL,
  any other C0 control except TAB, LF, CR and FF, DEL, and the C1 controls U+0080..U+009F (a
  terminal acts on an ESC sequence instead of showing it). The rules are one function in C,
  `src/xrt/targets/get/get_terms_text.c` (the engine and `displayxr-cli` both link it), and its
  C# twin `TermsText` in the Dashboard, held to the same fixtures. **Anything else fails
  closed:** the text is not offered for acceptance, and the prerequisite is not installed
  (exit 21 from `terms` and from `install` / `ensure-for`), until the catalog names a text that
  qualifies.
- **Recorded acceptance.** An acceptance is kept in
  `HKLM\SOFTWARE\DisplayXR\Catalog\AcceptedTerms\<name>` (REG_SZ, UTF-16):

  | value | what |
  |---|---|
  | `Sha256` | the hash of the accepted text |
  | `Url` | where it was fetched (the link is overwritten in place when the wording changes, so it is not the evidence) |
  | `TextPath` | the kept copy of the accepted text: `%ProgramData%\DisplayXR\Catalog\AcceptedTerms\<sha256>.txt` (below) |
  | `AcceptedAt` | UTC, ISO 8601 |
  | `AcceptedBy` | **who accepted, as the engine itself establishes it**: the user signed in to the interactive session the engine runs in (`ProcessIdToSessionId`, then `WTSQuerySessionInformation` `WTSUserName` / `WTSDomainName`). An engine started through UAC, over the shoulder too, still runs in the signed-in user's session, so this is that user, not the administrator who typed a password. An engine in no interactive session (session 0: a service, a deployment tool, SYSTEM) showed nobody the text; the acceptance came on its command line from whoever started it, so this is **the account the engine runs as** (`ProcessUser`), never the user at the console, who did nothing |
  | `AcceptedBySource` | `session` (an interactive session's user) or `flag` (no interactive session: accepted by `--accept-license` / `/ACCEPT_LICENSES` from whoever deployed it) |
  | `SessionId` | that session |
  | `ProcessUser` | the account the engine ran as (its token's user): an administrator, or `NT AUTHORITY\SYSTEM` |
  | `ClaimedBy` | what the front end said (`--accepted-by`): **a hint only**, never the evidence. The CLI and the Dashboard pass their user; nothing a caller passes can change `AcceptedBy`. Deleted when a later acceptance passes none |
  | `FrontEnd` | `--front-end`: `cli`, `dashboard`, `installer`; `dxr-get` when none |
  | `ForItem`, `Version` | the item it was installed for, and the prerequisite version installed |

  The record is written after the prerequisite's installer exits 0, and only for an
  acceptance given on that run. A recorded `Sha256` equal to the catalog's is not asked for
  again; **a catalog naming another hash (revised terms) is asked for again**, and accepting it
  overwrites the record. The key sits beside the install receipts and is never read as one (it
  has no `Version` at its root). Acceptance is per machine: once one user accepted a text,
  another user of the same PC is not asked for that text again. **No history is kept in the
  registry**: a new acceptance replaces the previous who/when. Each accepted text keeps its own
  copy (below, named by its hash), so every text ever accepted on the machine stays on disk;
  only the who/when of an earlier acceptance is lost.
- **A record that cannot be written is not a silent success.** The prerequisite is installed
  (what was accepted), the rest of the plan goes on, and the run exits **45** at the end
  (`installed_unrecorded` in `--json` results). A record written only in part has its `Sha256`
  removed, so the text is asked for again next time rather than counting as accepted on a
  broken record.
- **The kept copy of the accepted text.** The record names a hash; the copy is what the hash
  is of, so what was agreed to can be shown after the link's wording changes. Before any
  installer runs, the engine writes the verified bytes, exactly as fetched (no re-encoding), to
  `%ProgramData%\DisplayXR\Catalog\AcceptedTerms\<sha256>.txt`. The `Catalog` and
  `AcceptedTerms` folders get a **protected DACL** (nothing inherited from ProgramData, where
  any user may create folders): full control for SYSTEM and Administrators, read for Users,
  owner Administrators, also over a folder someone created first. A folder on the way that is
  a reparse point (a junction or link) is refused. The text goes to a temporary file in the
  same folder, is flushed, hashed again, moved into place (`MoveFileEx`, replace, write-through)
  and hashed once more; a copy already there with the right hash is kept as it is (the name is
  the hash, so it is the same text). **A copy that cannot be kept and verified stops the run
  (exit 21, nothing installed):** evidence that cannot be kept is no evidence.
  (`src/xrt/targets/get/get_terms_store.c`.)
- **Before anything is downloaded.** `ensure-for` / `install` check every external step's
  licence first. One not accepted: exit **44**, nothing changed (`--json`: the plan with
  `needs_acceptance`). Accepted: the engine fetches the text from `terms_url` (https, at most
  1 MiB) and checks its SHA-256 against the catalog's; a text that differs is exit **21**
  (the text accepted is not the text published), one that cannot be fetched is exit **20**, a
  text no front end can show exactly is exit **21**, and so is a kept copy that cannot be
  written and verified.
- **Unattended sets.** `install --default` skips a candidate whose prerequisite waits for an
  acceptance, with the reason, installs the rest, and exits 44 when everything else
  succeeded, so the skip is visible. `ensure-for` leaves out a hardware match whose
  prerequisite waits (the item is reported not fetchable for that reason) and still exits 0,
  since what the caller asked for was installed; it is never silent: it logs `left out: <item>`,
  and the plan (`plan --json`, which a front end reads before `ensure-for`) carries
  `needs_acceptance: true` and **`left_out_for_acceptance`**, the ids of the items left out,
  with their prerequisite rows (`needs_acceptance: true`, `terms_url`, `terms_sha256`). A caller
  that wants to offer them asks for the licence and runs `ensure-for` (or `install <id>`) again
  with `--accept-license`.
- **Windows only, for now.** The record and the kept copy are Windows'
  (`get_os_win.c`). The Linux engine has neither yet, so it **fails closed**: a prerequisite
  that names a licence is never installed there. `--accept-license` is ignored (with a
  message), and `plan` / `ensure-for` / `install` stop with exit **44** before any elevation,
  saying acceptance is not supported on this platform yet. `terms <name>` still shows the
  text. Items whose prerequisites name no licence are unaffected.
- **`terms <name> [--json]`** fetches and checks the text for a front end to show:
  `{name, url, sha256, size, actual_sha256, verified, accepted, recorded, bytes_base64,
  encoding, displayable, display_error}`. `accepted` is true only when this exact text was
  fetched, matches the catalog's hash, is displayable AND an acceptance of that hash is
  recorded here; `recorded` is the bare record. A record next to a text that does not verify
  is therefore `accepted: false, recorded: true` (the install refuses it with 21), never
  "accepted". **The text travels as bytes, not as a JSON string**: a JSON
  string cannot carry a NUL or invalid UTF-8, and a UTF-16 text is both, so the old `text`
  field showed one or two characters of a UTF-16 licence while its full hash was recorded.
  `bytes_base64` is exactly the bytes that were hashed (only when `verified`); `encoding` is
  the encoding found (`utf-8`, `utf-8-bom`, `utf-16le`, `utf-16be`, or null);
  `display_error` says why a text is not `displayable`. A front end **hashes the bytes
  itself** against the hash its plan names, decodes them with the shared rules in exactly the
  declared encoding, and offers acceptance only when all of that holds; otherwise it shows
  why and the link, and accepts nothing. Exit 0 (verified and displayable), 21 (the text is
  not the catalog's hash: `verified` false, no bytes; or verified and not displayable), 20
  (cannot be fetched) or 40 (no prerequisite of that name names a licence). Without `--json`
  it prints the decoded text (UTF-8).
- **A catalog entry that names a licence it cannot be held to is not installable** (`not
  fetchable`, the prerequisite row's `installable` false), whatever `--accept-license` says:
  **an installable prerequisite (one with an `asset`) that names no licence at all**, a
  `terms_url` without `terms_sha256` (there is no text that could be accepted), and **any
  `terms_url` that is not an `https://` URL** (or not a string): such an entry fails closed,
  never open. `gen_catalog.py` refuses to sign any of them, and lists a prerequisite whose
  source publishes no licence as declared and detected only.
- **The hash is checked where it is published.** `gen_catalog.py` downloads every licence text
  and hashes it itself; the publisher's claim (the download manifest's `eula.sha256` and
  `size`, or GitHub's asset `digest` and `size`) must agree with the text, or the prerequisite
  is listed declared and detected only. A stale hash therefore never reaches clients, where
  every engine would refuse the text (exit 21) and nothing could be installed. A text that only
  fails to download (a network error) is retried and, failing that, keeps the published licence
  when the publisher's claim is unchanged, or is reported pending: only a real mismatch delists
  (component-catalog.md).
- **Catalog before engine.** An engine with this rule treats an installable prerequisite whose
  entry has `terms_url` and no `terms_sha256` (what catalogs published before it carry) as not
  installable. The live catalog must be republished with the hashes **before** a runtime
  release that contains this engine ships.

**Linux and macOS will need the same.** There is no engine there yet (ADR-064 step 5); when
one installs a third-party prerequisite it must apply this rule, record the same evidence
(in a root-owned store), and its front ends must ask the same way.

## displayxr-cli catalog

`displayxr-cli catalog` is the command-line front end (ADR-064 step 4). It holds no catalog
logic: it runs `dxr-get`, relays its exit code, and wraps its JSON. `catalog` is distribution;
choosing among installed components stays with the per-class verbs (`dp`, `input`, `conv`,
`tracking`: ADR-054 decision 6).

```
displayxr-cli catalog list [--installed] [--json]
displayxr-cli catalog outdated [--json]
displayxr-cli catalog show <id> [--json]
displayxr-cli catalog install <id>... | --default [--accept-license <name>=<sha256>]... [--elevate|--no-elevate] [--allow-unsigned-engine] [--json]
displayxr-cli catalog uninstall <id>... [--elevate|--no-elevate] [--allow-unsigned-engine] [--json]
displayxr-cli catalog update <id>... | --all [--accept-license <name>=<sha256>]... [--elevate|--no-elevate] [--allow-unsigned-engine] [--json]

`install` and `update` with a prerequisite whose licence is not accepted (engine exit 44):
at a terminal, without `--json`, the CLI runs `dxr-get terms <name> --json`, shows the URL
and the full text (only a text whose hash is the one the plan names), and asks
"Type 'I agree' to accept". Anything else, an empty line or the end of input declines. On
"I agree" the command is planned again with `--accept-license`, and every engine call,
the elevated one included, gets `--accept-license`, `--front-end cli` and `--accepted-by`
(the user running the CLI: a hint the engine records as `ClaimedBy`). The text shown is the
bytes of `terms --json`, hashed by the CLI against the plan's hash and decoded with the shared
rules in the declared encoding (to a console as UTF-16, so every character shows as itself); a
text that fails any of that is not offered, and the item exits 44. Otherwise (`--json`, no terminal, declined) the item exits 44
and the message names the licence and the `--accept-license "<name>=<sha256>"` to pass.
`--accept-license` on the command line skips the question.
```

Every verb also takes `--catalog <url|file>` (handed to the engine, which still requires a
signature) and `--timeout <seconds>`. A catalog **file** is handed on as an absolute path,
resolved once against the CLI's directory: the elevated engine starts in another one. A URL
is handed on as written. The CLI reads its own command line as UTF-16 and hands the engine
UTF-8, so paths and ids outside the ANSI code page survive; an argument with a control
character is a usage error (exit 2), as it is for the engine.

| Verb | Engine calls | Notes |
|---|---|---|
| `list` | `list --json` | a table with the licence state of installed plug-ins beside the engine's columns |
| `list --installed` | `list --installed --json` | the receipts; no catalog, no network |
| `outdated` | `outdated --json` | |
| `show <id>` | `list --json` | one item, by id or alias. An id the catalog does not list: exit 40 |
| `install <id>...` | `install <ids> --no-runtime --json`; then, for the ids that answered 50, `install <those ids> --no-runtime --log-pipe <token>`, elevated | one call for all the ids, and at most one elevated call |
| `install --default` | `install --default --no-runtime --json`, then elevated as above | |
| `uninstall <id>...` | `uninstall <ids> --json`; then `uninstall <those ids> --log-pipe <token>`, elevated | |
| `update --all` | `outdated --json`, then `install` as above for every row that can be installed | the runtime row and rows without a build are reported, not installed. One run updates at most 32 items; a row past that is reported as not updated in this run (exit 0), and running the command again does the rest |
| `update <id>...` | `outdated --json`, then `install` as above | an id that is not outdated is explained from one `list --json`: current (exit 0), not installed (42), not listed (40) |

**Where the engine is.** Windows: `dxr-get.exe` next to `displayxr-cli.exe`, else in the
directory named by `HKLM\Software\DisplayXR\Runtime\InstallPath`. Linux: `dxr-get` next to
`displayxr-cli` (its real path, through `/proc/self/exe`), else `/usr/lib/displayxr/bin/dxr-get`.
No environment variable or option names another engine, because that path may be started
elevated. Without an engine every verb exits 60 and prints nothing else. macOS has no engine
yet, so that is the answer there.

**The runtime itself is not installed, replaced or updated from the CLI.** `install` always
passes `--no-runtime`, so an item that needs a newer runtime is refused with exit 41 and a
message that says to update the runtime first. `catalog install runtime` and `catalog update
runtime` exit **64** without calling the engine; `update --all` reports a newer runtime and
leaves it. `--allow-runtime` is accepted and answers 64: it is reserved for when this works.

The reason is where the engine runs from. `dxr-get.exe` and `displayxr-cli.exe` are files of
the runtime's own directory, and both are running while the runtime installer would replace
them. The installer (`installer/DisplayXRInstaller.nsi`) writes them with a plain `File`
command. It stops the service and its two satellites, and it probes `DisplayXRClient.dll` for
being in use before it writes anything (#2713), but it takes no step for a running
`dxr-get.exe` or `displayxr-cli.exe`: no process check, no rename, no replace-on-reboot. The
write of a file that is being executed fails, and in a silent install (the mode `dxr-get`
starts installers in) that failure ends the installer after `DisplayXRClient.dll` and other
files were already replaced. *This is read from the script; it was not run.* Other installers
that call `dxr-get` do not have the problem, because they run their own copy from a temporary
directory. The follow-up is in ADR-064's step table (step 4b): the engine relaunching itself
from a protected temporary location, or the runtime installer handling its own running tools.
Until then the runtime is updated with its installer or the bundle.

**Elevation.** The CLI itself is never elevated. A verb that changes the machine first runs the
engine with the rights the CLI has, with every item on one command line. The engine answers
what elevation cannot fix first (41, 42, 43, nothing to do), so exit 50 for an item means an
elevated run is all that it is missing; an already elevated terminal does the work in that
first call. For the items that answered 50:

| Call | What happens |
|---|---|
| from a terminal, no `--json` | the engine is started elevated with `ShellExecuteEx` "runas": **one consent prompt for the whole command**, which names `dxr-get.exe` |
| `--json`, or stdin / stderr not a terminal | nothing is started. Exit 50, and the message says to add `--elevate` |
| `--elevate` | started elevated in both cases |
| `--no-elevate` | never started elevated |

An item whose plan `gate` is 40 is reported as 40 and is not part of the elevated call (the
engine checks for elevation before it reports that gate). A declined prompt is exit 50, and
nothing was changed.

**Linux elevation.** The elevated start is `/usr/bin/pkexec <engine> <args>` (pkexec at its
fixed path, never looked up on `PATH`): one consent prompt, from the desktop's polkit agent or
`pkttyagent` in the terminal. The engine keeps the terminal's stderr, so its progress shows as
it runs, and each item's `result:` line still comes back through `--log-pipe` (a FIFO, § Linux),
so nothing is guessed from the exit code; the log is not printed a second time. Before pkexec
starts, the CLI says that a system authentication prompt should appear, and that with no
polkit agent for the session (pkexec then waits without a word) the way out is Ctrl+C and
sudo. pkexec's 126 (dialog dismissed) and 127 (not authorised, or authentication failed) are
each reported as that cause, with the sudo alternative: exit 50. pkexec is handed the
resolved engine path (`realpath`), the same file the ownership test checked. Without pkexec
nothing is started (exit 61) and the message says to run the same command as root (`sudo
displayxr-cli catalog …`, which runs the engine directly). **Before every such start the engine
must be trusted the way `platform-trusted` trusts a package:** a regular file owned by root and
writable by nobody else, in directories only root can write, all the way up to `/` (the
installed `/usr/lib/displayxr/bin/dxr-get` is; a dev build or a user-level tarball install is
not). Otherwise exit 65, unless `--allow-unsigned-engine`.

**The engine's signature is checked before every elevated start** (Windows), and only then. `dxr-get.exe`
must pass three rules:

1. it carries a valid Authenticode signature that chains to a trusted root (`WinVerifyTrust`,
   no revocation fetch: the check `dxr-get` makes of a downloaded installer);
2. its signer's subject name is one of the **first-party signers**, the list `dxr-get` itself
   compiles in for schema-1 payloads (`src/xrt/targets/get/get_signers.h`, one header both
   include; today `Leia, Inc.`). A valid signature of any other publisher is refused, whether
   or not the CLI is signed;
3. when `displayxr-cli.exe` is signed too, the engine's signer is the CLI's.

The file is **held open across the check and the start**. Before the signature is read the CLI
opens `dxr-get.exe` sharing reading only, reads the signature through that handle, and keeps
the handle until the CLI exits. While it is open the file cannot be written, deleted or
renamed, nor a directory above it renamed, so the file the consent prompt starts is the file
that was checked. A file that cannot be opened that way is treated as unverified.

Otherwise the items that needed elevation exit **65** and nothing is started.
`--allow-unsigned-engine` lifts the check, and is the only thing that does. It is for
development builds (CI builds are unsigned), it must be given explicitly, and `--elevate` does
not imply it. Running an unsigned engine with the rights the CLI already has (`list`, or any
verb from an elevated terminal) is not affected.

**What the elevated engine said.** An elevated child's output cannot be read, so the CLI
creates a named pipe under a random 128-bit token (`FILE_FLAG_FIRST_PIPE_INSTANCE`, one
instance, local clients only), hands the engine the token with `--log-pipe`, reads the pipe
while the engine runs, and closes it afterwards (§ --log-pipe). No file is created, by either
process, so there is nothing to clean up after a timeout or a declined prompt. A person sees
the engine's messages as `dxr-get: …` lines (the first 400); with `--json` they are the call's
`log` string.

**Each item's own result.** With several items the engine's exit code is only the first
failure, and each item's own code is its `result:` line in the log. Those lines are never
lost to the size of the log: the CLI keeps 256 KB of messages and, past that, still keeps
every `result:` line. And the CLI does not guess:

| Situation | Outcome |
|---|---|
| the pipe could not be created, several items need elevation | the engine is **not started**. Each such item exits **61**; nothing was changed. One item is started without the pipe: its exit code is the whole answer |
| the elevated run exits 0 | every item succeeded (0 means no failure), with or without `result:` lines |
| the elevated run exits non-zero and an item has no `result:` line | that item exits **63**: its outcome is not known. It does not inherit another item's code |
| the first (unelevated) call exits 0 without the JSON document | **63** for the items it should have answered; nothing is reported as installed or removed |

**Waits are bounded.** 10 minutes for `list`, `show` and `outdated`, 2 hours for the verbs that
install; `--timeout` changes either. When the bound passes the CLI exits 62. A listing call is
ended; a call that may be running an installer is left running, as `dxr-get` leaves a slow
installer running.

**After a change** the CLI says what to expect, from the class the receipt records. `dxr-get`
stops the service and starts it again around any item the runtime or the service loads, so the
service has the new set. An app that was already running does not: it keeps the display
processor it started with until its next session, and an app that hosts the runtime in-process
discovers input and tracking providers at its next launch. An application item restarts nothing.

### Exit codes

The engine's codes are returned unchanged (§ Exit codes). With several items, each is tried and
the exit code is the first failure in the order given. The CLI adds:

| code | meaning |
|---|---|
| 2 | the `catalog` command line is malformed |
| 40 | also: `show` or `update` of an id the catalog does not list |
| 42 | also: `update` of an item that is not installed |
| 44 | also: a prerequisite's licence was not accepted at the prompt |
| 50 | also: the consent prompt was declined |
| 60 | no engine: `dxr-get` is not installed, or the platform has none |
| 61 | the engine could not be started; also: several items needed elevation and the log pipe could not be created, so nothing was started |
| 62 | the engine was still running when the wait ended |
| 63 | the engine exited 0 without the JSON document the verb needs (every verb, `install` and `uninstall` included), or an elevated run failed without reporting a result for the item |
| 64 | cannot be done from the CLI: installing or updating the runtime itself, or `--allow-runtime` |
| 65 | `dxr-get.exe` is not validly signed, so it was not started elevated |

### `--json`

One document on stdout. The engine's log still goes to stderr. The engine's own documents are
embedded unchanged under `calls[].output`; the CLI renames nothing in them.

```json
{"schema":1, "verb":"install", "exit":0, "message":"done",
 "engine":"C:\\Program Files\\DisplayXR\\Runtime\\dxr-get.exe",
 "calls":[
  {"args":["install","leia-sr","open-conv","--no-runtime","--json"], "exit":50,
   "message":"needs an elevated process", "elevated":false,
   "output":{"exit":50,"items":[{"id":"leia-sr","exit":50,"result":"needs_elevation","plan":{…}},
                                {"id":"open-conv","exit":50,"result":"needs_elevation","plan":{…}}]}},
  {"args":["install","leia-sr","open-conv","--no-runtime","--log-pipe","3f9c…32 hex digits"],
   "exit":0, "message":"done", "elevated":true, "output":null,
   "log":"…\nresult: leia-sr: 0 installed\n…\nresult: open-conv: 0 installed\n"}],
 "items":[
  {"id":"leia-sr", "action":"install", "exit":0, "message":"leia-sr: installed", "elevated":true,
   "changed":["leia-sr"],
   "expect":[{"id":"leia-sr","class":"display_processor","note":"…"}]},
  {"id":"open-conv", "action":"install", "exit":0, "message":"open-conv: installed", "elevated":true,
   "changed":["open-conv"], "expect":[{"id":"open-conv","class":"conversion_provider","note":"…"}]}]}
```

| Field | Meaning |
|---|---|
| `schema` | the version of this envelope: `1` |
| `verb`, `exit`, `message` | the verb, the process exit code, and its one-line meaning |
| `engine` | the engine's path, or null when there is none (then `calls` is empty and `exit` is 60) |
| `calls[]` | every engine invocation that is part of the answer, in order: `args`, `exit`, `message`, `elevated`, and `output`, the engine's stdout document as it printed it (null when it printed none, and always null for an elevated call). An elevated call also has `log`: the engine's messages from its `--log-pipe` channel, or null |
| `licences` | `list`, `outdated`, `show`: the licence object of each **installed** plug-in item, keyed by catalog id. It is the `licence` object of `<class> list --json` (ADR-054 Amendment 2). An item that is not installed, not a plug-in, or not registered on this machine has no key |
| `item` | `show`: the engine's row for that item, or null |
| `items[]` | `install`, `uninstall`, `update`: one outcome per item: `id` (null for `--default`), `action` (`install`, `uninstall`, or `none` when no engine call was made for it), `exit`, `message`, `elevated`, `changed` (the ids the engine installed or removed) and `expect` (what to expect, per changed item of a class the runtime loads). The `none` entries come first, then the items the engine was asked for, in the order given |

For `list` the engine's listing is `calls[0].output` (`{"schema":2,"items":[…]}`), for
`outdated` it is `{"schema":2,"outdated":[…]}`, and offline it is the engine's
`{"offline":true,…}` document with `exit` 10. With one item, `install` and `uninstall` embed
the engine's single-item document; with several, its `{"exit","items":[…]}` document
(§ Several items).

The code is `src/xrt/targets/cli/cli_catalog.c` (every decision, no operating-system calls),
`cli_catalog_os.c` (finding and running the engine, the signature check, the log pipe) and
`cli_cmd_catalog.c` (the licence join). `tests/tests_cli_catalog.cpp` drives it against a fake
engine on every platform.

## Not implemented yet

- A second, standby catalog root key (ADR-064 §4): it needs a key pair generated offline.
- Installer kinds other than `exe` on Windows and `deb` on Linux (`msi`, `pkg`): such an asset
  is `not_fetchable`.
- Updating the runtime from the installed tools: `displayxr-cli catalog` refuses it (exit 64),
  because `dxr-get.exe` runs from the directory the runtime installer has to replace
  (§ displayxr-cli catalog; ADR-064 step 4b).
- One stop and start of the service for a several-item run: it is stopped and started around
  each item that needs it, so N such items mean N restarts (ADR-064 step 4c).
- macOS (step 5). Linux landed; still open there: the Dashboard's Components tab, EDID / USB
  evidence (sysfs), a detector that reads a version from a file. (The first-party Linux key,
  `ab667d39`, and the release step that signs are in place: release-signing.md.)
- Progress output a setup UI can render.

## Runtime installer: ActiveRuntime on upgrade

Because installers can now chain the runtime installer silently, an **upgrade** no longer takes
`ActiveRuntime` back from another runtime the user activated on purpose, such as SteamVR or
Oculus. The installer still lists DisplayXR in `AvailableRuntimes`.

| situation | ActiveRuntime |
|---|---|
| fresh install | written (unchanged behaviour) |
| upgrade, value empty, ours (path contains `\DisplayXR\`), or pointing at a missing manifest | written |
| upgrade, value points at another runtime's existing manifest | **left as is**, with a log line |
| `/KEEPACTIVERUNTIME` | never written |
| `/FORCEACTIVERUNTIME` | always written (the bundle's explicit repair) |

The bundle installer keeps re-asserting ActiveRuntime itself, as its repair contract requires.
`displayxr-cli runtime activate` switches back at any time.
