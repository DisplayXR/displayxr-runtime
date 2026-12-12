# catalog-terms.ps1 -- get a third-party prerequisite's licence text from the
# DisplayXR Catalog, exactly as the catalog names it, for a licence page: the
# runtime installer's (DxrCatLicencePage in installer/Catalog.nsh) and the
# bundle's (LicencePage in displayxr-installer's DisplayXRBundleInstaller.nsi).
# One script, the same in both repos (here with -Catalog, for /CATALOG=): keep
# them in step.
#
# Rule (displayxr-runtime docs/specs/runtime/dxr-get.md, "Third-party licence
# acceptance"): what a person reads is exactly what is accepted. So the text
# comes only from `dxr-get terms <name> --json`, which fetches it and checks it
# against the catalog's hash, and this script checks it again itself:
#   - dxr-get says verified and displayable, and exits 0;
#   - the hash dxr-get reports is the hash the caller will accept (-Sha256, from
#     the same catalog's listing);
#   - the SHA-256 of the bytes it returns is that hash;
#   - the bytes decode strictly in the encoding dxr-get found (UTF-8 with or
#     without its BOM, UTF-16 LE / BE with its BOM; invalid sequences and
#     unpaired surrogates refuse), and hold no character a screen does not show
#     as itself (C0 controls other than TAB, LF, CR and FF; DEL; U+0080..U+009F).
# Anything else: no text, and the page offers nothing to accept (fail closed).
# The text is never fetched any other way.
#
# In:  -DxrGet  full path to dxr-get.exe
#      -Name    the prerequisite's name, as the catalog has it
#      -Sha256  the hash the caller would pass as --accept-license "<name>=<sha>"
#      -Catalog optional: the catalog URL or file to ask (dxr-get --catalog)
#      -Out     file to write the decoded text to (UTF-16 LE, no BOM, CRLF line
#               ends: what a Windows edit control shows; the line ends are the
#               only change, and only on screen - the hash is over the bytes)
# Out: one line, "ok|<encoding>|<characters>" (exit 0) or "error|<why>" (exit 2).

param(
    [Parameter(Mandatory = $true)][string]$DxrGet,
    [Parameter(Mandatory = $true)][string]$Name,
    [Parameter(Mandatory = $true)][string]$Sha256,
    [Parameter(Mandatory = $true)][string]$Out,
    [string]$Catalog = ""
)

function Out-Error([string]$Why) {
    $Why = ($Why -replace '[\r\n|]+', ' ').Trim()
    if ($Why.Length -gt 300) { $Why = $Why.Substring(0, 300) }
    Write-Output ('error|' + $Why)
    exit 2
}

try {
    $ErrorActionPreference = 'Stop'
    $Sha256 = $Sha256.ToLowerInvariant()
    if ($Sha256 -notmatch '^[0-9a-f]{64}$') { Out-Error 'the catalog names no hash for this licence' }
    if (Test-Path -LiteralPath $Out) { Remove-Item -LiteralPath $Out -Force }

    $ErrorActionPreference = 'SilentlyContinue'
    $dxrArgs = @()
    if ($Catalog) { $dxrArgs += @('--catalog', $Catalog) }
    $dxrArgs += @('terms', $Name, '--json')
    $o = & $DxrGet @dxrArgs 2>$null | Out-String
    $x = $LASTEXITCODE
    $ErrorActionPreference = 'Stop'
    $j = $null
    try { $j = $o | ConvertFrom-Json } catch { $j = $null }
    if (-not $j -or $j -is [array]) { Out-Error ("dxr-get terms gave no JSON document (exit $x)") }
    if ([string]$j.name -ne $Name) { Out-Error ("dxr-get terms answered for another prerequisite (exit $x)") }
    if (([string]$j.sha256).ToLowerInvariant() -ne $Sha256) {
        Out-Error 'the catalog now names another text for this licence than the one listed a moment ago'
    }
    if ($j.verified -ne $true) {
        Out-Error ("the published licence text is not the text the catalog names, or could not be fetched (dxr-get exit $x)")
    }
    if ($j.displayable -ne $true) { Out-Error ('the licence text cannot be shown exactly: ' + [string]$j.display_error) }
    if ($x -ne 0) { Out-Error ("dxr-get terms exit $x") }

    $bytes = [Convert]::FromBase64String([string]$j.bytes_base64)
    $sha = [System.Security.Cryptography.SHA256]::Create()
    $h = (($sha.ComputeHash($bytes) | ForEach-Object { $_.ToString('x2') }) -join '')
    if ($h -ne $Sha256) { Out-Error 'the bytes received are not the text the catalog names' }

    $enc = [string]$j.encoding
    $skip = 0
    switch ($enc) {
        'utf-8' {
            $d = New-Object System.Text.UTF8Encoding($false, $true)
        }
        'utf-8-bom' {
            if ($bytes.Length -lt 3 -or $bytes[0] -ne 0xEF -or $bytes[1] -ne 0xBB -or $bytes[2] -ne 0xBF) { Out-Error 'utf-8-bom text without its BOM' }
            $d = New-Object System.Text.UTF8Encoding($false, $true); $skip = 3
        }
        'utf-16le' {
            if ($bytes.Length -lt 2 -or $bytes[0] -ne 0xFF -or $bytes[1] -ne 0xFE) { Out-Error 'utf-16le text without its BOM' }
            $d = New-Object System.Text.UnicodeEncoding($false, $false, $true); $skip = 2
        }
        'utf-16be' {
            if ($bytes.Length -lt 2 -or $bytes[0] -ne 0xFE -or $bytes[1] -ne 0xFF) { Out-Error 'utf-16be text without its BOM' }
            $d = New-Object System.Text.UnicodeEncoding($true, $false, $true); $skip = 2
        }
        default { Out-Error ("unknown text encoding '$enc'") }
    }
    if ((($bytes.Length - $skip) % 2) -ne 0 -and $enc -like 'utf-16*') { Out-Error 'utf-16 text of odd length' }
    try {
        $text = $d.GetString($bytes, $skip, $bytes.Length - $skip)
    } catch {
        Out-Error ("the text is not valid $enc")
    }
    if ($enc -eq 'utf-8' -and $text.Length -gt 0 -and $text[0] -eq [char]0xFEFF) { Out-Error 'utf-8 text that starts with a BOM' }
    foreach ($c in $text.ToCharArray()) {
        $n = [int]$c
        if (($n -lt 0x20 -and $n -ne 9 -and $n -ne 10 -and $n -ne 13 -and $n -ne 12) -or $n -eq 0x7F -or ($n -ge 0x80 -and $n -le 0x9F)) {
            Out-Error ('the text holds a control character (U+' + $n.ToString('X4') + ') a screen does not show as itself')
        }
    }
    if ($text.Trim().Length -eq 0) { Out-Error 'the licence text is empty' }

    $shown = (($text -replace "`r`n", "`n") -replace "`r", "`n") -replace "`n", "`r`n"
    [System.IO.File]::WriteAllText($Out, $shown, (New-Object System.Text.UnicodeEncoding($false, $false)))
    Write-Output ('ok|' + $enc + '|' + $text.Length)
    exit 0
} catch {
    Out-Error ('the licence text could not be read: ' + $_.Exception.Message)
}
