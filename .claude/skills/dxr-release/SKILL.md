---
name: dxr-release
description: Tag-and-publish a release for any DisplayXR sibling component (shell, leia-plugin, mcp, browser, gauss & modelviewer & mediaplayer & avatar & earthview demos, unity plugin) FROM the displayxr-runtime hub. Takes an explicit component + version — clones the target repo to a temp dir, tags HEAD, watches the repo's CI, watches the dispatched versions-bump.yml on displayxr-runtime, reports the bump + installer-mirror outcome. Unity is special-cased: its prebuilt displayxr_unity.dll is signed via the sign-artifact folder hook and re-injected into the .tgz + upm branch (no versions-bump). NOT for displayxr-runtime itself (use /release) and NOT for the bundle (use /installer-release).
---

<!-- Never put a dollar sign directly before a digit in this file, not even in
     a shell or awk snippet: Claude Code replaces positional placeholders (dollar
     + digit) with the skill's arguments before the model reads the file, so a
     helper's first-argument reference arrives as the version string. Write ${1}
     in shell and $(2) in awk. -->

# dxr-release — component release driven from the runtime hub

## Why this is parameterized (not cwd-detecting)

This skill lives in `displayxr-runtime/.claude/skills/` and is symlinked
into `~/.claude/skills/` (via `scripts/link-dxr-skills.sh`), so it's
invocable from anywhere. The canonical use is: you're working in the
`displayxr-runtime` hub and want to release a sibling component WITHOUT
switching repos. So the skill takes the target component as an argument
and operates on a fresh temp clone — it does NOT rely on the current
working directory being the component repo.

Every sibling repo's CI ends with a `DispatchVersionsBump`-style step
that fires a `repository_dispatch` at `displayxr-runtime/versions-bump.yml`,
which (a) bumps the matching `versions.json` field, (b) mirrors the file
to `displayxr-installer/versions.json` via the publish-bot. This skill
keeps you in the loop on that whole flow from one command.

Spec: [`docs/specs/runtime/versions-json-autobump.md`](../../docs/specs/runtime/versions-json-autobump.md).

## Syntax

```
/dxr-release <component> <version-spec>

  <component>     shell | leia-plugin (leia) | leia-conversion | open-conversion | ultraleap | open-tracking | mcp | browser | gauss (demo-gaussiansplat) | modelviewer (demo-modelviewer) | mediaplayer (demo-mediaplayer) | avatar (demo-avatar) | earthview (demo-earthview) | unity
  <version-spec>  vX.Y.Z  |  patch  |  minor  |  major        (browser too, from v1.0.0 — see "Browser is special")
```

Examples:
```
/dxr-release mcp v0.3.4
/dxr-release leia-plugin patch
/dxr-release shell minor
/dxr-release gauss v1.4.4
/dxr-release unity v1.25.0
/dxr-release browser v1.0.0
/dxr-release browser patch
```

If no component is given, **STOP** and ask which component. Do not guess
from cwd — that's the old cwd-detecting behavior this skill replaced.

## Component → config map

| Component arg | Repo | versions.json field | CI workflow | Release lands on |
|---|---|---|---|---|
| `shell` | `DisplayXR/displayxr-shell-pvt` | `shell` | `publish-shell-releases.yml` | `displayxr-shell-releases` |
| `browser` | `DisplayXR/displayxr-browser-pvt` | `browser` | `publish-browser-releases.yml` | `displayxr-browser` (public, keeps its name) |
| `leia-plugin` / `leia` | `DisplayXR/displayxr-leia-plugin` | `leia_plugin` | `build-windows.yml` | same repo |
| `leia-conversion` | `DisplayXR/displayxr-leia-conversion` | `leia_conversion` | `release.yml` | same repo |
| `open-conversion` | `DisplayXR/displayxr-conversion-open` | `conversion_open` | `release.yml` | same repo |
| `ultraleap` | `DisplayXR/displayxr-ultraleap` | `ultraleap` | `release.yml` | same repo |
| `open-tracking` | `DisplayXR/displayxr-tracking-open` | `tracking_open` | `release.yml` | same repo |
| `mcp` | `DisplayXR/displayxr-mcp` | `mcp_tools` | `build.yml` | same repo |
| `gauss` / `demo-gaussiansplat` | `DisplayXR/displayxr-demo-gaussiansplat` | `gauss_demo` | `build-windows.yml` | same repo |
| `modelviewer` / `demo-modelviewer` | `DisplayXR/displayxr-demo-modelviewer` | `modelviewer_demo` | `build-windows.yml` | same repo |
| `mediaplayer` / `demo-mediaplayer` | `DisplayXR/displayxr-demo-mediaplayer` | `mediaplayer_demo` | `build-windows.yml` | same repo |
| `avatar` / `demo-avatar` | `DisplayXR/displayxr-demo-avatar` | `avatar_demo` | `build-windows.yml` | same repo |
| `earthview` / `demo-earthview` | `DisplayXR/displayxr-demo-earthview` | `earthview_demo` | `build-macos.yml` | same repo |
| `unity` | `DisplayXR/displayxr-unity` | *(none — not pinned)* | `build-native.yml` | same repo |

**`leia-conversion` has been released** (v0.1.0, 2026-11-23): `leia_conversion` is an
ordinary pinned field and Phase 4 reports `BUMPED` for it. **So has `ultraleap`** (v0.1.0,
2026-11-29, a signed preview): `ultraleap` is an ordinary pinned field too. **So has
`open-tracking`** (v0.2.0, its first release to carry the Windows installer and to dispatch
a bump; v0.1.x carried the macOS `.pkg` only): `tracking_open` is an ordinary pinned field.
**So has DXR Play** (v0.1.3): `play` is an
ordinary pinned field. For the next component with no release, the first two points below apply
until its first dispatching release; the third holds for every provider on every release:
- **`versions.json` has no field for it.** That is deliberate: a pin naming a tag that
  does not exist breaks `setup-displayxr` and `displayxr-installer`'s coverage check. The
  first release's `versions-bump` dispatch **adds** the field
  (`scripts/apply_versions_bump.py`, `FIRST_RELEASE_FIELDS`), so Phase 4 reports `ADDED`,
  not `BUMPED`, and the commit subject still reads `bump <field> → <tag>`. After that first
  release, remove the field from `FIRST_RELEASE_FIELDS` and from
  `COMPONENTS_AWAITING_FIRST_RELEASE` (`components.sh` and the `.bat`);
  `scripts/tests/test_apply_versions_bump.py` and `test_component_tables.py` fail on `main`
  and on every PR until that is done.
- **Before the first tag, `displayxr-installer` must already list the field** in
  `$IntentionallyUnbundled`, or `$CatalogOnWindows` for a download-on-tick row
  (`scripts/check_bundle_coverage.ps1`). Otherwise the mirrored
  `versions.json` fails that repo's `build-bundle.yml` on the new key.
- **The bump is ABI-gated, and a mismatch is a red run with no issue opened**: the
  conversion ABI for `leia-conversion`, the input ABI for `ultraleap`, and BOTH the
  viewer-tracking and the input ABI for `open-tracking` (one binary, two registered roles;
  read from its vendored `include/xrt/` at the tag) (`check_plugin_abi.py --component`). For `ultraleap` the run also warns when the
  provider's runtime pin is not the runtime `versions.json` pins: that build installs only
  on the runtime it was built at (ADR-063).

`ultraleap` builds only where the Ultraleap SDK header (`LeapC.h`) is, which today is the
signing provider's runner, and its repo gates the dispatch on the repository variable `DXR_VERSIONS_BUMP=true`. Phase 3.5 dispatches the
signing provider's `ultraleap` recipe like any installer component; a provider without that
recipe fails the run and the release ships unsigned, and an unsigned provider release is
**not listed in the component catalog** (every listed asset is signed). Its installer name
carries a build number (`DisplayXRUltraleapSetup-<ver>.<n>.exe`: CI stamps the run number,
the signing provider stamps 0, the catalog generator picks the highest), so Step 3.5.3
matches it by pattern and the CI asset is replaced by delete + upload, not `--clobber`.
Today that is the **only** installer on the release: `release.yml`'s unsigned `windows` job
needs a self-hosted `ultraleap-sdk` runner that does not exist, so it is skipped (repository
variable `ULTRALEAP_SDK_RUNNER`) and the release is created with the catalog manifest only;
Step 3.5.3 then finds no CI asset to delete and uploads the signed `<ver>.0` installer.
`open-tracking` (one DLL registered as `TrackingProviders\open-tracking` and
`InputProviders\open-tracking-hands`; opt-in because it opens a camera) gates its dispatch
on the repository variable `DXR_VERSIONS_BUMP=true` like `ultraleap` (set since v0.2.0,
which added the `tracking_open` field). Its
macOS `.pkg` is signed and notarized by its own `release.yml`. Its Windows installer is
signed through Phase 3.5 like `open-conversion`: signing component `open-tracking`,
installer `DisplayXROpenTrackingSetup-<version>.exe` (the provider's recipe rebuilds it from
the tag and takes the converted models from the `release-models` artifact of that tag's
`release.yml` run, so wait for that run before Phase 3.5). **The recipe is pending its first
test run**: if the signing run fails or returns no such `.exe`, the release ships the unsigned
CI asset, which the component catalog does not list (every listed asset is signed).
`leia-conversion` is signed through Phase 3.5 like any installer component once the signing
provider's `leia-conversion` recipe is merged; a provider without it returns no
`DisplayXRLeiaConversionSetup-<version>.exe` and the release ships unsigned.

**`open-conversion`** (the open-model conversion provider every install gets by default) is
an ordinary installer component: its `release.yml` attaches an unsigned
`DisplayXROpenConversionSetup-<version>.exe` plus a Linux tarball, and Phase 3.5 replaces the
`.exe` with the signing provider's `open-conversion` build (provider DLL, uninstaller and
installer signed; the bundled ONNX Runtime, DirectML and OpenVINO DLLs keep their vendors'
signatures). The Linux tarball stays as CI built it. Two things differ from `leia-conversion`:
- **Its `release.yml` may not dispatch the `versions-bump` itself.** v0.2.0 to v0.2.2 had no
  dispatch job (that is why `conversion_open` lagged at v0.2.0); one is added by a
  `displayxr-conversion-open` PR. Phase 4 checks the tag's run for a
  `dispatch-versions-bump` job and, when there is none, dispatches the bump by hand
  (`gh workflow run versions-bump.yml -R DisplayXR/displayxr-runtime -f field=conversion_open
  -f tag=<tag> -f source_repo=DisplayXR/displayxr-conversion-open`).
- **The bump is not ABI-gated** (`versions-bump.yml` gates only `leia_plugin`,
  `leia_conversion` and `ultraleap`), so a green run means the pin moved.

