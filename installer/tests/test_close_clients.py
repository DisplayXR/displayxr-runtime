#!/usr/bin/env python3
"""The runtime installer's "closing DisplayXR clients" sweep (close-clients.ps1).

The sweep ends every process under the runtime's directory before the client
DLL is replaced. It used to end the program that had started the installer as
well: `dxr-get install runtime`, run from the installed runtime, starts the
installer with /S /NOSTART and starts the service itself once the installer
returns. The sweep ended dxr-get (exit -1) and the installer went on, so the
update finished with the service stopped.

These tests run installer/close-clients.ps1 under PowerShell (`pwsh`) with
Get-CimInstance and Stop-Process replaced by fakes: a made-up process table
in, the PIDs it ends out. No Windows and no real process is touched. Plus
static checks that the installer runs the script and makes room for a running
dxr-get.exe before it writes the new one.

    python3 installer/tests/test_close_clients.py
"""
from __future__ import annotations

import json
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
INSTALLER = HERE.parent
SCRIPT = INSTALLER / "close-clients.ps1"
NSI = INSTALLER / "DisplayXRInstaller.nsi"

PWSH = None if os.name == "nt" else shutil.which("pwsh")

RT = r"C:\Program Files\DisplayXR\Runtime"
BROWSER = r"C:\Program Files\DisplayXR\Browser"
TEMP = r"C:\Users\tester\AppData\Local\Temp"

# The fakes. Functions win over cmdlets of the same name, and the script runs
# in a child scope of this one, so it sees them. $SELF stands for the sweep's
# own PowerShell process, whose real PID is only known in there.
HARNESS = r"""
param([string]$Table, [string]$Script, [string]$InstDir, [string]$BrowserRoot, [string]$StepLog)
$rows = Get-Content -Raw $Table | ConvertFrom-Json
$global:FakeProcs = @(foreach ($r in $rows) {
	$id = if ($r.pid -eq 'SELF') { $PID } else { [uint32]$r.pid }
	$parent = if ($r.parent -eq 'SELF') { $PID } else { [uint32]$r.parent }
	[pscustomobject]@{
		ProcessId = $id; ParentProcessId = $parent; Name = $r.name
		ExecutablePath = $r.path; CommandLine = $r.cmd
		CreationDate = [datetime]'2026-12-20T00:00:00' + [timespan]::FromSeconds([double]$r.t)
	}
})
$global:Ended = New-Object System.Collections.Generic.List[uint32]
function Get-CimInstance { param([string]$ClassName) $global:FakeProcs }
function Stop-Process {
	param([uint32]$Id, [switch]$Force, [switch]$PassThru)
	$global:Ended.Add($Id)
	if ($PassThru) { [pscustomobject]@{ Id = $Id } }
}
$a = @{ InstDir = $InstDir }
if ($BrowserRoot) { $a.BrowserRoot = $BrowserRoot }
if ($StepLog) { $a.StepLog = $StepLog }
$out = @(& $Script @a)
[pscustomobject]@{ ended = @($global:Ended); out = $out } | ConvertTo-Json -Compress
"""


def proc(pid, parent, path, t, cmd=None, name=None):
    return {
        "pid": pid,
        "parent": parent,
        "path": path,
        "cmd": cmd if cmd is not None else (f'"{path}"' if path else None),
        "name": name or (path.rsplit("\\", 1)[-1] if path else "?"),
        "t": t,
    }


def chain_to_self(installer_parent):
    """The installer (pid 40, from %TEMP%) and the sweep's PowerShell under it."""
    return [
        proc(40, installer_parent, TEMP + r"\dxr-get\DisplayXRSetup-2.76.9.exe", 40),
        proc("SELF", 40, r"C:\Windows\SysWOW64\WindowsPowerShell\v1.0\powershell.exe", 41),
    ]


