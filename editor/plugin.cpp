// plugin.cpp — 编辑器插件加载器（进程内注册 + 内建样例 + M-E5 plugins/ DLL 动态扫描）
#include "plugin.hpp"
#include <imgui.h>
#include <windows.h>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>

namespace nl::editor::ui {

// 复用编辑器宿主侧的类型别名（位于兄弟命名空间 nl::editor::host）
using nl::editor::host::RpcHost;
using nl::editor::host::RpcValue;
using nl::editor::host::RpcError;
using nl::editor::host::RpcResult;

// M-E6：插件在 ImGui 渲染线程上直接发 RPC。Rpchost 默认 5s 阻塞超时意味着
// 「引擎连上但不回包」时整个编辑器主循环会卡 5s（多视口下每帧都要刷多个插件，
// 卡顿被放大成视口假死）。插件侧统一收敛到 500ms 快速失败——本机 loopback
// 往返远小于此，且掉线时 UI 仍能保持帧率。
static RpcResult callQuick(RpcHost* host, std::string_view method, const RpcValue& p) {
    return host->call(method, p, 500);
}

// M-E3：相机工具插件——「编辑器 UI → RPC call → 引擎相机状态变化 → 嵌入画面动」
// 的最小可见闭环。操作后回读 camera.getState 对齐 UI（引擎侧 clamp，回读为准）。
class CameraPlugin : public Plugin {
public:
    const char* name() const override { return "Camera"; }
    void draw(RpcHost* host) override {
        if (!host) { ImGui::TextDisabled("(no rpc host)"); return; }

        // ---- 状态区（camera.getState 回读）----
        if (ImGui::Button("Refresh")) refresh(host);
        ImGui::SameLine();
        if (have_) {
            ImGui::Text("fov %.1f  dist %.2f  yaw %.1f  pitch %.1f", fov_, dist_, yaw_, pitch_);
        } else {
            ImGui::TextDisabled("state: not fetched (engine offline or call failed)");
        }

        // ---- 控制区 ----
        float fv = fov_;
        if (ImGui::SliderFloat("FOV", &fv, 20.0f, 120.0f, "%.1f deg")) {
            if (callField(host, "camera.setFov", "fov", fv, fov_)) refresh(host);
        }
        float dv = dist_;
        if (ImGui::SliderFloat("Distance", &dv, 0.45f, 20.0f, "%.2f")) {
            if (callField(host, "camera.setDistance", "dist", dv, dist_)) refresh(host);
        }
        if (ImGui::Button("Orbit L")) { orbitDeg(host, -15.0f, 0.0f); }
        ImGui::SameLine();
        if (ImGui::Button("Orbit R")) { orbitDeg(host, 15.0f, 0.0f); }
        ImGui::SameLine();
        if (ImGui::Button("Orbit Up")) { orbitDeg(host, 0.0f, -10.0f); }
        ImGui::SameLine();
        if (ImGui::Button("Orbit Dn")) { orbitDeg(host, 0.0f, 10.0f); }
        if (ImGui::Button("Reset")) {
            auto r = callQuick(host, "camera.reset", RpcValue());
            logErr(r, "camera.reset");
            refresh(host);
        }
        ImGui::Separator();
        ImGui::TextDisabled("orbit: L/R +-15deg yaw, Up/Dn -+10deg pitch (deg->px 换算在编辑器侧)");
    }

private:
    // params 统一命名 Map（RPC-SPEC）；single-field 快捷封装
    static bool callField(RpcHost* host, const char* method, const char* key,
                          double val, float& outActual) {
        msgpack::Map m; m[key] = val;
        auto r = callQuick(host, method, RpcValue(std::move(m)));
        if (std::holds_alternative<RpcValue>(r)) {
            const auto& v = std::get<RpcValue>(r);
            if (v.isDouble()) { outActual = (float)v.asDouble(); return true; }
            if (v.isInt())    { outActual = (float)v.asInt(); return true; }
            return true; // ack 类型不符也当成功（refresh 会校正）
        }
        const auto& e = std::get<RpcError>(r);
        ImGui::Text("error %d: %s", e.code, e.message.c_str());
        return false;
    }

    // 引擎 camera.orbit 收像素增量（kOrbitGain=0.007 rad/px）；插件按度数语义，
    // deg -> px 换算在编辑器侧：px = deg / (0.007 rad/px * 57.2958 deg/rad) ≈ deg * 2.4913
    void orbitDeg(RpcHost* host, double degX, double degY) {
        constexpr double kPxPerDeg = 1.0 / (0.007 * 57.2958);   // ≈ 2.4913
        msgpack::Map m;
        m["dx"] = degX * kPxPerDeg;
        m["dy"] = degY * kPxPerDeg;
        auto r = callQuick(host, "camera.orbit", RpcValue(std::move(m)));
        logErr(r, "camera.orbit");
        refresh(host);
    }

    void refresh(RpcHost* host) {
        auto r = callQuick(host, "camera.getState", RpcValue());
        if (!std::holds_alternative<RpcValue>(r)) {
            logErr(r, "camera.getState"); have_ = false; return;
        }
        const auto& v = std::get<RpcValue>(r);
        if (!v.isMap()) { have_ = false; return; }
        auto get = [&](const char* k, double def) {
            auto it = v.asMap().find(k);
            return (it != v.asMap().end() && it->second.isDouble()) ? it->second.asDouble() : def;
        };
        fov_   = (float)get("fov", 60.0);
        dist_  = (float)get("dist", 4.2);
        yaw_   = (float)get("yaw", 0.0);
        pitch_ = (float)get("pitch", 35.0);
        have_  = true;
    }

    static void logErr(const RpcResult& r, const char* what) {
        if (!std::holds_alternative<RpcError>(r)) return;
        const auto& e = std::get<RpcError>(r);
        ImGui::Text("[%s] error %d: %s", what, e.code, e.message.c_str());
    }

