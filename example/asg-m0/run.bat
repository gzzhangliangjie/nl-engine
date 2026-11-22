@echo off
setlocal
rem ==== ASG M-ASG0 successful cases (对标鸣潮轨一期：toon 三小项 + 阴影硬件 PCF) ====
rem --toon-ramp <file>  = raw N×RGBA8 ramp LUT（psMain t5 整数 Load，双后端逐位一致；
rem                       LUT 优先于 --toon-soft）。资产 tools/gen_ramp.py 生成。
rem --toon-tint r,g,b[,s] = 暗部偏色（b1.toonParams.yzw + toonP2.x；暗档权重 1-rampGray）。
rem --outline-color r,g,b = 描边色（outline 专用 16B volatile CB b1 槽，先写后绑）。
rem --shadow-hw        = 硬件比较 PCF（DX12 编译树；Vulkan R32F 不支持 dref 采样，
rem                       b2.params.w=0 自动回落手工 3×3——回落保形证据在 asg0shwhw VK 卡）。
rem usage: run.bat [all^|asg0ramp^|asg0legacy^|asg0tint^|asg0ocolor^|asg0shwhw^|asg0combo^|asg0selftest]
set "ROOT=%~dp0..\.."
set "OUT=%ROOT%\build\showcase\runs"
if not exist "%OUT%" mkdir "%OUT%"
set "DX=%ROOT%\build\DX12\viewer.exe"
set "VK=%ROOT%\build\VULKAN\viewer.exe"
set "RAMPD=%ROOT%\example\asg-m0\ramp-default.ramp"
set "RAMPL=%ROOT%\example\asg-m0\ramp-legacy.ramp"
call :check "%DX%" || exit /b 1
call :check "%VK%" || exit /b 1
call :check "%RAMPD%" || exit /b 1
call :check "%RAMPL%" || exit /b 1
set "CASE=%~1"
if "%CASE%"=="" set "CASE=all"
if /i "%CASE%"=="asg0ramp" goto asg0ramp
if /i "%CASE%"=="asg0legacy" goto asg0legacy
if /i "%CASE%"=="asg0tint" goto asg0tint
if /i "%CASE%"=="asg0ocolor" goto asg0ocolor
if /i "%CASE%"=="asg0shwhw" goto asg0shwhw
if /i "%CASE%"=="asg0combo" goto asg0combo
if /i "%CASE%"=="asg0selftest" goto asg0selftest
if /i "%CASE%"=="all" goto all
echo usage: run.bat [all^|asg0ramp^|asg0legacy^|asg0tint^|asg0ocolor^|asg0shwhw^|asg0combo^|asg0selftest]
exit /b 1

:all
call :asg0ramp || exit /b 1
call :asg0legacy || exit /b 1
call :asg0tint || exit /b 1
call :asg0ocolor || exit /b 1
call :asg0shwhw || exit /b 1
call :asg0combo || exit /b 1
call :asg0selftest || exit /b 1
exit /b 0

:asg0ramp
echo === asg0ramp：toon ramp LUT（艺术双档曲线 0.30/0.75→0.28/0.62/1.0） ===
"%DX%" --screenshot "%OUT%\asg-m0-asg0ramp-DX12.png" --frames 8 --no-hud --size 960x540 --yaw 12 --pitch 9 --dist 4.2 --cull back --shading toon --toon-ramp "%RAMPD%" || exit /b 1
"%VK%" --screenshot "%OUT%\asg-m0-asg0ramp-VULKAN.png" --frames 8 --no-hud --size 960x540 --yaw 12 --pitch 9 --dist 4.2 --cull back --shading toon --toon-ramp "%RAMPD%" || exit /b 1
echo expected: LUT 曲线的两档色阶（阈值 0.30/0.75），分布与旧三段不同属预期；
echo           整数 Load 无采样器状态 → 双后端逐位一致
exit /b 0

:asg0legacy
echo === asg0legacy：LUT 旧三段 8bit 量化复刻（与硬编码档等价性 A/B 证据） ===
"%DX%" --screenshot "%OUT%\asg-m0-asg0legacy-DX12.png" --frames 8 --no-hud --size 960x540 --yaw 12 --pitch 9 --dist 4.2 --cull back --shading toon --toon-ramp "%RAMPL%" || exit /b 1
"%VK%" --screenshot "%OUT%\asg-m0-asg0legacy-VULKAN.png" --frames 8 --no-hud --size 960x540 --yaw 12 --pitch 9 --dist 4.2 --cull back --shading toon --toon-ramp "%RAMPL%" || exit /b 1
echo expected: 与不传旗标的 toon 基线视觉等价（8bit 量化差小于等于 1/255 属预期）
exit /b 0

