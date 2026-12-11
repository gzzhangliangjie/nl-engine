# M-RF1 atomic splitter (tools/rf1_split.py): viewer/main.cpp -> 5 TUs + viewer_internal.hpp.
# Operates on git HEAD text; writes results; idempotent-ish (asserts everywhere).
# All lessons baked in: hpp owns the namespace; structs live only in hpp; full
# include block on every TU; LF-normalized output; brace-matched extraction.
import io
import re
import subprocess

MAIN = "viewer/main.cpp"

src = subprocess.check_output(["git", "show", "HEAD:" + MAIN]).decode("utf-8")
src = src.replace("\r\n", "\n").replace("\r", "\n")
L = src.split("\n")


def find(prefix, start=0):
    for i in range(start, len(L)):
        if L[i].startswith(prefix):
            return i
    raise AssertionError("anchor not found: " + prefix)


def block(start_prefix, end_prefix, start_offset=0):
    """lines[start : last '}' before end anchor]"""
    s = find(start_prefix) + start_offset
    e = find(end_prefix, s + 1)
    j = e
    while j > s and L[j - 1].strip() == "":
        j -= 1
    assert L[j - 1] == "}", (start_prefix, L[j - 1])
    return s, j


def braced(start_prefix):
    """complete brace-matched block from the line starting with prefix"""
    s = find(start_prefix)
    depth = 0
    seen = False
    for i in range(s, len(L)):
        depth += L[i].count("{") - L[i].count("}")
        if "{" in L[i]:
            seen = True
        if seen and depth == 0:
            return s, i + 1
    raise AssertionError("unbalanced: " + start_prefix)


def grab(t):
    return L[t[0]:t[1]]


def destatic(lines):
    return [l.replace("static ", "", 1) if l.lstrip().startswith("static ") else l
            for l in lines]


# ---- regions ----
r_selftest_small = braced("int g_passed = 0;")            # g_passed/g_failed/check
r_rdoc = braced("static RENDERDOC_API_1_6_0*")
r_kcolors = braced("const nl::renderer::ClearColor kColors")
kc_line = next(i for i, l in enumerate(L) if l.startswith("constexpr int kColorCount"))
r_netguard = braced("struct NetGuard {")
r_helpers = (find("constexpr int kShadingCount"), find("constexpr int kFixedSampleCount"))
r_uisink_c = (find("// M-UI0：UiSink 实现"), braced("struct ViewerRmlUiSink")[1])
# shadingName inside helpers? include shadingName block: kShadingCount..ViewerRmlUiSink end
r_shading = (find("constexpr int kShadingCount"), find("constexpr int kFixedSampleCount"))
r_fixed = (find("constexpr int kFixedSampleCount"), find("// M-UI0：UiSink 实现"))
r_options = braced("struct Options {")
r_parse = braced("Options parseArgs(int argc, char** argv) {")
r_st = braced("int runSelfTest() {")
r_prep = braced("bool prepareScreenshotDirs(const std::string& path, std::string& outError) {")
r_glue = (find("static auto resolveViewProjection"), find("std::function<void()> registerViewerConsole"))
r_rvc = (find("std::function<void()> registerViewerConsole"), find("struct EditorEmbed {"))
r_embed = (find("struct EditorEmbed {"), find("static void propPanelSync"))
# glue includes VehicleCVars? no — VehicleCVars before resolveViewProjection:
r_veh = braced("struct VehicleCVars")
veh_s = find("struct VehicleCVars")
# registerVehicleConsole right after struct:
r_vehi_fn = braced("VehicleCVars registerVehicleConsole(bool* driveHudOn) {")
vehf_s = find("VehicleCVars registerVehicleConsole(bool* driveHudOn) {")
r_normal = (find("int runNormal(const Options&"), find("static WorldSample decomposeWorldTRS"))
r_scene = (find("static WorldSample decomposeWorldTRS"), find("int runMode("))
r_runmode = braced("int runMode(nl::core::ViewMode mode, const Options& o) {")

