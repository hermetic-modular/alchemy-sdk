/**
 * @file clock_source.cpp
 * @brief Clock snapshot capture and default source state.
 */

#include "alchemy/control/clock_source.h"

namespace alchemy {

ClockSnapshot CaptureClock(const MusicalClock& clock, ClockTransportState state)
{
    return {clock.MasterTick(), clock.FracTick(), clock.Bpm(), clock.BeatPhase(),
            clock.BarPhase(), state, clock.PositionRevision(), 0, 0, clock.SamplePosition()};
}

ClockTransportState ClockSource::State() const
{
    return Clock().Running() ? ClockTransportState::Running : ClockTransportState::Stopped;
}

} // namespace alchemy