    bool   have_ = false;
    float  fov_ = 60.0f, dist_ = 4.2f, yaw_ = 0.0f, pitch_ = 35.0f;
};

// M-E4d：场景树插件（M-E8 升级：层级树 + sceneChanged 自动刷新）。
// scene.getTree 拉 World 全集节点（id/name/parent/idx/kind/mesh/tint...），
// 编辑器侧按 parent==0 归根递归渲染；引擎 notify editor.sceneChanged →
// g_sceneTreeDirty 置位 → 200ms 防抖后自动重拉（替换手动 Refresh）。
// 点击 model 节点调 scene.focus 让引擎 orbit 相机对准该对象。model 模式
// 引擎返回 mode="model" 空节点表，插件显示占位说明。
class SceneOutlinerPlugin : public Plugin {
public:
    const char* name() const override { return "Scene Outliner"; }
    void draw(RpcHost* host) override {
        if (!host) { ImGui::TextDisabled("(no rpc host)"); return; }
        // M-E8：引擎 sceneChanged 推送 → dirty 消费（200ms 防抖防连变刷爆 UI）。
        // 只有 dirty 才自动刷；autoOn_ 关 = 全手动（Refresh 按钮）。
        const bool dirty = g_sceneTreeDirty.exchange(false);
        const double now = ImGui::GetTime();
        if (dirty)
            printf("[outliner] dirty at t=%.1f haveTree=%d auto=%d\n", now,
                   (int)haveTree_, (int)autoOn_), fflush(stdout);
        if (haveTree_ && dirty && autoOn_ && now - lastRefresh_ > 0.2) refresh(host);
        else if (dirty) g_sceneTreeDirty.store(true);   // 防抖期吞掉的通知还回去
        if (!haveTree_ && host->isConnected()) refresh(host);
        if (ImGui::Button("Refresh")) refresh(host);
        ImGui::SameLine();
        ImGui::Checkbox("auto", &autoOn_);   // M-E8：推送自动刷新开关（缺省开）
        ImGui::SameLine();
        if (!haveTree_) {
            ImGui::TextDisabled("state: not fetched");
            return;
        }
        ImGui::Text("mode: %s  entities: %d", mode_.c_str(), (int)nodes_.size());
        if (mode_ == "model") {
            ImGui::TextDisabled("(model mode: 单模型无实例树；--preview/--scene 可看层级)");
            return;
        }
        if (nodes_.empty()) return;
        // M-E8 层级树：parent==0 归根递归；节点徽标 [model]/[light]/[empty]；
        // 点击 model 节点 = scene.focus（orbit 相机对准该对象）。
        visibleRects_.clear();   // M-E13：框选用可见节点 rect（每帧重建）
        const ImVec2 treeMin = ImGui::GetCursorScreenPos();
        ImGui::BeginChild("outliner_tree", ImVec2(0, 200), ImGuiChildFlags_Borders);
        for (int ri : roots_) drawNode(host, ri);
        const ImVec2 treeMax = ImGui::GetCursorScreenPos();
        ImGui::EndChild();
        drawBoxSelect(treeMin, treeMax);   // M-E13：树区拖拽框选
        if (!focused_.empty()) ImGui::Text("focused: %s", focused_.c_str());

        // ---- M-E13：selftest 钩子（确定性路径；--selftest-outliner）----
        // 三阶段状态机：t>5s add 两个测试实体（真实 addEntity RPC）→ 树刷新后
        // 注入双节点多选态（Selected 高亮/selected 计数/批量按钮 = 真实 ImGui
        // 帧渲染）→ t>9s 批量删除测试实体（真实 RPC 链，undo 栈逐条 push）。
        // 不删 preview-* 基线实体（删空场景 rebuild 会拖死 viewer——2026-11-14
        // 实证 crash-isolation）。触发自动化、状态与渲染全真。
        if (g_outlinerSelftest.load() == 1 && mode_ == "scene" && haveTree_ &&
            !nodes_.empty()) {
            if (selftestStep_ == 0 && ImGui::GetTime() > 5.0) {
                printf("[selftest] step0 add entities t=%.1f\n", ImGui::GetTime());
                fflush(stdout);
                msgpack::Map pa, pb;
                pa["name"] = std::string("selftest-a");
                pa["kind"] = std::string("empty");
                pb["name"] = std::string("selftest-b");
                pb["kind"] = std::string("empty");
                rpcCall(host, "scene.addEntity", std::move(pa), "selftest add a");
                rpcCall(host, "scene.addEntity", std::move(pb), "selftest add b");
                selftestStep_ = 1;
            } else if (selftestStep_ == 1) {
                const Node* na = findNodeByName("selftest-a");
                const Node* nb = findNodeByName("selftest-b");
                if (na && nb) {   // 树已刷新（notify 自动拉取）
                    printf("[selftest] step2 multi-select injected t=%.1f\n",
                           ImGui::GetTime());
                    fflush(stdout);
                    selSet_.clear();
                    selSet_.insert(na->id);
                    selSet_.insert(nb->id);
                    g_sceneSelEntity.store(na->id);
                    boxSelMsg_ = "box-selected " + std::to_string(selSet_.size());
                    selftestStep_ = 2;
                }
            } else if (selftestStep_ == 2 && ImGui::GetTime() > 15.0) {
                for (long long id : selSet_) {
                    msgpack::Map p;
                    p["id"] = id;
                    rpcCall(host, "scene.removeEntity", std::move(p), "selftest removed");
                }
                selSet_.clear();
                selftestStep_ = 3;
            } else if (selftestStep_ == 3 && ImGui::GetTime() > 20.0) {
                // M-E12 联动证据：批量删除后 Undo 逐条撤（05-undo.png：先撤
                // selftest-b）→ t>25 撤第二条（selftest-a，树回 4 节点）
                rpcCall(host, "scene.undo", msgpack::Map(), "selftest undo ok");
                selftestStep_ = 4;
            } else if (selftestStep_ == 4 && ImGui::GetTime() > 25.0) {
                rpcCall(host, "scene.undo", msgpack::Map(), "selftest undo 2 ok");
                selftestStep_ = 5;
            }
        }

        // ---- M-E9：树编辑操作（选中节点；Properties 泛化面板消费同源 id）----
        drawEditUi(host);

        ImGui::Separator();
        ImGui::TextDisabled("click node -> select/focus; edits call scene.* RPCs; tree auto-refreshes on engine notify");
    }

private:
    struct Node {
        long long id = 0, parent = 0, idx = -1;
        std::string name, kind = "empty", mesh;
        float rough = 1.f, metal = 0.f;
        long long lightType = 0;
        double intensity = 0;
        std::vector<int> children;   // nodes_ 下标
    };

    // M-E8：树节点递归渲染（TreeNodeEx 以 entity id 做 ID seed，重挂父不改展开态
    // 的键；叶子加 Leaf 旗标；选中行高亮 = 最近 focus 的实例行）。
    // M-E13：可见行 rect 收集（框选相交用）；Ctrl+点击 toggle 多选、Shift+点击
    // 范围选（nodes_ 序）、普通点击单选；g_sceneSelEntity 恒 = 最后点击（Properties
    // 泛化面板保持单选消费）。
    void drawNode(RpcHost* host, int ni) {
        const Node& n = nodes_[ni];
        ImGuiTreeNodeFlags flags = ImGuiTreeNodeFlags_OpenOnArrow |
                                   ImGuiTreeNodeFlags_SpanAvailWidth |
                                   ImGuiTreeNodeFlags_OpenOnDoubleClick;
        if (n.children.empty()) flags |= ImGuiTreeNodeFlags_Leaf;
        if ((n.idx >= 0 && n.idx == focusedIdx_) || selSet_.count(n.id))
            flags |= ImGuiTreeNodeFlags_Selected;
        const bool open = ImGui::TreeNodeEx(reinterpret_cast<void*>(static_cast<intptr_t>(n.id)),
                                            flags, "%s", n.name.c_str());
        const bool clicked = ImGui::IsItemClicked(0);
        visibleRects_.push_back({n.id, ImGui::GetItemRectMin(), ImGui::GetItemRectMax()});
        ImGui::SameLine();
        if (n.kind == "model") {
            ImGui::TextDisabled("[model] %s r%.2f m%.2f", n.mesh.c_str(), n.rough, n.metal);
        } else if (n.kind == "light") {
            ImGui::TextDisabled("[light%s] I=%.2f", n.lightType == 1 ? " point" : "", n.intensity);
        } else {
            ImGui::TextDisabled("[empty]");
        }
        if (clicked) {
            ImGuiIO& io = ImGui::GetIO();
            if (io.KeyCtrl) {
                // Ctrl+点击：toggle 多选（不驱动 focus，避免 orbit 相机乱跳）
                if (selSet_.count(n.id)) selSet_.erase(n.id);
                else selSet_.insert(n.id);
                lastClickId_ = n.id;
            } else if (io.KeyShift && lastClickId_ > 0) {
                // Shift+点击：nodes_ 序范围选（锚点 = 上次点击）
                const int a = indexById(lastClickId_);
                if (a >= 0) {
                    for (int k = std::min(a, ni); k <= std::max(a, ni); ++k)
                        selSet_.insert(nodes_[k].id);
                }
            } else {
                selSet_.clear();
                selSet_.insert(n.id);
                lastClickId_ = n.id;
                if (n.idx >= 0) focus(host, (int)n.idx);
            }
            g_sceneSelEntity.store(static_cast<long long>(n.id));
        }
        if (open) {
            for (int ci : n.children) drawNode(host, ci);
            ImGui::TreePop();
        }
    }

    int indexById(long long id) const {
        for (int i = 0; i < (int)nodes_.size(); ++i)
            if (nodes_[i].id == id) return i;
        return -1;
    }

    // M-E13：树区拖拽框选（child 外统一处理；位移 <4px 视为点击不触发；
    // 可见行 rect 相交即选——UE 同口径）。
    void drawBoxSelect(const ImVec2& treeMin, const ImVec2& treeMax) {
        ImGuiIO& io = ImGui::GetIO();
        const bool pressed = io.MouseDown[0];
        if (pressed && !boxActive_) {
            const ImVec2 mp = io.MouseClickedPos[0];
            if (mp.x >= treeMin.x && mp.x <= treeMax.x &&
                mp.y >= treeMin.y && mp.y <= treeMax.y) {
                boxActive_ = true;
                boxA_ = mp;
            }
        }
        if (boxActive_ && pressed) {
            boxB_ = io.MousePos;
            const float dx = boxB_.x - boxA_.x, dy = boxB_.y - boxA_.y;
            if (dx * dx + dy * dy > 16.0f) {
                auto* dl = ImGui::GetForegroundDrawList();
                dl->AddRectFilled(boxA_, boxB_, IM_COL32(90, 170, 255, 40));
                dl->AddRect(boxA_, boxB_, IM_COL32(90, 170, 255, 220), 0.0f, 0, 1.5f);
            }
        }
        if (boxActive_ && !pressed) {
            boxActive_ = false;
            const ImVec2 b = io.MousePos;
            const float dx = b.x - boxA_.x, dy = b.y - boxA_.y;
            if (dx * dx + dy * dy > 16.0f) {
                const float x0 = std::min(boxA_.x, b.x), x1 = std::max(boxA_.x, b.x);
                const float y0 = std::min(boxA_.y, b.y), y1 = std::max(boxA_.y, b.y);
                int hits = 0;
                for (const auto& r : visibleRects_) {
                    if (r.mx.x < x0 || r.mn.x > x1 || r.mx.y < y0 || r.mn.y > y1) continue;
                    selSet_.insert(r.id);
                    ++hits;
                }
                if (hits) {
                    boxSelMsg_ = "box-selected " + std::to_string(hits);
                    if (!selSet_.empty()) g_sceneSelEntity.store(*selSet_.rbegin());
                }
            }
        }
    }

