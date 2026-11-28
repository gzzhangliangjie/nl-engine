# IBL 效果对齐复盘：踩坑记录 + 标准流程（M-IBL0，2026-11-28）

> 目标：nl-engine 渲染结果对齐官方 glTF-Sample-Renderer（ClearCoatCarPaint.glb + wide_street_01_4k.hdr）。
> 现象：渲染球大面积白带/过曝，GPU irradiance 爆 11×（CPU 复刻 0.239 vs GPU 1.757）。
> 结果：白带消除，形态与官方一致；残余亮度差异待收（IBL 强度/环境旋转）。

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

### 2. 手写 cube atlas 采样缺主轴透视除法（独立 bug）
- **坑**：硬件 cube sampler 自带 `s_t/s_c` 透视除法；手写 atlas 采样
  （`sampleCubeAtlas`/`dirToCubeAtlasUv`）六 face 分支都要补 `uv /= dir.<主轴>`，
  漏了 = 系统性采样错位。
- **修法**：六分支逐一补齐；修复后 lod0 积分 0.214 ≈ CPU 复刻 0.239。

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
- 日志：`.workbuddy/memory/2026-11-28.md`。
