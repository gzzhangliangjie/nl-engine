@echo off
setlocal
rem M-CS1 acceptance (cs-calib): K1 calibration card -- albedo passthrough mode 11.
rem ASCII only; backends unrolled. Usage:
rem   run.bat           render K1 pair into this folder (base for cases.json baseline)
rem   run.bat verify    regression --only cs-calib
set "ROOT=%~dp0..\.."
cd /d "%ROOT%"
if not exist "example\cs-calib" mkdir "example\cs-calib"
set "COMMON=--mode probe --model Suzanne.nmesh --frames 8 --no-hud --size 960x540 --yaw 12 --pitch 9 --dist 7 --shading albedo"

echo === render K1 albedo calib (DX12) ===
"build\DX12\viewer.exe" %COMMON% --screenshot "%ROOT%\example\cs-calib\k1-albedo-dx12.png" > "%ROOT%\build\regression\cs-calib-dx12.log" 2>&1
if errorlevel 1 exit /b 1
echo === render K1 albedo calib (VULKAN) ===
"build\VULKAN\viewer.exe" %COMMON% --screenshot "%ROOT%\example\cs-calib\k1-albedo-vulkan.png" > "%ROOT%\build\regression\cs-calib-vulkan.log" 2>&1
if errorlevel 1 exit /b 1
echo OK
exit /b 0

:verify
python "%ROOT%\modules\test-framework\regression.py" --only cs-calib
exit /b %errorlevel%
