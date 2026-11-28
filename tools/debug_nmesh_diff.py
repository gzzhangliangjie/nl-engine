#!/usr/bin/env python3
"""字段级对比两个 nmesh：头/尾段结构 + 每 submesh 簇区间/三角覆盖。
bug② 排查：nl_test8_lm.nmesh sub0..4 pulling 链不出像素，city_gz_full_lm.nmesh 同 exe 正常。
"""
import struct
import sys
from pathlib import Path

NMESH_MAGIC = 0x4853454E      # "NESH"（与 check_city_assets 同源——若不同以实际为准）
NMESH_LOD_MAGIC = 0x444F4C4E  # "NLOD"
NMESH_FB_MAGIC = 0x424C464E
NMESH_SUB_MAGIC = 0x4255534E

def parse(path):
    blob = Path(path).read_bytes()
    out = {"size": len(blob)}
    magic, version, name_len, mcount, vcount, tcount = struct.unpack_from("<IHHIII", blob, 0)
    out["magic"] = f"0x{magic:08X}"
    out["version"] = version
    out["name"] = blob[20:20 + name_len].decode("utf-8", "replace")
    out["mcount"], out["vcount"], out["tcount"] = mcount, vcount, tcount
    off = 20 + name_len
    # meshlet 记录 52B：读每簇 (vertOffset, vertCount) 之外还有 triOffset 等 44B
    clusters = []
    for i in range(mcount):
        rec = struct.unpack_from("<8I", blob, off + i * 52)
        clusters.append(rec)
    out["cluster_first"] = clusters[0] if clusters else None
    out["cluster_last"] = clusters[-1] if clusters else None
    off += mcount * 52 + vcount * 32 + tcount * 3
    out["tail_start"] = off
    tail = []
    n_sub = None
    ranges = []
    while off + 4 <= len(blob):
        smagic = struct.unpack_from("<I", blob, off)[0]
        if smagic == 0x444F4C4E:
            payload = struct.unpack_from("<I", blob, off + 4)[0]
            tail.append(("NLOD", off, payload))
            off += 24 + payload
        elif smagic == 0x424C464E:
            payload = struct.unpack_from("<I", blob, off + 4)[0]
            tail.append(("NFLB", off, payload))
            off += 24 + payload
        elif smagic == 0x4255534E:
            n_sub = struct.unpack_from("<I", blob, off + 8)[0]
            rec_off = off + 16
            for _ in range(n_sub):
                cf, cc = struct.unpack_from("<II", blob, rec_off)
                ranges.append((cf, cc))
                rec_off += 8
            tail.append(("NSUB", off, n_sub))
            off = rec_off
        else:
            tail.append((f"UNKNOWN 0x{smagic:08X}", off, None))
            break
    out["tail"] = tail
    out["n_sub"] = n_sub
    out["ranges"] = ranges
    out["tail_end"] = off
    return out

for p in sys.argv[1:]:
    r = parse(p)
    print(f"== {p} ==")
    for k in ("size", "magic", "version", "name", "mcount", "vcount", "tcount"):
        print(f"  {k}: {r[k]}")
    print(f"  cluster_first: {r['cluster_first']}")
    print(f"  cluster_last:  {r['cluster_last']}")
    print(f"  tail_start {r['tail_start']} tail_end {r['tail_end']} (size {r['size']})")
    for t in r["tail"]:
        print(f"    {t[0]} @ {t[1]} payload/n={t[2]}")
    print(f"  n_sub {r['n_sub']}")
    for i, (cf, cc) in enumerate(r["ranges"]):
        print(f"    sub{i}: clusterOffset={cf} clusterCount={cc}")
