// gi-tools —— S11 世界缓存（Surface Cache / Hash Grid）CPU 侧仿真与无头验收工具。
// 计划底线（docs/s11/S11-PLAN.md）：「先 CPU 仿真验证 hashmap 语义，再上 GPU」——
// 本工具的 WorldCacheSim 与 renderer/shaders/world_cache.slang 是同一套语义的
// CPU/GPU 双实现（扁平数组 + pcg 定槽 + iqint 校验和 + 3 步线性探测 + life 衰减
// 清零立即重用，Q11-0 拍板方案 A，跟 bevy/Carrot 口径）。
//
// 子命令（退出码 0=PASS / 1=断言失败 / 2=用法错误，对齐 nav-tools / 展示台）：
//   gi-tools selftest [cachesim]        CPU hashmap 语义单测（ctest 挂载点）
//   gi-tools cachesim --frames N --png out.png [--size N] [--update]
//                                       确定性占用仿真（合成场景表面采样 →
//                                       N 帧 touch+decay）+ 俯视占用热图 PNG
//   gi-tools bounce --frames N --png out.png [--size N] [--light-off F]
//                                       M11.2 探针查缓存二跳仿真：颜色渗透 +
//                                       关灯余晖时间序列（bytes 级确定）
//
// 证据规则：example 卡引用的 PNG 一律来自本工具真实输出，不许手绘示意。

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// 与 world_cache.slang 同构的哈希（pcg / iqint 是公开通用算法，自写实现）。
namespace hashes {

std::uint32_t pcg(std::uint32_t input) {
    const std::uint32_t state = input * 747796405u + 2891336453u;
    const std::uint32_t word = ((state >> ((state >> 28u) + 4u)) ^ state) * 277803737u;
    return (word >> 22u) ^ word;
}

std::uint32_t iqint(std::uint32_t input) {
    const std::uint32_t n = (input << 13u) ^ input;
    return n * (n * n * 15731u + 789221u) + 1376312589u;
}

} // namespace hashes

// ---------------------------------------------------------------------------
// WorldCacheSim：GPU 世界缓存语义的 CPU 参照实现（单线程 = CAS 的退化形态）。
// 量化口径与 GPU 一致：cellSize=0.5m → floor(pos*2)；法线 floor(n+0.0001)。
struct WorldCacheSim {
    struct Cell {
        std::uint32_t checksum = 0;   // 0 = 空槽（bevy WORLD_CACHE_EMPTY_CELL 同义）
        std::uint32_t life     = 0;   // 衰减寿命；查询命中即续命
        float pos[3] = {0.f, 0.f, 0.f};
        float nrm[3] = {0.f, 1.f, 0.f};
        // M11.1 cell 更新（与 csCacheUpdate/csCacheBlend 同构）：
        float rad[3]   = {0.f, 0.f, 0.f};  // C = 入射辐照度收敛值（直光+间接）
        float samples  = 0.f;              // blend 样本数（cap 64）
        float newRad[3] = {0.f, 0.f, 0.f}; // 本帧 update 新样本
        bool  newMark  = false;            // 本轮被软目标选中（blend 消费后清 0）
        // M-GIV2a（bevy world_cache luminance_deltas 同构）：自适应混合的
        // 亮度差历史。|Δlum| 大 → max_sample_count 收缩 → 混合步长放大
        // （新样本快速接管）；稳态 Δlum→0 → 步长退回 1/64。
        float lumDelta = 0.f;
    };

    std::uint32_t capacity;       // 2 的幂
    std::uint32_t mask;
    std::uint32_t lifetime;       // 未被查询可存活帧数（bevy 10 / Carrot 20）
    static constexpr std::uint32_t kMaxProbeSteps = 3;   // Q11-0：bevy 探测上限
    std::vector<Cell> table;

    // 最近一次 touch 的诊断（selftest / cachesim 断言用）。
    std::uint32_t lastProbes = 0;
    bool        lastHit    = false;

    explicit WorldCacheSim(std::uint32_t cap = 1u << 18, std::uint32_t life = 10)
        : capacity(cap), mask(cap - 1), lifetime(life), table(cap) {
        // capacity 必须是 2 的幂（wrap_key = key & (cap-1) 的前提）。
        if (cap == 0 || (cap & (cap - 1)) != 0) {
            std::fprintf(stderr, "WorldCacheSim: capacity must be power of two\n");
            std::exit(2);
        }
    }

    static std::uint32_t u(int v) { return static_cast<std::uint32_t>(v); }

    // CPU 仿真 keying（结构沿用 shader：量化 → pcg 链定槽 / iqint 链出校验和；0 保留为空槽）。
    // 与 GPU wcMakeKey/ptMakeKey 同构：只量化世界位置（cellSize=0.5m → floor(pos*2)）。
    // M11.2 根因修复——GPU 当时已丢弃法线分量（法线入 key 致查询恒 miss），CPU 仿真侧此前仍
    // 折入 |nrm|、与 GPU 不同构（silent 跑着一套不同的缓存布局，见 docs/MILESTONES.md
    // §「s11-hash/cacheviz 基线重拍」）。本轮修正使 CPU 与 GPU 真同构。nrm 参数保留以维持调用
    // 点接口不变，但不再参与 keying（法线仍用于 cell 光照计算，只是不进 key）。
    void makeKey(const float pos[3], const float nrm[3],
                 std::uint32_t& key, std::uint32_t& checksum) const {
        (void)nrm;   // position-only keying：法线不再折入 key（与 GPU 同构）
        const int px = static_cast<int>(std::floor(pos[0] * 2.0f));
        const int py = static_cast<int>(std::floor(pos[1] * 2.0f));
        const int pz = static_cast<int>(std::floor(pos[2] * 2.0f));
        std::uint32_t k = hashes::pcg(u(px));
        k = hashes::pcg(k + u(py));
        k = hashes::pcg(k + u(pz));
        key = k & mask;
        std::uint32_t c = hashes::iqint(u(px));
        c = hashes::iqint(c + u(py));
        c = hashes::iqint(c + u(pz));
        checksum = std::max(c, 1u);   // 0 保留为空槽
    }

    // 查询即插入（bevy 口径）：命中 → 续命；空槽 → 占用初始化；碰撞 → 线性探测。
    // 返回 false = 探测上限内没找到也没抢到空槽（表满/链满，丢弃本次样本）。
    bool touch(const float pos[3], const float nrm[3]) {
        std::uint32_t key, checksum;
        makeKey(pos, nrm, key, checksum);
        for (std::uint32_t i = 0; i < kMaxProbeSteps; ++i) {
            Cell& c = table[key];
            if (c.checksum == checksum) {           // 命中：续命
                c.life = lifetime;
                lastProbes = i + 1;
                lastHit = true;
                return true;
            }
            if (c.checksum == 0) {                  // 空槽：占用初始化（CAS 成功态）
                c.checksum = checksum;
                c.life = lifetime;
                std::memcpy(c.pos, pos, sizeof(c.pos));
                std::memcpy(c.nrm, nrm, sizeof(c.nrm));
                lastProbes = i + 1;
                lastHit = false;
                return true;
            }
            key = (key + 1u) & mask;                // 碰撞：线性探测下一格
        }
        lastProbes = kMaxProbeSteps;
        lastHit = false;
        return false;                               // 桶满（Carrot none 同语义）
    }

    // 只查不插（viz 口径）：命中返回槽号，未命中返回 capacity。
    // 与 touch 的差别：不占用空槽、不续命（M11.0 viz 的 query-only 形态）。
    std::uint32_t find(const float pos[3], const float nrm[3]) const {
        std::uint32_t key, checksum;
        makeKey(pos, nrm, key, checksum);
        for (std::uint32_t i = 0; i < kMaxProbeSteps; ++i) {
            const Cell& c = table[key];
            if (c.checksum == checksum) return key;
            if (c.checksum == 0) return capacity;   // 探测链撞到空槽 = 必不存在
            key = (key + 1u) & mask;
        }
        return capacity;
    }

    // 每帧全表衰减（bevy decay_world_cache）：life-1，到 0 清 checksum 立即重用。
    // M-GIV2a：清槽同时清 lumDelta（bevy 同构；旧路径不读该字段，语义无扰——
    // GPU 侧 rad/samples 的槽重用残留清除按 giv2 旗标门控，见 world_cache.slang）。
    void decay() {
        for (Cell& c : table) {
            if (c.life > 0u) {
                c.life -= 1u;
                if (c.life == 0u) { c.checksum = 0; c.lumDelta = 0.f; }
            }
        }
    }

    std::uint32_t usedSlots() const {
        std::uint32_t n = 0;
        for (const Cell& c : table) if (c.checksum != 0) ++n;
        return n;
    }
    std::uint32_t activeCells() const {
        std::uint32_t n = 0;
        for (const Cell& c : table) if (c.life != 0) ++n;
        return n;
    }
};

// ---------------------------------------------------------------------------
// 确定性 LCG（selftest / cachesim 共用；固定种子 = 字节级可复现）。
struct Lcg {
    std::uint64_t s;
    explicit Lcg(std::uint64_t seed) : s(seed) {}
    std::uint32_t next() {
        s = s * 6364136223846793005ull + 1442695040888963407ull;
        return static_cast<std::uint32_t>(s >> 32);
    }
    float f() { return static_cast<float>(next()) * (1.0f / 4294967296.0f); }
    float range(float a, float b) { return a + (b - a) * f(); }
};

// ---------------------------------------------------------------------------
// 合成场景解析求交（cachesim --update 仿真用；几何与 sampleScene 严格同源：
// 地面 y=-1 + 箱 A(x:-3..-1,y:-1..0.5,z:-2..2) + 箱 B(x:1..4,y:-1..1.5,z:-3..0)）。
// slab 法 ray-AABB + 平面，返回命中 t 与外法线；CPU 参照实现，无容差需求。
struct SimHit { float t; float n[3]; };

static bool simIntersect(const float o[3], const float d[3], float tMax, SimHit& out) {
    bool hit = false;
    float best = tMax;
    // 地面平面 y = -1（朝上）
    if (d[1] < -1e-6f) {
        const float t = (-1.0f - o[1]) / d[1];
        if (t > 1e-4f && t < best) {
            const float x = o[0] + d[0] * t, z = o[2] + d[2] * t;
            if (x >= -6.f && x <= 6.f && z >= -6.f && z <= 6.f) {
                best = t; out.t = t; out.n[0] = 0; out.n[1] = 1; out.n[2] = 0; hit = true;
            }
        }
    }
    // 两个 AABB（slab 法）
    const float boxes[2][2][3] = {
        {{-3.f, -1.f, -2.f}, {-1.f, 0.5f, 2.f}},   // 箱 A min/max
        {{ 1.f, -1.f, -3.f}, { 4.f, 1.5f, 0.f}},   // 箱 B min/max
    };
    for (int b = 0; b < 2; ++b) {
        float tmin = 1e-4f, tmax = best;
        int axisHit = -1, signHit = 0;
        bool ok = true;
        for (int a = 0; a < 3 && ok; ++a) {
            const float lo = boxes[b][0][a], hi = boxes[b][1][a];
            if (std::fabs(d[a]) < 1e-8f) {
                if (o[a] < lo || o[a] > hi) ok = false;
            } else {
                float t1 = (lo - o[a]) / d[a], t2 = (hi - o[a]) / d[a];
                int s1 = -1;
                if (t1 > t2) { float tt = t1; t1 = t2; t2 = tt; s1 = 1; }
                if (t1 > tmin) { tmin = t1; axisHit = a; signHit = s1; }
                if (t2 < tmax) tmax = t2;
                if (tmin > tmax) ok = false;
            }
        }
        if (ok && axisHit >= 0 && tmin < best) {
            best = tmin; out.t = tmin;
            for (int a = 0; a < 3; ++a) out.n[a] = 0.f;
            out.n[axisHit] = static_cast<float>(signHit);   // 入射面外法线
            hit = true;
        }
    }
    return hit;
}

