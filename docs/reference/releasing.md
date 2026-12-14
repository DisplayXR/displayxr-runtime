# Releasing

Moved here from `CLAUDE.md`, which keeps only the rules every session needs and points here for the rest.

This repo IS the public runtime (no private→public mirror). A release is a `vX.Y.Z` tag → parallel Windows + macOS CI → GitHub Release with both installers (`DisplayXRSetup-*.exe`, `DisplayXR-Installer-*.pkg`) attached. (Test apps aren't packaged — CI compiles them as a check on `test_apps/` changes only, no artifacts.)

```
/release v1.2.1   # explicit            /release patch
/release minor                          /release major
```
`/release` pushes an **empty "Release vX.Y.Z" marker commit** to `main` and tags it (so the graph shows an obvious release boundary; every build derives its version from `git describe` via `cmake/DisplayXRVersion.cmake` (#1790: exactly the tag on a tag build, last release + `-<n>-g<sha>` after it, on every platform) — the marker carries no version content, so PR #353's drift vector stays dead; the marker's main-push CI short-circuits via the empty-diff → docs_only rule in `DetectChanges`), watches both CI workflows, writes curated notes, then waits for `BumpVersionsJsonOnTag` (ABI gate + `versions.json` bump + mirror to `displayxr-installer`). `/dxr-release` and `/installer-release` push the same marker commit to their target repos. macOS `.pkg` is a soft requirement (warns, doesn't block). Auto-bump regex is strict (`^v[0-9]+\.[0-9]+\.[0-9]+$`) so non-canonical tags are skipped. See `.claude/skills/release/SKILL.md`.

**Sibling release flows (NOT `/release` in this repo):**

| Component | Repo | How |
|---|---|---|
| Shell | `displayxr-shell-pvt` → `displayxr-shell-releases` | `/dxr-release` or `git tag` → `publish-shell-releases.yml` builds + cross-publishes + dispatches `versions-bump`. Auth via `displayxr-publish-bot` GitHub App (`.secrets/displayxr-publish-bot.pem` backup; see `.secrets/NOTE.md`). |
| Leia SR plug-in | `displayxr-leia-plugin` | `/dxr-release` → builds DLL + installer + dispatches `versions-bump` with ABI gate (ADR-020). |
| MCP framework | `displayxr-mcp` | `/dxr-release` → matrix build + dual-platform installers (`DisplayXRMCPSetup-*.exe` NSIS + `DisplayXRMCP-*.pkg` productbuild) + dispatches `versions-bump`. |
| Extension headers | `displayxr-extensions` | Auto-syncs from `src/external/openxr_includes/` on every push to main. No tag. Its `README.md` + `extensions.json` are **generated** from the headers joined to `docs/specs/extensions/index.json` (see below). |
| Standalone demos | `displayxr-demo-*` | `/dxr-release` → builds installer + dispatches `versions-bump`. |
| Meta-installer bundle | `displayxr-installer` | `/installer-release` or `workflow_dispatch` (NOT auto-fired). Chains every component installer. |

`/dxr-release` handles every sibling repo; `/installer-release` handles the bundle. Neither applies to this repo (use `/release` here).

**Release skills are hub-homed and symlinked — one source of truth, globally invocable.** `dxr-release` + `installer-release` live git-tracked **only** in this repo at `.claude/skills/` (alongside `/release`). They are NOT copied into the sibling repos. Both are *parameterized*, not cwd-detecting, so they're driven from this runtime hub:
- `/dxr-release <component> <version>` — e.g. `/dxr-release mcp v0.3.4`. Resolves component → repo, clones it to a temp dir, tags, watches CI + the dispatched `versions-bump.yml`, reports. Components: `shell`, `leia-plugin`, `mcp`, `gauss`.
- `/installer-release <version>` — fires `publish-bundle.yml` via `gh workflow run` against `displayxr-installer`; no local checkout needed.
- `/sync-website [--dry-run] [focus]` — **editorial** sync pass for `displayxr-website`. Mechanical facts (versions, demo cards, repo list, extension names) auto-sync via the website's `sync-org.yml` (direct-commit to its `main`); this skill handles the class-B *narrative* — surfaces new ADRs / repos / extensions / closed milestones and authors the matching roadmap/architecture/ecosystem prose into the site's hand-written TSX, opening a PR. Design: `displayxr-website/docs/org-sync.md`.

To make them invocable from *any* directory (not just a runtime checkout), `scripts/link-dxr-skills.sh` symlinks `.claude/skills/{dxr-release,installer-release,sync-website}` into `~/.claude/skills/`. **`setup-displayxr.{sh,bat}` runs this automatically**, so a fresh dev box gets it for free; on an existing box, run `./scripts/link-dxr-skills.sh` once (`--check` to inspect, `--unlink` to undo). The symlink means the bytes stay git-tracked here while being reachable globally — edit the canonical copy in this repo, never the symlink target. Windows: the `.bat` orchestrator uses `mklink /D` (needs the elevated terminal it already requires, or Developer Mode).

## versions.json — single source of truth
`versions.json` at the repo root is the canonical pin matrix consumed by `scripts/setup-displayxr.{sh,bat}` and mirrored byte-for-byte by `displayxr-installer`. Membership means **"the desktop orchestrator can install it as a released asset, OR a platform bundle pins it"** — so `displayxr-browser` is in it (Windows NSIS installer, own `HKLM` marker) while the Unity and Unreal plug-ins are deliberately out (a UPM `.tgz` / plugin folder is not installable that way; the website unions their versions in from GitHub instead). The second clause exists for two fields today. `camera_app` (DXR Camera, `DisplayXR/displayxr-camera`) is Android-only: one APK, in the Android tablet bundle and the Android installer app by default, with no desktop installer. And **`cnsdk_services` is Android-only, comes from the private vendor repo `LeiaInc/CNSDK`, and `setup-displayxr.{sh,bat}` never fetches it** — it pins the pair of CNSDK Android service APKs (`device-service-release-*.apk`, `headTracking-service-release-*.apk`) for the CI-assembled Android tablet bundle, downloaded with the existing `LEIALOFT_GITHUB_TOKEN`. It pins the **tag** (`v0.10.68`), not the CNSDK build string (`0.10.68+192.4e2202b`); the consuming workflow derives the build string from the downloaded artifact's filename + its `com.leia.cnsdk.FULL_VERSION` manifest meta-data, deliberately, so the full version is never hand-typed. **It must equal `CNSDK_TAG` in `.github/workflows/build-android.yml`** (same repo, same release, different assets — the runtime's own leia APK variant takes `cnsdk-android-*.zip` from it), which in turn must match the CNSDK the pinned `leia_plugin` was built against. The `browser` field carries **one** carve-out: it is **opt-in** (`--with browser`), never default, because it is a separate ~200 MB browser a user asks for by name (moving it into the default install is out of scope — browser-pvt#120 D4). Its tags used to be the second carve-out — `preview-X.Y.Z`, hence `versions-bump.yml` validating tag shape **per field** — but browser-pvt#120 retires that channel: the browser ships `vX.Y.Z` from **v1.0.0**, and the per-field `browser)` case now accepts **both** shapes so `preview-*` history and any in-flight preview release keep bumping. Nothing ever read the prefix (the pin goes to `gh release download` verbatim; the feed's only consumer compares the Chromium build and ignores the channel). **A component with no release has no field**: `ultraleap` (`displayxr-ultraleap`) and `tracking_open` (`displayxr-tracking-open`) are wired everywhere else (opt-in `--with ultraleap` / `--with open-tracking`, `versions-bump` gates on the input ABI / on both the viewer-tracking and input ABIs, schema-2 catalog items, `downstream-pins.json` `layout` tracks) but absent from `versions.json` (`leia_conversion` was too, until its first release added it), because a pin naming a tag that does not exist breaks `setup-displayxr` and `displayxr-installer`'s coverage check; the first release's dispatch **adds** the field (`scripts/apply_versions_bump.py`, `FIRST_RELEASE_FIELDS`). A field's existence does *not* enroll it in `DisplayXRBundle-*.exe` — `build-bundle.{sh,bat}` reads five pins by name. **Auto-bumped on every component release** (the dispatch flow above updates the matching field on `main` and mirrors to `displayxr-installer/main` within ~30 s via the publish bot). Two safety nets:
- **ABI gate** (`scripts/check_plugin_abi.py`) — on any `leia_plugin` bump and every runtime self-bump; if the plug-in's reported ABI ≠ runtime's `XRT_PLUGIN_API_VERSION_CURRENT`, the bump is skipped and a tracking issue auto-opens on `displayxr-leia-plugin`.
- **Drift guard** in `displayxr-installer`'s `publish-bundle.yml` — `assert-versions-in-sync` diffs the mirror against `runtime/main` before any bundle build.

Full spec: `docs/specs/runtime/versions-json-autobump.md`.

## Downstream pins — the other direction
`versions.json` records what siblings released; **`downstream-pins.json`** records where
they pin *the runtime* in their own sources (`DXR_RUNTIME_GIT_TAG` / `RUNTIME_REF`).
On a `v*` tag, `runtime-pin-bump.yml` opens repin **PRs** (never direct commits — a source
pin changes what compiles, so downstream CI must gate it). Bumps are **gated, not
tag-chasing**, and each track's gate is data (`bump_when` in the manifest): `abi` repins only
when `XRT_PLUGIN_API_VERSION_CURRENT` changed; `features` repins when a DP feature macro
(`XRT_*_HAS_*`), a vtable slot, or the ABI changed in the track's headers (leia's Linux and Android tracks,
Vulkan headers only); `layout` repins when any byte changed in the include closure of the
track's `layout_headers` (the Ultraleap provider, which shares raw `struct xrt_device` with
the runtime, ADR-063: a new field moves no macro, slot or ABI major); `manual` is never touched. A release that trips neither is skipped,
because a vendor's `installer/CMakeLists.txt` derives `MIN_RUNTIME_VERSION` from the pin, so
chasing patches would make its installer reject a runtime it works fine against. The ABI gate
alone is blind to ADR-020's append-only slot + macro, which ships at an unchanged ABI: ABI has
been 5 since v2.16.0, yet leia-plugin#264's `XRT_DP_VK_HAS_TRANSPARENCY_ACTIVE` code compiled
out at the old Linux pin until it was repinned by hand. Dry-run any pair of tags with
`scripts/downstream_pin_bump.py verdict --from vA --to vB --repo R --track T`. `pin-rot-canary.yml` weekly-checks
each pinned third-party SDK still resolves **and still unpacks `Include/`+`Lib/`** — a URL
check alone passes a pin that cannot build.

A third block, **`consumer_floors`**, covers what neither pin does: the oldest runtime a
*shipped* consumer still works on. The browser and the engine plug-ins never compile against
the runtime — they meet it over the wire — so their real coupling is the extension
`SPEC_VERSION`s they were built for. `drift_audit.py::check_consumer_floors` re-derives that
weekly (binary-searching release tags for the first one shipping each required spec) and
compares it against whatever minimum the consumer advertises. **Record where to look, never
the numbers** — they are read live from the consumer's headers, which is why this can't rot
the way `displayxr-browser`'s hand-typed `MIN_RUNTIME_VERSION` did (it claimed 2.2.3 while
needing v2.8.0). Spec: `docs/specs/runtime/downstream-pin-bump.md`.

## Release code-signing
CI builds are **unsigned** (contributors need no signing access). Signed
releases are produced by a **signing provider** — a repo named by the
`DXR_SIGN_REPO` **local env var** (this public repo hardcodes no provider path;
`export DXR_SIGN_REPO=<owner/repo>` on the release machine) that owns the EV cert
on a self-hosted runner and exposes `build-signed-release.yml` (build+sign a component) and
`sign-artifact` (sign a folder). The `/release`, `/dxr-release`, and
`/installer-release` skills dispatch it, download the signed artifact, and
replace the unsigned CI asset — so they run from **any OS** (no local Windows,
no local secret). Signing never gates publishing: if the provider is unreachable
the release ships unsigned; swap providers by setting `DXR_SIGN_REPO`. Full
spec: `docs/specs/runtime/release-signing.md`.
