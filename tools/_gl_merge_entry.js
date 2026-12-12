// -*- coding: utf-8 -*-
// 术语字典合并工具：把词条 B 并入词条 A（同一概念两条 / 通用概念与其项目实现 两条 → 一条）
//
// 用法：
//   node tools/_gl_merge_entry.js --into <保留的 id> --from <并入的 id> --keep "一、官方口径,二、原理" --heading "六、xxx"
//          [--before "五、常见误区"]   把并入内容插在该节之前（缺省追加在正文末尾）；其后的节号顺延
//          [--brief-suffix "；……"]     给保留词条的摘要补半句
//          [--alias-extra "a,b"]       额外要加的别名
//          [--dry]                     只打印计划不落盘
//
// 做的事：① B 里 --keep 点名的节（按 <b>X、…</b> 切）作为一小节并入 A 的正文，B 的 SVG 不带过去；
//        ② B 的 refs 去重后并进 A；③ B 的本名与别名并进 A（与别的词条重名的跳过）；④ see / cases / ext 取并集；
//        ⑤ 全库其它词条 see 里的 B 改成 A；⑥ 删除 B。
// 落盘后自检：词条数恰好少 1、无空位、see 全部可达、并入的锚点都在，不符即回滚。
'use strict';
const fs = require('fs');
const path = require('path');
const vm = require('vm');
const repoRoot = path.resolve(__dirname, '..');
const DATA = path.join(repoRoot, 'docs/kb/glossary-data.js');
const argv = process.argv.slice(2);
const argOf = n => { const i = argv.indexOf(n); return i >= 0 && i + 1 < argv.length && !argv[i + 1].startsWith('--') ? argv[i + 1] : undefined; };
const INTO = argOf('--into'), FROM = argOf('--from');
const KEEP = (argOf('--keep') || '').split(',').map(s => s.trim()).filter(Boolean);
const HEADING = argOf('--heading') || '';
const BEFORE = argOf('--before');
const DRY = argv.includes('--dry');
if (!argv.includes('--normalize-refs') && (!INTO || !FROM || !KEEP.length || !HEADING)) { console.log(fs.readFileSync(__filename, 'utf8').split('\n').slice(2, 15).join('\n')); process.exit(2); }

