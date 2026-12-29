---
name: installer-release
description: Cut a DisplayXR meta-installer bundle release. Installer doesn't release on tag push — it's workflow_dispatch-only on publish-bundle.yml. Skill confirms versions.json in-sync with runtime, fires the dispatch with the input tag, watches the build + GH Release land, and reports. Use when bundle is launch-ready, not on every component release.
---

<!-- Never put a dollar sign directly before a digit in this file, not even in
     a shell or awk snippet: Claude Code replaces positional placeholders (dollar
     + digit) with the skill's arguments before the model reads the file, so a
     helper's first-argument reference arrives as the version string. Write ${1}
     in shell and $(2) in awk. -->

# installer-release — meta-installer bundle release

## When to run this

When you decide the **whole stack** is launch-ready and you want
users to install the latest combination. The meta-installer is NOT
auto-cut on component releases (that would re-publish untested
bundles every few days). It's a deliberate "users should upgrade
now" event.

Preconditions you should be confident about before running:
- `displayxr-runtime/versions.json` is at the matrix you want users
  to install. The auto-bump flow keeps this current automatically;
  no manual edit needed.
- The matrix has been tested end-to-end somewhere (your dev box, a
  staging machine, etc.). The bundle build itself doesn't run
  hardware tests.

## Syntax

```
/installer-release vX.Y.Z          # explicit bundle tag
/installer-release patch           # auto-bump from latest bundle tag
/installer-release minor
/installer-release major
/installer-release vX.Y.Z --prerelease   # mark as prerelease
```

Bundle tag is independent of component tags. Common pattern: bundle
`vN.N.N` where N tracks marketing milestones (e.g. `v1.0.0` =
launch, `v1.1.0` = first post-launch feature drop).

## Runs from the runtime hub — no local installer checkout needed

This skill lives in `displayxr-runtime/.claude/skills/` (symlinked into
`~/.claude/skills/` via `scripts/link-dxr-skills.sh`), so it's invocable
from anywhere. The entire flow is `gh workflow run` + `gh api` + `gh run
view` against `DisplayXR/displayxr-installer` — there is NO step that
needs a local installer checkout. Run it from the runtime hub (or any
directory); the target repo is always addressed explicitly via `-R`.

## CRITICAL: Launch Subagent

Use the Agent tool with `subagent_type="general-purpose"` and `model="opus"`.

**Model: pass `model="opus"` on that Agent call.** The Agent tool otherwise inherits the hub session's model, and when the hub runs on Fable 5 every release subagent runs on Fable too — a ~1 h `gh run watch` loop at Fable rates for work that is mechanical. Opus is the right tier for this workflow (David, 2026-09-18).

### Subagent prompt template
```
Run the installer-release skill at ~/.claude/skills/installer-release/SKILL.md
(canonical: displayxr-runtime/.claude/skills/installer-release/SKILL.md).
Bundle tag: [TAG]
Prerelease flag: [true|false]
Operate entirely via gh against DisplayXR/displayxr-installer — NO local
checkout needed.
Report the final state in the format defined in PHASE 5.
```

---

## PHASE 1: PRE-FLIGHT

### Step 1.1: Resolve version-spec
Get the latest bundle tag from the remote (no local checkout):
```bash
case "$ARG" in
  v[0-9]*.[0-9]*.[0-9]*)  TAG="$ARG" ;;
  # [.] not \\. — the escaped form only survives single quotes; re-quote it once and jq
  # rejects "\." as an invalid escape, silently yielding an empty LATEST.
  patch|minor|major)      LATEST=$(gh api repos/DisplayXR/displayxr-installer/tags \
                                     --jq '[.[].name | select(test("^v[0-9]+[.][0-9]+[.][0-9]+$"))] | .[0]')
                          TAG=$(bump "$LATEST" "$ARG") ;;   # patch/minor/major bump of $LATEST
  *)                      echo "Bad version spec"; exit 1 ;;
esac
```

