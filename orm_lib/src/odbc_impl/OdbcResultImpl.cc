#if defined(DROGON_USE_ODBC)

#include "OdbcResultImpl.h"
#include <algorithm>
#include <cassert>
#include <drogon/orm/Exception.h>

using namespace drogon::orm;

Result::SizeType OdbcResultImpl::size() const noexcept
{
    if (columnCount_ == 0)
        return 0;
    return cells_.size() / columnCount_;
}

Result::RowSizeType OdbcResultImpl::columns() const noexcept
{
    return static_cast<RowSizeType>(columnCount_);
}

const char *OdbcResultImpl::columnName(RowSizeType number) const
{
    assert(number < columnNames_.size());
    return columnNames_[number].c_str();
}

Result::SizeType OdbcResultImpl::affectedRows() const noexcept
{
    return affectedRows_;
}

Result::RowSizeType OdbcResultImpl::columnNumber(const char colName[]) const
{
    auto name = std::string(colName);
    std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) {
        return tolower(c);
    });
    auto iter = columnNamesMap_.find(name);
    if (iter != columnNamesMap_.end())
    {
        return iter->second;
    }
    throw RangeError(std::string("there is no column named ") + colName);
}

const char *OdbcResultImpl::getValue(SizeType row, RowSizeType column) const
{
    const auto &cell = cellAt(row, column);
    return cell.isNull ? nullptr : arena_.data() + cell.offset;
}

bool OdbcResultImpl::isNull(SizeType row, RowSizeType column) const
{
    return cellAt(row, column).isNull;
}

Result::FieldSizeType OdbcResultImpl::getLength(SizeType row,
                                                RowSizeType column) const
{
    const auto &cell = cellAt(row, column);
    return cell.isNull ? 0 : cell.length;
}

const ColumnMeta &OdbcResultImpl::columnMeta(SizeType column) const
{
    assert(column < columnMeta_.size());
    static const ColumnMeta dummy{};
    if (column >= columnMeta_.size())
        return dummy;
    return columnMeta_[column];
}

#endif
