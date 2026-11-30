#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""准备 Babylon 对齐 harness 的本地资产（大文件不随仓库分发）。

资产清单与哈希以 manifest.json 为准：
  - ToyCar.glb / babylon_studio.env：从仓库 assets/ 复制（若存在）
  - babylon.js / babylonjs.loaders.min.js：从 jsdelivr 9.38.0 下载

用法:
    python prepare_assets.py [--force] [--no-verify]

退出码: 0 全部就绪；1 有缺失/哈希不符/下载失败。
"""
import argparse
import hashlib
import json
import os
import shutil
import sys
import urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
ASSETS = os.path.join(HERE, "assets")
MANIFEST = os.path.join(HERE, "manifest.json")
ROOT = os.environ.get("NL_ROOT") or os.path.abspath(os.path.join(HERE, "..", ".."))


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def download(url, dst):
    print("download %s" % url)
    tmp = dst + ".part"
    urllib.request.urlretrieve(url, tmp)
    os.replace(tmp, dst)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--force", action="store_true", help="重新复制/下载")
    ap.add_argument("--no-verify", action="store_true", help="跳过 sha256 校验")
    args = ap.parse_args()

    with open(MANIFEST, "r", encoding="utf-8") as f:
        manifest = json.load(f)
    os.makedirs(ASSETS, exist_ok=True)

    bad = 0
    for name, info in manifest["files"].items():
        dst = os.path.join(ASSETS, name)
        if args.force or not os.path.exists(dst):
            local = info.get("local")
            if local:
                src = os.path.join(ROOT, local)
                if not os.path.exists(src):
                    print("MISSING %s (expected at %s)" % (name, src))
                    bad += 1
                    continue
                shutil.copy2(src, dst)
                print("copy %s -> %s" % (src, dst))
            elif info.get("url"):
                try:
                    download(info["url"], dst)
                except Exception as exc:  # noqa: BLE001 - 网络失败统一报错退出
                    print("DOWNLOAD FAILED %s: %s" % (name, exc))
                    bad += 1
                    continue
            else:
                print("NO SOURCE for %s" % name)
                bad += 1
                continue

        if not args.no_verify and os.path.exists(dst):
            got = sha256(dst)
            if got != info["sha256"]:
                print("HASH MISMATCH %s\n  got %s\n  exp %s" % (name, got, info["sha256"]))
                bad += 1
            else:
                print("OK %s %s" % (name, got[:12]))

    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
