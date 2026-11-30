#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""2026-11-30：CDP 读官方 harness 里 ToyCar 三材质的 PBR/sheen/clearcoat 实况。"""
import json, os, subprocess, sys, time, socket
SKILL = os.environ.get("CDP_SKILL_DIR") or os.path.expandvars(r"%USERPROFILE%\.workbuddy\skills\browser-automation-cdp\scripts")
sys.path.insert(0, SKILL)
from cdp import CDPClient, CDPError
H = os.environ.get("NL_ALIGN_DIR") or os.path.dirname(os.path.abspath(__file__))
EDGE = os.environ.get("NL_EDGE") or os.path.expandvars(r"%ProgramFiles(x86)%\Microsoft\Edge\Application\msedge.exe")
PORT = 9228
HTTP_PORT = 8747
JS = r"""
(function(){
  const out = scene.materials.map(m => ({
    name: m.name, cls: m.getClassName(),
    metallic: m.metallic, roughness: m.roughness,
    useRoughnessFromMetallicTextureGreen: m.useRoughnessFromMetallicTextureGreen,
    useRoughnessFromMetallicTextureAlpha: m.useRoughnessFromMetallicTextureAlpha,
    useMetallnessFromMetallicTextureBlue: m.useMetallnessFromMetallicTextureBlue,
    sheen: m.sheen ? { isEnabled: m.sheen.isEnabled, color: m.sheen.color && m.sheen.color.asArray(),
                       roughness: m.sheen.roughness, intensity: m.sheen.intensity,
                       albedoScaling: m.sheen.albedoScaling, useRoughnessFromMainTexture: m.sheen.useRoughnessFromMainTexture } : null,
    clearCoat: m.clearCoat ? { isEnabled: m.clearCoat.isEnabled, intensity: m.clearCoat.intensity,
                               roughness: m.clearCoat.roughness,
                               useRoughnessFromMainTexture: m.clearCoat.useRoughnessFromMainTexture,
                               indexOfRefraction: m.clearCoat.indexOfRefraction } : null,
    subSurface: m.subSurface ? { isRefractionEnabled: m.subSurface.isRefractionEnabled,
                                 refractionIntensity: m.subSurface.refractionIntensity,
                                 useAlbedoToTintRefraction: m.subSurface.useAlbedoToTintRefraction,
                                 linkRefractionWithTransparency: m.subSurface.linkRefractionWithTransparency,
                                 refractionTexture: !!m.subSurface.refractionTexture } : null,
    textures: m.getActiveTextures ? m.getActiveTextures().map(t=>({name:t.name, aniso:t.anisotropicFilteringLevel, samplingMode:t.samplingMode, invertY:t.invertY, gammaSpace:t.gammaSpace, format:t._texture?t._texture.format:null, isRGBD:t._isRGBD})) : null,
    bumpLevel: m.bumpTexture ? m.bumpTexture.level : null,
    invertNormalMapX: m.invertNormalMapX, invertNormalMapY: m.invertNormalMapY,
    engineRenderW: engine.getRenderWidth(), engineRenderH: engine.getRenderHeight(),
    canvasW: document.querySelector('canvas').width, canvasH: document.querySelector('canvas').height,
    cssW: document.querySelector('canvas').clientWidth, cssH: document.querySelector('canvas').clientHeight,
    dpr: window.devicePixelRatio, hardwareScaling: engine.getHardwareScalingLevel(),
    enableSpecularAntiAliasing: m._enableSpecularAntiAliasing,
    specularAA_public: m.enableSpecularAntiAliasing,
    capsStandardDerivatives: engine.getCaps().standardDerivatives,
    useLegacySpecularEnergyConservation: m.useLegacySpecularEnergyConservation,
    definesKeys: (function(){ const d=m._materialDefines||m._defines||null; return d?Object.keys(d).filter(k=>d[k]).sort():null; })(),
    useRadianceOcclusion: m.useRadianceOcclusion, useHorizonOcclusion: m.useHorizonOcclusion,
    envIntensity: m.environmentIntensity,
    defines: m._defines ? Object.keys(m._defines).filter(k=>k.indexOf('SHEEN')>=0||k.indexOf('METALLICWORKFLOW')>=0||k.indexOf('SPECULAR')>=0) : null
  }));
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
    profile=os.path.join(os.environ.get("TEMP","."),"cdp-mat-profile")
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
