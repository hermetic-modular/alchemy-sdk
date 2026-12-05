/**
 * clock_sync.cpp — gate input, pulse synchronization, and beat LEDs.
 *
 * Patch a 0–5 V, 24 PPQN clock into J3 on Alchemy Lab V2 (CV-1 on V1).
 * At 128 BPM, the source must send 51.2 pulses per second. Both high and
 * low must exceed the foreground's 1 ms polling interval.
 *
 * B1: green input activity, held for 100 ms so fast pulses stay visible.
 * B2: amber while acquiring, green when locked, red after clock loss.
 * B3: cyan quarter-note flashes, including while freewheeling after loss.
 * Input restoration reacquires the clock. No audio, USB, or knob controls.
 *
 * J3 -> CvGate -> PulseSynchronizer -> MusicalClock -> LED feedback.
 * Compare clock_cv: CvClockDriver composes these same clock primitives.
 */

#include "alchemy/hw/alchemy_lab.h"
#include "alchemy/control/cv_edge.h"
#include "alchemy/control/pulse_synchronizer.h"
#include "alchemy/surface/control_loop.h"

using namespace alchemy;

static constexpr uint8_t kInputButton = 0u;
static constexpr uint8_t kStatusButton = 1u;
static constexpr uint8_t kBeatButton = 2u;
static constexpr LedPanel::Rgb kBeatColor = {0x00, 0x80, 0xC0};
static constexpr LedPanel::Rgb kAcquiringColor = {0x80, 0x40, 0x00};
static constexpr LedPanel::Rgb kTrackingColor = {0x00, 0x80, 0x00};
static constexpr LedPanel::Rgb kLostColor = {0x80, 0x00, 0x00};

static constexpr uint8_t kClockCvChannel = 0u;
static constexpr uint32_t kExternalPpqn = kClockExtPpqnDefault;
static constexpr uint32_t kInputHoldUs = 100000u;
static constexpr uint32_t kBeatFlashUs = 50000u;
static_assert(kExternalPpqn > 0u && kClockPpqnInternal % kExternalPpqn == 0u,
              "External PPQN must divide the internal clock resolution");

static AlchemyLab hw;
static MusicalClock timeline;
static CvGate input_gate;
static PulseSynchronizer pulses(timeline);
static ControlLoop loop(hw);

static bool have_input = false;
static uint32_t input_time_us = 0u;
static bool beat_flash = false;
static uint32_t beat_time_us = 0u;

static void OnPoll(uint32_t /*t_ms*/)
{
    const uint32_t now_us = loop.PollTimeUs();

    // One gate detector feeds both the visible input activity and the clock.
    input_gate.Tick(loop.Cv(), loop.NumCv(), now_us);
    if (input_gate.JustRose(kClockCvChannel))
    {
        have_input = true;
        input_time_us = input_gate.LastRiseUs(kClockCvChannel);
        pulses.OnPulse(input_time_us);
    }

    // Explicit low-level ownership: synchronize, then advance exactly once.
    // CvClockDriver performs this sequence when used instead of primitives.
    pulses.Update(now_us);
    timeline.Tick(now_us);
    if (!timeline.Running())
        beat_flash = false;
    else if (timeline.Events() & CLK_EV::QUARTER)
    {
        beat_time_us = now_us;
        beat_flash = true;
    }
}

static void OnRender(uint32_t /*t_ms*/)
{
    const uint32_t now_us = loop.PollTimeUs();
    if (have_input && now_us - input_time_us < kInputHoldUs)
        hw.leds.SetButtonPair(kInputButton, kTrackingColor);

    LedPanel::Rgb status = kAcquiringColor;
    if (pulses.Locked())
        status = kTrackingColor;
    else if (pulses.Lost())
        status = kLostColor;
    hw.leds.SetButtonPair(kStatusButton, status);

    if (beat_flash && now_us - beat_time_us >= kBeatFlashUs)
        beat_flash = false;
    if (beat_flash)
        hw.leds.SetButtonPair(kBeatButton, kBeatColor);
}

int main()
{
    hw.Init();
#if defined(ALCHEMY_BOARD_V2)
    hw.j3.DisableCvOutput();
#endif
    input_gate.Init(kClockCvChannel + 1u);
    pulses.SetLossPolicy(ClockLossPolicy::Freewheel);
    pulses.SetAutoStart(true);
    pulses.Enable(kExternalPpqn);

    // ControlLoop supplies one input timestamp epoch and clears LEDs per frame.
    // No receiver owns this timeline, so OnPoll supplies its manual service.
    loop.OnPoll(OnPoll).OnRender(OnRender);
    for (;;) loop.Tick();
}
