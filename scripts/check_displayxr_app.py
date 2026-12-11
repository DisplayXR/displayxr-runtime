#!/usr/bin/env python3
"""
DisplayXR app linter — check an app source tree against the authoring invariants.

This is the machine-checkable companion to docs/guides/displayxr-app-rules.md.
It does NOT understand C/C++ semantically; it pattern-matches the specific
anti-patterns the rules doc calls out (the ones coding agents reliably get
wrong) and reports each with the INV-* rule it violates, a file:line, and a
one-line fix. It also validates the workspace manifest + icon sizes, and — for
apps that ship an AndroidManifest.xml — the Android pixel-exactness rules of
§11 (parsed from the manifest plus greps over Java/Kotlin/native sources). The
Android section no-ops entirely on a Windows/macOS/Linux app.

Conservative by design: every check is high-signal so a finding is almost
always real. Color (INV-4.6) and a couple of others are advisory (WARN), the
hard structural mistakes are errors.

Usage:
    check_displayxr_app.py <app-dir>            # lint one app
    check_displayxr_app.py test_apps/handle/cube_handle_d3d11_win
    check_displayxr_app.py <dir> --strict       # warnings also fail (exit 1)
    check_displayxr_app.py --list-rules         # print the rule catalog
    check_displayxr_app.py <dir> --rules INV-2.10,INV-4.2   # only these rule ids

Exit 0 = clean (no errors; warnings allowed unless --strict).
Exit 1 = at least one error (or any warning under --strict).
Exit 2 = bad invocation.

No external deps — Python 3.6+ stdlib only (PNG dimensions are read from the
IHDR chunk directly, so Pillow is not required).
"""
from __future__ import annotations

import argparse
import json
import re
import subprocess
import sys
import xml.etree.ElementTree as ET
from pathlib import Path

RULES_DOC = "docs/guides/displayxr-app-rules.md"

# Directories never linted: shared reference code, vendored headers, build output.
# The Android entries matter after a local Gradle build: AGP's externalNativeBuild
# tree (.cxx/, older AGP .externalNativeBuild/) holds FetchContent'd displayxr-common
# sources under _deps/, incl. its tests/, which tripped false INV-3.1 errors.
EXCLUDE_DIRS = {
    "build", ".git", "third_party", "openxr_includes", "common",
    "_package", "__pycache__", "node_modules", ".vs", "out", ".claude",
    ".cxx", ".externalNativeBuild", ".gradle", "_deps",
}
SOURCE_EXTS = {".c", ".cc", ".cpp", ".cxx", ".h", ".hh", ".hpp", ".m", ".mm"}
# JVM sources are linted for the Android rules only (§11) — the C/C++ checks
# above don't apply to them.
JVM_EXTS = {".java", ".kt"}

# ---- rule catalog (kept in sync with docs/guides/displayxr-app-rules.md) ----
RULES = {
    "F-1": "Run the frame loop from READY, gated on a 'session running' flag (not SYNCHRONIZED+); a compliant runtime only leaves READY on your first xrBeginFrame, so a SYNCHRONIZED+ gate deadlocks (black screen).",
    "INV-2.8": "Apps requesting MANUAL eye tracking SHOULD handle XrEventDataEyeTrackingStateChangedDXR (tracking loss is the app's problem in MANUAL).",
    "INV-2.9": "Apps that request rendering modes SHOULD ease the switch through displayxr-common's dxr::ModeSwitch (step() per frame, or XrSessionUpdateModeSwitch on Windows): the runtime switches in one frame and never ramps the disparity, so a direct xrRequestDisplayRenderingModeDXR on a key press snaps between full parallax and flat. Checked per leg.",
    "INV-2.10": "Apps that read the rendering-mode table MUST handle XrEventDataRenderingModeTableChangedDXR (display_info v27) and re-read the table on it: a screen's 3D mode can change while the app runs and the active index stays the same (ADR-066). Handled for you by displayxr-common >= v2.37.0 PollEvents(). ERROR when the event is never handled; WARN (heuristic) when the handler does not appear to re-read. Checked per leg.",
    "INV-3.1": "An N-view app BEGINS XR_VIEW_CONFIGURATION_TYPE_PRIMARY_MULTIVIEW_DXR (when enumerated; needs XR_DXR_display_info), locates into an XRT_MAX_VIEWS (8)-wide buffer and submits the active mode's viewCount. A stereo-fixed app stays on PRIMARY_STEREO and receives exactly 2. Deriving eyeCount from the rendering mode's viewCount without the opt-in is an error: PRIMARY_STEREO reports 2 and rejects viewCount>2.",
    "INV-3.4": "A projection layer carries the LOCATED view count (what xrLocateViews returned), for every view configuration type. Render only the active mode's views, then alias the inactive tail [active, located) onto view 0's subImage keeping each view's own located pose/fov (DxrAliasInactiveViews in dxr_view_config.h: test_apps/common in-tree, displayxr-common outside). Checked per leg: every platform directory of a multi-leg app must call it itself. Submitting the ACTIVE count is under-submit and xrEndFrame now refuses it (ADR-041). A 3D zone layer is a projection layer and obeys the same rule.",
    "INV-4.2": "Size the projection swapchain ONCE at the worst case the runtime states, XrDisplayRenderingWorstCaseDXR chained on XrSystemProperties (display_info v28), falling back to the mode loop when it is zero; never recreate (ADR-066 Amendment 2). Sized for you by displayxr-common >= v2.37.0 CreateSwapchain(). Advisory (WARN) heuristic: a leg that reads the mode table, submits a projection layer and calls xrCreateSwapchain without naming the struct is flagged. Checked per leg.",
    "INV-4.3": "Per-tile render size = window/canvas x scaleXY, never display size.",
    "INV-4.6": "Request an sRGB swapchain (and store a correctly-encoded image); don't double-encode. A UNORM swapchain is read as LINEAR and encoded by the runtime (#1589), so display-referred bytes in it wash out. Checked per leg: every platform directory must choose _SRGB first.",
    "INV-4.7": "Write every pixel of the imageRect you declare — clear partial-tile renders to (0,0,0,0) first (or shrink the rect); undefined pixels read as opaque magenta on MoltenVK and break transparent-bg.",
    "INV-4.9": "Never call xrCreateSwapchain from an event handler — move subImage.imageRect instead. ERROR in an XR_DXR_display_info rendering-mode / mode-table event handler (ADR-066 Amendment 2: swapchains are never recreated, no exception; branching on the reserved RECREATE_SWAPCHAINS bit is a WARN); WARN in an XR_EXT_view_configuration_views_change handler (an app sized at maxImageRect* per ADR-010 never needs to reallocate).",
    "INV-4.10": "(Vulkan) Frame-submit discipline: >=2 frames in flight, ONE vkQueueSubmit per frame per queue, never wait the fence of the frame just submitted, no vkQueueWaitIdle/vkDeviceWaitIdle on the frame path, command buffers allocated once and reset (dxr::VkFrameRing, displayxr-common >= v2.28.0). Advisory (WARN). Heuristic: per enclosing function of each vkQueueSubmit (brace-matched; +-60-line window fallback), judged only when the function is on the frame path (draw/render pass/dispatch/xrWaitFrame/xrBeginFrame/xrEndFrame, or a render/draw/frame/present name); exempt with `// dxr-lint: allow-blocking-submit <reason>` on the submit or function-header line.",
    "INV-5.9": "VK apps MUST use XR_KHR_vulkan_enable2 (the runtime creates the VkDevice via xrCreateVulkanDeviceKHR); an app-side vkCreateDevice = enable1, which forfeits the #868 weave-rate decoupling and the late-weave pacing.",
    "INV-7.x": "Capture via xrCaptureAtlasDXR — never reintroduce an app-side CaptureAtlasRegion* readback.",
    "INV-7.2": "xrCaptureAtlasDXR pathPrefix takes NO extension; the runtime appends _atlas.png.",
    "INV-9.1": "Ship a <exe>.displayxr.json (schema_version=1, name 1-64, type 2d|3d) or the app won't appear in the workspace launcher.",
    "INV-9.2": "2D icon is 512x512 (`icon`); 3D icon is 1024x512 (`icon_3d`, requires `icon`); layout in {sbs-lr,sbs-rl,tb,bt}.",
    "INV-10.1": "Apps registering MCP tools (XR_DXR_mcp_tools) declare a manifest `id` (^[a-z0-9][a-z0-9-]{0,31}$) matching the xrSetMCPAppInfoDXR appId.",
    "INV-10.4": "Never expose desktop control (XR_DXR_desktop_control) through your MCP tools: the per-app MCP endpoint answers any local process, so a tool that lists windows, reads UI text, types or clicks hands your OS grant to all of them (ADR-056 D4). Advisory (WARN) heuristic: a source tree using both APIs is flagged; exempt with `// dxr-lint: allow-mcp-desktop <reason>` once you have checked no tool handler reaches a desktop call.",
    # --- Android pixel-exactness (§11). All no-op unless an AndroidManifest.xml is found. ---
    "INV-1.4": "(Android) Declare PROPERTY_COMPAT_ALLOW_SANDBOXING_VIEW_BOUNDS_APIS=false — else getLocationOnScreen may go window-relative and every window weaves at the same wrong phase.",
    "INV-11.1": "(Android) resizeableActivity=true, no fixed screenOrientation, no min/maxAspectRatio — fixed activities invite invisible server-side size-compat/letterbox scaling that destroys the interlace.",
    "INV-11.2": "(Android) Never SurfaceHolder.setFixedSize() — SurfaceView then scales the buffer onto mScreenRect.",
    "INV-11.3": "(Android) Swapchain imageExtent must equal surface currentExtent on every recreate (runtime-owned for _handle apps; app-owned for present-owners).",
    "INV-11.4": "(Android) SurfaceView only, never TextureView; never lockCanvas()/ANativeWindow_lock on your own SurfaceView (poisons the BufferQueue for GL/VK).",
    "INV-11.5": "(Android) Honour getBufferTransformHint()/currentTransform (pin preTransform=IDENTITY) or the composer rotates the buffer under you.",
    "INV-11.6": "(Android) Opaque sRGB non-HDR buffers — no wide-gamut/HDR dataspace (setBuffersDataSpace, DATASPACE_BT2020, wide color gamut).",
    "INV-11.7": "(Android) No translucent app UI over the SurfaceView region — it alpha-blends over the woven, per-subpixel-interlaced pixels.",
    "INV-11.8": "(Android) Declare a full configChanges set so a relayout doesn't recreate the activity (and the OpenXR session) mid-session.",
    "INV-11.9": "(Android) Declare a <queries> block for the vendor display services (neutral intent action, or the documented package names) — package visibility is per calling uid, so an in-process app that omits it aborts in the vendor loader.",
}

# INV-11.9: the vendor-neutral action a <queries><intent> should target (R1 / L7).
NEUTRAL_VENDOR_ACTION = "org.displayxr.action.VENDOR_DISPLAY_SERVICE"
# Packages in these namespaces are the runtime/loader, not a vendor display service.
NON_VENDOR_PKG_PREFIXES = ("org.khronos.", "org.freedesktop.monado.", "org.displayxr.")

# Manifest `id` / XrMCPAppInfoDXR appId slug (manifest spec §3.4).
APP_ID_RE = re.compile(r"^[a-z0-9][a-z0-9-]{0,31}$")

# Optional runtime-version floor (manifest spec §3.5) — MAJOR.MINOR.PATCH.
MIN_RUNTIME_RE = re.compile(r"^\d+\.\d+\.\d+$")

ERROR, WARN, INFO = "ERROR", "WARN", "INFO"


class Finding:
    __slots__ = ("level", "rule", "path", "line", "msg", "fix")

    def __init__(self, level, rule, path, line, msg, fix):
        self.level = level
        self.rule = rule
        self.path = path
        self.line = line
        self.msg = msg
        self.fix = fix


