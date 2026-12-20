#include "Sqlite3ResultImpl.h"
#include <algorithm>
#include <cassert>
#include <drogon/orm/Exception.h>

using namespace drogon::orm;

Result::SizeType Sqlite3ResultImpl::size() const noexcept
{
    if (columnCount_ == 0)
        return 0;
    return cells_.size() / columnCount_;
}

Result::RowSizeType Sqlite3ResultImpl::columns() const noexcept
{
    return cells_.empty() ? 0 : static_cast<RowSizeType>(columnCount_);
}

const char *Sqlite3ResultImpl::columnName(RowSizeType number) const
{
    if (meta_)
    {
        assert(number < meta_->columnNames.size());
        return meta_->columnNames[number].c_str();
    }
    assert(number < columnNames_.size());
    return columnNames_[number].c_str();
}

Result::SizeType Sqlite3ResultImpl::affectedRows() const noexcept
{
    return affectedRows_;
}

Result::RowSizeType Sqlite3ResultImpl::columnNumber(const char colName[]) const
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

const char *Sqlite3ResultImpl::getValue(SizeType row, RowSizeType column) const
{
    const auto &cell = cellAt(row, column);
    return cell.isNull ? nullptr : arena_.data() + cell.offset;
}

bool Sqlite3ResultImpl::isNull(SizeType row, RowSizeType column) const
{
    return cellAt(row, column).isNull;
}

Result::FieldSizeType Sqlite3ResultImpl::getLength(SizeType row,
                                                   RowSizeType column) const
{
    const auto &cell = cellAt(row, column);
    return cell.isNull ? 0 : cell.length;
}

unsigned long long Sqlite3ResultImpl::insertId() const noexcept
{
    return insertId_;
}
