@echo off
setlocal
rem ==== M-REF0 对齐对比渲染（参数源自 docs/REF-M0-COMPARE-CMDS.md，勿改）===
rem 用途：与官方参考图逐像素对比。run.bat 的 env-less 骨架配置禁止用于对比。
rem usage: cmp.bat [barnlamp|transmission|attenuation|all]
set "ROOT=%~dp0..\.."
set "OUT=%ROOT%\example\ref-m0\bg-chain-sweep"
if not exist "%OUT%" mkdir "%OUT%"
set "DX=%ROOT%\build\DX12\viewer.exe"
set "VK=%ROOT%\build\vulkan\viewer.exe"
set "HDR=%ROOT%\assets\env\neutral_lowres.hdr"
set "COMMON=--frames 8 --no-hud --cull back --shading pbr --tonemap aces --env-rot 90 --sun 0"
set "CASE=%~1"
if "%CASE%"=="" set "CASE=all"
if /i "%CASE%"=="barnlamp" goto barnlamp
if /i "%CASE%"=="transmission" goto transmission
if /i "%CASE%"=="attenuation" goto attenuation
if /i "%CASE%"=="all" goto all
echo usage: cmp.bat [barnlamp^|transmission^|attenuation^|all]
exit /b 1

:all
call :barnlamp || exit /b 1
call :transmission || exit /b 1
call :attenuation || exit /b 1
exit /b 0

:barnlamp
echo === cmp AnisotropyBarnLamp 1055x1202 (ref: anisotropybarnlamp-official.png) ===
"%DX%" --screenshot "%OUT%\cmp-barnlamp-DX12.png" %COMMON% --size 1055x1202 --cam-direct -0.009214535,-0.057677381,0.697997275,-0.009214535,-0.057677381,0.113268159,45 --env "%HDR%" --model AnisotropyBarnLamp.glb || exit /b 1
"%VK%" --screenshot "%OUT%\cmp-barnlamp-VK.png" %COMMON% --size 1055x1202 --cam-direct -0.009214535,-0.057677381,0.697997275,-0.009214535,-0.057677381,0.113268159,45 --env "%HDR%" --model AnisotropyBarnLamp.glb || exit /b 1
exit /b 0

:transmission
echo === cmp TransmissionRoughnessTest 1673x831 (ref: transmissionroughnesstest-official.png) ===
"%DX%" --screenshot "%OUT%\cmp-transmission-DX12.png" %COMMON% --size 1673x831 --cam-direct 0,0,2.815319536,0,0,0.099999845,45 --env "%HDR%" --model TransmissionRoughnessTest.glb || exit /b 1
"%VK%" --screenshot "%OUT%\cmp-transmission-VK.png" %COMMON% --size 1673x831 --cam-direct 0,0,2.815319536,0,0,0.099999845,45 --env "%HDR%" --model TransmissionRoughnessTest.glb || exit /b 1
exit /b 0

:attenuation
echo === cmp AttenuationTest 1212x1158 (ref: attenuationtest-official.png) ===
"%DX%" --screenshot "%OUT%\cmp-attenuation-DX12.png" %COMMON% --size 1212x1158 --cam-direct 0,0,34.780365,0,0,-2.000002,45 --env "%HDR%" --model AttenuationTest.glb || exit /b 1
"%VK%" --screenshot "%OUT%\cmp-attenuation-VK.png" %COMMON% --size 1212x1158 --cam-direct 0,0,34.780365,0,0,-2.000002,45 --env "%HDR%" --model AttenuationTest.glb || exit /b 1
exit /b 0
