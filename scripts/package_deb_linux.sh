#!/bin/bash
# Package the Linux runtime build as a Debian package (.deb) — issue #781, Phase 1.
#
#   ./scripts/package_deb_linux.sh            # build (if needed) + stage + dpkg-deb
#   ./scripts/package_deb_linux.sh --no-build # fail instead of building
#
# Output: dist/displayxr-runtime_<ver>_amd64.deb
#
# Payload (installed layout — mirrors the CI-proven tarball's bin/ + sibling
# lib/ so displayxr-cli's `$ORIGIN/../lib` RUNPATH resolves exactly as it does
# in package_linux.sh):
#   /usr/lib/displayxr/bin/displayxr-cli
#   /usr/lib/displayxr/bin/displayxr-service             (out-of-process compositor, #1744)
#   /usr/lib/displayxr/bin/displayxr-tracking-host       (viewer-tracking provider host,
#       tracking-provider-discovery §4a: spawned + supervised by the service)
#   /usr/lib/displayxr/bin/displayxr-conversion-host     (conversion-provider satellite,
#       ADR-053 D5: spawned by the service from its own directory, one per provider)
#   /usr/lib/displayxr/lib/openxr_displayxr.so           (the HYBRID runtime: in-process
#       for ordinary apps, IPC to displayxr-service for XR_DXR_weave present-owners
#       and workspace controllers — the Windows/macOS shape)
#   /usr/lib/displayxr/lib/libVkLayer_DXR_queue_lock.so  (#902 / #2036: the Vulkan
#       layer the runtime injects at xrCreateVulkanInstanceKHR so the #868 repaint
#       can share the app's only graphics queue — tier 2; without it every VK app
#       on a single-graphics-queue GPU (Intel) runs with repaint OFF)
#   /usr/share/vulkan/explicit_layer.d/VkLayer_DXR_queue_lock.json
#       its manifest, on the loader's DEFAULT explicit-layer path (no env needed),
#       with an ABSOLUTE library_path so it does not depend on the manifest dir
#   /usr/share/vulkan/implicit_layer.d/VkLayer_DXR_queue_lock.json
#       #886: the SAME layer as an IMPLICIT layer for vulkan_enable1 apps (which
#       create their own VkInstance, so the runtime cannot inject it). Inert
#       unless DXR_VK_QUEUE_LOCK=1 is set (enable_environment);
#       DXR_VK_QUEUE_LOCK_DISABLE=1 vetoes it (disable_environment)
#   /usr/lib/displayxr/plugins/DisplayXR-SimDisplay.so   (built-in fallback DP)
#   /usr/lib/displayxr/plugins/200-sim-display.json      (its discovery manifest)
#   /usr/bin/displayxr-cli -> ../lib/displayxr/bin/displayxr-cli  (PATH symlink;
#       exec'd via the symlink, ld.so still takes $ORIGIN from the real target)
#   /usr/bin/displayxr-service -> ../lib/displayxr/bin/displayxr-service
#   /usr/lib/displayxr/bin/dxr-get                       (the catalog's install engine,
#       ADR-064 step 5: `displayxr-cli catalog` runs it, and starts it as root
#       through pkexec only because it is this root-owned file)
#   /usr/bin/dxr-get -> ../lib/displayxr/bin/dxr-get
#   /usr/lib/systemd/user/displayxr.socket + displayxr.service
#       systemd USER units (scripts/linux/systemd/): the socket is enabled for
#       every user (postinst: systemctl --global enable) and socket-activates
#       the service on the first client that dials it, so a user who never runs
#       a present-owner / workspace client never starts it; the service exits
#       30 s after its last client leaves (IPC_EXIT_WHEN_IDLE).
#   /usr/lib/displayxr/bin/displayxr-restart-service
#       restarts a RUNNING displayxr.service in every user manager (never starts
#       one). postinst runs it on every configure, so an upgrade does not leave
#       a live service on the old binaries refusing every new client at the
#       version gate. Sibling .debs that ship something the service loads (a
#       display processor, a provider) call it from their own postinst.
#   /usr/share/gnome-shell/extensions/window-geometry@displayxr.org/
#       the GNOME Shell extension from contrib/gnome-shell/ (window geometry for
#       windowed Wayland weaving; capture exclusion for transparency)
#   /usr/lib/displayxr/bin/displayxr-gnome-extension-enable
#   /etc/xdg/autostart/displayxr-gnome-extension-enable.desktop
#       enable the extension ONCE per user at their GNOME login, never over an
#       explicit opt-out (the script's header has the rules, and why a dconf
#       default alone would not reach most users)
#
#   /usr/lib/displayxr/bin/displayxr-dashboard          (the DXR Dashboard:
#       Avalonia / .NET 10, self-contained single file — no .NET runtime Depends;
#       it runs the displayxr-cli beside it)
#   /usr/bin/displayxr-dashboard -> ../lib/displayxr/bin/displayxr-dashboard
#   /usr/share/applications/displayxr-dashboard.desktop
#   /usr/share/icons/hicolor/<N>x<N>/apps/displayxr-dashboard.png (16..512)
#       (scripts/linux/dashboard/; the binary comes from
#       resolve_dashboard_bin.sh — CI's DashboardLinux artifact)
#
#   Provides the virtual package displayxr-window-geometry-publisher (what
#   consumers depend on) and Provides/Conflicts/Replaces the per-compositor
#   displayxr-window-geometry-publisher-gnome: exactly one installed package
#   may own the GNOME extension's D-Bus name, while a publisher for another
#   compositor (KWin, #1928) installs alongside
#   (docs/specs/runtime/wayland-window-geometry.md §4).
#
#   postinst writes /etc/xdg/openxr/1/active_runtime.json (the Khronos loader
#   well-known path — the Linux ActiveRuntime equivalent) pointing at the
#   installed runtime .so; postrm removes it (and restores any pre-existing
#   runtime it backed up).
#
# Net effect (design in #781): an installed box needs ZERO env vars —
#   * XR_RUNTIME_JSON        -> active_runtime.json (postinst)
#   * XRT_PLUGIN_SEARCH_PATH -> the runtime's built-in default plug-in dir
#                               /usr/lib/displayxr/plugins (loader searches it
#                               when the env is unset; target_plugin_loader.c)
#
# Build: `build_linux.sh --hybrid` (#1744). Until then the package shipped the
# in-process-only runtime and no service, so every XR_DXR_weave call on an
# installed box returned XR_ERROR_FEATURE_UNSUPPORTED ("the weave service is
# only available on the out-of-process (service) path") — the DisplayXR browser
# could not weave. The vendor (Leia SR) plug-in ships its own .deb; this package
# stays vendor-free (sim-display fallback).

