/**
 * @file clock_source.h
 * @brief Clock source interface and copied timeline state.
 *
 * A snapshot is a value record for application-owned handoff. Query the
 * mutable source only from the context that owns its timeline.
 */

#ifndef ALCHEMY_CONTROL_CLOCK_SOURCE_H
#define ALCHEMY_CONTROL_CLOCK_SOURCE_H

#include "alchemy/control/musical_clock.h"

namespace alchemy
{

enum class ClockTransportState : uint8_t
{
    Running,
    Stopped,
    WaitingForClock
};

enum class ClockSyncState : uint8_t { Inactive, Acquiring, Tracking, Lost };

struct ClockSnapshot
{
    uint64_t position_ticks = 0;
    double fractional_tick = 0;
    float bpm = 0, beat_phase = 0, bar_phase = 0;
    ClockTransportState state = ClockTransportState::Stopped;
    uint32_t position_revision = 0, source_id = 0, source_revision = 0;
    uint64_t sample_position = 0;
    ClockSyncState synchronization = ClockSyncState::Inactive;
};

ClockSnapshot CaptureClock(const MusicalClock& clock, ClockTransportState state);

// A selected source owns servicing of the same timeline as the receiver.
class ClockSource
{
  public:
    virtual ~ClockSource() = default;
    virtual MusicalClock &Clock() const = 0;
    virtual bool Ready() const { return true; }
    virtual void Activate() = 0;
    virtual void Deactivate() = 0;
    virtual void Poll(uint32_t now_us) = 0;
    virtual ClockSyncState Synchronization() const { return ClockSyncState::Tracking; }
    virtual ClockTransportState State() const;
};

} // namespace alchemy
#endif
