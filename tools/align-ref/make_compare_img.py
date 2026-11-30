# -*- coding: utf-8 -*-
"""生成 ToyCar 终色对比图：官方 vs 我方并排（七区框+比值），可选风挡三图对比。

用法（cwd 任意）：
    python make_compare_img.py <ours.png> [official.png] [tag]

产物（落在本脚本目录）：
    car-cmp-<tag>-official.png       官方 / 我方并排，七区框 + lum ratio
    car-cmp-windshield-<tag>.png     风挡专项：官方 / r22 / 我方（仅当 NL_R22_BASELINE 存在时）

口径全部复用 compare.py：REGIONS + region_masked（车体掩码），禁止另起一套。
"""
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
if HERE not in sys.path:
    sys.path.insert(0, HERE)

from PIL import Image, ImageDraw, ImageFont

import compare as C

OFFICIAL = os.environ.get('NL_OFFICIAL_REF') or os.path.join(HERE, 'official-dbg0-960.png')
BASE_R22 = os.environ.get('NL_R22_BASELINE', '')
CELL = (960, 540)  # 统一到我方渲染分辨率再画框，官方原图 1467x824 必须 resize


def font(sz, bold=False):
    name = 'arialbd.ttf' if bold else 'arial.ttf'
    try:
        return ImageFont.truetype('C:/Windows/Fonts/' + name, sz)
    except OSError:
        return ImageFont.load_default()


def load_resized(path):
    return Image.open(path).convert('RGB').resize(CELL, Image.LANCZOS)


def lum_ratios(ours_p, off_p):
    """与 compare.py 完全同口径：车体掩码内区域均值亮度之比。"""
    ours, ho, wo = C.load(ours_p)
    off, hf, wf = C.load(off_p)
    mask, mh, mw = C.load_mask()
    out = {}
    for name, box in C.REGIONS.items():
        if mask is not None:
            om = C.region_masked(ours, ho, wo, box, mask, mh, mw)
            fm = C.region_masked(off, hf, wf, box, mask, mh, mw)
        else:
            om = C.region_mean(ours, ho, wo, box)
            fm = C.region_mean(off, hf, wf, box)
        out[name] = om.mean() / max(fm.mean(), 1e-4)
    return out


def make_side_by_side(ours_p, off_p, tag, ratios):
    w, h = CELL
    cv = Image.new('RGB', (w * 2, h + 96), (18, 18, 22))
    cv.paste(load_resized(off_p), (0, 96))
    cv.paste(load_resized(ours_p), (w, 96))
    d = ImageDraw.Draw(cv)
    f, fb = font(20), font(22, True)
    d.text((20, 16), 'OFFICIAL Babylon ToyCar', font=fb, fill=(235, 235, 235))
    d.text((w + 20, 16), 'OURS ' + tag, font=fb, fill=(235, 235, 235))
    d.text((20, 54), 'Seven fixed regions | masked mean luminance ratio', font=f, fill=(150, 150, 160))
    for name, (x0, y0, x1, y1) in C.REGIONS.items():
        r = ratios[name]
        box = (int(x0 * w), 96 + int(y0 * h), int(x1 * w), 96 + int(y1 * h))
        col = (255, 90, 90) if abs(r - 1) > 0.15 else ((120, 220, 140) if abs(r - 1) > 0.07 else (100, 180, 255))
        d.rectangle(box, outline=col, width=3)
        d.text((box[0] + 2, box[1] - 24), '%s  %.2f' % (name, r), font=f, fill=col)
    p = os.path.join(HERE, 'car-cmp-%s-official.png' % tag)
    cv.save(p)
    return p


def make_windshield_triplet(ours_p, tag):
    if not BASE_R22 or not os.path.isfile(BASE_R22):
        return None
    w, h = 480, 270
    items = [('OFFICIAL', OFFICIAL), ('r22 (scene-copy refr)', BASE_R22), ('r' + tag + ' (ours)', ours_p)]
    cv = Image.new('RGB', (w * 3, h + 56), (18, 18, 22))
    d = ImageDraw.Draw(cv)
    f, fb = font(16), font(18, True)
    x0, y0, x1, y1 = C.REGIONS['windshield']
    for i, (lab, p) in enumerate(items):
        cv.paste(load_resized(p), (i * w, 56))
        d.text((i * w + 8, 14), lab, font=fb, fill=(235, 235, 235))
        d.rectangle((i * w + int(x0 * w), 56 + int(y0 * h),
                     i * w + int(x1 * w), 56 + int(y1 * h)), outline=(255, 90, 90), width=3)
    p = os.path.join(HERE, 'car-cmp-windshield-%s.png' % tag)
    cv.save(p)
    return p


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 2
    ours_p = os.path.abspath(sys.argv[1])
    off_p = os.path.abspath(sys.argv[2]) if len(sys.argv) > 2 else OFFICIAL
    tag = sys.argv[3] if len(sys.argv) > 3 else os.path.splitext(os.path.basename(ours_p))[0]
    ratios = lum_ratios(ours_p, off_p)
    print(make_side_by_side(ours_p, off_p, tag, ratios))
    trip = make_windshield_triplet(ours_p, tag)
    if trip:
        print(trip)
    for k, v in ratios.items():
        print('%-14s %.2f' % (k, v))
    return 0


if __name__ == '__main__':
    sys.exit(main())