### Step 1.2: Confirm versions.json is in sync with runtime
This is the SAME assertion `publish-bundle.yml`'s
`assert-versions-in-sync` job runs. Catching drift locally before
firing the dispatch saves a 10-minute CI cycle if there's a
problem.
```bash
diff <(gh api repos/DisplayXR/displayxr-runtime/contents/versions.json   --jq '.content' | base64 -d) \
     <(gh api repos/DisplayXR/displayxr-installer/contents/versions.json --jq '.content' | base64 -d) \
  || { echo "versions.json drift detected. Investigate before tagging the bundle."; exit 1; }
```
If drift exists: the auto-mirror failed somewhere. Re-fire
`displayxr-runtime/.github/workflows/versions-bump.yml` (manual
`workflow_dispatch` with `field=runtime tag=<current runtime>`) and
re-run this skill.

### Step 1.3: Show the bundle composition the user is about to ship
```bash
echo "Bundle $TAG will pin:"
gh api repos/DisplayXR/displayxr-installer/contents/versions.json --jq '.content' \
  | base64 -d | jq -r 'to_entries | .[] | select(.key != "$schema") | "  \(.key): \(.value)"'
```
This is the moment to confirm the matrix is what you want. If a
component pin is stale (e.g. you wanted shell v1.4.1 but the auto-
bump only landed v1.4.0), CANCEL here — wait for the desired
component release first, then re-run.

---

## PHASE 2: MARKER COMMIT + FIRE THE DISPATCH

### Step 2.0: Push the empty release-marker commit
Same pattern as every other DisplayXR repo's release flow (`/release`,
`/dxr-release`, Unity/Unreal plugins): an **empty** "Release vX.Y.Z"
commit on `main` so the history shows an obvious release boundary.
Because the dispatch below runs `--ref main`, the workflow's
`GITHUB_SHA` — and therefore the tag `softprops/action-gh-release`
creates — lands on this marker commit.

```bash
WORK=$(mktemp -d)
gh repo clone DisplayXR/displayxr-installer "$WORK/repo" -- --quiet --depth 30
cd "$WORK/repo"
git commit --allow-empty -m "Release $TAG"
# Retry once if a versions.json mirror commit raced us (empty commit rebases trivially).
git push origin HEAD:main || (git pull --rebase origin main && git push origin HEAD:main)
cd - && rm -rf "$WORK"
```

The marker changes no files, so the pre-checked `versions.json` sync
assertion (Step 1.2 / `assert-versions-in-sync`) is unaffected.

### Step 2.1: Fire the dispatch
`publish-bundle.yml` is `workflow_dispatch`-only. Fire it via the gh
CLI with the tag input.

```bash
gh workflow run publish-bundle.yml \
  -R DisplayXR/displayxr-installer \
  --ref main \
  -f tag="$TAG" \
  -f prerelease=true
```

**Always dispatch with `prerelease=true`, also for a normal release.** CI cannot sign the
Windows `.exe`, so what it publishes is unsigned until Phase 4.5 replaces it. As a prerelease
it is not Latest: the website, dl.displayxr.org (which copies whatever is Latest every 10
minutes) and the update checks keep serving the previous bundle meanwhile. Phase 4.7 makes it
Latest. (v2.9.66 was Latest from the start, and GitHub and the mirror served the unsigned
`.exe` for about 20 minutes.)

The workflow creates the actual tag itself during the release step
(`softprops/action-gh-release@v2` with `tag_name: ${{ inputs.tag }}`),
so no `git tag && git push` needed beforehand — only the Step 2.0
marker push.

---

## PHASE 3: WATCH THE BUILD

Four jobs in parallel: `assert-versions-in-sync` (the drift guard
we already pre-checked locally), `build-linux`, `build-macos`,
`build-windows`. Then a fifth `release` job that downloads the
artifacts and publishes. (`build-linux` was added after this skill
was first written; v2.2.7 ran five jobs, not four.)

