/**
 * @file clock_events.h
 * @brief Constant-time boundary counting for linear and cyclic timelines.
 */

#ifndef ALCHEMY_CONTROL_CLOCK_EVENTS_H
#define ALCHEMY_CONTROL_CLOCK_EVENTS_H

#include <cstdint>

namespace alchemy
{

struct ClockStepBatch
{
    uint64_t count = 0;
    uint64_t first = 0;
    uint64_t last = 0;
};

// Open at the old position, closed at the new position. A backward position
// here means uint64 counter wrap; explicit seeks pass their new anchor instead.
ClockStepBatch ClockStepsBetween(uint64_t before, uint64_t after, uint64_t period,
                                 uint64_t offset = 0);

/** Count travel through a configured position cycle, including repeated wraps. */
ClockStepBatch ClockStepsThroughCycle(uint64_t before, uint64_t ticks, uint64_t cycle,
                                      uint64_t period, uint64_t offset = 0);

} // namespace alchemy
#endif
