/**
 * clock_midi_listeners.cpp — one MIDI timeline, three independent listeners.
 *
 * Connect the V2 panel USB-C to a MIDI host; enable clock and transport send.
 * B1 flashes cyan on quarter notes; B2 flashes orange on eighth notes.
 * B3 is green while running, amber while waiting, and red while stopped.
 * B1 and B2 stay red on startup failure. Compare clock_midi for one listener.
 * No audio, presets, pages, or CV output: only clock input and LED feedback.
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

static constexpr uint8_t kQuarterButton = 0u;
static constexpr uint8_t kEighthButton = 1u;
static constexpr uint8_t kTransportButton = 2u;
static constexpr LedPanel::Rgb kQuarterColor = {0x00, 0x80, 0xC0};
static constexpr LedPanel::Rgb kWaitingColor = {0x80, 0x40, 0x00};
static constexpr LedPanel::Rgb kRunningColor = {0x00, 0x80, 0x00};
static constexpr LedPanel::Rgb kStoppedColor = {0x80, 0x00, 0x00};
static constexpr size_t kListenerCount = 3u;
static constexpr uint32_t kInitFailureDelayMs = 100u;

static constexpr uint32_t kBeatFlashUs = 50000u;
static constexpr uint32_t kEighthNotesPerQuarter = 2u;
static constexpr LedPanel::Rgb kEighthColor{0x80, 0x40, 0x00};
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

struct Pulse
{
    uint32_t time_us = 0;
    bool active = false;
};
static Pulse quarter_note;
static Pulse eighth_note;
static ClockTransportState transport_state = ClockTransportState::Stopped;

/* ── Subscribers: musical boundaries and transport state are separate ──── */

static void Flash(Pulse& pulse, const ClockStreamEvent& event)
{
    /* steps.count can exceed one after a delayed poll. This LED shows the
     * latest beat; a sequencer would consume the whole counted batch instead.
     * Callbacks run synchronously during input/clock service, never in USB IRQ. */
    if (event.steps.count && event.clock.state == ClockTransportState::Running)
    {
        pulse.time_us = event.time_us;
        pulse.active = true;
    }
}

static void OnQuarterNote(void* /*context*/, const ClockStreamEvent& event)
{
    Flash(quarter_note, event);
}

static void OnEighthNote(void* /*context*/, const ClockStreamEvent& event)
{
    Flash(eighth_note, event);
}

static void OnTransport(void* /*context*/, const ClockStreamEvent& event)
{
    transport_state = event.clock.state;
    if (transport_state != ClockTransportState::Running)
    {
        quarter_note.active = false;
        eighth_note.active = false;
    }
    // Keep callbacks bounded; do not advance the clock or change subscriptions here.
}

/* ── Input first; ControlLoop services the selected driver afterwards ──── */

static bool Visible(Pulse& pulse, uint32_t now_us)
{
    if (pulse.active && now_us - pulse.time_us >= kBeatFlashUs) pulse.active = false;
    return pulse.active;
}

static void OnRender(uint32_t /*t_ms*/)
{
    const uint32_t now_us = loop.PollTimeUs();
    if (Visible(quarter_note, now_us))
        hw.leds.SetButtonPair(kQuarterButton, kQuarterColor);
    if (Visible(eighth_note, now_us))
        hw.leds.SetButtonPair(kEighthButton, kEighthColor);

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

    /* Independent interval-only listeners: each callback receives its own
     * counted batch. Eighth notes occur twice as often as quarter notes.
     * Registration order does not define the musical interval. */
    const auto beat = transport.Subscribe({0u, timeline.Ppqn(), 0u}, OnQuarterNote);
    const auto subdivision = transport.Subscribe({0u, timeline.Ppqn() / kEighthNotesPerQuarter, 0u}, OnEighthNote);
    // Zero interval: state-only subscription, independent of the beat listener.
    const auto state = transport.Subscribe(
        {CLOCK_EVENT::STATE_CHANGED | CLOCK_EVENT::SOURCE_CHANGED, 0u, 0u}, OnTransport);
    if (!beat || !subdivision || !state)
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
        hw.leds.SetButtonPair(kQuarterButton, kStoppedColor);
        hw.leds.SetButtonPair(kEighthButton, kStoppedColor);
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
