// nl-football/src/main.cpp — 命令面：--selftest / --ball-dump / --ball-check。
//
// --ball-dump <out.tsv>：gpf::Ball 五场景 × 301 点轨迹 TSV（格式与 oracle 一致）
// --ball-check <golden.tsv>：dump + 逐行数值对拍（默认容差 1e-2 m / 1e-2 m/s），
//   golden 由原版公式抽取 oracle（GPF base/math 逐字编译）生成——G1 门禁。
//
// Exit code contract：0=pass 1=runtime 2=usage（引擎 game.exe 同契约）。
// 后续里程碑：match 主循环 / humanoid 移植在 game/ humanoid/ 里长出。

#define PSAPI_VERSION 1
#include <windows.h>
#include <psapi.h>
#include "nl/db/db.hpp"

#include "player.hpp"

#include "ball.hpp"
#include "gpf_math.hpp"

#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

namespace {

int selftest() {
    // 1) nl/db roundtrip（内存库）：SDK 的 nl_sqlite3.lib + nl/db PIMPL 通道
    nl::db::Db db;
    if (!db.open(":memory:")) {
        std::fprintf(stderr, "nl-football selftest: FAIL open memory db: %s\n",
                     db.lastError().c_str());
        return 1;
    }
    if (!db.exec("CREATE TABLE teams(id INTEGER PRIMARY KEY, name TEXT);"
                 "INSERT INTO teams(name) VALUES('ARSENAL'),('UNITED');")) {
        std::fprintf(stderr, "nl-football selftest: FAIL exec: %s\n", db.lastError().c_str());
        return 1;
    }
    nl::db::QueryResult r;
    if (!db.query("SELECT count(*) FROM teams;", r)) {
        std::fprintf(stderr, "nl-football selftest: FAIL query: %s\n", db.lastError().c_str());
        return 1;
    }
    if (r.at(0, 0) != "2") {
        std::fprintf(stderr, "nl-football selftest: FAIL count=%s (expect 2)\n", r.at(0, 0).c_str());
        return 1;
    }

    std::printf("nl-football selftest: PASS (db roundtrip ok, backend=%s)\n", NL_BACKEND_NAME);
    return 0;
}

// oracle 一致的场景集（dump/check 共用；与 %TEMP%/gpf_oracle/oracle.cpp 场景逐字对齐）
struct Scenario {
    const char* name;
    float px, py, pz, vx, vy, vz;
    float rotx, roty, rotz;
    bool inGoal;
};

const Scenario kScenarios[] = {
    {"ground_roll",    0, -10, 0.11f,  8, 0, 0,    0, 0, 0, false},
    {"bounce",         0,   0, 2.0f,   6, 0, -3,   0, 0, 0, false},
    {"shot_on_target", -20, -5, 0.11f, 30, 20, 3,  0, 0, 0, true},
    {"swerve",         0,   0, 1.5f,  20, 0, 0,    3.1, 0, 0, false},
    {"high_pass",      0,   0, 0.5f,  15, 10, 8,   0, 0, 0, false},
};
const unsigned int kPredictionSteps = gpf::ballPredictionSize_ms / 10 + 1;

void dumpTrajectory(const char* outPath) {
    std::ofstream out(outPath);
    for (const Scenario& sc : kScenarios) {
        gpf::Ball b;
        b.SetPosition(gpf::V3(sc.px, sc.py, sc.pz));
        b.SetRotationAngles(sc.rotx, sc.roty, sc.rotz);
        b.SetMomentum(gpf::V3(sc.vx, sc.vy, sc.vz));
        gpf::BallSpatialInfo result = b.CalculatePrediction(sc.inGoal);
        for (unsigned int i = 0; i < kPredictionSteps; ++i) {
            const gpf::V3& p = b.GetPredictions()[i];
            char buf[256];
            std::snprintf(buf, sizeof(buf), "%s\t%u\t%.6f\t%.6f\t%.6f\t%.6f\t%.6f\t%.6f\n",
                          sc.name, i, p.coords[0], p.coords[1], p.coords[2],
                          result.momentum.coords[0], result.momentum.coords[1],
                          result.momentum.coords[2]);
            out << buf;
        }
    }
}

int checkTrajectory(const char* goldenPath, float tol) {
    const char* tmpPath = "ball_dump_actual.tsv";
    dumpTrajectory(tmpPath);

    std::ifstream golden(goldenPath);
    std::ifstream actual(tmpPath);
    if (!golden || !actual) {
        std::fprintf(stderr, "nl-football ball-check: FAIL cannot open files (%s)\n", goldenPath);
        return 1;
    }
    std::string gl, al;
    size_t lineNo = 0, compared = 0;
    double worstDiff = 0.0;
    std::string worstAt;
    while (std::getline(golden, gl) && std::getline(actual, al)) {
        ++lineNo;
        // TSV: name, step, x, y, z, mx, my, mz —— 前 2 列字符串，后 6 列数值
        float gv[6], av[6];
        if (std::sscanf(gl.c_str(), "%*s\t%*u\t%f\t%f\t%f\t%f\t%f\t%f",
                        &gv[0], &gv[1], &gv[2], &gv[3], &gv[4], &gv[5]) != 6) continue;
        if (std::sscanf(al.c_str(), "%*s\t%*u\t%f\t%f\t%f\t%f\t%f\t%f",
                        &av[0], &av[1], &av[2], &av[3], &av[4], &av[5]) != 6) continue;
        ++compared;
        for (int k = 0; k < 6; ++k) {
            double d = std::fabs(gv[k] - av[k]);
            if (d > worstDiff) {
                worstDiff = d;
                worstAt = gl.substr(0, gl.find('\t')) + " #" + std::to_string(lineNo);
            }
            if (d > tol) {
                std::fprintf(stderr, "nl-football ball-check: FAIL line %zu col %d "
                             "(golden %.6f vs port %.6f, diff %.6f > tol %.4f)\n",
                             lineNo, k, gv[k], av[k], d, tol);
                return 1;
            }
        }
    }
    if (compared < 1400) {  // 5 场景 × 301 行 = 1505（[300] 无效行剔除后 ~1500）
        std::fprintf(stderr, "nl-football ball-check: FAIL only %zu rows compared\n", compared);
        return 1;
    }
    std::remove(tmpPath);
    std::printf("nl-football ball-check: PASS (%zu rows, worst diff %.6f at %s, tol %.4f)\n",
                compared, worstDiff, worstAt.c_str(), tol);
    return 0;
}

} // namespace

