/**
 * @file clock_driver.h
 * @brief Source-neutral lifecycle for optional clock drivers.
 *
 * One owner activates and services the driver. The borrowed timeline must
 * outlive it; concrete backends implement the protected lifecycle hooks.
 */

#ifndef ALCHEMY_CONTROL_CLOCK_DRIVER_H
#define ALCHEMY_CONTROL_CLOCK_DRIVER_H

#include "alchemy/control/clock_source.h"

namespace alchemy {

// Source-neutral lifecycle. Backends implement hooks, never a second enabled flag.
// The timeline and driver have one owner; the timeline outlives the driver.
class ClockDriver : public ClockSource
{
  public:
    explicit ClockDriver(MusicalClock& clock) : clock_(clock) {}
    ClockDriver(const ClockDriver&) = delete;
    ClockDriver& operator=(const ClockDriver&) = delete;
    MusicalClock& Clock() const final { return clock_; }
    void Activate() final;
    void Deactivate() final;
    void Poll(uint32_t now_us) final;
    // Compatibility aliases; prefer Activate/Deactivate in new driver code.
    void Enable() { Activate(); }
    void Disable() { Deactivate(); }
    bool Enabled() const { return active_; }
    ClockSyncState Synchronization() const final;

  protected:
    virtual void OnActivate() = 0;
    virtual void OnDeactivate() = 0;
    virtual void OnPoll(uint32_t now_us);
    virtual ClockSyncState OnSynchronization() const { return ClockSyncState::Tracking; }
    MusicalClock& clock_;

  private:
    bool active_ = false;
};

} // namespace alchemy
#endif // ALCHEMY_CONTROL_CLOCK_DRIVER_H
