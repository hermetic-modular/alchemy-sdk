# Shared clock receiver

`ClockReceiver<N>` publishes one `MusicalClock` to up to `N` subscribers.
Each subscriber has its own callback, event mask, tick interval, and offset.
The receiver allocates no memory. Link `alchemy::primitives`, plus
`alchemy::midi_clock` when using a MIDI source.

## Firmware examples

The Alchemy Lab V2 clock examples start with separate source baselines:

- [`clock_cv.cpp`](../examples/clock_cv/clock_cv.cpp) follows a 0–5 V gate
  clock on J3 using `CvClockDriver`, which reuses `CvGate` and the shared
  `PulseSynchronizer` primitive.
  B1 flashes on quarter notes; B2 is green when locked and amber otherwise.
  The input is 24 pulses per quarter note by default. Change the named PPQN
  constant to match the generator. Pulses must exceed the 1 ms polling interval.
- [`clock_midi_basic.cpp`](../examples/clock_midi_basic/clock_midi_basic.cpp)
  uses the existing MIDI `MidiClockDriver` directly, without `ClockReceiver` or
  subscribers. It drains MIDI, polls the driver, and reads timeline events.
  B1 flashes on quarter notes; B2 shows playback state.
- [`clock_midi.cpp`](../examples/clock_midi/clock_midi.cpp) adds a MIDI clock
  and transport with exactly one listener. That listener handles quarter notes
  and transport changes. B1 flashes cyan on quarter notes; B2 shows playback state.
- [`clock_midi_listeners.cpp`](../examples/clock_midi_listeners/clock_midi_listeners.cpp)
  uses the same timeline with three independent listeners: quarter notes on B1,
  eighth notes on B2, and playback state on B3. Each has its own filter and callback.

For MIDI examples, connect the panel USB-C to a MIDI host. Playback state is
green while running, amber while waiting for clock, and red while stopped.
MIDI initialization failure lights B1 and B2 red. These examples do not start
audio or drive CV outputs.

In MIDI clock examples, the USB port decodes input and `MidiClockDriver` handles
transport and tempo estimation with its composed `PulseSynchronizer`. It drives one
`MusicalClock`; no separate follower is constructed.
`ClockReceiver<1>` publishes to one callback in `clock_midi`;
`ClockReceiver<3>` publishes to independent callbacks in `clock_midi_listeners`.
Input, advancement, callbacks, and LED state all belong to the foreground.

From the SDK root, use the same CMake preset as the other firmware examples:

```sh
cmake --preset arm
cmake --build --preset arm --target clock_cv clock_midi_basic clock_midi clock_midi_listeners
```

The listener examples drain MIDI before automatic clock service. They share the
control loop's timestamp epoch and accept the port's new session after USB
recovery. Start resets position on the next clock; Continue resumes it; Stop
halts playback. Clock loss stops the timeline in the MIDI clock examples.
Send Start or Continue to resume. Quarter-note callbacks describe poll-boundary updates,
not sample-accurate audio triggers.

`clock_cv` starts when the gate clock locks, stops on clock loss, and resumes
after re-lock. It needs neither MIDI nor audio processing.
[`clock_sync.cpp`](../examples/clock_sync/clock_sync.cpp) exposes the low-level
`CvGate` -> `PulseSynchronizer` -> `MusicalClock` sequence with LED feedback.
On V2, patch a 0–5 V clock into J3. Match the source to 24 pulses per quarter
note; at 128 BPM the input is 51.2 Hz. High and low must each exceed 1 ms.
B1 is green for 100 ms after each detected gate rise, so a fast stream looks
steady. B2 is amber while acquiring, green when locked, and red after loss.
B3 flashes cyan on quarter notes. With `Freewheel`, B3 continues at the last
rate after input stops, while B1 goes dark and B2 reports loss. Restored input
reacquires the clock. The example starts neither audio nor USB and needs no
knob controls. Do not copy explicit advancement calls from these examples
into an automatically serviced receiver.

For note and controller input, see the separate
[`midi_notes_cc.cpp`](../examples/midi_notes_cc/midi_notes_cc.cpp) example.
B1 flashes cyan for any Note On and red for any Note Off. Any CC flashes B2
green, including zero-valued messages. Both indicators accept all MIDI channels.

## Clock source failover

