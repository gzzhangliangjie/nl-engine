@echo off
setlocal
rem ==== M-REF2 qualitative reference cases (NVIDIA ORCA Bistro) =====
rem External baseline = official NVIDIA Falcor renders (reference/).
rem White-model scope: geometry composition only, no material/light.
rem usage: run.bat [all^bistroexterior]
set "ROOT=%~dp0..\.."
set "OUT=%ROOT%\build\showcase\runs"
if not exist "%OUT%" mkdir "%OUT%"
set "DX=%ROOT%\build\dx12\viewer.exe"
set "VK=%ROOT%\build\vulkan\viewer.exe"
call :check "%DX%" || exit /b 1
call :check "%VK%" || exit /b 1
set "CASE=%~1"
if "%CASE%"=="" set "CASE=all"
if /i "%CASE%"=="bistroexterior" goto bistroexterior
if /i "%CASE%"=="all" goto all
echo usage: run.bat [all^bistroexterior]
exit /b 1

:all
call :bistroexterior || exit /b 1
exit /b 0

:bistroexterior
echo === M-REF2 BistroExterior (external ref: Bistro_Exterior_1.png) ===
"%DX%" --screenshot %OUT%\ref-b0-bistroexterior-DX12.png --frames 8 --no-hud --size 960x540 --yaw 60 --pitch 18 --cull back --model BistroExterior.glb || exit /b 1
"%VK%" --screenshot %OUT%\ref-b0-bistroexterior-VULKAN.png --frames 8 --no-hud --size 960x540 --yaw 60 --pitch 18 --cull back --model BistroExterior.glb || exit /b 1
exit /b 0

:check
if exist "%~1" exit /b 0
echo [ERROR] viewer.exe missing: %~1
echo Build current tree first: scripts\build-m0.2.bat DX12 / VULKAN
exit /b 1
