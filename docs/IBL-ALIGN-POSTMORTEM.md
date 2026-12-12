# IBL 效果对齐复盘：踩坑记录 + 标准流程（M-IBL0，2026-11-28）

> 目标：nl-engine 渲染结果对齐官方 glTF-Sample-Renderer（ClearCoatCarPaint.glb + wide_street_01_4k.hdr）。
> 现象：渲染球大面积白带/过曝，GPU irradiance 爆 11×（CPU 复刻 0.239 vs GPU 1.757）。
> 结果：白带消除，形态与官方一致；残余亮度差异待收（IBL 强度/环境旋转）。
>
> **时效声明（2026-11-30 补）**：本文是 M-IBL0 阶段（11-28）的复盘，部分结论已被后续 M-IBL2 修订
> （sheen albedoScaling、折射源、AO 作用域、emissive 解码等）。引用前先核对 `docs/s5/UE-DIFFS.md`
> D-IBL-1/2 与 2026-11-29/30 日志；本文保留历史原文，不逐条改写。

## 一、踩坑记录（按烧钱排序）

### 1. volatile CB 版本错位（主犯，白带直接来源）
- **坑**：bake 链（panorama→cube→box 链→GGX→Lambert→LUT）全部 dispatch 共享一个
  volatile `prefilterCb_`（maxVersions=16），链中 18 次 `writeBuffer` 推版本、
  9 次 dispatch 消费——dispatch 读到的是**别的级**的参数。
- **证据**：RGBA16F 编码探针实测 GPU 内部 face/fl/sx/sy 全乱；lod=0 对照积分
  与正常 lod 版结果发散。
- **修法**：per-dispatch 独立 volatile CB（`bakeCb_[1+9+kIblMipLevels+1]`，
  maxVersions=2），bake command list 开头一次性写齐全部参数（每 CB 仅 1 次
  writeBuffer），四处 BindingSet 各绑各的。
- **附带坑**：新建 volatile CB 的 desc 忘设 `maxVersions` → NVRHI 拒收
  （`IblLutCB maxVersions = 0`），重构搬运代码时丢字段是高发区。

### 2. 手写 cube atlas 采样缺主轴透视除法（独立 bug；⚠ 处方已被 2026-12-13 勘误）
- **坑**：硬件 cube sampler 自带 `s_t/s_c` 透视除法；手写 atlas 采样
  （`sampleCubeAtlas`/`dirToCubeAtlasUv`）六 face 分支都要补主轴透视除法，
  漏了 = 系统性采样错位。
- **修法**：六分支逐一补齐；修复后 lod0 积分 0.214 ≈ CPU 复刻 0.239。
- **⚠ 勘误（2026-12-13，A22 复盘）**：上文「`uv /= dir.<主轴>`」的处方**是错的、
  且正是 A22 回归的直接配方**——除数必须取**绝对值 `|主轴|`**（`ax/ay/az`），
  不能除带符号的 `dir.x/y/z`：uv 分子已经把面内符号折进表达式（如 −X 面为
  `(dir.z, dir.y)`），再除带符号主轴会让负号把 u、v 同时翻转发号 = **整面 180°
  旋转读取**。正轴面（+X/+Y/+Z）完好、负轴面（−X/−Y/−Z）全错，恰好对「均值类
  校验」隐形（面均值是旋转不变量）。11-29 前后按本节旧处方把 pbr_shade 的
  family-1 分支补上 signed 除法，即埋下 A22（详见下文坑 12）。

### 3. face 公式碰撞（写读两侧必须互逆且双射）
- **坑**：写侧 4 处（panToCube/downsample/GGX/Lambert）用 `face = col + 2*row`，
  3×2 atlas 正确双射是 `col + 3*row`。col+2*row 使 (2,0)/(0,1) 碰撞、face 5
  永不写入——mip0 图像里太阳出现两次是铁证。
- **教训**：**读侧公式对 ≠ 写侧公式对**，两端必须逐一对拍；「误判纠偏」本身
  也可能错，图像证据 > 公式推演。

### 4. dump 基建自身不可信（误导最久的一条）
- **坑 A**：NVRHI `copyTexture` 是**单 subresource** 拷贝，`TextureSlice()` =
  mip0——staging 声明 10 mip 只拷了 mip0，mip1+ 读回的是未初始化显存
  （「cube-mip1 太阳消失」「pf-mip1+ max=1.0」全是假象，GPU box 链没坏）。
