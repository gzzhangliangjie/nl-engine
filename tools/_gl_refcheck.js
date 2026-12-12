// -*- coding: utf-8 -*-
// 术语字典代码锚点体检：逐条打开 refs / 正文里引用的源文件，核对行号是否仍指向原内容
//
// 背景：主树源码常被并发会话修改 / 拆分（M-RF0 把 scene.cpp 从 18650 行拆成七个 TU），
// 旧词条里不带原文片段的锚点会静默失效（2026-12-11 实证：scene.cpp:6550 越界、:1483 指到别的行）。
//
// 用法：
//   node tools/_gl_refcheck.js                  全库体检：统计 + 可疑清单（附该行当前原文，便于人工复核）
//   node tools/_gl_refcheck.js --id a,b         只查指定词条
//   node tools/_gl_refcheck.js --archaeology    对可疑锚点做 git 考古：取锚点写入时那一行的原文，到当前源码里重新定位，给出建议
//   node tools/_gl_refcheck.js --fix            自动修复：带片段的漂移（DRIFT）+ 考古唯一命中（需同时给 --archaeology）
//   node tools/_gl_refcheck.js --uncommitted    配合 --archaeology：只列「数据行尚未提交」的可疑项（即本轮新写 / 改过的词条）
//   node tools/_gl_refcheck.js --cites <dir>    借批次文件（<dir> 下 batch_*.json）的 cites（子代理写入时回查过的「文件:行号 → 原文片段」）给没片段的
//                                               锚点与正文引用做精确核对：片段仍在 ±3 行 = OK；片段在文件里唯一 = DRIFT / BDRIFT（--fix 自动改）；多处 = AMBIG
//   node tools/_gl_refcheck.js --apply <list>   按人工确认清单落修改：<list> 每行「词条id<TAB>文件路径:旧行号<TAB>文件路径:新行号[<TAB>body]」，
//                                               改 refs 行号（跨文件则连 file 一起改）并补上该行原文片段；同词条正文里的「文件名:旧行号」一并改；
//                                               第 4 列写 body = 这一行只出现在正文里、没有对应锚点
//   node tools/_gl_refcheck.js --tsv <out.tsv>  全部明细另存 TSV；--verbose 把 OK 的也打印出来
//
// 判定（refs）：
//   OK        带原文片段：line±3 行内找到片段
//   OK?       不带片段：note 里的标识符在 line±12 行内出现（启发式，不是证明）
//   RANGE     行号超出文件当前长度（确定失效）
//   NOFILE    文件不存在
//   DRIFT     带片段但 line±3 没有，片段在文件里唯一 → 给出新行号（--fix 自动改）
//   AMBIG     带片段，片段在文件里多处出现，无法唯一定位
//   LOST      带片段，文件里已找不到
//   SUSPECT   不带片段，note 标识符在 ±12 行内都没出现
//   UNKNOWN   不带片段，note 里没有可核对的标识符
// 判定（正文里的「文件名:行号」）：同词条有同文件同行号的 ref 时沿用其判定；否则用引用前文里的标识符做启发式
//   （OK? / CHECK / UNKNOWN），外加 RANGE / NOFILE；文件名解析不到路径的记 UNRESOLVED（只计数）。
// 退出码：存在 RANGE / NOFILE / LOST（确定失效）时为 1，其余为 0。
'use strict';
const fs = require('fs');
const path = require('path');
const vm = require('vm');
const cp = require('child_process');

const repoRoot = path.resolve(__dirname, '..');
const DATA_REL = 'docs/kb/glossary-data.js';
const DATA = path.join(repoRoot, DATA_REL);

const argv = process.argv.slice(2);
function argOf(name) { const i = argv.indexOf(name); if (i >= 0 && i + 1 < argv.length && !argv[i + 1].startsWith('--')) return argv[i + 1]; return undefined; }
const FIX = argv.includes('--fix');
const ARCH = argv.includes('--archaeology');
const UNCOMMITTED = argv.includes('--uncommitted');
const APPLY = argOf('--apply');
const CITES = argOf('--cites'); // 批次文件或其所在目录：借里面的 cites（文件:行号 → 原文片段）给没片段的锚点 / 正文引用做精确核对
if (APPLY && FIX) { console.log('--apply 与 --fix 不能同时用'); process.exit(2); }
const VERBOSE = argv.includes('--verbose');
const ONLY = new Set((argOf('--id') || '').split(',').filter(Boolean));
const TSV = argOf('--tsv');
const HAS_ERR = argv.includes('-h') || argv.includes('--help');
if (HAS_ERR) { console.log(fs.readFileSync(__filename, 'utf8').split('\n').slice(1, 30).join('\n')); process.exit(0); }

function loadTerms(text) {
  const sb = { window: {} };
  vm.createContext(sb);
  vm.runInContext(text, sb);
  return sb.window.GLOSSARY.TERMS;
}
let src = fs.readFileSync(DATA, 'utf8');
const lineStarts = [0];
for (let i = 0; i < src.length; i++) if (src[i] === '\n') lineStarts.push(i + 1);
function lineNoAt(off) {
  let lo = 0, hi = lineStarts.length - 1;
  while (lo < hi) { const mid = (lo + hi + 1) >> 1; if (lineStarts[mid] <= off) lo = mid; else hi = mid - 1; }
  return lo + 1;
}

// ---------- 源文件读取与文件名索引 ----------
const fileCache = new Map();
function linesOf(abs) {
  if (!fileCache.has(abs)) { let v = null; try { v = fs.readFileSync(abs, 'utf8').split('\n'); } catch (e) { v = null; } fileCache.set(abs, v); }
  return fileCache.get(abs);
}
function norm(f) { return String(f || '').replace(/\\/g, '/'); }
function clip(s, n) { s = String(s == null ? '' : s).trim(); return s.length > n ? s.slice(0, n) + '…' : s; }

