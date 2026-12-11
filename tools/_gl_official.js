#!/usr/bin/env node
// tools/_gl_official.js — 官方图形学术语表取数器（术语字典缺口普查的候选全集来源）
//
// 用法: node tools/_gl_official.js [--list] [--dl <目录>]
//   网络走本机系统代理（注册表 ProxyServer；NL_GL_PROXY=http://host:port 可覆盖）调 curl，
//   页面缓存在 <目录>/<source>/pages/，已缓存的不重下。目录缺省 .workbuddy/tmp/gl_dl。
//   输出 <目录>/official.json：sources[] + terms[]（词条名 / 锚点 / 定义首句原文 / kind）。
//
// 许可证口径：官方定义原文只留在临时目录供「中文转述」参考，仓库里只落词条名清单
// （docs/kb/glossary-curriculum.json）。词条名是事实不是作品；任何情况下不得把
// official.json 的定义原文拷进仓库。wikis.khronos.org 有 Cloudflare 挑战，curl 取不到，
// 那 19 个词条名取自 webReader 读到的同一页面，写死在 STATIC 里。
'use strict';
const fs = require('fs');
const path = require('path');
const { execFileSync } = require('child_process');

const args = process.argv.slice(2);
const argOf = (k) => { const i = args.indexOf(k); return i >= 0 ? args[i + 1] : ''; };
const root = path.resolve(__dirname, '..');
const DL = path.resolve(root, argOf('--dl') || '.workbuddy/tmp/gl_dl');
const wantList = args.includes('--list');

const MS = 'https://learn.microsoft.com/en-us/windows/uwp/graphics-concepts';
const SOURCES = [
  { id: 'ms-general', name: 'Microsoft Learn「Direct3D graphics glossary」（通用 3D 图形学术语，三层目录）', url: MS },
  { id: 'ms-d3d12', name: 'Microsoft Learn「Direct3D 12 glossary」', url: 'https://learn.microsoft.com/en-us/windows/win32/direct3d12/directx-12-glossary' },
  { id: 'vk-spec', name: 'Khronos Vulkan Specification「Glossary」章', url: 'https://registry.khronos.org/vulkan/specs/latest/html/vkspec.html#glossary' },
  { id: 'khronos-glwiki', name: 'Khronos OpenGL Wiki「Glossary」', url: 'https://www.khronos.org/opengl/wiki/Glossary' },
];
const STATIC = ['ARB', 'Buffer Object', 'Drawing Command', 'Context, OpenGL', 'GL', 'GLU', 'GLUT', 'GPU', 'Interface Block', 'Level, Mipmap', 'Layer, Array',
  'OpenGL', 'OpenGL Context', 'OpenGL ES', 'OpenGL Shading Language', 'Rendering command', 'Shader', 'Texture', 'Vendor'];

