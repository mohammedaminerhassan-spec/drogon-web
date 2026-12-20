#pragma once

#include <drogon/exports.h>
#include <drogon/orm/Exception.h>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

namespace drogon
{
namespace orm
{
class DROGON_EXPORT PgVector
{
  public:
    static std::string toLiteral(const std::vector<float> &vector)
    {
        if (vector.empty())
        {
            throw UsageError("pgvector literal needs at least one dimension");
        }
        std::string literal;
        literal.reserve(vector.size() * 12 + 2);
        literal.push_back('[');
        for (size_t i = 0; i < vector.size(); ++i)
        {
            const float value = vector[i];
            if (!std::isfinite(value))
            {
                throw UsageError("pgvector dimensions must be finite");
            }
            if (i > 0)
            {
                literal.push_back(',');
            }
            char buffer[32];
#if defined(__cpp_lib_to_chars) && __cpp_lib_to_chars >= 201611L
            const auto result =
                std::to_chars(buffer, buffer + sizeof(buffer), value);
            if (result.ec == std::errc())
            {
                literal.append(buffer, result.ptr);
                continue;
            }
#endif
            const int len =
                std::snprintf(buffer, sizeof(buffer), "%.9g",
                              static_cast<double>(value));
            if (len <= 0)
            {
                throw UsageError("failed to format pgvector dimension");
            }
            literal.append(buffer, static_cast<size_t>(len));
        }
        literal.push_back(']');
        return literal;
    }

    static bool isValidIdentifier(std::string_view name) noexcept
    {
        if (name.empty() || name.size() > 256)
        {
            return false;
        }
        for (size_t i = 0; i < name.size(); ++i)
        {
            const char c = name[i];
            const bool letter = (c >= 'A' && c <= 'Z') ||
                                (c >= 'a' && c <= 'z') || c == '_';
            const bool digit = c >= '0' && c <= '9';
            const bool dot = c == '.';
            if (!letter && !digit && !dot)
            {
                return false;
            }
            if (digit && i == 0)
            {
                return false;
            }
            if (dot && (i == 0 || i + 1 == name.size()))
            {
                return false;
            }
            if (dot && name[i - 1] == '.')
            {
                return false;
            }
        }
        return true;
    }
    static std::string cosineDistanceExpr(std::string_view column,
                                          std::string_view placeholder)
    {
        return checkedColumn(column) + " <=> " + checkedPlaceholder(placeholder) +
               "::vector";
    }
    static std::string l2DistanceExpr(std::string_view column,
                                      std::string_view placeholder)
    {
        return checkedColumn(column) + " <-> " + checkedPlaceholder(placeholder) +
               "::vector";
    }
    static std::string innerProductExpr(std::string_view column,
                                        std::string_view placeholder)
    {
        return checkedColumn(column) + " <#> " + checkedPlaceholder(placeholder) +
               "::vector";
    }
    // Builds "SELECT * FROM <table> [WHERE <whereClause>] ORDER BY
    // <distanceExpr> LIMIT <limit>".
    //
    // SECURITY: `table` is validated, but `distanceExpr` and `whereClause`
    // are appended verbatim. They MUST be developer-controlled fragments
    // (e.g. built from cosineDistanceExpr()/l2DistanceExpr()/innerProductExpr()
    // and bound-parameter placeholders) — never pass request/user input into
    // them, or the result is SQL injection.
    static std::string knnSql(std::string_view table,
                              std::string_view distanceExpr,
                              size_t limit,
                              std::string_view whereClause = {})
    {
        if (!isValidIdentifier(table))
        {
            throw UsageError("invalid pgvector table identifier");
        }
        if (distanceExpr.empty() || limit == 0)
        {
            throw UsageError("pgvector knn needs an expression and limit");
        }
        std::string sql = "SELECT * FROM ";
        sql.append(table);
        if (!whereClause.empty())
        {
            sql += " WHERE ";
            sql.append(whereClause);
        }
        sql += " ORDER BY ";
        sql.append(distanceExpr);
        sql += " LIMIT ";
        sql += std::to_string(limit);
        return sql;
    }

  private:
    static std::string checkedColumn(std::string_view column)
    {
        if (!isValidIdentifier(column))
        {
            throw UsageError("invalid pgvector column identifier");
        }
        return std::string(column);
    }
    static std::string checkedPlaceholder(std::string_view placeholder)
    {
        if (placeholder.size() < 2 || placeholder.size() > 8 ||
            placeholder.front() != '$')
        {
            throw UsageError("pgvector placeholder must look like $1");
        }
        for (size_t i = 1; i < placeholder.size(); ++i)
        {
            if (placeholder[i] < '0' || placeholder[i] > '9')
            {
                throw UsageError("pgvector placeholder must look like $1");
            }
        }
        return std::string(placeholder);
    }
};

}
}
