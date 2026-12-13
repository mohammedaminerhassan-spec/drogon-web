#pragma once

#include <drogon/orm/DbClient.h>
#include <drogon/orm/QueryDeadline.h>
#include <future>
#include <string>
#include <utility>

namespace drogon
{
namespace orm
{

// Free-function convenience wrappers over the deadline-aware DbClient
// overloads. See QueryDeadline.h for how the deadline travels from the
// dispatching thread to the queued command and to the connection.

template <typename... Arguments>
Result execSqlSyncWithDeadline(DbClient &client,
                               Deadline deadline,
                               const std::string &sql,
                               Arguments &&...args)
{
    return client.execSqlSync(deadline,
                              sql,
                              std::forward<Arguments>(args)...);
}

template <typename... Arguments>
std::future<Result> execSqlAsyncFutureWithDeadline(
    DbClient &client,
    Deadline deadline,
    const std::string &sql,
    Arguments &&...args) noexcept
{
    return client.execSqlAsyncFuture(deadline,
                                     sql,
                                     std::forward<Arguments>(args)...);
}

#ifdef __cpp_impl_coroutine
template <typename... Arguments>
internal::SqlAwaiter execSqlCoroWithDeadline(DbClient &client,
                                             Deadline deadline,
                                             const std::string &sql,
                                             Arguments &&...args) noexcept
{
    return client.execSqlCoro(deadline,
                              sql,
                              std::forward<Arguments>(args)...);
}
#endif

}
}
