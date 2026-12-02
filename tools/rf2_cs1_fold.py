#!/usr/bin/env python3
"""M-CS1 步骤②③：存量转换点收拢进 colorspace.slangh（COLORSPACE-PLAN §5）。
纯改名 + 等价函数替换（运算体逐字符不变）；定义删除 4 份副本。
每处替换带锚断言；覆盖：8 srgbToLinear 调用 / 4 份定义删 / 11 编码 / 5 解码 / 3 legacy。"""
import re, sys

ROOT = "renderer/shaders/"

def edit(path, subs, must_all=True):
    """subs = [(old, new, count_expect)]；全部锚命中才写盘。"""
    p = ROOT + path
    s = open(p, encoding="utf-8").read()
    for old, new, cnt in subs:
        found = s.count(old)
        assert found == cnt, f"{path}: 锚 [{old[:60]}...] 期望 {cnt} 实际 {found}"
        s = s.replace(old, new)
    open(p, "w", encoding="utf-8", newline="").write(s)
    print(f"  {path}: {len(subs)} subs ok")

INC = '#include "colorspace.slangh"  // M-CS1：色彩空间单源函数库'

# ---------- 1) pbr_shade.slangh：定义删 + 2 调用 + 1 编码 + 2 legacy ----------
DEF_RE = re.compile(
    r"float3 srgbToLinear\(float3 c\)\s*\{[^{}]*?select\(c <= 0\.04045f[^{}]*?\}\n?", re.S)

def drop_def(path):
    p = ROOT + path
    s = open(p, encoding="utf-8").read()
    s2, cnt = DEF_RE.subn("", s)
    assert cnt == 1, f"{path}: srgbToLinear 定义删除期望 1 实际 {cnt}"
    open(p, "w", encoding="utf-8", newline="").write(s2)
    print(f"  {path}: def dropped")

drop_def("pbr_shade.slangh")
edit("pbr_shade.slangh", [
    ("(g_mrF.z >= 0.5f ? baseTex.rgb : srgbToLinear(baseTex.rgb));  // z>=0.5 = 误用 UNORM 直读的对照路径",
     "(g_mrF.z >= 0.5f ? baseTex.rgb : csSrgbToLinear(baseTex.rgb));  // z>=0.5 = 误用 UNORM 直读的对照路径", 1),
    ("const float3 envRefr = srgbToLinear(", "const float3 envRefr = csSrgbToLinear(", 1),
    ("float3 encoded = pow(saturate(tc), 1.0f / 2.2f);",
     "float3 encoded = csGamma22Encode(tc);", 1),
    ("float3 albedo = base.rgb * 2.2f;",
     "float3 albedo = csLegacyBrighten22(base.rgb);", 2),
])
# include 插到文件头注释块后第一个 include/声明前（找首行 float3 triIdColor）
s = open(ROOT + "pbr_shade.slangh", encoding="utf-8").read()
s = s.replace("float3 triIdColor(uint id)",
              INC + "\n\nfloat3 triIdColor(uint id)", 1)
open(ROOT + "pbr_shade.slangh", "w", encoding="utf-8", newline="").write(s)
print("  pbr_shade include ok")

# ---------- 2) scene_shade.slangh：3 调用 + 2 编码 ----------
edit("scene_shade.slangh", [
    ("const float3 albedo = srgbToLinear(base.rgb) * input.tint;",
     "const float3 albedo = csSrgbToLinear(base.rgb) * input.tint;", 1),
    ("float3 albedo = srgbToLinear(base.rgb) * input.tint;   // 贴图 sRGB→线性（t0 保持 UNORM 直读）；tint 线性乘子",
     "float3 albedo = csSrgbToLinear(base.rgb) * input.tint;   // 贴图 sRGB→线性（t0 保持 UNORM 直读）；tint 线性乘子", 1),
    ("emissive *= srgbToLinear(g_emissiveTex.Sample(g_sampler, input.uv).rgb);",
     "emissive *= csSrgbToLinear(g_emissiveTex.Sample(g_sampler, input.uv).rgb);", 1),
    ("const float3 encoded = pow(saturate(lit), 1.0f / 2.2f);",
     "const float3 encoded = csGamma22Encode(lit);", 1),
    ("float3 encoded = pow(saturate(Lo), 1.0f / 2.2f);        // 交换链 UNORM 直写 → gamma 编码",
     "float3 encoded = csGamma22Encode(Lo);        // 交换链 UNORM 直写 → gamma 编码", 1),
])
s = open(ROOT + "scene_shade.slangh", encoding="utf-8").read()
first = s.index("\n")
s = s[:first+1] + INC + "\n" + s[first+1:]
open(ROOT + "scene_shade.slangh", "w", encoding="utf-8", newline="").write(s)
print("  scene_shade include ok")

