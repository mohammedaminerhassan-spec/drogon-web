#pragma once

#include <drogon/exports.h>
#include <json/json.h>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace drogon
{
namespace nosql
{
class MongoClientImpl;

/**
 * @brief Value result of a MongoDB operation.
 *
 * A MongoResult is only delivered through MongoResultCallback on
 * success; failures go to MongoExceptionCallback instead, so a
 * delivered result always reports ok() == true. Find operations drain
 * their cursor eagerly (capped by maxDocs, see MongoClient::find) into
 * documents(); insert/update/delete results carry no documents, only
 * insertedId()/insertedIds()/upsertedId()/counts. (insertMany fills
 * insertedIds() in input order; insertOne fills both insertedId()
 * and a one-element insertedIds().) Documents are relaxed Extended
 * JSON converted
 * to Json::Value, so BSON-only types keep their Extended JSON wrapper
 * form (e.g. an ObjectId appears as {"$oid": "<hex>"}).
 *
 * Header-only by design (no MongoResult.cc): all members are plain
 * values, unlike RedisResult which wraps a hiredis reply pointer.
 */
class DROGON_EXPORT MongoResult
{
  public:
    MongoResult() = default;
    explicit MongoResult(std::vector<Json::Value> documents)
        : documents_(std::move(documents)), ok_(true)
    {
    }

    bool ok() const noexcept
    {
        return ok_;
    }
    explicit operator bool() const noexcept
    {
        return ok_;
    }
    const std::vector<Json::Value> &documents() const noexcept
    {
        return documents_;
    }
    size_t size() const noexcept
    {
        return documents_.size();
    }
    bool empty() const noexcept
    {
        return documents_.empty();
    }
    // Throws std::out_of_range if index >= size() (via vector::at).
    const Json::Value &operator[](size_t index) const
    {
        return documents_.at(index);
    }

    bool hasInsertedId() const noexcept
    {
        return !insertedId_.empty();
    }
    const std::string &insertedId() const noexcept
    {
        return insertedId_;
    }
    // insertMany only (input order); insertOne sets a 1-element list.
    const std::vector<std::string> &insertedIds() const noexcept
    {
        return insertedIds_;
    }
    bool hasUpsertedId() const noexcept
    {
        return !upsertedId_.empty();
    }
    // Set when an upserting updateOne/updateMany inserted a new
    // document (server reply "upsertedId", stringified like _id).
    const std::string &upsertedId() const noexcept
    {
        return upsertedId_;
    }

    int64_t insertedCount() const noexcept
    {
        return insertedCount_;
    }
    int64_t matchedCount() const noexcept
    {
        return matchedCount_;
    }
    int64_t modifiedCount() const noexcept
    {
        return modifiedCount_;
    }
    int64_t deletedCount() const noexcept
    {
        return deletedCount_;
    }
    // Primary count for the operation: insertedCount for
    // insertOne/insertMany, modifiedCount for updateOne/updateMany,
    // deletedCount for deleteOne/deleteMany, 0 for find/findOne/ping.
    int64_t affectedCount() const noexcept
    {
        return affectedCount_;
    }

  private:
    friend class MongoClientImpl;
    void setOk(bool ok) noexcept
    {
        ok_ = ok;
    }
    void setInsertedId(std::string insertedId)
    {
        insertedId_ = std::move(insertedId);
    }
    void setInsertedIds(std::vector<std::string> insertedIds)
    {
        insertedIds_ = std::move(insertedIds);
    }
    void setUpsertedId(std::string upsertedId)
    {
        upsertedId_ = std::move(upsertedId);
    }
    void setInsertedCount(int64_t count) noexcept
    {
        insertedCount_ = count;
        affectedCount_ = count;
    }
    void setMatchedCount(int64_t count) noexcept
    {
        matchedCount_ = count;
    }
    void setModifiedCount(int64_t count) noexcept
    {
        modifiedCount_ = count;
        affectedCount_ = count;
    }
    void setDeletedCount(int64_t count) noexcept
    {
        deletedCount_ = count;
        affectedCount_ = count;
    }

    std::vector<Json::Value> documents_;
    std::string insertedId_;
    std::vector<std::string> insertedIds_;
    std::string upsertedId_;
    int64_t insertedCount_{0};
    int64_t matchedCount_{0};
    int64_t modifiedCount_{0};
    int64_t deletedCount_{0};
    int64_t affectedCount_{0};
    bool ok_{false};
};

using MongoResultCallback = std::function<void(const MongoResult &)>;
}  // namespace nosql
}  // namespace drogon
