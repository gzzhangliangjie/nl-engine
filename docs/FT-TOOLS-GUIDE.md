# FT-TOOLS-GUIDE — 渲染特性开关层验收 harness 归档（M-FT0~FT3，2026-12-01）

> 数据源唯一：`modules/test-framework/cases.json`（版本卡 `ft-m0` / `ft-m1` / `ft-m2`）；
> 基线图在 `example/ft-m0|ft-m1|ft-m2/`；展示台 http://127.0.0.1:8787/ 回放。
> 本文件为 FT 线 harness 的使用与扩展口径（M-FT3 归档件）。

## 1. 运行时开关通道（无新 CLI）

所有 `r.*` 开关走同一条 console exec 路，**CLI 零新增分支**（C1061 红线）：

```
viewer.exe ... --console-exec "r.bloom 1"      # 运行时开
viewer.exe ... --console-exec "r.bloom 0"      # 运行时关
viewer.exe ... --console-exec "cvar.list"      # 全量清单
viewer.exe ... --console-exec "r.all 0"        # 群控（M-FT2，含 hiz/ibl）
```

生效机制：cvar 显式 set（`CVar::userSet()` 置位）→ 每帧 `applyRenderCvars(fp)` 覆写
FrameParams 对应字段 → 既有消费点 gate。**显式 set 恒覆写（值==缺省也算）**；从未
set 不覆写 = 缺省态 bytes 逐位零回归。

## 2. r.* 全量清单（M-FT0 注册 14 + M-FT2 追加 2）

| CVar | 缺省 | 关闭语义（关 = …） |
|---|---|---|
| r.bloom / r.godrays | false | 复合权重 0（IEEE 恒等 / 整段跳过） |
| r.ssr / r.gtao | false | 链一行不执行 / 变体回退 |
| r.froxel | false | 密度 0 → dispatch 全跳 |
| r.cityGi | false | 城市链不 ensure（`shouldCityGi` 集中裁决） |
| r.filterTemporal | false | **单帧清 history**（`temporalHistoryValid_` 失效 → 再开首帧重建） |
| r.filterSpatial / r.filterReject | false | shader g_flags 门控 pass-through |
| r.vsm | false | 经典 shadow 链回退 |
| r.hiz | **true** | 两遍剔除退化单遍（像素不变是设计预期） |
| r.mirror / r.pip | false | RTT pass 整跳（pip ON 需 M-GAME2 预设机位 RPC） |
| r.particles | false | instanced 批次不提交 |
| r.ibl | **true** | 环境光退缺省常数（`envP.x=0`，开侧需 `--env` 启动装载） |
| r.water | false | 水簇收缩：instance 数缩到网格簇数（**逐字节等价无水体**）；ON 需 `--water` 启动建链 |

## 3. 验收 harness 三件套（example/<tag>/ 自包含）

- `render_all.py`：断言矩阵驱动（base/ON/OFF shot × 双后端 + md5/expectLog 断言）。
  组别：A=OFF==base 且 ON≠base；B=OFF≠base；E=ON==CLI 同参等价；P=OFF==base（设计
  预期）+ 机械信号（hiz 剔除计数 `occluded 10 of 34 → 0 of 40`）。
- `run.bat`（CRLF + ASCII）：`run.bat` 出图 / `run.bat verify` = `regression --only <tag>`。
- `register_cases.py`：cases.json 版本卡登记（**卡必须内嵌 args 数组**，漏了
  regression 自跑 viewer 无参启动 → 超时假 FAIL；路径用 `{root}` 相对形）。

扩展新开关时的验收仪器选择（仪器对准机制）：性能型开关用计数 log 断言、效果受场景
限制的开关用 CLI 等价 md5、群控冒烟场景必须带一个可见特性（FT1/FT2 实锤三条）。

## 4. 已知边界（如实挂账）

- `r.pip` / `r.water` / `r.ibl` 的 **ON 侧** CLI 不可达（分别需 M-GAME2 预设机位 RPC、
  `--water`/`--env` 启动期建链/装载）——differ 证明由既有 pip0 卡与 CLI 在环用例覆盖。
- weather/skyBg/toon 接线经 Q5 拍板（2026-12-01）**暂缓**（toon 是 shading 枚举族，
  跨管线语义需单独拍板）。
