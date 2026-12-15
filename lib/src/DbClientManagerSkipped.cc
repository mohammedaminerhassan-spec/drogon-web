#include "DbClientManager.h"
#include <algorithm>
#include <stdlib.h>

using namespace drogon::orm;
using namespace drogon;

void DbClientManager::createDbClients(
    const std::vector<ultrantor::EventLoop *> & )
{
    return;
}

void DbClientManager::addDbClient(const DbConfig &)
{
    LOG_FATAL << "No database is supported by drogon, please install the "
                 "database development library first.";
    abort();
}

bool DbClientManager::areAllDbClientsAvailable() const noexcept
{
    LOG_ERROR << "No database is supported by drogon, please install the "
                 "database development library first.";
    return false;
}

DbClientManager::~DbClientManager()
{
}
