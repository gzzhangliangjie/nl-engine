# assets/thirdparty/cornell-box — Cornell Box（GI 数值对照基线）

- **来源**：https://benedikt-bitterli.me/resources/ （Benedikt Bitterli
  Rendering Resources；Cornell Box 场景提供 Tungsten / Mitsuba 3 / pbrt-v4
  三种格式，2026-11-27 经 curl 直链获取）。
  - `cornell-box-mitsuba3.zip`：Mitsuba 3 场景（mesh OBJ + scene.xml，
    含实测反射率材质参数，可读文本）
  - `cornell-box-pbrtv4.zip`：pbrt v4 场景（光源/几何/反射率文本规格）
  - `reference/cornell-box.png`：该站官方参考渲染图（外部权威基线）
- **许可证**：**CC0 1.0**（已从站点 scene-block 解析确认，见
  docs/REF-ASSETS-PLAN.md「对照三处来源」节）。Cornell 原始盒数据本身为
  公开科研资源。
- **用途**（M-REF1）：引擎程序化建模搭盒子（5 面 + 两盒 + 面光），对照
  参考渲染检查 GI 串色（红/绿墙 color bleeding）、角落 AO、面光软影——
  「画面对不对肉眼难辨」类的 GI 数值闸。
- **边界**：我们 tonemap 与参考渲染器不同，对照为定性并排 + 局部指标，
  不逐像素相等。


## 入卡状态（2026-11-27，M-REF1）

- 已入卡：`ref-c0/cornell-box`（cases.json），纯数据 ECS 场景
  `example/ref-c0/cornell.scene` 程序化重建（Cube.glb tint + 12 点光网格近似
  面光），几何/颜色取自 scene/ 下权威文本；refImage = reference/cornell-box.png。
- 挂账：rect 面光参数旗标化后换 LTC 单灯；GI 弹射落地后色渗可对照。
  详见 `docs/REF-ASSETS-PLAN.md` M-REF1 节。
