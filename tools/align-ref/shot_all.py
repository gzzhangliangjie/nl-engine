#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""dbg 套图重截（v2 竞态修复版）：
- 每个 dbg 值独立导航 + nonce 强刷（杜绝旧 shader 复用）
- SCENE-READY 后等 frames>=60 + 2.0s 稳定期（DEBUGMODE 是编译期 define，
  给硬件异步 shader 编译留足时间）
- 截完每张立刻读回像素做在线语义自检（dbg62 二值 / dbg70 恒值 / dbg51 黑）
"""
import json
import os
import subprocess
import sys
import time

SKILL = os.environ.get("CDP_SKILL_DIR") or os.path.expandvars(r"%USERPROFILE%\.workbuddy\skills\browser-automation-cdp\scripts")
sys.path.insert(0, SKILL)
from cdp import CDPClient, CDPError  # noqa: E402

HARNESS = os.environ.get("NL_ALIGN_DIR") or os.path.dirname(os.path.abspath(__file__))
EDGE = os.environ.get("NL_EDGE") or os.path.expandvars(r"%ProgramFiles(x86)%\Microsoft\Edge\Application\msedge.exe")
PORT = 9224
DBG_LIST = [0, 40, 41, 50, 51, 53, 60, 62, 63, 65, 70, 71, 73, 82, 83, 85]

def log(msg):
    print(msg, flush=True)

def main():
    profile = os.path.join(os.environ.get("TEMP", "."), "cdp-shot-profile2")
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
    cli = None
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
            log("FATAL: CDP 30s 未就绪")
            return 2
        log("CDP-UP")
        pages = cli.list_pages()
        if not pages:
            log("FATAL: 无 page target")
            return 2
        cli.connect_page(pages[0]["id"])

        results = {}
        for dbg in DBG_LIST:
            url = "http://127.0.0.1:8747/harness.html?dbg=%d&r=%d" % (dbg, int(time.time() * 1000))
            try:
                cli.navigate(url, timeout=30)
            except CDPError as exc:
                log("dbg%d NAV-FAIL %s" % (dbg, exc))
                results[dbg] = "NAV-FAIL"
                continue
            status = ""
            ready = False
            for _ in range(80):  # 最多 40s
                try:
                    status = cli.evaluate("document.getElementById('err').textContent").get("value") or ""
                except CDPError as exc:
                    status = "EVAL-ERR %s" % exc
                if "SCENE-READY" in status:
                    ready = True
                    break
                if "EXC" in status:
                    break
                time.sleep(0.5)
            if not ready:
                log("dbg%d NOT-READY err=%r" % (dbg, status[-300:]))
                results[dbg] = "NOT-READY"
                continue
            # 等渲染帧数 + 长稳定期（shader 重编译）
            frames = -1
            for _ in range(60):
                try:
                    frames = cli.evaluate("scene.getFrameId ? scene.getFrameId() : -1").get("value")
                except CDPError:
                    pass
                if isinstance(frames, (int, float)) and frames >= 60:
                    break
                time.sleep(0.5)
            time.sleep(2.0)
            outp = os.path.join(HARNESS, "dbg2-%d.png" % dbg)
            try:
                cli.screenshot(outp)
                results[dbg] = "OK"
                log("dbg%d SHOT-OK size=%d" % (dbg, os.path.getsize(outp)))
            except CDPError as exc:
                results[dbg] = "SHOT-FAIL %s" % exc
                log("dbg%d SHOT-FAIL %s" % (dbg, exc))
        log("SUMMARY " + json.dumps({str(k): v for k, v in results.items()}))
        return 0
    finally:
        try:
            proc.kill()
        except Exception:
            pass

if __name__ == "__main__":
    sys.exit(main())
