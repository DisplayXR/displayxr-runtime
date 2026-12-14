#!/usr/bin/env python3
# Copyright 2026, The DisplayXR Project
# SPDX-License-Identifier: BSL-1.0
"""
Build a schema-2 FIXTURE catalog signed with a THROWAWAY key, for validating
dxr-get on a test machine (docs/specs/runtime/dxr-get.md, "Validating on a
test machine").

Nothing here touches the production catalog key. A fixture signed by this
script is accepted only by a dxr-get that was COMPILED with the matching
public key (CMake -DDXR_GET_TEST_ROOT_KEY=<hex>), and such a build accepts
nothing else.

    make_test_catalog.py keygen --out DIR
        Writes DIR/test-root.seed (the private seed; keep it on the test box,
        delete it afterwards) and prints the public key as 64 hex digits and
        the CMake flag to build dxr-get with.

    make_test_catalog.py build --key DIR/test-root.seed --v1 URL|FILE --out DIR
        Writes DIR/stable.json + DIR/stable.json.sig.

    make_test_catalog.py build ... --terms-url URL --terms-file FILE
        Adds `fixture.licence`: an item whose prerequisite carries an installer
        AND names a licence (`terms_url` = URL, `terms_sha256` = the hash of
        FILE, a copy of what URL serves). For the licence-acceptance checks:
        refused with 44 until `--accept-license "Fixture licensed
        prerequisite=<sha>"`, recorded under ...\\Catalog\\AcceptedTerms
        after it installs, asked for again when FILE (and URL) change.
        The same text is also the licence of `fixture.multi-asset`'s
        prerequisite ("Fixture prerequisite with an installer"), which is
        accepted on its own. Without --terms-*, that prerequisite is
        detection only: an installable prerequisite always names a licence.
        Use a fixture text, never a real licence.

    make_test_catalog.py build --no-sign --v1 FILE --out DIR
        The document alone (no `cryptography` needed), for a dxr-get run with
        DXR_GET_DEV=1 --no-verify-catalog (a test-root-key build of dxr-get only:
        every other build refuses the option), or to read what the fixture holds.

    make_test_catalog.py vendor-setup --key DIR/test-root.seed --out DIR
        A copy of the LIVE schema-2 catalog with this checkout's `vendor_setup`
        entries added (gen_catalog.V2_ITEMS): everything else is what users
        have. For pressing the Dashboard's "Download and install <vendor>'s
        software" before a catalog that offers it is published.

    make_test_catalog.py keygen --out DIR --name asset
        A second throwaway key (DIR/asset.seed): the Linux ASSET key, which stands
        in for the signing provider's key. Never the catalog key.

    make_test_catalog.py build-linux --key DIR/test-root.seed --asset-key DIR/asset.seed
                                     --deb FILE.deb --out DIR
        The Linux fixture (ADR-064 step 5): the real model builder package, signed
        with the asset key, plus a tampered copy, an unsigned copy, and an item
        whose key belongs to another publisher. Its asset URLs are file:/// paths
        under DIR, which only a test-root-key build of the Linux dxr-get accepts.
        The package is hard-linked into DIR when it can be (else copied); the
        tampered copy is always a full copy.

Why --v1. The fixture's installable assets are the REAL first-party
installers (runtime, Leia plug-in, browser), taken with their sizes, hashes
and URLs from a schema-1 catalog: the live one by default. They are really
signed, so a fetch really verifies, and no test binary has to be built, hosted
or signed. The fixture adds items around them that exercise what schema 1
cannot say. Every added id starts with `fixture.`.

The encoding and the structural check are the generator's
(gen_catalog.canonical_bytes, gen_catalog.validate_v2). The signature is made
here, not by the generator: gen_catalog refuses, on purpose, to sign with a
key that is not one of the production keys.
"""

import argparse
import base64
import copy
import datetime
import hashlib
import json
import os
import re
import shutil
import sys
import urllib.request

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import gen_catalog  # noqa: E402
import sign_asset  # noqa: E402

LIVE_V2 = "https://updates.displayxr.org/catalog/v2/stable.json"
LIVE_V1 = "https://updates.displayxr.org/catalog/v1/stable.json"
PLATFORM = "windows-x64"
ARP = "HKLM\\Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\"

