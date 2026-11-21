#!/usr/bin/env python3
"""把三座精细地标以 nanite 方式并入 city_gz_full.glb（第 7 个共享材质槽）。

背景（2026-11-20 用户拍板）
--------------------------
bbbike 给三座地标生成的是灰盒（广州塔被标 37 层→111m、东塔 4 层→12m，
真高 600m/530m），精细模型来了以后同一地标出现两个。灰盒已从 scene 删除
（real_city.py LANDMARK_GREYBOX_WAYS 源头抑制），三座精细模型改走 nanite：

  广州塔 = MAX 抠模 facade 版（canton_tower_facade.glb, 8 prim）
  东塔   = UE 高模 facade 版（dongta_facade.glb,       31 prim）
  西塔   = UE 高模 facade 版（xita_facade.glb,         49 prim）

三座的 facade glb 都内嵌同一张幕墙贴图（49175B PNG），所以合并成**一个
primitive / 一个材质槽**（第 7 槽），不按地标数量加槽（kMaxVisMaterials=8，
city_gz_full 已占 6 槽）。

空间口径
--------
city_gz_full.glb 是 city2nanite.py --local 烘焙：tier 楼顶点**减过
naniteOrigin**（= 所有 city_box 实体位置的 min/max 中点，见 game/main.cpp
L425-478），落进 mesh-local 空间；渲染时靠 fp.naniteOffset/naniteEyeShift
换回 ECS 空间。facade glb 顶点是**局部模型坐标**（广州塔 x∈[-105,-76],
z∈[521,549], y 是海拔 0..242），必须先把水平 bbox 中心归零，再平移到
「scene 精细实体 pos − naniteOrigin」，才和 tier 楼同空间。

踩坑（2026-11-20）：第一版漏减 naniteOrigin(12485.9,-5423.5)，地标被画到
ECS 空间 +(12486,-5424) ≈ 12km 外，截图任何机位都看不到。修正后按 scene
实时算 origin（不硬编码），与 game loadCity 同口径。

  lm_0 广州塔 pos=(-356.50, 0, -1831.99)  (= 真实经纬度投影, 残差 0.01)
  lm_1 东塔   pos=(25.50,   0, -710.60)   (scene 摆位)
  西塔无精细实体，用真实经纬度投影 (-520.33, 0, -660.26)

绕序 / 退化三角
---------------
meshlet 锥剔除按几何法线（M-NG0c 坑：地形绕序反→整簇背面剔除→全黑），所以
合并后做绕序一致性检测，必要时翻索引 + 反法线；零面积三角过滤（QEM 会把整
组折叠成 0 三角让 LOD 链失败）。

用法
----
    python scripts/landmarks_to_nanite.py \
        --scene example/cg2-m0/city.scene.real.engine \
        --city assets/models/city_gz_full.glb \
        --models E:/UE_STUDY_2026/nl-engine-citygen/assets/models \
        --out assets/models/city_gz_full_lm.glb
    # 然后 cluster/lod/dag 重建 city_gz_full_lm.nmesh，game --nanite-city 指过去

    python scripts/landmarks_to_nanite.py selftest
"""

import argparse
import array
import json
import struct
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
FLOAT = 5126
UNSIGNED_INT = 5125
ARRAY_BUFFER = 34962
ELEMENT_ARRAY_BUFFER = 34963
TRIANGLES = 4

# 三座地标：(facade glb, 世界落点 x/z in scene roadnet)。落点来自 scene 精细实体 / 真实经纬度投影。
LANDMARKS = [
    ("canton_tower_facade.glb", -356.50, -1831.99),
    ("dongta_facade.glb",         25.50,  -710.60),
    ("xita_facade.glb",         -520.33,  -660.26),
]


