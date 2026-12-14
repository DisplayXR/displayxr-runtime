# CI, merging, access and code review

Moved here from `CLAUDE.md`, which keeps only the rules every session needs and points here for the rest.

## CI
Public-repo CI is free, so `build-windows.yml` + `build-macos.yml` + `build-linux.yml` fire on every PR (drafts included), every push to `main`, and every `v*` tag. Guards:
- **Doc-only short-circuit** — `DetectChanges.outputs.docs_only` lets every required job (`Runtime`, `Build`, `shell-path-guard`, and Linux's `Selftest`/`Service`/`Package`/`Linux Packaging`) report success in ~30 s without building, so they can be required status checks without blocking doc PRs. **Any job promoted to required must implement this**, or a doc-only PR is permanently unmergeable — a worse failure than the gap being closed.
- **Cancel-in-progress** — rapid pushes cancel earlier runs.
- **`shell-path-guard`** — fails any push reintroducing `src/xrt/targets/shell/*` or `installer/DisplayXRShellInstaller.nsi` (those live in `displayxr-shell-pvt`).
- **`Linux Packaging` aggregator** (`build-linux.yml`) — one stable required context standing in for the whole packaging lane: `needs:` `Deb` + `Package` + the `DebInstall (Ubuntu 22.04|24.04|26.04)` matrix, runs `if: always()`, and fails if any leg is anything but `success`. It exists because **a matrix leg makes a bad required context** (its name moves when the supported-release list changes, and a ruleset demanding a context no job emits blocks every PR), and because `if: always()` is load-bearing — a *skipped* aggregator would count as green for the ruleset and silently stop gating exactly when a leg went red. Closes the #1656 class of bug: `DebRelease` already depended on `DebInstall`, so a broken `.deb` was caught at release time, but nothing stopped it merging.
- **Headless self-test gate** — the `Runtime` job registers the freshly-built sim-display plug-in in `HKLM\Software\DisplayXR\DisplayProcessors` and runs `displayxr-cli selftest` (see `docs/reference/running-and-testing-locally.md`). This is the only CI step that *executes* the runtime (every other job just builds); it gates on plug-in discovery + ABI + display-info validity, hardware-free.
- **No OneDrive mirror** — build artifacts stay on GitHub (`upload-artifact` for CI, release assets for tags). The bundle's OneDrive mirror was retired 2026-10-01: the GitHub release page is the single distribution point.

For tagged releases use `/release` — don't tag manually.

### Org Actions billing — "public-repo CI is free" is load-bearing, and it stops being true the moment a repo goes private

The first line of this section is the whole reason CI here is unconstrained. **Only private
repos are metered.** The org is on **GitHub Team: 3,000 Actions minutes + 2 GB Actions
storage per month**, weighted **Linux ×1, Windows ×2, macOS ×10**, and it carries four
spending budgets pinned to **$0 with `prevent_further_usage: true`** (`actions`, `packages`,
`git_lfs`, `codespaces`) — so exhausting an allowance is a **hard stop across the org**, not
an overage. This repo's ~$700/month of gross usage is 100% discounted and always will be.

The three private repos share that one 3,000-unit pool:

| repo | typical draw | why |
|---|---|---|
| `displayxr-shell-pvt` | **~1,270 units/mo** | ~89 macOS min × 10 = 890 units. **Mac CI is the expensive one** — 89 Mac minutes cost more allowance than 800 Linux minutes. |
| `displayxr-browser-pvt` | ~310 units/mo (was ~11,400) | see below |
| `displayxr-ml-workers` | 0 | no workflows |

**The trap, and it will recur.** When `displayxr-browser` went private as
`displayxr-browser-pvt`, its `build-box` / `build-box-android` / `pipeline.build` jobs kept
`runs-on: ubuntu-latest` — but those jobs **compile nothing**; they start an EC2 box, SSM the
work onto it, and `sleep`-poll for up to two hours. Free when public, metered when private:
**3,052 units in eight days, 101% of the org's month, from one repo.** Fixed by moving them
to self-hosted runners (unmetered on private repos) on a small always-on orchestrator box —
`displayxr-browser-pvt`'s `scripts/aws/setup-orchestrator.sh` and
[`docs/orchestrator-runner.md`](https://github.com/DisplayXR/displayxr-browser-pvt/blob/main/docs/orchestrator-runner.md).

**So: before privatising any repo, or moving CI into a private one, audit what its jobs
actually *do* on the runner.** A job that waits on external hardware is the expensive shape.

**Which EC2 box to stop vs leave running** — three boxes, two opposite rules, both failing
silently (an idle builder burns ~$100/day; stopping the always-on orchestrator queues every
build lane forever with no error). The table lives with the boxes, in `displayxr-browser-pvt`'s
[`CLAUDE.md`](https://github.com/DisplayXR/displayxr-browser-pvt/blob/main/CLAUDE.md) §*Which
EC2 box to stop*. Rule of thumb: check the instance's `AlwaysOn` tag before stopping anything
to save money.

**Recognising a hard stop when it happens.** It does *not* surface as anything that says
"billing". The job comes back `conclusion: failure` with **`runner: ""`** (never assigned)
and **zero steps** — searching for `startup_failure` or `status: queued` correctly finds
nothing and still gives you the wrong answer. Match on the empty runner:

```bash
gh api /repos/<owner>/<repo>/actions/runs/<id>/jobs \
  --jq '.jobs[] | select(.conclusion=="failure" and (.runner_name // "")=="") | .name'
```

Confirmed against `displayxr-browser-pvt` run `34167402094`, whose `plan` job died this way
when the September allowance ran out. **Do not confuse it with the other silent stall:** a
job stuck in `queued` *with* `runs-on` pointing at a self-hosted label means the runner pool
is down, not that billing stopped — opposite cause, opposite fix (see the orchestrator doc).

Reading the numbers — `gh api /orgs/{org}/settings/billing/actions` is **410 Gone**; use
`/organizations/DisplayXR/settings/billing/usage?year=&month=`. **Query an explicit month:**
the no-arg default returns a rolled-up view whose per-repo attribution disagrees with the
explicit query. Budgets: `/organizations/DisplayXR/settings/billing/budgets`.

## Branch protection / merging PRs
`main` is governed by a `main-protection` ruleset (same policy across all DisplayXR repos): required CI checks (`Runtime`, `Build`, `shell-path-guard`, `cnsdk-pin-guard`, and Linux's `Selftest`, `Service`, `Package`, `Linux Packaging`) **+ 1 required review**, with the **repo-admin role** and the **publish-bot** App as bypass actors. Implications when merging:
- **Non-admin PRs need 1 approving review.** GitHub **auto-merge does not exercise the admin bypass** — enabling `--auto` on an admin PR just stalls on `REVIEW_REQUIRED` even with green CI (verified). So auto-merge only completes once a review lands.
- **Admins merge review-free via the manual path only:** wait for green CI, then `gh pr merge <n> --admin` (the bypass fires on explicit merge, not on `--auto`).
- **Merge method — by what the commits ARE, not a blanket rule:** **rebase** (`--rebase --admin`) when the PR's commits are each a meaningful, self-contained step — a feature progression worth preserving in `main`'s history; **squash** (`--squash --admin`) when they're mostly a sequence of fixups/iterations on one change. A clean single-commit fix squashes to itself either way. (E.g. #878's two `feat` commits — add the force var, then make it authoritative — were rebased; #880's lone fix was squashed.)
- The publish-bot bypasses everything, so `versions-bump` mirrors and `/release` marker-commit pushes to `main` keep working.
- **Agent sessions cannot satisfy the review requirement, and that does not license a bypass.** Every Claude session on a dev box acts as the same GitHub account, so a PR one session opened cannot be formally approved by another (`gh pr review --approve` fails with "Can not approve your own pull request"). The gate is therefore structurally unsatisfiable for agent work, and `--admin` there is not a convenience: it removes the review gate. The rule (David, 2026-12-12, replacing the per-PR say-so of 2026-09-13): a session may merge **its own** PR with `--admin` without asking when every check has finished and passed (the bypass skips them, so read them), every Copilot and reviewer comment is answered, there are no conflicts or unmerged dependencies, and the change does not need a person to test or look at it (what people see on a 3D display, behavior on real hardware, a design). If any of that is in doubt, ask David and say what to check. Releases and other people's PRs still need his go. A comment from another session is welcome as evidence, but is not an approval.

### Org access model (since 2026-12-07)
- **Leia staff get write through the `leia` team, never per-person grants.** A new person = add them to the team (they must be an org member first; an outside collaborator cannot join a team). **Every new DisplayXR repo must get `leia` = write** (`gh api -X PUT orgs/DisplayXR/teams/leia/repos/DisplayXR/<repo> -f permission=push`) — GitHub never adds teams to a new repo by itself. Not on the team on purpose: `displayxr-website`, `.github`, `displayxr-glasses-plugin`, `glTF-Sample-Assets`, the `*-ghsa-*` advisory fork. Non-Leia people (outside collaborators) keep per-repo grants.
- **Write never reaches `main` without David.** Org ruleset "Leia review gate (main)" (id 28983781) on every repo's default branch: a PR with 1 approving review, approval dismissed by a later push (last push must be approved), no force-push, no deletion. Bypass: the repo **admin role** (David — this is how agent "admin merge N" and doc-only pushes still work) and the **publish-bot** App. It excludes the repos whose automation pushes to `main` with `GITHUB_TOKEN`, which cannot bypass a ruleset: `displayxr-website` (sync-org.yml), `.github` (sync-profile.yml), plus the glasses mirror, glTF fork and the advisory fork. **A new workflow that pushes to `main` must use the publish-bot App token**, or it will be rejected.
- **Release tags are admin + publish-bot only.** Org ruleset "Release tags" (id 28983782) blocks creating/moving/deleting `v*`, `preview-*`, `pro-v*` tags for everyone else, since a tag fires a release in most repos. A workflow that creates such a tag must use the publish-bot App token.
- Org-wide rulesets layer on top of each repo's own `main-protection`; the strictest rule wins.

### Copilot code review (org-wide since 2026-12-07)
Every non-draft PR into a DisplayXR repo's default branch gets **one automatic GitHub Copilot review when it opens** (org ruleset "Automatic Copilot code review", id 28957821; `review_on_push=false`, drafts skipped). What a session must do with it:
- **Read and answer every Copilot comment before asking David to merge**: fix it, or reply in the thread saying why not. Its findings are usually concrete (file:line + a scenario) and worth checking, but verify each before acting: it is a reviewer, not an oracle. Report what you fixed vs declined when you ask for "admin merge N".
- **It does not count as the required review** and never satisfies the `main-protection` rule above; the admin-merge rule is unchanged.
- **Pushes do not re-trigger it.** After a material change (or for a PR opened as a draft, or one opened before 2026-12-07), request it by hand: `gh pr edit <N> --add-reviewer @copilot`. A review lands in ~5–10 min; wait with `gh event listen --resource <pr-url> --event com.github.pull_request.review.submitted.v1 --timeout 15m`. Don't re-request in a loop: each review spends org AI credits.
- **A review whose body says "Copilot encountered an error: Your billing is not configured…" is a billing setup fault, not a code finding.** The org bills reviews to itself (Copilot policies → code review → "Organization"); a member licensed through several orgs also needs a personal "Usage billed to" entity (github.com/settings/copilot/features). Report it to David; don't treat the PR as reviewed.
- Spend is capped by an org budget on `copilot_ai_credit` ($150/month, hard stop). Seats are assigned per member (Copilot Business, "selected members"); outside collaborators need org membership first.
