# align-ref — Babylon 官方参考抓取 / 分量 dump / 分区对拍工具

> 来源：M-IBL2 ToyCar 对齐（2026-11-28 ~ 11-30）期间在 `.workbuddy/tmp/babylon_harness` 临时搭起来的工作集，
> 2026-11-30 入库为**正本**。方法论见 `docs/ALIGNMENT-PLAYBOOK.md`，流程与坑见
> `docs/TOYCAR-SCREENSHOT-PIPELINE.md`。本目录只放工具，**不放资产/截图**（见下）。

## 1. 这是什么

用 Babylon.js 9.38（官方 glTF 参考 viewer 的引擎）加一个最小 harness 加载 ToyCar，通过 CDP 驱动 Edge：

- 拍官方基准图（`--dbg 0`）与任意 `debugMode` 分量图；
- 直读官方运行时材质/相机/纹理矩阵/中间缓冲（`dump_*.py`）；
- 自定义探针材质通道（`harness.html?probe=N`：UV / NdotV / 世界法线 / 切线 / normal map texel / 活性自检）；
- 和我方渲染做七区亮度比值 + 并排对比图（`compare.py` / `make_compare_img.py`）。

## 2. 快速开始

```bash
# ① 准备资产（大文件不随仓库；见 manifest.json）
python tools/align-ref/prepare_assets.py

# ② 起本地 HTTP（必须保持在跑；另开一个终端/后台）
cd tools/align-ref
python -m http.server 8747 --bind 127.0.0.1

# ③ 抓官方基准（960x540，Camera002）
python shot_ref.py

# ④ 抓分量图 / 探针 / 时序稳态
python shot_dbg3.py 41            # 单个 debugMode
python shot_all.py                # dbg 套图（DBG_LIST 见文件头）
python shot_probe.py              # 自定义探针通道（MODES 见文件头）
python shot_timeseries.py         # 0.3/1/3/6s 连拍判稳态

# ⑤ 对拍
python compare.py <ours.png> [official.png]
python make_compare_img.py <ours.png> [official.png] [tag]
```

依赖：Python 3.10+、`pillow`、`numpy`、Microsoft Edge；CDP 客户端来自
`browser-automation-cdp` 技能（默认 `%USERPROFILE%\.workbuddy\skills\browser-automation-cdp\scripts`，
可用 `CDP_SKILL_DIR` 覆盖）。

## 3. 资产与许可（**不随仓库分发**）

| 文件 | 来源 | 许可 | 获取 |
|---|---|---|---|
| `babylon.js` | babylonjs 9.38.0 | Apache-2.0 | `prepare_assets.py` 从 jsdelivr 下载 |
| `babylonjs.loaders.min.js` | babylonjs-loaders 9.38.0 | Apache-2.0 | 同上 |
| `ToyCar.glb` | Khronos glTF-Sample-Assets | CC0-1.0 | 从仓库 `assets/models/` 复制 |
| `babylon_studio.env` | Babylon.js 样例环境 | 上游资产条款（本地使用，不转分发） | 从仓库 `assets/env/` 复制 |

`manifest.json` 固定了每个文件的 sha256；`prepare_assets.py` 默认严格校验，不一致即退出 1
（`--no-verify` 可跳过）。`assets/`、输出 PNG/JSON 均被 `.gitignore` 排除。

## 4. 目录与输出约定

| 文件 | 用途 |
|---|---|
| `harness.html` | 最小 Babylon harness；`?dbg=N` / `?probe=N` / `?hideglass=1` / `?envzero=1` / `?tint=1|2` / `?reftest=1` / `?rtt960=1` / `?glasstint=white` / `?dumprefr=1` |
| `shot_ref.py` | 官方基准图 + 相机真实参数 dump（唯一对照标准） |
| `shot_dbg3.py` | 单个 `debugMode` 抓图；短等待版，避免长等待撞 effect 未就绪 |
| `shot_all.py` | dbg 套图；每张独立导航 + nonce 强刷 + 帧数/稳定期双闸 |
| `shot_probe.py` | 自定义探针材质（只挂 ToyCar/Fabric/Glass） |
| `dump_mat.py` / `dump_glass.py` / `dump_refr_uniforms.py` | 材质字段、玻璃/透射实参 |
| `dump_cube.py` / `dump_lut.py` / `dump_rtt.py` / `dump_rtt_layout.py` | 环境 cube 逐级 mip / BRDF LUT / RTT 内容与布局 |
| `dump_scene_state.py` / `dump_vertices.py` | 场景/相机状态、顶点数据 |
| `compare.py` | 七区**车体掩码**亮度比值（区域表在文件头 `REGIONS`） |
| `make_compare_img.py` | 并排对比图（框色：>15% 红 / 7~15% 绿 / <7% 蓝） |

输出默认落在本目录：`official-dbg<N>-960.png`、`official-probe<N>.png`、`dbg2-<N>.png`、
`car-cmp-<tag>-official.png` 等；全部被 `.gitignore` 排除。

## 5. 环境变量

| 变量 | 缺省 | 用途 |
|---|---|---|
| `NL_ROOT` | 本目录上两级 | 仓库根（找 `assets/models`、`assets/env`） |
| `NL_ALIGN_DIR` | 本目录 | harness/资产/输出目录；可指向本机临时副本 |
| `NL_EDGE` | `%ProgramFiles(x86)%\Microsoft\Edge\Application\msedge.exe` | 浏览器可执行文件 |
| `CDP_SKILL_DIR` | `%USERPROFILE%\.workbuddy\skills\browser-automation-cdp\scripts` | `cdp.py` 所在目录 |
| `NL_PROBE_MASK` | `assets/probe-normal.png` | 车体掩码；缺失时自动退化为无掩码均值（会打印 WARN） |
| `NL_OFFICIAL_REF` | `official-dbg0-960.png` | 默认官方基准图 |
| `NL_R22_BASELINE` | 空 | 风挡三图对比里的历史基线；不设则跳过该面板 |

端口：HTTP `8747`；CDP `9224`（shot_all）/`9226`（shot_ref、shot_dbg3）/`9225`/`9228`~`9237`（各 dump/探针）。
各脚本用自己的临时 profile，互不抢端口。

## 6. 口径红线（照 `docs/TOYCAR-SCREENSHOT-PIPELINE.md` 执行）

- 官方图必须 **960×540、dpr=1、Camera002、env-rot 0、`--sun 0`、黑背景**；`shot_ref.py` 会 dump 相机真值。
- 官方 `debugMode` 多数带 `DEBUGMODE_GAMMA`（pow 1/2.2），我方探针必须同域再比；线性裸输出会近黑。
- `DEBUGMODE` 是编译期 define：改 `debugMode` 后必须等 effect 重建 + 帧数稳定，否则拍到旧 shader。
- 材质字段改完**不要随手 `markAsDirty`**：会触发透射材质与 RTT 的 isReady 循环，页面停在 loading logo。
- **只认终色对拍**；分量探针只用于定位，不单独当验收依据。禁止用系数硬凑终色（对齐纪律 §6）。
- 本工具集是诊断流水线，**不是 CI**；不要把它接进回归默认路径。

## 7. 与临时副本的关系

`.workbuddy/tmp/babylon_harness/` 是 2026-11-30 之前的本机工作目录（未入库、可能被清理）。
本目录是入库正本；两边不自动同步。需要把本目录的改动带回临时目录时，手动复制并在
`docs/TOYCAR-SCREENSHOT-PIPELINE.md` 记录口径变化。
