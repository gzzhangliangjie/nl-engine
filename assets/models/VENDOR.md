# assets/models 外部参考资产

本目录部分 glTF 模型来自 Khronos **glTF-Sample-Assets**，仅用于回归的定性对照
（ref-m0），不再分发包完整资产集。入库文件：

| 文件 | 用途 | 许可 |
|---|---|---|
| `ToyCar.glb` | M-IBL2 / ref-m0 ToyCar | CC0-1.0 |
| `GlamVelvetSofa.glb` | ref-m0 sheen | CC-BY 4.0 |
| `ClearCoatCarPaint.glb` | ref-m0 clearcoat | CC0-1.0 |
| `IridescenceSuzanne.glb` | ref-m0 iridescence | CC0-1.0 |
| `AttenuationTest.glb` | ref-m0 transmission/attenuation | CC-BY 4.0 |

来源：<https://github.com/KhronosGroup/glTF-Sample-Assets>（具体 license 以
`modules/test-framework/cases.json` 各卡的 `license` 字段为准）。

## 未入库的大体积资产（本地前置）

| 文件 | 用途 | 许可 | 说明 |
|---|---|---|---|
| `BistroExterior.glb`（~124 MB） | ref-b0 白模定性对照 | CC-BY 4.0（NVIDIA ORCA Bistro） | 单文件超过 GitHub 100 MB 限制，**本地保留、不入库**；fresh clone 需按 `docs/REF-ASSETS-PLAN.md` 的 M-REF2 流程自行生成/放置 |
| `BistroInterior.glb`（~36 MB） | 未接卡（OrbitCamera pivot-Y 挂账） | 同上 | 本地保留、不入库 |

`ref-b0/bistroexterior` 在本机可跑；缺少 `BistroExterior.glb` 的环境该卡会失败，
这是资产前置缺失，不是渲染回归。

## 广州城 / terrain 程序化大资产（2026-11-30 迁出）

**正本 = `E:/UE_STUDY_2026/gz-drive/assets/`**（gz-drive 本地仓 `6424dc4`，用户拍板
「资产挪到 gz-drive 不要在引擎这里保留大资产」）。54 文件 / 3.73GB：

- `city_gz_{core,core_lm,full,full_lm}`：glb + `.nmesh` 全 lod 链 + origin sidecar
- `terrain_gz(_vg)`：glb + `.nmesh` 全 lod 链 + origin sidecar

nl-engine 侧同日 `git rm` + `.gitignore` 锚 + `filter-repo` 清史（GitHub 100MB 硬闸
曾拒收整段 push）。**本机前置**：回归卡 `ng1`（dag/pulling-city/lm-pairing）与
`asg-m2`（asg2on/asg2off）的 args 已改指 gz-drive 绝对路径——fresh clone 上这几卡
会因资产缺失失败，属资产前置缺失，不是渲染回归。`dongta.glb`（61MB，<100MB 硬闸）
暂留本仓供 `example/cg2-m0/city.scene.engine` 消费（场景 loader 只支持 assets/ 相对
路径，`scene.cpp:1358`）；`Car05.glb` / `NightCar.glb`（各 66MB，非城资产、
night-demo/p9v1 卡在用）同口径暂留。

## 其他

- `assets/thirdparty/thirdparty/baseline_refs/refs/gltf-sample-assets/*/glTF-Binary/` 是下载缓存，
  实际模型在 `assets/models/`，不入库。
- 参考截图（refImage）仍在 `assets/thirdparty/thirdparty/baseline_refs/refs/gltf-sample-assets/*/`，
  属于 CC0/CC-BY 资产，按 `cases.json` 引用。
