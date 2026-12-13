# 效果对齐作业手册（ALIGNMENT-PLAYBOOK）

> 来源：M-IBL2 ToyCar 对齐（2026-11-28 ~ 11-30，约 1.6 万秒、40+ 轮）。本文把那一波**有效的流程**与
> **踩过的坑**固化成可复用清单，供后续任何"对齐官方渲染基准"的任务直接照做。
> 与既有文档的关系：四段式纪律见 AGENTS「对齐/复刻工作纪律」第 3 条；偏离留痕见 `docs/s5/UE-DIFFS.md`；
> 流程坑登记见 `docs/流程禁手台账.md`（本文只讲"怎么做对"）。

---

## 段零：立靶 + 基准管线自检（**每次开工第一件事**）

### 段零-0 还原对象开工确认制（2026-12-13 用户拍板，先于段零-A）

接到「还原下一个效果 / 看看这个为什么不一样」类指令后，**第一件事不是动手，是向用户复述还原对象并等确认**。复述必须包含四项：

| 项 | 内容 |
|---|---|
| ① 效果名 | 材质/扩展特征名（如 KHR_materials_transmission、anisotropy、clearcoat），不是我方内部编号 |
| ② 目标资产 | 具体 glb/卡名（如 TransmissionRoughnessTest.glb）+ 用户指的具体区域（如「底座」「背景」） |
| ③ 官方基准 | 用哪个跑起来的官方 viewer 出的活基准（`tools/align-ref/` 哪个脚本） |
| ④ 本次入口命令 | 出自 `docs/REF-M0-COMPARE-CMDS.md` / `example/ref-m0/cmp.bat` 的哪一条，禁现拼参数 |

用户确认「对，就是这个」之前，**禁**：跑任何渲染、改任何代码、建任何 sweep。用户没确认就动手 = 偷懒越闸，直接停。

案发（2026-12-12 A22 轮，红线级）：用户发的透射场景底座截图，连 3 轮当成 BarnLamp 灯泡场景在查（灯泡前一天已收口），被骂「我发的图是灯泡么」；此前还用 run.bat 骨架参数渲出错图烧一轮。根因 = 凭记忆/截图自行认定对象直接开工，无确认环节。工具面：错认场景后渲染参数也跟着错（见 `docs/REF-M0-COMPARE-CMDS.md` 头部警示）。

### 段零-A 立靶：先把官方代码跑起来（2026-12-11 用户纠正后补入）

对齐的对象是**跑起来的官方实现**，不是官方仓库里的静态截图。进段一之前必须先有下面四样，缺一不许往下走：

| 要有的东西 | 怎么拿 | 判据 |
|---|---|---|
| 官方代码的版本 | 钉死 commit（发布版对应的源码 commit / 子模块 pin），写进差异清单表头 | 之后所有「官方原文」都出自这个 commit |
| 跑起来的官方 viewer | **用 `tools/align-ref/` 里现成的脚本**（Khronos 官方 viewer = `shot_khronos.py`，ToyCar 参考实现 = `shot_ref.py`；先读该目录 README）。新目标库里没有 → 按该目录现有约定补一个脚本并登记 README。**不要另起炉灶、不要写临时脚本** | 能加载目标资产并出图；不走静态 `screenshot.png` |
| 同口径的活基准 | 同资产 / 同 env 文件 / 同 tonemap / 同视口，从跑起来的 viewer 现取 | 下方段零-B 五项自检全过 |
| 本地源码快照 | 按 commit 取到本地，逐文件核 blob 哈希 | 段一读的是它，不是网页摘要、不是记忆 |

**禁**在官方代码没跑起来时进入「看图对拍 / 分块量像素」：静态截图只能回答「像不像」，回答不了「该怎么写」。
案发（2026-12-11 BarnLamp 轮）：本地那份 viewer 是旧版、不支持 anisotropy，等于官方代码从未为该资产跑起来过，却直接进入了对图。

