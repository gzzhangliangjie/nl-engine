#!/usr/bin/env python3
"""按 case 精确重拍基线（比 reshoot_ng1.py 的整版本覆写更安全）。

用法: python modules/test-framework/reshoot_cases.py <version>/<case> [<version>/<case>...]
只重拍点名的 case × 双后端，语义与 reshoot_ng1.py/regression 完全一致
（exe_for/build_argv/validated_params/baseline_for 同源）。重拍后必须跑
regression --only <version> 逐卡复验 bytes。

收口动作：由人拍板后使用，脚本只做覆写不判 PASS/FAIL。
"""
from __future__ import annotations

import io
import json
import re
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent          # modules/test-framework/
ROOT = HERE.parent.parent                       # repo root
sys.path.insert(0, str(HERE / "showcase"))
import server as show  # noqa: E402

sys.path.insert(0, str(ROOT / "tools"))         # tree_gate stays in tools/
import tree_gate as _tree_gate  # noqa: E402
_tree_gate.gate(__file__)


def main() -> int:
    if len(sys.argv) < 2:
        print("usage: reshoot_cases.py <version>/<case> [...]")
        return 2
    with io.open(ROOT / "example" / "cases.json", encoding="utf-8") as f:
        data = json.load(f)
    failed = 0
    total = 0
    for spec in sys.argv[1:]:
        ver_id, _, case_id = spec.partition("/")
        ver = next((v for v in data["versions"] if v["id"] == ver_id), None)
        if ver is None:
            print(f"[FAIL] version not found: {ver_id}")
            failed += 1
            continue
        case = next((c for c in ver.get("cases", []) if c.get("id") == case_id), None)
        if case is None:
            print(f"[FAIL] case not found: {spec}")
            failed += 1
            continue
        if not case.get("baselines"):
            print(f"[FAIL] no baselines: {spec}")
            failed += 1
            continue
        for backend in ("dx12", "vulkan"):
            total += 1
            exe = show.exe_for(ver, backend, case)
            if not exe.is_file():
                print(f"[FAIL] {spec} {backend}: exe missing {exe}")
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
            if ok:
                m = re.findall(r"deviceErrors=(\d+)", log)
                de = int(m[-1]) if m else None
                if de not in (None, 0):
                    ok = False
                    print(f"  deviceErrors={de}")
            tag = "OK" if ok else "FAIL"
            print(f"[{tag}] {spec} {backend} rc={rc} (expect {expected}) -> {out.name}")
            if not ok:
                print("  log tail:", log[-400:])
                failed += 1
    print(f"done: {total - failed}/{total} OK")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
