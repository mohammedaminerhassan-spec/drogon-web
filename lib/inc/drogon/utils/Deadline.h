#pragma once

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace drogon
{

// Deadline is an optional point in time after which an operation should be
// abandoned. A default-constructed or none() Deadline has no deadline:
// expired() is false, remaining() is zero, and operator bool is false.
//
// The primary time point is a steady_clock time point, so remaining() is
// immune to wall clock adjustments. For propagation to other processes the
// matching system_clock time point is captured at construction time and is
// what toHeaderValue() serializes (milliseconds since the Unix epoch).
//
// Header propagation format:
//   Header name:  kHeaderName ("x-drogon-deadline")
//   Header value: decimal integer, milliseconds since the Unix epoch,
//                 as produced by toHeaderValue().
//   Parsing:      fromHeaderValue() trims surrounding whitespace, accepts
//                 an optional leading minus sign, and returns std::nullopt
//                 for empty input, non-digit input, or integer overflow.
//                 A parsed value in the past yields an already-expired
//                 Deadline, not std::nullopt.
class Deadline
{
  public:
    static constexpr std::string_view kHeaderName{"x-drogon-deadline"};

    Deadline() noexcept = default;

    // Builds a deadline at the given steady clock time point. The matching
    // wall clock time point is derived from the current offset between the
    // two clocks.
    explicit Deadline(std::chrono::steady_clock::time_point timePoint)
        : Deadline(timePoint,
                   std::chrono::system_clock::now() +
                       (timePoint - std::chrono::steady_clock::now()))
    {
    }

    static Deadline none() noexcept
    {
        return Deadline{};
    }

    // Deadline expireMs-duration from now. Negative durations produce an
    // already-expired deadline, not a deadline-less one.
    static Deadline after(std::chrono::milliseconds duration)
    {
        const auto now = std::chrono::steady_clock::now();
        return Deadline(now + duration);
    }

    bool hasDeadline() const noexcept
    {
        return hasDeadline_;
    }

    // True when no deadline was set (default-constructed or none()).
    bool isNone() const noexcept
    {
        return !hasDeadline_;
    }

    // True when a deadline exists. An expired deadline still converts to
    // true; use expired() to test expiry.
    explicit operator bool() const noexcept
    {
        return hasDeadline_;
    }

    bool expired() const noexcept
    {
        return hasDeadline_ &&
               std::chrono::steady_clock::now() >= timePoint_;
    }

    // Time left until the deadline. Returns zero when there is no deadline
    // and when the deadline has already expired. Sub-millisecond remainders
    // are truncated toward zero.
    std::chrono::milliseconds remaining() const noexcept
    {
        if (!hasDeadline_)
            return std::chrono::milliseconds{0};
        const auto delta = timePoint_ - std::chrono::steady_clock::now();
        if (delta <= std::chrono::steady_clock::duration::zero())
            return std::chrono::milliseconds{0};
        return std::chrono::duration_cast<std::chrono::milliseconds>(delta);
    }

    // The steady clock time point, or the steady clock epoch when there is
    // no deadline.
    std::chrono::steady_clock::time_point timePoint() const noexcept
    {
        return timePoint_;
    }

    // The wall clock time point captured at construction, or the system
    // clock epoch when there is no deadline.
    std::chrono::system_clock::time_point systemTimePoint() const noexcept
    {
        return systemTimePoint_;
    }

    // The earlier of two deadlines. A deadline-less value acts as infinity,
    // so minWith(none()) is the other deadline.
    Deadline minWith(const Deadline &other) const
    {
        if (!hasDeadline_)
            return other;
        if (!other.hasDeadline_)
            return *this;
        return timePoint_ <= other.timePoint_ ? *this : other;
    }

    static Deadline earlierOf(const Deadline &lhs, const Deadline &rhs)
    {
        return lhs.minWith(rhs);
    }

    // Serializes the deadline as milliseconds since the Unix epoch.
    // Returns an empty string when there is no deadline; callers should
    // omit the header in that case.
    std::string toHeaderValue() const
    {
        if (!hasDeadline_)
            return std::string{};
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            systemTimePoint_.time_since_epoch())
                            .count();
        return std::to_string(static_cast<int64_t>(ms));
    }

    // Parses a value produced by toHeaderValue(). Garbage, empty input,
    // and overflowing values yield std::nullopt. Values in the past yield
    // an expired deadline. The steady clock time point is derived from the
    // current offset between the wall clock and the steady clock.
    static std::optional<Deadline> fromHeaderValue(std::string_view value)
    {
        while (!value.empty() &&
               (value.front() == ' ' || value.front() == '\t' ||
                value.front() == '\r' || value.front() == '\n'))
        {
            value.remove_prefix(1);
        }
        while (!value.empty() &&
               (value.back() == ' ' || value.back() == '\t' ||
                value.back() == '\r' || value.back() == '\n'))
        {
            value.remove_suffix(1);
        }
        if (value.empty())
            return std::nullopt;

        bool negative = false;
        if (value.front() == '-' || value.front() == '+')
        {
            negative = value.front() == '-';
            value.remove_prefix(1);
            if (value.empty())
                return std::nullopt;
        }

        uint64_t magnitude = 0;
        for (const char ch : value)
        {
            if (ch < '0' || ch > '9')
                return std::nullopt;
            const auto digit = static_cast<uint64_t>(ch - '0');
            if (magnitude >
                (UINT64_MAX - digit) / 10)
            {
                return std::nullopt;
            }
            magnitude = magnitude * 10 + digit;
        }

        int64_t signedMs = 0;
        if (negative)
        {
            if (magnitude >
                static_cast<uint64_t>(INT64_MAX) + 1)
            {
                return std::nullopt;
            }
            signedMs = magnitude ==
                               static_cast<uint64_t>(INT64_MAX) + 1
                           ? INT64_MIN
                           : -static_cast<int64_t>(magnitude);
        }
        else
        {
            if (magnitude > static_cast<uint64_t>(INT64_MAX))
                return std::nullopt;
            signedMs = static_cast<int64_t>(magnitude);
        }

        const auto systemTp =
            std::chrono::system_clock::time_point(
                std::chrono::duration_cast<
                    std::chrono::system_clock::duration>(
                std::chrono::milliseconds{signedMs}));
        const auto steadyTp =
            std::chrono::steady_clock::now() +
            (systemTp - std::chrono::system_clock::now());
        return Deadline(steadyTp, systemTp);
    }

  private:
    Deadline(std::chrono::steady_clock::time_point steadyTp,
             std::chrono::system_clock::time_point systemTp) noexcept
        : timePoint_(steadyTp), systemTimePoint_(systemTp), hasDeadline_(true)
    {
    }

    std::chrono::steady_clock::time_point timePoint_{};
    std::chrono::system_clock::time_point systemTimePoint_{};
    bool hasDeadline_{false};
};

}  // namespace drogon
