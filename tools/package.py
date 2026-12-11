#!/usr/bin/env python3
"""nl-engine 打包脚本（发版用 + 游戏开发 SDK 包）。

用法（默认发版快照模式；--sdk 走游戏定制 SDK 包，跑包需用户明确指令）：
    python tools/package.py                       # 默认：bin + shaders + assets + licenses -> out/package/<name>/
    python tools/package.py --zip                 # 额外产出 zip
    python tools/package.py --with-example        # 附带 example/ 截图基线（约 128M）
    python tools/package.py --no-assets           # 不带 assets（包从 516M 降到几 MB）
    python tools/package.py --backend dx12        # 只带一个后端（默认 both）

    python tools/package.py --sdk --backend dx12 \
        --manifest <游戏仓>/packaging.json [--out <dir>]   # 游戏 SDK 包

发版快照包结构：
    <name>/
      bin/DX12/*.exe            # build/DX12 编译产物
      bin/VULKAN/*.exe          # build/VULKAN 编译产物
      shaders/DX12/*.dxil       # build/dx12/shaders
      shaders/VULKAN/*.spv      # build/vulkan/shaders
      assets/                   # 音频/模型/场景等（--no-assets 可关）
      example/                  # 仅 --with-example
      THIRD-PARTY-NOTICES.txt   # 汇总 thirdparty/*/LICENSE*（发版硬要求）
      MANIFEST.json             # 版本/commit/时间/exe sha256 清单
      README-PACKAGE.txt        # 包说明（B1 可重定位布局说明）

SDK 包（--sdk，拍板 2026-11-22：一游戏一 exe + 游戏消费引擎打包产物）：
    模型 = 默认只带基础库 + manifest.modules 按需添加模块/第三方库。
    manifest（游戏仓自持 packaging.json）按游戏类型定制打包内容——
      game             游戏名（包名/文档用）
      header_roots     公共头根（默认 core/include、renderer/include）
      modules          按需模块（physics/audio/nav/meshing/net/jobs/db，见 SDK_MODULES）
      extra_libs       逃生舱：未入表库直接点名（build 树相对路径）
      extra_includes   追加 thirdparty 头目录
      header_files     追加单文件头 [src, dst]
      vulkan_replace   VULKAN 后端换库映射（如 nvrhi_d3d12 -> nvrhi_vk）
      shaders          "all" 或产物前缀白名单
      assets           运行期资产 [{src, dst}]（repo 相对 -> 包内相对）
    包结构：
      <out>/include/...  lib/*.lib  shaders/<BE>/  assets/...
      PACKAGE.md         内容清单 + 消费口径（含引擎 commit）

已知架构事实（B1 拍板 2026-11-15 落地后）：
  nl/core/paths.cpp 双层解析 —— exe 相对目录优先（本包布局：
  bin/<BE>/exe 两级向上 -> shaders/<BE>、assets/{models,meshlets}），
  探测不到才回退编译期绝对路径。包内 exe 可在无源码树的机器直接运行；
  开发树（build/<BE>/ 布局对不上包内布局）自动走兜底，行为不变。
  bin 里必须带运行时 DLL（nethost.dll 等，M-SC0 约定紧挨 exe）。

仅用标准库（本机 pip 不可靠），Windows 下用纯 pathlib，无 shell 调用。
"""

import argparse
import datetime
import hashlib
import json
import shutil
import sys
import zipfile
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
BUILD_DIR = REPO_ROOT / "build"
THIRDPARTY_DIR = REPO_ROOT / "thirdparty"
OUT_ROOT = REPO_ROOT / "out" / "package"

BACKENDS = {
    "dx12":   {"bin": BUILD_DIR / "DX12",   "shaders": BUILD_DIR / "dx12" / "shaders"},
    "vulkan": {"bin": BUILD_DIR / "VULKAN", "shaders": BUILD_DIR / "vulkan" / "shaders"},
}


