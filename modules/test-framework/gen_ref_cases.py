#!/usr/bin/env python3
"""M-REF0 外部基线用例卡生成器（Khronos glTF-Sample-Assets 材质套件）。

    python modules/test-framework/gen_ref_cases.py            # 生成/刷新 ref-m0 卡
    python modules/test-framework/gen_ref_cases.py --dry-run  # 只打印，不落盘

职责（机械生成，不手抄——cases.json 是唯一数据源，本脚本是其写入器）：
  1. 扫 assets/thirdparty/gltf-sample-assets/Models/*/，取有 .glb 的模型；
  2. glb 拷到 assets/models/（viewer --model 白名单域 = basename only）；
  3. 组装 ref-m0 版本卡（每模型一张 qualitative 用例卡）并写入
     modules/test-framework/cases.json 的 versions（幂等：已有 ref-m0 先删后加，
     其余卡原样保留）；写盘口径 indent=1 + 尾换行 LF（仓库铁律）；
  4. 生成 example/ref-m0/run.bat（ASCII only + CRLF，复现入口）。

基线口径（2026-11-27 用户拍板融合式扩展）：
  validation:"qualitative" + refImage 指向 Khronos 官方截图。外部基线的
  IBL 环境 / 相机位 / 色调映射与引擎不同，不进字节 diff（regression
  qual 档只保 exit/expectLog/deviceErrors/PNG 非空闸）。

相机框架表 CAM 是人工核验过的取景（对着渲染图调）；重跑本脚本会覆盖
cases.json 里的 ref-m0 卡，调过框架直接改这里的表再重跑。
"""
from __future__ import annotations

import argparse
import json
import re
import shutil
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent          # modules/test-framework/
ROOT = HERE.parent.parent                       # repo root
MODELS_DIR = ROOT / "assets" / "thirdparty" / "gltf-sample-assets" / "Models"
CASES_JSON = HERE / "cases.json"
RUN_BAT = ROOT / "example" / "ref-m0" / "run.bat"

VERSION_ID = "ref-m0"

# 能力已落地（2026-11-27 白模兜底 + assetSphere 自适应取景，见 renderer/src/scene.cpp
# 与 viewer/main.cpp runNormal）：无贴图模型不再拒 init；dist=None 的卡省略 --dist，
# viewer 按 glb 包围球自动取景（pivot 落球心 XZ）。历史排除表随能力退役。
# ToyCar 曾因「场景自带巨型背景板 + 车不在原点」被 EXCLUDE_FRAMING 挂账——
# 自适应取景（球心 pivot + 球径 dist）落地后解禁，dist=None 交给引擎。
EXCLUDE: set[str] = set()

