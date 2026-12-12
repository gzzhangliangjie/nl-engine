// -*- coding: utf-8 -*-
// 术语词条精确补丁工具：按「词条 id + 字段 + 旧文恰好出现一次」做替换，校验通过才落盘
//
// 用法：node tools/_gl_patch.js <patch.json> [--dry]
//   patch.json = [ { "id": "词条id", "field": "detail|plain|brief|term", "old": "旧文（必须在该字段里恰好出现一次）", "new": "新文" }, ... ]
//   也可以用 "set": "新值" 整字段替换（与 old/new 二选一）。
// 落盘前校验：语法可解析、词条数不变、每个被改字段的值等于预期；任一不符即不写。
'use strict';
const fs = require('fs');
const path = require('path');
const vm = require('vm');
const repoRoot = path.resolve(__dirname, '..');
const DATA = path.join(repoRoot, 'docs/kb/glossary-data.js');
const file = process.argv[2];
const DRY = process.argv.includes('--dry');
if (!file) { console.log(fs.readFileSync(__filename, 'utf8').split('\n').slice(2, 9).join('\n')); process.exit(2); }
const patches = JSON.parse(fs.readFileSync(file, 'utf8'));
const s0 = fs.readFileSync(DATA, 'utf8');
function load(txt) { const sb = { window: {} }; vm.createContext(sb); vm.runInContext(txt, sb); return sb.window.GLOSSARY.TERMS; }
const T0 = load(s0);
const want = new Map(); // id -> field -> 新值
for (const p of patches) {
  const t = T0.find(x => x.id === p.id);
  if (!t) { console.log('!! 词条不存在: ' + p.id); process.exit(1); }
  // 同一字段的多条补丁链式叠加：前一条的结果是后一条的起点
  const cur = want.has(p.id) && want.get(p.id)[p.field] !== undefined ? want.get(p.id)[p.field] : t[p.field];
  let val;
  if (Array.isArray(cur)) { // 数组字段（别名等）：set 整体替换，add 追加去重
    if (Array.isArray(p.set)) val = p.set.slice();
    else if (Array.isArray(p.add)) val = [...cur, ...p.add.filter(x => !cur.includes(x))];
    else if (Array.isArray(p.drop)) val = cur.filter(x => !p.drop.includes(x));
    else { console.log(`!! ${p.id}.${p.field} 是数组，补丁要用 set / add / drop`); process.exit(1); }
  } else {
    const cs = String(cur == null ? '' : cur);
    if (p.set != null) val = String(p.set);
    else {
      const n = cs.split(p.old).length - 1;
      if (n !== 1) { console.log(`!! ${p.id}.${p.field} 里旧文出现 ${n} 次（要求恰好 1 次）: ${String(p.old).slice(0, 40)}…`); process.exit(1); }
      val = cs.replace(p.old, () => p.new);
    }
  }
  if (!want.has(p.id)) want.set(p.id, {});
  want.get(p.id)[p.field] = val;
}
// 文本层替换（字符串字段是单个双引号字符串字面量；数组字段是单行数组字面量）
function setStr(s, id, field, value) {
  const i = s.indexOf('id: "' + id + '"', s.indexOf('  TERMS: ['));   // 只在词条数组里找（目录表 GROUPS 的小节对象也有 id 字段）
  if (i < 0) throw new Error('文本里找不到词条 ' + id);
  const k = s.indexOf(field + ': "', i);
  if (k < 0) throw new Error(`${id} 的文本里找不到字段 ${field}`);
  const j = k + field.length + 2;
  if (s[j] !== '"') throw new Error(`${id}.${field} 起始引号定位不对`);
  let e = j + 1;
  while (e < s.length && s[e] !== '"') { if (s[e].charCodeAt(0) === 92) e++; e++; }
  return s.slice(0, j) + JSON.stringify(value) + s.slice(e + 1);
}
function setArr(s, id, field, value) {
  const i = s.indexOf('id: "' + id + '"', s.indexOf('  TERMS: ['));   // 只在词条数组里找（目录表 GROUPS 的小节对象也有 id 字段）
  if (i < 0) throw new Error('文本里找不到词条 ' + id);
  const k = s.indexOf(field + ': [', i);
  if (k < 0) throw new Error(`${id} 的文本里找不到数组字段 ${field}`);
  const o = k + field.length + 3, e = s.indexOf(']', o);
  if (s.slice(o, e).includes('[')) throw new Error(`${id}.${field} 不是单行扁平数组`);
  // 只在元素之间补空格（"," 之间），不动字符串内部的逗号；原方括号一并换掉
  return s.slice(0, k) + field + ': ' + JSON.stringify(value).replace(/","/g, '", "') + s.slice(e + 1);
}
let s = s0;
for (const [id, fields] of want) for (const [f, v] of Object.entries(fields)) s = Array.isArray(v) ? setArr(s, id, f, v) : setStr(s, id, f, v);
new vm.Script(s);
const T1 = load(s);
const bad = [];
if (T1.length !== T0.length) bad.push(`词条数变了 ${T0.length}→${T1.length}`);
for (const [id, fields] of want) { const t = T1.find(x => x.id === id); for (const [f, v] of Object.entries(fields)) if (JSON.stringify(t[f]) !== JSON.stringify(v)) bad.push(`${id}.${f} 落盘值与预期不符`); }
let changed = 0; T0.forEach((t, i) => { const u = T1[i]; for (const k of Object.keys(t)) if (JSON.stringify(t[k]) !== JSON.stringify(u[k])) { changed++; if (!(want.get(t.id) || {})[k]) bad.push(`${t.id}.${k} 被意外改动`); } });
if (bad.length) { console.log('!! 校验不符，未落盘:\n  ' + bad.join('\n  ')); process.exit(1); }
console.log(`${DRY ? '（--dry）' : ''}补丁 ${patches.length} 条，实际改动字段 ${changed} 个：` + [...want].map(([id, f]) => id + '.' + Object.keys(f).join('/')).join('  '));
if (!DRY) fs.writeFileSync(DATA, s);
