# M-RF1 post-split fixer: applies the known fix set to the freshly split TUs.
# Run AFTER tools/rf1_split.py. Idempotent.
import io
import glob

DEFINE_A = "#define NOMINMAX           // min/max macro guard (main.cpp parity)"
DEFINE_B = "#define WIN32_LEAN_AND_MEAN"
NS_OPEN = "namespace nl::renderer::detail {  // M-RF1: same ns as hpp declarations\n"
NS_CLOSE = "} // namespace nl::renderer::detail\n"
NL = chr(10)

for f in glob.glob("viewer/viewer_*.cpp"):
    lines = io.open(f, encoding="utf-8").read().split(NL)
    if "NOMINMAX" not in NL.join(lines[:10]):
        wi = next(i for i, l in enumerate(lines) if l.startswith("#include <windows.h>"))
        lines[wi:wi] = [DEFINE_A, DEFINE_B]
    for sig in ("int runNormal(const Options&", "std::function<void()> registerViewerConsole"):
        i = next((i for i, l in enumerate(lines) if l.startswith(sig)), None)
        if i is None:
            continue
        j = i
        while j < len(lines) and not lines[j].rstrip().endswith("{"):
            j += 1
        for k in range(i, j + 1):
            lines[k] = lines[k].replace(" = nullptr", "").replace(" = false", "")
        break
    if not any(l.startswith("namespace nl::renderer::detail") for l in lines):
        li = max(i for i, l in enumerate(lines) if l.startswith("#include"))
        lines.insert(li + 1, NL + NS_OPEN)
        lines.append(NS_CLOSE)
    io.open(f, "w", encoding="utf-8", newline=NL).write(NL.join(lines))
    print("fixed:", f)

# WorldSample struct: relocate from normal TU tail to scene TU head
pn = "viewer/viewer_mode_normal.cpp"
lines = io.open(pn, encoding="utf-8").read().split(NL)
s = next((i for i, l in enumerate(lines) if l.startswith("struct WorldSample")), None)
if s is not None:
    c = s
    while c > 0 and lines[c - 1].strip().startswith("//"):
        c -= 1
    e = next(i for i in range(s, len(lines)) if lines[i].strip() == "};") + 1
    block = lines[c:e]
    del lines[c:e]
    io.open(pn, "w", encoding="utf-8", newline=NL).write(NL.join(lines))
    ps = "viewer/viewer_mode_scene.cpp"
    sl = io.open(ps, encoding="utf-8").read().split(NL)
    t = next(i for i, l in enumerate(sl) if l.startswith("static WorldSample decomposeWorldTRS"))
    tc = t
    while tc > 0 and sl[tc - 1].strip().startswith("//"):
        tc -= 1
    sl[tc:tc] = block + [""]
    io.open(ps, "w", encoding="utf-8", newline=NL).write(NL.join(sl))
    print("WorldSample relocated to scene TU")
else:
    print("WorldSample already in scene TU")

# hpp include completion (World-first scene order + net) if missing
h = "viewer/viewer_internal.hpp"
hs = io.open(h, encoding="utf-8").read().split(NL)
hl = [i for i, l in enumerate(hs) if l.startswith("#include")]
need = ["nl/net/Net.hpp", "nl/scene/World.hpp", "nl/scene/Component.hpp",
        "nl/scene/System.hpp", "nl/scene/TrafficCarComponent.hpp",
        "nl/scene/SignalLampComponent.hpp", "nl/scene/NavAgentComponent.hpp",
        "nl/scene/AssetName.hpp"]
have = [hs[i] for i in hl]
missing = [n for n in need if not any(n in l for l in have)]
if missing:
    first_scene = next((i for i in hl if "nl/scene/" in hs[i]), hl[-1] + 1)
    add = sorted(('#include "' + n + '"') for n in missing)
    ws = [a for a in add if "World.hpp" in a]
    if ws:
        add.remove(ws[0])
        add.insert(0, ws[0])
    hs[first_scene:first_scene] = add
    io.open(h, "w", encoding="utf-8", newline=NL).write(NL.join(hs))
    print("hpp includes added:", missing)
else:
    print("hpp includes complete")
print("postfix done")
