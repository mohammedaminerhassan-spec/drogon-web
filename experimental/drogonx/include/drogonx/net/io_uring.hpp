#pragma once

#if defined(__linux__)

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <system_error>

#include <linux/io_uring.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <sys/socket.h>

namespace drogonx::net {

// Minimal single-owner io_uring ring. It exposes raw SQEs/CQEs and deliberately
// leaves operation lifetime, cancellation, buffer ownership and connection state
// to a higher layer. One thread owns submission and completion consumption.
// Kernel support and permissions are checked by io_uring_setup.
class IoUring final {
public:
    explicit IoUring(unsigned entries) {
        if (entries == 0)
            throw std::invalid_argument("io_uring entries must be non-zero");

        io_uring_params params{};
        const long ring_fd = ::syscall(__NR_io_uring_setup, entries, &params);
        if (ring_fd < 0)
            throw std::system_error(errno, std::generic_category(),
                                    "io_uring_setup");
        fd_ = static_cast<int>(ring_fd);
        params_ = params;

        try {
            map_rings();
            bind_offsets();
        } catch (...) {
            cleanup();
            throw;
        }
    }

    ~IoUring() { cleanup(); }

    IoUring(const IoUring &) = delete;
    IoUring &operator=(const IoUring &) = delete;
    IoUring(IoUring &&) = delete;
    IoUring &operator=(IoUring &&) = delete;

    // Returns null when the kernel submission ring has no free slot.
    [[nodiscard]] io_uring_sqe *get_sqe() noexcept {
        const unsigned head = load_acquire(sq_head_);
        if (local_sq_tail_ - head >= *sq_entries_)
            return nullptr;

        const unsigned index = local_sq_tail_ & *sq_mask_;
        io_uring_sqe *entry = &sqes_[index];
        std::memset(entry, 0, sizeof(*entry));
        sq_array_[index] = index;
        ++local_sq_tail_;
        return entry;
    }

    [[nodiscard]] io_uring_sqe *prepare_nop(std::uint64_t user_data) noexcept {
        auto *entry = get_sqe();
        if (entry == nullptr)
            return nullptr;
        entry->opcode = IORING_OP_NOP;
        entry->user_data = user_data;
        return entry;
    }

    [[nodiscard]] io_uring_sqe *prepare_accept(
        int socket_fd, sockaddr *address, socklen_t *address_length,
        int accept_flags, std::uint64_t user_data) noexcept {
        auto *entry = get_sqe();
        if (entry == nullptr)
            return nullptr;
        entry->opcode = IORING_OP_ACCEPT;
        entry->fd = socket_fd;
        entry->addr = reinterpret_cast<std::uint64_t>(address);
        entry->off = reinterpret_cast<std::uint64_t>(address_length);
        entry->accept_flags = static_cast<std::uint32_t>(accept_flags);
        entry->user_data = user_data;
        return entry;
    }

    [[nodiscard]] io_uring_sqe *prepare_recv(
        int socket_fd, void *buffer, unsigned length, int flags,
        std::uint64_t user_data) noexcept {
        auto *entry = get_sqe();
        if (entry == nullptr)
            return nullptr;
        entry->opcode = IORING_OP_RECV;
        entry->fd = socket_fd;
        entry->addr = reinterpret_cast<std::uint64_t>(buffer);
        entry->len = length;
        entry->msg_flags = static_cast<std::uint32_t>(flags);
        entry->user_data = user_data;
        return entry;
    }

    [[nodiscard]] io_uring_sqe *prepare_send(
        int socket_fd, const void *buffer, unsigned length, int flags,
        std::uint64_t user_data) noexcept {
        auto *entry = get_sqe();
        if (entry == nullptr)
            return nullptr;
        entry->opcode = IORING_OP_SEND;
        entry->fd = socket_fd;
        entry->addr = reinterpret_cast<std::uint64_t>(buffer);
        entry->len = length;
        entry->msg_flags = static_cast<std::uint32_t>(flags);
        entry->user_data = user_data;
        return entry;
    }

    [[nodiscard]] io_uring_sqe *prepare_close(
        int socket_fd, std::uint64_t user_data) noexcept {
        auto *entry = get_sqe();
        if (entry == nullptr)
            return nullptr;
        entry->opcode = IORING_OP_CLOSE;
        entry->fd = socket_fd;
        entry->user_data = user_data;
        return entry;
    }