**取证脚本只用现成的（2026-12-11 用户拍板）**：抓图 / dump / 取数先读 `tools/align-ref/README.md` 复用；确实缺的按该目录
现有约定补进去并登记 README；**禁**在 `.workbuddy/tmp` 写临时脚本（会话级 hook R7 拦截）。拦替官方应答任何请求前，
先读消费它的那段官方源码定形状——案发：拦 `model-index.json` 回了 `{}`，官方 `populateDictionary` 是 `for...of` 遍历数组，
初始化崩在渲染器启动前（画布黑 300×150）。

### 段零-B 基准管线自检（2026-11-30 新增）

对齐的一切结论都建立在基准上。基准错了，后面全白做。**开工前必须验这五项**：

| 检查 | 怎么验 | 本波事故 |
|---|---|---|
| 视口 1:1 | canvas 缓冲尺寸 == CSS 尺寸 == 截图尺寸；`devicePixelRatio == 1` | 旧基准 CSS 978×549/dpr1.5，截图被重采样 |
| 真的画了场景 | 全图 mean > 20、非黑像素 > 20 万 | 有 3 张"基准图"其实是 Babylon loading logo |
| 相机 | 名字 + fov + fovMode 打日志；几何掩膜 bbox 对齐我方 ±1px | 曾用错 target（车漆区 \|diff\| 8→52） |
| 环境口径 | `environmentRotation=null` ⇒ 我方必须 `--env-rot 0` | 缺省 +90° 让整车高光错位 |
| 稳态 | 0.3/1/3/6 s 连拍，末两帧逐位相同 | 3 s 才收敛（loading→IBL 就绪） |

### 段零-C env + 镜头对齐（我方卡；**效果对比的前置，用户铁律**）

> 2026-12-04 用户提出「先保证 env 和镜头一致，这个是铁律」；2026-12-11 再犯后补入本节并上机械闸。
> 在本节三项打勾之前，不许产出、展示或比较任何「效果」图。

| 步 | 做什么 | 过的标准 |
|---|---|---|
| 1 env 文件 | 读官方 App 源码里的环境图加载地址（如 `src/main.js` 的 `environmentsBasePath`），钉下分支 commit，按树对象的 blob 哈希取回；我方 `assets/env/` 用**同一份字节**，登记 `VENDOR.md` | 两边文件 sha256 相同 |
| 2 官方实参 | 本地跑官方发布版，设到目标口径；从活的 App 里读出相机位姿与画布参数 | 有数值记录（目标点 / 距离 / yaw / pitch / fov / 画布宽高），不是推测 |
| 3 官方活基准 | 按画布像素尺寸、DPR=1 截官方画布 | 落盘为 PNG，记进卡 |
| 4 我方卡 | `--env` 指向同一份文件；相机用官方实参直给（`--cam-direct` 或等价）；tonemap / 曝光 / 环境旋转 / 视口照官方活状态抄；带 `expectLog: "shading: pbr"` | 参数逐项等于官方实参 |
| 5 验证 | `python modules/test-framework/check-alignment.py bbox <官方活基准.png> <我方.png>` 算掩膜 bbox | `dx ≤ 1` 且 `dy ≤ 1`；不过就回第 2 / 4 步，**禁**靠调 yaw / pitch / dist 扫到差不多 |
| 6 记录过闸 | 把 `alignment` 写进卡，`check-alignment.py --strict` 通过 | 回归预检放行，之后才进效果对比与段一 |

**Khronos 官方 viewer 机位换算（2026-12-13 MultiUVTest 实证，有源码依据非扫参）**：

