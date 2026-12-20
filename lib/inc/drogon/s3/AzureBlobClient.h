#pragma once

#include <drogon/exports.h>
#include <drogon/HttpClient.h>
#include <drogon/HttpResponse.h>
#include <drogon/s3/S3Client.h>
#if defined(__cpp_impl_coroutine)
#include <drogon/utils/coroutine.h>
#endif
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace drogon
{
namespace s3
{
struct AzureBlobConfig
{
    std::string accountName;
    std::string accountKeyBase64;
    std::string endpoint;
    std::string apiVersion{"2020-04-01"};
    double timeoutSeconds{0};
    size_t maxBufferedBytes{64 * 1024 * 1024};
    bool ssrfGuardEnabled{true};
    security::SsrfPolicy ssrfPolicy;
};

struct AzureSasOptions
{
    std::string permissions{"r"};
    int64_t expiresUnixSeconds{0};
    int64_t startsUnixSeconds{0};
    std::string protocol{"https"};
};

using AzureCallback = S3Callback;
using AzureResult = S3Result;
using AzureListCallback =
    std::function<void(const S3Result &, const std::vector<std::string> &)>;

/// Azure Blob client (SharedKey auth). listObjects() paginates
/// through NextMarker pages when the client is managed by
/// std::shared_ptr (AzureBlobClient::create); a stack-constructed
/// client lists a single page only, since the chain cannot keep it
/// alive across pages.
class DROGON_EXPORT AzureBlobClient
    : public std::enable_shared_from_this<AzureBlobClient>
{
  public:
    explicit AzureBlobClient(AzureBlobConfig config);
    static std::shared_ptr<AzureBlobClient> create(AzureBlobConfig config,
                                                   HttpClientPtr defaultClient);

    const AzureBlobConfig &config() const
    {
        return config_;
    }

    void setSsrfPolicy(const security::SsrfPolicy &policy);
    std::string endpoint() const
    {
        return endpoint_;
    }

    void getObject(const std::string &container,
                   const std::string &blob,
                   AzureCallback callback);
    void putObject(const std::string &container,
                   const std::string &blob,
                   std::string body,
                   std::string_view contentType,
                   AzureCallback callback);
    void putObject(const std::string &container,
                   const std::string &blob,
                   std::string body,
                   AzureCallback callback)
    {
        putObject(container,
                  blob,
                  std::move(body),
                  std::string_view{},
                  callback);
    }
    void headObject(const std::string &container,
                    const std::string &blob,
                    AzureCallback callback);
    void deleteObject(const std::string &container,
                      const std::string &blob,
                      AzureCallback callback);
    void listObjects(const std::string &container,
                     const std::string &prefix,
                     AzureListCallback callback);
    std::string generateSasUrl(const std::string &container,
                               const std::string &blob,
                               const AzureSasOptions &options) const;

#if defined(__cpp_impl_coroutine)
    Task<S3Result> getObjectCoro(const std::string &container,
                                 const std::string &blob);
    Task<S3Result> putObjectCoro(const std::string &container,
                                 const std::string &blob,
                                 std::string body,
                                 std::string_view contentType);
    Task<S3Result> headObjectCoro(const std::string &container,
                                  const std::string &blob);
    Task<S3Result> deleteObjectCoro(const std::string &container,
                                    const std::string &blob);
#endif

  private:
    AzureBlobClient(AzureBlobConfig config, HttpClientPtr defaultClient);

    struct ListState
    {
        std::string container;
        std::string prefix;
        std::string marker;
        size_t pages{0};
        std::vector<std::string> names;
        AzureListCallback callback;
    };
    void listNextPage(const std::shared_ptr<AzureBlobClient> &self,
                      const std::shared_ptr<ListState> &state);

    HttpRequestPtr buildSignedRequest(
        HttpMethod method,
        const std::string &container,
        const std::string &blob,
        const std::vector<std::pair<std::string, std::string>> &query,
        std::string body,
        std::string_view contentType,
        std::string &errorOut);
    bool sendSigned(HttpMethod method,
                    const std::string &container,
                    const std::string &blob,
                    std::vector<std::pair<std::string, std::string>> query,
                    std::string body,
                    std::string_view contentType,
                    AzureCallback callback);
    void finishWithValidationError(AzureCallback &callback,
                                   std::string message) const;
#if defined(__cpp_impl_coroutine)
    Task<S3Result> sendCoro(HttpMethod method,
                            const std::string &container,
                            const std::string &blob,
                            std::vector<std::pair<std::string, std::string>>
                                query,
                            std::string body,
                            std::string_view contentType);
#endif

    AzureBlobConfig config_;
    HttpClientPtr defaultClient_;
    std::string accountKeyBytes_;
    std::string endpoint_;
    std::string host_;
    std::string portSuffix_;
    std::string pathPrefix_;
    bool endpointValid_{false};
};

using AzureBlobClientPtr = std::shared_ptr<AzureBlobClient>;

}
}