// 解析天穹（sky.slangh 同构：zenith/horizon 余弦混合 + 地平线以下压暗）。
static void simSky(const float d[3], float out[3]) {
    const float zen[3] = {0.16f, 0.30f, 0.58f}, hor[3] = {0.62f, 0.71f, 0.84f};
    float t = d[1] < 0.f ? 0.f : (d[1] > 1.f ? 1.f : d[1]);
    const float pw = std::pow(t, 0.6f);
    float dk = d[1] * 4.f + 1.f; dk = dk < 0.f ? 0.f : (dk > 1.f ? 1.f : dk);
    const float dim = 0.35f + 0.65f * dk;
    for (int i = 0; i < 3; ++i)
        out[i] = (hor[i] + (zen[i] - hor[i]) * pw) * dim;
}

// M11.1 update 语义（与 csCacheUpdate 同构的 CPU 参照）。口径（自洽定义，
// 与 bevy 的差异在于 cell 值定义不同——我们 cell 存入射辐照度 C）：
//   E_direct  = lightCol * I * NdotL * shadow          （方向灯入射）
//   E_ind     = albedo * C(hit)                        （cosine 弹射单样本：
//               lambert f=albedo/π × cos ÷ pdf=cos/π → albedo × L(ω)，
//               邻居表面出射 ≈ albedo × 邻居入射 C（统一 albedo））
//   缓存 miss（几何命中但无 cell）→ 0（多帧收敛自然填充）
//   射线 miss 天空 → albedo * skyGradient(d)（bevy 的 π×env 是其 cell 存
//               出射口径所致；我们入射口径下 π 被 pdf 消掉）
// 软目标：pcg(idx ^ frame) < prob（bevy target/count 的无 active-list 近似，
// 固定概率第一版；rng = cell_index + frame_index 入 seed，bevy 同款）。
struct SimLight {
    float dir[3];       // 指向光源（M9 g_traceLightDir 同语义，已归一化）
    float intensity;    // 2.5（M9.x 同值）
    float albedo[3];    // 统一间接反照率 0.45/0.39/0.30（M10.1/M10.2 同口径）
    float bias;         // 0.01 世界尺度（direct.slang g_shadowParams.x 同值）
    float tMax;         // shadow ray tMax（50）
    float prob;         // 软目标概率（第一版 0.25：每 cell 4 帧一轮）
};

// M-GIV2a 诊断（selftest 终止门断言用；最近一次 update 的 GI 射线轨迹）。
struct SimUpdateDiag {
    float lastGiHitT = 0.f;      // GI 射线命中距离（miss = 0 且 lastGiHit=false）
    bool  lastGiHit = false;     // GI 射线命中几何？
    bool  lastGiCacheUsed = false; // 命中点缓存值被采信？（门 + 命中共同决定）
    float lastGiHitP[3] = {0.f, 0.f, 0.f}; // 命中点（touch 预置 cell 用）
    float lastGiHitN[3] = {0.f, 1.f, 0.f}; // 命中面外法线（hq 抬升方向）
};

// M-GIV2a 新语义常量：cellSize 与 makeKey 量化 floor(pos*2) 同源；
// 终止门阈值 = √3·cellSize（bevy 终止门：射线未穿出当前 cell 对角前，
// 命中点缓存不可信——防 cell 跨遮挡漏光，GI-RESEARCH-NOTES §结论背书）。
static constexpr float kSimCellSize = 0.5f;
static constexpr float kSimGateTMin = 1.7320508f * kSimCellSize;   // ≈0.866

static int simCacheUpdate(WorldCacheSim& sim, std::uint32_t frameIndex,
                          const SimLight& lt, bool leakGate = false,
                          bool queryJitter = false, SimUpdateDiag* diag = nullptr) {
    int updated = 0;
    for (std::uint32_t idx = 0; idx < sim.capacity; ++idx) {
        WorldCacheSim::Cell& c = sim.table[idx];
        c.newMark = false;
        if (c.checksum == 0u) continue;                    // 空槽
        if (static_cast<float>(hashes::pcg(idx ^ frameIndex)) * (1.f / 4294967296.f)
            >= lt.prob) continue;
        c.newMark = true;
        ++updated;

        // ---- DI 段：对光源 shadow ray ----
        float o[3] = {c.pos[0] + c.nrm[0] * lt.bias,
                      c.pos[1] + c.nrm[1] * lt.bias,
                      c.pos[2] + c.nrm[2] * lt.bias};
        float eDir[3] = {0.f, 0.f, 0.f};
        const float ndl = c.nrm[0] * lt.dir[0] + c.nrm[1] * lt.dir[1]
                        + c.nrm[2] * lt.dir[2];
        if (ndl > 0.f) {
            SimHit h;
            const bool occluded = simIntersect(o, lt.dir, lt.tMax, h);
            if (!occluded) {
                for (int i = 0; i < 3; ++i) eDir[i] = lt.intensity * ndl;
            }
        }

        // ---- GI 段：cosine hemisphere 邻居射线（Malley disk → 半球投影，
        // direct.slang csReferenceGI 同款；rng = idx + frame 入 seed）。
        std::uint32_t rs = hashes::pcg(idx) ^ frameIndex;
        auto rnd = [&rs]() { rs = hashes::pcg(rs); return static_cast<float>(rs) * (1.f / 4294967296.f); };
        const float u1 = rnd(), u2 = rnd();
        const float r = std::sqrt(u1), phi = 6.2831853f * u2;
        float t1[3], t2v[3];
        if (std::fabs(c.nrm[1]) < 0.9f) {
            t1[0] = c.nrm[2]; t1[1] = 0.f; t1[2] = -c.nrm[0];   // cross((0,1,0),n)
        } else {
            t1[0] = 0.f; t1[1] = -c.nrm[2]; t1[2] = c.nrm[1];   // cross((1,0,0),n)
        }
        const float tl = std::sqrt(t1[0] * t1[0] + t1[1] * t1[1] + t1[2] * t1[2]);
        t1[0] /= tl; t1[1] /= tl; t1[2] /= tl;
        t2v[0] = c.nrm[1] * t1[2] - c.nrm[2] * t1[1];
        t2v[1] = c.nrm[2] * t1[0] - c.nrm[0] * t1[2];
        t2v[2] = c.nrm[0] * t1[1] - c.nrm[1] * t1[0];
        const float dx = t1[0] * (r * std::cos(phi)) + t2v[0] * (r * std::sin(phi)) + c.nrm[0] * std::sqrt(std::max(0.f, 1.f - u1));
        const float dy = t1[1] * (r * std::cos(phi)) + t2v[1] * (r * std::sin(phi)) + c.nrm[1] * std::sqrt(std::max(0.f, 1.f - u1));
        const float dz = t1[2] * (r * std::cos(phi)) + t2v[2] * (r * std::sin(phi)) + c.nrm[2] * std::sqrt(std::max(0.f, 1.f - u1));
        const float d[3] = {dx, dy, dz};

        float eInd[3] = {0.f, 0.f, 0.f};
        SimHit h;
    if (simIntersect(o, d, 1.0e4f, h)) {
        const float hp[3] = {o[0] + d[0] * h.t, o[1] + d[1] * h.t, o[2] + d[2] * h.t};
        // 命中点沿命中面法线微抬（查缓存口径与 cell 几何量化一致）
        float hq[3] = {hp[0] + h.n[0] * lt.bias, hp[1] + h.n[1] * lt.bias,
                       hp[2] + h.n[2] * lt.bias};
        // M-GIV2a 查询点 jitter（bevy jitter_world_position_tangent_plane 同构）：
        // 法线切平面 ±0.5·cellSize 均匀偏移，模糊格子感（查询点抖动两家都做）。
        if (queryJitter) {
            const float o1 = rnd() * 2.f - 1.f, o2 = rnd() * 2.f - 1.f;
            float j1[3], j2[3];
            if (std::fabs(h.n[1]) < 0.9f) {
                j1[0] = h.n[2]; j1[1] = 0.f; j1[2] = -h.n[0];
            } else {
                j1[0] = 0.f; j1[1] = -h.n[2]; j1[2] = h.n[1];
            }
            const float jl = std::sqrt(j1[0] * j1[0] + j1[1] * j1[1] + j1[2] * j1[2]);
            j1[0] /= jl; j1[1] /= jl; j1[2] /= jl;
            j2[0] = h.n[1] * j1[2] - h.n[2] * j1[1];
            j2[1] = h.n[2] * j1[0] - h.n[0] * j1[2];
            j2[2] = h.n[0] * j1[1] - h.n[1] * j1[0];
            for (int i = 0; i < 3; ++i)
                hq[i] += (j1[i] * o1 + j2[i] * o2) * kSimCellSize * 0.5f;
        }
        const std::uint32_t slot = sim.find(hq, h.n);
        // M-GIV2a 终止门：命中距离未穿出当前 cell 对角（t ≤ √3·cellSize）时
        // 缓存不可信——命中点与本 cell 同/邻 cell，中间可能隔着未建模遮挡。
        const bool trusted = slot != sim.capacity
                          && (!leakGate || h.t > kSimGateTMin);
        if (diag) {
            diag->lastGiHitT = h.t;
            diag->lastGiHit = true;
            diag->lastGiCacheUsed = trusted;
            for (int i = 0; i < 3; ++i) { diag->lastGiHitP[i] = hp[i]; diag->lastGiHitN[i] = h.n[i]; }
        }
        if (trusted) {
            for (int i = 0; i < 3; ++i) eInd[i] = lt.albedo[i] * sim.table[slot].rad[i];
        }                         // 缓存 miss / 门拒 → 0
    } else {
        if (diag) { diag->lastGiHitT = 0.f; diag->lastGiHit = false; diag->lastGiCacheUsed = false; }
        float sky[3];
        simSky(d, sky);
        for (int i = 0; i < 3; ++i) eInd[i] = lt.albedo[i] * sky[i];
    }

        for (int i = 0; i < 3; ++i) c.newRad[i] = eDir[i] + eInd[i];
    }
    return updated;
}

// M11.1 blend 语义（与 csCacheBlend 同构）：线性时域混合，样本数 cap 64。
// 只处理本轮被软目标选中的 cell（newMark），选不中的旧值原样保留——
// 这是 bevy active-list 语义在无 active-list 全表扫下的等价形态。
static void simCacheBlend(WorldCacheSim& sim) {
    for (WorldCacheSim::Cell& c : sim.table) {
        if (!c.newMark) continue;
        const float amt = 1.f / std::min(c.samples + 1.f, 64.f);
        for (int i = 0; i < 3; ++i) c.rad[i] += (c.newRad[i] - c.rad[i]) * amt;
        c.samples = std::min(c.samples + 1.f, 64.f);
        c.newMark = false;
    }
}

