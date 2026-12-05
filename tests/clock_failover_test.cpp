/**
 * @file clock_failover_test.cpp
 * @brief Native tests of the failover example's actual selection policy.
 */

#include "../examples/clock_failover/source_selection.h"
#include <cassert>
#include <cmath>
#include <limits>
#include <initializer_list>

using namespace alchemy;
using namespace clock_failover_example;

namespace {

constexpr uint8_t kCvCount = 1u;
constexpr float kCvLow = 0.5f, kCvHigh = 0.75f;
constexpr uint32_t kPulsePeriodUs = 20000u;
constexpr uint32_t kPulseHighUs = 1000u;
constexpr midi::SourceId kMidiInput{0u, 1u};

struct Fixture
{
    MusicalClock clock;
    midi::MidiClockDriver midi{clock};
    CvClockDriver cv{clock, kClockCvChannel};
    ClockReceiver<kListenerCount> receiver;
    SourceSelection selection{clock, midi, cv, receiver};
    unsigned source_changes = 0u, discontinuities = 0u;

    explicit Fixture(uint32_t first_poll = 0u)
    {
        assert(receiver.Init(clock) && midi.ConfigureSource(kMidiInput));
        assert(selection.Init());
        assert(receiver.Subscribe(
            {CLOCK_EVENT::SOURCE_CHANGED | CLK_EV::RESET | CLK_EV::SEEK, 0u, 0u},
            [](void* context, const ClockStreamEvent& event) {
                auto& self = *static_cast<Fixture*>(context);
                self.source_changes += bool(event.events & CLOCK_EVENT::SOURCE_CHANGED);
                self.discontinuities += bool(event.events & (CLK_EV::RESET | CLK_EV::SEEK));
            }, this));
        receiver.Poll(first_poll);
    }

    uint32_t Source() const { return receiver.Snapshot().source_id; }

    void Poll(float voltage, uint32_t now)
    {
        assert(selection.Poll(&voltage, kCvCount, now));
        receiver.Poll(now);
    }

    void Send(midi::EventType type, uint32_t now, midi::SourceId source = kMidiInput)
    {
        assert(selection.OnMidi(midi::Event::System(type, source, now), now));
        Poll(kCvLow, now);
    }

