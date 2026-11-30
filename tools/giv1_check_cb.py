import os, subprocess, glob

root = r"E:\UE_STUDY_2026\nl-engine-gi-vol"
os.chdir(root)

# 1) exe timestamps (freshness / anti-stale check)
for be in ("DX12", "VULKAN"):
    exe = os.path.join("build", be, "viewer.exe")
    st = os.stat(exe)
    import datetime
    print(f"[exe] {be}: {datetime.datetime.fromtimestamp(st.st_mtime):%Y-%m-%d %H:%M:%S} size={st.st_size}")

# 2) froxe blob landing
for be in ("DX12", "VULKAN"):
    hits = []
    for p in glob.glob(os.path.join("build", be, "**", "*froxe*"), recursive=True):
        hits.append(os.path.relpath(p, root))
    print(f"[blobs] {be}: {hits}")

# 3) CB size via dxc -dumpbin on csFroxeFillShadow (dxil)
dxc = None
for cand in (r"E:\UE_STUDY_2026\.build-tools\dxc\dxc.exe",
             os.path.join(root, "build", "DX12", "shaders")):
    if cand.endswith(".exe") and os.path.exists(cand):
        dxc = cand
        break
if dxc is None:
    # find dxc in PATH or known spots
    for p in glob.glob(r"E:\UE_STUDY_2026\**\dxc.exe", recursive=True)[:3]:
        dxc = p
        break
print("[dxc]", dxc)
blob = os.path.join("build", "DX12", "shaders", "froxel.csfroxefillshadow.dxil.bin")
if not os.path.exists(blob):
    cands = glob.glob(os.path.join("build", "DX12", "**", "*csfroxefillshadow*"), recursive=True)
    print("[blob search]", [os.path.relpath(c, root) for c in cands])
    blob = cands[0] if cands else None
if dxc and blob:
    r = subprocess.run([dxc, "-dumpbin", blob], capture_output=True, text=True, errors="ignore")
    txt = r.stdout + r.stderr
    # constant buffer sizes appear as: constant buffers, CB size lines "cB" decls
    import re
    for line in txt.splitlines():
        if re.search(r"cbuffer|constant buffer|CB0|cbuffer.*size|; cbuffer", line, re.I):
            print("[dumpbin]", line.strip())
    m = re.findall(r"def cbuffer\s+\w+.*", txt)
    for x in m[:10]:
        print("[dumpbin-decl]", x)
    # fallback: print lines mentioning 192 / 176 / 48 floats
    for line in txt.splitlines():
        if re.search(r"\b(192|176|48)\b", line) and ("cbuffer" in line.lower() or "buffer" in line.lower()):
            print("[size-hit]", line.strip())
else:
    print("[dumpbin] skipped: dxc or blob not found")
