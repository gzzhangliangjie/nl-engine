# REF-ASSETS-PLAN.md — 外部权威基线测试资产（M-REF0~REF2）

> 2026-11-27 用户拍板「都接吧 做成module或者third_party」。三层外部用例，
> 基线全部来自**外部权威来源**（Khronos 官方 / CC0 参考渲染 / NVIDIA 官方渲染图），
> 不再用「自己照自己」的基线。**放置规范见 §0（第三方基线资源怎么放）**，目录口径与 `assets/README.md` 一致。

## 0. 第三方基线资源放置规范（2026-12-11 定稿）

### 0.1 两个维度不许混

| 维度 | 位置 | 说明 |
|---|---|---|
| **基线资源**（输入 / 对照物） | `assets/baseline_refs/` | 官方参考截图、参考渲染图、权威场景文本、kit、贴图。**整目录忽略**，不入库 |
| **基线对比结果**（我方产出） | `example/<版本>/` + `modules/test-framework/cases.json` | 我方渲染基线 PNG、用例卡、`run.bat`。**入库** |
| 运行期数据（我方） | `assets/brdf|env|models/` | LUT、HDR、模型。**入库** |

资源是「拿来对照别人的」，结果是我们「自己的产出」——不同维度，不放同一目录、不共用版本口径。

### 0.2 `assets/baseline_refs/` 内的固定结构

```
assets/baseline_refs/
├── gltf-sample-assets/<模型名>/screenshot*.png|jpg   # Khronos 官方截图（cases.json 的 refImage）
│                                              README.md
├── bistro/<名字>.png + VENDOR.md                     # 参考渲染图
├── cornell-box/cornell-box.png + scene/*.pbrt|*.xml   # 参考图 + CC0 权威场景文本
├── kits/<kit 名>/                                     # kenney 车/树、poly-streetlight
├── textures/<来源>/tier*.jpg                          # ambientCG 立面
└── polyhaven/VENDOR.md                                # 说明（无二进制）
```

规则：

1. **只放第三方资源**。我方产物（烘出的 `.ktx2`、生成的 `*.png`、诊断变体）一律放 `assets/` 下对应自有目录并入库——它们属于结果/运行期数据，不是资源。
2. **每个 kit/来源目录必须有 `VENDOR.md`**：上游地址、版本或 commit、许可证、`sha256`。删除任何二进制前，先把它的大小与 sha256 写进 `VENDOR.md`（可复取）。
3. **不在 `.gitignore` 里给单个套件写例外**——目录整体忽略，靠放置位置表达其性质。禁否定块（会误伤新目录 / 漏扩展名 / 同行注释失效）。
4. **用例引用**：`cases.json` 的 `refImage` / 生成脚本用相对仓库根的 `assets/baseline_refs/...` 路径；新环境缺该目录时，对拍卡会缺基线——这是「资源不入库」的既定代价，不静默降级。
5. **下载镜像与重复副本不保留**：能由上游 URL + `VENDOR.md` 哈希复取的 zip / 原始 glb 不入 `baseline_refs`；glb 正本只在 `assets/models/`。

### 0.3 提交前自检

- [ ] 新增文件是否全部为第三方资源？（我方产物 → 移出到 `assets/` 自有目录）
- [ ] 是否新增/更新了 `VENDOR.md`（来源 + 许可 + sha256）？
- [ ] 是否残留重复副本（同一 glb/zip 出现在两处）？
- [ ] `git status` 是否干净（`baseline_refs` 被整体忽略，不应出现任何条目）？

## 背景（对照三处来源）

- **Carrot**（实读 `tests/engine/TestFramework.h`）：仅 googletest 逻辑单测，
  渲染正确性零自动化，靠 samples/testbed 人眼。
- **bevy**（实读 `bevy_dev_tools/src/ci_testing/` + `.github/workflows/example-run.yml`）：
  无头 CiTestingConfig（JSON 驱动第 N 帧截图/退出）→ CI 抓图 → 外部服务
  Pixel Eagle 对照 main 分支历史截图。基线 = 自家历史，无外部权威图。