**Browser is special** — it is the second private→public split after the shell
(source, patch series, build lanes and the Android keystore live in the PRIVATE
`displayxr-browser-pvt`; releases + assets + user-facing issues stay on the PUBLIC
`displayxr-browser`, which **keeps its name** because `versions.json[browser]`,
`install-android-bundle.sh --links` and tester install URLs all resolve against it).
Four consequences for this skill:
- **Tag shape is `vX.Y.Z`, like every other component** — from **v1.0.0** onwards
  (browser-pvt#120, approved by David 2026-09-11; the Developer-Preview channel and its
  `preview-X.Y.Z` tags are retired). `versions-bump.yml` still *accepts* `preview-*` for
  the `browser` field during the transition, but this skill only ever emits `v`.
  `patch`/`minor`/`major` compute from the newest `v*` tag (Step 1.3) — and note there is
  a **version discontinuity at the cut-over**: `0.1.35 → 1.0.0` is not a `sort -V` step,
  so the first release on this channel must be given the literal tag `v1.0.0`, never
  derived.
- **CI workflow = `publish-browser-releases.yml`** (tag-triggered, mirrors
  `publish-shell-releases.yml`). NOT `pipeline.yml` / `build-box.yml` — those are
  manual `workflow_dispatch` build lanes and never fire on a tag.
- **NO MARKER COMMIT FOR THE BROWSER — tag the BUILT commit directly.** Phase 2's empty
  "Release X" marker is a commit no build ran on; `publish-browser-releases.yml` resolves the
  build runs by `headSha == the tagged commit`, so tagging a marker sends both lanes to the
  `newest` fallback and the provenance gate then hard-fails (`source_sha` ≠ tag). Every browser
  tag to date (0.1.26 … 0.1.31) points straight at its content commit; `preview-0.1.31`
  (2026-09-08) was cut this way deliberately. If `main` has moved past the built commit (docs
  landed), the tag still goes on the built commit — it is fine for it to sit behind `main`.
- **AND THOSE BUILDS MUST CARRY THE VERSION STAMP: dispatch the Windows AND Android lanes
  with `-f browser_version=X.Y.Z`.** The stamp (UA-CH release version, `build-info.json`
  `browser_version`) is baked at BUILD time; a lane dispatched without it builds `0.0.0-dev`,
  and the publish's "Assert the Windows build's UA-CH release stamp matches the tag" step
  refuses the run with `stamped browser_version=0.0.0-dev but the tag is 1.7.1`, skipping sign
  + publish. Re-dispatching the publish with the same run ids fails the same way; only a
  rebuild fixes it. The Linux lane's input is `deb_version=X.Y.Z` (the publish asserts the
  .deb's `Version` == `X.Y.Z-1`; without it the lane stamps `X.Y.Z+N.g<sha>` from git
  describe and "Locate the assets" refuses it).
  Hit for real on v1.7.1 (2026-10-09): three green dev-stamped lanes, one more hour of box
  time. Full pre-tag recipe for the browser:
  ```bash
  SHA=$(git rev-parse origin/main)   # the commit you are about to tag
  gh workflow run build-box.yml         -R DisplayXR/displayxr-browser-pvt --ref main -f patch_ref=$SHA -f lifecycle_only=false -f browser_version=X.Y.Z
  gh workflow run build-box-android.yml -R DisplayXR/displayxr-browser-pvt --ref main -f patch_ref=$SHA -f lifecycle_only=false -f browser_version=X.Y.Z
  gh workflow run build-box-linux.yml   -R DisplayXR/displayxr-browser-pvt --ref main -f patch_ref=$SHA -f lifecycle_only=false -f deb_version=X.Y.Z   # after android frees the builder
  ```
- **THE TAG TRIGGER WORKS, BUT ONLY IF A BUILD RAN AT THE COMMIT YOU TAG. Arrange that
  before you tag.** The publish resolves which build to ship by matching a successful
  `build-box*.yml` run against the tagged commit, and the build lanes take their source
  as a `patch_ref` **input** — so a build dispatched `--ref main` with
  `patch_ref=<something else>` does **not** match, on purpose. The release procedure is
  therefore: dispatch EVERY lane the release should carry (Windows + Android, and Linux for
  the `.deb` — the publish only attaches one if a Linux build ran at the tagged commit) with
  `--ref` at the commit you are about to tag, let them finish, then tag. (v1.7.2 did all three
  this way: `android=headsha windows=headsha`, Linux matched too, no fallback.) Proven on `preview-0.1.26`: both lanes dispatched at
  `60382687b3ab`, the tag run then resolved `android=headsha windows=headsha` with no
  fallback and no manual dispatch. Skip that ordering and you get the `preview-0.1.25`
  outcome — the tag run fails at *Resolve the build runs for this commit* and you publish
  by hand:
  `gh workflow run publish-browser-releases.yml -R "$REPO" --ref main -f tag="$NEW_TAG"
  -f android_run_id=<id> -f windows_run_id=<id>`.
  **Never "fix" a non-matching tag by pointing the resolver at the newest build** — the
  artifact now carries a provenance stamp the publish asserts against the tag, and an
  unstamped artifact chosen by recency is refused precisely because nothing ties it to
  the tag.
- **THE UPDATE FEED IS PART OF THE PUBLISH LANE — but a green release is still not a
  shipped one until you have seen the live feed.** `feed/feed.json` in the **public** repo
  is served at `https://updates.displayxr.org/feed.json`, the URL every installed browser's
  start-page banner reads, so a release the feed does not name is offered to nobody. Since
  browser-pvt#229, `publish-browser-releases.yml`'s LAST step ("Publish the update feed",
  `scripts/publish-feed.sh`) moves every platform the release carries (.exe → `latest` +
  `platforms.windows`, .apk → `platforms.android`, .deb → `platforms.linux`) and fails the
  run unless the live endpoint serves the new version — on a direct tag from this skill
  exactly as on a `promote.yml` release. (Before #229 only `promote.yml` wrote it, and
  1.0.9 through 1.2.2 — all tagged through this skill — had to be fed by hand. If the tagged
  commit predates #229 there is no `scripts/publish-feed.sh` in it and that old rule still
  applies.) It never
  moves a platform backwards, so re-publishing an old tag leaves the feed alone.
  Still **check the live feed before reporting** — it is the one thing users see:
  ```bash
  # Strip whatever prefix the tag carries ($TAG_PREFIX is `v`; historical browser
  # tags were `preview-`) — the feed's `version` is bare X.Y.Z either way.
  REL_VER="${NEW_TAG#preview-}"; REL_VER="${REL_VER#v}"
  curl -fsS https://updates.displayxr.org/feed.json \
    | jq -r '"latest(win) \(.latest.version)", (.platforms // {} | to_entries[] | "\(.key) \(.value.version)")' \
    | while read -r P FV; do
        [ "$FV" = "$REL_VER" ] && echo "feed $P: $FV" || echo "feed $P: $FV — STALE (this release is $REL_VER)"
      done
  ```
  A platform the release has no asset for legitimately stays on its old version. If the
  feed step failed (Pages slow, token), the release and the pin are already out — re-run
  the publish with `gh workflow run publish-browser-releases.yml -R "$REPO" --ref main
  -f tag="$NEW_TAG"` (it redoes the whole lane — re-signs, re-uploads with `--clobber`,
  re-dispatches the pin bump — all idempotent, then moves the feed), or
  preview it locally with `DRY_RUN=1 V=$REL_VER CHROMIUM=<pin> bash scripts/publish-feed.sh`
  in a browser-pvt checkout. **Security flag:** a direct tag has no pipeline release plan,
  so the feed says `security: false` (routine blue banner). For a security release cut
  this way, publish with `-f security=true` on that dispatch so installs get the red
  urgent banner.
- **Signing moves INTO the publish workflow, so Phase 3.5 is skipped — do not
  "fix" this by adding browser to the Phase 3.5 dispatch.** The browser is signed;
  it is just signed one step earlier than every other component. Its Windows
  installer goes through the *same* EV signing runner dispatch as everything else,
  but the publish lane fires it, not this skill — because the lane must also sign
  the **Android APK**, and that uses `apksigner` with a keystore rather than the
  hardware dongle the EV chain needs. One component, two signing mechanisms, one
  place to run them: the lane. By the time Phase 3 goes green the assets are
  already signed, so a hub-side re-sign would rebuild and overwrite a good asset.
- **Asset ops target `$REL_REPO`** (`displayxr-browser`), same trap as shell. The
  `versions-bump` dispatch fires from the pvt publish workflow with a
  `displayxr-publish-bot` token scoped to `displayxr-runtime`.
The browser also stays **opt-in** in the orchestrator (`--with browser`) — a release
through this skill must never promote it to a default install.

**Unity is special** — it ships a prebuilt `displayxr_unity.dll` (not an
installer) in a UPM `.tgz` release asset **and** on the `upm` git branch, has
**no** `versions.json` field (installed via UPM directly), and signs via the
provider's **`sign-artifact`** folder hook (send DLL → sign → re-inject), not
`build-signed-release.yml`. See the Unity branch in Phase 3.5. The macOS
`.bundle` stays unsigned (separate Apple track).

**Unity's version of record is in-tree (`package.json` `version`)** — not
`versions.json`, not the tag alone. It's what the website's org-sync generator
reads for `/platform-support` and what UPM consumers resolve. So the unity
release path (Phase 2) commits a **real** version bump as its marker, and the
sign block reconciles `main` when a release was cut by a direct tag; a website
`org-changed` dispatch refreshes the site (no `versions.json` bump fires for
unity). Consequence of getting this wrong: the site shows the previous version
even though the `.tgz`/`upm` carry the new one.

`runtime` → tell the user to use `/release` (in-repo). `installer` →
tell them to use `/installer-release`.

## CRITICAL: Launch Subagent

**Use the Agent tool with `subagent_type="general-purpose"` and `model="opus"`.**

**Model: pass `model="opus"` on that Agent call.** The Agent tool otherwise inherits the hub session's model, and when the hub runs on Fable 5 every release subagent runs on Fable too — a ~1 h `gh run watch` loop at Fable rates for work that is mechanical. Opus is the right tier for this workflow (David, 2026-09-18). The
subagent runs the clone + tag + multi-poll without blocking the main
thread.

### Subagent prompt template
```
Run the dxr-release skill at ~/.claude/skills/dxr-release/SKILL.md
(canonical: displayxr-runtime/.claude/skills/dxr-release/SKILL.md).
Component: [COMPONENT_ARG]   → resolve via the component→config map.
Version-spec: [VERSION_ARG]
Operate on a temp clone of the target repo (do NOT assume cwd is it).
Report the final state in the format defined in PHASE 6.
```

---

## PHASE 1: RESOLVE + PRE-FLIGHT

