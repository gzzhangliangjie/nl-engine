@echo off
rem ==== M-TOOL0 bake-bc7 acceptance (tools track, tool-version deliverable) ====
rem Gates in one run (all assertions in verify.py, no findstr - M-PTR0 lesson):
rem   1. selftest          - encode -> container -> parse closed loop + 2 negatives
rem   2. bake tier1.jpg    - real CC0 texture -> tier1-baked.ktx2 (committed evidence)
rem   3. usage / negative  - exit code contract (2 = usage error)
rem   4. viewer --ktx2     - DX12 + VULKAN GPU decode screenshots (right-half patch)
rem   5. verify.py         - independent python twin: container bytes + log anchors
rem Exit 0 = all green. Build first:
rem   configure + nmake (see MILESTONES.md M-TOOL0)
setlocal
set "ROOT=%~dp0..\.."
set "D=%~dp0"
set "TOOL=%ROOT%\build\DX12\bake-bc7.exe"
set "DX=%ROOT%\build\DX12\viewer.exe"
set "VK=%ROOT%\build\VULKAN\viewer.exe"
set "SRC=%ROOT%\assets\thirdparty\ambientcg-facades\tier1.jpg"

if not exist "%TOOL%" (echo [ERROR] bake-bc7 not built & exit /b 1)
if not exist "%DX%"   (echo [ERROR] DX12 viewer not built & exit /b 1)
if not exist "%VK%"   (echo [ERROR] VULKAN viewer not built & exit /b 1)
if not exist "%SRC%"  (echo [ERROR] source texture missing: tier1.jpg & exit /b 1)

echo === 1. selftest (closed loop + negatives) ===
"%TOOL%" selftest > "%D%selftest.log" 2>&1
if errorlevel 1 (type "%D%selftest.log" & echo [ERROR] selftest FAILED & exit /b 1)
type "%D%selftest.log"

echo === 2. bake real texture tier1.jpg (sRGB, full mip chain) ===
"%TOOL%" "%SRC%" "%D%tier1-baked.ktx2" > "%D%bake.log" 2>&1
if errorlevel 1 (type "%D%bake.log" & echo [ERROR] bake FAILED & exit /b 1)
type "%D%bake.log"

echo === 3a. usage: no args (exit 2 expected) ===
"%TOOL%" > "%D%usage.log" 2>&1
if errorlevel 2 (echo usage exit 2 OK) else (echo [ERROR] no-args should exit 2 & exit /b 1)
type "%D%usage.log"

echo === 3b. negative: unknown flag (exit 2 expected) ===
"%TOOL%" foo.png out.ktx2 --bogus > "%D%negative.log" 2>&1
if errorlevel 2 (echo negative exit 2 OK) else (echo [ERROR] bad flag should exit 2 & exit /b 1)
type "%D%negative.log"

echo === 4. viewer --ktx2 GPU decode (DX12 + VULKAN) ===
"%DX%" --screenshot "%D%ktx2-tier1-dx12.png" --frames 8 --no-hud --size 960x540 --ktx2 "%D%tier1-baked.ktx2" > "%D%viewer-dx12.log" 2>&1
if errorlevel 1 (type "%D%viewer-dx12.log" & echo [ERROR] DX12 viewer FAILED & exit /b 1)
"%VK%" --screenshot "%D%ktx2-tier1-vulkan.png" --frames 8 --no-hud --size 960x540 --ktx2 "%D%tier1-baked.ktx2" > "%D%viewer-vulkan.log" 2>&1
if errorlevel 1 (type "%D%viewer-vulkan.log" & echo [ERROR] VULKAN viewer FAILED & exit /b 1)

echo === 5. independent verify ===
rem "%D%" 结尾反斜杠+引号会被 python 当 \" 转义 → 追加点号防转义（同目录语义不变）
python "%D%verify.py" --root "%ROOT%" --dir "%D%." || exit /b 1

echo === BAKE-BC7-M0 ACCEPTANCE: ALL GREEN ===
exit /b 0