    void refresh(RpcHost* host) {
        auto r = callQuick(host, "scene.getTree", RpcValue());
        if (!std::holds_alternative<RpcValue>(r)) { logErr(r, "scene.getTree"); haveTree_ = false; return; }
        const auto& v = std::get<RpcValue>(r);
        if (!v.isMap()) { haveTree_ = false; return; }
        const auto& m = v.asMap();
        auto itMode = m.find("mode");
        mode_ = (itMode != m.end() && itMode->second.isStr()) ? itMode->second.asStr() : "?";
        nodes_.clear();
        roots_.clear();
        auto itNodes = m.find("nodes");
        if (itNodes != m.end() && itNodes->second.isArray()) {
            for (const auto& o : itNodes->second.asArray()) {
                if (!o.isMap()) continue;
                const auto& om = o.asMap();
                Node nd;
                auto getI = [&](const char* k) -> long long {
                    auto it = om.find(k);
                    if (it == om.end()) return 0;
                    if (it->second.isInt()) return it->second.asInt();
                    if (it->second.isDouble()) return (long long)it->second.asDouble();
                    return 0;
                };
                auto getF = [&](const char* k) -> double {
                    auto it = om.find(k);
                    if (it == om.end()) return 0.0;
                    if (it->second.isDouble()) return it->second.asDouble();
                    if (it->second.isInt()) return (double)it->second.asInt();
                    return 0.0;
                };
                nd.id = getI("id"); nd.parent = getI("parent"); nd.idx = getI("idx");
                nd.lightType = getI("lightType");
                nd.intensity = getF("intensity");
                nd.rough = (float)getF("rough"); nd.metal = (float)getF("metal");
                auto itName = om.find("name");
                if (itName != om.end() && itName->second.isStr()) nd.name = itName->second.asStr();
                auto itKind = om.find("kind");
                if (itKind != om.end() && itKind->second.isStr()) nd.kind = itKind->second.asStr();
                auto itMesh = om.find("mesh");
                if (itMesh != om.end() && itMesh->second.isStr()) nd.mesh = itMesh->second.asStr();
                nodes_.push_back(std::move(nd));
            }
        }
        // 归根挂子：id -> 下标；父不在表内（悬空）按根处理。
        std::unordered_map<long long, int> byId;
        byId.reserve(nodes_.size());
        for (int i = 0; i < (int)nodes_.size(); ++i) byId[nodes_[i].id] = i;
        for (int i = 0; i < (int)nodes_.size(); ++i) {
            auto it = byId.find(nodes_[i].parent);
            if (nodes_[i].parent == 0 || it == byId.end() || it->second == i)
                roots_.push_back(i);
            else
                nodes_[it->second].children.push_back(i);
        }
        haveTree_ = true;
        lastRefresh_ = ImGui::GetTime();
        printf("[outliner] refreshed nodes=%d t=%.1f\n", (int)nodes_.size(), lastRefresh_);
        fflush(stdout);
        // M-E9/M-E10：首次拉取自动选中首个根节点（ Properties 泛化面板随选随显；
        // 免点击路径——离断桌面会话的合成点击不可靠，GUI 目击证据需确定性选中）。
        if (mode_ == "scene" && !roots_.empty() && g_sceneSelEntity.load() < 0)
            g_sceneSelEntity.store(nodes_[roots_.front()].id);
    }

    void focus(RpcHost* host, int i) {
        msgpack::Map p; p["i"] = (std::int64_t)i;
        auto r = callQuick(host, "scene.focus", RpcValue(std::move(p)));
        if (std::holds_alternative<RpcValue>(r)) {
            const auto& v = std::get<RpcValue>(r);
            if (v.isMap()) {
                auto g = [&](const char* k) {
                    auto it = v.asMap().find(k);
                    return (it != v.asMap().end() && it->second.isDouble()) ? it->second.asDouble() : 0.0;
                };
                char buf[96];
                snprintf(buf, sizeof buf, "#%d (yaw %.1f pitch %.1f dist %.2f)", i, g("yaw"), g("pitch"), g("dist"));
                focused_ = buf;
                focusedIdx_ = i;
                return;
            }
        }
        const auto& e = std::get<RpcError>(r);
        focusedIdx_ = -1;
        ImGui::Text("[scene.focus] error %d: %s", e.code, e.message.c_str());
    }

