#!/usr/bin/env python3
"""real_city.py - M-CITY-OSM: real-OSM buildings as the city base.

User decisions (2026-11-17): 441 real OSM buildings fetched into
modules/citygen/test/zjx-bld-q{1..4}.json; first "pure real" (no infill),
then revised after seeing the sparse aerial: "在真实地图的基础上再做生成" —
real buildings occupy the rejection grid FIRST, then procedural infill
(densify_city.py's along-road generator) fills the remaining gaps.

Products:
  city.scene.real.engine = base cg2 scene (150 OSM bld_ entities + landmark
  tower + cars) + NEW real OSM buildings (dedup by way id) + procedural
  infill along the roadnet + road slabs + signal poles.

Coordinate calibration: cg2 scene entities are named bld_<osm_way_id>, so the
way-id overlap between the scene and the OSM files gives exact (lon,lat)->
(local x,z) pairs; a least-squares affine fit (no rotation, uniform meter
scale expected) is derived from those pairs and verified by residual.
The cg2 pipeline used the footprint BBOX CENTER (fit residual 0.005 m; the
vertex-centroid convention drifts ~27 m on complex footprints).

Building conversion:
  - footprint polygon (out geom) -> min-area rotated rect (rotating calipers
    on the convex hull); engine supports yaw (quat_yaw, same convention as
    densify_city.py)
  - height: tag height > tag building:levels * 3.0 > seeded fallback by
    footprint area (tiers match city_box tier split)
  - overlap rejection: 16m hash grid (AabbGrid), conservative world AABB

usage:
  real_city.py [--scene PATH] [--roadnet PATH] [--osm GLOB] [--out PATH]
               [--seed N]
  real_city.py selftest
exit codes: 0 ok / 1 runtime failure / 2 usage
"""
from __future__ import annotations

import argparse
import json
import math
import random
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO_ROOT / "scripts"))
from densify_city import height_mix, quat_pitch_yaw, quat_yaw, tier_for  # noqa: E402

# 精细地标替换的 bbbike 灰盒（2026-11-20，用户拍板「同一地标不能存在两个」）。
# 这 5 个 OSM way 是三座地标的低精度占位盒（广州塔 3 + 西塔 1 + 东塔 1），
# 精细模型以 .nmesh Nanite 资产落地（lm_0/lm_1 + 待导入西塔）后，灰盒必须抑制，
# 否则同一位置出现两个地标。按 way id 精确点名，绝不按 name 模糊匹配——
# name 会误删 27km 外恰好同名的「万科东塔/中信」等真建筑。
# 这些 way 来自 zjx-bld-q{1,3}.json；抑制后 real scene 86009 -> 86004。
LANDMARK_GREYBOX_WAYS = {
    521222276: "广州塔(trn)",
    584204634: "广州塔(37层)",
    620358651: "广州塔(地铁站)",
    184738716: "西塔(440m)",
    299687657: "东塔(4层)",
}

USAGE = """real_city - M-CITY-OSM pure real-OSM buildings
usage:
  real_city.py [--scene PATH] [--roadnet PATH] [--osm GLOB] [--out PATH]
               [--seed N]
  real_city.py selftest
"""


# ---------------------------------------------------------------------------
# OSM input
# ---------------------------------------------------------------------------
def load_building_ways(paths: list[Path]) -> list[dict]:
    """All building ways from the quadrant json files, sorted by way id."""
    ways: dict[int, dict] = {}
    for p in paths:
        d = json.loads(p.read_text(encoding="utf-8"))
        for e in d.get("elements", []):
            if e.get("type") != "way" or "building" not in e.get("tags", {}):
                continue
            if "geometry" not in e or len(e["geometry"]) < 3:
                continue
            ways[e["id"]] = e
    return [ways[k] for k in sorted(ways)]


def parse_height(tags: dict) -> float | None:
    h = tags.get("height")
    if h:
        try:
            return float(str(h).split()[0])
        except ValueError:
            pass
    lv = tags.get("building:levels")
    if lv:
        try:
            n = float(str(lv).split()[0])
            if n > 0:
                return n * 3.0
        except ValueError:
            pass
    return None


# ---------------------------------------------------------------------------
# geometry
# ---------------------------------------------------------------------------
def convex_hull(pts: list[tuple[float, float]]) -> list[tuple[float, float]]:
    pts = sorted(set(pts))
    if len(pts) < 3:
        return pts

    def cross(o, a, b):
        return (a[0] - o[0]) * (b[1] - o[1]) - (a[1] - o[1]) * (b[0] - o[0])

    lower: list[tuple[float, float]] = []
    for p in pts:
        while len(lower) >= 2 and cross(lower[-2], lower[-1], p) <= 0:
            lower.pop()
        lower.append(p)
    upper: list[tuple[float, float]] = []
    for p in reversed(pts):
        while len(upper) >= 2 and cross(upper[-2], upper[-1], p) <= 0:
            upper.pop()
        upper.append(p)
    return lower[:-1] + upper[:-1]


def min_area_rect(pts: list[tuple[float, float]]):
    """Rotating calipers: smallest-area rectangle covering pts.

    Returns (cx, cz, width, depth, yaw) with yaw the engine quaternion-Y
    convention (local +x maps to (cos t, 0, -sin t)).
    """
    hull = convex_hull(pts)
    if len(hull) < 3:
        xs = [p[0] for p in pts]
        zs = [p[1] for p in pts]
        return ((min(xs) + max(xs)) / 2, (min(zs) + max(zs)) / 2,
                max(max(xs) - min(xs), 1.0), max(max(zs) - min(zs), 1.0), 0.0)
    best = None
    n = len(hull)
    for i in range(n):
        ax, az = hull[i]
        bx, bz = hull[(i + 1) % n]
        dx, dz = bx - ax, bz - az
        length = math.hypot(dx, dz)
        if length < 1e-9:
            continue
        ux, uz = dx / length, dz / length
        us = [p[0] * ux + p[1] * uz for p in hull]
        vs = [-p[0] * uz + p[1] * ux for p in hull]
        w = max(us) - min(us)
        d = max(vs) - min(vs)
        area = w * d
        if best is None or area < best[0]:
            cxu = (max(us) + min(us)) / 2
            czv = (max(vs) + min(vs)) / 2
            cx = cxu * ux - czv * uz
            cz = cxu * uz + czv * ux
            best = (area, cx, cz, w, d, math.atan2(-uz, ux))
    _, cx, cz, w, d, yaw = best
    return cx, cz, w, d, yaw


def fallback_height(rng: random.Random, area_m2: float) -> float:
    if area_m2 < 800.0:
        return rng.uniform(8.0, 24.0)
    if area_m2 < 2000.0:
        return rng.uniform(24.0, 60.0)
    if area_m2 < 5000.0:
        return rng.uniform(60.0, 120.0)
    return rng.uniform(120.0, 300.0)


class RectGrid:
    """16m hash grid of oriented rects; exact SAT rejection.

    Broadata AABB from the grid cell prefilters candidates, then an exact
    separating-axis test on the two oriented rectangles decides. This avoids
    the conservative AABB over-rejection that cost 48 real buildings when
    neighbouring OSM footprints share walls (2026-11-17).
    """

    CELL = 16.0

    def __init__(self) -> None:
        self.cells: dict[tuple[int, int],
                         list[tuple[float, float, float, float, float]]] = {}

    def insert(self, cx: float, cz: float, bw: float, depth: float,
               yaw: float) -> None:
        ca, sa = math.cos(yaw), math.sin(yaw)
        ex = abs(bw * ca) + abs(depth * sa)
        ez = abs(bw * sa) + abs(depth * ca)
        x0 = int(math.floor((cx - ex / 2) / self.CELL))
        x1 = int(math.floor((cx + ex / 2) / self.CELL))
        z0 = int(math.floor((cz - ez / 2) / self.CELL))
        z1 = int(math.floor((cz + ez / 2) / self.CELL))
        rec = (cx, cz, bw, depth, yaw)
        for ix in range(x0, x1 + 1):
            for iz in range(z0, z1 + 1):
                self.cells.setdefault((ix, iz), []).append(rec)

    @staticmethod
    def _overlap(a, b) -> bool:
        """Exact SAT overlap for two oriented rects (touching = no overlap)."""
        EPS = 0.05  # 5cm tolerance: shared walls are not overlaps
        for r in (a, b):
            ca, sa = math.cos(r[4]), math.sin(r[4])
            for ax, az in ((ca, -sa), (sa, ca)):
                pa = [p[0] * ax + p[1] * az for p in
                      ((a[0] + sx * math.cos(a[4]) * a[2] / 2
                        - sz * math.sin(a[4]) * a[3] / 2,
                        a[1] + sx * math.sin(a[4]) * a[2] / 2
                        + sz * math.cos(a[4]) * a[3] / 2)
                       for sx in (-1, 1) for sz in (-1, 1))]
                pb = [p[0] * ax + p[1] * az for p in
                      ((b[0] + sx * math.cos(b[4]) * b[2] / 2
                        - sz * math.sin(b[4]) * b[3] / 2,
                        b[1] + sx * math.sin(b[4]) * b[2] / 2
                        + sz * math.cos(b[4]) * b[3] / 2)
                       for sx in (-1, 1) for sz in (-1, 1))]
                if max(pa) <= min(pb) + EPS or max(pb) <= min(pa) + EPS:
                    return False
        return True

    def hits(self, cx: float, cz: float, bw: float, depth: float,
             yaw: float) -> bool:
        cand = (cx, cz, bw, depth, yaw)
        ca, sa = math.cos(yaw), math.sin(yaw)
        ex = abs(bw * ca) + abs(depth * sa)
        ez = abs(bw * sa) + abs(depth * ca)
        x0 = int(math.floor((cx - ex / 2) / self.CELL))
        x1 = int(math.floor((cx + ex / 2) / self.CELL))
        z0 = int(math.floor((cz - ez / 2) / self.CELL))
        z1 = int(math.floor((cz + ez / 2) / self.CELL))
        seen = set()
        for ix in range(x0, x1 + 1):
            for iz in range(z0, z1 + 1):
                for rec in self.cells.get((ix, iz), ()):
                    if id(rec) in seen:
                        continue
                    seen.add(id(rec))
                    if self._overlap(cand, rec):
                        return True
        return False


