# VENDOR.md — lut_sheen_E

| 项 | 值 |
|---|---|
| 来源 | KhronosGroup/glTF-Sample-Renderer `source/../assets/images/lut_sheen_E.png` |
| 上游 commit | `35f36a9a5469c6da73dc639fa3f013b11f8398d1`（main，浅克隆） |
| 许可证 | Apache-2.0（LICENSE 原文随目录入库） |
| 用途 | sheen albedo 压制 LUT：`albedoSheenScalingLUT(NdotV, sheenRoughness)`（material_info.glsl:454，pbr.frag:390 调用） |
| C++ 标准 | 不涉及（纯数据资产） |

## 入库子集与转换

- `lut_sheen_E.png`：上游原件（1024×1024、8-bit 调色板灰度），溯源用。
- `lut_sheen_E.u8`：运行时读取的原始灰度 blob = PNG 调色板灰度逐行原始字节
  （1024×1024 = kEnvLutSize，行 y = roughness=(y+0.5)/1024，列 x = NdotV=(x+0.5)/1024，
  与官方 GL R8 上传口径一致：PNG 首行 = v=0）。转换脚本仅解调色板 PNG，
  无插值无缩放。

## 排除项

- 官方仓其余全部内容（代码/贴图/模型）。

## 风险核查结论

- Apache-2.0 与本项目 MIT 兼容，允许商用/修改/再分发。
- 数据资产无代码执行面；运行时只读。
- 消费点：`renderer/src/scene.cpp`（ensureEnvResources 占位上传灌 brdfLut_.a）、
  `renderer/shaders/env.slang`（GGX/Charlie LUT 写出保留 .a）、
  `renderer/shaders/model.slang`（official 分支 sheenScale 官方公式）。