- **坑 B**：**src mip>0 的 copyTexture（`TextureSlice{m}`）= DX12 device removed**
  （11-27 已踩、11-28 二次实锤）。mip1+ 数据不可经 copyTexture 回读；
  链路完整性验证改走 shader 探针（lod0 对照积分）。
- **教训**：**先自证 dump 工具正确，再信 dump 读数**。用垃圾数据算相关系数
  （哪怕 0.80）全是噪音，能推出任何结论。

### 5. 探针编码精度
- **坑**：8bit PNG 承载 HDR 内部值，直接线性或简单 log 编码精度崩坏，
  读数无意义。
- **修法**：lod=0 对照积分方案（GPU 内多算一路积分，编码成 Reinhard 可逆值
  存通道）> 任何事后解码；解码脚本（`build/decode_diag.py`）留存复用。

### 6. 零散坑
- HDR Radiance 解码指数是 `2^(e-136)`（写成 e-128 偏大 256×；引擎
  `env_hdr.cpp` 本来就对，CPU 复刻脚本别自己另写一套）。
- slang 前端：`float4(float3, float)` 构造报错 → 逐成员赋值绕过；
  也没有 3 参 `max(a,b,c)` → 嵌套 `max(a, max(b, c))`。
- `dxc -dumpbin` 反汇编输出空 → 死路，别恋战；编码探针直读更快。
- CB 尺寸以 `dxc -dumpbin` 为准的老规矩仍然有效（小于声明 = 静默读 0）。

## 一·补、第二轮 ToyCar.glb 对齐官方的新坑（2026-11-28）

> 场景：ToyCar.glb（车漆 clearcoat + 红布 sheen + 车窗 transmission）对齐官方
> glTF-Sample-Renderer（Wide_Street）。第一轮 IBL 烘焙链已修，本轮补材质扩展 gap。

### 7. glTF 节点 TRS 组合：M = T·R·S，不能只把 scale 乘对角线
- **坑**：mesh_io 原实现把 scale 只乘 `m[0]/m[5]/m[10]`（对角缩放），遇到
  带 rotation 的节点就把旋转与缩放拆开算。ToyCar 三节点 `rotation=[0.707,0,0,0.707]`
  + `scale=1e-4`，结果车与红布被拉成薄片，怎么调相机都不对。
- **修法**：按规范先组旋转矩阵再逐列乘 scale（`M = T·R·S`），顶点烘变换后
  几何恢复。
- **教训**：几何形态不对先看节点矩阵组合顺序，别在 IBL/材质上调参数背锅。

### 8. writeTexture 第 5 参是 rowPitch（每行字节数），不是总字节
- **坑**：clearcoat 遮罩上传把 `ccWidth*ccHeight*4`（整张 4MB）传作 rowPitch，
  NVRHI staging 按 1024 行×4MB 算 → 越界 segfault（viewer rc=139）。
- **修法**：传单行字节 `prim.ccWidth*4u`，与既有 baseColor/MR 上传同款口径。
- **教训**：`writeTexture(slice,mip,data,rowPitch)` 的 rowPitch 是 stride，
  传总量会假装「每行 4MB」——图像类上传错参先看这里。

### 9. 懒建纹理必须给 init 期绑定集留 dummy（transmissionBg_ 坑）
- **坑**：t10 `transmissionBg_` 在 `ensureRtTargets`（首帧懒建）才创建，但
  `Scene::init` 的 prim 绑定集更早创建 → t10 绑 null → NVRHI 拒收
  `Null resource bindings are not allowed for textures` /
  `createBindingSet failed for prim 0`（viewer rc=1 无图）。
- **修法**：加 1×1 RGBA32F `transmissionDummy_`，init 期绑它；
  `rebuildModelBindingSets()` helper 在两处换真句柄——`initEnvironment`（env 就绪，
  M-IBL0 老坑同款）与 `ensureRtTargets`（transmissionBg_ 真纹理刚建 / resize 重建）。
- **教训**：**凡懒建纹理进绑定集，init 期必须有同格式 dummy 占位**。NVRHI 对
  null SRV 是硬拒收（不同于「采样恒 0」），这条和 M-IBL0 的 IBL 纹理坑同源。