const BS = String.fromCharCode(92);
function load(txt) { const sb = { window: {} }; vm.createContext(sb); vm.runInContext(txt, sb); return sb.window.GLOSSARY.TERMS; }
function skipStr(s, j) { const q = s[j]; j++; while (j < s.length && s[j] !== q) { if (s[j] === BS) j++; j++; } return j; }
function entrySpan(s, id) { // [起, 终)——逐个候选做括号配对并求值，只认求值结果正是该词条的那处
  const re = new RegExp('[{][ \\t\\r\\n]*id:[ \\t\\r\\n]*"' + id + '"', 'g');
  for (const f of [...s.matchAll(re)]) {
    const i = f.index; let d = 0, j = i;
    for (; j < s.length; j++) { const ch = s[j]; if (ch === '"') { j = skipStr(s, j); continue; } if (ch === '{') d++; else if (ch === '}') { d--; if (d === 0) break; } }
    try { const o = vm.runInNewContext('(' + s.slice(i, j + 1) + ')'); if (o && o.id === id && o.term && o.category && Array.isArray(o.refs || [])) return [i, j + 1]; } catch (e) { /* 下一个候选 */ }
  }
  throw new Error('找不到词条对象: ' + id);
}
// 对象体内各顶层字段的取值区间（按括号深度切分，字符串感知）：{ key: [起, 终) }
function fieldSpans(obj) {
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
const CN = '一二三四五六七八九十';
const num = n => n <= 10 ? CN[n - 1] : String(n);
function sections(detail) { // → [{title, text}]，以 <b>X、…</b> 切；SVG 与第一节的引子归入 {title:''}
  const re = /<b>([一二三四五六七八九十]+)、([^<]*)<\/b>/g;
  const marks = [...detail.matchAll(re)].map(m => ({ n: m.index, end: m.index + m[0].length, title: m[1] + '、' + m[2] }));
  const out = [];
  if (!marks.length) return [{ title: '', text: detail }];
  if (marks[0].n > 0) out.push({ title: '', text: detail.slice(0, marks[0].n) });
  marks.forEach((m, i) => out.push({ title: m.title, text: detail.slice(m.n, i + 1 < marks.length ? marks[i + 1].n : detail.length) }));
  return out;
}
const nameParts = t => { // 本名：括号前、括号里（按 / · & 切）
  const out = [];
  const m = /^([^（(]*)[（(]([^）)]*)[）)]/.exec(t.term || '');
  if (m) { if (m[1].trim()) out.push(m[1].trim()); for (const p of m[2].split(/[/·&]/)) { const x = p.trim(); if (x) out.push(x); } }
  else out.push(String(t.term || '').trim());
  return out.filter(x => x.length >= 2);
};
const lit = v => JSON.stringify(v, null, 2).replace(/\n/g, '\n    ');
// refs 用全书的写法序列化（键不加引号，一条锚点一个对象，没有的字段不写）
const serRefs = refs => '[\n' + refs.map(r => {
  const parts = [`file: ${JSON.stringify(r.file)}`];
  if (r.line != null) parts.push(`line: ${r.line}`);
  if (r.branch) parts.push(`branch: ${JSON.stringify(r.branch)}`);
  if (r.note) parts.push(`note: ${JSON.stringify(r.note)}`);
  if (r.has) parts.push(`has: ${JSON.stringify(r.has)}`);
  return '        { ' + parts.join(', ') + ' }';
}).join(',\n') + '\n      ]';

// --normalize-refs：把之前用带引号的键写进去的 refs 数组改回全书写法（校验：值一个不变，只改排版）
if (argv.includes('--normalize-refs')) {
  let out = fs.readFileSync(DATA, 'utf8');
  const before = load(out);
  let fixed = 0;
  for (const t of before) {
    const [i, e] = entrySpan(out, t.id);
    let obj = out.slice(i, e), sp = fieldSpans(obj);
    if (!sp.refs || !/"file"\s*:/.test(obj.slice(sp.refs[0], sp.refs[1]))) continue;
    const [a, b] = sp.refs;
    obj = obj.slice(0, a) + '\n        ' + serRefs(t.refs).replace(/\n/g, '\n      ') + obj.slice(b).replace(/^\s*/, '');
    out = out.slice(0, i) + obj + out.slice(e);
    fixed++;
  }
  new vm.Script(out);
  const after = load(out);
  const same = after.length === before.length && before.every((t, k) => JSON.stringify(t) === JSON.stringify(after[k]));
  console.log(`带引号键的 refs 数组 ${fixed} 处${same ? '，改回全书写法，值逐条不变' : '，!! 校验不符未落盘'}`);
  if (!same) process.exit(1);
  fs.writeFileSync(DATA, out);
  process.exit(0);
}

let src = fs.readFileSync(DATA, 'utf8');
const T = load(src);
const A = T.find(t => t.id === INTO), B = T.find(t => t.id === FROM);
if (!A || !B) { console.log(`词条不存在: ${!A ? INTO : FROM}`); process.exit(2); }
if (A.category !== B.category) console.log(`! 分类不同（${A.category} / ${B.category}），保留 ${INTO} 的分类`);
const secB = sections(B.detail || '');
const keepSecs = KEEP.includes('无') ? [] : KEEP.map(k => { const want = k === '(引子)' ? '' : k; const s = secB.find(x => x.title === want); if (!s) throw new Error(`--keep 的节在 ${FROM} 里找不到: ${k}（现有: ${secB.map(x => x.title || '(引子)').join(' | ')}）`); return s; });
// --keep "无" = 不带正文，只并锚点 / 别名 / 相关链接并重定向入链（保留词条已经写到这段内容时用）
const chunk = keepSecs.length ? '<br><br><b>' + HEADING + '</b><br>' + keepSecs.map(s => '<b>·' + s.title.replace(/^[一二三四五六七八九十]+、/, '') + '</b>' + s.text.replace(/^<\/?b>|<br\s*\/?>/g, '').trim()).join('<br>') : '';
let aDetail = String(A.detail || '');
let insAt = aDetail.length;
if (BEFORE && keepSecs.length) { const k = aDetail.indexOf('<b>' + BEFORE + '</b>'); if (k < 0) throw new Error('--before 的节在 ' + INTO + ' 里找不到: ' + BEFORE); insAt = k; }
if (BEFORE && keepSecs.length) { const head = aDetail.slice(0, insAt).replace(/(<br\s*\/?>)+$/, ''); aDetail = head + chunk + '<br><br>' + aDetail.slice(insAt); }
else aDetail = aDetail + chunk;
let n = 0;
aDetail = aDetail.replace(/<b>[一二三四五六七八九十]+、([^<]*)<\/b>/g, (m0, title) => { n++; return '<b>' + num(n) + '、' + title + '</b>'; });

const refKey = r => String(r.file).replace(/\\/g, '/') + ':' + r.line;
const have = new Set((A.refs || []).map(refKey));
const addRefs = (B.refs || []).filter(r => !have.has(refKey(r)));
const names = new Map(); // 小写名字 -> 占用它的别的词条
for (const t of T) if (t.id !== INTO && t.id !== FROM) for (const x of [...nameParts(t), ...(t.aliases || [])]) names.set(x.toLowerCase(), t.id);
const newAliases = [...new Set([...nameParts(B), ...(B.aliases || [])])].filter(x => !names.has(x.toLowerCase()) && !(A.aliases || []).some(y => y.toLowerCase() === x.toLowerCase()));
const extra = (argOf('--alias-extra') || '').split(',').map(s => s.trim()).filter(Boolean).filter(x => !names.has(x.toLowerCase()) && !newAliases.some(y => y.toLowerCase() === x.toLowerCase()));
const seeA = [...new Set([...(A.see || []), ...(B.see || [])])].filter(id => id !== INTO && id !== FROM);
const caseKey = c => c.ver + '|' + (c.note || '');
const haveC = new Set((A.cases || []).map(caseKey));
const addCases = (B.cases || []).filter(c => !haveC.has(caseKey(c)));
const addExt = Object.fromEntries(Object.entries(B.ext || {}).filter(([k]) => !(A.ext || {})[k]));

// 改写 A 的词条对象（按字段区间精确替换）
const [ai, ae] = entrySpan(src, INTO);
let aText = src.slice(ai, ae);
const setField = (field, value) => {
  const sp = fieldSpans(aText);
  const l = lit(value);
  if (sp[field]) { const [s, e] = sp[field]; aText = aText.slice(0, s) + ' ' + (field === 'refs' ? serRefs(value).replace(/\n/g, '\n      ') : l) + aText.slice(e).replace(/^\s*/, ''); }
  else { // 追加新字段：对象末尾本来就可能带合法的尾逗号，有就不再补
    const head = aText.replace(/\}\s*$/, '');
    aText = head + (/,\s*$/.test(head) ? '' : ',') + '\n    ' + field + ': ' + (field === 'refs' ? serRefs(value).replace(/\n/g, '\n      ') : l) + '\n  }';
  }
};
setField('detail', aDetail);
if (addRefs.length) setField('refs', [...(A.refs || []), ...addRefs].map(r => { const o = { file: r.file }; if (r.line != null) o.line = r.line; if (r.branch) o.branch = r.branch; o.note = r.note || ''; if (r.has) o.has = r.has; return o; }));
if (newAliases.length || extra.length) setField('aliases', [...(A.aliases || []), ...newAliases, ...extra]);
setField('see', seeA);
if (addCases.length) setField('cases', [...(A.cases || []), ...addCases]);
if (addExt && Object.keys(addExt).length) setField('ext', { ...(A.ext || {}), ...addExt });
if (argOf('--brief-suffix')) setField('brief', String(A.brief) + argOf('--brief-suffix'));

