@echo off
setlocal
rem M-PTR0: path trace reference (--pathtrace 256). Progressive accumulation
rem 256 spp = 4 frames x 64 spp/frame on the visbuf reference chain (M9.2 machine).
rem Usage: run.bat   (re-shoots both backends; ALL assertions live in verify.py
rem                   -- findstr inside parenthesized for-blocks can hang on stdin,
rem                   2026-11-27 2h-hang incident. Keep this file shoot-only.)
rem ASCII only; CRLF (bat encoding gate).

set "ROOT=%~dp0..\.."
set "OUT=%~dp0"

for %%B in (DX12 VULKAN) do (
  echo [shot] pathtrace %%B ...
  "%ROOT%\build\%%B\viewer.exe" --model Suzanne-materials.nmesh --pathtrace 256 --screenshot "%OUT%shot-ptr-%%B.png" --no-hud --size 960x540 --yaw 12 --pitch 9 --dist 9 > "%OUT%shot-ptr-%%B.log" 2>&1
)
echo [shot] done; run verify.py for all assertions
exit /b 0
