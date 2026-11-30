#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""2026-11-30：读官方 opaqueSceneTexture（1024²）里相机实际渲染区域的布局：
getSize / getRenderSize / ignoreCameraViewport / camera.viewport，以及 readPixels 的
非黑 bbox + 32×32 亮度图（判定视口在方图中的位置与尺寸）。纯读。"""
import json, os, subprocess, sys, time, socket
SKILL = os.environ.get("CDP_SKILL_DIR") or os.path.expandvars(r"%USERPROFILE%\.workbuddy\skills\browser-automation-cdp\scripts")
sys.path.insert(0, SKILL)
from cdp import CDPClient, CDPError
H = os.environ.get("NL_ALIGN_DIR") or os.path.dirname(os.path.abspath(__file__))
EDGE = os.environ.get("NL_EDGE") or os.path.expandvars(r"%ProgramFiles(x86)%\Microsoft\Edge\Application\msedge.exe")
PORT = 9236
HTTP_PORT = 8747

ARM = r"""
(function(){
  window.__lay = {state:'arm'};
  const th = scene._transmissionHelper;
  if (!th) { window.__lay={state:'NO HELPER'}; return 'x'; }
  const rt = th.getOpaqueTarget ? th.getOpaqueTarget() : th._opaqueRenderTarget;
  if (!rt) { window.__lay={state:'NO RT'}; return 'x'; }
  const cam = scene.activeCamera;
  const meta = {
    getSize: rt.getSize ? [rt.getSize().width, rt.getSize().height] : null,
    renderSize: rt.getRenderSize ? [rt.getRenderSize(), rt.getRenderHeight ? rt.getRenderHeight() : null] : null,
    ignoreCameraViewport: rt.ignoreCameraViewport,
    activeCameraViewport: cam && cam.viewport ? [cam.viewport.x, cam.viewport.y, cam.viewport.width, cam.viewport.height] : null,
    engineRender: [engine.getRenderWidth(), engine.getRenderHeight()],
    rtType: rt._texture ? rt._texture.type : null,
    rtMips: rt._texture ? rt._texture.mipLevels : null
  };
  let p;
  try { p = rt.readPixels(); } catch(e) { window.__lay={state:'ERR '+e, meta:meta}; return 'x'; }
  if (!p || !p.then) { window.__lay={state:'nonpromise', meta:meta}; return 'x'; }
  p.then(function(px){
    const W = meta.getSize ? meta.getSize[0] : 1024;
    const Hh = meta.getSize ? meta.getSize[1] : 1024;
    let minx=W, maxx=-1, miny=Hh, maxy=-1;
    const step = 2;
    for (let y=0; y<Hh; y+=step) {
      for (let x=0; x<W; x+=step) {
        const i=(y*W+x)*4;
        if (px[i]>0.002 || px[i+1]>0.002 || px[i+2]>0.002) {
          if (x<minx) minx=x; if (x>maxx) maxx=x;
          if (y<miny) miny=y; if (y>maxy) maxy=y;
        }
      }
    }
    // 定点采样：风挡像素 (470,145) 的两套坐标，判定哪种与官方反推内容一致
    const picks = {};
    const add = (k, u, v) => {
      const x = Math.min(W-1, Math.max(0, Math.floor(u*W)));
      const y = Math.min(Hh-1, Math.max(0, Math.floor(v*Hh)));
      const i = (y*W+x)*4;
      picks[k] = {u:u, v:v, x:x, y:y, rgb:[+px[i].toFixed(4), +px[i+1].toFixed(4), +px[i+2].toFixed(4)]};
    };
    add('A_u_v',      0.51, 0.73);
    add('B_u_1mv',    0.51, 0.27);
    add('C_1mu_v',    0.49, 0.73);
    add('D_1mu_1mv',  0.49, 0.27);
    add('E_center',   0.5,  0.5);
    window.__picks = picks;
    // 全分辨率分类 bbox（绿车漆 / 红绒布），用于判定相机取景
    {
      const bb = {green:[W,Hh,-1,-1,0], red:[W,Hh,-1,-1,0], any:[W,Hh,-1,-1,0]};
      for (let y=0; y<Hh; y+=2) for (let x=0; x<W; x+=2) {
        const i=(y*W+x)*4; const R=px[i], G=px[i+1], B=px[i+2];
        if (R>0.002||G>0.002||B>0.002) {
          const a0=bb.any; if(x<a0[0])a0[0]=x; if(y<a0[1])a0[1]=y; if(x>a0[2])a0[2]=x; if(y>a0[3])a0[3]=y; a0[4]++;
        }
        if (G>R+0.03 && G>B+0.03 && G>0.1) {
          const a1=bb.green; if(x<a1[0])a1[0]=x; if(y<a1[1])a1[1]=y; if(x>a1[2])a1[2]=x; if(y>a1[3])a1[3]=y; a1[4]++;
        }
        if (R>G+0.05 && R>0.15) {
          const a2=bb.red; if(x<a2[0])a2[0]=x; if(y<a2[1])a2[1]=y; if(x>a2[2])a2[2]=x; if(y>a2[3])a2[3]=y; a2[4]++;
        }
      }
      window.__bb = bb;
    }
    // 64×64 降采样图（线性 → 直接给 0..255 的 gamma 值），用于目检 RTT 内容
    const NS = 64, img = [];
    for (let gy=0; gy<NS; gy++) {
      const row = [];
      for (let gx=0; gx<NS; gx++) {
        const x0 = Math.floor(gx*W/NS), x1 = Math.max(x0+1, Math.floor((gx+1)*W/NS));
        const y0 = Math.floor(gy*Hh/NS), y1 = Math.max(y0+1, Math.floor((gy+1)*Hh/NS));
        let r=0,g=0,bb=0,n=0;
        for (let y=y0; y<y1; y+=2) for (let x=x0; x<x1; x+=2) {
          const i=(y*W+x)*4; r+=px[i]; g+=px[i+1]; bb+=px[i+2]; n++;
        }
        const f = (v) => Math.min(255, Math.round(Math.pow(Math.max(0, v/n), 1/2.2) * 255));
        row.push([f(r), f(g), f(bb)]);
      }
      img.push(row);
    }
    window.__img = img;
    // 32×32 亮度图（0..9）
    const N=32, grid=[];
    for (let gy=0; gy<N; gy++) {
      const row=[];
      for (let gx=0; gx<N; gx++) {
        const x=Math.min(W-1, Math.floor((gx+0.5)*W/N)), y=Math.min(Hh-1, Math.floor((gy+0.5)*Hh/N));
        const i=(y*W+x)*4;
        const lum=0.2126*px[i]+0.7152*px[i+1]+0.0722*px[i+2];
        row.push(Math.min(9, Math.round(lum*20)));
      }
      grid.push(row);
    }
    window.__lay = {state:'ok', meta:meta, bbox:[minx,miny,maxx,maxy], picks:window.__picks, grid:grid, img:window.__img, bb:window.__bb};
  }).catch(function(e){ window.__lay={state:'rej '+e, meta:meta}; });
  return 'armed';
})()
"""
READ = "JSON.stringify(window.__lay || {})"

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
    profile=os.path.join(os.environ.get("TEMP","."),"cdp-rttlayout-profile")
    proc=subprocess.Popen([EDGE,"--remote-debugging-port=%d"%PORT,"--remote-allow-origins=*",
        "--user-data-dir="+profile,"--no-first-run","--no-default-browser-check",
        "--enable-unsafe-swiftshader","--window-size=960,540","about:blank"])
    try:
        cli=CDPClient(port=PORT,timeout=30)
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
        cli.evaluate(ARM)
        res="{}"
        import json as _j
        for _ in range(40):
            res = cli.evaluate(READ).get("value") or "{}"
            try: stt=_j.loads(res).get("state","")
            except Exception: stt=""
            if stt and stt!="arm": break
            time.sleep(0.5)
        print(res[:1800])
        open(H+r"\official-rtt-layout.json","w",encoding="utf-8").write(res)
        return 0
    finally:
        try: proc.kill()
        except Exception: pass
        if srv:
            try: srv.kill()
            except Exception: pass
if __name__=="__main__":
    sys.exit(main())
