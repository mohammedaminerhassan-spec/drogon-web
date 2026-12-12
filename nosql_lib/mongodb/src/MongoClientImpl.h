#pragma once

#include <drogon/nosql/MongoClient.h>
#include <trantor/utils/NonCopyable.h>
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
// Threading/lifetime invariant: every operation runs on its own
// detached worker thread holding a shared_ptr to this impl (so the
// pool cannot be destroyed under an in-flight operation), pops a
// mongoc_client_t from the thread-safe pool for the duration of the
// call, pushes it back, and only then invokes the user callback.
// mongoc_init() is called exactly once (process lifetime, never
// mongoc_cleanup() -- see MongoClientImpl.cc). The do* bodies are
// member functions so they may fill MongoResult through its
// friend-only setters.
class MongoClientImpl final
    : public MongoClient,
      public trantor::NonCopyable,
      public std::enable_shared_from_this<MongoClientImpl>
{
  public:
    explicit MongoClientImpl(const std::string &connInfo);
    ~MongoClientImpl() override;

    void ping(MongoResultCallback &&resultCallback,
              MongoExceptionCallback &&exceptionCallback) override;
    void insertOne(const std::string &db,
                   const std::string &collection,
                   const Json::Value &document,
                   MongoResultCallback &&resultCallback,
                   MongoExceptionCallback &&exceptionCallback) override;
    void find(const std::string &db,
              const std::string &collection,
              const Json::Value &filter,
              MongoResultCallback &&resultCallback,
              MongoExceptionCallback &&exceptionCallback,
              size_t maxDocs) override;
    void find(const std::string &db,
              const std::string &collection,
              const Json::Value &filter,
              MongoResultCallback &&resultCallback,
              MongoExceptionCallback &&exceptionCallback,
              size_t maxDocs,
              size_t skip,
              const Json::Value &sort) override;
    void findOne(const std::string &db,
                 const std::string &collection,
                 const Json::Value &filter,
                 MongoResultCallback &&resultCallback,
                 MongoExceptionCallback &&exceptionCallback) override;
    void insertMany(const std::string &db,
                    const std::string &collection,
                    const std::vector<Json::Value> &documents,
                    MongoResultCallback &&resultCallback,
                    MongoExceptionCallback &&exceptionCallback) override;
    void updateOne(const std::string &db,
                   const std::string &collection,
                   const Json::Value &filter,
                   const Json::Value &update,
                   MongoResultCallback &&resultCallback,
                   MongoExceptionCallback &&exceptionCallback,
                   bool upsert) override;
    void updateMany(const std::string &db,
                    const std::string &collection,
                    const Json::Value &filter,
                    const Json::Value &update,
                    MongoResultCallback &&resultCallback,
                    MongoExceptionCallback &&exceptionCallback,
                    bool upsert) override;
    void deleteOne(const std::string &db,
                   const std::string &collection,
                   const Json::Value &filter,
                   MongoResultCallback &&resultCallback,
                   MongoExceptionCallback &&exceptionCallback) override;
    void deleteMany(const std::string &db,
                    const std::string &collection,
                    const Json::Value &filter,
                    MongoResultCallback &&resultCallback,
                    MongoExceptionCallback &&exceptionCallback) override;

  private:
    using Operation = std::function<MongoResult(mongoc_client_t *)>;
    void runPooled(MongoResultCallback &&resultCallback,
                   MongoExceptionCallback &&exceptionCallback,
                   const Operation &operation);
    void launch(MongoResultCallback &&resultCallback,
                MongoExceptionCallback &&exceptionCallback,
                Operation operation);

    MongoResult doPing(mongoc_client_t *client);
    MongoResult doInsert(mongoc_client_t *client,
                         const std::string &db,
                         const std::string &collection,
                         const Json::Value &document);
    MongoResult doInsertMany(mongoc_client_t *client,
                             const std::string &db,
                             const std::string &collection,
                             const std::vector<Json::Value> &documents);
    MongoResult doFind(mongoc_client_t *client,
                       const std::string &db,
                       const std::string &collection,
                       const Json::Value &filter,
                       size_t maxDocs,
                       size_t skip,
                       const Json::Value &sort);
    MongoResult doUpdate(mongoc_client_t *client,
                         const std::string &db,
                         const std::string &collection,
                         const Json::Value &filter,
                         const Json::Value &update,
                         bool upsert,
                         bool many);
    MongoResult doDelete(mongoc_client_t *client,
                         const std::string &db,
                         const std::string &collection,
                         const Json::Value &filter,
                         bool many);

    mongoc_client_pool_t *pool_{nullptr};
    // Kept alive for the pool's lifetime and destroyed after it,
    // matching libmongoc's own pool example (safe whether or not
    // mongoc_client_pool_new() copies the URI internally).
    mongoc_uri_t *uri_{nullptr};
};
}  // namespace nosql
}  // namespace drogon
