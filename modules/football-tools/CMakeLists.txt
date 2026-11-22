# ---- FOOT M-F0：football-tools —— GPF 移植资产管线验收工具（A 类轨道）----
# 退出码：0=PASS / 1=断言失败 / 2=用法错误（对齐 phys-tools / nanite-scene expectExit）。
# 只链 nl_core（nl/db PIMPL 把 sqlite3 头挡在 cpp 内），零图形 API。
add_executable(football-tools main.cpp)
target_link_libraries(football-tools PRIVATE nl_core)

if(MSVC)
    target_compile_options(football-tools PRIVATE /W4 /permissive- /utf-8 /bigobj)
    target_compile_definitions(football-tools PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()

# ---- ctest：selftest 总闸 + db 建表/验证 + anim 转换/校验 roundtrip ----
add_test(NAME foot-selftest COMMAND football-tools selftest)
set_tests_properties(foot-selftest PROPERTIES
    PASS_REGULAR_EXPRESSION "football-tools selftest: PASS")

add_test(NAME foot-db-init COMMAND football-tools db-init "${CMAKE_CURRENT_BINARY_DIR}/test_gpf.sqlite")
set_tests_properties(foot-db-init PROPERTIES
    PASS_REGULAR_EXPRESSION "db-init OK")
add_test(NAME foot-db-check COMMAND football-tools db-check "${CMAKE_CURRENT_BINARY_DIR}/test_gpf.sqlite")
set_tests_properties(foot-db-check PROPERTIES
    PASS_REGULAR_EXPRESSION "db-check OK")
set_tests_properties(foot-db-init foot-db-check PROPERTIES
    DEPENDS "foot-selftest")

add_test(NAME foot-anim-convert COMMAND football-tools
    anim-convert --demo "${CMAKE_CURRENT_BINARY_DIR}/test_demo.anim" "${CMAKE_CURRENT_BINARY_DIR}/test_demo.json")
set_tests_properties(foot-anim-convert PROPERTIES
    PASS_REGULAR_EXPRESSION "anim-convert OK")
add_test(NAME foot-anim-validate COMMAND football-tools
    anim-validate "${CMAKE_CURRENT_BINARY_DIR}/test_demo.json")
set_tests_properties(foot-anim-validate PROPERTIES
    PASS_REGULAR_EXPRESSION "anim-validate OK"
    DEPENDS "foot-anim-convert")