### 10. 蓝白车漆误判：先排除材质再锁定透射 gap
- **过程**：diag1 证明 baseColor 正确（非贴图错）；关 clearcoat 探针蓝像素
  18.4%→17.7%（非 clearcoat）；高分辨率 18.4%→15.8%（非 mip 平均化）。
  最终锁定 transmission gap——车窗缺透射 pass，背景没透进来才显蓝白。
- **教训**：「看起来像材质 bug」时先用诊断通道逐一排除，别在着色参数上打地鼠。

### 11. 环境路径与 viewer 参数两个小坑
- `--env` 必须用相对 assetDir 的完整路径 `assets/env/wide_street_01_4k.hdr`；
  裸文件名 → `failed to read HDR file` + deviceErrors=1（车暗/深蓝背景）。
- viewer 相机 `dist` 下限 0.45，默认 auto-fit 不会放近；对齐官方取景要显式
  `--dist 0.45 --yaw 28 --pitch 12 --size 1280x720`。

## 一·补二、A22 背景底座偏亮 ~9% 复盘（2026-12-13）

> 现象：AnisotropyBarnLamp 背景/暗地面被抬亮 +10.3（底带），TransmissionRoughnessTest
> 底座发白；根因 = **cube atlas 采样在三个负轴面（−X/−Y/−Z）整面 180° 旋转读取**
> （坑 2 的旧处方「除带符号主轴」被错误执行所致）。4 处修复
> （`env.slang` sampleCubeAtlas/dirToCubeAtlasUv + `pbr_shade.slangh`
> dirToCubeAtlasUv family-1/diagCubeAtlasUv，除数改 `|主轴|`）后：BarnLamp 背景
> RMS 8.42→1.25（比规格仿真理论值 2.55 还干净），透射场景全图 RMS ~3，
> 网格 IBL 同步受益（mesh 区 7.59→5.39）。

### 12. 「补透视除法」补成带符号除法 → 负轴面 180° 旋转（A22 根因）
- **坑**：坑 2 的修法被写成 `uv /= dir.x/y/z`（带符号）。负轴面分母为负 →
  u、v 同时翻转发号 = 整面 180° 旋转读取，半个球面的 IBL 采样全错。潜伏 ~2 周。
- **决定性证据（一次定位成功的检验）**：roughness=0 时 GGX 预滤波必须**逐 texel
  等于 cube-mip0 直拷**——dump pf-mip0 对比 cube-mip0：face 0/2/4 直拷
  （RMS≤0.001），face 1/3/5 = 纯 180° 旋转（RMS 0.0004~0.007，纯变换无其它差异）。
- **教训**：透视除法语义 = `s_t/s_ma, s_c/s_ma` 其中 **s_ma 取绝对值**（官方硬件
  sampler 的分子已含面内符号）。凡手写「方向→atlas uv」映射，先做 roughness=0
  直拷不变量检验再谈其它。

### 13. 为什么这个 bug 漏过了所有历史校验（校验盲区清单，下次开工先对照）
| 校验 | 盲区 |
|---|---|
| L0 六面对官方（均值差 0.1%） | 查的是**存储**（数据没错，错在读映射）；且**面均值是旋转不变量**——整面转 180° 均值不变 |
| cube 链 box 级联对拍（RMS≈0.000） | 还是存储自洽：dump 链 vs python 级联，采样函数不在这条路径 |
| pf vs 规格预滤波「kernel 无罪」 | **两边共用同一套自写映射公式**（python 移植了同款 signed 除法）——bug 与 bug 互相抵消；且只看全局 bias≈0，忽略 RMS 0.3+ 相对信号 1.0 是 30% 结构性偏差 |
| arbiter 规格≈官方（RMS 2.55） | 在 **lod2.4 重模糊**下测——旋转后重模糊几乎不变，**重模糊校验对映射误差是盲的**（同一 sim 在 lod1.4 下劣化到 8.39 才是真面目） |
| 屏幕级锐档特征对比 | 查的是特征位置非逐 texel 值；主亮特征恰在没坏的正轴面 |

- **铁律**：①**对拍两边绝不能共用同一套自写映射公式**——要验证「读」的逻辑，
  必须一边用独立不变量（直拷/已知变换），不是两边互相比；②**存储校验 ≠ 读取
  校验**，链路两端要分别证；③均值/总量类指标是旋转不变量，查方向映射错误必须
  逐 texel + 无模糊 + 旋转敏感。

