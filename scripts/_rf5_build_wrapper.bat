@echo off
set NL_BUILD_MAINREPO=1
call "%~dp0build-m0.2.bat" DX12 > "%~dp0..\bg-rf5-fullrebuild.log" 2>&1
echo RC=%ERRORLEVEL% > "%~dp0..\bg-rf5-fullrebuild.rc"