# --- compiled source patterns: (regex, level, rule, message, fix, multiview_only) ---
# multiview_only=True patterns apply only to apps that opted into
# XR_VIEW_CONFIGURATION_TYPE_PRIMARY_MULTIVIEW_DXR; they're skipped for stereo-fixed
# apps, which are legitimately 2-wide (PRIMARY_STEREO reports exactly 2).
SRC_PATTERNS = [
    (re.compile(r"\bXrView\s+\w+\s*\[\s*2\s*\]"),
     ERROR, "INV-3.1",
     "XrView array hardcoded to [2] — this app begins PRIMARY_MULTIVIEW_DXR, where "
     "xrLocateViews reports the device max (4 in a quad mode).",
     "Size it XrView views[8] (XRT_MAX_VIEWS) and locate with viewCapacityInput=8.", True),
    (re.compile(r"\bXrCompositionLayerProjectionView\s+\w+\s*\[\s*2\s*\]"),
     ERROR, "INV-3.1",
     "Projection-view array hardcoded to [2].",
     "Allocate eyeCount-sized (active mode's viewCount), e.g. std::vector<...>(eyeCount).", True),
    (re.compile(r"\bdisplay(?:Pixel)?(?:Width|Height)\s*/\s*2\b"),
     ERROR, "INV-4.3",
     "Swapchain/tile size derived from display dimensions (display/2).",
     "Use window/canvas size x recommendedViewScaleX/Y, clamped to the swapchain tile capacity.", False),
    (re.compile(r"\bCaptureAtlasRegion(?:D3D11|D3D12|GL|VK|Metal)?\b"),
     ERROR, "INV-7.x",
     "Deprecated app-side atlas readback (CaptureAtlasRegion*) — removed in the #396 W6 refactor.",
     "Use xrCaptureAtlasDXR (Windows: dxr_capture::RequestRuntimeAtlasCapture; elsewhere call it inline).", False),
    (re.compile(r"\bpathPrefix\b[^;\n]*\"[^\"]*\.png\""),
     WARN, "INV-7.2",
     "xrCaptureAtlasDXR pathPrefix contains a .png extension.",
     "Pass a prefix with NO extension — the runtime appends _atlas.png.", False),
    (re.compile(r"for\s*\([^;]*;[^;]*\b(?:eye|view|v|i)\s*<\s*2\b"),
     WARN, "INV-3.1",
     "Render/eye loop bounded by a literal 2.",
     "Bound by the active mode's viewCount (eyeCount), not 2 — clamp array reads to viewCountOutput.", True),
    (re.compile(r"(?:==|!=|>=|<=)\s*XR_SESSION_STATE_(?:SYNCHRONIZED|VISIBLE|FOCUSED)\b"
                r"|\bXR_SESSION_STATE_(?:SYNCHRONIZED|VISIBLE|FOCUSED)\s*(?:==|!=|>=|<=)"),
     WARN, "F-1",
     "Frame loop appears gated on a visibility session-state (SYNCHRONIZED/VISIBLE/FOCUSED).",
     "Gate the frame loop on a 'session running' flag (set true on READY, false on STOPPING) plus a "
     "live window/surface, and gate drawing on frameState.shouldRender. A spec-compliant runtime only "
     "advances READY->SYNCHRONIZED on your FIRST xrBeginFrame, so gating the loop on SYNCHRONIZED+ "
     "deadlocks at READY (black screen). See F-1 in docs/guides/displayxr-app-rules.md.", False),
]

# Tokens that indicate the app uses an sRGB swapchain somewhere (for INV-4.6).
# INV-5.9: a VK app that calls vkCreateDevice itself is using XR_KHR_vulkan_enable
# (enable1) — the app owns the device. enable2 apps have the RUNTIME create the
# device (xrCreateVulkanDeviceKHR) and therefore have no vkCreateDevice call, so
# this token is the definitive enable1 tell.
VK_CREATES_DEVICE = re.compile(r"\bvkCreateDevice\b")

SRGB_TOKENS = re.compile(
    r"_UNORM_SRGB|_SRGB\b|SRGB8_ALPHA8|MTLPixelFormat\w*sRGB|VK_FORMAT_\w*_SRGB",
    re.IGNORECASE,
)
CREATES_SWAPCHAIN = re.compile(r"\bxrCreateSwapchain\b")
ENUMERATES_SWAPCHAIN_FORMATS = re.compile(r"\bxrEnumerateSwapchainFormats\b")
# INV-4.6, the per-leg shapes of "this leg prefers UNORM" (#1589). Since the
# format-honest colour model (D3D11 v2.21.0 ... vk_native v2.21.7) an UNORM
# swapchain holds LINEAR values and is sRGB-encoded on the way to the panel, so
# an app that picks UNORM and stores display-referred bytes is encoded twice —
# washed out. Every leg used to get away with it because UNORM was a byte
# passthrough; the one that did not get migrated (an Android leg preferring
# {R8G8B8A8_UNORM, B8G8R8A8_UNORM} after its desktop siblings moved to _SRGB)
# is what these catch. Only checked in files that enumerate swapchain formats.
_UNORM8 = r"(?:VK_FORMAT|DXGI_FORMAT)_[RB]8G8[RB]8A8_UNORM\b"
#   (a) a preference list naming only 8-bit UNORM colour formats (2+ entries):
#       const int64_t preferred[] = {VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_B8G8R8A8_UNORM};
UNORM_ONLY_PREFERENCE_LIST = re.compile(
    r"\{\s*(?:\(\s*\w+\s*\)\s*)?" + _UNORM8 +
    r"(?:\s*,\s*(?:\(\s*\w+\s*\)\s*)?" + _UNORM8 + r")+\s*,?\s*\}"
)
#   (b) a scan loop that STOPS at the first UNORM it meets:
#       if (f == VK_FORMAT_B8G8R8A8_UNORM || ...) { selected = f; break; }
UNORM_FIRST_BREAK = re.compile(
    r"==\s*" + _UNORM8 + r"[^;{}]*\)\s*\{[^{}]*\bbreak\b"
)
# INV-3.1 (#1486). Two different questions, two different markers:
#
#   MULTIVIEW_OPT_IN  — does the app BEGIN the N-view view configuration? Only a
#       session begun on XR_VIEW_CONFIGURATION_TYPE_PRIMARY_MULTIVIEW_DXR is ever
#       handed more than 2 views; under PRIMARY_STEREO the runtime reports exactly
#       2 and rejects a projection layer with viewCount > 2. So THIS is what gates
#       the "don't hardcode 2" checks — a stereo-fixed app is legitimately 2-wide.
#   MODE_ENUM_MARKER  — does the app drive the rendering-mode enumeration (and so
#       typically derive eyeCount from the active mode's viewCount)? That used to
#       be the gate. On its own it is now an ERROR: mode-derived view counts with
#       no PRIMARY_MULTIVIEW_DXR opt-in breaks the first time the app lands in a
#       4-view mode.
#
# The opt-in counts either spelling: the enum named directly, or the shared
# helper test_apps/common/dxr_view_config.h's DxrSelectViewConfigType(), which
# does the enumerate-and-pick and is how every in-tree app opts in (the app then
# never names the enum itself).
MULTIVIEW_OPT_IN = re.compile(
    r"\bXR_VIEW_CONFIGURATION_TYPE_PRIMARY_MULTIVIEW_DXR\b|\bDxrSelectViewConfigType\b"
)
MODE_ENUM_MARKER = re.compile(
    r"xrEnumerateDisplayRenderingModesDXR|renderingModeCount|XrDisplayRenderingModeInfoDXR"
)

# INV-3.4 (ADR-041). Two markers, and the pair is the whole check:
#
#   SUBMITS_PROJECTION — does the app build an XrCompositionLayerProjection at
#       all? A probe that only drives the XR_DXR_weave RPC has an
#       XrWeaveSubmitLayoutDXR::viewCount and never reaches xrEndFrame, so it is
#       out of scope (weave_probe_vk_macos, weave_rpc_probe_d3d11_win).
#   ALIASES_INACTIVE — does it fill the inactive tail? DxrAliasInactiveViews() is
#       the in-tree way; an app that rolls its own loop should still name it in a
#       comment so this check can see it.
#
# The check only fires for an app whose per-frame count is MODE-DERIVED. An app
# that renders every located view every frame has no tail to alias and needs
# nothing.
#   Building the layer by hand is one spelling; handing the views to a shared
#   submit helper (displayxr-common's EndFrame / EndFrameWith*(xr, time, views,
#   count, ...), which builds the projection layer from `count`) is the other,
#   and is how the demo Windows legs submit. `\b` keeps xrEndFrame out.
SUBMITS_PROJECTION = re.compile(r"\bXrCompositionLayerProjection\b(?!View)|\bEndFrame(?:With\w+)?\s*\(")
ALIASES_INACTIVE = re.compile(r"\bDxrAliasInactiveViews\b")
# A DEFINITION of the helper (a vendored copy of dxr_view_config.h) is not a
# call: it must not count as "this code aliases the tail".
ALIASES_INACTIVE_DEFINITION = re.compile(r"\bvoid\s+DxrAliasInactiveViews\s*\(")

# INV-3.4 is checked PER LEG (runtime #1612). A multi-platform app (the
# displayxr-demo-* repos) keeps one leg per top-level platform directory, each
# with its own session and submit code. An app-wide "does any file alias the
# tail?" let one fixed leg hide every leg that still under-submits: the Linux
# avatar adopting the helper silenced the Android leg. Files under one of these
# top-level directories form that leg's group; everything else (single-dir test
# apps, shared code) is one more group. An app with no leg directories is a
# single group, exactly as before.
LEG_DIRS = {"windows", "win", "macos", "mac", "linux", "android", "ios"}
# Explicit opt-OUT for an app that enumerates rendering modes but is
# deliberately 2-view (hard-capped submission, or never submits a projection
# layer at all — e.g. a weave-RPC probe). The marker is a COMMENT token, so it is
# searched in the raw source, not the comment-stripped text the other patterns
# see. Put it next to the cap it vouches for.
STEREO_FIXED_MARKER = re.compile(r"\bDXR_STEREO_FIXED_APP\b")
ICON_LAYOUTS = {"sbs-lr", "sbs-rl", "tb", "bt"}


def strip_comments(text: str) -> str:
    """Blank out // and /* */ comments so commented-out code isn't matched.
    Newlines are preserved so reported line numbers stay accurate."""
    text = re.sub(r"/\*.*?\*/", lambda m: "\n" * m.group(0).count("\n"), text, flags=re.DOTALL)
    return re.sub(r"//[^\n]*", "", text)


_GIT_IGNORED_CACHE: dict = {}


def git_ignored_prefixes(root: Path) -> tuple:
    """Untracked-and-ignored paths under `root`, relative to it (directories end
    in "/"), per the enclosing git repo's ignore rules. One `git ls-files` call
    per root, cached. Empty when `root` is not in a git work tree or git is
    unavailable — EXCLUDE_DIRS is then the only filter. Tracked files are never
    reported, so a committed file inside an ignored directory is still linted."""
    key = str(root)
    if key not in _GIT_IGNORED_CACHE:
        prefixes: tuple = ()
        try:
            out = subprocess.run(
                ["git", "-C", key, "ls-files", "-z", "--others", "--ignored",
                 "--exclude-standard", "--directory"],
                capture_output=True, timeout=30, check=True).stdout
            prefixes = tuple(e for e in out.decode("utf-8", "replace").split("\0") if e)
        except (OSError, subprocess.SubprocessError):
            pass
        _GIT_IGNORED_CACHE[key] = prefixes
    return _GIT_IGNORED_CACHE[key]


def is_excluded(path: Path, root: Path) -> bool:
    """True for files the linter must skip: anything under an EXCLUDE_DIRS
    directory, or git-ignored (build trees, generated sources)."""
    try:
        relp = path.relative_to(root)
    except ValueError:
        return False
    if any(part in EXCLUDE_DIRS for part in relp.parts[:-1]):
        return True
    ignored = git_ignored_prefixes(root)
    if not ignored:
        return False
    posix = relp.as_posix()
    return any(posix == e or (e.endswith("/") and posix.startswith(e)) for e in ignored)


def iter_source_files(root: Path):
    for p in sorted(root.rglob("*")):
        if not p.is_file() or p.suffix.lower() not in SOURCE_EXTS:
            continue
        if is_excluded(p, root):
            continue
        yield p


def rel(path: Path, root: Path) -> str:
    try:
        return str(path.relative_to(root))
    except ValueError:
        return str(path)


def png_dimensions(path: Path):
    """Return (width, height) for a PNG using its IHDR chunk, or None. Stdlib only."""
    try:
        with open(path, "rb") as f:
            head = f.read(24)
    except OSError:
        return None
    if len(head) < 24 or head[:8] != b"\x89PNG\r\n\x1a\n" or head[12:16] != b"IHDR":
        return None
    w = int.from_bytes(head[16:20], "big")
    h = int.from_bytes(head[20:24], "big")
    return (w, h)


def leg_of(path: Path, root: Path) -> str:
    """The leg a source file belongs to: its top-level directory when that is a
    platform directory (LEG_DIRS), else "" (the app's shared/single group)."""
    try:
        parts = path.relative_to(root).parts
    except ValueError:
        return ""
    if len(parts) > 1 and parts[0].lower() in LEG_DIRS:
        return parts[0]
    return ""


def calls_alias_helper(text: str) -> bool:
    """True when `text` CALLS DxrAliasInactiveViews (a definition doesn't count)."""
    return len(ALIASES_INACTIVE.findall(text)) > len(ALIASES_INACTIVE_DEFINITION.findall(text))


