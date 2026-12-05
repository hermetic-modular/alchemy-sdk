#include "alchemy/control/clock_receiver.h"
#include "alchemy/control/clock_driver.h"
#include "alchemy/control/cv_clock.h"
#include "alchemy/midi/midi_clock_driver.h"
#include "alchemy/midi/clock_binding.h"
#include "alchemy/surface/control_loop.h"
#include <cassert>
#include <cmath>
#include <limits>
#include <type_traits>
#include <utility>
#include <vector>

using namespace alchemy;

static_assert(std::is_base_of<ClockSource, ClockDriver>::value);
static_assert(std::is_base_of<ClockDriver, midi::MidiClockDriver>::value);
static_assert(std::is_base_of<ClockDriver, CvClockDriver>::value);

static_assert(
    std::is_same<decltype(std::declval<ControlLoop &>().Use(std::declval<ClockReceiver<> &>())),
                 ControlLoop &>::value);

static bool Arm(alchemy::midi::MidiClockDriver& driver, alchemy::midi::SourceId source)
{
    if (!driver.ConfigureSource(source)) return false;
    driver.Activate();
    return true;
}

struct Capture
{
    std::vector<ClockStreamEvent> events;
    uint64_t steps = 0;
    unsigned starts = 0, stops = 0, seeks = 0, locks = 0, losses = 0;
    static void Receive(void *context, const ClockStreamEvent &event)
    {
        auto &self = *static_cast<Capture *>(context);
        self.events.push_back(event);
        self.steps += event.steps.count;
        self.starts += bool(event.events & CLK_EV::START);
        self.stops += bool(event.events & CLK_EV::STOP);
        self.seeks += bool(event.events & CLK_EV::SEEK);
        self.locks += bool(event.events & CLK_EV::EXT_LOCK);
        self.losses += bool(event.events & CLK_EV::EXT_LOST);
    }
};

static void Crossings()
{
    for (uint64_t period = 1; period <= 17; ++period)
        for (uint64_t offset = 0; offset < period; ++offset)
            for (uint64_t before = 0; before < 40; ++before)
                for (uint64_t after = before; after < 70; ++after)
                {
                    ClockStepBatch expected;
                    for (uint64_t tick = before + 1; tick <= after; ++tick)
                        if (tick % period == offset)
                        {
                            if (!expected.count)
                                expected.first = tick;
                            ++expected.count;
                            expected.last = tick;
                        }
                    const auto actual = ClockStepsBetween(before, after, period, offset);
                    assert(actual.count == expected.count);
                    if (actual.count)
                        assert(actual.first == expected.first && actual.last == expected.last);
                }
    const auto maximum = std::numeric_limits<uint64_t>::max();
    const auto wrap = ClockStepsBetween(maximum - 2, 2, 3);
    assert(wrap.count == 2 && wrap.first == maximum && wrap.last == 0);
    assert(ClockStepsBetween(0, maximum, 1).count == maximum);
    assert(ClockStepsBetween(4, 8, 6).first == 6);
    assert(!ClockStepsBetween(0, 9, 0).count);
}

static void CyclicCrossings()
{
    for (uint64_t cycle = 1; cycle <= 9; ++cycle)
        for (uint64_t period = 1; period <= 8; ++period)
            for (uint64_t offset = 0; offset < period; ++offset)
                for (uint64_t before = 0; before < cycle; ++before)
                    for (uint64_t ticks = 0; ticks <= 25; ++ticks) {
                        ClockStepBatch expected;
                        auto position = before;
                        for (uint64_t i = 0; i < ticks; ++i) {
                            position = (position + 1) % cycle;
                            if (position % period == offset) {
                                if (!expected.count) expected.first = position;
                                ++expected.count;
                                expected.last = position;
                            }
                        }
                        const auto actual = ClockStepsThroughCycle(before, ticks, cycle, period, offset);
                        assert(actual.count == expected.count);
                        if (actual.count)
                            assert(actual.first == expected.first && actual.last == expected.last);
                    }
    const auto maximum = std::numeric_limits<uint64_t>::max();
    assert(ClockStepsThroughCycle(0, maximum, maximum, 1).count == maximum);
    assert(!ClockStepsThroughCycle(0, 1, 0, 1).count);
    assert(!ClockStepsThroughCycle(0, 1, 1, 0).count);
}

