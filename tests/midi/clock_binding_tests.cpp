/**
 * @file clock_binding_tests.cpp
 * @brief Real byte receiver, binding, and clock fault/restart tests.
 */

#include "alchemy/midi/receiver.h"
#include "alchemy/midi/clock_binding.h"
#include "alchemy/control/cv_clock.h"
#include <cassert>
#include <initializer_list>
#include <vector>

using namespace alchemy;
using namespace alchemy::midi;

namespace {

struct Fixture
{
    MusicalClock clock;
    MidiClockDriver driver;
    Receiver<8> bytes;
    ClockReceiver<2> receiver;
    ClockBinding<Receiver<8>, 2> binding;
    std::vector<ClockNotification> inputs;
    std::vector<ClockStreamEvent> updates;

    explicit Fixture(ClockMode mode)
        : driver(clock, mode), binding(bytes, driver, &receiver)
    {
        assert(bytes.Init({3, 1}, 1000000));
        driver.SetSongPositionEnabled(true);
        assert(receiver.Init(clock) && binding.Prepare());
        assert(receiver.SelectSource(&driver, 77));
        driver.SetCallback([](void* context, const ClockNotification& event) {
            static_cast<Fixture*>(context)->inputs.push_back(event);
        }, this);
        assert(receiver.Subscribe({CLK_EV::RESET | CLK_EV::SEEK | CLOCK_EVENT::SOURCE_CHANGED, 0, 0},
            [](void* context, const ClockStreamEvent& event) {
                static_cast<Fixture*>(context)->updates.push_back(event);
            }, this));
    }

