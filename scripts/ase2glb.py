#!/usr/bin/env python3
"""ase2glb.py — FOOT G0：3ds Max ASE -> self-contained GLB（两段编排）。

第 1 段：ASE -> OBJ/MTL（内嵌，移植自 Godot 原型 ase2obj.py，四坑已修：
  ① 顶点已是世界坐标——不乘 NODE_TM（上游引擎 aseloader.cpp:108 同款只查不乘）
  ② *MESH_VERTEX 行首是顶点编号，解析时跳过
  ③ ASE 面绕序 CW -> 翻成 CCW
  ④ 材质按节点名前缀绑定（--assign pelvis=kit 等），不依赖 ASE MATERIAL_LIST）
  注意：此段不做 UV V 翻转——obj2glb 段统一翻（--no-flip-v 才保留）。

第 2 段：复用引擎 scripts/obj2glb.py 把 OBJ/MTL 打成自包含 GLB
  （map_Kd 按 basename 从 --maps 目录解析；每 usemtl 一个 primitive，上限 4 组）。

Usage:
  python ase2glb.py <in.ase> <out.glb> --maps <textures_dir>
      [--assign nodeprefix=material ...] [--only nodeprefix]

Example（GPF 球员 8 部件）:
  python ase2glb.py pelvis.ase part_pelvis.glb --maps ../textures \
      --assign pelvis=kit --assign trunk=kit --assign head=skin
"""
import argparse
import os
import re
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))


def tokenize_ase(text):
    tok_re = re.compile(r'\*([A-Za-z_0-9]+)|\{|\}|"[^"]*"|[^\s{}"]+')
    for raw in text.splitlines():
        line = raw.strip()
        if not line or line.startswith('//'):
            continue
        for m in tok_re.finditer(line):
            tok = m.group(0)
            if tok == '{':
                yield ('open', None)
            elif tok == '}':
                yield ('close', None)
            elif tok.startswith('*'):
                yield ('key', tok[1:])
            elif tok.startswith('"'):
                yield ('val', tok[1:-1])
            else:
                yield ('val', tok)


def parse_ase(text):
    tokens = list(tokenize_ase(text))
    root = {'key': 'ROOT', 'values': [], 'children': []}
    stack = [root]
    i, n = 0, len(tokens)
    while i < n:
        kind, val = tokens[i]
        if kind == 'key':
            node = {'key': val, 'values': [], 'children': []}
            j = i + 1
            while j < n and tokens[j][0] == 'val':
                node['values'].append(tokens[j][1])
                j += 1
            stack[-1]['children'].append(node)
            if j < n and tokens[j][0] == 'open':
                stack.append(node)
                i = j
        elif kind == 'close':
            if len(stack) > 1:
                stack.pop()
        i += 1
    return root


def find_all(node, key):
    return [c for c in node['children'] if c['key'] == key]


def find_one(node, key):
    for c in node['children']:
        if c['key'] == key:
            return c
    return None


def parse_faces_raw(text):
    faces = []
    for fm in re.finditer(
            r'\*MESH_FACE\s+(\d+):\s+A:\s+(\d+)\s+B:\s+(\d+)\s+C:\s+(\d+)(.*?)(?=\*MESH_FACE|\*MESH_NUMTVERTEX|\Z)',
            text, re.S):
        a, b, c = int(fm.group(2)), int(fm.group(3)), int(fm.group(4))
        mm = re.search(r'(?:\*MESH_MTLINDEX|\*MESH_MTLID)\s+(\d+)', fm.group(5))
        faces.append((a, b, c, int(mm.group(1)) if mm else 0))
    return faces


def parse_tfaces_raw(text):
    return [(int(m.group(2)), int(m.group(3)), int(m.group(4)))
            for m in re.finditer(r'\*MESH_TFACE\s+(\d+)\s+(\d+)\s+(\d+)\s+(\d+)', text)]


