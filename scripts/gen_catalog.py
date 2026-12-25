#!/usr/bin/env python3
# Copyright 2026, DisplayXR
# SPDX-License-Identifier: BSL-1.0
"""Generate, sign and verify the DisplayXR component catalog (#2703, epic #2702).

The catalog is the signed index `dxr-get` reads to fetch DisplayXR components
(runtime, Leia SR plug-in, browser) on demand. It is published to
https://updates.displayxr.org/catalog/v1/stable.json (+ .sig) by
.github/workflows/publish-catalog.yml. Spec: docs/specs/runtime/component-catalog.md.

    gen_catalog.py generate --out DIR [--no-sign] [--versions versions.json]
                            [--download-dir DIR] [--verifier powershell|none]
                            [--previous URL|FILE] [--out-v2 DIR2] [--mirror-base URL]
    gen_catalog.py verify   DIR/stable.json [--sig DIR/stable.json.sig] [--assets DIR]
    gen_catalog.py validate-detect displayxr-detect.json
    gen_catalog.py pending  DIR/stable.json [--v2 DIR2/stable.json]

Display plug-ins (kind "display_plugin") describe themselves (#2737): each release
may attach a `displayxr-detect.json` (schema 1: id, label, registry_version,
requires.runtime, detect rules), which is validated and used for that component's
detect rules, runtime floor and registry key. A release without one falls back to
the old per-vendor parsing (Leia: its EDID header and installer CMake), so the
schema-1 bytes for today's releases are unchanged.

`--out-v2` additionally writes the schema-2 document (ADR-064, spec §Schema 2). The
three schema-1 components are derived from the schema-1 catalog of the same run,
which is written unchanged; the components in V2_ONLY_COMPONENTS (providers that
schema 1 cannot describe: an external prerequisite, a maximum runtime) are added
from their own releases. Nothing publishes it yet.

Linux assets (ADR-064 step 5): a component with a `linux` row (the model builder's .deb)
gets a `linux-x86_64` asset only when its release also carries `<asset>.sig` and that
detached Ed25519 signature verifies under a key in SIGNERS_LINUX (linux_block). The
signature is made by the signing provider (scripts/sign_asset.py is the reference
signer); a release it has not signed yet stays Windows-only in the catalog.

Signing key: env DXR_CATALOG_ED25519_KEY = base64 of the 32-byte Ed25519 seed.
The matching public key is hardcoded below (PUBLIC_KEYS) and compiled into dxr-get.

GitHub access: env GH_TOKEN / GITHUB_TOKEN, else `gh auth token`. Reading the
browser's declared runtime floor needs read access to DisplayXR/displayxr-browser-pvt;
without it the browser's `requires` is omitted (with a warning), never guessed.

Stdlib only, plus `cryptography` for Ed25519 (sign and verify).
"""

import argparse
import base64
import datetime
import hashlib
import json
import os
import re
import subprocess
import sys
import time
import tempfile
import urllib.error
import urllib.request
from pathlib import Path

ORG = "DisplayXR"
API = "https://api.github.com"

# Authenticode signer CNs a listed asset may carry. dxr-get compiles in the same set.
SIGNERS_WINDOWS = ["Leia, Inc."]

# ADR-064 step 5: the Ed25519 keys delegated to the first-party publisher for Linux
# assets, as the catalog lists them (`publishers.displayxr.signers.linux-x86_64`):
# {"kind": "ed25519", "key_id": <first 8 hex of sha256(raw key)>, "public_key": <base64
# of the 32 raw bytes>}. ONE key signs every first-party Linux asset; it is held by the
# signing provider (docs/specs/runtime/release-signing.md, "Linux: detached
# signatures"), never by a publishing repo, and is never the catalog key. A list, so two
# keys can be valid at once during a rotation. With an empty list no Linux asset can
# verify, so none is listed and every item keeps its Windows asset. Schema 2 IS
# published (DXR_PUBLISH_CATALOG_V2), so what this list lets through goes live on merge.
# ab667d39: the production key, created 2026-12-05; its private half is the signing
# provider's secret DXR_LINUX_ASSET_ED25519_KEY and exists nowhere else.
SIGNERS_LINUX = [
    {"kind": "ed25519", "key_id": "ab667d39", "public_key": "34UmxadUQEDyxb4Xf4AkcaHESzk7gU3qgs6+BpxlqFw="},
]

# Ed25519 public keys trusted for the catalog, base64 of the 32 raw bytes.
# Key id = first 8 hex of sha256(raw pubkey). Rotation: ADD a key here and in
# dxr-get, ship that dxr-get, then switch the signing secret (spec §Rotation).
PUBLIC_KEYS = {
    "9b762f9a": "dPxNHS5QLtsrezVWd0ZeOYcNVVFKwuoTu8bzUMEu9DQ=",
}

CATALOG_URL = "https://updates.displayxr.org/catalog/v1/stable.json"
EXPIRY_DAYS = 30

# Per-component publishing facts. `pin` is the versions.json field.
COMPONENTS = [
    {
        "name": "runtime",
        "pin": "runtime",
        "repo": "displayxr-runtime",
        "asset": "DisplayXRSetup-{v}.exe",
        "args": ["/S", "/NOSTART"],
        "registry_version": "HKLM\\Software\\DisplayXR\\Runtime\\Version",
    },
    {
        "name": "leia_plugin",
        "pin": "leia_plugin",
        "repo": "displayxr-leia-plugin",
        "asset": "DisplayXRLeiaSRSetup-{v}.exe",
        "kind": "display_plugin",
        "args": ["/S"],
        "registry_version": "HKLM\\Software\\DisplayXR\\Plugins\\LeiaSR\\Version",
    },
    {
        "name": "browser",
        "pin": "browser",
        "repo": "displayxr-browser",
        "asset": "DisplayXR-Browser-Setup-{v}.exe",
        "args": ["/S"],
        "registry_version": "HKLM\\Software\\DisplayXR\\Browser\\Version",
    },
]

# Components listed in schema 2 ONLY. Schema 1 is frozen at the three above:
# deployed dxr-get builds know those names and ignore any other, and schema 1
# cannot say what these need said (an external prerequisite, a maximum runtime).
# A schema-1 client would read the Ultraleap provider's floor as "any newer
# runtime", which is exactly what its exact pin forbids (ADR-063).
#
# Same keys as COMPONENTS, plus:
#   asset_re       regex over the release's asset names, for an asset whose name
#                  carries more than the version ({v} is the escaped version)
#   floor          where the component declares its minimum runtime, read at the
#                  released tag: {"file", "cmake_set": <variable>},
#                  {"file", "nsis_define": <name>} = its installer's own
#                  `!define <name> "X.Y.Z"` (the demos' MIN_RUNTIME_VERSION),
#                  {"file", "json_key": <name>} = a top-level string of a JSON
#                  file (DXR Play's kit.json), or
#                  {"consumer_floor": <repo>} = that repo's `declared_floor` in
#                  downstream-pins.json (the literal the drift audit checks)
#   floor_required the component's own installer refuses an older runtime, so
#                  without a readable floor the item is not listed at all
#   source_repo    where `floor` is read, when the releases live in another repo
#   runtime_exact  where the provider pins the ONE runtime it was built at, read
#                  at the released tag: the item then carries runtime.min == max
#   runtime_range  where the provider publishes the range it VERIFIED its build on
#                  (a JSON file with runtime_range {build, min, verified_max}),
#                  read from the provider's default branch so a raised
#                  verified_max lists without a new provider release; used only
#                  when that file describes this release and was built at the
#                  runtime_exact pin, else runtime.min == max as above
#   tag_prefix     the release tag is <tag_prefix>vX.Y.Z, not vX.Y.Z: a component
#                  with its own version line in a repo that also tags something
#                  else (the model builder in displayxr-conversion-open); the
#                  versions.json pin carries the same prefix
# Nothing here is a version: every number is read from the release.
V2_ONLY_COMPONENTS = [
    {
        "name": "conversion_open",
        "pin": "conversion_open",
        "repo": "displayxr-conversion-open",
        "asset": "DisplayXROpenConversionSetup-{v}.exe",
        "args": ["/S"],
        "registry_version": "HKLM\\Software\\DisplayXR\\Plugins\\OpenConversion\\Version",
    },
    {
        "name": "leia_conversion",
        "pin": "leia_conversion",
        "repo": "displayxr-leia-conversion",
        "asset": "DisplayXRLeiaConversionSetup-{v}.exe",
        "args": ["/S"],
        "registry_version": "HKLM\\Software\\DisplayXR\\Plugins\\LeiaConversion\\Version",
        "floor": {"file": "CMakeLists.txt", "cmake_set": "DXR_CONV_MIN_RUNTIME_VERSION"},
    },
    {
        "name": "ultraleap",
        "pin": "ultraleap",
        "repo": "displayxr-ultraleap",
        # DisplayXRUltraleapSetup-<version>.<build>.exe
        "asset_re": r"DisplayXRUltraleapSetup-{v}\.(\d+)\.exe",
        "args": ["/S"],
        "registry_version": "HKLM\\Software\\DisplayXR\\Plugins\\Ultraleap\\Version",
        "runtime_exact": {"file": "CMakeLists.txt", "cmake_set": "DXR_RUNTIME_GIT_TAG"},
        "runtime_range": {"file": "catalog/ultraleap-hands.json"},
    },
    {
        # The open camera tracking provider: one installer, one DLL, two
        # registered roles (V2_ITEMS: `registered_id` + `also_provides`).
        "name": "tracking_open",
        "pin": "tracking_open",
        "repo": "displayxr-tracking-open",
        "asset": "DisplayXROpenTrackingSetup-{v}.exe",
        # /S only: like the other providers, an unattended install restarts the
        # service so the new provider is probed (the installer's /NOSTART is for
        # a caller that restarts the service itself).
        "args": ["/S"],
        "registry_version": "HKLM\\Software\\DisplayXR\\Plugins\\OpenTracking\\Version",
        # A floor, not an exact range. Its hands role fills raw struct xrt_device
        # from vendored headers, the ADR-063 concern that gives the Ultraleap item
        # runtime.min == max; here the downstream-pins.json `layout` track asks
        # for a rebuild when those headers change, and no maximum is predicted
        # (the spec: `max` is for a known break). The variable does not exist at
        # any release yet: until one sets it the item is listed with no floor
        # (warned, not guessed).
        "floor": {"file": "CMakeLists.txt", "cmake_set": "DXR_TRACKING_MIN_RUNTIME_VERSION"},
    },
    {
        # The DisplayXR Shell: one registered workspace controller, a component
        # the user picks. Schema 1 never listed it (its three names are frozen).
        "name": "shell",
        "pin": "shell",
        "repo": "displayxr-shell-releases",
        "asset": "DisplayXRShellSetup-{v}.exe",
        # Fixed: no launch-shortcut argument. An unattended install keeps the
        # user's launch settings (service.json), or the default on a new box.
        "args": ["/S"],
        # The `Version` value of its registration row (the workspace-controller
        # contract), which is also how an existing install is recognised.
        "registry_version": "HKLM\\Software\\DisplayXR\\WorkspaceControllers\\shell\\Version",
        "floor": {"consumer_floor": "displayxr-shell-pvt"},
        "floor_required": True,
    },
    {
        # The model builder (conversion-provider-discovery.md §5.6): never
        # recommended, never detected (V2_ITEMS). Its own version line in the open
        # conversion provider's repo: tags are model-builder-vX.Y.Z. Since
        # model-builder-v1.2.0 the release also carries the Linux package
        # (`linux` below). Its linux-x86_64 asset is listed only when the same
        # release carries `<deb>.sig` and it verifies under a key in
        # SIGNERS_LINUX (linux_block); a release without one keeps its Windows
        # asset alone and the run says why.
        "name": "model_builder",
        "pin": "model_builder",
        "repo": "displayxr-conversion-open",
        "tag_prefix": "model-builder-",
        "asset": "DisplayXRModelBuilderSetup-{v}.exe",
        "linux": {"asset": "displayxr-model-builder_{v}_amd64.deb", "package": "displayxr-model-builder"},
        "args": ["/S"],
        # Its installer writes the ModelBuilders row's Version value last, so
        # the value's presence is the installed marker (§5.6.3).
        "registry_version": "HKLM\\Software\\DisplayXR\\ModelBuilders\\open-model-builder\\Version",
    },
    # The six first-party demo apps (class `app`, like the browser). Each
    # installer writes HKLM\Software\DisplayXR\Demos\<X> "Version" (the
    # installed marker; the bundle and setup-displayxr read the same key) and
    # an Add/Remove Programs key DisplayXR<X> whose UninstallString honours /S
    # (V2_ITEMS `uninstall`). Listed so the Dashboard, `displayxr-cli catalog`
    # and the meta-installer can fetch a demo on demand instead of embedding it
    # (Avatar, EarthView and Marble are unticked in the bundle and downloaded
    # when ticked). The floor is the installer's own MIN_RUNTIME_VERSION, which it
    # enforces; the media player's installer declares none, so none is listed.
    {
        "name": "gauss_demo",
        "pin": "gauss_demo",
        "repo": "displayxr-demo-gaussiansplat",
        "asset": "DisplayXRGaussianSplatSetup-{v}.exe",
        "args": ["/S"],
        "registry_version": "HKLM\\Software\\DisplayXR\\Demos\\GaussianSplat\\Version",
        "floor": {"file": "installer/DisplayXRGaussianSplatInstaller.nsi", "nsis_define": "MIN_RUNTIME_VERSION"},
    },
    {
        "name": "modelviewer_demo",
        "pin": "modelviewer_demo",
        "repo": "displayxr-demo-modelviewer",
        "asset": "DisplayXRModelViewerSetup-{v}.exe",
        "args": ["/S"],
        "registry_version": "HKLM\\Software\\DisplayXR\\Demos\\ModelViewer\\Version",
        "floor": {"file": "installer/DisplayXRModelViewerInstaller.nsi", "nsis_define": "MIN_RUNTIME_VERSION"},
    },
    {
        "name": "mediaplayer_demo",
        "pin": "mediaplayer_demo",
        "repo": "displayxr-demo-mediaplayer",
        # The free player only: the repo also tags pro-vX.Y.Z (Media Player Pro),
        # a separate product with its own installer and registry row.
        "asset": "DisplayXRMediaPlayerSetup-{v}.exe",
        "args": ["/S"],
        "registry_version": "HKLM\\Software\\DisplayXR\\Demos\\MediaPlayer\\Version",
    },
    {
        "name": "avatar_demo",
        "pin": "avatar_demo",
        "repo": "displayxr-demo-avatar",
        "asset": "DisplayXRAvatarSetup-{v}.exe",
        "args": ["/S"],
        "registry_version": "HKLM\\Software\\DisplayXR\\Demos\\Avatar\\Version",
        "floor": {"file": "installer/DisplayXRAvatarInstaller.nsi", "nsis_define": "MIN_RUNTIME_VERSION"},
    },
    {
        "name": "earthview_demo",
        "pin": "earthview_demo",
        "repo": "displayxr-demo-earthview",
        "asset": "DisplayXREarthViewSetup-{v}.exe",
        "args": ["/S"],
        "registry_version": "HKLM\\Software\\DisplayXR\\Demos\\EarthView\\Version",
        "floor": {"file": "installer/windows/DisplayXREarthViewInstaller.nsi", "nsis_define": "MIN_RUNTIME_VERSION"},
    },
    {
        # Windows and Android. The APK is not a catalog asset (the Android bundle
        # and the Android installer app fetch it); v0.2.0 is the first release
        # with a Windows installer.
        "name": "marble_demo",
        "pin": "marble_demo",
        "repo": "displayxr-demo-marble",
        "asset": "DisplayXRMarbleSetup-{v}.exe",
        "args": ["/S"],
        "registry_version": "HKLM\\Software\\DisplayXR\\Demos\\Marble\\Version",
        "floor": {"file": "installer/DisplayXRMarbleInstaller.nsi", "nsis_define": "MIN_RUNTIME_VERSION"},
    },
    {
        # DXR Play: shows the games on a PC in 3D. An app like the demos, but not
        # one of them: its installer writes HKLM\Software\DisplayXR\Play "Version"
        # (64-bit registry view, the one dxr-get reads). First release v0.1.3.
        # `repo` and `asset` are also in components.sh and setup-displayxr.bat; a
        # test keeps them equal.
        "name": "play",
        "pin": "play",
        "repo": "displayxr-play",
        "asset": "DXRPlaySetup-{v}.exe",
        # /S only: without its /RUNTIME switch a silent install never installs a runtime.
        "args": ["/S"],
        "registry_version": "HKLM\\Software\\DisplayXR\\Play\\Version",
        "floor": {"file": "win/kit.json", "json_key": "min_runtime"},
    },
]

# Fixed P2 detector (contract §6): the SR platform reports a connected SR device.
SR_REGISTRY_DETECT = {
    "kind": "registry_dword_min",
    "key": "HKLM\\SOFTWARE\\Dimenco\\Simulated Reality",
    "value": "NConnectedDevices",
    "min": 1,
    "confidence": "high",
    "note": "SR platform reports a connected SR device",
}

REPO_ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))


def warn(msg):
    print(f"WARNING: {msg}", file=sys.stderr)
    if os.environ.get("GITHUB_ACTIONS") == "true":
        print(f"::warning::{msg}")


def info(msg):
    print(msg, file=sys.stderr)


# --------------------------------------------------------------------------- GitHub


_TOKEN = None


def gh_token():
    global _TOKEN
    if _TOKEN is None:
        _TOKEN = os.environ.get("GH_TOKEN") or os.environ.get("GITHUB_TOKEN") or ""
        if not _TOKEN:
            try:
                _TOKEN = subprocess.run(["gh", "auth", "token"], capture_output=True, text=True,
                                        check=True).stdout.strip()
            except (OSError, subprocess.CalledProcessError):
                _TOKEN = ""
    return _TOKEN


def api_get(path, accept="application/vnd.github+json"):
    headers = {"Accept": accept, "X-GitHub-Api-Version": "2022-11-28",
               "User-Agent": "displayxr-gen-catalog"}
    if gh_token():
        headers["Authorization"] = f"Bearer {gh_token()}"
    req = urllib.request.Request(API + path, headers=headers)
    with urllib.request.urlopen(req, timeout=60) as r:
        return r.read()


def api_json(path):
    return json.loads(api_get(path))


