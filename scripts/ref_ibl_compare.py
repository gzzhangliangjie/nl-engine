# -*- coding: utf-8 -*-
"""ref_ibl_compare.py — M-IBL0/EXT0 官方公式数值对拍（不看截图的硬对比）。

链路：
  1. 解析 glb 材质因子 + POSITION 包围盒 → 资产球（center/radius）。
  2. 相机几何复刻（yaw12/pitch9.2/dist=max(4.2, r*2.4)/fovY45°，OrbitCamera 口径）。
  3. 环境数据 = GPU 已验证产物：pf-mip0.bin（2048x1024 RGBA16F prefilter mip0，
     Python 连降 5 级 box-filter 造 mip 链）+ lut-dump.bin（512x512 RG32F split-sum LUT，
     已与 16 样本模拟逐位一致）。
  4. 每球面像素：官方 glTF-Sample-Renderer 公式（--sun 0 纯 IBL 口径）
       f_diffuse = irr(n) * baseColor
       fres = Fdez-Aguera（FssEss + Ems*FssEss*Favg/(1-Favg*Ems)）
       color = lerp(lerp(fDiffuse, pre(r), fresD), fresM*pre(r), metallic)
             → lerp(color, preC(r), ccFresnel(NdotV))   # ccFactor=1, ccR=0→mip0
       toneMap = Khronos PBR Neutral → linear→sRGB(pow 1/2.2)
  5. GPU 实际 = 探针 PNG（shader 已 pow(1/2.2)，8bit 量化），读回 (v/255)^2.2。
  6. 输出：全局误差统计 + 分瓣残差表（diffuse/metal-spec/cc 瓣各自贡献）。
"""
import json
import math
import struct
import sys

import numpy as np
from PIL import Image

GLB = r"E:\UE_STUDY_2026\nl-engine\assets\models\ClearCoatCarPaint.glb"
PF0 = r"E:\UE_STUDY_2026\nl-engine\build\DX12\pf-mip0.bin"
LUT = r"E:\UE_STUDY_2026\nl-engine\build\DX12\lut-dump.bin"
PNG = sys.argv[1] if len(sys.argv) > 1 else \
    r"E:\UE_STUDY_2026\nl-engine\build\probe-official-nosun-dx.png"

W_IMG, H_IMG = 640, 360

# ---- 1. glb 解析 ----
def parse_glb():
    d = open(GLB, 'rb').read()
    ln, _ = struct.unpack_from('<II', d, 12)
    j = json.loads(d[20:20 + ln])
    m = j['materials'][0]
    pbr = m['pbrMetallicRoughness']
    base = pbr.get('baseColorFactor', [1, 1, 1, 1])
    metal = pbr.get('metallicFactor', 1.0)
    rough = pbr.get('roughnessFactor', 1.0)
    ext = m.get('extensions', {}).get('KHR_materials_clearcoat', {})
    cc = ext.get('clearcoatFactor', 0.0)
    ccr = ext.get('clearcoatRoughnessFactor', 0.0)
    # POSITION 包围盒 + 节点变换（glTF node translation 必须算进世界空间）
    prim = j['meshes'][0]['primitives'][0]
    acc = j['accessors'][prim['attributes']['POSITION']]
    mn, mx = acc['min'], acc['max']
    c = [(a + b) * 0.5 for a, b in zip(mn, mx)]
    node_t = j['nodes'][j['scenes'][0]['nodes'][0]].get('translation', [0, 0, 0])
    c = [a + b for a, b in zip(c, node_t)]
    # 真实球半径 = 半包围盒最大半轴（球体 bbox 是立方体，0.5*max(dx,dy,dz)）；
    # scene.cpp assetSphere 的 0.5*diag 是取景包围球口径，不能当着色球半径。
    r = 0.5 * max(b - a for a, b in zip(mn, mx))
    return dict(base=base[:3], metal=metal, rough=rough, cc=cc, ccr=ccr,
                center=c, radius=r)

