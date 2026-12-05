/**
 * @file cv_clock.h
 * @brief Gate-clock input using CvGate and PulseSynchronizer.
 *
 * Feed normalized CV and poll on one owner, using the same microsecond
 * epoch. The driver owns no hardware, control loop, or subscriber storage.
 */

#ifndef ALCHEMY_CONTROL_CV_CLOCK_H
#define ALCHEMY_CONTROL_CV_CLOCK_H

#include "alchemy/control/clock_driver.h"
#include "alchemy/control/pulse_synchronizer.h"
#include "alchemy/control/cv_edge.h"

namespace alchemy {

// Gate intake plus the shared pulse driver. No hardware or control-loop dependency.
class CvClockDriver : public ClockDriver
{
  public:
    explicit CvClockDriver(MusicalClock& clock, uint8_t channel = 0u,
                           CvGate::Config config = CvGate::kDefaultConfig,
                           uint32_t loss_timeout_us = 0u)
        : ClockDriver(clock), pulses_(clock, loss_timeout_us), channel_(channel), gate_config_(config) {}

    bool Ready() const override;
    void SetExtPpqn(uint32_t ppqn) { pulses_.SetExtPpqn(ppqn); }
    uint32_t ExtPpqn() const { return pulses_.ExtPpqn(); }
    void SetAutoStart(bool enabled) { pulses_.SetAutoStart(enabled); }
    void SetLossPolicy(ClockLossPolicy policy) { pulses_.SetLossPolicy(policy); }
    bool SetLossTimeoutUs(uint32_t timeout_us) { return pulses_.SetLossTimeoutUs(timeout_us); }
    uint32_t LossTimeoutUs() const { return pulses_.LossTimeoutUs(); }
    bool Locked() const { return pulses_.Locked(); }
    float Bpm() const { return pulses_.Bpm(); }
    PulseSynchronizer& Pulses() { return pulses_; }

    // Feed normalized CV before Poll, using that Poll's microsecond epoch.
    bool Process(const float* values, uint8_t count, uint32_t now_us);

  private:
    void OnActivate() override;
    void OnDeactivate() override;
    ClockSyncState OnSynchronization() const override;
    void OnPoll(uint32_t now_us) override;
    PulseSynchronizer pulses_;
    CvGate gate_;
    uint8_t channel_;
    CvGate::Config gate_config_;
};

} // namespace alchemy
#endif // ALCHEMY_CONTROL_CV_CLOCK_H
