@echo off
REM DisplayXR dev orchestrator (#283) - Windows.
REM
REM One command takes a fresh contributor from `git clone` to a working
REM DisplayXR dev box: downloads each component's release installer from
REM the canonical GitHub Releases page (tags pinned in versions.json),
REM runs each NSIS installer silently (/S), verifies registry markers.
REM
REM Mirror of scripts/setup-displayxr.sh (#283 macOS). Same flag surface,
REM same default-install semantics, same warn-and-skip pattern for
REM components whose pinned release has no Windows asset attached.
REM
REM Usage:
REM   scripts\setup-displayxr.bat                      :: runtime + shell + leia + open conversion
REM   scripts\setup-displayxr.bat --with mcp           :: also DisplayXR MCP Tools
REM   scripts\setup-displayxr.bat --with browser       :: also DisplayXR Browser (opt-in)
REM   scripts\setup-displayxr.bat --with leia-conversion :: also the Leia conversion provider (opt-in)
REM   scripts\setup-displayxr.bat --with ultraleap     :: also the Ultraleap hands provider (opt-in)
REM   scripts\setup-displayxr.bat --with open-tracking :: also the open camera tracking provider (opt-in)
REM   scripts\setup-displayxr.bat --with play          :: also DXR Play (opt-in)
REM   scripts\setup-displayxr.bat --with-demos         :: also install each demo's prebuilt release
REM   scripts\setup-displayxr.bat --with-demo-sources  :: also clone each demo's source into demos\
REM   scripts\setup-displayxr.bat --dry-run            :: print plan, install nothing
REM   scripts\setup-displayxr.bat --uninstall          :: uninstall every DisplayXR-published component
REM   scripts\setup-displayxr.bat --help
REM
REM Must be run from an ELEVATED command prompt (Right-click cmd.exe ->
REM Run as administrator). The NSIS installers all write to HKLM and
REM Program Files; non-elevated runs fail with a clearer error than
REM individual installers report.

setlocal EnableDelayedExpansion

set "SCRIPT_DIR=%~dp0"
set "REPO_ROOT=%SCRIPT_DIR%.."
set "VERSIONS_JSON=%REPO_ROOT%\versions.json"

REM --- Component table (mirrors scripts\lib\components.sh; keep in sync). ---
set "COMPONENT_REPO_runtime=DisplayXR/displayxr-runtime"
set "COMPONENT_EXE_runtime=DisplayXRSetup-*.exe"
set "COMPONENT_MARKER_runtime=HKLM\Software\DisplayXR\Runtime"

set "COMPONENT_REPO_shell=DisplayXR/displayxr-shell-releases"
set "COMPONENT_EXE_shell=DisplayXRShellSetup-*.exe"
set "COMPONENT_MARKER_shell=HKLM\Software\DisplayXR\WorkspaceControllers\shell"

set "COMPONENT_REPO_leia_plugin=DisplayXR/displayxr-leia-plugin"
set "COMPONENT_EXE_leia_plugin=DisplayXRLeiaSRSetup-*.exe"
set "COMPONENT_MARKER_leia_plugin=HKLM\Software\DisplayXR\DisplayProcessors\leia-sr"

REM Open-model conversion provider (ADR-053 P4): the conversion provider every box gets
REM without a vendor module. Registers HKLM\...\ConversionProviders\open-conversion; models
REM are fetched by the runtime model store on first use, not by this installer.
set "COMPONENT_REPO_conversion_open=DisplayXR/displayxr-conversion-open"
set "COMPONENT_EXE_conversion_open=DisplayXROpenConversionSetup-*.exe"
set "COMPONENT_MARKER_conversion_open=HKLM\Software\DisplayXR\ConversionProviders\open-conversion"

REM Leia 2D-to-3D conversion provider (ADR-053), split out of the Leia SR plug-in.
REM Opt-in only (--with leia-conversion). It needs the NeurD runtime, which has its
REM own installer and is never fetched here. Released (first release v0.1.0):
REM versions.json pins leia_conversion, so a missing pin is an error.
set "COMPONENT_REPO_leia_conversion=DisplayXR/displayxr-leia-conversion"
set "COMPONENT_EXE_leia_conversion=DisplayXRLeiaConversionSetup-*.exe"
set "COMPONENT_MARKER_leia_conversion=HKLM\Software\DisplayXR\Plugins\LeiaConversion"

REM Ultraleap hands input provider (ADR-034), moved out of the runtime trunk.
REM Opt-in only (--with ultraleap). It needs the Ultraleap tracking software and a
REM camera. First released as v0.1.0 (a preview, signed); versions.json pins it as
REM ultraleap. A build only installs on the runtime
REM release it was built at (ADR-063): its installer exits 3 on any other runtime.
set "COMPONENT_REPO_ultraleap=DisplayXR/displayxr-ultraleap"
set "COMPONENT_EXE_ultraleap=DisplayXRUltraleapSetup-*.exe"
set "COMPONENT_MARKER_ultraleap=HKLM\Software\DisplayXR\Plugins\Ultraleap"

REM DXR Open Tracking provider: one DLL registered as the viewer-tracking provider
REM TrackingProviders\open-tracking and the hands input provider
REM InputProviders\open-tracking-hands. Opt-in only (--with open-tracking): it opens a
REM camera. First released for versions.json as v0.2.0 (its first Windows installer),
REM whose bump added the tracking_open field, so a missing pin is an error.
set "COMPONENT_REPO_tracking_open=DisplayXR/displayxr-tracking-open"
set "COMPONENT_EXE_tracking_open=DisplayXROpenTrackingSetup-*.exe"
set "COMPONENT_MARKER_tracking_open=HKLM\Software\DisplayXR\Plugins\OpenTracking"

REM DXR Play: shows the games on this PC in 3D. Opt-in only (--with play). First
REM release v0.1.3. Keep the repository and the asset name equal to
REM scripts\lib\components.sh and scripts\gen_catalog.py.
set "COMPONENT_REPO_play=DisplayXR/displayxr-play"
set "COMPONENT_EXE_play=DXRPlaySetup-*.exe"
set "COMPONENT_MARKER_play=HKLM\Software\DisplayXR\Play"

REM Components that may have NO pin in versions.json yet (no release). Mirrors
REM COMPONENTS_AWAITING_FIRST_RELEASE in scripts\lib\components.sh; keep in sync.
REM Empty while none does. Such a component is read with :read_pin_optional,
REM everything else with :read_pin.
set "COMPONENTS_AWAITING_FIRST_RELEASE="

set "COMPONENT_REPO_mcp_tools=DisplayXR/displayxr-mcp"
set "COMPONENT_EXE_mcp_tools=DisplayXRMCPSetup-*.exe"
set "COMPONENT_MARKER_mcp_tools=HKLM\Software\DisplayXR\Capabilities\MCP"

REM Browser: a Chromium-based browser that weaves glasses-free inline 3D.
REM Opt-in only (--with browser) -- it is a separate ~200 MB browser, so it is
REM never part of the default install (out of scope to change: browser-pvt#120 D4).
REM Its pin in versions.json is vX.Y.Z from v1.0.0 (older preview-X.Y.Z pins stay
REM valid) -- see versions-bump.yml's per-field tag validation.
REM The asset glob matches BOTH channel names on purpose -- old
REM DisplayXR-Browser-Preview-Setup-0.1.35.exe and new
REM DisplayXR-Browser-Setup-1.0.0.exe -- so the merge order across repos does not
REM matter. If a transition release attaches both, :install_component prefers the
REM NON-Preview one explicitly (mirrors component_prefer_exe in lib\components.sh).
set "COMPONENT_REPO_browser=DisplayXR/displayxr-browser"
set "COMPONENT_EXE_browser=DisplayXR-Browser-*Setup-*.exe"
set "COMPONENT_EXE_DEPRECATED_browser=-Preview-Setup-"
set "COMPONENT_MARKER_browser=HKLM\Software\DisplayXR\Browser"

set "COMPONENT_REPO_gauss_demo=DisplayXR/displayxr-demo-gaussiansplat"
set "COMPONENT_EXE_gauss_demo=DisplayXRGaussianSplatSetup-*.exe"
set "COMPONENT_MARKER_gauss_demo=HKLM\Software\DisplayXR\Demos\GaussianSplat"
REM Pin key defaults to the component name (top-level "gauss_demo" in
REM versions.json) — no COMPONENT_PINKEY override needed for the flat schema.

REM Demo components installed by --with-demos (prebuilt release assets only).
REM Mirrors DEMO_COMPONENTS in scripts\lib\components.sh; keep in sync.
set "DEMO_COMPONENTS=gauss_demo modelviewer_demo mediaplayer_demo avatar_demo earthview_demo marble_demo"

set "COMPONENT_REPO_modelviewer_demo=DisplayXR/displayxr-demo-modelviewer"
set "COMPONENT_EXE_modelviewer_demo=DisplayXRModelViewerSetup-*.exe"
set "COMPONENT_MARKER_modelviewer_demo=HKLM\Software\DisplayXR\Demos\ModelViewer"

set "COMPONENT_REPO_mediaplayer_demo=DisplayXR/displayxr-demo-mediaplayer"
set "COMPONENT_EXE_mediaplayer_demo=DisplayXRMediaPlayerSetup-*.exe"
set "COMPONENT_MARKER_mediaplayer_demo=HKLM\Software\DisplayXR\Demos\MediaPlayer"

set "COMPONENT_REPO_avatar_demo=DisplayXR/displayxr-demo-avatar"
set "COMPONENT_EXE_avatar_demo=DisplayXRAvatarSetup-*.exe"
set "COMPONENT_MARKER_avatar_demo=HKLM\Software\DisplayXR\Demos\Avatar"

set "COMPONENT_REPO_earthview_demo=DisplayXR/displayxr-demo-earthview"
set "COMPONENT_EXE_earthview_demo=DisplayXREarthViewSetup-*.exe"
set "COMPONENT_MARKER_earthview_demo=HKLM\Software\DisplayXR\Demos\EarthView"

set "COMPONENT_REPO_marble_demo=DisplayXR/displayxr-demo-marble"
set "COMPONENT_EXE_marble_demo=DisplayXRMarbleSetup-*.exe"
set "COMPONENT_MARKER_marble_demo=HKLM\Software\DisplayXR\Demos\Marble"

REM --- Default flag state ---
set "WITH_MCP=0"
set "WITH_BROWSER=0"
set "WITH_LEIA_CONVERSION=0"
set "WITH_ULTRALEAP=0"
set "WITH_OPEN_TRACKING=0"
set "WITH_PLAY=0"
set "WITH_DEMOS=0"
set "WITH_DEMO_SOURCES=0"
set "DRY_RUN=0"
set "ACTION=install"
set "EXITCODE=0"

REM --- Arg parse ---
:argloop
if "%~1"=="" goto :argdone
if /i "%~1"=="-h"           goto :show_help
if /i "%~1"=="--help"       goto :show_help
if /i "%~1"=="--dry-run"    set "DRY_RUN=1" & shift & goto :argloop
if /i "%~1"=="--uninstall"  set "ACTION=uninstall" & shift & goto :argloop
if /i "%~1"=="--with-demos" set "WITH_DEMOS=1" & shift & goto :argloop
if /i "%~1"=="--with-demo-sources" set "WITH_DEMO_SOURCES=1" & shift & goto :argloop
if /i "%~1"=="--with" goto :arg_with
echo ERROR: Unknown flag: %~1 1>&2
call :usage 1>&2
exit /b 2

:arg_with
shift
if "%~1"=="" echo ERROR: --with requires an argument (one of: mcp, browser, leia-conversion, ultraleap, open-tracking, play) 1>&2 & exit /b 2
if /i "%~1"=="mcp" set "WITH_MCP=1" & shift & goto :argloop
if /i "%~1"=="browser" set "WITH_BROWSER=1" & shift & goto :argloop
if /i "%~1"=="leia-conversion" set "WITH_LEIA_CONVERSION=1" & shift & goto :argloop
if /i "%~1"=="ultraleap" set "WITH_ULTRALEAP=1" & shift & goto :argloop
if /i "%~1"=="open-tracking" set "WITH_OPEN_TRACKING=1" & shift & goto :argloop
if /i "%~1"=="play" set "WITH_PLAY=1" & shift & goto :argloop
echo ERROR: Unknown --with target: %~1 (supported: mcp, browser, leia-conversion, ultraleap, open-tracking, play) 1>&2
exit /b 2

:argdone

REM --- Preflight ---
where gh >nul 2>&1
if errorlevel 1 (
    set "PATH=C:\Program Files\GitHub CLI;%PATH%"
    where gh >nul 2>&1
    if !errorlevel! NEQ 0 (
        echo ERROR: GitHub CLI ^(gh^) not found. 1>&2
        echo Install with: winget install --id GitHub.cli 1>&2
        exit /b 1
    )
)

gh auth status >nul 2>&1
if errorlevel 1 (
    echo ERROR: GitHub CLI is not authenticated. 1>&2
    echo Run: gh auth login 1>&2
    exit /b 1
)

REM Elevation is required for both install (NSIS installers write HKLM +
REM Program Files) and uninstall (the QuietUninstallString cmds remove
REM the same). Skip the check only on --dry-run, which does no
REM privileged work.
if "%DRY_RUN%"=="0" (
    net session >nul 2>&1
    if !errorlevel! NEQ 0 (
        echo ERROR: This script must be run from an elevated command prompt. 1>&2
        echo        Right-click cmd.exe and choose "Run as administrator", 1>&2
        echo        then re-run from this directory. 1>&2
        exit /b 1
    )
)

if not exist "%VERSIONS_JSON%" (
    echo ERROR: versions.json not found at %VERSIONS_JSON% 1>&2
    exit /b 1
)

REM --- Uninstall path ---
if "%ACTION%"=="uninstall" goto :do_uninstall

REM --- Read pins from versions.json ---
call :read_pin runtime RUNTIME_TAG
call :read_pin shell SHELL_TAG
call :read_pin leia_plugin LEIA_TAG
call :read_pin conversion_open CONVOPEN_TAG
call :read_pin mcp_tools MCP_TAG
call :read_pin browser BROWSER_TAG
call :read_pin leia_conversion LEIACONV_TAG
call :read_pin ultraleap ULTRALEAP_TAG
call :read_pin tracking_open OPENTRACKING_TAG
call :read_pin play PLAY_TAG

REM --- Staging dir ---
set "STAGING=%TEMP%\dxr-setup-%RANDOM%%RANDOM%"
if "%DRY_RUN%"=="0" mkdir "%STAGING%" 2>nul

REM --- Per-component install loop (runtime, shell, leia, open conversion always; mcp opt-in) ---
call :install_component runtime "%RUNTIME_TAG%"
call :install_component shell "%SHELL_TAG%"
call :install_component leia_plugin "%LEIA_TAG%"
call :install_component conversion_open "%CONVOPEN_TAG%"
if "%WITH_MCP%"=="1" call :install_component mcp_tools "%MCP_TAG%"
if "%WITH_BROWSER%"=="1" call :install_component browser "%BROWSER_TAG%"
if "%WITH_LEIA_CONVERSION%"=="1" call :install_component leia_conversion "%LEIACONV_TAG%"
if "%WITH_ULTRALEAP%"=="1" call :install_component ultraleap "%ULTRALEAP_TAG%"
if "%WITH_OPEN_TRACKING%"=="1" call :install_component tracking_open "%OPENTRACKING_TAG%"
if "%WITH_PLAY%"=="1" call :install_component play "%PLAY_TAG%"

REM --- --with-demos: install each demo's prebuilt release asset ---
REM After the core components so demo installers that require the runtime
REM (a hard prereq for some) find it already registered.
if "%WITH_DEMOS%"=="1" call :install_demos

REM --- --with-demo-sources: clone demo source trees (for building) ---
if "%WITH_DEMO_SOURCES%"=="1" call :clone_demos

REM --- Link release skills into %USERPROFILE%\.claude\skills ---
REM The /dxr-release + /installer-release skills live git-tracked in this
REM repo's .claude\skills\; symlink them into the user-level skills dir so
REM they're invocable from any working directory. The orchestrator already
REM runs elevated (NSIS installers need admin), so mklink /D succeeds.
if "%DRY_RUN%"=="0" (call :link_skills) else (echo   ^(dry-run^) would link release skills via mklink /D)

REM --- Smoke verification ---
if "%DRY_RUN%"=="0" if "%EXITCODE%"=="0" (
    echo.
    echo ==^> Smoke verification
    reg query "HKLM\Software\DisplayXR\Runtime" /v InstallPath >nul 2>&1
    if !errorlevel! NEQ 0 (
        echo WARN: HKLM\Software\DisplayXR\Runtime\InstallPath missing. 1>&2
        echo       ^(Only meaningful if the runtime install actually ran.^) 1>&2
    ) else (
        echo  OK  Runtime registered.
        reg query "HKLM\Software\Khronos\OpenXR\1" /v ActiveRuntime >nul 2>&1
        if !errorlevel! NEQ 0 (
            echo WARN: HKLM\Software\Khronos\OpenXR\1\ActiveRuntime missing. 1>&2
        ) else (
            echo  OK  Active OpenXR runtime registered.
            echo.
            echo  OK  DisplayXR dev box is ready.
        )
    )
)

REM --- Cleanup ---
if "%DRY_RUN%"=="0" if exist "%STAGING%" rmdir /s /q "%STAGING%"

exit /b %EXITCODE%

REM ============================================================================
REM Subroutines
REM ============================================================================

:show_help
echo DisplayXR dev orchestrator ^(#283, Windows^)
echo.
echo Usage: scripts\setup-displayxr.bat [flags]
echo.
echo   --with mcp        Also install DisplayXR MCP Tools.
echo   --with browser    Also install the DisplayXR Browser -- a Chromium-based
echo                     browser that weaves glasses-free inline 3D.
echo                     ^(Opt-in: it is a separate browser, so you ask for it
echo                     by name; it is never part of the default install.^)
echo   --with leia-conversion
echo                     Also install the Leia 2D-to-3D conversion provider.
echo                     ^(Opt-in. Needs the Leia conversion runtime, installed separately.^)
echo   --with ultraleap  Also install the Ultraleap hands input provider.
echo                     ^(Opt-in. Needs the Ultraleap tracking software.^)
echo   --with open-tracking
echo                     Also install the open camera tracking provider: head,
echo                     eye and hand tracking from a webcam, with open models.
echo                     ^(Opt-in: it uses the camera.^)
echo   --with play       Also install DXR Play, which shows the games on this PC
echo                     in 3D. ^(Opt-in.^)
echo   --with-demos      Also install each demo's prebuilt release installer
echo                     ^(no build needed; demos with no Windows asset skip^).
echo   --with-demo-sources
echo                     Also clone each DisplayXR/displayxr-demo-* repo into
echo                     .\demos\^<name^>\ for building from source ^(does not
echo                     build them^). Independent of --with-demos.
echo   --dry-run         Print everything that would be downloaded and
echo                     installed; perform no privileged operations.
echo   --uninstall       Silent-uninstall every DisplayXR-published component
echo                     ^(scans HKLM\...\Uninstall\DisplayXR* ARP keys^).
echo                     DXR Play is left installed: remove it from Windows.
echo   -h, --help        Show this message.
echo.
echo Pins live in versions.json. Bump that file to upgrade the dev box.
echo.
echo Must run from an ELEVATED command prompt. The NSIS installers all
echo write to HKLM and Program Files.
exit /b 0

:usage
echo Usage: scripts\setup-displayxr.bat [--with mcp^|browser^|leia-conversion^|ultraleap^|open-tracking^|play] [--with-demos] [--with-demo-sources] [--dry-run] [--uninstall] [-h^|--help]
exit /b 0

REM Read a pinned tag from versions.json into the named env var.
REM   call :read_pin <key> <var-name>
REM Nested keys use dot notation, e.g. "demos.gaussiansplat".
:read_pin
set "_RP_KEY=%~1"
set "_RP_VAR=%~2"
for /f "usebackq delims=" %%i in (`powershell -NoProfile -Command "$d = ConvertFrom-Json (Get-Content -Raw '%VERSIONS_JSON%'); $v=$d; foreach ($p in '%_RP_KEY%'.Split('.')) { $v = $v.$p }; Write-Output $v"`) do set "%_RP_VAR%=%%i"
if not defined %_RP_VAR% (
    echo ERROR: versions.json has no pin for '%_RP_KEY%' 1>&2
    set "EXITCODE=1"
)
exit /b 0

REM Like :read_pin, for a component that may not be released yet: an absent
REM pin leaves the variable undefined and is NOT an error. :install_component
REM then prints its "no pin" warning and skips.
:read_pin_optional
set "_RP_KEY=%~1"
set "_RP_VAR=%~2"
set "%_RP_VAR%="
for /f "usebackq delims=" %%i in (`powershell -NoProfile -Command "$d = ConvertFrom-Json (Get-Content -Raw '%VERSIONS_JSON%'); $v = $d.'%_RP_KEY%'; if ($v) { Write-Output $v }"`) do set "%_RP_VAR%=%%i"
exit /b 0

REM Delegate to the standalone linker (single source of truth for the
REM mklink logic; also runnable on its own to relink skills without a
REM full component reinstall).
:link_skills
echo.
echo ==^> Linking DisplayXR release skills into %%USERPROFILE%%\.claude\skills
call "%SCRIPT_DIR%link-dxr-skills.bat"
exit /b 0

REM Install one component.
REM   call :install_component <name> <tag>
:install_component
set "_IC_NAME=%~1"
set "_IC_TAG=%~2"
call set "_IC_REPO=%%COMPONENT_REPO_%_IC_NAME%%%"
call set "_IC_GLOB=%%COMPONENT_EXE_%_IC_NAME%%%"
call set "_IC_MARKER=%%COMPONENT_MARKER_%_IC_NAME%%%"

if "%_IC_TAG%"=="" (
    echo WARN: skipping %_IC_NAME% — no pin in versions.json 1>&2
    exit /b 0
)

echo.
echo ==^> %_IC_NAME% @ %_IC_TAG%  ^(repo: %_IC_REPO%^)

if "%_IC_GLOB%"=="" (
    echo WARN: %_IC_NAME%: no Windows asset is published for this component today. 1>&2
    echo       Skipping. 1>&2
    exit /b 0
)

REM Validate the pin exists in the source repo's releases.
gh release view "%_IC_TAG%" --repo "%_IC_REPO%" >nul 2>&1
if errorlevel 1 (
    echo ERROR: versions.json pins %_IC_NAME% to '%_IC_TAG%', but 1>&2
    echo   gh release view %_IC_TAG% --repo %_IC_REPO% 1>&2
    echo failed. Bump the pin in versions.json, or verify the repo is accessible. 1>&2
    set "EXITCODE=1"
    exit /b 1
)

REM Confirm the Windows asset is attached.
set "_IC_FOUND="
for /f "usebackq delims=" %%i in (`gh release view "%_IC_TAG%" --repo "%_IC_REPO%" --json assets --jq ".assets[].name"`) do (
    set "_IC_LINE=%%i"
    if /i "!_IC_LINE:~-4!"==".exe" set "_IC_FOUND=1"
)
if not defined _IC_FOUND (
    echo WARN: %_IC_NAME% @ %_IC_TAG%: no Windows .exe asset attached to this release. 1>&2
    echo       Pin a newer tag in versions.json once one is available. 1>&2
    exit /b 0
)

REM Download into staging.
set "_IC_SUBDIR=%STAGING%\%_IC_NAME%"
if "%DRY_RUN%"=="0" (
    mkdir "%_IC_SUBDIR%" 2>nul
    gh release download "%_IC_TAG%" --repo "%_IC_REPO%" --pattern "%_IC_GLOB%" --dir "%_IC_SUBDIR%"
    if !errorlevel! NEQ 0 (
        echo ERROR: %_IC_NAME%: gh release download failed 1>&2
        set "EXITCODE=1"
        exit /b 1
    )
)

REM Find the .exe (NSIS installer's filename includes the build number).
REM
REM More than one .exe can land when a component's glob deliberately matches a
REM retiring asset name AND its replacement, and a transition release attaches
REM both (browser-pvt#120: DisplayXR-Browser-Preview-Setup-*.exe ->
REM DisplayXR-Browser-Setup-*.exe). COMPONENT_EXE_DEPRECATED_<name>, when set,
REM is a substring that marks the retiring name: any .exe NOT containing it wins.
REM This is the explicit tie-break -- do NOT fall back to `for` iteration order.
REM Mirrors component_prefer_exe() in lib\components.sh.
set "_IC_EXE="
set "_IC_EXE_DEP="
REM Resolved BEFORE the block below, because %%-expansion inside a parenthesised
REM block happens when the block is parsed. "@@none@@" is a sentinel that can
REM never appear in a filename, so components with no retiring name take the
REM plain path.
call set "_IC_DEPPAT=%%COMPONENT_EXE_DEPRECATED_%_IC_NAME%%%"
if not defined _IC_DEPPAT set "_IC_DEPPAT=@@none@@"
if "%DRY_RUN%"=="0" (
    for %%f in ("%_IC_SUBDIR%\*.exe") do (
        set "_IC_CAND=%%~nxf"
        REM Substring test: removing the pattern changes the name only if it
        REM was present.
        set "_IC_STRIPPED=!_IC_CAND:%_IC_DEPPAT%=!"
        if "!_IC_STRIPPED!"=="!_IC_CAND!" (
            if not defined _IC_EXE set "_IC_EXE=%%f"
        ) else (
            if not defined _IC_EXE_DEP set "_IC_EXE_DEP=%%f"
        )
    )
    REM Every candidate carried the retiring name: still a valid install (an
    REM older pin), so use it rather than failing.
    if not defined _IC_EXE if defined _IC_EXE_DEP set "_IC_EXE=!_IC_EXE_DEP!"
    if not defined _IC_EXE (
        echo ERROR: %_IC_NAME%: download succeeded but no .exe landed in %_IC_SUBDIR% 1>&2
        set "EXITCODE=1"
        exit /b 1
    )
) else (
    set "_IC_EXE=%_IC_SUBDIR%\%_IC_GLOB%"
)

if "%DRY_RUN%"=="1" (
    echo   ^(dry-run^) would run: "%_IC_EXE%" /S
    exit /b 0
)

echo ==^> Installing %_IC_EXE%
start /wait "" "%_IC_EXE%" /S
if errorlevel 1 (
    echo ERROR: %_IC_NAME%: installer returned non-zero exit code 1>&2
    set "EXITCODE=1"
    exit /b 1
)

REM Post-install marker check.
if not "%_IC_MARKER%"=="" (
    reg query "%_IC_MARKER%" >nul 2>&1
    if !errorlevel! NEQ 0 (
        echo ERROR: %_IC_NAME%: post-install registry marker missing: %_IC_MARKER% 1>&2
        echo       Installer ran but did not register itself. 1>&2
        set "EXITCODE=1"
        exit /b 1
    )
)

echo  OK  %_IC_NAME% installed.
exit /b 0

REM Install each demo in %DEMO_COMPONENTS% from its prebuilt release asset.
REM Resolves each demo's versions.json pin key (COMPONENT_PINKEY_<name>,
REM default <name>), reads the pin, and reuses :install_component — same
REM download + silent-install + marker-check path as the core components.
:install_demos
for %%d in (%DEMO_COMPONENTS%) do (
    set "_ID_PINKEY=!COMPONENT_PINKEY_%%d!"
    if not defined _ID_PINKEY set "_ID_PINKEY=%%d"
    call :read_pin "!_ID_PINKEY!" _ID_TAG
    call :install_component %%d "!_ID_TAG!"
)
exit /b 0

REM Discover and clone all DisplayXR/displayxr-demo-* repos into demos\<name>\.
:clone_demos
echo.
echo ==^> Discovering DisplayXR demo repos...
set "DEMOS_DIR=%REPO_ROOT%\demos"
if "%DRY_RUN%"=="0" mkdir "%DEMOS_DIR%" 2>nul
for /f "usebackq delims=" %%i in (`gh repo list DisplayXR --limit 50 --json name --jq ".[].name | select(startswith(\"displayxr-demo-\"))"`) do (
    set "_CD_NAME=%%i"
    set "_CD_TARGET=%DEMOS_DIR%\%%i"
    if exist "!_CD_TARGET!\.git" (
        echo   %%i already cloned at !_CD_TARGET! — skipping.
    ) else (
        if "%DRY_RUN%"=="1" (
            echo   ^(dry-run^) would run: gh repo clone DisplayXR/%%i !_CD_TARGET!
        ) else (
            echo ==^> Cloning DisplayXR/%%i
            gh repo clone "DisplayXR/%%i" "!_CD_TARGET!"
            echo     See !_CD_TARGET!\README.md for build instructions.
        )
    )
)
exit /b 0

REM Uninstall every DisplayXR-published component via the Apps & Features
REM registry; QuietUninstallString runs silently with /S.
REM
REM Components are identified by their ARP **key name**, never by DisplayName.
REM The key name is identity (it never changes across versions), while
REM DisplayName is a display string: the "DXR <App>" rebrand renamed every
REM component's DisplayName, and the Leia SR / Leia Conversion plug-ins
REM (Publisher "Leia Inc.") and Ultraleap (Publisher "The DisplayXR Project")
REM used to be found ONLY by a 'DisplayXR *' DisplayName match. Every
REM DisplayXR-shipped installer writes its ARP entry under a key whose name
REM starts with "DisplayXR" (DisplayXR, DisplayXRShell, DisplayXRLeiaSR,
REM DisplayXRLeiaConversion, DisplayXRUltraleap, DisplayXROpenTracking,
REM "DisplayXR Browser", DisplayXRUnity<Sample>, ...), in old and new versions
REM alike, so the key-name match covers installs from before the rename too.
REM DXR Play (key "DXRPlay") is deliberately not matched: its uninstaller is not
REM ready to be run silently yet. Remove it from Windows' installed apps.
REM Publisher=DisplayXR is kept as a second, equally stable key.
:do_uninstall
echo ==^> Discovering installed DisplayXR components...
if "%DRY_RUN%"=="1" (
    powershell -NoProfile -Command "Get-ItemProperty 'HKLM:\Software\Microsoft\Windows\CurrentVersion\Uninstall\*','HKLM:\Software\WOW6432Node\Microsoft\Windows\CurrentVersion\Uninstall\*' -ErrorAction SilentlyContinue | Where-Object { $_.PSChildName -like 'DisplayXR*' -or $_.Publisher -eq 'DisplayXR' } | ForEach-Object { Write-Host ('  (dry-run) would uninstall: ' + $_.DisplayName + ' (' + $_.DisplayVersion + ')') }"
    exit /b 0
)
powershell -NoProfile -Command "$comps = Get-ItemProperty 'HKLM:\Software\Microsoft\Windows\CurrentVersion\Uninstall\*','HKLM:\Software\WOW6432Node\Microsoft\Windows\CurrentVersion\Uninstall\*' -ErrorAction SilentlyContinue | Where-Object { $_.PSChildName -like 'DisplayXR*' -or $_.Publisher -eq 'DisplayXR' }; if (-not $comps) { Write-Host 'WARN: No DisplayXR-published components are installed.'; exit 0 }; foreach ($c in $comps) { Write-Host ('==> Uninstalling ' + $c.DisplayName + ' (' + $c.DisplayVersion + ')'); $u = if ($c.QuietUninstallString) { $c.QuietUninstallString } else { $c.UninstallString + ' /S' }; cmd /c $u; if ($LASTEXITCODE -ne 0) { Write-Host ('WARN: uninstaller for ' + $c.DisplayName + ' exited ' + $LASTEXITCODE) } else { Write-Host (' OK  ' + $c.DisplayName + ' uninstalled.') } }"
if exist "%REPO_ROOT%\demos" (
    echo WARN: %REPO_ROOT%\demos\ is present. Leaving it in place — remove 1>&2
    echo       manually if intended ^(it may contain local changes^). 1>&2
)
exit /b 0
