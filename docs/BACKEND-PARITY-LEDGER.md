# BACKEND-PARITY-LEDGER.md — 双后端像素差异台账

> **用途**：集中记录 **同一用例在 DX12 与 Vulkan 两个后端之间**的像素差异（「跨后端一致性」问题）。
> 与「对齐官方」的差异分开记账：官方口径差异见 `docs/EXT0/EXT1-*-DIFFS.md` 与
> `docs/ALIGNMENT-PLAYBOOK.md`；本文档只回答「同一份代码、同一份资产，两个后端画出来一样吗」。
>
> **纪律来源**：`AGENTS.md`「代码开发与双后端纪律」第 2 条——两后端结果必须落 `bytes` / `near` / `FAIL`
> 三档之一并附证据，禁止笼统写「一致」。
>
> **维护约定**：新发现随手追加一条；每条必须带 ①复现命令 ②证据数字 ③已排除项 ④未定位项 ⑤下一步与触发条件。
> 状态四态：`未定位` / `已定位待修` / `已修` / `接受为既存`（接受必须写理由与判据）。
>
> **全局事实（2026-12-11 抽样，必须先读）**：`example/*/` 下 325 对 `*-dx12.png` / `*-vulkan.png` 基线中，
> **41 对像素差 >1000、144 对 >100（中位数 69）**。即：PBR/IBL/后处理类用例的跨后端差异是
> **既存长期现象**，`bytes/near` 闸门从未覆盖这些卡（它们各自按后端维护基线，回归只做「本后端 vs 本后端基线」）。
> 因此本文档第一条不是「新回归」，而是**给这个长期未记账的类补上条目与判据**。
>
> **不在本台账范围**：材质贴图「重复占槽 / 每 prim 建 dummy」属容量与扩展性问题，
> 独立条目为 **`docs/MATERIAL-SLOT-DEDUP.md`（SLOT-1，2026-12-11 已落码）**，不要与本台账混记。

---

## BP-1 glTF PBR + env IBL 路径：DX12 / Vulkan 像素差异

| 项 | 内容 |
|---|---|
| 登记时间 | 2026-12-11（M-EXT1 收口回归时发现） |
| 状态 | **未定位**（范围已切到 env-IBL → PBR 着色；根因待查） |
| 触发场景 | `--shading pbr` + `--env <hdr>` 的 glTF 资产（有/无扩展材质均复现） |
| 影响用例 | `ref-m0/anisotropybarnlamp`（qual 档）；`ref-m0/iridescencesuzanne`（已提交基线对 17,696 px）；同路径既存卡 `ibl-done/toycar-align`（43,411 px / maxΔ170）、`ibl-done/toycar-gltf`（9,772 px / maxΔ169） |
| 严重度 | 按 AGENTS 阈值 = `FAIL`（>2 像素且 >1/255）；但上述卡均无 near/bytes 判据，回归不会红 |
| 本轮归属 | M-EXT1（A6 clearcoat 法线落码后的收口回归）；**不是 A6 引入**，见「四、与既有基线的关系」 |

### 一、现象（本卡实测）

用例卡 `ref-m0/anisotropybarnlamp`（`--no-hud`、1055×1202、`--shading pbr --tonemap aces --sun 0 --env neutral_lowres.hdr`）：

| 指标 | DX12 vs Vulkan |
|---|---|
| 任意差异像素（regression `crossBackend`） | **106,723 px**，maxΔ **95/255** |
| 阈值化差异（>2/255） | **78,013 px** |
| 大差异（>30/255） | 190 px（>60 仅 2 px） |
| 空间分布 | 灯体金属区；背景四角 ≈0；`--no-hud` 故无 HUD 参与 |
| 对齐 bbox（官方活基准） | 双后端均 `dx=1 dy=1` PASS（几何/相机一致） |

典型点位（`(x,y) DX12 → VK`）：`(762,789) [51,44,41] → [146,130,122]`、`(570,460) [123,93,79] → [194,163,146]`；
中心列剖面多数金属点 VK 比 DX12 亮 20~30/255，方向**不稳定**（既有变亮也有变暗），排除单一增益。

### 二、复现命令

```bash
# DX12（Vulkan 把 build/DX12 换成 build/VULKAN、输出名改 -vk 即可）
cd /e/UE_STUDY_2026/nl-engine
./build/DX12/viewer.exe --screenshot build/regression/bp1-dx12.png \
  --frames 8 --no-hud --size 1055x1202 --cull back --shading pbr --tonemap aces \
  --env-rot 90 --sun 0 \
  --cam-direct -0.009214535,-0.057677381,0.697997275,-0.009214535,-0.057677381,0.113268159,45 \
  --env E:/UE_STUDY_2026/nl-engine/assets/env/neutral_lowres.hdr \
  --model AnisotropyBarnLamp.glb
```

出图后按 `modules/test-framework/regression.py` 的 `compare_pixels` 口径统计即可（>2/255 像素数、maxΔ）。

### 三、判别实验（证据链，全部同机、同卡参、只换一个变量）

| # | 变量 | 差异 >2/255 | maxΔ | 结论 |
|---|---|---|---|---|
| 1 | `--shading normal`（几何/相机） | **0** | 1 | 几何、相机、投影、导数基双后端一致 |
| 2 | `--shading textured`（baseColor） | 850 | 22 | 贴图采样有小差（mip/滤波档），但量级不足以解释 PBR 差 |
| 3 | `--shading pbr` + env + sun0（本卡回归同参） | 78,013 | 95 | 差异主体在 PBR 着色 |
| 4 | `--shading pbr` + env + sun1 | 71,994 | 96 | 加太阳灯不改变量级 → 差异集中在 IBL 项 |
| 5 | `--shading pbr` + sun1、**无 env** | 1,989 | 75 | 去掉 IBL 后剩 ~2k px（各向异性/BRDF 次要项） |
| 6 | MetalRoughSpheres（无 aniso/clearcoat）+ env | 47,960 | 31 | **与扩展材质无关**，是通用 PBR+IBL 路径 |
| 7 | MetalRoughSpheres + env，yaw45 | 45,608 | 47 | 差异不随视角显著放大 |
| 8 | 高频能量（灯体区 Laplacian） | DX12 4.95 / VK 4.50 | — | 两图锐度同档，**不是 mip 链差一级的模糊差** |
| 9 | 整数像素位移扫描（±1） | 最佳在 (0,0) | — | **不是整像素偏移** |

