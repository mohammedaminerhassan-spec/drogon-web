#pragma once

#include <drogon/exports.h>
#include <json/json.h>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace drogon
{
namespace nosql
{
class ClickHouseClientImpl;
class DROGON_EXPORT ClickHouseResult
{
  public:
    ClickHouseResult() = default;
    explicit ClickHouseResult(std::vector<Json::Value> rows)
        : rows_(std::move(rows)), ok_(true)
    {
    }

    bool ok() const noexcept
    {
        return ok_;
    }
    explicit operator bool() const noexcept
    {
        return ok_;
    }
    const std::vector<Json::Value> &rows() const noexcept
    {
        return rows_;
    }
    size_t size() const noexcept
    {
        return rows_.size();
    }
    bool empty() const noexcept
    {
        return rows_.empty();
    }
    const Json::Value &operator[](size_t index) const
    {
        return rows_.at(index);
    }

    int64_t rowsRead() const noexcept
    {
        return rowsRead_;
    }
    int64_t rowsWritten() const noexcept
    {
        return rowsWritten_;
    }
    int64_t affectedRows() const noexcept
    {
        return rowsWritten_ > 0 ? rowsWritten_ : rowsRead_;
    }
    int httpStatusCode() const noexcept
    {
        return httpStatus_;
    }

  public:
    friend class ClickHouseClientImpl;
    void setOk(bool ok) noexcept
    {
        ok_ = ok;
    }
    void setRows(std::vector<Json::Value> rows)
    {
        rows_ = std::move(rows);
    }
    void setRowsRead(int64_t rows) noexcept
    {
        rowsRead_ = rows;
    }
    void setRowsWritten(int64_t rows) noexcept
    {
        rowsWritten_ = rows;
    }
    void setHttpStatusCode(int status) noexcept
    {
        httpStatus_ = status;
    }

  private:
    std::vector<Json::Value> rows_;
    int64_t rowsRead_{0};
    int64_t rowsWritten_{0};
    int httpStatus_{0};
    bool ok_{false};
};

using ClickHouseResultCallback =
    std::function<void(const ClickHouseResult &)>;
}
}
