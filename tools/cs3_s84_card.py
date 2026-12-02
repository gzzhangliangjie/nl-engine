#!/usr/bin/env python3
"""M-CS3：登记 s8.4 版本卡（kStage bump 联动）+ renderer.cpp kStage bump 说明。"""
import json

p = 'modules/test-framework/cases.json'
d = json.load(open(p, encoding='utf-8'))
assert not any(v['id'] == 's8.4' for v in d['versions'])
v = next(v for v in d['versions'] if v['id'] == 'cs-calib')
k3 = next(c for c in v['cases'] if c['id'] == 'k3-white-const-env')

k3_s84 = dict(k3)
k3_s84['id'] = 'k3-s84'
k3_s84['name'] = 'K3 白体线性直写（S8.4 标志用例）'

s84 = {
    'id': 's8.4', 'tag': 'cs3', 'label': 'S8.4',
    'name': 'scene color 线性化（M-CS3）',
    'date': '2026-12-02',
    'summary': ('M-CS3：hdrSceneColor_ 全链线性化——producer 写线性、中间 pass 零转换、'
                '出口（psTonemap/psRtPresent）编码一次。标志用例 = K3 白体常数 env：'
                'const25.hdr（0.25 灰 RGBE）× 白体立方体，线性域漫反射直写，'
                'psRtPresent 出口编码后像素 136±2（三档判据：漏转≈64/多转≈184）。'
                '基线为 CS3 后状态（bytes 含线性化像素语义）。'),
    'exe': {'dx12': 'build/DX12/viewer.exe', 'vulkan': 'build/VULKAN/viewer.exe'},
    'cases': [k3_s84],
}
d['versions'].append(s84)
json.dump(d, open(p, 'w', encoding='utf-8'), ensure_ascii=False, indent=1)
print('s8.4 card added, versions', len(d['versions']))
