/**
 * @file pulse_synchronizer.cpp
 * @brief alchemy::PulseSynchronizer implementation — see pulse_synchronizer.h.
 */

#include "alchemy/control/pulse_synchronizer.h"

#include <cassert>
#include <limits>

namespace alchemy {

namespace {

constexpr double kMinimumPeriodRatio = 0.25;
constexpr double kMaximumPeriodRatio = 2.0;

inline double Clamp(double v, double lo, double hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

} // namespace

/* ── Source selection ──────────────────────────────────────────────────── */

void PulseSynchronizer::Enable(uint32_t ext_ppqn)
{
    if (!LossTimeoutValid()) return;
    assert(ext_ppqn > 0u);
    assert(clock_.Ppqn() % ext_ppqn == 0u);

    ext_ppqn_          = ext_ppqn;
    pulse_enabled_           = true;
    locked_            = false;
    have_last_stamp_   = false;
    valid_pulse_count_ = 0u;
    period_est_us_     = 0.0;
    integrator_        = 0.0;
    loss_announced_    = false;
    pulses_.Clear(); /* discard pulses from before Enable */

    clock_.SetSteered(true);
    clock_.Stop();
    clock_.SetTicksPerUs(0.0);

    RecomputeLimits();
}

void PulseSynchronizer::Disable()
{
    pulse_enabled_        = false;
    locked_         = false;
    loss_announced_ = false;
    clock_.SetSteered(false);
}

void PulseSynchronizer::SetExtPpqn(uint32_t ppqn)
{
    assert(ppqn > 0u);
    assert(clock_.Ppqn() % ppqn == 0u);

    ext_ppqn_          = ppqn;
    locked_            = false;
    have_last_stamp_   = false;
    valid_pulse_count_ = 0u;
    integrator_        = 0.0;
    /* period_est preserved — same wall-clock pulses, just different
     * musical meaning. */
    RecomputeLimits();
}

void PulseSynchronizer::RecomputeLimits()
{
    const double fastest_q_us     = (MusicalClock::kSecondsPerMinute / kClockBpmMax)
                                 * MusicalClock::kMicrosecondsPerSecond;
    const double fastest_pulse_us = fastest_q_us / static_cast<double>(ext_ppqn_);
    uint32_t     min_us           = static_cast<uint32_t>(fastest_pulse_us * kMinimumPeriodRatio);
    if (min_us < kClockMinPeriodFloorUs) min_us = kClockMinPeriodFloorUs;
    min_period_us_ = min_us;

    const double slowest_q_us     = (MusicalClock::kSecondsPerMinute / kClockBpmMin)
                                 * MusicalClock::kMicrosecondsPerSecond;
    const double slowest_pulse_us = slowest_q_us / static_cast<double>(ext_ppqn_);
    uint32_t     max_us           = static_cast<uint32_t>(slowest_pulse_us * kMaximumPeriodRatio);
    if (max_us < kClockMaxPeriodFloorUs) max_us = kClockMaxPeriodFloorUs;
    max_period_us_ = max_us;
}

void PulseSynchronizer::SetGains(float kp, float ki, float ema_alpha)
{
    kp_        = kp;
    ki_        = ki;
    ema_alpha_ = ema_alpha;
}

bool PulseSynchronizer::SetLossTimeoutUs(uint32_t timeout_us)
{
    if (timeout_us > kClockMaxLossTimeoutUs) return false;
    loss_timeout_us_ = timeout_us;
    return true;
}

float PulseSynchronizer::Bpm() const
{
    if (period_est_us_ <= 0.0) return 0.0f;
    return static_cast<float>(
        MusicalClock::kSecondsPerMinute / (period_est_us_ * static_cast<double>(ext_ppqn_)
                                          * MusicalClock::kSecondsPerMicrosecond));
}

void PulseSynchronizer::OnReset()
{
    last_pulse_tick_ = 0u;
    last_pulse_frac_ = 0.0;
    integrator_      = 0.0;
}

void PulseSynchronizer::OnSeek()
{
    last_pulse_tick_ = clock_.MasterTick();
    last_pulse_frac_ = clock_.FracTick();
    integrator_ = 0.0;
    if (locked_) SeedRateFromPeriod();
}

/* ── Pulse intake ──────────────────────────────────────────────────────── */

void PulseSynchronizer::OnPulse(uint32_t stamp_us)
{
    if (!pulse_enabled_) return;
    pulses_.Push(stamp_us);
}

/* Per-pulse intake: seeding, validity window, period EMA, lock
 * acquisition.  True ⇒ the pulse extended the valid stream. */
bool PulseSynchronizer::ConsumePulse(uint32_t stamp_us)
{
    if (!have_last_stamp_)
    {
        last_pulse_stamp_  = stamp_us;
        have_last_stamp_   = true;
        valid_pulse_count_ = 1u;
        loss_announced_    = false;
        return false;
    }

    const uint32_t dt = stamp_us - last_pulse_stamp_;

    if (dt < min_period_us_)
        return false; /* glitch — ignore */

    if (loss_timeout_us_ && dt >= loss_timeout_us_ && dt <= static_cast<uint32_t>(std::numeric_limits<int32_t>::max()))
    {
        HandleLoss();
        // This arrival begins recovery; it cannot hide an expired input gap.
        last_pulse_stamp_ = stamp_us;
        have_last_stamp_ = true;
        valid_pulse_count_ = 1u;
        loss_announced_ = false;
        return false;
    }

    if (dt > max_period_us_)
    {
        // Use this pulse as the first observation of a new tempo.
        locked_            = false;
        loss_announced_    = false;
        valid_pulse_count_ = 1u;
        last_pulse_stamp_  = stamp_us;
        period_est_us_     = 0.0;
        integrator_        = 0.0;
        return false;
    }

    const double dt_d = static_cast<double>(dt);
    if (period_est_us_ <= 0.0)
        period_est_us_ = dt_d;
    else
        period_est_us_ += static_cast<double>(ema_alpha_)
                       * (dt_d - period_est_us_);

    last_pulse_stamp_ = stamp_us;
    ++valid_pulse_count_;
    loss_announced_   = false;

    if (!locked_ && valid_pulse_count_ >= kClockLockPulses)
        DeclareLock(stamp_us);

    return true;
}

/* ── Per-poll work ─────────────────────────────────────────────────────── */

void PulseSynchronizer::Update(uint32_t now_us)
{
    if (!pulse_enabled_) return;

    /* ── Drain the ring (bounded by the head snapshot).  `accepted`
     *    counts valid pulses consumed while already locked — the PI's
     *    expected NCO travel scales with it. */
    const size_t queued    = pulses_.Size();
    uint32_t       accepted = 0u;
    for (size_t i = 0; i < queued; ++i)
    {
        uint32_t stamp;
        if (!pulses_.Pop(stamp)) break;

        const bool was_locked = locked_;
        if (ConsumePulse(stamp) && was_locked)
            ++accepted;
    }

    /* ── Loss detection.  After the drain so buffered pulses count as
     *    heard; signed because a pulse can stamp after `now_us` was
     *    sampled at the top of the poll. */
    if (have_last_stamp_ && (loss_timeout_us_ || period_est_us_ > 0.0) && !loss_announced_)
    {
        const int32_t dt_since =
            static_cast<int32_t>(now_us - last_pulse_stamp_);
        const double thresh = loss_timeout_us_ ? static_cast<double>(loss_timeout_us_)
            : period_est_us_ * static_cast<double>(kClockLossFactor);
        const bool expired = loss_timeout_us_ ? static_cast<double>(dt_since) >= thresh
                                             : static_cast<double>(dt_since) > thresh;
        if (dt_since > 0 && expired)
        {
            HandleLoss();
            return;
        }
    }

    if (!locked_ || accepted == 0u)
        return;

    /* ── PI controller (post-lock).  Both ends of the phase delta are
     *    taken at pulse-stamp time (`FracTickAt`), so drain lateness
     *    cancels out of the phase error. */
    const double ticks_per_pulse =
        static_cast<double>(clock_.Ppqn()) / static_cast<double>(ext_ppqn_);

    const uint64_t mtick         = clock_.MasterTick();
    const double   frac_at_stamp = FracTickAt(last_pulse_stamp_);

    const double delta = static_cast<double>(mtick - last_pulse_tick_)
                       + (frac_at_stamp - last_pulse_frac_);
    const double phase_err =
        static_cast<double>(accepted) * ticks_per_pulse - delta;

    integrator_ += phase_err;
    integrator_  = Clamp(integrator_,
                         -static_cast<double>(kClockPllIntegratorMax),
                          static_cast<double>(kClockPllIntegratorMax));

    const double base_per_sec = (static_cast<double>(clock_.Ppqn()) * MusicalClock::kMicrosecondsPerSecond)
                              / (static_cast<double>(ext_ppqn_) * period_est_us_);
    const double correction   = static_cast<double>(kp_) * phase_err
                              + static_cast<double>(ki_) * integrator_;
    double rate_per_sec       = base_per_sec + correction;

    /* Safety clamp on absolute rate.  The PI loop should never demand
     * a tempo beyond `kClockBpmMax`. */
    const double max_per_sec = (static_cast<double>(kClockBpmMax)
                                * static_cast<double>(clock_.Ppqn())) / MusicalClock::kSecondsPerMinute;
    rate_per_sec = Clamp(rate_per_sec, 0.0, max_per_sec);

    clock_.SetTicksPerUs(rate_per_sec * MusicalClock::kSecondsPerMicrosecond);

    last_pulse_tick_ = mtick;
    last_pulse_frac_ = frac_at_stamp;
}

/* ── State transitions ─────────────────────────────────────────────────── */

/* NCO fractional position extrapolated from the last `Tick` to a pulse
 * stamp; exact while the rate is constant across the span. */
double PulseSynchronizer::FracTickAt(uint32_t stamp_us) const
{
    const int32_t span_us =
        static_cast<int32_t>(stamp_us - clock_.LastTickUs());
    return clock_.FracTick()
         + clock_.TicksPerUs() * static_cast<double>(span_us);
}

void PulseSynchronizer::DeclareLock(uint32_t stamp_us)
{
    locked_ = true;

    /* Anchor before seeding: the extrapolation in AnchorPhase must use
     * the rate the NCO has been integrating with. */
    AnchorPhase(stamp_us);
    SeedRateFromPeriod();
    integrator_ = 0.0;

    clock_.OrPendingEvent(CLK_EV::EXT_LOCK);

    if (auto_start_)
        clock_.Start();
}

void PulseSynchronizer::SeedRateFromPeriod()
{
    if (period_est_us_ <= 0.0)
        return;
    const double rate_per_sec = (static_cast<double>(clock_.Ppqn()) * MusicalClock::kMicrosecondsPerSecond)
                              / (static_cast<double>(ext_ppqn_) * period_est_us_);
    const double max_per_sec = static_cast<double>(kClockBpmMax) * clock_.Ppqn() / MusicalClock::kSecondsPerMinute;
    clock_.SetTicksPerUs(Clamp(rate_per_sec, 0.0, max_per_sec) * MusicalClock::kSecondsPerMicrosecond);
}

void PulseSynchronizer::AnchorPhase(uint32_t stamp_us)
{
    last_pulse_tick_ = clock_.MasterTick();
    last_pulse_frac_ = FracTickAt(stamp_us);
}

void PulseSynchronizer::HandleLoss()
{
    /* All policies share: forget the pulse counter and the last-stamp
     * anchor (so the next pulse re-enters lock acquisition), preserve
     * `period_est` for warm re-lock, fire EXT_LOST once. */
    locked_            = false;
    have_last_stamp_   = false;
    valid_pulse_count_ = 0u;
    integrator_        = 0.0;
    loss_announced_    = true;

    clock_.OrPendingEvent(CLK_EV::EXT_LOST);

    switch (loss_policy_)
    {
        case ClockLossPolicy::Freewheel:
            break;
        case ClockLossPolicy::Freeze:
            clock_.SetTicksPerUs(0.0);
            break;
        case ClockLossPolicy::Stop:
            clock_.Stop();
            break;
    }
}

} // namespace alchemy