### 14. 「Charlie 回归」误诊（假设先行烧掉半晚）
- **坑**：凭未提交 diff 里有 importanceSampleCharlie 就断定「GGX kernel 被误换」
  开修——实际改动落在 csIblPrefilter**Charlie**（sheen 用，本来就该用 Charlie），
  csIblPrefilterGgx 在 HEAD 里一直是官方实现。修了个不存在的 bug（已撤销），
  且 exe/截图无变化也没第一时间怀疑诊断本身。
- **教训**：改 kernel 前先 `git show HEAD:<file>` 核对**现状**与 git 历史；「修完
  输出零变化」本身是强证据 = 修的不是这个。

### 15. equirect「拍脑袋护栏」：无条件 downsampleRGB2x
- **坑**：1024×512 源被无条件砍到 512×256 再最近邻拉回 2048×1024——为 4K 设计
  的降采样护栏对低分辨率源是纯破坏（cube L0 峰值 88.69 → 应为 100.38）。
- **修法**：删除 downsampleRGB2x + 硬拉逻辑，按源尺寸（envEqW_/envEqH_）直传。
- **教训**：任何「先砍再拉」的预处理必须写明适用条件并按条件分支，不写条件 =
  全尺寸通吃的错误假设。

### 16. dump 旁路两连坑（csEnvMipCopy 直拷 kernel）
- **坑 A**：临时 CB 缺 `initialState` → NVRHI 状态跟踪报 `Unknown prior state`
  → **Device Removed**，map 全失败 + segfault，症状伪装成设备崩。
- **坑 B**：`copyTexture` src mip>0 = device removed（坑 4B 老结论）依旧成立；
  mip1+ 回读只能走 compute 直拷 kernel（新增 `csEnvMipCopy`，CMake `_ENTRIES_ENV`
  加 `csEnvMipCopy|csenvmipcopy|compute`；CMake 列表内**不能用 `//` 注释**）。
- **教训**：NVRHI 新建资源（尤其 CB）凡进 dispatch 就要给全 state 字段；dump
  mip 链的唯一可行路径 = compute 拷贝旁路（本仓库已可复用）。

### 17. stale obj ODR（DX12+VK 双双复发，全清解决）
- **坑**：scene.hpp 加成员（envEqW_/envEqH_）后增量重编 → TU 间 Scene 布局不一致
  → 连环段错误，**崩点伪装在 envBg PSO 创建（`a22ckB1 pre-createpso`）**，DX12 与
  VK 各犯一次（VK 侧 VK 全清后一次通过）。
- **修法**：`cmake --build <build> --target clean` 全清整编（DX12 521 TU / VK 963 TU）。
- **教训**：DEV-PITFALLS §2 铁律原样命中——改含成员的头文件必删全部 obj；
  「确定性崩 + 崩点漂移」的第一动作永远是全量重编，不是代码二分。另：
  `ninja -t clean` 静默失败（不在 PATH），用 cmake --build --target clean。


## 二、方法论教训（比 bug 本身更贵）

1. **先整体 review，一次列全差异清单，再动手**——打地鼠式「试一下改一下」
   烧掉多轮构建+探针成本，最后整体对拍官方源码一次看清全部差异。
2. **CPU 复刻链先行**：numpy 逐行复刻烘焙链（`build/lambert_cpu_check.py`）
   给出理论值，GPU 偏离多少一目了然，锚定排查方向。
3. **官方代码逐行抄**：本地部署官方 viewer（`build/gt-serve/`）拿真靶子；
   `_ref_ibl_sampler.js`/`_ref_ibl_filtering.frag` 存仓外对照。
4. **二分验证**：lod0 对照积分（绕过整条 mip 链）把问题域一分为二——
   「烘焙输入坏」还是「卷积坏」，一次实验锁半边。
5. **长命令一律后台 + 锚日志**（bg-last.log），通知驱动，不阻塞烧积分。

## 三、效果还原标准流程（下次直接照做）

> 本节流程仍然有效，不受文首时效声明影响。2026-12-11 起第 1 步「立靶」升格为硬闸
> （`AGENTS.md` 对齐纪律第 3 条段零 / 第 10 条）：官方代码没跑起来，不许进段一，更不许看图对拍。
> 操作细则见 `docs/ALIGNMENT-PLAYBOOK.md` 段零-A。

1. **立靶**：官方 viewer 本地部署 → 固定机位/环境截基准图（引擎侧
   `--yaw/--pivot/--dist` 对齐取景）。
