#include "MongoClientImpl.h"

#include <bson/bson.h>
#include <mongoc/mongoc.h>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

namespace drogon
{
namespace nosql
{
namespace
{
// libmongoc must be initialized once, before any other call, and
// mongoc_cleanup() is intentionally never called: cleanup is only
// safe when no client exists anywhere in the process, which a
// library cannot guarantee. Initialization is process-lifetime.
void ensureMongocInit()
{
    static std::once_flag once;
    std::call_once(once, []() { mongoc_init(); });
}

struct BsonDestroy
{
    void operator()(bson_t *p) const noexcept
    {
        if (p)
        {
            bson_destroy(p);
        }
    }
};
using BsonPtr = std::unique_ptr<bson_t, BsonDestroy>;

struct CollectionDestroy
{
    void operator()(mongoc_collection_t *p) const noexcept
    {
        if (p)
        {
            mongoc_collection_destroy(p);
        }
    }
};
using CollectionPtr = std::unique_ptr<mongoc_collection_t, CollectionDestroy>;

struct CursorDestroy
{
    void operator()(mongoc_cursor_t *p) const noexcept
    {
        if (p)
        {
            mongoc_cursor_destroy(p);
        }
    }
};
using CursorPtr = std::unique_ptr<mongoc_cursor_t, CursorDestroy>;

struct BsonFree
{
    void operator()(char *p) const noexcept
    {
        if (p)
        {
            bson_free(p);
        }
    }
};
using BsonStringPtr = std::unique_ptr<char, BsonFree>;

// Stack reply document in canonical libmongoc style: a bson_t
// storage location that the called function fills in.
struct StackBson
{
    bson_t doc;
    StackBson()
    {
        bson_init(&doc);
    }
    ~StackBson()
    {
        bson_destroy(&doc);
    }
    StackBson(const StackBson &) = delete;
    StackBson &operator=(const StackBson &) = delete;
    bson_t *get()
    {
        return &doc;
    }
    const bson_t *get() const
    {
        return &doc;
    }
};

MongoException makeException(const bson_error_t &error, const char *context)
{
    std::string message(context);
    message += " failed: ";
    message += error.message ? error.message : "unknown error";
    message += " (domain=" + std::to_string(error.domain);
    message += ", code=" + std::to_string(error.code) + ")";
    // All libmongoc/server errors map to kServerError for now; the
    // domain/code pair above keeps the precise reason available.
    return MongoException(MongoErrorCode::kServerError, std::move(message));
}

std::string stringifyJson(const Json::Value &value)
{
    static std::once_flag once;
    static Json::StreamWriterBuilder builder;
    std::call_once(once, []() {
        builder["commentStyle"] = "None";
        builder["indentation"] = "";
        builder["emitUTF8"] = true;
    });
    return Json::writeString(builder, value);
}

// A null value becomes the empty document {} (match-all filter /
// empty insert). Anything non-object is rejected: bson_new_from_json
// accepts a single JSON object only, so array/pipeline updates are
// not supported through the Json::Value API.
BsonPtr jsonToBson(const Json::Value &value, const char *what)
{
    Json::Value object =
        value.isNull() ? Json::Value(Json::objectValue) : value;
    if (!object.isObject())
    {
        throw MongoException(MongoErrorCode::kInvalidArgument,
                             std::string(what) +
                                 " must be a JSON object (or null)");
    }
    auto text = stringifyJson(object);
    bson_error_t error{};
    // Length -1 lets libbson use strlen; stringifyJson output never
    // contains a raw NUL byte (jsoncpp escapes it).
    BsonPtr doc(bson_new_from_json(
        reinterpret_cast<const uint8_t *>(text.c_str()), -1, &error));
    if (!doc)
    {
        throw MongoException(
            MongoErrorCode::kConversionError,
            std::string("failed to convert ") + what + " to BSON: " +
                (error.message ? error.message : "unknown error"));
    }
    return doc;
}

Json::Value bsonToJson(const bson_t *doc)
{
    BsonStringPtr text(bson_as_relaxed_extended_json(doc, nullptr));
    if (!text)
    {
        throw MongoException(MongoErrorCode::kConversionError,
                             "bson_as_relaxed_extended_json failed");
    }
    static std::once_flag once;
    static Json::CharReaderBuilder builder;
    std::call_once(once, []() { builder["collectComments"] = false; });
    std::unique_ptr<Json::CharReader> reader(builder.newCharReader());
    Json::Value value;
    JSONCPP_STRING errs;
    const char *begin = text.get();
    const char *end = begin + std::strlen(begin);
    if (!reader->parse(begin, end, &value, &errs))
    {
        throw MongoException(MongoErrorCode::kConversionError,
                             "failed to parse BSON document JSON: " + errs);
    }
    return value;
}

int64_t replyCount(const bson_t *reply, const char *key)
{
    bson_iter_t iter;
    if (!bson_iter_init_find(reply, &iter, key))
    {
        return 0;
    }
    switch (bson_iter_type(&iter))
    {
        case BSON_TYPE_INT32:
            return bson_iter_int32(&iter);
        case BSON_TYPE_INT64:
            return bson_iter_int64(&iter);
        case BSON_TYPE_DOUBLE:
            return static_cast<int64_t>(bson_iter_double(&iter));
        default:
            return 0;
    }
}

std::string idToString(const bson_t *doc, const char *key)
{
    bson_iter_t iter;
    if (!bson_iter_init_find(doc, &iter, key))
    {
        return "";
    }
    switch (bson_iter_type(&iter))
    {
        case BSON_TYPE_OID:
        {
            char buf[25];
            bson_oid_to_string(bson_iter_oid(&iter), buf);
            return std::string(buf);
        }
        case BSON_TYPE_UTF8:
        {
            uint32_t len = 0;
            const char *s = bson_iter_utf8(&iter, &len);
            return s ? std::string(s, len) : std::string();
        }
        case BSON_TYPE_INT32:
            return std::to_string(bson_iter_int32(&iter));
        case BSON_TYPE_INT64:
            return std::to_string(bson_iter_int64(&iter));
        case BSON_TYPE_DOUBLE:
            return stringifyJson(Json::Value(bson_iter_double(&iter)));
        case BSON_TYPE_BOOL:
            return bson_iter_bool(&iter) ? "true" : "false";
        default:
        {
            Json::Value parsed = bsonToJson(doc);
            const Json::Value &id = parsed[key];
            if (id.isObject() && id.isMember("$oid"))
            {
                return id["$oid"].asString();
            }
            return stringifyJson(id);
        }
    }
}

CollectionPtr getCollection(mongoc_client_t *client,
                            const std::string &db,
                            const std::string &collection)
{
    CollectionPtr coll(
        mongoc_client_get_collection(client, db.c_str(), collection.c_str()));
    if (!coll)
    {
        throw MongoException(
            MongoErrorCode::kInternalError,
            "mongoc_client_get_collection failed for db.collection: " + db +
                "." + collection);
    }
    return coll;
}

void appendInt64(bson_t *doc, const char *key, int64_t value)
{
    if (!bson_append_int64(doc, key, -1, value))
    {
        throw MongoException(MongoErrorCode::kInternalError,
                             std::string("failed to build BSON options (") +
                                 key + ")");
    }
}

// RAII pooled-client holder: pops on construction, pushes back on
// destruction (i.e. before any user callback runs).
class ClientGuard
{
  public:
    explicit ClientGuard(mongoc_client_pool_t *pool)
        : pool_(pool), client_(mongoc_client_pool_pop(pool))
    {
        if (!client_)
        {
            throw MongoException(
                MongoErrorCode::kConnection,
                "failed to pop a client from the MongoDB connection pool");
        }
    }
    ~ClientGuard()
    {
        if (client_)
        {
            mongoc_client_pool_push(pool_, client_);
        }
    }
    ClientGuard(const ClientGuard &) = delete;
    ClientGuard &operator=(const ClientGuard &) = delete;
    mongoc_client_t *client() const
    {
        return client_;
    }

