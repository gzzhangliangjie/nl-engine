@echo off
rem M-ASG1 (asg-m1) acceptance runner - case cards in example\cases.json
rem Usage: run.bat [case-id]   (no arg = all cases)
setlocal enabledelayedexpansion
set ROOT=%~dp0..\..
set EXE=%ROOT%\build\DX12\viewer.exe
if "%NL_BACKEND%"=="VULKAN" set EXE=%ROOT%\build\VULKAN\viewer.exe
set CASE=%~1
if "%CASE%"=="" (
  call :run asg1citytoon
  call :run asg1mix
  call :run asg1group
  call :run asg1todnoon
  call :run asg1toddawn
  call :run asg1prim
  call :run asg1selftest
  goto :eof
)
call :run %CASE%
goto :eof

:run
echo [asg-m1] case %~1
if "%~1"=="asg1citytoon" "%EXE%" --scene "%ROOT%\example\ecs-e1b\ecs-e1b-shadow.scene" --no-hud --screenshot "%ROOT%\example\asg-m1\%~1-%NL_BACKEND:-=%-shot.png" --frames 8 --size 960x540 --yaw 35 --pitch 18 --shading toon --outline-clip 0.02
if "%~1"=="asg1mix" "%EXE%" --scene "%ROOT%\example\ecs-e1b\ecs-e1b-shadow.scene" --no-hud --screenshot "%ROOT%\example\asg-m1\%~1-%NL_BACKEND:-=%-shot.png" --frames 8 --size 960x540 --yaw 35 --pitch 18 --shading pbr --obj-attrs "%ROOT%\example\asg-m1\attrs-mix.json"
if "%~1"=="asg1group" "%EXE%" --scene "%ROOT%\example\asg-m1\asg1-group.scene" --no-hud --screenshot "%ROOT%\example\asg-m1\%~1-%NL_BACKEND:-=%-shot.png" --frames 8 --size 960x540 --yaw 35 --pitch 18 --shading pbr --obj-attrs "%ROOT%\example\asg-m1\attrs-group.json"
if "%~1"=="asg1todnoon" "%EXE%" --scene "%ROOT%\example\ecs-e1b\ecs-e1b-shadow.scene" --no-hud --screenshot "%ROOT%\example\asg-m1\%~1-%NL_BACKEND:-=%-shot.png" --frames 8 --size 960x540 --yaw 35 --pitch 18 --tod 12
if "%~1"=="asg1toddawn" "%EXE%" --scene "%ROOT%\example\ecs-e1b\ecs-e1b-shadow.scene" --no-hud --screenshot "%ROOT%\example\asg-m1\%~1-%NL_BACKEND:-=%-shot.png" --frames 8 --size 960x540 --yaw 35 --pitch 18 --tod 6.5
if "%~1"=="asg1prim" "%EXE%" --no-hud --screenshot "%ROOT%\example\asg-m1\%~1-%NL_BACKEND:-=%-shot.png" --frames 8 --size 960x540 --yaw 12 --pitch 9 --dist 4.2 --cull back --shading pbr --prim-mode 0:6
if "%~1"=="asg1selftest" "%EXE%" --selftest
goto :eof
