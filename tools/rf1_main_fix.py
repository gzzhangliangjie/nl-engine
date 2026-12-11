# M-RF1 main.cpp cleaner: applies ALL known transforms to a HEAD-fresh main.cpp.
# Run after: git checkout -- viewer/main.cpp && python tools/rf1_split.py && python tools/rf1_postfix.py
# (split/postfix regenerate the other TUs; this script fixes ONLY main.cpp.)
import io
import subprocess

src = subprocess.check_output(["git", "show", "HEAD:viewer/main.cpp"]).decode("utf-8").replace("\r\n", "\n").split("\n")


def find(prefix, start=0):
    return next(i for i in range(start, len(src)) if src[i].startswith(prefix))


def braced(prefix):
    s = find(prefix)
    d = 0
    seen = False
    for k in range(s, len(src)):
        d += src[k].count("{") - src[k].count("}")
        if "{" in src[k]:
            seen = True
        if seen and d == 0:
            return s, k + 1
    raise AssertionError(prefix)


# ranges to REMOVE from main (moved to other TUs / hpp):
removals = []
removals.append(braced("struct SpriteDemoState {"))                 # -> hpp
removals.append(braced("struct VehicleCVars {"))                    # -> hpp
removals.append((find("VehicleCVars registerVehicleConsole"),       # -> console TU
                 braced("VehicleCVars registerVehicleConsole(bool* driveHudOn) {")[1]))
removals.append((find("struct EditorEmbed {"),                      # -> editor_embed TU
                 find("std::function<void()> registerViewerConsole")))
removals.append(braced("std::function<void()> registerViewerConsole(nl::viewer::ViewerCamera* camera, bool* hudEnabled,"))  # -> console TU
removals.append((find("static auto resolveViewProjection"),         # -> console TU
                 find("static void propPanelSync")))
removals.append((find("static void propPanelSync"),                 # -> console TU
                 find("int runNormal(const Options&")))
removals.append(braced("int runNormal(const Options&"))             # -> normal TU
removals.append((find("static WorldSample decomposeWorldTRS"),      # -> scene TU
                 find("int runMode(nl::core::ViewMode")))
# weather wPrev statics block (-> normal TU)
ws = find("static bool  wPrevValid_")
we = find("static float wPrevWet_") + 1
removals.append((ws, we))
# kColors + kColorCount (-> hpp)
kc = braced("const nl::renderer::ClearColor kColors")
removals.append(kc)
kcl = find("constexpr int kColorCount")
removals.append((kcl, kcl + 1))

# merge/verify non-overlap
removals.sort()
merged = []
for s, e in removals:
    if merged and s <= merged[-1][1]:
        merged[-1] = (merged[-1][0], max(merged[-1][1], e))
    else:
        merged.append((s, e))
for a, b in zip(merged, merged[1:]):
    assert a[1] <= b[0], (a, b)

weather = src[ws:we]
kcolors = src[kc[0]:kc[1]] + [src[kcl]]

out = []
skip = set()
for s, e in merged:
    skip.update(range(s, e))
for i, l in enumerate(src):
    if i in skip:
        continue
    l = l.replace("static RENDERDOC_API_1_6_0* g_rdocApi", "RENDERDOC_API_1_6_0* g_rdocApi")
    l = l.replace("static void initRenderDocCapture", "void initRenderDocCapture")
    l = l.replace("static void maybeTriggerRenderDocCapture", "void maybeTriggerRenderDocCapture")
    out.append(l)

# insert internal include after last head include
li = max(i for i, l in enumerate(out[:100]) if l.startswith("#include"))
out.insert(li + 1, '#include "viewer_internal.hpp"  // M-RF1：共享声明')

# remove HEAD anon ns pair
oi = next(i for i, l in enumerate(out) if l == "namespace {")
ci = next(i for i, l in enumerate(out) if l == "} // namespace")
del out[ci]
del out[oi]

# wrap body in detail ns (before int main close it; main() itself outside via re-open trick:
# simplest = keep main() inside detail too is ILLEGAL (main must be global) -> close before main)
mi = next(i for i, l in enumerate(out) if l.startswith("int main("))
out.insert(mi, "} // namespace nl::renderer::detail")
ns_open = "namespace nl::renderer::detail {  // M-RF1：与各 TU 同 ns"
ii = max(i for i, l in enumerate(out[:mi]) if l.startswith("#include"))
out.insert(ii + 1, "\n" + ns_open)
# main() needs using to see detail names
mi = next(i for i, l in enumerate(out) if l.startswith("int main("))
out.insert(mi + 1, "    using namespace nl::renderer::detail;   // M-RF1")

bal = sum(l.count("{") - l.count("}") for l in out)
assert bal == 0, bal
io.open("viewer/main.cpp", "w", encoding="utf-8", newline="\n").write("\n".join(out))
print("main.cpp fixed:", len(out), "lines; balance 0")
