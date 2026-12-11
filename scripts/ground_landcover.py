#!/usr/bin/env python3
"""M-NG0c A 方案：地面 landcover 大贴图（虚拟几何路面槽的 baseColor）。

背景
----
虚拟几何链材质槽上限 4（kMaxVisMaterials），地形烘进路面槽后只能给一个
纯色。本脚本把 OSM 水系/绿地/道路足迹按「经纬度 -> 世界坐标」同一标定
（real_city.calibrate）栅格化成一张俯视 RGBA 大贴图：

    珠江/湖面 -> 蓝，白云山林 -> 深绿，公园草地 -> 绿，耕地 -> 黄褐，
    城市基底 -> 暖灰，路面 slab 足迹 -> 沥青。

地形网格与路面 slab 的 UV 都改成平面世界坐标映射（city2nanite
--ground-uv-world），从这张图上采样各自位置的颜色——水是水、林是林、
路是路，材质槽仍是 4 个，shader/寄存器零改动。

用法
----
    python scripts/ground_landcover.py \
        --scene example/cg2-m0/city.scene.real.engine \
        --osm gz-all28.xz --calib-osm modules/citygen/test/zjx-bld-all28.json \
        --terrain-glb assets/models/terrain_gz.glb \
        --out assets/thirdparty/baseline_refs/kits/ground/ground_gz.png

输出同时打印 --uv-bounds x0,z0,x1,z1（喂给 city2nanite）。
"""

import argparse
import json
import lzma
import struct
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(Path(__file__).resolve().parent))

# 语义色（sRGB 0..255）。与渲染端无贴图 fallback 的口径无关，这是「烘进纹理」。
COLORS = {
    "base":     (108, 110, 106),   # 城市基底暖灰
    "farmland": (150, 140, 92),    # 耕地黄褐
    "grass":    (112, 150, 82),    # 草地/球场
    "park":     (96, 142, 74),     # 公园
    "forest":   (56, 96, 46),      # 林地深绿
    "water":    (46, 78, 132),     # 水面
    "road":     (44, 44, 47),      # 沥青（与 EXTRA_FALLBACK_COLOR 同系）
}

# 水系线宽（米）：waterway tag 的中心线没有真实宽度，按类级经验给。
WATERWAY_WIDTH_M = {
    "river": 90.0, "canal": 45.0, "stream": 12.0, "drain": 8.0, "canal_river": 60.0,
}


def load_glb_bounds(path):
    """读 glb primitive 0 POSITION accessor 的 min/max（免解析二进制）。"""
    raw = Path(path).read_bytes()
    off = 12
    while off < len(raw):
        clen, ctype = struct.unpack("<II", raw[off:off + 8])
        chunk = raw[off + 8:off + 8 + clen]
        if ctype == 0x4E4F534A:
            js = json.loads(chunk.decode("utf-8"))
            acc = js["accessors"][js["meshes"][0]["primitives"][0]["attributes"]["POSITION"]]
            return acc["min"], acc["max"]
        off += 8 + clen
    raise RuntimeError("no JSON chunk in %s" % path)


def convex_hull(pts):
    """Andrew monotone chain，输入 (x, y) 列表，返回逆时针壳。"""
    pts = sorted(set(pts))
    if len(pts) <= 2:
        return pts

    def cross(o, a, b):
        return (a[0] - o[0]) * (b[1] - o[1]) - (a[1] - o[1]) * (b[0] - o[0])

    lo = []
    for p in pts:
        while len(lo) >= 2 and cross(lo[-2], lo[-1], p) <= 0:
            lo.pop()
        lo.append(p)
    up = []
    for p in reversed(pts):
        while len(up) >= 2 and cross(up[-2], up[-1], p) <= 0:
            up.pop()
        up.append(p)
    return lo[:-1] + up[:-1]


def classify(tags):
    """返回 ('water'|'green'|'farmland'|None, 细分)——只挑 landcover 相关。"""
    nat = tags.get("natural")
    lu = tags.get("landuse")
    lei = tags.get("leisure")
    if nat == "water" or tags.get("water") or "waterway" in tags:
        return "water", tags.get("waterway") or tags.get("water") or "area"
    if nat in ("wood", "scrub"):
        return "forest", None
    if nat == "grassland":
        return "grass", None
    if lu == "forest":
        return "forest", None
    if lu in ("grass", "meadow"):
        return "grass", None
    if lu == "farmland":
        return "farmland", None
    if lei in ("park", "garden"):
        return "park", None
    if lei == "pitch":
        return "grass", None
    return None, None