- 官方发布版 bundle（`assets/index-*.js`）原生支持 URL `?yaw=&pitch=&distance=`（角度制），加载后调 `userCamera.orbit()`；多面斜机位**走这个 URL 正路**（`shot_khronos.py <model> <prefix> <w> <h> <tone> <yaw> <pitch>`），不要用模拟 mousedown/mousemove 拖拽（headless 下位姿不落盘，yaw/pitch 恒 0）。
- 官方 `getPose()` dump 的 `yaw=rotAroundY`、`pitch=rotAroundX` 都是**弧度**，且 `orbit()` 带负号：`rotAroundY = -urlYaw*π/180`、`rotAroundX = -urlPitch*π/180`。
- 我方 `OrbitCamera::setOrbit(yawDeg,pitchDeg)`：`yaw_=yawDeg*π/180`，`eye.y=distance*sin(pitch_)`（pitch 正=俯视）。
- **换算口径**：我方 `--yaw = -官方dump.yaw(弧度转度) = urlYaw`；我方 `--pitch = -官方dump.pitch(弧度转度) = urlPitch`（两侧符号都因官方 orbit 的负号而取反；先按此算，bbox 的 dx/dy 符号再验，不得为过闸手调）。
- bbox 报 `dx=0 / dy=108` 且肉眼官方俯视、我方仰视 = pitch 符号反了（依 `eye.y=dist*sin(pitch)` 判据修正，非扫参）；`dx=0` = yaw 已对齐。

**⚠ env 旋转口径不能跨 viewer 家族照搬（2026-12-13 MultiUVTest 实证，惨痛教训）**：

- 段零-B 第 4 条 `environmentRotation=null ⇒ 我方 --env-rot 0` 是 **Babylon 参考实现**的口径，**不适用 Khronos 官方 viewer**。
- Khronos `gltf_state.js:149-156`：`+Z = 90`、缺省 `environmentRotation: 90.0`；dump 里 `rotation: "+Z"` 即 **90°**，我方必须 `--env-rot 90`。
- 本轮把 `+Z` 误当 null 用了 `--env-rot 0`，三面颜色全偏暗（黄面 B -12 / 蓝面 R -7 / 灰顶 -14），avgΔ 22.6、Δ>30 数万像素；改回 `--env-rot 90` 后 avgΔ **1.94**、Δ>30 **0**、灰顶/背景 ≤1。
- 判据：dump 的 `rotation` 字符串按**该 viewer 源码枚举**查角度，不许用别家的 null→0 规则套。
- bbox ≤1px 只证**几何机位**对齐，不能证明 env/颜色口径对；bbox 通过后仍必须逐面取样核色，否则会出现「几何过了、颜色全错还报通过」（本轮踩）。

**⚠ cube-atlas 拼面采样必须面内 clamp（2026-12-13 MultiUVTest 竖线案）**：

- 症状：色块面出现一条贯穿整面的竖线，`--shading textured` 消失、PBR 出现，DX/VK 都有、确定性。
- 根因：3×2 cube atlas 直接 `Texture2D.SampleLevel(dirToCubeAtlasUv(d), lod)`，高 lod 下 bilinear 跨界渗进相邻无关 face；官方真 `samplerCube` 是面内 bilinear + 边缘 clamp（face 边界按方向连续），不跨面。
- 正解：`env.slang` 的 `bilinearCubeMip`/`sampleCubeAtlas`（`tex.Load` 4 tap 全 clamp 在本面 `[0,fsize-1]` + mip 间 trilinear），PBR 侧经 `cube_atlas.slangh` 复用同款（`pbr_shade.slangh:samplePrefilter` glTF 分支）；face 映射公式仍走 A22 的除 |主轴|。
- 判据：竖线两侧列剖面差值尖峰消失（`x=392` 从 +13 伪峰回到官方 +7 的正常 logo 过渡）。

机械闸（2026-12-11）：`regression.py` 预检调 `check-alignment.py --strict`，未对齐的效果卡拒跑（exit 2）；
出图后对带记录的卡复算「官方活基准 vs 本次产物」bbox，超差即 FAIL。逃生口 `NL_ALIGN_ALLOW=1` 仅限刻意主线操作。
卡的 `alignment` 记录格式（缺键 / 哈希不符 / bbox 超差都算没对齐）：

