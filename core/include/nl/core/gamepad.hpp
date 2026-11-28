#pragma once

// M-ABS1：手柄震动（XInput，Windows 系统 API；不引第三方库）
//
// 口径与边界：
//   - 只做 XInput（Xbox 兼容手柄，覆盖市面绝大多数）。DualSense/DualShock 的 HD 震动与
//     自适应扳机需 hidapi + DS5 输出报告组包，列二期，不在本头文件承诺。
//   - slot = XInput 用户槽位 0..3。**GLFW 的 joystick id 不等于 XInput 槽位**：GLFW 在
//     XInput 端口 0..3 上按序分配空闲 jid，但要先探测 DirectInput 设备，DInput 设备先占
//     槽时 XInput 手柄的 jid 会后移（vendored glfw 3.5.0 `win32_joystick.c:533` 把真实
//     XInput 索引存在私有 `win32.index`，公开 API 不暴露）。故本层按槽位寻址，调用方自己
//     决定「主手柄是哪个槽」（单手柄场景 = 0）；不做 jid→slot 的猜测式映射。
//   - 幂等去重：同值重复设置不重发（XInputSetState 每次都是设备 IO，每帧无脑调用是浪费）。
//   - 非线程安全：约定主线程调用（与 InputState / Console 同口径）。
//   - 公开头零 Windows 类型（PIMPL 纪律同 spdlog / enet / NFDe 条目），SDK 消费方无 xinput.h。

namespace nl::core::gamepad {

// 设置某槽位的震动强度。lowFreq = 低频（大马达，撞击/引擎感），highFreq = 高频（小马达，细碎感）。
// 取值 [0,1]，越界 clamp；非有限值（NaN）当 0 处理。
// 返回 false = 该槽位当前无可用手柄（或系统调用失败），true = 已下发/已幂等跳过。
bool setRumble(int slot, float lowFreq, float highFreq);

// 停止某槽位震动（等价 setRumble(slot, 0, 0)）。无手柄时静默。
void stopRumble(int slot);

// 停止全部 4 个槽位（退出/失焦/暂停时用；无手柄槽静默跳过）。
void stopAllRumble();

// 该槽位是否有可用手柄（XInputGetState 成功）。
bool isConnected(int slot);

} // namespace nl::core::gamepad