def repo_file(repo, path, ref):
    """Raw file contents of <ORG>/<repo>:<path> at <ref>, or None if unreadable."""
    try:
        return api_get(f"/repos/{ORG}/{repo}/contents/{path}?ref={ref}",
                       accept="application/vnd.github.raw").decode("utf-8")
    except urllib.error.HTTPError as e:
        warn(f"cannot read {ORG}/{repo}:{path}@{ref} (HTTP {e.code})")
        return None


def download(url, dest):
    """Stream url to dest; return (size, sha256)."""
    h = hashlib.sha256()
    size = 0
    req = urllib.request.Request(url, headers={"User-Agent": "displayxr-gen-catalog"})
    tmp = dest + ".part"
    with urllib.request.urlopen(req, timeout=300) as r, open(tmp, "wb") as f:
        while True:
            chunk = r.read(1 << 20)
            if not chunk:
                break
            h.update(chunk)
            f.write(chunk)
            size += len(chunk)
    os.replace(tmp, dest)
    return size, h.hexdigest()


def hash_file(path):
    h = hashlib.sha256()
    size = 0
    with open(path, "rb") as f:
        while True:
            chunk = f.read(1 << 20)
            if not chunk:
                break
            h.update(chunk)
            size += len(chunk)
    return size, h.hexdigest()


# --------------------------------------------------------------------------- Authenticode


def signer_powershell(path):
    """Return the leaf signer CN if the Authenticode signature is Valid, else None."""
    ps = (
        "$ErrorActionPreference='Stop';"
        "$s=Get-AuthenticodeSignature -LiteralPath $env:DXR_CAT_FILE;"
        "if($s.Status -ne 'Valid' -or -not $s.SignerCertificate){Write-Output ('STATUS:'+$s.Status);exit 0};"
        "Write-Output ('CN:'+$s.SignerCertificate.GetNameInfo("
        "[System.Security.Cryptography.X509Certificates.X509NameType]::SimpleName,$false))"
    )
    env = dict(os.environ, DXR_CAT_FILE=path)
    for exe in ("powershell", "pwsh"):
        try:
            out = subprocess.run([exe, "-NoProfile", "-NonInteractive", "-Command", ps],
                                 capture_output=True, text=True, env=env, check=True).stdout
        except (OSError, subprocess.CalledProcessError):
            continue
        for line in out.splitlines():
            line = line.strip()
            if line.startswith("CN:"):
                return line[3:]
            if line.startswith("STATUS:"):
                warn(f"{os.path.basename(path)}: Authenticode status {line[7:]}")
                return None
    warn(f"{os.path.basename(path)}: no PowerShell available to check Authenticode")
    return None


VERIFIERS = {
    "powershell": signer_powershell,
    # Dry runs on a box without PowerShell: nothing verifies, so nothing is listed.
    "none": lambda path: None,
}


# --------------------------------------------------------------------------- floors / detect


SEMVER_RE = re.compile(r"^v?(\d+\.\d+\.\d+)$")


def declared_floor(consumer, tag):
    """A consumer's declared minimum runtime at a tag, as X.Y.Z, or None.

    Where to look comes from downstream-pins.json consumer_floors (declared_floor),
    so this follows the same source the drift audit reads. The repo is usually
    private: without a token that can read it the answer is None, never a guess.
    """
    with open(os.path.join(REPO_ROOT, "downstream-pins.json"), encoding="utf-8") as f:
        pins = json.load(f)
    entry = pins.get("consumer_floors", {}).get(consumer, {})
    decl = entry.get("declared_floor") or {}
    if decl.get("kind") != "nsis_define" or not decl.get("file") or not decl.get("key"):
        warn(f"downstream-pins.json gives no usable declared_floor for {consumer}; omitting requires")
        return None
    text = repo_file(consumer, decl["file"], tag)
    if text is None:
        return None
    m = re.search(r'!define\s+' + re.escape(decl["key"]) + r'\s+"([0-9]+\.[0-9]+\.[0-9]+)"', text)
    if not m:
        warn(f"no {decl['key']} define in {consumer} {decl['file']}@{tag}; omitting requires")
        return None
    return m.group(1)


def browser_floor(tag):
    """Browser floor = its installer's declared MIN_RUNTIME_VERSION at the pinned tag."""
    return declared_floor("displayxr-browser-pvt", tag)


def leia_floor(tag):
    """Leia floor = its installer's MIN_RUNTIME_VERSION, which installer/CMakeLists.txt
    derives from the DXR_RUNTIME_GIT_TAG pin in the top-level CMakeLists.txt."""
    inst = repo_file("displayxr-leia-plugin", "installer/CMakeLists.txt", tag)
    if inst is None or not re.search(r'set\(MIN_RUNTIME_VERSION\s+"\$\{CMAKE_MATCH_1\}"\)', inst) \
            or "DXR_RUNTIME_GIT_TAG" not in inst:
        warn(f"leia-plugin@{tag}: MIN_RUNTIME_VERSION derivation not recognised; omitting requires")
        return None
    top = repo_file("displayxr-leia-plugin", "CMakeLists.txt", tag)
    if top is None:
        return None
    m = re.search(r'set\(DXR_RUNTIME_GIT_TAG\s+"([^"]+)"', top)
    if not m or not SEMVER_RE.match(m.group(1)):
        warn(f"leia-plugin@{tag}: DXR_RUNTIME_GIT_TAG is not a vX.Y.Z tag; omitting requires")
        return None
    return SEMVER_RE.match(m.group(1)).group(1)


EDID_ROW_RE = re.compile(r"^\s*\{\s*(\d+)\s*,\s*(\d+)\s*\}\s*,?\s*(?://\s*(.*))?$")


def leia_detect(tag):
    """EDID detectors from the plug-in's own frozen table, plus the SR registry rule."""
    text = repo_file("displayxr-leia-plugin", "src/drv_leia/leia_edid_table.h", tag)
    rules = []
    if text is None:
        warn("leia EDID table unreadable; detect carries the registry rule only")
    else:
        body = text.split("leia_edid_table[][2] = {", 1)
        if len(body) != 2:
            warn("leia EDID table: array not found; detect carries the registry rule only")
        else:
            note = ""
            for line in body[1].split("};", 1)[0].splitlines():
                m = EDID_ROW_RE.match(line)
                if not m:
                    continue
                man, prod = int(m.group(1)), int(m.group(2))
                # A row without its own comment continues the previous row's range
                # (e.g. the Samsung product-id runs), so it inherits that note.
                if m.group(3):
                    note = m.group(3).strip()
                rules.append({
                    "kind": "edid",
                    "man": man,
                    "prod": prod,
                    "confidence": "low" if prod < 16 else "high",
                    "note": note,
                })
            if not rules:
                warn("leia EDID table parsed to zero rows")
    rules.append(dict(SR_REGISTRY_DETECT))
    return rules


# --------------------------------------------------------------------------- generate


# --------------------------------------------------------------------------- detect manifest (#2737)

DETECT_MANIFEST = "displayxr-detect.json"

# Kinds the generator passes through, and the keys each may carry (anything else is
# stripped, so a vendor manifest cannot smuggle keys into the signed catalog). The
# first three are display-plug-in evidence; the rest are schema-2 prerequisite
# detectors (component-catalog.md). validate_rule() serves both: build_catalog()
# cleans manifest rules with it, and validate_v2() checks every item's `detect` and
# every external requirement's `detect` with it.
_COMMON_RULE_KEYS = ("kind", "confidence", "note")
RULE_KEYS = {
    "edid": ("man", "prod", "prod_min", "prod_max"),
    "usb": ("vid", "pid", "pid_min", "pid_max"),
    "registry_dword_min": ("key", "value", "min"),
    "registry_sz_min": ("key", "value", "min"),
    "registry_key_exists": ("key",),
    "file_exists": ("path",),
    "service_exists": ("name",),
    # A vendor-signed program dxr-get runs to ask the hardware (dxr-get.md § Detection).
    # Generator-made only (resolve_probe), and only on a display plug-in item: a vendor
    # detect manifest and an external prerequisite cannot carry one (validate_rule's
    # allow_probe). Old engines skip a kind they do not know, so it is safe to add.
    "probe": ("version", "timeout_s", "assets"),
}
RULE_KINDS = tuple(RULE_KEYS)
# `high` is an unattended install. Only evidence that names THE product may claim it:
# a product-specific edid / usb rule, a device count a vendor's own platform reports,
# or the vendor's own signed probe finding its device. Anything that is true on
# ordinary machines (a file, a service, a registry key) could install a plug-in
# everywhere, so it is downgraded to `low`.
HIGH_OK_KINDS = ("edid", "usb", "registry_dword_min", "probe")
# The platform keys a probe rule's `assets` may carry, and each one's signature kind.
# macos-arm64 is carried for the macOS bundle (no dxr-get runs on macOS); the
# generator cannot check a Developer ID signature, the consumer must.
PROBE_PLATFORMS = {
    "windows-x64": "authenticode",
    "windows-arm64": "authenticode",
    "linux-x86_64": "ed25519",
    "macos-arm64": "developer_id",
}
PROBE_TIMEOUT_MIN_S, PROBE_TIMEOUT_MAX_S = 1, 60  # dxr-get's DXR_PROBE_TIMEOUT_{MIN,MAX}_S
PROBE_MAX_SIZE = 64 * 1024 * 1024  # dxr-get's DXR_PROBE_MAX_SIZE
PROBE_FILE_RE = re.compile(r"^[A-Za-z0-9][A-Za-z0-9._-]*$")
# The conditions of an external prerequisite's `replace` rule (component-catalog.md §
# Requires): when a copy that is ALREADY present is one the catalog replaces with its own
# asset. They are not detect rules: each tests for an absence or an exact value, which as
# evidence of a product would match ordinary machines, so validate_rule() does not know
# them, a vendor detect manifest (schema 1) cannot carry them, and dxr-get reads them only
# inside `replace`. `value` "" names a key's default value.
REPLACE_KEYS = {
    "registry_sz_equals": ("key", "value", "equals"),
    "registry_sz_lacks": ("key", "value", "substring"),
    "registry_value_absent": ("key", "value"),
    "file_absent_in_registry_dir": ("key", "value", "file"),
    "registry_sz_below": ("key", "value", "below"),
}
VERSION_RE = re.compile(r"^\d+\.\d+\.\d+$")
FLOOR_RE = re.compile(r"^>=\s*(\d+\.\d+\.\d+)$")
HKLM_RE = re.compile(r"^(HKLM|HKEY_LOCAL_MACHINE)\\.+", re.I)

# Filled by build_catalog() for the schema-2 derivation of the same run: component
# name -> validated manifest. Never serialised into schema 1.
MANIFESTS = {}


def _u16(v):
    return isinstance(v, int) and not isinstance(v, bool) and 0 <= v <= 0xFFFF


def _str(v):
    return isinstance(v, str) and v != ""


def probe_asset_problems(platform, a):
    """Problems of one platform asset of a `probe` rule, as strings."""
    where = f"probe {platform}"
    if not isinstance(a, dict):
        return [f"{where}: asset is not an object"]
    allowed = {"file", "size", "sha256", "urls", "signature"} | ({"archive"} if platform.startswith("macos-") else set())
    out = []
    if set(a) - allowed:
        out.append(f"{where}: unknown key(s) {sorted(set(a) - allowed)}")
    f = a.get("file")
    if not (isinstance(f, str) and PROBE_FILE_RE.match(f)):
        out.append(f"{where}: file must be a plain file name")
    size = a.get("size")
    if not (isinstance(size, int) and not isinstance(size, bool) and 0 < size <= PROBE_MAX_SIZE):
        out.append(f"{where}: size must be an integer 1..{PROBE_MAX_SIZE}")
    if not (isinstance(a.get("sha256"), str) and re.fullmatch(r"[0-9a-f]{64}", a["sha256"])):
        out.append(f"{where}: sha256 must be 64 lowercase hex digits")
    urls = a.get("urls")
    if not (isinstance(urls, list) and urls and all(isinstance(u, str) and u.startswith("https://") for u in urls)):
        out.append(f"{where}: urls must be a non-empty list of https URLs")
    if "archive" in a and a["archive"] != "zip":
        out.append(f"{where}: archive must be \"zip\"")
    sig = a.get("signature")
    want = PROBE_PLATFORMS[platform]
    if not (isinstance(sig, dict) and sig.get("kind") == want):
        return out + [f"{where}: signature must be of kind {want}"]
    if want == "authenticode":
        if set(sig) != {"kind", "signer"} or not _str(sig.get("signer")):
            out.append(f"{where}: an authenticode signature is {{kind, signer}}")
    elif want == "ed25519":
        if set(sig) != {"kind", "key_id", "sig"} or not re.fullmatch(r"[0-9a-f]{8}", str(sig.get("key_id"))) \
                or decode_detached_sig(str(sig.get("sig", ""))) is None:
            out.append(f"{where}: an ed25519 signature is {{kind, key_id, sig}} (sig: base64 of 64 bytes)")
    elif set(sig) - {"kind", "team_id"} or ("team_id" in sig and not re.fullmatch(r"[A-Z0-9]{10}", str(sig["team_id"]))):
        out.append(f"{where}: a developer_id signature is {{kind[, team_id]}}")
    return out


def validate_rule(rule, allow_probe=False):
    """Return (clean_rule or None, [problems]).

    Unknown kinds are dropped (dxr-get ignores them anyway; this generator ships with
    the dxr-get that would read a new one), and so are keys a kind does not define.
    `high` survives only on HIGH_OK_KINDS, and on `edid` / `usb` only with a product
    id: a manufacturer- or vendor-only rule is downgraded to low, as dxr-get also
    enforces. A `probe` rule is accepted only with `allow_probe` (a display plug-in
    item of the schema-2 catalog) and only when every part of it is well-formed. A
    clean rule comes back unchanged, so `clean == rule` means "already clean"."""
    if not isinstance(rule, dict):
        return None, ["rule is not an object"]
    kind = rule.get("kind")
    if kind not in RULE_KINDS:
        return None, [f"unknown rule kind {kind!r} (dropped)"]
    if kind == "probe" and not allow_probe:
        return None, ["probe: only the generator adds a probe rule, and only to a display plug-in item (dropped)"]
    probs = []
    allowed = _COMMON_RULE_KEYS + RULE_KEYS[kind]
    extra = [k for k in rule if k not in allowed]
    if extra:
        probs.append(f"{kind}: unknown key(s) {', '.join(map(repr, extra))} stripped")
    out = {k: v for k, v in rule.items() if k in allowed}
    conf = rule.get("confidence")
    if conf == "high" and kind not in HIGH_OK_KINDS:
        probs.append(f"{kind}: high confidence is not allowed for this kind; downgraded to low")
        out["confidence"] = "low"
    if kind in ("edid", "usb", "registry_dword_min", "probe") or conf is not None:
        if conf not in ("high", "low"):
            return None, [f"{kind}: confidence {conf!r} is not high|low"]
    if "note" in rule and not isinstance(rule["note"], str):
        return None, [f"{kind}: note is not a string"]
    if kind in ("edid", "usb"):
        vk, ik = ("man", "prod") if kind == "edid" else ("vid", "pid")
        if not _u16(rule.get(vk)):
            return None, [f"{kind}: {vk} must be an integer 0..65535"]
        has_exact = ik in rule
        has_range = f"{ik}_min" in rule or f"{ik}_max" in rule
        if has_exact and has_range:
            return None, [f"{kind}: give {ik} or {ik}_min/{ik}_max, not both"]
        if has_exact and not _u16(rule[ik]):
            return None, [f"{kind}: {ik} must be an integer 0..65535"]
        if has_range:
            lo, hi = rule.get(f"{ik}_min"), rule.get(f"{ik}_max")
            if not (_u16(lo) and _u16(hi) and lo <= hi):
                return None, [f"{kind}: {ik}_min/{ik}_max must both be integers 0..65535, min <= max"]
        if not has_exact and not has_range and conf == "high":
            # A manufacturer / vendor id alone also matches that vendor's ordinary
            # 2D monitors and devices: never an unattended install.
            probs.append(f"{kind}: {vk}-only rule downgraded to low confidence")
            out["confidence"] = "low"
    elif kind in ("registry_dword_min", "registry_sz_min"):
        if not (_str(rule.get("key")) and HKLM_RE.match(rule["key"])):
            return None, [f"{kind}: key must be an HKLM\\ path"]
        if not _str(rule.get("value")):
            return None, [f"{kind}: value must be a non-empty string"]
        mn = rule.get("min")
        if kind == "registry_dword_min":
            if not (isinstance(mn, int) and not isinstance(mn, bool) and 0 <= mn <= 0xFFFFFFFF):
                return None, [f"{kind}: min must be an integer 0..2^32-1"]
        elif not (_str(mn) and re.match(r"^\d+(\.\d+)*$", mn)):
            return None, [f"{kind}: min must be a dotted version string"]
    elif kind == "registry_key_exists":
        if not (_str(rule.get("key")) and HKLM_RE.match(rule["key"])):
            return None, [f"{kind}: key must be an HKLM\\ path"]
    elif kind == "file_exists":
        # Same test as dxr-get's absolute_windows_path(): a drive, and no '%' anywhere.
        if not (_str(rule.get("path")) and re.match(r"^[A-Za-z]:[\\/]", rule["path"]) and "%" not in rule["path"]):
            return None, [f"{kind}: path must be an absolute Windows path (no environment variables)"]
    elif kind == "service_exists":
        if not _str(rule.get("name")):
            return None, [f"{kind}: name must be a non-empty string"]
    elif kind == "probe":
        if "version" in rule and not (isinstance(rule["version"], str) and VERSION_RE.match(rule["version"])):
            return None, [f"{kind}: version must be X.Y.Z"]
        if "timeout_s" in rule:
            t = rule["timeout_s"]
            if not (isinstance(t, int) and not isinstance(t, bool) and PROBE_TIMEOUT_MIN_S <= t <= PROBE_TIMEOUT_MAX_S):
                return None, [f"{kind}: timeout_s must be an integer {PROBE_TIMEOUT_MIN_S}..{PROBE_TIMEOUT_MAX_S}"]
        assets = rule.get("assets")
        if not (isinstance(assets, dict) and assets):
            return None, [f"{kind}: assets must be a non-empty object keyed by platform"]
        unknown = [p for p in assets if p not in PROBE_PLATFORMS]
        if unknown:
            return None, [f"{kind}: unknown platform(s) {unknown}"]
        ap = [x for p, a in assets.items() for x in probe_asset_problems(p, a)]
        if ap:
            return None, ap
    return out, probs


