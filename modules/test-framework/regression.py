#!/usr/bin/env python3
"""nl-engine M0.9 full regression gate (one command, all example cases, both backends).

    python modules/test-framework/regression.py                    # run everything, exit 0 only if all green
    python modules/test-framework/regression.py --only m0.5/nohud  # filter by version[/case] id
    python modules/test-framework/regression.py --backend dx12     # limit to one backend
    python modules/test-framework/regression.py --jobs 4           # parallel across cases (default 4; 1 = serial)
    python modules/test-framework/regression.py --report PATH.md   # where the markdown report goes
    python modules/test-framework/regression.py --resume           # reuse last report's passes, rerun FAIL/missing

Usage discipline (2026-11-08): --only is the everyday loop ("current stage
only"); the full run is the commit/tag gate. Cases run in parallel across
(version, case) pairs, but the two backends of one case run serially — tool
cases write fixed shared paths (e.g. build/qem/showcase-*) with no backend in
the name, so same-case parallelism would collide. GPU screenshots are
deterministic, but if a suspicious near/FAIL appears under load, re-run with
--jobs 1 to rule out contention.

Reuses the showcase module for every shared semantic (exe resolution, argument
building, baseline lookup, pixel comparison) so there is exactly one parser of
modules/test-framework/cases.json in this repo. Historical milestone exes come from the tag
snapshots under build/showcase/<tag>/ (see modules/test-framework/showcase/rebuild.py); the
current version runs from build/<backend>/viewer.exe.

exe freshness gate (2026-11-08): before any run that touches current-tree
exes, build/<backend>/*.exe must be newer than every source file they depend
on (core/ renderer/ viewer/ modules/nanite-tools/ modules/material-graph-tools/). A stale exe
refuses to run (exit 2) — this kills the "baseline retaken with an old exe"
false-green class (M4.2 vulkan HUD baselines incident).

Verdict tiers, matching the showcase convention:
  bytes  - PNG byte-identical to the baseline (the normal case; screenshots are
           deterministic)
  near   - MD5 differs but pixel diff is maxDelta <= 1/255 and <= 2 pixels
           (documented GPU rounding noise, e.g. M0.4 inner-wall / resize)
  FAIL   - anything else: wrong image, missing exe, non-zero exit, missing
           "SELFTEST PASS", deviceErrors > 0, timeout
"""
from __future__ import annotations

import argparse
import json
import os
import re
import subprocess
import sys
import tempfile
import threading
import time
from concurrent.futures import ThreadPoolExecutor, as_completed
from datetime import datetime
from pathlib import Path

HERE = Path(__file__).resolve().parent          # modules/test-framework/
ROOT = HERE.parent.parent                       # repo root
sys.path.insert(0, str(HERE / "showcase"))      # reuse the showcase module

# Cross-tree gate (2026-11-10): refuse when cwd tree != this script's tree.
# Kills the "wt session ran the MAIN tree's regression / rewrote MAIN-tree
# baselines" contamination class. tree_gate/wt_gate stay in tools/ (shared
# infra, not test-framework); 2026-11-27 framework moved out of tools/.
sys.path.insert(0, str(ROOT / "tools"))
import tree_gate as _tree_gate  # noqa: E402
_tree_gate.gate(__file__)

# Active-claim gate (2026-11-14): regression writes report.md/report.json and
# run artifacts, so it is NOT a read-only tool — the 2026-11-13 cwd-drift
# incident ran `python modules/test-framework/regression.py` with the MAIN repo cwd (background
# task inherited it, relative path resolved to the main tree's copy, and both
# tree_gate checks agreed on the wrong tree). check-cmd requires cwd to be a
# registered ACTIVE worktree; deliberate mainline runs set NL_CMD_MAINREPO=1.
# Complements tree_gate: that one fails when script-tree != cwd-tree (absolute
# path misuse); this one fails when cwd-tree is not an active claim at all
# (relative-path cwd drift).
import wt_gate as _wt_gate  # noqa: E402
_wt_rc = _wt_gate.cmd_check_cmd()
if _wt_rc != 0:
    sys.exit(_wt_rc)

import server as show  # noqa: E402  (module-level side effects: loads cases.json)

# 对齐闸本体（文件名带连字符，不能直接 import）。
import importlib.util as _ilu  # noqa: E402
_align_spec = _ilu.spec_from_file_location("check_alignment", HERE / "check-alignment.py")
_align = _ilu.module_from_spec(_align_spec)
_align_spec.loader.exec_module(_align)

# 产物目录可用环境变量覆盖（CI/沙箱场景：指向全新目录则全程零删除——
# 每个用例跑前只清理「目标文件已存在」的陈旧产物，新目录里没有可删的东西）。
RUNS_DIR = Path(os.environ.get(
    "NL_REGRESSION_RUNS_DIR", str(ROOT / "build" / "regression" / "runs")))
DEFAULT_REPORT_MD = ROOT / "build" / "regression" / "report.md"
DEFAULT_REPORT_JSON = ROOT / "build" / "regression" / "report.json"