let G = (() => { const sb = { window: {} }; vm.createContext(sb); vm.runInContext(src, sb); return sb.window.GLOSSARY; })();
const EXT_ROOT = { UE: G.UE_ROOT, UESHADER: G.UE_SHADER_ROOT, BEVY: G.BEVY_ROOT, CARROT: G.CARROT_ROOT };
const REPO_DIRS = ['renderer', 'core', 'viewer', 'modules', 'scripts', 'tools', 'docs', 'thirdparty/nvrhi/include'];
const EXT_DIRS = {
  UE: ['Runtime/Renderer/Private', 'Runtime/RHI', 'Runtime/RenderCore', 'Runtime/D3D12RHI', 'Runtime/VulkanRHI'],
  UESHADER: ['Private', 'Public'],
  BEVY: ['crates/bevy_pbr/src', 'crates/bevy_solari/src', 'crates/bevy_render/src'],
  CARROT: ['engine/engine/render', 'engine/resources/shaders'],
};
const EXT_RE = /\.(cpp|hpp|h|c|cc|inl|slang|slangh|ush|usf|cs|vs|ps|hlsl|glsl|wgsl|wesl|py|bat|md|txt|json|js)$/i;
const baseIndex = new Map(); // 小写文件名 -> Set("repo:相对路径" | "UE:相对路径")
function indexDir(absDir, key, depth) {
  if (depth > 9) return;
  let ents = [];
  try { ents = fs.readdirSync(absDir, { withFileTypes: true }); } catch (e) { return; }
  for (const ent of ents) {
    if (ent.name === 'node_modules' || ent.name === '.git' || ent.name === 'build' || ent.name === 'thirdparty' || ent.name === 'glossary-data.js') continue;
    const p = path.join(absDir, ent.name);
    if (ent.isDirectory()) indexDir(p, key, depth + 1);
    else if (EXT_RE.test(ent.name) || ent.name === 'CMakeLists.txt') {
      const rel = norm(path.relative(key === 'repo' ? repoRoot : EXT_ROOT[key], p));
      const k = ent.name.toLowerCase();
      if (!baseIndex.has(k)) baseIndex.set(k, new Set());
      baseIndex.get(k).add(key + ':' + rel);
    }
  }
}
function buildIndex(needExt) {
  for (const d of REPO_DIRS) indexDir(path.join(repoRoot, d), 'repo', 0);
  if (fs.existsSync(path.join(repoRoot, 'CMakeLists.txt'))) { if (!baseIndex.has('cmakelists.txt')) baseIndex.set('cmakelists.txt', new Set()); baseIndex.get('cmakelists.txt').add('repo:CMakeLists.txt'); }
  if (!needExt) return;
  for (const k of Object.keys(EXT_DIRS)) { if (!EXT_ROOT[k]) continue; for (const d of EXT_DIRS[k]) indexDir(path.join(EXT_ROOT[k], d), k, 0); }
}
function absOf(disp) { const k = disp.slice(0, disp.indexOf(':')); const rel = disp.slice(disp.indexOf(':') + 1); return path.join(k === 'repo' ? repoRoot : EXT_ROOT[k], rel); }
const lsCache = new Map();
function gitFilesByBase(base) { // 索引目录之外（如 thirdparty 的其它头文件目录）靠 git 找路径
  if (lsCache.has(base)) return lsCache.get(base);
  let out = [];
  try { out = cp.execFileSync('git', ['ls-files', '--', '*' + base], { cwd: repoRoot, maxBuffer: 1 << 24 }).toString('utf8').split('\n').filter(Boolean).map(norm); } catch (e) { out = []; }
  lsCache.set(base, out);
  return out;
}
function resolveBase(base, entry) {
  // 大小写完全一致的优先（Carrot 的 Window.cpp / Camera.cpp 与本仓 core/src/window.cpp、camera.cpp 只差大小写），
  // 其次同词条 refs 里出现过的（不分大小写），再次索引里唯一的，最后问 git
  const refPaths = (entry.refs || []).map(r => norm(r.file));
  const exactRefs = refPaths.filter(f => path.basename(f) === base);
  if (exactRefs.length === 1) return 'repo:' + exactRefs[0];
  const cands = baseIndex.get(base.toLowerCase()) || new Set();
  const exact = [...cands].filter(c => path.basename(c) === base);
  if (exact.length === 1) return exact[0];
  { const cb = citeBase.get(base); if (exact.length === 0 && cb && cb.size === 1) return [...cb][0]; } // 批次记录里核对的那个文件（大小写一致且唯一）
  if (exact.length === 0) { const g = gitFilesByBase(base).filter(f => path.basename(f) === base); if (g.length === 1) return 'repo:' + g[0]; }
  const ciRefs = new Set(refPaths.filter(f => path.basename(f).toLowerCase() === base.toLowerCase()));
  if (ciRefs.size === 1) return 'repo:' + [...ciRefs][0];
  if (cands.size === 1) return [...cands][0];
  const g2 = gitFilesByBase(base).filter(f => path.basename(f).toLowerCase() === base.toLowerCase());
  if (g2.length === 1) return 'repo:' + g2[0];
  return null; // 歧义或找不到
}