// ---------- 工具函数 ----------
const read = (p) => { try { return fs.readFileSync(p, 'utf8'); } catch (e) { return ''; } };
const dec = (s) => s.replace(/&#x([0-9a-f]+);/gi, (_, h) => String.fromCharCode(parseInt(h, 16))).replace(/&#(\d+);/g, (_, d) => String.fromCharCode(+d))
  .replace(/&nbsp;/g, ' ').replace(/&amp;/g, '&').replace(/&lt;/g, '<').replace(/&gt;/g, '>').replace(/&quot;/g, '"').replace(/&#39;/g, "'").replace(/&[a-z]+;/gi, '');
const text = (s) => dec(String(s || '').replace(/<[^>]+>/g, ' ')).replace(/\s+/g, ' ').trim();
const main = (h) => (h.match(/<main[\s\S]*?<\/main>/i) || [h])[0];
const strip = (s) => text(s).replace(/[.:：。]\s*$/, '');

function proxy() {
  if (process.env.NL_GL_PROXY) return process.env.NL_GL_PROXY.replace(/^http:\/\//, '');
  try {
    const o = execFileSync('reg', ['query', 'HKCU\\Software\\Microsoft\\Windows\\CurrentVersion\\Internet Settings', '/v', 'ProxyServer'], { encoding: 'utf8' });
    return (o.match(/ProxyServer\s+REG_SZ\s+(\S+)/) || [])[1] || '';
  } catch (e) { return ''; }
}
// 取网页（带磁盘缓存）。下载内容是不可信数据：只读成文本解析，绝不执行。
function get(file, url) {
  if (fs.existsSync(file) && fs.statSync(file).size > 6000) return read(file);
  fs.mkdirSync(path.dirname(file), { recursive: true });
  const px = proxy();
  const a = ['-sS', '-L', '--max-time', '120'];
  if (px) a.push('-x', 'http://' + px);
  a.push(url, '-o', file);
  try { execFileSync('curl', a, { stdio: 'ignore' }); } catch (e) { return ''; }
  return read(file);
}
const subTb = (html) => (main(html).match(/<table[\s\S]*?<\/table>/i) || [''])[0];
function kids(html) {
  const out = [];
  for (const r of subTb(html).split(/<tr[\s>]/).slice(1)) {
    const h = (r.match(/href="([^"]+)"/) || [])[1];
    if (!h || /^(#|https?:|\/\/|\/|mailto:)/.test(h)) continue;
    const cells = [...r.matchAll(/<t[dh][^>]*>([\s\S]*?)<\/t[dh]>/gi)].map((c) => text(c[1]));
    if (cells[0]) out.push({ href: h, desc: cells[1] || '' });
  }
  return out;
}

// ---------- 术语收集 ----------
const terms = [];
const JUNK = /^(in this (article|section)|related (topics|articles)|feedback|additional resources|ms--)\b/i;
const add = (src, name, anchor, def, extra) => {
  const n = strip(name);
  if (!n || n.length > 90 || JUNK.test(n)) return;
  terms.push(Object.assign({ src, name: n, anchor: anchor || '', def: (text(def || '') || '').slice(0, 240) }, extra || {}));
};

// ---- ms-general：三层目录递归（主题 → 条目 → 子条目），叶子页标题即术语 ----
function msGeneral() {
  const D = path.join(DL, 'ms_general/pages');
  const q = [{ href: '', depth: 0, topic: '' }];
  const seen = new Set(['']);
  while (q.length && seen.size < 600) {
    const { href, depth, topic } = q.shift();
    // 该站相对链接按「不带尾斜杠」解析（页内链接全是同目录平级），根页面要借一个占位段
    const url = MS + (href ? '/' + href : '');
    const base = MS + '/' + (href || 'index');
    const html = get(path.join(D, (href || 'index').replace(/\//g, '~') + '.html'), url);
    const m = main(html);
    const h1 = text((m.match(/<h1[^>]*>([\s\S]*?)<\/h1>/i) || [])[1]);
    if (!h1 || /404/i.test(h1)) continue;
    const t = depth === 1 ? h1 : topic;
    const first = text(((m.match(/<div class="content">([\s\S]*?)(?:<h2|<\/div>)/i) || [])[1] || ''));
    if (depth > 0) add('ms-general', h1, href, first, { group: t, kind: 'page', depth });
    const ks = kids(html);
    if (depth >= 1 && !ks.length) {
      // 没有子目录的正文页：小节标题也算术语（如 Graphics pipeline 的各阶段）
      for (const m2 of m.matchAll(/<h2[^>]*id="([^"]*)"[^>]*>([\s\S]*?)<\/h2>/gi)) add('ms-general', m2[2], href + '#' + m2[1], '', { group: t, kind: 'section', depth: depth + 1 });
    }
    if (depth >= 3) continue;
    for (const k of ks) {
      const u = new URL(k.href, base).pathname.replace(/^\/en-us\/windows\/uwp\/graphics-concepts\/?/, '');
      if (!u || seen.has(u)) continue;
      seen.add(u);
      q.push({ href: u, depth: depth + 1, topic: t });
    }
  }
}

// ---- ms-d3d12：dl/dt/dd ----
function msD3D12() {
  const html = get(path.join(DL, 'ms_d3d12/page.html'), SOURCES[1].url);
  for (const m of main(html).matchAll(/<dt[^>]*>([\s\S]*?)<\/dt>\s*<dd[^>]*>([\s\S]*?)<\/dd>/gi)) add('ms-d3d12', m[1], '', m[2], { kind: 'page' });
}

// ---- vk-spec：Glossary 章的 dlist（到同章「Common Abbreviations」小节为止） ----
function vkSpec() {
  const html = get(path.join(DL, 'vk_spec/vkspec.html'), 'https://registry.khronos.org/vulkan/specs/latest/html/vkspec.html');
  const at = html.indexOf('id="glossary"');
  if (at < 0) return;
  const end = html.indexOf('id="lexicon-common-abbreviations"', at);
  const seg = html.slice(at, end > 0 ? end : undefined);
  for (const m of seg.matchAll(/<dt[^>]*>([\s\S]*?)<\/dt>\s*<dd[^>]*>([\s\S]*?)<\/dd>/gi)) add('vk-spec', m[1], '', m[2], { kind: 'page' });
}

const glWiki = () => STATIC.forEach((n) => add('khronos-glwiki', n, '', '', { kind: 'page' }));

msGeneral(); msD3D12(); vkSpec(); glWiki();

fs.writeFileSync(path.join(DL, 'official.json'), JSON.stringify({
  note: '官方定义原文仅供中文转述参考，不得入库；仓库只落词条名清单 docs/kb/glossary-curriculum.json',
  generated: new Date().toISOString().slice(0, 10),
  sources: SOURCES.map(({ id, name, url }) => ({ id, name, url, taken: '词条名（事实）+ 中文转述；原文不入库' })),
  terms,
}, null, 1));
if (wantList) {
  const by = {};
  for (const t of terms) (by[t.src] = by[t.src] || []).push(t);
  for (const s of SOURCES) {
    console.log('## ' + s.id + ' (' + (by[s.id] || []).length + ')');
    console.log((by[s.id] || []).map((t) => (t.group ? '[' + t.group + '] ' : '') + t.name).join(' | '));
  }
}
console.log('official.json terms=' + terms.length + '  ' + SOURCES.map((s) => s.id + '=' + terms.filter((t) => t.src === s.id).length).join(' '));
