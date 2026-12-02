#!/usr/bin/env python3
"""M-CS1 K2 白体 fixture 资产生成器（COLORSPACE-PLAN Q5 K2 解禁件）。

产出两个入库资产：
  assets/env/const25.hdr      —— 常数 25% 灰环境（Radiance RGBE，1x1，线性 0.25）
  assets/models/white-cube.glb —— 白体立方体（baseColor=1.0 / metallic=0 / roughness=1）

K2 语义：常数 env × 白体 → IBL 漫反射输出 ≈ 0.25 线性 → 出口编码 ≈ 0.25^(1/2.2)
≈ 144/255（漏转 ≈64 / 多转 ≈184——三档判据；像素实测值以基线锚定）。
"""
import json
import math
import struct

HDR_OUT = "assets/env/const25.hdr"
GLB_OUT = "assets/models/white-cube.glb"
LEVEL = 0.25


def rgbe(r, g, b):
    m = max(r, g, b)
    e = int(math.ceil(math.log2(m)))
    s = 256.0 / (2 ** e)
    return bytes([min(255, int(r * s)), min(255, int(g * s)),
                  min(255, int(b * s)), e + 128])


def make_hdr():
    # 64x32 常数像素：球常数 env → IBL 卷积恒等，irradiance = LEVEL 线性。
    # （1x1 会被 env 链 mip downsample 拒绝：「HDR too small to downsample」。）
    header = b"#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y 32 +X 64\n"
    body = rgbe(LEVEL, LEVEL, LEVEL) * (64 * 32)
    open(HDR_OUT, "wb").write(header + body)
    print(HDR_OUT, len(header) + len(body), "bytes")


def make_glb():
    # 单位立方体（中心原点，边长 1）：24 顶点（每面独立法线）+ 36 索引。
    faces = [
        ((0.5, 0, 0), [(0.5, -0.5, -0.5), (0.5, 0.5, -0.5), (0.5, 0.5, 0.5), (0.5, -0.5, 0.5)]),
        ((-0.5, 0, 0), [(-0.5, -0.5, 0.5), (-0.5, 0.5, 0.5), (-0.5, 0.5, -0.5), (-0.5, -0.5, -0.5)]),
        ((0, 0.5, 0), [(-0.5, 0.5, -0.5), (-0.5, 0.5, 0.5), (0.5, 0.5, 0.5), (0.5, 0.5, -0.5)]),
        ((0, -0.5, 0), [(-0.5, -0.5, 0.5), (-0.5, -0.5, -0.5), (0.5, -0.5, -0.5), (0.5, -0.5, 0.5)]),
        ((0, 0, 0.5), [(-0.5, -0.5, 0.5), (0.5, -0.5, 0.5), (0.5, 0.5, 0.5), (-0.5, 0.5, 0.5)]),
        ((0, 0, -0.5), [(0.5, -0.5, -0.5), (-0.5, -0.5, -0.5), (-0.5, 0.5, -0.5), (0.5, 0.5, -0.5)]),
    ]
    pos, nrm, idx = [], [], []
    for n, quad in faces:
        base = len(pos)
        for v in quad:
            pos += v
            nrm += n
        idx += [base, base + 1, base + 2, base, base + 2, base + 3]

    # buffer：POSITION float3 + NORMAL float3 + indices uint32
    pos_bin = struct.pack(f"<{len(pos)}f", *pos)
    nrm_bin = struct.pack(f"<{len(nrm)}f", *nrm)
    idx_bin = struct.pack(f"<{len(idx)}I", *idx)
    pad = (4 - len(idx_bin) % 4) % 4
    idx_bin += b"\x00" * pad
    bin_len = len(pos_bin) + len(nrm_bin) + len(idx_bin)

    bv_pos = {"buffer": 0, "byteOffset": 0, "byteLength": len(pos_bin), "target": 34962}
    bv_nrm = {"buffer": 0, "byteOffset": len(pos_bin), "byteLength": len(nrm_bin), "target": 34962}
    bv_idx = {"buffer": 0, "byteOffset": len(pos_bin) + len(nrm_bin),
              "byteLength": len(idx_bin), "target": 34963}

    gltf = {
        "asset": {"version": "2.0", "generator": "make_cs1_k2_assets.py (M-CS1 K2)"},
        "scene": 0,
        "scenes": [{"nodes": [0]}],
        "nodes": [{"mesh": 0}],
        "meshes": [{"primitives": [{"attributes": {"POSITION": 0, "NORMAL": 1},
                                     "indices": 2, "material": 0}]}],
        "materials": [{"name": "white-matte",
                       "pbrMetallicRoughness": {"baseColorFactor": [1.0, 1.0, 1.0, 1.0],
                                                "metallicFactor": 0.0,
                                                "roughnessFactor": 1.0},
                       "doubleSided": True}],
        "buffers": [{"byteLength": bin_len}],
        "bufferViews": [bv_pos, bv_nrm, bv_idx],
        "accessors": [
            {"bufferView": 0, "componentType": 5126, "count": len(pos) // 3,
             "type": "VEC3", "min": [-0.5] * 3, "max": [0.5] * 3},
            {"bufferView": 1, "componentType": 5126, "count": len(nrm) // 3, "type": "VEC3"},
            {"bufferView": 2, "componentType": 5125, "count": len(idx), "type": "SCALAR"},
        ],
    }
    j = json.dumps(gltf, separators=(",", ":")).encode()
    j += b" " * ((4 - len(j) % 4) % 4)
    total = 12 + 8 + len(j) + 8 + bin_len
    glb = (b"glTF" + struct.pack("<II", 2, total)
           + struct.pack("<II", len(j), 0x4E4F534A) + j
           + struct.pack("<II", bin_len, 0x004E4942) + (pos_bin + nrm_bin + idx_bin))
    open(GLB_OUT, "wb").write(glb)
    print(GLB_OUT, len(glb), "bytes", f"(verts={len(pos)//3} tris={len(idx)//3})")


if __name__ == "__main__":
    make_hdr()
    make_glb()
