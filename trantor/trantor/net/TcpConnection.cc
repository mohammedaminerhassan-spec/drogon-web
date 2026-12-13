#include <trantor/net/TcpConnection.h>

namespace trantor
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

std::size_t TcpConnection::sendPendingBytes() const noexcept
{
    return outputBufferBytesQueued();
}

}