def scan_sources(root: Path, findings: list):
    # First pass: read files once; detect whether this is an N-view extension app
    # and whether an sRGB swapchain format appears anywhere.
    files = []
    stereo_fixed_marked = False
    stereo_fixed_legs = set()
    for path in iter_source_files(root):
        try:
            text = path.read_text(encoding="utf-8", errors="replace")
        except OSError:
            continue
        files.append((path, strip_comments(text)))
        if STEREO_FIXED_MARKER.search(text):
            stereo_fixed_marked = True
            stereo_fixed_legs.add(leg_of(path, root))
    is_multiview_app = any(MULTIVIEW_OPT_IN.search(t) for _, t in files)

    # INV-3.1 (#1486): mode-derived view counts WITHOUT the PRIMARY_MULTIVIEW_DXR
    # opt-in. The app reads the active mode's viewCount (so it can reach 4) but
    # begins PRIMARY_STEREO, where the runtime reports 2 and rejects viewCount > 2.
    if not is_multiview_app and not stereo_fixed_marked:
        mode_enum_loc = None
        for path, text in files:
            m = MODE_ENUM_MARKER.search(text)
            if m:
                mode_enum_loc = (rel(path, root), text.count("\n", 0, m.start()) + 1)
                break
        if mode_enum_loc:
            p, ln = mode_enum_loc
            findings.append(Finding(
                ERROR, "INV-3.1", p, ln,
                "N-view mode handling without PRIMARY_MULTIVIEW_DXR opt-in — under "
                "PRIMARY_STEREO the runtime reports 2 views and rejects viewCount>2 (INV-3.1).",
                "Call DxrSelectViewConfigType(instance, systemId) "
                "(test_apps/common/dxr_view_config.h) once after xrGetSystem, and feed that "
                "type to xrEnumerateViewConfigurationViews, "
                "XrSessionBeginInfo::primaryViewConfigurationType and "
                "XrViewLocateInfo::viewConfigurationType. It returns "
                "XR_VIEW_CONFIGURATION_TYPE_PRIMARY_MULTIVIEW_DXR when the runtime enumerates "
                "it (needs XR_DXR_display_info enabled) and degrades to PRIMARY_STEREO "
                "otherwise. If the app is deliberately stereo-fixed (hard-capped at 2 or "
                "never submits a projection layer), put the comment token "
                "DXR_STEREO_FIXED_APP next to the cap to acknowledge it.",
            ))
        elif files:
            findings.append(Finding(
                INFO, "note", str(root.name or root), 1,
                "Treated as a stereo-fixed app (no PRIMARY_MULTIVIEW_DXR opt-in) — multiview "
                "view-count checks (INV-3.1) skipped; a fixed 2-view app is valid here and the "
                "runtime reports exactly 2 under PRIMARY_STEREO.",
                "If this is meant to be an N-view app, begin the session with "
                "XR_VIEW_CONFIGURATION_TYPE_PRIMARY_MULTIVIEW_DXR (enumerate it first; it needs "
                "XR_DXR_display_info) and size view arrays to XRT_MAX_VIEWS.",
            ))

    # INV-3.4 (ADR-041): a mode-derived count that is SUBMITTED as-is is
    # under-submit. The app must submit what xrLocateViews returned and alias the
    # inactive tail. Scoped to code that both derives a count from the rendering
    # mode AND builds a projection layer — a stereo-fixed app that always renders
    # both located views has no tail, and a weave-RPC probe never reaches
    # xrEndFrame at all.
    #
    # Evaluated per leg (LEG_DIRS): each leg must call the helper in its OWN
    # sources, and a DXR_STEREO_FIXED_APP marker exempts only the leg it is in.
    # One finding per offending leg.
    legs = {}
    for path, text in files:
        legs.setdefault(leg_of(path, root), []).append((path, text))
    for leg in sorted(legs):
        leg_files = legs[leg]
        if leg in stereo_fixed_legs:
            continue
        if any(calls_alias_helper(t) for _, t in leg_files):
            continue
        proj_loc = None
        for path, text in leg_files:
            if not MODE_ENUM_MARKER.search(text):
                continue
            m = SUBMITS_PROJECTION.search(text)
            if m:
                proj_loc = (rel(path, root), text.count("\n", 0, m.start()) + 1)
                break
        if proj_loc:
            p, ln = proj_loc
            where = f" (leg `{leg}/`)" if leg else ""
            findings.append(Finding(
                ERROR, "INV-3.4", p, ln,
                "Mode-derived view count submitted as the projection layer's viewCount"
                f"{where} — xrEndFrame now requires the LOCATED count for every view "
                "configuration type (ADR-041); the active count is under-submit and is refused.",
                "Size the projection-view array to xrLocateViews' viewCountOutput, render only "
                "the active views, then call DxrAliasInactiveViews(projViews, views, located, "
                "active) (dxr_view_config.h — displayxr-common for apps outside this repo, "
                "test_apps/common in-tree) and submit `located`. Every leg needs its own call: "
                "another leg's fix does not cover this one. Chain XrViewActivityStateDXR on "
                "XrViewState to read the active count from the runtime instead of deriving it. "
                "3D zone layers are projection layers and need the same treatment, per zone.",
            ))

    for path, text in files:
        for regex, level, rule, msg, fix, multiview_only in SRC_PATTERNS:
            if multiview_only and not is_multiview_app:
                continue
            for m in regex.finditer(text):
                line_no = text.count("\n", 0, m.start()) + 1
                findings.append(Finding(level, rule, rel(path, root), line_no, msg, fix))

    # INV-5.9 (enforced): a VK app that creates its own VkDevice is using
    # XR_KHR_vulkan_enable (enable1). enable1 forfeits the runtime-owned VkQueue
    # the #868 repaint needs (weave-rate decoupling) AND the late-weave pacing —
    # both hang off who creates the device. VK apps MUST use enable2, where the
    # runtime creates the device via xrCreateVulkanDeviceKHR (no vkCreateDevice).
    vk_device_loc = None
    for path, text in files:
        m = VK_CREATES_DEVICE.search(text)
        if m:
            vk_device_loc = (rel(path, root), text.count("\n", 0, m.start()) + 1)
            break
    if vk_device_loc:
        p, ln = vk_device_loc
        findings.append(Finding(
            ERROR, "INV-5.9", p, ln,
            "App calls vkCreateDevice -> XR_KHR_vulkan_enable (enable1). enable1 forfeits the "
            "runtime-owned VkQueue the #868 weave-rate decoupling needs and the late-weave "
            "pacing (both hang off who creates the VkDevice).",
            "Migrate to XR_KHR_vulkan_enable2: request XR_KHR_VULKAN_ENABLE2_EXTENSION_NAME and "
            "create instance/device via xrCreateVulkanInstanceKHR / xrCreateVulkanDeviceKHR (no "
            "app-side vkCreateInstance / vkCreateDevice). Reference: test_apps/handle/cube_handle_vk_win.",
        ))

    check_color_swapchain_per_leg(files, root, findings)


def check_color_swapchain_per_leg(files, root: Path, findings: list):
    """INV-4.6, per leg. A multi-leg app is only as right as its worst leg: the
    shared/single group ("") counts toward every leg, but one leg's _SRGB choice
    does not cover another's (the Android leg of a splat demo kept preferring
    UNORM for months after its desktop legs moved to _SRGB, and an app-wide
    "any sRGB token anywhere" check was satisfied by the desktop legs)."""
    fix_unorm = (
        "Choose the first _SRGB format the runtime enumerates (fall back to UNORM only if none), "
        "the same way on every leg — ideally through one shared helper. Store display-referred "
        "bytes in it by a raw copy (blit into an UNORM-sibling scratch, then vkCmdCopyImage) or "
        "render linear and let the GPU encode; linearize clear colours. Since #1589 an UNORM "
        "swapchain is read as LINEAR and encoded by the runtime, so display-referred bytes in it "
        "come out washed out. A/B: DXR_COLOR_LEGACY_UNORM_ENCODED=1 (Android: setprop "
        "debug.xrt.DXR_COLOR_LEGACY_UNORM_ENCODED 1) restores the old passthrough."
    )
    by_leg = {}
    for path, text in files:
        by_leg.setdefault(leg_of(path, root), []).append((path, text))
    shared = by_leg.get("", [])
    shared_srgb = any(SRGB_TOKENS.search(t) for _, t in shared)
    app_srgb = any(SRGB_TOKENS.search(t) for _, t in files)

    for leg, leg_files in sorted(by_leg.items()):
        # (a)/(b): a UNORM-first choice, wherever the leg enumerates formats.
        for path, text in leg_files:
            if not ENUMERATES_SWAPCHAIN_FORMATS.search(text):
                continue
            for regex, what in (
                (UNORM_ONLY_PREFERENCE_LIST, "a swapchain-format preference list naming only UNORM formats"),
                (UNORM_FIRST_BREAK, "a swapchain-format scan that stops at the first UNORM format"),
            ):
                for m in regex.finditer(text):
                    findings.append(Finding(
                        WARN, "INV-4.6", rel(path, root), text.count("\n", 0, m.start()) + 1,
                        f"UNORM-first colour swapchain choice ({what}). An UNORM swapchain is "
                        "read as LINEAR and encoded by the runtime (#1589): display-referred "
                        "bytes stored in it are encoded twice and look washed out.",
                        fix_unorm,
                    ))
        # The leg creates a swapchain but neither it nor the shared code ever
        # names an sRGB format. Judged per leg only where the leg CHOOSES the
        # format (enumerates it); a leg that creates swapchains in a format
        # negotiated elsewhere (displayxr-common's session code, "reuse the
        # main format") falls back to the app-wide test the check always had.
        if leg == "" and len(by_leg) > 1:
            continue  # shared code alone is not a leg
        loc = None
        for path, text in leg_files:
            m = CREATES_SWAPCHAIN.search(text)
            if m:
                loc = (rel(path, root), text.count("\n", 0, m.start()) + 1)
                break
        if loc is None:
            continue
        leg_chooses = any(ENUMERATES_SWAPCHAIN_FORMATS.search(t) for _, t in leg_files)
        if leg_chooses:
            if any(SRGB_TOKENS.search(t) for _, t in leg_files) or shared_srgb:
                continue
        elif app_srgb:
            continue
        findings.append(Finding(
            WARN, "INV-4.6", loc[0], loc[1],
            "No sRGB swapchain format detected" + (f" in the {leg}/ leg" if leg else "") +
            " — INV-4.6 recommends an sRGB swapchain.",
            "Request an sRGB swapchain (_UNORM_SRGB / GL_SRGB8_ALPHA8 / _SRGB / MTLPixelFormat*sRGB). "
            "A UNORM swapchain is read as LINEAR and encoded by the runtime (#1589); it is valid "
            "only if you store scene-linear values in it.",
        ))


def validate_manifest(mpath: Path, root: Path, findings: list):
    rp = rel(mpath, root)
    try:
        data = json.loads(mpath.read_text(encoding="utf-8"))
    except (OSError, ValueError) as e:
        findings.append(Finding(ERROR, "INV-9.1", rp, 1, f"Manifest is not valid JSON: {e}", "Fix the JSON syntax."))
        return
    if data.get("schema_version") != 1:
        findings.append(Finding(ERROR, "INV-9.1", rp, 1,
                                f"schema_version must be exactly 1 (got {data.get('schema_version')!r}).",
                                'Set "schema_version": 1.'))
    name = data.get("name")
    if not isinstance(name, str) or not (1 <= len(name) <= 64):
        findings.append(Finding(ERROR, "INV-9.1", rp, 1,
                                f"name must be a 1-64 char string (got {name!r}).", "Set a valid display name."))
    if data.get("type") not in ("2d", "3d"):
        findings.append(Finding(ERROR, "INV-9.1", rp, 1,
                                f'type must be "2d" or "3d" (got {data.get("type")!r}).', 'Set "type": "3d".'))

    # Icons (INV-9.2). Paths resolve relative to the manifest file.
    icon = data.get("icon")
    icon_3d = data.get("icon_3d")
    layout = data.get("icon_3d_layout", "sbs-lr")
    if icon_3d and not icon:
        findings.append(Finding(ERROR, "INV-9.2", rp, 1,
                                "icon_3d is set but icon (the 2D fallback) is not.",
                                "Add an `icon` (512x512) alongside `icon_3d`."))
    if icon_3d and layout not in ICON_LAYOUTS:
        findings.append(Finding(ERROR, "INV-9.2", rp, 1,
                                f"icon_3d_layout {layout!r} is invalid.",
                                "Use one of sbs-lr | sbs-rl | tb | bt (sbs-lr today)."))
    for key, want in (("icon", (512, 512)), ("icon_3d", (1024, 512))):
        val = data.get(key)
        if not val:
            continue
        ipath = (mpath.parent / val)
        if not ipath.exists():
            findings.append(Finding(ERROR, "INV-9.2", rp, 1,
                                    f"{key} -> {val!r} not found next to the manifest.",
                                    "Add the icon file (path is relative to the manifest)."))
            continue
        dims = png_dimensions(ipath)
        if dims and dims != want:
            findings.append(Finding(WARN, "INV-9.2", rel(ipath, root), 1,
                                    f"{key} is {dims[0]}x{dims[1]}; convention is {want[0]}x{want[1]}.",
                                    f"Re-export {key} at {want[0]}x{want[1]} (PNG)."))

    # Optional runtime-version floor (spec §3.5). Soft failure: warn + ignore if malformed.
    min_rt = data.get("min_runtime")
    if min_rt is not None and not (isinstance(min_rt, str) and MIN_RUNTIME_RE.match(min_rt)):
        findings.append(Finding(WARN, "INV-9.1", rp, 1,
                                f"min_runtime {min_rt!r} is not a MAJOR.MINOR.PATCH string; it will be ignored.",
                                'Set "min_runtime": "2.0.6" (or remove it) — a malformed floor is dropped, not gated.'))


