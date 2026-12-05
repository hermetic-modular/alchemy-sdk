/**
 * @file source_selection.cpp
 * @brief Example-owned clock priority and input-presence handling.
 */

#include "source_selection.h"

namespace clock_failover_example {

using namespace alchemy;

static_assert(kCvPpqn > 0u && kClockPpqnInternal % kCvPpqn == 0u,
              "CV PPQN must divide the timeline resolution");
static_assert(kPresenceTimeoutUs > 0u && kPresenceTimeoutUs <= kClockMaxLossTimeoutUs,
              "Presence timeout must fit the driver's wrap-safe interval");

SourceSelection::SourceSelection(MusicalClock& clock, midi::MidiClockDriver& midi,
                                 CvClockDriver& cv, ClockReceiver<kListenerCount>& receiver)
    : clock_(clock), midi_(midi), cv_(cv), receiver_(receiver) {}

void SourceSelection::Presence::Observe(uint32_t stamp_us)
{
    if (!seen || midi::TimeReached(stamp_us, last_pulse_us))
    {
        last_pulse_us = stamp_us;
        seen = true;
    }
}

bool SourceSelection::Presence::Update(uint32_t now_us)
{
    // A poll sample can precede a newly received stamp. Both use one epoch.
    const int32_t age = static_cast<int32_t>(now_us - last_pulse_us);
    if (seen && age >= 0 && static_cast<uint32_t>(age) >= kPresenceTimeoutUs)
        seen = false; // Retire expiry before counter wrap can make it look future.
    return seen;
}

bool SourceSelection::Init()
{
    if (ready_ || receiver_.Timeline() != &clock_ ||
        &midi_.Clock() != &clock_ || &cv_.Clock() != &clock_ ||
        !midi_.Ready() || !cv_.Ready())
        return false;
    if (!midi_.SetLossTimeoutUs(kPresenceTimeoutUs) ||
        !cv_.SetLossTimeoutUs(kPresenceTimeoutUs))
        return false;

    // This example follows pulse presence. Separate examples follow transport.
    midi_.SetTransportPolicy(midi::TransportPolicy::ClockOnly);
    midi_.SetLossPolicy(ClockLossPolicy::Stop);
    cv_.SetLossPolicy(ClockLossPolicy::Stop);
    cv_.SetAutoStart(true);
    cv_.SetExtPpqn(kCvPpqn);
    cv_presence_gate_.Init(kClockCvChannel + 1u);

    if (!receiver_.SelectSource(nullptr, kInternalSourceId))
        return false;
    clock_.SetBpm(kInternalBpm);
    clock_.Start();
    ready_ = true;
    return true;
}

bool SourceSelection::Select(ClockSource* source, uint32_t identity)
{
    if (receiver_.SelectedSource() == source)
        return true;
    if (!receiver_.SelectSource(source, identity))
        return false;
    if (!source)
    {
        // Leaving an external driver releases steering. Restore internal rate
        // explicitly and resume from the receiver's retained applied position.
        clock_.SetBpm(kInternalBpm);
        clock_.Start();
    }
    return true;
}

bool SourceSelection::OnMidi(const midi::Event& event, uint32_t now_us)
{
    if (!ready_)
        return false;
    if (!event.Valid() || event.source.port != midi_.ConfiguredSource().port)
        return true;
    if (event.source != midi_.ConfiguredSource())
    {
        // Configure without touching CV/internal time. Refresh only if selected.
        // ConfigureSource rejects a retired session before presence is changed.
        if (!midi_.ConfigureSource(event.source))
            return true;
        midi_presence_ = {};
        if (receiver_.SelectedSource() == &midi_ && !receiver_.RefreshSource())
            return false;
    }

    if (event.type == midi::EventType::SourceReset ||
        event.type == midi::EventType::SystemReset)
        midi_presence_ = {};
    else if (event.type == midi::EventType::TimingClock)
    {
        midi_presence_.Observe(event.time_us);
        if (midi_presence_.Update(now_us) && !Select(&midi_, kMidiSourceId))
            return false;
    }

    if (receiver_.SelectedSource() == &midi_)
        midi_.Process(event, now_us);
    return true; // Ignored notes, CCs, and transport are not port failures.
}

bool SourceSelection::Poll(const float* values, uint8_t count, uint32_t now_us)
{
    if (!ready_ || !values || count <= kClockCvChannel)
        return false;

    // This detector observes presence even while MIDI owns the timeline.
    // Polling an inactive CvClockDriver instead would steal rate ownership.
    cv_presence_gate_.Tick(values, count, now_us);
    if (cv_presence_gate_.JustRose(kClockCvChannel))
        cv_presence_.Observe(cv_presence_gate_.LastRiseUs(kClockCvChannel));

    // Expire both records even while the higher-priority source is selected.
    const bool have_midi = midi_presence_.Update(now_us);
    const bool have_cv = cv_presence_.Update(now_us);
    ClockSource* chosen = nullptr;
    uint32_t identity = kInternalSourceId;
    if (have_midi)
    {
        chosen = &midi_;
        identity = kMidiSourceId;
    }
    else if (have_cv)
    {
        chosen = &cv_;
        identity = kCvSourceId;
    }
    if (!Select(chosen, identity))
        return false;
    return chosen != &cv_ || cv_.Process(values, count, now_us);
}

} // namespace clock_failover_example
