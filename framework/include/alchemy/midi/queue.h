/**
 * @file midi/queue.h
 * @brief Compatibility include for the shared alchemy::Queue template.
 *
 * Retained only for source compatibility with the old MIDI include path and
 * namespace. Future cleanup should migrate MIDI, USB, and HostLink consumers
 * to alchemy/util/queue.h and alchemy::Queue. Keep this shim until external
 * consumers have also migrated.
 */

#pragma once

#include "alchemy/util/queue.h"

namespace alchemy::midi {
using alchemy::Queue;
} // namespace alchemy::midi
