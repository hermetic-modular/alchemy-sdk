#include "alchemy/midi/midi_clock_driver.h"
#include <cassert>
#include <cmath>
#include <limits>
#include <vector>

using namespace alchemy;
using namespace alchemy::midi;

static bool Arm(alchemy::midi::MidiClockDriver& driver, alchemy::midi::SourceId source)
{
    if (!driver.ConfigureSource(source)) return false;
    driver.Activate();
    return true;
}

static double Position(const MusicalClock& clock)
{
    return static_cast<double>(clock.MasterTick()) + clock.FracTick();
}

static void SampleTimeline()
{
    for (const uint32_t rate : {44100u, 48000u, 96000u}) {
        for (const float tempo : {20.f, 120.f, 300.f}) {
            MusicalClock samples, elapsed;
            assert(samples.SetSampleRate(rate));
            samples.SetBpm(tempo); elapsed.SetBpm(tempo);
            samples.Start(); elapsed.Start(); elapsed.Tick(0);
            for (uint32_t frame = 0; frame < rate * 3; ++frame) samples.AdvanceSamples();
            for (uint32_t time = 1000; time <= 3000000; time += 1000) elapsed.Tick(time);
            assert(std::fabs(Position(samples) - Position(elapsed)) < 1e-7);
            const double before = Position(samples);
            assert(!samples.SetSampleRate(0));
            assert(!samples.SetSampleRate(std::numeric_limits<double>::quiet_NaN()));
            samples.Stop(); samples.AdvanceSamples(rate);
            assert(Position(samples) == before);
            samples.Seek(192, .25); samples.AdvanceSamples(0);
            assert(Position(samples) == 192.25);
            samples.Seek(1, 1); samples.AdvanceSamples(0);
            assert(Position(samples) == 192.25);
            samples.Start(); samples.AdvanceSamples(rate);
            assert(std::fabs(Position(samples) - (192.25 + tempo * 96 / 60.0)) < 1e-7);
            if (tempo >= 60.f) assert(samples.Events() & CLK_EV::QUARTER);
        }
    }
}

static void PulseTransportNotifications()
{
    MusicalClock clock;
    MidiClockDriver adapter(clock, ClockMode::Pulse);
    adapter.SetSongPositionEnabled(true);
    std::vector<ClockNotification> notifications;
    adapter.SetCallback([](void* context, const ClockNotification& notification) {
        static_cast<std::vector<ClockNotification>*>(context)->push_back(notification);
    }, &notifications, clock.Ppqn());
    adapter.SetStartOnClock(true);
    adapter.SetPositionCycle(96 * clock.Ppqn());
    assert(Arm(adapter, {0, 1}));
    assert(adapter.State() == TransportState::WaitingForClock);
    uint32_t now = 0xffff0000u;
    auto send = [&](EventType type, uint16_t value = 0) {
        now += 20833;
        assert(adapter.Process(Event::System(type, {0, 1}, now, value)));
    };
    for (unsigned i = 0; i < 25; ++i) send(EventType::TimingClock);
    assert(clock.MasterTick() == 96 && notifications.front().state_changed);
    assert(notifications.front().steps.count && notifications.back().steps.count);
    send(EventType::Stop);
    send(EventType::TimingClock);
    assert(clock.MasterTick() == 96 && adapter.State() == TransportState::Stopped);
    assert(!notifications.back().steps.count);
    send(EventType::Continue); send(EventType::TimingClock);
    assert(clock.MasterTick() == 100 && adapter.State() == TransportState::Running);
    send(EventType::SongPosition, 16383);
    assert(clock.MasterTick() == 16383u * 24u);
    assert(adapter.State() == TransportState::WaitingForClock && notifications.back().position_changed);
    send(EventType::TimingClock);
    assert(clock.MasterTick() == 16383u * 24u);
    send(EventType::TimingClock);
    assert(clock.MasterTick() == (16383u * 24u + 4u) % (96u * 96u));
    send(EventType::Start); send(EventType::TimingClock);
    assert(clock.MasterTick() == 0 && notifications.back().position_changed);
    const auto count = notifications.size();
    assert(!adapter.Process(Event::System(EventType::Stop, {1, 1}, now)));
    assert(notifications.size() == count);
    adapter.Poll(now + 1000000);
    assert(clock.MasterTick() == 0); // Pulse-only mode does not free-run.
}