# Things that exist on every Windows machine, and things that exist on none.
WINDOWS_KEY = "HKLM\\SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion"
ABSENT_KEY = "HKLM\\SOFTWARE\\DisplayXR\\Fixture\\NoSuchKey"
WINDOWS_FILE = "C:\\Windows\\System32\\kernel32.dll"
ABSENT_FILE = "C:\\DisplayXR-Fixture\\no-such-file.bin"
WINDOWS_SERVICE = "EventLog"
ABSENT_SERVICE = "DisplayXRFixtureNoSuchService"


def load_v1(src):
    if src.startswith("https://"):
        with urllib.request.urlopen(src, timeout=30) as r:
            return json.load(r)
    with open(src, encoding="utf-8") as f:
        return json.load(f)


def external(name, rules, asset=None):
    e = {"kind": "external", "name": name, "detect": rules,
         "info_url": "https://example.invalid/fixture/" + name.lower().replace(" ", "-")}
    if asset is not None:
        e["asset"] = {PLATFORM: asset}
    return e


LICENCE_PREREQ = "Fixture licensed prerequisite"


def build_fixture(v1, terms=None):
    """Schema-2 fixture from a schema-1 catalog. Pure: no network, no clock.

    `terms` (optional): {"url", "sha256", "size"} of a FIXTURE licence text; adds
    `fixture.licence`, whose prerequisite installs only once that text is accepted."""
    cat = gen_catalog.build_catalog_v2(v1)
    items = {i["id"]: i for i in cat["items"]}
    for need in ("runtime", "leia-sr", "browser"):
        if PLATFORM not in items.get(need, {}).get("assets", {}):
            sys.exit(f"error: the schema-1 catalog has no Windows asset for {need}; the fixture needs all three")
    first_party = cat["publishers"][gen_catalog.V2_PUBLISHER]
    real_signer = first_party["signers"][PLATFORM][0]["subject_cn"]
    rt_version = items["runtime"]["assets"][PLATFORM]["version"]
    browser_asset = items["browser"]["assets"][PLATFORM]
    leia_asset = items["leia-sr"]["assets"][PLATFORM]

    # What the runtime at the catalog's version implements, so the class ABI
    # gate has something to judge an about-to-be-installed runtime against.
    items["runtime"]["abi"] = {"display_processor": {"min": 5, "max": 5}, "input_provider": {"min": 1, "max": 1},
                               "conversion_provider": {"min": 1, "max": 1}, "tracking_provider": {"min": 1, "max": 1}}
    # `install --default`: the browser is this fixture's recommended item (the
    # Leia plug-in joins it on a Leia panel, through its detect rules).
    items["browser"]["recommended"] = True
    items["browser"]["summary"] = "Fixture: the recommended item of `install --default`."
    # The uninstall rules the first-party installers support (dxr-get.md, Receipts).
    browser_asset["uninstall"] = {"kind": "registry_command", "path": ARP + "DisplayXR Browser\\UninstallString",
                                  "args": ["/S"]}
    leia_asset["uninstall"] = {"kind": "registry_command", "path": ARP + "DisplayXRLeiaSR\\UninstallString",
                               "args": ["/S"]}

    # A second publisher, whose one delegated signer signed nothing real.
    cat["publishers"]["fixture-other"] = {
        "name": "Fixture: another publisher",
        "signers": {PLATFORM: [{"kind": "authenticode", "subject_cn": "DisplayXR Fixture Signer"}]},
    }

    def item(iid, name, summary, asset, publisher=gen_catalog.V2_PUBLISHER, **more):
        it = {"id": iid, "class": "app", "name": name, "summary": summary, "publisher": publisher,
              "version": asset["version"], "assets": {PLATFORM: copy.deepcopy(asset)}}
        it["assets"][PLATFORM].pop("uninstall", None)
        # A version value nothing writes: a fixture item always reads as "not
        # installed", so its plan is the same on every machine and every run.
        it["assets"][PLATFORM]["installed"] = {
            "kind": "registry_sz", "path": "HKLM\\Software\\DisplayXR\\Fixture\\" + iid + "\\Version"}
        it.update(more)
        return it

    # The browser's installer stands in for "an installer": the fixture items
    # are judged by `plan`, `list` and `fetch`. Installing one installs the browser.
    # Every installable prerequisite names its licence (validate_v2, dxr-get.md): with no
    # fixture text, this one is detection only.
    multi_prereq = external("Fixture prerequisite with an installer",
                            [{"kind": "registry_sz_min",
                              "key": "HKLM\\Software\\DisplayXR\\Plugins\\LeiaSR", "value": "Version",
                              "min": "0.0.1"}],
                            asset=None if terms is None else
                            {k: copy.deepcopy(v) for k, v in leia_asset.items()
                             if k in ("version", "file", "size", "sha256", "urls", "signature", "installer")})
    if terms is not None:
        multi_prereq.update({"terms_url": terms["url"], "terms_sha256": terms["sha256"],
                             "terms_size": terms["size"]})
    extra = [
        item("fixture.detectors-met", "Fixture: every external detector, met",
             "Four external prerequisites, one per detector, all present on any Windows machine.", browser_asset,
             requires=[
                 external("Fixture registry key", [{"kind": "registry_key_exists", "key": WINDOWS_KEY}]),
                 external("Fixture file", [{"kind": "file_exists", "path": WINDOWS_FILE}]),
                 external("Fixture service", [{"kind": "service_exists", "name": WINDOWS_SERVICE}]),
                 external("Fixture version value", [{"kind": "registry_sz_min", "key": WINDOWS_KEY,
                                                    "value": "CurrentBuild", "min": "1"}]),
             ]),
        item("fixture.detectors-unmet", "Fixture: every external detector, unmet",
             "Three detection-only external prerequisites that no machine has: reported, never installed.",
             browser_asset,
             requires=[
                 external("Fixture absent registry key", [{"kind": "registry_key_exists", "key": ABSENT_KEY}]),
                 external("Fixture absent file", [{"kind": "file_exists", "path": ABSENT_FILE}]),
                 external("Fixture absent service", [{"kind": "service_exists", "name": ABSENT_SERVICE}]),
             ]),
        item("fixture.runtime-too-new", "Fixture: runtime range refusal (max)",
             "Works only up to runtime 1.0.0: refused with exit 41 on any real runtime.", browser_asset,
             runtime={"max": "1.0.0"}),
        item("fixture.runtime-too-old", "Fixture: runtime range refusal (min)",
             "Needs runtime 99.0.0, which no catalog offers: refused with exit 41.", browser_asset,
             runtime={"min": "99.0.0"}),
        dict(item("fixture.abi-mismatch", "Fixture: class ABI refusal",
                  "A display processor built for ABI 99: refused with exit 41 once the runtime's ABI is known.",
                  leia_asset),
             **{"class": "display_processor", "registered_id": "fixture-abi-mismatch",
                "abi": {"display_processor": {"min": 99, "max": 99}},
                "requires": [{"kind": "runtime", "version": ">=" + rt_version}]}),
        item("fixture.multi-asset", "Fixture: an item with a prerequisite installer",
             "Two downloads: its own asset and an external prerequisite that carries an installer "
             "(the Leia plug-in's), run first when that plug-in is absent and its fixture licence is accepted "
             "(detection only in a catalog built without --terms-url).", browser_asset,
             requires=[
                 {"kind": "runtime", "version": ">=" + rt_version},
                 multi_prereq,
             ]),
        item("fixture.wrong-signer", "Fixture: asset signed by another signer",
             "Declares a signer its publisher IS delegated, but the file is signed by someone else: "
             "downloads, then is refused with exit 21.", browser_asset, publisher="fixture-other"),
        item("fixture.undelegated-signer", "Fixture: signer not delegated to the publisher",
             "Declares the first-party signer under another publisher: refused before any download.",
             browser_asset, publisher="fixture-other"),
        {"id": "fixture.link-out", "class": "app", "name": "Fixture: a link-out item",
         "summary": "Listing only: shown with its link, never fetched.", "publisher": "fixture-other",
         "version": "1.0.0", "assets": {PLATFORM: {"listing": {"url": "https://example.invalid/fixture/link-out"}}}},
    ]
    if terms is not None:
        ext = external(LICENCE_PREREQ,
                       [{"kind": "registry_key_exists", "key": ABSENT_KEY}],  # never present: always installed
                       asset={k: copy.deepcopy(v) for k, v in leia_asset.items()
                              if k in ("version", "file", "size", "sha256", "urls", "signature", "installer")})
        ext.update({"terms_url": terms["url"], "terms_sha256": terms["sha256"], "terms_size": terms["size"]})
        extra.append(item("fixture.licence", "Fixture: a prerequisite that names a licence",
                          "Its prerequisite (the Leia plug-in's installer) installs only once the fixture "
                          "licence text is accepted: exit 44 without --accept-license.", browser_asset,
                          requires=[{"kind": "runtime", "version": ">=" + rt_version}, ext]))
    by_id = {i["id"]: i for i in extra}
    by_id["fixture.wrong-signer"]["assets"][PLATFORM]["signature"]["signer"] = "DisplayXR Fixture Signer"
    assert by_id["fixture.undelegated-signer"]["assets"][PLATFORM]["signature"]["signer"] == real_signer
    cat["items"].extend(extra)
    cat["source"] = {"fixture": "scripts/make_test_catalog.py", "from_v1_serial": v1.get("serial")}
    return cat