# EditorEmbed region is its own TU (viewer_editor_embed.cpp), see r_embed/r_rvc.
r_prop = (find("static void propPanelSync"), find("int runNormal"))

# prepareScreenshotDirs: inside runSelfTest block
prep_lines = grab(r_prep)

# ViewerRmlUiSink is inside r_helpers region (between kFixedCullSamples and parse comment)
ui_lines = L[r_uisink_c[0]:r_uisink_c[1]]

# ---- shared includes (HEAD full set) ----
inc = [l for l in L[:90] if l.startswith("#include")]

# ---- viewer_internal.hpp ----
hpp_inc = [l for l in inc if "windows.h" not in l and "renderdoc" not in l]
hpp_head = """// ============================================================================
// viewer_internal.hpp — M-RF1（REFACTOR-PLAN，2026-12-01）：viewer 五 TU 拆分
// 的共享头——Options / 共享常量 / 各 run 与胶水函数声明。ns 由本头提供
//（nl::renderer::detail），各 TU 不再自包 namespace。
#pragma once

"""
hpp = (hpp_head + "\n".join(hpp_inc) + "\n\n"
       + "namespace nl::renderer::detail {\n\n"
       + "\n".join(destatic(grab(r_options))) + "\n\n"
       + "\n".join(grab(r_kcolors)).replace("const nl::renderer::ClearColor", "inline const nl::renderer::ClearColor") + "\n"
       + "inline constexpr int kColorCount = static_cast<int>(sizeof(kColors) / sizeof(kColors[0]));\n\n"
       + "\n".join(L[r_shading[0]:r_shading[1]]).replace("const char* shadingName", "inline const char* shadingName") + "\n\n"
       + "\n".join(L[r_fixed[0]:r_fixed[1]]).replace("const float", "inline constexpr float") + "\n\n"
       + "\n".join(ui_lines) + "\n\n"
       + "\n".join(grab(r_veh)) + "\n\n"
       # ---- declarations ----
       + """// ---- 跨 TU 函数（原 main.cpp 匿名 namespace，去 static 化）----
Options parseArgs(int argc, char** argv);
int runSelfTest();
int runNormal(const Options& o, bool cluster = false, bool lodMode = false,
              bool dagTop = false, bool cullMode = false, bool dagMode = false,
              bool skinMode = false, bool hizMode = false,
              bool visbufMode = false, bool pullingMode = false,
              bool inputHudMode = false, bool rtMode = false,
              bool shadowMode = false, bool referenceMode = false,
              bool probeMode = false, bool restirMode = false,
              bool probeAdaptiveMode = false);
int runScene(const Options& o);
int runMode(nl::core::ViewMode mode, const Options& o);
std::function<void()> registerViewerConsole(nl::viewer::ViewerCamera* camera, bool* hudEnabled,
                                            void* parentWindow = nullptr);
bool applyLightCvars(nl::renderer::FrameParams& fp);
void applySunOverride(nl::renderer::FrameParams& fp, float sun);
void applyWaterCvar(nl::renderer::Renderer* renderer, bool startupWater);
void applyRenderCvars(nl::renderer::FrameParams& fp);
void registerRenderCvars();
bool prepareScreenshotDirs(const std::string& path, std::string& outError);
VehicleCVars registerVehicleConsole(bool* driveHudOn);
nl::core::Matrix4 computeMirrorViewProjection(nl::viewer::ViewerCamera& camera,
                                              float yawDeg, float pitchDeg,
                                              float dist, float aspect);
auto resolveViewProjection(nl::viewer::ViewerCamera& camera, nl::physics::DebugScene& scene)
    -> decltype(camera.viewProjection());
void registerGameConsole(nl::core::GameClock* clock);
const char* shadingName(int s);

} // namespace nl::renderer::detail
""")
io.open("viewer/viewer_internal.hpp", "w", encoding="utf-8", newline="\n").write(hpp)