// FOOT G2：滑移率门禁——idle/walk/sprint 三段 headless 仿真，输出各档平均滑移率
int g2Slip(const char* animsDir) {
    game::Player player;
    if (!player.loadClips(animsDir)) {
        std::fprintf(stderr, "nl-football g2-slip: FAIL loadClips (%s: idle/walk/sprint required)",
                     animsDir);
        return 1;
    }
    struct Phase { const char* name; float speed; float seconds; };
    const Phase phases[] = {
        {"idle",   0.0f, 1.0f},
        {"walk",   5.0f, 3.0f},
        {"sprint", 8.0f, 3.0f},
    };
    int rc = 0;
    for (const Phase& ph : phases) {
        player.resetSlip();
        const int steps = int(ph.seconds / 0.01f);
        float prevAnimTime = 0.0f;
        double rateSyncErrSum = 0.0;
        int rateSyncN = 0;
        for (int i = 0; i < steps; ++i) {
            player.step(ph.speed, 1.0f, 0.0f);
            // 根同步误差：|地速 − native × 播放速率| —— 播放机器正确性的硬证据
            //（脚滑是模板固有幅度问题，G8 用 foot-planting IK 收——见 GPF-FORMULAS）
            const float dt = 0.01f;
            const float animRate = (player.animTime() - prevAnimTime) / dt;
            prevAnimTime = player.animTime();
            const float native = player.currentNativeSpeed();
            if (native > 0.5f) {
                const float groundSpeed = player.speed();
                const float expected = native * animRate;
                rateSyncErrSum += std::fabs(groundSpeed - expected);
                ++rateSyncN;
            }
        }
        const game::SlipStats& s = player.slip();
        const double rateSyncErr = rateSyncN > 0 ? rateSyncErrSum / rateSyncN : 0.0;
        std::printf("g2-slip %-6s speed=%.2f planted=%.0f footSlide=%.3f m/s (G8 IK 目标) rateSyncErr=%.4f m/s\n",
                    ph.name, player.speed(), s.plantedFrames, s.avg(), rateSyncErr);
        // G2 门禁：播放机器根同步（<0.15 m/s）+ 触地样本充分
        if (ph.speed > 0.1f && rateSyncErr > 0.15) rc = 1;
        if (ph.speed > 0.1f && s.plantedFrames < 10.0) rc = 1;  // 移动阶段触地样本不足 = 骨架/动画断链
    }
    if (rc == 0) std::printf("nl-football g2-slip: PASS\n");
    return rc;
}

