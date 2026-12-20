#pragma once

#include <drogon/orm/TransformBuilder.h>
#include <string>

namespace drogon
{
namespace orm
{
template <typename T, bool SelectAll>
class FilterBuilder : public TransformBuilder<T, SelectAll, false>
{
    static void assertValidJoinIdentifier(const std::string &identifier,
                                          const char *what)
    {
        if (!isValidSqlIdentifier(identifier))
        {
            throw UsageError(std::string("Invalid ") + what + ": `" +
                             identifier + "`");
        }
    }

  public:
    FilterBuilder() = default;
    FilterBuilder(const std::string &from, const std::string &columns)
    {
        this->from_ = from;
        this->columns_ = columns;
    }
    inline FilterBuilder &eq(const std::string &column,
                             const std::string &value)
    {
        this->assert_column(column);
        this->filters_.push_back({column, CompareOperator::EQ, value});
        return *this;
    }
    inline FilterBuilder &neq(const std::string &column,
                              const std::string &value)
    {
        this->assert_column(column);
        this->filters_.push_back({column, CompareOperator::NE, value});
        return *this;
    }
    inline FilterBuilder &gt(const std::string &column,
                             const std::string &value)
    {
        this->assert_column(column);
        this->filters_.push_back({column, CompareOperator::GT, value});
        return *this;
    }
    inline FilterBuilder &gte(const std::string &column,
                              const std::string &value)
    {
        this->assert_column(column);
        this->filters_.push_back({column, CompareOperator::GE, value});
        return *this;
    }
    inline FilterBuilder &lt(const std::string &column,
                             const std::string &value)
    {
        this->assert_column(column);
        this->filters_.push_back({column, CompareOperator::LT, value});
        return *this;
    }
    inline FilterBuilder &lte(const std::string &column,
                              const std::string &value)
    {
        this->assert_column(column);
        this->filters_.push_back({column, CompareOperator::LE, value});
        return *this;
    }
    inline FilterBuilder &like(const std::string &column,
                               const std::string &pattern)
    {
        this->assert_column(column);
        this->filters_.push_back({column, CompareOperator::Like, pattern});
        return *this;
    }
    inline FilterBuilder &innerJoin(const std::string &table,
                                    const std::string &onLeft,
                                    const std::string &onRight)
    {
        assertValidJoinIdentifier(table, "JOIN table name");
        assertValidJoinIdentifier(onLeft, "JOIN ON identifier");
        assertValidJoinIdentifier(onRight, "JOIN ON identifier");
        this->joins_.push_back({JoinType::InnerJoin, table, onLeft, onRight});
        return *this;
    }
    inline FilterBuilder &leftJoin(const std::string &table,
                                   const std::string &onLeft,
                                   const std::string &onRight)
    {
        assertValidJoinIdentifier(table, "JOIN table name");
        assertValidJoinIdentifier(onLeft, "JOIN ON identifier");
        assertValidJoinIdentifier(onRight, "JOIN ON identifier");
        this->joins_.push_back({JoinType::LeftJoin, table, onLeft, onRight});
        return *this;
    }
    inline FilterBuilder &rightJoin(const std::string &table,
                                    const std::string &onLeft,
                                    const std::string &onRight)
    {
        assertValidJoinIdentifier(table, "JOIN table name");
        assertValidJoinIdentifier(onLeft, "JOIN ON identifier");
        assertValidJoinIdentifier(onRight, "JOIN ON identifier");
        this->joins_.push_back({JoinType::RightJoin, table, onLeft, onRight});
        return *this;
    }
    inline FilterBuilder &fullJoin(const std::string &table,
                                   const std::string &onLeft,
                                   const std::string &onRight)
    {
        assertValidJoinIdentifier(table, "JOIN table name");
        assertValidJoinIdentifier(onLeft, "JOIN ON identifier");
        assertValidJoinIdentifier(onRight, "JOIN ON identifier");
        this->joins_.push_back({JoinType::FullJoin, table, onLeft, onRight});
        return *this;
    }
};
}
}