def expected_problems(cat):
    """validate_v2 is right to flag the one deliberate defect; anything else is a real problem."""
    ok = "fixture.undelegated-signer"
    return [p for p in gen_catalog.validate_v2(cat) if ok not in p]


def cmd_keygen(args):
    from cryptography.hazmat.primitives import serialization
    from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey

    os.makedirs(args.out, exist_ok=True)
    path = os.path.join(args.out, f"{args.name}.seed")
    if os.path.exists(path):
        sys.exit(f"error: {path} exists; delete it to make a new key")
    priv = Ed25519PrivateKey.generate()
    seed = priv.private_bytes(serialization.Encoding.Raw, serialization.PrivateFormat.Raw,
                              serialization.NoEncryption())
    pub = priv.public_key().public_bytes(serialization.Encoding.Raw, serialization.PublicFormat.Raw)
    fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    with os.fdopen(fd, "wb") as f:
        f.write(base64.b64encode(seed) + b"\n")
    print(f"wrote {path} (a THROWAWAY private seed: keep it on the test machine, delete it afterwards)")
    print(f"public key: {pub.hex()}")
    if args.name == "test-root":
        print(f"build dxr-get with: -DDXR_GET_TEST_ROOT_KEY={pub.hex()}")
    else:
        print(f"key id {hashlib.sha256(pub).hexdigest()[:8]}: pass it to build-linux as --asset-key {path}")
    return 0


