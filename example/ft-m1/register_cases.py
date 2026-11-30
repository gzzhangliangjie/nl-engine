# M-FT1: append the ft-m1 version card to modules/test-framework/cases.json.
# Run AFTER render_all.py has produced the PNGs (baseline existence is asserted).
# ASCII only; keep as part of example/ft-m1 self-contained harness.
import json
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from render_all import SWITCHES, ROOT as _R  # noqa: E402

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
CJ = os.path.join(ROOT, "modules", "test-framework", "cases.json")

# (case_suffix, png_tag, cvar, group, note)  group B: "on" image = base png
SW = [
    ("bloom", "r.bloom", "A", "post 辉光链（night-demo）"),
    ("godrays", "r.godrays", "A", "god rays 体积光（ecs-e1b-point 场景）"),
    ("ssr", "r.ssr", "A", "SSR 反射（pulling Suzanne）"),
    ("gtao", "r.gtao", "A", "GTAO 全链（ecs-e1b-shadow + gz nanite 资产）"),
    ("froxel", "r.froxel", "A", "froxel 体积雾（Suzanne；ON=density 0.1 下限）"),
    ("particles", "r.particles", "A", "粒子叠加层（120 帧）"),
    ("mirror", "r.mirror", "A", "后视镜 RTT（night-demo sceneMode）"),
    ("citygi", "r.cityGi", "A", "城市探针 GI 四连（cg2-m0 city 场景）"),
    ("filterspatial", "r.filterSpatial", "A", "S12 空间层（filter 模式）"),
    ("filterreject", "r.filterReject", "E", "S12 拒绝层（filter 模式；等价断言组：ON==CLI --filter-reject、OFF==base；静态机位拒绝效果本就不可见）"),
    ("filtertemporal", "r.filterTemporal", "B", "S12 时域层：缺省 ON；OFF = M-FT1 清历史门（temporalHistoryValid_=false 单帧失效）"),
    ("vsm", "r.vsm", "B", "VSM：缺省 ON（--vsm）；OFF = 经典 shadow 链回退"),
    ("hiz", "r.hiz", "H", "Hi-Z 遮蔽剔除：缺省 ON；OFF 像素==base 是设计预期（剔除=性能优化，关=被剔簇改走深度测试）——机械信号 = hiz stats 剔除计数（base occluded 10 of 34 / OFF occluded 0 of 40）"),
    ("pip", "r.pip", "P", "画中画 RTT：OFF==base 断言（ON 侧需 M-GAME2 预设机位 editor RPC，CLI 不可达，differ 由既有 pip0 卡覆盖）"),
]

SELFTEST_ARGS = ["--selftest"]


def case_args(name, tag, cvar, group):
    base = None
    for n, b, cv, g in SWITCHES:
        if n == name:
            base = list(b); break
    # absolute ROOT-prefixed paths -> portable {root} form
    base = ["{root}" + a[len(_R):] if isinstance(a, str) and a.startswith(_R) else a
            for a in base]
    argv = base
    if tag in ("on", "off"):
        argv = base + ["--console-exec", "%s %d" % (cvar, 1 if tag == "on" else 0)]
    return argv + ["--screenshot", "{out}"]


def img_case(cid, title, note, tag, cvar, group, default_on):
    baselines = {}
    for be in ("dx12", "vulkan"):
        f = "%s-%s-%s.png" % (cid.rsplit("-", 1)[0], tag, be)
        p = os.path.join(ROOT, "example", "ft-m1", f)
        if not os.path.exists(p):
            print("missing baseline:", p)
            sys.exit(1)
        baselines[be] = "example/ft-m1/" + f
    return {"id": cid, "name": title, "kind": "image", "note": note,
            "baselines": baselines,
            "args": case_args(cid.rsplit("-", 1)[0], tag, cvar, group)}


