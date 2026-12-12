// -*- coding: utf-8 -*-
// 术语字典重叠审计：一批词条 vs 既有词条逐对比内容（加词后 / 合并前必跑——只按名字查重抓不到「换了说法的同一个概念」）
//
// 用法：
//   node tools/_gl_overlap.js --since <提交>     以该提交时的词条为「既有」，当前工作区多出来的词条为「新词条」
//   node tools/_gl_overlap.js --new a,b,c        手动指定新词条（其余全部算既有）
//   node tools/_gl_overlap.js --pair a,b         只看一对的明细
//   选项：--min <分数>（默认 0.06，低于此分的对不列）--top N（控制台列前 N 对，默认 50）--tsv <out.tsv>（全量明细）
//
// 每一对算五个信号（都是提示，不是判决；最终要人读原文定）：
//   jac     正文字符二元组 Jaccard（说法相近）
//   brief   摘要字符二元组 Jaccard（概念定义相近——最能说明「讲的是同一件事」）
//   cov     一方正文里 16 字连续片段出现在另一方正文里的比例（整段照抄 / 同一事实的同一表述）
//   near    两条词条的代码锚点落在同一文件且行号相差 ≤ 8 的对数（讲同一段代码）
//   see     互相列为相关词条
//   name    一方的名字 / 别名出现在另一方的名字里（最长几个汉字）
// 退出码恒为 0（审计只出清单，不替人做决定）。
'use strict';
const fs = require('fs');
const path = require('path');
const vm = require('vm');
const cp = require('child_process');

const repoRoot = path.resolve(__dirname, '..');
const DATA_REL = 'docs/kb/glossary-data.js';
const argv = process.argv.slice(2);
function argOf(name) { const i = argv.indexOf(name); if (i >= 0 && i + 1 < argv.length && !argv[i + 1].startsWith('--')) return argv[i + 1]; return undefined; }
const MIN = Number(argOf('--min') || 0.06);
const TOP = Number(argOf('--top') || 50);
const TSV = argOf('--tsv');
const SINCE = argOf('--since');
const NEW = argOf('--new');
const PAIR = argOf('--pair');
const PARAS = argOf('--paras');

function load(txt) { const sb = { window: {} }; vm.createContext(sb); vm.runInContext(txt, sb); return sb.window.GLOSSARY; }
const G = load(fs.readFileSync(path.join(repoRoot, DATA_REL), 'utf8'));
const T = G.TERMS;
let newIds = null;
if (SINCE) {
  const oldIds = new Set(load(cp.execFileSync('git', ['show', `${SINCE}:${DATA_REL}`], { cwd: repoRoot, maxBuffer: 1 << 28 }).toString('utf8')).TERMS.map(t => t.id));
  newIds = T.filter(t => !oldIds.has(t.id)).map(t => t.id);
} else if (NEW) newIds = NEW.split(',').map(s => s.trim()).filter(Boolean);
else if (!PAIR && !PARAS) { console.log(fs.readFileSync(__filename, 'utf8').split('\n').slice(2, 9).join('\n')); process.exit(2); }

const strip = s => String(s || '').replace(/<svg[\s\S]*?<\/svg>/g, ' ').replace(/<[^>]+>/g, '').replace(/\s+/g, '');
const textOf = t => [strip(t.plain), strip(t.brief), strip(t.detail), ...(t.flow || []).map(f => typeof f === 'object' ? strip(f.t) + strip(f.d) : strip(f))].join('\u0001');
const namesOf = t => [String(t.term || '').replace(/[（(][^）)]*[）)]/g, ''), ...(t.aliases || [])].map(s => String(s).replace(/[（(][^）)]*[）)]/g, '')).filter(Boolean);
const norm = f => String(f || '').replace(/\\/g, '/');
const GENERIC = new Set('纹理 缓冲 光栅 着色 阴影 深度 采样 资源 阶段 管线 剔除 混合 光照 视图 描述 常量 插值 坐标 颜色 像素 顶点 图元 内存 显存 同步 线程 阶乘'.split(' '));

