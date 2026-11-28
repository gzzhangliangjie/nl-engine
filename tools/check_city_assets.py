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
  5. base .nmesh 顶点 Y 对账 glb（2026-11-22 第二起事故闸：glb 更新过但
     nmesh 从未重烘——三塔缩水 40%、山头被旧烘焙削掉，闸只查 GLB 不查
     nmesh 全部漏过）。按子网格（NSUB 尾段簇区间）取样：
       terrain prim5 / landmarks prim7 各自 nmesh 顶点 Ymax 必须 = glb
     POSITION accessor Ymax（±1m）。陈旧/削山/缩水直接红。

任何一次重烘/重生成漏槽、漏 sidecar 或 nmesh 陈旧 = 此卡红。仅标准库。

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
FULL_NMESH = REPO_ROOT / "assets/meshlets/city_gz_full.nmesh"  # selftest 注入用
SIDECARS = [
    REPO_ROOT / "assets/meshlets/city_gz_full_lm.origin.json",
    REPO_ROOT / "assets/models/city_gz_full_lm.origin.json",
]
ORIGIN_XZ = (12485.89, -5423.455)  # lm-m0 拍板值（sidecar 唯一权威）

TERRAIN_PRIM = 5   # city_gz_full.glb prim 布局：5 = terrain landcover（DEM）
LANDMARK_PRIM = 7  # _lm 变体追加的地标合并体
Y_TOLERANCE = 1.0  # nmesh vs glb 顶点 Ymax 容差（米）；lod0 位置是 float32 原样拷贝

NMESH_MAGIC = 0x48534D4E        # "NMSH"
NMESH_LOD_MAGIC = 0x444F4C4E    # "NLOD"
NMESH_FB_MAGIC = 0x424C464E     # "NFLB"
NMESH_SUB_MAGIC = 0x4255534E    # "NSUB"


