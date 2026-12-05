/**
 * @file musical_clock.h
 * @brief Owned musical timeline with time, sample, and transport updates.
 */

#ifndef ALCHEMY_CONTROL_MUSICAL_CLOCK_H
#define ALCHEMY_CONTROL_MUSICAL_CLOCK_H

#include <cstdint>

namespace alchemy {

/* ── Constants ─────────────────────────────────────────────────────────── */

/** Internal timeline resolution.  Divisible by 24, 16, 12, 8, 6, 4, 3, 2 so
 *  every straight, triplet, and dotted subdivision lands on an exact
 *  integer tick. */
constexpr uint32_t kClockPpqnInternal = 96u;

/** Standard MIDI / Eurorack external clock (used by `ClockDriver`). */
constexpr uint32_t kClockExtPpqnDefault = 24u;

/** Default beats per bar (4/4). */
constexpr uint8_t kClockBeatsPerBarDefault = 4u;

/** Tempo bounds used by internal tempo and follower validity limits. */
constexpr float kClockBpmMin = 20.0f;
constexpr float kClockBpmMax = 300.0f;

/** Limit one Tick to 50 ms of catch-up after a polling gap. */
constexpr uint32_t kClockMaxTickDtUs = 50000u;

/* ── Subdivision event bitmask (`CLK_EV_*`) ─────────────────────────────── */

namespace CLK_EV {

/* Transport */
constexpr uint32_t RESET           = 1u <<  0;
constexpr uint32_t START           = 1u <<  1;
constexpr uint32_t STOP            = 1u <<  2;

/* Straight */
constexpr uint32_t SIXTYFOURTH     = 1u <<  3;
constexpr uint32_t THIRTYSECOND    = 1u <<  4;
constexpr uint32_t SIXTEENTH       = 1u <<  5;
constexpr uint32_t EIGHTH          = 1u <<  6;
constexpr uint32_t QUARTER         = 1u <<  7;
constexpr uint32_t HALF            = 1u <<  8;
constexpr uint32_t WHOLE           = 1u <<  9;
constexpr uint32_t BAR             = 1u << 10;

/* Triplet */
constexpr uint32_t THIRTYSECOND_T  = 1u << 11;
constexpr uint32_t SIXTEENTH_T     = 1u << 12;
constexpr uint32_t EIGHTH_T        = 1u << 13;
constexpr uint32_t QUARTER_T       = 1u << 14;
constexpr uint32_t HALF_T          = 1u << 15;
constexpr uint32_t WHOLE_T         = 1u << 16;

/* Dotted */
constexpr uint32_t DOTTED_16TH     = 1u << 17;
constexpr uint32_t DOTTED_8TH      = 1u << 18;
constexpr uint32_t DOTTED_QUARTER  = 1u << 19;
constexpr uint32_t DOTTED_HALF     = 1u << 20;
constexpr uint32_t DOTTED_WHOLE    = 1u << 21;

/* Multi-bar */
constexpr uint32_t TWO_BAR         = 1u << 22;
constexpr uint32_t FOUR_BAR        = 1u << 23;
constexpr uint32_t EIGHT_BAR       = 1u << 24;

/* MIDI clock has its own event bit even when its period matches a triplet. */
constexpr uint32_t MIDI_CLOCK      = 1u << 25;

/* External-clock state (set by `ClockDriver` via `OrPendingEvent`). */
constexpr uint32_t EXT_LOCK        = 1u << 26;
constexpr uint32_t EXT_LOST        = 1u << 27;
constexpr uint32_t SEEK            = 1u << 28;

} // namespace CLK_EV

struct ClockUpdate
{
    uint64_t from_tick;
    uint64_t to_tick;
    uint32_t events;
    uint32_t time_us;
    uint32_t frames;
    bool timestamp_valid;
    uint64_t cycle_ticks = 0;     ///< Zero for ordinary linear updates.
    uint64_t advanced_ticks = 0;  ///< Travel before modulo; preserves multiple wraps.
};

// One audio or foreground owner. Transport commands take effect on the next Tick.
class MusicalClock
{
  public:
    /** Units used by timeline rate conversions and external rate steering. */
    static constexpr double kSecondsPerMinute = 60.0;
    static constexpr double kMicrosecondsPerSecond = 1000000.0;
    static constexpr double kSecondsPerMicrosecond = 1.0 / kMicrosecondsPerSecond;
    static constexpr double kMicrosecondsPerMinute = kSecondsPerMinute * kMicrosecondsPerSecond;
    /** Exclusive uint64 tick bound, exactly representable as double. */
    static constexpr double kTickCounterRange = 0x1p64;

