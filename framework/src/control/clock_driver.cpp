/**
 * @file clock_driver.cpp
 * @brief alchemy::ClockDriver implementation — see clock_driver.h.
 */

#include "alchemy/control/clock_driver.h"

namespace alchemy {

void ClockDriver::Activate()
{
    if (!Ready()) return;
    active_ = true;
    // An active MIDI driver may have a newly prepared input session.
    OnActivate();
}

void ClockDriver::Deactivate()
{
    if (!active_) return;
    OnDeactivate();
    active_ = false;
}

void ClockDriver::Poll(uint32_t now_us)
{
    if (active_) OnPoll(now_us);
}

ClockSyncState ClockDriver::Synchronization() const
{
    return active_ ? OnSynchronization() : ClockSyncState::Inactive;
}

void ClockDriver::OnPoll(uint32_t now_us)
{
    clock_.Tick(now_us);
}

} // namespace alchemy