static void PositionCycleBoundaries()
{
    for (const uint64_t cycle : {1u, 3u, 96u, 384u}) {
        MusicalClock clock;
        midi::MidiClockDriver driver(clock, midi::ClockMode::Pulse);
        driver.SetPositionCycle(cycle);
        ClockReceiver<2> receiver;
        assert(receiver.Init(clock));
        Capture quarter, offset;
        assert(receiver.Subscribe({CLK_EV::RESET | CLK_EV::SEEK, 96, 0}, Capture::Receive, &quarter));
        assert(receiver.Subscribe({0, 3, 1}, Capture::Receive, &offset));
        assert(driver.ConfigureSource({0, 1}) && receiver.SelectSource(&driver, 1));
        quarter = {};
        offset = {};
        uint64_t input_steps = 0;
        driver.SetCallback([](void* context, const midi::ClockNotification& event) {
            *static_cast<uint64_t*>(context) += event.steps.count;
        }, &input_steps, 96);
        assert(driver.Process(midi::Event::System(midi::EventType::Start, {0, 1}, 1000)));
        uint64_t position = 0, expected_quarters = 1, expected_offsets = 0;
        uint32_t start_revision = 0;
        for (unsigned pulse = 0; pulse < 200; ++pulse) {
            if (pulse) {
                for (unsigned step = 0; step < 4; ++step) {
                    position = (position + 1) % cycle;
                    expected_quarters += position % 96 == 0;
                    expected_offsets += position % 3 == 1;
                }
            }
            const auto stamp = 2000 + pulse * 20833;
            assert(driver.Process(midi::Event::System(midi::EventType::TimingClock, {0, 1}, stamp)));
            receiver.Poll(stamp);
            assert(clock.MasterTick() == position);
            assert(quarter.steps == expected_quarters && input_steps == expected_quarters);
            assert(offset.steps == expected_offsets && quarter.seeks == 0);
            if (!pulse) start_revision = clock.PositionRevision();
            else assert(clock.PositionRevision() == start_revision);
        }
        assert(quarter.starts == 0); // Only Reset/Seek and intervals were requested.
        driver.SetSongPositionEnabled(true);
        assert(driver.Process(midi::Event::System(midi::EventType::SongPosition, {0, 1}, 4200000, 16383)));
        assert(driver.Process(midi::Event::System(midi::EventType::TimingClock, {0, 1}, 4220000)));
        const auto before_fold = offset.steps;
        const auto expected_fold = ClockStepsThroughCycle(clock.MasterTick(), 4, cycle, 3, 1);
        assert(driver.Process(midi::Event::System(midi::EventType::TimingClock, {0, 1}, 4240000)));
        assert(offset.steps == before_fold + expected_fold.count);
    }
}

static void CycleCallbackOrdering()
{
    MusicalClock clock;
    midi::MidiClockDriver driver(clock, midi::ClockMode::Pulse);
    driver.SetPositionCycle(96);
    ClockReceiver<1> receiver;
    std::vector<char> order;
    assert(receiver.Init(clock));
    assert(receiver.Subscribe({0, 96, 0}, [](void* context, const ClockStreamEvent&) {
        static_cast<std::vector<char>*>(context)->push_back('R');
    }, &order));
    driver.SetCallback([](void* context, const midi::ClockNotification& event) {
        if (event.input.type == midi::EventType::TimingClock)
            static_cast<std::vector<char>*>(context)->push_back('I');
    }, &order);
    assert(driver.ConfigureSource({0, 1}) && receiver.SelectSource(&driver));
    assert(driver.Process(midi::Event::System(midi::EventType::Start, {0, 1}, 1)));
    for (unsigned pulse = 0; pulse < 25; ++pulse)
        assert(driver.Process(midi::Event::System(midi::EventType::TimingClock, {0, 1}, 2 + pulse * 20833)));
    assert(order.size() >= 2 && order[order.size() - 2] == 'I' && order.back() == 'R');
}

static void AutomaticAndSubscriptions()
{
    MusicalClock clock;
    ClockReceiver<2> receiver;
    assert(receiver.Init(clock));
    ClockReceiver<> duplicate;
    assert(!duplicate.Init(clock));
    assert(!receiver.Init(clock));
    Capture straight, offset;
    const auto first = receiver.Subscribe({0, 6, 0}, Capture::Receive, &straight);
    auto second = receiver.Subscribe({0, 6, 2}, Capture::Receive, &offset);
    assert(first && second);
    assert(!receiver.Subscribe({}, Capture::Receive, &offset));
    clock.SetBpm(125);
    clock.Start();
    receiver.Poll(0);
    receiver.Poll(50000);
    assert(clock.MasterTick() == 10);
    assert(straight.steps == 1 && straight.events.back().steps.first == 6);
    assert(offset.steps == 2 && offset.events.back().steps.first == 2 &&
           offset.events.back().steps.last == 8);
    assert(receiver.Enable(first, false));
    receiver.Poll(100000);
    assert(straight.steps == 1 && offset.steps == 4);
    assert(receiver.Unsubscribe(second));
    second = receiver.Subscribe({CLK_EV::STOP, 0, 0}, Capture::Receive, &offset);
    assert(second);
    const auto stale = ClockSubscription{second.slot, second.generation - 1, second.owner};
    assert(!receiver.Enable(stale, true));
    assert(!receiver.Configure(second, {0, 4, 4}));
    clock.Stop();
    receiver.Poll(101000);
    assert(offset.stops == 1 && !clock.Running());

    MusicalClock other;
    ClockReceiver<> different;
    assert(different.Init(other));
    assert(!different.Unsubscribe(first));
    assert(!receiver.SetMode(static_cast<ClockAdvanceMode>(255)));
    assert(receiver.Unsubscribe(first));
    assert(!receiver.Unsubscribe(first));
    assert(!receiver.Subscribe({0, 0, 0}, Capture::Receive, &straight));
    assert(!receiver.Subscribe({}, nullptr));
}

