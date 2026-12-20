#pragma once

#include <drogon/utils/Deadline.h>
#include <chrono>
#include <optional>

namespace drogon
{
namespace internal
{
inline Deadline &queryDeadlineSlot()
{
    thread_local Deadline value = Deadline::none();
    return value;
}

inline Deadline currentQueryDeadline()
{
    return queryDeadlineSlot();
}
class ScopedQueryDeadline
{
  public:
    explicit ScopedQueryDeadline(Deadline deadline)
        : previous_(queryDeadlineSlot())
    {
        queryDeadlineSlot() = deadline;
    }
    ~ScopedQueryDeadline()
    {
        queryDeadlineSlot() = previous_;
    }
    ScopedQueryDeadline(const ScopedQueryDeadline &) = delete;
    ScopedQueryDeadline &operator=(const ScopedQueryDeadline &) = delete;

  private:
    Deadline previous_;
};

inline bool deadlineExpired(const Deadline &deadline)
{
    return !deadline.isNone() && deadline.expired();
}
inline std::optional<std::chrono::duration<double>> deadlineRemaining(
    const Deadline &deadline)
{
    if (deadline.isNone())
    {
        return std::nullopt;
    }
    return std::chrono::duration_cast<std::chrono::duration<double>>(
        deadline.remaining());
}

}
}
