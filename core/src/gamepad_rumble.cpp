#include "nl/core/gamepad.hpp"

// M-ABS1：XInput 震动实现。唯一 include <xinput.h> 的编译单元。
#if defined(_WIN32)

#include <cmath>
#include <cstdint>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <xinput.h>

namespace {

constexpr int kMaxSlots = XUSER_MAX_COUNT;   // 4

// 每槽上一次下发的量（已量化到 0..65535）。0xFFFFFFFF = 尚未下发过，强制首帧发送。
std::uint32_t g_lastLow[kMaxSlots]  = {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu};
std::uint32_t g_lastHigh[kMaxSlots] = {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu};

bool validSlot(int slot) { return slot >= 0 && slot < kMaxSlots; }

// float[0,1] -> WORD[0,65535]；NaN/越界一律收敛到合法区间（NaN 当 0）。
std::uint32_t quantize(float v) {
    if (!std::isfinite(v) || v <= 0.0f) return 0u;
    if (v >= 1.0f) return 65535u;
    return static_cast<std::uint32_t>(v * 65535.0f + 0.5f);
}

} // namespace

namespace nl::core::gamepad {

bool setRumble(int slot, float lowFreq, float highFreq) {
    if (!validSlot(slot)) return false;

    const std::uint32_t lo = quantize(lowFreq);
    const std::uint32_t hi = quantize(highFreq);
    if (lo == g_lastLow[slot] && hi == g_lastHigh[slot]) return true;   // 幂等去重

    XINPUT_VIBRATION vib{};
    vib.wLeftMotorSpeed  = static_cast<WORD>(lo);
    vib.wRightMotorSpeed = static_cast<WORD>(hi);
    if (XInputSetState(static_cast<DWORD>(slot), &vib) != ERROR_SUCCESS) {
        // 设备不在位：清缓存，插回后同值也能立刻生效。
        g_lastLow[slot] = g_lastHigh[slot] = 0xFFFFFFFFu;
        return false;
    }
    g_lastLow[slot]  = lo;
    g_lastHigh[slot] = hi;
    return true;
}

void stopRumble(int slot) {
    (void)setRumble(slot, 0.0f, 0.0f);
}

void stopAllRumble() {
    for (int s = 0; s < kMaxSlots; ++s) stopRumble(s);
}

bool isConnected(int slot) {
    if (!validSlot(slot)) return false;
    XINPUT_STATE st{};
    return XInputGetState(static_cast<DWORD>(slot), &st) == ERROR_SUCCESS;
}

} // namespace nl::core::gamepad

#else   // 非 Windows：本项目 Windows-only，保留空实现避免未定义符号。

namespace nl::core::gamepad {

bool setRumble(int, float, float) { return false; }
void stopRumble(int) {}
void stopAllRumble() {}
bool isConnected(int) { return false; }

} // namespace nl::core::gamepad

#endif