def validate_detect_manifest(m):
    """Validate a displayxr-detect.json (schema 1).

    Returns (clean, problems). `clean` is None when the manifest is unusable as a
    whole; otherwise it holds id / label / registry_version / floor / detect, with
    bad optional fields ignored and bad rules dropped (each one reported)."""
    if not isinstance(m, dict):
        return None, ["manifest is not a JSON object"]
    if m.get("schema") != 1:
        return None, [f"schema {m.get('schema')!r} is not 1"]
    probs = []
    clean = {}
    if "id" in m:
        if isinstance(m["id"], str) and V2_ID_RE.match(m["id"]):
            clean["id"] = m["id"]
        else:
            probs.append(f"id {m['id']!r} is not a schema-2 item id (ignored)")
    if "label" in m:
        if isinstance(m["label"], str) and m["label"].strip():
            clean["label"] = m["label"].strip()
        else:
            probs.append("label is not a non-empty string (ignored)")
    if "registry_version" in m:
        reg = m["registry_version"]
        if isinstance(reg, str) and re.match(r"^(HKLM|HKEY_LOCAL_MACHINE)\\.+\\[^\\]+$", reg, re.I):
            clean["registry_version"] = reg
        else:
            probs.append("registry_version is not an HKLM\\...\\Value path (ignored)")
    if "requires" in m:
        req = m["requires"]
        rt = req.get("runtime") if isinstance(req, dict) else None
        fm = FLOOR_RE.match(rt) if isinstance(rt, str) else None
        if fm:
            clean["floor"] = fm.group(1)
        else:
            probs.append(f"requires.runtime {rt!r} is not '>=X.Y.Z' (ignored)")
    rules = m.get("detect")
    if not isinstance(rules, list):
        return None, probs + ["detect is not a list"]
    clean["detect"] = []
    for i, r in enumerate(rules):
        cr, rp = validate_rule(r)
        probs += [f"detect[{i}]: {x}" for x in rp]
        if cr is not None:
            clean["detect"].append(cr)
    if not clean["detect"]:
        return None, probs + ["no usable detect rule"]
    return clean, probs


def _ver(v):
    return tuple(int(x) for x in v.split("."))


def fetch_detect_manifest(comp, tag):
    """The pinned release's DETECT_MANIFEST, validated; None when absent or unusable."""
    try:
        rel = api_json(f"/repos/{ORG}/{comp['repo']}/releases/tags/{tag}")
    except urllib.error.HTTPError:
        return None  # windows_block reports a missing release
    asset = next((a for a in rel.get("assets", []) if a.get("name") == DETECT_MANIFEST), None)
    if asset is None:
        return None
    try:
        req = urllib.request.Request(asset["browser_download_url"],
                                     headers={"User-Agent": "displayxr-gen-catalog"})
        with urllib.request.urlopen(req, timeout=60) as r:
            m = json.loads(r.read(1 << 20).decode("utf-8"))
    except (OSError, urllib.error.URLError, ValueError) as e:
        warn(f"{comp['name']}: {DETECT_MANIFEST} unreadable ({e}); using the fallback")
        return None
    clean, probs = validate_detect_manifest(m)
    for x in probs:
        warn(f"{comp['name']}: {DETECT_MANIFEST}: {x}")
    if clean is None:
        warn(f"{comp['name']}: {DETECT_MANIFEST} rejected; using the fallback")
        return None
    info(f"{comp['name']}: using {DETECT_MANIFEST} ({len(clean['detect'])} rules)")
    return clean


def windows_block(comp, version, verifier, download_dir, registry_version=None):
    repo = comp["repo"]
    asset_name = comp["asset"].format(v=version) if "asset" in comp else None
    tag = release_tag(comp, version)
    try:
        rel = api_json(f"/repos/{ORG}/{repo}/releases/tags/{tag}")
    except urllib.error.HTTPError as e:
        warn(f"{comp['name']}: release {repo}@{tag} not found (HTTP {e.code}); no windows block")
        return None
    asset = pick_asset(comp, version, rel.get("assets", []))
    if asset is None:
        wanted = asset_name or comp["asset_re"].format(v=re.escape(version))
        warn(f"{comp['name']}: {repo}@{tag} has no asset {wanted}; no windows block")
        return None
    asset_name = asset["name"]

    dest = os.path.join(download_dir, asset_name)
    if os.path.exists(dest) and os.path.getsize(dest) == asset["size"]:
        info(f"{comp['name']}: reusing {dest}")
        size, sha = hash_file(dest)
    else:
        info(f"{comp['name']}: downloading {asset['browser_download_url']}")
        size, sha = download(asset["browser_download_url"], dest)
    if size != asset["size"]:
        warn(f"{comp['name']}: downloaded {size} bytes, release says {asset['size']}; no windows block")
        return None
    if asset.get("digest") and asset["digest"] != "sha256:" + sha:
        warn(f"{comp['name']}: sha256 {sha} != release digest {asset['digest']}; no windows block")
        return None

    signer = verifier(dest)
    if signer not in SIGNERS_WINDOWS:
        warn(f"{comp['name']}: {asset_name} signer {signer!r} not in {SIGNERS_WINDOWS}; "
             "no windows block (unsigned / unverifiable assets are never listed)")
        return None
    info(f"{comp['name']}: {asset_name} {size} bytes sha256={sha} signer={signer!r}")

    return {
        "version": version,
        "file": asset_name,
        "size": size,
        "sha256": sha,
        "signer": signer,
        "urls": [
            asset["browser_download_url"],
            f"{API}/repos/{ORG}/{repo}/releases/assets/{asset['id']}",
        ],
        "args": list(comp["args"]),
        "registry_version": registry_version or comp["registry_version"],
    }


def pick_asset(comp, version, assets):
    """The release asset of a component: an exact name, or the highest build
    matching `asset_re` (group 1 = the build number)."""
    if "asset" in comp:
        name = comp["asset"].format(v=version)
        return next((a for a in assets if a.get("name") == name), None)
    rx = re.compile(comp["asset_re"].format(v=re.escape(version)))
    best = None
    for a in assets:
        m = rx.fullmatch(a.get("name", ""))
        if m and (best is None or int(m.group(1)) > best[0]):
            best = (int(m.group(1)), a)
    return best[1] if best else None


# --------------------------------------------------------------------------- Linux assets (ADR-064 step 5)


def ed25519_signer_problems(entry, where="signer"):
    """A Linux signer entry: {kind: ed25519, key_id, public_key}. The key id is a label
    for picking the entry; it must be the id of the public key, recomputed here."""
    if not isinstance(entry, dict) or entry.get("kind") != "ed25519":
        return [f"{where}: kind must be ed25519"]
    if set(entry) - {"kind", "key_id", "public_key"}:
        return [f"{where}: unknown key(s) {sorted(set(entry) - {'kind', 'key_id', 'public_key'})}"]
    kid, pub = entry.get("key_id"), entry.get("public_key")
    if not (isinstance(kid, str) and re.fullmatch(r"[0-9a-f]{8}", kid)):
        return [f"{where}: key_id must be 8 lowercase hex digits"]
    try:
        raw = base64.b64decode(str(pub), validate=True)
    except ValueError:
        raw = b""
    if len(raw) != 32:
        return [f"{where}: public_key must be base64 of a 32-byte Ed25519 key"]
    if key_id(raw) != kid:
        return [f"{where}: key_id {kid} is not the id of its public key ({key_id(raw)})"]
    return []


def decode_detached_sig(text):
    """The 64 bytes of a `.sig` body (one line of padded base64), or None."""
    try:
        sig = base64.b64decode(text.strip(), validate=True)
    except (ValueError, TypeError):
        return None
    return sig if len(sig) == 64 else None


def verify_detached(path, sig_text, signers):
    """The key_id of the first signer in `signers` under which the file's detached
    signature verifies, or None. Ed25519 over the file's exact bytes."""
    from cryptography.exceptions import InvalidSignature
    from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PublicKey

    sig = decode_detached_sig(sig_text)
    if sig is None:
        return None
    with open(path, "rb") as f:
        data = f.read()
    for s in signers:
        if ed25519_signer_problems(s):
            continue  # never trust an entry whose key_id is not its key's
        try:
            Ed25519PublicKey.from_public_bytes(base64.b64decode(s["public_key"])).verify(sig, data)
            return s["key_id"]
        except InvalidSignature:
            continue
    return None


def linux_block(comp, version, download_dir, signers=None):
    """A component's Linux package as the catalog lists it, or None (the item then keeps
    its Windows asset alone; the reason is printed, the run does not fail).

    Listed only when the same release carries `<asset>.sig` (the provider's one-line
    detached signature) and it verifies under a key in `signers` (SIGNERS_LINUX)."""
    spec = comp["linux"]
    name = spec["asset"].format(v=version)
    signers = SIGNERS_LINUX if signers is None else signers
    if not signers:
        info(f"{comp['name']}: no Linux signing key is delegated yet (SIGNERS_LINUX is empty); "
             f"{name} is not listed, the item keeps its Windows asset")
        return None
    tag = release_tag(comp, version)
    try:
        rel = api_json(f"/repos/{ORG}/{comp['repo']}/releases/tags/{tag}")
    except urllib.error.HTTPError as e:
        warn(f"{comp['name']}: release {comp['repo']}@{tag} not found (HTTP {e.code}); no Linux asset")
        return None
    assets = {a.get("name"): a for a in rel.get("assets", [])}
    asset, sig_asset = assets.get(name), assets.get(name + ".sig")
    if asset is None:
        info(f"{comp['name']}: {comp['repo']}@{tag} has no {name}; no Linux asset")
        return None
    if sig_asset is None:
        warn(f"{comp['name']}: {comp['repo']}@{tag} has no {name}.sig (not signed yet); Linux asset not "
             "listed until the signing provider has signed it")
        return None
    dest = os.path.join(download_dir, name)
    try:
        if os.path.exists(dest) and os.path.getsize(dest) == asset["size"]:
            size, sha = hash_file(dest)
        else:
            info(f"{comp['name']}: downloading {asset['browser_download_url']}")
            size, sha = download(asset["browser_download_url"], dest)
        sig_dest = dest + ".sig"
        download(sig_asset["browser_download_url"], sig_dest)
        with open(sig_dest, "r", encoding="ascii", errors="replace") as f:
            sig_text = f.read(4096)
    except (urllib.error.URLError, OSError) as e:
        warn(f"{comp['name']}: download of {name} or its .sig failed ({e}); no Linux asset")
        return None
    if size != asset["size"] or (asset.get("digest") and asset["digest"] != "sha256:" + sha):
        warn(f"{comp['name']}: {name} does not match its release's size/digest; no Linux asset")
        return None
    kid = verify_detached(dest, sig_text, signers)
    if kid is None:
        warn(f"{comp['name']}: {name}.sig does not verify under any key in SIGNERS_LINUX; Linux asset not listed")
        return None
    info(f"{comp['name']}: {name} {size} bytes sha256={sha} ed25519 key {kid}")
    return {
        "version": version,
        "file": name,
        "size": size,
        "sha256": sha,
        "key_id": kid,
        "urls": [asset["browser_download_url"], f"{API}/repos/{ORG}/{comp['repo']}/releases/assets/{asset['id']}"],
        "package": spec["package"],
    }


def cmake_set_value(repo, spec, tag):
    """The literal a provider's CMake file sets a variable to at a tag, as X.Y.Z, or None."""
    text = repo_file(repo, spec["file"], tag)
    if text is None:
        return None
    # Line-anchored: a comment quoting the shape (`# ... set(KEY "vX.Y.Z"`) is not the value.
    m = re.search(r'(?m)^[ \t]*set\(\s*' + re.escape(spec["cmake_set"]) + r'\s+"([^"]+)"', text)
    if not m or not SEMVER_RE.match(m.group(1)):
        warn(f"{repo}@{tag}: no usable {spec['cmake_set']} in {spec['file']}; omitted, not guessed")
        return None
    return SEMVER_RE.match(m.group(1)).group(1)


def nsis_define_value(repo, spec, tag):
    """The X.Y.Z an installer script `!define`s a name to at a tag, or None."""
    text = repo_file(repo, spec["file"], tag)
    if text is None:
        return None
    # Line-anchored, like cmake_set_value: a comment quoting the define is not it.
    m = re.search(r'(?m)^[ \t]*!define\s+' + re.escape(spec["nsis_define"]) + r'\s+"([^"]+)"', text)
    if not m or not SEMVER_RE.match(m.group(1)):
        warn(f"{repo}@{tag}: no usable !define {spec['nsis_define']} in {spec['file']}; omitted, not guessed")
        return None
    return SEMVER_RE.match(m.group(1)).group(1)


def json_key_value(repo, spec, tag):
    """The X.Y.Z a JSON file gives a top-level key at a tag, or None."""
    text = repo_file(repo, spec["file"], tag)
    if text is None:
        return None
    try:
        value = json.loads(text).get(spec["json_key"])
    except (ValueError, AttributeError):
        value = None
    m = SEMVER_RE.match(value) if isinstance(value, str) else None
    if not m:
        warn(f"{repo}@{tag}: no usable {spec['json_key']} in {spec['file']}; omitted, not guessed")
        return None
    return m.group(1)


def pin_version(comp, pin):
    """X.Y.Z of a versions.json pin, or None when the pin is not the component's
    tag shape (<tag_prefix>vX.Y.Z; the prefix is empty for every other component)."""
    prefix = comp.get("tag_prefix", "")
    if not pin or not pin.startswith(prefix):
        return None
    m = SEMVER_RE.match(pin[len(prefix):])
    if not m or (prefix and not pin[len(prefix):].startswith("v")):
        return None
    return m.group(1)


def release_tag(comp, version):
    """The release tag of a component's version X.Y.Z."""
    return comp.get("tag_prefix", "") + "v" + version


def verified_runtime_range(comp, version, tag, exact):
    """(min, max) of the runtime range a provider verified for THIS release, or None.

    Read from the provider's default branch first (raising verified_max there is how
    a header-identical runtime release becomes listed, with no rebuild), then at the
    release tag. A file is used only if it describes `version` and its `build` is the
    runtime the release was built at; anything else falls back to the exact pin."""
    spec = comp["runtime_range"]
    for ref in ("HEAD", tag):
        text = repo_file(comp["repo"], spec["file"], ref)
        if text is None:
            continue
        try:
            doc = json.loads(text)
        except ValueError:
            warn(f"{comp['repo']}:{spec['file']}@{ref} is not JSON; ignored")
            continue
        rng = doc.get("runtime_range") or {}
        described = doc.get("recommended") or (doc.get("windows") or {}).get("version")
        if described != version:
            continue  # main already describes a later release: try the tag
        lo, hi, build = rng.get("min"), rng.get("verified_max"), rng.get("build")
        if not all(isinstance(v, str) and SEMVER_RE.match(v) for v in (lo, hi, build)):
            warn(f"{comp['name']}@{ref}: runtime_range incomplete; using the exact pin")
            return None
        lo, hi, build = (SEMVER_RE.match(v).group(1) for v in (lo, hi, build))
        if build != exact or not (_ver(lo) <= _ver(exact) <= _ver(hi)):
            warn(f"{comp['name']}@{ref}: runtime_range {lo}..{hi} (build {build}) does not "
                 f"contain the release's pin {exact}; using the exact pin")
            return None
        return lo, hi
    return None


def build_extra_components(versions, verifier, download_dir):
    """Schema-2-only components, in the schema-1 component shape plus
    `runtime_exact`. A component with no pin has no release yet: not listed."""
    out = {}
    for comp in V2_ONLY_COMPONENTS:
        pin = versions.get(comp["pin"])
        if pin is None:
            info(f"{comp['name']}: no versions.json pin (no release yet); not listed")
            continue
        version = pin_version(comp, pin)
        if version is None:
            warn(f"versions.json[{comp['pin']}] = {pin!r} is not {comp.get('tag_prefix', '')}vX.Y.Z; "
                 "component skipped")
            continue
        tag = release_tag(comp, version)
        entry = {"recommended": version}
        if "runtime_exact" in comp:
            exact = cmake_set_value(comp["repo"], comp["runtime_exact"], tag)
            if exact is None:
                # Without the pin the item would read as "any runtime": never list that.
                warn(f"{comp['name']}: its runtime pin is unreadable at {tag}; not listed")
                continue
            entry["runtime_exact"] = exact
            entry["requires"] = {"runtime": ">=" + exact}
            rng = verified_runtime_range(comp, version, tag, exact) if "runtime_range" in comp else None
            if rng:
                entry["runtime_range"] = {"min": rng[0], "max": rng[1]}
                entry["requires"] = {"runtime": ">=" + rng[0]}
        elif "floor" in comp:
            if "consumer_floor" in comp["floor"]:
                floor = declared_floor(comp["floor"]["consumer_floor"], tag)
            elif "nsis_define" in comp["floor"]:
                floor = nsis_define_value(comp.get("source_repo", comp["repo"]), comp["floor"], tag)
            elif "json_key" in comp["floor"]:
                floor = json_key_value(comp.get("source_repo", comp["repo"]), comp["floor"], tag)
            else:
                floor = cmake_set_value(comp["repo"], comp["floor"], tag)
            if floor:
                entry["requires"] = {"runtime": ">=" + floor}
            elif comp.get("floor_required"):
                # Its installer aborts on an older runtime: listed without the
                # floor it would be offered where it cannot install.
                warn(f"{comp['name']}: its runtime floor is unreadable at {tag}; not listed")
                continue
        win = windows_block(comp, version, verifier, download_dir)
        if win:
            entry["windows"] = win
        if "linux" in comp:
            lin = linux_block(comp, version, download_dir)
            if lin:
                entry["linux"] = lin
        out[comp["name"]] = entry
    return out


def git_head():
    try:
        return subprocess.run(["git", "-C", REPO_ROOT, "rev-parse", "HEAD"], capture_output=True,
                              text=True, check=True).stdout.strip()
    except (OSError, subprocess.CalledProcessError):
        return "unknown"


def iso_z(dt):
    return dt.strftime("%Y-%m-%dT%H:%M:%SZ")


