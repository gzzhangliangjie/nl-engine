cmake_minimum_required(VERSION 3.20)
# nl_zstd：zstd decode-only 单文件静态库（M-TOOL2，见 VENDOR.md）。
# 上游 amalgamation 产物要求以 C 编译（内部含 xxhash/FSE/HUF 全套解压器）。
project(nl_zstd LANGUAGES C)

add_library(nl_zstd STATIC zstddeclib.c)
target_include_directories(nl_zstd PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

# amalgamation 自带固化设置（ZSTD_LEGACY_SUPPORT=0 等），无额外宏。
# MSVC C4245/4100 级噪声关闭——上游库不改源码。
if(MSVC)
    target_compile_options(nl_zstd PRIVATE /W0)
endif()
