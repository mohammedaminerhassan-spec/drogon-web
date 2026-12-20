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
    size_t maxBufferedBytes{64 * 1024 * 1024};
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
/// S3-compatible object storage client.
///
/// NOTE: uploadObjectMultipart() runs an asynchronous chain of signed
/// requests and keeps the client alive for its duration by capturing a
/// shared_ptr to itself, so it requires an instance managed by
/// std::shared_ptr (e.g. S3Client::create()). Calling it on a
/// stack- or value-constructed client reports a validation error
/// instead of risking a use-after-free.
class DROGON_EXPORT S3Client : public std::enable_shared_from_this<S3Client>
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
    /// Decodes XML entity references (&amp; &lt; &gt; &quot; &apos;
    /// and numeric character references) from a text-node value, e.g.
    /// object keys or blob names returned by list operations. Text
    /// without '&' is returned unchanged.
    static std::string xmlUnescape(std::string_view text);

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