    // ---- M-E9：树编辑 UI（rename/reparent/delete/add child，全部经 scene.* RPC）----
    // 选中态 = g_sceneSelEntity（引擎 EntityID）；操作结果进 statusMsg_ 单行。
    const Node* findNodeById(long long id) const {
        for (const auto& n : nodes_) if (n.id == id) return &n;
        return nullptr;
    }
    const Node* findNodeByName(const std::string& nm) const {
        for (const auto& n : nodes_) if (n.name == nm) return &n;
        return nullptr;
    }
    void rpcCall(RpcHost* host, const char* method, msgpack::Map p, const char* okMsg) {
        auto r = callQuick(host, method, RpcValue(std::move(p)));
        if (std::holds_alternative<RpcError>(r)) {
            const auto& e = std::get<RpcError>(r);
            statusMsg_ = std::string("[") + method + "] error " + std::to_string(e.code) + ": " + e.message;
        } else {
            statusMsg_ = okMsg;
        }
    }
    void drawEditUi(RpcHost* host) {
        ImGui::Separator();
        // M-E12：undo-redo（按钮 + Ctrl+Z/Y；引擎侧 sceneChanged notify 驱动树自动刷新）
        const bool doUndo = ImGui::Button("Undo") ||
                            ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_Z);
        ImGui::SameLine();
        const bool doRedo = ImGui::Button("Redo") ||
                            ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_Y);
        if (doUndo) rpcCall(host, "scene.undo", msgpack::Map(), "undo ok");
        if (doRedo) rpcCall(host, "scene.redo", msgpack::Map(), "redo ok");
        // M-E13：多选批量操作（Delete selected / Reparent selected；undo 栈逐条可撤）
        if (!selSet_.empty()) {
            ImGui::Text("selected: %d", (int)selSet_.size());
            if (ImGui::Button("Delete selected")) {
                for (long long id : selSet_) {
                    msgpack::Map p;
                    p["id"] = id;
                    rpcCall(host, "scene.removeEntity", std::move(p), "removed batch");
                }
                selSet_.clear();
                g_sceneSelEntity.store(-1);
            }
            ImGui::SameLine();
            if (ImGui::Button("Reparent selected")) {
                const long long dst = parentSel_ >= 0 ? nodes_[parentSel_].id : 0;
                for (long long id : selSet_) {
                    if (id == dst) continue;
                    msgpack::Map p;
                    p["id"] = id;
                    p["parent"] = dst;
                    rpcCall(host, "scene.reparent", std::move(p), "reparented batch");
                }
            }
        }
        const long long selId = g_sceneSelEntity.load();
        const Node* sel = (selId > 0) ? findNodeById(selId) : nullptr;
        if (ImGui::CollapsingHeader("edit selected", ImGuiTreeNodeFlags_DefaultOpen)) {
            if (!sel) {
                ImGui::TextDisabled("(click a node above to select)");
            } else {
                ImGui::Text("selected: %s (#%lld, %s)", sel->name.c_str(), sel->id, sel->kind.c_str());
                // rename
                ImGui::SetNextItemWidth(140);
                bool renApply = ImGui::InputText("##rename", renameBuf_, sizeof(renameBuf_),
                                                 ImGuiInputTextFlags_EnterReturnsTrue);
                ImGui::SameLine();
                renApply = ImGui::Button("Rename") || renApply;
                if (renApply && renameBuf_[0]) {
                    msgpack::Map p;
                    p["id"] = selId;
                    p["name"] = std::string(renameBuf_);
                    rpcCall(host, "scene.rename", std::move(p), "renamed");
                }
                // reparent（父选择 = (none) + 全节点，除自身）
                ImGui::SetNextItemWidth(160);
                const char* cur = parentSel_ < 0 ? "(none)" : parentLabel_.c_str();
                if (ImGui::BeginCombo("##parent", cur)) {
                    if (ImGui::Selectable("(none)", parentSel_ < 0)) { parentSel_ = -1; parentLabel_ = "(none)"; }
                    for (int i = 0; i < (int)nodes_.size(); ++i) {
                        if (nodes_[i].id == selId) continue;
                        if (ImGui::Selectable(nodes_[i].name.c_str(), parentSel_ == i)) {
                            parentSel_ = i;
                            parentLabel_ = nodes_[i].name;
                        }
                    }
                    ImGui::EndCombo();
                }
                ImGui::SameLine();
                if (ImGui::Button("Reparent")) {
                    msgpack::Map p;
                    p["id"] = selId;
                    p["parent"] = parentSel_ >= 0 ? nodes_[parentSel_].id : (std::int64_t)0;
                    rpcCall(host, "scene.reparent", std::move(p), "reparented");
                }
                if (ImGui::Button("Delete")) {
                    msgpack::Map p;
                    p["id"] = selId;
                    rpcCall(host, "scene.removeEntity", std::move(p), "removed");
                    g_sceneSelEntity.store(-1);
                    renameBuf_[0] = 0;
                }
            }
            // add child（空/灯/模型；model 需 mesh 名，引擎侧白名单把关）
            ImGui::SeparatorText("add entity");
            ImGui::SetNextItemWidth(140);
            ImGui::InputText("##addname", addNameBuf_, sizeof(addNameBuf_));
            ImGui::SetNextItemWidth(90);
            ImGui::Combo("##addkind", &addKind_, "empty\0light\0model\0");
            if (addKind_ == 2) {
                ImGui::SetNextItemWidth(140);
                ImGui::InputText("##addmesh", addMeshBuf_, sizeof(addMeshBuf_));
            }
            if (addKind_ == 1) {
                ImGui::SetNextItemWidth(90);
                ImGui::Combo("##addltype", &addLightType_, "directional\0point\0");
            }
            ImGui::SameLine(0, 12.0f);
            if (ImGui::Button("Add")) {
                msgpack::Map p;
                if (addNameBuf_[0]) p["name"] = std::string(addNameBuf_);
                if (sel) p["parent"] = selId;
                p["kind"] = addKind_ == 1 ? std::string("light")
                          : addKind_ == 2 ? std::string("model") : std::string("empty");
                if (addKind_ == 2 && addMeshBuf_[0]) p["mesh"] = std::string(addMeshBuf_);
                if (addKind_ == 1) p["lightType"] = (std::int64_t)addLightType_;
                rpcCall(host, "scene.addEntity", std::move(p), "added");
            }
        }
        if (!boxSelMsg_.empty()) ImGui::TextDisabled("%s", boxSelMsg_.c_str());
        if (!statusMsg_.empty()) ImGui::TextDisabled("%s", statusMsg_.c_str());
    }

    static void logErr(const RpcResult& r, const char* what) {
        if (!std::holds_alternative<RpcError>(r)) return;
        const auto& e = std::get<RpcError>(r);
        ImGui::Text("[%s] error %d: %s", what, e.code, e.message.c_str());
    }

    std::vector<Node> nodes_;
    std::vector<int> roots_;
    bool haveTree_ = false;
    bool autoOn_ = true;            // M-E8：推送自动刷新缺省开
    double lastRefresh_ = 0.0;
    std::string mode_ = "?";
    std::string focused_;
    int focusedIdx_ = -1;
    // M-E13：多选/框选状态（selSet_ = 选中集；visibleRects_ = 本帧可见行 rect）
    std::set<long long> selSet_;
    struct NodeRect { long long id; ImVec2 mn, mx; };
    std::vector<NodeRect> visibleRects_;
    long long lastClickId_ = 0;
    bool boxActive_ = false;
    ImVec2 boxA_{}, boxB_{};
    std::string boxSelMsg_;
    // M-E13：selftest 步进状态（--selftest-outliner；0=待 add 1=待多选 2=待删 3=完成）
    int selftestStep_ = 0;
    // M-E9：树编辑 UI 状态
    char renameBuf_[64] = "";
    int  parentSel_ = -1;           // nodes_ 下标；-1 = (none)
    std::string parentLabel_ = "(none)";
    char addNameBuf_[64] = "";
    char addMeshBuf_[64] = "";
    int  addKind_ = 0;              // 0=empty 1=light 2=model
    int  addLightType_ = 0;
    std::string statusMsg_;
};

// M-E5：材质检查插件——scene.getMaterials 读实例材质字段（scene 模式）或
// .nmesh NSUB 子网格/材质表（model 模式）；scene.setMaterial 改 tint/rough/metal
// （viewer 每帧原地刷新，改动下一帧可见）。
class MaterialInspectorPlugin : public Plugin {
public:
    const char* name() const override { return "Material Inspector"; }

private:
    struct Row  { std::string mesh; float tint[3] = {1, 1, 1}; float rough = 1, metal = 0; };
    struct Sub  { long long matId = 0, clusterFirst = 0, clusterCount = 0; };

    void draw(RpcHost* host) override {
        if (!host) { ImGui::TextDisabled("(no rpc host)"); return; }
        // 连接后首帧自动拉取（掉线重连后 have_ 清空也会自动再拉）
        if (!have_ && host->isConnected()) refresh(host);
        if (ImGui::Button("Refresh")) refresh(host);
        ImGui::SameLine();
        if (!have_) { ImGui::TextDisabled("state: not fetched"); return; }

        if (mode_ == "scene") {
            drawScene(host);
        } else {
            drawModel();
        }
    }

    // ---- scene 模式：实例材质表 + 选中行编辑 ----
    void drawScene(RpcHost* host) {
        ImGui::Text("mode: scene  objects: %d", (int)rows_.size());
        if (rows_.empty()) return;
        ImGui::BeginChild("mat_rows", ImVec2(0, 150), ImGuiChildFlags_Borders);
        ImGui::Columns(5, nullptr, false);
        ImGui::SetColumnWidth(0, 24.0f);
        ImGui::SetColumnWidth(1, 100.0f);
        ImGui::SetColumnWidth(2, 64.0f);
        ImGui::SetColumnWidth(3, 64.0f);
        for (int i = 0; i < (int)rows_.size(); ++i) {
            const auto& r = rows_[i];
            char label[16]; snprintf(label, sizeof label, "%d", i);
            if (ImGui::Selectable(label, selected_ == i, ImGuiSelectableFlags_SpanAllColumns))
                selected_ = i;
            ImGui::NextColumn();
            ImGui::TextUnformatted(r.mesh.c_str()); ImGui::NextColumn();
            ImGui::Text("r%.2f", r.rough);           ImGui::NextColumn();
            ImGui::Text("m%.2f", r.metal);           ImGui::NextColumn();
            ImGui::ColorButton("tint", ImVec4(r.tint[0], r.tint[1], r.tint[2], 1.0f),
                               ImGuiColorEditFlags_NoTooltip, ImVec2(14, 14));
            ImGui::NextColumn();
        }
        ImGui::Columns(1);
        ImGui::EndChild();

        // ---- 选中实例的材质编辑（tint/rough/metal → scene.setMaterial）----
        if (selected_ < 0 || selected_ >= (int)rows_.size()) return;
        Row& r = rows_[selected_];
        ImGui::Separator();
        ImGui::Text("editing #%d (%s)", selected_, r.mesh.c_str());
        bool dirty = false;
        if (ImGui::ColorEdit3("tint", r.tint, ImGuiColorEditFlags_NoInputs))
            dirty = true;
        if (ImGui::SliderFloat("rough", &r.rough, 0.0f, 1.0f, "%.2f")) dirty = true;
        if (ImGui::SliderFloat("metal", &r.metal, 0.0f, 1.0f, "%.2f")) dirty = true;
        if (dirty) setMaterial(host, selected_, r);
        ImGui::TextDisabled("edits call scene.setMaterial; viewer refreshes next frame");
    }

