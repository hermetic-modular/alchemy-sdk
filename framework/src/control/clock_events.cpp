/**
 * @file clock_events.cpp
 * @brief Clock boundary counting — see clock_events.h.
 */

#include "alchemy/control/clock_events.h"

#include <limits>

namespace alchemy {

namespace {

// Closed ranges exclude a full uint64 cycle, whose count cannot fit uint64.
ClockStepBatch InRange(uint64_t first, uint64_t last, uint64_t period, uint64_t offset)
{
    if (first > last) return {};
    const uint64_t phase = first % period;
    const uint64_t distance = phase <= offset ? offset - phase : period - (phase - offset);
    if (distance > last - first) return {};
    const uint64_t boundary = first + distance;
    const uint64_t count = (last - boundary) / period + 1;
    return {count, boundary, boundary + (count - 1) * period};
}

ClockStepBatch Join(ClockStepBatch first, ClockStepBatch second)
{
    if (!first.count) return second;
    if (second.count) {
        first.count += second.count;
        first.last = second.last;
    }
    return first;
}

} // namespace

ClockStepBatch ClockStepsBetween(uint64_t before, uint64_t after, uint64_t period,
                                 uint64_t offset)
{
    if (!period || offset >= period || before == after) return {};
    if (after > before) return InRange(before + 1, after, period, offset);
    const auto maximum = std::numeric_limits<uint64_t>::max();
    const auto first = before == maximum ? ClockStepBatch{}
                                        : InRange(before + 1, maximum, period, offset);
    return Join(first, InRange(0, after, period, offset));
}

ClockStepBatch ClockStepsThroughCycle(uint64_t before, uint64_t ticks, uint64_t cycle,
                                      uint64_t period, uint64_t offset)
{
    if (!ticks || !cycle || !period || offset >= period) return {};
    before %= cycle;
    const uint64_t whole_cycles = ticks / cycle;
    const uint64_t remainder = ticks % cycle;
    const uint64_t to_wrap = cycle - before;
    const bool wrapped = remainder >= to_wrap;
    const uint64_t after = wrapped ? remainder - to_wrap : before + remainder;
    auto tail = wrapped ? Join(InRange(before + 1, cycle - 1, period, offset),
                               InRange(0, after, period, offset))
                        : InRange(before + 1, after, period, offset);
    if (!whole_cycles) return tail;

    // Each complete rotation visits every cycle position once. Count those
    // rotations arithmetically, then use the remainder for the final position.
    const auto all = InRange(0, cycle - 1, period, offset);
    if (!all.count) return {};
    const auto first_half = InRange(before + 1, cycle - 1, period, offset);
    const auto last_half = InRange(0, after, period, offset);
    return {whole_cycles * all.count + tail.count,
            first_half.count ? first_half.first : all.first,
            last_half.count ? last_half.last : all.last};
}

} // namespace alchemy
