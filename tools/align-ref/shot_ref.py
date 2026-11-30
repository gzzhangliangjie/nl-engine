#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""2026-11-30：重拍官方 Babylon harness 基准（视口锁 960x540 去除 CSS 拉伸歧义）
并 dump 相机真实参数（名称/fov/fovMode/引擎渲染尺寸/宽高比），作为唯一对照标准。"""
import json, os, subprocess, sys, time, shutil, socket

SKILL = os.environ.get("CDP_SKILL_DIR") or os.path.expandvars(r"%USERPROFILE%\.workbuddy\skills\browser-automation-cdp\scripts")
sys.path.insert(0, SKILL)
from cdp import CDPClient, CDPError

ROOT = os.environ.get("NL_ROOT") or os.path.abspath(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", ".."))
H = os.environ.get("NL_ALIGN_DIR") or os.path.dirname(os.path.abspath(__file__))
EDGE = os.environ.get("NL_EDGE") or os.path.expandvars(r"%ProgramFiles(x86)%\Microsoft\Edge\Application\msedge.exe")
PORT = 9226
HTTP_PORT = 8747
OUT = H + r"\official-ref-960x540.png"

def log(m): print(m, flush=True)

def ensure_assets():
    need = {
        "babylon.js": None,
        "babylonjs.loaders.min.js": None,
        "ToyCar.glb": ROOT + r"\assets\models\ToyCar.glb",
        "babylon_studio.env": ROOT + r"\assets\env\babylon_studio.env",
    }
    os.makedirs(os.path.join(H, 'assets'), exist_ok=True)
    for name, src in need.items():
        dst = os.path.join(H, 'assets', name)
        if src and not os.path.exists(dst):
            shutil.copy2(src, dst); log("copied %s" % name)
        if not os.path.exists(dst):
            log("MISSING %s -> download" % name)
            if name == "babylon.js":
                r = subprocess.run(["curl","-sL","--max-time","90","-o",dst,
                    "https://cdn.jsdelivr.net/npm/babylonjs@9.38.0/babylon.js"])
                log("curl babylon.js rc=%d size=%s" % (r.returncode,
                    os.path.getsize(dst) if os.path.exists(dst) else -1))
            elif name == "babylonjs.loaders.min.js":
                r = subprocess.run(["curl","-sL","--max-time","90","-o",dst,
                    "https://cdn.jsdelivr.net/npm/babylonjs-loaders@9.38.0/babylonjs.loaders.min.js"])
                log("curl loaders rc=%d size=%s" % (r.returncode,
                    os.path.getsize(dst) if os.path.exists(dst) else -1))

CAM_JS = r"""
(function(){
  const e = BABYLON.Engine.Instances && BABYLON.Engine.Instances[0] ? BABYLON.Engine.Instances[0] : null;
  const c = scene.activeCamera;
  const out = {
    cameraName: c && c.name, cameraClass: c && c.getClassName(),
    fov: c ? c.fov : null, fovMode: c ? c.fovMode : null,
    minZ: c ? c.minZ : null, maxZ: c ? c.maxZ : null,
    position: c && c.position ? c.position.asArray() : null,
    target: c && c.target ? c.target.asArray() : null,
    cameras: scene.cameras.map(x => x.name),
    engineRenderW: e ? e.getRenderWidth() : null,
    engineRenderH: e ? e.getRenderHeight() : null,
    aspect: e && c ? e.getAspectRatio(c) : null,
    canvasW: document.querySelector('canvas').width,
    canvasH: document.querySelector('canvas').height,
    cssW: document.querySelector('canvas').clientWidth,
    cssH: document.querySelector('canvas').clientHeight,
    dpr: window.devicePixelRatio,
    envRotation: scene.environmentRotation ? scene.environmentRotation.asArray() : null,
    envIntensity: scene.environmentIntensity,
    toneMapping: (e && e.imageProcessingConfiguration) ? !!e.imageProcessingConfiguration.toneMappingEnabled : null,
    exposure: (e && e.imageProcessingConfiguration) ? e.imageProcessingConfiguration.exposure : null,
    contrast: (e && e.imageProcessingConfiguration) ? e.imageProcessingConfiguration.contrast : null,
    sceneToneMapping: (scene.imageProcessingConfiguration) ? !!scene.imageProcessingConfiguration.toneMappingEnabled : null,
    camCount: scene.cameras.length
  };
  return JSON.stringify(out);
})()
"""

def port_open(p):
    s = socket.socket(); s.settimeout(0.3)
    try: return s.connect_ex(("127.0.0.1", p)) == 0
    finally: s.close()

def main():
    ensure_assets()
    if not os.path.exists(os.path.join(H, "assets", "babylon.js")):
        log("FATAL: babylon.js 缺失"); return 2
    srv = None
    if not port_open(HTTP_PORT):
        srv = subprocess.Popen([sys.executable, "-m", "http.server", str(HTTP_PORT), "--bind", "127.0.0.1"],
                               cwd=H, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        for _ in range(40):
            if port_open(HTTP_PORT): break
            time.sleep(0.25)
        log("http server started")
    profile = os.path.join(os.environ.get("TEMP", "."), "cdp-ref-profile")
    proc = subprocess.Popen([EDGE, "--remote-debugging-port=%d" % PORT,
        "--remote-allow-origins=*", "--user-data-dir=" + profile,
        "--no-first-run", "--no-default-browser-check", "--enable-unsafe-swiftshader",
        "--window-size=960,540", "about:blank"])
    cli = None
    try:
        cli = CDPClient(port=PORT, timeout=30)
        up = False
        for _ in range(60):
            try:
                if cli.is_alive(): up = True; break
            except CDPError: pass
            time.sleep(0.5)
        if not up: log("FATAL: CDP 未就绪"); return 2
        pages = cli.list_pages()
        cli.connect_page(pages[0]["id"])
        # 视口锁 960x540，消除 CSS 拉伸
        cli.send("Emulation.setDeviceMetricsOverride",
                 {"width": 960, "height": 540, "deviceScaleFactor": 1, "mobile": False})
        url = "http://127.0.0.1:%d/harness.html?dbg=0&cam=Camera002&nonce=%d" % (HTTP_PORT, int(time.time()*1000))
        cli.navigate(url, timeout=40)
        st = ""
        for _ in range(120):
            try: st = cli.evaluate("document.getElementById('err').textContent").get("value") or ""
            except CDPError: st = ""
            if "SCENE-READY" in st: break
            time.sleep(0.5)
        log("STATUS: " + st.replace("\n", " | ")[:400])
        if "SCENE-READY" not in st:
            log("FATAL: SCENE-READY 未到"); return 3
        time.sleep(3.0)
        info = cli.evaluate(CAM_JS).get("value")
        log("CAMINFO: " + str(info))
        with open(H + r"\official-ref-caminfo.json", "w", encoding="utf-8") as f:
            f.write(str(info))
        cli.screenshot(OUT)
        log("SHOT: %s size=%d" % (OUT, os.path.getsize(OUT) if os.path.exists(OUT) else -1))
        return 0
    finally:
        try: proc.kill()
        except Exception: pass
        if srv:
            try: srv.kill()
            except Exception: pass

if __name__ == "__main__":
    sys.exit(main())
