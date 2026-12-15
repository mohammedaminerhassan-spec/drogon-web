#include <ultrantor/net/inner/BufferNode.h>
#include <unistd.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <algorithm>

#ifndef O_CLOEXEC
#define O_CLOEXEC 0
#endif

namespace ultrantor
{
static const size_t kMaxSendFileBufferSize = 16 * 1024;
class FileBufferNode : public BufferNode
{
  public:
    FileBufferNode(const char *fileName, long long offset, long long length)
    {
        assert(offset >= 0);
        if (offset < 0)
        {
            LOG_ERROR << "offset must be greater than or equal to 0";
            isDone_ = true;
            return;
        }
        sendFd_ = open(fileName, O_RDONLY | O_CLOEXEC);

        if (sendFd_ < 0)
        {
            LOG_SYSERR << fileName << " open error";
            isDone_ = true;
            return;
        }
        initFromFd(offset, length);
    }
    FileBufferNode(int fd, long long offset, long long length)
        : sendFd_(fd)
    {
        assert(offset >= 0);
        if (offset < 0)
        {
            LOG_ERROR << "offset must be greater than or equal to 0";
            isDone_ = true;
            return;
        }
        initFromFd(offset, length);
    }

  private:
    void initFromFd(long long offset, long long length)
    {
        struct stat filestat;
        if (fstat(sendFd_, &filestat) < 0)
        {
            LOG_SYSERR << "FileBufferNode fstat error";
            close(sendFd_);
            sendFd_ = -1;
            isDone_ = true;
            return;
        }
        if (length == 0)
        {
            if (offset >= filestat.st_size)
            {
                LOG_ERROR << "The file size is " << filestat.st_size
                          << " bytes, but the offset is " << offset
                          << " bytes and the length is " << length << " bytes";
                close(sendFd_);
                sendFd_ = -1;
                isDone_ = true;
                return;
            }
            fileBytesToSend_ = filestat.st_size - offset;
        }
        else
        {
            if (length > filestat.st_size - offset)
            {
                LOG_ERROR << "The file size is " << filestat.st_size
                          << " bytes, but the offset is " << offset
                          << " bytes and the length is " << length << " bytes";
                close(sendFd_);
                sendFd_ = -1;
                isDone_ = true;
                return;
            }
            fileBytesToSend_ = length;
        }
        // Do not lseek here: the sendfile() path passes the offset
        // explicitly and never needs the file position, so seeking
        // would be a wasted syscall per sendFile. readPos_ = -1
        // forces the lazy resync in getData() (used only by the
        // read() fallback path) to seek on first use.
        currentOffset_ = offset;
        readPos_ = -1;
    }

  public:
    bool isFile() const override
    {
        return true;
    }
    int getFd() const override
    {
        return sendFd_;
    }
    long long currentOffset() const override
    {
        return currentOffset_;
    }
    void getData(const char *&data, size_t &len) override
    {
        if (msgBufferPtr_ == nullptr)
        {
            msgBufferPtr_ = std::make_unique<MsgBuffer>(
                (std::min)(kMaxSendFileBufferSize,
                           static_cast<size_t>(fileBytesToSend_)));
        }
        if (msgBufferPtr_->readableBytes() == 0 && fileBytesToSend_ > 0 &&
            sendFd_ >= 0)
        {
            // The buffer is empty here, so the next byte to send is
            // currentOffset_. Explicit-offset sendfile() calls do
            // not move the file position, so after such sends
            // readPos_ lags currentOffset_; resync only then (the
            // pure read() path never diverges and never lseeks).
            if (readPos_ != currentOffset_)
            {
                if (::lseek(sendFd_, static_cast<off_t>(currentOffset_),
                            SEEK_SET) != static_cast<off_t>(-1))
                {
                    readPos_ = currentOffset_;
                }
            }
            msgBufferPtr_->ensureWritableBytes(
                (std::min)(kMaxSendFileBufferSize,
                           static_cast<size_t>(fileBytesToSend_)));
            const auto bytesToRead =
                (std::min)(msgBufferPtr_->writableBytes(),
                           static_cast<size_t>(fileBytesToSend_));
            auto n = read(sendFd_, msgBufferPtr_->beginWrite(), bytesToRead);
            if (n > 0)
            {
                msgBufferPtr_->hasWritten(n);
                readPos_ += n;
            }
            else if (n == 0)
            {
                LOG_TRACE << "Read the end of file.";
            }
            else
            {
                LOG_SYSERR << "FileBufferNode::getData()";
            }
        }
        data = msgBufferPtr_->peek();
        len = msgBufferPtr_->readableBytes();
    }
    void retrieve(size_t len) override
    {
        if (msgBufferPtr_)
        {
            msgBufferPtr_->retrieve(len);
        }
        fileBytesToSend_ -= static_cast<long long>(len);
        if (fileBytesToSend_ < 0)
            fileBytesToSend_ = 0;
        currentOffset_ += static_cast<long long>(len);
    }
    long long remainingBytes() const override
    {
        if (isDone_)
            return 0;
        return fileBytesToSend_;
    }
    ~FileBufferNode() override
    {
        if (sendFd_ >= 0)
        {
            close(sendFd_);
        }
    }
    bool available() const override
    {
        return sendFd_ >= 0;
    }

  private:
    int sendFd_{-1};
    long long fileBytesToSend_{0};
    // Offset of the next byte to be sent (advanced by retrieve())
    // and a mirror of the fd file position (advanced by read()).
    // They diverge only across explicit-offset sendfile() sends,
    // which do not move the file position.
    long long currentOffset_{0};
    long long readPos_{0};
    std::unique_ptr<MsgBuffer> msgBufferPtr_;
};

BufferNodePtr BufferNode::newFileBufferNode(const char *fileName,
                                            long long offset,
                                            long long length)
{
    return std::make_shared<FileBufferNode>(fileName, offset, length);
}
}
