#include <drogon/nosql/MongoClient.h>
#include <ultrantor/utils/Logger.h>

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
}
}