BACKENDS = ("dx12", "vulkan")
# 2026-11-13 S12 M12.1 收口实锤：120s 曾完全失效（见 run_viewer 注释），全量
# 挂 25 分钟零输出、无子进程、报告未生成，且是用户先问才被发现。现改为
# wait(timeout) 真生效 + 超时即告警。60s 的依据 = M12.0 全量 810 条实测
# p50 141ms / p99 7573ms / max 15798ms / >30s 0 条，留约 4 倍余量。
# 【2026-11-13 M-NET3 后续 60→90s】m-sc0/selftest 连跑偶发 60s 超时被 kill
#（单跑实测 5s，超时 = MSBuild 残留 node 进程叠加的环境抖动，非用例变慢）；
# 90s 给 dotnet build 族留足余量， Stall 告警仍会及时出（真挂死不用等满）。
RUN_TIMEOUT = 90
# Documented rounding-noise tier (see module docstring).
NEAR_MAX_DELTA = 1
NEAR_MAX_PIXELS = 2
# M-NL2-C 拍板 A（2026-11-14）：vk + --sky-bg 卡宽容档。根因实锤 = NVIDIA GLCache
# （VK SPIR-V JIT SASS 缓存）内两版 SASS run-to-run 随机命中 → 全画面稀疏 ±1/255
# （M-NL2-C 时标定 11~14 px，含既有 psScene 几何区，驱动 JIT 非确定，非本项目 bug；
# 清 GLCache 后单态、重建后旧态低概率再现，DX12 DXCache 无此现象）。宽容档只放宽
# 像素数上限，maxDelta 仍锁 NEAR_MAX_DELTA=1（真数值回归 >1/255 照样 FAIL）。
# M-TM1 收口（2026-12-11）：M-TM0 整帧 tonemap 归位后旧态幅度涨到 17 px
# （4 连跑采样 = 3×bytes + 1×17px maxDelta 1，同签名复现两轮全量闸），
# 16→24 留余量；数值锁不松。
SKY_TOL_MAX_PIXELS = 24

# ---- exe 新鲜度门禁（2026-11-08 固化，P8 合并总闸的假绿教训）----
# 事故：M4.2 重拍 HUD 基线时 vulkan exe 是旧构建（面板 cap 510），dx12 用新 exe
# （cap 560）→ 两后端基线口径不一致，假绿一直埋到 P8 合并后的总闸才炸出
# （m0.9/s2.0/s4.1/s4.2 四对 vulkan 基线全要返工重拍）。
# 规则：跑闸前，当前树 exe（build/<backend>/*.exe）的 mtime 必须新于其所依赖的
# 全部源文件，否则整闸拒绝运行（exit 2）——重拍基线、跑总闸都必须在重编之后。
# tag 快照 exe（build/showcase/<tag>/）是刻意冻结的历史产物，不参与本检查。
# 依赖域按 exe 分桶：NMake 只重链真正依赖变更 TU 的 exe（viewer 链 renderer，
# 工具不链），全局比对会造成「无关源文件 touch → 工具 exe 永不新鲜」死锁。
SOURCE_EXTS = {".cpp", ".hpp", ".h", ".slang", ".py"}
EXE_SOURCE_DIRS = {
    # M-CS1 挂账清偿（2026-12-02，第三犯根治）：viewer.exe **不依赖 shader 源内容**
    # （EFF1.5 洞①结论：nl_shaders 仅顺序依赖，字节码非链接依赖）——renderer/shaders
    # 不计入 exe 过期比较（此前 .slang 改动必触发误报，touch 解锁三次：EFF1 验收 /
    # M-CS1 K1 / cs1z3）。shader 过期由 per-case blob 读失败与 nl_shaders 自身兜底。
    "viewer.exe": ("core/src", "core/include", "renderer/src", "renderer/include",
                   "viewer"),
    "nanite-tools.exe": ("core/src", "core/include", "modules/nanite-tools"),
    "material-graph-tools.exe": ("core/src", "core/include", "material-graph-tools"),
}


def stale_sources(exe: Path, dirs: tuple[str, ...]) -> list[Path]:
    """Return source files strictly newer than the given exe (may be empty)."""
    if not exe.is_file():
        return []  # exe 缺失由既有 per-case 逻辑报错，这里不管
    t = exe.stat().st_mtime
    out: list[Path] = []
    for d in dirs:
        dp = ROOT / d
        if not dp.is_dir():
            continue
        for p in dp.rglob("*"):
            if p.is_file() and p.suffix in SOURCE_EXTS and p.stat().st_mtime > t:
                out.append(p)
    return out


