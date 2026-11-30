# M-FT2 acceptance driver (example/ft-m2): r.ibl / r.water / r.all.
#   ibl   (group B): base = --env ToyCar default ON; OFF = "r.ibl 0" must differ
#           (env light falls back to default constant, Q4=A)
#   water (group W): base = --water pulling; OFF = "r.water 0"; nowater = same
#           args without --water. Asserts OFF md5 == nowater md5 (water chain
#           fully off = equivalent to never having water) AND OFF != base.
#   rall  (group S): smoke -- night-demo + --bloom, then "r.all 0" must exit 0
#           and differ (bloom killed). Plain scene has no visible feature and
#           hiz-off is pixel-free by design -- differ needs an ON feature.
# ASCII only. Run: python example/ft-m2/render_all.py [name ...]
import hashlib
import os
import subprocess
import sys

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
OUT = os.path.join(ROOT, "example", "ft-m2")
LOG = os.path.join(ROOT, "build", "regression")

ND = ROOT + "/example/night-demo/night-demo.scene"
NDC = ["--mode", "scene", "--scene", ND, "--frames", "8", "--no-hud",
       "--size", "960x540", "--yaw", "40", "--pitch", "11", "--dist", "10",
       "--sky-bg", "--weather-seed", "7", "--weather-preset", "clear",
       "--weather-t", "580"]
IBL = ["--model", "ToyCar.glb",
       "--env", ROOT + "/assets/env/studio_01_2k.hdr", "--shading", "pbr",
       "--no-env-bg", "--tonemap", "none", "--sun", "0", "--cam-official",
       "--size", "960x540", "--frames", "8", "--no-hud"]
WAT = ["--mode", "pulling", "--model", "Suzanne-materials.nmesh",
       "--shading", "5", "--ssr", "--water", "--frames", "4", "--no-hud",
       "--size", "960x540", "--yaw", "12", "--pitch", "9", "--dist", "7"]

# (name, base_args, off_cvar, group)
SWITCHES = [
    ("ibl", IBL, "r.ibl", "B"),
    ("water", WAT, "r.water", "W"),
    ("rall", NDC + ["--bloom"], "r.all", "S"),
]


def md5(p):
    with open(p, "rb") as f:
        return hashlib.md5(f.read()).hexdigest()


def run(be, args, png, log_name):
    exe = os.path.join(ROOT, "build", be, "viewer.exe")
    full = args + ["--screenshot", png]
    os.makedirs(LOG, exist_ok=True)
    with open(os.path.join(LOG, log_name), "w") as lf:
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
                lname = "ft-m2-%s-%s-%s.log" % (name, tag, bel)
                argv = list(base)
                if extra:
                    argv += ["--console-exec", extra]
                return png, run(be, argv, png, lname)

            pb, okb = shot("base", "")
            if grp == "B":
                pf, okf = shot("off", cvar + " 0")
                if not (okb and okf):
                    fails.append((be, name, "render")); continue
                if md5(pf) == md5(pb):
                    fails.append((be, name, "OFF==base(switch dead)")); continue
            elif grp == "W":
                pf, okf = shot("off", cvar + " 0")
                pngn = os.path.join(OUT, "%s-nowater-%s.png" % (name, bel))
                args_nw = [a for a in base if a != "--water"]
                okn = run(be, args_nw, pngn, "ft-m2-%s-nowater-%s.log" % (name, bel))
                if not (okb and okf and okn):
                    fails.append((be, name, "render")); continue
                if md5(pf) != md5(pngn):
                    fails.append((be, name, "OFF!=no-water baseline")); continue
                if md5(pf) == md5(pb):
                    fails.append((be, name, "OFF==base(water never on)")); continue
            else:  # S smoke
                pf, okf = shot("off", cvar + " 0")
                if not (okb and okf):
                    fails.append((be, name, "render")); continue
                if md5(pf) == md5(pb):
                    fails.append((be, name, "r.all 0 had no effect")); continue
            print("[OK] %s %s" % (be, name))
    if fails:
        print("FT-M2 RENDER: %d FAIL -> %r" % (len(fails), fails))
        return 1
    print("FT-M2 RENDER: ALL GREEN (%d switches x2 backends)"
          % (len(only) if only else len(SWITCHES)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
