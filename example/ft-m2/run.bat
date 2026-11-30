@echo off
setlocal
rem M-FT2 acceptance (ft-m2): r.ibl / r.water / r.all.
rem ASCII only; CRLF. Usage:
rem   run.bat           render base/OFF shots for 3 switches x 2 backends
rem   run.bat verify    regression --only ft-m1 (defaults) + ft-m2 assertions
rem                     are enforced during render (OFF==nowater / differ / smoke)
set "ROOT=%~dp0..\.."
cd /d "%ROOT%"
if not exist "example\ft-m2" mkdir "example\ft-m2"

if /i "%~1"=="verify" goto :verify

echo === render ft-m2 switch shots (DX12 + VULKAN) ===
python "example\ft-m2\render_all.py"
if errorlevel 1 exit /b 1
echo.
echo SHOTS WRITTEN: example\ft-m2
echo Run "run.bat verify" for regression gate
exit /b 0

:verify
python modules\test-framework\regression.py --only ft-m2
if errorlevel 1 exit /b 1
echo.
echo FT-M2 VERIFY: ALL GREEN
exit /b 0
