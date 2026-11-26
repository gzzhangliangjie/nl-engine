#!/usr/bin/env python3
"""ltc_gen.py -- 从 selfshadow/ltc_code 官方 fit 结果生成 C++ LUT 数据头。

输入: thirdparty/ltc-format/ltc.inc (官方 fitLTC.cpp 产出的 tabM/tabMagnitude，
      溯源与许可见 thirdparty/ltc-format/VENDOR.md)
输出: renderer/src/ltc_lut_data.hpp -- CPU 侧 float 数组，scene.cpp 一次性上传
      StructuredBuffer<float4>（t10），shader 经 SRV 读（192KB 超 DXBC 常量
      上限，不走 shader static const；g_lights 同款 SRV 先例）。

条目顺序: ltc.inc tabM[a + t*size] -- a=alpha 维最快，t=theta 维其次。
参数化(官方): t = sqrt(1-cosTheta), a = sqrt(alpha)，shader 侧最近邻取整。
tabM 语义 = M^-1（Heitz demo 口径：直接乘多边形顶点）。

许可: ltc_code BSD 式（须引用论文），见 thirdparty/ltc-format/VENDOR.md。
"""
import os, sys, re

_REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SRC = sys.argv[1] if len(sys.argv) > 1 else os.path.join(_REPO, 'thirdparty/ltc-format/ltc.inc')
OUT = sys.argv[2] if len(sys.argv) > 2 else os.path.join(_REPO, 'renderer/src/ltc_lut_data.hpp')

text = open(SRC, encoding='utf-8').read()

def grab(name):
    m = re.search(r'static const .* ' + name + r'\[size\*size\] = \{(.*?)\};', text, re.S)
    if not m:
        raise SystemExit('cannot find ' + name)
    body = m.group(1)
    if name == 'tabM':
        rows = []
        for ent in re.findall(r'\{([^}]*)\}', body):
            vals = [float(v) for v in ent.split(',')]
            rows.append(vals)
        return rows
    # tabMagnitude 是标量流（无内层花括号，带 f 后缀）
    return [[float(v.rstrip('fF'))] for v in re.findall(r'[-0-9.eE]+f?', body)]

tabM = grab('tabM')
tabAmp = grab('tabMagnitude')
assert len(tabM) == 4096 and len(tabAmp) == 4096, (len(tabM), len(tabAmp))

# 每表项 3 个 float4（12 floats）:
#   row0 = (m0, m1, m2, m3)  row1 = (m4, m5, m6, m7)  row2 = (m8, magnitude, 0, 0)
# m[0..8] 语义 = glm::mat3 列主序 9 元（官方 fitLTC.cpp 的 mat33 转换器）；
# shader 侧重建矩阵时 float3x3 三参构造是行主序（scene 侧 SRV 透传，见
# model.slang 的 psScene LTC 段注释）。
lines = []
lines.append('// ltc_lut_data.hpp -- M-LTC0 自动生成，勿手改。来源 tools/ltc_gen.py')
lines.append('// (解析 thirdparty/ltc-format 官方 ltc.inc)。许可与溯源见')
lines.append('// thirdparty/ltc-format/VENDOR.md（Heitz 2016 "Linearly Transformed')
lines.append('// Cosines"，selfshadow/ltc_code BSD 式 + 论文引用条款）。')
lines.append('#ifndef NL_LTC_LUT_DATA_HPP')
lines.append('#define NL_LTC_LUT_DATA_HPP')
lines.append('')
lines.append('#include <cstdint>')
lines.append('')
lines.append('namespace nl::renderer {')
lines.append('')
lines.append('inline constexpr std::uint32_t kLtcSize = 64;   // 64x64 (theta, alpha)')
lines.append('')
lines.append('// 每表项 3 个 float4：row0=(m0,m1,m2,m3) row1=(m4,m5,m6,m7)')
lines.append('// row2=(m8, magnitude, 0, 0)。m[0..8] = glm::mat3 列主序 9 元（官方')
lines.append('// fitLTC.cpp 的 mat33 -> glm::mat3 转换口径）；表项索引 = ia + it*64')
lines.append('// （a=alpha 维最快，ltc.inc 原序）。tabM 语义 = M^-1（Heitz demo 口径：')
lines.append('// 直接乘多边形顶点，不做二次求逆）。')
lines.append('inline constexpr float kLtcLutRows[4096 * 3 * 4] = {')

def flit(v):
    s = f'{v:.6g}'
    # C++ 字面量必须有 . 或 e（「0f」非法，须写 0.0f；2e-05f 合法）
    if '.' not in s and 'e' not in s and 'E' not in s:
        s += '.0'
    return s + 'f'

for i in range(4096):
    m = tabM[i]
    amp = tabAmp[i][0]
    r0 = (m[0], m[1], m[2], m[3])
    r1 = (m[4], m[5], m[6], m[7])
    r2 = (m[8], amp, 0.0, 0.0)
    vals = ', '.join(flit(v) for v in (r0 + r1 + r2))
    lines.append(f'    {vals},')
lines.append('};')
lines.append('')
lines.append('}  // namespace nl::renderer')
lines.append('')
lines.append('#endif // NL_LTC_LUT_DATA_HPP')
lines.append('')

open(OUT, 'w', encoding='utf-8', newline='\n').write('\n'.join(lines))
print('written', OUT, len(lines), 'lines')
