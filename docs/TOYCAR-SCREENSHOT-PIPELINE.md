# ToyCar Babylon 对齐 · 官方分量截图流水线（2026-11-29 固化）

> 用户拍板：官方分量截图是 ToyCar 对齐的**前置基建**——没有它对拍全靠猜，走弯路。
> 本文档固化整条流程：一键脚本、权威枚举、对拍口径、已实锤的坑。

## 1. 一键截图（一发子弹）

脚本：`tools/align-ref/shot_all.py`（单进程完成「起 Edge→逐 dbg 加载→等满帧→截图→落盘」，进程不退出 Edge 不被沙箱回收）。

> **入库状态（2026-11-30）**：工具集正本已入 `tools/align-ref/`（shot/dump/compare + harness.html）；
> `.workbuddy/tmp/babylon_harness/` 只是本机临时副本。大文件资产不随仓库，先跑
> `python tools/align-ref/prepare_assets.py`（哈希见 `tools/align-ref/manifest.json`）。

```bash
# 前置：harness HTTP 服务（已跑则跳过）
cd tools/align-ref && python -m http.server 8747 --bind 127.0.0.1 &

# 截图（编辑 DBG_LIST 换批次）；19 个 dbg 全量约 70s
cd tools/align-ref && python shot_all.py
```

要点（每个都是踩过的坑，不许省）：
- **有头 Edge + CDP**：`--remote-debugging-port=9223 --user-data-dir=%TEMP%\cdp-shot-profile --enable-unsafe-swiftshader`。无头拿不到 WebGL 画布（黑图），CDP 无头被 Cloudflare 类盾卡、且 WebGL 依赖 swiftshader 白名单。
- **不先建空白页**（2026-11-29 用户拍板）：Edge 直接以首个 `harness.html?dbg=N` URL 启动；脚本内对该 URL 跳过重复导航。
- **截图前双闸**：`err` div 出现 `SCENE-READY` **且** `scene.getFrameId() >= 45`，再稳 1.5s。只等 SCENE-READY 会在加载中途截出半渲图（红条纹假象）。
- harness（`harness.html`）：`?dbg=N` 查询参数加载即切 debugMode；本地 `assets/babylon.js` + `assets/babylonjs.loaders.min.js`（npm UMD 9.38 **不含 glTFLoader**，必须 cdn 全量 bundle；`prepare_assets.py` 按 manifest 下载）；`preserveDrawingBuffer: true`（CDP 截画布必需）。
- 产物：`official-dbg{N}.png`（960×540）。

## 2. debugMode 权威枚举（pbrDebug.js 原文，2026-11-29 提取）

| dbg | 输出 | 备注 |
|-----|------|------|
| 0 | 正常渲染 | 完整直出对照 |
| 40 | subSurfaceOut.environmentRefraction | γ |
| 41 | reflectionOut.environmentRadiance（预滤波采样，未乘 BRDF） | γ |
| 42 | clearcoatOut.environmentClearCoatRadiance | γ |
| 50 | diffuseBase（**直射光**漫反射，场景无灯=黑） | γ |
| 51 | specularBase（直射镜面，无灯=黑） | γ |
| 52 | clearCoatBase | γ |
| 53 | sheenBase | γ |
| 54 | environmentIrradiance（**已乘 albedo 的 diffuse 终值**） | γ |
| 60 | surfaceAlbedo（贴图槽；ToyCar 漆=白贴图，绿色来自 factor） | γ |
| 61 | clearcoatOut.specularEnvironmentR0（remap 后 F0） | γ |
| 62 | metallic | 无γ |
| 63 | roughness | 无γ |
| 65 | NdotV | 无γ |
| 67 | clearcoatRoughness | 无γ |
| 71 | metallicF0 | 无γ |
| 73 | vAlbedoColor（factor） | γ |
| 82 | environmentBrdf（MS BRDF LUT 采样） | |
| 83 | 环境镜面反射率 | γ |

γ = 官方直出带 `DEBUGMODE_GAMMA`（pow 1/2.2）——**对拍时我方探针必须同样 gamma 编码**，否则线性值裸输出在屏上近黑（见 §4 坑 A）。

## 3. 对拍配对表（官方 dbg ↔ 我方 --shading）

> ⚠️ **我方列已过期（2026-11-30 复核）**：下表是 M-IBL2 期间的**历史临时探针**，11~14 号已随探针清理删除；当前 CLI 只有 0~10（`viewer/main.cpp:255-262`），诊断通道 7~10 = diag1~diag4，含义见 `model.slang:561-570` 与分发 `:1151-1159`。不要再照抄本表开新模式；新通道必须登记名字表并进用法文档。

| 官方 | 我方 | 语义 |
|------|------|------|
| dbg54 | `--shading 8`（d2=fDiff） | diffuse 终值（含 albedo） |
| dbg41×dbg83（乘积） | `--shading 9`（d3=fSpec） | 镜面 = pre×reflectance |
| dbg10(未截)/sheen | `--shading 10`（d4=fSheen） | sheen |
| dbg60×dbg73 | `--shading 11`（d5=baseColor） | albedo = 贴图×factor |
| dbg65 | `--shading 12`（法线） | NdotV/法线检查 |
| dbg73 | `--shading 13` | baseColorFactor 直出 |
| dbg60 | `--shading 14` | raw texel 直出 |

