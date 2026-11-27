@echo off
rem ==== M-TOOL1 particle tuner RPC acceptance (tools track, tool-version deliverable) ====
rem Gates in one run (python twin = editor-side RpcHost stand-in on 29110):
rem   1. DX12 RPC round-trip   - viewer --editor-bridge --particles --nfx e5_spin.nfx
rem                              getState -> setParams -> re-read -> saveNfx -> negative
rem   2. VULKAN RPC round-trip - same script, VK backend
rem   3. GPU evidence DX12     - tuned.nfx (params saved in gate 1) re-rendered
rem   4. GPU evidence VULKAN   - same
rem Exit 0 = all green. Build first: configure + nmake (see MILESTONES.md M-TOOL1)
setlocal
set "ROOT=%~dp0..\.."
set "D=%~dp0"
set "DX=%ROOT%\build\DX12\viewer.exe"
set "VK=%ROOT%\build\VULKAN\viewer.exe"
set "NFX=%ROOT%\assets\efx\e5_spin.nfx"

if not exist "%DX%" (echo [ERROR] DX12 viewer not built & exit /b 1)
if not exist "%VK%" (echo [ERROR] VULKAN viewer not built & exit /b 1)
if not exist "%NFX%" (echo [ERROR] source nfx missing & exit /b 1)

echo === 1. DX12 RPC round-trip (getState/setParams/saveNfx/negative) ===
taskkill /IM viewer.exe /F >nul 2>&1
start "" /b "%DX%" --editor-bridge --particles --nfx "%NFX%"
python "%D%verify_rpc.py"
if errorlevel 1 goto :fail
taskkill /IM viewer.exe /F >nul 2>&1
timeout /t 2 /nobreak >nul

echo === 2. VULKAN RPC round-trip (same script, VK backend) ===
start "" /b "%VK%" --editor-bridge --particles --nfx "%NFX%"
python "%D%verify_rpc.py"
if errorlevel 1 goto :fail
taskkill /IM viewer.exe /F >nul 2>&1
timeout /t 2 /nobreak >nul

echo === 3. GPU evidence DX12: tuned.nfx (rate 90/120, size 0.9) re-render ===
"%DX%" --screenshot "%D%tuned-dx12.png" --frames 8 --no-hud --size 960x540 --particles --nfx "%D%out\tuned.nfx" > "%D%viewer-dx12.log" 2>&1
if errorlevel 1 (type "%D%viewer-dx12.log" & echo [ERROR] DX12 viewer FAILED & goto :fail)

echo === 4. GPU evidence VULKAN: same tuned.nfx ===
"%VK%" --screenshot "%D%tuned-vulkan.png" --frames 8 --no-hud --size 960x540 --particles --nfx "%D%out\tuned.nfx" > "%D%viewer-vulkan.log" 2>&1
if errorlevel 1 (type "%D%viewer-vulkan.log" & echo [ERROR] VULKAN viewer FAILED & goto :fail)

echo === PARTICLES-EDITOR-M1 ACCEPTANCE: ALL GREEN ===
exit /b 0

:fail
taskkill /IM viewer.exe /F >nul 2>&1
echo FAILED
exit /b 1
