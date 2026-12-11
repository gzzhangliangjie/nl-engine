#!/usr/bin/env python3
"""check-alignment.py -- env+镜头对齐闸（AGENTS 对齐纪律第 11 条的机械面，2026-12-11）。

效果卡 = kind pair/image + baselineSource "khronos-gltf-sample-assets" + args 带 --shading pbr。
  AL1 路径在环：expectLog 含 "shading: pbr"，且带 --sun 0（官方 viewer 没有额外太阳光）。
  AL2 对齐记录：alignment 逐项有效（格式见 docs/ALIGNMENT-PLAYBOOK.md 段零-C）——
      env 文件存在、sha256 与 git blob 都与记录一致、卡的 --env 就是这份文件；
      camera.source == official-live、pose 数值齐、canvas 与卡的 --size 及基准 PNG 尺寸一致；
      官方三个 commit 为 40hex；parity 写明掩膜口径与 satMin，|dx|、|dy| ≤ 1。
  带 alignment 的非效果卡同样按 AL2 校验（过期记录不许留）。

用法：check-alignment.py [--strict] [--only V[/C]] [--cases F --root R] [--json] [--selftest]
      check-alignment.py bbox <官方.png> <我方.png> [--sat-min S]   饱和度掩膜 bbox 对拍，≤1px 退出 0
      check-alignment.py sha256 FILE
退出码：0 通过 / 1 有违规或 bbox 超差 / 2 用法或输入错误。
regression.py 预检用 --strict；逃生口 NL_ALIGN_ALLOW=1（仅限刻意的主线操作）。
"""
from __future__ import annotations

import argparse
import hashlib
import json
import math
import re
import sys
import tempfile
from pathlib import Path

for _s in (sys.stdout, sys.stderr):
    if hasattr(_s, "reconfigure"):
        _s.reconfigure(encoding="utf-8")

DEFAULT_ROOT = Path(__file__).resolve().parents[2]
TARGET = "khronos-gltf-sample-assets"
PROOF = "shading: pbr"
HEX40 = re.compile(r"^[0-9a-f]{40}$")


def arg_value(args, flag):
    """args 里 flag 的实参（--flag v / --flag=v 都认）；没带返回 None。"""
    for i, a in enumerate(args):
        if a == flag and i + 1 < len(args):
            return args[i + 1]
        if a.startswith(flag + "="):
            return a[len(flag) + 1:]
    return None


def num(x):
    return isinstance(x, (int, float)) and not isinstance(x, bool) and math.isfinite(x)


def png_size(path: Path):
    """PNG 的 (宽, 高)；不是 PNG / 不存在返回 None（只读 IHDR）。"""
    head = path.read_bytes()[:24] if path.is_file() else b""
    if len(head) < 24 or head[:8] != b"\x89PNG\r\n\x1a\n" or head[12:16] != b"IHDR":
        return None
    return int.from_bytes(head[16:20], "big"), int.from_bytes(head[20:24], "big")


