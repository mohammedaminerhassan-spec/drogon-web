#pragma once

#include <drogon/exports.h>
#include <drogon/HttpClient.h>
#include <drogon/HttpResponse.h>
#include <drogon/s3/S3Client.h>
#if defined(__cpp_impl_coroutine)
#include <drogon/utils/coroutine.h>
#endif
#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace drogon
{
namespace s3
{
struct GcsConfig
{
    std::string endpoint{"https://storage.googleapis.com"};
    std::string region{"auto"};
    std::string accessKeyId;
    std::string secretAccessKey;
    std::string sessionToken;
    double timeoutSeconds{0};
    size_t maxBufferedBytes{64 * 1024 * 1024};
    bool ssrfGuardEnabled{true};
    security::SsrfPolicy ssrfPolicy;
};

using GcsCallback = S3Callback;
using GcsResult = S3Result;
using GcsListCallback =
    std::function<void(const S3Result &, const std::vector<std::string> &)>;

/// GCS S3-XML-compatible client. listObjects() paginates through
/// NextMarker pages when the client is managed by std::shared_ptr
/// (GcsClient::create); a stack-constructed client lists a single
/// page only, since the chain cannot keep it alive across pages.
class DROGON_EXPORT GcsClient
    : public std::enable_shared_from_this<GcsClient>
{
  public:
    explicit GcsClient(GcsConfig config);
    static std::shared_ptr<GcsClient> create(GcsConfig config,
                                             HttpClientPtr defaultClient);

    const GcsConfig &config() const
    {
        return config_;
    }

    void setSsrfPolicy(const security::SsrfPolicy &policy);

    void getObject(const std::string &bucket,
                   const std::string &key,
                   GcsCallback callback);
    void putObject(const std::string &bucket,
                   const std::string &key,
                   std::string body,
                   std::string_view contentType,
                   GcsCallback callback);
    void putObject(const std::string &bucket,
                   const std::string &key,
                   std::string body,
                   GcsCallback callback)
    {
        putObject(bucket, key, std::move(body), std::string_view{}, callback);
    }
    void headObject(const std::string &bucket,
                    const std::string &key,
                    GcsCallback callback);
    void deleteObject(const std::string &bucket,
                      const std::string &key,
                      GcsCallback callback);
    void listObjects(const std::string &bucket,
                     const std::string &prefix,
                     GcsListCallback callback);

#if defined(__cpp_impl_coroutine)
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

  private:
    GcsClient(GcsConfig config, HttpClientPtr defaultClient);

    struct ListState
    {
        std::string bucket;
        std::string prefix;
        std::string marker;
        size_t pages{0};
        std::vector<std::string> keys;
        GcsListCallback callback;
    };
    void listNextPage(const std::shared_ptr<GcsClient> &self,
                      const std::shared_ptr<ListState> &state);

    HttpRequestPtr buildSignedRequest(
        HttpMethod method,
        const std::string &bucket,
        const std::string &key,
        const std::vector<std::pair<std::string, std::string>> &query,
        std::string body,
        std::string_view contentType,
        std::string &errorOut);
    bool sendSigned(HttpMethod method,
                    const std::string &bucket,
                    const std::string &key,
                    std::vector<std::pair<std::string, std::string>> query,
                    std::string body,
                    std::string_view contentType,
                    GcsCallback callback);
    void finishWithValidationError(GcsCallback &callback,
                                   std::string message) const;
#if defined(__cpp_impl_coroutine)
    Task<S3Result> sendCoro(HttpMethod method,
                            const std::string &bucket,
                            const std::string &key,
                            std::vector<std::pair<std::string, std::string>>
                                query,
                            std::string body,
                            std::string_view contentType);
#endif

    GcsConfig config_;
    HttpClientPtr defaultClient_;
    SigV4Signer signer_;
    std::string scheme_;
    std::string host_;
    std::string portSuffix_;
    bool endpointValid_{false};
};

using GcsClientPtr = std::shared_ptr<GcsClient>;

}
}
