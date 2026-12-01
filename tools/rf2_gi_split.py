#!/usr/bin/env python3
"""M-RF2 GI 刀 · 纯搬移手术（拍板 C 折衷拆分）：
1. scene_gi.cpp 行 25..3097（pollCacheEvidence..drawProbeDots 尾，候选名单块）→ scene_probe.cpp
2. scene_gi.cpp 行 3685..3762（addResolveLayoutItems/addResolveSetItems/writeWaterConstants）
   → scene_shadow.cpp 尾（ns 闭合前；主链/参考链消费，不进裁剪面）
3. scene_gi.cpp 保留头部(1..24) + SSR/GTAO/froxel(3101..3684 + 3763..4449)
三重锚断言（切点锚文本逐字核对），纯机械搬移零行为变化。"""
import sys

GI = "renderer/src/scene_gi.cpp"
SH = "renderer/src/scene_shadow.cpp"
PROBE = "renderer/src/scene_probe.cpp"

lines = open(GI, encoding="utf-8").read().splitlines(keepends=True)
n = len(lines)
assert n == 4449, f"scene_gi.cpp 行数漂移: {n}"

def anchor(idx, expect):
    got = lines[idx]
    assert expect in got, f"锚失配 @行{idx+1}: 期望[{expect}] 实际[{got!r}]"

# 1-based 行号锚核对（0-based = -1）
anchor(24, "void Scene::pollCacheEvidence")           # 25  probe 块头
anchor(3096, "    return true;")                       # 3097 drawProbeDots 尾
anchor(3101, "// M-WAT0（water 轨）：SSR 屏幕空间反射本体") # 3102 SSR 注释块头
anchor(3684, "void Scene::addResolveLayoutItems")      # 3685 resolve 工具头
anchor(3759, "    cmd->writeBuffer(waterConstants_")   # 3760 writeWaterConstants 体
anchor(3760, "}")                                       # 3761 writeWaterConstants 尾
anchor(3763, "// M-ASG2：GTAO 环境遮蔽全链")           # 3764 GTAO 注释块头

probe_block = lines[24:3099]        # 25..3099（含尾随两空行）
resolve_block = lines[3684:3761]    # 3685..3761
rest_head = lines[:24]              # 1..24 头部+includes
rest_tail = lines[3100:3684] + lines[3761:]  # SSR 注释块..3684 + 3762..尾

# 新 TU scene_probe.cpp
hdr = """// ============================================================================
// scene_probe.cpp — M-RF2 GI 刀（拍板 C 折衷拆分，2026-12-02）：从 scene_gi.cpp
// 切出的 **GI 尺链候选裁剪域**（NL_WITH_GI=0 时本 TU 整体不进编译）——probe
// （布点/trace/gather/compose）、城市 GI 四连、S12 filter 三层、世界缓存/
// ReSTir、irradiance dump。纯机械搬移零行为变化；类不拆（成员声明仍在
// scene.hpp）。SSR/GTAO/froxel 留 scene_gi.cpp（非候选名单，不裁）。
#include "scene.hpp"
#include "backend.hpp"       // readFileBytes（两后端共用的字节码读取）
#include "scene_internal.hpp" // M-RF0：跨 TU 共用 helper

#include "nl/core/log.hpp"
#include "nl/core/paths.hpp"
#include "nl/core/env_hdr.hpp"

#include <fstream>
#include <sstream>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace nl::renderer::detail {
"""
open(PROBE, "w", encoding="utf-8", newline="").write(hdr + "".join(probe_block) + "} // namespace nl::renderer::detail\n")

# scene_gi.cpp 重写（头部 + SSR/GTAO/froxel）
newgi = "".join(rest_head) + "".join(rest_tail)
# 头注释更新（域清单去 probe，注记拆分）
newgi = newgi.replace(
    "// 出。内容 = GI 域——probe（布点/trace/gather/compose）、城市 GI 四连、S12\n"
    "// filter 三层、世界缓存/ReSTir、irradiance dump、SSR 全链、GTAO、froxel 体积\n"
    "// 雾、水体/resolve 常量与布局。纯机械搬移，零行为变化；类不拆（成员声明仍\n"
    "// 在 scene.hpp）。",
    "// 出。内容 = GI 域的 **非裁剪部分**——SSR 全链、GTAO、froxel 体积雾。\n"
    "// （M-RF2 GI 刀：probe/城市 GI/ReSTir/世界缓存/filter 三层已切 scene_probe.cpp\n"
    "// ——NL_WITH_GI 裁剪域；水体/resolve 常量与布局已搬 scene_shadow.cpp（主链/\n"
    "// 参考链消费，不进裁剪面）。纯机械搬移，零行为变化；类不拆（成员声明仍在\n"
    "// scene.hpp）。）")
open(GI, "w", encoding="utf-8", newline="").write(newgi)

# scene_shadow.cpp 尾插 resolve 块（ns 闭合前）
sh = open(SH, encoding="utf-8").read().splitlines(keepends=True)
assert "namespace nl::renderer::detail {" in sh[20], "shadow ns 锚失配"
assert sh[-1].startswith("} // namespace nl::renderer::detail"), "shadow 尾锚失配"
ins = "\n".join(["", "// M-RF2 GI 刀：水体/resolve 常量与布局工具自 scene_gi.cpp 搬入（主链/参考链", "// 消费——scene_shadow/scene_demo 的 binding 布局与 reference 链 b7 恒写；", "// 不进 NL_WITH_GI 裁剪面）。纯机械搬移零行为变化。", ""]) + "".join(resolve_block)
open(SH, "w", encoding="utf-8", newline="").write("".join(sh[:-1]) + ins + sh[-1])

print("split ok:", n, "->", len(newgi.splitlines()), "+", len(hdr.splitlines()) + len(probe_block) + 1)
