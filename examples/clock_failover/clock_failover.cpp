/**
 * clock_failover.cpp — application-owned MIDI > CV > internal clock priority.
 *
 * Connect the V2 panel USB-C to a MIDI clock host. Patch a 0–5 V, 24 PPQN
 * clock into J3. High and low must each exceed the 1 ms polling interval.
 * With no input, internal time runs at 120 BPM. A source expires after
 * 500 ms without pulses; higher-priority input takes over on return.
 *
 * B1: cyan quarter-note flashes.
 * B2: magenta MIDI, green CV, blue internal.
 * B3: amber while acquiring, green while tracking, all red on failure.
 *
 * MIDI ClockOnly ignores Start/Stop/Continue/SPP. Test loss by stopping
 * Timing Clock pulses, not just stopping transport while clocks continue.
 * Inactive inputs are observed for presence only; selection precedes
 * automatic receiver service. External tempo acquisition starts on selection.
 */

#include "source_selection.h"
#include "alchemy/hw/alchemy_lab.h"
#include "alchemy/midi/usb_transport.h"
#include "alchemy/surface/control_loop.h"

using namespace alchemy;
using namespace clock_failover_example;

static constexpr uint8_t kBeatButton = 0u;
static constexpr uint8_t kSourceButton = 1u;
static constexpr uint8_t kStatusButton = 2u;
static constexpr uint32_t kBeatFlashUs = 50000u;
static constexpr uint32_t kInitFailureDelayMs = 100u;
static constexpr LedPanel::Rgb kBeatColor{0x00, 0x80, 0xC0};
static constexpr LedPanel::Rgb kMidiColor{0x80, 0x00, 0x80};
static constexpr LedPanel::Rgb kCvColor{0x00, 0x80, 0x00};
static constexpr LedPanel::Rgb kInternalColor{0x00, 0x30, 0xA0};
static constexpr LedPanel::Rgb kAcquiringColor{0x80, 0x40, 0x00};
static constexpr LedPanel::Rgb kTrackingColor{0x00, 0x80, 0x00};
static constexpr LedPanel::Rgb kFailureColor{0x80, 0x00, 0x00};

// Sources and timeline outlive their receiver. The loop borrows them last.
static AlchemyLab hw;
static MusicalClock timeline;
static midi::MidiClockDriver midi_clock(timeline);
static CvClockDriver cv_clock(timeline, kClockCvChannel);
static ClockReceiver<kListenerCount> transport;
static SourceSelection selection(timeline, midi_clock, cv_clock, transport);
static midi::DaisyUsbPort<> midi_port;
static ControlLoop loop(hw);

static bool failed = false, beat_flash = false;
static uint32_t beat_time_us = 0u;
static uint32_t source_id = kInternalSourceId;
static ClockSyncState synchronization = ClockSyncState::Tracking;

static void OnClock(void*, const ClockStreamEvent& event)
{
    source_id = event.clock.source_id;
    synchronization = event.clock.synchronization;
    if ((event.events & CLOCK_EVENT::SOURCE_CHANGED) ||
        event.clock.state != ClockTransportState::Running)
        beat_flash = false;
    if (event.steps.count && event.clock.state == ClockTransportState::Running)
    {
        beat_time_us = event.time_us;
        beat_flash = true;
    }
}

static void OnPoll(uint32_t)
{
    const auto now = loop.PollTimestamp();
    // Direct intake lets this application observe clocks before selection.
    // ClockBinding remains useful when this custom intake policy is not needed.
    midi_port.Poll(now, [now](const midi::Event& event) {
        const bool accepted = selection.OnMidi(event, now.time_us);
        failed |= !accepted;
        return accepted;
    });
    failed |= !selection.Poll(loop.Cv(), loop.NumCv(), now.time_us);
    // ControlLoop polls the receiver afterwards. Do not tick the timeline here.
}

static void ShowFailure()
{
    hw.leds.SetButtonPair(kBeatButton, kFailureColor);
    hw.leds.SetButtonPair(kSourceButton, kFailureColor);
    hw.leds.SetButtonPair(kStatusButton, kFailureColor);
}

static void OnRender(uint32_t)
{
    if (failed)
    {
        ShowFailure();
        return;
    }
    if (beat_flash && loop.PollTimeUs() - beat_time_us >= kBeatFlashUs)
        beat_flash = false;
    if (beat_flash)
        hw.leds.SetButtonPair(kBeatButton, kBeatColor);
    hw.leds.SetButtonPair(kSourceButton, source_id == kMidiSourceId ? kMidiColor
        : source_id == kCvSourceId ? kCvColor : kInternalColor);
    hw.leds.SetButtonPair(kStatusButton,
        synchronization == ClockSyncState::Tracking ? kTrackingColor : kAcquiringColor);
}

int main()
{
    hw.Init();
    hw.j3.DisableCvOutput();
    const bool ready = transport.Init(timeline) &&
        midi_port.Init({}, {/*port=*/0u, /*session=*/1u}) &&
        midi_clock.ConfigureSource(midi_port.Source()) && selection.Init();
    const auto listener = ready ? transport.Subscribe(
        {CLOCK_EVENT::SOURCE_CHANGED | CLOCK_EVENT::STATE_CHANGED, timeline.Ppqn(), 0u},
        OnClock) : ClockSubscription{};
    if (!listener)
    {
        hw.leds.Clear();
        ShowFailure();
        hw.leds.Show();
        for (;;) daisy::System::Delay(kInitFailureDelayMs);
    }
    loop.OnPoll(OnPoll).Use(transport).OnRender(OnRender);
    for (;;) loop.Tick();
}