def git_describe() -> str:
    """取最近 tag 或 commit 短 hash 做包名；git 不可用则退化为日期。"""
    import subprocess
    for args in (["git", "describe", "--tags", "--abbrev=8"],
                 ["git", "rev-parse", "--short", "HEAD"]):
        try:
            r = subprocess.run(args, cwd=REPO_ROOT, capture_output=True,
                               text=True, timeout=15)
            if r.returncode == 0 and r.stdout.strip():
                return r.stdout.strip()
        except Exception:
            pass
    return datetime.date.today().isoformat()


def git_commit() -> str:
    import subprocess
    try:
        r = subprocess.run(["git", "rev-parse", "HEAD"], cwd=REPO_ROOT,
                           capture_output=True, text=True, timeout=15)
        if r.returncode == 0:
            return r.stdout.strip()
    except Exception:
        pass
    return "unknown"


def sha256_of(path: Path) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def copy_tree(src: Path, dst: Path) -> int:
    """目录拷贝，返回文件数。src 不存在时报错由调用方决定。"""
    n = 0
    for p in sorted(src.rglob("*")):
        if p.is_file():
            rel = p.relative_to(src)
            target = dst / rel
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(p, target)
            n += 1
    return n


def collect_thirdparty_notices(dst: Path) -> list:
    """汇总 thirdparty/<lib>/LICENSE* 与 assets/{kits,textures,refs}/<素材>/LICENSE* 到
    THIRD-PARTY-NOTICES.txt（2026-12-11 资产归位：入库的第三方素材在
    assets/{kits,textures,refs,brdf}/，下载镜像单根 assets/thirdparty/ 整根忽略；
    许可义务必须继续入汇总——kenney CC0 / ambientCG CC0 / poly-streetlight CC0）。
    缺 LICENSE 的库记入 missing，由调用方决定是否放行。"""
    lines = ["nl-engine THIRD-PARTY NOTICES", "=" * 60, ""]
    missing = []
    roots = [
        (THIRDPARTY_DIR, "thirdparty"),
        (REPO_ROOT / "assets" / "kits", "assets/kits"),
        (REPO_ROOT / "assets" / "textures", "assets/textures"),
        (REPO_ROOT / "assets" / "refs", "assets/refs"),
    ]
    for root, root_label in roots:
        if not root.is_dir():
            continue
        libs = sorted(d for d in root.iterdir()
                      if d.is_dir() and not d.name.startswith("."))
        for lib in libs:
            lines.append("-" * 60)
            lines.append(f"Library: {root_label}/{lib.name}")
            vendor_md = lib / "VENDOR.md"
            if vendor_md.is_file():
                lines.append(f"VENDOR.md: {root_label}/{lib.name}/VENDOR.md (见仓库)")
            lic_files = [p for p in sorted(lib.iterdir())
                         if p.is_file() and p.name.upper().startswith("LICENSE")]
            if not lic_files:
                missing.append(f"{root_label}/{lib.name}")
                lines.append("!! LICENSE file NOT FOUND in package source")
            else:
                for lf in lic_files:
                    lines.append(f"--- {lib.name}/{lf.name} ---")
                    lines.append(lf.read_text(encoding="utf-8", errors="replace"))
            lines.append("")
    out = dst / "THIRD-PARTY-NOTICES.txt"
    out.write_text("\n".join(lines), encoding="utf-8", newline="\n")
    return missing


def build_manifest(pkg_dir: Path, version: str, backends: list) -> dict:
    manifest = {
        "name": "nl-engine",
        "version": version,
        "git_commit": git_commit(),
        "packaged_at": datetime.datetime.now().isoformat(timespec="seconds"),
        "backends": backends,
        "bin": {},       # backend -> {exe名: sha256}
        "shaders": {},   # backend -> 文件数
        "notes": [
            "路径双层解析（B1 拍板 2026-11-15）：包内 exe 相对目录优先",
            "（bin/<后端>/exe -> ../shaders/<后端>、../assets/...），",
            "本包可在无源码树的机器直接运行；开发树才走编译期绝对路径兜底。",
        ],
    }
    for be in backends:
        bin_dir = pkg_dir / "bin" / be.upper()
        manifest["bin"][be] = {
            p.name: sha256_of(p) for p in sorted(bin_dir.glob("*.exe"))
        }
        manifest["shaders"][be] = len(list((pkg_dir / "shaders" / be.upper()).glob("*")))
    (pkg_dir / "MANIFEST.json").write_text(
        json.dumps(manifest, indent=1, ensure_ascii=False) + "\n",
        encoding="utf-8", newline="\n")
    return manifest


