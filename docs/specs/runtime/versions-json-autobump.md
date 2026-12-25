# `versions.json` auto-bump on component releases

## What `versions.json` is

`versions.json` (at the runtime repo root) is the **tested-together
bundle manifest** consumed by `scripts/setup-displayxr.{sh,bat}` to
install a known-compatible matrix on a developer's box. It pins one
tag per DisplayXR component:

```json
{
  "runtime":     "v1.6.1",
  "shell":       "v1.3.1",
  "leia_plugin": "v1.0.7",
  "mcp_tools":   "v0.3.2",
  "browser":     "v1.0.0",
  "gauss_demo":  "v1.4.3"
}
```

Membership is decided by **"can the desktop orchestrator install it as
a released asset, or does a platform bundle pin it?"**, not by "is it
part of the product?". That is why the Unity and Unreal plug-ins are
deliberately absent (a UPM `.tgz` and a plugin folder are not
installable this way) while the browser, which ships a Windows NSIS
installer and writes its own `HKLM` marker, is present. See "The
browser field" below for its two carve-outs, and "The `cnsdk_services`
field" for the one field that joins on the second clause alone.

Historically this file was manually curated and drifted constantly —
the runtime field was stuck at `v1.5.0` for three releases (v1.5.1,
v1.5.2, v1.6.0, v1.6.1 all came and went). The auto-bump flow below
keeps it in lockstep with reality at no human cost, while still
catching the one structural compat hazard that component CI can't
check (ABI majors).

## Contract: "released = tested"

The working assumption is that **tagging a release in any DisplayXR
component repo implies that component's standalone CI is green and
that whoever cut the release has validated it against the current
runtime**. The auto-bump flow takes that claim at face value and
promotes the tag straight into `versions.json` — direct commit to
`main`, no PR, no review.

The **one exception** is the plug-in ABI contract, which is the only
cross-component invariant that component-internal CI provably cannot
validate. See "ABI gate" below.

## Topology

```
displayxr-shell-pvt ─── tag v* ──┐                ┌──────────────────────────┐
displayxr-leia-plugin ─ tag v* ──┼─ dispatch ──►  │ displayxr-runtime        │
displayxr-mcp ──────── tag v* ──┤                │                          │
displayxr-demo-* ───── tag v* ──┘                │ versions-bump.yml        │
                                                  │  ├─ ABI gate (leia only) │
displayxr-runtime ──── tag v* ───────────────►   │  └─ commit versions.json │
                       build-windows.yml          └──────────────────────────┘
                       BumpVersionsJsonOnTag
                       (same ABI gate, opposite direction)
```

## Runtime self-bump (lives in this repo)

The `BumpVersionsJsonOnTag` job in
`.github/workflows/build-windows.yml` runs on every `v*` tag push,
gated on `Runtime` succeeding. It:

1. Reads the currently-pinned `leia_plugin` field from
   `versions.json`.
2. Runs `scripts/check_plugin_abi.py --leia-tag <pin> --runtime-tag
   "$GITHUB_REF_NAME"`, so the header gated is the **tagged** one being
   released, not `main`'s (the job checks out `main` to commit the bump,
   and `main` may already have moved past the tag).
3. **ABI OK** (rc 0) → bumps `versions.json[runtime]` to `GITHUB_REF_NAME`,
   commits via the `displayxr-publish-bot` GitHub App.
4. **ABI mismatch** (rc 1) → skips the bump and opens (or comments on) an
   issue in `displayxr-leia-plugin` titled *"ABI mismatch: leia
   v1.0.X cannot load runtime v1.Y.Z"* asking for a rebuild. The
   orchestrator stack stays on the last known-good bundle.
5. **Gate could not run** (rc 2, or any other non-zero) → the job
   **fails** with an `::error::` annotation. No bump, and **no** issue:
   a network blip or a missing tag is not evidence of a mismatch.

## Sibling auto-bump (lives in this repo's `versions-bump.yml`)

`.github/workflows/versions-bump.yml` listens for
`repository_dispatch` events of type `versions-bump` from sibling
repos. Each sibling repo's release workflow ends with a dispatch
step (snippets below). The handler reads the dispatched `{field,
tag, source_repo}`, runs the same ABI gate when `field ==
leia_plugin` (and the matching one for `leia_conversion`, `ultraleap` and
`tracking_open`, below), writes the pin with `scripts/apply_versions_bump.py` and commits it.

The handler also supports `workflow_dispatch` so a human can bump
any field by hand from the Actions tab — useful if a sibling repo's
auto-dispatch step is missing, or to manually re-sync after a
known-good runtime+leia coordinated release.

## Mirroring to `displayxr-installer` (every path, not just bumps)

`displayxr-installer` holds a byte-for-byte copy of this file, and its
`publish-bundle.yml` refuses to build a bundle when the two differ —
`assert-versions-in-sync` does a whole-file `diff -u` of its copy
against `displayxr-runtime/main` and hard-fails on any difference.
**So every change to `versions.json` on `main` has to be mirrored,
whatever made it** — not just the ones a component release made.

