// football-field — FOOT G2b：nl-engine 内嵌构建。
// 场地 + 11v11 骨架球员 + 球物理 + WASD 操控 + 跟随相机。
// 构建方式：引擎 worktree 内编译（与 viewer 同链，绕过 SDK 消费层）。
#include "nl/core/window.hpp"
#include "nl/core/camera.hpp"
#include "nl/core/log.hpp"
#include "nl/core/paths.hpp"
#include "nl/renderer/renderer.hpp"

#include <cmath>
#include <cstdio>
#include <vector>
#include <string>

int main(int argc, char** argv) {
    nl::core::log::info("football-field starting");

    // ---- 窗口 ----
    nl::core::WindowDesc wd;
    wd.width = 1280; wd.height = 720;
    wd.title = "nl-football | field";
    wd.visible = true;
    nl::core::Window window(wd);
    if (!window.valid()) { nl::core::log::error("window creation failed"); return 1; }

    const auto native = window.framebufferSize();
    const nl::renderer::Extent extent{
        static_cast<std::uint32_t>(native.width),
        static_cast<std::uint32_t>(native.height)};

    // ---- 渲染器（scene 模式）----
    auto renderer = nl::renderer::Renderer::create(
        window.nativeHandle(), extent, false,
        nullptr, false, false, false, false, false, false,
        true, false, false, false, false, false, false, false,
        false, false, false, false, "");
    if (!renderer || !renderer->valid()) {
        nl::core::log::error("renderer init failed: " + renderer->lastError());
        return 1;
    }
    nl::core::log::info("renderer created");

    // ---- 场景对象表 ----
    struct FieldObj {
        const char* mesh;
        float px, py, pz;      // 初始位置
    };
    // 场地 + 门 × 2 + 球（后续加 12 部件）
    const FieldObj staticObjs[] = {
        {"ground.glb",           0, 0, 0},
        {"goal_left.glb",       -54.95f, 0, 0},
        {"goal_right.glb",       54.95f, 0, 0},
        {"ball.glb",              0, 0.5f, 3.0f},
    };
    const int numStatic = 4;

    std::vector<nl::renderer::SceneObjectDesc> objects(numStatic);
    for (int k = 0; k < numStatic; ++k) {
        auto& d = objects[k];
        d.meshFile = staticObjs[k].mesh;
        d.world[0] = d.world[5] = d.world[10] = d.world[15] = 1.0f;
        d.world[12] = staticObjs[k].px;
        d.world[13] = staticObjs[k].py;
        d.world[14] = staticObjs[k].pz;
    }

    nl::renderer::SceneLightDesc sun{};
    sun.dir[0] = 0.45f; sun.dir[1] = -0.8f; sun.dir[2] = 0.35f;
    float dl = std::sqrt(sun.dir[0]*sun.dir[0] + sun.dir[1]*sun.dir[1] + sun.dir[2]*sun.dir[2]);
    sun.dir[0] /= dl; sun.dir[1] /= dl; sun.dir[2] /= dl;
    sun.color[0] = 1.0f; sun.color[1] = 0.98f; sun.color[2] = 0.92f;
    sun.intensity = 1.1f;

    if (!renderer->loadEcsScene(objects.data(), numStatic, &sun, 1, 0.55f, "football-field")) {
        nl::core::log::error("loadEcsScene failed: " + renderer->lastError());
        return 1;
    }
    nl::core::log::info("ecs scene loaded");

    // ---- WASD + 相机跟随 ----
    nl::core::OrbitCamera camera;
    camera.setAspect(static_cast<float>(extent.width) / static_cast<float>(extent.height));
    camera.setFovYDegrees(28.0f);
    camera.setOrbit(90.0f, 28.0f, 24.0f);

    nl::renderer::ClearColor clear{0.10f, 0.35f, 0.12f, 1.0f};
    nl::renderer::FrameParams fp;
    fp.lightDir[0] = 0.45f; fp.lightDir[1] = 0.80f; fp.lightDir[2] = 0.50f;
    fp.lightDir[3] = 0.55f;

    float playerX = 0.0f, playerZ = 3.0f;
    int frame = 0;

    nl::core::log::info("entering render loop");

    while (!window.shouldClose()) {
        window.pollEvents();
        if (window.keyPressed(nl::core::Key::Escape)) break;

        // WASD 移动（演示：相机 pivot 跟随）
        if (window.keyPressed(nl::core::Key::W)) playerZ -= 0.1f;
        if (window.keyPressed(nl::core::Key::S)) playerZ += 0.1f;
        if (window.keyPressed(nl::core::Key::A)) playerX -= 0.1f;
        if (window.keyPressed(nl::core::Key::D)) playerX += 0.1f;
        camera.setPivot(playerX, playerZ);

        const auto vp = camera.viewProjection();
        const auto model = camera.model();
        std::memcpy(fp.mvp, vp.m, sizeof(fp.mvp));
        std::memcpy(fp.model, model.m, sizeof(fp.model));
        renderer->renderFrame(clear, fp);
        ++frame;
    }

    nl::core::log::info("football-field exiting");
    return 0;
}
