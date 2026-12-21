#!/usr/bin/env bash
# Component → repo + per-platform asset-glob table.
#
# Sourced by scripts/setup-displayxr.sh (#283). Future user-meta-installer
# scripts in displayxr-installer (#284) should source the same file so the
# repo list and asset name patterns stay in lockstep with versions.json's
# tag pins.
#
# Each component is described by parallel variables keyed by component name:
#   COMPONENT_REPO_<name>                     GitHub repo (owner/name)
#   COMPONENT_PKG_MACOS_<name>                macOS asset glob, or "" if no macOS asset today
#   COMPONENT_EXE_WINDOWS_<name>              Windows asset glob, or "" if no Windows asset today
#   COMPONENT_DEB_LINUX_<name>                Linux (Debian/Ubuntu amd64) .deb asset glob, or
#                                             "" if no Linux .deb today. Consumed by the Linux
#                                             meta-bundle (displayxr-installer #781 Phase 3).
#   COMPONENT_INSTALL_MARKER_MACOS_<name>     Absolute file path that must exist after a
#                                             successful install on macOS. Empty = skip check.
#   COMPONENT_INSTALL_MARKER_MACOS_LEGACY_<name>
#                                             Optional: the SAME component's marker under a
#                                             name it had before a rename (e.g. a demo .app
#                                             renamed to "DXR <App>.app"). Either path proves
#                                             the install, so a pin on a release from before
#                                             the rename still passes. Test it through
#                                             component_install_marker, never directly.
#   COMPONENT_INSTALL_MARKER_WINDOWS_<name>   Registry key whose existence proves a
#                                             successful install on Windows. Empty = skip check.
#   COMPONENT_INSTALL_MARKER_LINUX_<name>     Absolute file path that must exist after a
#                                             successful install on Linux. Empty = skip check.
#   COMPONENT_PIN_KEY_<name>                  versions.json key holding this component's tag,
#                                             when it differs from <name> (e.g. nested under
#                                             "demos"). Empty = the pin key equals <name>.
#
# A blank platform glob means "warn-and-skip on this platform" — used today
# for shell/leia/mcp on macOS.
#
# Demos are *installed from their prebuilt release asset*, exactly like
# runtime/shell/leia/mcp — never built from source. So `--with-demos` is
# insensitive to a contributor's build environment (Vulkan SDK, graphics
# toolchains, …): the binary was already compiled by the demo's own CI.
# Demos that ship no release installer are source-only and belong under
# `--with-demo-sources` (clone), not in DEMO_COMPONENTS below.
#
# `scripts/setup-displayxr.bat` mirrors these tables inline at the top of the
# file (Windows batch can't source bash). Keep both in sync when bumping
# components or release contracts.

# Bash 3.x ships on macOS; associative arrays need 4.x. Use parallel key-prefix
# vars instead so the file works under /bin/bash without forcing a brew bash.

# --- runtime ---
COMPONENT_REPO_runtime="DisplayXR/displayxr-runtime"
COMPONENT_PKG_MACOS_runtime="DisplayXR-Installer-*.pkg"
COMPONENT_EXE_WINDOWS_runtime="DisplayXRSetup-*.exe"
COMPONENT_DEB_LINUX_runtime="displayxr-runtime_*_amd64.deb"
COMPONENT_INSTALL_MARKER_MACOS_runtime="/Library/Application Support/DisplayXR/DisplayProcessors/200-sim-display.json"
COMPONENT_INSTALL_MARKER_WINDOWS_runtime="HKLM\\Software\\DisplayXR\\Runtime"
COMPONENT_INSTALL_MARKER_LINUX_runtime="/usr/lib/displayxr/plugins/200-sim-display.json"

# --- shell ---
# The DisplayXR Shell (workspace controller). macOS: DisplayXRShell-<v>.pkg
# (displayxr-shell-pvt installer/macos/build_installer.sh), whose postinstall
# writes the system-wide controller manifest checked below; publish-shell-
# releases.yml attaches it when the macOS leg built (soft requirement). Linux:
# the displayxr-shell_*_amd64.deb (Linux shell port, in progress) drops its
# manifest into /usr/share/displayxr/WorkspaceControllers — the POSIX discovery
# root the service orchestrator scans (workspace-controller-registration.md).
COMPONENT_REPO_shell="DisplayXR/displayxr-shell-releases"
COMPONENT_PKG_MACOS_shell="DisplayXRShell-*.pkg"
COMPONENT_EXE_WINDOWS_shell="DisplayXRShellSetup-*.exe"
COMPONENT_DEB_LINUX_shell="displayxr-shell_*_amd64.deb"
COMPONENT_INSTALL_MARKER_MACOS_shell="/Library/Application Support/DisplayXR/WorkspaceControllers/shell.json"
COMPONENT_INSTALL_MARKER_WINDOWS_shell="HKLM\\Software\\DisplayXR\\WorkspaceControllers\\shell"
COMPONENT_INSTALL_MARKER_LINUX_shell="/usr/share/displayxr/WorkspaceControllers/shell.json"

