/**
 * @file pulse_synchronizer.h
 * @brief Timestamped pulse acquisition, rate steering, and clock loss.
 *
 * One producer enqueues pulses; the timeline owner calls Update before
 * advancement. No MIDI transport, receiver, or control loop is required.
 */

#ifndef ALCHEMY_CONTROL_PULSE_SYNCHRONIZER_H
#define ALCHEMY_CONTROL_PULSE_SYNCHRONIZER_H

#include <cstddef>
#include <cstdint>

#include "alchemy/control/musical_clock.h"
#include "alchemy/util/queue.h"

namespace alchemy {

/* ── PLL tuning ──────────────────────────────────────────────────────── */

/** EMA smoothing for the period estimator. */
constexpr float    kClockEmaAlpha          = 0.15f;

/** PI proportional gain (ticks-of-correction per tick-of-phase-error). */
constexpr float    kClockPllKp             = 2.0f;

/** PI integral gain. */
constexpr float    kClockPllKi             = 0.05f;

/** Anti-windup clamp on the integrator (± ticks). */
constexpr float    kClockPllIntegratorMax  = 48.0f;

/** Consecutive valid pulses required to declare lock. */
constexpr uint32_t kClockLockPulses        = 3u;

/** Loss factor: × period_est with no pulse ⇒ external clock lost. */
constexpr float    kClockLossFactor        = 3.0f;
/** Leave half-range headroom for service delay and future-stamped input. */
constexpr uint32_t kClockMaxLossTimeoutUs   = 0x3fffffffu;

/** Floor for the glitch-rejection minimum period (µs). */
constexpr uint32_t kClockMinPeriodFloorUs  = 500u;

/** Floor for the slow-clock maximum period (µs). */
constexpr uint32_t kClockMaxPeriodFloorUs  = 100000u;

/* ── Loss policy ────────────────────────────────────────────────────────── */

enum class ClockLossPolicy : uint8_t
{
    Freewheel = 0,   ///< Keep last rate; NCO keeps integrating in time.
    Freeze    = 1,   ///< Hold position; NCO stops advancing until re-lock.
    Stop      = 2,   ///< Unlock + halt transport via `MusicalClock::Stop`.
};

// Standalone timestamped-pulse synchronizer. Update before advancing the
// borrowed timeline; no MIDI port, hardware, receiver, or loop is required.
class PulseSynchronizer
{
  public:
    explicit PulseSynchronizer(MusicalClock& clock, uint32_t loss_timeout_us = 0u)
        : clock_(clock), loss_timeout_us_(loss_timeout_us) {}
    PulseSynchronizer(const PulseSynchronizer&) = delete;
    PulseSynchronizer& operator=(const PulseSynchronizer&) = delete;
    /** Take over rate steering.  Stops the NCO and zeroes its rate so it
     *  does not free-run at the old internal tempo while waiting for the
     *  first lock. */
    void Enable(uint32_t ext_ppqn = kClockExtPpqnDefault);

    /** Release rate steering.  The NCO keeps its current rate; the user
     *  may follow with `SetBpm` to resume internal-clock operation. */
    void Disable();

    /** True while the follower is enabled (steering the NCO). */
    bool Enabled() const { return pulse_enabled_.load(std::memory_order_acquire); }

    /** Change the assumed external PPQN.  Must divide the NCO's internal
     *  PPQN so `ticks_per_pulse` stays integer.  Triggers a soft re-lock. */
    void SetExtPpqn(uint32_t ppqn);

    /** External PPQN currently assumed (24 by default). */
    uint32_t ExtPpqn() const { return ext_ppqn_; }

    /** What to do when the external clock disappears (default Freewheel). */
    void SetLossPolicy(ClockLossPolicy p) { loss_policy_ = p; }
    ClockLossPolicy LossPolicy() const { return loss_policy_; }
    /** Zero preserves adaptive loss detection. Set only on the owner's context. */
    bool SetLossTimeoutUs(uint32_t timeout_us);
    uint32_t LossTimeoutUs() const { return loss_timeout_us_; }
    bool LossTimeoutValid() const { return loss_timeout_us_ <= kClockMaxLossTimeoutUs; }

    /** If true, the NCO transport is auto-`Start()`ed on first lock. */
    void SetAutoStart(bool on) { auto_start_ = on; }

    /* ── Pulse intake ────────────────────────────────────────────────── */

    /** One producer may enqueue pulses from an ISR. A full ring drops the new pulse. */
    void OnPulse(uint32_t stamp_us);

    /** Per-poll work: drain buffered pulses, update the period EMA, run
     *  the PI controller, detect loss.  Call once per ~1 ms poll. */
    void Update(uint32_t now_us);

    /** Anchor to the downbeat when resetting the clock. */
    void OnReset();
    /** Anchor to the clock's current position after a seek or phase correction. */
    void OnSeek();

    /* ── Queries ─────────────────────────────────────────────────────── */

    /** True after `kClockLockPulses` consecutive valid pulses. */
    bool Locked() const { return locked_; }

    /** Estimated source tempo (BPM); 0 while no period estimate exists. */
    float Bpm() const;

    /* ── Advanced retuning ───────────────────────────────────────────── */

    bool Lost() const { return loss_announced_; }

    void SetGains(float kp, float ki, float ema_alpha);

  protected:
    // Borrowed timeline; the caller supplies its lifetime and advancement.
    MusicalClock& clock_;

  private:
    static constexpr size_t kPulseQueueCapacity = 8u;
    bool   ConsumePulse(uint32_t stamp_us);
    double FracTickAt(uint32_t stamp_us) const;
    void   RecomputeLimits();
    void   HandleLoss();
    void   AnchorPhase(uint32_t stamp_us);
    void   DeclareLock(uint32_t stamp_us);
    void   SeedRateFromPeriod();

    /* ── Configuration ──────────────────────────────────────────────── */
    std::atomic<bool> pulse_enabled_{false};
    uint32_t        ext_ppqn_    = kClockExtPpqnDefault;
    ClockLossPolicy loss_policy_ = ClockLossPolicy::Freewheel;
    uint32_t        loss_timeout_us_ = 0u;
    bool            auto_start_  = false;

    /* ── Tuning (mutable so a user can call SetGains at runtime) ─────── */
    float kp_         = kClockPllKp;
    float ki_         = kClockPllKi;
    float ema_alpha_  = kClockEmaAlpha;

    Queue<uint32_t, kPulseQueueCapacity> pulses_;

    /* ── State ──────────────────────────────────────────────────────── */
    bool     locked_            = false;
    bool     have_last_stamp_   = false;
    uint32_t last_pulse_stamp_  = 0u;
    uint32_t valid_pulse_count_ = 0u;
    double   period_est_us_     = 0.0;
    double   integrator_        = 0.0;
    uint64_t last_pulse_tick_   = 0u;   /* NCO position at the last     */
    double   last_pulse_frac_   = 0.0;  /* accepted pulse's stamp time  */
    bool     loss_announced_    = false;

    /* ── Validity window (µs) ───────────────────────────────────────── */
    uint32_t min_period_us_ = kClockMinPeriodFloorUs;
    uint32_t max_period_us_ = kClockMaxPeriodFloorUs;
};

} // namespace alchemy
#endif // ALCHEMY_CONTROL_PULSE_SYNCHRONIZER_H
