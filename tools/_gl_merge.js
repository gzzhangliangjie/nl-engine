#!/usr/bin/env node
// tools/_gl_merge.js — 术语字典批量合并闸：批量产出的词条 JSON 全过闸才进 docs/kb/glossary-data.js
//
// 用法: node tools/_gl_merge.js <batch.json> [<batch.json>...] [--dry] [--plan <plan.json>] [--future <future_ids.json>]
//   --dry     只校验不落盘
//   --plan    该批 plan（id → tier）；tier 1 强制 flow≥3 且 detail 含 <svg>
//   --future  跨批 see 白名单（tools/_gl_gap.js --plan 生成）：允许 see 指向尚未合并的待落词条
// batch.json 形状:
//   { "batch": "gpu-res-a",
//     "entries": [ { id, term, aliases[], category, brief, plain, flow[{t,d}]?, detail, refs[{file,line?,note,has?}]?, see[], cases?, ext{},
//                    upgrade?: true } ],
//     "cites": [ { "file": "renderer/src/x.cpp | UE:Runtime/… | UESHADER:Private/… | BEVY:crates/… | CARROT:engine/… | E:/abs/…",
//                  "line": 123, "has": "该行（±3 行内）必含的原文片段" } ] }
// upgrade:true = 升级既有词条（id 必须已存在）：重写 brief / plain / flow / detail，term / cases / img 不动，
//   aliases / refs / see / ext 取并集；按 tier 1 口径强制 flow≥3 且含 <svg>。
// 闸门（任一失败 = 整批不落盘，exit 1）:
//   schema / id 唯一 / see 可达 / 别名不抢既有词条本名 / ext·refs 文件实存 / tier 深度 /
//   行号引用回查：正文与 refs 里每个「文件名:行号」都必须有一条 cites，且该行真的含 has 片段。
'use strict';
const fs = require('fs');
const path = require('path');
const vm = require('vm');

const repo = path.resolve(__dirname, '..');
const dataFile = path.join(repo, 'docs/kb/glossary-data.js');
const args = process.argv.slice(2);
const opt = (k) => { const v = args[args.indexOf(k) + 1]; return v === undefined || v.startsWith('--') ? '' : v; };
const dry = args.includes('--dry');
const files = args.filter((a, i) => a.endsWith('.json') && !['--plan', '--future', '--deferred'].includes(args[i - 1]));
const prune = args.includes('--prune-dangling');
if (!files.length && !prune) { console.error('用法: node tools/_gl_merge.js <batch.json>... [--dry] [--plan <plan.json>] [--future <future_ids.json>] [--deferred <延期表.json>] [--skip-existing] [--repair] | --prune-dangling --deferred <延期表.json>'); process.exit(2); }

// ---------- 现有数据 ----------
const load = () => { const ctx = { window: {} }; vm.createContext(ctx); vm.runInContext(fs.readFileSync(dataFile, 'utf8'), ctx); return ctx.window.GLOSSARY; };
const G = load();
const roots = { ue: G.UE_ROOT, ueshader: G.UE_SHADER_ROOT, bevy: G.BEVY_ROOT, carrot: G.CARROT_ROOT };
const EXT_KEYS = ['ue', 'ueshader', 'bevy', 'carrot', 'blog'];
const cats = new Set(G.CATEGORIES.map((c) => c.id));
const norm = (s) => String(s).toLowerCase().replace(/（[^）]*）/g, '').replace(/[^a-z0-9\u4e00-\u9fff]/g, '');
const names = new Map();                                   // 归一化名字 → 词条 id
for (const t of G.TERMS) for (const n of [t.term, ...(t.aliases || []), t.id]) { const k = norm(n); if (k) names.set(k, t.id); }
const rd = (p) => JSON.parse(fs.readFileSync(path.resolve(repo, p), 'utf8'));
const plan = args.includes('--plan') ? rd(opt('--plan')) : null;
const future = new Set(args.includes('--future') ? rd(opt('--future')) : []);
const tierOf = new Map(((plan && plan.items) || []).map((i) => [i.id, i.tier || 2]));
const n0 = G.TERMS.length;

