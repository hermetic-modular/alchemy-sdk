/**
 * @file clock_receiver.h
 * @brief Fixed-capacity subscriptions to one selected clock timeline.
 *
 * Templates retain their definitions here. Advancement and callbacks share
 * one owner; copied snapshots provide the cross-context boundary.
 */

#ifndef ALCHEMY_CONTROL_CLOCK_RECEIVER_H
#define ALCHEMY_CONTROL_CLOCK_RECEIVER_H

#include <array>
#include <cstddef>
#include <limits>
#include "alchemy/control/clock_events.h"
#include "alchemy/control/clock_source.h"
#include "alchemy/control/poll_service.h"

namespace alchemy
{

constexpr size_t kClockDefaultSubscribers = 8u;

namespace CLOCK_EVENT
{
constexpr uint32_t SOURCE_CHANGED = uint32_t{1} << 29;
constexpr uint32_t TEMPO_CHANGED = uint32_t{1} << 30;
constexpr uint32_t STATE_CHANGED = uint32_t{1} << 31;
} // namespace CLOCK_EVENT

enum class ClockAdvanceMode : uint8_t
{
    Automatic,
    Manual
};

struct ClockFilter
{
    uint32_t events = CLK_EV::START | CLK_EV::STOP | CLK_EV::RESET | CLK_EV::SEEK |
                      CLOCK_EVENT::SOURCE_CHANGED | CLOCK_EVENT::STATE_CHANGED;
    uint64_t period_ticks = 0;
    uint64_t offset_ticks = 0;
};

struct ClockStreamEvent
{
    ClockSnapshot clock;
    uint32_t events = 0;
    ClockStepBatch steps;
    uint32_t time_us = 0, frames = 0;
    bool timestamp_valid = false;
};

struct ClockSubscription
{
    size_t slot = std::numeric_limits<size_t>::max();
    uint32_t generation = 0;
    const void *owner = nullptr;
    explicit operator bool() const { return generation != 0; }
};

// One owning context. The clock outlives the receiver; sources outlive selection.
// Manual Tick/AdvanceSamples publish through the same hook as automatic Poll.
template <size_t Subscribers = kClockDefaultSubscribers> class ClockReceiver : public PollService
{
    static_assert(Subscribers > 0, "A receiver needs subscriber storage");

  public:
    using Callback = void (*)(void *, const ClockStreamEvent &);
    ClockReceiver() : PollService(PollPhase::Clock) {}
    ClockReceiver(const ClockReceiver &) = delete;
    ClockReceiver &operator=(const ClockReceiver &) = delete;
    ~ClockReceiver() override
    {
        if (source_)
            source_->Deactivate();
        if (clock_)
            clock_->RemoveObserver(this);
    }

    bool Init(MusicalClock &clock)
    {
        if (clock_ || !clock.Observe(Observe, this))
            return false;
        clock_ = &clock;
        last_ = Snapshot();
        return true;
    }

    bool SetMode(ClockAdvanceMode mode)
    {
        if (dispatching_ ||
            (mode != ClockAdvanceMode::Automatic && mode != ClockAdvanceMode::Manual))
            return false;
        mode_ = mode;
        return true;
    }
    ClockAdvanceMode Mode() const { return mode_; }
    ClockSource *SelectedSource() const { return source_; }
    MusicalClock *Timeline() const { return clock_; }

    // Null selects internal time. Validate before deactivating the old source.
    bool SelectSource(ClockSource *source = nullptr, uint32_t identity = 0)
    {
        return ChangeSource(source, identity, false);
    }
    // Commit a prepared session on the selected source as one source-change event.
    bool RefreshSource() { return ChangeSource(source_, source_id_, true); }

  private:
    bool ChangeSource(ClockSource *source, uint32_t identity, bool refresh)
    {
        if (!clock_ || dispatching_ || changing_source_ ||
            (source && (&source->Clock() != clock_ || !source->Ready())))
            return false;
        if (!refresh && source == source_ && identity == source_id_)
            return true;
        changing_source_ = true;
        source_events_ = 0;
        // A new owner retains applied position, not the old owner's queued seek.
        clock_->DiscardPendingTransport();
        if (source_)
            source_->Deactivate();
        source_ = source;
        source_id_ = identity;
        ++source_revision_;
        if (source_)
            source_->Activate();
        clock_->CommitTransport();
        changing_source_ = false;
        Publish(
            {clock_->MasterTick(), clock_->MasterTick(),
             CLOCK_EVENT::SOURCE_CHANGED | source_events_, 0, 0, false});
        return true;
    }

  public:
    void Service(const PollContext& context) override { Poll(context.timestamp.time_us); }
    void Poll(uint32_t now_us)
    {
        if (!clock_ || dispatching_ || changing_source_ || mode_ == ClockAdvanceMode::Manual)
            return;
        if (source_)
            source_->Poll(now_us);
        else
            clock_->Tick(now_us);
    }

    ClockSnapshot Snapshot() const
    {
        if (!clock_)
            return {};
        auto snapshot = CaptureClock(*clock_, source_ ? source_->State()
                    : (clock_->Running() ? ClockTransportState::Running
                                         : ClockTransportState::Stopped));
        snapshot.source_id = source_id_;
        snapshot.source_revision = source_revision_;
        snapshot.synchronization = source_ ? source_->Synchronization() : ClockSyncState::Tracking;
        return snapshot;
    }

    ClockSubscription Subscribe(ClockFilter filter, Callback callback, void *context = nullptr)
    {
        if (!clock_ || dispatching_ || !callback || !Valid(filter))
            return {};
        for (size_t i = 0; i < Subscribers; ++i)
        {
            auto &slot = slots_[i];
            if (slot.callback)
                continue;
            // Retire a slot instead of allowing a very old handle to alias it.
            if (slot.generation == std::numeric_limits<uint32_t>::max())
                continue;
            ++slot.generation;
            slot.filter = filter;
            slot.callback = callback;
            slot.context = context;
            slot.enabled = true;
            return {i, slot.generation, this};
        }
        return {};
    }

    bool Unsubscribe(ClockSubscription handle)
    {
        auto *slot = Find(handle);
        if (!slot || dispatching_)
            return false;
        slot->callback = nullptr;
        slot->context = nullptr;
        slot->enabled = false;
        return true;
    }
    bool Configure(ClockSubscription handle, ClockFilter filter)
    {
        auto *slot = Find(handle);
        if (!slot || dispatching_ || !Valid(filter))
            return false;
        slot->filter = filter;
        return true;
    }
    bool Enable(ClockSubscription handle, bool enabled)
    {
        auto *slot = Find(handle);
        if (!slot || dispatching_)
            return false;
        slot->enabled = enabled;
        return true;
    }

  private:
    struct Slot
    {
        ClockFilter filter;
        Callback callback = nullptr;
        void *context = nullptr;
        uint32_t generation = 0;
        bool enabled = false;
    };
    static bool Valid(ClockFilter filter)
    {
        return (filter.events || filter.period_ticks) &&
               (filter.period_ticks ? filter.offset_ticks < filter.period_ticks
                                    : filter.offset_ticks == 0);
    }
    Slot *Find(ClockSubscription handle)
    {
        if (handle.owner != this || handle.slot >= Subscribers || !handle.generation)
            return nullptr;
        auto &slot = slots_[handle.slot];
        return slot.callback && slot.generation == handle.generation ? &slot : nullptr;
    }
    static void Observe(void *context, const ClockUpdate &update)
    {
        auto &receiver = *static_cast<ClockReceiver *>(context);
        if (receiver.changing_source_)
            receiver.source_events_ |= update.events;
        else receiver.Publish(update);
    }
    void Publish(const ClockUpdate &update)
    {
        if (dispatching_)
            return; // Callbacks must not re-enter clock advancement.
        const auto state = Snapshot();
        uint32_t events = update.events;
        if (state.state != last_.state || state.synchronization != last_.synchronization)
            events |= CLOCK_EVENT::STATE_CHANGED;
        if (state.bpm != last_.bpm)
            events |= CLOCK_EVENT::TEMPO_CHANGED;
        last_ = state;
        dispatching_ = true;
        for (const auto &slot : slots_)
        {
            if (!slot.callback || !slot.enabled)
                continue;
            auto steps = update.cycle_ticks
                ? ClockStepsThroughCycle(update.from_tick, update.advanced_ticks, update.cycle_ticks,
                                          slot.filter.period_ticks, slot.filter.offset_ticks)
                : ClockStepsBetween(update.from_tick, update.to_tick,
                                     slot.filter.period_ticks, slot.filter.offset_ticks);
            if ((events & CLK_EV::RESET) && slot.filter.period_ticks &&
                slot.filter.offset_ticks == 0)
            {
                if (!steps.count)
                    steps.last = 0;
                steps.first = 0;
                ++steps.count;
            }
            const uint32_t matched = events & slot.filter.events;
            if (matched || steps.count)
                slot.callback(slot.context, {state, matched, steps, update.time_us, update.frames,
                                             update.timestamp_valid});
        }
        dispatching_ = false;
    }
    MusicalClock *clock_ = nullptr;
    ClockSource *source_ = nullptr;
    std::array<Slot, Subscribers> slots_{};
    ClockSnapshot last_;
    uint32_t source_id_ = 0, source_revision_ = 0;
    uint32_t source_events_ = 0;
    ClockAdvanceMode mode_ = ClockAdvanceMode::Automatic;
    bool dispatching_ = false, changing_source_ = false;
};

} // namespace alchemy
#endif
