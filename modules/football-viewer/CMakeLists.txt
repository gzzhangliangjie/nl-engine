# ---- FOOT G2b：football-viewer —— 场地渲染 + WASD 操控窗口 ----
add_executable(football-viewer main.cpp game/ball.cpp game/anim_gpf.cpp
    game/skeleton.cpp game/player.cpp)
target_include_directories(football-viewer PRIVATE
    ${CMAKE_SOURCE_DIR}/../nl-football/game
    ${CMAKE_SOURCE_DIR}/../nl-football/assets/textures)
target_link_libraries(football-viewer PRIVATE nl_core nl_renderer nl_profiler glfw
    nl_miniaudio nl_sqlite3)
if(MSVC)
    target_compile_options(football-viewer PRIVATE /W4 /permissive- /utf-8 /bigobj)
    target_compile_definitions(football-viewer PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()
add_test(NAME football-viewer-selftest COMMAND football-viewer --selftest)