static void QueuedCommandAndAppliedSnapshot()
{
    MusicalClock clock;
    MidiClockDriver driver(clock);
    driver.SetSongPositionEnabled(true);
    assert(Arm(driver, {0, 1}));
    driver.Poll(0);
    std::vector<ClockNotification> events;
    driver.SetCallback([](void* context, const ClockNotification& event)
        { static_cast<std::vector<ClockNotification>*>(context)->push_back(event); }, &events);
    assert(driver.Process(Event::System(EventType::SongPosition, {0, 1}, 1000, 2)));
    assert(events.size() == 1 && events.back().position_changed);
    assert(events.back().command_revision == 1 && events.back().clock.position_revision == 0);
    assert(events.back().clock.position_ticks == 0); // Seek accepted, still deferred.
    driver.Poll(2000);
    assert(clock.MasterTick() == 48 && clock.PositionRevision() == 1);
    assert(events.size() == 1); // Poll publishes applied transport, not another MIDI input.
    driver.Deactivate();

    MidiClockDriver pulse(clock, ClockMode::Pulse);
    pulse.SetStartOnClock(true);
    assert(Arm(pulse, {0, 1}));
    assert(pulse.Process(Event::System(EventType::Start, {0, 1}, 3000)));
    assert(pulse.Process(Event::System(EventType::TimingClock, {0, 1}, 4000)));
    pulse.Deactivate();
    assert(Arm(pulse, {0, 2}));
    pulse.Poll(5000);
    assert(!(clock.Events() & (CLK_EV::START | CLK_EV::RESET))); // Retired session flags stay retired.
    pulse.Deactivate();
}