set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
# Both overridable (inherited by the build_linux.sh call below): the .deb Docker
# test points BUILD_DIR at a container-local dir to avoid a stale host build/
# cache on the bind-mounted repo, while DIST_DIR stays on the mount so the .deb
# lands back on the host.
BUILD_DIR="${BUILD_DIR:-$ROOT/build}"
DIST_DIR="${DIST_DIR:-$ROOT/dist}"
# Ship a RELEASE runtime: matches the Release-built Leia plug-in (avoids a
# Debug/Release struct-layout skew across the plug-in↔runtime boundary — cube-hw
# finding C) and is the correct optimized artifact (Debug was 36 MB). Overridable.
export CMAKE_BUILD_TYPE="${CMAKE_BUILD_TYPE:-Release}"
export BUILD_DIR   # so the build_linux.sh child below uses the same tree + type

NO_BUILD=0
for arg in "$@"; do
    case "$arg" in
    --no-build) NO_BUILD=1 ;;
    *) echo "Unknown option: $arg (supported: --no-build)" >&2; exit 2 ;;
    esac
done

command -v dpkg-deb >/dev/null 2>&1 || {
    echo "error: dpkg-deb not found — run this on a Debian/Ubuntu host or in the" >&2
    echo "       ubuntu:22.04 container (see scripts/test_deb_linux.sh)." >&2
    exit 1
}

find_runtime() { find "$BUILD_DIR/src/xrt/targets/openxr" -maxdepth 1 -name "openxr_displayxr.so" -type f 2>/dev/null | head -1; }

if [ "$NO_BUILD" = 1 ]; then
    # Reuse an existing build — the caller guarantees it matches the current
    # checkout (e.g. a CI step that built immediately before). Fail if none.
    [ -n "$(find_runtime)" ] || {
        echo "error: --no-build set but no build under $BUILD_DIR (run scripts/build_linux.sh --no-test first)" >&2
        exit 1
    }
    echo "==> --no-build: reusing existing build under $BUILD_DIR (caller-guaranteed current)"
else
    # ALWAYS a clean build so the .deb bits match HEAD. Reusing a stale build/
    # from an earlier checkout would ship wrong code under a fresh `git describe`
    # version string — the silent correctness bug from the Suzhou Odyssey Track B
    # run (cube-hw finding A: 58039d4 bits shipped as 6afba6a → zero-config
    # discovery broke). --hybrid: the service + the hybrid runtime (#1744).
    echo "==> Clean build via build_linux.sh --hybrid --no-test (hybrid runtime + displayxr-service)"
    rm -rf "$BUILD_DIR"
    "$ROOT/scripts/build_linux.sh" --hybrid --no-test
fi

RUNTIME_SO="$(find_runtime)"
CLI_BIN="$(find "$BUILD_DIR/src/xrt/targets/cli" -maxdepth 1 -name displayxr-cli -type f | head -1)"
PLUGIN_SO="$(find "$BUILD_DIR/src/xrt/drivers" -name "DisplayXR-SimDisplay.so" -type f | head -1)"
# ADR-054 §2 clause 3: every component class ships its sim_* reference. Both
# decline at probe until their ENABLE setting is on (`displayxr-cli input set
# sim-input ENABLE 1` / `conv set sim-conversion ENABLE 1`), so shipping them
# changes nothing for a user: qwerty keeps the hand roles, no task moves.
SIMINPUT_SO="$(find "$BUILD_DIR/src/xrt/drivers" -name "DisplayXR-SimInput.so" -type f | head -1)"
SIMCONV_SO="$(find "$BUILD_DIR/src/xrt/drivers" -name "DisplayXR-SimConversion.so" -type f | head -1)"
# The gamepad input provider (evdev reader; on SteamOS, Steam Input's virtual
# pad). Presence-gated: inert with no pad attached. Optional, like the tarball.
GAMEPAD_SO="$(find "$BUILD_DIR/src/xrt/drivers" -name "DisplayXR-Gamepad.so" -type f 2>/dev/null | head -1 || true)"
# `|| true`: no targets/service dir at all in a non-service build; the check
# below turns that into the real error message.
SERVICE_BIN="$(find "$BUILD_DIR/src/xrt/targets/service" -maxdepth 1 -name displayxr-service -type f 2>/dev/null | head -1 || true)"
VKLAYER_SO="$(find "$BUILD_DIR/src/xrt/targets/vk_layer" -maxdepth 1 -name libVkLayer_DXR_queue_lock.so -type f 2>/dev/null | head -1 || true)"
# ADR-053 P2: the conversion-host satellite. The service spawns it from its
# own directory (one process per conversion-provider binary), so it ships
# beside displayxr-service.
HOST_BIN="$(find "$BUILD_DIR/src/xrt/targets" -maxdepth 2 -name displayxr-conversion-host -type f 2>/dev/null | head -1 || true)"
# Tracking-provider-discovery §4a: the viewer-tracking host, same rule.
TRACKHOST_BIN="$(find "$BUILD_DIR/src/xrt/targets" -maxdepth 2 -name displayxr-tracking-host -type f 2>/dev/null | head -1 || true)"
# ADR-064 step 5: the catalog's install engine. Optional at CMake time (it needs
# libcurl's headers, libcurl4-openssl-dev), required here.
DXRGET_BIN="$(find "$BUILD_DIR/src/xrt/targets/get" -maxdepth 1 -name dxr-get -type f 2>/dev/null | head -1 || true)"

for f in "$RUNTIME_SO" "$CLI_BIN" "$PLUGIN_SO"; do
    [ -n "$f" ] || { echo "error: missing build artifact (runtime/cli/plugin)" >&2; exit 1; }
done
# #2036: refuse a package without the queue-lock layer — its absence is silent
# at run time (the runtime retries without it and repaint just stays off).
[ -n "$VKLAYER_SO" ] || {
    echo "error: libVkLayer_DXR_queue_lock.so not built under $BUILD_DIR/src/xrt/targets/vk_layer" >&2
    echo "       (the .deb ships it, #2036)." >&2
    exit 1
}
[ -n "$DXRGET_BIN" ] || {
    echo "error: dxr-get not built under $BUILD_DIR/src/xrt/targets/get — the .deb ships it (ADR-064" >&2
    echo "       step 5). Install libcurl4-openssl-dev and rebuild (build_linux.sh --clean)." >&2
    exit 1
}
# A test-root-key build trusts a throwaway catalog key instead of the real ones
# (CMake DXR_GET_TEST_ROOT_KEY): it must never ship. Its banner text exists only
# in such a build.
if grep -aq "TEST ROOT KEY BUILD" "$DXRGET_BIN"; then
    echo "error: $DXRGET_BIN is a TEST ROOT KEY build of dxr-get — it must not ship." >&2
    echo "       Reconfigure with -UDXR_GET_TEST_ROOT_KEY and rebuild." >&2
    exit 1
