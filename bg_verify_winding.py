#!/usr/bin/env python3
"""glb 绕序审计：几何法线(CCW 按存储绕序) vs 存储顶点法线 点积符号统计。"""
import struct, json, array, sys
from pathlib import Path

def audit(path):
    b = Path(path).read_bytes()
    off = 12
    clen, _ = struct.unpack_from('<II', b, off)
    js = json.loads(b[off+8:off+8+clen]); off += 8 + clen
    bin_off = off + 8
    accs = js['accessors']; bvs = js['bufferViews']
    plus = minus = zero = 0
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
        na = accs[prim['attributes'].get('NORMAL')]
        if na:
            nbv = bvs[na['bufferView']]
            nstart = bin_off + nbv.get('byteOffset', 0) + na.get('byteOffset', 0)
            nor = array.array('f'); nor.frombytes(b[nstart:nstart+na['count']*12])
        else:
            nor = None
        for t in range(0, cnt, 3):
            a, bb, c = idxs[t], idxs[t+1], idxs[t+2]
            ax,ay,az = pos[a*3:a*3+3]; bx,by,bz = pos[bb*3:bb*3+3]; cx,cy,cz = pos[c*3:c*3+3]
            e1 = (bx-ax, by-ay, bz-az); e2 = (cx-ax, cy-ay, cz-az)
            gx = e1[1]*e2[2]-e1[2]*e2[1]; gy = e1[2]*e2[0]-e1[0]*e2[2]; gz = e1[0]*e2[1]-e1[1]*e2[0]
            gl = (gx*gx+gy*gy+gz*gz) ** 0.5
            if gl < 1e-9:
                zero += 1; continue
            if nor:
                nx,ny,nz = nor[a*3:a*3+3]
                d = gx*nx + gy*ny + gz*nz
            else:
                d = gy  # Y-up 地形水面：法线朝上即 +Y
            if d > 1e-6: plus += 1
            elif d < -1e-6: minus += 1
            else: zero += 1
    total = plus + minus
    if total:
        print(f"{Path(path).name}: 三角={total} 一致(+Y)={plus}({100*plus/total:.1f}%) 反向={minus}({100*minus/total:.1f}%) 退化/零={zero}")
    else:
        print(f"{Path(path).name}: 无有效三角 退化={zero}")

for p in sys.argv[1:]:
    audit(p)