@unittest.skipUnless(PWSH, "no pwsh on PATH (or Windows)")
class Sweep(unittest.TestCase):
    def run_sweep(self, table, instdir=RT, browser=BROWSER, steplog=None):
        """steplog: a pre-existing step-log text, or None to pass no -StepLog.
        With one, returns the file's lines after the sweep as a third value."""
        with tempfile.TemporaryDirectory() as d:
            tab = Path(d) / "procs.json"
            tab.write_text(json.dumps(table), encoding="utf-8")
            harness = Path(d) / "harness.ps1"
            harness.write_text(HARNESS, encoding="utf-8")
            args = [PWSH, "-NoProfile", "-NonInteractive", "-File", str(harness),
                    "-Table", str(tab), "-Script", str(SCRIPT), "-InstDir", instdir,
                    "-BrowserRoot", browser]
            log = Path(d) / "install-steps.log"
            if steplog is not None:
                log.write_bytes(steplog.encode("ascii"))
                args += ["-StepLog", str(log)]
            r = subprocess.run(args, capture_output=True, text=True, timeout=120)
            log_lines = log.read_bytes().decode("ascii").split("\r\n") if steplog is not None else None
        self.assertEqual(r.returncode, 0, r.stderr)
        res = json.loads(r.stdout.strip().splitlines()[-1])
        ended = res["ended"]
        ended = sorted(ended if isinstance(ended, list) else [ended])
        out = res["out"]
        out = out if isinstance(out, list) else [out]
        if steplog is not None:
            return ended, out, log_lines
        return ended, out

    def common(self):
        """Processes the sweep must end, or leave alone, whoever started it."""
        return [
            proc(10, 4, r"C:\Windows\explorer.exe", 10),
            proc(50, 10, RT + r"\displayxr-cli.exe", 50),                  # ours, not an ancestor: ended
            proc(60, 10, BROWSER + r"\chrome.exe", 60),                     # the DisplayXR Browser: ended
            proc(70, 80, r"C:\Program Files\Google\Chrome\Application\chrome.exe", 70,
                 cmd="chrome.exe --type=utility --utility-sub-type=device.mojom.XRDeviceService"),  # ended
            proc(80, 10, r"C:\Program Files\Google\Chrome\Application\chrome.exe", 69),  # user's Chrome: kept
            proc(90, 10, r"C:\Program Files\DisplayXR\Runtime2\other.exe", 90),  # sibling dir: kept
        ]

    def test_dxr_get_that_started_the_installer_is_spared(self):
        # cmd.exe -> dxr-get.exe (installed runtime) -> installer -> sweep
        table = self.common() + [
            proc(20, 10, r"C:\Windows\System32\cmd.exe", 20),
            proc(30, 20, RT + r"\dxr-get.exe", 30),
        ] + chain_to_self(30)
        ended, out = self.run_sweep(table)
        self.assertEqual(ended, [50, 60, 70])
        self.assertTrue(any("kept" in l and "dxr-get.exe" in l and "pid 30" in l for l in out), out)

    def test_whole_ancestor_chain_is_spared(self):
        # Dashboard -> dxr-get -> installer: both of ours, both spared.
        table = self.common() + [
            proc(25, 10, RT + r"\displayxr-dashboard.exe", 25),
            proc(30, 25, RT + r"\dxr-get.exe", 30),
        ] + chain_to_self(30)
        ended, _ = self.run_sweep(table)
        self.assertEqual(ended, [50, 60, 70])

    def test_installer_started_from_elsewhere_ends_every_client(self):
        # The bundle or a double-click: nothing under the roots is an ancestor.
        table = self.common() + [
            proc(30, 10, RT + r"\dxr-get.exe", 30),   # a dxr-get that did NOT start us
            proc(35, 10, TEMP + r"\DisplayXRBundle.exe", 35),
        ] + chain_to_self(35)
        ended, _ = self.run_sweep(table)
        self.assertEqual(ended, [30, 50, 60, 70])

    def test_reused_parent_pid_is_not_an_ancestor(self):
        # The installer's parent exited and its PID now names a later process
        # under the runtime: created after its "child", so it is not spared.
        table = self.common() + [
            proc(30, 10, RT + r"\dxr-get.exe", 45),
        ] + chain_to_self(30)
        ended, _ = self.run_sweep(table)
        self.assertEqual(ended, [30, 50, 60, 70])

    def test_root_match_ignores_case_and_trailing_backslash(self):
        table = self.common() + [
            proc(30, 10, RT.lower() + r"\DXR-GET.EXE", 30),
        ] + chain_to_self(10)
        ended, _ = self.run_sweep(table, instdir=RT + "\\")
        self.assertEqual(ended, [30, 50, 60, 70])

    def test_decisions_reach_the_step_log(self):
        # A silent install (/S, as dxr-get runs it) keeps no install.log
        # details, so each kept / ended line is appended to install-steps.log
        # too: timestamped like DxrStepLog, one CRLF line per process, after
        # what the installer had already written.
        table = self.common() + [
            proc(20, 10, r"C:\Windows\System32\cmd.exe", 20),
            proc(30, 20, RT + r"\dxr-get.exe", 30),
        ] + chain_to_self(30)
        before = "2026-12-20 10:00:00 runtime: closing DisplayXR clients\r\n"
        ended, out, lines = self.run_sweep(table, steplog=before)
        self.assertEqual(ended, [50, 60, 70])
        self.assertEqual(lines[0], before[:-2])
        self.assertEqual(lines[-1], "")  # ends with CRLF
        body = lines[1:-1]
        self.assertEqual(len(body), len(out))  # one per process, nothing else
        for line, printed in zip(body, out):
            self.assertRegex(line, r"^\d{4}-\d\d-\d\d \d\d:\d\d:\d\d runtime: ")
            self.assertEqual(line[20:], printed)
        self.assertTrue(any(l.endswith(r"\dxr-get.exe (pid 30): it started this installer")
                            and "runtime: kept " in l for l in body), body)
        self.assertEqual(sorted(l.split("(pid ")[1] for l in body if "runtime: ended " in l),
                         ["50)", "60)", "70)"])

    def test_without_browser_root(self):
        table = self.common() + chain_to_self(10)
        ended, _ = self.run_sweep(table, browser="")
        self.assertEqual(ended, [50, 70])