```json
"alignment": {
  "env": {"file": "assets/env/<名>.hdr", "sha256": "<64hex>",
           "official": {"url": "<官方加载地址>", "commit": "<40hex>", "blob": "<40hex>"}},
  "camera": {"source": "official-live",
             "pose": {"target": [x, y, z], "distance": d, "yaw": a, "pitch": b, "fov": f},
             "canvas": [w, h]},
  "official": {"app": "<40hex>", "renderer": "<40hex>", "release": "<40hex>"},
  "baseline": "example/<版本>/<名>-official.png",
  "parity": {"method": "<掩膜口径>", "satMin": 0.25, "dx": 0, "dy": 0}
}
```

`satMin` 是出图后复算用的饱和度阈值；`dx` / `dy` 为掩膜 bbox 两条边的最大偏移像素数。

掩膜口径按资产选（如铜面灯用「饱和度 > 阈值」取灯体），`method` 里写清楚，换人能复算。

---

## 段一～段四：抄源码（沿用 AGENTS 第 3 条，本波补两条经验）

1. **段一"清单是否完整"的判据**：对方主 shader 的**每个 include、每条 define 分支**都要在差异表里出现过。
   本波漏过 `invertNormalMapX`、`alphaG += AARoughnessFactors.y`、`AO 只作用 diffuse`，都是靠这条补回来的。
2. **段二禁止渲染**：抄代码不需要看效果。本波多次"改一处→渲染一次"的挤牙膏，把 40 轮耗在这里。
3. **段三验收前先做分块对比**（见下），不要整图 ratio 一把梭。

---

## 定位法：五步，从上到下（**本波最有效的方法论**）

> 核心原则：**先证明"每个像素采到的是什么"，再谈比值/系数。** 内容错了，任何系数都补不出来。

### 第 1 步：分块对比，找"对得上的部分"
把画面切成语义块（车漆/车灯/绒布/每个窗），逐块算比值。
- **本波关键**：左右窗 0.97~1.05 全对、只有前风挡 1.4~2.1× → 立刻推出**玻璃代码没错，错在"透过它看到的内容"**。
- 判据：同一材质/同一段代码的多个实例里，**只要有一个对得上**，问题就不在代码，在输入。

### 第 2 步：逐通道拟合 + **分桶看形态**
`official ≈ a·ours + b` 的 a/b **不能直接当结论**：
- 本波踩过：bumper 的 "a=0.976, b=+0.021" 被读成"均匀加性缺口"，实际按亮度分桶后是**随亮度增长的乘性差**
  （暗部 +0.006 / 亮部 +0.083）。
- 铁律：**先按亮度（或其它自变量）分桶看 Δ 的走向**，再决定是加性、乘性还是内容差。

### 第 3 步：分量探针（一次只留一项）
二分法：`color = finalRefr;` → 渲染；`color = finalRefr + fSpec;` → 再渲染。
本波正是靠这一步把前窗 100% 归到 `finalRefr`，进而归到 `t10`。

### 第 4 步：内容对拍（**段三之前必做**）
把中间缓冲按"线性直出"读出来，与同像素的真实场景/官方 RTT 逐值比。
- 本波决定性的三个数：`t10 副本 = 0.317`、`场景线性 = 0.080`、`官方 RTT = 0.065` ⇒ 副本错 4×。

### 第 5 步：源码/实参闭环
仍不通时，改读**运行时实际上传的 uniform/材质字段**（CDP `evaluate` 直读 `material.subSurface.*`、
`texture.getReflectionTextureMatrix()`）与**对方源码原文**，不要靠猜语义。

---

## 探针纪律（**本波 10 次假象全部源于违反此节**）

1. **先证编码**：往探针里塞常数（如 `return float4(0.2,0.2,0.2,1)`），看像素是 51（线性直出）还是 124（经 sRGB）。
   - 本波后果：把 sRGB 值当线性，得出"内饰亮 5×"、"t10 亮 4×"两个假结论，各烧掉数轮。