```bash
# Find the workflow_dispatch run we just fired
sleep 8
RUN_ID=$(gh run list -R DisplayXR/displayxr-installer \
          --workflow=publish-bundle.yml --event=workflow_dispatch \
          --limit=1 --json databaseId --jq '.[0].databaseId')

# Poll to completion (~15-25min)
while :; do
  S=$(gh run view "$RUN_ID" -R DisplayXR/displayxr-installer \
        --json status,conclusion --jq '.status + "/" + (.conclusion // "?")')
  echo "  bundle: $S"
  [[ "$S" == completed* ]] && break
  sleep 30
done
```

### Step 3.x: Branch on per-job outcome
- All five green → Phase 4
- `assert-versions-in-sync` fails → STOP. Drift detected post-pre-check
  (race: someone else pushed to runtime/main between our 1.3 check and
  the CI run). User decides whether to re-run.
- `build-linux` only fails → the `.tar.gz` is missing; re-run that job. The
  release exists (the other build path created it). Flag.
- `build-macos` only fails → release was already created by the
  build-windows path's `softprops/action-gh-release@v2`. Re-run macOS
  manually to attach the `.pkg`. Flag.
- `build-windows` only fails → mirror situation. Re-run Windows.
- Both build jobs fail → no release. Investigate logs.

---

## PHASE 4: VERIFY THE RELEASE

```bash
gh release view "$TAG" -R DisplayXR/displayxr-installer \
  --json tagName,name,assets,isPrerelease
```

Confirm:
- Tag matches `$TAG`
- Assets contain `DisplayXRBundle-*.pkg` (macOS, non-zero size)
- Assets contain `DisplayXRBundle-*.exe` (Windows, non-zero size)
- Assets contain `DisplayXRBundle-*-linux-amd64.tar.gz` (non-zero size)
- Assets contain `SHA256SUMS` (written by CI since DisplayXR/displayxr-installer#89; its `.exe`
  line is for the unsigned exe until Step 4.5.3 refreshes it — an older release has none,
  and Step 4.5.3 generates it)
- `isPrerelease` is true at this point, for every release (the gh field is `isPrerelease`, NOT
  `prerelease` — the latter is rejected as an invalid field and the whole query fails)

---

## PHASE 4.5: CODE-SIGN THE BUNDLE .EXE (capability-gated)

The bundle wraps **already-signed** component installers (each signed at its
own release), so it only needs its own outer `.exe` signed — a post-hoc
**single-file** sign, no inner-binary handling and no rebuild. (signtool on a
finished NSIS `.exe` is safe/ordinary; only *rcedit* corrupts NSIS.) So unlike
components (which rebuild on the runner), the bundle uses the provider's
folder-sign workflow **`sign-artifact`** — the same primitive `sign-hook.sh`
wraps, dispatched inline here so it needs **no local hook file and no Windows
host** (runs from the Mac). Full contract + how to swap providers:
`docs/specs/runtime/release-signing.md`.

### Step 4.5.1: Resolve capability (OS-agnostic)
```bash
SIGN_REPO="${DXR_SIGN_REPO}"   # local env only; the public repo names no provider
if [ -n "$SIGN_REPO" ] && gh workflow view sign-artifact -R "$SIGN_REPO" >/dev/null 2>&1; then
  SIGNED=yes
else
  echo "⚠  BUNDLE UNSIGNED — DXR_SIGN_REPO unset in the env, or the provider is unreachable."
  echo "   The release ships the unsigned CI bundle. Set DXR_SIGN_REPO to a repo"
  echo "   implementing 'sign-artifact', or re-run from a box with provider access."
  SIGNED=no
fi
```

