#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""2026-11-30：官方 Glass 材质折射/透明度细节 dump（albedo/alpha/ior/thinWalls）。"""
import json, os, subprocess, sys, time, socket
SKILL = os.environ.get("CDP_SKILL_DIR") or os.path.expandvars(r"%USERPROFILE%\.workbuddy\skills\browser-automation-cdp\scripts")
sys.path.insert(0, SKILL)
from cdp import CDPClient, CDPError
H = os.environ.get("NL_ALIGN_DIR") or os.path.dirname(os.path.abspath(__file__))
EDGE = os.environ.get("NL_EDGE") or os.path.expandvars(r"%ProgramFiles(x86)%\Microsoft\Edge\Application\msedge.exe")
PORT = 9229
HTTP_PORT = 8747
JS = r"""
(function(){
  const g = scene.materials.find(m => m.name === 'Glass');
  if (!g) return 'NO GLASS';
  const tex = g.subSurface && g.subSurface.refractionTexture;
  const o = {
    albedoColor: g.albedoColor ? g.albedoColor.asArray() : null,
    alpha: g.alpha, transparencyMode: g.transparencyMode,
    needDepthPrePass: g.needDepthPrePass, useAlphaFromAlbedoTexture: g.useAlphaFromAlbedoTexture,
    separateCullingPass: g.separateCullingPass,
    backFaceCulling: g.backFaceCulling, twoSidedLighting: g.twoSidedLighting,
    indexOfRefraction: g.indexOfRefraction,
    subSurface: g.subSurface ? {
      isRefractionEnabled: g.subSurface.isRefractionEnabled,
      refractionIntensity: g.subSurface.refractionIntensity,
      indexOfRefraction: g.subSurface.indexOfRefraction,
      invertRefractionY: g.subSurface.invertRefractionY,
      useAlbedoToTintRefraction: g.subSurface.useAlbedoToTintRefraction,
      linkRefractionWithTransparency: g.subSurface.linkRefractionWithTransparency,
      refractionTexture: !!tex, refractionTexSize: tex ? [tex.getSize().width, tex.getSize().height] : null,
      refractionTexName: tex ? tex.name : null
    } : null,
    metallic: g.metallic, roughness: g.roughness,
    useRoughnessFromMetallicTextureAlpha: g.useRoughnessFromMetallicTextureAlpha,
    useRoughnessFromMetallicTextureGreen: g.useRoughnessFromMetallicTextureGreen,
    hasMetallicTexture: !!g.metallicTexture,
    environmentIntensity: g.environmentIntensity,
    ambientColor: g.ambientColor ? g.ambientColor.asArray() : null,
    reflectionColor: g.reflectionColor ? g.reflectionColor.asArray() : null,
    defines: g._defines ? Object.keys(g._defines).filter(k=>/REFRACT|TRANSPAREN|THIN|SUBSURF|ALPHA/.test(k)) : null
  };
  return JSON.stringify(o);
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
    profile=os.path.join(os.environ.get("TEMP","."),"cdp-glass-profile")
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
        cli.send("Emulation.setDeviceMetricsOverride",
                 {"width":960,"height":540,"deviceScaleFactor":1,"mobile":False})
        cli.navigate("http://127.0.0.1:%d/harness.html?dbg=0&cam=Camera002&nonce=%d"%(HTTP_PORT,int(time.time()*1000)),timeout=40)
        st=""
        for _ in range(140):
            try: st=cli.evaluate("document.getElementById('err').textContent").get("value") or ""
            except CDPError: st=""
            if "SCENE-READY" in st: break
            time.sleep(0.5)
        time.sleep(2.0)
        print(cli.evaluate(JS).get("value"))
        return 0
    finally:
        try: proc.kill()
        except Exception: pass
        if srv:
            try: srv.kill()
            except Exception: pass
if __name__=="__main__":
    sys.exit(main())
