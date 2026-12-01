#pragma once

#include "ma17/EmulatorEvent.hpp"

#include <algorithm>
#include <span>

namespace lab {

// Events with first_tick <= tick <= last_tick. The emulator emits events with
// the current tick, so the event ring is ordered by tick: two binary searches
// replace a scan of the whole ring (65 536 events) per query.
inline std::span<const ma17::EmulatorEvent>
events_in_tick_range(std::span<const ma17::EmulatorEvent> events,
                     long long first_tick, long long last_tick) {
    if (first_tick > last_tick)
        return events.last(0); // empty, but still a view into `events`
    const auto begin = std::lower_bound(
        events.begin(), events.end(), first_tick,
        [](const ma17::EmulatorEvent &event, long long tick) {
            return event.tick < tick;
        });
    const auto end = std::upper_bound(
        begin, events.end(), last_tick,
        [](long long tick, const ma17::EmulatorEvent &event) {
            return tick < event.tick;
        });
    return {begin, end};
}

} // namespace lab
