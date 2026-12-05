/**
 * midi_notes_cc.cpp — USB MIDI note/controller input, separate from clock examples.
 *
 * Connect the V2 panel USB-C to a MIDI host. On any MIDI channel:
 *   - Note On:  flash B1 cyan.
 *   - Note Off: flash B1 red (including Note On with zero velocity).
 *   - Any CC:   flash B2 green, regardless of controller number or value.
 *
 * This is an event display, not a synth or held-note tracker. The SDK port
 * handles USB packets, decoding, timestamps, and connection recovery. All
 * application work runs in the foreground; no audio or ControlLoop is needed.
 * See clock_midi_basic for the separate MIDI clock baseline.
 */

#include "alchemy/hw/alchemy_lab_v2.h"
#include "alchemy/midi/usb_transport.h"

using namespace alchemy;

static constexpr uint32_t kActivityFlashUs = 100000u;
static constexpr uint8_t kNoteButton = 0u;
static constexpr uint8_t kControlButton = 1u;
static constexpr uint32_t kPollDelayMs = 5u;
static constexpr uint32_t kInitFailureDelayMs = 100u;
static constexpr LedPanel::Rgb kNoteOnColor = {0x00, 0x80, 0xC0};
static constexpr LedPanel::Rgb kNoteOffColor = {0x80, 0x00, 0x00};
static constexpr LedPanel::Rgb kControlColor = {0x00, 0x80, 0x00};

static AlchemyLabV2        hw;
static midi::DaisyUsbPort<> midi_port;
static TickTimebase        timebase;

static LedPanel::Rgb note_color{};
static uint32_t note_time_us = 0;
static bool note_flash = false;
static uint32_t control_time_us = 0;
static bool control_flash = false;

/* Poll calls this synchronously for decoded events, never in a USB interrupt.
 * The port normalizes zero-velocity Note On to Note Off for us. */
static bool OnMidi(const midi::Event& event)
{
    switch (event.type)
    {
        case midi::EventType::NoteOn:
        case midi::EventType::NoteOff:
            note_color = event.type == midi::EventType::NoteOn ? kNoteOnColor : kNoteOffColor;
            note_time_us = event.time_us;
            note_flash = true;
            break;
        case midi::EventType::ControlChange:
            // Fixed brightness makes every CC visible, including value zero.
            control_time_us = event.time_us;
            control_flash = true;
            break;
        case midi::EventType::SourceReset:
        case midi::EventType::SystemReset:
            // Retire displayed state when the input session is lost or reset.
            note_flash = false;
            control_flash = false;
            break;
        default:
            break;
    }
    return true;  // Ignoring an event is not an input fault.
}

int main()
{
    hw.Init();
    if (!midi_port.Init({}, {/*port=*/0u, /*session=*/1u}))
    {
        hw.leds.Clear();
        hw.leds.SetButtonPair(kNoteButton, kNoteOffColor);
        hw.leds.SetButtonPair(kControlButton, kNoteOffColor);
        hw.leds.Show();
        for (;;) daisy::System::Delay(kInitFailureDelayMs);
    }

    // One owner and one timestamp epoch; poll often enough to retain timer wraps.
    timebase.Init(daisy::System::GetTickFreq(), daisy::System::GetTick());
    for (;;)
    {
        const uint32_t now_us = timebase.Update(daisy::System::GetTick());
        midi_port.Poll(timebase.GetSample(), OnMidi);

        if (note_flash && now_us - note_time_us >= kActivityFlashUs)
            note_flash = false;
        if (control_flash && now_us - control_time_us >= kActivityFlashUs)
            control_flash = false;
        hw.leds.Clear();
        if (note_flash)
            hw.leds.SetButtonPair(kNoteButton, note_color);
        if (control_flash)
            hw.leds.SetButtonPair(kControlButton, kControlColor);
        hw.leds.Show();
        daisy::System::Delay(kPollDelayMs);
    }
}
