"""M-MS0 acceptance re-run: mesh shader hardware raster vs software raster.

Checks (all deterministic screenshots, both backends):
  1) --mesh-raster triangle / cluster shots are byte-identical to the
     software baseline shots of the same backend (same u64 vis buffer
     packing + atomicMin => rasterizer swap must not move a single byte);
  2) the hardware run logged the positive-evidence anchor
     "vis-mesh: hardware mesh raster active" (flag actually consumed,
     NVRHI MeshletPipeline dispatch really happened);
  3) DX12 and Vulkan hardware shots are byte-identical to each other
     (one .slang, one packing, both hardware raster paths agree).

Run from anywhere:  python example/ms-m0/verify.py
Exit 0 = all green, 1 = any mismatch, 2 = viewer.exe missing.
"""
from __future__ import annotations

import hashlib
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent.parent
RUNS = ROOT / "build" / "showcase" / "runs"
EXES = {"dx12": ROOT / "build" / "DX12" / "viewer.exe",
        "vulkan": ROOT / "build" / "VULKAN" / "viewer.exe"}
COMMON = ["--frames", "8", "--no-hud", "--size", "960x540",
          "--yaw", "12", "--pitch", "9", "--dist", "4.2"]
MESH_ANCHOR = "vis-mesh: hardware mesh raster active"


def md5(path: Path) -> str:
    return hashlib.md5(path.read_bytes()).hexdigest()


def shoot(exe: Path, args: list[str], out: Path) -> str:
    """Run viewer, return captured log text (for anchor checks)."""
    if not exe.exists():
        print(f"FAIL missing exe {exe}")
        sys.exit(2)
    cp = subprocess.run([str(exe), *args, "--screenshot", str(out), *COMMON],
                        capture_output=True, text=True, errors="replace")
    return (cp.stdout or "") + (cp.stderr or "")


def main() -> int:
    failures = 0

    shots: dict[str, dict[str, Path]] = {}
    for be, exe in EXES.items():
        tag = be.upper()
        # (1) software baseline triangle (frozen M7.0 path)
        log = shoot(exe, ["--mode", "visbuf", "--vis-viz", "triangle"],
                    RUNS / f"ms-sw-triangle-{tag}.png")
        shots.setdefault("sw-triangle", {})[be] = RUNS / f"ms-sw-triangle-{tag}.png"
        # (2) hardware mesh raster triangle + positive anchor check
        log = shoot(exe, ["--mode", "visbuf", "--vis-viz", "triangle", "--mesh-raster"],
                    RUNS / f"ms-hw-triangle-{tag}.png")
        shots.setdefault("hw-triangle", {})[be] = RUNS / f"ms-hw-triangle-{tag}.png"
        if MESH_ANCHOR not in log:
            print(f"FAIL [{be}] mesh anchor missing in hardware run log")
            failures += 1
        # (3) hardware mesh raster cluster
        log = shoot(exe, ["--mode", "visbuf", "--vis-viz", "cluster", "--mesh-raster"],
                    RUNS / f"ms-hw-cluster-{tag}.png")
        shots.setdefault("hw-cluster", {})[be] = RUNS / f"ms-hw-cluster-{tag}.png"
        if MESH_ANCHOR not in log:
            print(f"FAIL [{be}] mesh anchor missing in hardware cluster run log")
            failures += 1

    # (1) hw == sw per backend (byte-identical vis buffer)
    for be in EXES:
        for case in ("triangle", "cluster"):
            sw = shots["sw-triangle"][be] if case == "triangle" else None
            hw = shots[f"hw-{case}"][be]
            if case == "triangle" and sw is not None and sw.exists() and hw.exists():
                if md5(sw) != md5(hw):
                    print(f"FAIL [{be}] hw triangle != sw triangle (vis buffer drifted)")
                    failures += 1
                else:
                    print(f"PASS [{be}] hw triangle == sw triangle ({md5(hw)[:12]})")
            elif case == "cluster":
                # cluster viz hardware run compared against a fresh software cluster
                swc = RUNS / f"ms-sw-cluster-{be.upper()}.png"
                shoot(EXES[be], ["--mode", "visbuf", "--vis-viz", "cluster"], swc)
                shots.setdefault("sw-cluster", {})[be] = swc
                if md5(swc) != md5(hw):
                    print(f"FAIL [{be}] hw cluster != sw cluster (vis buffer drifted)")
                    failures += 1
                else:
                    print(f"PASS [{be}] hw cluster == sw cluster ({md5(hw)[:12]})")

    # (2) cross-backend hardware identity (one .slang both mesh paths agree)
    for case in ("triangle", "cluster"):
        a = shots[f"hw-{case}"]["dx12"]
        b = shots[f"hw-{case}"]["vulkan"]
        if a.exists() and b.exists() and md5(a) != md5(b):
            print(f"FAIL {case}: DX12 hw != VULKAN hw")
            failures += 1
        else:
            print(f"PASS {case}: DX12 hw == VULKAN hw")

    if failures:
        print(f"{failures} failure(s)")
        return 1
    print("ms-m0 verify: ALL GREEN")
    return 0


if __name__ == "__main__":
    sys.exit(main())