fi
[ -n "$SERVICE_BIN" ] || {
    echo "error: displayxr-service not built — the .deb ships it (#1744). Build with" >&2
    echo "       scripts/build_linux.sh --hybrid (--no-build reuses whatever is in $BUILD_DIR)." >&2
    exit 1
}
[ -n "$HOST_BIN" ] || {
    echo "error: displayxr-conversion-host not built — the .deb ships it beside the service" >&2
    echo "       (ADR-053 P2). Build with scripts/build_linux.sh --hybrid." >&2
    exit 1
}
[ -n "$TRACKHOST_BIN" ] || {
    echo "error: displayxr-tracking-host not built — the .deb ships it beside the service" >&2
    echo "       (tracking-provider-discovery §4a). Build with scripts/build_linux.sh --hybrid." >&2
    exit 1
}
[ -n "$SIMINPUT_SO" ] && [ -n "$SIMCONV_SO" ] || {
    echo "error: DisplayXR-SimInput.so / DisplayXR-SimConversion.so not built under $BUILD_DIR/src/xrt/drivers" >&2
    echo "       (the .deb ships the reference provider of every class, ADR-054 §2 clause 3)." >&2
    exit 1
}
SIMCONV_PACK="$(dirname "$SIMCONV_SO")/sim-conversion.models.json"
[ -f "$SIMCONV_PACK" ] && [ -d "$(dirname "$SIMCONV_SO")/sim-conversion-blobs" ] || {
    echo "error: sim-conversion.models.json / sim-conversion-blobs not next to $SIMCONV_SO (ADR-053 P4 pack)." >&2
    exit 1
}

# The DXR Dashboard (src/dashboard): prebuilt (DXR_DASHBOARD_BIN), else
# published here when the .NET SDK is present; CI sets DXR_REQUIRE_DASHBOARD=1.
DASH_TMP="$(mktemp -d)"
trap 'rm -rf "$DASH_TMP"' EXIT
DASHBOARD_BIN="$("$ROOT/scripts/linux/dashboard/resolve_dashboard_bin.sh" "$DASH_TMP")"
DASH_SRC="$ROOT/scripts/linux/dashboard"

# The runtime must be the HYBRID one (#1744). An in-process-only .so has no IPC
# client, so present-owners silently lose XR_DXR_weave; an IPC-only one (plain
# --service) would push EVERY app through the service. The hybrid router's
# lifecycle log line is the marker that it is compiled in. (A here-string,
# not `echo | grep -q`: grep -q exits at the first match, the echo takes
# SIGPIPE, and under pipefail the pipeline then reports failure.)
RUNTIME_STRINGS="$(strings -a "$RUNTIME_SO" 2>/dev/null || true)"
if ! grep -q 'Hybrid mode: XR_DXR_weave present-owner' <<<"$RUNTIME_STRINGS"; then
    echo "error: $RUNTIME_SO is not the hybrid runtime (no present-owner IPC routing)." >&2
    echo "       Build with scripts/build_linux.sh --hybrid." >&2
    exit 1
fi
# #2355: the runtime must carry the qwerty driver. Without it nothing binds a
# pose source to the display head, so a legacy/hosted app's head sits at the
# display's static pose (0.1 m above STAGE, 1.5 m under LOCAL) and the legacy
# camera rig compiles out — silently: every app still starts. Its HMD reseed
# log line is the marker that drv_qwerty is linked in.
if ! grep -q 'qwerty: HMD pose reseeded' <<<"$RUNTIME_STRINGS"; then
    echo "error: $RUNTIME_SO has no qwerty driver (legacy apps would get a floor-level head, #2355)." >&2
    echo "       Build with scripts/build_linux.sh (qwerty is ON unless --no-qwerty)." >&2
    exit 1
fi

SYSTEMD_SRC="$ROOT/scripts/linux/systemd"
for f in displayxr.socket displayxr.service.in; do
    [ -f "$SYSTEMD_SRC/$f" ] || { echo "error: missing $SYSTEMD_SRC/$f (systemd user units)" >&2; exit 1; }
done

# The GNOME Shell extension is source, not a build artifact: ship it from the
# checkout. docs/specs/runtime/wayland-window-geometry.md §4 is the packaging
# contract this follows (system path, virtual-package trio, login notice).
EXT_UUID="window-geometry@displayxr.org"
EXT_SRC="$ROOT/contrib/gnome-shell/$EXT_UUID"
EXT_ENABLE="$ROOT/scripts/linux/displayxr-gnome-extension-enable"
# Both entry-point forms ship: extension.js is the GNOME 45+ ES module (the
# slot GNOME reads), extension-gnome42.js the GNOME 40-44 legacy one, lib.js
# the logic they share. The per-user login script materialises the legacy form
# on an older shell -- Ubuntu 22.04, which this .deb installs on, is GNOME 42.
EXT_FILES="extension.js extension-gnome42.js lib.js metadata.json"
for f in $EXT_FILES; do
    [ -f "$EXT_SRC/$f" ] || { echo "error: missing $EXT_SRC/$f (GNOME Shell extension payload)" >&2; exit 1; }
done
[ -f "$EXT_ENABLE" ] || { echo "error: missing $EXT_ENABLE" >&2; exit 1; }
RESTART_SVC="$ROOT/scripts/linux/displayxr-restart-service"
[ -f "$RESTART_SVC" ] || { echo "error: missing $RESTART_SVC" >&2; exit 1; }

# --- Version: what the binaries in $BUILD_DIR were BUILT as (#1790). ---------
# cmake/DisplayXRVersion.cmake derives it once per configure and writes it next
# to the build; the .deb is named after that, so the package version and the
# runtimeVersion the runtime reports cannot disagree. Already Debian-legal:
# v2.1.0 -> 2.1.0 ; v2.1.0-3-gabc123 -> 2.1.0+3.gabc123. A tree with
# uncommitted changes still gets +dirty (that is about the checkout NOW, which
# the configure-time stamp cannot know).
VERSION_FILE="$BUILD_DIR/displayxr-version.txt"
[ -f "$VERSION_FILE" ] || {
    echo "error: $VERSION_FILE missing -- the build predates #1790's version stamp; rebuild (drop --no-build)." >&2
    exit 1
}
ver_field() { sed -n "s/^$1=//p" "$VERSION_FILE"; }
RT_VERSION="$(ver_field DXR_RUNTIME_VERSION)"
RT_DESCRIBE="$(ver_field DXR_RUNTIME_VERSION_DESCRIBE)"
VERSION="$(ver_field DXR_RUNTIME_VERSION_PACKAGE)"
case "$VERSION" in
    [0-9]*.[0-9]*.[0-9]*) : ;;
    *) echo "error: $VERSION_FILE names no usable package version ('$VERSION')." >&2; exit 1 ;;
