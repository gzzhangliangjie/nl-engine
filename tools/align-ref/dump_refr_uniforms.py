#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""2026-11-30：CDP 读官方 Babylon 玻璃材质实际 bind 时上传的
vRefractionInfos / refractionMatrix / vRefractionMicrosurfaceInfos 等 uniform 实参。"""
import json, os, subprocess, sys, time, socket
SKILL = os.environ.get("CDP_SKILL_DIR") or os.path.expandvars(r"%USERPROFILE%\.workbuddy\skills\browser-automation-cdp\scripts")
sys.path.insert(0, SKILL)
from cdp import CDPClient, CDPError
H = os.environ.get("NL_ALIGN_DIR") or os.path.dirname(os.path.abspath(__file__))
EDGE = os.environ.get("NL_EDGE") or os.path.expandvars(r"%ProgramFiles(x86)%\Microsoft\Edge\Application\msedge.exe")
PORT = 9235
HTTP_PORT = 8747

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
    profile=os.path.join(os.environ.get("TEMP","."),"cdp-refruniform-profile")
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
        cli.navigate("http://127.0.0.1:%d/harness.html?dbg=0&cam=Camera002&dumprefr=1&nonce=%d"%(HTTP_PORT,int(time.time()*1000)),timeout=40)
        st=""
        for _ in range(120):
            try: st=cli.evaluate("document.getElementById('err').textContent").get("value") or ""
            except CDPError: st=""
            if "SCENE-READY" in st: break
            time.sleep(0.5)
        time.sleep(3.0)
        JS = r"""
(function(){
  const m = scene.getMaterialByName('Glass');
  const car = scene.getMaterialByName('ToyCar');
  const amb = {
    sceneAmbientColor: scene.ambientColor ? scene.ambientColor.asArray() : null,
    carAmbientColor: car && car.ambientColor ? car.ambientColor.asArray() : null,
    carGlobalAmbient: car && car._globalAmbientColor ? car._globalAmbientColor.asArray() : null,
    sceneEnvIntensity: scene.environmentIntensity,
    sceneLights: scene.lights ? scene.lights.length : null,
    imageProcessing: scene.imageProcessingConfiguration ? {
      toneMappingEnabled: scene.imageProcessingConfiguration.toneMappingEnabled,
      exposure: scene.imageProcessingConfiguration.exposure,
      contrast: scene.imageProcessingConfiguration.contrast,
      applyByPostProcess: scene.imageProcessingConfiguration.applyByPostProcess
    } : null
  };
  window.__amb = amb;
  if (!m) return 'NO GLASS';
  const sub = m.subSurface;
  const tex = (m._refractionTexture) ? m._refractionTexture
            : (sub && sub.refractionTexture) ? sub.refractionTexture : null;
  const out = {
    materialRefractionTexture: m._refractionTexture ? m._refractionTexture.name : null,
    subRefractionTexture: (sub && sub.refractionTexture) ? sub.refractionTexture.name : null,
    level: tex ? tex.level : null,
    isCube: tex ? tex.isCube : null,
    depth: tex ? tex.depth : null,
    invertY: tex ? tex.invertY : null,
    lodGenScale: tex ? tex.lodGenerationScale : null,
    lodGenOffset: tex ? tex.lodGenerationOffset : null,
    volumeIndexOfRefraction: sub ? sub.volumeIndexOfRefraction : null,
    indexOfRefraction: m.indexOfRefraction,
    invertRefractionY: sub ? sub.invertRefractionY : null,
    refractionIntensity: sub ? sub.refractionIntensity : null,
    useAlbedoToTintRefraction: sub ? sub.useAlbedoToTintRefraction : null,
    minThickness: sub ? sub.minimumThickness : null,
    maxThickness: sub ? sub.maximumThickness : null,
    tintColor: sub && sub.tintColor ? sub.tintColor.asArray() : null,
    matrix: tex && tex.getReflectionTextureMatrix ? tex.getReflectionTextureMatrix().asArray() : null,
    matrixIdentity: tex && tex.getReflectionTextureMatrix ? tex.getReflectionTextureMatrix().isIdentity() : null,
    texSize: tex && tex.getSize ? [tex.getSize().width, tex.getSize().height] : null,
    texMips: tex ? (tex._texture ? tex._texture.mipLevels : null) : null,
    defines: m._defines ? Object.keys(m._defines).filter(function(k){return /REFRACT|SS_|TRANSP/i.test(k);}).map(function(k){return k+'='+m._defines[k];}).join(',') : null
  };
  return JSON.stringify({refr: out, ambient: amb});
})()
"""
        res = cli.evaluate(JS).get("value")
        print("REFR-UNIFORMS:", res)
        open(H+r"\official-refr-uniforms.json","w",encoding="utf-8").write(res or "")
        return 0
    finally:
        try: proc.kill()
        except Exception: pass
        if srv:
            try: srv.kill()
            except Exception: pass
if __name__=="__main__":
    sys.exit(main())