# ---- 2. 相机 ----
class Cam:
    def __init__(s, sph_c, sph_r):
        yaw = math.radians(12.0)
        pitch = math.radians(9.2)
        dist = max(4.2, sph_r * 2.4)
        cp = math.cos(pitch)
        s.eye = np.array([sph_c[0] + dist * cp * math.sin(yaw),
                          dist * math.sin(pitch),
                          sph_c[2] + dist * cp * math.cos(yaw)])
        center = np.array([sph_c[0], 0.0, sph_c[2]])
        fwd = center - s.eye; fwd /= np.linalg.norm(fwd)
        up0 = np.array([0.0, 1.0, 0.0])
        right = np.cross(fwd, up0); right /= np.linalg.norm(right)
        up = np.cross(right, fwd)
        s.fwd, s.right, s.up = fwd, right, up
        s.tanH = math.tan(math.radians(45.0) * 0.5) * (W_IMG / H_IMG)
        s.tanV = math.tan(math.radians(45.0) * 0.5)

    def ray(s, px, py):
        ndc_x = 2.0 * (px + 0.5) / W_IMG - 1.0
        ndc_y = 1.0 - 2.0 * (py + 0.5) / H_IMG
        d = s.fwd + s.right * ndc_x * s.tanH + s.up * ndc_y * s.tanV
        return d / np.linalg.norm(d)

# ---- 3. 环境数据 ----
def h2f_arr(raw):
    raw = raw.view(np.uint16).astype(np.uint32)
    e = (raw >> 10) & 31
    m = raw & 1023
    sign = np.where(raw >> 15 == 1, -1.0, 1.0)
    val = np.where(e == 0, m * 2.0 ** -24,
                   np.where(e == 31, np.nan, (1.0 + m / 1024.0) * 2.0 ** (e.astype(np.int32) - 15)))
    return (val * sign).astype(np.float32)

def load_env():
    """GPU 真实 prefilter 全 6 级 mip（dump-env 落盘），非 box-filter 近似。"""
    import os
    mips = []
    for m in range(6):
        p = PF0.replace('pf-mip0.bin', 'pf-mip%d.bin' % m)
        if not os.path.exists(p):
            break
        raw = np.fromfile(p, dtype=np.uint16)
        h = 1024 >> m
        w = 2048 >> m
        px = h2f_arr(raw).reshape(h, w, 4)[:, :, :3]
        px = np.nan_to_num(px, nan=0.0, posinf=4.0, neginf=0.0)
        mips.append(px)
    return mips

def load_lut():
    d = np.fromfile(LUT, dtype=np.float32).reshape(512, 512, 2)
    return d  # [y=rough, x=ndv]

def sample_equirect(mips, d, lod):
    x, y, z = d
    u = math.atan2(x, z) / (2 * math.pi) + 0.5
    v = 0.5 - math.asin(max(-1.0, min(1.0, y))) / math.pi
    l0 = int(math.floor(lod)); lf = lod - l0
    def bilinear(mip):
        h, w = mip.shape[:2]
        fx, fy = u * w - 0.5, v * h - 0.5
        x0, y0 = int(math.floor(fx)) % w, int(math.floor(fy)) % h
        x1, y1 = (x0 + 1) % w, (y0 + 1) % h
        tx, ty = fx - math.floor(fx), fy - math.floor(fy)
        c00 = mip[y0, x0]; c01 = mip[y0, x1]; c10 = mip[y1, x0]; c11 = mip[y1, x1]
        return (c00 * (1 - tx) * (1 - ty) + c01 * tx * (1 - ty)
                + c10 * (1 - tx) * ty + c11 * tx * ty)
    a = bilinear(mips[min(l0, 5)])
    b = bilinear(mips[min(l0 + 1, 5)])
    return a * (1 - lf) + b * lf

def sample_lut(lut, ndv, rough):
    x = min(max(ndv, 0.0), 1.0) * 511
    y = min(max(rough, 0.0), 1.0) * 511
    x0, y0 = int(x), int(y)
    x1, y1 = min(x0 + 1, 511), min(y0 + 1, 511)
    tx, ty = x - x0, y - y0
    c = lut[y0, x0] * (1 - tx) * (1 - ty) + lut[y0, x1] * tx * (1 - ty) \
      + lut[y1, x0] * (1 - tx) * ty + lut[y1, x1] * tx * ty
    return c

# ---- 4. 官方公式 ----
def pbr_neutral(c):
    start = 0.8 - 0.04
    desat = 0.15
    x = min(c[0], c[1], c[2])
    offset = x - 6.25 * x * x if x < 0.08 else 0.04
    out = np.array([min(1.0, ci + offset * (1.0 - ci)) for ci in c])
    mid = 0.5 * (1.0 + start)
    for i in range(3):
        if mid < out[i]:
            out[i] = mid - (out[i] - mid) * start / (1.0 - start) if out[i] > 1.0 else out[i]
        elif out[i] > start:
            out[i] = start + (out[i] - start) / (1.0 + (out[i] - start) / (mid - start))
    return np.clip(out, 0.0, 1.0)

