#pragma once

#include <drogonx/runtime/cpu_topology.hpp>

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#if defined(__linux__)
#include <cerrno>
#include <linux/mempolicy.h>
#include <memory>
#include <memory_resource>
#include <stdexcept>
#include <new>
#include <span>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace drogonx::runtime {
struct NumaNodeInfo {
    std::uint32_t id{0};
    std::vector<CpuId> cpus;
};

// Parses Linux cpulist syntax such as "0-3,8,10-11".
[[nodiscard]] inline std::vector<CpuId> parse_cpu_list(std::string_view text) {
    std::vector<CpuId> cpus;
    std::size_t cursor = 0;
    while (cursor < text.size()) {
        const std::size_t comma = text.find(',', cursor);
        const std::string_view item = text.substr(
            cursor, comma == std::string_view::npos ? text.size() - cursor : comma - cursor);
        if (item.empty()) return {};
        const std::size_t dash = item.find('-');
        CpuId first = 0;
        CpuId last = 0;
        const auto first_text = item.substr(0, dash);
        const auto first_result = std::from_chars(
            first_text.data(), first_text.data() + first_text.size(), first);
        if (first_result.ec != std::errc{} ||
            first_result.ptr != first_text.data() + first_text.size())
            return {};
        last = first;
        if (dash != std::string_view::npos) {
            const auto last_text = item.substr(dash + 1);
            const auto last_result = std::from_chars(
                last_text.data(), last_text.data() + last_text.size(), last);
            if (last_text.empty() || last_result.ec != std::errc{} ||
                last_result.ptr != last_text.data() + last_text.size() || last < first)
                return {};
        }
        if (static_cast<std::uint64_t>(last) - first > 1'000'000ULL) return {};
        for (std::uint64_t cpu = first; cpu <= last; ++cpu)
            cpus.push_back(static_cast<CpuId>(cpu));
        if (comma == std::string_view::npos) break;
        if (comma + 1 == text.size()) return {};
        cursor = comma + 1;
    }
    std::sort(cpus.begin(), cpus.end());
    cpus.erase(std::unique(cpus.begin(), cpus.end()), cpus.end());
    return cpus;
}

[[nodiscard]] inline std::vector<NumaNodeInfo> discover_numa_topology(
    const std::filesystem::path &sysfs_root = "/sys/devices/system/node") {
    std::vector<NumaNodeInfo> result;
#if defined(__linux__)
    std::error_code error;
    const auto allowed = available_cpus();
    for (std::filesystem::directory_iterator it{sysfs_root, error}, end;
         !error && it != end; it.increment(error)) {
        if (!it->is_directory(error) || error) continue;
        const std::string name = it->path().filename().string();
        if (name.size() <= 4 || name.compare(0, 4, "node") != 0) continue;
        std::uint32_t id = 0;
        const std::string_view digits{name.data() + 4, name.size() - 4};
        const auto parsed = std::from_chars(digits.data(), digits.data() + digits.size(), id);
        if (parsed.ec != std::errc{} || parsed.ptr != digits.data() + digits.size()) continue;
        std::ifstream input{it->path() / "cpulist"};
        std::string line;
        if (!std::getline(input, line)) continue;
        auto cpus = parse_cpu_list(line);
        cpus.erase(std::remove_if(cpus.begin(), cpus.end(), [&allowed](CpuId cpu) {
            return std::find(allowed.begin(), allowed.end(), cpu) == allowed.end();
        }), cpus.end());
        if (!cpus.empty()) result.push_back({id, std::move(cpus)});
    }
    std::sort(result.begin(), result.end(), [](const auto &a, const auto &b) {
        return a.id < b.id;
    });
#else
    (void)sysfs_root;
#endif
    return result;
}

#if defined(__linux__)
enum class NumaBindingStatus { not_requested, bound, best_effort_fallback };
enum class NumaBindPolicy { best_effort, require_bound };

