/**
 * @file cv_clock.cpp
 * @brief alchemy::CvClockDriver implementation — see cv_clock.h.
 */

#include "alchemy/control/cv_clock.h"

namespace alchemy {

bool CvClockDriver::Ready() const
{
    return pulses_.LossTimeoutValid() && channel_ < kMaxCvEdgeChannels
        && gate_config_.lo_threshold >= 0.f && gate_config_.hi_threshold <= 1.f
        && gate_config_.lo_threshold < gate_config_.hi_threshold;
}

bool CvClockDriver::Process(const float* values, uint8_t count, uint32_t now_us)
{
    if (!Enabled() || !Ready() || !values || channel_ >= count) return false;
    gate_.Tick(values, count, now_us);
    if (gate_.JustRose(channel_)) pulses_.OnPulse(gate_.LastRiseUs(channel_));
    return true;
}

void CvClockDriver::OnActivate()
{
    if (pulses_.Enabled()) return;
    gate_.Init(channel_ + 1u, gate_config_);
    pulses_.Enable(pulses_.ExtPpqn());
}

void CvClockDriver::OnDeactivate()
{
    pulses_.Disable();
}

ClockSyncState CvClockDriver::OnSynchronization() const
{
    return pulses_.Locked() ? ClockSyncState::Tracking
         : pulses_.Lost() ? ClockSyncState::Lost : ClockSyncState::Acquiring;
}

void CvClockDriver::OnPoll(uint32_t now_us)
{
    pulses_.Update(now_us);
    clock_.Tick(now_us);
}

} // namespace alchemy