function grams(s, n) { const out = new Set(); for (let i = 0; i + n <= s.length; i++) out.add(s.slice(i, i + n)); return out; }
function jac(A, B) { if (!A.size || !B.size) return 0; let i = 0; for (const x of A) if (B.has(x)) i++; return i / (A.size + B.size - i); }
function cov(a, b, n) { // a 的 n 字窗口有多大比例出现在 b 里
  if (a.length < n || b.length < n) return 0;
  const B = grams(b, n);
  let hit = 0, tot = 0;
  for (let i = 0; i + n <= a.length; i++) { tot++; if (B.has(a.slice(i, i + n))) hit++; }
  return hit / tot;
}
function commonCJK(x, y) { // 两个名字里最长的公共汉字连续片段（「光源衰减」对「衰减」要能抓到；泛用词由调用方过滤）
  let best = '';
  for (let i = 0; i < x.length; i++) {
    if (!/[\u4e00-\u9fff]/.test(x[i])) continue;
    for (let j = i + 2; j <= x.length; j++) {
      const s = x.slice(i, j);
      if (!/^[\u4e00-\u9fff]+$/.test(s)) break;
      if (s.length > best.length && y.includes(s)) best = s;
    }
  }
  return best;
}
function nameHit(a, b) {
  let best = '';
  for (const x of namesOf(a)) for (const y of namesOf(b)) { const s = commonCJK(x, y); if (s.length > best.length) best = s; }
  return best;
}
function nearRefs(a, b) {
  let n = 0;
  for (const ra of a.refs || []) for (const rb of b.refs || []) {
    if (ra.line == null || rb.line == null) continue;
    if (norm(ra.file) !== norm(rb.file)) continue;
    if (Math.abs(Number(ra.line) - Number(rb.line)) <= 8) n++;
  }
  return n;
}

const info = new Map();
function prep(t) {
  if (!info.has(t.id)) {
    const txt = textOf(t);
    info.set(t.id, { txt, g2: grams(txt, 2), bg2: grams(strip(t.brief), 2) });
  }
  return info.get(t.id);
}
function compare(a, b) {
  const A = prep(a), B = prep(b);
  const seeMutual = ((a.see || []).includes(b.id) ? 1 : 0) + ((b.see || []).includes(a.id) ? 1 : 0);
  const r = {
    jac: jac(A.g2, B.g2), brief: jac(A.bg2, B.bg2),
    cov: Math.max(cov(A.txt, B.txt, 16), cov(B.txt, A.txt, 16)),
    near: nearRefs(a, b), see: seeMutual,
  };
  const nm = nameHit(a, b);
  r.name = GENERIC.has(nm) ? 0 : nm.length;   // 泛用词（纹理 / 缓冲 / 光栅…）不算名字重合
  r.ov = 0.6 * r.jac + 0.5 * r.brief + 0.4 * r.cov + 0.02 * Math.min(r.near, 10) + 0.04 * r.see + 0.03 * Math.min(r.name, 6);
  return r;
}
const fmt = r => `综合 ${r.ov.toFixed(2)} | 正文 ${r.jac.toFixed(2)} 摘要 ${r.brief.toFixed(2)} 同句 ${r.cov.toFixed(2)} 邻近锚点 ${r.near} 互链 ${r.see} 名字 ${r.name}`;
const zh = t => String(t.term || '').replace(/[（(][^）)]*[）)]/g, '').trim() || t.term;

