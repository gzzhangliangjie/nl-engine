// M-EFF0：mimalloc 全局堆接管（唯一 TU，见 thirdparty/mimalloc/VENDOR.md）。
//
// 接法照 Carrot core/core/allocators/LowLevelMemoryAllocations.cpp 的口径：
//   - 本 TU 定义 operator new/delete 全变体，链接期覆盖 MSVC CRT 默认堆；
//   - mimalloc-static 以 MI_OVERRIDE=OFF 静态链（不接管 CRT malloc 层）：
//     本 exe 内所有 TU（含第三方静态库 obj）的 operator new/delete 经链接期符号
//     覆盖全部落到 mimalloc；裸 malloc/calloc/realloc 调用仍走 CRT 堆 ——
//     混合堆边界（malloc/new 不得交叉释放）审计见 M-EFF0 验收纪要；
//   - ASAN 构建（NL_USE_ASAN）不编本 TU、不链 mimalloc（CMake 闸），整体回退默认堆。
//
// 本 TU 是 mimalloc 符号在业务代码中的唯一出现点（PIMPL 纪律）：
// 公开头零 mimalloc 类型，其他 TU 不得 include mimalloc.h。
#include <mimalloc.h>

#include <new>
#include <cstddef>

#if defined(NL_USE_DEFAULT_ALLOCATOR)
// ASAN 或显式逃生口：本 TU 不产出任何符号，CRT/ASAN 默认堆原样生效。
#else // !NL_USE_DEFAULT_ALLOCATOR

// ---- 抛异常版 new ----
void* operator new(std::size_t count) {
    void* p = mi_new(count);
    if (!p) { throw std::bad_alloc(); }
    return p;
}
void* operator new[](std::size_t count) {
    void* p = mi_new(count);
    if (!p) { throw std::bad_alloc(); }
    return p;
}
void* operator new(std::size_t count, const std::nothrow_t&) noexcept {
    return mi_new_nothrow(count);
}
void* operator new[](std::size_t count, const std::nothrow_t&) noexcept {
    return mi_new_nothrow(count);
}

// ---- 对齐版 new（C++17 aligned new）----
void* operator new(std::size_t count, std::align_val_t al) {
    void* p = mi_new_aligned(count, static_cast<std::size_t>(al));
    if (!p) { throw std::bad_alloc(); }
    return p;
}
void* operator new[](std::size_t count, std::align_val_t al) {
    void* p = mi_new_aligned(count, static_cast<std::size_t>(al));
    if (!p) { throw std::bad_alloc(); }
    return p;
}
void* operator new(std::size_t count, std::align_val_t al, const std::nothrow_t&) noexcept {
    return mi_new_aligned_nothrow(count, static_cast<std::size_t>(al));
}
void* operator new[](std::size_t count, std::align_val_t al, const std::nothrow_t&) noexcept {
    return mi_new_aligned_nothrow(count, static_cast<std::size_t>(al));
}

// ---- delete（常规 + sized）----
void operator delete(void* p) noexcept { mi_free(p); }
void operator delete[](void* p) noexcept { mi_free(p); }
void operator delete(void* p, std::size_t) noexcept { mi_free(p); }
void operator delete[](void* p, std::size_t) noexcept { mi_free(p); }

// ---- delete nothrow（与 nothrow new 配对）----
void operator delete(void* p, const std::nothrow_t&) noexcept { mi_free(p); }
void operator delete[](void* p, const std::nothrow_t&) noexcept { mi_free(p); }

// ---- delete 对齐版（常规 + sized + nothrow）----
void operator delete(void* p, std::align_val_t al) noexcept {
    (void)al; // mimalloc mi_free 对齐信息自持（页大小类），对齐参数仅供 ABI 匹配
    mi_free(p);
}
void operator delete[](void* p, std::align_val_t al) noexcept {
    (void)al; mi_free(p);
}
void operator delete(void* p, std::size_t, std::align_val_t al) noexcept {
    (void)al; mi_free(p);
}
void operator delete[](void* p, std::size_t, std::align_val_t al) noexcept {
    (void)al; mi_free(p);
}
void operator delete(void* p, std::align_val_t al, const std::nothrow_t&) noexcept {
    (void)al; mi_free(p);
}
void operator delete[](void* p, std::align_val_t al, const std::nothrow_t&) noexcept {
    (void)al; mi_free(p);
}

#endif // NL_USE_DEFAULT_ALLOCATOR
