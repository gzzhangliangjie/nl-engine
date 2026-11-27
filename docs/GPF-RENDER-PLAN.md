# GPF 渲染管线 1:1 移植计划（GPF-RENDER）

> 2026-11-25 用户拍板：nl-football 观感与原版差距过大，按序补齐，**禁止近似物**
> （nl-football AGENTS.md「1:1 还原总则」同款铁律适用于本轨）。
> 上游基准仓：`C:\Users\zlj10\.zcode\workspace\1795284030278-3935363b-9dcf-4964-86b7-1f9c4a44503c\github-football\GameplayFootball`
> 本文档供引擎侧评审：结论先行、证据在后、改动点与风险全部列明。

---

## 0. 一句话结论

在引擎 scene 链新增一条 **GPF 专用 deferred 路径**（旗标 `gpfEnable` 门控，缺省关）：
`GBuffer(3×RT) → ambient(SSAO+edge) → lighting(单太阳全屏) → postprocess(雾/天空/调色)`，
4 个 slang 文件逐字转录上游 GLSL，nl-football 仓只在 match 分支置旗标 + 每帧算 3 个标量。
不这么做的原因见 §1：原版观感三件套数学上互相咬死，缺 GBuffer 就一项都算不出来。

## 1. 为什么必须动引擎（差距审计 + 依赖分析）

nl-football 现状（2026-11-25 双向审计结论，本仓 main.cpp / build_fullbody_glb.py 等）：

