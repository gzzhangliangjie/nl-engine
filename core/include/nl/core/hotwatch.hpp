#pragma once

// M-EFF1：资产热重载监听基建（nl/core 纯 CPU 层，零图形 API、零线程）。
//
// 结构对齐 slangpy（shader-slang 官方生态）Hot Reload System 的双件套分工：
//   - FileSystemWatcher（对应本文件 Watcher）：文件变化检测 + 事件队列 + 去抖。
//     slangpy Windows/macOS 后端就是 mtime 轮询（后台线程 100ms 周期）+ 可配置
//     延迟去抖（默认 1000ms）；本仓简化为主循环 tick 式轮询（不挂线程，
//     viewer 每帧 tick 一次），去抖语义相同（quiet period）。
//   - HotReload 协调器（renderer 侧，不在本文件）：消费 tick 事件，按 kind
//     重读字节码/纹理并重建受影响的 PSO/binding；编译失败保留旧资源
//     （w-slang 铁律：keeping the previous pipeline on any error）。
//
// 为什么不用 ReadDirectoryChangesW/inotify：轮询实现与平台解耦、测试可控
// （无异步句柄生命周期），对帧驱动应用每帧 tick 的延迟足够（≤1s）；
// slangpy 非 Linux 平台同样选 polling。
//
// mtime 快照以 file_time_type::clock::rep 裸计数存储（比较/登记用），
// 不对外暴露 std::filesystem 类型——公开头只含 POD + std 容器（PIMPL 纪律）。

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace nl::core::hotwatch {

// 变化来源分类（消费方按 kind 路由到对应重载通道）。
enum class Kind : std::uint8_t {
    Shader,    // 字节码（.spv/.dxil）变化 → 重读 blob + 重建受影响 PSO
    Texture,   // png/ktx2 变化 → 原位纹理替换 + binding 更新
    Scene,     // 场景 json 变化 → World 重反序列化 + GPU 重提交
    Document,  // rml 文档变化 → loadDocument 通道重建
    Other,
    ShaderSource,  // M-EFF1.6：.slang 源文件变化 → worker 直调 slangc 重编 blob
};

// 一次已去抖的变化事件（tick 返回时产生）。
struct Event {
    std::uint32_t id   = 0;   // watch 条目 id（add 返回值）
    Kind          kind = Kind::Other;
    std::uint64_t key  = 0;   // 消费方路由 key（如纹理槽位 / shader 枚举值）
    std::string   path;       // 注册时的路径原样（log 与二次校验用）
};

// mtime 轮询 watcher。单线程约定：add/remove/tick 必须在同一线程调用
// （viewer 主循环）；不做加锁——挂后台线程是后续优化，不是首版范围。
class Watcher {
public:
    // 注册监听文件。成功返回条目 id（>=1）；路径为空/文件当前不存在返回 0
    // （不抛异常，调用方自查）。注册时对当前 mtime 做快照。
    std::uint32_t add(const char* path, Kind kind, std::uint64_t key);

    // 注销；返回是否确有此 id。
    bool remove(std::uint32_t id);

    std::size_t size() const { return entries_.size(); }

    // 每帧（或定时）调用。
    //   nowMs：单调毫秒时钟（消费方持有，测试可注入）。
    //   pollIntervalMs：两次全量 mtime 扫描的最小间隔（节流）。
    //   quietMs：变化后需静默该时长才上报（编辑器连续写入去抖）。
    // 产生的事件追加到 outEvents；返回本 tick 追加条数。
    std::size_t tick(std::vector<Event>& outEvents,
                     double nowMs,
                     double pollIntervalMs = 200.0,
                     double quietMs = 400.0);

    // 纯 CPU 自检：注册/快照/mtime 未变不 fire/变化后 quiet 满 fire/
    // remove 幂等。写临时文件，供 viewer --selftest 调用。
    static bool selfTest();

private:
    struct Entry {
        std::string   path;
        Kind          kind         = Kind::Other;
        std::uint64_t key          = 0;
        std::int64_t  mtimeTicks   = 0;   // 最后确认的 mtime 裸计数
        bool          statOk       = false; // 上次 stat 是否成功
        bool          pending      = false; // 已观察到变化，等 quiet
        double        lastChangeMs = 0.0;  // 最近一次观察到变化的时间
    };

    std::unordered_map<std::uint32_t, Entry> entries_;
    std::uint32_t nextId_     = 1;
    double        lastPollMs_ = -1e300;  // 上次全量扫描时间（初值强制首扫）

    // 读当前 mtime 裸计数；文件不可读返回 false。
    static bool statMtime(const std::string& path, std::int64_t& outTicks);
};

} // namespace nl::core::hotwatch
