#pragma once

// Chunked SoA extrema index for the analog scope.
//
// Mirrors a snapshot stream (the scope's SnapshotWindowCache storage) as:
//   * per-sample SoA: ticks plus one double per channel (NaN = invalid), and
//   * per 64-sample chunk: tick range, consecutive-tick interval extrema and,
//     per channel, {min, max, first-occurrence offsets, valid count}.
// The index is updated incrementally (only newly appended samples are read
// from the ~1 KB AoS snapshots) and answers min/max column decimation in
// O(chunks + boundary samples) with output identical, index for index, to the
// per-sample scan in decimate_fast_into / decimate_scope_samples_into.

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

namespace lab {

inline constexpr std::size_t kScopeChunkSize = 64;
// Second summary level: when a 64-sample chunk straddles a pixel column (or
// is otherwise not reducible as a whole), its 8-sample sub-chunks are tried
// before falling back to per-sample work, so a column boundary costs <= 8
// sample visits instead of 64.
inline constexpr std::size_t kScopeSubChunkSize = 8;
static_assert(kScopeChunkSize % kScopeSubChunkSize == 0);

// The per-sample bucket step runs ~10^4 times per frame; MSVC left it out of
// line (and this project defines __forceinline=inline), so ask explicitly.
#if defined(_MSC_VER) && !defined(__clang__)
#define LAB_SCOPE_FORCE_INLINE [[msvc::forceinline]] inline
#elif defined(__GNUC__) || defined(__clang__)
#define LAB_SCOPE_FORCE_INLINE [[gnu::always_inline]] inline
#else
#define LAB_SCOPE_FORCE_INLINE inline
#endif

// Column-bucket min/max decimation state shared by the brute-force scans and
// the chunked index (one definition keeps the two bit-for-bit equivalent).
struct ScopeBucketState {
    int bucket = -1;
    int max_col = 0;
    double col_scale = 0.0;
    std::size_t first = 0;
    std::size_t last = 0;
    std::size_t minimum = 0;
    std::size_t maximum = 0;
    double low = 0.0;
    double high = 0.0;
    long long previous_tick = 0;
    bool previous_valid = false;

    LAB_SCOPE_FORCE_INLINE int column_of(double rel_tick_d) const {
        int column = static_cast<int>(rel_tick_d * col_scale);
        if (column < 0)
            column = 0;
        else if (column > max_col)
            column = max_col;
        return column;
    }

    LAB_SCOPE_FORCE_INLINE void flush(std::vector<std::size_t> &out) {
        if (bucket < 0)
            return;
        // Invariant: first <= minimum <= last and first <= maximum <= last.
        const std::size_t mid1 = minimum < maximum ? minimum : maximum;
        const std::size_t mid2 = minimum < maximum ? maximum : minimum;
        out.push_back(first);
        if (mid1 > first)
            out.push_back(mid1);
        if (mid2 > mid1)
            out.push_back(mid2);
        if (last > mid2)
            out.push_back(last);
        bucket = -1;
    }

    LAB_SCOPE_FORCE_INLINE void push_invalid(std::size_t index,
                                             std::vector<std::size_t> &out) {
        flush(out);
        if (previous_valid)
            out.push_back(index);
        previous_valid = false;
    }

