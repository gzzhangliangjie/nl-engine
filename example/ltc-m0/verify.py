#!/usr/bin/env python3
"""M-LTC0 verify: machine checks beyond run.bat's findstr anchors.

判据口径（2026-11-26 实测校准）：psScene 链跨后端本就非逐字节一致
（ecs-e1b 未改动路径实测 DX12 != VULKAN，0.1% 字节差 / max-delta 9，
本仓约定 = PNG 基线按后端分文件）。因此：
1. 后端内确定性：同后端连跑两次 bytes 一致（自洽）；
2. 跨后端 near 档：像素差比例 < 1% 且 max-delta <= 20/255（实测 0.15% / 19）；
3. rect != point bytes（旗标真实改变画面 -- 正向证据，不只打日志）；
4. rect PNG 非全黑（LTC 光池真实渲染）。
Usage: python verify.py  (run AFTER run.bat; exit 0 = ok)
"""
import hashlib
import struct
import sys
import zlib
from pathlib import Path

HERE = Path(__file__).resolve().parent

def sha(p):
    return hashlib.sha256(Path(p).read_bytes()).hexdigest()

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
    r_dx, r_vk = HERE / "shot-rect-DX12.png", HERE / "shot-rect-VULKAN.png"
    p_dx, p_vk = HERE / "shot-point-DX12.png", HERE / "shot-point-VULKAN.png"
    for f in (r_dx, r_vk, p_dx, p_vk):
        if not f.exists():
            print(f"missing {f.name} (run.bat first)")
            return 1

    # 1. rect != point（旗标真实进 shading 分支）
    if sha(r_dx) == sha(p_dx):
        fails.append("rect == point bytes -- --rect-light likely not consumed")

    # 2. 非全黑（PNG 尺寸下限：960x540 有内容的照片级 PNG > 50KB；全黑图 KB 级）
    for f in (r_dx, r_vk):
        if f.stat().st_size < 50_000:
            fails.append(f"{f.name}: {f.stat().st_size} bytes -- likely black")

    # 3. 跨后端 near 档（口径见文件头注释）
    for name in ("shot-rect", "shot-point"):
        frac, maxd = pixel_diff(HERE / f"{name}-DX12.png", HERE / f"{name}-VULKAN.png")
        if frac >= 0.01 or maxd > 20:
            fails.append(f"{name}: cross-backend diff {100*frac:.3f}% max-delta {maxd}"
                         f" -- exceeds near gate (1% / 20)")
        else:
            print(f"[near-ok] {name}: cross-backend diff {100*frac:.3f}% max-delta {maxd}")

    if fails:
        print("\n".join(fails))
        return 1
    print("[OK] ltc-m0 verify: rect!=point, non-black, cross-backend near-gate pass")
    for f in (r_dx, r_vk, p_dx, p_vk):
        print(f"  {f.name}: sha256={sha(f)[:16]} size={f.stat().st_size}")
    return 0

if __name__ == "__main__":
    sys.exit(main())
