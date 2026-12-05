/**
 * clock_cv.cpp — a CV gate clock using the existing clock primitives.
 *
 * Patch a 0–5 V clock into J3 (CV input index 0 on V2). Set its resolution
 * to kExternalPpqn below: 24 pulses per quarter note by default.
 * B1 flashes cyan on quarter notes; B2 is green when locked, amber otherwise.
 * Playback starts on lock, stops on loss, and resumes when the clock re-locks.
 *
 * J3 -> CvClockDriver (CvGate + ClockDriver) -> MusicalClock -> polled events.
 * No MIDI, ClockReceiver, subscriptions, or audio processing are needed.
 * clock_sync exposes the lower-level primitives and input/freewheel LEDs.
 */

#include "alchemy/hw/alchemy_lab.h"
#include "alchemy/control/cv_clock.h"
#include "alchemy/surface/control_loop.h"

using namespace alchemy;

static constexpr uint8_t kBeatButton = 0u;
static constexpr uint8_t kStatusButton = 1u;
static constexpr LedPanel::Rgb kBeatColor = {0x00, 0x80, 0xC0};
static constexpr LedPanel::Rgb kAcquiringColor = {0x80, 0x40, 0x00};
static constexpr LedPanel::Rgb kTrackingColor = {0x00, 0x80, 0x00};

static constexpr uint8_t kClockCvChannel = 0u;  // V2 J3, not an audio trigger jack.
static constexpr uint32_t kExternalPpqn = kClockExtPpqnDefault;  // Match the external generator.
static constexpr uint32_t kBeatFlashUs = 50000u;
static_assert(kExternalPpqn > 0u && kClockPpqnInternal % kExternalPpqn == 0u,
              "External PPQN must divide the internal clock resolution");

static AlchemyLab      hw;
static MusicalClock    timeline;
static CvClockDriver  driver(timeline, kClockCvChannel);
static ControlLoop     loop(hw);

static uint32_t beat_time_us = 0;
static bool beat_flash = false;

static void OnPoll(uint32_t /*t_ms*/)
{
    const uint32_t now_us = loop.PollTimeUs();

    /* CvGate releases when the gate returns to 0 V. CvEdge's bipolar defaults
     * require a negative return and are unsuitable for a 0–5 V gate clock.
     * Input levels are polled at 1 ms: high and low must each exceed that
     * interval to be detected reliably. Both pulses and Tick share this epoch. */
    driver.Process(loop.Cv(), loop.NumCv(), now_us);

    // Explicit baseline service: the selected driver updates and ticks once.
    driver.Poll(now_us);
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
    if (beat_flash && loop.PollTimeUs() - beat_time_us >= kBeatFlashUs)
        beat_flash = false;
    if (beat_flash)
        hw.leds.SetButtonPair(kBeatButton, kBeatColor);
    const LedPanel::Rgb color = driver.Locked()
        ? kTrackingColor : kAcquiringColor;
    hw.leds.SetButtonPair(kStatusButton, color);
}

int main()
{
    hw.Init();
    hw.j3.DisableCvOutput();  // Keep the patched clock jack in input mode.
    driver.SetLossPolicy(ClockLossPolicy::Stop);
    driver.SetAutoStart(true);
    driver.SetExtPpqn(kExternalPpqn);
    driver.Activate();

    // One foreground owner. A receiver-based example would own service instead.
    loop.OnPoll(OnPoll).OnRender(OnRender);
    for (;;) loop.Tick();
}
