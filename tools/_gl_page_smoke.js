// 页面 JS 冒烟：mock 最小 DOM，页面脚本+断言拼进同一次 eval（const 词法绑定需同作用域），挖运行时错误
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

eval(fs.readFileSync(path.join(repoRoot, 'docs/kb/glossary-data.js'), 'utf8'));
const pageJs = fs.readFileSync(path.join(repoRoot, 'docs/kb/glossary.html'), 'utf8');
let code = pageJs.match(/<script>([\s\S]*?)<\/script>/)[1];
code = code.replace("'use strict';", '').replace(/\nboot\(\);\s*$/, '\n');

// 断言代码与页面脚本同 eval 执行；结果经 globalThis.__smoke 回传
const test = `
;globalThis.__smoke = (function () {
  const errs = [], info = [];
  const G = window.GLOSSARY;
  const v = validate(G);
  info.push('validate: ' + (v.length ? v.join(' | ') : 'PASS'));

  for (const q of ['ibl', 'tonemap', 'dag', 'froxel', 'kstage', 'blob']) {
    try {
      state.q = q; state.cat = null;
      const list = matchList();
      if (!list.length) { if (q !== 'blob') errs.push('搜索 "' + q + '" 零命中'); }
      else info.push('搜索 ' + q + ' => 首位 ' + list[0].id + '（共 ' + list.length + '）');
    } catch (e) { errs.push('matchList("' + q + '") 抛错: ' + e.message); }
  }

  let ok = 0;
  for (const t of G.TERMS) {
    try {
      const html = detailHtml(t);
      if (!html || html.length < 100) errs.push(t.id + ': detailHtml 输出过短');
      else ok++;
    } catch (e) { errs.push(t.id + ': detailHtml 抛错: ' + e.message); }
  }
  info.push('detailHtml 渲染: ' + ok + '/' + G.TERMS.length);

  try {
    state.q = 'ibl'; state.cat = null;
    const list = matchList();
    const a = '<a class="term-item" href="#' + list[0].id + '" target="_blank">';
    info.push('列表首项标签: ' + a.slice(0, 46) + '…');
    const ph = detailHtml(list[0]);
    if (ph.indexOf('xref') >= 0) info.push('正文互链 xref: 有');
    if (ph.indexOf('plain-box') >= 0) info.push('大白话框: 有');
    if (ph.indexOf('tabbar') >= 0) info.push('tab 栏: 有');
  } catch (e) { errs.push('列表/详情冒烟抛错: ' + e.message); }

  return { errs: errs, info: info };
})();
`;

try {
  (0, eval)(code + test);
} catch (e) {
  console.log('eval 失败:', e.message);
  process.exit(1);
}
const r = globalThis.__smoke;
r.info.forEach(x => console.log(x));
if (r.errs.length) {
  console.log('冒烟发现错误:');
  r.errs.slice(0, 15).forEach(e => console.log('  ', e));
  if (r.errs.length > 15) console.log('  …共 ' + r.errs.length + ' 条');
  process.exit(1);
}
console.log('冒烟 PASS');
