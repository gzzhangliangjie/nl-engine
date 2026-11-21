// M2.0：簇聚组实现。流程：
//   1) 全局位置 weld（位级相等 → canonical 几何点，UV 缝忽略）
//   2) 簇邻接图：节点=簇、边=共享几何点、边权=共享点数（对称 CSR）
//   3) 连通分量分解：size ≤ kTarget 的分量（孤立簇/碎片）整分量一组；
//      大连通分量独立 METIS_PartGraphKway（vwgt=簇三角数、固定 seed、
//      nparts≈分量簇数/目标组大小；单连通模型输入与旧全图调用逐位一致）
//   4) 连通性 fixup：METIS 分区不保证组内连通，不连通的组按共享边图
//      连通分量拆开（拆出的组只会更小，不影响简化正确性）
//
// bevy 0.15 实战校准点（docs/blogs/jms55-bevy-meshlet.md §2.1）：
//   - 分组只看顶点位置、忽略 UV 缝（本文件第 1 步）
//   - METIS 传固定 seed → 完全确定（本文件第 3 步）
//   - METIS 偶发超发/不连通 → 靠 fixup 兜底（第 4 步）

#include "nl/core/grouping.hpp"

#include <metis.h>

#include <algorithm>
#include <map>
#include <numeric>
#include <unordered_map>
#include <unordered_set>

