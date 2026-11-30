#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""2026-11-30：CDP 读 Babylon 三个 mesh 的 Position/Normal/UV 原始顶点数组样本，
与 glb accessor 逐值比对，判定 4° 法线差 / UV 差在 Babylon 侧还是我方 loader 侧。"""
import json, os, subprocess, sys, time, socket
SKILL = os.environ.get("CDP_SKILL_DIR") or os.path.expandvars(r"%USERPROFILE%\.workbuddy\skills\browser-automation-cdp\scripts")
sys.path.insert(0, SKILL)
from cdp import CDPClient, CDPError
H = os.environ.get("NL_ALIGN_DIR") or os.path.dirname(os.path.abspath(__file__))
EDGE = os.environ.get("NL_EDGE") or os.path.expandvars(r"%ProgramFiles(x86)%\Microsoft\Edge\Application\msedge.exe")
PORT = 9232
HTTP_PORT = 8747

JS = r"""
(function(){
  const out = {};
  const kinds = { pos: BABYLON.VertexBuffer.PositionKind,
                  nrm: BABYLON.VertexBuffer.NormalKind,
                  uv:  BABYLON.VertexBuffer.UVKind };
  for (const name of ["ToyCar","Fabric","Glass"]) {
    const m = scene.meshes.find(x => x.name === name);
    if (!m) { out[name] = null; continue; }
    const rec = { nverts: m.getTotalVertices() };
    for (const k in kinds) {
      const arr = m.getVerticesData(kinds[k]);
      if (!arr) { rec[k] = null; continue; }
      rec[k+"_len"] = arr.length;
      rec[k+"_first"] = Array.from(arr.slice(0, 12));
      let mn = Infinity, mx = -Infinity;
      for (let i = 0; i < arr.length; ++i) { const v = arr[i]; if (v < mn) mn = v; if (v > mx) mx = v; }
      rec[k+"_min"] = mn; rec[k+"_max"] = mx;
    }
    out[name] = rec;
  }
  return JSON.stringify(out);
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
    profile=os.path.join(os.environ.get("TEMP","."),"cdp-vtx-profile")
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
        time.sleep(2.0)
        res = cli.evaluate(JS).get("value")
        open(H+r"\babylon-vertices.json","w",encoding="utf-8").write(res or "")
        print(res[:1500] if res else "NO RESULT")
        return 0
    finally:
        try: proc.kill()
        except Exception: pass
        if srv:
            try: srv.kill()
            except Exception: pass

if __name__=="__main__":
    sys.exit(main())
