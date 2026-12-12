# M-REF0 对齐渲染命令（逐用例 · 忠实抄录 · 2026-12-13 收录）

> **规则：凡与官方参考图做对比（逐像素 RMS / 分带 / 三方图），必须用本文档的
> 对齐命令原样渲染。`run.bat` 里的同名用例是 M-REF0 时期机械生成的 qual 骨架
> （多数没配 --env / --cam-direct / 尺寸也不对齐），只用于"能渲、不崩"的定性
> 冒烟，拿它渲对比图 = 配置错误，渲出来的差异是机位/环境差异，不是引擎差异。
> （2026-12-13 事故：透射场景用 run.bat 骨架渲出深蓝背景，误判为新 bug。）**

## 通用口径

- `--frames 8 --no-hud --cull back`：定帧无 HUD，背面剔除
- `--shading pbr --tonemap aces`：PBR 路径，ACES Hill 拟合（官方活状态同款）
- `--env-rot 90`：环境绕 Y 旋转 90°（与官方 viewer 的初始朝向对齐）
- `--sun 0`：关直射光（官方对比口径无 sun）
- `--size`：**必须等于官方参考图的实际像素尺寸**（1:1 逐像素可比，不许裁缩）
- `--env assets/env/neutral_lowres.hdr`：官方缺省环境的对齐替身
- `--cam-direct eye,target,fovY`：与官方 viewer 相机逐分量对齐（eye 3 + target 3 + fovY）

## 逐用例对齐命令

### AnisotropyBarnLamp（官方：`example/ref-m0/anisotropybarnlamp-official.png`，1055×1202）

```
build/DX12/viewer.exe --screenshot <out>.png --frames 8 --no-hud --size 1055x1202 \
  --cull back --shading pbr --tonemap aces --env-rot 90 --sun 0 \
  --cam-direct -0.009214535,-0.057677381,0.697997275,-0.009214535,-0.057677381,0.113268159,45 \
  --env assets/env/neutral_lowres.hdr --model AnisotropyBarnLamp.glb
```

### TransmissionRoughnessTest（官方：`example/ref-m0/transmissionroughnesstest-official.png`，1673×831）

```
build/DX12/viewer.exe --screenshot <out>.png --frames 8 --no-hud --size 1673x831 \
  --cull back --shading pbr --tonemap aces --env-rot 90 --sun 0 \
  --cam-direct 0,0,2.815319536,0,0,0.099999845,45 \
  --env assets/env/neutral_lowres.hdr --model TransmissionRoughnessTest.glb
```

### AttenuationTest（官方：`example/ref-m0/attenuationtest-official.png`，1212×1158）

```
build/DX12/viewer.exe --screenshot <out>.png --frames 8 --no-hud --size 1212x1158 \
  --cull back --shading pbr --tonemap aces --env-rot 90 --sun 0 \
  --cam-direct 0,0,34.780365,0,0,-2.000002,45 \
  --env assets/env/neutral_lowres.hdr --model AttenuationTest.glb
```

### IridescenceSuzanne（官方：`example/ref-m0/iridescencesuzanne-official.png`，960×540）

```
build/DX12/viewer.exe --screenshot <out>.png --frames 8 --no-hud --size 960x540 \
  --cull back --shading pbr --tonemap none --yaw 0 --pitch 0 --dist 5.4 \
  --env assets/env/neutral.hdr --model IridescenceSuzanne.glb
```

### SpecularTest（官方：`example/ref-m0/speculartest-official.png`，960×540）

```
build/DX12/viewer.exe --screenshot <out>.png --frames 8 --no-hud --size 960x540 \
  --cull back --model SpecularTest.glb \
  --env assets/env/artist_workshop_2k.hdr --shading pbr --tonemap none \
  --env-rot 90 --sun 0 --cam-official
```

（IridescenceSuzanne / SpecularTest 两例的对齐参数本就在 run.bat 内；其余用例
必须走本文档或 `cmp.bat`，不许直接抄 run.bat。）

## Vulkan 后端

同一命令，把 exe 换成 `build/vulkan/viewer.exe`。注意：shader/C++ 改动后
VK 侧必须全清重编（`scripts/_rf5_vk_build.bat` 前先 clean）——增量重链会踩
stale obj ODR 混编（2026-12-12/13 两案，DX12/VK 各中一次），症状 = envBg PSO
创建附近段错误 + device error。

## 对齐命令的来历（防再发明）

三个 cam-direct/尺寸参数均来自 2026-12-11~12 会话中与官方参考图逐像素
对齐时的实测值：`--size` 直接取官方 PNG 尺寸；`--cam-direct` 由官方 viewer
相机逐分量抄录后微调对齐。**不要凭"看起来差不多"的 yaw/pitch/dist 重推**
——差 1% 的 eye 高度就会让背景分带 bias 出几个点，是排查噪音的固定来源。