static void ManualAndDiscontinuities()
{
    MusicalClock clock;
    ClockReceiver<> receiver;
    assert(receiver.Init(clock));
    assert(receiver.SetMode(ClockAdvanceMode::Manual));
    Capture capture;
    assert(receiver.Subscribe({CLK_EV::START | CLK_EV::STOP | CLK_EV::RESET | CLK_EV::SEEK, 6, 0},
                              Capture::Receive, &capture));
    assert(clock.SetSampleRate(48000));
    clock.SetBpm(125);
    clock.Start();
    receiver.Poll(500000);
    assert(clock.MasterTick() == 0 && !clock.Running());
    clock.AdvanceSamples(4800);
    assert(clock.MasterTick() == 20 && capture.steps == 3 && capture.starts == 1);
    assert(!capture.events.back().timestamp_valid && capture.events.back().frames == 4800);
    assert(capture.events.back().clock.sample_position == 4800);
    clock.Seek(96, 0.25);
    clock.AdvanceSamples(0);
    assert(capture.seeks == 1 && capture.steps == 3);
    assert(capture.events.back().clock.position_ticks == 96 &&
           capture.events.back().clock.fractional_tick == .25);
    clock.AdvanceSamples(4800);
    assert(capture.steps == 6);
    clock.Stop();
    clock.AdvanceSamples(48);
    const auto stopped = clock.MasterTick();
    clock.AdvanceSamples(4800);
    assert(clock.MasterTick() == stopped && capture.stops == 1);
    clock.Reset();
    clock.AdvanceSamples(0);
    assert(capture.steps == 7 && capture.events.back().steps.first == 0);
    const auto before = capture.events.size();
    assert(clock.Synchronize(24, 0xfffffff0u));
    assert(capture.events.size() == before + 1 && capture.steps == 11);
    assert(capture.events.back().timestamp_valid && capture.events.back().time_us == 0xfffffff0u);
    assert(!(capture.events.back().events & CLK_EV::RESET));
}

static void MidiAndSourceSelection()
{
    MusicalClock clock;
    midi::MidiClockDriver adapter(clock, midi::ClockMode::Pulse);
    adapter.SetStartOnClock(true);
    assert(Arm(adapter, {0, 1}));
    adapter.Deactivate();
    ClockReceiver<> receiver;
    assert(receiver.Init(clock));
    Capture capture;
    assert(receiver.Subscribe({CLK_EV::START | CLK_EV::STOP | CLOCK_EVENT::SOURCE_CHANGED, 6, 0},
                              Capture::Receive, &capture));
    assert(receiver.SelectSource(&adapter, 7));
    assert(receiver.Snapshot().source_id == 7 &&
           receiver.Snapshot().state == ClockTransportState::WaitingForClock);
    uint32_t now = 0xffff0000u;
    unsigned input_steps = 0;
    adapter.SetCallback([](void *context, const midi::ClockNotification &event)
                        { *static_cast<unsigned *>(context) += event.steps.count; },
                        &input_steps, 6);
    for (unsigned i = 0; i < 25; ++i)
    {
        now += 20833;
        assert(adapter.Process(midi::Event::System(midi::EventType::TimingClock, {0, 1}, now)));
        receiver.Poll(now);
    }
    assert(clock.MasterTick() == 96 && capture.steps == 16 && input_steps == 17);
    assert(capture.starts == 1);
    const auto activation_stops = capture.stops;
    assert(adapter.Process(midi::Event::System(midi::EventType::Stop, {0, 1}, ++now)));
    receiver.Poll(now);
    assert(capture.stops == activation_stops + 1);
    assert(receiver.SelectSource());
    assert(!adapter.Enabled());
    assert(!adapter.Process(midi::Event::System(midi::EventType::Start, {0, 1}, ++now)));
    assert(clock.MasterTick() == 96);
    clock.SetBpm(125);
    clock.Start();
    receiver.Poll(now);
    receiver.Poll(now + 50000);
    assert(clock.MasterTick() == 106);
    assert(receiver.SelectSource(&adapter, 7));
    assert(clock.MasterTick() == 106);
    assert(adapter.Process(midi::Event::System(midi::EventType::TimingClock, {0, 1}, now + 60000)));
    assert(clock.MasterTick() == 106);
    MusicalClock other;
    midi::MidiClockDriver wrong(other, midi::ClockMode::Pulse);
    assert(!receiver.SelectSource(&wrong));
    midi::MidiClockDriver unconfigured(clock, midi::ClockMode::Pulse);
    assert(!receiver.SelectSource(&unconfigured));
    assert(receiver.SelectedSource() == &adapter);
}

