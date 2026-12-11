// 正文互链审计（加词 / 改别名 / 动 linkify 后必跑）：
//   ① 名字归属：互链表里被多个词条认领的名字，逐个列出认领者；实然归属（拿名字单独过一遍页面真实 linkify）
//      必须等于应然归属——强度：0 = 名字是该词条的 id，1 = 标题本名，2 = 出现在标题括号里，3 = 只是别名；
//      小者优先，同级先到先得。不等 = 误链（如 albedo 被 PBR 的别名抢走），exit 1。
//   ② 畸形互链：每个互链开标签都应解析出恰好一对互链；对不上 = 有链接被嵌进了别的链接，exit 1。
//   ③ 列出指定词条正文里实际生成的互链对（词→目标 id）：node tools/_gl_xref_audit.js fog height-fog
//      node tools/_gl_xref_audit.js --all    全库互链对，TSV（id \t 字段 \t 词→id …），改规则前后各跑一次做 diff
// ①② 始终覆盖全库，不受有没有指定词条影响。口径同 _gl_page_smoke.js：mock 最小 DOM，审计代码与页面脚本拼进同一次 eval。
'use strict';
const fs = require('fs');
const path = require('path');
const repoRoot = path.resolve(__dirname, '..');

function fakeEl() {
  return {
    innerHTML: '', value: '', textContent: '', title: '',
    style: {}, dataset: {},
    classList: { toggle() {}, add() {}, remove() {} },
    addEventListener() {}, focus() {}, select() {},
    querySelector() { return fakeEl(); },
    querySelectorAll() { return []; },
    showModal() {}, close() {},
  };
}
global.window = globalThis;  // 浏览器里 window===全局对象，裸 GLOSSARY 靠它解析
global.document = {
  querySelector() { return fakeEl(); },
  querySelectorAll() { return []; },
  addEventListener() {},
  title: '', activeElement: null,
};
global.localStorage = {
  _s: {},
  getItem(k) { return this._s[k] ?? null; },
  setItem(k, v) { this._s[k] = String(v); },
  removeItem(k) { delete this._s[k]; },
};
try { Object.defineProperty(global, 'navigator', { value: {}, configurable: true }); } catch { /* 已有 getter */ }
global.location = { hash: '', pathname: '/glossary.html' };
global.history = { replaceState() {} };

const ALL = process.argv.includes('--all');
const ids = process.argv.slice(2).filter(a => !a.startsWith('--'));

(0, eval)(fs.readFileSync(path.join(repoRoot, 'docs/kb/glossary-data.js'), 'utf8'));
const pageJs = fs.readFileSync(path.join(repoRoot, 'docs/kb/glossary.html'), 'utf8');
let code = pageJs.match(/<script>([\s\S]*?)<\/script>/)[1];
code = code.replace("'use strict';", '').replace(/\nboot\(\);\s*$/, '\n');

