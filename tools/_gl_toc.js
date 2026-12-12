// -*- coding: utf-8 -*-
// 术语字典目录表（基础概念的章节与阅读顺序）：唯一来源是数据文件里的 GROUPS，本工具负责写入与校验
//
// 用法：
//   node tools/_gl_toc.js --set <toc.json> [--dry]   把 toc.json 写进数据文件的 GROUPS，并把目录成员的分类统一成 fund
//   node tools/_gl_toc.js --check                    只校验（加词后必跑）
// toc.json 形状：[{ id, name, lead, members: [词条id…] }, …]，可选 "loose": [允许不分节的 fund 词条 id]
// 校验：id 都存在；同一词条不出现在两处；lead 必须是本节成员；成员都在 fund 分类；
//       fund 里的词条要么在目录里、要么是置顶总览（overview）、要么登记在 loose；每个成员都有 stage（帧管线环节）与 biz（业务关联行）。
'use strict';
const fs = require('fs');
const path = require('path');
const vm = require('vm');
const repoRoot = path.resolve(__dirname, '..');
const DATA = path.join(repoRoot, 'docs/kb/glossary-data.js');
const argv = process.argv.slice(2);
const argOf = n => { const i = argv.indexOf(n); return i >= 0 && i + 1 < argv.length && !argv[i + 1].startsWith('--') ? argv[i + 1] : undefined; };
const SET = argOf('--set');
const DRY = argv.includes('--dry');
const CHECK = argv.includes('--check');
if (!SET && !CHECK) { console.log(fs.readFileSync(__filename, 'utf8').split('\n').slice(2, 10).join('\n')); process.exit(2); }
function load(txt) { const sb = { window: {} }; vm.createContext(sb); vm.runInContext(txt, sb); return sb.window.GLOSSARY; }
function validate(G) {
  const errs = [];
  const T = G.TERMS, byId = new Map(T.map(t => [t.id, t]));
  const groups = G.GROUPS || [];
  if (!groups.length) errs.push('数据文件里没有 GROUPS');
  const seen = new Map();
  for (const g of groups) {
    for (const k of ['id', 'name', 'lead']) if (!g[k]) errs.push(`小节缺 ${k}: ${JSON.stringify(g).slice(0, 60)}`);
    if (!Array.isArray(g.members) || !g.members.length) errs.push(`小节 ${g.id} 没有成员`);
    if (!g.members.includes(g.lead)) errs.push(`小节 ${g.id} 的入口 ${g.lead} 不在成员里`);
    if (g.members[0] !== g.lead) errs.push(`小节 ${g.id} 的入口 ${g.lead} 应排在第一位`);
    for (const id of g.members || []) {
      if (!byId.has(id)) { errs.push(`小节 ${g.id} 的成员不存在: ${id}`); continue; }
      if (seen.has(id)) errs.push(`词条出现在两处: ${id}（${seen.get(id)} 与 ${g.id}）`);
      seen.set(id, g.id);
      const t = byId.get(id);
      if (t.category !== 'fund') errs.push(`目录成员不在图形学基础分类: ${id}（${t.category}）`);
      if (!t.stage) errs.push(`目录成员缺帧管线环节 stage: ${id}`);
      if (!t.biz) errs.push(`目录成员缺业务关联行 biz: ${id}`);
    }
  }
  const loose = new Set(G.TOC_LOOSE || []);
  for (const t of T) if (t.category === 'fund' && !seen.has(t.id) && !t.overview && !loose.has(t.id)) errs.push(`图形学基础分类里的词条不在目录表里: ${t.id}（加进某个小节，或登记 TOC_LOOSE）`);
  for (const id of loose) if (!byId.has(id)) errs.push(`TOC_LOOSE 里的词条不存在: ${id}`);
  return errs;
}
let src = fs.readFileSync(DATA, 'utf8');
if (SET) {
  const groups = JSON.parse(fs.readFileSync(SET, 'utf8'));
  const loose = Array.isArray(groups.loose) ? groups.loose : [];
  const G0 = load(src);
  const byId = new Set(G0.TERMS.map(t => t.id));
  const bad = [];
  for (const g of groups) for (const id of g.members) if (!byId.has(id)) bad.push('成员不存在: ' + id);
  if (bad.length) { console.log('!! ' + bad.join('；')); process.exit(1); }
  const J = JSON.stringify;
  const block = '  GROUPS: [\n' + groups.map(g => `    { id: ${J(g.id)}, name: ${J(g.name)}, lead: ${J(g.lead)}, members: [${g.members.map(J).join(', ')}] },`).join('\n') + '\n  ],\n' +
    (loose.length ? `  TOC_LOOSE: [${loose.map(J).join(', ')}],\n` : '');
  let out = src;
  if (/^  GROUPS: \[[\s\S]*?^  \],\n/m.test(out)) out = out.replace(/^  GROUPS: \[[\s\S]*?^  \],\n(  TOC_LOOSE: \[[^\]]*\],\n)?/m, block);
  else { const k = out.indexOf('  TERMS: ['); if (k < 0) { console.log('!! 数据文件里找不到 TERMS: ['); process.exit(1); } out = out.slice(0, k) + block + out.slice(k); }
  // 成员分类统一成 fund（字符串字段整体替换）
  const ids = [...new Set(groups.flatMap(g => g.members))];
  for (const id of ids) {
    const i = out.indexOf('id: "' + id + '"', out.indexOf('  TERMS: ['));   // 只在词条数组里找（GROUPS 的小节对象也有 id 字段）
    if (i < 0) { console.log('!! 文本里找不到词条 ' + id); process.exit(1); }
    const k = out.indexOf('category: "', i);
    const e = out.indexOf('"', k + 11);
    out = out.slice(0, k) + 'category: "fund"' + out.slice(e + 1);
  }
  new vm.Script(out);
  const G1 = load(out);
  if (G1.TERMS.length !== G0.TERMS.length) { console.log('!! 词条数变了，未落盘'); process.exit(1); }
  const changed = G0.TERMS.filter((t, k) => JSON.stringify(t) !== JSON.stringify(G1.TERMS[k])).map(t => t.id);
  const unexpected = changed.filter(id => !ids.includes(id));
  if (unexpected.length) { console.log('!! 有词条被意外改动: ' + unexpected.join(' ')); process.exit(1); }
  const errs = validate(G1);
  console.log(`目录表 ${groups.length} 个小节、成员 ${ids.length} 条；分类改为图形学基础 ${changed.length} 条`);
  console.log(errs.length ? '!! 校验不符，未落盘:\n  ' + errs.join('\n  ') : '校验通过' + (DRY ? '（--dry）' : '，已落盘'));
  if (errs.length || DRY) process.exit(errs.length ? 1 : 0);
  fs.writeFileSync(DATA, out);
} else {
  const errs = validate(load(src));
  console.log(errs.length ? '目录表校验 FAIL:\n  ' + errs.join('\n  ') : '目录表校验 PASS');
  process.exit(errs.length ? 1 : 0);
}