# --- leia_plugin ---
# Leia SR display processor. Windows: DisplayXRLeiaSRSetup-*.exe. Linux: the
# displayxr-leia-sr_*_amd64.deb (runtime #781 Phase 2 / leia-plugin #100) —
# drops the DP into /usr/lib/displayxr/plugins at probe_order 50; the real
# (Track B) build is produced on an SR-SDK box. No macOS build (vendor SR SDK
# has no macOS Linux-desktop arm). Empty macOS glob → warn+skip.
COMPONENT_REPO_leia_plugin="DisplayXR/displayxr-leia-plugin"
COMPONENT_PKG_MACOS_leia_plugin=""
COMPONENT_EXE_WINDOWS_leia_plugin="DisplayXRLeiaSRSetup-*.exe"
COMPONENT_DEB_LINUX_leia_plugin="displayxr-leia-sr_*_amd64.deb"
COMPONENT_INSTALL_MARKER_MACOS_leia_plugin=""
COMPONENT_INSTALL_MARKER_WINDOWS_leia_plugin="HKLM\\Software\\DisplayXR\\DisplayProcessors\\leia-sr"
COMPONENT_INSTALL_MARKER_LINUX_leia_plugin="/usr/lib/displayxr/plugins/050-leia-sr.json"

# --- conversion_open ---
# Open-model conversion provider (ADR-053 P4). Windows: DisplayXROpenConversionSetup-*.exe
# (registers ConversionProviders\open-conversion). Linux: a per-user tarball with its own
# install.sh, not a .deb, so the .deb glob is empty here (warn-and-skip). No macOS build yet.
COMPONENT_REPO_conversion_open="DisplayXR/displayxr-conversion-open"
COMPONENT_PKG_MACOS_conversion_open=""
COMPONENT_EXE_WINDOWS_conversion_open="DisplayXROpenConversionSetup-*.exe"
COMPONENT_DEB_LINUX_conversion_open=""
COMPONENT_INSTALL_MARKER_MACOS_conversion_open=""
COMPONENT_INSTALL_MARKER_WINDOWS_conversion_open="HKLM\Software\DisplayXR\ConversionProviders\open-conversion"
COMPONENT_INSTALL_MARKER_LINUX_conversion_open=""

# --- model_builder ---
# The model builder (conversion-provider-discovery.md §5.6): a signed tool that
# builds a research-only conversion model on the user's machine from its
# official checkpoint, run by `displayxr-cli conv models fetch` and the
# Dashboard. Registers HKLM\Software\DisplayXR\ModelBuilders\open-model-builder
# (its `Version` value is written last, so it is the installed marker). It ships
# from displayxr-conversion-open on its OWN version line: tags are
# `model-builder-vX.Y.Z`, separate from the provider's vX.Y.Z (versions-bump.yml
# validates that shape for this field).
#
# Not part of the default install, not in the bundle, and not installed by
# setup-displayxr: it is offered from the signed catalog only, as a research
# item (catalog id open-conversion-model-builder, never pre-ticked). The table
# entry exists so the catalog generator and this table name one repo.
# Linux: displayxr-model-builder_<ver>_amd64.deb is planned, not released yet,
# so the .deb glob stays empty (declare it only once a pinned release carries it).
COMPONENT_REPO_model_builder="DisplayXR/displayxr-conversion-open"
COMPONENT_PKG_MACOS_model_builder=""
COMPONENT_EXE_WINDOWS_model_builder="DisplayXRModelBuilderSetup-*.exe"
COMPONENT_DEB_LINUX_model_builder=""
COMPONENT_INSTALL_MARKER_MACOS_model_builder=""
COMPONENT_INSTALL_MARKER_WINDOWS_model_builder="HKLM\\Software\\DisplayXR\\ModelBuilders\\open-model-builder"
COMPONENT_INSTALL_MARKER_LINUX_model_builder=""

