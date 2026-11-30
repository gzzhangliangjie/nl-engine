#!/usr/bin/env python3
"""colorspace_preview.py -- 由 check-colorspace.py --json 真实输出生成证据图。

M-CS0 交代物（工具版本无 GPU 截图，证据图必须由工具真实输出生成，禁手绘示意）。
用法：
    python tools/colorspace_preview.py --out example/cs-lint/colorspace-lint.png
"""
from __future__ import annotations

import argparse
import json
import subprocess
import sys
from collections import Counter
from pathlib import Path

from PIL import Image, ImageDraw, ImageFont

ROOT = Path(__file__).resolve().parents[1]

BG = (18, 22, 30)
FG = (225, 232, 240)
DIM = (140, 152, 168)
CS1_COLOR = (232, 120, 96)
CS3_COLOR = (110, 170, 235)
GRID = (44, 52, 66)


def load_font(size: int):
    # 中文优先（证据图含中文说明）；msyh/simhei 在 Windows 标准安装。
    for name in ("msyh.ttc", "simhei.ttf", "consola.ttf", "segoeui.ttf", "arial.ttf"):
        try:
            return ImageFont.truetype(name, size)
        except OSError:
            continue
    return ImageFont.load_default()


def run_lint() -> dict:
    out = subprocess.run(
        [sys.executable, str(ROOT / "modules" / "test-framework" / "check-colorspace.py"), "--json"],
        cwd=ROOT, capture_output=True, text=True, encoding="utf-8",
    )
    if out.returncode != 0:
        raise SystemExit(f"lint failed rc={out.returncode}: {out.stderr[:400]}")
    return json.loads(out.stdout)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", default=str(ROOT / "example" / "cs-lint" / "colorspace-lint.png"))
    args = ap.parse_args()

    res = run_lint()
    counts = res["counts"]
    per_file: Counter[str] = Counter()
    for h in res["cs1"]:
        per_file[h["file"]] += 1
    for h in res["cs3"]:
        per_file[h["file"]] += 1

    W, row_h = 1120, 34
    top = 150
    H = top + max(1, len(per_file)) * row_h + 90
    img = Image.new("RGB", (W, H), BG)
    d = ImageDraw.Draw(img)
    f_title = load_font(28)
    f_sub = load_font(17)
    f_row = load_font(16)
    f_small = load_font(14)

    d.text((40, 30), "colorspace lint — report mode (M-CS0)", font=f_title, fill=FG)
    d.text((40, 76),
           f"CS1 hand-written curve: {counts['CS1']}    "
           f"CS3 duplicate definition: {counts['CS3']}    "
           f"CS2 scene-color bypass: SKIPPED (M-CS1 入口对未落地)",
           font=f_sub, fill=DIM)
    d.text((40, 104),
           f"source: python modules/test-framework/check-colorspace.py --json   "
           f"files scanned: {res['files_scanned']}",
           font=f_small, fill=DIM)
    d.line((40, 132, W - 40, 132), fill=GRID, width=1)

    max_n = max(per_file.values()) if per_file else 1
    bar_x0, bar_x1 = 560, W - 90
    y = top
    for i, (path, n) in enumerate(sorted(per_file.items(), key=lambda kv: (-kv[1], kv[0]))):
        if i % 2 == 0:
            d.rectangle((32, y - 4, W - 32, y + row_h - 6), fill=(24, 29, 39))
        d.text((44, y), path, font=f_row, fill=FG)
        w = int((bar_x1 - bar_x0) * n / max_n)
        cs1 = sum(1 for h in res["cs1"] if h["file"] == path)
        cs3 = sum(1 for h in res["cs3"] if h["file"] == path)
        # CS1 段（主）+ CS3 段（叠加右侧）
        w1 = int(w * cs1 / max(1, cs1 + cs3))
        d.rectangle((bar_x0, y + 3, bar_x0 + w1, y + 21), fill=CS1_COLOR)
        d.rectangle((bar_x0 + w1, y + 3, bar_x0 + w, y + 21), fill=CS3_COLOR)
        d.text((bar_x0 + w + 10, y + 2), str(n), font=f_row, fill=FG)
        y += row_h

    # legend
    ly = H - 66
    d.rectangle((44, ly + 4, 62, ly + 20), fill=CS1_COLOR)
    d.text((70, ly + 2), "CS1 hand-written curve", font=f_small, fill=DIM)
    d.rectangle((270, ly + 4, 288, ly + 20), fill=CS3_COLOR)
    d.text((296, ly + 2), "CS3 duplicate definition", font=f_small, fill=DIM)
    d.text((560, ly + 2), "M-CS1 目标：全部收进 colorspace.slangh 单源，存量归零",
           font=f_small, fill=DIM)

    out = Path(args.out)
    out.parent.mkdir(parents=True, exist_ok=True)
    img.save(out)
    print(f"wrote {out} ({img.width}x{img.height}), files={len(per_file)}, "
          f"CS1={counts['CS1']}, CS3={counts['CS3']}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
