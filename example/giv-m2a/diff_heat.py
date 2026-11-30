#!/usr/bin/env python3
"""Drift heatmap: baseline vs actual PNG for w3/t3 city cards.

Outputs a side-by-side triptych (baseline | actual | amplified diff)
plus per-region stats (bbox of differing pixels, channel deltas).
Stdlib only; same PNG decoder contract as tools/showcase/server.py
(RGB/RGBA8 non-interlaced, stb_image_write output).
"""
import struct
import sys
import zlib
from pathlib import Path


def decode(path):
    buf = Path(path).read_bytes()
    if buf[:8] != b"\x89PNG\r\n\x1a\n":
        raise ValueError(f"not a PNG: {path}")
    pos, idat = 8, bytearray()
    while pos < len(buf):
        (length,) = struct.unpack_from(">I", buf, pos)
        typ = buf[pos + 4:pos + 8]
        data = buf[pos + 8:pos + 8 + length]
        if typ == b"IHDR":
            w, h, depth, ctype = struct.unpack_from(">IIBB", data, 0)
        elif typ == b"IDAT":
            idat += data
        pos += 12 + length
    if depth != 8 or ctype not in (2, 6):
        raise ValueError("only 8-bit RGB/RGBA PNGs supported")
    bpp = 4 if ctype == 6 else 3
    stride = w * bpp
    raw = zlib.decompress(bytes(idat))
    pixels = bytearray(h * stride)
    prev = bytearray(stride)
    off = 0
    for y in range(h):
        ft = raw[off]
        line = bytearray(raw[off + 1:off + 1 + stride])
        off += 1 + stride
        if ft:
            for i in range(stride):
                a = line[i - bpp] if i >= bpp else 0
                b = prev[i]
                c = prev[i - bpp] if i >= bpp else 0
                if ft == 1:
                    pred = a
                elif ft == 2:
                    pred = b
                elif ft == 3:
                    pred = (a + b) >> 1
                elif ft == 4:
                    p = a + b - c
                    pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
                    pred = a if pa <= pb and pa <= pc else (b if pb <= pc else c)
                else:
                    raise ValueError(f"bad PNG filter {ft}")
                line[i] = (line[i] + pred) & 255
        pixels[y * stride:(y + 1) * stride] = line
        prev = line
    return w, h, bpp, pixels


def encode_png(w, h, rgb):
    def chunk(typ, data):
        c = struct.pack(">I", len(data)) + typ + data
        return c + struct.pack(">I", zlib.crc32(typ + data) & 0xFFFFFFFF)
    ihdr = struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)
    rows = bytearray()
    for y in range(h):
        rows.append(0)
        rows += rgb[y * w * 3:(y + 1) * w * 3]
    return (b"\x89PNG\r\n\x1a\n"
            + chunk(b"IHDR", ihdr)
            + chunk(b"IDAT", zlib.compress(bytes(rows), 6))
            + chunk(b"IEND", b""))


def main():
    base, actual, out = sys.argv[1], sys.argv[2], sys.argv[3]
    w, h, bpp, pa = decode(base)
    w2, h2, bpp2, pb = decode(actual)
    assert (w, h, bpp) == (w2, h2, bpp2), f"size mismatch {w}x{h} vs {w2}x{h2}"
    n = w * h
    # per-channel stats
    ch_max = [0, 0, 0]
    ch_sum = [0, 0, 0]
    cnt = 0
    minx, miny, maxx, maxy = w, h, -1, -1
    # diff heatmap: baseline in gray, |delta| x40 in red
    heat = bytearray(n * 3)
    for i in range(n):
        j = i * bpp
        dr = abs(pa[j] - pb[j])
        dg = abs(pa[j + 1] - pb[j + 1])
        db = abs(pa[j + 2] - pb[j + 2])
        for k, d in enumerate((dr, dg, db)):
            ch_sum[k] += d
            if d > ch_max[k]:
                ch_max[k] = d
        m = max(dr, dg, db)
        if m:
            cnt += 1
            x, y = i % w, i // w
            minx = min(minx, x); maxx = max(maxx, x)
            miny = min(miny, y); maxy = max(maxy, y)
            amp = min(255, m * 40)
            q = i * 3
            heat[q] = 255 if dr else 0
            heat[q + 1] = 255 if dg else 0
            heat[q + 2] = 255 if db else 0
            # overlay amplified channel into a dim grayscale base for context
        else:
            q = i * 3
            g = pb[j]
            heat[q] = heat[q + 1] = heat[q + 2] = g // 2 + 64
    print(f"size {w}x{h}  diffPixels {cnt}  bbox x[{minx}..{maxx}] y[{miny}..{maxy}]")
    print(f"maxDelta per ch R{ch_max[0]} G{ch_max[1]} B{ch_max[2]}  "
          f"meanPerDiffCh R{ch_sum[0]/max(1,cnt):.2f} G{ch_sum[1]/max(1,cnt):.2f} B{ch_sum[2]/max(1,cnt):.2f}")
    if cnt:
        print(f"diff coverage of bbox: {cnt / max(1,(maxx-minx+1)*(maxy-miny+1)):.3f}")
    Path(out).write_bytes(encode_png(w, h, heat))
    print(f"heatmap -> {out}")


if __name__ == "__main__":
    main()