    LAB_SCOPE_FORCE_INLINE void push_valid(std::size_t index, long long tick,
                           double rel_tick_d, double v,
                           long long max_gap_ticks,
                           std::vector<std::size_t> &out) {
        if (previous_valid &&
            (tick <= previous_tick || tick - previous_tick > max_gap_ticks))
            flush(out);
        const int column = column_of(rel_tick_d);
        if (bucket != column) {
            flush(out);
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

    // Equivalent to push_valid over a run of samples that are all valid, all
    // in `column`, with no internal gap > max_gap_ticks, whose minimum (first
    // occurrence) is min_val at min_index and maximum is max_val at max_index.
    inline void push_run(std::size_t first_index, long long first_tick,
                         std::size_t last_index, long long last_tick,
                         int column, std::size_t min_index, double min_val,
                         std::size_t max_index, double max_val,
                         long long max_gap_ticks,
                         std::vector<std::size_t> &out) {
        if (previous_valid && (first_tick <= previous_tick ||
                               first_tick - previous_tick > max_gap_ticks))
            flush(out);
        if (bucket != column) {
            flush(out);
            bucket = column;
            first = first_index;
            low = min_val;
            minimum = min_index;
            high = max_val;
            maximum = max_index;
        } else {
            // Strict comparisons keep the first occurrence, as the scan does.
            if (min_val < low) {
                low = min_val;
                minimum = min_index;
            }
            if (max_val > high) {
                high = max_val;
                maximum = max_index;
            }
        }
        last = last_index;
        previous_tick = last_tick;
        previous_valid = true;
    }
};

// Describes a storage mutation in which samples [stable_prefix, old_end) were
// replaced by `new_count` samples that are a tick-ordered subset of them (the
// snapshot cache compacting raw samples to their archive extrema) and the
// tail moved down. Lets the index reuse its per-sample values instead of
// re-reading the moved snapshots.
struct ScopeIndexSplice {
    bool valid = false;
    std::size_t old_end = 0;
    std::size_t new_count = 0;
};

template <std::size_t Channels> class ScopeExtremaIndex {
  public:
    struct ChunkHeader {
        long long first_tick = 0;
        long long last_tick = 0;
        // Extrema of positive tick deltas between consecutive samples inside
        // the chunk (max = 0 / min = LLONG_MAX when there are none).
        long long min_interval = std::numeric_limits<long long>::max();
        long long max_interval = 0;
        bool strictly_increasing = true;
    };
    struct ChannelExtrema {
        double min_val = 0.0;
        double max_val = 0.0;
        std::uint8_t min_rel = 0; // first occurrence of min_val
        std::uint8_t max_rel = 0; // first occurrence of max_val
        std::uint8_t valid_count = 0;
    };
    struct IntervalRange {
        long long min_interval = std::numeric_limits<long long>::max();
        long long max_interval = 0;
    };

    std::size_t size() const { return ticks_.size(); }
    std::uint64_t revision() const { return revision_; }
    const void *owner() const { return owner_; }

    void clear() {
        ticks_.clear();
        for (auto &values : values_)
            values.clear();
        resize_summaries(0);
    }

    // Brings the index in line with `storage`. `owner`/`revision`/
    // `stable_prefix` describe the storage's mutation history (see
    // SimSession::SnapshotWindowCache); owner == nullptr forces a rebuild.
    // fill(sample, double *values) writes Channels values, NaN when invalid.
    template <typename Samples, typename Fill>
    void sync(const Samples &storage, const void *owner, std::uint64_t revision,
              std::size_t stable_prefix, Fill &&fill,
              const ScopeIndexSplice &splice = {}) {
        std::size_t keep = size();
        bool spliced = false;
        if (owner == nullptr || owner != owner_) {
            keep = 0;
        } else if (revision != revision_) {
            if (revision != revision_ + 1)
                keep = 0;
            else if (splice.valid &&
                     try_splice(storage, stable_prefix, splice))
                spliced = true;
            else
                keep = std::min(keep, stable_prefix);
        }
        if (!spliced && keep > storage.size())
            keep = 0;
        owner_ = owner;
        revision_ = revision;
        if (!spliced)
            truncate(keep - keep % kScopeChunkSize);
        const std::size_t count = storage.size();
        if (ticks_.capacity() < count)
            reserve(count + count / 2);
        std::array<double, Channels> row{};
        for (std::size_t index = size(); index < count; ++index) {
            const auto &sample = storage[index];
            fill(sample, row.data());
            append(static_cast<long long>(sample.tick), row);
        }
    }

    // Min/max column decimation of `channel` over storage samples
    // [begin, end) restricted to [first_tick, last_tick]. Output indices are
    // relative to `begin`, exactly as decimate_fast_into over that subspan.
    void decimate(std::size_t begin, std::size_t end, long long first_tick,
                  long long last_tick, int columns, long long max_gap_ticks,
                  std::size_t channel, std::vector<std::size_t> &out) const {
        out.clear();
        end = std::min(end, size());
        if (columns <= 0 || last_tick < first_tick || begin >= end ||
            channel >= Channels)
            return;
        const std::size_t want = std::min<std::size_t>(
            end - begin, static_cast<std::size_t>(columns) * 4U + 8U);
        if (out.capacity() < want)
            out.reserve(want);
        const double span =
            static_cast<double>(std::max(1LL, last_tick - first_tick));
        ScopeBucketState st{};
        st.max_col = columns - 1;
        st.col_scale = static_cast<double>(columns) / span;
        const long long *const ticks = ticks_.data();
        const double *const values = values_[channel].data();
        const ChannelExtrema *const extrema = extrema_[channel].data();
        const ChannelExtrema *const sub_extrema = sub_extrema_[channel].data();
        // Reduces a whole summarized block [block_begin, block_begin + n) in
        // O(1) when that is exactly what the per-sample scan would do.
        const auto reduce_block = [&](const ChunkHeader &header,
                                      const ChannelExtrema &ext,
                                      std::size_t block_begin,
                                      std::size_t n) -> bool {
            if (header.first_tick < first_tick || header.last_tick > last_tick)
                return false;
            if (ext.valid_count == 0) {
                // All invalid: only the first sample can emit (the end of a
                // preceding valid run); the rest are no-ops.
                st.push_invalid(block_begin - begin, out);
                return true;
            }
            if (ext.valid_count != n || !header.strictly_increasing ||
                header.max_interval > max_gap_ticks)
                return false;
            const int column =
                st.column_of(static_cast<double>(header.first_tick - first_tick));
            if (column != st.column_of(static_cast<double>(header.last_tick -
                                                           first_tick)))
                return false;
            st.push_run(block_begin - begin, header.first_tick,
                        block_begin + n - 1 - begin, header.last_tick, column,
                        block_begin + ext.min_rel - begin, ext.min_val,
                        block_begin + ext.max_rel - begin, ext.max_val,
                        max_gap_ticks, out);
            return true;
        };
        const auto scan = [&](std::size_t from, std::size_t to) {
            for (std::size_t index = from; index < to; ++index) {
                const long long tick = ticks[index];
                if (tick < first_tick || tick > last_tick)
                    continue;
                const double v = values[index];
                if ((v - v) == 0.0)
                    st.push_valid(index - begin, tick,
                                  static_cast<double>(tick - first_tick), v,
                                  max_gap_ticks, out);
                else
                    st.push_invalid(index - begin, out);
            }
        };
        std::size_t index = begin;
        while (index < end) {
            const std::size_t chunk = index / kScopeChunkSize;
            const std::size_t chunk_begin = chunk * kScopeChunkSize;
            const std::size_t chunk_end =
                std::min(chunk_begin + kScopeChunkSize, size());
            const std::size_t stop = std::min(chunk_end, end);
            if (index == chunk_begin && stop == chunk_end &&
                reduce_block(headers_[chunk], extrema[chunk], chunk_begin,
                             chunk_end - chunk_begin)) {
                index = stop;
                continue;
            }
            while (index < stop) {
                const std::size_t sub = index / kScopeSubChunkSize;
                const std::size_t sub_begin = sub * kScopeSubChunkSize;
                const std::size_t sub_end =
                    std::min(sub_begin + kScopeSubChunkSize, size());
                const std::size_t sub_stop = std::min(sub_end, stop);
                if (index != sub_begin || sub_stop != sub_end ||
                    !reduce_block(sub_headers_[sub], sub_extrema[sub],
                                  sub_begin, sub_end - sub_begin))
                    scan(index, sub_stop);
                index = sub_stop;
            }
        }
        st.flush(out);
    }

    // Extrema of positive tick deltas between consecutive samples in
    // storage [begin, end).
    IntervalRange intervals(std::size_t begin, std::size_t end) const {
        IntervalRange range;
        end = std::min(end, size());
        if (begin + 1 >= end)
            return range;
        const auto add = [&range](long long interval) {
            if (interval > 0) {
                range.min_interval = std::min(range.min_interval, interval);
                range.max_interval = std::max(range.max_interval, interval);
            }
        };
        const auto add_chunk = [&add](const ChunkHeader &header) {
            if (header.max_interval > 0) {
                add(header.min_interval);
                add(header.max_interval);
            }
        };
        std::size_t index = begin + 1; // pair (index - 1, index)
        while (index < end) {
            const std::size_t chunk = index / kScopeChunkSize;
            const std::size_t chunk_begin = chunk * kScopeChunkSize;
            const std::size_t chunk_end =
                std::min(chunk_begin + kScopeChunkSize, size());
            const std::size_t stop = std::min(chunk_end, end);
            if (index == chunk_begin) {
                // Pair across the chunk boundary.
                add(ticks_[index] - ticks_[index - 1]);
                ++index;
                if (stop == chunk_end) {
                    add_chunk(headers_[chunk]);
                    index = stop;
                    continue;
                }
            } else if (index == chunk_begin + 1 && stop == chunk_end) {
                add_chunk(headers_[chunk]);
                index = stop;
                continue;
            }
            for (; index < stop; ++index)
                add(ticks_[index] - ticks_[index - 1]);
        }
        return range;
    }

  private:
    // Applies a ScopeIndexSplice to the per-sample arrays in place, then
    // recomputes chunk summaries from the first touched chunk using the
    // stored values (no snapshot reads). Returns false (index untouched
    // beyond what a rebuild from stable_prefix redoes) when the storage does
    // not match the described splice.
    template <typename Samples>
    bool try_splice(const Samples &storage, std::size_t begin,
                    const ScopeIndexSplice &splice) {
        const std::size_t old_size = size();
        const std::size_t old_end = splice.old_end;
        const std::size_t new_size =
            old_size - (old_end - begin) + splice.new_count;
        if (begin > old_end || old_end > old_size ||
            splice.new_count > old_end - begin || storage.size() < new_size)
            return false;
        // Validate first (the subset match and the moved tail) so a mismatch
        // leaves the arrays untouched.
        std::size_t j = begin;
        for (std::size_t i = 0; i < splice.new_count; ++i) {
            const long long tick = static_cast<long long>(storage[begin + i].tick);
            while (j < old_end && ticks_[j] != tick)
                ++j;
            if (j == old_end)
                return false;
            ++j;
        }
        if (old_end < old_size &&
            (static_cast<long long>(storage[begin + splice.new_count].tick) !=
                 ticks_[old_end] ||
             static_cast<long long>(storage[new_size - 1].tick) !=
                 ticks_[old_size - 1]))
            return false;
        // Compact forward in place (write index <= read index throughout).
        std::size_t write = begin;
        j = begin;
        for (std::size_t i = 0; i < splice.new_count; ++i) {
            const long long tick = static_cast<long long>(storage[begin + i].tick);
            while (ticks_[j] != tick)
                ++j;
            move_sample(j, write++);
            ++j;
        }
        // The tail (the bulk of the storage) moves as one block per array.
        const std::size_t tail_begin = write;
        const std::size_t removed = old_end - tail_begin;
        if (removed > 0) {
            const auto move_tail = [&](auto &array) {
                std::copy(array.begin() + static_cast<std::ptrdiff_t>(old_end),
                          array.begin() + static_cast<std::ptrdiff_t>(old_size),
                          array.begin() + static_cast<std::ptrdiff_t>(tail_begin));
                array.resize(new_size);
            };
            move_tail(ticks_);
            for (auto &values : values_)
                move_tail(values);
        }
        // Blocks made only of tail samples keep their contents when the tail
        // moves by a whole number of blocks (SimSession aligns its compactions
        // for this): shift their summaries and recompute only the blocks the
        // splice touched. Otherwise recompute from the first touched block.
        splice_summaries(headers_, extrema_, kScopeChunkSize, begin, tail_begin,
                         removed);
        splice_summaries(sub_headers_, sub_extrema_, kScopeSubChunkSize, begin,
                         tail_begin, removed);
        return true;
    }

    void splice_summaries(
        std::vector<ChunkHeader> &headers,
        std::array<std::vector<ChannelExtrema>, Channels> &extrema_set,
        std::size_t block, std::size_t begin, std::size_t tail_begin,
        std::size_t removed) {
        const std::size_t first = begin / block;
        const std::size_t count = (size() + block - 1) / block;
        std::size_t recompute_end = count;
        if (removed % block == 0) {
            // First block (new numbering) holding only tail samples; its old
            // counterpart is `shift` blocks later.
            const std::size_t keep_from = (tail_begin + block - 1) / block;
            const std::size_t shift = removed / block;
            const auto drop = [&](auto &summaries) {
                summaries.erase(
                    summaries.begin() + static_cast<std::ptrdiff_t>(keep_from),
                    summaries.begin() +
                        static_cast<std::ptrdiff_t>(keep_from + shift));
            };
            drop(headers);
            for (auto &extrema : extrema_set)
                drop(extrema);
            recompute_end = keep_from;
        } else {
            headers.resize(count);
            for (auto &extrema : extrema_set)
                extrema.resize(count);
        }
        for (std::size_t chunk = first; chunk < recompute_end; ++chunk)
            summarize_block(headers, extrema_set, block, chunk);
    }

    // Recomputes the summary of block `chunk` (already allocated) from the
    // stored samples; same result as folding them one by one.
    void summarize_block(
        std::vector<ChunkHeader> &headers,
        std::array<std::vector<ChannelExtrema>, Channels> &extrema_set,
        std::size_t block, std::size_t chunk) {
        const std::size_t lo = chunk * block;
        const std::size_t hi = std::min(lo + block, size());
        const long long *const ticks = ticks_.data();
        ChunkHeader header{ticks[lo], ticks[lo]};
        for (std::size_t index = lo + 1; index < hi; ++index) {
            const long long interval = ticks[index] - ticks[index - 1];
            if (interval > 0) {
                header.min_interval = std::min(header.min_interval, interval);
                header.max_interval = std::max(header.max_interval, interval);
            } else {
                header.strictly_increasing = false;
            }
        }
        header.last_tick = ticks[hi - 1];
        headers[chunk] = header;
        for (std::size_t channel = 0; channel < Channels; ++channel) {
            const double *const values = values_[channel].data();
            ChannelExtrema ext{};
            for (std::size_t index = lo; index < hi; ++index) {
                const double v = values[index];
                if ((v - v) != 0.0)
                    continue;
                const auto rel = static_cast<std::uint8_t>(index - lo);
                if (ext.valid_count == 0) {
                    ext.min_val = ext.max_val = v;
                    ext.min_rel = ext.max_rel = rel;
                } else {
                    if (v < ext.min_val) {
                        ext.min_val = v;
                        ext.min_rel = rel;
                    }
                    if (v > ext.max_val) {
                        ext.max_val = v;
                        ext.max_rel = rel;
                    }
                }
                ++ext.valid_count;
            }
            extrema_set[channel][chunk] = ext;
        }
    }

    void move_sample(std::size_t from, std::size_t to) {
        if (from == to)
            return;
        ticks_[to] = ticks_[from];
        for (auto &values : values_)
            values[to] = values[from];
    }

    void reserve(std::size_t count) {
        ticks_.reserve(count);
        for (auto &values : values_)
            values.reserve(count);
        const std::size_t chunks = count / kScopeChunkSize + 1;
        headers_.reserve(chunks);
        for (auto &extrema : extrema_)
            extrema.reserve(chunks);
        const std::size_t subs = count / kScopeSubChunkSize + 1;
        sub_headers_.reserve(subs);
        for (auto &extrema : sub_extrema_)
            extrema.reserve(subs);
    }

    // Keeps the summaries of the first `count` samples (a chunk multiple).
    void resize_summaries(std::size_t count) {
        headers_.resize(count / kScopeChunkSize);
        for (auto &extrema : extrema_)
            extrema.resize(count / kScopeChunkSize);
        sub_headers_.resize(count / kScopeSubChunkSize);
        for (auto &extrema : sub_extrema_)
            extrema.resize(count / kScopeSubChunkSize);
    }

    // Keeps the first `count` samples; count must be a chunk multiple.
    void truncate(std::size_t count) {
        if (count >= size())
            return;
        ticks_.resize(count);
        for (auto &values : values_)
            values.resize(count);
        resize_summaries(count);
    }

    void append(long long tick, const std::array<double, Channels> &row) {
        ticks_.push_back(tick);
        for (std::size_t channel = 0; channel < Channels; ++channel)
            values_[channel].push_back(row[channel]);
        summarize(ticks_.size() - 1);
    }

    // Folds stored sample `index` (the next one after the summarized ones)
    // into its chunk and sub-chunk headers and per-channel extrema.
    void summarize(std::size_t index) {
        fold(headers_, extrema_, kScopeChunkSize, index);
        fold(sub_headers_, sub_extrema_, kScopeSubChunkSize, index);
    }

    void fold(std::vector<ChunkHeader> &headers,
              std::array<std::vector<ChannelExtrema>, Channels> &extrema_set,
              std::size_t block, std::size_t index) {
        const long long tick = ticks_[index];
        const std::size_t rel = index % block;
        if (rel == 0) {
            headers.push_back({tick, tick});
            for (auto &extrema : extrema_set)
                extrema.push_back({});
        } else {
            ChunkHeader &header = headers.back();
            const long long interval = tick - ticks_[index - 1];
            header.last_tick = tick;
            if (interval > 0) {
                header.min_interval = std::min(header.min_interval, interval);
                header.max_interval = std::max(header.max_interval, interval);
            } else {
                header.strictly_increasing = false;
            }
        }
        const auto rel8 = static_cast<std::uint8_t>(rel);
        for (std::size_t channel = 0; channel < Channels; ++channel) {
            const double v = values_[channel][index];
            if ((v - v) != 0.0)
                continue;
            ChannelExtrema &ext = extrema_set[channel].back();
            if (ext.valid_count == 0) {
                ext.min_val = ext.max_val = v;
                ext.min_rel = ext.max_rel = rel8;
            } else {
                if (v < ext.min_val) {
                    ext.min_val = v;
                    ext.min_rel = rel8;
                }
                if (v > ext.max_val) {
                    ext.max_val = v;
                    ext.max_rel = rel8;
                }
            }
            ++ext.valid_count;
        }
    }

    const void *owner_ = nullptr;
    std::uint64_t revision_ = 0;
    std::vector<long long> ticks_;
    std::array<std::vector<double>, Channels> values_;
    std::vector<ChunkHeader> headers_;
    std::array<std::vector<ChannelExtrema>, Channels> extrema_;
    std::vector<ChunkHeader> sub_headers_;
    std::array<std::vector<ChannelExtrema>, Channels> sub_extrema_;
};

} // namespace lab