2. **理论锚**：CPU 复刻整条烘焙链（HDR 解码→cube→box→卷积），落 `build/`
   可复用脚本，输出各中间级理论值。
3. **探针开路**：渲染 diag1（对照积分探针）+ `--dump-env`（mip0），
   GPU 内部值 vs 理论值逐级对拍；dump 读数先经 mip0 已知值（太阳位置/能量）
   自证。
4. **列全差异**：引擎实现 vs 官方源码逐行对照，一次列全清单（公式/绑定/CB/
   采样/编码），按根因排序，**不逐个试错**。
5. **一轮修完一轮验**：全部修复一次落码 → 后台重编 → 探针三判据
   （deviceErrors=0 / 对照积分收敛 / 太阳计数正确）→ 正式 PBR 渲染拼对比图。
6. **收尾**：还原 TEMP-DIAG 探针 → 重编复跑确认零像素漂移 → 清诊断中间产物
   （bin/diag png/旧构建日志）→ 提交 + 记日志。

## 四、产物清单

- 代码：`renderer/shaders/env.slang`（face 公式/透视除法/探针还原）、
  `renderer/shaders/model.slang`、`renderer/src/scene.cpp|hpp`（bakeCb_ 重构）。
- 工具：`build/lambert_cpu_check.py`（CPU 复刻）、`build/decode_diag.py`
  （探针解码）、`build/gt-serve/`（官方 viewer 本地部署 + CORS server）。
- 证据：`build/pbr-final-vs-official.png`（引擎 vs 官方）、
  `build/gt-wide-street.png`（官方基准）。

### 第二轮新增（ToyCar / gap #10 thin-wall 透射）
- 代码：`core/src/mesh_io.cpp|hpp`（TRS 组合 / texture_transform / sheen /
  clearcoat 遮罩 / transmission 提取）、`renderer/src/scene.cpp|hpp`
  （t9 遮罩 / t10 透射背景两趟绘制 / dummy 绑定集重建）、
  `renderer/shaders/model.slang`（sheen Charlie / cc 遮罩 / thin-wall 透射）。
- 工具：`build/make_toycar_compare.py`（引擎 vs 官方拼图）、
  `build/analyze_toycar.py`（语义色锚）、`build/scan_toycar_yaw.ps1`（yaw 扫描）。
- 证据：`build/gt-toycar-wide.png`（官方基准，Wide_Street）、
  `build/engine-toycar-trans.png`（修后引擎）、
  `build/toycar-trans-vs-official.png`（拼图）、
  `build/transmission-test.png`（TransmissionRoughnessTest 5 档 IOR 透射实证：
  球体透出背后棋盘格与标签，Smooth/Rough 粗糙度模糊差异正确）。
- 验收数：DX12 重编 rc=0 / SELFTEST 19/19 / 214 shader artifact；
  ToyCar 渲染 rc=0 deviceErrors=0；transmission pass 生效但 ToyCar 玻璃被
  红布遮挡，两版 diff 仅 101px（车顶小区域）——透射实证改由无遮挡的
  TransmissionRoughnessTest 完成。**volume + attenuation（IOR 体积吸收）未做**，
  gap #10 仅 thin-wall 部分闭合。
- 日志：`.workbuddy/memory/2026-11-28.md`。

### 第三轮集中 review 已自证事实（2026-11-28，对齐仍未收口）
- **官方基准图 `gt-toycar-wide.png` 是 1200×720 整页截图**：右侧 x≥800 是 UI
  控制面板，真实 3D 视口仅 x=0..800。此前把整图当渲染结果、用 x=340 等
  坐标采样，采到 UI/背景，导致"官方车顶色/红布色"一系列错误数值结论。
  正确口径：官方视口裁 `img[:, :800]`，与引擎 `--size 800x720` 对拍。
- **必须显式 `--shading pbr`**：viewer 默认 shading=0(textured)，走老
  `shade()`，所有 IBL 改动不生效。诊断/对拍漏传此旗标会得到"改了没变化"的
  假阴性。
- **HDR 逐像素同一张**：`build/gt-serve/wide_street_01_4k.hdr` 与
  `assets/env/wide_street_01_4k.hdr` sha256 相同（`f1588af2…`）、OpenCV
  maxdiff=0。环境数据源差异排除。