    // ---- model 模式：.nmesh NSUB 子网格/材质表（材质 id = 子网格序号）----
    void drawModel() {
        ImGui::Text("mode: model  file: %s", modelFile_.c_str());
        if (nmErr_ >= 0) {
            if (nmErr_ == 0) ImGui::TextDisabled("(not a .nmesh asset — no NSUB info)");
            else             ImGui::TextDisabled("nmesh read failed: %s", nmErrText_.c_str());
            return;
        }
        ImGui::Text("mesh: %s  meshlets: %lld  submeshes: %lld",
                    nmName_.c_str(), (long long)nmMeshlets_, (long long)nmSubCount_);
        if (nmSubs_.empty()) {
            ImGui::TextDisabled("(single submesh — materialId = 0)");
            return;
        }
        ImGui::BeginChild("nsub_rows", ImVec2(0, 110), ImGuiChildFlags_Borders);
        ImGui::Columns(3, nullptr, false);
        ImGui::SetColumnWidth(0, 90.0f);
        ImGui::SetColumnWidth(1, 90.0f);
        for (const auto& s : nmSubs_) {
            ImGui::Text("material %lld", (long long)s.matId); ImGui::NextColumn();
            ImGui::Text("clusters %lld..", (long long)s.clusterFirst); ImGui::NextColumn();
            ImGui::Text("count %lld", (long long)s.clusterCount); ImGui::NextColumn();
        }
        ImGui::Columns(1);
        ImGui::EndChild();
        ImGui::TextDisabled("(model mode: 无实例材质字段，setMaterial 仅 scene 模式)");
    }

    void refresh(RpcHost* host) {
        auto r = callQuick(host, "scene.getMaterials", RpcValue());
        if (!std::holds_alternative<RpcValue>(r)) { logErr(r, "scene.getMaterials"); have_ = false; return; }
        const auto& v = std::get<RpcValue>(r);
        if (!v.isMap()) { have_ = false; return; }
        const auto& m = v.asMap();
        auto getStr = [&](const char* k) {
            auto it = m.find(k);
            return (it != m.end() && it->second.isStr()) ? it->second.asStr() : std::string();
        };
        mode_ = getStr("mode");
        rows_.clear();
        auto itObjs = m.find("objects");
        if (itObjs != m.end() && itObjs->second.isArray()) {
            for (const auto& o : itObjs->second.asArray()) {
                if (!o.isMap()) continue;
                const auto& om = o.asMap();
                Row row;
                auto itMesh = om.find("mesh");
                if (itMesh != om.end() && itMesh->second.isStr()) row.mesh = itMesh->second.asStr();
                auto itTint = om.find("tint");
                if (itTint != om.end() && itTint->second.isArray()) {
                    const auto& ta = itTint->second.asArray();
                    for (int c = 0; c < 3 && c < (int)ta.size(); ++c)
                        if (ta[c].isDouble()) row.tint[c] = (float)ta[c].asDouble();
                }
                auto getF = [&](const char* k) {
                    auto it = om.find(k);
                    return (it != om.end() && it->second.isDouble()) ? (float)it->second.asDouble() : 0.0f;
                };
                row.rough = getF("rough");
                row.metal = getF("metal");
                rows_.push_back(std::move(row));
            }
        }
        // model 模式：.nmesh 子网格/材质表
        modelFile_ = getStr("file");
        nmErr_ = -1; nmSubs_.clear(); nmName_.clear(); nmMeshlets_ = 0; nmSubCount_ = 0;
        auto itNm = m.find("nmesh");
        if (itNm != m.end() && itNm->second.isMap()) {
            const auto& nm = itNm->second.asMap();
            auto nmStr = [&](const char* k) {
                auto it = nm.find(k);
                return (it != nm.end() && it->second.isStr()) ? it->second.asStr() : std::string();
            };
            auto nmI = [&](const char* k) -> long long {
                auto it = nm.find(k);
                if (it != nm.end() && it->second.isInt()) return it->second.asInt();
                if (it != nm.end() && it->second.isDouble()) return (long long)it->second.asDouble();
                return 0;
            };
            auto itErr = nm.find("error");
            if (itErr != nm.end() && itErr->second.isStr()) {
                nmErr_ = 1; nmErrText_ = itErr->second.asStr();
            } else {
                nmName_ = nmStr("name");
                nmMeshlets_ = nmI("meshlets");
                nmSubCount_ = nmI("submeshCount");
                auto itSubs = nm.find("submeshes");
                if (itSubs != m.end() && itSubs->second.isArray()) {
                    for (const auto& s : itSubs->second.asArray()) {
                        if (!s.isMap()) continue;
                        const auto& sm = s.asMap();
                        Sub g;
                        auto gi = [&](const char* k) -> long long {
                            auto it = sm.find(k);
                            return (it != sm.end() && it->second.isInt()) ? it->second.asInt() : 0;
                        };
                        g.matId = gi("materialId");
                        g.clusterFirst = gi("clusterFirst");
                        g.clusterCount = gi("clusterCount");
                        nmSubs_.push_back(g);
                    }
                }
            }
        } else if (mode_ == "model") {
            nmErr_ = 0;   // 非 .nmesh 资产（如 normal 模式 .glb）
        }
        have_ = true;
    }

    // params 统一命名 Map；只发改动过的字段（引擎侧逐字段可选解析）。
    void setMaterial(RpcHost* host, int i, const Row& r) {
        msgpack::Map m;
        m["i"] = (std::int64_t)i;
        nl::editor::msgpack::Array tint;
        tint.push_back((double)r.tint[0]);
        tint.push_back((double)r.tint[1]);
        tint.push_back((double)r.tint[2]);
        m["tint"] = RpcValue(std::move(tint));
        m["rough"] = (double)r.rough;
        m["metal"] = (double)r.metal;
        auto rr = callQuick(host, "scene.setMaterial", RpcValue(std::move(m)));
        logErr(rr, "scene.setMaterial");
    }

    static void logErr(const RpcResult& r, const char* what) {
        if (!std::holds_alternative<RpcError>(r)) return;
        const auto& e = std::get<RpcError>(r);
        ImGui::Text("[%s] error %d: %s", what, e.code, e.message.c_str());
    }

    bool have_ = false;
    std::string mode_ = "?";
    std::vector<Row> rows_;
    int selected_ = -1;
    std::string modelFile_;
    int nmErr_ = -1;                       // -1=无数据 0=非 nmesh 1=读失败
    std::string nmErrText_;
    std::string nmName_;
    long long nmMeshlets_ = 0, nmSubCount_ = 0;
    std::vector<Sub> nmSubs_;
};

void PluginManager::registerPlugin(std::unique_ptr<Plugin> p) {
    plugins_.push_back(std::move(p));
}

// M-E7：模型预览插件——预设视角一键切换 + 光照参数面板（走 engine.cvar.* 反射
// 层，拍板「参数设置走 CVar + 描述表，不另做一套」；编辑器侧不再逐参数手写 RPC）。
class PreviewPlugin : public Plugin {
public:
    const char* name() const override { return "Preview"; }
    void draw(RpcHost* host) override {
        if (!host) { ImGui::TextDisabled("(no rpc host)"); return; }
        if (ImGui::Button("Refresh")) refresh(host);
        ImGui::SameLine();
        if (have_) {
            ImGui::Text("az %.1f  el %.1f  ambient %.2f", az_, el_, amb_);
        } else {
            ImGui::TextDisabled("light.* cvars: not fetched (engine offline?)");
        }

        // ---- 预设视角（多方位无死角；dist 由 Camera 面板滑条独立控）----
        ImGui::Separator();
        if (ImGui::Button("Front"))  preset(host, "front");
        ImGui::SameLine();
        if (ImGui::Button("Back"))   preset(host, "back");
        ImGui::SameLine();
        if (ImGui::Button("Left"))   preset(host, "left");
        ImGui::SameLine();
        if (ImGui::Button("Right"))  preset(host, "right");
        if (ImGui::Button("Top"))    preset(host, "top");
        ImGui::SameLine();
        if (ImGui::Button("Iso"))    preset(host, "iso");
        ImGui::SameLine();
        ImGui::TextDisabled("yaw0=+Z front; iso=45/35.264");

        // ---- 光照参数（light.* cvar 经 engine.cvar.set）----
        ImGui::Separator();
        if (have_) {
            float v = az_;
            if (ImGui::SliderFloat("Sun Azimuth", &v, 0.0f, 360.0f, "%.1f deg")) setLight(host, "light.sunAzimuth", v, az_);
            v = el_;
            if (ImGui::SliderFloat("Sun Elevation", &v, -89.0f, 89.0f, "%.1f deg")) setLight(host, "light.sunElevation", v, el_);
            v = amb_;
            if (ImGui::SliderFloat("Ambient", &v, 0.0f, 1.0f, "%.2f")) setLight(host, "light.ambient", v, amb_);
        } else {
            ImGui::TextDisabled("sliders enabled after Refresh");
        }
        ImGui::Separator();
        ImGui::TextDisabled("params go through engine.cvar.* (reflection layer, no per-param RPC)");
    }

private:
    void preset(RpcHost* host, const char* n) {
        msgpack::Map m; m["name"] = std::string(n);
        auto r = callQuick(host, "camera.preset", RpcValue(std::move(m)));
        if (std::holds_alternative<RpcError>(r)) logErr(r, "camera.preset");
    }

