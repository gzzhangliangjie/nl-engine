#!/usr/bin/env python
# -*- coding: utf-8 -*-
"""M-TOOL1 cases.json 驱动：自起 viewer(--editor-bridge) + RPC 断言链一体。

cases.json 卡用 exe={python} 模式（w1-m0 先例）：
    python drive_rpc.py --viewer <viewer.exe 绝对/相对路径> --nfx <e5_spin.nfx>
本进程扮演「编辑器侧 RpcHost」（监听 29110），viewer 作为 client 连入；
断言链与 run.bat 的 verify_rpc.py 相同（getState/setParams/saveNfx/负向），
另加 saveNfx 落盘后的文件复读校验。退出 0 = 全过。
"""
import argparse
import json
import os
import socket
import struct
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from verify_rpc import TestHost, check, FAILS  # noqa: E402


def near(a, b, eps=1e-4):
    return abs(a - b) <= eps * max(1.0, abs(a), abs(b))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--viewer", required=True)
    ap.add_argument("--nfx", required=True)
    args = ap.parse_args()

    viewer = os.path.abspath(args.viewer)
    nfx = os.path.abspath(args.nfx)
    if not os.path.isfile(viewer):
        print(f"[FAIL] viewer missing: {viewer}")
        return 1
    src = json.load(open(nfx, encoding="utf-8"))
    out_path = os.path.join(HERE, "out", "tuned.nfx")
    os.makedirs(os.path.dirname(out_path), exist_ok=True)

    print("=== M-TOOL1 rpc roundtrip driver ===", flush=True)
    host = TestHost()
    proc = subprocess.Popen(
        [viewer, "--editor-bridge", "--particles", "--nfx", nfx],
        cwd=os.path.dirname(viewer) or None,
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        t0 = time.time()
        got_announce = False
        host.accept()
        while time.time() - t0 < 15 and not got_announce:
            for m in host.pump(0.5):
                if m.get("method") == "engine.announce":
                    got_announce = True
        check(got_announce, "viewer connected + engine.announce")

        ok, res = host.call("particles.getState", {})
        check(ok, "particles.getState ok")
        nfxdoc = (res or {}).get("nfx") if isinstance(res, dict) else None
        check(nfxdoc is not None, "getState returns nfx doc")
        e = src["emitter"]
        if nfxdoc:
            ne = nfxdoc["emitter"]
            check(near(ne["rate"][0], e["rate"][0]), "rate round-trip equals source")
            check(near(ne["angVel"][1], e["angVel"][1]), "spin round-trip equals source")

        doc = json.loads(json.dumps(nfxdoc))
        doc["emitter"]["rate"] = [90.0, 120.0]
        doc["render"]["size"] = [0.9, 0.9]
        ok, res = host.call("particles.setParams", {"nfx": doc})
        check(ok, "particles.setParams ok")

        ok, res = host.call("particles.getState", {})
        n2 = (res or {}).get("nfx", {}) if isinstance(res, dict) else {}
        check(near(n2.get("emitter", {}).get("rate", [0, 0])[0], 90.0),
              "re-read: rate 90 in effect")

        ok, res = host.call("particles.saveNfx", {"path": out_path})
        check(ok, "particles.saveNfx ok")
        saved = json.load(open(out_path, encoding="utf-8"))
        check(saved.get("magic") == "NFX1" and near(saved["emitter"]["rate"][0], 90.0),
              "saved file round-trip (magic + rate)")

        bad = {"magic": "NFX1", "emitter": doc["emitter"]}
        ok, res = host.call("particles.setParams", {"nfx": bad})
        check(not ok, "negative: doc without render rejected")
    finally:
        try:
            proc.kill()
        except Exception:
            pass

    print(f"=== {len(FAILS)} failures ===", flush=True)
    return 1 if FAILS else 0


if __name__ == "__main__":
    sys.exit(main())
