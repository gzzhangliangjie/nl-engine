# ---- M-TOOL0：bake-bc7 —— BC7 离线烘焙 CLI（tools 轨 feat/tools） ----
# PNG/TGA(stb_image) -> mip 链(box) -> BC7 编码(thirdparty/bc7enc_rdo) ->
# .ktx2 写出（scheme=0，契约见 thirdparty/ktx-format/VENDOR.md）。
# 只链 nl_core（闭环校验用 nl::core::ktx2::parse 写读互证），零图形 API。
# 退出码：0=PASS / 1=失败 / 2=用法错误（对齐 phys-tools / 展示台 expectExit）。
add_executable(bake-bc7
    main.cpp
    ${THIRDPARTY}/bc7enc_rdo/bc7enc.cpp   # M-TOOL0：BC7 编码器（vendored 子集，见 VENDOR.md）
)
target_include_directories(bake-bc7 PRIVATE ${THIRDPARTY}/stb ${THIRDPARTY}/bc7enc_rdo)
target_link_libraries(bake-bc7 PRIVATE nl_core)

# 上游 bc7enc.cpp 是 C 风格老代码，/W4 噪声大——单文件降级到 /W3。
if(MSVC)
    set_source_files_properties(${THIRDPARTY}/bc7enc_rdo/bc7enc.cpp
        PROPERTIES COMPILE_OPTIONS "/W3")
    target_compile_options(bake-bc7 PRIVATE /W4 /permissive- /utf-8 /bigobj)
    target_compile_definitions(bake-bc7 PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()

# ---- selftest（编码->容器->读端回读 + 两个负向） ----
add_test(NAME bake-bc7-selftest COMMAND bake-bc7 selftest)
set_tests_properties(bake-bc7-selftest PROPERTIES
    PASS_REGULAR_EXPRESSION "bake-bc7 selftest: PASS")

# ---- 负向：缺参数 / 未知选项显式退出 2 ----
add_test(NAME bake-bc7-usage COMMAND bake-bc7)
set_tests_properties(bake-bc7-usage PROPERTIES WILL_FAIL TRUE)

add_test(NAME bake-bc7-negflag COMMAND bake-bc7 foo.png out.ktx2 --bogus)
set_tests_properties(bake-bc7-negflag PROPERTIES WILL_FAIL TRUE)