def rings_of(geom):
    """GeoJSON geometry -> [(ring, is_area)]。LineString 闭合环视为面。"""
    gt = geom.get("type")
    coords = geom.get("coordinates") or []
    out = []
    if gt == "Polygon":
        for i, ring in enumerate(coords):
            out.append((ring, i == 0))
    elif gt == "MultiPolygon":
        for poly in coords:
            for i, ring in enumerate(poly):
                out.append((ring, i == 0))
    elif gt == "LineString":
        out.append((coords, len(coords) >= 4 and coords[0] == coords[-1]))
    return out


def main(argv=None):
    from PIL import Image, ImageDraw

    ap = argparse.ArgumentParser(description="OSM landcover -> ground mega-texture")
    ap.add_argument("--scene", required=True)
    ap.add_argument("--osm", required=True, help="geojsonseq.xz (full-feature)")
    ap.add_argument("--calib-osm", required=True,
                    help="building ways fixture for calibrate anchors")
    ap.add_argument("--terrain-glb", required=True,
                    help="UV bounds = this mesh's POSITION accessor bbox")
    ap.add_argument("--out", required=True)
    ap.add_argument("--size", type=int, default=4096)
    ap.add_argument("--limit", type=int, default=0, help="smoke test: first N features")
    args = ap.parse_args(argv)

    # 1) 标定：x = A + B*lon, z = C + D*lat（与 real_city / DEM 同一标定）
    #    锚点必须用 q* fixture（与 real_city --calib-osm 同源，150 对、残差
    #    毫米级）；zjx-bld-all28 的 id 语义与之不同（实测残差 72m，勿用）。
    import real_city
    scene = json.loads(Path(args.scene).read_text(encoding="utf-8"))
    ways = []
    for p in args.calib_osm.split(","):
        ways.extend(json.loads(Path(p.strip()).read_text(encoding="utf-8"))["elements"])
    A, B, C, D, res, pairs = real_city.calibrate(scene["entities"], ways)
    print("calibrate: pairs=%d residual=%.3fm" % (len(pairs), res))
    assert res < 2.0, "calibration residual too large: %.3fm" % res

    # 2) UV 世界范围 = 地形网格 bbox
    (x0, y0, z0), (x1, y1, z1) = load_glb_bounds(args.terrain_glb)
    print("terrain bounds: x %.0f..%.0f  z %.0f..%.0f" % (x0, x1, z0, z1))
    pxm = args.size / max(x1 - x0, z1 - z0)  # 每米像素数

    def to_px(lon, lat):
        x = A + B * lon
        z = C + D * lat
        return ((x - x0) / (x1 - x0) * args.size,
                (z - z0) / (z1 - z0) * args.size)

    def safe_line(pts_ll, color, width_px):
        pts = []
        for p in pts_ll:
            if isinstance(p, (list, tuple)) and len(p) >= 2:
                try:
                    pts.append(to_px(float(p[0]), float(p[1])))
                except (TypeError, ValueError):
                    pass
        if len(pts) >= 2:
            dr.line(pts, fill=color, width=width_px)

    img = Image.new("RGB", (args.size, args.size), COLORS["base"])
    dr = ImageDraw.Draw(img)

    def poly_px(ring):
        return [to_px(p[0], p[1]) for p in ring]

    # 3) OSM landcover：先绿地后水面（水面盖在绿地之上），再路面足迹
    counts = {"farmland": 0, "grass": 0, "park": 0, "forest": 0, "water": 0}
    n = 0
    with lzma.open(args.osm, "rt", encoding="utf-8") as f:
        for line in f:
            line = line.strip().rstrip(",")
            if not line or line in ("[", "]"):
                continue
            try:
                feat = json.loads(line)
            except Exception:
                continue
            if args.limit and n >= args.limit:
                break
            tags = feat.get("properties") or {}
            cls, sub = classify(tags)
            if cls is None:
                continue
            n += 1
            counts[cls] += 1
            color = COLORS[cls]
            geom = feat.get("geometry") or {}
            if cls == "water" and sub in WATERWAY_WIDTH_M and not _is_ring(geom):
                # 中心线 -> 粗线
                wpx = max(1, int(WATERWAY_WIDTH_M[sub] * pxm))
                safe_line(geom.get("coordinates") or [], color, wpx)
                continue
            for ring, is_area in rings_of(geom):
                if not is_area or len(ring) < 4:
                    continue
                if sub in WATERWAY_WIDTH_M and not _closed_ring(ring):
                    wpx = max(1, int(WATERWAY_WIDTH_M[sub] * pxm))
                    safe_line(ring, color, wpx)
                else:
                    try:
                        dr.polygon(poly_px(ring), fill=color)
                    except Exception:
                        pass  # 自相交/退化环交给底层容错
    print("osm features drawn: %d %s" % (n, counts))

    # 4) 路面 slab 足迹（场景实例 -> 世界坐标凸包 -> 沥青）盖在最上层
    from city2nanite import load_glb_asset, transform_points
    slab_path = Path(args.terrain_glb).parent / "road_slab.glb"
    spos, _sn, _su, sidx, _f = load_glb_asset(slab_path)
    top_idx = _top_face_indices(spos, sidx)
    slab_inst = []
    for e in scene["entities"]:
        comp = e.get("components") or {}
        model = comp.get("Model") or {}
        if str(model.get("mesh", "")) == "road_slab.glb":
            tr = comp.get("Transform") or {}
            slab_inst.append((tr.get("position") or [0, 0, 0],
                              tr.get("rotation") or [0, 0, 0, 1],
                              tr.get("scale") or [1, 1, 1]))
    def world_to_px(x, z):
        return ((x - x0) / (x1 - x0) * args.size,
                (z - z0) / (z1 - z0) * args.size)

    road_n = 0
    for pos0, rot, scl in slab_inst:
        tp = transform_points(spos, rot, scl, (pos0[0], pos0[1], pos0[2]))
        pts2 = [(tp[i], tp[i + 2]) for i in _flat_idx(top_idx)]
        hull = convex_hull(pts2)
        if len(hull) >= 3:
            dr.polygon([world_to_px(hx, hz) for hx, hz in hull],
                       fill=COLORS["road"])
            road_n += 1
    print("road slab footprints drawn: %d" % road_n)

    out = Path(args.out)
    out.parent.mkdir(parents=True, exist_ok=True)
    img.save(out)
    print("wrote %s (%dx%d, ~%.1f m/px)"
          % (out, args.size, args.size, 1.0 / pxm))
    print("uv-bounds %.1f,%.1f,%.1f,%.1f" % (x0, z0, x1, z1))
    return 0