def load_previous(src):
    """The currently published catalog, trusted only if its signature verifies."""
    try:
        if re.match(r"^https?://", src):
            req = lambda u: urllib.request.Request(u, headers={"User-Agent": "displayxr-gen-catalog"})
            with urllib.request.urlopen(req(src), timeout=60) as r:
                data = r.read()
            with urllib.request.urlopen(req(src + ".sig"), timeout=60) as r:
                sig_text = r.read()
        else:
            with open(src, "rb") as f:
                data = f.read()
            with open(src + ".sig", "rb") as f:
                sig_text = f.read()
    except (OSError, urllib.error.URLError) as e:
        warn(f"previous catalog {src} unavailable ({e}); no carry-forward")
        return None
    try:
        sig = base64.b64decode(sig_text.strip(), validate=True)
    except ValueError:
        sig = b""
    if not verify_bytes(data, sig):
        warn(f"previous catalog {src} does not verify; ignoring it")
        return None
    return json.loads(data)


def build_catalog(versions, verifier, download_dir, previous=None):
    now = datetime.datetime.now(datetime.timezone.utc).replace(microsecond=0)
    components = {}
    MANIFESTS.clear()
    for comp in COMPONENTS:
        pin = versions.get(comp["pin"])
        m = SEMVER_RE.match(pin or "")
        if not m:
            warn(f"versions.json[{comp['pin']}] = {pin!r} is not vX.Y.Z; component skipped")
            continue
        version = m.group(1)
        tag = "v" + version
        entry = {"recommended": version}
        if "kind" in comp:
            entry["kind"] = comp["kind"]

        # A display plug-in's own manifest first; the per-vendor parsing below is
        # the fallback for releases that predate it.
        manifest = fetch_detect_manifest(comp, tag) if comp.get("kind") == "display_plugin" else None
        runtime_pin = SEMVER_RE.match(versions.get("runtime") or "")
        if manifest is not None and manifest.get("floor") and runtime_pin and \
                _ver(manifest["floor"]) > _ver(runtime_pin.group(1)):
            # A floor no runtime in this catalog satisfies would make every
            # `ensure-for` that detects this plug-in exit 40 on every machine. The
            # manifest is wrong or ahead of the runtime pin: ignore ALL of it (its
            # rules too) and use the fallback, as for a release without one.
            warn(f"{comp['name']}: {DETECT_MANIFEST} requires runtime >={manifest['floor']}, above "
                 f"the pinned runtime {runtime_pin.group(1)}; manifest ignored, using the fallback")
            manifest = None
        if manifest is not None:
            MANIFESTS[comp["name"]] = manifest

        floor = None
        if manifest is not None:
            floor = manifest.get("floor")
        elif comp["name"] == "leia_plugin":
            floor = leia_floor(tag)
        elif comp["name"] == "browser":
            floor = browser_floor(tag)
        if floor:
            entry["requires"] = {"runtime": ">=" + floor}

        win = windows_block(comp, version, verifier, download_dir,
                            (manifest or {}).get("registry_version"))
        if not win and previous:
            # The new pin is not listable (typically: a release whose signed asset
            # has not replaced the unsigned CI one yet). Keep serving the last
            # verified, signed installer rather than making the component
            # unfetchable; windows.version says which one it is.
            old = previous.get("components", {}).get(comp["name"], {}).get("windows")
            if old and old.get("signer") in SIGNERS_WINDOWS:
                warn(f"{comp['name']}: carrying forward the previously listed {old.get('file')}")
                win = old
        if win:
            entry["windows"] = win
        if manifest is not None:
            entry["detect"] = manifest["detect"]
        elif comp["name"] == "leia_plugin":
            entry["detect"] = leia_detect(tag)
        components[comp["name"]] = entry

    return {
        "schema": 1,
        "serial": int(now.timestamp()),
        "generated": iso_z(now),
        "expires": iso_z(now + datetime.timedelta(days=EXPIRY_DAYS)),
        "channel": "stable",
        "source": {"versions_json_sha": git_head()},
        "signers": {"windows": list(SIGNERS_WINDOWS)},
        "components": components,
    }


def canonical_bytes(catalog):
    return (json.dumps(catalog, indent=1, sort_keys=False, ensure_ascii=False) + "\n").encode("utf-8")


# --------------------------------------------------------------------------- schema 2 (ADR-064)
#
# Schema 2 is a SEPARATE document (catalog/v2/stable.json). Deployed dxr-get builds
# accept `schema == 1` only and treat anything else as offline, so schema 1 keeps
# being generated exactly as above and schema 2 is derived from it: a pure function
# of the schema-1 dict, with no network access and no second look at the assets.
# What schema 1 does not know (class ABI ranges, uninstall, trust tier, licence
# terms) is left out, never guessed. Spec: docs/specs/runtime/component-catalog.md.

V2_PUBLISHER = "displayxr"
V2_PLATFORM_WINDOWS = "windows-x64"
V2_PLATFORM_LINUX = "linux-x86_64"
DEB_PACKAGE_RE = re.compile(r"^[a-z0-9][a-z0-9+.-]+$")

# Facts about the first-party components that schema 1 carries only implicitly.
# Item `name`s follow the platform naming rule: "DisplayXR" is the platform (the
# runtime keeps "DisplayXR Runtime"); every component that runs on it is
# "DXR <App>", the same string as its Add/Remove Programs DisplayName.
# `uninstall` is deliberately absent for the runtime: dxr-get never removes the
# trunk. The three schema-2-only providers get theirs once their installers'
# key names have been read from a release.
# Keyed by the schema-1 component name (the versions.json field).
V2_ITEMS = {
    # §5.6.6: the signed tool that builds a research-only model on the user's
    # machine from its official checkpoint. Its release facts (repo, tag shape,
    # asset name, registry_version) are its V2_ONLY_COMPONENTS row, its pin the
    # versions.json field `model_builder` (first release model-builder-v1.0.0).
    # It is not a research item (no badge: that belongs to the research-only
    # models it builds, on their own rows). It stays out of every default set
    # because it is never recommended and never detected (validate_v2 refuses
    # either on a model_builder), and installing it builds nothing.
    "model_builder": {
        "id": "open-conversion-model-builder",
        "class": "model_builder",
        "registered_id": "open-model-builder",
        "name": "DXR Model Builder",
        "summary": "Builds research-only 2D-to-3D models on this PC from their official files. "
                   "Builds nothing by itself.",
        "license": {"class": "open", "spdx": "BSL-1.0"},
        "uninstall": {
            "path": "HKLM\\Software\\DisplayXR\\ModelBuilders\\open-model-builder\\UninstallString",
            "args": ["/S"],
        },
    },
    "runtime": {
        "id": "runtime",
        "class": "runtime",
        "name": "DisplayXR Runtime",
    },
    "leia_plugin": {
        "id": "leia-sr",
        "class": "display_processor",
        "registered_id": "leia-sr",
        "name": "DXR Leia SR Plug-in",
        # Where the plug-in's own installer leaves its uninstall command (its
        # Add/Remove Programs key, installer/DisplayXRLeiaSRInstaller.nsi).
        "uninstall": {
            "path": "HKLM\\Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\DisplayXRLeiaSR\\UninstallString",
            "args": ["/S"],
        },
        # The plug-in needs a LeiaSR runtime on the machine (1.34.8 or later). Leia ships
        # it signed by Leia, Inc.; where it is fetched from is the asset_source below.
        #
        # It is installed only on a machine with NO LeiaSR runtime at all. Present means: a 1.39+
        # runtime (InstalledVersion), the runtime's Add/Remove Programs entry, or the
        # `SR Service` Windows service, which every LeiaSR runtime installs (1.34.x included,
        # e.g. a display maker's) and its uninstaller removes. Not the Dimenco key: 1.39's
        # uninstaller leaves it behind (Leia ST-6026), so it read as a ghost install.
        # LeiaSR's installer is 32-bit NSIS, so its Add/Remove Programs entry is in the 32-bit
        # view; dxr-get reads the 64-bit view, so the paths name WOW6432Node explicitly
        # (both verified on a clean Windows box, 2026-12-03). This entry carries a
        # `replace` below, which is SWITCHED OFF. Upgrading an older runtime in place
        # (David, 2026-12-03) is allowed once Leia's installer keeps a display maker's
        # install-time settings across its uninstall-before-install (Leia ST-6025: the
        # SpatialLabs variant, skin, notifications, server address). Until the source
        # offers that build, present copies are left alone. To switch it on, set
        # `replace_from_asset` to the first such version: the rule is then emitted only
        # while the listed asset is that build or newer.
        # `dxr-get` compares A.B.C only (it stops at '+'), so the floor has no build number.
        "external": [
            {
                "kind": "external",
                "name": "LeiaSR Runtime",
                "min_version": "1.34.8",
                # Source: the public GitHub releases of LeiaInc/LeiaSR-Runtime. Leia never
                # replaces a release's assets in place (a fix ships as a new tag), so the
                # size and sha256 pinned here stay valid for that tag. The release is chosen
                # by the rules in pick_release(): a published (never draft) `v` tag, never
                # `/releases/latest` (the repository's probe-vX.Y.Z line can hold it), the
                # highest version, a final over any prerelease, and only a release that also
                # publishes the licence. The installer is downloaded, size- and sha256-checked
                # against the release and Authenticode-checked here; dxr-get re-checks all of
                # it on the machine.
                "asset_source": {"org": "LeiaInc", "repo": "LeiaSR-Runtime",
                                 "select": "highest_version",
                                 "tag_re": r"^v\d+\.\d+\.\d+(?:-[0-9A-Za-z.-]+)?$",
                                 "asset_re": r"^LeiaSR-Runtime-.*-win64\.exe$",
                                 # /SOURCE=displayxr tags installs DisplayXR triggers
                                 # (InstallSource under ...\LeiaSR\Install). A silent
                                 # install keeps a newer runtime: it never downgrades.
                                 "args": ["/S", "/SOURCE=displayxr"],
                                 "registry_version": "HKLM\\SOFTWARE\\LeiaInc\\LeiaSR\\Install\\InstalledVersion",
                                 # Its licence, on the same release (byte-identical to the text
                                 # previously published in Leia's download folder).
                                 "terms_re": r"^LeiaSR-Runtime-EULA\.txt$"},
                "detect": [
                    {"kind": "registry_sz_min", "key": "HKLM\\SOFTWARE\\LeiaInc\\LeiaSR\\Install",
                     "value": "InstalledVersion", "min": "1.34.8",
                     "note": "LeiaSR runtime 1.39 or later, registered by its own installer"},
                    {"kind": "registry_sz_min",
                     "key": "HKLM\\SOFTWARE\\WOW6432Node\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\Simulated Reality Platform",
                     "value": "DisplayVersion", "min": "1.34.8",
                     "note": "LeiaSR runtime, by its Add/Remove Programs entry"},
                    {"kind": "service_exists", "name": "SR Service",
                     "note": "an earlier LeiaSR runtime, for example one the display maker installed; "
                             "left as it is"},
                ],
                "replace_from_asset": None,  # None = off; "1.39.X" = the ST-6025 build
                # Older than what the catalog lists (the version as Add/Remove Programs
                # records it on every release, 1.34.x included). Never a downgrade:
                # dxr-get's guard reads `version_from` and keeps anything not older.
                "replace": {
                    "notice": ("This updates the LeiaSR runtime on this computer to the version "
                               "DisplayXR uses. Your display's settings are kept. To go back to "
                               "your display maker's version, reinstall it from the display maker."),
                    "version_from": [
                        "HKLM\\SOFTWARE\\LeiaInc\\LeiaSR\\Install\\InstalledVersion",
                        "HKLM\\SOFTWARE\\WOW6432Node\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\Simulated Reality Platform\\DisplayVersion",
                    ],
                    "when": [[{"kind": "registry_sz_below",
                               "key": "HKLM\\SOFTWARE\\WOW6432Node\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\Simulated Reality Platform",
                               "value": "DisplayVersion", "below": "@asset"}]],
                },
                "info_url": "https://github.com/LeiaInc/LeiaSR-Runtime",
            },
        ],
    },
    "browser": {
        "id": "browser",
        "class": "app",
        "name": "DXR Browser",
        # The browser installer's Add/Remove Programs key (browser-pvt
        # installer/DisplayXRBrowserInstaller.nsi, `!define ARP`).
        "uninstall": {
            "path": "HKLM\\Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\DisplayXR Browser\\UninstallString",
            "args": ["/S"],
        },
    },
    # --- schema 2 only (V2_ONLY_COMPONENTS) ---
    "conversion_open": {
        "id": "open-conversion",
        "class": "conversion_provider",
        "registered_id": "open-conversion",
        "name": "DXR Open Conversion",
        "summary": "2D-to-3D conversion with open models. Needs no vendor software.",
        # ADR-064 §7: a setup UI pre-ticks it, so "Convert to 3D" exists on a
        # machine whose display vendor ships no converter.
        "recommended": True,
    },
    "leia_conversion": {
        "id": "leia-conversion",
        "class": "conversion_provider",
        "registered_id": "leia-conversion",
        # User-facing strings name neither the vendor's converter technology nor
        # how it works: the item, its summary and its prerequisite are plain.
        "name": "DXR Leia Conversion",
        "summary": "2D-to-3D conversion from the display maker.",
        # Declared and detected only (spec § Requires): NeurD has its own
        # installer, licence and update channel; DisplayXR never fetches it.
        # Facts confirmed with the provider's maintainers and read from its code
        # (displayxr-leia-conversion: `MinVersion` default in leia_conv_plugin.cpp,
        # the search order in leia_lift_neurd.cpp / leia_conv_neurd_posix.cpp):
        #
        #   - The public download is the build that is free on Leia displays,
        #     `NeurD-Runtime-<version>-leia-win64.exe` on the latest release of
        #     LeiaInc/NeurD-Runtime (signed by Leia, Inc.). `asset_source` says
        #     where; resolve_external_assets() turns it into the entry's Windows
        #     `asset` (url, sha256, size, signer) at generation time. When that
        #     release cannot be read or verified, the entry stays declared and
        #     detected only, as before.
        #   - Floor: 0.4.6 on Windows (the provider's `MinVersion`). On Linux
        #     0.4.6 converts with a fixed pair of views and look-around needs
        #     0.5.0 (the first NeurD that exports NeurD_get_table_size).
        #   - Where the provider looks, in order. Windows: PATH, then the
        #     NEURD_PATH environment variable, then HKLM\SOFTWARE\LeiaInc\NeurD
        #     (default value = the directory, `Version` = the version). Linux:
        #     /opt/immersity/neurd-runtime (its VERSION.txt), then NEURD_PATH.
        #
        # What the entry below can say of that is the Windows registry leg and
        # the Windows floor. The rest is not expressible in schema 2 today
        # (component-catalog.md, "What an external prerequisite cannot say"):
        # one `min_version` for all platforms, detect rules with no platform
        # and only Windows facts, no "on PATH", no environment variable, no
        # version read from a file. No detector kind is invented here; the
        # rule's `note` says what it does not see.
        "external": [
            {
                "kind": "external",
                "name": "Leia conversion runtime",
                "min_version": "0.4.6",
                "asset_source": {"org": "LeiaInc", "repo": "NeurD-Runtime",
                                 "asset_re": r"NeurD-Runtime-[0-9][^/]*-leia-win64\.exe",
                                 "args": ["/S"],
                                 "registry_version": "HKLM\\SOFTWARE\\LeiaInc\\NeurD\\Version",
                                 # Its licence, published on the same release: becomes the
                                 # entry's `terms_url`, so the terms shown are those of the
                                 # build that is installed. The installer is run with /S,
                                 # which skips its own licence page.
                                 "terms_re": r"EULA\.txt",
                                 # Older releases of this same public build are replaced too:
                                 # one `replace` group per release, naming the exact Version
                                 # its installer wrote (= the version part of its file name).
                                 # Exact, because dxr-get compares A.B.C only: to it
                                 # 0.5.2-rc6 and 0.5.2-rc8 are equal, so an "older than" or
                                 # "any other" rule would also put a newer build back.
                                 "superseded": {
                                     "version_re": r"NeurD-Runtime-([0-9][^/]*)-leia-win64\.exe",
                                     "when": {"kind": "registry_sz_equals",
                                              "key": "HKLM\\SOFTWARE\\LeiaInc\\NeurD",
                                              "value": "Edition", "equals": "leia"}}},
                "detect": [
                    {"kind": "registry_sz_min", "key": "HKLM\\SOFTWARE\\LeiaInc\\NeurD",
                     "value": "Version", "min": "0.4.6",
                     "note": "registered by its own installer; a copy found only on PATH "
                             "or through an environment variable is not seen by this rule"},
                ],
                # An internal or research build already on the machine is replaced by
                # the public build above when leia-conversion is installed or updated
                # (ADR-064 §6, Amendment 1). The installer writes `Edition` (internal |
                # leia | an OEM licence name) from the build after 0.5.1 on; a build
                # without it is told apart by the licensing library an OEM-licensed
                # edition ships in its install directory (the key's default value), and
                # from a public build of the same era by its Version string: public builds
                # carry `-leia` (`0.5.1-v0.5.1-leia1-DEV+214.4278742`), internal ones do not
                # (`0.5.0+207.36565b7`, `0.5.1-v0.5.1-rc3-QA+18.abcdef0`). Without that
                # third condition an installed leia1 would match, and with equal-version ->
                # replace every install/update of leia-conversion would reinstall the same
                # public build under UAC. `leia` only when its Version is
                # that of an older public release (`superseded` above), never an OEM edition, never a newer copy (dxr-get's
                # version guard), never on a machine with KeepExistingPrerequisites.
                # Emitted only with the resolved asset: there is nothing to replace with
                # otherwise.
                "replace": {
                    "when": [
                        [{"kind": "registry_sz_equals", "key": "HKLM\\SOFTWARE\\LeiaInc\\NeurD",
                          "value": "Edition", "equals": "internal"}],
                        [{"kind": "registry_value_absent", "key": "HKLM\\SOFTWARE\\LeiaInc\\NeurD",
                          "value": "Edition"},
                         {"kind": "file_absent_in_registry_dir", "key": "HKLM\\SOFTWARE\\LeiaInc\\NeurD",
                          "value": "", "file": "LexActivator.dll"},
                         {"kind": "registry_sz_lacks", "key": "HKLM\\SOFTWARE\\LeiaInc\\NeurD",
                          "value": "Version", "substring": "-leia"}],
                    ],
                },
            },
        ],
    },
    "ultraleap": {
        "id": "ultraleap",
        "class": "input_provider",
        "registered_id": "ultraleap",
        "name": "DXR Ultraleap Hands",
        "summary": "Hand tracking from an Ultraleap camera, as controllers and hand joints.",
        "external": [
            {
                "kind": "external",
                "name": "Ultraleap tracking software",
                "detect": [
                    {"kind": "file_exists",
                     "path": "C:\\Program Files\\Ultraleap\\LeapSDK\\lib\\x64\\LeapC.dll"},
                ],
                "info_url": "https://www.ultraleap.com/downloads/",
                # Ultraleap's own installer, from Ultraleap's own address: their licence
                # lets others pass the software on only with the camera, so DisplayXR
                # neither hosts nor bundles it. A front end offers it (`dxr-get
                # vendor-setup`), its window is shown, and the user accepts Ultraleap's
                # licence there. Not an `asset`: nothing installs it silently, and a client
                # that does not know the key shows `info_url` as before. The signer and the
                # address are compiled into dxr-get (get_vendor_setup.c); this only says
                # which version. To move it: download the new file, check that it is signed
                # "Ultraleap Limited", and change all four values.
                "vendor_setup": {
                    "id": "ultraleap-tracking",
                    "after": "Connect the camera once while this PC is online.",
                    "windows-x64": {
                        "version": "6.2.0",
                        "url": "https://s3.eu-west-1.amazonaws.com/downloads.ultraleap.com/software/"
                               "tracking-software/6.2.0/tracking-software-windows-6.2.0.exe",
                        "size": 629594088,
                        "sha256": "e219438dc5031af3dc75e115f277c4e6e33475bad21fee1e90a278e77f5fadf1",
                    },
                },
            },
        ],
    },
    "tracking_open": {
        "id": "open-tracking",
        "class": "tracking_provider",
        "registered_id": "open-tracking",
        # The same binary is also the hands input provider (ADR-034): one item,
        # because one installer lays down and removes both registrations.
        "also_provides": [{"class": "input_provider", "registered_id": "open-tracking-hands"}],
        "name": "DXR Open Tracking",
        "summary": "Head, eye and hand tracking from a webcam, with open models.",
        # Not `recommended`: it opens a camera, so a user picks it by name.
    },
    "shell": {
        # ADR-064 worked example. Not `recommended`: a setup UI lists it
        # unticked, and the user picks it.
        "id": "displayxr-shell",
        "class": "workspace_controller",
        "registered_id": "shell",
        "name": "DXR Shell",
        "summary": "Spatial desktop: several 3D apps side by side in one workspace, opened with a keyboard shortcut.",
        # The registration row's own UninstallString, which the workspace-controller
        # contract requires of every controller and requires to honour /S.
        "uninstall": {
            "path": "HKLM\\Software\\DisplayXR\\WorkspaceControllers\\shell\\UninstallString",
            "args": ["/S"],
        },
    },
}