### Step 4.5.2: Download → dispatch `sign-artifact` → re-upload
**Track the signing run by identity, never as "the newest run".** `sign-artifact` is
shared with every other release (the `/dxr-release` unity path, the browser's publish lane)
and serialises on one concurrency group that keeps a single *waiting* run, so a parallel
dispatch **cancels** ours while it waits, and "newest run since `$SINCE`" then resolves to
someone else's (2026-10-11 incident — `/dxr-release` Phase 3.5,
`docs/specs/runtime/release-signing.md` § Concurrency). So: track the run URL `gh workflow
run` prints (fallback: a run whose log echoes our `$SIGN_TAG`); re-dispatch **once** after
the workflow goes idle if ours was `cancelled`; and upload only a file named exactly
`DisplayXRBundle-<version>.exe` that is **our payload plus a signature** (the bundle exe
carries no version string, so the byte comparison is the identity proof).
```bash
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

# signed_is_our_payload <signed> <original> — <signed> is <original> plus an Authenticode
# signature (signing rewrites only PE-header fields in the first 1 KiB and appends).
signed_is_our_payload() {
  python3 -I -c 'import sys
s=open(sys.argv[1],"rb").read(); o=open(sys.argv[2],"rb").read()
sys.exit(0 if len(s)>len(o) and s[1024:len(o)]==o[1024:] else 1)' "${1}" "${2}"; }

if [ "$SIGNED" = yes ]; then
  D=$(mktemp -d)
  # startswith/endswith, NOT test("...\\.exe$"): that regex needs a \\ that survives only in
  # single quotes; one extra layer of double-quoting makes it \. , jq rejects it as an invalid
  # escape, and $( ) silently yields empty. (Hit for real on runtime v2.0.4.) Need a regex
  # here? Write [.] instead of \\. — it needs no escaping.
  EXE=$(gh release view "$TAG" -R DisplayXR/displayxr-installer --json assets \
         --jq '.assets[].name | select(startswith("DisplayXRBundle-") and endswith(".exe"))')
  [ -n "$EXE" ] || { echo "No DisplayXRBundle-*.exe on $TAG — cannot sign"; exit 1; }
  [ "$EXE" = "DisplayXRBundle-${TAG#v}.exe" ] || { echo "REFUSING: release $TAG carries '$EXE', expected exactly DisplayXRBundle-${TAG#v}.exe — not signing"; SIGNED=no; }
fi

if [ "$SIGNED" = yes ]; then
  # PROVE the download is whole before signing it. On a slow link `gh release download`
  # can stop early and still leave a file behind; signing and re-uploading that file then
  # REPLACES a good release asset with a truncated installer. (Bundle v2.5.8, 2026-10-03:
  # 26.77 of 63.95 MB was signed and shipped, and the live .exe was broken for ~20 min.)
  ORIG=$(gh release view "$TAG" -R DisplayXR/displayxr-installer --json assets \
          --jq ".assets[] | select(.name==\"$EXE\") | .size")
  for i in 1 2 3 4; do
    rm -rf "$D/in"
    gh release download "$TAG" -R DisplayXR/displayxr-installer -p "$EXE" -D "$D/in" && \
      HAVE=$(stat -f%z "$D/in/$EXE" 2>/dev/null || stat -c%s "$D/in/$EXE")
    [ -n "$ORIG" ] && [ "$HAVE" = "$ORIG" ] && break
    echo "download attempt $i: got ${HAVE:-nothing}, release asset is $ORIG bytes — retrying"; HAVE=""; sleep $((i*15))
  done
  [ -n "$HAVE" ] && [ "$HAVE" = "$ORIG" ] || { echo "ERROR: could not download the whole $EXE ($HAVE vs $ORIG) — NOT signing; the release keeps its CI asset."; SIGNED=no; }
fi

if [ "$SIGNED" = yes ]; then

  # Zip the finished .exe and hand it to the provider's folder-sign workflow.
  # portable zip: git-bash on Windows has no `zip` — fall back to PowerShell.
  if command -v zip >/dev/null; then ( cd "$D/in" && zip -qr "$D/unsigned.zip" . )
  else powershell -NoProfile -Command "Compress-Archive -Path '$(cygpath -w "$D/in")\*' -DestinationPath '$(cygpath -w "$D/unsigned.zip")' -Force"; fi
  # NOTE: name this SIGN_TAG, never TMP. `TMP` is an exported env var on
  # git-bash/Windows (Go's os.TempDir() reads %TMP%), so assigning to it
  # repoints every child process's temp dir at a relative path — and the
  # `gh run download` below then dies with "error initializing temporary file:
  # open <cwd>\sign-bundle-...\gh-artifact.zip: The system cannot find the path
  # specified", silently leaving the UNSIGNED CI bundle published. Windows-only:
  # macOS/Linux Go reads TMPDIR, so this never repros on the mac box.
  SIGN_TAG="sign-bundle-$(date +%s)-$$"
  gh release create "$SIGN_TAG" -R "$SIGN_REPO" --prerelease --title "$SIGN_TAG" \
     --notes "temp bundle-signing payload (auto-deleted)" "$D/unsigned.zip"
  # Identity-tracked: printed URL, else a run whose log echoes $SIGN_TAG; a displaced
  # (cancelled) run is re-dispatched once after the workflow goes idle.
  if sign_track sign-artifact "$SIGN_TAG" -f release_tag="$SIGN_TAG"; then
    RID="$SIGN_RUN"
    # Clear the download dirs first: a stale signed.zip left in $D/out (e.g. when $D is a
    # reused scratch folder) makes unzip extract the WRONG file and the identity check refuse it.
    rm -rf "$D/out" "$D/signed"
    gh run download "$RID" -R "$SIGN_REPO" -n signed -D "$D/out"
    # portable unzip (git-bash on Windows has no `unzip`).
    if command -v unzip >/dev/null; then ( cd "$D/out" && unzip -qo signed.zip -d "$D/signed" 2>/dev/null || true )
    else powershell -NoProfile -Command "Expand-Archive -Path '$(cygpath -w "$D/out/signed.zip")' -DestinationPath '$(cygpath -w "$D/signed")' -Force"; fi
    # Never parse `ls` here: an `ls -F` alias appends a classify suffix (`*` on the .exe),
    # the suffixed path fails the upload guard, and the UNSIGNED CI bundle silently stays
    # published (bit v2.0.15 for real). Test the path / use find instead.
    SIGNED_EXE="$D/signed/$EXE"; [ -f "$SIGNED_EXE" ] || SIGNED_EXE=$(find "$D/out" -type f -name "$EXE" 2>/dev/null | head -1)
    # A signature only ADDS bytes. A "signed" file no bigger than the original means the
    # wrong or truncated input went through the signer — never upload it over the release.
    if [ -n "$SIGNED_EXE" ] && [ "$(stat -f%z "$SIGNED_EXE" 2>/dev/null || stat -c%s "$SIGNED_EXE")" -le "$ORIG" ]; then
      echo "ERROR: signed $EXE is not larger than the original ($ORIG bytes) — not uploading."; SIGNED_EXE=""
    fi
    # Identity: the returned file must be OUR payload plus a signature, not another job's file.
    if [ -n "$SIGNED_EXE" ] && ! signed_is_our_payload "$SIGNED_EXE" "$D/in/$EXE"; then
      echo "REFUSING: sign-artifact run $RID returned a $EXE that is not our payload + signature — not uploading."; SIGNED_EXE=""
    fi
    if [ -n "$SIGNED_EXE" ]; then
      # `--clobber` DELETES the CI asset first, then uploads. On a flaky link the delete
      # succeeds and the 60 MB upload dies (TLS timeout) — the release is then .exe-LESS
      # (bundle v2.3.11, 2026-09-19, twice). So: retry with backoff, PROVE by size, and
      # if it still fails put the unsigned CI copy back so users are never left with nothing.
      WANT=$(stat -f%z "$SIGNED_EXE" 2>/dev/null || stat -c%s "$SIGNED_EXE")
      for i in 1 2 3 4 5; do
        gh release upload "$TAG" "$SIGNED_EXE" --clobber -R DisplayXR/displayxr-installer && sleep 5
        GOT=$(gh release view "$TAG" -R DisplayXR/displayxr-installer --json assets \
               --jq ".assets[] | select(.name==\"$EXE\") | .size" 2>/dev/null)
        [ "$GOT" = "$WANT" ] && break; echo "upload attempt $i: on release=${GOT:-none} want=$WANT"; sleep $((i*15))
      done
      if [ "$GOT" = "$WANT" ]; then
        echo "Bundle .exe signed on the provider runner and re-uploaded (size-verified)."
      else
        echo "ERROR: signed upload failed after 5 attempts — restoring the UNSIGNED CI asset so the release is not .exe-less"
        gh release upload "$TAG" "$D/in/$EXE" --clobber -R DisplayXR/displayxr-installer || echo "ERROR: restore failed too — release has NO .exe; re-run Phase 4.5 by hand from $D"
        SIGNED=no
      fi
    else
      echo "⚠ signed .exe not returned — leaving the unsigned CI bundle."; SIGNED=no
    fi
  else
    echo "⚠ sign-artifact run ${SIGN_RUN:-<none>} ended '$SIGN_CONCL' — leaving the unsigned CI bundle."; SIGNED=no
  fi
  # Always clean up the temp signing release/tag on the provider.
  gh release delete "$SIGN_TAG" -R "$SIGN_REPO" --yes --cleanup-tag >/dev/null 2>&1 || true
fi
```