Three triggers mirror, through **one** implementation
(`scripts/mirror_versions_json.sh`):

| What changed the file | Workflow | Trigger |
|---|---|---|
| A sibling component release | `versions-bump.yml` | `repository_dispatch` / `workflow_dispatch`, after the bump commits |
| The runtime's own tag | `build-windows.yml` (`BumpVersionsJsonOnTag`) | `v*` tag push, after the bump commits |
| **Anything else** — a field added or edited by hand and merged as an ordinary PR | `versions-mirror.yml` | `push` to `main`, `paths: [versions.json]` |

The third trigger closes a hole that was live until 2026-09. Both bump
jobs mirror only on their own release path, and only when the bump was a
real change (they gate on the `.bump-noop` sentinel). A hand-edited pin
therefore mirrored **nothing**, and the drift guard above then blocked
*every* desktop bundle release until the next unrelated component
release happened to carry the file across. Re-dispatching the bump by
hand did not heal it either: a no-op bump writes `.bump-noop`, which
skips the commit **and** the mirror.

### Why the extra trigger can't double-commit or race the bump

Three independent reasons, in order of which one actually fires:

1. **Bump commits carry `[skip ci]`.** GitHub creates no push-event
   workflow run for such a commit, so `versions-mirror.yml` does not
   fire on the bump path at all — the bump's own mirror step stays the
   only one. (Verified against this repo's history: the bot's
   `chore(versions): bump …` commits on `main` have zero workflow runs
   while adjacent ordinary merges have five.)
2. **Shared concurrency group.** `versions-mirror.yml` declares
   `concurrency: group: versions-bump` — the same group
   `versions-bump.yml` uses — with `cancel-in-progress: false`, so the
   two can never execute at the same time.
3. **The mirror is idempotent.** `mirror_versions_json.sh` clones,
   copies, and returns success *without committing* when the installer's
   copy already matches. Whichever caller runs second is a no-op.

`versions-mirror.yml` also checks out `main` rather than the pushed SHA,
so if two pushes land close together both runs converge on the current
tip instead of a late run restoring older bytes.

## Sibling-side snippets

Each sibling repo adds **one step** to its existing release workflow
(typically right after the `gh release create` / artifact upload
step). The snippets use the org-level `DISPLAYXR_APP_ID` /
`DISPLAYXR_APP_PRIVATE_KEY` secrets that already exist for the
publish-bot.

### `displayxr-shell-pvt`

In the shell's release workflow, after the binary release lands in
`displayxr-shell-releases`:

```yaml
      - name: Mint dispatch token
        id: dispatch-token
        uses: actions/create-github-app-token@v1
        with:
          app-id: ${{ secrets.DISPLAYXR_APP_ID }}
          private-key: ${{ secrets.DISPLAYXR_APP_PRIVATE_KEY }}
          owner: DisplayXR
          repositories: displayxr-runtime

      - name: Dispatch versions.json bump
        if: startsWith(github.ref, 'refs/tags/v')
        uses: peter-evans/repository-dispatch@v3
        with:
          token: ${{ steps.dispatch-token.outputs.token }}
          repository: DisplayXR/displayxr-runtime
          event-type: versions-bump
          client-payload: |
            {
              "field":       "shell",
              "tag":         "${{ github.ref_name }}",
              "source_repo": "${{ github.repository }}"
            }
```

### `displayxr-leia-plugin`

Same snippet, with `field: "leia_plugin"`. The runtime side runs
the ABI assertion on this field before committing — if the new
plug-in tag was built against an older runtime ABI, the bump is
skipped and an issue is opened back on this repo asking for a
rebuild.

### `displayxr-mcp`

Same snippet, with `field: "mcp_tools"`. `mcp_tools` is a dual-platform
field — `build.yml` builds both `DisplayXRMCPSetup-*.exe` (NSIS) and
`DisplayXRMCP-*.pkg` (productbuild) and attaches both to the same GitHub
Release. `components.sh` carries the macOS glob + install marker
(`/Library/Application Support/DisplayXR/Capabilities/MCP/Enabled`, the
POSIX mirror of the Windows REG_DWORD), so `setup-displayxr.sh --with
mcp` works on a clean Mac.

### `displayxr-browser` (published from `displayxr-browser-pvt`)

Same snippet, with `field: "browser"`. The browser is a private-source /
public-release split like the shell: the tag-triggered
`publish-browser-releases.yml` in the **private** `displayxr-browser-pvt`
builds, signs, creates the release on the **public** `displayxr-browser`
(which keeps its name — this pin resolves against it), then fires the
dispatch with a `displayxr-publish-bot` token scoped to `displayxr-runtime`
— the same second-token mint `publish-shell-releases.yml` does. (Before the
2026-09 split the dispatch fired from `displayxr-browser/scripts/release.sh`,
because the public repo had no tag-push publisher.) Cut with
`/dxr-release browser vX.Y.Z`.

#### The browser pin LAGS the newest release on purpose — do not "tidy" it

`versions.json[browser]` will often name an **older** tag than the newest release
on `displayxr-browser`, and that divergence is correct.