def write_readme(pkg_dir: Path, backends: list, with_assets: bool,
                 with_example: bool, missing_licenses: list) -> None:
    lines = [
        "nl-engine package",
        "=================",
        "",
        "bin/DX12/viewer.exe    -- DX12 后端 viewer（无参 = 开窗渲染不退出）",
        "bin/VULKAN/viewer.exe  -- Vulkan 后端 viewer",
        "bin/*/ *-tools.exe     -- 各里程碑工具（usage 见仓库 docs/）",
        "bin/*/*.dll            -- 运行时 DLL（nethost.dll 等必须紧挨 exe，M-SC0 约定）",
        "shaders/<BE>/          -- 编译期字节码（dxil / spv）",
        "",
        "路径解析（B1 拍板 2026-11-15）：exe 相对目录优先 ——",
        "  bin/<BE>/xxx.exe  ->  ../../shaders/<BE>/   ../../assets/models|meshlets",
        "本包可在无源码树的机器直接运行；开发树才走编译期绝对路径兜底。",
        "",
        f"assets:     {'包含' if with_assets else '未包含（--no-assets）'}",
        f"example:    {'包含' if with_example else '未包含（默认关）'}",
        f"backends:   {', '.join(backends)}",
    ]
    if missing_licenses:
        lines.append("")
        lines.append("!! 以下 thirdparty 库缺 LICENSE，发版前必须补齐：")
        lines.extend(f"  - {n}" for n in missing_licenses)
    (pkg_dir / "README-PACKAGE.txt").write_text(
        "\n".join(lines) + "\n", encoding="utf-8", newline="\n")


# ---- SDK 包（--sdk，拍板 2026-11-22：一游戏一 exe，游戏消费引擎打包产物）----
# 模型：默认只带基础库；模块（子系统）与第三方库按 manifest.modules 按需添加。

# 基础库（任何游戏都要；nl_renderer 单体库的 imgui/rmlui/freetype 对象是链接
# 闭包实证必需——game.exe 三次链接迭代确认，与 viewer/game 引擎内链接同口径）
SDK_BASE_LIBS = [
    "nl_renderer.lib",
    "nl_core.lib",
    "thirdparty/mimalloc/mimalloc.lib",     # M-EFF0：nl_core allocator.cpp 引 mi_* 符号，漏了 gz-drive 链接必断
    "thirdparty/nvrhi/nvrhi.lib",
    "thirdparty/nvrhi/nvrhi_d3d12.lib",     # VULKAN 后端经 vulkan_replace 换 nvrhi_vk
    "nl_spdlog.lib",
    "nl_imgui.lib",
    "nl_imgui_node_editor.lib",
    "nl_rmlui.lib",
    "nl_freetype.lib",
    "thirdparty/glfw/src/glfw3.lib",
    "DirectX-Headers.lib",
    "DirectX-Guids.lib",
]
SDK_BASE_INCLUDES = [
    "thirdparty/tinygltf",                  # json.hpp 平铺（Component.hpp 序列化面）
    "thirdparty/glfw/include",              # nl/core/window.hpp #include <GLFW/glfw3.h>
]
SDK_BASE_HEADER_FILES = [
    ["thirdparty/nlohmann/json.hpp", "nlohmann/json.hpp"],  # main.cpp <nlohmann/json.hpp>
]
# 按需模块：manifest.modules 点名才进包（模块名 -> 追加 libs / extra_includes）
SDK_MODULES = {
    "physics": {"libs": ["thirdparty/jolt/Build/Jolt.lib"]},        # nl/physics
    "audio":   {"libs": ["nl_miniaudio.lib"]},                      # nl/audio
    "nav":     {"libs": ["thirdparty/recastnavigation/nl_recast.lib"]},  # nl/nav
    "meshing": {"libs": ["thirdparty/metis/nl_metis.lib"]},         # LOD 聚组（仅烘焙用 METIS）
    "net":     {"libs": ["thirdparty/enet/nl_enet.lib"]},           # nl/net
    "jobs":    {"extra_includes": ["thirdparty/taskflow"]},         # nl/core/jobgraph.hpp
    "db":      {"libs": ["nl_sqlite3.lib"]},                        # FOOT M-F1: nl/db（sqlite PIMPL）
    "crash":   {"libs": ["nl_crashrpt.lib",                        # FOOT: crashrpt3 静态库（minidump 崩溃报告）
                         "crashrptdump3100.exe"],                  # 崩溃写 dump 的外部辅助 exe（crInstall 硬要求）
                "extra_includes": ["thirdparty/crashrpt3/include"]},
}