// Fixed-size mmap-backed monotonic PMR arena. Optional MPOL_BIND is explicit:
// best_effort reports fallback in binding_status(); require_bound fails rather
// than pretending that the requested NUMA policy was applied.
class NumaArena final : public std::pmr::memory_resource {
public:
    explicit NumaArena(std::size_t capacity,
                       std::optional<std::uint32_t> node = std::nullopt,
                       NumaBindPolicy policy = NumaBindPolicy::best_effort)
        : capacity_(capacity) {
        if (capacity_ == 0)
            throw std::invalid_argument("NumaArena capacity must be non-zero");
        void *mapping = ::mmap(nullptr, capacity_, PROT_READ | PROT_WRITE,
                               MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (mapping == MAP_FAILED)
            throw std::system_error(errno, std::generic_category(), "mmap NumaArena");
        data_ = static_cast<std::byte *>(mapping);

        if (!node) return;
        constexpr std::size_t bits = sizeof(unsigned long) * 8U;
        const std::size_t word = static_cast<std::size_t>(*node) / bits;
        std::vector<unsigned long> mask(word + 1, 0UL);
        mask[word] |= 1UL << (static_cast<std::size_t>(*node) % bits);
#ifdef SYS_mbind
        const unsigned long maxnode = static_cast<unsigned long>(*node) + 1UL;
        const long rc = ::syscall(SYS_mbind, data_, capacity_, MPOL_BIND,
                                  mask.data(), maxnode, 0UL);
        if (rc == 0) {
            binding_status_ = NumaBindingStatus::bound;
            return;
        }
        binding_error_ = errno;
#else
        binding_error_ = ENOSYS;
#endif
        if (policy == NumaBindPolicy::require_bound) {
            const int error = binding_error_;
            ::munmap(data_, capacity_);
            data_ = nullptr;
            throw std::system_error(error, std::generic_category(), "mbind NumaArena");
        }
        binding_status_ = NumaBindingStatus::best_effort_fallback;
    }

    ~NumaArena() override {
        if (data_ != nullptr) ::munmap(data_, capacity_);
    }
    NumaArena(const NumaArena &) = delete;
    NumaArena &operator=(const NumaArena &) = delete;

    [[nodiscard]] std::size_t capacity() const noexcept { return capacity_; }
    [[nodiscard]] std::size_t used_bytes() const noexcept { return offset_; }
    [[nodiscard]] std::size_t remaining_bytes() const noexcept { return capacity_ - offset_; }
    [[nodiscard]] NumaBindingStatus binding_status() const noexcept { return binding_status_; }
    [[nodiscard]] int binding_error() const noexcept { return binding_error_; }

    void reset() noexcept { offset_ = 0; }

private:
    void *do_allocate(std::size_t bytes, std::size_t alignment) override {
        if (offset_ > capacity_ || data_ == nullptr) throw std::bad_alloc();
        const std::size_t requested = bytes == 0 ? 1 : bytes;
        void *candidate = data_ + offset_;
        std::size_t space = capacity_ - offset_;
        void *aligned = std::align(alignment, requested, candidate, space);
        if (aligned == nullptr) throw std::bad_alloc();
        const auto *base = data_;
        const auto *result = static_cast<const std::byte *>(aligned);
        const std::size_t start = static_cast<std::size_t>(result - base);
        if (start > capacity_ || requested > capacity_ - start) throw std::bad_alloc();
        offset_ = start + requested;
        return aligned;
    }
    void do_deallocate(void *, std::size_t, std::size_t) override {}
    [[nodiscard]] bool do_is_equal(const std::pmr::memory_resource &other) const noexcept override {
        return this == &other;
    }

    std::byte *data_{nullptr};
    std::size_t capacity_{0};
    std::size_t offset_{0};
    NumaBindingStatus binding_status_{NumaBindingStatus::not_requested};
    int binding_error_{0};
};
#endif // __linux__
} // namespace drogonx::runtime