class InstallerWiring(unittest.TestCase):
    """Static: the installer runs the script and replaces a running dxr-get.exe."""

    def nsi(self) -> str:
        return NSI.read_text(encoding="utf-8")

    def test_sweep_runs_the_script_bounded(self):
        body = self.nsi().split("Function CloseRuntimeClients", 1)[1].split("FunctionEnd", 1)[0]
        self.assertIn(r'File "/oname=$PLUGINSDIR\close-clients.ps1"', body)
        calls = [l for l in body.splitlines() if "nsExec::" in l and "close-clients.ps1" in l]
        self.assertEqual(len(calls), 1)
        self.assertIn("/TIMEOUT=", calls[0])
        self.assertIn('-InstDir "$INSTDIR"', calls[0])
        self.assertIn(r'-StepLog "$INSTDIR\install-steps.log"', calls[0])
        code = [l for l in body.splitlines() if not l.lstrip().startswith(";")]
        self.assertFalse([l for l in code if "Stop-Process" in l], "the sweep belongs in close-clients.ps1")

    def test_running_tools_are_moved_aside_before_they_are_written(self):
        text = self.nsi()
        self.assertIn("Function DxrMoveAsideRunning", text)
        for exe in ("dxr-get.exe", "displayxr-cli.exe", "displayxr-dashboard.exe"):
            aside = text.index(f'!insertmacro DXR_MOVE_ASIDE_RUNNING "{exe}"')
            write = text.index(f'File /nonfatal "${{BIN_DIR}}\\{exe}"')
            self.assertLess(aside, write, exe)
        # A silent install keeps no details: the decision goes to the step log.
        body = text.split("Function DxrMoveAsideRunning", 1)[1].split("FunctionEnd", 1)[0]
        self.assertIn('Push "runtime: $0 is running; moved it to $0.old so the new one can be written."', body)
        self.assertGreaterEqual(body.count("Call DxrStepLog"), 2)
        uninstall = text.split('Section "Uninstall"', 1)[1]
        self.assertIn(r'Delete "$INSTDIR\*.exe.old"', uninstall)

    def test_script_is_ascii(self):
        # Windows PowerShell 5.1 reads a BOM-less script as the ANSI code page.
        SCRIPT.read_bytes().decode("ascii")


if __name__ == "__main__":
    if not PWSH:
        print("SKIP (pwsh tests): no pwsh on PATH (or running on Windows)")
    sys.exit(0 if unittest.main(exit=False).result.wasSuccessful() else 1)