# ---- 每模型取景表（人工核验后固化；yaw/pitch 度，dist 引擎轨道相机距离）----
# dist=None = 不写 --dist，viewer 按 assetSphere 自适应取景（2026-11-27 能力）。
# note 写「考什么」；gap 写引擎已知不支持的外部特性（定性对照时的预期差异）。
CAM = {
    "MetalRoughSpheres":          {"yaw": 12, "pitch": 22, "dist": 16.0,
        "tests": "金属度/粗糙度 5x5 参数网格（PBR 基础全谱）"},
    "ToyCar":                     {"yaw": 28, "pitch": 12, "dist": None,
        "tests": "clearcoat + 复杂贴图装配（车漆/玻璃/橡胶多材质）",
        "gap": "场景含巨型背景板，自适应取景对全场景取球，车体占画面比例偏小"},
    "AlphaBlendModeTest":         {"yaw": 0, "pitch": 12, "dist": 6.0,
        "tests": "alpha OPAQUE/MASK/BLEND 三模式排序正确性"},
    "MultiUVTest":                {"yaw": 0, "pitch": 2, "dist": 6.0,
        "tests": "TEXCOORD_0/1 双 UV 通道",
        "gap": "引擎单 UV 集，第二 UV 被忽略属预期"},
    "NormalTangentTest":          {"yaw": 12, "pitch": 10, "dist": 3.5,
        "tests": "法线/切线基础贴图（顶点切线 vs 贴图切线）"},
    "NormalTangentMirrorTest":    {"yaw": 12, "pitch": 10, "dist": 3.5,
        "tests": "UV 镜像下法线贴图 handedness（+/- 切线 w）"},
    "SpecularTest":               {"yaw": 0, "pitch": 8, "dist": 2.2,
        "tests": "KHR_materials_specular 镜面反射控制",
        "gap": "specular 扩展引擎未实现，退化为基础 PBR"},
    "TransmissionRoughnessTest":  {"yaw": 0, "pitch": 6, "dist": 2.8,
        "tests": "KHR_materials_transmission 透射 + 粗糙度",
        "gap": "transmission 扩展引擎未实现，退化为不透明"},
    "AnisotropyBarnLamp":         {"yaw": 20, "pitch": 5, "dist": 1.2,
        "tests": "KHR_materials_anisotropy 各向异性高光（真实灯具扫描资产）",
        "gap": "anisotropy 扩展引擎未实现"},
    "GlamVelvetSofa":             {"yaw": 12, "pitch": 9, "dist": None,
        "tests": "KHR_materials_sheen 织物光泽（无贴图 baseColorFactor 路径）",
        "gap": "sheen 扩展引擎未实现，退化为 Lambert 底色"},
    "AttenuationTest":            {"yaw": 12, "pitch": 9, "dist": None,
        "tests": "KHR_materials_attenuation 距离衰减染色",
        "gap": "attenuation 扩展引擎未实现，退化为不透明"},
    "ClearCoatCarPaint":          {"yaw": 12, "pitch": 9, "dist": None,
        "tests": "KHR_materials_clearcoat 清漆层（无贴图 baseColorFactor 路径）",
        "gap": "clearcoat 扩展引擎未实现，退化为光滑 PBR"},
    "IridescenceSuzanne":         {"yaw": 12, "pitch": 9, "dist": None,
        "tests": "KHR_materials_iridescence 薄膜干涉（无贴图 baseColorFactor 路径）",
        "gap": "iridescence 扩展引擎未实现，退化为纯色 PBR"},
}
LICENSE_RE = re.compile(r"\b(CC0|CC-BY(?:-[A-Z0-9]+)*(?:[- ]4\.0|[- ]3\.0)?)\b", re.I)


def model_license(readme: Path) -> str:
    """README Legal 段原文是全称（Creative Commons Attribution 4.0 ...），归一化。"""
    try:
        text = readme.read_text(encoding="utf-8")
    except OSError:
        return "unknown"
    seg = re.search(r"##\s*Legal(.{0,600})", text, re.S)
    seg = seg.group(1) if seg else text
    if re.search(r"NonCommercial", seg, re.I):
        return "CC-BY-NC（硬闸：本套件不该出现，核 VENDOR.md）"
    if re.search(r"CC0|Zero", seg, re.I):
        return "CC0"
    if re.search(r"Attribution", seg, re.I):
        return "CC-BY"
    return "unknown"


def collect() -> list[dict]:
    """扫描模型目录，返回有 glb 且在 CAM 表里的模型条目。"""
    out = []
    for d in sorted(MODELS_DIR.iterdir()):
        if not d.is_dir():
            continue
        glbs = list(d.glob("*.glb"))
        if not glbs:
            continue  # EnvironmentTest 等多文件 glTF：无 glb，VENDOR.md 已注明
        name = d.name
        if name in EXCLUDE:
            print(f"[gen] skip {name}: 在排除表（见 EXCLUDE）", file=sys.stderr)
            continue
        if name not in CAM:
            print(f"[gen] skip {name}: 不在取景表 CAM（补表后重跑）", file=sys.stderr)
            continue
        readme = d / "README.md"
        shot = d / "screenshot"
        ref_img = None
        if shot.is_dir():
            for cand in ("screenshot.png", "screenshot_large.jpg", "screenshot_Large.jpg",
                         "screenshot.jpg"):
                p = shot / cand
                if p.is_file():
                    ref_img = p
                    break
        out.append({
            "name": name,
            "glb_src": glbs[0],
            "readme": readme,
            "ref_img": ref_img,
            "license": model_license(readme) if readme.is_file() else "unknown",
            **CAM[name],
        })
    return out