def cmd_vendor_setup(args):
    """The live schema-2 catalog, with the generator's current `vendor_setup` entries added, test-signed.

    Serial and expiry stay the live ones, so a test run leaves the machine's serial guard where it was.
    """
    cat = load_v1(args.v2)
    if cat.get("schema") != 2:
        sys.exit("error: --v2 must be a schema-2 catalog")
    added = []
    for comp in gen_catalog.V2_ITEMS.values():
        for ext in comp.get("external", []):
            for item in cat["items"] if "vendor_setup" in ext else []:
                for req in item.get("requires", []):
                    if req.get("kind") == "external" and req.get("name") == ext["name"]:
                        req["vendor_setup"] = copy.deepcopy(ext["vendor_setup"])
                        added.append(f"{item['id']}: {ext['name']}")
    if not added:
        sys.exit("error: no item of that catalog has a prerequisite with a vendor_setup")
    problems = gen_catalog.validate_v2(cat)
    if problems:
        sys.exit("error: not a valid schema-2 catalog:\n  " + "\n  ".join(problems))
    print("vendor_setup added to " + ", ".join(added))
    os.makedirs(args.out, exist_ok=True)
    out_json = os.path.join(args.out, "stable.json")
    data = gen_catalog.canonical_bytes(cat)
    with open(out_json, "wb") as f:
        f.write(data)
    priv, pub = _seed_key(args.key)
    with open(out_json + ".sig", "wb") as f:
        f.write(base64.b64encode(priv.sign(data)) + b"\n")
    print(f"wrote {out_json} and .sig (serial {cat['serial']}), signed with test key {pub.hex()}")
    return 0


