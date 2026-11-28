# modules/test-framework — 渲染验收测试框架

> 2026-11-27 用户拍板「做个 modules 把测试框架整理到独立的目录」
>（起因：测试脚本不应与 tools/ 其他功能性脚本混放；后续加新用例类型
> 也要有独立落点）。**纯 Python 验收框架，无 C++，不进 CMake 构建链**
>（顶层 CMake 的 NL_ALL_MODULES 是显式清单，非 GLOB，新增目录零影响）。

## 目录内容

| 文件 | 职责 | 原位置（2026-11-27 迁移前） |
|---|---|---|
| `regression.py` | 回归执行器：双后端 × cases.json 用例，字节级比对基线 | `tools/regression.py` |
| `reshoot_cases.py` | 基线重拍 | `tools/reshoot_cases.py` |
| `showcase/server.py` | 展示台服务 + `--check` 验收闸 | `tools/showcase/server.py` |
| `showcase/rebuild.py` | 历史标签快照重建 | `tools/showcase/rebuild.py` |
| `cases.json` | 用例登记表（唯一数据源，179 版本卡） | `example/cases.json` |
| `showcase/{app.js,index.html,style.css,start.bat}` | 展示台前端/启动器 | `tools/showcase/` |
| `check-bat-encoding.py` | bat 编码门禁（UTF-8 无 BOM + CRLF，回归事前检查） | `tools/check-bat-encoding.py` |
| `gen_ref_cases.py` | Khronos glTF 套件用例卡生成（ref-m0） | — |
| `gen_cornell_case.py` | Cornell Box 用例卡生成（ref-c0，Cube.glb+场景 JSON 程序化） | — |

## 路径约定（迁移后）

- 登记表随迁：`cases.json` 现位于本目录；基线 PNG 仍留 `example/<版本>/`（引擎产物快照，与版本绑定）
  ——框架是代码，数据跟用例产物留原地，server.py `--check` 口径不变。
- 共享门闸 `tools/tree_gate.py` / `tools/wt_gate.py` **留在 tools/**
  （它们是跨树安全基建，不是测试框架）；本目录脚本经
  `ROOT/tools` 加入 sys.path 引用。
- 调用入口（新）：`python modules/test-framework/regression.py --only <版本>[/用例]`、
  `python modules/test-framework/showcase/server.py --check`。
- hooks（NL-OPS-GATE）按 basename 匹配（`regression.py` / `reshoot_cases.py`），
  搬目录不影响闸效，hooks 零改动。
- `tools/wt_pool.py` close gate 硬编码已改指新路径。

## 留档

历史文档（docs/ 下 107 个 md）里的旧路径是当时记录，不回改；以本表为准。
AGENTS.md 的活指令已全部改指新路径（2026-11-27）。