# --- leia_conversion ---
# Leia 2D-to-3D conversion provider (ADR-053), split out of the Leia SR plug-in
# into its own repo. Registers ConversionProviders\leia-conversion (ProbeOrder 50).
# It needs the NeurD runtime, which has its own installer and is never fetched
# here: without it the provider registers and reports ABSENT, and conversion
# falls through to the open provider.
#
# OPT-IN (`--with leia-conversion`), never part of the default install.
# Released (first release v0.1.0): versions.json pins `leia_conversion`, so a
# missing pin is an error, as for any other component.
# Linux: displayxr-leia-conversion_<ver>_amd64.deb. That package declares
# Breaks/Replaces against every displayxr-leia-sr that still shipped the provider
# (older than 2.24.0), so it installs only next to a Leia SR plug-in release that
# no longer carries it, and in the same apt transaction when an older plug-in
# package is installed. The only consumer of this glob, the Linux meta-bundle
# (displayxr-installer scripts/build-bundle-linux.sh), chains the component only
# while `leia_plugin` pins v2.24.0 or newer, and refuses it below that.
COMPONENT_REPO_leia_conversion="DisplayXR/displayxr-leia-conversion"
COMPONENT_PKG_MACOS_leia_conversion=""
COMPONENT_EXE_WINDOWS_leia_conversion="DisplayXRLeiaConversionSetup-*.exe"
COMPONENT_DEB_LINUX_leia_conversion="displayxr-leia-conversion_*_amd64.deb"
COMPONENT_INSTALL_MARKER_MACOS_leia_conversion=""
COMPONENT_INSTALL_MARKER_WINDOWS_leia_conversion="HKLM\\Software\\DisplayXR\\Plugins\\LeiaConversion"
COMPONENT_INSTALL_MARKER_LINUX_leia_conversion=""

# --- ultraleap ---
# Ultraleap hands input provider (ADR-034), moved out of the runtime trunk into
# its own repo. Registers InputProviders\ultraleap (ProbeOrder 50). It needs the
# Ultraleap tracking software and a camera, neither of which DisplayXR ships.
#
# OPT-IN (`--with ultraleap`). First released as v0.1.0 (a preview, signed):
# its versions-bump dispatch added the `ultraleap` field (versions-json-autobump.md,
# "A component with no release yet"). The release carries the Windows installer
# only; the Linux .deb glob stays empty until a release carries one.
# One more constraint: a build is only known-good on the runtime release
# it was built at (it returns raw struct xrt_device, ADR-063), and its installer
# exits 3 on any other runtime, so `--with ultraleap` can fail on a box whose
# runtime pin has moved on. That is the provider's own gate, not a bug here.
COMPONENT_REPO_ultraleap="DisplayXR/displayxr-ultraleap"
COMPONENT_PKG_MACOS_ultraleap=""
COMPONENT_EXE_WINDOWS_ultraleap="DisplayXRUltraleapSetup-*.exe"
COMPONENT_DEB_LINUX_ultraleap=""
COMPONENT_INSTALL_MARKER_MACOS_ultraleap=""
COMPONENT_INSTALL_MARKER_WINDOWS_ultraleap="HKLM\\Software\\DisplayXR\\Plugins\\Ultraleap"
COMPONENT_INSTALL_MARKER_LINUX_ultraleap=""

# --- tracking_open ---
# Open camera tracking provider (displayxr-tracking-open): ONE binary,
# DisplayXR-OpenTracking.{dll,dylib}, registered in TWO roles: the viewer-
# tracking provider TrackingProviders\open-tracking and the hands input provider
# InputProviders\open-tracking-hands (both ProbeOrder 100). Webcam + open models.
#
# OPT-IN (`--with open-tracking`), never part of the default install: it opens
# a camera. Its v0.1.x releases carried the macOS .pkg only and dispatched no
# bump; v0.2.0, the first release to carry the Windows installer (silent /S,
# marker HKLM\Software\DisplayXR\Plugins\OpenTracking), dispatched the
# versions-bump that added the `tracking_open` field (versions-json-autobump.md,
# "A component with no release yet"). It is an ordinary pinned field since.
# No Linux package yet.
# The macOS marker is the tracking role's manifest the .pkg lays down (its
# release workflow's payload check names the same path).
COMPONENT_REPO_tracking_open="DisplayXR/displayxr-tracking-open"
COMPONENT_PKG_MACOS_tracking_open="DisplayXR-OpenTracking-*.pkg"
COMPONENT_EXE_WINDOWS_tracking_open="DisplayXROpenTrackingSetup-*.exe"
COMPONENT_DEB_LINUX_tracking_open=""
COMPONENT_INSTALL_MARKER_MACOS_tracking_open="/Library/Application Support/DisplayXR/DisplayProcessors/100-open-tracking-tracking-provider.json"
COMPONENT_INSTALL_MARKER_WINDOWS_tracking_open="HKLM\\Software\\DisplayXR\\Plugins\\OpenTracking"
COMPONENT_INSTALL_MARKER_LINUX_tracking_open=""

