#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""M-TOOL2 热更账本 E2E 驱动（DX12）：运行中 utime rt.pstonemap.dxil /
rt.vsrtpresent.dxil（内容恒等、仅 mtime 跳变 = 「增量编译产出同字节」的确定性
替身），断言账本 dispatch + PSO 依赖失效重建，无失败无 deviceError。
退出 0 = 全部断言过。"""
import argparse
import os
import subprocess
import sys
import time

def wait_log(proc, token, deadline, acc):
    while time.time() < deadline:
        line = proc.stdout.readline()
        if line:
            acc.append(line)
            if token in line:
                return line.strip()
        elif proc.poll() is not None:
            return None
    return None

def drain(proc, acc, seconds):
    end = time.time() + seconds
    while time.time() < end:
        line = proc.stdout.readline()
        if line:
            acc.append(line)
        elif proc.poll() is not None:
            break

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--viewer', required=True)
    ap.add_argument('--artifact', required=True, help='rt.pstonemap.dxil path')
    ap.add_argument('--artifact-vs', required=True, help='rt.vsrtpresent.dxil path')
    ap.add_argument('--timeout', type=float, default=30.0)
    args = ap.parse_args()

    failures = []
    acc = []
    proc = subprocess.Popen(
        [args.viewer, '--no-hud', '--size', '960x540', '--hot-reload'],
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
        text=True, encoding='utf-8', errors='replace', cwd=os.path.dirname(args.viewer))
    try:
        # 1. hot reload 就绪
        got = wait_log(proc, 'hot reload enabled', time.time() + args.timeout, acc)
        if not got:
            failures.append('no "hot reload enabled" line')
        else:
            # 2. mtime 跳变（内容恒等）：tonemap 链（1 PSO）+ vsrtpresent（9 PSO）
            os.utime(args.artifact, None)
            got = wait_log(proc, 'hot reload: rt.pstonemap ->', time.time() + args.timeout, acc)
            if not got:
                failures.append('no reload line for rt.pstonemap')
            else:
                print('[drv] ' + got)
                if '1 PSO invalidated' not in got:
                    failures.append('pstonemap expected 1 PSO: ' + got)
            os.utime(args.artifact_vs, None)
            got = wait_log(proc, 'hot reload: rt.vsrtpresent ->', time.time() + args.timeout, acc)
            if not got:
                failures.append('no reload line for rt.vsrtpresent')
            else:
                print('[drv] ' + got)
                if '9 PSO invalidated' not in got:
                    failures.append('vsrtpresent expected 9 PSO: ' + got)
        # 3. 失败保旧 / 重建路径零报错窗口
        drain(proc, acc, 1.0)
        for l in acc:
            if 'hot reload failed' in l:
                failures.append('reload failed line: ' + l.strip())
            if 'createGraphicsPipeline failed' in l:
                failures.append('rebuild failed line: ' + l.strip())
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            proc.kill()

    for l in acc[-8:]:
        print('[viewer] ' + l.rstrip())
    if failures:
        for f in failures:
            print('[FAIL] ' + f)
        print(f'{len(failures)} failures')
        return 1
    print('hot reload ledger E2E: 0 failures')
    return 0

if __name__ == '__main__':
    sys.exit(main())