# The demo apps (V2_ONLY_COMPONENTS): class `app`, the same as the browser. Names are
# their Add/Remove Programs DisplayName; `uninstall` is that ARP key's
# UninstallString, which every demo installer writes and which honours /S.
# None is `recommended`: a setup UI lists them unticked and the user picks.
def _demo_item(item_id, name, summary, arp_key):
    return {
        "id": item_id,
        "class": "app",
        "name": name,
        "summary": summary,
        "uninstall": {
            "path": f"HKLM\\Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\{arp_key}\\UninstallString",
            "args": ["/S"],
        },
    }


V2_ITEMS.update({
    "gauss_demo": _demo_item("splat-viewer", "DXR Splat Viewer",
                             "Demo app: views 3D Gaussian splat scenes.", "DisplayXRGaussianSplat"),
    "modelviewer_demo": _demo_item("model-viewer", "DXR Model Viewer",
                                   "Demo app: views glTF 3D models.", "DisplayXRModelViewer"),
    "mediaplayer_demo": _demo_item("media-player", "DXR Media Player",
                                   "Demo app: plays stereo photos and videos.", "DisplayXRMediaPlayer"),
    "avatar_demo": _demo_item("avatar", "DXR Avatar",
                              "Demo app: a see-through 3D avatar over the live screen.", "DisplayXRAvatar"),
    "earthview_demo": _demo_item("earthview", "DXR EarthView",
                                 "Demo app: streams 3D city views. Needs a Google Map Tiles API key.",
                                 "DisplayXREarthView"),
    "marble_demo": _demo_item("marble", "DXR Marble",
                              "Demo app: a marble maze that you tilt with the mouse or a gamepad.",
                              "DisplayXRMarble"),
})

# DXR Play: an app like the demos, not `recommended`. No `uninstall` rule yet, on
# purpose: its uninstaller's silent mode is not ready to be run unattended, so
# dxr-get does not offer it (`uninstall` answers 43) and the user removes the app
# from Windows' installed apps. Add the rule once a release has that fixed.
V2_ITEMS["play"] = {
    "id": "dxr-play",
    "class": "app",
    "name": "DXR Play",
    "summary": "Shows the games on this PC in 3D on a DisplayXR display.",
}

V2_CLASSES = ("runtime", "display_processor", "input_provider", "conversion_provider",
              "tracking_provider", "workspace_controller", "companion", "model_builder", "app", "sdk")
# Classes that register under an id (the runtime loads or spawns them, or, for a
# model_builder, `conv models fetch` runs it: ModelBuilders\<id>, §5.6.3).
V2_REGISTERED_CLASSES = ("display_processor", "input_provider", "conversion_provider",
                         "tracking_provider", "workspace_controller", "companion", "model_builder")
# The badge a front end shows on a `research: true` item (conversion-provider-discovery.md §5.6.6).
RESEARCH_BADGE = "Research preview (non-commercial)"
# Top-level keys of `dxr-get detect --json`, which also keys an object per item by
# its schema-1 name / id: an item must not take one of these names.
V2_RESERVED_IDS = ("edids", "usb", "display_plugins", "detected_items", "probe")
V2_ID_RE = re.compile(r"^[a-z0-9][a-z0-9-]*(\.[a-z0-9][a-z0-9-]*)?$")
V2_VERSION_REQ_RE = re.compile(r"^>=\d+\.\d+\.\d+$")
V2_VERSION_RE = re.compile(r"^\d+\.\d+\.\d+$")


# A licence text that cannot be DOWNLOADED (a network error, not a mismatch) is retried
# after these pauses, in seconds. Tests set it to zeros.
TERMS_RETRY_BACKOFF_S = (5, 20, 60)
# The licences of the PREVIOUSLY published schema-2 catalog, by prerequisite name:
# {name: {terms_url, terms_sha256, terms_size}}. Set by `generate --previous-v2`.
PREVIOUS_TERMS = {}
# Prerequisites whose licence could not be fetched on this run and were not carried
# forward: listed declared only, and reported by `pending` so the run is repeated.
TERMS_PENDING = set()


def previous_terms_v2(catalog2):
    """{external name: {terms_url, terms_sha256, terms_size}} of a schema-2 catalog."""
    out = {}
    for item in (catalog2 or {}).get("items", []):
        for r in item.get("requires", []):
            if (r.get("kind") == "external" and isinstance(r.get("terms_url"), str)
                    and re.fullmatch(r"[0-9a-f]{64}", str(r.get("terms_sha256", "")))):
                out.setdefault(r["name"], {"terms_url": r["terms_url"], "terms_sha256": r["terms_sha256"],
                                           "terms_size": r.get("terms_size")})
    return out


def fetch_terms(name, url, want_sha, want_size, download_dir, tag):
    """Download a licence text and hash it here, at generation. Every client checks the text
    it shows against `terms_sha256` and refuses on a mismatch (dxr-get exit 21), so a stale or
    wrong hash published in the catalog would make the prerequisite uninstallable everywhere:
    it is caught here instead. @p want_sha / @p want_size are the publisher's claims (None =
    no claim). Returns {terms_url, terms_sha256, terms_size}, or None (logged).

    Only a REAL mismatch (size or hash) refuses the licence. A download that fails on the
    network is retried (TERMS_RETRY_BACKOFF_S); if it still fails, the licence is PENDING:
    the previously published one is kept when it is at the same URL and the publisher's hash
    and size are unchanged (the text the clients will fetch is the one already published),
    otherwise the prerequisite is declared only for this run and `pending` reports it. One
    network error never delists a prerequisite that was listed."""
    dest = os.path.join(download_dir, f"terms-{tag}")
    err = None
    for attempt in range(len(TERMS_RETRY_BACKOFF_S) + 1):
        if attempt:
            time.sleep(TERMS_RETRY_BACKOFF_S[attempt - 1])
        try:
            got_size, got_sha = download(url, dest)
            err = None
            break
        except (urllib.error.URLError, OSError) as e:
            err = e
            warn(f"{name}: licence {url} could not be downloaded ({e}); attempt {attempt + 1}")
    if err is not None:
        prev = PREVIOUS_TERMS.get(name)
        if (prev and prev.get("terms_url") == url and want_sha is not None and prev.get("terms_sha256") == want_sha
                and (want_size is None or prev.get("terms_size") == want_size)):
            warn(f"{name}: licence pending (network); the publisher's hash and size are unchanged, "
                 f"so the previously published licence {want_sha} is kept")
            return dict(prev)
        warn(f"{name}: licence pending (network) and nothing unchanged to keep; declared only on this run")
        TERMS_PENDING.add(name)
        return None
    if got_size <= 0:
        warn(f"{name}: licence {url} is empty")
        return None
    if want_size is not None and got_size != want_size:
        warn(f"{name}: licence {url} is {got_size} bytes, its publisher says {want_size}")
        return None
    if want_sha is not None and got_sha != want_sha:
        warn(f"{name}: licence {url} hashes to {got_sha}, its publisher says {want_sha}")
        return None
    return {"terms_url": url, "terms_sha256": got_sha, "terms_size": got_size}


def terms_from_release_asset(name, asset, download_dir):
    """A licence published as a release asset -> {terms_url, terms_sha256, terms_size}. The
    text is always downloaded and hashed here; when GitHub gives the asset a digest, the two
    must agree. None when it cannot be established."""
    url = str(asset.get("browser_download_url", ""))
    if not url.startswith("https://"):
        return None
    digest = str(asset.get("digest") or "")
    want_sha = digest[7:] if digest.startswith("sha256:") and re.fullmatch(r"[0-9a-f]{64}", digest[7:]) else None
    size = asset.get("size")
    want_size = size if isinstance(size, int) and not isinstance(size, bool) else None
    tag = f"{asset.get('id', 'x')}-{os.path.basename(str(asset.get('name', 'EULA')))}"
    return fetch_terms(name, url, want_sha, want_size, download_dir, tag)


def release_version_key(tag):
    """Semver order of a `vX.Y.Z[-pre]` tag, or None when it is not one: a prerelease sorts
    below the final of the same X.Y.Z (v1.39.1-rc2-QA < v1.39.1), and prereleases of one
    X.Y.Z compare by their runs of letters and digits, numbers numerically (rc2 < rc10)."""
    m = re.fullmatch(r"v(\d+)\.(\d+)\.(\d+)(?:-([0-9A-Za-z.-]+))?", tag or "")
    if not m:
        return None
    core = tuple(int(x) for x in m.group(1, 2, 3))
    if m.group(4) is None:
        return core + (1, ())
    ids = tuple((0, int(p), "") if p.isdigit() else (1, 0, p) for p in re.findall(r"\d+|[A-Za-z]+", m.group(4)))
    return core + (0, ids)


def pick_release(rels, src):
    """The release a `select: highest_version` source lists, from a GitHub release listing,
    or None. Eligible: published (not a draft), tag matching `tag_re` (never a probe- tag),
    carrying an asset matching `asset_re` AND a licence matching `terms_re` (a release
    without its licence is skipped, never listed). Among those, the highest final release;
    a prerelease only when no eligible final exists. Final = bare vX.Y.Z tag AND GitHub's
    `prerelease` flag false. Highest by version, never by date."""
    tag_rx, asset_rx = re.compile(src["tag_re"]), re.compile(src["asset_re"])
    terms_rx = re.compile(src["terms_re"]) if src.get("terms_re") else None
    best = {True: None, False: None}  # final?: (key, rel)
    for rel in rels or []:
        tag = str(rel.get("tag_name") or "")
        if rel.get("draft") or tag.startswith("probe-") or not tag_rx.fullmatch(tag):
            continue
        key = release_version_key(tag)
        names = [str(a.get("name", "")) for a in rel.get("assets", [])]
        if key is None or not any(asset_rx.fullmatch(n) for n in names):
            continue
        if terms_rx is None or not any(terms_rx.fullmatch(n) for n in names):
            continue
        # Final only when BOTH say so: a bare tag AND GitHub's prerelease flag false. A
        # suffixed tag (-rc2-QA) is a prerelease whatever the flag; a bare tag still flagged
        # prerelease is one too (a missing flag counts as prerelease).
        final = key[3] == 1 and rel.get("prerelease") is False
        if best[final] is None or key > best[final][0]:
            best[final] = (key, rel)
    pick = best[True] or best[False]
    return pick[1] if pick else None


def superseded_versions(rels, current_tag, version_re):
    """The installed-version strings of the published releases OLDER than `current_tag`, from
    a GitHub release listing: group 1 of `version_re` on each one's Windows installer name.
    Older by version, never by date; a draft, a newer release and one whose tag is not
    vX.Y.Z[-pre] are left out, as is the current release's own string."""
    cur = release_version_key(current_tag)
    rx, out, own = re.compile(version_re), [], set()
    if cur is None:
        return out
    for rel in rels or []:
        key = release_version_key(str(rel.get("tag_name") or ""))
        if key is None or rel.get("draft"):
            continue
        for a in rel.get("assets", []):
            m = rx.fullmatch(str(a.get("name", "")))
            if m and key < cur:
                out.append(m.group(1))
            elif m:
                own.add(m.group(1))
    return sorted(set(out) - own)


def resolve_external_assets(verifier, download_dir):
    """External prerequisites that name an `asset_source` (V2_ITEMS[...]["external"]):
    the Windows asset of the latest published release of that repository, downloaded,
    hashed and signer-checked like any item asset. Returns {external name: schema-1
    style windows block}. A source that cannot be read or verified is left out, so its
    entry stays declared and detected only: never listed unsigned or unverified."""
    out = {}
    if verifier is VERIFIERS["none"]:
        return out  # lists no Windows assets, so fetches nothing
    for meta in V2_ITEMS.values():
        for ext in meta.get("external", []):
            src = ext.get("asset_source")
            if not src or ext["name"] in out:
                continue
            if src.get("enabled") is False:
                info(f"{ext['name']}: download source switched off; declared and detected only")
                continue
            name, where = ext["name"], f"{src['org']}/{src['repo']}"
            try:
                if src.get("select") == "highest_version":
                    rel = pick_release(api_json(f"/repos/{where}/releases?per_page=100"), src)
                    if rel is None:
                        raise ValueError("no eligible published release")
                elif src.get("prerelease_ok"):
                    # `/releases/latest` skips pre-releases. A source that publishes only
                    # pre-releases takes its newest published one; a draft never (a token
                    # with access to the repository would see drafts too).
                    rels = [r for r in api_json(f"/repos/{where}/releases?per_page=30")
                            if not r.get("draft")]
                    rels.sort(key=lambda r: r.get("published_at") or "", reverse=True)
                    if not rels:
                        raise ValueError("no published release")
                    rel = rels[0]
                else:
                    rel = api_json(f"/repos/{where}/releases/latest")
            except (urllib.error.URLError, OSError, ValueError) as e:
                warn(f"{name}: no published release readable in {where} ({e}); declared only")
                continue
            rx = re.compile(src["asset_re"])
            asset = next((a for a in rel.get("assets", []) if rx.fullmatch(a.get("name", ""))), None)
            if asset is None:
                warn(f"{name}: {where}@{rel.get('tag_name')} has no asset matching {src['asset_re']}; declared only")
                continue
            # vX.Y.Z, or vX.Y.Z-<pre-release> (a QA build published for testing): X.Y.Z
            m = re.match(r"^v?(\d+\.\d+\.\d+)(?:-[0-9A-Za-z.-]+)?$", rel.get("tag_name", ""))
            if not m:
                warn(f"{name}: {where} tag {rel.get('tag_name')!r} is not vX.Y.Z[-pre]; declared only")
                continue
            version = m.group(1)
            dest = os.path.join(download_dir, asset["name"])
            try:
                if os.path.exists(dest) and os.path.getsize(dest) == asset["size"]:
                    size, sha = hash_file(dest)
                else:
                    info(f"{name}: downloading {asset['browser_download_url']}")
                    size, sha = download(asset["browser_download_url"], dest)
            except (urllib.error.URLError, OSError) as e:
                warn(f"{name}: download of {asset['name']} failed ({e}); declared only")
                continue
            if size != asset["size"] or (asset.get("digest") and asset["digest"] != "sha256:" + sha):
                warn(f"{name}: {asset['name']} does not match its release's size/digest; declared only")
                continue
            signer = verifier(dest)
            if signer not in SIGNERS_WINDOWS:
                warn(f"{name}: {asset['name']} signer {signer!r} not in {SIGNERS_WINDOWS}; declared only")
                continue
            info(f"{name}: {asset['name']} {size} bytes sha256={sha} signer={signer!r}")
            terms = None
            if not src.get("terms_re"):
                # Every installable prerequisite names its licence: it is installed silently,
                # so a DisplayXR front end is where it is accepted (dxr-get.md).
                warn(f"{name}: source names no licence (`terms_re`); declared only "
                     "(never installed without its licence)")
                continue
            if src.get("terms_re"):
                # Its licence, on the same release. A source that names one and does not
                # publish it (or whose text cannot be hashed) is not listed: a prerequisite
                # that names a licence is never installed without that text being accepted.
                trx = re.compile(src["terms_re"])
                tasset = next((a for a in rel.get("assets", [])
                               if trx.fullmatch(a.get("name", ""))
                               and str(a.get("browser_download_url", "")).startswith("https://")), None)
                terms = terms_from_release_asset(name, tasset, download_dir) if tasset else None
                if terms is None:
                    warn(f"{name}: {where}@{rel.get('tag_name')} has no licence matching {src['terms_re']} "
                         "with a known sha256; declared only (never installed without its licence)")
                    continue
            out[name] = {
                "version": version,
                "file": asset["name"],
                "size": size,
                "sha256": sha,
                "signer": signer,
                "urls": [asset["browser_download_url"],
                         f"{API}/repos/{where}/releases/assets/{asset['id']}"],
                "args": list(src["args"]),
                "registry_version": src["registry_version"],
            }
            if terms:
                out[name].update(terms)
            old = src.get("superseded")
            if old:
                # Not established = no such group: an older copy then stays, as before.
                try:
                    rels = api_json(f"/repos/{where}/releases?per_page=100")
                    versions = superseded_versions(rels, rel.get("tag_name"), old["version_re"])
                except (urllib.error.URLError, OSError, ValueError) as e:
                    warn(f"{name}: older releases of {where} not readable ({e}); older copies are not replaced")
                    versions = []
                vkey, vname = src["registry_version"].rsplit("\\", 1)
                out[name]["replace_when"] = [
                    [dict(old["when"]),
                     {"kind": "registry_sz_equals", "key": vkey, "value": vname, "equals": v}]
                    for v in versions]
    return out