def convert_ase_to_obj(input_path, output_path, assign_map, tex_map, only_prefix=None):
    """ASE -> OBJ（世界坐标、CCW、不翻 V——V 翻转交给 obj2glb）。返回 (材料名表, 摘要)。"""
    with open(input_path, 'r', errors='replace') as f:
        text = f.read()
    root = parse_ase(text)

    geoms = []
    for gn in find_all(root, 'GEOMOBJECT'):
        nm = find_one(gn, 'NODE_NAME')
        name = nm['values'][0] if nm and nm['values'] else 'geom'
        geoms.append({'name': re.sub(r'[^A-Za-z0-9_]', '_', name),
                      'verts': [], 'tverts': [], 'faces': [], 'tfaces': []})

    sections = re.split(r'\*GEOMOBJECT', text)[1:]
    if len(sections) != len(geoms):
        print(f'WARN: {len(sections)} GEOMOBJECT sections vs {len(geoms)} nodes; using min')
    for g, sec in zip(geoms, sections):
        g['faces'] = parse_faces_raw(sec)
        g['tfaces'] = parse_tfaces_raw(sec)
        for mv in re.finditer(r'\*MESH_VERTEX\s+(-?\d+)\s+(-?[\d.eE+]+)\s+(-?[\d.eE+]+)\s+(-?[\d.eE+]+)', sec):
            g['verts'].append((float(mv.group(2)), float(mv.group(3)), float(mv.group(4))))
        for mt in re.finditer(r'\*MESH_TVERT\s+(-?\d+)\s+(-?[\d.]+)\s+(-?[\d.]+)(?:\s+[-\d.]+)?', sec):
            g['tverts'].append((float(mt.group(2)), float(mt.group(3))))

    if only_prefix:
        geoms = [g for g in geoms if g['name'].lower().startswith(only_prefix.lower())]
    if not geoms:
        raise SystemExit('ERROR: no GEOMOBJECT matched --only %r' % only_prefix)

    def node_material(name):
        best, best_len = None, -1
        for prefix, matname in assign_map.items():
            if name.lower().startswith(prefix.lower()) and len(prefix) > best_len:
                best, best_len = matname, len(prefix)
        return best

    v_out, vt_out, f_out = [], [], []
    used_mats, vbase, vtbase = [], 1, 1

    def mat_index(name):
        if name not in used_mats:
            used_mats.append(name)
        return used_mats.index(name) + 1

    mtl_path = os.path.splitext(output_path)[0] + '.mtl'
    for g in geoms:
        node_mat = node_material(g['name'])
        for v in g['verts']:
            # max Z-up -> glTF Y-up：obj2glb 会再做 glTF 侧处理，此处只做轴向
            x, y, z = v
            v_out.append((x, z, -y))
        for t in g['tverts']:
            vt_out.append(t)
        for fi, (a, b, c, _mi) in enumerate(g['faces']):
            mname = node_mat or ('mat_%d' % _mi)
            mi = mat_index(mname)
            if g['tfaces'] and fi < len(g['tfaces']):
                ta, tb, tc = g['tfaces'][fi]
            else:
                ta, tb, tc = a, b, c
            ia, ib, ic = vbase + a, vbase + b, vbase + c
            ja, jb, jc = vtbase + ta, vtbase + tb, vtbase + tc
            # ASE 绕序 CW -> CCW（a, c, b）
            f_out.append((mi, ia, ja, ic, jc, ib, jb))
        vbase += len(g['verts'])
        vtbase += len(g['tverts'])

    with open(mtl_path, 'w') as f:
        for m in used_mats:
            f.write('newmtl %s\nKd 1.000 1.000 1.000\n' % m)
            tex = tex_map.get(m.lower())
            if tex:
                # obj2glb 按 basename 从 --maps 目录解析（--tex kit=kit_a.png）
                f.write('map_Kd %s\n' % os.path.basename(tex))
            f.write('\n')

    with open(output_path, 'w') as f:
        f.write('mtllib %s\n' % os.path.basename(mtl_path))
        for (x, y, z) in v_out:
            f.write('v %.6f %.6f %.6f\n' % (x, y, z))
        for (u, vv) in vt_out:
            f.write('vt %.6f %.6f\n' % (u, vv))
        cur = None
        for (mi, ia, ja, ic, jc, ib, jb) in f_out:
            mname = used_mats[mi - 1]
            if mname != cur:
                f.write('usemtl %s\n' % mname)
                cur = mname
            f.write('f %d/%d %d/%d %d/%d\n' % (ia, ja, ic, jc, ib, jb))

    return used_mats, {'verts': len(v_out), 'faces': len(f_out), 'nodes': len(geoms)}


def main():
    ap = argparse.ArgumentParser(description='ASE -> self-contained GLB (two-stage orchestration)')
    ap.add_argument('input')
    ap.add_argument('output')
    ap.add_argument('--maps', required=True, help='texture directory for map_Kd lookup')
    ap.add_argument('--assign', action='append', default=[],
                    help='nodeprefix=materialname（按节点名前缀绑材质）')
    ap.add_argument('--tex', action='append', default=[],
                    help='materialname=texturefile（材质 -> 贴图，obj2glb 从 --maps 解析）')
    ap.add_argument('--only', default=None, help='只导出 NODE_NAME 前缀匹配的 GEOMOBJECT')
    args = ap.parse_args()

    assign_map = {}
    for a in args.assign:
        k, _, v = a.partition('=')
        assign_map[k.strip()] = v.strip()
    tex_map = {}
    for a in args.tex:
        k, _, v = a.partition('=')
        tex_map[k.strip().lower()] = v.strip()

    with tempfile.TemporaryDirectory(prefix='ase2glb_') as tmp:
        obj_path = os.path.join(tmp, 'stage1.obj')
        mats, summary = convert_ase_to_obj(args.input, obj_path, assign_map, tex_map, args.only)
        print('[ase2glb] stage1 ASE->OBJ: mats=%s %s' % (mats, summary))

        obj2glb = os.path.join(HERE, 'obj2glb.py')
        rc = subprocess.call([sys.executable, obj2glb, obj_path, args.output,
                              '--maps', args.maps])
        if rc != 0:
            raise SystemExit('ERROR: obj2glb stage failed rc=%d' % rc)

    size = os.path.getsize(args.output) if os.path.exists(args.output) else 0
    print('[ase2glb] OK %s (%d bytes)' % (args.output, size))


if __name__ == '__main__':
    main()
