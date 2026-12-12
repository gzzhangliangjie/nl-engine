@echo off
setlocal
set "ROOT=%~dp0.."
set "MSVC=C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Tools\MSVC\14.38.33130"
set "SDK=C:\Program Files (x86)\Windows Kits\10"
set "SDKVER=10.0.26100.0"
set "CMAKE_BIN=E:\UE_STUDY_2026\.build-tools\cmake-3.31.6-windows-x86_64\bin\cmake.exe"
set "INCLUDE=%MSVC%\include;%MSVC%\atlmfc\include;%SDK%\Include\%SDKVER%\ucrt;%SDK%\Include\%SDKVER%\shared;%SDK%\Include\%SDKVER%\um;%SDK%\Include\%SDKVER%\winrt"
set "LIB=%MSVC%\lib\x64;%MSVC%\atlmfc\lib\x64;%SDK%\Lib\%SDKVER%\ucrt\x64;%SDK%\Lib\%SDKVER%\um\x64"
set "PATH=%MSVC%\bin\Hostx64\x64;%SDK%\bin\%SDKVER%\x64;%PATH%"
set "VCToolsInstallDir=%MSVC%\"
echo === VK target build (viewer + stale tools, skip crashrpt) ===
"%CMAKE_BIN%" --build "%ROOT%\build\VULKAN" --target viewer nanite-tools material-graph-tools
set "NINJA_RC=%ERRORLEVEL%"
echo RC=%NINJA_RC%
exit /b %NINJA_RC%
