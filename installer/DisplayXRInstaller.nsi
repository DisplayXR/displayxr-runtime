; DisplayXR Windows Installer Script
; Copyright 2024-2026, DisplayXR
; SPDX-License-Identifier: BSL-1.0

;--------------------------------
; Build-time definitions (passed from CMake)
; VERSION, VERSION_LABEL, VERSION_MAJOR, VERSION_MINOR, VERSION_PATCH
; BIN_DIR, SOURCE_DIR, OUTPUT_DIR
;
; VERSION is the plain X.Y.Z (registry Version, ARP DisplayVersion,
; VIProductVersion -- other installers parse these). VERSION_LABEL is what the
; installer is named after: X.Y.Z on a release tag, X.Y.Z+<n>.g<sha> on any
; other commit (cmake/DisplayXRVersion.cmake, #1790).

!ifndef VERSION
	!define VERSION "25.0.0"
!endif
!ifndef VERSION_LABEL
	!define VERSION_LABEL "${VERSION}"
!endif
!ifndef VERSION_MAJOR
	!define VERSION_MAJOR "25"
!endif
!ifndef VERSION_MINOR
	!define VERSION_MINOR "0"
!endif
!ifndef VERSION_PATCH
	!define VERSION_PATCH "0"
!endif
!ifndef BUILD_NUM
	!define BUILD_NUM "0"
!endif

;--------------------------------
; Code signing (SIGN_CMD passed from CMake; empty = unsigned build).
; SIGN_CMD carries no secret — on a signing-capable build machine it points at
; the configured signer; elsewhere it is empty and the build is unsigned.
;
; The installer .exe is signed via !finalize. The UNINSTALLER is signed via a
; two-pass build instead of !uninstfinalize: !uninstfinalize is unreliable —
; the uninstaller NSIS writes at install time is a self-copy of the (signed)
; installer's exe header, so it inherits the INSTALLER's cert-table pointer,
; which can dangle past the smaller uninstaller file => effectively unsigned
; (signtool even refuses to re-sign it, 0x800700C1). This installer's
; !uninstfinalize happened to survive, but leia/shell's did not (#664); use
; the robust path here too.
;
; Two-pass (canonical NSIS recipe, kept in-script so the CMake `installer`
; target needs no change): compile an INNER installer whose only job is to
; WriteUninstaller to %TEMP% and Quit; run it; sign that %TEMP%\Uninstall.exe;
; then File-include the pre-signed uninstaller in the real pass. INNER is
; RequestExecutionLevel user so it never triggers UAC when run from makensis
; on a non-elevated build host.
!ifndef INNER
	!ifdef SIGN_CMD
		!if "${SIGN_CMD}" != ""
			!finalize '${SIGN_CMD} "%1"'
			!makensis '-DINNER "-DVERSION=${VERSION}" "-DVERSION_MAJOR=${VERSION_MAJOR}" "-DVERSION_MINOR=${VERSION_MINOR}" "-DVERSION_PATCH=${VERSION_PATCH}" "-DBUILD_NUM=${BUILD_NUM}" "-DSOURCE_DIR=${SOURCE_DIR}" "-DBIN_DIR=${BIN_DIR}" "-DOUTPUT_DIR=${OUTPUT_DIR}" "${__FILE__}"' = 0
			!system '"$%TEMP%\DisplayXRSetup_inner.exe"' = 2
			!system '${SIGN_CMD} "$%TEMP%\Uninstall.exe"' = 0
			!define USE_PRESIGNED_UNINST
		!endif
	!endif
!endif

;--------------------------------
; General Attributes

Name "DisplayXR ${VERSION_LABEL}"
!ifdef INNER
	; Throwaway inner installer: only emits the uninstaller to %TEMP%.
	OutFile "$%TEMP%\DisplayXRSetup_inner.exe"
	RequestExecutionLevel user
!else
	OutFile "${OUTPUT_DIR}\DisplayXRSetup-${VERSION_LABEL}.exe"
	RequestExecutionLevel admin
!endif
InstallDir "$PROGRAMFILES64\DisplayXR\Runtime"
InstallDirRegKey HKLM "Software\DisplayXR\Runtime" "InstallPath"
ShowInstDetails show
ShowUninstDetails show

; Modern UI
!include "MUI2.nsh"
!include "FileFunc.nsh"
!include "x64.nsh"
!include "TextFunc.nsh"
!include "WinMessages.nsh"
!include "LogicLib.nsh"
!include "WordFunc.nsh"
!insertmacro un.WordFind
; Restart Manager: name the programs holding the runtime DLL (#1733).
; __FILEDIR__, not a bare name: the INNER signing pass is compiled via
; !makensis, so do not depend on the working directory.
!include "${__FILEDIR__}\FilesInUse.nsh"

; ADR-064 §8: optional components are listed from the signed DisplayXR Catalog
; and downloaded by dxr-get; the installer carries the runtime core only. The
; whole mechanism, its silent-mode rules (/COMPONENTS=, /CATALOG=) and what it
; does when dxr-get is older or absent are described at the top of this file.
!include "${__FILEDIR__}\Catalog.nsh"

; ADR-054 N4b (PR B): the provenance gate enforces by default — a plug-in DLL
; must be signed or allowlisted (SHA-256 under HKLM\Software\DisplayXR\Trust\
; Allowlist) or the runtime refuses to load it. installer/gen_allowlist_nsh.cmake
; computes the rows for the DLL(s) this installer ships from the exact bytes
; being packed; the macros below write them at install and drop them at
; uninstall. A hand-run makensis without the define builds an installer that
; writes nothing (a signed release needs no row).
!ifdef ALLOWLIST_NSH
	!include "${ALLOWLIST_NSH}"
!else
	!macro DXR_ALLOWLIST_WRITE
	!macroend
	!macro DXR_ALLOWLIST_REMOVE
	!macroend
!endif

; ADR-054 N4b review: allowlist rows used to accumulate across in-place
; upgrades — each build writes the digests of the DLLs IT ships, and only the
; uninstaller removed rows, and only the current build's. So before writing
; this build's rows (and again at uninstall), delete every value under
; HKLM\Software\DisplayXR\Trust\Allowlist whose DATA carries this installer's
; own note, "<dll> (DisplayXR runtime installer <version>)" — the text
; installer/gen_allowlist_nsh.cmake writes. Rows any other installer, the
; dev scripts or CI wrote carry other notes and are never touched. NSIS has no
; regex: enumerate with EnumRegValue and scan the data with a case-sensitive
; fixed-width window. Runs in whatever registry view the caller set (64-bit
; in both sections, the view the loader reads).
!define DXR_ALLOWLIST_KEY "Software\DisplayXR\Trust\Allowlist"
!define DXR_ALLOWLIST_OWN_NOTE "(DisplayXR runtime installer "
!macro DXR_ALLOWLIST_PURGE_OWN_FN PREFIX
Function ${PREFIX}DxrAllowlistPurgeOwnRows
	Push $0 ; value index
	Push $1 ; value name
	Push $2 ; value data
	Push $3 ; note length
	Push $4 ; data length
	Push $5 ; scan position
	Push $6 ; scan window / end
	StrLen $3 "${DXR_ALLOWLIST_OWN_NOTE}"
	StrCpy $0 0
next_value:
	ClearErrors
	EnumRegValue $1 HKLM "${DXR_ALLOWLIST_KEY}" $0
	IfErrors purge_done
	StrCmp $1 "" purge_done
	ClearErrors
	ReadRegStr $2 HKLM "${DXR_ALLOWLIST_KEY}" $1
	IfErrors keep_value ; not a string: not one of ours
	StrLen $4 $2
	StrCpy $5 0
scan:
	IntOp $6 $5 + $3
	IntCmp $6 $4 0 0 keep_value ; window would run past the end
	StrCpy $6 $2 $3 $5
	StrCmpS $6 "${DXR_ALLOWLIST_OWN_NOTE}" own_value
	IntOp $5 $5 + 1
	Goto scan
own_value:
	DetailPrint "Allowlist: removing previous runtime-installer row $1 ($2)"
	DeleteRegValue HKLM "${DXR_ALLOWLIST_KEY}" $1
	Goto next_value ; the same index now names the next value
keep_value:
	IntOp $0 $0 + 1
	Goto next_value
purge_done:
	Pop $6
	Pop $5
	Pop $4
	Pop $3
	Pop $2
	Pop $1
	Pop $0
FunctionEnd
!macroend
!insertmacro DXR_ALLOWLIST_PURGE_OWN_FN ""
!insertmacro DXR_ALLOWLIST_PURGE_OWN_FN "un."

; Windows constants for PATH modification
!ifndef HWND_BROADCAST
	!define HWND_BROADCAST 0xFFFF
!endif
!ifndef WM_SETTINGCHANGE
	!define WM_SETTINGCHANGE 0x001A
!endif

;--------------------------------
; Conversion model store (ADR-053 P4, #2108)
;
; The runtime owns the machine's conversion model store. The default pack
; manifest is published by the open conversion provider (its own repository,
; DisplayXR/displayxr-conversion-open, packs/dxr-open-default.models.json);
; the installer pre-fetches only that pack's `prefetch: true` models, and only
; the commercial ones: `displayxr-cli conv models fetch --installer` never
; fetches a non-commercial blob, whatever AllowResearchOnly says.
;
; Where the pack comes from (#2234), first match wins:
;   1. /MODELSPACK=<url-or-path> on the command line;
;   2. -DDXR_MODELS_PACK_URL=<url-or-path> at build time;
;   3. the installed open provider's own copy: the first entry of its
;      registry row's Packs (REG_MULTI_SZ, 64-bit view), if that file exists;
;   4. the pack file in the provider's repository at the tag versions.json
;      pins (`conversion_open`), injected as DXR_CONVERSION_OPEN_TAG by
;      installer/CMakeLists.txt. A raw.githubusercontent.com URL at a tag is
;      immutable and resolves (CI: scripts/check_models_pack_url.py), unlike the
;      displayxr-models "packs" release this used to name, which never existed.
; /NOMODELS deselects the default pack.
!ifndef DXR_CONVERSION_OPEN_TAG
	!define DXR_CONVERSION_OPEN_TAG "v0.1.1"
!endif
!ifdef DXR_MODELS_PACK_URL
	!define DXR_MODELS_PACK_URL_OVERRIDDEN
!else
	!define DXR_MODELS_PACK_URL "https://raw.githubusercontent.com/DisplayXR/displayxr-conversion-open/${DXR_CONVERSION_OPEN_TAG}/packs/dxr-open-default.models.json"
!endif
; The open provider's registry row (its installer writes Packs there).
!define DXR_OPEN_CONVERSION_ROW "Software\DisplayXR\ConversionProviders\open-conversion"

;--------------------------------
; Interface Settings

!define MUI_ABORTWARNING
; Brand v3 artwork: the app icon for the installer .exe, its desaturated twin
; for the uninstaller, a 150x57 header and a 164x314 welcome/finish panel.
!define MUI_ICON "${SOURCE_DIR}\assets\displayxr_app.ico"
!define MUI_UNICON "${SOURCE_DIR}\assets\displayxr_app_uninstall.ico"
!define MUI_HEADERIMAGE
!define MUI_HEADERIMAGE_RIGHT
!define MUI_HEADERIMAGE_BITMAP "${SOURCE_DIR}\assets\nsis_header.bmp"
!define MUI_WELCOMEFINISHPAGE_BITMAP "${SOURCE_DIR}\assets\nsis_welcome.bmp"
!define MUI_UNWELCOMEFINISHPAGE_BITMAP "${SOURCE_DIR}\assets\nsis_welcome.bmp"

;--------------------------------
; Pages

!insertmacro MUI_PAGE_WELCOME
!insertmacro MUI_PAGE_LICENSE "${SOURCE_DIR}\LICENSE"
!insertmacro MUI_PAGE_DIRECTORY
; ADR-053 P4 (#2108): the conversion-models component (the default pack,
; checked). ADR-064 §8: plus the optional
; components the catalog offers for this machine (Catalog.nsh), with the line
; above the list saying that they are downloaded and how much.
!insertmacro DXR_CATALOG_PAGE_DEFINES
!insertmacro MUI_PAGE_COMPONENTS
; Third-party licences a ticked component installs (unchecked boxes; skipped
; when there is none). Catalog.nsh, "THIRD-PARTY LICENCES".
!insertmacro DXR_CATALOG_LICENCE_PAGE
!insertmacro MUI_PAGE_INSTFILES
; The finish page also names any chosen component that could not be fetched.
!insertmacro DXR_CATALOG_FINISH_DEFINES
!insertmacro MUI_PAGE_FINISH

!insertmacro MUI_UNPAGE_CONFIRM
!insertmacro MUI_UNPAGE_INSTFILES

;--------------------------------
; Languages

!insertmacro MUI_LANGUAGE "English"

;--------------------------------
; DumpLog Function - saves installer log to file
; Based on NSIS Wiki example

!ifndef LVM_GETITEMCOUNT
	!define LVM_GETITEMCOUNT 0x1004
!endif
!ifndef LVM_GETITEMTEXTA
	!define LVM_GETITEMTEXTA 0x102D
!endif
!ifndef LVM_GETITEMTEXTW
	!define LVM_GETITEMTEXTW 0x1073
!endif
!ifndef LVM_GETITEMTEXT
	!if "${NSIS_CHAR_SIZE}" > 1
		!define LVM_GETITEMTEXT ${LVM_GETITEMTEXTW}
	!else
		!define LVM_GETITEMTEXT ${LVM_GETITEMTEXTA}
	!endif
!endif

Function DumpLog
	Exch $5
	Push $0
	Push $1
	Push $2
	Push $3
	Push $4
	Push $6
	FindWindow $0 "#32770" "" $HWNDPARENT
	GetDlgItem $0 $0 1016
	StrCmp $0 0 exit
	FileOpen $5 $5 "w"
	StrCmp $5 "" exit
		SendMessage $0 ${LVM_GETITEMCOUNT} 0 0 $6
		System::Call "*(&t${NSIS_MAX_STRLEN})p.r3"
		StrCpy $2 0
		System::Call "*(i, i, i, i, i, p, i, i, i) p  (0, 0, 0, 0, 0, r3, ${NSIS_MAX_STRLEN}) .r1"
		loop: StrCmp $2 $6 done
			System::Call "User32::SendMessage(p, i, p, p) p ($0, ${LVM_GETITEMTEXT}, $2, r1)"
			System::Call "*$3(&t${NSIS_MAX_STRLEN} .r4)"
			FileWrite $5 "$4$\r$\n"
			IntOp $2 $2 + 1
			Goto loop
		done:
			FileClose $5
			System::Free $1
			System::Free $3
	exit:
		Pop $6
		Pop $4
		Pop $3
		Pop $2
		Pop $1
		Pop $0
		Pop $5
FunctionEnd

; #2841: one timestamped line appended to $INSTDIR\install-steps.log, written
; and closed at once. install.log is the details list dumped at the END of a
; section, so an install that stops inside a section leaves no trace of where
; it stopped; this file is written before and after every step that waits on
; another program, so the last line names the step that did not return.
; in: the text on the stack. Preserves every register.
Function DxrStepLog
	Exch $0
	Push $1
	Push $2
	Push $3
	Push $4
	Push $5
	Push $6
	Push $7
	Push $8
	${GetTime} "" "L" $2 $3 $4 $5 $6 $7 $8
	ClearErrors
	FileOpen $1 "$INSTDIR\install-steps.log" a
	${IfNot} ${Errors}
		FileSeek $1 0 END
		FileWrite $1 "$4-$3-$2 $6:$7:$8 $0$\r$\n"
		FileClose $1
	${EndIf}
	ClearErrors
	Pop $8
	Pop $7
	Pop $6
	Pop $5
	Pop $4
	Pop $3
	Pop $2
	Pop $1
	Pop $0
FunctionEnd

; Pure NSIS Lowercase function (Installer)
Function StrLower
  Exch $0 ; Input string
  Push $1 ; Index
  Push $2 ; Current Char
  Push $3 ; Result Buffer
  
  StrCpy $3 "" 
  StrCpy $1 0  

loop:
  StrCpy $2 $0 1 $1 
  StrCmp $2 "" done 
  
  ; FIX: Added 'W' to CharLower and used 'w' for the type
  System::Call "user32::CharLowerW(w r2)w.r2"
  
  StrCpy $3 "$3$2" 
  IntOp $1 $1 + 1  
  Goto loop

done:
  StrCpy $0 $3     
  Pop $3
  Pop $2
  Pop $1
  Exch $0          
FunctionEnd

; Pure NSIS Lowercase function (Uninstaller)
Function un.StrLower
  Exch $0 ; Input string
  Push $1 ; Index
  Push $2 ; Current Char
  Push $3 ; Result Buffer
  
  StrCpy $3 "" 
  StrCpy $1 0  

loop:
  StrCpy $2 $0 1 $1 
  StrCmp $2 "" done 
  
  ; FIX: Added 'W' to CharLower and used 'w' for the type
  System::Call "user32::CharLowerW(w r2)w.r2"
  
  StrCpy $3 "$3$2" 
  IntOp $1 $1 + 1  
  Goto loop

done:
  StrCpy $0 $3     
  Pop $3
  Pop $2
  Pop $1
  Exch $0          
FunctionEnd

;--------------------------------
; PATH manipulation functions
; Based on NSIS Wiki and SR Platform installer

; AddToPath — appends a directory to the system PATH if no segment of PATH
; already names it. Walks segments (split on ';') and compares with
; case-insensitive StrCmp ignoring a trailing backslash, so it's robust
; against the casing/trailing-slash variations old installer versions wrote.
;
; Replaces an older implementation that used StrStr (case-sensitive
; substring search) to dedupe, which mismatched whenever earlier installs
; had written the entry with different casing, accumulating duplicates over
; time. The previous implementation also used a REG_EXPAND_SZ-safe
; System::Call read of the registry; that part is preserved here.
;
; Usage: Push "C:\path\to\add"
;        Call AddToPath
Function AddToPath
	Exch $0  ; Path to add
	Push $1  ; Current PATH
	Push $2  ; Scratch (status / temp char)
	Push $3  ; Current segment
	Push $4  ; Target without trailing backslash
	Push $5  ; Current segment without trailing backslash
	Push $6  ; Scan index
	Push $7  ; Temp char / strlen scratch
	Push $8  ; System::Call buffer pointer
	Push $9  ; Registry handle

	SetRegView 64

	; Open the Environment registry key (KEY_READ).
	; 0x80000002 = HKEY_LOCAL_MACHINE, 0x20019 = KEY_READ
	System::Call 'Advapi32::RegOpenKeyExW(i 0x80000002, w "SYSTEM\CurrentControlSet\Control\Session Manager\Environment", i 0, i 0x20019, *i .r9) i .r2'
	StrCmp $2 0 0 atp_reg_fallback

	System::Call 'Advapi32::RegQueryValueExW(i r9, w "Path", i 0, i 0, i 0, *i .r6) i .r2'
	StrCmp $2 0 0 atp_reg_close_fallback

	System::Alloc $6
	Pop $8
	System::Call 'Advapi32::RegQueryValueExW(i r9, w "Path", i 0, i 0, i r8, *i r6) i .r2'
	StrCmp $2 0 0 atp_reg_free_fallback

	System::Call '*$8(&w${NSIS_MAX_STRLEN} .r1)'
	System::Free $8
	System::Call 'Advapi32::RegCloseKey(i r9)'
	Goto atp_got_path

atp_reg_free_fallback:
	System::Free $8
atp_reg_close_fallback:
	System::Call 'Advapi32::RegCloseKey(i r9)'
atp_reg_fallback:
	ReadRegStr $1 HKLM "SYSTEM\CurrentControlSet\Control\Session Manager\Environment" "Path"

atp_got_path:
	; Defensive fallback: if PATH read returned empty (a real environment
	; never has an empty PATH), try the process env so we don't overwrite
	; PATH with just our entry. If that's also empty, treat as fresh-system
	; and just write our path.
	StrCmp $1 "" atp_try_expanded atp_normalize_target
atp_try_expanded:
	ReadEnvStr $1 PATH
	StrCmp $1 "" atp_empty_path atp_normalize_target

atp_normalize_target:
	; Strip a single trailing backslash from the target so we don't add
	; "C:\foo" when PATH already has "C:\foo\" (or vice versa).
	StrCpy $4 $0
	StrLen $7 $4
	IntOp $7 $7 - 1
	StrCpy $6 $4 1 $7
	StrCmp $6 "\" 0 +2
		StrCpy $4 $4 $7

	StrCmp $4 "" atp_done  ; refuse to append an empty target

	; Walk PATH segments — if any matches the target (case-insensitive,
	; ignoring trailing backslash), do not append.
	StrCpy $2 $1  ; $2 = remaining unscanned PATH

atp_loop:
	StrCmp $2 "" atp_append  ; ran out of segments, no match — append
	StrCpy $6 0
	StrCpy $3 ""
atp_find_semi:
	StrCpy $7 $2 1 $6
	StrCmp $7 "" atp_seg_end
	StrCmp $7 ";" atp_seg_end
	IntOp $6 $6 + 1
	Goto atp_find_semi
atp_seg_end:
	StrCpy $3 $2 $6
	IntOp $6 $6 + 1
	StrCpy $2 $2 "" $6
	StrCmp $3 "" atp_loop  ; skip empty segments

	; Strip trailing backslash from the segment for comparison
	StrCpy $5 $3
	StrLen $7 $5
	IntOp $7 $7 - 1
	StrCpy $6 $5 1 $7
	StrCmp $6 "\" 0 +2
		StrCpy $5 $5 $7

	StrCmp $5 $4 atp_already_present  ; case-insensitive
	Goto atp_loop

atp_already_present:
	DetailPrint "Path already exists in system PATH, skipping"
	Goto atp_done

atp_empty_path:
	; Truly empty PATH on a fresh system — write just our entry.
	StrCpy $1 ""

atp_append:
	StrCmp $1 "" 0 +3
		StrCpy $0 "$0"
		Goto atp_write
	StrCpy $0 "$1;$0"
atp_write:
	WriteRegExpandStr HKLM "SYSTEM\CurrentControlSet\Control\Session Manager\Environment" "Path" "$0"
	DetailPrint "Added to system PATH"

atp_done:
	SendMessage ${HWND_BROADCAST} ${WM_SETTINGCHANGE} 0 "STR:Environment" /TIMEOUT=5000
	SetRegView 32
	Pop $9
	Pop $8
	Pop $7
	Pop $6
	Pop $5
	Pop $4
	Pop $3
	Pop $2
	Pop $1
	Pop $0
FunctionEnd

; un.RemoveFromPath — removes every segment of the system PATH that matches
; the target directory. Case-insensitive (NSIS StrCmp is case-insensitive by
; default), trailing-backslash-tolerant, REG_EXPAND_SZ-safe. Replaces the
; older implementation which called a broken un.StrLower helper that mangled
; the normalized-target string via a misused CharLowerW system call.
;
; Usage: Push "C:\path\to\remove"
;        Call un.RemoveFromPath
Function un.RemoveFromPath
  Exch $0 ; Target path
  Push $1 ; Full PATH
  Push $2 ; Rebuilt PATH
  Push $3 ; Current Segment
  Push $4 ; Target without trailing backslash
  Push $5 ; Current Segment without trailing backslash
  Push $6 ; Scan index
  Push $7 ; Temp char / strlen scratch
  Push $8 ; System::Call buffer pointer
  Push $9 ; Registry handle

  SetRegView 64

  ; --- Read PATH via System::Call (REG_EXPAND_SZ-safe; mirrors AddToPath).
  ; Plain ReadRegStr can return empty on REG_EXPAND_SZ values and truncates
  ; PATHs longer than NSIS_MAX_STRLEN. Both leave $1 empty, the loop below
  ; produces an empty rebuilt $2, and the safety guard then skips the write
  ; so dupes accumulate forever. We do still fall back to ReadRegStr if the
  ; System::Call path errors out, with the same safety guard catching the
  ; truncated-string case.
  ; 0x80000002 = HKEY_LOCAL_MACHINE, 0x20019 = KEY_READ
  System::Call 'Advapi32::RegOpenKeyExW(i 0x80000002, w "SYSTEM\CurrentControlSet\Control\Session Manager\Environment", i 0, i 0x20019, *i .r9) i .r2'
  StrCmp $2 0 0 rfp_reg_fallback

  System::Call 'Advapi32::RegQueryValueExW(i r9, w "Path", i 0, i 0, i 0, *i .r6) i .r2'
  StrCmp $2 0 0 rfp_reg_close_fallback

  System::Alloc $6
  Pop $8
  System::Call 'Advapi32::RegQueryValueExW(i r9, w "Path", i 0, i 0, i r8, *i r6) i .r2'
  StrCmp $2 0 0 rfp_reg_free_fallback

  System::Call '*$8(&w${NSIS_MAX_STRLEN} .r1)'
  System::Free $8
  System::Call 'Advapi32::RegCloseKey(i r9)'
  Goto rfp_got_path

rfp_reg_free_fallback:
  System::Free $8
rfp_reg_close_fallback:
  System::Call 'Advapi32::RegCloseKey(i r9)'
rfp_reg_fallback:
  ReadRegStr $1 HKLM "SYSTEM\CurrentControlSet\Control\Session Manager\Environment" "Path"

rfp_got_path:

  ; Strip a single trailing backslash from the target so "C:\foo" matches
  ; "C:\foo\" segments. StrCmp below is case-insensitive in NSIS — no
  ; lowercasing required.
  StrCpy $4 $0
  StrLen $7 $4
  IntOp $7 $7 - 1
  StrCpy $6 $4 1 $7
  StrCmp $6 "\" 0 +2
    StrCpy $4 $4 $7

  StrCmp $4 "" done_cleanup
  StrCpy $2 ""

loop_segments:
  StrCmp $1 "" done_loop
  StrCpy $6 0
  StrCpy $3 ""

find_semi:
  StrCpy $7 $1 1 $6
  StrCmp $7 "" segment_found
  StrCmp $7 ";" segment_found
  IntOp $6 $6 + 1
  Goto find_semi

segment_found:
  StrCpy $3 $1 $6
  IntOp $6 $6 + 1
  StrCpy $1 $1 "" $6

  StrCmp $3 "" loop_segments  ; Skip empty segments

  ; Strip trailing backslash for the case-insensitive comparison
  StrCpy $5 $3
  StrLen $7 $5
  IntOp $7 $7 - 1
  StrCpy $6 $5 1 $7
  StrCmp $6 "\" 0 +2
    StrCpy $5 $5 $7

  StrCmp $5 $4 is_match  ; case-insensitive

  ; Keep
  StrCmp $2 "" 0 +3
    StrCpy $2 "$3"
    Goto loop_segments
  StrCpy $2 "$2;$3"
  Goto loop_segments

is_match:
  Goto loop_segments  ; Drop

done_loop:
  ; Re-read original PATH and only write if we actually changed it.
  ReadRegStr $1 HKLM "SYSTEM\CurrentControlSet\Control\Session Manager\Environment" "Path"
  StrCmp $2 "" done_cleanup  ; rebuilt empty — refuse to wipe PATH
  StrCmp $2 $1 done_cleanup  ; unchanged
  WriteRegExpandStr HKLM "SYSTEM\CurrentControlSet\Control\Session Manager\Environment" "Path" "$2"

done_cleanup:
  SendMessage ${HWND_BROADCAST} ${WM_SETTINGCHANGE} 0 "STR:Environment" /TIMEOUT=5000
  SetRegView 32

  Pop $9
  Pop $8
  Pop $7
  Pop $6
  Pop $5
  Pop $4
  Pop $3
  Pop $2
  Pop $1
  Pop $0
FunctionEnd

; ---------------------------------------------------------
; Uninstaller version of TrimCRLF
; ---------------------------------------------------------
Function un.TrimCRLF
  Exch $R0 ; Get string from stack
  Push $R1 ; Save $R1
loop:
  StrCpy $R1 $R0 1 -1 ; Get last character
  StrCmp $R1 "$\r" trim
  StrCmp $R1 "$\n" trim
  StrCmp $R1 " "   trim ; Optional: trim trailing spaces too
  Goto done
trim:
  StrCpy $R0 $R0 -1    ; Remove last character
  Goto loop
done:
  Pop $R1  ; Restore $R1
  Exch $R0 ; Put trimmed string back on stack
FunctionEnd

; StrStr - Find substring in string
; Usage: Push "haystack"
;        Push "needle"
;        Call StrStr
;        Pop $0  ; Returns position or "" if not found
Function StrStr
	Exch $1  ; needle
	Exch
	Exch $2  ; haystack
	Push $3
	Push $4
	Push $5

	StrLen $3 $1
	StrCmp $3 0 notfound
	StrLen $4 $2
	StrCmp $4 0 notfound

	StrCpy $5 0
searchloop:
	IntCmp $5 $4 notfound notfound
	StrCpy $0 $2 $3 $5
	StrCmp $0 $1 found
	IntOp $5 $5 + 1
	Goto searchloop

found:
	StrCpy $0 $2 "" $5
	Goto done

notfound:
	StrCpy $0 ""

done:
	Pop $5
	Pop $4
	Pop $3
	Pop $2
	Pop $1
	Exch $0
FunctionEnd

; Uninstaller version of StrStr
Function un.StrStr
	Exch $1
	Exch
	Exch $2
	Push $3
	Push $4
	Push $5

	StrLen $3 $1
	StrCmp $3 0 notfound
	StrLen $4 $2
	StrCmp $4 0 notfound

	StrCpy $5 0
searchloop:
	IntCmp $5 $4 notfound notfound
	StrCpy $0 $2 $3 $5
	StrCmp $0 $1 found
	IntOp $5 $5 + 1
	Goto searchloop

found:
	StrCpy $0 $2 "" $5
	Goto done

notfound:
	StrCpy $0 ""

done:
	Pop $5
	Pop $4
	Pop $3
	Pop $2
	Pop $1
	Exch $0
FunctionEnd

; Uninstaller version of DumpLog
Function un.DumpLog
	Exch $5
	Push $0
	Push $1
	Push $2
	Push $3
	Push $4
	Push $6
	FindWindow $0 "#32770" "" $HWNDPARENT
	GetDlgItem $0 $0 1016
	StrCmp $0 0 exit
	FileOpen $5 $5 "w"
	StrCmp $5 "" exit
		SendMessage $0 ${LVM_GETITEMCOUNT} 0 0 $6
		System::Call "*(&t${NSIS_MAX_STRLEN})p.r3"
		StrCpy $2 0
		System::Call "*(i, i, i, i, i, p, i, i, i) p  (0, 0, 0, 0, 0, r3, ${NSIS_MAX_STRLEN}) .r1"
		loop: StrCmp $2 $6 done
			System::Call "User32::SendMessage(p, i, p, p) p ($0, ${LVM_GETITEMTEXT}, $2, r1)"
			System::Call "*$3(&t${NSIS_MAX_STRLEN} .r4)"
			FileWrite $5 "$4$\r$\n"
			IntOp $2 $2 + 1
			Goto loop
		done:
			FileClose $5
			System::Free $1
			System::Free $3
	exit:
		Pop $6
		Pop $4
		Pop $3
		Pop $2
		Pop $1
		Pop $0
		Pop $5
FunctionEnd

;--------------------------------
; #1268: nothing may hold DisplayXRClient.dll when we overwrite it.
;
; Killing displayxr-service.exe is not enough. EVERY OpenXR client keeps the
; runtime DLL mapped for the life of its process, and now that the DisplayXR
; Browser is a first-class client that is the common case, not an exotic one.
; A mapped image is opened without FILE_SHARE_WRITE, so `File` hits a sharing
; violation -- and under /S (how the bundle drives this installer) NSIS SKIPS
; the file, sets the error flag, and still reports success. The install then
; stamps Software\DisplayXR\Runtime\Version anyway, so the bundle's version
; gate treats the runtime as current and skips the component on every later
; run: the skew becomes permanent and no amount of reinstalling clears it.
;
; So: close the clients WE own, then refuse to write anything at all -- file
; or registry -- if a holder survives.

; #2713: "1" when CloseRuntimeClients actually ended a running
; displayxr-service.exe, so every abort after that kill can put it back.
Var DxrServiceWasRunning

; #2713: an aborted install must leave the machine as it found it -- running
; processes included, not just files. CloseRuntimeClients kills the service
; before the client-DLL check; without this, an exit-6 / exit-2 abort leaves
; it down until the next logon and every live client (the Browser, Play's
; bridge host) loses its compositor mid-session.
;
; EVERY Abort after CloseRuntimeClients must call this first. It is also the
; .onInstFailed backstop, so a future abort path that forgets still restores.
; Idempotent: it clears the flag, so the backstop never double-launches.
; /NOSTART is irrelevant here -- it suppresses only the post-INSTALL start;
; restoring a service the installer itself stopped is not a new start.
; Medium integrity via explorer.exe, exactly as the success path (#1478).
; No --autostart, as on the success path and for the same reason (#2805):
; that switch arms the "Start on login" gate, which would keep a service the
; user started by hand from coming back.
; Uses no stack and no registers.
Function DxrRestoreServiceOnAbort
	${If} $DxrServiceWasRunning == "1"
		StrCpy $DxrServiceWasRunning "0"
		${If} ${FileExists} "$INSTDIR\displayxr-service.exe"
			DetailPrint "Install aborted -- restarting the DisplayXR Service that was running before (#2713)."
			Exec 'explorer.exe "$INSTDIR\displayxr-service.exe"'
		${EndIf}
	${EndIf}
FunctionEnd

; End a process by image name without noise in install.log. taskkill prints
; `ERROR: The process "x" not found.` for a process that is simply not running
; (exit 128), which reads as a failure in the log of a healthy install. Here:
; not running = no line; ended = one line; anything else (access denied,
; taskkill missing) = one line WITH taskkill's own text, so a real failure is
; still in the log. $0 / $1 are preserved.
!macro DXR_KILL_IMAGE_QUIET IMAGE
	Push $0
	Push $1
	nsExec::ExecToStack 'taskkill /f /im ${IMAGE}'
	Pop $0 ; exit code, or "error" / "timeout"
	Pop $1 ; taskkill's output
	${If} $0 == "0"
		DetailPrint "Stopped ${IMAGE}."
	${ElseIf} $0 != "128"
		DetailPrint "Could not stop ${IMAGE} (taskkill exit $0): $1"
	${EndIf}
	Pop $1
	Pop $0
!macroend

; Remove the scheduled task of pre-v25.0.1 installs, if it is there. Asking
; first matters: `schtasks /delete` on a task that does not exist prints
; "ERROR: The system cannot find the file specified." into install.log, right
; after the uninstaller is written, on every machine that never had the task.
; The query writes nothing to the log; the delete, when it runs, is logged
; with its result as before. $0 is preserved.
!macro DXR_DELETE_LEGACY_TASK
	Push $0
	nsExec::Exec 'schtasks /query /tn "DisplayXR Service"'
	Pop $0 ; 0 = the task exists
	${If} $0 == "0"
		DetailPrint "Removing the legacy 'DisplayXR Service' scheduled task..."
		nsExec::ExecToLog 'schtasks /delete /tn "DisplayXR Service" /f'
		Pop $0
	${EndIf}
	Pop $0
!macroend

; Close every DisplayXR-owned process that could hold the runtime DLL.
;
; Path-scoped on purpose. The DisplayXR Browser's process is named chrome.exe,
; so a plain `taskkill /im chrome.exe` would take the user's own Google Chrome
; down with it. We only kill what runs out of a directory we installed:
; $INSTDIR, plus the browser's own registered root.
Function CloseRuntimeClients
	Push $0
	Push $1

	; The service is ours unconditionally and maps the DLL every time.
	; #2713: taskkill's own exit code says whether it was running: 0 = ended
	; (it was running), 128 = no such process. Anything else (access denied,
	; "error" when taskkill could not start) means we did not stop it, so
	; there is nothing to restore.
	StrCpy $DxrServiceWasRunning "0"
	nsExec::ExecToLog 'taskkill /f /im displayxr-service.exe'
	Pop $0
	${If} $0 == "0"
		StrCpy $DxrServiceWasRunning "1"
	${EndIf}
	; ADR-053 P2: conversion hosts die with the service's job object
	; (KILL_ON_JOB_CLOSE); sweep a straggler so its exe can be replaced.
	; Usually already gone, so quiet when it is not running.
	!insertmacro DXR_KILL_IMAGE_QUIET "displayxr-conversion-host.exe"
	; The viewer-tracking host dies with the service's job object too.
	!insertmacro DXR_KILL_IMAGE_QUIET "displayxr-tracking-host.exe"

	; The browser records its own root; a missing key just means not installed,
	; and the empty entry is filtered out below.
	ReadRegStr $1 HKLM "Software\DisplayXR\Browser" "InstallPath"

	; One sweep over both roots. `$$` is a literal '$' for PowerShell.
	;
	; Win32_Process.ExecutablePath, NOT Get-Process().Path, on purpose: an NSIS
	; installer is a 32-bit process, and a 32-bit process cannot read the module
	; list of a 64-bit one. Get-Process().Path therefore throws for every 64-bit
	; process -- which, swallowed by SilentlyContinue, yields an EMPTY match set
	; and kills nothing at all, silently. Measured on 8k-box: the .Path form
	; matched 0 of 10 live browser processes under SysWOW64 PowerShell while the
	; CIM form matched all 10. WMI is bitness-agnostic, so this works whether the
	; installer stays 32-bit or is ever built 64-bit.
	;
	; #1733: the same sweep also ends any Chromium browser's WebXR device
	; service -- a sandboxed utility process started as
	; `chrome.exe --type=utility --utility-sub-type=device.mojom.XRDeviceService`
	; (Edge and other Chromium browsers use the same token). It loads the active
	; OpenXR runtime through the loader, so it keeps DisplayXRClient.dll mapped
	; long after the WebXR page that started it is gone. It is NOT the browser:
	; the browser respawns it on demand, and ending it costs at most a live
	; WebXR session, never a tab. Matched on that exact command-line token, so
	; the user's browser windows are never touched. A live WebXR page could
	; respawn it inside the install window; the ClientDllWritable recheck in
	; the section still catches that.
	;
	; The token is split ('...mojom.' + 'XRDeviceService') and our own $$PID is
	; excluded because THIS PowerShell's command line contains the pattern:
	; spelled whole, the sweep matches itself, kills itself mid-pipeline and
	; can stop before reaching the browser's process.
	; #2841: bounded. A WMI query can block on a broken WMI repository, and
	; this sweep prints nothing, so two minutes of silence ends it; the
	; ClientDllWritable check that follows still decides whether to go on.
	Push "runtime: closing DisplayXR clients"
	Call DxrStepLog
	nsExec::ExecToLog /TIMEOUT=120000 `powershell -NoProfile -NonInteractive -ExecutionPolicy Bypass -Command "$$ErrorActionPreference='SilentlyContinue'; $$roots=@('$INSTDIR','$1') | Where-Object { $$_ }; Get-CimInstance Win32_Process | Where-Object { $$e=$$_.ExecutablePath; $$c=$$_.CommandLine; ($$e -and ($$roots | Where-Object { $$e.StartsWith($$_ + '\', 'OrdinalIgnoreCase') })) -or ($$c -and $$_.ProcessId -ne $$PID -and $$c.Contains('--utility-sub-type=device.mojom.' + 'XRDeviceService')) } | ForEach-Object { Stop-Process -Id $$_.ProcessId -Force }"`
	Pop $0

	; Process exit and image unmap are not instantaneous even after
	; Stop-Process returns.
	Sleep 2000

	Pop $1
	Pop $0
FunctionEnd

; $R0 = "1" when DisplayXRClient.dll can be replaced, "0" when a process still
; has it mapped.
;
; Opening for append needs FILE_SHARE_WRITE, which a mapped image never grants
; -- so this is a reliable lock test in pure NSIS with no plugin dependency,
; and it tests the exact operation `File` is about to perform.
Function ClientDllWritable
	Push $0

	; A fresh install has no DLL yet, so nothing can be holding one.
	IfFileExists "$INSTDIR\DisplayXRClient.dll" 0 cdw_free

	ClearErrors
	FileOpen $0 "$INSTDIR\DisplayXRClient.dll" a
	IfErrors cdw_held
	FileClose $0

cdw_free:
	StrCpy $R0 "1"
	Goto cdw_done
cdw_held:
	StrCpy $R0 "0"
cdw_done:
	ClearErrors
	Pop $0
FunctionEnd

; #2075: times the client-DLL write has been retried after losing a race.
Var DxrDllWriteTries
Var DxrPrevRuntimeVersion
Var DxrClaimActiveRuntime

; Poll ClientDllWritable until the DLL is free or ~30 s pass.
; $R0 = "1" free, "0" still held. Short steps on purpose: a respawned
; XRDeviceService holds the DLL only while it probes, so the free window is
; caught as soon as it opens.
Function ClientDllSettle
	Push $0
	StrCpy $0 0
cds_loop:
	Call ClientDllWritable
	StrCmp $R0 "1" cds_done
	IntOp $0 $0 + 1
	IntCmp $0 60 cds_done
	Sleep 500
	Goto cds_loop
cds_done:
	Pop $0
FunctionEnd


;--------------------------------
; Installer Sections

Section "DisplayXR Runtime" SecRuntime
	SectionIn RO  ; Required section

	; Force 64-bit registry view so HKLM\Software\DisplayXR\* lands in the
	; non-redirected view (NSIS is 32-bit and would otherwise redirect into
	; HKLM\Software\WOW6432Node\DisplayXR\*, breaking the contract with the
	; 64-bit service which reads via KEY_WOW64_64KEY).
	SetRegView 64

	; #2704: remember whether this is an upgrade BEFORE anything below
	; rewrites the Version value -- the ActiveRuntime rule further down
	; depends on it.
	ReadRegStr $DxrPrevRuntimeVersion HKLM "Software\DisplayXR\Runtime" "Version"

	SetOutPath "$INSTDIR"

	; #2841: this run's step record only.
	Delete "$INSTDIR\install-steps.log"
	Push "runtime: started (Setup ${VERSION})"
	Call DxrStepLog

	; Close DisplayXR processes holding the runtime, then PROVE the client DLL
	; is writable before touching a single file or registry value (#1268).
	; Workspace controllers (e.g. the DisplayXR shell) are installed as separate
	; products and have their own installers; we don't reach into their processes
	; beyond what runs from a directory we installed. The uninstall path runs
	; cascade-uninstall first which handles their lifecycle.
	Call CloseRuntimeClients
	StrCpy $R3 0   ; 1 once the silent /CLOSEAPPS attempt has been made
	StrCpy $R6 0   ; unnamed-holder settle rounds spent (#2075)
	StrCpy $DxrDllWriteTries 0

dll_check:
	Call ClientDllWritable
	StrCmp $R0 "1" dll_writable

	; #2075: wait for a hold to SETTLE, not for one fixed 3 s second chance.
	; Some holds are ones our own sweep just caused, and they last longer than
	; 3 s. Kill Chrome's XRDeviceService and Chrome respawns it within seconds
	; while a WebXR page is open. The new one loads the runtime to probe it.
	; With the service killed, that probe walks the client's no-pipe ->
	; launch-service -> wait-for-pipe path (IPC_CONNECT_STARTING_TOTAL_MS plus
	; the launch wait, ~10 s), then unloads the DLL. The old one-shot retry
	; landed inside that window and aborted the bundle with code 6, though
	; nothing held the DLL a few seconds later. Poll for up to 30 s; a real
	; foreign holder still falls through to the naming/prompt path below.
	DetailPrint "Waiting for DisplayXRClient.dll to be released..."
	Call ClientDllSettle
	StrCmp $R0 "1" dll_writable

	; A holder we do NOT own is still running: a Unity editor, a customer app,
	; an engine plug-in, a browser. Killing arbitrary user processes is not
	; acceptable (#1268), so NAME them (#1733) and let the user decide.
	; Aborting is still what makes this recoverable -- no file is written and,
	; crucially, no Version stamp is left behind, so the bundle sees a real
	; failure and its next run retries the component rather than skipping it
	; forever.
	Call FilesInUseList   ; $R1 = holder lines, $R2 = count
	${If} $R2 == 0
		; Restart Manager names nobody. The likeliest reason is that the hold
		; ended between our check and RM's (#2075), so check again, and give
		; the settle window one more round before blaming a program.
		Call FilesInUseEnd
		Call ClientDllWritable
		StrCmp $R0 "1" dll_writable
		${If} $R6 < 1
			IntOp $R6 $R6 + 1
			DetailPrint "DisplayXRClient.dll is busy, but no program is named as holding it -- waiting for it to settle..."
			Goto dll_check
		${EndIf}
		StrCpy $R1 "  - (Windows did not say which program. Close every OpenXR application, including any web browser that has shown a WebXR page.)"
	${EndIf}
	DetailPrint "DisplayXRClient.dll is in use by:"
	DetailPrint "$R1"

	${If} ${Silent}
		; Unattended: never prompt (a modal would hang the bundle chain). The
		; opt-in /CLOSEAPPS switch asks the holders to close normally -- the
		; same request as the interactive button -- once, then re-checks.
		${GetParameters} $R4
		ClearErrors
		${GetOptions} $R4 "/CLOSEAPPS" $R5
		${IfNot} ${Errors}
		${AndIf} $R3 == 0
			StrCpy $R3 1
			Call FilesInUseClose
			Call FilesInUseEnd
			Sleep 2000
			Goto dll_check
		${EndIf}
	${Else}
		MessageBox MB_YESNOCANCEL|MB_ICONEXCLAMATION "DisplayXR can't update while these programs are using it:$\r$\n$\r$\n$R1$\r$\n$\r$\nYes$\t= close them for me (each is asked to close normally, so unsaved work can still be saved)$\r$\nNo$\t= I closed them myself, check again$\r$\nCancel$\t= stop the installation (nothing has been changed)" /SD IDCANCEL IDYES dll_close IDNO dll_retry
		Goto dll_blocked
	dll_close:
		Call FilesInUseClose
		Call FilesInUseEnd
		Sleep 2000
		Goto dll_check
	dll_retry:
		Call FilesInUseEnd
		Goto dll_check
	${EndIf}

dll_blocked:
	Call FilesInUseEnd
	; Exit code 6 = "a program is using the runtime", distinct from a real
	; failure (2) so a caller can tell "close something and retry" apart from
	; "broken". The holder list goes to the registry for the bundle to show:
	; under /S this installer has no window of its own. It is a diagnostic
	; value, not install state -- the Version stamp is untouched.
	WriteRegStr HKLM "Software\DisplayXR\Runtime" "LastInstallBlockers" "$R1"
	SetErrorLevel 6
	DetailPrint "FATAL: DisplayXRClient.dll is in use and cannot be replaced."
	DetailPrint "Close the programs listed above and run this installer again."
	Call DxrRestoreServiceOnAbort
	Abort "DisplayXRClient.dll is in use -- installation aborted, nothing was changed."

dll_writable:
	Call FilesInUseEnd
	DeleteRegValue HKLM "Software\DisplayXR\Runtime" "LastInstallBlockers"

	; Install runtime files. The client DLL is the one file whose silent loss
	; produces the client/service skew, so verify this specific write landed
	; before anything downstream (above all the Version stamp) can run.
	ClearErrors
	File "${BIN_DIR}\DisplayXRClient.dll"
	IfErrors 0 client_dll_ok
	; #2075: a respawned probe can re-map the DLL between the writability
	; proof and this write. Nothing has been written yet, so go back to the
	; check (bounded) rather than fail a transient race as "broken".
	${If} $DxrDllWriteTries < 3
		IntOp $DxrDllWriteTries $DxrDllWriteTries + 1
		DetailPrint "DisplayXRClient.dll was re-opened by another process mid-write -- checking again (attempt $DxrDllWriteTries)..."
		Goto dll_check
	${EndIf}
	SetErrorLevel 2
	DetailPrint "FATAL: failed to write DisplayXRClient.dll."
	MessageBox MB_OK|MB_ICONSTOP "DisplayXR could not replace DisplayXRClient.dll.$\n$\nInstallation has been stopped rather than leave a runtime whose client and service are different builds." /SD IDOK
	; Nothing was written (the client DLL write is the first File), so the
	; old service binary is still intact and safe to restart.
	Call DxrRestoreServiceOnAbort
	Abort "Failed to write DisplayXRClient.dll -- installation aborted."
client_dll_ok:

	; Install service (needed for Chrome WebXR and other sandboxed apps)
	File /nonfatal "${BIN_DIR}\displayxr-service.exe"

	; The conversion-host satellite (ADR-053 D5): the service spawns one per
	; conversion-provider DLL, from its own directory. /nonfatal: without it
	; every provider is hosted in the service (the documented fallback).
	File /nonfatal "${BIN_DIR}\displayxr-conversion-host.exe"

	; The viewer-tracking host (tracking-provider-discovery §4a): the service
	; runs the viewer-tracking provider in it, writing the shared pose page.
	; /nonfatal: without it the provider is hosted in the service (fallback).
	File /nonfatal "${BIN_DIR}\displayxr-tracking-host.exe"

	; Install manifest. Staged next to DisplayXRClient.dll in ${BIN_DIR}
	; (library_path ".\DisplayXRClient.dll", valid in this flat layout too);
	; the old top-level ${OUTPUT_DIR} copy is no longer produced.
	File "${BIN_DIR}\DisplayXR_win64.json"

	; Workspace controllers (the DisplayXR shell, third-party verticals, …)
	; ship as their own products with dedicated installers — see
	; docs/specs/workspace-controller-registration.md. The runtime owns no
	; specific workspace app and has nothing to install here.

	; The WebXR Bridge v2 metadata sideband was retired (#1180) — inline 3D via
	; the DisplayXR Browser is the supported authoring path. Sweep the orphan so
	; an upgrade over an install that shipped it does not leave a dead exe.
	Delete "$INSTDIR\displayxr-webxr-bridge.exe"

	; Sweep the retired DisplayXRSwitcher (#378). Its Start Menu shortcut was
	; removed at the time but the exe itself never was, so upgraded boxes kept
	; a years-old binary that still launched and still looked authoritative —
	; and it enumerated runtimes from AvailableRuntimes alone, so it could not
	; show a competing runtime that had grabbed ActiveRuntime without
	; registering. Someone used it to diagnose exactly that and it reported
	; nothing wrong. `displayxr-cli runtime` replaces it.
	Delete "$INSTDIR\DisplayXRSwitcher.exe"

	; Sweep the retired ImGui Control Panel. The DXR Dashboard below
	; replaced it, and an in-place upgrade would otherwise leave the old exe
	; (and its Start Menu shortcut) behind — still launchable, still looking
	; current. The SDL2.dll it used stays: displayxr-service.exe and
	; DisplayXRClient.dll import it too (debug GUI / qwerty), via the *.dll
	; sweep below.
	Delete "$INSTDIR\displayxr-control-panel.exe"
	Delete "$SMPROGRAMS\DisplayXR\DisplayXR Control Panel.lnk"
	; The Dashboard's shortcut before the "DXR <App>" rename; the shortcut is
	; now "DXR Dashboard.lnk" (created in the shortcuts section).
	Delete "$SMPROGRAMS\DisplayXR\DisplayXR Dashboard.lnk"

	; Diagnostics CLI + DXR Dashboard GUI (the Dashboard shells out to
	; the CLI; together they replace the retired DisplayXRSwitcher — #378).
	; The Dashboard (src/dashboard, Avalonia/.NET, ADR-051 D4) is a
	; self-contained single-file exe. /nonfatal: a build without the .NET SDK
	; has no dashboard, and the installer still builds.
	File /nonfatal "${BIN_DIR}\displayxr-cli.exe"
	; #2704: dxr-get fetches/verifies/installs components from the signed catalog
	; (docs/specs/runtime/dxr-get.md). Standalone; nothing in the runtime loads it.
	File /nonfatal "${BIN_DIR}\dxr-get.exe"
	File /nonfatal "${BIN_DIR}\displayxr-dashboard.exe"

	; Sweep a STRAY vulkan-1.dll left by any pre-#105 install (#1229).
	;
	; Excluding it from the File sweep below stops us SHIPPING one, but it
	; never removed one that is already there — so a box that ever ran a
	; pre-#105 runtime (or took a vcpkg applocal hand-copy) stayed poisoned
	; across every subsequent upgrade. The runtime /DELAYLOADs vulkan-1.dll,
	; and delay-load resolution finds the copy next to DisplayXRClient.dll
	; before C:\Windows\System32 — so the stale loader wins forever.
	;
	; Observed on a lab box: a 1.3.290 stray from April shadowed the 1.4.341
	; system loader and access-violated inside the NVIDIA ICD during
	; vkEnumeratePhysicalDevices. EVERY Vulkan app died, the Windows event
	; log blamed nvoglv64.dll, and it survived a driver update, a runtime
	; update and a plug-in update because none of them touch this file.
	Delete "$INSTDIR\vulkan-1.dll"

	; Install runtime DLL dependencies (exclude vulkan-1.dll — the system copy
	; in SYSTEM32 is sufficient, and shipping our own risks version conflicts
	; and interaction with third-party Vulkan implicit layers. See issue #105.
	; Also exclude SimulatedReality*.dll: those belong to the Leia plug-in
	; installer per ADR-019 / issue #256; they can sit in _package/bin/ as
	; build leftovers from older drv_leia static-link builds, but the
	; runtime installer must NOT ship them.)
	;
	; Note: the wildcard sweep is non-recursive. The plug-in DLLs that live
	; under `_package\bin\plugins\` are installed explicitly below — the
	; sim-display fallback is part of the runtime distribution, while the
	; Leia plug-in ships in its own installer (see plan §4.6 / issue #256).
	File /nonfatal /x "vulkan-1.dll" /x "SimulatedReality*.dll" "${BIN_DIR}\*.dll"

	; -----------------------------------------------------------------
	; Vendor plug-in: sim-display (ADR-019 / issue #256).
	;
	; The sim-display plug-in is the vendor-neutral fallback (probe
	; always succeeds; ProbeOrder=200 so it runs after all vendor
	; plug-ins). It ships in the runtime installer because it's
	; conceptually part of the runtime distribution.
	;
	; Vendor plug-ins (DisplayXR-<Vendor>.dll) are
	; installed by their own installers, which register themselves
	; under the same `HKLM\Software\DisplayXR\DisplayProcessors\*`
	; root. Those registrations belong to the plug-in, not to us
	; (install-order epic #1803): a plug-in may be installed BEFORE the
	; runtime, so its subkey can pre-exist here and is simply adopted.
	; This section writes ONLY the sim-display subkey and never deletes
	; or rewrites a vendor entry, so vendor registrations survive every
	; runtime install, repair and upgrade. The runtime uninstaller
	; likewise removes only the sim-display subkey (see Section
	; "Uninstall").
	; -----------------------------------------------------------------
	SetOutPath "$INSTDIR\plugins"
	File "${BIN_DIR}\plugins\DisplayXR-SimDisplay.dll"
	SetOutPath "$INSTDIR"

	WriteRegStr HKLM "Software\DisplayXR\DisplayProcessors\sim-display" \
		"Binary" "$INSTDIR\plugins\DisplayXR-SimDisplay.dll"
	WriteRegStr HKLM "Software\DisplayXR\DisplayProcessors\sim-display" \
		"DisplayName" "DXR Sim Display"
	WriteRegStr HKLM "Software\DisplayXR\DisplayProcessors\sim-display" \
		"Vendor" "DisplayXR"
	WriteRegStr HKLM "Software\DisplayXR\DisplayProcessors\sim-display" \
		"Version" "${VERSION}"
	WriteRegDWORD HKLM "Software\DisplayXR\DisplayProcessors\sim-display" \
		"ProbeOrder" 200
	; No UninstallString — sim-display is owned by this runtime
	; installer; the runtime uninstaller drops this subkey + its DLL
	; directly.

	; -----------------------------------------------------------------
	; Reference input + conversion providers (ADR-054 §2 clause 3: every
	; component class ships its sim_* reference so the system runs with
	; no hardware, no vendor and no model — the macOS .pkg and the Linux
	; packages already did; Windows shipped only sim-display until now).
	;
	; Registering them changes NOTHING for a user: both providers decline
	; at probe unless their ENABLE setting is on (sim-input:
	; `displayxr-cli input set sim-input ENABLE 1` / DXR_INPUT_SIM_INPUT_ENABLE;
	; sim-conversion: `displayxr-cli conv set sim-conversion ENABLE 1` /
	; DXR_CONV_SIM_CONVERSION_ENABLE), so qwerty keeps the hand roles and
	; the vendor / open conversion providers keep every task. Same "only
	; our rows" discipline as sim-display: this section writes exactly the
	; two subkeys below and the uninstaller removes exactly those two.
	; -----------------------------------------------------------------
	SetOutPath "$INSTDIR\plugins"
	File "${BIN_DIR}\plugins\DisplayXR-SimInput.dll"
	; The stylus reference provider (ADR-034 Amendment 8): registered like
	; sim-input and just as inert -- probe() declines unless
	; `displayxr-cli input set sim-stylus ENABLE 1` / DXR_INPUT_SIM_STYLUS_ENABLE.
	File "${BIN_DIR}\plugins\DisplayXR-SimStylus.dll"
	File "${BIN_DIR}\plugins\DisplayXR-SimConversion.dll"
	; The gamepad input provider (ADR-034 / ADR-054): XInput, presence-gated
	; — inert until a pad is attached, then the pad takes the gamepad role,
	; drives the rig and (by default) holds the hand roles with an emulated
	; controller pair. ProbeOrder 150: a real tracking vendor (50) outranks
	; it, it outranks sim-input (200). Allowlisted below with the sims.
	File "${BIN_DIR}\plugins\DisplayXR-Gamepad.dll"
	; The viewer-tracking reference provider (ADR-054 N6, sim-tracking): the
	; DLL is staged and allowlisted but deliberately NOT registered — no
	; TrackingProviders row is written, so the tracking class stays empty
	; and no screen changes behaviour (tracking-provider-discovery.md §10.7).
	; A developer registers it by hand (row Binary = this path) and turns it
	; on with `displayxr-cli tracking set sim-tracking ENABLE 1`.
	File "${BIN_DIR}\plugins\DisplayXR-SimTracking.dll"
	; ADR-053 P4 (#2108): the sim's fake model pack (its DOWNLOAD_MS knob
	; drives the model store's write protocol through it).
	File "${BIN_DIR}\plugins\sim-conversion.models.json"
	SetOutPath "$INSTDIR\plugins\sim-conversion-blobs"
	File /r "${BIN_DIR}\plugins\sim-conversion-blobs\*.*"
	SetOutPath "$INSTDIR"

	WriteRegStr HKLM "Software\DisplayXR\InputProviders\sim-input" \
		"Binary" "$INSTDIR\plugins\DisplayXR-SimInput.dll"
	WriteRegStr HKLM "Software\DisplayXR\InputProviders\sim-input" \
		"DisplayName" "DXR Sim Input"
	WriteRegStr HKLM "Software\DisplayXR\InputProviders\sim-input" \
		"Vendor" "DisplayXR"
	WriteRegDWORD HKLM "Software\DisplayXR\InputProviders\sim-input" \
		"ProbeOrder" 200
	; Version LAST — the "row complete" marker (input-provider-discovery.md §3).
	WriteRegStr HKLM "Software\DisplayXR\InputProviders\sim-input" \
		"Version" "${VERSION}"

	WriteRegStr HKLM "Software\DisplayXR\InputProviders\sim-stylus" \
		"Binary" "$INSTDIR\plugins\DisplayXR-SimStylus.dll"
	WriteRegStr HKLM "Software\DisplayXR\InputProviders\sim-stylus" \
		"DisplayName" "DXR Sim Stylus"
	WriteRegStr HKLM "Software\DisplayXR\InputProviders\sim-stylus" \
		"Vendor" "DisplayXR"
	; 190: ahead of sim-input (200), so with both enabled the pen takes the
	; dominant hand and sim-input the other (per-hand arbitration).
	WriteRegDWORD HKLM "Software\DisplayXR\InputProviders\sim-stylus" \
		"ProbeOrder" 190
	WriteRegStr HKLM "Software\DisplayXR\InputProviders\sim-stylus" \
		"Version" "${VERSION}"

	WriteRegStr HKLM "Software\DisplayXR\InputProviders\gamepad" \
		"Binary" "$INSTDIR\plugins\DisplayXR-Gamepad.dll"
	WriteRegStr HKLM "Software\DisplayXR\InputProviders\gamepad" \
		"DisplayName" "DXR Gamepad"
	WriteRegStr HKLM "Software\DisplayXR\InputProviders\gamepad" \
		"Vendor" "DisplayXR"
	WriteRegDWORD HKLM "Software\DisplayXR\InputProviders\gamepad" \
		"ProbeOrder" 150
	WriteRegStr HKLM "Software\DisplayXR\InputProviders\gamepad" \
		"Version" "${VERSION}"

	WriteRegStr HKLM "Software\DisplayXR\ConversionProviders\sim-conversion" \
		"Binary" "$INSTDIR\plugins\DisplayXR-SimConversion.dll"
	WriteRegStr HKLM "Software\DisplayXR\ConversionProviders\sim-conversion" \
		"DisplayName" "DXR Sim Conversion"
	WriteRegStr HKLM "Software\DisplayXR\ConversionProviders\sim-conversion" \
		"Vendor" "DisplayXR"
	WriteRegDWORD HKLM "Software\DisplayXR\ConversionProviders\sim-conversion" \
		"ProbeOrder" 250
	; Packs is a REG_MULTI_SZ (NSIS has no native writer); the service
	; re-describes on Version, written after it (conversion spec §3.8).
	nsExec::ExecToLog '"$SYSDIR\reg.exe" add "HKLM\Software\DisplayXR\ConversionProviders\sim-conversion" /v Packs /t REG_MULTI_SZ /d "$INSTDIR\plugins\sim-conversion.models.json" /f /reg:64'
	Pop $0
	${If} $0 != 0
		DetailPrint "WARNING: could not write sim-conversion Packs (reg.exe exit $0); the provider still registers."
	${EndIf}
	WriteRegStr HKLM "Software\DisplayXR\ConversionProviders\sim-conversion" \
		"Version" "${VERSION}"

	; ADR-054 N4b: the digests of the three plug-in DLLs just written, so
	; the enforcing provenance gate admits them even when this build is
	; unsigned (installer/gen_allowlist_nsh.cmake, same list as above).
	; Rows a previous runtime installer wrote go first: their DLLs were just
	; overwritten, so their digests now admit nothing we ship.
	Call DxrAllowlistPurgeOwnRows
	!insertmacro DXR_ALLOWLIST_WRITE

	; -----------------------------------------------------------------
	; #902: VK_LAYER_DXR_queue_lock — per-queue submit serialization so
	; the #868 late-weave repaint can share the app's VkQueue on GPUs
	; whose graphics family exposes a SINGLE queue (Intel iGPUs, AMD).
	;
	; Without this the compositor cannot get a runtime-owned queue, falls
	; to tier 3 (pacing only), and logs "repaint disabled" — silently. So
	; every single-graphics-queue GPU in the field simply never had the
	; late-weave repaint. The layer was built but never packaged.
	;
	; The manifest ships beside the DLL and its library_path is RELATIVE,
	; so the pair relocates with $INSTDIR. The ExplicitLayers key is
	; required on Windows because VK_LAYER_PATH is ignored for elevated
	; processes — an env var alone would work for some apps and not
	; others, which is worse than not shipping it.
	;
	; The layer is an OPTIMIZATION, never a requirement: the runtime
	; resolves it by a marker handshake (vkGetQueueLockMarkerDXR) and
	; degrades to tier 3 if it is missing, so a failed registration
	; costs pacing, never correctness.
	; -----------------------------------------------------------------
	; The manifest is GENERATED HERE, not shipped, because library_path must
	; be ABSOLUTE. The Windows loader hands it to LoadLibrary: "./name.dll"
	; and a bare "name.dll" both fail with error 87 (ERROR_INVALID_PARAMETER),
	; and the failure reaches the app as VK_ERROR_OUT_OF_HOST_MEMORY at
	; vkCreateInstance — naming neither the layer nor the path. Measured with
	; VK_LOADER_DEBUG=layer against a real install; the relative form in the
	; spec is not what this loader accepts from a registry-discovered manifest.
	;
	; Forward slashes: JSON would need every backslash doubled, and LoadLibrary
	; accepts '/' on Windows, so converting sidesteps the escaping entirely.
	File "${BIN_DIR}\VkLayer_DXR_queue_lock.dll"
	${WordReplace} "$INSTDIR" "\" "/" "+" $R9
	FileOpen $R8 "$INSTDIR\VkLayer_DXR_queue_lock.json" w
	; One line on purpose: JSON ignores whitespace, and it keeps every
	; quote/backslash out of NSIS escaping.
	FileWrite $R8 '{"file_format_version":"1.2.0","layer":{"name":"VK_LAYER_DXR_queue_lock",'
	FileWrite $R8 '"type":"GLOBAL","library_path":"$R9/VkLayer_DXR_queue_lock.dll",'
	FileWrite $R8 '"api_version":"1.3.0","implementation_version":"1",'
	FileWrite $R8 '"description":"DisplayXR per-queue submit serialization for the late-weave repaint (#902)"}}'
	FileClose $R8
	WriteRegDWORD HKLM "Software\Khronos\Vulkan\ExplicitLayers" "$INSTDIR\VkLayer_DXR_queue_lock.json" 0

	; Create AppData directories
	CreateDirectory "$APPDATA\DisplayXR"

	; Write registry keys
	WriteRegStr HKLM "Software\DisplayXR\Runtime" "InstallPath" "$INSTDIR"
	WriteRegStr HKLM "Software\DisplayXR\Runtime" "Version" "${VERSION}"

	; ADR-064: the class ABI majors this runtime implements (from the class
	; headers, via installer/CMakeLists.txt). dxr-get reads them to refuse a
	; catalog item whose plug-in the loader would reject (ADR-020) instead of
	; installing it. The uninstaller removes them with the Runtime key.
	; RuntimeVersion says which runtime wrote them: an older runtime installed
	; over this one does not know the key and leaves it behind, so dxr-get
	; trusts the values only while this stamp equals Runtime\Version.
	DeleteRegKey HKLM "Software\DisplayXR\Runtime\Abi"
	WriteRegStr HKLM "Software\DisplayXR\Runtime\Abi" "RuntimeVersion" "${VERSION}"
	!ifdef ABI_DISPLAY_PROCESSOR
		WriteRegDWORD HKLM "Software\DisplayXR\Runtime\Abi" "display_processor" ${ABI_DISPLAY_PROCESSOR}
	!endif
	!ifdef ABI_INPUT_PROVIDER
		WriteRegDWORD HKLM "Software\DisplayXR\Runtime\Abi" "input_provider" ${ABI_INPUT_PROVIDER}
	!endif
	!ifdef ABI_CONVERSION_PROVIDER
		WriteRegDWORD HKLM "Software\DisplayXR\Runtime\Abi" "conversion_provider" ${ABI_CONVERSION_PROVIDER}
	!endif
	!ifdef ABI_TRACKING_PROVIDER
		WriteRegDWORD HKLM "Software\DisplayXR\Runtime\Abi" "tracking_provider" ${ABI_TRACKING_PROVIDER}
	!endif

	; ADR-053 P4 (#2108): the runtime-owned conversion model store. Root order
	; as the runtime resolves it: an existing Models\Path, else the browser's
	; ModelsPath (adopted, so its blobs are not downloaded twice), else
	; %ProgramData%\DisplayXR\Models. Writing Models\Path + the owner marker
	; is what tells a browser uninstaller not to delete blobs\ any more.
	ReadRegStr $R2 HKLM "Software\DisplayXR\Models" "Path"
	${If} $R2 == ""
		ReadRegStr $R2 HKLM "Software\DisplayXR\Browser" "ModelsPath"
	${EndIf}
	${If} $R2 == ""
		ReadEnvStr $R3 "ProgramData"
		${If} $R3 == ""
			StrCpy $R3 "C:\ProgramData"
		${EndIf}
		StrCpy $R2 "$R3\DisplayXR\Models"
	${EndIf}
	WriteRegStr HKLM "Software\DisplayXR\Models" "Path" "$R2"
	; `conv models init` creates a missing root with the store ACL (Users read +
	; create-files, AppContainer read) and the marker; an existing root keeps its ACL.
	IfFileExists "$INSTDIR\displayxr-cli.exe" 0 +3
		nsExec::ExecToLog '"$INSTDIR\displayxr-cli.exe" conv models init --root "$R2"'
		Pop $R3
	CreateDirectory "$R2\blobs"
	ClearErrors
	FileOpen $R3 "$R2\displayxr-runtime.owner" w
	${IfNot} ${Errors}
		FileWrite $R3 "displayxr-runtime$\n"
		FileClose $R3
	${EndIf}
	DetailPrint "Conversion model store: $R2"

	; #2704 ActiveRuntime rule. A fresh install claims ActiveRuntime, as
	; always. An UPGRADE does not take it back from another runtime the user
	; deliberately activated: component installers can now chain this one
	; silently through dxr-get (e.g. the DisplayXR Browser installing a missing
	; or old runtime), and silently flipping a user's SteamVR/Oculus selection
	; is the land-grab the "re-assert at install time only" rule avoids.
	;   /KEEPACTIVERUNTIME   never write it
	;   /FORCEACTIVERUNTIME  always write it (the bundle's explicit repair)
	; A value that is ours (any path containing \DisplayXR\), empty, or that
	; names a manifest that no longer exists is always (re)claimed.
	StrCpy $DxrClaimActiveRuntime 1
	${GetParameters} $R0
	ClearErrors
	${GetOptions} $R0 "/KEEPACTIVERUNTIME" $R1
	${IfNot} ${Errors}
		StrCpy $DxrClaimActiveRuntime 0
		DetailPrint "ActiveRuntime left unchanged (/KEEPACTIVERUNTIME)."
	${Else}
		ClearErrors
		${GetOptions} $R0 "/FORCEACTIVERUNTIME" $R1
		${If} ${Errors}
		${AndIf} $DxrPrevRuntimeVersion != ""
			ReadRegStr $R2 HKLM "Software\Khronos\OpenXR\1" "ActiveRuntime"
			${If} $R2 != ""
			${AndIf} ${FileExists} "$R2"
				; WordFind, not this file's StrStr helper: StrStr's epilogue
				; (Exch $0) trades a value with the caller's stack and so
				; corrupts it. "E#" sets the error flag when the delimiter
				; is absent; the match is case-insensitive, like paths.
				ClearErrors
				${WordFind} "$R2" "\DisplayXR\" "E#" $R3
				${If} ${Errors}
					StrCpy $DxrClaimActiveRuntime 0
					DetailPrint "ActiveRuntime points at another runtime ($R2); this upgrade leaves it. Switch back with: displayxr-cli runtime activate"
				${EndIf}
			${EndIf}
		${EndIf}
	${EndIf}

	${If} $DxrClaimActiveRuntime == 1
		; Set as active OpenXR runtime (still in 64-bit view from section-start
		; SetRegView; explicit no-op kept for clarity).
		WriteRegStr HKLM "Software\Khronos\OpenXR\1" "ActiveRuntime" "$INSTDIR\DisplayXR_win64.json"

		; Advertise ourselves in AvailableRuntimes so OTHER vendors' runtime
		; switchers can list and select DisplayXR. Writing only ActiveRuntime
		; makes us the active runtime but leaves us invisible to every tool that
		; enumerates this key, so a user who switched away had no supported way
		; back except re-running this installer.
		WriteRegDWORD HKLM "Software\Khronos\OpenXR\1\AvailableRuntimes" "$INSTDIR\DisplayXR_win64.json" 0

		; ...and in the 32-bit view, which 32-bit OpenXR apps read INSTEAD of the
		; one above. Writing only the 64-bit view leaves a box where 64-bit apps
		; use one runtime and 32-bit apps use whatever last wrote WOW6432Node —
		; observed in the field as a machine whose 32-bit value still pointed at a
		; runtime uninstalled months earlier.
		SetRegView 32
		WriteRegStr HKLM "Software\Khronos\OpenXR\1" "ActiveRuntime" "$INSTDIR\DisplayXR_win64.json"
		WriteRegDWORD HKLM "Software\Khronos\OpenXR\1\AvailableRuntimes" "$INSTDIR\DisplayXR_win64.json" 0
		SetRegView 64

		; A per-user ActiveRuntime silently outranks everything written above, so
		; a stale HKCU value would make this whole section a no-op from the app's
		; point of view. Drop it; per-user selection is not something any
		; DisplayXR component sets.
		DeleteRegValue HKCU "Software\Khronos\OpenXR\1" "ActiveRuntime"
		SetRegView 32
		DeleteRegValue HKCU "Software\Khronos\OpenXR\1" "ActiveRuntime"
		SetRegView 64
	${Else}
		; Still advertise ourselves so other runtimes' switchers can list DisplayXR.
		WriteRegDWORD HKLM "Software\Khronos\OpenXR\1\AvailableRuntimes" "$INSTDIR\DisplayXR_win64.json" 0
		SetRegView 32
		WriteRegDWORD HKLM "Software\Khronos\OpenXR\1\AvailableRuntimes" "$INSTDIR\DisplayXR_win64.json" 0
		SetRegView 64
	${EndIf}

	; PATH is intentionally not modified. DisplayXRClient.dll's third-party
	; transitive deps that previously *required* $INSTDIR on PATH are gone:
	; cjson is compiled in from bundled source and pthreads is statically
	; linked via the vcpkg overlay triplet at
	; cmake/vcpkg-overlay-triplets/x64-windows.cmake. SDL2.dll (imported by
	; displayxr-service.exe and DisplayXRClient.dll for the debug GUI /
	; qwerty input) sits next to both in $INSTDIR, so it resolves via the
	; module's own directory without PATH.
	;
	; Under the vendor plug-in architecture (ADR-019 / issue #256), the
	; runtime DLL has zero vendor identifiers in its link line — no SR
	; static or delay-load imports. The runtime installer therefore
	; excludes SimulatedReality*.dll from the wildcard above; those ship
	; with the DisplayXR-LeiaSR plug-in installer instead. The runtime
	; ships only the in-tree sim_display plug-in (DisplayXR-SimDisplay.dll
	; under plugins\), plus openxr_loader.dll and runtime/service exes.
	;
	; The uninstaller still runs un.RemoveFromPath to clean up entries
	; written by older installer versions.

	; Enable D3D11 native compositor by default
	; This bypasses Vulkan and avoids D3D11<->Vulkan interop issues on Intel GPUs
	WriteRegExpandStr HKLM "SYSTEM\CurrentControlSet\Control\Session Manager\Environment" \
		"OXR_ENABLE_D3D11_NATIVE_COMPOSITOR" "1"

	; Broadcast environment change to running applications
	SendMessage ${HWND_BROADCAST} ${WM_SETTINGCHANGE} 0 "STR:Environment" /TIMEOUT=5000

	; Write uninstaller. In a signed build, install the pre-signed uninstaller
	; produced by the inner pass (two-pass signing — see the code-signing block
	; in the header). Otherwise (unsigned build / CI) write it normally.
!ifdef USE_PRESIGNED_UNINST
	File "/oname=Uninstall.exe" "$%TEMP%\Uninstall.exe"
!else
	WriteUninstaller "$INSTDIR\Uninstall.exe"
!endif

	; Add to Add/Remove Programs
	WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\DisplayXR" \
		"DisplayName" "DisplayXR OpenXR Runtime"
	WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\DisplayXR" \
		"UninstallString" "$\"$INSTDIR\Uninstall.exe$\""
	WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\DisplayXR" \
		"QuietUninstallString" "$\"$INSTDIR\Uninstall.exe$\" /S"
	WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\DisplayXR" \
		"InstallLocation" "$INSTDIR"
	WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\DisplayXR" \
		"DisplayIcon" "$INSTDIR\displayxr-service.exe"
	WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\DisplayXR" \
		"Publisher" "DisplayXR"
	WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\DisplayXR" \
		"DisplayVersion" "${VERSION}"
	WriteRegDWORD HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\DisplayXR" \
		"VersionMajor" ${VERSION_MAJOR}
	WriteRegDWORD HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\DisplayXR" \
		"VersionMinor" ${VERSION_MINOR}
	WriteRegDWORD HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\DisplayXR" \
		"NoModify" 1
	WriteRegDWORD HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\DisplayXR" \
		"NoRepair" 1

	; Calculate installed size
	${GetSize} "$INSTDIR" "/S=0K" $0 $1 $2
	IntFmt $0 "0x%08X" $0
	WriteRegDWORD HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\DisplayXR" \
		"EstimatedSize" "$0"

	; Auto-start displayxr-service at user logon via Run registry key.
	; Chrome's AppContainer sandbox blocks the OpenXR loader from launching the
	; service on-demand (ACCESS_DENIED), so we pre-launch it at logon (issue #68).
	; Uses HKLM Run key so it starts for all users (installer already requires admin).
	; Also remove any legacy scheduled task from older installs.
	IfFileExists "$INSTDIR\displayxr-service.exe" 0 skip_service_autostart
		; Remove legacy scheduled task if it exists (from pre-v25.0.1 installs)
		!insertmacro DXR_DELETE_LEGACY_TASK

		; Register in HKLM Run key (starts in user session with GPU/tray access).
		; This section runs in the 64-bit view (SetRegView 64 at section start).
		DetailPrint "Registering DisplayXR Service for auto-start..."
		; --autostart lets the service distinguish this logon auto-start from a
		; manual launch, so the "Start on login" tray toggle only gates the
		; former (#806).
		WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\Run" \
			"DisplayXR Service" "$\"$INSTDIR\displayxr-service.exe$\" --autostart"
		; Drop any stale 32-bit (WOW6432Node) Run entry from an interim installer
		; that wrote it before this section used SetRegView 64. Windows fires both
		; views at logon, so a leftover 32-bit copy double-launches the service.
		; Doing this on install (not just uninstall) fixes affected machines on a
		; plain upgrade, without requiring a full uninstall/reinstall.
		SetRegView 32
		DeleteRegValue HKLM "Software\Microsoft\Windows\CurrentVersion\Run" "DisplayXR Service"
		SetRegView 64

		; Start the service immediately so it's available without relogon.
		; #461: '/NOSTART' suppresses ONLY this immediate launch (the Run key
		; above is still written). The bundle installer passes it so the
		; service can't be holding plug-in DLLs mapped when later chain
		; components (e.g. the Leia plug-in) replace them — NSIS /S installs
		; skip locked files SILENTLY, leaving registry/disk version skew.
		; The bundle restarts the service once at the end of the chain (#342).
		; Unknown switches are ignored by older installers, so passing
		; /NOSTART is always safe for the caller.
		${GetParameters} $R0
		ClearErrors
		${GetOptions} $R0 "/NOSTART" $R1
		${IfNot} ${Errors}
			DetailPrint "Skipping immediate service start (/NOSTART)."
		${Else}
			DetailPrint "Starting DisplayXR Service..."
			; #1478: this installer runs elevated, so a plain Exec would hand the
			; service a High-integrity token. The IPC layer assumes the service is
			; Medium (clients are Medium or Low; a Medium client cannot
			; OpenProcess(PROCESS_DUP_HANDLE) a High service, and every child the
			; service spawns would inherit the elevation). Route the launch through
			; the user's explorer.exe, which is Medium, so the service starts the
			; same way the logon Run key starts it.
			; This is the ONLY place this installer starts the service, and it
			; must stay explorer.exe-routed (install-order epic #1803, R-f): the
			; service is long-lived and nothing later in an install sequence
			; (vendor plug-in installers run before or after us, in any order)
			; demotes it, so a High-integrity instance started here would keep
			; every Medium app from connecting until the next restart/logon.
			; #2805: the command line here is NOT the Run key's, on purpose. Do
			; not add --autostart: it is the logon marker, and its one effect in
			; the service is to exit when the user turned "Start on login" off,
			; so an upgrade would then stop a hand-started service for good.
			; explorer.exe is given the program only, so this route carries no
			; arguments in any case. The instance started here is the same tray
			; daemon as the logon one (docs/architecture/service-architecture.md
			; section 1.1).
			Exec 'explorer.exe "$INSTDIR\displayxr-service.exe"'
		${EndIf}
	skip_service_autostart:
	; #2713: past every abort point. From here on the post-install start is
	; governed by /NOSTART alone, so the abort backstop must not fire.
	StrCpy $DxrServiceWasRunning "0"

	; Save installation log to install directory. DumpLog copies the details
	; list, which a silent install does not have: /S used to write nothing and
	; leave the log of an EARLIER run in place, reading as this one's. A silent
	; run now replaces it with a short record of its own (the catalog section
	; appends its outcome, Catalog.nsh).
	${If} ${Silent}
		${GetParameters} $R0
		${GetTime} "" "L" $0 $1 $2 $3 $4 $5 $6
		ClearErrors
		FileOpen $R1 "$INSTDIR\install.log" w
		${IfNot} ${Errors}
			FileWrite $R1 "DisplayXR Setup ${VERSION}: silent install (/S), $2-$1-$0 $4:$5:$6.$\r$\n"
			FileWrite $R1 "A silent install keeps no detail log. This file replaces the log of any earlier run.$\r$\n"
			FileWrite $R1 "Parameters: $R0$\r$\n"
			FileWrite $R1 "The DisplayXR Runtime was installed to $INSTDIR.$\r$\n"
			FileClose $R1
		${EndIf}
		ClearErrors
	${Else}
		StrCpy $0 "$INSTDIR\install.log"
		Push $0
		Call DumpLog
	${EndIf}

SectionEnd

; ADR-064 §8: the catalog component slots and the section that installs the
; chosen ones. Here, between the runtime and the conversion models, on purpose:
; dxr-get and the runtime's registry Version exist by now, and the models
; section below prefers the pack of an open conversion provider installed here.
!insertmacro DXR_CATALOG_SECTIONS

; #2234: resolve the default conversion pack into $R2 (precedence in the
; "Conversion model store" block near the top). Scratch: $R4-$R7.
Function DxrResolveModelsPack
	${GetParameters} $R4
	ClearErrors
	${GetOptions} $R4 "/MODELSPACK=" $R5
	${IfNot} ${Errors}
		StrCpy $R2 $R5
		DetailPrint "Conversion models: pack from /MODELSPACK=: $R2"
		Return
	${EndIf}
!ifdef DXR_MODELS_PACK_URL_OVERRIDDEN
	StrCpy $R2 "${DXR_MODELS_PACK_URL}"
	DetailPrint "Conversion models: pack from the build-time DXR_MODELS_PACK_URL: $R2"
	Return
!endif
	; The installed open provider's Packs value. NSIS's ReadRegStr cannot read
	; a REG_MULTI_SZ, so RegGetValueW: RRF_RT_REG_MULTI_SZ (0x20) |
	; RRF_SUBKEY_WOW6464KEY (0x10000) reads the 64-bit view without touching
	; SetRegView, and the buffer's first NUL-terminated string is the first
	; entry. HKLM = 0x80000002 (this installer is a 32-bit process). Size is
	; in bytes: NSIS_MAX_STRLEN UTF-16 units, what System allocates for w .R5.
	StrCpy $R5 ""
	IntOp $R6 ${NSIS_MAX_STRLEN} * 2
	System::Call 'advapi32::RegGetValueW(p 0x80000002, w "${DXR_OPEN_CONVERSION_ROW}", w "Packs", i 0x00010020, p 0, w .R5, *i R6 R6) i .R7'
	${If} $R7 == 0
	${AndIf} $R5 != ""
		${If} ${FileExists} "$R5"
			StrCpy $R2 $R5
			DetailPrint "Conversion models: pack from the installed open provider (Packs): $R2"
			Return
		${EndIf}
		DetailPrint "Conversion models: the open provider's Packs entry $R5 does not exist; using the pinned pack URL."
	${EndIf}
	StrCpy $R2 "${DXR_MODELS_PACK_URL}"
	DetailPrint "Conversion models: pack from displayxr-conversion-open ${DXR_CONVERSION_OPEN_TAG}: $R2"
FunctionEnd

; ADR-053 P4 (#2108): pre-fetch the default conversion pack (the small video-
; and still-depth models and the inpainter). Fail soft: a blob that does not
; download is fetched on first use (it shows as DOWNLOADING), and the install
; always succeeds. A stamped blob is skipped without hashing, never replaced
; (a running process may have it mapped).
Section "Conversion models (default pack)" SecModels
	${GetParameters} $R0
	ClearErrors
	${GetOptions} $R0 "/NOMODELS" $R1
	${IfNot} ${Errors}
		DetailPrint "Conversion models: skipped (/NOMODELS)."
		Goto models_done
	${EndIf}
	Call DxrResolveModelsPack
	DetailPrint "Conversion models: pre-fetching the default pack from $R2"
	; #2841: bounded like the catalog's dxr-get calls. The fetch prints a line
	; per progress step, so ten minutes of silence means it is stuck; the
	; models then download on first use, as on any other failure.
	Push "models: conv models fetch - started"
	Call DxrStepLog
	nsExec::ExecToLog /TIMEOUT=600000 '"$INSTDIR\displayxr-cli.exe" conv models fetch "$R2" --prefetch --installer'
	Pop $R3
	Push "models: conv models fetch - returned $R3"
	Call DxrStepLog
	${If} $R3 == "timeout"
		DetailPrint "Conversion models: the pre-fetch stopped answering and was ended after 10 minutes without output; the missing models download on first use."
	${ElseIf} $R3 != 0
		DetailPrint "Conversion models: pre-fetch incomplete (exit $R3); the missing models download on first use."
	${EndIf}
	models_done:
SectionEnd

; There is no "large still-depth model" component any more. It asked
; `conv models fetch` for a model the default pack does not carry, so it
; fetched nothing. A model outside the default pack is fetched on first use
; or with `displayxr-cli conv models fetch`. No switch ever named the
; component, so there is nothing to keep accepting.

Section "Start Menu Shortcuts" SecShortcuts
	CreateDirectory "$SMPROGRAMS\DisplayXR"

	; Workspace controllers add their own Start Menu shortcuts from their
	; respective installers.

	; Dashboard shortcut (replaces the retired Runtime Switcher — #378 — and
	; the retired Control Panel, whose stale shortcut the install section
	; sweeps)
	IfFileExists "$INSTDIR\displayxr-dashboard.exe" 0 +2
		CreateShortCut "$SMPROGRAMS\DisplayXR\DXR Dashboard.lnk" "$INSTDIR\displayxr-dashboard.exe"

	CreateShortCut "$SMPROGRAMS\DisplayXR\Uninstall DisplayXR.lnk" "$INSTDIR\Uninstall.exe"
SectionEnd

;--------------------------------
; Uninstaller helpers (clean-box uninstall)

Var DxrProgramData
Var DxrPruneDepth

; un.DxrPruneEmptyDirs — remove every EMPTY directory under the path on the
; stack (at most four levels down), then the path itself if it is empty.
; Plain RMDir, never /r: a directory that still holds a file anywhere below
; it fails to go and stays, so another product's files, a kept model store
; and anything we do not know about all survive. The depth cap keeps a
; junction loop from recursing forever.
Function un.DxrPruneEmptyDirs
	Exch $0 ; directory
	Push $1 ; find handle
	Push $2 ; entry
	IntOp $DxrPruneDepth $DxrPruneDepth + 1
	${If} $DxrPruneDepth <= 4
		ClearErrors
		FindFirst $1 $2 "$0\*"
		prune_loop:
			StrCmp $2 "" prune_done
			StrCmp $2 "." prune_next
			StrCmp $2 ".." prune_next
			${If} ${FileExists} "$0\$2\*.*"
				Push "$0\$2"
				Call un.DxrPruneEmptyDirs
			${EndIf}
		prune_next:
			FindNext $1 $2
			Goto prune_loop
		prune_done:
		FindClose $1
	${EndIf}
	RMDir "$0"
	IntOp $DxrPruneDepth $DxrPruneDepth - 1
	Pop $2
	Pop $1
	Pop $0
FunctionEnd

; un.DxrPruneOrphanControllers — after the file sweep, drop each
; WorkspaceControllers\<id> registration whose Binary no longer exists (or
; that names none), then the parent key if nothing is left. A controller
; whose binary is still on disk is a live, separately installed product
; (its own Add/Remove Programs entry): its registration stays (#1803).
Function un.DxrPruneOrphanControllers
	Push $0 ; index
	Push $1 ; subkey
	Push $2 ; Binary
	Push $3 ; first char
	StrCpy $0 0
	orphan_loop:
		ClearErrors
		EnumRegKey $1 HKLM "Software\DisplayXR\WorkspaceControllers" $0
		StrCmp $1 "" orphan_done
		ReadRegStr $2 HKLM "Software\DisplayXR\WorkspaceControllers\$1" "Binary"
		StrCpy $3 $2 1
		${If} $3 == '$\"'
			StrCpy $2 $2 "" 1
			StrCpy $2 $2 -1
		${EndIf}
		${If} $2 != ""
		${AndIf} ${FileExists} "$2"
			DetailPrint "Workspace controller $1 is still installed ($2): its registration stays."
			IntOp $0 $0 + 1
		${Else}
			DetailPrint "Removing the registration of workspace controller $1 (its binary is gone)."
			DeleteRegKey HKLM "Software\DisplayXR\WorkspaceControllers\$1"
			; the same index now names the next subkey
		${EndIf}
		Goto orphan_loop
	orphan_done:
	DeleteRegKey /ifempty HKLM "Software\DisplayXR\WorkspaceControllers"
	Pop $3
	Pop $2
	Pop $1
	Pop $0
FunctionEnd

;--------------------------------
; Uninstaller Section

Section "Uninstall"
	; Same 64-bit view as the install section — see Section "DisplayXR Runtime".
	SetRegView 64

	; ADR-053 P4 (#2108): the conversion model store outlives the runtime (other
	; consumers may share it): the blobs stay. Only the runtime's claim goes —
	; its owner marker and Models\Path. Never a recursive delete of the root.
	ReadRegStr $R2 HKLM "Software\DisplayXR\Models" "Path"
	${If} $R2 != ""
		Delete "$R2\displayxr-runtime.owner"
	${EndIf}
	DeleteRegKey HKLM "Software\DisplayXR\Models"

	; -----------------------------------------------------------------
	; Kill displayxr-service BEFORE touching any file: it maps
	; DisplayXRClient.dll, the sim-display plug-in and the workspace
	; controllers' runtime dependencies (#286). Remove auto-start
	; registration here too so the service doesn't get re-launched by
	; a re-logon mid-uninstall.
	; -----------------------------------------------------------------
	DetailPrint "Stopping DisplayXR Service..."
	nsExec::ExecToLog 'taskkill /f /im displayxr-service.exe'
	Pop $0
	!insertmacro DXR_KILL_IMAGE_QUIET "displayxr-conversion-host.exe"
	!insertmacro DXR_KILL_IMAGE_QUIET "displayxr-tracking-host.exe"
	DeleteRegValue HKLM "Software\Microsoft\Windows\CurrentVersion\Run" "DisplayXR Service"
	; Also clear the stale 32-bit (WOW6432Node) Run entry left by interim
	; installers that wrote it before this section moved to SetRegView 64.
	; Windows fires BOTH the 64-bit and 32-bit Run views at logon, so an
	; orphaned 32-bit copy double-launches the service (the second instance
	; bails on the single-instance pipe guard, but it's noise). Clean both
	; views, then restore the 64-bit view for the rest of the section.
	SetRegView 32
	DeleteRegValue HKLM "Software\Microsoft\Windows\CurrentVersion\Run" "DisplayXR Service"
	SetRegView 64
	!insertmacro DXR_DELETE_LEGACY_TASK

	; -----------------------------------------------------------------
	; Cascade-uninstall registered workspace controllers FIRST.
	;
	; Each workspace app (the DisplayXR shell, third-party verticals, …)
	; has registered its UninstallString at
	; HKLM\Software\DisplayXR\WorkspaceControllers\<id>. Run each one
	; silently before we touch the runtime files; their installers own
	; their own files and registry entries.
	;
	; We collect all UninstallStrings up-front into a pipe-delimited
	; buffer ($R0) because each chained uninstaller deletes its own
	; subkey, so EnumRegKey indices would shift mid-iteration.
	; -----------------------------------------------------------------
	DetailPrint "Discovering registered workspace controllers..."
	StrCpy $R0 ""
	StrCpy $9 0
	StrCpy $R9 0    ; entry count for the run-loop's exit condition
	cascade_collect_loop:
		EnumRegKey $1 HKLM "Software\DisplayXR\WorkspaceControllers" $9
		StrCmp $1 "" cascade_collect_done
		ReadRegStr $2 HKLM "Software\DisplayXR\WorkspaceControllers\$1" "UninstallString"
		${If} $2 != ""
			${If} $R0 == ""
				StrCpy $R0 "$2"
			${Else}
				StrCpy $R0 "$R0|$2"
			${EndIf}
			IntOp $R9 $R9 + 1
		${EndIf}
		IntOp $9 $9 + 1
		Goto cascade_collect_loop
	cascade_collect_done:

	${If} $R0 != ""
		; Use the count tracked during the collect phase as the exit
		; condition. Earlier we tried IfErrors after `${un.WordFind} +N`
		; (#286): WordFind doesn't reliably set the error flag past
		; word-count in the un. variant, so the loop spun infinitely
		; whenever the buffer had no `|` delimiter (single-entry case).
		; The earlier attempt before that (`${un.WordFind} ... "#" $R9`)
		; failed too because "#" returns the buffer string itself when
		; there's no delimiter, sending IntCmp to "done" — see #263 PR
		; comment. The count-during-collect approach sidesteps both.
		StrCpy $R8 1
		cascade_run_loop:
			IntCmp $R8 $R9 0 0 cascade_run_done
			${un.WordFind} "$R0" "|" "+$R8" $R7
			${If} $R7 != ""
				; $R7 has embedded quotes (the WriteRegStr in each
				; controller's installer stores `"path"`); strip them
				; then re-wrap so nsExec/cmd parses `"path" /S` cleanly.
				StrCpy $R6 $R7 1
				${If} $R6 == '$\"'
					StrCpy $R7 $R7 "" 1
					StrCpy $R7 $R7 -1
				${EndIf}
				DetailPrint "Uninstalling workspace controller: $R7"
				ExecWait '"$R7" /S' $5
				DetailPrint "  exit code: $5"
			${EndIf}
			IntOp $R8 $R8 + 1
			Goto cascade_run_loop
		cascade_run_done:

		; An NSIS uninstaller started without `_?=<dir>` copies itself to
		; %TEMP%, relaunches and returns at once, so ExecWait above only
		; waited for the launch: the controller deletes its subkey a moment
		; later. `_?=` is NSIS-only and would be an unknown argument to any
		; other controller's uninstaller, so instead wait, bounded (30 s),
		; for the registrations to go. Before this wait the /ifempty below
		; always ran too early and left an empty WorkspaceControllers key
		; behind on every machine that had the Shell.
		StrCpy $R8 0
		cascade_wait_loop:
			ClearErrors
			EnumRegKey $1 HKLM "Software\DisplayXR\WorkspaceControllers" 0
			StrCmp $1 "" cascade_wait_done
			IntCmp $R8 60 cascade_wait_done 0 cascade_wait_done
			Sleep 500
			IntOp $R8 $R8 + 1
			Goto cascade_wait_loop
		cascade_wait_done:
	${EndIf}

	; Drop the parent key only if every controller removed its own
	; subkey. A controller whose uninstaller failed (or has not finished
	; yet) keeps its files and its Add/Remove Programs entry, so its
	; registration must survive with them — deleting it would leave an
	; installed-but-invisible controller that a later bundle run
	; version-skips (install-order epic #1803). The runtime owns no
	; subkey here. A registration whose Binary is gone is pruned at the
	; end of this section, after the file sweep (DxrPruneOrphanControllers).
	DeleteRegKey /ifempty HKLM "Software\DisplayXR\WorkspaceControllers"
	; -----------------------------------------------------------------

	; -----------------------------------------------------------------
	; Display-processor plug-ins: remove ONLY our own registration.
	;
	; Install-order epic #1803 (R-a): a registered plug-in is a fact,
	; not a decision. Vendor plug-ins are separate products with their
	; own installers and Add/Remove Programs entries; they may be
	; installed before the runtime and may outlive it (a runtime
	; reinstall adopts their still-present registration). So this
	; uninstaller never runs a vendor UninstallString and never deletes
	; a vendor subkey — it removes the sim-display subkey it wrote,
	; plus the root PreferredPlugin override when that override can no
	; longer mean anything (it names sim-display, or a plug-in that is
	; no longer registered), then drops the root key only if nothing
	; else is left in it.
	; -----------------------------------------------------------------
	DeleteRegKey HKLM "Software\DisplayXR\DisplayProcessors\sim-display"
	; The two reference providers this installer registered (ADR-054 §2
	; clause 3). Only these subkeys: a vendor's or the open provider's row
	; under the same roots belongs to its own installer (#1803), and the
	; roots themselves are dropped only when nothing else is left in them.
	DeleteRegKey HKLM "Software\DisplayXR\InputProviders\sim-input"
	DeleteRegKey HKLM "Software\DisplayXR\InputProviders\sim-stylus"
	DeleteRegKey HKLM "Software\DisplayXR\InputProviders\gamepad"
	DeleteRegKey HKLM "Software\DisplayXR\ConversionProviders\sim-conversion"
	DeleteRegKey /ifempty HKLM "Software\DisplayXR\InputProviders"
	DeleteRegKey /ifempty HKLM "Software\DisplayXR\ConversionProviders"
	; ADR-054 N4b: the allowlist rows this installer wrote for its own DLL(s);
	; rows other installers or register_dev_plugin.bat wrote are left alone.
	; The purge also catches rows an older runtime installer left behind.
	Call un.DxrAllowlistPurgeOwnRows
	!insertmacro DXR_ALLOWLIST_REMOVE

	; -----------------------------------------------------------------
	; Machine state that means nothing without the runtime (clean-box
	; uninstall). This section runs only on a real uninstall: neither this
	; installer, the bundle's install/upgrade path nor dxr-get ever runs the
	; runtime's Uninstall.exe (an upgrade installs over the old files), so
	; none of this is lost on an update.
	;
	; Trust (Allowlist + the Enforce opt-out): the provenance gate is the
	; runtime's loader. With the runtime gone no row admits anything, and a
	; row another installer wrote for its own unsigned DLL is only useful to
	; a runtime that is no longer here. A component left installed keeps
	; working when the runtime comes back if it is signed (every release
	; is); an unsigned dev build is re-allowlisted by re-running
	; register_dev_plugin.bat or its own installer. An admin's Enforce=0
	; opt-out is a security relaxation and must not silently carry over to
	; the next install.
	DeleteRegKey HKLM "Software\DisplayXR\Trust"
	; Update: dxr-get's catalog anti-rollback serials (CatalogSerialV2, and
	; CatalogSerial for schema 1). dxr-get is part of this runtime, so the
	; serial has no reader once it is gone; the next dxr-get accepts the
	; live catalog's serial again on first use.
	DeleteRegKey HKLM "Software\DisplayXR\Update"
	; Catalog: dxr-get's install receipts (one subkey per item) and the
	; KeepExistingPrerequisites test-machine opt-out stored beside them.
	; Only dxr-get reads them. A component dxr-get installed and that is
	; still installed loses only its receipt: it reads as installed by its
	; own installer (list / outdated still see it through its own version
	; value), and is removed from Add/Remove Programs as before.
	DeleteRegKey HKLM "Software\DisplayXR\Catalog"
	; -----------------------------------------------------------------

	ReadRegStr $0 HKLM "Software\DisplayXR\DisplayProcessors" "PreferredPlugin"
	${If} $0 == "sim-display"
		DeleteRegValue HKLM "Software\DisplayXR\DisplayProcessors" "PreferredPlugin"
	${ElseIf} $0 != ""
		; A pin to a plug-in that is no longer registered would otherwise
		; keep the (otherwise empty) root key alive forever.
		ClearErrors
		EnumRegValue $1 HKLM "Software\DisplayXR\DisplayProcessors\$0" 0
		${If} ${Errors}
			DeleteRegValue HKLM "Software\DisplayXR\DisplayProcessors" "PreferredPlugin"
		${EndIf}
	${EndIf}
	DeleteRegKey /ifempty HKLM "Software\DisplayXR\DisplayProcessors"
	DetailPrint "Vendor display plug-ins (if any) are left installed and registered."
	DetailPrint "They are separate products: remove them from Add/Remove Programs (Apps & features) if no longer needed."
	; -----------------------------------------------------------------

	; #902: drop the Vulkan layer registration before the files go.
	; DeleteRegValue (not DeleteRegKey) — ExplicitLayers is a SHARED key
	; owned by the Vulkan loader and holds other vendors' layers.
	DeleteRegValue HKLM "Software\Khronos\Vulkan\ExplicitLayers" "$INSTDIR\VkLayer_DXR_queue_lock.json"
	Delete "$INSTDIR\VkLayer_DXR_queue_lock.dll"
	Delete "$INSTDIR\VkLayer_DXR_queue_lock.json"

	; -----------------------------------------------------------------

	; (Service was already killed + Run key cleaned at the top of the
	; uninstall section, before the controller cascade — see #286.)

	; Remove files. We name the high-value executables explicitly (so a
	; failed Delete prints a clear log line), then wildcard-sweep the rest
	; — including unowned bins that landed via cmake --install (cli, mcp,
	; gui) that the NSI doesn't directly bundle but which accumulate in
	; $INSTDIR across versions if we don't sweep them.
	Delete "$INSTDIR\DisplayXRClient.dll"
	Delete "$INSTDIR\displayxr-service.exe"
	Delete "$INSTDIR\displayxr-conversion-host.exe"
	Delete "$INSTDIR\displayxr-tracking-host.exe"
	; Retired in #1180; kept so uninstalling an older install still cleans it.
	Delete "$INSTDIR\displayxr-webxr-bridge.exe"
	Delete "$INSTDIR\displayxr-cli.exe"
	Delete "$INSTDIR\dxr-get.exe"
	!insertmacro DXR_CATALOG_UNINSTALL
	; Retired (superseded by the Dashboard); kept so uninstalling an older
	; install still cleans it.
	Delete "$INSTDIR\displayxr-control-panel.exe"
	Delete "$INSTDIR\displayxr-dashboard.exe"
	Delete "$INSTDIR\DisplayXR_win64.json"
	Delete "$INSTDIR\install.log"
	Delete "$INSTDIR\install-steps.log"

	; Sweep remaining executables, DLLs, and manifests so RMDir can succeed
	Delete "$INSTDIR\*.exe"
	Delete "$INSTDIR\*.dll"
	Delete "$INSTDIR\*.json"

	; Runtime-owned plug-in dir: sim-display + leftovers from older
	; runtime builds (issue #256). Vendor plug-ins install into their own
	; directories (the sibling $PROGRAMFILES64\DisplayXR\Plugins\<Vendor>)
	; and are never touched (#1803); the sweep is non-recursive and so is
	; the RMDir, so a subdirectory someone else put here survives.
	Delete "$INSTDIR\plugins\*.dll"
	; The sim-conversion model pack this installer wrote (manifest + its
	; blobs directory); still no recursive sweep of plugins\ itself.
	Delete "$INSTDIR\plugins\sim-conversion.models.json"
	RMDir /r "$INSTDIR\plugins\sim-conversion-blobs"
	RMDir "$INSTDIR\plugins"

	; Workspace-controller registrations whose binary is gone (the Shell's
	; lives in $INSTDIR and went with the sweep above even when its own
	; uninstaller did not finish). Needs the files gone, so it runs here.
	Call un.DxrPruneOrphanControllers

	; dxr-get's download cache (verified installer payloads, named by hash).
	; Ours alone, and nothing reads it without dxr-get. The conversion model
	; store (%ProgramData%\DisplayXR\Models or Models\Path) is NOT touched:
	; it is large, expensive to fetch or build again, and other consumers may
	; share it (see the top of this section).
	ReadEnvStr $DxrProgramData "ProgramData"
	${If} $DxrProgramData == ""
		StrCpy $DxrProgramData "C:\ProgramData"
	${EndIf}
	RMDir /r "$DxrProgramData\DisplayXR\Downloads"

	; Save uninstall log to temp before removing directory
	StrCpy $0 "$TEMP\DisplayXR_uninstall.log"
	Push $0
	Call un.DumpLog

	; Remove uninstaller
	Delete "$INSTDIR\Uninstall.exe"

	; Remove install directory (if empty). Both RMDirs are deliberately
	; NON-recursive (never /r): $PROGRAMFILES64\DisplayXR is shared with
	; vendor plug-ins and workspace controllers installed as separate
	; products (e.g. ...\DisplayXR\Plugins\<Vendor>), which must survive a
	; runtime uninstall (#1803). un.DxrPruneEmptyDirs removes only EMPTY
	; directories (RMDir without /r, a few levels down), so it clears the
	; empty folders other products' uninstallers leave behind (e.g. an
	; emptied Plugins\<Vendor>) and keeps anything that still holds a file.
	Push "$INSTDIR"
	Call un.DxrPruneEmptyDirs
	Push "$PROGRAMFILES64\DisplayXR"
	Call un.DxrPruneEmptyDirs
	; %ProgramData%\DisplayXR: same rule. A model store with blobs in it
	; is not empty and stays, and so does the folder that holds it.
	Push "$DxrProgramData\DisplayXR"
	Call un.DxrPruneEmptyDirs

	; Remove AppData directory
	RMDir "$APPDATA\DisplayXR"

	; Remove Start Menu shortcuts (workspace-controller shortcuts are
	; removed by their own cascade-uninstaller; nothing left to clean here)
	Delete "$SMPROGRAMS\DisplayXR\DisplayXR Control Panel.lnk"
	Delete "$SMPROGRAMS\DisplayXR\DXR Dashboard.lnk"
	Delete "$SMPROGRAMS\DisplayXR\DisplayXR Dashboard.lnk" ; pre-rename name
	Delete "$SMPROGRAMS\DisplayXR\DisplayXR Runtime Switcher.lnk"
	Delete "$SMPROGRAMS\DisplayXR\Uninstall DisplayXR.lnk"
	RMDir "$SMPROGRAMS\DisplayXR"

	; Remove DisplayXR registry keys
	DeleteRegKey HKLM "Software\DisplayXR\Runtime"
	DeleteRegKey /ifempty HKLM "Software\DisplayXR"

	; Remove from Add/Remove Programs
	DeleteRegKey HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\DisplayXR"

	; Only remove ActiveRuntime if it points to our manifest (still in 64-bit view).
	ReadRegStr $0 HKLM "Software\Khronos\OpenXR\1" "ActiveRuntime"
	StrCmp $0 "$INSTDIR\DisplayXR_win64.json" 0 +2
		DeleteRegValue HKLM "Software\Khronos\OpenXR\1" "ActiveRuntime"

	; Same for the 32-bit view the install section now writes, and drop our
	; AvailableRuntimes advertisement from both. Leaving the advertisement
	; behind would keep a dead DisplayXR entry in every other vendor's
	; switcher long after the runtime is gone.
	DeleteRegValue HKLM "Software\Khronos\OpenXR\1\AvailableRuntimes" "$INSTDIR\DisplayXR_win64.json"
	DeleteRegKey /ifempty HKLM "Software\Khronos\OpenXR\1\AvailableRuntimes"
	SetRegView 32
	ReadRegStr $0 HKLM "Software\Khronos\OpenXR\1" "ActiveRuntime"
	StrCmp $0 "$INSTDIR\DisplayXR_win64.json" 0 +2
		DeleteRegValue HKLM "Software\Khronos\OpenXR\1" "ActiveRuntime"
	DeleteRegValue HKLM "Software\Khronos\OpenXR\1\AvailableRuntimes" "$INSTDIR\DisplayXR_win64.json"
	DeleteRegKey /ifempty HKLM "Software\Khronos\OpenXR\1\AvailableRuntimes"
	SetRegView 64

	; Remove install directory from system PATH
	Push $INSTDIR
	Call un.RemoveFromPath

	; Remove D3D11 native compositor environment variable
	DeleteRegValue HKLM "SYSTEM\CurrentControlSet\Control\Session Manager\Environment" \
		"OXR_ENABLE_D3D11_NATIVE_COMPOSITOR"

	; Broadcast environment change
	SendMessage ${HWND_BROADCAST} ${WM_SETTINGCHANGE} 0 "STR:Environment" /TIMEOUT=5000

SectionEnd

;--------------------------------
; Section Descriptions

!insertmacro MUI_FUNCTION_DESCRIPTION_BEGIN
	!insertmacro MUI_DESCRIPTION_TEXT ${SecRuntime} "DisplayXR OpenXR runtime files (required)"
	!insertmacro MUI_DESCRIPTION_TEXT ${SecShortcuts} "Create Start Menu shortcuts"
	!insertmacro MUI_DESCRIPTION_TEXT ${SecModels} "Download the default 2D-to-3D conversion models now (about 113 MB). Without it they download on first use."
	!insertmacro DXR_CATALOG_DESCRIPTIONS
!insertmacro MUI_FUNCTION_DESCRIPTION_END

;--------------------------------
; Installer Functions

; ADR-064 §8 (Catalog.nsh). After the sections: these name section indices.
!insertmacro DXR_CATALOG_FUNCTIONS

Function .onInit
!ifdef INNER
	; Inner pass only: emit the uninstaller to %TEMP% (the binary that gets
	; signed and File-included by the real pass) then bail — no UI, no install.
	; This whole path is absent from the real installer.
	SetSilent silent
	WriteUninstaller "$%TEMP%\Uninstall.exe"
	Quit
!endif
	; Check for 64-bit Windows
	${IfNot} ${RunningX64}
		MessageBox MB_ICONSTOP "DisplayXR requires 64-bit Windows." /SD IDOK
		Abort
	${EndIf}
	; Page texts and the /COMPONENTS= and /CATALOG= switches. No network here.
	Call DxrCatInit
FunctionEnd

; #2713 backstop: any section Abort lands here. The explicit calls before
; each Abort have already cleared the flag, so this is a no-op unless a
; future abort path forgot.
Function .onInstFailed
	Call DxrRestoreServiceOnAbort
FunctionEnd

;--------------------------------
; Version Information

VIProductVersion "${VERSION_MAJOR}.${VERSION_MINOR}.${VERSION_PATCH}.0"
VIAddVersionKey "ProductName" "DisplayXR"
VIAddVersionKey "CompanyName" "DisplayXR"
VIAddVersionKey "LegalCopyright" "Copyright (c) 2024-2026 DisplayXR"
VIAddVersionKey "FileDescription" "DisplayXR OpenXR Runtime Installer"
VIAddVersionKey "FileVersion" "${VERSION}"
VIAddVersionKey "ProductVersion" "${VERSION_LABEL}"
