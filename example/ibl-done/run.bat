@echo off
setlocal
rem M-IBL close-out acceptance (ibl-done).
rem ASCII only; CRLF; no parentheses in echo blocks; no for %%B loops
rem (cmd //c from a POSIX shell mangles %%B into %B - keep backends unrolled).
rem Usage:
rem   run.bat           render the two IBL baselines into this folder
rem   run.bat verify    run the registered ibl-done card on both backends
rem
rem Covers: G0 (IBL chain in regression), C3 (official 1:1 composition is the
rem only path; legacy 62-line branch deleted), C8 (explicit .env failure must
rem refuse to run, exit 1). Negative case is registered in cases.json.
set "ROOT=%~dp0..\.."
cd /d "%ROOT%"
if not exist "example\ibl-done" mkdir "example\ibl-done"

if /i "%~1"=="verify" goto :verify
goto :render

:render
echo === render ibl-done baselines (DX12) ===
"build\DX12\viewer.exe" --model ToyCar.glb --env "%ROOT%/assets/env/babylon_studio.hdr" --shading pbr --no-env-bg --tonemap none --sun 0 --env-rot 180 --clear-color 0,0,0,1 --cam-direct "-0.0169006381,0.0253599286,0.0302319955,0.01712,-0.0266,-0.0202,51.57" --size 960x540 --frames 8 --no-hud --screenshot "%ROOT%\example\ibl-done\toycar-align-dx12.png" > "%ROOT%\build\regression\ibl-done-align-dx12.log" 2>&1
if errorlevel 1 exit /b 1
"build\DX12\viewer.exe" --model ToyCar.glb --env "%ROOT%/assets/env/studio_01_2k.hdr" --shading pbr --no-env-bg --tonemap none --sun 0 --cam-official --size 960x540 --frames 8 --no-hud --screenshot "%ROOT%\example\ibl-done\toycar-gltf-dx12.png" > "%ROOT%\build\regression\ibl-done-gltf-dx12.log" 2>&1
if errorlevel 1 exit /b 1
echo === render ibl-done baselines (VULKAN) ===
"build\VULKAN\viewer.exe" --model ToyCar.glb --env "%ROOT%/assets/env/babylon_studio.hdr" --shading pbr --no-env-bg --tonemap none --sun 0 --env-rot 180 --clear-color 0,0,0,1 --cam-direct "-0.0169006381,0.0253599286,0.0302319955,0.01712,-0.0266,-0.0202,51.57" --size 960x540 --frames 8 --no-hud --screenshot "%ROOT%\example\ibl-done\toycar-align-vulkan.png" > "%ROOT%\build\regression\ibl-done-align-vulkan.log" 2>&1
if errorlevel 1 exit /b 1
"build\VULKAN\viewer.exe" --model ToyCar.glb --env "%ROOT%/assets/env/studio_01_2k.hdr" --shading pbr --no-env-bg --tonemap none --sun 0 --cam-official --size 960x540 --frames 8 --no-hud --screenshot "%ROOT%\example\ibl-done\toycar-gltf-vulkan.png" > "%ROOT%\build\regression\ibl-done-gltf-vulkan.log" 2>&1
if errorlevel 1 exit /b 1
echo.
echo BASELINES WRITTEN: example\ibl-done
echo Run "run.bat verify" to compare with regression.py
exit /b 0

:verify
python modules\test-framework\regression.py --only ibl-done
if errorlevel 1 exit /b 1
echo.
echo IBL-DONE VERIFY: ALL GREEN
exit /b 0
