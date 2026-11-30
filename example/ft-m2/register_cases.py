# M-FT2: append the ft-m2 version card to modules/test-framework/cases.json.
# Run AFTER render_all.py has produced the PNGs (baseline existence is asserted).
# ASCII only; keep as part of example/ft-m2 self-contained harness.
import json
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from render_all import SWITCHES, ROOT as _R  # noqa: E402

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
CJ = os.path.join(ROOT, "modules", "test-framework", "cases.json")


def case_args(name, tag, cvar):
    base = None
    for n, b, cv, g in SWITCHES:
        if n == name:
            base = list(b); break
    base = ["{root}" + a[len(_R):] if isinstance(a, str) and a.startswith(_R) else a
            for a in base]
    argv = base
    if tag == "nowater":
        argv = [a for a in base if a != "--water"]   # 等价基准 = 同参无水体
    elif tag == "off":
        argv = base + ["--console-exec", "%s 0" % cvar]
    return argv + ["--screenshot", "{out}"]


def img_case(cid, title, note, name, tag, cvar):
    baselines = {}
    for be in ("dx12", "vulkan"):
        f = "%s-%s-%s.png" % (name, tag, be)
        p = os.path.join(ROOT, "example", "ft-m2", f)
        if not os.path.exists(p):
            print("missing baseline:", p)
            sys.exit(1)
        baselines[be] = "example/ft-m2/" + f
    return {"id": cid, "name": title, "kind": "image", "note": note,
            "baselines": baselines,
            "args": case_args(name, tag, cvar)}


def main():
    with open(CJ, encoding="utf-8") as f:
        d = json.load(f)
    if any(v.get("id") == "ft-m2" for v in d["versions"]):
        print("ft-m2 card already present; skip")
        return
    cases = [{
        "id": "selftest",
        "name": "selftest：M-FT2 无新增断言，沿用 29/29 计数锚",
        "kind": "tool",
        "note": "M-FT2 落码在 renderer/viewer 胶水侧，selftest 断言集不变。",
        "args": ["--selftest"],
        "expectExit": 0,
        "expectLog": "SELFTEST PASS (29/29)",
    }]
    # ibl: B group (base=ON, off differs)
    cases.append(img_case(
        "ibl-on", "r.ibl 缺省 ON 基线（ToyCar --env studio_01_2k）",
        "无 cvar；IBL 恒接 = 现状基线（g_envP.x=1）。", "ibl", "base", "r.ibl"))
    cases.append(img_case(
        "ibl-off", "r.ibl OFF（环境光退缺省常数）",
        "--console-exec \"r.ibl 0\" → fp.iblEnable=0 → envP.x=0 → shadePbr env "
        "分支不进（Q4=A 口径）；渲染期断言 OFF != base。", "ibl", "off", "r.ibl"))
    # water: W group (base=--water on; off == no-water baseline; clion=nowater ref)
    cases.append(img_case(
        "water-on", "r.water 缺省 ON 基线（pulling --water Suzanne）",
        "无 cvar；水体全链 = 现状基线。", "water", "base", "r.water"))
    cases.append(img_case(
        "water-off", "r.water OFF（setWaterEnable(false) 整链退缺省）",
        "--console-exec \"r.water 0\" → Scene::setWaterEnable(false)；渲染期断言 "
        "OFF md5 == 同参无 --water 基线（关 = 等价从未有水体）。", "water", "off",
        "r.water"))
    cases.append(img_case(
        "water-nowater", "CLI 无 --water 同参对照（等价基准）",
        "同参去掉 --water；与 water-off 逐字节相同 = 关侧语义证明。", "water",
        "nowater", "r.water"))
    # rall: S group (smoke)
    cases.append(img_case(
        "rall-on", "r.all 群控基线（night-demo）",
        "无 cvar。", "rall", "base", "r.all"))
    cases.append(img_case(
        "rall-off", "r.all 0 群控冒烟（全关含 hiz）",
        "--console-exec \"r.all 0\" → 全部 r.* Bool cvar 置 0（渲染期断言与 base "
        "不同 + exit 0）；r.all 命令逐 cvar 显式 set → userSet 置位走既有胶水。",
        "rall", "off", "r.all"))
    card = {
        "id": "ft-m2",
        "tag": "ft-m2",
        "label": "M-FT2 无开关特性补齐",
        "name": "r.ibl + r.water + r.all 群控 + cityGi 集中裁决（FEATURE-TOGGLES-PLAN M-FT2，Q4/Q5 拍板）",
        "date": "2026-12-01",
        "summary": "① r.ibl（Q4=A）：FrameParams 新增 iblEnable（缺省 true 零漂）→ envP.x = envOn_ && iblEnable → shadePbr env 分支不进 = 环境光退缺省常数（shader 闸 g_envP.x 既有口径，model.slang 零改动）；开侧受限（--env 启动期装载）。② r.water（Q5=A）：只加正开关 OFF 侧 = Renderer::setWaterEnable passthrough（setEnvBackgroundVisible 同款三级转发）整链退缺省；ON 侧需 --water 启动建 pulling 管线；waterNo* 三旗标原样保留为验收 A/B 旗标。③ r.all 群控命令（allEntries 遍历 r.* 前缀逐 cvar setFromString，即时生效）。④ cityGi 消费点收拢 shouldCityGi 集中裁决（UE ShouldRenderXXX 同款纯函数）。⑤ weather/skyBg/toon 接线经 2026-12-01 拍板暂缓（toon 是 shading 枚举族，跨管线语义需单独拍板）。",
        "acceptance": [
            "ibl: OFF != base 双后端（环境光退化可见对照）",
            "water: OFF md5 == 同参无 --water 基线 且 != base，双后端",
            "rall: exit 0 且与 base 不同（群控生效冒烟）",
            "缺省态零漂：--only ft-m1 58/58 复跑绿 + 全量总闸",
            "regression --only ft-m2 全绿 + server --check 退出 0"
        ],
        "exe": {"dx12": "build/DX12/viewer.exe", "vulkan": "build/VULKAN/viewer.exe"},
        "cases": cases,
    }
    d["versions"].append(card)
    with open(CJ, "w", encoding="utf-8") as f:
        json.dump(d, f, ensure_ascii=False, indent=1)
        f.write("\n")
    print("ft-m2 card appended:", len(cases), "cases")


if __name__ == "__main__":
    main()