### Step 1.1: Resolve component → config
```bash
case "$COMPONENT" in
  shell)                         REPO=DisplayXR/displayxr-shell-pvt;          FIELD=shell;       WORKFLOW=publish-shell-releases.yml; REL_REPO=DisplayXR/displayxr-shell-releases ;;
  browser)                       REPO=DisplayXR/displayxr-browser-pvt;        FIELD=browser;     WORKFLOW=publish-browser-releases.yml; REL_REPO=DisplayXR/displayxr-browser ;;
  leia|leia-plugin)              REPO=DisplayXR/displayxr-leia-plugin;        FIELD=leia_plugin; WORKFLOW=build-windows.yml;           REL_REPO=DisplayXR/displayxr-leia-plugin ;;
  leia-conversion)               REPO=DisplayXR/displayxr-leia-conversion;    FIELD=leia_conversion; WORKFLOW=release.yml;             REL_REPO=DisplayXR/displayxr-leia-conversion ;;
  open-conversion)               REPO=DisplayXR/displayxr-conversion-open;    FIELD=conversion_open; WORKFLOW=release.yml;             REL_REPO=DisplayXR/displayxr-conversion-open ;;
  ultraleap)                     REPO=DisplayXR/displayxr-ultraleap;          FIELD=ultraleap;   WORKFLOW=release.yml;                 REL_REPO=DisplayXR/displayxr-ultraleap ;;
  open-tracking)                 REPO=DisplayXR/displayxr-tracking-open;      FIELD=tracking_open; WORKFLOW=release.yml;               REL_REPO=DisplayXR/displayxr-tracking-open ;;
  mcp)                           REPO=DisplayXR/displayxr-mcp;                FIELD=mcp_tools;   WORKFLOW=build.yml;                   REL_REPO=DisplayXR/displayxr-mcp ;;
  gauss|demo-gaussiansplat)      REPO=DisplayXR/displayxr-demo-gaussiansplat; FIELD=gauss_demo; WORKFLOW=build-windows.yml;           REL_REPO=DisplayXR/displayxr-demo-gaussiansplat ;;
  modelviewer|demo-modelviewer)  REPO=DisplayXR/displayxr-demo-modelviewer;   FIELD=modelviewer_demo; WORKFLOW=build-windows.yml;      REL_REPO=DisplayXR/displayxr-demo-modelviewer ;;
  mediaplayer|demo-mediaplayer)  REPO=DisplayXR/displayxr-demo-mediaplayer;   FIELD=mediaplayer_demo; WORKFLOW=build-windows.yml;      REL_REPO=DisplayXR/displayxr-demo-mediaplayer ;;
  avatar|demo-avatar)            REPO=DisplayXR/displayxr-demo-avatar;        FIELD=avatar_demo;      WORKFLOW=build-windows.yml;      REL_REPO=DisplayXR/displayxr-demo-avatar ;;
  earthview|demo-earthview)      REPO=DisplayXR/displayxr-demo-earthview;     FIELD=earthview_demo;   WORKFLOW=build-macos.yml;       REL_REPO=DisplayXR/displayxr-demo-earthview ;;
  unity)                         REPO=DisplayXR/displayxr-unity;              FIELD="";               WORKFLOW=build-native.yml;      REL_REPO=DisplayXR/displayxr-unity ;;
  runtime)                       echo "Use /release (in-repo) for the runtime."; exit 1 ;;
  installer)                     echo "Use /installer-release for the bundle.";  exit 1 ;;
  *)                             echo "Unknown component '$COMPONENT'. One of: shell, leia-plugin, leia-conversion, open-conversion, ultraleap, open-tracking, mcp, browser, gauss, modelviewer, mediaplayer, avatar, earthview, unity."; exit 1 ;;
esac
# FIELD="" (unity) → no versions.json entry; skip the Phase 4 versions-bump watch.
# Tag shape is `vX.Y.Z` for EVERY component, browser included (browser-pvt#120 retired
# the `preview-X.Y.Z` channel at v1.0.0). Every later regex/derivation goes through
# TAG_PREFIX, so the variable stays even though there is no longer a carve-out.
TAG_PREFIX=v
TAG_RE="^${TAG_PREFIX}[0-9]+\.[0-9]+\.[0-9]+$"
echo "repo=$REPO field=$FIELD workflow=$WORKFLOW rel_repo=$REL_REPO tag_prefix=$TAG_PREFIX"
```

### Step 1.2: Clone the target repo to a temp dir
The hub does NOT keep sibling checkouts; clone fresh each release.
```bash
WORK=$(mktemp -d)
gh repo clone "$REPO" "$WORK/repo" -- --quiet
cd "$WORK/repo"
```

### Step 1.3: Resolve version-spec
- Literal tag → validate against `$TAG_RE` (`^v[0-9]+\.[0-9]+\.[0-9]+$`, for every
  component including browser), use as-is. A `preview-X.Y.Z` spec is a hard error, not a
  rewrite: that channel is retired — say so and ask for the `vX.Y.Z` the caller meant.
- `patch`/`minor`/`major` → compute from
  `git tag --sort=-creatordate | grep -E "$TAG_RE" | head -1`, keeping `$TAG_PREFIX`.

### Step 1.4: Pre-flight on the clone
```bash
git fetch origin --tags --quiet
SIGN_ONLY=0
if git rev-parse "$NEW_TAG" >/dev/null 2>&1; then
  # unity: an existing tag means the release was ALREADY cut — commonly by a
  # direct `v*` tag push on the displayxr-unity repo (its build-native.yml then
  # publishes the .tgz + upm UNSIGNED, since CI holds no cert). Don't error;
  # switch to SIGN-ONLY: skip Phase 2 (marker+tag) and Phase 3 (CI watch) and go
  # straight to Step 3.5.0 to sign + re-inject the DLL into the existing release.
  # Makes `/dxr-release unity vX.Y.Z` idempotent regardless of WHERE it was cut.
  # (For every other component an existing tag stays a hard error — no post-hoc
  # sign path.)
  if [ "$COMPONENT" = unity ]; then
    SIGN_ONLY=1; echo "unity $NEW_TAG already released — SIGN-ONLY mode (sign + re-inject the existing release)."
  else
    echo "Tag $NEW_TAG already exists on $REPO"; exit 1
  fi
fi
PREV_TAG=$(git tag --sort=-creatordate | grep -E "$TAG_RE" | head -1)
# Clone defaults to the default branch (main) — no branch check needed.
```

---

## PHASE 2: MARKER COMMIT + TAG

**Skip this entire phase when `SIGN_ONLY=1`** (unity, release already cut) — the
tag + release already exist; jump straight to Phase 3.5.

Create a "Release vX.Y.Z" marker commit on the sibling's `main` and tag
THAT commit — same pattern as `/release` on the runtime, so every repo's
history shows an obvious release boundary (which release got which
commits). For most components the marker is **empty** (no version content
= no drift vector) — their version lives in `versions.json` (bumped by the
dispatch) or is derived from the tag at build time.

**Unity is the exception — its marker MUST bump the in-tree version.**
Unlike every other component, Unity's version of record is
`package.json`'s `version` field: it's what the website's org-sync
generator reads for the `/platform-support` dashboard and what UPM
consumers resolve. `build-native.yml` patches the version into the `.tgz`
asset and the `upm` branch **from the tag**, but never commits that bump
back to `main` — so an empty marker leaves `main` (and therefore the
website) showing the *previous* version. So for unity the marker is a
**real** commit that bumps `package.json` (and prepends a `CHANGELOG.md`
stub) to the release version, tagged as the release. This is not drift —
the in-tree version IS unity's source of truth.

```bash
if [ "$COMPONENT" = unity ]; then
  VER="${NEW_TAG#v}"
  jq --arg v "$VER" '.version = $v' package.json > package.json.tmp && mv package.json.tmp package.json
  if [ -f CHANGELOG.md ]; then
    # Insert a stub entry before the first "## [" heading (keeps the file title),
    # seeded with the commits since the previous tag — curate afterwards if wanted.
    ENTRY="## [$VER] - $(date +%F)
$(git log --oneline --no-merges "$PREV_TAG..HEAD" 2>/dev/null | sed 's/^/- /')
"
    awk -v e="$ENTRY" 'BEGIN{d=0} /^## \[/&&!d{print e; d=1} {print} END{if(!d)print e}' CHANGELOG.md > CHANGELOG.md.tmp && mv CHANGELOG.md.tmp CHANGELOG.md
    git add CHANGELOG.md
  fi
  git add package.json
  git commit -m "Release $NEW_TAG"                    # real bump commit = the marker
else
  git commit --allow-empty -m "Release $NEW_TAG"      # empty marker (version lives elsewhere)
fi
# Retry once if main moved underneath us (empty commit rebases trivially; the
# unity bump may need a re-apply — `git pull --rebase` handles both).
git push origin HEAD:main || (git pull --rebase origin main && git push origin HEAD:main)
git tag -a "$NEW_TAG" -m "$NEW_TAG

Commits since $PREV_TAG:
$(git log --oneline --no-merges "$PREV_TAG..HEAD" 2>/dev/null | head -20)"
git push origin "$NEW_TAG"
```

For unity, `build-native.yml`'s "Verify package.json version matches tag"
step then becomes a no-op (main already matches) instead of a silent
working-tree-only patch.

Notes:
- The marker push fires the sibling's regular main-push CI alongside
  the tag-triggered release run — a harmless (if slightly wasteful)
  duplicate. Siblings can adopt the runtime's empty-diff →
  docs_only=true `DetectChanges` short-circuit to make it ~free.
- If the sibling's ruleset rejects the direct push to main, fall back
  to tagging HEAD directly and flag it in the Phase 6 report.

The temp clone can be deleted after the tag is pushed — the rest of the
flow polls GitHub via `gh api`, no local checkout needed. Keep it until
Phase 6 only if you want `git log` for the report.

---

## PHASE 3: WATCH THE REPO'S CI

**Skip this entire phase when `SIGN_ONLY=1`** (unity, release already cut) — its
CI already ran and published the release; go straight to Phase 3.5.

### Step 3.1: Find the tag's CI run
```bash
for i in $(seq 1 12); do
  RUN_ID=$(gh run list -R "$REPO" --workflow="$WORKFLOW" --branch="$NEW_TAG" \
            --limit=1 --json databaseId --jq '.[0].databaseId // empty')
  [ -n "$RUN_ID" ] && break
  sleep 10
done
[ -z "$RUN_ID" ] && { echo "No CI run found for $NEW_TAG on $REPO"; exit 1; }
```

### Step 3.2: Poll to completion
Typical wall-clock: leia ~20min, mcp ~5min, shell ~15min, gauss ~25min.
```bash
while :; do
  S=$(gh run view "$RUN_ID" -R "$REPO" --json status,conclusion \
        --jq '.status + "/" + (.conclusion // "?")')
  echo "  ci: $S"
  [[ "$S" == completed* ]] && break
  sleep 30
done
CI_CONC="${S#completed/}"
```

### Step 3.3: Branch on outcome
- `success` → Phase 3.5
- else → STOP, report failed jobs via `gh run view "$RUN_ID" -R "$REPO" --log-failed`. No rollback — tags are sticky; user retries with a new tag.

---

## PHASE 3.5: CODE-SIGN THE COMPONENT INSTALLER (capability-gated)

