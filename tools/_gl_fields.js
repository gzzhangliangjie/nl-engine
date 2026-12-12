// -*- coding: utf-8 -*-
// 术语词条批量写字段：按 TSV 给词条加 / 改字段（校验通过才落盘）
//
// 用法：node tools/_gl_fields.js <a.tsv> [<b.tsv> …] [--dry]
//   TSV 首行是列名 = 字段名；列名以 "b:" 开头表示布尔列（1 = true，0 = 删掉该字段）。第一列必须是 id。
//   例：id  stage  b:unused  biz
// 落盘前校验：语法可解析、词条数不变、每个目标字段等于预期、其余字段一个没动；任一不符即不写。
'use strict';
const fs = require('fs');
const path = require('path');
const vm = require('vm');
const repoRoot = path.resolve(__dirname, '..');
const DATA = path.join(repoRoot, 'docs/kb/glossary-data.js');
const files = process.argv.slice(2).filter(a => !a.startsWith('--'));
const DRY = process.argv.includes('--dry');
if (!files.length) { console.log(fs.readFileSync(__filename, 'utf8').split('\n').slice(2, 9).join('\n')); process.exit(2); }
function load(txt) { const sb = { window: {} }; vm.createContext(sb); vm.runInContext(txt, sb); return sb.window.GLOSSARY.TERMS; }
const BS = String.fromCharCode(92);
function skipStr(s, j) { const q = s[j]; j++; while (j < s.length && s[j] !== q) { if (s[j] === BS) j++; j++; } return j; }
function entrySpan(s, id) {
  const re = new RegExp('[{][ \\t\\r\\n]*id:[ \\t\\r\\n]*"' + id + '"', 'g');
  for (const f of [...s.matchAll(re)]) {
    const i = f.index; let d = 0, j = i;
    for (; j < s.length; j++) { const ch = s[j]; if (ch === '"') { j = skipStr(s, j); continue; } if (ch === '{') d++; else if (ch === '}') { d--; if (d === 0) break; } }
    try { const o = vm.runInNewContext('(' + s.slice(i, j + 1) + ')'); if (o && o.id === id && o.term && o.category) return [i, j + 1]; } catch (e) { /* 下一个候选 */ }
  }
  throw new Error('找不到词条对象: ' + id);
}
function fieldSpans(obj) { // 对象体内各顶层字段的取值区间（括号深度切分，字符串感知）
  const open = obj.indexOf('{'), close = obj.lastIndexOf('}');
  const out = {}; let depth = 0, segStart = open + 1, key = null;
  for (let j = open + 1; j <= close; j++) {
    const ch = obj[j];
    if (ch === '"') { j = skipStr(obj, j); continue; }
    if (depth === 0 && ch === ':' && key === null) { key = obj.slice(segStart, j).trim(); segStart = j + 1; continue; }
    if ('{[('.includes(ch)) depth++;
    else if ('})]'.includes(ch)) { if (depth === 0) { if (key !== null) out[key] = [segStart, j]; segStart = j + 1; key = null; continue; } depth--; }
    else if (ch === ',' && depth === 0) { if (key !== null) out[key] = [segStart, j]; segStart = j + 1; key = null; }
  }
  return out;
}
const rows = [];
for (const f of files) {
  const lines = fs.readFileSync(f, 'utf8').split('\n').filter(l => l.trim());
  const cols = lines[0].split('\t').map(s => s.trim());
  if (cols[0] !== 'id') { console.log('首列必须是 id: ' + f); process.exit(2); }
  for (const l of lines.slice(1)) {
    const c = l.split('\t');
    const row = { id: c[0].trim(), set: {} };
    if (!row.id) continue;
    cols.slice(1).forEach((name, i) => { if (c[i + 1] === undefined || c[i + 1] === '') return; row.set[name] = name.startsWith('b:') ? (c[i + 1].trim() === '1' ? true : false) : c[i + 1].trim(); });
    rows.push(row);
  }
}
const s0 = fs.readFileSync(DATA, 'utf8');
const T0 = load(s0);
const want = new Map();
for (const r of rows) {
  if (!T0.find(t => t.id === r.id)) { console.log('!! 词条不存在: ' + r.id); process.exit(1); }
  if (!want.has(r.id)) want.set(r.id, {});
  Object.assign(want.get(r.id), r.set);
}
let s = s0;
for (const [id, fields] of want) {
  const [i, e] = entrySpan(s, id);
  let obj = s.slice(i, e);
  for (const [name, v] of Object.entries(fields)) {
    const field = name.replace(/^b:/, '');
    const sp = fieldSpans(obj);
    if (v === false) { // 布尔 0 = 删掉该字段（连同字段名和它前后的分隔逗号）
      if (!sp[field]) continue;
      const [a, b] = sp[field];
      let before = obj.slice(0, a), after = obj.slice(b);
      const kAt = before.lastIndexOf(field + ':');
      if (kAt < 0) throw new Error(`${id}.${field} 找不到字段名起点`);
      before = before.slice(0, kAt).replace(/\s+$/, '');
      const mc = /^\s*,/.exec(after);
      if (mc) after = after.slice(mc[0].length); else before = before.replace(/,\s*$/, '');
      obj = before + after;
      continue;
    }
    const lit = typeof v === 'boolean' ? String(v) : JSON.stringify(v);
    if (sp[field]) { const [a, b] = sp[field]; obj = obj.slice(0, a) + ' ' + lit + obj.slice(b).replace(/^\s*/, ''); }
    else { const head = obj.replace(/\}\s*$/, ''); obj = head + (/,\s*$/.test(head) ? '' : ',') + '\n    ' + field + ': ' + lit + '\n  }'; }
  }
  s = s.slice(0, i) + obj + s.slice(e);
}
new vm.Script(s);
const T1 = load(s);
const bad = [];
if (T1.length !== T0.length) bad.push(`词条数变了 ${T0.length}→${T1.length}`);
T0.forEach((t, k) => {
  const u = T1[k];
  if (u.id !== t.id) { bad.push(`顺序变了 @${k}`); return; }
  const w = want.get(t.id) || {};
  for (const name of Object.keys(w)) { const f = name.replace(/^b:/, ''); const v = w[name]; if (v === false ? u[f] !== undefined : u[f] !== v) bad.push(`${t.id}.${f} 落盘值与预期不符`); }
  for (const key of new Set([...Object.keys(t), ...Object.keys(u)])) { if (w[key] !== undefined || w['b:' + key] !== undefined) continue; if (JSON.stringify(t[key]) !== JSON.stringify(u[key])) bad.push(`${t.id}.${key} 被意外改动`); }
});
if (bad.length) { console.log('!! 校验不符，未落盘:\n  ' + bad.join('\n  ')); process.exit(1); }
const nFields = [...want.values()].reduce((a, x) => a + Object.keys(x).length, 0);
console.log(`${DRY ? '（--dry）' : ''}涉及词条 ${want.size} 条、字段 ${nFields} 个；校验通过${DRY ? '' : '，已落盘'}`);
if (!DRY) fs.writeFileSync(DATA, s);