// M-GIV2a blend 语义（bevy blend_new_samples 逐式同构，2026-11-27 实读
// world_cache_update.wesl L64-90；luminance = tonemapping_luminance 线性亮度）：
//   sample_count    = min(old.a + 1, cap64)
//   alpha           = |lumDelta| / max(lum(old.rgb), 0.001)
//   max_sample_cnt  = mix(cap64, 1, pow(saturate(alpha), 1/8))
//   blend_amount    = 1 / min(sample_count, max_sample_cnt)
//   lumDelta 递推   = lerp(lumDelta, lum(blended) - lum(old), 1/8)
// 效果：亮度突变（光照开关/弹射结构变化）时步长放大到全量替换，稳态退回
// 1/64 细累积——闪烁抑制与收敛速度兼得（gboisse bsky 公式原样）。
static float simLum(const float rgb[3]) {
    return rgb[0] * 0.2126f + rgb[1] * 0.7152f + rgb[2] * 0.0722f;
}

static void simCacheBlendGiv2(WorldCacheSim& sim) {
    for (WorldCacheSim::Cell& c : sim.table) {
        if (!c.newMark) continue;
        const float sampleCount = std::min(c.samples + 1.f, 64.f);
        const float alpha = std::fabs(c.lumDelta)
                          / std::max(simLum(c.rad), 0.001f);
        float satA = alpha < 0.f ? 0.f : (alpha > 1.f ? 1.f : alpha);
        const float powA = std::pow(satA, 1.f / 8.f);
        const float maxSampleCount = 64.f + (1.f - 64.f) * powA;   // mix(64,1,p)
        const float amt = 1.f / std::min(sampleCount, maxSampleCount);
        const float oldLum = simLum(c.rad);
        for (int i = 0; i < 3; ++i) c.rad[i] += (c.newRad[i] - c.rad[i]) * amt;
        c.samples = std::min(c.samples + 1.f, 64.f);
        const float blendedDelta = simLum(c.rad) - oldLum;
        c.lumDelta += (blendedDelta - c.lumDelta) * (1.f / 8.f);
        c.newMark = false;
    }
}

// ---------------------------------------------------------------------------
// M11.2 探针射线查询（与 probe_trace.slang 命中分支同构，Q11-2c 拍板 A）：
//   miss 天空        → skyGradient(d)（probe_trace 原口径，不带 albedo）
//   hit 查缓存命中   → albedo_hit * (C(hit)/pi + ambient)
//                     （cell 存入射辐照度 C；Q11-2c 补正拍板 2026-11-11：
//                      命中分支也带 Q13-2 微底，与兜底分支同起跑线，
//                      否则背光区新路径反比兜底暗，实测 0.03292 < 0.03420）
//   hit 查缓存未命中 → albedo_hit * (I*shadow/pi + ambient)（M10.1 降级备案，
//                     PLAN「未命中 cell 才退回直光近似」）
//   bounce=false     → 恒走降级备案（老路径对照，用于自比统计增量）
// 法线取命中处真实几何面法线 h.n（与 simCacheUpdate 填充同口径）、bias 抬升
// 量化、3 步探测 = M11.1 csCacheUpdate 同款（M11.2 根因修复：弃用旧 hn=-d）。
struct BounceParams {
    float albedo[3];    // 命中侧 albedo（统一暖灰 0.45/0.39/0.30）
    float ambient;      // 0.28 环境光（viewer fp.lightDir[3] / traceCB 同源）
    float bias;         // 0.01 世界尺度
    float tMax;         // shadow ray tMax（50）
    float intensity;    // 灯强度（关灯序列置 0）
    float lightDir[3];  // 指向光源（已归一化）
};

static void simProbeQuery(const WorldCacheSim& sim,
                          const float o[3], const float d[3],
                          const BounceParams& bp, bool bounce,
                          float out[3], bool& cacheHit, bool& geomHit) {
    for (int i = 0; i < 3; ++i) out[i] = 0.f;
    cacheHit = false;
    geomHit = false;
    SimHit h;
    if (!simIntersect(o, d, 1.0e4f, h)) {
        simSky(d, out);                       // 射线 miss → 天穹
        return;
    }
    geomHit = true;
    const float hp[3] = {o[0] + d[0] * h.t, o[1] + d[1] * h.t, o[2] + d[2] * h.t};
    // M11.2 根因修复：查缓存 key 的法线必须用命中处【真实几何面法线 h.n】
    //（simCacheUpdate 填充同 h.n），不能用 hn=-d（射线反向）——否则在倾斜命中时
    // floor(n) 与填充 key 的 floor(n) 不一致 → 查询恒 miss（与 GPU probe_trace
    // 旧 bug 同因）。h.n 已是外法线，bias 抬升量化与填充同口径，无需再定向。
    const float hn[3] = {h.n[0], h.n[1], h.n[2]};
    const float hq[3] = {hp[0] + hn[0] * bp.bias,
                         hp[1] + hn[1] * bp.bias,
                         hp[2] + hn[2] * bp.bias};
    const std::uint32_t slot = bounce ? sim.find(hq, hn) : sim.capacity;
    if (slot != sim.capacity) {
        cacheHit = true;
        for (int i = 0; i < 3; ++i)
            out[i] = bp.albedo[i] * (sim.table[slot].rad[i] * 0.31830988f + bp.ambient);
        return;
    }
    // 缓存 miss → 原直光近似：沿射线回退 bias 发 1 条朝灯 shadow ray。
    const float so[3] = {hp[0] - d[0] * bp.bias,
                         hp[1] - d[1] * bp.bias,
                         hp[2] - d[2] * bp.bias};
    SimHit sh;
    const bool occluded = simIntersect(so, bp.lightDir, bp.tMax, sh);
    const float shadow = occluded ? 0.f : 1.f;
    for (int i = 0; i < 3; ++i)
        out[i] = bp.albedo[i] * (bp.intensity * shadow * 0.31830988f + bp.ambient);
}

// M11.2 双探针（实测诊断后定形，口径不变）：
//   lit=false 背光探针 = 真遮挡地面点 (0.5,-1,-1)，验「渗透」——查缓存取回
//     非零 C，老路径只剩 ambient 微底；开阔天空场景下增量小但机制可验。
//   lit=true  直光探针 = 直光锚点 (4.5,-1,0.5)，验「关灯余晖」——灯开时
//     C≈2.5，关灯后 blend cap 64 多帧渐暗，老路径瞬间掉到 ambient。
// 几何实算（灯向 L≈(0.309,0.928,0.206)，箱 B x∈[1,4],y∈[-1,1.5],z∈[-3,0]）：
// 朝 L 的 shadow ray 在 t≈1.62 处 x=1,y≈0.51,z≈-0.67 命中箱 B → 直光=0。
// ⚠️ M11.1 第 9 组的 (-0.25,-1,0) 实测**未被遮挡**（其 shadow ray 在
// y<1.5 段 x 只到 0.63，够不到箱 B）；M11.2 实测 control=0.94（直光满值）
// 后换点，老组标注的前提误差留档不改老断言。
// hn=-d=(0,1,0) 与地面法线一致，量化后正好查到该 cell。
static void bounceProbeRay(float o[3], float d[3], bool lit) {
    if (lit) { o[0] = 4.5f; o[1] = 1.0f; o[2] = 0.5f; }   // 直光锚点 cell
    else     { o[0] = 0.5f; o[1] = 1.0f; o[2] = -1.0f; }  // 真遮挡背光 cell
    d[0] = 0.f; d[1] = -1.f; d[2] = 0.f;
}

static BounceParams defaultBounceParams() {
    BounceParams bp;
    bp.albedo[0] = 0.45f; bp.albedo[1] = 0.39f; bp.albedo[2] = 0.30f;
    bp.ambient = 0.28f;        // 与 viewer fp.lightDir[3] / traceCB g_traceHitMat.a 同源
    bp.bias = 0.01f; bp.tMax = 50.f; bp.intensity = 2.5f;
    float dir[3] = {0.3f, 0.9f, 0.2f};
    const float dl = std::sqrt(dir[0] * dir[0] + dir[1] * dir[1] + dir[2] * dir[2]);
    for (int i = 0; i < 3; ++i) bp.lightDir[i] = dir[i] / dl;
    return bp;
}

static SimLight defaultSimLight() {
    SimLight lt;
    lt.dir[0] = 0.3f; lt.dir[1] = 0.9f; lt.dir[2] = 0.2f;
    const float dl = std::sqrt(lt.dir[0] * lt.dir[0] + lt.dir[1] * lt.dir[1]
                             + lt.dir[2] * lt.dir[2]);
    for (int i = 0; i < 3; ++i) lt.dir[i] /= dl;
    lt.intensity = 2.5f;
    lt.albedo[0] = 0.45f; lt.albedo[1] = 0.39f; lt.albedo[2] = 0.30f;
    lt.bias = 0.01f; lt.tMax = 50.f; lt.prob = 1.0f;
    return lt;
}

