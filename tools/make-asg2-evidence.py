# -*- coding: utf-8 -*-
"""M-ASG2（GTAO）证据图：拿验收卡里现成的开 / 关对照基线做 2×2 证据图，并打印量化数字。

用法：python tools/make-asg2-evidence.py
输入：example/asg-m2/asg2off-dx12.png、asg2on-dx12.png（回归基线，不改）
输出：docs/screenshots/asg2-gtao-evidence.png（2×2：关 / 开 / 差值放大 / 实测数字；中文标签用系统微软雅黑）
数字：变暗像素占比、开÷关亮度比的分位数、每通道最大差、DX12 与 Vulkan 同机位两张图的差异（跨后端旁证）。
背景：验收卡机位（2600 米航拍、半径 60 米）下开 GTAO 后整幅画面亮度降到约 0.74 倍，原图肉眼几乎分不出来，
      所以词条里的效果图用「关 / 开 / 差值放大 / 数字」四格，并在图注里写明放大倍数与实测结论。
"""
import os
import sys

from PIL import Image, ImageChops, ImageDraw, ImageFont

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
VER_DIR = os.path.join(ROOT, 'example', 'asg-m2')
OUT = os.path.join(ROOT, 'docs', 'screenshots', 'asg2-gtao-evidence.png')
GAIN = 20   # 差值放大倍数
PANEL = 480  # 每格宽度（像素）
FONT = r'C:\Windows\Fonts\msyh.ttc'


def load(name):
    p = os.path.join(VER_DIR, name)
    if not os.path.exists(p):
        sys.exit('missing ' + p)
    return Image.open(p).convert('RGB')


def flat(im):
    return list(im.get_flattened_data()) if hasattr(im, 'get_flattened_data') else list(im.getdata())


def diff_stats(a, b):
    d = ImageChops.difference(a, b)
    px = flat(d)
    changed = sum(1 for r, g, bl in px if r or g or bl)
    mx = max(max(r, g, bl) for r, g, bl in px)
    mean = sum(r + g + bl for r, g, bl in px) / (3.0 * len(px))
    return d, changed, mx, mean


def main():
    off = load('asg2off-dx12.png')
    on = load('asg2on-dx12.png')
    d, changed, mx, mean = diff_stats(off, on)
    n = off.size[0] * off.size[1]
    fa, fb = flat(off), flat(on)
    ratios = sorted((r1 + g1 + b1) / float(r0 + g0 + b0) for (r0, g0, b0), (r1, g1, b1) in zip(fa, fb) if r0 + g0 + b0 > 90)
    darker = sum(1 for (r0, g0, b0), (r1, g1, b1) in zip(fa, fb) if r1 + g1 + b1 < r0 + g0 + b0)
    m = len(ratios)
    p10, med, p90 = ratios[m // 10], ratios[m // 2], ratios[m * 9 // 10]
    # 四格：关 / 开 / 差值放大 / 数字
    amp = d.point(lambda v: min(255, v * GAIN))
    pw = PANEL
    ph = off.size[1] * pw // off.size[0]
    canvas = Image.new('RGB', (pw * 2 + 30, 40 + ph * 2 + 48 + 60), (246, 247, 249))
    canvas.paste(off.resize((pw, ph), Image.LANCZOS), (10, 40))
    canvas.paste(on.resize((pw, ph), Image.LANCZOS), (pw + 20, 40))
    canvas.paste(amp.resize((pw, ph), Image.LANCZOS), (10, 40 + ph + 48))
    dr = ImageDraw.Draw(canvas)
    f_title = ImageFont.truetype(FONT, 19)
    f_label = ImageFont.truetype(FONT, 17)
    f_note = ImageFont.truetype(FONT, 16)
    dr.text((12, 9), 'GTAO 开 / 关对照（验收卡 asg-m2：2600 米航拍，半径 60 米，DX12）', font=f_title, fill=(27, 31, 36))
    dr.text((10, 40 + ph + 6), '① 关：--gtao 不开（基线）', font=f_label, fill=(47, 111, 237))
    dr.text((pw + 20, 40 + ph + 6), '② 开：仅加 --gtao', font=f_label, fill=(47, 111, 237))
    dr.text((10, 40 + ph * 2 + 54), '③ 差值放大 %d 倍：几乎整幅画面都在变暗' % GAIN, font=f_label, fill=(217, 83, 79))
    lines = [
        '④ 实测（同机位，仅开关不同）',
        '',
        '变暗像素：%.0f%%（%d / %d）' % (100.0 * darker / n, darker, n),
        '开 ÷ 关 亮度比：',
        '   中位数 %.3f' % med,
        '   10%% ~ 90%% 分位 %.3f ~ %.3f' % (p10, p90),
        '每通道最大差 %d / 255' % mx,
        '',
        '开阔的草地、水面同样变暗，',
        '不只是楼群边缘的接触处。',
    ]
    x0, y0 = pw + 20, 40 + ph + 54
    for i, t in enumerate(lines):
        dr.text((x0, y0 + i * 27), t, font=f_note, fill=(27, 31, 36) if i < 7 else (176, 58, 46))
    os.makedirs(os.path.dirname(OUT), exist_ok=True)
    canvas.save(OUT)
    print('saved', os.path.relpath(OUT, ROOT), canvas.size)
    print('pixels %d | changed %d (%.1f%%) | darker %d (%.1f%%) | ratio p10/median/p90 %.3f/%.3f/%.3f | max diff %d/255 | mean diff %.3f' % (n, changed, 100.0 * changed / n, darker, 100.0 * darker / n, p10, med, p90, mx, mean))
    for name in ('asg2off-vulkan.png', 'asg2on-vulkan.png'):
        p = os.path.join(VER_DIR, name)
        if os.path.exists(p):
            vk = Image.open(p).convert('RGB')
            ref = off if 'off' in name else on
            _, c, m2, mn = diff_stats(ref, vk)
            print('%s vs DX12: changed %d (%.1f%%) | max diff %d | mean %.3f' % (name, c, 100.0 * c / n, m2, mn))
    return 0


if __name__ == '__main__':
    sys.exit(main())
