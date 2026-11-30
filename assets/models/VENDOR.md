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

## 其他

- `assets/thirdparty/gltf-sample-assets/Models/*/glTF-Binary/` 是下载缓存，
  实际模型在 `assets/models/`，不入库。
- 参考截图（refImage）仍在 `assets/thirdparty/gltf-sample-assets/Models/*/screenshot/`，
  属于 CC0/CC-BY 资产，按 `cases.json` 引用。
