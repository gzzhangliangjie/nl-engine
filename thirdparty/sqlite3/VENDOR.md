# VENDOR.md — SQLite amalgamation

## 版本与来源

- 版本：**3.54.1**（2026-03-XX 上游发布；取官方当前稳定版）
- 上游：https://www.sqlite.org/download.html （2026/sqlite-amalgamation-3540100.zip）
- 入库子集：`sqlite3.c`（amalgamation）、`sqlite3.h`、`sqlite3ext.h`（扩展头，本仓暂不用，随包备查）
- 排除项：无（amalgamation 本就单文件）

## 许可证核查

- SQLite 源码自 2020-09-15（3.33.0）起进入 **Public Domain**（上游弃权声明：the author disclaims
  copyright, 任何人可任意使用）。无 copyleft、无专利条款、无署名义务。
- 与本项目 MIT 兼容性：**无冲突**（Public Domain 宽于 MIT）。选型硬闸逐条核对：
  开源 ✓ / 无使用风险 ✓ / 纯源码零构建期新依赖 ✓ / 不引入运行时 DLL ✓（静态编进 nl_sqlite3.lib）
- 上游对照件 `TEA`/`tcl` 等未入库。

## 用途与边界

- 消费者：GPF 移植的生涯数据库（nl-football 的 dbquery 层，7 表 schema）。
- 符号面隔离：`sqlite3_*` 类型/函数只允许出现在 `core/src/db/Db.cpp`（PIMPL，M-F1），
  公开头为 `nl/db/db.hpp`（零 sqlite 符号）。与 `physics/World.cpp` 挡 Jolt 头同款纪律。
- 编译口径：MSVC /W4 关闭 C4819 噪音由根 CMake 统一处理；未启用任何可选编译特性
  （FTS/RTree 等不用，保持默认配置以最小化符号面）。

## 升级流程

替换三个文件 → 更新本文件版本行 → `football-tools selftest`（db roundtrip 断言）+ ctest 全绿。
