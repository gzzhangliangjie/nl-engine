#!/usr/bin/env python3
"""M-NG1：OSM 水面 -> 真几何 glb（虚拟几何链第 5 材质槽）。

为什么
------
landcover 大贴图 26.4m/px，水面近看是一团糊。水面有精确 OSM 岸线，正确形态
是真几何：多边形耳切三角化（江心洲=洞，桥接进外环）成水平网格，逐顶点按
DEM 采样抬到水位（地形面 +0.5m，防 z-fight），岸线边缘与真实岸线同锐度。

水面不进场景实体（场景没有 water 实体），用 city2nanite --static 并入链，
材质 = 纯蓝 1x1 + roughness 0.15（psMatResolve MR 通道拿镜面高光）。

用法
----
    python scripts/water_mesh.py --scene example/cg2-m0/city.scene.real.engine \
        --osm gz-all28.xz --calib-osm modules/citygen/test/zjx-bld-q1.json,... \
        --dem dem-gz.npz --out assets/models/water_gz.glb
"""

import argparse
import array
import json
import lzma
import math
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(Path(__file__).resolve().parent))

WATER_OFFSET_M = 0.5    # 水面在地形面之上的抬升（防 z-fight）
DP_TOL_M = 6.0          # Douglas-Peucker 简化容差（岸线 6m 内共线点删除）
WATER_TEX_M = 8.0       # #35：水面纹理平铺周期（米）——UV=世界坐标/8


def write_water_tex(path, size=256):
    """程序水面纹理（#35：替换 1x1 纯蓝）。深蓝绿底 + 双向正弦波纹 + 细噪声，
    无外部依赖（标准库 zlib 手写 PNG，同 add_material_solid 口径）。"""
    import zlib
    import struct as _s
    import random
    rnd = random.Random(20261123)
    rows = []
    for y in range(size):
        row = bytearray([0])            # PNG filter 0
        for x in range(size):
            u, v = x / size, y / size
            # 双向波纹（8m 周期两个方向的干涉）+ 微噪声
            w = (0.5 + 0.5 * math.sin(2 * math.pi * (u * 3 + v * 1.7))
                 * math.sin(2 * math.pi * (u * 1.3 - v * 2.1)))
            n = rnd.random() * 0.04
            r = 0.13 + 0.05 * w + n
            g = 0.27 + 0.07 * w + n
            b = 0.50 + 0.10 * w + n
            row += bytes((min(255, int(r * 255)),
                          min(255, int(g * 255)),
                          min(255, int(b * 255))))
        rows.append(bytes(row))
    ihdr = _s.pack(">IIBBBBB", size, size, 8, 2, 0, 0, 0)

    def chunk(typ, data):
        return (_s.pack(">I", len(data)) + typ + data +
                _s.pack(">I", zlib.crc32(typ + data) & 0xFFFFFFFF))
    png = (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) +
           chunk(b"IDAT", zlib.compress(b"".join(rows), 9)) +
           chunk(b"IEND", b""))
    path.write_bytes(png)
    print("water tex: %s (%d bytes, %dx%d tile=%.0fm)"
          % (path, len(png), size, size, WATER_TEX_M))


# ---------------------------------------------------------------------------
def _dp_line(pts, tol):
    """开折线 DP（保端点）。"""
    if len(pts) < 3:
        return pts
    keep = [False] * len(pts)
    keep[0] = keep[-1] = True
    stack = [(0, len(pts) - 1)]
    while stack:
        a, b = stack.pop()
        if b <= a + 1:
            continue
        ax, az = pts[a]
        bx, bz = pts[b]
        dx, dz = bx - ax, bz - az
        norm = math.hypot(dx, dz) or 1e-9
        dmax, imax = -1.0, a
        for i in range(a + 1, b):
            px, pz = pts[i]
            d = abs(dx * (pz - az) - dz * (px - ax)) / norm
            if d > dmax:
                dmax, imax = d, i
        if dmax > tol:
            keep[imax] = True
            stack.append((a, imax))
            stack.append((imax, b))
    return [p for p, k in zip(pts, keep) if k]


def dp_simplify(pts, tol):
    """Douglas-Peucker，输入 [(x, z)]。

    闭合环（首==尾）不能直接跑开折线 DP——弦长为零会把整环判共线
    （实测正方形返回 2 点）。拆成对角两段分别简化再拼接。"""
    if len(pts) < 3:
        return pts
    if pts[0] == pts[-1]:
        pts = pts[:-1]
        if len(pts) < 3:
            return pts
        far = max(range(1, len(pts)),
                  key=lambda i: (pts[i][0] - pts[0][0]) ** 2
                  + (pts[i][1] - pts[0][1]) ** 2)
        half1 = _dp_line(pts[:far + 1], tol)
        half2 = _dp_line(pts[far:] + [pts[0]], tol)
        return half1[:-1] + half2[:-1]
    return _dp_line(pts, tol)