**Skip this entire phase for `browser`** — signing already happened, one step
earlier. Its publish workflow dispatches the same EV signing runner this phase
would (Windows installer) *and* signs the Android APK with `apksigner` + a
keystore, which the dongle-bound EV chain cannot do. Both must run in the lane,
so both do. The assets are signed by the time Phase 3 goes green; re-dispatching
here would rebuild and clobber them. Verify instead of re-signing:
```bash
if [ "$COMPONENT" = browser ]; then
  gh release view "$NEW_TAG" -R "$REL_REPO" --json assets --jq '.assets[].name'   # expect DisplayXR-Browser-Setup-X.Y.Z.exe + DisplayXR-Browser-X.Y.Z-android-arm64.apk
  SIGNED=in-ci; SKIP_SIGN=1
fi
```
and go to Phase 3.6.

Same model as the runtime's `/release` skill: GitHub-hosted CI builds the
component **unsigned** (contributor PRs/pushes stay unsigned by design; no
secret lives in these public repos). A signed release is produced by the
**self-hosted signing runner** — it rebuilds the tagged commit with the
box-local EV signer (full chain: inner binaries → installer `.exe` → the NSIS
uninstaller) and returns the signed installer as an artifact this skill uploads
over the CI asset. **This box needs no Windows toolchain and holds no secret**
— it only dispatches the runner and re-uploads, so `/dxr-release` runs from any
OS. If the runner is unreachable, the release ships the unsigned CI installer
(signing never gates publishing).

This matters most for **leia-plugin** — its vendor plug-in DLL is in the load
path of every app that uses that display, so Smart App Control blocks it
unsigned. Demos with Windows installers are next; `mcp` ships DLLs too.

The per-component build recipe lives in the runner workflow
(`build-signed-release.yml` on the provider repo named by the `DXR_SIGN_REPO`
**local env var** — this public repo names no provider path) — a single source of
truth — so this skill only names the component + ref, not build commands. Set
`DXR_SIGN_REPO` in your env to sign (unset → unsigned); point it elsewhere to swap
signers. Contract: `docs/specs/runtime/release-signing.md`.

### Parallel releases contend for ONE signing runner — identity rules (read first)

