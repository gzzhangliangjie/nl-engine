#!/usr/bin/env python3
"""M-NG0：城市楼块 -> 单资产多子网格 GLB（虚拟几何构建链的入口）。

为什么需要这一步
----------------
ECS 城市把每栋楼画成一个 instance（当前 7.3 万 instance / 27 个 batch）。虚拟
几何（Nanite 口径）要的是**一张大网格 + 簇层级**：GPU 端按簇做视锥剔除、按屏幕
误差做 DAG 组原子 cut，一条 indirect draw 出图，不做逐实例提交。所以构建期要把
所有楼实例烘进一份资产：

    tier1/2/3 -> 3 个 primitive -> .nmesh NSUB 3 个子网格
              -> clusterMeta 槽 3 = materialId -> g_materialTable -> 贴图槽

材质复用光栅路径同一批 ambientCG 立面贴图（assets/thirdparty/baseline_refs/textures/ambientcg-facades
/tierN.jpg），所以走 visbuf 之后窗格细节不丢。

几何口径（必须与 renderer 逐位一致）
----------------------------------
实体变换 = T * R * S（core/include/nl/math/math.hpp:mat4TRS，R*S 按列乘 scale）。
基础盒体几何直接从 city_box_tierN.glb 读回（不重算），保证与实例化路径同一批
顶点/UV——UV 是每面一个 0..1 象限，读回来才不会重犯 M-MAT0 那个「20 个顶点塌缩
到 (0,1)」的坑。

用法
----
    python scripts/city2nanite.py \
        --scene example/cg2-m0/city.scene.real.engine \
        --out assets/models/city_gz.glb [--limit N] [--tiers 1,2,3] \
        [--extra road_slab.glb,terrain_gz.glb,canton_tower.glb]
        [--merge terrain_gz.glb:road_slab.glb]

后续（构建链，见 docs/MILESTONES.md M-NG0）：
    nanite-tools cluster assets/models/city_gz.glb -o assets/meshlets/city_gz.nmesh
    nanite-tools lod     assets/meshlets/city_gz.nmesh -o assets/meshlets/city_gz
    nanite-tools dag     assets/meshlets/city_gz
"""

import argparse
import array
import json
import math
import struct
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
TEXTURE_DIR = REPO_ROOT / "assets" / "thirdparty" / "ambientcg-facades"

FLOAT = 5126
UNSIGNED_INT = 5125
ARRAY_BUFFER = 34962
ELEMENT_ARRAY_BUFFER = 34963
TRIANGLES = 4

TIER_NAMES = {1: "tier1", 2: "tier2", 3: "tier3"}

# M-VIS1：立面贴图按实际米制尺寸平铺，避免一张 512² 图被拉到 15~450m 高
# （窗户有整层楼大 / 小楼窗格成马赛克，观感像随手乱放的纸片）。
TIER_UV_TILE_M = 12.0

# M-NG0b：源 glb 没声明 baseColorFactor 时（road_slab 就是）给的兜底色。
# 光栅路径走材质缺省白，但整片路面纯白会把地景冲掉，这里按资产语义给近似值。
EXTRA_FALLBACK_COLOR = {
    "road_slab": [0.17, 0.17, 0.18, 1.0],     # 沥青
    "terrain_gz": [0.42, 0.43, 0.40, 1.0],    # 与 glb 声明同值（显式化）
    "canton_tower": [0.72, 0.74, 0.78, 1.0],  # 塔身冷灰
    # M-LM0：water_gz.glb 自声明纯白 → 珠江+河涌整片烘成白色，航拍里城市
    # 大半是"一坨白"。按珠江水色给暗蓝（经 sRGB 采样路径，视觉为中深蓝）。
    "water_gz": [0.11, 0.21, 0.36, 1.0],      # 江水蓝
}


# ---------------------------------------------------------------------------
# GLB 读：只取 primitive 0 的 POSITION / NORMAL / TEXCOORD_0 / indices
# ---------------------------------------------------------------------------
def _read_accessor(js, bin_bytes, idx):
    acc = js["accessors"][idx]
    bv = js["bufferViews"][acc["bufferView"]]
    start = bv.get("byteOffset", 0) + acc.get("byteOffset", 0)
    count = acc["count"]
    ncomp = {"SCALAR": 1, "VEC2": 2, "VEC3": 3, "VEC4": 4}[acc["type"]]
    fmt = {FLOAT: "f", UNSIGNED_INT: "I", 5123: "H", 5121: "B"}[acc["componentType"]]
    n = count * ncomp
    return array.array(fmt, bin_bytes[start:start + n * array.array(fmt).itemsize])


