@echo off
setlocal
rem S0 one-shot configure + build + selftest for one backend (stage-neutral; filename kept for history).
rem Usage: scripts\build-m0.2.bat DX12   (or VULKAN)
rem NMake generator is mandatory: the VS generator breaks when HTTPS_PROXY and
rem https_proxy both exist (case-insensitive Hashtable collision in MSBuild).
rem
rem vcvars64.bat is NOT used: on this machine it calls reg.exe to locate the
rem Windows SDK, and reg.exe is blocked by the sandbox policy. All three env
rem vars are set explicitly from the paths verified in M0.0.

set "BACKEND=%~1"
if "%BACKEND%"=="" set "BACKEND=DX12"

rem wt-gate (2026-11-13): this bat builds the tree the SCRIPT LIVES IN
rem (%~dp0..), not cwd -- the #1 silent wrong-tree failure mode. Refuse to
rem run outside a registered ACTIVE worktree; mainline override is explicit:
rem   set NL_BUILD_MAINREPO=1   (or use scripts\wt.bat <track> build ...)
python "%~dp0..\tools\wt_gate.py" check-build "%~f0"
if errorlevel 1 exit /b 1

set "ROOT=%~dp0.."
set "MSVC=C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Tools\MSVC\14.38.33130"
set "SDK=C:\Program Files (x86)\Windows Kits\10"
set "SDKVER=10.0.26100.0"
set "CMAKE_BIN=E:\UE_STUDY_2026\.build-tools\cmake-3.31.6-windows-x86_64\bin\cmake.exe"
rem M-EFF3 (2026-11-30): Ninja portable generator + incremental configure.
rem   NL_NINJA=1     -> use Ninja (portable exe below) instead of NMake
rem   NL_CONFIGURE=1 -> force a configure run (first build does it anyway)
rem   NL_PCH=1       -> pass -DNL_PCH=ON (precompiled headers, EFF3 step 2)
set "NINJA_BIN=E:\UE_STUDY_2026\.build-tools\ninja-1.12.1\ninja.exe"

set "INCLUDE=%MSVC%\include;%MSVC%\atlmfc\include;%SDK%\Include\%SDKVER%\ucrt;%SDK%\Include\%SDKVER%\shared;%SDK%\Include\%SDKVER%\um;%SDK%\Include\%SDKVER%\winrt"
set "LIB=%MSVC%\lib\x64;%MSVC%\atlmfc\lib\x64;%SDK%\Lib\%SDKVER%\ucrt\x64;%SDK%\Lib\%SDKVER%\um\x64"
set "PATH=%MSVC%\bin\Hostx64\x64;%SDK%\bin\%SDKVER%\x64;%PATH%"
rem crashrpt3 atlmfc: same as nl-football build.bat (VCToolsInstallDir with trailing backslash)
set "VCToolsInstallDir=%MSVC%\"

if not exist "%CMAKE_BIN%" set "CMAKE_BIN=cmake"

rem build\<backend> is reused so thirdparty stays incremental.
set "BUILDDIR=%ROOT%\build\%BACKEND%"

rem M-MOD0: subset build via NL_MODULES env var (semicolon list). Optional %2 =
rem build dir suffix (e.g. "subset" -> build\DX12-subset) to keep build\<backend>
rem cache in ALL state. Note: bat encoding must match the cmd ANSI codepage (GBK
rem on this machine) - UTF-8 Chinese comments get misparsed; this file is written
rem by AI tooling (always UTF-8) so it stays ASCII-only. Semicolon args also break
rem through bash/cmd quote stripping, so env var is the only subset channel.
set "MODULE_FLAGS="
if not "%NL_MODULES%"=="" set "MODULE_FLAGS=-DNL_MODULES=%NL_MODULES%"
set "BUILDDIR=%ROOT%\build\%BACKEND%"
if not "%~2"=="" set "BUILDDIR=%ROOT%\build\%BACKEND%-%~2"

set "DO_CONFIGURE=0"
if not exist "%BUILDDIR%\CMakeCache.txt" set "DO_CONFIGURE=1"
if "%NL_CONFIGURE%"=="1" set "DO_CONFIGURE=1"
if "%DO_CONFIGURE%"=="0" goto :nl_build
echo === configure backend=%BACKEND% ===
if "%NL_NINJA%"=="1" goto :nl_cfg_ninja
"%CMAKE_BIN%" -S "%ROOT%" -B "%BUILDDIR%" -G "NMake Makefiles" -DCMAKE_BUILD_TYPE=Release -DNL_GRAPHICS_BACKEND=%BACKEND% %MODULE_FLAGS%
if errorlevel 1 exit /b 1
goto :nl_build
:nl_cfg_ninja
if not exist "%NINJA_BIN%" (echo NINJA NOT FOUND: "%NINJA_BIN%" & exit /b 1)
set "PCH_FLAG="
if "%NL_PCH%"=="1" set "PCH_FLAG=-DNL_PCH=ON"
rem M-RF2: extra cmake configure flags passthrough (e.g. -DNL_WITH_DEMO=OFF, with NL_CONFIGURE=1)
set "EXTRA_FLAG=%NL_CMAKE_EXTRA%"
"%CMAKE_BIN%" -S "%ROOT%" -B "%BUILDDIR%" -G Ninja -DCMAKE_MAKE_PROGRAM="%NINJA_BIN%" -DCMAKE_BUILD_TYPE=Release -DNL_GRAPHICS_BACKEND=%BACKEND% %MODULE_FLAGS% %PCH_FLAG% %EXTRA_FLAG%
if errorlevel 1 exit /b 1
:nl_build

echo === build ===
"%CMAKE_BIN%" --build "%BUILDDIR%"
if errorlevel 1 exit /b 1

echo === selftest ===
"%BUILDDIR%\viewer.exe" --selftest
if errorlevel 1 exit /b 1

echo.
echo BUILD OK [%BACKEND%]: %BUILDDIR%\viewer.exe
exit /b 0