static void FollowerAndLifetime()
{
    MusicalClock clock;
    CvClockDriver follower(clock);
    follower.SetExtPpqn(1);
    follower.SetAutoStart(true);
    Capture capture;
    {
        ClockReceiver<> receiver;
        assert(receiver.Init(clock));
        assert(receiver.SelectSource(&follower, 1));
        assert(receiver.Subscribe({CLK_EV::QUARTER | CLK_EV::EXT_LOCK | CLK_EV::EXT_LOST, 0, 0},
                                  Capture::Receive, &capture));
        for (uint32_t now = 0; now <= 3600000; now += 1000)
        {
            if (now && now <= 2000000 && now % 500000 == 0)
                follower.Pulses().OnPulse(now);
            receiver.Poll(now);
        }
        assert(capture.locks == 1 && capture.losses == 1 && clock.Running());
        assert(capture.events.size() > 4);
    }
    assert(!follower.Enabled());
    ClockReceiver<> replacement;
    assert(replacement.Init(clock));
}

static void CallbackMutation()
{
    MusicalClock clock;
    ClockReceiver<> receiver;
    assert(receiver.Init(clock));
    struct Context
    {
        ClockReceiver<> *receiver;
        ClockSubscription handle;
        bool called = false;
    } context{&receiver, {}};
    context.handle = receiver.Subscribe(
        {CLK_EV::START, 0, 0},
        [](void *pointer, const ClockStreamEvent &)
        {
            auto &ctx = *static_cast<Context *>(pointer);
            ctx.called = true;
            assert(!ctx.receiver->Unsubscribe(ctx.handle));
            assert(!ctx.receiver->Enable(ctx.handle, false));
            assert(!ctx.receiver->Configure(ctx.handle, {}));
            assert(!ctx.receiver->SelectSource());
            assert(!ctx.receiver->SetMode(ClockAdvanceMode::Manual));
            assert(!ctx.receiver->Subscribe({}, Capture::Receive));
        },
        &context);
    clock.SetBpm(120);
    clock.Start();
    receiver.Poll(0);
    assert(context.called);
}

static void SourceReentry()
{
    MusicalClock clock;
    ClockReceiver<> receiver;
    struct Source : ClockSource
    {
        Source(MusicalClock &clock_input, ClockReceiver<> &receiver_input)
            : timeline(clock_input), receiver(receiver_input)
        {
        }
        MusicalClock &timeline;
        ClockReceiver<> &receiver;
        unsigned polls = 0;
        MusicalClock &Clock() const override { return timeline; }
        void Activate() override
        {
            assert(!receiver.SelectSource());
            receiver.Poll(0);
        }
        void Deactivate() override {}
        void Poll(uint32_t now) override
        {
            ++polls;
            timeline.Tick(now);
        }
    } source(clock, receiver);
    assert(receiver.Init(clock));
    assert(receiver.SelectSource(&source, 3));
    assert(source.polls == 0 && receiver.SelectedSource() == &source);
    receiver.Poll(0);
    assert(source.polls == 1);
    assert(receiver.SelectSource());
}

static void CvAndDirectDrivers()
{
    MusicalClock clock;
    CvClockDriver cv(clock, 1);
    CvClockDriver invalid(clock, kMaxCvEdgeChannels);
    ClockReceiver<> receiver;
    assert(receiver.Init(clock));
    assert(!receiver.SelectSource(&invalid));
    cv.SetExtPpqn(24);
    cv.SetAutoStart(true);
    assert(receiver.SelectSource(&cv, 1));
    float inputs[2] = {0.5f, 0.5f};
    assert(!cv.Process(nullptr, 2, 0));
    assert(!cv.Process(inputs, 1, 0));
    for (uint32_t ms = 0; ms < 1000; ++ms)
    {
        inputs[1] = ms % 20 < 5 ? 0.75f : 0.5f;
        assert(cv.Process(inputs, 2, ms * 1000));
        receiver.Poll(ms * 1000);
    }
    assert(cv.Locked() && clock.Running());
    assert(std::fabs(cv.Bpm() - 125.f) < 0.01f);
    assert(receiver.SelectSource());
    assert(!cv.Enabled() && !cv.Process(inputs, 2, 1000000));

    // A direct tempo/phase backend can override service without pulse intake.
    struct DirectDriver : ClockDriver
    {
        explicit DirectDriver(MusicalClock& timeline) : ClockDriver(timeline) {}
        void OnActivate() override { clock_.SetBpm(120); clock_.Start(); }
        void OnDeactivate() override { clock_.Stop(); }
        void OnPoll(uint32_t now) override { clock_.Tick(now); }
        bool SetPosition(uint64_t ticks, uint32_t now)
        {
            return clock_.Synchronize(ticks, now);
        }
    } direct(clock);
    assert(receiver.SelectSource(&direct, 2));
    direct.Poll(1000000);
    assert(direct.SetPosition(clock.MasterTick() + 24, 1000000));
    const auto position = clock.MasterTick();
    receiver.Poll(1050000);
    assert(clock.MasterTick() > position && direct.Enabled());
    assert(receiver.SelectSource());
}

