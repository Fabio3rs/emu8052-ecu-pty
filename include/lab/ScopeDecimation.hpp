#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <vector>

namespace lab {

inline bool scope_value_is_finite(double value) noexcept {
    // IEEE-754: (v - v) == 0.0 iff v is finite (false for NaN, +Inf, -Inf),
    // avoiding a CRT fpclassify/_dtest call in hot sample loops.
    return (value - value) == 0.0;
}

template <typename Samples, typename Value>
void decimate_scope_samples_into(
    const Samples &samples, long long first_tick,
    long long last_tick, int columns, long long max_gap_ticks,
    Value value_of, std::vector<std::size_t> &selected) {
    selected.clear();
    if (columns <= 0 || last_tick < first_tick || samples.empty())
        return;
    const std::size_t reserve_count = std::min<std::size_t>(
        samples.size(), static_cast<std::size_t>(columns) * 4U + 8U);
    if (selected.capacity() < reserve_count)
        selected.reserve(reserve_count);
    int bucket = -1;
    std::size_t first = 0;
    std::size_t last = 0;
    std::size_t minimum = 0;
    std::size_t maximum = 0;
    double low = 0.0;
    double high = 0.0;
    bool previous_valid = false;
    long long previous_tick = 0;
    const auto flush = [&]() {
        if (bucket < 0)
            return;
        // Invariant: first <= minimum <= last and first <= maximum <= last.
        const std::size_t mid1 = minimum < maximum ? minimum : maximum;
        const std::size_t mid2 = minimum < maximum ? maximum : minimum;
        selected.push_back(first);
        if (mid1 > first)
            selected.push_back(mid1);
        if (mid2 > mid1)
            selected.push_back(mid2);
        if (last > mid2)
            selected.push_back(last);
        bucket = -1;
    };
    const double span = static_cast<double>(
        std::max(1LL, last_tick - first_tick));
    const double col_scale = static_cast<double>(columns) / span;
    const int max_col = columns - 1;
    const std::size_t sample_count = samples.size();
    for (std::size_t index = 0; index < sample_count; ++index) {
        const auto &sample = samples[index];
        const long long tick = sample.tick;
        if (tick < first_tick || tick > last_tick)
            continue;
        const auto value = value_of(sample);
        if (!value || !scope_value_is_finite(*value)) {
            flush();
            if (previous_valid)
                selected.push_back(index);
            previous_valid = false;
            continue;
        }
        const double v = *value;
        if (previous_valid &&
            (tick <= previous_tick || tick - previous_tick > max_gap_ticks))
            flush();
        int column = static_cast<int>(
            static_cast<double>(tick - first_tick) * col_scale);
        if (column < 0)
            column = 0;
        else if (column > max_col)
            column = max_col;
        if (bucket != column) {
            flush();
            bucket = column;
            first = minimum = maximum = index;
            low = high = v;
        }
        last = index;
        if (v < low) {
            low = v;
            minimum = index;
        }
        if (v > high) {
            high = v;
            maximum = index;
        }
        previous_tick = tick;
        previous_valid = true;
    }
    flush();
}

template <typename Samples, typename Value>
std::vector<std::size_t> decimate_scope_samples(
    const Samples &samples, long long first_tick,
    long long last_tick, int columns, long long max_gap_ticks,
    Value value_of) {
    std::vector<std::size_t> selected;
    decimate_scope_samples_into(samples, first_tick, last_tick, columns,
                                max_gap_ticks, std::move(value_of), selected);
    return selected;
}

} // namespace lab
