@echo off
rem Build wqa_native.dll (Weave QA native helpers) with MSVC. Run from any prompt.
setlocal
set HERE=%~dp0
set VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe
set VSDIR=
for /f "usebackq delims=" %%i in (`call "%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set VSDIR=%%i
if not defined VSDIR (echo MSVC not found & exit /b 1)
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
pushd "%HERE%"
cl /nologo /O2 /EHsc /std:c++17 /LD /MT wqa_native.cpp /Fe:wqa_native.dll /link /NOLOGO || (popd & exit /b 1)
del /q wqa_native.obj wqa_native.exp wqa_native.lib 2>nul
popd
echo built %HERE%wqa_native.dll