esac
if [ -n "$(git -C "$ROOT" status --porcelain --untracked-files=no 2>/dev/null)" ]; then
    VERSION="$VERSION+dirty"
fi
# The runtime itself must carry the describe the package is named after: a
# stale build dir (or a configure from another checkout) fails HERE rather
# than shipping a .deb whose name and runtimeVersion disagree.
if ! grep -qxF "$RT_DESCRIBE" <<<"$RUNTIME_STRINGS"; then
    echo "error: $RUNTIME_SO does not carry '$RT_DESCRIBE' (from $VERSION_FILE) -- stale build?" >&2
    exit 1
fi
echo "==> Version $VERSION (runtime reports $RT_VERSION, '$RT_DESCRIBE')"
# Derive the Debian arch from the build host so the label matches the binaries:
# x86 CI / release boxes -> amd64; an arm64 dev box (e.g. Apple-silicon colima)
# -> arm64. The runtime .deb targets whatever the build produced.
ARCH="$(dpkg --print-architecture 2>/dev/null || echo amd64)"
PKG="displayxr-runtime"

STAGE="$DIST_DIR/${PKG}_${VERSION}_${ARCH}"
echo "==> Staging $STAGE"
rm -rf "$STAGE"
mkdir -p "$STAGE/DEBIAN" \
         "$STAGE/usr/bin" \
         "$STAGE/usr/lib/displayxr/bin" \
         "$STAGE/usr/lib/displayxr/lib" \
         "$STAGE/usr/lib/displayxr/plugins" \
         "$STAGE/usr/share/vulkan/explicit_layer.d" \
         "$STAGE/usr/share/vulkan/implicit_layer.d" \
         "$STAGE/usr/share/gnome-shell/extensions/$EXT_UUID" \
         "$STAGE/usr/lib/systemd/user" \
         "$STAGE/etc/xdg/autostart"

install -m 0755 "$CLI_BIN"     "$STAGE/usr/lib/displayxr/bin/displayxr-cli"
install -m 0755 "$SERVICE_BIN" "$STAGE/usr/lib/displayxr/bin/displayxr-service"
install -m 0755 "$HOST_BIN"    "$STAGE/usr/lib/displayxr/bin/displayxr-conversion-host"
install -m 0755 "$TRACKHOST_BIN" "$STAGE/usr/lib/displayxr/bin/displayxr-tracking-host"
install -m 0755 "$DXRGET_BIN"  "$STAGE/usr/lib/displayxr/bin/dxr-get"
install -m 0644 "$RUNTIME_SO"  "$STAGE/usr/lib/displayxr/lib/openxr_displayxr.so"
install -m 0644 "$PLUGIN_SO"   "$STAGE/usr/lib/displayxr/plugins/DisplayXR-SimDisplay.so"
install -m 0644 "$SIMINPUT_SO" "$STAGE/usr/lib/displayxr/plugins/DisplayXR-SimInput.so"
install -m 0644 "$SIMCONV_SO"  "$STAGE/usr/lib/displayxr/plugins/DisplayXR-SimConversion.so"
if [ -n "$GAMEPAD_SO" ]; then
    install -m 0644 "$GAMEPAD_SO" "$STAGE/usr/lib/displayxr/plugins/DisplayXR-Gamepad.so"
    cat > "$STAGE/usr/lib/displayxr/plugins/150-gamepad-input-provider.json" <<EOF
{
    "file_format_version": "1.0",
    "plugin": {
        "id":           "gamepad",
        "display_name": "DisplayXR Gamepad",
        "vendor":       "DisplayXR",
        "version":      "$VERSION",
        "binary_path":  "/usr/lib/displayxr/plugins/DisplayXR-Gamepad.so",
        "probe_order":  150
    }
}
EOF
    chmod 0644 "$STAGE/usr/lib/displayxr/plugins/150-gamepad-input-provider.json"
else
    echo "note: DisplayXR-Gamepad.so not built — the .deb ships without the gamepad provider" >&2
fi
install -m 0644 "$SIMCONV_PACK" "$STAGE/usr/lib/displayxr/plugins/sim-conversion.models.json"
mkdir -p "$STAGE/usr/lib/displayxr/plugins/sim-conversion-blobs"
install -m 0644 "$(dirname "$SIMCONV_SO")/sim-conversion-blobs"/* "$STAGE/usr/lib/displayxr/plugins/sim-conversion-blobs/"
install -m 0644 "$VKLAYER_SO"  "$STAGE/usr/lib/displayxr/lib/libVkLayer_DXR_queue_lock.so"
# The dashboard sits beside displayxr-cli, which it resolves next to itself.
# Never strip it: the payload is appended to the ELF host.
if [ -n "$DASHBOARD_BIN" ]; then
    install -m 0755 "$DASHBOARD_BIN" "$STAGE/usr/lib/displayxr/bin/displayxr-dashboard"
    ln -s ../lib/displayxr/bin/displayxr-dashboard "$STAGE/usr/bin/displayxr-dashboard"
    mkdir -p "$STAGE/usr/share/applications"
    sed 's|@DASHBOARD_BIN@|/usr/lib/displayxr/bin/displayxr-dashboard|g' \
        "$DASH_SRC/displayxr-dashboard.desktop.in" >"$STAGE/usr/share/applications/displayxr-dashboard.desktop"
    chmod 0644 "$STAGE/usr/share/applications/displayxr-dashboard.desktop"
    # Every hicolor size the icon is drawn at (16..512), so menus and docks
    # never upscale or downscale one bitmap.
    for icon in "$DASH_SRC"/hicolor/*/apps/displayxr-dashboard.png; do
        size_dir="$(basename "$(dirname "$(dirname "$icon")")")"
        install -D -m 0644 "$icon" "$STAGE/usr/share/icons/hicolor/$size_dir/apps/displayxr-dashboard.png"
    done
