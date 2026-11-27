# assets/thirdparty/bistro — Amazon Lumberyard Bistro（NVIDIA ORCA）

- **来源**：NVIDIA ORCA（Open Research Content Archive）
  https://developer.nvidia.com/orca/amazon-lumberyard-bistro
  模型 zip 直链经 Arm ML SDK 第三方声明核实（casual-effects.com 权威源，
  McGuire Computer Graphics Archive 同源）：
  - Exterior: https://casual-effects.com/g3d/data10/research/model/bistro/Exterior.zip（64.2 MB）
  - Interior: https://casual-effects.com/g3d/data10/research/model/bistro/Interior.zip（21.3 MB）
- **许可证**：Creative Commons **CC-BY 4.0**（ORCA 声明；引用格式见 ORCA 页）。
- **用途**（M-REF2）：大规模 GI/流送压力定性对照（Exterior 2,832,120 tris；
  Interior 1,046,609 tris）。官方渲染图 = 外部权威基线（reference/ 下
  cloudfront 直链抓取）。
- **实际拿到的资产格式**（2026-11-27 实测）：casual-effects 这对 zip 是
  **无贴图 OBJ**（interior.obj 108MB/exterior.obj 311MB，66/22396 个 usemtl
  组零 map_Kd 引用）。ORCA FBX 全量（BistroExterior.fbx + 633 张 DDS，~1.4GB）
  走 JS 下载小部件无直链，不追。白模口径拍板：单材质白 Kd glb
  （`obj2glb.py --merge-materials`），对照域 = 几何构图/建筑密度/规模。
- **转换链**：zip → obj → `python scripts/obj2glb.py <obj> assets/models/<名>.glb
  --merge-materials`（M-REF2 新旗标：全部 usemtl 组并成单 primitive，绕开
  kMaxVisMaterials=4 硬闸）。产物对账：Exterior 2,837,209 tris（ORCA 标称
  2,832,120，扇三角化差 <0.2%）、Interior 1,020,907 tris。
- **资产口径**：FBX/OBJ/glb 均不入库（glb 129MB/37MB，大文件惯例同 Khronos
  glb）；本目录只留 VENDOR.md + 官方渲染基线图。
- **基线图**（reference/，NVIDIA 官方渲染，cloudfront 直链）：
  Bistro_Exterior_1.png / Bistro_Exterior_2.png / Bistro_Interior_1.png /
  Bistro_Interior_2.png（Bistro_Night.png 直链失效已弃）。
  官方渲染 = Falcor 全材质路径追踪；我们白模 → 定性构图对照，不逐像素相等
  （regression qual 档）。
- **挂账**：BistroInterior 不入卡——场景 bbox y∈[38.9, 441.8]，
  OrbitCamera pivot Y 恒 0，室内视角需要 pivot-Y 能力；其 glb（37MB）留
  assets/models/ 本地作压力资产。