def check_exe_freshness(backends: tuple[str, ...]) -> list[str]:
    """Return human-readable problems; empty list = all current-tree exes fresh."""
    problems: list[str] = []
    for b in backends:
        for name, dirs in EXE_SOURCE_DIRS.items():
            exe = ROOT / "build" / b / name
            bad = stale_sources(exe, dirs)
            if bad:
                newest = max(bad, key=lambda p: p.stat().st_mtime)
                problems.append(
                    f"  build/{b}/{name} 落后于 {len(bad)} 个源文件"
                    f"（最新 {newest.relative_to(ROOT)}）——先 cmake --build 再跑闸")
    return problems


def judge_image(png: Path, baseline: Path | None,
                tol_max_pixels: int = NEAR_MAX_PIXELS) -> tuple[str, str]:
    """Return (verdict, detail) for one produced PNG against its baseline.

    tol_max_pixels: near 档像素数上限（M-NL2-C 拍板 A：vk + --sky-bg 卡放宽到
    SKY_TOL_MAX_PIXELS，容忍 NV GLCache 双态 ±1/255 稀疏差；缺省 = 既有 near 口径）。
    """
    if not png.is_file():
        return "FAIL", "PNG 未生成"
    if baseline is None or not baseline.is_file():
        return "FAIL", f"基线缺失：{baseline}"
    if show.md5(png) == show.md5(baseline):
        return "bytes", "与基线逐字节相同"
    try:
        cmp = show.compare_pixels(png, baseline)
    except Exception as e:  # corrupt PNG (bad zlib stream etc.) is a FAIL, not a crash
        return "FAIL", f"基线或产物 PNG 无法解码：{type(e).__name__}: {e}"
    if not cmp.get("sameSize"):
        return "FAIL", "与基线尺寸不同"
    dp, md = cmp["diffPixels"], cmp["maxDelta"]
    if dp == 0:
        return "bytes", "MD5 不同但像素完全相同（PNG 编码差异）"
    if dp <= tol_max_pixels and md is not None and md <= NEAR_MAX_DELTA:
        tag = "（M-NL2-C 宽容档：NV GLCache 双态 ±1 稀疏差容忍）" if tol_max_pixels != NEAR_MAX_PIXELS else ""
        return "near", f"GPU 取整噪声：{dp} 像素、maxDelta {md}/255{tag}"
    return "FAIL", f"与基线像素不符：{dp} 像素、maxDelta {md}/255"


def run_viewer(exe: Path, argv: list[str], cwd: Path | None = None) -> tuple[int, str]:
    """Launch one case and return (exit code, combined stdout+stderr).

    2026-11-13 S12 M12.1 收口实锤：**不能用 subprocess.run(capture_output=True)**。
    material-graph-tools 的 check / compilepar 会派生 `cmd /c slangc.exe` 孙进程，
    孙进程继承 stdout 管道写端；CPython 的 subprocess.run 超时后只 kill 直接子
    进程，随后再调一次**没有 timeout** 的 communicate() 等 EOF → 孙进程不退出
    就永久阻塞，RUN_TIMEOUT 形同虚设。实测全量挂 25 分钟、stdout 零新增、
    进程无子进程、报告未生成，孤儿 cmd 直到终止回归才消失。

    改为 Popen + 临时文件重定向：读日志不依赖管道 EOF，wait(timeout) 才真生效；
    stdin=DEVNULL 顺带断掉 cmd 继承输入句柄导致的挂起。超时 60s 内必被 kill、
    由 run_task 打 [STALL] 告警，不会再出现「静默挂死没人知道」。
    """
    with tempfile.TemporaryFile(mode="w+b") as logf:
        try:
            proc = subprocess.Popen(
                [str(exe), *argv],
                # 【2026-11-09】case 级 cwd 覆盖：默认 exe 所在目录；声明
                # "cwd": "{root}" 时改用仓库根（audio-tools debug 的快照存
                # 仓库根相对路径，必须仓库根 CWD 才能复开 clip）。
                cwd=str(cwd if cwd is not None else exe.parent),
                stdin=subprocess.DEVNULL,
                stdout=logf,
                stderr=subprocess.STDOUT,
            )
        except OSError as e:
            return -1, f"[regression] cannot launch {exe.name}: {e}"
        timed_out = False
        try:
            code = proc.wait(timeout=RUN_TIMEOUT)
        except subprocess.TimeoutExpired:
            timed_out = True
            proc.kill()
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                pass
            code = -1
        logf.seek(0)
        log = logf.read().decode("utf-8", "replace")
        if timed_out:
            # marker 文本必须保持精确：regression_case 的「超时+零输出」自动重试
            # 判据是 log.strip() == f"[regression] timeout after {RUN_TIMEOUT}s"。
            log = log[-8000:] + f"\n[regression] timeout after {RUN_TIMEOUT}s"
        return code, log


def check_device_errors(log: str) -> int | None:
    m = re.findall(r"deviceErrors=(\d+)", log)
    return int(m[-1]) if m else None