    // cvar 现值拉取（list prefix=light.，一次往返拿全三个）
    void refresh(RpcHost* host) {
        msgpack::Map m; m["prefix"] = std::string("light.");
        auto r = callQuick(host, "engine.cvar.list", RpcValue(std::move(m)));
        if (!std::holds_alternative<RpcValue>(r)) { logErr(r, "engine.cvar.list"); have_ = false; return; }
        const auto& v = std::get<RpcValue>(r);
        if (!v.isArray()) { have_ = false; return; }
        for (const auto& item : v.asArray()) {
            if (!item.isMap()) continue;
            const auto& mm = item.asMap();
            auto nameIt = mm.find("name");
            auto valIt  = mm.find("value");
            if (nameIt == mm.end() || valIt == mm.end() || !valIt->second.isStr()) continue;
            const std::string val = valIt->second.asStr();
            const std::string& n = nameIt->second.asStr();
            if      (n == "light.sunAzimuth")   az_  = (float)std::atof(val.c_str());
            else if (n == "light.sunElevation") el_  = (float)std::atof(val.c_str());
            else if (n == "light.ambient")      amb_ = (float)std::atof(val.c_str());
        }
        have_ = true;
    }

    void setLight(RpcHost* host, const char* cvarName, float val, float& out) {
        msgpack::Map m;
        m["name"]  = std::string(cvarName);
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%.4g", (double)val);
        m["value"] = std::string(buf);
        auto r = callQuick(host, "engine.cvar.set", RpcValue(std::move(m)));
        if (std::holds_alternative<RpcError>(r)) { logErr(r, "engine.cvar.set"); return; }
        out = val;   // 引擎侧 setFromString 无 clamp（滑条已限范围），本地即权威
    }

    static void logErr(const RpcResult& r, const char* what) {
        if (!std::holds_alternative<RpcError>(r)) return;
        const auto& e = std::get<RpcError>(r);
        ImGui::Text("[%s] error %d: %s", what, e.code, e.message.c_str());
    }

    bool  have_ = false;
    float az_ = 42.0f, el_ = 49.9f, amb_ = 0.28f;
};

// M-E10：对象级参数泛化面板——选中实体（g_sceneSelEntity）→ scene.getProps 拉
// 显式描述表（M-SC10 PropAttribute 同构口径：name/type/Range，Default = 现值
// 快照）→ 按类型渲染通用控件 → scene.setProp 写回（反射胶水层终点，RPC 只
// 传输）。新增组件字段 = 引擎侧描述表加一行，本面板零改动（泛化面核心判据）。
class PropertyPanelPlugin : public Plugin {
public:
    const char* name() const override { return "Properties"; }
    void draw(RpcHost* host) override {
        if (!host) { ImGui::TextDisabled("(no rpc host)"); return; }
        const long long selId = g_sceneSelEntity.load();
        if (selId != loadedId_) {
            loadedId_ = selId;
            refresh(host);
        }
        if (loadedId_ <= 0) {
            ImGui::TextDisabled("(select an entity in Scene Outliner)");
            return;
        }
        if (!haveProps_) {
            ImGui::TextDisabled("(no props / fetch failed)");
            return;
        }
        ImGui::Text("entity #%lld: %s", loadedId_, entName_.c_str());
        ImGui::Separator();
        for (std::size_t k = 0; k < props_.size(); ++k) {
            Prop& pr = props_[k];
            char label[96];
            snprintf(label, sizeof label, "%s.%s", pr.component.c_str(), pr.name.c_str());
            if (pr.type == "float") {
                bool ch = pr.hasRange
                    ? ImGui::SliderFloat(label, &pr.v[0], pr.mn, pr.mx, "%.3f")
                    : ImGui::DragFloat(label, &pr.v[0], 0.05f);
                if (ch) sendScalar(host, k, (double)pr.v[0]);
            } else if (pr.type == "int") {
                int iv = (int)pr.iv;
                if (ImGui::SliderInt(label, &iv, (int)pr.mn, (int)pr.mx)) {
                    pr.iv = iv;
                    sendScalar(host, k, (double)iv);
                }
            } else if (pr.type == "bool") {
                bool b = pr.iv != 0;
                if (ImGui::Checkbox(label, &b)) {
                    pr.iv = b ? 1 : 0;
                    msgpack::Map p;
                    p["id"] = loadedId_;
                    p["component"] = pr.component;
                    p["name"] = pr.name;
                    p["value"] = b;
                    rpcSet(host, std::move(p), label);
                }
            } else if (pr.type == "vec3") {
                if (ImGui::DragFloat3(label, pr.v, 0.05f))
                    sendVec(host, k, pr.v, 3);
            } else if (pr.type == "color") {
                if (ImGui::ColorEdit3(label, pr.v, ImGuiColorEditFlags_NoInputs))
                    sendVec(host, k, pr.v, 3);
            } else if (pr.type == "quat") {
                if (ImGui::DragFloat4(label, pr.v, 0.01f))
                    sendVec(host, k, pr.v, 4);
            } else if (pr.type == "string") {
                if (ImGui::InputText(label, pr.buf.data(), pr.buf.size(),
                                     ImGuiInputTextFlags_EnterReturnsTrue))
                    sendString(host, k, pr.buf.data());
            } else {
                ImGui::TextDisabled("%s: unknown type %s", label, pr.type.c_str());
            }
        }
        if (!statusMsg_.empty()) ImGui::TextDisabled("%s", statusMsg_.c_str());
    }

private:
    struct Prop {
        std::string component, name, type;
        bool hasRange = false;
        float mn = 0.0f, mx = 1.0f;
        float v[4] = {};                 // float/vec3/color/quat
        std::int64_t iv = 0;             // int/bool
        std::array<char, 128> buf{};     // string（定长省堆）
    };

    void refresh(RpcHost* host) {
        haveProps_ = false;
        props_.clear();
        statusMsg_.clear();
        entName_.clear();
        if (loadedId_ <= 0) return;
        msgpack::Map p;
        p["id"] = loadedId_;
        auto r = callQuick(host, "scene.getProps", RpcValue(std::move(p)));
        if (!std::holds_alternative<RpcValue>(r)) { logErr(r, "scene.getProps"); return; }
        const auto& v = std::get<RpcValue>(r);
        if (!v.isMap()) return;
        const auto& m = v.asMap();
        auto itName = m.find("name");
        if (itName != m.end() && itName->second.isStr()) entName_ = itName->second.asStr();
        auto itProps = m.find("props");
        if (itProps == m.end() || !itProps->second.isArray()) return;
        for (const auto& o : itProps->second.asArray()) {
            if (!o.isMap()) continue;
            const auto& om = o.asMap();
            Prop pr;
            auto getStr = [&](const char* k, std::string& dst) {
                auto it = om.find(k);
                if (it != om.end() && it->second.isStr()) dst = it->second.asStr();
            };
            getStr("component", pr.component);
            getStr("name", pr.name);
            getStr("type", pr.type);
            auto getF = [&](const char* k) -> double {
                auto it = om.find(k);
                if (it == om.end()) return 0.0;
                if (it->second.isDouble()) return it->second.asDouble();
                if (it->second.isInt()) return (double)it->second.asInt();
                if (it->second.isBool()) return it->second.asBool() ? 1.0 : 0.0;
                return 0.0;
            };
            auto itR = om.find("min");
            if (itR != om.end()) { pr.hasRange = true; pr.mn = (float)getF("min"); pr.mx = (float)getF("max"); }
            auto itV = om.find("value");
            if (itV != om.end()) {
                const auto& val = itV->second;
                if (val.isArray()) {
                    const auto& a = val.asArray();
                    for (int c = 0; c < 4 && c < (int)a.size(); ++c)
                        if (a[c].isDouble()) pr.v[c] = (float)a[c].asDouble();
                } else if (val.isStr()) {
                    snprintf(pr.buf.data(), pr.buf.size(), "%s", val.asStr().c_str());
                } else {
                    pr.iv = (std::int64_t)getF("value");
                    pr.v[0] = (float)getF("value");
                }
            }
            props_.push_back(std::move(pr));
        }
        haveProps_ = true;
    }
    void sendScalar(RpcHost* host, std::size_t k, double d) {
        const Prop& pr = props_[k];
        msgpack::Map p;
        p["id"] = loadedId_;
        p["component"] = pr.component;
        p["name"] = pr.name;
        p["value"] = d;
        rpcSet(host, std::move(p), (pr.component + "." + pr.name).c_str());
    }
    void sendVec(RpcHost* host, std::size_t k, const float* v, int n) {
        const Prop& pr = props_[k];
        msgpack::Map p;
        p["id"] = loadedId_;
        p["component"] = pr.component;
        p["name"] = pr.name;
        msgpack::Array a;
        for (int c = 0; c < n; ++c) a.push_back((double)v[c]);
        p["value"] = RpcValue(std::move(a));
        rpcSet(host, std::move(p), (pr.component + "." + pr.name).c_str());
    }
    void sendString(RpcHost* host, std::size_t k, const char* s) {
        const Prop& pr = props_[k];
        msgpack::Map p;
        p["id"] = loadedId_;
        p["component"] = pr.component;
        p["name"] = pr.name;
        p["value"] = std::string(s);
        rpcSet(host, std::move(p), (pr.component + "." + pr.name).c_str());
    }
    void rpcSet(RpcHost* host, msgpack::Map p, const char* what) {
        auto r = callQuick(host, "scene.setProp", RpcValue(std::move(p)));
        if (std::holds_alternative<RpcError>(r)) {
            const auto& e = std::get<RpcError>(r);
            statusMsg_ = std::string("[scene.setProp ") + what + "] error " +
                         std::to_string(e.code) + ": " + e.message;
        } else {
            statusMsg_ = std::string("set ") + what;
        }
    }
    static void logErr(const RpcResult& r, const char* what) {
        if (!std::holds_alternative<RpcError>(r)) return;
        const auto& e = std::get<RpcError>(r);
        ImGui::Text("[%s] error %d: %s", what, e.code, e.message.c_str());
    }