### 四、与既有基线的关系（证明不是本轮引入）

- `example/ref-m0/iridescencesuzanne-dx12/-vulkan.png`（**2026-12-05**，M-EXT1 #9 交付时落盘）：
  17,696 px >2/255、maxΔ 54 —— 差异在 A6（2026-12-11 工作区改动）之前就存在。
- `example/ibl-done/toycar-align-*`：43,411 px、maxΔ 170；`toycar-gltf-*`：9,772 px、maxΔ 169
  （卡参均为 `--shading pbr --sun 0 --env`）。
- 全库抽样：325 对基线中 41 对 >1000 px、144 对 >100 px（见文档头「全局事实」）。
- 为什么一直没被发现：
  ① 这些卡是 `validation:"qualitative"`（只与外部官方图定性对照 + 对齐 bbox），不做字节 near/bytes；
  ② 回归的交叉对照只进「信息档」，且 `modules/test-framework/regression.py:678` **硬编码**了
     「HUD 文本差异属预期」——对 `--no-hud` 卡属**误标**，106k 的差异被这句话盖过去；
  ③ 每张卡的基线是**按后端各自维护**的，回归判据是「本后端 vs 本后端基线」，天然不比较跨后端。

### 五、已排除 / 未定位

**已排除**（有上表证据）：
- 几何、相机、投影（#1）；整像素偏移（#9）；mip 链整体模糊档（#8）；
- 扩展材质特性（#6 无 aniso/clearcoat 的 MRS 同样复现）；
- 本轮 A6 改动引入（#四，12-05 基线已存在同类差异）。

**未定位**（候选，按可信度排序）：
1. **env 预滤波 atlas 内容**：DX12 / Vulkan 各跑一遍 `csIblPrefilterGgx / csIblLambertian` 后，
   atlas texel 是否逐位一致（未验证；需要一个 atlas dump/diff 工具）。
2. **IBL 采样 LOD / 滤波**：`pbr_shade.slangh:187-188 / 784 / 876 / 1040` 的 `SampleLevel` 与
   `g_sampler`（`setAllFilters(true)` + `setMaxAnisotropy(4)`，`renderer/src/scene.cpp:1316-1325`）
   在两后端的 LOD 取整/各向异性实现差异（#2/#5 的小差支持，但不足以解释 #3 的量级）。
3. **atlas 读取路径的特殊行为**（3×2 面排布 + `dirToCubeAtlasUv` + 线性采样跨面）在两后端的差异。

### 六、下一步（需拍板，不在本条目内自行改）

1. **先钉判据**：给 `ref-m0` 的 PBR+env 卡补一条 `near`（或专用 `parity`）判据，否则此类问题永远裸奔。
   *代价*：按当前实测，PBR 卡的 near 判据一开就会红（含 `toycar-align` 等既存卡），
   须同时决定阈值/豁免口径 —— 属纪律层，需用户拍板。
2. **再定根因**：在 `tools/` 补一个 atlas dump/diff 工具（按 R7 走既有工具目录，不写临时脚本），
   对同一 env 在两后端 dump GGX/Lambert atlas 做逐 texel 比较，先切断「atlas 内容 vs 采样」。
3. **工具侧小修**：`regression.py:678` 的「HUD 文本差异属预期」应在 `--no-hud` 卡上停用或带条件，
   避免再次误标（纯文本/判据层改动，不动渲染）。

**触发条件**：ref-m0 或 ibl-done 任一新卡进入 `near/bytes` 闸；或 PBR 对齐轮再次被跨后端差异干扰时立即启动第 2 步。

---

## 附录 A 既存跨后端差异分布（2026-12-11 抽样）

统计口径：`example/*/<case>-dx12.png` 与同名 `-vulkan.png` 逐像素 maxΔ；样本 325 对。

| 分位 | >2/255 像素数 |
|---|---|
| 中位数 | 69 |
| ≥100 的卡 | 144 对 |
| ≥1000 的卡 | 41 对 |
| 最大（除全屏级） | `ibl-done/toycar-align` 43,411 px / maxΔ170 |

> 说明：全屏级差异（如 `froxe-sh-on` 100% 像素、maxΔ42）属后处理/体积雾等其它类，未归入 BP-1；
> 若后续需要按「差异大类」分别立条目，以本文档追加 BP-2、BP-3…。

## 附录 B 相关文件

- 用例卡：`modules/test-framework/cases.json`（`ref-m0/anisotropybarnlamp`、`ref-m0/iridescencesuzanne`、
  `ibl-done/toycar-align`、`ibl-done/toycar-gltf`）
- 采样器与材质绑定：`renderer/src/scene.cpp:1316-1325`、`renderer/src/scene_material.cpp:82-95`
- PBR/IBL 采样：`renderer/shaders/pbr_shade.slangh:187-188, 784, 876, 1040`
- 回归工具：`modules/test-framework/regression.py`（`compare_pixels`、`crossBackend`、`:678` 措辞）
- 既有证据图：`build/regression/barnlamp-dx12-vk-diff.png`（左 DX12 / 中 VK / 右 3× 放大差值，构建产物不入库）
