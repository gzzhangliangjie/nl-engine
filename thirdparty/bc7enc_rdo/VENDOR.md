# bc7enc_rdo vendored（M-TOOL0，2026-11-27）

## 溯源

| item | value |
|---|---|
| 上游 | https://github.com/richgel999/bc7enc_rdo |
| 版本 | commit `e6990bc11829c072d9f9e37296f3335072aab4e4`（2021-12-26，Carrot thirdparty 同款快照） |
| 许可证 | MIT（bc7enc / rgbcx 主体）；`bc7e.ispc` 为 Apache-2.0（BinomialLLC）——**本仓未入库** |
| C++ 标准 | C++11 起（只用 std 头），MSVC 14.38 / C++17 编译通过 |
| 消费方 | `modules/bake-bc7/`（M-TOOL0 BC7 离线烘焙 CLI） |

## 入库子集

- `bc7enc.h` / `bc7enc.cpp` —— BC7 编码器（128bit block，mode 1/6/7 全支持，自足无依赖）
- `LICENSE`（MIT 原文）
- `README.md`（上游原文，口径参照）

## 排除项

- `bc7e.ispc` + `ispc.exe`：ISPC 编译器依赖（零构建期新依赖铁律），BC7E 仅是同上游的更快 ispc 变体，非必需
- `rgbcx.*`：BC1-5 编码器（本里程碑只做 BC7；后续需要再按选型闸补）
- `bc7decomp*`：解码器（烘焙 CLI 不需要）
- `lodepng.*` / `ert.*` / `miniz.h` / `utils.*` / `test.cpp` / DDS 工具链：上游 demo/CLI 自用，本仓输入解码走既有 vendored `thirdparty/stb`（stb_image）

## 用法口径（M-TOOL0）

- `bc7enc_compress_block_init()` 每进程一次（头文件注明必须，否则伪影）
- `bc7enc_compress_block_params_init()` 后改用 `*_init_linear_weights`（RGB 等权、非感知域）——输入是原始 8bit 字节（sRGB 数据按字节值编码，GPU 端按 sRGB 采样），线性等权可预测且确定性
- RDO（率失真优化后处理）**未启用**：M-TOOL0 只要求正确 .ktx2；RDO 依赖 LZ 熵模型，触发才开（见 ABSORB-PLAN tools 轨批注）
- 确定性：单线程、参数全显式——同输入逐字节同输出（自闭环 `nl::core::ktx2::parse` 校验）
