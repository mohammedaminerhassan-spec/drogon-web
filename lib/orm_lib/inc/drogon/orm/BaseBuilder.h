#pragma once

#include <drogon/orm/Criteria.h>
#include <drogon/orm/DbClient.h>
#include <string_view>
#include <future>
#include <memory>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>
#include <optional>

#define unimplemented() assert(false && "unimplemented")

namespace drogon
{
namespace orm
{
inline std::string to_string(CompareOperator op)
{
    switch (op)
    {
        case CompareOperator::EQ:
            return "=";
        case CompareOperator::NE:
            return "!=";
        case CompareOperator::GT:
            return ">";
        case CompareOperator::GE:
            return ">=";
        case CompareOperator::LT:
            return "<";
        case CompareOperator::LE:
            return "<=";
        case CompareOperator::Like:
            return "like";
        case CompareOperator::NotLike:
        case CompareOperator::In:
        case CompareOperator::NotIn:
        case CompareOperator::IsNull:
        case CompareOperator::IsNotNull:
        default:
            unimplemented();
            return "";
    }
}

struct Filter
{
    std::string column;
    CompareOperator op;
    std::string value;
};
enum class JoinType
{
    InnerJoin,
    LeftJoin,
    RightJoin,
    FullJoin
};

inline std::string to_join_string(JoinType type)
{
    switch (type)
    {
        case JoinType::InnerJoin:
            return "INNER JOIN";
        case JoinType::LeftJoin:
            return "LEFT JOIN";
        case JoinType::RightJoin:
            return "RIGHT JOIN";
        case JoinType::FullJoin:
            return "FULL JOIN";
    }
    return "INNER JOIN";
}

struct JoinClause
{
    JoinType type;
    std::string table;
    std::string onLeft;
    std::string onRight;
};
inline bool isValidSqlIdentifier(const std::string &identifier)
{
    if (identifier.empty())
    {
        return false;
    }
    const auto isAlpha = [](unsigned char c) {
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
    };
    const auto isAlnum = [&isAlpha](unsigned char c) {
        return isAlpha(c) || (c >= '0' && c <= '9');
    };
    const unsigned char first =
        static_cast<unsigned char>(identifier.front());
    if (!isAlpha(first) && first != '_')
    {
        return false;
    }
    if (identifier.back() == '.')
    {
        return false;
    }
    bool prevDot = false;
    for (auto c : identifier)
    {
        const auto uc = static_cast<unsigned char>(c);
        if (uc == '.')
        {
            if (prevDot)
                return false;
            prevDot = true;
            continue;
        }
        prevDot = false;
        if (!isAlnum(uc) && uc != '_')
        {
            return false;
        }
    }
    return true;
}
template <typename T, bool SelectAll, bool Single = false>
class TransformBuilder;

template <typename T, bool SelectAll, bool Single = false>
class BaseBuilder
{
    using ResultType =
        std::conditional_t<SelectAll,
                           std::conditional_t<Single, T, std::vector<T>>,
                           std::conditional_t<Single, Row, Result>>;
    friend class TransformBuilder<T, SelectAll, true>;

  protected:
    std::string from_;
    std::string columns_;
    std::vector<Filter> filters_;
    std::vector<JoinClause> joins_;
    std::optional<std::uint64_t> limit_;
    std::optional<std::uint64_t> offset_;
    std::vector<std::pair<std::string, bool>> orders_;

    inline void assert_column(const std::string &colName) const
    {
        for (const typename T::MetaData &m : T::metaData_)
        {
            if (m.colName_ == colName)
            {
                return;
            }
        }
        throw UsageError("The column `" + colName +
                         "` is not in the specified table.");
    }