// ---------- 延期互链 ----------
// 分批合并时 see 会指向尚未入库的词条；页面自带校验会把这种悬空 see 用红字列出来。
// 做法：入库前把这类 see 从词条上摘掉，记入延期表 {目标id: [来源词条id…]}；目标入库时自动补回。页面始终不留红字。
const deferredFile = args.includes('--deferred') ? path.resolve(repo, opt('--deferred')) : '';
let deferred = {};
if (deferredFile && fs.existsSync(deferredFile)) { try { deferred = rd(deferredFile); } catch (e) { deferred = {}; } }
const saveDeferred = () => { if (deferredFile) fs.writeFileSync(deferredFile, JSON.stringify(deferred, null, 1) + '\n'); };
const stripSee = [];                                         // 本次合并里要摘掉的 [来源id, 目标id]
const resyncIds = new Set((opt('--resync') || '').split(',').map((s) => s.trim()).filter(Boolean));   // --resync a,b：按批文件版本重新同步这些已入库词条
const resynced = new Set();

// --rewrite a,b：整体重写这些已入库词条——标题 / 分类 / 项目落点等全部以批文件版本为准（没写的字段沿用旧值，cases / img 自然保留）
const rewriteIds = new Set((opt('--rewrite') || '').split(',').map((s) => s.trim()).filter(Boolean));
const rewritten = new Set();

// ---------- 质量闸（2026-12-12 用户「是不是都这么敷衍」后加）----------
// 此前的深度检查量的是 detail 的原始长度：示意图的标记也算字数，一张图就好几千字符，两三段文字也能过。
// 现在按「纯文字量」量，概念类词条（图形学基础 / Nanite / Lumen·GI / 材质 / 可见性·阴影 / 架构）入库前逐条过：
//   正文纯文字 ≥ 2000 字、有示意图、流程 ≥ 3 步且每步 ≥ 40 字详解、≥ 4 个分节、大白话 ≥ 150 字、
//   有 stage / biz（本项目落点）、代码锚点 ≥ 2、三处参考 ≥ 2 处。
// 某条确实达不到（比如三处里有两处没有对应实现）：正文写明原因，并用 --allow-thin <id> 显式放行（留痕）。
const CONCEPT_CATS = new Set(['fund', 'nanite', 'lumen', 'material', 'vis', 'arch']);
const allowThin = new Set((opt('--allow-thin') || '').split(',').map((s) => s.trim()).filter(Boolean));
let gatePassed = 0;
function qualityGate(e) {
  const id = e.id;
  if (!CONCEPT_CATS.has(e.category)) return;
  if (allowThin.has(id)) { console.log(`  质量闸放行（--allow-thin）: ${id}`); return; }
  const p = String(e.detail || '').replace(/<svg[\s\S]*?<\/svg>/g, ' ').replace(/<[^>]+>/g, '').replace(/&[a-z]+;/g, 'x').replace(/\s+/g, '');
  if (p.length < 2000) bad(id, `质量闸：正文纯文字 ${p.length} 字 < 2000（示意图与标记不算字数）`);
  if (!/<svg[\s>]/.test(e.detail || '')) bad(id, '质量闸：缺内联示意图 <svg>');
  const flow = e.flow || [];
  if (flow.length < 3 || flow.some((s) => !s || !s.d || String(s.d).length < 40)) bad(id, '质量闸：流程至少 3 步，且每步有 ≥ 40 字的详解');
  const secs = (String(e.detail || '').match(/<b>[一二三四五六七八九十]+、/g) || []).length;
  if (secs < 4) bad(id, `质量闸：分节只有 ${secs} 个（至少 4 节：口径 / 原理 / 在本项目里 / 三处对照…）`);
  if (String(e.plain || '').replace(/<[^>]+>/g, '').length < 150) bad(id, '质量闸：大白话不足 150 字');
  if (!String(e.stage || '').trim() || !String(e.biz || '').trim()) bad(id, '质量闸：缺 stage（帧管线环节）或 biz（在本项目里的一句话落点）');
  if ((e.refs || []).filter((r) => r && r.file).length < 2) bad(id, '质量闸：代码锚点少于 2 条');
  const extN = ['ue', 'ueshader', 'bevy', 'carrot'].filter((k) => (e.ext || {})[k]).length;
  if (extN < 2) bad(id, `质量闸：三处参考只有 ${extN} 处（UE / bevy / Carrot 至少 2 处；确实没有的在正文写明并用 --allow-thin 放行）`);
  if (!errs.some((x) => x.startsWith(`${id}: 质量闸`))) gatePassed++;
}

