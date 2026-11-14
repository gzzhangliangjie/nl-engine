#!/usr/bin/env python3
"""Make assets/models/{signal_post,signal_bead,stop_line}.glb — M-T5 signal
gear (Q-T18=D, TRAFFIC-PLAN §14). Supersedes the M-T4 two-primitive variant
(same chunk-packing lineage; make-signal-post-glb.py renamed/extended).

  signal_post.glb : pole 0.12x3.2x0.12 dark grey + head 0.42x1.05x0.28 white
                    shell (beads are SEPARATE entities so writeBack can tint
                    each lamp colour independently — one tint per entity).
  signal_bead.glb : 0.24x0.24x0.12 white box, centred at origin. Viewer places
                    3 per post (red top / yellow mid / green bottom, CN gauge)
                    on the head +Z face; ModelComponent.tint = bright/dim.
  stop_line.glb   : 1.0(x, across-lane) x 0.05(y) x 0.30(z, along-lane) white
                    slab, centred at origin, y hover applied by viewer.

Head panel normal = +/-Z; entity yaw faces the +Z side toward oncoming traffic.
Single scene per file, no textures — PBR factor materials only (mode 0 and
mode 5 both render it). Deterministic bytes (fixed vertex order, compact JSON).

Usage:
  python scripts/make-signal-gear-glb.py <assets_model_dir>
"""

import json
import os
import struct
import sys


def box(cx, cy, cz, sx, sy, sz):
    """24-vertex cube (per-face normals) + 36 indices, centred at c, size s."""
    hx, hy, hz = sx / 2, sy / 2, sz / 2
    faces = [
        ((1, 0, 0), ((hx, -hy, -hz), (hx, -hy, hz), (hx, hy, hz), (hx, hy, -hz))),
        ((-1, 0, 0), ((-hx, -hy, hz), (-hx, -hy, -hz), (-hx, hy, -hz), (-hx, hy, hz))),
        ((0, 1, 0), ((-hx, hy, -hz), (hx, hy, -hz), (hx, hy, hz), (-hx, hy, hz))),
        ((0, -1, 0), ((-hx, -hy, hz), (hx, -hy, hz), (hx, -hy, -hz), (-hx, -hy, -hz))),
        ((0, 0, 1), ((-hx, -hy, hz), (hx, -hy, hz), (hx, hy, hz), (-hx, hy, hz))),
        ((0, 0, -1), ((hx, -hy, -hz), (-hx, -hy, -hz), (-hx, hy, -hz), (hx, hy, -hz))),
    ]
    pos, nrm, idx = [], [], []
    for n, quad in faces:
        base = len(pos)
        for vx, vy, vz in quad:
            pos.append((vx + cx, vy + cy, vz + cz))
            nrm.append(n)
        idx.extend([base, base + 1, base + 2, base, base + 2, base + 3])
    return pos, nrm, idx