def load_sdk_manifest(path: Path) -> dict:
    try:
        text = path.read_text(encoding="utf-8")
    except OSError as e:
        print(f"[package] ERROR: manifest 不可读 {path}: {e}", file=sys.stderr)
        sys.exit(2)
    try:
        m = json.loads(text)
    except json.JSONDecodeError as e:
        print(f"[package] ERROR: manifest JSON 语法错误 {path}: {e}", file=sys.stderr)
        sys.exit(2)
    if "game" not in m:
        print("[package] ERROR: manifest 缺必填键: game", file=sys.stderr)
        sys.exit(2)
    unknown = [x for x in m.get("modules", []) if x not in SDK_MODULES]
    if unknown:
        print(f"[package] ERROR: 未知模块 {unknown}（可用：{sorted(SDK_MODULES)}）",
              file=sys.stderr)
        sys.exit(2)
    return m


def sdk_libs_and_includes(manifest: dict, backend: str):
    """基础闭包 + 按需模块展开；返回 (libs, extra_includes)。"""
    libs = list(SDK_BASE_LIBS)
    extra_includes = list(SDK_BASE_INCLUDES)
    for mod in manifest.get("modules", []):
        spec = SDK_MODULES[mod]
        libs.extend(spec.get("libs", []))
        extra_includes.extend(spec.get("extra_includes", []))
    libs.extend(manifest.get("extra_libs", []))       # 逃生舱：定制库直接点名
    extra_includes.extend(manifest.get("extra_includes", []))
    if backend == "VULKAN":
        # 内置换库规则（manifest.vulkan_replace 可追加覆盖）
        replace = {"thirdparty/nvrhi/nvrhi_d3d12.lib":
                   "thirdparty/nvrhi/nvrhi_vk.lib"}
        replace.update(manifest.get("vulkan_replace", {}))
        libs = [replace.get(x, x) for x in libs]
    return libs, extra_includes


