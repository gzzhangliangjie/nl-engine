#!/usr/bin/env python3
"""M-NG1 收口：按卡重拍双后端基线（showcase/regression 同语义 exe/argv/cwd）。

用法: python tools/reshoot_ng1.py <version> [<version>...]
逐 case × 后端：exe_for/build_argv/validated_params 与 regression 完全一致，
{out} 直接写 example/ 基线路径。判定 = PNG 落盘 + 退出码符合 expectExit。
重拍后必须接 regression --only <version> 复验 bytes。
"""
from __future__ import annotations

import json
import re
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent          # tools/
ROOT = HERE.parent                              # repo root
sys.path.insert(0, str(HERE / "showcase"))
import server as show  # noqa: E402

sys.path.insert(0, str(HERE))
import tree_gate as _tree_gate  # noqa: E402
_tree_gate.gate(__file__)


def main() -> int:
    if len(sys.argv) < 2:
        print("usage: reshoot_ng1.py <version> [<version>...]")
        return 2
    data = show.load_cases() if hasattr(show, "load_cases") else None
    if data is None:
        import io
        data = json.load(io.open(ROOT / "modules" / "test-framework" / "cases.json", encoding="utf-8"))
    failed = 0
    total = 0
    for ver_id in sys.argv[1:]:
        ver = next((v for v in data["versions"] if v["id"] == ver_id), None)
        if ver is None:
            print(f"[FAIL] version not found: {ver_id}")
            failed += 1
            continue
        for case in ver["cases"]:
            if not case.get("baselines"):
                continue
            for backend in ("dx12", "vulkan"):
                total += 1
                exe = show.exe_for(ver, backend, case)
                if not exe.is_file():
                    print(f"[FAIL] {ver_id}/{case['id']} {backend}: exe 缺失 {exe}")
                    failed += 1
                    continue
                out = show.baseline_for(case, backend)
                out.parent.mkdir(parents=True, exist_ok=True)
                params = show.validated_params(case, {})
                argv = show.build_argv(case, params, out)
                run_cwd = ROOT if case.get("cwd") == "{root}" else exe.parent
                expected = case.get("expectExit", 0)
                try:
                    r = subprocess.run([str(exe), *argv], capture_output=True,
                                       text=True, timeout=120, cwd=str(run_cwd))
                    rc, log = r.returncode, (r.stdout or "") + (r.stderr or "")
                except subprocess.TimeoutExpired:
                    rc, log = -1, ""
                ok = out.is_file() and rc == expected
                # game.exe/viewer 渲染用例 deviceErrors 兜底（与 regression 同口径）
                if ok:
                    m = re.findall(r"deviceErrors=(\d+)", log)
                    de = int(m[-1]) if m else None
                    if de not in (None, 0):
                        ok = False
                        print(f"  deviceErrors={de}")
                tag = "OK" if ok else "FAIL"
                print(f"[{tag}] {ver_id}/{case['id']} {backend} rc={rc}"
                      f" (expect {expected}) -> {out.name}")
                if not ok:
                    print("  log tail:", log[-400:])
                    failed += 1
    print(f"done: {total - failed}/{total} OK")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