def write_glb(out, parts):
    """parts: list of (name, baseColor[4], pos, nrm, idx) -> one GLB file."""
    bin_data = bytearray()
    layout = []
    for _name, _col, mpos, mnrm, midx in parts:
        while len(bin_data) % 4:
            bin_data.append(0)
        off_p = len(bin_data)
        bin_data += struct.pack(f"<{len(mpos)*3}f",
                                *[v for p in mpos for v in p])
        while len(bin_data) % 4:
            bin_data.append(0)
        off_n = len(bin_data)
        bin_data += struct.pack(f"<{len(mnrm)*3}f",
                                *[v for n in mnrm for v in n])
        while len(bin_data) % 4:
            bin_data.append(0)
        off_i = len(bin_data)
        bin_data += struct.pack(f"<{len(midx)}H", *midx)
        layout.append((len(mpos), off_p, off_n, off_i, len(midx)))

    bin_chunk = bytes(bin_data)

    def accessor(bv, comp, count, mn, mx):
        a = {"bufferView": bv, "componentType": 5126, "count": count,
             "type": comp}
        if mn is not None:
            a["min"], a["max"] = mn, mx
        return a

    buffer_views, accessors, meshes, nodes, mats = [], [], [], [], []
    for mi, (name, col, mpos, mnrm, midx) in enumerate(parts):
        n_v, off_p, off_n, off_i, n_i = layout[mi]
        bv_p = len(buffer_views)
        buffer_views.append({"buffer": 0, "byteOffset": off_p,
                             "byteLength": n_v * 12, "target": 34962})
        bv_n = len(buffer_views)
        buffer_views.append({"buffer": 0, "byteOffset": off_n,
                             "byteLength": n_v * 12, "target": 34962})
        bv_i = len(buffer_views)
        buffer_views.append({"buffer": 0, "byteOffset": off_i,
                             "byteLength": n_i * 2, "target": 34963})
        xs = [p[0] for p in mpos]
        ys = [p[1] for p in mpos]
        zs = [p[2] for p in mpos]
        a_p = len(accessors)
        accessors.append(accessor(bv_p, "VEC3", n_v,
                                  [min(xs), min(ys), min(zs)],
                                  [max(xs), max(ys), max(zs)]))
        a_n = len(accessors)
        accessors.append(accessor(bv_n, "VEC3", n_v, None, None))
        a_i = len(accessors)
        accessors.append({"bufferView": bv_i, "componentType": 5123,
                          "count": n_i, "type": "SCALAR"})
        meshes.append({"primitives": [{
            "attributes": {"POSITION": a_p, "NORMAL": a_n},
            "indices": a_i, "material": mi}]})
        mats.append({"name": name, "pbrMetallicRoughness":
                     {"baseColorFactor": list(col), "metallicFactor": 0.0,
                      "roughnessFactor": 0.5}})
        nodes.append({"mesh": mi, "name": name})

    gltf = {
        "asset": {"version": "2.0",
                  "generator": "nl-engine make-signal-gear-glb"},
        "scene": 0,
        "scenes": [{"nodes": list(range(len(nodes)))}],
        "nodes": nodes,
        "meshes": meshes,
        "materials": mats,
        "accessors": accessors,
        "bufferViews": buffer_views,
        "buffers": [{"byteLength": len(bin_chunk)}],
    }
    js = json.dumps(gltf, separators=(",", ":")).encode("utf-8")
    while len(js) % 4:
        js += b" "
    while len(bin_chunk) % 4:
        bin_chunk += b"\x00"
    total = 12 + 8 + len(js) + 8 + len(bin_chunk)
    with open(out, "wb") as f:
        f.write(struct.pack("<III", 0x46546C67, 2, total))
        f.write(struct.pack("<II", len(js), 0x4E4F534A))
        f.write(js)
        f.write(struct.pack("<II", len(bin_chunk), 0x004E4942))
        f.write(bin_chunk)
    print(f"written {out}: {total} bytes, {len(meshes)} meshes")
    return total


def main() -> int:
    if len(sys.argv) != 2:
        print(__doc__)
        return 2
    out_dir = sys.argv[1]
    if not os.path.isdir(out_dir):
        print(f"not a directory: {out_dir}")
        return 2

    # 杆 + 箱体（珠独立实体；箱体白 = tint 恒白底）
    pole = box(0, 1.6, 0, 0.12, 3.2, 0.12)
    head = box(0, 2.75, 0, 0.42, 1.05, 0.28)
    write_glb(os.path.join(out_dir, "signal_post.glb"), [
        ("pole", (0.15, 0.15, 0.17, 1.0), *pole),
        ("head", (1.0, 1.0, 1.0, 1.0), *head),
    ])
    # 灯珠（0.24 立方扁盒，+Z 出头 0.12；viewer 摆到箱面红上黄中绿下）
    bead = box(0, 0, 0, 0.24, 0.24, 0.12)
    write_glb(os.path.join(out_dir, "signal_bead.glb"), [
        ("bead", (1.0, 1.0, 1.0, 1.0), *bead),
    ])
    # 停车线（1.0 跨道 x 0.05 高 x 0.30 顺道；白）
    line = box(0, 0, 0, 1.0, 0.05, 0.30)
    write_glb(os.path.join(out_dir, "stop_line.glb"), [
        ("stopline", (1.0, 1.0, 1.0, 1.0), *line),
    ])
    return 0


if __name__ == "__main__":
    sys.exit(main())