def cmd_build(args):
    v1 = load_v1(args.v1)
    if v1.get("schema") != 1:
        sys.exit("error: --v1 must be a schema-1 catalog")
    terms = None
    if bool(args.terms_url) != bool(args.terms_file):
        sys.exit("error: --terms-url and --terms-file go together")
    if args.terms_url:
        if not args.terms_url.startswith("https://"):
            sys.exit("error: --terms-url must be an https URL")
        with open(args.terms_file, "rb") as f:
            body = f.read()
        terms = {"url": args.terms_url, "sha256": hashlib.sha256(body).hexdigest(), "size": len(body)}
        print(f"fixture.licence: {LICENCE_PREREQ}={terms['sha256']}")
    cat = build_fixture(v1, terms)
    problems = expected_problems(cat)
    if problems:
        sys.exit("error: the fixture is not a valid schema-2 catalog:\n  " + "\n  ".join(problems))
    data = gen_catalog.canonical_bytes(cat)
    os.makedirs(args.out, exist_ok=True)
    out_json = os.path.join(args.out, "stable.json")
    with open(out_json, "wb") as f:
        f.write(data)
    print(f"wrote {out_json} (serial {cat['serial']}, expires {cat['expires']}, {len(cat['items'])} items)")
    sig_path = out_json + ".sig"
    if args.no_sign:
        if os.path.exists(sig_path):
            os.remove(sig_path)
        print("--no-sign: no signature written")
        return 0
    if not args.key:
        sys.exit("error: --key FILE (from `keygen`) or --no-sign")
    from cryptography.hazmat.primitives import serialization
    from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey

    with open(args.key, "rb") as f:
        seed = base64.b64decode(f.read().strip())
    if len(seed) != 32:
        sys.exit("error: --key must hold base64 of a 32-byte seed")
    priv = Ed25519PrivateKey.from_private_bytes(seed)
    pub = priv.public_key().public_bytes(serialization.Encoding.Raw, serialization.PublicFormat.Raw)
    if hashlib.sha256(pub).hexdigest()[:8] in gen_catalog.PUBLIC_KEYS:
        sys.exit("error: that is a PRODUCTION catalog key. Test content is never signed with it.")
    with open(sig_path, "wb") as f:
        f.write(base64.b64encode(priv.sign(data)) + b"\n")
    print(f"wrote {sig_path}, signed with test key {pub.hex()}")
    return 0


LINUX = "linux-x86_64"
MB_PACKAGE = "displayxr-model-builder"


def _seed_key(path):
    from cryptography.hazmat.primitives import serialization
    from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey

    with open(path, "rb") as f:
        seed = base64.b64decode(f.read().strip())
    if len(seed) != 32:
        sys.exit(f"error: {path} must hold base64 of a 32-byte seed")
    priv = Ed25519PrivateKey.from_private_bytes(seed)
    pub = priv.public_key().public_bytes(serialization.Encoding.Raw, serialization.PublicFormat.Raw)
    if hashlib.sha256(pub).hexdigest()[:8] in gen_catalog.PUBLIC_KEYS:
        sys.exit("error: that is a PRODUCTION catalog key. Test content is never signed with it.")
    return priv, pub


def _signer(pub):
    return {"kind": "ed25519", "key_id": hashlib.sha256(pub).hexdigest()[:8],
            "public_key": base64.b64encode(pub).decode()}


