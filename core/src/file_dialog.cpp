#include "nl/core/file_dialog.hpp"

// M-ABS0：NFDe v1.4.1 U8 变体封装。唯一 include 第三方头的编译单元——公开头零 nfd 类型。
#if defined(_WIN32)

#include <vector>

#include "nfd.h"   // thirdparty/nativefiledialog-extended/src/include/nfd.h

namespace {

// NFDe 的 g_errorstr 是库内静态串，本身不需要释放；这里只记最近一次调用的状态。
const char* g_lastError = nullptr;

nfdwindowhandle_t makeParent(void* native) {
    nfdwindowhandle_t w{};
    if (native) {
        w.type   = NFD_WINDOW_HANDLE_TYPE_WINDOWS;   // Windows 分支：handle 即 HWND
        w.handle = native;
    }
    return w;   // 全零 = NFD_WINDOW_HANDLE_TYPE_UNSET，无 owner
}

// 把公开 POD 过滤器转成 NFDe 结构；spec 直接透传（上游要求逗号分隔、不带点）。
std::vector<nfdu8filteritem_t> buildFilters(const nl::core::FileDialogFilter* filters, int count) {
    std::vector<nfdu8filteritem_t> out;
    if (!filters || count <= 0) return out;
    out.reserve(static_cast<size_t>(count));
    for (int i = 0; i < count; ++i) {
        if (!filters[i].name || !filters[i].spec) continue;
        out.push_back(nfdu8filteritem_t{filters[i].name, filters[i].spec});
    }
    return out;
}

std::optional<std::string> takeResult(nfdresult_t r, nfdu8char_t* path) {
    if (r == NFD_OKAY && path) {
        std::string out(path);
        NFD_FreePathU8(path);
        g_lastError = nullptr;
        return out;
    }
    if (path) NFD_FreePathU8(path);
    g_lastError = (r == NFD_ERROR) ? NFD_GetError() : nullptr;   // 用户取消不算错误
    return std::nullopt;
}

} // namespace

namespace nl::core {

std::optional<std::string> openFileDialog(const FileDialogOptions& opts) {
    std::vector<nfdu8filteritem_t> filters = buildFilters(opts.filters, opts.filterCount);

    nfdopendialogu8args_t args{};
    args.filterList   = filters.empty() ? nullptr : filters.data();
    args.filterCount  = static_cast<nfdfiltersize_t>(filters.size());
    args.defaultPath  = opts.defaultPath;
    args.parentWindow = makeParent(opts.parentWindow);
    args.title        = opts.title;

    nfdu8char_t* path = nullptr;
    return takeResult(NFD_OpenDialogU8_With(&path, &args), path);
}

std::optional<std::string> saveFileDialog(const FileDialogOptions& opts) {
    std::vector<nfdu8filteritem_t> filters = buildFilters(opts.filters, opts.filterCount);

    nfdsavedialogu8args_t args{};
    args.filterList   = filters.empty() ? nullptr : filters.data();
    args.filterCount  = static_cast<nfdfiltersize_t>(filters.size());
    args.defaultPath  = opts.defaultPath;
    args.defaultName  = opts.defaultName;
    args.parentWindow = makeParent(opts.parentWindow);
    args.title        = opts.title;

    nfdu8char_t* path = nullptr;
    return takeResult(NFD_SaveDialogU8_With(&path, &args), path);
}

std::optional<std::string> pickFolderDialog(const FileDialogOptions& opts) {
    nfdpickfolderu8args_t args{};
    args.defaultPath  = opts.defaultPath;
    args.parentWindow = makeParent(opts.parentWindow);
    args.title        = opts.title;

    nfdu8char_t* path = nullptr;
    return takeResult(NFD_PickFolderU8_With(&path, &args), path);
}

const char* fileDialogLastError() {
    return g_lastError;
}

} // namespace nl::core

#else   // 非 Windows：本项目 Windows-only，保留空实现让跨平台探查不至于撞未定义符号。

namespace nl::core {

std::optional<std::string> openFileDialog(const FileDialogOptions&)   { return std::nullopt; }
std::optional<std::string> saveFileDialog(const FileDialogOptions&)   { return std::nullopt; }
std::optional<std::string> pickFolderDialog(const FileDialogOptions&) { return std::nullopt; }
const char* fileDialogLastError() { return "file dialog: unsupported platform"; }

} // namespace nl::core

#endif
