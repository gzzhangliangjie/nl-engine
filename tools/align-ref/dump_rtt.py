#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""2026-11-30：只读 dump 官方 transmission helper 的 opaqueSceneTexture（1024^2 HALF_FLOAT）
16x16 网格 RGB，用来判定官方玻璃折射实际采样到的区域内容。纯读，不改材质（改材质会触发
Babylon 传输材质重编译死锁 → loading logo）。"""
import json, os, subprocess, sys, time, socket
SKILL = os.environ.get("CDP_SKILL_DIR") or os.path.expandvars(r"%USERPROFILE%\.workbuddy\skills\browser-automation-cdp\scripts")
sys.path.insert(0, SKILL)
from cdp import CDPClient, CDPError
H = os.environ.get("NL_ALIGN_DIR") or os.path.dirname(os.path.abspath(__file__))
EDGE = os.environ.get("NL_EDGE") or os.path.expandvars(r"%ProgramFiles(x86)%\Microsoft\Edge\Application\msedge.exe")
PORT = 9234
HTTP_PORT = 8747

JS_ARM = r"""
(function(){
  window.__rt = {state:'arm'};
  const th = scene._transmissionHelper;
  if (!th) { window.__rt = {state:'NO HELPER'}; return 'armed?'; }
  const rt = th.getOpaqueTarget ? th.getOpaqueTarget() : th._opaqueRenderTarget;
  if (!rt) { window.__rt = {state:'NO RT'}; return 'armed?'; }
  const sz = rt.getSize ? rt.getSize() : null;
  let p;
  try { p = rt.readPixels(); } catch (e) { window.__rt = {state:'ERR '+e}; return 'armed?'; }
  if (p && typeof p.then === 'function') {
    p.then(function(px){
      const W = sz && sz.width ? sz.width : Math.round(Math.sqrt(px.length/4));
      const Hh = sz && sz.height ? sz.height : W;
      const N = 8, grid = [];
      for (let gy=0; gy<N; gy++){ const row=[]; for (let gx=0; gx<N; gx++){
        const x=Math.min(W-1,Math.floor((gx+0.5)*W/N)), y=Math.min(Hh-1,Math.floor((gy+0.5)*Hh/N));
        const i=(y*W+x)*4; row.push([px[i],px[i+1],px[i+2]]);
      } grid.push(row); }
      window.__rt = {state:'ok', W:W, H:Hh, len:px.length, grid:grid,
                     edge:{BL:[px[0],px[1],px[2]]}};
    }).catch(function(e){ window.__rt = {state:'rej '+e}; });
  } else if (p && p.length) {
    const W = sz && sz.width ? sz.width : Math.round(Math.sqrt(p.length/4));
    const i=((W-1)*W+0)*4;
    window.__rt = {state:'sync', W:W, len:p.length, BL:[p[i],p[i+1],p[i+2]]};
  } else {
    window.__rt = {state:'nonarray', t:Object.prototype.toString.call(p)};
  }
  return 'armed';
})()
"""

JS = r"""
(function(){
  const th = scene._transmissionHelper;
  if (!th) return 'NO HELPER';
  const rt = th.getOpaqueTarget ? th.getOpaqueTarget() : th._opaqueRenderTarget;
  if (!rt) return 'NO RT';
  const sz = rt.getSize();
  let px;
  try { px = rt.readPixels(); } catch (e) { return 'readPixels ERR ' + e; }
  if (!px) return 'readPixels null';
  let W = sz.width, Hh = sz.height;
  if (px.length !== W * Hh * 4) {
    const n = Math.round(Math.sqrt(px.length / 4));
    W = n; Hh = n;
  }
  const grid = [];
  const N = 16;
  for (let gy = 0; gy < N; gy++) {
    const row = [];
    for (let gx = 0; gx < N; gx++) {
      // 取格中心像素
      const x = Math.min(W - 1, Math.floor((gx + 0.5) * W / N));
      const y = Math.min(Hh - 1, Math.floor((gy + 0.5) * Hh / N));
      const i = (y * W + x) * 4;
      row.push([px[i], px[i+1], px[i+2]]);
    }
    grid.push(row);
  }
  // 另外给四条边中点 + 中心 + 底行中点附近 ±8 像素扫描（判 clamp 采样落点）
  const picks = {};
  const add = (k, x, y) => { const i=(y*W+x)*4; picks[k]=[px[i],px[i+1],px[i+2]]; };
  add('TL',0,0); add('TR',W-1,0); add('BL',0,Hh-1); add('BR',W-1,Hh-1);
  add('C',W>>1,Hh>>1); add('BOTTOM_MID',W>>1,Hh-1); add('TOP_MID',W>>1,0);
  add('LEFT_MID',0,Hh>>1); add('RIGHT_MID',W-1,Hh>>1);
  return JSON.stringify({size:[W,Hh], len: px.length, grid: grid, picks: picks});
})()
"""
def port_open(p):
    s=socket.socket(); s.settimeout(0.3)
    try: return s.connect_ex(("127.0.0.1",p))==0
    finally: s.close()
def main():
    srv=None
    if not port_open(HTTP_PORT):
        srv=subprocess.Popen([sys.executable,"-m","http.server",str(HTTP_PORT),"--bind","127.0.0.1"],
                             cwd=H,stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL)
        for _ in range(40):
            if port_open(HTTP_PORT): break
            time.sleep(0.25)
    profile=os.path.join(os.environ.get("TEMP","."),"cdp-ref-profile")
    proc=subprocess.Popen([EDGE,"--remote-debugging-port=%d"%PORT,
        "--remote-allow-origins=*","--user-data-dir="+profile,
        "--no-first-run","--no-default-browser-check","--enable-unsafe-swiftshader",
        "--window-size=960,540","about:blank"])
    try:
        cli=CDPClient(port=PORT,timeout=60)
        for _ in range(60):
            try:
                if cli.is_alive(): break
            except CDPError: pass
            time.sleep(0.5)
        cli.connect_page(cli.list_pages()[0]["id"])
        cli.send("Emulation.setDeviceMetricsOverride",
                 {"width":960,"height":540,"deviceScaleFactor":1,"mobile":False})
        cli.navigate("http://127.0.0.1:%d/harness.html?dbg=0&cam=Camera002&nonce=%d"%(HTTP_PORT,int(time.time()*1000)),timeout=40)
        st=""
        for _ in range(120):
            try: st=cli.evaluate("document.getElementById('err').textContent").get("value") or ""
            except CDPError: st=""
            if "SCENE-READY" in st: break
            time.sleep(0.5)
        time.sleep(3.0)
        cli.evaluate(JS_ARM)
        res = "{}"
        for _ in range(30):
            res = cli.evaluate("JSON.stringify(window.__rt || {})").get("value") or "{}"
            import json as _j
            try:
                st = _j.loads(res).get("state","")
            except Exception:
                st = ""
            if st and st != "arm": break
            time.sleep(0.5)
        open(H+r"\official-rtt-grid.json","w",encoding="utf-8").write(res)
        print(res[:600])
        print("saved official-rtt-grid.json")
        return 0
    finally:
        try: proc.kill()
        except Exception: pass
        if srv:
            try: srv.kill()
            except Exception: pass
if __name__=="__main__":
    sys.exit(main())
