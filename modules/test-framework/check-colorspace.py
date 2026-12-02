#!/usr/bin/env python3
"""check-colorspace.py -- 色彩空间护栏 lint（M-CS0，报告模式起步）。

规则（2026-11-30 M-CS0 立项，对应 docs/COLORSPACE-PLAN.md §5）：
  CS1  手写曲线：pow(..., 2.2) / pow(..., 1/2.2) / * 2.2f / 0.4545 / 12.92f / 0.04045f
       排除转换函数定义体（精确定义本身是 CS3 的收口对象，不重复计违规）。
  CS2  绕过命名入口读写 scene color —— M-CS1 的 sceneColorLoad/Store 入口对尚未落地，
       本规则当前只登记为 SKIPPED（不产出违规），入口对落地后启用。
  CS3  同名转换函数重复定义（srgbToLinear / linearToSrgb / gamma22Encode / gamma22Decode）。

模式：
  默认       报告模式，打印人读表，退出 0。
  --strict   有违规退出 1（M-CS1 切强制后用于回归 preflight / pre-commit）。
  --json     机器可读输出（供展示台/审计脚本消费）。
  --selftest 内置样例自测（干净样例 0 违规、违规样例命中预期条数）。
  --root P   指定扫描根（默认仓库根，由本文件位置推导）。

退出码：0 报告完成/自测通过；1 --strict 下发现违规；2 用法错误。
"""
from __future__ import annotations

import argparse
import json
import re
import sys
from pathlib import Path

if hasattr(sys.stdout, "reconfigure"):
    sys.stdout.reconfigure(encoding="utf-8")

SHADER_GLOBS = ("*.slang", "*.slangh", "*.hlsl")
DEFAULT_ROOT = Path(__file__).resolve().parents[2]

# ---- CS1: 手写曲线 ----
CS1_PATTERNS = [
    (re.compile(r"pow\s*\([^;]*?,\s*(?:1\.0f?\s*/\s*)?2\.2f?\s*\)"), "pow(...,2.2)"),
    (re.compile(r"pow\s*\([^;]*?,\s*1\.0f?\s*/\s*2\.2f?\s*\)"), "pow(...,1/2.2)"),
    (re.compile(r"\*\s*2\.2f\b"), "* 2.2f"),
    (re.compile(r"\b0\.4545\d*f?\b"), "0.4545"),
    (re.compile(r"\b12\.92f?\b"), "12.92f"),
    (re.compile(r"\b0\.04045f?\b"), "0.04045f"),
]
# 精确 sRGB 定义函数名：这些函数体内的常数不报 CS1（定义归 CS3 管）
EXACT_FUNC_RE = re.compile(
    r"^\s*(?:inline\s+)?(?:float[34])\s+(srgbToLinear|linearToSrgb|gamma22Encode|gamma22Decode"
    r"|csSrgbToLinear|csLinearToSrgb|csGamma22Encode|csGamma22Decode|csLegacyBrighten22)\s*\("
)
# CS3: 重复定义检测（同名同签名）
CS3_FUNC_RE = re.compile(
    r"^\s*(?:inline\s+)?float[34]\s+(srgbToLinear|linearToSrgb|gamma22Encode|gamma22Decode"
    r"|csSrgbToLinear|csLinearToSrgb|csGamma22Encode|csGamma22Decode|csLegacyBrighten22)\s*\("
)


def strip_comment(line: str) -> str:
    """去掉行内 // 注释（不处理块注释，shader 里块注释极少且本规则保守）。"""
    i = line.find("//")
    return line[:i] if i >= 0 else line


def scan_file(path: Path, root: Path) -> tuple[list[dict], list[dict]]:
    """返回 (cs1_hits, cs3_hits)。"""
    cs1: list[dict] = []
    cs3: list[dict] = []
    try:
        lines = path.read_text(encoding="utf-8", errors="replace").splitlines()
    except OSError:
        return cs1, cs3

    # 跟踪精确转换函数体（大括号深度；多行签名 = 定义行无 {，先入 pending
    # 直到遇到 {——M-CS1 修正：旧逻辑对「签名行 } 计数 0」直接不进排除态，
    # 定义体被 CS1 误打）。
    in_exact = 0
    depth = 0
    await_brace = False
    for lineno, raw in enumerate(lines, 1):
        if "cs-exempt" in raw:
            continue  # M-CS1：语义差异处（如 pow(max(..)) 无上界 clamp）显式豁免，随代码走
        code = strip_comment(raw)
        if in_exact:
            if await_brace:
                if "{" in code:
                    await_brace = False
                    depth = code.count("{") - code.count("}")
                continue
            depth += code.count("{") - code.count("}")
            if depth <= 0:
                in_exact = 0
            continue
        m = EXACT_FUNC_RE.match(code)
        if m:
            # 记录 CS3 定义（稍后按函数名聚合判重复）
            cs3.append({
                "rule": "CS3",
                "file": path.relative_to(root).as_posix(),
                "line": lineno,
                "func": m.group(1),
                "text": raw.strip()[:160],
            })
            d = code.count("{") - code.count("}")
            await_brace = "{" not in code
            if d > 0 or await_brace:
                # 多行签名（无同行 {）→ pending 等体；单行完整配平（d==0 且有 {）
                # 不进入体状态（旧口径：d==0 不置位）。
                in_exact = 1
                depth = max(d, 0)
            # 单行函数（d==0）不进入函数体状态
            continue
        for pat, label in CS1_PATTERNS:
            if pat.search(code):
                cs1.append({
                    "rule": "CS1",
                    "file": path.relative_to(root).as_posix(),
                    "line": lineno,
                    "kind": label,
                    "text": raw.strip()[:160],
                })
                break
    return cs1, cs3


