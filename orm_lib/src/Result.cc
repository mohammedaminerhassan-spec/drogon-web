#include "ResultImpl.h"
#include <cassert>
#include <drogon/orm/Result.h>
#include <drogon/orm/ResultIterator.h>
#include <drogon/orm/Row.h>
#include <drogon/orm/Exception.h>

using namespace drogon::orm;

Result::ConstIterator Result::begin() const noexcept
{
    return ConstIterator(*this, (SizeType)0);
}

Result::ConstIterator Result::cbegin() const noexcept
{
    return begin();
}

Result::ConstIterator Result::end() const noexcept
{
    return ConstIterator(*this, size());
}

Result::ConstIterator Result::cend() const noexcept
{
    return end();
}

Result::ConstReverseIterator Result::rbegin() const
{
    return ConstReverseResultIterator(end());
}

Result::ConstReverseIterator Result::crbegin() const
{
    return rbegin();
}

Result::ConstReverseIterator Result::rend() const
{
    return ConstReverseResultIterator(begin());
}

Result::ConstReverseIterator Result::crend() const
{
    return rend();
}

Result::ConstIterator Result::ConstReverseIterator::base() const noexcept
{
    iterator_type tmp(*this);
    return ++tmp;
}

Result::Reference Result::front() const noexcept
{
    return Row(*this, 0);
}

Result::Reference Result::back() const noexcept
{
    return Row(*this, size() - 1);
}

Result::Reference Result::operator[](SizeType index) const noexcept
{
    assert(index < size());
    return Row(*this, index);
}

Result::Reference Result::at(SizeType index) const
{
    if (index >= size())
        throw RangeError("Result index is out of range");
    return operator[](index);
}

ConstResultIterator ConstResultIterator::operator++(int)
{
    ConstResultIterator old(*this);
    ++index_;
    return old;
}

ConstResultIterator ConstResultIterator::operator--(int)
{
    ConstResultIterator old(*this);
    --index_;
    return old;
}

ConstReverseResultIterator ConstReverseResultIterator::operator++(int)
{
    ConstReverseResultIterator old(*this);
    iterator_type::operator--();
    return old;
}

ConstReverseResultIterator ConstReverseResultIterator::operator--(int)
{
    ConstReverseResultIterator old(*this);
    iterator_type::operator++();
    return old;
}

// A Result can be default/null (Result(nullptr) is used as a sentinel by
// the ORM layer); dereferencing resultPtr_ unguarded would segfault, so
// every accessor below treats a null result as an empty one, consistent
// with valueView()'s existing check.

Result::SizeType Result::size() const noexcept
{
    return resultPtr_ ? resultPtr_->size() : 0;
}

void Result::swap(Result &other) noexcept
{
    resultPtr_.swap(other.resultPtr_);
}

Result::RowSizeType Result::columns() const noexcept
{
    return resultPtr_ ? resultPtr_->columns() : 0;
}

const char *Result::columnName(Result::RowSizeType number) const
{
    return resultPtr_ ? resultPtr_->columnName(number) : nullptr;
}

Result::SizeType Result::affectedRows() const noexcept
{
    return resultPtr_ ? resultPtr_->affectedRows() : 0;
}

Result::RowSizeType Result::columnNumber(const char colName[]) const
{
    if (!resultPtr_)
    {
        throw RangeError(std::string("no column named ") + colName);
    }
    return resultPtr_->columnNumber(colName);
}

const char *Result::getValue(Result::SizeType row,
                             Result::RowSizeType column) const
{
    return resultPtr_ ? resultPtr_->getValue(row, column) : nullptr;
}

bool Result::isNull(Result::SizeType row, Result::RowSizeType column) const
{
    return resultPtr_ ? resultPtr_->isNull(row, column) : true;
}

std::string_view Result::valueView(SizeType row, RowSizeType column) const
{
    if (!resultPtr_ || isNull(row, column))
    {
        return std::string_view{};
    }
    const char *value = getValue(row, column);
    if (value == nullptr)
    {
        return std::string_view{};
    }
    return std::string_view{value, getLength(row, column)};
}

Result::FieldSizeType Result::getLength(Result::SizeType row,
                                        Result::RowSizeType column) const
{
    return resultPtr_ ? resultPtr_->getLength(row, column) : 0;
}

unsigned long long Result::insertId() const noexcept
{
    return resultPtr_ ? resultPtr_->insertId() : 0;
}

SqlType Result::getSqlType(SizeType column) const
{
    if (!resultPtr_)
    {
        throw RangeError("No column metadata in a null Result");
    }
    return resultPtr_->columnMeta(column).type;
}

const std::string &Result::getNativeTypeName(SizeType column) const
{
    if (!resultPtr_)
    {
        throw RangeError("No column metadata in a null Result");
    }
    return resultPtr_->columnMeta(column).nativeType;
}

int Result::getColumnLength(SizeType column) const
{
    if (!resultPtr_)
    {
        throw RangeError("No column metadata in a null Result");
    }
    return resultPtr_->columnMeta(column).length.value_or(0);
}

int Result::getPrecision(SizeType column) const
{
    if (!resultPtr_)
    {
        throw RangeError("No column metadata in a null Result");
    }
    return resultPtr_->columnMeta(column).precision.value_or(0);
}

int Result::getScale(SizeType column) const
{
    if (!resultPtr_)
    {
        throw RangeError("No column metadata in a null Result");
    }
    return resultPtr_->columnMeta(column).scale.value_or(0);
}

bool Result::isNullable(SizeType column) const
{
    if (!resultPtr_)
    {
        throw RangeError("No column metadata in a null Result");
    }
    return resultPtr_->columnMeta(column).nullable;
}

bool Result::isUnsigned(SizeType column) const
{
    if (!resultPtr_)
    {
        throw RangeError("No column metadata in a null Result");
    }
    return resultPtr_->columnMeta(column).unsigned_;
}

int Result::oid(RowSizeType column) const noexcept
{
    return resultPtr_ ? resultPtr_->oid(column) : 0;
}

Result &Result::operator=(const Result &r) noexcept
{
    resultPtr_ = r.resultPtr_;
    return *this;
}

Result &Result::operator=(Result &&r) noexcept
{
    resultPtr_ = std::move(r.resultPtr_);
    return *this;
}