### Step 4.5.3: Refresh `SHA256SUMS` for the signed .exe (fail-soft)

`publish-bundle.yml` attaches a `SHA256SUMS` (`sha256sum` format, bare filenames, order
`.pkg`, `.exe`, `-linux-amd64.tar.gz`, `.apk`) — but CI hashed the **unsigned** exe, so
the moment Step 4.5.2 uploads the signed one over it, the `.exe` line is wrong and
`sha256sum -c SHA256SUMS` fails for every Windows downloader. Rewrite that one line from
the signed file. Runs only when the signed upload landed (`SIGNED=yes`; the restore-unsigned
path sets `SIGNED=no`, and then CI's line is still right). An older workflow published no
`SHA256SUMS` — then generate the whole file from the four release assets. **Never fails the
release:** every problem logs a `⚠ SHA256SUMS:` line and moves on; carry `SUMS` into the report.

```bash
SUMS="untouched (bundle not signed — CI's SHA256SUMS still matches the published .exe)"
if [ "$SIGNED" = yes ]; then
  R=DisplayXR/displayxr-installer; K="$D/sums"; rm -rf "$K"; mkdir -p "$K"
  NEW=$(sha256sum "$SIGNED_EXE" 2>/dev/null | cut -d' ' -f1)
  [ -n "$NEW" ] || NEW=$(shasum -a 256 "$SIGNED_EXE" | cut -d' ' -f1)   # macOS has no sha256sum
  if gh release download "$TAG" -R "$R" -p SHA256SUMS -D "$K" 2>/dev/null && [ -s "$K/SHA256SUMS" ]; then
    if awk -v f="$EXE" '$(2)==f || $(2)=="*"f {n=1} END {exit !n}' "$K/SHA256SUMS"; then
      # Replace ONLY the exe line, in place — keeps the other lines and their order.
      awk -v f="$EXE" -v h="$NEW" '$(2)==f || $(2)=="*"f {print h"  "f; next} {print}' \
        "$K/SHA256SUMS" > "$K/SHA256SUMS.new" && mv "$K/SHA256SUMS.new" "$K/SHA256SUMS"
      SUMS="refreshed .exe line → $NEW"
    else
      echo "⚠ SHA256SUMS: no line for $EXE in the release's file — appending one"
      printf '%s  %s\n' "$NEW" "$EXE" >> "$K/SHA256SUMS"; SUMS="appended .exe line → $NEW"
    fi
  else
    # Older workflow (no SHA256SUMS asset): build it from all four assets, signed exe included.
    echo "SHA256SUMS: not on $TAG — generating it from the release assets"
    rm -f "$K/SHA256SUMS"
    if gh release download "$TAG" -R "$R" -p 'DisplayXRBundle-*.pkg' -p 'DisplayXRBundle-*-linux-amd64.tar.gz' \
         -p 'DisplayXR-Installer-*.apk' -D "$K/a" && cp "$SIGNED_EXE" "$K/a/$EXE"; then
      ( cd "$K/a" && set -- DisplayXRBundle-*.pkg "$EXE" DisplayXRBundle-*-linux-amd64.tar.gz DisplayXR-Installer-*.apk
        for f in "$@"; do [ -f "$f" ] || { echo "⚠ SHA256SUMS: $f missing — skipped"; continue; }
          printf '%s  %s\n' "$( (sha256sum "$f" 2>/dev/null || shasum -a 256 "$f") | cut -d' ' -f1)" "$f"; done ) > "$K/SHA256SUMS"
      SUMS="generated ($(wc -l < "$K/SHA256SUMS" | tr -d ' ') lines; release had none)"
    else
      echo "⚠ SHA256SUMS: could not download the release assets — leaving the release without one"
    fi
  fi
  if [ -s "$K/SHA256SUMS" ]; then
    echo "--- SHA256SUMS for $TAG ---"; cat "$K/SHA256SUMS"
    if gh release upload "$TAG" "$K/SHA256SUMS" --clobber -R "$R"; then
      echo "SHA256SUMS: $SUMS — uploaded"
    else
      echo "⚠ SHA256SUMS: upload failed — the release's file is stale for $EXE; re-upload $K/SHA256SUMS by hand"
      SUMS="⚠ upload FAILED (stale for the .exe; file left at $K/SHA256SUMS)"
    fi
  else
    SUMS="⚠ not refreshed (see log above)"
  fi
fi
echo "SHA256SUMS: $SUMS"
```

Only the Windows `.exe` is covered here; the macOS `.pkg` is Phase 4.6. Carry `SIGNED`
into the report.

---

## PHASE 4.6: CHECK THE MACOS .PKG SIGNATURE (signed in CI; manual only on fallback)

`publish-bundle.yml`'s `build-macos` signs, notarizes and staples the `.pkg` itself
(org Apple secrets, hosted runner — no provider, no `DXR_SIGN_REPO`), so normally there
is nothing to do. It is **soft**: missing secrets, a component that cannot be notarized,
or a notary failure publish the **unsigned** `.pkg` with a warning. Read the outcome
from the release job's `Report the macOS bundle signature` step (or the `build-macos`
summary), or from the asset itself on a mac:

