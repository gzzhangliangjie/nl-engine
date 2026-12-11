# M-IBL 环境光轨（IBL + 天空盒背景）计划

> 2026-11-27 立项。起因：Khronos 官方参考截图（如 ClearCoatCarPaint 红色车漆球）
> = glTF Sample Viewer + "Wide Street" HDR 环境光渲染；我们引擎无 IBL，定性对照
> 只能到「颜色/形状」层。用户拍板：**直接推 B 路线（渲染对齐优先）**。

## 已拍板架构判定（开工闸 2026-11-27，AskUserQuestion 留痕）

| 判定 | 拍板 | 备选与代价 |
|---|---|---|
| 环境管线形态 | **equirect 2D 全程**：HDR 直传 2D 纹理，shader 内 equirect 采样；prefilter = equirect roughness mip 链（compute 生成） | GPU 转 cubemap（UE/Filament 同款）：极区无伪影但多一步 cube 转换+6 face 管理，工程量 ~2 倍。equirect 极区有拉伸伪影，qual 定性对照可接受 |
| BRDF LUT 来源 | **启动时 GPU 生成**：512² RG16F（Karis split-sum 积分，一次性 compute ~1ms） | 离线烘焙 raw 入库：多一份二进制资产+生成脚本，改积分公式要重烘焙 |

## 惯例直接定的（非拍板项）

- HDR 解码：自写 RGBE（Radiance .hdr）解码 ~80 行 stdlib——引擎无现成 HDR loader
  （KTX2 是 KTX 专用；mesh_io 系不适用）。RGBE → float3 线性 → RGBA16F 纹理。
- 绑定槽位：per-entry 纪律（t1 先例）。psMain 调用图新增 env 贴图组；t7 shadowMap
  是 psScene 调用图（同一文件另一入口），slangc 按入口 dead-strip，互不见面。
- 旗标：`--env <hdr路径>`，缺省空 = 全链保形（bytes 基线零漂硬要求）。
  parseArgs 走独立 for 预扫（**else-if 链已顶 MSVC C1061 上限**——M10 教训）。
- 资源：Poly Haven `wide_street_01` 4K HDR（CC0，作者 Sergej Majboroda）→
  `assets/env/wide_street_01_4k.hdr` 入库 + `assets/thirdparty/baseline_refs/refs/polyhaven/VENDOR.md`。
- 透传路径：viewer `--env` → Options → runNormal 建 Scene 后调
  `Scene::initEnvironment(device, path)`（initModel 之后），不进 FrameParams
  （避免 160B SceneConstants / bytes 基线面）；每帧开关走 Scene 成员 bool。

## 管线设计（equirect 路线）

```
wide_street_01_4k.hdr (RGBE)
  │  CPU 解码（env_hdr.cpp: RGBE→f32 线性 RGB）
  ▼
envEquirect_  RGBA16F 2D（2048×1024，4K 下采样——IBL 频宽不需要 4K）
  │  csIblPrefilter（compute，mip 级 r∈{0.0..1.0} GGX 重要性采样）
  ▼
envPrefilter_ RGBA16F 2D 带 mip 链（6 级；shadePbr 按 roughness 采样级）
  │  csIblBrdfLut（compute 512²，Karis 积分）
  ▼
brdfLut_  RG16F 2D（split-sum 查表）
  │
  ├─ 背景：env_bg.slang（vsEnvBg/psEnvBg，全屏大三角 + invVP 射线 → equirect 采样）
  │        复用 sky_bg.slang 骨架（z=0.0 过清屏深度、144B volatile CB 惯例）
  └─ 着色：shadePbr 追加 IBL 项（旗标门控）
       diffuse: irradiance（prefilter mip 最底层近似）× cDiff
       specular: prefilteredColor(roughness) × brdfLut(NdV, roughness) × F
```

- 背景与几何共享 envEquirect_/envPrefilter_ 资源；`--env` 开 = 背景画 equirect
  （替代 clear color），`--env` 关 = 现状 clear color 逐字节保形。
- tone map：IBL 输出可 >1.0，pbr 分支加曝光/Reinhard 门槛（旗标内；默认路径
  pow 1/2.2 不动）。ACES 完整版挂账 M-IBL1 视效果拍板。

## 里程碑拆分

- **M-IBL0**：HDR loader + env 资源建链（equirect/prefilter/LUT 三纹理 +
  双 compute）+ 背景通道 + shadePbr IBL 项 + viewer `--env` 旗标。
  验收：`--env assets/env/wide_street_01_4k.hdr --shading pbr` 探针图对照
  ClearCoatCarPaint 官方截图定性并排；无 `--env` 全量 bytes 零漂（m0.7+s7.2）。
- **M-IBL1**：ref-m0 卡接 `--env` 重拍 qual 基线；ClearCoatCarPaint 卡升级标注
  （factor 烘贴图修复 + IBL 对照）；tone map 终选。
- **M-IBL2**（挂账）：CAM 表 --env 化 + 材质扩展轨衔接（见 REF-ASSETS-PLAN 差距清单）。

## 差距清单交叉引用

还原标杆效果的全量差距清单（Tier1 全局层 / Tier2 材质扩展 / Tier3 几何基建）
固化为 `docs/REF-ASSETS-PLAN.md`「官方渲染对齐差距清单」节，M-IBL 只覆盖
Tier1（1~4）。Tier2/3 走 M-EXT0/1/2 + M-GEO0，另立项。

## 消费证据（开工闸读本里程碑点名文件，2026-11-27）

- `renderer/shaders/model.slang`：shadePbr 全文（253-302）/ b1 LightConstants
  布局（54-65）/ psMain mode 分支（430-442）/ textured mode-0 保形注释（412-428）
- `renderer/shaders/sky_bg.slang`：全文（背景通道骨架 = 本轨复用源）
- `renderer/src/scene.cpp`：per-prim init（340-498）/ toonRamp 纹理创建先例
  （135-180）/ drawSkyBg 调用点（13317-13345）/ writeResolveConstants（9527+）/
  per-batch b1 写入（14089-14119）/ ECS 白模烘 factor 惯例（11766-11777）
- `renderer/src/scene.hpp`：skyBg 成员块（1252-1260，成员声明范式）
- `CMakeLists.txt`：shader 入口注册表（770-910，_ENTRIES_* + elseif 链 + DEPENDS）
- `renderer/src/renderer.cpp`：kArtifacts（41-45，新产物登记硬闸）
- `core/src/mesh_io.cpp`：visitNode 场景图遍历（339-413，多节点证伪结论）
