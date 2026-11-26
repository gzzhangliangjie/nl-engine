# LTC 表 — vendored 溯源与风险核查

> 本文件是 `AGENTS.md`「自研边界与第三方库选型闸」要求的溯源留档。升级版本时必须同步更新本文件。

| 项 | 值 |
|---|---|
| 库 | LTC 数值表 — Linearly Transformed Cosines（Heitz 2016 论文官方拟合产物） |
| 版本 | selfshadow/ltc_code master `31e5e96`（上游 6 tag，fit 结果同批；2026-11-26 浅克隆快照） |
| 上游 | https://github.com/selfshadow/ltc_code （论文作者 Stephen Hill 维护） |
| 获取方式 | `fit/results/ltc.inc` + `fit/results/ltc.h`（fitLTC.cpp 官方脚本产出）+ LICENSE 原文，三文件原样入库 |
| 许可证 | **BSD 式 + 论文引用条款**（LICENSE 原文随库入库）：再分发须保留版权声明并在作品中引用论文 *Real-Time Polygonal-Light Shading with Linearly Transformed Cosines*, Heitz/Dupuy/Hill/Neubelt, ACM TOG 35(4), 2016 |
| 形态 | 纯文本数值表（64×64 tabM mat33 + tabMagnitude float）+ C++ 采样参考（ltc.h） |
| 用途与消费点 | `renderer/shaders/ltc_lut.slangh`（由 `tools/ltc_gen.py` 解析 ltc.inc 生成的 float4 行数组头）供 `material.slang` LTC 面光源解析积分采样；参数化 = 官方口径 `t=sqrt(1-cosTheta)`, `a=sqrt(alpha)`，查表序 `tabM[a + t*size]`（a 最快） |
| 引入里程碑 | M-LTC0（P3 面光源提前，用户 2026-11-26 拍板） |

## 风险核查（选型闸逐条）

1. **许可兼容**：BSD 式 + 引用条款（非 copyleft，不传染）；引用义务以 VENDOR.md + shader 头注释落实。**已知风险如实记录**：MIT 无显式专利授权这一事实同样适用（本表无专利风险主张）。
2. **无厂商锁定**：论文作者维护的学术参考实现，无厂商 SDK 绑定。
3. **零构建期新依赖**：纯文本表 + 生成脚本（标准库 re），不联网、不编译上游 C++（fitLTC 需 glm/CImg，**未 vendor、未编译**——直接取官方已产出的 results 表，生成链闭环在 `tools/ltc_gen.py`）。
4. **溯源**：ltc.inc/ltc.h/LICENSE 三文件为上游原样拷贝（未改动）；生成脚本注释标明输入路径与许可证。
5. **边界不变**：不碰 nanite/lumen 主线；不 vendor bevy 的 `ltc.ktx2`（仅作数值正确性对照）。
