# gi-vol 轨计划（GIV-PLAN）

> 轨道 `gi-vol` / worktree `E:/UE_STUDY_2026/nl-engine-gi-vol` / 分支 `feat/gi-vol`，起点 master `df07b71a`。
> 三里程碑按序、风险最大放最后；每里程碑独立 close 闸 + annotated tag。
> 架构判定：M-GIV0 四项已拍板（见 `GIV0-OPTIONS.md` §3）；M-GIV2 降噪器结构/历史帧管线开工前另摆方案拍板。

---

## M-GIV0 · froxel 体积雾底座（已拍板，落码中）

**目标**：视锥 froxel 网格 → 逐 froxel 散射积分 → 全屏 resolve 按深度采样；与解析高度雾串联共存（融合公式 α）。

**拍板结论**（详见 `GIV0-OPTIONS.md`）：
- 网格：XY 每格 16px + Z=64 指数分布（scale=32），start=max(near, fogStart)
- 纹理：scattering RGBA16F 3D（rgb=inscatter, a=extinction）+ integrated RGBA16F 3D（rgb=累计 inscatter, a=累计透射 T）；无时域
- 注入：雾密度（heightFog ρ(h)=ρ0·exp(-0.05·max(0,h-fogH)) 同口径）+ ambient + 键方向灯无影均匀注入
- resolve：`col_out = col_in·T_froxel + S_froxel`，接 hdrSceneColor compose（GTAO/SSR RMW 先例）
- 旗标：`--froxel-density <v>`（>0 开启）/ `--froxel-height <m>` / `--froxel-far <m>` / `--froxel-phase <g>`，density 缺省 0 = 整链一行不执行 = 缺省零像素漂移

**落码实况**（2026-11-27）：
- `renderer/shaders/froxel.slang` 三入口：csFroxeFill（4×4×4，逐格解析注入：σ_e 高度指数衰减 + J=σ_e·(sun·HG(phase g)+ambient)）/ csFroxeIntegrate（4×4×1，Z 前向累加，每格存「到格远端的累计散射+透射率」）/ csFroxeResolve（8×8，反投影→视轴深度→连续切片坐标三次线性采样→RMW 串接）。
- 资源：3D RGBA16F ×2（fill/int）+ D32 深度拷贝（GTAO 瞬态 CopySource 同款）+ volatile CB 176B；三入口独立 BindingLayout（fill: u0 / integrate: t1+u1 / resolve: t0+t2+u2+s0 复用 Scene::sampler_）。
- 接线：drawFroxe **五处调用点**（sceneMode 链 13511 / visbuf+pulling 混合链 13752 / cull_ indirect 14064 / 单批 14239 / per-prim 14274，各 tonemap 出口前、互斥 return）；判定 4=α——解析高度雾五点接线零改动。
  - **链路口径（2026-11-27 用户纠偏）**：deferred 只属于 Nanite 静态城（vis buffer 三段式）；**ECS 本身支持 deferred**——feat/football GPF 链已实证（gpf_gbuffer 用 t5 ECS 实例矩阵写三 RT G-buffer → gpf_lighting → gpf_ambient SSAO），「nanite 走 defer、ECS 走 forward」只是主链接线方针（ASG-M2 终拍板），**不是 ECS 能力边界**。
  - 覆盖面：主链全部光栅 tonemap 出口（含 visbuf+pulling 混合链内 ECS forward 叠画之后的深度）；**GPF 链未接**（gpfEnable 自管 compose，froxel 不生效——改造路线 A 链内挂 resolve / B SSAO 统一 / C 不动，待拍板）。rt/shadow/reference 三调试链不接。
- viewer 四旗标 + 两处 fp 填充点 + help 文本；shutdown 清单全量同步（漏项=VK 139 铁律）。
- kArtifacts：froxel 三入口 × 双后端 +6 条（selftest 计数将变，cases.json expectLog 构建后同步）。

**验收判据**：
1. 双后端 BUILD OK + selftest（新 kArtifacts 计数同步）+ ctest rc=0
2. 保形：旗标关时受影响回归卡 bytes 一致（零像素漂移实锤）
3. 新卡 `example/giv-m0`：off==基线 bytes / on 时雾可见（目检 + 非全黑）/ 密度两档 MD5 必不同；双后端各跑
4. resolve 融合不双重计费：froxel on + weather fog on 时远山平雾观感连续（目检）
5. shutdown 无 UAF（新 3D 纹理/PSO/CB 全进清单）；Vulkan setEntryName "main"；CB 尺寸 dxc -dumpbin 实测
6. server.py --check rc=0；不 bump kStage

**步骤**：
- GIV0.1 shader（froxel.slang：inject/integrate/resolve 三入口）+ 编译目标登记
- GIV0.2 scene 侧资源与管线（3D 纹理×2、CB、compute PSO×2、resolve PSO、绑定集、shutdown 清单）+ FrameParams/viewer 旗标
- GIV0.3 pass 接线（compose 插入点 + 两后端 recordFrame 注册）+ 自检锚
- GIV0.4 example 卡 + 回归 + 台账 + tag `giv-m0`

---

## M-GIV1 · 体积光柱（M-GIV0 后）

- froxel 光注入带 shadow map（UE VolumetricFogLightFunction 思路）：键方向灯采样 VSM/阴影 SRV 逐 froxel 注入；逐灯 AABB 夹 Z 区间省带宽（UE 先例）。
- 体积光柱 = froxel 免费副产品；NL1 屏幕空间 godrays（`renderer/shaders/godrays.slang`，tag `nl1-godrays`）保留共存，场景参数自选，不删旧链。
- 判定面：注入光集合（键方向灯 or 全灯）、阴影采样口径——开工前摆方案拍板。
- tag `giv-m1`。

## M-GIV2 · Solari 世界缓存 + 降噪（风险最大，可拆 GIV2a/GIV2b）

- 参考：bevy `crates/bevy_solari/src/realtime/`（`world_cache_{query,update,compact}`）；本仓基建：S11 GPU flat hashmap（tag s11-hash/s11-bounce）、S12 探针链+联合双边降噪、probe/world_cache/csReferenceGI 单弹射链、M-PTR0 path tracer 验收尺（render-p1 @ `77eeb76c`）。
- 目标：解决探针 GI 漏光/闪烁；世界缓存扩到多弹射。
- 降噪：自研 spatiotemporal（DLSS RR 是 NVIDIA 黑盒不可 vendor，bevy resolve 只是配合方）；定量验收 = path tracer 对拍，门限按 M12.0 先例实测标定；保留 edgeGradRatio 类硬断言防「糊平画面骗降噪」。
- 判定面：降噪器结构/历史帧管线——开工前摆方案拍板。
- tag `giv-m2`（或 `giv-m2a`/`giv-m2b`）。
