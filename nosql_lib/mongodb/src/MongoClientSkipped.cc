// Alternative source to MongoClientImpl.cc, used only when
// libmongoc is not available (mirrors lib/src/RedisClientSkipped.cc).
// Compile exactly one of MongoClientImpl.cc / MongoClientSkipped.cc.
// MongoResult and MongoException are header-only and need no skipped
// counterpart.
#include <drogon/nosql/MongoClient.h>
#include <trantor/utils/Logger.h>

namespace drogon
{
namespace nosql
{
std::shared_ptr<MongoClient> MongoClient::newMongoClient(const std::string &)
{
    LOG_FATAL << "MongoDB is not supported by drogon, please install the "
                 "libmongoc library (libmongoc-dev) first.";
    abort();
}
}  // namespace nosql
}  // namespace drogon
