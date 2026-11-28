#!/usr/bin/env python3
"""nmesh vs glb 数据对账：验证 terrain_gz_vg 的 nmesh 三角/顶点是否与 glb 一致。"""
import struct, json, array, sys, math
from pathlib import Path

ROOT = Path(r"E:\UE_STUDY_2026\nl-engine")

def load_nmesh(path):
    b = Path(path).read_bytes()
    off = 0
    magic, version, nameLen, meshletCount, vertexCount, triangleCount = struct.unpack_from('<IHHIII', b, off)
    off += 20
    name = b[off:off+nameLen].decode('ascii', 'replace'); off += nameLen
    meshlets = []
    for _ in range(meshletCount):
        vo, vc, to, tc, s0, s1, s2, s3, ca0, ca1, ca2, cc, err = struct.unpack_from('<IIII9f', b, off)
        off += 52
        meshlets.append(dict(vo=vo, vc=vc, to=to, tc=tc, sphere=(s0,s1,s2,s3), cone=(ca0,ca1,ca2,cc), err=err))
    # MeshVertex: pos3 + normal3 + uv2 = 8 float = 32B
    verts = array.array('f')
    verts.frombytes(b[off:off + vertexCount*32]); off += vertexCount*32
    tris = b[off:off + triangleCount*3]; off += triangleCount*3
    # 尾段：version 2/3 有 meta；找各 magic 跳过（这里只关心主体数据）
    return dict(name=name, meshlets=meshlets, verts=verts, tris=tris,
                meshletCount=meshletCount, vertexCount=vertexCount, triangleCount=triangleCount)

def load_glb_tris(path):
    b = Path(path).read_bytes()
    off = 12
    clen, _ = struct.unpack_from('<II', b, off)
    js = json.loads(b[off+8:off+8+clen])
    off += 8 + clen
    bin_off = off + 8
    accs = js['accessors']; bvs = js['bufferViews']
    prim = js['meshes'][0]['primitives'][0]
    acc = accs[prim['indices']]
    dv = bvs[acc['bufferView']]
    start = bin_off + dv.get('byteOffset', 0) + acc.get('byteOffset', 0)
    cnt = acc['count']; ca = acc['componentType']
    pa = accs[prim['attributes']['POSITION']]
    pbv = bvs[pa['bufferView']]
    pstart = bin_off + pbv.get('byteOffset', 0) + pa.get('byteOffset', 0)
    fmt = 'H' if ca == 5123 else 'I'
    idxs = array.array(fmt); idxs.frombytes(b[start:start+cnt*struct.calcsize(fmt)])
    pos = array.array('f'); pos.frombytes(b[pstart:pstart+pa['count']*12])
    return idxs, pos, cnt//3

def tri_key(vs, a, b_, c):
    """顶点坐标四舍五入到 cm 作 key（float 重排后应逐位一致，这里放宽到 1cm）"""
    pa = (round(vs[a*3],2), round(vs[a*3+1],2), round(vs[a*3+2],2))
    pb = (round(vs[b_*3],2), round(vs[b_*3+1],2), round(vs[b_*3+2],2))
    pc = (round(vs[c*3],2), round(vs[c*3+1],2), round(vs[c*3+2],2))
    return tuple(sorted([pa, pb, pc]))

nm = load_nmesh(ROOT/'assets/meshlets/terrain_gz_vg.nmesh')
print(f"nmesh: {nm['meshletCount']} 簇 / {nm['vertexCount']} 顶点 / {nm['triangleCount']} 三角")

# 校验 1：每簇窗口 + 局部索引范围
bad_win = 0; bad_idx = 0
for m in nm['meshlets']:
    if m['vo'] + m['vc'] > nm['vertexCount'] or m['to'] + m['tc']*3 > len(nm['tris']):
        bad_win += 1
    for t in range(m['tc']):
        for k in range(3):
            li = nm['tris'][m['to'] + t*3 + k]
            if li >= m['vc']:
                bad_idx += 1
                break
print(f"窗口越界簇={bad_win}  局部索引越界簇={bad_idx}")

# 校验 2：重建 nmesh 世界三角，与 glb 三角集合对账
gidx, gpos, gtri_count = load_glb_tris(ROOT/'assets/models/terrain_gz_vg.glb')
print(f"glb: {gtri_count} 三角")
glb_set = set()
for t in range(0, gtri_count):
    glb_set.add(tri_key(gpos, gidx[t*3], gidx[t*3+1], gidx[t*3+2]))

nm_total = nm['triangleCount']
nm_step = max(1, nm_total // 20000)
match = 0; miss = 0; degenerate = 0
for m in nm['meshlets']:
    for t in range(m['tc']):
        gi = m['to'] + t*3
        if (gi // 3) % nm_step != 0: continue
        a = m['vo'] + nm['tris'][gi]
        b_ = m['vo'] + nm['tris'][gi+1]
        c = m['vo'] + nm['tris'][gi+2]
        # MeshVertex 池 = 8 float/顶点（pos3+normal3+uv2），stride 必须是 8
        # （2026-11-23 修复：原 a*3 把法线/UV 读成坐标，对账全 miss）
        pa = (nm['verts'][a*8], nm['verts'][a*8+1], nm['verts'][a*8+2])
        pb = (nm['verts'][b_*8], nm['verts'][b_*8+1], nm['verts'][b_*8+2])
        pc = (nm['verts'][c*8], nm['verts'][c*8+1], nm['verts'][c*8+2])
        # 退化三角检测（面积~0）
        e1 = (pb[0]-pa[0], pb[1]-pa[1], pb[2]-pa[2])
        e2 = (pc[0]-pa[0], pc[1]-pa[1], pc[2]-pa[2])
        cx = e1[1]*e2[2]-e1[2]*e2[1]; cy = e1[2]*e2[0]-e1[0]*e2[2]; cz = e1[0]*e2[1]-e1[1]*e2[0]
        if abs(cx)+abs(cy)+abs(cz) < 1e-6:
            degenerate += 1
        key = tuple(sorted([(round(pa[0],2),round(pa[1],2),round(pa[2],2)),
                            (round(pb[0],2),round(pb[1],2),round(pb[2],2)),
                            (round(pc[0],2),round(pc[1],2),round(pc[2],2))]))
        if key in glb_set: match += 1
        else: miss += 1
print(f"重建三角对账: match={match} miss={miss} 退化={degenerate}")