def case_card(m: dict) -> dict:
    cid = m["name"].lower().replace("_", "-")
    args = ["--screenshot", "{out}", "--frames", "8", "--no-hud",
            "--size", "960x540",
            "--yaw", str(m["yaw"]), "--pitch", str(m["pitch"])]
    if m["dist"] is not None:
        args += ["--dist", str(m["dist"])]
    args += ["--cull", "back", "--model", m["glb_src"].name]
    card = {
        "id": cid,
        "name": f"{m['name']}（{m['tests']}）",
        "kind": "pair",
        "validation": "qualitative",
        "baselineSource": "khronos-gltf-sample-assets",
        "license": m["license"],
        "refImage": m["ref_img"].relative_to(ROOT).as_posix() if m["ref_img"] else None,
        "note": (f"外部权威基线定性对照：Khronos 官方截图（sample viewer，"
                 f"Studio Neutral IBL + ACES）。{('已知差异：' + m['gap'] + '。') if m.get('gap') else ''}"
                 f"不进字节 diff（regression qual 档）。"),
        "baselines": {},   # qualitative：无自家 golden，防误入字节比对
        "args": args,
        "command": "viewer.exe " + " ".join(a if a != "{out}" else "<out.png>" for a in args),
        "script": f"example/ref-m0/run.bat {cid}",
    }
    return card


def version_card(models: list[dict]) -> dict:
    return {
        "id": VERSION_ID,
        "label": "M-REF0",
        "name": "外部基线定性对照（Khronos glTF 材质套件）",
        "tag": VERSION_ID,
        "date": "2026-11-27",
        "summary": (
            "M-REF0：接入 Khronos glTF-Sample-Assets 材质正确性套件（13 模型，"
            "CC0×5/CC-BY×8，NonCommercial 已滤）。每模型一张 qualitative 用例卡："
            "validation=qualitative + refImage 指官方截图，regression 走 qual 档"
            "（exit/expectLog/deviceErrors/PNG 非空，不进字节 diff）。"
            "glb 本体入 assets/models/（与既有测试模型同惯例），基线来源与许可"
            "落 assets/thirdparty/gltf-sample-assets/VENDOR.md。"),
        "acceptance": [
            "13 模型 glb 就位 assets/models/（与 thirdparty 源 md5 一致）",
            "双后端拍摄成功、deviceErrors=0、PNG 非空（regression qual 档全 PASS）",
            "每卡 refImage 指向 Khronos 官方截图且文件存在",
            "取景经人工核验（对渲染图调 CAM 表后重跑生成器）",
        ],
        "exe": {"dx12": "build/DX12/viewer.exe", "vulkan": "build/VULKAN/viewer.exe"},
        "cases": [case_card(m) for m in models],
    }


def write_run_bat(models: list[dict]) -> None:
    """生成 example/ref-m0/run.bat（ASCII only + CRLF；编码门禁口径）。"""
    labels = "|".join(m["name"].lower().replace("_", "-") for m in models)
    L: list[str] = []
    L += ["@echo off", "setlocal",
          "rem ==== M-REF0 qualitative reference cases (Khronos glTF suite) ======",
          "rem External baseline = official Khronos sample-viewer screenshots.",
          "rem Qualitative comparison only: no byte diff (regression qual tier).",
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
        cid = m["name"].lower().replace("_", "-")
        L.append(f'if /i "%CASE%"=="{cid}" goto {cid}')
    L += ['if /i "%CASE%"=="all" goto all',
          f"echo usage: run.bat [all^{labels}]",
          "exit /b 1", "", ":all"]
    for m in models:
        cid = m["name"].lower().replace("_", "-")
        L.append(f"call :{cid} || exit /b 1")
    L.append("exit /b 0")
    for m in models:
        cid = m["name"].lower().replace("_", "-")
        a = case_card(m)["args"]
        argv = " ".join(a).replace("{out}", "%OUT%\\" + VERSION_ID + "-" + cid + "-@B@.png")
        L += ["", f":{cid}",
              f"echo === M-REF0 {m['name']} (external ref: {m['ref_img'].name if m['ref_img'] else 'n/a'}) ==="]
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
    ap = argparse.ArgumentParser(description="generate M-REF0 qualitative case cards")
    ap.add_argument("--dry-run", action="store_true")
    args = ap.parse_args()

    models = collect()
    if not models:
        print("[gen] 没有可用模型（thirdparty 未拉取？先跑 tools/fetch_gltf_sample_assets.sh）",
              file=sys.stderr)
        return 2

    # glb → assets/models/（basename 白名单域）
    copied = 0
    for m in models:
        dst = ROOT / "assets" / "models" / m["glb_src"].name
        if not dst.is_file() or dst.stat().st_size != m["glb_src"].stat().st_size:
            if not args.dry_run:
                shutil.copyfile(m["glb_src"], dst)
            copied += 1
    print(f"[gen] glb 就位 assets/models/：{len(models)} 个（本次拷 {copied}）")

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