def compute_nanite_origin(scene_path):
    """复算 city2nanite.py 的 recentre 原点 = 所有 city_box tier 实体位置
    min/max 中点（game/main.cpp L425-478 同口径，运行时据此还原 ECS 空间）。
    地标顶点必须减这个值，才能和 tier 楼同处 mesh-local 空间。"""
    d = json.loads(Path(scene_path).read_text(encoding="utf-8"))
    xs, zs = [], []
    for e in d["entities"]:
        mesh = str(((e.get("components") or {}).get("Model") or {}).get("mesh", ""))
        if not mesh.startswith("city_box_tier"):
            continue
        p = ((e.get("components") or {}).get("Transform") or {}).get("position")
        if p:
            xs.append(p[0]); zs.append(p[2])
    if not xs:
        raise ValueError("no city_box_tier entities in scene: %s" % scene_path)
    ox, oz = (min(xs) + max(xs)) * 0.5, (min(zs) + max(zs)) * 0.5
    print("nanite origin (from scene) = (%.1f, %.1f), %d tier boxes"
          % (ox, oz, len(xs)))
    return ox, oz


# ---------------------------------------------------------------------------
# GLB 读写（复用 obj2glb 的二进制布局，但不重新编码原 6 槽）
# ---------------------------------------------------------------------------
def read_glb(path):
    raw = Path(path).read_bytes()
    magic, ver, total = struct.unpack("<4sII", raw[:12])
    assert magic == b"glTF" and ver == 2, "not glTF2: %s" % path
    off, js, bin_bytes = 12, None, None
    while off < len(raw):
        clen, ctype = struct.unpack("<II", raw[off:off + 8])
        chunk = raw[off + 8:off + 8 + clen]
        if ctype == 0x4E4F534A:
            js = json.loads(chunk.decode("utf-8"))
        elif ctype == 0x004E4942:
            bin_bytes = chunk
        off += 8 + clen
    assert js is not None and bin_bytes is not None, "glb chunks missing: %s" % path
    return js, bin_bytes


def read_accessor(js, bin_bytes, idx):
    acc = js["accessors"][idx]
    bv = js["bufferViews"][acc["bufferView"]]
    start = bv.get("byteOffset", 0) + acc.get("byteOffset", 0)
    ncomp = {"SCALAR": 1, "VEC2": 2, "VEC3": 3, "VEC4": 4}[acc["type"]]
    fmt = {FLOAT: "f", UNSIGNED_INT: "I", 5123: "H", 5121: "B"}[acc["componentType"]]
    return array.array(fmt, bin_bytes[start:start + acc["count"] * ncomp *
                                      array.array(fmt).itemsize])


def view_slice(js, bin_bytes, bv_idx):
    """按字节原样取一个 bufferView（用于原样搬运旧 prim，不重新解析顶点）。"""
    bv = js["bufferViews"][bv_idx]
    start = bv.get("byteOffset", 0)
    return bytes(bin_bytes[start:start + bv["byteLength"]])


