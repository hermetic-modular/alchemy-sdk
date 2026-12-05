/**
 * @file midi_clock_driver.h
 * @brief MIDI clock and transport driver for one musical timeline.
 *
 * Follow mode estimates tempo; Pulse mode leaves rate estimation to the
 * application. Input and Poll use one owner and one microsecond epoch.
 */

#ifndef ALCHEMY_MIDI_CLOCK_DRIVER_H
#define ALCHEMY_MIDI_CLOCK_DRIVER_H
#include "alchemy/midi/types.h"
#include "alchemy/control/clock_driver.h"
#include "alchemy/control/pulse_synchronizer.h"
#include "alchemy/control/clock_events.h"
#include "alchemy/control/musical_clock.h"

namespace alchemy::midi {
enum class TransportPolicy : uint8_t { Follow, ClockOnly };
enum class ClockMode : uint8_t { Follow, Pulse };
using TransportState = ClockTransportState;

struct ClockNotification {
    Event input;
    ClockSnapshot clock;
    uint32_t command_revision;
    bool state_changed;
    bool position_changed;
    ClockStepBatch steps;
};

// Follow mode owns Tick. Pulse mode advances position only on accepted MIDI clocks.
// Drain MIDI before Poll using the same microsecond epoch. Use from one owning thread.
class MidiClockDriver : public ClockDriver {
  public:
    /** MIDI Timing Clock resolution and sixteenth-note SPP units. */
    static constexpr uint32_t kPulsesPerQuarter = kClockExtPpqnDefault;
    static constexpr uint32_t kSongPositionUnitsPerQuarter = 4u;

    /** Follow uses a composed pulse synchronizer. Pulse leaves tempo to the caller. */
    explicit MidiClockDriver(MusicalClock& clock, ClockMode mode = ClockMode::Follow,
                             uint32_t loss_timeout_us = 0u)
        : ClockDriver(clock), mode_(mode), pulses_(clock, loss_timeout_us) {}
    using Callback = void (*)(void*, const ClockNotification&);
    /** Synchronous, after accepted input. No re-entry. Zero disables step boundaries. */
    void SetCallback(Callback callback, void* context, uint32_t step_ticks = 0u);
    TransportState State() const override;
    bool Ready() const override { return have_source_ && pulses_.LossTimeoutValid(); }
    void SetLossPolicy(ClockLossPolicy policy) { pulses_.SetLossPolicy(policy); }
    bool SetLossTimeoutUs(uint32_t timeout_us) { return pulses_.SetLossTimeoutUs(timeout_us); }
    uint32_t LossTimeoutUs() const { return pulses_.LossTimeoutUs(); }
    bool Locked() const { return Following() && pulses_.Locked(); }
    float Bpm() const { return pulses_.Bpm(); }
    uint32_t CommandRevision() const { return position_revision_; }
    /** Arm initial clock-only playback while retaining Follow's later Stop behavior. */
    void SetStartOnClock(bool enabled) { start_on_clock_ = enabled; }
    /** Optional SPP input. Off by default; does not cancel an already accepted seek. */
    void SetSongPositionEnabled(bool enabled) { song_position_enabled_ = enabled; }
    bool SongPositionEnabled() const { return song_position_enabled_; }
    /** Optional pulse-position cycle. Zero retains unbounded position.
     *  Changes apply on the next advancing pulse without seeking. */
    void SetPositionCycle(uint64_t ticks);
    /** Prepare a port/session without changing playback or rate. Activate commits it. */
    bool ConfigureSource(SourceId source);
    void SetTransportPolicy(TransportPolicy policy);
    bool Process(const Event& e);
    bool Process(Event e, uint32_t now_us);
    SourceId Source() const { return source_; }
    SourceId ConfiguredSource() const { return configured_source_; }
  private:
    void OnActivate() override;
    void OnDeactivate() override;
    void OnPoll(uint32_t now_us) override;
    ClockSyncState OnSynchronization() const override;
    bool ProcessEvent(const Event& e);
    enum class Armed : uint8_t { None, Start, Continue };
    enum class StreamState : uint8_t { Cold, Tracking, Lost, Reacquiring };
    uint32_t TickTime(uint32_t time_us);
    void TickTransport(uint32_t time_us);
    void ScheduleNextPulse(uint64_t position);
    void Advance(uint32_t time_us);
    bool CanSynchronize() const;
    void CaptureEvents();
    bool Following() const { return mode_ == ClockMode::Follow; }
    void CheckPulseLoss(uint32_t now_us);
    void UpdateSynchronization(uint32_t now_us);
    ClockMode mode_;
    PulseSynchronizer pulses_;
    SourceId source_{};
    SourceId configured_source_{};
    TransportPolicy policy_ = TransportPolicy::Follow;
    bool bound_ = false, have_source_ = false;
    bool received_clock_ = false;
    bool pulse_loss_announced_ = false;
    uint32_t last_clock_stamp_us_ = 0, pulse_loss_stamp_us_ = 0;
    bool reanchor_ = false;
    StreamState stream_ = StreamState::Cold;
    bool have_tick_time_ = false, have_pulse_anchor_ = false;
    uint32_t last_tick_time_ = 0, pending_events_ = 0, pulse_time_us_ = 0, loss_time_us_ = 0;
    uint64_t pulse_tick_ = 0;
    double pulse_frac_ = 0.0;
    Armed armed_ = Armed::None;
    Callback callback_ = nullptr;
    void* callback_context_ = nullptr;
    uint32_t callback_step_ticks_ = 0, position_revision_ = 0;
    uint64_t next_transport_tick_ = 0, position_cycle_ = 0;
    bool start_on_clock_ = false;
    bool song_position_enabled_ = false;
    bool cycle_wrap_pending_ = false;  ///< Next pulse wraps or folds the configured cycle.
};
}
#endif // ALCHEMY_MIDI_CLOCK_DRIVER_H
