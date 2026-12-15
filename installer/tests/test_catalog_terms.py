#!/usr/bin/env python3
"""Tests for installer/catalog-terms.ps1 (the licence page's text source).

The script asks `dxr-get terms <name> --json` for a prerequisite's licence text
and checks it again before the licence page shows it: what a person reads is
exactly what is accepted (dxr-get.md, "Third-party licence acceptance"). Run
under PowerShell (`pwsh`) against a fake dxr-get that prints a canned answer.

Skipped (exit 0) when no PowerShell is on PATH, and on Windows (the fake
dxr-get is a shell script).

    python3 installer/tests/test_catalog_terms.py
"""
from __future__ import annotations

import base64
import hashlib
import json
import os
import shutil
import stat
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
SCRIPT = HERE.parent / "catalog-terms.ps1"
PWSH = None if os.name == "nt" else shutil.which("pwsh")
NAME = "Acme Depth Runtime"


def answer(data: bytes, encoding: str, **kw) -> dict:
    sha = hashlib.sha256(data).hexdigest()
    a = {"name": NAME, "url": "https://example.invalid/EULA.txt", "sha256": sha, "size": len(data),
         "actual_sha256": sha, "verified": True, "accepted": False,
         "bytes_base64": base64.b64encode(data).decode(), "encoding": encoding,
         "displayable": True, "display_error": None}
    a.update(kw)
    return a


@unittest.skipUnless(PWSH, "no pwsh on PATH (or Windows)")
class TermsTests(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix="dxr-catterms-"))
        self.addCleanup(shutil.rmtree, self.tmp, True)
        self.out = self.tmp / "licence1.txt"

    def run_script(self, ans: dict, code: int = 0, sha: str | None = None, catalog: str = ""):
        (self.tmp / "answer.json").write_text(json.dumps(ans))
        exe = self.tmp / "dxr-get"
        exe.write_text(f'#!/bin/sh\necho "$@" > "{self.tmp}/args.txt"\ncat "{self.tmp}/answer.json"\nexit {code}\n')
        exe.chmod(exe.stat().st_mode | stat.S_IEXEC)
        cmd = [PWSH, "-NoProfile", "-NonInteractive", "-File", str(SCRIPT), "-DxrGet", str(exe), "-Name", NAME,
               "-Sha256", sha if sha is not None else ans["sha256"], "-Out", str(self.out)]
        if catalog:
            cmd += ["-Catalog", catalog]
        p = subprocess.run(cmd, capture_output=True, text=True, timeout=120)
        return p.returncode, p.stdout.strip()

    def test_verified_utf8_text_is_written_with_crlf_as_utf16le(self):
        code, out = self.run_script(answer("Terms\nLine \u00e9\n".encode("utf-8"), "utf-8"))
        self.assertEqual(code, 0, out)
        self.assertTrue(out.startswith("ok|utf-8|"), out)
        self.assertEqual(self.out.read_bytes().decode("utf-16-le"), "Terms\r\nLine \u00e9\r\n")
        self.assertEqual((self.tmp / "args.txt").read_text().split(), ["terms", "Acme", "Depth", "Runtime", "--json"])

    def test_catalog_is_passed_through(self):
        code, out = self.run_script(answer(b"Terms\n", "utf-8"), catalog="/srv/cat.json")
        self.assertEqual(code, 0, out)
        self.assertTrue((self.tmp / "args.txt").read_text().startswith("--catalog /srv/cat.json terms"))

    def test_utf16_with_bom_and_non_ansi_text_is_shown(self):
        data = "\ufeffLicence \u4e2d\u6587\n".encode("utf-16-le")
        code, out = self.run_script(answer(data, "utf-16le"))
        self.assertEqual(code, 0, out)
        self.assertEqual(self.out.read_bytes().decode("utf-16-le"), "Licence \u4e2d\u6587\r\n")

    def test_refusals_write_nothing(self):
        good = b"Terms\n"
        cases = {
            "another hash than listed": (answer(good, "utf-8"), 0, "0" * 64),
            "not verified": (answer(good, "utf-8", verified=False), 21, None),
            "bytes not the named text": (dict(answer(good, "utf-8"), bytes_base64=base64.b64encode(b"Other\n").decode()), 0, None),
            "not displayable": (answer(good, "utf-8", displayable=False, display_error="binary"), 0, None),
            "control character": (answer(b"Terms\x1b[31m\n", "utf-8"), 0, None),
            "invalid utf-8": (answer(b"Terms \xff\n", "utf-8"), 0, None),
            "nonzero exit": (answer(good, "utf-8"), 20, None),
            "another name": (dict(answer(good, "utf-8"), name="Other"), 0, None),
        }
        for why, (ans, code, sha) in cases.items():
            with self.subTest(why):
                rc, out = self.run_script(ans, code, sha)
                self.assertEqual(rc, 2, out)
                self.assertTrue(out.startswith("error|"), out)
                self.assertFalse(self.out.exists(), why)


if __name__ == "__main__":
    sys.exit(0 if unittest.main(exit=False).result.wasSuccessful() else 1)