def signed_area(pts):
    s = 0.0
    for i in range(len(pts)):
        x1, z1 = pts[i]
        x2, z2 = pts[(i + 1) % len(pts)]
        s += x1 * z2 - x2 * z1
    return s * 0.5


def bridge_holes(outer, holes):
    """把洞环桥接进外环（每洞连一条零宽桥），返回单环。"""
    ring = list(outer)
    for hole in holes:
        if len(hole) < 3:
            continue
        # 最近点对桥接：外环点 i 与洞点 j
        bi, bj, bd = 0, 0, float("inf")
        for i, (ox, oz) in enumerate(ring):
            for j, (hx, hz) in enumerate(hole):
                d = (ox - hx) ** 2 + (oz - hz) ** 2
                if d < bd:
                    bi, bj, bd = i, j, d
        spliced = (ring[:bi + 1] + [hole[bj]] + hole[bj:] + hole[:bj + 1]
                   + [hole[bj]] + ring[bi:])
        ring = spliced
    return ring


def ear_clip(pts):
    """耳切三角化。输入 CCW 环（世界坐标 xz，上视角），返回索引三角列表。"""
    n = len(pts)
    if n < 3:
        return []
    idx = list(range(n))
    tris = []
    guard = 0
    while len(idx) > 3 and guard < 4 * n:
        guard += 1
        clipped = False
        m = len(idx)
        for k in range(m):
            i0, i1, i2 = idx[k], idx[(k + 1) % m], idx[(k + 2) % m]
            ax, az = pts[i0]
            bx, bz = pts[i1]
            cx, cz = pts[i2]
            cross = (bx - ax) * (cz - az) - (bz - az) * (cx - ax)
            if cross <= 1e-9:      # 凸性（CCW 下 cross>0 为凸耳）
                continue
            # 无点入耳测试
            ok = True
            for j in idx:
                if j in (i0, i1, i2):
                    continue
                px, pz = pts[j]
                # 点在三角形内（含边上）→ 非合法耳
                d1 = (bx - ax) * (pz - az) - (bz - az) * (px - ax)
                d2 = (cx - bx) * (pz - bz) - (cz - bz) * (px - bx)
                d3 = (ax - cx) * (pz - cz) - (az - cz) * (px - cx)
                if d1 >= -1e-9 and d2 >= -1e-9 and d3 >= -1e-9:
                    ok = False
                    break
            if ok:
                # 2026-11-23 绕序修复（#35）：本函数的 "CCW"（cross>0）在 xz
                # 平面上的叉积符号与 3D 叉积 y 分量相反——直接输出法线朝 −Y，
                # glTF front=CCW 下顶面 98.8% 被背面剔除（任务 35 实测）。
                # 翻转为 (i0,i2,i1) 使 3D 法线朝 +Y（顶面从上可见）。
                tris.append((i0, i2, i1))
                idx.pop((k + 1) % m)
                clipped = True
                break
        if not clipped:
            break   # 自相交/退化环兜底：剩余按扇形收尾
    if len(idx) == 3:
        tris.append((idx[0], idx[2], idx[1]))
    else:
        # 兜底扇形（可能有重叠，但保证覆盖）
        for k in range(1, len(idx) - 1):
            tris.append((idx[0], idx[k + 1], idx[k]))
    return tris


def triangulate_feature(rings_xz):
    """rings_xz = [外环, 洞1, 洞2...]（世界坐标）。返回三角索引列表。"""
    outer = rings_xz[0]
    holes = [h for h in rings_xz[1:] if len(h) >= 3]
    if signed_area(outer) < 0:
        outer = outer[::-1]
    fixed_holes = []
    for h in holes:
        if signed_area(h) > 0:
            h = h[::-1]
        fixed_holes.append(h)
    poly = bridge_holes(outer, fixed_holes) if fixed_holes else outer
    return ear_clip(poly), poly


