#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""M-TOOL2 独立 python twin：KTX2 容器字段校验（2D + cubemap/Zstd 两张卡）
+ 双后端日志锚 + 证据 PNG 存在性。纯标准库，不依赖 nl::core。"""
import argparse
import os
import struct
import sys

def check(cond, msg, fails):
    print(('  [OK] ' if cond else '  [FAIL] ') + msg)
    if not cond:
        fails.append(msg)

def verify_ktx2(path, fails, want_faces, want_scheme):
    d = open(path, 'rb').read()
    ident = bytes([0xAB]) + b'KTX 20' + bytes([0xBB, 0x0D, 0x0A, 0x1A, 0x0A])
    check(d[:12] == ident, f'{os.path.basename(path)}: identifier', fails)
    vk, ts, w, h, dep, lay, face, lvl, scheme = struct.unpack_from('<9I', d, 12)
    check(vk in (145, 146), f'{os.path.basename(path)}: vkFormat BC7 (145/146) got {vk}', fails)
    check(ts == 1, f'{os.path.basename(path)}: typeSize=1', fails)
    check(face == want_faces, f'{os.path.basename(path)}: faceCount={want_faces} got {face}', fails)
    check(scheme == want_scheme, f'{os.path.basename(path)}: scheme={want_scheme} got {scheme}', fails)
    bo, bl, raw = struct.unpack_from('<3Q', d, 80)
    check(bo + bl <= len(d), f'{os.path.basename(path)}: level0 in bounds', fails)
    if want_scheme == 0:
        check(raw == bl, f'{os.path.basename(path)}: raw==len (uncompressed)', fails)
        expect = ((w + 3) // 4) * ((h + 3) // 4) * 16 * want_faces
        check(bl == expect, f'{os.path.basename(path)}: level0 = {expect}B got {bl}', fails)
    else:
        expect_raw = ((w + 3) // 4) * ((h + 3) // 4) * 16 * want_faces
        check(raw == expect_raw, f'{os.path.basename(path)}: uncompressed = {expect_raw}B got {raw}', fails)
        check(bl < raw, f'{os.path.basename(path)}: zstd actually compressed ({bl} < {raw})', fails)
    return True

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--root', required=True)
    ap.add_argument('--dir', required=True)
    args = ap.parse_args()
    d = args.dir
    fails = []

    print('== ktx2 containers ==')
    verify_ktx2(os.path.join(args.root, 'assets/thirdparty/baseline_refs/textures/bc7_test_sc.ktx2'),
                fails, want_faces=1, want_scheme=0)
    verify_ktx2(os.path.join(args.root, 'assets/thirdparty/baseline_refs/textures/Ryfjallet_cubemap_bc7.ktx2'),
                fails, want_faces=6, want_scheme=2)

    print('== log anchors (viewer) ==')
    for be in ('dx12', 'vulkan'):
        p = os.path.join(d, f'viewer-{be}.log')
        txt = open(p, encoding='utf-8', errors='replace').read() if os.path.exists(p) else ''
        check('ktx2: loaded' in txt, f'{be}: ktx2 loaded anchor', fails)
        check('cubemap 6 faces' in txt, f'{be}: cubemap 6 faces anchor', fails)
        check('deviceErrors=0' in txt or 'device error' not in txt.lower(),
              f'{be}: no device errors', fails)

    print('== evidence PNGs ==')
    for name in ('ktx2-2d-dx12.png', 'ktx2-2d-vulkan.png',
                 'ktx2-cube-dx12.png', 'ktx2-cube-vulkan.png'):
        p = os.path.join(d, name)
        ok = os.path.exists(p) and os.path.getsize(p) > 1000
        check(ok, f'{name} exists ({os.path.getsize(p) if os.path.exists(p) else 0}B)', fails)

    print('== hot reload ledger (dx12 driver log is drive_hot.py stdout, asserted by exit code) ==')

    if fails:
        print(f'VERIFY FAIL: {len(fails)}')
        return 1
    print('VERIFY ALL GREEN')
    return 0

if __name__ == '__main__':
    sys.exit(main())