def shade(N, V, mat, mips, lut, terms=False):
    ndv = max(float(np.dot(N, V)), 1e-4)
    rough = mat['rough']
    r = 2.0 * float(np.dot(N, V)) * N - V
    pre = sample_equirect(mips, r, rough * 5.0)
    ab = sample_lut(lut, ndv, rough)
    Ems = 1.0 - (ab[0] + ab[1])
    nv5 = (1.0 - ndv) ** 5
    base = np.array(mat['base'])
    FavgM = base + (1.0 - base) / 21.0
    FssEssM = (base + (max(1.0 - rough, float(base.max())) - base) * nv5) * ab[0] + ab[1]
    fresM = FssEssM + Ems * FssEssM * FavgM / (1.0 - FavgM * Ems)
    FavgD = np.full(3, 0.04 + 0.96 / 21.0)
    FssEssD = (0.04 + (max(1.0 - rough, 0.04) - 0.04) * nv5) * ab[0] + ab[1]
    fresD = FssEssD + Ems * FssEssD * FavgD / (1.0 - FavgD * Ems)
    irr = sample_equirect(mips, N, 5.0)
    fDiffuse = irr * base
    fMetal = fresM * pre
    color = (1 - mat['metal']) * ((1 - fresD) * fDiffuse + fresD * pre) \
        if False else None
    # 官方: lerp(lerp(fDiffuse, pre, fresD), fMetal, metallic)
    dielectric = fDiffuse * (1 - fresD) + pre * fresD
    color = dielectric * (1 - mat['metal']) + fMetal * mat['metal']
    # clearcoat 整层替换（ccR=0 → lod 0 锐利）
    ccw = 0.0
    if mat['cc'] > 0:
        ccr = mat['ccr']
        preC = sample_equirect(mips, r, ccr * 5.0)
        ccw = mat['cc'] * (0.04 + 0.96 * nv5)
        color = color * (1 - ccw) + preC * ccw
    if terms:
        return color, dict(diff=fDiffuse, diel_spec=pre * fresD, metal=fMetal, cc=preC if mat['cc'] else None, ccw=ccw)
    return color