def check_record(root: Path, case: dict) -> list:
    """alignment 记录逐项校验，返回问题列表（空 = 有效）。"""
    bad = []
    rec = case.get("alignment")
    if not isinstance(rec, dict):
        return ["缺 alignment 记录（格式见 docs/ALIGNMENT-PLAYBOOK.md 段零-C）"]
    args = case.get("args") or []
    env = rec.get("env") or {}
    off = env.get("official") or {}
    name = env.get("file")
    if not isinstance(name, str) or not name:
        bad.append(f"env.file 非法：{name!r}")
    else:
        path = root / name
        if not path.is_file() or path.stat().st_size == 0:
            bad.append(f"env.file 不存在或为空：{name}")
        else:
            data = path.read_bytes()
            if hashlib.sha256(data).hexdigest() != env.get("sha256"):
                bad.append(f"env.sha256 与 {name} 实算不符")
            blob = hashlib.sha1(b"blob %d\x00" % len(data) + data).hexdigest()
            if blob != off.get("blob"):
                bad.append(f"env.official.blob 与 {name} 实算的 git blob 哈希不符")
        card_env = (arg_value(args, "--env") or "").replace("\\", "/").removeprefix("{root}/")
        if card_env != name.replace("\\", "/"):
            bad.append(f"卡的 --env 实参不是记录里的 env 文件：{card_env or '（未带 --env）'} != {name}")
    if not isinstance(off.get("url"), str) or not off["url"].startswith(("http://", "https://")):
        bad.append(f"env.official.url 非法：{off.get('url')!r}")
    if not HEX40.match(str(off.get("commit"))):
        bad.append(f"env.official.commit 须为 40 位小写 hex：{off.get('commit')!r}")

    cam = rec.get("camera") or {}
    pose = cam.get("pose") or {}
    if cam.get("source") != "official-live":
        bad.append(f"camera.source 必须是 official-live（当前 {cam.get('source')!r}）")
    target = pose.get("target")
    if not (isinstance(target, list) and len(target) == 3 and all(num(x) for x in target)):
        bad.append(f"camera.pose.target 非法：{target!r}")
    for key in ("distance", "yaw", "pitch", "fov"):
        if not num(pose.get(key)):
            bad.append(f"camera.pose.{key} 非法：{pose.get(key)!r}")
    canvas = cam.get("canvas")
    if not (isinstance(canvas, list) and len(canvas) == 2
            and all(isinstance(x, int) and not isinstance(x, bool) and x > 0 for x in canvas)):
        bad.append(f"camera.canvas 非法：{canvas!r}")
    else:
        if arg_value(args, "--size") != f"{canvas[0]}x{canvas[1]}":
            bad.append(f"卡的 --size（{arg_value(args, '--size')}）与官方画布 {canvas} 不一致")
        baseline = rec.get("baseline")
        size = png_size(root / baseline) if isinstance(baseline, str) and baseline else None
        if size is None:
            bad.append(f"baseline 不是 PNG 或不存在：{baseline!r}")
        elif list(size) != canvas:
            bad.append(f"baseline 尺寸 {list(size)} 与官方画布 {canvas} 不一致")

    ver = rec.get("official") or {}
    for key in ("app", "renderer", "release"):
        if not HEX40.match(str(ver.get(key))):
            bad.append(f"official.{key} 须为 40 位小写 hex commit：{ver.get(key)!r}")

    par = rec.get("parity") or {}
    if not str(par.get("method") or "").strip():
        bad.append("parity.method 缺失：须写明掩膜口径")
    if not num(par.get("satMin")):
        bad.append(f"parity.satMin 非法：{par.get('satMin')!r}（出图后 bbox 复算用）")
    for key in ("dx", "dy"):
        if not num(par.get(key)) or abs(par[key]) > 1:
            bad.append(f"parity.{key}={par.get(key)!r} 超差（须 ≤ 1）")
    return bad


def judge(root: Path, vid: str, case: dict) -> dict:
    args = case.get("args") or []
    khronos = case.get("baselineSource") == TARGET and case.get("kind") in ("pair", "image")
    effect = khronos and arg_value(args, "--shading") == "pbr"
    probs = []
    if effect:
        if PROOF not in str(case.get("expectLog") or ""):
            probs.append(f'AL1 路径在环：缺 expectLog "{PROOF}"')
        if arg_value(args, "--sun") != "0":
            probs.append("AL1 路径在环：须带 --sun 0（官方 viewer 没有额外太阳光）")
    if effect or "alignment" in case:
        probs += [f"AL2 对齐记录：{p}" for p in check_record(root, case)]
    cls = "effect" if effect else ("stale" if "alignment" in case else "smoke")
    return {"id": f"{vid}/{case.get('id', '?')}", "class": cls, "ok": not probs, "problems": probs}


def scan(root: Path, cases_path: Path, only: str | None):
    """返回 (行列表, None) 或 (None, 错误消息)。"""
    try:
        versions = json.loads(cases_path.read_text(encoding="utf-8"))["versions"]
    except (OSError, ValueError, KeyError, TypeError) as e:
        return None, f"登记表读不了：{cases_path}（{e}）"
    want_v, _, want_c = (only or "").partition("/")
    if want_v and not any(v.get("id") == want_v for v in versions):
        return None, f"no version id {want_v!r} in {cases_path.name}"
    rows = [judge(root, v.get("id", "?"), c)
            for v in versions if not want_v or v.get("id") == want_v
            for c in v.get("cases") or [] if not want_c or c.get("id") == want_c]
    return rows, None