# The display probe (dxr-get.md § Detection, kind `probe`): a small program the display
# vendor signs and publishes as its own release line, `probe-vX.Y.Z`. The vendor's
# release is mirrored byte for byte into the Leia plug-in repo (same tag), because the
# Linux build needs a first-party detached signature and the signing provider signs only
# DisplayXR repos. dxr-get runs it to recognise a display before any of the vendor's software is
# installed. One asset per platform plus SHA256SUMS; a release may carry only some of
# them (they ship platform by platform), and the rule lists the ones that verify.
PROBE_SOURCE = {
    "org": "DisplayXR",
    "repo": "displayxr-leia-plugin",  # mirror of LeiaInc/LeiaSR-Runtime probe-vX.Y.Z
    "tag_re": r"^probe-v(\d+)\.(\d+)\.(\d+)$",
    "sums": "SHA256SUMS",
    "assets": {
        "windows-x64": "leiasr-probe-win64.exe",
        "windows-arm64": "leiasr-probe-winarm64.exe",
        "linux-x86_64": "leiasr-probe-linux-x86_64",
        "macos-arm64": "leiasr-probe-macos",  # universal Mach-O, published bare (no zip)
    },
    "item": "leia-sr",  # the schema-2 item whose detect list gets the rule
    "timeout_s": 15,
    "note": "the display vendor's probe found a connected display",
}
# Apple Team ID the macOS probe's Developer ID must carry, written into the rule for the
# macOS bundle to check (`codesign` / `spctl`). None would name no team.
PROBE_MAX_PAGES = 5  # release pages resolve_probe reads at most
PROBE_MACOS_TEAM_ID = "U94X68N2MW"  # Leia Inc., as on probe-v1.0.0's notarised build


def parse_sha256sums(text):
    """{file name: lowercase sha256} from a `sha256sum` listing (`<hex>  <name>` or `<hex> *<name>`)."""
    out = {}
    for line in text.splitlines():
        m = re.match(r"^([0-9A-Fa-f]{64})\s+\*?(\S.*?)\s*$", line)
        if m:
            out[os.path.basename(m.group(2))] = m.group(1).lower()
    return out


# A second copy of release assets, for networks where GitHub is slow or blocked (on
# some networks in China it delivers about 10 KB/s). `--mirror-base` names it; the
# copy of https://github.com/<o>/<r>/releases/download/<tag>/<file> lives at
# <base>/<o>/<r>/<tag>/<file>. dxr-get tries `urls` in order and moves on only when a
# host fails, never when it is merely slow, so a mirror is listed FIRST. It is listed
# only when it serves exactly the asset's bytes (size and sha256, checked here: dxr-get
# stops at a hash mismatch rather than trying the next URL). Only Authenticode assets: an
# ed25519 asset's `.sig` beside each URL is not mirrored.
GITHUB_RELEASE_URL_RE = re.compile(
    r"^https://github\.com/([A-Za-z0-9_.-]+)/([A-Za-z0-9_.-]+)/releases/download/([^/?#]+)/([^/?#]+)$")


def mirror_url_for(urls, base):
    """The mirror URL of an asset whose `urls` hold a GitHub release download URL, else None."""
    for u in urls or []:
        m = GITHUB_RELEASE_URL_RE.match(str(u))
        if m:
            return base.rstrip("/") + "/" + "/".join(m.groups())
    return None


def mirror_matches(url, size, sha256, timeout=120):
    """True when url serves exactly `size` bytes hashing to `sha256`. The copy is
    downloaded and hashed here, because dxr-get stops at a hash mismatch instead of
    trying its next URL: a damaged mirror copy must never be listed first."""
    req = urllib.request.Request(url, headers={"User-Agent": "displayxr-gen-catalog"})
    h, n = hashlib.sha256(), 0
    try:
        with urllib.request.urlopen(req, timeout=timeout) as r:
            if r.status != 200 or r.headers.get("Content-Length") != str(size):
                return False
            while True:
                chunk = r.read(1 << 20)
                if not chunk:
                    break
                n += len(chunk)
                if n > size:
                    return False
                h.update(chunk)
    except (urllib.error.URLError, OSError, ValueError):
        return False
    return n == size and h.hexdigest() == sha256


def add_mirror_urls(catalog2, base, check=mirror_matches):
    """Put the mirror copy first in every Authenticode asset's `urls` (items and external
    prerequisites) when the mirror serves the asset's exact bytes (size and sha256).
    Returns (listed, missing): file names."""
    if not base.startswith("https://"):
        raise ValueError("--mirror-base must be an https URL")
    listed, missing = [], []

    def visit(o):
        if isinstance(o, dict):
            sig = o.get("signature")
            if (isinstance(o.get("urls"), list) and isinstance(o.get("size"), int)
                    and isinstance(o.get("sha256"), str)
                    and isinstance(sig, dict) and sig.get("kind") == "authenticode"):
                url = mirror_url_for(o["urls"], base)
                if url and url not in o["urls"]:
                    if check(url, o["size"], o["sha256"]):
                        o["urls"] = [url] + o["urls"]
                        listed.append(o.get("file") or url)
                    else:
                        missing.append(o.get("file") or url)
            for v in o.values():
                visit(v)
        elif isinstance(o, list):
            for v in o:
                visit(v)

    visit(catalog2)
    info(f"mirror {base}: listed {', '.join(listed) or 'no files'}")
    if missing:
        info(f"mirror {base}: not (yet) there or not matching: {', '.join(missing)}")
    return listed, missing


def fetch_text_url(url, limit=1 << 20):
    req = urllib.request.Request(url, headers={"User-Agent": "displayxr-gen-catalog"})
    with urllib.request.urlopen(req, timeout=60) as r:
        return r.read(limit).decode("utf-8", "replace")


def resolve_probe(verifier, download_dir, linux_signers=None, source=None):
    """The `probe` detect rule for the newest published probe release, or None.

    Each platform asset of the release is downloaded and must equal both the release's
    size and SHA256SUMS; then its signer is checked the way that platform's engine
    checks it: Windows Authenticode by a SIGNERS_WINDOWS signer (needs the PowerShell
    verifier), Linux a detached Ed25519 signature (`<file>.sig` on the same release,
    produced by the first-party signing provider) by a key of `linux_signers`, carried
    inline in the rule. macOS is pinned by size and hash only and carries
    `developer_id` for its consumer to check. Anything missing or not checking out is a
    WARNING and leaves that platform (or the whole rule) out: a probe never fails the
    catalog build."""
    src = source or PROBE_SOURCE
    signers = SIGNERS_LINUX if linux_signers is None else linux_signers
    where = f"{src['org']}/{src['repo']}"
    if verifier is VERIFIERS["none"]:
        info("probe: no verifier on this run (a dry run); no probe rule")
        return None  # like resolve_external_assets: a dry run fetches nothing
    rx = re.compile(src["tag_re"])
    # The repo also carries the plug-in's own releases, so the probe line can sit past
    # the first page: read pages (newest first) until one holds a published probe.
    rels = []
    try:
        for page in range(1, PROBE_MAX_PAGES + 1):
            got = api_json(f"/repos/{where}/releases?per_page=100" + (f"&page={page}" if page > 1 else ""))
            got = got if isinstance(got, list) else []
            rels += got
            if len(got) < 100 or any(isinstance(r, dict) and rx.match(str(r.get("tag_name", "")))
                                     and not r.get("draft") and not r.get("prerelease") for r in got):
                break
    except (urllib.error.URLError, OSError, ValueError) as e:
        warn(f"probe: releases of {where} unreadable ({e}); no probe rule")
        return None
    probes = [r for r in rels if isinstance(r, dict) and rx.match(str(r.get("tag_name", "")))]
    # A draft has no public download URL; a pre-release is not a release to ship.
    published = [r for r in probes if not r.get("draft") and not r.get("prerelease")]
    if not published:
        if probes:
            kinds = sorted({"draft" if r.get("draft") else "pre-release" for r in probes})
            warn(f"probe: {where} has only {' / '.join(kinds)} probe releases "
                 f"({', '.join(r.get('tag_name', '?') for r in probes)}); a draft has no public download "
                 "URL -- publish it to have it listed. No probe rule")
        else:
            warn(f"probe: {where} has no published probe-vX.Y.Z release; no probe rule")
        return None
    rel = max(published, key=lambda r: tuple(int(x) for x in rx.match(r["tag_name"]).groups()))
    tag = rel["tag_name"]
    version = ".".join(rx.match(tag).groups())
    by_name = {a.get("name"): a for a in rel.get("assets", []) if isinstance(a, dict)}
    sums_asset = by_name.get(src["sums"])
    if sums_asset is None:
        warn(f"probe: {where}@{tag} has no {src['sums']}; no probe rule")
        return None
    try:
        sums = parse_sha256sums(fetch_text_url(sums_asset["browser_download_url"]))
    except (urllib.error.URLError, OSError, KeyError) as e:
        warn(f"probe: {src['sums']} of {where}@{tag} unreadable ({e}); no probe rule")
        return None
    pdir = os.path.join(download_dir, "probe-" + version)
    os.makedirs(pdir, exist_ok=True)
    assets = {}
    for platform, name in src["assets"].items():
        a = by_name.get(name)
        if a is None:
            warn(f"probe: {where}@{tag} has no {name}; no {platform} probe")
            continue
        want = sums.get(name)
        url = str(a.get("browser_download_url", ""))
        if want is None or not url.startswith("https://"):
            warn(f"probe: {name} is not in {src['sums']} (or has no https URL); no {platform} probe")
            continue
        dest = os.path.join(pdir, name)
        try:
            if os.path.exists(dest) and os.path.getsize(dest) == a.get("size"):
                size, sha = hash_file(dest)
            else:
                info(f"probe: downloading {url}")
                size, sha = download(url, dest)
        except (urllib.error.URLError, OSError) as e:
            warn(f"probe: download of {name} failed ({e}); no {platform} probe")
            continue
        if size != a.get("size") or sha != want or (a.get("digest") and a["digest"] != "sha256:" + sha):
            warn(f"probe: {name} does not match its release size / {src['sums']}; no {platform} probe")
            continue
        if size > PROBE_MAX_SIZE:
            warn(f"probe: {name} is larger than {PROBE_MAX_SIZE} bytes; no {platform} probe")
            continue
        entry = {"file": name, "size": size, "sha256": sha,
                 "urls": [url, f"{API}/repos/{where}/releases/assets/{a['id']}"] if a.get("id") else [url]}
        kind = PROBE_PLATFORMS[platform]
        if kind == "authenticode":
            if verifier is VERIFIERS["none"]:
                warn(f"probe: no Authenticode verifier on this host; no {platform} probe")
                continue
            signer = verifier(dest)
            if signer not in SIGNERS_WINDOWS:
                warn(f"probe: {name} signer {signer!r} not in {SIGNERS_WINDOWS}; no {platform} probe")
                continue
            entry["signature"] = {"kind": "authenticode", "signer": signer}
        elif kind == "ed25519":
            sig_asset = by_name.get(name + ".sig")
            if sig_asset is None:
                warn(f"probe: {where}@{tag} has no {name}.sig (the first-party detached signature, "
                     "dxr-get.md § Detection); no linux-x86_64 probe")
                continue
            try:
                sig_text = fetch_text_url(sig_asset["browser_download_url"], 4096)
            except (urllib.error.URLError, OSError, KeyError) as e:
                warn(f"probe: {name}.sig unreadable ({e}); no {platform} probe")
                continue
            kid = verify_detached(dest, sig_text, signers)
            if kid is None:
                warn(f"probe: {name}.sig does not verify under a first-party Linux key; no {platform} probe")
                continue
            entry["signature"] = {"kind": "ed25519", "key_id": kid, "sig": sig_text.strip()}
        else:
            # Developer ID + notarisation: nothing on the catalog host checks it. The hash
            # pinned in the signed catalog binds the bytes; the macOS consumer checks the
            # signature (and the team below) before it runs anything.
            if name.endswith(".zip"):
                entry["archive"] = "zip"
            entry["signature"] = {"kind": "developer_id"}
            if PROBE_MACOS_TEAM_ID:
                entry["signature"]["team_id"] = PROBE_MACOS_TEAM_ID
        info(f"probe: {platform} {name} {size} bytes sha256={sha}")
        assets[platform] = entry
    if not assets:
        warn(f"probe: no asset of {where}@{tag} verified; no probe rule")
        return None
    rule = {"kind": "probe", "version": version, "timeout_s": src["timeout_s"], "confidence": "high",
            "note": src["note"], "assets": assets}
    clean, probs = validate_rule(rule, allow_probe=True)
    if clean is None or clean != rule:
        warn(f"probe: the rule built from {where}@{tag} is not clean ({'; '.join(probs)}); no probe rule")
        return None
    return rule


def add_probe_rule(catalog2, rule, item_id=None):
    """Append `rule` to the display plug-in item's detect list (in place), and delegate the
    windows-arm64 Authenticode signers (the windows-x64 ones) when the rule carries an arm64
    build. A missing item is a WARNING."""
    item_id = item_id or PROBE_SOURCE["item"]
    item = next((i for i in catalog2["items"] if i.get("id") == item_id), None)
    if item is None or item.get("class") != "display_processor":
        warn(f"probe: no display plug-in item {item_id!r} in the schema-2 catalog; no probe rule")
        return
    item["detect"] = list(item.get("detect", [])) + [rule]
    if "windows-arm64" in rule["assets"]:
        pub = catalog2["publishers"][item["publisher"]]
        win = pub.get("signers", {}).get(V2_PLATFORM_WINDOWS, [])
        pub.setdefault("signers", {}).setdefault("windows-arm64", [dict(s) for s in win])


def v2_asset(win, uninstall=None):
    """Schema-1 `windows` block -> schema-2 asset. Same bytes, same signer, regrouped.

    `uninstall` is the item's V2_ITEMS rule (schema 1 has no such field): where the
    component's own installer leaves its uninstall command, which dxr-get copies
    into the install receipt."""
    asset = {
        "version": win["version"],
        "file": win["file"],
        "size": win["size"],
        "sha256": win["sha256"],
        "urls": list(win["urls"]),
        "signature": {"kind": "authenticode", "signer": win["signer"]},
        "installer": {
            "kind": "exe",
            "args": list(win.get("args", [])),
            "scope": "machine",
            "elevation": "required",
        },
        "installed": {"kind": "registry_sz", "path": win["registry_version"]},
    }
    if uninstall:
        asset["uninstall"] = {"kind": "registry_command", "path": uninstall["path"],
                              "args": list(uninstall["args"])}
    return asset


def v2_linux_asset(lin):
    """A linux_block -> schema-2 asset: the .deb, its detached Ed25519 signature by the
    key the block verified, installed with apt, its version read from dpkg."""
    return {
        "version": lin["version"],
        "file": lin["file"],
        "size": lin["size"],
        "sha256": lin["sha256"],
        "urls": list(lin["urls"]),
        "signature": {"kind": "ed25519", "key_id": lin["key_id"]},
        "installer": {"kind": "deb", "scope": "machine", "elevation": "required"},
        "installed": {"kind": "dpkg", "package": lin["package"]},
        "uninstall": {"kind": "package", "name": lin["package"]},
    }


