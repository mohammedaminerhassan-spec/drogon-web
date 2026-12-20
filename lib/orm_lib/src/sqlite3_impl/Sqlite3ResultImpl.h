#pragma once

#include "../ResultImpl.h"

#include <sqlite3.h>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace drogon
{
namespace orm
{
class Sqlite3ResultImpl : public ResultImpl
{
  public:
    Sqlite3ResultImpl() = default;
    SizeType size() const noexcept override;
    RowSizeType columns() const noexcept override;
    const char *columnName(RowSizeType number) const override;
    SizeType affectedRows() const noexcept override;
    RowSizeType columnNumber(const char colName[]) const override;
    const char *getValue(SizeType row, RowSizeType column) const override;
    bool isNull(SizeType row, RowSizeType column) const override;
    FieldSizeType getLength(SizeType row, RowSizeType column) const override;
    unsigned long long insertId() const noexcept override;

  private:
    friend class Sqlite3Connection;
    struct PreparedMeta
    {
        std::vector<std::string> columnNames;
        detail::ColumnIndexMap columnNamesMap;
    };
    struct Cell
    {
        size_t offset{0};
        uint32_t length{0};
        bool isNull{true};
    };

    void setColumnCount(size_t count)
    {
        columnCount_ = count;
    }
    void appendNullCell()
    {
        cells_.push_back(Cell{});
    }
    void appendCell(const char *data, size_t len)
    {
        const size_t offset = arena_.size();
        if (len > 0)
        {
            arena_.append(data, len);
        }
        arena_.push_back('\0');
        cells_.push_back(Cell{offset, static_cast<uint32_t>(len), false});
    }
    const Cell &cellAt(SizeType row, RowSizeType column) const
    {
        return cells_[row * columnCount_ + column];
    }

    std::string arena_;
    std::vector<Cell> cells_;
    size_t columnCount_{0};
    std::shared_ptr<const PreparedMeta> meta_;
    std::vector<std::string> columnNames_;
    detail::ColumnIndexMap columnNamesMap_;
    size_t affectedRows_{0};
    size_t insertId_{0};
};
}
}