- **本项目现状**：`example/` 179 张版本卡 + `regression.py`（≈本地版 Pixel Eagle）
  + selftest 日志断言。缺的正是外部权威基线层，本轨补齐。

## 三层（接入成本从低到高）

| 层 | 里程碑 | 内容 | 基线来源 | 许可 |
|---|---|---|---|---|
| Cornell Box | M-REF1 | 5 盒 + 面光，引擎程序化建模；GI/串色/AO/软影数值闸 | CC0 参考渲染（benedikt-bitterli.me，已核 CC0） | CC0 |
| Khronos glTF 材质套件 | M-REF0 | 14 个正确性专项 glb（metal/rough、法线、透明、UV、specular、clearcoat、sheen、虹彩、透射、各向异性、IBL） | 每模型官方 `screenshot/screenshot.png`（Khronos sample viewer 渲染） | 只收 CC0/CC-BY，脚本自动滤 NonCommercial |
| Bistro（NVIDIA ORCA） | M-REF2 | 大规模 GI 压力，定性对照 | NVIDIA 官方渲染图（cloudfront：Bistro_Exterior_*.png 等） | CC-BY（ORCA 声明） |

## 目录约定

```
assets/baseline_refs/cornell-box/           # M-REF1：场景 zip + 参考渲染图 + VENDOR.md
assets/baseline_refs/gltf-sample-assets/    # M-REF0：<名>/{screenshot.png, README.md} + VENDOR.md（glb 正本在 assets/models/）
assets/baseline_refs/bistro/                # M-REF2：待下载
tools/fetch_gltf_sample_assets.sh        # M-REF0 拉取脚本（可重跑，许可自动过滤）
```

## 关键坑/边界

- 直连 github 不可用，raw 走 `gh-proxy.com`；各模型 glb 目录结构不一
  （glTF-Binary / 多文件 glTF），脚本从 README 动态解析路径，不硬编码。
- Khronos 基线图用 sample viewer 的 IBL 环境 + 自家 tonemap，我们引擎
  tonemap 不同 → 对照是**定性并排 + 局部指标**，不逐像素相等。
  后续接卡时需下载对应 HDR 环境（glTF-Sample-Viewer 仓库）+ 相机位对齐。
- 个别模型（如 DamagedHelmet 贴图）CC-BY-NC，硬闸排除，脚本自动滤。
- Cornell 基线参考图 `reference/cornell-box.png` 与场景 zip 同源（CC0）。
## M-REF2 落地状态（2026-11-27）

- `modules/test-framework/gen_bistro_case.py` 已落：`ref-b0` 版本卡（1 用例
  bistro-exterior，qualitative）+ `example/ref-b0/run.bat`，幂等可重跑。
- **白模口径拍板**：ORCA FBX 全量（1.4GB + 633 DDS）走 JS 小部件无直链不追；
  casual-effects 权威 zip（McGuire CGA 同源，Arm 第三方声明核实）curl 直链可取
  （限速 ~15KB/s/连接 → 并行分片下载器 `--speed-limit`+断点续传解决），
  实测为**无贴图 OBJ** → `obj2glb.py --merge-materials`（新旗标：全部 usemtl
  组并单 primitive，绕 kMaxVisMaterials=4）→ 单材质白模 glb。tri 对账：
  Exterior 2,837,209（ORCA 标称 2,832,120，<0.2% 扇三角化差）。
- 官方基线图 4 张入库 reference/（Exterior_1/2 + Interior_1/2，cloudfront；
  Night 直链失效已弃）。
- 取景：assetSphere 自适应取景实战成功（无 --dist，pivot 落球心 XZ=
  街区中心，960x540 整街区鸟瞰构图人工核验）。
- 验证：`--only ref-b0` 双后端 2/2 qual PASS + server --check。
- **挂账 2 项**：① BistroInterior 不入卡——bbox y∈[38.9,441.8]，
  OrbitCamera pivot Y 恒 0，室内视角需 pivot-Y 能力；glb 留本地压力资产。
  ② ORCA 全材质版（1.4GB FBX+DDS）不入对照域（白模口径下材质本就不进域）。