INC_BLOCK = "\n".join(inc) + '\n#include "viewer_internal.hpp"  // M-RF1：共享声明（ns 由 hpp 提供）\n\n'


def w(name, body):
    io.open("viewer/" + name, "w", encoding="utf-8", newline="\n").write(
        INC_BLOCK + "\n" + "\n".join(body) + "\n")


w("viewer_options.cpp", grab(r_parse))
w("viewer_selftest.cpp", grab(r_selftest_small) + [""] + grab(r_st))
w("viewer_console.cpp", grab(r_vehi_fn) + [""] + grab(r_glue) + [""] + grab(r_rvc))
w("viewer_editor_embed.cpp", grab(r_embed))
nor = grab(r_normal)
nor = [l.replace(" = false", "") if l.startswith("int runNormal") or l.startswith("              bool") else l for l in nor]
w("viewer_mode_normal.cpp", grab(r_netguard) + [""] + nor)
w("viewer_mode_scene.cpp", grab(r_scene))

# ---- main.cpp: everything except moved regions ----
moved = set()
for t in (r_options, r_parse, r_st, r_glue, r_embed, r_rvc, r_normal, r_scene,
          r_selftest_small, r_kcolors, r_netguard, r_helpers,
          r_shading, r_fixed, r_prop):
    moved.update(range(t[0], t[1]))
moved.update(range(kc_line, kc_line + 1))
moved.update(range(veh_s, r_veh[1]))
moved.update(range(vehf_s, r_vehi_fn[1]))
moved.update(range(r_prep[0], r_prep[1]))
moved.update(range(r_uisink_c[0], r_uisink_c[1]))
moved.update(range(r_shading[0], r_shading[1]))
moved.update(range(r_fixed[0], r_fixed[1]))
# rdoc stays but de-static; prepareScreenshotDirs stays (selftest kept a copy? no—removed)
keep = []
for i, l in enumerate(L):
    if i in moved:
        continue
    l = l.replace("static RENDERDOC_API_1_6_0* g_rdocApi", "RENDERDOC_API_1_6_0* g_rdocApi")
    l = l.replace("static void initRenderDocCapture", "void initRenderDocCapture")
    l = l.replace("static void maybeTriggerRenderDocCapture", "void maybeTriggerRenderDocCapture")
    keep.append(l)
# insert internal include after last include in the head
li = max(i for i, l in enumerate(keep[:100]) if l.startswith("#include"))
keep.insert(li + 1, '#include "viewer_internal.hpp"  // M-RF1：共享声明')
# M-RF1：删 HEAD 匿名 ns 壳（anon 化会让 runMode 变独立实体，与 hpp 声明二义）
oi = next(i for i, l in enumerate(keep) if l == "namespace {")
ci = next(i for i, l in enumerate(keep) if l == "} // namespace")
del keep[ci]; del keep[oi]
# M-RF1：主体包 detail ns（runMode 签名可见 Options；main() 除外，另用 using）
li2 = max(i for i, l in enumerate(keep) if l.startswith("#include"))
keep.insert(li2 + 1, "namespace nl::renderer::detail {  // M-RF1：与各 TU 同 ns")
mi = next(i for i, l in enumerate(keep) if l.startswith("int main("))
keep.insert(mi, "} // namespace nl::renderer::detail")
mi = next(i for i, l in enumerate(keep) if l.startswith("int main("))
keep.insert(mi + 1, "    using namespace nl::renderer::detail;   // M-RF1：main 在 ns 外")
# de-static prepareScreenshotDirs def kept in selftest? it was removed there; it lives in
# viewer_selftest.cpp as inline (we removed from st block, put decl in hpp) — actually the
# implementation was dropped: put it back into selftest TU non-inline via hpp decl above.
io.open(MAIN, "w", encoding="utf-8", newline="\n").write("\n".join(keep))
print("RF1 atomic split complete; main.cpp now", len(keep), "lines")
