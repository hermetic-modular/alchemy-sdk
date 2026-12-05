/**
 * @file midi_clock_driver.cpp
 * @brief alchemy::midi::MidiClockDriver implementation — see midi_clock_driver.h.
 */

#include "alchemy/midi/midi_clock_driver.h"
#include "alchemy/control/clock_events.h"

namespace alchemy::midi {

void MidiClockDriver::SetCallback(Callback callback, void* context, uint32_t step_ticks)
{
    callback_ = callback;
    callback_context_ = context;
    callback_step_ticks_ = step_ticks;
}

void MidiClockDriver::SetPositionCycle(uint64_t ticks)
{
    // A scheduled step differs from an initial or SPP anchor. Rebase that
    // step from applied position, not the old cycle's folded next position.
    const bool step_pending = cycle_wrap_pending_ || next_transport_tick_ != clock_.MasterTick();
    position_cycle_ = ticks;
    cycle_wrap_pending_ = false;
    if (!Following() && step_pending) ScheduleNextPulse(clock_.MasterTick());
}

void MidiClockDriver::ScheduleNextPulse(uint64_t position)
{
    const uint64_t step = clock_.Ppqn() / kPulsesPerQuarter;
    cycle_wrap_pending_ = false;
    if (position_cycle_) {
        // Divide before adding: even a full-width cycle cannot overflow.
        const auto before = position % position_cycle_;
        const auto to_wrap = position_cycle_ - before;
        const auto remainder = step % position_cycle_;
        cycle_wrap_pending_ = position >= position_cycle_ || step >= to_wrap;
        next_transport_tick_ = remainder >= to_wrap ? remainder - to_wrap : before + remainder;
    } else next_transport_tick_ = position + step;
}

TransportState MidiClockDriver::State() const
{
    return clock_.Running() ? TransportState::Running
        : armed_ != Armed::None ? TransportState::WaitingForClock : TransportState::Stopped;
}

bool MidiClockDriver::Process(const Event& event)
{
    MusicalClock::Batch batch(clock_);
    const uint64_t previous_tick = clock_.MasterTick();
    const auto previous_state = State();
    const auto previous_revision = position_revision_;
    const bool cycle_wrap = cycle_wrap_pending_;
    if (!ProcessEvent(event)) return false;
    if (callback_) {
        auto steps = ClockStepsBetween(previous_tick, clock_.MasterTick(), callback_step_ticks_);
        const bool anchored = previous_state != TransportState::Running || previous_revision != position_revision_
            || clock_.MasterTick() < previous_tick;
        if (event.type != EventType::TimingClock || !clock_.Running() || !callback_step_ticks_)
            steps = {};
        else if (cycle_wrap && previous_revision == position_revision_)
            steps = ClockStepsThroughCycle(previous_tick, clock_.Ppqn() / kPulsesPerQuarter,
                                           position_cycle_, callback_step_ticks_);
        else if (anchored)
            steps = clock_.MasterTick() % callback_step_ticks_ == 0
                ? ClockStepBatch{1, clock_.MasterTick(), clock_.MasterTick()} : ClockStepBatch{};
        auto snapshot = CaptureClock(clock_, State());
        snapshot.synchronization = Synchronization();
        callback_(callback_context_, {event, snapshot, position_revision_,
            previous_state != State(), previous_revision != position_revision_, steps});
    }
    return true;
}

void MidiClockDriver::OnActivate()
{
    if (!have_source_ || (bound_ && source_ == configured_source_)) return;
    const uint64_t position = clock_.MasterTick();
    // Direct bindings have no receiver to retire the preceding session's seek.
    clock_.DiscardPendingTransport();
    source_ = configured_source_;
    bound_ = true;
    pending_events_ = 0;
    reanchor_ = false;
    armed_ = start_on_clock_ ? Armed::Continue : Armed::None;
    next_transport_tick_ = 0;
    have_pulse_anchor_ = false; stream_ = StreamState::Cold;
    received_clock_ = false; pulse_loss_announced_ = false;
    cycle_wrap_pending_ = false;
    if (Following()) {
        pulses_.SetAutoStart(false);
        pulses_.Enable(kPulsesPerQuarter);
    } else {
        clock_.Stop();
        clock_.CommitTransport();
        next_transport_tick_ = position;
    }
}

bool MidiClockDriver::ConfigureSource(SourceId source)
{
    if ((mode_ != ClockMode::Follow && mode_ != ClockMode::Pulse) || !pulses_.LossTimeoutValid()) return false;
    if (!source.session || source.port == kAnyPort || !clock_.Ppqn() || clock_.Ppqn() % kPulsesPerQuarter) return false;
    if (have_source_ && source.port == configured_source_.port
        && source.session != configured_source_.session
        && !SessionAfter(source.session, configured_source_.session)) return false;
    configured_source_ = source; have_source_ = true;
    return true;
}

void MidiClockDriver::OnDeactivate()
{
    cycle_wrap_pending_ = false;
    received_clock_ = false; pulse_loss_announced_ = false;
    bound_ = false; reanchor_ = false; armed_ = Armed::None;
    pending_events_ = 0;
    have_pulse_anchor_ = false;
    if (Following()) pulses_.Disable();
}

void MidiClockDriver::SetTransportPolicy(TransportPolicy policy)
{
    if (policy != TransportPolicy::Follow && policy != TransportPolicy::ClockOnly) return;
    policy_ = policy;
    if (policy != TransportPolicy::Follow) armed_ = Armed::None;
}

bool MidiClockDriver::ProcessEvent(const Event& e)
{
    if (!e.Valid() || !Enabled() || e.source != source_) return false;
    if (e.type == EventType::TimingClock) {
        const bool fresh = !received_clock_ || TimeReached(e.time_us, last_clock_stamp_us_);
        if (fresh) UpdateSynchronization(e.time_us);
        if (!Following() && fresh) {
            if (pulse_loss_announced_ && TimeReached(e.time_us, pulse_loss_stamp_us_)) {
                pulse_loss_announced_ = false;
                clock_.OrPendingEvent(CLK_EV::EXT_LOCK);
            }
        }
        if (fresh) last_clock_stamp_us_ = e.time_us;
        received_clock_ = true;
        if (stream_ == StreamState::Lost && TimeReached(e.time_us, loss_time_us_)) {
            // Confirmed loss retires the old pulse count; late input alone does not.
            Advance(e.time_us);
            have_pulse_anchor_ = false;
            stream_ = StreamState::Reacquiring;
        }
        TickTransport(e.time_us);
        if (armed_ != Armed::None || (policy_ == TransportPolicy::ClockOnly && !clock_.Running())) {
            if (armed_ == Armed::Start) {
                clock_.Reset(); next_transport_tick_ = 0; cycle_wrap_pending_ = false;
                ++position_revision_;
            }
            clock_.Start(); reanchor_ = true; armed_ = Armed::None; have_pulse_anchor_ = false;
            TickTransport(e.time_us);
        }
        if (!Following()) {
            if (clock_.Running()) {
                if (cycle_wrap_pending_)
                    clock_.AdvanceCycle(clock_.Ppqn() / kPulsesPerQuarter, position_cycle_, TickTime(e.time_us));
                else if (!clock_.Synchronize(next_transport_tick_, TickTime(e.time_us))) {
                    clock_.Seek(next_transport_tick_);
                    TickTransport(e.time_us);
                }
                CaptureEvents();
                ScheduleNextPulse(clock_.MasterTick());
            }
            return true;
        }
        if (clock_.Running()) {
            if (!have_pulse_anchor_) {
                pulse_tick_ = clock_.MasterTick(); pulse_frac_ = clock_.FracTick();
                have_pulse_anchor_ = true;
            } else pulse_tick_ += clock_.Ppqn() / kPulsesPerQuarter;
            pulse_time_us_ = e.time_us;
            if (CanSynchronize()) clock_.Synchronize(pulse_tick_, last_tick_time_, pulse_frac_);
            pending_events_ |= clock_.Events();
        } else have_pulse_anchor_ = false;
        pulses_.OnPulse(e.time_us);
        pulses_.Update(e.time_us);
        if (pulses_.Locked()) {
            stream_ = StreamState::Tracking;
            if (clock_.Running() && have_pulse_anchor_)
                clock_.Synchronize(pulse_tick_, last_tick_time_, pulse_frac_);
            pending_events_ |= clock_.Events();
            pulses_.OnSeek();
        } else if (stream_ == StreamState::Cold && clock_.Running() && pulses_.Bpm() > 0.f) {
            // The second cold pulse supplies a period before lock.
            const float bpm = pulses_.Bpm() < kClockBpmMax ? pulses_.Bpm() : kClockBpmMax;
            clock_.SetTicksPerUs(double(bpm) * clock_.Ppqn() / MusicalClock::kMicrosecondsPerMinute);
        }
        return true;
    }
    if (e.type == EventType::SourceReset || e.type == EventType::SystemReset) {
        // Untimed resets use the last sample, or wait for the first Poll.
        if (e.timestamp_valid) Advance(e.time_us);
        if (e.type == EventType::SystemReset) { clock_.Reset(); next_transport_tick_ = 0; ++position_revision_; }
        clock_.Stop(); armed_ = Armed::None; have_pulse_anchor_ = false;
        if (e.timestamp_valid || have_tick_time_)
            TickTransport(e.timestamp_valid ? e.time_us : last_tick_time_);
        if (Following()) pulses_.Enable(kPulsesPerQuarter);
        reanchor_ = false; stream_ = StreamState::Cold;
        received_clock_ = false; pulse_loss_announced_ = false;
        cycle_wrap_pending_ = false;
        return true;
    }
    if (policy_ != TransportPolicy::Follow) return false;
    switch (e.type) {
        case EventType::Start:
            // Expire the preceding gap before arming this newer command.
            UpdateSynchronization(e.time_us);
            Advance(e.time_us);
            armed_ = Armed::Start; have_pulse_anchor_ = false;
            if (clock_.Running()) { clock_.Stop(); TickTransport(e.time_us); }
            return true;
        case EventType::Continue:
            UpdateSynchronization(e.time_us);
            Advance(e.time_us);
            if (!clock_.Running()) { armed_ = Armed::Continue; have_pulse_anchor_ = false; }
            return true;
        case EventType::Stop:
            UpdateSynchronization(e.time_us);
            Advance(e.time_us);
            armed_ = Armed::None; have_pulse_anchor_ = false;
            clock_.Stop(); TickTransport(e.time_us); return true;
        case EventType::SongPosition:
            if (!song_position_enabled_) return false;
            UpdateSynchronization(e.time_us);
            Advance(e.time_us);
            clock_.Seek(uint64_t(e.value) * (clock_.Ppqn() / kSongPositionUnitsPerQuarter));
            ++position_revision_;
            if (!Following()) {
                cycle_wrap_pending_ = false;
                next_transport_tick_ = uint64_t(e.value) * (clock_.Ppqn() / kSongPositionUnitsPerQuarter);
                if (clock_.Running()) { clock_.Stop(); armed_ = Armed::Continue; }
                TickTransport(e.time_us);
            }
            reanchor_ = true; have_pulse_anchor_ = false;
            return true;
        default: return false;
    }
}

ClockSyncState MidiClockDriver::OnSynchronization() const
{
    if (!Following()) return pulse_loss_announced_ ? ClockSyncState::Lost
        : received_clock_ ? ClockSyncState::Tracking : ClockSyncState::Acquiring;
    return pulses_.Locked() ? ClockSyncState::Tracking
         : stream_ == StreamState::Lost || pulses_.Lost() ? ClockSyncState::Lost
         : ClockSyncState::Acquiring;
}

bool MidiClockDriver::Process(Event e, uint32_t now_us)
{
    if (e.type == EventType::SourceReset && !e.timestamp_valid) {
        e.time_us = now_us;
        e.timestamp_valid = true;
    }
    return Process(e);
}

void MidiClockDriver::OnPoll(uint32_t now_us)
{
    MusicalClock::Batch batch(clock_);
    UpdateSynchronization(now_us);
    Advance(now_us);
    clock_.AccumulateEvents(pending_events_);
    pending_events_ = 0;
}

void MidiClockDriver::UpdateSynchronization(uint32_t now_us)
{
    if (!Following()) {
        CheckPulseLoss(now_us);
        return;
    }

    // Keep the old adaptive estimate from expiring a slower recovery stream.
    // An explicit deadline remains valid during acquisition and recovery.
    if (stream_ == StreamState::Cold || stream_ == StreamState::Tracking || pulses_.LossTimeoutUs())
        pulses_.Update(now_us);
}

void MidiClockDriver::CheckPulseLoss(uint32_t now_us)
{
    const auto timeout = pulses_.LossTimeoutUs();
    if (!timeout || !received_clock_ || pulse_loss_announced_) return;
    const int32_t elapsed = static_cast<int32_t>(now_us - last_clock_stamp_us_);
    if (elapsed < 0 || static_cast<uint32_t>(elapsed) < timeout) return;
    pulse_loss_announced_ = true;
    pulse_loss_stamp_us_ = now_us;
    clock_.OrPendingEvent(CLK_EV::EXT_LOST);
    if (pulses_.LossPolicy() == ClockLossPolicy::Stop) {
        clock_.Stop();
        armed_ = Armed::None;
    }
    // Pulse mode never interpolates; Freewheel/Freeze retain received position.
}

uint32_t MidiClockDriver::TickTime(uint32_t time_us)
{
    if (!have_tick_time_ || TimeReached(time_us, last_tick_time_)) {
        last_tick_time_ = time_us; have_tick_time_ = true;
    }
    return last_tick_time_;
}

void MidiClockDriver::TickTransport(uint32_t time_us)
{
    clock_.ApplyTransport(TickTime(time_us));
    CaptureEvents();
}

void MidiClockDriver::Advance(uint32_t time_us)
{
    if (!Following()) { TickTransport(time_us); return; }
    const uint32_t safe_time = TickTime(time_us);
    const bool anchored = Enabled() && have_pulse_anchor_ && clock_.Running() && CanSynchronize();
    if (anchored) clock_.ApplyTransport(safe_time);
    else clock_.Tick(safe_time);
    // Project from the source anchor; hold an ahead phase until it catches up.
    if (Enabled() && have_pulse_anchor_ && clock_.Running() && CanSynchronize()
        && TimeReached(safe_time, pulse_time_us_)) {
        const double travel = pulse_frac_ + clock_.TicksPerUs() * double(safe_time - pulse_time_us_);
        if (travel >= 0.0 && travel < MusicalClock::kTickCounterRange) {
            const uint64_t whole = uint64_t(travel);
            clock_.Synchronize(pulse_tick_ + whole, safe_time, travel - double(whole));
        }
    }
    CaptureEvents();
}

bool MidiClockDriver::CanSynchronize() const
{
    // Freeze continues holding position during warm lock acquisition.
    return stream_ == StreamState::Cold || pulses_.Locked() || clock_.TicksPerUs() > 0.0;
}

void MidiClockDriver::CaptureEvents()
{
    pending_events_ |= clock_.Events();
    // Old coalesced flags must not discard fresh recovery intervals. A new
    // synchronizer loss does end an incomplete recovery attempt.
    if ((clock_.Events() & CLK_EV::EXT_LOST) && stream_ != StreamState::Lost
        && (stream_ != StreamState::Reacquiring || pulses_.Lost())) {
        stream_ = StreamState::Lost;
        loss_time_us_ = last_tick_time_;
    }
    if (reanchor_) { if (Following()) pulses_.OnSeek(); reanchor_ = false; }
}

} // namespace alchemy::midi