    std::vector<Prop> props_;
    long long loadedId_ = -1;
    bool haveProps_ = false;
    std::string entName_;
    std::string statusMsg_;
};


class ParticleTunerPlugin : public Plugin {
public:
    const char* name() const override { return "Particle Tuner"; }

private:
    bool        have_  = false;      // getState 成功过（面板有真值）
    bool        dirty_ = false;      // 本帧有编辑 → draw 尾自动 setParams（每帧至多一次）
    std::string status_;
    RpcValue    doc_;                // getState 返回的 NFX1 文档（send 时在此之上改字段，
                                     // colorCurve/flipbook 等未编辑键原样保留）
    int         alive_ = 0;
    char        loadPath_[260] = "assets/efx/e5_spin.nfx";
    char        savePath_[260] = "assets/efx/tuned.nfx";

    // ---- 面板本地值（doc 0..255 色值折算 0..1 给 ColorEdit4）----
    float rate_[2] = {300, 300}, life_[2] = {1.6f, 2.3f};
    float spawn_[3] = {}, vMin_[3] = {}, vMax_[3] = {}, accel_[3] = {0, -9.8f, 0};
    bool  spin_ = false;
    float ang_[2] = {}, angVel_[2] = {};
    int   blend_ = 0;                          // 0=alpha 1=additive
    float colStart_[4] = {1, 0.85f, 0.35f, 1}, colEnd_[4] = {1, 0.3f, 0.08f, 1};
    float size_[2] = {0.05f, 0.05f};
    bool  sizeYRange_ = false;
    float sizeY_[2] = {0.05f, 0.10f};
    float fadeIn_ = 0, fadeOut_ = 0;
    char  texture_[128] = "";

    // msgpack Map 取值 helper（缺键 = 保留默认，面板不崩）
    static const RpcValue* field(const RpcValue& m, const char* k) {
        if (!m.isMap()) return nullptr;
        auto it = m.asMap().find(k);
        return it == m.asMap().end() ? nullptr : &it->second;
    }
    static bool getArr(const RpcValue& m, const char* k, float* out, int n) {
        const RpcValue* a = field(m, k);
        if (!a || !a->isArray() || (int)a->asArray().size() < n) return false;
        for (int i = 0; i < n; ++i) {
            const RpcValue& e = a->asArray()[(size_t)i];
            out[i] = e.isInt() ? (float)e.asInt() : (e.isDouble() ? (float)e.asDouble() : 0.0f);
        }
        return true;
    }

    void refresh(RpcHost* host) {
        auto r = callQuick(host, "particles.getState", RpcValue());
        if (!std::holds_alternative<RpcValue>(r)) { status_ = "getState failed (engine offline?)"; have_ = false; return; }
        const RpcValue& v = std::get<RpcValue>(r);
        const RpcValue* nfx = field(v, "nfx");
        if (!nfx) { status_ = "getState: no nfx doc"; have_ = false; return; }
        doc_ = *nfx;
        if (auto a = field(v, "alive")) alive_ = (int)(a->isInt() ? a->asInt() : 0);
        getArr(*nfx, "rate", rate_, 2);
        getArr(*nfx, "life", life_, 2);
        const RpcValue* e = field(*nfx, "emitter");
        if (e) {
            getArr(*e, "spawnPoint", spawn_, 3);
            getArr(*e, "velocityMin", vMin_, 3);
            getArr(*e, "velocityMax", vMax_, 3);
            getArr(*e, "accel", accel_, 3);
            spin_ = getArr(*e, "ang", ang_, 2) && getArr(*e, "angVel", angVel_, 2);
        }
        const RpcValue* rd = field(*nfx, "render");
        if (rd) {
            if (auto b = field(*rd, "blend")) blend_ = (b->isStr() && b->asStr() == "additive") ? 1 : 0;
            float cs[4] = {}, ce[4] = {};
            if (getArr(*rd, "colorStart", cs, 4))
                for (int c = 0; c < 4; ++c) colStart_[c] = cs[c] / 255.0f;
            if (getArr(*rd, "colorEnd", ce, 4))
                for (int c = 0; c < 4; ++c) colEnd_[c] = ce[c] / 255.0f;
            getArr(*rd, "size", size_, 2);
            sizeYRange_ = getArr(*rd, "sizeYRange", sizeY_, 2);
            if (auto fi = field(*rd, "fadeIn"))  fadeIn_  = fi->isDouble() ? (float)fi->asDouble() : 0.0f;
            if (auto fo = field(*rd, "fadeOut")) fadeOut_ = fo->isDouble() ? (float)fo->asDouble() : 0.0f;
            if (auto t = field(*rd, "texture")) {
                std::string s = (t->isStr() && t->asStr() != "null") ? t->asStr() : "";
                snprintf(texture_, sizeof texture_, "%s", s.c_str());
            }
        }
        have_ = true;
        status_ = "synced";
    }

    // send：doc_ 拷贝一份 → 覆写面板编辑字段 → setParams（未编辑键全保留）
    void send(RpcHost* host) {
        RpcValue doc = doc_;                      // 深拷贝（Value 含 variant，值语义）
        auto& dm = doc.asMap();
        // emitter
        RpcValue e = field(doc, "emitter") ? *field(doc, "emitter") : RpcValue(nl::editor::msgpack::Map{});
        auto& em = e.asMap();
        auto setArr = [](nl::editor::msgpack::Map& m, const char* k, const float* v, int n) {
            nl::editor::msgpack::Array a;
            for (int i = 0; i < n; ++i) a.push_back(RpcValue((double)v[i]));
            m[k] = RpcValue(std::move(a));
        };
        setArr(em, "rate", rate_, 2);
        setArr(em, "life", life_, 2);
        setArr(em, "spawnPoint", spawn_, 3);
        setArr(em, "velocityMin", vMin_, 3);
        setArr(em, "velocityMax", vMax_, 3);
        setArr(em, "accel", accel_, 3);
        if (spin_) { setArr(em, "ang", ang_, 2); setArr(em, "angVel", angVel_, 2); }
        else { em.erase("ang"); em.erase("angVel"); }   // 关旋转 = 摘键（与 loadNfx 成对口径一致）
        dm["emitter"] = RpcValue(std::move(em));
        // render
        RpcValue r = field(doc, "render") ? *field(doc, "render") : RpcValue(nl::editor::msgpack::Map{});
        auto& rm = r.asMap();
        rm["blend"] = RpcValue(blend_ ? "additive" : "alpha");
        auto setCol = [&](const char* k, const float* c4) {
            nl::editor::msgpack::Array a;
            for (int i = 0; i < 4; ++i) a.push_back(RpcValue((double)(c4[i] * 255.0f)));
            rm[k] = RpcValue(std::move(a));
        };
        setCol("colorStart", colStart_);
        setCol("colorEnd", colEnd_);
        setArr(rm, "size", size_, 2);
        if (sizeYRange_) setArr(rm, "sizeYRange", sizeY_, 2);
        else rm.erase("sizeYRange");
        rm["fadeIn"]  = RpcValue((double)fadeIn_);
        rm["fadeOut"] = RpcValue((double)fadeOut_);
        if (texture_[0]) rm["texture"] = RpcValue(std::string(texture_));
        else rm["texture"] = RpcValue();          // JSON null 口径（loadNfx 判 null）
        dm["render"] = RpcValue(std::move(rm));

        nl::editor::msgpack::Map req;
        req["nfx"] = RpcValue(std::move(dm));
        auto rr = callQuick(host, "particles.setParams", RpcValue(std::move(req)));
        if (std::holds_alternative<RpcError>(rr))
            status_ = "setParams: " + std::get<RpcError>(rr).message;
        else { status_ = "applied"; dirty_ = false; }
    }

