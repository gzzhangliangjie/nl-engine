#!/usr/bin/env python3
"""M-LANE0: 多车道大路的车道分界虚线 -> 单合批条带 glb。

消费 roadnet.real.json（与 road slab / LaneGraph 同源），对 lanes_per_dir>=2
的物理路（reverse twin 跳过，一次覆盖双向）在车道分界处铺白色虚线条带：

  - 分界横向位置 = halfW - (li+1)*laneW（li=0..lanes-2），沿 LaneGraph 同款
    rightOf=(dz,-dx) 法线，± 双向对称（对向车道的分界是本向的负偏移）；
  - 折线 = real_city.edge_points 同一来源（1.5m DP 简化 + 端点 y 插值），
    保证虚线贴在 slab 链条上（slab 就是按这条折线逐段铺的）；
  - 虚线 3m 段 / 4.5m 空，宽 0.12m，y = 折线 y + 0.16（slab 顶最高
    midY+0.05+0.06+0.036=+0.146，留 14mm 余量防 z-fight）；
  - 全部条带合成一个 submesh（白 1x1 纯色材质），作为单个静态实体进场景。

用法:
  lane_marks.py --roadnet example/cg2-m0/roadnet.real.json \
                --out assets/models/lane_marks_gz.glb
"""
from __future__ import annotations

import argparse
import array
import math
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from real_city import edge_points  # noqa: E402  slab 同源折线

DASH_LEN = 3.0       # 实线段长 m
DASH_PERIOD = 7.5    # 3 on / 4.5 off
MARK_W = 0.30        # 线宽 m
Y_LIFT = 0.35        # 折线 y 之上的抬升 m（slab 顶 +0.146 max）


def right_of(dx: float, dz: float) -> tuple[float, float]:
    """LaneGraph.cpp rightOf=(fz,-fx) 同款（含 degenerate 保护）。"""
    l = math.hypot(dx, dz)
    if l <= 1e-9:
        return (0.0, 0.0)
    return (dz / l, -dx / l)


def ribbon(pos: array.array, idx: array.array, pts, offset: float) -> int:
    """沿折线铺 offset 横移的连续条带（实线）；返回新增三角数。"""
    n = len(pts)
    if n < 2:
        return 0
    # 顶点法线：端点用本段方向，内部点 miter 平均（LaneGraph 同款）
    nrm = [None] * n
    for i in range(n - 1):
        dx = pts[i + 1][0] - pts[i][0]
        dz = pts[i + 1][2] - pts[i][2]
        r = right_of(dx, dz)
        if i == 0:
            nrm[0] = r
        nrm[i + 1] = r
    for i in range(1, n - 1):
        d0 = right_of(pts[i][0] - pts[i - 1][0], pts[i][2] - pts[i - 1][2])
        d1 = right_of(pts[i + 1][0] - pts[i][0], pts[i + 1][2] - pts[i][2])
        mx, mz = d0[0] + d1[0], d0[1] + d1[1]
        ml = math.hypot(mx, mz)
        if ml > 1e-6:
            nrm[i] = (mx / ml, mz / ml)
    hw = MARK_W * 0.5
    vbase = len(pos) // 3
    for i, (x, y, z) in enumerate(pts):
        nx, nz = nrm[i]
        pos.extend(array.array("f", [x + nx * (offset - hw), y + Y_LIFT,
                                     z + nz * (offset - hw)]))
        pos.extend(array.array("f", [x + nx * (offset + hw), y + Y_LIFT,
                                     z + nz * (offset + hw)]))
    tris = 0
    for i in range(n - 1):
        a = vbase + i * 2
        # 俯视 CCW（glTF 正面约定）：left0 -> left1 -> right0。
        # 法线 (0,1,0) 朝上，ECS model.slang cull back 时从上空必须 CCW
        # 才不被剔除（首版绕序俯视 CW 全被吃——夜景/白天均 0 像素实证）。
        idx.extend(array.array("I", [a, a + 2, a + 1, a + 1, a + 2, a + 3]))
        tris += 2
    return tris


