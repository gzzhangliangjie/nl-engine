# assets/ 布局（2026-12-11 归位）

> 来源：用户要求「第三方内容汇总到一起，然后统一 ignore」。做法 = **入库的第三方素材迁到引擎自有目录**，
> **下载镜像/缓存单根化并整根忽略**，不再在 `.gitignore` 里按套件打补丁。

## 目录职责

| 目录 | 放什么 | git |
|---|---|---|
| `assets/models/` | 引擎/用例直接加载的模型（含第三方 CC0 车/树等 kit 的消费副本见 `baseline_refs/kits/`） | 入库 |
| `assets/env/` | IBL 环境图（HDR 走 LFS），附 `VENDOR.md` 溯源 | 入库 |
| `assets/brdf/` | BRDF / sheen 等 LUT 与相关常量表（**运行期**由 `renderer/src/scene.cpp` 加载） | 入库 |
| `assets/refs/` | 对拍**参考图与权威文本**（Khronos 样例官方截图、bistro/cornell 参考渲染、cornell-box 场景文本、polyhaven 说明） | 入库 |
| `assets/baseline_refs/baseline_refs/kits/` | city-tools / 游戏侧消费的第三方 kit（kenney 树/车、poly-streetlight、ground） | 入库 |
| `assets/baseline_refs/textures/` | 测试与工具消费的第三方贴图（ambientCG 立面 tier1~3） | 入库 |
| `assets/thirdparty/` | **下载镜像单根**：样例 glb 副本、上游 zip、派生诊断资产等可重下内容 | **整根忽略**（`.gitignore: /assets/thirdparty/`） |
| `tools/align-ref/assets/` | 对齐取证资产（官方 viewer 包 / 官方源码树 / env），由 `tools/align-ref/manifest.json` 钉版本拉取 | 整根忽略（该目录自带 `.gitignore`） |

## 规则

1. **新增第三方素材**：先判断是否被代码/用例消费。
   - 消费 → 放上表对应自有目录，**随提交入库**，并在同目录 `VENDOR.md` 记来源/许可/哈希；
   - 只是下载缓存或一次性原料 → 放 `assets/thirdparty/_dl/<套件>/`，不入库。
2. **禁止**在 `.gitignore` 里为单个套件添加例外规则——要么整根 `assets/thirdparty/`，要么放进自有目录。
3. 迁移资产时同步改所有引用点：`modules/test-framework/cases.json` 与对应 `gen_*_case.py`、
   `scripts/city2engine.py` / `city2nanite.py` / `ground_landcover.py`、`tools/package.py` 的许可汇总根。
4. 许可汇总：`tools/package.py::collect_thirdparty_notices` 扫描 `thirdparty/` + `assets/{kits,textures,refs}/`，
   新目录入库时若含 LICENSE 会被自动收进 `THIRD-PARTY-NOTICES.txt`。