[`clock_failover.cpp`](../examples/clock_failover/clock_failover.cpp) demonstrates
application-owned source priority with one shared timeline and one listener.
The example prefers USB MIDI Timing Clock, then a 0–5 V clock on J3, then
an internal 120 BPM clock. MIDI and CV both use 24 pulses per quarter note.
A source is present until 500 ms after its last pulse. Higher-priority input
takes over when it returns. A MIDI session or System Reset clears its presence
immediately.
If you change PPQN for slower pulses, increase the timeout to exceed pulse spacing.

The example uses MIDI `ClockOnly` policy: Timing Clock starts playback, while
Start, Stop, Continue, and SPP do not control it. Stopping transport while MIDI
clock continues therefore keeps MIDI selected. Use the other MIDI examples to
study transport-following behavior. The timeout and priority are example policy,
not defaults imposed by the receiver.

B1 flashes cyan on quarter notes. B2 identifies the selected source: magenta
for MIDI, green for CV, and blue for internal time. B3 is amber while an external
source acquires, green while tracking, and red on initialization/service failure.
Patch high and low gate levels longer than the 1 ms input polling interval.

To check the handoffs, start with no external clocks, add J3 clock, then enable
USB MIDI clock. Stop MIDI clock pulses to return to CV. Stop CV to return to
internal time. Restore either input to check priority-based recovery.

Inactive inputs are observed for presence only. The selected driver alone
processes its input and advances the timeline. External drivers acquire after
selection; switching retains applied position without a synthetic reset.
The input hook runs before automatic receiver service on the same foreground
owner. A separate `CvGate` observes J3 without steering the shared timeline.

The small [selection policy](../examples/clock_failover/source_selection.cpp)
stays with the example. Its header/CPP pair permits native tests of the actual
handoff logic without hardware. The example uses direct MIDI intake to observe
inactive input; it leaves the clock-only `ClockBinding` unchanged.

```sh
cmake --preset arm
cmake --build --preset arm --target clock_failover
```

## Automatic service

Configure a timeline, initialize the receiver, and attach it to `ControlLoop`.
The loop services it after the input hooks on every inner poll, including while
Settings is open. HostLink and other hooks retain their existing slots.

```cpp
#include "alchemy/control/clock_receiver.h"

using namespace alchemy;

static MusicalClock timeline;
static ClockReceiver<8> transport;
static ClockSubscription sequencer;

bool InitTransport() {
    if (!transport.Init(timeline)) return false;
    sequencer = transport.Subscribe(
        {CLK_EV::START | CLK_EV::STOP | CLK_EV::RESET, timeline.Ppqn() / 4, 0},
        [](void*, const ClockStreamEvent& event) {
            // Consume the state flags and/or counted sixteenth-note batch.
            // event.clock is the coherent state after this update.
        });
    if (!sequencer) return false;
    timeline.SetBpm(120);
    timeline.Start();
    loop.Use(transport);
    return true;
}
```

This excerpt assumes the application's existing `ControlLoop loop`. Initialize
it after hardware startup, then continue calling `loop.Tick()` normally. No
separate application clock-tick loop or background thread is created.

## Subscriptions

`Subscribe(filter, callback, context)` returns a handle. Check it for failure:
capacity exhaustion, an invalid filter, or a missing callback rejects the
registration. An event mask of zero selects interval-only delivery. A period
of zero disables interval delivery; its offset must also be zero. Otherwise
the offset must be less than the period.

`Enable`, `Configure`, and `Unsubscribe` take the returned handle. Handles are
checked against their receiver, slot, and generation. Removed handles cannot
operate on a replacement subscriber. Changing registration during delivery
returns failure. A newly registered or re-enabled subscriber observes future
updates; it does not replay older notifications.

Callbacks receive the matching event flags and their own `steps` batch, with
`count`, `first`, and `last` positions. One update can cross several boundaries;
counting does not loop over individual ticks. Counter wrap is handled as two
ranges. Reset includes its matching downbeat. Seek changes position without
replaying the skipped range; advancement after the seek uses the new anchor.
Configured MIDI position cycles include their wrap boundary, without emitting
Reset or Seek. Cycle traversal carries its length and tick distance in
`ClockUpdate`; subscribers count each matching boundary in constant time.

