#!/usr/bin/env python3
"""M-WEA2: 按卡重生成基线（逐 case × 后端跑 viewer --screenshot 基线路径）。

用法: python tools/gen_card_baselines.py <version>
读 modules/test-framework/cases.json 该版本的 cases，逐条以 args 跑 exe（{out} = baseline 路径），
直接覆写 example/ 基线 PNG。重拍后必须接 regression --only <version> bytes 复验。
"""
import json
import io
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
EXE = {
    "dx12": "build/DX12/viewer.exe",
    "vulkan": "build/VULKAN/viewer.exe",
}

# 与 modules/test-framework/showcase/server.py:build_argv 同口径：{root}=仓库根，
# 其余 {key} 由 case params 解析（缺省值取基线参数）。此前本工具只替换 {out}，
# 带 --env {root}/... 的卡拿到字面路径 → HDR 读失败 → deviceErrors=1 → rc!=0，
# 但 PNG 仍被写出（缺 env 的脏基线），却被计入 FAIL。修：占位符全解析 + 先写临时
# 路径、只在 rc==0 时落基线，杜绝失败污染 example/。
def build_rebase_argv(case: dict, out: str) -> list[str]:
    params = dict(case.get("params") or {})
    argv: list[str] = []
    for token in case.get("args", []):
        if token == "{out}":
            argv.append(out)
            continue

        def sub(m: re.Match) -> str:
            key = m.group(1)
            if key == "root":
                return str(ROOT)
            if key in params:
                return str(params[key])
            raise ValueError(f"unresolved placeholder {{{key}}} in case args")

        argv.append(re.sub(r"\{(\w+)\}", sub, token))
    return argv


def main() -> int:
    if len(sys.argv) != 2:
        print("usage: gen_card_baselines.py <version>")
        return 2
    version = sys.argv[1]
    data = json.load(io.open("modules/test-framework/cases.json", encoding="utf-8"))
    ver = next((v for v in data["versions"] if v["id"] == version), None)
    if ver is None:
        print(f"version not found: {version}")
        return 2
    failed = 0
    for case in ver["cases"]:
        if "baselines" not in case:   # tool/文本型用例（expectLog 锚），无截图基线
            print(f"[skip] {case['id']} (no baselines)")
            continue
        for backend, exe in EXE.items():
            out = case["baselines"][backend]
            os.makedirs(os.path.dirname(out), exist_ok=True)
            # 先写临时文件，只有 rc==0 才拷到基线路径，避免失败留下脏基线。
            tmp = os.path.join("build", f".rebase-{case['id']}-{backend}.png")
            if os.path.isfile(tmp):
                os.remove(tmp)
            try:
                argv = build_rebase_argv(case, tmp)
            except ValueError as e:
                print(f"[FAIL] {case['id']} {backend} -> {out}  argv: {e}")
                failed += 1
                continue
            cmd = [exe] + argv
            try:
                r = subprocess.run(cmd, capture_output=True, text=True, timeout=120,
                                   cwd=str(ROOT))
                ok = r.returncode == 0 and os.path.isfile(tmp)
                if ok:
                    shutil.copyfile(tmp, out)
            except subprocess.TimeoutExpired:
                ok = False
                r = None
            status = "OK" if ok else "FAIL"
            print(f"[{status}] {case['id']} {backend} -> {out}")
            if not ok and r is not None:
                print("  stderr:", (r.stderr or r.stdout or "")[-300:])
            if not ok:
                failed += 1
    print(f"done: {len(ver['cases']) * 2 - failed}/{len(ver['cases']) * 2} OK")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
