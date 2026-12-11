#!/usr/bin/env python3
"""M-REF1: Cornell Box qualitative case card generator.

Builds the classic Cornell Box as a pure-data ECS scene (no engine changes):
  - walls = Cube.glb entities with tint (renderer scene pipeline has the
    textureless-primitive fallback: baseColorFactor -> 1x1 texture, scene.cpp
    "无贴图 primitive 兜底");
  - ceiling area light approximated by a 3x4 point-light grid (LightComponent
    JSON supports type 0/1 only; --rect-light params are hardcoded in viewer
    and do not fit the 2-unit room);
  - front wall intentionally omitted so the orbit camera (yaw/pitch/dist
    around origin) sees into the box from outside.

Geometry/colors are taken verbatim from assets/thirdparty/refs/cornell-box/scene/
(scene_v3.xml / scene-v4.pbrt, CC0) via bbox extraction of the pbrt mesh data.
Reference image: assets/thirdparty/refs/cornell-box/cornell-box.png
(bitterli resources, CC0; Tungsten path-traced reference also ships inside the
scene zips).

Idempotent: re-running regenerates scene/run.bat and replaces the ref-c0
version card in cases.json (indent=1 + LF, merge driver rules unchanged).
"""

from __future__ import annotations

import io
import json
import math
import struct
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent.parent
VERSION_ID = "ref-c0"
SCENE_DIR = ROOT / "example" / "ref-c0"
CUBE_GLB = ROOT / "assets" / "models" / "Cube.glb"
REF_IMG = ROOT / "assets" / "thirdparty" / "cornell-box" / "reference" / "cornell-box.png"

# --- 权威几何（pbrt-v4 scene bbox 提取，单位=米）---------------------------
# 房间 2x2x2：x[-1,1] y[0,2] z[-1,1]；左墙红右墙绿（原始 Cornell 数据口径）。
WHITE = (0.725, 0.71, 0.68)
RED = (0.63, 0.065, 0.05)
GREEN = (0.14, 0.45, 0.091)
# 灯：y=1.98，x[-0.24,0.23] z[-0.22,0.16]，radiance 17:12:4 暖白
LIGHT_RGB = (1.0, 12.0 / 17.0, 4.0 / 17.0)
LIGHT_Y = 0.96
GRID_X = (-0.15, 0.0, 0.15)
GRID_Z = (-0.15, -0.05, 0.05, 0.15)
LIGHT_INTENSITY = 1.0  # 初值，试拍后调
LIGHT_RANGE = 6.0

# yaw（度）：块体旋转近似（pbrt bbox 反推；qualitative 精度足够）
SHORT_YAW_DEG = 8.0
TALL_YAW_DEG = 18.9


def quat_yaw(deg: float) -> list[float]:
    r = math.radians(deg) / 2.0
    return [0.0, math.sin(r), 0.0, math.cos(r)]


# ---------------------------------------------------------------------------
# Cube.glb：单位立方体（半边 0.5），无贴图（scene 管线兜底 1x1 baseColorFactor）
# ---------------------------------------------------------------------------
def cube_verts() -> tuple[list[float], list[float], list[float], list[int]]:
    """返回 positions(24*3) normals(24*3) uvs(24*2) indices(36)。"""
    h = 0.5
    faces = [  # (normal, u_axis, v_axis)
        ((1, 0, 0), (0, 0, -1), (0, 1, 0)),
        ((-1, 0, 0), (0, 0, 1), (0, 1, 0)),
        ((0, 1, 0), (1, 0, 0), (0, 0, -1)),
        ((0, -1, 0), (1, 0, 0), (0, 0, 1)),
        ((0, 0, 1), (1, 0, 0), (0, 1, 0)),
        ((0, 0, -1), (-1, 0, 0), (0, 1, 0)),
    ]
    pos: list[float] = []
    nrm: list[float] = []
    uv: list[float] = []
    idx: list[int] = []
    for n, ua, va in faces:
        base = len(pos) // 3
        for su, sv in ((-1, -1), (1, -1), (1, 1), (-1, 1)):
            pos += [n[0] * h + ua[0] * h * su + va[0] * h * sv,
                    n[1] * h + ua[1] * h * su + va[1] * h * sv,
                    n[2] * h + ua[2] * h * su + va[2] * h * sv]
            nrm += list(n)
            uv += [(su + 1) * 0.5, (sv + 1) * 0.5]
        idx += [base, base + 1, base + 2, base, base + 2, base + 3]
    return pos, nrm, uv, idx


