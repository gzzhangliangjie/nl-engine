@echo off
setlocal
rem M-FT1 acceptance (ft-m1): pass-level switch batch wiring + clear-history semantics.
rem ASCII only; CRLF. Usage:
rem   run.bat           render base/ON/OFF shots for 14 switches x 2 backends
rem   run.bat verify    regression --only ft-m1 (+ render_all.py asserts already
rem                     enforced during render: OFF==base / ON!=base per group)
set "ROOT=%~dp0..\.."
cd /d "%ROOT%"
if not exist "example\ft-m1" mkdir "example\ft-m1"

if /i "%~1"=="verify" goto :verify

echo === render ft-m1 switch matrix (DX12 + VULKAN) ===
python "example\ft-m1\render_all.py"
if errorlevel 1 exit /b 1
echo.
echo SHOTS WRITTEN: example\ft-m1
echo Run "run.bat verify" for regression gate
exit /b 0

:verify
python modules\test-framework\regression.py --only ft-m1
if errorlevel 1 exit /b 1
echo.
echo FT-M1 VERIFY: ALL GREEN
exit /b 0