def load_glb_asset(path):
    """读回资产 primitive 0：(pos, nor, uv, idx, baseColorFactor)。"""
    raw = path.read_bytes()
    magic, ver, total = struct.unpack("<4sII", raw[:12])
    assert magic == b"glTF" and ver == 2, "not a glTF2 binary: %s" % path
    off = 12
    js = None
    bin_bytes = None
    while off < len(raw):
        clen, ctype = struct.unpack("<II", raw[off:off + 8])
        chunk = raw[off + 8:off + 8 + clen]
        if ctype == 0x4E4F534A:
            js = json.loads(chunk.decode("utf-8"))
        elif ctype == 0x004E4942:
            bin_bytes = chunk
        off += 8 + clen
    assert js is not None and bin_bytes is not None, "glb missing chunks: %s" % path
    prim = js["meshes"][0]["primitives"][0]
    attrs = prim["attributes"]
    pos = _read_accessor(js, bin_bytes, attrs["POSITION"])
    nor = _read_accessor(js, bin_bytes, attrs["NORMAL"]) if "NORMAL" in attrs else None
    uv = _read_accessor(js, bin_bytes, attrs["TEXCOORD_0"]) if "TEXCOORD_0" in attrs else None
    idx = _read_accessor(js, bin_bytes, prim["indices"]) if "indices" in prim else None
    # M-NG0b：额外几何（路面/地形/地标）并入时用源 glb 的基色因子，没有材质
    # 声明（canton_tower 就是）则回白，与渲染端「无材质 = 白」同口径。
    factor = None
    mi = prim.get("material")
    if mi is not None and mi < len(js.get("materials", [])):
        factor = (js["materials"][mi].get("pbrMetallicRoughness") or {}).get(
            "baseColorFactor")
    return pos, nor, uv, idx, factor


def load_tier_glb(path):
    """读回基础盒体：返回 (pos, nor, uv, idx)，均为 array。"""
    pos, nor, uv, idx, _f = load_glb_asset(path)
    return pos, nor, uv, idx


# ---------------------------------------------------------------------------
# 变换：T * R * S（与 mat4TRS 同口径）
# ---------------------------------------------------------------------------
def quat_to_mat(q):
    x, y, z, w = q
    xx, yy, zz = x * x, y * y, z * z
    xy, xz, yz = x * y, x * z, y * z
    wx, wy, wz = w * x, w * y, w * z
    return (
        (1 - 2 * (yy + zz), 2 * (xy - wz), 2 * (xz + wy)),
        (2 * (xy + wz), 1 - 2 * (xx + zz), 2 * (yz - wx)),
        (2 * (xz - wy), 2 * (yz + wx), 1 - 2 * (xx + yy)),
    )


def transform_points(pos, rot, scl, tsl):
    r = quat_to_mat(rot)
    sx, sy, sz = scl
    tx, ty, tz = tsl
    out = array.array("f", [0.0]) * len(pos)
    for i in range(0, len(pos), 3):
        px, py, pz = pos[i] * sx, pos[i + 1] * sy, pos[i + 2] * sz
        out[i] = r[0][0] * px + r[0][1] * py + r[0][2] * pz + tx
        out[i + 1] = r[1][0] * px + r[1][1] * py + r[1][2] * pz + ty
        out[i + 2] = r[2][0] * px + r[2][1] * py + r[2][2] * pz + tz
    return out


def transform_normals(nor, rot):
    """盒体面法线是轴对齐的，旋转后仍是单位轴向量（yaw 旋转）。用 R*n 即可；
    非均匀 scale 对轴对齐面的法线方向不产生影响（法线不参与斜切）。"""
    r = quat_to_mat(rot)
    out = array.array("f", [0.0]) * len(nor)
    for i in range(0, len(nor), 3):
        nx, ny, nz = nor[i], nor[i + 1], nor[i + 2]
        out[i] = r[0][0] * nx + r[0][1] * ny + r[0][2] * nz
        out[i + 1] = r[1][0] * nx + r[1][1] * ny + r[1][2] * nz
        out[i + 2] = r[2][0] * nx + r[2][1] * ny + r[2][2] * nz
    return out