- **官方 tonemap 默认 NONE**：`GltfState.ToneMaps.LINEAR` 不是枚举成员，
  UI 初值 "None"；引擎 `--tonemap none` 对齐。`u_EnvIntensity` 默认 1。
- **LUT / PMREM 数据正常**：`lut-dump.bin`（RGBA32F 16MB）定点值合理
  （(0.5,1.0) 的 R≈0.448/B≈0.003）。dump 工具曾把 RGBA32F 当 RG32F/half
  读，报出 NaN/±65504 假异常，已修 `scene.cpp` 格式判定。
- **IG 采样函数口径**：`model.slang` 内 `dirToCubeAtlasUv` 带主轴透视
  除法（`uv/=dir.x|y|z`），与 `csIblPrefilterGgx` 写入映射互逆；
  `env.slang` 同名函数不带除法但未被 IBL 链调用。采样映射排除。
- **textures 同口径**：ToyCar baseColor=image2（均值 G 主导 [98,125,81]），
  MR=image3（G≈68 → rough≈0.27、B≈150 → metallic≈0.59），emissive=
  image1（87% 黑），clearcoat 遮罩=image7（53% 黑/46% 白）。材质输入排除。
- **相机距离口径**：官方 `fitDistanceToExtents` 用 `max(x,y)` 两轴，
  当前实现用 `max(x,y,z)`；但 ToyCar AABB span=(0.0734,0.0288,0.0740)，
  两口径距离差仅 0.7%（0.0887 vs 0.0893），**不是车大小 1.58× 差异根因**。
- **~~最终根因 = 相机方位差 180°~~（2026-11-28 晚二轮勘误：该结论错了一半）**：
  官方 UserCamera 原文（GltfSVApp.js:2437-2451）`setRotation(0,0)` → lookDirection=(0,0,-1)、
  `setDistanceFromTarget` → **eye = target + (0,0,dist)，相机在 +Z 侧看 -Z**。
  官方基准 `gt-viewport.png` 是车头正对（白大灯+镀铬格栅）→ ToyCar 车头朝 +Z。
  此前把 eye 改到 -Z 的依据（toycar-back180.png「深绿车头」）是把**车尾看成车头**了
  （尾灯红色误判为大灯）；fixres 系列图（+Z 侧，白大灯）才是与官方同方位。
  **正确机位 = `eye = center+(0,0,dist)`（已回退落码）。**
  车头视角下车身蓝黑≠方位错，而是 PMREM roughness 映射错（下条）+ 待查项；
  「--yaw 180 变绿」的真正含义是 env 旋转总差 180°，与 rotateEnvDir 转置疑云叠加
  （rotateEnvDir 现为官方 gl-matrix R_y 原文口径 `x'=c·x+s·z`，已逐行核对 bundle 417-456 行）。
- **PMREM per-mip roughness 映射错一级（2026-11-28 晚实锤，布料高光硬边根因）**：
  官方 IblSampler.js:263 `mipmapLevels = floor(log2(256))+1-4 = 5`，
  :384 per-mip `roughness = l/(mipmapLevels-1) = l/4`（mip0..4 → 0/0.25/0.5/0.75/1.0）；
  shader `lod = roughness*(u_MipCount-1) = roughness*4` 反解回来正好命中烘焙 mip。
  引擎此前用 `l/(kIblMipLevels-1) = l/5` → 同一 lod 采样到的烘焙 roughness 系统性偏小
  （最锐处 0.8 vs 官方 1.0）→ GGX/Charlie 环境反射全链偏锐，红布 satin 高光亮暗
  过渡生硬（用户实测点名）、车漆同样受累。**修法：GGX+Charlie 烘焙 CB 分母改
  `kIblMipLevels-2`（=官方 4）**。
- **官方 sheen 底色缩放（albedoSheenScaling）**：pbr.frag 初值 1.0，只在
  punctual 灯循环里用 SheenELUT 缩放（bundle 内嵌原文）；纯 IBL 场景恒 1.0。
  legacy 分支的 `1-maxSheen*(0.5+0.5*nv5)` 近似是自创口径，official 分支已改回 1.0。
- **诊断禁用固定坐标跨分辨率/跨版本比色**：官方基准 `gt-toycar-wide.png`
  是 1200×720 整页（右 400px 为 UI），真视口 800×720；车漆 x≈316-456。
  引擎车位置随相机方位/分辨率变，用官方坐标采引擎图会采到背景/玻璃，
  得出"F0 蓝主导"等假结论。改用部件 mask（metallic>0.5 定位车漆、
  R>1.3G 定位红布）配准才可靠。
