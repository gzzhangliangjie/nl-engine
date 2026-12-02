#!/usr/bin/env python3
"""M-CS3 基线重拍闭环：全量回归 → FAIL 渲染卡精确 reshoot → 复验，至收敛（≤3 轮）。

受 CS3 线性化影响的卡由数据驱动判定（bytes FAIL = 受影响），
非渲染 FAIL（文本用例/selftest）不 reshoot，另行定性。
"""
import json
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
TF = HERE.parent / "modules" / "test-framework"
sys.path.insert(0, str(TF / "showcase"))

PY = sys.executable


def run(cmd, log):
    with open(log, "w", encoding="utf-8") as f:
        rc = subprocess.run(cmd, stdout=f, stderr=subprocess.STDOUT, cwd=str(HERE.parent)).returncode
    return rc


def parse_fails(log):
    """从 regression 日志提取 [FAIL] 的 (version, case) 对（仅渲染卡）。"""
    out = []
    for ln in Path(log).read_text(encoding="utf-8", errors="replace").splitlines():
        if ln.startswith("[FAIL] "):
            body = ln[len("[FAIL] "):]
            parts = body.split()
            if len(parts) >= 2 and "/" in parts[0]:
                vid, cid = parts[0].split("/", 1)
                be = parts[1] if len(parts) > 1 else ""
                out.append((vid, cid, be))
    return out


def full_gate(tag):
    log = f"build/cs3-gate-{tag}.log"
    rc = run([PY, str(TF / "regression.py"), "--jobs", "4"], log)
    fails = parse_fails(log)
    return rc, fails, log


def main():
    env_note = "NL_CMD_MAINREPO=1 NL_REG_FULL=1 需在外部设置（wt 闸）"
    for rnd in range(1, 4):
        tag = f"r{rnd}"
        rc, fails, log = full_gate(tag)
        # 去重保序，仅保留有 baselines 的渲染卡
        with open(TF / "cases.json", encoding="utf-8") as f:
            data = json.load(f)
        shoot_specs, skip = [], []
        seen = set()
        for vid, cid, be in fails:
            key = f"{vid}/{cid}"
            if key in seen:
                continue
            seen.add(key)
            ver = next((v for v in data["versions"] if v["id"] == vid), None)
            case = next((c for c in ver.get("cases", []) if c.get("id") == cid), None) if ver else None
            if case and case.get("baselines"):
                shoot_specs.append(key)
            else:
                skip.append(key)
        print(f"[round {rnd}] gate rc={rc} FAIL={len(fails)} reshoot={len(shoot_specs)} non-render={len(skip)}")
        for k in skip:
            print("   non-render FAIL:", k)
        if not shoot_specs:
            print(f"[round {rnd}] no render fails — CONVERGED")
            return 0
        # 精确重拍
        shoot_log = f"build/cs3-reshoot-{tag}.log"
        rc2 = run([PY, str(TF / "reshoot_cases.py")] + shoot_specs, shoot_log)
        print(f"[round {rnd}] reshoot rc={rc2} ({len(shoot_specs)} cases)")
        if rc2 != 0:
            print("reshoot had failures — check", shoot_log)
    print("NOT CONVERGED after 3 rounds")
    return 1


if __name__ == "__main__":
    sys.exit(main())