// 逐段找重复：<pairs> 每行「idA idB」，两个方向都查——一方正文里 16 字连续片段有 ≥ 阈值比例出现在另一方正文里的段落
if (PARAS) {
  const threshold = Number(argOf('--cov') || 0.3);
  const paras = t => [String(t.detail || '').split(/<br\s*\/?>|<\/p>|<\/li>/), String(t.plain || '')].flat()
    .map(strip).filter(s => s.length >= 24);
  for (const line of fs.readFileSync(PARAS, 'utf8').split('\n')) {
    const [x, y] = line.split(/[\s,]+/).filter(Boolean);
    if (!x || !y || x.startsWith('#')) continue;
    const a = T.find(t => t.id === x), b = T.find(t => t.id === y);
    if (!a || !b) { console.log(`!! 词条不存在: ${line}`); continue; }
    const r = compare(a, b);
    console.log(`\n==== ${a.id}（${zh(a)}，${strip(a.detail).length} 字） ↔ ${b.id}（${zh(b)}，${strip(b.detail).length} 字）  [${fmt(r)}]`);
    for (const [L, R] of [[a, b], [b, a]]) {
      const rt = textOf(R);
      const hit = paras(L).map(p => ({ p, c: cov(p, rt, 16) })).filter(z => z.c >= threshold);
      if (!hit.length) continue;
      console.log(`  -- ${L.id} 里有 ${hit.length} 段与 ${R.id} 重复：`);
      for (const z of hit) console.log(`     ${z.c.toFixed(2)}  ${z.p.slice(0, 64)}${z.p.length > 64 ? '…' : ''}`);
    }
  }
  process.exit(0);
}

if (PAIR) {
  const [x, y] = PAIR.split(',');
  const a = T.find(t => t.id === x), b = T.find(t => t.id === y);
  if (!a || !b) { console.log('词条不存在: ' + PAIR); process.exit(2); }
  console.log(`${a.id}  ${a.term}\n${b.id}  ${b.term}\n${fmt(compare(a, b))}`);
  process.exit(0);
}

const newSet = new Set(newIds);
const news = T.filter(t => newSet.has(t.id));
const olds = T.filter(t => !newSet.has(t.id));
const rows = [];
for (const n of news) for (const o of olds) {
  const r = compare(n, o);
  if (r.ov >= MIN) rows.push({ n: n.id, o: o.id, ...r });
}
rows.sort((a, b) => b.ov - a.ov);

console.log(`新词条 ${news.length} 条 × 既有词条 ${olds.length} 条 | 达到分数线 ${MIN} 的相近对 ${rows.length} 对`);
const best = news.map(n => { const hit = rows.filter(r => r.n === n.id); return { n, top: hit.slice(0, 3) }; });
const weak = best.filter(b => b.top.length === 0);
console.log(`最像的既有词条也没到分数线的新词条 ${weak.length} 条: ${weak.map(b => b.n.id).join(' ')}`);
console.log('--- 按相近程度排序的前 ' + Math.min(TOP, rows.length) + ' 对');
for (const r of rows.slice(0, TOP)) {
  const n = T.find(t => t.id === r.n), o = T.find(t => t.id === r.o);
  console.log(`${r.ov.toFixed(2)}  ${r.n}（${zh(n)}） ↔ ${r.o}（${zh(o)}）  [正文 ${r.jac.toFixed(2)} 摘要 ${r.brief.toFixed(2)} 同句 ${r.cov.toFixed(2)} 锚点 ${r.near} 互链 ${r.see} 名字 ${r.name}]`);
}
if (TSV) {
  const esc = s => String(s == null ? '' : s).replace(/\t|\r|\n/g, ' ');
  const out = ['new_id\tnew_term\told_id\told_term\tscore\tjac\tbrief\tcov\tnear\tsee\tname'];
  for (const r of rows) out.push([r.n, zh(T.find(t => t.id === r.n)), r.o, zh(T.find(t => t.id === r.o)), r.ov.toFixed(3), r.jac.toFixed(3), r.brief.toFixed(3), r.cov.toFixed(3), r.near, r.see, r.name].map(esc).join('\t'));
  fs.writeFileSync(TSV, out.join('\n') + '\n');
  console.log(`全量明细已写入 ${TSV}`);
}