fi
# PATH entry — relative symlink so it stays valid regardless of install root.
ln -s ../lib/displayxr/bin/displayxr-cli "$STAGE/usr/bin/displayxr-cli"
ln -s ../lib/displayxr/bin/displayxr-service "$STAGE/usr/bin/displayxr-service"
ln -s ../lib/displayxr/bin/dxr-get "$STAGE/usr/bin/dxr-get"

# --- systemd user units: socket-activated service (#1744) -------------------
# Why socket activation (vs. an always-on user service or an XDG autostart
# entry): the service owns a Vulkan device and the display processor, and most
# users never run a client that needs it. With the socket it costs nothing
# until a present-owner / workspace client dials
# $XDG_RUNTIME_DIR/displayxr_comp_ipc, and it exits when idle. It needs no
# terminal and no libsystemd: the service reads the LISTEN_FDS hand-off itself.
install -m 0644 "$SYSTEMD_SRC/displayxr.socket" "$STAGE/usr/lib/systemd/user/displayxr.socket"
sed 's|@SERVICE_BIN@|/usr/lib/displayxr/bin/displayxr-service|g' "$SYSTEMD_SRC/displayxr.service.in" \
    >"$STAGE/usr/lib/systemd/user/displayxr.service"
chmod 0644 "$STAGE/usr/lib/systemd/user/displayxr.service"
# The restart-on-upgrade helper: postinst below and sibling .debs' postinst.
install -m 0755 "$RESTART_SVC" "$STAGE/usr/lib/displayxr/bin/displayxr-restart-service"

# --- GNOME Shell extension + the per-user enable at login -------------------
for f in $EXT_FILES; do
    install -m 0644 "$EXT_SRC/$f" "$STAGE/usr/share/gnome-shell/extensions/$EXT_UUID/"
done
install -m 0755 "$EXT_ENABLE" "$STAGE/usr/lib/displayxr/bin/displayxr-gnome-extension-enable"
# Deliberately NOT a conffile (not in DEBIAN/conffiles): `apt remove` deletes it
# with the script it runs instead of leaving an entry behind (TryExec also
# guards a dangling one).
cat > "$STAGE/etc/xdg/autostart/displayxr-gnome-extension-enable.desktop" <<DESKTOP
[Desktop Entry]
Type=Application
Name=DisplayXR GNOME Shell extension
Comment=Enables the DisplayXR window-geometry extension once per user, never over an opt-out
Exec=/usr/lib/displayxr/bin/displayxr-gnome-extension-enable
TryExec=/usr/lib/displayxr/bin/displayxr-gnome-extension-enable
OnlyShowIn=GNOME;
NoDisplay=true
X-GNOME-Autostart-enabled=true
DESKTOP
chmod 0644 "$STAGE/etc/xdg/autostart/displayxr-gnome-extension-enable.desktop"

# --- Packaged display-processor discovery manifest -------------------------
# binary_path is fixed at the installed location, so we ship the manifest as a
# real dpkg-tracked file (removed on purge) rather than generating it in postinst.
cat > "$STAGE/usr/lib/displayxr/plugins/200-sim-display.json" <<EOF
{
    "file_format_version": "1.0",
    "plugin": {
        "id":           "sim-display",
        "display_name": "DXR Sim Display",
        "vendor":       "DisplayXR",
        "version":      "$VERSION",
        "binary_path":  "/usr/lib/displayxr/plugins/DisplayXR-SimDisplay.so",
        "probe_order":  200,
        "sandbox":      {}
    }
}
EOF
chmod 0644 "$STAGE/usr/lib/displayxr/plugins/200-sim-display.json"

# --- Reference input + conversion provider manifests (ADR-054 §2 clause 3) --
# The `-input-provider.json` / `-conversion-provider.json` suffixes route each
# manifest to its class loader. Shipped as dpkg-tracked files like the DP one;
# both providers stay inert until their ENABLE setting is on.
cat > "$STAGE/usr/lib/displayxr/plugins/200-sim-input-input-provider.json" <<EOF
{
    "file_format_version": "1.0",
    "plugin": {
        "id":           "sim-input",
        "display_name": "DXR Sim Input",
        "vendor":       "DisplayXR",
        "version":      "$VERSION",
        "binary_path":  "/usr/lib/displayxr/plugins/DisplayXR-SimInput.so",
        "probe_order":  200
    }
}
EOF
cat > "$STAGE/usr/lib/displayxr/plugins/250-sim-conversion-conversion-provider.json" <<EOF
{
    "file_format_version": "1.0",
    "plugin": {
        "id":           "sim-conversion",
        "display_name": "DXR Sim Conversion",
        "vendor":       "DisplayXR",
        "version":      "$VERSION",
        "binary_path":  "/usr/lib/displayxr/plugins/DisplayXR-SimConversion.so",
        "probe_order":  250,
        "packs":        ["/usr/lib/displayxr/plugins/sim-conversion.models.json"]
    }
}
EOF
chmod 0644 "$STAGE/usr/lib/displayxr/plugins/200-sim-input-input-provider.json" \
           "$STAGE/usr/lib/displayxr/plugins/250-sim-conversion-conversion-provider.json"

# --- VK_LAYER_DXR_queue_lock manifest (#902 / #2036) ------------------------
# Generated from the same template CMake uses (src/xrt/targets/vk_layer), with
# the ABSOLUTE installed path: /usr/share/vulkan/explicit_layer.d is on the
# loader's default search path, so every Vulkan process finds the layer with no
# env var. (Like the Windows ExplicitLayers key, it is EXPLICIT: nothing loads
# it unless enabled by name, which the runtime does for its own sessions only.)
VKLAYER_JSON_IN="$ROOT/src/xrt/targets/vk_layer/VkLayer_DXR_queue_lock.json.in"
[ -f "$VKLAYER_JSON_IN" ] || { echo "error: missing $VKLAYER_JSON_IN" >&2; exit 1; }
sed 's|@DXR_QL_LIBRARY_PATH@|/usr/lib/displayxr/lib/libVkLayer_DXR_queue_lock.so|' "$VKLAYER_JSON_IN" \
    >"$STAGE/usr/share/vulkan/explicit_layer.d/VkLayer_DXR_queue_lock.json"
chmod 0644 "$STAGE/usr/share/vulkan/explicit_layer.d/VkLayer_DXR_queue_lock.json"

