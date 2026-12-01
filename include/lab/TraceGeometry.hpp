#pragma once

#include <cstdint>
#include <span>
#include <vector>

namespace lab {

struct TracePoint {
    float x = 0.0f;
    float y = 0.0f;
};

struct TraceStyle {
    // Constant stroke width in the caller's units (>= 1 device pixel is the
    // caller's responsibility: pass max(width, 1 / device_scale)).
    float width = 1.0f;
    // Miter length / half-width ratio above which a corner is beveled.
    float miter_limit = 4.0f;
};

// One drawable mesh. Indices are 32-bit but every batch holds at most
// kMaxBatchVertices vertices so it also fits 16-bit index GPU paths.
struct TraceBatch {
    std::vector<TracePoint> vertices;
    std::vector<std::uint32_t> indices;
};

inline constexpr std::size_t kMaxBatchVertices = 65532;

// Builds a constant-width polyline: joins use a miter scaled by 1/cos(theta/2),
// corners sharper than the miter limit (including hairpin reversals) are
// beveled with detached segment ends instead of extending a spike. Non-finite
// points and repeated points are dropped; a single point yields a width x
// width square so it stays visible. Never produces NaN vertices.
std::vector<TraceBatch> build_trace_mesh(std::span<const TracePoint> points,
                                         const TraceStyle &style);

struct TraceMeshVec {
    float x = 0.0f;
    float y = 0.0f;
};

// Reusable buffers for build_trace_mesh_into: every vector keeps its capacity
// between calls, so steady-state per-frame trace drawing performs no heap
// allocation. Only batches[0, batch_count) hold the result of the last build.
struct TraceMeshScratch {
    std::vector<TracePoint> points;
    std::vector<TraceMeshVec> direction;
    std::vector<TraceMeshVec> normal;
    std::vector<TraceBatch> batches;
    std::size_t batch_count = 0;

    std::span<const TraceBatch> result() const {
        return {batches.data(), batch_count};
    }
};

// Same mesh as build_trace_mesh, written into scratch.result().
void build_trace_mesh_into(std::span<const TracePoint> points,
                           const TraceStyle &style, TraceMeshScratch &scratch);

} // namespace lab
