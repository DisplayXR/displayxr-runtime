#!/usr/bin/env python3
"""Unit tests for scripts/gen_catalog.py -- the schema-2 derivation (ADR-064).

Hermetic: no network, no signing key, no `cryptography`. The schema-1 builder
talks to GitHub, so it is replaced by a fixed schema-1 catalog; what is pinned
here is that

  * asking for schema 2 (`--out-v2`) leaves the schema-1 file byte-identical,
    and those bytes are the ones the generator wrote before schema 2 existed;
  * the schema-2 document carries the same assets (hash, size, URLs, signer)
    and nothing schema 1 does not know;
  * the validator refuses the mistakes that matter (an unsigned installable
    asset, a signer the publisher was not delegated, a non-https URL, a
    duplicate id).

    python3 scripts/tests/test_gen_catalog.py
"""
from __future__ import annotations

import argparse
import base64
import contextlib
import copy
import hashlib
import io
import json
import os
import re
import sys
import tempfile
import unittest
import urllib.error
from unittest import mock
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO_ROOT / "scripts"))

import gen_catalog  # noqa: E402

SHA_A = "a" * 64
SHA_B = "b" * 64
SHA_C = "c" * 64


def win(file: str, version: str, sha: str, args: list[str], reg: str) -> dict:
    return {
        "version": version,
        "file": file,
        "size": 1234567,
        "sha256": sha,
        "signer": "Leia, Inc.",
        "urls": [
            f"https://github.com/DisplayXR/x/releases/download/v{version}/{file}",
            "https://api.github.com/repos/DisplayXR/x/releases/assets/1",
        ],
        "args": args,
        "registry_version": reg,
    }


def v1_fixture() -> dict:
    """A schema-1 catalog in the generator's own key order."""
    return {
        "schema": 1,
        "serial": 1794877934,
        "generated": "2026-11-17T01:12:14Z",
        "expires": "2026-12-17T01:12:14Z",
        "channel": "stable",
        "source": {"versions_json_sha": "0123456789abcdef0123456789abcdef01234567"},
        "signers": {"windows": ["Leia, Inc."]},
        "components": {
            "runtime": {
                "recommended": "2.69.2",
                "windows": win("DisplayXRSetup-2.69.2.exe", "2.69.2", SHA_A, ["/S", "/NOSTART"],
                               "HKLM\\Software\\DisplayXR\\Runtime\\Version"),
            },
            "leia_plugin": {
                "recommended": "2.23.0",
                "kind": "display_plugin",
                "requires": {"runtime": ">=2.66.8"},
                # windows.version lags `recommended`: the carried-forward case.
                "windows": win("DisplayXRLeiaSRSetup-2.22.0.exe", "2.22.0", SHA_B, ["/S"],
                               "HKLM\\Software\\DisplayXR\\Plugins\\LeiaSR\\Version"),
                "detect": [
                    {"kind": "edid", "man": 44048, "prod": 16711, "confidence": "high", "note": "DELL_8K32"},
                    {"kind": "registry_dword_min", "key": "HKLM\\SOFTWARE\\Dimenco\\Simulated Reality",
                     "value": "NConnectedDevices", "min": 1, "confidence": "high", "note": "SR"},
                ],
            },
            # No windows block: a pin whose asset is not listable.
            "browser": {"recommended": "1.10.5", "requires": {"runtime": ">=2.62.0"}},
        },
    }


def extra_fixture() -> dict:
    """What build_extra_components returns: the schema-2-only components."""
    return {
        "conversion_open": {
            "recommended": "0.1.1",
            "windows": win("DisplayXROpenConversionSetup-0.1.1.exe", "0.1.1", SHA_C, ["/S"],
                           "HKLM\\Software\\DisplayXR\\Plugins\\OpenConversion\\Version"),
        },
        "leia_conversion": {
            "recommended": "0.1.0",
            "requires": {"runtime": ">=2.41.0"},
            "windows": win("DisplayXRLeiaConversionSetup-0.1.0.exe", "0.1.0", "d" * 64, ["/S"],
                           "HKLM\\Software\\DisplayXR\\Plugins\\LeiaConversion\\Version"),
        },
        "ultraleap": {
            "recommended": "0.1.0",
            "runtime_exact": "2.69.3",
            "requires": {"runtime": ">=2.69.3"},
            "windows": win("DisplayXRUltraleapSetup-0.1.0.7.exe", "0.1.0", "e" * 64, ["/S"],
                           "HKLM\\Software\\DisplayXR\\Plugins\\Ultraleap\\Version"),
        },
        "tracking_open": {
            "recommended": "0.2.0",
            "requires": {"runtime": ">=2.58.0"},
            "windows": win("DisplayXROpenTrackingSetup-0.2.0.exe", "0.2.0", "9" * 64, ["/S"],
                           "HKLM\\Software\\DisplayXR\\Plugins\\OpenTracking\\Version"),
        },
        "shell": {
            "recommended": "2.4.2",
            "requires": {"runtime": ">=2.36.0"},
            "windows": win("DisplayXRShellSetup-2.4.2.exe", "2.4.2", "f" * 64, ["/S"],
                           "HKLM\\Software\\DisplayXR\\WorkspaceControllers\\shell\\Version"),
        },
    }


# sha256 of canonical_bytes(v1_fixture()) as written by the generator at
# origin/main before the schema-2 change. A change to the schema-1 serialisation
# (indent, key order, escaping, trailing newline) fails here: deployed dxr-get
# builds verify a signature over exactly these bytes.
V1_FIXTURE_SHA256 = "d74ac74ac6c016e91c1730e1d643e85d45445947147c8c30721df8f372709023"