    /**
     * @param ppqn          Positive multiple of 24. Default 96 represents all
     *                      subdivisions; unrepresentable flags are omitted.
     * @param beats_per_bar Time-signature numerator.  Only the bar /
     *                      multi-bar event math depends on it.
     */
    explicit MusicalClock(uint32_t ppqn          = kClockPpqnInternal,
                          uint8_t  beats_per_bar = kClockBeatsPerBarDefault);
    MusicalClock(const MusicalClock&) = delete;
    MusicalClock& operator=(const MusicalClock&) = delete;

    /* ── Per-poll integration ────────────────────────────────────────── */

    /** Apply transport, integrate elapsed time, and coalesce crossed subdivisions.
     *  Poll around 1 ms with uint32 microseconds in the follower's epoch. Use
     *  TickTimebase or ControlLoop::PollTimeUs(); System::GetUs() wraps early. */
    void Tick(uint32_t now_us);

    /** Configure sample advancement. Invalid rates leave configuration unchanged. */
    bool SetSampleRate(double sample_rate);
    /** Advance on the owning audio thread. Do not mix with time-driven Tick. */
    void AdvanceSamples(uint32_t frames = 1u);
    /** Apply commands without advancing or temporarily changing the rate. */
    void ApplyTransport(uint32_t now_us);
    /** Apply commands without changing the timestamp or sample timebase. */
    void CommitTransport();
    /** Retire unapplied commands and external flags at an ownership boundary.
     *  Retains applied position, transport, rate, and timing state. */
    void DiscardPendingTransport();

    // Coalesce one owning operation. Explicit seeks/resets flush the prior range
    // before changing position, so a rewind never looks like counter wrap.
    class Batch
    {
      public:
        explicit Batch(MusicalClock& clock) : clock_(clock) { ++clock_.batch_depth_; }
        ~Batch() { if (--clock_.batch_depth_ == 0) clock_.FlushUpdate(); }
        Batch(const Batch&) = delete;
        Batch& operator=(const Batch&) = delete;
      private:
        MusicalClock& clock_;
    };

    using UpdateObserver = void (*)(void*, const ClockUpdate&);
    /** One optional receiver hook. Does not replace an existing owner. */
    bool Observe(UpdateObserver observer, void* context);
    bool RemoveObserver(void* context);
    uint32_t PositionRevision() const { return position_revision_; }
    uint64_t SamplePosition() const { return sample_position_; }

    /** Forward phase correction after Tick has applied deferred transport.
     *  Crossed flags join Events() in bounded time. Rejects backward positions
     *  (apart from rounding tolerance) and fractions outside [0, 1). */
    bool Synchronize(uint64_t master_tick, uint32_t now_us, double frac_tick = 0.0);

    /** Advance through a position cycle without emitting Reset or Seek.
     *  Apply transport first, as for Synchronize. Wrap travel is published
     *  separately so subscribers retain their crossed boundaries. */
    bool AdvanceCycle(uint64_t ticks, uint64_t cycle_ticks, uint32_t now_us);

    /* ── Transport (deferred; applied at the top of the next Tick) ───── */

    /** Begin advancing.  Fires `CLK_EV::START` on the next `Tick`. */
    void Start();

    /** Halt advancement, retaining position.  Fires `CLK_EV::STOP`. */
    void Stop();

    /** Snap to the downbeat (master_tick = 0, frac_tick = 0).  Fires
     *  `CLK_EV::RESET` and all downbeat subdivision flags. */
    void Reset();

    /** Deferred position change; preserves transport and emits no subdivision. */
    void Seek(uint64_t master_tick);
    void Seek(uint64_t master_tick, double fractional_tick);

    /* ── Configuration ───────────────────────────────────────────────── */

    /** Set internal tempo; ignore nonfinite values or changes while steered. */
    void SetBpm(float bpm);

    /** Change the bar length (time-signature numerator). */
    void SetTimeSignature(uint8_t beats_per_bar);

    /* ── Rate-control surface used by ClockDriver ──────────────────── */

    /** Nonfinite rates are ignored. Negative rates hold the current position. */
    void SetTicksPerUs(double tpu);

    /** Current rate (internal ticks / µs). */
    double TicksPerUs() const { return ticks_per_us_; }

    /** Mark the NCO as being steered by an external source (suppresses
     *  `SetBpm`).  Used by external rate-steering primitives. */
    void SetSteered(bool on) { steered_ = on; }

    /** True iff an external source is currently steering the rate. */
    bool IsSteered() const { return steered_; }

    /** Add flags to the next Tick, including follower EXT_LOCK / EXT_LOST. */
    void OrPendingEvent(uint32_t flags) { pending_ext_events_ |= flags; }
    /** Merge already-published flags for polling, without notifying twice. */
    void AccumulateEvents(uint32_t flags) { events_ |= flags; }