def check_mcp_pairing(root: Path, findings: list):
    """INV-10.1 — XR_DXR_mcp_tools <-> manifest `id` pairing.

    If any source registers MCP tools, a manifest must declare a valid
    `id`; when the appId literal is extractable from the source, it must
    equal the manifest's. Manifests with a malformed `id` get a WARN
    regardless (soft failure per manifest spec §6 — the launcher still
    accepts the app, consumers fall back to the exe basename).
    """
    # Manifest ids.
    manifest_ids = {}
    for m in root.rglob("*.displayxr.json"):
        if is_excluded(m, root):
            continue
        try:
            data = json.loads(m.read_text(encoding="utf-8"))
        except (OSError, ValueError):
            continue  # INV-9.1 already reported it.
        app_id = data.get("id")
        if app_id is None:
            continue
        if not isinstance(app_id, str) or not APP_ID_RE.match(app_id):
            findings.append(Finding(WARN, "INV-10.1", rel(m, root), 1,
                                    f"id {app_id!r} does not match ^[a-z0-9][a-z0-9-]{{0,31}}$ — consumers will ignore it.",
                                    "Use a lowercase slug (letters/digits/hyphens, no underscores — '__' is the MCP namespace separator)."))
            continue
        manifest_ids[rel(m, root)] = app_id

    # Source-side usage + declared appId literals.
    uses_mcp_tools = False
    declared = []  # (path, line, appId literal)
    appid_re = re.compile(r"\.appId\s*=\s*\"([^\"]*)\"|appId\s*,\s*\"([^\"]*)\"")
    for p in sorted(root.rglob("*")):
        if p.suffix.lower() not in SOURCE_EXTS or not p.is_file():
            continue
        if is_excluded(p, root):
            continue
        try:
            text = p.read_text(encoding="utf-8", errors="replace")
        except OSError:
            continue
        if "xrRegisterMCPToolDXR" in text or "xrSetMCPAppInfoDXR" in text:
            uses_mcp_tools = True
        for i, line in enumerate(text.splitlines(), 1):
            m = appid_re.search(line)
            if m:
                declared.append((rel(p, root), i, m.group(1) or m.group(2)))

    if not uses_mcp_tools:
        return
    if not manifest_ids:
        findings.append(Finding(ERROR, "INV-10.1", str(root), 1,
                                "Source registers MCP tools (XR_DXR_mcp_tools) but no manifest declares an `id`.",
                                'Add "id": "<slug>" to the .displayxr.json — it is the agent-visible tool prefix.'))
        return
    for path, line, lit in declared:
        if lit and lit not in manifest_ids.values():
            findings.append(Finding(ERROR, "INV-10.1", path, line,
                                    f"xrSetMCPAppInfoDXR appId {lit!r} does not match any manifest id "
                                    f"({', '.join(sorted(set(manifest_ids.values())))}).",
                                    "Make the code and manifest agree — agents key tool names on this slug."))


DESKTOP_CONTROL_CALLS = ("xrSubmitDesktopActionDXR", "xrEnumerateDesktopWindowsDXR", "xrGetDesktopTextAtDXR",
                         "xrPickDesktopDXR", "xrGetDesktopPointerDXR")


def check_mcp_desktop_control(root: Path, findings: list):
    """INV-10.4 (advisory) — MCP tools must not re-export desktop control (ADR-056 D4).

    The grant is the app's: the OS (or DisplayXR's prompt) asked the user about
    THIS app. App MCP tools are served on an endpoint any local process can
    call, so a tool whose handler lists windows, reads UI text, types or clicks
    gives every process on the machine the app's grant. We cannot prove which
    handler reaches which call, so an app using BOTH APIs gets one WARN unless
    a source line carries `dxr-lint: allow-mcp-desktop`.
    """
    mcp_at = None
    desktop_at = None
    exempt = False
    for p in sorted(root.rglob("*")):
        if p.suffix.lower() not in SOURCE_EXTS or not p.is_file() or is_excluded(p, root):
            continue
        try:
            text = p.read_text(encoding="utf-8", errors="replace")
        except OSError:
            continue
        if "dxr-lint: allow-mcp-desktop" in text:
            exempt = True
        for i, line in enumerate(text.splitlines(), 1):
            if mcp_at is None and "xrRegisterMCPToolDXR" in line:
                mcp_at = (rel(p, root), i)
            if desktop_at is None and any(c in line for c in DESKTOP_CONTROL_CALLS):
                desktop_at = (rel(p, root), i)
    if mcp_at is None or desktop_at is None or exempt:
        return
    findings.append(Finding(WARN, "INV-10.4", desktop_at[0], desktop_at[1],
                            f"App uses XR_DXR_desktop_control and registers MCP tools ({mcp_at[0]}:{mcp_at[1]}).",
                            "Make sure no MCP tool handler reaches a desktop-control call (ADR-056 D4), then add "
                            "`// dxr-lint: allow-mcp-desktop <reason>`."))


def check_manual_tracking_event(root: Path, findings: list):
    """INV-2.8 (advisory) — MANUAL eye tracking <-> tracking-state event.

    An app that REQUESTS MANUAL mode has opted out of the vendor's grace
    period / collapse animation / auto 2D fallback — tracking loss becomes the
    app's problem, and the edge-triggered XrEventDataEyeTrackingStateChangedDXR
    (#441 v14) is the intended primitive for reacting to it. Conservative
    trigger: only fires when BOTH xrRequestEyeTrackingModeDXR is called AND the
    XR_EYE_TRACKING_MODE_MANUAL_DXR enum appears (merely printing "MANUAL" in a
    HUD doesn't flag), and no source references the event type.
    """
    requests_manual = None  # (path, line) of the first MANUAL enum use
    calls_request = False
    handles_event = False
    for p in sorted(root.rglob("*")):
        if p.suffix.lower() not in SOURCE_EXTS or not p.is_file():
            continue
        if is_excluded(p, root):
            continue
        try:
            text = strip_comments(p.read_text(encoding="utf-8", errors="replace"))
        except OSError:
            continue
        if "xrRequestEyeTrackingModeDXR" in text:
            calls_request = True
        m = re.search(r"\bXR_EYE_TRACKING_MODE_MANUAL_EXT\b", text)
        if m and requests_manual is None:
            requests_manual = (rel(p, root), text.count("\n", 0, m.start()) + 1)
        if ("XR_TYPE_EVENT_DATA_EYE_TRACKING_STATE_CHANGED_DXR" in text or
                "XrEventDataEyeTrackingStateChangedDXR" in text):
            handles_event = True
        # Apps built on test_apps/common delegate event polling to the shared
        # PollEvents(XrSessionManager&), which handles the event (common/ is
        # excluded from linting, so look for the call instead).
        if re.search(r"\bPollEvents\s*\(", text):
            handles_event = True

    if calls_request and requests_manual and not handles_event:
        path, line = requests_manual
        findings.append(Finding(
            WARN, "INV-2.8", path, line,
            "App requests MANUAL eye tracking but never handles XrEventDataEyeTrackingStateChangedDXR.",
            "Handle the event in your xrPollEvent loop (run your own loss transition, request a 2D "
            "mode when ready) — in MANUAL mode the vendor does no grace period or auto-fallback for you.",
        ))


# INV-2.9: a call (not a typedef / PFN declaration / string) of the rendering-mode
# request, directly or through a function pointer whose name says so.
MODE_REQUEST_CALL_RE = re.compile(r"\b\w*RequestDisplayRenderingMode\w*\s*\(\s*\w")
MODE_REQUEST_DECL_RE = re.compile(r"\bPFN_\w*RequestDisplayRenderingMode|XRAPI_\w+\s+\w*RequestDisplayRenderingMode")
MODE_SWITCH_HELPER_RE = re.compile(r"\bModeSwitch\b|\bXrSessionUpdateModeSwitch\b|mode_switch\.h")


def check_mode_switch_easing(root: Path, findings: list):
    """INV-2.9 (advisory) — ease rendering-mode switches through dxr::ModeSwitch.

    The runtime switches a rendering mode in one frame (atlas recipe, DP weave
    choice, lens) and never eases the disparity — that is app content. So a leg
    that requests modes but never references the shared sequencer snaps on
    every V press. Per leg (LEG_DIRS), because the Windows leg routing through
    XrSessionUpdateModeSwitch says nothing about a hand-written macOS leg.
    """
    first_call = {}  # leg -> (path, line)
    eased = set()
    for p in sorted(root.rglob("*")):
        if p.suffix.lower() not in SOURCE_EXTS or not p.is_file():
            continue
        if any(part in EXCLUDE_DIRS for part in p.relative_to(root).parts[:-1]):
            continue
        try:
            text = strip_comments(p.read_text(encoding="utf-8", errors="replace"))
        except OSError:
            continue
        leg = leg_of(p, root)
        if MODE_SWITCH_HELPER_RE.search(text):
            eased.add(leg)
        if leg in first_call:
            continue
        for m in MODE_REQUEST_CALL_RE.finditer(text):
            line_start = text.rfind("\n", 0, m.start()) + 1
            line_end = text.find("\n", m.start())
            line_text = text[line_start:line_end if line_end >= 0 else len(text)]
            if MODE_REQUEST_DECL_RE.search(line_text) or "GetInstanceProcAddr" in line_text:
                continue
            first_call[leg] = (rel(p, root), text.count("\n", 0, m.start()) + 1)
            break

    for leg, (path, line) in sorted(first_call.items()):
        if leg in eased:
            continue
        findings.append(Finding(
            WARN, "INV-2.9", path, line,
            f"{'Leg ' + repr(leg) + ' requests' if leg else 'App requests'} rendering modes but never "
            "uses dxr::ModeSwitch — every switch snaps between full parallax and flat.",
            "Route V / 0 / 1 requests through displayxr-common mode_switch.h: call "
            "g_modeSwitch.step(dt, want, modeCount, modeViewCounts, currentMode, steadyIpd) every frame, "
            "submit f.ipd as the rig ipdFactor and request f.mode when f.fire (Windows "
            "XrSessionManager apps: XrSessionUpdateModeSwitch).",
        ))


# INV-4.9: the two sides of the correlation.
#   - the app opts INTO the Khronos extension (macro or the literal name), and
#   - it reallocates a swapchain in the region that HANDLES the event.
VIEWS_CHANGE_ENABLE_RE = re.compile(
    r"XR_EXT_VIEW_CONFIGURATION_VIEWS_CHANGE_EXTENSION_NAME"
    r'|"XR_EXT_view_configuration_views_change"'
)
VIEWS_CHANGE_EVENT_RE = re.compile(
    r"\bXR_TYPE_EVENT_DATA_VIEW_CONFIGURATION_VIEWS_CHANGED_EXT\b"
)
# INV-4.9 handler window: how many lines AFTER the event-type mention still count
# as "inside the handler" when no enclosing block can be delimited.
VIEWS_CHANGE_WINDOW = 40


def _inv49_handler_region(lines: list, idx: int) -> tuple:
    """Return the (start, end) line indices of the handler region for the event
    mention on line ``idx`` (0-based, end exclusive).

    THE HEURISTIC, stated plainly, because this is a text matcher and not a
    parser: an OpenXR event handler is written one of two ways, and both are
    approximated by scanning FORWARD from the line that names the event type.

      1. ``case XR_TYPE_EVENT_DATA_VIEW_CONFIGURATION_VIEWS_CHANGED_EXT:`` —
         the region ends at the next ``case ``/``default:`` label at any depth,
         or at the ``break;``/``return`` that closes it, or when the brace depth
         relative to the label goes negative (the switch itself closing).
      2. ``if (ev.type == XR_TYPE_...)`` — the region ends when the brace depth
         relative to the mention returns to 0 after having gone positive.

    Both are then clamped to VIEWS_CHANGE_WINDOW lines, so a mention that opens
    no block at all (a bare log line, an enum in a table) yields a small window
    rather than the rest of the file. Clamping is what keeps this conservative:
    the rule is advisory (WARN) and a false positive is worse than a miss.
    """
    end_cap = min(len(lines), idx + 1 + VIEWS_CHANGE_WINDOW)
    depth = 0
    opened = False
    for i in range(idx, end_cap):
        line = lines[i]
        if i > idx:
            # A sibling switch label ends the previous case's region.
            if depth <= 0 and re.match(r"\s*(case\b|default\s*:)", line):
                return (idx, i)
            if depth <= 0 and re.match(r"\s*(break\s*;|return\b)", line):
                return (idx, i + 1)
        depth += line.count("{") - line.count("}")
        if depth > 0:
            opened = True
        elif opened and depth <= 0:
            return (idx, i + 1)
        if depth < 0:
            return (idx, i + 1)
    return (idx, end_cap)