:asg0tint
echo === asg0tint：暗部偏色（冷色 0.55,0.62,0.85 强度 0.8，鸣潮同款） ===
"%DX%" --screenshot "%OUT%\asg-m0-asg0tint-DX12.png" --frames 8 --no-hud --size 960x540 --yaw 12 --pitch 9 --dist 4.2 --cull back --shading toon --toon-tint 0.55,0.62,0.85,0.8 || exit /b 1
"%VK%" --screenshot "%OUT%\asg-m0-asg0tint-VULKAN.png" --frames 8 --no-hud --size 960x540 --yaw 12 --pitch 9 --dist 4.2 --cull back --shading toon --toon-tint 0.55,0.62,0.85,0.8 || exit /b 1
echo expected: 暗档偏冷蓝、亮档恒等（暗部权重 1-rampGray）；硬高光块与 rim 不受偏色
exit /b 0

:asg0ocolor
echo === asg0ocolor：描边色（红 0.85,0.25,0.2 + 等屏宽壳） ===
"%DX%" --screenshot "%OUT%\asg-m0-asg0ocolor-DX12.png" --frames 8 --no-hud --size 960x540 --yaw 12 --pitch 9 --dist 4.2 --cull back --shading toon --outline-clip 0.02 --outline-color 0.85,0.25,0.2 || exit /b 1
"%VK%" --screenshot "%OUT%\asg-m0-asg0ocolor-VULKAN.png" --frames 8 --no-hud --size 960x540 --yaw 12 --pitch 9 --dist 4.2 --cull back --shading toon --outline-clip 0.02 --outline-color 0.85,0.25,0.2 || exit /b 1
echo expected: 轮廓一圈红色描边（旧版近黑）；宽度不随距离缩小（等屏宽）
exit /b 0

:asg0shwhw
echo === asg0shwhw：ECS 阴影硬件比较 PCF（DX12 缘变软 / VK 回落手工 3×3） ===
"%DX%" --screenshot "%OUT%\asg-m0-asg0shwhw-DX12.png" --frames 8 --no-hud --size 960x540 --yaw 12 --pitch 9 --shadow-hw --scene "%ROOT%\example\ecs-e1b\ecs-e1b-shadow.scene" || exit /b 1
"%VK%" --screenshot "%OUT%\asg-m0-asg0shwhw-VULKAN.png" --frames 8 --no-hud --size 960x540 --yaw 12 --pitch 9 --shadow-hw --scene "%ROOT%\example\ecs-e1b\ecs-e1b-shadow.scene" || exit /b 1
echo expected: DX12 阴影缘更连续柔和（双线性比较核）；VK 输出应与 ecs-e1b/shadow
echo           基线 bytes 一致（b2.params.w=0 回落保形证据）
exit /b 0

:asg0combo
echo === asg0combo：M-ASG0 全旗标组合（LUT + 冷色暗部 + 红描边） ===
"%DX%" --screenshot "%OUT%\asg-m0-asg0combo-DX12.png" --frames 8 --no-hud --size 960x540 --yaw 12 --pitch 9 --dist 4.2 --cull back --shading toon --toon-ramp "%RAMPD%" --toon-tint 0.55,0.62,0.85,0.8 --outline-clip 0.02 --outline-color 0.85,0.25,0.2 || exit /b 1
"%VK%" --screenshot "%OUT%\asg-m0-asg0combo-VULKAN.png" --frames 8 --no-hud --size 960x540 --yaw 12 --pitch 9 --dist 4.2 --cull back --shading toon --toon-ramp "%RAMPD%" --toon-tint 0.55,0.62,0.85,0.8 --outline-clip 0.02 --outline-color 0.85,0.25,0.2 || exit /b 1
echo expected: 三项同开的『对标鸣潮角色观感』组合帧
exit /b 0

:asg0selftest
echo === asg0selftest：selftest（产物 180/180，kStage=S8.3 不 bump） ===
"%DX%" --selftest | findstr "SELFTEST" || exit /b 1
"%VK%" --selftest | findstr "SELFTEST" || exit /b 1
echo expected: SELFTEST PASS（无新 shader 入口，kArtifacts 180 不变）
exit /b 0

:check
if not exist "%~1" (
  echo MISSING: %~1
  exit /b 1
)
exit /b 0
