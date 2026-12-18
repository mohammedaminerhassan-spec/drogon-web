
#include <drogon/HttpRequest.h>
#include <drogon/MultiPart.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace
{
constexpr std::size_t kMaxInputSize = 64 * 1024;
constexpr std::string_view kBoundary = "drogonfuzzboundary";
}

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t *data,
                                      std::size_t size)
{
    if (size > kMaxInputSize)
        return 0;
    const std::string_view input{reinterpret_cast<const char *>(data), size};

    auto req = drogon::HttpRequest::newHttpRequest();
    req->setMethod(drogon::Post);
    req->addHeader("content-type",
                   std::string{"multipart/form-data; boundary="} +
                       std::string{kBoundary});
    req->setBody(std::string{input});

    drogon::MultiPartParser parser;
    const int result = parser.parse(req);
    if (result == 0)
    {
        (void)parser.getFiles();
        (void)parser.getParameters();
    }
    return 0;
}