# --- play ---
# DXR Play: shows the games on a PC in 3D on a DisplayXR display. An app, not a
# plug-in: nothing in the runtime loads it, so it has no ABI gate.
#
# OPT-IN (`--with play`), never part of the default install or of --with-demos.
# Windows only. First release v0.1.3. The repository and the asset name are also in
# setup-displayxr.bat and gen_catalog.py; a test keeps them equal.
COMPONENT_REPO_play="DisplayXR/displayxr-play"
COMPONENT_PKG_MACOS_play=""
COMPONENT_EXE_WINDOWS_play="DXRPlaySetup-*.exe"
COMPONENT_DEB_LINUX_play=""
COMPONENT_INSTALL_MARKER_MACOS_play=""
COMPONENT_INSTALL_MARKER_WINDOWS_play="HKLM\\Software\\DisplayXR\\Play"
COMPONENT_INSTALL_MARKER_LINUX_play=""

# Opt-in components (`--with <name>`): never installed by default. Space-
# separated "<flag-name>:<component>" pairs; `setup-displayxr.bat` keeps its
# own copy. A component whose versions.json pin is absent (not released yet)
# is warned about and skipped, never an error.
OPTIN_COMPONENTS="mcp:mcp_tools browser:browser leia-conversion:leia_conversion ultraleap:ultraleap open-tracking:tracking_open play:play"

# Components that may legitimately have NO pin in versions.json: they have a
# repo and all their plumbing, but no release yet. Asking for one is a warning
# and a skip. Remove a name here once its field is in versions.json, so a
# missing pin becomes an error again (keep in step with FIRST_RELEASE_FIELDS in
# scripts/apply_versions_bump.py; scripts/tests/test_component_tables.py checks).
# Empty while none does.
COMPONENTS_AWAITING_FIRST_RELEASE=""

# --- mcp_tools ---
# displayxr-mcp ships a Windows installer (NSIS) and a macOS .pkg
# (productbuild). On macOS the postinstall flips the capability bit at
# /Library/Application Support/DisplayXR/Capabilities/MCP/Enabled —
# that's also the marker setup-displayxr.sh checks for installer success.
COMPONENT_REPO_mcp_tools="DisplayXR/displayxr-mcp"
COMPONENT_PKG_MACOS_mcp_tools="DisplayXRMCP-*.pkg"
COMPONENT_EXE_WINDOWS_mcp_tools="DisplayXRMCPSetup-*.exe"
COMPONENT_INSTALL_MARKER_MACOS_mcp_tools="/Library/Application Support/DisplayXR/Capabilities/MCP/Enabled"
COMPONENT_INSTALL_MARKER_WINDOWS_mcp_tools="HKLM\\Software\\DisplayXR\\Capabilities\\MCP"

