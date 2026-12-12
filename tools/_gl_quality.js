// -*- coding: utf-8 -*-
// 术语词条质量普查：逐条量「讲没讲透」，不等用户一条条看出来
//
// 用法：
//   node tools/_gl_quality.js                      全库普查：分档统计 + 敷衍 / 薄弱清单（按被引用次数排，重要的排前面）
//   node tools/_gl_quality.js --cat nanite,vis     只看指定分类
//   node tools/_gl_quality.js --tsv <out.tsv>      逐条明细另存
//   node tools/_gl_quality.js --top N              清单列前 N 条（默认 80）
//
// 每条量 7 项：正文字数（去标签和示意图）、分节数（一、二、…）、有无示意图、流程步数（有详解的步数）、
//            代码锚点数、三处参考数（UE / bevy / Carrot）、大白话字数；外加被引用次数（别的词条的 see + 正文里提到它）。
// 分档（提示用，最终靠人读）：
//   充实  正文 ≥ 2000 字，且有示意图、有 ≥ 3 步带详解的流程
//   合格  正文 ≥ 1200 字，且有示意图或流程，且有代码锚点
//   薄弱  正文 400 ~ 1200 字；或正文不足 2000 字且示意图、流程都没有
//   敷衍  正文不足 400 字，或没有大白话，或没有正文
'use strict';
const fs = require('fs');
const path = require('path');
const vm = require('vm');
const repoRoot = path.resolve(__dirname, '..');
const argv = process.argv.slice(2);
function argOf(n) { const i = argv.indexOf(n); return i >= 0 && i + 1 < argv.length && !argv[i + 1].startsWith('--') ? argv[i + 1] : undefined; }
const CATS = argOf('--cat') ? new Set(argOf('--cat').split(',').map(s => s.trim())) : null;
const TSV = argOf('--tsv');
const TOP = Number(argOf('--top') || 80);
const sb = { window: {} };
vm.createContext(sb);
vm.runInContext(fs.readFileSync(path.join(repoRoot, 'docs/kb/glossary-data.js'), 'utf8'), sb);
const G = sb.window.GLOSSARY, T = G.TERMS;
const strip = s => String(s || '').replace(/<svg[\s\S]*?<\/svg>/g, ' ').replace(/<[^>]+>/g, '').replace(/&[a-z]+;/g, 'x').replace(/\s+/g, '');
const zhName = t => (String(t.term || '').replace(/[（(][^）)]*[）)]/g, '') || t.id).trim();
const texts = new Map(T.map(t => [t.id, [t.detail, t.plain, t.brief, ...(t.flow || []).map(f => (f && (f.t + f.d)) || String(f))].join('\n')]));
function mentioned(id, name) { // 别的词条里提到它的次数（see 或正文里出现它的名字）
  let n = 0;
  for (const o of T) { if (o.id === id) continue; if ((o.see || []).includes(id)) n += 2; else if (name.length >= 2 && (texts.get(o.id) || '').includes(name)) n += 1; }
  return n;
}
const rows = T.map(t => {
  const chars = strip(t.detail).length;
  const secs = (String(t.detail || '').match(/<b>[一二三四五六七八九十]+、/g) || []).length;
  const svg = /<svg[\s>]/.test(String(t.detail || ''));
  const flowSteps = (t.flow || []).filter(f => f && typeof f === 'object' && f.d && String(f.d).length >= 20).length;
  const refs = (t.refs || []).filter(r => r.file).length;
  const ext = Object.keys(t.ext || {}).filter(k => k !== 'blog').length;
  const plain = strip(t.plain).length;
  let tier;
  if (!t.detail || chars < 400 || !t.plain) tier = '敷衍';
  else if (chars >= 2000 && svg && flowSteps >= 3) tier = '充实';
  else if (chars >= 1200 && (svg || (t.flow || []).length) && refs > 0) tier = '合格';
  else tier = '薄弱';
  return { id: t.id, term: t.term, zh: zhName(t), cat: t.category, overview: !!t.overview, chars, secs, svg, flow: flowSteps, refs, ext, plain, tier, cited: mentioned(t.id, zhName(t)) };
});
const ORDER = ['敷衍', '薄弱', '合格', '充实'];
const sel = CATS ? rows.filter(r => CATS.has(r.cat)) : rows;
const cnt = r => ORDER.map(k => `${k} ${r.filter(x => x.tier === k).length}`).join(' | ');
console.log(`词条 ${sel.length} 条：${cnt(sel)}`);
const byCat = {};
for (const r of sel) (byCat[r.cat] = byCat[r.cat] || []).push(r);
console.log('按分类：');
for (const [c, rs] of Object.entries(byCat)) {
  const name = (G.CATEGORIES.find(x => x.id === c) || {}).name || c;
  const thin = rs.filter(x => x.tier === '敷衍' || x.tier === '薄弱');
  const noSvg = rs.filter(x => !x.svg).length, noFlow = rs.filter(x => !x.flow).length, noExt = rs.filter(x => !x.ext).length, noRefs = rs.filter(x => !x.refs).length;
  console.log(`  ${name}（${c}）共 ${rs.length}：${cnt(rs)}；无示意图 ${noSvg}、无流程详解 ${noFlow}、无代码锚点 ${noRefs}、无三处参考 ${noExt}`);
}
const thin = sel.filter(r => r.tier === '敷衍' || r.tier === '薄弱').sort((a, b) => b.cited - a.cited || a.chars - b.chars);
console.log(`\n--- 敷衍 + 薄弱 共 ${thin.length} 条，按被引用次数从高到低（前 ${Math.min(TOP, thin.length)}）`);
for (const r of thin.slice(0, TOP)) {
  const name = (G.CATEGORIES.find(x => x.id === r.cat) || {}).name || r.cat;
  console.log(`${r.tier}  被引 ${String(r.cited).padStart(3)}  ${r.id}（${r.zh}）  [${name}]  正文 ${r.chars} 字 / ${r.secs} 节 / 示意图 ${r.svg ? '有' : '无'} / 流程详解 ${r.flow} 步 / 锚点 ${r.refs} / 三处 ${r.ext}${r.overview ? ' / 总览' : ''}`);
}
if (TSV) {
  const esc = s => String(s == null ? '' : s).replace(/\t|\r|\n/g, ' ');
  const out = ['id\tterm\tcategory\ttier\tchars\tsections\tsvg\tflow_steps\trefs\text\tplain\tcited'];
  for (const r of rows) out.push([r.id, r.term, r.cat, r.tier, r.chars, r.secs, r.svg ? 1 : 0, r.flow, r.refs, r.ext, r.plain, r.cited].map(esc).join('\t'));
  fs.writeFileSync(TSV, out.join('\n') + '\n');
  console.log(`\n逐条明细已写入 ${TSV}`);
}
// --inventory <out.txt>：分组清单（概念类按被引用次数排；图形学基础只列薄弱 / 敷衍的；索引类全列），给定重写范围用
const INV = argOf('--inventory');
if (INV) {
  const line = r => `${r.tier}  被引 ${String(r.cited).padStart(3)}  ${r.id}（${r.zh}）  正文 ${r.chars} 字  示意图 ${r.svg ? '有' : '无'}  流程详解 ${r.flow} 步  锚点 ${r.refs}  三处 ${r.ext}${r.overview ? '  [总览]' : ''}`;
  const byCited = (a, b) => b.cited - a.cited || a.chars - b.chars;
  const out = [];
  for (const cat of ['nanite', 'lumen', 'material', 'vis', 'arch']) {
    const rs = rows.filter(r => r.cat === cat).sort(byCited);
    out.push(`#### ${cat}（${rs.length} 条）`);
    rs.forEach(r => out.push('  ' + line(r)));
  }
  const fw = rows.filter(r => r.cat === 'fund' && (r.tier === '薄弱' || r.tier === '敷衍')).sort(byCited);
  out.push(`#### fund 里薄弱 / 敷衍的（${fw.length} 条）`);
  fw.forEach(r => out.push('  ' + line(r)));
  for (const cat of ['project', 'tool', 'track', 'milestone']) {
    const rs = rows.filter(r => r.cat === cat).sort(byCited);
    out.push(`#### ${cat}（${rs.length} 条）`);
    rs.forEach(r => out.push('  ' + line(r)));
  }
  fs.writeFileSync(INV, out.join('\n') + '\n');
  console.log(`分组清单已写入 ${INV}`);
}
