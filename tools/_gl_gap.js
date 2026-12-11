#!/usr/bin/env node
// tools/_gl_gap.js — 术语字典缺口普查：官方术语表 × 课程表 × 字典
//
// 用法: node tools/_gl_gap.js [--official <official.json>] [--missing] [--plan <输出目录>] [--quiet]
//   --missing  只打印缺失项；--plan <dir> 把缺失项按批次写成 <dir>/plan_<batch>.json（供批量撰写）。
// 三件事:
//   ① 归类核对：每个官方「术语级」条目必须落入 课程表 items / into / exclude 之一，UNCLASSIFIED 必须为 0；
//   ② 覆盖核对：课程表 items 逐项与字典现有词条的名字（term / aliases / id）比对，分 已覆盖 / 缺失；
//   ③ 存量薄弱：正文 detail 不足 700 字符的既有词条清单（同一病根的另一条线）。
// 名字匹配只认「完全一致」；包含关系只作为提示（≈），不算覆盖——宁可多报缺失，不许漏报。
'use strict';
const fs = require('fs');
const path = require('path');
const vm = require('vm');

const repo = path.resolve(__dirname, '..');
const args = process.argv.slice(2);
const argOf = (k, d) => (args.includes(k) ? args[args.indexOf(k) + 1] : d);
const officialPath = path.resolve(repo, argOf('--official', '.workbuddy/tmp/gl_dl/official.json'));
const curPath = path.resolve(repo, argOf('--curriculum', 'docs/kb/glossary-curriculum.json'));
const planArg = args.includes('--plan') ? args[args.indexOf('--plan') + 1] : '';
const planDir = args.includes('--plan') ? path.resolve(repo, planArg && !planArg.startsWith('--') ? planArg : '.workbuddy/tmp/gl_batches') : '';
const quiet = args.includes('--quiet');

const cur = JSON.parse(fs.readFileSync(curPath, 'utf8'));
const off = fs.existsSync(officialPath) ? JSON.parse(fs.readFileSync(officialPath, 'utf8')) : null;
const ctx = { window: {} }; vm.createContext(ctx); vm.runInContext(fs.readFileSync(path.join(repo, 'docs/kb/glossary-data.js'), 'utf8'), ctx);
const G = ctx.window.GLOSSARY;
const byId = new Map(G.TERMS.map((t) => [t.id, t]));
const norm = (s) => String(s).toLowerCase().replace(/（[^）]*）/g, '').replace(/\([^)]*\)/g, '').replace(/[^a-z0-9\u4e00-\u9fff]/g, '');
const names = new Map();
for (const t of G.TERMS) for (const n of [t.term, ...(t.aliases || [])]) { const k = norm(n); if (k && !names.has(k)) names.set(k, t.id); }

// ---------- 课程表索引 ----------
const itemByName = new Map();                               // 官方名 → [item]
const items = cur.items.map((a) => {
  const [id, zh, cat, tier, batch] = a;
  const official = a.slice(5).filter((s) => !String(s).startsWith('§extra: '));
  const extra = a.slice(5).filter((s) => String(s).startsWith('§extra: ')).map((s) => s.slice(8)).join('；');
  return { id, zh, cat, tier, batch, official, extra, _terms: [] };
});
for (const it of items) {
  if (byId.has(it.id) && !quiet) console.log(`  ! 课程表 id ${it.id} 已存在于字典（会被判为已覆盖）`);
  for (const n of it.official) { const k = norm(n); if (!itemByName.has(k)) itemByName.set(k, []); itemByName.get(k).push(it); }
}
const intoByName = new Map();
for (const [id, list] of Object.entries(cur.into || {})) {
  if (!byId.has(id)) { console.log(`课程表 into 指向不存在的词条 ${id}`); process.exitCode = 1; }
  for (const n of list) intoByName.set(norm(n), id);
}
const rules = (cur.exclude || []).map((r) => ({ re: new RegExp(r.re, 'i'), src: r.src, why: r.why }));

// ---------- ① 归类核对 ----------
const stat = { taken: 0, into: 0, excluded: 0, container: 0, section: 0, unclassified: 0 };
const unclassified = [];
const usedNames = new Set();
const srcUrl = Object.fromEntries(cur.sources.map((s) => [s.id, s.url]));
if (off) {
  const all = off.terms;
  for (const t of all) {
    const isStage = t.kind === 'section' && t.group === 'Graphics pipeline' && !/^(Purpose|Input|Output)$/.test(t.name);
    if (t.kind !== 'page' && !isStage) { stat.section++; continue; }         // 页内小节标题：不是术语级条目
    const k = norm(t.name);
    if (itemByName.has(k)) { stat.taken++; usedNames.add(k); itemByName.get(k).forEach((it) => it._terms.push(t)); continue; }
    if (intoByName.has(k)) { stat.into++; usedNames.add(k); continue; }
    const rule = rules.find((r) => (r.src === '*' || r.src === t.src) && r.re.test(t.name));
    if (rule) { stat.excluded++; usedNames.add(k); continue; }
    stat.unclassified++; unclassified.push(`${t.src} | ${t.name}`);
  }
  const ghostNames = [];
  for (const it of items) {
    for (const n of it.official) if (!usedNames.has(norm(n))) ghostNames.push(`${it.id} → 「${n}」`);
  }
  for (const [id, list] of Object.entries(cur.into || {})) for (const n of list) if (!usedNames.has(norm(n))) ghostNames.push(`into ${id} → 「${n}」`);
  if (!quiet) {
    console.log(`① 归类核对：官方术语级条目 ${stat.taken + stat.into + stat.excluded + stat.unclassified} 条 = 进词条 ${stat.taken} + 并入既有 ${stat.into} + 明确排除 ${stat.excluded} + 未归类 ${stat.unclassified}（另有 ${stat.section} 条页内小节标题不计）`);
    unclassified.forEach((u) => console.log('  UNCLASSIFIED: ' + u));
    ghostNames.forEach((u) => console.log('  课程表列了官方表里没有的名字: ' + u));
  }
  if (unclassified.length || ghostNames.length) process.exitCode = 1;
} else if (!quiet) console.log('① 归类核对：找不到 ' + officialPath + '（先跑 node tools/_gl_official.js）');