2. **先证量化下限**：8-bit 输出里 < 1/255 的值恒显示为 0。
   - 本波后果：`fCc≈0.0017` 被读成"clearcoat 完全没生效"，白查一轮。
3. **先证探针没被覆盖**：本 shader 里 `d1/d2/d3` 有内置赋值，早退探针要 `return` 而不是赋 `d1`。
4. **编译三验**：`rc == 0` **且** `grep -c error == 0` **且** `dxil mtime >= 源码 mtime`。
   - 本波后果：一次 `rc=127` 的编译失败让后续读数全来自旧 shader，得出一整串自相矛盾的数。
5. **一次只改一个探针**，探针与修复分开提交（探针绝不进 master）。

---

## 校验盲区纪律（2026-12-13 A22 补：cube atlas 负轴面 180° 旋转漏过全部历史校验）

> 本轮 cube atlas 负轴面 signed 除法 → 整面 180° 旋转读取（潜伏 ~2 周），逐条漏过
> 当时所有校验。详单见 `IBL-ALIGN-POSTMORTEM.md` 坑 13。以下为固化判据：

1. **对拍两边绝不能共用同一套自写映射公式**——python 规格实现移植了引擎同款
   错误映射，bug 与 bug 互相抵消，「一致」结论无效。验证「读」的逻辑，一边必须
   用**独立不变量**（直拷 / 已知变换），不是两边互相比。
2. **存储校验 ≠ 读取校验**：L0 内容对拍、box 级联对拍都只证「存的没错」，
   方向映射错误在读取路径上，这类校验天然查不到。
3. **均值/总量类指标是旋转不变量**：整面转 180° 面均值一个数都不变。查方向
   映射错误必须**逐 texel + 无模糊 + 旋转敏感**三条件齐备。
4. **重模糊校验对映射误差是盲的**：lod2.4 级模糊会把旋转差异洗平（本轮
   「规格≈官方 RMS 2.55」即此类）；映射类校验一律在锐档（lod≤1.4）下做。
5. **首检不变量**：凡手写「方向→atlas uv」映射，先做 **roughness=0 直拷检验**
   （预滤波输出必须逐 texel 等于 L0）+ 逐面变换扫描（id/rot180/flip），浮点噪声级
   RMS = 映射正确的唯一凭证。
6. **全局 bias≈0 ≠ 无罪**：结构性偏差（均值零 + 块状同号）要按面/按块看分布，
   只看全局均值会把 30% 级结构差误读成噪声（本轮「kernel 无罪」误判）。
7. **「修完输出零变化」= 修错了地方**：先怀疑诊断，不是构建链。改 kernel 前先
   `git show HEAD:<file>` 核对现状，别凭未提交 diff 里的关键词定罪。

---

## 常见根因族（按命中率排序，逐条给判别动作）

| 族 | 判别动作 | 本波实例 |
|---|---|---|
| **编码/色彩空间** | 塞常数判 gamma；查贴图 `gammaSpace`；查中间缓冲是不是线性 | `transmissionBg_` 存 gamma 值（前窗泛绿的**真因**）；`emissive` 贴图 `gammaSpace=false` 被二次解码 |
| **作用域/乘点** | 逐项打印该乘子的输入、看它是否被乘了两次 | AO 被同时乘 diffuse 与 specular（Babylon 只乘 diffuse）|
| **绑定/资源** | 同像素回读中间缓冲；确认绑定的是真纹理不是 1×1 dummy | 曾疑 t10 绑错，最终证明是编码问题 |
| **采样坐标** | 打印实际采到的 UV 与前缀；做平移搜索（dx=dy=0 才算没错） | 玻璃 `refractionMatrix` 实读等价 `(1−u,1−v)` |
| **口径参数** | 读对方源码 define 与运行期 uniform | `NORMALXYSCALE`、`LEGACY_SPECULAR_ENERGY_CONSERVATION`、`max 分量只用于折射` |

---

## 复刻清单模板（下一个对齐目标直接照填）