def write_cube_glb(path: Path) -> None:
    pos, nrm, uv, idx = cube_verts()

    # bufferViews：4 字节对齐顺排；accessors：POS/NRM f32 VEC3、UV f32 VEC2、
    # 索引 u32 SCALAR（带 POSITION min/max）
    sections = [
        (struct.pack(f"<{len(pos)}f", *pos), 24, "VEC3", 5126, True),
        (struct.pack(f"<{len(nrm)}f", *nrm), 24, "VEC3", 5126, False),
        (struct.pack(f"<{len(uv)}f", *uv), 24, "VEC2", 5126, False),
        (struct.pack(f"<{len(idx)}I", *idx), 36, "SCALAR", 5125, False),
    ]
    blobs: list[bytes] = []
    views: list[dict] = []
    accessors: list[dict] = []
    offset = 0
    for data, count, vtype, ctype, want_mm in sections:
        if offset % 4:
            blobs.append(b"\x00" * (4 - offset % 4))
            offset += 4 - offset % 4
        views.append({"buffer": 0, "byteOffset": offset, "byteLength": len(data)})
        offset += len(data)
        blobs.append(data)
        acc: dict = {"bufferView": len(views) - 1, "componentType": ctype,
                     "count": count, "type": vtype}
        if want_mm:
            xs, ys, zs = pos[0::3], pos[1::3], pos[2::3]
            acc["min"] = [min(xs), min(ys), min(zs)]
            acc["max"] = [max(xs), max(ys), max(zs)]
        accessors.append(acc)
    bin_data = b"".join(blobs)
    if offset % 4:
        bin_data += b"\x00" * (4 - offset % 4)

    gltf = {
        "asset": {"version": "2.0", "generator": "nl-engine gen_cornell_case"},
        "scene": 0, "scenes": [{"nodes": [0]}],
        "nodes": [{"mesh": 0, "name": "Cube"}],
        "meshes": [{"primitives": [{"attributes": {"POSITION": 0, "NORMAL": 1,
                                                   "TEXCOORD_0": 2},
                                    "indices": 3, "material": 0, "mode": 4}]}],
        "materials": [{"name": "white", "pbrMetallicRoughness": {
            "baseColorFactor": [1.0, 1.0, 1.0, 1.0],
            "metallicFactor": 0.0, "roughnessFactor": 1.0}}],
        "bufferViews": views, "accessors": accessors,
        "buffers": [{"byteLength": len(bin_data)}],
    }
    js = json.dumps(gltf, separators=(",", ":")).encode("utf-8")
    if len(js) % 4:
        js += b" " * (4 - len(js) % 4)
    total = 12 + 8 + len(js) + 8 + len(bin_data)
    with io.open(path, "wb") as f:
        f.write(struct.pack("<III", 0x46546C67, 2, total))       # glTF magic
        f.write(struct.pack("<II", len(js), 0x4E4F534A))         # JSON chunk
        f.write(js)
        f.write(struct.pack("<II", len(bin_data), 0x004E4942))   # BIN chunk
        f.write(bin_data)


# ---------------------------------------------------------------------------
# 场景 JSON
# ---------------------------------------------------------------------------
def entity(eid: int, name: str, pos: list[float], scale: list[float],
           tint: list[float], rot: list[float] | None = None,
           roughness: float = 0.9) -> dict:
    t = {"position": pos, "scale": scale, "rotation": rot or [0.0, 0.0, 0.0, 1.0]}
    return {"id": eid, "name": name, "flags": 0, "parent": 0,
            "components": {
                "Transform": t,
                "Model": {"mesh": "Cube.glb",
                          "tint": [round(c, 4) for c in tint],
                          "roughness": roughness, "metallic": 0.0},
            }}


def light_entity(eid: int, name: str, pos: list[float]) -> dict:
    return {"id": eid, "name": name, "flags": 0, "parent": 0,
            "components": {
                "Transform": {"position": pos, "scale": [1.0, 1.0, 1.0],
                              "rotation": [0.0, 0.0, 0.0, 1.0]},
                "Light": {"type": 1, "direction": [0.0, -1.0, 0.0],
                          "color": [round(c, 4) for c in LIGHT_RGB],
                          "intensity": LIGHT_INTENSITY,
                          "position": pos, "range": LIGHT_RANGE},
            }}


