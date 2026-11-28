@echo off
setlocal
rem ==== M-MS0 mesh shader hardware raster branch ============================
rem --mesh-raster: visbuf raster segment dispatches NVRHI MeshletPipeline
rem (DX12 DispatchMesh / VK VK_EXT_mesh_shader) instead of the frozen
rem drawIndexedIndirect vertex-pulling path. Same u64 vis buffer packing
-- (visbuf_common.slangh), same atomicMin, same scene/camera => the PNG
rem must be byte-identical to the software baseline (side-by-side¶ÔÅÄ).
rem usage: run.bat [all^|sw-triangle^|hw-triangle^|hw-cluster^|verify^|selftest]
set "ROOT=%~dp0..\.."
set "OUT=%ROOT%\build\showcase\runs"
if not exist "%OUT%" mkdir "%OUT%"
set "DX=%ROOT%\build\DX12\viewer.exe"
set "VK=%ROOT%\build\VULKAN\viewer.exe"
call :check "%DX%" || exit /b 1
call :check "%VK%" || exit /b 1
set "CASE=%~1"
if "%CASE%"=="" set "CASE=all"
if /i "%CASE%"=="sw-triangle" goto sw-triangle
if /i "%CASE%"=="hw-triangle" goto hw-triangle
if /i "%CASE%"=="hw-cluster" goto hw-cluster
if /i "%CASE%"=="verify" goto verify
if /i "%CASE%"=="selftest" goto selftest
if /i "%CASE%"=="all" goto all
echo usage: run.bat [all^|sw-triangle^|hw-triangle^|hw-cluster^|verify^|selftest]
exit /b 1

:all
call :sw-triangle || exit /b 1
call :hw-triangle || exit /b 1
call :hw-cluster || exit /b 1
call :verify || exit /b 1
call :selftest || exit /b 1
exit /b 0

:sw-triangle
echo === M-MS0 software raster baseline (frozen M7.0 path, triangle viz) ===
"%DX%" --mode visbuf --vis-viz triangle --screenshot "%OUT%\ms-sw-triangle-DX12.png" --frames 8 --no-hud --size 960x540 --yaw 12 --pitch 9 --dist 4.2 || exit /b 1
"%VK%" --mode visbuf --vis-viz triangle --screenshot "%OUT%\ms-sw-triangle-VULKAN.png" --frames 8 --no-hud --size 960x540 --yaw 12 --pitch 9 --dist 4.2 || exit /b 1
echo expected: identical to s7-visbuf triangle baseline (software path untouched)
exit /b 0

:hw-triangle
echo === M-MS0 mesh shader hardware raster (triangle viz, --mesh-raster) ===
"%DX%" --mode visbuf --vis-viz triangle --mesh-raster --screenshot "%OUT%\ms-hw-triangle-DX12.png" --frames 8 --no-hud --size 960x540 --yaw 12 --pitch 9 --dist 4.2 || exit /b 1
"%VK%" --mode visbuf --vis-viz triangle --mesh-raster --screenshot "%OUT%\ms-hw-triangle-VULKAN.png" --frames 8 --no-hud --size 960x540 --yaw 12 --pitch 9 --dist 4.2 || exit /b 1
echo expected: byte-identical to ms-sw-triangle same backend (u64 vis buffer¶ÔÅÄ)
exit /b 0

:hw-cluster
echo === M-MS0 mesh shader hardware raster (cluster viz, --mesh-raster) ===
"%DX%" --mode visbuf --vis-viz cluster --mesh-raster --screenshot "%OUT%\ms-hw-cluster-DX12.png" --frames 8 --no-hud --size 960x540 --yaw 12 --pitch 9 --dist 4.2 || exit /b 1
"%VK%" --mode visbuf --vis-viz cluster --mesh-raster --screenshot "%OUT%\ms-hw-cluster-VULKAN.png" --frames 8 --no-hud --size 960x540 --yaw 12 --pitch 9 --dist 4.2 || exit /b 1
echo expected: byte-identical to s7-visbuf cluster baseline same backend
exit /b 0

:verify
python "%ROOT%\example\ms-m0\verify.py" || exit /b 1
exit /b 0

:selftest
"%DX%" --selftest || exit /b 1
"%VK%" --selftest || exit /b 1
exit /b 0

:check
if not exist "%~1" (
    echo missing "%~1" -- build both backends first
    exit /b 1
)
exit /b 0
