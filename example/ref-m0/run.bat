@echo off
setlocal
rem ==== M-REF0 qualitative reference cases (Khronos glTF suite) ======
rem External baseline = official Khronos sample-viewer screenshots.
rem Qualitative comparison only: no byte diff (regression qual tier).
rem usage: run.bat [all^alphablendmodetest|anisotropybarnlamp|attenuationtest|clearcoatcarpaint|glamvelvetsofa|iridescencesuzanne|metalroughspheres|multiuvtest|normaltangentmirrortest|normaltangenttest|speculartest|toycar|transmissionroughnesstest]
rem
rem !! 警告（2026-12-13）：transmissionroughnesstest / attenuationtest 等多数用例
rem !! 是机械生成的 qual 骨架（无 --env / --cam-direct / 尺寸未对齐官方图），
rem !! 只做"能渲不崩"冒烟。与官方做逐像素对比必须用：
rem !!   docs/REF-M0-COMPARE-CMDS.md（对齐命令文档）或 example/ref-m0/cmp.bat
rem !! 教训：拿骨架渲对比图，差异全是机位/环境配置差，不是引擎差。
set "ROOT=%~dp0..\.."
set "OUT=%ROOT%\build\showcase\runs"
if not exist "%OUT%" mkdir "%OUT%"
set "DX=%ROOT%\build\dx12\viewer.exe"
set "VK=%ROOT%\build\vulkan\viewer.exe"
call :check "%DX%" || exit /b 1
call :check "%VK%" || exit /b 1
set "CASE=%~1"
if "%CASE%"=="" set "CASE=all"
if /i "%CASE%"=="alphablendmodetest" goto alphablendmodetest
if /i "%CASE%"=="anisotropybarnlamp" goto anisotropybarnlamp
if /i "%CASE%"=="attenuationtest" goto attenuationtest
if /i "%CASE%"=="clearcoatcarpaint" goto clearcoatcarpaint
if /i "%CASE%"=="glamvelvetsofa" goto glamvelvetsofa
if /i "%CASE%"=="iridescencesuzanne" goto iridescencesuzanne
if /i "%CASE%"=="metalroughspheres" goto metalroughspheres
if /i "%CASE%"=="multiuvtest" goto multiuvtest
if /i "%CASE%"=="normaltangentmirrortest" goto normaltangentmirrortest
if /i "%CASE%"=="normaltangenttest" goto normaltangenttest
if /i "%CASE%"=="speculartest" goto speculartest
if /i "%CASE%"=="toycar" goto toycar
if /i "%CASE%"=="transmissionroughnesstest" goto transmissionroughnesstest
if /i "%CASE%"=="all" goto all
echo usage: run.bat [all^alphablendmodetest|anisotropybarnlamp|attenuationtest|clearcoatcarpaint|glamvelvetsofa|iridescencesuzanne|metalroughspheres|multiuvtest|normaltangentmirrortest|normaltangenttest|speculartest|toycar|transmissionroughnesstest]
exit /b 1

:all
call :alphablendmodetest || exit /b 1
call :anisotropybarnlamp || exit /b 1
call :attenuationtest || exit /b 1
call :clearcoatcarpaint || exit /b 1
call :glamvelvetsofa || exit /b 1
call :iridescencesuzanne || exit /b 1
call :metalroughspheres || exit /b 1
call :multiuvtest || exit /b 1
call :normaltangentmirrortest || exit /b 1
call :normaltangenttest || exit /b 1
call :speculartest || exit /b 1
call :toycar || exit /b 1
call :transmissionroughnesstest || exit /b 1
exit /b 0

:alphablendmodetest
echo === M-REF0 AlphaBlendModeTest (external ref: screenshot.png) ===
"%DX%" --screenshot %OUT%\ref-m0-alphablendmodetest-DX12.png --frames 8 --no-hud --size 960x540 --yaw 0 --pitch 12 --dist 6.0 --cull back --model AlphaBlendModeTest.glb || exit /b 1
"%VK%" --screenshot %OUT%\ref-m0-alphablendmodetest-VULKAN.png --frames 8 --no-hud --size 960x540 --yaw 0 --pitch 12 --dist 6.0 --cull back --model AlphaBlendModeTest.glb || exit /b 1
exit /b 0

