@echo off
rem M-GAME2 preset-camera + PiP gate: dual-backend regression over the pip0 card.
rem Usage: run.bat [dx12|vulkan|all]   (default all)
setlocal
set "ROOT=%~dp0..\.."
set "BE=%~1"
if "%BE%"=="" set "BE=all"

echo [seg1] pip0 card dual-backend regression (selftest + 3 image anchors)
if /i "%BE%"=="dx12" (
    python "%ROOT%\tools\regression.py" --only pip0 --backend dx12 || exit /b 1
) else if /i "%BE%"=="vulkan" (
    python "%ROOT%\tools\regression.py" --only pip0 --backend vulkan || exit /b 1
) else (
    python "%ROOT%\tools\regression.py" --only pip0 --backend dx12 || exit /b 1
    python "%ROOT%\tools\regression.py" --only pip0 --backend vulkan || exit /b 1
)
echo pip0 gate PASS