def sdk_plan(manifest: dict, root: Path, build_dir: Path, backend: str):
    """产出 [(src_abs, dst_rel, kind)] 计划；缺文件一次性报齐（fail-fast）。"""
    plan, missing = [], []
    libs, extra_includes = sdk_libs_and_includes(manifest, backend)

    def plan_tree(src: Path, dst: Path, kind: str) -> None:
        if not src.is_dir():
            missing.append(f"{kind}: {src}")
            return
        files = [p for p in src.rglob("*") if p.is_file()]
        if not files:
            missing.append(f"{kind}: {src} (空目录)")
            return
        for f in files:
            plan.append((f, dst / f.relative_to(src), kind))

    inc_root = Path("include")
    # 1) 公共头根（两棵 nl/ 树内容合并进 include/）
    for rel in manifest["header_roots"]:
        plan_tree(root / rel, inc_root, f"header[{rel}]")
    # 2) thirdparty 头目录（名字恰为 "include" 的目录用父名落位）
    for rel in extra_includes:
        src = root / rel
        name = src.name if src.name != "include" else src.parent.name
        plan_tree(src, inc_root / name, f"extra_include[{rel}]")
    # 3) 单文件头 [src, dst]（基础 nlohmann + manifest.header_files 追加）
    header_files = list(SDK_BASE_HEADER_FILES) + manifest.get("header_files", [])
    for item in header_files:
        src = root / item[0]
        if src.is_file():
            plan.append((src, inc_root / item[1], f"header_file[{item[0]}]"))
        else:
            missing.append(f"header_file: {src}")
    # 4) 静态库闭包 —— 落 lib/<backend>/（2026-11-22：nl_renderer 等是按后端
    # 编译的，双后端并装同名库会互相顶掉（去重保先）→ VULKAN 链接拉进 DX12
    # backend obj 直接 LNK2019。按后端分目录根治，游戏 CMake 按后端点名。）
    for rel in libs:
        src = build_dir / rel
        if src.is_file():
            plan.append((src, Path("lib") / backend / Path(rel).name, f"lib[{rel}]"))
        else:
            missing.append(f"lib: {src}")
    # 5) 字节码：build/<backend>/shaders -> shaders/<backend>/
    sh = manifest.get("shaders", "all")
    sh_src = build_dir / "shaders"
    if not sh_src.is_dir():
        missing.append(f"shaders: {sh_src}")
    elif sh == "all":
        plan_tree(sh_src, Path("shaders") / backend, "shaders")
    else:
        files = [p for p in sh_src.iterdir() if p.is_file()]
        if not files:
            missing.append(f"shaders: {sh_src} (空目录)")
        for f in files:
            if any(f.name.startswith(p + ".") for p in sh):
                plan.append((f, Path("shaders") / backend / f.name, "shaders"))
    # 6) 运行期资产（按游戏类型定制）
    for item in manifest.get("assets", []):
        src = root / item["src"]
        if src.is_dir():
            plan_tree(src, Path(item["dst"]), f"asset[{item['src']}]")
        elif src.is_file():
            plan.append((src, Path(item["dst"]), f"asset[{item['src']}]"))
        else:
            missing.append(f"asset: {src}")
    return plan, missing