static void SourceOwnershipRegressions()
{
    MusicalClock clock;
    CvClockDriver cv(clock);
    midi::MidiClockDriver midi(clock);
    ClockReceiver<> receiver;
    assert(receiver.Init(clock));
    assert(receiver.SelectSource(&cv, 1));
    clock.Start();
    receiver.Poll(0);
    assert(clock.Running() && clock.IsSteered());

    // Preparing a different input must not touch the selected source's timeline.
    assert(midi.ConfigureSource({0, 1}));
    assert(!midi.Enabled() && clock.Running() && clock.IsSteered());
    Capture stop;
    assert(receiver.Subscribe({CLK_EV::STOP, 0, 0}, Capture::Receive, &stop));
    assert(receiver.SelectSource(&midi, 2));
    assert(stop.stops == 1 && !clock.Running() && clock.IsSteered());
    const auto rate = clock.TicksPerUs();
    clock.SetBpm(70);
    assert(clock.TicksPerUs() == rate);

    ClockDriver& base = midi;
    base.Deactivate();
    assert(!base.Enabled() && !midi.Enabled());
    assert(!midi.Process(midi::Event::System(midi::EventType::Start, {0, 1}, 1000)));
    assert(receiver.SelectSource());
}

static void LifecycleCompatibilityAliases()
{
    MusicalClock clock;
    CvClockDriver cv(clock);
    // Legacy aliases must still initialize and retire a driver through its base.
    ClockDriver& cv_base = cv;
    cv_base.Enable();
    float voltage = 0.5f;
    for (uint32_t ms = 0; ms < 100; ++ms)
    {
        voltage = ms % 20 < 5 ? 0.75f : 0.5f;
        assert(cv.Process(&voltage, 1, ms * 1000));
        cv_base.Poll(ms * 1000);
    }
    assert(cv.Locked());
    cv_base.Disable();
    assert(!cv_base.Enabled() && !clock.IsSteered());
}

static void BatchingAndGateConfiguration()
{
    MusicalClock clock;
    std::vector<ClockUpdate> updates;
    assert(clock.Observe([](void* p, const ClockUpdate& e)
        { static_cast<std::vector<ClockUpdate>*>(p)->push_back(e); }, &updates));
    midi::MidiClockDriver midi(clock);
    assert(Arm(midi, {0, 1}));
    updates.clear();
    midi.Poll(0);
    assert(updates.size() == 1); // One owning poll, not three internal notifications.
    midi.Deactivate();
    midi::MidiClockDriver pulse(clock, midi::ClockMode::Pulse);
    assert(Arm(pulse, {0, 1}));
    updates.clear();
    pulse.Poll(1000);
    assert(updates.size() == 1);
    pulse.Deactivate();
    clock.RemoveObserver(&updates);
    ClockReceiver<> receiver;
    assert(receiver.Init(clock));
    Capture capture;
    assert(receiver.Subscribe({CLK_EV::RESET | CLK_EV::SEEK, 6, 0}, Capture::Receive, &capture));
    clock.SetBpm(125);
    clock.Start();
    clock.Tick(0);
    {
        MusicalClock::Batch batch(clock);
        clock.Tick(50000); // 10 ticks, one boundary before the rewind.
        clock.Seek(2);
        clock.CommitTransport();
        assert(clock.Synchronize(8, 50000)); // One boundary after it.
    }
    assert(capture.steps == 2 && capture.seeks == 1);
    assert(clock.MasterTick() == 8);
    // Commit must leave the time epoch intact: the next Tick advances normally.
    clock.Tick(100000);
    assert(clock.MasterTick() == 18);
    clock.CommitTransport();
    clock.Tick(150000);
    assert(clock.MasterTick() == 28); // No-op commit does not reset time integration.

    MusicalClock gate_clock;
    CvClockDriver gate(gate_clock, 0, {0.1f, 0.2f, 0});
    gate.Activate();
    for (uint32_t ms = 0; ms < 100; ++ms)
    {
        float v = ms % 20 < 5 ? 0.3f : 0.f;
        gate.Process(&v, 1, ms * 1000);
        gate.Poll(ms * 1000);
    }
    assert(gate.Locked() && gate.Synchronization() == ClockSyncState::Tracking);
    gate.Poll(200000);
    assert(gate.Synchronization() == ClockSyncState::Lost);
    gate.Deactivate();
    assert(gate.Synchronization() == ClockSyncState::Inactive);
}