# --- browser ---
# DisplayXR Browser — a Chromium-based browser that weaves glasses-free inline
# 3D. Windows-only here, and deliberately an opt-in (`--with browser`), never
# part of the default install: it is a separate ~200 MB browser, so it must be
# a thing a user asks for by name. (Moving it into the default install is
# explicitly out of scope — browser-pvt#120 D4.)
#
# Repo split (2026-09): source + build lanes live in the PRIVATE
# displayxr-browser-pvt; releases + assets stay on the PUBLIC displayxr-browser,
# which keeps its name precisely so this repo pin (and every asset URL already
# handed to testers) keeps resolving. Do not point this at -pvt.
#
# Asset naming — the glob matches BOTH channels on purpose:
#   old (retiring)  DisplayXR-Browser-Preview-Setup-0.1.35.exe
#   new (from 1.0)  DisplayXR-Browser-Setup-1.0.0.exe
# browser-pvt#120 retires the Developer-Preview channel at v1.0.0, and the
# producer and this consumer live in different repos, so the merge order must
# not matter. The cut-over release may also upload the SAME bytes under BOTH
# names so older pins keep resolving — in which case two assets match this one
# glob. `gh release download --pattern` happily downloads both, so the tie-break
# is explicit: see component_prefer_exe() below. Never rely on glob order.
#
# Tags are `vX.Y.Z` from v1.0.0 (`preview-X.Y.Z` for the older pins that are
# still valid) — see versions-bump.yml's per-field tag validation. Nothing here
# parses the tag, it is passed to `gh release download` verbatim.
COMPONENT_REPO_browser="DisplayXR/displayxr-browser"
COMPONENT_PKG_MACOS_browser=""
COMPONENT_EXE_WINDOWS_browser="DisplayXR-Browser-*Setup-*.exe"
# Candidates matching this lose to any candidate that does not (see
# component_prefer_exe). Empty/unset for every other component.
COMPONENT_EXE_WINDOWS_DEPRECATED_browser="DisplayXR-Browser-Preview-Setup-*.exe"
COMPONENT_DEB_LINUX_browser=""
COMPONENT_INSTALL_MARKER_MACOS_browser=""
COMPONENT_INSTALL_MARKER_WINDOWS_browser="HKLM\\Software\\DisplayXR\\Browser"
COMPONENT_INSTALL_MARKER_LINUX_browser=""

# --- gauss_demo ---
# Gaussian-splat viewer demo. macOS .pkg first shipped in
# displayxr-demo-gaussiansplat v1.4.0 (2026-05-24, #311). Both installers
# (macOS .pkg + Windows .exe) are now built + attached by CI on a v* tag
# (demo #14). Note: the macOS install marker has a space in the path —
# consumers must quote when testing existence.
COMPONENT_REPO_gauss_demo="DisplayXR/displayxr-demo-gaussiansplat"
COMPONENT_PKG_MACOS_gauss_demo="DisplayXRGaussianSplat-*.pkg"
COMPONENT_EXE_WINDOWS_gauss_demo="DisplayXRGaussianSplatSetup-*.exe"
COMPONENT_DEB_LINUX_gauss_demo="displayxr-gaussiansplat_*_amd64.deb"
COMPONENT_INSTALL_MARKER_MACOS_gauss_demo="/Applications/DXR Splat Viewer.app"
COMPONENT_INSTALL_MARKER_MACOS_LEGACY_gauss_demo="/Applications/Gaussian Splat Viewer.app"
COMPONENT_INSTALL_MARKER_WINDOWS_gauss_demo="HKLM\\Software\\DisplayXR\\Demos\\GaussianSplat"
COMPONENT_INSTALL_MARKER_LINUX_gauss_demo="/usr/bin/displayxr-gaussiansplat"
# Pin key defaults to the component name (top-level "gauss_demo" in
# versions.json) — no COMPONENT_PIN_KEY override needed for the flat schema.

# Demo components installed by --with-demos (prebuilt release assets only).
# Space-separated; add a demo here once it ships a release installer that CI
# attaches on a v* tag. The `setup-displayxr.bat` mirror keeps its own copy of
# this list — keep both in sync.
DEMO_COMPONENTS="gauss_demo modelviewer_demo mediaplayer_demo avatar_demo earthview_demo marble_demo"

# --- modelviewer_demo ---
# glTF 2.0 PBR model viewer demo (displayxr-demo-modelviewer). Dual-platform:
# its build-macos.yml + Windows CI both attach installers on every v* tag
# (macOS .pkg since v0.3.0; the macOS app installs to "DXR Model Viewer.app",
# "3D Model Viewer.app" in releases before the DXR app-name rename).
COMPONENT_REPO_modelviewer_demo="DisplayXR/displayxr-demo-modelviewer"
COMPONENT_PKG_MACOS_modelviewer_demo="DisplayXRModelViewer-*.pkg"
COMPONENT_EXE_WINDOWS_modelviewer_demo="DisplayXRModelViewerSetup-*.exe"
COMPONENT_DEB_LINUX_modelviewer_demo="displayxr-modelviewer_*_amd64.deb"
COMPONENT_INSTALL_MARKER_MACOS_modelviewer_demo="/Applications/DXR Model Viewer.app"
COMPONENT_INSTALL_MARKER_MACOS_LEGACY_modelviewer_demo="/Applications/3D Model Viewer.app"
COMPONENT_INSTALL_MARKER_WINDOWS_modelviewer_demo="HKLM\\Software\\DisplayXR\\Demos\\ModelViewer"
COMPONENT_INSTALL_MARKER_LINUX_modelviewer_demo="/usr/bin/displayxr-modelviewer"