- mode 12/13/14 临时诊断（f0 / pre / (metallic,rough,NdotV)）为一次性
  探针，收口前须从 `model.slang` 与 `main.cpp` kShadingCount/名字表移除。
- **★★★ 终极根因 = `officialIbl_` 缺省 0，官方 1:1 IBL 分支从未运行（2026-11-28 23:25 实锤）**：
  `scene.hpp` 缺省 `toneMapMode_=0`（官方口径）但 `officialIbl_=0.0f`/`envRotRad_=0.0f`，
  且 `setTonemap()`（唯一会把 officialIbl_ 置 1 的地方）**无任何调用者** →
  shadePbr 恒走 legacy 合成、环境旋转恒 0。此前三轮"对齐"全在 legacy 路径上空转。
  实锤证据链：
  1. diff 诊断图布面 (4,70,157) = **legacy d1=(baseColor.r, irr.r, pre.r) 三通道拼色**
     （G=irr.r≈0.27、B=pre.r≈0.61 全吻合），不是 official fDiff；
  2. final 布面 G/B≈0 且 F_diff 贡献不可见 = legacy `lerp(fDiffuse,pre,fresD)`；
  3. 硬边光斑（用户"油画感"）= **缺省直射太阳 2.5×weatherSunIntensity 的 GGX 镜面斑**
     ——官方 Sample-Viewer 缺省无 punctual 灯，引擎缺省却开着太阳；
     官方对齐拍图必须 `--sun 0`。
  修法（三处）：①`officialIbl_` 缺省改 1.0、`envRotRad_` 缺省改 +π/2（与 toneMapMode_=0 一致）；
  ②对齐拍图统一 `--sun 0`；③顺带修 LUT 占位上传残留 RG32F rowPitch（W×8→W×16、缓冲 ×2→×4）。
- **诊断方法论教训（本轮）**：diag 返回链阈值必须与 psMain 的 diagMode=1..8 映射
  对齐（mode7..14 各减 6），阈值写错会让 diag 全家桶返回同一张图/错位分量——
  改 diag 前先读 psMain 分发段原文。另有 LUT 数值健康≠链路健康：
  lut-dump.bin RGBA32F 无 NaN/负值（A(1,0)=1.0、Charlie(0.5,0.5)=0.32 全对），
  但 official 分支根本没跑，LUT 好坏与症状无关——先确认"跑的是哪条分支"再查数值。
- **★★★ 终极根因（修正版，2026-11-28 23:45 shader 热更探针实锤）**：上一条
  「officialIbl_ 缺省 0 + setTonemap 无调用者」的表述**有误**——真相是
  `viewer/main.cpp:3416` **无条件** `renderer->setTonemap(o.toneMapMode<0 ? 1 : ...)`，
  CLI `--tonemap` 缺省 -1 → 传 **mode=1（ACES_HILL 旧行为保形）** →
  `setTonemap` 内部 `officialIbl_=(mode==0)?1:0`、`envRotRad_=(mode==0)?π/2:0`
  把 hpp 缺省值**启动即覆盖为 0**。此前 grep 漏判「无调用者」是大小写之失
  （搜 setToneMapMode，实际叫 setTonemap）。
  **实证**：shader 临时探针 dm1 直出 CB 实况 → 布面像素 (0,255,127) 线性 =
  (tonemapP.z=0, envP.x=1, envP.y=1.0)——official 闸运行期确为 0，
  环境链路本身全健康。
  **修法（零波及）**：对齐拍图统一追加 `--tonemap none`（mode=0 → 官方
  Sample-Viewer 缺省口径：NONE tonemap + officialIbl 自动开 + envRot 90°）。
  **遗留待用户拍板**：viewer 全局缺省要不要从「-1→1 ACES」改为官方
  「-1→0 NONE」——改了 = 全部 example 基线重拍 + kStage bump 成本，本轮不动。
- **方法论沉淀**：①静态推演全通但行为不符时，优先做运行期探针（shader 直出
  CB 字段一张图定性，slang 改动 40s 重编即可验证）；②grep setter 名先 `grep -i`
  或全变体，大小写漏配 = 「无调用者」误判本轮直接发生；③同字节数多图 =
  多 mode 命中同一 return 分支（d2/d3 缺省黑），不是采样巧合。