def scene_json() -> dict:
    ents: list[dict] = []
    nid = 1

    def add(*a, **kw) -> None:
        nonlocal nid
        ents.append(entity(nid, *a, **kw))
        nid += 1

    TH = 0.05  # 墙厚
    # 地板 / 天花板 / 背墙（白）
    add("floor", [0.0, -1.0 - TH / 2, 0.0], [2.2, TH, 2.2], WHITE)
    add("ceiling", [0.0, 1.0 + TH / 2, 0.0], [2.2, TH, 2.2], WHITE)
    add("back-wall", [0.0, 0.0, -1.0 - TH / 2], [2.2, 2.2, TH], WHITE)
    # 左红右绿（原始 Cornell 口径）
    add("left-wall-red", [-1.0 - TH / 2, 0.0, 0.0], [TH, 2.2, 2.2], RED)
    add("right-wall-green", [1.0 + TH / 2, 0.0, 0.0], [TH, 2.2, 2.2], GREEN)
    # 块体（前墙留空 = 相机通道）
    add("short-box", [0.328, -0.7, 0.375], [0.75, 0.6, 0.72], WHITE,
        rot=quat_yaw(SHORT_YAW_DEG))
    add("tall-box", [-0.335, -0.4, -0.291], [0.6, 1.2, 0.72], WHITE,
        rot=quat_yaw(-TALL_YAW_DEG))
    # 3x4 点光网格近似天花板面光（0.47x0.38 @ y=1.98）
    for gx in GRID_X:
        for gz in GRID_Z:
            ents.append(light_entity(nid, f"light-{gx:+.2f}-{gz:+.2f}",
                                     [gx, LIGHT_Y, gz]))
            nid += 1

    return {"version": 1, "nextID": nid, "ambient": 0.05,
            "entities": ents}


# ---------------------------------------------------------------------------
# cases.json 卡
# ---------------------------------------------------------------------------
def case_card() -> dict:
    args = ["--scene", "{root}/example/ref-c0/cornell.scene",
            "--no-hud", "--screenshot", "{out}", "--frames", "8",
            "--size", "960x540",
            "--yaw", "0", "--pitch", "0", "--dist", "6.9",
            "--console-exec", "cam.fov 20"]
    return {
        "id": "cornell-box",
        "name": "Cornell Box（GI/软影/色渗定性对照：左红右绿墙 + 顶面光 + 双块）",
        "kind": "pair",
        "validation": "qualitative",
        "baselineSource": "bitterli-resources (CC0)",
        "license": "CC0",
        "refImage": REF_IMG.relative_to(ROOT).as_posix(),
        "note": (
            "外部权威基线定性对照：bitterli CC0 参考渲染（Tungsten 路径追踪收敛图；"
            "zip 内另带同场景多渲染器参考）。引擎侧为直射光点阵近似面光（12 点光网格），"
            "无 GI 间接弹射时色渗弱于参考属已知差异；构造/颜色/机位取自 "
            "assets/thirdparty/refs/cornell-box/scene 权威文本。不进字节 diff。"),
        "baselines": {},
        "args": args,
        "command": "viewer.exe " + " ".join(a if a != "{out}" else "<out.png>"
                                            for a in args),
        "script": "example/ref-c0/run.bat cornell-box",
    }


def version_card() -> dict:
    return {
        "id": VERSION_ID,
        "label": "M-REF1",
        "name": "外部基线定性对照（Cornell Box，纯数据 ECS 场景）",
        "tag": VERSION_ID,
        "date": "2026-11-27",
        "summary": (
            "M-REF1：Cornell Box 接卡。房间 2x2x2 + 左红右绿墙 + 双块 + 顶面光，"
            "几何/颜色取自 assets/thirdparty/refs/cornell-box/scene（CC0 权威文本 bbox "
            "提取）；实现为纯数据 ECS 场景（Cube.glb 实体 tint 着色，零引擎改动）"
            "+ 12 点光网格近似面光（LightComponent JSON 仅 type 0/1，rect 面光旗标"
            "参数硬编码不适用该尺度——rect 参数旗标化挂账）。"
            "qualitative 卡：validation=qualitative + refImage 指 bitterli CC0 "
            "参考渲染，regression qual 档。"),
        "acceptance": [
            "Cube.glb 就位 assets/models/（生成器幂等可重建）",
            "双后端拍摄成功、deviceErrors=0、PNG 非空（regression qual 档全 PASS）",
            "refImage 文件存在；构造对渲染图人工核验（红绿墙/双块/光斑可见）",
        ],
        "exe": {"dx12": "build/DX12/viewer.exe", "vulkan": "build/VULKAN/viewer.exe"},
        "cases": [case_card()],
    }