int runField(int maxFrames = -1, const char* shotPath = nullptr, int shotFrame = 30);
static DWORD g_sehCode = 0;
static DWORD g_sehAddr = 0;
static DWORD64 g_sehRsp = 0;
static DWORD64 g_sehRip = 0;

namespace field {
int runField(int maxFrames = -1, const char* shotPath = nullptr, int shotFrame = 30);
int runFieldSEH(int maxFrames, const char* shotPath, int shotFrame) {
    __try {
        return runField(maxFrames, shotPath, shotFrame);
    }
    __except (g_sehCode = GetExceptionCode(),
              g_sehRsp = (DWORD64)GetExceptionInformation()->ContextRecord->Rsp,
              g_sehRip = (DWORD64)GetExceptionInformation()->ContextRecord->Rip,
              EXCEPTION_EXECUTE_HANDLER) {
        std::fprintf(stderr, "FIELD CRASH: code=0x%08X rip=0x%llX rsp=0x%llX\n",
                     g_sehCode, g_sehRip, g_sehRsp);
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery((LPCVOID)(uintptr_t)g_sehRsp, &mbi, sizeof(mbi)) && mbi.State == MEM_COMMIT) {
            const unsigned char* sp = (const unsigned char*)(uintptr_t)g_sehRsp;
            for (size_t off = 0; off + 8 <= 0x4000; off += 8) {
                uintptr_t v = 0;
                for (int b = 7; b >= 0; --b) v = (v << 8) | sp[off + (size_t)b];
                if (v >= 0x140000000ull && v < 0x140800000ull)
                    std::fprintf(stderr, "  ret? 0x%llX\n", (unsigned long long)v);
            }
        }
        return 139;
    }
}
} // namespace field
int createTest();

int main(int argc, char** argv) {
    if (argc == 2 && std::string(argv[1]) == "--selftest") return selftest();
    if (argc >= 2 && std::string(argv[1]) == "--field") {
        int frames = -1;
        const char* shot = nullptr;
        int shotFrame = 30;
        for (int i = 2; i + 1 < argc; i += 2) {
            if (std::string(argv[i]) == "--frames") frames = std::atoi(argv[i + 1]);
            if (std::string(argv[i]) == "--screenshot") { shot = argv[i + 1]; frames = 45; }
            if (std::string(argv[i]) == "--shot-frame") shotFrame = std::atoi(argv[i + 1]);
        }
        return field::runField(frames, shot, shotFrame);
    }
    if (argc == 3 && std::string(argv[1]) == "--g2-slip") return g2Slip(argv[2]);
    if (argc == 2 && std::string(argv[1]) == "--create-test") return createTest();
    if (argc == 3 && std::string(argv[1]) == "--ball-dump") {
        dumpTrajectory(argv[2]);
        std::printf("nl-football ball-dump: OK -> %s\n", argv[2]);
        return 0;
    }
    if (argc == 3 && std::string(argv[1]) == "--ball-check") return checkTrajectory(argv[2], 0.01f);
    if (argc == 4 && std::string(argv[1]) == "--ball-check") return checkTrajectory(argv[2], float(std::atof(argv[3])));
    std::fprintf(stderr,
        "nl-football — GameplayFootball port on nl-engine\n"
        "usage:\n"
        "  nl-football --selftest\n"
        "  nl-football --ball-dump <out.tsv>\n"
        "  nl-football --ball-check <golden.tsv> [tolerance=0.01]\n");
    return 2;
}

// ============================================================
// FOOT G2b：--field 实时渲染模式（Window + Renderer ECS + WASD）
// 渲染消费口径对齐 gz-drive：SceneObjectDesc.world 行主 Mat4（nl Mat4 同构），
// 每帧 updateEcsObjects 刷 16 个实例（ground/goal×2/ball/12 部件）。
// ============================================================

#include "nl/core/window.hpp"
#include "nl/core/camera.hpp"
#include "nl/renderer/renderer.hpp"

