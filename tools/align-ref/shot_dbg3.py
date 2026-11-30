#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""2026-11-30：与 shot_ref.py 完全同流程（同端口/同 profile/3s 等待）的 dbg 抓图，
消除 shot_dbg2 的 30s 长等待（长等待会撞上后续 effect 未就绪 → loading logo）。
用法: python shot_dbg3.py <dbg> [hideglass]"""
import json, os, subprocess, sys, time, socket
SKILL = os.environ.get("CDP_SKILL_DIR") or os.path.expandvars(r"%USERPROFILE%\.workbuddy\skills\browser-automation-cdp\scripts")
sys.path.insert(0, SKILL)
from cdp import CDPClient, CDPError
H = os.environ.get("NL_ALIGN_DIR") or os.path.dirname(os.path.abspath(__file__))
EDGE = os.environ.get("NL_EDGE") or os.path.expandvars(r"%ProgramFiles(x86)%\Microsoft\Edge\Application\msedge.exe")
PORT = 9226
HTTP_PORT = 8747
dbg = int(sys.argv[1]) if len(sys.argv) > 1 else 0
hide = "hideglass" in sys.argv
ref = "reftest" in sys.argv
envz = "envzero" in sys.argv
tint = "tint" in sys.argv
r960 = "rtt960" in sys.argv
gwhite = "glasstint" in sys.argv
if gwhite:
    OUT = os.path.join(H, "official-dbg%d-glasstint-white.png" % dbg)
elif r960:
    OUT = os.path.join(H, "official-dbg%d-rtt960.png" % dbg)
elif tint:
    OUT = os.path.join(H, "official-dbg%d-tint%s-960.png" % (dbg, "black" if ("tint2" in sys.argv) else "blue"))
elif envz:
    OUT = os.path.join(H, "official-dbg%d-envzero-960.png" % dbg)
elif ref:
    OUT = os.path.join(H, "official-dbg%d-reftest-960.png" % dbg)
elif hide:
    OUT = os.path.join(H, "official-dbg%d-noglass-960.png" % dbg)
else:
    OUT = os.path.join(H, "official-dbg%d-960.png" % dbg)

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
    profile=os.path.join(os.environ.get("TEMP","."),"cdp-ref-profile")
    proc=subprocess.Popen([EDGE,"--remote-debugging-port=%d"%PORT,
        "--remote-allow-origins=*","--user-data-dir="+profile,
        "--no-first-run","--no-default-browser-check","--enable-unsafe-swiftshader",
        "--window-size=960,540","about:blank"])
    try:
        cli=CDPClient(port=PORT,timeout=30)
        up=False
        for _ in range(60):
            try:
                if cli.is_alive(): up=True; break
            except CDPError: pass
            time.sleep(0.5)
        if not up: print("FATAL: CDP 未就绪"); return 2
        cli.connect_page(cli.list_pages()[0]["id"])
        cli.send("Emulation.setDeviceMetricsOverride",
                 {"width":960,"height":540,"deviceScaleFactor":1,"mobile":False})
        url=("http://127.0.0.1:%d/harness.html?dbg=%d&cam=Camera002&hideglass=%d&reftest=%d&envzero=%d&tint=%s&rtt960=%s&glasstint=%s&nonce=%d"
             % (HTTP_PORT, dbg, 1 if hide else 0, 1 if ref else 0, 1 if envz else 0, ("2" if ("tint2" in sys.argv) else ("1" if tint else "0")), ("1" if r960 else "0"), ("white" if gwhite else "0"), int(time.time()*1000)))
        cli.navigate(url, timeout=40)
        st=""
        for _ in range(120):
            try: st=cli.evaluate("document.getElementById('err').textContent").get("value") or ""
            except CDPError: st=""
            if "SCENE-READY" in st: break
            time.sleep(0.5)
        print("STATUS: "+st.replace("\n"," | ")[:300], flush=True)
        if "SCENE-READY" not in st:
            print("FATAL: SCENE-READY 未到"); return 3
        time.sleep(3.0)
        cli.screenshot(OUT)
        print("SHOT: %s size=%d"%(OUT, os.path.getsize(OUT) if os.path.exists(OUT) else -1), flush=True)
        return 0
    finally:
        try: proc.kill()
        except Exception: pass
        if srv:
            try: srv.kill()
            except Exception: pass

if __name__=="__main__":
    sys.exit(main())