# #886: its IMPLICIT twin — same name, same library — for vulkan_enable1 apps.
# The loader dedupes the two by name, so an enable2 session (runtime-injected,
# by name) and an enable1 app run with DXR_VK_QUEUE_LOCK=1 both get exactly one
# copy in the chain; without that env var the implicit manifest is inert
# (pinned by tests/tests_vk_queue_lock_activation.sh).
VKLAYER_IMPLICIT_JSON_IN="$ROOT/src/xrt/targets/vk_layer/VkLayer_DXR_queue_lock_implicit.json.in"
[ -f "$VKLAYER_IMPLICIT_JSON_IN" ] || { echo "error: missing $VKLAYER_IMPLICIT_JSON_IN" >&2; exit 1; }
sed 's|@DXR_QL_LIBRARY_PATH@|/usr/lib/displayxr/lib/libVkLayer_DXR_queue_lock.so|' "$VKLAYER_IMPLICIT_JSON_IN" \
    >"$STAGE/usr/share/vulkan/implicit_layer.d/VkLayer_DXR_queue_lock.json"
chmod 0644 "$STAGE/usr/share/vulkan/implicit_layer.d/VkLayer_DXR_queue_lock.json"

# --- Depends (#1656) ---------------------------------------------------------
# ONE .deb for Ubuntu 22.04, 24.04 and 26.04. Two things make that true, and
# both are checked here rather than trusted to the build host:
#
#   1. The glibc / libstdc++ floor is the BUILD host's. The release .deb is
#      built on the OLDEST supported release (the CI Deb job runs in an
#      ubuntu:22.04 container), and dpkg-shlibdeps turns the symbol versions
#      the binaries actually reference into versioned Depends — so a package
#      built on a newer host (a dev box, or a runner image bump) says
#      `libc6 (>= 2.38)` and apt REFUSES it on 22.04 instead of installing a
#      runtime that then fails at dlopen() (v2.19.1 shipped unversioned
#      `libc6` with a GLIBC_2.38 / GLIBCXX_3.4.31 floor).
#      DXR_DEB_MAX_GLIBC (CI sets 2.35 = Ubuntu 22.04) turns a floor above the
#      oldest release into a hard error at package time.
#   2. Every DT_NEEDED soname must be on STABLE_SONAMES: libraries whose
#      package name is the same on all three releases. A new system library
#      fails the build here — its package may be renamed on another release
#      (t64 transition, soname bumps), which would make the .deb uninstallable
#      there. Adding one is a claim about all three releases; CI's DebInstall
#      matrix (scripts/verify_deb_install_linux.sh) proves it.
#
# (libdbus-1-3: the #817 Wayland window-geometry provider. NOT
# libwayland-client0 — no wl_* symbol is referenced, so --as-needed drops
# -lwayland-client and libwayland-dev is a build-time-only dependency.)
STABLE_SONAMES=(
    libc.so.6 libm.so.6 libdl.so.2 libpthread.so.0 librt.so.1 ld-linux-x86-64.so.2
    libstdc++.so.6 libgcc_s.so.1
    libvulkan.so.1                  # libvulkan1
    libcjson.so.1                   # libcjson1
    libdbus-1.so.3                  # libdbus-1-3
    libudev.so.1                    # libudev1
    libX11.so.6 libX11-xcb.so.1     # libx11-6, libx11-xcb1
    libxcb.so.1 libxcb-randr.so.0   # libxcb1, libxcb-randr0
    libxcb-shape.so.0               # libxcb-shape0 (adopt-own-window input region, #2322)
    libXrandr.so.2                  # libxrandr2
    libwayland-client.so.0          # libwayland-client0 (move-sync frame tag, #1748)
    libcurl.so.4                    # dxr-get (ADR-064 step 5): libcurl4 on 22.04; libcurl4t64 on
                                    # 24.04 / 26.04 Provides `libcurl4 (= <version>)`, so the
                                    # versioned `libcurl4 (>= x)` dpkg-shlibdeps derives on 22.04
                                    # resolves on all three (DebInstall proves it)
)
# EVERY ELF the .deb installs (the staging block above) — one list, so a binary
# added there must be added here. It used to be assigned twice: the second
# assignment silently dropped the queue-lock layer from these checks, and the
# sim-input / sim-conversion plug-ins were never in it.
ELF_FILES=("$RUNTIME_SO" "$CLI_BIN" "$SERVICE_BIN" "$HOST_BIN" "$TRACKHOST_BIN" "$DXRGET_BIN" "$PLUGIN_SO"
    "$SIMINPUT_SO" "$SIMCONV_SO" "$VKLAYER_SO")
[ -z "$GAMEPAD_SO" ] || ELF_FILES+=("$GAMEPAD_SO")
# The dashboard's ELF host goes through the same checks (its DT_NEEDED are libc,
# libm, libstdc++, libgcc_s ...; .NET's host needs glibc >= 2.23). The Skia /
# HarfBuzz natives are INSIDE the single-file bundle, so neither objdump nor
# dpkg-shlibdeps sees them; what they load at run time (fontconfig, the X11
# client libraries Avalonia uses) is a desktop's, declared as Recommends below.
[ -z "$DASHBOARD_BIN" ] || ELF_FILES+=("$STAGE/usr/lib/displayxr/bin/displayxr-dashboard")

command -v dpkg-shlibdeps >/dev/null 2>&1 || {
    echo "error: dpkg-shlibdeps not found — install dpkg-dev." >&2
    exit 1
}

bad=""
for so in $(objdump -p "${ELF_FILES[@]}" | awk '/NEEDED/{print $2}' | sort -u); do
    ok=0
    for s in "${STABLE_SONAMES[@]}"; do [ "$so" = "$s" ] && ok=1 && break; done
    [ "$ok" = 1 ] || bad="$bad $so"
done
if [ -n "$bad" ]; then
    echo "error: DT_NEEDED on system libraries not known to share a package name across" >&2
    echo "       Ubuntu 22.04/24.04/26.04:$bad" >&2
    echo "       Drop the dependency, link it statically, or add it to STABLE_SONAMES once" >&2
    echo "       CI's DebInstall matrix proves the package exists under that name on all three." >&2
    exit 1
fi

# dpkg-shlibdeps wants a debian/control to read; give it a throwaway one. It
# resolves each soname through the linker search path and the owning package's
# shlibs/symbols files, so the result carries real version floors.
SHLIBS_TMP="$(mktemp -d)"
mkdir -p "$SHLIBS_TMP/debian"
printf 'Source: %s\n\nPackage: %s\nArchitecture: any\n' "$PKG" "$PKG" >"$SHLIBS_TMP/debian/control"
DEPENDS="$(cd "$SHLIBS_TMP" && dpkg-shlibdeps -O "${ELF_FILES[@]}" | sed -n 's/^shlibs:Depends=//p')"
rm -rf "$SHLIBS_TMP"
[ -n "$DEPENDS" ] || { echo "error: dpkg-shlibdeps produced no Depends." >&2; exit 1; }
# The Leia SR runtime bundles copies of common .so's under /opt/leiasr/lib; on
# an SR box whose linker path reaches them, the owner would come out as
# leiasr-runtime. The runtime .deb must NEVER Depend on the commercial SR
# package (cube-hw finding B).
if echo "$DEPENDS" | grep -q leiasr; then
    echo "error: Depends names the vendor SR package: $DEPENDS" >&2
    echo "       (an SR runtime's bundled lib shadowed a system one on this host's linker path)" >&2
    exit 1
