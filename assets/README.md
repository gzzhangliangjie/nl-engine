# assets/ 布局

## 两个维度，不要混（2026-12-11 用户定稿）

| 维度 | 位置 | 内容 | git |
|---|---|---|---|
| **基线资源**（输入 / 对照物） | `assets/baseline_refs/` | 官方参考截图（Khronos 14 套）、bistro / cornell-box 参考图与场景文本、polyhaven 说明、kenney / poly-streetlight / ground kit、ambientCG 立面贴图 | **整目录忽略**（`/assets/baseline_refs/`） |
| **基线对比结果**（输出 / 我方产出） | `example/<版本>/` + `modules/test-framework/cases.json` | 我方渲染基线 PNG、用例卡、run.bat | 入库 |
| 运行期数据 | `assets/brdf/`、`assets/env/`、`assets/models/` | LUT（`lut_sheen_E.u8`、`babylon_ms_brdf.f32`）、HDR 环境、模型 | 入库 |

**资源是输入与对照物，结果是我们自己的产出**——不同维度，不放在同一目录，也不共用同一版本口径。

## 各目录职责

- `assets/models/` — 引擎/用例加载的模型
- `assets/env/` — IBL 环境图（LFS），`VENDOR.md` 记来源与许可
- `assets/brdf/` — BRDF / sheen LUT 与常量表，**运行期**由 `renderer/src/scene.cpp` 加载
- `assets/baseline_refs/` — 第三方**参考资源**，整目录忽略；新素材直接放进去，无需逐项规则
- `tools/align-ref/assets/` — 对齐取证资产（官方 viewer 包 / 官方源码树），由 `tools/align-ref/manifest.json` 钉版本拉取，整目录忽略

## 新增素材的判定

1. 运行期或测试直接消费的**我方数据**（LUT、模型、环境）→ `assets/{brdf,models,env}/`，入库；
2. 第三方**参考资源**（官方截图、参考渲染、kit、贴图）→ `assets/baseline_refs/`，不入库；
3. 只作对齐取证的官方包 → 走 `tools/align-ref/manifest.json`。

> `.gitignore` 只用**正向规则**，不用否定块——否定规则会误伤（新加目录静默不进仓库、漏放行扩展名、同行注释使整条规则失效）。