```
目标：______（官方哪个 viewer / 哪个版本 / 哪个 commit / 哪个场景）
段零-A 立靶：版本钉死[ ] 官方代码跑起来[ ] 同口径活基准[ ] 本地源码快照[ ]   ← 没跑起来不许往下
段零-B 基准自检：视口[ ] 非黑[ ] 相机[ ] 环境口径[ ] 稳态[ ]
段零-C env+镜头对齐：env 哈希一致[ ] 相机取官方实参[ ] bbox ≤1px[ ] alignment 记录过闸[ ]   ← 没过不许出效果对比图
段一 差异清单：对方主 shader 的 include/define 全覆盖[ ]（表：差异项 / 对方原文 / 我方现状）
段二 全量抄码（禁渲染）[ ]
段三 分块对比 → 逐通道拟合 → 分桶 → 分量探针 → 内容对拍[ ]
段四 残余逐项：每项必须落到"哪个乘子/哪份内容"，否则记录为已知偏离
交付：example/ 基线 + 台账（UE-DIFFS） + 探针清零 + 编译三验
```

---

## 底层加固清单（2026-11-30 补：从 M-IBL2 反推，按「不做下次必重演」排序）

> 本节列的是**基础设施层**缺口，不是某个 shader 的 bug：它们让同类问题反复发生、让每轮对齐都从零搭工具。
> 每项 = 本轮证据 / 底层缺口 / 建议落法 / 归属。**全部待拍板，未落码**；已有计划编号的只补证据，不另立项。

### 五个已核实的事实（行号以 2026-11-30 检出为准）

| 事实 | 证据 |
|---|---|
| 透射副本 `transmissionBg_` 是 **RGBA32F 但内容为 gamma 编码值**；格式不是问题，域才是 | 创建 `renderer/src/scene.cpp:5514-5527`；从已编码的 `hdrSceneColor_` 整张 copy `:15738-15746`；消费端临时解码 `renderer/shaders/model.slang:870-871` |
| **同一份副本还有第二个消费点，未解码**：legacy 合成在默认 ACES 路径下可达（不写 `--tonemap` → 1 → `officialIbl=0`）；该路径未解码，按同一副本 0.317 vs 0.080 推断仍亮约 4×（未单独出图） | `viewer/main.cpp:3464-3465`、`renderer/src/scene.cpp:484`、`model.slang:1034-1038` |
| **对齐验收没有进回归**：`cases.json` 里带 `--env` 的用例 0 条；M-IBL2 验收口径（`--env + --sun 0 + --tonemap none + --cam-direct`）无版本卡 | `modules/test-framework/cases.json`；`docs/PARAM-DEBT-SURVEY.md` K6 |
| **定性卡注记已过期**：`toycar` / `transmissionroughnesstest` 是 `validation: qualitative` 无基线，后者 note 仍写「transmission 扩展引擎未实现，退化为不透明」 | 同上两条用例的 `validation` / `note` 字段 |
| `projScale` 曾是写进两个「空槽」但 shader 零读取的死数据（2026-11-30 已删除） | 原写入 `scene.cpp:15632-15636`、`viewer/main.cpp:4958-4959`；当前 `git grep projScale` 仅余历史记录 |

### 清单

