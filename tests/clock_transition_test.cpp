/**
 * @file clock_transition_test.cpp
 * @brief Runtime cycle, subscription, and CV recovery regression tests.
 */

#include "alchemy/control/clock_receiver.h"
#include "alchemy/control/cv_clock.h"
#include "alchemy/midi/midi_clock_driver.h"
#include <cassert>
#include <cmath>
#include <cstring>
#include <vector>

using namespace alchemy;

namespace {

struct Capture
{
    std::vector<ClockStreamEvent> events;
    uint64_t steps = 0;
    unsigned locks = 0, losses = 0;
    static void Receive(void* context, const ClockStreamEvent& event)
    {
        auto& self = *static_cast<Capture*>(context);
        self.events.push_back(event);
        self.steps += event.steps.count;
        self.locks += bool(event.events & CLK_EV::EXT_LOCK);
        self.losses += bool(event.events & CLK_EV::EXT_LOST);
    }
};

void RuntimeCycles()
{
    // Include an ordinary step and a step poised to wrap the old cycle.
    for (const unsigned initial_pulses : {1u, 23u, 24u})
        for (const uint64_t replacement : {0u, 48u, 96u, 192u}) {
            MusicalClock clock;
            midi::MidiClockDriver driver(clock, midi::ClockMode::Pulse);
            ClockReceiver<1> receiver;
            Capture capture;
            uint64_t input_steps = 0;
            driver.SetCallback([](void* context, const midi::ClockNotification& event) {
                *static_cast<uint64_t*>(context) += event.steps.count;
            }, &input_steps, 4);
            assert(receiver.Init(clock) && driver.ConfigureSource({0, 1}));
            assert(receiver.SelectSource(&driver));
            assert(receiver.Subscribe({CLK_EV::RESET | CLK_EV::SEEK, 4, 0}, Capture::Receive, &capture));
            driver.SetPositionCycle(96);
            assert(driver.Process(midi::Event::System(midi::EventType::Start, {0, 1}, 0)));
            for (unsigned pulse = 0; pulse < initial_pulses; ++pulse)
                assert(driver.Process(midi::Event::System(midi::EventType::TimingClock, {0, 1}, 1000 + pulse * 20000)));
            const uint64_t before = (initial_pulses - 1) * 4;
            assert(clock.MasterTick() == before);
            capture = {};
            input_steps = 0;
            const auto revision = clock.PositionRevision();
            driver.SetPositionCycle(replacement);
            assert(clock.MasterTick() == before && clock.PositionRevision() == revision);
            assert(capture.events.empty());
            for (unsigned pulse = 0; pulse < 3; ++pulse) {
                assert(driver.Process(midi::Event::System(midi::EventType::TimingClock, {0, 1}, 1000 + (initial_pulses + pulse) * 20000)));
                const uint64_t linear = before + (pulse + 1) * 4;
                assert(clock.MasterTick() == (replacement ? linear % replacement : linear));
                assert(clock.PositionRevision() == revision);
                assert(capture.steps == pulse + 1);
                assert(input_steps == capture.steps);
                assert(!(capture.events.back().events & (CLK_EV::RESET | CLK_EV::SEEK)));
            }
        }

    // A new cycle must not turn the first Start/SPP anchor into an extra step.
    for (const bool spp : {false, true}) {
        MusicalClock clock;
        midi::MidiClockDriver driver(clock, midi::ClockMode::Pulse);
        assert(driver.ConfigureSource({0, 1}));
        driver.Activate();
        driver.SetPositionCycle(96);
        driver.SetSongPositionEnabled(true);
        if (spp) assert(driver.Process(midi::Event::System(midi::EventType::SongPosition, {0, 1}, 1000, 17)));
        assert(driver.Process(midi::Event::System(spp ? midi::EventType::Continue : midi::EventType::Start, {0, 1}, 1000)));
        driver.SetPositionCycle(48);
        assert(driver.Process(midi::Event::System(midi::EventType::TimingClock, {0, 1}, 2000)));
        assert(clock.MasterTick() == (spp ? 408u : 0u));
        assert(driver.Process(midi::Event::System(midi::EventType::TimingClock, {0, 1}, 22000)));
        assert(clock.MasterTick() == (spp ? 28u : 4u));
        driver.Deactivate();
    }
}

void BatchedMidiDiscontinuities()
{
    for (const auto command : {midi::EventType::SongPosition, midi::EventType::SystemReset, midi::EventType::Stop}) {
        MusicalClock clock;
        midi::MidiClockDriver driver(clock, midi::ClockMode::Pulse);
        ClockReceiver<1> receiver;
        Capture capture;
        assert(receiver.Init(clock) && driver.ConfigureSource({0, 1}));
        assert(receiver.SelectSource(&driver));
        driver.SetPositionCycle(96);
        driver.SetSongPositionEnabled(true);
        assert(receiver.Subscribe({CLK_EV::SEEK | CLK_EV::RESET | CLK_EV::STOP, 4, 0}, Capture::Receive, &capture));
        assert(driver.Process(midi::Event::System(midi::EventType::Start, {0, 1}, 0)));
        for (unsigned pulse = 0; pulse < 24; ++pulse)
            assert(driver.Process(midi::Event::System(midi::EventType::TimingClock, {0, 1}, 1000 + pulse * 20000)));
        capture = {};
        {
            MusicalClock::Batch outer(clock);
            assert(driver.Process(midi::Event::System(midi::EventType::TimingClock, {0, 1}, 481000)));
            assert(capture.events.empty());
            assert(driver.Process(midi::Event::System(command, {0, 1}, 482000,
                command == midi::EventType::SongPosition ? 2 : 0)));
        }
        assert(capture.events.size() == 2);
        assert(capture.events.front().clock.position_ticks == 0);
        assert(capture.events.front().clock.state == ClockTransportState::Running);
        assert(capture.events.front().steps.count == 1);
        const auto& after = capture.events.back();
        assert(after.clock.position_ticks == (command == midi::EventType::SongPosition ? 48u : 0u));
        assert(after.clock.state != ClockTransportState::Running);
        assert(after.steps.count == (command == midi::EventType::SystemReset ? 1u : 0u));
    }
}

void BatchedCycleDiscontinuities()
{
    BatchedMidiDiscontinuities();
    for (unsigned command = 0; command < 3; ++command) {
        MusicalClock clock;
        ClockReceiver<1> receiver;
        Capture capture;
        clock.Seek(92);
        clock.Start();
        clock.CommitTransport();
        assert(receiver.Init(clock));
        assert(receiver.Subscribe({CLK_EV::SEEK | CLK_EV::RESET | CLK_EV::STOP, 4, 0}, Capture::Receive, &capture));
        const auto revision = clock.PositionRevision();
        {
            MusicalClock::Batch outer(clock);
            assert(clock.AdvanceCycle(4, 96, 1000));
            assert(capture.events.empty());
            if (command == 0) clock.Seek(20);
            else if (command == 1) clock.Reset();
            else clock.Stop();
            clock.CommitTransport();
            // A discontinuity flushes the old wrap before changing its snapshot.
            assert(capture.events.size() == 1);
            assert(capture.events.front().clock.position_ticks == 0);
            assert(capture.events.front().clock.state == ClockTransportState::Running);
            assert(capture.events.front().clock.position_revision == revision);
            assert(capture.events.front().steps.count == 1);
        }
        assert(capture.events.size() == 2);
        const auto& update = capture.events.back();
        const uint32_t flag = command == 0 ? CLK_EV::SEEK : command == 1 ? CLK_EV::RESET : CLK_EV::STOP;
        assert(update.events & flag);
        assert(update.clock.position_ticks == (command == 0 ? 20u : 0u));
        assert(update.clock.position_revision == revision + (command < 2));
        assert(update.clock.state == (command == 2 ? ClockTransportState::Stopped : ClockTransportState::Running));
        assert(update.steps.count == (command == 1 ? 1u : 0u));
    }

    MusicalClock clock;
    ClockReceiver<1> receiver;
    Capture capture;
    assert(receiver.Init(clock));
    assert(receiver.Subscribe({0, 4, 0}, Capture::Receive, &capture));
    clock.Seek(92);
    clock.CommitTransport();
    {
        MusicalClock::Batch outer(clock);
        assert(clock.AdvanceCycle(4, 96, 1000));
        assert(clock.AdvanceCycle(8, 96, 2000));
    }
    assert(capture.events.size() == 2 && capture.steps == 3);
    assert(capture.events[0].clock.position_ticks == 0);
    assert(capture.events[1].clock.position_ticks == 8);
}

void SubscriberReconfiguration()
{
    MusicalClock clock;
    ClockReceiver<2> receiver;
    Capture steps, tempo;
    assert(receiver.Init(clock));
    const auto handle = receiver.Subscribe({CLK_EV::STOP, 6, 0}, Capture::Receive, &steps);
    assert(handle);
    assert(receiver.Subscribe({CLOCK_EVENT::TEMPO_CHANGED, 0, 0}, Capture::Receive, &tempo));
    clock.SetTicksPerUs(.001);
    clock.Start();
    receiver.Poll(0);
    assert(tempo.events.size() == 1 && tempo.events.back().steps.count == 0);
    receiver.Poll(12000);
    assert(steps.steps == 2 && tempo.events.size() == 1);

    assert(receiver.Configure(handle, {CLK_EV::START, 5, 2}));
    assert(steps.events.size() == 1); // Configure does not replay the new filter.
    receiver.Poll(17000);
    assert(steps.steps == 3 && steps.events.back().steps.first == 17);
    assert(receiver.Enable(handle, false));
    receiver.Poll(37000);
    assert(steps.steps == 3);
    assert(receiver.Enable(handle, true));
    assert(steps.steps == 3);
    receiver.Poll(42000);
    assert(steps.steps == 4 && steps.events.back().steps.first == 42);

    assert(receiver.Configure(handle, {CLK_EV::STOP, 0, 0}));
    clock.Stop();
    receiver.Poll(43000);
    assert(steps.events.back().events == CLK_EV::STOP && steps.events.back().steps.count == 0);
    const auto count = steps.events.size();
    clock.SetTicksPerUs(.002);
    receiver.Poll(44000);
    assert(tempo.events.size() == 2 && tempo.events.back().events == CLOCK_EVENT::TEMPO_CHANGED);
    assert(steps.events.size() == count);
    assert(receiver.SetMode(ClockAdvanceMode::Manual));
    clock.Start();
    clock.Tick(45000);
    receiver.Poll(46000);
    assert(clock.MasterTick() == 42);
    clock.Tick(46000);
    assert(clock.MasterTick() == 44);
    assert(receiver.SetMode(ClockAdvanceMode::Automatic));
    receiver.Poll(47000);
    assert(clock.MasterTick() == 46);
    receiver.Poll(47000);
    assert(clock.MasterTick() == 46 && tempo.events.size() == 2);
}

void CvRecovery()
{
    constexpr uint32_t period_us = 20000, timeout_us = 100000;
    for (const auto policy : {ClockLossPolicy::Freewheel, ClockLossPolicy::Freeze, ClockLossPolicy::Stop})
        for (const bool auto_start : {false, true}) {
            MusicalClock clock;
            CvClockDriver driver(clock, 0, {.1f, .2f, 0}, timeout_us);
            driver.SetAutoStart(auto_start);
            driver.SetLossPolicy(policy);
            ClockReceiver<1> receiver;
            Capture capture;
            assert(receiver.Init(clock) && receiver.SelectSource(&driver));
            assert(receiver.Subscribe({CLK_EV::EXT_LOCK | CLK_EV::EXT_LOST | CLK_EV::START | CLK_EV::STOP, 0, 0}, Capture::Receive, &capture));
            uint32_t now = 0xffff0000u;
            const auto pulse = [&] {
                const float high = .3f, low = 0;
                now += period_us;
                assert(driver.Process(&high, 1, now));
                receiver.Poll(now);
                assert(driver.Process(&low, 1, now + 1000));
                receiver.Poll(now + 1000);
            };
            for (unsigned i = 0; i < kClockLockPulses; ++i) pulse();
            assert(driver.Locked() && clock.Running() == auto_start);
            if (!auto_start) { clock.Start(); receiver.Poll(now + 1000); }
            for (unsigned recovery = 0; recovery < 3; ++recovery) {
                receiver.Poll(now + timeout_us);
                assert(driver.Synchronization() == ClockSyncState::Lost);
                assert(capture.losses == recovery + 1 && capture.locks == recovery + 1);
                const double held = clock.MasterTick() + clock.FracTick();
                receiver.Poll(now + timeout_us + 1000);
                const double later = clock.MasterTick() + clock.FracTick();
                if (policy == ClockLossPolicy::Freewheel) assert(later > held);
                else assert(later == held);
                assert(clock.Running() == (policy != ClockLossPolicy::Stop));
                now += timeout_us;
                for (unsigned i = 0; i < kClockLockPulses; ++i) pulse();
                assert(driver.Locked() && capture.locks == recovery + 2);
                assert(clock.Running() == (auto_start || policy != ClockLossPolicy::Stop));
                assert(std::abs(driver.Bpm() - 125.f) < .01f);
                if (!clock.Running()) { clock.Start(); receiver.Poll(now + 1000); }
                const auto position = clock.MasterTick() + clock.FracTick();
                receiver.Poll(now + 2000);
                assert(clock.MasterTick() + clock.FracTick() > position);
            }
        }
}

} // namespace

int main(int argc, char** argv)
{
    assert(argc == 1 || argc == 2);
    const bool all = argc == 1;
    if (all || std::strcmp(argv[1], "cycle") == 0) RuntimeCycles();
    else if (std::strcmp(argv[1], "batch") == 0) BatchedCycleDiscontinuities();
    else if (std::strcmp(argv[1], "subscribers") == 0) SubscriberReconfiguration();
    else if (std::strcmp(argv[1], "cv_recovery") == 0) CvRecovery();
    else assert(false);
    if (all) {
        BatchedCycleDiscontinuities();
        SubscriberReconfiguration();
        CvRecovery();
    }
}
