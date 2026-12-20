#pragma once

#include <drogon/orm/FilterBuilder.h>
#include <string>

namespace drogon
{
namespace orm
{
template <typename T>
class QueryBuilder : public FilterBuilder<T, true>
{
    inline const std::string &getTableName() const
    {
        return this->from_.empty() ? T::tableName : this->from_;
    }
    static bool isPlainQualifiedIdentifier(const std::string &identifier)
    {
        return isValidSqlIdentifier(identifier) &&
               identifier.front() != '.' && identifier.back() != '.' &&
               identifier.find("..") == std::string::npos;
    }

    static void assertValidTableName(const std::string &table)
    {
        if (!isPlainQualifiedIdentifier(table))
        {
            throw UsageError("Invalid table name: `" + table + "`");
        }
    }
    static void assertValidSelectColumns(const std::string &columns)
    {
        std::string::size_type start = 0;
        while (true)
        {
            auto comma = columns.find(',', start);
            auto token = columns.substr(
                start,
                comma == std::string::npos ? std::string::npos
                                           : comma - start);
            auto first = token.find_first_not_of(" \t\r\n");
            auto last = token.find_last_not_of(" \t\r\n");
            token = first == std::string::npos
                        ? std::string{}
                        : token.substr(first, last - first + 1);
            bool valid;
            if (token == "*")
            {
                valid = true;
            }
            else if (token.size() > 2 &&
                     token.compare(token.size() - 2, 2, ".*") == 0)
            {
                valid = isPlainQualifiedIdentifier(
                    token.substr(0, token.size() - 2));
            }
            else
            {
                valid = isPlainQualifiedIdentifier(token);
            }
            if (!valid)
            {
                throw UsageError("Invalid column in select list: `" +
                                 token + "`");
            }
            if (comma == std::string::npos)
            {
                break;
            }
            start = comma + 1;
        }
    }

  public:
    inline QueryBuilder &from(const std::string &table)
    {
        assertValidTableName(table);
        this->from_ = table;
        return *this;
    }
    inline FilterBuilder<T, false> select(const std::string &columns) const
    {
        assertValidSelectColumns(columns);
        return {getTableName(), columns};
    }
    inline FilterBuilder<T, true> selectAll() const
    {
        return {getTableName(), "*"};
    }
};
}
}