# --- mediaplayer_demo ---
# Stereo media player demo (displayxr-demo-mediaplayer). Plays SBS image/video
# on the 3D display via the OpenXR extension wire protocol — no vendor SR SDK.
# Both installers (macOS .pkg + Windows .exe) are built + attached by CI on a
# v* tag. First release v1.0.0. Note: the macOS install marker has a space in
# the path — consumers must quote when testing existence.
COMPONENT_REPO_mediaplayer_demo="DisplayXR/displayxr-demo-mediaplayer"
COMPONENT_PKG_MACOS_mediaplayer_demo="DisplayXRMediaPlayer-*.pkg"
COMPONENT_EXE_WINDOWS_mediaplayer_demo="DisplayXRMediaPlayerSetup-*.exe"
COMPONENT_DEB_LINUX_mediaplayer_demo="displayxr-mediaplayer_*_amd64.deb"
COMPONENT_INSTALL_MARKER_MACOS_mediaplayer_demo="/Applications/DXR Media Player.app"
COMPONENT_INSTALL_MARKER_MACOS_LEGACY_mediaplayer_demo="/Applications/Stereo Media Player.app"
COMPONENT_INSTALL_MARKER_WINDOWS_mediaplayer_demo="HKLM\\Software\\DisplayXR\\Demos\\MediaPlayer"
COMPONENT_INSTALL_MARKER_LINUX_mediaplayer_demo="/usr/bin/displayxr-mediaplayer"

# --- avatar_demo ---
# 3D Avatar demo (displayxr-demo-avatar). See-through avatar over the live
# screen via the OpenXR extension wire protocol — no vendor SR SDK. Both
# installers (macOS .pkg + Windows .exe) are built + attached by CI on a v*
# tag. The macOS app installs to "DXR Avatar.app" ("3D Avatar.app" in releases
# before the DXR app-name rename; note the space — consumers must quote when
# testing existence).
COMPONENT_REPO_avatar_demo="DisplayXR/displayxr-demo-avatar"
COMPONENT_PKG_MACOS_avatar_demo="DisplayXRAvatar-*.pkg"
COMPONENT_EXE_WINDOWS_avatar_demo="DisplayXRAvatarSetup-*.exe"
COMPONENT_DEB_LINUX_avatar_demo="displayxr-avatar_*_amd64.deb"
COMPONENT_INSTALL_MARKER_MACOS_avatar_demo="/Applications/DXR Avatar.app"
COMPONENT_INSTALL_MARKER_MACOS_LEGACY_avatar_demo="/Applications/3D Avatar.app"
COMPONENT_INSTALL_MARKER_WINDOWS_avatar_demo="HKLM\\Software\\DisplayXR\\Demos\\Avatar"
COMPONENT_INSTALL_MARKER_LINUX_avatar_demo="/usr/bin/displayxr-avatar"

# --- earthview_demo ---
# Streaming 3D city viewer on Google Photorealistic 3D Tiles (displayxr-demo-
# earthview). Fly the full-scale world camera-style, or double-click a landmark
# to inspect + orbit it. Both installers (macOS .pkg + Windows .exe) are built +
# attached by CI on a v* tag. First release v0.1.0. The macOS app installs to
# "DXR EarthView.app" ("EarthView.app" before the DXR app-name rename). Needs a user-supplied Google Map Tiles API key at first run.
COMPONENT_REPO_earthview_demo="DisplayXR/displayxr-demo-earthview"
COMPONENT_PKG_MACOS_earthview_demo="DisplayXREarthView-*.pkg"
COMPONENT_EXE_WINDOWS_earthview_demo="DisplayXREarthViewSetup-*.exe"
COMPONENT_DEB_LINUX_earthview_demo="displayxr-earthview_*_amd64.deb"
COMPONENT_INSTALL_MARKER_MACOS_earthview_demo="/Applications/DXR EarthView.app"
COMPONENT_INSTALL_MARKER_MACOS_LEGACY_earthview_demo="/Applications/EarthView.app"
COMPONENT_INSTALL_MARKER_WINDOWS_earthview_demo="HKLM\\Software\\DisplayXR\\Demos\\EarthView"
COMPONENT_INSTALL_MARKER_LINUX_earthview_demo="/usr/bin/displayxr-earthview"

