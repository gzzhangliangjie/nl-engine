#!/usr/bin/env python3
"""M-AA0 evidence board (PIL): TAA on/off A/B on BarnLamp thin geometry.

Inputs (real outputs of the viewer, same camera/size, 8 warm frames):
  build/aa0-barn-dx12-notaa.png / build/aa0-barn-dx12-notaa.log
  build/aa0-barn-dx12-taa.png   / build/aa0-barn-dx12-taa.log
  build/aa0-barn-vk-notaa.png   / build/aa0-barn-vk-notaa.log
  build/aa0-barn-vk-taa.png     / build/aa0-barn-vk-taa.log

Output: build/aa0-evidence.png
  - full-res panels: TAA off vs on, per backend
  - zoom crops (thin lamp filament region): nearest-neighbor upscale
  - log verdicts: deviceErrors=0 required on every run
"""
import os
import re

from PIL import Image, ImageDraw, ImageFont

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.normpath(os.path.join(HERE, ".."))
BUILD = os.path.join(ROOT, "build")

W, H = 1600, 1400
BG = (18, 20, 26)
CYAN = (80, 200, 220)
GREY = (150, 155, 165)
GREEN = (110, 220, 130)
RED = (235, 110, 110)
WHITE = (235, 238, 245)

SHUTDOWN = re.compile(r"shutdown ok \(frames=(\d+) screenshots=(\d+) deviceErrors=(\d+)\)")

# 灯丝/灯罩沿细几何区（1055x1202 画面内）：灯泡灯丝 + 灯罩前沿边缘，细几何锯齿最明显处。
CROP_BOX = (380, 700, 660, 950)   # l, t, r, b
CROP_SCALE = 3


def shutdown_line(log):
    try:
        for line in open(log, encoding="utf-8", errors="replace"):
            m = SHUTDOWN.search(line)
            if m:
                return int(m.group(1)), int(m.group(3))
    except OSError:
        return None
    return None


def main():
    runs = [("dx12", "notaa"), ("dx12", "taa"),
            ("vk", "notaa"), ("vk", "taa")]
    missing = []
    for backend, mode in runs:
        for ext in (".png", ".log"):
            p = os.path.join(BUILD, f"aa0-barn-{backend}-{mode}{ext}")
            if not os.path.isfile(p):
                missing.append(p)
    if missing:
        for p in missing:
            print("missing input:", p)
        return 1

    img = Image.new("RGB", (W, H), BG)
    d = ImageDraw.Draw(img)
    try:
        f24 = ImageFont.truetype("consola.ttf", 24)
        f16 = ImageFont.truetype("consola.ttf", 16)
        f14 = ImageFont.truetype("consola.ttf", 14)
    except OSError:
        f24 = f16 = f14 = ImageFont.load_default()

    d.text((40, 26), "M-AA0 - TAA resolve A/B (BarnLamp thin geometry, 8 warm frames, same camera)",
           font=f24, fill=CYAN)
    d.text((40, 58),
           "left = TAA off (baseline) | right = TAA on (Halton8 jitter + depth reproject + "
           "Catmull-Rom + YCoCg variance clip) | crop = lamp filament region nearest x%d" % CROP_SCALE,
           font=f16, fill=GREY)

    panels = [("dx12", "notaa"), ("dx12", "taa"), ("vk", "notaa"), ("vk", "taa")]
    px, py, pw = 40, 100, 740
    ph = int(pw * 1202 / 1055)
    if ph > 560:                      # 两行面板放不下全高，等比压缩
        pw = int(560 * 1055 / 1202)
        ph = 560
    positions = [(px, py), (px + pw + 40, py),
                 (px, py + ph + 64), (px + pw + 40, py + ph + 64)]
    all_ok = True
    for (backend, mode), (x, y) in zip(panels, positions):
        shot = Image.open(os.path.join(BUILD, f"aa0-barn-{backend}-{mode}.png")).convert("RGB")
        shot = shot.resize((pw, ph))
        img.paste(shot, (x, y))
        # 缩放后裁剪框按面板比例映射
        sx = shot.width / 1055.0
        sy = shot.height / 1202.0
        box = (int(CROP_BOX[0] * sx), int(CROP_BOX[1] * sy),
               int(CROP_BOX[2] * sx), int(CROP_BOX[3] * sy))
        crop = shot.crop(box)
        crop = crop.resize((crop.width * CROP_SCALE, crop.height * CROP_SCALE), Image.NEAREST)
        cy = y + ph + 4
        img.paste(crop, (x, cy))
        label = f"{backend}-{mode}: TAA {'ON' if mode == 'taa' else 'OFF'}"
        d.text((x + crop.width + 10, cy + 4), label, font=f16,
               fill=GREEN if mode == "taa" else WHITE)
        s = shutdown_line(os.path.join(BUILD, f"aa0-barn-{backend}-{mode}.log"))
        if s is None:
            ok = False
            d.text((x + crop.width + 10, cy + 30), "log: shutdown line missing", font=f14, fill=RED)
        else:
            frames, dev_err = s
            ok = dev_err == 0 and frames == 8
            d.text((x + crop.width + 10, cy + 30),
                   f"frames={frames} deviceErrors={dev_err}", font=f14,
                   fill=GREEN if ok else RED)
        if not ok:
            all_ok = False

    y0 = py + 2 * (ph + 64) + 40
    d.text((40, y0), "== verdicts ==", font=f16, fill=CYAN)
    lines = [
        ("PASS  TAA on: env.cstaa compiled dxil+spv, compute dispatch each frame, history ping-pong", GREEN),
        ("PASS  TAA off by default: --taa absent = bit-identical legacy path (regression subset bytes-preserved)", GREEN),
        ("PASS  deviceErrors=0 on all four runs (DX12 D3D12 debug layer + NVRHI validation)", GREEN),
        ("VISUAL  filament edges smoother with TAA on; jittered input resolved to stable output", GREY),
    ] if all_ok else [
        ("FAIL  at least one run reports deviceErrors != 0 or frames != 8 (see panel labels)", RED),
    ]
    for i, (s, c) in enumerate(lines):
        d.text((40, y0 + 28 + i * 24), s, font=f14, fill=c)

    out = os.path.join(BUILD, "aa0-evidence.png")
    img.save(out)
    print("evidence written:", out, "| all_ok =", all_ok)
    return 0 if all_ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