def check_views_change_realloc(root: Path, findings: list):
    """INV-4.9 — never reallocate a swapchain from an event handler.

    Two families of event, one rule: the response to "the views / the mode
    table changed" is to re-read and MOVE ``subImage.imageRect``, never to tear
    down and recreate swapchains.

    1. XR_EXT_view_configuration_views_change (advisory, WARN; runtime#1488).
       An app that enables the Khronos view-size doorbell must respond by moving
       the rect. Every DisplayXR app sizes its swapchain at ``maxImageRect*``
       (ADR-010), which the extension forbids the runtime from ever changing —
       so, in the spec's own words, *an app that sized at maxImageRect* never
       needs to reallocate*. Reallocating on the event is the LÖVR shape
       (``createSwapchains()`` fired unconditionally from the handler).
       Both halves required: some source enables the extension (macro or the
       literal string), AND ``xrCreateSwapchain`` appears inside the handler
       REGION of ``XR_TYPE_EVENT_DATA_VIEW_CONFIGURATION_VIEWS_CHANGED_EXT``.
       An app that enables the extension and never mentions the event type does
       not fire: ignoring the event is an explicit ``may:`` in the spec.

    2. XR_DXR_display_info's mode events (ERROR; ADR-066 Amendment 2).
       ``XrEventDataRenderingModeTableChangedDXR`` (v27) and
       ``XrEventDataRenderingModeChangedDXR``. Swapchains are never recreated:
       the app sized once at the stated worst case (INV-4.2), so every table the
       runtime can hand it fits. There is no exception any more — the
       RECREATE_SWAPCHAINS bit ADR-066 C2 reserved is never set (C2/C3 are not
       planned). No extension gate: these events come with display_info itself.
       An app that branches on the reserved bit is also flagged (WARN): it is
       building a recreate path that can never run and should not exist.

    Region as defined by ``_inv49_handler_region`` (enclosing ``case``/``if``
    block, clamped to VIEWS_CHANGE_WINDOW lines).
    """
    files = []
    enables = False
    for p in sorted(root.rglob("*")):
        if p.suffix.lower() not in SOURCE_EXTS or not p.is_file():
            continue
        if is_excluded(p, root):
            continue
        try:
            text = strip_comments(p.read_text(encoding="utf-8", errors="replace"))
        except OSError:
            continue
        if VIEWS_CHANGE_ENABLE_RE.search(text):
            enables = True
        files.append((p, text))

    for path, text in files:
        lines = text.splitlines()
        if enables:
            for m in VIEWS_CHANGE_EVENT_RE.finditer(text):
                idx = text.count("\n", 0, m.start())
                start, end = _inv49_handler_region(lines, idx)
                for i in range(start, end):
                    if "xrCreateSwapchain" not in lines[i]:
                        continue
                    findings.append(Finding(
                        WARN, "INV-4.9", rel(path, root), i + 1,
                        "xrCreateSwapchain inside the XR_EXT_view_configuration_views_change "
                        "handler — the event never requires a reallocation.",
                        "Re-enumerate and MOVE subImage.imageRect instead. maxImageRect* is "
                        "immutable under this extension (and under ADR-010), so a swapchain "
                        "sized at max never needs recreating; tearing it down on every resize "
                        "is the stutter the worst-case sizing exists to prevent.",
                    ))
                    break  # one finding per handler region is enough

        for m in MODE_EVENT_RE.finditer(text):
            idx = text.count("\n", 0, m.start())
            if _is_declaration_line(lines[idx]):
                continue
            start, end = _inv49_handler_region(lines, idx)
            for i in range(start, end):
                if "xrCreateSwapchain" not in lines[i]:
                    continue
                findings.append(Finding(
                    ERROR, "INV-4.9", rel(path, root), i + 1,
                    "xrCreateSwapchain inside a rendering-mode event handler "
                    f"({m.group(0)}) — DisplayXR never asks an app to recreate its swapchains "
                    "(ADR-066 Amendment 2).",
                    "Keep the swapchain. Re-read xrEnumerateDisplayRenderingModesDXR and retile: "
                    "move each view's subImage.imageRect inside the swapchain you sized once at "
                    "the stated worst case (XrDisplayRenderingWorstCaseDXR, INV-4.2), which every "
                    "table the runtime can switch to fits. Recreating there is a hitch on every "
                    "3D-mode change and races the frames still in flight.",
                ))
                break

        for m in RECREATE_BIT_RE.finditer(text):
            idx = text.count("\n", 0, m.start())
            if _is_declaration_line(lines[idx]):
                continue
            findings.append(Finding(
                WARN, "INV-4.9", rel(path, root), idx + 1,
                "App branches on XR_RENDERING_MODE_TABLE_CHANGE_RECREATE_SWAPCHAINS_BIT_DXR, a "
                "reserved bit no runtime sets (ADR-066 Amendment 2: C2/C3 not planned).",
                "Delete the recreate path. On XrEventDataRenderingModeTableChangedDXR re-read the "
                "table and retile; the swapchain sized at the stated worst case (INV-4.2) already "
                "fits every table.",
            ))
            break


# ---------------------------------------------------------------------------
# INV-2.10 / INV-4.2 — the live rendering-mode table (ADR-066).
#
# A screen's 3D mode can change while an app runs. The runtime remaps slot 1 and
# queues XrEventDataRenderingModeTableChangedDXR (XR_DXR_display_info v27) under
# an UNCHANGED active index, so XrEventDataRenderingModeChangedDXR says nothing.
# The app must re-read the table on the event and retile (INV-2.10), into the
# swapchain it sized ONCE at the worst case the runtime states,
# XrDisplayRenderingWorstCaseDXR chained on XrSystemProperties (v28, INV-4.2).
# Swapchains are never recreated (INV-4.9). Twice in one week the in-tree test
# apps broke this: they read the table once at start-up (#2875), and sized
# from the start-up table.
#
# Scope ("such an app"): a leg that READS the rendering-mode table. Reading it
# needs XR_DXR_display_info, so a legacy app (no display_info) and a weave
# probe that never enumerates are out of scope by construction.
#
# displayxr-common's session code does both from v2.37.0: PollEvents() handles
# the table-changed event (XrSessionHandleRenderingModeTableChanged) and
# CreateSwapchain(XrSessionManager&, ...) sizes from the worst case
# (dxr::SizeFromWorstCase). Common usage is detected the way INV-2.8 does it —
# by the call, since common/ itself is never linted — and refused when the app's
# own CMake pins displayxr-common below v2.37.0.
# ---------------------------------------------------------------------------
MODE_EVENT_RE = re.compile(
    r"\bXR_TYPE_EVENT_DATA_RENDERING_MODE_(?:TABLE_)?CHANGED_DXR\b"
)
RECREATE_BIT_RE = re.compile(r"\bXR_RENDERING_MODE_TABLE_CHANGE_RECREATE_SWAPCHAINS_BIT_DXR\b")
TABLE_READ_RE = re.compile(
    MODE_ENUM_MARKER.pattern + r"|\bModeTable\b|\bXrSessionRefreshRenderingModes\b"
)
TABLE_EVENT_RE = re.compile(
    r"\bXR_TYPE_EVENT_DATA_RENDERING_MODE_TABLE_CHANGED_DXR\b"
    r"|\bXrEventDataRenderingModeTableChangedDXR\b"
    r"|\bDecodeRenderingModeTableChanged\b"
)
# A call (not a PFN typedef / declaration / proc-address string) of the enumerate.
TABLE_ENUM_CALL_RE = re.compile(r"\b\w*EnumerateDisplayRenderingModes\w*\s*\(\s*[\w&*(]")
TABLE_ENUM_DECL_RE = re.compile(
    r"\bPFN_\w*EnumerateDisplayRenderingModes|XRAPI_\w+\s+\w*EnumerateDisplayRenderingModes"
)
# Other re-read spellings: displayxr-common's dxr::ModeTable::refresh() and the
# Windows XrSessionManager wrapper.
TABLE_REFRESH_RE = re.compile(r"(?:\.|->)\s*refresh\s*\(|\bXrSessionRefreshRenderingModes\s*\(")
COMMON_POLL_CALL_RE = re.compile(r"\bPollEvents\s*\(|\bXrSessionHandleRenderingModeTableChanged\s*\(")
COMMON_POLL_DEF_RE = re.compile(r"\b(?:bool|void)\s+PollEvents\s*\([^;)]*\)\s*\{")
COMMON_SWAPCHAIN_CALL_RE = re.compile(r"(?<![\w.>:])CreateSwapchain\s*\(\s*\*?\s*\w+\s*[,)]")
COMMON_SWAPCHAIN_DEF_RE = re.compile(r"\b\w+[\s*&]+CreateSwapchain\s*\([^;)]*\)\s*\{")
WORST_CASE_RE = re.compile(
    r"\bXrDisplayRenderingWorstCaseDXR\b|\bXR_TYPE_DISPLAY_RENDERING_WORST_CASE_DXR\b"
    r"|\bSizeFromWorstCase\b"
)
COMMON_MIN_VERSION = (2, 37, 0)
COMMON_PIN_RE = re.compile(
    r"displayxr-common(?:\.git)?[\s\S]{0,600}?GIT_TAG\s+\"?v?(\d+)\.(\d+)\.(\d+)"
)


def _is_declaration_line(line: str) -> bool:
    """A #define / typedef / static const line names a token without using it
    (a vendored fallback definition, like displayxr-common's mode_table.h)."""
    s = line.strip()
    return s.startswith("#") or s.startswith("typedef") or s.startswith("static const")


def common_pins(root: Path) -> dict:
    """leg -> (version, file) of the displayxr-common release the app's own CMake
    pins (FetchContent GIT_TAG vX.Y.Z). A pin inside a leg directory applies to
    that leg, a pin elsewhere (key "") to every leg without its own. Empty when
    the app pins none: an in-tree test app gets displayxr-common from
    test_apps/common, which is kept at a current tag."""
    pins: dict = {}
    for p in sorted(list(root.rglob("CMakeLists.txt")) + list(root.rglob("*.cmake"))):
        if is_excluded(p, root):
            continue
        try:
            text = p.read_text(encoding="utf-8", errors="replace")
        except OSError:
            continue
        m = COMMON_PIN_RE.search(text)
        if m:
            pins.setdefault(leg_of(p, root), (tuple(int(x) for x in m.groups()), rel(p, root)))
    return pins


def _real_calls(regex, decl_regex, text: str):
    """Match objects for `regex` whose line is not a declaration or a
    proc-address lookup."""
    for m in regex.finditer(text):
        ls = text.rfind("\n", 0, m.start()) + 1
        le = text.find("\n", m.start())
        line = text[ls:le if le >= 0 else len(text)]
        if decl_regex is not None and decl_regex.search(line):
            continue
        if "GetInstanceProcAddr" in line:
            continue
        yield m


# The enumerate is usually called through a function pointer whose name says
# nothing (g_pfnEnumModes). Learn those names from the proc-address lookup.
TABLE_ENUM_PROC_RE = re.compile(r'"xrEnumerateDisplayRenderingModesDXR"([^;]{0,240})')
# Filling enumerate output: only an enumerate fills XrDisplayRenderingModeInfoDXR.
TABLE_ENUM_BODY_RE = re.compile(r"\bXR_TYPE_DISPLAY_RENDERING_MODE_INFO_DXR\b")


def _enum_pfn_names(leg_files) -> set:
    names = set()
    for _, text in leg_files:
        for m in TABLE_ENUM_PROC_RE.finditer(text):
            refs = re.findall(r"&\s*([\w.]+(?:->\w+)*)", m.group(1))
            if refs:
                names.add(re.split(r"\.|->", refs[-1])[-1])
    return names


def _enum_call_regex(pfn_names: set):
    if not pfn_names:
        return TABLE_ENUM_CALL_RE
    alt = "|".join(re.escape(n) for n in sorted(pfn_names))
    return re.compile(TABLE_ENUM_CALL_RE.pattern + r"|\b(?:" + alt + r")\s*\(\s*[\w&*(]")


def _enumerating_functions(text: str, call_re) -> set:
    """Names of the functions in `text` whose body calls the table enumerate,
    fills its output, or refreshes a dxr::ModeTable (EnumerateRenderingModes(app)
    in the #2875 apps, RefreshRenderingModes(xr) in the modelviewer demo)."""
    names = set()
    hits = [m.start() for m in _real_calls(call_re, TABLE_ENUM_DECL_RE, text)]
    hits += [m.start() for m in TABLE_ENUM_BODY_RE.finditer(text)]
    # A wrapper around displayxr-common's dxr::ModeTable::refresh() re-reads too
    # (RefreshRenderingModes(xr) in the modelviewer demo's Linux and macOS legs).
    hits += [m.start() for m in TABLE_REFRESH_RE.finditer(text)]
    if not hits:
        return names
    pairs = _brace_pairs(text)
    for pos in hits:
        fn = _enclosing_function(text, pairs, pos)
        if fn and fn[3] and fn[3] != "<lambda>":
            names.add(fn[3])
    return names


def _region_rereads(region: str, enum_fns: set, call_re) -> bool:
    if any(True for _ in _real_calls(call_re, TABLE_ENUM_DECL_RE, region)):
        return True
    if TABLE_REFRESH_RE.search(region):
        return True
    return any(re.search(r"\b" + re.escape(n) + r"\s*\(", region) for n in enum_fns)