def package_sdk(args) -> int:
    # 2026-11-22 事故修正：--backend 单后端重包会 rmtree 整个 out（原 386-388），
    # 把另一个后端的字节码/库洗掉（gz-drive VULKAN 字节码被 DX12 重包清空，
    # 游戏构建 copy_directory 失败）。改为支持 both：一次清空、双后端并装。
    backends = ["DX12", "VULKAN"] if args.backend == "both" else [args.backend.upper()]
    manifest_path = Path(args.manifest).resolve()
    manifest = load_sdk_manifest(manifest_path)
    out = Path(args.out).resolve() if args.out \
        else OUT_ROOT / (f"nl-engine-sdk-{manifest['game']}" if len(backends) > 1
                         else f"nl-engine-sdk-{manifest['game']}-{backends[0].lower()}")
    if args.build_dir and len(backends) > 1:
        print("[package] ERROR: --build-dir 只配单后端；both 走默认 "
              "build/DX12 + build/VULKAN", file=sys.stderr)
        return 2

    errors = []
    plans = []
    missing = []
    for backend in backends:
        build_dir = Path(args.build_dir).resolve() if args.build_dir \
            else BUILD_DIR / backend
        if not build_dir.is_dir():
            errors.append(f"缺构建树 {build_dir}（先跑 scripts/build-m0.2.bat {backend}）")
            continue
        plan, m = sdk_plan(manifest, REPO_ROOT, build_dir, backend)
        plans.append((backend, plan))
        missing += m
    if errors:
        for e in errors:
            print(f"[package] ERROR: {e}", file=sys.stderr)
        return 2
    if missing:
        print(f"[package] ERROR: 缺文件/空目录 {len(missing)} 项"
              f"（未写任何字节）：", file=sys.stderr)
        for e in missing:
            print(f"  - {e}", file=sys.stderr)
        return 2

    # 双后端同名目标去重（头/lib 公共部分只拷一次；shaders/<BE> 天然不冲突）
    seen = set()
    plan = []
    for _, sub in plans:
        for item in sub:
            if item[1] not in seen:
                seen.add(item[1])
                plan.append(item)

    if out.exists():
        print(f"[package] 目标已存在，先清理：{out}")
        shutil.rmtree(out)
    out.mkdir(parents=True)

    counts = {}
    for src, dst, kind in plan:
        dst_abs = out / dst
        dst_abs.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(src, dst_abs)
        counts[kind.split("[")[0]] = counts.get(kind.split("[")[0], 0) + 1

    total = sum(p.stat().st_size for p in out.rglob("*") if p.is_file())
    commit = git_commit()
    bes = "+".join(backends)
    (out / "PACKAGE.md").write_text(
        f"# nl-engine SDK 包（{bes} / {manifest['game']}）\n\n"
        f"- 引擎 commit: `{commit}`\n"
        f"- 后端: {bes}\n"
        f"- manifest: {manifest_path}\n"
        f"- 文件数: {len(plan)}（{counts}）\n"
        f"- 总大小: {total / 1024 / 1024:.1f} MiB\n\n"
        f"## 消费口径\n\n"
        f"- 头: `include/`（nl/ 公开树 + thirdparty 头，CMake 加对应子目录）\n"
        f"- 库: `lib/`（闭包见 manifest libs；VULKAN 后端经 vulkan_replace 换库，"
        f"双后端并装时 d3d12/vk 两套库共存，游戏按后端点名链接）\n"
        f"- 字节码: `shaders/<BE>/`（游戏 exe 放包内 `bin/<BE>/` 时\n"
        f"  nl::core::paths 自动解析 `../shaders/<BE>`；开发树布局由\n"
        f"  游戏侧把 `shaders/<BE>` 同步到 exe 两级上级的 `shaders/<BE>`）\n"
        f"- 资产: `assets/`（manifest 点名，按游戏类型定制）\n",
        encoding="utf-8", newline="\n")

    print(f"[package] SDK 包 = {out}")
    print(f"[package] 文件 {len(plan)}（{counts}）大小 {total / 1024 / 1024:.1f} MiB"
          f" commit={commit[:8]}")
    print("[package] 完成")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description="nl-engine 打包脚本（快照归档）")
    ap.add_argument("--version", default=None, help="包名后缀，默认 git describe")
    ap.add_argument("--out", default=None, help="输出根目录，默认 out/package/")
    ap.add_argument("--backend", choices=["both", "dx12", "vulkan"],
                    default="both", help="带哪些后端（默认 both）")
    ap.add_argument("--no-assets", action="store_true", help="不拷 assets/")
    ap.add_argument("--with-example", action="store_true",
                    help="附带 example/ 截图基线（约 128M）")
    ap.add_argument("--zip", action="store_true", help="额外产出 zip")
    ap.add_argument("--sdk", action="store_true",
                    help="游戏开发 SDK 包模式（需 --manifest，单后端）")
    ap.add_argument("--manifest", default=None,
                    help="游戏仓的打包清单 JSON（--sdk 必填）")
    ap.add_argument("--build-dir", default=None,
                    help="SDK 模式构建树覆盖（默认 build/<backend>；如 build/DX12-sdkpkg）")
    args = ap.parse_args()

    if args.sdk:
        if not args.manifest:
            print("[package] ERROR: --sdk 需要 --manifest", file=sys.stderr)
            return 2
        return package_sdk(args)

    version = args.version or git_describe()
    out_root = Path(args.out) if args.out else OUT_ROOT
    pkg_dir = out_root / f"nl-engine-{version}"
    if pkg_dir.exists():
        print(f"[package] 目标已存在，先清理：{pkg_dir}")
        shutil.rmtree(pkg_dir)

    backends = list(BACKENDS) if args.backend == "both" else [args.backend]

    # 前置检查：bin 与 shaders 必须齐，缺了就不该出包
    errors = []
    for be in backends:
        if not (BACKENDS[be]["bin"] / "viewer.exe").is_file():
            errors.append(f"缺 {BACKENDS[be]['bin'] / 'viewer.exe'}（未构建？）")
        if not BACKENDS[be]["shaders"].is_dir():
            errors.append(f"缺 shader 目录 {BACKENDS[be]['shaders']}")
    if errors:
        for e in errors:
            print(f"[package] ERROR: {e}", file=sys.stderr)
        return 2

    print(f"[package] version = {version}")
    print(f"[package] 输出   = {pkg_dir}")

    # 1. bin（exe + 运行时 DLL；.pdb 不进包）
    for be in backends:
        dst = pkg_dir / "bin" / be.upper()
        dst.mkdir(parents=True, exist_ok=True)
        n = 0
        for p in sorted(BACKENDS[be]["bin"].iterdir()):
            # clang_rt.asan*: 编译器运行时遗留（实测 viewer/nav-tools/imgui dll 均不依赖），
            # 带进包既增重又引入 LLVM 分发义务，过滤。
            if p.name.startswith("clang_rt.asan"):
                continue
            if p.is_file() and p.suffix.lower() in (".exe", ".dll"):
                shutil.copy2(p, dst / p.name)
                n += 1
        print(f"[package] bin/{be.upper()}: {n} 个 exe/dll（.pdb 已跳过）")

    # 2. shaders（按后端分目录）
    for be in backends:
        n = copy_tree(BACKENDS[be]["shaders"], pkg_dir / "shaders" / be.upper())
        print(f"[package] shaders/{be.upper()}: {n} 个文件")

    # 3. assets（默认带，--no-assets 关）
    if not args.no_assets:
        n = copy_tree(REPO_ROOT / "assets", pkg_dir / "assets")
        print(f"[package] assets: {n} 个文件")
    else:
        print("[package] assets: 跳过（--no-assets）")

    # 4. example（默认不带）
    if args.with_example:
        n = copy_tree(REPO_ROOT / "example", pkg_dir / "example")
        print(f"[package] example: {n} 个文件")
    else:
        print("[package] example: 跳过（默认关，--with-example 开）")

    # 5. 第三方许可汇总（发版硬要求；缺 LICENSE 只记录不拦截，README 显著提示）
    missing = collect_thirdparty_notices(pkg_dir)
    if missing:
        print(f"[package] 警告：{len(missing)} 个 thirdparty 库缺 LICENSE："
              + ", ".join(missing))
    else:
        print("[package] THIRD-PARTY-NOTICES.txt: 全库 LICENSE 齐")

    # 6. 根 LICENSE（仓库自述 MIT）
    root_lic = REPO_ROOT / "LICENSE"
    if root_lic.is_file():
        shutil.copy2(root_lic, pkg_dir / "LICENSE")

    # 7. manifest + readme
    manifest = build_manifest(pkg_dir, version, backends)
    write_readme(pkg_dir, backends, not args.no_assets,
                 args.with_example, missing)
    print(f"[package] MANIFEST.json: {len(manifest['bin'])} 后端 "
          f"{sum(len(v) for v in manifest['bin'].values())} exe 入账")

    # 8. 可选 zip
    if args.zip:
        zip_path = out_root / f"{pkg_dir.name}.zip"
        with zipfile.ZipFile(zip_path, "w", zipfile.ZIP_DEFLATED) as zf:
            for p in sorted(pkg_dir.rglob("*")):
                if p.is_file():
                    zf.write(p, p.relative_to(out_root))
        print(f"[package] zip: {zip_path} ({zip_path.stat().st_size >> 20} MB)")

    print("[package] 完成")
    return 0


if __name__ == "__main__":
    sys.exit(main())