```bash
gh release download "$TAG" -R DisplayXR/displayxr-installer -p 'DisplayXRBundle-*.pkg' -D "$D/mac"
pkgutil --check-signature "$D"/mac/DisplayXRBundle-*.pkg | head -3   # "Developer ID Installer" = signed
xcrun stapler validate "$D"/mac/DisplayXRBundle-*.pkg                # ticket stapled
```

`MACSIGN` = `signed + notarized + stapled` or the `unsigned (...)` reason. If unsigned:
- **`not notarizable: <components>`** — a component's Mach-O is not Developer ID +
  hardened runtime. Not fixable here: that component's repo must sign its payload (as
  the runtime and mediaplayer demo do), release, and the bundle be re-cut. Report the list.
- **anything else** (notary outage, secrets) — re-sign in place, **after** Step 4.5.3 has
  finished (both rewrite `SHA256SUMS`; never run them concurrently):
  ```bash
  gh workflow run sign-macos-bundle.yml -R DisplayXR/displayxr-installer -f tag="$TAG"
  ```
  It size- and sha256-checks the download, signs + notarizes + staples + verifies,
  uploads with size proof (restoring the original on failure) and refreshes the `.pkg`
  line in `SHA256SUMS`. A red run before its upload step leaves the release untouched.

---

