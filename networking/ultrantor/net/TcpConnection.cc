#include <ultrantor/net/TcpConnection.h>

namespace ultrantor
{
void TcpConnection::sendv(std::vector<IoSlice> &&slices)
{
    for (const auto &slice : slices)
    {
        if (slice.data == nullptr || slice.size == 0)
            continue;
        send(slice.data, slice.size);
    }
}

void TcpConnection::sendv(const IoSlice *slices, std::size_t count)
{
    if (slices == nullptr || count == 0)
        return;
    std::vector<IoSlice> owned;
    owned.reserve(count);
    for (std::size_t i = 0; i < count; ++i)
        owned.push_back(slices[i]);
    sendv(std::move(owned));
}

void TcpConnection::startEncryption(
    TLSPolicyPtr policy,
    bool isServer,
    SSLContextPtr context,
    std::function<void(const TcpConnectionPtr &)> upgradeCallback)
{
    (void)context;
    startEncryption(std::move(policy),
                    isServer,
                    std::move(upgradeCallback));
}

std::size_t TcpConnection::sendPendingBytes() const noexcept
{
    return outputBufferBytesQueued();
}

}
