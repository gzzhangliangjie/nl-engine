# M-GIV2a: generate minimal glTF 2.0 binary (.glb) test scene for nanite-tools.
# Layout (world units, y-up, origin at scene center):
#   wall A : vertical quad at x=+2.0, y 0..4, z -4..+4   (blocks light from +x)
#   wall B : vertical quad at z=-2.0, y 0..4, x -4..+4   (blocks light from -z)
#   cube 1 : center (-1.5, 0.75, 1.0)  size 1.5  (inside corner, shadowed by A)
#   cube 2 : center ( 0.5, 0.60, 2.0)  size 1.2
#   cube 3 : center ( 1.5, 0.40, 0.5)  size 0.8  (near wall A, hard shadow edge)
# Usage: python make_giv2a_glb.py  -> writes giv2a-scene.glb next to this file.
import json
import struct
import sys
from pathlib import Path

QUAD = [(-1, -1), (1, -1), (1, 1), (-1, 1)]  # ccw when viewed from +axis


def quad(a, b, up="y"):
    """Axis-aligned quad. a/b are (center, half) extents on the plane axes."""
    (ca, ha), (cb, hb) = a, b
    return [
        (ca, 0.0, cb) if up == "y" else (ca, cb, 0.0),
        (ca + ha, 0.0, cb) if up == "y" else (ca + ha, cb, 0.0),
        (ca + ha, 0.0, cb + hb) if up == "y" else (ca + ha, cb + hb, 0.0),
        (ca, 0.0, cb + hb) if up == "y" else (ca, cb + hb, 0.0),
    ]


def box(center, size):
    cx, cy, cz = center
    sx, sy, sz = size[0] / 2, size[1] / 2, size[2] / 2
    v = []
    for dx in (-sx, sx):
        for dy in (-sy, sy):
            for dz in (-sz, sz):
                v.append((cx + dx, cy + dy, cz + dz))
    # 8 vertices: 0(-,-,-) 1(+,-,-) 2(-,+,-) 3(+,+,-) 4(-,-,+) 5(+,-,+) 6(-,+,+) 7(+,+,+)
    quads = [
        (0, 1, 3, 2),  # -z
        (4, 6, 7, 5),  # +z
        (0, 4, 5, 1),  # -y
        (2, 3, 7, 6),  # +y
        (0, 2, 6, 4),  # -x
        (1, 5, 7, 3),  # +x
    ]
    out_v, out_i = [], []
    for q in quads:
        base = len(out_v)
        a, b, c, d = q
        out_v += [v[a], v[b], v[c], v[d]]
        out_i += [base, base + 1, base + 2, base, base + 2, base + 3]
    return out_v, out_i


def normal_of(tri):
    ax, ay, az = tri[1][0] - tri[0][0], tri[1][1] - tri[0][1], tri[1][2] - tri[0][2]
    bx, by, bz = tri[2][0] - tri[0][0], tri[2][1] - tri[0][1], tri[2][2] - tri[0][2]
    nx, ny, nz = ay * bz - az * by, az * bx - ax * bz, ax * by - ay * bx
    ln = (nx * nx + ny * ny + nz * nz) ** 0.5 or 1.0
    return (nx / ln, ny / ln, nz / ln)


prims = []  # list of (verts, indices)

# wall A: plane yz at x=+2 (faces -x toward origin)
va = [(-2.0 + 4.0, 0.0, z) for z in ()]  # placeholder (unused)
wall_a = []
for z in (-4.0, 4.0):
    pass
wall_a_verts = [(2.0, 0.0, -4.0), (2.0, 0.0, 4.0), (2.0, 4.0, 4.0), (2.0, 4.0, -4.0)]
prims.append((wall_a_verts, [0, 1, 2, 0, 2, 3]))

# wall B: plane xy at z=-2 (faces +z toward origin)
wall_b_verts = [(-4.0, 0.0, -2.0), (4.0, 0.0, -2.0), (4.0, 4.0, -2.0), (-4.0, 4.0, -2.0)]
prims.append((wall_b_verts, [0, 1, 2, 0, 2, 3]))

