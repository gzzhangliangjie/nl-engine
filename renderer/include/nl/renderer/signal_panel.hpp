#pragma once

// P8 M-T5（Q-T18=D，TRAFFIC-PLAN §14）：信号相位监视面板（--signal-hud 时
// viewer 挂入；null = 完全不画，既有基线一像素不动——NavPanel M-N2 同款
// additive 独立窗口先例）。ImGui 符号只在 renderer/src/signal_panel.cpp。
//
// 数据纪律：viewer 每帧把 TrafficControl::nodePhase 快照拷进 State（纯显示、
// 单向；面板零控件零写回）。行数上限 kMaxRows=64（size 6 城市 49 受控节点
// 内收；更大城市显示前 64 行 + 汇总行）。字符串 ASCII（HUD 纪律 §2.19）。

#include <cstdint>

namespace nl::renderer {

class SignalPanel {
public:
    static constexpr int kMaxRows = 64;

    struct Row {
        std::int32_t nodeId = -1;
        std::int32_t inEdges = 0;
        std::int32_t state[2] = {2, 2};   // 0=GREEN 1=YELLOW 2=RED（SignalState 序）
        float remain[2] = {0.f, 0.f};     // 距本相结束秒数
        float greenS = 0.f;               // 名义绿时（差异度显示）
    };

    struct State {
        bool active = false;          // traffic-city 已挂接且面板开
        std::int64_t frame = 0;       // TrafficControl 相位时钟帧
        int rowCount = 0;             // 实际填充行数（<= kMaxRows）
        int totalNodes = 0;           // 受控节点总数
        Row rows[kMaxRows] = {};
    };

    void drawWindow(State& st);       // ImGui 封在 renderer/src/signal_panel.cpp
};

} // namespace nl::renderer
