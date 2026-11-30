# -*- coding: utf-8 -*-
"""glossary 数据缓存戳 bump：改 glossary-data.js 后跑一次，强制浏览器拉新。用法：python tools/_gl_bump.py"""
import io, re
p = 'docs/kb/glossary.html'
s = io.open(p, encoding='utf-8').read()
m = re.search(r'glossary-data\.js\?v=(\d+)', s)
if not m:
    raise SystemExit('未找到缓存戳（script 标签被改？）')
v = int(m.group(1)) + 1
io.open(p, 'w', encoding='utf-8', newline='\n').write(s.replace(
    'glossary-data.js?v=%s' % m.group(1), 'glossary-data.js?v=%d' % v))
print('缓存戳 -> v%d' % v)
