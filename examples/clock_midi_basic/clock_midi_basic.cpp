/**
 * clock_midi_basic.cpp — existing MIDI clock primitives, serviced directly.
 *
 * Connect the V2 panel USB-C to a MIDI host sending clock and transport.
 * B1 flashes cyan on quarter notes. B2 is green while running, amber while
 * waiting for clock, and red while stopped. B1 and B2 red means init failed.
 *
 * USB MIDI -> MidiClockDriver (ClockDriver) -> MusicalClock -> polled events.
 * There is no ClockReceiver, clock subscription, or audio processing.
 * Compare clock_midi for automatic receiver service with one listener.
 */

#include "alchemy/hw/alchemy_lab.h"
#include "alchemy/midi/midi_clock_driver.h"
#include "alchemy/midi/usb_transport.h"
#include "alchemy/surface/control_loop.h"

using namespace alchemy;

static constexpr uint8_t kBeatButton = 0u;
static constexpr uint8_t kTransportButton = 1u;
static constexpr LedPanel::Rgb kBeatColor = {0x00, 0x80, 0xC0};
static constexpr LedPanel::Rgb kWaitingColor = {0x80, 0x40, 0x00};
static constexpr LedPanel::Rgb kRunningColor = {0x00, 0x80, 0x00};
static constexpr LedPanel::Rgb kStoppedColor = {0x80, 0x00, 0x00};
static constexpr uint32_t kInitFailureDelayMs = 100u;

static constexpr uint32_t kBeatFlashUs = 50000u;

static AlchemyLab          hw;
static MusicalClock        timeline;
static midi::MidiClockDriver  midi_clock(timeline);
static midi::DaisyUsbPort<> midi_port;
static ControlLoop         loop(hw);

static uint32_t beat_time_us = 0;
static bool beat_flash = false;

/* The caller owns the sequence: drain input, service the driver, consume
 * timeline events. Call the driver even when no MIDI arrived this poll. */
static void OnPoll(uint32_t /*t_ms*/)
{
    const auto now = loop.PollTimestamp();
    midi_port.Poll(now, [now](const midi::Event& event)
    {
        // USB recovery creates a new session after retiring the old one.
        if (event.source != midi_clock.Source()
            && !midi_clock.ConfigureSource(event.source))
            return false;
        midi_clock.Activate();
        midi_clock.Process(event, now.time_us);
        return true;  // Ignore notes/CCs without reporting an input fault.
    });

    // The driver updates its pulse synchronizer and timeline. Do not tick either again.
    midi_clock.Poll(now.time_us);
    if (!timeline.Running())
        beat_flash = false;
    else if (timeline.Events() & CLK_EV::QUARTER)
    {
        beat_time_us = now.time_us;
        beat_flash = true;
    }
}

static void OnRender(uint32_t /*t_ms*/)
{
    if (beat_flash && loop.PollTimeUs() - beat_time_us >= kBeatFlashUs)
        beat_flash = false;
    if (beat_flash)
        hw.leds.SetButtonPair(kBeatButton, kBeatColor);

    LedPanel::Rgb color = kStoppedColor;
    if (midi_clock.State() == ClockTransportState::Running)
        color = kRunningColor;
    else if (midi_clock.State() == ClockTransportState::WaitingForClock)
        color = kWaitingColor;
    hw.leds.SetButtonPair(kTransportButton, color);
}

int main()
{
    hw.Init();
    midi_clock.SetTransportPolicy(midi::TransportPolicy::Follow);
    midi_clock.SetLossPolicy(ClockLossPolicy::Stop);
    if (!midi_port.Init({}, {/*port=*/0u, /*session=*/1u})
        || !midi_clock.ConfigureSource(midi_port.Source()))
    {
        hw.leds.Clear();
        hw.leds.SetButtonPair(kBeatButton, kStoppedColor);
        hw.leds.SetButtonPair(kTransportButton, kStoppedColor);
        hw.leds.Show();
        for (;;) daisy::System::Delay(kInitFailureDelayMs);
    }

    /* All clock work stays in the foreground's 1 ms poll. Start resets on
     * the next clock; Continue resumes position; Stop and clock loss halt it.
     * Unlike clock_midi, there is no loop.Use(transport): OnPoll owns service. */
    midi_clock.Activate();
    loop.OnPoll(OnPoll).OnRender(OnRender);
    for (;;) loop.Tick();
}
