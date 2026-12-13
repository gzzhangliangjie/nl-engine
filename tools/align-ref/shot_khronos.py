#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""2026-12-11：Khronos 官方 glTF-Sample-Viewer（钉死发布版）本地实跑抓图 + 相机 / env / lighting
实参 dump（AGENTS 对齐纪律第 11 条 ②③：相机参数从跑起来的官方 App 里读实参，不靠复刻 fit 算法）。

- 发布版与环境图来自 prepare_assets.py（manifest 的 khronos-viewer/*，按 commit 钉死 + git blob 核对）
- 官方 App 对 https://raw.githubusercontent.com 的请求由 CDP Fetch 拦截本地应答，其余 https 一律拒绝：
    model-index.json -> []        官方 src/model_path_provider.js populateDictionary 用 for...of 遍历，必须数组
    <environmentsBasePath>/<name> -> khronos-viewer/env/neutral.*
                                  官方 src/main.js environmentsBasePath；启动时硬选 Cannon_Exterior，
                                  同样喂 neutral（换成 neutral 之后才是正式口径）
- 每次全新 Edge profile：IndexedDB 为空，相机 = 官方缺省 fitView，不继承旧位姿
- 画布锁 W x H、DPR 1：先量菜单占宽，再锁视口重载，fit 发生在最终尺寸
- 资产加载完成信号：IndexedDB ui-state 出现 cameraPose（官方 src/logic/ui_state_persistence.js：
  isLoading 期间不落盘，加载后才写 assetSnapshot.cameraPose）。读之前先用不建库的
  indexedDB.databases() 等官方把库建好——抢先 open 会建出没有 object store 的空库，
  官方同版本再开不触发 onupgradeneeded，它的 store 就永远建不出来
- 页面异常 / 控制台错误 / 对话框全程记录，等待超时随诊断一起打印，不空等

用法：
    python shot_khronos.py <model.glb> <out 前缀> [宽=1055] [高=1202] [tonemap 标题] [urlYaw=0] [urlPitch=0]
  urlYaw/urlPitch：官方 viewer 原生 URL 机位参数（角度制）——bundle 里 index*.js 明确读
  new URLSearchParams(location.search) 的 yaw/pitch/distance，加载后调 userCamera.orbit()。
  这是官方自己的机位入口：给度数即转出多面斜机位，位姿由官方 App 自己算、getPose() dump 回（弧度）。
  0/0 = 官方缺省 fitView（现有行为不变）。
  2026-12-13 纠正：原 orbit 拖拽参数（模拟 mousedown/mousemove）在 headless 下位姿不落盘（yaw/pitch 恒 0），
  改走官方 URL 参数正路；getPose().yaw = rotAroundY(弧度) = -urlYaw*π/180，pitch 同理。
输出：<out 前缀>.png（画布像素）、<out 前缀>.json（位姿 / lighting / 画布 / env 请求 / 页面错误）
退出码：0 成功；2 环境 / 参数问题；3 页面没就绪（附诊断）
"""
import base64
import hashlib
import json
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import time

SKILL = os.environ.get("CDP_SKILL_DIR") or os.path.expandvars(r"%USERPROFILE%\.workbuddy\skills\browser-automation-cdp\scripts")
sys.path.insert(0, SKILL)
from cdp import CDPClient, CDPError

ROOT = os.environ.get("NL_ROOT") or os.path.abspath(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", ".."))
H = os.environ.get("NL_ALIGN_DIR") or os.path.dirname(os.path.abspath(__file__))
EDGE = os.environ.get("NL_EDGE") or os.path.expandvars(r"%ProgramFiles(x86)%\Microsoft\Edge\Application\msedge.exe")
PORT = 9238; HTTP_PORT = 8747          # HTTP 与 shot_ref / shot_timeseries 共用同一个本地服务
VIEWER = "assets/khronos-viewer"       # manifest 的 khronos-viewer/*（prepare_assets.py 落盘处）
RAW_ENV = "https://raw.githubusercontent.com/KhronosGroup/glTF-Sample-Environments/"
SERVED = {".hdr": "neutral.hdr", ".jpg": "neutral.jpg", ".license": "neutral.hdr.license"}

def log(m): print(m, flush=True)

def port_open(p):
    s = socket.socket(); s.settimeout(0.3)
    try: return s.connect_ex(("127.0.0.1", p)) == 0
    finally: s.close()

def js(text):
    return json.dumps(text)


class EventWS:
    """包住 skill 的 WSClient：CDP 事件在这里就地分发，CDPClient.send 只看得到命令响应
    （CDPClient.send 把事件当「其它消息」跳过，Fetch.requestPaused 就永远没人应答）。"""

    def __init__(self, ws, on_event):
        self._ws, self._on_event = ws, on_event

    def recv_text(self, timeout=None):
        end = time.time() + (timeout or 60)
        while True:
            raw = self._ws.recv_text(timeout=max(0.05, end - time.time()))
            msg = json.loads(raw)
            if "method" not in msg:
                return raw
            self._on_event(msg["method"], msg.get("params", {}))

    def __getattr__(self, name):
        return getattr(self._ws, name)


class NotReady(Exception):
    pass


class Viewer:
    """页面会话：命令走 CDPClient，事件在这里应答 / 记录。"""

    def __init__(self, cli, env_dir):
        self.cli, self.env_dir = cli, env_dir
        self.page_errors, self.env_fetches, self.blocked = [], [], []
        self.n = 900000                      # 事件内自发命令的 id，远离 CDPClient 的计数
        cli.ws = EventWS(cli.ws, self.on_event)

    def fire(self, method, params):
        """事件处理里只发不等：等响应会嵌套在 CDPClient.send 的收包循环里。"""
        self.n += 1
        self.cli.ws._ws.send_text(json.dumps({"id": self.n, "method": method, "params": params}))

    def error(self, kind, text):
        line = "[%s] %s" % (kind, str(text)[:500])
        if line not in self.page_errors:
            self.page_errors.append(line)

    def on_event(self, method, p):
        if method == "Fetch.requestPaused":
            url = p["request"]["url"]
            try:
                if url.endswith("/Models/model-index.json"):
                    self.fulfill(p["requestId"], b"[]", "application/json")
                elif url.startswith(RAW_ENV):
                    # 官方请求的是 <environmentsBasePath>/<分支目录>/<name>；只按文件名记账与应答
                    name = url[len(RAW_ENV):].rsplit("/", 1)[-1]
                    if name.endswith(".hdr"):
                        self.env_fetches.append(name)
                    ext = ".license" if name.endswith(".license") else name[name.rfind("."):]
                    path = os.path.join(self.env_dir, SERVED.get(ext, "neutral.hdr"))
                    self.fulfill(p["requestId"], open(path, "rb").read() if os.path.isfile(path) else b"",
                                 "application/octet-stream")
                else:
                    self.blocked.append(url[:120])
                    self.fire("Fetch.failRequest", {"requestId": p["requestId"], "errorReason": "BlockedByClient"})
            except Exception as e:  # noqa: BLE001 - 应答失败也要放行请求，否则页面卡在暂停的请求上
                self.error("FETCH", "%s -> %r" % (url, e))
                self.fire("Fetch.failRequest", {"requestId": p["requestId"], "errorReason": "Failed"})
        elif method == "Runtime.exceptionThrown":
            d = p["exceptionDetails"]
            self.error("EXC", d.get("exception", {}).get("description") or d.get("text"))
        elif method == "Runtime.consoleAPICalled" and p["type"] in ("error", "warning"):
            self.error("CONSOLE." + p["type"], " ".join(
                str(a.get("value", a.get("description", ""))) for a in p.get("args", [])))
        elif method == "Log.entryAdded" and p["entry"]["level"] == "error":
            self.error("LOG", "%s %s" % (p["entry"].get("url", "")[-60:], p["entry"].get("text")))
        elif method == "Page.javascriptDialogOpening":
            self.error("DIALOG", p.get("message"))    # 对话框会卡住页面主线程：记下来并关掉
            self.fire("Page.handleJavaScriptDialog", {"accept": False})

    def fulfill(self, rid, data, mime):
        self.fire("Fetch.fulfillRequest", {
            "requestId": rid, "responseCode": 200,
            "responseHeaders": [{"name": "Content-Type", "value": mime},
                                {"name": "Access-Control-Allow-Origin", "value": "*"}],
            "body": base64.b64encode(data).decode("ascii")})

    def eval(self, expression, promise=False, timeout=15):
        """单次求值，硬超时；promise=True 等 promise 落定（表达式自己带兜底超时）。"""
        res = self.cli.send("Runtime.evaluate", {"expression": expression, "returnByValue": True,
                                                 "awaitPromise": promise}, timeout=timeout)
        if res.get("exceptionDetails"):
            d = res["exceptionDetails"]
            raise CDPError("JS 执行异常：%s" % (d.get("exception", {}).get("description") or d.get("text")))
        return res.get("result", {}).get("value")

    def wait(self, expression, pred, seconds, what, promise=False):
        """轮询到 pred(值) 为真；超时抛 NotReady（附页面诊断），不无限等。"""
        deadline, last = time.time() + seconds, None
        while time.time() < deadline:
            try:
                last = self.eval(expression, promise)
                if pred(last):
                    return last
            except CDPError as e:
                last = "CDPError: %s" % e
            time.sleep(0.4)
        raise NotReady("等 %s 超时（%ss），最后读数 %r" % (what, seconds, last))

    def shot(self, clip=None):
        params = {"format": "png"}
        if clip:
            params["clip"] = dict(clip, scale=1)
        return base64.b64decode(self.cli.send("Page.captureScreenshot", params)["data"])


CANVAS_JS = r"""(() => { const c = document.getElementById('canvas'); if (!c) return null;
  const r = c.getBoundingClientRect();
  return {w: c.width, h: c.height, cw: c.clientWidth, ch: c.clientHeight, x: r.left, y: r.top,
          dpr: window.devicePixelRatio, iw: window.innerWidth, ih: window.innerHeight}; })()"""
CLICK_TAB_JS = r"""((text) => { const b = [...document.querySelectorAll('button')].find(
    e => e.textContent.trim() === text); if (!b) return 'NO TAB'; b.click(); return 'OK'; })(%s)"""
SET_SELECT_JS = r"""((value) => { const el = [...document.querySelectorAll('select')].find(
    e => [...e.options].some(o => o.value === value)); if (!el) return 'NO SELECT FOR ' + value;
  Object.getOwnPropertyDescriptor(HTMLSelectElement.prototype, 'value').set.call(el, value);
  el.dispatchEvent(new Event('change', {bubbles: true})); return 'OK'; })(%s)"""
# 官方建库之前不 open（见文件头）；表达式自带 4s 兜底，promise 不会永不落定
POSE_JS = r"""(async () => { const t = new Promise(r => setTimeout(() => r("IDB-TIMEOUT"), 4000));
  const read = (async () => {
    if (!(await indexedDB.databases()).some(d => d.name === 'gltf-sample-viewer')) return null;
    const db = await new Promise((res, rej) => { const r = indexedDB.open('gltf-sample-viewer', 1);
      r.onsuccess = () => res(r.result); r.onerror = () => rej(r.error); });
    return await new Promise((res, rej) => { const g = db.transaction('dropped-assets', 'readonly')
      .objectStore('dropped-assets').get('ui-state'); g.onsuccess = () => res(g.result ?? null);
      g.onerror = () => rej(g.error); }); })();
  return await Promise.race([read, t]); })()"""
# lighting 不在 IndexedDB 里（官方只持久化相机/页签），从 Display 页签组件的 store 订阅里读活值
LIGHT_JS = r"""(() => { const el = document.querySelector('select[aria-label="Active Environment"]');
  if (!el) return null; const key = Object.keys(el).find(k => k.startsWith('__reactFiber$'));
  const want = o => o && typeof o === 'object' && 'toneMap' in o && 'rotation' in o && 'iblIntensity' in o;
  let f = el[key];
  while (f) { let h = f.memoizedState, g = 0;
    while (h && g++ < 300) { const v = h.memoizedState;
      for (const c of [v, v && v.value, v && v.inst && v.inst.value]) if (want(c)) return JSON.parse(JSON.stringify(c));
      h = h.next; }
    f = f.return; }
  return null; })()"""
PANEL_TEXT_JS = r"""(() => { const s = document.querySelector('select[aria-label="Active Environment"]');
  return s ? s.closest('form, aside, section, div[class*="overflow"]').innerText.slice(0, 1500)
           : document.body.innerText.slice(0, 1500); })()"""
BODY_TEXT_JS = "document.body ? document.body.innerText.slice(0, 600) : 'NO BODY'"


def orbit_drag(cli, m, dx, dy):
    """按官方 mousedown→mousemove→onOrbit 链真实拖拽，转出多面斜机位。

    官方 bundle 的 p0(e,t) 输入绑定：左键 mousedown 置 d={kind:'orbit'}；
    第一次 mousemove 只记 d.x/d.y（不产生 delta），第二次起 deltaPhi=pageX-d.x、deltaTheta=pageY-d.y
    传给 onOrbit→userCamera.orbit：rotAroundY += -deltaPhi/180、rotAroundX += -deltaTheta/180。
    所以必须发 >=2 次 mousemove；拖完等官方 IndexedDB 落盘新的 cameraPose，再从 POSE_JS 读回。
    坐标用 canvas 中心（m.x/m.y 是视口坐标，取 canvas 内部中心更稳），全程 CDP Input 域，
    相机实参由官方 App 自己算，脚本不写死 yaw/pitch。
    """
    cx = m["x"] + m["cw"] / 2.0
    cy = m["y"] + m["ch"] / 2.0

    def mouse(t, x, y, btn, buttons):
        cli.send("Input.dispatchMouseEvent", {"type": t, "x": x, "y": y,
                  "button": btn, "buttons": buttons, "clickCount": 1})

    mouse("mouseMoved", cx, cy, "none", 0)       # 先让 hover 落到 canvas
    mouse("mousePressed", cx, cy, "left", 1)     # d={kind:'orbit'}
    mouse("mouseMoved", cx, cy, "none", 1)       # 第 1 次 move：记基线 d.x/d.y
    mouse("mouseMoved", cx + dx, cy + dy, "none", 1)  # 第 2 次 move：产生 deltaPhi/deltaTheta
    mouse("mouseReleased", cx + dx, cy + dy, "left", 0)


def main():
    if len(sys.argv) < 3:
        log(__doc__); return 2
    model, prefix = sys.argv[1], sys.argv[2]
    width = int(sys.argv[3]) if len(sys.argv) > 3 else 1055
    height = int(sys.argv[4]) if len(sys.argv) > 4 else 1202
    tonemap = sys.argv[5] if len(sys.argv) > 5 else "ACES Filmic Tone Mapping (Hill)"
    # 官方 viewer 原生 URL 机位参数（角度制）；替代失效的模拟拖拽。0/0=缺省 fitView。
    url_yaw = float(sys.argv[6]) if len(sys.argv) > 6 else 0.0
    url_pitch = float(sys.argv[7]) if len(sys.argv) > 7 else 0.0

    index = os.path.join(H, VIEWER, "index.html")
    if not os.path.exists(index):
        log("FATAL: %s 缺失，先跑 python tools/align-ref/prepare_assets.py" % index); return 2
    src = os.path.join(ROOT, "assets", "models", model)
    if not os.path.exists(src):
        log("FATAL: 模型缺失 %s" % src); return 2
    dst = os.path.join(H, "assets", "models", model)
    os.makedirs(os.path.dirname(dst), exist_ok=True)
    if not os.path.exists(dst) or os.path.getmtime(dst) < os.path.getmtime(src):
        shutil.copy2(src, dst)

    srv = None
    if not port_open(HTTP_PORT):
        srv = subprocess.Popen([sys.executable, "-m", "http.server", str(HTTP_PORT), "--bind", "127.0.0.1"],
                               cwd=H, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        for _ in range(40):
            if port_open(HTTP_PORT): break
            time.sleep(0.25)
    profile = tempfile.mkdtemp(prefix="cdp-khronos-")    # 全新 profile：IndexedDB 为空
    proc = subprocess.Popen([EDGE, "--remote-debugging-port=%d" % PORT,
        "--remote-allow-origins=*", "--user-data-dir=" + profile,
        "--no-first-run", "--no-default-browser-check", "--enable-unsafe-swiftshader",
        "--window-size=%d,%d" % (width + 460, height + 160), "about:blank"],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    cli = None
    try:
        cli = CDPClient(port=PORT, timeout=30)
        for _ in range(60):
            try:
                if cli.is_alive(): break
            except CDPError: pass
            time.sleep(0.5)
        cli.connect_page(cli.list_pages()[0]["id"])
        for d in ("Page", "Runtime", "Log"):
            cli.send(d + ".enable")
        v = Viewer(cli, os.path.join(H, VIEWER, "env"))
        cli.send("Fetch.enable", {"patterns": [{"urlPattern": "https://*"}]})
        url = "http://127.0.0.1:%d/%s/index.html?model=http://127.0.0.1:%d/assets/models/%s" % (
            HTTP_PORT, VIEWER, HTTP_PORT, model)
        # 官方原生 URL 机位：bundle 读 yaw/pitch/distance 调 userCamera.orbit()；位姿由官方 App 算。
        if url_yaw or url_pitch:
            url += "&yaw=%s&pitch=%s" % (url_yaw, url_pitch)
        # 两趟：probe 量出菜单占的宽高，final 锁到画布 = 目标像素尺寸后重载（fit 发生在最终尺寸）
        for attempt in ("probe", "final"):
            vp = {"width": width + 460, "height": height + 160}
            if attempt == "final":
                vp = {"width": m["iw"] + (width - m["w"]), "height": m["ih"] + (height - m["h"])}
            vp.update(deviceScaleFactor=1, mobile=False)
            cli.send("Emulation.setDeviceMetricsOverride", vp)
            if not cli.navigate(url, timeout=40):
                raise CDPError("页面导航超时：%s" % url)
            v.wait(CLICK_TAB_JS % js("Display"), lambda r: r == "OK", 30, "Display 页签")
            v.wait(POSE_JS, lambda p: p and p.get("cameraPose"), 60, "资产加载 + 相机 fit", promise=True)
            time.sleep(1.5)
            m = v.eval(CANVAS_JS)
            log("[%s] canvas %dx%d css %dx%d @(%s,%s) dpr %s viewport %sx%s" % (
                attempt, m["w"], m["h"], m["cw"], m["ch"], m["x"], m["y"], m["dpr"], m["iw"], m["ih"]))
        # dpr 实测 1.00000003（单精度舍入），按容差判
        if (m["w"], m["h"]) != (width, height) or abs(m["dpr"] - 1) > 1e-3:
            # 抛 NotReady 而非 CDPError：走下面的诊断分支，打印 pageErrors / envFetches / body
            # （2026-12-11：画布没锁上时模型加载失败的根因藏在 pageErrors 里，原来只打一行 FATAL）
            raise NotReady("画布没锁到 %dx%d@dpr1（实际 %sx%s@dpr%s）" % (width, height, m["w"], m["h"], m["dpr"]))

        for value in (tonemap, "neutral"):
            r = v.wait(SET_SELECT_JS % js(value), lambda r: r == "OK", 10, "下拉框 %s" % value)
            log("select %s: %s" % (value, r))
        v.wait("1", lambda _: "neutral.hdr" in v.env_fetches, 15, "neutral.hdr 请求")
        time.sleep(3.0)
        # URL 机位在页面加载时由官方 App 自己应用并写进 getPose()；此处只记录读回的实参。
        if url_yaw or url_pitch:
            pose = (v.eval(POSE_JS, promise=True) or {}).get("cameraPose") or {}
            log("URL-ORBIT: yaw/pitch=%s/%s deg -> official pose %s" % (
                url_yaw, url_pitch, json.dumps(pose)))
            if abs(pose.get("yaw", 0)) < 1e-4 and abs(pose.get("pitch", 0)) < 1e-4:
                raise NotReady("URL 机位未生效（官方 pose yaw/pitch 仍为 0）")
        clip = {"x": m["x"], "y": m["y"], "width": m["cw"], "height": m["ch"]}
        first, second = v.shot(clip), (time.sleep(1.5), v.shot(clip))[1]
        steady = hashlib.md5(first).hexdigest() == hashlib.md5(second).hexdigest()

        pose = v.eval(POSE_JS, promise=True)
        lighting = v.eval(LIGHT_JS)
        panel = v.eval(PANEL_TEXT_JS)
        open(prefix + ".png", "wb").write(first)
        dump = {"model": model, "url": url,
                "canvas": {k: m[k] for k in ("w", "h", "cw", "ch", "dpr")},
                "urlOrbitDeg": [url_yaw, url_pitch],
                "cameraPose": pose.get("cameraPose"), "cameraSettings": pose.get("camera"),
                "lighting": lighting, "displayPanelText": panel,
                "envFetches": v.env_fetches, "blockedHttps": v.blocked, "steady": steady,
                "pageErrors": v.page_errors}
        with open(prefix + ".json", "w", encoding="utf-8") as f:
            f.write(json.dumps(dump, ensure_ascii=False, indent=1) + "\n")
        log("STEADY: %s  ENV: %s" % (steady, sorted(set(v.env_fetches))))
        log("POSE: " + json.dumps(dump["cameraPose"]))
        log("LIGHTING: " + json.dumps(lighting, ensure_ascii=False))
        log("PAGE-ERRORS: %d%s" % (len(v.page_errors), "".join("\n  " + e for e in v.page_errors)))
        log("SHOT: %s size=%d" % (prefix + ".png", len(first)))
        return 0
    except NotReady as e:
        log("FATAL: %s" % e)
        if cli is not None and cli.ws is not None:
            log("  env fetches: %s  blocked https: %d" % (v.env_fetches, len(v.blocked)))
            for line in v.page_errors:
                log("  " + line)
            try:
                log("  canvas: %s" % json.dumps(v.eval(CANVAS_JS)))
                log("  body: %s" % json.dumps(v.eval(BODY_TEXT_JS), ensure_ascii=False)[:700])
            except CDPError as e2:
                log("  页面已无响应：%s" % e2)
        return 3
    except CDPError as e:
        log("FATAL: %s" % e); return 3
    finally:
        try: proc.kill()
        except Exception: pass
        if srv:
            try: srv.kill()
            except Exception: pass
        shutil.rmtree(profile, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
