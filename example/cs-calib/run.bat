@echo off
setlocal
rem M-CS1/M-CS2 acceptance (cs-calib): K1 albedo calib (mode 11) + K2 IBL anchor.
rem ASCII only; backends unrolled. Usage:
rem   run.bat           render K1/K2 pairs into this folder (baselines for cases.json)
rem   run.bat verify    regression --only cs-calib
set "ROOT=%~dp0..\.."
cd /d "%ROOT%"
if not exist "example\cs-calib" mkdir "example\cs-calib"
set "COMMON=--mode probe --model Suzanne.nmesh --frames 8 --no-hud --size 960x540 --yaw 12 --pitch 9 --dist 7 --shading albedo"
set "K2ARGS=--model ToyCar.glb --env %ROOT%\assets\env\babylon_studio.hdr --shading pbr --no-env-bg --tonemap none --sun 0 --env-rot 180 --clear-color 0,0,0,1 --cam-direct -0.0169006381,0.0253599286,0.0302319955,0.01712,-0.0266,-0.0202,51.57 --size 960x540 --frames 8 --no-hud"

echo === render K1 albedo calib (DX12) ===
"build\DX12\viewer.exe" %COMMON% --screenshot "%ROOT%\example\cs-calib\k1-albedo-dx12.png" > "%ROOT%\build\regression\cs-calib-dx12.log" 2>&1
if errorlevel 1 exit /b 1
echo === render K1 albedo calib (VULKAN) ===
"build\VULKAN\viewer.exe" %COMMON% --screenshot "%ROOT%\example\cs-calib\k1-albedo-vulkan.png" > "%ROOT%\build\regression\cs-calib-vulkan.log" 2>&1
if errorlevel 1 exit /b 1
echo === render K2 IBL anchor (DX12) ===
"build\DX12\viewer.exe" %K2ARGS% --screenshot "%ROOT%\example\cs-calib\k2-ibl-dx12.png" > "%ROOT%\build\regression\cs-calib-k2-dx12.log" 2>&1
if errorlevel 1 exit /b 1
echo === render K2 IBL anchor (VULKAN) ===
"build\VULKAN\viewer.exe" %K2ARGS% --screenshot "%ROOT%\example\cs-calib\k2-ibl-vulkan.png" > "%ROOT%\build\regression\cs-calib-k2-vulkan.log" 2>&1
if errorlevel 1 exit /b 1
echo OK
exit /b 0

:verify
python "%ROOT%\modules\test-framework\regression.py" --only cs-calib
exit /b %errorlevel%