# ---------------------------------------------------------------------------
# calibration
# ---------------------------------------------------------------------------
def calibrate(scene_entities: list[dict], ways: list[dict]) -> tuple:
    """Least-squares fit local = origin + k*(lon,lat) from bld_<id> matches.

    Returns (A, B, C, D, residual_max, pairs) with
      x = A + B*lon, z = C + D*lat.
    """
    by_id = {w["id"]: w for w in ways}
    pairs = []
    for ent in scene_entities:
        name = ent.get("name", "")
        if not name.startswith("bld_"):
            continue
        try:
            wid = int(name[4:])
        except ValueError:
            continue
        w = by_id.get(wid)
        if not w:
            continue
        g = w["geometry"]
        # cg2 pipeline used the footprint BBOX CENTER (verified: fit residual
        # 0.00 m with bbox center vs ~27 m outliers with vertex centroid).
        lon = (min(p["lon"] for p in g) + max(p["lon"] for p in g)) / 2
        lat = (min(p["lat"] for p in g) + max(p["lat"] for p in g)) / 2
        tr = ent["components"]["Transform"]
        pairs.append((lon, lat, tr["position"][0], tr["position"][2]))
    if len(pairs) < 3:
        raise RuntimeError(f"calibration needs >=3 bld_<id> matches, got {len(pairs)}")
    # normal equations for x = A + B*lon and z = C + D*lat (independent)
    sl = sum(p[0] for p in pairs)
    sl2 = sum(p[0] * p[0] for p in pairs)
    sx = sum(p[2] for p in pairs)
    slx = sum(p[0] * p[2] for p in pairs)
    n = len(pairs)
    det = n * sl2 - sl * sl
    if abs(det) < 1e-12:
        raise RuntimeError("degenerate lon spread for calibration")
    B = (n * slx - sl * sx) / det
    A = (sx - B * sl) / n
    st = sum(p[1] for p in pairs)
    st2 = sum(p[1] * p[1] for p in pairs)
    sz = sum(p[3] for p in pairs)
    stz = sum(p[1] * p[3] for p in pairs)
    det = n * st2 - st * st
    if abs(det) < 1e-12:
        raise RuntimeError("degenerate lat spread for calibration")
    D = (n * stz - st * sz) / det
    C = (sz - D * st) / n
    res = max(max(abs(A + B * p[0] - p[2]), abs(C + D * p[1] - p[3]))
              for p in pairs)
    return A, B, C, D, res, pairs


# ---------------------------------------------------------------------------
# main build
# ---------------------------------------------------------------------------
def simplify_polyline(pts: list[tuple[float, float]], tol: float = 1.5
                      ) -> list[tuple[float, float]]:
    """Douglas-Peucker on an (x, z) polyline.

    Keeps curvature that actually matters (>tol metres off the chord) and
    drops the rest; a straight 5-point OSM way collapses to 2 points.
    """
    if len(pts) <= 2:
        return list(pts)
    (x0, z0), (x1, z1) = pts[0], pts[-1]
    dx, dz = x1 - x0, z1 - z0
    cl = math.hypot(dx, dz)
    if cl < 1e-6:
        dmax, idx = -1.0, 0
        for i in range(1, len(pts) - 1):
            d = math.hypot(pts[i][0] - x0, pts[i][1] - z0)
            if d > dmax:
                dmax, idx = d, i
        if dmax <= tol:
            return [pts[0], pts[-1]]
        left = simplify_polyline(pts[:idx + 1], tol)
        right = simplify_polyline(pts[idx:], tol)
        return left[:-1] + right
    dmax, idx = -1.0, 0
    for i in range(1, len(pts) - 1):
        d = abs(dx * (z0 - pts[i][1]) - (x0 - pts[i][0]) * dz) / cl
        if d > dmax:
            dmax, idx = d, i
    if dmax <= tol:
        return [pts[0], pts[-1]]
    left = simplify_polyline(pts[:idx + 1], tol)
    right = simplify_polyline(pts[idx:], tol)
    return left[:-1] + right


def edge_points(e: dict, nm: dict) -> list[tuple[float, float, float]]:
    """Scene-space polyline (x, y, z) of a roadnet edge (1.5 m simplified).

    M-RD-LAYER: y comes from the edge's endpoint nodes (roadnet node.y =
    layer * 7.0 m) interpolated along the simplified polyline's arc length.
    Same-layer bridge decks (both ends equal y) are flat at that elevation;
    ground edges keep y = 0.0 exactly, so the old scene byte layout holds.
    """
    a, b = nm[e["from"]], nm[e["to"]]
    ya = float(a.get("y", 0.0))
    yb = float(b.get("y", 0.0))
    sh = e.get("shape")
    if isinstance(sh, list) and len(sh) >= 3:
        pts = [(float(p[0]), float(p[1])) for p in sh]
    else:
        pts = [(float(a["x"]), float(a["z"])), (float(b["x"]), float(b["z"]))]
    pts = simplify_polyline(pts, 1.5)
    if ya == yb or len(pts) < 2:
        return [(x, ya, z) for (x, z) in pts]
    cum = [0.0]
    for i in range(1, len(pts)):
        cum.append(cum[-1] + math.hypot(pts[i][0] - pts[i - 1][0],
                                        pts[i][1] - pts[i - 1][1]))
    total = cum[-1] if cum[-1] > 0.0 else 1.0
    return [(x, ya + (yb - ya) * cum[i] / total, z)
            for i, (x, z) in enumerate(pts)]