| # | 差距 | 原版语义 | nl-football 现状 | 依赖 |
|---|---|---|---|---|
| 1 | 后处理整层 | postprocess.frag：edge blur + SSAO 4×4 blur + 距离雾 + 天空填充 + 调色 | 无 | 依赖 SSAO/edge → GBuffer |
| 2 | SSAO | ambient.frag 32 核 SSAO + 9 点 edge，输出 accum/modifier | 无 | **需要 albedo/normal/depth/aux RT** |
| 3 | 阴影 | 2048² shadow map + poisson 9 点软采样，`shaded*0.75+0.25` | shadowMode=false，无阴影 | lighting pass 内消费 |
| 4 | 天空/背景 | 无天空盒，背景 = fogColor (0.85,0.85,0.9)（depth>0.999 填充） | 自创绿 ClearColor (0.10,0.35,0.12) | postprocess 一行 |
| 5 | 光照模型 | lighting.frag：nDotL 伪散射(0.6/0.4, pow1.7) + falloff² + brightness 2.0 + spec pow(...,shininess*128) | 引擎 Cook-Torrance + 自创补偿系数 | deferred lighting pass |
| 6 | 球员材质 | ASE normal map（knee/arm）、spec 通道、发型（hairstyles/*.ase）、skin01-04、goalie/referee kit | 仅 baseColor、单肤色、无发型 | 材质语义（GPF simple.frag 端） |

**咬死关系**：postprocess 的 `fragColor = base*SSAO`、`saturation = 0.95*(0.4+SSAO*0.6)`
直接乘/调 ambient 的 SSAO 输出；ambient 的 SSAO 与 GetEdge 读 normal RT；lighting 读
albedo.w(=spec)/normal.w(=shininess)。**引擎 ECS 链现状是 forward 直渲 + vis-buffer 反解，
没有任何 GBuffer RT** —— 所以"只加全屏后处理"在数学上不成立，必须补 GBuffer 生产端。

引擎现成可复用的资产：bloom/godrays 的旗标门控 post-chain 先例（懒建 PSO、volatile CB、
RT 状态跟踪纪律）、`_ENTRIES`+kArtifacts 双登记、sky_bg 全屏大三角先例、probeDepth_
（D32 作 SRV）先例、tonemap 端插入点。

## 2. 原版帧结构（转录基准，r3d_messages.cpp:15-289）

```
清屏黑 → skybox(空shader) → [zphase: 源码写死 false, 实际跳过] →
simple(几何 → GBuffer) →
ambient(全屏: SSAO+edge → accum/modifier) →
lighting(逐灯全屏, blend One,One → accum 加法) →
postprocess(全屏: edge blur/SSAO blur/雾/天空填充/调色 → backbuffer) →
[游戏 GUI/2D overlay 在其后, 对应我们 RmlUi HUD 不动]
```

GBuffer 格式（opengl_renderer3d.cpp:565-597，全 view 尺寸）：

| attachment | 格式 | 语义（simple.frag:63-66 逐字） |
|---|---|---|
| Color0 albedo | RGBA16F | `vec4(base.rgb, spec)`，spec=specularMap.x*materialparams.y 或 materialparams.y |
| Color1 normal | RGBA16F | `vec4(bumpNormal.xyz, materialparams.x=shininess)`，白化混合 `bump.x*T+bump.y*B+bump.z*N` |
| Color2 aux | RGBA16F | `vec4(0,0,0, illumination)`（self_illum） |
| Depth | Depth16 | 非线性深度，`linear = farCap/(depth - depthParamNear)` |

关键 shader 分支逐字值（评审重点，全量以源码为准）：
- `base.a < 0.12 discard`（simple.frag）
- ambient：`baseDesat=(r+g+b)/3; base=desat*0.7+base*0.3; base*=(0.9,1,1.2)*0.15`；
  SSAO radius 0.18；`SSAO=SSAO*1.5-0.5` 后 clamp；noise.png tiling (w/4,h/4)
- lighting：`scatter=pow(nDotL*0.5+0.5, 1.7); resulting = nDotL*0.6+scatter*0.4`；
  `falloff=(max(0,radius-dist)/radius)²`（方向光 radius=1e6 → 恒 1）；`brightness=2.0`；
  `specular = pow(max(0,dot(refl,L)), shininess*128) * spec * falloff * lightColor`；
  poisson 9 点 `(±0.5,±0.5)/(±1,0)/(0,±1)/(0,0)`，`/1500.0f`，bias -0.0002，`shaded*=0.75+=0.25`
- postprocess：`fogFactor = clamp(fragDepth*0.01*(1-fogScale) - 0.16*fogScale, 0, 0.25)`；
  fogColor (0.85,0.85,0.9)；`depth>0.999 → fogColor`（这就是"天空"）；
  `AlternateContrast(color, 0.3)`

## 3. CPU 侧参数（nl-football 仓负责每帧下发）

| 参数 | 公式 | 上游出处 |
|---|---|---|
| depthParamNear | `farCap/(farCap-nearCap)` | r3d_messages.cpp:42 |
| depthParamFar | `(farCap*nearCap)/(nearCap-farCap)`（恒负） | r3d_messages.cpp:43 |
| fogScale | `0.8 - NormalizedClamp(cameraFOV, 20, 100)*0.6` | r3d_messages.cpp:246 |
| 比赛相机 caps | broadcast: nearCap=相机z, farCap=200 | 上游 match.cpp:789-791 |
| SSAO kernel 32 点 | 球面候选→最远挑选→长度 random(0.14,1)→`*0.75+ z轴*0.25` | opengl_renderer3d.cpp:1843-1967 |
| noise 贴图 | `media/shaders/noise.png` RGB8 wrap 随机采样 | opengl_renderer3d.cpp:512 |
| shadow 正交 | ±75, near=-150, far=150, 每 2 帧更新 | graphics_light.cpp:167,214-243 |
| 太阳 | type 0 方向光 = 单次全屏 quad，radius=1e6 | graphics_light.cpp |

## 4. 引擎侧改动清单（全部旗标门控，缺省关 bytes 保形）

**FrameParams**（renderer.hpp，照 bloomEnable/godraysEnable 先例）：
`bool gpfEnable=false; float gpfCameraClip[2]; float gpfFogScale; float gpfSunColor[3];
float gpfSunDir[3]; bool gpfShadowEnable=false;`

**新 slang 文件**（renderer/shaders/，头注释 `// ported from vi3itor/GameplayFootball ... (Apache-2.0)`）：
| 文件 | 入口 | 转录源 |
|---|---|---|
| gpf_gbuffer.slang | vsGpfGBuffer / psGpfGBuffer | simple.vert/frag（vs 侧复用 model.slang vsScene 顶点装配） |
| gpf_ambient.slang | vsGpfQuad / psGpfAmbient | ambient.vert/frag |
| gpf_lighting.slang | psGpfLighting | lighting.frag |
| gpf_postprocess.slang | psGpfPostprocess | postprocess.frag |

**RT 新增**（ensureRtTargets）：gpfAlbedo_/gpfNormal_/gpfAux_ RGBA16F 全分辨率、
**depth 直接复用 `t0Depth_`（共享 depth_，已 SRV-able；不自建 gpfDepth_）**、
gpfAccum_/gpfModifier_ RGBA16F（两张，Color0 光照 / Color1 modifier）、
gpfShadowMap_ 2048 深度。**插入点**：Scene::draw 主光栅后、presentTonemap 前；
gpfEnable 时最终颜色走 gpfPostprocess 输出，HUD/RmlUi/sprite2d 语义不变（原版 GUI 也在 postprocess 后）。

**登记三件套**：CMakeLists `_ENTRIES_GPF_*` + renderer.cpp `kArtifacts[]`（每入口 ×spv/dxil，
漏登 = selftest 假绿，历史已 4 次）+ tools/check-shader-coverage.py 跟随 CMake 自动覆盖。

## 5. 里程碑（一次排完，每步验收才放行下一步）

**总原则**：按「数据正确 → 光进来 → 上屏 → 影子 → 接线」推进。每段都能单独出图，
前一段不通过不进下一段；`gpfEnable` 缺省关，引擎主干（城市/驾驶）零影响。

| 里程碑 | 交付的画面能力（对足球游戏的意义） | 关键改动 | 验收 |
|---|---|---|---|
| **M1 GBuffer**（已写，待收尾） | 无观感，离屏数据 | ①`gpfEnable` 下跳过 forward 颜色 pass（两个 batch 循环加 `!gpfEnable_`）②alphaBlend batch 进 GBuffer（`discard 0.12` 接手，删 `continue`）③`gpfFb_` depth 挂 `t0Depth_`、删 `gpfDepth_` ④defer 态显式跳过 outline/mirror/pip/cityGi 并打日志 | 三张 RT + 深度 dump 对上游语义；forward/defer A/B 不崩 |
| **M1.5 材质与顶点**（已收口，双后端） | 球员膝/臂的法线细节、球衣高光半径 | ①per-batch 材质三元组 `(shininess, spec_amount, self_illum)` 从 ase 转录，走 glTF `extras` 烘进 glb（零公开 API）②**改定（2026-11-25 拍板）**：不扩 `SceneVertex`，切线改由像素导数就地重建（Mikkelsen 共切线，与 forward 链 `model.slang:648` 同式），恢复 `matBools.x=1` bump 分支 | 同机位 bump 开/关差异落在膝/臂；shininess 变化 = 高光半径变化；见 §8 |
| **M2 ambient**（已写，待收尾） | 球员/球网/门柱的接触阴影、网眼深处压暗（观感第一件套） | `gpf_ambient.slang`（SSAO 32 核 + 9 点 edge + 去饱和环境项）+ `noise.png`（tiling w/4,h/4）+ accum/modifier 双 RT | SSAO 灰度图 + modifier dump；SSAO 开/关对比 |
| **M3 lighting + postprocess**（已收口，双后端） | 整幅画面第一次像 GPF：伪散射直光 + 高光 + 距离雾 + 灰白天空 + 调色 | `gpf_lighting.slang`（nDotL 0.6/0.4 + pow1.7 + `spec=pow(...,shininess*128)` + brightness 2.0，`One,One` 累加）+ `gpf_postprocess.slang`（fog / `depth>0.999→fogColor` / AlternateContrast），写 hdrSceneColor_ 再走既有 presentTonemap | 与上游同机位截图对拍（上游为整机游戏，实际以逐字转录 + forward/defer 同参数 A/B + SSAO 开/关取代）；见 §8 |
| **M4 shadow**（已写，双后端） | 球员与门柱的地面投影 | 2048² D32 深度（正交 ±75 / near −150 / far 150，跟随相机 2D 位置 + 70 高度，**Cull Front**，每 2 帧重绘且矩阵与图同步）+ `gpf_lighting.slang` 内 poisson9（`/1500`、bias −0.0002、`shaded*0.75+0.25`）+ `--gpf-shadow 0|1` A/B 开关 | 阴影开/关对比；影子边缘 9 点软过渡无锯齿；见 §8 |
| **M5 仓侧接线**（已收口，双后端） | 比赛画面落地：defer 链在 nl-football 跑通、球员投影正确 | nl-football：`FOOT_GPF=1` 总闸（`FOOT_GPF_SHADOW=0` / `FOOT_GPF_VIEW` 子开关）+ 每帧下发 `view/proj/cameraClip/eye/fogScale` + 太阳走上游原值（不乘 `FOOT_SUN` 1.6 增益）；引擎：shadow 队列加**相机视锥剔除 + 悬空罩体门限**（§6.14~16）；SDK 双后端重出 + `assets/gpf/noise.png` 拷入游戏仓 | 双后端出图 + `asg-m1` 14/14；见 §8 |

### 5.1 结构决定（已定，理由绑在足球效果上）

| 项 | 决定 | 理由 |
|---|---|---|
| 深度 | `gpfFb_` depth = `t0Depth_`，删 `gpfDepth_` | SSAO / 阴影 / 雾 / mirror 读同一个深度；球网与球员的接触阴影要求深度只有一份真相 |
| accum | 两张 RGBA16F（Color0 光照 / Color1 modifier） | SSAO 要独立输出并被 lighting 消费；合成一张无法单独调 SSAO 强度 |
| 呈现 | **改定（M3 实测）**：postprocess 写 `hdrSceneColor_`，照常走 `presentTonemap`；gamma 由 postprocess 自己 `pow(1/2.2)` 烤进颜色 | 原计划「直写 swapchain」的理由是怕二次 tonemap——实测 `psTonemap` 是无 gamma 直拷（`hdr.rgb + bloom*weight + gr*weight`，两个权重缺省 0），不构成二次 tonemap；相反旁路要多开一条 swapchain PSO + 把 HUD/bloom/godrays 全绕开并重排顺序，像素收益为零 |
| forward/defer | 保留开关：`gpfEnable` = defer 主路径，forward 留作 A/B 基线 | 只有两路并存才能逐像素验证移植正确性 |
| 材质下发 | glTF `extras` 烘焙（A 案），不做新公开 API | 粒度是 batch（同一 fullbody.glb 内 body/hair 两个值），资产自携带最省 |
| 切线 | **改定（M1.5 实测）**：不扩顶点格式，bump 用像素导数共切线（worldPos/uv 屏幕导数重建 TBN） | 计划原写「`SceneVertex` 扩 TANGENT」，实测成本是全部静态模型顶点 +75%、13km 城市顶点池 +55%、蒙皮池每帧多变换 tangent、SDK 重出；而 forward 链已有零开销的 Mikkelsen 导数框架（M-P9 V2 落地、蒙皮天然正确），bump A/B 差异 11.75% 证明有效 |

### 5.2 并行项（不阻塞主线，但要在 M3 前完成）

- **球网真资产**：真网 glb（带 UV + `goalnetting.png` alpha）+ cutout 0.12 + 材质转录
  （门框 `white` SHINE 0.2 / SHINESTRENGTH 0.1；网 `01 - Default` SHINE 0.1 / **SHINESTRENGTH 0.0**）。
- 现状 `assets/models/goal_goal_left/right.glb` 是 3 个盒子的占位（2348B、仅 POSITION、OPAQUE），
  M2~M4 可先按占位跑通全链，真资产到位后只换文件、不动代码。
- 上游 noise.png / goalnetting.png 需按 `thirdparty` 纪律记录来源与许可。

## 6. 风险与已知非 1:1 点（不私改，逐条记录）

1. **材质语义映射**（已定，见 §5.1 / M1.5）：引擎实例数据无 GPF 的三件套 →
   走 glTF `extras` 烘焙（`{shininess, spec, illum}` + `bump` 开关），`PrimitiveMesh`
   加字段、initScene 直接进 batch；不做新公开 API、不做逐实例表（粒度错误）。
   M1 现有的 `1-roughness/metallic/emissive` 近似在 M1.5 一次性替换。
2. NVRHI 无 GL `sampler2DShadow` 硬件比较 → D32 手工比较 + 同 poisson 偏移（数值口径一致）。
3. 引擎无 Depth16 RT → 用 D32；cameraClip 非线性换算公式对 D32 同样成立（同一投影除法语义）。
4. SSAO kernel 上游 `random()` 无种子（每次启动不同）→ nl 侧 LCG 固定种子，分布公式逐字；
   确定性是本仓硬要求（对拍/回放），观感等价。
5. zphase 上游写死 false → 不移植（如实转录现状）。
6. 性能（已定）：`gpfEnable` 下 forward 颜色 pass 整体跳过（M1 收尾），GBuffer 只画一遍，
   不保留 double geometry；forward 仅在开关关闭时执行，作为 A/B 基线。比赛场景规模
   （球场 + 22 人 + 球 + 两门）在单遍 GBuffer 下预期低于现状。
7. **坐标系换算三处（M2 实测踩坑，已修）**：GL→D3D 的 y 方向在两处必须翻、一处不用翻。
   ① `gl_FragCoord.y` 与 GL 纹理 v 同向（都在底）↔ D3D `SV_Position.y` 与 D3D 纹理 v
   同向（都在顶）→ **texCoord 直接用，不翻**；② `GetWorldPosition` 的 NDC y → 要
   `1-2y`；③ **SSAO 循环里 `samplePos` 投影回 UV**：上游 `offset.xy*0.5+0.5` 是 GL 口径，
   D3D 必须写 `offset.y = 0.5-ndc.y*0.5`。漏 ③ 的现象：采样点整体上下镜像，遮挡判定
   全部落空，`SSAO` 恒 1（modifier.g 恒 255、accum 亮度恰好 = 纯去饱和环境项），
   不报任何错误、不出 Device Removed，只能靠灰度图 + 通道统计定位。
8. SSAO kernel 走 b0 常量数组（`float4 g_ssaoKernel[32]`）而非 StructuredBuffer：
   与上游 `uniform vec3 SSAO_kernel[32]` 同形态；实测走 buffer 会撞
   `Unknown prior state of buffer` → Device Removed，且帧内没有安全的初始态声明点。
9. `g_cameraClip.z` 被征用作 SSAO 运行时开关（0=强制 SSAO 1）：上游关 SSAO 是源码里
   注释掉一行 `SSAO = 1;`，本仓验收要求「开/关对比」必须可运行时切换，故放 CB 空位，
   不增结构体尺寸。M3 接入真 uniform 时一并收回。
10. **阴影比较口径（M4 实测，数值等价但采样方式不同）**：GL `sampler2DShadow` 在
   线性过滤下做 2×2 硬件 PCF 比较；本仓 D32 + 单点比较（§6.2 已定），软化完全由
   9 点 poisson 承担。实测后果：核心区亮度比 0.762（约 3/9 点命中）而非全遮蔽的
   0.25——细腿影（约 3.3 texel 宽）与 poisson 半径（约 1.4 texel）同量级所致，
   上游同分辨率同参数。不改，记录口径。
11. **上游 shadow pass 不清深度**（`r3d_messages.cpp:317` `ClearBuffer(black, true,
   false)` 只清颜色）→ 本仓显式 `clearDepthStencilTexture(1.0)`。理由：本仓硬要求
   确定性重放/对拍，依赖上一帧残留深度的行为不可复现（且首帧无定义值）。
12. 上游按相机名缓存多张 shadow map（`shadowMaps` 数组，`graphics_light.cpp:150-185`）
   → 本仓只有比赛相机一张 2048²，等价于该数组只有一项。
13. 上游光相机位置用 `camera.position.Get2D()`（Z-up 世界的 x/y 平面）→ 本仓 Y-up
   取 `(camX, camZ)` 平面（`eye = lightDir + (camX,70,camZ)`）。同一「以相机为中心
   的 ±75 盒」语义，仅坐标轴命名差异。
14. **shadow 队列要按相机可见性筛选**（M5 实测，非 1:1）：上游
   `graphics_task.cpp:273-292` 只把相机 `visibleGeometry` 灌进 shadow 队列；
   M1~M4 的 `drawGpfShadow` 遍历全部 `sceneBatches_`。比赛场景的后果是**环形悬挑
   棚顶**（`stadium_roof`，y 18.7~29.1，AABB 与视锥必然相交 → 视锥剔不掉）在
   CullFront 下把内侧背面写满深度图，38° 太阳一投影就把近侧半个球场压成阴影
   （实测阴影开/关差异 **64.85%**，边界恰为 shadow 盒投影轮廓）。修法两条并用：
   ①相机视锥剔除（VP 6 平面 + batch 世界 AABB 的 p-vertex 测试）；
   ②**悬空罩体门限** `worldAabbMin.y > 12 m` 不投影（棚顶/灯架）。
   实测修后差异回落到 **0.21%**（1899 px），与原版参照图
   `autotest/baselines/ref_kickoff_widecam.png`（草地均匀、只有球员小影子）一致。
   注意 AABB 必须用**顶点真实 min/max**——用 `pb.sphere` 的中心 ± 半径会把环形棚顶
   的 AABB 撑到 y<0（半径 ~135 m），门限与剔除同时失效（这一步踩过）。
15. **shadow 盒心改为「相机位置 ↔ 视线地面交点」的中点**（M5 实测，非 1:1）：
   上游盒心 = 相机 xz（相机贴场地、俯角小，等价于盒子对准画面）；本仓比赛机位
   眼高 29 m、距场心 60 m，照抄会让 ±75 盒压在相机脚下的看台上方 → 看台深度
   填满盒内。取中点后盒覆盖球场与脚下各一半，viewer 近景机位（相机 xz≈交点）
   数值近似不变（M4 用例 `head-on2` 复验 0 像素差）。
16. **defer 亮度差 = albedo 缺 sRGB→linear 解码（M5 收口实测，已修）**：
   M3/M5 期间 defer 整幅 mean ≈ (179,183,126)、forward ≈ (89,116,71)，一度判为
   「上游 `lighting.frag:87 brightness=2.0` + `ambient.frag:171 0.15` 的忠实转录、
   差距在 postprocess 调色」。真因是 `gpf_gbuffer.slang` 把 `R8G8B8A8_UNORM`
   直读的 albedo 当 linear 用，少了上游 GL `map_albedo` sRGB 内部格式的硬件解码
   ——引擎 forward 链在 `model.slang:230 srgbToLinear` 里补，defer 链漏了。
   按通道反推线性亮度比 R 3.55× / G 2.28× / B 3.51×（低通道提亮更多、高通道趋
   饱和）正是「sRGB 数值当 linear」的特征。补解码（只解 rgb，`.a` 是
   spec_amount）后整幅 mean (86.5,101.7,63.1) vs ref (88.1,114.5,62.4)，草地
   线性比 0.93/0.77/1.01，残差只在割草条纹相位。
   **影响面**：`example/gpf-m2..m4/` 的历史验收图是修复前产物（整体偏亮 ~2×），
   重跑与原图不一致；已收口不重拍，新图见 §8「M5 收口」。
17. **`assets/gpf/noise.png` 是 `initScene` 的硬依赖**（M2 起，`gpfEnable` 关闭时
   也读）：游戏仓必须自带该文件（`assets/gpf/`，4×4 RGB8 + `VENDOR.md`），否则
   `loadEcsScene` 直接失败。
18. **「near=眼高裁掉近侧广告牌」是误判（M5 收口，已证伪，near 保持上游 1:1）**：
   把 `fillGpfCamera` 的 near 从眼高 29 m 改成 0.3 m 做 A/B：差异 mean 0.22 /
   0.915% 像素，其中 **97.6% 落在顶部 72 行**（看台带），球场区域 **0 差异**；
   且方向是变差（顶部 `(103,130,109)` → `(91,101,94)`，被 postprocess 的
   `depth > 0.999 → fogColor` 判成天空）。机理：ZO 深度下 near 越小、远处越早越过
   0.999 门槛（near 0.3 时约 120 m，near 29 时 ≈ far）。另外把 ref 顶部 110 px
   放大看，ref 那条**全是草地**、没有看台或广告牌；本仓顶部多出一条看台顶边，属
   相机俯角/构图差异（widecam 复刻精度），与 near 无关。
   → 结论：near 保持 `cameraNearCap = 眼高`（上游 1:1），不做调整。

## 7. 本轨与既有工作的关系

- 上游资产复用（pitch/goals/ball/fullbody glb）不受影响；GPF 管线只改"怎么画"，不改"画什么"。
- nl-football 侧已有的 CPU 蒙皮、名字字幕、HUD 保持；相机 FOV/caps 公式已在 gpf_camera.cpp
  对齐上游，M5 只需补 nearCap/farCap 与 fogScale 下发。
- 完成后 nl-football 仓「已知违例返工清单」中的光照/ambient 自创系数（main.cpp:651-674）
  一并删除，改为上游口径。

## 8. 实测记录（逐里程碑追加）

### M2 ambient（2026-11-25，双后端）

**机位**：`--scene assets/scenes/preview.scene.json --gpf 1 --dist 4 --pitch 15 --yaw 30
--frames 8 --shot-frame 6`（Suzanne 全身入画、地面是 ParkingLot）。

| 项 | DX12 | VULKAN |
|---|---|---|
| `--gpf-view 2`（modifier：R=edge G=SSAO）G 通道 min/max/mean/uniq | 0/255/246.34/252 | 0/255/246.34/252（逐像素一致） |
| 同参数连跑两次 | **0 像素差** | **0 像素差** |
| selftest | PASS 16/16，198/198 artifacts | PASS 16/16，198/198 artifacts |

> **2026-11-25 复测口径变更**：本表已按「noise 改常量数组」修复后的构建重拍（见下
> 「noise 纹理上传缺陷」）。原表里的 `--gpf-view 1` accum 数值（3.826 / 4.043）已废弃：
> M3 接入 lighting 后 `--gpf-view 1` 是「已打光的 accum」，不再是纯环境项；M2 的
> SSAO 证据只保留 `--gpf-view 2` 的 SSAO 因子通道，累积图的 A/B 由 M3 的正式上屏对照
> 承担（`example/gpf-m3/onoff-dx12.png`）。

**结论**：SSAO 语义正确——眼窝、下巴下方、耳根、头颈交界有明确遮挡暗化，轮廓有 1px
edge 光晕，背景干净；**双后端 SSAO 通道逐像素完全一致，且同参数连跑两次逐像素一致**。

**验收物**：`example/gpf-m2/`（`ssao-gray` / `ssao-amp`，DX12 与 Vulkan 各一套）。

**★noise 纹理上传缺陷（M2 遗留，M3 收尾挖出；2026-11-25 二次勘误）**：症状 —— 同一
命令连跑两次，SSAO 通道 30596 像素差异、最大 186/255，而同张 modifier 的 edge 通道与
depth 通道**逐像素完全一致**（edge 也采样深度，排除了深度/相机/矩阵）；dump 纹理内容
确认两次进程读到的是不同的垃圾值。

**真因不是 state 写法**：`writeTexture(dest, arraySlice, mipLevel, data, rowPitch,
depthPitch)`（`nvrhi.h:3414`）第 5 参是**行字节数**；M2 传的是 `px.size()`——4×4 RGBA8
时等于 64，而正确行距是 16，于是行 1..3 越过 staging 缓冲去读未初始化堆（这正好解释
「每次进程读到不同的垃圾」而非稳定的显存残留）。`height == 1` 时两者数值相等，所以
**单行 LUT（toonRamp）用同款写法一直是对的**。

修法保持原决定：**不再建纹理**，CPU 解码 `noise.png` 成 16 个向量随 b0 下发（与 SSAO
kernel 走常量数组同一决定）。语义等价——上游 `map_noise.Sample(texCoord*float2(w/4,h/4))`
在 Point+Wrap 下恒等于「按像素取 `(px%4, py%4)`」。修后双后端、跨进程全链路逐像素可复现。

**`toonRampTex_` 专项查证（2026-11-25，结论：无缺陷）**：代码形状与 noise 同款
（`initialState = ShaderResource` + `keepInitialState = true` + 独立命令列表 `writeTexture`），
但纹理恒为 `N×1`，`rowPitch = 字节总数`成立。实测（`--shading toon --toon-ramp`）：

| 探针 | 结果 |
|---|---|
| 全黑 ramp vs 全白 ramp | 101096 px 差异 / max **208/255** ⇒ 内容确实进到 shader |
| 同内容文件连跑两次（DX12） | **0 像素差** |
| 同内容文件 DX12 vs VULKAN | 均值完全相同（黑 44.19 / 白 62.21） |
| 缺省（内存复刻 3 段 ramp）vs 同内容文件 | 8007 px / max 19 / mean 1.04 —— 差异来自 `fp.toonRamp` 开关切换**代码路径**（数值 ramp ↔ LUT `Load`），非上传保真度 |

处置：只把实参从 `px.size()` 改成 `w*4`（零行为变化，把「本 LUT 恒 1 行」钉在调用点），
并把勘误写进 `scene.cpp` 两处注释。

**M2 期间发现并已闭合的两个既有问题（非本里程碑引入）**：

1. `asg-m1` 回归 4 卡 FAIL（`asg1mix`/`asg1group`/`asg1todnoon`/`asg1toddawn`，
   最大像素差 46~167）。定性：基线 `023a84b0` 之后落了 `670c40b3`（psScene 阴影双修）与
   `6ef9f215`（psScene 法线贴图端到端），都是 forward 光照/阴影路径；不受阴影影响的
   `asg1citytoon`/`asg1prim` 逐字节通过。差异定位证据——`asg1group` 差异热图落在圆盘地面
   的**投影阴影形状边界**（67% 差异 ≤15/255），`asg1mix` 差异只落在 3 只猴子表面的小片
   区域（眉骨/躯干/头部，对应法线细节进光照），`todnoon`/`toddawn` 98% 差异 ≤15/255 无
   结构性变化 → 确认为基线漂移而非渲染破损。
   **处置（2026-11-25 拍板重拍）**：`python tools/reshoot_cases.py asg-m1/asg1{mix,group,
   todnoon,toddawn}` 重拍双后端 8 张基线，8/8 rc=0；随后 `regression.py --only asg-m1`
   双后端 **14/14 bytes 全绿**。基线现与 HEAD 渲染一致。
2. `renderer/src/backend_vulkan.cpp:337` 编译错误（`a796ca82` 把 DX12 的
   `updateEcsSkinnedVertices` 转发行照抄到 Vulkan 时漏改成员名，`device_` →
   `nvrhiDevice_`），导致 `build/VULKAN` 整树编译不过。已修（单 token），`build/VULKAN`
   全树 `cmake --build` 通过（`VKALL_BUILD_OK`）。**未改其它 Vulkan 代码**。
   注：该错误只在 VULKAN 树暴露——`backend_vulkan.cpp` 在 DX12 树下被宏整段排除
   （obj 149KB vs Vulkan 树 3.3MB），所以 DX12 常绿而 Vulkan 长期编译不过。教训：只编
   `--target viewer` 会留下 `nanite-tools`/`material-graph-tools` 等工具 exe 过期，撞
   `regression.py` 的 exe 时效门禁；Vulkan 改动验收应跑全树 build。

### M3 lighting + postprocess（2026-11-25，双后端）

**机位**：`--scene assets/scenes/preview.scene.json --gpf 1 --dist 4 --pitch 15 --yaw 30
--frames 8 --shot-frame 6`（与 M2 完全同机位，便于跨里程碑对照）。

| 项 | DX12 | VULKAN |
|---|---|---|
| 正式上屏（postprocess）均值 RGB | 204.57（max 255） | 同（见下逐像素） |
| 正式上屏 uniqRGB(sub) | 2857 | — |
| SSAO 开 vs 关（正式图）差异像素 / 最大差 / 平均差 | 68029 / 230400、**80/255**、2.42 | 68020、**80/255**、2.42 |
| 双后端正式图逐像素最大差 / 平均差 | **14/255 / 0.014**（差异像素 2959） | ← |
| 同参数连跑两次 | **0 像素差** | **0 像素差** |
| selftest | PASS 16/16，198/198 artifacts | PASS 16/16，198/198 artifacts |
| `asg-m1` 回归（forward 保形） | 7/7 bytes | 7/7 bytes（合计 14/14 ALL GREEN） |

**结论**：
* 直光 + 高光 + 距离雾 + 灰白天空 + 调色全链在双后端一致（最大差 14/255、平均 0.014，
  差异像素只占 1.3%，集中在 SSAO 边缘几个像素；noise 改常量后跨后端噪声相位也一致了）。
* SSAO 在**正式图**上的差异（平均 1.84/255、最大 80/255）明显大于 M2 的裸 accum
  （平均 0.116）——因为 postprocess 会再次乘 SSAO 并影响 `saturation = 0.95*(0.4+0.6*SSAO)`
  （上游同款双重应用）。差异热图集中在眼窝环、眉骨、下巴、耳根、头颈交界与地面网格线。
* forward 路径逐字节未变（`asg-m1` 14/14 bytes），`gpfEnable` 闸门纪律保持。

**验收物**：`example/gpf-m3/`：`post-{dx12,vulkan}`、`post-nossao-{dx12,vulkan}`、
`onoff-dx12`（开/关并排）、`ssao-diff-dx12`（差异热图 ×6）、`fwd-vs-defer-dx12`
（同机位 forward / defer 并排）。

**M3 期间的三个实现决定（与计划文本有出入，已在 §5.1 收回）**：

1. **上屏不绕 swapchain**：postprocess 写 `hdrSceneColor_` 后照常走 `psTonemap`。实测
   `psTonemap` 是无 gamma 直拷（bloom/godrays 权重缺省 0），不构成二次 tonemap；旁路
   反而要另开 swapchain PSO 并重排 HUD 顺序。gamma 由 postprocess `pow(1/2.2)` 自烤。
2. **lighting 单独一张 1-color framebuffer（`gpfLightingFb_`，只挂 accum）**：复用
   `gpfAccumFb_`（2 color）会让 PS 未输出的 `SV_Target1`（modifier）落进 D3D「未定义
   写入」，而 postprocess 紧接着要读 modifier 的 edge/SSAO。不复用、不赌驱动行为。
3. **`--gpf-view` 缺省值 3（正式上屏）**，`0/1/2` 降级为调试呈现。M2 时缺省是 1
   （accum），M3 接入后不改缺省会让「不带参数跑 `--gpf 1`」只看到 accum——本次调试
   第一轮就被这条坑到（画面看起来像「天空不填充」）。

**上游默认太阳参数**（`FrameParams.gpfSunPosition/gpfSunColor` 缺省值，viewer 不填也能
出正确直光）：上游 Z-up 的 `(-1.2, 0.4, 1.0)` 归一化后转 Y-up，再乘 10000 →
`(-7442.1, 6201.7, -2480.7)`；颜色取 noon 档 `(0.9,0.8,1.0)*1.4`。shader 侧仍走
`normalize(lightPosition - worldPosition)`，靠 1e4 距离把方向光近似成恒定方向。

### M1.5 GPF 材质：bump / shininess / spec / self-illum（2026-11-25，双后端）

**两条路线拍板（2026-11-25）**：① 切线走**像素导数共切线框架**（B），不扩顶点格式；
② 验收资产**重出 glb 拷进引擎仓**，M1.5 在引擎仓内闭环，不碰 SDK。

**机位**：全身 `--scene gpfplayer --gpf 1 --dist 4.6 --pitch 12 --yaw 32`；膝部特写
`--scene gpfknee --gpf 1 --dist 1.3 --pitch 6 --yaw 40`（`--frames 8 --shot-frame 6`）。
`gpfknee.scene.json` 里球员下移 0.53 让膝部落在原点（viewer 相机固定看原点）。

**资产侧**（游戏仓 `nl-football/scripts/build_fullbody_glb.py`，本次改动）：
* 不再按 diffuse 位图合并材质，改为**按 ASE 的 8 个材质各出一个 primitive**——否则
  `knee_normal.png` / `arm_normal.png` 无法与 `skin.jpg` 家族分别绑定（膝、臂的法线
  细节就丢了）。
* 每材质写 `normalTexture`（ASE `MAP_BUMP`）与 `extras{shininess, specularAmount,
  selfIllumination, bump}`。数值 = ASE `MATERIAL_SHINE/SHINESTRENGTH/SELFILLUM`
  原值，再套上游 `humanoidbase.cpp` 的运行时覆盖（skin 家族 0.2/0.002、头发
  0.05/0.01、kit 0.01/0.01）——即上游真正的运行时口径，不是 ASE 原值。
* 产出 `fullbody_arsenal.glb`（拷进 `assets/models/`）与 `fullbody_mun.glb`（留游戏仓）。

**引擎侧**（全部旗标门控，`gpfEnable` 缺省仍 false）：
* `PrimitiveMesh` 增 `hasGpfMaterial/gpfShininess/gpfSpecularAmount/gpfSelfIllumination`；
  `mesh_io.cpp` 新 `extractGpfMaterial()` 读 `material.extras`（三个键任一存在即算 GPF
  材质，缺的保持 0）。`bump` 键只做一致性校验，渲染侧唯一真相仍是 `hasNormalTex`。
* 实例缓冲 t5 **7 → 8 个 float4**：`[7] = (shininess, specAmount, selfIllum, hasGpf)`。
  CPU 两条打包路径（静态 batch 与 ECS）与 `model.slang`/`gpf_gbuffer.slang` 的
  `instanceId * 8u` 同步。
* `gpf_gbuffer.slang`：VS 增出 `worldPos`；PS 用 Mikkelsen 导数共切线
  （`gpfPerturbNormal`，与 `model.slang:648` 的 `perturbNormal` 逐式同源）替代 M1 的
  `T=(1,0,0)/B=(0,1,0)` 占位；`matBools.x` ← `matFlags` bit1（有 normalTexture）；
  `matParams` 有 extras 用真值，否则回退 M1 的 PBR 近似（旧资产零行为变化）。
  `matBools.y` 恒 0——上游 8 个材质都没有 `MAP_SHINE`，spec 直接取真值。

| 项 | DX12 | VULKAN |
|---|---|---|
| bump 开 vs 关（全身，差异像素/占比/最大差/平均差） | 4392 / 1.91%、**102/255**、3.73 | 4417 / 1.92%、84/255、3.63 |
| bump 开 vs 关（膝部特写） | 27064 / **11.75%**、**119/255**、5.95 | 26959 / 11.70%、117/255、5.91 |
| 同参数连跑两次 | **0 像素差** | **0 像素差** |
| 双后端同图（defer，全身 / 膝部） | 25.63% / max 32 / mean 1.21；3.29% / 35 / 1.71 | ← 同一对图 |
| 双后端同图（**forward 对照**，同场景同机位） | 21.79% / max 29 / mean 1.15 | ← 见下「跨后端」 |
| `asg-m1` 回归（forward 保形） | 7/7 bytes | 7/7 bytes（14/14 ALL GREEN） |

**三个实现事实**：

1. **导数框架与顶点切线等价，且蒙皮天然正确**：T/B 由 `worldPos`/`uv` 屏幕导数就地
   重建，LBS 形变后的世界坐标自动跟随，无需在蒙皮池里额外变换 tangent。代价是 UV
   极度拉伸处不如显式切线精确（与 forward 链同一取舍）。
2. **跨后端差异与本里程碑无关**：双后端 defer 图最大差 32/255 看似比 M3 的 14 大，但
   **同场景 forward 链对照是 max 29 / 21.79%（mean 1.15 vs defer 1.21）**——同量级同位置
   （贴图细节与阴影亚 LSB），说明这是该场景（球员贴图 + 停车场地砖）一贯的后端差异，
   M1.5 没有放大它。判断依据：差异热图均匀铺在地面纹理与球员轮廓上，无结构性黑斑/错位。
3. **★修掉一个潜伏 NaN（M3 遗留，被 M1.5 的 A/B 暴露）**：`gpf_lighting.slang` 原文
   `pow(max(0, dot(refl, lightDir)), shininess*128)`。没有 extras 的资产 shininess 回退
   `1-roughness`，`roughness=1` 时 shininess=0 ⇒ 指数 0；HLSL `pow` 走
   `exp2(y*log2(x))`，`x=0` 时 `log2(0)=-inf`、`0*(-inf)=NaN` ⇒ 该像素 `fragColor`
   为 NaN，tonemap 后**纯黑**。定位链：① 同一资产去掉 extras 后腿部背光面大片发黑
   （均值 218.56→212.82，差异 12.39%、最大 246）；② 但该资产 **forward 链两版逐像素
   相同**（0 差）⇒ 不是资产问题；③ `--gpf-view 0` 取 GBuffer albedo 两版也是 0 差 ⇒
   不是贴图/batch 问题；④ 只把 extras 的 shininess 置 0（其余保留）即可复现发黑 ⇒
   锁定指数 0。修法：底数改为 `max(1e-6, max(0, dot))`（数学上的「任意正数 ^0 = 1」
   极限）。修后：无 extras 版 218.34 ≈ 带 extras 版 218.56；**带 extras 的正式图与
   修前 0 像素差**（非退化情形底数不变）。`preview.scene.json`（Suzanne 等非 GPF
   资产，roughness=1）也一并受惠。

**验收物**（`example/gpf-m15/`）：`body-bump-{dx12,vulkan}`、`body-nobump-{dx12,vulkan}`、
`knee-bump-{dx12,vulkan}`、`knee-nobump-{dx12,vulkan}`、`knee-diff-dx12`（bump 差异
热图，集中在腿/膝/短裤——即带 normalTexture 的三个材质）、`fwd-ctl-{dx12,vulkan}`
（forward 同机位对照）、`xbe-diff-dx12vk`（双后端差异热图）、`nanfix-before-dx12` /
`nanfix-after-dx12`（NaN 缺陷修复前后：同一无 extras 资产、同机位，修前腿部背光面纯黑）。

**新增用例资产**：`assets/models/fullbody_arsenal.glb`、`fullbody_nobump.glb`（同资产
剥掉 normalTexture，用于 bump A/B）、`assets/scenes/gpfplayer{,-nobump}.scene.json`、
`gpfknee{,-nobump}.scene.json`。`fullbody_nobump.glb` 由 Python 就地改写 JSON chunk
生成，未进构建脚本（一次性对照用）。
**2026-11-28 清理**：上列 GLB 与探针 scene.json 已删（实验收尾、场景引用失效）；
结果记录见 example/gpf-m15/ 截图与本节文字。

**M1.5 → 游戏仓实机同步（2026-11-26）**：M1.5 当初只在引擎仓闭环（资产重出拷进引擎仓
用例目录），游戏仓 `--match` 一直在用 11-25 01:09 的 4-prim 旧 glb（normalTexture 全
无、无 extras）——实机球员是「膝/臂共用 `skin.jpg`、法线无处分绑」。已同步：

1. 按同一命令重出两队 `assets/models/fullbody_{arsenal,mun}.glb`（6 prim / 2241 verts /
   arsenal 810148 B）；arsenal 与引擎仓产物 **sha256 逐字节相同**（`858b723a33fa34cb`）；
2. 游戏仓 `src/main.cpp` 每球员蒙皮分段槽位 `4` → 常量 `kSkinPrimSlots = 6`
   （两处 `pIdx*4+pi` + `skinUpdates.reserve` / `skinUpdateBuf` 两条容量表达式），
   加载后按实际 prim 数断言，越界即拒启（资产换代或误用旧 glb 时立即失败，不静默越界）；
3. **引擎侧零改动**：`scene.cpp:11704` 已是「全部 primitive 逐个成（file, prim）batch」，
   `mesh_io.cpp` 的 normalTexture / extras 通路 M1.5 已建。

实测（`--match 1 --shot-frame 30`，widecam）：defer 改动前后 mean 差 **0.017**、0.15%
像素 >2（法线只作用于 knee/arm/kit 三材质，球员在 widecam 上仅几十像素高 ⇒ 观感提升
有限，属正确性补齐）；forward 链 **0.007**（`model.slang` 不采样法线贴图，forward 侧
本就无变化）；DX12 vs VK mean **0.017** / 0.088% / 均值完全相同。

**排查注记（同日，避免误判复发）**：验收时曾把「短裤发黑 + 大腿露肉」判为材质错位，
实测证伪——① 把 arsenal 的 kit 贴图临时换纯品红重出：`Boiliszoon / Visser /
Klaaszoon / Smerice / Kinkes / Melek` 六人立刻变品红，`Kosznely / Mortesocker /
Óusil / Giberman / Gireous` 仍为红 —— 前者是 Arsenal（红白），后者是 Manchester
United（红上衣 **黑短裤**，上游主场 kit 本色）；② 同帧对 Arsenal 球员（x≈525,y≈225）
采样短裤 = (198,194,185) 白，MUN 球员（Kosznely）短裤 = (47,47,36) 黑。
⇒ 材质/UV 链正常；「露出的肉色」是 knee 几何（`skin.jpg`，上游同款「短裤到大腿
中部 + 长袜」）。**教训：球员验收必须按队伍分组看，MUN 与 ARS 的短裤本色相反。**

**widecam 球衣偏暗：已修，真因是太阳采样点越出上游域（2026-11-26 实测）**

先前记的「kit 贴图黑背景被 mip box-filter 压暗」**已实测证伪**，作废：

* mip 假说 ✗ —— kit 采样临时改 `SampleLevel(..., 0.0)` 锁 mip0 重拍同帧，红球衣
  像素分布**逐位相同**（v50/v90/p90 一致，n 只差几十个边缘像素）。
* 阴影假说 ✗ —— `FOOT_GPF_SHADOW=0` 重拍同样逐位相同。

真因在 `match.cpp:500-503`：上游 `averageHeightMultiplier = 1.3f` 是**先把 z 固定
成 1.3 再归一化**，所以太阳单位向量 z 只可能落在 `[1.3/√3.69, 1] = [0.677, 1.0]`
（仰角 42.6°~90°，太阳恒高位）；随后 `if (random(0,1) > 0.5 && y > 0.25) y = -y`
把太阳翻到相机侧。本仓旧值 `(-0.6, 0.35, 0.55)` 归一化 z=0.621 **低于上游下限**，
连带 `noonBias` 从上游最低 0.288 掉到 0.182，几乎全用黄昏色 (1.68,1.08,0.84) ⇒
球衣这种近垂直法线的 ndl 被压，草地（朝上的面）受影响小，正好对应「草地只暗
10~20%、球衣暗更多」的不对称。

**修法**：`src/main.cpp` 两处（`runField` 612 段 / `runMatch` 1160 段）默认值统一
改为上游合法抽样 `(-1.0, 0.35, 1.3)`（方位角择优见下），并加 `FOOT_SUNPOS="x,y,z"` 覆盖（GPF Z-up
原始分量）供扫描/对照。注意两条路径各有一份太阳块，改一处只影响对应路径。

**修后实测（widecam，整幅均值，已排除顶部 HUD）**：

| | R | G | B |
|---|---|---|---|
| 原版 ref | 86 | 113 | 59 |
| 修前 z=0.55 | 82 | 99 | 55 |
| 修后 z=1.3, x=-0.6 | 89 | 116 | 67 |
| 修后 z=1.3, x=-1.0（bias 0.0002） | 85.8 | 108.4 | 61.5 |
| **M5.1 终版 x=-1.0, z=1.3, bias -0.001, PCF** | 0.463* | 0.341* | 0.325* |

（* 球衣区中位数口径：终版 vs ref 0.482/0.333/0.306，草地 Y 0.376 vs 0.386，影子面积
0.18% vs 0.28%，草地 1px 梯度 1.3 vs ref 1.0。）

绿通道 99→116（ref 113），整幅色调与 ref 对齐。`FOOT_SUNPOS` 扫 y=±0.35 证明
翻到相机侧反而更暗（v90 0.545→0.392），故保留上游原始 y=+0.35。

**方位角与仰角定标（同日，两次反复后终版）**：z 合法只是「高度」，x/y 还决定球衣朝哪侧受光。
**M5.1 插曲**：阴影矩阵修好前，x=+1.0 的影子「恰好」与 ref 重合（+52,+54），遂一度改定
x=+1.0——实为坏矩阵巧合；矩阵修好后实测 **x=+1.0 影子朝屏幕左下、x=-1.0 朝右下**，
ref 影子朝右下 ⇒ 回到 x=-1.0（与球衣亮度扫描结论一致）。z 扫 1.3/1.5/2.0/2.4/3.0：
球衣 R 对 z 不敏感（0.439~0.447），影子面积单调变大（0.13%→0.19%），z=1.3 时 B 通道、
草地 Y、影子长度三者最贴 ref **且是上游唯一取值（match.cpp:500-503 raw z 恒 1.3）**
⇒ 终版回 **x=-1.0, y=+0.35, z=1.3**（归一化 z=0.775，仰角 50.8°，noonBias≈0.47）。

**立体感差异排查（同日，三条 A/B 全部否掉）**：用户反馈 widecam 下球员立体感与原版
「差两个档次」。逐项单变量 A/B，结果全部**逐位不变**：

* `FOOT_GPF_SHADOW=0`（关阴影）——球衣像素不动 ⇒ 不是阴影浮渣/自阴影。
* `matBools.x` 强制 0（关 bump 法线贴图）——不动 ⇒ 不是切线重建的噪声。
* 光照 ps 去掉 specular 项——不动 ⇒ 高光贡献恰为 0（kit `spec_amount=0.01`、
  `shininess=0.01` ⇒ 指数 1.28，`dot(refl,lightDir)≈0` 时恒 0，属几何必然，不是丢参数）。
* albedo dump 显示红上衣/白短裤/肤色腿/条纹袜均正确，无穿模、无 UV 错采。

⇒ 剩下的差异来自**呈现端**，两条都已确证：① 本链**没有 MSAA**（`scene.cpp` 里
`sampleCount` 恒 1），球员只有 30~90px 高时边缘硬、内部高频抖动；②原版 ref 截图是
1931×1078，720p 下球员像素高度只有它一半。为此新增 `FOOT_SCR_W/FOOT_SCR_H`（缺省
1280×720），用于**同像素密度**对拍。

**M5.1 已查实（2026-11-26）：投影根因 = 阴影矩阵旋转被转置**。`drawGpfShadow` 手拼
view/proj 时把旋转基向量填成列（= view→world 的转置），平移却是 world→view 口径，
合成后 texVP 的 u 对世界 y 的系数非零（NL_GPF_DBG 实测 row0 y 系数 -0.00593，而
xaxis 的 y 分量按构造恒 0）且随方位漂移——影子方向/长度不跟 sunPos 走的机制。
修法：改用 ECS 链同款 `shadowLookAt`/`shadowOrtho`/`shadowMul`（D3D 口径 z∈[0,1]），
eye 保持上游公式（单位光方向 + 相机 xz + 70），view 沿光传播方向，ortho ±75 / 近远
±150 保持上游跨度。**附带纠偏**：gpf 阴影采样器原复用 ambient 的 Point+Wrap，上游
shadow map 是 `repeat=false` ⇒ 新增 `gpfShadowSampler_`（Point+Clamp），改后画面逐位
不变（纠偏非治病）。同日已否证的假设：shadow acne（offset×10 暗占比仅 1.21%→1.14%）、
b0 绑错 buffer（12791 行确认绑的就是 gpfShadowCB_）、右上台阶暗块非阴影来源
（关阴影后暗像素 0.06%）。另：**原版也无 MSAA**（SDL 上下文无 MULTISAMPLESAMPLES、
`glDisable(GL_MULTISAMPLE)` 两处、离屏 RT 全非 multisample），原版 AA = postprocess
edge blur（我们已 1:1 照搬），「缺 MSAA」的旧归因作废。
**M5.1 后续两步（同日）**：
① **阴影采样对齐上游硬件 PCF**：上游 shadow map 是 `compareDepth=true + filter=true`
的 sampler2DShadow（graphics_light.cpp:167）→ GL_LINEAR 深度比较 = 硬件 2×2 PCF，
9 tap 实际 36 比较，影子边缘柔和。本仓 NVRHI `SamplerDesc` 无 comparisonFunc 字段
→ `gpfShadowPcf()` 软件复刻（4 texel 各自 LEQUAL、双线性混比较结果）。
② **深度偏置定版 -0.001**：上游字面 -0.0002 但口径是 GL NDC [-1,1]（等效 [0,1]
-0.0001），且 DepthComponent16 量化抖动把地面自遮挡打散成噪声；本仓 [0,1] 直加 +
D32 精确无抖动 → acne 呈相干锯齿斜纹（草地 1px 梯度 3.7 vs ref 1.0，关阴影 1.3，
2×2 PCF 只能软化 9.4→7.1）。-0.001（0.3 世界单位，与 ECS 链 0.0005×400 同量级）
→ 梯度 1.3、球衣 R 0.447→0.463、草地 0.376，影子贴脚无 peter-panning。
**终版验收（widecam --match，x=-1.0/y=+0.35/z=1.3）**：球衣 R 0.463/G 0.341/B 0.325
vs ref 0.482/0.333/0.306，草地 Y 0.376 vs 0.386，影子面积 0.18% vs 0.28%，梯度 1.3 vs
1.0；DX12 vs VULKAN 差异像素 0.081%（mean 0.028）。M5/m15-match 八张验收图已按终版
重拍（example/gpf-m5/，05:03）。**坑**：game build.bat 会从 `sdk/nl-engine/shaders/`
同步覆盖游戏 shaders 目录——shader 只拷游戏目录会被下次游戏构建洗回旧版，必须三处
同步（引擎 build / 游戏 shaders / SDK shaders）。

**残留（可量化，未改）**：同帧球员红通道 118 vs ref 116 —— 打平；但 G/B 高约 +14
（我们的红偏灰、不够纯）。该中性抬升来自 `gpf_ambient.slang` 的去饱和项（
`desaturated*0.7 + base*0.3` 再乘 `(0.9,1.0,1.2)*0.15`），是上游 `ambient.frag`
原式逐字转录，非转录错误。另需注意 ref 截图是 1931×1078 且相机更近，球员像素高度
约为我们 2 倍，观感上的「更亮更鲜」含分辨率/尺寸因素，不能全归为颜色偏差。

**`--field` 保留决定（2026-11-26 用户拍板）**：不删。它仍是 G2b~G8 历史里程碑的验收
宿主（`docs/MILESTONES.md` 多处 `--field FOOT_xxx` 记录靠它复现），且独占单人可控调试
能力：`FOOT_G8_LOCO` 滑移校准、`FOOT_KICKOFF` 开球冻结、AudioWorld 音频触发、
`FOOT_CAM_*` 近景机位。约定：**球员视觉验收一律走 `--match`**，`--field` 的 12 部件
FK 球员仅作运动学/音频调试，不代表正式画面。

### M4 shadow（2026-11-26，双后端）

**实现**（全部 `gpfShadowEnable` 门控，缺省 false ⇒ 与 M3 逐像素一致）：

* **`gpf_shadow.slang`（新，双入口 vsGpfShadow / psGpfShadow）**：纯深度 pass。vs 与
  `gpf_gbuffer.slang` 的 vs 同源——t5 逐实例 8×float4 世界矩阵 × b0 单矩阵；ps 空
  （深度-only framebuffer 无 color attachment）。蒙皮 batch 走 CPU 蒙皮顶点池的
  per-instance offset，与本 vs 无关。
* **2048² D32 + 深度-only framebuffer**；创建态 SRV + `keepInitialState`（probeDepth_
  同款：与帧首 `beginTracking` 声明的上帧末态对齐，否则首帧 DX12 ECL 校验 fail）。
* **光相机（`graphics_light.cpp:236-244` 换算到 Y-up）**：
  `eye = normalize(sunPosition) + (camX, 70, camZ)`；相机 **+Z 轴 = 光方向**
  （`Quaternion rot = lightPosition`，`quaternion.cpp:117` 把 +Z 对齐该向量 ⇒
  forward = **光传播方向** = −lightDir）。
  正交盒 ±75 / near **−150** / far 150（负 near 是上游刻意留的光相机背后余量）。
  GL 口径 `z_gl = −2z/(f−n) − (f+n)/(f−n)` → D3D `z_ndc = −z/(f−n) − n/(f−n)`
  （`m10 = −1/300`、`m14 = +0.5`；z_view = −n = 150 → 0，z_view = −f = −150 → 1）。
  `toTexCoords` 上游是 scale(0.5)+translate(0.5) 三轴，本仓 z 不缩放（D3D NDC 已 ∈[0,1]）
  且 **y 翻转**（NDC 向上 ↔ 纹理 v 向下）。
* **Cull Front**（`r3d_messages.cpp:325` `SetCullingMode(e_CullingMode_Front)`）+ depth
  Less/Write：只把背面写进阴影图，是上游的自阴影 acne 抑制手段，与 bias −0.0002 配套；
  改成 Cull Back 会立刻在球员正面出条纹。
* **每 2 帧重绘 + 矩阵与图同步**（`graphics_task.cpp:196-197`）：非重绘帧沿用上一帧的
  图**与矩阵**（上游 `GetShadowMap` 返回同一 `ShadowMap` 结构），相机移动时阴影滞后
  一帧与上游一致。
* **`gpf_lighting.slang`**：b0 208 → **272B**（追加 `g_shadowMatrix`）、新增 t3（shadow
  map）/ s1（采样器，与 GBuffer 共用 Point+Wrap，上游 GL_REPEAT 同口径）；
  `has_shadow` 分支逐字 poisson9（`/1500`、`(0,0,−0.0002,0)`、`shaded -= (1-lit)/9`、
  `shaded*0.75+0.25`）。比较口径：GL `sampler2DShadow` 默认 LEQUAL ⇒
  `lit = (p.z − 0.0002 ≤ occluder) ? 1 : 0`。
* **零新 layout**：每 batch 的 `gpfShadowSet` 复用引擎既有 `shadowBindingLayout_`
  （b0 Volatile + t5 SRV，与 `model.slang` shadow pass 同形），只把 b0 换成
  `GpfShadowConstants`（64B）。
* viewer：`--gpf-shadow 0|1`（`--gpf 1` 时缺省开，仅为 A/B 验收存在）。

**机位**：`--scene gpfshadow --gpf 1 --dist 7.5 --pitch 30 --yaw 25 --frames 8`
（`gpfshadow.scene.json` = 球员站在 ParkingLot 上；另附 `gpfshadowhead.scene.json`
用 Suzanne 做投影形状判读）。

| 项 | DX12 | VULKAN |
|---|---|---|
| 开/关差异（像素 / 占比 / 最大差 / 平均差） | 9220 / **4.00%**、**111/255**、0.76 | 9226 / 4.00%、111/255、0.76 |
| 阴影核心区亮度比（on ÷ off，`diff>20` 区） | 0.762 | 0.762 |
| 同参数连跑两次 | **0 像素差** | — |
| 双后端同开（跨后端基线） | 18.02% / max 45 / mean 0.22 | ← 同一对图 |
| 双后端同关（跨后端基线） | 18.06% / max 45 / mean 0.22 | ← 同一对图 |
| **shadow 关 vs M3 基线**（同机位 `gpfplayer` 4.6/12/32，对 `example/gpf-m15/body-bump-dx12.png`） | **1 像素差（max 1/255）** | — |
| `asg-m1` 回归（forward 保形） | 7/7 bytes | 7/7 bytes（14/14 ALL GREEN） |

**三个实现事实**：

1. **核心区亮度比 0.762 而非全遮蔽的 0.25，不是漏判**：2048² 覆盖 150 m ⇒ 13.7 texel/m；
   跑步姿态的腿影约 0.24 m ≈ 3.3 texel，与 poisson 采样半径（±1/1500 ⇒ 约 0.1 m
   ≈ 1.4 texel）同量级 ⇒ 细影被 9 点采样自然软化，平均约 3/9 点命中
   （`shaded = 1 − 3/9 = 0.667` → `0.667×0.75+0.25 = 0.75`）。上游同分辨率同参数，
   行为一致；影子整体偏淡还叠了「白地面 + 38° 太阳仰角」两个场景因素。
2. **阴影没有放大跨后端差异**：双后端开关差分 9220 vs 9226 像素、核心区比值同为
   0.762；而同场景跨后端基线（开 18.02% / 关 18.06%）与 M1.5/M3 同量级 ⇒ 后端分歧
   来自既有的贴图/量化路径，不是新 pass。
3. **Cull Front 的证据来自上游而非调参**：`r3d_messages.cpp:325` 在 shadow pass 里
   显式 `SetCullingMode(e_CullingMode_Front)`，与 `bias −0.0002` 配套抑制自阴影。
   本仓按此实现后球员身上无条纹；这也是为什么阴影图里只存在背面深度（薄片物体会
   少一半）。

**验收物**（`example/gpf-m4/`）：`shadow-on2/off2-dx12`（全身俯视 A/B）、
`shadow-on/off-vulkan`（双后端 A/B）、`shadow-on/off-dx12`（近机位）、
`head-on2/off2-dx12`（Suzanne 投影形状判读）。

**新增用例资产**：`assets/scenes/gpfshadow.scene.json`（球员 + 地面）、
`gpfshadowhead.scene.json`（Suzanne + 地面，投影轮廓判读用）。

### M5 仓侧接线（2026-11-26，双后端）

**目标**：把 M1~M4 的 defer 链接进 nl-football 实机比赛画面（此前只在 viewer 用例里
跑过），并修掉实机场景才暴露的 shadow 覆盖问题。

**接线清单**（nl-football 仓）：

| 项 | 落地 |
|---|---|
| 总闸 | `FOOT_GPF=1` → `fp.gpfEnable`；`FOOT_CAM_*` 调试机位下强制关（并打日志） |
| 子开关 | `FOOT_GPF_SHADOW=0` 关阴影（缺省开，上游主光 `shadow=true`）；`FOOT_GPF_VIEW=0/1/2/3` |
| 相机四件套 | `fillGpfCamera()`：`makeViewM` + `makeProjZO` 单独出 view/proj，`cameraClip = (f/(f−n), fn/(n−f))`，`gpfCameraPosition = eye` |
| near/far | 上游 wide cam `cameraNearCap = 眼高`、`cameraFarCap = 200`（`match.cpp:791-792`） |
| **矩阵一致性** | `fillGpfCamera` 同时把 `fp.mvp = proj·view` 覆写——GBuffer 的 vs 吃 `fp.mvp` 写深度，lighting/postprocess 用 `gpfCameraProj + cameraClip` 反解视空间 z，两套 caps 不一致会让线性深度整体偏大（实测：雾把整幅画面糊成灰色，mean 180） |
| fogScale | `0.8 − NormalizedClamp(fovDeg,20,100)×0.6`（`r3d_messages.cpp:246`），每帧算 |
| 太阳 | `gpfSunPosition = −sunDirEng×1e4`（Y-up 指向太阳）、`gpfSunColor = 上游原值`（**不乘** `FOOT_SUN` 的 1.6 增益，该增益只服务 forward 的 Cook-Torrance）、`gpfSunRadius = 1e6` |
| 资产 | `assets/gpf/noise.png` + `VENDOR.md` 从引擎仓拷入（§6.17） |
| forward 链 | **原样保留**（`kSunGain=1.6` / `intensity=π` / `ambient=0.8` 都留着）：两条链各自正确、互为 A/B 基线（用户 2026-11-26 拍板「共存」） |

**引擎侧追加**（M4 的 shadow pass 在实机场景暴露的两个问题，详见 §6.14/15）：
`SceneMeshBatch` 加 `worldAabbMin/Max/hasWorldAabb`（initScene 用顶点真实 min/max
经 8 角点变换合并）、`drawGpfShadow` 加 VP 6 平面剔除 + `worldAabbMin.y > 12 m`
悬空罩体门限、盒心改取「相机位置 ↔ 视线地面交点」中点。

**实测**（`--field --frames 45 --shot-frame 30`，1280×720）：

| 项 | DX12 | VULKAN |
|---|---|---|
| shadow 开/关差异 | 1899 px / **0.21%** / max 110 | 同量级 |
| defer 整幅 mean | (179.4, 182.8, 126.0) | (179.4, 182.8, 126.0) |
| forward 整幅 mean（基线） | (88.6, 116.0, 70.5) | — |
| 跨后端 defer 差异 | 22219 px / 2.41% / max 23 / mean 0.02 | ← 同一对图 |
| `asg-m1` 回归 | 7/7 bytes | 7/7 bytes（14/14 ALL GREEN） |
| 诊断实验：去掉棚顶+灯架 | 1973 px / 0.21%（证明遮挡者 = `stadium_roof`） | — |

**验收物**：`nl-football/example/gpf-m5/`（`fwd-dx12` 基线、`defer7-dx12`、
`noshadow6-dx12`、`defer-dx12vk`、`fwd-vulkan`）。

**收口（2026-11-26 晚，双后端）**：上表之后的两项「仍未对齐」已处理完。

| 项 | 修前 | 修后 |
|---|---|---|
| defer 整幅 mean | (179.4,182.8,126.0) | **(86.5,101.7,63.2)** |
| ref 基线整幅 mean | (88.1,114.5,62.4) | (88.1,114.5,62.4) |
| 草地线性亮度比 vs ref（R/G/B） | 3.55 / 2.28 / 3.51 | **0.93 / 0.77 / 1.01** |
| 跨后端 defer（DX12 vs VK） | 22219 px / 2.41% / max 23 / mean 0.02 | **59 px / 0.01% / max 16 / mean 0.012**（整幅 mean 逐通道相同） |
| near A/B（眼高 29 m vs 0.3 m） | — | 0.915% 像素差，97.6% 落在顶部 72 行、球场区域 0 差异，且方向变差 → 维持上游 |
| 构建 | — | DX12/VK 均 `SELFTEST PASS 16/16` + `BUILD OK` |

①**亮度**：真因是 `gpf_gbuffer.slang` 的 albedo 缺 sRGB→linear 解码（§6.16），补后
与 ref 同量级；残差 G 偏低约 11% 来自**太阳参数本身**——上游 `SetRandomSunParams`
是时间种子随机，ref 截图那次的光色与本仓固定 draw（sunX=-0.6/sunY=0.35，
`dusk=(1.4,0.9,0.7)×1.2` 主导 ⇒ G/R≈0.64）不同，属「确定性固定值 vs 随机」的固有
差异，不是链路错误。
②**near**：经 A/B 证伪（§6.18），near 保持上游眼高；画面上缘多出的看台顶边属机位
俯角/构图差异（ref 顶部 110 px 放大看是纯草地），要贴 ref 需动 widecam 俯角，
属另一项、需拍板，本轮不动。

**验收物**（`nl-football/example/gpf-m5/`）：最终图 `near29-dx12` / `near29-vulkan`
（near 已回上游眼高）；A/B 对照 `ab-near03-dx12`（仅 near=0.3 m 不同）；修前基线
`defer-dx12` / `defer-dx12vk` / `noshadow-dx12` / `fwd-dx12`。

### M5.2 平滑法线 + TBN 手性（2026-11-26 深夜续）

续追「球衣 R -4% / B +6% / 立体感档次差」，逐层排查定位两个真根因，均已修复：

**① 球员法线 = flat（真根因，立体感差距主源）**
`build_fullbody_glb.py` 旧实现按逐面叉积算 **flat 法线**（"平面法线（逐面）"）——
这正是上游 `aseloader.cpp:266-278` **注释掉禁用**的 "D.I.Y. normals *disables
smooth normals*" 路径；上游实际用的是 `*MESH_NORMALS` 的 VERTEXNORMAL 逐角点
平滑法线（× NODE_TM 旋转后归一化，aseloader.cpp:222-265）。低模躯干（body 194 面
扛整个 torso+shorts+sleeves）+ flat 法线 ⇒ 每三角形 nDotL 跳变 ⇒ 面片状明暗斑块、
球衣受光分布偏移（R 低 B 高的色相指纹同源）。分辨率无关（2560x1440 下同样 facet，
只是更细）。

修复（`nl-football/scripts/build_fullbody_glb.py`）：
- 解析 `*NODE_TM`（旋转部分）与 `*MESH_NORMALS`（FACENORMAL→3×VERTEXNORMAL 角点序）；
- 顶点本仓按 (A,C,B) winding 翻转存储（手性补偿），角点法线映射 = (A,C,B) 反序取用；
- 变换链定版 = **`-zup_to_yup(v · R_node)`**（行向量 v·R，vector3.cpp:107 约定）后取负。
  以「本仓 flat 真值（受光已验证正确的逐面叉积）」为基准做 H1-H6 六假设定标：
  仅 H4 全部 747 面 dot>0（body 194/194 反向 → 修复后 0/194，中位 |dot| 0.92）——
  ASE VERTEXNORMAL 相对表面朝内（导出器约定），上游不取负但上游 flat 对照亦未验光，
  本仓以实证定标（这是与上游 aseloader 的已知有意差异点）；
- 全body体 glb 重生成（arsenal/mun，2241 顶点 = 747 面 × 3 逐角点展开，法线逐角点）。

修复验证链：albedo 调试视图（FOOT_GPF_VIEW=0）确认贴图/UV/绑定全对（此前 blotch
嫌疑逐层排除：非 mip 链、非 SSAO（FOOT_SSAO=0 不变）、非阴影（FOOT_GPF_SHADOW=0
不变）、非贴图绑定（glb image5/6 内容与 material 索引核对无误））。第一版平滑法线
出现躯干黑洞 = 法线反向 + SSAO 半球朝体内（采样全落几何体 → 全算遮蔽），取负后消失。

**② gpf GBuffer TBN 手性（次要，已对齐上游）**
`gpfPerturbNormal` 旧实现 = Mikkelsen 自然右手系 + rsqrt(max(t2,b2)) 归一；上游
`triangle.cpp:503-536` CalculateTangents 的 cp 取负号（副切线 = 标准值取负）+ 显式
`dot(cross(n,t),b)>0 → b=-b` ⇒ **上游 TBN 恒左手**。已改：T/B 各自归一 + 左手翻转 +
直接混合归一化（无 rsqrt(max)），并加 `t2>ε && b2>ε`（防 NaN；上游退化面走
(1,0,0)/(0,1,0) 兜底，像素导数域无此兜底）。m15-match 全图哈希变化（修复前逐位相同
的旧 dxil 是 slang 改后没重编的假象——build 树 Makefile 未触发，改用 slangc 直编）。

**诊断旋钮**：`FOOT_SSAO=0`（main.cpp 两处 gpfSsaoEnable 接线，缺省 1 = 行为不变）。

**本轮排雷记录**：
- 上游 shader 双版本（GitHub 仓库 vs 原版 beta4v04 ships）diff --strip-trailing-cr
  后 **全部一致**——shader 版本差异排除；
- 上游 sunColor/match.cpp:497-523 与本仓转录逐字一致（randomAddition=0 是确定性固定）；
- sRGB 链：上游 diffuse = GL_SRGB8/SRGBA8 采样硬件解码 + G-buffer/accum 全 RGBA16F
  线性 + postprocess 尾部 GL_FRAMEBUFFER_SRGB 硬件编码（shader 内 gamma 注释掉）；
  本仓 = gbuffer shader 内 srgbToLinear + postprocess 显式 pow(1/2.2)——口径等价；
- 上游 postprocess "gamma automagic" 依赖 default framebuffer sRGB-capable，而
  SDL_GL_FRAMEBUFFER_SRGB_CAPABLE 在仓库里被注释（opengl_renderer3d.cpp:370）——
  原版实际生效与否不可考，本仓显式 pow 口径维持；
- **坑（又一次）**：`cmake --build` 在 Bash 会话里 `cmake: command not found` +
  `rc=$?` 吃的是管道尾部 tail 的 0 → 「rc=0 假成功、dxil 没重编」。shader 直编改用
  slangc.exe 全路径（命令行从各 build 树 CMakeFiles/nl_shaders.dir/build.make 提取，
  两树 DXIL 命令相同仅输出路径不同）；以后 shader 编译一律 slangc 直编或先补 PATH。

**验收物**（2026-11-26 06:12 重拍，`nl-football/example/gpf-m5/`）：
`m15-match-defer-dx12/vulkan`（FOOT_GPF=1 defer 链）+ `m15-match-fwd-dx12/vulkan`
（无 FOOT_GPF forward 链；本轮重拍时 fwd 误带 FOOT_GPF 出过一版 defer 内容假图，
已重拍纠正，FWD/DEFER 整幅差 3.02% 确认链路分立）。DX12 vs VK defer 整幅差
0.0037%。测量基线 `C:/Users/zlj10/AppData/Local/Temp/shadowprobe/measure_tnb.py`
（红/白衣块自动聚类，ref=ref_kickoff_widecam 1931×1078 vs ours 1280×720）。

**挂账**：
- 球衣整体亮度 vs ref 仍偏暗（平滑法线已修面片噪声，绝对亮度差待同位姿专项测量）；
- 袖子肤色 vs ref 白袖目检差异：上游 arm 材质 = skin.jpg（arm GEOMOBJECT 本就肤色），
  ref 白袖是否来自 body 肩部三角形待专项确认；
- `NL_GPF_DBG` 诊断块（scene.cpp drawGpfShadow）待删；
- `nl-football/build/VULKAN` exe 是 FOOT_SSAO 旋钮之前的构建（旋钮仅诊断用，
  不影响行为；下次 VK 构建时自然带上）。