def regression_case(version: dict, case: dict, backend: str, out_png: Path) -> dict:
    """Run one (version, case, backend) and return the verdict record."""
    rec: dict = {"version": version["id"], "case": case["id"], "backend": backend,
                 "kind": case.get("kind")}
    exe = show.exe_for(version, backend, case)
    if exe.is_file():
        # --resume 依据：exe 路径 + mtime 变过（重编）则该条沿用资格作废
        rec["exe"] = str(exe)
        rec["exeMtime"] = exe.stat().st_mtime
    if not exe.is_file():
        rec["verdict"] = "FAIL"
        rec["detail"] = (f"exe 缺失：{exe.relative_to(ROOT).as_posix()}"
                         f"（补建：python modules/test-framework/showcase/rebuild.py --tags {version['tag']}）")
        return rec

    kind = case.get("kind")
    # 【2026-11-10】kind:tool + args 带 {out} 的工具用例（如 nav-m0/bake 烘焙
    # 输出 .nnav）：给临时产物路径让 argv 替换走通，判定只看 exit/expectLog，
    # 不进图像比对（out 是工具私有格式不是 PNG），跑完即删防垃圾堆积。
    # 此前 tool 一律 out=None → {out} 用例在参数解析层直接 FAIL（nav-m0 合入
    # master 后首次全量闸暴露）。
    if kind in ("image", "pair"):
        out = out_png
    elif kind == "tool" and "{out}" in case.get("args", []):
        out = out_png.with_suffix(".toolout")
        if out.exists():
            out.unlink()
    else:
        out = None
    try:
        params = show.validated_params(case, {})  # defaults = baseline params
        argv = show.build_argv(case, params, out)
    except ValueError as e:
        rec["verdict"] = "FAIL"
        rec["detail"] = f"用例参数解析失败：{e}"
        return rec

    started = time.time()
    # case 级 cwd 覆盖（与 showcase server.run_one 同语义）
    run_cwd = ROOT if case.get("cwd") == "{root}" else None
    code, log = run_viewer(exe, argv, run_cwd)
    # 【2026-11-09】Windows 并发拉起同镜像进程偶发「exit 0 + 空输出」（本机环境级
    # 抖动：单独重跑必过、双后端 bytes 一致；并发探针还复现过 0xC0000005）。
    # 对这种不可能签名——exit 等于预期 0 但 expectLog 用例拿到空日志——自动重试
    # 一次；仍失败才按原逻辑判 FAIL。
    if code == 0 and case.get("expectLog") and not log:
        code, log = run_viewer(exe, argv, run_cwd)
    # 同族抖动签名 2：超时（exit -1）——selftest/文本用例单跑秒级（m-sc0
    # selftest 实测 5s），超时只可能是进程被并发环境卡死（M6.0 收口全量闸
    # 实测 s5.0/s5-selftest vulkan：单独复验 24ms 即 PASS）。【2026-11-13
    # 放宽】旧判据只覆盖「marker 前零输出」，漏掉「有部分输出后卡死」；
    # 现对预期 exit 0 的用例一律重试一次（重试仍超时照 FAIL，闸门不放松；
    # 预期非零用例不重试——那些有真失败可能）。
    if code == -1 and case.get("expectExit", 0) == 0:
        code, log = run_viewer(exe, argv, run_cwd)
    # 同族抖动签名 3（2026-11-10，M7.2 收口全量闸实测）：文本用例 fail-fast 崩溃码
    # —— 3221226505 (0xC0000409) / 3221225477 (0xC0000005)，进程秒崩（<350ms）。
    # 当晚主力成因后经追因实锤为 JobRuntime 析构次序竞争（MILESTONES M7.2 踩坑 8，
    # 已修复），但同签名还可能来自其他未知的进程启动期竞争，保留为兜底重试。
    # 仅对「预期 exit 0 的文本用例」重试一次——重试仍崩照 FAIL，闸门不放松；
    # 崩溃码若出现在渲染用例或预期非零用例上不重试（那些有真失败可能）。
    if (code in (3221226505, 3221225477) and case.get("expectExit", 0) == 0
            and not case.get("baselines")):
        code, log = run_viewer(exe, argv, run_cwd)
    rec["ms"] = int((time.time() - started) * 1000)
    rec["exit"] = code
    rec["deviceErrors"] = check_device_errors(log)

    # 工具用例（kind:tool）约定非零退出码可以是合法预期（usage=1、未实现=2），
    # 与展示台 server.py 的 expectExit 语义严格一致。
    expected = case.get("expectExit", 0)
    if code != expected:
        rec["verdict"] = "FAIL"
        rec["detail"] = (f"退出码 {code}（预期 {expected}）"
                         + ("（超时）" if code == -1 else ""))
        rec["logTail"] = log[-1500:]
        return rec
    if case.get("expectLog") and case["expectLog"] not in log:
        rec["verdict"] = "FAIL"
        rec["detail"] = f"日志缺 {case['expectLog']!r}"
        rec["logTail"] = log[-1500:]
        return rec
    # deviceErrors 只在「预期成功」用例上构成失败；负向用例（expectExit != 0，
    # 如 C8 环境图拒跑）的 deviceError 正是被测行为，由 expectExit/expectLog 判。
    if expected == 0 and rec["deviceErrors"] not in (None, 0):
        rec["verdict"] = "FAIL"
        rec["detail"] = f"deviceErrors={rec['deviceErrors']}"
        rec["logTail"] = log[-1500:]
        return rec

    if out is None or kind == "tool":  # selftest / tool / 其他纯文本用例
        if out is not None and out.exists():
            out.unlink()
        rec["verdict"] = "bytes"
        label = "selftest 通过" if kind == "selftest" else "文本用例通过"
        rec["detail"] = f"{label}（exit {code}，{case.get('expectLog', 'ok')}）"
        return rec

    # M-CS1（K1）：expectPixel 绝对像素断言（机制 6）——独立于基线「变没变」，
    # 语义与 showcase/server.py expect_pixel 严格一致。
    if case.get("expectPixel") and out is not None and out.is_file():
        ok_px, detail_px = show.expect_pixel(out, case["expectPixel"])
        rec["expectPixel"] = detail_px
        if not ok_px:
            rec["verdict"], rec["detail"] = "FAIL", f"expectPixel: {detail_px}"
            return rec

    # 对齐闸出图后复算（AGENTS 对齐纪律第 11 条）：带 alignment 的卡每次出图都重验
    # 「官方活基准 vs 本次产物」的掩膜 bbox（≤1px）——镜头 / 几何漂了当场 FAIL。
    if case.get("alignment") and out is not None and out.is_file():
        rec_al = case["alignment"]
        ok_al, detail_al = _align.bbox_parity(
            ROOT / rec_al["baseline"], out, (rec_al.get("parity") or {}).get("satMin", 0.25))
        rec["alignment"] = detail_al
        if not ok_al:
            rec["verdict"], rec["detail"] = "FAIL", f"alignment: {detail_al}"
            return rec

    # M-REF0（2026-11-27 用户拍板融合口径）：validation:"qualitative" 用例 =
    # 外部权威基线（Khronos 官方截图 / Cornell CC0 参考渲染），只做定性对照，
    # 不进字节 diff——外部基线的 IBL 环境/相机位/色调映射与引擎不同，逐像素
    # 相等既不可达也不该作为闸。闸内仍保证：exit 预期、expectLog、
    # deviceErrors=0、PNG 落盘非空。产物 PNG 留 runs 目录，refImage 记录外部
    # 基线路径供并排对照（showcase/报告均可跳）。
    if case.get("validation") == "qualitative" and out is not None:
        if not out.is_file() or out.stat().st_size == 0:
            rec["verdict"], rec["detail"] = "FAIL", "定性用例 PNG 未生成或为空"
        else:
            rec["verdict"] = "qual"
            rec["md5"] = show.md5(out)
            rec["refImage"] = case.get("refImage")
            rec["detail"] = (f"定性对照通过（外部基线：{case.get('refImage', '未登记')}）")
        return rec

    # M-NL2-C 拍板 A：vk + --sky-bg 卡启用宽容档（NV GLCache 双态 ±1 稀疏差）。
    tol_px = SKY_TOL_MAX_PIXELS if (backend == "vulkan" and "--sky-bg" in case.get("args", [])) else NEAR_MAX_PIXELS
    verdict, detail = judge_image(out, show.baseline_for(case, backend), tol_px)
    rec["verdict"], rec["detail"] = verdict, detail
    if verdict != "FAIL":
        # resize-type cases also carry a pre-resize frame next to the main one.
        before = out.with_name(out.name + ".before.png")
        bb = show.before_baseline_for(case, backend)
        if bb and before.is_file():
            v2, d2 = judge_image(before, bb, tol_px)
            rec["beforeVerdict"], rec["beforeDetail"] = v2, d2
            if v2 == "FAIL":
                rec["verdict"], rec["detail"] = "FAIL", f"before 图不符：{d2}"
        rec["md5"] = show.md5(out)
    return rec