# ---------- 3) direct_shade.slangh：定义删 + 1 调用 + 1 编码 ----------
edit("direct_shade.slangh", [
    ("float3 srgbToLinear(float3 c)\n{\n    return select(c <= 0.04045f, c / 12.92f, pow((c + 0.055f) / 1.055f, 2.4f));\n}\n\n",
     "", 1),
    ("(g_mrF.z >= 0.5f ? baseTex.rgb : srgbToLinear(baseTex.rgb));",
     "(g_mrF.z >= 0.5f ? baseTex.rgb : csSrgbToLinear(baseTex.rgb));", 1),
    ("float3 encoded = pow(saturate((diffuse + specular) * radiance + ambient), 1.0f / 2.2f);",
     "float3 encoded = csGamma22Encode((diffuse + specular) * radiance + ambient);", 1),
])
s = open(ROOT + "direct_shade.slangh", encoding="utf-8").read()
s = s.replace("// ============================================================================\n"
              "// direct_shade.slangh",
              "// ============================================================================\n"
              + INC + "\n"
              "// direct_shade.slangh", 1)
open(ROOT + "direct_shade.slangh", "w", encoding="utf-8", newline="").write(s)
print("  direct_shade include ok")

# ---------- 4) direct_ref.slangh：1 调用（srgbToLinear 由宿主 include 链？slangh 独立——自 include） ----------
edit("direct_ref.slangh", [
    ("(g_mrF.z >= 0.5f ? baseTex.rgb : srgbToLinear(baseTex.rgb));",
     "(g_mrF.z >= 0.5f ? baseTex.rgb : csSrgbToLinear(baseTex.rgb));", 1),
])
s = open(ROOT + "direct_ref.slangh", encoding="utf-8").read()
s = s.replace("// direct_ref.slangh", "// direct_ref.slangh", 1)
first = s.index("\n")
s = s[:first+1] + INC + "\n" + s[first+1:]
open(ROOT + "direct_ref.slangh", "w", encoding="utf-8", newline="").write(s)
print("  direct_ref include ok")

# ---------- 5) material.slang：定义删 + 1 调用 + 1 编码 + 1 legacy ----------
edit("material.slang", [
    ("float3 srgbToLinear(float3 c)\n{\n    return select(c <= 0.04045f, c / 12.92f, pow((c + 0.055f) / 1.055f, 2.4f));\n}\n\n",
     "", 1),
    ("(g_mrF.z >= 0.5f ? baseTex.rgb : srgbToLinear(baseTex.rgb));",
     "(g_mrF.z >= 0.5f ? baseTex.rgb : csSrgbToLinear(baseTex.rgb));", 1),
    ("float3 encoded = pow(saturate((diffuse + specular) * radiance + ambient), 1.0f / 2.2f);",
     "float3 encoded = csGamma22Encode((diffuse + specular) * radiance + ambient);", 1),
    ("float3 albedo = base.rgb * 2.2f;",
     "float3 albedo = csLegacyBrighten22(base.rgb);", 1),
])

# ---------- 6) direct.slang：3 解码（clearLinearRef）----------
edit("direct.slang", [
    ("const float3 clearLinearRef = pow(g_clearColor.rgb, 2.2f);",
     "const float3 clearLinearRef = csGamma22Decode(g_clearColor.rgb);", 3),
])
s = open(ROOT + "direct.slang", encoding="utf-8").read()
s = s.replace('#include "colorspace.slangh"', '#include "colorspace.slangh"')  # already there? guard below
if INC not in s:
    s = s.replace('#include "vsm_common.slangh"   // M15.0/M15.1：vsmSampleShadow4（--vsm 分支用）',
                  '#include "vsm_common.slangh"   // M15.0/M15.1：vsmSampleShadow4（--vsm 分支用）\n' + INC, 1)
    open(ROOT + "direct.slang", "w", encoding="utf-8", newline="").write(s)