## PHASE 4.7: MAKE IT LATEST (skip when the caller asked for `--prerelease`)

Only now, with the signed `.exe` and the refreshed `SHA256SUMS` in place. A prerelease run of
`publish-bundle.yml` skips two steps, so do them here:

```bash
if [ "$PRERELEASE" != true ]; then
  R=DisplayXR/displayxr-installer
  # The published .exe must be the file SHA256SUMS names, or do not promote.
  LIVE=$(gh release view "$TAG" -R "$R" --json assets --jq ".assets[] | select(.name==\"DisplayXRBundle-${TAG#v}.exe\") | .digest" | sed 's/^sha256://')
  LISTED=$(gh release download "$TAG" -R "$R" -p SHA256SUMS -O - | awk -v f="DisplayXRBundle-${TAG#v}.exe" '$(2)==f {print $(1)}')
  if [ -n "$LIVE" ] && [ "$LIVE" = "$LISTED" ]; then
    gh release edit "$TAG" -R "$R" --prerelease=false --latest
    gh workflow run android-bundle-latest.yml -R "$R" --ref main -f tag="$TAG"
    gh api repos/DisplayXR/displayxr-website/dispatches -f event_type=org-changed \
      -F "client_payload[field]=installer" -F "client_payload[tag]=$TAG" -F "client_payload[source_repo]=$R"
    gh api "repos/$R/releases/latest" --jq .tag_name      # must print $TAG
  else
    echo "NOT promoted: the .exe ($LIVE) and SHA256SUMS ($LISTED) differ. $TAG stays a prerelease."
  fi
fi
```

