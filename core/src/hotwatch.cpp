// M-EFF1：资产热重载监听基建实现（nl/core 纯 CPU 层）。
// 设计注释见 nl/core/hotwatch.hpp 头部（slangpy 分工对齐 + 去抖语义）。

#include "nl/core/hotwatch.hpp"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <system_error>

#include "nl/core/log.hpp"

namespace nl::core::hotwatch {

namespace {

// file_time_type → 裸计数。count() 在 MSVC/标准库间都是算术类型，
// 只用于同进程内比较，序列化面不存在。
std::int64_t toTicks(const std::filesystem::file_time_type& t) {
    return t.time_since_epoch().count();
}

} // namespace

bool Watcher::statMtime(const std::string& path, std::int64_t& outTicks) {
    std::error_code ec;
    const auto t = std::filesystem::last_write_time(std::filesystem::path(path), ec);
    if (ec) return false;
    outTicks = toTicks(t);
    return true;
}

std::uint32_t Watcher::add(const char* path, Kind kind, std::uint64_t key) {
    if (path == nullptr || path[0] == '\0') return 0;
    Entry e;
    e.path = path;
    e.kind = kind;
    e.key  = key;
    std::int64_t ticks = 0;
    if (!statMtime(e.path, ticks)) return 0;   // 当前不存在 = 不监听（不抛）
    e.mtimeTicks = ticks;
    e.statOk     = true;
    const std::uint32_t id = nextId_++;
    entries_.emplace(id, std::move(e));
    return id;
}

bool Watcher::remove(std::uint32_t id) { return entries_.erase(id) != 0; }

std::size_t Watcher::tick(std::vector<Event>& outEvents,
                          double nowMs,
                          double pollIntervalMs,
                          double quietMs) {
    if (entries_.empty()) return 0;
    // 节流：扫描间隔内直接空转（事件只在扫描时进入 pending）。
    if (nowMs - lastPollMs_ < pollIntervalMs) return 0;
    lastPollMs_ = nowMs;

    std::size_t fired = 0;
    for (auto& [id, e] : entries_) {
        std::int64_t cur = 0;
        const bool ok = statMtime(e.path, cur);
        if (!ok) {
            // 文件瞬时消失（编辑器原子替换的中间态）：保持旧快照，不触发。
            // 等文件回来且 mtime 与旧快照不同才走正常变化路径。
            continue;
        }
        if (!e.statOk) {
            // 文件回来了：先对齐快照，本轮不触发（避免复活即误报）。
            e.statOk     = true;
            e.mtimeTicks = cur;
            continue;
        }
        if (cur != e.mtimeTicks) {
            e.mtimeTicks   = cur;       // 快照推进（去抖期间再变也吃进来）
            e.pending      = true;
            e.lastChangeMs = nowMs;
        }
        if (e.pending && (nowMs - e.lastChangeMs) >= quietMs) {
            Event ev;
            ev.id   = id;
            ev.kind = e.kind;
            ev.key  = e.key;
            ev.path = e.path;
            outEvents.push_back(std::move(ev));
            e.pending = false;
            ++fired;
        }
    }
    if (fired > 0) {
        log::debugCh("hotwatch", "hotwatch: ", fired, " file change(s) dispatched");
    }
    return fired;
}

bool Watcher::selfTest() {
    namespace fs = std::filesystem;
    // 临时目录（唯一子目录，跑完即删）。
    std::error_code ec;
    const fs::path dir = fs::temp_directory_path(ec) / "nl_hotwatch_selftest";
    if (ec) return false;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    if (ec) return false;

    // RAII 兜底清理（断言失败路径也要清场）。
    struct Guard {
        fs::path dir;
        ~Guard() { std::error_code c; fs::remove_all(dir, c); }
    } guard{dir};

    const fs::path fileA = dir / "a.txt";
    const fs::path fileB = dir / "missing.txt";
    { std::ofstream f(fileA, std::ios::binary); f << "v0"; }
    if (!fs::exists(fileA)) return false;

    Watcher w;
    const std::uint32_t idA = w.add(fileA.string().c_str(), Kind::Texture, 7);
    if (idA == 0) return false;
    if (w.add(fileB.string().c_str(), Kind::Other, 0) != 0) return false; // 缺文件拒绝
    if (w.size() != 1) return false;

    // 1) mtime 未变：节流窗口内多次 tick 不产生事件。
    std::vector<Event> ev;
    (void)w.tick(ev, 1000.0, 0.0, 100.0);   // 强制首扫
    if (!ev.empty()) return false;
    (void)w.tick(ev, 1100.0, 0.0, 100.0);
    if (!ev.empty()) return false;

    // 2) mtime 变化但 quiet 未满：不 fire；quiet 满后 fire 一次且字段正确。
    //    直接改写 mtime（fs 可设置 last_write_time），绕过真实时钟分辨率。
    const auto newTime = fs::file_time_type::clock::now() + std::chrono::seconds(60);
    fs::last_write_time(fileA, newTime, ec);
    if (ec) return false;
    (void)w.tick(ev, 1200.0, 0.0, 100.0);   // 扫到变化 → pending，quiet 未满
    if (!ev.empty()) return false;
    (void)w.tick(ev, 1350.0, 0.0, 100.0);   // 节流吞掉（<100ms）
    (void)w.tick(ev, 1400.0, 0.0, 100.0);   // quiet 满 → fire
    if (ev.size() != 1) return false;
    if (ev[0].id != idA || ev[0].kind != Kind::Texture || ev[0].key != 7) return false;
    if (ev[0].path != fileA.string()) return false;
    ev.clear();

    // 3) remove 后不再监听；重复 remove 返回 false。
    if (!w.remove(idA)) return false;
    if (w.remove(idA)) return false;
    fs::last_write_time(fileA, newTime + std::chrono::seconds(60), ec);
    (void)w.tick(ev, 1500.0, 0.0, 100.0);
    if (!ev.empty()) return false;

    return true;
}

} // namespace nl::core::hotwatch