- example 接卡时按惯例：穿插项**不 bump kStage**，新卡由
  `run.bat verify` + `regression.py --only` 双重机械校验。

## M-REF1 落地状态（2026-11-27）

- `modules/test-framework/gen_cornell_case.py` 已落：程序化生成 Cube.glb（单位
  立方体，无贴图走 scene 管线兜底）+ `example/ref-c0/cornell.scene`（纯数据
  ECS 场景，零引擎改动）+ run.bat + cases.json 卡，幂等可重跑。
- 几何/颜色取自 `assets/baseline_refs/cornell-box/scene` 权威文本（pbrt-v4 顶点
  bbox 提取）：房间 2x2x2、左墙红 (0.63,0.065,0.05)、右墙绿 (0.14,0.45,0.091)、
  短箱 0.75x0.6、高箱 1.2 高、顶面光 0.47x0.38 @ y=1.98；房间整体下移 1 使
  原点=房间中心（轨道相机 pitch 0 = 参考机位水平视线），`--console-exec
  "cam.fov 20"` 对齐参考 19.5° 视场。
- **面光近似**：LightComponent JSON 仅 type 0/1，`--rect-light` 参数硬编码
  （y=4、2x2 面）不适用 2 米房间 → 12 点光网格（3x4）近似，暖白 17:12:4。
  **挂账**：rect 面光参数旗标化（--rect-light-pos/half/intensity）后可换真
  LTC 面光单灯。
- **已知差异**（卡 note 记录）：引擎直射光链无 GI 弹射，块体正面/角落色渗弱于
  参考路径追踪图；双后端画面一致。
- 验证：`--only ref-c0` 双后端 2/2 qual PASS + server --check。

## M-REF0 落地状态（2026-11-27）

- `modules/test-framework/gen_ref_cases.py` 已落：扫 thirdparty 模型 → glb 拷
  assets/models/ → 生成 `ref-m0` 版本卡（qualitative 卡）+ `example/ref-m0/run.bat`，
  幂等可重跑；取景表 CAM 经三轮探针人工核验（960x540, --frames 8, --no-hud）。
- **v2 全量入卡 13 模型**（2026-11-27 挂账回收）：
  v1 八模型 + GlamVelvetSofa / AttenuationTest / ClearCoatCarPaint /
  IridescenceSuzanne / ToyCar。
- **引擎能力落地（2026-11-27，原挂账两项回收）**：
  ① 白模兜底——`renderer/src/scene.cpp` 拆「无 base color texture 拒 init」
  硬闸；per-prim 建纹段既有 1×1 白 dummy 路径接管（shader 色 =
  baseColorFactor × 白纹理，factor 恒被 mesh_io 提取）。
  ② assetSphere 自适应取景——`Scene::init()`（glb 路径）按烘好变换的顶点
  bbox 填 `assetSphere_`（球心+半径）；`viewer/main.cpp` runNormal 在
  Normal 模式且未显式 `--dist` 时 dist = 半径×2.4、pivot 落球心 XZ（球心
  近原点不触发）。显式参数用例（现网全部历史卡）逐位零漂；cluster/dag/rt
  等 .nmesh 模式的 assetSphere 口径不动。
  定性退化（sheen/attenuation/clearcoat/iridescence 扩展未实现，白模呈现）
  在 gen_ref_cases.py CAM 表 gap 字段记录。
- **新挂账（探针发现）**：ClearCoatCarPaint 只渲 1/9 球——该 glb 用多节点
  引用同一 mesh 的实例化布局，`loadGltfScene` 未展开多节点实例（与白模/取景
  无关，属场景图实例化缺口）。
- regression qual 档已实现（`validation:"qualitative"` + `refImage` 字段，
  PASS 判定 = exit/expectLog/deviceErrors/PNG 非空，不进字节 diff）。

## 收口口径

每层收口 = 资产入库 + VENDOR.md + example 版本卡（基线=外部图，标注来源）
+ `regression.py --only` 过闸 + MILESTONES 台账四栏。

