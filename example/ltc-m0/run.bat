@echo off
setlocal
rem M-LTC0: LTC rect area light (--rect-light). Two cards:
rem   rect  = no entity lights, rect light injected by viewer flag (type=2)
rem   point = equivalent point light entity (flux reference, no flag)
rem Usage: run.bat   (re-shoots both backends + machine assertions, exit 0 = ok)
rem ASCII only; !VAR! delayed expansion inside for blocks (M4.1 lesson).

set "ROOT=%~dp0..\.."
set "OUT=%~dp0"
set FAIL=0

for %%B in (DX12 VULKAN) do (
  echo [shot] ltc-rect %%B ...
  "%ROOT%\build\%%B\viewer.exe" --scene "%OUT%ltc-rect.scene" --rect-light --screenshot "%OUT%shot-rect-%%B.png" --frames 8 --size 960x540 --no-hud --yaw 12 --pitch 9 --dist 18 > "%OUT%shot-rect-%%B.log" 2>&1
  if errorlevel 1 set FAIL=1
  echo [check] %%B rect: 7 objects / 1 light / injected+active anchors / deviceErrors=0 ...
  findstr /C:"ecs scene: 7 objects" "%OUT%shot-rect-%%B.log" >nul
  if errorlevel 1 set FAIL=1
  findstr /C:"--rect-light: test rect light injected" "%OUT%shot-rect-%%B.log" >nul
  if errorlevel 1 set FAIL=1
  findstr /C:"ltc: rect light active" "%OUT%shot-rect-%%B.log" >nul
  if errorlevel 1 set FAIL=1
  findstr /C:"deviceErrors=0" "%OUT%shot-rect-%%B.log" >nul
  if errorlevel 1 set FAIL=1
  if not exist "%OUT%shot-rect-%%B.png" set FAIL=1
  echo [shot] ltc-point %%B ...
  "%ROOT%\build\%%B\viewer.exe" --scene "%OUT%ltc-point.scene" --screenshot "%OUT%shot-point-%%B.png" --frames 8 --size 960x540 --no-hud --yaw 12 --pitch 9 --dist 18 > "%OUT%shot-point-%%B.log" 2>&1
  if errorlevel 1 set FAIL=1
  findstr /C:"1 lights (1 point)" "%OUT%shot-point-%%B.log" >nul
  if errorlevel 1 set FAIL=1
  findstr /C:"deviceErrors=0" "%OUT%shot-point-%%B.log" >nul
  if errorlevel 1 set FAIL=1
  if not exist "%OUT%shot-point-%%B.png" set FAIL=1
)

if %FAIL%==1 (
  echo [FAIL] ltc-m0 verify
  exit /b 1
)
echo [OK] ltc-m0 verify: rect/point cards pass on both backends
exit /b 0
