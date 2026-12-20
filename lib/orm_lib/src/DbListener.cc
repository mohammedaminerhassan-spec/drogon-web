#include <drogon/config.h>
#include <drogon/orm/DbListener.h>
#include <ultrantor/utils/Logger.h>
#include <mutex>

#if USE_POSTGRESQL
#include "postgresql_impl/PgListener.h"
#endif

using namespace drogon;
using namespace drogon::orm;

DbListener::~DbListener() = default;

std::shared_ptr<DbListener> DbListener::newPgListener(
    [[maybe_unused]] const std::string &connInfo,
    [[maybe_unused]] ultrantor::EventLoop *loop)
{
#if USE_POSTGRESQL
    std::shared_ptr<PgListener> pgListener =
        std::make_shared<PgListener>(connInfo, loop);
    pgListener->init();
    return pgListener;
#else
    LOG_ERROR << "Postgresql is not supported by current drogon build";
    return nullptr;
#endif
}
