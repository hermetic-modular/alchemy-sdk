# Clock system

## Table of contents

- [Clock system](#clock-system)
  - [Table of contents](#table-of-contents)
  - [Overview](#overview)
    - [Direct use](#direct-use)
    - [Receiver and binding](#receiver-and-binding)
    - [Firmware examples](#firmware-examples)
  - [Components](#components)
  - [Ownership and advancement](#ownership-and-advancement)
  - [Source selection and bindings](#source-selection-and-bindings)
  - [Listeners and notifications](#listeners-and-notifications)
  - [MIDI transport](#midi-transport)
  - [Clock loss and recovery](#clock-loss-and-recovery)
  - [Migration](#migration)

## Overview

Use one musical timeline with one selected source: internal tempo, MIDI, or CV.
Drivers work independently. Add the optional receiver when several components need their own clock callbacks.
Each listener has its own event filter and musical interval. No component creates a thread.

```mermaid
flowchart LR
    Inputs["Internal tempo / MIDI / CV"] --> Driver["One selected source"]
    Driver --> Timeline["MusicalClock"]
    Timeline --> Direct["Direct event polling"]
    Timeline --> Receiver["Optional ClockReceiver"]
    Receiver --> A["Listener A: beats"]
    Receiver --> B["Listener B: transport"]
```

Automatic service uses the foreground `ControlLoop`. Input runs before clock service:

```mermaid
flowchart LR
    Input["ClockBinding and application input"] --> Clock["Receiver polls selected driver"]
    Clock --> Updates["Timeline updates and callbacks"]
```

Input processing can also publish transport changes before the clock poll.

### Direct use

For raw pulse following, enable a `PulseSynchronizer`, then run this sequence on the owning poll:

```cpp
if (rising_edge) pulses.OnPulse(now_us);
pulses.Update(now_us);
timeline.Tick(now_us);
```

The application supplies edge detection and timestamps. Read `timeline.Events()` after advancement.
See [clock_sync](../examples/clock_sync/clock_sync.cpp) for the complete setup.
MIDI and CV drivers perform their own update sequence through `Poll(now_us)`.

### Receiver and binding

The [clock_midi example](../examples/clock_midi/clock_midi.cpp) declares the timeline, MIDI driver, port, receiver, binding, and control loop.
After initializing the hardware, port, and receiver, it connects them as follows:

```cpp
const auto listener = transport.Subscribe(
    {CLOCK_EVENT::STATE_CHANGED, timeline.Ppqn(), 0u}, OnClock);
if (!listener || !input.Prepare()) return false;
if (!transport.SelectSource(&midi_clock, kMidiClockIdentity)) return false;
return loop.AttachService(input) && loop.AttachService(transport);
```

This filter sends quarter-note boundaries and state changes to `OnClock`.
The callback reads `event.clock` and `event.steps.count`.
Continue calling `loop.Tick()`; do not also advance that timeline manually.

### Firmware examples

| Example                                                                           | Demonstrates                                                     |
| --------------------------------------------------------------------------------- | ---------------------------------------------------------------- |
| [clock_sync](../examples/clock_sync/clock_sync.cpp)                               | Direct pulse synchronization, input/lock LEDs, and freewheeling. |
| [clock_cv](../examples/clock_cv/clock_cv.cpp)                                     | CV driver without a receiver.                                    |
| [clock_midi_basic](../examples/clock_midi_basic/clock_midi_basic.cpp)             | MIDI driver without a receiver or binding.                       |
| [clock_midi](../examples/clock_midi/clock_midi.cpp)                               | MIDI binding, automatic service, and one listener.               |
| [clock_midi_listeners](../examples/clock_midi_listeners/clock_midi_listeners.cpp) | Separate quarter-note, eighth-note, and transport listeners.     |
| [clock_failover](../examples/clock_failover/clock_failover.cpp)                   | Application-owned MIDI → CV → internal priority and recovery.    |

The examples use LEDs to show clock activity and state. Their source comments describe patching and LED behavior.
V2 CV examples expect a 0–5 V clock on J3 at 24 pulses per quarter note (PPQN).
Match PPQN to the generator; high and low levels must each exceed the 1 ms polling interval.
See the [examples index](../examples/README.md) for board support and the [MIDI guide](midi.md) for notes and CCs.

## Components

| Component                                 | Role                                                                                         |
| ----------------------------------------- | -------------------------------------------------------------------------------------------- |
| `MusicalClock`                            | Store position, tempo, transport, and subdivision events.                                    |
| `PulseSynchronizer`                       | Estimate tempo and steer a timeline from timestamped pulses. The caller advances it.         |
| `ClockSource`                             | Define the selectable source interface.                                                      |
| `ClockDriver`                             | Provide source activation, deactivation, and polling.                                        |
| `midi::MidiClockDriver` / `CvClockDriver` | Interpret MIDI or gate input; use the pulse primitive for tempo following.                   |
| `ClockReceiver<N>`                        | Select one source and publish updates to at most `N` filtered listeners. Uses fixed storage. |
| `midi::ClockBinding`                      | Connect an initialized MIDI port and recovered sessions to its driver.                       |
| `PollService`                             | Attach optional input and clock service to `ControlLoop`.                                    |

Custom sources can implement `ClockSource` or derive from `ClockDriver`.
Audio detection and Link drivers are not supplied. `ClockPll` remains available for tempo-only use.

## Ownership and advancement

Use one owner and one advancement model per timeline:

| Model                       | Update sequence                                                                              |
| --------------------------- | -------------------------------------------------------------------------------------------- |
| Automatic receiver          | Attach input and receiver services; the receiver polls the selected driver.                  |
| Manual MIDI/CV driver       | Process input, then call `driver.Poll(now_us)`.                                              |
| Manual raw pulses           | Feed pulses, update the synchronizer, then tick the timeline.                                |
| Manual internal/sample time | Call `timeline.Tick(now_us)`, or configure `SetSampleRate` and use `AdvanceSamples(frames)`. |

Check `SetMode(ClockAdvanceMode::Manual)` before application-owned advancement with a receiver.
Do not combine timestamp-driven drivers with sample advancement on the same timeline.
Use the same microsecond origin for input and polling; `ControlLoop` provides `PollTimestamp()` and `PollTimeUs()`.

Keep the timeline, sources, and services alive while borrowed. Detach services before destruction.
One timeline accepts one receiver; share its subscriptions.
Run configuration, input, advancement, and callbacks on the owner. Callbacks must not re-enter advancement or change registrations.
For another thread, publish copied snapshots through an application-owned queue or `midi::SnapshotExchange`.
Do not read the mutable foreground timeline from audio.
Callbacks occur at update boundaries; they do not schedule sample-accurate events inside an audio block.

## Source selection and bindings

Configure MIDI with `ConfigureSource(port.Source())`, then select it with `receiver.SelectSource(&driver, identity)`.
Check both results. Configuration alone does not activate the driver. The identity is an application label, not a MIDI channel.
Without a receiver, call `Activate()` after configuration.

Only the selected driver may control the shared timeline.
Switching retains applied position and discards unapplied commands from the old source.
For a prepared replacement session, call `RefreshSource()`; `ClockBinding` handles this automatically when used.
Select internal time with `SelectSource()`, then set tempo and transport explicitly.

`ClockBinding` consumes a port for clock input. Use direct intake or the MIDI dispatcher when sharing messages with other consumers.
`AttachService` reports duplicate or full registrations; check its result. `DetachService` releases the slot.

## Listeners and notifications

`Subscribe(filter, callback, context)` returns a handle; check it before use.
A filter selects event flags, a tick period, and an offset smaller than that period.
Use zero flags for interval-only delivery, or a zero period and offset for events only.
Use the handle with `Enable`, `Configure`, or `Unsubscribe`.

Receiver callbacks describe applied timeline changes.
`event.clock` contains position, transport, and synchronization state; `event.steps` contains `count`, `first`, and `last` boundaries.
A delayed poll can cross several boundaries. Use the count when every step matters.
Seek skips the intervening range; Reset includes its matching downbeat.

The separate MIDI `SetCallback` reports accepted input, including clocks received while stopped.
Its `command_revision` tracks accepted position commands; `clock.position_revision` tracks applied changes.
Polling and rejected input do not invoke that MIDI callback.

## MIDI transport

Default Follow mode estimates tempo and interpolates between pulses.
`ClockMode::Pulse` advances only on accepted MIDI clocks and leaves tempo estimation to the application.

With `TransportPolicy::Follow`, Start resets on the next clock, Continue resumes, and Stop halts playback.
`SetStartOnClock(true)` permits initial playback from clock alone while retaining later transport commands.
`TransportPolicy::ClockOnly` ignores Start, Stop, Continue, and SPP; source and System Reset still apply.

Song Position Pointer is off by default. Enable it with `SetSongPositionEnabled(true)` under Follow policy.
`SetPositionCycle(ticks)` optionally wraps advancing pulse position; zero disables wrapping.
Cycle wrap delivers crossed boundaries without a Reset or Seek.

## Clock loss and recovery

Set an explicit timeout through the MIDI/CV constructor or `SetLossTimeoutUs`; check the setter's result.
Zero keeps the default: adaptive pulse-period detection for Follow/CV, and application-owned loss detection for Pulse mode.
Choose a timeout longer than healthy pulse spacing and no greater than `kClockMaxLossTimeoutUs`.
Only accepted pulses refresh it. MIDI Stop with continuing clocks is not clock loss.

`SetLossPolicy` independently chooses Freewheel, Freeze, or Stop.
Freewheel keeps the last rate; Freeze holds position; Stop halts transport.
Pulse mode never interpolates, so Freewheel and Freeze both retain received position.
Recovery depends on the source's transport settings; the MIDI transport examples require Start or Continue after loss.

Priority and fallback belong to the application.
The [failover example](../examples/clock_failover/source_selection.cpp) prefers MIDI, then CV, then internal 120 BPM.
It uses a 500 ms presence timeout and restores higher-priority sources when they return.
Its `ClockOnly` policy requires stopping MIDI clock pulses to test loss.
External sources acquire after selection; seamless phase alignment is not guaranteed.

## Migration

| Existing component            | Required change                                                                                                             |
| ----------------------------- | --------------------------------------------------------------------------------------------------------------------------- |
| `ClockFollower`               | Rename to noncopyable `PulseSynchronizer`; include `alchemy/control/pulse_synchronizer.h`.                                  |
| MIDI `ClockAdapter`           | Use `MidiClockDriver(timeline)` and include `alchemy/midi/midi_clock_driver.h`.                                             |
| Adapter `SelectSource`        | Replace with `ConfigureSource` followed by direct activation or receiver selection.                                         |
| SPP following                 | Enable explicitly with `SetSongPositionEnabled(true)`.                                                                      |
| `MusicalClock` copies         | Use references and transport operations; the timeline is noncopyable.                                                       |
| `alchemy::midi_clock`         | Keep linking this target; custom builds must include its compiled implementation.                                           |
| `ControlLoop` / `HostService` | Services coexist instead of replacing each other. Detach replacements; check registration. Timestamps use actual host time. |

The old MIDI Queue include and namespace remain compatibility imports.
`SnapshotExchange` stays in `alchemy/midi/snapshot.h`.