// ---------- 核对 ----------
function tokensOf(text, minLen) {
  const out = [];
  for (const m of String(text || '').matchAll(/[A-Za-z_][A-Za-z0-9_]{3,}/g)) if (m[0].length >= minLen && !out.includes(m[0])) out.push(m[0]);
  for (const m of String(text || '').matchAll(/\b[A-Z]{3,}\b/g)) if (!out.includes(m[0])) out.push(m[0]);
  return out;
}
function nearHas(lines, line, tokens, win) {
  const lo = Math.max(0, line - 1 - win), hi = Math.min(lines.length, line + win);
  for (let i = lo; i < hi; i++) { const t = lines[i]; for (const k of tokens) if (t.includes(k)) return true; }
  return false;
}
function findHas(lines, has) {
  const hits = [];
  for (let i = 0; i < lines.length; i++) if (lines[i].includes(has)) hits.push(i + 1);
  return hits;
}
function checkLine(disp, line, has, noteTokens, winNoHas) {
  const lines = linesOf(absOf(disp));
  if (!lines) return { st: 'NOFILE', actual: '' };
  if (!(line >= 1) || line > lines.length) return { st: 'RANGE', actual: `(文件共 ${lines.length} 行)` };
  const actual = clip(lines[line - 1], 110);
  if (has) {
    if (nearHas(lines, line, [has], 3)) return { st: 'OK', actual };
    const hits = findHas(lines, has);
    if (hits.length === 1) return { st: 'DRIFT', actual, newLine: hits[0] };
    if (hits.length > 1) return { st: 'AMBIG', actual, hits: hits.slice(0, 4) };
    return { st: 'LOST', actual };
  }
  if (!noteTokens.length) return { st: 'UNKNOWN', actual };
  return nearHas(lines, line, noteTokens, winNoHas) ? { st: 'OK?', actual } : { st: 'SUSPECT', actual };
}

// ---------- 考古：锚点写入时的原文 → 当前源码里的位置 ----------
const blameCache = new Map(), showCache = new Map(), metaCache = new Map();
function blameAt(dataLine) {
  if (blameCache.has(dataLine)) return blameCache.get(dataLine);
  let v = null;
  try {
    const out = cp.execFileSync('git', ['blame', '-L', `${dataLine},${dataLine}`, '--porcelain', '--', DATA_REL], { cwd: repoRoot, maxBuffer: 1 << 26 }).toString('utf8');
    const m = /^([0-9a-f]{40})/.exec(out);
    v = m && !/^0+$/.test(m[1]) ? m[1] : null;
  } catch (e) { v = null; }
  blameCache.set(dataLine, v);
  return v;
}
function oldLines(commit, rel) {
  const k = commit + '|' + rel;
  if (showCache.has(k)) return showCache.get(k);
  let v = null;
  try { v = cp.execFileSync('git', ['show', `${commit}:${rel}`], { cwd: repoRoot, maxBuffer: 1 << 28 }).toString('utf8').split('\n'); } catch (e) { v = null; }
  showCache.set(k, v);
  return v;
}
function commitMeta(commit) {
  if (!metaCache.has(commit)) { let v = commit.slice(0, 8); try { v = cp.execFileSync('git', ['show', '-s', '--format=%h %ad', '--date=short', commit], { cwd: repoRoot }).toString('utf8').trim(); } catch (e) { /* 保持短哈希 */ } metaCache.set(commit, v); }
  return metaCache.get(commit);
}
let codeIndex = null; // 当前行文本(去空白) -> ["repo:相对路径:行号"]
function buildCodeIndex() {
  if (codeIndex) return codeIndex;
  codeIndex = new Map();
  for (const d of ['renderer/src', 'renderer/shaders', 'core', 'viewer', 'thirdparty/nvrhi/include']) {
    let ents = [];
    try { ents = fs.readdirSync(path.join(repoRoot, d), { withFileTypes: true }); } catch (e) { continue; }
    for (const ent of ents) {
      if (!ent.isFile() || !EXT_RE.test(ent.name)) continue;
      const lines = linesOf(path.join(repoRoot, d, ent.name));
      const key = 'repo:' + d + '/' + ent.name;
      for (let i = 0; i < lines.length; i++) {
        const t = lines[i].trim();
        if (t.length < 10) continue;
        if (!codeIndex.has(t)) codeIndex.set(t, []);
        const arr = codeIndex.get(t);
        if (arr.length < 6) arr.push(key + ':' + (i + 1));
      }
    }
  }
  return codeIndex;
}
// 按标识符找候选行：必须含最长的那个标识符，按命中标识符个数排序
function suggestByTokens(disp, line, tokens) {
  if (!tokens.length) return [];
  const lines = linesOf(absOf(disp));
  if (!lines) return [];
  const longest = tokens.reduce((a, b) => (b.length > a.length ? b : a));
  const out = [];
  for (let i = 0; i < lines.length; i++) {
    if (!lines[i].includes(longest)) continue;
    let n = 0;
    for (const k of tokens) if (lines[i].includes(k)) n++;
    out.push({ line: i + 1, n, dist: Math.abs(i + 1 - line) });
  }
  out.sort((a, b) => b.n - a.n || a.dist - b.dist);
  return out.slice(0, 5);
}