- **已知问题（2026-12-11 登记）**：ref-m0 的 `--shading pbr` + env 卡存在 **DX12/Vulkan 跨后端像素差异**
  （`anisotropybarnlamp` 78,013 px >2/255、maxΔ95；`iridescencesuzanne` 已提交基线对 17,696 px）。
  判别实验已排除几何/相机/整像素偏移/扩展材质，范围切到 env-IBL → PBR 着色；**非本轮 A6 引入**
  （12-05 基线对已存在）。全文与复现命令见 **`docs/BACKEND-PARITY-LEDGER.md` BP-1**。
  qual 档现有判据不变（不进字节 diff），但在补 `near/bytes` 判据前，不得把跨后端差异当「HUD 误标」放过。

## 融合式扩展（2026-11-27 用户拍板「不整好几套」+「测试框架独立目录」）

- **不另立 registry**：`modules/test-framework/cases.json` 继续唯一数据源；新卡只加两个字段
  `baselineSource`（外部基线来源 + provenance）与 `validation`
  （`pixel-diff` 自家字节比对 / `qualitative` 外部权威图并排定性）。
- **regression.py 加 qualitative 分支**：照常双后端拍摄 + verify 基础闸，
  跳过字节比对，产出「我们的图 + 外部基线图」并排对照。`--only`、
  后端字典、并行口径全复用。
- **新卡由 `modules/test-framework/gen_ref_cases.py`（待落）从
  assets/refs 的 VENDOR.md/资产清单机械生成**，不手抄。
- **测试框架物理独立**（同日拍板）：`tools/{regression,reshoot_cases,showcase}`
  → `modules/test-framework/`（同日二拍：cases.json 登记表也随迁该目录，
  基线 PNG 产物留 `example/<版本>/`）；共享门闸 tree_gate/wt_gate 留
  tools/；hooks basename 匹配零改动；AGENTS.md 活指令已改指新路径；
  老卡零迁移（只换登记表位置）。
- Suzanne 不单独抽象——它本来就是 cases.json 一张卡，与新卡同框架。

## 官方渲染对齐差距清单（2026-11-27 盘点固化，用户拍板「渲染对齐很重要」）

官方口径：Khronos 截图 = glTF Sample Viewer + HDR 环境光（IBL 漫反射+镜面）+
ACES tone map；Bistro 截图 = Falcor 路径追踪。
（**各资产并不相同**，以该资产 README 的 Screenshot 段为唯一依据；#10 两个资产的官方图是 dspbr-pt 路径追踪。）

> **方法口径修订（2026-12-11，用户纠正：「不是应该把官方代码跑起来、代码对齐么，怎么上来就对图，图只是辅助」）**
> 本节下方「拿官方截图并排核验」是 11-27 的旧表述，**读法已修订**。差距清单每一项的「做完」= 
> ① 官方 glTF-Sample-Viewer 代码跑起来、版本钉死（段零立靶）→ ② 按其源码逐行对照落码（代码对齐）→
> ③ 图只作落码后的辅助验收。**官方仓库的静态 `screenshot.png` 不是工作靶子。**
> 硬规则见 `AGENTS.md` 对齐纪律第 3 条段零与第 10 条；操作步骤见 `docs/ALIGNMENT-PLAYBOOK.md` 段零-A。
>
> - **对齐权威（2026-12-11 用户拍板）** = glTF-Sample-Renderer 实时源码。差异清单表头的「权威源码」里
>   必须有「出图的那份官方代码」这一项，只有规范 / bevy / UE 不算做过代码对齐。
> - **官方代码本地位置**：`E:\UE_STUDY_2026\gtsr-ref`（KhronosGroup/glTF-Sample-Renderer，blobless 浅克隆）、
>   `gtfsv-ref`（glTF-Sample-Viewer 官方 App，渲染库是其子模块）；发布版
>   `github.khronos.org/glTF-Sample-Viewer-Release/` 本机可达；raw 源码经 `gh-proxy.com` 可取。
> - **坑**：`build/gt-serve/official/` 是 11-28 部署的旧版 viewer，**不支持 anisotropy**，不能当新资产的靶子。

