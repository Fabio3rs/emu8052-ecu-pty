#include "lab/TraceGeometry.hpp"

#include <algorithm>
#include <cmath>

namespace lab {
namespace {

using Vec = TraceMeshVec;

// Writes batches into scratch.batches[0, batch_count), reusing the vertex and
// index storage of batches left over from earlier builds.
class Builder {
  public:
    explicit Builder(TraceMeshScratch &scratch) : scratch_(scratch) {
        scratch_.batch_count = 0;
        acquire();
    }

    void finish() {
        if (!current().indices.empty())
            ++scratch_.batch_count;
    }

    // Starts a strip with its first left/right pair.
    void begin_strip(const TracePoint &left, const TracePoint &right) {
        has_pair_ = false;
        push_pair(left, right);
    }

    // Extends the current strip by one left/right pair (one quad).
    void push_pair(const TracePoint &left, const TracePoint &right) {
        if (current().vertices.size() + 2U > kMaxBatchVertices) {
            // Seamless split: the new batch repeats the previous pair.
            const TracePoint last_left = last_left_;
            const TracePoint last_right = last_right_;
            const bool had_pair = has_pair_;
            ++scratch_.batch_count;
            acquire();
            if (had_pair)
                add_vertices(last_left, last_right, false);
        }
        add_vertices(left, right, has_pair_);
    }

    void bevel(const TracePoint &a, const TracePoint &b, const TracePoint &c) {
        if (current().vertices.size() + 3U > kMaxBatchVertices) {
            ++scratch_.batch_count;
            acquire();
            has_pair_ = false;
        }
        auto &batch = current();
        const auto base = static_cast<std::uint32_t>(batch.vertices.size());
        batch.vertices.push_back(a);
        batch.vertices.push_back(b);
        batch.vertices.push_back(c);
        batch.indices.insert(batch.indices.end(),
                             {base, base + 1U, base + 2U});
        has_pair_ = false; // the strip continues with a fresh pair
    }

  private:
    TraceBatch &current() { return scratch_.batches[scratch_.batch_count]; }

    // Makes batches[batch_count] an empty batch, keeping its capacity.
    void acquire() {
        if (scratch_.batches.size() <= scratch_.batch_count)
            scratch_.batches.emplace_back();
        auto &batch = current();
        batch.vertices.clear();
        batch.indices.clear();
    }

    void add_vertices(const TracePoint &left, const TracePoint &right,
                      bool connect) {
        auto &batch = current();
        const auto base = static_cast<std::uint32_t>(batch.vertices.size());
        batch.vertices.push_back(left);
        batch.vertices.push_back(right);
        if (connect) {
            const std::uint32_t pl = base - 2U, pr = base - 1U;
            batch.indices.insert(batch.indices.end(),
                                 {pl, pr, base, pr, base + 1U, base});
        }
        last_left_ = left;
        last_right_ = right;
        has_pair_ = true;
    }

    TraceMeshScratch &scratch_;
    TracePoint last_left_, last_right_;
    bool has_pair_ = false;
};

TracePoint offset(const TracePoint &p, const Vec &n, float scale) {
    return {p.x + n.x * scale, p.y + n.y * scale};
}

} // namespace

void build_trace_mesh_into(std::span<const TracePoint> input,
                           const TraceStyle &style, TraceMeshScratch &scratch) {
    const float width =
        std::isfinite(style.width) && style.width > 0.0f ? style.width : 1.0f;
    const float half = 0.5f * width;
    const float limit = std::max(
        1.0f, std::isfinite(style.miter_limit) ? style.miter_limit : 4.0f);

    auto &points = scratch.points;
    points.clear();
    for (const TracePoint &p : input) {
        if (!std::isfinite(p.x) || !std::isfinite(p.y))
            continue;
        if (!points.empty() && points.back().x == p.x && points.back().y == p.y)
            continue;
        points.push_back(p);
    }
    Builder builder(scratch);
    if (points.empty())
        return builder.finish();
    if (points.size() == 1) {
        const TracePoint &p = points[0];
        builder.begin_strip({p.x - half, p.y - half}, {p.x + half, p.y - half});
        builder.push_pair({p.x - half, p.y + half}, {p.x + half, p.y + half});
        return builder.finish();
    }

    const std::size_t segments = points.size() - 1U;
    auto &direction = scratch.direction;
    auto &normal = scratch.normal;
    direction.resize(segments);
    normal.resize(segments);
    for (std::size_t i = 0; i < segments; ++i) {
        const float dx = points[i + 1U].x - points[i].x;
        const float dy = points[i + 1U].y - points[i].y;
        // Screen-space coordinates (|d| < ~1e4 px): no overflow/underflow
        // risk, so a single sqrtss replaces the hypotf library call.
        const float length = std::sqrt(dx * dx + dy * dy);
        direction[i] = {dx / length, dy / length};
        normal[i] = {-direction[i].y, direction[i].x};
    }

    builder.begin_strip(offset(points[0], normal[0], half),
                        offset(points[0], normal[0], -half));
    for (std::size_t i = 1; i < points.size() - 1U; ++i) {
        const TracePoint &p = points[i];
        const Vec &n0 = normal[i - 1U];
        const Vec &n1 = normal[i];
        const Vec m{n0.x + n1.x, n0.y + n1.y};
        const float m_length = std::sqrt(m.x * m.x + m.y * m.y); // |m| <= 2
        const float cos_half =
            0.5f * m_length; // cos(theta / 2), |n0| = |n1| = 1
        if (cos_half >= 1.0f / limit) {
            // half / cos(theta/2) along the normalized miter direction.
            const float scale = half / (cos_half * m_length);
            builder.push_pair(offset(p, m, scale), offset(p, m, -scale));
            continue;
        }
        // Sharp corner: close the strip with a butt end, bevel the outer side,
        // and restart so no spike or bow-tie is produced.
        builder.push_pair(offset(p, n0, half), offset(p, n0, -half));
        const float turn = direction[i - 1U].x * direction[i].y -
                           direction[i - 1U].y * direction[i].x;
        if (turn != 0.0f) {
            const float outer = turn > 0.0f ? -half : half;
            builder.bevel(p, offset(p, n0, outer), offset(p, n1, outer));
        }
        builder.begin_strip(offset(p, n1, half), offset(p, n1, -half));
    }
    const std::size_t last = points.size() - 1U;
    builder.push_pair(offset(points[last], normal[segments - 1U], half),
                      offset(points[last], normal[segments - 1U], -half));
    builder.finish();
}

std::vector<TraceBatch> build_trace_mesh(std::span<const TracePoint> input,
                                         const TraceStyle &style) {
    TraceMeshScratch scratch;
    build_trace_mesh_into(input, style, scratch);
    scratch.batches.resize(scratch.batch_count);
    return std::move(scratch.batches);
}

} // namespace lab