// ---------- 词条在数据文件里的文本区间（用于 --fix 与 git blame 取行号） ----------
function skipStr(s, j) { const q = s[j]; j++; while (j < s.length && s[j] !== q) { if (s[j] === '\\') j++; j++; } return j; }
function entrySpan(s, id) {
  // 同一个 id 可能在示例 / 模板文字里再出现一次（如 nanite、lumen）：逐个候选做括号配对并求值，只认求值结果正是该词条的那处
  const re = new RegExp('[{][ \\t\\r\\n]*id:[ \\t\\r\\n]*"' + id + '"', 'g');
  const found = [...s.matchAll(re)];
  if (!found.length) throw new Error(`词条 ${id} 的对象起始没找到`);
  const bad = [];
  for (const f of found) {
    const i = f.index;
    let d = 0, j = i;
    for (; j < s.length; j++) {
      const ch = s[j];
      if (ch === '"') { j = skipStr(s, j); continue; }
      if (ch === '{') d++;
      else if (ch === '}') { d--; if (d === 0) break; }
    }
    const text = s.slice(i, j + 1);
    try { const o = vm.runInNewContext('(' + text + ')'); if (o && typeof o === 'object' && o.id === id && o.term && o.category && Array.isArray(o.refs || [])) return [i, j + 1]; } catch (e) { /* 不是对象字面量，看下一个候选 */ }
    bad.push(i);
  }
  throw new Error(`词条 ${id} 的对象起始匹配到 ${found.length} 处，但没有一处求值出该词条`);
}
function entryParts(s, id, expectRefs) {
  const [i, end] = entrySpan(s, id);
  const t = s.slice(i, end);
  const m = /\brefs\s*:\s*\[/.exec(t);
  const parts = { i, end, refObjs: [] };
  if (!m) return parts;
  const open = m.index + m[0].length - 1;
  let d = 0, close = -1;
  for (let j = open; j < t.length && close < 0; j++) {
    const ch = t[j];
    if (ch === '"') { j = skipStr(t, j); continue; }
    if (ch === '[') d++;
    else if (ch === ']') { d--; if (d === 0) close = j; }
  }
  if (close < 0) throw new Error(`词条 ${id} 的 refs 数组括号不配对`);
  parts.refsOpen = open; parts.refsClose = close;
  let od = 0, objStart = -1;
  for (let j = open + 1; j < close; j++) {
    const ch = t[j];
    if (ch === '"') { j = skipStr(t, j); continue; }
    if (ch === '{') { if (od === 0) objStart = j; od++; }
    else if (ch === '}') { od--; if (od === 0) parts.refObjs.push({ s: objStart, e: j + 1 }); }
  }
  if (parts.refObjs.length !== expectRefs) throw new Error(`词条 ${id} 的 refs 对象数(${parts.refObjs.length}) ≠ 解析出的 refs 条数(${expectRefs})`);
  return parts;
}
function evalSpan(text, id) {
  const o = vm.runInNewContext('(' + text + ')');
  if (!o || o.id !== id) throw new Error(`词条 ${id} 的文本区间求值结果不对`);
  return o;
}

// ---------- 主流程 ----------
buildIndex(true);
const terms0 = loadTerms(src);
const terms = ONLY.size ? terms0.filter(t => ONLY.has(t.id)) : terms0;
const rows = []; // { id, kind, st, disp, line, note, actual, newLine, newDisp, sug, dataLine, off, base }
const CITE_RE = /([A-Za-z_][A-Za-z0-9_\-]*\.[A-Za-z0-9]+):(\d+)(?:-(\d+))?/g;
const BAD_HARD = new Set(['RANGE', 'NOFILE', 'LOST']);

// 批次 cites：子代理写入时逐条回查过的「文件:行号 → 原文片段」，当作没片段的锚点 / 正文引用的片段库
const citeMap = new Map(); // "文件:行号" -> [片段…]
const citeBase = new Map(); // 文件名（大小写敏感） -> Set(完整路径)
if (CITES) {
  let files = [];
  try {
    if (fs.statSync(CITES).isDirectory()) files = fs.readdirSync(CITES).filter(f => /^batch_.*\.json$/.test(f)).sort().map(f => path.join(CITES, f));
    else files = CITES.split(',');
  } catch (e) { console.log('--cites 路径不存在: ' + CITES); process.exit(2); }
  for (const f of files) {
    let b;
    try { b = JSON.parse(fs.readFileSync(f, 'utf8')); } catch (e) { continue; }
    for (const c of (b.cites || [])) {
      if (!c || c.line == null || !c.has) continue;
      const disp = /^(UE|UESHADER|BEVY|CARROT):/.test(c.file) ? norm(c.file) : 'repo:' + norm(c.file);
      const k = disp + ':' + c.line;
      if (!citeMap.has(k)) citeMap.set(k, []);
      const arr = citeMap.get(k);
      if (!arr.includes(String(c.has))) arr.push(String(c.has));
      // 文件名（大小写敏感）→ 出现过的完整路径：正文里只写文件名时用来解析到批次当时核对的那个文件
      const bn = path.basename(disp);
      if (!citeBase.has(bn)) citeBase.set(bn, new Set());
      citeBase.get(bn).add(disp);
    }
  }
}
function citeCheck(disp, line) {
  const hs = citeMap.get(disp + ':' + line);
  if (!hs || !hs.length) return null;
  const lines = linesOf(absOf(disp));
  if (!lines) return null;
  let amb = null;
  for (const h of hs) {
    if (nearHas(lines, line, [h], 3)) return { st: 'OKC', has: h };
    const hits = findHas(lines, h);
    if (hits.length === 1) return { st: 'DRIFT', has: h, newLine: hits[0] };
    if (hits.length > 1 && !amb) amb = { st: 'AMBIG', has: h, hits: hits.slice(0, 4) };
  }
  return amb || { st: 'LOST', has: hs[0] };
}

for (const t of terms) {
  const refStatus = new Map(); // "repo:路径:行号" -> 最差判定
  (t.refs || []).forEach((r, idx) => {
    if (r.branch) return;
    const rel = norm(r.file);
    if (!EXT_RE.test(rel) && path.basename(rel) !== 'CMakeLists.txt') return;
    if (r.line == null) return;
    const disp = 'repo:' + rel;
    const res = checkLine(disp, Number(r.line), r.has ? String(r.has).trim() : '', tokensOf(r.note, 4), 12);
    const row = { id: t.id, kind: 'ref', idx, st: res.st, disp, line: Number(r.line), note: r.note || '', has: r.has || '', actual: res.actual, newLine: res.newLine, hits: res.hits, dataLine: null };
    if (!r.has && CITES) { // 没片段的锚点：借批次 cites 的片段做精确核对（有记录就以它为准）
      const cc = citeCheck(disp, row.line);
      if (cc) { row.st = cc.st === 'OKC' ? 'OK' : cc.st; row.newLine = cc.newLine || row.newLine; row.hits = cc.hits || row.hits; row.viaCite = cc.has; }
    }
    rows.push(row);
    const k = disp + ':' + r.line;
    const prev = refStatus.get(k);
    if (!prev || BAD_HARD.has(row.st) || row.st === 'DRIFT') refStatus.set(k, row.st);
  });
  // 正文引用
  const texts = [['detail', t.detail || ''], ['plain', t.plain || ''], ['brief', t.brief || '']];
  (t.flow || []).forEach((f, i) => { texts.push(['flow' + i, (f && f.d) || '']); });
  for (const [field, text] of texts) {
    CITE_RE.lastIndex = 0;
    let m;
    while ((m = CITE_RE.exec(text))) {
      const base = m[1], line = Number(m[2]), endl = m[3] ? Number(m[3]) : null;
      let disp = resolveBase(base, t);
      let cc = null;
      if (!disp && CITES) { // 文件名有歧义（bevy 有很多 mod.rs / mesh.rs）：批次记录里哪个同名文件恰好有这一行、且片段对得上，就是它
        const ok = [];
        for (const alt of (citeBase.get(base) || [])) { const c2 = citeCheck(alt, line); if (c2 && c2.st === 'OKC') ok.push([alt, c2]); }
        if (ok.length === 1) { disp = ok[0][0]; cc = ok[0][1]; }
      }
      if (!disp) { rows.push({ id: t.id, kind: 'body', st: 'UNRESOLVED', disp: base, line, note: field, actual: '', base, off: m.index, field }); continue; }
      if (!cc && CITES) cc = citeCheck(disp, line); // 批次里有这一行的片段记录 → 以它为准
      if (!cc && CITES) { // 解析到的文件在批次记录里没有这一行：同名（大小写一致）的别的文件有记录就以它为准（d3d12.h、Window.cpp 这类同名文件）
        for (const alt of (citeBase.get(base) || [])) { if (alt === disp) continue; const c2 = citeCheck(alt, line); if (c2) { disp = alt; cc = c2; break; } }
      }
      const lines = linesOf(absOf(disp));
      const here = lines && lines[line - 1] != null ? clip(lines[line - 1], 110) : '';
      let res;
      const st0 = refStatus.get(disp + ':' + line);
      if (cc) res = { st: cc.st === 'OKC' ? 'OK' : (cc.st === 'DRIFT' ? 'BDRIFT' : cc.st), actual: here, newLine: cc.newLine, hits: cc.hits, has: cc.has };
      else if (st0) res = { st: st0, actual: here, newLine: rows.find(x => x.kind === 'ref' && x.id === t.id && x.disp === disp && x.line === line && x.newLine)?.newLine };
      else if (!lines) res = { st: 'NOFILE', actual: '' };
      else if (line > lines.length || (endl && endl > lines.length)) res = { st: 'RANGE', actual: `(文件共 ${lines.length} 行)` };
      else {
        const pre = text.slice(Math.max(0, m.index - 110), m.index).replace(/<[^>]+>/g, ' ');
        const toks = tokensOf(pre, 5).filter(k => k.toLowerCase() !== path.basename(base, path.extname(base)).toLowerCase());
        res = toks.length ? (nearHas(lines, line, toks, 15) ? { st: 'OK?', actual: clip(lines[line - 1], 110) } : { st: 'CHECK', actual: clip(lines[line - 1], 110) }) : { st: 'UNKNOWN', actual: clip(lines[line - 1], 110) };
      }
      rows.push({ id: t.id, kind: 'body', st: res.st, disp, line, note: `${field}: ${m[0]}`, actual: res.actual, base, off: m.index, field, newLine: res.newLine, hits: res.hits, has: res.has || '' });
    }
  }
}

// ---------- 考古 ----------
function archaeologize(row) {
  row.sug = [];
  if (row.kind !== 'ref' && !(row.kind === 'body' && row.st === 'CHECK')) return;
  if (!['RANGE', 'SUSPECT', 'UNKNOWN', 'CHECK', 'LOST'].includes(row.st)) return;
  if (!row.disp.startsWith('repo:')) return;
  const rel = row.disp.slice(5);
  // 取这条引用在数据文件里的行号
  if (row.dataLine == null) {
    try {
      const parts = entryParts(src, row.id, (terms0.find(x => x.id === row.id).refs || []).length);
      let off = -1;
      if (row.kind === 'ref') off = parts.i + parts.refObjs[row.idx].s;
      else {
        const t = terms0.find(x => x.id === row.id);
        const hay = JSON.stringify(row.field.startsWith('flow') ? (t.flow[Number(row.field.slice(4))] || {}).d : t[row.field]);
        const at = hay.indexOf(String(row.note).split(': ')[1]); // 仅近似；够用即可
        off = parts.i + Math.max(0, at);
      }
      row.dataLine = lineNoAt(off);
    } catch (e) { row.dataLine = null; }
  }
  const commit = row.dataLine ? blameAt(row.dataLine) : null;
  row.commit = commit || null;
  let oldText = '';
  if (commit) {
    const ol = oldLines(commit, rel);
    if (ol && row.line >= 1 && row.line <= ol.length) oldText = ol[row.line - 1].trim();
  }
  if (oldText.length >= 10) {
    row.oldText = clip(oldText, 100);
    const cur = linesOf(absOf(row.disp));
    const same = cur ? findHas(cur, oldText) : [];
    const key = 'repo:' + rel;
    const moved = (buildCodeIndex().get(oldText) || []).filter(x => !x.startsWith(key + ':'));
    const all = same.map(l => ({ disp: row.disp, line: l })).concat(moved.map(x => ({ disp: x.slice(0, x.lastIndexOf(':')), line: Number(x.slice(x.lastIndexOf(':') + 1)) })));
    row.sug = all.slice(0, 5);
    row.sugBy = commit;
  } else if (row.kind === 'ref') {
    // 未提交（本轮新写）或原文太短：按备注标识符找候选
    const toks = tokensOf(row.note, 4);
    row.sug = suggestByTokens(row.disp, row.line, toks).map(c => ({ disp: row.disp, line: c.line, weak: true, n: c.n }));
    row.sugBy = null;
  }
  // 每个候选附上该行当前原文，便于人工判断
  for (const s of row.sug) { const L = linesOf(absOf(s.disp)); s.txt = L && L[s.line - 1] != null ? clip(L[s.line - 1], 110) : ''; }
}

// ---------- 落修改（自动 --fix / 人工清单 --apply 共用同一套带校验的改写） ----------
function autoPlan() {
  const plan = new Map(); // id -> [{row, newDisp, newLine, newHas}]
  for (const r of rows) {
    if (r.kind !== 'ref') continue;
    let f = null;
    if (r.st === 'DRIFT' && r.newLine) f = { row: r, newDisp: r.disp, newLine: r.newLine, newHas: r.has };
    else if (ARCH && r.sug && r.sug.length === 1 && r.oldText && r.oldText.length >= 12 && !r.sug[0].weak) {
      // 考古唯一命中：备注里有标识符的，要求标识符出现在新位置 ±6 行内；没有标识符的，要求原文足够具体
      const s = r.sug[0];
      if (s.disp !== r.disp || s.line !== r.line) {
        const toks = tokensOf(r.note, 4);
        const L = linesOf(absOf(s.disp));
        const trusted = toks.length ? (L && nearHas(L, s.line, toks, 6)) : r.oldText.length >= 25;
        if (trusted) f = { row: r, newDisp: s.disp, newLine: s.line, newHas: r.oldText.replace(/…$/, '') };
        else r.whyNot = toks.length ? '备注标识符不在建议位置附近' : '写入时原文太短、不够具体';
      }
    }
    if (f) plan.set(r.id, (plan.get(r.id) || []).concat([f]));
  }
  // 正文引用：批次 cites 精确重定位得到的漂移（同词条同文件同旧行已有锚点要改的，正文随锚点一起改，不重复计）
  for (const r of rows) {
    if (r.kind !== 'body' || r.st !== 'BDRIFT' || !r.newLine) continue;
    const covered = (plan.get(r.id) || []).some(f => f.row.idx >= 0 && f.row.disp === r.disp && f.row.line === r.line);
    if (covered) continue;
    plan.set(r.id, (plan.get(r.id) || []).concat([{ row: { kind: 'body', idx: -1, disp: r.disp, line: r.line }, newDisp: r.disp, newLine: r.newLine, newHas: r.has || '' }]));
  }
  return plan;
}
function readApplyList(file) {
  const plan = new Map();
  for (const raw of fs.readFileSync(file, 'utf8').split('\n')) {
    const line = raw.trim();
    if (!line || line.startsWith('#')) continue;
    const c = line.split('\t').map(x => x.trim());
    if (c.length < 3) { console.log('清单行不足 3 列，跳过: ' + line); continue; }
    const [id, o, n] = c;
    const bodyOnly = (c[3] || '').toLowerCase() === 'body'; // 第 4 列写 body = 只改正文里的这条引用
    const oi = o.lastIndexOf(':'), ni = n.lastIndexOf(':');
    // 清单里不带 repo: / UE: 这类前缀的路径，按仓库相对路径理解
    const oldDisp = o.slice(0, oi), oldLine = Number(o.slice(oi + 1)), newDisp = n.slice(0, ni), newLine = Number(n.slice(ni + 1));
    const pref = /^(repo|UE|UESHADER|BEVY|CARROT):/.test(oldDisp) ? '' : 'repo:';
    const oDisp = pref + oldDisp, nDisp = (/^(repo|UE|UESHADER|BEVY|CARROT):/.test(newDisp) ? '' : 'repo:') + newDisp;
    const entry = terms0.find(x => x.id === id);
    let idx = -1;
    if (!bodyOnly) {
      idx = entry ? (entry.refs || []).findIndex(r => 'repo:' + norm(r.file) === oDisp && Number(r.line) === oldLine) : -1;
      if (idx < 0) { console.log(`清单项对不上现有锚点，跳过: ${id} ${o}`); continue; }
    } else if (!entry) { console.log(`清单项的词条不存在，跳过: ${id}`); continue; }
    const L = linesOf(absOf(nDisp));
    if (!L || newLine < 1 || newLine > L.length) { console.log(`清单项的新行号越界，跳过: ${id} ${n}`); continue; }
    // 原文片段：新行本身够长就用新行，否则取 ±2 行内最长的那行
    let best = (L[newLine - 1] || '').trim();
    if (best.length < 12) { for (let d = -2; d <= 2; d++) { const t = (L[newLine - 1 + d] || '').trim(); if (t.length > best.length) best = t; } }
    // 原文片段必须保持逐字（引号不能删，否则片段与源码对不上、会被自己判成丢失）；只去掉省略号
    const row = { kind: bodyOnly ? 'body' : 'ref', idx, disp: oDisp, line: oldLine };
    if (!plan.has(id)) plan.set(id, []);
    plan.get(id).push({ row, newDisp: nDisp, newLine, newHas: best.replace(/…/g, '').slice(0, 70) });
  }
  return plan;
}
function applyPlan(plan) {
  let applied = 0, bodyHits = 0, appliedBody = 0;
  const appliedLog = [], skippedMoves = [], failedLog = [], missingMoves = [];
  applyPlan.log = appliedLog; applyPlan.bodyHits = () => bodyHits; applyPlan.skipped = skippedMoves; applyPlan.bodyOnly = () => appliedBody;
  for (const [id, fixes] of plan) {
    const entry = terms0.find(x => x.id === id);
    try {
      const parts = entryParts(src, id, entry.refs.length);
      const t = src.slice(parts.i, parts.end);
      const edits = []; // 相对词条文本的 [s, e, 替换文本]
      const moves = new Map(); // 「旧文件名:旧行 -> 新文件名:新行」，用于同步改正文（按 key 去重）
      for (const f of fixes) {
        f.key = f.row.disp + ':' + f.row.line;
        moves.set(f.key, { disp: f.row.disp, line: f.row.line, newDisp: f.newDisp, newLine: f.newLine });
        if (f.row.idx < 0) continue; // 只改正文引用的项（没有对应锚点要改）
        const ob = t.slice(parts.refObjs[f.row.idx].s, parts.refObjs[f.row.idx].e);
        let nt = ob;
        // 键名带不带引号都认（"line": 159 与 line: 159 两种写法都出现在数据文件的历史里）
        if ((nt.match(/line"?\s*:/g) || []).length !== 1) throw new Error(`refs[${f.row.idx}] 的 line: 字段不是恰好一个`);
        nt = nt.replace(/(line"?\s*:\s*)\d+/, (m0, p1) => p1 + f.newLine);
        if (f.newDisp !== f.row.disp) {
          const rel = f.newDisp.slice(5);
          if ((nt.match(/file"?\s*:/g) || []).length !== 1) throw new Error(`refs[${f.row.idx}] 的 file: 字段不是恰好一个`);
          nt = nt.replace(/(file"?\s*:\s*)"[^"]*"/, (m0, p1) => p1 + '"' + rel + '"');
        }
        if (!/\bhas"?\s*:/.test(nt) && f.newHas) {
          const body = nt.replace(/\}\s*$/, '').replace(/,\s*$/, '');
          nt = body + ',\n          has: ' + JSON.stringify(String(f.newHas).slice(0, 70)) + '\n        }';
        }
        if (nt !== ob) edits.push([parts.refObjs[f.row.idx].s, parts.refObjs[f.row.idx].e, nt]);
      }
      // 正文里的「文件名:旧行」同步改（只在 refs 数组之外的文本上替换）。同一文件名在本词条必须只对应一个路径：
      // 锚点里同名不同路径、或正文里同名引用解析到了别的路径，都不改（避免改错文件）。
      // 多条映射落在同一段文本上时必须接力替换：各自基于原文算好再落盘会互相覆盖，只剩最后一条生效。
      const segs = [];
      let cursor = 0;
      for (const ob of parts.refObjs) { segs.push([cursor, ob.s]); cursor = ob.e; }
      segs.push([cursor, t.length]);
      const segTexts = segs.map(([a, b]) => t.slice(a, b));
      const moveHits = new Map(); // moves 的 key -> 正文里实际替换了几处
      for (const [key, mv] of moves) {
        const oldBase = path.basename(mv.disp), newBase = path.basename(mv.newDisp);
        const sameName = new Set((entry.refs || []).map(r => norm(r.file)).filter(f => f.toLowerCase().endsWith('/' + oldBase.toLowerCase()) || f.toLowerCase() === oldBase.toLowerCase()));
        const conflict = sameName.size > 1 || rows.some(x => x.id === id && x.kind === 'body' && x.base && x.base.toLowerCase() === oldBase.toLowerCase() && x.disp !== mv.disp);
        if (conflict) { skippedMoves.push(`${id} ${oldBase}:${mv.line}（同名文件指向多个路径）`); continue; }
        const re = new RegExp('(?<![A-Za-z0-9_.\\\\-])' + oldBase.replace(/[.*+?^${}()|[\]\\]/g, '\\$&') + ':' + mv.line + '(?![0-9-])', 'g');
        let hit = 0;
        for (let k = 0; k < segTexts.length; k++) {
          const n0 = (segTexts[k].match(re) || []).length;
          if (!n0) continue;
          segTexts[k] = segTexts[k].replace(re, newBase + ':' + mv.newLine);
          hit += n0;
        }
        moveHits.set(key, hit);
        bodyHits += hit;
      }
      for (let k = 0; k < segTexts.length; k++) if (segTexts[k] !== t.slice(segs[k][0], segs[k][1])) edits.push([segs[k][0], segs[k][1], segTexts[k]]);
      if (!edits.length) continue;
      edits.sort((x, y) => y[0] - x[0]);
      let nt = t;
      for (const [a, b, rep] of edits) nt = nt.slice(0, a) + rep + nt.slice(b);
      const o = evalSpan(nt, id);
      if (o.refs.length !== entry.refs.length) throw new Error('改后 refs 条数变了');
      for (const f of fixes) if (f.row.idx >= 0 && String(o.refs[f.row.idx].line) !== String(f.newLine)) throw new Error(`改后 refs[${f.row.idx}] 行号不是 ${f.newLine}`);
      src = src.slice(0, parts.i) + nt + src.slice(parts.end);
      for (const f of fixes) {
        if (f.row.idx >= 0) { applied++; f.row.applied = `${f.newDisp}:${f.newLine}`; }
        else if (moveHits.get(f.key) > 0) appliedBody++;
        else { missingMoves.push(`${id} ${path.basename(f.row.disp)}:${f.row.line}（正文里没找到这个写法的引用，未改）`); continue; }
        appliedLog.push(`${id}  ${f.row.disp.replace('repo:renderer/src/', '')}:${f.row.line} → ${f.newDisp.replace('repo:renderer/src/', '')}:${f.newLine}${f.row.idx < 0 ? '（正文引用）' : ''}${f.newDisp !== f.row.disp ? '（跨文件）' : ''}`);
      }
    } catch (e) { for (const f of fixes) { f.row.applyErr = e.message; failedLog.push(`${id}  ${f.row.disp.replace('repo:renderer/src/', '')}:${f.row.line} — ${e.message}`); } }
  }
  applyPlan.failed = failedLog; applyPlan.missing = missingMoves;
  if (applied || appliedBody) {
    fs.writeFileSync(DATA, src);
    const T2 = loadTerms(src);
    const holes = []; for (let i = 0; i < T2.length; i++) if (!(i in T2)) holes.push(i);
    if (T2.length !== terms0.length || holes.length || T2.some((x, i) => x.id !== terms0[i].id)) throw new Error(`落盘后自检失败：词条数 ${terms0.length} -> ${T2.length}，空位 ${holes.length}`);
  }
  return applied;
}

const SUSP = ['RANGE', 'NOFILE', 'LOST', 'DRIFT', 'BDRIFT', 'AMBIG', 'SUSPECT', 'CHECK', 'UNKNOWN'];
if (ARCH) for (const r of rows) archaeologize(r);
const plan = APPLY ? readApplyList(APPLY) : (FIX ? autoPlan() : null);
const applied = plan ? applyPlan(plan) : 0;

// ---------- 报告 ----------
function count(kind) { const c = {}; for (const r of rows) if (r.kind === kind) c[r.st] = (c[r.st] || 0) + 1; return c; }
const refC = count('ref'), bodyC = count('body');
const withHas = rows.filter(r => r.kind === 'ref' && r.has).length;
console.log(`词条 ${terms.length} / ${terms0.length} | refs 带行号 ${rows.filter(r => r.kind === 'ref').length}（带原文片段 ${withHas} / 不带 ${rows.filter(r => r.kind === 'ref').length - withHas}）| 正文引用 ${rows.filter(r => r.kind === 'body').length}`);
console.log('refs : ' + Object.entries(refC).sort((a, b) => b[1] - a[1]).map(([k, v]) => `${k} ${v}`).join(' | '));
console.log('正文 : ' + Object.entries(bodyC).sort((a, b) => b[1] - a[1]).map(([k, v]) => `${k} ${v}`).join(' | '));
if (plan && (applied || applyPlan.bodyOnly())) {
  console.log(`已修改 ${applied} 处锚点 + ${applyPlan.bodyOnly()} 处仅正文引用（${APPLY ? '按人工清单' : '自动：片段能唯一定位的漂移'}；随锚点同步改写的正文「文件名:旧行号」另计 ${applyPlan.bodyHits()} 处）`);
  if (APPLY || VERBOSE) for (const l of applyPlan.log) console.log('  ' + l);
}
if (plan) { // 没改任何东西也要把失败 / 跳过 / 没匹配上 的报出来
  for (const l of applyPlan.skipped) console.log('  正文未同步（请人工核对）: ' + l);
  for (const l of applyPlan.failed) console.log('  落改失败: ' + l);
  for (const l of applyPlan.missing) console.log('  ' + l);
}
if (plan && (applied || applyPlan.bodyOnly())) console.log('（上面的统计与下面的明细是落改之前的体检结果；重跑一次即可看到修复后的状态）');
for (const r of rows.filter(x => x.whyNot)) console.log(`  自动修复跳过 ${r.id} ${r.disp}:${r.line} — ${r.whyNot}`);
const errRows = rows.filter(r => r.applyErr);
for (const r of errRows) console.log(`  修复失败 ${r.id} ${r.disp}:${r.line} — ${r.applyErr}`);

if (TSV) {
  const esc = s => String(s == null ? '' : s).replace(/\t|\r|\n/g, ' ');
  const head = ['id', 'kind', 'st', 'file', 'line', 'note', 'actual', 'newLine', 'oldText', 'suggest', 'commit', 'dataLine', 'applied'];
  const out = [head.join('\t')];
  for (const r of rows) out.push([r.id, r.kind, r.st, r.disp, r.line, r.note, r.actual, r.newLine || '', r.oldText || '', (r.sug || []).map(s => s.disp + ':' + s.line + (s.weak ? '?' : '')).join(' '), r.commit ? commitMeta(r.commit) : (r.commit === null && ARCH ? '未提交' : ''), r.dataLine || '', r.applied || ''].map(esc).join('\t'));
  fs.writeFileSync(TSV, out.join('\n') + '\n');
  console.log(`明细已写入 ${TSV}（${rows.length} 行）`);
}

const show = rows.filter(r => {
  if (!(VERBOSE ? SUSP.includes(r.st) || r.st === 'OK?' || r.applied : (SUSP.includes(r.st) || r.applied))) return false;
  if (UNCOMMITTED) return r.commit === null && r.kind === 'ref';
  return true;
});
const LIMIT = VERBOSE ? 600 : 160;
console.log(`--- 明细（${show.length} 条${show.length > LIMIT ? '，只列前 ' + LIMIT + ' 条，完整看 --tsv' : ''}）`);
for (const r of show.slice(0, LIMIT)) {
  const tag = r.kind === 'ref' ? '锚点' : '正文';
  let s = `${r.id}  ${tag}  ${r.st}  ${r.disp}:${r.line}`;
  if (r.kind === 'ref') s += `  「${clip(r.note, 34)}」`;
  else s += `  (${r.field})`;
  if (r.actual) s += `\n      该行现为: ${r.actual}`;
  if (r.newLine) s += `\n      片段现在在: ${r.disp}:${r.newLine}`;
  if (r.hits) s += `\n      片段出现于: ${r.hits.join(' / ')}`;
  if (r.oldText) s += `\n      写入时原文: ${r.oldText}`;
  if (r.sug && r.sug.length) {
    s += `\n      建议${r.sug[0].weak ? '(按备注标识符猜，需人工确认)' : (r.sug.length === 1 ? '' : '(多处，需人工挑)')}:`;
    for (const x of r.sug) s += `\n        ${x.disp.replace('repo:renderer/src/', '')}:${x.line}  ${x.txt || ''}`;
  }
  if (r.applied) s += `\n      已改为: ${r.applied}`;
  console.log(s);
}
const hard = rows.filter(r => BAD_HARD.has(r.st));
console.log(hard.length ? `确定失效 ${hard.length} 处（退出码 1）` : '无确定失效（退出码 0）');
process.exit(hard.length ? 1 : 0);