# ---------------------------------------------------------------------------
# 合并三座地标 -> 单 primitive 的 (pos, nor, uv, idx, png_bytes)
# ---------------------------------------------------------------------------
def merge_landmarks(models_dir, origin=(0.0, 0.0), landmarks=LANDMARKS, verbose=True):
    pos_out = array.array("f")
    nor_out = array.array("f")
    uv_out = array.array("f")
    idx_out = array.array("I")
    png = None
    stats = []
    ox, oz = origin

    for fname, wx, wz in landmarks:
        path = Path(models_dir) / fname
        js, binb = read_glb(path)
        prims = [p for m in js["meshes"] for p in m["primitives"]]
        # 本 glb 顶点水平中心（所有 prim 合起来算 bbox）
        xs, zs = [], []
        for p in prims:
            a = read_accessor(js, binb, p["attributes"]["POSITION"])
            xs.extend(a[0::3]); zs.extend(a[2::3])
        cx, cz = (min(xs) + max(xs)) / 2, (min(zs) + max(zs)) / 2
        # scene roadnet 落点 -> mesh-local（减 naniteOrigin，与 tier 楼同空间）
        dx, dz = (wx - ox) - cx, (wz - oz) - cz
        voff = len(pos_out) // 3
        ntri_before = len(idx_out) // 3

        for p in prims:
            ap = read_accessor(js, binb, p["attributes"]["POSITION"])
            an = read_accessor(js, binb, p["attributes"]["NORMAL"])
            au = read_accessor(js, binb, p["attributes"]["TEXCOORD_0"])
            ai = read_accessor(js, binb, p["indices"])
            n = len(ap) // 3
            for i in range(n):
                pos_out.append(ap[3 * i] + dx)
                pos_out.append(ap[3 * i + 1])
                pos_out.append(ap[3 * i + 2] + dz)
            nor_out.extend(an)
            uv_out.extend(au)
            idx_out.extend(int(v) + voff for v in ai)
            voff += n

        # 贴图（三座同一张，取第一张即可）
        if png is None:
            bv = js["bufferViews"][js["images"][0]["bufferView"]]
            st = bv.get("byteOffset", 0)
            png = bytes(binb[st:st + bv["byteLength"]])

        ntri = len(idx_out) // 3 - ntri_before
        stats.append((fname, len(prims), ntri, round(cx, 1), round(cz, 1),
                      round(dx, 1), round(dz, 1)))
        if verbose:
            print("  %-24s prim=%-3d tri=%-7d localCenter=(%8.1f,%8.1f) "
                  "shift=(%9.1f,%9.1f)" % (fname, len(prims), ntri, cx, cz, dx, dz))

    # 绕序一致性（meshlet 锥剔除按几何法线）
    if winding_disagrees(pos_out, nor_out, idx_out):
        if verbose:
            print("  winding disagrees -> flip indices + normals")
        idx_out = flip_winding(idx_out)
        for i in range(len(nor_out)):
            nor_out[i] = -nor_out[i]

    idx_out, dropped = filter_degenerate_tris(pos_out, idx_out)
    if verbose and dropped:
        print("  degenerate tris dropped: %d" % dropped)
    return pos_out, nor_out, uv_out, idx_out, png, stats