struct ClockTestPort
{
    midi::SourceId source{0, 1};
    std::vector<midi::Event> events;
    midi::SourceId Source() const { return source; }
    template <class Sink> void Poll(TickTimebase::Sample, Sink&& sink)
    {
        for (const auto& event : events) assert(sink(event));
        events.clear();
    }
};

static void OptionalBindingAndPolling()
{
    MusicalClock clock;
    CvClockDriver cv(clock);
    midi::MidiClockDriver midi(clock);
    ClockTestPort port;
    ClockReceiver<1> receiver;
    midi::ClockBinding<ClockTestPort, 1> input(port, midi, &receiver);
    assert(receiver.Init(clock) && input.Prepare());
    assert(receiver.SelectSource(&cv, 1));
    clock.Start();
    receiver.Poll(0);
    port.source.session = 2;
    port.events = {midi::Event::System(midi::EventType::Start, port.source, 1000)};
    input.Poll({1000, 1000, 1000000, 0});
    assert(clock.Running() && !midi.Enabled()); // Inactive rebind cannot steal CV.
    assert(midi.ConfiguredSource() == port.source);
    assert(receiver.SelectSource(&midi, 2));
    assert(midi.Source() == port.source && clock.IsSteered());

    PollServices<2> services;
    assert(services.Attach(receiver) && services.Attach(input)); // Attach order irrelevant.
    assert(!services.Attach(input));
    struct Extra : PollService { void Service(const PollContext&) override {} } extra;
    assert(!services.Attach(extra));
    const auto revision = receiver.Snapshot().source_revision;
    port.source.session = 3;
    port.events = {midi::Event::System(midi::EventType::Start, {0, 2}, 2000),
                   midi::Event::System(midi::EventType::Start, port.source, 2000),
                   midi::Event::System(midi::EventType::TimingClock, port.source, 2000)};
    const PollContext now{{2000, 2000, 1000000, 0}, 7654321};
    assert(services.Poll(now, PollPhase::Input));
    assert(services.Poll(now, PollPhase::Clock));
    assert(input.Healthy() && clock.Running() && clock.IsSteered());
    assert(receiver.Snapshot().source_revision == revision + 1);
    assert(midi.Source() == port.source);
    assert(services.Detach(input) && !services.Detach(input));
    assert(!services.Poll({}, PollPhase::Input));

    struct Guarded : HostService
    {
        PollServices<2>& services;
        uint32_t milliseconds = 0;
        explicit Guarded(PollServices<2>& owner) : services(owner) {}
        void Poll(uint32_t time_ms) override
        {
            milliseconds = time_ms;
            assert(!services.Detach(*this));
            assert(!services.Poll({{1, 1, 1000000, 0}, 0}, PollPhase::Clock));
        }
    } guarded(services);
    assert(services.Attach(guarded));
    assert(services.Poll(now, PollPhase::Input));
    assert(guarded.milliseconds == 7654321); // Explicit units, no us/ms confusion.
    assert(services.Detach(guarded));

    MusicalClock direct_clock;
    midi::MidiClockDriver direct(direct_clock);
    midi::ClockBinding<ClockTestPort> manual_input(port, direct);
    assert(manual_input.Prepare());
    direct.Activate();
    port.events = {midi::Event::System(midi::EventType::Start, port.source, 3000),
                   midi::Event::System(midi::EventType::TimingClock, port.source, 3000)};
    manual_input.Poll({3000, 3000, 1000000, 0});
    direct.Poll(3000);
    assert(direct_clock.Running() && direct_clock.IsSteered());
    direct.Deactivate();
}

