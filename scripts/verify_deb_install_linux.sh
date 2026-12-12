#!/usr/bin/env bash
# Copyright 2026, DisplayXR
# SPDX-License-Identifier: BSL-1.0
#
# Install-verify the runtime .deb on a CLEAN Ubuntu release (#1656). Run it as
# root inside a pristine ubuntu:<release> container — CI's DebInstall job does
# this for 22.04, 24.04 and 26.04; locally:
#
#   docker run --rm -v "$PWD:/w" -w /w ubuntu:22.04 \
#     ./scripts/verify_deb_install_linux.sh dist/displayxr-runtime_*_amd64.deb \
#                                           [dist/displayxr-runtime-linux-*.tar.gz]
#
# Fails if:
#   * apt cannot resolve the package's Depends from that release's archive
#     (installed with --no-install-recommends: Depends alone must be enough —
#     an unknown package name or an unsatisfiable floor such as
#     `libc6 (>= 2.38)` on 22.04 fails here);
#   * a Depends / Recommends / Suggests name does not exist on that release;
#   * `ldd -r` on any installed ELF reports a missing library, symbol or symbol
#     version (a glibc / libstdc++ floor above the release);
#   * `displayxr-cli selftest` fails with NO DisplayXR env vars set: it loads
#     the installed runtime's in-process instance + the packaged sim-display
#     plug-in through the default discovery path — no GPU, window or display;
#   * displayxr-service (#1744) or its systemd user units are missing, or the
#     installed service fails the headless smoke (scripts/smoke_service_linux.sh):
#     detached start with no terminal, an IPC handshake, clean SIGTERM,
#     stale-socket recovery, and socket activation + exit-when-idle.
#   * an upgrade (a reinstall over itself, maintainer scripts run for real
#     against a recording fake systemctl) does not try-restart a RUNNING user
#     displayxr.service, or acts on one that is not running, or prerm stops
#     it on upgrade (scripts/linux/test_restart_service.sh covers the helper);
#   * VK_LAYER_DXR_queue_lock (#2036) is not installed: its manifest must sit
#     in /usr/share/vulkan/explicit_layer.d with an absolute library_path to the
#     installed .so, and `displayxr-cli info` must report it reachable;
#   * the DXR Dashboard is missing (binary, PATH symlink, menu entry,
#     icon) or `displayxr-dashboard --version` fails: the self-contained .NET
#     host must start on the release with no .NET runtime, no ICU and no display
#     server (`--version` exits before any window is created).
#
# With the optional tarball (scripts/package_linux.sh), its ELFs are also checked with
# `ldd -r`, but only for symbol-VERSION errors (the glibc-floor class): the
# tarball has no dependency metadata, so a library its user has not installed
# is not a packaging defect.
set -euo pipefail

[ "$#" -ge 1 ] || { echo "usage: $0 <displayxr-runtime.deb> [displayxr-runtime-linux.tar.gz]" >&2; exit 2; }
[ "$(id -u)" = 0 ] || { echo "error: run as root in a throwaway container." >&2; exit 2; }

DEB="$(readlink -f "$1")"
TARBALL="${2:+$(readlink -f "$2")}"
. /etc/os-release
echo "==> $PRETTY_NAME: installing ${DEB##*/}"

export DEBIAN_FRONTEND=noninteractive
apt-get update -qq
apt-get install -y -qq --no-install-recommends "$DEB"

PKG=displayxr-runtime
dpkg-query -W -f='==> installed ${Package} ${Version}\n    Depends: ${Depends}\n' "$PKG"

fail=0

# Every Depends / Recommends / Suggests alternative must name a real package
# here (apt already proved Depends; this also covers the optional fields).
for field in Depends Recommends Suggests; do
    for p in $(dpkg-query -W -f="\${$field}" "$PKG" | tr ',|' '\n\n' | sed 's/(.*)//; s/:any//; s/ //g' | sed '/^$/d'); do
        if apt-cache show "$p" >/dev/null 2>&1; then
            echo "    $field $p: available"
        else
            echo "error: $field '$p' does not exist on $PRETTY_NAME." >&2
            fail=1
        fi
    done
done