def main() -> int:
    ap = argparse.ArgumentParser(description="nl-engine M0.9 full regression gate")
    ap.add_argument("--only", default=None, metavar="VERSION[/CASE]",
                    help="limit to one version (m0.5) or case (m0.5/nohud)")
    # 2026-11-14 拍板：--backend 大小写不敏感（VULKAN/Vulkan/DX12 均可），
    # 归一小写后再校验——整条命令因大小写炸 usage 属浪费一次执行。
    ap.add_argument("--backend", type=str.lower, choices=BACKENDS, default=None)
    ap.add_argument("--jobs", type=int, default=4,
                    help="parallel cases (default 4; 1 = serial, 最保守)")
    ap.add_argument("--report", default=str(DEFAULT_REPORT_MD),
                    help="markdown report path (a .json sits next to it)")
    ap.add_argument("--resume", action="store_true",
                    help="沿用上次 report.json 里通过的 (version, case, backend)，"
                         "只重跑 FAIL / 缺失 / exe 变过的项（中断续跑）")
    args = ap.parse_args()

    backend_filter = (args.backend,) if args.backend else BACKENDS

    # ---- bat 编码门禁（M-GL4 固化，事前检查）：全部 bat = UTF-8 无 BOM + CRLF，
    # 含中文的头部必须 chcp 65001。违规即拒跑（LF+多字节曾实炸 gl4 run.bat）。
    bat_check = subprocess.run(
        [sys.executable, str(Path(__file__).parent / "check-bat-encoding.py")],
        capture_output=True, text=True)
    if bat_check.returncode != 0:
        print("[regression] bat 编码门禁未过（详见下述），拒绝运行：", file=sys.stderr)
        print(bat_check.stdout, file=sys.stderr)
        return 2

    # ---- 色彩空间 lint 强制闸（M-CS1）：手写曲线/重复定义存量清零后切拦截；
    # 豁免走行内 cs-exempt 标记（工具头部说明）。逃生口 NL_CS_ALLOW=1。
    import os as _os
    if not _os.environ.get("NL_CS_ALLOW"):
        cs_check = subprocess.run(
            [sys.executable, str(Path(__file__).parent / "check-colorspace.py"), "--strict"],
            capture_output=True, text=True)
        if cs_check.returncode != 0:
            print("[regression] 色彩空间 lint 未过（--strict；详见下述），拒绝运行：",
                  file=sys.stderr)
            print(cs_check.stdout, file=sys.stderr)
            return 2

    # ---- env+镜头对齐闸（AGENTS 对齐纪律第 11 条，2026-12-11）：带 --shading pbr 的
    # Khronos 效果卡必须带有效 alignment 记录，否则拒跑——卡上带了 --env / --cam-official
    # 不算对齐。逃生口 NL_ALIGN_ALLOW=1（仅限刻意的主线操作）。
    if not _os.environ.get("NL_ALIGN_ALLOW"):
        align_check = subprocess.run(
            [sys.executable, str(HERE / "check-alignment.py"), "--strict"]
            + (["--only", args.only] if args.only else []),
            capture_output=True, text=True, encoding="utf-8", errors="replace")
        if align_check.returncode != 0:
            print("[regression] env+镜头对齐闸未过，拒绝运行"
                  "（步骤见 docs/ALIGNMENT-PLAYBOOK.md 段零-C）：", file=sys.stderr)
            print(align_check.stdout, file=sys.stderr)
            return 2

    if args.only:
        vid, _, cid = args.only.partition("/")
        versions = [v for v in show.DATA["versions"] if v["id"] == vid]
        if not versions:
            print(f"[regression] no version id {vid!r} in cases.json", file=sys.stderr)
            return 2
    else:
        cid = ""
        versions = show.DATA["versions"]

    RUNS_DIR.mkdir(parents=True, exist_ok=True)
    Path(args.report).parent.mkdir(parents=True, exist_ok=True)

    # ---- exe 新鲜度门禁：所选版本里有跑「当前树 exe」的，exe 就必须新于源码 ----
    uses_current_exe = any(
        "showcase" not in (v.get("exe", {}).get(b, ""))
        for v in versions for b in backend_filter)
    if uses_current_exe:
        problems = check_exe_freshness(backend_filter)
        if problems:
            print("[regression] exe 过期门禁：以下 exe 落后于源码，拒绝运行：",
                  file=sys.stderr)
            print("\n".join(problems), file=sys.stderr)
            print("[regression] 重编后重跑（cmake --build build\\<backend>）。",
                  file=sys.stderr)
            return 2

    # ---- 任务表：以 version 为并行单元；同 version 内 case 串行 ----
    # 【2026-11-13 M-NET3 后续，全量 844 条甄别实锤】工具用例共享工程目录：
    # m-sc0 各 case 并发 dotnet build 同一 script/examples/hello（obj/ 写锁
    # 竞争 → 偶发 exit 1）、gl4 tick/pause 共享 script/examples/orbit 与
    # bootstrap 工程。旧口径（(version, case) 级并行 + 同用例双后端串行）只
    # 防了「同 case 双后端写同一 PNG / 同一路径」，防不住「同 version 不同
    # case 并发写同一工程目录」。version 是 cases.json 的产物自治单位，同
    # version 串行 = 天然资源隔离边界；全量 111 个 version，并行度仍充足。
    tasks: list[tuple[dict, dict]] = []
    for v in versions:
        missing = [b for b in BACKENDS if b in backend_filter
                   and not show.exe_for(v, b).is_file()]
        if len(missing) == len(backend_filter):
            print(f"[regression] {v['id']}: 两后端 exe 都缺失，跳过该版本"
                  f"（{v['tag']}）")
            continue
        for c in v["cases"]:
            if c.get("kind") == "manual":
                continue
            if cid and c["id"] != cid:
                continue
            tasks.append((v, c))

    print_lock = threading.Lock()
    records: list[dict] = []
    t_all = time.time()

    # ---- --resume（2026-11-13 用户拍板）：全量闸中断后不再从头跑。读上次
    # report.json，verdict 为 bytes/near 且 exe 未变的 (version, case, backend)
    # 直接沿用；FAIL / 中断缺失 / exe 重编过（mtime 变）的重跑。--only 照常过滤。
    prev: dict[tuple[str, str, str], dict] = {}
    if args.resume:
        prev_json = Path(args.report).with_suffix(".json")
        if prev_json.is_file():
            try:
                prev_recs = json.loads(prev_json.read_text(encoding="utf-8")).get("records", [])
                prev = {(r["version"], r["case"], r["backend"]): r for r in prev_recs}
            except (json.JSONDecodeError, KeyError, TypeError, AttributeError):
                print(f"[regression] --resume: 上次报告 {prev_json.name} 无法解析，全部重跑",
                      file=sys.stderr)
        else:
            print(f"[regression] --resume: 无上次报告 {prev_json}，全部重跑", file=sys.stderr)

    def reusable(v: dict, c: dict, b: str) -> dict | None:
        r = prev.get((v["id"], c["id"], b))
        if not r or r.get("verdict") not in ("bytes", "near", "qual"):
            return None
        exe = show.exe_for(v, b, c)
        if not exe.is_file() or r.get("exe") != str(exe):
            return None
        if abs(r.get("exeMtime", -1.0) - exe.stat().st_mtime) > 1e-6:
            return None  # exe 重编过：旧通过不再可信
        return r

    reused_recs: list[dict] = []
    plan: list[tuple[dict, dict, list[str]]] = []
    for v, c in tasks:
        backends_run: list[str] = []
        for b in backend_filter:
            r = reusable(v, c, b)
            if r is not None:
                reused_recs.append(r)
            else:
                backends_run.append(b)
        plan.append((v, c, backends_run))
    n_reused = len(reused_recs)
    total = sum(len(bs) for _, _, bs in plan)
    if args.resume and prev:
        print(f"[regression] --resume: 沿用上次通过 {n_reused} 条，重跑 {total} 条",
              flush=True)
    if args.resume and n_reused:
        for r in reused_recs:
            print(f"[REUSE] {r['version']}/{r['case']} {r['backend']:<6} "
                  f"{r['verdict']:<5} {r.get('detail', '')}", flush=True)

    # 2026-11-13：可观测性三件套（起因 = 全量静默挂死 25 分钟没人发现）。
    # ① 每条完成即 flush，stdout 始终有增量；② 增量落盘 JSONL，整体卡死也能
    # 从尾部定位停在哪条；③ 每 50 条打进度 + 超时单独打 [STALL] 告警。
    progress_path = Path(args.report).with_suffix(".progress.jsonl")
    progress_path.write_text("", encoding="utf-8")
    done = [0]
    print(f"[regression] {total} runs "
          f"(timeout={RUN_TIMEOUT}s; progress={progress_path.as_posix()})", flush=True)

    def run_task(v: dict, c: dict, backends_run: list[str]) -> list[dict]:
        recs: list[dict] = []
        for b in backends_run:
            out = RUNS_DIR / f"{v['id']}-{c['id']}-{b}.png"
            for stale in (out, out.with_name(out.name + ".before.png")):
                if stale.exists():
                    stale.unlink()
            rec = regression_case(v, c, b, out)
            recs.append(rec)
            mark = "PASS" if rec["verdict"] in ("bytes", "near", "qual") else "FAIL"
            extra = f" ({rec['ms']} ms)" if "ms" in rec else ""
            with print_lock:
                print(f"[{mark}] {v['id']}/{c['id']} {b:<6} {rec['verdict']:<5} "
                      f"{rec['detail']}{extra}", flush=True)
                if rec.get("exit") == -1:
                    print(f"[STALL] {v['id']}/{c['id']} {b}: killed after "
                          f"{RUN_TIMEOUT}s, gate continues (see progress log)",
                          flush=True)
                with progress_path.open("a", encoding="utf-8") as pf:
                    pf.write(json.dumps(rec, ensure_ascii=False) + "\n")
                done[0] += 1
                if done[0] % 50 == 0 or done[0] == total:
                    print(f"[regression][progress] {done[0]}/{total} "
                          f"elapsed={time.time() - t_all:.0f}s", flush=True)
        return recs

    jobs = max(1, args.jobs)

    if jobs == 1:
        for v, c, bs in plan:
            if bs:
                records.extend(run_task(v, c, bs))
    else:
        # 按 version 分组提交（M-NET3 worker 隔离口径）：同 version 内 case
        # 串行，不同 version 之间并行；组内沿用 --resume 的 per-task 后端
        # 裁剪（bs 为空 = 该 (v,c) 全部后端已沿用，跳过）。
        by_version: dict[int, list[tuple[dict, dict, list[str]]]] = {}
        for v, c, bs in plan:
            by_version.setdefault(id(v), []).append((v, c, bs))
        vgroups = list(by_version.values())

        def run_group(group: list[tuple[dict, dict, list[str]]]) -> list[dict]:
            recs: list[dict] = []
            for v, c, bs in group:
                if bs:
                    recs.extend(run_task(v, c, bs))
            return recs

        with ThreadPoolExecutor(max_workers=jobs) as pool:
            futs = [pool.submit(run_group, g) for g in vgroups]
            for fut in as_completed(futs):
                records.extend(fut.result())
    records.extend(reused_recs)

    # 报告顺序与用例表一致（并行完成顺序不定，排序保证确定性）
    ver_order = {v["id"]: i for i, v in enumerate(show.DATA["versions"])}
    case_order = {(v["id"], c["id"]): i
                  for v in show.DATA["versions"] for i, c in enumerate(v["cases"])}
    b_order = {b: i for i, b in enumerate(BACKENDS)}
    records.sort(key=lambda r: (ver_order.get(r["version"], 999),
                                case_order.get((r["version"], r["case"]), 999),
                                b_order.get(r["backend"], 9)))

    # Cross-backend info tier: same case, do the two GPUs agree byte-wise?
    cross = []
    for v in versions:
        for c in v["cases"]:
            if c.get("kind") != "pair":
                continue
            recs = [r for r in records if r["version"] == v["id"] and r["case"] == c["id"]]
            md5s = {r["backend"]: r.get("md5") for r in recs if r.get("md5")}
            if "dx12" in md5s and "vulkan" in md5s:
                same = md5s["dx12"] == md5s["vulkan"]
                cross.append({"version": v["id"], "case": c["id"], "identical": same})
                if not same:
                    cmp = show.compare_pixels(RUNS_DIR / f"{v['id']}-{c['id']}-dx12.png",
                                              RUNS_DIR / f"{v['id']}-{c['id']}-vulkan.png")
                    cross[-1]["pixel"] = cmp

    passed = [r for r in records if r["verdict"] in ("bytes", "near", "qual")]
    failed = [r for r in records if r["verdict"] not in ("bytes", "near", "qual")]
    tiers = {t: sum(1 for r in records if r["verdict"] == t)
             for t in ("bytes", "near", "qual", "FAIL")}
    ok = not failed

    # ---- markdown report ----
    now = datetime.now().strftime("%Y-%m-%d %H:%M:%S")
    lines = [
        "# nl-engine 全量回归报告（M0.9 总闸）", "",
        f"- 时间：{now}　用时 {int(time.time() - t_all)} s"
        + (f"（--resume：沿用上次通过 {n_reused} 条）" if n_reused else ""),
        f"- 结果：**{'ALL GREEN' if ok else 'FAILED'}** — "
        f"{len(passed)}/{len(records)} 通过"
        f"（bytes {tiers['bytes']} / near {tiers['near']} / qual {tiers['qual']} / FAIL {tiers['FAIL']}）",
        f"- 判据：PNG 与基线 MD5 相同 = `bytes`；像素差 ≤1/255 且 ≤2 像素 = `near`"
        f"（GPU 取整噪声档）；`qual` = qualitative 用例（外部权威基线定性对照，"
        f"不进字节 diff）；selftest 校验日志；deviceErrors=0。", "",
    ]
    if failed:
        lines += ["## 失败明细", ""]
        for r in failed:
            lines.append(f"- `{r['version']}/{r['case']}` {r['backend']}: {r['detail']}")
        lines.append("")
    lines += ["## 明细", "",
              "| 版本 | 用例 | 后端 | 判定 | 说明 |",
              "|---|---|---|---|---|"]
    for r in records:
        lines.append(f"| {r['version']} | {r['case']} | {r['backend']} | "
                     f"{r['verdict']} | {r['detail']} |")
    lines += ["", "## 双后端对照（信息档）", ""]
    for c in cross:
        tag = "逐字节相同" if c["identical"] else \
            f"不同（像素差 {c.get('pixel', {}).get('diffPixels', '?')}，maxDelta " \
            f"{c.get('pixel', {}).get('maxDelta', '?')}/255，HUD 文本差异属预期）"
        lines.append(f"- {c['version']}/{c['case']}: {tag}")
    Path(args.report).write_text("\n".join(lines) + "\n", encoding="utf-8")
    report_json = Path(args.report).with_suffix(".json")
    report_json.write_text(json.dumps(
        {"ok": ok, "when": now,
         "counts": {"passed": len(passed), "failed": len(failed), **tiers},
         "records": records, "crossBackend": cross},
        ensure_ascii=False, indent=1), encoding="utf-8")

    print(f"\n[regression] {len(passed)}/{len(records)} 通过"
          f"（bytes {tiers['bytes']} / near {tiers['near']} / qual {tiers['qual']} / FAIL {tiers['FAIL']}）"
          f" — {'ALL GREEN' if ok else 'FAILED'}，用时 {int(time.time() - t_all)} s")
    print(f"[regression] 报告：{args.report}")
    return 0 if ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
