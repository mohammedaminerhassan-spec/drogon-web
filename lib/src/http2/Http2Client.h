#pragma once

#include "../impl_forwards.h"
#include <drogon/HttpRequest.h>
#include <ultrantor/net/TcpConnection.h>
#include <ultrantor/utils/MsgBuffer.h>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace drogon
{
class Http2ClientSession : public std::enable_shared_from_this<Http2ClientSession>
{
  public:
    struct Callbacks
    {
        std::function<bool(int32_t streamId, const char *data, size_t len)>
            onData;
        std::function<void(int32_t streamId,
                           ReqResult result,
                           const HttpResponseImplPtr &resp,
                           bool responseStarted,
                           size_t streamedBytes)>
            onComplete;
        std::function<void(size_t sent, size_t received)> onWireBytes;
        std::function<void(int32_t lastStreamId)> onGoAway;
        std::function<void()> onSettingsChanged;
    };

    struct DrainedStream
    {
        int32_t streamId{0};
        ReqResult result{ReqResult::NetworkFailure};
        HttpResponseImplPtr response;
        bool responseStarted{false};
        size_t streamedBytes{0};
    };
    static std::shared_ptr<Http2ClientSession> create(
        const ultrantor::TcpConnectionPtr &conn,
        const std::string &authority);

    ~Http2ClientSession();

    void setCallbacks(Callbacks callbacks);
    void setMaxBodySize(size_t maxBytes);
    bool sendRequest(const HttpRequestPtr &req,
                     double timeoutSeconds,
                     int32_t *streamIdOut);
    void onMessage(ultrantor::MsgBuffer *buf);
    bool cancelStream(int32_t streamId, ReqResult result);
    std::vector<DrainedStream> failAllStreams(ReqResult result);
    void onDisconnect();

    size_t activeStreams() const;
    bool canSubmit() const;
    bool isUnavailable() const;
    struct Impl;
    Http2ClientSession() = default;

  private:
    std::shared_ptr<Impl> impl_;
};

}