def check_live_mode_table(root: Path, findings: list):
    """INV-2.10 (rule A) and INV-4.2 (rule B), per leg (LEG_DIRS).

    INV-2.10 — a leg that reads the rendering-mode table must handle
    XrEventDataRenderingModeTableChangedDXR and re-read the table on it.
      * ERROR when the leg never mentions the event (type constant, struct or
        displayxr-common's DecodeRenderingModeTableChanged) and does not drain
        events through displayxr-common's PollEvents(): it read the table once
        and will render the start-up layout forever (#2875: one eye in every
        tile after "Same as 2D" -> Anaglyph). The absence is certain, so this
        is an error.
      * WARN when it mentions the event but no handler region re-reads: no
        enumerate call, no ModeTable::refresh(), and no call of a function that
        itself enumerates. Heuristic (handler region = _inv49_handler_region),
        hence advisory.

    INV-4.2 — a leg that reads the table and creates its projection swapchain
    (it submits a projection layer and calls xrCreateSwapchain) must size from
    XrDisplayRenderingWorstCaseDXR, or create it through displayxr-common's
    CreateSwapchain(XrSessionManager&, ...). WARN: a text match cannot see which
    xrCreateSwapchain is the projection one, nor whether the struct it names
    actually feeds the size; and an app that sizes from the table still runs
    (the runtime resamples an overflowing view), it is just wrong on a larger
    screen or 3D mode.
    """
    pins = common_pins(root)

    legs: dict = {}
    for path in iter_source_files(root):
        try:
            text = strip_comments(path.read_text(encoding="utf-8", errors="replace"))
        except OSError:
            continue
        legs.setdefault(leg_of(path, root), []).append((path, text))

    for leg in sorted(legs):
        leg_files = legs[leg]
        read_loc = None
        for path, text in leg_files:
            m = TABLE_READ_RE.search(text)
            if m:
                read_loc = (rel(path, root), text.count("\n", 0, m.start()) + 1)
                break
        if read_loc is None:
            continue
        where = f"Leg '{leg}'" if leg else "App"
        pin = pins.get(leg, pins.get(""))
        common_ok = pin is None or pin[0] >= COMMON_MIN_VERSION
        defines_poll = any(COMMON_POLL_DEF_RE.search(t) for _, t in leg_files)
        uses_common_poll = (not defines_poll) and any(COMMON_POLL_CALL_RE.search(t) for _, t in leg_files)
        defines_cs = any(COMMON_SWAPCHAIN_DEF_RE.search(t) for _, t in leg_files)
        uses_common_cs = (not defines_cs) and any(
            "XrSessionManager" in t for _, t in leg_files) and any(
            COMMON_SWAPCHAIN_CALL_RE.search(t) for _, t in leg_files)
        old_pin_note = ""
        if pin is not None and not common_ok and (uses_common_poll or uses_common_cs):
            old_pin_note = (f" ({pin[1]} pins displayxr-common v{'.'.join(map(str, pin[0]))}; "
                            "its session code follows the event and sizes at the worst case only "
                            "from v2.37.0)")

        # ---- rule A: INV-2.10 ----
        mentions = []  # (path, lines, idx)
        for path, text in leg_files:
            lines = text.splitlines()
            for m in TABLE_EVENT_RE.finditer(text):
                idx = text.count("\n", 0, m.start())
                if _is_declaration_line(lines[idx]):
                    continue
                mentions.append((path, lines, idx))
        handled_by_common = uses_common_poll and common_ok
        if not mentions and not handled_by_common:
            p, ln = read_loc
            findings.append(Finding(
                ERROR, "INV-2.10", p, ln,
                f"{where} reads the rendering-mode table but never handles "
                "XrEventDataRenderingModeTableChangedDXR — it reads the table once, so a live "
                "3D-mode change (ADR-066) leaves it rendering the start-up layout (view count, "
                f"tiles, scale){old_pin_note}.",
                "In your xrPollEvent loop, on XR_TYPE_EVENT_DATA_RENDERING_MODE_TABLE_CHANGED_DXR "
                "(XR_DXR_display_info v27) re-run the same xrEnumerateDisplayRenderingModesDXR read "
                "you do at start-up, adopt the event's activeModeIndex and retile. Do NOT recreate "
                "the swapchain (INV-4.9). Or drain events through displayxr-common >= v2.37.0 "
                "PollEvents(), which does this. Reference: EnumerateRenderingModes() in "
                "test_apps/handle/cube_handle_metal_macos/main.mm.",
            ))
        elif mentions and not handled_by_common:
            call_re = _enum_call_regex(_enum_pfn_names(leg_files))
            enum_fns = set()
            for _, t in leg_files:
                enum_fns |= _enumerating_functions(t, call_re)
            rereads = False
            for path, lines, idx in mentions:
                start, end = _inv49_handler_region(lines, idx)
                if _region_rereads("\n".join(lines[start:end]), enum_fns, call_re):
                    rereads = True
                    break
            if not rereads:
                path, _, idx = mentions[0]
                findings.append(Finding(
                    WARN, "INV-2.10", rel(path, root), idx + 1,
                    f"{where} handles XrEventDataRenderingModeTableChangedDXR but its handler does "
                    "not appear to re-read the rendering-mode table.",
                    "Call xrEnumerateDisplayRenderingModesDXR (or the function that does your "
                    "start-up read, or dxr::ModeTable::refresh) from the handler, then adopt the "
                    "event's activeModeIndex and retile. The active index is unchanged by this "
                    "event; the per-mode view count, tiles and scale are what moved.",
                ))

        # ---- rule B: INV-4.2 ----
        if any(WORST_CASE_RE.search(t) for _, t in leg_files):
            continue
        if uses_common_cs and common_ok:
            continue
        if not any(SUBMITS_PROJECTION.search(t) for _, t in leg_files):
            continue
        create_loc = None
        for path, text in sorted(leg_files, key=lambda pt: not TABLE_READ_RE.search(pt[1])):
            m = CREATES_SWAPCHAIN.search(text)
            if m:
                create_loc = (rel(path, root), text.count("\n", 0, m.start()) + 1)
                break
        if create_loc is None and uses_common_cs:
            create_loc = read_loc
        if create_loc is None:
            continue
        p, ln = create_loc
        findings.append(Finding(
            WARN, "INV-4.2", p, ln,
            f"{where} reads the rendering-mode table but does not size its projection swapchain "
            "from XrDisplayRenderingWorstCaseDXR — a swapchain sized from the start-up table is "
            "too small once the 3D mode or the window's screen changes (ADR-066, ADR-047 "
            f"Amendment 10), and it is never recreated{old_pin_note}.",
            "Chain XrDisplayRenderingWorstCaseDXR (XR_DXR_display_info v28) on XrSystemProperties "
            "at xrGetSystemProperties and allocate max(maxAtlasWidthPixels, your mode loop) x "
            "max(maxAtlasHeightPixels, your mode loop) (layered/array swapchains: the "
            "maxView* fields); keep the mode loop as the fallback when the struct comes back zero "
            "(older runtime). Allocate once, never recreate. Or create it through "
            "displayxr-common >= v2.37.0 CreateSwapchain(xr, arraySize), which does this "
            "(dxr::SizeFromWorstCase).",
        ))


# ---------------------------------------------------------------------------
# INV-4.10 — Vulkan frame-submit discipline (advisory, WARN).
#
# A frame loop that submits, then drains (vkQueueWaitIdle / vkDeviceWaitIdle /
# vkWaitForFences on the fence it just passed), never overlaps CPU and GPU. On a
# desktop dGPU that costs only the overlap; on a mobile GPU governor
# (msm-adreno-tz, Adreno 740) the GPU never looks busy and is parked at about a
# third of its clock (#1917: ~10 fps -> 30 fps in modelviewer#170 once 3 frames
# were kept in flight with ONE submit per frame). Per-frame
# vkAllocateCommandBuffers / vkFreeCommandBuffers adds an alloc + zero cost on
# Adreno (#1935/#1936). The sanctioned shape is displayxr-common's
# dxr::VkFrameRing (common/vk_frame_ring.h, >= v2.28.0).
# ---------------------------------------------------------------------------

VK_DISCIPLINE_EXTS = {".c", ".cc", ".cpp", ".cxx", ".mm"}
VK_SUBMIT_RE = re.compile(r"\bvkQueueSubmit2?(?:KHR)?\s*\(")
VK_DRAIN_RE = re.compile(r"\b(vkQueueWaitIdle|vkDeviceWaitIdle)\s*\(")
VK_WAIT_FENCES_RE = re.compile(r"\bvkWaitForFences\s*\(")
VK_ALLOC_CB_RE = re.compile(r"\bvkAllocateCommandBuffers\s*\(")
VK_FREE_CB_RE = re.compile(r"\bvkFreeCommandBuffers\s*\(")
# "This function is on the steady-state frame path": it records drawing (a draw,
# a render pass, a dispatch) or drives the OpenXR frame cycle
# (xrWaitFrame/xrBeginFrame/xrEndFrame — NOT the swapchain acquire/release, which
# one-off static quad-layer fills also call), or its
# name says render/draw/frame/present ("Renderer" excluded — that is an init
# function's name, e.g. InitializeVulkanRenderer). A function with none of these
# is treated as a one-off upload/clear helper — the allowed exception.
VK_FRAME_BODY_RE = re.compile(
    r"\bvkCmdDraw\w*\s*\(|\bvkCmdBeginRenderPass\w*\s*\(|\bvkCmdBeginRendering\w*\s*\("
    r"|\bvkCmdDispatch\w*\s*\(|\bxr(?:WaitFrame|BeginFrame|EndFrame)\s*\("
)
VK_FRAME_NAME_RE = re.compile(r"render(?!er)|draw|frame|present", re.IGNORECASE)
VK_DISCIPLINE_EXEMPT = "dxr-lint: allow-blocking-submit"
# Fallback window (lines either side of the submit) when no enclosing function
# body can be delimited.
VK_DISCIPLINE_WINDOW = 60
_CONTROL_HEADER_RE = re.compile(r"\b(?:if|for|while|switch|catch)\s*\(|^(?:else|do|try)\b|\belse\s*$")
_FUNC_HEADER_RE = re.compile(
    r"(?:(\w+)\s*\([^;{}]*\)|\]\s*(?:\([^;{}]*\))?)"          # name(args)  |  lambda ](args)
    r"\s*(?:const|noexcept|override|final|mutable|->\s*[\w:<>*&\s]+)*\s*$"
)
_OBJC_METHOD_RE = re.compile(r"^\s*[-+]\s*\(")


def _brace_pairs(text: str) -> list:
    """(open_index, close_index) for every matched {...} in comment-stripped text,
    skipping braces inside string and char literals."""
    pairs, stack = [], []
    i, n = 0, len(text)
    while i < n:
        c = text[i]
        if c in "\"'":
            j = i + 1
            while j < n and text[j] != c and text[j] != "\n":
                j += 2 if text[j] == "\\" else 1
            i = j + 1
            continue
        if c == "{":
            stack.append(i)
        elif c == "}" and stack:
            pairs.append((stack.pop(), i))
        i += 1
    return pairs


def _header_before(text: str, open_idx: int) -> tuple:
    """The declaration text in front of a '{' (back to the previous ; { or }),
    and its start index."""
    j = open_idx - 1
    while j >= 0 and text[j] not in ";{}":
        j -= 1
    return text[j + 1:open_idx], j + 1


def _enclosing_function(text: str, pairs: list, pos: int):
    """Innermost {...} enclosing `pos` whose header looks like a function (or
    lambda / ObjC method) definition rather than a control-flow block or an
    aggregate initializer. Returns (body_start, body_end, header_start, name)."""
    cands = sorted((p for p in pairs if p[0] < pos < p[1]), key=lambda p: p[0], reverse=True)
    for o, c in cands:
        header, hstart = _header_before(text, o)
        h = " ".join(header.split())
        if not h:
            continue
        if _OBJC_METHOD_RE.match(h):
            m = re.search(r"\)\s*(\w+)", h)
            return (o, c, hstart, m.group(1) if m else "")
        if _CONTROL_HEADER_RE.search(h):
            continue
        m = _FUNC_HEADER_RE.search(h)
        if m:
            return (o, c, hstart, m.group(1) or "<lambda>")
    return None


def _call_args(text: str, open_paren: int) -> list:
    """Top-level comma-split arguments of the call whose '(' is at open_paren."""
    depth, args, cur = 0, [], []
    for ch in text[open_paren:]:
        if ch in "([{":
            depth += 1
            if depth == 1:
                continue
        elif ch in ")]}":
            depth -= 1
            if depth == 0:
                args.append("".join(cur))
                break
        if depth == 1 and ch == ",":
            args.append("".join(cur))
            cur = []
        else:
            cur.append(ch)
    return [" ".join(a.split()) for a in args]


def _norm_handle(expr: str) -> str:
    return re.sub(r"[\s&()]", "", expr)


