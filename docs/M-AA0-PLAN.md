# M-AA0 计划：jitter + velocity + TAA（S16 前半）

> **立项**：2026-12-12。来源 = 用户拍板「TSA、TAA 都做」+「记得参考 BEVY CARROT UE5 再动手」。
> 本文承载 `ANTIALIASING-PLAN.md` §2.2 的 S16 前半（TAA 基建，同分辨率 AA）；S16 后半（TSR 上采样）
> 仍按 `docs/s16/S16-PLAN.md` M16.0~M16.4 在其后推进。用户口中「TSA」确认落在 TAA/TSR 时域一线，
> 不存在独立 TSA 技术；台账按 TAA/TSR 命名。

## 1. 三处参考实读结论（2026-12-12 动手前完成，用户指令）

| 构件 | bevy（可审计，`crates/bevy_anti_alias/src/taa/`） | Carrot（`engine/resources/shaders/post-process/taa.slang` + `CameraBufferObject.cpp`） | UE 5.5（只读，EULA） | 我方取用 |
|---|---|---|---|---|
| jitter 序列 | 8 点 Halton(2,3)−0.5 硬编码表，`frame % 8` | R2 塑料数序列 `fract(0.5+a_i*n)` | FHaltonSequence（Faure 排列优化 64 维） | **bevy 8 点 Halton**（确定性、小点数即可 bytes 门；R2/UE 口径列升级项） |
| jitter 注入 | `(offset*2,-2)/view_size` 进 clip_from_view（正交特判） | `translate(jitter)*proj`，双套矩阵+逆 | TemporalJitterPixels | **Carrot CPU 侧平移矩阵口径**（适配我方每帧 `params.mvp` 下发） |
| velocity | prepass 顶点阶段逐物体，unjittered | 顶点阶段 `prevClip-svPos` + `(cur+prev)jitter*0.5` 补偿 | TSRDepthVelocityAnalysis（dilate） | **全屏 compute 深度反投影相机版**（我方 vis-buffer 无顶点输出）；城市链复用已有 `csCityVelocity` 逐物体 |
| closest-depth | 5-tap 十字（中心+4角） | 3×3 全点 | dilate velocity pass | **bevy 5-tap**（Karis 2014 slide 27） |
| history 滤波 | 5-tap Catmull-Rom 忽略角点 | nearest Load（半成品） | Mitchell-Netravali/Nyquist 卷积 | **bevy Catmull-Rom** |
| 邻域钳制 | 3×3 YCoCg 方差 clip-towards-AABB-center | 3×3 min/max（糊） | RejectShading（CNN，不抄） | **bevy YCoCg 方差 clip** |
| 帧混合 | confidence 存 alpha：静止 +10、运动置 1；`clamp(1/conf, 0.015, 0.1)` | 固定 α=0.1 | 权重松弛 | **bevy confidence** |
| 拒绝 | off-screen `saturate(uv)!=uv` → current | 越界 return | parallax reprojection field | **bevy off-screen**；disocclusion 深度拒绝列 M-AA1 |
| reset | RESET 变体 confidence=1/MIN（current-only） | 无 | camera cut 处理 | **首帧/开关切换时 current-only** |
| tonemap 时机 | HDR 域 TAA + 可逆 tonemap 进出（TONEMAP 变体） | HDR 域直接做 | tonemap 前 | **bevy 可逆 tonemap 口径**：我方 TM0 已是整帧 tonemap 出屏，TAA 插 tonemap pass 之前、shader 内可逆 tonemap 进出，tonemap pass 本体零改动 |

预研已固化于 `S16-PLAN.md`（2026-11-09），本轮动手前按用户指令二次实读三处源码，上表即实证结果。

## 2. 范围与路线

- **开关**：`--taa`（默认关）。默认路径零改动 → 现有全部基线零影响。
- **jitter**：CPU 侧 Halton(2,3) 8 点表（bevy 口径），`frameIndex % 8`；jittered viewProj 只用于渲染下发，unjittered 版本同帧下发给 velocity/TAA。
- **velocity（模型链）**：全屏 compute，读 D32 场景深度 + 当前/上一帧 unjittered viewProj+逆，反投影 `world(cur) → clip(prev)` 出 RG16F UV motion vector。静态场景+相机运动完备；动态物体 ghost 登记待办（M-AA1）。
- **velocity（城市链）**：复用 GIV2b 已有 `csCityVelocity` 逐物体 velocity_（已存在，零新增）。
- **TAA resolve**：compute pass（对位 Carrot；bevy 是 pixel 双 MRT，我方 post-chain 是 compute 管线同族）。插 `psTonemap_` 之前：HDR sceneColor → tonemap 域 clip/混合 → 反 tonemap → 写 `hdrSceneColor_`（in-place 语义）+ 专用 history ping-pong（新建 `taaHistory_[2]` RGBA32F；`history0_/1_` 已被 S12 GI 占用，不许混用）。
- **RESET**：TAA 开启首帧 / 分辨率变化 / `--taa-reset` 时 current-only。

