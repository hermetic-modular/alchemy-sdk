/**
 * @file source_selection.h
 * @brief Example-owned MIDI/CV/internal clock selection policy.
 *
 * This is teaching code, not an SDK priority service. One foreground owner
 * observes input presence; only the selected driver services the timeline.
 */

#ifndef ALCHEMY_EXAMPLE_CLOCK_FAILOVER_SOURCE_SELECTION_H
#define ALCHEMY_EXAMPLE_CLOCK_FAILOVER_SOURCE_SELECTION_H

#include "alchemy/control/clock_receiver.h"
#include "alchemy/control/cv_clock.h"
#include "alchemy/midi/midi_clock_driver.h"

namespace clock_failover_example {

constexpr size_t kListenerCount = 1u;
constexpr uint8_t kClockCvChannel = 0u; // Physical J3 on V2.
constexpr uint32_t kCvPpqn = alchemy::kClockExtPpqnDefault;
constexpr uint32_t kPresenceTimeoutUs = 500000u;
constexpr float kInternalBpm = 120.0f;
constexpr uint32_t kInternalSourceId = 0u;
constexpr uint32_t kMidiSourceId = 1u;
constexpr uint32_t kCvSourceId = 2u;

class SourceSelection
{
  public:
    SourceSelection(alchemy::MusicalClock& clock,
                    alchemy::midi::MidiClockDriver& midi,
                    alchemy::CvClockDriver& cv,
                    alchemy::ClockReceiver<kListenerCount>& receiver);

    // Initialize the receiver and configure the MIDI source before calling once.
    bool Init();
    bool OnMidi(const alchemy::midi::Event& event, uint32_t now_us);
    // Observe CV, choose the source, then feed only the selected CV driver.
    // The caller polls the receiver afterwards; this method never advances it.
    bool Poll(const float* values, uint8_t count, uint32_t now_us);

  private:
    struct Presence
    {
        uint32_t last_pulse_us = 0u;
        bool seen = false;
        void Observe(uint32_t stamp_us);
        bool Update(uint32_t now_us);
    };

    bool Select(alchemy::ClockSource* source, uint32_t identity);

    alchemy::MusicalClock& clock_;
    alchemy::midi::MidiClockDriver& midi_;
    alchemy::CvClockDriver& cv_;
    alchemy::ClockReceiver<kListenerCount>& receiver_;
    alchemy::CvGate cv_presence_gate_;
    Presence midi_presence_, cv_presence_;
    bool ready_ = false;
};

} // namespace clock_failover_example
#endif // ALCHEMY_EXAMPLE_CLOCK_FAILOVER_SOURCE_SELECTION_H