def check_vk_frame_discipline(root: Path, findings: list):
    """INV-4.10 (advisory) — Vulkan frame-submit discipline.

    THE HEURISTIC, stated plainly (a text matcher, not a parser). For every
    vkQueueSubmit in a .c/.cc/.cpp/.cxx/.mm source, find the enclosing function
    body by brace matching (innermost {...} whose header looks like a function,
    lambda or ObjC method; braces in string/char literals are skipped). If none
    can be delimited, a +-VK_DISCIPLINE_WINDOW-line window around the submit is
    used instead. Only functions on the FRAME PATH are judged — the body records
    a draw / render pass / dispatch or calls xrWaitFrame / xrBeginFrame /
    xrEndFrame, or the function name contains
    render (not "renderer") / draw / frame / present. A submit in any other
    function is treated as a one-off upload (the allowed exception) and is not
    reported. Within a frame-path body it flags:
      (a) vkQueueWaitIdle( or vkDeviceWaitIdle( anywhere in the body;
      (b) vkWaitForFences( AFTER the submit whose fence list names the same
          handle passed as vkQueueSubmit's fence argument (waiting the frame you
          just submitted);
      (c) vkAllocateCommandBuffers( AND vkFreeCommandBuffers( both in the body
          (per-frame command-buffer churn).
    Exemption: the comment `// dxr-lint: allow-blocking-submit <reason>` on the
    submit line, or on any line of the function's header (signature through
    opening brace), suppresses every finding for that submit.
    """
    for path in sorted(root.rglob("*")):
        if not path.is_file() or path.suffix.lower() not in VK_DISCIPLINE_EXTS:
            continue
        if is_excluded(path, root):
            continue
        try:
            raw = path.read_text(encoding="utf-8", errors="replace")
        except OSError:
            continue
        if "vkQueueSubmit" not in raw:
            continue
        text = strip_comments(raw)
        raw_lines = raw.splitlines()
        pairs = _brace_pairs(text)
        reported = set()  # (body_start, sub-check) — one finding per function per check

        def line_of(idx):
            return text.count("\n", 0, idx) + 1

        for sm in VK_SUBMIT_RE.finditer(text):
            submit_line = line_of(sm.start())
            fn = _enclosing_function(text, pairs, sm.start())
            if fn:
                b0, b1, hstart, name = fn
                header_lines = range(line_of(hstart), line_of(b0) + 1)
            else:
                lines_all = text.split("\n")
                lo = max(0, submit_line - 1 - VK_DISCIPLINE_WINDOW)
                hi = min(len(lines_all), submit_line + VK_DISCIPLINE_WINDOW)
                b0 = sum(len(l) + 1 for l in lines_all[:lo])
                b1 = sum(len(l) + 1 for l in lines_all[:hi])
                name, header_lines = "", range(0)
            exempt_lines = [submit_line] + list(header_lines)
            if any(0 < ln <= len(raw_lines) and VK_DISCIPLINE_EXEMPT in raw_lines[ln - 1]
                   for ln in exempt_lines):
                continue
            body = text[b0:b1]
            if not (VK_FRAME_BODY_RE.search(body) or (name and VK_FRAME_NAME_RE.search(name))):
                continue  # one-off upload helper — the allowed exception
            where = f" in `{name}()`" if name and name != "<lambda>" else ""
            prel = rel(path, root)

            # (a) queue/device drain in the same frame-path function.
            dm = VK_DRAIN_RE.search(body)
            if dm and (b0, "a") not in reported:
                reported.add((b0, "a"))
                findings.append(Finding(
                    WARN, "INV-4.10", prel, line_of(b0 + dm.start()),
                    f"{dm.group(1)} in the same frame-path function as vkQueueSubmit{where} — "
                    "the CPU drains the GPU every frame, so nothing overlaps; on mobile GPU "
                    "governors (Adreno msm-adreno-tz) the clock collapses to ~1/3 (#1917).",
                    "Keep >=2 frames in flight with one submit per frame: dxr::VkFrameRing "
                    "(displayxr-common common/vk_frame_ring.h, >= v2.28.0) — beginFrame() / "
                    "tileBarrier() between tiles / endFrame(); waitAll() only on resize/teardown. "
                    f"A genuine one-off: `// {VK_DISCIPLINE_EXEMPT} <reason>` on the submit line.",
                ))

            # (b) waiting the fence of the frame just submitted.
            args = _call_args(text, sm.end() - 1)
            fence = _norm_handle(args[3]) if len(args) >= 4 else ""
            if fence and fence not in ("VK_NULL_HANDLE", "nullptr", "NULL", "0") and (b0, "b") not in reported:
                for wm in VK_WAIT_FENCES_RE.finditer(text, sm.end(), b1):
                    wargs = _call_args(text, wm.end() - 1)
                    if len(wargs) >= 3 and fence in _norm_handle(wargs[2]):
                        reported.add((b0, "b"))
                        findings.append(Finding(
                            WARN, "INV-4.10", prel, line_of(wm.start()),
                            f"vkWaitForFences on `{fence}` right after submitting with it{where} — "
                            "waiting the frame you just submitted serialises CPU and GPU (zero "
                            "frames in flight).",
                            "Wait the fence of the frame from N slots ago, not this one: "
                            "dxr::VkFrameRing::beginFrame() does exactly that (displayxr-common "
                            ">= v2.28.0). Exempt a deliberate one-off with "
                            f"`// {VK_DISCIPLINE_EXEMPT} <reason>`.",
                        ))
                        break

            # (d) one un-indexed fence waited BEFORE the submit that signals it:
            # the next frame waits the previous one — at most ONE frame in flight.
            # INFO only: a fence reached through a slot pointer (frame->fence) looks
            # identical to the matcher, so this is a prompt to look, not a verdict.
            if (fence and "[" not in fence and fence not in ("VK_NULL_HANDLE", "nullptr", "NULL", "0")
                    and (b0, "b") not in reported and (b0, "d") not in reported):
                for wm in VK_WAIT_FENCES_RE.finditer(text, b0, sm.start()):
                    wargs = _call_args(text, wm.end() - 1)
                    if len(wargs) >= 3 and fence == _norm_handle(wargs[2]):
                        reported.add((b0, "d"))
                        findings.append(Finding(
                            INFO, "INV-4.10", prel, line_of(wm.start()),
                            f"Single fence `{fence}` waited at the top of the frame and signalled "
                            f"by its submit{where} — at most one frame in flight (INV-4.10 asks for >=2).",
                            "Use a ring of N>=2 fences/command buffers indexed by frame slot "
                            "(dxr::VkFrameRing, displayxr-common >= v2.28.0, defaults to 3).",
                        ))
                        break

            # (c) per-frame command-buffer allocation.
            am = VK_ALLOC_CB_RE.search(body)
            if am and VK_FREE_CB_RE.search(body) and (b0, "c") not in reported:
                reported.add((b0, "c"))
                findings.append(Finding(
                    WARN, "INV-4.10", prel, line_of(b0 + am.start()),
                    f"vkAllocateCommandBuffers + vkFreeCommandBuffers in a frame-path function{where} — "
                    "per-frame command-buffer churn (Adreno pays a fresh zeroed allocation each "
                    "time, #1935/#1936).",
                    "Allocate one command buffer per frame slot once and vkResetCommandBuffer() it "
                    "(dxr::VkFrameRing does this).",
                ))


# ---------------------------------------------------------------------------
# Android pixel-exactness (docs/guides/displayxr-app-rules.md §11).
#
# Weaving is pixel-exact; Android is the one platform that can insert a scale
# or rotate between the app's buffer and the panel invisibly to the client
# (WindowState.mGlobalScale = mCompatScale * mOverrideScale). Every check below
# is gated on finding an AndroidManifest.xml, so this whole section no-ops for
# Windows / macOS / Linux apps.
# ---------------------------------------------------------------------------

ANDROID_NS = "http://schemas.android.com/apk/res/android"

# screenOrientation values that do NOT pin an orientation. Anything else
# (portrait, landscape, sensorPortrait, locked, nosensor, ...) is a fixed
# orientation and invites size-compat treatment.
FREE_ORIENTATIONS = {"unspecified", "behind", "sensor", "fullsensor", "user", "fulluser"}

# configChanges an XR activity must own itself or the framework recreates it
# (tearing down the OpenXR session + the display processor) on every relayout.
REQUIRED_CONFIG_CHANGES = [
    "orientation", "screensize", "screenlayout", "smallestscreensize",
    "keyboardhidden", "density",
]

SANDBOX_PROPERTY = "android.window.PROPERTY_COMPAT_ALLOW_SANDBOXING_VIEW_BOUNDS_APIS"

# --- source patterns, applied to JVM + native sources of an Android app ---
ANDROID_SRC_PATTERNS = [
    (re.compile(r"\bsetFixedSize\s*\("),
     ERROR, "INV-11.2",
     "SurfaceHolder.setFixedSize() — SurfaceView decouples mSurfaceWidth/Height from "
     "mScreenRect and SurfaceFlinger SCALES the buffer onto the view rect; the interlace "
     "does not survive the resample.",
     "Delete the call and render at whatever size the surface actually is "
     "(surfaceChanged width/height, or VkSurfaceCapabilitiesKHR::currentExtent)."),
    (re.compile(r"\bTextureView\b"),
     ERROR, "INV-11.4",
     "TextureView is composited through the view hierarchy as a GL texture (not a "
     "SurfaceFlinger layer) — transformable, filterable and a frame late. All three "
     "break a weave.",
     "Use a SurfaceView (AOSP: source.android.com/docs/core/graphics/arch-tv)."),
    (re.compile(r"\blockCanvas\s*\(|\bANativeWindow_lock\s*\("),
     ERROR, "INV-11.4",
     "lockCanvas()/ANativeWindow_lock connects the CPU producer to the SurfaceView's "
     "BufferQueue and PERMANENTLY poisons it for GL/Vulkan (later connects return "
     "BAD_VALUE \"already connected\").",
     "Never draw on your own SurfaceView — the runtime (or your VK swapchain) is the "
     "only producer (AOSP: source.android.com/docs/core/graphics/arch-sh)."),
    (re.compile(r"\bsetBuffersDataSpace\b|\bDATASPACE_(?:BT2020|SCRGB|DISPLAY_P3)\w*"
                r"|\bisWideColorGamut\b|\bsetColorMode\s*\(|\bCOLOR_MODE_HDR\b"),
     WARN, "INV-11.6",
     "Wide-gamut / HDR dataspace requested — colour management is then applied between "
     "your buffer and the panel, remapping the per-subpixel values the interlace depends on.",
     "Ask for a plain 8-bit sRGB surface and leave the dataspace alone (INV-4.6 / INV-11.6)."),
    (re.compile(r"\brequestedOrientation\s*=\s*[\w.]*SCREEN_ORIENTATION_"
                r"(?:PORTRAIT|LANDSCAPE|REVERSE_PORTRAIT|REVERSE_LANDSCAPE|SENSOR_PORTRAIT"
                r"|SENSOR_LANDSCAPE|USER_PORTRAIT|USER_LANDSCAPE|NOSENSOR|LOCKED)\b"),
     ERROR, "INV-11.1",
     "Orientation pinned programmatically — same size-compat/letterbox exposure as a "
     "manifest android:screenOrientation.",
     "Use SCREEN_ORIENTATION_FULL_SENSOR / UNSPECIFIED / USER, or don't set it at all."),
    (re.compile(r"\bsetZOrderOnTop\s*\("),
     INFO, "INV-11.7",
     "setZOrderOnTop() puts the SurfaceView above the window — deliberate is fine, "
     "accidental is not.",
     "Confirm nothing translucent is drawn over the weave rect; an OPAQUE overlay on top "
     "is fine, a translucent one alpha-blends onto per-subpixel-interlaced pixels."),
]

# App owns the presentation itself (an XR_DXR_weave client), so INV-11.3 / INV-11.5
# are ITS rules rather than the runtime's.
PRESENT_OWNER = re.compile(r"\bvkCreateSwapchainKHR\b|\beglSwapBuffers\b|\beglCreateWindowSurface\b")
HONOURS_EXTENT = re.compile(r"\bcurrentExtent\b")
HONOURS_TRANSFORM = re.compile(r"\bgetBufferTransformHint\b|\bpreTransform\b|\bcurrentTransform\b"
                               r"|\bsetBuffersTransform\b")


def iter_android_sources(root: Path):
    """JVM + native sources, used only by the §11 checks."""
    exts = SOURCE_EXTS | JVM_EXTS
    for p in sorted(root.rglob("*")):
        if not p.is_file() or p.suffix.lower() not in exts:
            continue
        if is_excluded(p, root):
            continue
        yield p


def _attr(el, name):
    return el.get("{%s}%s" % (ANDROID_NS, name))