// ---------- ② 覆盖核对 ----------
const covered = [], missing = [];
for (const it of items) {
  const k = norm(it.zh);
  let hit = byId.has(it.id) ? it.id : names.has(k) ? names.get(k) : '';
  const hints = [...names.entries()].filter(([n, id]) => id !== it.id && n !== k && n.length >= 3 && k.length >= 2 && (n.includes(k) || k.includes(n))).map(([, id]) => id);
  (hit ? covered : missing).push(Object.assign({ hit, hints: [...new Set(hints)] }, it));
}
if (!quiet) {
  console.log(`② 覆盖核对：课程表 ${items.length} 项 = 字典已覆盖 ${covered.length} + 缺失 ${missing.length}（字典现有 ${G.TERMS.length} 条）`);
  for (const c of covered) console.log(`  已覆盖  ${c.id.padEnd(24)} ${c.zh}  ← ${c.hit}`);
}
const byBatch = {};
for (const m of missing) (byBatch[m.batch] = byBatch[m.batch] || []).push(m);
if (!quiet || args.includes('--missing')) {
  for (const b of Object.keys(byBatch)) {
    console.log(`  [缺] 批次 ${b}（${byBatch[b].length} 条）`);
    for (const m of byBatch[b]) console.log(`      ${m.id.padEnd(24)} T${m.tier} ${m.cat.padEnd(8)} ${m.zh}${m.hints.length ? '   ≈ ' + [...new Set(m.hints)].join(',') : ''}${m._terms.length ? '' : '   （无官方原文，按 extra 说明写）'}`);
  }
}
const tier1 = missing.filter((m) => m.tier === 1).length;

// ---------- ③ 存量薄弱 ----------
const thin = G.TERMS.filter((t) => String(t.detail || '').length < 700);
const thinInto = Object.keys(cur.into || {}).filter((id) => thin.some((t) => t.id === id));
if (!quiet) {
  const byCat = {}; thin.forEach((t) => { byCat[t.category] = (byCat[t.category] || 0) + 1; });
  console.log(`③ 存量薄弱：正文不足 700 字符的既有词条 ${thin.length} / ${G.TERMS.length} 条 ${JSON.stringify(byCat)}；其中 ${thinInto.length} 条是官方项的并入目标: ${thinInto.join(' ')}`);
}

// ---------- 输出计划 ----------
if (planDir && missing.length) {
  fs.mkdirSync(planDir, { recursive: true });
  for (const b of Object.keys(byBatch)) {
    const its = byBatch[b].map((m) => ({
      id: m.id, zh: m.zh, cat: m.cat, tier: m.tier, extra: m.extra,
      official: m._terms.map((t) => {
        let url = srcUrl[t.src] || '';
        if (t.src === 'ms-general' && t.anchor) { const [p, frag] = t.anchor.split('#'); url = srcUrl['ms-general'] + '/' + p + (frag ? '#' + frag : ''); }
        return { src: t.src, name: t.name, url, def: t.def };
      }),
    }));
    const f = path.join(planDir, `plan_${b}.json`);
    fs.writeFileSync(f, JSON.stringify({ batch: b, items: its, upgrades: (cur.upgrades || {})[b] || [] }, null, 1));
    console.log(`  plan → ${path.relative(repo, f)}（${its.length} 条${((cur.upgrades || {})[b] || []).length ? ' + 升级 ' + cur.upgrades[b].join('/') : ''}）`);
  }
  // 跨批 see 白名单：全部待落 id + 待升级 id（分批合并时先合并的词条可以链到后合并的）
  const future = [...missing.map((m) => m.id), ...Object.values(cur.upgrades || {}).flat()];
  fs.writeFileSync(path.join(planDir, 'future_ids.json'), JSON.stringify(future));
  console.log(`  future_ids → ${future.length} 个 id`);
}
console.log(`汇总：字典 ${G.TERMS.length} 条 / 官方术语级 ${stat.taken + stat.into + stat.excluded + stat.unclassified} 条全部归类 ${stat.unclassified ? '否' : '是'} / 缺失 ${missing.length} 条（精写 ${tier1} + 标准 ${missing.length - tier1}）分 ${Object.keys(byBatch).length} 批 / 存量薄弱 ${thin.length} 条`);