:anisotropybarnlamp
echo === M-REF0 AnisotropyBarnLamp (external ref: screenshot_Large.jpg) ===
"%DX%" --screenshot %OUT%\ref-m0-anisotropybarnlamp-DX12.png --frames 8 --no-hud --size 1055x1202 --cull back --shading pbr --tonemap aces --env-rot 90 --sun 0 --cam-direct -0.009214535,-0.057677381,0.697997275,-0.009214535,-0.057677381,0.113268159,45 --env %ROOT%/assets/env/neutral_lowres.hdr --model AnisotropyBarnLamp.glb || exit /b 1
"%VK%" --screenshot %OUT%\ref-m0-anisotropybarnlamp-VULKAN.png --frames 8 --no-hud --size 1055x1202 --cull back --shading pbr --tonemap aces --env-rot 90 --sun 0 --cam-direct -0.009214535,-0.057677381,0.697997275,-0.009214535,-0.057677381,0.113268159,45 --env %ROOT%/assets/env/neutral_lowres.hdr --model AnisotropyBarnLamp.glb || exit /b 1
exit /b 0

:attenuationtest
echo === M-REF0 AttenuationTest (external ref: screenshot.png) ===
"%DX%" --screenshot %OUT%\ref-m0-attenuationtest-DX12.png --frames 8 --no-hud --size 1212x1158 --cull back --shading pbr --tonemap aces --env-rot 90 --sun 0 --cam-direct 0,0,34.780365,0,0,-2.000002,45 --env %ROOT%/assets/env/neutral_lowres.hdr --model AttenuationTest.glb || exit /b 1
"%VK%" --screenshot %OUT%\ref-m0-attenuationtest-VULKAN.png --frames 8 --no-hud --size 1212x1158 --cull back --shading pbr --tonemap aces --env-rot 90 --sun 0 --cam-direct 0,0,34.780365,0,0,-2.000002,45 --env %ROOT%/assets/env/neutral_lowres.hdr --model AttenuationTest.glb || exit /b 1
exit /b 0

:clearcoatcarpaint
echo === M-REF0 ClearCoatCarPaint (external ref: screenshot.png) ===
"%DX%" --screenshot %OUT%\ref-m0-clearcoatcarpaint-DX12.png --frames 8 --no-hud --size 960x540 --yaw 12 --pitch 9 --cull back --model ClearCoatCarPaint.glb || exit /b 1
"%VK%" --screenshot %OUT%\ref-m0-clearcoatcarpaint-VULKAN.png --frames 8 --no-hud --size 960x540 --yaw 12 --pitch 9 --cull back --model ClearCoatCarPaint.glb || exit /b 1
exit /b 0

:glamvelvetsofa
echo === M-REF0 GlamVelvetSofa (external ref: screenshot.png) ===
"%DX%" --screenshot %OUT%\ref-m0-glamvelvetsofa-DX12.png --frames 8 --no-hud --size 960x540 --yaw 12 --pitch 9 --cull back --model GlamVelvetSofa.glb || exit /b 1
"%VK%" --screenshot %OUT%\ref-m0-glamvelvetsofa-VULKAN.png --frames 8 --no-hud --size 960x540 --yaw 12 --pitch 9 --cull back --model GlamVelvetSofa.glb || exit /b 1
exit /b 0

:iridescencesuzanne
echo === M-REF0 IridescenceSuzanne (external ref: screenshot.png) ===
"%DX%" --screenshot %OUT%\ref-m0-iridescencesuzanne-DX12.png --frames 8 --no-hud --size 960x540 --cull back --shading pbr --tonemap none --yaw 0 --pitch 0 --dist 5.4 --env %ROOT%/assets/env/neutral.hdr --model IridescenceSuzanne.glb || exit /b 1
"%VK%" --screenshot %OUT%\ref-m0-iridescencesuzanne-VULKAN.png --frames 8 --no-hud --size 960x540 --cull back --shading pbr --tonemap none --yaw 0 --pitch 0 --dist 5.4 --env %ROOT%/assets/env/neutral.hdr --model IridescenceSuzanne.glb || exit /b 1
exit /b 0

:metalroughspheres
echo === M-REF0 MetalRoughSpheres (external ref: screenshot.png) ===
"%DX%" --screenshot %OUT%\ref-m0-metalroughspheres-DX12.png --frames 8 --no-hud --size 960x540 --yaw 12 --pitch 22 --dist 16.0 --cull back --model MetalRoughSpheres.glb || exit /b 1
"%VK%" --screenshot %OUT%\ref-m0-metalroughspheres-VULKAN.png --frames 8 --no-hud --size 960x540 --yaw 12 --pitch 22 --dist 16.0 --cull back --model MetalRoughSpheres.glb || exit /b 1
exit /b 0