namespace field {

constexpr float kHalfL = 54.95f;
constexpr float kHalfW = 36.0f;

// 部件世界矩阵：T(player) * RotY(heading) * T(modelTranslation) * R(modelRotation)
// 行主 4x4（nl Mat4 同构，平移在 m[12..14]）。
void composePartWorld(float* m, float px, float pz, float heading,
                      const nl::anim::BonePose& pose) {
    const float cy = std::cos(heading), sy = std::sin(heading);
    // RotY(heading) * pose.rotation（四元数 q=(x,y,z,w)）→ 3x3
    const float qx = pose.rotation.x, qy = pose.rotation.y, qz = pose.rotation.z, qw = pose.rotation.w;
    // Rq 各元素（标准式）
    const float rq00 = 1 - 2 * (qy * qy + qz * qz);
    const float rq01 = 2 * (qx * qy - qz * qw);
    const float rq02 = 2 * (qx * qz + qy * qw);
    const float rq10 = 2 * (qx * qy + qz * qw);
    const float rq11 = 1 - 2 * (qx * qx + qz * qz);
    const float rq12 = 2 * (qy * qz - qx * qw);
    const float rq20 = 2 * (qx * qz - qy * qw);
    const float rq21 = 2 * (qy * qz + qx * qw);
    const float rq22 = 1 - 2 * (qx * qx + qy * qy);
    // Ry * Rq：
    // Ry = [cy,0,sy; 0,1,0; -sy,0,cy]
    const float r00 = cy * rq00 + sy * rq20;
    const float r01 = cy * rq01 + sy * rq21;
    const float r02 = cy * rq02 + sy * rq22;
    const float r10 = rq10;
    const float r11 = rq11;
    const float r12 = rq12;
    const float r20 = -sy * rq00 + cy * rq20;
    const float r21 = -sy * rq01 + cy * rq21;
    const float r22 = -sy * rq02 + cy * rq22;
    // 关节局部平移经 Ry 旋转后加玩家原点（局部 y-up 不转）
    const float tx = cy * pose.translation.x + sy * pose.translation.z + px;
    const float ty = pose.translation.y;
    const float tz = -sy * pose.translation.x + cy * pose.translation.z + pz;
    m[0] = r00; m[1] = r10; m[2] = r20; m[3] = 0;
    m[4] = r01; m[5] = r11; m[6] = r21; m[7] = 0;
    m[8] = r02; m[9] = r12; m[10] = r22; m[11] = 0;
    m[12] = tx; m[13] = ty; m[14] = tz; m[15] = 1;
}

static DWORD g_sehCode = 0;
static DWORD g_sehAddr = 0;

int runField(int maxFrames, const char* shotPath, int shotFrame) {
    // 1) 窗口
    nl::core::WindowDesc wd;
    wd.width = 1280;
    wd.height = 720;
    wd.title = "nl-football | G2b field";
    wd.visible = true;
    nl::core::Window window(wd);
    if (!window.valid()) { std::fprintf(stderr, "field: window failed\n"); return 1; }
    if (getenv("FOOT_BISECT")) { fprintf(stderr, "[bisect] window valid OK, exiting\n"); return 0; }
    const auto native = window.framebufferSize();
    const nl::renderer::Extent extent{static_cast<std::uint32_t>(native.width),
                                      static_cast<std::uint32_t>(native.height)};

    std::fprintf(stderr, "[f] before create\n"); fflush(stderr);
    if (getenv("FOOT_BISECT")) { fprintf(stderr, "[bisect] window+early OK, exiting\n"); return 0; }
    // 2) 渲染器：纯 ECS glb 场景（无 nanite/无 pulling/无 skin）
    auto renderer = nl::renderer::Renderer::create(
        window.nativeHandle(), extent, false,
        /*modelFile=*/nullptr,       // scene 模式传 nullptr（viewer runScene 同款）
        /*clusterMode=*/false,
        /*cullMode=*/false,
        /*frustumCull=*/false,
        /*dagMode=*/false,
        /*skinMode=*/false,
        /*hizMode=*/false,
        /*sceneMode=*/true,
        /*visbufMode=*/false,
        /*pullingMode=*/false,
        /*rtMode=*/false,
        /*shadowMode=*/false,
        /*referenceMode=*/false,
        /*probeMode=*/false,
        /*clusterBlas=*/false,
        /*waterEnable=*/false,
        /*restirMode=*/false,
        /*probeAdaptiveMode=*/false,
        /*rmluiMode=*/false,
        /*toonRampFile=*/"");
    std::fprintf(stderr, "[f] after create\n"); fflush(stderr);
    if (!renderer || !renderer->valid()) {
        std::fprintf(stderr, "field: renderer init failed: %s\n",
                     renderer ? renderer->lastError().c_str() : "null");
        return 1;
    }
    if (getenv("FOOT_BISECT")) { fprintf(stderr, "[bisect] create OK, exiting\n"); return 0; }

    // 3) 场景对象表：0 ground / 1 goal_left / 2 goal_right / 3 ball / 4..15 玩家 12 部件
    std::vector<std::string> meshFiles = {
        "ground.glb", "goal_goal_left.glb", "goal_goal_right.glb", "ball.glb",
        "part_pelvis.glb", "part_trunk.glb", "part_head.glb",
        "part_larm.glb", "part_rarm.glb", "part_lfore.glb", "part_rfore.glb",
        "part_lthigh.glb", "part_rthigh.glb", "part_lshin.glb", "part_rshin.glb",
        "part_lfoot.glb", "part_rfoot.glb",
    };
    std::vector<nl::renderer::SceneObjectDesc> objects(meshFiles.size());
    for (size_t k = 0; k < meshFiles.size(); ++k) {
        objects[k].meshFile = meshFiles[k].c_str();
        // 单位世界矩阵（identity 16 floats：对角 1）
        objects[k].world[0] = objects[k].world[5] = objects[k].world[10] = objects[k].world[15] = 1.0f;
    }
    nl::renderer::SceneLightDesc sun{};
    {
        float d[3] = {0.45f, -0.8f, 0.35f};
        float len = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
        sun.dir[0] = d[0] / len; sun.dir[1] = d[1] / len; sun.dir[2] = d[2] / len;
        sun.color[0] = 1.0f; sun.color[1] = 0.98f; sun.color[2] = 0.92f;
        sun.intensity = 1.1f;
        sun.type = 0;
        sun.shadow = false;
    }
    std::fprintf(stderr, "[f] before loadEcsScene\n"); fflush(stderr);
    if (!renderer->loadEcsScene(objects.data(), static_cast<std::uint32_t>(objects.size()),
                                &sun, 1, 0.55f, "nl-football-field")) {
        std::fprintf(stderr, "field: loadEcsScene failed: %s\n", renderer->lastError().c_str());
        return 1;
    }

    std::fprintf(stderr, "[f] scene loaded\n"); fflush(stderr);
    // 4) 模拟对象
    game::Player player;
    if (!player.loadClips("assets/anims")) {
        std::fprintf(stderr, "field: loadClips failed (assets/anims)\n");
        return 1;
    }
    gpf::Ball ball;
    ball.SetPosition(gpf::V3(2.0f, 0.11f, 1.0f));

    // 5) 相机（OrbitCamera：GPF 侧后方广播机位，FOV 25）
    nl::core::OrbitCamera camera;
    camera.setAspect(static_cast<float>(extent.width) / static_cast<float>(extent.height));
    camera.setFovYDegrees(28.0f);
    camera.setOrbit(90.0f, 28.0f, 26.0f);  // 侧后 26m，俯角 28°

    nl::renderer::ClearColor clear{0.10f, 0.35f, 0.12f, 1.0f};
    nl::renderer::FrameParams fp;
    fp.lightDir[0] = -sun.dir[0] * 0.0f + 0.45f;  // viewer 缺省口径（渲染侧取正 y 向上光）
    fp.lightDir[1] = 0.80f;
    fp.lightDir[2] = 0.50f;
    fp.lightDir[3] = 0.55f;

    // 6) 主循环
    const float dt = 0.01f;
    float accum = 0.0f;
    int frameNo = 0;
    while (!window.shouldClose()) {
        const bool wantShot = (shotPath != nullptr && frameNo == shotFrame);
        if (maxFrames > 0 && frameNo >= maxFrames) break;
        window.pollEvents();
        if (window.keyPressed(nl::core::Key::Escape)) break;

        // WASD（rawKeyDown：87=W 83=S 65=A 68=D）Shift=340 冲刺
        float mx = (window.rawKeyDown(68) ? 1.0f : 0.0f) - (window.rawKeyDown(65) ? 1.0f : 0.0f);
        float mz = (window.rawKeyDown(87) ? 1.0f : 0.0f) - (window.rawKeyDown(83) ? 1.0f : 0.0f);
        float len = std::sqrt(mx * mx + mz * mz);
        float desiredSpeed = 0.0f;
        float dirX = 0.0f, dirZ = 0.0f;
        if (len > 0.01f) {
            mx /= len; mz /= len;
            desiredSpeed = (window.rawKeyDown(340) ? 8.0f : 5.5f);  // Shift 冲刺
            dirX = mx; dirZ = mz;
        }

        accum += 1.0f / 60.0f;  // 渲染帧按 60fps 假定；固定 10ms 步消耗
        while (accum >= dt) {
            accum -= dt;
#ifndef FOOT_NO_SIM
            player.step(desiredSpeed, dirX, dirZ);
            ball.StepPhysics();
#endif
            if (frameNo < 3) { std::printf("[field] frame %d sim ok\n", frameNo); fflush(stdout); }
            // 简易踢球：K 且球在 1m 内 → 沿朝向 13m/s
            if (window.rawKeyDown(75) &&
                player.x() > ball.GetPosition().coords[0] - 1.0f && player.x() < ball.GetPosition().coords[0] + 1.0f &&
                player.z() > ball.GetPosition().coords[2] - 1.0f && player.z() < ball.GetPosition().coords[2] + 1.0f) {
                ball.Touch(gpf::V3(std::sin(player.heading()) * 13.0f, 2.0f,
                                   std::cos(player.heading()) * 13.0f));
            }
        }

        // 相机跟随
        camera.setPivot(player.x(), player.z());

        // 玩家部件矩阵（FK → 世界）
        const auto& modelPose = player.modelPose();
        const auto& skel = player.skeleton();
        for (size_t bi = 0; bi < skel.boneCount() && 4 + bi < objects.size(); ++bi) {
            composePartWorld(objects[4 + bi].world, player.x(), player.z(),
                             player.heading(), modelPose[bi]);
        }
        // 球
        {
            auto& w = objects[3].world;
            for (int k = 0; k < 16; ++k) w[k] = 0.0f;
            w[0] = w[5] = w[10] = w[15] = 1.0f;
            w[12] = ball.GetPosition().coords[0];
            w[13] = ball.GetPosition().coords[1];
            w[14] = ball.GetPosition().coords[2];
        }
        renderer->updateEcsObjects(objects.data(), static_cast<std::uint32_t>(objects.size()));

        // mvp（OrbitCamera pivot 跟随）
        camera.setPivot(player.x(), player.z());
        const auto vp = camera.viewProjection();
        const auto model = camera.model();
        std::memcpy(fp.mvp, vp.m, sizeof(fp.mvp));
        std::memcpy(fp.model, model.m, sizeof(fp.model));
        renderer->renderFrame(clear, fp, wantShot ? shotPath : nullptr);
        ++frameNo;
    }
    std::printf("field: %d frames rendered", frameNo);
    return 0;
}

} // namespace field