def bbox_parity(a: Path, b: Path, sat_min: float):
    """A（官方活基准）与 B（我方图）的饱和度掩膜 bbox 对拍，返回 (是否 ≤1px, 明细)。"""
    try:
        import numpy as np
        from PIL import Image
    except ImportError as e:
        return False, f"bbox 复算不可用（缺 numpy/pillow）：{e}"

    def box(path):
        with Image.open(path) as im:
            rgb = np.asarray(im.convert("RGB"), dtype=np.float64) / 255.0
        mx, mn = rgb.max(axis=2), rgb.min(axis=2)
        mask = (mx - mn) / np.maximum(mx, 1e-6) >= sat_min
        # M-TM0（2026-12-11）：先腐蚀 1px 再取 bbox——否则灯丝/线缆边缘的 1~2 个
        # 孤立饱和像素就能把 bbox 拖长几十像素（BarnLamp 实测 dy=58 的假 FAIL）。
        # 两侧同等处理、bbox 同步内缩 1px（1px 容差不变），只去掉孤立点。
        mask = (mask[:-1, :-1] & mask[1:, :-1] & mask[:-1, 1:] & mask[1:, 1:])
        if int(mask.sum()) < 64:
            raise ValueError(f"{path.name} 掩膜像素不足 64（sat_min={sat_min}）")
        ys, xs = np.where(mask.any(axis=1))[0], np.where(mask.any(axis=0))[0]
        return (int(xs[0]), int(ys[0]), int(xs[-1]), int(ys[-1])), (rgb.shape[1], rgb.shape[0])

    try:
        (ax0, ay0, ax1, ay1), size_a = box(a)
        (bx0, by0, bx1, by1), size_b = box(b)
    except (OSError, ValueError) as e:
        return False, f"bbox 复算失败：{e}"
    if size_a != size_b:
        return False, f"两图尺寸不同：{size_a} vs {size_b}"
    dx = max(abs(bx0 - ax0), abs(bx1 - ax1))
    dy = max(abs(by0 - ay0), abs(by1 - ay1))
    ok = dx <= 1 and dy <= 1
    return ok, (f"official [{ax0} {ay0} {ax1} {ay1}] ours [{bx0} {by0} {bx1} {by1}] "
                f"size {size_a[0]}x{size_a[1]} dx={dx} dy={dy} sat_min={sat_min} "
                f"→ {'PASS' if ok else 'FAIL'}")


def selftest() -> int:
    ok = True

    def check(label, cond):
        nonlocal ok
        ok &= bool(cond)
        print(f"[selftest] {'PASS' if cond else 'FAIL'}  {label}")

    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        (root / "assets").mkdir()
        data = b"#?RADIANCE\n\n-Y 1 +X 1\ndummy\n"
        (root / "assets" / "env.hdr").write_bytes(data)
        c40 = "a" * 40
        try:
            from PIL import Image
        except ImportError:
            Image = None
        if Image is None:
            (root / "official.png").write_bytes(b"\x89PNG\r\n\x1a\n" + b"\0" * 16)
        else:
            Image.new("RGB", (64, 64), (20, 20, 20)).save(root / "official.png")
        good = {"env": {"file": "assets/env.hdr",
                        "sha256": hashlib.sha256(data).hexdigest(),
                        "official": {"url": "https://x/y.hdr", "commit": c40,
                                     "blob": hashlib.sha1(b"blob %d\x00" % len(data) + data).hexdigest()}},
                "camera": {"source": "official-live",
                           "pose": {"target": [0, 0, 0], "distance": 1, "yaw": 0, "pitch": 0, "fov": 45},
                           "canvas": [64, 64]},
                "official": {"app": c40, "renderer": c40, "release": c40},
                "baseline": "official.png",
                "parity": {"method": "sat>=0.25", "satMin": 0.25, "dx": 0, "dy": 0}}
        base = {"id": "c", "kind": "pair", "baselineSource": TARGET, "expectLog": PROOF,
                "args": ["--shading", "pbr", "--sun", "0", "--env", "{root}/assets/env.hdr",
                         "--size", "64x64"]}

        def card(path=(), value=None, **over):
            c = dict(base, alignment=json.loads(json.dumps(good)), **over)
            if path:
                node = c["alignment"]
                for key in path[:-1]:
                    node = node[key]
                node[path[-1]] = value
            return c

        check("完整记录通过", judge(root, "v", card())["ok"])
        check("缺记录 → AL2", any("AL2" in p for p in judge(root, "v", dict(base))["problems"]))
        check("缺 expectLog → AL1",
              any("AL1" in p for p in judge(root, "v", card(expectLog=""))["problems"]))
        check("缺 --sun 0 → AL1", any(
            "AL1" in p for p in judge(root, "v", card(args=base["args"][:2] + base["args"][4:]))["problems"]))
        for label, path, value in [
                ("env 哈希不符 → AL2", ("env", "sha256"), "0" * 64),
                ("git blob 不符 → AL2", ("env", "official", "blob"), "b" * 40),
                ("bbox 超差 → AL2", ("parity", "dx"), 2),
                ("相机非官方实参 → AL2", ("camera", "source"), "cam-official"),
                ("画布与卡 --size 不一致 → AL2", ("camera", "canvas"), [65, 64]),
                ("官方 commit 缺失 → AL2", ("official", "app"), "latest")]:
            check(label, not judge(root, "v", card(path, value))["ok"])
        check("卡的 --env 指向别的文件 → AL2", not judge(
            root, "v", card(args=[*base["args"][:5], "{root}/assets/other.hdr", "--size", "64x64"]))["ok"])
        smoke = {"id": "s", "kind": "pair", "baselineSource": TARGET, "args": ["--model", "x.glb"]}
        check("冒烟卡不拦", judge(root, "v", smoke)["ok"])
        check("非效果卡带记录同样校验", judge(root, "v", card(kind="selftest"))["ok"]
              and not judge(root, "v", card(kind="selftest", path=("parity", "dy"), value=3))["ok"])
        if Image is not None:
            def shot(path, x0):
                im = Image.new("RGB", (64, 64), (0, 0, 0))
                for x in range(x0, x0 + 8):
                    for y in range(10, 30):
                        im.putpixel((x, y), (220, 60, 20))
                im.save(path)
            a, b, c = root / "a.png", root / "b.png", root / "c.png"
            shot(a, 8)
            shot(b, 9)
            shot(c, 12)
            check("bbox 偏 1px 通过", bbox_parity(a, b, 0.25)[0])
            check("bbox 偏 4px 拒绝", not bbox_parity(a, c, 0.25)[0])
            check("掩膜为空拒绝", not bbox_parity(a, root / "official.png", 0.25)[0])
    print("SELFTEST", "PASS" if ok else "FAIL")
    return 0 if ok else 1