:multiuvtest
echo === M-REF0 MultiUVTest (external ref: screenshot.png) ===
"%DX%" --screenshot %OUT%\ref-m0-multiuvtest-DX12.png --frames 8 --no-hud --size 960x540 --yaw 0 --pitch 2 --dist 6.0 --cull back --model MultiUVTest.glb || exit /b 1
"%VK%" --screenshot %OUT%\ref-m0-multiuvtest-VULKAN.png --frames 8 --no-hud --size 960x540 --yaw 0 --pitch 2 --dist 6.0 --cull back --model MultiUVTest.glb || exit /b 1
exit /b 0

:normaltangentmirrortest
echo === M-REF0 NormalTangentMirrorTest (external ref: screenshot.png) ===
"%DX%" --screenshot %OUT%\ref-m0-normaltangentmirrortest-DX12.png --frames 8 --no-hud --size 960x540 --yaw 12 --pitch 10 --dist 3.5 --cull back --model NormalTangentMirrorTest.glb || exit /b 1
"%VK%" --screenshot %OUT%\ref-m0-normaltangentmirrortest-VULKAN.png --frames 8 --no-hud --size 960x540 --yaw 12 --pitch 10 --dist 3.5 --cull back --model NormalTangentMirrorTest.glb || exit /b 1
exit /b 0

:normaltangenttest
echo === M-REF0 NormalTangentTest (external ref: screenshot.png) ===
"%DX%" --screenshot %OUT%\ref-m0-normaltangenttest-DX12.png --frames 8 --no-hud --size 960x540 --yaw 12 --pitch 10 --dist 3.5 --cull back --model NormalTangentTest.glb || exit /b 1
"%VK%" --screenshot %OUT%\ref-m0-normaltangenttest-VULKAN.png --frames 8 --no-hud --size 960x540 --yaw 12 --pitch 10 --dist 3.5 --cull back --model NormalTangentTest.glb || exit /b 1
exit /b 0

:speculartest
echo === M-REF0 SpecularTest (external ref: screenshot.png) ===
"%DX%" --screenshot %OUT%\ref-m0-speculartest-DX12.png --frames 8 --no-hud --size 960x540 --cull back --model SpecularTest.glb --env %ROOT%/assets/env/artist_workshop_2k.hdr --shading pbr --tonemap none --env-rot 90 --sun 0 --cam-official || exit /b 1
"%VK%" --screenshot %OUT%\ref-m0-speculartest-VULKAN.png --frames 8 --no-hud --size 960x540 --cull back --model SpecularTest.glb --env %ROOT%/assets/env/artist_workshop_2k.hdr --shading pbr --tonemap none --env-rot 90 --sun 0 --cam-official || exit /b 1
exit /b 0

:toycar
echo === M-REF0 ToyCar (external ref: screenshot.png) ===
"%DX%" --screenshot %OUT%\ref-m0-toycar-DX12.png --frames 8 --no-hud --size 960x540 --yaw 28 --pitch 12 --cull back --model ToyCar.glb || exit /b 1
"%VK%" --screenshot %OUT%\ref-m0-toycar-VULKAN.png --frames 8 --no-hud --size 960x540 --yaw 28 --pitch 12 --cull back --model ToyCar.glb || exit /b 1
exit /b 0

:transmissionroughnesstest
echo === M-REF0 TransmissionRoughnessTest (external ref: screenshot.png) ===
"%DX%" --screenshot %OUT%\ref-m0-transmissionroughnesstest-DX12.png --frames 8 --no-hud --size 1673x831 --cull back --shading pbr --tonemap aces --env-rot 90 --sun 0 --cam-direct 0,0,2.815319536,0,0,0.099999845,45 --env %ROOT%/assets/env/neutral_lowres.hdr --model TransmissionRoughnessTest.glb || exit /b 1
"%VK%" --screenshot %OUT%\ref-m0-transmissionroughnesstest-VULKAN.png --frames 8 --no-hud --size 1673x831 --cull back --shading pbr --tonemap aces --env-rot 90 --sun 0 --cam-direct 0,0,2.815319536,0,0,0.099999845,45 --env %ROOT%/assets/env/neutral_lowres.hdr --model TransmissionRoughnessTest.glb || exit /b 1
exit /b 0

:check
if exist "%~1" exit /b 0
echo [ERROR] viewer.exe missing: %~1
echo Build current tree first: scripts\build-m0.2.bat DX12 / VULKAN
exit /b 1
