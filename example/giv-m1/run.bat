@echo off
setlocal
rem GI-VOL M-GIV1 - froxel volumetric light shafts (shadowed injection).
rem ASCII only; CRLF; no parentheses inside echo text in blocks.
rem Usage: run.bat verify   exit 0 = all checks green.
rem
rem What we assert:
rem   - 2 render cases re-shot on both backends, exit 0, deviceErrors=0
rem   - scene = ecs-e1b-shadow (key-light shadow=true); classic shadowMap chain
rem     only exists in ECS scenes, so the default model chain is NOT usable here
rem   - re-shots byte-identical to frozen baselines (deterministic)
rem   - froxe-sh-on differs from froxe-sh-off (shadow injection took effect)

set "ROOT=%~dp0..\.."
set "OUT=%~dp0"
set "SCENE=%ROOT%\example\ecs-e1b\ecs-e1b-shadow.scene"
set FAIL=0

echo [shot] froxe-sh-off both backends
for %%B in (dx12 vulkan) do (
  "%ROOT%\build\%%B\viewer.exe" --scene "%SCENE%" --frames 8 --no-hud --size 960x540 --yaw 12 --pitch 9 --froxel-density 0.1 --froxel-height 5 --froxel-far 12 --froxel-phase 0.5 --screenshot "%OUT%verify-froxe-sh-off-%%B.png" >nul
  if errorlevel 1 (
    echo [FAIL] froxe-sh-off-%%B viewer exited nonzero
    set FAIL=1
  )
)

echo [check] froxe-sh-off bytes vs frozen baseline
for %%B in (dx12 vulkan) do (
  fc /b "%OUT%froxe-sh-off-%%B.png" "%OUT%verify-froxe-sh-off-%%B.png" >nul
  if errorlevel 1 (
    echo [FAIL] froxe-sh-off-%%B bytes differ from baseline
    set FAIL=1
  ) else (
    echo [OK] froxe-sh-off-%%B bytes identical to baseline
  )
)

echo [shot] froxe-sh-on both backends
for %%B in (dx12 vulkan) do (
  "%ROOT%\build\%%B\viewer.exe" --scene "%SCENE%" --frames 8 --no-hud --size 960x540 --yaw 12 --pitch 9 --froxel-density 0.1 --froxel-height 5 --froxel-far 12 --froxel-phase 0.5 --froxel-shadow 1 --screenshot "%OUT%verify-froxe-sh-on-%%B.png" >nul
  if errorlevel 1 (
    echo [FAIL] froxe-sh-on-%%B viewer exited nonzero
    set FAIL=1
  )
)

echo [check] froxe-sh-on bytes vs frozen baseline
for %%B in (dx12 vulkan) do (
  fc /b "%OUT%froxe-sh-on-%%B.png" "%OUT%verify-froxe-sh-on-%%B.png" >nul
  if errorlevel 1 (
    echo [FAIL] froxe-sh-on-%%B bytes differ from baseline
    set FAIL=1
  ) else (
    echo [OK] froxe-sh-on-%%B bytes identical to baseline
  )
)

echo [check] shadow ladder: sh-on differs from sh-off
for %%B in (dx12 vulkan) do (
  fc /b "%OUT%froxe-sh-off-%%B.png" "%OUT%froxe-sh-on-%%B.png" >nul
  if NOT errorlevel 1 (
    echo [FAIL] froxe-sh-on-%%B identical to froxe-sh-off - shadow injection had no effect
    set FAIL=1
  )
)

if %FAIL%==0 (
  echo VERIFY PASS
  exit /b 0
)
echo VERIFY FAIL
exit /b 1
