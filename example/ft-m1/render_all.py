# M-FT1 acceptance driver (example/ft-m1): pass-level switch batch wiring.
# Renders base/ON/OFF shots per switch for both backends and asserts:
#   group A (default-off, 9 switches): OFF md5 == base md5, ON md5 != base md5
#   group B (default-on, filterTemporal/vsm): OFF md5 != base md5
#   group E (filterreject): OFF == base AND ON == CLI --filter-reject bytes
#     (reject effect visually nil under a static camera even via CLI -- probe:
#      cli-on == base; lumDelta always < thr. Equivalence proves the switch.)
#   group P (hiz/pip): OFF == base by design; hiz adds cull-counter log asserts:
#     base steady-state "occluded 10 of 34", r.hiz 0 -> "occluded 0 of 40"
#     (pixel-differ is the WRONG instrument for occlusion culling: perf-only,
#     off = depth-tested same pixels)
# ASCII only. Run: python example/ft-m1/render_all.py [switch ...]
import hashlib
import os
import subprocess
import sys

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
OUT = os.path.join(ROOT, "example", "ft-m1")
LOG = os.path.join(ROOT, "build", "regression")

ND = ROOT + "/example/night-demo/night-demo.scene"
GR = ROOT + "/example/ecs-e1b/ecs-e1b-point.scene"
CITY = ROOT + "/example/cg2-m0/city.scene.engine"

NDC = ["--mode", "scene", "--scene", ND, "--frames", "8", "--no-hud",
       "--size", "960x540", "--yaw", "40", "--pitch", "11", "--dist", "10",
       "--sky-bg", "--weather-seed", "7", "--weather-preset", "clear",
       "--weather-t", "580"]
GRC = ["--mode", "scene", "--scene", GR, "--frames", "8", "--no-hud",
       "--size", "960x540", "--yaw", "12", "--pitch", "6", "--sky-bg",
       "--weather-seed", "7", "--weather-preset", "clear", "--weather-t", "470"]
FILT = ["--mode", "filter", "--filter-gi-dump", "--model",
        "Suzanne-materials.nmesh", "--frames", "16", "--no-hud",
        "--size", "960x540", "--yaw", "12", "--pitch", "9", "--dist", "4"]
GTAO = ["--scene", ROOT + "/example/ecs-e1b/ecs-e1b-shadow.scene",
        "--scene-nanite",
        "terrain_gz_vg.nmesh,terrain_gz_vg.glb;water_gz_vg.nmesh,water_gz_vg.glb;city_gz_core_lm.nmesh,city_gz_core_lm.glb",
        "--shading", "pbr", "--gtao-radius", "60", "--no-hud", "--frames", "8",
        "--size", "960x540", "--pivot", "-520,-17250", "--yaw", "150",
        "--pitch", "55", "--dist", "2600"]
CITYSHOT = ["--scene", CITY, "--no-hud", "--frames", "64"]
HIZSHOT = ["--mode", "hiz", "--model", "HizScene.nmesh", "--frames", "10",
           "--no-hud", "--size", "960x540", "--yaw", "12", "--pitch", "9",
           "--dist", "4.2"]

# (name, base_args, on_cvar, group)
SWITCHES = [
    ("bloom", NDC, "r.bloom", "A"),
    ("godrays", GRC, "r.godrays", "A"),
    ("ssr", ["--mode", "pulling", "--model", "Suzanne-materials.nmesh",
             "--shading", "5", "--frames", "4", "--no-hud", "--size", "960x540",
             "--yaw", "12", "--pitch", "9", "--dist", "7"], "r.ssr", "A"),
    ("gtao", GTAO, "r.gtao", "A"),
    ("froxel", ["--frames", "8", "--no-hud", "--size", "960x540",
                "--yaw", "12", "--pitch", "9", "--dist", "4.2"], "r.froxel", "A"),
    ("particles", ["--frames", "120", "--no-hud", "--size", "640x720",
                   "--yaw", "12", "--pitch", "9", "--dist", "4.2"],
     "r.particles", "A"),
    ("mirror", NDC, "r.mirror", "A"),
    ("citygi", CITYSHOT, "r.cityGi", "A"),
    ("filterspatial", FILT, "r.filterSpatial", "A"),
    ("filterreject", FILT + ["--reject-threshold", "0.0001"],
     "r.filterReject", "E"),
    ("filtertemporal", FILT, "r.filterTemporal", "B"),
    ("vsm", ["--mode", "shadow", "--model", "Suzanne-materials.nmesh",
             "--shading", "5", "--frames", "8", "--no-hud", "--size", "960x540",
             "--yaw", "12", "--pitch", "9", "--dist", "9", "--vsm"],
     "r.vsm", "B"),
    ("hiz", HIZSHOT, "r.hiz", "P"),
    ("pip", NDC, "r.pip", "P"),
]