  private:
    mongoc_client_pool_t *pool_;
    mongoc_client_t *client_;
};

// Validation deliberately runs on the worker thread (inside the
// do* bodies) so callbacks are never invoked inline on the calling
// thread -- the coroutine awaiter resumes from the callback and
// must not be resumed re-entrantly from await_suspend.
void requireDbColl(const std::string &db, const std::string &collection)
{
    if (db.empty() || collection.empty())
    {
        throw MongoException(
            MongoErrorCode::kInvalidArgument,
            "database and collection names must be non-empty");
    }
}

// BSON opts document carrying {"upsert": true}. The non-_with_opts
// update entry points take a BSON opts document (with "upsert" as a
// documented option) in libmongoc 1.21; the typed mongoc_update_opts_t
// API only arrived in later releases and is not used.
BsonPtr makeUpsertOpts(bool upsert)
{
    BsonPtr opts(bson_new());
    if (upsert && !bson_append_bool(opts.get(), "upsert", -1, true))
    {
        throw MongoException(MongoErrorCode::kInternalError,
                             "failed to build update options (upsert)");
    }
    return opts;
}
}  // namespace

std::shared_ptr<MongoClient> MongoClient::newMongoClient(
    const std::string &connInfo)
{
    return std::make_shared<MongoClientImpl>(connInfo);
}

MongoClientImpl::MongoClientImpl(const std::string &connInfo)
{
    ensureMongocInit();
    bson_error_t error{};
    uri_ = mongoc_uri_new_with_error(connInfo.c_str(), &error);
    if (!uri_)
    {
        throw MongoException(
            MongoErrorCode::kInvalidArgument,
            std::string("invalid MongoDB URI: ") +
                (error.message ? error.message : "unknown error"));
    }
    // The URI is kept in uri_ for the pool's whole lifetime (see
    // MongoClientImpl.h) and destroyed in the destructor after the
    // pool. It is never logged or echoed: it may carry a password.
    pool_ = mongoc_client_pool_new(uri_);
    if (!pool_)
    {
        mongoc_uri_destroy(uri_);
        uri_ = nullptr;
        throw MongoException(
            MongoErrorCode::kConnection,
            "failed to create MongoDB connection pool (invalid URI options?)");
    }
    mongoc_client_pool_set_error_api(pool_, 2);
}

MongoClientImpl::~MongoClientImpl()
{
    if (pool_)
    {
        mongoc_client_pool_destroy(pool_);
    }
    if (uri_)
    {
        mongoc_uri_destroy(uri_);
    }
}

void MongoClientImpl::runPooled(MongoResultCallback &&resultCallback,
                                MongoExceptionCallback &&exceptionCallback,
                                const Operation &operation)
{
    MongoResult result;
    std::optional<MongoException> error;
    {
        try
        {
            ClientGuard guard(pool_);
            result = operation(guard.client());
            result.setOk(true);
        }
        catch (const MongoException &e)
        {
            error = e;
        }
        catch (const std::exception &e)
        {
            error = MongoException(MongoErrorCode::kInternalError, e.what());
        }
        catch (...)
        {
            error = MongoException(
                MongoErrorCode::kInternalError,
                "unknown error during MongoDB operation");
        }
    }  // pooled client returned here, before user callbacks run
    if (error)
    {
        if (exceptionCallback)
        {
            exceptionCallback(*error);
        }
    }
    else if (resultCallback)
    {
        resultCallback(result);
    }
}

void MongoClientImpl::launch(MongoResultCallback &&resultCallback,
                             MongoExceptionCallback &&exceptionCallback,
                             Operation operation)
{
    // The operation lambda may capture `this` raw: it is only ever
    // invoked by runPooled, which runs on this detached thread while
    // the thread lambda below holds a shared_ptr keeping the impl
    // (and thus the pool) alive. Callbacks are copied (not moved)
    // into the thread so a thread-creation failure can still be
    // reported through exceptionCallback synchronously.
    auto self = shared_from_this();
    try
    {
        std::thread([self, resultCallback, exceptionCallback, operation]() mutable {
            self->runPooled(std::move(resultCallback),
                            std::move(exceptionCallback), operation);
        }).detach();
    }
    catch (const std::exception &e)
    {
        if (exceptionCallback)
        {
            exceptionCallback(
                MongoException(MongoErrorCode::kInternalError,
                               std::string("failed to start MongoDB worker "
                                           "thread: ") +
                                   e.what()));
        }
    }
    catch (...)
    {
        if (exceptionCallback)
        {
            exceptionCallback(MongoException(
                MongoErrorCode::kInternalError,
                "failed to start MongoDB worker thread"));
        }
    }
}

void MongoClientImpl::ping(MongoResultCallback &&resultCallback,
                           MongoExceptionCallback &&exceptionCallback)
{
    launch(std::move(resultCallback), std::move(exceptionCallback),
           [this](mongoc_client_t *client) { return doPing(client); });
}

void MongoClientImpl::insertOne(const std::string &db,
                                const std::string &collection,
                                const Json::Value &document,
                                MongoResultCallback &&resultCallback,
                                MongoExceptionCallback &&exceptionCallback)
{
    launch(std::move(resultCallback), std::move(exceptionCallback),
           [this, db, collection, document](mongoc_client_t *client) {
               return doInsert(client, db, collection, document);
           });
}

void MongoClientImpl::insertMany(const std::string &db,
                                 const std::string &collection,
                                 const std::vector<Json::Value> &documents,
                                 MongoResultCallback &&resultCallback,
                                 MongoExceptionCallback &&exceptionCallback)
{
    launch(std::move(resultCallback), std::move(exceptionCallback),
           [this, db, collection, documents](mongoc_client_t *client) {
               return doInsertMany(client, db, collection, documents);
           });
}

void MongoClientImpl::find(const std::string &db,
                           const std::string &collection,
                           const Json::Value &filter,
                           MongoResultCallback &&resultCallback,
                           MongoExceptionCallback &&exceptionCallback,
                           size_t maxDocs)
{
    launch(std::move(resultCallback), std::move(exceptionCallback),
           [this, db, collection, filter, maxDocs](mongoc_client_t *client) {
               return doFind(client, db, collection, filter, maxDocs, 0,
                             Json::Value());
           });
}

void MongoClientImpl::find(const std::string &db,
                           const std::string &collection,
                           const Json::Value &filter,
                           MongoResultCallback &&resultCallback,
                           MongoExceptionCallback &&exceptionCallback,
                           size_t maxDocs,
                           size_t skip,
                           const Json::Value &sort)
{
    launch(std::move(resultCallback), std::move(exceptionCallback),
           [this, db, collection, filter, maxDocs, skip, sort](
               mongoc_client_t *client) {
               return doFind(client, db, collection, filter, maxDocs, skip,
                             sort);
           });
}

void MongoClientImpl::findOne(const std::string &db,
                              const std::string &collection,
                              const Json::Value &filter,
                              MongoResultCallback &&resultCallback,
                              MongoExceptionCallback &&exceptionCallback)
{
    launch(std::move(resultCallback), std::move(exceptionCallback),
           [this, db, collection, filter](mongoc_client_t *client) {
               return doFind(client, db, collection, filter, 1, 0,
                             Json::Value());
           });
}

void MongoClientImpl::updateOne(const std::string &db,
                                const std::string &collection,
                                const Json::Value &filter,
                                const Json::Value &update,
                                MongoResultCallback &&resultCallback,
                                MongoExceptionCallback &&exceptionCallback,
                                bool upsert)
{
    launch(std::move(resultCallback), std::move(exceptionCallback),
           [this, db, collection, filter, update, upsert](
               mongoc_client_t *client) {
               return doUpdate(client, db, collection, filter, update,
                               upsert, false);
           });
}

void MongoClientImpl::updateMany(const std::string &db,
                                 const std::string &collection,
                                 const Json::Value &filter,
                                 const Json::Value &update,
                                 MongoResultCallback &&resultCallback,
                                 MongoExceptionCallback &&exceptionCallback,
                                 bool upsert)
{
    launch(std::move(resultCallback), std::move(exceptionCallback),
           [this, db, collection, filter, update, upsert](
               mongoc_client_t *client) {
               return doUpdate(client, db, collection, filter, update,
                               upsert, true);
           });
}

void MongoClientImpl::deleteOne(const std::string &db,
                                const std::string &collection,
                                const Json::Value &filter,
                                MongoResultCallback &&resultCallback,
                                MongoExceptionCallback &&exceptionCallback)
{
    launch(std::move(resultCallback), std::move(exceptionCallback),
           [this, db, collection, filter](mongoc_client_t *client) {
               return doDelete(client, db, collection, filter, false);
           });
}

void MongoClientImpl::deleteMany(const std::string &db,
                                 const std::string &collection,
                                 const Json::Value &filter,
                                 MongoResultCallback &&resultCallback,
                                 MongoExceptionCallback &&exceptionCallback)
{
    launch(std::move(resultCallback), std::move(exceptionCallback),
           [this, db, collection, filter](mongoc_client_t *client) {
               return doDelete(client, db, collection, filter, true);
           });
}

MongoResult MongoClientImpl::doPing(mongoc_client_t *client)
{
    BsonPtr command(bson_new());
    if (!bson_append_int32(command.get(), "ping", -1, 1))
    {
        throw MongoException(MongoErrorCode::kInternalError,
                             "failed to build ping command");
    }
    StackBson reply;
    bson_error_t error{};
    if (!mongoc_client_command_simple(client, "admin", command.get(),
                                       nullptr, reply.get(), &error))
    {
        throw makeException(error, "ping");
    }
    return MongoResult();
}

MongoResult MongoClientImpl::doInsert(mongoc_client_t *client,
                                      const std::string &db,
                                      const std::string &collection,
                                      const Json::Value &document)
{
    requireDbColl(db, collection);
    auto doc = jsonToBson(document, "document");
    auto coll = getCollection(client, db, collection);
    StackBson reply;
    bson_error_t error{};
    if (!mongoc_collection_insert_one(coll.get(), doc.get(), nullptr,
                                       reply.get(), &error))
    {
        throw makeException(error, "insertOne");
    }
    // libmongoc generates and appends an _id into the document when
    // the caller did not provide one, so read it back from doc.
    MongoResult result;
    auto id = idToString(doc.get(), "_id");
    auto inserted = replyCount(reply.get(), "insertedCount");
    result.setInsertedCount(inserted > 0 ? inserted : 1);
    if (!id.empty())
    {
        result.setInsertedIds({id});
        result.setInsertedId(id);
    }
    return result;
}

MongoResult MongoClientImpl::doInsertMany(
    mongoc_client_t *client,
    const std::string &db,
    const std::string &collection,
    const std::vector<Json::Value> &documents)
{
    requireDbColl(db, collection);
    if (documents.empty())
    {
        throw MongoException(MongoErrorCode::kInvalidArgument,
                             "insertMany requires at least one document");
    }
    // mongoc_collection_insert_many takes an array of bson_t
    // pointers; the BsonPtrs keep them alive until the call returns.
    // Ordered semantics (driver/server default): the first error
    // stops the batch. On failure we throw (documents inserted
    // before the error stay inserted, but no partial result is
    // reported); on success insertedCount/insertedIds are exact --
    // _ids are read back from the local documents, into which
    // libmongoc appends generated _id fields.
    std::vector<BsonPtr> docs;
    docs.reserve(documents.size());
    std::vector<const bson_t *> ptrs;
    ptrs.reserve(documents.size());
    for (const auto &document : documents)
    {
        docs.push_back(jsonToBson(document, "document"));
        ptrs.push_back(docs.back().get());
    }
    auto coll = getCollection(client, db, collection);
    StackBson reply;
    bson_error_t error{};
    if (!mongoc_collection_insert_many(coll.get(), ptrs.data(),
                                       ptrs.size(), nullptr, reply.get(),
                                       &error))
    {
        throw makeException(error, "insertMany");
    }
    MongoResult result;
    auto inserted = replyCount(reply.get(), "insertedCount");
    result.setInsertedCount(inserted > 0
                                ? inserted
                                : static_cast<int64_t>(docs.size()));
    std::vector<std::string> ids;
    ids.reserve(docs.size());
    for (const auto &doc : docs)
    {
        ids.push_back(idToString(doc.get(), "_id"));
    }
    if (!ids.empty() && !ids.front().empty())
    {
        result.setInsertedId(ids.front());
    }
    result.setInsertedIds(std::move(ids));
    return result;
}

MongoResult MongoClientImpl::doFind(mongoc_client_t *client,
                                    const std::string &db,
                                    const std::string &collection,
                                    const Json::Value &filter,
                                    size_t maxDocs,
                                    size_t skip,
                                    const Json::Value &sort)
{
    requireDbColl(db, collection);
    auto filterDoc = jsonToBson(filter, "filter");
    // Server-side find options in the opts BSON (documented
    // find_with_opts options: limit/skip are int64, sort is a
    // document). No mongoc_find_opts_t typed API is needed.
    BsonPtr opts(bson_new());
    if (maxDocs > 0)
    {
        appendInt64(opts.get(), "limit", static_cast<int64_t>(maxDocs));
    }
    if (skip > 0)
    {
        appendInt64(opts.get(), "skip", static_cast<int64_t>(skip));
    }
    if (!sort.isNull())
    {
        auto sortDoc = jsonToBson(sort, "sort");
        if (!bson_append_document(opts.get(), "sort", -1, sortDoc.get()))
        {
            throw MongoException(MongoErrorCode::kInternalError,
                                 "failed to build find options (sort)");
        }
    }
    auto coll = getCollection(client, db, collection);
    CursorPtr cursor(mongoc_collection_find_with_opts(
        coll.get(), filterDoc.get(), opts.get(), nullptr));
    if (!cursor)
    {
        throw MongoException(MongoErrorCode::kInternalError,
                             "mongoc_collection_find_with_opts returned "
                             "null cursor");
    }
    std::vector<Json::Value> documents;
    const bson_t *doc = nullptr;
    bool capped = false;
    while (mongoc_cursor_next(cursor.get(), &doc))
    {
        // Convert before the next iteration: doc is only valid
        // until the following mongoc_cursor_next() call.
        documents.push_back(bsonToJson(doc));
        if (maxDocs > 0 && documents.size() >= maxDocs)
        {
            capped = true;
            break;
        }
    }
    if (!capped)
    {
        bson_error_t error{};
        if (mongoc_cursor_error(cursor.get(), &error))
        {
            throw makeException(error, "find");
        }
    }
    return MongoResult(std::move(documents));
}

MongoResult MongoClientImpl::doUpdate(mongoc_client_t *client,
                                      const std::string &db,
                                      const std::string &collection,
                                      const Json::Value &filter,
                                      const Json::Value &update,
                                      bool upsert,
                                      bool many)
{
    requireDbColl(db, collection);
    auto filterDoc = jsonToBson(filter, "filter");
    auto updateDoc = jsonToBson(update, "update");
    auto opts = makeUpsertOpts(upsert);
    auto coll = getCollection(client, db, collection);
    StackBson reply;
    bson_error_t error{};
    bool ok = many
                  ? mongoc_collection_update_many(
                        coll.get(), filterDoc.get(), updateDoc.get(),
                        opts.get(), reply.get(), &error)
                  : mongoc_collection_update_one(
                        coll.get(), filterDoc.get(), updateDoc.get(),
                        opts.get(), reply.get(), &error);
    if (!ok)
    {
        throw makeException(error, many ? "updateMany" : "updateOne");
    }
    MongoResult result;
    result.setMatchedCount(replyCount(reply.get(), "matchedCount"));
    result.setModifiedCount(replyCount(reply.get(), "modifiedCount"));
    auto upsertedId = idToString(reply.get(), "upsertedId");
    if (!upsertedId.empty())
    {
        result.setUpsertedId(std::move(upsertedId));
    }
    return result;
}

MongoResult MongoClientImpl::doDelete(mongoc_client_t *client,
                                      const std::string &db,
                                      const std::string &collection,
                                      const Json::Value &filter,
                                      bool many)
{
    requireDbColl(db, collection);
    auto filterDoc = jsonToBson(filter, "filter");
    auto coll = getCollection(client, db, collection);
    StackBson reply;
    bson_error_t error{};
    bool ok = many ? mongoc_collection_delete_many(coll.get(),
                                                    filterDoc.get(),
                                                    nullptr, reply.get(),
                                                    &error)
                   : mongoc_collection_delete_one(coll.get(),
                                                  filterDoc.get(), nullptr,
                                                  reply.get(), &error);
    if (!ok)
    {
        throw makeException(error, many ? "deleteMany" : "deleteOne");
    }
    MongoResult result;
    result.setDeletedCount(replyCount(reply.get(), "deletedCount"));
    return result;
}
}  // namespace nosql
}  // namespace drogon
