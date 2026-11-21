@echo off
setlocal
rem ==== toon successful cases (穿插项：卡通着色 ramp + 描边) ==================
rem shading mode 6 = toon（三段阶梯漫反射 0.35/0.70/1.0 + Blinn-Phong 二值高光
rem + rim，阈值写死 shader 常数；b1 LightConstants 与 pbr 共享）。
rem --outline <w> = 背面外扩描边壳（世界空间等宽，CullMode::Front，先画写深度）。
rem --outline-clip <w> = 等屏宽描边（g_options.w 符号位编码，NDC 偏移恒定）。
rem --toon-soft <e> = 色阶软过渡半宽（b1.toonParams.x，0 = 硬阶梯保形）。
rem usage: run.bat [all^|toon^|outline^|toonsoft^|outlineclip^|hud^|textured^|selftest]
set "ROOT=%~dp0..\.."
set "OUT=%ROOT%\build\showcase\runs"
if not exist "%OUT%" mkdir "%OUT%"
set "DX=%ROOT%\build\DX12\viewer.exe"
set "VK=%ROOT%\build\VULKAN\viewer.exe"
call :check "%DX%" || exit /b 1
call :check "%VK%" || exit /b 1
set "CASE=%~1"
if "%CASE%"=="" set "CASE=all"
if /i "%CASE%"=="toon" goto toon
if /i "%CASE%"=="outline" goto outline
if /i "%CASE%"=="toonsoft" goto toonsoft
if /i "%CASE%"=="outlineclip" goto outlineclip
if /i "%CASE%"=="hud" goto hud
if /i "%CASE%"=="textured" goto textured
if /i "%CASE%"=="selftest" goto selftest
if /i "%CASE%"=="all" goto all
echo usage: run.bat [all^|toon^|outline^|toonsoft^|outlineclip^|hud^|textured^|selftest]
exit /b 1

:all
call :toon || exit /b 1
call :outline || exit /b 1
call :toonsoft || exit /b 1
call :outlineclip || exit /b 1
call :hud || exit /b 1
call :textured || exit /b 1
call :selftest || exit /b 1
exit /b 0

:toon
echo === toon Suzanne：三段阶梯漫反射 + 硬高光 + rim ===
"%DX%" --screenshot "%OUT%\toon-toon-DX12.png" --frames 8 --no-hud --size 960x540 --yaw 12 --pitch 9 --dist 4.2 --cull back --shading toon || exit /b 1
"%VK%" --screenshot "%OUT%\toon-toon-VULKAN.png" --frames 8 --no-hud --size 960x540 --yaw 12 --pitch 9 --dist 4.2 --cull back --shading toon || exit /b 1
echo expected: 明暗三档色阶边界清晰（0.5/0.85 阈值），无连续渐变；各后端 vs
echo           基线 bytes 档，双后端间 1px/Δ1 属 near 档 GPU 取整噪声（pbr 同档）
exit /b 0

:outline
echo === toon 描边对照：--outline 0.02（背面外扩壳，近黑轮廓线） ===
"%DX%" --screenshot "%OUT%\toon-outline-DX12.png" --frames 8 --no-hud --size 960x540 --yaw 12 --pitch 9 --dist 4.2 --cull back --shading toon --outline 0.02 || exit /b 1
"%VK%" --screenshot "%OUT%\toon-outline-VULKAN.png" --frames 8 --no-hud --size 960x540 --yaw 12 --pitch 9 --dist 4.2 --cull back --shading toon --outline 0.02 || exit /b 1
echo expected: 轮廓一圈近黑描边，宽度随距离缩小（等世界宽预期）；内侧无
echo           描边残留（outline 先画写深度、正常面后画盖掉的顺序契约）
exit /b 0

:toonsoft
echo === toon 软过渡：--toon-soft 0.12（阈值两侧 smoothstep 半宽混合） ===
"%DX%" --screenshot "%OUT%\toon-toonsoft-DX12.png" --frames 8 --no-hud --size 960x540 --yaw 12 --pitch 9 --dist 4.2 --cull back --shading toon --toon-soft 0.12 || exit /b 1
"%VK%" --screenshot "%OUT%\toon-toonsoft-VULKAN.png" --frames 8 --no-hud --size 960x540 --yaw 12 --pitch 9 --dist 4.2 --cull back --shading toon --toon-soft 0.12 || exit /b 1
echo expected: 三档色阶仍在但边界变柔（0.12 半宽渐变带）；不传 --toon-soft
echo           时走硬阶梯分支逐字节保形
exit /b 0

:outlineclip
echo === toon 等屏宽描边：--outline-clip 0.02（NDC 偏移恒定，与视距无关） ===
"%DX%" --screenshot "%OUT%\toon-outlineclip-DX12.png" --frames 8 --no-hud --size 960x540 --yaw 12 --pitch 9 --dist 4.2 --cull back --shading toon --outline-clip 0.02 || exit /b 1
"%VK%" --screenshot "%OUT%\toon-outlineclip-VULKAN.png" --frames 8 --no-hud --size 960x540 --yaw 12 --pitch 9 --dist 4.2 --cull back --shading toon --outline-clip 0.02 || exit /b 1
echo expected: 轮廓一圈近黑描边，与 --outline 同机位下宽度可比（960 宽下
echo           NDC 0.02 ≈ 9.6px）；远近距离恒定（等屏宽语义）
exit /b 0

:hud
echo === toon HUD：shading combo 显示 toon（面板不裁底） ===
"%DX%" --screenshot "%OUT%\toon-hud-DX12.png" --frames 8 --hud --size 960x540 --yaw 12 --pitch 9 --dist 4.2 --cull back --shading toon || exit /b 1
"%VK%" --screenshot "%OUT%\toon-hud-VULKAN.png" --frames 8 --hud --size 960x540 --yaw 12 --pitch 9 --dist 4.2 --cull back --shading toon || exit /b 1
echo expected: HUD combo "toon"，面板底部（reset camera + 帮助行）完整可见；
echo           combo 加项不占新行，既有 HUD 基线一像素不动
exit /b 0

:textured
echo === 不变量：--shading textured 基线逐字节不变（mode 0 路径零改动） ===
"%DX%" --screenshot "%OUT%\toon-textured-DX12.png" --frames 8 --no-hud --yaw 12 --pitch 9 --dist 4.2 --cull back || exit /b 1
"%VK%" --screenshot "%OUT%\toon-textured-VULKAN.png" --frames 8 --no-hud --yaw 12 --pitch 9 --dist 4.2 --cull back || exit /b 1
echo expected: MD5 7e528087d19722d8f9ef4de35e36d382 on BOTH backends
echo           (= example/m0.4/suzanne-*.png，pbr-direct 同款不变量)
exit /b 0

:selftest
echo === toon selftest（产物 180/180；阶段校验跟随当前 kStage=S8.3） ===
"%DX%" --selftest || exit /b 1
"%VK%" --selftest || exit /b 1
exit /b 0

:check
if exist "%~1" exit /b 0
echo [ERROR] viewer.exe missing: %~1
echo Build current tree first: scripts\wt.bat build DX12 / VULKAN
exit /b 1
