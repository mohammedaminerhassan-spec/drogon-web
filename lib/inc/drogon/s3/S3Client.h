#pragma once

#include <drogon/exports.h>
#include <drogon/HttpClient.h>
#include <drogon/HttpResponse.h>
#include <drogon/s3/SigV4Signer.h>
#if defined(__cpp_impl_coroutine)
#include <drogon/utils/coroutine.h>
#endif
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace drogon
{
namespace s3
{

enum class AddressingStyle
{
    kPath,
    kVirtualHosted,
};

struct S3Config
{
    std::string endpoint;
    std::string region{"us-east-1"};
    std::string accessKeyId;
    std::string secretAccessKey;
    std::string sessionToken;
    AddressingStyle addressingStyle{AddressingStyle::kPath};
    double timeoutSeconds{0};
    bool ssrfGuardEnabled{true};
    security::SsrfPolicy ssrfPolicy;
    // Upper bound on a single buffered request body (matches the Gcs /
    // Azure clients, same 64 MiB default). Bodies above this are
    // rejected before signing/send so a large put cannot blow up
    // memory; raise it for large uploads.
    size_t maxBufferedBytes{64 * 1024 * 1024};
    // Cap on the number of cached per-bucket HTTP clients (virtual-host
    // addressing). Bucket names can be attacker/tenant controlled, so
    // an unbounded cache would grow without limit; past this cap the
    // least-recently-used client is evicted. Raise it for workloads
    // that legitimately touch many distinct buckets at once.
    size_t maxBucketClients{64};
};

struct S3Result
{
    ReqResult result{ReqResult::NetworkFailure};
    HttpResponsePtr response;
    int statusCode{0};
    std::string errorCode;
    std::string errorMessage;
    std::string requestId;

    bool ok() const
    {
        return result == ReqResult::Ok && statusCode >= 200 &&
               statusCode < 300;
    }
};

using S3Callback = std::function<void(const S3Result &)>;

struct S3PartInfo
{
    int partNumber{0};
    std::string eTag;
};
class DROGON_EXPORT S3Client
{
  public:
    explicit S3Client(S3Config config);
    static std::shared_ptr<S3Client> create(S3Config config,
                                            HttpClientPtr defaultClient);

    const S3Config &config() const
    {
        return config_;
    }

    void setSsrfPolicy(const security::SsrfPolicy &policy);

    void getObject(const std::string &bucket,
                   const std::string &key,
                   S3Callback callback);
    void putObject(const std::string &bucket,
                   const std::string &key,
                   std::string body,
                   std::string_view contentType,
                   S3Callback callback);
    void putObject(const std::string &bucket,
                   const std::string &key,
                   std::string body,
                   S3Callback callback)
    {
        putObject(bucket, key, std::move(body), std::string_view{}, callback);
    }
    void headObject(const std::string &bucket,
                    const std::string &key,
                    S3Callback callback);
    void deleteObject(const std::string &bucket,
                      const std::string &key,
                      S3Callback callback);

    void createMultipartUpload(const std::string &bucket,
                               const std::string &key,
                               S3Callback callback);
    void uploadPart(const std::string &bucket,
                    const std::string &key,
                    const std::string &uploadId,
                    int partNumber,
                    std::string_view data,
                    S3Callback callback);
    void completeMultipartUpload(
        const std::string &bucket,
        const std::string &key,
        const std::string &uploadId,
        const std::vector<S3PartInfo> &parts,
        S3Callback callback);
    void abortMultipartUpload(const std::string &bucket,
                              const std::string &key,
                              const std::string &uploadId,
                              S3Callback callback);
    void uploadObjectMultipart(const std::string &bucket,
                               const std::string &key,
                               std::string data,
                               size_t partSize,
                               S3Callback callback);

#ifdef __cpp_impl_coroutine
    Task<S3Result> getObjectCoro(const std::string &bucket,
                                 const std::string &key);
    Task<S3Result> putObjectCoro(const std::string &bucket,
                                 const std::string &key,
                                 std::string body,
                                 std::string_view contentType);
    Task<S3Result> headObjectCoro(const std::string &bucket,
                                  const std::string &key);
    Task<S3Result> deleteObjectCoro(const std::string &bucket,
                                    const std::string &key);
#endif
    static std::string extractXmlText(std::string_view xml,
                                      std::string_view tag);

  private:
    S3Client(S3Config config, HttpClientPtr defaultClient);

    HttpClientPtr clientForBucket(const std::string &bucket);
    bool useVirtualHosted(const std::string &bucket) const;
    HttpRequestPtr buildSignedRequest(
        HttpMethod method,
        const std::string &bucket,
        const std::string &key,
        const std::vector<std::pair<std::string, std::string>> &query,
        std::string body,
        std::string_view contentType,
        HttpClientPtr &clientOut,
        std::string &errorOut);
    bool sendSigned(HttpMethod method,
                    const std::string &bucket,
                    const std::string &key,
                    std::vector<std::pair<std::string, std::string>> query,
                    std::string body,
                    std::string_view contentType,
                    S3Callback callback);
    void finishWithValidationError(S3Callback &callback,
                                   std::string message) const;
#ifdef __cpp_impl_coroutine
    Task<S3Result> sendCoro(HttpMethod method,
                      const std::string &bucket,
                      const std::string &key,
                      std::string body,
                      std::string_view contentType);
#endif

    S3Config config_;
    HttpClientPtr defaultClient_;
    SigV4Signer signer_;
    std::string scheme_;
    std::string host_;
    std::string portSuffix_;
    bool endpointValid_{false};

    mutable std::mutex clientsMutex_;
    // Per-bucket client cache with an LRU access stamp so it can be
    // bounded (see S3Config::maxBucketClients). bucketClientClock_ is
    // a monotonic counter guarded by clientsMutex_.
    struct BucketClientEntry
    {
        HttpClientPtr client;
        uint64_t lastUsed{0};
    };
    std::unordered_map<std::string, BucketClientEntry> bucketClients_;
    uint64_t bucketClientClock_{0};
};

using S3ClientPtr = std::shared_ptr<S3Client>;

}
}
