# MIDI integration

## Clock ownership and notifications

Link `alchemy::midi_clock` when using `MidiClockDriver`. Its implementation
is in `alchemy/midi/midi_clock_driver.h` and the matching `.cpp` file.
See the [clock architecture](clock-source-design.md) for the component roles.
`MidiClockDriver(timeline)` follows MIDI clock with tempo estimation and
interpolation. No separate follower object is required.
`MidiClockDriver(timeline, ClockMode::Pulse)` selects pulse-driven transport
without tempo estimation. In that mode, only
accepted MIDI clocks advance position. `Poll` does not interpolate between
pulses. The application can retain its own tempo estimator and publish that
source position to an audio timeline.

Call `SetStartOnClock(true)` before source selection to permit initial
clock-only playback. The Follow policy still honors later Stop, Start,
Continue, and System Reset messages. Song Position Pointer is disabled by
default. Call `SetSongPositionEnabled(true)` to enable it in either clock mode.
`SongPositionEnabled()` reports the flag. When disabled, `Process` returns
false for SPP without changing transport, position, revisions, or the
accepted-input callback. Raw MIDI decoding and other MIDI consumers are unaffected.
Change the flag on the driver's owner; it affects subsequent input and does
not cancel a seek already accepted. Reset and source changes retain the flag.
Changing source or refreshing its session discards unapplied commands from the
previous owner. It retains the timeline's applied position, including an SPP
seek that has already taken effect. Re-selecting the same source and identity
without a refresh leaves pending commands intact.
In pulse-driven mode, an enabled Song Position Pointer waits for the next
clock before running playback resumes.
`SetPositionCycle` optionally bounds advancing pulse position. Zero preserves
unbounded position. A received song position remains visible in full until the
next pulse advances beyond it.
Changing or disabling the cycle retains applied position. The next advancing
pulse uses the new cycle, without emitting a Seek or resetting transport.

Position-cycle wrap delivers crossed boundaries to receiver subscribers.
It emits neither Reset nor Seek. An explicit SPP seek still skips the
intervening range.