# ---------------------------------------------------------------------------
# 快速 primitive 追加（绕开 struct.pack(varargs)：全城 175 万顶点时
# `struct.pack("<%df", *pos)` 会展开 500 万参数，内存与耗时都不可接受）
# ---------------------------------------------------------------------------
def add_primitive_fast(builder, pos, nor, uv, idx, material):
    def bounds(arr, comps):
        lo = [min(arr[c::comps]) for c in range(comps)]
        hi = [max(arr[c::comps]) for c in range(comps)]
        return lo, hi

    pv = builder.add_view(pos.tobytes(), ARRAY_BUFFER)
    nv = builder.add_view(nor.tobytes(), ARRAY_BUFFER)
    tv = builder.add_view(uv.tobytes(), ARRAY_BUFFER)
    iv = builder.add_view(idx.tobytes(), ELEMENT_ARRAY_BUFFER)
    pa = builder.add_accessor(pv, FLOAT, "VEC3", len(pos) // 3, bounds(pos, 3))
    na = builder.add_accessor(nv, FLOAT, "VEC3", len(nor) // 3)
    ta = builder.add_accessor(tv, FLOAT, "VEC2", len(uv) // 2)
    ia = builder.add_accessor(iv, UNSIGNED_INT, "SCALAR", len(idx))
    return {
        "attributes": {"POSITION": pa, "NORMAL": na, "TEXCOORD_0": ta},
        "indices": ia,
        "material": material,
        "mode": TRIANGLES,
    }


# ---------------------------------------------------------------------------
# 实例烘焙：把一份基础几何按实例 transform 摊平成一个大 primitive
#（tier 盒体与额外几何共用，口径必须是同一份，见文件头「几何口径」）。
# ---------------------------------------------------------------------------
def bake_instances(bpos, bnor, buv, bidx, inst, cx, cz):
    nv = len(bpos) // 3
    vcount = nv * len(inst)
    pos = array.array("f", [0.0]) * (vcount * 3)
    nor = array.array("f", [0.0]) * (vcount * 3)
    uv = array.array("f", [0.0]) * (vcount * 2)
    idx = array.array("I", [0]) * (len(bidx) * len(inst))
    for k, (p0, r0, s0, _tint) in enumerate(inst):
        tsl = (p0[0] - cx, p0[1], p0[2] - cz)
        tp = transform_points(bpos, r0, s0, tsl)
        tn = transform_normals(bnor, r0)
        vo = k * nv
        pos[vo * 3:(vo + nv) * 3] = tp
        nor[vo * 3:(vo + nv) * 3] = tn
        uv[vo * 2:(vo + nv) * 2] = buv
        io = k * len(bidx)
        idx[io:io + len(bidx)] = array.array("I", [v + vo for v in bidx])
    return pos, nor, uv, idx


# ---------------------------------------------------------------------------
def filter_degenerate_tris(pos, idx):
    """丢弃零面积三角形（M-NG0b：canton_tower.glb 自带 56 个退化 tri——max 抠模
    遗留。它们落进簇后，QEM 会把该组全部折叠成 0 个三角形，让整条 LOD 链以
    「group NNNN simplified to nothing」失败）。返回过滤后的索引；顶点不动。"""
    kept = array.array("I")
    dropped = 0
    for t in range(0, len(idx), 3):
        i0, i1, i2 = idx[t] * 3, idx[t + 1] * 3, idx[t + 2] * 3
        ux, uy, uz = pos[i1] - pos[i0], pos[i1 + 1] - pos[i0 + 1], pos[i1 + 2] - pos[i0 + 2]
        vx, vy, vz = pos[i2] - pos[i0], pos[i2 + 1] - pos[i0 + 1], pos[i2 + 2] - pos[i0 + 2]
        cx = uy * vz - uz * vy
        cy = uz * vx - ux * vz
        cz = ux * vy - uy * vx
        area2 = cx * cx + cy * cy + cz * cz
        if area2 <= 1e-18:
            dropped += 1
            continue
        # 注意：源 glb 的 indices 可能是 ushort（'H'，road_slab 就是），extend
        # 只接受同 kind 的 array，这里显式转 int 再进 "I" 池。
        kept.extend(int(v) for v in idx[t:t + 3])
    if dropped:
        print("  degenerate tris dropped: %d" % dropped)
    return kept


# ---------------------------------------------------------------------------
def winding_disagrees(pos, nor, idx, sample=20000):
    """检测三角形绕序是否与属性法线相反（M-NG0c：terrain_gz.glb 全部绕序
    朝下——real_city.py 发射 OBJ 时绕序反了，而 obj2glb 只搬运不重算。属性
    法线是 up，但 meshlet 锥剔除用绕序算出的几何法线，从上空看整簇被背面
    剔掉 → pulling 地面全黑；ECS 光栅路径不剔背面所以从未暴露）。"""
    agree = disagree = 0
    step = max(1, len(idx) // 3 // sample)
    for t in range(0, len(idx) // 3, step):
        i0, i1, i2 = idx[t * 3] * 3, idx[t * 3 + 1] * 3, idx[t * 3 + 2] * 3
        ux, uy, uz = pos[i1] - pos[i0], pos[i1 + 1] - pos[i0 + 1], pos[i1 + 2] - pos[i0 + 2]
        vx, vy, vz = pos[i2] - pos[i0], pos[i2 + 1] - pos[i0 + 1], pos[i2 + 2] - pos[i0 + 2]
        gx = uy * vz - uz * vy
        gy = uz * vx - ux * vz
        gz = ux * vy - uy * vx
        d = gx * nor[i0] + gy * nor[i0 + 1] + gz * nor[i0 + 2]
        if d > 0:
            agree += 1
        elif d < 0:
            disagree += 1
    return disagree > agree


def flip_winding(pos, nor, idx):
    """翻转绕序（交换每三角后两个索引）并取反属性法线，使两者一致。"""
    out = array.array("I", idx)
    for t in range(0, len(out), 3):
        out[t + 1], out[t + 2] = out[t + 2], out[t + 1]
    nn = array.array("f", nor)
    for i in range(len(nn)):
        nn[i] = -nn[i]
    return pos, nn, out


# ---------------------------------------------------------------------------
def main(argv=None):
    ap = argparse.ArgumentParser(description="city buildings -> virtual-geometry GLB")
    ap.add_argument("--scene", default="",
                    help="city.scene.real.engine (required unless --only-static)")
    ap.add_argument("--only-static", action="store_true",
                    help="bake only --static assets with identity transform, "
                         "skip building tiers entirely (for split terrain/water "
                         "chains: reuse the same world-UV + texture path as the "
                         "merged mainline so geometry stays bit-identical)")
    ap.add_argument("--out", required=True, help="output .glb (3 primitives)")
    ap.add_argument("--models", default=str(REPO_ROOT / "assets" / "models"),
                    help="directory holding city_box_tierN.glb")
    ap.add_argument("--tiers", default="1,2,3", help="which tiers to bake")
    ap.add_argument("--extra", default="",
                    help="comma-separated assets merged as extra submeshes "
                         "(e.g. road_slab.glb,terrain_gz.glb,canton_tower.glb)")
    ap.add_argument("--merge", default="",
                    help="src.glb:dst.glb — append src geometry into dst's submesh "
                         "(shares dst's material slot; NSUB count unchanged). "
                         "M-NG0c A 方案：地形烘进路面槽，绕开 kMaxVisMaterials=4")
    ap.add_argument("--static", default="",
                    help="comma-separated assets with no scene entities, baked "
                         "once with identity transform (e.g. water_gz.glb — "
                         "geometry already in world coords)")
    ap.add_argument("--ground-texture", default="",
                    help="landcover mega-texture PNG applied to the ground slot "
                         "(merge dst, or road_slab.glb without --merge)")
    ap.add_argument("--ground-uv-world", default="",
                    help="comma-separated extras whose UV becomes world-planar "
                         "(x,z -> uv via --uv-bounds), e.g. "
                         "terrain_gz.glb,road_slab.glb")
    ap.add_argument("--ground-slot", default="",
                    help="which extra's material receives --ground-texture "
                         "(default: --merge dst, or road_slab.glb); M-NG1 后 "
                         "地形/公路/水面可分槽，显式点名地形")
    ap.add_argument("--uv-bounds", default="",
                    help="x0,z0,x1,z1 world bounds matching the ground texture")
    ap.add_argument("--limit", type=int, default=0,
                    help="bake only the first N buildings per tier (pipeline smoke test)")
    ap.add_argument("--local", action="store_true",
                    help="keep world origin (default: recentre to building bbox centre "
                         "so float32 precision stays tight for a 100km city)")
    ap.add_argument("--origin-sidecar", default="",
                    help="X,Z — explicit sidecar origin for --local bakes "
                         "(mainline contract: vertices stay in roadnet frame "
                         "while the sidecar keeps the lm-m0 fixed value; "
                         "check_city_assets gates on it)")
    ap.add_argument("--extra-texture", default="",
                    help="name=path[,...] — PNG texture for an extra's "
                         "material slot, e.g. water_gz=water_tex.png "
                         "(water UVs are 8m world tiles baked by "
                         "water_mesh.py). Without it the slot falls back to "
                         "a 1x1 solid color.")
    args = ap.parse_args(argv)

    # 2026-11-23 bug① 防御：--ground-slot 点名了地面槽却没配 --ground-texture
    # 时，槽会静默落到 1x1 纯色占位（no_landmarks 变体实测：4096² landcover
    # 大贴图丢成 69B 占位）——fail loud 而不是产出坏资产。
    if bool(args.ground_slot) != bool(args.ground_texture) or \
            (args.ground_texture and not args.ground_slot):
        print("ERROR: --ground-texture 与 --ground-slot 必须成对出现"
              "（texture=大贴图 PNG, slot=承接槽的 extra 名）；缺一会静默丢贴图。")
        return 2

    # --extra-texture name=path：extra 槽自带贴图（如 water_gz 的程序水面纹
    # 理 256² 8m 平铺）。缺省 extras 落 1x1 纯色 fallback——有贴图却被烘成
    # 纯色属于静默降质，所以显式点名而不是自动透传（load_glb_asset 不解源
    # 材质贴图，保持轻量）。
    extra_tex = {}
    for kv in filter(None, args.extra_texture.split(",")):
        if "=" not in kv:
            print("ERROR: --extra-texture 需要 name=path 形式: %r" % kv)
            return 2
        k, v = kv.split("=", 1)
        p = Path(v)
        if not p.exists():
            p = Path(args.models) / v  # extras 同口径：相对 models 目录
        if not p.exists():
            print("ERROR: --extra-texture %s: file missing %s" % (k, v))
            return 2
        extra_tex[k] = p

    # 帧契约（2026-11-23 bug② 定案）：主线资产 = roadnet 原帧（--local 行为，
    # city_gz_full.glb 实测未平移；sidecar origin 与顶点无关）。default 的
    # recentre 产出局部帧——同 --pivot 机位下内容整体移位（nl_test8/no_landmarks
    # 变体 sub0..4「不出像素」的真根因）。主线烘链必须带 --local；变体若用
    # default recentre，其 nmesh 不能与主线资产混用同一机位/offset 契约。

    sys.path.insert(0, str(Path(__file__).resolve().parent))
    import obj2glb  # GlbBuilder / add_material 复用，材质内嵌与图片去重同一套

    # --only-static：拆链后的地形/水面各自独立烘（主链瘦回来）。跳过 scene
    # 加载（39MB）与全部楼群 tier，只走 --static 的 world-UV + 贴图烘焙路径，
    # 与主链同口径、顶点逐位一致。
    if args.only_static:
        if not args.static:
            print("ERROR: --only-static needs --static <asset.glb>[,...]")
            return 2
        scene = {"entities": []}
        tiers = []
        print("ONLY-STATIC mode: skip scene + building tiers; bake %s"
              % args.static)
    else:
        if not args.scene:
            print("ERROR: --scene required unless --only-static")
            return 2
        scene = json.loads(Path(args.scene).read_text(encoding="utf-8"))
        tiers = [int(t) for t in args.tiers.split(",") if t.strip()]

    base = {}
    for t in tiers:
        glb = Path(args.models) / ("city_box_%s.glb" % TIER_NAMES[t])
        if not glb.exists():
            print("ERROR: missing base box %s" % glb)
            return 2
        base[t] = load_tier_glb(glb)

    # 收集实例（按 tier 分组）。name 前缀 bld_ 是楼；tier 由 mesh 名决定。
    per_tier = {t: [] for t in tiers}
    degenerate = 0
    for e in scene["entities"]:
        comp = e.get("components") or {}
        model = comp.get("Model")
        if not model:
            continue
        mesh = str(model.get("mesh", ""))
        if not mesh.startswith("city_box_tier"):
            continue
        try:
            t = int(mesh[len("city_box_tier"):-len(".glb")])
        except ValueError:
            continue
        if t not in per_tier:
            continue
        tr = comp.get("Transform") or {}
        pos = tr.get("position") or [0.0, 0.0, 0.0]
        rot = tr.get("rotation") or [0.0, 0.0, 0.0, 1.0]
        scl = tr.get("scale") or [1.0, 1.0, 1.0]
        tint = model.get("tint") or [1.0, 1.0, 1.0]
        # M-NG0b：零体积实例（OSM 高度缺失 → scale.y=0）在光栅路径里本来不可见，
        # 但烘进簇之后是一个退化组，QEM 会把它简化成 0 三角并让整条 LOD 链失败
        #（实测 group 11007）。构建期直接跳过，场景数据不动。
        if min(abs(scl[0]), abs(scl[1]), abs(scl[2])) <= 1e-3:
            degenerate += 1
            continue
        per_tier[t].append((pos, rot, scl, tint))

    if args.limit:
        for t in tiers:
            per_tier[t] = per_tier[t][:args.limit]

    # M-NG0b：额外几何（路面/地形/地标）走同一条实例烘焙，各自一个 primitive
    # = 一个 NSUB 子网格 = 一个材质槽（.nmesh/glb 配对契约要求数量相等）。
    extras = [s.strip() for s in args.extra.split(",") if s.strip()]
    # M-NG0c：merge 源也进 extras（要收集场景实例），但最后不产出独立子网格。
    merge_map = {}
    if args.merge:
        _src, _dst = [s.strip() for s in args.merge.split(":", 1)]
        merge_map[_src] = _dst
        if _src not in extras:
            extras.append(_src)
    per_extra = {name: [] for name in extras}
    # M-NG0c：地面 landcover 大贴图配套参数
    world_uv = set(s.strip() for s in args.ground_uv_world.split(",") if s.strip())
    uvb = ([float(v) for v in args.uv_bounds.split(",")]
           if args.uv_bounds else None)
    if world_uv and not uvb:
        print("ERROR: --ground-uv-world needs --uv-bounds x0,z0,x1,z1")
        return 2
    ground_slot = args.ground_slot or next(iter(merge_map.values()),
                                            "road_slab.glb")
    # M-NG1：--static 资产不在场景实体里（几何已按世界坐标烘焙，如 water_gz.glb），
    # 补进 extras 并给单位变换实例。
    statics = [s.strip() for s in args.static.split(",") if s.strip()]
    for name in statics:
        if name not in extras:
            extras.append(name)
        per_extra[name] = [([0.0, 0.0, 0.0], [0.0, 0.0, 0.0, 1.0],
                            [1.0, 1.0, 1.0], [1.0, 1.0, 1.0])]
    if extras:
        for e in scene["entities"]:
            comp = e.get("components") or {}
            model = comp.get("Model")
            if not model:
                continue
            mesh = str(model.get("mesh", ""))
            if mesh not in per_extra:
                continue
            tr = comp.get("Transform") or {}
            per_extra[mesh].append((tr.get("position") or [0.0, 0.0, 0.0],
                                    tr.get("rotation") or [0.0, 0.0, 0.0, 1.0],
                                    tr.get("scale") or [1.0, 1.0, 1.0],
                                    model.get("tint") or [1.0, 1.0, 1.0]))

    # 世界原点归中：100km 尺度下 float32 有效位只剩 ~8mm，减掉中心后簇包围球与
    # 深度计算的数值条件明显更好（运行时相机一起平移，视觉不变）。
    cx = cz = 0.0
    if not args.local:
        xs, zs = [], []
        for t in tiers:
            for pos, _r, _s, _t in per_tier[t]:
                xs.append(pos[0])
                zs.append(pos[2])
        if xs:
            cx = (min(xs) + max(xs)) * 0.5
            cz = (min(zs) + max(zs)) * 0.5

    builder = obj2glb.GlbBuilder("nl-engine city2nanite.py (M-NG0)")
    primitives = []
    total_tris = 0
    total_inst = 0
    tint_non_white = 0
    # M-VIS2：屋顶面（法线 +Y）拆独立 submesh，共享一个 tier_roof 纯色材质槽
    # ——屋顶不铺立面图（窗格上房顶是"纸片感"来源之一）。shader 侧按 materialId
    # 判屋顶会泄漏到 seed 城（材质槽 0-2 语义不同），必须在烘焙侧拆。
    roof_pos = array.array("f")
    roof_nor = array.array("f")
    roof_uv = array.array("f")
    roof_idx = array.array("I")
    roof_voff = 0
    roof_any = False

    for t in tiers:
        bpos, bnor, buv, bidx = base[t]
        bidx = filter_degenerate_tris(bpos, bidx)
        # M-VIS1：city_box_tier*.glb 的 6 个面绕序与声明法线相反，vis raster
        # (FrontCounterClockwise + CullBack) 把朝外面全剔掉，只剩远侧内壁 →
        # 截图里 73126 栋楼像“折页纸”。只交换三角后两个索引；法线本身朝外
        # 正确，绝不能取反，否则 mode5 NdotL 变负直接黑块。
        for _qi in range(0, len(bidx), 3):
            bidx[_qi + 1], bidx[_qi + 2] = bidx[_qi + 2], bidx[_qi + 1]
        inst = per_tier[t]
        if not inst:
            continue
        # M-VIS2：按基座法线 y 拆立面/屋顶三角形（盒体每面顶点独立，法线
        # 面内恒定，取首顶点即可判面）。
        wall_idx = array.array("I")
        roof_idx0 = array.array("I")
        for _qi in range(0, len(bidx), 3):
            dst = roof_idx0 if bnor[3 * bidx[_qi] + 1] > 0.5 else wall_idx
            dst.extend(bidx[_qi:_qi + 3])
        nv = len(bpos) // 3
        vcount = nv * len(inst)
        pos = array.array("f", [0.0]) * (vcount * 3)
        nor = array.array("f", [0.0]) * (vcount * 3)
        uv = array.array("f", [0.0]) * (vcount * 2)
        idx = array.array("I", [0]) * (len(wall_idx) * len(inst))
        ntri = len(wall_idx) // 3

        for k, (p0, r0, s0, tint) in enumerate(inst):
            tsl = (p0[0] - cx, p0[1], p0[2] - cz)
            tp = transform_points(bpos, r0, s0, tsl)
            tn = transform_normals(bnor, r0)
            vo = k * nv
            pos[vo * 3:(vo + nv) * 3] = tp
            nor[vo * 3:(vo + nv) * 3] = tn
            # M-VIS1：按实例真实米制尺寸平铺 UV；立面竖向量取高度，
            # 横向量取该面朝向的占地边长，屋顶取 x/z 两边。
            for _j in range(nv):
                _u, _v = buv[2 * _j], buv[2 * _j + 1]
                _nx, _ny = bnor[3 * _j], bnor[3 * _j + 1]
                if abs(_ny) < 0.5:
                    _su = (s0[2] if abs(_nx) > 0.5 else s0[0]) / TIER_UV_TILE_M
                    _sv = s0[1] / TIER_UV_TILE_M
                else:
                    _su = s0[0] / TIER_UV_TILE_M
                    _sv = s0[2] / TIER_UV_TILE_M
                uv[(vo + _j) * 2] = _u * _su
                uv[(vo + _j) * 2 + 1] = _v * _sv
            io = k * len(wall_idx)
            idx[io:io + len(wall_idx)] = array.array(
                "I", [v + vo for v in wall_idx])
            if tint != [1.0, 1.0, 1.0]:
                tint_non_white += 1

        tex = TEXTURE_DIR / ("%s.jpg" % TIER_NAMES[t])
        material = builder.add_material(TIER_NAMES[t], [1.0, 1.0, 1.0, 1.0],
                                        tex if tex.exists() else None)
        primitives.append(add_primitive_fast(builder, pos, nor, uv, idx, material))
        total_tris += ntri * len(inst)
        total_inst += len(inst)
        print("  %-6s inst=%-6d tris=%-8d verts=%-8d tex=%s"
              % (TIER_NAMES[t], len(inst), ntri * len(inst), vcount,
                 tex.name if tex.exists() else "(none)"))

        # M-VIS2：屋顶子网格（本 tier 的屋顶三角形，顶点压缩重映射）。
        if roof_idx0:
            roof_any = True
            used = sorted(set(roof_idx0))
            remap = {}
            for _i, _vb in enumerate(used):
                remap[_vb] = _i
            nu = len(used)
            rcount = nu * len(inst)
            rpos = array.array("f", [0.0]) * (rcount * 3)
            rnor = array.array("f", [0.0]) * (rcount * 3)
            ruv = array.array("f", [0.0]) * (rcount * 2)
            ridx = array.array("I", [0]) * (len(roof_idx0) * len(inst))
            sub_p = array.array("f", [0.0]) * (nu * 3)
            sub_n = array.array("f", [0.0]) * (nu * 3)
            for _i, _vb in enumerate(used):
                sub_p[_i * 3:_i * 3 + 3] = bpos[_vb * 3:_vb * 3 + 3]
                sub_n[_i * 3:_i * 3 + 3] = bnor[_vb * 3:_vb * 3 + 3]
            for k, (p0, r0, s0, _tint) in enumerate(inst):
                tsl = (p0[0] - cx, p0[1], p0[2] - cz)
                vo = k * nu
                rpos[vo * 3:(vo + nu) * 3] = transform_points(sub_p, r0, s0, tsl)
                rnor[vo * 3:(vo + nu) * 3] = transform_normals(sub_n, r0)
                # 屋顶 UV 走 x/z 占地边长分支（与立面 UV 公式的 +Y 分支一致）。
                for _i, _vb in enumerate(used):
                    ruv[(vo + _i) * 2] = buv[2 * _vb] * s0[0] / TIER_UV_TILE_M
                    ruv[(vo + _i) * 2 + 1] = buv[2 * _vb + 1] * s0[2] / TIER_UV_TILE_M
                io = k * len(roof_idx0)
                ridx[io:io + len(roof_idx0)] = array.array(
                    "I", [remap[v] + roof_voff + vo for v in roof_idx0])
            roof_pos.extend(rpos)
            roof_nor.extend(rnor)
            roof_uv.extend(ruv)
            roof_idx.extend(ridx)
            roof_voff += rcount
            print("  %-6s roof tris=%-8d verts=%-8d"
                  % (TIER_NAMES[t], len(roof_idx0) // 3 * len(inst), rcount))

    if roof_any:
        roof_mat = builder.add_material_solid("tier_roof", [0.39, 0.40, 0.42])
        primitives.append(add_primitive_fast(
            builder, roof_pos, roof_nor, roof_uv, roof_idx, roof_mat))
        total_tris += len(roof_idx) // 3
        print("  tier_roof merged tris=%d verts=%d"
              % (len(roof_idx) // 3, len(roof_pos) // 3))

    baked = {}
    for name in extras:
        path = Path(args.models) / name
        if not path.exists():
            print("ERROR: missing extra asset %s" % path)
            return 2
        epos, enor, euv, eidx, factor = load_glb_asset(path)
        env = len(epos) // 3
        if enor is None:
            enor = array.array("f", [0.0, 1.0, 0.0]) * env
        if euv is None:
            euv = array.array("f", [0.0, 0.0]) * env
        if eidx is not None and winding_disagrees(epos, enor, eidx):
            print("  %-14s winding disagrees with normals -> flipped"
                  % Path(name).stem)
            epos, enor, eidx = flip_winding(epos, enor, eidx)
        eidx = filter_degenerate_tris(epos, eidx)
        inst = per_extra[name]
        if not inst:
            print("ERROR: extra %s got 0 instances — if it is world-coord "
                  "geometry (terrain/water) it must go through --static, "
                  "not --extra (scene entities reference different files)"
                  % name)
            return 2
        pos, nor, uv, idx = bake_instances(epos, enor, euv, eidx, inst, cx, cz)
        if name in world_uv:
            # 世界平面 UV：x/z 线性映射到 landcover 大贴图（界与栅格化一致，
            # 逐实例从世界坐标重算——实例化的 0..1 像限 UV 在这里没有意义）。
            # recentre 后 pos 已减 (cx,cz)：加回得世界坐标再映射，贴图对位与
            # --local 烘焙逐位一致（2026-11-21 契约修复连带）。
            gx0, gz0, gx1, gz1 = uvb
            nv2 = len(pos) // 3
            uv = array.array("f", [0.0]) * (nv2 * 2)
            for i in range(nv2):
                uv[2 * i] = (pos[3 * i] + cx - gx0) / (gx1 - gx0)
                uv[2 * i + 1] = (pos[3 * i + 2] + cz - gz0) / (gz1 - gz0)
        base_color = list(EXTRA_FALLBACK_COLOR.get(Path(name).stem)
                          or factor or [1.0, 1.0, 1.0, 1.0])
        baked[name] = (pos, nor, uv, idx, base_color, len(inst))

    # M-NG0c：merge —— 源几何并进目标子网格（共用材质槽，NSUB 不变）。
    # 背景：kMaxVisMaterials=4 是 visbuf 寄存器硬上限，地形带第 5 个材质进链
    # 被 exit 挡掉；A 方案 = 地形烘进路面槽（同为纯色材质），先消灭楼间
    # 「无几何纯黑透背景」。merge 源不占材质槽、不产独立 primitive。
    for src, dst in merge_map.items():
        if src not in baked or dst not in baked:
            print("ERROR: --merge %s:%s needs both sides baked (inst=0?)"
                  % (src, dst))
            return 2
        spos, snor, suv, sidx, _sc, _sn = baked[src]
        dpos, dnor, duv, didx, dc, dn = baked[dst]
        voff = len(dpos) // 3
        dpos.extend(spos)
        dnor.extend(snor)
        duv.extend(suv)
        didx.extend(array.array("I", [v + voff for v in sidx]))
        baked[dst] = (dpos, dnor, duv, didx, dc, dn + _sn)
        print("  merged %-14s -> %-14s (+%d tris, slot total %d tris)"
              % (Path(src).stem, Path(dst).stem, len(sidx) // 3, len(didx) // 3))

    for name in extras:
        if name in merge_map:
            continue
        pos, nor, uv, idx, base_color, inst_n = baked[name]
        if args.ground_texture and name == ground_slot:
            # 地面槽：landcover 大贴图（水/林/路的颜色都在图里）
            material = builder.add_material(Path(name).stem, [1.0, 1.0, 1.0, 1.0],
                                            Path(args.ground_texture))
        elif Path(name).stem in extra_tex or name in extra_tex:
            # 显式点名贴图的槽（如 water_gz=water_tex.png）：贴图自着色，
            # factor 白；UV 由源资产自带（水面 8m 世界平铺）。
            tex = extra_tex.get(name) or extra_tex[Path(name).stem]
            material = builder.add_material(Path(name).stem,
                                            [1.0, 1.0, 1.0, 1.0], tex)
        else:
            # 颜色烘进 1x1 纯色纹理：psMatResolve 对无贴图材质 fallback 1x1 白占位，
            # baseColorFactor 不生效（M-NG0b 实测路面全白）。
            material = builder.add_material_solid(Path(name).stem, base_color)
        primitives.append(add_primitive_fast(builder, pos, nor, uv, idx, material))
        tri = len(idx) // 3
        total_tris += tri
        total_inst += inst_n
        print("  %-14s inst=%-6d tris=%-8d verts=%-8d color=%s"
              % (Path(name).stem, inst_n, tri, len(pos) // 3,
                 [round(c, 2) for c in base_color]))

    if not primitives:
        print("ERROR: no city_box_tier* entities in %s" % args.scene)
        return 2

    mesh = len(builder.doc["meshes"])
    builder.doc["meshes"].append({"name": Path(args.out).stem, "primitives": primitives})
    node = len(builder.doc["nodes"])
    builder.doc["nodes"].append({"mesh": mesh, "name": Path(args.out).stem})
    builder.doc["scenes"][0]["nodes"] = [node]

    total, bin_len = builder.write(Path(args.out))
    print("wrote %s (%d bytes, BIN %d bytes): %d submeshes, %d instances, "
          "%d triangles, %d images | recentre=(%.1f, %.1f) tintNonWhite=%d "
          "degenerateSkipped=%d"
          % (args.out, total, bin_len, len(primitives), total_inst, total_tris,
             len(builder.doc["images"]), cx, cz, tint_non_white, degenerate))
    # M-RD-RENDER 契约修复（2026-11-21，用户拍板方案 B）：recentre 原点随资产
    # 携带（sidecar JSON），game / landmarks_to_nanite 读同一份，杜绝三方各自
    # 复算的口径漂移（--local 烘焙 cx=cz=0，sidecar 仍写、语义="零平移"）。
    # 2026-11-23：--origin-sidecar X,Z 允许 --local 原帧烘链显式写契约拍板值
    # （主线 12485.89,-5423.455；check_city_assets 硬闸此值）。
    if args.origin_sidecar:
        try:
            _ox, _oz = (float(v) for v in args.origin_sidecar.split(","))
        except ValueError:
            print("ERROR: --origin-sidecar 需要 X,Z 两个逗号分隔数字")
            return 2
    else:
        _ox, _oz = cx, cz
    origin_path = Path(args.out).with_suffix(".origin.json")
    origin_path.write_text(
        '{\n  "x": %.4f,\n  "z": %.4f\n}\n' % (_ox, _oz), encoding="utf-8")
    print("wrote %s (recentre origin sidecar)" % origin_path)
    return 0


if __name__ == "__main__":
    sys.exit(main())