    [[nodiscard]] io_uring_sqe *prepare_cancel(
        std::uint64_t target_user_data, std::uint64_t user_data) noexcept {
        auto *entry = get_sqe();
        if (entry == nullptr)
            return nullptr;
        entry->opcode = IORING_OP_ASYNC_CANCEL;
        entry->addr = target_user_data;
        entry->cancel_flags = 0;
        entry->user_data = user_data;
        return entry;
    }

    // Publishes prepared SQEs and submits as many as the kernel accepts.
    [[nodiscard]] unsigned submit() {
        const unsigned pending = local_sq_tail_ - submitted_sq_tail_;
        if (pending == 0)
            return 0;

        store_release(sq_tail_, local_sq_tail_);
        const long result = ::syscall(
            __NR_io_uring_enter, fd_, pending, 0U, 0U, nullptr, 0U);
        if (result < 0)
            throw std::system_error(errno, std::generic_category(),
                                    "io_uring_enter submit");

        const unsigned accepted = static_cast<unsigned>(
            std::min<long>(result, static_cast<long>(pending)));
        submitted_sq_tail_ += accepted;
        return accepted;
    }

    // Publishes currently prepared SQEs and waits for min_complete CQEs.
    [[nodiscard]] unsigned submit_and_wait(unsigned min_complete) {
        const unsigned pending = local_sq_tail_ - submitted_sq_tail_;
        if (pending != 0)
            store_release(sq_tail_, local_sq_tail_);

        const unsigned flags = min_complete == 0 ? 0U : IORING_ENTER_GETEVENTS;
        long result = 0;
        do {
            result = ::syscall(
                __NR_io_uring_enter, fd_, pending, min_complete, flags, nullptr, 0U);
        } while (result < 0 && errno == EINTR);
        if (result < 0)
            throw std::system_error(errno, std::generic_category(),
                                    "io_uring_enter submit_and_wait");

        const unsigned accepted = static_cast<unsigned>(
            std::min<long>(result, static_cast<long>(pending)));
        submitted_sq_tail_ += accepted;
        return accepted;
    }

    [[nodiscard]] const io_uring_cqe *peek_cqe() const noexcept {
        const unsigned head = load_relaxed(cq_head_);
        const unsigned tail = load_acquire(cq_tail_);
        if (head == tail)
            return nullptr;
        return &cqes_[head & *cq_mask_];
    }

    // Blocks until at least one CQE is available.
    [[nodiscard]] const io_uring_cqe *wait_cqe() {
        if (const auto *entry = peek_cqe(); entry != nullptr)
            return entry;

        long result = 0;
        do {
            result = ::syscall(
                __NR_io_uring_enter, fd_, 0U, 1U,
                IORING_ENTER_GETEVENTS, nullptr, 0U);
        } while (result < 0 && errno == EINTR);
        if (result < 0)
            throw std::system_error(errno, std::generic_category(),
                                    "io_uring_enter wait");
        return peek_cqe();
    }

    // CQEs must be consumed in order and advanced exactly once.
    void advance_cq(unsigned count = 1) noexcept {
        const unsigned head = load_relaxed(cq_head_);
        store_release(cq_head_, head + count);
    }

    [[nodiscard]] unsigned submission_capacity() const noexcept {
        return params_.sq_entries;
    }

    [[nodiscard]] unsigned completion_capacity() const noexcept {
        return params_.cq_entries;
    }

    [[nodiscard]] unsigned features() const noexcept { return params_.features; }
    [[nodiscard]] int native_handle() const noexcept { return fd_; }

private:
    [[nodiscard]] static unsigned load_relaxed(unsigned *value) noexcept {
        return std::atomic_ref<unsigned>(*value).load(std::memory_order_relaxed);
    }

    [[nodiscard]] static unsigned load_acquire(unsigned *value) noexcept {
        return std::atomic_ref<unsigned>(*value).load(std::memory_order_acquire);
    }

    static void store_release(unsigned *value, unsigned desired) noexcept {
        std::atomic_ref<unsigned>(*value).store(desired, std::memory_order_release);
    }