// 审计代码与页面脚本同 eval 执行；结果经 globalThis.__audit 回传
const test = `
;globalThis.__audit = (function () {
  const G = window.GLOSSARY;
  const strip = s => String(s).replace(/（[^）]*）/g, '').trim();
  const termOf = new Map(G.TERMS.map(t => [t.id, strip(t.term)]));
  const rawOf = new Map(G.TERMS.map(t => [t.id, String(t.term)]));
  const strength = (id, name) => (id === name ? 0 : termOf.get(id) === name ? 1 : rawOf.get(id).includes(name) ? 2 : 3);
  const S = ['id', '标题本名', '标题括号里提到', '别名'];
  const tbl = linkifyTable();                      // 页面真实互链表
  const claims = new Map();                        // 名字 -> 认领者（按表序）
  for (const [name, id] of tbl) {
    if (!claims.has(name)) claims.set(name, []);
    claims.get(name).push(id);
  }
  const bad = [], dup = [];
  for (const [name, list] of claims) {
    if (list.length < 2) continue;
    const how = id => '(' + S[strength(id, name)] + ')';
    const all = '  ← 认领者: ' + list.map(id => id + how(id)).join(', ');
    const want = list.reduce((a, id) => (strength(id, name) < strength(a, name) ? id : a));   // 应然：强度小者，同级先到先得
    const got = (linkify(name, '@none').match(/href="#([^"]+)"/) || [])[1] || '（不链）';      // 实然：名字单独过一遍真实 linkify
    const row = name + ' → ' + got + (list.includes(got) ? how(got) : '') + all;
    if (got !== want) bad.push(row + '  ‖ 应为 ' + want + how(want)); else dup.push(row);
  }
  const malformed = [];
  const grab = (html, where) => {
    const r = [];
    const re = /<a class="xref" href="#([^"]+)"[^>]*>([^<]+)<\\/a>/g;
    let m;
    while ((m = re.exec(html))) r.push(m[2] + '→' + m[1]);
    const opens = html.split('<a class="xref"').length - 1;
    if (opens !== r.length || html.indexOf('title="词条：<a ') >= 0 || html.indexOf('href="#<a ') >= 0) {
      malformed.push(where + '：互链开标签 ' + opens + ' 个，只解析出 ' + r.length + ' 对');
    }
    return r;
  };
  // ②③ 始终覆盖全库（不受有没有指定词条影响）；互链对按需列出
  const all = [];
  for (const t of G.TERMS) {
    all.push([t.id, 'plain', grab(linkify(t.plain, t.id), t.id + ' · plain').join(' | ')]);
    all.push([t.id, 'detail', grab(linkify(t.detail, t.id), t.id + ' · detail').join(' | ')]);
  }
  const pairs = __ALL ? all : all.filter(r => IDS.includes(r[0]));
  const missing = IDS.filter(id => !G.TERMS.some(t => t.id === id));
  return { terms: G.TERMS.length, names: tbl.length, bad, dup, malformed, pairs, missing };
})();
`;

try {
  (0, eval)(code + '\nconst __ALL = ' + ALL + '; const IDS = ' + JSON.stringify(ids) + ';\n' + test);
} catch (e) {
  console.error('eval 失败:', e.message);
  process.exit(1);
}
const r = globalThis.__audit;
// --all：stdout 只出 TSV（可 diff），其余走 stderr
const say = ALL ? line => process.stderr.write(line + '\n') : line => console.log(line);
const out = ALL ? line => process.stdout.write(line + '\n') : say;

say('互链表: ' + r.names + ' 个名字（去重 ' + r.dup.length + ' + 误链 ' + r.bad.length + ' 为多词条认领） / ' + r.terms + ' 词条');
say('① 名字归属误链（实然 ≠ 应然）: ' + r.bad.length);
r.bad.sort().forEach(x => say('  ✗ ' + x));
say('② 畸形互链（开标签数 ≠ 解析出的互链对）: ' + r.malformed.length);
r.malformed.slice(0, 20).forEach(x => say('  ✗ ' + x));
if (r.malformed.length > 20) say('  …共 ' + r.malformed.length + ' 条');
say('多认领 · 归属正确（供复核）: ' + r.dup.length);
r.dup.sort().forEach(x => say('  · ' + x));
for (const [id, field, p] of r.pairs) out(id + '\t' + field + '\t' + (p || '-'));
r.missing.forEach(id => say('未找到词条: ' + id));
if (!ALL && !ids.length) say('（未指定词条，未列互链对：node tools/_gl_xref_audit.js <id> [<id> …] | --all）');
if (r.missing.length) {
  say('互链审计 FAIL：指定的词条 id 不存在 ' + r.missing.length + ' 个');
  process.exit(1);
}
if (r.bad.length || r.malformed.length) {
  say('互链审计 FAIL：归属误链 ' + r.bad.length + ' 条，畸形 ' + r.malformed.length + ' 条');
  process.exit(1);
}
say('互链审计 PASS');
