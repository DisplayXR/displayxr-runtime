# Component catalog (`catalog/v1/stable.json`)

Status: schema 1 is P0 of epic #2702 (self-fetching installers), issue #2703, and is what is
published and consumed today. [Schema 2](#schema-2) (the public DisplayXR Catalog,
[ADR-064](../../adr/ADR-064-component-catalog-and-third-party-trust.md)) is proposed; the
generator can derive it and `dxr-get` reads it (ADR-064 steps 2 and 3, schema 1 as the
fallback); nothing publishes it yet.

The component catalog is a small signed JSON index of the DisplayXR installers a
client may fetch on demand. Its one consumer today is **`dxr-get`** (P1/P2 of the same
epic), which the browser installer and other component installers call to bring in a
missing or too-old runtime, and the Leia SR plug-in when a Leia display is detected.

| | |
|---|---|
| Catalog | `https://updates.displayxr.org/catalog/v1/stable.json` |
| Signature | `https://updates.displayxr.org/catalog/v1/stable.json.sig` |
| Generator | `scripts/gen_catalog.py` (`generate`, `verify`) |
| Publisher | `.github/workflows/publish-catalog.yml` |
| Hosted by | GitHub Pages of `DisplayXR/displayxr-browser`, files at `feed/catalog/v1/` (its `pages.yml` serves `feed/` as the site root, same as `feed/feed.json` → `/feed.json`) |

## Schema 1

UTF-8, LF, no BOM, `indent=1`, key order as written by the generator, trailing newline.

```json
{
 "schema": 1,
 "serial": 1794877934,
 "generated": "2026-11-17T01:12:14Z",
 "expires": "2026-12-17T01:12:14Z",
 "channel": "stable",
 "source": { "versions_json_sha": "<displayxr-runtime commit the pins came from>" },
 "signers": { "windows": ["Leia, Inc."] },
 "components": {
  "runtime": {
   "recommended": "2.68.0",
   "windows": {
    "version": "2.68.0",
    "file": "DisplayXRSetup-2.68.0.exe",
    "size": 50034808,
    "sha256": "<64 lowercase hex>",
    "signer": "Leia, Inc.",
    "urls": ["<browser_download_url>", "https://api.github.com/repos/<o>/<r>/releases/assets/<id>"],
    "args": ["/S", "/NOSTART"],
    "registry_version": "HKLM\\Software\\DisplayXR\\Runtime\\Version"
   }
  },
  "leia_plugin": {
   "recommended": "2.21.1", "kind": "display_plugin",
   "requires": { "runtime": ">=2.66.8" },
   "windows": { "...": "as above, args [\"/S\"], registry HKLM\\Software\\DisplayXR\\Plugins\\LeiaSR\\Version" },
   "detect": [
    { "kind": "edid", "man": 44048, "prod": 16711, "confidence": "high", "note": "DELL_8K32" },
    { "kind": "registry_dword_min", "key": "HKLM\\SOFTWARE\\Dimenco\\Simulated Reality",
      "value": "NConnectedDevices", "min": 1, "confidence": "high", "note": "..." }
   ]
  },
  "browser": { "recommended": "1.10.3", "requires": { "runtime": ">=2.62.0" }, "windows": { "...": "args [\"/S\"]" } }
 }
}
```

Field rules:

- `serial` — unix seconds at generation; strictly increasing. Clients refuse a serial lower
  than the last one they accepted (rollback protection).
- `expires` — `generated` + 30 days. An expired catalog is treated as *offline*, never as
  authority. The weekly scheduled run re-signs well before that.
- `recommended` — the `versions.json` pin, leading `v` stripped.
- `windows` — present only if the release has the asset **and** its Authenticode signature is
  `Valid` with leaf signer CN in `signers.windows` (checked by the generator with
  `Get-AuthenticodeSignature` on a Windows runner). Absent = "not fetchable". When a new pin's
  asset is not listable yet (e.g. the signed asset has not replaced the unsigned CI one), the
  generator **carries forward** the previously published, signature-verified `windows` block,
  so `windows.version` can lag `recommended` until the next run.
- `urls` — `urls[0]` is the release download URL; `urls[1]` the API asset URL (fetch with
  `Accept: application/octet-stream`).
- `requires.runtime` — the consumer's own advertised floor, `>=X.Y.Z`, read at the pinned tag:
  browser = `MIN_RUNTIME_VERSION` in browser-pvt `installer/DisplayXRBrowserInstaller.nsi`
  (location taken from `downstream-pins.json` `consumer_floors.displayxr-browser-pvt.declared_floor`);
  Leia = the `DXR_RUNTIME_GIT_TAG` pin that leia-plugin's `installer/CMakeLists.txt` derives
  `MIN_RUNTIME_VERSION` from. Omitted when it cannot be read — never guessed.
