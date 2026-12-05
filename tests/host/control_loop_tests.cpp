/**
 * @file tests/host/control_loop_tests.cpp
 * @brief Host tests of the production ControlLoop implementation.
 */

#include "control_loop_tests.h"

#include <cstdio>
#include <vector>
#include "alchemy/control/clock_receiver.h"
#include "alchemy/control/clock_driver.h"
#include "alchemy/hw/alchemy_lab.h"
#include "alchemy/surface/control_loop.h"
#include "alchemy/surface/settings.h"

using namespace alchemy;

namespace {

int checks = 0, failures = 0;
#define CHECK(condition) do { ++checks; if (!(condition)) { ++failures; \
    std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #condition); } } while (0)

struct HostTime
{
    uint32_t tick = daisy::System::TickForUnitTest();
    uint32_t now = daisy::System::NowForUnitTest();
    bool advance = daisy::System::AdvanceDelayForUnitTest();
    HostTime()
    {
        daisy::System::TickForUnitTest() = 0xfffffc18u;
        daisy::System::NowForUnitTest() = 7654321u;
        daisy::System::AdvanceDelayForUnitTest() = true;
    }
    ~HostTime()
    {
        daisy::System::TickForUnitTest() = tick;
        daisy::System::NowForUnitTest() = now;
        daisy::System::AdvanceDelayForUnitTest() = advance;
    }
};

struct Strip : ILedStrip
{
    unsigned frames = 0;
    void SetPixel(uint16_t, uint8_t, uint8_t, uint8_t) override {}
    void Clear() override {}
    void Show() override { ++frames; }
    bool Busy() const override { return false; }
    uint16_t NumLeds() const override { return kLedTotal; }
};

struct Button : IButton
{
    bool pressed = false;
    bool Pressed() const override { return pressed; }
    bool RisingEdge() override { return false; }
    bool FallingEdge() override { return false; }
    float TimeHeldMs() const override { return 0; }
};

struct LoopState
{
    ControlLoop* loop = nullptr;
    ClockDriver* driver = nullptr;
    unsigned input = 0, hook = 0, serviced = 0, polls = 0, frames = 0;
    bool manual = false;
    std::vector<char> order;
};

LoopState* current = nullptr;

void OnPoll(uint32_t milliseconds)
{
    auto& state = *current;
    CHECK(milliseconds == daisy::System::GetNow());
    state.hook = state.input;
    state.order.push_back('H');
    if (state.manual) state.driver->Poll(state.loop->PollTimeUs());
}

void OnFrame() { ++current->frames; }

struct Driver : ClockDriver
{
    LoopState& state;
    Driver(MusicalClock& clock, LoopState& input) : ClockDriver(clock), state(input) {}
    void OnActivate() override {}
    void OnDeactivate() override {}
    void OnPoll(uint32_t now_us) override
    {
        CHECK(state.serviced != state.input);
        CHECK(state.hook == state.input);
        CHECK(now_us == state.loop->PollTimestamp().time_us);
        state.serviced = state.input;
        ++state.polls;
        state.order.push_back('C');
        clock_.Tick(now_us);
    }
};

struct Host : HostService
{
    LoopState& state;
    MusicalClock& clock;
    unsigned attaches = 0;
    Host(LoopState& input, MusicalClock& timeline) : state(input), clock(timeline) {}
    void OnAttach(ControlLoop& loop) override { CHECK(&loop == state.loop); ++attaches; }
    void Poll(uint32_t milliseconds) override
    {
        CHECK(milliseconds == daisy::System::GetNow());
        CHECK(milliseconds != state.loop->PollTimeUs() / 1000u);
        ++state.input;
        state.order.push_back('I');
        if (state.input == 1) clock.Start();
    }
};

void SequencingAndOwnership()
{
    HostTime time;
    AlchemyLab hardware;
    Strip strip;
    hardware.leds.Init(strip, hardware.Layout());
    MusicalClock clock;
    LoopState state;
    Driver driver(clock, state);
    ClockReceiver<1> receiver;
    ControlLoop loop(hardware, 4, 1);
    Host host(state, clock);
    Button b2, b3;
    Settings settings(b2, b3, 1);
    state.loop = &loop;
    state.driver = &driver;
    current = &state;
    CHECK(receiver.Init(clock) && receiver.SelectSource(&driver, 1));
    clock.SetTicksPerUs(1);

    // Register Clock first: phase, not registration order, determines service.
    CHECK(loop.AttachService(receiver));
    loop.Use(host).Use(settings).OnPoll(OnPoll).OnFrame(OnFrame);
    CHECK(host.attaches == 1);
    CHECK(!loop.AttachService(host) && host.attaches == 1);
    loop.Tick();
    CHECK(state.input == 4 && state.polls == 4 && state.frames == 1);
    CHECK(clock.MasterTick() == 3000 && loop.PollTimeUs() == 3000);
    CHECK(state.order.size() == 12);
    for (unsigned i = 0; i < 4 && state.order.size() == 12; ++i) {
        CHECK(state.order[i * 3] == 'I');
        CHECK(state.order[i * 3 + 1] == 'H');
        CHECK(state.order[i * 3 + 2] == 'C');
    }

    b2.pressed = b3.pressed = true;
    loop.Tick();
    CHECK(settings.IsActive() && state.polls == 8 && state.frames == 1);
    CHECK(clock.MasterTick() == 7000);

    CHECK(receiver.SetMode(ClockAdvanceMode::Manual));
    loop.Tick();
    CHECK(state.input == 12 && state.polls == 8 && clock.MasterTick() == 7000);
    state.manual = true;
    loop.Tick();
    CHECK(state.polls == 12 && clock.MasterTick() == 15000);
    state.manual = false;
    CHECK(receiver.SetMode(ClockAdvanceMode::Automatic));
    loop.Tick();
    CHECK(state.polls == 16 && clock.MasterTick() == 19000);
    CHECK(state.frames == 1); // Settings gates frames, never clock service.
    CHECK(loop.DetachService(host) && loop.DetachService(receiver));
    current = nullptr;
}

} // namespace

void RunControlLoopTests(int& total_checks, int& total_failures)
{
    checks = failures = 0;
    SequencingAndOwnership();
    total_checks += checks;
    total_failures += failures;
}
