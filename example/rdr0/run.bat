@echo off
rem M-RD-RENDER render-chain-unification gate: dual-backend regression over the rdr0 card.
rem Usage: run.bat [dx12|vulkan|all]   (default all)
setlocal
set "ROOT=%~dp0..\.."
set "BE=%~1"
if "%BE%"=="" set "BE=all"

echo [seg1] rdr0 card dual-backend regression (3 image anchors: aerial/plaza/street)
if /i "%BE%"=="dx12" (
    python "%ROOT%\tools\regression.py" --only rdr0 --backend dx12 || exit /b 1
) else if /i "%BE%"=="vulkan" (
    python "%ROOT%\tools\regression.py" --only rdr0 --backend vulkan || exit /b 1
) else (
    python "%ROOT%\tools\regression.py" --only rdr0 --backend dx12 || exit /b 1
    python "%ROOT%\tools\regression.py" --only rdr0 --backend vulkan || exit /b 1
)
echo rdr0 gate PASS