def build_catalog_v2(v1, *, manifests=None, extra=None, external_assets=None, linux_signers=None, probe=None):
    """Schema-2 catalog for the components of a schema-1 catalog, then `extra`
    (build_extra_components: the schema-2-only ones). Modifies neither.

    `manifests` (component name -> validated displayxr-detect.json, as build_catalog
    collected them) names a display plug-in that V2_ITEMS does not know: its `id`
    becomes the item id and registered_id, its `label` the item name (#2737).

    Both are keyword-only: a caller with one argument (make_test_catalog.py) gets
    the three schema-1 components and nothing else.

    `probe` (resolve_probe): the display probe rule, appended to the display plug-in
    item's detect list. Schema 2 only: the schema-1 document never carries it."""
    items = []
    for name, comp in list(v1.get("components", {}).items()) + list((extra or {}).items()):
        meta = V2_ITEMS.get(name)
        man = (manifests or {}).get(name)
        if meta is None and comp.get("kind") == "display_plugin" and man and man.get("id"):
            meta = {"id": man["id"], "class": "display_processor", "registered_id": man["id"],
                    "name": man.get("label", man["id"])}
        if meta is None:
            warn(f"schema 2: no item metadata for component {name!r}; not listed")
            continue
        item = {"id": meta["id"]}
        if name != meta["id"]:
            item["aliases"] = [name]  # the schema-1 name, so `ensure-for <name>` keeps resolving
        item["class"] = meta["class"]
        if "registered_id" in meta:
            item["registered_id"] = meta["registered_id"]
        if "also_provides" in meta:
            item["also_provides"] = [dict(r) for r in meta["also_provides"]]
        item["name"] = meta["name"]
        if "summary" in meta:
            item["summary"] = meta["summary"]
        item["publisher"] = V2_PUBLISHER
        item["version"] = comp["recommended"]
        if "runtime_range" in comp:
            # Built at one runtime release, verified header-identical on this run
            # of releases (the provider's runtime_range.py, re-checked in its CI).
            item["runtime"] = dict(comp["runtime_range"])
        elif "runtime_exact" in comp:
            # Built at one runtime release and known-good only there (ADR-063).
            item["runtime"] = {"min": comp["runtime_exact"], "max": comp["runtime_exact"]}
        requires = []
        floor = comp.get("requires", {}).get("runtime")
        if floor:
            requires.append({"kind": "runtime", "version": floor})
        for ext in json.loads(json.dumps(meta.get("external", []))):  # deep copy
            ext.pop("asset_source", None)  # generator-only
            gate = ext.pop("replace_from_asset", "always")  # generator-only, see LeiaSR below
            win = (external_assets or {}).get(ext["name"])
            if win and not win.get("terms_url"):
                # Never listed installable without its licence (validate_v2 refuses it too).
                warn(f"{ext.get('name')}: resolved with no licence; declared only")
                win = None
            if win:
                ext["asset"] = {V2_PLATFORM_WINDOWS: v2_asset(win)}
                if win.get("terms_url"):
                    # The licence of that build, and the hash of its text: what a user
                    # accepts, and what dxr-get checks the text against before it installs.
                    for key in ("terms_url", "terms_sha256", "terms_size"):
                        if key in win:
                            ext[key] = win[key]
                if "replace" in ext and not replace_enabled(gate, win["version"]):
                    ext.pop("replace")  # switched off, or the asset predates the build it waits for
                if "replace" in ext:
                    # Older releases of the same build (asset_source `superseded`).
                    ext["replace"]["when"].extend(win.get("replace_when", []))
                for group in (ext.get("replace") or {}).get("when", []):
                    for cond in group:
                        if cond.get("below") == "@asset":
                            cond["below"] = win["version"]  # "older than what the catalog ships"
            else:
                ext.pop("replace", None)  # nothing to replace with: declared and detected only
            requires.append(ext)
        if requires:
            item["requires"] = requires
        if "windows" in comp:
            item.setdefault("assets", {})[V2_PLATFORM_WINDOWS] = v2_asset(comp["windows"], meta.get("uninstall"))
        if "linux" in comp:
            item.setdefault("assets", {})[V2_PLATFORM_LINUX] = v2_linux_asset(comp["linux"])
        if "detect" in comp:
            item["detect"] = [dict(r) for r in comp["detect"]]
        if "license" in meta:
            item["license"] = dict(meta["license"])
        if meta.get("research"):
            item["research"] = True  # §5.6.6: never recommended, never detected
        elif meta.get("recommended"):
            item["recommended"] = True
        items.append(item)

    signers = {
        V2_PLATFORM_WINDOWS: [
            {"kind": "authenticode", "subject_cn": cn}
            for cn in v1.get("signers", {}).get("windows", [])
        ],
    }
    linux_signers = SIGNERS_LINUX if linux_signers is None else linux_signers
    if linux_signers:
        signers[V2_PLATFORM_LINUX] = [dict(s) for s in linux_signers]
    cat2 = {
        "schema": 2,
        "serial": v1["serial"],
        "generated": v1["generated"],
        "expires": v1["expires"],
        "channel": v1["channel"],
        "source": dict(v1["source"]),
        "publishers": {
            V2_PUBLISHER: {
                "name": "DisplayXR",
                "url": "https://displayxr.org",
                "signers": signers,
            },
        },
        "items": items,
    }
    if probe:
        add_probe_rule(cat2, probe)
    return cat2


def _detect_problems(where, rules, allow_probe=False):
    """A detect array must hold only clean rules: validate_rule() would keep each one as is.
    `allow_probe`: the array is a display plug-in item's own (the only place a probe goes)."""
    if rules is None:
        return []
    if not isinstance(rules, list):
        return [f"{where}: is not an array"]
    out = []
    for i, r in enumerate(rules):
        clean, probs = validate_rule(r, allow_probe)
        if clean is None or clean != r:
            out.append(f"{where}[{i}]: {'; '.join(probs) or 'not a clean rule'}")
    return out


def replace_enabled(gate, asset_version):
    """An external prerequisite's generator-only `replace_from_asset`: "always" (the
    default) emits its `replace` rule; None keeps it switched off; an A.B.C version emits it
    only once the resolved asset is at least that version (the first build that is safe to
    upgrade with)."""
    if gate == "always":
        return True
    if gate is None or not VERSION_RE.match(str(gate)):
        return False
    norm = lambda v: tuple(int(x) for x in re.match(r"^(\d+)\.(\d+)\.(\d+)", v).groups())
    try:
        return norm(asset_version) >= norm(gate)
    except (AttributeError, ValueError):
        return False


def _replace_problems(where, req):
    """An external requirement's `replace` rule (component-catalog.md § Requires): only
    `when`, a non-empty list of non-empty groups of known, clean conditions, and an
    `asset` whose every platform says where the installed version is read (the version
    guard). Anything else would let a copy be replaced on evidence nobody reviewed."""
    rep = req.get("replace")
    if rep is None:
        return []
    where = f"{where} replace"
    if not isinstance(rep, dict) or "when" not in rep or set(rep) - {"when", "notice", "version_from"}:
        return [f"{where}: must be an object with `when` and optionally `notice`, `version_from`"]
    out = []
    if "notice" in rep and not _str(rep["notice"]):
        out.append(f"{where}: notice must be a non-empty string")
    vfrom = rep.get("version_from")
    if vfrom is not None and not (isinstance(vfrom, list) and vfrom
                                  and all(_str(v) and HKLM_RE.match(v) for v in vfrom)):
        out.append(f"{where}: version_from must be a non-empty array of HKLM\\ value paths")
    assets = req.get("asset") or {}
    if not assets:
        out.append(f"{where}: needs an `asset` to replace the copy with")
    for platform, a in assets.items():
        if vfrom is None and not str(((a or {}).get("installed") or {}).get("path", "")):
            out.append(f"{where}: {platform} asset has no `installed.path` (the version guard reads it)")
    when = rep["when"]
    if not isinstance(when, list) or not when:
        return out + [f"{where}: when must be a non-empty array of groups"]
    for g, group in enumerate(when):
        if not isinstance(group, list) or not group:
            out.append(f"{where}.when[{g}]: a group is a non-empty array (an empty one would hold everywhere)")
            continue
        for c, cond in enumerate(group):
            at = f"{where}.when[{g}][{c}]"
            kind = cond.get("kind") if isinstance(cond, dict) else None
            if kind not in REPLACE_KEYS:
                out.append(f"{at}: unknown condition kind {kind!r}")
                continue
            allowed = ("kind",) + REPLACE_KEYS[kind]
            if sorted(cond) != sorted(allowed):
                out.append(f"{at}: {kind} takes exactly {', '.join(allowed)}")
                continue
            if not (_str(cond["key"]) and HKLM_RE.match(cond["key"])):
                out.append(f"{at}: key must be an HKLM\\ path")
            if not isinstance(cond["value"], str) or (cond["value"] == "" and kind != "file_absent_in_registry_dir"):
                out.append(f"{at}: value must be a non-empty string (\"\" = the default value, "
                           "file_absent_in_registry_dir only)")
            if kind == "registry_sz_equals" and not _str(cond["equals"]):
                out.append(f"{at}: equals must be a non-empty string")
            if kind == "registry_sz_lacks" and not _str(cond["substring"]):
                out.append(f"{at}: substring must be a non-empty string")
            if kind == "registry_sz_below" and not (_str(cond["below"]) and VERSION_RE.match(cond["below"])):
                out.append(f"{at}: below must be an A.B.C version")
            if kind == "file_absent_in_registry_dir" and not (
                    _str(cond["file"]) and not re.search(r"[\\/:%]", cond["file"]) and cond["file"] not in (".", "..")):
                out.append(f"{at}: file must be a plain file name")
    return out


def pack_hashes(paths):
    """sha256 -> where, for every file a model pack names (variants[].files[]) and every
    `local_build.sources[]` (§5.6.1). No catalog asset may be one of them (§5.6.6).
    `paths` are pack manifests (`<pack>.models.json`) or directories holding them."""
    out = {}
    for p in paths or []:
        files = sorted(Path(p).glob("*.models.json")) if Path(p).is_dir() else [Path(p)]
        for f in files:
            with open(f, encoding="utf-8") as fh:
                pack = json.load(fh)
            pid = pack.get("pack", f.name)
            for m in pack.get("models", []):
                for v in m.get("variants", []):
                    for x in v.get("files", []):
                        if isinstance(x.get("sha256"), str):
                            out[x["sha256"].lower()] = f"{pid}/{m.get('name')} file"
                for src in (m.get("local_build") or {}).get("sources", []):
                    if isinstance(src.get("sha256"), str):
                        out[src["sha256"].lower()] = f"{pid}/{m.get('name')} source {src.get('role')!r}"
    return out


def _research_problems(where, item):
    """§5.6.6: `research: true` is a boolean that forbids `recommended` and `detect`.
    A model_builder is not a research item, but it is never recommended or detected
    either: it installs only when named, and builds nothing until a model's licence
    is accepted on that model's row."""
    out = []
    research = item.get("research")
    if research is not None and not isinstance(research, bool):
        out.append(f"{where}: research must be true or false")
    if research is True:
        if item.get("recommended"):
            out.append(f"{where}: a research item must not be recommended")
        if item.get("detect"):
            out.append(f"{where}: a research item must not carry detect rules")
    if item.get("class") == "model_builder":
        if item.get("recommended"):
            out.append(f"{where}: a model_builder item must not be recommended")
        if item.get("detect"):
            out.append(f"{where}: a model_builder item must not carry detect rules")
    return out


def _also_provides_problems(where, item):
    """`also_provides` (ADR-054 §5): the other registered roles of the same binary.
    Each is a registered class with an id; no role is listed twice, and the item's
    own role is not repeated in it."""
    roles = item.get("also_provides")
    if roles is None:
        return []
    if not isinstance(roles, list) or not roles:
        return [f"{where}: also_provides must be a non-empty array"]
    out = []
    seen = {(item.get("class"), item.get("registered_id"))}
    for i, r in enumerate(roles):
        rwhere = f"{where} also_provides[{i}]"
        if not isinstance(r, dict) or sorted(r) != ["class", "registered_id"]:
            out.append(f"{rwhere}: must be exactly {{class, registered_id}}")
            continue
        if r["class"] not in V2_REGISTERED_CLASSES:
            out.append(f"{rwhere}: class {r['class']!r} is not a registered class")
        if not isinstance(r["registered_id"], str) or not V2_ID_RE.match(r["registered_id"]):
            out.append(f"{rwhere}: registered_id is not [a-z0-9-]")
        key = (r["class"], r["registered_id"])
        if key in seen:
            out.append(f"{rwhere}: role {key} is listed twice")
        seen.add(key)
    return out


RUNTIME_DEB_PACKAGE = "displayxr-runtime"


def _linux_asset_problems(where, asset, item_class=None):
    """A Linux asset is what the Linux engine runs (dxr_deb_asset_rules in get_core.c): a
    .deb file, signed with ed25519, its version read from dpkg, removed as that same
    package, and never the runtime's own package unless the item is the runtime."""
    out = []
    if (asset.get("signature") or {}).get("kind") != "ed25519":
        out.append(f"{where}: a Linux asset is signed with ed25519 (a detached .sig)")
    if (asset.get("installer") or {}).get("kind") != "deb":
        out.append(f"{where}: installer.kind must be deb")
    elif not str(asset.get("file", "")).endswith(".deb") or str(asset.get("file", "")) == ".deb":
        out.append(f"{where}: a deb asset's file must end in .deb")
    inst = asset.get("installed") or {}
    pkg = str(inst.get("package", ""))
    if inst.get("kind") != "dpkg" or not DEB_PACKAGE_RE.match(pkg):
        out.append(f"{where}: installed must be {{kind: dpkg, package: <Debian package name>}}")
    un = asset.get("uninstall")
    if un is not None and (un.get("kind") != "package" or not DEB_PACKAGE_RE.match(str(un.get("name", "")))):
        out.append(f"{where}: uninstall must be {{kind: package, name: <Debian package name>}}")
    elif un is not None and un.get("name") != pkg:
        out.append(f"{where}: uninstall.name {un.get('name')!r} must be installed.package {pkg!r}")
    if pkg == RUNTIME_DEB_PACKAGE and item_class != "runtime":
        out.append(f"{where}: names the runtime's own package {pkg!r} under a {item_class!r} item")
    return out


# What dxr-get's compiled table allows (src/xrt/targets/get/get_vendor_setup.c k_rules): id ->
# (item id, prerequisite name, URL of version {v}). Repeated here so that an entry no client
# would run is refused before it is published; a test keeps the two equal.
VENDOR_SETUP_RULES = {
    "ultraleap-tracking": (
        "ultraleap", "Ultraleap tracking software",
        "https://s3.eu-west-1.amazonaws.com/downloads.ultraleap.com/software/tracking-software/"
        "{v}/tracking-software-windows-{v}.exe"),
}


def _vendor_setup_problems(where, item_id, req):
    """An external requirement's `vendor_setup` (component-catalog.md, "A vendor's own installer")."""
    vs = req.get("vendor_setup")
    if vs is None:
        return []
    if not isinstance(vs, dict) or vs.get("id") not in VENDOR_SETUP_RULES:
        return [f"{where}: vendor_setup names no installer dxr-get knows"]
    item, name, url = VENDOR_SETUP_RULES[vs["id"]]
    out = []
    if item_id != item or req.get("name") != name:
        out.append(f"{where}: vendor_setup {vs['id']!r} belongs to {item!r} / {name!r}")
    if "asset" in req:
        out.append(f"{where}: vendor_setup next to an asset (one installer, silent or visible, not both)")
    if set(vs) - {"id", "after", V2_PLATFORM_WINDOWS}:
        out.append(f"{where}: vendor_setup has unknown keys {sorted(set(vs) - {'id', 'after', V2_PLATFORM_WINDOWS})}")
    after = vs.get("after", "")
    if not isinstance(after, str) or len(after.encode()) > 399 or any(ord(c) < 32 for c in after):
        out.append(f"{where}: vendor_setup.after must be one line of at most 399 bytes")
    win = vs.get(V2_PLATFORM_WINDOWS)
    win = win if isinstance(win, dict) else {}
    if not re.fullmatch(r"[0-9]+(\.[0-9]+){1,3}", str(win.get("version", ""))):
        out.append(f"{where}: vendor_setup version {win.get('version')!r}")
    elif win.get("url") != url.format(v=win["version"]):
        out.append(f"{where}: vendor_setup url is not the address dxr-get downloads version {win['version']} from")
    if not re.fullmatch(r"[0-9a-f]{64}", str(win.get("sha256", ""))):
        out.append(f"{where}: vendor_setup sha256 is not 64 lowercase hex")
    if not isinstance(win.get("size"), int) or isinstance(win.get("size"), bool) or win["size"] <= 0:
        out.append(f"{where}: vendor_setup size is not a positive integer")
    return out


