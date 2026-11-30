# -*- coding: utf-8 -*-
"""术语字典静态服务（仓库根，8799 端口）——响应带 no-cache 头，改完刷新即见新数据。
用法：python tools/serve_kb.py   （等价替代 python -m http.server 8799 + 缓存戳 bump 组合）
"""
import http.server, socketserver

class NoCacheHandler(http.server.SimpleHTTPRequestHandler):
    def end_headers(self):
        self.send_header('Cache-Control', 'no-cache, no-store, must-revalidate')
        self.send_header('Pragma', 'no-cache')
        self.send_header('Expires', '0')
        super().end_headers()

socketserver.TCPServer.allow_reuse_address = True
with socketserver.TCPServer(('127.0.0.1', 8799), NoCacheHandler) as httpd:
    print('serving repo root at http://127.0.0.1:8799 (no-cache)')
    httpd.serve_forever()
