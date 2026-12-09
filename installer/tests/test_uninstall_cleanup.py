#!/usr/bin/env python3
"""Static checks on what the runtime UNINSTALLER removes (clean-box uninstall).

A clean-box regression found HKLM\\Software\\DisplayXR still holding the
catalog receipts, the provenance allowlist, the catalog anti-rollback serial
and an empty WorkspaceControllers key after everything was uninstalled, plus
empty folders under Program Files\\DisplayXR and ProgramData\\DisplayXR. A box
in that state reads as "installed" to later detection.

These checks pin the fix and its limits:

- the uninstall section removes Trust, Update and Catalog and dxr-get's
  download cache;
- none of that cleanup is reachable from an install (an upgrade installs over
  the old files and never runs Uninstall.exe), so an update keeps them;
- recursive deletes are limited to folders the runtime alone owns: never the
  conversion model store, never the shared Program Files / ProgramData roots;
- other products' keys (Dimenco, LeiaInc, Khronos beyond our own values) are
  never deleted, and the DisplayXR root goes only when empty;
- the wait for the workspace-controller cascade is bounded.

They read installer/DisplayXRInstaller.nsi as text. No NSIS and no Windows.

    python3 installer/tests/test_uninstall_cleanup.py
"""
from __future__ import annotations

import re
import sys
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
NSI = HERE.parent / "DisplayXRInstaller.nsi"

# Recursive deletes the uninstaller may do: folders nothing but the runtime
# writes. Anything else must be a plain (empty-only) RMDir.
ALLOWED_RMDIR_R = {
    r"$INSTDIR\plugins\sim-conversion-blobs",
    r"$DxrProgramData\DisplayXR\Downloads",
}

# Keys the uninstaller must remove outright (clean box).
REMOVED_KEYS = ("Trust", "Update", "Catalog")


def code_lines(text: str):
    for no, line in enumerate(text.splitlines(), 1):
        stripped = line.strip()
        if not stripped or stripped.startswith(";"):
            continue
        yield no, stripped


def block(text: str, start: re.Pattern, end: str) -> str:
    m = start.search(text)
    if not m:
        raise AssertionError(f"{start.pattern} not found in {NSI.name}")
    stop = text.find(end, m.end())
    if stop < 0:
        raise AssertionError(f"no {end} after {start.pattern}")
    return text[m.start():stop]


class UninstallCleanup(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.text = NSI.read_text(encoding="utf-8", errors="replace")
        cls.uninstall = block(cls.text, re.compile(r'^Section "Uninstall"', re.M), "SectionEnd")
        # Everything an install runs: the text with the uninstall section and
        # every un.* function cut out.
        install = cls.text.replace(cls.uninstall, "")
        install = re.sub(r"^Function un\..*?^FunctionEnd", "", install, flags=re.S | re.M)
        # The allowlist purge macro is inserted for both prefixes; its body
        # only deletes the runtime installer's own allowlist rows.
        cls.install = install

    def test_removes_machine_state_with_no_runtime_behind_it(self):
        for key in REMOVED_KEYS:
            pat = re.compile(r'^DeleteRegKey HKLM "Software\\DisplayXR\\' + key + r'"$')
            self.assertTrue(
                any(pat.match(line) for _, line in code_lines(self.uninstall)),
                f'the uninstall section must DeleteRegKey HKLM "Software\\DisplayXR\\{key}"',
            )
        self.assertIn(r'RMDir /r "$DxrProgramData\DisplayXR\Downloads"', self.uninstall)
        self.assertIn("Call un.DxrPruneOrphanControllers", self.uninstall)
        for root in (r'"$INSTDIR"', r'"$PROGRAMFILES64\DisplayXR"', r'"$DxrProgramData\DisplayXR"'):
            self.assertRegex(
                self.uninstall,
                r"Push " + re.escape(root) + r"\s*\n\s*Call un\.DxrPruneEmptyDirs",
                f"{root} must be pruned of empty folders",
            )

    def test_install_never_runs_the_cleanup(self):
        for no, line in code_lines(self.install):
            for key in REMOVED_KEYS:
                self.assertNotRegex(
                    line,
                    r'^DeleteRegKey\b.*"Software\\DisplayXR\\' + key + r'"',
                    f"line {no}: an install/upgrade must not delete {key}",
                )
            if line.startswith("RMDir"):
                self.assertNotIn("Downloads", line, f"line {no}: an install must keep the download cache")
            self.assertNotRegex(line, r"^Exec(Wait)?\b.*Uninstall\.exe", f"line {no}: an install must not run the uninstaller")
            self.assertNotIn("DxrPruneOrphanControllers", line, f"line {no}")
            self.assertNotIn("DxrPruneEmptyDirs", line, f"line {no}")

    def test_recursive_deletes_are_runtime_owned_only(self):
        for no, line in code_lines(self.uninstall):
            m = re.match(r'^RMDir\s+(/r\b|/REBOOTOK\s+/r\b|/r\s+/REBOOTOK\b)\s*"([^"]+)"', line, re.I)
            if m:
                self.assertIn(m.group(2), ALLOWED_RMDIR_R, f"uninstall line: {line}")
        prune = block(self.text, re.compile(r"^Function un\.DxrPruneEmptyDirs", re.M), "FunctionEnd")
        self.assertNotRegex(prune, r"RMDir\s+/r", "un.DxrPruneEmptyDirs must only remove empty folders")
        self.assertRegex(prune, r"\$DxrPruneDepth <= \d+", "the empty-folder prune must be depth-bounded")

    def test_model_store_is_kept(self):
        for no, line in code_lines(self.uninstall):
            if line.startswith(("RMDir", "Delete ")):
                self.assertNotIn("Models", line, f"the conversion model store must survive: {line}")
                self.assertNotRegex(line, r'\$R2\\(\*|blobs|packs)', f"the model store must survive: {line}")

    def test_third_party_and_root_keys(self):
        for no, line in code_lines(self.uninstall):
            if not line.startswith(("DeleteRegKey", "DeleteRegValue")):
                continue
            self.assertNotRegex(line, r"Dimenco|LeiaInc", f"never touch a vendor's own key: {line}")
            if re.search(r'"Software\\DisplayXR"', line):
                self.assertIn("/ifempty", line, f"the DisplayXR root goes only when empty: {line}")
            if "Khronos" in line and line.startswith("DeleteRegKey"):
                self.assertIn("/ifempty", line, f"a Khronos key may only be dropped when empty: {line}")

    def test_cascade_wait_is_bounded(self):
        m = re.search(r"cascade_wait_loop:(.*?)cascade_wait_done:", self.uninstall, re.S)
        self.assertIsNotNone(m, "the workspace-controller cascade must wait for the registrations to go")
        self.assertRegex(m.group(1), r"IntCmp \$R8 \d+ cascade_wait_done", "the cascade wait must be bounded")
        self.assertRegex(m.group(1), r"Sleep \d+")


if __name__ == "__main__":
    sys.exit(0 if unittest.main(exit=False, verbosity=2).result.wasSuccessful() else 1)