    [[nodiscard]] static void *map_memory(std::size_t length, int fd,
                                           off_t offset) {
        void *mapping = ::mmap(nullptr, length, PROT_READ | PROT_WRITE,
                               MAP_SHARED | MAP_POPULATE, fd, offset);
        if (mapping == MAP_FAILED)
            throw std::system_error(errno, std::generic_category(),
                                    "mmap io_uring ring");
        return mapping;
    }

    void map_rings() {
        sq_ring_size_ = params_.sq_off.array +
                        params_.sq_entries * sizeof(unsigned);
        cq_ring_size_ = params_.cq_off.cqes +
                        params_.cq_entries * sizeof(io_uring_cqe);

        if ((params_.features & IORING_FEAT_SINGLE_MMAP) != 0) {
            sq_ring_size_ = std::max(sq_ring_size_, cq_ring_size_);
            sq_ring_ = map_memory(sq_ring_size_, fd_, IORING_OFF_SQ_RING);
            cq_ring_ = sq_ring_;
        } else {
            sq_ring_ = map_memory(sq_ring_size_, fd_, IORING_OFF_SQ_RING);
            cq_ring_ = map_memory(cq_ring_size_, fd_, IORING_OFF_CQ_RING);
        }

        sqes_size_ = params_.sq_entries * sizeof(io_uring_sqe);
        sqes_mapping_ = map_memory(sqes_size_, fd_, IORING_OFF_SQES);
        sqes_ = static_cast<io_uring_sqe *>(sqes_mapping_);
    }

    void bind_offsets() noexcept {
        auto *sq = static_cast<std::byte *>(sq_ring_);
        auto *cq = static_cast<std::byte *>(cq_ring_);

        sq_head_ = reinterpret_cast<unsigned *>(sq + params_.sq_off.head);
        sq_tail_ = reinterpret_cast<unsigned *>(sq + params_.sq_off.tail);
        sq_mask_ = reinterpret_cast<unsigned *>(sq + params_.sq_off.ring_mask);
        sq_entries_ = reinterpret_cast<unsigned *>(sq + params_.sq_off.ring_entries);
        sq_array_ = reinterpret_cast<unsigned *>(sq + params_.sq_off.array);

        cq_head_ = reinterpret_cast<unsigned *>(cq + params_.cq_off.head);
        cq_tail_ = reinterpret_cast<unsigned *>(cq + params_.cq_off.tail);
        cq_mask_ = reinterpret_cast<unsigned *>(cq + params_.cq_off.ring_mask);
        cqes_ = reinterpret_cast<io_uring_cqe *>(cq + params_.cq_off.cqes);

        local_sq_tail_ = load_relaxed(sq_tail_);
        submitted_sq_tail_ = local_sq_tail_;
    }

    void cleanup() noexcept {
        if (sqes_mapping_ != MAP_FAILED) {
            (void)::munmap(sqes_mapping_, sqes_size_);
            sqes_mapping_ = MAP_FAILED;
            sqes_ = nullptr;
        }
        if (cq_ring_ != MAP_FAILED && cq_ring_ != sq_ring_) {
            (void)::munmap(cq_ring_, cq_ring_size_);
            cq_ring_ = MAP_FAILED;
        }
        if (sq_ring_ != MAP_FAILED) {
            (void)::munmap(sq_ring_, sq_ring_size_);
            sq_ring_ = MAP_FAILED;
        }
        if (fd_ >= 0) {
            (void)::close(fd_);
            fd_ = -1;
        }
    }

    int fd_{-1};
    io_uring_params params_{};

    void *sq_ring_{MAP_FAILED};
    void *cq_ring_{MAP_FAILED};
    void *sqes_mapping_{MAP_FAILED};
    std::size_t sq_ring_size_{0};
    std::size_t cq_ring_size_{0};
    std::size_t sqes_size_{0};

    io_uring_sqe *sqes_{nullptr};
    io_uring_cqe *cqes_{nullptr};

    unsigned *sq_head_{nullptr};
    unsigned *sq_tail_{nullptr};
    unsigned *sq_mask_{nullptr};
    unsigned *sq_entries_{nullptr};
    unsigned *sq_array_{nullptr};

    unsigned *cq_head_{nullptr};
    unsigned *cq_tail_{nullptr};
    unsigned *cq_mask_{nullptr};

    unsigned local_sq_tail_{0};
    unsigned submitted_sq_tail_{0};
};

} // namespace drogonx::net
#endif // __linux__
