#pragma once

#include <optional>
#include <string>

// M-ABS0：原生文件/文件夹对话框（Windows IFileDialog，vendored nativefiledialog-extended v1.4.1）。
// 口径：
//   - 同步模态：调用点阻塞到用户确认/取消；返回 UTF-8 绝对路径，取消或出错返回 std::nullopt。
//   - 路径全程 UTF-8（NFDe 的 U8 变体），中文路径可直接用；不做任何 cwd 相关处理。
//   - 公开头不出现第三方类型（PIMPL 纪律同 spdlog / enet 条目），SDK 消费方零 nfd 依赖。
//   - 只读不改既有设施：不接管窗口、不改输入队列；模态期间 NVRHI 帧不推进（与 GetOpenFileName
//     时代一致的阻塞语义，调用点须自行接受停顿）。
//
// 已知限制（M-ABS0 验收记录）：
//   - 对话框的 owner 窗口由 parentWindow 决定（传 Window::nativeHandle()），空则无 owner（可能被
//     主窗遮挡）。
//   - 无法在 ctest/回归基线里自动驱动（真模态窗需要人工点击），证据走人工点击 + 面板截图。

namespace nl::core {

// 过滤器：name = 下拉里显示的名字（UTF-8，如 "场景文件"）；spec = 扩展名，逗号分隔无点（如 "glb,gltf"）。
// spec 传 "*" 表示全部文件。
struct FileDialogFilter {
    const char* name;
    const char* spec;
};

struct FileDialogOptions {
    const char* title       = nullptr;  // 对话框标题（UTF-8），空则用系统默认
    const FileDialogFilter* filters = nullptr;
    int         filterCount = 0;        // 0 = 不加过滤器（全部文件）
    const char* defaultPath = nullptr;  // 起始目录（UTF-8），空则由系统决定
    const char* defaultName = nullptr;  // 保存对话框的默认文件名（UTF-8）
    void*       parentWindow = nullptr; // 原生父窗口句柄（Windows = HWND），空则无 owner
};

// 单个文件打开。返回选中文件绝对路径（UTF-8）。
std::optional<std::string> openFileDialog(const FileDialogOptions& opts = {});

// 单个文件保存。返回用户确认的目标绝对路径（UTF-8），是否已存在/覆盖确认由系统对话框负责。
std::optional<std::string> saveFileDialog(const FileDialogOptions& opts = {});

// 选择文件夹。返回选中目录绝对路径（UTF-8，无尾分隔符，由系统给出）。
std::optional<std::string> pickFolderDialog(const FileDialogOptions& opts = {});

// 最近一次调用的失败原因（UTF-8，指向库内静态串，无需释放）；成功或用户取消时为 nullptr。
// 用户取消不算错误（返回 std::nullopt 且 lastError() == nullptr）。
const char* fileDialogLastError();

} // namespace nl::core