static void ConfigurableLossTimeout()
{
    for (auto mode : {ClockMode::Follow, ClockMode::Pulse}) {
        MusicalClock clock;
        MidiClockDriver driver(clock, mode, 100000u);
        driver.SetStartOnClock(true);
        assert(Arm(driver, {0, 1}));
        uint32_t now = 0xffff0000u;
        for (unsigned pulse = 0; pulse < 24; ++pulse) {
            now += 20833;
            assert(driver.Process(Event::System(EventType::TimingClock, {0, 1}, now)));
            driver.Poll(now);
        }
        assert(driver.Synchronization() == ClockSyncState::Tracking);
        assert(driver.LossTimeoutUs() == 100000u);
        assert(!driver.SetLossTimeoutUs(kClockMaxLossTimeoutUs + 1u));
        assert(driver.LossTimeoutUs() == 100000u);
        driver.Poll(now + 99999);
        assert(driver.Synchronization() == ClockSyncState::Tracking);
        driver.Poll(now + 100000);
        assert(driver.Synchronization() == ClockSyncState::Lost);
        if (mode == ClockMode::Pulse) {
            assert(driver.Process(Event::System(EventType::TimingClock, {0, 1}, now + 90000)));
            assert(driver.Synchronization() == ClockSyncState::Lost); // Late input cannot revive loss.
        }
        assert(driver.SetLossTimeoutUs(250000));
        driver.Poll(now + 100001);
        assert(driver.Synchronization() == ClockSyncState::Lost); // No silent revival.
        for (unsigned pulse = 0; pulse < 4; ++pulse) {
            now += pulse == 0 ? 120000 : 20833;
            assert(driver.Process(Event::System(EventType::TimingClock, {0, 1}, now)));
            driver.Poll(now);
        }
        assert(driver.Synchronization() == ClockSyncState::Tracking);
        // Stop affects transport; continuing clocks still refresh loss timing.
        assert(driver.Process(Event::System(EventType::Stop, {0, 1}, now)));
        for (unsigned pulse = 0; pulse < 24; ++pulse) {
            now += 20833;
            assert(driver.Process(Event::System(EventType::TimingClock, {0, 1}, now)));
            driver.Poll(now);
        }
        assert(driver.State() == TransportState::Stopped);
        assert(driver.Synchronization() == ClockSyncState::Tracking);
        driver.Deactivate();
    }
    MusicalClock first, second;
    MidiClockDriver fast(first, ClockMode::Pulse, 50000), slow(second, ClockMode::Pulse, 200000);
    fast.SetStartOnClock(true); slow.SetStartOnClock(true);
    assert(Arm(fast, {0, 1}) && Arm(slow, {0, 1}));
    const auto clock = Event::System(EventType::TimingClock, {0, 1}, 0xfffffff0u);
    assert(fast.Process(clock) && slow.Process(clock));
    fast.Poll(0xfffffff0u + 50000u); slow.Poll(0xfffffff0u + 50000u);
    assert(fast.Synchronization() == ClockSyncState::Lost);
    assert(slow.Synchronization() == ClockSyncState::Tracking);
    slow.SetLossPolicy(ClockLossPolicy::Stop);
    slow.Poll(0xfffffff0u + 200000u);
    assert(slow.Synchronization() == ClockSyncState::Lost && !second.Running());
    fast.Deactivate(); slow.Deactivate();
    MidiClockDriver invalid(first, ClockMode::Pulse, kClockMaxLossTimeoutUs + 1u);
    assert(!invalid.ConfigureSource({0, 1}) && !invalid.Ready());
    assert(invalid.SetLossTimeoutUs(0) && Arm(invalid, {0, 1}));
    assert(invalid.Process(Event::System(EventType::TimingClock, {0, 1}, 100)));
    invalid.Poll(1000000);
    assert(invalid.Synchronization() == ClockSyncState::Tracking); // Default Pulse is unchanged.
    invalid.Deactivate();
}

static void OptionalSongPosition()
{
    for (const auto mode : {ClockMode::Follow, ClockMode::Pulse}) {
        MusicalClock clock;
        MidiClockDriver driver(clock, mode);
        assert(!driver.SongPositionEnabled());
        unsigned callbacks = 0;
        driver.SetCallback([](void* context, const ClockNotification&) {
            ++*static_cast<unsigned*>(context);
        }, &callbacks);
        assert(Arm(driver, {0, 1}));
        driver.Poll(0);
        const auto send = [&](EventType type, uint32_t stamp, uint16_t value = 0) {
            return driver.Process(Event::System(type, driver.Source(), stamp, value));
        };
        const auto ignored = [&](uint32_t stamp) {
            const auto position = Position(clock);
            const auto state = driver.State();
            const auto command_revision = driver.CommandRevision();
            const auto applied_revision = clock.PositionRevision();
            const auto events = clock.Events();
            const auto notifications = callbacks;
            assert(!send(EventType::SongPosition, stamp, 16383));
            assert(Position(clock) == position && driver.State() == state);
            assert(driver.CommandRevision() == command_revision);
            assert(clock.PositionRevision() == applied_revision && clock.Events() == events);
            assert(callbacks == notifications);
        };
        assert(send(EventType::Start, 1000));
        ignored(1500); // Does not replace the armed Start with a seek.
        assert(driver.State() == TransportState::WaitingForClock);
        assert(send(EventType::TimingClock, 2000));
        assert(clock.Running() && Position(clock) == 0);
        assert(send(EventType::TimingClock, 22833));
        ignored(24000); // No advancement or notification while running.
        assert(send(EventType::Stop, 25000));
        assert(driver.State() == TransportState::Stopped);
        const auto held = Position(clock);
        ignored(26000);
        assert(send(EventType::Continue, 27000));
        assert(send(EventType::TimingClock, 43000));
        const auto resumed = mode == ClockMode::Pulse ? held + clock.Ppqn() / 24 : held;
        assert(clock.Running() && std::fabs(Position(clock) - resumed) < 1e-7);
        assert(send(EventType::SystemReset, 44000));
        assert(!clock.Running() && Position(clock) == 0);
        assert(!driver.SongPositionEnabled());

        driver.SetSongPositionEnabled(true);
        assert(driver.SongPositionEnabled());
        assert(send(EventType::SongPosition, 45000, 8));
        driver.SetSongPositionEnabled(false); // Does not cancel accepted work.
        driver.Poll(45000);
        assert(Position(clock) == 8u * (clock.Ppqn() / 4));
        ignored(46000);
        driver.SetSongPositionEnabled(true);
        driver.SetTransportPolicy(TransportPolicy::ClockOnly);
        ignored(47000); // SPP opt-in does not bypass ClockOnly.
        assert(send(EventType::SourceReset, 48000));
        assert(driver.SongPositionEnabled());
        driver.Deactivate();
        driver.SetTransportPolicy(TransportPolicy::Follow);
        assert(Arm(driver, {0, 2}) && driver.SongPositionEnabled());
        assert(send(EventType::SongPosition, 49000, 4));
        driver.Poll(49000);
        assert(Position(clock) == 4u * (clock.Ppqn() / 4));
        driver.Deactivate();
    }
}

