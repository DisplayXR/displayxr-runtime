; Copyright 2026, The DisplayXR Project
; SPDX-License-Identifier: BSL-1.0
;
; Catalog-driven optional components for the runtime installer (ADR-064 §8).
;
; The installer carries the runtime core only. Optional components (a display
; processor for the connected display, conversion providers, input providers,
; the browser ...) are LISTED from the signed DisplayXR Catalog and DOWNLOADED
; by dxr-get when chosen. Nothing here verifies or runs a payload itself:
; dxr-get does (docs/specs/runtime/dxr-get.md), and this file only asks it
; what exists and then asks it to install what was ticked.
;
; Pieces, in the order the main script uses them:
;
;   !include Catalog.nsh             early: declares the variables
;   DXR_CATALOG_PAGE_DEFINES         before MUI_PAGE_COMPONENTS / MUI_PAGE_FINISH
;   DXR_CATALOG_LICENCE_PAGE         right after MUI_PAGE_COMPONENTS
;   DXR_CATALOG_SECTIONS             right after the runtime section
;   DXR_CATALOG_DESCRIPTIONS         inside MUI_FUNCTION_DESCRIPTION_BEGIN/END
;   DXR_CATALOG_FUNCTIONS            after every section
;   Call DxrCatInit                  in .onInit
;   DXR_CATALOG_UNINSTALL            in the uninstall section
;
; WHAT IS LISTED. One call, `dxr-get list --json --assume-runtime <this
; version> --assume-abi ...`: every catalog item with its state, whether it is
; recommended, whether this machine's hardware matches it, what would be
; downloaded, and whether it is compatible with the runtime being installed.
; catalog_plan.ps1 turns that into an INI file (NSIS has no JSON parser) and
; decides nothing itself beyond the ticks. The component list is a fixed
; set of hidden "slot" sections: NSIS sections exist at compile time, so each
; listed item takes one slot, gets its text and flags at run time, and unused
; slots stay hidden (a section with an empty name is not shown).
;
; PRE-TICKED: an item the catalog marks `recommended` (the open conversion
; provider, so "Convert to 3D" exists on every machine) and an item whose
; detection rule matched this machine with high confidence (the display
; processor of the connected display). Detection is dxr-get's; nothing here
; reads an EDID.
;
; RESEARCH ITEMS ARE NEVER PRE-TICKED. An item the catalog marks
; `research: true` (the model builder, conversion-provider-discovery.md
; section 5.6.6) is offered unticked with the badge "Research preview
; (non-commercial)", by none of the rules above or below (not recommended, not
; detected, not "installed with an update", not a /COMPONENTS= keyword); only
; its own id in /COMPONENTS= ticks it. Installing it lays down the builder and
; its registration row and nothing else: no model is downloaded or built at
; install time, and no licence acceptance or AllowResearchOnly is written.
;
; ALREADY INSTALLED => TICKED, for every item. An installed item that has an
; update is pre-ticked (the update comes with the runtime; clearing the box
; keeps the installed version). An item already at the catalog version is
; shown as installed, ticked and greyed, and is not downloaded. Nothing on this
; page removes a component: a cleared box means "do not install or update".
;
; NO CONNECTION. The core install never depends on any of this. If the catalog
; cannot be reached the page says so and offers nothing; if a download fails
; later the item is reported on the finish page and in
; $INSTDIR\catalog-skipped.txt, and Setup still succeeds (exit code 0).
;
; SILENT (/S). Nothing is listed, fetched or installed unless the caller asks:
;
;   /COMPONENTS=<list>   comma-separated item ids (or their aliases, e.g. the
;                        versions.json names) and the keywords `recommended`,
;                        `detected`, `default` (= recommended,detected),
;                        `installed` (items already installed that have an
;                        update), `none`.
;                        Interactive: replaces the default pre-ticks.
;                        Unattended, exactly `/COMPONENTS=default` is one
;                        `dxr-get install --default` (what the bundle passes):
;                        no listing, no PowerShell. Unattended, exactly
;                        `/COMPONENTS=none` calls nothing at all.
;   /CATALOG=<url|file>  another catalog, passed to dxr-get as --catalog. It
;                        must still be signed (dxr-get's rule), so this grants
;                        nothing; it is for testing.
;   /ACCEPT_LICENSES=<name>=<sha256>,<name>=<sha256>
;                        unattended only: accept these third-party licences
;                        (see below). Names contain spaces, so quote the value:
;                        /ACCEPT_LICENSES="LeiaSR Runtime=<sha256>,..." (the
;                        whole switch in quotes works too). Each pair goes to
;                        every dxr-get install call as
;                        --accept-license "<name>=<sha256>". A malformed pair
;                        (no '=', not 64 hex digits, a quote) is dropped and
;                        logged. An interactive run ignores it: there the page
;                        decides.
;
; THIRD-PARTY LICENCES (dxr-get.md, "Third-party licence acceptance"). Some
; items install a prerequisite from another publisher (an `external` entry with
; `terms_url`) whose installer dxr-get runs silently, so its own licence page
; never appears. dxr-get installs, updates or replaces such a prerequisite only
; with an acceptance of exactly that licence text: --accept-license
; "<name>=<sha256 of the text>", or one already recorded on this machine with
; the same hash (HKLM\SOFTWARE\DisplayXR\Catalog\AcceptedTerms\<name>: Sha256,
; Url, TextPath, AcceptedAt, AcceptedBy, AcceptedBySource, SessionId,
; ProcessUser, ClaimedBy, FrontEnd, ForItem, Version, written by dxr-get; who
; accepted is the interactive session's user, which dxr-get finds itself, so a
; silent run as SYSTEM records the console user or none, never SYSTEM as them).
; Without it dxr-get refuses the item with exit 44 before it downloads or runs
; anything; revised terms (a new hash) are refused until accepted again.
;   Interactive: after the components page, a "Third-party licences" page
;   lists each licence a TICKED item still needs (catalog_plan.ps1's
;   [licenceN] sections): the prerequisite's name, a link to its licence and an
;   UNCHECKED "I agree to the <name> licence" box. Install is never blocked:
;   only ticked boxes are passed on (with --front-end installer), so an item
;   whose licence was left unticked is refused by dxr-get (44) and reported on
;   the finish page and in catalog-skipped.txt as "licence not accepted"; every
;   other item installs. No such licence: the page is skipped. At most
;   DXR_CAT_LIC_SLOTS licences are shown; one beyond that is never accepted.
;   Unattended: only /ACCEPT_LICENSES accepts. Without it an item that needs
;   acceptance is refused (44) and reported; /COMPONENTS=default installs the
;   rest of the set and reports the refused part. Never installed silently.
;
; So an unattended install with no switch does exactly what it did before this
; file existed, which also means a runtime installer that dxr-get itself runs
; (`/S /NOSTART`) never calls back into dxr-get.
;
; BOUNDED (#2841). Every dxr-get call runs with nsExec /TIMEOUT (time without
; output, DXR_CAT_SILENCE_MS); dxr-get prints a line every 30 s while a
; component's own installer runs. A call that is ended is reported like any
; other failure, so the install step always reaches the finish page.
; $INSTDIR\install-steps.log gets a line before and after each such call.
;
; NEVER THE RUNTIME. Every install this file triggers passes `--no-runtime`:
; dxr-get must not start a second runtime installer from inside this one. An
; item that needs a newer runtime than this one is refused (exit 41) and
; reported as skipped.
;
; NAMED BUT NOT OFFERED. An id given with /COMPONENTS= that the catalog lists
; as not installable here (runtime range, class ABI, no signed build, a
; link-out) is not ticked and is not dropped either: catalog_plan.ps1 puts it
; in `passthrough`, `dxr-get install` refuses it (41 or 40), and that refusal
; goes to catalog-skipped.txt. One judge, the engine, at install time.
;
; WHAT A CALLER READS. Setup's exit code is about the runtime only: a
; component that was skipped or refused never changes it (0). The outcome of
; the components is $INSTDIR\catalog-skipped.txt: one line per item that was
; not installed, with the reason and dxr-get's exit code; no file = nothing
; asked for was skipped. It is written with FileWrite, so it exists after /S
; too. install.log: interactive, the details list (dumped after this section,
; so it holds the lines printed here); /S has no such list, so the runtime
; section writes a short record instead and this file appends the catalog
; outcome to it. Either way it describes THIS run.
;
; WHEN IT IS NOT THERE. If dxr-get.exe was not built, DXR_CATALOG_UI is
; undefined and every macro below expands to nothing: the installer is what it
; was before this file. If the listing cannot be produced at run time
; (PowerShell blocked by policy, dxr-get failing), no slot is shown and the
; page looks as it did; an id given explicitly with /COMPONENTS= is still
; handed to `dxr-get install`.

!ifndef DXR_CATALOG_NSH
!define DXR_CATALOG_NSH

!include "Sections.nsh"
!include "LogicLib.nsh"
!include "FileFunc.nsh"
!include "nsDialogs.nsh"

; Slots in the component list. More listed items than slots: the ticked ones
; are kept and the page says how many are not shown. 16 since the five demo
; apps joined the catalog (12 items besides the runtime); each slot is one
; empty hidden section, a Var and a description line below, kept in step.
!define DXR_CAT_SLOTS 16

; #2841: the longest time a dxr-get call may print NOTHING before it is
; stopped (nsExec /TIMEOUT counts time since the last output line). dxr-get
; prints download progress, and a line every 30 s while a component's own
; installer runs, so 10 minutes of silence means it is hung. A stopped call is
; reported like any other failure and Setup goes on to the finish page: the
; install page must never be left waiting on a process that will not answer.
!define DXR_CAT_SILENCE_MS 600000

; IDC_INTROTEXT of the components page (the text above the list).
!define DXR_CAT_IDC_TOP 1006

; Third-party licences the licence page can show (catalog_plan.ps1 [licenceN]).
; Today's catalog has two (one per prerequisite with terms). A licence beyond
; this is not shown and so never accepted: its item is refused (fail closed).
!define DXR_CAT_LIC_SLOTS 4

!define DXR_CAT_TOP_DEFAULT "Check the components you want to install and uncheck the components you don't want to install. Click Install to start."

!ifndef INNER
	!ifdef BIN_DIR
		!if /FileExists "${BIN_DIR}\dxr-get.exe"
			!define DXR_CATALOG_UI
			; The description under the list instead of beside it: the list
			; gets about twice the width, so a row's status is readable
			; without the horizontal scrollbar. Must precede the first page.
			!define MUI_COMPONENTSPAGE_SMALLDESC
		!endif
	!endif
!endif

; The class ABI majors of the runtime this installer carries, as
; "class=N,class=N,": the numbers the main script writes to Runtime\Abi
; (installer/CMakeLists.txt reads them from the class headers). dxr-get is told
; them with --assume-abi, since the registry still describes the OLD runtime
; when the page is shown. A define that is missing is simply not passed.
!ifdef ABI_DISPLAY_PROCESSOR
	!define DXR_CAT_ABI_DP "display_processor=${ABI_DISPLAY_PROCESSOR},"
!else
	!define DXR_CAT_ABI_DP ""
!endif
!ifdef ABI_INPUT_PROVIDER
	!define DXR_CAT_ABI_IN "input_provider=${ABI_INPUT_PROVIDER},"
!else
	!define DXR_CAT_ABI_IN ""
!endif
!ifdef ABI_CONVERSION_PROVIDER
	!define DXR_CAT_ABI_CV "conversion_provider=${ABI_CONVERSION_PROVIDER},"
!else
	!define DXR_CAT_ABI_CV ""
!endif
!ifdef ABI_TRACKING_PROVIDER
	!define DXR_CAT_ABI_TR "tracking_provider=${ABI_TRACKING_PROVIDER},"
!else
	!define DXR_CAT_ABI_TR ""
!endif
!define DXR_CAT_ABI "${DXR_CAT_ABI_DP}${DXR_CAT_ABI_IN}${DXR_CAT_ABI_CV}${DXR_CAT_ABI_TR}"

; Declared in every build: the page texts below name them.
Var DxrCatTop          ; text above the component list
Var DxrCatFinishExtra  ; appended to the finish page text
!ifdef DXR_CATALOG_UI
Var DxrCatState        ; "" = not asked yet | ok | offline | error
Var DxrCatCount        ; listed items (<= DXR_CAT_SLOTS)
Var DxrCatIni          ; catalog_plan.ps1 output
Var DxrCatSel          ; /COMPONENTS= value
Var DxrCatUrl          ; /CATALOG= value
Var DxrCatShown        ; 1 once the components page was shown
Var DxrCatOffline      ; 1 once dxr-get reported no connection during install
Var DxrCatRetry        ; 1 once an item failed for a connection reason (offline, a download)
Var DxrCatSkipped      ; "name: reason" lines of what was not installed
Var DxrCatExe          ; the dxr-get.exe the install step runs
Var DxrCatAccept       ; ' --accept-license "<name>=<sha>"' for each accepted licence
Var DxrCatLicMiss      ; 1 once an item was refused for a licence not accepted (exit 44)
Var DxrCatLicDlg
Var DxrCatU           ; "u": dialog units after a variable ("$R4$DxrCatU")
Var DxrCatLicChk1
Var DxrCatLicChk2
Var DxrCatLicChk3
Var DxrCatLicChk4
Var DxrCatLicIdx1      ; the [licenceN] each box stands for
Var DxrCatLicIdx2
Var DxrCatLicIdx3
Var DxrCatLicIdx4
Var DxrCatDesc1
Var DxrCatDesc2
Var DxrCatDesc3
Var DxrCatDesc4
Var DxrCatDesc5
Var DxrCatDesc6
Var DxrCatDesc7
Var DxrCatDesc8
Var DxrCatDesc9
Var DxrCatDesc10
Var DxrCatDesc11
Var DxrCatDesc12
Var DxrCatDesc13
Var DxrCatDesc14
Var DxrCatDesc15
Var DxrCatDesc16
!endif

;--------------------------------
; Page texts. Variables, so the text can say what the catalog answered.
!macro DXR_CATALOG_PAGE_DEFINES
	!define MUI_COMPONENTSPAGE_TEXT_TOP "$DxrCatTop"
	!ifdef DXR_CATALOG_UI
		!define MUI_PAGE_CUSTOMFUNCTION_PRE DxrCatComponentsPre
		!define MUI_PAGE_CUSTOMFUNCTION_SHOW DxrCatComponentsShow
	!endif
!macroend

; The third-party licence page: after the components page, before Install.
; Skipped (its pre function aborts) when no ticked item needs a licence.
!macro DXR_CATALOG_LICENCE_PAGE
	!ifdef DXR_CATALOG_UI
		Page custom DxrCatLicencePre DxrCatLicenceLeave
	!endif
!macroend

!macro DXR_CATALOG_FINISH_DEFINES
	!define MUI_FINISHPAGE_TEXT "$(MUI_TEXT_FINISH_INFO_TEXT)$DxrCatFinishExtra"
!macroend

;--------------------------------
; Sections: the slots, then the hidden section that installs what was chosen.
; The slots MUST stay consecutive: slot N is section index DxrCatSlot1 + N - 1.
!macro DXR_CATALOG_SECTIONS
!ifdef DXR_CATALOG_UI
	Section /o "" DxrCatSlot1
	SectionEnd
	Section /o "" DxrCatSlot2
	SectionEnd
	Section /o "" DxrCatSlot3
	SectionEnd
	Section /o "" DxrCatSlot4
	SectionEnd
	Section /o "" DxrCatSlot5
	SectionEnd
	Section /o "" DxrCatSlot6
	SectionEnd
	Section /o "" DxrCatSlot7
	SectionEnd
	Section /o "" DxrCatSlot8
	SectionEnd
	Section /o "" DxrCatSlot9
	SectionEnd
	Section /o "" DxrCatSlot10
	SectionEnd
	Section /o "" DxrCatSlot11
	SectionEnd
	Section /o "" DxrCatSlot12
	SectionEnd
	Section /o "" DxrCatSlot13
	SectionEnd
	Section /o "" DxrCatSlot14
	SectionEnd
	Section /o "" DxrCatSlot15
	SectionEnd
	Section /o "" DxrCatSlot16
	SectionEnd

	; Runs after the runtime section (dxr-get, the registry Version value and
	; the service are in place) and before the conversion-models section, which
	; prefers the pack of an installed open conversion provider.
	Section "-Catalog components" SecDxrCatalog
		Call DxrCatInstallChosen
	SectionEnd
!endif
!macroend

!macro DXR_CATALOG_DESCRIPTIONS
!ifdef DXR_CATALOG_UI
	!insertmacro MUI_DESCRIPTION_TEXT ${DxrCatSlot1} "$DxrCatDesc1"
	!insertmacro MUI_DESCRIPTION_TEXT ${DxrCatSlot2} "$DxrCatDesc2"
	!insertmacro MUI_DESCRIPTION_TEXT ${DxrCatSlot3} "$DxrCatDesc3"
	!insertmacro MUI_DESCRIPTION_TEXT ${DxrCatSlot4} "$DxrCatDesc4"
	!insertmacro MUI_DESCRIPTION_TEXT ${DxrCatSlot5} "$DxrCatDesc5"
	!insertmacro MUI_DESCRIPTION_TEXT ${DxrCatSlot6} "$DxrCatDesc6"
	!insertmacro MUI_DESCRIPTION_TEXT ${DxrCatSlot7} "$DxrCatDesc7"
	!insertmacro MUI_DESCRIPTION_TEXT ${DxrCatSlot8} "$DxrCatDesc8"
	!insertmacro MUI_DESCRIPTION_TEXT ${DxrCatSlot9} "$DxrCatDesc9"
	!insertmacro MUI_DESCRIPTION_TEXT ${DxrCatSlot10} "$DxrCatDesc10"
	!insertmacro MUI_DESCRIPTION_TEXT ${DxrCatSlot11} "$DxrCatDesc11"
	!insertmacro MUI_DESCRIPTION_TEXT ${DxrCatSlot12} "$DxrCatDesc12"
	!insertmacro MUI_DESCRIPTION_TEXT ${DxrCatSlot13} "$DxrCatDesc13"
	!insertmacro MUI_DESCRIPTION_TEXT ${DxrCatSlot14} "$DxrCatDesc14"
	!insertmacro MUI_DESCRIPTION_TEXT ${DxrCatSlot15} "$DxrCatDesc15"
	!insertmacro MUI_DESCRIPTION_TEXT ${DxrCatSlot16} "$DxrCatDesc16"
!endif
!macroend

!macro DXR_CATALOG_UNINSTALL
	Delete "$INSTDIR\catalog-skipped.txt"
!macroend

;--------------------------------
; Functions. Inserted after the sections, because they name section indices.
!macro DXR_CATALOG_FUNCTIONS

; .onInit: defaults and the two switches. Asks nothing of the network.
Function DxrCatInit
	StrCpy $DxrCatTop "${DXR_CAT_TOP_DEFAULT}"
	StrCpy $DxrCatFinishExtra ""
!ifdef DXR_CATALOG_UI
	StrCpy $DxrCatState ""
	StrCpy $DxrCatCount 0
	StrCpy $DxrCatShown 0
	StrCpy $DxrCatOffline 0
	StrCpy $DxrCatRetry 0
	StrCpy $DxrCatSkipped ""
	StrCpy $DxrCatIni ""
	${GetParameters} $R0
	ClearErrors
	${GetOptions} $R0 "/COMPONENTS=" $DxrCatSel
	${If} ${Errors}
		StrCpy $DxrCatSel ""
	${EndIf}
	ClearErrors
	${GetOptions} $R0 "/CATALOG=" $DxrCatUrl
	${If} ${Errors}
		StrCpy $DxrCatUrl ""
	${EndIf}
	ClearErrors
	StrCpy $DxrCatAccept ""
	StrCpy $DxrCatLicMiss 0
	${GetOptions} $R0 "/ACCEPT_LICENSES=" $R1
	${If} ${Errors}
		; The whole switch in quotes ("/ACCEPT_LICENSES=a b=..."): GetOptions does
		; not look inside quotes, so find it by hand.
		Push $R0
		Call DxrCatQuotedAccept
		Pop $R1
	${EndIf}
	ClearErrors
	${If} $R1 != ""
		Push $R1
		Call DxrCatParseAccept
	${EndIf}
	; Both values end up inside a quoted argument: refuse one that could end it.
	Push $DxrCatSel
	Call DxrCatNoQuote
	Pop $DxrCatSel
	Push $DxrCatUrl
	Call DxrCatNoQuote
	Pop $DxrCatUrl
!endif
FunctionEnd

!ifdef DXR_CATALOG_UI

; in: a string on the stack. out: the same string, or "" if it has a double quote.
Function DxrCatNoQuote
	Exch $0
	Push $1
	Push $2
	StrCpy $1 0
	dxr_cat_nq_loop:
		StrCpy $2 $0 1 $1
		StrCmp $2 "" dxr_cat_nq_done
		StrCmp $2 '"' dxr_cat_nq_bad
		IntOp $1 $1 + 1
		Goto dxr_cat_nq_loop
	dxr_cat_nq_bad:
		StrCpy $0 ""
	dxr_cat_nq_done:
	Pop $2
	Pop $1
	Exch $0
FunctionEnd

; in: the raw command line on the stack. out: the value of a quoted
; "/ACCEPT_LICENSES=..." switch (up to its closing quote), or "".
Function DxrCatQuotedAccept
	Exch $0
	Push $1
	Push $2
	Push $3
	StrCpy $1 0
	StrCpy $3 ""
	dxr_cat_qa_loop:
		StrCpy $2 $0 1 $1
		StrCmp $2 "" dxr_cat_qa_done
		StrCpy $2 $0 18 $1
		${If} $2 == '"/ACCEPT_LICENSES='
			IntOp $1 $1 + 18
			StrCpy $3 $0 "" $1
			; up to the closing quote
			StrCpy $1 0
			dxr_cat_qa_end:
				StrCpy $2 $3 1 $1
				StrCmp $2 "" dxr_cat_qa_cut
				StrCmp $2 '"' dxr_cat_qa_cut
				IntOp $1 $1 + 1
				Goto dxr_cat_qa_end
			dxr_cat_qa_cut:
			StrCpy $3 $3 $1
			Goto dxr_cat_qa_done
		${EndIf}
		IntOp $1 $1 + 1
		Goto dxr_cat_qa_loop
	dxr_cat_qa_done:
	StrCpy $0 $3
	Pop $3
	Pop $2
	Pop $1
	Exch $0
FunctionEnd

; in: name, then sha256 on top of the stack (push name first). Appends
; ` --accept-license "<name>=<sha>"` to $DxrCatAccept when the pair is well
; formed: a name with no double quote, a hash of exactly 64 hex digits.
; Otherwise it is dropped (and so not accepted). Scratch-free.
Function DxrCatAddAccept
	Exch $1 ; sha
	Exch
	Exch $0 ; name
	Push $2
	Push $3
	StrLen $2 $1
	StrCmp $2 64 0 dxr_cat_aa_bad
	StrCmp $0 "" dxr_cat_aa_bad
	StrCpy $2 0
	dxr_cat_aa_hex:
		StrCpy $3 $1 1 $2
		StrCmp $3 "" dxr_cat_aa_name
		Call DxrCatIsHex
		StrCmp $3 1 0 dxr_cat_aa_bad
		IntOp $2 $2 + 1
		Goto dxr_cat_aa_hex
	dxr_cat_aa_name:
	StrCpy $2 0
	dxr_cat_aa_q:
		StrCpy $3 $0 1 $2
		StrCmp $3 "" dxr_cat_aa_ok
		StrCmp $3 '"' dxr_cat_aa_bad
		IntOp $2 $2 + 1
		Goto dxr_cat_aa_q
	dxr_cat_aa_ok:
	StrCpy $DxrCatAccept '$DxrCatAccept --accept-license "$0=$1"'
	Goto dxr_cat_aa_done
	dxr_cat_aa_bad:
	DetailPrint "Catalog: a licence acceptance was malformed and is ignored: $0"
	dxr_cat_aa_done:
	Pop $3
	Pop $2
	Pop $0
	Pop $1
FunctionEnd

; in: $3 = one character. out: $3 = 1 when it is a hex digit, else 0.
Function DxrCatIsHex
	Push $0
	Push $1
	StrCpy $0 0
	dxr_cat_ih_loop:
		StrCpy $1 "0123456789abcdefABCDEF" 1 $0
		StrCmp $1 "" dxr_cat_ih_no
		StrCmp $1 $3 dxr_cat_ih_yes
		IntOp $0 $0 + 1
		Goto dxr_cat_ih_loop
	dxr_cat_ih_yes:
		StrCpy $3 1
		Goto dxr_cat_ih_done
	dxr_cat_ih_no:
		StrCpy $3 0
	dxr_cat_ih_done:
	Pop $1
	Pop $0
FunctionEnd

; in: the /ACCEPT_LICENSES= value on the stack ("name=sha,name=sha").
; Each pair is split at its LAST '=' and handed to DxrCatAddAccept.
Function DxrCatParseAccept
	Exch $0
	Push $1
	Push $2
	Push $3
	Push $4
	dxr_cat_pa_next:
		StrCmp $0 "" dxr_cat_pa_done
		; $1 = the pair up to the next ',' ; $0 = the rest
		StrCpy $2 0
		dxr_cat_pa_comma:
			StrCpy $3 $0 1 $2
			StrCmp $3 "" dxr_cat_pa_split
			StrCmp $3 "," dxr_cat_pa_split
			IntOp $2 $2 + 1
			Goto dxr_cat_pa_comma
		dxr_cat_pa_split:
		StrCpy $1 $0 $2
		IntOp $2 $2 + 1
		StrCpy $0 $0 "" $2
		; trim spaces around the pair
		dxr_cat_pa_lt:
			StrCpy $3 $1 1
			StrCmp $3 " " 0 dxr_cat_pa_rt
			StrCpy $1 $1 "" 1
			Goto dxr_cat_pa_lt
		dxr_cat_pa_rt:
			StrCpy $3 $1 1 -1
			StrCmp $3 " " 0 dxr_cat_pa_last
			StrCpy $1 $1 -1
			Goto dxr_cat_pa_rt
		dxr_cat_pa_last:
		StrCmp $1 "" dxr_cat_pa_next
		; the last '='
		StrLen $2 $1
		dxr_cat_pa_eq:
			IntOp $2 $2 - 1
			IntCmp $2 0 dxr_cat_pa_bad dxr_cat_pa_bad
			StrCpy $3 $1 1 $2
			StrCmp $3 "=" 0 dxr_cat_pa_eq
		StrCpy $3 $1 $2
		IntOp $2 $2 + 1
		StrCpy $4 $1 "" $2
		Push $3
		Push $4
		Call DxrCatAddAccept
		Goto dxr_cat_pa_next
		dxr_cat_pa_bad:
		DetailPrint "Catalog: /ACCEPT_LICENSES entry without <name>=<sha256> is ignored: $1"
		Goto dxr_cat_pa_next
	dxr_cat_pa_done:
	Pop $4
	Pop $3
	Pop $2
	Pop $1
	Pop $0
FunctionEnd

; in: a space-separated word list, then a word on top of the stack.
; out: 1 when the word is in the list, else 0.
Function DxrCatHasWord
	Exch $1 ; word
	Exch
	Exch $0 ; list
	Push $2
	Push $3
	StrCpy $0 " $0 "
	StrCpy $1 " $1 "
	StrLen $3 $1
	StrCpy $2 0
	dxr_cat_hw_loop:
		Push $4
		StrCpy $4 $0 $3 $2
		StrCmp $4 "" dxr_cat_hw_no
		StrCmp $4 $1 dxr_cat_hw_yes
		Pop $4
		IntOp $2 $2 + 1
		Goto dxr_cat_hw_loop
	dxr_cat_hw_yes:
		Pop $4
		StrCpy $0 1
		Goto dxr_cat_hw_done
	dxr_cat_hw_no:
		Pop $4
		StrCpy $0 0
	dxr_cat_hw_done:
	; stack: old $1, old $0 (top). Result in $0.
	Pop $3
	Pop $2
	Exch $0
	Exch
	Pop $1
FunctionEnd

; Ask dxr-get what the catalog offers for this machine. Once per run.
; Leaves $DxrCatState, $DxrCatCount and the INI file. Scratch: $R0-$R3.
Function DxrCatQuery
	${If} $DxrCatState != ""
		Return
	${EndIf}
	StrCpy $DxrCatState "error"
	StrCpy $DxrCatCount 0
	InitPluginsDir
	; The page is shown before anything is installed, so the listing runs from
	; the copy of dxr-get this installer carries.
	File "/oname=$PLUGINSDIR\dxr-get.exe" "${BIN_DIR}\dxr-get.exe"
	File "/oname=$PLUGINSDIR\catalog_plan.ps1" "${__FILEDIR__}\catalog_plan.ps1"
	StrCpy $DxrCatIni "$PLUGINSDIR\catalog.ini"
	Delete "$DxrCatIni"

	StrCpy $R0 '"$SYSDIR\WindowsPowerShell\v1.0\powershell.exe" -NoProfile -NonInteractive -ExecutionPolicy Bypass -File "$PLUGINSDIR\catalog_plan.ps1" -DxrGet "$PLUGINSDIR\dxr-get.exe" -Out "$DxrCatIni" -RuntimeVersion ${VERSION} -Slots ${DXR_CAT_SLOTS}'
	; An empty quoted argument is dropped by powershell -File, so add these
	; only when they have a value.
	!if "${DXR_CAT_ABI}" != ""
		StrCpy $R0 '$R0 -AssumeAbi "${DXR_CAT_ABI}"'
	!endif
	${If} $DxrCatSel != ""
		StrCpy $R0 '$R0 -Select "$DxrCatSel"'
	${EndIf}
	${If} $DxrCatUrl != ""
		StrCpy $R0 '$R0 -Catalog "$DxrCatUrl"'
	${EndIf}
	nsExec::ExecToStack /TIMEOUT=90000 $R0
	Pop $R1
	Pop $R2
	ClearErrors
	ReadINIStr $R3 "$DxrCatIni" "catalog" "state"
	${If} ${Errors}
		; No file: PowerShell is missing, blocked by policy, or timed out.
		DetailPrint "Catalog: the component listing did not run ($R1); optional components are not offered."
		ClearErrors
		Return
	${EndIf}
	StrCpy $DxrCatState $R3
	ReadINIStr $DxrCatCount "$DxrCatIni" "catalog" "count"
	${If} $DxrCatCount == ""
		StrCpy $DxrCatCount 0
	${EndIf}
	ClearErrors
FunctionEnd

; Give each listed item a slot; hide the rest. Scratch: $R0-$R5.
Function DxrCatPopulate
	StrCpy $R0 0
	${DoWhile} $R0 < ${DXR_CAT_SLOTS}
		IntOp $R0 $R0 + 1
		IntOp $R1 ${DxrCatSlot1} + $R0
		IntOp $R1 $R1 - 1
		${If} $DxrCatState == "ok"
		${AndIf} $R0 <= $DxrCatCount
			ReadINIStr $R2 "$DxrCatIni" "item$R0" "label"
			ReadINIStr $R3 "$DxrCatIni" "item$R0" "selected"
			ReadINIStr $R4 "$DxrCatIni" "item$R0" "ro"
			StrCpy $R5 0
			${If} $R3 == 1
				IntOp $R5 $R5 | ${SF_SELECTED}
			${EndIf}
			; Already installed and nothing to do: ticked AND greyed. The tick
			; is display only (the slot sections are empty, and every reader of
			; the flags below skips a read-only slot).
			ReadINIStr $R3 "$DxrCatIni" "item$R0" "installed"
			${If} $R3 == 1
			${AndIf} $R4 == 1
				IntOp $R5 $R5 | ${SF_SELECTED}
			${EndIf}
			${If} $R4 == 1
				IntOp $R5 $R5 | ${SF_RO}
			${EndIf}
			SectionSetText $R1 "$R2"
			SectionSetFlags $R1 $R5
		${Else}
			SectionSetText $R1 ""
			SectionSetFlags $R1 0
		${EndIf}
	${Loop}
	ReadINIStr $DxrCatDesc1 "$DxrCatIni" "item1" "desc"
	ReadINIStr $DxrCatDesc2 "$DxrCatIni" "item2" "desc"
	ReadINIStr $DxrCatDesc3 "$DxrCatIni" "item3" "desc"
	ReadINIStr $DxrCatDesc4 "$DxrCatIni" "item4" "desc"
	ReadINIStr $DxrCatDesc5 "$DxrCatIni" "item5" "desc"
	ReadINIStr $DxrCatDesc6 "$DxrCatIni" "item6" "desc"
	ReadINIStr $DxrCatDesc7 "$DxrCatIni" "item7" "desc"
	ReadINIStr $DxrCatDesc8 "$DxrCatIni" "item8" "desc"
	ReadINIStr $DxrCatDesc9 "$DxrCatIni" "item9" "desc"
	ReadINIStr $DxrCatDesc10 "$DxrCatIni" "item10" "desc"
	ReadINIStr $DxrCatDesc11 "$DxrCatIni" "item11" "desc"
	ReadINIStr $DxrCatDesc12 "$DxrCatIni" "item12" "desc"
	ReadINIStr $DxrCatDesc13 "$DxrCatIni" "item13" "desc"
	ReadINIStr $DxrCatDesc14 "$DxrCatIni" "item14" "desc"
	ReadINIStr $DxrCatDesc15 "$DxrCatIni" "item15" "desc"
	ReadINIStr $DxrCatDesc16 "$DxrCatIni" "item16" "desc"
	ClearErrors
FunctionEnd

!define /math DXR_CAT_SF_SELECTED_OR_RO ${SF_SELECTED} | ${SF_RO}

; The line above the list: that ticked items are downloaded, that this needs a
; connection, and how much. Recomputed on every tick. Scratch: $R0-$R4.
Function DxrCatUpdateTop
	StrCpy $R3 0 ; KB of the ticked downloads
	StrCpy $R4 0 ; how many
	StrCpy $R0 0
	${DoWhile} $R0 < $DxrCatCount
		IntOp $R0 $R0 + 1
		IntOp $R1 ${DxrCatSlot1} + $R0
		IntOp $R1 $R1 - 1
		SectionGetFlags $R1 $R2
		; A read-only slot (installed, or not available) downloads nothing,
		; ticked or not.
		IntOp $R2 $R2 & ${DXR_CAT_SF_SELECTED_OR_RO}
		${If} $R2 == ${SF_SELECTED}
			ReadINIStr $R2 "$DxrCatIni" "item$R0" "size_kb"
			${If} $R2 == ""
				StrCpy $R2 0
			${EndIf}
			IntOp $R3 $R3 + $R2
			IntOp $R4 $R4 + 1
		${EndIf}
	${Loop}
	ClearErrors
	ReadINIStr $R2 "$DxrCatIni" "catalog" "more"
	${If} $R2 == ""
	${OrIf} $R2 == 0
		StrCpy $R2 ""
	${Else}
		StrCpy $R2 " $R2 more are not shown."
	${EndIf}
	ClearErrors
	${If} $R4 == 0
		StrCpy $DxrCatTop "Items shown with a size are optional components and need an internet connection. None is selected: nothing will be downloaded.$R2"
	${Else}
		IntOp $R3 $R3 + 1023
		IntOp $R3 $R3 / 1024
		StrCpy $DxrCatTop "Selected items shown with a size are downloaded during setup: an internet connection is required. Total download: $R3 MB.$R2"
	${EndIf}
FunctionEnd

; Components page, before it is shown: ask once, fill the slots, set the text.
Function DxrCatComponentsPre
	${If} $DxrCatState == ""
		Banner::show /NOUNLOAD "Checking for optional components..."
		Call DxrCatQuery
		Banner::destroy
		Call DxrCatPopulate
		${If} $DxrCatState == "ok"
		${AndIf} $DxrCatCount > 0
			Call DxrCatUpdateTop
		${ElseIf} $DxrCatState == "offline"
			StrCpy $DxrCatTop "The list of optional components could not be reached (no internet connection?). Setup installs the DisplayXR Runtime only. Run Setup again later to add optional components."
		${EndIf}
	${EndIf}
	StrCpy $DxrCatShown 1
FunctionEnd

; Components page, once its controls exist: write the text above the list
; explicitly, so it does not depend on when NSIS expands the page's own string.
Function DxrCatComponentsShow
	FindWindow $R0 "#32770" "" $HWNDPARENT
	GetDlgItem $R0 $R0 ${DXR_CAT_IDC_TOP}
	SendMessage $R0 ${WM_SETTEXT} 0 "STR:$DxrCatTop"
FunctionEnd

Function .onSelChange
	${If} $DxrCatState == "ok"
	${AndIf} $DxrCatCount > 0
		Call DxrCatUpdateTop
		FindWindow $R0 "#32770" "" $HWNDPARENT
		GetDlgItem $R0 $R0 ${DXR_CAT_IDC_TOP}
		SendMessage $R0 ${WM_SETTEXT} 0 "STR:$DxrCatTop"
	${EndIf}
FunctionEnd

; in: the [licenceN] index on the stack. out: 1 when an item that needs it is
; ticked on the components page (and can be installed), else 0.
Function DxrCatLicenceWanted
	Exch $0
	Push $1
	Push $2
	Push $3
	Push $4
	ReadINIStr $4 "$DxrCatIni" "licence$0" "items"
	StrCpy $0 0
	StrCpy $1 0
	${DoWhile} $1 < $DxrCatCount
		IntOp $1 $1 + 1
		IntOp $2 ${DxrCatSlot1} + $1
		IntOp $2 $2 - 1
		SectionGetFlags $2 $3
		IntOp $3 $3 & ${DXR_CAT_SF_SELECTED_OR_RO}
		${If} $3 == ${SF_SELECTED}
			ReadINIStr $3 "$DxrCatIni" "item$1" "id"
			Push $4
			Push $3
			Call DxrCatHasWord
			Pop $3
			${If} $3 == 1
				StrCpy $0 1
				${Break}
			${EndIf}
		${EndIf}
	${Loop}
	ClearErrors
	Pop $4
	Pop $3
	Pop $2
	Pop $1
	Exch $0
FunctionEnd

Function DxrCatLicenceLinkClick
	Exch $0
	Push $1
	Push $2
	${NSD_GetText} $0 $1
	StrCpy $2 $1 8
	${If} $2 == "https://"
		ExecShell "open" "$1"
	${EndIf}
	Pop $2
	Pop $1
	Pop $0
FunctionEnd

; The third-party licence page. Shows each licence a ticked item still needs,
; with an UNCHECKED box; skipped when there is none. Scratch: $R0-$R7.
Function DxrCatLicencePre
	StrCpy $DxrCatAccept ""   ; the page decides in an interactive run
	StrCpy $DxrCatU "u"
	StrCpy $DxrCatLicIdx1 ""
	StrCpy $DxrCatLicIdx2 ""
	StrCpy $DxrCatLicIdx3 ""
	StrCpy $DxrCatLicIdx4 ""
	${If} $DxrCatState != "ok"
	${OrIf} $DxrCatCount == 0
		Abort
	${EndIf}
	ClearErrors
	ReadINIStr $R0 "$DxrCatIni" "licences" "count"
	ClearErrors
	${If} $R0 == ""
		StrCpy $R0 0
	${EndIf}
	; Which licences are wanted, in slot order.
	StrCpy $R1 0 ; licence index
	StrCpy $R2 0 ; slots used
	${DoWhile} $R1 < $R0
		IntOp $R1 $R1 + 1
		Push $R1
		Call DxrCatLicenceWanted
		Pop $R3
		${If} $R3 == 1
			IntOp $R2 $R2 + 1
			${If} $R2 == 1
				StrCpy $DxrCatLicIdx1 $R1
			${ElseIf} $R2 == 2
				StrCpy $DxrCatLicIdx2 $R1
			${ElseIf} $R2 == 3
				StrCpy $DxrCatLicIdx3 $R1
			${ElseIf} $R2 == 4
				StrCpy $DxrCatLicIdx4 $R1
			${Else}
				DetailPrint "Catalog: more licences than the page shows; licence $R1 is not accepted"
			${EndIf}
		${EndIf}
	${Loop}
	${If} $R2 == 0
		Abort
	${EndIf}

	!insertmacro MUI_HEADER_TEXT "Third-party licences" "Software from other publishers that the selected components install."
	nsDialogs::Create 1018
	Pop $DxrCatLicDlg
	${If} $DxrCatLicDlg == error
		Abort
	${EndIf}
	${NSD_CreateLabel} 0 0 100% 36u "The selected components need the software below, from another publisher. Setup installs it without showing that publisher's own licence screen, so its licence is presented here. Read it, and tick the box to accept it. A component whose licence you do not accept is not installed; everything else is."
	Pop $R7
	StrCpy $R4 40 ; y, dialog units
	StrCpy $R2 0
	${DoWhile} $R2 < ${DXR_CAT_LIC_SLOTS}
		IntOp $R2 $R2 + 1
		${If} $R2 == 1
			StrCpy $R1 $DxrCatLicIdx1
		${ElseIf} $R2 == 2
			StrCpy $R1 $DxrCatLicIdx2
		${ElseIf} $R2 == 3
			StrCpy $R1 $DxrCatLicIdx3
		${Else}
			StrCpy $R1 $DxrCatLicIdx4
		${EndIf}
		${If} $R1 == ""
			${Continue}
		${EndIf}
		ReadINIStr $R5 "$DxrCatIni" "licence$R1" "name"
		ReadINIStr $R6 "$DxrCatIni" "licence$R1" "url"
		ReadINIStr $R3 "$DxrCatIni" "licence$R1" "sha256"
		ReadINIStr $R7 "$DxrCatIni" "licence$R1" "items"
		ClearErrors
		${NSD_CreateLabel} 0 $R4$DxrCatU 100% 10u "$R5 (needed by: $R7)"
		Pop $R0
		IntOp $R4 $R4 + 11
		${If} $R6 != ""
			${NSD_CreateLink} 8u $R4$DxrCatU 92% 10u "$R6"
			Pop $R0
			${NSD_OnClick} $R0 DxrCatLicenceLinkClick
		${Else}
			${NSD_CreateLabel} 8u $R4$DxrCatU 92% 10u "(the catalog gives no link to this licence)"
			Pop $R0
		${EndIf}
		IntOp $R4 $R4 + 12
		${NSD_CreateCheckbox} 8u $R4$DxrCatU 92% 12u "I agree to the $R5 licence"
		Pop $R0
		; UNCHECKED, always. A licence the catalog gives no hash for cannot be
		; accepted: dxr-get could not tell which text was agreed to.
		${NSD_Uncheck} $R0
		${If} $R3 == ""
			EnableWindow $R0 0
		${EndIf}
		${If} $R2 == 1
			StrCpy $DxrCatLicChk1 $R0
		${ElseIf} $R2 == 2
			StrCpy $DxrCatLicChk2 $R0
		${ElseIf} $R2 == 3
			StrCpy $DxrCatLicChk3 $R0
		${Else}
			StrCpy $DxrCatLicChk4 $R0
		${EndIf}
		IntOp $R4 $R4 + 18
	${Loop}
	nsDialogs::Show
FunctionEnd

; Leaving the page: what was ticked becomes --accept-license arguments.
Function DxrCatLicenceLeave
	StrCpy $DxrCatAccept ""
	StrCpy $R2 0
	${DoWhile} $R2 < ${DXR_CAT_LIC_SLOTS}
		IntOp $R2 $R2 + 1
		${If} $R2 == 1
			StrCpy $R1 $DxrCatLicIdx1
			StrCpy $R0 $DxrCatLicChk1
		${ElseIf} $R2 == 2
			StrCpy $R1 $DxrCatLicIdx2
			StrCpy $R0 $DxrCatLicChk2
		${ElseIf} $R2 == 3
			StrCpy $R1 $DxrCatLicIdx3
			StrCpy $R0 $DxrCatLicChk3
		${Else}
			StrCpy $R1 $DxrCatLicIdx4
			StrCpy $R0 $DxrCatLicChk4
		${EndIf}
		${If} $R1 == ""
			${Continue}
		${EndIf}
		${NSD_GetState} $R0 $R3
		${If} $R3 == ${BST_CHECKED}
			ReadINIStr $R5 "$DxrCatIni" "licence$R1" "name"
			ReadINIStr $R6 "$DxrCatIni" "licence$R1" "sha256"
			ClearErrors
			Push $R5
			Push $R6
			Call DxrCatAddAccept
		${EndIf}
	${Loop}
FunctionEnd

; Install one item through dxr-get. in: $R8 = id, $R9 = name shown to the user.
; Never aborts: a failure is added to $DxrCatSkipped. Scratch: $R1-$R4.
Function DxrCatInstallOne
	${If} $DxrCatOffline == 1
		StrCpy $DxrCatRetry 1
		StrCpy $DxrCatSkipped "$DxrCatSkipped$R9: no connection$\r$\n"
		Return
	${EndIf}
	DetailPrint "Catalog: $R9 - downloading and installing (dxr-get install $R8)"
	StrCpy $R1 '"$DxrCatExe"'
	${If} $DxrCatUrl != ""
		StrCpy $R1 '$R1 --catalog "$DxrCatUrl"'
	${EndIf}
	; /NOSTART: the caller restarts the service itself, so dxr-get must not.
	StrCpy $R2 ""
	${GetParameters} $R3
	ClearErrors
	${GetOptions} $R3 "/NOSTART" $R4
	${IfNot} ${Errors}
		StrCpy $R2 " --no-start-service"
	${EndIf}
	ClearErrors
	; --no-runtime: never a second runtime installer inside this one.
	Push "catalog: dxr-get install $R8 - started"
	Call DxrStepLog
	nsExec::ExecToLog /TIMEOUT=${DXR_CAT_SILENCE_MS} '$R1 install $R8 --yes --no-runtime --front-end installer$DxrCatAccept$R2'
	Pop $R3
	Push "catalog: dxr-get install $R8 - returned $R3"
	Call DxrStepLog
	${If} $R3 == 0
		DetailPrint "Catalog: $R9 - done."
		Return
	${EndIf}
	; Exit codes: docs/specs/runtime/dxr-get.md. nsExec's own two answers
	; are words, not numbers (#2841).
	StrCpy $R4 "dxr-get reported $R3"
	${If} $R3 == "timeout"
		StrCpy $R4 "dxr-get stopped answering and was ended after 10 minutes without output"
		StrCpy $DxrCatRetry 1
	${ElseIf} $R3 == "error"
		StrCpy $R4 "dxr-get could not be started"
	${ElseIf} $R3 == 10
		StrCpy $R4 "no connection, or the catalog could not be read"
		StrCpy $DxrCatOffline 1
	${ElseIf} $R3 == 11
		StrCpy $R4 "the catalog failed its signature check"
		StrCpy $DxrCatOffline 1
	${ElseIf} $R3 == 20
		StrCpy $R4 "the download failed"
	${ElseIf} $R3 == 21
		StrCpy $R4 "the download failed verification and was discarded"
	${ElseIf} $R3 == 30
		StrCpy $R4 "its installer reported an error"
	${ElseIf} $R3 == 40
		StrCpy $R4 "the catalog has no such component, or no signed Windows build of it"
	${ElseIf} $R3 == 41
		StrCpy $R4 "it is not compatible with this version of the DisplayXR Runtime, or needs a newer one"
	${ElseIf} $R3 == 44
		StrCpy $R4 "licence not accepted: it installs third-party software whose licence was not accepted"
		StrCpy $DxrCatLicMiss 1
	${ElseIf} $R3 == 50
		StrCpy $R4 "dxr-get was not running elevated"
	${EndIf}
	; Only these are cured by running Setup again with a connection.
	${If} $R3 == 10
	${OrIf} $R3 == 20
		StrCpy $DxrCatRetry 1
	${EndIf}
	DetailPrint "Catalog: $R9 - NOT installed: $R4 (dxr-get exit $R3)."
	StrCpy $DxrCatSkipped "$DxrCatSkipped$R9: $R4 (dxr-get exit $R3)$\r$\n"
FunctionEnd

; Unattended /COMPONENTS=default: `dxr-get install --default`. Scratch: $R1-$R4.
Function DxrCatInstallDefault
	StrCpy $DxrCatExe "$INSTDIR\dxr-get.exe"
	${IfNot} ${FileExists} "$DxrCatExe"
		DetailPrint "Catalog: dxr-get.exe is not installed; /COMPONENTS=default was not acted on."
		StrCpy $DxrCatSkipped "$DxrCatSkipped/COMPONENTS=default: dxr-get.exe is not installed$\r$\n"
		Return
	${EndIf}
	StrCpy $R1 '"$DxrCatExe"'
	${If} $DxrCatUrl != ""
		StrCpy $R1 '$R1 --catalog "$DxrCatUrl"'
	${EndIf}
	StrCpy $R2 ""
	${GetParameters} $R3
	ClearErrors
	${GetOptions} $R3 "/NOSTART" $R4
	${IfNot} ${Errors}
		StrCpy $R2 " --no-start-service"
	${EndIf}
	ClearErrors
	DetailPrint "Catalog: installing the default set (dxr-get install --default)"
	Push "catalog: dxr-get install --default - started"
	Call DxrStepLog
	nsExec::ExecToLog /TIMEOUT=${DXR_CAT_SILENCE_MS} '$R1 install --default --yes --no-runtime --front-end installer$DxrCatAccept$R2'
	Pop $R3
	Push "catalog: dxr-get install --default - returned $R3"
	Call DxrStepLog
	${If} $R3 == 0
		DetailPrint "Catalog: default set - done (items dxr-get skipped are listed above)."
		Return
	${EndIf}
	StrCpy $R4 "dxr-get reported $R3"
	${If} $R3 == "timeout"
		StrCpy $R4 "dxr-get stopped answering and was ended after 10 minutes without output"
		StrCpy $DxrCatRetry 1
	${ElseIf} $R3 == "error"
		StrCpy $R4 "dxr-get could not be started"
	${ElseIf} $R3 == 10
		StrCpy $R4 "no connection, or the catalog could not be read"
	${ElseIf} $R3 == 11
		StrCpy $R4 "the catalog failed its signature check"
	${ElseIf} $R3 == 20
		StrCpy $R4 "a download failed"
	${ElseIf} $R3 == 21
		StrCpy $R4 "a download failed verification and was discarded"
	${ElseIf} $R3 == 30
		StrCpy $R4 "a component's installer reported an error"
	${ElseIf} $R3 == 44
		; The rest of the set was installed; these were not.
		StrCpy $R4 "some items were skipped: licence not accepted (they install third-party software whose licence must be accepted first); the rest was installed"
		StrCpy $DxrCatLicMiss 1
	${EndIf}
	${If} $R3 == 10
	${OrIf} $R3 == 20
		StrCpy $DxrCatRetry 1
	${EndIf}
	DetailPrint "Catalog: default set - NOT fully installed: $R4."
	StrCpy $DxrCatSkipped "$DxrCatSkipped/COMPONENTS=default (the recommended set and what matches this computer's hardware): $R4$\r$\n"
FunctionEnd

; Install what was ticked (interactive) or asked for with /COMPONENTS=.
; The runtime is fully installed by now; nothing here can fail the install.
Function DxrCatInstallChosen
	; This run's outcome only: a file left by an earlier run would be read as
	; this one's. Written again below when something is skipped.
	Delete "$INSTDIR\catalog-skipped.txt"
	${If} $DxrCatShown != 1
		; No page was shown: a silent install. Without /COMPONENTS= this is a
		; no-op, and so is exactly `none`: nothing can be chosen, so nothing is
		; listed (no PowerShell, no dxr-get call).
		${If} $DxrCatSel == ""
		${OrIf} $DxrCatSel == "none"
			Goto dxr_cat_log
		${EndIf}
		DetailPrint "Catalog: /COMPONENTS=$DxrCatSel"
		${If} $DxrCatSel == "default"
			; The recommended set plus what the hardware matches, resolved and
			; installed by dxr-get in one call. An item it cannot install here is
			; skipped in its own report and does not fail the rest (exit 0); one
			; skipped only because a licence was not accepted makes it exit 44.
			Call DxrCatInstallDefault
			Goto dxr_cat_report
		${EndIf}
		Call DxrCatQuery
	${EndIf}

	StrCpy $DxrCatExe "$INSTDIR\dxr-get.exe"
	${IfNot} ${FileExists} "$DxrCatExe"
		StrCpy $DxrCatExe "$PLUGINSDIR\dxr-get.exe"
	${EndIf}

	${If} $DxrCatState == "ok"
		StrCpy $R0 0
		${DoWhile} $R0 < $DxrCatCount
			IntOp $R0 $R0 + 1
			${If} $DxrCatShown == 1
				; What the user left ticked.
				IntOp $R1 ${DxrCatSlot1} + $R0
				IntOp $R1 $R1 - 1
				SectionGetFlags $R1 $R2
				IntOp $R5 $R2 & ${SF_SELECTED}
				IntOp $R6 $R2 & ${SF_RO}
				${If} $R6 != 0
					StrCpy $R5 0
				${EndIf}
			${Else}
				ReadINIStr $R5 "$DxrCatIni" "item$R0" "selected"
			${EndIf}
			${If} $R5 != 0
			${AndIf} $R5 != ""
				ReadINIStr $R8 "$DxrCatIni" "item$R0" "id"
				ReadINIStr $R9 "$DxrCatIni" "item$R0" "name"
				Push $R0
				Call DxrCatInstallOne
				Pop $R0
			${EndIf}
		${Loop}
	${EndIf}

	; Unattended and no listing: the keywords (recommended, detected, default)
	; could not be resolved. Say so; ids given by name are still tried below.
	${If} $DxrCatShown != 1
	${AndIf} $DxrCatState != "ok"
	${AndIf} ${FileExists} "$DxrCatIni"
		ReadINIStr $R1 "$DxrCatIni" "catalog" "message"
		ClearErrors
		DetailPrint "Catalog: no component listing ($DxrCatState). $R1"
		StrCpy $DxrCatSkipped "$DxrCatSkipped/COMPONENTS=$DxrCatSel: the catalog could not be listed, so only components named by id were attempted. $R1$\r$\n"
	${EndIf}

	; Ids asked for by name that the listing did not contain (or there was no
	; listing), and ids it lists as not installable here: dxr-get decides, and
	; answers 40 for an id it does not know or cannot fetch, 41 for one this
	; runtime excludes. Either way the item is reported, never dropped.
	; Space-separated, already filtered to [a-z0-9._-]. catalog_plan.ps1 leaves
	; the list empty when the catalog was refused (signature).
	${If} $DxrCatIni != ""
	${AndIf} ${FileExists} "$DxrCatIni"
		ReadINIStr $R7 "$DxrCatIni" "catalog" "passthrough"
		ClearErrors
		${DoWhile} $R7 != ""
			; Take the first word of $R7 into $R8, keep the rest in $R7.
			StrCpy $R1 0
			dxr_cat_word:
				StrCpy $R2 $R7 1 $R1
				StrCmp $R2 "" dxr_cat_word_end
				StrCmp $R2 " " dxr_cat_word_end
				IntOp $R1 $R1 + 1
				Goto dxr_cat_word
			dxr_cat_word_end:
			StrCpy $R8 $R7 $R1
			IntOp $R1 $R1 + 1
			StrCpy $R7 $R7 "" $R1
			${If} $R8 != ""
				StrCpy $R9 $R8
				Push $R7
				Call DxrCatInstallOne
				Pop $R7
			${EndIf}
		${Loop}
	${ElseIf} $DxrCatShown != 1
		DetailPrint "Catalog: the component listing is not available ($DxrCatState); /COMPONENTS= was not acted on."
		StrCpy $DxrCatSkipped "$DxrCatSkipped/COMPONENTS=$DxrCatSel: the component listing could not be run$\r$\n"
	${EndIf}

	dxr_cat_report:
	; Report. The file is for an unattended caller; the finish page for a person.
	${If} $DxrCatSkipped != ""
		ClearErrors
		FileOpen $R0 "$INSTDIR\catalog-skipped.txt" w
		${IfNot} ${Errors}
			FileWrite $R0 "DisplayXR Setup ${VERSION}: the runtime was installed. These optional components were NOT installed:$\r$\n$\r$\n"
			FileWrite $R0 "$DxrCatSkipped"
			; Said only when it is true: a refused item (40, 41) is not cured
			; by a connection.
			${If} $DxrCatRetry == 1
				FileWrite $R0 "$\r$\nTo add what failed for lack of a connection, run Setup again with an internet connection, or from an elevated prompt:$\r$\n"
				FileWrite $R0 "  $\"$INSTDIR\dxr-get.exe$\" install <component>$\r$\n"
			${EndIf}
			${If} $DxrCatLicMiss == 1
				FileWrite $R0 "$\r$\nA component refused for a licence not accepted installs software from another publisher. Run Setup again and accept its licence on the Third-party licences page, or pass /ACCEPT_LICENSES=$\"<name>=<sha256>$\" to an unattended Setup (the name and hash are in `dxr-get plan --for <component> --json`, prerequisites).$\r$\n"
			${EndIf}
			FileClose $R0
		${EndIf}
		ClearErrors
		StrCpy $DxrCatFinishExtra "$\r$\n$\r$\nNot installed:$\r$\n$DxrCatSkipped"
		${If} $DxrCatRetry == 1
			StrCpy $DxrCatFinishExtra "$DxrCatFinishExtra$\r$\nRun Setup again with an internet connection to add what could not be downloaded."
		${EndIf}
		StrCpy $DxrCatFinishExtra "$DxrCatFinishExtra$\r$\nDetails: catalog-skipped.txt in the install folder."
	${Else}
		${If} $DxrCatState == "offline"
		${AndIf} $DxrCatShown == 1
			StrCpy $DxrCatFinishExtra "$\r$\n$\r$\nOptional components (among them the open 2D-to-3D conversion provider) were not offered, because the list of components could not be reached. Run Setup again with an internet connection to add them."
		${EndIf}
	${EndIf}
	dxr_cat_log:
	${If} ${Silent}
		; No details list: append the outcome to the record the runtime
		; section wrote.
		ClearErrors
		FileOpen $R0 "$INSTDIR\install.log" a
		${IfNot} ${Errors}
			FileSeek $R0 0 END
			${If} $DxrCatSel == ""
			${OrIf} $DxrCatSel == "none"
				FileWrite $R0 "Catalog components: none asked for (/COMPONENTS=$DxrCatSel).$\r$\n"
			${ElseIf} $DxrCatSkipped == ""
				FileWrite $R0 "Catalog components: /COMPONENTS=$DxrCatSel. dxr-get reported no failure (an item that install --default skips by itself is not listed here).$\r$\n"
			${Else}
				FileWrite $R0 "Catalog components: /COMPONENTS=$DxrCatSel. NOT installed (also in catalog-skipped.txt):$\r$\n$DxrCatSkipped"
			${EndIf}
			FileClose $R0
		${EndIf}
		ClearErrors
	${Else}
		; The install log was written at the end of the runtime section;
		; write it again so it also holds the lines above.
		StrCpy $0 "$INSTDIR\install.log"
		Push $0
		Call DumpLog
	${EndIf}
FunctionEnd

!endif ; DXR_CATALOG_UI
!macroend

!endif ; DXR_CATALOG_NSH
