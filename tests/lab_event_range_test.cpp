// Equivalence of the range-based event queries with the original full scans
// of the event ring (find_event_trigger, digital scope entry level and
// measure_digital_pulses on the visible subrange).
#include "lab/AnalogTrigger.hpp"
#include "lab/DigitalPulseMeasurements.hpp"
#include "lab/EventRange.hpp"

#include <gtest/gtest.h>

#include <optional>
#include <random>
#include <vector>

namespace {

using ma17::EmulatorEvent;
using ma17::EmulatorEventType;

std::vector<EmulatorEvent> random_events(std::mt19937 &rng, std::size_t count) {
    std::uniform_int_distribution<int> type(0, 5), channel(0, 1), step(0, 40),
        boolean(0, 1);
    constexpr EmulatorEventType types[] = {
        EmulatorEventType::IgnitionPin, EmulatorEventType::InjectorPin,
        EmulatorEventType::Spark,       EmulatorEventType::Combustion,
        EmulatorEventType::Misfire,     EmulatorEventType::LampCandidate};
    std::vector<EmulatorEvent> events(count);
    long long tick = std::uniform_int_distribution<long long>(0, 1000)(rng);
    for (auto &event : events) {
        tick += step(rng); // nondecreasing, with repeated ticks
        event.tick = tick;
        event.type = types[type(rng)];
        event.channel = static_cast<unsigned>(channel(rng));
        event.high = boolean(rng) != 0;
        event.pair_index = static_cast<unsigned>(channel(rng));
    }
    return events;
}

// The scan the trigger used before (front to back, break past last_tick).
std::optional<long long> reference_trigger(std::span<const EmulatorEvent> events,
                                           lab::EventTriggerSource source,
                                           lab::TriggerSlope slope,
                                           long long first, long long last,
                                           lab::TriggerOccurrence occurrence) {
    if (first > last)
        return std::nullopt;
    std::optional<long long> latest;
    for (const auto &event : events) {
        if (event.tick < first)
            continue;
        if (event.tick > last)
            break;
        const bool pin_edge = event.high == (slope == lab::TriggerSlope::Rising);
        using S = lab::EventTriggerSource;
        const bool matched =
            (source == S::Ignition0 && event.type == EmulatorEventType::IgnitionPin &&
             event.channel == 0 && pin_edge) ||
            (source == S::Ignition1 && event.type == EmulatorEventType::IgnitionPin &&
             event.channel == 1 && pin_edge) ||
            (source == S::Injector && event.type == EmulatorEventType::InjectorPin &&
             pin_edge) ||
            (source == S::Spark14 && event.type == EmulatorEventType::Spark &&
             event.pair_index == 0) ||
            (source == S::Spark23 && event.type == EmulatorEventType::Spark &&
             event.pair_index == 1);
        if (matched) {
            latest = event.tick;
            if (occurrence == lab::TriggerOccurrence::First)
                return latest;
        }
    }
    return latest;
}

bool digital_matches(const EmulatorEvent &event, unsigned channel) {
    return channel == 0 ? event.type == EmulatorEventType::InjectorPin
                        : event.type == EmulatorEventType::IgnitionPin &&
                              event.channel == channel - 1;
}

} // namespace

TEST(EventRange, MatchesTickFilter) {
    std::mt19937 rng(1);
    for (int round = 0; round < 2000; ++round) {
        const auto events = random_events(rng, rng() % 300);
        const long long hi = events.empty() ? 100 : events.back().tick + 50;
        std::uniform_int_distribution<long long> at(-50, hi);
        long long first = at(rng), last = at(rng);
        const auto range = lab::events_in_tick_range(events, first, last);
        std::vector<long long> expected, got;
        for (const auto &event : events)
            if (event.tick >= first && event.tick <= last)
                expected.push_back(event.tick);
        for (const auto &event : range)
            got.push_back(event.tick);
        ASSERT_EQ(expected, got);
        // Always a view into the same array (the digital scope relies on it).
        ASSERT_TRUE(range.data() >= events.data() &&
                    range.data() <= events.data() + events.size());
    }
}

TEST(EventRange, TriggerEqualsFullScan) {
    std::mt19937 rng(2);
    for (int round = 0; round < 5000; ++round) {
        const auto events = random_events(rng, rng() % 400);
        const long long hi = events.empty() ? 100 : events.back().tick + 50;
        std::uniform_int_distribution<long long> at(-50, hi);
        const long long first = at(rng), last = at(rng);
        for (int source = 0; source < 5; ++source)
            for (const auto slope : {lab::TriggerSlope::Rising, lab::TriggerSlope::Falling})
                for (const auto occurrence : {lab::TriggerOccurrence::First,
                                              lab::TriggerOccurrence::Latest}) {
                    const auto s = static_cast<lab::EventTriggerSource>(source);
                    ASSERT_EQ(reference_trigger(events, s, slope, first, last, occurrence),
                              lab::find_event_trigger(events, s, slope, first, last,
                                                      occurrence));
                }
    }
}

TEST(EventRange, DigitalScopeEntryLevelAndPulsesEqualFullScan) {
    std::mt19937 rng(3);
    for (int round = 0; round < 5000; ++round) {
        const auto events = random_events(rng, rng() % 400);
        const long long hi = events.empty() ? 100 : events.back().tick + 50;
        std::uniform_int_distribution<long long> at(0, hi);
        long long first = at(rng), last = at(rng);
        if (first > last)
            std::swap(first, last);
        const std::span<const EmulatorEvent> all(events);
        const auto visible = lab::events_in_tick_range(all, first, last);
        for (unsigned channel = 0; channel < 3; ++channel) {
            // Before: last matching event with tick < first, from a full scan.
            std::optional<bool> expected_level;
            for (const auto &event : events)
                if (digital_matches(event, channel) && event.tick <= last &&
                    event.tick < first)
                    expected_level = event.high;
            // After: reverse search from the start of the visible range.
            std::optional<bool> level;
            const auto rend = std::make_reverse_iterator(all.data());
            const auto before = std::find_if(
                std::make_reverse_iterator(visible.data()), rend,
                [channel](const EmulatorEvent &e) { return digital_matches(e, channel); });
            if (before != rend)
                level = before->high;
            ASSERT_EQ(expected_level, level);

            const auto a = lab::measure_digital_pulses(all, channel, first, last);
            const auto b = lab::measure_digital_pulses(visible, channel, first, last);
            ASSERT_EQ(a.high_ticks, b.high_ticks);
            ASSERT_EQ(a.cycle_high_ticks, b.cycle_high_ticks);
            ASSERT_EQ(a.low_ticks, b.low_ticks);
            ASSERT_EQ(a.period_ticks, b.period_ticks);
            ASSERT_EQ(a.duty_percent, b.duty_percent);
        }
    }
}