namespace nl::core {

bool groupClusters(const NMeshData& mesh, GroupingResult& out, std::string& outError) {
    out = GroupingResult{};
    const std::size_t clusterCount = mesh.meshlets.size();
    if (clusterCount == 0) {
        outError = "grouping: mesh has no meshlets";
        return false;
    }

    // ---- 1) 全局位置 weld：位级相等 → canonical 连续编号（实现见下） ----
    const std::size_t vertexCount = mesh.vertices.size();
    if (vertexCount == 0) {
        outError = "grouping: mesh has no vertices";
        return false;
    }
    std::vector<std::uint32_t> canon;
    weldPositions(mesh.vertices, canon);

    // ---- 2) 簇邻接：共享几何点 → 两两簇边累积边权 ----
    // canonical 点 → 出现过的簇列表（倒排）。canon 按全局顶点索引寻址。
    std::unordered_map<std::uint32_t, std::vector<std::uint32_t>> pointToClusters;
    pointToClusters.reserve(vertexCount * 2);
    for (std::uint32_t c = 0; c < static_cast<std::uint32_t>(clusterCount); ++c) {
        const Meshlet& m = mesh.meshlets[c];
        for (std::uint32_t i = 0; i < m.vertexCount; ++i)
            pointToClusters[canon[m.vertexOffset + i]].push_back(c);
    }

    std::map<std::pair<std::uint32_t, std::uint32_t>, std::uint32_t> edgeWeight;
    for (const auto& [pt, clusters] : pointToClusters) {
        if (clusters.size() < 2) continue;
        // 同一几何点被多个簇引用 → 两两相邻；权重按出现次数计
        for (std::size_t i = 0; i < clusters.size(); ++i)
            for (std::size_t j = i + 1; j < clusters.size(); ++j) {
                auto lo = std::minmax(clusters[i], clusters[j]);
                ++edgeWeight[{lo.first, lo.second}];
            }
    }

    // ---- 3) 邻接 CSR + 连通分量分解 + 逐分量 METIS k-way ----
    std::vector<std::vector<std::pair<std::uint32_t, std::uint32_t>>> adj(clusterCount);
    for (const auto& [key, w] : edgeWeight) {
        adj[key.first].push_back({key.second, w});
        adj[key.second].push_back({key.first, w});
    }
    for (auto& a : adj)
        std::sort(a.begin(), a.end());  // 确定性（unordered_map 迭代序不定）

    // M-RD-RENDER 收尾补丁：全图单次 METIS 在「巨大 nparts（簇数/kTarget）+ 海量
    // 孤立簇的不连通图」上确定性崩溃（CAD 白模每三角独立顶点 → 大量无边簇，
    // METIS 递归二分切出 0 顶点子图，rc=-4 "Cannot bisect a graph with 0
    // vertices"）。广州城 19.9 万簇 / nparts≈24819 实测必崩。
    // 改为：先按共享边图分解连通分量——size ≤ kTarget 的分量（孤立簇/碎片）整
    // 分量一组跳过 METIS；大连通分量独立喂 METIS（分量内必连通 → CONTIG 恒可
    // 开，免掉旧的全图连通性 BFS 探测）。单连通模型（Suzanne 等既有基线）只有
    // 一个分量，分量内成员按簇 id 升序重映射，METIS 输入与旧实现逐位一致。
    std::vector<std::uint32_t> part(clusterCount, 0);
    std::uint32_t groupCount = 1;
    {
        // 3a) 分量分解（确定性：root 按簇 id 升序 → 分量按最小簇 id 升序发现）
        std::vector<std::int32_t> compOf(clusterCount, -1);
        std::vector<std::vector<std::uint32_t>> compMembers;
        for (std::uint32_t root = 0; root < clusterCount; ++root) {
            if (compOf[root] >= 0) continue;
            const std::size_t id = compMembers.size();
            compMembers.emplace_back();
            std::vector<std::uint32_t> stack{root};
            compOf[root] = static_cast<std::int32_t>(id);
            while (!stack.empty()) {
                const std::uint32_t c = stack.back();
                stack.pop_back();
                compMembers[id].push_back(c);
                for (const auto& [nb, w] : adj[c])
                    if (compOf[nb] < 0) {
                        compOf[nb] = static_cast<std::int32_t>(id);
                        stack.push_back(nb);
                    }
            }
        }

        // 3b) 逐分量分组：小分量直通单组（覆盖旧「簇数 ≤8 时 nparts==1」分支）；
        // 大分量独立 METIS，组号按分量发现序连续分配。
        std::vector<std::uint32_t> compLocal(clusterCount);
        std::uint32_t g = 0;
        for (auto& members : compMembers) {
            const std::size_t sz = members.size();
            if (sz <= kTargetMeshletsPerGroup) {
                for (std::uint32_t c : members) part[c] = g;
                ++g;
                continue;
            }
            // 成员升序：单分量全连通图时顶点序 = 旧全图调用的簇 id 升序，
            // METIS 输入逐位一致（seed 42 / ubvec / vwgt 同）→ 既有基线零影响
            std::sort(members.begin(), members.end());
            for (std::size_t i = 0; i < sz; ++i)
                compLocal[members[i]] = static_cast<std::uint32_t>(i);

            const std::uint32_t npartsC = static_cast<std::uint32_t>(
                (sz + kTargetMeshletsPerGroup - 1) / kTargetMeshletsPerGroup);
            idx_t nvtxs = static_cast<idx_t>(sz);
            idx_t ncon = 1;
            idx_t npartsIdx = static_cast<idx_t>(npartsC);
            idx_t objval = 0;
            real_t ubvec[1] = { 1.02f };  // 组间轻微不平衡换组内简化空间（默认 1.001 太紧）
            idx_t options[METIS_NOPTIONS];
            METIS_SetDefaultOptions(options);
            options[METIS_OPTION_SEED] = 42;      // 固定 seed → 完全确定（bevy 0.15 校准点）
            options[METIS_OPTION_CONTIG] = 1;     // 分量内必连通（连通分量定义保证）

            std::vector<idx_t> xadjC(sz + 1, 0), adjncyC, adjwgtC, vwgtC;
            for (std::size_t i = 0; i < sz; ++i) {
                const std::uint32_t c = members[i];
                xadjC[i + 1] = xadjC[i] + static_cast<idx_t>(adj[c].size());
                for (const auto& [nb, w] : adj[c]) {
                    adjncyC.push_back(static_cast<idx_t>(compLocal[nb]));
                    adjwgtC.push_back(static_cast<idx_t>(w));
                }
                vwgtC.push_back(static_cast<idx_t>(mesh.meshlets[c].triangleCount));
            }
            std::vector<idx_t> metisPartC(sz, 0);
            const int rc = METIS_PartGraphKway(
                &nvtxs, &ncon, xadjC.data(), adjncyC.data(),
                vwgtC.data(), nullptr, adjwgtC.data(),
                &npartsIdx, nullptr, ubvec, options,
                &objval, metisPartC.data());
            if (rc != METIS_OK) {
                outError = "grouping: METIS_PartGraphKway failed (rc=" + std::to_string(rc) + ")";
                return false;
            }
            for (std::size_t i = 0; i < sz; ++i)
                part[members[i]] = g + static_cast<std::uint32_t>(metisPartC[i]);
            g += npartsC;
        }
        groupCount = g;
    }

    // ---- 4) 连通性 fixup：只沿组内共享边 BFS；不连通的组拆成连通分量 ----
    // 逐分量分组后组数可达簇数量级（孤立簇各自成组）：成员收集改 O(V) 一次性
    // 分桶；BFS 已访问标记用逐组时间戳，避免每组分配/清零 clusterCount 大数组。
    std::vector<std::uint32_t> finalGroup(clusterCount);
    std::uint32_t nextGroup = 0;
    {
        std::vector<std::vector<std::uint32_t>> byGroup(groupCount);
        for (std::uint32_t c = 0; c < clusterCount; ++c)
            byGroup[part[c]].push_back(c);
        std::vector<std::uint32_t> seenStamp(clusterCount, 0);
        std::vector<std::uint32_t> stack;
        for (std::uint32_t g = 0; g < groupCount; ++g) {
            const std::vector<std::uint32_t>& members = byGroup[g];
            if (members.empty()) continue;  // METIS 可能给出空分区（罕见但合法）
            if (members.size() == 1) {      // 单簇组：无组内边，直通（与 BFS 结果一致）
                finalGroup[members[0]] = nextGroup++;
                continue;
            }

            // 组内邻接表
            std::unordered_set<std::uint32_t> memberSet(members.begin(), members.end());
            std::unordered_map<std::uint32_t, std::vector<std::uint32_t>> inGroup;
            for (std::uint32_t c : members)
                for (const auto& [nb, w] : adj[c])
                    if (memberSet.count(nb)) inGroup[c].push_back(nb);

            // BFS 拆连通分量（seenStamp 用 g+1 当戳，天然免清零）
            std::uint32_t compCount = 0;
            for (std::uint32_t root : members) {
                if (seenStamp[root] == g + 1) continue;
                ++compCount;
                if (compCount > 1) ++out.splitFixups;
                stack.clear();
                stack.push_back(root);
                seenStamp[root] = g + 1;
                while (!stack.empty()) {
                    const std::uint32_t c = stack.back();
                    stack.pop_back();
                    finalGroup[c] = nextGroup;
                    auto it = inGroup.find(c);
                    if (it == inGroup.end()) continue;
                    for (std::uint32_t nb : it->second)
                        if (seenStamp[nb] != g + 1) { seenStamp[nb] = g + 1; stack.push_back(nb); }
                }
                ++nextGroup;
            }
        }
    }
    groupCount = nextGroup;
    if (groupCount == 0) {
        outError = "grouping: produced zero groups";
        return false;
    }

    // ---- 统计 + 输出 ----
    out.clusterGroup = std::move(finalGroup);
    out.groupCount = groupCount;
    std::vector<std::uint32_t> groupSize(groupCount, 0);
    for (std::uint32_t g : out.clusterGroup) ++groupSize[g];
    out.maxGroupSize = *std::max_element(groupSize.begin(), groupSize.end());
    return true;
}

std::uint32_t weldPositions(const std::vector<MeshVertex>& vertices,
                            std::vector<std::uint32_t>& outCanon) {
    outCanon.clear();
    const std::size_t vertexCount = vertices.size();
    if (vertexCount == 0) return 0;
    outCanon.resize(vertexCount);
    std::vector<std::uint32_t> order(vertexCount);
    std::iota(order.begin(), order.end(), 0u);
    std::sort(order.begin(), order.end(), [&vertices](std::uint32_t a, std::uint32_t b) {
        for (int k = 0; k < 3; ++k)
            if (vertices[a].pos[k] != vertices[b].pos[k])
                return vertices[a].pos[k] < vertices[b].pos[k];
        return a < b;
    });
    std::uint32_t canonId = 0;
    outCanon[order[0]] = 0;
    for (std::size_t i = 1; i < vertexCount; ++i) {
        const float* a = vertices[order[i - 1]].pos;
        const float* b = vertices[order[i]].pos;
        if (b[0] != a[0] || b[1] != a[1] || b[2] != a[2]) ++canonId;
        outCanon[order[i]] = canonId;
    }
    return canonId + 1;
}

} // namespace nl::core