def validate_v2(cat, forbidden_sha256=None):
    """Structural problems of a schema-2 catalog, as strings. Empty list = valid.

    `forbidden_sha256` (pack_hashes()): sha256 -> what it is. An asset whose hash is a
    model file or a build source is refused (§5.6.6: no weights, sources or derived
    files are ever a catalog asset)."""
    problems = []
    forbidden = forbidden_sha256 or {}
    publishers = cat.get("publishers")
    if not isinstance(publishers, dict):
        return ["publishers is not an object"]
    items = cat.get("items")
    if not isinstance(items, list):
        return ["items is not an array"]
    for pid, pub in publishers.items():
        for platform, lst in ((pub or {}).get("signers") or {}).items():
            for i, entry in enumerate(lst or []):
                if isinstance(entry, dict) and entry.get("kind") == "ed25519":
                    problems += ed25519_signer_problems(entry, f"publisher {pid!r} {platform} signer[{i}]")
    seen = set()
    for item in items:
        iid = item.get("id")
        where = f"item {iid!r}"
        if not isinstance(iid, str) or not V2_ID_RE.match(iid):
            problems.append(f"{where}: id is not [a-z0-9-] (optionally publisher.name)")
        for name in [iid] + list(item.get("aliases", [])):
            if name in seen:
                problems.append(f"{where}: id or alias {name!r} is used twice")
            if name in V2_RESERVED_IDS:
                problems.append(f"{where}: id or alias {name!r} is reserved")
            seen.add(name)
        problems += _detect_problems(f"{where} detect", item.get("detect"),
                                    allow_probe=item.get("class") == "display_processor")
        problems += _research_problems(where, item)
        cls = item.get("class")
        if cls not in V2_CLASSES:
            problems.append(f"{where}: unknown class {cls!r}")
        if cls in V2_REGISTERED_CLASSES and not item.get("registered_id"):
            problems.append(f"{where}: class {cls} needs registered_id")
        problems += _also_provides_problems(where, item)
        pub = publishers.get(item.get("publisher"))
        if pub is None:
            problems.append(f"{where}: publisher {item.get('publisher')!r} is not in publishers")
        rng = item.get("runtime")
        if rng is not None:
            lo, hi = rng.get("min"), rng.get("max")
            for bound in (lo, hi):
                if bound is not None and not V2_VERSION_RE.match(str(bound)):
                    problems.append(f"{where}: runtime bound {bound!r} is not X.Y.Z")
            if lo and hi and V2_VERSION_RE.match(lo) and V2_VERSION_RE.match(hi) \
                    and tuple(map(int, lo.split("."))) > tuple(map(int, hi.split("."))):
                problems.append(f"{where}: runtime.min {lo} is above runtime.max {hi}")
            stated = [r.get("version") for r in item.get("requires", []) if r.get("kind") == "runtime"]
            if lo and stated and stated != [">=" + lo]:
                problems.append(f"{where}: runtime.min {lo} disagrees with requires runtime {stated}")
        for req in item.get("requires", []):
            kind = req.get("kind")
            if kind not in ("runtime", "item", "external"):
                problems.append(f"{where}: requires kind {kind!r}")
            elif kind in ("runtime", "item") and not V2_VERSION_REQ_RE.match(req.get("version", ">=0.0.0")):
                problems.append(f"{where}: requires version {req.get('version')!r} is not >=X.Y.Z")
            elif kind == "external":
                problems += _detect_problems(f"{where} requires {req.get('name')!r} detect", req.get("detect"))
                problems += _replace_problems(f"{where} requires {req.get('name')!r}", req)
                for key in ("info_url", "terms_url"):
                    if key in req and not str(req[key]).startswith("https://"):
                        problems.append(f"{where} requires {req.get('name')!r}: {key} must be an https URL")
                if "terms_url" in req:
                    # The text a user accepts is named by its hash: no hash, nothing to accept.
                    if not re.fullmatch(r"[0-9a-f]{64}", str(req.get("terms_sha256", ""))):
                        problems.append(f"{where} requires {req.get('name')!r}: terms_url without terms_sha256 "
                                        "(64 lowercase hex of the licence text)")
                    tsz = req.get("terms_size")
                    if tsz is not None and (not isinstance(tsz, int) or isinstance(tsz, bool) or tsz <= 0):
                        problems.append(f"{where} requires {req.get('name')!r}: terms_size is not a positive integer")
                elif "terms_sha256" in req or "terms_size" in req:
                    problems.append(f"{where} requires {req.get('name')!r}: terms_sha256/terms_size without terms_url")
                problems += _vendor_setup_problems(f"{where} requires {req.get('name')!r}", iid, req)
                if req.get("asset") and "terms_url" not in req:
                    # Installed silently by its own installer: a DisplayXR front end is where its
                    # licence is accepted, so an installable prerequisite must name one.
                    problems.append(f"{where} requires {req.get('name')!r}: an installable prerequisite "
                                    "(with an asset) needs terms_url and terms_sha256")
                for platform, ext in (req.get("asset") or {}).items():
                    sha = str((ext or {}).get("sha256", "")).lower()
                    if sha in forbidden:
                        problems.append(f"{where} requires {req.get('name')!r} {platform}: asset is a model "
                                        f"pack's {forbidden[sha]} (no weights, sources or derived files are "
                                        "ever a catalog asset)")
        for platform, asset in item.get("assets", {}).items():
            awhere = f"{where} {platform}"
            if "listing" in asset:  # link-out: nothing is downloaded or run
                if not str(asset["listing"].get("url", "")).startswith("https://"):
                    problems.append(f"{awhere}: listing.url must be an https URL")
                continue
            if not re.fullmatch(r"[0-9a-f]{64}", asset.get("sha256", "")):
                problems.append(f"{awhere}: sha256 is not 64 lowercase hex")
            elif asset["sha256"] in forbidden:
                problems.append(f"{awhere}: asset is a model pack's {forbidden[asset['sha256']]} (no weights, "
                                "sources or derived files are ever a catalog asset)")
            if not isinstance(asset.get("size"), int) or asset["size"] <= 0:
                problems.append(f"{awhere}: size is not a positive integer")
            urls = asset.get("urls")
            if not urls or any(not str(u).startswith("https://") for u in urls):
                problems.append(f"{awhere}: urls must be a non-empty list of https URLs")
            sig = asset.get("signature")
            if sig is None:
                # ADR-064: every installable asset is signed; there is no hash-pinned-only form.
                problems.append(f"{awhere}: an installable asset needs a signature")
                continue
            allowed = (pub or {}).get("signers", {}).get(platform, [])
            if sig.get("kind") == "authenticode" and sig.get("signer") not in [
                    a.get("subject_cn") for a in allowed if a.get("kind") == "authenticode"]:
                problems.append(f"{awhere}: signer {sig.get('signer')!r} is not one of the "
                                f"publisher's {platform} signers")
            elif sig.get("kind") == "ed25519":
                # The key_id picks the entry; the entry's own check (above) proved it is its key's id.
                match = [a for a in allowed if a.get("kind") == "ed25519" and a.get("key_id") == sig.get("key_id")]
                if not match:
                    problems.append(f"{awhere}: ed25519 key {sig.get('key_id')!r} is not one of the "
                                    f"publisher's {platform} signers")
            elif sig.get("kind") != "authenticode":
                problems.append(f"{awhere}: unknown signature kind {sig.get('kind')!r}")
            # Each engine checks one kind: Authenticode on Windows, a detached Ed25519 on Linux.
            want = {V2_PLATFORM_WINDOWS: "authenticode", V2_PLATFORM_LINUX: "ed25519"}.get(platform)
            if want is not None and sig.get("kind") != want:
                problems.append(f"{awhere}: a {platform} asset must be signed with {want}, not {sig.get('kind')!r}")
            if platform == V2_PLATFORM_LINUX:
                problems += _linux_asset_problems(awhere, asset, cls)
    return problems


# --------------------------------------------------------------------------- sign / verify


def key_id(raw_pub):
    return hashlib.sha256(raw_pub).hexdigest()[:8]


def sign_bytes(data):
    from cryptography.hazmat.primitives import serialization
    from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey

    b64 = os.environ.get("DXR_CATALOG_ED25519_KEY", "").strip()
    if not b64:
        sys.exit("error: DXR_CATALOG_ED25519_KEY is not set (use --no-sign for a dry run)")
    seed = base64.b64decode(b64)
    if len(seed) != 32:
        sys.exit("error: DXR_CATALOG_ED25519_KEY must be base64 of a 32-byte seed")
    priv = Ed25519PrivateKey.from_private_bytes(seed)
    pub = priv.public_key().public_bytes(serialization.Encoding.Raw, serialization.PublicFormat.Raw)
    kid = key_id(pub)
    if kid not in PUBLIC_KEYS or base64.b64decode(PUBLIC_KEYS[kid]) != pub:
        sys.exit(f"error: signing key (id {kid}) is not one of the trusted PUBLIC_KEYS {sorted(PUBLIC_KEYS)}")
    info(f"signing with key id {kid}")
    return priv.sign(data)


def verify_bytes(data, sig):
    from cryptography.exceptions import InvalidSignature
    from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PublicKey

    for kid, b64 in PUBLIC_KEYS.items():
        raw = base64.b64decode(b64)
        assert key_id(raw) == kid, f"PUBLIC_KEYS id {kid} does not match its key"
        try:
            Ed25519PublicKey.from_public_bytes(raw).verify(sig, data)
            return kid
        except InvalidSignature:
            continue
    return None


def cmd_generate(args):
    with open(args.versions, encoding="utf-8") as f:
        versions = json.load(f)
    download_dir = args.download_dir or tempfile.mkdtemp(prefix="dxr-catalog-")
    os.makedirs(download_dir, exist_ok=True)
    previous = load_previous(args.previous) if args.previous else None
    if getattr(args, "previous_v2", None):
        PREVIOUS_TERMS.clear()
        PREVIOUS_TERMS.update(previous_terms_v2(load_previous(args.previous_v2)))
    catalog = build_catalog(versions, VERIFIERS[args.verifier], download_dir, previous)
    data = canonical_bytes(catalog)

    os.makedirs(args.out, exist_ok=True)
    out_json = os.path.join(args.out, "stable.json")
    with open(out_json, "wb") as f:
        f.write(data)
    info(f"wrote {out_json} ({len(data)} bytes, serial {catalog['serial']})")

    listed = [n for n, c in catalog["components"].items() if "windows" in c]
    info(f"windows blocks: {', '.join(listed) or 'none'}")

    write_signature(out_json, data, args.no_sign)

    if args.out_v2:
        if os.path.abspath(args.out_v2) == os.path.abspath(args.out):
            sys.exit("error: --out-v2 must be a different directory from --out")
        extra = build_extra_components(versions, VERIFIERS[args.verifier], download_dir)
        external_assets = resolve_external_assets(VERIFIERS[args.verifier], download_dir)
        probe = resolve_probe(VERIFIERS[args.verifier], download_dir)
        catalog2 = build_catalog_v2(catalog, manifests=MANIFESTS, extra=extra,
                                    external_assets=external_assets, probe=probe)
        if getattr(args, "mirror_base", None):
            _, missing = add_mirror_urls(catalog2, args.mirror_base)
            # The publish workflow re-runs while copies are still on their way.
            os.makedirs(args.out_v2, exist_ok=True)
            with open(os.path.join(args.out_v2, "mirror-pending.txt"), "w", encoding="utf-8") as f:
                f.write("".join(f"mirror:{m}\n" for m in missing))
        problems = validate_v2(catalog2, pack_hashes(getattr(args, "pack", None)))
        if problems:
            sys.exit("error: generated schema-2 catalog is invalid: " + "; ".join(problems))
        data2 = canonical_bytes(catalog2)
        os.makedirs(args.out_v2, exist_ok=True)
        out2 = os.path.join(args.out_v2, "stable.json")
        with open(out2, "wb") as f:
            f.write(data2)
        info(f"wrote {out2} ({len(data2)} bytes, schema 2, {len(catalog2['items'])} items)")
        write_signature(out2, data2, args.no_sign)
    return 0


def write_signature(out_json, data, no_sign):
    sig_path = out_json + ".sig"
    if no_sign:
        if os.path.exists(sig_path):
            os.remove(sig_path)  # never leave a signature that no longer matches
        info("--no-sign: no signature written")
        return
    sig = sign_bytes(data)
    with open(sig_path, "wb") as f:
        f.write(base64.b64encode(sig) + b"\n")
    info(f"wrote {sig_path}")


def cmd_verify(args):
    with open(args.catalog, "rb") as f:
        data = f.read()
    sig_path = args.sig or args.catalog + ".sig"
    with open(sig_path, "rb") as f:
        sig_text = f.read()
    if not sig_text.endswith(b"\n") or len(sig_text) != 89:
        print(f"FAIL: {sig_path} is not 88 base64 chars + LF", file=sys.stderr)
        return 1
    sig = base64.b64decode(sig_text.strip(), validate=True)
    kid = verify_bytes(data, sig)
    if not kid:
        print("FAIL: signature does not verify under any trusted key", file=sys.stderr)
        return 1

    if data.startswith(b"\xef\xbb\xbf") or b"\r\n" in data:
        print("FAIL: catalog has a BOM or CRLF line endings", file=sys.stderr)
        return 1
    cat = json.loads(data)
    problems = []
    if cat.get("schema") not in (1, 2):
        problems.append(f"schema {cat.get('schema')} is not 1 or 2")
    if cat.get("schema") == 2:
        problems.extend(validate_v2(cat, pack_hashes(getattr(args, "pack", None))))
        problems.extend(verify_linux_assets(cat, getattr(args, "assets", None)))
    exp = datetime.datetime.strptime(cat.get("expires", ""), "%Y-%m-%dT%H:%M:%SZ").replace(
        tzinfo=datetime.timezone.utc)
    if exp <= datetime.datetime.now(datetime.timezone.utc):
        problems.append(f"expired at {cat['expires']}")
    for name, comp in cat.get("components", {}).items():
        w = comp.get("windows")
        if not w:
            continue
        if w.get("signer") not in cat.get("signers", {}).get("windows", []):
            problems.append(f"{name}: signer {w.get('signer')!r} not in signers.windows")
        if not re.fullmatch(r"[0-9a-f]{64}", w.get("sha256", "")):
            problems.append(f"{name}: sha256 is not 64 lowercase hex")
    if problems:
        for p in problems:
            print(f"FAIL: {p}", file=sys.stderr)
        return 1
    print(f"OK: signature valid (key id {kid}), serial {cat['serial']}, expires {cat['expires']}")
    return 0


def verify_linux_assets(cat, assets_dir):
    """`verify --assets DIR`: every Linux asset whose file and `<file>.sig` are in DIR is
    checked as the engine checks it: size, sha256, and the detached signature under the
    publisher key its `signature.key_id` names. Without DIR the structural rules of
    validate_v2 are all there is (the files are not fetched here)."""
    if not assets_dir:
        return []
    problems = []
    for item in cat.get("items", []):
        asset = item.get("assets", {}).get(V2_PLATFORM_LINUX)
        if not asset or "listing" in asset:
            continue
        where = f"item {item.get('id')!r} {V2_PLATFORM_LINUX}"
        path = os.path.join(assets_dir, asset.get("file", ""))
        if not (os.path.isfile(path) and os.path.isfile(path + ".sig")):
            info(f"{where}: {asset.get('file')} or its .sig not in {assets_dir}; signature not checked")
            continue
        size, sha = hash_file(path)
        if size != asset.get("size") or sha != asset.get("sha256"):
            problems.append(f"{where}: {asset.get('file')} is not the catalog's bytes (size/sha256)")
            continue
        pub = cat.get("publishers", {}).get(item.get("publisher"), {})
        named = [s for s in pub.get("signers", {}).get(V2_PLATFORM_LINUX, [])
                 if s.get("key_id") == (asset.get("signature") or {}).get("key_id")]
        with open(path + ".sig", "r", encoding="ascii", errors="replace") as f:
            sig_text = f.read(4096)
        if not named or verify_detached(path, sig_text, named) is None:
            problems.append(f"{where}: the detached signature does not verify under the key the asset names")
        else:
            info(f"{where}: detached signature verified (key {named[0]['key_id']})")
    return problems


def pending_components(catalog):
    """Components whose pin is not what the catalog lists for Windows: the windows
    block was carried forward from an older release, or there is none. Typically a
    release whose signed asset had not replaced the unsigned CI one when this run
    looked (#2758); publish-catalog.yml runs again later while this is non-empty."""
    return [name for name, comp in catalog.get("components", {}).items()
            if comp.get("windows", {}).get("version") != comp.get("recommended")]


def pending_externals_v2(catalog2):
    """Items whose external prerequisite has a download source configured (V2_ITEMS) but
    is listed declared only: its installer or its licence could not be established on that
    run (a network error, a release not published yet). Re-checked like a pending pin, so a
    transient failure does not keep it unlisted until the next scheduled publish."""
    sourced = {e["name"] for meta in V2_ITEMS.values() for e in meta.get("external", [])
               if e.get("asset_source") and e["asset_source"].get("enabled") is not False}
    out = []
    for item in catalog2.get("items", []):
        for r in item.get("requires", []):
            if r.get("kind") == "external" and r.get("name") in sourced and not r.get("asset"):
                out.append(item["id"])
                break
    return out


def pending_items_v2(catalog2):
    """Schema-2 items whose Windows asset is missing or older than the item's
    version. The schema-2-only components (the demo apps, the conversion and
    tracking providers, the shell) have no schema-1 entry and no carry-forward, so
    a run that looks before their signed asset lands lists the item with NO Windows
    asset ("Not available" on the installer's component page) -- and, before this,
    reported nothing pending, so no re-check ever ran. Media Player 1.26.0,
    2026-12-02: signed 9 min after the only catalog run, unlisted until a manual run."""
    out = []
    for item in catalog2.get("items", []):
        asset = item.get("assets", {}).get(V2_PLATFORM_WINDOWS)
        if asset is None or asset.get("version") != item.get("version"):
            out.append(item["id"])
    return out


def cmd_pending(args):
    with open(args.catalog, encoding="utf-8") as f:
        cat = json.load(f)
    names = pending_components(cat)
    if getattr(args, "v2", None):
        with open(args.v2, encoding="utf-8") as f:
            cat2 = json.load(f)
        names += [i for i in pending_items_v2(cat2) + pending_externals_v2(cat2) if i not in names]
    for name in names:
        print(name)
    return 0


def cmd_validate_detect(args):
    with open(args.manifest, encoding="utf-8") as f:
        m = json.load(f)
    clean, probs = validate_detect_manifest(m)
    for x in probs:
        print(f"WARN: {x}", file=sys.stderr)
    if clean is None:
        print(f"FAIL: {args.manifest} is not a usable {DETECT_MANIFEST}", file=sys.stderr)
        return 1
    print(f"OK: {len(clean['detect'])} detect rules"
          + (f", id {clean['id']!r}" if "id" in clean else "")
          + (f", label {clean['label']!r}" if "label" in clean else "")
          + (f", requires runtime >={clean['floor']}" if "floor" in clean else ""))
    return 0


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)

    g = sub.add_parser("generate", help="build stable.json (+ .sig) from versions.json")
    g.add_argument("--out", required=True, help="output directory (writes stable.json, stable.json.sig)")
    g.add_argument("--versions", default=os.path.join(REPO_ROOT, "versions.json"))
    g.add_argument("--download-dir", help="where to keep downloaded installers (reused if same size)")
    g.add_argument("--no-sign", action="store_true", help="dry run: write stable.json only")
    g.add_argument("--out-v2", metavar="DIR",
                   help="also write the schema-2 document (ADR-064) to DIR/stable.json (+ .sig); "
                        "derived from the schema-1 catalog, which is written unchanged")
    g.add_argument("--previous", metavar="URL|FILE",
                   help=f"published catalog (e.g. {CATALOG_URL}); a component whose new pin is not "
                        "listable keeps that catalog's signed windows block")
    g.add_argument("--previous-v2", metavar="URL|FILE",
                   help="published schema-2 catalog: a prerequisite whose licence cannot be downloaded on "
                        "this run keeps its published licence when the publisher's hash and size are unchanged")
    g.add_argument("--verifier", choices=sorted(VERIFIERS), default="powershell",
                   help="Authenticode check (default powershell; 'none' lists no windows blocks)")
    g.add_argument("--pack", action="append", default=[], metavar="FILE|DIR",
                   help="a model pack manifest (or a directory of *.models.json): no schema-2 asset may "
                        "hash to one of its files or build sources (§5.6.6); repeatable")
    g.add_argument("--mirror-base", metavar="URL",
                   help="schema 2 only: list a mirror copy of each signed GitHub release asset first, "
                        "at URL/<org>/<repo>/<tag>/<file>, when the mirror holds a file of the asset's size")
    g.set_defaults(func=cmd_generate)

    v = sub.add_parser("verify", help="check a catalog's signature and basic invariants")
    v.add_argument("catalog", help="path to stable.json")
    v.add_argument("--sig", help="signature path (default <catalog>.sig)")
    v.add_argument("--assets", metavar="DIR",
                   help="a directory holding Linux assets and their .sig files: check each one found as "
                        "dxr-get does (size, sha256, detached Ed25519 signature)")
    v.add_argument("--pack", action="append", default=[], metavar="FILE|DIR",
                   help="a model pack manifest (or a directory of *.models.json): refuse an asset that "
                        "hashes to one of its files or build sources (§5.6.6); repeatable")
    v.set_defaults(func=cmd_verify)

    d = sub.add_parser("validate-detect", help=f"check a display plug-in's {DETECT_MANIFEST} (schema 1)")
    d.add_argument("manifest", help=f"path to {DETECT_MANIFEST}")
    d.set_defaults(func=cmd_validate_detect)

    p = sub.add_parser("pending", help="print the components whose pin is not listed yet, one per line")
    p.add_argument("catalog", help="path to stable.json")
    p.add_argument("--v2", metavar="FILE",
                   help="also report the schema-2 items of FILE whose Windows asset is missing or behind")
    p.set_defaults(func=cmd_pending)

    args = ap.parse_args()
    return args.func(args)


if __name__ == "__main__":
    sys.exit(main())