# cubes
for center, size in (
    ((-1.5, 0.75, 1.0), (1.5, 1.5, 1.5)),
    ((0.5, 0.60, 2.0), (1.2, 1.2, 1.2)),
    ((1.5, 0.40, 0.5), (0.8, 0.8, 0.8)),
):
    v, i = box(center, size)
    prims.append((v, i))

# build single primitive list with positions/indices (normals per-face)
positions, indices = [], []
for verts, idx in prims:
    base = len(positions)
    positions += verts
    indices += [base + k for k in idx]

# per-vertex flat normals from triangle winding
normals = [(0.0, 0.0, 0.0)] * len(positions)
for t in range(0, len(indices), 3):
    a, b, c = indices[t], indices[t + 1], indices[t + 2]
    n = normal_of([positions[a], positions[b], positions[c]])
    for k in (a, b, c):
        normals[k] = n

# ---- glTF binary packaging (standard library only) ----
bin_items = []


def acc(view_index, data, comp_type, count, acc_type):
    bin_items.append(data)
    return {
        "bufferView": view_index,
        "byteOffset": 0,  # patched later (offset into bufferView)
        "componentType": comp_type,
        "count": count,
        "type": acc_type,
    }


pos_b = struct.pack("<%df" % (len(positions) * 3), *[x for v in positions for x in v])
nrm_b = struct.pack("<%df" % (len(normals) * 3), *[x for v in normals for x in v])
idx_b = struct.pack("<%dI" % len(indices), *indices)

a_pos = acc(0, pos_b, 5126, len(positions), "VEC3")
a_nrm = acc(1, nrm_b, 5126, len(normals), "VEC3")
a_idx = acc(2, idx_b, 5125, len(indices), "SCALAR")

offset = 0
for item in bin_items:
    pad = (4 - offset % 4) % 4
    offset += pad + len(item)
# patch bufferView.byteOffset with padding-aware walk
off = 0
for a_item, a_dict in zip(bin_items, (a_pos, a_nrm, a_idx)):
    pad = (4 - off % 4) % 4
    off += pad
    off += len(a_item)
bin_total = off

gltf = {
    "asset": {"version": "2.0", "generator": "make_giv2a_glb.py (M-GIV2a)"},
    "scene": 0,
    "scenes": [{"nodes": [0]}],
    "nodes": [{"mesh": 0, "name": "giv2a-scene"}],
    "meshes": [
        {
            "name": "giv2a-scene",
            "primitives": [
                {
                    "attributes": {"POSITION": 0, "NORMAL": 1},
                    "indices": 2,
                    "material": 0,
                    "mode": 4,
                }
            ],
        }
    ],
    "materials": [
        {
            "name": "mat0",
            "pbrMetallicRoughness": {"baseColorFactor": [0.7, 0.7, 0.7, 1.0]},
            "doubleSided": True,
        }
    ],
    "accessors": [a_pos, a_nrm, a_idx],
    "buffers": [{"byteLength": bin_total}],
    "bufferViews": [
        {"buffer": 0, "byteOffset": 0, "byteLength": len(pos_b)},
        {"buffer": 0, "byteOffset": len(pos_b), "byteLength": len(nrm_b)},
        {"buffer": 0, "byteOffset": len(pos_b) + len(nrm_b), "byteLength": len(idx_b)},
    ],
}

js = json.dumps(gltf, separators=(",", ":")).encode("utf-8")
js_pad = b" " * ((4 - len(js) % 4) % 4)
bin_pad = b"\x00" * ((4 - bin_total % 4) % 4)

total = 12 + 8 + len(js) + len(js_pad) + 8 + bin_total + len(bin_pad)
out = Path(__file__).with_name("giv2a-scene.glb")
out.write_bytes(
    struct.pack("<4sII", b"glTF", 2, total)
    + struct.pack("<I4s", len(js) + len(js_pad), b"JSON")
    + js
    + js_pad
    + struct.pack("<I4s", bin_total + len(bin_pad), b"BIN\0")
    + b"".join(bin_items)
    + bin_pad
)
print("wrote", out, out.stat().st_size, "bytes; verts", len(positions), "tris", len(indices) // 3)