# ldd -r on every ELF the package installed (found by content, so a newly
# shipped binary is covered without editing this list).
elf_files() {
    local f
    for f in "$@"; do
        [ -f "$f" ] && [ ! -L "$f" ] || continue
        [ "$(head -c 4 "$f" | od -An -c | tr -d ' ')" = '177ELF' ] && echo "$f"
    done
}
mapfile -t ELFS < <(elf_files $(dpkg -L "$PKG"))
[ "${#ELFS[@]}" -ge 3 ] || { echo "error: expected >= 3 ELF files in $PKG, found ${#ELFS[@]}." >&2; exit 1; }
for elf in "${ELFS[@]}"; do
    out="$(ldd -r "$elf" 2>&1)" || true
    if grep -E 'not found|undefined symbol' <<<"$out"; then
        echo "error: unresolved dependency in $elf" >&2
        fail=1
    else
        echo "    ldd -r $elf: ok"
    fi
done

# ADR-064 step 5: the catalog's install engine is installed root-owned, runs,
# and reads the receipt store without a network (`list --installed`).
echo "=== dxr-get (catalog install engine) ==="
for f in /usr/lib/displayxr/bin/dxr-get /usr/bin/dxr-get; do
    [ -x "$f" ] || { echo "error: $f missing or not executable" >&2; fail=1; }
done
if [ "$(stat -L -c '%u %a' /usr/lib/displayxr/bin/dxr-get 2>/dev/null)" != "0 755" ]; then
    echo "error: /usr/lib/displayxr/bin/dxr-get is not root-owned 0755 (displayxr-cli catalog would not elevate it)" >&2
    fail=1
fi
dxr-get --help >/dev/null 2>&1 || { echo "error: dxr-get --help failed on $PRETTY_NAME" >&2; fail=1; }
dxr-get list --installed --json || { echo "error: dxr-get list --installed failed on $PRETTY_NAME" >&2; fail=1; }

echo "=== displayxr-cli selftest (env-free, sim-display) ==="
unset XR_RUNTIME_JSON XRT_PLUGIN_SEARCH_PATH
displayxr-cli info || fail=1
displayxr-cli selftest || { echo "error: displayxr-cli selftest failed on $PRETTY_NAME." >&2; fail=1; }

# #1790: the installed runtime reports (xrGetInstanceProperties runtimeVersion,
# printed by `info`) the version the package is named after -- X.Y.Z, or the
# X.Y.Z of X.Y.Z+<n>.g<sha>. Every .deb before this reported 1.6.0 inside a
# 2.x package, and apps gate features on that number.
deb_ver="$(dpkg-query -W -f='${Version}' "$PKG")"
info_out="$(displayxr-cli info 2>/dev/null || true)"
rt_ver="$(sed -n 's/^[[:space:]]*version:[[:space:]]*//p' <<<"$info_out")"
rt_ver="${rt_ver%%$'\n'*}"
if [ -n "$rt_ver" ] && { [ "$deb_ver" = "$rt_ver" ] || [ "${deb_ver#"$rt_ver"+}" != "$deb_ver" ]; }; then
    echo "    runtime reports $rt_ver, package is $deb_ver: ok"
else
    echo "error: the installed runtime reports version '$rt_ver' but the package is $deb_ver (#1790)." >&2
    fail=1
fi

# --- VK_LAYER_DXR_queue_lock (#902 / #2036) ----------------------------------
# Without it the #868 repaint is OFF for every Vulkan app on a single-graphics-
# queue GPU (Intel), silently: the runtime retries instance creation without the
# layer and logs "#902: ... not found by the Vulkan loader". No GPU / vulkaninfo
# here, so check what the loader would read: the manifest on its default path,
# naming the layer, with an absolute library_path to the installed .so (ldd -r
# above already covered the .so itself) — then that displayxr-cli's own probe,
# which walks the same loader search path, reports it reachable. Informational
# in selftest; a FAIL here, because shipping it is this package's job.
echo "=== VK_LAYER_DXR_queue_lock: manifest + library ==="
QL_JSON=/usr/share/vulkan/explicit_layer.d/VkLayer_DXR_queue_lock.json
QL_SO=/usr/lib/displayxr/lib/libVkLayer_DXR_queue_lock.so
if [ ! -f "$QL_JSON" ]; then
    echo "error: $QL_JSON not installed" >&2
    fail=1
