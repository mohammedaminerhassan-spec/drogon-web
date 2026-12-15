#pragma once

#include <drogon/orm/Result.h>
#include <ultrantor/utils/NonCopyable.h>
#include <cstddef>
#include <string>
#include <string_view>
#include <unordered_map>

namespace drogon
{
namespace orm
{
namespace detail
{
// Case-insensitive hash/eq with transparent heterogeneous lookup, so
// columnNumber(string_view) needs no lowercase copy/allocation.
struct CaseInsensitiveHash
{
    using is_transparent = void;
    size_t operator()(std::string_view value) const noexcept
    {
        size_t hash = 1469598103934665603ull;
        for (unsigned char c : value)
        {
            if (c >= 'A' && c <= 'Z')
            {
                c = static_cast<unsigned char>(c - 'A' + 'a');
            }
            hash ^= c;
            hash *= 1099511628211ull;
        }
        return hash;
    }
};
struct CaseInsensitiveEq
{
    using is_transparent = void;
    bool operator()(std::string_view lhs, std::string_view rhs) const noexcept
    {
        if (lhs.size() != rhs.size())
        {
            return false;
        }
        for (size_t i = 0; i < lhs.size(); ++i)
        {
            unsigned char a = static_cast<unsigned char>(lhs[i]);
            unsigned char b = static_cast<unsigned char>(rhs[i]);
            if (a >= 'A' && a <= 'Z')
            {
                a = static_cast<unsigned char>(a - 'A' + 'a');
            }
            if (b >= 'A' && b <= 'Z')
            {
                b = static_cast<unsigned char>(b - 'A' + 'a');
            }
            if (a != b)
            {
                return false;
            }
        }
        return true;
    }
};
using ColumnIndexMap =
    std::unordered_map<std::string,
                       size_t,
                       CaseInsensitiveHash,
                       CaseInsensitiveEq>;
}  // namespace detail

class ResultImpl : public ultrantor::NonCopyable
{
  public:
    ResultImpl() = default;
    using SizeType = Result::SizeType;
    using RowSizeType = Result::RowSizeType;
    using FieldSizeType = Result::FieldSizeType;
    virtual SizeType size() const noexcept = 0;
    virtual RowSizeType columns() const noexcept = 0;
    virtual const char *columnName(RowSizeType Number) const = 0;
    virtual SizeType affectedRows() const noexcept = 0;
    virtual RowSizeType columnNumber(const char colName[]) const = 0;
    virtual const char *getValue(SizeType row, RowSizeType column) const = 0;
    virtual bool isNull(SizeType row, RowSizeType column) const = 0;
    virtual FieldSizeType getLength(SizeType row, RowSizeType column) const = 0;

    virtual const ColumnMeta &columnMeta(SizeType column) const
    {
        (void)column;
        static const ColumnMeta dummy{};
        return dummy;
    }

    virtual unsigned long long insertId() const noexcept
    {
        return 0;
    }

    virtual int oid(RowSizeType column) const
    {
        (void)column;
        return 0;
    }

    virtual ~ResultImpl()
    {
    }
};

}
}
