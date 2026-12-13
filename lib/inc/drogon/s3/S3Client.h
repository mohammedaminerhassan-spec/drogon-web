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
    // endpoint/bucket/key. Works with every S3 compatible endpoint,
    // including local ones such as MinIO.
    kPath,
    // bucket.endpoint/key. Per bucket endpoint clients are created
    // and cached by this client.
    kVirtualHosted,
};

struct S3Config
{
    // Scheme, host and optional port, for example
    // "https://s3.us-east-1.amazonaws.com" or "http://127.0.0.1:9000".
    std::string endpoint;
    std::string region{"us-east-1"};
    std::string accessKeyId;
    std::string secretAccessKey;
    std::string sessionToken;
    AddressingStyle addressingStyle{AddressingStyle::kPath};
    // Per request timeout in seconds, passed to HttpClient. Zero
    // means no timeout, matching the HttpClient default. This is the
    // seam for a future drogon::Deadline based timeout.
    double timeoutSeconds{0};
    // When true, ssrfPolicy is installed on every HttpClient this
    // S3Client uses (including per-bucket virtual-hosted clients and
    // a caller-supplied default client). Off by default so local
    // endpoints (MinIO etc.) keep working; list them in
    // ssrfPolicy.allowHosts when enabling the guard.
    bool ssrfGuardEnabled{false};
    security::SsrfPolicy ssrfPolicy;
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

// Minimal S3 client built on drogon::HttpClient. Requests are signed
// with SigV4Signer (see SigV4Signer.h) and sent through the normal
// async HttpClient API, so connection pooling, retries and HTTP/2
// settings of the underlying client apply unchanged.
//
// Body handling: HttpRequest has no streaming upload API, so bodies
// are copied into the request. putObject and uploadPart copy the
// given bytes once. uploadObjectMultipart takes ownership of the
// whole object and sends it part by part, which bounds the extra
// memory to one part at a time. Callers must not mutate buffers
// referenced by std::string_view arguments after the call returns
// for the single request operations without copying first: the bytes
// are copied synchronously into the HttpRequest before this call
// returns, so the view only needs to stay valid for the call itself.
//
// Local validation failures (empty bucket or key, invalid endpoint,
// signing failure, too many parts) invoke the callback synchronously
// with result ReqResult::BadResponse and statusCode 0. Transport
// failures report the ReqResult from HttpClient. HTTP error statuses
// report ReqResult::Ok with the S3 XML Code and Message extracted
// into errorCode and errorMessage when present.
//
// There is no AWS SDK dependency.
class DROGON_EXPORT S3Client
{
  public:
    explicit S3Client(S3Config config);
    // Client backed by a caller supplied HttpClient for the
    // configured endpoint. Virtual hosted addressing still creates
    // per bucket clients for the derived hosts.
    static std::shared_ptr<S3Client> create(S3Config config,
                                            HttpClientPtr defaultClient);

    const S3Config &config() const
    {
        return config_;
    }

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

    // Creates a multipart upload, uploads the object sequentially in
    // parts of partSize bytes (8 MiB when partSize is 0, raised to
    // the S3 minimum of 5 MiB when multipart is needed), then
    // completes it. Objects that fit in one part are sent with a
    // single PUT instead. On any part failure the upload is aborted
    // and the callback receives the failure that stopped it. The
    // S3Client object must outlive this operation: the orchestration
    // state refers back to it from the callbacks.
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

    // Extracts the text content of the first <tag>...</tag> element.
    // Returns an empty string when the tag is absent.
    static std::string extractXmlText(std::string_view xml,
                                      std::string_view tag);

  private:
    S3Client(S3Config config, HttpClientPtr defaultClient);

    HttpClientPtr clientForBucket(const std::string &bucket);
    bool useVirtualHosted(const std::string &bucket) const;
    // Builds and signs one request, returning the client chosen for
    // the bucket through clientOut. Returns nullptr and fills
    // errorOut on a local validation failure.
    HttpRequestPtr buildSignedRequest(
        HttpMethod method,
        const std::string &bucket,
        const std::string &key,
        const std::vector<std::pair<std::string, std::string>> &query,
        std::string body,
        std::string_view contentType,
        HttpClientPtr &clientOut,
        std::string &errorOut);
    // Builds, signs and sends one request. Returns false after
    // invoking the callback with a validation failure.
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
    std::string scheme_;
    std::string host_;
    std::string portSuffix_;
    bool endpointValid_{false};

    mutable std::mutex clientsMutex_;
    std::unordered_map<std::string, HttpClientPtr> bucketClients_;
};

using S3ClientPtr = std::shared_ptr<S3Client>;

}  // namespace s3
}  // namespace drogon
