# ---- FOOT G2b：football-viewer + crashrpt3 崩溃报告 ----
add_executable(football-viewer
    main.cpp
    ball.cpp
    anim_gpf.cpp
    skeleton.cpp
    player.cpp
    gpf_math.hpp
    ${CMAKE_SOURCE_DIR}/thirdparty/crashrpt3/src/crashrpt/crashrpt.cpp
    ${CMAKE_SOURCE_DIR}/thirdparty/crashrpt3/src/crashrpt/crashrpt_static.cpp
    ${CMAKE_SOURCE_DIR}/thirdparty/crashrpt3/src/crashrpt/CrashRptApp.cpp
    ${CMAKE_SOURCE_DIR}/thirdparty/crashrpt3/src/crashrpt/ErrorStack.cpp
    ${CMAKE_SOURCE_DIR}/thirdparty/crashrpt3/src/crashrpt/MiniDumpCreator.cpp
    ${CMAKE_SOURCE_DIR}/thirdparty/crashrpt3/src/crashrpt/SharedMemory.cpp
    ${CMAKE_SOURCE_DIR}/thirdparty/crashrpt3/src/crashrpt/TestCrash.cpp
    ${CMAKE_SOURCE_DIR}/thirdparty/crashrpt3/src/crashrpt/Utility.cpp
)

target_include_directories(football-viewer PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/thirdparty/crashrpt3/include
    ${CMAKE_SOURCE_DIR}/thirdparty/crashrpt3/src/crashrpt
    ${CMAKE_SOURCE_DIR}/thirdparty/crashrpt3/3rdparty/nlohmann-3.12.0/include
    "C:/Program Files/Microsoft Visual Studio/2022/Community/VC/Tools/MSVC/14.38.33130/atlmfc/include"
)

target_link_libraries(football-viewer PRIVATE
    nl_core
    nl_renderer
    nl_profiler
    glfw
    nl_editor_bridge
    dbghelp rpcrt4
    "C:/Program Files/Microsoft Visual Studio/2022/Community/VC/Tools/MSVC/14.38.33130/atlmfc/lib/x64/atls.lib"
    ${NVRHI_D3D12_LIB}
)

target_compile_definitions(football-viewer PRIVATE
    NL_BACKEND_NAME="${NL_BACKEND_UPPER}"
    CRASHRPT_EXPORTS
    NOMINMAX
    _CRT_SECURE_NO_WARNINGS
    UNICODE
    _UNICODE
)

if(MSVC)
    target_compile_options(football-viewer PRIVATE /W3 /permissive- /utf-8 /bigobj)
endif()

add_test(NAME football-viewer-selftest COMMAND football-viewer --selftest)