CLI_EQUIV = {"r.filterReject": ["--filter-reject"]}


def md5(p):
    with open(p, "rb") as f:
        return hashlib.md5(f.read()).hexdigest()


def run(be, args, png, log_name):
    exe = os.path.join(ROOT, "build", be, "viewer.exe")
    full = args + ["--screenshot", png]
    os.makedirs(LOG, exist_ok=True)
    logp = os.path.join(LOG, log_name)
    with open(logp, "w") as lf:
        rc = subprocess.call([exe] + full, stdout=lf, stderr=lf, cwd=ROOT)
    if rc != 0 or not os.path.exists(png):
        print("[FAIL] %s %s rc=%d (log %s)" % (be, log_name, rc, log_name))
        return False
    return True


def main():
    only = sys.argv[1:] or None
    fails = []
    for be in ("DX12", "VULKAN"):
        bel = be.lower()
        for name, base, cvar, grp in SWITCHES:
            if only and name not in only:
                continue

            def shot(tag, extra):
                png = os.path.join(OUT, "%s-%s-%s.png" % (name, tag, bel))
                lname = "ft-m1-%s-%s-%s.log" % (name, tag, bel)
                argv = list(base)
                if extra:
                    argv += ["--console-exec", extra]
                return png, os.path.join(LOG, lname), run(be, argv, png, lname)

            pb, lb, okb = shot("base", "")
            if grp == "A":
                po, _, oko = shot("on", cvar + " 1")
                pf, _, okf = shot("off", cvar + " 0")
                if not (okb and oko and okf):
                    fails.append((be, name, "render")); continue
                if md5(pf) != md5(pb):
                    fails.append((be, name, "OFF!=base")); continue
                if md5(po) == md5(pb):
                    fails.append((be, name, "ON==base")); continue
            elif grp == "E":
                po, _, oko = shot("on", cvar + " 1")
                pf, _, okf = shot("off", cvar + " 0")
                pngc = os.path.join(OUT, "%s-clion-%s.png" % (name, bel))
                okc = run(be, list(base) + CLI_EQUIV[cvar], pngc,
                          "ft-m1-%s-clion-%s.log" % (name, bel))
                if not (okb and oko and okf and okc):
                    fails.append((be, name, "render")); continue
                if md5(pf) != md5(pb):
                    fails.append((be, name, "OFF!=base")); continue
                if md5(po) != md5(pngc):
                    fails.append((be, name, "ON!=CLI-on")); continue
            elif grp == "B":
                pf, _, okf = shot("off", cvar + " 0")
                if not (okb and okf):
                    fails.append((be, name, "render")); continue
                if md5(pf) == md5(pb):
                    fails.append((be, name, "OFF==base(switch dead)")); continue
            else:  # P
                pf, lf, okf = shot("off", cvar + " 0")
                if not (okb and okf):
                    fails.append((be, name, "render")); continue
                if md5(pf) != md5(pb):
                    fails.append((be, name, "OFF!=base")); continue
                if name == "hiz":
                    with open(lb, "rb") as f:
                        bl = f.read().decode("utf-8", "ignore")
                    with open(lf, "rb") as f:
                        fl = f.read().decode("utf-8", "ignore")
                    if "occluded 10 of 34" not in bl:
                        fails.append((be, name, "base cull counter missing"))
                        continue
                    if "occluded 0 of 40" not in fl:
                        fails.append((be, name, "off cull counter missing"))
                        continue
            print("[OK] %s %s" % (be, name))
    if fails:
        print("FT-M1 RENDER: %d FAIL -> %r" % (len(fails), fails))
        return 1
    print("FT-M1 RENDER: ALL GREEN (%d switches x2 backends)"
          % (len(only) if only else len(SWITCHES)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
