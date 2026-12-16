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
    // RowSizeType is unsigned: the >= 0 test is a tautology (removed;
    // gcc -Wtype-limits). The upper-bound check below is the real guard.
    if (meta_ && static_cast<size_t>(number) < meta_->fieldNames.size())
        return meta_->fieldNames[number].c_str();
    return "";
}

Result::SizeType MysqlResultImpl::affectedRows() const noexcept
{
    return affectedRows_;
}

Result::RowSizeType MysqlResultImpl::columnNumber(const char colName[]) const
{
    if (!meta_ || !meta_->fieldsMap)
    {
        throw RangeError(std::string("no column named ") + colName);
    }
    const auto iter = meta_->fieldsMap->find(std::string_view{colName});
    if (iter != meta_->fieldsMap->end())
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
    static const ColumnMeta dummy{};
    if (!meta_)
    {
        return dummy;
    }
    // std::vector::at() would throw std::out_of_range, which is not a
    // DrogonDbException and escapes the ORM error contract; report a bad
    // column as RangeError like columnNumber() does.
    if (column >= meta_->columnMetas.size())
    {
        throw RangeError("No column at index " + std::to_string(column));
    }
    return meta_->columnMetas[column];
}