### Tier 1 — 全局观感层（M-IBL 轨，docs/IBL-PLAN.md）
| # | 能力 | 现状（2026-12-11 核实） |
|---|---|---|
| 1 | IBL 镜面+漫反射（split-sum） | 已收口（M-IBL0 / M-IBL2，tag `ibl-done`） |
| 2 | HDR 天空盒背景 | 已落 `env_bg.slang`（M-IBL0）；与官方背景口径是否一致**未对照源码**（2026-12-11 出图：我方背景清晰、官方为模糊） |
| 3 | baseColorFactor 烘贴图（--model 白模路径） | 已落（M-REF0 白模兜底，见上「M-REF0 落地状态」） |
| 4 | ACES tone map + 曝光 | 已落 `--tonemap aces`（Hill）/ `--exposure`；官方 viewer 现缺省 KHR_PBR_NEUTRAL，引擎无此模式（挂账） |

### Tier 2 — 材质扩展（M-EXT 轨，逐个解锁模型）
| # | 扩展 | 被卡模型 | 代价 | 状态（2026-12-11 核实；「做完」口径见本节开头方法口径修订） |
|---|---|---|---|---|
| 5 | KHR_materials_clearcoat | ClearCoatCarPaint / ToyCar | 小 | 已实现（M-IBL2，ToyCar 用 `.env` 参数集）；`clearcoatcarpaint` 卡仍是旧口径，未立靶 |
| 6 | KHR_materials_sheen | GlamVelvetSofa | 小 | 已实现（M-IBL2）；`glamvelvetsofa` 卡仍是旧口径，未立靶 |
| 7 | KHR_materials_specular | SpecularTest | 小 | 已收口（M-EXT0，tag `ext0`）；验收对的是静态 screenshot 与 README 判据（按现有记录，官方代码未为该资产在本地跑起来） |
| 8 | KHR_materials_anisotropy | AnisotropyBarnLamp | 中 | 落码 `b474e755`，段一权威 = KHR 规范 + bevy，**未对官方渲染器源码**；2026-12-11 段三出图未过（灯泡黑 / 背景清晰），转代码对齐；无 tag、无台账 |
| 9 | KHR_materials_iridescence | IridescenceSuzanne | 中 | 落码 `74f81d2c`（权威 = 官方 `iridescence.glsl` 逐行移植）；tag `ext1-iridescence` 非 annotated、无台账；验收只对过静态 screenshot |
| 10 | transmission+volume+attenuation | TransmissionRoughnessTest / AttenuationTest | 大（透射 pass） | thin-wall 透射 + Beer 衰减已落码（随 #8）；**体积折射取样 / 粗糙透射 / 节点缩放换算厚度未做**；两张卡无 `--shading pbr` 与 env，效果不在环 |

### Tier 3 — 几何/UV 基建（M-GEO0，一次重编）
| # | 能力 | 被卡模型 | 状态（2026-12-11 核实） |
|---|---|---|---|
| 11 | TEXCOORD_1 | MultiUVTest | 未实现（`mesh_io` 只读 `TEXCOORD_0`） |
| 12 | KHR_texture_transform | ClearCoatCarPaint（normal 3×实锤）等 | 部分实现：仅 baseColor / normal 贴图的 scale；offset / rotation / texCoord 选集未做 |
| 13 | alpha MASK（alphaCutoff） | AlphaBlendModeTest | 未实现（只识别 `BLEND`，MASK 按不透明画） |
| 14 | TANGENT 顶点属性 | NormalTangentTest 双卡 | 未读顶点切线（shader 导数派生 TBN；顶点结构禁动，2026-12-04 用户拍板）；未立靶，是否达标未知 |
| 15 | OrbitCamera pivot-Y | BistroInterior | 未做 |

不追：Bistro 路径追踪画质（raster 定性口径已有）；多节点实例化（2026-11-27
证伪撤销——mesh_io visitNode 有完整场景图遍历，glb 本体即单球）。

推进序：M-IBL（1-4）→ M-EXT0（5+6+7）→ M-EXT1（8+9）→ M-EXT2（10）→
M-GEO0（11-14）。「做完」口径见本节开头「方法口径修订」：官方代码跑起来 + 代码对齐，
图只作辅助验收；qual 卡在代码对齐通过后才升级标注。
