/**
 * @file poll_service.h
 * @brief Optional input and clock services on the foreground poll.
 *
 * Services are borrowed. The fixed-capacity registry is a template and
 * retains its definitions here; it creates no scheduler or background task.
 */

#pragma once

#include <array>
#include <cstddef>
#include "alchemy/control/tick_timebase.h"

namespace alchemy {

constexpr size_t kDefaultPollServiceCapacity = 8u;

struct PollContext
{
    TickTimebase::Sample timestamp;
    uint32_t time_ms = 0; // Actual host milliseconds; not the microsecond epoch / 1000.
};

enum class PollPhase : uint8_t { Input, Clock };

// Optional foreground binding. No scheduler or thread is created by a service.
class PollService
{
  public:
    explicit PollService(PollPhase phase = PollPhase::Input) : phase_(phase) {}
    virtual ~PollService() = default;
    PollPhase Phase() const { return phase_; }
    virtual void Service(const PollContext& context) = 0;
  private:
    PollPhase phase_;
};

// Borrowed services outlive registration. Mutations and recursive polling fail.
template <size_t Capacity = kDefaultPollServiceCapacity> class PollServices
{
  public:
    bool Attach(PollService& service)
    {
        if (polling_ || Contains(service)) return false;
        for (auto& slot : slots_) if (!slot) { slot = &service; return true; }
        return false;
    }
    bool Detach(PollService& service)
    {
        if (polling_) return false;
        for (auto& slot : slots_) if (slot == &service) { slot = nullptr; return true; }
        return false;
    }
    bool Contains(const PollService& service) const
    {
        for (const auto* slot : slots_) if (slot == &service) return true;
        return false;
    }
    bool Poll(const PollContext& context, PollPhase phase)
    {
        if (polling_ || !context.timestamp.Valid()) return false;
        polling_ = true;
        for (auto* slot : slots_) if (slot && slot->Phase() == phase) slot->Service(context);
        polling_ = false;
        return true;
    }
  private:
    std::array<PollService*, Capacity> slots_{};
    bool polling_ = false;
};

} // namespace alchemy
