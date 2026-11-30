@echo off
setlocal
rem M-FT0 acceptance (ft-m0): r.* render-feature toggle layer.
rem ASCII only; CRLF; backends unrolled (no for %%B under cmd //c from POSIX shell).
rem Usage:
rem   run.bat           render the bloom ON/OFF pair into this folder
rem   run.bat verify    regression --only ft-m0 + ON/OFF differ assertion
rem
rem The pair proves runtime switching through the console channel:
rem   ON  = --console-exec "r.bloom 1"   (glue sets FrameParams.bloomEnable)
rem   OFF = --console-exec "r.bloom 0"
rem Default-state zero-drift is covered by regression --only night-demo
rem (CLI --bloom path untouched; dirty glue = no overwrite unless set).
set "ROOT=%~dp0..\.."
cd /d "%ROOT%"
if not exist "example\ft-m0" mkdir "example\ft-m0"
set "SCENE=%ROOT%/example/night-demo/night-demo.scene"
set "COMMON=--mode scene --scene %SCENE% --frames 8 --no-hud --size 960x540 --yaw 40 --pitch 11 --dist 10 --sky-bg --weather-seed 7 --weather-preset clear --weather-t 580"

if /i "%~1"=="verify" goto :verify

echo === render ft-m0 bloom pair (DX12) ===
"build\DX12\viewer.exe" %COMMON% --console-exec "r.bloom 1" --screenshot "%ROOT%\example\ft-m0\bloom-on-dx12.png" > "%ROOT%\build\regression\ft-m0-on-dx12.log" 2>&1
if errorlevel 1 exit /b 1
"build\DX12\viewer.exe" %COMMON% --console-exec "r.bloom 0" --screenshot "%ROOT%\example\ft-m0\bloom-off-dx12.png" > "%ROOT%\build\regression\ft-m0-off-dx12.log" 2>&1
if errorlevel 1 exit /b 1
echo === render ft-m0 bloom pair (VULKAN) ===
"build\VULKAN\viewer.exe" %COMMON% --console-exec "r.bloom 1" --screenshot "%ROOT%\example\ft-m0\bloom-on-vulkan.png" > "%ROOT%\build\regression\ft-m0-on-vulkan.log" 2>&1
if errorlevel 1 exit /b 1
"build\VULKAN\viewer.exe" %COMMON% --console-exec "r.bloom 0" --screenshot "%ROOT%\example\ft-m0\bloom-off-vulkan.png" > "%ROOT%\build\regression\ft-m0-off-vulkan.log" 2>&1
if errorlevel 1 exit /b 1
echo.
echo PAIR WRITTEN: example\ft-m0
echo Run "run.bat verify" for regression + differ assertion
exit /b 0

:verify
python modules\test-framework\regression.py --only ft-m0
if errorlevel 1 exit /b 1
python -c "import hashlib,sys;a=hashlib.md5(open('example/ft-m0/bloom-on-dx12.png','rb').read()).hexdigest();b=hashlib.md5(open('example/ft-m0/bloom-off-dx12.png','rb').read()).hexdigest();c=hashlib.md5(open('example/ft-m0/bloom-on-vulkan.png','rb').read()).hexdigest();d=hashlib.md5(open('example/ft-m0/bloom-off-vulkan.png','rb').read()).hexdigest();assert a!=b, 'ON==OFF dx12: switch not effective';assert c!=d, 'ON==OFF vulkan: switch not effective';print('ON/OFF differ assertion: PASS (both backends)')"
if errorlevel 1 exit /b 1
echo.
echo FT-M0 VERIFY: ALL GREEN
exit /b 0
