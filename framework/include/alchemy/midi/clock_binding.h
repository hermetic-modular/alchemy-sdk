/**
 * @file clock_binding.h
 * @brief Optional MIDI port/session binding for a selected clock driver.
 *
 * The port and subscriber capacity are template parameters, so definitions
 * stay in this header. All input processing runs on the caller's context.
 */

#pragma once

#include "alchemy/control/clock_receiver.h"
#include "alchemy/midi/midi_clock_driver.h"

namespace alchemy::midi {

// Optional port/session plumbing, on the caller's owning thread. Borrows an
// existing SDK port and driver; neither is initialized or selected implicitly.
// A receiver is optional. It still owns source choice and timeline advancement.
template <class Port, size_t Subscribers = kClockDefaultSubscribers> class ClockBinding : public PollService
{
  public:
    ClockBinding(Port& port, MidiClockDriver& driver, ClockReceiver<Subscribers>* receiver = nullptr)
        : port_(port), driver_(driver), receiver_(receiver) {}

    bool Prepare()
    {
        return (!receiver_ || receiver_->Timeline() == &driver_.Clock()) &&
               driver_.ConfigureSource(port_.Source());
    }
    bool Healthy() const { return healthy_; }
    void Service(const PollContext& context) override { Poll(context.timestamp); }
    void Poll(TickTimebase::Sample now)
    {
        if (!now.Valid()) { healthy_ = false; return; }
        healthy_ = true;
        port_.Poll(now, [this, now](const Event& event)
        {
            if (event.source.port != port_.Source().port) return true;
            if (event.source != driver_.Source())
            {
                // Retired sessions must not roll configuration back or poison a port.
                if (!driver_.ConfigureSource(event.source)) return true;
                if (receiver_)
                {
                    if (receiver_->SelectedSource() == &driver_ && !receiver_->RefreshSource())
                    { healthy_ = false; return false; }
                }
                else if (driver_.Enabled()) driver_.Activate();
            }
            if ((!receiver_ || receiver_->SelectedSource() == &driver_) && driver_.Enabled())
                driver_.Process(event, now.time_us);
            return true; // Other MIDI messages are not transport failures.
        });
    }
  private:
    Port& port_;
    MidiClockDriver& driver_;
    ClockReceiver<Subscribers>* receiver_;
    bool healthy_ = true;
};

} // namespace alchemy::midi
