# -*- coding: utf-8 -*-
"""路渲染丢簇 debug：viewer pulling 链实拍 + 沥青像素统计（M-GAME-ROAD 定位用）。

用法: python tools/road_debug_shot.py <viewer参数...> [--tag NAME]
跑完打印沥青色 (43,43,46)+-12 像素占比。
"""
import subprocess, os, sys
from PIL import Image

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
EXE = os.path.join(REPO, "build", "DX12", "viewer.exe")

def main():
    args = sys.argv[1:]
    tag = "road"
    if "--tag" in args:
        i = args.index("--tag"); tag = args[i+1]; del args[i:i+2]
    out = os.path.join(REPO, "build", "DX12", "dbg_%s.png" % tag)
    if os.path.exists(out):
        os.remove(out)
    r = subprocess.run([EXE] + args + ["--screenshot", out],
                       cwd=os.path.dirname(EXE), capture_output=True, text=True, timeout=180)
    if not os.path.exists(out):
        print("viewer rc=%d NO OUTPUT" % r.returncode)
        print((r.stdout or "")[-800:]); print((r.stderr or "")[-800:])
        return 1
    im = Image.open(out).convert("RGB")
    px = im.load(); w, h = im.size
    dark = tot = 0
    for y in range(0, h, 2):
        for x in range(0, w, 2):
            rr, gg, bb = px[x, y]
            tot += 1
            if abs(rr-43) <= 12 and abs(gg-43) <= 12 and abs(bb-46) <= 12:
                dark += 1
    print("rc=%d out=%s asphalt=%.3f%% (%d/%d)" % (
        r.returncode, os.path.basename(out), 100.0*dark/tot, dark, tot))
    return 0

if __name__ == "__main__":
    sys.exit(main())
