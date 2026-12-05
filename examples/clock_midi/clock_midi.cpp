/**
 * clock_midi.cpp — one MIDI-synchronized timeline, exactly one listener.
 *
 * Connect the V2 panel USB-C to a MIDI host; enable clock and transport send.
 * B1 flashes cyan on quarter notes. B2 is green while running, amber while
 * waiting for clock, and red while stopped. Both stay red on startup failure.
 * No audio, presets, pages, or CV output: only clock input and LED feedback.
 * Start with clock_midi_basic for direct MIDI clock service; compare
 * clock_midi_listeners for independent boundary and state subscriptions.
 *
 * Ownership: the foreground ControlLoop owns input, advancement, callbacks,
 * and LED state. USB interrupts only enqueue input in the existing SDK port.
 * There is no clock thread, audio handoff, or second timeline.
 */

#include "alchemy/hw/alchemy_lab.h"
#include "alchemy/control/clock_receiver.h"
#include "alchemy/midi/clock_binding.h"
#include "alchemy/midi/usb_transport.h"
#include "alchemy/surface/control_loop.h"

using namespace alchemy;

static constexpr uint8_t kBeatButton = 0u;
static constexpr uint8_t kTransportButton = 1u;
static constexpr LedPanel::Rgb kBeatColor = {0x00, 0x80, 0xC0};
static constexpr LedPanel::Rgb kWaitingColor = {0x80, 0x40, 0x00};
static constexpr LedPanel::Rgb kRunningColor = {0x00, 0x80, 0x00};
static constexpr LedPanel::Rgb kStoppedColor = {0x80, 0x00, 0x00};
static constexpr size_t kListenerCount = 1u;
static constexpr uint32_t kInitFailureDelayMs = 100u;

static constexpr uint32_t kBeatFlashUs = 50000u;
static constexpr uint32_t kMidiClockIdentity = 1u;  // Application label, not MIDI channel.

/* Declare dependencies first: they must outlive the objects borrowing them.
 * The MIDI driver estimates tempo and interprets transport;
 * the receiver selects the driver and publishes the same timeline to listeners. */
static AlchemyLab           hw;
static MusicalClock         timeline;
static midi::MidiClockDriver   midi_clock(timeline);
static midi::DaisyUsbPort<>  midi_port;
static ClockReceiver<kListenerCount>     transport;
static midi::ClockBinding<midi::DaisyUsbPort<>, kListenerCount> input(midi_port, midi_clock, &transport);
static ControlLoop          loop(hw);

static bool beat_flash = false;
static uint32_t beat_time_us = 0;
static ClockTransportState transport_state = ClockTransportState::Stopped;

/* ── One subscriber receives both musical boundaries and state changes ─── */

static void OnClock(void* /*context*/, const ClockStreamEvent& event)
{
    transport_state = event.clock.state;
    if (transport_state != ClockTransportState::Running)
        beat_flash = false;

    /* steps.count can exceed one after a delayed poll. This LED shows the
     * latest beat; a sequencer would consume the whole counted batch instead.
     * Callbacks run synchronously during input/clock service, never in USB IRQ. */
    if (event.steps.count && event.clock.state == ClockTransportState::Running)
    {
        beat_time_us = event.time_us;
        beat_flash = true;
    }
    // Keep callbacks bounded; do not advance the clock or change subscriptions here.
}

/* ── Input first; ControlLoop services the selected driver afterwards ──── */

static void OnRender(uint32_t /*t_ms*/)
{
    if (beat_flash && loop.PollTimeUs() - beat_time_us >= kBeatFlashUs)
        beat_flash = false;
    if (beat_flash)
        hw.leds.SetButtonPair(kBeatButton, kBeatColor);

    LedPanel::Rgb state_color = kStoppedColor;
    if (transport_state == ClockTransportState::Running)
        state_color = kRunningColor;
    else if (transport_state == ClockTransportState::WaitingForClock)
        state_color = kWaitingColor;
    hw.leds.SetButtonPair(kTransportButton, state_color);
}

static bool InitClock()
{
    if (!transport.Init(timeline))
        return false;

    /* One filter combines a quarter-note interval and transport changes.
     * A state-only update has no steps; a boundary update has steps.count > 0.
     * Both reach the same callback with a coherent clock snapshot. */
    const auto listener = transport.Subscribe(
        {CLOCK_EVENT::STATE_CHANGED | CLOCK_EVENT::SOURCE_CHANGED, timeline.Ppqn(), 0u}, OnClock);
    if (!listener)
        return false;

    midi_clock.SetTransportPolicy(midi::TransportPolicy::Follow);
    midi_clock.SetLossPolicy(ClockLossPolicy::Stop);
    if (!midi_port.Init({}, {/*port=*/0u, /*session=*/1u})
        || !input.Prepare())
        return false;

    /* One selected driver, one timeline. MIDI uses 24 pulses per quarter;
     * the MIDI driver estimates the rate and the receiver services between pulses.
     * Wait for Start/Continue and clock; no implicit start from clock alone. */
    return transport.SelectSource(&midi_clock, kMidiClockIdentity);
}

int main()
{
    hw.Init();
    if (!InitClock())
    {
        hw.leds.Clear();
        hw.leds.SetButtonPair(kBeatButton, kStoppedColor);
        hw.leds.SetButtonPair(kTransportButton, kStoppedColor);
        hw.leds.Show();
        for (;;) daisy::System::Delay(kInitFailureDelayMs);
    }

    /* Automatic is the default. For manual ownership, omit these service
     * attachments, set transport to Manual, and call input.Poll(timestamp),
     * then midi_clock.Poll(timestamp.time_us) on the chosen owner. Do not
     * also sample-advance this timestamp-driven timeline in an audio callback. */
    loop.Use(input).Use(transport).OnRender(OnRender);
    for (;;) loop.Tick();
}