fi
echo "==> Depends: $DEPENDS"

GLIBC_FLOOR="$(objdump -T "${ELF_FILES[@]}" | grep -o 'GLIBC_[0-9.]*' | sed 's/GLIBC_//' | sort -uV | tail -1)"
GLIBCXX_FLOOR="$(objdump -T "${ELF_FILES[@]}" | grep -o 'GLIBCXX_[0-9.]*' | sed 's/GLIBCXX_//' | sort -uV | tail -1)"
echo "==> glibc floor: GLIBC_$GLIBC_FLOOR, GLIBCXX_$GLIBCXX_FLOOR"
if [ -n "${DXR_DEB_MAX_GLIBC:-}" ] &&
    [ "$(printf '%s\n%s\n' "$GLIBC_FLOOR" "$DXR_DEB_MAX_GLIBC" | sort -V | tail -1)" != "$DXR_DEB_MAX_GLIBC" ]; then
    echo "error: the binaries need GLIBC_$GLIBC_FLOOR, above DXR_DEB_MAX_GLIBC=$DXR_DEB_MAX_GLIBC" >&2
    echo "       (the oldest supported release). Build the .deb on that release." >&2
    exit 1
fi

# The runtime must link libdbus-1: it is the Wayland window-geometry provider
# (#817) that consumes the GNOME Shell extension this package ships. It is an
# OPTIONAL CMake dependency, so a build host without libdbus-1-dev silently
# drops the provider and libdbus-1-3 with it — v2.17.1 shipped exactly that
# (Depends had no libdbus-1-3; fixed in CI by #1565). Refuse such a package here
# rather than rely on every build host's apt line. (PipeWire is deliberately
# absent: the desktop capture lives in the vendor plug-in, not the runtime.)
# (Captured first: `objdump | grep -q` under pipefail can fail on SIGPIPE.)
RUNTIME_NEEDED="$(objdump -p "$RUNTIME_SO" 2>/dev/null | awk '/NEEDED/{print $2}')"
if ! echo "$RUNTIME_NEEDED" | grep -qx 'libdbus-1.so.3'; then
    echo "error: $RUNTIME_SO does not link libdbus-1 — the Wayland window-geometry provider" >&2
    echo "       was compiled out. Install libdbus-1-dev and rebuild." >&2
    exit 1
fi

# The runtime must carry the native-Wayland present path. Unlike libdbus this
# cannot be checked with NEEDED: the path makes no libwayland-client call (the
# app owns the Wayland connection; the runtime only calls
# vkCreateWaylandSurfaceKHR), so the linker rightly drops that library and the
# package correctly has no libwayland Depends. What proves the path is compiled
# in is the extension it advertises and the VkInstance extension it requests.
"$ROOT/scripts/check_linux_runtime_wayland.sh" "$RUNTIME_SO" || exit 1

INSTALLED_KB="$(du -sk "$STAGE/usr" | cut -f1)"

# The dashboard's GUI needs (loaded by the bundled natives / Avalonia.X11 at
# window creation, never by `--version`): fontconfig for Skia, and the X11
# client libraries. Recommends, not Depends: the runtime works without the
# dashboard, and every desktop has them. Names checked on every supported
# release by verify_deb_install_linux.sh.
RECOMMENDS=""
[ -z "$DASHBOARD_BIN" ] || RECOMMENDS="libfontconfig1, libice6, libsm6, libx11-6, libxcursor1, libxi6, libxrandr2"

# --- control ---------------------------------------------------------------
cat > "$STAGE/DEBIAN/control" <<EOF
Package: $PKG
Version: $VERSION
Section: libs
Priority: optional
Architecture: $ARCH
Depends: $DEPENDS
${RECOMMENDS:+Recommends: $RECOMMENDS
}Provides: displayxr-window-geometry-publisher, displayxr-window-geometry-publisher-gnome
Conflicts: displayxr-window-geometry-publisher-gnome
Replaces: displayxr-window-geometry-publisher-gnome
Installed-Size: $INSTALLED_KB
Maintainer: The DisplayXR Project <noreply@displayxr.dev>
Homepage: https://github.com/DisplayXR/displayxr-runtime
Description: DisplayXR OpenXR runtime for 3D displays (sim-display)
 Lightweight standalone OpenXR runtime purpose-built for 3D displays. This
 package ships the runtime, the displayxr-service out-of-process compositor,
 the displayxr-cli diagnostic tool, the DXR Dashboard (displays,
 windows, components and performance settings, over displayxr-cli), and the
 vendor-neutral sim-display display processor as the built-in fallback.
 .
 After install the box needs no environment variables: the OpenXR ActiveRuntime
 is registered at /etc/xdg/openxr/1/active_runtime.json and the runtime's
 built-in plug-in dir (/usr/lib/displayxr/plugins) is searched automatically.
 .
 A vendor display plug-in (e.g. Leia SR) installs alongside with a lower
 probe_order and claims the display automatically when present; otherwise
 sim-display drives apps.
 .
 Ordinary apps run in-process. Apps that need the out-of-process path (the
 XR_DXR_weave present-owners such as the DisplayXR browser, and workspace
 controllers) connect to displayxr-service, which a systemd user socket
 (displayxr.socket, enabled for every user) starts on demand; it exits when
 its last client leaves.
 .
 It also installs the GNOME Shell extension window-geometry@displayxr.org,
 which windowed weaving under Wayland and transparent apps on a 3D panel both
 need. It is enabled for each user at their next GNOME login, except for a
 user who has disabled it, and takes effect from that login.
EOF

# --- maintainer scripts ----------------------------------------------------
cat > "$STAGE/DEBIAN/postinst" <<'EOF'
#!/bin/sh
# Register DisplayXR as the OpenXR ActiveRuntime (the XR_RUNTIME_JSON dev env's
# installed replacement). Well-known Khronos loader path on Linux.
set -e