def write_run_bat() -> None:
    SCENE_DIR.mkdir(parents=True, exist_ok=True)
    L = [
        "@echo off", "setlocal",
        "rem ==== M-REF1 qualitative reference case (Cornell Box) ==============",
        "rem External baseline = bitterli CC0 path-traced reference render.",
        "rem Qualitative comparison only: no byte diff (regression qual tier).",
        "rem usage: run.bat [all|cornell-box]",
        'set "ROOT=%~dp0..\\.."',
        'set "OUT=%ROOT%\\build\\showcase\\runs"',
        'if not exist "%OUT%" mkdir "%OUT%"',
        'set "DX=%ROOT%\\build\\dx12\\viewer.exe"',
        'set "VK=%ROOT%\\build\\vulkan\\viewer.exe"',
        'call :check "%DX%" || exit /b 1',
        'call :check "%VK%" || exit /b 1',
        'set "CASE=%~1"',
        'if "%CASE%"=="" set "CASE=all"',
        'if "%CASE%"=="all" set "CASE=cornell-box"',
        'if not "%CASE%"=="cornell-box" (',
        '  echo [ERROR] unknown case "%CASE%", expected: cornell-box',
        "  exit /b 1",
        ")",
        'set "SCENE=%ROOT%\\example\\ref-c0\\cornell.scene"',
        'if not exist "%SCENE%" (',
        '  echo [ERROR] scene missing: %SCENE%',
        "  exit /b 1",
        ")",
        'set "ARGS=--scene "%SCENE%" --no-hud --frames 8 --size 960x540 '
        '--yaw 0 --pitch 0 --dist 6.9 --console-exec "cam.fov 20"',
        'set "OUTP=%OUT%\\ref-c0-cornell-box-@B@.png"',
        'set "OUTP=%OUTP:@B@=dx12%"',
        'call :shot "%DX%" "%OUTP%" || exit /b 1',
        'set "OUTP=%OUT%\\ref-c0-cornell-box-@B@.png"',
        'set "OUTP=%OUTP:@B@=vulkan%"',
        'call :shot "%VK%" "%OUTP%" || exit /b 1',
        "echo [OK] ref-c0 cornell-box dx12+vulkan shots done",
        "exit /b 0",
        "",
        ":check",
        'if not exist "%~1" (',
        '  echo [ERROR] viewer.exe missing: %~1',
        "  exit /b 1",
        ")",
        "exit /b 0",
        "",
        ":shot",
        'rem %1=exe %2=out png',
        '"%~1" %ARGS% --screenshot "%~2"',
        'if errorlevel 1 (',
        '  echo [ERROR] shot failed: %~2',
        "  exit /b 1",
        ")",
        'if not exist "%~2" (',
        '  echo [ERROR] screenshot missing: %~2',
        "  exit /b 1",
        ")",
        "exit /b 0",
    ]
    text = "\r\n".join(L) + "\r\n"
    if any(ord(c) > 127 for c in text):
        raise SystemExit("run.bat must be ASCII only")
    io.open(SCENE_DIR / "run.bat", "w", encoding="ascii", newline="").write(text)


def main() -> int:
    dry = "--dry-run" in sys.argv
    if not CUBE_GLB.exists():
        if dry:
            print(f"[dry] would write {CUBE_GLB}")
        else:
            write_cube_glb(CUBE_GLB)
            print(f"[gen] {CUBE_GLB.relative_to(ROOT)} ({CUBE_GLB.stat().st_size} B)")
    if not REF_IMG.exists():
        print(f"[warn] reference image missing: {REF_IMG}", file=sys.stderr)

    if dry:
        print("[dry] scene entities:",
              len(scene_json()["entities"]))
        print("[dry] run.bat + cases.json card would be written")
        return 0

    SCENE_DIR.mkdir(parents=True, exist_ok=True)
    sj = scene_json()
    io.open(SCENE_DIR / "cornell.scene", "w", encoding="utf-8", newline="\n").write(
        json.dumps(sj, ensure_ascii=False, indent=1) + "\n")
    print(f"[gen] example/ref-c0/cornell.scene ({len(sj['entities'])} entities)")
    write_run_bat()
    print("[gen] example/ref-c0/run.bat")

    cases_path = HERE / "cases.json"
    data = json.loads(io.open(cases_path, encoding="utf-8").read())
    data["versions"] = [v for v in data["versions"] if v["id"] != VERSION_ID]
    data["versions"].append(version_card())
    io.open(cases_path, "w", encoding="utf-8", newline="\n").write(
        json.dumps(data, ensure_ascii=False, indent=1) + "\n")
    print(f"[gen] cases.json += {VERSION_ID} (1 case)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
