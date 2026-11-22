// nl/db/db.hpp — FOOT M-F1：sqlite3 薄封装公共头（零 sqlite 符号面）。
//
// 消费者：GPF 生涯数据库移植（nl-football dbquery 层）；A 类工具 football-tools。
// PIMPL 纪律：sqlite3_* 只出现在 core/src/db/Db.cpp（见 thirdparty/sqlite3/VENDOR.md）。
// 线程模型：单连接单线程（GPF 用法即如此），不加锁——调用方保证。
//
// 错误口径：全部 bool + lastError() 字符串，无异常（对齐 nl/physics Query 的 C API 风）。

#pragma once

#include <memory>
#include <string>
#include <vector>

namespace nl::db {

// 一次表查询的平铺结果（sqlite3_get_table 语义：列名 + 逐行字符串单元格）。
struct QueryResult {
    std::vector<std::string> columns;
    std::vector<std::vector<std::string>> rows;

    std::size_t rowCount() const { return rows.size(); }
    std::size_t columnCount() const { return columns.size(); }
    // 越界返回空串；row/col 0-based。
    const std::string& at(std::size_t row, std::size_t col) const;
};

class Db {
public:
    Db();
    ~Db();

    Db(const Db&) = delete;
    Db& operator=(const Db&) = delete;

    // 打开/创建数据库文件。path 支持 ":memory:"。重复 open 会先 close。
    bool open(const std::string& path);
    void close();
    bool isOpen() const;

    // 执行无结果 SQL（CREATE/INSERT/UPDATE/DELETE，可含多语句）。失败置 lastError。
    bool exec(const std::string& sql);

    // 执行有结果查询。失败返回 false（lastError 有因）；空结果 = true + 空 columns。
    bool query(const std::string& sql, QueryResult& out);

    // 最近一次错误的可读描述；无错误时为空串。
    const std::string& lastError() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;  // forward-declared；sqlite3 数据只在此层
};

} // namespace nl::db