The optional third constructor argument is a loss timeout in microseconds.
Zero preserves the mode's existing loss behavior. A nonzero value also enables
loss detection in Pulse mode without adding tempo estimation or interpolation.
Use `SetLossTimeoutUs` on the owner to change it, and check its Boolean result.
The [receiver guide](clock-receiver.md#selecting-the-driver) defines limits,
defaults, and the separate action-on-loss policy.

`SetCallback` installs one synchronous callback and an optional step interval
in internal PPQN ticks. Each accepted clock or transport input produces one
notification after processing. Notifications include the input timestamp,
a shared `clock` snapshot, `command_revision`, change flags, and a counted
`steps` batch. `clock.position_revision` describes applied timeline changes;
`command_revision` changes when a position command is accepted, including when
its seek remains queued. Steps identify boundaries on running clock events.
Stopped clocks still produce notifications. A queued seek changes the revision immediately.
Its input value identifies the target before the timeline applies it. Rejected
inputs produce no notification. Polling does not invoke the input callback.
Callbacks run on the thread that calls `Process`. Keep callbacks bounded and do
not re-enter the driver.

The MIDI input callback runs before the final batched timeline notification for
that `Process` call. A seek or reset can first flush an earlier movement range,
before changing the timeline position. Receiver callbacks therefore describe
applied updates, rather than a second copy of every accepted MIDI message.

The [receiver ownership guide](clock-receiver.md#manual-service-and-ownership)
defines timestamp and sample advancement, including audio-owned timelines.

## Migrating existing clock code

Existing pulse-following code that constructed `ClockFollower` can construct
`PulseSynchronizer` instead. Its explicit `OnPulse`, `Update`, and rate/loss
controls remain available without a receiver. The application still advances
the borrowed timeline after `Update`. `ClockDriver` is the source-neutral base
for selectable backends; its protected hooks implement activation,
deactivation, and polling. MIDI/CV drivers compose the pulse primitive.

Replace `alchemy/control/clock_follower.h` with
`alchemy/control/pulse_synchronizer.h`. Existing MIDI applications that follow
SPP must also call `driver.SetSongPositionEnabled(true)`; the new default is off.

Replace `ClockAdapter(follower, timeline)` with `MidiClockDriver(timeline)`.
Replace the old `alchemy/midi/clock.h` include with
`alchemy/midi/midi_clock_driver.h`.
Replace the adapter's activating `SelectSource(source)` with inert
`ConfigureSource(source)`, then call `Activate` on the direct owner. With a
receiver, let `receiver.SelectSource(&driver, identity)` activate it instead.
For a recovered session, use `receiver.RefreshSource()` after configuration.
Direct activation of a replacement MIDI session also discards unapplied
commands from the retired session. It retains applied position without
emitting a synthetic Seek.
Do not activate an unselected driver against a shared timeline.

Keep linking `alchemy::midi_clock`; it now includes compiled implementation
instead of being header-only. Direct `PulseSynchronizer` users link
`alchemy::primitives`. `MidiClockDriver` requires `alchemy::midi_clock` in both modes.
`ClockMode::Pulse` is explicit opt-in for an application-owned tempo estimator;
the default Follow mode estimates tempo and interpolates.

MIDI callback state and applied position are under `notification.clock`.
Use `notification.command_revision` for accepted position-command changes and
`notification.clock.position_revision` for applied changes. Boundary delivery
uses `notification.steps.count`, `first`, and `last` instead of a Boolean step
flag. `CommandRevision()` exposes the driver's accepted-command revision.

`MusicalClock` is noncopyable because its observer belongs to one timeline.
Use transport commands and `CommitTransport()` to reset or reposition that
timeline rather than assigning a fresh clock object. Generic Queue now lives
under `alchemy/util`; its existing MIDI include path and qualified name remain
compatibility imports. `SnapshotExchange` retains its existing implementation
in `alchemy/midi/snapshot.h` and the `alchemy::midi` namespace.

## USB MIDI integration

Start with
[`clock_midi_basic.cpp`](../examples/clock_midi_basic/clock_midi_basic.cpp)
for the existing clock driver serviced directly. Then compare the
[one-listener and multiple-listener clock examples](clock-receiver.md#firmware-examples)
to add shared clock subscriptions. Note On/Off and CC input have a separate
[`midi_notes_cc.cpp`](../examples/midi_notes_cc/midi_notes_cc.cpp) example.
Any Note On/Off flashes B1; any CC number and value flashes B2, on any MIDI
channel. A zero CC value remains visible because the LED shows activity.

MIDI is optional: link `alchemy::midi_daisy` for transport and
`alchemy::midi_clock` when following clock. HostLink and MIDI share one composite
USB device; default startup works in either order. To choose the shared USB name
or VID/PID, call `usb::Device::Configure` before either service initializes.
An explicit conflicting product/identity is rejected. Do not also initialize
Daisy's standalone USB device service.

A USB instrument needs a port, an audio queue, and a note part. Call `InitMidi`
after hardware startup and before starting audio. Service `PollMidi` from the
foreground, including while settings are open. Call `DrainMidi` before rendering
each audio block and use the action sink to drive the voice.

```cpp
#include "alchemy/midi.h"
#include "alchemy/midi/usb_transport.h"

using namespace alchemy;
using namespace alchemy::midi;

static DaisyUsbPort<> midi_port;
static Ingress<128, 1> audio_input;
static NotePart<1, 32> notes;
static TickTimebase foreground_time, audio_time;

bool InitMidi() {
    const auto frequency = daisy::System::GetTickFreq();
    if (!frequency) return false;
    const auto epoch = daisy::System::GetTick();
    foreground_time.Init(frequency, epoch);
    audio_time.Init(frequency, epoch);
    if (!usb::Device::Shared().Configure(daisy::UsbHandle::FS_EXTERNAL, "Example")) return false;
    PartConfig config;
    config.listen = Listen::Omni();
    config.articulation = ArticulationPolicy::Legato();
    config.slide.trigger = SlideTrigger::KeyOverlap;
    return notes.Init(config) && midi_port.Init({}, {0, 1});
}

void PollMidi() {
    foreground_time.Update(daisy::System::GetTick());
    const auto now = foreground_time.GetSample();
    midi_port.Poll(now, [](const Event& e) { return audio_input.Push(e); });
}

template<class ActionSink>
void DrainMidi(ActionSink&& action_sink) {
    const auto now = audio_time.Update(daisy::System::GetTick());
    audio_input.DrainDue(now, [&](const Event& e) {
        notes.Process(e, action_sink);
    });
}
```

Each timebase has one owner. Starting both from the same hardware tick gives the
foreground and audio threads a shared time origin. `DrainDue` consumes events in
time order. Use a separate scheduler for future application events.

For multiple ports or subscribers, forward each port to `Dispatcher::Accept` and
call `Dispatcher::Poll` after servicing the ports. Subscribe an audio queue as a
`CriticalSink` and propagate `dispatcher.Failed(port.Source())` via `port.MarkLost()`
before polling that port. The dispatcher delivers the old source's reset before
events from its replacement.

To add clock following and a CC20 mapping, initialize the following components
with `InitControls` during startup. For each event in `DrainMidi`, also call
`ProcessControls(e, now)`. After draining the queue, call `midi_clock.Poll(now)`
once per block, including blocks without MIDI events. Read `parameters.Value(1)`
to get the modulated parameter.

```cpp
#include "alchemy/midi/midi_clock_driver.h"

static ControllerDecoder<16> controllers;
static Routes<1> routes;
static ParameterMixer<1, 16> parameters;
static MusicalClock musical_clock;
static MidiClockDriver midi_clock(musical_clock);

bool InitControls() {
    Route route;
    route.id = route.target = 1;
    route.number = 20;
    route.listen = Listen::Omni();
    route.operation = RouteOp::AddOffset;
    route.minimum = -0.5f;
    route.maximum = 0.5f;
    route.bipolar = true;
    return parameters.Register({1, ParameterType::Continuous, 0, 1, 0.5f})
        && routes.Add(route) && routes.ValidateTargets(parameters);
}

void ProcessControls(const Event& e, uint32_t now) {
    if (!midi_clock.Enabled() || e.source != midi_clock.Source()) {
        if (!midi_clock.ConfigureSource(e.source)) return;
        midi_clock.Activate(); // Direct owner; a receiver would select/refresh instead.
    }
    if (e.type == EventType::SystemReset) {
        controllers.Clear();
        parameters.ClearModulation();
    }
    midi_clock.Process(e, now);
    controllers.Process(e, [](const ControllerMessage& message) {
        if (message.kind == ControllerKind::Disconnect || message.kind == ControllerKind::Reset)
            parameters.ResetSource(message.source, message.channel);
        else routes.Process(message, [](const ParameterCommand& command) { parameters.Apply(command); });
    });
}
```

DSP actions carry `pitch_semitones` plus `expression.TotalBend()`. Apply independent
amp/filter attack flags, honor `pitch_transition` on Assign as well as Retarget,
and retain pitch history across envelope idle. Kill may request `retain_pitch`
for reassignment. Report `NotifyIdle` using the action's voice generation when a
release ends; paraphonic instruments additionally report `NotifyGroupIdle`.
Apply mono settings with `part.ApplyConfig(options.Part(), action_sink)`. Selecting
Off kills sounding voices and ignores channel input until a listen mode is selected.
Poly attack and onset policies apply per voice; mono fallback from a Note Off
does not count as a new attack.

The example has static configuration and additive CC lanes. For live settings or
preset changes, publish validated configuration with `SnapshotExchange`; the
audio owner applies it. Base-edit routes additionally use `ControlEdits` to
acknowledge resolved values to the panel with configuration/base revisions.
Reset mixer lanes and takeover state together on disconnect/controller reset;
clear all application/controller modulation for part-wide System Reset. Learn
and restored routes must pass `ValidateTargets` before publication.

`Output::Send`/`Schedule` allow one producer, including audio. `Output::Poll` and
direct transport sends/SysEx writes are foreground-only. `Accepted` means queued,
not delivered. Busy and transport Error retain the group; Invalid/Unsupported
cancel it. Begin a canceled SysEx stream with a new F0.

USB availability/recovery observes bus state during foreground service and USB
I/O. A complete suspend/resume between observations is not latched by the current
HAL glue. Pending transfers retire on observed suspension; already-started
transfers retain their backing buffers and may complete normally.

## Shared clock subscriptions

The [shared clock receiver](clock-receiver.md) supplies one
configurable source, multiple filtered subscribers, and automatic advancement
with a manual option. Its callbacks describe applied timeline updates; MIDI
`MidiClockDriver::SetCallback` still describes accepted input events.
