# align-ref — 对齐取证正本：官方参考抓取 / 分量 dump / 分区对拍工具

> **任何对齐取证（抓官方图、dump 实参、取官方资产）都先来这里。** 先读本文复用现成脚本；库里确实没有的，
> 按本目录现有约定（环境变量、`CDPClient`、端口、输出约定）补一个脚本并登记进本文。
> **禁止在 `.workbuddy/tmp` 或别处写临时脚本**（AGENTS 对齐纪律第 12 条，会话级 hook R7 拦截）。
> 2026-12-11 立靶轮在 tmp 写了 5 个一次性脚本、连出三错才被点停——前车之鉴。
>
> 来源：M-IBL2 ToyCar 对齐（2026-11-28 ~ 11-30）期间临时搭起来的工作集（原在 `.workbuddy/tmp`，2026-12-11 已清空），
> 2026-11-30 入库为**正本**；2026-12-11 加入 Khronos 官方 viewer 这条线。方法论见 `docs/ALIGNMENT-PLAYBOOK.md`，
> 流程与坑见 `docs/TOYCAR-SCREENSHOT-PIPELINE.md`。本目录只放工具，**不放资产/截图**（见下）。

## 1. 这是什么

两条线，共用一套约定：

- **Khronos 官方 viewer**（钉死发布版的 glTF-Sample-Viewer，整包按 commit 取到本地，原样跑）：
  加载任意 Khronos 样例，按画布像素截官方活基准，dump 相机位姿 / lighting 实参（`shot_khronos.py`）——
  效果对齐「env + 镜头一致」三证里的②③（AGENTS 对齐纪律第 11 条）从它出。
- **ToyCar 对拍线**（M-IBL2 的参考实现）：用 Babylon.js 9.38 加一个最小 harness 加载 ToyCar，通过 CDP 驱动 Edge。
  Babylon.js 在这里只是被对照的参考实现的名字，不是引擎里的模式或家族：

- 拍官方基准图（`--dbg 0`）与任意 `debugMode` 分量图；
- 直读官方运行时材质/相机/纹理矩阵/中间缓冲（`dump_*.py`）；
- 自定义探针材质通道（`harness.html?probe=N`：UV / NdotV / 世界法线 / 切线 / normal map texel / 活性自检）；
- 和我方渲染做七区亮度比值 + 并排对比图（`compare.py` / `make_compare_img.py`）。

## 2. 快速开始

```bash
# ① 准备资产（大文件不随仓库；见 manifest.json；sha256 + 上游 git blob 双核对）
python tools/align-ref/prepare_assets.py

# ①' Khronos 官方 viewer 活基准（自带本地 HTTP 与请求拦截，不用另起服务）
python tools/align-ref/shot_khronos.py AnisotropyBarnLamp.glb khronos-barnlamp-1055x1202 1055 1202 "ACES Filmic Tone Mapping (Hill)"
#    → <前缀>.png（画布像素）+ <前缀>.json（cameraPose / lighting / canvas / envFetches / pageErrors）
# ①'' 多面斜机位（官方原生 URL 参数，第 6/7 位 = yaw/pitch 度数；0/0=缺省 fitView）：
python tools/align-ref/shot_khronos.py MultiUVTest.glb khronos-multiuv-oblique-960x540 960 540 "ACES Filmic Tone Mapping (Hill)" -36.6 17.5
#    官方 bundle 读 location.search 的 yaw/pitch/distance 调 userCamera.orbit()，位姿由官方 App 算；
#    dump 的 cameraPose.yaw/pitch 是弧度 rotAroundY/X（= -URL度数 * π/180）。模拟拖拽（旧 orbitPhi）在
#    headless 下位姿不落盘已废弃（2026-12-13）。

# ② 起本地 HTTP（ToyCar 对拍线用；必须保持在跑；另开一个终端/后台）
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
| `khronos-viewer/`（18 个文件） | Khronos glTF-Sample-Viewer 发布版 `docs/`：仓库 `glTF-Sample-Viewer-Release` @ `4d538748`（App `ff8138a7` ← 渲染库 `89790a0f`） | 见 `khronos-viewer/licenses.md` | `prepare_assets.py` 按 commit 从 jsdelivr 下载；每条带 `gitBlob` |
| `khronos-viewer/env/neutral.*` | 官方 App 实际加载的环境图：`glTF-Sample-Environments` 分支 `low_resolution_hdrs` @ `3a030b54` | CC-BY-4.0（2020 Amazon, LLC；原文 `.license`） | 从仓库 `assets/env/neutral_lowres.hdr` 复制（同一份字节） |

`manifest.json` 固定了每个文件的 sha256；`prepare_assets.py` 默认严格校验（带 `gitBlob` 的再核上游 git 对象），
不一致即退出 1（`--no-verify` 可跳过）。`assets/`、输出 PNG/JSON 均被 `.gitignore` 排除。

## 4. 目录与输出约定

| 文件 | 用途 |
|---|---|
| `shot_khronos.py` | **Khronos 官方 viewer** 活基准 + 相机位姿 / lighting 实参 dump；请求拦截、全新 profile、画布锁尺寸、稳态双拍、页面错误全记录（坑见文件头） |
| `harness.html` | 最小参考 harness（Babylon.js 9.38 加载 ToyCar）；`?dbg=N` / `?probe=N` / `?hideglass=1` / `?envzero=1` / `?tint=1|2` / `?reftest=1` / `?rtt960=1` / `?glasstint=white` / `?dumprefr=1` |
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

端口：HTTP `8747`；CDP `9224`（shot_all）/`9226`（shot_ref、shot_dbg3）/`9225`/`9228`~`9237`（各 dump/探针）/`9238`（shot_khronos）。
各脚本用自己的临时 profile，互不抢端口。

## 6. 口径红线（照 `docs/TOYCAR-SCREENSHOT-PIPELINE.md` 执行）

- 官方图必须 **960×540、dpr=1、Camera002、env-rot 0、`--sun 0`、黑背景**；`shot_ref.py` 会 dump 相机真值。
- 官方 `debugMode` 多数带 `DEBUGMODE_GAMMA`（pow 1/2.2），我方探针必须同域再比；线性裸输出会近黑。
- `DEBUGMODE` 是编译期 define：改 `debugMode` 后必须等 effect 重建 + 帧数稳定，否则拍到旧 shader。
- 材质字段改完**不要随手 `markAsDirty`**：会触发透射材质与 RTT 的 isReady 循环，页面停在 loading logo。
- **只认终色对拍**；分量探针只用于定位，不单独当验收依据。禁止用系数硬凑终色（对齐纪律 §6）。
- 本工具集是诊断流水线，**不是 CI**；不要把它接进回归默认路径。

## 7. 与临时目录的关系

**这里就是唯一的取证工作目录。** `.workbuddy/tmp/` 下不许写脚本（会话级 hook R7 拦截，AGENTS 对齐纪律第 12 条）；
2026-11-30 入库前的本机残留（`.workbuddy/tmp/babylon_harness/`）已于 2026-12-11 清空。
口径变化直接记进 `docs/TOYCAR-SCREENSHOT-PIPELINE.md` 或本文件。