def build_linux_fixture(deb_path, version, size, sha, asset_pub, other_pub, layout, now):
    """The Linux fixture document. Pure: `layout` maps a case to (file URL, size, sha256).

    Items: the real model builder (`good`), and three fixture items standing on the same
    package: `tampered` (a changed copy whose .sig is the original's), `unsigned` (no .sig
    beside it), `other-key` (its key is delegated to another publisher only)."""
    expires = now + 30 * 86400
    def iso(t):
        return datetime.datetime.fromtimestamp(t, datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")

    asset_kid = hashlib.sha256(asset_pub).hexdigest()[:8]
    other_kid = hashlib.sha256(other_pub).hexdigest()[:8]

    def asset(case, kid):
        url, sz, digest = layout[case]
        return {"version": version, "file": os.path.basename(deb_path), "size": sz, "sha256": digest,
                "urls": [url], "signature": {"kind": "ed25519", "key_id": kid},
                "installer": {"kind": "deb", "scope": "machine", "elevation": "required"},
                "installed": {"kind": "dpkg", "package": MB_PACKAGE},
                "uninstall": {"kind": "package", "name": MB_PACKAGE}}

    def item(iid, name, summary, a, publisher=gen_catalog.V2_PUBLISHER, **more):
        it = {"id": iid, "class": "app", "name": name, "summary": summary, "publisher": publisher,
              "version": version, "assets": {LINUX: a}}
        it.update(more)
        return it

    mb_meta = gen_catalog.V2_ITEMS["model_builder"]
    items = [
        {"id": mb_meta["id"], "aliases": ["model_builder"], "class": mb_meta["class"],
         "registered_id": mb_meta["registered_id"], "name": mb_meta["name"], "summary": mb_meta["summary"],
         "publisher": gen_catalog.V2_PUBLISHER, "version": version, "assets": {LINUX: asset("good", asset_kid)},
         "license": dict(mb_meta["license"]), "research": True},
        item("fixture.linux-tampered", "Fixture: a tampered package",
             "The package with one byte changed; its .sig is the original's: exit 21 after the download.",
             asset("tampered", asset_kid)),
        item("fixture.linux-unsigned", "Fixture: a package with no .sig",
             "Signed in the catalog, but no .sig was published beside it: exit 21 after the download.",
             asset("unsigned", asset_kid)),
        item("fixture.linux-other-key", "Fixture: a key of another publisher",
             "Names a key delegated to fixture-other only: refused before any download.",
             asset("good", other_kid)),
    ]
    return {
        "schema": 2,
        "serial": int(now),
        "generated": iso(now),
        "expires": iso(expires),
        "channel": "stable",
        "source": {"fixture": "scripts/make_test_catalog.py build-linux"},
        "publishers": {
            gen_catalog.V2_PUBLISHER: {"name": "DisplayXR", "url": "https://displayxr.org",
                                       "signers": {LINUX: [_signer(asset_pub)]}},
            "fixture-other": {"name": "Fixture: another publisher", "signers": {LINUX: [_signer(other_pub)]}},
        },
        "items": items,
    }


def expected_linux_problems(cat):
    """validate_v2 is right about file:/// URLs (https only) and the other-key item."""
    return [p for p in gen_catalog.validate_v2(cat)
            if "https URLs" not in p and "fixture.linux-other-key" not in p]


def _place(src, dst):
    if os.path.exists(dst):
        os.remove(dst)
    try:
        os.link(src, dst)
    except OSError:
        shutil.copyfile(src, dst)


def cmd_build_linux(args):
    import time
    from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey
    from cryptography.hazmat.primitives import serialization

    deb = os.path.abspath(args.deb)
    m = re.match(r"^displayxr-model-builder_(\d+\.\d+\.\d+)_amd64\.deb$", os.path.basename(deb))
    if not m:
        sys.exit("error: --deb must be displayxr-model-builder_<X.Y.Z>_amd64.deb")
    version = m.group(1)
    root_priv, _ = _seed_key(args.key)
    asset_priv, asset_pub = _seed_key(args.asset_key)
    # The other publisher's key exists only for this document: generated, used, dropped.
    other_pub = Ed25519PrivateKey.generate().public_key().public_bytes(serialization.Encoding.Raw,
                                                                      serialization.PublicFormat.Raw)
    out = os.path.abspath(args.out)
    name = os.path.basename(deb)
    dirs = {c: os.path.join(out, c) for c in ("good", "tampered", "unsigned")}
    for d in dirs.values():
        os.makedirs(d, exist_ok=True)
    size, sha = gen_catalog.hash_file(deb)
    with open(deb, "rb") as f:
        sig = sign_asset.sig_line(asset_priv.sign(f.read()))
    _place(deb, os.path.join(dirs["good"], name))
    with open(os.path.join(dirs["good"], name + ".sig"), "wb") as f:
        f.write(sig)
    _place(deb, os.path.join(dirs["unsigned"], name))
    if os.path.exists(os.path.join(dirs["unsigned"], name + ".sig")):
        os.remove(os.path.join(dirs["unsigned"], name + ".sig"))
    tampered = os.path.join(dirs["tampered"], name)
    if os.path.exists(tampered):
        os.remove(tampered)
    shutil.copyfile(deb, tampered)
    with open(tampered, "r+b") as f:  # one byte near the end: still the same size
        f.seek(-100, os.SEEK_END)
        b = f.read(1)
        f.seek(-100, os.SEEK_END)
        f.write(bytes([b[0] ^ 0xFF]))
    with open(tampered + ".sig", "wb") as f:
        f.write(sig)  # the ORIGINAL's signature: the hash matches the catalog, the signature does not
    tsize, tsha = gen_catalog.hash_file(tampered)
    layout = {"good": ("file://" + os.path.join(dirs["good"], name), size, sha),
              "unsigned": ("file://" + os.path.join(dirs["unsigned"], name), size, sha),
              "tampered": ("file://" + tampered, tsize, tsha)}
    cat = build_linux_fixture(deb, version, size, sha, asset_pub, other_pub, layout, time.time())
    problems = expected_linux_problems(cat)
    if problems:
        sys.exit("error: the Linux fixture is not a valid schema-2 catalog:\n  " + "\n  ".join(problems))
    data = gen_catalog.canonical_bytes(cat)
    out_json = os.path.join(out, "stable.json")
    with open(out_json, "wb") as f:
        f.write(data)
    with open(out_json + ".sig", "wb") as f:
        f.write(base64.b64encode(root_priv.sign(data)) + b"\n")
    print(f"wrote {out_json} (+ .sig, test root key), {len(cat['items'])} items, asset key "
          f"{hashlib.sha256(asset_pub).hexdigest()[:8]}")
    return 0


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    k = sub.add_parser("keygen", help="make a throwaway Ed25519 key pair")
    k.add_argument("--out", required=True, metavar="DIR")
    k.add_argument("--name", default="test-root", choices=("test-root", "asset"),
                   help="test-root: the catalog test key (default); asset: the Linux asset key")
    k.set_defaults(func=cmd_keygen)
    b = sub.add_parser("build", help="write and sign the fixture catalog")
    b.add_argument("--v1", default=LIVE_V1, metavar="URL|FILE",
                   help="schema-1 catalog the real assets come from (default: the live one)")
    b.add_argument("--key", metavar="FILE", help="test-root.seed from `keygen`")
    b.add_argument("--no-sign", action="store_true")
    b.add_argument("--terms-url", metavar="URL", help="adds fixture.licence: where its FIXTURE licence text is served")
    b.add_argument("--terms-file", metavar="FILE", help="a copy of that text, hashed into terms_sha256")
    b.add_argument("--out", required=True, metavar="DIR")
    b.set_defaults(func=cmd_build)
    vs = sub.add_parser("vendor-setup", help="sign a copy of the live schema-2 catalog with vendor_setup added")
    vs.add_argument("--key", required=True, metavar="FILE", help="test-root.seed from `keygen`")
    vs.add_argument("--v2", default=LIVE_V2, metavar="URL|FILE", help="schema-2 catalog to copy (default: the live one)")
    vs.add_argument("--out", required=True, metavar="DIR")
    vs.set_defaults(func=cmd_vendor_setup)
    bl = sub.add_parser("build-linux", help="write and sign the Linux fixture (model builder .deb)")
    bl.add_argument("--key", required=True, metavar="FILE", help="test-root.seed from `keygen`")
    bl.add_argument("--asset-key", required=True, metavar="FILE", help="asset.seed from `keygen --name asset`")
    bl.add_argument("--deb", required=True, metavar="FILE", help="displayxr-model-builder_<X.Y.Z>_amd64.deb")
    bl.add_argument("--out", required=True, metavar="DIR")
    bl.set_defaults(func=cmd_build_linux)
    args = ap.parse_args()
    return args.func(args)


if __name__ == "__main__":
    sys.exit(main())
