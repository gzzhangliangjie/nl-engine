#!/usr/bin/env python3
"""GLB 字段级对比：prim 数/材质/绕序采样/顶点包围盒。
bug② 下钻：nl_test8_lm.glb vs city_gz_full_lm.glb。
"""
import json
import struct
import sys
from pathlib import Path


def read_glb(path):
    blob = Path(path).read_bytes()
    magic, ver, total = struct.unpack_from("<III", blob, 0)
    assert magic == 0x46546C67, "glTF magic"
    js_len = struct.unpack_from("<I", blob, 12)[0]
    js = json.loads(blob[20:20 + js_len].decode("utf-8"))
    bin_off = 20 + (js_len + 3) // 4 * 4  # JSON chunk 4 字节对齐
    chunk_len, bmagic = struct.unpack_from("<II", blob, bin_off)
    assert bmagic == 0x004E4942, "BIN chunk"
    binb = blob[bin_off + 8:bin_off + 8 + chunk_len]
    return js, binb


def acc_bounds(js, binb, ai):
    a = js["accessors"][ai]
    bv = js["bufferViews"][a["bufferView"]]
    off = bv.get("byteOffset", 0) + a.get("byteOffset", 0)
    n = a["count"]
    comp = {"VEC3": 3, "VEC2": 2, "SCALAR": 1}[a["type"]]
    fmt = {5126: "f", 5125: "I", 5123: "H"}[a["componentType"]]
    sz = struct.calcsize(fmt)
    vals = struct.unpack_from(f"<{n*comp}{fmt}", binb, off)
    if a["type"] == "VEC3":
        xs, ys, zs = vals[0::3], vals[1::3], vals[2::3]
        return (min(xs), max(xs), min(ys), max(ys), min(zs), max(zs))
    return None


for p in sys.argv[1:]:
    js, binb = read_glb(p)
    print(f"== {p} ==")
    print("  materials:", len(js.get("materials", [])),
          [m.get("name", "?") for m in js.get("materials", [])])
    print("  images:", len(js.get("images", [])))
    for mi, m in enumerate(js.get("meshes", [])):
        for pi, prim in enumerate(m["primitives"]):
            pos_ai = prim["attributes"].get("POSITION")
            idx_ai = prim.get("indices")
            b = acc_bounds(js, binb, pos_ai) if pos_ai is not None else None
            ntri = js["accessors"][idx_ai]["count"] // 3 if idx_ai is not None else 0
            mat = prim.get("material")
            print(f"  mesh{mi} prim{pi}: mat={mat} tris={ntri} "
                  f"bounds x[{b[0]:.0f},{b[1]:.0f}] y[{b[2]:.0f},{b[3]:.0f}] z[{b[4]:.0f},{b[5]:.0f}]"
                  if b else f"  mesh{mi} prim{pi}: mat={mat} tris={ntri}")
