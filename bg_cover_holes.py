#!/usr/bin/env python3
"""terrain glb XZ 覆盖洞检测：找内部未覆盖的 200m 格网 cell（= 渲染黑洞候选）。"""
import struct, json, array, sys
from pathlib import Path

GLB = Path(r"E:\UE_STUDY_2026\nl-engine\assets\models\terrain_gz_vg.glb")
CELL = 200.0

b = GLB.read_bytes()
off = 12
clen, _ = struct.unpack_from('<II', b, off)
js = json.loads(b[off+8:off+8+clen]); off += 8 + clen
bin_off = off + 8
accs = js['accessors']; bvs = js['bufferViews']

cov = set()
xmin = ymin = zmin = float('inf'); xmax = ymax = zmax = float('-inf')
tri_total = 0
for prim in js['meshes'][0]['primitives']:
    acc = accs[prim['indices']]
    dv = bvs[acc['bufferView']]
    start = bin_off + dv.get('byteOffset', 0) + acc.get('byteOffset', 0)
    cnt = acc['count']; ca = acc['componentType']
    fmt = 'H' if ca == 5123 else 'I'
    idxs = array.array(fmt); idxs.frombytes(b[start:start+cnt*struct.calcsize(fmt)])
    pa = accs[prim['attributes']['POSITION']]
    pbv = bvs[pa['bufferView']]
    pstart = bin_off + pbv.get('byteOffset', 0) + pa.get('byteOffset', 0)
    pos = array.array('f'); pos.frombytes(b[pstart:pstart+pa['count']*12])
    tri_total += cnt // 3
    for t in range(0, cnt, 3):
        for k in (idxs[t], idxs[t+1], idxs[t+2]):
            x = pos[k*3]; y = pos[k*3+1]; z = pos[k*3+2]
            if x < xmin: xmin = x
            if x > xmax: xmax = x
            if y < ymin: ymin = y
            if y > ymax: ymax = y
            if z < zmin: zmin = z
            if z > zmax: zmax = z
        xs = [pos[idxs[t+j]*3] for j in range(3)]
        zs = [pos[idxs[t+j]*3+2] for j in range(3)]
        ix0 = int(min(xs)//CELL); ix1 = int(max(xs)//CELL)
        iz0 = int(min(zs)//CELL); iz1 = int(max(zs)//CELL)
        for ix in range(ix0, ix1+1):
            for iz in range(iz0, iz1+1):
                cov.add((ix, iz))
print(f"三角={tri_total} X[{xmin:.0f},{xmax:.0f}] Y[{ymin:.1f},{ymax:.1f}] Z[{zmin:.0f},{zmax:.0f}]")
print(f"覆盖 cell={len(cov)}")

ix0g = int(xmin//CELL); ix1g = int(xmax//CELL)
iz0g = int(zmin//CELL); iz1g = int(zmax//CELL)
nx = ix1g - ix0g + 1; nz = iz1g - iz0g + 1
print(f"格网范围 ix[{ix0g},{ix1g}] iz[{iz0g},{iz1g}] = {nx}x{nz} 期望全覆={nx*nz}")

holes = []
for ix in range(ix0g, ix1g+1):
    for iz in range(iz0g, iz1g+1):
        if (ix, iz) in cov: continue
        # 内部洞：8 邻域全部覆盖（严格内部）
        nb = [(ix+dx, iz+dz) for dx in (-1,0,1) for dz in (-1,0,1) if dx or dz]
        if all(n in cov for n in nb):
            holes.append((ix, iz))
print(f"内部洞 cell={len(holes)}")
for ix, iz in holes[:20]:
    print(f"  洞 cell 中心=({ix*CELL+CELL/2:.0f}, {iz*CELL+CELL/2:.0f})")
# 洞聚类（相邻洞归组）
groups = []
seen = set()
hole_set = set(holes)
for h in holes:
    if h in seen: continue
    stack = [h]; comp = []
    seen.add(h)
    while stack:
        cur = stack.pop(); comp.append(cur)
        cx, cz = cur
        for dx in (-1,0,1):
            for dz in (-1,0,1):
                n = (cx+dx, cz+dz)
                if n in hole_set and n not in seen:
                    seen.add(n); stack.append(n)
    groups.append(comp)
groups.sort(key=len, reverse=True)
print(f"洞簇组={len(groups)}（按大小前 15）")
for g in groups[:15]:
    xs = [c[0]*CELL for c in g]; zs = [c[1]*CELL for c in g]
    print(f"  组 size={len(g)} X[{min(xs):.0f},{max(xs)+CELL:.0f}] Z[{min(zs):.0f},{max(zs)+CELL:.0f}]")