// ---------- 行号引用回查 ----------
const lineCache = new Map();
function fileLines(f) {
  let p = String(f).replace(/\\/g, '/');
  const m = p.match(/^(UE|UESHADER|BEVY|CARROT):(.+)$/i);
  if (m) { if (!roots[m[1].toLowerCase()]) return null; p = path.join(roots[m[1].toLowerCase()], m[2]); }
  else if (!/^[A-Za-z]:\//.test(p)) p = path.join(repo, p);
  if (!lineCache.has(p)) { let v = null; try { v = fs.readFileSync(p, 'utf8').split(/\r?\n/); } catch (e) { v = null; } lineCache.set(p, v); }
  return lineCache.get(p);
}
const base = (f) => path.basename(String(f).replace(/\\/g, '/')).toLowerCase();
const verifyCite = (c) => {
  const lines = fileLines(c.file);
  if (!lines) return `文件不存在 ${c.file}`;
  const ln = Number(c.line);
  if (!Number.isInteger(ln) || ln < 1 || ln > lines.length) return `行号越界 ${c.file}:${c.line}（该文件共 ${lines.length} 行）`;
  const has = String(c.has || '');
  if (has.trim().length < 3) return `has 片段过短（<3 字符）${c.file}:${ln}`;
  for (let i = Math.max(0, ln - 4); i <= Math.min(lines.length - 1, ln + 2); i++) if (lines[i].includes(has)) return '';
  return `行号对不上 ${c.file}:${ln} 该处找不到「${has}」；这一行实际是: ${lines[ln - 1].trim().slice(0, 110)}`;
};
const CITE_RE = /([A-Za-z0-9_.\-]+\.(?:cpp|hpp|h|inl|ush|usf|cs|hlsl|glsl|slang|slangh|wesl|wgsl|rs|py|md|json|bat|cmake|txt))[:：](\d{1,5})(?:[-~](\d{1,5}))?/gi;

// ---------- 单词条校验 ----------
const errs = [];
const bad = (id, msg) => errs.push(`${id}: ${msg}`);
const seenIds = new Set();
// 同一批里的新词条互相 see 是合法的：先把本批所有词条 id 收齐，checkEntry 里遇到它们不当作悬空
const batchIds = new Set(files.flatMap((f) => { try { return ((rd(f).entries) || []).map((e) => e && e.id).filter(Boolean); } catch (e) { return []; } }));
const skipped = [];
const newNames = new Map();
const verified = new Set();                                 // 已回查通过的 basename:line
const pendingSee = [];
const ORDER = ['id', 'overview', 'roadmap', 'term', 'aliases', 'category', 'stage', 'biz', 'unused', 'brief', 'plain', 'flow', 'img', 'cases', 'detail', 'refs', 'see', 'ext'];
function checkEntry(e) {
  const id = e.id;
  const e0 = errs.length;
  if (typeof id !== 'string' || !/^[a-z0-9][a-z0-9-]{1,60}$/.test(id)) return bad(id, 'id 非法（小写字母数字与连字符）');
  const old = G.TERMS.find((t) => t.id === id);
  if (!e.upgrade && old) {
    if (resyncIds.has(id)) resynced.add(id);                 // --resync：按批文件版本重新同步已入库词条
    else if (rewriteIds.has(id)) rewritten.add(id);          // --rewrite：整体重写已入库词条
    else if (args.includes('--skip-existing')) { skipped.push(id); return 'skip'; }
    else return bad(id, 'id 已存在于字典（升级既有词条请加 upgrade:true；整体重写用 --rewrite <id>；续合同一批文件可加 --skip-existing）');
  }
  if (e.upgrade && !old) return bad(id, 'upgrade:true 但 id 不在字典里');
  if (rewritten.has(id) && !old) return bad(id, '--rewrite 的 id 不在字典里');
  if ((e.upgrade || rewritten.has(id)) && allowThin.has(id) && !CONCEPT_CATS.has(e.category || (old && old.category))) return bad(id, '--allow-thin 只对概念类词条有意义');
  if (seenIds.has(id)) return bad(id, '本次合并内 id 重复');
  seenIds.add(id);
  for (const k of ['plain', 'detail'].concat(e.upgrade || resynced.has(id) ? [] : ['term', 'brief'])) if (typeof e[k] !== 'string' || !e[k].trim()) bad(id, `缺必填 ${k}`);
  if (errs.length > e0) return;
  if (e.plain.length < 100) bad(id, `plain 太短（${e.plain.length} < 100）——大白话至少两三句`);
  if (e.detail.length < 600) bad(id, `detail 太短（${e.detail.length} < 600）——不接受几行字的占位词条`);
  if (e.brief !== undefined && e.brief.length > 160) bad(id, `brief 过长（${e.brief.length} > 160）`);
  if (!e.upgrade && !cats.has(e.category)) bad(id, `分类无效 ${e.category}`);
  if (!e.upgrade && (!Array.isArray(e.aliases) || e.aliases.length < 2)) bad(id, 'aliases 至少 2 个（中文名 + 英文原名）');
  // 泛用词防线：全库自动互链会把词条名（term 本名 / 别名 / id）在所有正文里认领，两字及以下的纯中文名会大面积误链
  //（实证：「解析」「混合」各把十几处无关正文链走）。只放行公认的本名。
  const GENERIC_OK = new Set(['纹理', '贴图']);
  for (const n of new Set([...(e.aliases || []), e.upgrade ? '' : String(e.term || '').replace(/（[^）]*）/g, '').trim()])) {
    const k = String(n).trim();
    if (/^[\u4e00-\u9fff]{1,2}$/.test(k) && !GENERIC_OK.has(k)) bad(id, `泛用词「${k}」不能当名字（全库互链会误链无关正文），改成带限定的名字，如「颜色混合」`);
  }
  for (const a of e.aliases || []) {
    if (typeof a !== 'string' || a.trim().length < 2) { bad(id, `别名非法 ${JSON.stringify(a)}`); continue; }
    const k = norm(a);
    const owner = names.get(k);
    // 别名冲突：占用者如果是本批正在被整体重写的词条（它的别名会被新版本替换），不算冲突
    if (owner && owner !== id && !rewriteIds.has(owner)) bad(id, `别名「${a}」已是词条 ${owner} 的本名/别名——换一个带限定的名字，或改用 see 链过去`);
    if (newNames.has(k) && newNames.get(k) !== id) bad(id, `别名「${a}」与本批词条 ${newNames.get(k)} 重名`);
    newNames.set(k, id);
  }
  if (e.see !== undefined && !Array.isArray(e.see)) bad(id, 'see 必须是数组（可为空 []）');
  if (e.flow !== undefined && (!Array.isArray(e.flow) || e.flow.some((s) => !s || typeof s.t !== 'string' || typeof s.d !== 'string' || s.d.length < 25))) bad(id, 'flow 每步需 {t, d} 且 d ≥ 25 字符');
  const tier = e.upgrade && !resynced.has(id) ? 1 : (tierOf.get(id) || 2);
  if (tier === 1) {
    if (e.detail.length < 2000) bad(id, `tier 1 词条 detail 太短（${e.detail.length} < 2000）——精写档不接受两三段的敷衍写法`);
    const flow = e.flow || (e.upgrade ? old.flow : null);
    if (!(flow && flow.length >= 3)) bad(id, 'tier 1 词条 flow 至少 3 步');
    if (!/<svg[\s>]/.test(e.detail)) bad(id, 'tier 1 词条 detail 必须含一张内嵌 <svg>');
  }
  if (/<svg[\s>]/.test(e.detail) && !/<\/svg>/.test(e.detail)) bad(id, 'svg 没有闭合');
  // 质量闸：概念类词条（新写 / 升级 / 重写）按纯文字量过；升级词条的分类与项目落点取合并后的有效值
  qualityGate(Object.assign({}, old || {}, e));
  for (const k of Object.keys(e)) if (!ORDER.includes(k) && k !== 'upgrade') bad(id, `未知字段 ${k}`);
  for (const [k, v] of Object.entries(e.ext || {})) {
    if (!EXT_KEYS.includes(k)) bad(id, `ext 未知键 ${k}`);
    else if (k !== 'blog' && !fileLines(`${k.toUpperCase()}:${v}`)) bad(id, `ext 文件不存在 ${k}:${v}`);
  }
  // refs：文件实存、行号在范围内、带行号的必须给 has 并回查通过
  for (const r of e.refs || []) {
    const lines = fileLines(r.file);
    if (!lines) { bad(id, `refs 文件不存在 ${r.file}`); continue; }
    if (r.line !== undefined) {
      const msg = verifyCite({ file: r.file, line: r.line, has: r.has });
      if (msg) bad(id, `refs ${r.file}:${r.line} ${msg}`); else verified.add(`${base(r.file)}:${r.line}`);
    }
  }
  // 正文引用：每个「文件名:行号」都要有已回查的 cites
  for (const m of JSON.stringify(e).matchAll(CITE_RE)) if (!verified.has(`${m[1].toLowerCase()}:${m[2]}`)) bad(id, `正文引用 ${m[1]}:${m[2]} 没有对应的已回查 cites（补 {file,line,has}）`);
  for (const s of e.see || []) if (!G.TERMS.some((t) => t.id === s) && !batchIds.has(s)) { if (future.has(s)) stripSee.push([id, s]); else pendingSee.push([id, s]); }
}

// ---------- 序列化与升级合并 ----------
function ser(v, pad) {
  if (v === null || typeof v !== 'object') return JSON.stringify(v);
  if (Array.isArray(v)) {
    if (!v.length) return '[]';
    if (v.every((x) => typeof x !== 'object')) return '[' + v.map((x) => JSON.stringify(x)).join(', ') + ']';
    return '[\n' + v.map((x) => pad + '  ' + ser(x, pad + '  ')).join(',\n') + '\n' + pad + ']';
  }
  return '{\n' + Object.keys(v).map((k) => pad + '  ' + k + ': ' + ser(v[k], pad + '  ')).join(',\n') + '\n' + pad + '}';
}
const clean = (e) => {
  const o = {};
  for (const k of ORDER) {
    if (e[k] === undefined || e[k] === null) continue;
    o[k] = k === 'refs' ? e[k].map((r) => Object.assign({}, ...['file', 'line', 'branch', 'note', 'has'].filter((f) => r[f] !== undefined).map((f) => ({ [f]: r[f] })))) : e[k];
  }
  return o;
};
// 升级：重写 brief/plain/flow/detail；aliases/refs/see/ext 并集；其余（term/category/cases/img/overview）保持
// replace（--resync）：批文件版本为准，refs / aliases / see / ext 整体替换——用于「已入库但批文件里有修订」的词条
const mergeUpgrade = (old, e, replace) => {
  const o = Object.assign({}, old);
  for (const k of ['brief', 'plain', 'detail']) if (e[k] !== undefined) o[k] = e[k];
  if (e.flow) o.flow = e.flow;
  if (replace) {
    if (e.refs) o.refs = e.refs;
    if (e.aliases) o.aliases = e.aliases;
    o.see = e.see || [];
    if (e.ext && Object.keys(e.ext).length) o.ext = e.ext;
    return o;
  }
  o.aliases = [...(old.aliases || []), ...(e.aliases || []).filter((a) => !(old.aliases || []).includes(a))];
  if (o.aliases.length) o.aliases = o.aliases;
  o.refs = [...(old.refs || []), ...(e.refs || []).filter((r) => !(old.refs || []).some((q) => q.file === r.file && q.line === r.line))];
  o.see = [...new Set([...(old.see || []), ...(e.see || [])])];
  o.ext = Object.keys(Object.assign({}, old.ext, e.ext || {})).length ? Object.assign({}, old.ext, e.ext || {}) : undefined;
  return o;
};
// 把数据文件里 id 对应的词条对象整段换成 body（字符串感知的括号配对）
function replaceEntry(text, id, body) {
  const tok = 'id: "' + id + '"';
  const at = text.indexOf(tok);
  if (at < 0 || text.indexOf(tok, at + 1) >= 0) throw new Error('id 锚不唯一: ' + id);
  const open = text.lastIndexOf('{', at);
  if (text.slice(open + 1, at).trim() !== '') throw new Error('id 不是对象第一个键: ' + id);
  let depth = 0, inStr = false;
  for (let i = open; i < text.length; i++) {
    const ch = text[i];
    if (inStr) { if (ch === '\\') i++; else if (ch === '"') inStr = false; continue; }
    if (ch === '"') inStr = true;
    else if (ch === '{') depth++;
    else if (ch === '}' && --depth === 0) return text.slice(0, open) + body + text.slice(i + 1);
  }
  throw new Error('括号不配对: ' + id);
}

// ---------- 行号漂移修复（--repair）----------
// 源文件被并发改动后行号整体漂移：按「原文片段」在当前文件里重新定位，同步改写 cites / refs / 正文里的引用。
// 只在「该行找不到片段、但文件别处能唯一对上」时改；修完仍要走完整校验。
const repaired = [];
function repairBatch(b) {
  const map = new Map();                                  // basename:旧行号 → 新行号（'' = 有歧义，不改）
  const fix = (c) => {
    if (c.file === undefined || c.line === undefined || !c.has) return;
    const lines = fileLines(c.file);
    if (!lines || !verifyCite(c)) return;                 // 文件不存在 / 本来就对：不动
    const want = String(c.has).trim(), old = Number(c.line);
    let best = -1;
    for (let i = 0; i < lines.length; i++) if (lines[i].includes(want) && (best < 0 || Math.abs(i + 1 - old) < Math.abs(best - old))) best = i + 1;
    if (best < 0 || best === old) return;
    c.line = best;
    const k = base(c.file) + ':' + old;
    map.set(k, map.has(k) && map.get(k) !== best ? '' : best);
    repaired.push(`${base(c.file)}:${old}→${best}`);
  };
  (b.cites || []).forEach(fix);
  for (const e of b.entries || []) (e.refs || []).forEach(fix);
  const fixText = (s) => typeof s === 'string' ? s.replace(/([A-Za-z0-9_.\-]+\.[A-Za-z0-9]+)([:：])(\d{1,5})(?:([-~])(\d{1,5}))?/g, (m, f, colon, a, dash, z) => {
    const to = map.get(f.toLowerCase() + ':' + a);
    if (!to) return m;
    return f + colon + to + (z ? dash + (Number(z) + to - Number(a)) : '');
  }) : s;
  for (const e of b.entries || []) {
    for (const k of ['brief', 'plain', 'detail']) if (e[k] !== undefined) e[k] = fixText(e[k]);
    for (const s of e.flow || []) { s.t = fixText(s.t); s.d = fixText(s.d); }
    for (const r of e.refs || []) r.note = fixText(r.note);
  }
}

// ---------- 一次性清理：把库里现存的悬空 see 摘掉记入延期表（--prune-dangling --deferred <表>） ----------
function pruneDangling() {
  if (!deferredFile) { console.log('--prune-dangling 需要同时给 --deferred <延期表.json>'); process.exit(2); }
  const raw = fs.readFileSync(dataFile, 'utf8');
  const eol = raw.includes('\r\n') ? '\r\n' : '\n';
  let src = raw.replace(/\r\n/g, '\n'), n = 0;
  for (const t of G.TERMS) {
    const dang = (t.see || []).filter((s) => !G.TERMS.some((x) => x.id === s));
    if (!dang.length) continue;
    for (const s of dang) { deferred[s] = deferred[s] || []; if (!deferred[s].includes(t.id)) deferred[s].push(t.id); }
    const kept = t.see;
    t.see = t.see.filter((s) => !dang.includes(s));
    try { src = replaceEntry(src, t.id, ser(clean(t), '  ')); n++; } catch (e) { t.see = kept; for (const s of dang) deferred[s] = deferred[s].filter((x) => x !== t.id); console.log('  跳过 ' + t.id + '：' + e.message); }
  }
  if (!n) { console.log('没有悬空的 see'); process.exit(0); }
  fs.writeFileSync(dataFile, src.replace(/\n/g, eol));
  const G2 = load();
  const left = G2.TERMS.filter((t) => (t.see || []).some((s) => !G2.TERMS.some((x) => x.id === s))).length;
  saveDeferred();
  console.log(`已从 ${n} 个词条里摘掉悬空 see，记入延期表 ${Object.keys(deferred).length} 个目标（${path.relative(repo, deferredFile)}）；剩余悬空词条 ${left}`);
  process.exit(left || G2.TERMS.length !== G.TERMS.length ? 1 : 0);
}

// ---------- 主流程 ----------
if (prune) pruneDangling();
const accepted = [];
const doRepair = args.includes('--repair');
for (const f of files) {
  let b;
  try { b = rd(f); } catch (e) { errs.push(`${f}: JSON 解析失败 ${e.message}`); continue; }
  if (doRepair) { const n0r = repaired.length; repairBatch(b); console.log(`${f}: 行号修复 ${repaired.length - n0r} 处`); }
  for (const c of b.cites || []) { const msg = verifyCite(c); if (msg) errs.push(`${f} cites ${msg}`); else verified.add(`${base(c.file)}:${Number(c.line)}`); }
  for (const e of b.entries || []) { if (checkEntry(e) !== 'skip' && !errs.some((x) => x.startsWith(`${e.id}: `))) accepted.push(e); }
  console.log(`${f}: entries=${(b.entries || []).length} cites=${(b.cites || []).length}`);
}
const newIds = new Set(accepted.map((e) => e.id));
for (const [id, s] of pendingSee) if (!newIds.has(s) && !future.has(s)) bad(id, `see 引用不存在 ${s}`);

if (errs.length) { console.log(`合并闸 FAIL ${errs.length} 条:`); errs.forEach((x) => console.log('  ' + x)); process.exit(1); }
const ups = accepted.filter((e) => e.upgrade || resynced.has(e.id) || rewritten.has(e.id));
const fresh = accepted.filter((e) => !e.upgrade && !resynced.has(e.id) && !rewritten.has(e.id));
console.log(`质量闸：概念类词条过闸 ${gatePassed} 条`);
if (skipped.length) console.log(`已入库跳过 ${skipped.length} 条（--skip-existing）: ${skipped.join(' ')}`);
// see 指向尚未入库的词条：入库对象上先摘掉，记入延期表（目标入库时自动补回），页面自检不留红字
if (!dry) {
  for (const e of accepted) {
    const drop = stripSee.filter(([i, s]) => i === e.id).map(([, s]) => s);
    if (!drop.length) continue;
    e.see = (e.see || []).filter((s) => !drop.includes(s));
    for (const s of drop) { deferred[s] = deferred[s] || []; if (!deferred[s].includes(e.id)) deferred[s].push(e.id); }
  }
  if (stripSee.length) console.log(`延期互链 ${stripSee.length} 处（目标尚未入库，入库时自动补回）`);
}
const label = `新词条 ${fresh.length} 条 + 升级 ${ups.length - resynced.size - rewritten.size} 条 + 重新同步 ${resynced.size} 条 + 整体重写 ${rewritten.size} 条（${n0} → ${n0 + fresh.length}），引用回查通过 ${verified.size} 处，质量闸过闸 ${gatePassed} 条`;
if (dry) { console.log(`合并闸 DRY PASS：${label}`); process.exit(0); }

const raw = fs.readFileSync(dataFile, 'utf8');
const eol = raw.includes('\r\n') ? '\r\n' : '\n';
let src = raw.replace(/\r\n/g, '\n');
try {
  for (const e of ups) {
    const oldE = G.TERMS.find((t) => t.id === e.id);
    // 整体重写 = 新版本字段逐项覆盖旧词条（没写的字段沿用旧值，cases / img / overview 因此保留）
    const merged = rewritten.has(e.id) ? Object.assign({}, oldE, e) : mergeUpgrade(oldE, e, resynced.has(e.id));
    delete merged.upgrade;
    src = replaceEntry(src, e.id, ser(clean(merged), '  '));
  }
} catch (e) { console.log('合并闸 FAIL: 升级替换中止，文件未动 — ' + e.message); process.exit(1); }
if (fresh.length) {
  // 数组末尾原本就带一个逗号（"…},\n  ],\n};"）：有则不再补，否则会多出一个空元素
  const tailM = src.match(/\n  \],\n\};\s*$/);
  if (!tailM) { console.log('合并闸 FAIL: glossary-data.js 尾部不是预期的 "  ],\\n};"，拒绝落盘'); process.exit(1); }
  const before = src.slice(0, tailM.index).replace(/\s+$/, '');
  src = before + (before.endsWith(',') ? '' : ',') + '\n' + fresh.map((e) => ser(clean(e), '  ')).join(',\n') + '\n  ],\n};\n';
}
fs.writeFileSync(dataFile, src.replace(/\n/g, eol));
const G2 = load();
if (process.env.NL_GL_MERGE_DEBUG) fs.writeFileSync(path.join(repo, '.workbuddy/tmp/merge_debug.txt'), src);   // 仅调试：落盘文本留档
const badUp = ups.filter((e) => !G2.TERMS.find((t) => t.id === e.id) || G2.TERMS.find((t) => t.id === e.id).detail !== e.detail);
const holes = G2.TERMS.length - G2.TERMS.filter(Boolean).length;            // 稀疏空位（多余的逗号）
const ok = G2.TERMS.length === n0 + fresh.length && badUp.length === 0 && holes === 0;
if (!ok) {
  console.log(`  诊断：落盘后词条数 ${G2.TERMS.length}（预期 ${n0 + fresh.length}），空位 ${holes}；不符的升级项: ${badUp.map((e) => { const t = G2.TERMS.find((x) => x.id === e.id); return e.id + (t ? `(落盘 ${t.detail.length} 字符 / 批文件 ${e.detail.length} 字符)` : '(落盘后找不到)'); }).join(', ') || '无'}`);
  const ids = G2.TERMS.map((t) => t.id);
  const dup = ids.filter((x, i) => ids.indexOf(x) !== i);
  if (dup.length) console.log('  诊断：落盘后重复 id ' + [...new Set(dup)].join(' '));
}
console.log(`${ok ? '合并闸 PASS' : '合并闸 FAIL（落盘后校验不符，已回滚）'}：${label}${ups.length ? '，升级 ' + ups.map((e) => e.id).join(' ') : ''}`);
if (!ok) { fs.writeFileSync(dataFile, raw); process.exit(1); }