# ---------------------------------------------------------------------------
def main(argv=None):
    ap = argparse.ArgumentParser(description="OSM water -> real-geometry GLB")
    ap.add_argument("--scene", required=True)
    ap.add_argument("--osm", required=True)
    ap.add_argument("--calib-osm", required=True,
                    help="comma-separated q* fixtures (与 real_city --calib-osm 同源)")
    ap.add_argument("--dem", required=True,
                    help="DEM grid .npz (scripts/dem_terrarium.py output; "
                         "no default — the file lives outside this repo, "
                         "old REPO_ROOT/dem-gz.npz default never existed)")
    ap.add_argument("--out", default=str(REPO_ROOT / "assets/models/water_gz.glb"))
    ap.add_argument("--limit", type=int, default=0)
    args = ap.parse_args(argv)

    import real_city
    scene = json.loads(Path(args.scene).read_text(encoding="utf-8"))
    ways = []
    for p in args.calib_osm.split(","):
        ways.extend(json.loads(Path(p.strip()).read_text(encoding="utf-8"))["elements"])
    A, B, C, D, res, pairs = real_city.calibrate(scene["entities"], ways)
    print("calibrate: pairs=%d residual=%.3fm" % (len(pairs), res))
    assert res < 2.0, "calibration residual too large: %.3fm" % res

    from dem_terrarium import DemSampler
    dem = DemSampler(args.dem)

    def to_world(lon, lat):
        return (A + B * lon, C + D * lat)

    # 1) 收集水面多边形（外环 + 洞），世界坐标 + DP 简化
    feats = []
    n = 0
    with lzma.open(args.osm, "rt", encoding="utf-8") as f:
        for line in f:
            line = line.strip().rstrip(",")
            if not line or line in ("[", "]"):
                continue
            try:
                g = json.loads(line)
            except Exception:
                continue
            t = g.get("properties") or {}
            is_area_water = (t.get("natural") == "water" or t.get("water"))
            if not is_area_water:
                continue
            geom = g.get("geometry") or {}
            gt = geom.get("type")
            if args.limit and n >= args.limit:
                break
            polys = []
            if gt == "Polygon":
                polys = [geom.get("coordinates") or []]
            elif gt == "MultiPolygon":
                polys = geom.get("coordinates") or []
            elif gt == "LineString":
                cs = geom.get("coordinates") or []
                if len(cs) >= 4 and cs[0] == cs[-1]:
                    polys = [[cs]]
            n += 1
            for rings in polys:
                if not rings or len(rings[0]) < 4:
                    continue
                out_xz = dp_simplify([to_world(p[0], p[1])
                                      for p in rings[0] if len(p) >= 2], DP_TOL_M)
                if len(out_xz) < 3:
                    continue
                hole_xz = []
                for r in rings[1:]:
                    h = dp_simplify([to_world(p[0], p[1])
                                     for p in r if len(p) >= 2], DP_TOL_M)
                    if len(h) >= 3:
                        hole_xz.append(h)
                feats.append((out_xz, hole_xz))
    print("water area features: %d (raw %d)" % (len(feats), n))

    # 2) 三角化 + DEM 逐顶点抬水
    import obj2glb
    from city2nanite import add_primitive_fast
    builder = obj2glb.GlbBuilder("nl-engine water_mesh.py (M-NG1)")
    pos_all = array.array("f")
    idx_all = array.array("I")
    tri_total = 0
    skipped = 0
    for out_xz, hole_xz in feats:
        try:
            tris, poly = triangulate_feature([out_xz] + hole_xz)
        except Exception:
            skipped += 1
            continue
        if not tris:
            skipped += 1
            continue
        vbase = len(pos_all) // 3
        for (x, z) in poly:
            y = dem.sample((x - A) / B, (z - C) / D) + WATER_OFFSET_M
            pos_all.extend(array.array("f", [x, y, z]))
        for (i0, i1, i2) in tris:
            idx_all.extend(array.array("I", [vbase + i0, vbase + i1, vbase + i2]))
        tri_total += len(tris)
    print("water mesh: verts=%d tris=%d skipped=%d"
          % (len(pos_all) // 3, tri_total, skipped))

    # 3) 材质：程序水面纹理 256²（WATER_TEX_M=8m 平铺周期，Wrap 采样）+
    #    低粗糙（psMatResolve MR 通道给镜面高光）；法线全朝上；
    #    UV 世界平面按 8m 平铺（#35：1x1 纯蓝 → 真水面贴图）
    nv = len(pos_all) // 3
    nor = array.array("f", [0.0, 1.0, 0.0]) * nv
    # [0,0]*nv = 2nv 个 float = nv 个 vec2（此前误写 * (nv*2) 产出 2nv 个
    # vec2，cluster 报 TEXCOORD_0 count disagrees with POSITION）
    uv = array.array("f", [0.0, 0.0]) * nv
    for i in range(nv):
        uv[2 * i] = pos_all[3 * i] / WATER_TEX_M
        uv[2 * i + 1] = pos_all[3 * i + 2] / WATER_TEX_M
    tex_path = Path(args.out).parent / "water_tex.png"
    write_water_tex(tex_path)
    material = builder.add_material("water", (0.16, 0.30, 0.55, 1.0), tex_path,
                                    roughness=0.15)
    prim = add_primitive_fast(builder, pos_all, nor, uv, idx_all, material)
    mesh_i = len(builder.doc["meshes"])
    builder.doc["meshes"].append({"name": "water_gz", "primitives": [prim]})
    node_i = len(builder.doc["nodes"])
    builder.doc["nodes"].append({"mesh": mesh_i, "name": "water_gz"})
    builder.doc["scenes"][0]["nodes"] = [node_i]
    total, bin_len = builder.write(Path(args.out))
    print("wrote %s (%d bytes, BIN %d bytes): 1 submesh, %d tris"
          % (args.out, total, bin_len, tri_total))
    return 0


if __name__ == "__main__":
    sys.exit(main())
