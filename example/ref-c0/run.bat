@echo off
setlocal
rem ==== M-REF1 qualitative reference case (Cornell Box) ==============
rem External baseline = bitterli CC0 path-traced reference render.
rem Qualitative comparison only: no byte diff (regression qual tier).
rem usage: run.bat [all|cornell-box]
set "ROOT=%~dp0..\.."
set "OUT=%ROOT%\build\showcase\runs"
if not exist "%OUT%" mkdir "%OUT%"
set "DX=%ROOT%\build\dx12\viewer.exe"
set "VK=%ROOT%\build\vulkan\viewer.exe"
call :check "%DX%" || exit /b 1
call :check "%VK%" || exit /b 1
set "CASE=%~1"
if "%CASE%"=="" set "CASE=all"
if "%CASE%"=="all" set "CASE=cornell-box"
if not "%CASE%"=="cornell-box" (
  echo [ERROR] unknown case "%CASE%", expected: cornell-box
  exit /b 1
)
set "SCENE=%ROOT%\example\ref-c0\cornell.scene"
if not exist "%SCENE%" (
  echo [ERROR] scene missing: %SCENE%
  exit /b 1
)
set "ARGS=--scene "%SCENE%" --no-hud --frames 8 --size 960x540 --yaw 0 --pitch 0 --dist 6.9 --console-exec "cam.fov 20"
set "OUTP=%OUT%\ref-c0-cornell-box-@B@.png"
set "OUTP=%OUTP:@B@=dx12%"
call :shot "%DX%" "%OUTP%" || exit /b 1
set "OUTP=%OUT%\ref-c0-cornell-box-@B@.png"
set "OUTP=%OUTP:@B@=vulkan%"
call :shot "%VK%" "%OUTP%" || exit /b 1
echo [OK] ref-c0 cornell-box dx12+vulkan shots done
exit /b 0

:check
if not exist "%~1" (
  echo [ERROR] viewer.exe missing: %~1
  exit /b 1
)
exit /b 0

:shot
rem %1=exe %2=out png
"%~1" %ARGS% --screenshot "%~2"
if errorlevel 1 (
  echo [ERROR] shot failed: %~2
  exit /b 1
)
if not exist "%~2" (
  echo [ERROR] screenshot missing: %~2
  exit /b 1
)
exit /b 0