// 延期互链补回：本次入库（含此前入库）的目标，把记在延期表里的 see 加回来源词条
let src2 = src, relinked = 0;
const relinkFail = [];
for (const [target, from] of Object.entries(deferred)) {
  if (!G2.TERMS.some((t) => t.id === target)) continue;
  for (const fid of from) {
    const t = G2.TERMS.find((x) => x.id === fid);
    if (!t || (t.see || []).includes(target)) continue;
    try { t.see = [...(t.see || []), target]; src2 = replaceEntry(src2, fid, ser(clean(t), '  ')); relinked++; } catch (e) { relinkFail.push(`${fid}→${target}: ${e.message}`); }
  }
  if (!relinkFail.length) delete deferred[target];
}
if (src2 !== src) {
  fs.writeFileSync(dataFile, src2.replace(/\n/g, eol));
  const G3 = load();
  if (G3.TERMS.length !== G2.TERMS.length || G3.TERMS.length !== G3.TERMS.filter(Boolean).length) { console.log('延期互链补回后校验不符，已整体回滚'); fs.writeFileSync(dataFile, raw); process.exit(1); }
}
saveDeferred();
if (relinked) console.log(`延期互链补回 ${relinked} 处；延期表剩余目标 ${Object.keys(deferred).length} 个`);
if (relinkFail.length) console.log('补回失败（仍留在延期表）: ' + relinkFail.join(' ; '));
