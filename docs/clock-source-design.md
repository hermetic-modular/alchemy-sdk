# Clock source architecture

The clock components support direct application control and optional shared
subscriptions. The [receiver guide](clock-receiver.md) owns source selection,
subscriptions, advancement, and callback ownership. The
[MIDI guide](midi.md#clock-ownership-and-notifications) owns MIDI transport,
input notifications, and migration from the earlier clock API.

## Clock driver terminology

| Component | Responsibility |
|---|---|
| `MusicalClock` | Own the musical timeline, position, transport, and subdivisions. |
| `PulseSynchronizer` | Estimate tempo and steer a borrowed timeline from timestamped pulses. |
| `ClockSource` | Define the source interface for selection and status. |
| `ClockDriver` | Supply the shared activation, deactivation, and polling lifecycle. |
| `MidiClockDriver` / `CvClockDriver` | Interpret MIDI or normalized gate input using the pulse primitive. |
| `ClockReceiver<N>` | Select one source and publish timeline updates to filtered subscribers. |
| `midi::ClockBinding` | Connect an existing MIDI port and recovered sessions to a driver. |
| `PollService` | Attach optional input and clock service to the foreground control loop. |

The generic driver does not require pulse input. A custom source can implement
`ClockSource`, or derive from `ClockDriver` for its lifecycle support.
Driver code uses `Activate` and `Deactivate`; `Enable` and `Disable` remain
compatibility aliases. The low-level `PulseSynchronizer` retains its own
`Enable` and `Disable` API.

## Data flow

```text
MIDI port -> [optional ClockBinding] -> MidiClockDriver -> MusicalClock
CV gate -> CvClockDriver -> MusicalClock
           Drivers compose PulseSynchronizer for pulse following.

MusicalClock -> [optional ClockReceiver] -> independent subscribers
ControlLoop -> [optional PollService bindings] -> input, then clock
```

Direct pulse users enqueue timestamps, call `PulseSynchronizer::Update`, then
advance the timeline. MIDI/CV driver `Poll` performs that sequence for its
source. The receiver can service the selected driver automatically or leave
advancement with the application. Each timeline has one owner and one
advancement model. None of these components creates a thread.

## Examples and scope

Start with the [firmware examples](clock-receiver.md#firmware-examples) for
low-level pulse following, direct MIDI/CV drivers, and single or multiple
listeners. The [examples index](../examples/README.md) lists build targets.

The supplied sources cover internal time, MIDI, and CV gates. The receiver
leaves priority and fallback with the application. The
[failover example](clock-receiver.md#clock-source-failover) demonstrates one
application policy without adding automatic selection to the receiver.
Audio detection, Link, and cross-context scheduling remain outside this
implementation. `ClockPll` remains available for tempo-only use.