**Never identify "our" signing run as the newest one.** Every component release (and the
runtime's `/release`, and the browser's publish lane) dispatches onto the **same** signing
provider, whose `build-signed-release.yml` and `sign-artifact` each serialise on a single
concurrency group that keeps only **one waiting run** — so a new dispatch from any parallel
release **cancels** whichever run is still waiting. On 2026-10-11 five demo releases ran in
parallel: gauss's dispatch was cancelled within 2 s by the next component's, and the old
lookup ("newest `workflow_dispatch` run created after `$SINCE`") resolved gauss to
**mediaplayer's** run; the `*Setup-*.exe` download glob then matched mediaplayer's installer
and `--clobber` would have published it on the gauss release. Only a manual look at the
downloaded file name stopped it. The rules below are why the lookup is written this way:
1. **Track the run `gh workflow run` prints** (recent `gh` prints the new run's URL). Only if
   nothing was printed, fall back to a run created since the dispatch that **provably** carries
   our marker — the provider exposes no inputs and a bare `display_title`, so the marker is
   the job's first step name, `Checkout <repo> @ <ref>` (build-signed-release), or the
   `release_tag` echoed in the completed run's log (sign-artifact).
2. **`cancelled` = displaced, not failed.** Wait until the workflow has no run that is not
   `completed`, then re-dispatch **once** and track the new run. Never fall back to "newest".
3. **Assert artifact identity before any upload**: exactly `<Name>Setup-<version>.exe` in the
   artifact, carrying `<version>` inside it (or, for `sign-artifact`, the returned file is the
   payload we sent plus a signature). Anything else → ship unsigned and flag it.

Define these once; Steps 3.5.0 and 3.5.3 source them. The Bash tool does not keep shell
functions between calls, so they are saved to a file (`$WORK` is the Phase 1 temp dir):
```bash
cat > "$WORK/sign_helpers.sh" <<'SIGN_HELPERS'
# ── Signing-run identity helpers ────────────────────────────────────────────
# sign_dispatch <workflow> <marker> [-f k=v ...]  → sets SIGN_RUN ("" = not located)
sign_dispatch() {
  local wf="${1}" marker="${2}" since out id cand st; shift 2
  since="$(date -u +%Y-%m-%dT%H:%M:%SZ)"
  out=$(gh workflow run "$wf" -R "$SIGN_REPO" "$@" 2>&1); printf '%s\n' "$out"
  # 1) The run gh printed. Recent gh prints the new run's URL on dispatch.
  id=$(printf '%s\n' "$out" | sed -nE 's#.*/actions/runs/([0-9]+).*#\1#p' | head -1)
  # 2) Fallback ONLY when nothing was printed: a run created since $since that
  #    PROVABLY carries our marker — in its job step names (build-signed-release's
  #    first step is "Checkout <repo> @ <ref>") or, once completed, in its log
  #    (sign-artifact's log echoes the release_tag). NEVER the bare newest run:
  #    under parallel releases that is another component's. A run that has not
  #    started yet shows neither, so keep polling (<= 40 min).
  if [ -z "$id" ]; then
    for _ in $(seq 1 160); do
      while read -r cand st; do
        [ -n "$cand" ] || continue
        if gh api "repos/$SIGN_REPO/actions/runs/$cand/jobs" --jq '.jobs[].steps[].name' 2>/dev/null | grep -qF -- "$marker" \
           || { [ "$st" = completed ] && gh run view "$cand" -R "$SIGN_REPO" --log 2>/dev/null | grep -qF -- "$marker"; }; then
          id="$cand"; break 2
        fi
      done <<RUNS
$(gh run list -R "$SIGN_REPO" --workflow "$wf" --event workflow_dispatch --limit 20 \
    --json databaseId,createdAt,status \
    --jq "[.[]|select(.createdAt>=\"$since\")]|.[]|\"\(.databaseId) \(.status)\"")
RUNS
      sleep 15
    done
  fi
  SIGN_RUN="$id"
}

# sign_track <workflow> <marker> [-f k=v ...]  → dispatch, wait, and re-dispatch ONCE if
# the run was cancelled. Returns 0 only on conclusion=success; SIGN_RUN/SIGN_CONCL set.
sign_track() {
  local wf="${1}" marker="${2}" attempt; shift 2
  SIGN_RUN=""; SIGN_CONCL=""
  for attempt in 1 2; do
    sign_dispatch "$wf" "$marker" "$@"
    [ -n "$SIGN_RUN" ] || { SIGN_CONCL=unlocated; return 1; }
    echo "tracking $wf run $SIGN_RUN (attempt $attempt)"
    until [ "$(gh run view "$SIGN_RUN" -R "$SIGN_REPO" --json status --jq .status 2>/dev/null)" = completed ]; do sleep 30; done
    SIGN_CONCL=$(gh run view "$SIGN_RUN" -R "$SIGN_REPO" --json conclusion --jq .conclusion)
    [ "$SIGN_CONCL" = cancelled ] && [ "$attempt" = 1 ] || break
    echo "run $SIGN_RUN was CANCELLED (another release's dispatch displaced it) — waiting for $wf to go idle, then re-dispatching once"
    while [ "$(gh run list -R "$SIGN_REPO" --workflow "$wf" --limit 20 --json status \
                --jq '[.[]|select(.status!="completed")]|length')" != 0 ]; do sleep 30; done
    sleep $((RANDOM % 30))   # de-synchronise agents that idle-waited together
  done
  [ "$SIGN_CONCL" = success ]
}

# exe_has_version <file> <X.Y.Z> — the bare version occurs in the file (NSIS VERSIONINFO
# is UTF-16LE; macOS `strings` has no -el, hence python).
exe_has_version() {
  python3 -I -c 'import sys,re
d=open(sys.argv[1],"rb").read(); v=sys.argv[2]
pat=r"(?<![0-9.])"+re.escape(v)+r"(?![0-9])"
hit=re.search(pat,d.decode("utf-16-le","ignore")) or re.search(pat,d[1:].decode("utf-16-le","ignore")) or re.search(pat.encode(),d)
sys.exit(0 if hit else 1)' "${1}" "${2}"; }

# signed_is_our_payload <signed> <original> — <signed> is <original> plus an Authenticode
# signature (signing rewrites only PE-header fields in the first 1 KiB and appends).
signed_is_our_payload() {
  python3 -I -c 'import sys
s=open(sys.argv[1],"rb").read(); o=open(sys.argv[2],"rb").read()
sys.exit(0 if len(s)>len(o) and s[1024:len(o)]==o[1024:] else 1)' "${1}" "${2}"; }
SIGN_HELPERS
```

### Step 3.5.0: Unity — sign the prebuilt DLL via `sign-artifact`, then re-inject

Unity is NOT an installer: it ships a prebuilt **`displayxr_unity.dll`** in both
the UPM **`.tgz`** release asset and the **`upm`** git branch (CI produced both
UNSIGNED). There's no NSIS chain to rebuild, so we don't use
`build-signed-release.yml`. Instead **send just the DLL to the provider's
`sign-artifact` folder hook** (no rebuild, no PAT, no local toolchain — the same
primitive `sign-hook.sh` / `/installer-release` use) and re-inject the signed DLL
into both channels. Signing never gates publishing: any failure leaves the
unsigned CI release and is flagged in the report. If `COMPONENT=unity`, run this
block and then **skip the rest of Phase 3.5 and all of Phase 4** (Unity has no
`versions.json` field) — go straight to the Phase 6 report.

This block runs identically whether the release was **cut by this skill** (fresh
tag) or **cut directly on the displayxr-unity repo** (`SIGN_ONLY=1`) — either way
the `.tgz` asset + `upm` branch already exist, and we just sign + re-inject. So
signing a directly-released Unity version = re-run `/dxr-release unity <that
version>`; it detects the existing release and signs it in place.

```bash
if [ "$COMPONENT" = unity ]; then
  SIGN_REPO="${DXR_SIGN_REPO}"   # local env only; unset -> unsigned (public repo names no provider)
  . "$WORK/sign_helpers.sh"      # sign_track / signed_is_our_payload (identity rules above)
  VER="${NEW_TAG#v}"

  # Fail-closed Authenticode check on one file: prints the Status and succeeds
  # only on "Valid". Prefer PowerShell 7 (`pwsh`): Windows PowerShell 5.1
  # launched from git-bash on a box that also has pwsh inherits pwsh's
  # PSModulePath, cannot load Microsoft.PowerShell.Security, and a
  # "count the non-Valid ones" test then prints 0 with exit 0 -- a false
  # "signed" (bit displayxr-unreal's /release on v0.9.3). Count the positive
  # answer, never the absence of failures, and never swallow stderr.
  # No PowerShell (Linux/macOS release box): osslsigncode gives the same
  # fail-closed answer — "Signature verification: ok" on the chain + timestamp,
  # and the signer must be Leia. (unity v2.25.2 was released from a Linux box and
  # shipped unsigned for an hour because this helper only knew PowerShell.)
  verify_authenticode_file() {
    local f="${1}" ps="" out
    # PowerShell only on Windows (git-bash: cygpath present). Homebrew pwsh on a
    # Mac has no Get-AuthenticodeSignature and no cygpath, so it must fall to
    # osslsigncode instead of failing every verify.
    if command -v cygpath >/dev/null 2>&1; then
      if command -v pwsh >/dev/null 2>&1; then ps=pwsh
      elif command -v powershell >/dev/null 2>&1; then ps=powershell; fi
    fi
    if [ -n "$ps" ]; then :
    elif command -v osslsigncode >/dev/null 2>&1; then
      # CA bundle path is per-OS: Debian/Ubuntu, RHEL, macOS (system / Homebrew).
      # A missing -CAfile fails every verify, so a macOS release box reported a
      # good signature as unsigned (unity v2.27.0) until this probed for one.
      local ca=""
      for c in /etc/ssl/certs/ca-certificates.crt /etc/pki/tls/certs/ca-bundle.crt \
               /etc/ssl/cert.pem /opt/homebrew/etc/ca-certificates/cert.pem /usr/local/etc/ca-certificates/cert.pem; do
        [ -s "$c" ] && { ca="$c"; break; }
      done
      [ -n "$ca" ] || { echo "osslsigncode: no CA bundle found"; return 1; }
      # osslsigncode fetches the certificates' CRLs itself, with no timeout: on a
      # slow or VPN'd link it hung for 10+ min (unity v2.28.0). Bound it at 90 s
      # (perl alarm: macOS has no `timeout`); if it times out, verify chain +
      # signature + timestamp with -ignore-crl and say revocation wasn't checked.
      # The signing runner has already fail-closed-verified the same file online.
      out=$(perl -e 'alarm 90; exec @ARGV' osslsigncode verify -in "$f" -CAfile "$ca" 2>&1); local rc=$?
      if [ "$rc" = 142 ] && osslsigncode --help 2>&1 | grep -q -- '-ignore-crl'; then
        out=$(perl -e 'alarm 90; exec @ARGV' osslsigncode verify -in "$f" -CAfile "$ca" -ignore-crl 2>&1)
        if grep -q '^Signature verification: ok' <<<"$out" && grep -q 'Subject: CN=Leia' <<<"$out"; then
          echo "Valid (CRL fetch timed out; revocation not checked here)"; return 0
        fi
      fi
      if grep -q '^Signature verification: ok' <<<"$out" && grep -q 'Subject: CN=Leia' <<<"$out"; then echo "Valid"; return 0; fi
      echo "osslsigncode: $(grep -E -m1 'Failed|error|Error' <<<"$out" || echo not-valid)"; return 1
    else echo "no-powershell-no-osslsigncode (apt install osslsigncode)"; return 1; fi
    out=$("$ps" -NoProfile -Command "\$ErrorActionPreference='Stop'; (Get-AuthenticodeSignature '$(cygpath -w "$f")').Status" 2>&1 | tr -d '\r' | tail -1)
    echo "$out"; [ "$out" = "Valid" ]
  }

  # ── Reconcile main's in-tree version ──────────────────────────────────────
  # Runs for BOTH paths. On the fresh-tag path Phase 2 already bumped main, so
  # this is a no-op. On the SIGN_ONLY path (release cut by a DIRECT `v*` tag on
  # displayxr-unity — Phase 2 skipped) main's package.json was never bumped and
  # no release marker exists, so the website's /platform-support shows the OLD
  # version even though the .tgz/upm branch carry the new one (build-native.yml
  # patches those from the tag but never commits back to main). Push a forward
  # bump + marker so main is authoritative for the org-sync generator.
  git fetch origin main --quiet 2>/dev/null || true
  MAIN_VER=$(git show origin/main:package.json 2>/dev/null | jq -r .version 2>/dev/null)
  if [ -n "$MAIN_VER" ] && [ "$MAIN_VER" != "$VER" ]; then
    echo "main package.json=$MAIN_VER but tag=$VER — pushing forward bump + marker."
    git checkout -B main origin/main --quiet
    jq --arg v "$VER" '.version = $v' package.json > package.json.tmp && mv package.json.tmp package.json
    git add package.json
    git commit -m "Release $NEW_TAG (post-tag version reconcile)"
    git push origin HEAD:main || (git pull --rebase origin main && git push origin HEAD:main)
    echo "✓ main package.json bumped to $VER (CHANGELOG left for manual curation on this path)."
    UNITY_MAIN_RECONCILED=yes   # surface in the Phase 6 report
  fi

  TGZ="com.displayxr.unity-${VER}.tgz"
  DLL_REL="Runtime/Plugins/Windows/x64/displayxr_unity.dll"
  UNITY_SIGNED=no

  if ! gh workflow view sign-artifact -R "$SIGN_REPO" >/dev/null 2>&1; then
    echo "⚠ SIGNING SKIPPED for unity — no access to the signing runner ($SIGN_REPO). Ships unsigned."
  else
    D=$(mktemp -d)
    gh release download "$NEW_TAG" -R "$REPO" -p "$TGZ" -D "$D"       # the just-released .tgz
    mkdir -p "$D/x"; tar xzf "$D/$TGZ" -C "$D/x"
    # Glob-and-test, never `ls` (an `ls -F` alias appends `/` here and `*` on executables).
    PKGDIR=""
    # `package/` is the npm layout Unity's tarball install needs (displayxr-unity#452);
    # releases through v2.36.0 used com.displayxr.unity-X.Y.Z/. The repack keeps whichever.
    for d in "$D"/x/package "$D"/x/com.displayxr.unity-*; do [ -d "$d" ] && { PKGDIR="$d"; break; }; done
    DLL="$PKGDIR/$DLL_REL"
    if [ ! -f "$DLL" ]; then
      echo "⚠ $DLL_REL not found in $TGZ — ships unsigned."
    else
      mkdir -p "$D/in"; cp "$DLL" "$D/in/"                            # fold ONLY the DLL into a sign folder
      # portable zip: git-bash on Windows has no `zip` — fall back to PowerShell.
      if command -v zip >/dev/null; then ( cd "$D/in" && zip -qr "$D/unsigned.zip" . )
      else powershell -NoProfile -Command "Compress-Archive -Path '$(cygpath -w "$D/in")\*' -DestinationPath '$(cygpath -w "$D/unsigned.zip")' -Force"; fi
      # NOTE: name this SIGN_TAG, never TMP. `TMP` is an exported env var on
      # git-bash/Windows (Go's os.TempDir() reads %TMP%), so assigning to it
      # repoints every child process's temp dir at a relative path — and
      # `gh run download` below then dies with "error initializing temporary
      # file: open <cwd>\sign-unity-...\gh-artifact.zip: The system cannot
      # find the path specified", leaving the release silently unsigned.
      # Windows-only (macOS/Linux Go reads TMPDIR), so it never repros on mac.
      SIGN_TAG="sign-unity-$(date +%s)-$$"
      gh release create "$SIGN_TAG" -R "$SIGN_REPO" --prerelease --title "$SIGN_TAG" \
         --notes "temp unity-signing payload (auto-deleted)" "$D/unsigned.zip"
      # Identity-tracked dispatch (rules above): printed URL, else a run whose log echoes
      # $SIGN_TAG; a displaced (cancelled) run is re-dispatched once.
      SIGNED_DLL=""
      if sign_track sign-artifact "$SIGN_TAG" -f release_tag="$SIGN_TAG"; then
        RID="$SIGN_RUN"
        # Clear the download dirs first: a stale signed.zip left in $D/out (e.g. when $D is a
        # reused scratch folder) makes unzip extract the WRONG file and the identity check refuse it.
        rm -rf "$D/out" "$D/signed"
        gh run download "$RID" -R "$SIGN_REPO" -n signed -D "$D/out"
        # portable unzip (git-bash on Windows has no `unzip`).
        if command -v unzip >/dev/null; then ( cd "$D/out" && unzip -qo signed.zip -d "$D/signed" 2>/dev/null || true )
        else powershell -NoProfile -Command "Expand-Archive -Path '$(cygpath -w "$D/out/signed.zip")' -DestinationPath '$(cygpath -w "$D/signed")' -Force"; fi
        # Never parse `ls` (an -F alias appends `*` and the suffixed path silently fails
        # downstream — bit installer-release on bundle v2.0.15). Test the path directly.
        SIGNED_DLL="$D/signed/displayxr_unity.dll"; [ -f "$SIGNED_DLL" ] || SIGNED_DLL=""
        # Identity: the returned DLL must be OUR payload plus a signature, not another job's file.
        if [ -n "$SIGNED_DLL" ] && ! signed_is_our_payload "$SIGNED_DLL" "$D/in/displayxr_unity.dll"; then
          echo "REFUSING: sign-artifact run $RID returned a displayxr_unity.dll that is not our payload + signature."; SIGNED_DLL=""
        fi
      else
        echo "sign-artifact run ${SIGN_RUN:-<none>} ended '$SIGN_CONCL'."
      fi
      gh release delete "$SIGN_TAG" -R "$SIGN_REPO" --yes --cleanup-tag >/dev/null 2>&1 || true

      if [ -z "$SIGNED_DLL" ]; then
        echo "⚠ sign-artifact did not return a signed DLL — ships unsigned."
      elif ! DLL_STATUS=$(verify_authenticode_file "$SIGNED_DLL"); then
        # The runner returned a file but this box cannot prove it carries a Valid
        # signature. Do not re-inject something we cannot vouch for over the CI
        # asset; leave the release as CI shipped it and say so.
        echo "⚠ returned displayxr_unity.dll is not Authenticode-Valid here ($DLL_STATUS) — NOT re-injected; ships as CI built it."
        UNITY_SIGNED=unverified
      else
        # Channel 1 — repack the .tgz with the signed DLL, re-upload over the asset.
        cp "$SIGNED_DLL" "$DLL"
        # COPYFILE_DISABLE + --no-mac-metadata: macOS bsdtar otherwise adds a `._<name>`
        # AppleDouble entry for EVERY file (v2.33.0 shipped 297 of them; Unity imports
        # `._*.meta` / `._*.so` from a tarball install as junk assets). macOS `tar tzf`
        # HIDES those entries, so count with Python's tarfile and refuse a dirty pack.
        find "$D/x" -name '._*' -delete
        ( cd "$D/x" && if tar --version 2>/dev/null | grep -q bsdtar; then
            COPYFILE_DISABLE=1 tar --no-mac-metadata --no-xattrs -czf "$D/$TGZ" "$(basename "$PKGDIR")"
          else tar czf "$D/$TGZ" "$(basename "$PKGDIR")"; fi )
        AD=$(python3 -I -c 'import tarfile,sys;print(sum("/._" in n or n.startswith("._") for n in tarfile.open(sys.argv[1]).getnames()))' "$D/$TGZ")
        [ "$AD" = 0 ] || { echo "REFUSING: repacked $TGZ has $AD AppleDouble (._*) entries"; exit 1; }
        gh release upload "$NEW_TAG" "$D/$TGZ" --clobber -R "$REPO"
        # Channel 2 — put the signed DLL on the `upm` branch + move its version tag.
        # Uses the Phase-1 clone (cwd = the repo). CI already force-pushed `upm`
        # with the unsigned DLL; we layer the signed one on top and force-push.
        git fetch origin upm --quiet && git checkout -B upm origin/upm
        cp "$SIGNED_DLL" "$DLL_REL"; git add -f "$DLL_REL"
        git commit -q -m "Sign displayxr_unity.dll for ${NEW_TAG} (Leia EV)" || echo "(upm already signed)"
        git push -f origin upm
        git tag -f "upm/${NEW_TAG}" && git push -f origin "upm/${NEW_TAG}"
        # Move the release tag too: it sits on main's release commit, whose committed
        # DLL is UNSIGNED, so a `#vX.Y.Z` git install got the unsigned DLL (found on
        # v2.36.0). build-native.yml (displayxr-unity#452+) recognises a tag on this
        # "Sign displayxr_unity.dll for" commit and builds/releases nothing. A upm
        # branch cut BEFORE #452 has no such guard and the push would re-run the
        # release over the signed upm — so check for the guard first.
        if git show HEAD:.github/workflows/build-native.yml | grep -q 'repoint=true'; then
          git tag -f "$NEW_TAG" HEAD && git push -f origin "refs/tags/$NEW_TAG"
        else
          echo "⚠ $NEW_TAG left on main's release commit: this upm branch predates the re-point guard (displayxr-unity#452)."
        fi
        UNITY_SIGNED=yes
        echo "✅ unity: signed displayxr_unity.dll (Authenticode $DLL_STATUS) re-injected into the .tgz asset + upm branch."
      fi
    fi
    rm -rf "$D"
  fi
  # Refresh the website now — unity fires no versions-bump, so nothing else kicks
  # the site's org-sync. Best-effort; the daily cron catches it otherwise. (Needs
  # a gh token with access to displayxr-website; the direct-push flow already has it.)
  gh api repos/DisplayXR/displayxr-website/dispatches -f event_type=org-changed >/dev/null 2>&1 \
    && echo "✓ fired org-changed at displayxr-website (regenerates the unity version on /platform-support)" \
    || echo "(could not dispatch org-changed to displayxr-website — the daily cron will catch up)"
  # The DLL was Authenticode-verified above before re-injection; UNITY_SIGNED is
  # yes only on a positive Valid answer, unverified when the check itself failed.
  # Unity has no versions.json field → SKIP Steps 3.5.1–3.5.3 and Phase 4; go to Phase 6.
fi
```

### Step 3.5.1: Resolve signing capability (OS-agnostic)
*(installer components — skipped for unity, handled in Step 3.5.0)*
The capability is *"can this box dispatch the signing runner?"* — no Windows
host, no local secret.

```bash
SIGN_REPO="${DXR_SIGN_REPO}"   # local env only; the public repo names no provider
if [ -n "$SIGN_REPO" ] && gh workflow view build-signed-release.yml -R "$SIGN_REPO" >/dev/null 2>&1; then
  SIGNED=yes
else
  echo "⚠  SIGNING SKIPPED for $COMPONENT — DXR_SIGN_REPO unset in the env, or the runner is unreachable."
  echo "   Release ships the UNSIGNED CI installer. Re-run /dxr-release $COMPONENT $NEW_TAG"
  echo "   from a box whose gh auth can dispatch that workflow."
  SIGNED=no   # continue — do not fail the release
fi
```

**earthview signs its WINDOWS installer (not its macOS `.pkg`).** earthview ships
BOTH a `DisplayXREarthViewSetup-*.exe` (Windows, from `build-windows.yml`) and a
macOS `.pkg` (from `build-macos.yml` — the workflow this skill watches in Phase 3).
The Windows installer IS signable — it has an `earthview` component in
`build-signed-release.yml` (cesium-native + ezvcpkg + OpenXR-loader build on the
runner) — so it goes through the normal Step 3.5.1–3.5.3 flow. Only the macOS
`.pkg` stays unsigned (needs Apple Developer ID + `productsign` on a Mac — a
separate flow); the fail-closed verify only inspects the `.exe`, so the unsigned
`.pkg` never blocks. **No `SIGNED=no` override** — earthview signs like any other
Windows installer.

**earthview race guard:** Phase 3 waits on `build-macos.yml`, so
`build-windows.yml` (which attaches the UNSIGNED `.exe` via softprops) may still
be running when we sign. In Step 3.5.3, before replacing the asset, wait for the
tag's Windows CI run to finish so its upload can't clobber the signed one:
```bash
if [ "$COMPONENT" = earthview ] || [ "$COMPONENT" = demo-earthview ]; then
  WIN_RUN=$(gh run list -R "$REPO" --workflow build-windows.yml --branch "$NEW_TAG" \
              --limit 1 --json databaseId --jq '.[0].databaseId // empty')
  [ -n "$WIN_RUN" ] && gh run watch "$WIN_RUN" -R "$REPO" --interval 20 --exit-status 2>/dev/null \
     || echo "(earthview: no/failed build-windows run for $NEW_TAG — proceeding; the signed --clobber upload is last-writer)"
fi
```

### Step 3.5.2: Normalize the component name for the workflow
The workflow expects canonical names (`runtime|leia-plugin|leia-conversion|open-conversion|open-tracking|mcp|gauss|modelviewer|mediaplayer|avatar|earthview`).
Map the skill's aliases:
```bash
case "$COMPONENT" in
  leia|leia-plugin)              COMP=leia-plugin ;;
  leia-conversion)               COMP=leia-conversion ;;
  open-conversion)               COMP=open-conversion ;;
  open-tracking)                 COMP=open-tracking ;;   # recipe pending its first test run
  gauss|demo-gaussiansplat)      COMP=gauss ;;
  modelviewer|demo-modelviewer)  COMP=modelviewer ;;
  avatar|demo-avatar)            COMP=avatar ;;
  mediaplayer|demo-mediaplayer)  COMP=mediaplayer ;;
  earthview|demo-earthview)      COMP=earthview ;;
  mcp)                           COMP=mcp ;;
  *)                             COMP="$COMPONENT" ;;