`CLK_EV` flags describe applied transport and musical subdivisions.
`CLOCK_EVENT::SOURCE_CHANGED`, `TEMPO_CHANGED`, and `STATE_CHANGED` describe
receiver state changes. These callbacks are distinct from received MIDI input
notifications. Driver polling retains its coalesced `Events()` flags without
delivering those same events twice to subscribers.

During MIDI processing, the accepted-input callback runs before the final
batched receiver update. A pending movement range can be delivered before an
explicit seek/reset applies its new anchor. Keep both callback types on the
same owner, and do not re-enter advancement from either callback.

## Selecting the driver

See the [MIDI guide](midi.md#clock-ownership-and-notifications) for transport,
Song Position Pointer, and accepted-input callback configuration.

MIDI and CV drivers accept an optional loss timeout in microseconds. Zero
preserves their defaults: Follow/CV use the adaptive pulse-period timeout;
pulse-only MIDI leaves loss detection to the application. A nonzero timeout
enables explicit loss detection in either MIDI mode and in CV. It is measured
from the last accepted pulse, including the first pulse while acquiring.
An explicit deadline remains active during warm reacquisition. Input processing
expires an older gap before arming a newer Start or Continue command.
Values must not exceed `kClockMaxLossTimeoutUs` (`0x3fffffff` microseconds),
leaving headroom for wrap-safe service and future-stamped input. Invalid
constructor settings make a driver unready. `SetLossTimeoutUs` rejects an invalid
update without changing the previous value. Configuration does not itself
advance transport.

`LossTimeoutUs()` reports the configured override. Zero restores the default.
Timing is independent of `SetLossPolicy`: that policy still chooses Freewheel,
Freeze, or Stop.
Only accepted pulses refresh the timeout; MIDI Stop with clocks continuing
does not indicate clock loss. Recovered pulse-only input reports Tracking on
its next accepted clock; an application can retain its own acquisition test.
Pulse mode never interpolates: Freewheel and Freeze retain its received
position, while Stop also halts transport. The timing option adds no estimator.
The setter runs on the driver's owner. New timing is evaluated at the next
poll; changing it does not silently clear an already reported loss.

```cpp
midi::MidiClockDriver midi(clock, midi::ClockMode::Follow, 150000u);
CvClockDriver cv(other_clock, 0, CvGate::Config{0.55f, 0.65f, 0u}, 250000u);
```

These values are caller examples, not SDK recommendations or product defaults.
Choose a timeout longer than healthy pulse spacing at the source's PPQN and
supported tempos. The timing override does not change pulse validity limits.

The [architecture overview](clock-source-design.md#clock-driver-terminology)
defines the source interface and shared driver lifecycle.

The default driver integrates internal tempo through `timeline.Tick(now_us)`.
Select an external driver with `SelectSource(&source, identity)`. MIDI/CV
specializations implement `ClockSource` through `ClockDriver`. They must refer
to the receiver's timeline. Prepare MIDI with `ConfigureSource(port.Source())`
before selection. Configuration alone does not activate or stop anything.
Check both operations for failure. `RefreshSource()` commits a prepared session
on the selected driver and publishes one source-change transaction.

Only the selected driver is polled. Switching deactivates the previous driver
and retains applied position. Switching or refreshing a session discards
unapplied transport commands and external flags from the previous owner.
A no-op selection or rejected change leaves those commands intact.
Source activation can hold transport while acquiring
clock or waiting for a MIDI pulse. Normal Start, Reset, and Song Position
Pointer behavior still applies. Calling `SelectSource()` selects internal
time; set the desired tempo and transport explicitly after leaving an external
source. No automatic source fallback or priority is implied.

Input timestamps and driver polling must share one microsecond epoch. For
automatic MIDI intake in `OnPoll`, pass `loop.PollTimestamp()` to the port's
polling function. Timestamp CV pulses in `loop.PollTimeUs()`'s epoch. Independent
timebases initialized at different hardware ticks do not share that origin.
The `identity` argument is an application label; use distinct labels when
consumers need to distinguish configured sources.

Configure and feed drivers only according to the selected ownership contract.
Do not activate an unselected driver against the same timeline. Other backends
can derive from `ClockDriver` and implement `OnActivate`, `OnDeactivate`,
and optionally `OnPoll` for direct
tempo/phase input. Link and an audio detector are not supplied here.

## Manual service and ownership

`SetMode(ClockAdvanceMode::Manual)` disables receiver-driven advancement from
`ControlLoop`. The application can then call `timeline.Tick(now_us)` itself or
configure `SetSampleRate` and call `AdvanceSamples(frames)`. Every direct update
still publishes to the same subscribers. Use one advancement model and one
owning context. Do not independently advance an automatically serviced clock.

Check the Boolean result of `SetSampleRate`; invalid rates retain the previous
configuration. Fractional `Seek` permits alignment without losing sub-tick phase.

The built-in MIDI/CV drivers use microsecond polling. To service them
manually, call their `Poll(now_us)` on the chosen owner instead of automatic
receiver polling. Manual mode does not convert a timestamp-driven source into
a sample-driven source; do not also advance that timeline with audio samples.

`Snapshot()` queries the current state on that owner. Cross-thread consumers
must receive a copied snapshot or queued event through an application-owned
handoff. Registration, source changes, advancement, and callbacks are not
thread-safe operations. Callbacks must not re-enter advancement or mutate the
subscriber list. Keep audio-owned callbacks bounded and free of blocking I/O.
The event reference lasts only for the callback; copy it for later delivery.

The non-template drivers and boundary helpers have separate headers and CPP
implementations in `framework/include/alchemy` and `framework/src`.
Subscriber, binding, queue, and registry templates keep their definitions in
headers so applications can select capacities. Simple value queries remain inline.

Time-driven updates include a valid microsecond timestamp. Sample-driven
updates set `timestamp_valid` false and include the frame count and cumulative
`sample_position`. Callback delivery occurs at the update boundary, not at an
automatically scheduled sample offset within an audio block.

The timeline must outlive the receiver; a source must outlive its selection.
The receiver must outlive its control-loop attachment. A timeline accepts one
receiver hook;
`Init` fails if it is already attached. Share that receiver's subscriptions
rather than attaching a second receiver to the same timeline. Do not copy or
move an observed timeline.

## Optional input and loop bindings

`midi::ClockBinding<Port, Subscribers>` borrows an initialized SDK port, a MIDI
driver, and optionally its receiver. Call `Prepare` after receiver and port
initialization. The binding accepts the port's recovered sessions and refreshes
the driver only when selected. Input for an inactive driver can prepare its
next session but cannot alter the shared timeline. Retired sessions are ignored.
Use the direct driver or the raw MIDI dispatcher when the application needs to
share input with other MIDI consumers; the clock-only binding consumes one port.

Attach the binding and receiver with `loop.AttachService(service)` and check
its Boolean result. Duplicate attachment or exhausted storage returns false;
`DetachService` releases a registration. `loop.Use(service)` is a fluent
convenience with an assertion for registration failure. Host services keep
their attach hook and millisecond interface. The loop supplies `PollContext`
with actual host milliseconds and the shared `TickTimebase::Sample`.
Input services run before clock services, independent of attachment order.
The existing `OnPoll` hook also runs before clock advancement. No new thread
or automatic source-priority rule is installed.

Without a loop, call `binding.Poll(sample)`, then `driver.Poll(sample.time_us)`
on the owner. A receiver can remain in Manual mode and publish that advancement.
Without a binding, keep using `port.Poll(sample, sink)` and `driver.Process`.
Without a receiver, use the timeline events or MIDI input callback directly.

`Snapshot().synchronization` distinguishes Inactive, Acquiring, Tracking, and
Lost. By default, pulse-only MIDI reports Tracking after input and leaves loss
timing to the application. An explicit loss timeout opts into detection without
tempo estimation. State filters also
report synchronization changes. Snapshots describe applied position revisions;
the MIDI callback's `command_revision` separately identifies queued commands.

A source change combines SOURCE_CHANGED with transport flags applied during
activation, including STOP. Internal commits from one MIDI input or poll are
batched. A seek or reset flushes the preceding movement before changing the
anchor, so a rewind cannot become a false counter-wrap boundary batch.
`MusicalClock::CommitTransport` applies commands without changing the timebase;
`AdvanceSamples(0)` is unnecessary for a transport-only commit.

For audio handoff, use `midi::SnapshotExchange` from `alchemy/midi/snapshot.h`
or an application-owned handoff to publish a value snapshot.
An audio callback can acquire one copy per block and own its per-sample ramp;
it must not read a mutable foreground timeline directly. This ownership rule
does not claim physical sample-accurate alignment of a foreground-polled gate.
Clock examples use LEDs so clock detection can be checked without audio.