# --- marble_demo ---
# DXR Marble (displayxr-demo-marble): a tilt-controlled marble maze. Windows
# installer since v0.2.0, plus an Android APK that this orchestrator does not
# fetch. No macOS or Linux build, so --with-demos skips it there.
COMPONENT_REPO_marble_demo="DisplayXR/displayxr-demo-marble"
COMPONENT_PKG_MACOS_marble_demo=""
COMPONENT_EXE_WINDOWS_marble_demo="DisplayXRMarbleSetup-*.exe"
COMPONENT_DEB_LINUX_marble_demo=""
COMPONENT_INSTALL_MARKER_MACOS_marble_demo=""
COMPONENT_INSTALL_MARKER_WINDOWS_marble_demo="HKLM\\Software\\DisplayXR\\Demos\\Marble"
COMPONENT_INSTALL_MARKER_LINUX_marble_demo=""

# Helper: look up a per-component field for the current platform.
#   $1 = component name (runtime, shell, leia_plugin, mcp_tools, gauss_demo)
#   $2 = field (REPO, PKG_MACOS, EXE_WINDOWS, INSTALL_MARKER_MACOS, PIN_KEY)
# Prints the value (may be empty).
component_field() {
    local var="COMPONENT_${2}_${1}"
    printf '%s' "${!var-}"
}

# Helper: the install marker that proves <name> is installed on <platform>.
#   $1 = component name, $2 = platform (MACOS, WINDOWS, LINUX)
# Prints the first marker path that exists on disk (the current name, then the
# pre-rename COMPONENT_INSTALL_MARKER_<platform>_LEGACY_<name>), and returns 0.
# Returns 1, printing the current marker, when none exists. Returns 0 and
# prints nothing when the component declares no marker (= skip the check).
# Filesystem markers only: the Windows registry markers are tested by the .bat.
component_install_marker() {
    local primary legacy
    primary="$(component_field "$1" "INSTALL_MARKER_${2}")"
    legacy="$(component_field "$1" "INSTALL_MARKER_${2}_LEGACY")"
    [ -z "$primary" ] && [ -z "$legacy" ] && return 0
    if [ -n "$primary" ] && [ -e "$primary" ]; then printf '%s' "$primary"; return 0; fi
    if [ -n "$legacy" ] && [ -e "$legacy" ]; then printf '%s' "$legacy"; return 0; fi
    printf '%s' "${primary:-$legacy}"
    return 1
}

# Helper: choose the ONE Windows installer to run when more than one asset
# matched COMPONENT_EXE_WINDOWS_<component>.
#   $1     = component name
#   $2..$n = candidate names or paths (in any order)
# Prints the preferred candidate, or nothing if none were given.
#
# Why this exists: an asset glob may deliberately match a retiring name AND its
# replacement (browser-pvt#120 — `DisplayXR-Browser-Preview-Setup-*.exe` and
# `DisplayXR-Browser-Setup-*.exe`), and a transition release may attach both.
# The rule is "prefer the name that is NOT deprecated", stated once here rather
# than left to whatever order the glob or the filesystem happened to produce.
component_prefer_exe() {
    local comp="$1"; shift
    local dep_var="COMPONENT_EXE_WINDOWS_DEPRECATED_${comp}"
    local dep="${!dep_var-}"
    local first="" cand base
    for cand in "$@"; do
        [ -n "$cand" ] || continue
        [ -n "$first" ] || first="$cand"
        base="${cand##*/}"; base="${base##*\\}"
        # No deprecated pattern declared, or this candidate doesn't match it →
        # it is the preferred one. First such candidate wins.
        # shellcheck disable=SC2254  # $dep is a glob on purpose
        if [ -z "$dep" ] || [[ "$base" != $dep ]]; then
            printf '%s' "$cand"
            return 0
        fi
    done
    # Every candidate matched the deprecated pattern — it is still a valid
    # install (an older pin), so fall back to the first.
    printf '%s' "$first"
}
