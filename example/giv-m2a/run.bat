@echo off
setlocal enabledelayedexpansion
rem ---- M-GIV2a world-cache upgrade acceptance: 4 baselines legacy/giv2a x dx12/vulkan ----
rem usage: run.bat verify
rem Model-state cache-viz, s11 semantics. cache-viz is mutually exclusive with --scene
rem - M-E1b.0 forces mode=Scene when --scene given, and probe_ is only true in the
rem model path (initProbe). Test scene = 2 walls + 3 boxes nmesh built by
rem make_giv2a_glb.py + nanite-tools cluster.
rem Ladder semantics: converged steady-state pixels are identical between legacy and
rem giv2a chains by design - the four-piece upgrade is convergence dynamics, fixed
rem point unchanged. Pixel fc ladder retired. GPU execution proof = in-engine readback
rem evidence anchor:
rem   giv2a run MUST log "M-GIV2a chain evidence activeCount=N lumDeltaMax=X"
rem   (activeCount==0 or lumDeltaMax==0 goes to deviceError branch = anchor missing)
rem   legacy run MUST NOT log anything M-GIV2a (flag-gated evidence chain)
rem NOTE: echo text inside if/else blocks must avoid bare parentheses - cmd parser
rem breaks on them. Keep echo lines paren-free.
set "ROOT=%~dp0..\.."
set "MODEL=giv2a-scene.nmesh"
set "OUT=%~dp0"
set "FAIL=0"

if /i "%~1"=="verify" goto verify
echo usage: run.bat verify
exit /b 2

:verify
echo [shot] wc-legacy both backends
for %%B in (dx12 vulkan) do (
  "%ROOT%\build\%%B\viewer.exe" --mode cache-viz --model "%MODEL%" --frames 16 --no-hud --size 960x540 --yaw 12 --pitch 9 --dist 18 --screenshot "%OUT%verify-wc-legacy-%%B.png" > "%OUT%verify-wc-legacy-%%B.log" 2>&1
  if errorlevel 1 (
    echo [FAIL] wc-legacy-%%B render exited nonzero
    set FAIL=1
  )
)
echo [shot] wc-giv2a both backends
for %%B in (dx12 vulkan) do (
  "%ROOT%\build\%%B\viewer.exe" --mode cache-viz --model "%MODEL%" --frames 16 --no-hud --size 960x540 --yaw 12 --pitch 9 --dist 18 --wc-giv2a 1 --screenshot "%OUT%verify-wc-giv2a-%%B.png" > "%OUT%verify-wc-giv2a-%%B.log" 2>&1
  if errorlevel 1 (
    echo [FAIL] wc-giv2a-%%B render exited nonzero
    set FAIL=1
  )
)

echo [check] bytes vs frozen baselines
for %%B in (dx12 vulkan) do (
  call :bytes wc-legacy-%%B
  call :bytes wc-giv2a-%%B
)

echo [check] evidence anchors: legacy clean / giv2a has chain evidence
for %%B in (dx12 vulkan) do (
  findstr /c:"M-GIV2a" "%OUT%verify-wc-legacy-%%B.log" >nul 2>&1
  if !errorlevel! equ 0 (
    echo [FAIL] ladder %%B: legacy run logged M-GIV2a - evidence chain leaked past flag
    set FAIL=1
  ) else (
    echo [OK] ladder %%B: legacy clean - no M-GIV2a output
  )
  findstr /c:"chain evidence activeCount" "%OUT%verify-wc-giv2a-%%B.log" >nul 2>&1
  if !errorlevel! equ 0 (
    echo [OK] ladder %%B: giv2a chain evidence anchor present
  ) else (
    echo [FAIL] ladder %%B: giv2a chain evidence anchor MISSING
    set FAIL=1
  )
)

if !FAIL! neq 0 (
  echo VERIFY FAIL
  exit /b 1
)
echo VERIFY PASS
exit /b 0

:bytes
fc /b >nul "%OUT%verify-%~1.png" "%~dp0%~1.png" >nul 2>&1
if !errorlevel! equ 0 (
  echo [OK] %~1 bytes identical to baseline
) else (
  echo [FAIL] %~1 bytes DIFFER from baseline
  set FAIL=1
)
exit /b 0