static void InterruptedWarmRecovery()
{
    for (const auto policy : {ClockLossPolicy::Freewheel, ClockLossPolicy::Freeze, ClockLossPolicy::Stop}) {
        MusicalClock clock;
        MidiClockDriver driver(clock, ClockMode::Follow, 100000u);
        driver.SetStartOnClock(true);
        driver.SetLossPolicy(policy);
        assert(Arm(driver, {0, 1}));
        uint32_t now = 0xffff0000u;
        for (unsigned i = 0; i < 24; ++i) {
            now += 20833;
            assert(driver.Process(Event::System(EventType::TimingClock, {0, 1}, now)));
            driver.Poll(now);
        }
        assert(driver.Synchronization() == ClockSyncState::Tracking);
        driver.Poll(now + 100000);
        assert(driver.Synchronization() == ClockSyncState::Lost);
        for (unsigned attempt = 0; attempt < 2; ++attempt) {
            now += 120000;
            assert(driver.Process(Event::System(EventType::TimingClock, {0, 1}, now)));
            driver.Poll(now + 99999);
            assert(driver.Synchronization() == ClockSyncState::Acquiring);
            driver.Poll(now + 100000);
            assert(driver.Synchronization() == ClockSyncState::Lost);
        }
        for (unsigned i = 0; i < 4; ++i) {
            now += i ? 20833 : 120000;
            assert(driver.Process(Event::System(EventType::TimingClock, {0, 1}, now)));
            driver.Poll(now);
        }
        assert(driver.Synchronization() == ClockSyncState::Tracking);
        driver.Deactivate();
    }
}

static void CommandsAfterPollingGap()
{
    for (const auto mode : {ClockMode::Follow, ClockMode::Pulse}) {
        for (const auto command : {EventType::Start, EventType::Continue}) {
            MusicalClock clock;
            MidiClockDriver driver(clock, mode, 100000u);
            driver.SetStartOnClock(true);
            driver.SetLossPolicy(ClockLossPolicy::Stop);
            assert(Arm(driver, {0, 1}));
            uint32_t now = 0xffff0000u;
            for (unsigned i = 0; i < 24; ++i) {
                now += 20833;
                assert(driver.Process(Event::System(EventType::TimingClock, {0, 1}, now)));
                driver.Poll(now);
            }
            assert(clock.Running());
            // Intake precedes Poll. This newer command must survive the old gap.
            assert(driver.Process(Event::System(command, {0, 1}, now + 150000)));
            assert(driver.State() == TransportState::WaitingForClock);
            assert(driver.Process(Event::System(EventType::TimingClock, {0, 1}, now + 151000)));
            driver.Poll(now + 151000);
            assert(clock.Running());
            if (command == EventType::Start) assert(Position(clock) == 0);
            else assert(Position(clock) > 0);
            driver.Deactivate();
        }
    }
}