def winding_disagrees(pos, nor, idx, sample=20000):
    agree = disagree = 0
    step = max(1, len(idx) // 3 // sample)
    for t in range(0, len(idx) // 3, step):
        i0, i1, i2 = idx[t * 3] * 3, idx[t * 3 + 1] * 3, idx[t * 3 + 2] * 3
        ux, uy, uz = pos[i1] - pos[i0], pos[i1 + 1] - pos[i0 + 1], pos[i1 + 2] - pos[i0 + 2]
        vx, vy, vz = pos[i2] - pos[i0], pos[i2 + 1] - pos[i0 + 1], pos[i2 + 2] - pos[i0 + 2]
        gx, gy, gz = uy * vz - uz * vy, uz * vx - ux * vz, ux * vy - uy * vx
        d = gx * nor[i0] + gy * nor[i0 + 1] + gz * nor[i0 + 2]
        if d > 0: agree += 1
        elif d < 0: disagree += 1
    return disagree > agree


def flip_winding(idx):
    out = array.array("I", idx)
    for t in range(0, len(out), 3):
        out[t + 1], out[t + 2] = out[t + 2], out[t + 1]
    return out


def filter_degenerate_tris(pos, idx):
    kept = array.array("I")
    for t in range(0, len(idx), 3):
        i0, i1, i2 = idx[t] * 3, idx[t + 1] * 3, idx[t + 2] * 3
        ux, uy, uz = pos[i1] - pos[i0], pos[i1 + 1] - pos[i0 + 1], pos[i1 + 2] - pos[i0 + 2]
        vx, vy, vz = pos[i2] - pos[i0], pos[i2 + 1] - pos[i0 + 1], pos[i2 + 2] - pos[i0 + 2]
        cx = uy * vz - uz * vy
        cy = uz * vx - ux * vz
        cz = ux * vy - uy * vx
        if cx * cx + cy * cy + cz * cz > 1e-18:
            kept.extend(int(v) for v in idx[t:t + 3])
    return kept, (len(idx) - len(kept)) // 3


# ---------------------------------------------------------------------------
# 拼装：原 6 prim 字节原样搬入 + 追加第 7 prim
# ---------------------------------------------------------------------------
def append_landmarks(city_glb, out_glb, models_dir, scene_path):
    js, binb = read_glb(city_glb)
    old_prims = js["meshes"][0]["primitives"]
    n_old_prims = len(old_prims)
    n_old_mat = len(js["materials"])
    if n_old_mat >= 8:
        print("ERROR: city glb already has %d materials (kMaxVisMaterials=8)" % n_old_mat)
        return 2
    if any("landmarks" in (m.get("name") or "") for m in js["materials"]):
        print("ERROR: landmarks slot already present; rebuild from pristine city_gz_full.glb")
        return 2

    print("merging 3 landmark facades ...")
    # 契约修复（2026-11-21，方案 B）：origin 优先读 city glb 的 sidecar
    # （city2nanite.py 写出，烘焙侧唯一权威），fallback 才复算 scene。
    origin = None
    sidecar = Path(city_glb).with_suffix(".origin.json")
    if sidecar.exists():
        d = json.loads(sidecar.read_text(encoding="utf-8"))
        origin = (float(d["x"]), float(d["z"]))
        print("nanite origin (from sidecar %s) = (%.1f, %.1f)"
              % (sidecar.name, origin[0], origin[1]))
    else:
        origin = compute_nanite_origin(scene_path)
    pos, nor, uv, idx, png, stats = merge_landmarks(models_dir, origin)
    if png is None:
        print("ERROR: no embedded facade texture found")
        return 2

    # 逐字节重建 BIN：原 binb 原样在前，追加新几何/贴图（4 字节对齐）
    new_bin = bytearray(binb)
    def add_view(data, target=None):
        while len(new_bin) % 4:
            new_bin.append(0)
        offset = len(new_bin)
        new_bin.extend(data)
        view = {"buffer": 0, "byteOffset": offset, "byteLength": len(data)}
        if target is not None:
            view["target"] = target
        js["bufferViews"].append(view)
        return len(js["bufferViews"]) - 1

    # 原 prim 的 bufferView/accessor 索引保持不变——只要原 bufferViews/accessors
    # 数组前面不插入新元素即可（下面全部 append）。
    pv = add_view(pos.tobytes(), ARRAY_BUFFER)
    nv = add_view(nor.tobytes(), ARRAY_BUFFER)
    tv = add_view(uv.tobytes(), ARRAY_BUFFER)
    iv = add_view(idx.tobytes(), ELEMENT_ARRAY_BUFFER)
    texview = add_view(png)
    def add_acc(view, ctype, typ, count, bounds=None):
        acc = {"bufferView": view, "componentType": ctype, "count": count, "type": typ}
        if bounds is not None:
            acc["min"], acc["max"] = bounds
        js["accessors"].append(acc)
        return len(js["accessors"]) - 1
    lo = [min(pos[0::3]), min(pos[1::3]), min(pos[2::3])]
    hi = [max(pos[0::3]), max(pos[1::3]), max(pos[2::3])]
    pa = add_acc(pv, FLOAT, "VEC3", len(pos) // 3, (lo, hi))
    na = add_acc(nv, FLOAT, "VEC3", len(nor) // 3)
    ta = add_acc(tv, FLOAT, "VEC2", len(uv) // 2)
    ia = add_acc(iv, UNSIGNED_INT, "SCALAR", len(idx))

    image = len(js["images"])
    js["images"].append({"bufferView": texview, "mimeType": "image/png"})
    texture = len(js["textures"])
    js["textures"].append({"sampler": 0, "source": image})
    material = len(js["materials"])
    js["materials"].append({
        "name": "landmarks_facade",
        "pbrMetallicRoughness": {
            "baseColorFactor": [1.0, 1.0, 1.0, 1.0],
            "metallicFactor": 0.0, "roughnessFactor": 0.9,
            "baseColorTexture": {"index": texture},
        },
    })
    js["meshes"][0]["primitives"].append({
        "attributes": {"POSITION": pa, "NORMAL": na, "TEXCOORD_0": ta},
        "indices": ia, "material": material, "mode": TRIANGLES,
    })

    while len(new_bin) % 4:
        new_bin.append(0)
    js["buffers"] = [{"byteLength": len(new_bin)}]
    json_bytes = json.dumps(js, separators=(",", ":"), ensure_ascii=False).encode("utf-8")
    json_bytes += b" " * ((4 - len(json_bytes) % 4) % 4)
    total = 12 + 8 + len(json_bytes) + 8 + len(new_bin)
    out = Path(out_glb)
    out.parent.mkdir(parents=True, exist_ok=True)
    with out.open("wb") as f:
        f.write(struct.pack("<III", 0x46546C67, 2, total))
        f.write(struct.pack("<II", len(json_bytes), 0x4E4F534A))
        f.write(json_bytes)
        f.write(struct.pack("<II", len(new_bin), 0x004E4942))
        f.write(new_bin)

    print("wrote %s: %d submeshes (was %d), %d landmark tris, %d bytes"
          % (out, len(js["meshes"][0]["primitives"]), n_old_prims,
             len(idx) // 3, total))
    # origin sidecar 透传给 lm 资产（game 读 assets/meshlets/<stem>.origin.json，
    # 与 nmesh 同名同目录）。
    Path(out_glb).with_suffix(".origin.json").write_text(
        '{\n  "x": %.4f,\n  "z": %.4f\n}\n' % (origin[0], origin[1]),
        encoding="utf-8")
    print("wrote %s.origin.json (origin sidecar passthrough)" % Path(out_glb).stem)
    return 0


def selftest():
    print("landmarks_to_nanite selftest: ", end="")
    # 合成两个极小 prim：局部中心 (5,7) 与 (-3,2)，各自三角绕序正确
    pos = array.array("f", [4, 0, 6, 6, 0, 6, 5, 0, 8,
                            -4, 0, 1, -2, 0, 1, -3, 0, 3])
    nor = array.array("f", [0, 1, 0] * 6)
    uv = array.array("f", [0, 0, 1, 0, 0.5, 1] * 2)
    idx = array.array("I", [0, 1, 2, 3, 4, 5])
    # 各自三角绕序：pos[0]->[1]->[2] = (4,0,6)->(6,0,6)->(5,0,8)
    # 几何法线 = (0,+,0)? cross((2,0,0),(1,0,2)) = (0,-4,0) -> 反。翻转由函数处理。
    flipped = winding_disagrees(pos, nor, idx)
    idx2 = flip_winding(idx) if flipped else idx
    idx2, dropped = filter_degenerate_tris(pos, idx2)
    assert len(idx2) == 6 and dropped == 0, (len(idx2), dropped)
    assert not winding_disagrees(pos, nor, idx2), "winding fix failed"
    print("PASS (winding=%s, degenerate=%d)" % (flipped, dropped))
    return 0


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument("cmd", nargs="?", default="build", help="build | selftest")
    ap.add_argument("--scene", default=str(REPO_ROOT / "example/cg2-m0/city.scene.real.engine"),
                    help="scene to compute naniteOrigin from (same as city2nanite input)")
    ap.add_argument("--city", default=str(REPO_ROOT / "assets/models/city_gz_full.glb"))
    ap.add_argument("--out", default=str(REPO_ROOT / "assets/models/city_gz_full_lm.glb"))
    ap.add_argument("--models", default=str(REPO_ROOT.parent / "nl-engine-citygen/assets/models"))
    args = ap.parse_args(argv)
    if args.cmd == "selftest":
        return selftest()
    return append_landmarks(args.city, args.out, args.models, args.scene)


if __name__ == "__main__":
    sys.exit(main())
