#!/usr/bin/env python3
"""city 资产配对闸（2026-11-22 事故闸）。

事故背景：2026-11-21 18:49 重烘 city_gz_full_lm.glb 漏地标槽（材质 8->7，
188MB->124MB 连 64MB 地标几何一起丢），.nmesh/glb 配对静默断裂——_lm 变体
当时零回归覆盖，次日（11-22）游戏走 nanite 链才以 "renderer init failed"
暴露。此卡把那次事故的失效模式变成机械校验：

  1. city_gz_full.glb    = 7 材质（tier1/2/3 + tier_roof + terrain landcover
                           + 公路沥青 + 水面，M-NG1 口径）
  2. city_gz_full_lm.glb = 8 材质（+1 三座地标共享槽，landmarks_to_nanite.py），
                           prim 7 = 地标合并体（三角数 > 1e6）
  3. city_gz_full_lm.origin.json sidecar 双目录齐备（meshlets/ 与 models/），
     origin 与 lm-m0 拍板值一致 (12485.89, -5423.455)
  4. 配套 .nmesh 文件在位

任何一次重烘/重生成漏槽或漏 sidecar = 此卡红。仅标准库（本机 pip 不可靠）。

用法：
    python tools/check_city_assets.py           # exit 0 = pairing ok
    python tools/check_city_assets.py selftest  # 注入坏数据验证闸会红
"""
import json
import struct
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
FULL_GLB = REPO_ROOT / "assets/models/city_gz_full.glb"
LM_GLB = REPO_ROOT / "assets/models/city_gz_full_lm.glb"
LM_NMESH = REPO_ROOT / "assets/meshlets/city_gz_full_lm.nmesh"
SIDECARS = [
    REPO_ROOT / "assets/meshlets/city_gz_full_lm.origin.json",
    REPO_ROOT / "assets/models/city_gz_full_lm.origin.json",
]
ORIGIN_XZ = (12485.89, -5423.455)  # lm-m0 拍板值（sidecar 唯一权威）


def read_glb(path: Path):
    """返回 (材质数, 各 prim 三角数列表)。"""
    buf = path.read_bytes()
    if buf[:4] != b"glTF":
        raise ValueError(f"{path.name}: not glTF magic")
    js_len = struct.unpack_from("<I", buf, 12)[0]
    doc = json.loads(buf[20:20 + js_len])
    n_mat = len(doc.get("materials", []))
    tris = []
    for mesh in doc.get("meshes", []):
        for prim in mesh.get("primitives", []):
            idx_acc = doc["accessors"][prim["indices"]]
            tris.append(idx_acc["count"] // 3)
    return n_mat, tris


def fail(msg: str) -> int:
    print(f"pairing BROKEN: {msg}")
    return 1


def check() -> int:
    if not FULL_GLB.is_file():
        return fail(f"missing {FULL_GLB}")
    if not LM_GLB.is_file():
        return fail(f"missing {LM_GLB}")
    if not LM_NMESH.is_file():
        return fail(f"missing {LM_NMESH}")

    full_mat, _ = read_glb(FULL_GLB)
    if full_mat != 7:
        return fail(f"city_gz_full.glb has {full_mat} materials, expected 7")

    lm_mat, lm_tris = read_glb(LM_GLB)
    if lm_mat != 8:
        return fail(f"city_gz_full_lm.glb has {lm_mat} materials, expected 8 "
                    f"(11-21 18:49 重烘漏地标槽事故模式)")
    if len(lm_tris) != 8:
        return fail(f"city_gz_full_lm.glb has {len(lm_tris)} primitives, expected 8")
    if lm_tris[7] < 1_000_000:
        return fail(f"landmark slot (prim 7) has {lm_tris[7]} tris, "
                    f"expected > 1e6 (merged facade geometry missing?)")

    for sc in SIDECARS:
        if not sc.is_file():
            return fail(f"missing origin sidecar {sc}")
    side = json.loads(SIDECARS[0].read_text(encoding="utf-8"))
    ox, oz = float(side.get("x", 0.0)), float(side.get("z", 0.0))
    if abs(ox - ORIGIN_XZ[0]) > 0.5 or abs(oz - ORIGIN_XZ[1]) > 0.5:
        return fail(f"origin sidecar ({ox}, {oz}) drifted from lm-m0 value "
                    f"{ORIGIN_XZ}")

    print(f"pairing ok: full=7mat lm=8mat prim7={lm_tris[7]} tris, "
          f"origin=({ox:.2f},{oz:.2f}) sidecar x2, nmesh ok")
    return 0


def selftest() -> int:
    """注入坏数据验证闸真的会红（防闸本身恒绿的假闸）。"""
    import tempfile
    good = LM_GLB.read_bytes()
    try:
        # 模拟 11-21 事故：把 lm glb 换成 7 材质版（用 full 的拷贝顶替）
        LM_GLB.write_bytes(FULL_GLB.read_bytes())
        rc = check()
        if rc == 0:
            print("selftest FAIL: broken data passed the gate (gate is fake)")
            return 1
    finally:
        LM_GLB.write_bytes(good)
    print("selftest ok: broken pairing correctly trips the gate")
    return 0


def main() -> int:
    if len(sys.argv) > 1 and sys.argv[1] == "selftest":
        return selftest()
    return check()


if __name__ == "__main__":
    sys.exit(main())
