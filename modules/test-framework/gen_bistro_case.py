#!/usr/bin/env python3
"""M-REF2 外部基线用例卡生成器（Amazon Lumberyard Bistro，NVIDIA ORCA）。

    python modules/test-framework/gen_bistro_case.py            # 生成/刷新 ref-b0 卡
    python modules/test-framework/gen_bistro_case.py --dry-run  # 只打印，不落盘

职责（机械生成，不手抄——cases.json 唯一数据源）：
  1. 检查 assets/models/BistroExterior.glb / BistroInterior.glb 就位（不入库，
     由 build/bistro-dl 的 zip 经 obj2glb.py --merge-materials 转换，见
     assets/thirdparty/baseline_refs/refs/bistro/VENDOR.md 的资产口径）；
  2. 组装 ref-b0 版本卡（2 张 qualitative 用例卡）写入
     modules/test-framework/cases.json（幂等：已有 ref-b0 先删后加，
     其余卡原样保留）；indent=1 + 尾换行 LF（仓库铁律）；
  3. 生成 example/ref-b0/run.bat（ASCII only + CRLF）。

基线口径（2026-11-27）：
  官方基线 = NVIDIA ORCA 官方渲染图（Falcor 路径追踪 + 全材质/光照）。
  我们引擎侧是白模（casual-effects OBJ 无贴图，单材质白 Kd），对照域 =
  **几何构图/建筑密度/规模**，材质与光照不入对照域（卡 note 明示）。
  不进字节 diff（regression qual 档）。
"""
from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent          # modules/test-framework/
ROOT = HERE.parent.parent                       # repo root
CASES_JSON = HERE / "cases.json"
RUN_BAT = ROOT / "example" / "ref-b0" / "run.bat"

VERSION_ID = "ref-b0"

REF_BASE = "assets/thirdparty/baseline_refs/refs/bistro"

# ---- 每模型取景表（探针人工核验后固化；无 --dist = assetSphere 自适应取景）----
# BistroInterior 不入卡（探针结论）：场景 bbox y∈[38.9, 441.8]，OrbitCamera
# pivot Y 恒 0，室内视角需要 pivot-Y 能力（新挂账）；其 glb 留作本地压力资产。
CAM = {
    "BistroExterior": {"yaw": 60, "pitch": 18,
        "ref": f"{REF_BASE}/Bistro_Exterior_1.png",
        "tests": "大规模街景 GI 压力（2.84M tris，ORCA 标称 2,832,120 对账吻合）"},
}


def collect() -> list[dict]:
    out = []
    for name, cam in CAM.items():
        glb = ROOT / "assets" / "models" / f"{name}.glb"
        ref = ROOT / cam["ref"]
        if not glb.is_file():
            print(f"[gen] skip {name}: glb 未就位（先跑 obj2glb.py --merge-materials）",
                  file=sys.stderr)
            continue
        if not ref.is_file():
            print(f"[gen] skip {name}: 官方基线图缺失 {cam['ref']}", file=sys.stderr)
            continue
        out.append({"name": name, "glb": glb, **cam, "ref": ref})
    return out


def case_card(m: dict) -> dict:
    cid = m["name"].lower()
    args = ["--screenshot", "{out}", "--frames", "8", "--no-hud",
            "--size", "960x540",
            "--yaw", str(m["yaw"]), "--pitch", str(m["pitch"]),
            "--cull", "back",
            "--model", f"{m['name']}.glb"]
    card = {
        "id": cid,
        "name": f"{m['name']}（{m['tests']}）",
        "kind": "pair",
        "validation": "qualitative",
        "baselineSource": "nvidia-orca-bistro",
        "license": "CC-BY 4.0",
        "refImage": m["ref"].relative_to(ROOT).as_posix(),
        "note": (f"外部权威基线定性对照：NVIDIA ORCA 官方渲染图（Falcor）。"
                 f"本卡为白模口径（casual-effects OBJ 无贴图，单材质白 Kd），"
                 f"对照域 = 几何构图/建筑密度/规模；材质与光照不入对照域。"
                 f"无 --dist：assetSphere 自适应取景（球心 pivot + 球径 dist）。"
                 f"不进字节 diff（regression qual 档）。"),
        "baselines": {},
        "args": args,
        "command": "viewer.exe " + " ".join(a if a != "{out}" else "<out.png>" for a in args),
        "script": f"example/ref-b0/run.bat {cid}",
    }
    return card