class Schema1Untouched(unittest.TestCase):
    def test_canonical_bytes_are_pinned(self):
        data = gen_catalog.canonical_bytes(v1_fixture())
        self.assertEqual(hashlib.sha256(data).hexdigest(), V1_FIXTURE_SHA256)
        self.assertTrue(data.endswith(b"\n"))
        self.assertNotIn(b"\r", data)

    def test_build_v2_does_not_modify_v1(self):
        v1 = v1_fixture()
        before = copy.deepcopy(v1)
        v2 = gen_catalog.build_catalog_v2(v1)
        self.assertEqual(v1, before)
        # No aliasing either: editing the result must not reach the input.
        v2["items"][1]["detect"][0]["man"] = 0
        v2["items"][0]["assets"]["windows-x64"]["urls"].append("https://example.invalid/x")
        v2["source"]["versions_json_sha"] = "changed"
        self.assertEqual(v1, before)

    def run_generate(self, out: Path, out_v2: Path | None) -> None:
        saved = gen_catalog.build_catalog
        saved_extra = gen_catalog.build_extra_components
        gen_catalog.build_catalog = lambda versions, verifier, download_dir, previous=None: v1_fixture()
        gen_catalog.build_extra_components = lambda versions, verifier, download_dir: extra_fixture()
        try:
            rc = gen_catalog.cmd_generate(argparse.Namespace(
                versions=str(REPO_ROOT / "versions.json"), download_dir=str(out / "dl"), previous=None,
                verifier="none", out=str(out), no_sign=True, out_v2=str(out_v2) if out_v2 else None))
        finally:
            gen_catalog.build_catalog = saved
            gen_catalog.build_extra_components = saved_extra
        self.assertEqual(rc, 0)

    def test_generate_writes_identical_schema1_with_and_without_v2(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp = Path(tmp)
            self.run_generate(tmp / "a", None)
            self.run_generate(tmp / "b", tmp / "b2")
            a = (tmp / "a" / "stable.json").read_bytes()
            b = (tmp / "b" / "stable.json").read_bytes()
            self.assertEqual(a, b)
            self.assertEqual(hashlib.sha256(a).hexdigest(), V1_FIXTURE_SHA256)
            self.assertEqual(sorted(p.name for p in (tmp / "a").iterdir() if p.is_file()), ["stable.json"])
            v2 = json.loads((tmp / "b2" / "stable.json").read_bytes())
            self.assertEqual(v2["schema"], 2)
            self.assertFalse((tmp / "b2" / "stable.json.sig").exists())  # --no-sign

    def test_out_v2_must_not_be_the_schema1_directory(self):
        with tempfile.TemporaryDirectory() as tmp:
            with self.assertRaises(SystemExit):
                self.run_generate(Path(tmp), Path(tmp))
            # The schema-1 file was written before the refusal and is intact.
            data = (Path(tmp) / "stable.json").read_bytes()
            self.assertEqual(hashlib.sha256(data).hexdigest(), V1_FIXTURE_SHA256)


class Schema2Content(unittest.TestCase):
    def setUp(self):
        self.v1 = v1_fixture()
        self.v2 = gen_catalog.build_catalog_v2(self.v1)
        self.items = {i["id"]: i for i in self.v2["items"]}

    def test_header_follows_schema1(self):
        for key in ("serial", "generated", "expires", "channel", "source"):
            self.assertEqual(self.v2[key], self.v1[key])
        self.assertEqual(self.v2["schema"], 2)
        self.assertEqual(self.v2["publishers"]["displayxr"]["signers"]["windows-x64"],
                         [{"kind": "authenticode", "subject_cn": "Leia, Inc."}])

    def test_items_and_aliases(self):
        self.assertEqual(list(self.items), ["runtime", "leia-sr", "browser"])
        self.assertEqual(self.items["leia-sr"]["aliases"], ["leia_plugin"])
        self.assertEqual(self.items["leia-sr"]["class"], "display_processor")
        self.assertEqual(self.items["leia-sr"]["registered_id"], "leia-sr")
        self.assertEqual(self.items["runtime"]["class"], "runtime")
        self.assertEqual(self.items["browser"]["class"], "app")
        self.assertNotIn("registered_id", self.items["browser"])

    def test_asset_is_the_same_file(self):
        for name, item_id in (("runtime", "runtime"), ("leia_plugin", "leia-sr")):
            w = self.v1["components"][name]["windows"]
            a = self.items[item_id]["assets"]["windows-x64"]
            for key in ("version", "file", "size", "sha256", "urls"):
                self.assertEqual(a[key], w[key])
            self.assertEqual(a["signature"], {"kind": "authenticode", "signer": w["signer"]})
            self.assertEqual(a["installer"]["args"], w["args"])
            self.assertEqual(a["installed"], {"kind": "registry_sz", "path": w["registry_version"]})

    def test_pin_and_carried_forward_asset_version_stay_distinct(self):
        self.assertEqual(self.items["leia-sr"]["version"], "2.23.0")
        self.assertEqual(self.items["leia-sr"]["assets"]["windows-x64"]["version"], "2.22.0")

    def test_requires_and_detect(self):
        req = self.items["leia-sr"]["requires"]
        self.assertEqual(req[0], {"kind": "runtime", "version": ">=2.66.8"})
        self.assertEqual((req[1]["kind"], req[1]["name"], req[1]["min_version"]),
                         ("external", "LeiaSR Runtime", "1.34.8"))
        self.assertEqual(len(req), 2)
        self.assertNotIn("requires", self.items["runtime"])
        self.assertEqual(self.items["leia-sr"]["detect"], self.v1["components"]["leia_plugin"]["detect"])

    def test_unlistable_component_has_no_assets(self):
        self.assertNotIn("assets", self.items["browser"])

    def test_nothing_is_guessed(self):
        # Schema 1 does not know these; the derivation must not invent them.
        for item in self.v2["items"]:
            for key in ("abi", "tier", "license", "conformance", "provenance"):
                self.assertNotIn(key, item)

    def test_uninstall_rules(self):
        # The engine copies this command into the install receipt. Known for the
        # Leia plug-in and the browser (their Add/Remove Programs keys); never
        # emitted for the runtime, and never without an asset to install.
        arp = "HKLM\\Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\"
        self.assertNotIn("uninstall", self.items["runtime"]["assets"]["windows-x64"])
        self.assertEqual(self.items["leia-sr"]["assets"]["windows-x64"]["uninstall"],
                         {"kind": "registry_command", "path": arp + "DisplayXRLeiaSR\\UninstallString", "args": ["/S"]})
        self.assertNotIn("assets", self.items["browser"])  # unlistable in the fixture: no rule without an asset
        v1 = v1_fixture()
        v1["components"]["browser"]["windows"] = win("DisplayXR-Browser-Setup-1.10.5.exe", "1.10.5", SHA_C, ["/S"],
                                                     "HKLM\\Software\\DisplayXR\\Browser\\Version")
        v2 = gen_catalog.build_catalog_v2(v1)
        self.assertEqual(v2["items"][2]["assets"]["windows-x64"]["uninstall"],
                         {"kind": "registry_command", "path": arp + "DisplayXR Browser\\UninstallString", "args": ["/S"]})
        self.assertEqual(gen_catalog.validate_v2(v2), [])
        # The schema-1 document knows nothing of it.
        self.assertNotIn(b"ninstall", gen_catalog.canonical_bytes(v1))

    def test_unknown_component_is_not_listed(self):
        self.v1["components"]["mystery"] = {"recommended": "1.0.0"}
        v2 = gen_catalog.build_catalog_v2(self.v1)
        self.assertEqual([i["id"] for i in v2["items"]], ["runtime", "leia-sr", "browser"])

    def test_generated_document_validates(self):
        self.assertEqual(gen_catalog.validate_v2(self.v2), [])


class Schema2OnlyComponents(unittest.TestCase):
    """The providers schema 1 cannot describe (V2_ONLY_COMPONENTS)."""

    def setUp(self):
        self.v2 = gen_catalog.build_catalog_v2(v1_fixture(), extra=extra_fixture())
        self.items = {i["id"]: i for i in self.v2["items"]}

    def test_they_follow_the_schema1_components_and_validate(self):
        self.assertEqual([i["id"] for i in self.v2["items"]],
                         ["runtime", "leia-sr", "browser", "open-conversion", "leia-conversion", "ultraleap",
                          "open-tracking", "displayxr-shell"])
        self.assertEqual(gen_catalog.validate_v2(self.v2), [])

    def test_schema1_never_carries_them(self):
        names = {c["name"] for c in gen_catalog.V2_ONLY_COMPONENTS}
        self.assertFalse(names & {c["name"] for c in gen_catalog.COMPONENTS})
        self.assertFalse(names & set(v1_fixture()["components"]))

    def test_open_conversion_is_the_recommended_converter(self):
        item = self.items["open-conversion"]
        self.assertEqual((item["class"], item["registered_id"]), ("conversion_provider", "open-conversion"))
        self.assertIs(item["recommended"], True)
        self.assertEqual(item["aliases"], ["conversion_open"])
        self.assertNotIn("requires", item)  # it declares no floor; none is invented
        # Nothing else is recommended without a hardware match.
        self.assertEqual([i["id"] for i in self.v2["items"] if i.get("recommended")], ["open-conversion"])

    def test_user_facing_strings_do_not_name_the_vendor_converter_technology(self):
        # What a user reads of an item: its name, its summary, and the name of each
        # thing it requires (Dashboard rows, the installer's component page, `dxr-get`).
        # Ids, aliases, registry keys and a detect rule's `note` are not shown and stay.
        item = self.items["leia-conversion"]
        self.assertEqual(item["name"], "DXR Leia Conversion")
        self.assertEqual(item["summary"], "2D-to-3D conversion from the display maker.")
        self.assertEqual(item["requires"][1]["name"], "Leia conversion runtime")
        self.assertEqual((item["id"], item["registered_id"], item["aliases"]),
                         ("leia-conversion", "leia-conversion", ["leia_conversion"]))
        for i in self.v2["items"]:
            shown = [i.get("name", ""), i.get("summary", "")]
            shown += [r.get("name", "") for r in i.get("requires", [])]
            for text in shown:
                self.assertNotIn("neurd", text.lower(), "%s: %r" % (i["id"], text))

    def test_leia_conversion_neurd_asset_when_resolved(self):
        # resolve_external_assets() found the public build: the external entry carries it
        # as an ordinary signed Windows asset, installed only when the detect rule is unmet.
        win = {"version": "0.5.1", "file": "NeurD-Runtime-0.5.1+300.abcdef0-leia-win64.exe",
               "size": 123, "sha256": "ab" * 32, "signer": "Leia, Inc.",
               "urls": ["https://github.com/LeiaInc/NeurD-Runtime/releases/download/v0.5.1/x.exe",
                        "https://api.github.com/repos/LeiaInc/NeurD-Runtime/releases/assets/1"],
               "args": ["/S"], "registry_version": "HKLM\\SOFTWARE\\LeiaInc\\NeurD\\Version",
               # Fixture values: never a real licence text's hash.
               "terms_url": "https://github.com/LeiaInc/NeurD-Runtime/releases/download/v0.5.1/EULA.txt",
               "terms_sha256": "5e" * 32, "terms_size": 4321}
        src = gen_catalog.V2_ITEMS["leia_conversion"]["external"][0]["asset_source"]
        self.assertEqual((src["org"], src["repo"]), ("LeiaInc", "NeurD-Runtime"))
        self.assertTrue(re.fullmatch(src["asset_re"], win["file"]))
        self.assertFalse(re.fullmatch(src["asset_re"], "NeurD-Runtime-0.5.1+300.abcdef0-internal-win64.exe"))
        cat = gen_catalog.build_catalog_v2(
            {"serial": 1, "generated": "x", "expires": "y", "channel": "stable", "source": {},
             "components": {}, "signers": {"windows": ["Leia, Inc."]}},
            extra={"leia_conversion": {"recommended": "0.2.0"}},
            external_assets={"Leia conversion runtime": win})
        item = next(i for i in cat["items"] if i["id"] == "leia-conversion")
        ext = next(r for r in item["requires"] if r["kind"] == "external")
        self.assertNotIn("asset_source", ext)
        a = ext["asset"]["windows-x64"]
        self.assertEqual((a["version"], a["file"], a["sha256"]), ("0.5.1", win["file"], win["sha256"]))
        self.assertEqual(a["signature"], {"kind": "authenticode", "signer": "Leia, Inc."})
        self.assertEqual(a["installer"]["args"], ["/S"])
        self.assertEqual(a["installed"]["path"], "HKLM\\SOFTWARE\\LeiaInc\\NeurD\\Version")
        # ADR-064 §6 Amendment 1: an internal or research copy already present is replaced
        # with this build. Replaceable = Edition "internal", or no Edition, no OEM
        # licensing library in the install directory (the key's default value) and no
        # `-leia` in Version (a public build from before Edition, e.g. leia1, is not
        # reinstalled on every install/update).
        key = "HKLM\\SOFTWARE\\LeiaInc\\NeurD"
        self.assertEqual(ext["replace"], {"when": [
            [{"kind": "registry_sz_equals", "key": key, "value": "Edition", "equals": "internal"}],
            [{"kind": "registry_value_absent", "key": key, "value": "Edition"},
             {"kind": "file_absent_in_registry_dir", "key": key, "value": "", "file": "LexActivator.dll"},
             {"kind": "registry_sz_lacks", "key": key, "value": "Version", "substring": "-leia"}],
        ]})
        self.assertEqual(gen_catalog.validate_v2(cat, set()), [])
        # A build resolved with no licence is never listed installable: declared only.
        bare = {k: v for k, v in win.items() if not k.startswith("terms_")}
        cat = gen_catalog.build_catalog_v2(
            {"serial": 1, "generated": "x", "expires": "y", "channel": "stable", "source": {},
             "components": {}, "signers": {"windows": ["Leia, Inc."]}},
            extra={"leia_conversion": {"recommended": "0.2.0"}},
            external_assets={"Leia conversion runtime": bare})
        item = next(i for i in cat["items"] if i["id"] == "leia-conversion")
        ext = next(r for r in item["requires"] if r["kind"] == "external")
        self.assertNotIn("asset", ext)
        self.assertNotIn("terms_url", ext)
        self.assertEqual(gen_catalog.validate_v2(cat, set()), [])
        # And validate_v2 refuses an installable prerequisite that names no licence.
        ext["asset"] = {"windows-x64": {}}
        self.assertTrue(any("needs terms_url and terms_sha256" in p for p in gen_catalog.validate_v2(cat, set())))

    def test_superseded_versions(self):
        src = gen_catalog.V2_ITEMS["leia_conversion"]["external"][0]["asset_source"]
        rx = src["superseded"]["version_re"]

        def rel(tag, ver, draft=False, edition="leia"):
            return {"tag_name": tag, "draft": draft, "assets": [
                {"name": "EULA.txt"}, {"name": f"NeurD-Runtime-{ver}-{edition}-win64.exe"},
                {"name": f"NeurD-Runtime-{ver}-leia-linux-amd64.deb"}]}
        rels = [rel("v0.5.2-rc10", "0.5.2-v0.5.2-rc10-QA+240.aaaaaaa"),
                rel("v0.5.2-rc8", "0.5.2-v0.5.2-rc8-QA+231.d5393ea"),
                rel("v0.5.2-rc7", "0.5.2-v0.5.2-rc7-QA+230.bbbbbbb", draft=True),
                rel("v0.5.2-rc6", "0.5.2-v0.5.2-rc6-QA+228.afbeab2"),
                rel("v0.5.2-rc5", "0.5.2-v0.5.2-rc5-QA+227.54c7c47", edition="internal"),
                rel("v0.5.1-rc4", "0.5.1-v0.5.1-rc4-QA+218.1219b29"),
                rel("nightly", "0.1.0")]
        # Older published public builds only: not the current one, not a newer one, not a
        # draft, not another edition.
        self.assertEqual(gen_catalog.superseded_versions(rels, "v0.5.2-rc8", rx),
                         ["0.5.1-v0.5.1-rc4-QA+218.1219b29", "0.5.2-v0.5.2-rc6-QA+228.afbeab2"])
        # A rollback never names the newer release it rolls back from.
        self.assertEqual(gen_catalog.superseded_versions(rels, "v0.5.1-rc4", rx), [])
        # rc10 is newer than rc8 (numbers compare as numbers); a tag that is no version: none.
        self.assertIn("0.5.2-v0.5.2-rc8-QA+231.d5393ea",
                      gen_catalog.superseded_versions(rels, "v0.5.2-rc10", rx))
        self.assertEqual(gen_catalog.superseded_versions(rels, "latest", rx), [])

    def _resolve_neurd(self, listing):
        """resolve_external_assets() on a NeurD-Runtime whose latest release is v0.5.2-rc8;
        `listing` is its release listing, or the exception reading it raises."""
        base = "https://github.com/LeiaInc/NeurD-Runtime/releases/download/v0.5.2-rc8/"
        exe = "NeurD-Runtime-0.5.2-v0.5.2-rc8-QA+231.d5393ea-leia-win64.exe"
        latest = {"tag_name": "v0.5.2-rc8", "assets": [
            {"id": 1, "name": exe, "size": 3, "browser_download_url": base + exe},
            {"id": 2, "name": "EULA.txt", "size": 3, "browser_download_url": base + "EULA.txt"}]}

        def fake_api(path):
            if "NeurD-Runtime" not in path:
                raise urllib.error.URLError("other sources are not under test")
            if path.endswith("/releases/latest"):
                return latest
            if isinstance(listing, Exception):
                raise listing
            return [latest] + listing
        with tempfile.TemporaryDirectory() as d, \
                mock.patch.object(gen_catalog, "api_json", fake_api), \
                mock.patch.object(gen_catalog, "download", lambda url, dest: (3, "ef" * 32)):
            return gen_catalog.resolve_external_assets(lambda path: "Leia, Inc.", d)

    def test_older_public_neurd_is_replaced(self):
        old = "0.5.2-v0.5.2-rc6-QA+228.afbeab2"
        listing = [{"tag_name": "v0.5.2-rc6", "assets": [{"name": f"NeurD-Runtime-{old}-leia-win64.exe"}]}]
        key = "HKLM\\SOFTWARE\\LeiaInc\\NeurD"
        group = [{"kind": "registry_sz_equals", "key": key, "value": "Edition", "equals": "leia"},
                 {"kind": "registry_sz_equals", "key": key, "value": "Version", "equals": old}]

        def when(listing):
            got = self._resolve_neurd(listing)
            cat = gen_catalog.build_catalog_v2(
                {"serial": 1, "generated": "x", "expires": "y", "channel": "stable", "source": {},
                 "components": {}, "signers": {"windows": ["Leia, Inc."]}},
                extra={"leia_conversion": {"recommended": "0.2.0"}}, external_assets=got)
            self.assertEqual(gen_catalog.validate_v2(cat, set()), [])
            item = next(i for i in cat["items"] if i["id"] == "leia-conversion")
            ext = next(r for r in item["requires"] if r["kind"] == "external")
            self.assertIn("asset", ext)
            self.assertNotIn("replace_when", json.dumps(cat))
            return ext["replace"]["when"]
        self.assertEqual(when(listing)[2:], [group])
        # Generating twice does not pile up groups on the shared table.
        self.assertEqual(len(when(listing)), 3)
        # The listing cannot be read: the build is still listed, older copies stay.
        self.assertEqual(len(when(urllib.error.URLError("503"))), 2)

    def test_leia_conversion_neurd_terms_url(self):
        # The licence published on the same release as the build travels with it: the
        # installer runs with /S, which skips its own licence page, so a client shows this.
        src = gen_catalog.V2_ITEMS["leia_conversion"]["external"][0]["asset_source"]
        self.assertTrue(re.fullmatch(src["terms_re"], "EULA.txt"))
        url = "https://github.com/LeiaInc/NeurD-Runtime/releases/download/v0.5.2/EULA.txt"
        win = {"version": "0.5.2", "file": "NeurD-Runtime-0.5.2+300.abcdef0-leia-win64.exe",
               "size": 123, "sha256": "ab" * 32, "signer": "Leia, Inc.",
               "urls": ["https://github.com/LeiaInc/NeurD-Runtime/releases/download/v0.5.2/x.exe"],
               "args": ["/S"], "registry_version": "HKLM\\SOFTWARE\\LeiaInc\\NeurD\\Version",
               # Fixture values: never a real licence text's hash.
               "terms_url": url, "terms_sha256": "5e" * 32, "terms_size": 4321}
        cat = gen_catalog.build_catalog_v2(
            {"serial": 1, "generated": "x", "expires": "y", "channel": "stable", "source": {},
             "components": {}, "signers": {"windows": ["Leia, Inc."]}},
            extra={"leia_conversion": {"recommended": "0.2.0"}},
            external_assets={"Leia conversion runtime": win})
        item = next(i for i in cat["items"] if i["id"] == "leia-conversion")
        ext = next(r for r in item["requires"] if r["kind"] == "external")
        self.assertEqual(ext["terms_url"], url)
        # The text a user accepts is named by its hash, which dxr-get checks before it installs.
        self.assertEqual((ext["terms_sha256"], ext["terms_size"]), ("5e" * 32, 4321))
        for key in ("terms_url", "terms_sha256", "terms_size"):
            self.assertNotIn(key, ext["asset"]["windows-x64"])
        self.assertEqual(gen_catalog.validate_v2(cat, set()), [])
        ext["terms_url"] = "http://example.com/EULA.txt"
        self.assertTrue(any("terms_url must be an https URL" in p for p in gen_catalog.validate_v2(cat, set())))
        ext["terms_url"] = url
        for bad in (None, "5E" * 32, "5e" * 31, ""):
            if bad is None:
                del ext["terms_sha256"]
            else:
                ext["terms_sha256"] = bad
            self.assertTrue(any("terms_url without terms_sha256" in p for p in gen_catalog.validate_v2(cat, set())),
                            bad)
        ext["terms_sha256"] = "5e" * 32
        self.assertEqual(gen_catalog.validate_v2(cat, set()), [])
        ext["terms_size"] = 0
        self.assertTrue(any("terms_size is not a positive integer" in p for p in gen_catalog.validate_v2(cat, set())))
        del ext["terms_url"]
        self.assertTrue(any("without terms_url" in p for p in gen_catalog.validate_v2(cat, set())))

    def test_leia_sr_runtime_prerequisite(self):
        # Declared on the plug-in. With no resolved release it installs nothing; it is met by
        # a 1.39+ runtime (InstalledVersion) or by ANY SR platform, so a display maker's
        # 1.34.x is never replaced: no `replace`, ever.
        ext = self.items["leia-sr"]["requires"][1]
        self.assertNotIn("asset", ext)
        self.assertNotIn("asset_source", ext)
        self.assertNotIn("replace", ext)
        kinds = [(r["kind"], r.get("key", r.get("name"))) for r in ext["detect"]]
        self.assertEqual(kinds, [
            ("registry_sz_min", "HKLM\\SOFTWARE\\LeiaInc\\LeiaSR\\Install"),
            ("registry_sz_min", "HKLM\\SOFTWARE\\WOW6432Node\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\Simulated Reality Platform"),
            ("service_exists", "SR Service")])
        self.assertEqual(src_args := gen_catalog.V2_ITEMS["leia_plugin"]["external"][0]["asset_source"]["args"],
                         ["/S", "/SOURCE=displayxr"])
        self.assertEqual(ext["detect"][0]["min"], ext["min_version"])
        src = gen_catalog.V2_ITEMS["leia_plugin"]["external"][0]["asset_source"]
        self.assertEqual((src["org"], src["repo"], src["select"]), ("LeiaInc", "LeiaSR-Runtime", "highest_version"))
        self.assertNotIn("manifest_url", src)  # no SharePoint source, and no fallback to one
        self.assertNotIn("enabled", src)
        self.assertTrue(re.fullmatch(src["asset_re"], "LeiaSR-Runtime-1.39.1-rc2-QA-win64.exe"))
        self.assertFalse(re.fullmatch(src["asset_re"], "LeiaSR-SRService-1.39.0+3844.d46e76c542-win-arm64.zip"))
        self.assertFalse(re.fullmatch(src["asset_re"], "leiasr-runtime_1.39.0+3844.d46e76c542_amd64.deb"))
        self.assertFalse(re.fullmatch(src["asset_re"], "LeiaSR-Runtime-1.39.1-rc2-QA-macos.pkg"))
        self.assertTrue(re.fullmatch(src["terms_re"], "LeiaSR-Runtime-EULA.txt"))
        self.assertFalse(re.fullmatch(src["terms_re"], "LeiaSR-Runtime-EULA.txt.sig"))
        self.assertFalse(re.fullmatch(src["tag_re"], "probe-v1.0.0"))

    def test_leia_sr_runtime_asset_when_resolved(self):
        win = {"version": "1.39.0", "file": "LeiaSR-Runtime-1.39.0-rc2-QA-win64.exe",
               "size": 345302656, "sha256": "cd" * 32, "signer": "Leia, Inc.",
               "urls": ["https://github.com/LeiaInc/LeiaSR-Runtime/releases/download/v1.39.0-rc2-QA/x.exe",
                        "https://api.github.com/repos/LeiaInc/LeiaSR-Runtime/releases/assets/1"],
               "args": ["/S"],
               "registry_version": "HKLM\\SOFTWARE\\LeiaInc\\LeiaSR\\Install\\InstalledVersion",
               "terms_url": "https://github.com/LeiaInc/LeiaSR-Runtime/releases/download/v1.39.0-rc2-QA/LeiaSR-Runtime-EULA.txt",
               "terms_sha256": "ef" * 32, "terms_size": 6575}
        v1 = v1_fixture()
        cat = gen_catalog.build_catalog_v2(v1, external_assets={"LeiaSR Runtime": win})
        item = next(i for i in cat["items"] if i["id"] == "leia-sr")
        ext = next(r for r in item["requires"] if r["kind"] == "external")
        a = ext["asset"]["windows-x64"]
        self.assertEqual((a["version"], a["file"], a["size"]), ("1.39.0", win["file"], win["size"]))
        self.assertEqual(a["signature"], {"kind": "authenticode", "signer": "Leia, Inc."})
        self.assertEqual(a["installed"]["path"], win["registry_version"])
        self.assertNotIn("replace", ext)
        self.assertEqual(gen_catalog.validate_v2(cat, set()), [])

    GH_SRC = {"kind": "external", "name": "Test Runtime", "min_version": "1.0.0", "detect": [],
              "asset_source": {"org": "Acme", "repo": "Runtime", "prerelease_ok": True,
                               "asset_re": r"Runtime-[0-9][^/]*-win64\.exe", "args": ["/S"],
                               "registry_version": "HKLM\\SOFTWARE\\Acme\\Version"}}

    def _only(self, ext):
        return {"x": {"external": [ext]}}

    def test_prerelease_source_takes_newest_published_never_a_draft(self):
        def rel(tag, published, draft=False):
            return {"tag_name": tag, "draft": draft, "prerelease": True, "published_at": published,
                    "assets": [{"id": 7, "name": f"Runtime-{tag[1:]}-win64.exe", "size": 3,
                                "browser_download_url": f"https://github.com/x/{tag}.exe"}]}
        listing = [rel("v1.40.0-rc1", None, draft=True), rel("v1.39.0-rc1", "2026-11-22T00:00:00Z"),
                   rel("v1.39.0-rc2", "2026-12-02T00:00:00Z")]
        calls = []

        def fake_api(path):
            calls.append(path)
            if path.endswith("/releases/latest"):
                raise urllib.error.URLError("404")  # only pre-releases exist
            return listing

        def run(ext):
            with tempfile.TemporaryDirectory() as d, \
                    mock.patch.object(gen_catalog, "V2_ITEMS", self._only(ext)), \
                    mock.patch.object(gen_catalog, "api_json", fake_api), \
                    mock.patch.object(gen_catalog, "download", lambda url, dest: (3, "ef" * 32)):
                return gen_catalog.resolve_external_assets(lambda path: "Leia, Inc.", d)
        # A source that names no licence is never listed installable: declared only.
        self.assertNotIn("Test Runtime", run(self.GH_SRC))
        # A source that names one: its URL on the same release, with the hash of its text. When
        # it is missing, the build is not listed: never installable without its licence.
        with_terms = copy.deepcopy(self.GH_SRC)
        with_terms["asset_source"]["terms_re"] = r"^EULA\.txt$"  # anchored works too
        self.assertNotIn("Test Runtime", run(with_terms))
        # The text is always downloaded and hashed here (the fake download returns (3, "ef"*32));
        # the release's digest, when GitHub gives one, must agree (fixture values).
        listing[2]["assets"].append({"id": 8, "name": "EULA.txt", "size": 3, "digest": "sha256:" + "ef" * 32,
                                     "browser_download_url": "https://github.com/x/v1.39.0-rc2/EULA.txt"})
        got = run(with_terms)["Test Runtime"]
        self.assertEqual((got["version"], got["file"]), ("1.39.0", "Runtime-1.39.0-rc2-win64.exe"))
        self.assertEqual((got["terms_url"], got["terms_sha256"], got["terms_size"]),
                         ("https://github.com/x/v1.39.0-rc2/EULA.txt", "ef" * 32, 3))
        # A digest the text does not hash to: a stale hash never reaches clients.
        listing[2]["assets"][-1]["digest"] = "sha256:" + "7a" * 32
        self.assertNotIn("Test Runtime", run(with_terms))
        # No digest: the downloaded text's hash.
        del listing[2]["assets"][-1]["digest"]
        got = run(with_terms)["Test Runtime"]
        self.assertEqual((got["terms_sha256"], got["terms_size"]), ("ef" * 32, 3))
        # A text whose size is not the release's: not established, not listed.
        listing[2]["assets"][-1]["size"] = 4
        self.assertNotIn("Test Runtime", run(with_terms))
        listing[2]["assets"][-1]["size"] = 3
        self.assertIn("/repos/Acme/Runtime/releases?per_page=30", calls)
        # Drafts only: nothing is listed.
        listing[:] = [rel("v1.39.0-rc2", None, draft=True)]
        self.assertNotIn("Test Runtime", run(with_terms))
        # Switched off: not even asked.
        off = copy.deepcopy(with_terms)
        off["asset_source"]["enabled"] = False
        calls.clear()
        self.assertNotIn("Test Runtime", run(off))
        self.assertEqual(calls, [])

    # LeiaInc/LeiaSR-Runtime as GitHub lists it: drafts, a probe line, prereleases, finals.
    SR_EULA = (8524, "51" * 32)  # (size, sha256) the licence text has when downloaded

    @staticmethod
    def _sr_rel(tag, draft=False, prerelease=True, eula=True, installer=True, aid=100):
        v = tag[1:]
        assets = []
        if installer:
            assets.append({"id": aid, "name": f"LeiaSR-Runtime-{v}-win64.exe", "size": 5,
                           "digest": "sha256:" + "ab" * 32,
                           "browser_download_url": f"https://github.com/LeiaInc/LeiaSR-Runtime/releases/download/{tag}/LeiaSR-Runtime-{v}-win64.exe"})
            assets.append({"id": aid + 1, "name": f"LeiaSR-Runtime-{v}-macos.pkg", "size": 9,
                           "browser_download_url": f"https://github.com/LeiaInc/LeiaSR-Runtime/releases/download/{tag}/x.pkg"})
        if eula:
            assets.append({"id": aid + 2, "name": "LeiaSR-Runtime-EULA.txt", "size": 8524,
                           "digest": "sha256:" + "51" * 32,
                           "browser_download_url": f"https://github.com/LeiaInc/LeiaSR-Runtime/releases/download/{tag}/LeiaSR-Runtime-EULA.txt"})
        return {"tag_name": tag, "draft": draft, "prerelease": prerelease, "assets": assets,
                "published_at": None if draft else "2026-12-01T00:00:00Z"}

    def _resolve_leiasr(self, listing, signer="Leia, Inc.", installer=(5, "ab" * 32)):
        seen = {"api": [], "download": [], "terms": []}

        def fake_api(path):
            seen["api"].append(path)
            if "LeiaSR-Runtime" not in path:
                raise urllib.error.URLError("other sources are not under test")
            if path.endswith("/releases/latest"):
                raise AssertionError("never /releases/latest: the probe line can hold it")
            return listing

        def fake_download(url, dest):
            if url.endswith("EULA.txt"):
                seen["terms"].append(url)
                return self.SR_EULA
            seen["download"].append(url)
            return installer
        with tempfile.TemporaryDirectory() as d, \
                mock.patch.object(gen_catalog, "api_json", fake_api), \
                mock.patch.object(gen_catalog, "download", fake_download):
            out = gen_catalog.resolve_external_assets(lambda path: signer, d)
        return out.get("LeiaSR Runtime"), seen

    def _live_like_listing(self):
        # Today's repository: the one published v release is a prerelease; everything else is
        # a draft (only visible to a token with access) or the probe line (/releases/latest).
        return [self._sr_rel("v1.40.0-rc1-QA", draft=True, aid=10),
                self._sr_rel("v1.39.2", draft=True, prerelease=False, aid=20),
                {"tag_name": "probe-v1.0.0", "draft": False, "prerelease": False, "assets": [
                    {"id": 30, "name": "leiasr-probe-win64.exe", "size": 1,
                     "browser_download_url": "https://github.com/x/probe.exe"}]},
                self._sr_rel("v1.39.1-rc2-QA", aid=40),
                self._sr_rel("v1.39.0-rc9-QA", aid=50)]

    def test_leiasr_from_github_releases(self):
        got, seen = self._resolve_leiasr(self._live_like_listing())
        self.assertEqual([p for p in seen["api"] if "LeiaSR" in p], ["/repos/LeiaInc/LeiaSR-Runtime/releases?per_page=100"])
        self.assertEqual((got["version"], got["file"], got["size"], got["sha256"], got["signer"]),
                         ("1.39.1", "LeiaSR-Runtime-1.39.1-rc2-QA-win64.exe", 5, "ab" * 32, "Leia, Inc."))
        self.assertEqual(got["urls"], [
            "https://github.com/LeiaInc/LeiaSR-Runtime/releases/download/v1.39.1-rc2-QA/LeiaSR-Runtime-1.39.1-rc2-QA-win64.exe",
            "https://api.github.com/repos/LeiaInc/LeiaSR-Runtime/releases/assets/40"])
        self.assertEqual(got["args"], ["/S", "/SOURCE=displayxr"])
        self.assertEqual(got["registry_version"], "HKLM\\SOFTWARE\\LeiaInc\\LeiaSR\\Install\\InstalledVersion")
        self.assertEqual((got["terms_url"], got["terms_sha256"], got["terms_size"]),
                         ("https://github.com/LeiaInc/LeiaSR-Runtime/releases/download/v1.39.1-rc2-QA/LeiaSR-Runtime-EULA.txt",
                          "51" * 32, 8524))
        self.assertTrue(all("sharepoint" not in u for u in seen["download"] + seen["terms"]))

    def _pick(self, *rels):
        src = gen_catalog.V2_ITEMS["leia_plugin"]["external"][0]["asset_source"]
        rel = gen_catalog.pick_release(list(rels), src)
        return rel and rel["tag_name"]

    def test_leiasr_release_selection_rules(self):
        r = self._sr_rel
        # A final outranks its own prerelease, whatever the listing order or dates.
        self.assertEqual(self._pick(r("v1.39.1-rc2-QA"), r("v1.39.1", prerelease=False)), "v1.39.1")
        self.assertEqual(self._pick(r("v1.39.1", prerelease=False), r("v1.39.1-rc2-QA")), "v1.39.1")
        # Once a final exists, a later prerelease waits for its own final.
        self.assertEqual(self._pick(r("v1.39.1", prerelease=False), r("v1.40.0-rc1-QA")), "v1.39.1")
        self.assertEqual(self._pick(r("v1.39.1", prerelease=False), r("v1.39.2-rc1-QA")), "v1.39.1")
        # Final = bare tag AND prerelease flag false. A bare tag still flagged prerelease is a
        # prerelease: it waits behind an existing final, and is used only when none exists.
        self.assertEqual(self._pick(r("v1.39.1", prerelease=False), r("v1.40.0", prerelease=True)), "v1.39.1")
        self.assertEqual(self._pick(r("v1.40.0", prerelease=True), r("v1.39.1", prerelease=False)), "v1.39.1")
        self.assertEqual(self._pick(r("v1.40.0", prerelease=True), r("v1.39.1-rc2-QA")), "v1.40.0")
        # A suffixed tag stays a prerelease even when the flag says otherwise.
        self.assertEqual(self._pick(r("v1.39.1", prerelease=False), r("v1.40.0-rc1-QA", prerelease=False)), "v1.39.1")
        self.assertEqual(self._pick(r("v1.40.0-rc1-QA", prerelease=False), r("v1.39.1", prerelease=False)), "v1.39.1")
        # A missing flag is not taken as final.
        noflag = r("v1.40.0")
        del noflag["prerelease"]
        self.assertEqual(self._pick(r("v1.39.1", prerelease=False), noflag), "v1.39.1")
        # No final at all: the highest prerelease, by version not date or order.
        self.assertEqual(self._pick(r("v1.39.1-rc2-QA")), "v1.39.1-rc2-QA")
        self.assertEqual(self._pick(r("v1.39.1-rc10-QA"), r("v1.39.1-rc2-QA"), r("v1.39.0-rc9-QA")), "v1.39.1-rc10-QA")
        self.assertEqual(self._pick(r("v1.9.0", prerelease=False), r("v1.10.0", prerelease=False)), "v1.10.0")
        # Drafts never; the probe line never; a release without its licence never.
        self.assertEqual(self._pick(r("v1.40.0", draft=True, prerelease=False), r("v1.39.1-rc2-QA")), "v1.39.1-rc2-QA")
        self.assertEqual(self._pick(r("v1.40.0", prerelease=False, eula=False), r("v1.39.1-rc2-QA")), "v1.39.1-rc2-QA")
        self.assertEqual(self._pick(r("v1.40.0", prerelease=False, installer=False), r("v1.39.1-rc2-QA")), "v1.39.1-rc2-QA")
        probe = {"tag_name": "probe-v9.0.0", "draft": False, "assets": r("v9.0.0")["assets"]}
        self.assertEqual(self._pick(probe, r("v1.39.1-rc2-QA")), "v1.39.1-rc2-QA")
        self.assertIsNone(self._pick(probe, r("v1.40.0", draft=True), r("v1.39.1", eula=False)))
        self.assertIsNone(self._pick())
        k = gen_catalog.release_version_key
        self.assertLess(k("v1.39.1-rc2-QA"), k("v1.39.1"))
        self.assertLess(k("v1.39.1"), k("v1.40.0-rc1-QA"))
        self.assertIsNone(k("probe-v1.0.0"))

    def test_leiasr_offered_version_never_downgrades_a_present_copy(self):
        # The catalog lists 1.39.1 for the rc2 build (schema 2 versions are X.Y.Z; dxr-get also
        # compares A.B.C only). Whether a copy is present is decided by the detect rules alone,
        # with a 1.34.8 floor, and the `replace` rule stays off: a machine with 1.40.0 (or any
        # LeiaSR) is never offered this build, and a machine with none installs it.
        got, _ = self._resolve_leiasr(self._live_like_listing())
        cat = gen_catalog.build_catalog_v2(v1_fixture(), external_assets={"LeiaSR Runtime": got})
        self.assertEqual(gen_catalog.validate_v2(cat, set()), [])
        ext = next(r for r in next(i for i in cat["items"] if i["id"] == "leia-sr")["requires"]
                   if r["kind"] == "external")
        self.assertEqual(ext["asset"]["windows-x64"]["version"], "1.39.1")
        self.assertEqual(ext["asset"]["windows-x64"]["installed"]["path"], got["registry_version"])
        self.assertNotIn("replace", ext)
        self.assertEqual([(d["kind"], d.get("min")) for d in ext["detect"]],
                         [("registry_sz_min", "1.34.8"), ("registry_sz_min", "1.34.8"), ("service_exists", None)])
        self.assertEqual((ext["terms_sha256"], ext["terms_size"]), ("51" * 32, 8524))

    def test_leiasr_refusals_declare_only(self):
        # Nothing eligible (drafts, probe, no licence): declared only, no download at all.
        got, seen = self._resolve_leiasr([self._sr_rel("v1.40.0", draft=True),
                                          self._sr_rel("v1.39.1-rc2-QA", eula=False)])
        self.assertIsNone(got)
        self.assertEqual(seen["download"], [])
        # Wrong signer, or bytes that do not match the release: declared only.
        got, _ = self._resolve_leiasr(self._live_like_listing(), signer="Someone Else")
        self.assertIsNone(got)
        got, _ = self._resolve_leiasr(self._live_like_listing(), installer=(5, "cd" * 32))
        self.assertIsNone(got)
        got, _ = self._resolve_leiasr(self._live_like_listing(), installer=(6, "ab" * 32))
        self.assertIsNone(got)

    def test_leiasr_upgrade_rule_is_switched_off(self):
        ext = gen_catalog.V2_ITEMS["leia_plugin"]["external"][0]
        self.assertIsNone(ext["replace_from_asset"])  # off until Leia's ST-6025 build is listed
        win = {"version": "1.39.0", "file": "LeiaSR-Runtime-1.39.0-win64.exe", "size": 5, "sha256": "ab" * 32,
               "signer": "Leia, Inc.", "urls": ["https://x/y"], "args": ["/S"],
               "registry_version": "HKLM\\SOFTWARE\\LeiaInc\\LeiaSR\\Install\\InstalledVersion",
               "terms_url": "https://x/eula", "terms_sha256": "ef" * 32, "terms_size": 6575}

        def emitted(gate, version="1.39.0"):
            items = copy.deepcopy(gen_catalog.V2_ITEMS)
            items["leia_plugin"]["external"][0]["replace_from_asset"] = gate
            with mock.patch.object(gen_catalog, "V2_ITEMS", items):
                doc = gen_catalog.build_catalog_v2(v1_fixture(),
                                                   external_assets={"LeiaSR Runtime": dict(win, version=version)})
            self.assertEqual(gen_catalog.validate_v2(doc, set()), [])
            sr = next(i for i in doc["items"] if i["id"] == "leia-sr")
            ext = next(r for r in sr["requires"] if r.get("kind") == "external")
            self.assertNotIn("replace_from_asset", ext)  # generator-only
            return ext.get("replace")
        self.assertIsNone(emitted(None))
        self.assertIsNone(emitted("1.39.1"))           # the listed asset predates the gate
        rep = emitted("1.39.1", version="1.39.1")      # the fixed build is listed: on
        self.assertEqual(rep["when"][0][0]["below"], "1.39.1")  # "@asset" filled in
        self.assertTrue(rep["notice"])
        self.assertEqual(len(rep["version_from"]), 2)

    def test_leia_conversion_declares_neurd_and_installs_nothing_for_it(self):
        item = self.items["leia-conversion"]
        self.assertEqual(item["aliases"], ["leia_conversion"])
        self.assertEqual(item["requires"][0], {"kind": "runtime", "version": ">=2.41.0"})
        ext = item["requires"][1]
        self.assertEqual((ext["kind"], ext["min_version"]), ("external", "0.4.6"))
        self.assertNotIn("asset", ext)       # no resolved public build in this run: declared and detected only
        self.assertNotIn("asset_source", ext)  # generator-only: never in the published document
        self.assertNotIn("info_url", ext)    # no page named for the user: the asset installs it
        # The Windows floor and the Windows registry leg: all schema 2 can say today.
        self.assertEqual(sorted(ext), ["detect", "kind", "min_version", "name"])
        self.assertEqual(len(ext["detect"]), 1)
        rule = ext["detect"][0]
        self.assertEqual((rule["kind"], rule["key"], rule["value"], rule["min"]),
                         ("registry_sz_min", "HKLM\\SOFTWARE\\LeiaInc\\NeurD", "Version", "0.4.6"))
        self.assertIn("environment variable", rule["note"])  # what the rule cannot see is said, not guessed around
        self.assertNotIn("neurd", rule["note"].lower())  # the note is shown to the user: plain words only
        self.assertNotIn("confidence", rule)
        self.assertEqual(gen_catalog.validate_rule(rule), (rule, []))
        self.assertNotIn("runtime", item)    # a floor, not a range

    def test_ultraleap_is_pinned_to_one_runtime(self):
        item = self.items["ultraleap"]
        self.assertEqual((item["class"], item["registered_id"]), ("input_provider", "ultraleap"))
        self.assertEqual(item["runtime"], {"min": "2.69.3", "max": "2.69.3"})
        self.assertEqual(item["requires"][0], {"kind": "runtime", "version": ">=2.69.3"})
        self.assertEqual(item["requires"][1]["kind"], "external")
        self.assertEqual(item["assets"]["windows-x64"]["file"], "DisplayXRUltraleapSetup-0.1.0.7.exe")

    def test_ultraleap_lists_its_verified_runtime_range(self):
        comp = next(c for c in gen_catalog.V2_ONLY_COMPONENTS if c["name"] == "ultraleap")
        cmake = 'set(DXR_RUNTIME_GIT_TAG "v2.73.0")\n'
        def cat(ver, lo="2.70.13", hi="2.73.1", build="2.73.0"):
            return json.dumps({"recommended": ver, "windows": {"version": ver},
                               "runtime_range": {"build": build, "min": lo, "verified_max": hi}})
        saved = {n: getattr(gen_catalog, n) for n in ("repo_file", "windows_block", "warn", "info")}
        try:
            gen_catalog.warn = gen_catalog.info = lambda msg: None
            gen_catalog.windows_block = lambda comp, version, verifier, d, reg=None: None
            run = lambda: gen_catalog.build_extra_components({"ultraleap": "v0.2.1"}, lambda p: None, ".")["ultraleap"]
            files = {"HEAD": cat("0.2.1"), "v0.2.1": cat("0.2.1", hi="2.73.0")}
            gen_catalog.repo_file = lambda repo, path, ref: cmake if path == "CMakeLists.txt" else files.get(ref)
            # Default branch wins: a raised verified_max lists with no new provider release.
            e = run()
            self.assertEqual(e["runtime_range"], {"min": "2.70.13", "max": "2.73.1"})
            self.assertEqual(e["requires"], {"runtime": ">=2.70.13"})
            # Main already describes the next release: the tag's file is used.
            files["HEAD"] = cat("0.2.2", hi="2.74.0")
            self.assertEqual(run()["runtime_range"], {"min": "2.70.13", "max": "2.73.0"})
            # A range not built at the release's pin is ignored: exact pin, as before.
            files.update({"HEAD": cat("0.2.1", build="2.72.0", lo="2.72.0"), "v0.2.1": None})
            e = run()
            self.assertNotIn("runtime_range", e)
            self.assertEqual(e["requires"], {"runtime": ">=2.73.0"})
            # No file anywhere: exact pin.
            files.update({"HEAD": None})
            self.assertNotIn("runtime_range", run())
        finally:
            for n, f in saved.items():
                setattr(gen_catalog, n, f)

    def test_ultraleap_item_carries_the_verified_range(self):
        extra = extra_fixture()
        extra["ultraleap"]["runtime_range"] = {"min": "2.69.0", "max": "2.70.1"}
        extra["ultraleap"]["requires"] = {"runtime": ">=2.69.0"}
        v2 = gen_catalog.build_catalog_v2(v1_fixture(), extra=extra)
        self.assertEqual(gen_catalog.validate_v2(v2), [])
        item = next(i for i in v2["items"] if i["id"] == "ultraleap")
        self.assertEqual(item["runtime"], {"min": "2.69.0", "max": "2.70.1"})
        self.assertEqual(item["requires"][0], {"kind": "runtime", "version": ">=2.69.0"})

    def vendor_problems(self, edit):
        """validate_v2 of the generated catalog after `edit(ultraleap's external requirement, the document)`."""
        v2 = json.loads(json.dumps(self.v2))
        item = next(i for i in v2["items"] if i["id"] == "ultraleap")
        edit(item["requires"][1], v2)
        return gen_catalog.validate_v2(v2)

    def test_ultraleap_names_its_vendors_installer(self):
        req = self.items["ultraleap"]["requires"][1]
        self.assertNotIn("asset", req)  # nothing dxr-get installs silently, on any client
        self.assertNotIn("terms_url", req)
        self.assertTrue(req["info_url"].startswith("https://www.ultraleap.com/"))  # what an older client shows
        win = req["vendor_setup"]["windows-x64"]
        self.assertEqual((win["version"], win["size"]), ("6.2.0", 629594088))
        self.assertEqual(win["sha256"], "e219438dc5031af3dc75e115f277c4e6e33475bad21fee1e90a278e77f5fadf1")
        self.assertIn("online", req["vendor_setup"]["after"])
        self.assertEqual(req["vendor_setup"]["after"], "Connect the camera once while this PC is online.")
        self.assertEqual(gen_catalog.validate_v2(self.v2), [])
        # It is the only one.
        others = [r for i in self.v2["items"] for r in i.get("requires", []) if "vendor_setup" in r]
        self.assertEqual(len(others), 1)

    def test_a_vendor_installer_outside_its_rule_is_refused(self):
        win = lambda r: r["vendor_setup"]["windows-x64"]
        bad = {
            "another bucket on the same host": lambda r, d: win(r).update(
                url=win(r)["url"].replace("downloads.ultraleap.com", "evil")),
            "another version's file": lambda r, d: win(r).update(version="6.3.0"),
            "http": lambda r, d: win(r).update(url=win(r)["url"].replace("https", "http")),
            "no hash": lambda r, d: win(r).pop("sha256"),
            "no size": lambda r, d: win(r).pop("size"),
            "unknown id": lambda r, d: r["vendor_setup"].update(id="other"),
            "another prerequisite": lambda r, d: r.update(name="Something else"),
            "arguments": lambda r, d: r["vendor_setup"].update(args=["/VERYSILENT"]),
            "text of several lines": lambda r, d: r["vendor_setup"].update(after="a\nb"),
            "an asset beside it": lambda r, d: r.update(asset={}),
            "another item": lambda r, d: d["items"][0].setdefault("requires", []).append(json.loads(json.dumps(r))),
        }
        for what, edit in bad.items():
            with self.subTest(what):
                self.assertTrue([p for p in self.vendor_problems(edit) if "vendor_setup" in p])

    def test_vendor_installer_rules_equal_the_compiled_ones(self):
        src = open(os.path.join(os.path.dirname(gen_catalog.__file__), "..", "src", "xrt", "targets", "get",
                                "get_vendor_setup.c"), encoding="utf-8").read()
        table = src[src.index("k_rules[] = {"):src.index("//! No vendor installer is larger")]
        field = lambda n: re.findall(r'\.%s = "([^"]*)"' % n, table)
        compiled = {i: (item, name, d + "{v}/" + p + "{v}" + s) for i, item, name, d, p, s in zip(
            field("id"), field("item_id"), field("prereq_name"), field("url_dir"), field("file_prefix"),
            field("file_suffix"))}
        self.assertEqual(compiled, gen_catalog.VENDOR_SETUP_RULES)

    def test_open_tracking_is_one_item_with_two_roles_and_a_floor(self):
        item = self.items["open-tracking"]
        self.assertEqual((item["class"], item["registered_id"]), ("tracking_provider", "open-tracking"))
        self.assertEqual(item["also_provides"], [{"class": "input_provider", "registered_id": "open-tracking-hands"}])
        self.assertEqual(item["aliases"], ["tracking_open"])  # the versions.json field: `/COMPONENTS=tracking_open`
        self.assertNotIn("recommended", item)                 # it opens a camera: the user picks it
        self.assertNotIn("detect", item)
        self.assertNotIn("runtime", item)                     # a floor, never a predicted maximum
        self.assertEqual(item["requires"], [{"kind": "runtime", "version": ">=2.58.0"}])
        asset = item["assets"]["windows-x64"]
        self.assertEqual(asset["file"], "DisplayXROpenTrackingSetup-0.2.0.exe")
        self.assertEqual(asset["installer"]["args"], ["/S"])
        self.assertEqual(asset["installed"], {"kind": "registry_sz",
                                              "path": "HKLM\\Software\\DisplayXR\\Plugins\\OpenTracking\\Version"})
        self.assertNotIn("uninstall", asset)  # not read from a release yet; not guessed

    def test_open_tracking_floor_is_read_from_its_cmake_and_optional(self):
        comp = next(c for c in gen_catalog.V2_ONLY_COMPONENTS if c["name"] == "tracking_open")
        self.assertNotIn("runtime_exact", comp)
        self.assertFalse(comp.get("floor_required"))
        saved = {n: getattr(gen_catalog, n) for n in ("repo_file", "windows_block", "warn", "info")}
        try:
            gen_catalog.warn = gen_catalog.info = lambda msg: None
            gen_catalog.windows_block = lambda comp, version, verifier, d, reg=None: None
            gen_catalog.repo_file = lambda repo, path, ref: 'set(DXR_TRACKING_MIN_RUNTIME_VERSION "2.58.0")\n'
            self.assertEqual(gen_catalog.build_extra_components({"tracking_open": "v0.2.0"}, lambda p: None, "."),
                             {"tracking_open": {"recommended": "0.2.0", "requires": {"runtime": ">=2.58.0"}}})
            # No such variable at the tag: listed, with no floor (warned, never guessed).
            gen_catalog.repo_file = lambda repo, path, ref: 'set(DXR_RUNTIME_GIT_TAG "v2.53.0-17-ge5d7ffa57")\n'
            self.assertEqual(gen_catalog.build_extra_components({"tracking_open": "v0.2.0"}, lambda p: None, "."),
                             {"tracking_open": {"recommended": "0.2.0"}})
        finally:
            for n, f in saved.items():
                setattr(gen_catalog, n, f)

    def test_shell_is_a_workspace_controller_the_user_picks(self):
        item = self.items["displayxr-shell"]
        self.assertEqual((item["class"], item["registered_id"]), ("workspace_controller", "shell"))
        self.assertEqual(item["aliases"], ["shell"])  # the versions.json pin: `/COMPONENTS=shell`
        self.assertNotIn("recommended", item)         # listed unticked; never installed by `--default`
        self.assertNotIn("detect", item)              # and no hardware evidence installs it
        self.assertNotIn("abi", item)                 # a process contract over IPC: no class ABI
        self.assertNotIn("license", item)             # no licence class fits it yet; not guessed
        self.assertEqual(item["requires"], [{"kind": "runtime", "version": ">=2.36.0"}])
        asset = item["assets"]["windows-x64"]
        row = "HKLM\\Software\\DisplayXR\\WorkspaceControllers\\shell\\"
        # An existing install is recognised by its registration row.
        self.assertEqual(asset["installed"], {"kind": "registry_sz", "path": row + "Version"})
        self.assertEqual(asset["uninstall"],
                         {"kind": "registry_command", "path": row + "UninstallString", "args": ["/S"]})
        # No launch-shortcut argument: an unattended install never resets the user's choice.
        self.assertEqual(asset["installer"]["args"], ["/S"])

    def test_shell_floor_comes_from_its_installer_and_is_required(self):
        comp = next(c for c in gen_catalog.V2_ONLY_COMPONENTS if c["name"] == "shell")
        self.assertEqual(comp["floor"], {"consumer_floor": "displayxr-shell-pvt"})
        saved = {n: getattr(gen_catalog, n) for n in ("repo_file", "windows_block", "warn", "info")}
        asked = []
        nsi = '; makensis -DMIN_RUNTIME_VERSION=0.0.0\n!ifndef MIN_RUNTIME_VERSION\n\t!define MIN_RUNTIME_VERSION "2.36.0"\n!endif\n'
        try:
            gen_catalog.warn = gen_catalog.info = lambda msg: None
            gen_catalog.windows_block = lambda comp, version, verifier, d, reg=None: None
            gen_catalog.repo_file = lambda repo, path, ref: asked.append((repo, path, ref)) or nsi
            out = gen_catalog.build_extra_components({"shell": "v2.4.2"}, lambda p: None, ".")
            self.assertEqual(out, {"shell": {"recommended": "2.4.2", "requires": {"runtime": ">=2.36.0"}}})
            # Read from the source repo's installer at the released tag (downstream-pins.json).
            self.assertEqual(asked, [("displayxr-shell-pvt", "installer/DisplayXRShellInstaller.nsi", "v2.4.2")])
            # Unreadable (a token without access to the private repo): not listed at
            # all, because its installer refuses a runtime below the floor.
            gen_catalog.repo_file = lambda repo, path, ref: None
            self.assertEqual(gen_catalog.build_extra_components({"shell": "v2.4.2"}, lambda p: None, "."), {})
        finally:
            for n, f in saved.items():
                setattr(gen_catalog, n, f)

    def test_metadata_is_not_aliased_into_the_document(self):
        self.items["leia-conversion"]["requires"][1]["detect"][0]["min"] = "9.9.9"
        again = gen_catalog.build_catalog_v2(v1_fixture(), extra=extra_fixture())
        self.assertEqual(again["items"][4]["requires"][1]["detect"][0]["min"], "0.4.6")

    def test_runtime_range_rules(self):
        bad = gen_catalog.build_catalog_v2(v1_fixture(), extra=extra_fixture())
        bad["items"][5]["runtime"] = {"min": "2.70.0", "max": "2.69.3"}
        problems = gen_catalog.validate_v2(bad)
        self.assertTrue(any("above runtime.max" in p for p in problems), problems)
        self.assertTrue(any("disagrees with requires" in p for p in problems), problems)

    def test_extra_is_keyword_only(self):
        # The second positional slot is `manifests` (#2740).
        with self.assertRaises(TypeError):
            gen_catalog.build_catalog_v2(v1_fixture(), None, extra_fixture())
        self.assertEqual(len(gen_catalog.build_catalog_v2(v1_fixture())["items"]), 3)

    def test_prerequisite_detect_rules_pass_the_rule_validator(self):
        # Every rule this table writes must survive validate_rule unchanged, and
        # none claims a confidence (that is for hardware evidence).
        n = 0
        for meta in gen_catalog.V2_ITEMS.values():
            for ext in meta.get("external", []):
                for rule in ext["detect"]:
                    clean, problems = gen_catalog.validate_rule(rule)
                    self.assertEqual((clean, problems), (rule, []), rule)
                    self.assertNotIn("confidence", rule)
                    n += 1
        self.assertEqual(n, 5)  # NeurD 1, Ultraleap 1, LeiaSR 3

    def test_asset_with_a_build_number_picks_the_highest_build(self):
        comp = next(c for c in gen_catalog.V2_ONLY_COMPONENTS if c["name"] == "ultraleap")
        assets = [{"name": n} for n in ("DisplayXRUltraleapSetup-0.1.0.3.exe", "DisplayXRUltraleapSetup-0.1.0.12.exe",
                                         "DisplayXRUltraleapSetup-0.1.00.99.exe", "DisplayXRUltraleapSetup-0.1.0.exe",
                                         "displayxr-ultraleap-0.1.0-linux-x86_64.tar.gz")]
        self.assertEqual(gen_catalog.pick_asset(comp, "0.1.0", assets)["name"], "DisplayXRUltraleapSetup-0.1.0.12.exe")
        self.assertIsNone(gen_catalog.pick_asset(comp, "0.2.0", assets))
        runtime = gen_catalog.COMPONENTS[0]
        self.assertEqual(gen_catalog.pick_asset(runtime, "2.69.2", [{"name": "DisplayXRSetup-2.69.2.exe"}])["name"],
                         "DisplayXRSetup-2.69.2.exe")

    def test_unsigned_release_is_listed_without_an_asset_and_still_validates(self):
        # ADR-064: every installable asset is signed. A provider whose release is not
        # signed yet (no `windows` block from the generator) is listed with nothing to
        # fetch; it becomes installable when a signed asset replaces the unsigned one.
        extra = extra_fixture()
        del extra["leia_conversion"]["windows"]
        del extra["ultraleap"]["windows"]
        v2 = gen_catalog.build_catalog_v2(v1_fixture(), extra=extra)
        items = {i["id"]: i for i in v2["items"]}
        self.assertNotIn("assets", items["leia-conversion"])
        self.assertNotIn("assets", items["ultraleap"])
        self.assertEqual(items["leia-conversion"]["aliases"], ["leia_conversion"])  # `dxr-get install leia_conversion`
        self.assertEqual(gen_catalog.validate_v2(v2), [])
        # And the validator refuses an installable asset that lost its signature.
        signed = gen_catalog.build_catalog_v2(v1_fixture(), extra=extra_fixture())
        del signed["items"][4]["assets"]["windows-x64"]["signature"]
        self.assertTrue(any("needs a signature" in p for p in gen_catalog.validate_v2(signed)))

    def test_unpinned_component_is_not_listed_and_does_not_touch_the_network(self):
        saved = gen_catalog.api_json
        gen_catalog.api_json = lambda path: self.fail("network access for an unpinned component: " + path)
        try:
            self.assertEqual(gen_catalog.build_extra_components({"runtime": "v2.69.2"}, lambda p: None, "."), {})
        finally:
            gen_catalog.api_json = saved


class Schema2Validation(unittest.TestCase):
    def setUp(self):
        self.v2 = gen_catalog.build_catalog_v2(v1_fixture())

    def problems(self) -> str:
        return "\n".join(gen_catalog.validate_v2(self.v2))

    def test_signer_must_be_delegated_to_the_publisher(self):
        self.v2["items"][0]["assets"]["windows-x64"]["signature"]["signer"] = "Somebody Else LLC"
        self.assertIn("is not one of the publisher's windows-x64 signers", self.problems())

    def test_signer_delegation_is_per_platform(self):
        pub = self.v2["publishers"]["displayxr"]
        pub["signers"] = {"linux-x86_64": pub["signers"]["windows-x64"]}
        self.assertIn("is not one of the publisher's windows-x64 signers", self.problems())

    def test_unknown_publisher(self):
        self.v2["items"][0]["publisher"] = "nobody"
        self.assertIn("publisher 'nobody' is not in publishers", self.problems())

    def test_plain_http_url(self):
        self.v2["items"][0]["assets"]["windows-x64"]["urls"] = ["http://example.invalid/a.exe"]
        self.assertIn("https", self.problems())

    def test_bad_hash_and_size(self):
        asset = self.v2["items"][0]["assets"]["windows-x64"]
        asset["sha256"] = "ABC"
        asset["size"] = 0
        text = self.problems()
        self.assertIn("sha256", text)
        self.assertIn("size", text)

    def test_duplicate_id_or_alias(self):
        self.v2["items"][2]["aliases"] = ["leia_plugin"]
        self.assertIn("used twice", self.problems())

    def test_loadable_class_needs_registered_id(self):
        del self.v2["items"][1]["registered_id"]
        self.assertIn("needs registered_id", self.problems())

    def test_unknown_class_and_requires_kind(self):
        self.v2["items"][0]["class"] = "game_profile"
        self.v2["items"][1]["requires"] = [{"kind": "magic"}, {"kind": "runtime", "version": "2.0"}]
        text = self.problems()
        self.assertIn("unknown class 'game_profile'", text)
        self.assertIn("requires kind 'magic'", text)
        self.assertIn("is not >=X.Y.Z", text)

    def test_also_provides_rules(self):
        ok = [{"class": "input_provider", "registered_id": "leia-sr-hands"}]
        self.v2["items"][1]["also_provides"] = ok
        self.assertEqual(gen_catalog.validate_v2(self.v2), [])
        for bad, want in (
                ([], "non-empty array"),
                ([{"class": "app", "registered_id": "x"}], "is not a registered class"),
                ([{"class": "input_provider", "registered_id": "Bad_Id"}], "registered_id is not"),
                ([{"class": "input_provider"}], "exactly {class, registered_id}"),
                ([{"class": "display_processor", "registered_id": "leia-sr"}], "listed twice"),
                (ok + ok, "listed twice")):
            with self.subTest(bad=bad):
                self.v2["items"][1]["also_provides"] = bad
                self.assertIn(want, self.problems())

    def test_replace_rule(self):
        # An external requirement's `replace` (component-catalog.md § Requires).
        key = "HKLM\\SOFTWARE\\V\\R"
        asset = {"windows-x64": {"installed": {"kind": "registry_sz", "path": key + "\\Version"}}}
        good = {"when": [[{"kind": "registry_sz_equals", "key": key, "value": "Edition", "equals": "internal"}],
                         [{"kind": "registry_value_absent", "key": key, "value": "Edition"},
                          {"kind": "file_absent_in_registry_dir", "key": key, "value": "", "file": "x.dll"},
                          {"kind": "registry_sz_lacks", "key": key, "value": "Version", "substring": "-x"}]]}

        def problems(replace, a=asset):
            req = {"kind": "external", "name": "v", "replace": replace}
            if a is not None:
                req["asset"] = a
            return "\n".join(gen_catalog._replace_problems("item", req))

        self.assertEqual(problems(good), "")
        for bad, want in (
                (good, "needs an `asset`"),
                ({"when": [], "extra": 1}, "optionally `notice`"),
                ({"when": []}, "non-empty array of groups"),
                ({"when": [[]]}, "an empty one would hold everywhere"),
                ({"when": [[{"kind": "registry_sz_min", "key": key, "value": "V", "min": "1"}]]},
                 "unknown condition kind"),
                ({"when": [[{"kind": "registry_value_absent", "key": key, "value": "E", "note": "x"}]]},
                 "takes exactly"),
                ({"when": [[{"kind": "registry_value_absent", "key": "HKCU\\X", "value": "E"}]]}, "HKLM"),
                ({"when": [[{"kind": "registry_sz_equals", "key": key, "value": "", "equals": "x"}]]},
                 "non-empty string"),
                ({"when": [[{"kind": "registry_sz_equals", "key": key, "value": "E", "equals": ""}]]},
                 "equals must be"),
                ({"when": [[{"kind": "registry_sz_lacks", "key": key, "value": "Version", "substring": ""}]]},
                 "substring must be"),
                ({"when": [[{"kind": "registry_sz_lacks", "key": key, "value": "Version"}]]},
                 "takes exactly"),
                ({"when": [[{"kind": "registry_sz_lacks", "key": key, "value": "", "substring": "-x"}]]},
                 "non-empty string"),
                ({"when": [[{"kind": "file_absent_in_registry_dir", "key": key, "value": "", "file": "..\\x"}]]},
                 "plain file name"),
                ({"when": [[{"kind": "registry_sz_below", "key": key, "value": "V", "below": "1.2"}]]},
                 "A.B.C version"),
                ({"when": [[{"kind": "registry_sz_below", "key": key, "value": "V", "below": "@asset"}]]},
                 "A.B.C version"),
                ({"when": [[{"kind": "registry_sz_below", "key": key, "value": "V", "below": "1.2.3"}]],
                  "notice": ""}, "notice must be"),
                ({"when": [[{"kind": "registry_sz_below", "key": key, "value": "V", "below": "1.2.3"}]],
                  "version_from": ["HKCU\\X"]}, "version_from must be")):
            with self.subTest(bad=bad):
                self.assertIn(want, problems(bad, None if want == "needs an `asset`" else asset))
        no_path = {"windows-x64": {"installed": {}}}
        self.assertIn("installed.path", problems(good, no_path))
        # version_from replaces installed.path as the guard's source.
        below = {"when": [[{"kind": "registry_sz_below", "key": key, "value": "V", "below": "1.2.3"}]],
                 "notice": "n", "version_from": [key + "\\V"]}
        self.assertEqual(problems(below, no_path), "")
        # Wired into validate_v2.
        self.v2["items"][1]["requires"].append({"kind": "external", "name": "v", "replace": {"when": [[]]}})
        self.assertIn("an empty one would hold everywhere", self.problems())

    def test_replace_conditions_are_not_detect_rules(self):
        # Schema 1 and detect arrays are untouched: a vendor manifest cannot carry them.
        for kind in gen_catalog.REPLACE_KEYS:
            self.assertNotIn(kind, gen_catalog.RULE_KINDS)
            self.assertIsNone(gen_catalog.validate_rule({"kind": kind, "key": "HKLM\\X", "value": "v"})[0])

    def test_external_requirement_is_allowed(self):
        self.v2["items"][1]["requires"].append({"kind": "external", "name": "vendor-service"})
        self.assertEqual(gen_catalog.validate_v2(self.v2), [])

    def test_installable_asset_must_be_signed(self):
        del self.v2["items"][0]["assets"]["windows-x64"]["signature"]
        self.assertIn("an installable asset needs a signature", self.problems())

    def test_listing_only_asset_needs_no_signature(self):
        self.v2["items"][2]["assets"] = {"android-arm64": {"listing": {"url": "https://example.invalid/app"}}}
        self.assertEqual(gen_catalog.validate_v2(self.v2), [])
        self.v2["items"][2]["assets"]["android-arm64"]["listing"]["url"] = "http://example.invalid/app"
        self.assertIn("listing.url must be an https URL", self.problems())


# --------------------------------------------------------------------------- §5.6.6 model builder

def builder_item(**over) -> dict:
    """The model builder as build_catalog_v2 lists it, with an asset."""
    item = {
        "id": "open-conversion-model-builder",
        "class": "model_builder",
        "registered_id": "open-model-builder",
        "name": "DXR Model Builder",
        "publisher": "displayxr",
        "version": "1.0.0",
        "license": {"class": "open", "spdx": "BSL-1.0"},
        "assets": {"windows-x64": gen_catalog.v2_asset(win(
            "DisplayXRModelBuilderSetup-1.0.0.exe", "1.0.0", SHA_C, ["/S"],
            "HKLM\\Software\\DisplayXR\\ModelBuilders\\open-model-builder\\Version"))},
    }
    item.update(over)
    return item


class ModelBuilderItem(unittest.TestCase):
    def setUp(self):
        self.v2 = gen_catalog.build_catalog_v2(v1_fixture())
        self.v2["items"].append(builder_item())

    def problems(self, forbidden=None) -> str:
        return "\n".join(gen_catalog.validate_v2(self.v2, forbidden))

    def test_builder_item_is_valid(self):
        self.assertEqual(gen_catalog.validate_v2(self.v2), [])

    def test_class_needs_registered_id(self):
        del self.v2["items"][-1]["registered_id"]
        self.assertIn("class model_builder needs registered_id", self.problems())

    def test_research_forbids_recommended_and_detect(self):
        self.v2["items"][-1]["research"] = True
        self.v2["items"][-1]["recommended"] = True
        self.v2["items"][-1]["detect"] = [{"kind": "edid", "man": 1, "prod": 2, "confidence": "high"}]
        text = self.problems()
        self.assertIn("a research item must not be recommended", text)
        self.assertIn("a research item must not carry detect rules", text)

    def test_model_builder_is_not_a_research_item_and_never_a_default(self):
        # David, 2026-12-12: the badge is on the research-only models, not on the builder.
        # The builder stays out of every default set by the ordinary rules instead.
        self.assertNotIn("research", self.v2["items"][-1])
        self.assertEqual(gen_catalog.validate_v2(self.v2), [])
        self.v2["items"][-1]["recommended"] = True
        self.assertIn("a model_builder item must not be recommended", self.problems())
        del self.v2["items"][-1]["recommended"]
        self.v2["items"][-1]["detect"] = [{"kind": "edid", "man": 1, "prod": 2, "confidence": "high"}]
        self.assertIn("a model_builder item must not carry detect rules", self.problems())
        del self.v2["items"][-1]["detect"]
        self.v2["items"][-1]["research"] = "yes"
        self.assertIn("research must be true or false", self.problems())

    def test_research_is_allowed_on_other_classes_too(self):
        self.v2["items"][2]["research"] = True
        self.assertEqual(gen_catalog.validate_v2(self.v2), [])

    def test_an_asset_that_is_a_pack_file_or_source_is_refused(self):
        with tempfile.TemporaryDirectory() as tmp:
            pack = Path(tmp) / "dxr-open-sharp.models.json"
            pack.write_text(json.dumps({
                "schema": 2, "pack": "dxr-open-sharp", "models": [{
                    "name": "sharp", "variants": [{"files": [{"sha256": SHA_A.upper(), "size": 1}]}],
                    "local_build": {"sources": [{"role": "checkpoint", "sha256": SHA_C, "size": 2}]},
                }],
            }))
            hashes = gen_catalog.pack_hashes([tmp])
        self.assertEqual(hashes[SHA_A], "dxr-open-sharp/sharp file")
        self.assertEqual(hashes[SHA_C], "dxr-open-sharp/sharp source 'checkpoint'")
        # The builder's own asset hashes to the pack's checkpoint: refused.
        text = self.problems(hashes)
        self.assertIn("open-conversion-model-builder", text)
        self.assertIn("source 'checkpoint'", text)
        # The runtime's asset hashes to a model file: refused too.
        self.assertIn("sharp file", text)
        self.assertEqual(gen_catalog.validate_v2(self.v2, {"d" * 64: "elsewhere"}), [])

    def test_derivation_is_not_research_and_never_recommended(self):
        meta = gen_catalog.V2_ITEMS["model_builder"]
        self.assertNotIn("research", meta)
        self.assertNotIn("recommended", meta)
        v1 = v1_fixture()
        extra = {"model_builder": {"recommended": "1.0.0", "windows": win(
            "DisplayXRModelBuilderSetup-1.0.0.exe", "1.0.0", SHA_C, ["/S"],
            "HKLM\\Software\\DisplayXR\\ModelBuilders\\open-model-builder\\Version")}}
        v2 = gen_catalog.build_catalog_v2(v1, extra=extra)
        item = [i for i in v2["items"] if i["id"] == "open-conversion-model-builder"][0]
        self.assertNotIn("research", item)
        self.assertNotIn("recommended", item)
        self.assertNotIn("detect", item)
        self.assertEqual(item["class"], "model_builder")
        # No badge and no "(research preview)": that belongs to the models it builds.
        self.assertEqual(item["name"], "DXR Model Builder")
        self.assertEqual(item["license"], {"class": "open", "spdx": "BSL-1.0"})
        self.assertEqual(gen_catalog.validate_v2(v2), [])
        self.assertEqual(gen_catalog.RESEARCH_BADGE, "Research preview (non-commercial)")

    def test_release_row_reads_its_own_tag_line(self):
        comp = next(c for c in gen_catalog.V2_ONLY_COMPONENTS if c["name"] == "model_builder")
        self.assertEqual(comp["repo"], "displayxr-conversion-open")
        self.assertEqual(comp["registry_version"],
                         "HKLM\\Software\\DisplayXR\\ModelBuilders\\open-model-builder\\Version")
        self.assertEqual(gen_catalog.pin_version(comp, "model-builder-v1.0.0"), "1.0.0")
        # The provider's own tags, and near misses, are not this component's tags.
        for bad in ("v1.0.0", "1.0.0", "model-builder-1.0.0", "model-builder-v1.0", "", None):
            with self.subTest(pin=bad):
                self.assertIsNone(gen_catalog.pin_version(comp, bad))
        self.assertEqual(gen_catalog.release_tag(comp, "1.0.0"), "model-builder-v1.0.0")
        # Every other component keeps the plain vX.Y.Z shape.
        shell = next(c for c in gen_catalog.V2_ONLY_COMPONENTS if c["name"] == "shell")
        self.assertEqual(gen_catalog.pin_version(shell, "v2.4.2"), "2.4.2")
        self.assertIsNone(gen_catalog.pin_version(shell, "model-builder-v2.4.2"))
        self.assertEqual(gen_catalog.release_tag(shell, "2.4.2"), "v2.4.2")

    def test_generate_asks_for_the_prefixed_release_and_lists_the_builder(self):
        saved = {n: getattr(gen_catalog, n) for n in ("api_json", "download", "hash_file", "warn", "info")}
        asked = []
        asset = {"name": "DisplayXRModelBuilderSetup-1.0.0.exe", "size": 4, "id": 7,
                 "browser_download_url": "https://example.invalid/DisplayXRModelBuilderSetup-1.0.0.exe"}
        try:
            gen_catalog.warn = gen_catalog.info = lambda msg: None
            gen_catalog.api_json = lambda path: asked.append(path) or {"assets": [asset]}
            gen_catalog.download = lambda url, dest: (4, SHA_C)
            with tempfile.TemporaryDirectory() as d:
                out = gen_catalog.build_extra_components({"model_builder": "model-builder-v1.0.0"},
                                                         lambda p: "Leia, Inc.", d)
        finally:
            for n, f in saved.items():
                setattr(gen_catalog, n, f)
        # Asked once for the Windows asset and once more for the Linux one: the same prefixed tag.
        self.assertEqual(set(asked), {"/repos/DisplayXR/displayxr-conversion-open/releases/tags/model-builder-v1.0.0"})
        self.assertEqual(out["model_builder"]["recommended"], "1.0.0")
        self.assertEqual(out["model_builder"]["windows"]["file"], "DisplayXRModelBuilderSetup-1.0.0.exe")
        v2 = gen_catalog.build_catalog_v2(v1_fixture(), extra=out)
        item = [i for i in v2["items"] if i["id"] == "open-conversion-model-builder"][0]
        self.assertNotIn("research", item)
        self.assertNotIn("recommended", item)
        self.assertEqual(item["aliases"], ["model_builder"])
        self.assertEqual(list(item["assets"]), ["windows-x64"])  # no Linux asset is listed yet
        a = item["assets"]["windows-x64"]
        self.assertEqual(a["installed"], {"kind": "registry_sz", "path":
                         "HKLM\\Software\\DisplayXR\\ModelBuilders\\open-model-builder\\Version"})
        self.assertEqual(a["uninstall"]["path"],
                         "HKLM\\Software\\DisplayXR\\ModelBuilders\\open-model-builder\\UninstallString")
        self.assertEqual(gen_catalog.validate_v2(v2), [])


# --------------------------------------------------------------------------- #2737

MANIFEST = {
    "schema": 1,
    "id": "leia-sr",
    "label": "Leia display plug-in (manifest)",
    "registry_version": "HKLM\\Software\\DisplayXR\\Plugins\\LeiaSR\\Version",
    "requires": {"runtime": ">=2.66.8"},
    "detect": [
        {"kind": "edid", "man": 44048, "prod": 16711, "confidence": "high", "note": "DELL_8K32"},
        {"kind": "edid", "man": 19501, "prod_min": 29440, "prod_max": 29447, "confidence": "high"},
        {"kind": "usb", "vid": 11012, "pid": 7, "confidence": "high", "note": "tracking camera"},
        {"kind": "teleport", "confidence": "high"},
    ],
}

LEIA_HEADER = """
static const uint16_t leia_edid_table[][2] = {
    {44048, 16711},   // DELL_8K32
    {44806, 3},       // ACER_GENERIC
};
"""


class DemoAppItems(unittest.TestCase):
    """The six first-party demos are catalog `app` items (schema 2 only), so a front
    end can fetch one on demand instead of embedding it (the meta-installer's
    unticked Avatar, EarthView and Marble)."""

    DEMOS = {
        # versions.json field: (item id, name, ARP key, Demos\<X>, installer floor file)
        "gauss_demo": ("splat-viewer", "DXR Splat Viewer", "DisplayXRGaussianSplat", "GaussianSplat",
                       "installer/DisplayXRGaussianSplatInstaller.nsi"),
        "modelviewer_demo": ("model-viewer", "DXR Model Viewer", "DisplayXRModelViewer", "ModelViewer",
                             "installer/DisplayXRModelViewerInstaller.nsi"),
        "mediaplayer_demo": ("media-player", "DXR Media Player", "DisplayXRMediaPlayer", "MediaPlayer", None),
        "avatar_demo": ("avatar", "DXR Avatar", "DisplayXRAvatar", "Avatar",
                        "installer/DisplayXRAvatarInstaller.nsi"),
        "earthview_demo": ("earthview", "DXR EarthView", "DisplayXREarthView", "EarthView",
                           "installer/windows/DisplayXREarthViewInstaller.nsi"),
        "marble_demo": ("marble", "DXR Marble", "DisplayXRMarble", "Marble",
                        "installer/DisplayXRMarbleInstaller.nsi"),
    }

    def extra(self):
        out = {}
        for i, (name, (_, _, _, folder, _)) in enumerate(self.DEMOS.items()):
            comp = next(c for c in gen_catalog.V2_ONLY_COMPONENTS if c["name"] == name)
            out[name] = {"recommended": "1.0.0", "requires": {"runtime": ">=1.3.0"},
                         "windows": win(comp["asset"].format(v="1.0.0"), "1.0.0", str(i + 1) * 64, ["/S"],
                                        comp["registry_version"])}
        return out

    def setUp(self):
        self.v2 = gen_catalog.build_catalog_v2(v1_fixture(), extra=self.extra())
        self.items = {i["id"]: i for i in self.v2["items"]}

    def test_every_demo_is_an_unrecommended_app_item_that_validates(self):
        self.assertEqual(gen_catalog.validate_v2(self.v2), [])
        for name, (item_id, label, arp, folder, _) in self.DEMOS.items():
            with self.subTest(demo=name):
                item = self.items[item_id]
                self.assertEqual(item["class"], "app")
                self.assertNotIn("registered_id", item)  # an app registers nothing the runtime loads
                self.assertEqual(item["name"], label)    # = its Add/Remove Programs DisplayName
                self.assertEqual(item["aliases"], [name])  # the versions.json field keeps resolving
                self.assertNotIn("recommended", item)    # never pre-ticked, never in `install --default`
                self.assertNotIn("detect", item)
                self.assertNotIn("research", item)
                self.assertTrue(item["summary"].startswith("Demo app: "))
                asset = item["assets"]["windows-x64"]
                self.assertEqual(asset["installer"]["args"], ["/S"])
                self.assertEqual(asset["installed"], {
                    "kind": "registry_sz", "path": f"HKLM\\Software\\DisplayXR\\Demos\\{folder}\\Version"})
                self.assertEqual(asset["uninstall"], {
                    "kind": "registry_command",
                    "path": f"HKLM\\Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\{arp}\\UninstallString",
                    "args": ["/S"]})

    def test_demo_table_rows(self):
        for name, (_, _, _, _, floor_file) in self.DEMOS.items():
            with self.subTest(demo=name):
                comp = next(c for c in gen_catalog.V2_ONLY_COMPONENTS if c["name"] == name)
                self.assertEqual(comp["pin"], name)
                self.assertTrue(comp["repo"].startswith("displayxr-demo-"))
                self.assertNotIn(name, {c["name"] for c in gen_catalog.COMPONENTS})  # schema 1 stays frozen
                if floor_file is None:
                    self.assertNotIn("floor", comp)
                else:
                    self.assertEqual(comp["floor"], {"file": floor_file, "nsis_define": "MIN_RUNTIME_VERSION"})
                self.assertFalse(comp.get("floor_required"))

    def test_floor_is_read_from_the_installers_define(self):
        saved = {n: getattr(gen_catalog, n) for n in ("repo_file", "windows_block", "warn", "info")}
        asked = []
        nsi = ('; makensis /DMIN_RUNTIME_VERSION would not override this\n'
               ';!define MIN_RUNTIME_VERSION "9.9.9"\n'
               '!define MIN_RUNTIME_VERSION "1.9.1"\n')
        try:
            gen_catalog.warn = gen_catalog.info = lambda msg: None
            gen_catalog.windows_block = lambda comp, version, verifier, d, reg=None: None
            gen_catalog.repo_file = lambda repo, path, ref: asked.append((repo, path, ref)) or nsi
            out = gen_catalog.build_extra_components({"avatar_demo": "v0.14.7", "mediaplayer_demo": "v1.24.0"},
                                                     lambda p: None, ".")
            self.assertEqual(out, {"avatar_demo": {"recommended": "0.14.7", "requires": {"runtime": ">=1.9.1"}},
                                   "mediaplayer_demo": {"recommended": "1.24.0"}})
            self.assertEqual(asked, [("displayxr-demo-avatar", "installer/DisplayXRAvatarInstaller.nsi", "v0.14.7")])
            # No such define: listed with no floor (its installer is what enforces it), never guessed.
            gen_catalog.repo_file = lambda repo, path, ref: '!define VERSION "0.14.7"\n'
            self.assertEqual(gen_catalog.build_extra_components({"avatar_demo": "v0.14.7"}, lambda p: None, "."),
                             {"avatar_demo": {"recommended": "0.14.7"}})
        finally:
            for n, f in saved.items():
                setattr(gen_catalog, n, f)


class DxrPlayItem(unittest.TestCase):
    """DXR Play (pin `play`): an app item, wired ahead of its first release."""

    PATCHED = ("api_json", "repo_file", "windows_block", "download", "warn", "info")

    def setUp(self):
        self.comp = next(c for c in gen_catalog.V2_ONLY_COMPONENTS if c["name"] == "play")
        self.messages = {"warn": [], "info": []}
        for name in self.PATCHED:
            self.addCleanup(setattr, gen_catalog, name, getattr(gen_catalog, name))
        gen_catalog.warn = self.messages["warn"].append
        gen_catalog.info = self.messages["info"].append

    def test_item(self):
        extra = {"play": {"recommended": "1.0.0", "requires": {"runtime": ">=2.0.0"},
                          "windows": win(self.comp["asset"].format(v="1.0.0"), "1.0.0", "1" * 64,
                                         self.comp["args"], self.comp["registry_version"])}}
        v2 = gen_catalog.build_catalog_v2(v1_fixture(), extra=extra)
        self.assertEqual(gen_catalog.validate_v2(v2), [])
        item = next(i for i in v2["items"] if i["id"] == "dxr-play")
        self.assertEqual((item["class"], item["name"], item["aliases"]), ("app", "DXR Play", ["play"]))
        self.assertEqual(item["publisher"], gen_catalog.V2_PUBLISHER)
        self.assertEqual(item["requires"], [{"kind": "runtime", "version": ">=2.0.0"}])
        for key in ("recommended", "detect", "research", "registered_id"):
            self.assertNotIn(key, item)  # the user picks it, nothing else does
        asset = item["assets"]["windows-x64"]
        self.assertEqual(asset["file"], "DXRPlaySetup-1.0.0.exe")
        self.assertEqual(asset["installer"]["args"], ["/S"])
        self.assertEqual(asset["installed"],
                         {"kind": "registry_sz", "path": "HKLM\\Software\\DisplayXR\\Play\\Version"})
        # Left out until its uninstaller may be run silently (V2_ITEMS).
        self.assertNotIn("uninstall", asset)

    def test_floor_is_read_from_kit_json_at_the_tag(self):
        gen_catalog.windows_block = lambda comp, version, verifier, d, reg=None: None
        asked = []
        build = lambda: gen_catalog.build_extra_components({"play": "v1.0.0"}, lambda p: None, ".")
        gen_catalog.repo_file = lambda *a: asked.append(a) or '{"version": "1.0.0", "min_runtime": "2.1.3"}'
        self.assertEqual(build(), {"play": {"recommended": "1.0.0", "requires": {"runtime": ">=2.1.3"}}})
        self.assertEqual(asked, [(self.comp["repo"], "win/kit.json", "v1.0.0")])
        # Anything else is no floor, never a guess and never an exception.
        for text in (None, "not json", "[]", "{}", '{"min_runtime": 2}', '{"min_runtime": "2.1"}'):
            gen_catalog.repo_file = lambda *a, text=text: text
            self.assertEqual(build(), {"play": {"recommended": "1.0.0"}}, text)

    def test_no_pin_is_skipped_without_a_warning(self):
        gen_catalog.api_json = gen_catalog.repo_file = lambda *a: self.fail(f"network access: {a}")
        self.assertEqual(gen_catalog.build_extra_components({}, lambda p: None, "."), {})
        self.assertEqual(self.messages["warn"], [])
        self.assertTrue(any(m.startswith("play: no versions.json pin") for m in self.messages["info"]))

    def test_a_missing_repo_never_blocks_the_other_items(self):
        # A pin whose repository or release cannot be read (both are HTTP 404):
        # the other items are published as usual. This one offers nothing to
        # install and is reported by `pending`, so the run is repeated.
        other = "mediaplayer_demo"
        block = win("DisplayXRMediaPlayerSetup-1.2.0.exe", "1.2.0", "2" * 64, ["/S"],
                    "HKLM\\Software\\DisplayXR\\Demos\\MediaPlayer\\Version")
        real = gen_catalog.windows_block
        gen_catalog.windows_block = lambda comp, *a: dict(block) if comp["name"] == other else real(comp, *a)

        def gone(path):
            self.assertIn(f"/{self.comp['repo']}/", path)
            raise gen_catalog.urllib.error.HTTPError(path, 404, "Not Found", None, None)

        gen_catalog.api_json = gone
        gen_catalog.repo_file = lambda *a: None  # what it returns on a 404
        gen_catalog.download = lambda *a: self.fail("nothing to download")
        extra = gen_catalog.build_extra_components({"play": "v1.0.0", other: "v1.2.0"}, lambda p: None, ".")
        v2 = gen_catalog.build_catalog_v2(v1_fixture(), extra=extra)
        self.assertEqual(gen_catalog.validate_v2(v2), [])
        items = {i["id"]: i for i in v2["items"]}
        self.assertEqual(items["media-player"]["assets"]["windows-x64"]["file"], block["file"])
        self.assertNotIn("assets", items["dxr-play"])
        self.assertIn("dxr-play", gen_catalog.pending_items_v2(v2))


class DetectRuleValidation(unittest.TestCase):
    def test_exact_and_range(self):
        r, p = gen_catalog.validate_rule({"kind": "edid", "man": 1, "prod": 2, "confidence": "high"})
        self.assertEqual(r, {"kind": "edid", "man": 1, "prod": 2, "confidence": "high"})
        self.assertEqual(p, [])
        r, _ = gen_catalog.validate_rule({"kind": "usb", "vid": 1, "pid_min": 2, "pid_max": 9,
                                          "confidence": "low"})
        self.assertEqual((r["pid_min"], r["pid_max"]), (2, 9))

    def test_vendor_only_is_never_high(self):
        for rule in ({"kind": "edid", "man": 44048, "confidence": "high"},
                     {"kind": "usb", "vid": 1133, "confidence": "high"}):
            r, p = gen_catalog.validate_rule(rule)
            self.assertEqual(r["confidence"], "low")
            self.assertTrue(p)

    def test_rejects(self):
        for rule in (
                {"kind": "edid", "man": 70000, "prod": 1, "confidence": "high"},
                {"kind": "edid", "man": 1, "prod": 1, "prod_min": 1, "prod_max": 2, "confidence": "high"},
                {"kind": "edid", "man": 1, "prod_min": 5, "prod_max": 2, "confidence": "high"},
                {"kind": "edid", "man": True, "prod": 1, "confidence": "high"},
                {"kind": "usb", "vid": 1, "pid": 2, "confidence": "maybe"},
                {"kind": "registry_dword_min", "key": "HKCU\\X", "value": "v", "min": 1, "confidence": "high"},
                {"kind": "file_exists", "path": "%ProgramFiles%\\a.dll"},
                {"kind": "file_exists", "path": "C:\\%WINDIR%\\a.dll"},
        ):
            r, p = gen_catalog.validate_rule(rule)
            self.assertIsNone(r, rule)
            self.assertTrue(p, rule)

    def test_unknown_kind_dropped(self):
        r, p = gen_catalog.validate_rule({"kind": "teleport", "confidence": "high"})
        self.assertIsNone(r)
        self.assertIn("unknown rule kind", p[0])

    def test_schema2_prerequisite_detectors_pass_through(self):
        for rule in (
                dict(gen_catalog.SR_REGISTRY_DETECT),
                {"kind": "registry_sz_min", "key": "HKLM\\K", "value": "Version", "min": "3.2"},
                {"kind": "registry_key_exists", "key": "HKLM\\K"},
                {"kind": "file_exists", "path": "C:\\Program Files\\Acme\\a.dll"},
                {"kind": "service_exists", "name": "AcmeSvc"},
        ):
            r, p = gen_catalog.validate_rule(rule)
            self.assertEqual(r, rule)
            self.assertEqual(p, [])

    def test_high_only_on_product_evidence(self):
        # A rule true on ordinary machines must never be an unattended install.
        for rule in (
                {"kind": "file_exists", "path": "C:\\Windows\\System32\\kernel32.dll", "confidence": "high"},
                {"kind": "service_exists", "name": "Spooler", "confidence": "high"},
                {"kind": "registry_key_exists", "key": "HKLM\\SOFTWARE\\Microsoft", "confidence": "high"},
                {"kind": "registry_sz_min", "key": "HKLM\\K", "value": "V", "min": "1", "confidence": "high"},
        ):
            r, p = gen_catalog.validate_rule(rule)
            self.assertEqual(r["confidence"], "low", rule)
            self.assertIn("downgraded to low", p[0])
        for rule in (
                {"kind": "edid", "man": 1, "prod": 2, "confidence": "high"},
                {"kind": "usb", "vid": 1, "pid_min": 2, "pid_max": 3, "confidence": "high"},
                dict(gen_catalog.SR_REGISTRY_DETECT),
        ):
            self.assertEqual(gen_catalog.validate_rule(rule), (rule, []))

    def test_unknown_keys_are_stripped(self):
        r, p = gen_catalog.validate_rule({"kind": "edid", "man": 1, "prod": 2, "confidence": "high",
                                          "url": "https://evil.example", "path": "C:\\x"})
        self.assertEqual(r, {"kind": "edid", "man": 1, "prod": 2, "confidence": "high"})
        self.assertIn("stripped", p[0])
        # A key valid for another kind is still foreign to this one.
        r, _ = gen_catalog.validate_rule({"kind": "service_exists", "name": "S", "min": 1})
        self.assertEqual(r, {"kind": "service_exists", "name": "S"})

    def test_fixture_rules_are_clean(self):
        for rule in v1_fixture()["components"]["leia_plugin"]["detect"]:
            self.assertEqual(gen_catalog.validate_rule(rule), (rule, []))


class DetectManifestValidation(unittest.TestCase):
    def test_good(self):
        clean, probs = gen_catalog.validate_detect_manifest(MANIFEST)
        self.assertEqual(clean["id"], "leia-sr")
        self.assertEqual(clean["label"], "Leia display plug-in (manifest)")
        self.assertEqual(clean["floor"], "2.66.8")
        self.assertEqual(len(clean["detect"]), 3)  # the unknown kind is dropped
        self.assertEqual(len(probs), 1)

    def test_wrong_schema_or_no_rule(self):
        self.assertIsNone(gen_catalog.validate_detect_manifest(dict(MANIFEST, schema=2))[0])
        self.assertIsNone(gen_catalog.validate_detect_manifest(
            dict(MANIFEST, detect=[{"kind": "teleport", "confidence": "high"}]))[0])

    def test_bad_optional_fields_are_ignored(self):
        clean, probs = gen_catalog.validate_detect_manifest(
            dict(MANIFEST, id="Bad Id", requires={"runtime": "2.66"}))
        self.assertNotIn("id", clean)
        self.assertNotIn("floor", clean)
        self.assertEqual(len(probs), 3)


class FakeResponse:
    def __init__(self, data):
        self.data = data

    def read(self, n=-1):
        return self.data

    def __enter__(self):
        return self

    def __exit__(self, *a):
        return False


class DetectManifestIngest(unittest.TestCase):
    """build_catalog() with GitHub stubbed: the manifest drives detect / floor /
    registry key; without it the Leia header fallback gives today's rules."""

    def run_build(self, with_manifest, components=None, manifest=MANIFEST):
        seen = {}

        def release(path):
            repo = path.split("/")[3]
            names = [gen_catalog.DETECT_MANIFEST] if with_manifest else []
            return {"assets": [{"name": n, "browser_download_url": f"https://example.invalid/{repo}/{n}"}
                               for n in names]}

        def windows_block(comp, version, verifier, download_dir, registry_version=None):
            seen[comp["name"]] = registry_version
            return None

        saved = {k: getattr(gen_catalog, k) for k in (
            "api_json", "windows_block", "repo_file", "browser_floor", "leia_floor", "warn", "info",
            "COMPONENTS")}
        saved_urlopen = gen_catalog.urllib.request.urlopen
        try:
            gen_catalog.api_json = release
            gen_catalog.windows_block = windows_block
            gen_catalog.repo_file = lambda repo, path, ref: LEIA_HEADER if path.endswith("table.h") else None
            gen_catalog.browser_floor = lambda tag: "2.62.0"
            gen_catalog.leia_floor = lambda tag: "2.60.0"
            gen_catalog.warn = gen_catalog.info = lambda msg: None
            if components is not None:
                gen_catalog.COMPONENTS = components
            gen_catalog.urllib.request.urlopen = lambda req, timeout=None: FakeResponse(
                json.dumps(manifest).encode())
            versions = {"runtime": "v2.69.1", "leia_plugin": "v2.23.0", "browser": "v1.10.5",
                        "acme_plugin": "v1.0.0"}
            cat = gen_catalog.build_catalog(versions, gen_catalog.VERIFIERS["none"], "unused")
        finally:
            for k, v in saved.items():
                setattr(gen_catalog, k, v)
            gen_catalog.urllib.request.urlopen = saved_urlopen
        return cat, seen

    def test_manifest_drives_the_entry(self):
        cat, seen = self.run_build(True)
        leia = cat["components"]["leia_plugin"]
        self.assertEqual(leia["requires"], {"runtime": ">=2.66.8"})
        self.assertEqual([r["kind"] for r in leia["detect"]], ["edid", "edid", "usb"])
        self.assertEqual(seen["leia_plugin"], MANIFEST["registry_version"])
        self.assertNotIn("label", leia)  # schema 1 is unchanged in shape
        self.assertNotIn("id", leia)
        self.assertEqual(cat["components"]["browser"]["requires"], {"runtime": ">=2.62.0"})

    def test_fallback_without_manifest(self):
        cat, seen = self.run_build(False)
        leia = cat["components"]["leia_plugin"]
        self.assertEqual(leia["requires"], {"runtime": ">=2.60.0"})
        self.assertEqual(leia["detect"][0], {"kind": "edid", "man": 44048, "prod": 16711,
                                             "confidence": "high", "note": "DELL_8K32"})
        self.assertEqual(leia["detect"][1]["confidence"], "low")  # prod < 16
        self.assertEqual(leia["detect"][-1], gen_catalog.SR_REGISTRY_DETECT)
        self.assertIsNone(seen["leia_plugin"])
        self.assertEqual(gen_catalog.MANIFESTS, {})

    def test_floor_above_the_runtime_pin_drops_the_manifest(self):
        # versions.json pins runtime 2.69.1: a manifest asking for 9.0.0 would make
        # every ensure-for that detects the plug-in exit 40. The fallback is used.
        cat, seen = self.run_build(True, manifest=dict(MANIFEST, requires={"runtime": ">=9.0.0"}))
        leia = cat["components"]["leia_plugin"]
        self.assertEqual(leia["requires"], {"runtime": ">=2.60.0"})  # the fallback floor
        self.assertEqual(leia["detect"][-1], gen_catalog.SR_REGISTRY_DETECT)  # the fallback rules
        self.assertIsNone(seen["leia_plugin"])
        self.assertNotIn("leia_plugin", gen_catalog.MANIFESTS)
        # At the pin exactly is fine.
        cat, _ = self.run_build(True, manifest=dict(MANIFEST, requires={"runtime": ">=2.69.1"}))
        self.assertEqual(cat["components"]["leia_plugin"]["requires"], {"runtime": ">=2.69.1"})

    def test_manifest_rules_are_cleaned(self):
        rules = [{"kind": "file_exists", "path": "C:\\Windows\\System32\\kernel32.dll", "confidence": "high"},
                 {"kind": "edid", "man": 44048, "prod": 16711, "confidence": "high", "extra": 1}]
        cat, _ = self.run_build(True, manifest=dict(MANIFEST, detect=rules))
        self.assertEqual(cat["components"]["leia_plugin"]["detect"], [
            {"kind": "file_exists", "path": "C:\\Windows\\System32\\kernel32.dll", "confidence": "low"},
            {"kind": "edid", "man": 44048, "prod": 16711, "confidence": "high"}])

    def test_manifests_is_keyword_only(self):
        with self.assertRaises(TypeError):
            gen_catalog.build_catalog_v2(v1_fixture(), {})

    def test_v2_names_a_new_vendor_from_its_manifest(self):
        acme = {"name": "acme_plugin", "pin": "acme_plugin", "repo": "acme-plugin",
                "asset": "Acme-{v}.exe", "kind": "display_plugin", "args": ["/S"],
                "registry_version": "HKLM\\Software\\Acme\\Version"}
        manifest = dict(MANIFEST, id="acme-lightfield", label="Acme lightfield")
        cat, _ = self.run_build(True, list(gen_catalog.COMPONENTS) + [acme], manifest)
        v2 = gen_catalog.build_catalog_v2(cat, manifests=dict(gen_catalog.MANIFESTS))
        item = next(i for i in v2["items"] if i["id"] == "acme-lightfield")
        self.assertEqual(item["class"], "display_processor")
        self.assertEqual(item["registered_id"], "acme-lightfield")
        self.assertEqual(item["name"], "Acme lightfield")
        self.assertEqual(item["aliases"], ["acme_plugin"])
        self.assertEqual(len(item["detect"]), 3)
        # Leia keeps its V2_ITEMS identity whatever its manifest says.
        self.assertTrue(any(i["id"] == "leia-sr" for i in v2["items"]))
        # Without the manifests, a vendor V2_ITEMS does not know is not listed.
        v2 = gen_catalog.build_catalog_v2(cat)
        self.assertFalse(any(i["id"] == "acme-lightfield" for i in v2["items"]))


class Schema2DetectValidation(unittest.TestCase):
    """validate_v2 checks item and external-requirement detect rules with validate_rule."""

    def setUp(self):
        self.v2 = gen_catalog.build_catalog_v2(v1_fixture())
        self.leia = next(i for i in self.v2["items"] if i["id"] == "leia-sr")

    def problems(self):
        return "\n".join(gen_catalog.validate_v2(self.v2))

    def test_generated_detect_is_clean(self):
        self.assertEqual(self.problems(), "")

    def test_item_rule_problems(self):
        self.leia["detect"].append({"kind": "file_exists", "path": "C:\\a.dll", "confidence": "high"})
        self.leia["detect"].append({"kind": "edid", "man": 1, "prod_min": 9, "prod_max": 2, "confidence": "high"})
        self.leia["detect"].append({"kind": "teleport"})
        text = self.problems()
        self.assertIn("detect[2]: file_exists: high confidence is not allowed", text)
        self.assertIn("detect[3]: edid: prod_min/prod_max", text)
        self.assertIn("detect[4]: unknown rule kind 'teleport'", text)

    def test_external_requirement_rules(self):
        self.leia.setdefault("requires", []).append({
            "kind": "external", "name": "Acme depth runtime", "info_url": "https://acme.example",
            "detect": [{"kind": "registry_sz_min", "key": "HKLM\\SOFTWARE\\Acme", "value": "Version",
                        "min": "3.2"}]})
        self.assertEqual(self.problems(), "")
        self.leia["requires"][-1]["detect"][0]["key"] = "HKCU\\SOFTWARE\\Acme"
        self.assertIn("requires 'Acme depth runtime' detect[0]", self.problems())

    def test_reserved_ids(self):
        self.leia["aliases"] = ["leia_plugin", "display_plugins"]
        self.assertIn("'display_plugins' is reserved", self.problems())
        self.leia["aliases"] = ["leia_plugin", "detected_items"]
        self.assertIn("'detected_items' is reserved", self.problems())



class PendingAfterALateSignedAsset(unittest.TestCase):
    """#2758: a run that looks before the signed asset replaced the unsigned CI one
    carries the old block forward and must say so (`pending`), so the workflow runs
    again; the run after the swap lists the pin and reports nothing pending.

    Replays 2026-11-22: leia_plugin bumped to v2.23.1 at 10:54 (its installer was
    signed at 11:01), runtime bumped to v2.69.4 at 11:29 (signed at 11:30)."""

    def build(self, versions, signed, previous):
        def windows_block(comp, version, verifier, download_dir, registry_version=None):
            if (comp["name"], version) not in signed:
                return None  # what the generator returns for an unsigned asset
            return win(f"{comp['name']}-{version}.exe", version, SHA_A, ["/S"], "HKLM\\x")

        saved = {k: getattr(gen_catalog, k) for k in (
            "windows_block", "fetch_detect_manifest", "browser_floor", "leia_floor", "leia_detect",
            "warn", "info")}
        try:
            gen_catalog.windows_block = windows_block
            gen_catalog.fetch_detect_manifest = lambda comp, tag: None
            gen_catalog.browser_floor = gen_catalog.leia_floor = lambda tag: None
            gen_catalog.leia_detect = lambda tag: []
            gen_catalog.warn = gen_catalog.info = lambda msg: None
            return gen_catalog.build_catalog(versions, gen_catalog.VERIFIERS["none"], "unused", previous)
        finally:
            for k, v in saved.items():
                setattr(gen_catalog, k, v)

    def test_replay_of_the_v2_69_4_release(self):
        signed = {("runtime", "2.69.3"), ("leia_plugin", "2.23.0"), ("browser", "1.10.5")}
        pins = {"runtime": "v2.69.3", "leia_plugin": "v2.23.0", "browser": "v1.10.5"}
        live = self.build(pins, signed, None)
        self.assertEqual(gen_catalog.pending_components(live), [])

        # 10:54, the plug-in pin bump: its asset is still the unsigned CI build.
        pins["leia_plugin"] = "v2.23.1"
        live = self.build(pins, signed, live)
        self.assertEqual(live["components"]["leia_plugin"]["windows"]["version"], "2.23.0")
        self.assertEqual(gen_catalog.pending_components(live), ["leia_plugin"])

        # 11:29, the runtime's own bump: the runtime is unsigned too, the plug-in now signed.
        signed.add(("leia_plugin", "2.23.1"))
        pins["runtime"] = "v2.69.4"
        live = self.build(pins, signed, live)
        self.assertEqual(live["components"]["leia_plugin"]["windows"]["version"], "2.23.1")
        self.assertEqual(live["components"]["runtime"]["windows"]["version"], "2.69.3")
        self.assertEqual(gen_catalog.pending_components(live), ["runtime"])

        # The re-run after the runtime installer was signed lists everything.
        signed.add(("runtime", "2.69.4"))
        live = self.build(pins, signed, live)
        self.assertEqual(gen_catalog.pending_components(live), [])
        self.assertEqual({k: c["windows"]["version"] for k, c in live["components"].items()},
                         {"runtime": "2.69.4", "leia_plugin": "2.23.1", "browser": "1.10.5"})

    def test_carried_forward_and_missing_blocks_are_pending(self):
        # The fixture's leia_plugin lags its pin; its browser has no windows block.
        self.assertEqual(gen_catalog.pending_components(v1_fixture()), ["leia_plugin", "browser"])

    def test_cli_prints_one_name_per_line(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "stable.json"
            path.write_bytes(gen_catalog.canonical_bytes(v1_fixture()))
            buf = io.StringIO()
            with contextlib.redirect_stdout(buf):
                rc = gen_catalog.cmd_pending(argparse.Namespace(catalog=str(path)))
        self.assertEqual(rc, 0)
        self.assertEqual(buf.getvalue(), "leia_plugin\nbrowser\n")



class PendingSchema2Items(unittest.TestCase):
    """The schema-2-only items (apps, providers) have no schema-1 entry, so
    `pending` must read the schema-2 document too, or an app whose signed asset
    lands after the run is listed with no Windows asset and never re-checked
    (Media Player 1.26.0, 2026-12-02)."""

    @staticmethod
    def doc(*items):
        return {"schema": 2, "items": [dict(i) for i in items]}

    @staticmethod
    def item(item_id, version, asset_version=None):
        it = {"id": item_id, "version": version}
        if asset_version is not None:
            it["assets"] = {gen_catalog.V2_PLATFORM_WINDOWS: {"version": asset_version}}
        return it

    def test_missing_and_lagging_assets_are_pending(self):
        d = self.doc(self.item("media-player", "1.26.0"),          # unsigned: no asset
                     self.item("avatar", "0.15.1", "0.15.0"),       # behind its pin
                     self.item("splat-viewer", "1.31.0", "1.31.0"))  # listed
        self.assertEqual(gen_catalog.pending_items_v2(d), ["media-player", "avatar"])

    def test_cli_appends_v2_items_without_duplicates(self):
        with tempfile.TemporaryDirectory() as tmp:
            v1 = Path(tmp) / "stable.json"
            v1.write_bytes(gen_catalog.canonical_bytes(v1_fixture()))
            v2 = Path(tmp) / "v2.json"
            v2.write_text(json.dumps(self.doc(self.item("leia_plugin", "9.9.9"),
                                              self.item("media-player", "1.26.0"),
                                              self.item("model-viewer", "0.40.1", "0.40.1"))))
            buf = io.StringIO()
            with contextlib.redirect_stdout(buf):
                rc = gen_catalog.cmd_pending(argparse.Namespace(catalog=str(v1), v2=str(v2)))
        self.assertEqual(rc, 0)
        self.assertEqual(buf.getvalue(), "leia_plugin\nbrowser\nmedia-player\n")


HAVE_CRYPTO = __import__("importlib").util.find_spec("cryptography") is not None


def _throwaway_key(fill: int):
    """A throwaway Ed25519 key made in the test (never stored): (private, signer entry)."""
    from cryptography.hazmat.primitives import serialization
    from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey

    priv = Ed25519PrivateKey.from_private_bytes(bytes([fill]) * 32)
    raw = priv.public_key().public_bytes(serialization.Encoding.Raw, serialization.PublicFormat.Raw)
    return priv, {"kind": "ed25519", "key_id": gen_catalog.key_id(raw), "public_key": base64.b64encode(raw).decode()}


def linux_lin(key_id: str, sha: str = "1" * 64) -> dict:
    return {
        "version": "1.2.0",
        "file": "displayxr-model-builder_1.2.0_amd64.deb",
        "size": 257514500,
        "sha256": sha,
        "key_id": key_id,
        "urls": ["https://github.com/DisplayXR/displayxr-conversion-open/releases/download/"
                 "model-builder-v1.2.0/displayxr-model-builder_1.2.0_amd64.deb",
                 "https://api.github.com/repos/DisplayXR/displayxr-conversion-open/releases/assets/7"],
        "package": "displayxr-model-builder",
    }


class LicencePendingOnNetworkError(unittest.TestCase):
    """fetch_terms: only a real mismatch delists a prerequisite. A network error is retried,
    then the previously published licence is kept when the publisher's claim is unchanged,
    else the prerequisite is declared only on this run and reported pending."""

    URL = "https://example.invalid/EULA.txt"
    SHA = "ab" * 32

    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="dxr-terms-")
        p1 = mock.patch.object(gen_catalog, "TERMS_RETRY_BACKOFF_S", (0, 0, 0))
        p2 = mock.patch.object(gen_catalog, "PREVIOUS_TERMS", {})
        p3 = mock.patch.object(gen_catalog, "TERMS_PENDING", set())
        for p in (p1, p2, p3):
            p.start()
            self.addCleanup(p.stop)
        self.calls = 0

    def flaky(self, fails, result=(6575, "ab" * 32)):
        def dl(url, dest):
            self.calls += 1
            if self.calls <= fails:
                raise urllib.error.URLError("connection reset")
            return result
        return dl

    def fetch(self, want_sha=SHA, want_size=6575):
        with contextlib.redirect_stderr(io.StringIO()):
            return gen_catalog.fetch_terms("LeiaSR Runtime", self.URL, want_sha, want_size, self.tmp, "t")

    def test_a_transient_failure_is_retried(self):
        with mock.patch.object(gen_catalog, "download", self.flaky(2)):
            t = self.fetch()
        self.assertEqual(self.calls, 3)
        self.assertEqual(t, {"terms_url": self.URL, "terms_sha256": self.SHA, "terms_size": 6575})
        self.assertEqual(gen_catalog.TERMS_PENDING, set())

    def test_still_failing_keeps_the_published_licence_when_the_claim_is_unchanged(self):
        gen_catalog.PREVIOUS_TERMS["LeiaSR Runtime"] = {"terms_url": self.URL, "terms_sha256": self.SHA,
                                                         "terms_size": 6575}
        with mock.patch.object(gen_catalog, "download", self.flaky(99)):
            t = self.fetch()
        self.assertEqual(self.calls, 4)  # first try + 3 retries
        self.assertEqual(t["terms_sha256"], self.SHA)
        self.assertEqual(gen_catalog.TERMS_PENDING, set())

    def test_still_failing_with_a_changed_claim_is_declared_only_and_pending(self):
        gen_catalog.PREVIOUS_TERMS["LeiaSR Runtime"] = {"terms_url": self.URL, "terms_sha256": "cd" * 32,
                                                         "terms_size": 6575}
        for kw in ({}, {"want_size": 9999}, {"want_sha": None}):
            gen_catalog.TERMS_PENDING.clear()
            with self.subTest(**{k: str(v) for k, v in kw.items()}), \
                    mock.patch.object(gen_catalog, "download", self.flaky(99)):
                if kw.get("want_size") == 9999:
                    gen_catalog.PREVIOUS_TERMS["LeiaSR Runtime"]["terms_sha256"] = self.SHA
                self.assertIsNone(self.fetch(**kw))
                self.assertEqual(gen_catalog.TERMS_PENDING, {"LeiaSR Runtime"})

    def test_no_previous_catalog_is_declared_only_and_pending(self):
        with mock.patch.object(gen_catalog, "download", self.flaky(99)):
            self.assertIsNone(self.fetch())
        self.assertEqual(gen_catalog.TERMS_PENDING, {"LeiaSR Runtime"})

    def test_a_real_mismatch_delists_and_is_not_retried(self):
        with mock.patch.object(gen_catalog, "download", self.flaky(0, (6575, "ee" * 32))):
            self.assertIsNone(self.fetch())
        self.assertEqual(self.calls, 1)
        self.assertEqual(gen_catalog.TERMS_PENDING, set())

    def test_previous_terms_are_read_from_a_schema2_catalog(self):
        cat = {"items": [{"id": "leia-sr", "requires": [
            {"kind": "runtime", "version": ">=2.0.0"},
            {"kind": "external", "name": "LeiaSR Runtime", "terms_url": self.URL, "terms_sha256": self.SHA,
             "terms_size": 6575},
            {"kind": "external", "name": "No hash", "terms_url": self.URL}]}]}
        self.assertEqual(gen_catalog.previous_terms_v2(cat),
                         {"LeiaSR Runtime": {"terms_url": self.URL, "terms_sha256": self.SHA, "terms_size": 6575}})
        self.assertEqual(gen_catalog.previous_terms_v2(None), {})

    def test_pending_reports_a_sourced_prerequisite_listed_without_its_installer(self):
        ext = {"name": "LeiaSR Runtime", "asset_source": {"manifest_url": "https://example.invalid/m.json"}}
        items = {"leia-sr": {"external": [ext]}}
        cat = {"items": [
            {"id": "leia-sr", "requires": [{"kind": "external", "name": "LeiaSR Runtime"}]},
            {"id": "other", "requires": [{"kind": "external", "name": "Something else"}]}]}
        with mock.patch.object(gen_catalog, "V2_ITEMS", items):
            self.assertEqual(gen_catalog.pending_externals_v2(cat), ["leia-sr"])
            cat["items"][0]["requires"][0]["asset"] = {"windows-x64": {}}
            self.assertEqual(gen_catalog.pending_externals_v2(cat), [])


@unittest.skipUnless(HAVE_CRYPTO, "needs cryptography")
class LinuxAssets(unittest.TestCase):
    """ADR-064 step 5: a linux-x86_64 asset, listed only when its detached signature verifies."""

    def setUp(self):
        self.priv, self.signer = _throwaway_key(1)
        self.priv2, self.signer2 = _throwaway_key(2)
        self.tmp = tempfile.TemporaryDirectory()
        self.dir = Path(self.tmp.name)
        self.comp = next(c for c in gen_catalog.V2_ONLY_COMPONENTS if c["name"] == "model_builder")
        self.deb = b"!<arch>\nfake debian package body\n"
        self.sha = hashlib.sha256(self.deb).hexdigest()

    def tearDown(self):
        self.tmp.cleanup()

    def release(self, with_sig=True, sig_key=None, sig_body=None):
        """A fake release of model-builder-v1.2.0: the .deb, and maybe `<deb>.sig`."""
        name = "displayxr-model-builder_1.2.0_amd64.deb"
        files = {name: self.deb}
        if with_sig:
            files[name + ".sig"] = sig_body if sig_body is not None else \
                base64.b64encode((sig_key or self.priv).sign(self.deb)) + b"\n"
        files[name + ".sig.json"] = b"{}"  # the provider's sidecar: never read
        rel = {"tag_name": "model-builder-v1.2.0",
               "assets": [{"name": n, "size": len(b), "id": i, "digest": "sha256:" + hashlib.sha256(b).hexdigest(),
                           "browser_download_url": "https://example.invalid/" + n}
                          for i, (n, b) in enumerate(files.items())]}
        downloads = []

        def fake_download(url, dest):
            body = files[url.rsplit("/", 1)[1]]
            downloads.append(url)
            Path(dest).write_bytes(body)
            return len(body), hashlib.sha256(body).hexdigest()
        return rel, fake_download, downloads

    def block(self, signers, **rel_kw):
        rel, dl, downloads = self.release(**rel_kw)
        with mock.patch.object(gen_catalog, "api_json", lambda p: rel), \
                mock.patch.object(gen_catalog, "download", dl), \
                contextlib.redirect_stderr(io.StringIO()) as err:
            out = gen_catalog.linux_block(self.comp, "1.2.0", str(self.dir), signers=signers)
        return out, err.getvalue(), downloads

    def test_the_model_builder_names_its_deb(self):
        self.assertEqual(self.comp["linux"], {"asset": "displayxr-model-builder_{v}_amd64.deb",
                                              "package": "displayxr-model-builder"})

    def test_the_production_signer_list_is_well_formed(self):
        self.assertTrue(gen_catalog.SIGNERS_LINUX)
        for s in gen_catalog.SIGNERS_LINUX:
            self.assertEqual(set(s), {"kind", "key_id", "public_key"})
            self.assertEqual(s["kind"], "ed25519")
            raw = base64.b64decode(s["public_key"], validate=True)
            self.assertEqual(len(raw), 32)
            self.assertEqual(s["key_id"], hashlib.sha256(raw).hexdigest()[:8])  # a label, recomputed

    def test_no_delegated_key_lists_nothing_and_touches_no_network(self):
        out, err, downloads = self.block([])
        self.assertIsNone(out)
        self.assertIn("SIGNERS_LINUX is empty", err)
        self.assertEqual(downloads, [])

    def test_signed_release_is_listed(self):
        out, err, _ = self.block([self.signer])
        self.assertEqual(out["key_id"], self.signer["key_id"])
        self.assertEqual(out["sha256"], self.sha)
        self.assertEqual(out["package"], "displayxr-model-builder")

    def test_unsigned_release_keeps_the_windows_asset_alone(self):
        out, err, _ = self.block([self.signer], with_sig=False)
        self.assertIsNone(out)
        self.assertIn("has no displayxr-model-builder_1.2.0_amd64.deb.sig", err)

    def test_signature_by_an_unlisted_key_is_not_listed(self):
        out, err, _ = self.block([self.signer], sig_key=self.priv2)
        self.assertIsNone(out)
        self.assertIn("does not verify", err)

    def test_a_failed_download_drops_the_linux_asset_with_a_warning_only(self):
        # component-catalog.md, "Publishing": a publish run downloads the .deb and its .sig; one
        # that cannot be fetched drops the Linux asset from that run, warns, and fails nothing.
        rel, dl, _ = self.release()

        def flaky(url, dest):
            if url.endswith(".sig"):
                raise urllib.error.URLError("connection reset")
            return dl(url, dest)
        with mock.patch.object(gen_catalog, "api_json", lambda p: rel), \
                mock.patch.object(gen_catalog, "download", flaky), \
                contextlib.redirect_stderr(io.StringIO()) as err:
            out = gen_catalog.linux_block(self.comp, "1.2.0", str(self.dir), signers=[self.signer])
        self.assertIsNone(out)
        self.assertIn("WARNING", err.getvalue())
        self.assertIn("no Linux asset", err.getvalue())

    def test_the_production_key_is_well_formed(self):
        # SIGNERS_LINUX goes live on merge (schema 2 is published): every entry must pass
        # the same check dxr-get makes (key_id recomputed from the public key).
        self.assertTrue(gen_catalog.SIGNERS_LINUX)
        for s in gen_catalog.SIGNERS_LINUX:
            self.assertEqual(gen_catalog.ed25519_signer_problems(s), [], s)

    def test_malformed_sig_is_not_listed(self):
        out, _, _ = self.block([self.signer], sig_body=b"not base64\n")
        self.assertIsNone(out)

    def test_rotation_two_listed_keys(self):
        out, _, _ = self.block([self.signer, self.signer2], sig_key=self.priv2)
        self.assertEqual(out["key_id"], self.signer2["key_id"])
        out, _, _ = self.block([self.signer, self.signer2], sig_key=self.priv)
        self.assertEqual(out["key_id"], self.signer["key_id"])

    def test_a_signer_whose_key_id_is_not_its_key_never_verifies(self):
        liar = dict(self.signer2, key_id=self.signer["key_id"])  # the label of key 1 on key 2
        out, _, _ = self.block([liar], sig_key=self.priv2)
        self.assertIsNone(out)

    def catalog(self, signers, lin=None):
        extra = extra_fixture()
        extra["model_builder"] = {"recommended": "1.2.0",
                                  "windows": win("DisplayXRModelBuilderSetup-1.2.0.exe", "1.2.0", "8" * 64, ["/S"],
                                                 "HKLM\\Software\\DisplayXR\\ModelBuilders\\open-model-builder\\Version")}
        if lin is not None:
            extra["model_builder"]["linux"] = lin
        return gen_catalog.build_catalog_v2(v1_fixture(), extra=extra, linux_signers=signers)

    def test_v2_item_carries_both_assets_and_validates(self):
        cat = self.catalog([self.signer], linux_lin(self.signer["key_id"]))
        item = next(i for i in cat["items"] if i["id"] == "open-conversion-model-builder")
        a = item["assets"]["linux-x86_64"]
        self.assertEqual(a["signature"], {"kind": "ed25519", "key_id": self.signer["key_id"]})
        self.assertEqual(a["installer"]["kind"], "deb")
        self.assertEqual(a["installed"], {"kind": "dpkg", "package": "displayxr-model-builder"})
        self.assertEqual(a["uninstall"], {"kind": "package", "name": "displayxr-model-builder"})
        self.assertIn("windows-x64", item["assets"])
        self.assertEqual(cat["publishers"]["displayxr"]["signers"]["linux-x86_64"], [self.signer])
        self.assertEqual(gen_catalog.validate_v2(cat), [])

    def test_without_a_linux_block_nothing_linux_is_emitted(self):
        cat = self.catalog([])
        item = next(i for i in cat["items"] if i["id"] == "open-conversion-model-builder")
        self.assertEqual(list(item["assets"]), ["windows-x64"])
        self.assertNotIn("linux-x86_64", cat["publishers"]["displayxr"]["signers"])

    def test_validator_refuses_what_the_engine_would(self):
        def problems(mutate):
            cat = self.catalog([self.signer], linux_lin(self.signer["key_id"]))
            mutate(cat)
            return "\n".join(gen_catalog.validate_v2(cat))

        def asset(cat):
            return next(i for i in cat["items"] if i["id"] == "open-conversion-model-builder")["assets"]["linux-x86_64"]
        # a key the publisher was not delegated
        self.assertIn("is not one of the publisher's linux-x86_64 signers",
                      problems(lambda c: asset(c)["signature"].update(key_id=self.signer2["key_id"])))
        # a signer entry whose key_id is not its public key's id
        self.assertIn("is not the id of its public key", problems(
            lambda c: c["publishers"]["displayxr"]["signers"]["linux-x86_64"][0].update(key_id="00000000")))
        self.assertIn("public_key must be base64", problems(
            lambda c: c["publishers"]["displayxr"]["signers"]["linux-x86_64"][0].update(public_key="AAAA")))
        self.assertIn("needs a signature", problems(lambda c: asset(c).pop("signature")))
        self.assertIn("installer.kind must be deb", problems(lambda c: asset(c)["installer"].update(kind="exe")))
        self.assertIn("installed must be", problems(lambda c: asset(c).update(installed={"kind": "manifest"})))
        self.assertIn("uninstall must be", problems(lambda c: asset(c)["uninstall"].update(name="x; rm")))
        self.assertIn("a Linux asset is signed with ed25519", problems(
            lambda c: asset(c).update(signature={"kind": "authenticode", "signer": "Leia, Inc."})))
        # The package names are tied together, the file is a .deb, the runtime's package is the runtime's.
        self.assertIn("must be installed.package", problems(lambda c: asset(c)["uninstall"].update(name="libc6")))
        self.assertIn("must end in .deb", problems(lambda c: asset(c).update(file="displayxr-model-builder.tar")))
        self.assertIn("runtime's own package", problems(lambda c: (
            asset(c)["installed"].update(package="displayxr-runtime"),
            asset(c)["uninstall"].update(name="displayxr-runtime"))))
        # Each platform's asset carries its own engine's signature kind.
        self.assertIn("a linux-x86_64 asset must be signed with ed25519", problems(
            lambda c: asset(c).update(signature={"kind": "authenticode", "signer": "Leia, Inc."})))

        def win_asset(c):
            return next(i for i in c["items"] if i["id"] == "open-conversion-model-builder")["assets"]["windows-x64"]
        self.assertIn("a windows-x64 asset must be signed with authenticode", problems(
            lambda c: win_asset(c).update(signature={"kind": "ed25519", "key_id": self.signer["key_id"]})))

    def test_verify_assets_checks_the_detached_signature(self):
        name = "displayxr-model-builder_1.2.0_amd64.deb"
        (self.dir / name).write_bytes(self.deb)
        lin = linux_lin(self.signer["key_id"], self.sha)
        lin["size"] = len(self.deb)
        cat = self.catalog([self.signer], lin)
        (self.dir / (name + ".sig")).write_bytes(base64.b64encode(self.priv.sign(self.deb)) + b"\n")
        with contextlib.redirect_stderr(io.StringIO()):
            self.assertEqual(gen_catalog.verify_linux_assets(cat, str(self.dir)), [])
            (self.dir / (name + ".sig")).write_bytes(base64.b64encode(self.priv2.sign(self.deb)) + b"\n")
            self.assertTrue(any("does not verify" in p for p in gen_catalog.verify_linux_assets(cat, str(self.dir))))
            (self.dir / name).write_bytes(self.deb + b"x")
            self.assertTrue(any("not the catalog's bytes" in p
                                for p in gen_catalog.verify_linux_assets(cat, str(self.dir))))
            self.assertEqual(gen_catalog.verify_linux_assets(cat, None), [])


@unittest.skipUnless(HAVE_CRYPTO, "needs cryptography")
class SignAsset(unittest.TestCase):
    """scripts/sign_asset.py: the reference signer writes the one-line form gen_catalog and dxr-get read."""

    def test_sign_verify_round_trip(self):
        import sign_asset
        priv, signer = _throwaway_key(5)
        from cryptography.hazmat.primitives import serialization
        seed = priv.private_bytes(serialization.Encoding.Raw, serialization.PrivateFormat.Raw,
                                  serialization.NoEncryption())
        with tempfile.TemporaryDirectory() as tmp:
            t = Path(tmp)
            (t / "k.seed").write_bytes(base64.b64encode(seed) + b"\n")
            (t / "a.deb").write_bytes(b"package bytes")
            with contextlib.redirect_stdout(io.StringIO()):
                self.assertEqual(sign_asset.main(["sign", str(t / "a.deb"), "--key-file", str(t / "k.seed")]), 0)
            line = (t / "a.deb.sig").read_bytes()
            self.assertEqual(len(line), 89)  # 88 base64 characters + LF, like stable.json.sig
            self.assertTrue(line.endswith(b"\n") and line.count(b"\n") == 1)
            self.assertEqual(gen_catalog.verify_detached(str(t / "a.deb"), line.decode(), [signer]),
                             signer["key_id"])
            with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
                self.assertEqual(sign_asset.main(["verify", str(t / "a.deb"), "--public-key", signer["public_key"],
                                                  "--key-id", signer["key_id"]]), 0)
                self.assertEqual(sign_asset.main(["verify", str(t / "a.deb"), "--public-key", signer["public_key"],
                                                  "--key-id", "00000000"]), 1)
                (t / "a.deb").write_bytes(b"package bytes!")
                self.assertEqual(sign_asset.main(["verify", str(t / "a.deb"), "--public-key",
                                                  signer["public_key"]]), 1)
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                sign_asset.main(["signer-entry", "--key-file", str(t / "k.seed")])
            self.assertEqual(json.loads(out.getvalue()), signer)
            self.assertEqual(gen_catalog.ed25519_signer_problems(signer), [])


# --------------------------------------------------------------------------- probe rule

PROBE_SHA = "ab" * 32


def probe_rule(**over) -> dict:
    """A clean `probe` rule as resolve_probe() writes it (Windows x64 + macOS)."""
    rule = {
        "kind": "probe", "version": "1.0.0", "timeout_s": 15, "confidence": "high",
        "note": "the display vendor's probe found a connected display",
        "assets": {
            "windows-x64": {"file": "leiasr-probe-win64.exe", "size": 400000, "sha256": PROBE_SHA,
                            "urls": ["https://example.invalid/leiasr-probe-win64.exe"],
                            "signature": {"kind": "authenticode", "signer": "Leia, Inc."}},
            "macos-arm64": {"file": "leiasr-probe-macos-universal.zip", "size": 400000, "sha256": PROBE_SHA,
                            "urls": ["https://example.invalid/leiasr-probe-macos-universal.zip"],
                            "archive": "zip", "signature": {"kind": "developer_id"}},
        },
    }
    rule.update(over)
    return rule


class ProbeRuleValidation(unittest.TestCase):
    def check(self, rule, allow_probe=True):
        return gen_catalog.validate_rule(rule, allow_probe=allow_probe)

    def test_a_clean_rule_is_kept_as_is_and_may_be_high(self):
        clean, probs = self.check(probe_rule())
        self.assertEqual(clean, probe_rule())
        self.assertEqual(probs, [])
        self.assertIn("probe", gen_catalog.HIGH_OK_KINDS)

    def test_refused_where_a_probe_does_not_belong(self):
        clean, probs = self.check(probe_rule(), allow_probe=False)
        self.assertIsNone(clean)
        self.assertIn("only the generator", probs[0])
        # A vendor's displayxr-detect.json cannot smuggle one in.
        m = {"schema": 1, "detect": [{"kind": "edid", "man": 1, "prod": 2, "confidence": "high"}, probe_rule()]}
        clean, probs = gen_catalog.validate_detect_manifest(m)
        self.assertEqual([r["kind"] for r in clean["detect"]], ["edid"])

    def test_malformed_rules_are_refused(self):
        def asset(**kw):
            a = copy.deepcopy(probe_rule()["assets"]["windows-x64"])
            a.update(kw)
            return {"assets": {"windows-x64": a}}
        bad = [
            {"timeout_s": 0}, {"timeout_s": 61}, {"timeout_s": True}, {"timeout_s": 1.5},
            {"version": "v1"}, {"confidence": "maybe"}, {"assets": {}}, {"assets": []},
            {"assets": {"windows-x86": probe_rule()["assets"]["windows-x64"]}},
            asset(urls=["http://example.invalid/p.exe"]), asset(urls=[]),
            asset(sha256="AB" * 32), asset(sha256="ab"),
            asset(file="../p.exe"), asset(file="dir/p.exe"), asset(file=""),
            asset(size=0), asset(size=True), asset(size=gen_catalog.PROBE_MAX_SIZE + 1), asset(size="10"),
            asset(signature={"kind": "ed25519", "key_id": "abcdef01"}),
            asset(signature={"kind": "authenticode"}),
            asset(signature={"kind": "authenticode", "signer": "Leia, Inc.", "extra": 1}),
            asset(archive="zip"),  # only a macOS build is an archive
            asset(unexpected=1),
        ]
        for over in bad:
            with self.subTest(over=over):
                clean, probs = self.check(probe_rule(**over))
                self.assertIsNone(clean, probs)

    def test_linux_and_macos_signatures(self):
        sig = base64.b64encode(bytes(64)).decode()
        lin = {"file": "leiasr-probe-linux-x86_64", "size": 10, "sha256": PROBE_SHA,
               "urls": ["https://example.invalid/leiasr-probe-linux-x86_64"],
               "signature": {"kind": "ed25519", "key_id": "ab667d39", "sig": sig}}
        self.assertIsNotNone(self.check(probe_rule(assets={"linux-x86_64": lin}))[0])
        for s in ({"kind": "ed25519", "key_id": "ab667d39"}, {"kind": "ed25519", "key_id": "AB667D39", "sig": sig},
                  {"kind": "ed25519", "key_id": "ab667d39", "sig": base64.b64encode(bytes(32)).decode()}):
            self.assertIsNone(self.check(probe_rule(assets={"linux-x86_64": dict(lin, signature=s)}))[0], s)
        mac = probe_rule()["assets"]["macos-arm64"]
        self.assertIsNotNone(self.check(probe_rule(assets={"macos-arm64": dict(
            mac, signature={"kind": "developer_id", "team_id": "ABCDE12345"})}))[0])
        self.assertIsNone(self.check(probe_rule(assets={"macos-arm64": dict(
            mac, signature={"kind": "developer_id", "team_id": "nope"})}))[0])

    def test_validate_v2_only_on_a_display_plugin_item(self):
        v2 = gen_catalog.build_catalog_v2(v1_fixture(), probe=probe_rule())
        self.assertEqual(gen_catalog.validate_v2(v2), [])
        leia = next(i for i in v2["items"] if i["id"] == "leia-sr")
        self.assertEqual(leia["detect"][-1], probe_rule())
        # On an app item, or in an external prerequisite's detect: refused.
        bad = copy.deepcopy(v2)
        next(i for i in bad["items"] if i["class"] != "display_processor").setdefault("detect", []).append(probe_rule())
        self.assertTrue(any("probe" in p for p in gen_catalog.validate_v2(bad)))
        self.assertIn("probe", gen_catalog.V2_RESERVED_IDS)

    def test_schema1_is_untouched_and_arm64_signers_follow_the_rule(self):
        v1 = v1_fixture()
        before = copy.deepcopy(v1)
        plain = gen_catalog.build_catalog_v2(v1)
        v2 = gen_catalog.build_catalog_v2(v1, probe=probe_rule())
        self.assertEqual(v1, before)
        self.assertEqual(hashlib.sha256(gen_catalog.canonical_bytes(v1)).hexdigest(), V1_FIXTURE_SHA256)
        self.assertNotIn("windows-arm64", v2["publishers"]["displayxr"]["signers"])
        # Without a probe nothing changes: the document is the one built before the kind existed.
        self.assertEqual(gen_catalog.canonical_bytes(gen_catalog.build_catalog_v2(v1, probe=None)),
                         gen_catalog.canonical_bytes(plain))
        rule = probe_rule()
        rule["assets"]["windows-arm64"] = dict(rule["assets"]["windows-x64"], file="leiasr-probe-winarm64.exe")
        v2 = gen_catalog.build_catalog_v2(v1, probe=rule)
        signers = v2["publishers"]["displayxr"]["signers"]
        self.assertEqual(signers["windows-arm64"], signers["windows-x64"])
        self.assertEqual(gen_catalog.validate_v2(v2), [])


class ProbeResolution(unittest.TestCase):
    """resolve_probe(): the newest published probe-vX.Y.Z release, every asset checked."""

    WIN = b"MZ fake windows probe"
    ARM = b"MZ fake arm64 probe"
    LIN = b"\x7fELF fake linux probe"
    MAC = b"PK fake macos zip"

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.dir = self.tmp.name

    def tearDown(self):
        self.tmp.cleanup()

    def release(self, tag="probe-v1.0.0", names=("win", "arm", "mac"), draft=False, prerelease=False,
                sums_override=None, with_sums=True, extra=None):
        files = {}
        table = {"win": ("leiasr-probe-win64.exe", self.WIN), "arm": ("leiasr-probe-winarm64.exe", self.ARM),
                 "lin": ("leiasr-probe-linux-x86_64", self.LIN), "mac": ("leiasr-probe-macos", self.MAC)}
        for n in names:
            files[table[n][0]] = table[n][1]
        files.update(extra or {})
        if with_sums:
            sums = "".join(f"{hashlib.sha256(b).hexdigest()}  {n}\n" for n, b in files.items()
                           if not n.endswith(".sig"))
            files["SHA256SUMS"] = (sums_override or sums).encode()
        rel = {"tag_name": tag, "draft": draft, "prerelease": prerelease,
               "assets": [{"name": n, "size": len(b), "id": i + 1,
                           "browser_download_url": f"https://example.invalid/{tag}/{n}"}
                          for i, (n, b) in enumerate(files.items())]}
        return rel, files

    def resolve(self, releases, signer="Leia, Inc.", linux_signers=None):
        bodies = {}
        for rel, files in releases:
            for n, b in files.items():
                bodies[f"https://example.invalid/{rel['tag_name']}/{n}"] = b
        asked = []

        def fake_api(path):
            asked.append(path)
            return [rel for rel, _ in releases]

        def fake_download(url, dest):
            Path(dest).write_bytes(bodies[url])
            return len(bodies[url]), hashlib.sha256(bodies[url]).hexdigest()

        with mock.patch.object(gen_catalog, "api_json", fake_api), \
                mock.patch.object(gen_catalog, "download", fake_download), \
                mock.patch.object(gen_catalog, "fetch_text_url", lambda url, limit=0: bodies[url].decode()), \
                contextlib.redirect_stderr(io.StringIO()) as err:
            out = gen_catalog.resolve_probe(lambda path: signer, self.dir, linux_signers=linux_signers or [])
        return out, err.getvalue(), asked

    def test_the_probe_line_is_found_past_a_page_of_plugin_releases(self):
        rel, files = self.release()
        plugin = [{"tag_name": f"v2.{i}.0", "assets": []} for i in range(100)]
        bodies = {f"https://example.invalid/{rel['tag_name']}/{n}": b for n, b in files.items()}
        asked = []

        def fake_api(path):
            asked.append(path)
            return plugin if "&page=" not in path else [rel]

        def fake_download(url, dest):
            Path(dest).write_bytes(bodies[url])
            return len(bodies[url]), hashlib.sha256(bodies[url]).hexdigest()

        with mock.patch.object(gen_catalog, "api_json", fake_api), \
                mock.patch.object(gen_catalog, "download", fake_download), \
                mock.patch.object(gen_catalog, "fetch_text_url", lambda url, limit=0: bodies[url].decode()), \
                contextlib.redirect_stderr(io.StringIO()):
            rule = gen_catalog.resolve_probe(lambda path: "Leia, Inc.", self.dir, linux_signers=[])
        self.assertEqual(rule["version"], "1.0.0")
        self.assertEqual(asked[1], "/repos/DisplayXR/displayxr-leia-plugin/releases?per_page=100&page=2")
        self.assertEqual(len(asked), 2)

    def test_windows_and_macos_assets_become_a_clean_rule(self):
        rule, err, asked = self.resolve([self.release()])
        self.assertEqual(asked, ["/repos/DisplayXR/displayxr-leia-plugin/releases?per_page=100"])
        self.assertEqual(rule["kind"], "probe")
        self.assertEqual(rule["version"], "1.0.0")
        self.assertEqual(rule["confidence"], "high")
        self.assertEqual(sorted(rule["assets"]), ["macos-arm64", "windows-arm64", "windows-x64"])
        w = rule["assets"]["windows-x64"]
        self.assertEqual(w["sha256"], hashlib.sha256(self.WIN).hexdigest())
        self.assertEqual(w["size"], len(self.WIN))
        self.assertEqual(w["signature"], {"kind": "authenticode", "signer": "Leia, Inc."})
        self.assertTrue(all(u.startswith("https://") for u in w["urls"]))
        m = rule["assets"]["macos-arm64"]
        self.assertEqual(m["signature"], {"kind": "developer_id", "team_id": gen_catalog.PROBE_MACOS_TEAM_ID})
        self.assertEqual(m["file"], "leiasr-probe-macos")
        self.assertNotIn("archive", m)  # published as a bare universal binary, not zipped
        self.assertEqual(gen_catalog.validate_rule(rule, allow_probe=True), (rule, []))
        # No Linux build in this release: said so, not fatal.
        self.assertIn("no linux-x86_64 probe", err)

    def test_a_partial_release_lists_what_it_has(self):
        rule, err, _ = self.resolve([self.release(names=("win",))])
        self.assertEqual(list(rule["assets"]), ["windows-x64"])
        self.assertIn("no windows-arm64 probe", err)
        self.assertIn("no macos-arm64 probe", err)

    def test_the_newest_published_release_wins(self):
        old = self.release(tag="probe-v1.2.0")
        new = self.release(tag="probe-v1.10.0")
        pre = self.release(tag="probe-v2.0.0", prerelease=True)
        draft = self.release(tag="probe-v3.0.0", draft=True)
        other = self.release(tag="v9.9.9")  # the SR runtime's own line
        rule, _, _ = self.resolve([draft, pre, old, other, new])
        self.assertEqual(rule["version"], "1.10.0")

    def test_drafts_only_say_so_and_give_no_rule(self):
        rule, err, _ = self.resolve([self.release(draft=True)])
        self.assertIsNone(rule)
        self.assertIn("draft", err)
        self.assertIn("publish", err)
        rule, err, _ = self.resolve([])
        self.assertIsNone(rule)
        self.assertIn("no published probe-vX.Y.Z release", err)

    def test_unreadable_releases_give_no_rule(self):
        with mock.patch.object(gen_catalog, "api_json",
                               lambda p: (_ for _ in ()).throw(urllib.error.URLError("down"))), \
                contextlib.redirect_stderr(io.StringIO()) as err:
            self.assertIsNone(gen_catalog.resolve_probe(lambda path: "Leia, Inc.", self.dir))
        self.assertIn("unreadable", err.getvalue())

    def test_no_sums_no_rule_and_a_mismatch_drops_that_platform(self):
        rule, err, _ = self.resolve([self.release(with_sums=False)])
        self.assertIsNone(rule)
        self.assertIn("SHA256SUMS", err)
        sums = (f"{'0' * 64}  leiasr-probe-win64.exe\n"
                f"{hashlib.sha256(self.MAC).hexdigest()}  leiasr-probe-macos\n")
        rule, err, _ = self.resolve([self.release(names=("win", "mac"), sums_override=sums)])
        self.assertEqual(list(rule["assets"]), ["macos-arm64"])
        self.assertIn("does not match", err)

    def test_a_windows_build_by_another_signer_is_left_out(self):
        rule, err, _ = self.resolve([self.release(names=("win", "mac"))], signer="Someone Else")
        self.assertEqual(list(rule["assets"]), ["macos-arm64"])
        self.assertIn("not in", err)
        rule, _, _ = self.resolve([self.release(names=("win",))], signer=None)
        self.assertIsNone(rule)

    def test_a_dry_run_fetches_nothing(self):
        with mock.patch.object(gen_catalog, "api_json", lambda p: self.fail("network in a dry run")), \
                contextlib.redirect_stderr(io.StringIO()):
            self.assertIsNone(gen_catalog.resolve_probe(gen_catalog.VERIFIERS["none"], self.dir))

    def test_linux_without_its_detached_signature_is_left_out(self):
        rule, err, _ = self.resolve([self.release(names=("win", "lin"))])
        self.assertEqual(list(rule["assets"]), ["windows-x64"])
        self.assertIn("leiasr-probe-linux-x86_64.sig", err)

    @unittest.skipUnless(HAVE_CRYPTO, "needs cryptography")
    def test_linux_with_a_first_party_signature_carries_it_inline(self):
        priv, signer = _throwaway_key(5)
        other, _ = _throwaway_key(6)
        good = base64.b64encode(priv.sign(self.LIN)) + b"\n"
        rule, _, _ = self.resolve(
            [self.release(names=("lin",), extra={"leiasr-probe-linux-x86_64.sig": good})], linux_signers=[signer])
        lin = rule["assets"]["linux-x86_64"]
        self.assertEqual(lin["signature"], {"kind": "ed25519", "key_id": signer["key_id"], "sig": good.decode().strip()})
        self.assertEqual(gen_catalog.validate_rule(rule, allow_probe=True)[1], [])
        bad = base64.b64encode(other.sign(self.LIN)) + b"\n"
        rule, err, _ = self.resolve(
            [self.release(names=("lin",), extra={"leiasr-probe-linux-x86_64.sig": bad})], linux_signers=[signer])
        self.assertIsNone(rule)
        self.assertIn("does not verify", err)

    def test_generate_puts_the_rule_in_schema2_only(self):
        rule = probe_rule()
        with tempfile.TemporaryDirectory() as tmp, \
                mock.patch.object(gen_catalog, "resolve_probe", lambda verifier, download_dir: rule):
            tmp = Path(tmp)
            Schema1Untouched.run_generate(self, tmp / "a", tmp / "a2")
            data = (tmp / "a" / "stable.json").read_bytes()
            self.assertEqual(hashlib.sha256(data).hexdigest(), V1_FIXTURE_SHA256)
            self.assertNotIn(b"probe", data)
            v2 = json.loads((tmp / "a2" / "stable.json").read_bytes())
            leia = next(i for i in v2["items"] if i["id"] == "leia-sr")
            self.assertEqual(leia["detect"][-1], rule)


class MirrorUrlTest(unittest.TestCase):
    """--mirror-base: a size-checked mirror copy is listed first, for signed GitHub assets only."""

    BASE = "https://dl.example.test/gh"
    GH = "https://github.com/LeiaInc/LeiaSR-Runtime/releases/download/v1.39.2/LeiaSR-Runtime-1.39.2-win64.exe"
    API = "https://api.github.com/repos/LeiaInc/LeiaSR-Runtime/releases/assets/1"
    MIRROR = BASE + "/LeiaInc/LeiaSR-Runtime/v1.39.2/LeiaSR-Runtime-1.39.2-win64.exe"

    def asset(self, kind="authenticode", size=100):
        return {"file": "LeiaSR-Runtime-1.39.2-win64.exe", "size": size, "sha256": "0" * 64,
                "urls": [self.GH, self.API], "signature": {"kind": kind, "signer": "Leia, Inc."}}

    def run_add(self, cat, sizes):
        with contextlib.redirect_stderr(io.StringIO()), contextlib.redirect_stdout(io.StringIO()):
            return gen_catalog.add_mirror_urls(
                cat, self.BASE, check=lambda u, size, sha: sizes.get(u) == size and sha == "0" * 64)

    def test_mirror_first_when_size_matches_in_items_and_externals(self):
        item = self.asset()
        ext = self.asset()
        cat = {"items": [{"id": "a", "assets": {"windows-x64": item}},
                         {"id": "b", "requires": [{"kind": "external", "asset": {"windows-x64": ext}}]}]}
        listed, missing = self.run_add(cat, {self.MIRROR: 100})
        self.assertEqual(item["urls"], [self.MIRROR, self.GH, self.API])
        self.assertEqual(ext["urls"], [self.MIRROR, self.GH, self.API])
        self.assertEqual((len(listed), missing), (2, []))

    def test_not_listed_when_missing_or_wrong_size(self):
        for sizes in ({}, {self.MIRROR: 99}):
            a = self.asset()
            _, missing = self.run_add({"items": [{"assets": {"windows-x64": a}}]}, sizes)
            self.assertEqual(a["urls"], [self.GH, self.API])
            self.assertEqual(missing, [a["file"]])

    def test_ed25519_assets_are_left_alone(self):
        a = self.asset(kind="ed25519")
        self.run_add({"items": [{"assets": {"linux-x86_64": a}}]}, {self.MIRROR: 100})
        self.assertEqual(a["urls"], [self.GH, self.API])

    def test_idempotent_and_https_only(self):
        a = self.asset()
        cat = {"items": [{"assets": {"windows-x64": a}}]}
        self.run_add(cat, {self.MIRROR: 100})
        self.run_add(cat, {self.MIRROR: 100})
        self.assertEqual(a["urls"].count(self.MIRROR), 1)
        with self.assertRaises(ValueError):
            gen_catalog.add_mirror_urls(cat, "http://dl.example.test/gh", check=lambda u, s, h: True)

    def test_mirror_matches_checks_bytes(self):
        body = b"x" * 10
        good = hashlib.sha256(body).hexdigest()

        class Resp(io.BytesIO):
            status = 200
            headers = {"Content-Length": "10"}

            def __enter__(self):
                return self

            def __exit__(self, *a):
                return False

        with mock.patch.object(gen_catalog.urllib.request, "urlopen", lambda *a, **k: Resp(body)):
            self.assertTrue(gen_catalog.mirror_matches(self.MIRROR, 10, good))
            self.assertFalse(gen_catalog.mirror_matches(self.MIRROR, 10, "1" * 64))
            self.assertFalse(gen_catalog.mirror_matches(self.MIRROR, 11, good))

    def test_mirror_url_for_ignores_non_release_urls(self):
        self.assertIsNone(gen_catalog.mirror_url_for([self.API, "https://example.test/x.exe"], self.BASE))


if __name__ == "__main__":
    unittest.main()