def build_city(scene_path: Path, roadnet_path: Path, osm_paths: list[Path],
               out_path: Path, seed: int, infill_step: float = 0.0,
               infill_wmin: float = 0.0, infill_max: int = 0,
               slab_max: float = 60.0, calib_paths: list[Path] | None = None,
               dem_path: Path | None = None,
               lane_marks_glb: str = "") -> dict:
    scene = json.loads(scene_path.read_text(encoding="utf-8"))
    roadnet = json.loads(roadnet_path.read_text(encoding="utf-8"))
    entities = scene["entities"]
    next_id = int(scene.get("nextID", len(entities) + 1))

    ways = load_building_ways(osm_paths)
    calib_ways = load_building_ways(calib_paths) if calib_paths else []
    A, B, C, D, res, pairs = calibrate(entities, ways + calib_ways)

    # M-DEM0: terrain elevation sampler. Scene coords -> lon/lat via the same
    # least-squares mapping used for placement (x = A + B*lon, z = C + D*lat).
    dem = None
    if dem_path is not None:
        sys.path.insert(0, str(Path(__file__).resolve().parent))
        from dem_terrarium import DemSampler
        dem = DemSampler(dem_path)

    def ground_at(x: float, z: float) -> float:
        if dem is None:
            return 0.0
        return dem.sample((x - A) / B, (z - C) / D)

    # --- M-DEM0b 贴地一致性（2026-11-20）：路/楼/杆件的"地面"必须与渲染
    #     地形面（terrain_gz.glb 的 200 m 格网线性面）同源。此前 slab 贴
    #     ground_at（逐点 DEM），渲染面是格网线性插值——起伏处两者偏差达
    #     米级（实测样例点差 3.3~4.7 m），路面顶面（高出逐点 DEM 仅
    #     0.11 m）成段没入地形面 → 航拍/近景道路不可见（红路实验实锤：
    #     无地形面时路网完整可见，有地形面时成段被吃）。
    #     修复 = 统一基准：高度场直接从 terrain_gz.glb 的格网顶点读取；
    #     roadnet node y = 格网高 + layer*7 回写（LaneGraph/车流/车道线
    #     全链吃 node y 自动贴地）；slab/楼/杆件全部消费同一格网插值。
    _tglb = (Path(__file__).resolve().parent.parent
             / "assets" / "models" / "terrain_gz.glb")
    grid_nx = grid_nz = 0
    grid_x0 = grid_z0 = grid_step = 0.0
    grid_H = None
    if dem_path is not None and _tglb.exists():
        import struct as _struct
        _data = _tglb.read_bytes()
        _ln, _ = _struct.unpack_from("<II", _data, 12)
        _gltf = json.loads(_data[20:20 + _ln])
        _bs = 20 + _ln + 8
        _prim = _gltf["meshes"][0]["primitives"][0]
        _acc = _gltf["accessors"][_prim["attributes"]["POSITION"]]
        _bv = _gltf["bufferViews"][_acc["bufferView"]]
        _off = _bs + _bv.get("byteOffset", 0) + _acc.get("byteOffset", 0)
        _cnt = _acc["count"]
        _vx = [0.0] * _cnt
        _vy = [0.0] * _cnt
        _vz = [0.0] * _cnt
        for _i in range(_cnt):
            _x, _y, _z = _struct.unpack_from("<fff", _data, _off + _i * 12)
            _vx[_i] = _x
            _vy[_i] = _y
            _vz[_i] = _z
        _ux = sorted(set(round(v, 2) for v in _vx))
        _uz = sorted(set(round(v, 2) for v in _vz))
        grid_nx, grid_nz = len(_ux), len(_uz)
        if grid_nx > 1 and grid_nz > 1:
            grid_x0 = _ux[0]
            grid_z0 = _uz[0]
            grid_step = round(_ux[1] - _ux[0], 3)
            # 顶点序 = skin 生成序（for iz for ix）→ H[iz][ix]。
            grid_H = [[_vy[iz * grid_nx + ix] for ix in range(grid_nx)]
                      for iz in range(grid_nz)]

    def grid_height(x: float, z: float) -> float:
        """渲染地形面在该点的插值高度。与 GPU 光栅同公式：同一 200 m 格网、
        同一对角线剖分（skin 的 f 行：三角形 (a,d,b) 与 (a,c,d) 共边 a-d，
        a=(ix,iz) 左上）。高度场缺失时退回 ground_at（legacy 平地恒 0）。"""
        if grid_H is None:
            return ground_at(x, z)
        fx = (x - grid_x0) / grid_step
        fz = (z - grid_z0) / grid_step
        ix = max(0, min(grid_nx - 2, int(math.floor(fx))))
        iz = max(0, min(grid_nz - 2, int(math.floor(fz))))
        tx = min(1.0, max(0.0, fx - ix))
        tz = min(1.0, max(0.0, fz - iz))
        a = grid_H[iz][ix]
        b = grid_H[iz][ix + 1]
        c = grid_H[iz + 1][ix]
        d = grid_H[iz + 1][ix + 1]
        if tx >= tz:                       # 三角形 (a,d,b)
            return a + tz * (d - a) + (tx - tz) * (b - a)
        return a + tx * (d - a) + (tz - tx) * (c - a)   # 三角形 (a,c,d)

    # --- (0) M-DEM0b 幂等重跑：清除旧 road/slab/pier/signal/terrain/
    #     lane_marks 实体（本次重新生成）；楼（bld_/既有 city_box_tier）
    #     保留但 y 重贴格网面。此前重复运行会叠加 road 实体（无清理段），
    #     顺手修掉。---
    stats = {"osm_input": len(ways), "real_added": 0, "dup_scene": 0,
             "infill": 0, "skipped_overlap": 0, "skipped_tiny": 0, "roads": 0,
             "ramps": 0, "signals": 0, "calib_pairs": len(pairs)}
    if dem_path is not None:
        keep = []
        rebased = 0
        for e in entities:
            nm_ = e.get("name", "")
            mf_ = e.get("components", {}).get("Model", {}).get("mesh", "")
            if (nm_.startswith(("road_", "pier_", "sigpole_", "sighead_",
                                "infill_"))
                    or nm_ == "terrain_gz" or nm_ == "lane_marks"
                    or mf_ == "terrain_gz.glb"):
                continue                    # 丢弃，段 (2)(3)(4)(5) 重建
            tr_ = e.get("components", {}).get("Transform")
            if tr_ and (mf_.startswith("city_box_tier")
                        or mf_ == "canton_tower.glb"):
                px_, pz_ = tr_["position"][0], tr_["position"][2]
                h_ = tr_["scale"][1]
                base = grid_height(px_, pz_)
                if mf_ == "canton_tower.glb":
                    tr_["position"][1] = round(base, 2)   # 塔底贴面（模型含基座）
                else:
                    tr_["position"][1] = round(base - 0.5 + h_ / 2, 2)
                rebased += 1
            keep.append(e)
        entities[:] = keep
        stats["rebased"] = rebased
        # roadnet node y = 格网高 + 纯层高（M-DEM0b：贴地基准唯一来源）。
        # LaneGraph/车流/车道线/信号杆全链吃 node y，自动贴地。
        # 幂等：纯层高存 "ly" 字段（C++ 端按 key 读取，多余字段无影响），
        # 否则重复运行每轮都把格网高往 y 上累加（实测 6 轮累计 6 倍格网）。
        for n in roadnet["nodes"]:
            layer_y = float(n.get("ly", n.get("y", 0.0)))
            n["y"] = round(grid_height(float(n["x"]), float(n["z"]))
                           + layer_y, 3)
            n["ly"] = layer_y

    rng = random.Random(seed)
    grid = RectGrid()
    existing_ids = set()
    for ent in entities:
        tr = ent.get("components", {}).get("Transform", {})
        model = ent.get("components", {}).get("Model", {})
        if "city_box_tier" in model.get("mesh", ""):
            p = tr.get("position", [0, 0, 0])
            s = tr.get("scale", [1, 1, 1])
            grid.insert(p[0], p[2], s[0], s[2], 0.0)
        if ent.get("name", "").startswith("bld_"):
            existing_ids.add(ent["name"])

    # --- (1) real OSM buildings (sorted by way id -> deterministic) ---
    for w in ways:
        name = f"bld_{w['id']}"
        # 精细地标已替换：抑制对应 bbbike 灰盒，避免同一地标出现两个。
        if w["id"] in LANDMARK_GREYBOX_WAYS:
            stats["suppressed_landmark"] = stats.get("suppressed_landmark", 0) + 1
            continue
        if name in existing_ids:
            stats["dup_scene"] += 1
            continue
        g = w["geometry"]
        tags = w.get("tags", {})
        pts = [(A + B * p["lon"], C + D * p["lat"]) for p in g]
        area = abs(sum(pts[i][0] * pts[(i + 1) % len(pts)][1]
                       - pts[(i + 1) % len(pts)][0] * pts[i][1]
                       for i in range(len(pts)))) / 2
        if area < 30.0:
            stats["skipped_tiny"] += 1
            continue
        cx, cz, bw, depth, yaw = min_area_rect(pts)
        h = parse_height(tags)
        if h is None:
            h = fallback_height(rng, area)
        ca, sa = math.cos(yaw), math.sin(yaw)
        if grid.hits(cx, cz, bw, depth, yaw):
            stats["skipped_overlap"] += 1
            continue
        ent = {
            "id": next_id, "name": name, "flags": 0, "parent": 0,
            "components": {
                "Model": {"mesh": tier_for(h), "tint": [1.0, 1.0, 1.0]},
                "Transform": {
                    "position": [round(cx, 2),
                                 round(grid_height(cx, cz) - 0.5 + h / 2, 2),
                                 round(cz, 2)],
                    "scale": [round(bw, 2), round(h, 2), round(depth, 2)],
                    "rotation": quat_yaw(yaw),
                },
            },
        }
        if tags.get("name"):
            ent["label"] = tags["name"]
        entities.append(ent)
        next_id += 1
        grid.insert(cx, cz, bw, depth, yaw)
        stats["real_added"] += 1

    # --- (2) procedural infill along both road sides (real map as base,
    #     generate on top: user decision 2026-11-17). Same generator and
    #     conventions as densify_city.py; real buildings already occupy the
    #     rejection grid so infill only fills the gaps. ---
    nm = {n["id"]: n for n in roadnet["nodes"]}
    CLEAR = 14.0        # intersection clearance (both ends)
    SIDEWALK = 3.5      # setback beyond road half-width
    # M-CITY-ROAD: the roadnet is pulled with a 1.2 km pad so interior roads stay
    # connected, but infill must stay inside the real-building extent — otherwise
    # the outskirts eat the whole budget (measured: 361 of 4001 landed centrally)
    # and the core goes sparse. Outside the box: real buildings + roads only.
    _lons = [p["lon"] for w in ways for p in w["geometry"]]
    _lats = [p["lat"] for w in ways for p in w["geometry"]]
    _plon = 40.0 / max(abs(B), 1e-6)
    _plat = 40.0 / max(abs(D), 1e-6)
    _ex = (A + B * (min(_lons) - _plon), A + B * (max(_lons) + _plon))
    _ez = (C + D * (min(_lats) - _plat), C + D * (max(_lats) + _plat))
    bx0, bx1 = min(_ex), max(_ex)
    bz0, bz1 = min(_ez), max(_ez)
    for e in roadnet["edges"]:
        if infill_max and stats["infill"] >= infill_max:
            break
        if e.get("reverse"):
            continue        # twin of a two-way edge: build on the physical side
        w = float(e.get("width", 8.0))
        if infill_wmin and w < infill_wmin:
            continue        # real roadnets are dense: fill along arterials only
        pts = edge_points(e, nm)
        nseg = len(pts) - 1
        for si in range(nseg):
            x0, _y0, z0 = pts[si]
            x1, _y1, z1 = pts[si + 1]
            dx, dz = x1 - x0, z1 - z0
            seglen = math.hypot(dx, dz)
            if seglen < 4.0:
                continue
            ux, uz = dx / seglen, dz / seglen
            yaw = math.atan2(-dz, dx)
            t0 = CLEAR if si == 0 else 0.0
            t1 = CLEAR if si == nseg - 1 else 0.0
            if seglen <= t0 + t1 + 4.0:
                continue
            t = t0
            while t < seglen - t1:
                for side in (1.0, -1.0):
                    depth = rng.uniform(10.0, 22.0)
                    bw = rng.uniform(12.0, 22.0)
                    gap = rng.uniform(4.0, 10.0)
                    h = height_mix(rng)
                    off = w / 2 + SIDEWALK + depth / 2
                    cx = x0 + ux * (t + bw / 2) + (-uz) * side * off
                    cz = z0 + uz * (t + bw / 2) + (ux) * side * off
                    if not (bx0 <= cx <= bx1 and bz0 <= cz <= bz1):
                        continue        # outskirts: real roads, no infill
                    if grid.hits(cx, cz, bw, depth, yaw):
                        stats["skipped_overlap"] += 1
                        continue
                    entities.append({
                        "id": next_id, "name": f"infill_{next_id}", "flags": 0,
                        "parent": 0,
                        "components": {
                            "Model": {"mesh": tier_for(h),
                                      "tint": [1.0, 1.0, 1.0]},
                            "Transform": {
                                "position": [round(cx, 2),
                                             round(grid_height(cx, cz) - 0.5
                                                   + h / 2, 2),
                                             round(cz, 2)],
                                "scale": [round(bw, 2), round(h, 2),
                                          round(depth, 2)],
                                "rotation": quat_yaw(yaw),
                            },
                        },
                    })
                    next_id += 1
                    grid.insert(cx, cz, bw, depth, yaw)
                    stats["infill"] += 1
                if infill_max and stats["infill"] >= infill_max:
                    break
                t += infill_step if infill_step > 0 else (bw + gap)

    # --- (2) road slabs: polyline-aware. A real roadnet edge carries the OSM
    #     way's shape points; laying one straight slab per edge would cut every
    #     curve, so we simplify the polyline (Douglas-Peucker, 1.5 m) and emit
    #     one slab per remaining segment. Legacy straight edges (no shape) keep
    #     the exact previous convention (single slab, scale_x = length + w) so
    #     the already-committed scene rebuilds byte-identically. ---
    nm = {n["id"]: n for n in roadnet["nodes"]}
    for e in roadnet["edges"]:
        if e.get("reverse"):
            continue        # twin of a two-way edge: one slab per physical road
        pts = edge_points(e, nm)
        w = float(e.get("width", 8.0))
        segs = len(pts) - 1
        for si in range(segs):
            x0, y0, z0 = pts[si]
            x1, y1, z1 = pts[si + 1]
            dx = x1 - x0
            dz = z1 - z0
            dy = y1 - y0
            # M-RD-RAMP：3D 弧长——跨层 connector（dy≠0）铺坡面板后，分段
            # 与板长都沿斜面计量。同层 dy==0 时 hypot(dx,dz,0.0) 逐位等于
            # 旧 hypot(dx,dz)（Python hypot 正确舍入），既有基线零漂。
            length = math.hypot(dx, dz, dy)
            if length < 0.6:
                continue
            # M-RD-RAMP：跨层段铺 pitch 倾斜坡面板，但设最小平面长度门槛：
            # 7 m 层高差在 <30 m 平面距离内爬完 = 坡度 >13°，物理不可能
            # （真实匝道纵坡 ≤8%，需 ≥90 m 引桥）。实测 M-RD-LAYER 的 9 m
            # connector 全部平面重合（762 条中位 0.0 m），铺出来是垂直墙；
            # 短陡段一律跳过（车由 LaneGraph y 插值驱动，宁悬空不铺墙），
            # 等全广州 OSM / M-DEM0 带来真实匝道几何后门槛自动放行。
            if abs(dy) > 0.5 and math.hypot(dx, dz) < 30.0:
                stats["ramp_skipped"] = stats.get("ramp_skipped", 0) + 1
                continue
            pitch = math.atan2(dy, math.hypot(dx, dz)) if abs(dy) > 0.5 else 0.0
            # M-CITY-ROAD: cap per-slab length. A 1.1 km straight artery slab has
            # a 158:1 aspect ratio and renders as a bright aliased streak at
            # distance (measured: 361 slabs > 200 m produced white noise in the
            # aerial). Splitting keeps every slab near-square to its width.
            nsub = max(1, int(math.ceil(length / slab_max)))
            sub = length / nsub
            for k in range(nsub):
                t0 = k / nsub
                px0 = x0 + dx * t0
                pz0 = z0 + dz * t0
                px1 = x0 + dx * (t0 + 1.0 / nsub)
                pz1 = z0 + dz * (t0 + 1.0 / nsub)
                py0 = y0 + dy * t0
                py1 = y0 + dy * (t0 + 1.0 / nsub)
                yaw = math.atan2(-(pz1 - pz0), px1 - px0)
                # 高程：段内线性坡的中点高程（车体由 LaneGraph 同一线性插值
                # 驱动，两者贴合），同层仍取层高 + 6 mm 抖动以免相邻 slab
                # 完全共面。M-DEM0b：edge y 已含格网地面高（node y 回写），
                # 这里不再叠加 ground_at——slab 直接落在渲染地形面之上。
                slab_y = (py0 + py1) * 0.5 + 0.05 + ((e["id"] * 7 + si * 3 + k) % 7) * 0.006
                extra = w if (segs == 1 and nsub == 1) else min(w, max(2.0, sub * 0.5))
                # M-RD-RENDER：高架桥面加厚 0.12 -> 1.6 m（实测 0.12 m 薄板
                # 侧视看不出高差）。顶面保持 slab_y+0.06 不变（车体贴顶面行
                # 驶），中心相应下移 (1.6-0.12)/2。M-DEM0b：node y 已含格网
                # 地面高，加厚判定必须扣回格网面取纯层高——否则起伏区地面
                # 层（层 0 但格网 10 m）会被误判成高架，满地长桥墩。
                cx2, cz2 = (px0 + px1) / 2, (pz0 + pz1) / 2
                mid_y = (py0 + py1) * 0.5
                layer_y = mid_y - grid_height(cx2, cz2)
                thick = 1.6 if pitch == 0.0 and layer_y > 1.0 else 0.12
                entities.append({
                    "id": next_id, "name": f"road_{e['id']}"
                    + (f"_{si}_{k}" if (segs > 1 or nsub > 1) else ""),
                    "flags": 0, "parent": 0,
                    "components": {
                        "Model": {"mesh": "road_slab.glb",
                                  "tint": [0.22, 0.22, 0.24]},
                        "Transform": {
                            "position": [round(cx2, 2),
                                         round(slab_y
                                               + (thick - 0.12) / 2, 3),
                                         round(cz2, 2)],
                            "scale": [round(sub + extra, 2), thick, round(w, 2)],
                            "rotation": (quat_pitch_yaw(yaw, pitch)
                                         if pitch != 0.0 else quat_yaw(yaw)),
                        },
                    },
                })
                if pitch != 0.0:
                    stats["ramps"] += 1
                elif thick > 0.5:
                    # M-RD-RENDER：高架桥墩——每块加厚 slab 一根，从地面到
                    # 桥底（顶面多伸 0.1 m 进桥体防缝隙露光；桥底含 6 mm
                    # 抖动）。方柱轴对齐（复用 road_slab.glb 竖放，与
                    # sigpole 同配方）。不进 Jolt（game.exe 只注册
                    # city_box_tier* 为静态盒），碰撞挂账。
                    # M-DEM0b：墩底贴渲染地形面（grid_height），不再从 y=0。
                    deck_bottom = slab_y + 0.06 - thick
                    base_y = grid_height(cx2, cz2)
                    pier_h = deck_bottom - base_y + 0.1
                    entities.append({
                        "id": next_id + 1, "name": f"pier_road_{e['id']}"
                        + (f"_{si}_{k}" if (segs > 1 or nsub > 1) else ""),
                        "flags": 0, "parent": 0,
                        "components": {
                            "Model": {"mesh": "road_slab.glb",
                                      "tint": [0.18, 0.18, 0.19]},
                            "Transform": {
                                "position": [round(cx2, 2),
                                             round(base_y + pier_h / 2, 2),
                                             round(cz2, 2)],
                                "scale": [2.5, round(pier_h, 2), 1.5],
                                "rotation": [0.0, 0.0, 0.0, 1.0],
                            },
                        },
                    })
                    stats["piers"] = stats.get("piers", 0) + 1
                next_id += 2 if thick > 0.5 and pitch == 0.0 else 1
                stats["roads"] += 1

    # --- (3) traffic signal poles: identical to densify_city.py ---
    for n in roadnet["nodes"]:
        if not n.get("signal"):
            continue
        px = n["x"] + 5.5
        pz = n["z"] + 5.5
        entities.append({
            "id": next_id, "name": f"sigpole_{n['id']}", "flags": 0,
            "parent": 0,
            "components": {
                "Model": {"mesh": "road_slab.glb",
                          "tint": [0.15, 0.15, 0.16]},
                "Transform": {
                    "position": [round(px, 2),
                                 round(grid_height(px, pz) + 3.5, 2),
                                 round(pz, 2)],
                    "scale": [0.35, 7.0, 0.35],
                    "rotation": [0.0, 0.0, 0.0, 1.0],
                },
            },
        })
        next_id += 1
        head_tint = ([0.9, 0.12, 0.10] if n["id"] % 2 == 0
                     else [0.15, 0.85, 0.20])
        entities.append({
            "id": next_id, "name": f"sighead_{n['id']}", "flags": 0,
            "parent": 0,
            "components": {
                "Model": {"mesh": "road_slab.glb", "tint": head_tint},
                "Transform": {
                    "position": [round(px, 2),
                                 round(grid_height(px, pz) + 7.4, 2),
                                 round(pz, 2)],
                    "scale": [1.0, 0.8, 0.5],
                    "rotation": [0.0, 0.0, 0.0, 1.0],
                },
            },
        })
        next_id += 1
        stats["signals"] += 1

    # --- (4) M-DEM0: terrain skin. Only with --dem. Without it the city keeps
    # the legacy flat ground slab (bytes preserved). The skin is a regular grid
    # in scene space whose Y comes from the DEM sampler, emitted as OBJ -> glb
    # through the same obj2glb chain the tier boxes use.
    if dem is not None:
        xs = []
        zs = []
        for e in entities:
            nm = e.get("name", "")
            if not (nm.startswith("bld_") or nm.startswith("road_")):
                continue
            tr = e["components"]["Transform"]
            xs.append(tr["position"][0])
            zs.append(tr["position"][2])
        if xs and zs:
            step = 200.0
            margin = 1500.0
            x0 = math.floor((min(xs) - margin) / step) * step
            x1 = math.ceil((max(xs) + margin) / step) * step
            z0 = math.floor((min(zs) - margin) / step) * step
            z1 = math.ceil((max(zs) + margin) / step) * step
            nx = int((x1 - x0) / step) + 1
            nz = int((z1 - z0) / step) + 1
            obj_lines = ["# M-DEM0 terrain grid (real_city.py)",
                         "mtllib terrain_gz.mtl"]
            for iz in range(nz):
                for ix in range(nx):
                    px = x0 + ix * step
                    pz = z0 + iz * step
                    obj_lines.append("v %.2f %.2f %.2f"
                                     % (px, ground_at(px, pz), pz))
            for _ in range(nx * nz):
                obj_lines.append("vn 0 1 0")
            obj_lines.append("vt 0.0 0.0")
            obj_lines.append("usemtl terrain_gz")
            for iz in range(nz - 1):
                for ix in range(nx - 1):
                    a = iz * nx + ix + 1
                    b = a + 1
                    c = a + nx
                    d = c + 1
                    # CCW-from-above (glTF front face = CCW)：(b−a)×(d−b) 须 +Y。
                    # 2026-11-19 修复：原 a/b/d、a/d/c 顺序法线朝 −Y，从上看全
                    # 被背面剔除 → 地形从空中看消失（地下仰视才可见，实验实锤）。
                    obj_lines.append("f %d/%d/%d %d/%d/%d %d/%d/%d"
                                     % (a, 1, a, d, 1, d, b, 1, b))
                    obj_lines.append("f %d/%d/%d %d/%d/%d %d/%d/%d"
                                     % (a, 1, a, c, 1, c, d, 1, d))
            td = Path(out_path).parent
            obj_path = td / "terrain_gz.obj"
            mtl_path = td / "terrain_gz.mtl"
            obj_path.write_text("\n".join(obj_lines) + "\n",
                                encoding="ascii", newline="")
            mtl_path.write_text(
                "# M-DEM0 terrain material\nnewmtl terrain_gz\n"
                "Kd 0.42 0.43 0.40\n", encoding="ascii", newline="")
            try:
                sys.path.insert(0, str(Path(__file__).resolve().parent))
                import obj2glb
                glb_out = Path(__file__).resolve().parent.parent / \
                    "assets" / "models" / "terrain_gz.glb"
                rc = obj2glb.main([str(obj_path), str(glb_out)])
                if rc == 0:
                    entities.append({
                        "id": next_id, "name": "terrain_gz", "flags": 0,
                        "parent": 0,
                        "components": {
                            "Model": {"mesh": "terrain_gz.glb",
                                      "tint": [1.0, 1.0, 1.0]},
                            "Transform": {
                                "position": [0.0, 0.0, 0.0],
                                "scale": [1.0, 1.0, 1.0],
                                "rotation": [0.0, 0.0, 0.0, 1.0],
                            },
                        },
                    })
                    next_id += 1
                    stats["terrain_grid"] = f"{nx}x{nz}@{step:.0f}m"
                else:
                    stats["terrain_grid"] = f"obj2glb rc={rc}"
            except Exception as ex:   # noqa: BLE001
                stats["terrain_grid"] = f"error: {ex}"

    # --- (5) lane marks (M-LANE0): 世界坐标条带 glb 单实体（terrain 同模式），
    #     identity transform；顶点基准 = roadnet 归一坐标系（lane_marks.py 产出）。
    if lane_marks_glb:
        entities.append({
            "id": next_id, "name": "lane_marks", "flags": 0, "parent": 0,
            "components": {
                "Model": {"mesh": lane_marks_glb, "tint": [1.0, 1.0, 1.0]},
                "Transform": {
                    "position": [0.0, 0.0, 0.0],
                    "scale": [1.0, 1.0, 1.0],
                    "rotation": [0.0, 0.0, 0.0, 1.0],
                },
            },
        })
        next_id += 1
        stats["lane_marks"] = lane_marks_glb

    scene["nextID"] = next_id
    # M-DEM0b：node y 已贴格网面（grid_height + layer*7），回写供
    # LaneGraph/车流/车道线（game 端直接读此文件）全链贴地。
    roadnet_path.write_text(json.dumps(roadnet, ensure_ascii=False, indent=1)
                            + "\n", encoding="utf-8", newline="\n")
    out_path.write_text(json.dumps(scene, ensure_ascii=False, indent=1) + "\n",
                        encoding="utf-8", newline="\n")
    stats["calib_residual_m"] = round(res, 3)
    return stats


