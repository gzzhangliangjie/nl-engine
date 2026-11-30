#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""2026-11-30 M-IBL2：dump 官方 environmentBRDF 纹理（LUT）在若干 (NdotV,rough) 的像素，
与我方 assets/brdf/babylon_ms_brdf.f32 同 UV 对比，判定 RGBD 解码口径。"""
import json, os, subprocess, sys, time, socket
SKILL = os.environ.get("CDP_SKILL_DIR") or os.path.expandvars(r"%USERPROFILE%\.workbuddy\skills\browser-automation-cdp\scripts")
sys.path.insert(0, SKILL)
from cdp import CDPClient, CDPError
H = os.environ.get("NL_ALIGN_DIR") or os.path.dirname(os.path.abspath(__file__))
EDGE = os.environ.get("NL_EDGE") or os.path.expandvars(r"%ProgramFiles(x86)%\Microsoft\Edge\Application\msedge.exe")
PORT = 9230
HTTP_PORT = 8747

JS = r"""
(function(){
  // 找 environmentBRDF 纹理：材质内部 / scene 级都试
  let tex = scene.environmentBRDFTexture || null;
  const m = scene.materials.find(x => x.getClassName().indexOf('PBR')>=0);
  if (!tex && m) tex = m._environmentBRDFTexture || (m.getScene && null);
  const out = { found: !!tex };
  if (tex) {
    out.name = tex.name; out.w = tex.getSize().width; out.h = tex.getSize().height;
    out.isRGBD = tex._isRGBD; out.gammaSpace = tex.gammaSpace; out.type = tex._texture ? tex._texture.type : null;
  }
  window.__lutDone = false; window.__lut = out;
  if (!tex) { window.__lutDone = true; return JSON.stringify(out); }
  (async () => {
    const pts = [[0.95,1.0],[0.95,0.5],[0.5,0.5],[0.95,0.05],[0.05,0.05]];
    out.samples = [];
    for (let i=0;i<pts.length;i++) {
      const [u,v] = pts[i];
      try {
        const px = await tex.readPixels(0,0);
        const W = tex.getSize().width, H = tex.getSize().height;
        const x = Math.min(W-1, Math.floor(u*W)), y = Math.min(H-1, Math.floor(v*H));
        const idx = (y*W+x)*4;
        out.samples.push({uv:pts[i], raw: Array.from(px.slice(idx, idx+4)), ctor: px.constructor.name});
      } catch(e) { out.samples.push({uv:pts[i], err:String(e)}); }
    }
    window.__lutDone = true;
  })();
  return JSON.stringify(out);
})()
"""
JS_WAIT = "window.__lutDone ? JSON.stringify(window.__lut) : 'PENDING'"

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
    profile=os.path.join(os.environ.get("TEMP","."),"cdp-lut-profile")
    proc=subprocess.Popen([EDGE,"--remote-debugging-port=%d"%PORT,"--remote-allow-origins=*",
        "--user-data-dir="+profile,"--no-first-run","--no-default-browser-check",
        "--enable-unsafe-swiftshader","--window-size=1000,640","about:blank"])
    try:
        cli=CDPClient(port=PORT,timeout=30)
        for _ in range(60):
            try:
                if cli.is_alive(): break
            except CDPError: pass
            time.sleep(0.5)
        cli.connect_page(cli.list_pages()[0]["id"])
        cli.navigate("http://127.0.0.1:%d/harness.html?dbg=0&cam=Camera002&nonce=%d"%(HTTP_PORT,int(time.time()*1000)),timeout=40)
        st=""
        for _ in range(140):
            try: st=cli.evaluate("document.getElementById('err').textContent").get("value") or ""
            except CDPError: st=""
            if "SCENE-READY" in st: break
            time.sleep(0.5)
        time.sleep(3.0)
        print("META:", cli.evaluate(JS).get("value"))
        for _ in range(60):
            r=cli.evaluate(JS_WAIT).get("value")
            if r and r!="PENDING":
                print("SAMPLES:", r)
                open(H+r"\official-lut-dump.json","w",encoding="utf-8").write(r)
                break
            time.sleep(0.5)
        return 0
    finally:
        try: proc.kill()
        except Exception: pass
        if srv:
            try: srv.kill()
            except Exception: pass

if __name__=="__main__":
    sys.exit(main())