The pin means *"the version the orchestrator can install as a released asset"*, not
*"the latest version"*. On Windows, `setup-displayxr.bat --with browser` resolves the
release through `scripts/lib/components.sh`'s `COMPONENT_EXE_WINDOWS_browser` glob,
`DisplayXR-Browser-*Setup-*.exe`. An **Android-only** release does not satisfy
that glob, so `publish-browser-releases.yml` deliberately **skips** the bump when no
Windows installer shipped (it logs a `::warning::` saying so rather than silently
no-op'ing).

Worked example, live as of 2026-09-03:

| | |
|---|---|
| `versions.json[browser]` | `preview-0.1.23` — the newest release **with** a Windows installer |
| newest public release | `preview-0.1.24` (Android-only, 0 Windows installers) |

Hand-bumping the pin to the newest tag to make those agree re-creates exactly the break
the guard prevents: `--with browser` then matches nothing and the install fails, pointed
at a release that genuinely has no installer. **Leave it behind until a release ships a
Windows installer**, at which point it bumps normally on its own.

### `displayxr-demo-*`

Same snippet, with `field: "<demo_name>"`. The schema is flat — each
demo gets its own top-level key matching the asset table in runtime's
`scripts/lib/components.sh` (e.g. `gauss_demo` →
`COMPONENT_*_gauss_demo`). Example for the gaussiansplat demo:

```yaml
          client-payload: |
            {
              "field":       "gauss_demo",
              "tag":         "${{ github.ref_name }}",
              "source_repo": "${{ github.repository }}"
            }
```

## Website fan-out (low-latency org-sync)

After a bump commits — in **both** `versions-bump.yml` (sibling releases)
and `build-windows.yml`'s `BumpVersionsJsonOnTag` (runtime self-bump) — a
final `repository_dispatch` step fires an `org-changed` event at
`displayxr-website`. The website's `sync-org.yml` re-pulls org data
(versions, demo cards, repo list) and direct-commits the refresh to its
`main` (same no-review-theatre contract as this file), so `displayxr.org`
reflects a release within ~1 min instead of waiting for its daily cron. The step is `continue-on-error: true` and runs *after*
the push + installer mirror, so a website hiccup can never fail a real
version bump. `displayxr-website` is added to the App token's
`repositories:` list in both jobs. The website ignores the payload (it
regenerates wholesale) but receives `{field, tag, source_repo}` for log
context. Full design: `displayxr-website/docs/org-sync.md`.

## The browser field

The browser joined the matrix once it stopped being an experiment
(2026-08). It now has exactly **one** deliberate carve-out.

**It is opt-in, never default.** `--with browser` on both
orchestrators, mirroring `--with mcp`. It is a separate ~200 MB
browser, so it must be something a user asks for by name. (Moving it
into the default install / desktop bundle is explicitly out of scope —
browser-pvt#120 D4.)

**Tags are `vX.Y.Z`, like every other component**, from **v1.0.0**
(browser-pvt#120, approved by David 2026-09-11). The browser used to be
the second carve-out here — its releases were `preview-X.Y.Z` — and
`versions-bump.yml` still validates the tag shape **per field** to
handle the transition: the `browser)` case accepts
`^(preview-[0-9]+(\.[0-9]+){2,3}|v[0-9]+\.[0-9]+\.[0-9]+)$`, so
`preview-*` pins already in history stay valid, any in-flight preview
release still bumps, and the merge order across repos does not matter.
Drop the `preview-` alternative once no preview release can dispatch.

Note what the old rationale in that file got *wrong*, because it is the
kind of claim that propagates: the `preview-` prefix was **not** read by
anything. The pin is handed to `gh release download` verbatim, and the
only consumer of the update feed — the start page's
`displayxr-web/js/version-check.js` — compares `latest.chromium` and
ignores `channel` entirely. The prefix was a label, not a mechanism;
the real reason this field is validated separately is simply that it is
the **one** component whose tags ever carried a non-`v` prefix. The
`preview-*` branch of the regex still accepts three- **or** four-part
versions, because the early builds were Chromium-versioned
(`preview-150.0.7871.129`) before the channel settled on `preview-0.1.x`.

There is also a **version discontinuity at the cut-over**: `0.1.35 →
1.0.0` is not a `sort -V` step, so the first tag on the new channel must
be given literally (`v1.0.0`), never derived from the newest tag.

Note also that the **meta-bundle is unaffected by the field's
existence**: `displayxr-installer`'s `build-bundle.sh` / `.bat` read
five pins by name (`runtime`, `shell`, `leia_plugin`, `mcp_tools`,
`gauss_demo`), so adding a key here does not enroll a component in
`DisplayXRBundle-*.exe`. Enrolling it is a separate, deliberate edit
there.

Two asset-naming notes, because both read like traps and neither is:

1. The browser publish workflow (`displayxr-browser-pvt`, formerly
   `scripts/release.sh`) uploads `"$EXE#DisplayXR-Browser-Setup.exe"`. The text
   after `#` is gh's *display label*, not the filename — the asset still lands
   under its versioned real name, which is what the glob in `components.sh`
   matches.
2. That glob is `DisplayXR-Browser-*Setup-*.exe`, and it matches **both**
   channel names on purpose — `DisplayXR-Browser-Preview-Setup-0.1.35.exe` and
   `DisplayXR-Browser-Setup-1.0.0.exe`. The producer (browser-pvt) and this
   consumer live in different repos, so the merge order must not matter; and
   the cut-over release may attach the same bytes under **both** names so older
   pins keep resolving. When two assets match, the winner is chosen
   **explicitly**, never by glob order: `component_prefer_exe()` in
   `components.sh` (and the mirrored `COMPONENT_EXE_DEPRECATED_*` tie-break in
   `setup-displayxr.bat`) prefers the non-`Preview` name, falling back to the
   retiring one when it is the only candidate. The Android APK is
   `DisplayXR-Browser-X.Y.Z-android-arm64.apk` (was
   `DisplayXR-Browser-Preview-X.Y.Z-…`); `install-android-bundle.sh` selects by
   extension, so it needs no edit for either name.

## The `cnsdk_services` field

This is the one field that is **not** installable by
`scripts/setup-displayxr.{sh,bat}`, and the reason the membership rule
above grew its second clause. Left implicit it would have quietly
contradicted the stated rule, so it is written down instead.

It pins the pair of CNSDK **Android service APKs** —
`device-service-release-*.apk` and `headTracking-service-release-*.apk`
— which are release assets on the **private** repo `LeiaInc/CNSDK`.
They are consumed by the CI-assembled Android tablet bundle in
`displayxr-installer`, which needs nine APKs: runtime, browser, the
five demos (all already pinned above), and this pair. CI downloads them
with the existing `LEIALOFT_GITHUB_TOKEN` secret — the same token and
the same private repo that `displayxr-leia-plugin`'s `build-android.yml`
already uses to fetch `cnsdk-android-*.zip`.

Three things about it are deliberate:

**1. It is Android-only and private-source, so the desktop orchestrator
never touches it.** `setup-displayxr.sh` resolves a pin *by name* for
each component it was asked to install (`pin_key="$(component_field
"$name" PIN_KEY)"` → `pinned_tag "$pin_key"`) and errors only when a
**named** component has no pin; it does not iterate the file's fields.
`setup-displayxr.bat` is stricter still — it reads five pins by name
via explicit `call :read_pin` lines. Neither can trip over a field it
does not ask for. Same for the meta-bundle: `build-bundle.{sh,bat}`
`jq`s its pins by name.

**2. It pins the TAG, not the build string.** The tag is `v0.10.68`;
the CNSDK build string is `0.10.68+192.4e2202b` and is what appears in
the asset filenames. Pinning the tag means the default
`^v[0-9]+\.[0-9]+\.[0-9]+$` validator in `versions-bump.yml` accepts it
as-is, so **no per-field `case` carve-out is needed** (the browser
remains the only field with one). The consuming workflow derives the
full build string from the downloaded artifact — its filename and its
`com.leia.cnsdk.FULL_VERSION` manifest meta-data — rather than from
hand-typed config. That is the same "prove it from the artifact"
discipline the Android APK inspection step already applies to the
CNSDK loader/plug-in pair, and it is why a `+build` suffix never needs
to live in this file.

**3. It must stay equal to `CNSDK_TAG` in
`.github/workflows/build-android.yml`.** That workflow already pins the
same `LeiaInc/CNSDK` release (`CNSDK_TAG: v0.10.68`) for a *different*
asset out of it — `cnsdk-android-*.zip`, which supplies the Java glue
and the transitive `.so` files for the runtime's own leia APK variant —
and that pin must itself match the CNSDK the pinned `leia_plugin`
release was built against (an exact match, not a floor; the loader shim
refuses a mismatched plug-in). So the invariant is a three-way one:

```
versions.json[cnsdk_services]  ==  build-android.yml CNSDK_TAG  ==  the CNSDK
                                                                    versions.json[leia_plugin]
                                                                    was built against
```

Nothing dispatches a `cnsdk_services` bump today — CNSDK is a vendor
repo with no DisplayXR release workflow — so the field moves by hand or
via `workflow_dispatch` on `versions-bump.yml`, and whoever moves it
must move `CNSDK_TAG` in the same change. The `Apply bump` step's field
existence check (`versions.json has no field '<field>'`) means the field
had to exist here before such a dispatch could ever succeed.

As with every other key: adding this field does **not** enroll anything
in `DisplayXRBundle-*.exe`. See the note at the end of "The browser
field".

## The `leia_conversion` and `ultraleap` fields

Two providers that ship from their own repositories. `leia_conversion` had its
first release on 2026-11-23 (v0.1.0) and `ultraleap` on 2026-11-29 (v0.1.0, a
signed preview); both are ordinary pinned fields since:

| Field | Repository | What it is | Bump gate |
|---|---|---|---|
| `leia_conversion` | `DisplayXR/displayxr-leia-conversion` | the Leia 2D-to-3D conversion provider, split out of the Leia SR plug-in (ADR-053). Needs the NeurD runtime, which has its own installer | the conversion ABI major |
| `ultraleap` | `DisplayXR/displayxr-ultraleap` | the Ultraleap hands input provider, moved out of the runtime trunk (ADR-034). Needs the Ultraleap tracking software and a camera | the input ABI major, plus a warning (below) |

Both are **opt-in** in the orchestrator (`--with leia-conversion`, `--with
ultraleap`), like the browser: each needs third-party software DisplayXR does not
ship, so neither is something a default install lays down. Both are **in the
schema-2 catalog only** (`V2_ONLY_COMPONENTS` in `scripts/gen_catalog.py`): schema 1
cannot express an external prerequisite or a maximum runtime, and a schema-1 client
would offer the Ultraleap provider on every runtime newer than its floor. Neither
is enrolled in `DisplayXRBundle-*.exe`.

**The gate.** `check_plugin_abi.py --component <field> --tag <tag>` reads the
runtime tag the release was built at (`DXR_RUNTIME_GIT_TAG` in its
`CMakeLists.txt`) and compares that tag's ABI major with `main`'s, for the ABI the
provider negotiates. A mismatch, or a check that could not run, **fails the run
red and bumps nothing**. No issue is opened in the provider's repository: the
publish bot's token is scoped to four repositories, and adding one the App is not
installed on would fail the token mint and with it every bump.

**The Ultraleap warning.** That provider returns raw `struct xrt_device`, which the
input ABI major does not cover (ADR-063), so a build is known-good only on the
runtime release it was built at. The bump still records the pin and prints a
warning when the provider's runtime pin is not the runtime `versions.json` pins.
Refusing instead would leave the field permanently behind, because `runtime` moves
on every runtime release. What enforces the pairing is elsewhere: the catalog item
carries `runtime.min == runtime.max`, and the provider's installer exits 3 on any
other runtime.

## The `tracking_open` field

The open camera tracking provider, `DisplayXR/displayxr-tracking-open`: **one**
binary (`DisplayXR-OpenTracking.{dll,dylib}`) registered in **two** roles, the
viewer-tracking provider `TrackingProviders\open-tracking` and the hands input
provider `InputProviders\open-tracking-hands`. Its releases v0.1.0 and v0.1.1
carried the macOS `.pkg` only and dispatched no bump; v0.2.0, the first to carry
the Windows installer, dispatched the bump that **added** the `tracking_open` field
(through `FIRST_RELEASE_FIELDS`, after `conversion_open`). It is an ordinary pinned
field since, and no longer in `FIRST_RELEASE_FIELDS` or
`COMPONENTS_AWAITING_FIRST_RELEASE`.

| | |
|---|---|
| Orchestrator | opt-in, `--with open-tracking`: it opens a camera, so it is never part of a default install. macOS installs the `.pkg`; Windows the NSIS installer (`/S`, marker `HKLM\Software\DisplayXR\Plugins\OpenTracking`); no Linux package yet |
| Catalog | schema 2 only: item `open-tracking`, class `tracking_provider`, with `also_provides` naming the input role |
| Bump gate | **both** ABI majors it negotiates, viewer tracking (`xrt_tracking_plugin.h`) and input (`xrt_input_plugin.h`), read from the provider's **vendored** `include/xrt/` at the released tag, not from its `DXR_RUNTIME_GIT_TAG`: the repository compiles against that generated copy, so the copy is what the binary negotiates, and the CMake literal is metadata (`COMPONENT_VENDORED_HEADERS` in `check_plugin_abi.py`). Either major differing fails the run red, as for the other providers |
| Downstream pin | `downstream-pins.json` `layout` track (its hands role fills raw `struct xrt_device`, ADR-063) |

The release workflow dispatches the same payload as every provider
(`{"field": "tracking_open", "tag": "<tag>", "source_repo":
"DisplayXR/displayxr-tracking-open"}`, event type `versions-bump`, token minted from
the org's publish-bot App secrets `DISPLAYXR_APP_ID` / `DISPLAYXR_APP_PRIVATE_KEY`
for `displayxr-runtime`), gated on the repository variable `DXR_VERSIONS_BUMP ==
'true'` as the Ultraleap provider's is, so a release made before the hub knows the
field dispatches nothing.

## The `camera_app` field

DXR Camera, `DisplayXR/displayxr-camera`: the 3D photo and video app for an Android
device with a stereo camera pair. It is the second **Android-only** pin, after
`cnsdk_services`: the release carries one asset,
`DisplayXR-Camera-<X.Y.Z>-android-arm64.apk` (package `com.displayxr.camera`), and
there is no desktop installer, so `setup-displayxr.{sh,bat}` and the desktop bundle
never fetch it. Tags are `vX.Y.Z`; the field was added by hand at the first release
(v0.1.0), which already existed, so it never went through `FIRST_RELEASE_FIELDS`.

| | |
|---|---|
| Android installer app | default (not opt-in): `Catalog.kt` component `camera` in `displayxr-installer` |
| Android tablet bundle | `build-android-bundle.yml` in `displayxr-installer` downloads it into `apks/3-demos/` |
| `install-android-bundle.sh` | in the default `COMPONENTS` |
| Desktop | not installable; `displayxr-installer` lists it in `$IntentionallyUnbundled` |
| Bump gate | none (an app, not a plug-in) |
| Needs | runtime v2.74.1 or newer, installed first; camera consent is the runtime's dialog |

## The `marble_demo` field

DXR Marble, `DisplayXR/displayxr-demo-marble`: a tilt-controlled marble maze for
**Android and Windows**. A release carries `DisplayXRMarble-<X.Y.Z>.apk` (package
`com.displayxr.demo.marble`) and, since v0.2.0, the signed Windows installer
`DisplayXRMarbleSetup-<X.Y.Z>.exe`. There is no macOS or Linux build. Tags are `vX.Y.Z`; the field was added by hand at the first release
(v0.1.0), which already existed, so it never went through `FIRST_RELEASE_FIELDS`.

| | |
|---|---|
| Android installer app | default (not opt-in): `Catalog.kt` component `marble` in `displayxr-installer` |
| Android tablet bundle | `build-android-bundle.yml` in `displayxr-installer` downloads it into `apks/3-demos/` |
| `install-android-bundle.sh` | in the default `COMPONENTS` |
| Windows catalog | item `marble`, class `app`, not recommended: listed unticked; floor = `MIN_RUNTIME_VERSION` in `installer/DisplayXRMarbleInstaller.nsi` at the tag |
| `setup-displayxr.bat` | with `--with-demos` (the `.sh` skips it: no macOS or Linux asset) |
| Windows bundle | unticked, downloaded from the catalog when ticked, like Avatar and EarthView |
| Bump gate | none (an app, not a plug-in) |
| Later releases | its release workflow dispatches no bump yet, so the pin is moved by hand |

## The `model_builder` field

The model builder (`conversion-provider-discovery.md` §5.6): the signed tool that
builds a research-only conversion model on the user's machine from its official
checkpoint. It ships from `DisplayXR/displayxr-conversion-open`, the open
conversion provider's repository, on **its own version line**: its tags are
`model-builder-vX.Y.Z`, next to the provider's `vX.Y.Z`. The pin is the tag
verbatim (`"model_builder": "model-builder-v1.0.0"`), so it is the second field
whose tag shape is not plain `vX.Y.Z`, and `versions-bump.yml` validates it with
its own case arm (`^model-builder-v[0-9]+\.[0-9]+\.[0-9]+$`).

| | |
|---|---|
| Orchestrator / bundle | neither: not in the default install, not in `DisplayXRBundle-*` (listed in `displayxr-installer`'s `$IntentionallyUnbundled`), and `setup-displayxr` does not install it |
| Catalog | schema 2 only: item `open-conversion-model-builder`, class `model_builder`, never `recommended`, no `detect` rule (so never pre-ticked), no `research` flag; Windows asset `DisplayXRModelBuilderSetup-<v>.exe`, installed marker `HKLM\Software\DisplayXR\ModelBuilders\open-model-builder\Version`. `gen_catalog.py` reads the release at `<tag_prefix>v<version>` |
| Bump gate | none: it is a process the runtime runs, not a plug-in, so it negotiates no ABI |
| First release | `model-builder-v1.0.0` dispatched no bump; the field was added by hand, so it is not in `FIRST_RELEASE_FIELDS` |

`scripts/tests/test_component_tables.py` checks that every pin passes its own
field's shape in `versions-bump.yml`.

## The `play` field

DXR Play: an app that shows the games on a PC in 3D on a DisplayXR display. Its first
release (v0.1.3) added the field after `earthview_demo` (through `FIRST_RELEASE_FIELDS`,
next section). It is an ordinary pinned field since, and no longer in that table or in
`COMPONENTS_AWAITING_FIRST_RELEASE`. Tags are `vX.Y.Z`. The repository and the asset
name are `COMPONENT_REPO_play` /
`COMPONENT_EXE_WINDOWS_play` in `scripts/lib/components.sh`, mirrored in
`setup-displayxr.bat` and in the generator's table, and a test keeps the three equal.

| | |
|---|---|
| Orchestrator | opt-in: `setup-displayxr --with play` (Windows only). `--uninstall` leaves it installed |
| Bundle | a row that is unticked by default and downloaded when ticked, like Avatar and EarthView |
| Catalog | schema 2 only: item `dxr-play`, class `app`, never `recommended`, no `detect`. Floor = `min_runtime` in the `kit.json` of the released tag. No `uninstall` rule yet: its silent uninstall is not ready to be run unattended |
| Bump gate | none (an app, not a plug-in) |

### A component with no release yet

A pin must name a tag that exists. Three consumers break on one that does not:

| Consumer | What a pin with no release does |
|---|---|
| `setup-displayxr.{sh,bat}` | `gh release view <tag>` fails and the run exits non-zero |
| `displayxr-installer` `check_bundle_coverage.ps1` | fails on any key that is neither chained nor in `$IntentionallyUnbundled`, on the next mirror |
| `gen_catalog.py` | lists a component whose release cannot be read (a warning on every scheduled run) |

A placeholder value does not help: an empty string or `"unreleased"` still adds
the key, so the coverage check still fails, and the website's sync would show it
as a version. So the rule is: **a component with no release has no field.**
Everything else is put in place first, and the first release adds the field:

1. `scripts/apply_versions_bump.py` (the write step of `versions-bump.yml`) refuses
   a field that is not in the file, **except** the ones in its
   `FIRST_RELEASE_FIELDS` table. For those it inserts the line after a named
   neighbour, keeping the file's formatting, and reports `ADDED`.
2. `scripts/lib/components.sh` and the `.bat` mirror list the same names in
   `COMPONENTS_AWAITING_FIRST_RELEASE`: asking for one (`--with <name>`) while it
   has no pin is a warning and a skip, not an error. For every other component a
   missing pin stays an error.
3. `gen_catalog.py` does not list a component that has no pin, and does not touch
   the network for it.
4. `displayxr-installer` lists the field in `$IntentionallyUnbundled` (or, for a
   download-on-tick row, in `$CatalogOnWindows`) **before** the
   first release (a change in that repository; it accepts a name that is not in
   `versions.json` yet).

After the first release, delete the name from `FIRST_RELEASE_FIELDS` and from both
`COMPONENTS_AWAITING_FIRST_RELEASE` lists, so a missing pin is an error again.
`scripts/tests/test_component_tables.py` fails while the three disagree, and
`test_apply_versions_bump.py` fails while a pinned field is still in the table.
That second failure is on `main` and on every PR from the moment the bump lands,
so the cleanup is the next change after a first release, not a later one.

`play` is in this state today (the mechanism itself is tested on synthetic fields).
`leia_conversion` (v0.1.0), `ultraleap` (v0.1.0,
inserted after `leia_conversion`, so the two provider pins sit together) and
`tracking_open` (v0.2.0, inserted after `conversion_open`, the other open
provider) each went through it: their first release added the field, and the
cleanup above followed.

The mirror to `displayxr-installer` needs nothing special: the bump's own mirror
step copies the file byte for byte, new key included.

## ABI gate (the one carve-out)

The leia plug-in reports `XRT_PLUGIN_API_VERSION_CURRENT` from the
runtime headers it was built against — its `CMakeLists.txt` pins
`DXR_RUNTIME_GIT_TAG` via FetchContent. So a tagged leia release's
ABI version is fully derivable from its source tree at that tag.

`scripts/check_plugin_abi.py` does this derivation:

1. Reads `XRT_PLUGIN_API_VERSION_CURRENT` from this runtime tree's
   `src/xrt/include/xrt/xrt_plugin.h`.
2. Fetches the leia plug-in's `CMakeLists.txt` at the proposed tag,
   extracts `DXR_RUNTIME_GIT_TAG`.
3. Fetches `xrt_plugin.h` at that runtime tag, extracts the same
   macro — that is what the plug-in's `xrtPluginNegotiate()` will
   report.
4. Exits **0** on match, **1** on a real mismatch (with a clear
   diagnostic), **2** when the check could not run (a fetch failed, a
   tag or file is missing, a header did not parse). Callers must tell
   1 and 2 apart (#2610): only 1 opens an issue and skips the bump; any
   other non-zero fails the job loudly, because a false mismatch issue
   plus a green, silently skipped bump is worse than a red run.

Fetches from `raw.githubusercontent.com` retry transient failures
(connection errors, timeouts, HTTP 429 and 5xx) three times with
backoff; a 404 is an answer and fails at once.

The script runs in two places:

- **`versions-bump.yml`** when a leia release dispatches a bump.
- **`build-windows.yml`'s `BumpVersionsJsonOnTag`** when the runtime
  itself ships a new tag — checks whether the *currently-pinned*
  leia still loads against the new runtime.

If either check finds a mismatch (rc 1), the bump is dropped and an
issue lands on `displayxr-leia-plugin` describing the mismatch and what
to rebuild. If the check cannot run (rc 2), the job fails and no issue
is opened.

## Why direct commit (no PR review)

Because "released = tested" is the working contract. A merged PR
adds zero validation that the file's `setup-displayxr.sh` consumers
couldn't already get from the GitHub Release notes. The one place
where extra validation *would* help — the ABI gate — happens in CI
before the commit. Anything else is review theatre on a single-line
JSON edit.

The handler uses `concurrency: versions-bump` to serialize event
handlers so two siblings releasing in the same minute don't clobber
each other on `versions.json`, and retries the push once with a
rebase if `main` moves underneath the run.

## Asset-table timing: declare a platform glob only AFTER a release carries it

`scripts/lib/components.sh` is the asset table both the dev orchestrator
and the meta-installer read. For each component it declares per-platform
globs:

```sh
COMPONENT_PKG_MACOS_mcp_tools="DisplayXRMCP-*.pkg"     # macOS asset, or "" if none
COMPONENT_EXE_WINDOWS_mcp_tools="DisplayXRMCPSetup-*.exe"
```

A **non-empty** glob is a hard promise: the meta-installer's per-platform
build treats it as a required asset and does `gh release download … ||
exit 1` (no warn-and-skip). An **empty** glob is the warn-and-skip signal
("no asset for this platform today").

**The trap — declare lazily, never eagerly.** Set a platform glob ONLY
after a release that actually carries that asset is what `versions.json`
pins. If you add `COMPONENT_PKG_MACOS_<name>` in the same change that
*teaches the component's CI to build the .pkg*, you create a window where
the table promises an asset that the currently-pinned (older) release
doesn't have — and the next meta-installer build hard-fails on the
missing download.

This bit `mcp_tools` (2026-05-31): the macOS-`.pkg` work set
`COMPONENT_PKG_MACOS_mcp_tools` while `versions.json` still pinned
`v0.3.3` (Windows-`.exe`-only). The bundle's `build-macos` job failed
downloading `DisplayXRMCP-*.pkg` until `v0.3.4` (the first release whose
CI produced + attached the `.pkg`) was cut and auto-bumped in.

**Correct order when a component gains a new-platform installer:**
1. Land the CI change that builds + attaches the asset on tag push.
2. Cut a release of that component (`/dxr-release <component> <ver>`) —
   its CI produces the asset; the auto-bump moves `versions.json` to it.
3. **Then** set the `COMPONENT_*_<platform>_<name>` glob in
   `components.sh`. Now the pinned release and the table agree.

(Empty-glob components — `shell`/`leia_plugin` on macOS today — are the
steady-state of this rule: no asset, no glob, warn-and-skip.)

## Meta-installer bundle

`DisplayXR/displayxr-installer` (the meta-installer bundle, per
project `#284`) stays `workflow_dispatch`-only — it does **not**
auto-rebuild on every component tag. A meta-installer release is a
deliberate "users should upgrade now" event, separate from the
continuous-pin signal that `versions.json` provides to dev-box
users. When you cut a meta-installer, run `workflow_dispatch` on its
build pipeline with the `versions.json` ref as input; it'll pull the
known-good matrix that's been continuously curated by this flow.

## Failure recovery

| Situation | What happens | Recovery |
|---|---|---|
| Sibling dispatches a bump but `versions.json` already pins that tag | Handler logs "nothing to do" and exits 0 | None needed |
| Two siblings race the same `versions.json` write | `concurrency: versions-bump` serializes them | None needed |
| ABI mismatch on leia bump | Bump skipped, issue opened on leia repo | Rebuild leia against current runtime, tag a new release |
| ABI mismatch on runtime self-bump | Bump skipped, issue opened on leia repo | Rebuild leia + tag, *then* re-run `workflow_dispatch` on `versions-bump.yml` with `field=runtime, tag=<this runtime tag>` |
| ABI gate could not run (rc 2: network after retries, missing tag/file, unparsable header) | Job fails red with `::error::`; no bump, no issue | Fix the cause, then re-run the failed job (runtime self-bump) or the `versions-bump.yml` run (leia bump) |
| A `versions.json` field is edited by hand and merged as an ordinary PR | `versions-mirror.yml` mirrors it to `displayxr-installer` within ~1 min of the merge | None needed. Before that workflow existed this silently blocked every bundle release (`assert-versions-in-sync`) until the next component bump |
| First release of a component in `FIRST_RELEASE_FIELDS` (as `leia_conversion`'s, `ultraleap`'s and `tracking_open`'s were): the field is not in `versions.json` | The bump **adds** it (`ADDED` in the log) and mirrors it | Before that release, list the field in `displayxr-installer`'s `$IntentionallyUnbundled`; after it, drop the name from `FIRST_RELEASE_FIELDS` and `COMPONENTS_AWAITING_FIRST_RELEASE` |
| Any other field that is not in `versions.json` is dispatched | Run fails: `versions.json has no field '<field>'` | Add the field in a PR (with its `components.sh` rows), or fix the sender's payload |
| ABI mismatch on a `leia_conversion` / `ultraleap` / `tracking_open` bump (for `tracking_open`, either of its two ABIs) | Run fails red; no bump, no issue | Rebuild the provider against the current runtime headers, tag a new release |
| Sibling repo forgets the dispatch step | `versions.json` doesn't update | Manual `workflow_dispatch` on `versions-bump.yml` with the field + tag, then fix the sibling repo's release workflow |
| `displayxr-publish-bot` token expires | All bumps fail with auth error | Rotate the GitHub App's private key per `.secrets/NOTE.md` |
| Bundle build fails downloading a component asset (`gh release download … exit 1`) | `components.sh` declares a platform glob the pinned release doesn't carry (see "Asset-table timing" above) | Cut a component release whose CI produces the asset (`/dxr-release <component> <ver>`); the auto-bump re-pins, the bundle finds it. Or, as a stopgap, blank the glob in `components.sh` to restore warn-and-skip. |
