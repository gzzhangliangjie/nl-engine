// Db.cpp — FOOT M-F1：nl/db PIMPL 实现。
// core 内唯一允许出现 sqlite3_* 符号的 TU（thirdparty/sqlite3/VENDOR.md 纪律）。
// GPF 用法即 sqlite3_get_table 平铺查询，此处保持同语义以便 dbquery 逻辑逐行移植。

#include "nl/db/db.hpp"

#include <sqlite3.h>

#include <memory>
#include <utility>

namespace nl::db {

const std::string& QueryResult::at(std::size_t row, std::size_t col) const {
    static const std::string kEmpty;
    if (row >= rows.size() || col >= rows[row].size()) return kEmpty;
    return rows[row][col];
}

struct Db::Impl {
    sqlite3* handle = nullptr;
    std::string lastError;

    void setError(const char* msg, const char* fallback) {
        lastError = msg ? msg : (fallback ? fallback : "unknown sqlite error");
    }
};

Db::Db() : impl_(std::make_unique<Impl>()) {}
Db::~Db() { close(); }

bool Db::open(const std::string& path) {
    close();
    impl_->lastError.clear();
    const int rc = sqlite3_open_v2(path.c_str(), &impl_->handle,
                                   SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr);
    if (rc != SQLITE_OK) {
        impl_->setError(impl_->handle ? sqlite3_errmsg(impl_->handle) : nullptr,
                        "sqlite3_open_v2 failed");
        close();
        return false;
    }
    (void)sqlite3_busy_timeout(impl_->handle, 3000);
    return true;
}

void Db::close() {
    if (impl_->handle) {
        sqlite3_close_v2(impl_->handle);
        impl_->handle = nullptr;
    }
}

bool Db::isOpen() const { return impl_->handle != nullptr; }

bool Db::exec(const std::string& sql) {
    if (!impl_->handle) {
        impl_->lastError = "db not open";
        return false;
    }
    impl_->lastError.clear();
    char* msg = nullptr;
    const int rc = sqlite3_exec(impl_->handle, sql.c_str(), nullptr, nullptr, &msg);
    if (rc != SQLITE_OK) {
        impl_->setError(msg, "sqlite3_exec failed");
        sqlite3_free(msg);
        return false;
    }
    sqlite3_free(msg);
    return true;
}

bool Db::query(const std::string& sql, QueryResult& out) {
    if (!impl_->handle) {
        impl_->lastError = "db not open";
        return false;
    }
    impl_->lastError.clear();
    out.columns.clear();
    out.rows.clear();

    char** table = nullptr;
    int rowCount = 0;
    int colCount = 0;
    char* msg = nullptr;
    const int rc = sqlite3_get_table(impl_->handle, sql.c_str(), &table, &rowCount, &colCount, &msg);
    if (rc != SQLITE_OK) {
        impl_->setError(msg, "sqlite3_get_table failed");
        sqlite3_free(msg);
        return false;
    }
    sqlite3_free(msg);

    // get_table 布局：首行列名，其后 rowCount × colCount 个单元格（可能为 nullptr）。
    if (colCount > 0) {
        out.columns.reserve(static_cast<std::size_t>(colCount));
        for (int c = 0; c < colCount; ++c) {
            out.columns.emplace_back(table[c] ? table[c] : "");
        }
        out.rows.reserve(static_cast<std::size_t>(rowCount));
        for (int r = 0; r < rowCount; ++r) {
            std::vector<std::string> row;
            row.reserve(static_cast<std::size_t>(colCount));
            for (int c = 0; c < colCount; ++c) {
                const char* cell = table[(static_cast<std::size_t>(r) + 1) * colCount + c];
                row.emplace_back(cell ? cell : "");
            }
            out.rows.push_back(std::move(row));
        }
    }
    sqlite3_free_table(table);
    return true;
}

const std::string& Db::lastError() const { return impl_->lastError; }

} // namespace nl::db