- `leia_plugin.detect` — one `edid` rule per row of leia-plugin's
  `src/drv_leia/leia_edid_table.h` at the pinned tag (`man` = EDID bytes 8-9 little-endian,
  `prod` = bytes 10-11 little-endian, decimal; `prod < 16` → `low` (generic Acer DS ids),
  else `high`; a row without its own comment inherits the previous row's note), plus the
  fixed SR-platform registry rule. Clients install the plug-in unattended only on a `high` match.
  That parse is the **fallback**: when the pinned release carries a `displayxr-detect.json`
  (see [Display plug-in detect manifest](#display-plug-in-detect-manifest)), its rules, floor and
  registry key are used instead. For Leia both give the same bytes.

Clients ignore unknown keys and unknown components, and accept `schema == 1` only: any other
value is treated as an unreachable catalog. Schema 1 is **frozen** (see
[Compatibility with schema 1](#compatibility-with-schema-1)).

## Signing

Ed25519 over the exact bytes of `stable.json`. `stable.json.sig` = base64 of the 64-byte
signature (88 chars) + `\n`.

| Key id | Public key (base64, raw 32 bytes) |
|---|---|
| `9b762f9a` | `dPxNHS5QLtsrezVWd0ZeOYcNVVFKwuoTu8bzUMEu9DQ=` |

Key id = first 8 hex of sha256(raw public key). The private seed (base64 of 32 bytes) is the
Actions secret `DXR_CATALOG_ED25519_KEY` in displayxr-runtime; the generator refuses a key
whose id is not in its trusted list. Public keys are hardcoded in `gen_catalog.py`
(`PUBLIC_KEYS`) and compiled into `dxr-get` as a list.

Check any catalog: `python scripts/gen_catalog.py verify path/to/stable.json`.

### Rotation

1. Generate a new keypair offline; add its public key to `PUBLIC_KEYS` and to `dxr-get`'s
   compiled-in list (keep the old one).
2. Release a runtime carrying that `dxr-get`, and let it reach installers (the browser
   installer embeds the `dxr-get` of its pinned runtime).
3. Replace the `DXR_CATALOG_ED25519_KEY` secret; the next publish signs with the new key.
4. Only after old `dxr-get` builds are out of service, drop the old key from both lists.

A compromised key is handled the same way, with step 4 brought forward: shipping a `dxr-get`
without the key is the only revocation.

## Publishing

`publish-catalog.yml` (windows-latest) runs on a push to `main` touching `versions.json`
(or the generator/workflow), after a successful `Bump versions.json` run (sibling bumps
commit with `[skip ci]` and create no push run), weekly, and on dispatch. The runtime's
own bump (`BumpVersionsJsonOnTag` in `build-windows.yml`, also `[skip ci]`) dispatches it.
A bump usually lands before the signed asset replaces the unsigned CI one, so while any
component's `windows.version` is not its `recommended` pin (`gen_catalog.py pending`), the
workflow's `recheck` job dispatches it again after 15 minutes, up to 8 times (#2758). It mints the
publish-bot App token (`displayxr-browser` to write; `displayxr-browser-pvt` to read the
browser's floor), generates with `--previous` = the live catalog, verifies, and commits
`feed/catalog/v1/stable.json` + `.sig` to `displayxr-browser` `main`. That commit is **not**
`[skip ci]`: it must trigger that repo's push-driven `pages.yml` deploy.

Local dry run (no key needed): `python scripts/gen_catalog.py generate --out out --no-sign`.

### Publishing schema 2

The same workflow can also publish `catalog/v2/stable.json`. It is **off by default** and is
turned on by the repository variable `DXR_PUBLISH_CATALOG_V2` = `true` (Settings, Variables),
or for one manual run by the `publish_v2` input of the workflow's dispatch form.

| | Off (the default) | On |
|---|---|---|
| Generator call | `generate --out out`, as before | the same call with `--out-v2 out-v2`: schema 2 is derived in the same run, with the same serial and the same key |
| Published | `feed/catalog/v1/stable.json` + `.sig` | those, plus `feed/catalog/v2/stable.json` + `.sig`, in the same commit |

Schema 1 never depends on schema 2:

- asking for schema 2 does not change one byte of the schema-1 document (pinned by
  `scripts/tests/test_gen_catalog.py`);
- if the combined generator run fails, the step starts over with the schema-1-only command.
  A schema-2 defect cannot stop the schema-1 publish. A schema-1 failure fails the job, as
  it always did;
- the schema-2 document is checked in its own step (`verify`, and that its serial and expiry
  equal the schema-1 document's). That step cannot fail the job. When it does not pass, the
  v2 files are not copied and the commit carries schema 1 alone;
- a v2 document that was published earlier is left as it is in that case. It stays valid
  until its own `expires`, then clients treat it as offline and fall back to schema 1.

What turning it on changes for users: a `dxr-get` that reads schema 2 (ADR-064 step 2 and
later) stops falling back to schema 1 and uses the v2 document. Older `dxr-get` builds never
request it. Turning the variable off again stops updates; the published v2 document then
expires within 30 days and clients fall back.

## Schema 2

Status: **Proposed** ([ADR-064](../../adr/ADR-064-component-catalog-and-third-party-trust.md)).
`gen_catalog.py generate --out-v2 DIR` derives a schema-2 document for the three first-party
components. `dxr-get` reads it and falls back to schema 1 while it is not published
([dxr-get.md](dxr-get.md)); nothing publishes it yet. Everything in this section that
the generator does not emit is specification for the steps of ADR-064's implementation plan,
and is marked *(planned)* where that matters.

Schema 2 is the format of the public **DisplayXR Catalog**: items from several publishers, of
every component class, on several platforms.

| | |
|---|---|
| Catalog | `https://updates.displayxr.org/catalog/v2/stable.json` *(planned URL)* |
| Signature | the same URL + `.sig` |
| Encoding | as schema 1: UTF-8, LF, no BOM, `indent=1`, trailing newline. The signature covers the exact bytes |

### Document

```json
{
 "schema": 2,
 "serial": 1795236734,
 "generated": "2026-11-20T04:52:14Z",
 "expires": "2026-12-20T04:52:14Z",
 "channel": "stable",
 "source": { "versions_json_sha": "<commit>" },
 "publishers": { "<publisher-id>": { } },
 "revoked": [ { "sha256": "<64 hex>", "reason": "…" } ],
 "items": [ { } ]
}
```

| Field | Req | Rule |
|---|---|---|
| `schema` | yes | `2` |
| `serial` | yes | unix seconds, strictly increasing. Generated in the same run as the schema-1 document and equal to its serial |
| `generated`, `expires` | yes | `YYYY-MM-DDTHH:MM:SSZ`. `expires` = `generated` + 30 days |
| `channel` | yes | `stable` |
| `source` | yes | where the index was built from. First-party derivation: `versions_json_sha`. Registry build *(planned)*: `registry_sha` |
| `publishers` | yes | object keyed by publisher id. See below |
| `revoked` | no | asset digests a client must refuse to install even when an item still lists them |
| `items` | yes | array, in registry order |

### Publisher

```json
"acme": {
 "name": "Acme Displays",
 "url": "https://acme.example",
 "support_url": "https://acme.example/support",
 "signers": {
  "windows-x64": [ { "kind": "authenticode", "subject_cn": "Acme Displays, Inc." } ],
  "linux-x86_64": [ { "kind": "ed25519", "key_id": "1a2b3c4d", "public_key": "<base64, 32 bytes>" } ]
 }
}
```

| Field | Req | Rule |
|---|---|---|
| key | yes | publisher id, `[a-z0-9][a-z0-9-]*`. Never reused for another party |
| `name` | yes | display name |
| `url`, `support_url` | no | `https` |
| `signers.<platform>` | no | the signing identities **delegated to this publisher** on that platform. An asset's signature is accepted only if it matches one of its own publisher's signers for the asset's platform. A publisher with no signers for a platform can list link-outs only on it: every fetchable asset is signed |
| signer `kind: authenticode` | | `subject_cn` = the leaf certificate's subject (its simple display name), compared exactly, as schema 1 does. Pinning the subject organisation or the issuer as well is a possible later tightening, not part of schema 2: it resists a look-alike certificate better, and makes a publisher's renewal or change of authority break installs until the registry is updated |
| signer `kind: ed25519` | | for platforms with no OS signer check (Linux; macOS later): `{ "kind": "ed25519", "key_id", "public_key" }`, the **full** public key (base64 of its 32 raw bytes). `key_id` = the first 8 hex digits of sha256(raw public key) and is only a **label** for picking the entry: `dxr-get` and the generator recompute it from `public_key` and refuse an entry whose label is not its key's. The list may hold two keys at once (a rotation): an asset names the one that signed it. First-party Linux assets are signed with **one** key held by the signing provider ([release-signing.md, "Linux: detached signatures"](release-signing.md)), never a publishing repo's and never the catalog key; a third party has its own key through its own publisher entry. Landed with ADR-064 step 5 (Linux). The first-party list holds that one key, `ab667d39` (`SIGNERS_LINUX` in the generator) |

### Item

| Field | Req | Rule |
|---|---|---|
| `id` | yes | catalog id, `[a-z0-9][a-z0-9-]*`, or `<publisher-id>.<name>` for a third-party item. Unique across `id` and `aliases` of the whole document. Never reused |
| `aliases` | no | other names a client accepts for this item. The first-party items carry their schema-1 component name here (`leia-sr` ← `leia_plugin`), so `ensure-for leia_plugin` keeps resolving |
| `class` | yes | `runtime`, `display_processor`, `input_provider`, `conversion_provider`, `tracking_provider`, `workspace_controller`, `companion`, `model_builder`, `app`, `sdk`. A client skips an item whose class it does not know. `model_builder` (conversion-provider-discovery.md §5.6.6) is the signed tool `conv models fetch` runs to build a research-only model on the user's machine; it registers under `ModelBuilders\<id>`, is never `recommended` and carries no `detect` rule (`validate_v2` refuses either), and is not a `research` item: the badge belongs to the models it builds |
| `registered_id` | for the seven registered classes | the id the component registers under in its class root (`DisplayProcessors\<id>`, `InputProviders\<id>`, `ConversionProviders\<id>`, `TrackingProviders\<id>`, `WorkspaceControllers\<id>`, `ModelBuilders\<id>`; POSIX: the manifest `id`). It is what `displayxr-cli <class> list` shows, and how a client joins a catalog item to an installed component |
| `also_provides` | no | `[{ "class", "registered_id" }]` for a plug-in that carries components of more than one class (ADR-054 §5): the item's other registered roles, installed and removed by the same asset. Each is a registered class with an id; the item's own (`class`, `registered_id`) is not repeated and no role is listed twice (`validate_v2`). A client joins an installed component to the item by any of its roles. First use: the open tracking provider (`open-tracking` + `open-tracking-hands`) |
| `name` | yes | display name |
| `summary` | no | one line, plain text, at most 200 characters |
| `publisher` | yes | a key of `publishers` |
| `tier` | no | `listed` or `verified`. Absent = `listed`. See § Trust |
| `conformance` | with `verified` | `{ "suite": "selftest", "runtime": "X.Y.Z", "date": "YYYY-MM-DD", "report_url": "https://…" }`: the class conformance run that earned the tier, and the runtime it ran against |
| `version` | yes | the publisher's current release, `X.Y.Z`. An asset's own `version` may lag it (see `assets`) |
| `abi` | no | object keyed by class: `{ "display_processor": { "min": 5, "max": 5 } }`. The class ABI **majors** the binary negotiates. The loader rejects a major mismatch (ADR-020), so a client refuses to install an item whose range does not contain the installed runtime's major for that class, instead of installing something that will be rejected at load. Omitted when not known; never guessed |
| `runtime` | no | `{ "min": "X.Y.Z", "max": "X.Y.Z" }`, either bound optional. The runtime versions the item works with. `min` is the item's advertised floor. `max` is for a known break, not a prediction |
| `requires` | no | array. See § Requires. A `{ "kind": "runtime", "version": ">=X.Y.Z" }` entry is the same statement as `runtime.min`; when both are present they must agree. The first-party derivation emits the `requires` form because that is what schema 1 carries |
| `assets` | no | object keyed by platform. Absent = nothing fetchable (a link-out, or a pin whose asset is not listable yet) |
| `provenance` | no | how the installed component binaries pass the load gate. See § Trust |
| `license` | no | see § Licence. Absent = no statement; a client shows "see publisher" |
| `detect` | no | array of rules, as schema 1's `leia_plugin.detect`, for any item. A `high`-confidence match pre-ticks the item in a setup UI and lets `ensure-for` install it unattended; a `low` one is reported only |
| `recommended` | no | `true` puts the item in the recommended set a setup UI pre-ticks without a hardware match (the open conversion provider) |
| `research` | no | `true` (conversion-provider-discovery.md §5.6.6): the item exists for research-only use. A client shows the badge `Research preview (non-commercial)` and **never selects it on its own**: it is not in `install --default`, not in an `ensure-for` hardware pass, never pre-ticked, never reported recommended or detected, whatever else the entry says. It forbids `recommended` and `detect` (the generator's `validate_v2` refuses them). No item in the live catalog carries it today (the model builder did until 2026-12-12). Installing such an item lays down its own files and registration only |
| `links` | no | `{ "homepage", "support", "privacy", "eula", "source", "listing" }`, each `https`. `listing` is the target of a link-out item |

**Platforms.** `windows-x64`, `linux-x86_64`, `macos-universal`, `android-arm64`. A client
ignores platforms it does not know.

**`abi` on the `runtime` item** states the class ABI majors that runtime version
*implements*. A client uses it for the runtime a plan is about to install; for the runtime
already on the machine it reads what that runtime's installer recorded
(`HKLM\Software\DisplayXR\Runtime\Abi\<class>` on Windows). With neither, the class ABI is
not checked and the client says so.

#### Asset

```json
"windows-x64": {
 "version": "2.23.0",
 "file": "DisplayXRLeiaSRSetup-2.23.0.exe",
 "size": 31457280,
 "sha256": "<64 lowercase hex>",
 "urls": ["https://github.com/<o>/<r>/releases/download/v2.23.0/<file>",
          "https://api.github.com/repos/<o>/<r>/releases/assets/<id>"],
 "signature": { "kind": "authenticode", "signer": "Leia, Inc." },
 "installer": { "kind": "exe", "args": ["/S"], "scope": "machine", "elevation": "required" },
 "installed": { "kind": "registry_sz", "path": "HKLM\\Software\\DisplayXR\\Plugins\\LeiaSR\\Version" },
 "uninstall": { "kind": "registry_command", "path": "HKLM\\Software\\DisplayXR\\DisplayProcessors\\leia-sr\\UninstallString", "args": ["/S"] }
}
```

| Field | Req | Rule |
|---|---|---|
| `version` | yes | the version of **this file**. It can be older than the item's `version` when the newest release is not listable yet (schema 1's carry-forward) |
| `file` | yes | file name to save as. No path separators |
| `size` | yes | bytes, positive integer |
| `sha256` | yes | 64 lowercase hex, of the file |
| `urls` | yes | non-empty, `https` only, tried in order. Publisher-hosted. A URL under `api.github.com` is fetched with `Accept: application/octet-stream` |
| `signature` | yes, unless `listing` | `{ "kind": "authenticode", "signer": "<CN>" }` (Windows) or `{ "kind": "ed25519", "key_id": "…" }` (Linux). The named signer must be one of the publisher's `signers` for this platform; the registry and the generator's `verify` both check it. **Required on every asset that is not `listing`**: there is no unsigned, hash-pinned-only form. An `ed25519` asset has its signature published **next to it, on the same release**: `<asset>.sig`, one line of standard padded base64 of the 64-byte Ed25519 signature over the asset's exact bytes, then LF (the encoding of `stable.json.sig`). `dxr-get` fetches it from each of the asset's `urls` plus `.sig` (an `api.github.com` URL has none and is skipped). The asset's `sha256` still binds which bytes are installed: the hash **and** the signature are both checked, so one validly signed file cannot stand in for another. A sidecar such as `<asset>.sig.json` is not read |
| `installer.kind` | yes, unless `listing` | `exe` (a self-contained silent installer run with `args`), `msi`, `deb`, `pkg`. A client refuses a kind it does not implement: the Windows engine runs `exe`, the Linux engine `deb` (`apt-get install` of the verified local file, so dependencies resolve from the system's repositories; `args` is not used). A `deb` asset's `file` ends in `.deb`, its `uninstall.name` equals its `installed.package`, and that package is not the runtime's own (`displayxr-runtime`) unless the item is the runtime: the engine and `validate_v2` both refuse otherwise, and before any installer runs the engine also reads the downloaded file's own `Package:` (`dpkg-deb -f`) and refuses a file that is another package (exit 21). There is no "run this script" kind |
| `installer.args` | no | arguments for the silent install. Fixed strings: no placeholders, no shell |
| `installer.scope` | yes | `machine` or `user` |
| `installer.elevation` | yes | `required` or `none`. A client that is not elevated relaunches itself elevated for `required` |
| `installed` | yes, unless `listing` | how to read the installed version. `{ "kind": "registry_sz", "path": "HKLM\\…\\Value" }` (64-bit view), or `{ "kind": "registration_row" }` = the `Version` value of the item's own class row *(planned, step 3)*, or, for a `.deb`, `{ "kind": "dpkg", "package": "<Debian package name>" }`: the version dpkg records for that package when its status is `install ok installed` (the epoch dropped). `{ "kind": "manifest" }` (a POSIX registration manifest's version) stays *planned*: for a package the package manager is the honest source |
| `uninstall` | no | how to remove it. `{ "kind": "registry_command", "path", "args" }` reads a command line from the registry (the class row's `UninstallString`) and runs it with `args`; `{ "kind": "package", "name" }` on Linux: the receipt records `apt-get remove -y <name>`, and the engine runs exactly that as a fixed argv (it accepts no other recorded form). Absent = the client offers no uninstall and says so *(planned, step 3)* Without it the engine can install the item but not remove it: its receipt records no uninstall command, `dxr-get uninstall` refuses with exit 43, and `dxr-get list --json` reports the installed item with `can_uninstall: false` (dxr-get.md § list), so a front end does not offer the removal |
| `listing` | no | `{ "url": "https://…" }`: a **listing-only** asset. Nothing is downloaded or run; the client shows the link. All Android assets are listing-only (ADR-038), and so are `app` and `sdk` items from third parties |


**Mirror (schema 2).** `publish-catalog.yml` runs the generator with `--mirror-base https://dl.displayxr.org/gh`. For every Authenticode-signed asset whose `urls` hold a GitHub release download URL `https://github.com/<o>/<r>/releases/download/<tag>/<file>`, the generator checks `<base>/<o>/<r>/<tag>/<file>` with a HEAD request and, when it answers 200 with exactly the asset's `size`, lists it **first**: `dxr-get` moves to the next URL only when one fails, not when it is slow, and GitHub is very slow on some networks. The client checks `sha256` and the signature whichever URL served the file. A file that is not on the mirror simply keeps its GitHub URLs. Copies are put on the mirror by hand for now (`wrangler r2 object put displayxr-downloads/gh/<o>/<r>/<tag>/<file>`); ed25519 assets are not mirrored, because their `.sig` sits beside each URL.

#### Requires

```json
"requires": [
 { "kind": "runtime", "version": ">=2.66.8" },
 { "kind": "item", "id": "open-conversion", "version": ">=0.1.0" },
 { "kind": "external", "name": "Acme Depth Runtime", "min_version": "3.2",
   "detect": [ { "kind": "registry_sz_min", "key": "HKLM\\SOFTWARE\\Acme\\DepthRuntime", "value": "Version", "min": "3.2" } ],
   "info_url": "https://acme.example/depth-runtime" }
]
```

| Kind | Meaning | What a client does |
|---|---|---|
| `runtime` | the DisplayXR runtime, `>=X.Y.Z` | installs or upgrades the runtime first, as `ensure-for` does today |
| `item` | another catalog item, optional `>=X.Y.Z` | installs it first |
| `external` | something DisplayXR does not ship: a vendor service, a vendor model runtime | **detects** it with the `detect` rules and reports met / unmet before install, with `info_url`. Whether it also installs it depends on the form, below |

An `external` entry has three supported forms:

- **Declared and detected only** (no `asset`). The client installs nothing for it. An unmet
  prerequisite is shown before install with `info_url`; the user may still install the item.
- **Declared with its vendor's own installer.** The entry carries `vendor_setup` and no `asset`:

  ```json
  "vendor_setup": { "id": "ultraleap-tracking", "after": "<one line, at most 399 bytes>",
    "windows-x64": { "version": "6.2.0", "url": "https://…", "size": 629594088, "sha256": "<64 hex>" } }
  ```

  Nothing installs it as part of an item. A front end offers it, and `dxr-get vendor-setup <id>`
  opens it in its own window, where the user accepts the vendor's licence
  ([dxr-get.md](dxr-get.md#a-vendors-own-installer)). `id` names a rule compiled into `dxr-get`,
  which fixes the item, the prerequisite, the signer and the URL pattern; the catalog cannot add
  one. `validate_v2` refuses an entry outside its rule, and a test keeps the generator's copy of
  the rules equal to the compiled ones. `info_url` stays required in practice: a client that does
  not know the key, or the id, ignores it and shows that link.

  To move to a new version: download the vendor's new file, check its signer, then change
  `version`, `url`, `size` and `sha256` together in `scripts/gen_catalog.py`. If the vendor
  replaces the file at an unchanged address, the check fails (21) and the link remains.
- **Declared with its own installer asset.** The entry carries an `asset` keyed by platform,
  with the fields of an item asset (`version`, `file`, `size`, `sha256`, `urls`, `signature`,
  `installer`), signed by a signer delegated to the item's publisher:

  ```json
  { "kind": "external", "name": "Acme Depth Runtime", "min_version": "3.2",
    "detect": [ { "kind": "registry_sz_min", "key": "HKLM\\SOFTWARE\\Acme\\DepthRuntime", "value": "Version", "min": "3.2" } ],
    "info_url": "https://acme.example/depth-runtime",
    "asset": { "windows-x64": {
      "version": "3.2.1", "file": "AcmeDepthRuntimeSetup-3.2.1.exe", "size": 20971520, "sha256": "<64 hex>",
      "urls": ["https://downloads.acme.example/runtime/AcmeDepthRuntimeSetup-3.2.1.exe"],
      "signature": { "kind": "authenticode", "signer": "Acme Displays, Inc." },
      "installer": { "kind": "exe", "args": ["/quiet"], "scope": "machine", "elevation": "required" } } } }
  ```

  The client installs it **when `detect` says it is absent**, and **in order: before the
  item**. A present copy is left alone unless the entry also carries `replace` (below). Its `size` is added to the item's, and the
  total is shown before the user commits. It is fetched and verified like any asset (below).
  Like every asset, it must be signed.

  An entry with an `asset` **must** carry **`terms_url`** (`https`): the licence of the build the asset installs, with
  **`terms_sha256`** (64 lowercase hex digits, the SHA-256 of the licence text at that URL,
  **required** with `terms_url`) and **`terms_size`** (its size in bytes, optional, a positive
  integer). A prerequisite's installer runs silently (`/S`, `/quiet`), which skips its own
  licence page, so the client is where the user meets those terms, and **the client does not
  run that installer until the user has accepted them** (dxr-get.md § Third-party licence
  acceptance): it fetches the text, checks it against `terms_sha256`, shows it with an
  unticked "I agree" box or an "I agree" prompt, and records the acceptance. The hash names
  the exact text accepted, so revised terms (a new hash) are asked for again, and a text that
  does not match the hash is refused. The text must be one a client can show exactly (UTF-8,
  with or without a BOM, or UTF-16 with its BOM, without control characters: dxr-get.md);
  another is never offered, and the prerequisite is not installed. A client never asks for a
  copy it leaves alone. A `terms_url` that is not `https` makes the prerequisite **not
  installable** (fail closed), never a prerequisite without a licence, and so does an `asset`
  with no `terms_url` at all. Validation: an `asset` without `terms_url`, `terms_url` without a
  valid `terms_sha256`, or `terms_sha256` / `terms_size` without `terms_url`, is an error.

  The generator **fails closed**: a prerequisite whose licence text cannot be established
  (no file, no hash, a size that does not match) is listed declared and detected only,
  without an asset, so it is never installed with terms nobody could be shown. A generator
  that resolves the asset from a release takes the licence from **the same release**
  (`asset_source.terms_re`, a full-match regex; a source without one is declared only). **The
  generator downloads the text and hashes it itself**: the release asset's `digest` and `size`
  must agree with the text, or the entry is declared
  only, so a stale hash never reaches clients (who would all refuse the text). The terms shown
  are those of the build installed. **Only a real mismatch delists.** A text that cannot be
  downloaded (a network error) is retried with backoff; if it still fails, the previously
  published licence is kept when it is at the same URL and the publisher's hash and size are
  unchanged (`generate --previous-v2`), otherwise the prerequisite is declared only for that run
  and `pending` reports it, so the publish is repeated. One network error never takes a listed
  prerequisite away from every client.

- **With `replace`: a present copy of a known edition is replaced** (ADR-064 §6
  Amendment 1). Optional, and only next to an `asset`. It says which copies already on the
  machine the client replaces with the asset, while the item is being installed or updated:

  ```json
  "replace": { "when": [
    [ { "kind": "registry_sz_equals", "key": "HKLM\\SOFTWARE\\Acme\\DepthRuntime", "value": "Edition", "equals": "internal" } ],
    [ { "kind": "registry_value_absent", "key": "HKLM\\SOFTWARE\\Acme\\DepthRuntime", "value": "Edition" },
      { "kind": "file_absent_in_registry_dir", "key": "HKLM\\SOFTWARE\\Acme\\DepthRuntime", "value": "", "file": "Licensing.dll" },
      { "kind": "registry_sz_lacks", "key": "HKLM\\SOFTWARE\\Acme\\DepthRuntime", "value": "Version", "substring": "-public" } ]
  ] }
  ```

  `when` is a list of groups; a copy is replaceable when **every** condition of **one** group
  holds. A condition holds only when it is established: a value that cannot be read never
  holds. The version guard: the installed version is read from the asset's `installed.path`,
  or, when the rule carries `version_from` (a non-empty list of `HKLM\...` value paths), from
  the first of those that reads, for a product whose older releases record their version
  somewhere else. It must be readable and not newer than the asset's `version` (equal is
  replaced; two editions may share a number). An optional **`notice`** is text from the
  catalog that a client shows before it replaces a present copy (`dxr-get` prints it as
  `Before <name> is updated: …` and returns it as `notice` on the prerequisite in its plan and
  list JSON), so the user is told before anything on the machine changes. The runtime never
  writes that text: it is catalog data, like the rule itself. A machine can opt out
  (`KeepExistingPrerequisites`, dxr-get.md § Replacing an existing prerequisite).

  | condition `kind` | fields | holds when |
  |---|---|---|
  | `registry_sz_equals` | `key` (`HKLM\...`), `value`, `equals` | the REG_SZ reads and equals `equals` (ASCII case ignored) |
  | `registry_sz_lacks` | `key`, `value`, `substring` (non-empty) | the REG_SZ reads and does **not** contain `substring` (ASCII case ignored). A value that cannot be read does not "lack" it |
  | `registry_value_absent` | `key`, `value` | the key exists and has no string value of that name |
  | `file_absent_in_registry_dir` | `key`, `value` (`""` = the key's default value), `file` | the REG_SZ is an absolute Windows path (no `%`) and `<dir>\<file>` does not exist. `file` is a plain file name |
  | `registry_sz_below` | `key`, `value`, `below` (`A.B.C`) | the REG_SZ reads, starts with a digit, and is older than `below` (`dxr_vercmp`: A.B.C, a `+build` or `-tag` suffix is ignored). This is how an *outdated* copy is upgraded |

  These are **not** `detect` kinds: each tests an absence or an exact value, which as evidence
  of a product would match ordinary machines. A `detect` array (and a schema-1 vendor detect
  manifest) cannot carry them; `validate_v2` checks `replace` on its own: only `when`, no
  empty group, only these kinds with exactly their fields, and an `installed.path` on every
  platform's asset. A client that predates `replace` ignores it and keeps the copy.

**Every asset is resumed and verified** (the schema-1 tool's rule, applied to every asset of
a plan since ADR-064 step 2). One item can now mean several downloads: its own asset and the assets of
its external prerequisites. For each one a client resumes an interrupted download with an
HTTP `Range` request, accepts only a complete file of exactly `size` bytes, compares its
SHA-256 with `sha256`, and then checks the signature. All assets of a selection are fetched
and verified before the first installer runs. What `dxr-get` does today, read from
`get_http_win.c` / `get_http_curl.c`, `get_main.c` and `dxr-get.md`: it resumes a `.part` file with `Range` (and
starts over when the server ignores the range), retries transport errors with backoff, falls
back to the next URL, names the finished file by its hash so a cached copy is reused only if
it hashes to the catalog's digest, discards a file whose hash differs, and has no override
for the hash check. What is new is doing that for more than one asset per item, in a stated
order, with the total size known up front.

**EDID ids are little-endian words.** In an `edid` rule, `man` and `prod` are the 16-bit
words at EDID bytes 8-9 and 10-11, **both read little-endian**, written in decimal. That is
how `dxr-get` reads a monitor (`get_detect_win.c`: `edid[8] | edid[9] << 8`) and the convention
of the display plug-in's own table. Dell's bytes `0x10 0xAC` are therefore `man` = `44048`
(`0xAC10`), and product `0x4147` is `prod` = `16711`. It is not the big-endian word the
three-letter PNP id is packed in: a rule written from the PNP id would be `4268` (`0x10AC`)
for Dell and would never match.

`detect` rule kinds:

| `kind` | fields | matches when |
|---|---|---|
| `edid` | `man`, and `prod` **or** `prod_min` + `prod_max` (inclusive) | a present monitor's EDID has that manufacturer id and a product id in range. Both are 16-bit words from EDID bytes 8-9 / 10-11, decimal (Dell = `44048`), the Leia table's convention. |
| `usb` | `vid`, and `pid` **or** `pid_min` + `pid_max` (inclusive) | a present USB device (e.g. a tracking camera) has that VID:PID, decimal. Windows: SetupAPI's `USB` enumerator, so interface children count too. |
| `registry_dword_min` | `key` (`HKLM\...`), `value`, `min` | the DWORD (or decimal REG_SZ), 64-bit view, is `>= min` |
| `registry_sz_min` | `key`, `value`, `min` (dotted version) | the REG_SZ is a version at or above `min` |
| `registry_key_exists` | `key` | the HKLM key exists |
| `file_exists` | `path` | the file exists; an absolute path, no environment expansion |
| `service_exists` | `name` | a Windows service of that name is installed, running or not |
| `probe` | `assets`, optional `version`, `timeout_s` | the vendor's signed probe program finds its device. Schema 2 only, generator-made, display plug-in items only: see [The probe rule](#the-probe-rule) |

Every rule may carry `confidence` (`high` or `low`; required on `edid`, `usb`,
`registry_dword_min`) and `note` (shown as evidence). An `edid` rule with only `man`, or a
`usb` rule with only `vid`, matches any product of that vendor (Dell and Acer ship ordinary 2D
monitors), so it is **always low confidence**, whatever it claims: the generator downgrades it
and `dxr-get` enforces the same. `high` means an unattended install, so the generator allows
it only on evidence that names the product: a product-specific `edid` or `usb` rule, or
`registry_dword_min` (a device count the vendor's own platform reports). A `high` on
`registry_sz_min`, `registry_key_exists`, `file_exists` or `service_exists` — all true on
ordinary machines — is downgraded to `low` with a warning. A rule carries only its kind's fields
plus `kind`, `confidence` and `note`; the generator strips any other key, so a vendor manifest
cannot add unreviewed keys to the signed catalog, and `validate_v2` rejects an item's or an
external requirement's `detect` rule that is not already in that clean form. A malformed rule (a
half or inverted range, a product id given both exactly and as a range, a value outside 16
bits or not an integer) matches nothing. A client treats a rule of an unknown kind as not matched and goes on to
the next rule; the generator drops it. Item ids and aliases `edids`, `usb`,
`display_plugins`, `detected_items` and `probe` are reserved: they are top-level keys of
`dxr-get detect --json`.
`edid` ranges and `usb` are #2737 additions: a `dxr-get` from before them skips a range rule
(no `prod`) and a `usb` rule, which is why the generator still emits one exact `edid` rule per
Leia table row rather than compacting runs into ranges.

#### The probe rule

A `probe` rule names a vendor-signed program that `dxr-get` runs, as a last resort, to
recognise a display before any vendor software is installed (`dxr-get.md` § The probe rule:
when it runs, what its output means, how it is run). One asset per platform, keyed like an
item's `assets`:

```json
{ "kind": "probe", "version": "1.0.0", "timeout_s": 15, "confidence": "high",
  "note": "the display vendor's probe found a connected display",
  "assets": {
    "windows-x64":   { "file": "leiasr-probe-win64.exe", "size": 412345, "sha256": "…",
                       "urls": ["https://github.com/DisplayXR/displayxr-leia-plugin/releases/download/probe-v1.0.0/leiasr-probe-win64.exe",
                                "https://api.github.com/repos/DisplayXR/displayxr-leia-plugin/releases/assets/123"],
                       "signature": { "kind": "authenticode", "signer": "Leia, Inc." } },
    "windows-arm64": { "file": "leiasr-probe-winarm64.exe", "…": "…",
                       "signature": { "kind": "authenticode", "signer": "Leia, Inc." } },
    "linux-x86_64":  { "file": "leiasr-probe-linux-x86_64", "…": "…",
                       "signature": { "kind": "ed25519", "key_id": "ab667d39", "sig": "<base64 of 64 bytes>" } },
    "macos-arm64":   { "file": "leiasr-probe-macos", "…": "…",
                       "signature": { "kind": "developer_id", "team_id": "U94X68N2MW" } } } }
```

| Field | Rule |
|---|---|
| `assets` | non-empty; keys `windows-x64`, `windows-arm64`, `linux-x86_64`, `macos-arm64` only. A platform the release does not have is simply absent |
| `file` | a plain file name (`[A-Za-z0-9][A-Za-z0-9._-]*`) |
| `size` | integer, 1 to 64 MiB |
| `sha256` | 64 lowercase hex digits |
| `urls` | non-empty, https only, tried in order |
| `signature` | per platform, required: Windows `{kind: authenticode, signer}` (the signer must be delegated to the item's publisher for that platform: the generator adds `signers.windows-arm64` with the `windows-x64` subjects when an arm64 build is listed); Linux `{kind: ed25519, key_id, sig}` with the detached signature **inline**, by a key delegated for `linux-x86_64`; macOS `{kind: developer_id[, team_id]}` |
| `archive` | macOS only: `zip`, present only when the vendor publishes the build zipped; a bare universal binary has none |
| `timeout_s` | integer 1–60; `dxr-get` uses 15 when it is absent |
| `confidence` | `high` allowed: the vendor's own signed program finding its device names the product |

Where a probe may appear: only in a `display_processor` item's own `detect` list. A vendor's
`displayxr-detect.json` and an external requirement's `detect` cannot carry one (the generator
drops it from a manifest; `validate_v2` refuses it anywhere else), so the only probe in the
catalog is the one the generator resolved and verified itself. `probe` is a reserved item id.

**How the generator resolves it** (`resolve_probe` in `scripts/gen_catalog.py`, schema 2
only, run by `publish-catalog.yml` with the PowerShell verifier):

1. The newest **published** release of `LeiaInc/LeiaSR-Runtime` tagged `probe-vX.Y.Z`. Drafts
   (no public URL) and pre-releases are skipped; when only those exist the run WARNs and says
   to publish one.
2. `SHA256SUMS` from that release. Each platform asset present is downloaded and must equal
   both the release's own size and its `SHA256SUMS` line.
3. Windows: its Authenticode signer must be one of the catalog's Windows signers. Linux: the
   release must also carry `<file>.sig` (below), and it must verify under a first-party Linux
   key; the signature is copied into the rule. macOS: size and hash only; the macOS consumer
   checks the Developer ID.
4. A platform that is missing or fails a check is left out with a WARN; the rest are listed.
   No release, an unreadable one, or no platform left: WARN and **no probe rule**. A probe
   never fails the catalog build. The rule is appended to the `leia-sr` item's `detect` list.

**The Linux signature.** The vendor does not sign its Linux build, so it is signed by
DisplayXR's own Linux signing key, as every other Linux asset is (ADR-064 step 5): a detached
Ed25519 signature. It lives **inline in the signed catalog** rather than as a `<url>.sig`
beside the file, because the file is hosted on the vendor's release, not ours. Producing it
is a manual step per probe release, before the catalog run that should list it, with the
same script and provider workflow as every other Linux asset (`release-signing.md` §
*Linux: detached signatures*):

```bash
scripts/sign_linux_release_asset.sh LeiaInc/LeiaSR-Runtime probe-vX.Y.Z leiasr-probe-linux-x86_64
```

It dispatches the provider's `sign-detached`, checks the returned signature against the
bytes on the release (size and GitHub's digest) and uploads `leiasr-probe-linux-x86_64.sig`
to that release, so it needs write access to the vendor's release; without it, hand the
`.sig` to the vendor to attach. Then re-run `publish-catalog.yml`. The generator reads the
`.sig` from the release, verifies it again and copies it into the rule.

Until the `.sig` is on the release, the catalog lists the other platforms and WARNs that
the Linux probe is left out. No weaker path exists: a hash pinned in the signed catalog is
not enough for a Linux asset.

#### Licence

```json
"license": {
 "class": "paid",
 "spdx": "LicenseRef-Acme-EULA",
 "price_label": "from US$49",
 "purchase_url": "https://acme.example/buy/depth-pro",
 "sources": ["hardware", "key", "trial"],
 "activation": ["deep_link", "key"]
}
```

| Field | Rule |
|---|---|
| `class` | `open` (an OSI licence, `spdx` required), `free` (no charge, proprietary), `paid`, `hardware` (licensed with the vendor's hardware) |
| `spdx` | SPDX expression or `LicenseRef-…`. The full text is at `links.eula` |
| `price_label` | free text, shown as written. DisplayXR does not parse or verify it and takes no part in the sale |
| `purchase_url` | `https`, the **vendor's** checkout. Required for `paid` |
| `sources` | which entitlement sources the item may use, any of `hardware` (entitled by a connected display), `key` (a purchased or issued key), `trial` (a time-limited trial the plug-in grants), `oem` (an entitlement that came with the machine). Lets a front end say "included with supported displays" or "free trial" before install. Absent = no statement |
| `activation` | which user-driven methods the plug-in supports: `deep_link` (`displayxr://activate`), `key` (a pasted key stored as a `secret` setting). Required when `sources` includes `key`. `hardware`, `oem` and `trial` need no activation |

The catalog describes the terms. The **state** on a machine comes from the installed plug-in
through its licence-state slot *(planned, step 6)*, never from the catalog:

| Reported field | Req | Values |
|---|---|---|
| state | yes | `licensed`, `trial`, `expired`, `unlicensed` |
| message | no | one line for the user |
| purchase URL | no | overrides the manifest's `purchase_url` when present |
| source | no | `hardware`, `key`, `trial`, `oem`: where the current entitlement comes from |
| expiry | no | when the current entitlement ends (a trial, a term licence). Absent = it does not end |

`licensed` with source `hardware` is a first-class state: the connected display entitles the
user with no purchase and no click, and a front end shows "Included with your display" and
no Buy / Activate action. A front end shows `expiry` when it is present.

Installing never needs a licence, an account or a key. Any hardware or entitlement check is
made inside the vendor's own binary; the runtime and any public adapter in front of vendor
code only carry the state it reports. There is no DRM in the runtime.

### Trust

**Every installable binary is signed.** An item with a fetchable asset is listed only if the
installer and the component binaries it installs are signed by a signer delegated to its
publisher. `dxr-get` does not write `Trust\Allowlist` rows (the #2702 rule), so an unsigned
component binary could not pass the load gate, and the catalog does not list one.

**Tiers.** `listed`: the manifest validated and the assets are signed by the publisher's
delegated signer; DisplayXR has not tested the item. `verified`: the same, plus `conformance`
records a passed class conformance run. A client shows the tier wherever it shows the item.

**What a client checks before running an installer**, in order, failing closed:

1. the catalog signature, `expires` and serial (§ Signing and expiry);
2. the asset is not in `revoked`;
3. size and SHA-256 of the download equal the asset's;
4. the asset has a `signature`, the OS check passes (`WinVerifyTrust`), and the signer is one
   of the **item's publisher's** `signers` for this platform. There is no compiled-in signer
   list in a schema-2 client, and no way to install an asset without a signature.

**`provenance`** says how the *installed component binaries* (the DLL the loader opens, not
the installer) pass the load-time gate (plugin-discovery.md §4.3). It is informational: the
gate decides at every load from the file in front of it, and the engine writes nothing for it.

```json
"provenance": { "mode": "signed" }
```

| `mode` | Meaning |
|---|---|
| `signed` | the binaries carry the publisher's signature and read `signed` at the gate. The only mode on Windows |
| `platform-trusted` | POSIX packages installed into the root-owned locations the gate already vouches for |

**Registry rules** *(planned, step 1)*. A manifest is merged only if: its publisher exists
and the pull request comes from that publisher's registered maintainers; every URL is
`https` and resolves; the downloaded asset's size and hash match; every fetchable asset
is signed, the signature verifies and its signer is delegated to the publisher; `registered_id` is not claimed by
another publisher's item; and, for `verified`, the conformance report is attached. A new
publisher, and a new signer for an existing one, need a maintainer's review.

### Worked examples

Sizes, hashes, dates, floors, licence ids and third-party names in these examples are
illustrative. `acme` and `handco` are placeholders, not real publishers. The first example
has the exact shape the generator emits; the others show fields that are specified here and
filled in when an item is actually listed.

A display processor (the first-party Leia SR plug-in, as the generator emits it today; it
adds no `abi`, `tier` or `uninstall` because schema 1 does not carry them):

```json
{
 "id": "leia-sr",
 "aliases": ["leia_plugin"],
 "class": "display_processor",
 "registered_id": "leia-sr",
 "name": "Leia SR display processor",
 "publisher": "displayxr",
 "version": "2.23.0",
 "requires": [ { "kind": "runtime", "version": ">=2.66.8" } ],
 "assets": {
  "windows-x64": {
   "version": "2.23.0",
   "file": "DisplayXRLeiaSRSetup-2.23.0.exe",
   "size": 31457280,
   "sha256": "<64 hex>",
   "urls": ["<release URL>", "<API asset URL>"],
   "signature": { "kind": "authenticode", "signer": "Leia, Inc." },
   "installer": { "kind": "exe", "args": ["/S"], "scope": "machine", "elevation": "required" },
   "installed": { "kind": "registry_sz", "path": "HKLM\\Software\\DisplayXR\\Plugins\\LeiaSR\\Version" }
  }
 },
 "detect": [
  { "kind": "edid", "man": 44048, "prod": 16711, "confidence": "high", "note": "DELL_8K32" },
  { "kind": "registry_dword_min", "key": "HKLM\\SOFTWARE\\Dimenco\\Simulated Reality",
    "value": "NConnectedDevices", "min": 1, "confidence": "high", "note": "…" }
 ]
}
```

The open conversion provider (first-party, open licence, in the recommended set):

```json
{
 "id": "open-conversion",
 "class": "conversion_provider",
 "registered_id": "open-conversion",
 "name": "DisplayXR open conversion provider",
 "summary": "2D to 3D conversion with open models. The default converter.",
 "publisher": "displayxr",
 "tier": "verified",
 "conformance": { "suite": "selftest", "runtime": "2.69.2", "date": "2026-11-20", "report_url": "https://…" },
 "version": "0.1.1",
 "abi": { "conversion_provider": { "min": 1, "max": 1 } },
 "runtime": { "min": "2.45.0" },
 "recommended": true,
 "license": { "class": "open", "spdx": "BSL-1.0" },
 "assets": {
  "windows-x64": {
   "version": "0.1.1", "file": "DisplayXROpenConversionSetup-0.1.1.exe", "size": 12582912, "sha256": "<64 hex>",
   "urls": ["https://github.com/DisplayXR/displayxr-conversion-open/releases/download/v0.1.1/DisplayXROpenConversionSetup-0.1.1.exe"],
   "signature": { "kind": "authenticode", "signer": "Leia, Inc." },
   "installer": { "kind": "exe", "args": ["/S"], "scope": "machine", "elevation": "required" },
   "installed": { "kind": "registration_row" },
   "uninstall": { "kind": "registry_command", "path": "HKLM\\Software\\DisplayXR\\ConversionProviders\\open-conversion\\UninstallString", "args": ["/S"] }
  }
 },
 "provenance": { "mode": "signed" },
 "links": { "source": "https://github.com/DisplayXR/displayxr-conversion-open" }
}
```

A vendor-licensed conversion provider with an external prerequisite (third party, paid,
its model runtime installed separately by the user):

```json
{
 "id": "acme.depth-pro",
 "class": "conversion_provider",
 "registered_id": "acme-depth-pro",
 "name": "Acme Depth Pro",
 "publisher": "acme",
 "tier": "verified",
 "conformance": { "suite": "selftest", "runtime": "2.69.2", "date": "2026-11-20", "report_url": "https://acme.example/dxr-conformance/1.4.0" },
 "version": "1.4.0",
 "abi": { "conversion_provider": { "min": 1, "max": 1 } },
 "runtime": { "min": "2.60.0" },
 "requires": [
  { "kind": "runtime", "version": ">=2.60.0" },
  { "kind": "external", "name": "Acme Depth Runtime", "min_version": "3.2",
    "detect": [ { "kind": "registry_sz_min", "key": "HKLM\\SOFTWARE\\Acme\\DepthRuntime", "value": "Version", "min": "3.2" } ],
    "info_url": "https://acme.example/depth-runtime" }
 ],
 "license": {
  "class": "paid", "spdx": "LicenseRef-Acme-EULA", "price_label": "from US$49",
  "purchase_url": "https://acme.example/buy/depth-pro", "sources": ["hardware", "key", "trial"], "activation": ["deep_link", "key"]
 },
 "assets": {
  "windows-x64": {
   "version": "1.4.0", "file": "AcmeDepthProSetup-1.4.0.exe", "size": 18874368, "sha256": "<64 hex>",
   "urls": ["https://downloads.acme.example/dxr/AcmeDepthProSetup-1.4.0.exe"],
   "signature": { "kind": "authenticode", "signer": "Acme Displays, Inc." },
   "installer": { "kind": "exe", "args": ["/quiet"], "scope": "machine", "elevation": "required" },
   "installed": { "kind": "registration_row" },
   "uninstall": { "kind": "registry_command", "path": "HKLM\\Software\\DisplayXR\\ConversionProviders\\acme-depth-pro\\UninstallString", "args": ["/quiet"] }
  }
 },
 "provenance": { "mode": "signed" },
 "links": { "support": "https://acme.example/support", "privacy": "https://acme.example/privacy", "eula": "https://acme.example/eula" }
}
```

Installing it is free. With the prerequisite missing the client says so before install and
shows `info_url` (this example uses the detection-only form). After install the provider
reports its own state: `licensed` with source `hardware` on a machine whose display entitles
it, otherwise `trial` or `unlicensed`; while it is `unlicensed` or `expired` selection falls
through to the next conversion provider.

An input provider with an external prerequisite and a **bounded runtime range** (third
party, Listed tier; its tracking service is installed separately, detection-only form):

```json
{
 "id": "handco.hands",
 "class": "input_provider",
 "registered_id": "handco-hands",
 "name": "Handco Hands",
 "publisher": "handco",
 "tier": "listed",
 "version": "0.3.0",
 "abi": { "input_provider": { "min": 1, "max": 1 } },
 "runtime": { "min": "2.60.0", "max": "2.69.99" },
 "requires": [
  { "kind": "runtime", "version": ">=2.60.0" },
  { "kind": "external", "name": "Handco Tracking Service", "min_version": "6.0",
    "detect": [ { "kind": "registry_key_exists", "key": "HKLM\\SOFTWARE\\Handco\\TrackingService" } ],
    "info_url": "https://handco.example/tracking-service" }
 ],
 "license": { "class": "free", "spdx": "LicenseRef-Handco", "sources": ["hardware"] },
 "assets": {
  "windows-x64": {
   "version": "0.3.0", "file": "HandcoHandsSetup-0.3.0.exe", "size": 2097152, "sha256": "<64 hex>",
   "urls": ["https://github.com/handco/dxr-hands/releases/download/v0.3.0/HandcoHandsSetup-0.3.0.exe"],
   "signature": { "kind": "authenticode", "signer": "Handco Ltd" },
   "installer": { "kind": "exe", "args": ["/S"], "scope": "machine", "elevation": "required" },
   "installed": { "kind": "registration_row" },
   "uninstall": { "kind": "registry_command", "path": "HKLM\\Software\\DisplayXR\\InputProviders\\handco-hands\\UninstallString", "args": ["/S"] }
  }
 },
 "provenance": { "mode": "signed" },
 "links": { "support": "https://github.com/handco/dxr-hands/issues", "privacy": "https://handco.example/privacy" }
}
```

`runtime.max` is set when the publisher knows the item works only up to a runtime version.
An input provider is the usual case today: the devices it returns are the runtime's internal
device struct, which the input ABI major does not cover (ADR-063), so a provider is good for
the runtime range it was built and tested against. A client refuses to install the item on a
runtime outside the range and says which versions it needs; it never downgrades the runtime
to fit. `requires` carries the floor only, so the `runtime` object is where an upper bound
lives.

A workspace controller (no class ABI: it is a process contract over IPC, so compatibility
is the runtime range alone):

```json
{
 "id": "displayxr-shell",
 "class": "workspace_controller",
 "registered_id": "shell",
 "name": "DisplayXR Shell",
 "publisher": "displayxr",
 "version": "2.4.2",
 "runtime": { "min": "2.60.0" },
 "assets": {
  "windows-x64": {
   "version": "2.4.2", "file": "DisplayXRShellSetup-2.4.2.exe", "size": 12582912, "sha256": "<64 hex>",
   "urls": ["https://github.com/DisplayXR/displayxr-shell-releases/releases/download/v2.4.2/DisplayXRShellSetup-2.4.2.exe"],
   "signature": { "kind": "authenticode", "signer": "Leia, Inc." },
   "installer": { "kind": "exe", "args": ["/S"], "scope": "machine", "elevation": "required" },
   "installed": { "kind": "registration_row" },
   "uninstall": { "kind": "registry_command", "path": "HKLM\\Software\\DisplayXR\\WorkspaceControllers\\shell\\UninstallString", "args": ["/S"] }
  }
 }
}
```

### Compatibility with schema 1

What deployed `dxr-get` builds do was read from `src/xrt/targets/get/get_main.c` on `main`
(not tested against a running binary):

| Behaviour | Where | Consequence |
|---|---|---|
| A catalog whose `schema` is not the number `1` is "unsupported schema", exit 10 (offline) | `load_catalog` | **Schema 2 cannot be served at the schema-1 URL.** It is a separate document, `catalog/v2/stable.json` |
| Every field is looked up by name (`cJSON_GetObjectItemCaseSensitive`); nothing enumerates keys | `jstr`, `win_block`, `plan_one`, `fetch_component` | unknown keys are ignored, at the top level, in a component and in a `windows` block |
| Components are looked up by the three names the code knows | `component`, `make_plan` | unknown components are ignored |
| A `detect` rule of an unknown `kind` is skipped | `detect_match` | new rule kinds would not break a schema-1 client |
| The signature covers the exact bytes; the payload signer must be in the catalog **and** in the compiled-in list | `load_catalog`, `fetch_component` | any byte change to the schema-1 file needs the same key, and a new signer cannot be introduced through schema 1 |
| The accepted serial is one registry value, `HKLM\SOFTWARE\DisplayXR\Update\CatalogSerial`, and a lower serial is refused | `load_catalog` | see the serial rule below |

Rules that follow:

- **Schema 1 is frozen.** Its shape, key order and encoding do not change, and it keeps being
  published at its URL for as long as a `dxr-get` that reads only schema 1 is in service (the
  browser installer embeds the `dxr-get` of its pinned runtime). `scripts/tests/test_gen_catalog.py`
  pins the bytes the generator writes for a fixed input.
- **Schema 2 is derived, not regenerated.** For the three schema-1 components,
  `build_catalog_v2` is a pure function of the schema-1 catalog of the same run: same
  serial, same assets, same hashes, same signer. It does not download or verify anything a
  second time, so the two documents cannot disagree about a file.
- **Schema 1 stays at three components.** Components that schema 1 cannot describe are
  listed in schema 2 only (`V2_ONLY_COMPONENTS`, see [Generating it](#generating-it)). They
  never enter the schema-1 document, so its bytes for a given input do not change.
- **Serials.** Both documents carry the same serial. A schema-2 client keeps its rollback
  serial in its own value (`CatalogSerialV2`), so an older schema-1 catalog accepted by an
  old `dxr-get` on the same machine can never make it refuse a schema-2 catalog, or the
  reverse.
- **Names.** A schema-2 client resolves a component by `id` or `aliases`, so the schema-1
  names in installers' command lines (`ensure-for browser`, `--for leia_plugin`) keep working.
- **Unknown values.** A schema-2 client ignores unknown keys, skips an item whose `class`,
  platform or `installer.kind` it does not know, and treats an unknown `detect` kind as not
  matched. It refuses, rather than skips, an unknown `signature.kind` and an installable
  asset with no `signature`.

### Signing and expiry

- One Ed25519 signature over the exact bytes of the document, in `stable.json.sig`, the same
  format and (today) the same key as schema 1. `gen_catalog.py verify` accepts both schemas
  and, for schema 2, also checks the structural rules above.
- `expires` = `generated` + 30 days. An expired catalog is *offline*: a client may do
  nothing on its authority. It never blocks anything already installed.
- A lower `serial` than the last accepted one is refused.
- **Root keys** *(planned, step 2)*: a schema-2 client compiles in two keys, the active one
  and a standby whose seed is kept offline. Rotation switches the signing secret to the
  standby and adds a new standby in the next client release.
- **Publisher signers** are data in the signed index. Adding one, replacing one and removing
  one are registry changes that take effect with the next index, with no client release. An
  offline client can act on a removed signer for at most the remaining life of the index it
  holds, 30 days.
- **`revoked`** lists asset digests to refuse regardless of signer, for one bad build.

### Generating it

```
python scripts/gen_catalog.py generate --out out --out-v2 out-v2 --no-sign
python scripts/tests/test_gen_catalog.py
```

`--out-v2` must be a different directory from `--out`. Without `--out-v2` the generator
behaves exactly as before; `publish-catalog.yml` does not pass it.

**Components listed in schema 2 only.** `V2_ONLY_COMPONENTS` in the generator holds the
first-party providers schema 1 has no words for. They are read from their own releases in
the same run (`build_extra_components`), with the same rule as schema 1: an asset is listed
only when its Authenticode signature is valid with a listed signer.

**Linux assets (ADR-064 step 5).** A component row with a `linux` entry (today the model
builder: `displayxr-model-builder_<v>_amd64.deb`, dpkg package `displayxr-model-builder`, from
its `model-builder-v*` release in `displayxr-conversion-open`) gets a `linux-x86_64` asset
(`linux_block`) only when **the same release carries `<asset>.sig`** (that exact name) **and it
verifies** under one of `SIGNERS_LINUX`, the first-party publisher's Ed25519 keys. The asset is
then `signature: {kind: ed25519, key_id}` (the key that verified), `installer: {kind: deb}`,
`installed: {kind: dpkg, package}`, `uninstall: {kind: package, name}`, and the publisher lists
its `linux-x86_64` signers. Otherwise the item keeps its Windows asset alone and the run prints
why (no key delegated yet, no `.sig`, a `.sig` that does not verify); nothing fails.

The consequence: **a Linux asset is listed only once the signing provider has signed it.** A
release made while the provider is unreachable has no `.sig`, and stays out of the catalog's
Linux assets until it is signed and the catalog is generated again. `SIGNERS_LINUX` holds the
one production key (`ab667d39`; its private half is the signing provider's secret and exists
nowhere else, release-signing.md "Linux: detached signatures"), and the model builder's
`model-builder-v1.2.0` release carries its `.sig`, so the model builder **is** listed with a
`linux-x86_64` asset and the first-party publisher with that `linux-x86_64` signer.

**Publishing.** Schema 2 is published: the repository variable `DXR_PUBLISH_CATALOG_V2` is
`true`, and `publish-catalog.yml` runs on every push to `main` that touches the generator. A
merge that changes what the generator emits therefore publishes it. Two side effects of Linux
assets on every publish run:

- the run **downloads each listed `.deb`** (the model builder's is about 250 MB) to check its
  size, sha256 and detached signature before it lists it;
- a `.deb` or `.sig` that cannot be downloaded in that run (or a signature that does not
  verify) **drops that Linux asset from that run's catalog, with a warning only**: the run
  succeeds, the item keeps its Windows asset, and the next run lists it again.

`scripts/sign_asset.py` is
the reference signer and verifier the provider step can call, and what the tests use with
throwaway keys. `gen_catalog.py verify --assets DIR` checks every Linux asset found in `DIR`
(with its `.sig`) as `dxr-get` does: size, sha256, and the signature under the key the asset
names.

| Pin (`versions.json`) | Item `id` | Class | What schema 1 could not say | Where the number comes from |
|---|---|---|---|---|
| `conversion_open` | `open-conversion` | `conversion_provider` | `recommended: true`, the converter a setup UI pre-ticks (ADR-064 §7) | no floor is declared by that repository, so none is written |
| `leia_conversion` | `leia-conversion` | `conversion_provider` | an external prerequisite (the NeurD runtime), declared and detected only | floor = `DXR_CONV_MIN_RUNTIME_VERSION` in its `CMakeLists.txt` at the released tag |
| `ultraleap` | `ultraleap` | `input_provider` | an **exact** runtime range and an external prerequisite (the Ultraleap tracking software) | `runtime.min == runtime.max` = `DXR_RUNTIME_GIT_TAG` in its `CMakeLists.txt` at the released tag |
| `tracking_open` | `open-tracking` | `tracking_provider`, `also_provides` `input_provider` `open-tracking-hands` | one asset, two registered roles. Not `recommended` and no `detect`: it opens a camera, so the user picks it | floor = `DXR_TRACKING_MIN_RUNTIME_VERSION` in its `CMakeLists.txt` at the released tag; **no** `runtime.max` (below) |
| `shell` | `displayxr-shell` | `workspace_controller` | nothing schema 1 lacks words for; it was simply never one of the three frozen names. Not `recommended` and no `detect`: a setup UI lists it **unticked** and `install --default` never installs it | floor = `MIN_RUNTIME_VERSION` in its installer at the released tag, located through `downstream-pins.json` `consumer_floors` (`declared_floor`), the literal the drift audit checks |
| `gauss_demo`, `modelviewer_demo`, `mediaplayer_demo`, `avatar_demo`, `earthview_demo`, `marble_demo` | `splat-viewer`, `model-viewer`, `media-player`, `avatar`, `earthview`, `marble` | `app` | nothing; they were never schema-1 names. Not `recommended`, no `detect`: listed unticked. `installed` = `HKLM\Software\DisplayXR\Demos\<X>\Version`, `uninstall` = the ARP key `DisplayXR<X>`'s `UninstallString` with `/S`, both written by each demo's own installer, so a demo the bundle installed is recognised. The meta-installer fetches Avatar, EarthView and Marble through `dxr-get install` when ticked instead of embedding them | floor = `!define MIN_RUNTIME_VERSION` in the demo's installer script at the released tag (`floor: {file, nsis_define}`); the media player's installer declares none, so none is written |
| `play` | `dxr-play` | `app` | nothing; new with its first release (v0.1.3). Not `recommended`, no `detect`: listed unticked. `installed` = `HKLM\Software\DisplayXR\Play\Version`. **No `uninstall` rule yet**: its silent uninstall is not ready to be run unattended | floor = `min_runtime` in its `kit.json` at the released tag (`json_key`); no floor is written when it cannot be read |

Rules that follow from "never guessed":

- The Shell's installer refuses a runtime below its floor (exit 5), so the item is **not
  listed at all** when the floor cannot be read. The floor lives in the private source
  repository, so the token of the generator run must be able to read it. `publish-catalog.yml`
  mints its token for the browser repositories only today: `displayxr-shell-pvt` has to be
  added to that list **before schema-2 publishing is turned on**, or the Shell stays unlisted
  (with a warning, never a guess).
- The Shell item's `installed` and `uninstall` both read its registration row
  (`WorkspaceControllers\shell\Version`, `...\UninstallString`), so a Shell installed by the
  bundle or by hand is recognised as installed, and shown as an update when it is older.
- Its installer arguments are `/S` and nothing else: the launch hotkey is the user's setting
  (workspace-controller-registration.md, "Choosing the hotkey when a controller is
  installed"), not an installer argument the catalog could carry. An install through
  `dxr-get` keeps whatever the user has, or the default on a new machine.
- No `license` is written for the Shell: none of the four licence classes says "free for
  non-commercial use", and the generator does not guess.
- A component with no `versions.json` pin has no release yet and is not listed (and costs
  no network access). `play` is in that state today
  (versions-json-autobump.md, "A component with no release yet").
- If the Ultraleap provider's runtime pin cannot be read at its tag, the item is **not
  listed at all**: without the range it would read as "works on any runtime".
- The open tracking provider's hands role also fills raw `struct xrt_device` (ADR-063), but
  its item carries a **floor only**: `runtime.max` is for a known break, and "a header the
  hands role shares changed" is detected on the runtime side by its `downstream-pins.json`
  `layout` track, which opens a repin PR (a rebuild request) instead of predicting a break.
  Until a release sets `DXR_TRACKING_MIN_RUNTIME_VERSION` the item is listed with **no** floor
  (warned; its v0.1.x releases do not set it). It is one item, not two, because one installer
  lays down and removes both registrations: two items would each claim the other's files.
- The NeurD prerequisite's Windows `asset` is the public build that is free on Leia displays:
  the `-leia-win64.exe` installer of the latest published release of `LeiaInc/NeurD-Runtime`,
  signed by Leia, Inc. The generator (`asset_source` on the entry, `resolve_external_assets`)
  downloads, hashes and signer-checks it at each run, like an item asset. If that release
  cannot be read or verified, the entry is published declared and detected only, never with an
  unverified asset. It carries no `info_url`: no page that names the technology is shown to the
  user. It does carry `terms_url`, `terms_sha256` and `terms_size` for the `EULA.txt`
  published on the same release (`terms_re`); a release without one is listed without the
  asset (above). The licence must be accepted before the installer runs, because it runs with
  `/S` and its own licence page never appears. Replacing an edition already present runs that
  installer too, so it asks for the same acceptance. It is installed when the detect rule is unmet. Since ADR-064 §6 Amendment 1 a NeurD
  already present is also replaced with it, when leia-conversion is installed or updated, if
  it is an internal or research build: NeurD's installer registers `Edition` (`internal`,
  `leia` = the public build, or an OEM licence name) from the build after 0.5.1 on, and an
  older one without `Edition` is internal or public when its install directory (the key's
  default value) holds no `LexActivator.dll`, which only OEM-licensed editions ship. The
  entry's `replace` therefore holds for `Edition` = `internal`, or for no `Edition`, no
  `LexActivator.dll` and no `-leia` in `Version` (`registry_sz_lacks`). That last condition
  keeps out a public build from before `Edition` existed: its `Version` carries `-leia`
  (`0.5.1-v0.5.1-leia1-DEV+214.4278742`), internal ones do not (`0.5.0+207.36565b7`,
  `0.5.1-v0.5.1-rc3-QA+18.abcdef0`), and since equal versions are replaced, without it every
  install or update of leia-conversion would reinstall the same ~279 MB public build under
  UAC. A copy with `Edition` `leia` is replaced only when its `Version` is exactly that of an
  older public release: `asset_source.superseded` makes the generator add one group per
  published release older than the listed one, naming the version in that release's file name.
  It is exact because `dxr-get` compares `A.B.C` only, so `0.5.2-rc6` and `0.5.2-rc8` are equal
  to it and a looser rule could put a newer build back. Any other `Edition` is never replaced, nor is a copy
  newer than the catalog's, nor anything on a machine with `KeepExistingPrerequisites`. The
  generator writes `replace` only next to a resolved asset.
- Its floor and its one detect rule are the **Windows** facts: 0.4.6 (the provider's
  `MinVersion`) and the `Version` value under `HKLM\SOFTWARE\LeiaInc\NeurD`, which NeurD's own
  installer writes. The rule's `note` says what it does not see. The Linux facts (below) are
  recorded here and in the generator, not in the document.

- The Leia SR display plug-in (`leia-sr`) declares the **LeiaSR runtime** as an external
  prerequisite, floor 1.34.8. Its Windows `asset` comes from the public **GitHub releases of
  `LeiaInc/LeiaSR-Runtime`** (`asset_source` with `select: highest_version` in the generator,
  `pick_release()`). The generator lists the repository's releases (never `/releases/latest`,
  which the repository's `probe-vX.Y.Z` line can hold) and considers only published releases
  (never a draft) tagged `vX.Y.Z[-pre]` (never a `probe-` tag) that carry both the Windows
  installer (`LeiaSR-Runtime-*-win64.exe`) and the licence (`LeiaSR-Runtime-EULA.txt`
  exactly); a release without its licence is not eligible. Of those it takes the highest
  final release by semver (final = a bare `vX.Y.Z` tag **and** GitHub's `prerelease` flag
  false; a suffixed tag, or a bare tag still flagged prerelease, is a prerelease), and a
  prerelease (`v1.39.1-rc2-QA`) only when no eligible final exists: once a final is published, a later prerelease waits for its own final. Highest
  means version order, never date; a prerelease sorts below the final of the same X.Y.Z. The
  listed `version` is X.Y.Z (schema 2), so `v1.39.1-rc2-QA` is listed as `1.39.1`. The
  installer is downloaded and must match the release's size and digest and carry an
  Authenticode signature by Leia, Inc.; its two `urls` are the release download and the API
  asset URL. The licence asset becomes `terms_url`, its downloaded text `terms_sha256` /
  `terms_size`. Anything that does not check out leaves the entry declared and detected only;
  there is no other source to fall back to. Leia never replaces a release's assets in place (a
  fix ships as a new tag), so the pinned size and sha256 stay valid for a tag. The generator
  also supports a GitHub source with `prerelease_ok` (newest published release, never a
  draft) and an `enabled: false` switch.
  It is met by a 1.39+ runtime (`HKLM\SOFTWARE\LeiaInc\LeiaSR\Install\InstalledVersion`,
  the first installer that writes it), by its Add/Remove Programs entry
  (`HKLM\SOFTWARE\WOW6432Node\...\Uninstall\Simulated Reality Platform`, `DisplayVersion`: LeiaSR's installer is 32-bit, so its entry is in the 32-bit view, which dxr-get only reaches by naming WOW6432Node), **or by any SR platform at
  all** (the `SR Service` Windows service, which every LeiaSR runtime installs and its uninstaller removes; not `HKLM\SOFTWARE\Dimenco\Simulated Reality`, which 1.39's uninstaller leaves behind), so it installs
  only on a machine with no LeiaSR runtime. Its `replace` rule (a copy whose Add/Remove
  Programs `DisplayVersion` is older than the listed asset, with a `notice`, the version read
  from `InstalledVersion` and then `DisplayVersion`) is **switched off**: the generator emits it
  only once `replace_from_asset` names a version and the listed asset is at least that
  version. It waits for the first LeiaSR build whose installer keeps a display maker's
  install-time settings across an upgrade (David, 2026-12-03). Installs it triggers pass
  `/S /SOURCE=displayxr`, so the runtime records DisplayXR as their source; a silent install
  never downgrades. `dxr-get` compares `A.B.C` only (`dxr_vercmp` stops at `+`), so a LeiaSR
  build number (`1.39.0+3696`) cannot be a floor today. Only `windows-x64` is listed: the
  Linux engine (ADR-064 step 5) has no external prerequisite with a Linux asset to install yet,
  none runs on macOS, and the catalog has no Windows-on-Arm key
  (Leia's arm64 file is a zip, not an installer).

**What an external prerequisite cannot say.** Found while encoding NeurD; none of it is
worked around with an invented key or detector kind.

| Fact about NeurD | Expressible today | Why not |
|---|---|---|
| Windows floor 0.4.6 | yes: `min_version`, and `registry_sz_min` with `min` | |
| Linux: 0.4.6 converts, look-around needs 0.5.0 | **no** | `min_version` is one string for every platform; only `asset` is keyed by platform |
| Windows: registered under `HKLM\SOFTWARE\LeiaInc\NeurD` | yes: `registry_sz_min` | |
| Windows: found on `PATH` | **no** | no detector resolves a library name on `PATH` |
| Windows and Linux: the `NEURD_PATH` environment variable | **no** | no detector reads an environment variable; `file_exists` takes an absolute path with no expansion, on purpose |
| Linux: `/opt/immersity/neurd-runtime` | **partly** | since step 5 each engine reads `file_exists` paths of its own platform's shape (the Windows engine a drive path, the Linux engine an absolute POSIX path with no `$`, `%` or `..`), so a POSIX rule is now expressible; `detect` rules still carry no platform key |
| Linux: the version in that directory's `VERSION.txt` | **no** | no detector reads a version from a file |
| macOS: nothing to install | yes: the item lists no macOS asset | |

Consequences today, all on the safe side: on Windows a NeurD present only through `PATH` or
`NEURD_PATH` is reported as unmet (the item still installs, and the provider finds it); the
authoritative answer on any box is `displayxr-cli conv status`. The Linux engine (ADR-064
step 5) evaluates `file_exists` at an absolute POSIX path; registry, service, EDID and USB rules
never match there (it reads no registry, and gathers no monitor or USB evidence yet). Still
open, as follow-ups to this schema: a platform key on an external entry's `min_version` and
`detect`, a detector that reads a version from a file, one that resolves a library, and the
EDID / USB evidence on Linux (sysfs).
- The Ultraleap asset name carries a build number (`DisplayXRUltraleapSetup-<v>.<build>.exe`);
  the highest build of the pinned version is taken.
- There is no carry-forward for these components yet: it needs a previously *published*
  schema-2 document, and none exists.

The validator additionally checks `runtime`: both bounds are `X.Y.Z`, `min` is not above
`max`, and `min` agrees with a `requires` entry of kind `runtime`.

### Display plug-in detect manifest

A display plug-in describes itself (#2737). Each release may attach a
**`displayxr-detect.json`** asset, schema 1:

```json
{
 "schema": 1,
 "id": "leia-sr",
 "label": "Leia display plug-in",
 "registry_version": "HKLM\\Software\\DisplayXR\\Plugins\\LeiaSR\\Version",
 "requires": { "runtime": ">=2.66.8" },
 "detect": [
  { "kind": "edid", "man": 44048, "prod": 16711, "confidence": "high", "note": "DELL_8K32" },
  { "kind": "registry_dword_min", "key": "HKLM\\SOFTWARE\\Dimenco\\Simulated Reality",
    "value": "NConnectedDevices", "min": 1, "confidence": "high" }
 ]
}
```

| field | required | meaning |
|---|---|---|
| `schema` | yes | `1` |
| `detect` | yes | at least one valid rule (kinds above). Invalid rules are dropped with a warning |
| `id` | no | the schema-2 item id (and `registered_id`) for this plug-in. It **must equal the id the plug-in registers under** (`DisplayProcessors\<id>`, e.g. `leia-sr`), since the runtime and receipts key on it. Used when the generator has no `V2_ITEMS` entry for the component; without it such a component is not listed in schema 2. A first-party component's `V2_ITEMS` identity always wins |
| `label` | no | the schema-2 item `name` in that same case. Never written into schema 1 |
| `registry_version` | no | `HKLM\...\Value` where the plug-in's installer writes its version; becomes `windows.registry_version` |
| `requires.runtime` | no | `>=X.Y.Z`; becomes the component's `requires.runtime`. A floor **above the runtime pinned in `versions.json`** would make every `ensure-for` that detects the plug-in fail with exit 40 on every machine, so the generator then ignores the **whole** manifest (rules too) with a warning and uses the fallback, as for a release without one |

An invalid optional field is ignored with a warning; a manifest with the wrong `schema` or no
usable rule is rejected and the generator uses the fallback. For every `kind: display_plugin`
component the generator fetches the asset from the pinned release. A release without it falls
back to the per-vendor parse (Leia: `leia_edid_table.h` plus the installer CMake floor, as
above). The vendor generates the file at build time from the same table its plug-in reads, so
"the installer thinks this is our panel" and "the plug-in claims it" cannot diverge. Leia does
this from displayxr-leia-plugin#557 on.

Check one locally: `python scripts/gen_catalog.py validate-detect displayxr-detect.json`.
