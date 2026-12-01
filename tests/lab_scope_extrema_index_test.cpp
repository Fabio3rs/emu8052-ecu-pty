// The chunked extrema index must reproduce the per-sample
// min/max column decimation exactly (same indices, same order) and the SNAP
// interval extrema, for any visible subrange, column count, gaps, invalid
// samples and incremental/truncated updates.
#include "lab/ScopeDecimation.hpp"
#include "lab/ScopeExtremaIndex.hpp"

#include <gtest/gtest.h>

#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>
#include <random>
#include <vector>

namespace {

// Iterator advanced by an unsigned index (the project builds with
// -Wsign-conversion).
template <typename It> It at(It it, std::size_t offset) {
    return it + static_cast<std::ptrdiff_t>(offset);
}

constexpr std::size_t kChannels = 3;
constexpr long long kMaxGap = 247500;

struct Sample {
    long long tick = 0;
    double values[kChannels]{};
};

std::vector<Sample> make_samples(std::mt19937_64 &rng, std::size_t count) {
    std::vector<Sample> samples;
    samples.reserve(count);
    std::uniform_int_distribution<int> step(400, 600);
    std::uniform_int_distribution<int> event(0, 999);
    std::normal_distribution<double> noise(0.0, 1.0);
    long long tick = 1000;
    double walk = 0.0;
    for (std::size_t i = 0; i < count; ++i) {
        const int e = event(rng);
        tick += step(rng);
        if (e < 3)
            tick += 300000; // gap > kMaxGap
        else if (e < 8)
            tick += 100000; // sparse (archive-like) spacing
        walk += noise(rng);
        Sample s;
        s.tick = tick;
        // ch0: smooth walk (repeated values via rounding -> ties).
        s.values[0] = std::round(walk * 4.0) / 4.0;
        // ch1: walk with invalid stretches.
        s.values[1] = (i / 37) % 11 == 3 || e > 990
                          ? std::numeric_limits<double>::quiet_NaN()
                          : walk * 2.0 + noise(rng);
        // ch2: step signal (many equal values, ADC-like).
        s.values[2] = static_cast<double>((i / 50) % 4);
        samples.push_back(s);
    }
    return samples;
}

void fill(const Sample &sample, double *row) {
    for (std::size_t c = 0; c < kChannels; ++c)
        row[c] = sample.values[c];
}

std::vector<std::size_t> reference(const std::vector<Sample> &samples,
                                   std::size_t begin, std::size_t end,
                                   long long first_tick, long long last_tick,
                                   int columns, std::size_t channel) {
    const std::vector<Sample> visible(at(samples.begin(), begin),
                                      at(samples.begin(), end));
    return lab::decimate_scope_samples(
        visible, first_tick, last_tick, columns, kMaxGap,
        [channel](const Sample &s) -> std::optional<double> {
            const double v = s.values[channel];
            if (!std::isfinite(v))
                return std::nullopt;
            return v;
        });
}

void expect_equivalent(const lab::ScopeExtremaIndex<kChannels> &index,
                       const std::vector<Sample> &samples, std::size_t begin,
                       std::size_t end, long long first_tick,
                       long long last_tick, int columns) {
    std::vector<std::size_t> got;
    for (std::size_t c = 0; c < kChannels; ++c) {
        index.decimate(begin, end, first_tick, last_tick, columns, kMaxGap, c,
                       got);
        ASSERT_EQ(got, reference(samples, begin, end, first_tick, last_tick,
                                 columns, c))
            << "channel=" << c << " begin=" << begin << " end=" << end
            << " columns=" << columns;
    }
    long long lo = std::numeric_limits<long long>::max();
    long long hi = 0;
    for (std::size_t i = begin + 1; i < end; ++i) {
        const long long d = samples[i].tick - samples[i - 1].tick;
        if (d > 0) {
            lo = std::min(lo, d);
            hi = std::max(hi, d);
        }
    }
    const auto range = index.intervals(begin, end);
    EXPECT_EQ(range.min_interval, lo);
    EXPECT_EQ(range.max_interval, hi);
}

TEST(ScopeExtremaIndex, MatchesPerSampleScan) {
    std::mt19937_64 rng(1234);
    const auto samples = make_samples(rng, 20000);
    lab::ScopeExtremaIndex<kChannels> index;
    int owner = 0;
    index.sync(samples, &owner, 1, 0, fill);
    ASSERT_EQ(index.size(), samples.size());
    std::uniform_int_distribution<std::size_t> pick(0, samples.size());
    for (const int columns : {1, 7, 64, 333, 1000, 1920, 50000}) {
        // Whole range, and random subranges (window edges mid-chunk).
        expect_equivalent(index, samples, 0, samples.size(),
                          samples.front().tick, samples.back().tick, columns);
        for (int trial = 0; trial < 20; ++trial) {
            std::size_t a = pick(rng), b = pick(rng);
            if (a > b)
                std::swap(a, b);
            if (a == b)
                continue;
            const long long first = samples[a].tick - (trial % 3) * 700;
            const long long last =
                samples[b - 1].tick + (trial % 2) * 1300;
            expect_equivalent(index, samples, a, b, first, last, columns);
            // Tick range narrower than the subrange (filtering inside).
            if (b - a > 10)
                expect_equivalent(index, samples, a, b, samples[a + 3].tick,
                                  samples[b - 4].tick, columns);
        }
    }
}

TEST(ScopeExtremaIndex, IncrementalAppendAndTruncation) {
    std::mt19937_64 rng(99);
    auto all = make_samples(rng, 9000);
    std::vector<Sample> storage;
    lab::ScopeExtremaIndex<kChannels> index;
    int owner = 0;
    std::uint64_t revision = 1;
    std::size_t cursor = 0;
    std::uniform_int_distribution<std::size_t> batch(1, 90);
    int step = 0;
    while (cursor < all.size()) {
        const std::size_t n = std::min(batch(rng), all.size() - cursor);
        storage.insert(storage.end(), at(all.begin(), cursor),
                       at(all.begin(), cursor + n));
        cursor += n;
        std::size_t stable = 0;
        lab::ScopeIndexSplice splice;
        if (++step % 17 == 0 && storage.size() > 300) {
            // Cache compaction: [k, m) replaced by a subset, tail moved down.
            const std::size_t k =
                storage.size() / 4 + static_cast<std::size_t>(step % 7);
            const std::size_t m = k + (storage.size() - k) / 2;
            std::vector<Sample> rebuilt(storage.begin(), at(storage.begin(), k));
            for (std::size_t i = k; i < m; i += 3)
                rebuilt.push_back(storage[i]);
            const std::size_t kept = rebuilt.size() - k;
            rebuilt.insert(rebuilt.end(), at(storage.begin(), m), storage.end());
            // Plus samples the index has not seen yet.
            const std::size_t extra = std::min<std::size_t>(5, all.size() - cursor);
            rebuilt.insert(rebuilt.end(), at(all.begin(), cursor),
                           at(all.begin(), cursor + extra));
            cursor += extra;
            storage.swap(rebuilt);
            stable = k;
            // Every 3rd compaction lies about the replaced range: the index
            // must detect it and fall back to re-reading from stable_prefix.
            splice = {true, step % 3 == 0 ? m + 1 : m, kept};
            ++revision;
        } else if (step % 25 == 0 && storage.size() > 300) {
            // Compaction-like mutation: drop every other sample after k.
            const std::size_t k = storage.size() / 3;
            std::vector<Sample> rebuilt(storage.begin(), at(storage.begin(), k));
            for (std::size_t i = k; i < storage.size(); i += 2)
                rebuilt.push_back(storage[i]);
            storage.swap(rebuilt);
            stable = k;
            ++revision;
        } else if (step % 41 == 0) {
            // Front erase: nothing stays stable.
            storage.erase(storage.begin(),
                          at(storage.begin(), storage.size() / 4));
            ++revision;
        }
        index.sync(storage, &owner, revision, stable, fill, splice);
        ASSERT_EQ(index.size(), storage.size());
        expect_equivalent(index, storage, 0, storage.size(),
                          storage.front().tick, storage.back().tick, 800);
        if (storage.size() > 130)
            expect_equivalent(index, storage, storage.size() / 2 + 5,
                              storage.size(), storage[storage.size() / 2 + 5].tick,
                              storage.back().tick + 990000, 211);
    }
}

TEST(ScopeExtremaIndex, AlignedSpliceKeepsTailSummaries) {
    // SimSession shrinks the storage by a multiple of 64 so the index can
    // shift the tail's chunk summaries; also cover multiples of 8 only (the
    // sub-chunk level shifts, the chunk level recomputes) and ragged counts.
    std::mt19937_64 rng(4242);
    auto all = make_samples(rng, 60000);
    std::vector<Sample> storage(all.begin(), all.begin() + 9000);
    std::size_t cursor = storage.size();
    lab::ScopeExtremaIndex<kChannels> index;
    int owner = 0;
    std::uint64_t revision = 1;
    index.sync(storage, &owner, revision, 0, fill);
    std::uniform_int_distribution<int> stride(2, 40);
    for (int step = 0; step < 60 && cursor + 2000 < all.size(); ++step) {
        const std::size_t grow = 500 + static_cast<std::size_t>(step) * 37 % 900;
        storage.insert(storage.end(), at(all.begin(), cursor),
                       at(all.begin(), cursor + grow));
        cursor += grow;
        index.sync(storage, &owner, revision, 0, fill);
        const std::size_t k = storage.size() / 5 + static_cast<std::size_t>(step) * 13 % 200;
        std::size_t m = k + storage.size() / 3 + static_cast<std::size_t>(step) % 64;
        const int every = stride(rng);
        const std::size_t align = step % 3 == 0 ? 64 : step % 3 == 1 ? 8 : 1;
        const auto kept_of = [&](std::size_t end) {
            return (end - k + static_cast<std::size_t>(every) - 1) /
                   static_cast<std::size_t>(every);
        };
        while ((m - k - kept_of(m)) % align != 0)
            --m;
        const std::size_t removed = m - k - kept_of(m);
        ASSERT_EQ(removed % align, 0U);
        std::vector<Sample> rebuilt(storage.begin(), at(storage.begin(), k));
        for (std::size_t i = k; i < m; i += static_cast<std::size_t>(every))
            rebuilt.push_back(storage[i]);
        const std::size_t kept = rebuilt.size() - k;
        rebuilt.insert(rebuilt.end(), at(storage.begin(), m), storage.end());
        storage.swap(rebuilt);
        ++revision;
        index.sync(storage, &owner, revision, k, fill,
                   lab::ScopeIndexSplice{true, m, kept});
        ASSERT_EQ(index.size(), storage.size());
        lab::ScopeExtremaIndex<kChannels> fresh;
        fresh.sync(storage, &owner, 1, 0, fill);
        for (const int columns : {1, 5, 64, 800, 1920}) {
            expect_equivalent(index, storage, 0, storage.size(),
                              storage.front().tick, storage.back().tick,
                              columns);
            const std::size_t a = k > 70 ? k - 70 : 0;
            expect_equivalent(index, storage, a, storage.size(),
                              storage[a].tick, storage.back().tick, columns);
            // Same decimation as an index built from scratch.
            std::vector<std::size_t> got, want;
            for (std::size_t c = 0; c < kChannels; ++c) {
                index.decimate(0, storage.size(), storage.front().tick,
                               storage.back().tick, columns, kMaxGap, c, got);
                fresh.decimate(0, storage.size(), storage.front().tick,
                               storage.back().tick, columns, kMaxGap, c, want);
                ASSERT_EQ(got, want);
            }
        }
    }
}

TEST(ScopeExtremaIndex, MissedRevisionsForceRebuild) {
    std::mt19937_64 rng(7);
    auto a = make_samples(rng, 3000);
    auto b = a;
    for (auto &s : b)
        s.values[0] = -s.values[0];
    lab::ScopeExtremaIndex<kChannels> index;
    int owner = 0;
    index.sync(a, &owner, 5, 0, fill);
    // Same ticks, different values, revision jumped by 2: must not reuse.
    index.sync(b, &owner, 7, b.size(), fill);
    expect_equivalent(index, b, 0, b.size(), b.front().tick, b.back().tick,
                      500);
    // Null owner always rebuilds.
    index.sync(a, nullptr, 7, a.size(), fill);
    expect_equivalent(index, a, 0, a.size(), a.front().tick, a.back().tick,
                      500);
}

} // namespace
