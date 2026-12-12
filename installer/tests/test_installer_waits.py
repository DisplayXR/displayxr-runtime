#!/usr/bin/env python3
"""Static checks on the runtime installer's waits on other programs (#2841).

The interactive installer was found on the install step with Back, Next and
Cancel all disabled after its catalog components had been installed: the
install thread never finished, so the wizard never moved on. NSIS leaves that
state only when every section returns, so every wait on another program in an
install section must be bounded, and its "timeout" answer must be reported
instead of being taken as an exit code.

These checks read installer/DisplayXRInstaller.nsi, installer/Catalog.nsh and
src/xrt/targets/get/get_os_win.c (the Windows engine's child wait, which
the installer runs) as text. No NSIS and no Windows needed.

    python3 installer/tests/test_installer_waits.py
"""
from __future__ import annotations

import re
import sys
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
INSTALLER = HERE.parent
ROOT = INSTALLER.parent
NSI = INSTALLER / "DisplayXRInstaller.nsi"
CATALOG = INSTALLER / "Catalog.nsh"
# The Windows half of dxr-get holds the child wait since the Linux engine (ADR-064 step 5).
GET_MAIN = ROOT / "src" / "xrt" / "targets" / "get" / "get_os_win.c"

# Programs that download or can block on the network / WMI. A call to one of
# these from an nsExec without /TIMEOUT can hold the install page forever.
SLOW = re.compile(r"(dxr-get|\$DxrCatExe|\$R1 install|conv models fetch|powershell)", re.IGNORECASE)
NSEXEC = re.compile(r"^\s*nsExec::(Exec|ExecToLog|ExecToStack)\b(.*)$")


def nsexec_lines(path: Path):
    for no, line in enumerate(path.read_text(encoding="utf-8", errors="replace").splitlines(), 1):
        if line.lstrip().startswith(";"):
            continue
        m = NSEXEC.match(line)
        if m:
            yield no, m.group(2)


def define(path: Path, name: str) -> int:
    text = path.read_text(encoding="utf-8", errors="replace")
    m = re.search(r"^\s*!define\s+" + re.escape(name) + r"\s+(\d+)\s*$", text, re.MULTILINE)
    if not m:
        raise AssertionError(f"{name} is not defined in {path.name}")
    return int(m.group(1))


def c_define_ms(path: Path, name: str) -> int:
    text = path.read_text(encoding="utf-8", errors="replace")
    m = re.search(r"#define\s+" + re.escape(name) + r"\s+\(([\du\s\*]+)\)", text)
    if not m:
        raise AssertionError(f"{name} is not defined in {path.name}")
    value = 1
    for factor in m.group(1).replace("u", "").split("*"):
        value *= int(factor)
    return value


class InstallerWaits(unittest.TestCase):
    def test_slow_calls_are_bounded(self):
        unbounded = []
        for path in (NSI, CATALOG):
            for no, rest in nsexec_lines(path):
                if SLOW.search(rest) and "/TIMEOUT=" not in rest:
                    unbounded.append(f"{path.name}:{no}: nsExec{rest.strip()[:100]}")
        self.assertEqual(unbounded, [], "nsExec calls that can block forever:\n" + "\n".join(unbounded))

    def test_dxr_get_timeout_is_reported(self):
        text = CATALOG.read_text(encoding="utf-8")
        for fn in ("DxrCatInstallOne", "DxrCatInstallDefault"):
            body = text.split(f"Function {fn}", 1)[1].split("FunctionEnd", 1)[0]
            self.assertIn("/TIMEOUT=${DXR_CAT_SILENCE_MS}", body, fn)
            self.assertIn('$R3 == "timeout"', body, f"{fn} must report nsExec's timeout answer")
            self.assertIn('$R3 == "error"', body, f"{fn} must report nsExec's error answer")
            self.assertIn("Call DxrStepLog", body, f"{fn} must record the step it is waiting on")

    def test_heartbeat_is_shorter_than_the_silence_limit(self):
        # dxr-get is silent while a component's /S installer runs; its heartbeat
        # is what keeps nsExec's no-output timeout from ending a live install.
        heartbeat = c_define_ms(GET_MAIN, "CHILD_HEARTBEAT_MS")
        silence = define(CATALOG, "DXR_CAT_SILENCE_MS")
        self.assertLess(heartbeat * 4, silence, (heartbeat, silence))
        self.assertIn("is still running (%u s)", GET_MAIN.read_text(encoding="utf-8"))

    def test_step_log_exists_and_is_removed(self):
        text = NSI.read_text(encoding="utf-8")
        self.assertIn("Function DxrStepLog", text)
        self.assertIn('Delete "$INSTDIR\\install-steps.log"', text.split('Section "Uninstall"', 1)[1])