If signing failed (`SIGNED=no`), the release may still be promoted, because signing never blocks
a release. But ask the person who asked for the bundle first, and say so in the report.

---

## PHASE 5: REPORT

```
Bundle $TAG published successfully!

Bundle composition:
  runtime:     vX.Y.Z
  shell:       vX.Y.Z
  leia_plugin: vX.Y.Z
  mcp_tools:   vX.Y.Z
  gauss_demo:  vX.Y.Z

Build:      CI run #RUN_ID  ← all 4 jobs green
Release:    https://github.com/DisplayXR/displayxr-installer/releases/tag/$TAG
Assets:     DisplayXRBundle-X.Y.Z.pkg (~N MB)
            DisplayXRBundle-X.Y.Z.exe (~N MB)
            DisplayXRBundle-X.Y.Z-linux-amd64.tar.gz (~N MB)
            SHA256SUMS
Prerelease: true/false
Checksums:  $SUMS
Signing:    [signed → "bundle .exe signed on the provider runner (run $RID) and re-uploaded"] | [none → "⚠ bundle UNSIGNED — provider unreachable; set DXR_SIGN_REPO or ship unsigned"]  
            macOS .pkg: $MACSIGN

Source of truth verification:
  installer/versions.json == runtime/versions.json    ✓
  (assert-versions-in-sync job confirmed in CI)

Next: notify users. Update marketing pages, post to whatever channel
your release announcements live in. The dev orchestrator
(scripts/setup-displayxr.{sh,bat}) already serves this same matrix
to existing dev boxes — bundle users and dev users converge on the
same set of pins.
```

STOP.

---

## Notes

- Bundle releases are deliberate, not automatic. The auto-bump flow
  (versions.json across runtime + installer) is continuous; the
  bundle release is the punctuation that says "users go install
  this now."
- Bundle `.exe` signing is a **post-hoc skill step** (Phase 4.5, with the
  release kept a prerelease until Phase 4.7), not a CI step — the signing key can't live on GitHub-hosted CI, and the provider
  runner isn't reachable from `displayxr-installer`'s CI. The skill dispatches
  the provider's `sign-artifact` workflow on the repo named by the
  `DXR_SIGN_REPO` **local env var** (this public repo hardcodes no provider path)
  to sign the finished `.exe`, then re-uploads —
  OS-agnostic, no local hook file. The wrapped component installers are already
  signed at their own releases, so no inner-binary handling is needed. Unset env
  → the release ships unsigned (gate fails, flagged in the report);
  swap providers by pointing `DXR_SIGN_REPO` elsewhere. Full contract:
  `docs/specs/runtime/release-signing.md`. macOS `.pkg` signing (Apple
  Developer ID + notarization) is a CI step in `publish-bundle.yml` (Phase 4.6).
- Don't bump component pins by hand in installer's versions.json —
  the file is auto-mirrored from runtime. If you find yourself
  wanting to, you're working around the system. Investigate why
  the auto-mirror isn't doing what you want.