    void Pulse(uint32_t now)
    {
        Poll(kCvHigh, now);
        Poll(kCvLow, now + kPulseHighUs);
    }
};

void InternalAndCv()
{
    Fixture test;
    assert(test.Source() == kInternalSourceId && test.clock.Running());
    assert(std::abs(test.clock.Bpm() - kInternalBpm) < 0.01f);
    assert(!test.midi.Enabled() && !test.cv.Enabled());
    test.Poll(kCvLow, kPulsePeriodUs);
    assert(test.clock.MasterTick() > 0u);

    uint32_t last_pulse = 0u;
    for (uint32_t pulse = 0u; pulse < kClockLockPulses; ++pulse)
    {
        last_pulse = (pulse + 2u) * kPulsePeriodUs;
        test.Pulse(last_pulse);
        assert(test.Source() == kCvSourceId);
        assert(test.cv.Enabled() && !test.midi.Enabled());
    }
    assert(test.cv.Locked() && test.clock.Running());
    assert(std::abs(test.cv.Bpm() - 125.f) < 0.01f);
    assert(test.source_changes == 1u);

    test.Poll(kCvLow, last_pulse + kPresenceTimeoutUs - 1u);
    assert(test.Source() == kCvSourceId);
    const auto position = test.clock.MasterTick();
    const auto revision = test.clock.PositionRevision();
    test.Poll(kCvLow, last_pulse + kPresenceTimeoutUs);
    assert(test.Source() == kInternalSourceId && test.clock.Running());
    assert(std::abs(test.clock.Bpm() - kInternalBpm) < 0.01f);
    assert(test.clock.MasterTick() == position && test.clock.PositionRevision() == revision);
    assert(!test.cv.Enabled() && !test.midi.Enabled());
    assert(test.source_changes == 2u && test.discontinuities == 0u);
}

void MidiCvRecovery()
{
    Fixture test;
    uint32_t last_midi = kPulseHighUs;
    for (uint32_t pulse = 0u; pulse < kClockLockPulses; ++pulse)
    {
        last_midi = kPulseHighUs + pulse * kPulsePeriodUs;
        test.Send(midi::EventType::TimingClock, last_midi);
    }
    assert(test.Source() == kMidiSourceId && test.midi.Locked());
    const auto revision = test.receiver.Snapshot().source_revision;

    // CV remains observable without activating it or changing MIDI position.
    const auto position = test.clock.MasterTick();
    assert(test.selection.Poll(&kCvHigh, kCvCount, last_midi + 1u));
    assert(!test.cv.Enabled() && test.midi.Enabled());
    assert(test.clock.MasterTick() == position);
    test.receiver.Poll(last_midi + 1u);
    test.Poll(kCvLow, last_midi + kPulseHighUs);

    const uint32_t deadline = last_midi + kPresenceTimeoutUs;
    for (uint32_t now = 3u * kPulsePeriodUs;
         now + kPulseHighUs < deadline; now += kPulsePeriodUs)
    {
        test.Pulse(now);
        assert(test.Source() == kMidiSourceId && !test.cv.Enabled());
    }
    test.Poll(kCvLow, deadline - 1u);
    assert(test.receiver.Snapshot().source_revision == revision);
    test.Poll(kCvLow, deadline);
    assert(test.Source() == kCvSourceId && !test.midi.Enabled());
    assert(test.source_changes == 2u);

    uint32_t now = deadline + kPulsePeriodUs;
    for (uint32_t pulse = 0u; pulse < kClockLockPulses; ++pulse, now += kPulsePeriodUs)
        test.Pulse(now);
    assert(test.cv.Locked() && test.clock.Running());
    test.Send(midi::EventType::TimingClock, now);
    assert(test.Source() == kMidiSourceId && !test.cv.Enabled());
    assert(test.source_changes == 3u);
    test.Send(midi::EventType::TimingClock, now + kPulsePeriodUs);
    assert(test.source_changes == 3u && test.discontinuities == 0u);
}

void SessionResetAndRetiredInput()
{
    Fixture test;
    for (uint32_t pulse = 1u; pulse <= kClockLockPulses; ++pulse)
        test.Pulse(pulse * kPulsePeriodUs);
    assert(test.cv.Locked() && test.clock.Running());

    const uint32_t start = (kClockLockPulses + 1u) * kPulsePeriodUs;
    const auto revision = test.receiver.Snapshot().source_revision;
    const auto position = test.clock.MasterTick();
    const auto reset = midi::Event::System(midi::EventType::SourceReset, kMidiInput, start);
    assert(test.selection.OnMidi(reset, start));
    assert(test.clock.Running() && test.clock.MasterTick() == position);
    assert(test.receiver.Snapshot().source_revision == revision);
    test.Poll(kCvLow, start);

    test.Send(midi::EventType::TimingClock, start + kPulseHighUs);
    assert(test.Source() == kMidiSourceId);
    test.Send(midi::EventType::SourceReset, start + 2u * kPulseHighUs);
    assert(test.Source() == kCvSourceId); // Immediate fallback, not another timeout.

    const midi::SourceId recovered{kMidiInput.port, kMidiInput.session + 1u};
    test.Send(midi::EventType::TimingClock, start + 3u * kPulseHighUs, recovered);
    assert(test.Source() == kMidiSourceId && test.midi.Source() == recovered);
    const auto recovered_revision = test.receiver.Snapshot().source_revision;
    test.Send(midi::EventType::TimingClock, start + 4u * kPulseHighUs);
    test.Send(midi::EventType::SourceReset, start + 5u * kPulseHighUs);
    test.Send(midi::EventType::TimingClock, start + 6u * kPulseHighUs,
              {static_cast<uint16_t>(kMidiInput.port + 1u), recovered.session});
    assert(test.Source() == kMidiSourceId && test.midi.Source() == recovered);
    assert(test.receiver.Snapshot().source_revision == recovered_revision);
}

void ClockOnlyAndTimeoutWrap()
{
    const uint32_t first = std::numeric_limits<uint32_t>::max() - kPulsePeriodUs;
    Fixture test(first);
    test.Send(midi::EventType::TimingClock, first);
    assert(test.Source() == kMidiSourceId && test.clock.Running());
    for (const auto command : {midi::EventType::Start, midi::EventType::Stop,
                              midi::EventType::Continue, midi::EventType::SongPosition})
    {
        test.Send(command, first + kPulseHighUs);
        assert(test.Source() == kMidiSourceId && test.clock.Running());
    }
    test.Poll(kCvLow, first + kPresenceTimeoutUs - 1u);
    assert(test.Source() == kMidiSourceId);

    // Input runs before selection: a clock exactly at expiry keeps MIDI selected.
    const uint32_t refreshed = first + kPresenceTimeoutUs;
    test.Send(midi::EventType::TimingClock, refreshed);
    assert(test.Source() == kMidiSourceId && test.source_changes == 1u);
    test.Poll(kCvLow, refreshed + kPresenceTimeoutUs);
    assert(test.Source() == kInternalSourceId && test.source_changes == 2u);
    assert(test.clock.Running() && test.discontinuities == 0u);

    Fixture future;
    const auto event = midi::Event::System(midi::EventType::TimingClock, kMidiInput, kPulseHighUs);
    assert(future.selection.OnMidi(event, kPulseHighUs - 1u));
    future.Poll(kCvLow, kPulseHighUs - 1u);
    assert(future.Source() == kMidiSourceId);

    Fixture system_reset;
    system_reset.Send(midi::EventType::TimingClock, kPulseHighUs);
    system_reset.Send(midi::EventType::SystemReset, 2u * kPulseHighUs);
    assert(system_reset.Source() == kInternalSourceId && system_reset.clock.Running());
    assert(system_reset.discontinuities == 1u); // A real reset, not a handoff reset.
}

void ExpiredInputsStayAbsent()
{
    Fixture test;
    const uint32_t cv_stamp = kPulseHighUs;
    test.Pulse(cv_stamp);
    test.Send(midi::EventType::TimingClock, cv_stamp + 2u * kPulseHighUs);
    test.Send(midi::EventType::TimingClock, kPresenceTimeoutUs / 2u);
    test.Poll(kCvLow, cv_stamp + kPresenceTimeoutUs);
    assert(test.Source() == kMidiSourceId); // CV expires while MIDI still wins.

    // Represent continued operation into the next signed half of the counter.
    // An expired, inactive CV record must not masquerade as a future pulse.
    constexpr uint32_t half_counter = uint32_t{1} << 31;
    const uint32_t later = cv_stamp + half_counter + kPulseHighUs;
    test.Send(midi::EventType::TimingClock, later);
    test.Poll(kCvLow, later + kPresenceTimeoutUs);
    assert(test.Source() == kInternalSourceId);
    assert(!test.cv.Enabled() && !test.midi.Enabled());
    test.Poll(kCvLow, later + kPresenceTimeoutUs + kPulseHighUs);
    assert(test.Source() == kInternalSourceId);
}

void InitializationValidation()
{
    MusicalClock clock, unrelated;
    midi::MidiClockDriver midi(clock);
    CvClockDriver cv(clock);
    ClockReceiver<kListenerCount> receiver;
    SourceSelection selection(clock, midi, cv, receiver);
    assert(receiver.Init(unrelated) && midi.ConfigureSource(kMidiInput));
    assert(!selection.Init());
    assert(!midi.Enabled() && !cv.Enabled());
    assert(!selection.Poll(&kCvLow, kCvCount, 0u));
}

} // namespace

int main()
{
    InternalAndCv();
    MidiCvRecovery();
    SessionResetAndRetiredInput();
    ClockOnlyAndTimeoutWrap();
    ExpiredInputsStayAbsent();
    InitializationValidation();
}
