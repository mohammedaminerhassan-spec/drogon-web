#include "MysqlResultImpl.h"
#include <algorithm>
#include <cassert>
#include <drogon/orm/Exception.h>

using namespace drogon::orm;

Result::SizeType MysqlResultImpl::size() const noexcept
{
    return rowsNumber_;
}

Result::RowSizeType MysqlResultImpl::columns() const noexcept
{
    return fieldsNumber_;
}

const char *MysqlResultImpl::columnName(RowSizeType number) const
{
    assert(number < fieldsNumber_);
    if (number >= 0 &&
        static_cast<size_t>(number) < fieldNames_.size())
        return fieldNames_[number].c_str();
    return "";
}

Result::SizeType MysqlResultImpl::affectedRows() const noexcept
{
    return affectedRows_;
}

Result::RowSizeType MysqlResultImpl::columnNumber(const char colName[]) const
{
    if (!fieldsMapPtr_)
        return -1;
    std::string col(colName);
    std::transform(col.begin(), col.end(), col.begin(), [](unsigned char c) {
        return tolower(c);
    });
    const auto iter = fieldsMapPtr_->find(col);
    if (iter != fieldsMapPtr_->end())
        return iter->second;
    throw RangeError(std::string("no column named ") + colName);
}

const char *MysqlResultImpl::getValue(SizeType row, RowSizeType column) const
{
    if (rowsNumber_ == 0 || fieldsNumber_ == 0)
        return NULL;
    assert(row < rowsNumber_);
    assert(column < fieldsNumber_);
    if (owned_)
    {
        const auto &cell =
            ownedData_.cells[row * fieldsNumber_ + column];
        return cell.isNull ? nullptr
                            : ownedData_.arena.data() + cell.offset;
    }
    return rowPtrs_[row][column];
}

bool MysqlResultImpl::isNull(SizeType row, RowSizeType column) const
{
    return getValue(row, column) == NULL;
}

Result::FieldSizeType MysqlResultImpl::getLength(SizeType row,
                                                 RowSizeType column) const
{
    if (rowsNumber_ == 0 || fieldsNumber_ == 0)
        return 0;
    assert(row < rowsNumber_);
    assert(column < fieldsNumber_);
    if (owned_)
    {
        const auto &cell =
            ownedData_.cells[row * fieldsNumber_ + column];
        return cell.isNull ? 0 : cell.length;
    }
    return rowLengths_[row * fieldsNumber_ + column];
}

unsigned long long MysqlResultImpl::insertId() const noexcept
{
    return insertId_;
}

const ColumnMeta &MysqlResultImpl::columnMeta(SizeType column) const
{
    return columnMeta_.at(column);
}