| # | 缺口 | 本轮代价 | 建议落法 | 归属 / 波及 |
|---|---|---|---|---|
| G0 | **验收图不进回归** | 0 条用例消费 IBL 链；全量回归对 IBL 没有任何约束力 | 补 M-IBL2 版本卡（官方口径 flags + `expectLog shading: pbr`）；旧 qualitative 卡保留定性 | PARAM-DEBT M2/K6；零像素 |
| G1 | **中间缓冲不能自描述地 dump** | t10 0.317 vs 场景线性 0.080，靠手改 shader 才读到；证据没有格式/域/编码头 | `--dump-rt <name>` 写 PNG/EXR + sidecar JSON（format/domain/encode/commit/frame） | 工具层；可挂 M-CS0 |
| G2 | **探针通道无稳定契约** | 10 次假象；`d1~d3` 被生产代码覆写；`mode 11` 死分支已于 2026-11-30 删除；d2/d3 保留号位但标记停用（无赋值，输出黑） | 名字表唯一来源=代码；统一 `diagEmit()` 出口（内部 gamma）；收口 `grep TEMP` 闸 | PARAM-DEBT C6/S6；零像素 |
| G3 | **参考抓取流水线已入库（2026-11-30）** | 正本 `tools/align-ref/`（shot/dump/compare + harness.html + manifest + prepare_assets）；`.workbuddy/tmp` 仅本机副本 | 资产不随仓库：`prepare_assets.py` 按 manifest 复制/下载并校验 sha256 | 已落地；零像素 |
| G4 | **分区对拍仍手工** | 五步法第 1~2 步靠临时脚本；`compare.py` 的七区写死 ToyCar | 区域表进 per-target JSON；输出逐块比值 + 亮度分桶 + 多实例拆分 | 工具层；零像素 |
| G5 | **材质事实无双端 dump** | emissive `gammaSpace=false`、AO 只作用 diffuse、sheen albedoScaling 全靠 CDP 手查 | 官方 `dump_mat.py` 入库 + 我方 `--dump-material` + `diff` | 工具层；零像素 |
| G6 | **透射 RTT 规格未建** | 官方 RTT 是 HALF_FLOAT + mipmap（`refractionAlphaG=alphaG` ⇒ LOD≈4.35），但该资产绑定回落 env cube，官方实际输出走 LOD 0 的 3D 分支；我方场景副本单 mip、LOD 恒 0，只支持薄壁 | 先补 RTT 规格（16F + mip 链 + 按 alphaG 取样）再谈粗糙玻璃折射 | 结构项；需对齐验收 |
| G7 | **采样器口径靠单例兜底** | 全 shader 只有 `g_sampler`（Wrap）；BRDF LUT 用纹素中心 clamp 绕开 v=1 混行 | 增 `g_samplerClamp` 专槽，LUT/透射用它；绑定表登记 | 小项；零像素 |
| G8 | **基准图/证据不自描述** | CSS 重采样、3 张实为 loading logo、env-rot +90° 对不上官方 0 | 截图 sidecar（args/commit/shader hash）；回归断言 sidecar | PARAM-DEBT K6 |
| G9 | **死槽位/死数据（已清）** | `projScale` 写而不读 → 2026-11-30 已删字段 + 写入（零像素） | — | 已完成 |
| G10 | **参数集语义挂在浮点开关上** | `g_iblChainP.x<0.5` 决定 AO 作用域；资产头错一个数就静默换语义 | 编译期 permutation 或专用整型槽（随 C4 合成合一） | PARAM-DEBT C4/D2；架构，待拍板 |

**落地顺序建议**：G0 最先（验收没有回归 = 后面所有改动都裸奔）；零像素组 G9 / G1 / G4 / G8 次之；G3 已于 2026-11-30 入库（`tools/align-ref/`，资产走 `prepare_assets.py`）；G6 / G10 随结构项（M-CS3 / C4）做，不单独立项。

> 与既有计划的关系：G1/G2/G8 与 `docs/COLORSPACE-PLAN.md` M-CS0~1 的工具体同源（可同批）；G6 是 M-CS3 线性化时顺带解决的消费者之一；G10 属于 C4「IBL 合成合一」，不为它单开模式。
> 文档入库状态（2026-11-30 收口轮复核）：`docs/COLORSPACE-PLAN.md`、`docs/PARAM-DEBT-SURVEY.md`、`docs/FEATURE-TOGGLES-PLAN*.md` 已于 `b75aa5a5` 入库（`git ls-files` 命中）；本条旧注记作废。

---

## 一句话总结

> **验证用分块与内容对拍，拟合只用来找方向；探针先证编码与量化；抄码段不看效果。**