def _is_ring(geom):
    cs = geom.get("coordinates") or []
    if geom.get("type") == "LineString":
        return len(cs) >= 4 and cs[0] == cs[-1]
    return False


def _closed_ring(ring):
    return len(ring) >= 4 and ring[0] == ring[-1]


def _top_face_indices(pos, idx):
    """取几何法线朝上的三角形顶点全集（slab 顶面）。"""
    out = []
    for t in range(0, len(idx), 3):
        i0, i1, i2 = idx[t] * 3, idx[t + 1] * 3, idx[t + 2] * 3
        ux, uy, uz = pos[i1] - pos[i0], pos[i1 + 1] - pos[i0 + 1], pos[i1 + 2] - pos[i0 + 2]
        vx, vy, vz = pos[i2] - pos[i0], pos[i2 + 1] - pos[i0 + 1], pos[i2 + 2] - pos[i0 + 2]
        gy = uz * vx - ux * vz
        if gy > 0:
            out.extend((i0, i1, i2))
    return out


def _flat_idx(top_idx):
    """顶点去重（同一面共享顶点），返回 (x_index, z_index) 对的展平列表。"""
    seen = []
    used = set()
    for v in top_idx:
        if v not in used:
            used.add(v)
            seen.append(v)
    return seen


if __name__ == "__main__":
    sys.exit(main())