class InstallerLicences(unittest.TestCase):
    """Third-party licence acceptance (dxr-get.md, "Third-party licence
    acceptance"): static checks that the acceptance mechanism stays in the
    installer. dxr-get is the judge (exit 44); these check the installer hands
    it only what was accepted and reports its refusal."""

    def body(self, fn: str) -> str:
        text = CATALOG.read_text(encoding="utf-8")
        return text.split(f"Function {fn}\n", 1)[1].split("FunctionEnd", 1)[0]

    def test_every_install_call_passes_acceptance_and_front_end(self):
        for fn in ("DxrCatInstallOne", "DxrCatInstallDefault"):
            calls = [l for l in self.body(fn).splitlines() if "nsExec::" in l and " install " in l]
            self.assertEqual(len(calls), 1, fn)
            self.assertIn("--front-end installer$DxrCatAccept", calls[0], fn)

    def test_exit_44_is_reported_as_licence_not_accepted(self):
        for fn in ("DxrCatInstallOne", "DxrCatInstallDefault"):
            b = self.body(fn)
            self.assertIn("$R3 == 44", b, fn)
            self.assertIn("licence not accepted", b, fn)

    def test_licence_page_boxes_start_unchecked_and_page_is_wired(self):
        page = self.body("DxrCatLicencePage")
        self.assertIn("${NSD_CreateCheckbox}", page)
        self.assertIn("${NSD_Uncheck}", page)
        self.assertNotIn("${NSD_Check} ", page)
        # fail closed: the box is disabled unless the verified text is in view
        self.assertIn("EnableWindow $DxrCatLicChk 0", page)
        self.assertIn("user32::SendMessageW(p r9, i 0x000C", page)  # WM_SETTEXT of the whole text
        self.assertIn('StrCpy $DxrCatAccept ""', self.body("DxrCatLicenceChoose"))  # the pages decide
        text = CATALOG.read_text(encoding="utf-8")
        leave = text.split("Function DxrCatLicLeave${N}\n", 1)[1].split("FunctionEnd", 1)[0]
        self.assertIn("${BST_CHECKED}", leave)
        self.assertIn('$1 == "ok"', leave)  # ticked AND the text was shown
        for n in range(1, 5):
            self.assertIn(f"Page custom DxrCatLicPre{n} DxrCatLicLeave{n}", text)
        nsi = NSI.read_text(encoding="utf-8")
        comp = nsi.index("!insertmacro MUI_PAGE_COMPONENTS")
        self.assertLess(comp, nsi.index("!insertmacro DXR_CATALOG_LICENCE_PAGE"))
        self.assertLess(nsi.index("!insertmacro DXR_CATALOG_LICENCE_PAGE"), nsi.index("!insertmacro MUI_PAGE_INSTFILES"))

    def test_licence_text_comes_only_from_dxr_get_terms_and_is_rechecked(self):
        fetch = self.body("DxrCatLicenceFetch")
        self.assertIn("catalog-terms.ps1", fetch)
        self.assertIn("/TIMEOUT=", fetch)
        terms = (CATALOG.parent / "catalog-terms.ps1").read_text(encoding="utf-8")
        self.assertIn("terms', $Name, '--json'", terms)
        self.assertIn("ComputeHash($bytes)", terms)
        self.assertIn("$j.verified -ne $true", terms)

    def test_silent_switch_is_read(self):
        self.assertIn('"/ACCEPT_LICENSES="', self.body("DxrCatInit"))


if __name__ == "__main__":
    sys.exit(0 if unittest.main(exit=False).result.wasSuccessful() else 1)
