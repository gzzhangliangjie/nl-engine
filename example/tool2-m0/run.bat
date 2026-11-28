@echo off
rem ==== M-TOOL2 acceptance (tools track): EFF1 ledger + KTX2 cubemap/Zstd ====
rem Gates in one run (all assertions in verify.py / drive_hot.py):
rem   1. selftest          - ktx2 cube+zstd closed loop (synthetic raw-block frame) + negatives
rem   2. 2D regression     - viewer --ktx2 bc7_test_sc.ktx2 (scheme=0, faceCount=1) both backends
rem   3. cube+zstd         - viewer --ktx2 Ryfjallet_cubemap_bc7.ktx2 (scheme=2, 6 faces) both backends
rem   4. hot reload ledger - drive_hot.py: mtime-bump pstonemap(1 PSO)+vsrtpresent(9 PSO), no failures
rem   5. verify.py         - independent twin: container fields + log anchors + PNG evidence
rem Exit 0 = all green.
setlocal
set "ROOT=%~dp0..\.."
set "D=%~dp0"
set "DX=%ROOT%\build\DX12\viewer.exe"
set "VK=%ROOT%\build\VULKAN\viewer.exe"
set "KTX2D=%ROOT%\assets\textures\bc7_test_sc.ktx2"
set "KTXCUBE=%ROOT%\assets\textures\Ryfjallet_cubemap_bc7.ktx2"

if not exist "%DX%" (echo [ERROR] DX12 viewer not built & exit /b 1)
if not exist "%VK%" (echo [ERROR] VULKAN viewer not built & exit /b 1)
if not exist "%KTX2D%"  (echo [ERROR] missing %KTX2D% & exit /b 1)
if not exist "%KTXCUBE%" (echo [ERROR] missing %KTXCUBE% & exit /b 1)

echo === 1. selftest (ktx2 cube+zstd closed loop + negatives) ===
"%DX%" --selftest > "%D%selftest.log" 2>&1
if errorlevel 1 (type "%D%selftest.log" & echo [ERROR] selftest FAILED & exit /b 1)
findstr /C:"SELFTEST PASS" "%D%selftest.log"

echo === 2. 2D ktx2 regression (scheme=0, single face) both backends ===
"%DX%" --screenshot "%D%ktx2-2d-dx12.png" --frames 8 --no-hud --size 960x540 --ktx2 "%KTX2D%" > "%D%viewer-dx12.log" 2>&1
if errorlevel 1 (type "%D%viewer-dx12.log" & echo [ERROR] DX12 2D FAILED & exit /b 1)
"%VK%" --screenshot "%D%ktx2-2d-vulkan.png" --frames 8 --no-hud --size 960x540 --ktx2 "%KTX2D%" > "%D%viewer-vulkan.log" 2>&1
if errorlevel 1 (type "%D%viewer-vulkan.log" & echo [ERROR] VULKAN 2D FAILED & exit /b 1)

echo === 3. cubemap + zstd (scheme=2, 6 faces) both backends ===
"%DX%" --screenshot "%D%ktx2-cube-dx12.png" --frames 8 --no-hud --size 960x540 --ktx2 "%KTXCUBE%" > "%D%viewer-dx12.log" 2>&1
if errorlevel 1 (type "%D%viewer-dx12.log" & echo [ERROR] DX12 cube FAILED & exit /b 1)
"%VK%" --screenshot "%D%ktx2-cube-vulkan.png" --frames 8 --no-hud --size 960x540 --ktx2 "%KTXCUBE%" > "%D%viewer-vulkan.log" 2>&1
if errorlevel 1 (type "%D%viewer-vulkan.log" & echo [ERROR] VULKAN cube FAILED & exit /b 1)

echo === 4. hot reload ledger E2E (DX12: pstonemap 1 PSO + vsrtpresent 9 PSO) ===
python "%D%drive_hot.py" --viewer "%DX%" --artifact "%ROOT%\build\DX12\shaders\rt.pstonemap.dxil" --artifact-vs "%ROOT%\build\DX12\shaders\rt.vsrtpresent.dxil" > "%D%hot-dx12.log" 2>&1
if errorlevel 1 (type "%D%hot-dx12.log" & echo [ERROR] hot reload E2E FAILED & exit /b 1)
type "%D%hot-dx12.log"

echo === 5. independent verify ===
python "%D%verify.py" --root "%ROOT%" --dir "%D%." || exit /b 1

echo === TOOL2-M0 ACCEPTANCE: ALL GREEN ===
exit /b 0
