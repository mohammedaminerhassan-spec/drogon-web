#pragma once

#include <drogon/utils/Deadline.h>
#include <chrono>
#include <optional>

namespace drogon
{
namespace internal
{

// Thread-local slot carrying the deadline for the query currently being
// dispatched on this thread. The public deadline-aware entry points
// (DbClient::execSqlSync/execSqlCoro overloads taking a Deadline,
// RedisClient deadline helpers) set this slot for the duration of the
// synchronous dispatch only. Client implementations read the slot at
// dispatch time and copy the deadline into the queued command, so the
// value never needs to outlive the dispatch call and no locking is
// involved. Nested dispatches on the same thread save and restore the
// previous value.
inline Deadline &queryDeadlineSlot()
{
    thread_local Deadline value = Deadline::none();
    return value;
}

inline Deadline currentQueryDeadline()
{
    return queryDeadlineSlot();
}

// RAII guard that publishes a deadline as the current query deadline
// for the calling thread until the guard is destroyed.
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

// Remaining time as a double-seconds duration, suitable for the
// TaskTimeoutFlag and trantor timers used by the client layers.
// Returns std::nullopt when the deadline is none.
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