static void LiveLossSettings()
{
    struct Change { uint32_t initial, replacement, elapsed, expiry; };
    const Change changes[] = {
        {0, 50000, 40000, 50000},
        {100000, 50000, 40000, 50000},
        {100000, 200000, 99999, 200000},
        {100000, 0, 60000, 62500},
        {0, 50000, 60000, 50000},       // New deadline is already overdue.
        {100000, 50000, 60000, 50000}
    };
    for (const auto mode : {ClockMode::Follow, ClockMode::Pulse}) {
        for (const auto& change : changes) {
            MusicalClock clock;
            MidiClockDriver driver(clock, mode, change.initial);
            driver.SetStartOnClock(true);
            assert(Arm(driver, {0, 1}));
            uint32_t now = 0xffff0000u;
            for (unsigned pulse = 0; pulse < 24; ++pulse) {
                now += 20833;
                assert(driver.Process(Event::System(EventType::TimingClock, {0, 1}, now)));
                driver.Poll(now);
            }
            driver.Poll(now + change.elapsed);
            assert(driver.Synchronization() == ClockSyncState::Tracking);
            const auto position = Position(clock);
            assert(driver.SetLossTimeoutUs(change.replacement));
            assert(Position(clock) == position && driver.Synchronization() == ClockSyncState::Tracking);
            if (!change.replacement && mode == ClockMode::Pulse) {
                driver.Poll(now + 1000000);
                assert(driver.Synchronization() == ClockSyncState::Tracking);
            } else {
                const auto expiry = change.expiry < change.elapsed ? change.elapsed : change.expiry;
                if (change.expiry > change.elapsed) {
                    driver.Poll(now + expiry - 1);
                    assert(driver.Synchronization() == ClockSyncState::Tracking);
                }
                driver.Poll(now + expiry);
                assert(driver.Synchronization() == ClockSyncState::Lost);
                assert(driver.SetLossTimeoutUs(0));
                driver.Poll(now + expiry + 1);
                assert(driver.Synchronization() == ClockSyncState::Lost);
                assert(!(clock.Events() & CLK_EV::EXT_LOST));
            }
            driver.Deactivate();
        }
        for (const auto policy : {ClockLossPolicy::Freewheel, ClockLossPolicy::Freeze, ClockLossPolicy::Stop}) {
            MusicalClock clock;
            MidiClockDriver driver(clock, mode, 100000u);
            driver.SetStartOnClock(true);
            assert(Arm(driver, {0, 1}));
            uint32_t now = 1000;
            for (unsigned pulse = 0; pulse < 24; ++pulse) {
                now += 20833;
                assert(driver.Process(Event::System(EventType::TimingClock, {0, 1}, now)));
                driver.Poll(now);
            }
            driver.Poll(now + 99999);
            driver.SetLossPolicy(policy);
            assert(clock.Running());
            driver.Poll(now + 100000);
            assert(driver.Synchronization() == ClockSyncState::Lost);
            assert(clock.Running() == (policy != ClockLossPolicy::Stop));
            const auto position = Position(clock);
            driver.Poll(now + 101000);
            if (mode == ClockMode::Follow && policy == ClockLossPolicy::Freewheel)
                assert(Position(clock) > position);
            else assert(Position(clock) == position);
            driver.Deactivate();
        }
    }
}

int main()
{
    SampleTimeline();
    PulseTransportNotifications();
    QueuedCommandAndAppliedSnapshot();
    ConfigurableLossTimeout();
    OptionalSongPosition();
    InterruptedWarmRecovery();
    CommandsAfterPollingGap();
    LiveLossSettings();
}
