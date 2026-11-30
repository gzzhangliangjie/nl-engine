# -*- coding: utf-8 -*-
"""固定区域对拍：各自用各图自身尺寸索引（2026-11-29 尺寸错位教训）。
用法: python compare.py <ours.png> [official.png]
"""
import os
import sys
from PIL import Image
import numpy as np

# 归一化 (x0,y0,x1,y1)——基于官方 dbg0 机位目测锚定（红布下半、绿车中上）
REGIONS = {
    'fabric-left' : (0.30, 0.55, 0.42, 0.70),
    'fabric-br'   : (0.55, 0.78, 0.72, 0.92),
    'roof-paint'  : (0.42, 0.05, 0.55, 0.13),
    'hood-flame'  : (0.50, 0.38, 0.62, 0.50),
    'door-paint'  : (0.30, 0.35, 0.38, 0.45),
    'windshield'  : (0.44, 0.22, 0.56, 0.32),
    'grille-white': (0.60, 0.55, 0.70, 0.62),
}

def load(p):
    im = Image.open(p).convert('RGB')
    a = np.asarray(im, dtype=np.float32) / 255.0
    return a, a.shape[0], a.shape[1]

HERE = os.path.dirname(os.path.abspath(__file__))
MASK_PATH = os.environ.get('NL_PROBE_MASK') or os.path.join(HERE, 'assets', 'probe-normal.png')
OFFICIAL = os.environ.get('NL_OFFICIAL_REF') or os.path.join(HERE, 'official-dbg0-960.png')

def region_masked(img, h, w, box, mask_img, mh, mw):
    """车体掩码（probe-normal 亮度>0.35，NEAREST 重采样对齐各图尺寸）区域均值。
    2026-11-29：无掩码区域均值被双方不同背景（navy vs 黑）污染，ratio 失真。"""
    x0, y0, x1, y1 = box
    r = img[int(y0*h):int(y1*h), int(x0*w):int(x1*w)]
    mc = mask_img[int(y0*mh):int(y1*mh), int(x0*mw):int(x1*mw)].mean(axis=2)
    mi = np.asarray(Image.fromarray((mc*255).astype(np.uint8))
                    .resize((r.shape[1], r.shape[0]), Image.NEAREST)) > 89
    if mi.sum() < 10:
        return r.reshape(-1, 3).mean(0)
    return r[mi].mean(0)

def load_mask():
    if not os.path.exists(MASK_PATH):
        print('WARN: probe mask not found: %s (fallback to unmasked means)' % MASK_PATH)
        return None, 0, 0
    return load(MASK_PATH)


def region_mean(img, h, w, box):
    x0, y0, x1, y1 = box
    r = img[int(y0*h):int(y1*h), int(x0*w):int(x1*w)]
    return r.reshape(-1, 3).mean(0)

def main():
    ours_p = sys.argv[1]
    off_p = sys.argv[2] if len(sys.argv) > 2 else OFFICIAL
    ours, ho, wo = load(ours_p)
    off, hf, wf = load(off_p)
    mask_img, mh, mw = load_mask()
    region_tag = 'car-masked' if mask_img is not None else 'unmasked'
    print(f'ours {wo}x{ho}  official {wf}x{hf}   ({region_tag})')
    print(f"{'region':14s} {'ours RGB':>20s} {'official RGB':>20s}   lum ratio")
    for name, box in REGIONS.items():
        if mask_img is not None:
            om = region_masked(ours, ho, wo, box, mask_img, mh, mw)
            fm = region_masked(off, hf, wf, box, mask_img, mh, mw)
        else:
            om = region_mean(ours, ho, wo, box)
            fm = region_mean(off, hf, wf, box)
        lo = om.mean(); lf = fm.mean()
        print(f"{name:14s} {om[0]:6.3f},{om[1]:6.3f},{om[2]:6.3f}   "
              f"{fm[0]:6.3f},{fm[1]:6.3f},{fm[2]:6.3f}   {lo/max(lf,1e-4):5.2f}")

if __name__ == '__main__':
    main()
