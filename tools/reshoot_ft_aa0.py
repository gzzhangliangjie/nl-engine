#!/usr/bin/env python3
"""M-AA0: re-shoot ft-m0/ft-m1 baselines from the latest regression runs dir.

Classification (2026-12-12): ft-m0/ft-m1 baselines (12-04, pre-TM0) drifted due
to M-TM0 whole-frame tonemap relocation; the debt was missed because all three
M-TM1 full-gate logs were truncated by safe-delete (1299/1334/1340 < 1470).
A/B proof: pre-AA0 worktree build vs AA0 build, night-demo bloom-off PNGs are
byte-identical (CMP=0) -> default-off path preserved -> FAIL is TM0 debt.

Usage: python tools/reshoot_ft_aa0.py            # copy runs PNG -> baselines
       python tools/reshoot_ft_aa0.py --dry      # list mapping only
"""
import json
import os
import shutil
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.normpath(os.path.join(HERE, ".."))
CASES = os.path.join(ROOT, "modules", "test-framework", "cases.json")
RUNS = os.path.join(ROOT, "build", "regression", "runs")

CARDS = ("ft-m0", "ft-m1")


def main():
    dry = "--dry" in sys.argv
    cs = json.load(open(CASES, encoding="utf-8"))
    copied = missing = 0
    for v in cs["versions"]:
        if v.get("id") not in CARDS:
            continue
        for c in v.get("cases", []):
            if c.get("kind") != "image":
                continue
            cid = c.get("id") or c.get("case")
            bl = c.get("baselines", {})
            for backend, rel in bl.items():
                src = os.path.join(RUNS, f"{v['id']}-{cid}-{backend}.png")
                dst = os.path.join(ROOT, rel.replace("/", os.sep))
                if not os.path.isfile(src):
                    print("MISS", src)
                    missing += 1
                    continue
                if dry:
                    print("OK  ", src, "->", dst)
                else:
                    os.makedirs(os.path.dirname(dst), exist_ok=True)
                    shutil.copyfile(src, dst)
                    print("COPY", os.path.basename(src), "->", rel)
                copied += 1
    print(f"total={copied} missing={missing} dry={dry}")
    return 1 if missing else 0


if __name__ == "__main__":
    raise SystemExit(main())
