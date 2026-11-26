#pragma once

// M-RG0 (P1 capability absorption, tier A thin declarative graph).
//
// Header-only, pure CPU, zero nvrhi / vendor-SDK dependency. The graph owns
// pass *ordering* only -- barriers and resource-state transitions stay with
// NVRHI (scene.cpp require-based tracking), which is exactly why tier B
// (full Carrot-style layout/barrier migration) was rejected: it would buy
// what this engine already has.
//
// Contract:
//   * addPass() registers a named pass with declared resource reads/writes,
//     optional explicit `after` predecessor names, and an execute callback.
//   * compile() builds edges from resource hazards:
//       RAW  writer -> reader
//       WAR  reader -> writer
//       WAW  writer -> writer   (preserves the order in which writers registered)
//     then runs a STABLE Kahn sort: among ready nodes always pick the lowest
//     registration index. Because the current backend registration order is
//     already a legal topological order, every inferred edge goes from a lower
//     index to a higher one, so compile() returns exactly the registration
//     order. That is the zero-pixel-change anchor; renderGraphSelfTest() pins it.
//   * Explicit `after` may point at a later-registered pass (used when a pass
//     must be pulled forward). Cycles are rejected, never silently reordered.
//
// Adding a new pass later means: add one addPass() call with correct read/write
// declarations -- no editing of the imperative call chain in recordFrame().

#include <algorithm>
#include <cstring>
#include <functional>
#include <queue>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace nl::renderer {

struct RenderPassDesc {
    const char* name = "";
    std::vector<const char*> reads;
    std::vector<const char*> writes;
    std::vector<const char*> after;   // explicit predecessors (by pass name)
    std::function<void()> execute;
};

class RenderGraph {
public:
    void reset() {
        nodes_.clear();
        order_.clear();
    }

    bool addPass(RenderPassDesc desc, std::string& err) {
        if (!desc.name || desc.name[0] == '\0') {
            err = "render graph: empty pass name";
            return false;
        }
        for (const Node& n : nodes_) {
            if (std::strcmp(n.desc.name, desc.name) == 0) {
                err = std::string("render graph: duplicate pass '") + desc.name + "'";
                return false;
            }
        }
        nodes_.push_back(Node{std::move(desc), {}, 0});
        return true;
    }

    bool compile(std::string& err) {
        order_.clear();
        const std::size_t n = nodes_.size();

        // preds[to] = set of predecessor indices (dedup: WAR+WAW can coincide).
        std::vector<std::unordered_set<std::size_t>> preds(n);
        std::unordered_map<std::string, std::size_t> lastWriter;
        std::unordered_map<std::string, std::vector<std::size_t>> readers;

        auto edge = [&](std::size_t from, std::size_t to) {
            if (from != to) preds[to].insert(from);
        };

        for (std::size_t i = 0; i < n; ++i) {
            for (const char* dep : nodes_[i].desc.after) {
                std::size_t j = 0;
                bool found = false;
                for (; j < n; ++j) {
                    if (std::strcmp(nodes_[j].desc.name, dep) == 0) { found = true; break; }
                }
                if (!found) {
                    err = std::string("render graph: pass '") + nodes_[i].desc.name +
                          "' has unknown predecessor '" + dep + "'";
                    return false;
                }
                edge(j, i);
            }
            for (const char* r : nodes_[i].desc.reads) {
                const auto it = lastWriter.find(r);
                if (it != lastWriter.end()) edge(it->second, i);   // RAW
                readers[r].push_back(i);
            }
            for (const char* w : nodes_[i].desc.writes) {
                const auto it = lastWriter.find(w);
                if (it != lastWriter.end()) edge(it->second, i);   // WAW
                for (std::size_t j : readers[w]) edge(j, i);        // WAR
                readers[w].clear();
                lastWriter[w] = i;
            }
        }

        std::vector<std::vector<std::size_t>> succ(n);
        std::vector<std::size_t> indegree(n, 0);
        for (std::size_t to = 0; to < n; ++to) {
            indegree[to] = preds[to].size();
            for (std::size_t from : preds[to]) succ[from].push_back(to);
        }

        // Stable Kahn: registration index is the tie-break key. Ready nodes are
        // held in a min-heap so unrelated passes keep their registered order.
        std::priority_queue<std::size_t, std::vector<std::size_t>,
                            std::greater<std::size_t>> ready;
        for (std::size_t i = 0; i < n; ++i) if (indegree[i] == 0) ready.push(i);
        while (!ready.empty()) {
            const std::size_t cur = ready.top();
            ready.pop();
            order_.push_back(cur);
            for (std::size_t next : succ[cur]) {
                if (--indegree[next] == 0) ready.push(next);
            }
        }

        if (order_.size() != n) {
            err = "render graph: dependency cycle among " +
                  std::to_string(n - order_.size()) + " pass(es)";
            // Fallback: execute in registration order so a bad declaration
            // surfaces as a logged error, never as a black frame.
            order_.clear();
            for (std::size_t i = 0; i < n; ++i) order_.push_back(i);
            return false;
        }
        return true;
    }

