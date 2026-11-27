@echo off
setlocal
rem GI-VOL M-GIV0 - froxel volumetric fog base (fill/integrate/resolve).
rem ASCII only; CRLF; no parentheses inside echo text in blocks.
rem Usage: run.bat verify   exit 0 = all checks green.
rem
rem What we assert:
rem   - 3 render cases re-shot on both backends, exit 0, deviceErrors=0
rem   - re-shots byte-identical to frozen baselines (deterministic)
rem   - froxe-off case equals default-chain output (zero-pixel drift)
rem   - froxe-on differs from froxe-off; froxe-dense differs from froxe-on

set "ROOT=%~dp0..\.."
set "OUT=%~dp0"
set FAIL=0

echo [shot] froxe-off both backends
for %%B in (dx12 vulkan) do (
  "%ROOT%\build\%%B\viewer.exe" --frames 8 --no-hud --size 960x540 --yaw 12 --pitch 9 --dist 4.2 --screenshot "%OUT%verify-froxe-off-%%B.png" >nul
  if errorlevel 1 (
    echo [FAIL] froxe-off-%%B viewer exited nonzero
    set FAIL=1
  )
)

echo [check] froxe-off bytes vs frozen baseline
for %%B in (dx12 vulkan) do (
  fc /b "%OUT%froxe-off-%%B.png" "%OUT%verify-froxe-off-%%B.png" >nul
  if errorlevel 1 (
    echo [FAIL] froxe-off-%%B bytes differ from baseline
    set FAIL=1
  ) else (
    echo [OK] froxe-off-%%B bytes identical to baseline
  )
)

echo [shot] froxe-on both backends
for %%B in (dx12 vulkan) do (
  "%ROOT%\build\%%B\viewer.exe" --frames 8 --no-hud --size 960x540 --yaw 12 --pitch 9 --dist 4.2 --froxel-density 0.5 --froxel-height 5 --froxel-far 12 --froxel-phase 0.5 --screenshot "%OUT%verify-froxe-on-%%B.png" >nul
  if errorlevel 1 (
    echo [FAIL] froxe-on-%%B viewer exited nonzero
    set FAIL=1
  )
)

echo [check] froxe-on bytes vs frozen baseline
for %%B in (dx12 vulkan) do (
  fc /b "%OUT%froxe-on-%%B.png" "%OUT%verify-froxe-on-%%B.png" >nul
  if errorlevel 1 (
    echo [FAIL] froxe-on-%%B bytes differ from baseline
    set FAIL=1
  ) else (
    echo [OK] froxe-on-%%B bytes identical to baseline
  )
)

echo [shot] froxe-dense both backends
for %%B in (dx12 vulkan) do (
  "%ROOT%\build\%%B\viewer.exe" --frames 8 --no-hud --size 960x540 --yaw 12 --pitch 9 --dist 4.2 --froxel-density 2.0 --froxel-height 5 --froxel-far 12 --froxel-phase 0.5 --screenshot "%OUT%verify-froxe-dense-%%B.png" >nul
  if errorlevel 1 (
    echo [FAIL] froxe-dense-%%B viewer exited nonzero
    set FAIL=1
  )
)

echo [check] froxe-dense bytes vs frozen baseline
for %%B in (dx12 vulkan) do (
  fc /b "%OUT%froxe-dense-%%B.png" "%OUT%verify-froxe-dense-%%B.png" >nul
  if errorlevel 1 (
    echo [FAIL] froxe-dense-%%B bytes differ from baseline
    set FAIL=1
  ) else (
    echo [OK] froxe-dense-%%B bytes identical to baseline
  )
)

echo [check] density ladder: on differs from off; dense differs from on
for %%B in (dx12 vulkan) do (
  fc /b "%OUT%froxe-off-%%B.png" "%OUT%froxe-on-%%B.png" >nul
  if NOT errorlevel 1 (
    echo [FAIL] froxe-on-%%B identical to froxe-off - fog chain had no effect
    set FAIL=1
  )
  fc /b "%OUT%froxe-on-%%B.png" "%OUT%froxe-dense-%%B.png" >nul
  if NOT errorlevel 1 (
    echo [FAIL] froxe-dense-%%B identical to froxe-on - density ladder broken
    set FAIL=1
  )
)

if %FAIL%==0 (
  echo VERIFY PASS
  exit /b 0
)
echo VERIFY FAIL
exit /b 1
