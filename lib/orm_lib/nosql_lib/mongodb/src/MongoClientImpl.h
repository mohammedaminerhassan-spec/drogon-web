#pragma once

#include <drogon/nosql/MongoClient.h>
#include <ultrantor/utils/NonCopyable.h>
#include <atomic>
#include <functional>
#include <memory>
#include <string>

struct _mongoc_client_pool_t;
typedef struct _mongoc_client_pool_t mongoc_client_pool_t;
struct _mongoc_client_t;
typedef struct _mongoc_client_t mongoc_client_t;
struct _mongoc_uri_t;
typedef struct _mongoc_uri_t mongoc_uri_t;

namespace drogon
{
namespace nosql
{
class MongoClientImpl final
    : public MongoClient,
      public ultrantor::NonCopyable,
      public std::enable_shared_from_this<MongoClientImpl>
{
  public:
    explicit MongoClientImpl(const std::string &connInfo);
    ~MongoClientImpl() override;

    void ping(MongoResultCallback &&resultCallback,
              MongoExceptionCallback &&exceptionCallback) override;
    void insertOne(const std::string &db,
                   const std::string &collection,
                   const JsonValue &document,
                   MongoResultCallback &&resultCallback,
                   MongoExceptionCallback &&exceptionCallback) override;
    void find(const std::string &db,
              const std::string &collection,
              const JsonValue &filter,
              MongoResultCallback &&resultCallback,
              MongoExceptionCallback &&exceptionCallback,
              size_t maxDocs) override;
    void find(const std::string &db,
              const std::string &collection,
              const JsonValue &filter,
              MongoResultCallback &&resultCallback,
              MongoExceptionCallback &&exceptionCallback,
              size_t maxDocs,
              size_t skip,
              const JsonValue &sort) override;
    void findOne(const std::string &db,
                 const std::string &collection,
                 const JsonValue &filter,
                 MongoResultCallback &&resultCallback,
                 MongoExceptionCallback &&exceptionCallback) override;
    void insertMany(const std::string &db,
                    const std::string &collection,
                    const std::vector<JsonValue> &documents,
                    MongoResultCallback &&resultCallback,
                    MongoExceptionCallback &&exceptionCallback) override;
    void updateOne(const std::string &db,
                   const std::string &collection,
                   const JsonValue &filter,
                   const JsonValue &update,
                   MongoResultCallback &&resultCallback,
                   MongoExceptionCallback &&exceptionCallback,
                   bool upsert) override;
    void updateMany(const std::string &db,
                    const std::string &collection,
                    const JsonValue &filter,
                    const JsonValue &update,
                    MongoResultCallback &&resultCallback,
                    MongoExceptionCallback &&exceptionCallback,
                    bool upsert) override;
    void deleteOne(const std::string &db,
                   const std::string &collection,
                   const JsonValue &filter,
                   MongoResultCallback &&resultCallback,
                   MongoExceptionCallback &&exceptionCallback) override;
    void deleteMany(const std::string &db,
                    const std::string &collection,
                    const JsonValue &filter,
                    MongoResultCallback &&resultCallback,
                    MongoExceptionCallback &&exceptionCallback) override;
    void findStream(const std::string &db,
                    const std::string &collection,
                    const JsonValue &filter,
                    size_t maxDocs,
                    size_t skip,
                    const JsonValue &sort,
                    MongoRowCallback &&rowCallback,
                    MongoResultCallback &&resultCallback,
                    MongoExceptionCallback &&exceptionCallback) override;
    void setMaxInFlight(size_t maxInFlight) override;

  private:
    using Operation = std::function<MongoResult(mongoc_client_t *)>;
    void runPooled(MongoResultCallback &&resultCallback,
                   MongoExceptionCallback &&exceptionCallback,
                   const Operation &operation);
    void launch(MongoResultCallback &&resultCallback,
                MongoExceptionCallback &&exceptionCallback,
                Operation operation,
                size_t payloadBytes = 0);

    MongoResult doPing(mongoc_client_t *client);
    MongoResult doInsert(mongoc_client_t *client,
                         const std::string &db,
                         const std::string &collection,
                         const JsonValue &document);
    MongoResult doInsertMany(mongoc_client_t *client,
                             const std::string &db,
                             const std::string &collection,
                             const std::vector<JsonValue> &documents);
    MongoResult doFind(mongoc_client_t *client,
                       const std::string &db,
                       const std::string &collection,
                       const JsonValue &filter,
                       size_t maxDocs,
                       size_t skip,
                       const JsonValue &sort);
    MongoResult doFindStream(mongoc_client_t *client,
                             const std::string &db,
                             const std::string &collection,
                             const JsonValue &filter,
                             size_t maxDocs,
                             size_t skip,
                             const JsonValue &sort,
                             const MongoRowCallback &rowCallback);
    MongoResult doUpdate(mongoc_client_t *client,
                         const std::string &db,
                         const std::string &collection,
                         const JsonValue &filter,
                         const JsonValue &update,
                         bool upsert,
                         bool many);
    MongoResult doDelete(mongoc_client_t *client,
                         const std::string &db,
                         const std::string &collection,
                         const JsonValue &filter,
                         bool many);

    mongoc_client_pool_t *pool_{nullptr};
    mongoc_uri_t *uri_{nullptr};
    std::atomic<size_t> maxInFlight_{0};
    std::atomic<size_t> inFlightOps_{0};
};
}
}
