#!/usr/bin/env python3
"""ltc_gen.py -- 从 selfshadow/ltc_code 官方 fit 结果生成 Slang LUT 头。

输入: thirdparty/ltc-format/ltc.inc (官方 fitLTC.cpp 产出的 tabM/tabMagnitude，
      溯源与许可见 thirdparty/ltc-format/VENDOR.md)
输出: renderer/shaders/ltc_lut.slangh (打包成 float4 行数组，行2.y 放 magnitude)

条目顺序: ltc.inc tabM[a + t*size] -- a=alpha 维最快，t=theta 维其次。
参数化(官方): t = sqrt(1-cosTheta), a = sqrt(alpha)，查表 floor 到 texel。
shader 侧双线性: u = a_f = sqrt(alpha)*(size-1), v = t_f = sqrt(1-cosTheta)*(size-1)。

许可: ltc_code BSD 式（须引用论文），见 thirdparty/ltc-format/VENDOR.md。
"""
import os, sys, re

_REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SRC = sys.argv[1] if len(sys.argv) > 1 else os.path.join(_REPO, 'thirdparty/ltc-format/ltc.inc')
OUT = sys.argv[2] if len(sys.argv) > 2 else os.path.join(_REPO, 'renderer/shaders/ltc_lut.slangh')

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

# 每条目 3 个 float4:
#   row0 = (m0, m1, m2, m3)  row1 = (m4, m5, m6, m7)
#   row2 = (m8, magnitude, 0, 0)
# m[0..8] 语义 = glm::mat3(m[0..8]) 的列主序 9 元（fitLTC.cpp 的 mat33 转换器）。
lines = []
lines.append('// ltc_lut.slangh -- M-LTC0 自动生成，勿手改。来源 tools/ltc_gen.py')
lines.append('// (解析 thirdparty/ltc-format 官方 ltc.inc)。许可与溯源见')
lines.append('// thirdparty/ltc-format/VENDOR.md（Heitz 2016 "Linearly Transformed')
lines.append('// Cosines"，selfshadow/ltc_code BSD 式 + 论文引用条款）。')
lines.append('#ifndef NL_LTC_LUT_SLANGH')
lines.append('#define NL_LTC_LUT_SLANGH')
lines.append('')
lines.append('static const uint kLtcSize = 64u;   // 64x64 (theta, alpha)')
lines.append('')
lines.append('// 每表项 3 个 float4：row0=(m0,m1,m2,m3) row1=(m4,m5,m6,m7)')
lines.append('// row2=(m8, magnitude, 0, 0)。m[0..8] = glm::mat3 列主序 9 元（官方')
lines.append('// fitLTC.cpp 的 mat33 -> glm::mat3 转换口径）；Slang 侧重建矩阵时')
lines.append('// float3x3 三参构造是行主序，必须 transpose（采样函数内已处理）。')
lines.append('static const float4 kLtcRows[64u*64u*3u] = {')
for i in range(4096):
    m = tabM[i]
    amp = tabAmp[i][0]
    r0 = (m[0], m[1], m[2], m[3])
    r1 = (m[4], m[5], m[6], m[7])
    r2 = (m[8], amp, 0.0, 0.0)
    def f4(r):
        return 'float4(' + ', '.join(f'{v:.6g}' for v in r) + ')'
    lines.append(f'{f4(r0)}, {f4(r1)}, {f4(r2)},')
lines.append('};')
lines.append('')
lines.append('#endif // NL_LTC_LUT_SLANGH')

open(OUT, 'w', encoding='utf-8', newline='\n').write('\n'.join(lines) + '\n')
print('written', OUT, len(lines), 'lines')