    void Send(std::initializer_list<uint8_t> data, uint32_t stamp)
    {
        bytes.Receive(data.begin(), data.size(), stamp);
    }
    void Poll(uint32_t now)
    {
        binding.Poll({now, now, 1000000, 0});
        assert(binding.Healthy());
        receiver.Poll(now);
    }
    unsigned Count(uint32_t flags) const
    {
        unsigned count = 0;
        for (const auto& event : updates) count += bool(event.events & flags);
        return count;
    }
};

void FaultAndRestart(ClockMode mode)
{
    Fixture test(mode);
    test.Send({0xfa, 0xf8}, 1000);
    test.Poll(1000);
    test.Send({0xf8}, 21000);
    test.Poll(21000);
    assert(test.clock.Running() && test.Count(CLK_EV::RESET) == 1);
    const auto accepted = test.inputs.size();
    test.Send({0xb0, 1, 64, 0x90, 60, 100}, 21000);
    test.Poll(21000);
    assert(!test.bytes.Faulted() && test.inputs.size() == accepted);
    const auto revision = test.driver.CommandRevision();
    test.Send({0xf2, 32}, 42000); // Decoder is waiting for the high SPP byte.
    test.Poll(42000);
    assert(test.driver.CommandRevision() == revision);
    test.Send({0xfb, 0xf8, 0xf8, 0xf8, 0xf8, 0xf8, 0xf8, 0xf8, 0xf8}, 43000);
    assert(test.bytes.Faulted());
    test.Poll(43000);
    assert(test.bytes.ResetReported() && !test.clock.Running());
    assert(test.inputs.back().input.type == EventType::SourceReset);
    assert(test.inputs.back().input.source == (SourceId{3, 1}));
    assert(test.Count(CLK_EV::RESET) == 1 && test.Count(CLK_EV::SEEK) == 0);
    const auto count = test.inputs.size();
    const auto held = test.clock.MasterTick();
    test.Send({0xfa, 0xf8}, 44000); // Faulted input cannot revive retired transport.
    test.Poll(44000);
    test.Poll(45000);
    assert(test.inputs.size() == count && test.clock.MasterTick() == held);
    assert(!test.bytes.Restart({3, 0}) && !test.bytes.Restart({3, 1}));

    assert(test.bytes.Restart({3, 2})); // Producer is quiesced throughout this test.
    test.Send({0, 0xf8}, 60000); // Old partial SPP must not survive restart.
    const auto source_revision = test.receiver.Snapshot().source_revision;
    test.Poll(60000);
    assert(!test.bytes.Faulted() && test.driver.Source() == (SourceId{3, 2}));
    assert(test.receiver.Snapshot().source_revision == source_revision + 1);
    assert(test.Count(CLOCK_EVENT::SOURCE_CHANGED) == 1);
    assert(test.driver.CommandRevision() == revision && !test.clock.Running());
    assert(test.clock.MasterTick() == held);
    assert(!test.driver.Process(Event::System(EventType::Start, {3, 1}, 61000)));
    assert(!test.driver.Process(Event::System(EventType::SongPosition, {3, 1}, 61000, 50)));

    // A healthy restart must discard queued old Start, clock, and partial SPP too.
    test.Send({0xfa, 0xf8, 0xf2, 64}, 62000);
    assert(test.bytes.Restart({3, 3}));
    test.Send({0, 0xf8}, 63000);
    test.Poll(63000);
    assert(test.Count(CLOCK_EVENT::SOURCE_CHANGED) == 2);
    assert(test.driver.CommandRevision() == revision && !test.clock.Running());
    assert(test.clock.MasterTick() == held && test.Count(CLK_EV::SEEK) == 0);
    test.Send({0xfa, 0xf8}, 64000);
    test.Poll(64000);
    assert(test.clock.Running() && test.clock.MasterTick() == 0);
    assert(test.Count(CLK_EV::RESET) == 2);
    for (unsigned pulse = 1; pulse <= 5; ++pulse) {
        test.Send({0xf8}, 64000 + pulse * 20000);
        test.Poll(64000 + pulse * 20000);
    }
    assert(test.driver.Synchronization() == ClockSyncState::Tracking);
}

void SplitSongPositionAndWrap(ClockMode mode)
{
    Fixture test(mode);
    test.Send({0xfa, 0xf8, 0xfc}, 0xfffff000u);
    test.Poll(0xfffff000u);
    const auto revision = test.driver.CommandRevision();
    test.Send({0xf2, 32, 0xf8}, 0xfffff800u);
    test.Poll(0xfffff800u);
    assert(test.driver.CommandRevision() == revision && !test.clock.Running());
    test.Send({0, 0xf8}, 0x1000u);
    test.Poll(0x1000u);
    assert(test.driver.CommandRevision() == revision + 1);
    assert(test.clock.MasterTick() == 768 && !test.clock.Running());
    assert(test.Count(CLK_EV::RESET) == 1 && test.Count(CLK_EV::SEEK) == 1);
    test.Send({0xfb, 0xf8}, 0x6000u);
    test.Poll(0x6000u);
    assert(test.clock.Running() && test.clock.MasterTick() == 768);
    assert(test.Count(CLK_EV::RESET) == 1);
}

void InactiveFaultDoesNotStealClock()
{
    Fixture test(ClockMode::Pulse);
    CvClockDriver cv(test.clock);
    assert(test.receiver.SelectSource(&cv, 99));
    test.clock.Start();
    test.receiver.Poll(0);
    const auto revision = test.receiver.Snapshot().source_revision;
    test.bytes.MarkLost();
    test.Poll(1000);
    assert(test.bytes.ResetReported() && test.clock.Running());
    assert(test.bytes.Restart({3, 2}));
    test.Send({0xfa, 0xf8}, 2000);
    test.Poll(2000);
    assert(test.clock.Running() && test.receiver.SelectedSource() == &cv);
    assert(test.receiver.Snapshot().source_revision == revision);
    assert(test.driver.ConfiguredSource() == (SourceId{3, 2}) && !test.driver.Enabled());
    assert(test.inputs.empty());
    assert(test.receiver.SelectSource(&test.driver, 77));
    assert(test.driver.Source() == (SourceId{3, 2}) && !test.clock.Running());
    // The borrowed CV driver must outlive its selection.
    assert(test.receiver.SelectSource());
}

void DirectPendingRestart(ClockMode mode, bool restart)
{
    MusicalClock clock;
    Receiver<8> bytes;
    MidiClockDriver driver(clock, mode);
    ClockBinding<Receiver<8>> binding(bytes, driver);
    clock.Seek(96, .5);
    clock.CommitTransport();
    assert(bytes.Init({3, 1}, 1000000) && binding.Prepare());
    driver.SetSongPositionEnabled(true);
    driver.Activate();
    const uint8_t spp[] = {0xf2, 17, 0};
    bytes.Receive(spp, sizeof(spp), 1000);
    binding.Poll({1000, 1000, 1000000, 0});
    if (!restart) {
        driver.Activate(); // An unchanged session must keep its accepted seek.
        driver.Poll(1000);
        assert(clock.MasterTick() == 408 && clock.FracTick() == 0);
        driver.Deactivate();
        return;
    }
    const auto position = clock.MasterTick();
    const auto fraction = clock.FracTick();
    assert(bytes.Restart({3, 2}));
    const uint8_t pulse = 0xf8;
    bytes.Receive(&pulse, 1, 2000);
    binding.Poll({2000, 2000, 1000000, 0});
    driver.Poll(2000);
    assert(binding.Healthy() && driver.Source() == (SourceId{3, 2}));
    assert(clock.MasterTick() == position && clock.FracTick() == fraction);
    assert(!clock.Running());
    driver.Deactivate();
}

} // namespace

int main()
{
    for (const auto mode : {ClockMode::Follow, ClockMode::Pulse}) {
        FaultAndRestart(mode);
        SplitSongPositionAndWrap(mode);
        DirectPendingRestart(mode, false);
        DirectPendingRestart(mode, true);
    }
    InactiveFaultDoesNotStealClock();
}
