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
    if (meta_)
    {
        assert(number < meta_->columnNames.size());
        return meta_->columnNames[number].c_str();
    }
    assert(number < columnNames_.size());
    return columnNames_[number].c_str();
}

Result::SizeType OdbcResultImpl::affectedRows() const noexcept
{
    return affectedRows_;
}

Result::RowSizeType OdbcResultImpl::columnNumber(const char colName[]) const
{
    const std::string_view name{colName};
    if (meta_)
    {
        auto iter = meta_->columnNamesMap.find(name);
        if (iter != meta_->columnNamesMap.end())
        {
            return iter->second;
        }
        throw RangeError(std::string("there is no column named ") + colName);
    }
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
    static const ColumnMeta dummy{};
    if (meta_)
    {
        if (column >= meta_->columnMetas.size())
            return dummy;
        return meta_->columnMetas[column];
    }
    assert(column < columnMeta_.size());
    if (column >= columnMeta_.size())
        return dummy;
    return columnMeta_[column];
}

#endif