esac
```

### Step 3.5.3: Dispatch the runner build, wait, fetch + replace the asset (only if SIGNED=yes)

```bash
. "$WORK/sign_helpers.sh"   # sign_track / exe_has_version (identity rules at the top of Phase 3.5)
# Expected installer basename per component — the artifact must hold EXACTLY this file.
case "$COMP" in
  leia-plugin) INST=DisplayXRLeiaSRSetup ;;
  leia-conversion) INST=DisplayXRLeiaConversionSetup ;;
  open-conversion) INST=DisplayXROpenConversionSetup ;;
  open-tracking) INST=DisplayXROpenTrackingSetup ;;
  ultraleap)   INST=DisplayXRUltraleapSetup ;;
  mcp)         INST=DisplayXRMCPSetup ;;
  gauss)       INST=DisplayXRGaussianSplatSetup ;;
  modelviewer) INST=DisplayXRModelViewerSetup ;;
  mediaplayer) INST=DisplayXRMediaPlayerSetup ;;
  avatar)      INST=DisplayXRAvatarSetup ;;
  earthview)   INST=DisplayXREarthViewSetup ;;
  shell)       INST=DisplayXRShellSetup ;;
  *)           INST="" ;;
esac
VER="${NEW_TAG#"$TAG_PREFIX"}"
WANT_EXE="${INST}-${VER}.exe"
[ -n "$INST" ] || { echo "No expected installer name for $COMP — add it to the map; ship unsigned"; SIGNED=no; }

if [ "$SIGNED" = yes ]; then
  # Identity-tracked (rules at the top of Phase 3.5) — NEVER "newest run since $SINCE".
  if sign_track build-signed-release.yml "Checkout $REPO @ $NEW_TAG" \
       -f component="$COMP" -f repo="$REPO" -f ref="$NEW_TAG"; then
    echo "signing run $SIGN_RUN succeeded"
  else
    echo "Signing run ${SIGN_RUN:-<none>} ended '$SIGN_CONCL' — ship unsigned CI asset, flag in report"; SIGNED=no
  fi
fi

if [ "$SIGNED" = yes ]; then
  rm -rf _signed && gh run download "$SIGN_RUN" -R "$SIGN_REPO" -n signed-installer -D _signed
  # Glob-and-test, NEVER `ls`: an `ls -F` alias appends a `*` classifier to the
  # filename, so `$(ls ...)` yields `...Setup-2.1.0.0.exe*` and every later use
  # of the path silently fails. (Documented from bundle v2.0.15; hit AGAIN on
  # shell v2.1.0 — this line was the last `ls` left in the skill.)
  #
  # Identity, not a glob: a `*Setup-*.exe` glob matches ANY component's installer, which is
  # exactly how the 2026-10-11 lookup would have shipped mediaplayer's exe on gauss. Require
  # EXACTLY $WANT_EXE (no other .exe) and the bare version inside it.
  GOT_EXES=$(cd _signed 2>/dev/null && for f in *.exe; do [ -f "$f" ] && echo "$f"; done)
  SIGNED_EXE=""
  # ultraleap is the one component whose installer name carries a build number
  # (`<Name>-<ver>.<n>.exe`); accept exactly one such file and use its real name.
  if [ "$COMP" = ultraleap ] && [ "$(echo "$GOT_EXES" | wc -l | tr -d ' ')" = 1 ] &&
     echo "$GOT_EXES" | grep -Eq "^${INST}-${VER//./[.]}[.][0-9]+[.]exe\$"; then
    WANT_EXE="$GOT_EXES"
  fi
  if [ "$GOT_EXES" != "$WANT_EXE" ]; then
    echo "REFUSING: artifact of run $SIGN_RUN holds [${GOT_EXES//$'\n'/, }], expected exactly $WANT_EXE — another component's run? ship unsigned"; SIGNED=no
  elif ! exe_has_version "_signed/$WANT_EXE" "$VER"; then
    echo "REFUSING: _signed/$WANT_EXE does not carry version $VER — ship unsigned"; SIGNED=no
  else
    SIGNED_EXE="_signed/$WANT_EXE"
  fi
fi

