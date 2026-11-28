# assets/thirdparty/gltf-sample-assets — Khronos glTF 正确性测试子集

- **来源**：https://github.com/KhronosGroup/glTF-Sample-Assets （main 分支，
  2026-11-27 经 gh-proxy/raw 拉取；拉取脚本 `tools/fetch_gltf_sample_assets.sh`
  可重跑，路径从各模型 README 动态解析）。
- **许可证**：子集内只收 **CC0 / CC-BY 4.0**；脚本对 README Legal 段
  grep NonCommercial 自动排除（选型硬闸）。逐模型许可见其 `README.md`
  「## Legal」段（随资产入库留档）。
- **用途**（M-REF0）：PBR 材质逐项正确性闸。每模型带 Khronos sample
  viewer 官方参考截图 `screenshot/screenshot.png` = 外部权威基线。
- **入库清单**（14 个，许可以各自 README 为准）：
  MetalRoughSpheres（metal/rough 网格）、ToyCar（clearcoat/sheen/透射）、
  ClearCoatCarPaint、IridescenceSuzanne（薄膜虹彩）、NormalTangentTest /
  NormalTangentMirrorTest（法线切线）、AlphaBlendModeTest（透明三模式）、
  MultiUVTest（多 UV set）、SpecularTest（KHR_materials_specular）、
  EnvironmentTest（IBL 一致性）、TransmissionRoughnessTest、
  AttenuationTest（体积衰减）、GlamVelvetSofa（sheen）、
  AnisotropyBarnLamp（各向异性）。
- **已知边界**：
  - EnvironmentTest 等个别模型只有多文件 glTF（无 glb），脚本会拉主
    .gltf 并标 PARTIAL，bin/贴图缺（转 nmesh 管线消费时再定）。
  - 基线图用 sample viewer 的 IBL HDR + 自家 tonemap；我们对照须下载
    对应 HDR 环境（glTF-Sample-Viewer 仓库）+ 相机位对齐，定性并排
    对照，不逐像素相等。
  - DamagedHelmet（贴图 CC-BY-NC）按硬闸排除，勿收。


## 入卡状态（2026-11-27，M-REF0 v2 全量入卡）

- v1 入卡 8：MetalRoughSpheres / AlphaBlendModeTest / MultiUVTest /
  NormalTangentTest / NormalTangentMirrorTest / SpecularTest /
  TransmissionRoughnessTest / AnisotropyBarnLamp（cases.json `ref-m0`）。
- v2 解禁 5（2026-11-27 引擎能力落地，全部 13 模型入卡）：
  GlamVelvetSofa / AttenuationTest / ClearCoatCarPaint / IridescenceSuzanne
  （白模兜底：无 base color texture 走 baseColorFactor × 1×1 白纹理，
  `renderer/src/scene.cpp` 硬闸已拆）+ ToyCar（assetSphere 自适应取景：
  球心 pivot + 球径 dist，`viewer/main.cpp` runNormal Normal 无 --dist 生效）。
  定性退化（sheen/attenuation/clearcoat/iridescence 扩展引擎未实现）在
  CAM 表 gap 字段与卡 note 记录。
  详见 `docs/REF-ASSETS-PLAN.md` M-REF0 节与 `modules/test-framework/gen_ref_cases.py`
  CAM 表。