def check_android_manifest(mpath: Path, root: Path, findings: list) -> None:
    rp = rel(mpath, root)
    try:
        tree = ET.parse(str(mpath))
    except (OSError, ET.ParseError) as e:
        findings.append(Finding(WARN, "INV-11.1", rp, 1,
                                f"AndroidManifest.xml could not be parsed ({e}) — Android checks skipped.",
                                "Fix the XML."))
        return
    manifest = tree.getroot()
    app = manifest.find("application")
    if app is None:
        return

    # --- INV-1.4: view-bounds sandboxing opt-out (app-scoped <property>) ---
    prop_val = None
    for prop in app.iter("property"):
        if _attr(prop, "name") == SANDBOX_PROPERTY:
            prop_val = (_attr(prop, "value") or "").strip().lower()
            break
    if prop_val is None:
        findings.append(Finding(
            INFO, "INV-1.4", rp, 1,
            f"No <property android:name=\"{SANDBOX_PROPERTY}\" android:value=\"false\" /> in "
            "<application>.",
            "Add it. On an OEM that applies OVERRIDE_SANDBOX_VIEW_BOUNDS_APIS, "
            "View.getLocationOnScreen() returns WINDOW-relative coords, every window reports "
            "(0,0), and side-by-side windows weave at the same wrong phase with no error "
            "anywhere. The opt-out is per-app (ADR-036 D6, #1033)."))
    elif prop_val != "false":
        findings.append(Finding(
            INFO, "INV-1.4", rp, 1,
            f"{SANDBOX_PROPERTY} is {prop_val!r}, not \"false\".",
            "Set android:value=\"false\" — \"true\" opts INTO window-relative "
            "getLocationOnScreen(), which breaks the weave phase anchor."))

    # --- INV-11.9: per-uid package visibility for the vendor display services ---
    # Visibility is enforced per CALLING uid; with the runtime in-process the vendor
    # plug-in calls getPackageInfo() from THIS app's uid. Either form satisfies it:
    # the neutral action (preferred) or literal <package> names.
    queries = manifest.find("queries")
    has_neutral = False
    has_vendor_pkg = False
    if queries is not None:
        for act in queries.iter("action"):
            if _attr(act, "name") == NEUTRAL_VENDOR_ACTION:
                has_neutral = True
        for pkg in queries.iter("package"):
            nm = _attr(pkg, "name") or ""
            # The runtime/loader packages are a different concern (finding the
            # runtime at all); only a package outside those namespaces can be a
            # vendor display service.
            if nm and not nm.startswith(NON_VENDOR_PKG_PREFIXES):
                has_vendor_pkg = True
    if not has_neutral and not has_vendor_pkg:
        findings.append(Finding(
            INFO, "INV-11.9", rp, 1,
            "<queries> names neither the vendor-neutral display-service action nor any vendor "
            "package — Android 11+ enforces package visibility per CALLING uid, and "
            "an in-process runtime makes the vendor display-processor plug-in call "
            "PackageManager.getPackageInfo() from THIS app's uid. The runtime APK declaring the "
            "packages does not help; visibility does not inherit.",
            "Add to <queries> either <intent><action android:name=\""
            + NEUTRAL_VENDOR_ACTION +
            "\"/></intent> (preferred), or the vendor display-configuration + head-tracking "
            "package names the vendor documents. Without it the process aborts ~150 ms after "
            "plug-in load with a CheckJNI 'java_object == null' in GetObjectClass "
            "(INV-11.9; L7 / ADR-036 D5)."))

    # --- INV-11.7: a translucent window theme blends over the weave ---
    for el, what in [(app, "<application>")] + [(a, "<activity>") for a in app.iter("activity")]:
        theme = _attr(el, "theme") or ""
        if "translucent" in theme.lower():
            findings.append(Finding(
                WARN, "INV-11.7", rp, 1,
                f"{what} declares a translucent theme ({theme}) — anything drawn over the "
                "SurfaceView hole punch is alpha-blended onto the woven, per-subpixel "
                "interlaced pixels.",
                "Use an opaque theme and keep app chrome outside the weave rect."))

    # --- INV-11.1: fixed aspect ratio (activity attrs + the legacy meta-data) ---
    for md in app.iter("meta-data"):
        if _attr(md, "name") in ("android.max_aspect", "android.min_aspect"):
            findings.append(Finding(
                ERROR, "INV-11.1", rp, 1,
                f"{_attr(md, 'name')} meta-data pins the aspect ratio — the window manager "
                "letterboxes and scales (mCompatScale) to honour it.",
                "Remove it; a weaving app must accept whatever rect it is given."))

    activities = list(app.iter("activity"))
    if not activities:
        return
    for act in activities:
        name = _attr(act, "name") or "<activity>"

        # INV-11.1 — resizeable
        resizeable = _attr(act, "resizeableActivity")
        if resizeable is None:
            findings.append(Finding(
                ERROR, "INV-11.1", rp, 1,
                f"{name}: android:resizeableActivity is not declared.",
                'Declare android:resizeableActivity="true". A non-resizable activity is '
                "exactly what makes the window manager apply size-compat scaling "
                "(WindowState.mGlobalScale), which is invisible to the client and destroys "
                "the interlace."))
        elif resizeable.strip().lower() != "true":
            findings.append(Finding(
                ERROR, "INV-11.1", rp, 1,
                f"{name}: android:resizeableActivity={resizeable!r} — a non-resizable activity "
                "gets size-compat/letterbox scaling applied server-side, invisibly.",
                'Set android:resizeableActivity="true".'))

        # INV-11.1 — fixed orientation
        orientation = _attr(act, "screenOrientation")
        if orientation is not None and orientation.strip().lower() not in FREE_ORIENTATIONS:
            findings.append(Finding(
                ERROR, "INV-11.1", rp, 1,
                f"{name}: android:screenOrientation={orientation!r} pins the orientation — a "
                "fixed-orientation activity is letterboxed and compat-scaled on a panel whose "
                "orientation differs.",
                "Drop the attribute (or use unspecified/fullSensor/user) and adapt at runtime; "
                "the runtime + DP re-derive the weave axes per orientation."))

        # INV-11.1 — fixed aspect ratio
        for attr_name in ("maxAspectRatio", "minAspectRatio"):
            val = _attr(act, attr_name)
            if val is not None:
                findings.append(Finding(
                    ERROR, "INV-11.1", rp, 1,
                    f"{name}: android:{attr_name}={val!r} pins the aspect ratio — the window "
                    "manager letterboxes and scales to honour it.",
                    f"Remove android:{attr_name}."))

        # INV-11.8 — configChanges
        cfg = (_attr(act, "configChanges") or "").lower()
        declared = set(x.strip() for x in cfg.split("|") if x.strip())
        missing = [c for c in REQUIRED_CONFIG_CHANGES if c not in declared]
        if missing:
            findings.append(Finding(
                WARN, "INV-11.8", rp, 1,
                f"{name}: android:configChanges is missing {'|'.join(missing)} — the framework "
                "recreates the activity (and with it the NativeActivity thread, the OpenXR "
                "session and the display processor) on those changes.",
                'Declare android:configChanges="orientation|keyboardHidden|screenSize|'
                'screenLayout|smallestScreenSize|density|uiMode|navigation|keyboard|'
                'layoutDirection" and handle onConfigurationChanged instead.'))


def check_android(root: Path, findings: list) -> None:
    """§11 — Android pixel-exactness. No-ops entirely for non-Android apps."""
    manifests = [m for m in sorted(root.rglob("AndroidManifest.xml"))
                 if not is_excluded(m, root)]
    if not manifests:
        return  # Not an Android app — every check below is Android-only.

    for m in manifests:
        check_android_manifest(m, root, findings)

    # --- source-level checks ---
    files = []
    for path in iter_android_sources(root):
        try:
            files.append((path, strip_comments(path.read_text(encoding="utf-8", errors="replace"))))
        except OSError:
            continue

    for path, text in files:
        for regex, level, rule, msg, fix in ANDROID_SRC_PATTERNS:
            for mt in regex.finditer(text):
                line_no = text.count("\n", 0, mt.start()) + 1
                findings.append(Finding(level, rule, rel(path, root), line_no, msg, fix))

    # INV-11.3 / INV-11.5 are runtime invariants for _handle apps (the runtime owns
    # the VkSurfaceKHR, the swapchain and the present). They become APP rules only
    # for a present-owner — an XR_DXR_weave client that creates its own swapchain.
    owner_loc = None
    for path, text in files:
        mt = PRESENT_OWNER.search(text)
        if mt:
            owner_loc = (rel(path, root), text.count("\n", 0, mt.start()) + 1)
            break
    if not owner_loc:
        return
    p, ln = owner_loc
    if not any(HONOURS_EXTENT.search(t) for _, t in files):
        findings.append(Finding(
            INFO, "INV-11.3", p, ln,
            "App owns its own swapchain/present but never reads "
            "VkSurfaceCapabilitiesKHR::currentExtent.",
            "Size imageExtent from a freshly queried currentExtent on every create/recreate "
            "(and on every OUT_OF_DATE/SUBOPTIMAL). A mismatched extent is scaled at present "
            "time and the interlace is lost. Runtime reference: "
            "src/xrt/compositor/main/comp_target_swapchain.c select_extent()."))
    if not any(HONOURS_TRANSFORM.search(t) for _, t in files):
        findings.append(Finding(
            INFO, "INV-11.5", p, ln,
            "App owns its own swapchain/present but never references the buffer transform "
            "(getBufferTransformHint / preTransform / currentTransform).",
            "Pin preTransform to VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR (what the runtime does "
            "on Android, comp_target_swapchain.c) so the buffer scans out 1:1; otherwise the "
            "composer rotates + resamples it under you."))

def scan_manifests(root: Path, findings: list):
    manifests = [p for p in root.rglob("*.displayxr.json")
                 if not is_excluded(p, root)]
    if not manifests:
        findings.append(Finding(WARN, "INV-9.1", str(root), 1,
                                "No *.displayxr.json found — the app won't appear in any workspace launcher.",
                                "Add <exe_basename>.displayxr.json (sidecar next to the exe, or registered drop-in)."))
        return
    for m in manifests:
        validate_manifest(m, root, findings)


def dedupe(findings: list) -> list:
    """Collapse identical (level, rule, path, line, msg) findings — two alternates of one
    regex can match the same line and reporting it twice is pure noise."""
    seen = set()
    out = []
    for f in findings:
        key = (f.level, f.rule, f.path, f.line, f.msg)
        if key in seen:
            continue
        seen.add(key)
        out.append(f)
    return out


def print_findings(findings: list, root: Path) -> None:
    if not findings:
        # ASCII on purpose: a checkmark glyph dies with UnicodeEncodeError on
        # cp1252 Windows consoles, turning a CLEAN lint into exit 1.
        print(f"OK check_displayxr_app: no issues in {root}")
        return
    order = {ERROR: 0, WARN: 1, INFO: 2}
    findings.sort(key=lambda f: (order[f.level], f.rule, f.path, f.line))
    for f in findings:
        print(f"{f.level:5} {f.path}:{f.line}  [{f.rule}] {f.msg}")
        print(f"      fix: {f.fix}")


def lint_app(root: Path) -> list:
    """Every check, deduplicated. `root` is the app's source directory."""
    findings: list = []
    scan_sources(root, findings)
    scan_manifests(root, findings)
    check_mcp_pairing(root, findings)
    check_mcp_desktop_control(root, findings)
    check_manual_tracking_event(root, findings)
    check_mode_switch_easing(root, findings)
    check_views_change_realloc(root, findings)
    check_live_mode_table(root, findings)
    check_vk_frame_discipline(root, findings)
    check_android(root, findings)
    return dedupe(findings)


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description="Lint a DisplayXR app against the authoring invariants.")
    ap.add_argument("app_dir", nargs="?", help="App source directory to check.")
    ap.add_argument("--strict", action="store_true", help="Treat warnings as failures.")
    ap.add_argument("--list-rules", action="store_true", help="Print the rule catalog and exit.")
    ap.add_argument("--rules", metavar="ID[,ID...]",
                    help="Report only these rule ids (e.g. INV-2.10,INV-4.2); the exit code follows them.")
    args = ap.parse_args(argv)

    if args.list_rules:
        print(f"Rules (see {RULES_DOC}):\n")
        for rule, desc in RULES.items():
            print(f"  {rule:8} {desc}")
        return 0

    if not args.app_dir:
        ap.error("app_dir is required (or use --list-rules)")
    root = Path(args.app_dir).resolve()
    if not root.is_dir():
        print(f"error: {root} is not a directory", file=sys.stderr)
        return 2

    findings = lint_app(root)
    if args.rules:
        wanted = {r.strip() for r in args.rules.split(",") if r.strip()}
        unknown = sorted(wanted - set(RULES))
        if unknown:
            print(f"error: unknown rule id(s): {', '.join(unknown)} (see --list-rules)", file=sys.stderr)
            return 2
        findings = [f for f in findings if f.rule in wanted]
    print_findings(findings, root)

    n_err = sum(1 for f in findings if f.level == ERROR)
    n_warn = sum(1 for f in findings if f.level == WARN)
    if findings:
        print(f"\n{n_err} error(s), {n_warn} warning(s). See {RULES_DOC} for the full rules.")
    if n_err or (args.strict and n_warn):
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