// G2b 隔离实验：Window + create + destroy（无场景/无模拟）
int createTest() {
    std::fprintf(stderr, "[ct] window...\n"); fflush(stderr);
    nl::core::WindowDesc wd;
    wd.width = 1280; wd.height = 720; wd.title = "create test"; wd.visible = true;
    nl::core::Window window(wd);
    std::fprintf(stderr, "[ct] window ok\n"); fflush(stderr);
    const auto native = window.framebufferSize();
    const nl::renderer::Extent extent{static_cast<std::uint32_t>(native.width),
                                      static_cast<std::uint32_t>(native.height)};
    std::fprintf(stderr, "[ct] create...\n"); fflush(stderr);
    auto renderer = nl::renderer::Renderer::create(
        window.nativeHandle(), extent, false,
        /*modelFile=*/nullptr, /*cluster=*/false, /*cull=*/false, /*frustum=*/false,
        /*dag=*/false, /*skin=*/false, /*hiz=*/false, /*sceneMode=*/true,
        /*visbuf=*/false, /*pulling=*/false, /*rt=*/false, /*shadow=*/false,
        /*reference=*/false, /*probe=*/false, /*clusterBlas=*/false,
        /*water=*/false, /*restir=*/false, /*probeAdaptive=*/false,
        /*rmlui=*/false, /*toonRamp=*/"");
    std::fprintf(stderr, "[ct] create returned: %s\n",
                 renderer && renderer->valid() ? "valid" : "INVALID");
    if (renderer && renderer->valid()) {
        renderer.reset();
        std::fprintf(stderr, "[ct] destroy ok\n");
    }
    return 0;
}