我方渲染命令（机位=ToyCar glTF 默认相机口径）：
```
viewer.exe --model ToyCar.glb --env assets/env/babylon_studio.hdr \
  --shading <m> --cam-direct "-0.04332856,0.0235993266,0.0760967,0.106,-0.0515,-0.173,23.49" \
  --size 960x540 --frames 6 --sun 0 --screenshot out.png
```

ToyCar 材质事实（glTF 原文，2026-11-29 解析）：漆面 metallic≈1+clearcoat 1.0（dbg61 R0=绿）；Fabric factor=(0.15)灰×红布贴图+KHR_texture_transform scale3+sheen；**Glass baseColorFactor=(0.3,0.8,0.3) 绿是官方语义**（不是误绑）；玻璃 roughness=0+transmission。

## 4. 已实锤的坑（2026-11-29）

- **坑 A：探针线性裸输出**。官方 debug 带 γ，我方不带 → 绒布 fDiff 0.036 线性红在屏上=纯黑，误判「diffuse 链清零」。修：探针 return 统一 `pow(x, 1/2.2)`（model.slang shadePbr 尾部 dm 块）。
- **坑 B：clearcoat conservation Fresnel 点积反向**。官方 `fresnelSchlickGGX(NdotV_cc, F0, F90)=F0+(F90-F0)·pow5(1-NdotV)`，此前误抄 `pow5(NdotV)` → 正对相机面 conservation≈0 → diffuse+specular 全黑、镜像明暗反相（黑白条纹、无立体感根因）。修：model.slang Babylon 分支 `saturate(1.0f - dot(ccN, v))`。
- **坑 C：TEMP 探针互相覆写**。d1/d2/d3 先收 raw texel/factor/sheenP、后被法线/fDiff/fSpec 覆写 → dm7/8 返回值名不副实（探针注释撒谎）。修：dm7/8 改直取表达式 `g_baseColorF.rgb` / `baseTex.rgb`。
- **坑 D：CDP Edge 进程回收**。沙箱回收派生子进程 → 必须单脚本进程内 Popen Edge 并等它跑完再退（一发子弹），或 msedge 本体作为后台任务。
- **坑 L：LUT UV 口径**（已核对无坑）：官方 `getBRDFLookup(NdotV, perceptualRoughness)`，`roughness=1-microSurface`=perceptualRoughness——我方 `float2(NdotV, perceptualRoughness)` 一致；t12 资产 RGBA32F 256² 上传正常。

## 5. 终色对比图（每轮对拍必发，2026-11-29 固化）

> 用户要求：**对比图必须随每轮数值一起发**，不许只报数字。生成逻辑固化在脚本，禁止每次临时拼命令。

脚本：`tools/align-ref/make_compare_img.py`（比值口径直接 import `compare.py` 的 `REGIONS` + `region_masked`，禁止另起一套采样口径）。

```bash
cd tools/align-ref
python make_compare_img.py <ours.png> [official.png] [tag]
# 例：python make_compare_img.py E:/UE_STUDY_2026/nl-engine/build/DX12/toycar-r26-envrefr.png official-dbg0.png r26
```

两张产物（落 harness 目录）：

| 文件 | 内容 | 用途 |
|------|------|------|
| `car-cmp-<tag>-official.png` | 左官方 dbg0 / 右我方终色，960×540 并排 + 七区框 + 每区 lum ratio | 全局态判读；**终色是唯一可靠判据** |
| `car-cmp-windshield-<tag>.png` | 风挡三图：官方 / r22（场景副本采样）/ 本轮 | 风挡折射链专项；r22 基线缺失则不生成 |

口径要点（都是踩过的）：
- 官方 dbg0 原图 1467×824，**必须 resize 到我方 960×540** 再画框，否则框位错位。
- 区域框与比值来自 `compare.py` 的七个固定归一化区（`fabric-left / fabric-br / roof-paint / hood-flame / door-paint / windshield / grille-white`），区域均值走 `probe-normal.png` 车体掩码（亮度>0.35），避免双方不同背景污染。
- 比值 = 我方区域均值亮度 / 官方区域均值亮度。**>1 偏亮、<1 偏暗**；框色：偏离>15% 红、7~15% 绿、<7% 蓝。
- **只认终色**。分量探针 d1~d6 在 shadePbr 内被反复覆写，且 `--shading` 与 diagMode 有偏移，探针值口径混乱，已作废（见 2026-11-29 日志 21:43 条），不得拿它当裁决依据。
- 每轮落码→构建→渲染→`python compare.py` 报数→`make_compare_img.py` 出图→两张图一起 present，缺一不算完成。

**2026-11-30 终态（覆盖 r26/r29 旧基线）**：折射源 = **场景色副本 t10 薄壁同位置采样**（env cube 版因视觉不透明被用户否决，`fc5abfef` 已回滚）；副本内容为 gamma 值，shader 采样后 `srgbToLinear` 解码（`01f6b610`）。四窗比值 0.92~1.06，全图 |diff| 3.61；旧七区数字（风挡 0.85 等）与「改 env cube」结论作废，勿再引用。