static void ConfigurableCvLoss()
{
    MusicalClock clock;
    CvClockDriver cv(clock, 0, {0.1f, 0.2f, 0u}, 100000u);
    assert(cv.Ready() && cv.LossTimeoutUs() == 100000u);
    cv.SetAutoStart(true);
    cv.Activate();
    const float high[] = {1.f}, low[] = {0.f};
    uint32_t last = 0;
    for (unsigned pulse = 0; pulse < 4; ++pulse) {
        last = 1000 + pulse * 20833;
        assert(cv.Process(high, 1, last)); cv.Poll(last);
        assert(cv.Process(low, 1, last + 1000)); cv.Poll(last + 1000);
    }
    assert(cv.Synchronization() == ClockSyncState::Tracking);
    cv.Poll(last + 99999);
    assert(cv.Synchronization() == ClockSyncState::Tracking);
    cv.Poll(last + 100000);
    assert(cv.Synchronization() == ClockSyncState::Lost);
    assert(!cv.SetLossTimeoutUs(kClockMaxLossTimeoutUs + 1u));
    assert(cv.LossTimeoutUs() == 100000u);
    cv.Deactivate();
    CvClockDriver invalid(clock, 0, {0.1f, 0.2f, 0u}, kClockMaxLossTimeoutUs + 1u);
    assert(!invalid.Ready());
    invalid.Activate();
    assert(!invalid.Enabled());
    assert(invalid.SetLossTimeoutUs(0) && invalid.Ready());
}

static void PendingCommandsAtSourceChange()
{
    for (const auto mode : {midi::ClockMode::Follow, midi::ClockMode::Pulse})
        for (const auto command : {midi::EventType::Start, midi::EventType::Continue,
                                   midi::EventType::SongPosition})
            for (unsigned action = 0; action < 3; ++action) {
                MusicalClock clock;
                clock.Seek(96, .5);
                clock.CommitTransport();
                midi::MidiClockDriver midi(clock, mode);
                midi.SetSongPositionEnabled(true);
                CvClockDriver cv(clock);
                ClockReceiver<1> receiver;
                assert(receiver.Init(clock) && midi.ConfigureSource({0, 1}));
                assert(receiver.SelectSource(&midi, 1));
                Capture changes;
                assert(receiver.Subscribe({CLOCK_EVENT::SOURCE_CHANGED, 0, 0}, Capture::Receive, &changes));
                assert(midi.Process(midi::Event::System(command, {0, 1}, 1000, command == midi::EventType::SongPosition ? 17 : 0)));
                const auto before = receiver.Snapshot();
                changes.events.clear();
                if (action == 0) assert(receiver.SelectSource(&cv, 2));
                else if (action == 1) assert(receiver.SelectSource());
                else {
                    assert(midi.ConfigureSource({0, 2}));
                    assert(receiver.RefreshSource());
                }
                const auto after = receiver.Snapshot();
                assert(after.position_ticks == before.position_ticks);
                assert(after.fractional_tick == before.fractional_tick);
                assert(after.position_revision == before.position_revision);
                assert(after.source_revision == before.source_revision + 1);
                assert(changes.events.size() == 1);
                assert(!midi.Process(midi::Event::System(midi::EventType::Start, {0, 1}, 2000)));
                assert(!midi.Process(midi::Event::System(midi::EventType::SongPosition, {0, 1}, 2000, 63)));
                assert(changes.events.size() == 1);
                assert(clock.MasterTick() == after.position_ticks);
                if (action != 2) {
                    assert(midi.ConfigureSource({0, 2}));
                    assert(receiver.SelectSource(&midi, 1));
                }
                assert(midi.Process(midi::Event::System(midi::EventType::TimingClock, {0, 2}, 3000)));
                receiver.Poll(3000);
                assert(!clock.Running()); // Retired armed Start/Continue cannot restart it.
                assert(midi.Process(midi::Event::System(midi::EventType::Start, {0, 2}, 4000)));
                assert(midi.Process(midi::Event::System(midi::EventType::TimingClock, {0, 2}, 5000)));
                assert(clock.Running() && clock.MasterTick() == 0);
            }
}

static void PendingCommandsWithoutSourceChange()
{
    for (const bool invalid : {false, true}) {
        MusicalClock clock, other_clock;
        midi::MidiClockDriver midi(clock);
        CvClockDriver other(other_clock);
        ClockReceiver<1> receiver;
        assert(receiver.Init(clock) && midi.ConfigureSource({0, 1}));
        assert(receiver.SelectSource(&midi, 1));
        midi.SetSongPositionEnabled(true);
        assert(midi.Process(midi::Event::System(midi::EventType::SongPosition, {0, 1}, 1000, 17)));
        const auto before = receiver.Snapshot();
        if (invalid) assert(!receiver.SelectSource(&other, 2));
        else assert(receiver.SelectSource(&midi, 1));
        assert(receiver.Snapshot().source_revision == before.source_revision);
        assert(receiver.Snapshot().position_ticks == before.position_ticks);
        receiver.Poll(1000);
        assert(clock.MasterTick() == 17 * (clock.Ppqn() / 4));
        assert(clock.PositionRevision() == before.position_revision + 1);
    }
}

