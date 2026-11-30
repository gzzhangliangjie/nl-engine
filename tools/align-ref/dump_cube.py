#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""2026-11-30 M-IBL2：用 Babylon 自己的 readPixels 逐级 dump 官方 env cube 在
真实采样点（车顶/机盖/前脸）上的 texel 值（face×mip 0..8），用于判定
「mip 内容 vs lod vs decode 顺序」。
"""
import json, os, subprocess, sys, time, socket, math
SKILL = os.environ.get("CDP_SKILL_DIR") or os.path.expandvars(r"%USERPROFILE%\.workbuddy\skills\browser-automation-cdp\scripts")
sys.path.insert(0, SKILL)
from cdp import CDPClient, CDPError
H = os.environ.get("NL_ALIGN_DIR") or os.path.dirname(os.path.abspath(__file__))
EDGE = os.environ.get("NL_EDGE") or os.path.expandvars(r"%ProgramFiles(x86)%\Microsoft\Edge\Application\msedge.exe")
PORT = 9229
HTTP_PORT = 8747

# 采样点（屏幕坐标）与对应的引擎世界反射方向（由离线模型 r 提供，见下方 DIRS）
JS = r"""
(function(){
  const out = {};
  const t = scene.environmentTexture;
  out.meta = { type: t._texture ? t._texture.type : null,
               w: t.getSize().width, mips: t.mipmapCount || (t._texture ? t._texture.mipLevels : null),
               isCube: t.isCube, rgbd: t._isRGBD, invertY: t.invertY, gammaSpace: t.gammaSpace,
               lodScale: t.lodGenerationScale, lodOffset: t.lodGenerationOffset };
  const pts = [ {name:'roof', face: DIR_ROOF_FACE, u: DIR_ROOF_U, v: DIR_ROOF_V},
                {name:'hood', face: DIR_HOOD_FACE, u: DIR_HOOD_U, v: DIR_HOOD_V},
                {name:'front', face: DIR_FRONT_FACE, u: DIR_FRONT_U, v: DIR_FRONT_V} ];
  out.texels = {};
  // 同步读取不可行（readPixels 是 Promise），用异步收集
  window.__dumpDone = false;
  window.__dump = out;
  (async () => {
    for (const p of pts) {
      out.texels[p.name] = [];
      for (let lv = 0; lv <= 8; ++lv) {
        try {
          const res = await t.readPixels(p.face, lv);
          if (!res) { out.texels[p.name].push(null); continue; }
          const dim = Math.max(1, (out.meta.w >> lv));
          const col = Math.min(dim-1, Math.max(0, Math.floor(p.u * dim)));
          const row = Math.min(dim-1, Math.max(0, Math.floor(p.v * dim)));
          const idx = (row * dim + col) * 4;
          const arr = res.slice ? res.slice(idx, idx+4) : Array.from(res).slice(idx, idx+4);
          out.texels[p.name].push({ level: lv, dim: dim, col: col, row: row,
                                    raw: Array.from(arr), ctor: res.constructor && res.constructor.name });
        } catch (e) { out.texels[p.name].push({ level: lv, err: String(e) }); }
      }
    }
    window.__dumpDone = true;
  })();
  return JSON.stringify(out.meta);
})()
"""
JS_WAIT = "window.__dumpDone ? JSON.stringify(window.__dump) : 'PENDING'"

def port_open(p):
    s=socket.socket(); s.settimeout(0.3)
    try: return s.connect_ex(("127.0.0.1",p))==0
    finally: s.close()

def main(faceu_dir_json):
    # faceu_dir_json: {"roof": (face,u,v), ...}
    js = JS
    for k,(f,u,v) in faceu_dir_json.items():
        js = js.replace("DIR_%s_FACE"%k.upper(), str(f)).replace("DIR_%s_U"%k.upper(), repr(u)).replace("DIR_%s_V"%k.upper(), repr(v))
    srv=None
    if not port_open(HTTP_PORT):
        srv=subprocess.Popen([sys.executable,"-m","http.server",str(HTTP_PORT),"--bind","127.0.0.1"],
                             cwd=H,stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL)
        for _ in range(40):
            if port_open(HTTP_PORT): break
            time.sleep(0.25)
    profile=os.path.join(os.environ.get("TEMP","."),"cdp-cubedump-profile")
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
        meta = cli.evaluate(js).get("value")
        print("META:", meta)
        data=None
        for _ in range(60):
            r = cli.evaluate(JS_WAIT).get("value")
            if r and r != "PENDING":
                data=r; break
            time.sleep(0.5)
        if data:
            open(H+r"\official-cube-dump.json","w",encoding="utf-8").write(data)
            print("DUMP SAVED len=%d"%len(data))
        else:
            print("DUMP TIMEOUT")
        return 0
    finally:
        try: proc.kill()
        except Exception: pass
        if srv:
            try: srv.kill()
            except Exception: pass

if __name__ == "__main__":
    sys.exit(main(json.loads(sys.argv[1])))