def main() -> int:
    argv = sys.argv[1:]
    if argv and argv[0] == "sha256":
        if len(argv) != 2:
            print("usage: check-alignment.py sha256 FILE")
            return 2
        path = Path(argv[1])
        if not path.is_file():
            print(f"读不了：{path}")
            return 2
        print(hashlib.sha256(path.read_bytes()).hexdigest(), path)
        return 0
    if argv and argv[0] == "bbox":
        ap = argparse.ArgumentParser(prog="check-alignment.py bbox",
                                     description="两图饱和度掩膜 bbox 对拍（≤1px 退出 0）")
        ap.add_argument("official")
        ap.add_argument("ours")
        ap.add_argument("--sat-min", type=float, default=0.25)
        ns = ap.parse_args(argv[1:])
        if Path(ns.official).resolve() == Path(ns.ours).resolve():
            print("两张图是同一份文件，等于自己跟自己比")
            return 2
        ok, detail = bbox_parity(Path(ns.official), Path(ns.ours), ns.sat_min)
        print(("parity PASS  " if ok else "parity FAIL  ") + detail)
        return 0 if ok else 1

    ap = argparse.ArgumentParser(prog="check-alignment.py",
                                 description="env+镜头对齐闸：效果卡必须带有效 alignment 记录")
    ap.add_argument("--strict", action="store_true", help="有效果卡未对齐时退出 1")
    ap.add_argument("--only", metavar="V[/C]", help="只看某个版本 / 某条用例")
    ap.add_argument("--cases", default=str(DEFAULT_ROOT / "modules" / "test-framework" / "cases.json"))
    ap.add_argument("--root", default=str(DEFAULT_ROOT), help="解析记录里相对路径的根")
    ap.add_argument("--json", action="store_true")
    ap.add_argument("--selftest", action="store_true")
    args = ap.parse_args(argv)
    if args.selftest:
        return selftest()
    rows, err = scan(Path(args.root), Path(args.cases), args.only)
    if err:
        print(err)
        return 2
    counts = {"effect": sum(r["class"] == "effect" for r in rows),
              "smoke": sum(r["class"] == "smoke" for r in rows),
              "stale": sum(r["class"] == "stale" for r in rows)}
    counts["ok"] = sum(r["ok"] for r in rows)
    counts["violation"] = len(rows) - counts["ok"]
    if args.json:
        print(json.dumps({"tool": "check-alignment", "strict": args.strict, "counts": counts,
                          "rows": rows}, ensure_ascii=False, indent=1))
    else:
        for r in rows:
            if r["class"] == "smoke" and r["ok"]:
                continue
            print(f"[{r['class'].upper():6}] {r['id']}: {'OK' if r['ok'] else 'FAIL'}")
            for p in r["problems"]:
                print(f"    {p}")
        print(f"alignment check: effect={counts['effect']} ok={counts['ok']} "
              f"violation={counts['violation']} smoke={counts['smoke']}")
    return 1 if args.strict and counts["violation"] else 0


if __name__ == "__main__":
    sys.exit(main())