# ---------------------------------------------------------------------------
# M-DEM0c（2026-11-23，任务 35/36）：地形重建专用链——河道下切 + 城区 25m 局部加密
# ---------------------------------------------------------------------------
def load_water_buckets(water_glb: Path, cell: float = 200.0):
    """water_gz.glb 三角形 XZ → 哈希桶，供格点 in-water 查询（任务 35）。

    返回 in_water(x, z) -> bool 闭包；三角形全部在同一世界帧
    （water_mesh.py --static identity，与 terrain 格网同帧）。
    """
    from city2nanite import load_glb_asset
    pos, _n, _u, idx, _f = load_glb_asset(water_glb)
    buckets: dict[tuple, list] = {}
    for t in range(len(idx) // 3):
        i0, i1, i2 = (idx[3 * t + k] * 3 for k in range(3))
        xs = (pos[i0], pos[i1], pos[i2])
        zs = (pos[i0 + 1], pos[i1 + 1], pos[i2 + 1])
        x_lo, x_hi = min(xs), max(xs)
        z_lo, z_hi = min(zs), max(zs)
        tri = (xs, zs)
        gx0 = math.floor(x_lo / cell)
        gx1 = math.floor(x_hi / cell)
        gz0 = math.floor(z_lo / cell)
        gz1 = math.floor(z_hi / cell)
        for gx in range(gx0, gx1 + 1):
            for gz in range(gz0, gz1 + 1):
                buckets.setdefault((gx, gz), []).append(tri)

    def in_water(x: float, z: float) -> bool:
        b = buckets.get((math.floor(x / cell), math.floor(z / cell)))
        if not b:
            return False
        for (xs, zs) in b:
            ax, az = xs[0], zs[0]
            bx, bz = xs[1], zs[1]
            cx, cz = xs[2], zs[2]
            d1 = (bx - ax) * (z - az) - (bz - az) * (x - ax)
            d2 = (cx - bx) * (z - bz) - (cz - bz) * (x - bx)
            d3 = (ax - cx) * (z - cz) - (az - cz) * (x - cx)
            if (d1 >= 0 and d2 >= 0 and d3 >= 0) or \
                    (d1 <= 0 and d2 <= 0 and d3 <= 0):
                return True
        return False

    return in_water, len(idx) // 3


def _bilinear(grid_H: list, nx: int, nz: int, x0: float, z0: float,
              step: float, x: float, z: float) -> float:
    """规则格网双线性（格点值 grid_H[iz][ix]，域 [x0,x0+(nx-1)*step]×[z0,...]）。"""
    fx = max(0.0, min(nx - 1.0 - 1e-6, (x - x0) / step))
    fz = max(0.0, min(nz - 1.0 - 1e-6, (z - z0) / step))
    ix, iz = int(fx), int(fz)
    tx, tz = fx - ix, fz - iz
    h00 = grid_H[iz][ix]
    h10 = grid_H[iz][ix + 1]
    h01 = grid_H[iz + 1][ix]
    h11 = grid_H[iz + 1][ix + 1]
    return (h00 * (1 - tx) * (1 - tz) + h10 * tx * (1 - tz)
            + h01 * (1 - tx) * tz + h11 * tx * tz)


def build_terrain_only(scene_path: Path, dem_path: Path, osm_paths: list[Path],
                       calib_paths: list[Path] | None,
                       water_glb: Path | None,
                       carve: float, city_step: float,
                       terrain_out: Path) -> int:
    """只重建 terrain_gz.glb（任务 35 河道下切 + 任务 36 城区 25m 局部加密）。

    不触碰 city.scene.real.engine（楼/路/杆件 bytes 保形；高度场统一基准在
    下一次全量 real_city 跑时自然吸收新格网——real_city 高度场直接读
    terrain_gz.glb 格网顶点）。

    覆盖模型 v2（2026-11-24 根本性重写，删除旧「挖洞+回填」补丁路径）：
    - 唯一覆盖规则：全域每个 200m 大格恰好发射一次——楼足迹 bbox 与格
      相交 → 25m 细分（8×8 子格 = 128 三角）；否则 → 粗 quad（2 三角）。
      不存在任何「连带跳过邻居」的跨格耦合。
      （2026-11-24 破案：旧逻辑占用格连带跳 W/S/SW 三邻居粗格、而细分
      只回填占用格本身 → 16035 个 L 形 200m 空格 = 地面 tetris 黑洞根因。
      补丁式挖洞路径整体删除，不再保留。）
    - 占用判定升级：楼足迹（position±scale/2）压到哪格就细化哪格，不再
      用锚点单点判定（锚点在邻格、楼身压进本格的楼不再漏判）。
    - 缝合不变量：细分大格边界子顶点 y=粗格双线性（含 carve 后高度场）
      ——粗/细两表面沿大格边界线逐点重合，零裂缝；内部顶点 y=DEM。
    - 自检闸（2026-11-24 新增，烘焙出口强制）：coarse+fine 必须恰好等于
      域内格总数、每格恰发射一次、三角数守恒 2*coarse+128*fine；违反
      rc=1 拒绝出盘。漏发在出口爆红，不再靠截图事后发现。
    水域格点 y-=carve（35：河床下切，水面高度不动，与河床天然拉开 3m
    不再 z-fight）。
    """
    scene = json.loads(scene_path.read_text(encoding="utf-8"))
    ways = load_building_ways(osm_paths)
    entities = scene["entities"]
    A, B, C, D, _res, _pairs = calibrate(entities, ways)

    from dem_terrarium import DemSampler
    dem = DemSampler(dem_path)

    def ground_at(x: float, z: float) -> float:
        return dem.sample((x - A) / B, (z - C) / D)

    in_water, water_tris = (load_water_buckets(water_glb)
                            if water_glb and water_glb.exists()
                            else (lambda x, z: False, 0))

    # 楼足迹 bbox（占用判定依据）：position±scale/2
    xs, zs = [], []
    bld_boxes = []
    for e in entities:
        nm = e.get("name", "")
        if nm.startswith("bld_") or nm.startswith("road_"):
            tr = e["components"]["Transform"]
            xs.append(tr["position"][0])
            zs.append(tr["position"][2])
            if nm.startswith("bld_"):
                sc = tr.get("scale", [0.0, 0.0, 0.0])
                bld_boxes.append((tr["position"][0] - sc[0] * 0.5,
                                  tr["position"][0] + sc[0] * 0.5,
                                  tr["position"][2] - sc[2] * 0.5,
                                  tr["position"][2] + sc[2] * 0.5))

    step = 200.0
    margin = 1500.0
    x0 = math.floor((min(xs) - margin) / step) * step
    x1 = math.ceil((max(xs) + margin) / step) * step
    z0 = math.floor((min(zs) - margin) / step) * step
    z1 = math.ceil((max(zs) + margin) / step) * step
    nx = int((x1 - x0) / step) + 1
    nz = int((z1 - z0) / step) + 1

    # 占用判定：楼足迹 bbox 与 200m 大格相交即占用（格网索引 0-based，
    # x0/z0 对齐 step 所以负坐标楼位统一走 (v-x0)//step 得非负索引；
    # 足迹 max 端减 epsilon——恰好压在格边界上不算侵入邻格）。
    occupied: set[tuple] = set()
    for bx_lo, bx_hi, bz_lo, bz_hi in bld_boxes:
        ix_lo = int((bx_lo - x0) // step)
        ix_hi = int((bx_hi - x0 - 1e-6) // step)
        iz_lo = int((bz_lo - z0) // step)
        iz_hi = int((bz_hi - z0 - 1e-6) // step)
        for ix in range(ix_lo, ix_hi + 1):
            for iz in range(iz_lo, iz_hi + 1):
                occupied.add((ix, iz))

    # 粗格高度场（DEM + carve）
    grid_H = [[0.0] * nx for _ in range(nz)]
    carved = 0
    for iz in range(nz):
        for ix in range(nx):
            px, pz = x0 + ix * step, z0 + iz * step
            y = ground_at(px, pz)
            if carve > 0 and in_water(px, pz):
                y -= carve
                carved += 1
            grid_H[iz][ix] = y

    obj_lines = ["# M-DEM0c terrain grid (real_city.py --terrain-only)",
                 "mtllib terrain_gz.mtl"]
    vn = 0
    fine_cells = 0
    coarse_cells = 0
    tris_emitted = 0
    emitted: set[tuple] = set()

    # 唯一发射循环：每个大格恰好一次——占用格 25m 细分，其余粗 quad。
    # 无挖洞、无跨格跳过（v2 覆盖模型，2026-11-24）。
    def emit_tri(p1, p2, p3):
        # p*=(x,y,z)；CCW-from-above（2026-11-19 修复口径：法线 +Y）。
        # 2026-11-23 棋盘修复：原 emit_tri(a,d,b) 几何法线朝 −Y（叉积 y 分量
        # = −step²），与声明的 vn 0 1 0 反向 → vis 光栅背面剔除剔掉每个 quad
        # 的第 1 个三角 = terrain 恰好 50% 三角丢失（黑白棋盘，GlbBuilder
        # obj2glb 只搬运不重算）。改 emit_tri(a,b,d)（y 分量 = +step²）。
        # vt/vn 恒 1 占位——landcover UV 由 city2nanite --ground-uv-world 重映射。
        nonlocal vn
        ids = []
        for p in (p1, p2, p3):
            vn += 1
            ids.append(vn)
            obj_lines.append("v %.2f %.2f %.2f" % p)
        obj_lines.append("f %d/1/1 %d/1/1 %d/1/1" % tuple(ids))

    big_cell = 200.0
    sub = int(round(big_cell / city_step)) if city_step > 0 else 0
    for iz in range(nz - 1):
        for ix in range(nx - 1):
            gx, gz = ix, iz
            if sub > 0 and (gx, gz) in occupied:
                # 细分大格：25m 子格；边界子顶点=粗格双线性（缝合零裂缝）
                ox = x0 + gx * step
                oz = z0 + gz * step
                hy = {}
                for jz in range(sub + 1):
                    for jx in range(sub + 1):
                        px = ox + jx * city_step
                        pz = oz + jz * city_step
                        on_edge = (jx == 0 or jx == sub or jz == 0 or jz == sub)
                        y = (_bilinear(grid_H, nx, nz, x0, z0, step, px, pz)
                             if on_edge else ground_at(px, pz))
                        if carve > 0 and in_water(px, pz):
                            y -= carve
                            carved += 1
                        hy[(jx, jz)] = y
                for jz in range(sub):
                    for jx in range(sub):
                        a = (ox + jx * city_step, hy[(jx, jz)],
                             oz + jz * city_step)
                        d = (ox + (jx + 1) * city_step, hy[(jx + 1, jz)],
                             oz + jz * city_step)
                        c = (ox + jx * city_step, hy[(jx, jz + 1)],
                             oz + (jz + 1) * city_step)
                        b = (ox + (jx + 1) * city_step, hy[(jx + 1, jz + 1)],
                             oz + (jz + 1) * city_step)
                        # 2026-11-23 棋盘修复：与粗格同口径——a→b→d / a→c→b
                        # （主对角线 TL–BR，双双 +Y；原 a→d→b 法线 −Y 被背面
                        # 剔除 + a→c→d 反对角线重叠/缺口）。
                        emit_tri(a, b, d)
                        emit_tri(a, c, b)
                fine_cells += 1
                tris_emitted += sub * sub * 2
            else:
                a = (x0 + ix * step, grid_H[iz][ix], z0 + iz * step)
                d = (x0 + (ix + 1) * step, grid_H[iz][ix + 1], z0 + iz * step)
                c = (x0 + ix * step, grid_H[iz + 1][ix], z0 + (iz + 1) * step)
                b = (x0 + (ix + 1) * step, grid_H[iz + 1][ix + 1],
                     z0 + (iz + 1) * step)
                # 2026-11-23 棋盘修复：剖分共用主对角线 TL–BR（与 section 4 的
                # f a d b / f a c d 逐三角等价——那边 d=BR、这边 b=BR）。原第二三角
                # emit_tri(a,c,d)=TL,BL,TR 走反对角线，与 tri1 重叠楔形 + BL 角缺口。
                emit_tri(a, b, d)
                emit_tri(a, c, b)
                coarse_cells += 1
                tris_emitted += 2
            emitted.add((gx, gz))

    # 自检闸（烘焙出口强制）：覆盖完整 + 每格恰一次 + 三角守恒，违反 rc=1
    total_cells = (nx - 1) * (nz - 1)
    gate_errs = []
    if len(emitted) != total_cells:
        gate_errs.append("覆盖缺失 %d 格 (发射 %d / 域内 %d)"
                         % (total_cells - len(emitted), len(emitted), total_cells))
    if coarse_cells + fine_cells != total_cells:
        gate_errs.append("格计数不平 coarse=%d fine=%d sum=%d != %d"
                         % (coarse_cells, fine_cells,
                            coarse_cells + fine_cells, total_cells))
    if tris_emitted != vn // 3:
        gate_errs.append("三角数不守恒 计数=%d 实写=%d"
                         % (tris_emitted, vn // 3))
    if gate_errs:
        for msg in gate_errs:
            print("terrain rebuild GATE FAIL: " + msg)
        return 1

    obj_lines.insert(2, "vn 0 1 0")
    obj_lines.insert(3, "vt 0.0 0.0")

    obj_path = terrain_out.parent / "terrain_gz.obj"
    mtl_path = terrain_out.parent / "terrain_gz.mtl"
    obj_path.write_text("\n".join(obj_lines) + "\n",
                        encoding="ascii", newline="")
    mtl_path.write_text(
        "# M-DEM0 terrain material\nnewmtl terrain_gz\n"
        "Kd 0.42 0.43 0.40\n", encoding="ascii", newline="")
    import obj2glb as _o2g
    rc = _o2g.main([str(obj_path), str(terrain_out)])
    print("terrain rebuild: coarse %dx%d@200m + %d fine cells@%.0fm, "
          "verts=%d, water_tris=%d, carved_pts=%d, obj2glb rc=%d"
          % (nx, nz, fine_cells, city_step if city_step > 0 else 0.0,
             vn, water_tris, carved, rc))
    return 0 if rc == 0 else 1


# ---------------------------------------------------------------------------
# selftest
# ---------------------------------------------------------------------------
def selftest() -> int:
    import tempfile
    with tempfile.TemporaryDirectory() as td:
        td = Path(td)
        # Synthetic frame: 1 deg lon = 102000 m, 1 deg lat = 110540 m.
        # Scene bld_101 at local (1020, 1105.4) built from (lon0+0.01,
        # lat0+0.01); origin lon0=113.0, lat0=23.0 -> fit must recover
        # A=0 (+102000/deg), D=110540/deg with tiny residual.
        def mkway(wid, lon, lat, dlon, dlat, height=""):
            tags = {"building": "yes"}
            if height:
                tags["height"] = height
            hlon, hlat = dlon / 2, dlat / 2
            return {"type": "way", "id": wid, "tags": tags,
                    "geometry": [
                        {"lon": lon - hlon, "lat": lat - hlat},
                        {"lon": lon + hlon, "lat": lat - hlat},
                        {"lon": lon + hlon, "lat": lat + hlat},
                        {"lon": lon - hlon, "lat": lat + hlat},
                    ]}

        LON, LAT = 113.0, 23.0
        scene = {
            "version": 1, "nextID": 4,
            "entities": [
                {"id": 1, "name": "bld_101", "flags": 0, "parent": 0,
                 "components": {
                     "Model": {"mesh": "city_box_tier1.glb",
                               "tint": [1.0, 1.0, 1.0]},
                     "Transform": {
                         "position": [1020.0, 11.0, 1105.4],
                         "scale": [40.0, 22.0, 40.0],
                         "rotation": [0.0, 0.0, 0.0, 1.0]}}},
                {"id": 2, "name": "bld_102", "flags": 0, "parent": 0,
                 "components": {
                     "Model": {"mesh": "city_box_tier1.glb",
                               "tint": [1.0, 1.0, 1.0]},
                     "Transform": {
                         "position": [-1020.0, 8.0, -1105.4],
                         "scale": [30.0, 16.0, 30.0],
                         "rotation": [0.0, 0.0, 0.0, 1.0]}}},
                {"id": 3, "name": "bld_105", "flags": 0, "parent": 0,
                 "components": {
                     "Model": {"mesh": "city_box_tier2.glb",
                               "tint": [1.0, 1.0, 1.0]},
                     "Transform": {
                         "position": [1020.0, 16.0, -1105.4],
                         "scale": [24.0, 32.0, 24.0],
                         "rotation": [0.0, 0.0, 0.0, 1.0]}}},
            ],
        }
        roadnet = {
            "nodes": [{"id": 0, "x": -50.0, "z": 0.0, "kind": "intersection",
                       "signal": True},
                      {"id": 1, "x": 50.0, "z": 0.0, "kind": "intersection",
                       "signal": False}],
            "edges": [{"id": 0, "from": 0, "to": 1, "lanes_per_dir": 1,
                       "speed_limit": 13.9, "width": 8.0}],
        }
        q = {"elements": [
            mkway(101, LON + 0.01, LAT + 0.01, 0.0004, 0.0004),      # dup
            mkway(102, LON - 0.01, LAT - 0.01, 0.0003, 0.0003),      # dup
            mkway(105, LON + 0.01, LAT - 0.01, 0.0002, 0.0002),      # dup
            mkway(103, LON, LAT, 0.0005, 0.0005, height="48.5"),     # new
            mkway(104, LON + 0.02, LAT + 0.02, 0.00005, 0.00005),    # tiny
        ]}
        sp = td / "s.scene"
        sp.write_text(json.dumps(scene), encoding="utf-8")
        rp = td / "r.json"
        rp.write_text(json.dumps(roadnet), encoding="utf-8")
        qp = td / "q.json"
        qp.write_text(json.dumps(q), encoding="utf-8")
        o1 = td / "o1.scene"
        o2 = td / "o2.scene"
        s1 = build_city(sp, rp, [qp], o1, 20260717)
        s2 = build_city(sp, rp, [qp], o2, 20260717)
        b1 = o1.read_bytes()
        assert b1 == o2.read_bytes(), "determinism violated"
        assert s1["calib_residual_m"] < 2.0, s1["calib_residual_m"]
        assert s1["dup_scene"] == 3 and s1["real_added"] == 1, s1
        assert s1["skipped_tiny"] == 1, s1
        d = json.loads(b1.decode("utf-8"))
        new = [e for e in d["entities"] if e["name"] == "bld_103"]
        assert len(new) == 1
        tr = new[0]["components"]["Transform"]
        assert abs(tr["scale"][1] - 48.5) < 1e-6, tr
        # M-DEM0b：楼底贴渲染地形面并埋深 0.5 m 防悬缝（grid_height 缺失
        # 时 = 0，selftest 无 DEM → base=0）。
        assert abs(tr["position"][1] - 23.75) < 1e-6, tr
        # rotated-rect yaw of an axis-aligned quad is ~0 or ~pi/2
        q4 = new[0]["components"]["Transform"]["rotation"]
        ang = 2.0 * math.atan2(q4[1], q4[3])
        assert min(abs(ang), abs(abs(ang) - math.pi)) < math.radians(2), q4
        kinds = {}
        for e in d["entities"]:
            k = e["name"].split("_")[0]
            kinds[k] = kinds.get(k, 0) + 1
        # slab splitting means a 100 m fixture edge may become 2 slabs
        assert kinds.get("road", 0) >= 1 and kinds.get("sigpole") == 1, kinds
        assert kinds.get("infill", 0) > 0, kinds
        # M-RD-RAMP: same-layer slabs keep quat_yaw (zero drift guard).
        for e in d["entities"]:
            if e["name"].startswith("road_"):
                q4 = e["components"]["Transform"]["rotation"]
                assert q4 == quat_yaw(0.0), q4
        # M-RD-RAMP: a cross-layer connector lays a pitched ramp slab
        # (50 m run, 7 m layer rise -> pitch = atan2(7, 50), single slab
        # since 3D length 50.49 < slab_max 60).
        roadnet2 = {
            "nodes": [{"id": 0, "x": -25.0, "z": 0.0, "y": 0.0,
                       "kind": "intersection", "signal": False},
                      {"id": 1, "x": 25.0, "z": 0.0, "y": 7.0,
                       "kind": "intersection", "signal": False}],
            "edges": [{"id": 0, "from": 0, "to": 1, "lanes_per_dir": 1,
                       "speed_limit": 13.9, "width": 8.0}],
        }
        rp2 = td / "r2.json"
        rp2.write_text(json.dumps(roadnet2), encoding="utf-8")
        o3 = td / "o3.scene"
        s3 = build_city(sp, rp2, [qp], o3, 20260717)
        assert s3["ramps"] == 1, s3
        d3 = json.loads(o3.read_bytes().decode("utf-8"))
        ramp = [e for e in d3["entities"] if e["name"].startswith("road_")]
        assert len(ramp) == 1, [e["name"] for e in ramp]
        tr3 = ramp[0]["components"]["Transform"]
        exp3 = quat_pitch_yaw(0.0, math.atan2(7.0, 50.0))
        assert tr3["rotation"] == exp3, (tr3["rotation"], exp3)
        assert abs(tr3["position"][1] - 3.55) < 1e-6, tr3
        assert abs(tr3["scale"][0] - (math.hypot(50.0, 7.0) + 8.0)) < 0.01, tr3
        # M-RD-RAMP: a near-vertical segment (10 m run, 7 m rise -> >35 deg)
        # is skipped, not laid as a wall.
        roadnet3 = {
            "nodes": [{"id": 0, "x": -5.0, "z": 0.0, "y": 0.0,
                       "kind": "intersection", "signal": False},
                      {"id": 1, "x": 5.0, "z": 0.0, "y": 7.0,
                       "kind": "intersection", "signal": False}],
            "edges": [{"id": 0, "from": 0, "to": 1, "lanes_per_dir": 1,
                       "speed_limit": 13.9, "width": 8.0}],
        }
        rp3 = td / "r3.json"
        rp3.write_text(json.dumps(roadnet3), encoding="utf-8")
        o4 = td / "o4.scene"
        s4 = build_city(sp, rp3, [qp], o4, 20260717)
        assert s4["ramp_skipped"] == 1, s4
        d4 = json.loads(o4.read_bytes().decode("utf-8"))
        assert not [e for e in d4["entities"] if e["name"].startswith("road_")]
        # M-RD-RENDER: same-layer elevated edge (y=7) -> deck thickened to
        # 1.6 m (top face kept at slab_y+0.06) + one pier to ground.
        roadnet4 = {
            "nodes": [{"id": 0, "x": -25.0, "z": 0.0, "y": 7.0,
                       "kind": "intersection", "signal": False},
                      {"id": 1, "x": 25.0, "z": 0.0, "y": 7.0,
                       "kind": "intersection", "signal": False}],
            "edges": [{"id": 0, "from": 0, "to": 1, "lanes_per_dir": 1,
                       "speed_limit": 13.9, "width": 8.0}],
        }
        rp4 = td / "r4.json"
        rp4.write_text(json.dumps(roadnet4), encoding="utf-8")
        o5 = td / "o5.scene"
        s5 = build_city(sp, rp4, [qp], o5, 20260717)
        assert s5["roads"] == 1 and s5.get("piers") == 1, s5
        d5 = json.loads(o5.read_bytes().decode("utf-8"))
        deck = [e for e in d5["entities"] if e["name"].startswith("road_")]
        piers = [e for e in d5["entities"] if e["name"].startswith("pier_")]
        assert len(deck) == 1 and len(piers) == 1
        trd = deck[0]["components"]["Transform"]
        assert trd["scale"][1] == 1.6 and trd["position"][1] == 7.79, trd
        trp = piers[0]["components"]["Transform"]
        # deck bottom 5.51 -> pier height 5.61 (0.1 m into deck), center 2.805->2.8
        assert trp["scale"] == [2.5, 5.61, 1.5] and trp["position"][1] == 2.8, trp
        print(f"real_city selftest: PASS (stats={s1})")
    return 0


def main(argv: list[str]) -> int:
    if len(argv) >= 1 and argv[0] == "selftest":
        return selftest()
    if len(argv) >= 1 and argv[0] in ("-h", "--help"):
        print(USAGE)
        return 0
    ap = argparse.ArgumentParser()
    ap.add_argument("--scene", required=True,
                    help="input city.scene (.real.engine for the Guangzhou "
                         "chain); no default — a silently wrong tree would "
                         "overwrite production assets (2026-11-23: the old "
                         "seed-scene default was a transitional leftover)")
    ap.add_argument("--roadnet",
                    help="roadnet json (roadnet.real.json for the Guangzhou "
                         "chain; the 72KB seed roadnet.json is legacy)")
    ap.add_argument("--osm",
                    default=str(REPO_ROOT / "modules/citygen/test/zjx-bld-q*.json"))
    ap.add_argument("--dem",
                    default="",
                    help="DEM grid (.npz from scripts/dem_terrarium.py). "
                         "Buildings/road slabs get lifted to terrain height "
                         "(M-DEM0). Empty = flat y=0 city (legacy bytes).")
    ap.add_argument("--calib-osm",
                    default="",
                    help="extra fixture(s) used ONLY for calibrate anchors "
                         "(bld_<id> matches against scene). Needed when the "
                         "main building fixture has no OSM ids (BBBike "
                         "GeoJSONSeq drops id fields -> synthetic negatives).")
    ap.add_argument("--out",
                    help="output city.scene.real.engine path (required unless "
                         "--terrain-only)")
    ap.add_argument("--seed", type=int, default=20260717)
    ap.add_argument("--infill-step", type=float, default=0.0,
                    help="metres between infill buildings along a road "
                         "(0 = legacy bw+gap walk)")
    ap.add_argument("--infill-width-min", type=float, default=0.0,
                    help="only fill along roads at least this wide (m)")
    ap.add_argument("--infill-max", type=int, default=0,
                    help="cap on generated infill buildings (0 = uncapped)")
    ap.add_argument("--slab-max", type=float, default=60.0,
                    help="max road slab length in metres (long slabs alias)")
    ap.add_argument("--lane-marks", default="",
                    help="lane divider strip glb filename (lane_marks.py "
                         "output, e.g. lane_marks_gz.glb); added as a single "
                         "world-coord entity (M-LANE0). Empty = none.")
    ap.add_argument("--terrain-only", action="store_true",
                    help="M-DEM0c (tasks 35/36): rebuild ONLY terrain_gz.glb "
                         "(water carve + 25m city-cell refinement); the "
                         "scene file is read for entity bboxes but never "
                         "written.")
    ap.add_argument("--water-glb", default="",
                    help="water_gz.glb source for the carve mask "
                         "(--terrain-only; empty = no carve)")
    ap.add_argument("--water-carve", type=float, default=3.0,
                    help="riverbed carve depth in metres (task 35; 0 = off)")
    ap.add_argument("--city-step", type=float, default=25.0,
                    help="refinement step inside occupied 200m cells "
                         "(task 36; 0 = uniform 200m legacy grid)")
    a = ap.parse_args(argv)
    from glob import glob
    paths = sorted(Path(p) for p in glob(a.osm))
    if not paths:
        print(f"real_city: no OSM files match {a.osm}", file=sys.stderr)
        return 2
    calib_paths = (sorted(Path(p) for p in glob(a.calib_osm))
                   if a.calib_osm else None)
    if not a.terrain_only and (not a.roadnet or not a.out):
        print("real_city: --roadnet and --out are required (unless "
              "--terrain-only)", file=sys.stderr)
        return 2
    if a.terrain_only:
        if not a.dem:
            print("real_city: --terrain-only requires --dem", file=sys.stderr)
            return 2
        terrain_out = (REPO_ROOT / "assets" / "models" / "terrain_gz.glb")
        return build_terrain_only(
            Path(a.scene), Path(a.dem), paths, calib_paths,
            Path(a.water_glb) if a.water_glb else None,
            a.water_carve, a.city_step, terrain_out)
    stats = build_city(Path(a.scene), Path(a.roadnet), paths, Path(a.out),
                       a.seed, a.infill_step, a.infill_width_min, a.infill_max,
                       a.slab_max, calib_paths=calib_paths,
                       dem_path=Path(a.dem) if a.dem else None,
                       lane_marks_glb=a.lane_marks)
    print(f"real_city: osm_input={stats['osm_input']} "
          f"real_added={stats['real_added']} dup_scene={stats['dup_scene']} "
          f"infill={stats['infill']} "
          f"skipped_overlap={stats['skipped_overlap']} "
          f"skipped_tiny={stats['skipped_tiny']} "
          f"suppressed_landmark={stats.get('suppressed_landmark', 0)} "
          f"roads={stats['roads']} ramps={stats.get('ramps', 0)} "
          f"piers={stats.get('piers', 0)} signals={stats['signals']} "
          f"calib_pairs={stats['calib_pairs']} "
          f"calib_residual={stats['calib_residual_m']}m")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
