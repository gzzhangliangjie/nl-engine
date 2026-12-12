// 术语数据校验（一次性工具）：结构 + 交叉引用 + file 锚存在性
'use strict';
const fs = require('fs');
const path = require('path');
const repoRoot = path.resolve(__dirname, '..');
global.window = {};
eval(fs.readFileSync(path.join(repoRoot, 'docs/kb/glossary-data.js'), 'utf8'));
const G = window.GLOSSARY;

const errs = [];
const catIdSet = new Set(G.CATEGORIES.map(c => c.id));
const seenIds = new Set();
const byId = {};
const knownFields = new Set(['id', 'term', 'aliases', 'category', 'brief', 'plain', 'flow', 'img', 'overview', 'roadmap', 'cases', 'detail', 'refs', 'see', 'ext', 'stage', 'biz', 'unused']);

G.TERMS.forEach((t, i) => {
  const at = `TERMS[${i}](${t.term || '?'})`;
  for (const f of ['id', 'term', 'category', 'brief']) if (!t[f]) errs.push(`${at} 缺必填 ${f}`);
  Object.keys(t).forEach(k => {
    if (!knownFields.has(k)) errs.push(`${at} 未知字段: ${k} = ${JSON.stringify(t[k]).slice(0, 60)}`);
  });
  if (t.id && seenIds.has(t.id)) errs.push(`${at} id 重复 ${t.id}`);
  seenIds.add(t.id);
  if (t.id) byId[t.id] = t;
  if (t.category && !catIdSet.has(t.category)) errs.push(`${at} 分类无效 ${t.category}`);
});
G.TERMS.forEach((t, i) => (t.see || []).forEach(s => {
  if (!byId[s]) errs.push(`TERMS[${i}](${t.term}) see 引用不存在: ${s}`);
}));
// 稀疏数组空位：`},,` 语法合法、node --check 抓不到，但词条数会虚高、页面校验也看不见（2026-12-11 实证：手工补丁多带逗号）
const holeIdx = [];
for (let i = 0; i < G.TERMS.length; i++) if (!(i in G.TERMS)) holeIdx.push(i);
if (holeIdx.length) errs.push(`TERMS 数组有 ${holeIdx.length} 个空位（下标 ${holeIdx.join(', ')}）：相邻词条之间多写了逗号`);
console.log('词条数:', G.TERMS.length, holeIdx.length ? `（含 ${holeIdx.length} 个空位）` : '');
const cnt = {};
G.TERMS.forEach(t => { cnt[t.category] = (cnt[t.category] || 0) + 1; });
console.log('分类分布:', JSON.stringify(cnt));
console.log(errs.length ? `结构错误 ${errs.length} 条:\n` + errs.join('\n') : '结构/交叉引用 PASS');

// file 锚存在性（仓库相对路径；目录锚 / 纯提示文本跳过）
let fileChecked = 0;
const fileMiss = [];
for (const t of G.TERMS) {
  for (const r of (t.refs || [])) {
    if (r.branch) continue; // 分支文件：主树不存在，属预期（页面会标注分支名）
    fileChecked++;
    const f = String(r.file).replace(/\\/g, '/').replace(/\*$/, '').replace(/\/$/, '');
    if (!/\.[A-Za-z0-9]+$/.test(f)) continue; // 无扩展名 = 目录锚/提示文本
    if (!fs.existsSync(path.join(repoRoot, f))) fileMiss.push(`${t.id} -> ${r.file}`);
  }
}
console.log(`file 锚: 查 ${fileChecked} 条, 文件不存在 ${fileMiss.length}`);
fileMiss.forEach(m => console.log('  MISS:', m));

// ext 锚（ue / ueshader / bevy / carrot 相对各自仓根；ueshader = UE 的 Engine/Shaders 着色器仓）
const extRoots = { ue: G.UE_ROOT, ueshader: G.UE_SHADER_ROOT, bevy: G.BEVY_ROOT, carrot: G.CARROT_ROOT };
let extChecked = 0;
const extMiss = [];
for (const t of G.TERMS) {
  for (const [k, v] of Object.entries(t.ext || {})) {
    if (k === 'blog') continue;
    if (!extRoots[k]) { extMiss.push(`${t.id}: 未知 ext 根 ${k}`); continue; }
    extChecked++;
    if (!fs.existsSync(path.join(extRoots[k], String(v).replace(/\\/g, '/')))) extMiss.push(`${t.id}: ${k}:${v}`);
  }
}
console.log(`ext 锚: 查 ${extChecked} 条, 不存在 ${extMiss.length}`);
extMiss.forEach(m => console.log('  EXTMISS:', m));

// cases 锚（版本卡目录存在性）
let caseChecked = 0;
const caseMiss = [];
for (const t of G.TERMS) {
  for (const c of (t.cases || [])) {
    caseChecked++;
    if (!fs.existsSync(path.join(repoRoot, 'example', String(c.ver)))) caseMiss.push(`${t.id} -> ${c.ver}`);
  }
}
console.log(`cases 锚: 查 ${caseChecked} 条, 版本卡目录不存在 ${caseMiss.length}`);
caseMiss.forEach(m => console.log('  CASEMISS:', m));

// img 锚（src 相对 docs/kb/）
let imgChecked = 0;
const imgMiss = [];
let plainN = 0, flowN = 0, imgN = 0;
for (const t of G.TERMS) {
  if (t.plain) plainN++;
  if (t.flow) flowN++;
  for (const im of (t.img || [])) {
    imgN++;
    if (String(im.src).startsWith('data:')) continue; // 内联 data URI 无文件可查
    imgChecked++;
    const p = path.join(repoRoot, 'docs/kb', String(im.src).replace(/\\/g, '/'));
    if (!fs.existsSync(p)) imgMiss.push(`${t.id}: ${im.src}`);
  }
}
console.log(`plain ${plainN} 条 / flow ${flowN} 条 / img ${imgN} 张`);
console.log(`img 锚: 查 ${imgChecked} 张, 文件不存在 ${imgMiss.length}`);
imgMiss.forEach(m => console.log('  IMGMISS:', m));