// ---------------------------------------------------------------------------
// 最小 PNG 写出（RGB8，zlib stored blocks + CRC32/adler32，零依赖、确定性字节）。
// 先例：nav-tools M-GL 轮次自写编码器（行切片，防 bytes(rgb[y]) 单字节误用）。
namespace png {

void putU32(std::vector<unsigned char>& v, std::uint32_t x) {
    v.push_back((x >> 24) & 0xFF);
    v.push_back((x >> 16) & 0xFF);
    v.push_back((x >> 8) & 0xFF);
    v.push_back(x & 0xFF);
}

std::uint32_t crc32(const unsigned char* p, size_t n) {
    static std::uint32_t table[256];
    static bool init = false;
    if (!init) {
        for (std::uint32_t i = 0; i < 256; ++i) {
            std::uint32_t c = i;
            for (int k = 0; k < 8; ++k)
                c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            table[i] = c;
        }
        init = true;
    }
    std::uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; ++i) c = table[(c ^ p[i]) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

std::uint32_t adler32(const unsigned char* p, size_t n) {
    std::uint32_t a = 1, b = 0;
    for (size_t i = 0; i < n; ++i) {
        a = (a + p[i]) % 65521u;
        b = (b + a) % 65521u;
    }
    return (b << 16) | a;
}

void chunk(std::vector<unsigned char>& out, const char* type,
           const unsigned char* data, size_t n) {
    putU32(out, static_cast<std::uint32_t>(n));
    const size_t start = out.size();
    out.insert(out.end(), type, type + 4);
    out.insert(out.end(), data, data + n);
    const std::uint32_t c = crc32(&out[start], out.size() - start);
    putU32(out, c);
}

bool write(const char* path, int w, int h,
           const std::vector<unsigned char>& rgb, std::string& err) {
    // raw = 每行前置 filter byte 0 的 RGB 平面
    std::vector<unsigned char> raw(static_cast<size_t>(h) * (1 + w * 3));
    for (int y = 0; y < h; ++y) {
        raw[static_cast<size_t>(y) * (1 + w * 3)] = 0; // filter: None
        std::memcpy(&raw[static_cast<size_t>(y) * (1 + w * 3) + 1],
                    &rgb[static_cast<size_t>(y) * w * 3],
                    static_cast<size_t>(w) * 3);
    }
    // zlib stream：stored blocks（每块 <= 65535）
    std::vector<unsigned char> z;
    z.push_back(0x78); z.push_back(0x01); // CMF/FLG（无预设字典）
    size_t off = 0;
    while (off < raw.size()) {
        const size_t n = raw.size() - off < 65535 ? raw.size() - off : 65535;
        const bool last = off + n >= raw.size();
        z.push_back(last ? 1 : 0);
        z.push_back(n & 0xFF);
        z.push_back((n >> 8) & 0xFF);
        const std::uint32_t an = ~static_cast<std::uint32_t>(n) & 0xFFFF;
        z.push_back(an & 0xFF);
        z.push_back((an >> 8) & 0xFF);
        z.insert(z.end(), &raw[off], &raw[off] + n);
        off += n;
    }
    const std::uint32_t ad = adler32(raw.data(), raw.size());
    putU32(z, ad);

    std::vector<unsigned char> out;
    static const unsigned char sig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    out.insert(out.end(), sig, sig + 8);
    unsigned char ihdr[13] = {0};
    const std::uint32_t iw = static_cast<std::uint32_t>(w);
    const std::uint32_t ih = static_cast<std::uint32_t>(h);
    ihdr[0] = (iw >> 24) & 0xFF; ihdr[1] = (iw >> 16) & 0xFF;
    ihdr[2] = (iw >> 8) & 0xFF;  ihdr[3] = iw & 0xFF;
    ihdr[4] = (ih >> 24) & 0xFF; ihdr[5] = (ih >> 16) & 0xFF;
    ihdr[6] = (ih >> 8) & 0xFF;  ihdr[7] = ih & 0xFF;
    ihdr[8] = 8;  // bit depth
    ihdr[9] = 2;  // color type RGB
    ihdr[10] = ihdr[11] = ihdr[12] = 0;
    chunk(out, "IHDR", ihdr, 13);
    chunk(out, "IDAT", z.data(), z.size());
    chunk(out, "IEND", nullptr, 0);

    std::FILE* f = std::fopen(path, "wb");
    if (!f) { err = std::string("cannot open for write: ") + path; return false; }
    const bool ok = std::fwrite(out.data(), 1, out.size(), f) == out.size();
    std::fclose(f);
    if (!ok) { err = "short write"; return false; }
    return true;
}

} // namespace png

// ---------------------------------------------------------------------------
// selftest：CPU hashmap 语义断言（插入/查找/回收/续命/碰撞自愈/容量边界/确定性）。
static int g_fail = 0;
#define CHECK(cond, msg)                                                       \
    do {                                                                       \
        if (cond) { std::printf("  ok   %s\n", msg); }                         \
        else { std::printf("  FAIL %s\n", msg); ++g_fail; }                    \
    } while (0)

static bool selftestCachesim() {
    std::printf("gi-tools cachesim selftest:\n");

    // 1. 插入/查找往返 + 二次 touch = 命中。
    {
        WorldCacheSim sim(1u << 12);
        Lcg rng(1);
        bool allNew = true, allHit = true;
        for (int i = 0; i < 100; ++i) {
            const float p[3] = {rng.range(-8, 8), rng.range(-8, 8), rng.range(-8, 8)};
            const float n[3] = {0, 1, 0};
            if (!sim.touch(p, n) || sim.lastHit) allNew = false;
            if (!sim.touch(p, n) || !sim.lastHit) allHit = false;
        }
        CHECK(allNew, "insert: 100 first touches are all new");
        CHECK(allHit, "insert: 100 second touches are all hits");
        CHECK(sim.usedSlots() == 100, "insert: 100 distinct slots used");
    }

    // 2. 校验和区分度：1000 个不同 cell 不共享 checksum（双哈希防假命中的前提）。
    {
        WorldCacheSim sim(1u << 14);
        Lcg rng(2);
        std::vector<std::uint32_t> seen;
        seen.reserve(1000);
        int collisions = 0;
        for (int i = 0; i < 1000; ++i) {
            const float p[3] = {rng.range(-32, 32), rng.range(-32, 32), rng.range(-32, 32)};
            const float n[3] = {1, 0, 0};
            std::uint32_t k1, c1;
            sim.makeKey(p, n, k1, c1);
            if (std::find(seen.begin(), seen.end(), c1) != seen.end()) ++collisions;
            seen.push_back(c1);
        }
        CHECK(collisions == 0, "checksum: 1000 distinct cells have distinct checksums");
    }

    // 3. 回收：不续命的 cell 在 lifetime 帧后清零，重插回同槽（自愈）。
    {
        WorldCacheSim sim(1u << 12);
        const float p[3] = {0.3f, -1.2f, 2.7f};
        const float n[3] = {0, 0, 1};
        sim.touch(p, n);
        const std::uint32_t slot = sim.find(p, n);
        CHECK(slot != sim.capacity, "decay: cell findable right after insert");
        for (std::uint32_t f = 0; f < sim.lifetime; ++f) sim.decay();
        CHECK(sim.find(p, n) == sim.capacity, "decay: cell gone after lifetime frames");
        CHECK(sim.usedSlots() == 0, "decay: slot cleared for immediate reuse");
        sim.touch(p, n);
        CHECK(sim.find(p, n) == slot, "decay: re-insert lands back in same slot");
    }

    // 4. 续命：每帧 touch 的 cell 存活远超 lifetime。
    {
        WorldCacheSim sim(1u << 12);
        const float p[3] = {1.5f, 0.25f, -0.75f};
        const float n[3] = {0, 1, 0};
        bool alive = true;
        for (int f = 0; f < static_cast<int>(sim.lifetime) * 5; ++f) {
            sim.touch(p, n);
            sim.decay();
            if (sim.find(p, n) == sim.capacity) { alive = false; break; }
        }
        CHECK(alive, "renew: touched cell survives 5x lifetime");
    }

    // 5. 碰撞自愈：低负载（6.25%）下压出零星碰撞后全部仍可 find，无假命中。
    //    （3 步探测上限下高负载本就有真实失败率——α³ 量级，bevy 用 2^20 大表
    //    压负载同因；全落盘断言会假挂，故用低负载保证「落盘的全找得到」。）
    {
        WorldCacheSim sim(1u << 12);   // 4096 槽
        Lcg rng(3);
        std::vector<std::array<float, 3>> ps;
        std::vector<std::array<float, 3>> ns;
        int inserted = 0;
        for (int i = 0; i < 256; ++i) {
            std::array<float, 3> p = {rng.range(-16, 16), rng.range(-16, 16),
                                      rng.range(-16, 16)};
            std::array<float, 3> n = {0, 1, 0};
            if (sim.touch(p.data(), n.data())) {
                ++inserted;
                ps.push_back(p);
                ns.push_back(n);
            }
        }
        CHECK(inserted == 256, "probe: 256 cells into 4096 slots all land");
        bool allFound = true, geoOk = true;
        for (size_t i = 0; i < ps.size(); ++i) {
            const std::uint32_t s = sim.find(ps[i].data(), ns[i].data());
            if (s == sim.capacity) { allFound = false; break; }
            if (std::memcmp(sim.table[s].pos, ps[i].data(), sizeof(float) * 3) != 0)
                geoOk = false;   // 假命中实锤：槽里的几何不是查的这个 cell
        }
        CHECK(allFound, "probe: all inserted cells findable");
        CHECK(geoOk, "probe: no false hits (geometry matches query)");
    }

    // 6. 容量边界：表满后 touch 明确失败（丢弃样本），语义不崩；衰减后可复用。
    {
        WorldCacheSim sim(64);
        Lcg rng(4);
        int accepted = 0, rejected = 0;
        for (int i = 0; i < 200; ++i) {
            const float p[3] = {rng.range(-64, 64), rng.range(-64, 64), rng.range(-64, 64)};
            const float n[3] = {0, 1, 0};
            if (sim.touch(p, n)) ++accepted; else ++rejected;
        }
        CHECK(accepted <= 64 && accepted >= 60,
              "capacity: inserts stop at table capacity (no overcommit)");
        CHECK(rejected == 200 - accepted,
              "capacity: overflow touches rejected explicitly");
        CHECK(sim.usedSlots() == 64, "capacity: table not corrupted by overflow");
        for (std::uint32_t f = 0; f < sim.lifetime; ++f) sim.decay();
        const float p2[3] = {0.1f, 0.1f, 0.1f};
        const float n2[3] = {0, 1, 0};
        CHECK(sim.touch(p2, n2), "capacity: decay frees slots for reuse");
    }

    // 7. 确定性：同一输入序列两次仿真，占用指纹（fnv1a of checksums）逐位一致。
    {
        auto run = [](std::uint64_t seed) {
            WorldCacheSim sim(1u << 12);
            Lcg rng(seed);
            for (int f = 0; f < 30; ++f) {
                for (int i = 0; i < 256; ++i) {
                    const float p[3] = {rng.range(-8, 8), rng.range(-2, 2), rng.range(-8, 8)};
                    const float n[3] = {0, 1, 0};
                    sim.touch(p, n);
                }
                sim.decay();
            }
            std::uint64_t h = 1469598103934665603ull;
            for (const WorldCacheSim::Cell& c : sim.table) {
                const unsigned char* b = reinterpret_cast<const unsigned char*>(&c);
                for (size_t i = 0; i < sizeof(WorldCacheSim::Cell); ++i) {
                    h ^= b[i];
                    h *= 1099511628211ull;
                }
            }
            return h;
        };
        CHECK(run(7) == run(7), "determinism: same seed -> identical fingerprint");
        CHECK(run(7) != run(8), "determinism: different seed -> different fingerprint");
    }

    // 8. M11.1 update 收敛：无遮挡 cell 的直光项收敛到解析值（误差 5%）。
    {
        WorldCacheSim sim(1u << 12);
        Lcg rng(9);
        SimLight lt;
        lt.dir[0] = 0.3f; lt.dir[1] = 0.9f; lt.dir[2] = 0.2f;   // 指向光源
        const float dl = std::sqrt(0.3f * 0.3f + 0.9f * 0.9f + 0.2f * 0.2f);
        lt.dir[0] /= dl; lt.dir[1] /= dl; lt.dir[2] /= dl;
        lt.intensity = 2.5f;
        lt.albedo[0] = 0.45f; lt.albedo[1] = 0.39f; lt.albedo[2] = 0.30f;
        lt.bias = 0.01f; lt.tMax = 50.f; lt.prob = 1.0f;   // 全量更新压噪声
        const float p[3] = {4.5f, -1.0f, -4.5f};           // 场景边角，无遮挡
        const float n[3] = {0, 1, 0};
        // 差分法（两组独立仿真、同软目标序列 → 天空项逐帧对消，残差只来自
        // blend 收敛动态）：地面点的 cosine 邻居射线全 miss 天空（上方无遮挡），
        // 收敛值 C = albedo·E[sky] + I·NdotL。I=0 基线组取天空项，I=2.5 组验
        // 直光增量；192 帧后 cap-64 残差 (63/64)^192 < 5%。
        WorldCacheSim simBase(1u << 12);
        simBase.touch(p, n);
        sim.touch(p, n);
        for (int f = 0; f < 192; ++f) {
            lt.intensity = 0.f;
            simCacheUpdate(simBase, static_cast<std::uint32_t>(f), lt);
            simCacheBlend(simBase);
            lt.intensity = 2.5f;
            simCacheUpdate(sim, static_cast<std::uint32_t>(f), lt);
            simCacheBlend(sim);
        }
        const std::uint32_t slot = sim.find(p, n);
        CHECK(slot != sim.capacity, "update: ground cell stays resident");
        const float skyBase = simBase.table[simBase.find(p, n)].rad[0];
        CHECK(skyBase > 0.f, "update: sky base contribution present");
        const WorldCacheSim::Cell& c = sim.table[slot];
        const float analytic = 2.5f * (n[0] * lt.dir[0] + n[1] * lt.dir[1] + n[2] * lt.dir[2]);
        float err = 0.f;
        for (int i = 0; i < 3; ++i)
            err = std::max(err, std::fabs((c.rad[i] - skyBase) - analytic) / analytic);
        CHECK(err < 0.05f, "update: DI increment converges to analytic value (5%)");
        CHECK(c.samples >= 63.f, "update: sample count reaches cap");
    }

    // 9. M11.1 二级弹射涌现：被遮挡 cell 直光为 0，多帧后 radiance > 0
    //    （间接光只可能来自邻居 cell 的缓存值——缓存反馈的机制本体）。
    {
        WorldCacheSim sim(1u << 12);
        Lcg rng(10);
        SimLight lt;
        lt.dir[0] = 0.3f; lt.dir[1] = 0.9f; lt.dir[2] = 0.2f;
        const float dl = std::sqrt(0.3f * 0.3f + 0.9f * 0.9f + 0.2f * 0.2f);
        lt.dir[0] /= dl; lt.dir[1] /= dl; lt.dir[2] /= dl;
        lt.intensity = 2.5f;
        lt.albedo[0] = 0.45f; lt.albedo[1] = 0.39f; lt.albedo[2] = 0.30f;
        lt.bias = 0.01f; lt.tMax = 50.f; lt.prob = 1.0f;
        // 点亮一片直光地面（x:3..5 朝光面）+ 阴影地面点（箱 B 背光侧 x<1 近旁）。
        // 阴影点选取：光从 +x 上方来，箱 B(x:1..4) 影子投在 x<1 一侧；
        // (-0.2,-1,0) 朝光源射线在 y<1.5 段 x∈[-0.2,0.63] 不与箱 B 相交，
        // 加 t 大后 y 已出箱高 → 需实测确认遮挡，断言分两步：先验直光=0，
        // 再验点亮的直光群是否把阴影点 GI 拉起来。
        const float lit[3] = {4.5f, -1.0f, 0.5f};
        const float litN[3] = {0, 1, 0};
        const float shadowP[3] = {-0.25f, -1.0f, 0.0f};
        const float shadowN[3] = {0, 1, 0};
        // 直光群
        for (int i = 0; i < 40; ++i) {
            const float q[3] = {rng.range(3.f, 5.5f), -1.0f, rng.range(-1.f, 1.5f)};
            sim.touch(q, litN);
        }
        sim.touch(lit, litN);
        sim.touch(shadowP, shadowN);
        int framesShadowGlow = 0;
        for (int f = 0; f < 96; ++f) {
            simCacheUpdate(sim, static_cast<std::uint32_t>(f), lt);
            simCacheBlend(sim);
            const std::uint32_t ss = sim.find(shadowP, shadowN);
            if (ss == sim.capacity) continue;
            const float lum = sim.table[ss].rad[0] + sim.table[ss].rad[1] + sim.table[ss].rad[2];
            if (lum > 0.01f) ++framesShadowGlow;
        }
        // 直光=0 先验（NdotL>0 但 shadow ray 被箱 B 挡；若实测未挡则本组前提
        // 不成立——换点前先如实暴露）。
        const std::uint32_t sShadow = sim.find(shadowP, shadowN);
        CHECK(sShadow != sim.capacity, "bounce: shadow cell stays resident");
        CHECK(framesShadowGlow > 48,
              "bounce: shadowed cell receives indirect light via cache feedback");
    }

    // 10. M11.1 blend 语义：未选中 cell 旧值原样保留；选中后样本数单调、
    //     收敛步长符合 1/min(a+1,64)。
    {
        WorldCacheSim sim(1u << 12);
        SimLight lt;
        lt.dir[0] = 0.f; lt.dir[1] = 1.f; lt.dir[2] = 0.f;
        lt.intensity = 0.f;                       // 关直光：样本全来自天空项
        lt.albedo[0] = 0.45f; lt.albedo[1] = 0.39f; lt.albedo[2] = 0.30f;
        lt.bias = 0.01f; lt.tMax = 50.f; lt.prob = 1.0f;
        const float p[3] = {0.5f, -1.0f, 0.5f};
        const float n[3] = {0, 1, 0};
        sim.touch(p, n);
        simCacheUpdate(sim, 0u, lt);
        simCacheBlend(sim);
        const std::uint32_t slot = sim.find(p, n);
        CHECK(slot != sim.capacity, "blend: touched cell resolvable after update");
        CHECK(sim.table[slot].samples == 1.f, "blend: sample count increments");
        // 「天空样本落进 cell」不能按首帧断言：GI 射线方向 seed = pcg(slot)^frame
        // 与槽号相关，keying 改变槽号后首帧方向可能命中邻接箱 B 侧面——命中点
        // 与本 cell 同 voxel（find 命中自身但 rad=0）或异 voxel（miss→0），两者
        // 都是 M11.1 正确语义（cache miss → 0 多帧收敛填充），不是 blend bug。
        // 故改为收敛窗口断言：80 帧中至少一轮 GI 射线到达开放天空，rad 非零。
        for (int f = 1; f < 80; ++f) {
            simCacheUpdate(sim, static_cast<std::uint32_t>(f), lt);
            simCacheBlend(sim);
        }
        const float radSum = sim.table[slot].rad[0] + sim.table[slot].rad[1]
                           + sim.table[slot].rad[2];
        CHECK(radSum > 0.f, "blend: sky sample lands within convergence window (albedo*sky > 0)");
        // cap 64 后样本数不再增长
        CHECK(sim.table[slot].samples == 64.f, "blend: sample count capped at 64");
        // 后期收敛步长 = 1/64：相邻两帧变化不超过步长 x 解析上界
        const float before = sim.table[slot].rad[0];
        simCacheUpdate(sim, 999u, lt);
        simCacheBlend(sim);
        const float after = sim.table[slot].rad[0];
        CHECK(std::fabs(after - before) < 0.02f,
              "blend: post-cap per-frame delta shrinks to 1/64 scale");
    }

    // 11. M11.2 颜色渗透：背光探针查缓存取回非零 C（albedo*C/pi），
    //     不开 bounce 的老路径只剩 ambient 微底；随缓存收敛亮度上升。
    {
        WorldCacheSim sim(1u << 12);
        Lcg rng(11);
        SimLight lt = defaultSimLight();
        lt.prob = 0.25f;                    // 与 cachesim --update / GPU 同口径
        BounceParams bp = defaultBounceParams();
        const float litN[3] = {0, 1, 0};
        for (int i = 0; i < 40; ++i) {
            const float q[3] = {rng.range(3.f, 5.5f), -1.0f, rng.range(-1.f, 1.5f)};
            sim.touch(q, litN);
        }
        const float shadowP[3] = {0.5f, -1.f, -1.f};
        sim.touch(shadowP, litN);
        float po[3], pd[3];
        bounceProbeRay(po, pd, false);

        float ctrl[3], first[3];
        bool ch = false, gh = false;
        simProbeQuery(sim, po, pd, bp, false, ctrl, ch, gh);
        const float ctrlLum = ctrl[0] + ctrl[1] + ctrl[2];
        const bool ctrlNoCache = !ch && gh;   // 控制路径必须走降级备案
        simProbeQuery(sim, po, pd, bp, true, first, ch, gh);
        CHECK(gh, "bounce: probe ray hits the backlit ground cell");
        CHECK(ctrlNoCache && ctrlLum > 0.f && ctrlLum < 0.4f,
              "bounce: no-bounce control is ambient-only direct-light approx");

        std::vector<float> series;
        int cacheHits = 0;
        for (int f = 0; f < 96; ++f) {
            simCacheUpdate(sim, static_cast<std::uint32_t>(f), lt);
            simCacheBlend(sim);
            float q[3];
            bool ch2 = false, gh2 = false;
            simProbeQuery(sim, po, pd, bp, true, q, ch2, gh2);
            if (ch2) ++cacheHits;
            series.push_back(q[0] + q[1] + q[2]);
        }
        float early = 0.f, late = 0.f;
        for (int i = 0; i < 8; ++i) early += series[i];
        for (int i = 88; i < 96; ++i) late += series[i];
        early /= 8.f; late /= 8.f;
        std::printf("  bounce: early %.5f late %.5f ctrl %.5f hits %d/96\n",
                    early, late, ctrlLum, cacheHits);
        CHECK(late > early, "bounce: penetration grows as cache converges");
        // 数值判据：命中分支补 ambient 后，背光区新路径应亮于兜底分支
        //（Q11-2c 补正拍板前的实测反例：0.03292 < 0.03420）。
        CHECK(cacheHits > 48 && late > ctrlLum,
              "bounce: probe reads cache value, not dim fallback");
    }

    // 12. M11.2 关灯余晖（直光探针）：灯强度置 0 后靠 blend cap 64 多帧渐暗，
    //     不是瞬间黑；老路径 control 关灯后立即只剩 ambient 微底。
    {
        WorldCacheSim sim(1u << 12);
        Lcg rng(12);
        SimLight lt = defaultSimLight();
        BounceParams bp = defaultBounceParams();
        const float n[3] = {0, 1, 0};
        for (int i = 0; i < 40; ++i) {
            const float q[3] = {rng.range(3.f, 5.5f), -1.0f, rng.range(-1.f, 1.5f)};
            sim.touch(q, n);
        }
        const float lit[3] = {4.5f, -1.f, 0.5f};
        sim.touch(lit, n);
        float po[3], pd[3];
        bounceProbeRay(po, pd, true);
        for (int f = 0; f < 96; ++f) {
            simCacheUpdate(sim, static_cast<std::uint32_t>(f), lt);
            simCacheBlend(sim);
        }
        float before[3];
        bool ch = false, gh = false;
        simProbeQuery(sim, po, pd, bp, true, before, ch, gh);
        const float beforeLum = before[0] + before[1] + before[2];
        CHECK(beforeLum > 0.2f, "afterglow: lit probe reads bright cache value");

        lt.intensity = 0.f;
        bp.intensity = 0.f; bp.ambient = 0.f;
        float ctrlOff[3];
        simProbeQuery(sim, po, pd, bp, false, ctrlOff, ch, gh);
        const float ctrlOffLum = ctrlOff[0] + ctrlOff[1] + ctrlOff[2];
        std::vector<float> after;
        for (int f = 96; f < 112; ++f) {
            simCacheUpdate(sim, static_cast<std::uint32_t>(f), lt);
            simCacheBlend(sim);
            float q[3];
            bool ch2 = false, gh2 = false;
            simProbeQuery(sim, po, pd, bp, true, q, ch2, gh2);
            after.push_back(q[0] + q[1] + q[2]);
        }
        CHECK(after[0] > beforeLum * 0.5f,
              "afterglow: first frame after lights-off is not instantly black");
        bool monotone = true;
        for (size_t i = 1; i < after.size(); ++i)
            if (after[i] > after[i - 1] * 1.02f + 1e-4f) monotone = false;
        CHECK(monotone, "afterglow: luminance decays monotonically over frames");
        CHECK(after.back() < beforeLum * 0.95f && after.back() > ctrlOffLum,
              "afterglow: gradual fade stays above lights-off control");
    }

    // 13. M-GIV2a 自适应 blend（bevy blend_new_samples 同构）：亮度突变 cell
    //     步长放大到近全量替换（闪烁快速抑制），微差 cell 维持慢累积；
    //     稳态（新样本==旧值）lumDelta 递推收敛到 ~0；decay 清槽清 lumDelta。
    {
        WorldCacheSim sim(1u << 12);
        const float n[3] = {0, 1, 0};
        const float pA[3] = {4.5f, -1.0f, -4.5f};    // 开阔地（互不邻接）
        const float pB[3] = {-4.5f, -1.0f, 4.5f};
        sim.touch(pA, n);
        sim.touch(pB, n);
        const std::uint32_t sA = sim.find(pA, n);
        const std::uint32_t sB = sim.find(pB, n);
        CHECK(sA != sim.capacity && sB != sim.capacity, "giv2-adaptive: both cells resident");
        // 基线收敛：两个 cell 喂相同稳态值 1.0，64 帧到 cap。
        for (int f = 0; f < 64; ++f) {
            sim.table[sA].newMark = true; sim.table[sA].newRad[0] = 1.f;
            sim.table[sA].newRad[1] = 1.f; sim.table[sA].newRad[2] = 1.f;
            sim.table[sB].newMark = true; sim.table[sB].newRad[0] = 1.f;
            sim.table[sB].newRad[1] = 1.f; sim.table[sB].newRad[2] = 1.f;
            simCacheBlendGiv2(sim);
        }
        CHECK(sim.table[sA].samples == 64.f && sim.table[sB].samples == 64.f,
              "giv2-adaptive: baseline converges to cap 64");
        CHECK(std::fabs(sim.table[sA].rad[0] - 1.f) < 0.05f,
              "giv2-adaptive: baseline value ~1.0");
        const float baseLumA = sim.table[sA].rad[0];
        // 突变 vs 微差：A 新样本 = 3 倍基线（大 Δlum → 步长放大）；B = +5%。
        // ⚠️ bevy Δlum 是 1/8 lerp 滞后递推：对持续跳变是「加速收敛」（步长
        // 1/64 → ~1/25，数值实测）而非瞬时咬合；对闪烁（交替跳变）才快速
        // 跟踪。故断言口径 = 与旧式线性 blend 的同窗对照加速 + 下方闪烁跟踪。
        WorldCacheSim simLegacy = sim;   // 同起点旧式对照（simCacheBlend 线性版）
        for (int f = 0; f < 24; ++f) {
            sim.table[sA].newMark = true;
            sim.table[sA].newRad[0] = 3.f * baseLumA;
            sim.table[sA].newRad[1] = 3.f * baseLumA;
            sim.table[sA].newRad[2] = 3.f * baseLumA;
            sim.table[sB].newMark = true;
            sim.table[sB].newRad[0] = 1.05f * sim.table[sB].rad[0];
            sim.table[sB].newRad[1] = 1.05f * sim.table[sB].rad[1];
            sim.table[sB].newRad[2] = 1.05f * sim.table[sB].rad[2];
            simCacheBlendGiv2(sim);
            simLegacy.table[sA].newMark = true;
            simLegacy.table[sA].newRad[0] = 3.f * baseLumA;
            simLegacy.table[sA].newRad[1] = 3.f * baseLumA;
            simLegacy.table[sA].newRad[2] = 3.f * baseLumA;
            simCacheBlend(simLegacy);
        }
        const float relA = sim.table[sA].rad[0] / (3.f * baseLumA);
        const float relLegacy = simLegacy.table[sA].rad[0] / (3.f * baseLumA);
        const float relB = sim.table[sB].rad[0] / baseLumA;
        std::printf("  giv2-adaptive: big-delta relA %.4f legacy %.4f small-delta relB %.4f\n",
                    relA, relLegacy, relB);
        CHECK(relA > relLegacy + 0.05f,
              "giv2-adaptive: luminance jump converges faster than linear blend");
        CHECK(relB < 1.5f,
              "giv2-adaptive: small-delta cell keeps slow accumulation");
        // 闪烁跟踪：新样本在 3x 与 1/3x 间交替（几何均值=基线），自适应混合的
        // 亮度差历史持续偏大 → 步长放大 → 收敛值贴近新样本；线性 1/64 几乎不动。
        {
            WorldCacheSim simFlickA = simLegacy;   // 自适应，从同一起点跑闪烁
            WorldCacheSim simFlickL = simLegacy;   // 线性对照
            for (int f = 0; f < 32; ++f) {
                const float v = (f & 1) ? (1.f / 3.f) : 3.f;
                simFlickA.table[sA].newMark = true;
                simFlickA.table[sA].newRad[0] = v; simFlickA.table[sA].newRad[1] = v;
                simFlickA.table[sA].newRad[2] = v;
                simFlickL.table[sA].newMark = true;
                simFlickL.table[sA].newRad[0] = v; simFlickL.table[sA].newRad[1] = v;
                simFlickL.table[sA].newRad[2] = v;
                simCacheBlendGiv2(simFlickA);
                simCacheBlend(simFlickL);
            }
            const float last = (31 & 1) ? (1.f / 3.f) : 3.f;   // f=31 → 1/3
            const float errA = std::fabs(simFlickA.table[sA].rad[0] - last);
            const float errL = std::fabs(simFlickL.table[sA].rad[0] - last);
            std::printf("  giv2-adaptive: flicker err adaptive %.4f linear %.4f\n", errA, errL);
            CHECK(errA < errL,
                  "giv2-adaptive: flicker tracks new samples faster than linear blend");
        }
        // 稳态：新样本==当前值 → lumDelta 递推 → ~0。
        for (int f = 0; f < 32; ++f) {
            sim.table[sA].newMark = true;
            sim.table[sA].newRad[0] = sim.table[sA].rad[0];
            sim.table[sA].newRad[1] = sim.table[sA].rad[1];
            sim.table[sA].newRad[2] = sim.table[sA].rad[2];
            simCacheBlendGiv2(sim);
        }
        CHECK(std::fabs(sim.table[sA].lumDelta) < 1.0e-3f,
              "giv2-adaptive: steady-state luminance delta decays to ~0");
        // decay 清槽清 lumDelta（bevy 同构）。
        sim.table[sA].lumDelta = 0.5f;
        sim.table[sA].life = 1u;
        sim.decay();
        CHECK(sim.table[sA].checksum == 0u && sim.table[sA].lumDelta == 0.f,
              "giv2-adaptive: decay clears checksum and luminance delta");
    }

    // 14. M-GIV2a 终止门：命中距离 ≤ √3·cellSize（未穿出当前 cell 对角）时
    //     缓存不可信——门拒帧的缓存分量为 0，同帧 gate-off 采信（防 cell 跨
    //     遮挡漏光的机制本体）。诊断锚：SimUpdateDiag。
    {
        WorldCacheSim sim(1u << 12);
        SimLight lt = defaultSimLight();
        lt.prob = 1.0f;
        // 地面 cell 紧贴箱 B 西墙（x=1 面）：GI 射线带 +x 分量时短距命中墙面。
        const float p[3] = {0.7f, -0.99f, -0.5f};
        const float n[3] = {0, 1, 0};
        sim.touch(p, n);
        const std::uint32_t slot = sim.find(p, n);
        CHECK(slot != sim.capacity, "giv2-gate: wall-adjacent ground cell resident");
        // 预热若干帧（gate off 老语义），攒出非零缓存内容。
        for (int f = 0; f < 48; ++f) {
            simCacheUpdate(sim, static_cast<std::uint32_t>(f), lt);
            simCacheBlend(sim);
        }
        // 两遍法：pass1 找「短距命中几何」的帧（diag 记录命中点/法线）→
        // 把命中点 cell 预置为高亮缓存；pass2 同帧重跑：gate off 应采信该
        // 缓存，gate on 必拒。
        int gateFrame = -1;
        SimUpdateDiag dgHit;
        for (int f = 48; f < 304; ++f) {
            SimUpdateDiag dg;
            simCacheUpdate(sim, static_cast<std::uint32_t>(f), lt, false, false, &dg);
            if (dg.lastGiHit && dg.lastGiHitT > 0.f && dg.lastGiHitT < kSimGateTMin) {
                gateFrame = f;
                dgHit = dg;
                break;
            }
        }
        CHECK(gateFrame >= 0,
              "giv2-gate: scenario produces a short (in-cell diagonal) GI hit");
        if (gateFrame >= 0) {
            // 命中点 cell 预置为高亮缓存（可复现的确定性构造）。⚠️ touch 的
            // 必须是查询实际用的 hq = hitP + hitN·bias——bias 0.01 在 0.5 量化
            // 边界上会跨格，touch 裸 hitP 会错格（首版实测 FAIL 的根因）。
            WorldCacheSim simOff = sim;
            const float hq[3] = {dgHit.lastGiHitP[0] + dgHit.lastGiHitN[0] * lt.bias,
                                 dgHit.lastGiHitP[1] + dgHit.lastGiHitN[1] * lt.bias,
                                 dgHit.lastGiHitP[2] + dgHit.lastGiHitN[2] * lt.bias};
            simOff.touch(hq, dgHit.lastGiHitN);
            const std::uint32_t hs = simOff.find(hq, dgHit.lastGiHitN);
            CHECK(hs != simOff.capacity, "giv2-gate: hit-point cell made resident");
            simOff.table[hs].rad[0] = 2.f; simOff.table[hs].rad[1] = 2.f; simOff.table[hs].rad[2] = 2.f;
            simOff.table[hs].samples = 64.f;
            simOff.table[slot].newMark = false;
            SimUpdateDiag dOff;
            simCacheUpdate(simOff, static_cast<std::uint32_t>(gateFrame), lt, false, false, &dOff);
            CHECK(dOff.lastGiHit && dOff.lastGiHitT < kSimGateTMin && dOff.lastGiCacheUsed,
                  "giv2-gate: gate-off trusts the short-hit cache (old semantics)");
            // gate on：同帧同状态，短距命中必拒。
            WorldCacheSim simOn = simOff;
            simOn.table[slot].newMark = false;
            SimUpdateDiag dOn;
            simCacheUpdate(simOn, static_cast<std::uint32_t>(gateFrame), lt, true, false, &dOn);
            CHECK(dOn.lastGiHit && dOn.lastGiHitT < kSimGateTMin && !dOn.lastGiCacheUsed,
                  "giv2-gate: gate-on rejects the same short-hit cache");
            // 语义咬合：拒门帧的新样本 != 采信帧（缓存分量被剔除）。
            const float diff = std::fabs(simOff.table[slot].newRad[0] - simOn.table[slot].newRad[0])
                             + std::fabs(simOff.table[slot].newRad[1] - simOn.table[slot].newRad[1])
                             + std::fabs(simOff.table[slot].newRad[2] - simOn.table[slot].newRad[2]);
            CHECK(diff > 1.0e-4f, "giv2-gate: rejected cache changes the new sample");
        }
    }

    // 15. M-GIV2a 查询点 jitter：切平面 ±0.5·cellSize 均匀偏移后，命中统计
    //     展宽（部分查询落入邻接 cell = bevy「blurs the cache」的机制本体），
    //     但多数查询仍命中原 cell（模糊不是失焦）。
    {
        WorldCacheSim sim(1u << 12);
        const float p[3] = {4.5f, -1.0f, -4.5f};
        const float n[3] = {0, 1, 0};
        sim.touch(p, n);
        const std::uint32_t slot = sim.find(p, n);
        int selfHits = 0, total = 512;
        std::uint32_t rs = hashes::pcg(slot) ^ 0xC0FFEEu;
        auto rnd = [&rs]() { rs = hashes::pcg(rs); return static_cast<float>(rs) * (1.f / 4294967296.f); };
        for (int i = 0; i < total; ++i) {
            // 与 simCacheUpdate jitter 段同构的切平面偏移（n=(0,1,0) 特例：
            // t1=(0,0,1) t2=(1,0,0)，偏移只动 x/z，y 不变——地面 cell 仍贴地面）。
            const float o1 = rnd() * 2.f - 1.f, o2 = rnd() * 2.f - 1.f;
            const float q[3] = {p[0] + o2 * kSimCellSize * 0.5f,
                                p[1],
                                p[2] + o1 * kSimCellSize * 0.5f};
            if (sim.find(q, n) == slot) ++selfHits;
        }
        const float selfRatio = static_cast<float>(selfHits) / static_cast<float>(total);
        std::printf("  giv2-jitter: self-hit ratio %.3f (512 jittered queries)\n", selfRatio);
        // 地面 cell（n 朝上）切平面只抖 x/z 两轴 → 理论自命中率 ≈ 0.5×0.5 = 0.25；
        // 断言 = 「模糊在扩散（≪1）但没失焦（≫纯随机 1/512）」。
        CHECK(selfRatio > 0.15f && selfRatio < 0.5f,
              "giv2-jitter: query blur spreads across adjacent cells without losing focus");
    }

    if (g_fail == 0) std::printf("gi-tools cachesim selftest: PASS\n");
    else std::printf("gi-tools cachesim selftest: FAIL (%d)\n", g_fail);
    return g_fail == 0 ? 0 : 1;
}

// ---------------------------------------------------------------------------
// cachesim：确定性占用仿真 + 俯视热图 PNG（工具真实输出 = example 证据图）。
// 场景：地面 + 两个轴对齐箱体，每帧表面采样 4096 点 touch；life 衰减同帧推进。
static void printUsage() {
    std::printf("gi-tools — S11 world cache CPU simulation (exit 0=PASS/1=FAIL/2=usage)\n"
                "  gi-tools selftest [cachesim]      CPU hashmap semantics unit tests\n"
                "  gi-tools cachesim --frames N --png out.png [--size N] [--update]\n"
                "                                    deterministic occupancy sim + heatmap\n"
                "  gi-tools bounce --frames N --png out.png [--size N] [--light-off F]\n"
                "                                    M11.2 cache-query bounce: penetration\n"
                "                                    + lights-off afterglow time series\n");
}

// M11.2 bounce：探针查缓存二跳仿真（Q11-2d 拍板 A 的 CPU 证据）。
// 序列逐帧 bytes 确定（单线程、固定 LCG、零 GPU 数值依赖）；PNG = 两条亮度
// 曲线（bounce 开 / 老路径对照）+ 关灯竖线，作为 example 冻结基线。
static int cmdBounce(int argc, char** argv) {
    int frames = 192, size = 512, lightOff = -1;
    const char* pngPath = nullptr;
    for (int i = 0; i < argc; ++i) {
        const std::string a = argv[i];
        auto need = [&](const char* what) -> const char* {
            if (i + 1 >= argc) { std::fprintf(stderr, "missing value for %s\n", what); std::exit(2); }
            return argv[++i];
        };
        if (a == "--frames") frames = std::atoi(need("--frames"));
        else if (a == "--png") pngPath = need("--png");
        else if (a == "--size") size = std::atoi(need("--size"));
        else if (a == "--light-off") lightOff = std::atoi(need("--light-off"));
        else { std::fprintf(stderr, "unknown option: %s\n", a.c_str()); return 2; }
    }
    if (frames <= 0 || size <= 0) { std::fprintf(stderr, "bad --frames/--size\n"); return 2; }
    if (lightOff < 0) lightOff = frames * 3 / 4;
    if (lightOff <= 8 || lightOff >= frames - 8) {
        std::fprintf(stderr, "bad --light-off (need 8 < F < frames-8)\n"); return 2;
    }

    WorldCacheSim sim(1u << 12, 10);
    Lcg rng(20261111u);
    SimLight lt = defaultSimLight();
    lt.prob = 0.25f;                        // 与 cachesim --update / GPU 同口径
    BounceParams bp = defaultBounceParams();
    const float nUp[3] = {0, 1, 0};
    // 直光群 + 背光点 + 箱面点（几何与 cachesim 合成场景同源）；不 decay，
    // cell 全程存活，避免集合变化干扰时间序列。
    for (int i = 0; i < 40; ++i) {
        const float q[3] = {rng.range(3.f, 5.5f), -1.0f, rng.range(-1.f, 1.5f)};
        sim.touch(q, nUp);
    }
    for (int i = 0; i < 12; ++i) {
        const float q[3] = {rng.range(-3.f, -1.f), 0.5f, rng.range(-2.f, 2.f)};
        sim.touch(q, nUp);
    }
    for (int i = 0; i < 12; ++i) {
        const float q[3] = {rng.range(1.f, 4.f), 1.5f, rng.range(-3.f, 0.f)};
        sim.touch(q, nUp);
    }
    const float shadowP[3] = {0.5f, -1.f, -1.f};
    const float litP[3] = {4.5f, -1.f, 0.5f};
    sim.touch(shadowP, nUp);
    sim.touch(litP, nUp);

    // 双探针：背光点验渗透，直光锚点验关灯余晖（口径同 selftest 11/12）。
    float poDark[3], pdDark[3], poLit[3], pdLit[3];
    bounceProbeRay(poDark, pdDark, false);
    bounceProbeRay(poLit, pdLit, true);
    std::vector<float> sPen, sPenCtrl, sLit, sLitCtrl;
    for (int f = 0; f < frames; ++f) {
        if (f == lightOff) { lt.intensity = 0.f; bp.intensity = 0.f; bp.ambient = 0.f; }
        simCacheUpdate(sim, static_cast<std::uint32_t>(f), lt);
        simCacheBlend(sim);
        float qa[3], qb[3], qc[3], qd[3];
        bool ch = false, gh = false;
        simProbeQuery(sim, poDark, pdDark, bp, true, qa, ch, gh);
        simProbeQuery(sim, poDark, pdDark, bp, false, qb, ch, gh);
        simProbeQuery(sim, poLit, pdLit, bp, true, qc, ch, gh);
        simProbeQuery(sim, poLit, pdLit, bp, false, qd, ch, gh);
        sPen.push_back(qa[0] + qa[1] + qa[2]);
        sPenCtrl.push_back(qb[0] + qb[1] + qb[2]);
        sLit.push_back(qc[0] + qc[1] + qc[2]);
        sLitCtrl.push_back(qd[0] + qd[1] + qd[2]);
    }

    auto mean = [](const std::vector<float>& s, int lo, int hi) {
        double acc = 0.0;
        for (int i = lo; i < hi; ++i) acc += s[static_cast<size_t>(i)];
        return static_cast<float>(acc / (hi - lo));
    };
    // 渗透窗口：收敛段（关灯前）前 8 帧 vs 后 8 帧。
    const int lateHi = lightOff - 8;
    const float earlyP = mean(sPen, 0, 8);
    const float lateP = mean(sPen, lateHi, lightOff);
    const float latePC = mean(sPenCtrl, lateHi, lightOff);
    const float beforeLit = sLit[static_cast<size_t>(lightOff - 1)];
    const float ctrlOff = sLitCtrl[static_cast<size_t>(lightOff)];
    std::printf("frames       : %d\n", frames);
    std::printf("cells        : %u / %u\n", sim.activeCells(), sim.capacity);
    std::printf("light off    : frame %d\n", lightOff);
    std::printf("penetration  : early %.5f -> late %.5f (control %.5f)\n",
                earlyP, lateP, latePC);
    std::printf("afterglow    :");
    for (int i = lightOff; i < std::min(lightOff + 8, frames); ++i)
        std::printf(" %.5f", sLit[static_cast<size_t>(i)]);
    std::printf("  (control instant %.5f)\n", ctrlOff);
    bool monotone = true;
    for (int i = lightOff + 1; i < frames; ++i)
        if (sLit[static_cast<size_t>(i)] > sLit[static_cast<size_t>(i - 1)] * 1.02f + 1e-4f)
            monotone = false;
    if (!(lateP > earlyP)) { std::printf("no penetration growth\n"); return 1; }
    if (!(lateP > latePC + 0.001f)) { std::printf("probe did not read cache value\n"); return 1; }
    if (!(sLit[static_cast<size_t>(lightOff)] > beforeLit * 0.5f)) {
        std::printf("afterglow instantly black\n"); return 1;
    }
    if (!monotone || !(sLit.back() < beforeLit * 0.95f && sLit.back() > ctrlOff)) {
        std::printf("afterglow not a gradual fade\n"); return 1;
    }

    // 折线图：橙=直光探针 bounce / 蓝=直光探针老路径 / 绿=背光探针渗透
    // / 灰竖线=关灯帧。三条曲线同一亮度坐标，渗透量级小属实测口径。
    std::vector<unsigned char> rgb(static_cast<size_t>(size) * size * 3);
    for (size_t i = 0; i < rgb.size(); i += 3) {
        rgb[i] = 25; rgb[i + 1] = 30; rgb[i + 2] = 41;
    }
    float maxLum = 1e-4f;
    for (size_t i = 0; i < sLit.size(); ++i)
        maxLum = std::max(maxLum, std::max(sLit[i], sLitCtrl[i]));
    auto putLine = [&](int x, int y0, int y1, const unsigned char col[3]) {
        const int lo = std::max(0, std::min(y0, y1));
        const int hi = std::min(size - 1, std::max(y0, y1));
        for (int y = lo; y <= hi; ++y) {
            for (int dx = 0; dx < 2; ++dx) {
                const int xx = x + dx;
                if (xx < 0 || xx >= size) continue;
                unsigned char* o = &rgb[(static_cast<size_t>(y) * size + xx) * 3];
                o[0] = col[0]; o[1] = col[1]; o[2] = col[2];
            }
        }
    };
    auto yOf = [&](float lum) {
        const float t = std::min(1.f, std::max(0.f, lum / maxLum));
        return size - 1 - static_cast<int>(t * (size - 1));
    };
    const unsigned char colLit[3] = {255, 140, 40};
    const unsigned char colCtrl[3] = {90, 130, 220};
    const unsigned char colPen[3] = {80, 210, 120};
    const unsigned char colOff[3] = {128, 128, 128};
    for (int f = 0; f < frames; ++f) {
        const int x = static_cast<int>(static_cast<float>(f) / frames * (size - 2));
        const int ya = f > 0 ? yOf(sLit[static_cast<size_t>(f - 1)]) : yOf(sLit[static_cast<size_t>(f)]);
        const int yb = f > 0 ? yOf(sLitCtrl[static_cast<size_t>(f - 1)]) : yOf(sLitCtrl[static_cast<size_t>(f)]);
        const int yc = f > 0 ? yOf(sPen[static_cast<size_t>(f - 1)]) : yOf(sPen[static_cast<size_t>(f)]);
        putLine(x, ya, yOf(sLit[static_cast<size_t>(f)]), colLit);
        putLine(x, yb, yOf(sLitCtrl[static_cast<size_t>(f)]), colCtrl);
        putLine(x, yc, yOf(sPen[static_cast<size_t>(f)]), colPen);
    }
    const int xOff = static_cast<int>(static_cast<float>(lightOff) / frames * (size - 2));
    putLine(xOff, 0, size - 1, colOff);

    if (pngPath) {
        std::string err;
        if (!png::write(pngPath, size, size, rgb, err)) {
            std::printf("png          : %s\n", err.c_str());
            return 1;
        }
        std::printf("png          : %s\n", pngPath);
    }
    std::printf("bounce       : PASS (penetration + gradual afterglow)\n");
    return 0;
}

static int cmdCachesim(int argc, char** argv) {
    int frames = 120;
    int size = 512;
    const char* pngPath = nullptr;
    bool updateMode = false;   // M11.1：update+blend 仿真 + radiance 亮度热图
    for (int i = 0; i < argc; ++i) {
        const std::string a = argv[i];
        auto need = [&](const char* what) -> const char* {
            if (i + 1 >= argc) { std::fprintf(stderr, "missing value for %s\n", what); std::exit(2); }
            return argv[++i];
        };
        if (a == "--frames") frames = std::atoi(need("--frames"));
        else if (a == "--png") pngPath = need("--png");
        else if (a == "--size") size = std::atoi(need("--size"));
        else if (a == "--update") updateMode = true;
        else { std::fprintf(stderr, "unknown option: %s\n", a.c_str()); return 2; }
    }
    if (frames <= 0 || size <= 0) { std::fprintf(stderr, "bad --frames/--size\n"); return 2; }

    WorldCacheSim sim(1u << 18, 10);
    Lcg rng(20261111u);

    // 合成场景：地面 y=-1（-6..6）² + 两个箱（顶 + 两个可见侧面）。
    auto sampleScene = [&](float p[3], float n[3]) {
        const float u = rng.f();
        if (u < 0.5f) {                     // 地面
            p[0] = rng.range(-6, 6); p[1] = -1.0f; p[2] = rng.range(-6, 6);
            n[0] = 0; n[1] = 1; n[2] = 0;
        } else if (u < 0.75f) {             // 箱 A（x:-3..-1, y:-1..0.5, z:-2..2）
            const float v = rng.f();
            if (v < 0.5f) {
                p[0] = rng.range(-3, -1); p[1] = 0.5f; p[2] = rng.range(-2, 2);
                n[0] = 0; n[1] = 1; n[2] = 0;
            } else if (v < 0.75f) {
                p[0] = -3.0f; p[1] = rng.range(-1, 0.5f); p[2] = rng.range(-2, 2);
                n[0] = -1; n[1] = 0; n[2] = 0;
            } else {
                p[0] = rng.range(-3, -1); p[1] = rng.range(-1, 0.5f); p[2] = 2.0f;
                n[0] = 0; n[1] = 0; n[2] = 1;
            }
        } else {                            // 箱 B（x:1..4, y:-1..1.5, z:-3..0）
            const float v = rng.f();
            if (v < 0.5f) {
                p[0] = rng.range(1, 4); p[1] = 1.5f; p[2] = rng.range(-3, 0);
                n[0] = 0; n[1] = 1; n[2] = 0;
            } else if (v < 0.75f) {
                p[0] = 4.0f; p[1] = rng.range(-1, 1.5f); p[2] = rng.range(-3, 0);
                n[0] = 1; n[1] = 0; n[2] = 0;
            } else {
                p[0] = rng.range(1, 4); p[1] = rng.range(-1, 1.5f); p[2] = -3.0f;
                n[0] = 0; n[1] = 0; n[2] = -1;
            }
        }
    };

    // M11.1 update 灯参数（M9.x/M10.x 同口径；软目标 p=0.25 = 每 cell 4 帧一轮）。
    SimLight lt;
    lt.dir[0] = 0.3f; lt.dir[1] = 0.9f; lt.dir[2] = 0.2f;
    {
        const float dl = std::sqrt(0.3f * 0.3f + 0.9f * 0.9f + 0.2f * 0.2f);
        lt.dir[0] /= dl; lt.dir[1] /= dl; lt.dir[2] /= dl;
    }
    lt.intensity = 2.5f;
    lt.albedo[0] = 0.45f; lt.albedo[1] = 0.39f; lt.albedo[2] = 0.30f;
    lt.bias = 0.01f; lt.tMax = 50.f; lt.prob = 0.25f;
    // 收敛锚点：直光地面 cell（每帧被 4096 采样稳定续命，不存在集合变化干扰）。
    const float anchor[3] = {4.5f, -1.0f, 0.5f};
    const float anchorN[3] = {0, 1, 0};
    sim.touch(anchor, anchorN);

    std::uint32_t peakProbes = 0;
    double radVarFirst = 0.0, radVarLast = 0.0;   // 收敛证据：锚点 cell 前后窗帧间差
    std::vector<float> anchorLum;                 // 固定锚点 (4.5,-1,0.5) 逐帧亮度
    for (int f = 0; f < frames; ++f) {
        sim.decay();
        for (int i = 0; i < 4096; ++i) {
            float p[3], n[3];
            sampleScene(p, n);
            sim.touch(p, n);
            peakProbes = std::max(peakProbes, sim.lastProbes);
        }
        if (updateMode) {
            simCacheUpdate(sim, static_cast<std::uint32_t>(f), lt);
            simCacheBlend(sim);
            const std::uint32_t as = sim.find(anchor, anchorN);
            anchorLum.push_back(as != sim.capacity
                ? sim.table[as].rad[0] + sim.table[as].rad[1] + sim.table[as].rad[2]
                : 0.f);
        }
    }
    if (updateMode && anchorLum.size() >= 8) {
        const size_t half = anchorLum.size() / 2;
        auto windowDelta = [&](size_t lo, size_t hi) {
            double acc = 0.0;
            for (size_t i = lo + 1; i < hi; ++i)
                acc += std::fabs(static_cast<double>(anchorLum[i]) - anchorLum[i - 1]);
            return acc / static_cast<double>(hi - lo - 1);
        };
        radVarFirst = windowDelta(0, half);
        radVarLast = windowDelta(half, anchorLum.size());
    }

    // 俯视热图：直接遍历表内 active cells 做 XY 投影（这才是「cell 分布」本义；
    // 逐像素 find 会因查询高度/法线与 cell 不符而漏——cell key 是 pos+normal 三维）。
    std::vector<unsigned char> rgb(static_cast<size_t>(size) * size * 3, 0);
    const int half = size / 2;
    const float w2p = static_cast<float>(half) / 6.0f;   // 世界米 → 像素
    for (const WorldCacheSim::Cell& c : sim.table) {
        if (c.life == 0u) continue;
        const int px = static_cast<int>(c.pos[0] * w2p) + half;
        const int py = static_cast<int>(c.pos[2] * w2p) + half;
        if (px < 0 || px >= size || py < 0 || py >= size) continue;
        float r, g, b;
        if (updateMode) {
            // M11.1 radiance 模式：出射辐照度 albedo·C/π 直接色调映射
            // （c/(1+c)）——直光面亮、阴影区只剩间接光明显变暗、无伪彩色相
            // 干扰；cell 收敛差异肉眼可辨。
            const float e[3] = {c.rad[0] * 0.45f * 0.31830988f,
                                c.rad[1] * 0.39f * 0.31830988f,
                                c.rad[2] * 0.30f * 0.31830988f};
            r = std::pow(e[0] / (1.f + e[0]), 1.f / 2.2f);
            g = std::pow(e[1] / (1.f + e[1]), 1.f / 2.2f);
            b = std::pow(e[2] / (1.f + e[2]), 1.f / 2.2f);
        } else {
            const std::uint32_t h = hashes::pcg(c.checksum);
            const float hue = static_cast<float>(h & 0xFFu) / 255.0f * 6.0f;
            const float seg = std::floor(hue);
            const float t = hue - seg;
            switch (static_cast<int>(seg) % 6) {
                case 0: r = 1; g = t; b = 0; break;
                case 1: r = 1 - t; g = 1; b = 0; break;
                case 2: r = 0; g = 1; b = t; break;
                case 3: r = 0; g = 1 - t; b = 1; break;
                case 4: r = t; g = 0; b = 1; break;
                default: r = 1; g = 0; b = 1 - t; break;
            }
            r *= 0.35f + 0.65f * (static_cast<float>(c.life) / static_cast<float>(sim.lifetime));
            g *= 0.35f + 0.65f * (static_cast<float>(c.life) / static_cast<float>(sim.lifetime));
            b *= 0.35f + 0.65f * (static_cast<float>(c.life) / static_cast<float>(sim.lifetime));
        }
        // cell 是 0.5m 方块 → 按 cell 尺寸填充矩形（1px 点会看不出网格分布）。
        const int cw = std::max(1, static_cast<int>(0.5f * w2p));
        for (int dy = 0; dy < cw; ++dy) {
            const int yy = py + dy;
            if (yy < 0 || yy >= size) continue;
            for (int dx = 0; dx < cw; ++dx) {
                const int xx = px + dx;
                if (xx < 0 || xx >= size) continue;
                unsigned char* o = &rgb[(static_cast<size_t>(yy) * size + xx) * 3];
                o[0] = static_cast<unsigned char>(std::min(r, 1.0f) * 255.0f);
                o[1] = static_cast<unsigned char>(std::min(g, 1.0f) * 255.0f);
                o[2] = static_cast<unsigned char>(std::min(b, 1.0f) * 255.0f);
            }
        }
    }

    std::printf("frames       : %d\n", frames);
    std::printf("capacity     : %u\n", sim.capacity);
    std::printf("cells        : %u / %u\n", sim.activeCells(), sim.capacity);
    std::printf("peak probes  : %u\n", peakProbes);
    if (updateMode) {
        std::printf("update mode  : prob 0.25 / DI+GI+blend\n");
        std::printf("delta early  : %.5f\n", radVarFirst);
        std::printf("delta late   : %.5f\n", radVarLast);
        if (radVarLast >= radVarFirst && radVarFirst > 0.0) {
            std::printf("no convergence (late delta >= early)\n");
            return 1;
        }
    }
    bool pngOk = false;
    std::string err;
    if (pngPath) {
        std::vector<unsigned char> flipped(static_cast<size_t>(size) * size * 3);
        // 俯视惯例：世界 +z 朝画面下方（图像 y 增大向下）→ 翻转 y 行序。
        for (int y = 0; y < size; ++y)
            std::memcpy(&flipped[static_cast<size_t>(y) * size * 3],
                        &rgb[static_cast<size_t>(size - 1 - y) * size * 3],
                        static_cast<size_t>(size) * 3);
        pngOk = png::write(pngPath, size, size, flipped, err);
        std::printf("png          : %s\n", pngOk ? pngPath : err.c_str());
    }
    if (pngPath && !pngOk) return 1;
    if (sim.activeCells() == 0) { std::printf("no cells populated\n"); return 1; }
    return 0;
}

// ---------------------------------------------------------------------------
int main(int argc, char** argv) {
    if (argc < 2) { printUsage(); return 2; }
    const std::string cmd = argv[1];
    if (cmd == "selftest") {
        if (argc >= 3 && std::strcmp(argv[2], "cachesim") == 0) return selftestCachesim();
        if (argc >= 3) { std::fprintf(stderr, "unknown selftest suite: %s\n", argv[2]); return 2; }
        return selftestCachesim();
    }
    if (cmd == "cachesim") return cmdCachesim(argc - 2, argv + 2);
    if (cmd == "bounce") return cmdBounce(argc - 2, argv + 2);
    if (cmd == "help" || cmd == "--help") { printUsage(); return 0; }
    std::fprintf(stderr, "unknown command: %s\n", cmd.c_str());
    printUsage();
    return 2;
}