    void draw(RpcHost* host) override {
        if (!host) { ImGui::TextDisabled("(no rpc host)"); return; }
        if (!have_ && host->isConnected()) refresh(host);
        ImGui::Text("alive: %d   %s", alive_, status_.c_str());
        if (!have_) { ImGui::TextDisabled("not synced (need viewer with --editor-bridge)"); return; }

        if (ImGui::Button("Refresh")) refresh(host);
        ImGui::SameLine();
        if (ImGui::Button("Apply")) send(host);   // dirty 边沿之外的显式按钮（测试锚）

        // Load / Save（.nfx 原格式落盘）
        ImGui::InputText("##nfxload", loadPath_, sizeof loadPath_);
        ImGui::SameLine();
        if (ImGui::Button("Load")) {
            nl::editor::msgpack::Map req;
            req["path"] = RpcValue(std::string(loadPath_));
            auto r = callQuick(host, "particles.loadNfx", RpcValue(std::move(req)));
            if (std::holds_alternative<RpcError>(r))
                status_ = "loadNfx: " + std::get<RpcError>(r).message;
            else { refresh(host); status_ = "loaded"; }
        }
        ImGui::InputText("##nfxsave", savePath_, sizeof savePath_);
        ImGui::SameLine();
        if (ImGui::Button("Save")) {
            nl::editor::msgpack::Map req;
            req["path"] = RpcValue(std::string(savePath_));
            auto r = callQuick(host, "particles.saveNfx", RpcValue(std::move(req)));
            if (std::holds_alternative<RpcError>(r))
                status_ = "saveNfx: " + std::get<RpcError>(r).message;
            else status_ = "saved: " + std::string(savePath_);
        }
        ImGui::Separator();

        auto drag2 = [&](const char* label, float v[2], float sp) {
            if (ImGui::DragFloat2(label, v, sp)) dirty_ = true;
        };
        auto drag3 = [&](const char* label, float v[3], float sp) {
            if (ImGui::DragFloat3(label, v, sp)) dirty_ = true;
        };
        if (ImGui::CollapsingHeader("Emitter", ImGuiTreeNodeFlags_DefaultOpen)) {
            drag2("rate (min,max)", rate_, 1.0f);
            drag2("life (min,max)", life_, 0.01f);
            drag3("spawnPoint", spawn_, 0.01f);
            drag3("velocityMin", vMin_, 0.01f);
            drag3("velocityMax", vMax_, 0.01f);
            drag3("accel", accel_, 0.05f);
            if (ImGui::Checkbox("spin (ang/angVel)", &spin_)) dirty_ = true;
            if (spin_) { drag2("ang (rad)", ang_, 0.01f); drag2("angVel (rad/s)", angVel_, 0.01f); }
        }
        if (ImGui::CollapsingHeader("Render", ImGuiTreeNodeFlags_DefaultOpen)) {
            const char* blends[] = {"alpha", "additive"};
            if (ImGui::Combo("blend", &blend_, blends, 2)) dirty_ = true;
            if (ImGui::ColorEdit4("colorStart", colStart_)) dirty_ = true;
            if (ImGui::ColorEdit4("colorEnd", colEnd_)) dirty_ = true;
            drag2("size (x,y)", size_, 0.005f);
            if (ImGui::Checkbox("sizeYRange", &sizeYRange_)) dirty_ = true;
            if (sizeYRange_) drag2("sizeY (min,max)", sizeY_, 0.005f);
            drag2("fadeIn/fadeOut", &fadeIn_, 0.01f);   // 相邻内存：fadeIn,fadeOut 恰为 float[2] 语义
            if (ImGui::InputText("texture", texture_, sizeof texture_)) dirty_ = true;
        }
        ImGui::TextDisabled("(colorCurve/flipbook preserved via round-trip)");

        // dirty 边沿自动回写：每帧至多一次 setParams（WYSIWYG 主通路）
        if (dirty_ && host->isConnected()) send(host);
    }
};

void PluginManager::discover() {
    // M-E3/M-E4d/M-E5/M-E7 内建插件；DLL 动态加载走 discoverDlls()。
    registerPlugin(std::make_unique<CameraPlugin>());
    registerPlugin(std::make_unique<SceneOutlinerPlugin>());
    registerPlugin(std::make_unique<MaterialInspectorPlugin>());
    registerPlugin(std::make_unique<PreviewPlugin>());
    registerPlugin(std::make_unique<PropertyPanelPlugin>());   // M-E10
    registerPlugin(std::make_unique<ParticleTunerPlugin>());   // M-TOOL1：粒子调参面板
}

// M-TOOL1：粒子调参面板——viewer --editor-bridge 下 WYSIWYG。拍板方案 A+a：
// RPC 直调（particles.getState/setParams/saveNfx/loadNfx，参数即时生效）+
// 内置面板（与 CameraPlugin 同款模式）。落盘 = .nfx 原格式（NFX1）零新格式；
// colorCurve/flipbook 面板不编辑，send 时从 getState 文档原样携带（round-trip
// 不丢字段）。参数变更每帧至多一次 setParams（dirty 边沿），无中间文件回路。

// M-E5：plugins/ 目录 DLL 动态扫描。exe 同目录 plugins/*.dll，C ABI 校验
// （abi/create/destroy 三符号 + 版本匹配），任一失败跳过并经 log 上报，
// 绝不让单个坏 DLL 拖死宿主。
void PluginManager::discoverDlls(const std::string& dir,
                                 const std::function<void(const char*)>& log) {
    const std::string pattern = dir + "\\*.dll";
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pattern.c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) {
        log("plugin dll scan: no *.dll (skipped)");
        return;
    }
    do {
        const std::string name = fd.cFileName;
        const std::string full = dir + "\\" + name;
        HMODULE mod = LoadLibraryA(full.c_str());
        if (!mod) {
            log(("plugin dll " + name + " skipped: LoadLibrary failed").c_str());
            continue;
        }
        auto abi    = (int (*)())GetProcAddress(mod, "nl_plugin_abi");
        auto create = (Plugin* (*)())GetProcAddress(mod, "nl_plugin_create");
        auto destroy = (void (*)(Plugin*))GetProcAddress(mod, "nl_plugin_destroy");
        if (!abi || !create || !destroy) {
            log(("plugin dll " + name + " skipped: missing C ABI exports").c_str());
            FreeLibrary(mod);
            continue;
        }
        if (abi() != kPluginAbiVersion) {
            log(("plugin dll " + name + " skipped: abi version mismatch").c_str());
            FreeLibrary(mod);
            continue;
        }
        Plugin* p = create();
        if (!p) {
            log(("plugin dll " + name + " skipped: create returned null").c_str());
            FreeLibrary(mod);
            continue;
        }
        plugins_.emplace_back(p);
        dlls_.push_back({mod, destroy, plugins_.size() - 1});
        log(("plugin dll loaded: " + name + " (" + p->name() + ")").c_str());
    } while (FindNextFileA(h, &fd));
    FindClose(h);
}

// M-E5：析构对称卸载——DLL 插件必须经 DLL 自己导出的 destroy delete（跨模块
// new/delete 配对），全部摘除后再 FreeLibrary。按 slot 逆序摘，保持下标有效。
PluginManager::~PluginManager() {
    for (auto it = dlls_.rbegin(); it != dlls_.rend(); ++it) {
        if (it->destroy) {
            Plugin* p = plugins_[it->slot].release();
            plugins_.erase(plugins_.begin() + (long long)it->slot);
            it->destroy(p);
        }
        if (it->handle) FreeLibrary(static_cast<HMODULE>(it->handle));
    }
}

void PluginManager::drawAll(RpcHost* host) {
    for (auto& p : plugins_) {
        if (ImGui::Begin(p->name())) p->draw(host);
        ImGui::End();
    }
}

} // namespace nl::editor::ui
