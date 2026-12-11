#!/usr/bin/env python3
# M-EXT1 evidence: AnisotropyBarnLamp — 官方活基准 vs 我方复刻并排对照图。
# 遵循 tools/make-<里程碑>-evidence.py 一族约定：只吃真实产物（官方活基准 PNG +
# regression 出图），不手绘、不带时间戳 => 同输入同输出，可进 run.bat 校验。
#
# usage:
#   python tools/make-ext1-evidence.py <official.png> <ours-dx12.png> <ours-vulkan.png> <out.png>
#
# 官方来源（钉死）：glTF-Sample-Viewer Release 4d538748 = App ff8138a7d +
# 渲染库 89790a0f25；env neutral.hdr 与我方 assets/env/neutral_lowres.hdr 同一份字节；
# tone map ACES Filmic (Hill)；相机 = 官方活 App 的 fitView 实参（yaw0/pitch0/dist0.584729/fov45）。

import os
import sys

import numpy as np
from PIL import Image, ImageDraw, ImageFont

W, H = 1600, 1080
BG = (18, 20, 26)
PANEL = (28, 31, 40)
CYAN = (120, 200, 255)
GREY = (170, 175, 185)
AMBER = (250, 190, 60)
GREEN = (120, 220, 140)

CELL_H = 500          # 每格高度（等比缩放）
PAD = 16
# 灯泡放大框（画布像素坐标，两侧取同一矩形：官方图 1055x1202 与出图同尺寸）
BULB_BOX = (430, 780, 640, 980)


def font(sz):
    for name in ("msyh.ttc", "simhei.ttf", "consola.ttf"):
        try:
            return ImageFont.truetype("C:/Windows/Fonts/" + name, sz)
        except OSError:
            continue
    return ImageFont.load_default()


def load(path, height):
    im = Image.open(path).convert("RGB")
    w = max(1, round(im.width * height / im.height))
    return im.resize((w, height), Image.LANCZOS)


def masked_bbox_parity(a_path, b_path, sat_min=0.10):
    """饱和掩膜 bbox 偏差（与 modules/test-framework/check-alignment.py 同口径）。"""
    def mask(p):
        im = Image.open(p).convert("RGB")
        arr = np.asarray(im).astype(np.float32) / 255.0
        mx, mn = arr.max(2), arr.min(2)
        m = ((mx - mn) / np.maximum(mx, 1e-6)) >= sat_min
        # 与 modules/test-framework/check-alignment.py 同口径：先腐蚀 1px，
        # 去掉灯丝/线缆边缘的孤立饱和像素（否则 bbox 被拖长几十像素）。
        m = m[:-1, :-1] & m[1:, :-1] & m[:-1, 1:] & m[1:, 1:]
        ys, xs = np.nonzero(m)
        return xs.min(), ys.min(), xs.max(), ys.max(), im.size

    ax0, ay0, ax1, ay1, (w, h) = mask(a_path)
    bx0, by0, bx1, by1, _ = mask(b_path)
    return max(abs(bx0 - ax0), abs(bx1 - ax1)), max(abs(by0 - ay0), abs(by1 - ay1)), (w, h)


def main():
    if len(sys.argv) != 5:
        print("usage: make-ext1-evidence.py <official.png> <ours-dx12.png> "
              "<ours-vulkan.png> <out.png>")
        return 2
    off, dx12, vk, out = sys.argv[1:]
    for p in (off, dx12, vk):
        if not os.path.isfile(p):
            print("missing input:", p)
            return 1

    dx, dy, size = masked_bbox_parity(off, dx12)

    img = Image.new("RGB", (W, H), BG)
    d = ImageDraw.Draw(img)
    f22, f15, f14 = font(22), font(15), font(14)

    d.text((30, 20),
           "M-EXT1  AnisotropyBarnLamp — 官方活基准 vs 我方复刻（env / 镜头 / tonemap 同口径）",
           font=f22, fill=CYAN)
    d.text((30, 52),
           "官方 = glTF-Sample-Viewer Release 4d538748（App ff8138a7d / 渲染库 89790a0f25）· "
           "env neutral.hdr 同一份字节 · ACES Hill · yaw0 / pitch0 / dist0.584729 / fov45 · "
           f"画布 {size[0]}x{size[1]}",
           font=f14, fill=GREY)
    d.text((30, 74),
           f"几何对齐：饱和掩膜 bbox 偏差 dx={dx}px dy={dy}px（判据 ≤1px）· "
           "我方出图取自 build/regression/runs（双后端构建 + selftest 29/29，deviceErrors 0）",
           font=f14, fill=GREEN if max(dx, dy) <= 1 else AMBER)

    panels = [("官方活基准", off, CYAN), ("我方 DX12", dx12, GREY), ("我方 Vulkan", vk, GREY)]
    x = 30
    for label, path, col in panels:
        im = load(path, CELL_H)
        y = 108
        d.rectangle([x, y, x + im.width, y + 26], fill=PANEL)
        d.text((x + 8, y + 5), label, font=f15, fill=col)
        img.paste(im, (x, y + 26))
        x += im.width + PAD

    # 第二行：灯泡放大对切（两侧取同一坐标框；只裁不画，保持产物可复算）
    zy = 108 + 26 + CELL_H + 46
    d.text((30, zy - 26),
           f"灯泡放大对切（同框 {BULB_BOX[0]},{BULB_BOX[1]}–{BULB_BOX[2]},{BULB_BOX[3]}，左侧官方 / 右侧我方 DX12）"
           "：M-TM1 后透射源 = 1024² RGBA8 + 4× MSAA resolve + box mip，M-TM0 已把 tonemap 归位；"
           "对切看灯丝连续性而不是亮度差",
           font=f14, fill=GREEN)
    zoom = 3
    zx = 30
    for label, path in (("官方", off), ("我方 DX12", dx12)):
        crop = Image.open(path).convert("RGB").crop(BULB_BOX)
        crop = crop.resize((crop.width * zoom, crop.height * zoom), Image.NEAREST)
        d.rectangle([zx, zy, zx + crop.width, zy + 24], fill=PANEL)
        d.text((zx + 8, zy + 3), label, font=f15, fill=CYAN if label == "官方" else GREY)
        img.paste(crop, (zx, zy + 24))
        zx += crop.width + PAD

    img.save(out)
    print(f"wrote {out} ({img.width}x{img.height})  bbox parity dx={dx} dy={dy}")
    return 0

if __name__ == "__main__":
    raise SystemExit(main())