## 3. 验收判据（落码前锁死，ANTIALIASING-PLAN §4 要求）

1. **确定性**：jitter 表硬编码 + 预热帧数固定（收口卡用 `--fixed-dt`/固定帧数路径）→ 开启 TAA 的卡可走 `bytes` 门；目视类检查走 `qual`。
2. **分档**：`--taa` 卡在 `cases.json` 显式标注 `near`/`bytes` 依据。
3. **A/B 证据**：`tools/make-aa-evidence.py` 出「开关并排」图（灯丝/线缆/栅格细几何）。
4. **回归**：默认关 → 子集闸 + 全量总闸应零漂移；`--taa` 手工 A/B 双后端（DX12/VK `near` 分档），`deviceErrors=0`。

## 4. 排序与 tag

- M-AA0（本文）→ 收口 tag `aa0-m0` → S16 M16.0~M16.4（TSR）。
- M-AA1（待办登记）：逐物体 velocity 进模型链（顶点阶段或 GPU prim 双帧矩阵）、disocclusion 深度/法线拒绝、R2/大点数序列升级。

## 5. 不做

- 不动透射链（M-TM1 已收口，独立体系）；不动 S12 GI 滤波的 history0_/1_；FXAA 暂不落码（TAA 覆盖后按总纲 §2.3 再议）。

## 6. 落码面（实际落点，2026-12-12）

| 文件 | 改动 |
|---|---|
| `renderer/include/nl/renderer/renderer.hpp` | FrameParams 加 `bool taaEnable = false`（bloomEnable 后；缺省关 → 历史基线 bytes 保形） |
| `viewer/viewer_internal.hpp` / `viewer_options.cpp` | Options `taaEnable` + `--taa` 解析（godrays 解析点旁） |
| `viewer/viewer_mode_normal.cpp` / `viewer_mode_scene.cpp` | `fp.taaEnable` 填充两处同步；jitter 注入两处（`memcpy(fp.mvp)` 后：bevy 8 点 Halton 表 × frame%8，列主序 col3 += (2*ox/w, −2*oy/h)） |
| `renderer/shaders/env.slang` | `csTaa` 入口（可逆 tonemap / YCoCg / clip / Catmull-Rom / confidence 全套；t0/t1/t2/u0/u1/s0/b0，per-entry 死剥离与 csTxMip 同构） |
| `CMakeLists.txt` | `_ENTRIES_ENV` 加 `csTaa|cstaa|compute` |
| `renderer/src/renderer.cpp` | kArtifacts 加 `env.cstaa` 双后端（selftest 产物 108→110） |
| `renderer/src/scene.hpp` | TAA 成员族（taaEnable_/taaFrame_/taaReset_/taaCurVP_/taaPrevVP_/taaHistory_[2]/taaOut_/taaDepth_/csTaa_/taaLayout_/taaSets_[2]/taaCB_/taaPSO_） |
| `renderer/src/scene.cpp` | ensureRtTargets 建 4 张纹理（history 不 keepInitialState，M12.0 实锤）；T0 init 加载 env.cstaa + layout + PSO + volatile CB（208B）；draw 入口存 taaCurVP_；shutdown 置空 |
| `renderer/src/scene_postfx.cpp` | `presentTonemap` 内 TAA 块（SRV 切换后、bloom 前）：深度瞬态拷贝（gtaoDepth_ 同款 t0Depth_ CopySource→taaDepth_→回 DepthWrite）→ CB 写（jittered curVP + inverseMat4 + 上帧 jittered prevVP）→ dispatch → copy 回 hdrSceneColor_ → 帧末推进 prevVP/相位/复位 RESET |

**关键口径**（落码时实选）：
- curVP 用 **jittered** mvp 求逆（当前像素位置 = jittered 渲染结果，反投影恢复几何真位置）；prevVP 用**上一帧 jittered** mvp（重投影精确对齐上帧渲染像素）——velocity 自然含 jitter 差分（bevy 顶点阶段 unjittered 口径在深度反投影路线下的等价形式）。
- 我方 D32 deviceZ 0=near/1=far → closest-depth 取**最小**（bevy depth 1.0=nearest 相反，Carrot view-z 同向）。
- TAA 汇聚点 = `presentTonemap`：7 处调用点全部在 t0Active HDR 链；rt 链 hdrSceneColor_/taaOut_ 为 null 被 gate 天然跳过。