static void PendingTimelineOwnership()
{
    for (const bool running : {false, true})
        for (const bool seek : {false, true}) {
            MusicalClock clock;
            clock.SetTicksPerUs(.001);
            clock.Seek(96, .5);
            if (running) clock.Start();
            clock.ApplyTransport(1000);
            ClockReceiver<1> receiver;
            assert(receiver.Init(clock));
            Capture capture;
            assert(receiver.Subscribe({~uint32_t{0}, 0, 0}, Capture::Receive, &capture));
            const auto revision = clock.PositionRevision();
            if (running) clock.Stop();
            else clock.Start();
            if (seek) clock.Seek(999);
            else clock.Reset();
            clock.OrPendingEvent(CLK_EV::EXT_LOST);
            assert(receiver.SelectSource(nullptr, 1));
            assert(clock.Running() == running);
            assert(clock.MasterTick() == 96 && clock.FracTick() == .5);
            assert(clock.PositionRevision() == revision && clock.LastTickUs() == 1000);
            assert(clock.TicksPerUs() == .001);
            assert(capture.events.size() == 1);
            assert(capture.events.front().events == CLOCK_EVENT::SOURCE_CHANGED);
            receiver.Poll(2000);
            assert(clock.MasterTick() == (running ? 97u : 96u) && clock.FracTick() == .5);
        }
}

static void LiveCvLossSettings()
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
    for (const auto& change : changes) {
        MusicalClock clock;
        CvClockDriver cv(clock, 0, {0.1f, 0.2f, 0}, change.initial);
        cv.SetAutoStart(true);
        cv.Activate();
        const float high = 1, low = 0;
        uint32_t now = 0xffff0000u;
        for (unsigned pulse = 0; pulse < 24; ++pulse) {
            now += 20833;
            assert(cv.Process(&high, 1, now)); cv.Poll(now);
            assert(cv.Process(&low, 1, now + 1000)); cv.Poll(now + 1000);
        }
        assert(cv.Locked());
        cv.Poll(now + change.elapsed);
        assert(cv.Locked());
        const double position = clock.MasterTick() + clock.FracTick();
        assert(cv.SetLossTimeoutUs(change.replacement));
        assert(cv.Locked()); // Configuration alone does not service the timeline.
        assert(clock.MasterTick() + clock.FracTick() == position);
        const auto expiry = change.expiry < change.elapsed ? change.elapsed : change.expiry;
        if (change.expiry > change.elapsed) {
            cv.Poll(now + expiry - 1);
            assert(cv.Synchronization() == ClockSyncState::Tracking);
        }
        cv.Poll(now + expiry);
        assert(cv.Synchronization() == ClockSyncState::Lost);
        cv.Poll(now + expiry + 1);
        assert(!(clock.Events() & CLK_EV::EXT_LOST));
        cv.Deactivate();
    }
    for (const auto policy : {ClockLossPolicy::Freewheel, ClockLossPolicy::Freeze, ClockLossPolicy::Stop}) {
        MusicalClock clock;
        CvClockDriver cv(clock, 0, {0.1f, 0.2f, 0}, 100000u);
        cv.SetAutoStart(true);
        cv.Activate();
        const float high = 1, low = 0;
        for (uint32_t pulse = 0; pulse < 24; ++pulse) {
            const auto stamp = 1000 + pulse * 20833;
            assert(cv.Process(&high, 1, stamp)); cv.Poll(stamp);
            assert(cv.Process(&low, 1, stamp + 1000)); cv.Poll(stamp + 1000);
        }
        const auto last = 1000 + 23 * 20833;
        cv.Poll(last + 99999);
        cv.SetLossPolicy(policy);
        assert(clock.Running());
        cv.Poll(last + 100000);
        assert(cv.Synchronization() == ClockSyncState::Lost);
        assert(clock.Running() == (policy != ClockLossPolicy::Stop));
        const double position = clock.MasterTick() + clock.FracTick();
        cv.Poll(last + 101000);
        const double after = clock.MasterTick() + clock.FracTick();
        if (policy == ClockLossPolicy::Freewheel) assert(after > position);
        else assert(after == position);
        cv.Deactivate();
    }
}

int main()
{
    PendingCommandsAtSourceChange();
    PendingCommandsWithoutSourceChange();
    PendingTimelineOwnership();
    LiveCvLossSettings();
    PositionCycleBoundaries();
    CyclicCrossings();
    CycleCallbackOrdering();
    Crossings();
    AutomaticAndSubscriptions();
    ManualAndDiscontinuities();
    MidiAndSourceSelection();
    FollowerAndLifetime();
    CallbackMutation();
    SourceReentry();
    CvAndDirectDrivers();
    SourceOwnershipRegressions();
    LifecycleCompatibilityAliases();
    BatchingAndGateConfiguration();
    OptionalBindingAndPolling();
    ConfigurableCvLoss();
}