let out = src.slice(0, ai) + aText + src.slice(ae);
// 删除 B（连同其后的逗号）
const [bi, be] = entrySpan(out, FROM);
let rest = out.slice(be);
const mComma = /^\s*,/.exec(rest);
if (mComma) rest = rest.slice(mComma[0].length);
out = out.slice(0, bi).replace(/\n[ \t]*$/, '\n') + rest;
// 入链重定向
const repointed = [];
function loadOrExplain(txt, what) {
  try { return load(txt); }
  catch (e) {
    const m = /<anonymous>:(\d+)/.exec(e.stack || '');
    const L = m ? Number(m[1]) : 0;
    const lines = txt.split('\n');
    console.log(`!! 拼出的数据文件语法有误（${what}）: ${e.message.split('\n')[0]}  第 ${L} 行附近：`);
    for (let k = Math.max(0, L - 26); k < Math.min(lines.length, L + 2); k++) console.log(`  ${k + 1 > L ? '+' : ' '}${k + 1}: ${lines[k].slice(0, 150)}`);
    process.exit(1);
  }
}
for (const t of loadOrExplain(out, '删除并入词条之后')) {
  if (t.id === INTO || !(t.see || []).includes(FROM)) continue;
  const [si, se] = entrySpan(out, t.id);
  const st = out.slice(si, se), sp = fieldSpans(st);
  if (!sp.see) throw new Error(t.id + ' 找不到 see 字段');
  const ns = [...new Set(t.see.map(x => x === FROM ? INTO : x))];
  out = out.slice(0, si) + st.slice(0, sp.see[0]) + ' ' + lit(ns) + st.slice(sp.see[1]).replace(/^\s*/, '') + out.slice(se);
  repointed.push(t.id);
}
console.log(`并入内容: ${KEEP.length} 节 → 《${HEADING}》${BEFORE ? '（插在 ' + BEFORE + ' 之前）' : '（追加在末尾）'}`);
console.log(`并入后各节: ${sections(aDetail).map(s => s.title).filter(Boolean).join(' ')}`);
console.log(`新增锚点 ${addRefs.length} / 别名 ${newAliases.length + extra.length}（${[...newAliases, ...extra].join('、')}）/ 用例 ${addCases.length} / 外链 ${Object.keys(addExt).length}；入链重定向 ${repointed.length} 处（${repointed.join(' ')}）`);
const lost = secB.filter(s => s.title && !KEEP.includes(s.title));
console.log('未并入而丢弃的节: ' + (lost.map(s => s.title).join('、') || '（无）'));
if (DRY) { console.log('（--dry，未落盘）'); process.exit(0); }

fs.writeFileSync(DATA, out);
const T3 = load(out);
const holes = []; for (let i = 0; i < T3.length; i++) if (!(i in T3)) holes.push(i);
const ids = new Set(T3.map(t => t.id));
const badSee = []; T3.forEach(t => (t.see || []).forEach(s => { if (!ids.has(s)) badSee.push(t.id + '→' + s); }));
const A3 = T3.find(t => t.id === INTO);
const refsOk = A3 && addRefs.every(r => (A3.refs || []).some(x => refKey(x) === refKey(r)));
if (T3.length !== T.length - 1 || holes.length || ids.has(FROM) || badSee.length || !refsOk) {
  fs.writeFileSync(DATA, src);
  console.log(`!! 落盘后自检失败已回滚: 词条数 ${T.length}→${T3.length} 空位 ${holes.length} 悬空 see ${badSee.join(', ')} 锚点齐全 ${refsOk}`);
  process.exit(1);
}
console.log(`合并完成: ${FROM} → ${INTO}，词条 ${T.length} → ${T3.length}`);
