# ToyCar 对齐（参考实现 Babylon.js 9.38）· 官方分量截图流水线（2026-11-29 固化）

> 用户拍板：官方分量截图是 ToyCar 对齐的**前置基建**——没有它对拍全靠猜，走弯路。
> 本文档固化整条流程：一键脚本、权威枚举、对拍口径、已实锤的坑。

## 1. 一键截图（一发子弹）

脚本：`tools/align-ref/shot_all.py`（单进程完成「起 Edge→逐 dbg 加载→等满帧→截图→落盘」，进程不退出 Edge 不被沙箱回收）。

> **入库状态（2026-11-30）**：工具集正本已入 `tools/align-ref/`（shot/dump/compare + harness.html）；
> 工作目录 = `tools/align-ref/`（原 `.workbuddy/tmp/babylon_harness/` 已于 2026-12-11 清空）。大文件资产不随仓库，先跑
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

γ = 官方直出带 `DEBUGMODE_GAMMA`（pow 1/2.2）——我方 diag 直出**线性**；对拍时先同域换算（我方 ^2.2，或官方 ^2.2 归一到线性），否则读数差一个 gamma（见 §4 坑 A）。

### 2b 参考缺省（`GltfSVApp.js.orig` 原文，2026-11-30 复核，C10 登记）

| 项 | 参考缺省 | 出处 |
|---|---|---|
| `toneMap` | `LINEAR`（= 仅 exposure + gamma，**无 ACES**；对应我方 `--tonemap none`） | `:2625` + `tonemapping.glsl` 无 define |
| `exposure` / `iblIntensity` | 1.0 / 1.0 | `:2613`、`:2619` |
| `useIBL` / `usePunctual` | true / true（后者仅资产自带 KHR_lights_punctual） | `:2615-2617` |
| `renderEnvironmentMap` / `blurEnvironmentMap` | **true / true**（显示模糊后的环境图） | `:2620-2623` |
| `environmentRotation` | 90.0 | `:2636` |
| `useDirectionalLightsWithDisabledIBL` | false（只在资产无灯 **且** IBL 关闭时才生成主光） | `:2637-2638` |
| `clearColor` | `[58, 64, 74, 255]` | `:2611` |

## 3. 对拍配对表（官方 dbg ↔ 我方 --shading）

> **2026-11-30 复核后的现行通道**：CLI 只有 0~10（`viewer/main.cpp:255-262`）；7/8/9 = diag1~diag3，10 = diag4（GGX atlas LOD 扫描）。其中 **8/9（d2/d3）已停用**：`shadePbr` 里无赋值，选中输出黑，仅保留号位。11~14 是历史临时探针，当前不存在。

| 官方 dbg | 我方通道 | 现状 |
|---|---|---|
| **dbg0（终色）** | **`--shading pbr`** | **唯一真实着色路径（C3 起 legacy 合成已删除）；主图必须与分量图同批拍** |
| dbg54 / dbg41 / dbg83 | `--shading 7`（diag1/d1） | d1=(baseColor.r, irr.r, pre.r)，官方 IBL 合成块（唯一路径）赋值 |
| — | `--shading 8` / `9` | **已停用**（d2/d3 无赋值，输出黑） |
| — | `--shading 10`（diag4） | GGX atlas LOD 扫描（uv.x→lod 0..5） |

> 历史配对（dbg54→d2、dbg41×dbg83→d3、dbg60×dbg73→d5 等）已随探针清理失效，不再保留。

我方渲染命令（2026-11-30 定案口径：官方原机位 Camera001 + env-rot 180 + 三旗标）：
```
viewer.exe --model ToyCar.glb --env assets/env/babylon_studio.hdr \
  --shading pbr --no-env-bg --tonemap none --sun 0 --env-rot 180 \
  --clear-color 0,0,0,1 \
  --cam-direct "-0.0169006381,0.0253599286,0.0302319955,0.01712,-0.0266,-0.0202,51.57" \
  --size 960x540 --frames 8 --no-hud --screenshot out.png
```
**主图命令 = 缺省命令 + 显式对齐旗标**，不许手敲漏旗标（2026-11-29 r41/r43/r45 三次假结论即漏 `--shading pbr`）；跑完必须 grep 日志 `shading: pbr` 再读数。注册回归卡见 `cases.json` 的 `ibl-done` 版本卡（G0）。

ToyCar 材质事实（glTF 原文，2026-11-29 解析）：漆面 metallic≈1+clearcoat 1.0（dbg61 R0=绿）；Fabric factor=(0.15)灰×红布贴图+KHR_texture_transform scale3+sheen；**Glass baseColorFactor=(0.3,0.8,0.3) 绿是官方语义**（不是误绑）；玻璃 roughness=0+transmission。

## 4. 已实锤的坑（2026-11-29）

- **坑 A：探针线性裸输出**。官方 debug 带 γ，我方 diag 直出**线性**（`model.slang:1129-1131` 未编码）→ 线性 0.036 的绒布红在屏上近黑，曾误判「diffuse 链清零」。正确做法是**先证域再换算**：我方值 ^2.2 或官方值 ^2.2 归一到同域；不要给探针加编码后再比（会二次编码）。
- **坑 B：clearcoat conservation Fresnel 点积反向**。官方 `fresnelSchlickGGX(NdotV_cc, F0, F90)=F0+(F90-F0)·pow5(1-NdotV)`，此前误抄 `pow5(NdotV)` → 正对相机面 conservation≈0 → diffuse+specular 全黑、镜像明暗反相（黑白条纹、无立体感根因）。修：model.slang `.env` 参数集分支 `saturate(1.0f - dot(ccN, v))`。
- **坑 C：TEMP 探针互相覆写**（历史）。d1/d2/d3 先收 raw texel/factor/sheenP、后被法线/fDiff/fSpec 覆写 → dm7/8 返回值名不副实（探针注释撒谎）。当时修法：dm7/8 改直取表达式 `g_baseColorF.rgb` / `baseTex.rgb`。**2026-11-30 现状：dm7/8 已不存在，d2/d3 停用（见 §3）；不要再按本条恢复旧探针。**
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
- **只认终色**。分量探针只用于定位（d1 在官方 IBL 合成块赋值；d2/d3 已停用），且 `--shading` 与 diagMode 有偏移，探针值不得单独当裁决依据。
- 每轮落码→构建→渲染→`python compare.py` 报数→`make_compare_img.py` 出图→两张图一起 present，缺一不算完成。

**2026-11-30 终态（覆盖 r26/r29 旧基线）**：折射源 = **场景色副本 t10 薄壁同位置采样**（env cube 版因视觉不透明被用户否决，`fc5abfef` 已回滚）；副本内容为 gamma 值，shader 采样后 `srgbToLinear` 解码（`01f6b610`）。四窗比值 0.92~1.06，全图 |diff| 3.61；旧七区数字（风挡 0.85 等）与「改 env cube」结论作废，勿再引用。