def scan(root: Path) -> dict:
    shader_root = root / "renderer" / "shaders"
    files: list[Path] = []
    for g in SHADER_GLOBS:
        files.extend(sorted(shader_root.rglob(g)))

    cs1: list[dict] = []
    cs3_defs: list[dict] = []
    for f in files:
        a, b = scan_file(f, root)
        cs1.extend(a)
        cs3_defs.extend(b)

    # CS3：同名函数出现 >1 次 = 重复定义
    by_func: dict[str, list[dict]] = {}
    for d in cs3_defs:
        by_func.setdefault(d["func"], []).append(d)
    cs3 = []
    for func, defs in sorted(by_func.items()):
        if len(defs) > 1:
            for d in defs:
                d2 = dict(d)
                d2["occurrences"] = len(defs)
                cs3.append(d2)

    return {
        "root": str(root),
        "files_scanned": len(files),
        "cs1": cs1,
        "cs2": [],
        "cs2_status": "SKIPPED (M-CS1 sceneColorLoad/Store 入口对未落地)",
        "cs3": cs3,
        "counts": {"CS1": len(cs1), "CS2": 0, "CS3": len(cs3)},
    }


def print_report(res: dict, as_json: bool) -> None:
    if as_json:
        print(json.dumps(res, ensure_ascii=False, indent=1))
        return
    print(f"colorspace lint (report mode) root={res['root']}")
    print(f"  files scanned: {res['files_scanned']}")
    print(f"  CS1 hand-written curve : {res['counts']['CS1']}")
    print(f"  CS2 scene-color bypass : SKIPPED")
    print(f"  CS3 duplicate function : {res['counts']['CS3']}")
    if res["cs1"]:
        print("\nCS1 hits:")
        for h in res["cs1"]:
            print(f"  {h['file']}:{h['line']}  [{h['kind']}]  {h['text']}")
    if res["cs3"]:
        print("\nCS3 duplicate definitions:")
        for h in res["cs3"]:
            print(f"  {h['file']}:{h['line']}  {h['func']} (x{h['occurrences']})")
    if not res["cs1"] and not res["cs3"]:
        print("\nclean: no violations")


def selftest() -> int:
    clean = """
float3 srgbToLinear(float3 c) {
    return pow(c, float3(2.2));
}
float3 shade() {
    return srgbToLinear(float3(0.5, 0.5, 0.5));
}
"""
    dirty = """
float3 srgbToLinear(float3 c) { return pow(c, float3(2.2)); }
float3 srgbToLinear(float3 c) { return pow(c, float3(2.2)); }
float3 f() { return pow(float3(1.0), 1.0f / 2.2f) * 2.2f; }
float3 g() { return float3(0.04045f, 12.92f, 0.4545f); }
"""
    import tempfile

    def run(src: str) -> dict:
        with tempfile.TemporaryDirectory() as td:
            tdp = Path(td)
            sh = tdp / "renderer" / "shaders"
            sh.mkdir(parents=True)
            (sh / "t.slang").write_text(src, encoding="utf-8")
            return scan(tdp)

    ok = True
    c = run(clean)
    if c["counts"]["CS1"] != 0:
        print(f"SELFTEST FAIL clean: CS1={c['counts']['CS1']}")
        ok = False
    d = run(dirty)
    # dirty: 2 处 pow 2.2（定义体内不报 -> 0）+ 1 处 1/2.2 + 1 处 *2.2f + 3 个常数
    # 期望 CS1 >= 2（1/2.2 与 *2.2f 同一行只报一次）+ 1 行常数（每行只报一次）
    if d["counts"]["CS1"] < 2:
        print(f"SELFTEST FAIL dirty: CS1={d['counts']['CS1']} (expect >=2)")
        ok = False
    if d["counts"]["CS3"] != 2:  # srgbToLinear 两份，各计一条
        print(f"SELFTEST FAIL dirty: CS3={d['counts']['CS3']} (expect 2)")
        ok = False
    print("SELFTEST", "PASS" if ok else "FAIL",
          f"(clean CS1=0; dirty CS1={d['counts']['CS1']} CS3={d['counts']['CS3']})")
    return 0 if ok else 1


def main() -> int:
    ap = argparse.ArgumentParser(
        description="色彩空间护栏 lint（M-CS0 报告模式；--strict 切拦截）")
    ap.add_argument("--root", default=str(DEFAULT_ROOT), help="扫描根（默认仓库根）")
    ap.add_argument("--json", action="store_true", help="JSON 输出")
    ap.add_argument("--strict", action="store_true", help="有违规退出 1")
    ap.add_argument("--selftest", action="store_true", help="内置样例自测")
    args = ap.parse_args()

    if args.selftest:
        return selftest()

    root = Path(args.root).resolve()
    if not (root / "renderer" / "shaders").is_dir():
        print(f"error: {root}/renderer/shaders not found", file=sys.stderr)
        return 2

    res = scan(root)
    print_report(res, args.json)
    if args.strict and (res["counts"]["CS1"] or res["counts"]["CS3"]):
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