# ---- 5. 主流程 ----
def main():
    mat = parse_glb()
    print('glb 材质: base=%s metal=%.2f rough=%.2f cc=%.2f ccR=%.2f' %
          (['%.3f' % c for c in mat['base']], mat['metal'], mat['rough'], mat['cc'], mat['ccr']))
    print('资产球: center=(%.3f, %.3f, %.3f) r=%.3f' % (*mat['center'], mat['radius']))
    cam = Cam(mat['center'], mat['radius'])
    print('相机 eye=(%.3f, %.3f, %.3f) dist=%.3f' % (*cam.eye, np.linalg.norm(cam.eye - np.array([mat['center'][0], 0, mat['center'][2]]))))

    mips = load_env()
    lut = load_lut()
    img = np.asarray(Image.open(PNG).convert('RGB'), dtype=np.float32) / 255.0
    lin = img ** 2.2  # shader 输出已 pow(1/2.2)

    c = mat['center']
    R = mat['radius']
    eye = cam.eye

    # 逐像素光线求交
    ys, xs = np.mgrid[0:H_IMG, 0:W_IMG]
    dirs = np.stack([(xs.flatten() + 0.5), (ys.flatten() + 0.5)], axis=1)
    hitrec = []
    oc = eye - np.array(c)
    # 批量：逐 5000 像素处理
    err_all = []
    rows = []
    n_pix = 0
    for i in range(0, dirs.shape[0], 1):
        pass
    # 向量化求交
    dx = np.stack([(dirs[:, 0] + 0.5), ] , axis=1)
    px = dirs[:, 0]; py = dirs[:, 1]
    ndc_x = 2.0 * px / W_IMG - 1.0
    ndc_y = 1.0 - 2.0 * py / H_IMG
    d = (cam.fwd[None, :] + cam.right[None, :] * (ndc_x * cam.tanH)[:, None]
         + cam.up[None, :] * (ndc_y * cam.tanV)[:, None])
    d /= np.linalg.norm(d, axis=1)[:, None]
    b = np.sum(oc[None, :] * d, axis=1)
    disc = b * b - (np.sum(oc * oc) - R * R)
    mask = disc > 0
    t = -(b + np.sqrt(np.maximum(disc, 0)))   # 近交点（-b-sqrt；+sqrt 是背面）
    hit = mask & (t > 0)
    print('silhouette 命中像素: %d / %d' % (hit.sum(), d.shape[0]))
    P = eye[None, :] + d * t[:, None]
    Nrm = (P - np.array(c)[None, :]) / R
    Vdir = (eye[None, :] - P)
    Vdir /= np.linalg.norm(Vdir, axis=1)[:, None]

    idxs = np.where(hit)[0]
    step = max(1, len(idxs) // 3000)
    errs = []
    rows = []
    for k in idxs[::step]:
        N = Nrm[k]; V = Vdir[k]
        col, tr = shade(N, V, mat, mips, lut, terms=True)
        px, py = dirs[k, 0], dirs[k, 1]
        actual = lin[int(py) - 1 if False else int(py), int(px)] if False else lin[int(py), int(px)]
        e = col - actual
        errs.append(np.abs(e).mean())
        rows.append((px, py, col, actual, tr))
    errs = np.array(errs)
    fin = np.isfinite(errs)
    print('采样 %d 点 | 非有限 %d | 平均绝对误差 %.4f | 中位 %.4f | P90 %.4f' %
          (len(errs), (~fin).sum(), errs[fin].mean(), np.median(errs[fin]),
           np.percentile(errs[fin], 90)))
    # 锚点判别表：球心/四方向/上中下（NdotV 已知 → 各瓣贡献可解释）
    anchors = [(320, 125, '球心 NdotV≈1'), (320, 82, '正上'), (320, 168, '正下'),
               (272, 125, '正左'), (368, 125, '正右')]
    print('\n锚点对拍（期望 vs 实际，linear）：')
    for ax, ay, tag in anchors:
        d2 = cam.ray(ax, ay)
        oc2 = eye - np.array(c)
        b2 = np.dot(oc2, d2)
        disc2 = b2 * b2 - np.dot(oc2, oc2) + R * R
        if disc2 <= 0:
            print('  %-14s (%d,%d): 未命中球' % (tag, ax, ay))
            continue
        t2 = -(b2 + math.sqrt(disc2))   # 近交点
        P2 = eye + d2 * t2
        N2 = (P2 - np.array(c)) / R
        V2 = (eye - P2) / np.linalg.norm(eye - P2)
        col2, tr2 = shade(N2, V2, mat, mips, lut, terms=True)
        act2 = lin[ay, ax]
        print('  %-14s (%d,%d): 期望 (%.3f,%.3f,%.3f) 实际 (%.3f,%.3f,%.3f) | ndv=%.2f | diff %.3f specD %.3f metal %.3f cc %.3f(w%.2f)' %
              (tag, ax, ay, col2[0], col2[1], col2[2], act2[0], act2[1], act2[2],
               float(np.dot(N2, V2)), float(np.mean(tr2['diff'])),
               float(np.mean(tr2['diel_spec'])), float(np.mean(tr2['metal'])),
               float(np.mean(tr2['cc'])) if tr2['cc'] is not None else -1, tr2['ccw']))
    # 分瓣残差：把各项单独置零看误差变化
    print('\n样本点明细（前 12 个）：')
    print('  px,py | 期望 RGB | 实际 RGB | diff | diel_spec | metal | cc(权重)')
    for px, py, col, actual, tr in rows[:12]:
        print('  (%3d,%3d) | (%.3f,%.3f,%.3f) | (%.3f,%.3f,%.3f) | %.3f | %.3f | %.3f | %.3f(w=%.2f)' %
              (px, py, col[0], col[1], col[2], actual[0], actual[1], actual[2],
               float(np.mean(tr['diff'])), float(np.mean(tr['diel_spec'])),
               float(np.mean(tr['metal'])), float(np.mean(tr['cc'])) if tr['cc'] is not None else -1, tr['ccw']))
    # 分项贡献统计（期望端）
    dif = np.array([np.mean(r[4]['diff']) for r in rows])
    dsp = np.array([np.mean(r[4]['diel_spec']) for r in rows])
    mtl = np.array([np.mean(r[4]['metal']) for r in rows])
    ccb = np.array([np.mean(r[4]['cc']) * r[4]['ccw'] for r in rows if r[4]['cc'] is not None])
    act = np.array([np.mean(r[3]) for r in rows])
    exp = np.array([np.mean(r[2]) for r in rows])
    print('\n通道亮度均值: 期望 %.4f vs 实际 %.4f (比率 %.2f)' % (exp.mean(), act.mean(), exp.mean() / max(act.mean(), 1e-6)))
    print('分瓣贡献均值: diffuse %.4f | dielectric spec %.4f | metal %.4f | clearcoat %.4f' %
          (dif.mean(), dsp.mean(), mtl.mean(), ccb.mean() if len(ccb) else -1))

if __name__ == '__main__':
    main()
