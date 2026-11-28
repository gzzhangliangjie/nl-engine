@echo off
rem M-ASG2 (asg-m2) acceptance runner - case cards in example\cases.json
rem Usage: run.bat [case-id]   (no arg = all cases)
setlocal enabledelayedexpansion
set ROOT=%~dp0..\..
set EXE=%ROOT%\build\DX12\viewer.exe
if "%NL_BACKEND%"=="VULKAN" set EXE=%ROOT%\build\VULKAN\viewer.exe
set CASE=%~1
if "%CASE%"=="" (
  call :run asg2off
  call :run asg2on
  call :run asg2selftest
  goto :eof
)
call :run %CASE%
goto :eof

:run
echo [asg-m2] case %~1
set CHAINS=terrain_gz_vg.nmesh,terrain_gz_vg.glb;water_gz_vg.nmesh,water_gz_vg.glb;city_gz_core_lm.nmesh,city_gz_core_lm.glb
if "%~1"=="asg2off" "%EXE%" --scene "%ROOT%\example\ecs-e1b\ecs-e1b-shadow.scene" --scene-nanite "%CHAINS%" --shading pbr --no-hud --screenshot "%ROOT%\example\asg-m2\%~1-%NL_BACKEND:-=%-shot.png" --frames 8 --size 960x540 --pivot -520,-17250 --yaw 150 --pitch 55 --dist 2600
if "%~1"=="asg2on" "%EXE%" --scene "%ROOT%\example\ecs-e1b\ecs-e1b-shadow.scene" --scene-nanite "%CHAINS%" --gtao --shading pbr --gtao-radius 60 --no-hud --screenshot "%ROOT%\example\asg-m2\%~1-%NL_BACKEND:-=%-shot.png" --frames 8 --size 960x540 --pivot -520,-17250 --yaw 150 --pitch 55 --dist 2600
if "%~1"=="asg2selftest" "%EXE%" --selftest
goto :eof