else
    grep -q '"name": *"VK_LAYER_DXR_queue_lock"' "$QL_JSON" ||
        { echo "error: $QL_JSON does not name VK_LAYER_DXR_queue_lock" >&2; fail=1; }
    QL_LIB="$(sed -n 's/.*"library_path": *"\([^"]*\)".*/\1/p' "$QL_JSON")"
    [ "$QL_LIB" = "$QL_SO" ] ||
        { echo "error: $QL_JSON library_path is '$QL_LIB', expected $QL_SO" >&2; fail=1; }
    [ -f "$QL_SO" ] || { echo "error: $QL_SO not installed" >&2; fail=1; }
fi
# #886: the implicit twin (vulkan_enable1 apps, opt-in with DXR_VK_QUEUE_LOCK=1).
# Same name and library as the explicit one; it MUST carry the enable_environment
# gate — an ungated implicit layer would load into every Vulkan process on the box.
QL_IJSON=/usr/share/vulkan/implicit_layer.d/VkLayer_DXR_queue_lock.json
if [ ! -f "$QL_IJSON" ]; then
    echo "error: $QL_IJSON not installed" >&2
    fail=1
else
    grep -q '"name": *"VK_LAYER_DXR_queue_lock"' "$QL_IJSON" ||
        { echo "error: $QL_IJSON does not name VK_LAYER_DXR_queue_lock" >&2; fail=1; }
    QL_ILIB="$(sed -n 's/.*"library_path": *"\([^"]*\)".*/\1/p' "$QL_IJSON")"
    [ "$QL_ILIB" = "$QL_SO" ] ||
        { echo "error: $QL_IJSON library_path is '$QL_ILIB', expected $QL_SO" >&2; fail=1; }
    grep -A2 '"enable_environment"' "$QL_IJSON" | grep -q '"DXR_VK_QUEUE_LOCK": *"1"' ||
        { echo "error: $QL_IJSON is not gated by enable_environment DXR_VK_QUEUE_LOCK=1" >&2; fail=1; }
    grep -A2 '"disable_environment"' "$QL_IJSON" | grep -q '"DXR_VK_QUEUE_LOCK_DISABLE"' ||
        { echo "error: $QL_IJSON has no disable_environment DXR_VK_QUEUE_LOCK_DISABLE" >&2; fail=1; }
fi
out="$(displayxr-cli info 2>&1 || true)"
if grep -qF "VK_LAYER_DXR_queue_lock implicit twin reachable ($QL_SO), opt-in DXR_VK_QUEUE_LOCK=1" <<<"$out"; then
    echo "    displayxr-cli: implicit twin reachable, opt-in DXR_VK_QUEUE_LOCK=1"
else
    grep -A5 'VK late-weave repaint' <<<"$out" >&2 || true
    echo "error: displayxr-cli info does not report the implicit queue-lock manifest reachable at $QL_SO" >&2
    fail=1
fi
if grep -qF "VK_LAYER_DXR_queue_lock reachable ($QL_SO)" <<<"$out"; then
    echo "    displayxr-cli: VK_LAYER_DXR_queue_lock reachable ($QL_SO)"
else
    grep -A3 'VK late-weave repaint' <<<"$out" >&2 || true
    echo "error: displayxr-cli info does not report the queue-lock layer reachable at $QL_SO" >&2
    fail=1
fi

# --- displayxr-service (#1744) ----------------------------------------------
# Shipped since the .deb stopped being in-process-only: without it an
# XR_DXR_weave present-owner (the DisplayXR browser) cannot weave at all.
echo "=== displayxr-service: payload + systemd user units"
SVC=/usr/lib/displayxr/bin/displayxr-service
UNIT_DIR=/usr/lib/systemd/user
[ -x "$SVC" ] || { echo "error: $SVC not installed" >&2; fail=1; }
[ "$(readlink -f /usr/bin/displayxr-service 2>/dev/null)" = "$SVC" ] ||
    { echo "error: /usr/bin/displayxr-service does not resolve to $SVC" >&2; fail=1; }
for u in displayxr.socket displayxr.service; do
    [ -f "$UNIT_DIR/$u" ] || { echo "error: $UNIT_DIR/$u not installed" >&2; fail=1; }
done
# The unit must start the binary the package installed, on the path clients
# dial ($XDG_RUNTIME_DIR/displayxr_comp_ipc = XRT_IPC_MSG_SOCK_FILENAME).
grep -qx "ExecStart=$SVC" "$UNIT_DIR/displayxr.service" 2>/dev/null ||
    { echo "error: displayxr.service ExecStart is not $SVC" >&2; fail=1; }
grep -qx 'ListenStream=%t/displayxr_comp_ipc' "$UNIT_DIR/displayxr.socket" 2>/dev/null ||
    { echo "error: displayxr.socket does not listen on %t/displayxr_comp_ipc" >&2; fail=1; }
[ "$fail" = 0 ] && echo "    service + units installed"

echo "=== displayxr-service: headless smoke (installed binaries, sim-display)"
"$(dirname "$(readlink -f "$0")")/smoke_service_linux.sh" ||
    { echo "error: displayxr-service smoke failed on $PRETTY_NAME." >&2; fail=1; }

# --- an upgrade restarts a RUNNING user displayxr.service ---------------------
# A service already running when the package is upgraded keeps the old
# binaries mapped and refuses every new-version client at the version gate.
# postinst must try-restart it in every user manager (and never start one that
# is not running). A container has no user systemd, so this runs the INSTALLED
# postinst + helper for real against a recording fake systemctl / loginctl: a
# reinstall of the same .deb takes dpkg's upgrade path (prerm upgrade ->
# postinst configure <old-version>).
echo "=== upgrade: postinst restarts a running user displayxr.service"
RESTART=/usr/lib/displayxr/bin/displayxr-restart-service
if [ ! -x "$RESTART" ]; then
    echo "error: $RESTART not installed" >&2
    fail=1
else
    "$(dirname "$(readlink -f "$0")")/linux/test_restart_service.sh" "$RESTART" ||
        { echo "error: displayxr-restart-service unit checks failed" >&2; fail=1; }
    UPG="$(mktemp -d)"
    useradd -M dxrupgrade 2>/dev/null || true
    useradd -M dxridle 2>/dev/null || true
    for u in dxrupgrade dxridle; do mkdir -p "/run/user/$(id -u "$u")/systemd"; done
    cat >"$UPG/systemctl" <<EOF
#!/bin/sh
echo "\$*" >>"$UPG/log"
case "\$*" in *"--machine=dxrupgrade@ is-active"*) exit 0 ;; *is-active*) exit 3 ;; esac
exit 0
EOF
    cat >"$UPG/loginctl" <<EOF
#!/bin/sh
echo "\$(id -u dxrupgrade) dxrupgrade no active"
echo "\$(id -u dxridle) dxridle no active"
EOF
    chmod +x "$UPG/systemctl" "$UPG/loginctl"
    PATH="$UPG:$PATH" dpkg -i "$DEB" >"$UPG/dpkg.out" 2>&1 ||
        { cat "$UPG/dpkg.out" >&2; echo "error: dpkg -i (upgrade path) failed" >&2; fail=1; }
    if grep -qxF -- "--user --machine=dxrupgrade@ try-restart displayxr.service" "$UPG/log"; then
        echo "    running service (dxrupgrade): try-restarted by postinst"
    else
        cat "$UPG/log" >&2
        echo "error: the upgrade did not try-restart the RUNNING user displayxr.service" >&2
        fail=1
    fi
    if grep -qE -- "--machine=dxridle@ (try-restart|restart|start) displayxr.service" "$UPG/log"; then
        echo "error: the upgrade acted on a displayxr.service that was not running" >&2
        fail=1
    else
        echo "    idle user (dxridle): service left to socket activation"
    fi
    if grep -qE -- " stop displayxr" "$UPG/log"; then
        echo "error: prerm stopped the service on upgrade (it must only on remove)" >&2
        fail=1
    fi
    grep -q "restarted displayxr.service for user dxrupgrade" "$UPG/dpkg.out" ||
        { echo "error: postinst did not report the restart" >&2; fail=1; }
    for u in dxrupgrade dxridle; do rm -rf "/run/user/$(id -u "$u")"; userdel "$u" 2>/dev/null || true; done
    rm -rf "$UPG"
fi

# --- DXR Dashboard ------------------------------------------------------
echo "=== displayxr-dashboard: payload + --version (no display server)"
DASH=/usr/lib/displayxr/bin/displayxr-dashboard
[ -x "$DASH" ] || { echo "error: $DASH not installed" >&2; fail=1; }
[ "$(readlink -f /usr/bin/displayxr-dashboard 2>/dev/null)" = "$DASH" ] ||
    { echo "error: /usr/bin/displayxr-dashboard does not resolve to $DASH" >&2; fail=1; }
grep -qx "Exec=$DASH" /usr/share/applications/displayxr-dashboard.desktop 2>/dev/null ||
    { echo "error: /usr/share/applications/displayxr-dashboard.desktop missing or not Exec=$DASH" >&2; fail=1; }
[ -f /usr/share/icons/hicolor/256x256/apps/displayxr-dashboard.png ] ||
    { echo "error: the dashboard's 256 px icon is not installed" >&2; fail=1; }
# Unset DISPLAY / WAYLAND_DISPLAY so a stray one cannot mask a --version that
# reaches for a window. The bundle extracts its natives under $HOME/.net.
if out="$(env -u DISPLAY -u WAYLAND_DISPLAY HOME="${HOME:-/root}" displayxr-dashboard --version 2>&1)" &&
    grep -q '^displayxr-dashboard ' <<<"$out"; then
    echo "    $out"
else
    echo "$out" >&2
    echo "error: displayxr-dashboard --version failed on $PRETTY_NAME." >&2
    fail=1
fi

if [ -n "$TARBALL" ]; then
    echo "=== tarball ${TARBALL##*/}: glibc / libstdc++ floor ==="
    T="$(mktemp -d)"
    tar -C "$T" -xzf "$TARBALL"
    mapfile -t TELFS < <(elf_files $(find "$T" -type f))
    [ "${#TELFS[@]}" -ge 3 ] || { echo "error: expected >= 3 ELF files in the tarball, found ${#TELFS[@]}." >&2; exit 1; }
    for elf in "${TELFS[@]}"; do
        out="$(ldd -r "$elf" 2>&1)" || true
        if grep -E "version .* not found" <<<"$out"; then
            echo "error: ${elf#"$T"/} needs a newer glibc / libstdc++ than $PRETTY_NAME has" >&2
            fail=1
        else
            echo "    ${elf#"$T"/}: no missing symbol versions"
        fi
    done
    # #2036: the queue-lock layer + the manifest template install.sh fills in.
    for f in lib/libVkLayer_DXR_queue_lock.so share/vulkan/VkLayer_DXR_queue_lock.json.in \
             share/vulkan/VkLayer_DXR_queue_lock_implicit.json.in; do
        [ -n "$(find "$T" -path "*/$f" -type f | head -1)" ] ||
            { echo "error: the tarball has no $f" >&2; fail=1; }
    done
    # The tarball's dashboard must start here too (the tarball has no
    # Depends, but its .NET host needs nothing beyond libc / libstdc++).
    TDASH="$(find "$T" -path '*/bin/displayxr-dashboard' -type f | head -1)"
    if [ -z "$TDASH" ]; then
        echo "error: the tarball has no bin/displayxr-dashboard" >&2
        fail=1
    elif out="$(env -u DISPLAY -u WAYLAND_DISPLAY "$TDASH" --version 2>&1)"; then
        echo "    tarball dashboard: $out"
    else
        echo "$out" >&2
        echo "error: the tarball's displayxr-dashboard --version failed on $PRETTY_NAME." >&2
        fail=1
    fi
    rm -rf "$T"
fi

[ "$fail" = 0 ] || { echo "==> FAIL on $PRETTY_NAME" >&2; exit 1; }
echo "==> PASS on $PRETTY_NAME"
