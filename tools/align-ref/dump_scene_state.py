#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""原始数据查询（非截图）：ToyCar 场景 mesh/材质/subSurface/RTT 全量 dump。"""
import json
import os
import subprocess
import sys
import time

SKILL = os.environ.get("CDP_SKILL_DIR") or os.path.expandvars(r"%USERPROFILE%\.workbuddy\skills\browser-automation-cdp\scripts")
sys.path.insert(0, SKILL)
from cdp import CDPClient, CDPError  # noqa: E402

EDGE = os.environ.get("NL_EDGE") or os.path.expandvars(r"%ProgramFiles(x86)%\Microsoft\Edge\Application\msedge.exe")
PORT = 9225

JS = r"""
(function(){
  const out = {};
  out.meshes = scene.meshes.map(m => ({
    name: m.name, mat: m.material ? m.material.name : null,
    visibility: m.visibility, isVisible: m.isVisible,
    enabled: m.isEnabled(),
    abc_min: m.getBoundingInfo ? m.getBoundingInfo().boundingBox.minimumWorld.asArray() : null,
  }));
  out.customRenderTargets = scene.customRenderTargets.length;
  out.materials = scene.materials.map(m => {
    const o = { name: m.name, cls: m.getClassName(), alpha: m.alpha,
                transparencyMode: m.transparencyMode,
                envIntensity: m.environmentIntensity };
    if (m.subSurface) {
      const s = m.subSurface;
      o.ss = {
        isRefractionEnabled: s.isRefractionEnabled,
        hasRefractionTexture: !!s.refractionTexture,
        refractionTextureIsRTT: !!(s.refractionTexture && s.refractionTexture.isRenderTarget),
        useReflectionForRefraction: s.useReflectionForRefractionTexture ? true : false,
        tint: s.tintColor && s.tintColor.asArray ? s.tintColor.asArray() : null,
        ior: s.volumeIndexOfRefraction,
        minThickness: s.minimumThickness, maxThickness: s.maximumThickness,
        useAlbedoToTintRefraction: s.useAlbedoToTintRefraction,
        refractionIntensity: s.refractionIntensity,
        linkRefractionWithTransparency: s._linkRefractionWithTransparency,
      };
    }
    if (m.debugMode !== undefined) o.debugMode = m.debugMode;
    return o;
  });
  out.sceneEnvIntensity = scene.environmentIntensity;
  out.animGroups = scene.animationGroups.map(g => ({ name: g.name, targeted: g.targetedAnimations.length, from: g.from, to: g.to, current: g.currentFrame, playing: !g.isStopped }));
  out.cameras = scene.cameras.map(c => ({ name: c.name, cls: c.getClassName(), pos: c.position.asArray(), target: c.target ? c.target.asArray() : null, alpha: c.alpha, beta: c.beta, radius: c.radius }));
  return JSON.stringify(out);
})()
"""

def main():
    profile = os.path.join(os.environ.get("TEMP", "."), "cdp-dump-profile")
    proc = subprocess.Popen([
        EDGE,
        "--remote-debugging-port=%d" % PORT,
        "--remote-allow-origins=*",
        "--user-data-dir=" + profile,
        "--no-first-run", "--no-default-browser-check",
        "--enable-unsafe-swiftshader",
        "--window-size=1000,640",
        "about:blank",
    ])
    try:
        cli = CDPClient(port=PORT, timeout=30)
        up = False
        for _ in range(60):
            try:
                if cli.is_alive():
                    up = True
                    break
            except CDPError:
                pass
            time.sleep(0.5)
        if not up:
            print("FATAL: CDP 30s 未就绪")
            return 2
        pages = cli.list_pages()
        cli.connect_page(pages[0]["id"])
        cli.navigate("http://127.0.0.1:8747/harness.html?dbg=0&r=%d" % int(time.time() * 1000), timeout=30)
        status = ""
        for _ in range(80):
            try:
                status = cli.evaluate("document.getElementById('err').textContent").get("value") or ""
            except CDPError:
                status = ""
            if "SCENE-READY" in status:
                break
            time.sleep(0.5)
        time.sleep(2.0)
        res = cli.evaluate(JS).get("value")
        data = json.loads(res)
        print(json.dumps(data, indent=1))
        return 0
    finally:
        try:
            proc.kill()
        except Exception:
            pass

if __name__ == "__main__":
    sys.exit(main())