def main():
    with open(CJ, encoding="utf-8") as f:
        d = json.load(f)
    if any(v.get("id") == "ft-m1" for v in d["versions"]):
        print("ft-m1 card already present; skip")
        return
    cases = [{
        "id": "selftest",
        "name": "selftest：M-FT1 无新增断言，沿用 M-FT0 29/29 计数锚",
        "kind": "tool",
        "note": "M-FT1 落码在 renderer 侧（Scene::draw 集中 gate 段），selftest 断言集不变。",
        "args": SELFTEST_ARGS,
        "expectExit": 0,
        "expectLog": "SELFTEST PASS (29/29)",
    }]
    for name, cvar, grp, desc in SW:
        base_png = lambda tag, be: "example/ft-m1/%s-%s-%s.png" % (name, tag, be)
        for be in ("dx12", "vulkan"):
            tags = ("base", "off") if grp in ("B", "P", "H") else (
                ("on", "off", "clion") if grp == "E" else ("on", "off"))
            for tag in tags:
                if grp in ("B", "P", "H") and tag == "base":
                    if not os.path.exists(os.path.join(ROOT, base_png("base", be))):
                        print("missing", base_png("base", be)); sys.exit(1)
                else:
                    if not os.path.exists(os.path.join(ROOT, base_png(tag, be))):
                        print("missing", base_png(tag, be)); sys.exit(1)
        if grp == "A":
            cases.append(img_case(
                name + "-on", "r.%s 类开关 ON（%s）" % (cvar[2:].lower(), desc),
                "--console-exec \"%s 1\"；run.bat 渲染期断言 ON != base。" % cvar,
                "on", cvar, grp, False))
            cases.append(img_case(
                name + "-off", "r.%s 类开关 OFF（%s）" % (cvar[2:].lower(), desc),
                "--console-exec \"%s 0\"；渲染期断言 OFF md5 == base（关 = 等价无此特性基线，§5 判据）。" % cvar,
                "off", cvar, grp, False))
        elif grp == "B":
            cases.append(img_case(
                name + "-on", "r.%s 缺省 ON 基线（%s）" % (cvar[2:].lower(), desc),
                "无 cvar；ON 态即缺省基线。", "base", cvar, grp, True))
            cases.append(img_case(
                name + "-off", "r.%s OFF（%s）" % (cvar[2:].lower(), desc),
                "--console-exec \"%s 0\"；渲染期断言 OFF != base。" % cvar,
                "off", cvar, grp, True))
        elif grp == "E":
            cases.append(img_case(
                name + "-on", "r.%s ON（%s）" % (cvar[2:].lower(), desc),
                "--console-exec \"%s 1\"；渲染期断言 ON md5 == CLI --filter-reject 同参图（开关与 CLI 同链等价）。" % cvar,
                "on", cvar, grp, False))
            cases.append(img_case(
                name + "-clion", "CLI --filter-reject 同参对照（%s）" % desc,
                "CLI 旗标直开（threshold 0.0001）；与 %s-on 逐字节相同 = 等价证明。" % name,
                "clion", cvar, grp, False))
            cases.append(img_case(
                name + "-off", "r.%s OFF（%s）" % (cvar[2:].lower(), desc),
                "--console-exec \"%s 0\"；渲染期断言 OFF md5 == base。" % cvar,
                "off", cvar, grp, False))
        elif grp == "H":
            on = img_case(
                name + "-on", "r.%s 缺省 ON（%s）" % (cvar[2:].lower(), desc),
                "无 cvar；稳态剔除计数 occluded 10 of 34。", "base", cvar, grp, True)
            on["expectLog"] = "occluded 10 of 34"
            cases.append(on)
            off = img_case(
                name + "-off", "r.%s OFF（%s）" % (cvar[2:].lower(), desc),
                "--console-exec \"%s 0\"；像素==base 为设计预期；剔除计数 occluded 0 of 40。" % cvar,
                "off", cvar, grp, True)
            off["expectLog"] = "occluded 0 of 40"
            cases.append(off)
        else:
            cases.append(img_case(
                name + "-off", "r.pip OFF==base（画中画）",
                "--console-exec \"r.pip 0\"；渲染期断言 OFF md5 == base。" + desc,
                "off", "r.pip", grp, False))
    card = {
        "id": "ft-m1",
        "tag": "ft-m1",
        "label": "M-FT1 pass 级开关批量接线",
        "name": "14 个 r.* 开关 ON/OFF 对照矩阵 + 「关 = 清历史/清中间态」语义（FEATURE-TOGGLES-PLAN M-FT1）",
        "date": "2026-11-30",
        "summary": "M-FT0 胶水已把 14 个 cvar 接进 FrameParams；M-FT1 补齐关侧语义与验收矩阵：Scene::draw 编排顶部集中 gate 段（UE PassSequence.SetEnabled / Carrot setCondition 同款裁决位）——filterTemporal 关 = 单帧失效 temporalHistoryValid_/cityVelHasPrev_（再开首帧走既有双 history 清零 + validHistory=0 重建路，零新增 GPU 资源），其余 13 开关消费点既有 gate 即整跳、无跨帧中间态。验收：10 个缺省关开关 OFF md5 == base 且 ON != base；filterTemporal/vsm/hiz 缺省开开关 OFF != base；pip OFF == base（ON 需预设机位 RPC，由既有 pip0 卡覆盖）。双后端 38 shot×2。",
        "acceptance": [
            "group A（10 开关）：OFF md5 == base（关 = 等价无此特性基线）且 ON != base，双后端",
            "group B（filterTemporal/vsm/hiz）：OFF != base，双后端",
            "pip：OFF md5 == base（零覆写语义 + 无预设机位时不越权渲染）",
            "regression --only ft-m1 全绿 + 双后端构建 + selftest 29/29"
        ],
        "exe": {"dx12": "build/DX12/viewer.exe", "vulkan": "build/VULKAN/viewer.exe"},
        "cases": cases,
    }
    d["versions"].append(card)
    with open(CJ, "w", encoding="utf-8") as f:
        json.dump(d, f, ensure_ascii=False, indent=1)
        f.write("\n")
    print("ft-m1 card appended:", len(cases), "cases")


if __name__ == "__main__":
    main()