print("  direct.slang ok")

# ---------- 7) env / rt / probe_viz / probe_atlas_dump / world_cache / ssr_march ----------
edit("env.slang", [
    ("return float4(pow(saturate(c), 1.0f / 2.2f), 1.0f);",
     "return float4(csGamma22Encode(c), 1.0f);", 1),
])
edit("rt.slang", [
    ("outColor = float4(pow(saturate(sum * inv), 1.0f / 2.2f), 1.0f);",
     "outColor = float4(csGamma22Encode(sum * inv), 1.0f);", 1),
])
edit("world_cache.slang", [
    ("g_hdrOut[pix] = float4(pow(rgbLin, 1.0f / 2.2f), 1.0f);",
     "g_hdrOut[pix] = float4(csGamma22Encode(rgbLin), 1.0f);", 1),
])
edit("ssr_march.slangh", [
    ("const float3 enc = pow(saturate(sky), 1.0f / 2.2f);",
     "const float3 enc = csGamma22Encode(sky);", 1),
])

# env/rt/world_cache/ssr_march include
for f, anchor in [
    ("env.slang", None), ("rt.slang", None),
    ("world_cache.slang", None),
]:
    s = open(ROOT + f, encoding="utf-8").read()
    if INC in s:
        continue
    lines = s.splitlines(keepends=True)
    out, done = [], False
    for ln in lines:
        out.append(ln)
        if not done and ln.startswith("#include"):
            done = True
            out.append(INC + "\n")
    open(ROOT + f, "w", encoding="utf-8", newline="").write("".join(out))
    print(f"  {f} include ok")

s = open(ROOT + "ssr_march.slangh", encoding="utf-8").read()
if INC not in s:
    first = s.index("\n")
    s = s[:first+1] + INC + "\n" + s[first+1:]
    open(ROOT + "ssr_march.slangh", "w", encoding="utf-8", newline="").write(s)
print("  ssr_march include ok")

# ---------- 8) restir / probe_gather：1 decode + 1 encode each ----------
edit("restir.slang", [
    ("const float3 lin    = pow(saturate(enc.rgb), 2.2f);",
     "const float3 lin    = csGamma22Decode(saturate(enc.rgb));", 1),
    ("const float3 outEnc = pow(saturate(outLin), 1.0f / 2.2f);",
     "const float3 outEnc = csGamma22Encode(outLin);", 1),
])
edit("probe_gather.slang", [
    ("const float3 lin    = pow(saturate(enc.rgb), 2.2f);",
     "const float3 lin    = csGamma22Decode(saturate(enc.rgb));", 1),
    ("const float3 outEnc = pow(saturate(outLin), 1.0f / 2.2f);",
     "const float3 outEnc = csGamma22Encode(outLin);", 1),
])
for f in ("restir.slang", "probe_gather.slang"):
    s = open(ROOT + f, encoding="utf-8").read()
    if INC in s:
        continue
    lines = s.splitlines(keepends=True)
    out, done = [], False
    for ln in lines:
        out.append(ln)
        if not done and ln.startswith("#include"):
            done = True
            out.append(INC + "\n")
    open(ROOT + f, "w", encoding="utf-8", newline="").write("".join(out))
    print(f"  {f} include ok")

# ---------- 9) probe_viz / probe_atlas_dump：豁免标记（max 无上界 / tonemap 特式）----------
edit("probe_viz.slang", [
    ("c = pow(max(input.irradiance, float3(0.0f, 0.0f, 0.0f)), 1.0f / 2.2f);",
     "c = pow(max(input.irradiance, float3(0.0f, 0.0f, 0.0f)), 1.0f / 2.2f);  // cs-exempt（pow(max) 无上界 clamp，与 saturate 语义不同）", 1),
])
edit("probe_atlas_dump.slang", [
    ("const float3 enc = pow(saturate(lin / (1.0f + lin)), 1.0f / 2.2f);",
     "const float3 enc = pow(saturate(lin / (1.0f + lin)), 1.0f / 2.2f);  // cs-exempt（Reinhard 后特式，M-CS3 域）", 1),
])

print("ALL FOLD OK")
