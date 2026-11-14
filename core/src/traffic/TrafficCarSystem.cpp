// P8 M-T3：TrafficCarSystem 实现（TRAFFIC-PLAN §11；NavAgentSystem 同构纪律）。

#include "nl/traffic/TrafficCarSystem.hpp"

#include <algorithm>
#include <cmath>

#include "nl/scene/SignalLampComponent.hpp"   // P8 M-T4：灯组件（POD）

namespace nl::traffic {
namespace {

// fnv1a64 —— 与 city-tools assetVariantHash 同常数同字节序口径
// （seed 8B ‖ tag 8B ‖ idx 4B，小端；零 RNG 纪律，citygen ↔ 交通接口同源）。
std::uint64_t fnv1a64(std::uint64_t seed, std::uint64_t tag, std::uint32_t idx) {
    std::uint8_t buf[20];
    for (int i = 0; i < 8; ++i)
        buf[i] = static_cast<std::uint8_t>(seed >> (8 * i));
    for (int i = 0; i < 8; ++i)
        buf[8 + i] = static_cast<std::uint8_t>(tag >> (8 * i));
    for (int i = 0; i < 4; ++i)
        buf[16 + i] = static_cast<std::uint8_t>(idx >> (8 * i));
    std::uint64_t h = 14695981039346656037ULL;
    for (std::uint8_t v : buf) {
        h ^= v;
        h *= 1099511628211ULL;
    }
    return h;
}

} // namespace

TrafficCarSystem::TrafficCarSystem(nl::scene::World& world)
    : TrafficCarSystemBase(world) {}

TrafficCarSystem::~TrafficCarSystem() = default;

std::unique_ptr<nl::scene::System> TrafficCarSystem::duplicate(
    nl::scene::World& newOwner) const {
    auto copy = std::make_unique<TrafficCarSystem>(newOwner);
    copy->graph_ = graph_;
    copy->sim_ = sim_;
    copy->control_ = control_;
    copy->controlAttached_ = controlAttached_;
    copy->fixedDt_ = fixedDt_;
    copy->accumulator_ = accumulator_;
    copy->stepCount_ = stepCount_;
    copy->ready_ = ready_;
    copy->error_ = error_;
    copy->ids_ = ids_;
    copy->lamps_ = lamps_;
    // sim_.graph / sim_.params.control 指向自身成员的地址会随拷贝失效，重建：
    if (copy->ready_) copy->sim_.graph = &copy->graph_;
    if (copy->controlAttached_) copy->sim_.control = &copy->control_;
    return copy;
}

bool TrafficCarSystem::init(const LaneGraph& graph, const TrafficSimParams& params,
                            std::uint64_t routeSeed, std::string& err) {
    ready_ = false;
    error_.clear();
    err.clear();

    // 1) 收集 enabled 实体（EntityID 升序 = 确定性车序；系统实体列表由 World
    //    推送维护，此处不重扫 World）。
    ids_.clear();
    for (nl::scene::Entity e : entities_) {
        const auto* comp =
            world_.getComponent<nl::scene::TrafficCarComponent>(e.getID());
        if (comp && comp->enabled) ids_.push_back(e.getID());
    }
    if (ids_.empty()) {
        err = "traffic-car system: no enabled TrafficCar entities";
        error_ = err;
        return false;
    }
    if (graph.lanes.empty()) {
        err = "traffic-car system: empty lane graph";
        error_ = err;
        return false;
    }

    // 2) 图深拷入 + sim 就绪。
    graph_ = graph;
    sim_ = TrafficSim{};
    sim_.graph = &graph_;
    sim_.params = params;
    sim_.params.loop = true;   // route 均为闭合回路（见下），永续行驶；
                               // 非闭合回落路径由 step 的逐车闭合判定兜底。

    // 3) 确定性 route 生成：起点 lane + 闭合回路终点 lane（toNode == 起点
    //    fromNode 且 fromNode != 起点 toNode，禁直接掉头回环），A* 连路。
    const int32_t laneN = graph_.laneCount();
    for (size_t ci = 0; ci < ids_.size(); ++ci) {
        const int32_t startLane =
            static_cast<int32_t>(fnv1a64(routeSeed, 0x726f7574ULL /*"rout"*/,
                                         static_cast<std::uint32_t>(ci)) %
                                 static_cast<std::uint64_t>(laneN));
        const Lane& L0 = graph_.lanes[static_cast<size_t>(startLane)];

        // 闭合候选：终点 lane 末节点 == L0 起点节点，且起点节点 != L0 末节点
        //（fromNode != L0.toNode 排除「直接掉头一条边回环」）。
        std::vector<int32_t> closed;
        for (int32_t li = 0; li < laneN; ++li) {
            const Lane& Lg = graph_.lanes[static_cast<size_t>(li)];
            if (Lg.toNode == L0.fromNode && Lg.fromNode != L0.toNode)
                closed.push_back(li);
        }

        std::vector<int32_t> route;
        bool loopRoute = false;
        if (!closed.empty()) {
            const int32_t goal =
                closed[fnv1a64(routeSeed, 0x676f616cULL /*"goal"*/,
                               static_cast<std::uint32_t>(ci)) %
                       closed.size()];
            std::string perr;
            if (findPathOnLanes(graph_, startLane, goal, &route, &perr) ==
                PathStatus::Ok) {
                loopRoute = true;   // goal.toNode == L0.fromNode = 环闭合
            }
        }
        if (!loopRoute) {
            // 回落：非闭合单程（终点 = 起点 lane 出发可直达的任意 lane）。
            const int32_t goal =
                static_cast<int32_t>(fnv1a64(routeSeed, 0x66616c6cULL /*"fall"*/,
                                             static_cast<std::uint32_t>(ci)) %
                                     static_cast<std::uint64_t>(laneN));
            std::string perr;
            const PathStatus st =
                findPathOnLanes(graph_, startLane, goal, &route, &perr);
            if (st != PathStatus::Ok) {
                err = "traffic-car system: car " + std::to_string(ci) +
                      " route failed: " + perr;
                error_ = err;
                return false;
            }
        }

        // 起步弧长散布：[0.1, 0.5]·首 lane 长（hash 决定，避免 42 辆车同点叠置）。
        const float len0 = graph_.lanes[static_cast<size_t>(route.front())].length;
        const float frac = 0.1f + static_cast<float>(
            fnv1a64(routeSeed, 0x73746172ULL /*"star"*/,
                    static_cast<std::uint32_t>(ci)) % 100u) * 0.004f;
        const float startS = len0 * frac;

        auto* comp =
            world_.getComponent<nl::scene::TrafficCarComponent>(ids_[ci]);
        std::string aerr;
        if (!sim_.addCar(route, startS, &aerr)) {
            err = "traffic-car system: car " + std::to_string(ci) +
                  " addCar failed: " + aerr;
            error_ = err;
            return false;
        }
        // route/s/speed 落表（serialise roundtrip 与诊断消费；speed 起步 0）。
        comp->route = route;
        comp->s = startS;
        comp->speed = 0.0f;
    }

    ready_ = true;
    return true;
}

bool TrafficCarSystem::initControl(const char* roadnetJson, size_t len,
                                   bool autoSignal, std::string& err) {
    error_.clear();
    err.clear();
    if (!ready_) {
        err = "traffic-car system: initControl before init (graph not ready)";
        error_ = err;
        return false;
    }
    if (controlAttached_) {
        err = "traffic-car system: initControl called twice";
        error_ = err;
        return false;
    }
    if (!roadnetJson || len == 0) {
        err = "traffic-car system: initControl empty roadnet json";
        error_ = err;
        return false;
    }
    std::string berr;
    if (!control_.buildFromRoadnetJson(roadnetJson, len, &graph_, &berr)) {
        err = "traffic-car system: control build failed: " + berr;
        error_ = err;
        return false;
    }
    // Q-T15=A autoSignal：显式 signals[] 条目 build 时已消费（signal=true +
    // 自定义时序）；这里只给余下受控节点补默认两相（缺省时序在 NodeControl
    // 缺省值：8/2/1s + gap_out 0 = 固定周期，确定性优先于感应）。
    if (autoSignal) {
        for (NodeControl& n : control_.nodes) n.signal = true;
    }
    sim_.control = &control_;
    controlAttached_ = true;
    return true;
}

bool TrafficCarSystem::registerLamp(nl::scene::EntityID id, std::int32_t nodeId,
                                    std::int32_t edgeId, std::int32_t role,
                                    std::string& err) {
    err.clear();
    const int32_t nIdx = control_.findNode(nodeId);
    if (nIdx < 0) {
        err = "traffic-car system: registerLamp node " +
              std::to_string(nodeId) + " not controlled";
        error_ = err;
        return false;
    }
    LampRef ref;
    ref.id = id;
    ref.nodeId = nodeId;
    ref.edgeId = edgeId;
    ref.role = role;
    ref.nodeIdx = static_cast<size_t>(nIdx);
    lamps_.push_back(ref);
    return true;
}

void TrafficCarSystem::tick(double dt) {
    if (!ready_) return;
    // NavAgent 同款累加器：每步积分恒 fixedDt_，卡顿帧 maxSteps 防爆。
    accumulator_ += dt;
    int steps = 0;
    while (accumulator_ >= fixedDt_) {
        sim_.step();
        accumulator_ -= fixedDt_;
        ++stepCount_;
        if (++steps >= kMaxStepsPerTick) {
            accumulator_ = 0.0;   // 丢弃欠账（慢机器不追赶，保步长恒定）
            break;
        }
    }
    writeBack();
}

void TrafficCarSystem::writeBack() {
    for (size_t ci = 0; ci < ids_.size(); ++ci) {
        LanePoint p;
        float yaw = 0.0f;
        if (!sim_.carPose(ci, &p, &yaw)) continue;
        const TrafficCarState& st = sim_.cars[ci].state;

        auto* comp =
            world_.getComponent<nl::scene::TrafficCarComponent>(ids_[ci]);
        if (comp) {
            comp->s = st.s;
            comp->speed = st.speed;
        }
        auto* t = world_.getComponent<nl::scene::TransformComponent>(ids_[ci]);
        if (!t) continue;
        t->local.position = {p.x, 0.0f, p.z};
        const float hy = yaw * 0.5f;
        t->local.rotation = {0.0f, std::sin(hy), 0.0f, std::cos(hy)};
    }

    // P8 M-T4（Q-T17=A）：灯态 -> ModelComponent.tint（渲染每帧 objects 原地
    // 刷新消费，零新渲染特性）。control 未挂接 = 灯不更新（保持初色）。
    if (controlAttached_) {
        for (const LampRef& lamp : lamps_) {
            auto* m = world_.getComponent<nl::scene::ModelComponent>(lamp.id);
            if (!m) continue;
            // M-T5（拍板 D）：role 分色——0=杆+箱体 tint 恒白（albedo 白）；
            // 1/2/3 = 红/黄/绿灯珠，本相亮色 / 其余暗化（乘色口径：珠 albedo
            // 白，tint 即显色）。全红窗口两相皆红珠亮（「不同时绿」语义）。
            if (lamp.role == 0) {
                m->tint = {0.95f, 0.95f, 0.95f};
                continue;
            }
            const SignalState st =
                control_.stateForEdge(lamp.nodeIdx, lamp.edgeId);
            const bool on = static_cast<int>(st) == 3 - lamp.role;   // role1=红(2) 2=黄(1) 3=绿(0)
            float r = 0.02f, g = 0.02f, b = 0.02f;
            if (lamp.role == 1) { r = on ? 0.90f : 0.12f; b = on ? 0.08f : 0.012f; }
            else if (lamp.role == 2) { if (on) { r = 1.00f; g = 0.75f; } else { r = 0.16f; g = 0.12f; } }
            else { if (on) { g = 0.85f; r = 0.10f; b = 0.15f; } else { g = 0.10f; b = 0.03f; } }
            m->tint = {r, g, b};
        }
    }
}

double TrafficCarSystem::totalOdometer() const {
    double sum = 0.0;
    for (const TrafficCar& c : sim_.cars) sum += c.state.odometer;
    return sum;
}

int TrafficCarSystem::arrivedCount() const {
    int n = 0;
    for (const TrafficCar& c : sim_.cars) {
        if (c.routeIdx + 1 >= static_cast<int32_t>(c.route.size()) &&
            c.state.speed == 0.0f)
            ++n;
    }
    return n;
}

} // namespace nl::traffic
