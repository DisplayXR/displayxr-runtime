# close-clients.ps1 -- the runtime installer's "closing DisplayXR clients" sweep.
#
# Called by CloseRuntimeClients in DisplayXRInstaller.nsi, from $PLUGINSDIR:
#
#   powershell -NoProfile -NonInteractive -ExecutionPolicy Bypass -File close-clients.ps1
#              -InstDir <runtime dir> [-BrowserRoot <browser dir>]
#              [-StepLog <path of install-steps.log>]
#
# Ends every process that could hold DisplayXRClient.dll mapped:
#   - a process whose executable is under one of the roots (the runtime's
#     directory, the DisplayXR Browser's registered root). Path-scoped on
#     purpose: the browser's process is named chrome.exe, and a name match
#     would end the user's own Google Chrome;
#   - any Chromium browser's WebXR device service (#1733), matched on its
#     exact command-line token. It loads the active OpenXR runtime and keeps
#     the client DLL mapped after the WebXR page is gone; the browser respawns
#     it on demand, so ending it costs at most a live WebXR session.
#
# EXCEPT the chain of processes that started this installer: this script, the
# installer, and the installer's parent, grandparent, ... A program that runs
# the installer from the runtime's own directory -- dxr-get.exe for
# `dxr-get install runtime`, which runs it with /S /NOSTART and starts the
# service itself when it returns -- is under $INSTDIR, and ending it ends the
# update with exit -1 (Stop-Process ends a process with code -1) while the
# installer goes on, so nobody starts the service. The installer replaces such
# a running program by moving it aside (DxrMoveAsideRunning), and a spared
# process that really maps DisplayXRClient.dll is still caught by the
# ClientDllWritable check that follows.
#
# Win32_Process (CIM), NOT Get-Process().Path: the installer is 32-bit, its
# PowerShell is the 32-bit one, and a 32-bit process cannot read the module
# list of a 64-bit one, so .Path is empty for every 64-bit process and the
# sweep would end nothing. WMI is bitness-agnostic.
#
# Prints one line per process it ends or spares, for install.log, and appends
# the same line, timestamped like DxrStepLog's, to -StepLog when it is given.
# install.log is the installer's details list, and a silent install (/S, the
# way dxr-get runs it) keeps no details, so install-steps.log is the only
# record of which process was spared or ended in exactly the case this sweep
# was changed for. One line per process, so the file stays bounded.

param(
	[string]$InstDir = '',
	[string]$BrowserRoot = '',
	[string]$StepLog = ''
)

$ErrorActionPreference = 'SilentlyContinue'

# ANSI, like the installer's own FileWrite (the installer is not Unicode NSIS).
function Out-Line([string]$text) {
	Write-Output $text
	if ($StepLog) {
		try {
			$stamp = (Get-Date).ToString('yyyy-MM-dd HH:mm:ss')
			[System.IO.File]::AppendAllText($StepLog, "$stamp $text`r`n", [System.Text.Encoding]::Default)
		} catch {}
	}
}

$roots = @($InstDir, $BrowserRoot) | Where-Object { $_ } | ForEach-Object { $_.TrimEnd('\') }
$procs = @(Get-CimInstance Win32_Process)

$byId = @{}
foreach ($p in $procs) {
	$byId[[uint32]$p.ProcessId] = $p
}

# The ancestor chain. A parent PID can outlive its process and be reused by an
# unrelated one; a "parent" created after its child is such a reuse, and the
# walk stops there rather than spare a stranger.
$keep = @{}
$id = [uint32]$PID
for ($i = 0; $i -lt 64; $i++) {
	if ($keep.ContainsKey($id)) { break }
	$keep[$id] = $true
	$cur = $byId[$id]
	if (-not $cur) { break }
	$parentId = [uint32]$cur.ParentProcessId
	$parent = $byId[$parentId]
	if (-not $parent) { break }
	if ($cur.CreationDate -and $parent.CreationDate -and $parent.CreationDate -gt $cur.CreationDate) { break }
	$id = $parentId
}

function Test-UnderRoot([string]$path) {
	if (-not $path) { return $false }
	foreach ($r in $roots) {
		if ($path.StartsWith($r + '\', [System.StringComparison]::OrdinalIgnoreCase)) { return $true }
	}
	return $false
}

foreach ($p in $procs) {
	$e = $p.ExecutablePath
	$c = $p.CommandLine
	$underRoot = Test-UnderRoot $e
	$xrService = $c -and $c.Contains('--utility-sub-type=device.mojom.XRDeviceService')
	if (-not ($underRoot -or $xrService)) { continue }
	$pidOf = [uint32]$p.ProcessId
	if ($keep.ContainsKey($pidOf)) {
		Out-Line "runtime: kept $e (pid $pidOf): it started this installer"
		continue
	}
	if (Stop-Process -Id $pidOf -Force -PassThru) {
		Out-Line "runtime: ended $($p.Name) (pid $pidOf)"
	} else {
		Out-Line "runtime: could not end $($p.Name) (pid $pidOf)"
	}
}
