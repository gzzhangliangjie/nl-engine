// nl/renderer/signal_panel.cpp — P8 M-T5：信号相位监视面板（--signal-hud）。
// ImGui 符号只在 renderer/ 内（M-N2 NavPanel 同款纪律）；纯显示单向 POD。

#include "nl/renderer/signal_panel.hpp"

#include "imgui.h"

namespace nl::renderer {

namespace {
const char* stateName(int s) {
    switch (s) {
    case 0: return "GRN";
    case 1: return "YEL";
    default: return "RED";
    }
}
} // namespace

void SignalPanel::drawWindow(State& st) {
    if (!st.active) return;
    ImGui::SetNextWindowPos(ImVec2(600.f, 60.f), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSize(ImVec2(360.f, 420.f), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin("signal monitor")) {
        ImGui::End();
        return;
    }
    ImGui::Text("controlled nodes: %d  frame: %lld", st.totalNodes,
                static_cast<long long>(st.frame));
    if (st.totalNodes > st.rowCount)
        ImGui::Text("(showing first %d of %d)", st.rowCount, st.totalNodes);
    // HUD 纪律：面板高 <= 560 —— 行区用固定 480 高滚动子区。
    if (ImGui::BeginChild("rows", ImVec2(0.f, 480.f), ImGuiChildFlags_Borders)) {
        for (int i = 0; i < st.rowCount; ++i) {
            const Row& r = st.rows[i];
            ImGui::Text("node %3d  e%d  g0 %s %5.1fs  g1 %s %5.1fs",
                        r.nodeId, r.inEdges,
                        stateName(r.state[0]), r.remain[0],
                        stateName(r.state[1]), r.remain[1]);
        }
    }
    ImGui::EndChild();
    ImGui::End();
}

} // namespace nl::renderer