  private:
    inline std::string gen_sql(ClientType type) const noexcept
    {
        int pCount = 0;
        const auto placeholder = [type, &pCount]() {
            ++pCount;
            return type == ClientType::PostgreSQL ? "$" + std::to_string(pCount)
                                                  : "?";
        };
        std::string sql = "select ";
        sql += columns_;
        sql += " from ";
        sql += from_;
        for (const auto &join : joins_)
        {
            sql.push_back(' ');
            sql.append(to_join_string(join.type));
            sql.push_back(' ');
            sql += join.table;
            sql += " ON ";
            sql += join.onLeft;
            sql += " = ";
            sql += join.onRight;
        }
        if (!filters_.empty())
        {
            sql += " where ";
            sql += filters_[0].column;
            sql.push_back(' ');
            sql.append(to_string(filters_[0].op));
            sql.push_back(' ');
            sql.append(placeholder());
            for (int i = 1; i < filters_.size(); ++i)
            {
                sql += " and ";
                sql += filters_[i].column;
                sql.push_back(' ');
                sql.append(to_string(filters_[i].op));
                sql.push_back(' ');
                sql.append(placeholder());
            }
        }
        if (!orders_.empty())
        {
            sql += " order by ";
            sql += orders_[0].first;
            sql.push_back(' ');
            sql += orders_[0].second ? "asc" : "desc";
            for (int i = 1; i < orders_.size(); ++i)
            {
                sql += ", ";
                sql += orders_[i].first;
                sql.push_back(' ');
                sql += orders_[i].second ? "asc" : "desc";
            }
        }
        if (limit_.has_value())
        {
            sql += " limit ";
            sql.append(std::to_string(limit_.value()));
        }
        if (offset_.has_value())
        {
            sql += " offset ";
            sql.append(std::to_string(offset_.value()));
        }
        return sql;
    }

    inline std::vector<std::string> gen_args() const noexcept
    {
        std::vector<std::string> args;
        if (!filters_.empty())
        {
            for (const Filter &f : filters_)
            {
                args.emplace_back(f.value);
            }
        }
        return args;
    }

  public:
    static ResultType convert_result(const Result &r)
    {
        if constexpr (SelectAll)
        {
            if constexpr (Single)
            {
                return T(r[0]);
            }
            else
            {
                std::vector<T> ret;
                ret.reserve(r.size());
                for (const Row &row : r)
                {
                    ret.emplace_back(row);
                }
                return ret;
            }
        }
        else
        {
            if constexpr (Single)
            {
                return r[0];
            }
            else
            {
                return r;
            }
        }
    }

    inline ResultType execSync(const DbClientPtr &client)
    {
        Result r(nullptr);
        {
            auto binder = *client << gen_sql(client->type());
            binder.reserveParameters(filters_.size());
            int textFormat = 0;
            switch (client->type())
            {
                case ClientType::PostgreSQL:
                    textFormat = 0;
                    break;
                case ClientType::Mysql:
                    textFormat = internal::MySqlString;
                    break;
                case ClientType::Sqlite3:
                    textFormat = Sqlite3TypeText;
                    break;
                case ClientType::Oracle:
                case ClientType::Mssql:
                    textFormat = OdbcTypeText;
                    break;
            }
            for (const Filter &f : filters_)
            {
                binder << drogon::orm::RawParameter{std::shared_ptr<void>{},
                                        f.value.data(),
                                        static_cast<int>(f.value.size()),
                                        textFormat};
            }
            binder << Mode::Blocking;
            binder >> [&r](const Result &result) { r = result; };
            binder.exec();
        }
        return convert_result(r);
    }

    template <typename TFn, typename EFn>
    void execAsync(const DbClientPtr &client,
                   TFn &&rCallback,
                   EFn &&exceptCallback) noexcept
    {
        auto binder = *client << gen_sql(client->type());
        for (const std::string &a : gen_args())
        {
            binder << a;
        }
        binder >> std::forward<TFn>(rCallback);
        binder >> std::forward<EFn>(exceptCallback);
    }

    inline std::future<ResultType> execAsyncFuture(
        const DbClientPtr &client) noexcept
    {
        auto binder = *client << gen_sql(client->type());
        for (const std::string &a : gen_args())
        {
            binder << a;
        }
        std::shared_ptr<std::promise<ResultType>> prom =
            std::make_shared<std::promise<ResultType>>();
        binder >> [prom](const Result &r) {
            // A throwing model conversion must not strand the future:
            // report it through the exception path instead.
            try
            {
                prom->set_value(convert_result(r));
            }
            catch (...)
            {
                try
                {
                    prom->set_exception(std::current_exception());
                }
                catch (const std::future_error &)
                {
                }
            }
        };
        binder >>
            [prom](const std::exception_ptr &e) { prom->set_exception(e); };
        binder.exec();
        return prom->get_future();
    }
};
}
}