    void execute() {
        for (std::size_t i : order_) {
            if (nodes_[i].desc.execute) nodes_[i].desc.execute();
        }
    }

    const std::vector<std::string>& orderNames() const { return names_; }

    // Refresh a cached name list (used by describe()/debug dump after compile).
    void cacheNames() {
        names_.clear();
        names_.reserve(order_.size());
        for (std::size_t i : order_) names_.push_back(nodes_[i].desc.name);
    }

    std::string describe() const {
        std::string s;
        for (std::size_t i = 0; i < names_.size(); ++i) {
            if (i) s += " -> ";
            s += names_[i];
        }
        return s;
    }

    std::size_t passCount() const { return nodes_.size(); }
    std::size_t sortedCount() const { return order_.size(); }

private:
    struct Node {
        RenderPassDesc desc;
        std::vector<std::size_t> unused;   // reserved for future resource slots
        std::size_t reserved;
    };
    std::vector<Node> nodes_;
    std::vector<std::size_t> order_;
    std::vector<std::string> names_;
};

// Pure CPU self-test. No GPU, no backend, no file IO.
inline bool renderGraphSelfTestImpl() {
    bool ok = true;
    auto check = [&](bool cond) { ok = ok && cond; };

    // 1) Empty graph compiles to an empty, executable order.
    {
        RenderGraph g;
        std::string err;
        check(g.compile(err) && err.empty() && g.passCount() == 0 &&
              g.sortedCount() == 0);
        g.execute();
    }

    // 2) RAW/WAR/WAW inference keeps registered order, callbacks run in order.
    {
        RenderGraph g;
        std::string err;
        std::string log;
        check(g.addPass({"a", {}, {"r"}, {}, [&] { log += "a"; }}, err));
        check(g.addPass({"b", {"r"}, {"r"}, {}, [&] { log += "b"; }}, err));
        check(g.addPass({"c", {"r"}, {}, {}, [&] { log += "c"; }}, err));
        check(g.compile(err) && err.empty());
        g.cacheNames();
        check(g.describe() == "a -> b -> c");
        g.execute();
        check(log == "abc");
    }

    // 3) Explicit `after` pulls a later-registered pass forward (zero pixel
    //    change in current backends because they register in final order;
    //    this case proves declarations, not registration order, drive sorting).
    {
        RenderGraph g;
        std::string err;
        std::string log;
        // Pure `after` only: declaring reader reads/writes of the same resource
        // would add a WAR edge in the opposite direction and form a cycle.
        check(g.addPass({"reader", {}, {}, {"writer"},
                         [&] { log += "R"; }}, err));
        check(g.addPass({"writer", {}, {}, {}, [&] { log += "W"; }}, err));
        check(g.compile(err) && err.empty());
        g.cacheNames();
        check(g.describe() == "writer -> reader");
        g.execute();
        check(log == "WR");
    }

    // 4) Cycle is rejected, never silently broken.
    {
        RenderGraph g;
        std::string err;
        check(g.addPass({"x", {}, {}, {"y"}, nullptr}, err));
        check(g.addPass({"y", {}, {}, {"x"}, nullptr}, err));
        check(!g.compile(err) && !err.empty());
    }

    // 5) Duplicate name and unknown predecessor are rejected.
    {
        RenderGraph g;
        std::string err;
        check(g.addPass({"dup", {}, {}, {}, nullptr}, err));
        check(!g.addPass({"dup", {}, {}, {}, nullptr}, err) && !err.empty());
        // Unknown `after` names resolve at compile() time (they may point at
        // passes registered later), so addPass() accepts then compile fails.
        check(g.addPass({"bad", {}, {}, {"nope"}, nullptr}, err));
        check(!g.compile(err) && !err.empty());
    }

    // 6) Independent passes keep registration order (stable tie-break).
    {
        RenderGraph g;
        std::string err;
        check(g.addPass({"p1", {}, {}, {}, nullptr}, err));
        check(g.addPass({"p2", {}, {}, {}, nullptr}, err));
        check(g.addPass({"p3", {}, {}, {}, nullptr}, err));
        check(g.compile(err) && err.empty());
        g.cacheNames();
        check(g.describe() == "p1 -> p2 -> p3");
    }

    return ok;
}

} // namespace nl::renderer