if [ "$SIGNED" = yes ]; then
  # The runner already fail-closed-verified Status=Valid AND signer=Leia.
  #
  # The delete is a SAFETY NET, not the normal path. Every component's NSI now names its
  # installer `<Name>Setup-${VERSION}.exe` — version only, NO build number — so the runner's
  # output has the SAME name as CI's and `--clobber` replaces it in place. This block then
  # finds nothing to delete and correctly prints its NOTE.
  # It stays because the failure it guards is silent and expensive: if a component ever
  # regresses to stamping a build number (the runner rebuilds with 0, CI stamps the run
  # number, so `Setup-2.0.4.0.exe` vs `Setup-2.0.4.1883.exe` never collide), --clobber cannot
  # replace the CI asset and the release ships a signed AND an unsigned installer side by
  # side. The asset-count assertion below is what actually catches that — trust it, not this.
  #
  # ASSET OPS TARGET $REL_REPO, NOT $REPO. For most components they are the
  # same repo, which is why this block long read `$REPO` — but `shell` is the
  # row where they differ: the release object lives on displayxr-shell-releases
  # and `gh release view` against displayxr-shell-pvt fails with "release not
  # found", so the delete + upload silently do nothing and the release keeps
  # its UNSIGNED CI installer. (Hit for real on shell v2.1.0.)
  #
  # startswith/endswith, NOT test("...\\.exe$"): that regex needs a \\ that survives only in
  # single quotes; one extra layer of double-quoting makes it \. , jq rejects it as an invalid
  # escape, $( ) yields empty, and the old `[ -n "$CI_EXE" ] &&` guard swallowed it silently.
  # (Hit for real on runtime v2.0.4.) Need a regex? Write [.] — no escaping required.
  CI_EXE=$(gh release view "$NEW_TAG" -R "$REL_REPO" --json assets \
             --jq '.assets[].name | select(contains("Setup-") and endswith(".exe"))' \
           | grep -v -F "$(basename "$SIGNED_EXE")" || true)
  if [ -n "$CI_EXE" ]; then
    echo "$CI_EXE" | while read -r a; do
      gh release delete-asset "$NEW_TAG" "$a" --yes -R "$REL_REPO"
    done
  else
    echo "NOTE: no CI installer asset found to delete — verify the release has exactly one .exe"
  fi
  # Upload with retries, then PROVE the swap by size. A `--clobber` that dies mid-transfer
  # (seen: `connection reset by peer`, modelviewer v0.28.7) can leave the block at exit 0
  # with the UNSIGNED CI asset still in place — and the count check below passes on it,
  # because signed and unsigned share the filename. Size (or digest) is the real gate.
  WANT=$(stat -f%z "$SIGNED_EXE" 2>/dev/null || stat -c%s "$SIGNED_EXE")
  for i in 1 2 3 4; do
    gh release upload "$NEW_TAG" "$SIGNED_EXE" --clobber -R "$REL_REPO" && sleep 3
    GOT=$(gh release view "$NEW_TAG" -R "$REL_REPO" --json assets \
           --jq ".assets[] | select(.name==\"$(basename "$SIGNED_EXE")\") | .size")
    [ "$GOT" = "$WANT" ] && break
    echo "upload attempt $i: release asset size $GOT != signed $WANT — retrying"; sleep 10
  done
  [ "$GOT" = "$WANT" ] || { echo "ERROR: signed installer NOT on the release after 4 attempts (size $GOT vs $WANT) — the UNSIGNED CI asset is what users get. Fix before reporting."; SIGNED=no; }

  # Never ship signed + unsigned together.
  N=$(gh release view "$NEW_TAG" -R "$REL_REPO" --json assets \
        --jq '[.assets[].name | select(contains("Setup-") and endswith(".exe"))] | length')
  [ "$N" = 1 ] || echo "WARNING: $N installer .exe assets on $NEW_TAG — expected exactly 1 (signed)."
fi
```

No local checkout, no local build, no Windows toolchain — the temp clone from
Phase 1 is only used for the tag; signing happens entirely on the runner.

---

## PHASE 3.6: WRITE THE RELEASE NOTES

Sibling CI creates the GitHub Release but writes **no body** — `softprops/action-gh-release`
is invoked without `body` / `body_path` / `generate_release_notes`, so every
component released through this skill shipped a 1-byte release until this phase
existed. (Unity is the exception: its workflow extracts the tagged section from
`CHANGELOG.md` into `--notes-file`.)

This matters beyond tidiness. The website's news pipeline
(`/sync-website news`) parses release bodies for a **`## Highlights` / `## Features`**
section to decide what reaches the homepage feed; an empty body is invisible to
it and has to be triaged by reading commits by hand.

### Step 3.6.1: Classify the existing body

There are four kinds of body, and only one of them is off-limits:

```bash
gh release view "$NEW_TAG" -R "$REL_REPO" --json body -q '.body' > "$WORK/body.md"
BODY_LEN=$(wc -c < "$WORK/body.md" | tr -d ' ')
FIRST_HEADING=$(grep -m1 '^#\{1,4\} ' "$WORK/body.md" || true)

if [ "$BODY_LEN" -le 40 ]; then
  NOTES_MODE=fresh      # empty — author the whole body
elif printf '%s' "$FIRST_HEADING" | grep -qi "what's changed"; then
  NOTES_MODE=prepend    # GH auto-notes only — add curated sections ABOVE them
elif [ -z "$FIRST_HEADING" ] && grep -qi 'auto-published from' "$WORK/body.md"; then
  # CI provenance stub, NOT an authored body: shell's publish workflow writes
  # "Auto-published from displayxr-shell-pvt @ <sha>" (~84b, no heading), which
  # the length+heading test scores as `keep` — so this phase would never fire
  # for shell and it shipped an uncurated release. (Hit for real on v2.1.0.)
  NOTES_MODE=prepend    # curated sections above; keep the provenance line below
else
  NOTES_MODE=keep       # someone authored this (unity CHANGELOG, hand-written)
fi
echo "notes mode: $NOTES_MODE (${BODY_LEN}b, first heading: ${FIRST_HEADING:-none})"

if [ "$NOTES_MODE" != keep ]; then
  # PREV_TAG is empty on a repo's very first release — log the whole history then.
  RANGE=${PREV_TAG:+$PREV_TAG..}$NEW_TAG
  git -C "$WORK/repo" log --no-merges --format='%h %s' "$RANGE"
fi
```

Why classify rather than just check length: the demo/mcp/leia workflows now set
`generate_release_notes: true`, so CI fills the body with GitHub's
`## What's Changed` PR-title list *before* this phase runs. A plain length guard
would read that as "notes already present" and this phase would never fire
again. GitHub always leads auto-notes with that heading, and neither unity's
CHANGELOG extract nor a hand-written body does — which is what makes the
first-heading test reliable.

The general rule the four cases encode: **`keep` means a human (or a CHANGELOG)
wrote prose here.** Machine-generated boilerplate — GitHub's PR list, a CI
provenance line — is never `keep`; it is context to preserve *below* curated
notes. When you meet a new CI stub that trips `keep`, add a case rather than
skipping the phase.

- `fresh`  → write the curated body.
- `prepend` → write curated sections, then append the existing auto-notes
  underneath. **Keep them**: the PR list is a genuinely useful "everything that
  changed" appendix below a curated summary, and it costs nothing.
- `keep`   → **never clobber a body someone else authored.** Skip the phase.

### Step 3.6.2: Author the notes  (skip if `NOTES_MODE=keep`)

Read the commit range and write it up. Mirror the runtime's `/release` format so
one parser reads every repo in the org:

```markdown
## Highlights
<Only when something user-visible landed. One short paragraph or 2–4 bullets,
written as what a user can now do — not as commit subjects.>

## Features
- <feature, with (#NN)>

## Fixes
- <fix, with (#NN)>
```

**Omit `## Highlights` entirely when the range is only fixes, chores, CI, or
dependency bumps.** This is the rule that matters most: the news detector treats
Highlights bullets as *claims of new capability*, so a Highlights section
containing "bumped deps" or "fixed a modal" actively poisons the feed — it turns
a candidate that should be auto-skippable into one a human has to read and
reject. A release with only `## Fixes` is a perfectly good release note, and the
pipeline correctly ignores it. Do not manufacture a highlight to fill the
heading.

Write to a file and attach — never inline a heredoc into `--notes`, since bodies
contain backticks and `$`:
```bash
# author the curated sections into "$WORK/notes.md" first, then:
if [ "$NOTES_MODE" = prepend ]; then
  printf '\n---\n\n' >> "$WORK/notes.md"
  cat "$WORK/body.md" >> "$WORK/notes.md"     # keep CI's ## What's Changed below
fi
gh release edit "$NEW_TAG" -R "$REL_REPO" --notes-file "$WORK/notes.md"
gh release view "$NEW_TAG" -R "$REL_REPO" --json body -q '.body' | head -20
```

---

## PHASE 4: WATCH THE DISPATCHED versions-bump RUN

**Skip this phase entirely when `FIELD` is empty** (e.g. `unity`, which has no
`versions.json` entry and dispatches no bump) — go straight to Phase 6:
```bash
[ -z "$FIELD" ] && { echo "No versions.json field for $COMPONENT — no bump to watch; skipping to report."; SKIP_BUMP=1; }
```

**browser — NO BUMP IS THE CORRECT OUTCOME for an Android-only release.** Do not report
it as a failed or missing bump. `publish-browser-releases.yml` gates its dispatch on a
Windows installer actually shipping (`steps.locate.outputs.exe != ''`), because
`versions.json[browser]` means *"the version the orchestrator can install as a released
asset"*, and `setup-displayxr.bat --with browser` resolves it through `components.sh`'s
`DisplayXR-Browser-*Setup-*.exe` glob. An APK-only release cannot satisfy that
glob, so the pin deliberately stays behind — real and already live: `preview-0.1.24`
shipped Android-only and the pin correctly still named `preview-0.1.23`. **Never
hand-bump the pin to match the newest tag**; it points `--with browser` at a release
with no installer. Decide from the assets, not from the absence of a bump run:
```bash
if [ "$COMPONENT" = browser ]; then
  HAS_EXE=$(gh release view "$NEW_TAG" -R "$REL_REPO" --json assets \
              --jq '[.assets[].name|select(contains("Setup") and endswith(".exe"))]|length')
  if [ "$HAS_EXE" = 0 ]; then
    echo "Android-only release — no Windows installer, so NO versions.json bump is expected."
    echo "versions.json[browser] intentionally stays behind $NEW_TAG. Do not bump it by hand."
    SKIP_BUMP=1
  fi
fi
```
Spec: `docs/specs/runtime/versions-json-autobump.md` §"The browser pin LAGS the newest
release on purpose".

**open-conversion — dispatch the bump by hand when its release run did not.** A
`displayxr-conversion-open` tag whose `release.yml` has no `dispatch-versions-bump` job (every
tag up to v0.2.2) sends nothing, so the pin would wait forever below. Look at the tag's run
(`RUN_ID` from Phase 3) and, only when the job is absent, dispatch `versions-bump.yml` with the
same three values the job would send. The hand dispatch is a `workflow_dispatch` event, so the
run-id lookup below searches that event instead:
```bash
BUMP_EVENT=repository_dispatch
if [ "$COMPONENT" = open-conversion ] && [ -z "$SKIP_BUMP" ]; then
  HAS_DISPATCH=$(gh run view "$RUN_ID" -R "$REPO" --json jobs \
                   --jq '[.jobs[].name | select(. == "dispatch-versions-bump")] | length')
  if [ "$HAS_DISPATCH" = 0 ]; then
    echo "open-conversion $NEW_TAG: release.yml has no dispatch-versions-bump job; dispatching the bump by hand"
    gh workflow run versions-bump.yml -R DisplayXR/displayxr-runtime \
      -f field=conversion_open -f tag="$NEW_TAG" -f source_repo="$REPO"
    BUMP_EVENT=workflow_dispatch
  fi
fi
```

