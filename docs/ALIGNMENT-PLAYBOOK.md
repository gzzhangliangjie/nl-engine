# 效果对齐作业手册（ALIGNMENT-PLAYBOOK）

> 来源：M-IBL2 ToyCar 对齐（2026-11-28 ~ 11-30，约 1.6 万秒、40+ 轮）。本文把那一波**有效的流程**与
> **踩过的坑**固化成可复用清单，供后续任何"对齐官方渲染基准"的任务直接照做。
> 与既有文档的关系：四段式纪律见 AGENTS「对齐/复刻工作纪律」第 3 条；偏离留痕见 `docs/s5/UE-DIFFS.md`；
> 流程坑登记见 `docs/流程禁手台账.md`（本文只讲"怎么做对"）。

---

## 段零：基准管线自检（**每次开工第一件事，2026-11-30 新增**）

对齐的一切结论都建立在基准图上。基准图错了，后面全白做。**开工前必须验这五项**：

| 检查 | 怎么验 | 本波事故 |
|---|---|---|
| 视口 1:1 | canvas 缓冲尺寸 == CSS 尺寸 == 截图尺寸；`devicePixelRatio == 1` | 旧基准 CSS 978×549/dpr1.5，截图被重采样 |
| 真的画了场景 | 全图 mean > 20、非黑像素 > 20 万 | 有 3 张"基准图"其实是 Babylon loading logo |
| 相机 | 名字 + fov + fovMode 打日志；几何掩膜 bbox 对齐我方 ±1px | 曾用错 target（车漆区 \|diff\| 8→52） |
| 环境口径 | `environmentRotation=null` ⇒ 我方必须 `--env-rot 0` | 缺省 +90° 让整车高光错位 |
| 稳态 | 0.3/1/3/6 s 连拍，末两帧逐位相同 | 3 s 才收敛（loading→IBL 就绪） |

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
目标：______（官方哪个 viewer / 哪个版本 / 哪个场景）
段零 基准自检：视口[ ] 非黑[ ] 相机[ ] 环境口径[ ] 稳态[ ]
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
| G10 | **家族语义挂在浮点开关上** | `g_iblChainP.x<0.5` 决定 AO 作用域；资产头错一个数就静默换语义 | 编译期 permutation 或专用整型槽（随 C4 合成合一） | PARAM-DEBT C4/D2；架构，待拍板 |

**落地顺序建议**：G0 最先（验收没有回归 = 后面所有改动都裸奔）；零像素组 G9 / G1 / G4 / G8 次之；G3 已于 2026-11-30 入库（`tools/align-ref/`，资产走 `prepare_assets.py`）；G6 / G10 随结构项（M-CS3 / C4）做，不单独立项。

> 与既有计划的关系：G1/G2/G8 与 `docs/COLORSPACE-PLAN.md` M-CS0~1 的工具体同源（可同批）；G6 是 M-CS3 线性化时顺带解决的消费者之一；G10 属于 C4「IBL 合成合一」，不为它单开模式。
> 文档入库状态（2026-11-30 复核）：`docs/COLORSPACE-PLAN.md`、`docs/PARAM-DEBT-SURVEY.md`、`docs/FEATURE-TOGGLES-PLAN*.md` 均未被 git 跟踪（`git ls-files` 查无），只存在于本机工作树；固化前应先入库，否则清理/换机即丢。

---

## 一句话总结

> **验证用分块与内容对拍，拟合只用来找方向；探针先证编码与量化；抄码段不看效果。**