def version_card(models: list[dict]) -> dict:
    return {
        "id": VERSION_ID,
        "label": "M-REF2",
        "name": "外部基线定性对照（NVIDIA ORCA Bistro）",
        "tag": VERSION_ID,
        "date": "2026-11-27",
        "summary": (
            "M-REF2：接入 Amazon Lumberyard Bistro（NVIDIA ORCA，CC-BY 4.0）。"
            "白模口径：casual-effects 权威 OBJ（McGuire CGA 同源，zip 直链 curl 可取）"
            "经 obj2glb.py --merge-materials 转单材质白模 glb（Exterior 2.84M tris / "
            "Interior 1.02M tris，与 ORCA 标称对账吻合）。官方渲染图 = 外部基线，"
            "对照域 = 几何构图/规模（材质/光照不入域，白模口径明示）。"
            "glb 不入库（129MB/37MB，见 VENDOR.md 资产口径）。"),
        "acceptance": [
            "双模型 glb 就位 assets/models/（tri 数与 ORCA 标称对账 ±1%）",
            "双后端拍摄成功、deviceErrors=0、PNG 非空（regression qual 档全 PASS）",
            "每卡 refImage 指向 NVIDIA 官方渲染图且文件存在",
            "取景经人工核验（探针图 + 官方图构图对照）",
        ],
        "exe": {"dx12": "build/DX12/viewer.exe", "vulkan": "build/VULKAN/viewer.exe"},
        "cases": [case_card(m) for m in models],
    }


def write_run_bat(models: list[dict]) -> None:
    labels = "|".join(m["name"].lower() for m in models)
    L: list[str] = []
    L += ["@echo off", "setlocal",
          "rem ==== M-REF2 qualitative reference cases (NVIDIA ORCA Bistro) =====",
          "rem External baseline = official NVIDIA Falcor renders (reference/).",
          "rem White-model scope: geometry composition only, no material/light.",
          f"rem usage: run.bat [all^{labels}]",
          'set "ROOT=%~dp0..\\.."',
          'set "OUT=%ROOT%\\build\\showcase\\runs"',
          'if not exist "%OUT%" mkdir "%OUT%"',
          'set "DX=%ROOT%\\build\\dx12\\viewer.exe"',
          'set "VK=%ROOT%\\build\\vulkan\\viewer.exe"',
          'call :check "%DX%" || exit /b 1',
          'call :check "%VK%" || exit /b 1',
          'set "CASE=%~1"',
          'if "%CASE%"=="" set "CASE=all"',
          ]
    for m in models:
        cid = m["name"].lower()
        L.append(f'if /i "%CASE%"=="{cid}" goto {cid}')
    L += ['if /i "%CASE%"=="all" goto all',
          f"echo usage: run.bat [all^{labels}]",
          "exit /b 1", "", ":all"]
    for m in models:
        cid = m["name"].lower()
        L.append(f"call :{cid} || exit /b 1")
    L.append("exit /b 0")
    for m in models:
        cid = m["name"].lower()
        a = case_card(m)["args"]
        argv = " ".join(a).replace("{out}", "%OUT%\\" + VERSION_ID + "-" + cid + "-@B@.png")
        L += ["", f":{cid}",
              f"echo === M-REF2 {m['name']} (external ref: {m['ref'].name}) ==="]
        for backend, exe in (("DX12", "%DX%"), ("VULKAN", "%VK%")):
            L.append(f'"{exe}" ' + argv.replace("@B@", backend) + " || exit /b 1")
        L.append("exit /b 0")
    L += ["", ":check",
          'if exist "%~1" exit /b 0',
          "echo [ERROR] viewer.exe missing: %~1",
          "echo Build current tree first: scripts\\build-m0.2.bat DX12 / VULKAN",
          "exit /b 1", ""]
    RUN_BAT.parent.mkdir(parents=True, exist_ok=True)
    RUN_BAT.write_bytes(("\r\n".join(L)).encode("ascii"))


def main() -> int:
    ap = argparse.ArgumentParser(description="generate M-REF2 qualitative case cards")
    ap.add_argument("--dry-run", action="store_true")
    args = ap.parse_args()

    models = collect()
    if not models:
        print("[gen] 没有可用模型（先转换 glb，见 VENDOR.md）", file=sys.stderr)
        return 2

    card = version_card(models)
    if args.dry_run:
        print(json.dumps(card, ensure_ascii=False, indent=1)[:2000])
        return 0

    data = json.loads(CASES_JSON.read_text(encoding="utf-8"))
    data["versions"] = [v for v in data["versions"] if v["id"] != VERSION_ID]
    data["versions"].append(card)
    CASES_JSON.write_text(json.dumps(data, ensure_ascii=False, indent=1) + "\n",
                          encoding="utf-8", newline="\n")
    write_run_bat(models)
    print(f"[gen] cases.json +{1} 版本卡（{len(card['cases'])} 用例）；{RUN_BAT.relative_to(ROOT)} 已生成")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