```bash
# Resolve the bump by its RESULT, not by "newest run": several components release
# concurrently (2026-09-18: shell, modelviewer, avatar, earthview, mediaplayer bumped within
# minutes; 2026-09-22: gauss + earthview three minutes apart) and `.[0]` then returns
# another component's run. The pin on runtime/main is the authoritative signal; the run
# id is looked up afterwards.
for i in $(seq 1 40); do
  PINNED=$(gh api repos/DisplayXR/displayxr-runtime/contents/versions.json --jq .content | base64 -d | jq -r ".${FIELD}")
  [ "$PINNED" = "$NEW_TAG" ] && break
  sleep 15
done
# Run-id lookup: grep each recent dispatch run's LOG, not its title. Every versions-bump
# run has the bare displayTitle "versions-bump" (repository_dispatch carries no
# per-field title), so a title regex matches nothing and silently falls to "newest run"
# — both release agents hit exactly that on 2026-09-22. The workflow's "Resolve inputs"
# step echoes `FIELD="<field>"` and `TAG="<tag>"`; the same step also echoes `FIELD=""`
# for the other dispatch shapes, so match BOTH exact quoted values, never a bare substring.
BUMP_RUN=""
for _id in $(gh run list -R DisplayXR/displayxr-runtime --workflow=versions-bump.yml \
               --event="${BUMP_EVENT:-repository_dispatch}" --limit=12 --json databaseId --jq '.[].databaseId'); do
  _log=$(gh run view "$_id" -R DisplayXR/displayxr-runtime --log 2>/dev/null)
  if grep -q -F "FIELD=\"${FIELD}\"" <<<"$_log" && grep -q -F "TAG=\"${NEW_TAG}\"" <<<"$_log"; then
    BUMP_RUN="$_id"; break
  fi
done
# A run still in progress has no log yet: if nothing matched, wait and retry once, then
# fall back to the bump COMMIT on runtime/main (`chore(versions): bump <field> → <tag>`)
# as the evidence and say "run id unresolved" in the report — never `.[0]`.
[ -n "$BUMP_RUN" ] || { sleep 30; for _id in $(gh run list -R DisplayXR/displayxr-runtime --workflow=versions-bump.yml --event="${BUMP_EVENT:-repository_dispatch}" --limit=12 --json databaseId --jq '.[].databaseId'); do _log=$(gh run view "$_id" -R DisplayXR/displayxr-runtime --log 2>/dev/null); if grep -q -F "FIELD=\"${FIELD}\"" <<<"$_log" && grep -q -F "TAG=\"${NEW_TAG}\"" <<<"$_log"; then BUMP_RUN="$_id"; break; fi; done; }
[ -n "$BUMP_RUN" ] || echo "bump run id unresolved for ${FIELD}=${NEW_TAG} — cite the bump commit on runtime/main instead"
BUMP_CONC="unresolved"
[ -n "$BUMP_RUN" ] && while :; do
  S=$(gh run view "$BUMP_RUN" -R DisplayXR/displayxr-runtime --json status,conclusion \
        --jq '.status + "/" + (.conclusion // "?")')
  echo "  bump: $S"
  [[ "$S" == completed* ]] && { BUMP_CONC="${S#completed/}"; break; }
  sleep 15
done
```

`success` for `leia-plugin` is ambiguous (ABI gate may have passed-and-bumped
OR failed-and-skipped — both exit 0). Disambiguate in Step 5.1. `failure`
means the bot push failed (bypass misconfig or push race) — recommend a
manual `workflow_dispatch` on `versions-bump.yml` with `field=$FIELD tag=$NEW_TAG`.

---

## PHASE 5: VERIFY SYNC

### Step 5.1: Confirm runtime/main has the new pin
```bash
PINNED=$(gh api repos/DisplayXR/displayxr-runtime/contents/versions.json \
           --jq '.content' | base64 -d | jq -r ".${FIELD}")
if [ "$PINNED" = "$NEW_TAG" ]; then
  echo "✓ versions.json[$FIELD] = $NEW_TAG on runtime/main"
elif [ "$FIELD" = "leia_plugin" ]; then
  ISSUE=$(gh issue list --repo DisplayXR/displayxr-leia-plugin \
            --state open --label abi-mismatch --search "$NEW_TAG" \
            --json number,url --jq '.[0]')
  echo "ABI gate skipped the bump. Tracking issue: $ISSUE"
elif [ "$COMPONENT" = browser ] && [ "${SKIP_BUMP:-0}" = 1 ]; then
  echo "versions.json[browser] = $PINNED, intentionally behind $NEW_TAG (Android-only release — see Phase 4)."
else
  echo "Bump did not land — versions.json[$FIELD] = $PINNED, expected $NEW_TAG"
fi
```

### Step 5.2: Confirm installer mirror landed (uncached Contents API)
```bash
diff <(gh api repos/DisplayXR/displayxr-runtime/contents/versions.json   --jq '.content' | base64 -d) \
     <(gh api repos/DisplayXR/displayxr-installer/contents/versions.json --jq '.content' | base64 -d) \
  && echo "✓ installer mirror matches runtime" \
  || echo "✗ installer mirror drifted — check the Mirror step in run $BUMP_RUN"
```

### Step 5.3: Capture SHAs + clean up the temp clone
```bash
RT_BUMP_SHA=$(gh api repos/DisplayXR/displayxr-runtime/commits/main --jq '.sha[0:8]')
IN_MIRROR_SHA=$(gh api repos/DisplayXR/displayxr-installer/commits/main --jq '.sha[0:8]')
rm -rf "$WORK"
```

---

## PHASE 6: REPORT

**browser — the report must state the update-feed status.** "Published successfully" is
false-in-effect for the browser if the feed did not move: the GitHub release exists and
no existing install will ever be offered it. The publish lane now moves and live-checks
the feed itself (browser-pvt#229), but include the per-platform feed lines from the
"Browser is special" check above anyway, and if any is stale say so in the summary rather
than in a footnote.

```
Release $NEW_TAG published successfully!

Component:   $COMPONENT  ($REPO)
CI:          run $RUN_ID — $CI_CONC
Release:     https://github.com/$REL_REPO/releases/tag/$NEW_TAG
Notes:       [written → "curated notes written (Highlights + N features / M fixes)"]
             [no-highlights → "notes written — Fixes only, no Highlights section (nothing user-visible shipped)"]
             [kept → "left CI's own notes alone (${BODY_LEN}b already present)"]
Signing:     [signed → "installer built + signed on the signing runner (full chain incl. uninstaller, run $SIGN_RUN), re-uploaded over the CI asset"]
             [none   → "⚠ UNSIGNED — signing runner unreachable / earthview macOS .pkg; ships the unsigned CI asset"]
             [unity  → "displayxr_unity.dll signed + re-injected into the .tgz + upm branch" | "⚠ unity ships unsigned"]

[unity only — Version (in-tree, no versions.json):
  package.json version = $VER on displayxr-unity/main   (marker "Release $NEW_TAG")
  [if UNITY_MAIN_RECONCILED=yes: "⚠ tag was cut directly on displayxr-unity — main was behind; pushed a post-tag reconcile bump. Prefer cutting unity releases THROUGH this skill so the bump + CHANGELOG land in the release marker."]
  website: org-changed dispatched → /platform-support regenerates the version]

Auto-bump:
  versions.json[$FIELD] = $NEW_TAG   via $RT_BUMP_SHA on displayxr-runtime/main
  versions.json mirror              via $IN_MIRROR_SHA on displayxr-installer/main
  [OR for leia ABI miss: "ABI gate skipped the bump — runtime expects a
   different plugin ABI than this leia tag reports. Tracking issue: $ISSUE.
   Rebuild leia against the current runtime headers, tag again; the next
   dispatch clears the path."]

Commits since $PREV_TAG: N
  [first 5 commit oneliners]
```

STOP.

---

## Notes

- **Why a temp clone, not the cwd:** the runtime hub doesn't keep sibling
  checkouts, and the agent is launched in the runtime repo. Cloning fresh
  is the cleanest way to tag a sibling without polluting the hub or
  assuming a particular local layout. The clone is ~seconds for these
  repos and discarded in Step 5.3.
- **publish-bot prereq:** the `displayxr-publish-bot` GitHub App must be
  installed on `displayxr-runtime` + `displayxr-installer` (Contents:write).
  Confirmed for all repos as of 2026-05-29.
- **Private-source / public-release split (shell, browser):** `REPO` is where the
  tag goes and whose CI is watched; `REL_REPO` is where the release object and its
  assets live. Every `gh release` call must use `$REL_REPO`. The browser row was
  added 2026-09 when `displayxr-browser` split into `displayxr-browser-pvt` (source)
  + `displayxr-browser` (releases, name kept); before that the browser released
  through its own `release.sh` and was documented as NOT using this skill.
- **New sibling repo joining the family?** Add a row to the component→config
  map above, add a `versions.json` field on runtime, add the
  `DispatchVersionsBump` step to the new repo's CI per
  `docs/specs/runtime/versions-json-autobump.md` §"Sibling-side snippets".
- **In-tree version = the marker must bump it.** Most components' version lives
  in `versions.json` (dispatch-bumped) or is derived from the tag at build time,
  so an *empty* release marker is correct. But a component whose version of
  record is a committed file — unity's `package.json` `version`, unreal's
  `.uplugin` `VersionName` — must have that file **bumped in the release
  marker**, or the website's org-sync generator (which reads those files on
  `main`) shows the previous version even though the release asset is current.
  The unity path does this (Phase 2 bump + Phase-3.5 reconcile + website
  dispatch); replicate the pattern for any future in-tree-versioned component.
  (Unreal is released by its own on-Windows `/release`, not this skill — but the
  same bump-on-release rule applies there. Website generator source of truth:
  `displayxr-website/scripts/sync-org.mjs` + `docs/org-sync.md`.)
- Tags are sticky. Deleting a tag also deletes its GH Release. Prefer
  fixing forward with a patch release.
- **Release notes feed the website's news feed — that's why PHASE 3.6 exists.**
  `/sync-website news` parses release bodies for a `## Highlights` / `## Features`
  section to decide what reaches the homepage "What's New" ticker. Before 3.6,
  every component released through this skill shipped an empty body (verified
  2026-08-08 across all 5 demos + mcp + leia-plugin), so the news pass had to
  read raw commits to triage anything. Two consequences worth keeping in mind:
  (1) the heading names are a **contract** with
  `displayxr-website/scripts/sync-org.mjs` — don't invent new ones; (2) a
  `## Highlights` section is read as a claim of new capability, so leaving it
  out of a fixes-only release is the *correct* behavior, not laziness.
