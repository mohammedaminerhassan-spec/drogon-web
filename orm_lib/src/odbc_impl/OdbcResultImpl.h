#pragma once

#include "../ResultImpl.h"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <unordered_map>
#include <vector>
#if defined(DROGON_USE_ODBC)

namespace drogon
{
namespace orm
{
class OdbcConnection;

class OdbcResultImpl : public ResultImpl
{
  public:
    OdbcResultImpl() = default;
    SizeType size() const noexcept override;
    RowSizeType columns() const noexcept override;
    const char *columnName(RowSizeType number) const override;
    SizeType affectedRows() const noexcept override;
    RowSizeType columnNumber(const char colName[]) const override;
    const char *getValue(SizeType row, RowSizeType column) const override;
    bool isNull(SizeType row, RowSizeType column) const override;
    FieldSizeType getLength(SizeType row, RowSizeType column) const override;
    const ColumnMeta &columnMeta(SizeType column) const override;

  private:
    friend class OdbcConnection;
    struct PreparedMeta
    {
        std::vector<std::string> columnNames;
        detail::ColumnIndexMap columnNamesMap;
        std::vector<ColumnMeta> columnMetas;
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
        if (len > 0 && data != nullptr)
        {
            arena_.append(data, len);
        }
        arena_.push_back('\0');
        const size_t maxLen =
            static_cast<size_t>((std::numeric_limits<uint32_t>::max)());
        const size_t storedLen = len > maxLen ? maxLen : len;
        cells_.push_back(
            Cell{offset, static_cast<uint32_t>(storedLen), false});
    }
    // Streaming cell construction: SQLGetData chunks are appended straight
    // into the arena (one allocation per cell payload instead of building
    // an intermediate std::string and copying it in). beginCell() records
    // the cell slot, appendCellChunk() accumulates payload bytes, and
    // endCell() NUL-terminates the value. reserveRowCells() keeps the cell
    // vector growth-free for a full row.
    void reserveRowCells(size_t count)
    {
        cells_.reserve(cells_.size() + count);
    }
    void beginCell()
    {
        cells_.push_back(Cell{arena_.size(), 0, true});
    }
    void appendCellChunk(const char *data, size_t len)
    {
        if (len > 0 && data != nullptr)
        {
            arena_.append(data, len);
            Cell &cell = cells_.back();
            const uint64_t accumulated =
                static_cast<uint64_t>(cell.length) + len;
            const uint64_t maxLen =
                (std::numeric_limits<uint32_t>::max)();
            cell.length = static_cast<uint32_t>(
                accumulated > maxLen ? maxLen : accumulated);
        }
    }
    void endCell(bool isNull)
    {
        if (isNull)
        {
            return;
        }
        cells_.back().isNull = false;
        arena_.push_back('\0');
    }
    void discardCell()
    {
        cells_.pop_back();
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
    std::vector<ColumnMeta> columnMeta_;
    size_t affectedRows_{0};
};
}
}

#endif
