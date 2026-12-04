@echo off
rem M-RF5 knife-3: low-parallel full rebuild (5 heavy TU parallel OOM seen, j2 fallback)
setlocal
set NL_BUILD_MAINREPO=1
set "ROOT=%~dp0.."
set "MSVC=C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Tools\MSVC\14.38.33130"
set "SDK=C:\Program Files (x86)\Windows Kits\10"
set "SDKVER=10.0.26100.0"
set "CMAKE_BIN=E:\UE_STUDY_2026\.build-tools\cmake-3.31.6-windows-x86_64\bin\cmake.exe"
set "INCLUDE=%MSVC%\include;%MSVC%\atlmfc\include;%SDK%\Include\%SDKVER%\ucrt;%SDK%\Include\%SDKVER%\shared;%SDK%\Include\%SDKVER%\um;%SDK%\Include\%SDKVER%\winrt"
set "LIB=%MSVC%\lib\x64;%MSVC%\atlmfc\lib\x64;%SDK%\Lib\%SDKVER%\ucrt\x64;%SDK%\Lib\%SDKVER%\um\x64"
set "PATH=%MSVC%\bin\Hostx64\x64;%SDK%\bin\%SDKVER%\x64;%PATH%"
set "VCToolsInstallDir=%MSVC%\"
set "BACKEND=%~1"
if "%BACKEND%"=="" set "BACKEND=DX12"
echo === low-parallel rebuild viewer [%BACKEND%] j2 ===
"%CMAKE_BIN%" --build "%ROOT%\build\%BACKEND%" --target viewer nl_shaders --parallel 2
if errorlevel 1 (echo BUILD_FAILED & exit /b 1)
echo === selftest [%BACKEND%] ===
"%ROOT%\build\%BACKEND%\viewer.exe" --selftest
if errorlevel 1 (echo SELFTEST_FAILED & exit /b 1)
echo VIEWER_BUILD_OK [%BACKEND%]
exit /b 0