def read_glb(path: Path):
    """返回 (材质数, 各 prim 三角数列表, 各 prim POSITION Ymax 列表)。"""
    buf = path.read_bytes()
    if buf[:4] != b"glTF":
        raise ValueError(f"{path.name}: not glTF magic")
    js_len = struct.unpack_from("<I", buf, 12)[0]
    doc = json.loads(buf[20:20 + js_len])
    n_mat = len(doc.get("materials", []))
    tris, ymaxs = [], []
    for mesh in doc.get("meshes", []):
        for prim in mesh.get("primitives", []):
            idx_acc = doc["accessors"][prim["indices"]]
            tris.append(idx_acc["count"] // 3)
            pos_acc = doc["accessors"][prim["attributes"]["POSITION"]]
            ymaxs.append(float(pos_acc.get("max", [0, 0, 0])[1]))
    return n_mat, tris, ymaxs


def nmesh_submesh_ymax(path: Path, submesh_index: int):
    """读 base .nmesh（v1/2/3；尾段按 magic 识别，顺序不敏感）。

    返回 (子网格总数, 指定子网格顶点 Ymax)。顶点窗口只遍历该子网格的簇，
    避开楼/水等其他子网格顶点对 Ymax 的干扰。
    布局对齐 core/src/meshlet_io.cpp loadNMesh：
      header<IHHIII 20B> + name + meshlet<mcount*52B> + vert<vcount*32B>
      + tri<tcount*3B> + 尾段(NLOD/NFLB/NSUB，各 24/24/16B 头 + payload)。
    """
    blob = path.read_bytes()
    magic, version, name_len, mcount, vcount, tcount = \
        struct.unpack_from("<IHHIII", blob, 0)
    if magic != NMESH_MAGIC:
        raise ValueError(f"{path.name}: bad nmesh magic 0x{magic:08X}")
    off = 20 + name_len
    meshlets = []
    for _ in range(mcount):
        vo, vc = struct.unpack_from("<II", blob, off)
        meshlets.append((vo, vc))
        off += 52
    vraw = blob[off:off + vcount * 32]
    off += vcount * 32 + tcount * 3

    n_sub, ranges = 0, None
    while off + 4 <= len(blob):
        smagic = struct.unpack_from("<I", blob, off)[0]
        if smagic == NMESH_LOD_MAGIC:      # 24B 头 + payload（含锁点/DAG）
            payload = struct.unpack_from("<I", blob, off + 4)[0]
            off += 24 + payload
        elif smagic == NMESH_FB_MAGIC:     # 24B 头 + payload（顶点+索引）
            payload = struct.unpack_from("<I", blob, off + 4)[0]
            off += 24 + payload
        elif smagic == NMESH_SUB_MAGIC:    # 16B 头 + submeshCount*8B 记录
            n_sub = struct.unpack_from("<I", blob, off + 8)[0]
            rec_off = off + 16
            ranges = []
            for _ in range(n_sub):
                cf, cc = struct.unpack_from("<II", blob, rec_off)
                ranges.append((cf, cc))
                rec_off += 8
            off = rec_off
        else:
            raise ValueError(f"{path.name}: unknown tail magic 0x{smagic:08X}")

    if ranges is None:
        raise ValueError(f"{path.name}: no NSUB section (multi-submesh expected)")
    if submesh_index >= n_sub:
        return n_sub, None
    cf0, cc0 = ranges[submesh_index]
    ymax = None
    for ci in range(cf0, cf0 + cc0):
        vo, vc = meshlets[ci]
        for v in range(vo, vo + vc):
            y = struct.unpack_from("<f", vraw, v * 32 + 4)[0]
            if ymax is None or y > ymax:
                ymax = y
    return n_sub, ymax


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

    full_mat, _, _ = read_glb(FULL_GLB)
    if full_mat != 7:
        return fail(f"city_gz_full.glb has {full_mat} materials, expected 7")

    lm_mat, lm_tris, lm_ymaxs = read_glb(LM_GLB)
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

    # ---- 2026-11-22 第二起事故闸：nmesh 陈旧/削山/地标缩水 ----
    try:
        n_sub, terrain_ymax = nmesh_submesh_ymax(LM_NMESH, TERRAIN_PRIM)
    except ValueError as e:
        return fail(str(e))
    if n_sub != 8:
        return fail(f".nmesh has {n_sub} submeshes, expected 8 "
                    f"(nmesh/glb 配对断裂——用错 glb 烘的?)")
    glb_terrain_y = lm_ymaxs[TERRAIN_PRIM]
    if terrain_ymax is None or abs(terrain_ymax - glb_terrain_y) > Y_TOLERANCE:
        return fail(f".nmesh terrain submesh Ymax={terrain_ymax} vs glb prim5 "
                    f"Ymax={glb_terrain_y} (±{Y_TOLERANCE}) —— nmesh 陈旧/削山，"
                    f"重跑 cluster→lod→dag 全链")

    _, lm_ymax = nmesh_submesh_ymax(LM_NMESH, LANDMARK_PRIM)
    glb_lm_y = lm_ymaxs[LANDMARK_PRIM]
    if lm_ymax is None or abs(lm_ymax - glb_lm_y) > Y_TOLERANCE:
        return fail(f".nmesh landmark submesh Ymax={lm_ymax} vs glb prim7 "
                    f"Ymax={glb_lm_y} (±{Y_TOLERANCE}) —— 地标缩水/陈旧 nmesh，"
                    f"重跑 landmarks_to_nanite.py + cluster→lod→dag")

    print(f"pairing ok: full=7mat lm=8mat prim7={lm_tris[7]} tris, "
          f"origin=({ox:.2f},{oz:.2f}) sidecar x2, "
          f"nmesh Y ok (terrain {terrain_ymax:.1f}m / lm {lm_ymax:.1f}m)")
    return 0


def selftest() -> int:
    """注入坏数据验证闸真的会红（防闸本身恒绿的假闸）。"""
    good_glb = LM_GLB.read_bytes()
    good_nmesh = LM_NMESH.read_bytes()
    try:
        # 模拟 11-21 事故：把 lm glb 换成 7 材质版（用 full 的拷贝顶替）
        LM_GLB.write_bytes(FULL_GLB.read_bytes())
        rc = check()
        if rc == 0:
            print("selftest FAIL: broken data passed the gate (gate is fake)")
            return 1
        # 模拟 11-22 事故：nmesh 陈旧（用无地标 7 子网格的 full nmesh 顶替）
        LM_GLB.write_bytes(good_glb)
        LM_NMESH.write_bytes(FULL_NMESH.read_bytes())
        rc = check()
        if rc == 0:
            print("selftest FAIL: stale nmesh passed the gate (gate is fake)")
            return 1
    finally:
        LM_GLB.write_bytes(good_glb)
        LM_NMESH.write_bytes(good_nmesh)
    print("selftest ok: broken pairing / stale nmesh correctly trip the gate")
    return 0


def main() -> int:
    if len(sys.argv) > 1 and sys.argv[1] == "selftest":
        return selftest()
    return check()


if __name__ == "__main__":
    sys.exit(main())