CONF_DIR="/etc/xdg/openxr/1"
ACTIVE="$CONF_DIR/active_runtime.json"
BACKUP="$ACTIVE.pre-displayxr.bak"
LIB="/usr/lib/displayxr/lib/openxr_displayxr.so"

# Run `systemctl --user <args>` in every user manager running right now
# (--machine=USER@ needs systemd >= 248; Ubuntu 22.04 has 249). Never fails.
dxr_each_user_manager() {
    command -v loginctl >/dev/null 2>&1 || return 0
    for dxr_user in $(loginctl list-users --no-legend 2>/dev/null | awk '{print $2}'); do
        dxr_uid="$(id -u "$dxr_user" 2>/dev/null)" || continue
        [ -d "/run/user/$dxr_uid/systemd" ] || continue
        timeout 10 systemctl --user --machine="$dxr_user@" "$@" >/dev/null 2>&1 || true
    done
}

case "$1" in
configure)
    mkdir -p "$CONF_DIR"
    # Preserve a pre-existing non-DisplayXR runtime so uninstall can restore it.
    if [ -f "$ACTIVE" ] && ! grep -q "openxr_displayxr.so" "$ACTIVE" 2>/dev/null; then
        cp -a "$ACTIVE" "$BACKUP" || true
        echo "displayxr-runtime: backed up existing OpenXR active runtime to $BACKUP"
    fi
    cat > "$ACTIVE" <<JSON
{
    "file_format_version": "1.0.0",
    "runtime": {
        "name": "DisplayXR",
        "library_path": "$LIB"
    }
}
JSON
    echo "displayxr-runtime: OpenXR ActiveRuntime -> $ACTIVE"
    echo "displayxr-runtime: verify with  displayxr-cli selftest"

    # displayxr-service (#1744): enable the socket for every user (a symlink
    # under /etc/systemd/user — works offline), then start it in the user
    # managers already running so nobody has to log out first. Best effort
    # throughout: a box without systemd (a container) just has no socket, and
    # clients then stay in-process.
    if command -v systemctl >/dev/null 2>&1; then
        systemctl --global enable displayxr.socket >/dev/null 2>&1 || true
        dxr_each_user_manager daemon-reload
        dxr_each_user_manager start displayxr.socket
        # An upgrade replaced the binaries under a service that may be RUNNING
        # (a live client keeps it from going idle): it would keep serving the
        # old version and refuse every new client at the version gate. Restart
        # the running ones; never start one that is not (socket activation
        # brings up the new binary on first use).
        /usr/lib/displayxr/bin/displayxr-restart-service try-restart || true
        echo "displayxr-runtime: displayxr-service is socket-activated per user (displayxr.socket)"
        echo "  check with  systemctl --user status displayxr.socket"
    fi
    # Required notice (wayland-window-geometry.md §4): until the user logs in
    # again the extension is absent and every consumer silently falls back
    # (display-scoped weaving, silhouette transparency).
    echo ""
    echo "displayxr-runtime: GNOME Shell extension window-geometry@displayxr.org installed"
    echo "  in /usr/share/gnome-shell/extensions/. It is enabled for every user at their"
    echo "  next GNOME login, except a user who has disabled it. It takes effect only"
    echo "  after you LOG OUT AND BACK IN: a Wayland session cannot reload GNOME Shell,"
    echo "  and the same applies when this package updates the extension."
    echo "  To turn it back on after disabling it:"
    echo "      gnome-extensions enable window-geometry@displayxr.org"
    ;;
esac

exit 0
EOF

cat > "$STAGE/DEBIAN/postrm" <<'EOF'
#!/bin/sh
# Undo the ActiveRuntime registration our postinst wrote (only if it still
# points at us), restoring any runtime we backed up.
set -e

CONF_DIR="/etc/xdg/openxr/1"
ACTIVE="$CONF_DIR/active_runtime.json"
BACKUP="$ACTIVE.pre-displayxr.bak"

case "$1" in
remove|purge|upgrade|deconfigure)
    if [ -f "$ACTIVE" ] && grep -q "openxr_displayxr.so" "$ACTIVE" 2>/dev/null; then
        rm -f "$ACTIVE"
        if [ -f "$BACKUP" ]; then
            mv "$BACKUP" "$ACTIVE"
            echo "displayxr-runtime: restored previous OpenXR active runtime"
        fi
    fi
    ;;
esac

exit 0
EOF

cat > "$STAGE/DEBIAN/prerm" <<'EOF'
#!/bin/sh
# Before the unit files go away: stop displayxr-service in running user
# sessions and drop the global enablement (#1744). NOT on upgrade: postinst
# restarts a running service once the new binaries are in place (the
# displayxr-restart-service helper). Leaving it running on the old binaries
# is not an option: the version gate refuses every client of the new version
# for as long as any old client keeps it from going idle.
set -e

# Run `systemctl --user <args>` in every user manager running right now
# (--machine=USER@ needs systemd >= 248; Ubuntu 22.04 has 249). Never fails.
dxr_each_user_manager() {
    command -v loginctl >/dev/null 2>&1 || return 0
    for dxr_user in $(loginctl list-users --no-legend 2>/dev/null | awk '{print $2}'); do
        dxr_uid="$(id -u "$dxr_user" 2>/dev/null)" || continue
        [ -d "/run/user/$dxr_uid/systemd" ] || continue
        timeout 10 systemctl --user --machine="$dxr_user@" "$@" >/dev/null 2>&1 || true
    done
}

case "$1" in
remove|deconfigure)
    if command -v systemctl >/dev/null 2>&1; then
        dxr_each_user_manager stop displayxr.socket displayxr.service
        systemctl --global disable displayxr.socket >/dev/null 2>&1 || true
    fi
    ;;
esac

exit 0
EOF

chmod 0755 "$STAGE/DEBIAN/postinst" "$STAGE/DEBIAN/postrm" "$STAGE/DEBIAN/prerm"

# --- build the .deb --------------------------------------------------------
mkdir -p "$DIST_DIR"
DEB="$DIST_DIR/${PKG}_${VERSION}_${ARCH}.deb"
# fakeroot so the payload is owned root:root inside the archive even when built
# unprivileged (dpkg-deb warns otherwise); fall back to plain build if absent.
if command -v fakeroot >/dev/null 2>&1; then
    fakeroot dpkg-deb --build --root-owner-group "$STAGE" "$DEB"
else
    dpkg-deb --build --root-owner-group "$STAGE" "$DEB"
fi

echo ""
echo "==> $DEB"
dpkg-deb --info "$DEB" | sed 's/^/    /'
echo "    --- contents ---"
dpkg-deb --contents "$DEB" | sed 's/^/    /'
