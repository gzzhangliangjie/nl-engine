#!/usr/bin/env python3
"""M-PTR0 verify: machine checks beyond run.bat's findstr anchors.

判据口径同 ltc-m0（psScene/参考链跨后端非逐字节，本仓约定 = 基线按后端分文件；
s9-reference 同款 near 档先例 check-s9shadow.py near 0.01）：
1. rect/ptr 跨后端 near 档：像素差比例 < 1% 且 max-delta <= 20/255；
2. PT 图非全黑（256 spp 收敛后模型/背景可辨）；
3. PT 图 != 4-spp 早期图（可选跳过——不重跑两遍，仅 near 门 + 尺寸门）。
Usage: python verify.py  (run AFTER run.bat; exit 0 = ok)
"""
import struct
import sys
import zlib
from pathlib import Path

HERE = Path(__file__).resolve().parent

def read_png_pixels(p):
    d = Path(p).read_bytes()
    assert d[:8] == b'\x89PNG\r\n\x1a\n'
    pos = 8
    idat = b''
    w = h = colortype = None
    while pos < len(d):
        ln = struct.unpack('>I', d[pos:pos+4])[0]
        typ = d[pos+4:pos+8]
        data = d[pos+8:pos+8+ln]
        if typ == b'IHDR':
            w, h, _bd, colortype = struct.unpack('>IIBB', data[:10])
        elif typ == b'IDAT':
            idat += data
        pos += 12 + ln
    raw = zlib.decompress(idat)
    bpp = {0: 1, 2: 3, 6: 4}[colortype]
    stride = w * bpp
    out = bytearray()
    prev = bytearray(stride)
    i = 0
    for _y in range(h):
        f = raw[i]; i += 1
        line = bytearray(raw[i:i+stride]); i += stride
        if f == 1:
            for x in range(bpp, stride):
                line[x] = (line[x] + line[x - bpp]) & 255
        elif f == 2:
            for x in range(stride):
                line[x] = (line[x] + prev[x]) & 255
        elif f == 3:
            for x in range(stride):
                a = line[x - bpp] if x >= bpp else 0
                line[x] = (line[x] + ((a + prev[x]) >> 1)) & 255
        elif f == 4:
            for x in range(stride):
                a = line[x - bpp] if x >= bpp else 0
                b = prev[x]
                c = prev[x - bpp] if x >= bpp else 0
                pp = a + b - c
                pa, pb, pc = abs(pp - a), abs(pp - b), abs(pp - c)
                pr = a if (pa <= pb and pa <= pc) else (b if pb <= pc else c)
                line[x] = (line[x] + pr) & 255
        out += line
        prev = line
    return w, h, bytes(out)

def pixel_diff(p1, p2):
    w1, h1, a = read_png_pixels(p1)
    w2, h2, b = read_png_pixels(p2)
    assert (w1, h1) == (w2, h2), f"size mismatch {p1} vs {p2}"
    n = len(a)
    diff = sum(1 for x, y in zip(a, b) if x != y)
    maxd = max((abs(x - y) for x, y in zip(a, b)), default=0)
    return diff / n, maxd

def main():
    fails = []
    dx, vk = HERE / "shot-ptr-DX12.png", HERE / "shot-ptr-VULKAN.png"
    for f in (dx, vk):
        if not f.exists():
            print(f"missing {f.name} (run.bat first)")
            return 1
        # 非全黑：960x540 有内容照片级 PNG > 50KB（全黑图 KB 级）
        if f.stat().st_size < 50_000:
            fails.append(f"{f.name}: {f.stat().st_size} bytes -- likely black")
        # 日志锚断言（原 findstr 段迁移；Python 读日志比 cmd findstr 稳，
        # 2026-11-27 findstr 挂死 2h 事故后全面搬家）：
        log = HERE / f"shot-ptr-{f.name.split('-')[-1].split('.')[0]}.log"
        if not log.exists():
            fails.append(f"missing {log.name}")
            continue
        t = log.read_text(errors="replace")
        for anchor in (
            "--pathtrace: total spp=256",
            "pathtrace: 256 / 256 spp (100%)",
            "screenshot written:",
            "deviceErrors=0",
        ):
            if anchor not in t:
                fails.append(f"{log.name}: anchor missing: {anchor!r}")
    frac, maxd = pixel_diff(dx, vk)
    if frac >= 0.01 or maxd > 20:
        fails.append(f"cross-backend diff {100*frac:.3f}% max-delta {maxd}"
                     f" -- exceeds near gate (1% / 20)")
    else:
        print(f"[near-ok] cross-backend diff {100*frac:.3f}% max-delta {maxd}")
    if fails:
        print("\n".join(fails))
        return 1
    print("[OK] ptr-m0 verify: non-black, cross-backend near-gate pass")
    for f in (dx, vk):
        print(f"  {f.name}: size={f.stat().st_size}")
    return 0

if __name__ == "__main__":
    sys.exit(main())
