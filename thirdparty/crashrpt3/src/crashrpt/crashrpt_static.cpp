// nl-engine 静态链接补丁（VENDOR.md 修改项）：上游 g_module 定义在 dllmain.cpp
//（DLL 入口赋 hModule），静态库排除 dllmain 后此符号悬空 → CrashRptApp.cpp 的
// 模块相对路径解析 LNK2001。静态语义下"本模块"= 宿主 exe，GetModuleHandle(nullptr)。
#include "stdafx.h"

HANDLE g_module = nullptr;

struct CrashRptStaticModuleInit {
    CrashRptStaticModuleInit() { g_module = ::GetModuleHandle(nullptr); }
} g_crashRptStaticModuleInit;