def dashes(pos: array.array, idx: array.array, pts, offset: float) -> int:
    """沿折线铺虚线（DASH_LEN on / 周期 DASH_PERIOD），返回新增三角数。"""
    n = len(pts)
    if n < 2:
        return 0
    cum = [0.0]
    for i in range(1, n):
        cum.append(cum[-1] + math.hypot(pts[i][0] - pts[i - 1][0],
                                        pts[i][2] - pts[i - 1][2]))
    total = cum[-1]
    if total <= DASH_LEN:
        return 0

    def point_at(s: float):
        """弧长位置 s -> (x, y, z)（折线插值，y 随弧长线性）。"""
        for i in range(n - 1):
            if cum[i + 1] >= s:
                seg = cum[i + 1] - cum[i]
                t = (s - cum[i]) / seg if seg > 1e-9 else 0.0
                return (pts[i][0] + (pts[i + 1][0] - pts[i][0]) * t,
                        pts[i][1] + (pts[i + 1][1] - pts[i][1]) * t,
                        pts[i][2] + (pts[i + 1][2] - pts[i][2]) * t)
        return pts[-1]

    # 采样密度与折线顶点密度对齐：虚线段内的折线顶点全部保留（贴弯道），
    # 端点在弧长处插值补齐。
    tris = 0
    s = 0.0
    while s + DASH_LEN <= total:
        seg_pts = []
        seg_pts.append(point_at(s))
        for i in range(n):
            if s < cum[i] < s + DASH_LEN:
                seg_pts.append(pts[i])
        seg_pts.append(point_at(s + DASH_LEN))
        tris += ribbon(pos, idx, seg_pts, offset)
        s += DASH_PERIOD
    return tris


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--roadnet", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--min-lanes", type=int, default=2,
                    help="lanes_per_dir 达到该值才铺分界线（缺省 2）")
    args = ap.parse_args()

    import json
    rn = json.loads(Path(args.roadnet).read_text(encoding="utf-8"))
    nm = {n["id"]: n for n in rn["nodes"]}

    import obj2glb
    from city2nanite import add_primitive_fast
    builder = obj2glb.GlbBuilder("nl-engine lane_marks.py (M-LANE0)")
    pos = array.array("f")
    idx = array.array("I")
    roads = 0
    tris_total = 0
    for e in rn["edges"]:
        if e.get("reverse"):
            continue        # twin：一条物理路只铺一次（± 偏移已覆盖双向）
        lanes = int(e.get("lanes_per_dir", 1))
        if lanes < args.min_lanes:
            continue
        pts = edge_points(e, nm)
        halfW = float(e.get("width", 8.0)) * 0.5
        laneW = halfW / lanes
        for li in range(lanes - 1):
            off = halfW - (li + 1) * laneW
            for sgn in (1.0, -1.0):
                tris_total += dashes(pos, idx, pts, sgn * off)
        roads += 1
    if not idx:
        print("lane marks: no multi-lane edge found")
        return 1

    nv = len(pos) // 3
    nor = array.array("f", [0.0, 1.0, 0.0]) * nv
    uv = array.array("f", [0.0, 0.0]) * nv
    material = builder.add_material_solid("lane_mark", (0.92, 0.92, 0.90, 1.0),
                                          roughness=0.85)
    prim = add_primitive_fast(builder, pos, nor, uv, idx, material)
    mesh_i = len(builder.doc["meshes"])
    builder.doc["meshes"].append({"name": "lane_marks_gz", "primitives": [prim]})
    node_i = len(builder.doc["nodes"])
    builder.doc["nodes"].append({"mesh": mesh_i, "name": "lane_marks_gz"})
    builder.doc["scenes"][0]["nodes"] = [node_i]
    total, bin_len = builder.write(Path(args.out))
    print("lane marks: roads=%d tris=%d verts=%d -> %s (%d bytes, BIN %d)"
          % (roads, tris_total, nv, args.out, total, bin_len))
    return 0


if __name__ == "__main__":
    sys.exit(main())