    /* ── Queries ─────────────────────────────────────────────────────── */

    /** `CLK_EV_*` bitmask for the most recent `Tick` batch. */
    uint32_t Events() const { return events_; }

    /** True between `Start` and `Stop`. */
    bool     Running() const { return running_; }

    uint32_t Bar() const { return bar_; }
    uint32_t Beat() const { return beat_in_bar_; }
    uint32_t TickInBeat() const { return tick_in_beat_; }
    uint64_t MasterTick() const { return master_tick_; }
    uint32_t Ppqn() const { return ppqn_; }
    uint8_t  BeatsPerBar() const { return beats_per_bar_; }

    /** Sub-tick residual [0, 1).  Exposed so a follower can compute
     *  sub-tick phase error: `delta = (master - anchor_tick) + (frac - anchor_frac)`. */
    double   FracTick() const { return frac_tick_; }

    uint32_t LastTickUs() const { return last_us_; }

    /** Continuous position within the current beat, [0, 1). */
    float BeatPhase() const;

    /** Continuous position within the current bar, [0, 1). */
    float BarPhase() const;

    /** Derived display tempo (BPM).  0 if no rate set yet. */
    float Bpm() const;

  private:
    void ApplyDeferredTransport();
    void AdvanceTicks(double ticks);
    void SetPosition(uint64_t tick);
    uint32_t SubdivisionEventsBetween(uint64_t first_tick, uint64_t last_tick) const;
    void RecomputePeriods();
    void Notify(uint64_t from_tick, uint32_t events, uint32_t time_us,
                uint32_t frames = 0u, bool timestamp_valid = true,
                uint64_t cycle_ticks = 0u, uint64_t advanced_ticks = 0u);
    void FlushUpdate();

    /* ── Position / rate ─────────────────────────────────────────────── */
    uint64_t master_tick_   = 0u;
    double   frac_tick_     = 0.0;
    double   ticks_per_us_  = 0.0;
    double   microseconds_per_sample_ = 0.0;
    double   ticks_per_sample_ = 0.0;
    uint32_t bar_           = 0u;
    uint32_t beat_in_bar_   = 0u;
    uint32_t tick_in_beat_  = 0u;
    uint32_t events_        = 0u;
    bool     running_       = false;
    bool     steered_       = false;
    uint32_t position_revision_ = 0;
    uint64_t sample_position_ = 0;
    UpdateObserver observer_ = nullptr;
    void* observer_context_ = nullptr;
    ClockUpdate batched_update_{};
    uint32_t batch_depth_ = 0;
    bool have_batched_update_ = false;

    /* ── Configuration ───────────────────────────────────────────────── */
    uint32_t ppqn_          = kClockPpqnInternal;
    uint8_t  beats_per_bar_ = kClockBeatsPerBarDefault;

    /* ── Timekeeping ─────────────────────────────────────────────────── */
    uint32_t last_us_       = 0u;
    bool     have_last_us_  = false;

    /* ── Deferred transport / external events ────────────────────────── */
    bool     pending_start_     = false;
    bool     pending_stop_      = false;
    bool     pending_reset_     = false;
    bool     pending_seek_      = false;
    uint64_t pending_seek_tick_ = 0u;
    double pending_seek_fraction_ = 0.0;
    uint32_t pending_ext_events_ = 0u;

    /* ── Pre-computed event periods (0 = "not representable at this PPQN") */
    uint32_t p_64th_        = 0u;
    uint32_t p_32nd_        = 0u;
    uint32_t p_16th_        = 0u;
    uint32_t p_8th_         = 0u;
    uint32_t p_quarter_     = 0u;
    uint32_t p_half_        = 0u;
    uint32_t p_whole_       = 0u;
    uint32_t p_bar_         = 0u;
    uint32_t p_2bar_        = 0u;
    uint32_t p_4bar_        = 0u;
    uint32_t p_8bar_        = 0u;
    uint32_t p_32nd_t_      = 0u;
    uint32_t p_16th_t_      = 0u;
    uint32_t p_8th_t_       = 0u;
    uint32_t p_quarter_t_   = 0u;
    uint32_t p_half_t_      = 0u;
    uint32_t p_whole_t_     = 0u;
    uint32_t p_dotted_16th_ = 0u;
    uint32_t p_dotted_8th_  = 0u;
    uint32_t p_dotted_qtr_  = 0u;
    uint32_t p_dotted_half_ = 0u;
    uint32_t p_dotted_whole_= 0u;
    uint32_t p_midi_clock_  = 0u;
};

} // namespace alchemy
#endif // ALCHEMY_CONTROL_MUSICAL_CLOCK_H
