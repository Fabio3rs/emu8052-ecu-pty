#pragma once

#include "Lifetime.hpp"
#include "PixelCull.hpp"
#include "renderer.h"
#include "shaders.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <fstream>
#include <iomanip>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

namespace lab {

class RecordingRenderer final : public Renderer {
  public:
    using Point = ScreenPoint;
    struct Triangle {
        std::array<Point, 3> points{};
        ysVector color{};
        int call = 0;   // 1-based draw call that emitted this triangle
        int group = -1; // index into groups_, -1 for none
    };

    // M-groups: draw calls submitted after set_group("cyl1-piston") belong to
    // that group; save_svg wraps them in <g id="...">. An empty id means "no
    // group". The id is a plain token, sanitised on output.
    void set_group(const std::string &id) {
        if (id.empty()) {
            current_group_ = -1;
            return;
        }
        const auto found = std::find(groups_.begin(), groups_.end(), id);
        if (found == groups_.end()) {
            groups_.push_back(id);
            current_group_ = static_cast<int>(groups_.size()) - 1;
        } else {
            current_group_ = static_cast<int>(found - groups_.begin());
        }
    }

    void beginFrame(const ysVector &clear_color) override {
        clear_color_ = clear_color;
        groups_.clear();
        current_group_ = -1;
        triangles_.clear();
        draw_calls_ = 0;
        scene_draw_calls_ = 0;
    }

    void setSceneViewport(float, float, float width, float height) override {
        width_ = width;
        height_ = height;
    }

    // Live SDL drawing only: drop triangles that cover no pixel centre once
    // drawn at (origin_x + x, origin_y + y) on a 1:1 pixel grid by a GPU
    // rasterizer (see triangle_covers_pixel_center). Off by default, so SVG
    // export, tests and camera probes keep every triangle.
    void set_pixel_cull(bool enabled, float origin_x = 0.0f,
                        float origin_y = 0.0f) noexcept {
        pixel_cull_ = enabled;
        cull_origin_x_ = origin_x;
        cull_origin_y_ = origin_y;
    }

    void uploadGeometry(const EngineSimVertex *vertices, int vertex_count,
                        const std::uint16_t *indices,
                        int index_count) override {
        vertices_.assign(vertices, vertices + vertex_count);
        indices_.assign(indices, indices + index_count);
        index_ranges_.clear();
        all_unit_w_ = true;
        for (const auto &v : vertices_) {
            if (v.Pos.w != 1.0f) {
                all_unit_w_ = false;
                break;
            }
        }
    }

    void submitGeometry(const EngineSimVertex *, const std::uint16_t *,
                        int base_vertex, int base_index, int face_count,
                        const ysMatrix &transform, const ysMatrix &camera_view,
                        const ysMatrix &projection, const ysVector &color,
                        std::uint32_t stage, int) override {
        if (base_vertex < 0 || base_index < 0 || face_count < 0)
            throw std::out_of_range("recorded draw indices");
        const auto start = static_cast<std::size_t>(base_index);
        const auto count = static_cast<std::size_t>(face_count);
        if (start > indices_.size() || count > (indices_.size() - start) / 3)
            throw std::out_of_range("recorded draw indices");
        ++draw_calls_;
        if ((stage & Shaders::SceneStage) != 0)
            ++scene_draw_calls_;
        if (count == 0)
            return;

        const std::size_t vertex_count = vertices_.size();
        const std::size_t base_v = static_cast<std::size_t>(base_vertex);
        if (base_v >= vertex_count)
            throw std::out_of_range("recorded vertex index");
        const std::uint16_t *const idx_ptr = indices_.data() + start;
        const std::size_t index_count = count * 3;
        const IndexRange range = index_range(start, index_count);
        if (range.max >= vertex_count - base_v)
            throw std::out_of_range("recorded vertex index");

        const ysMatrix mvp =
            ysMath::MatMult(projection, ysMath::MatMult(camera_view, transform));
        const float half_w = width_ * 0.5f;
        const float half_h = height_ * 0.5f;
        const EngineSimVertex *const vtx_base = vertices_.data() + base_v;
        const int call_id = draw_calls_;
        const int group_id = current_group_;

        // Geometric growth: an exact reserve per draw would reallocate on
        // every call of a frame larger than any before it.
        if (triangles_.capacity() - triangles_.size() < count)
            triangles_.reserve(std::max(triangles_.size() + count,
                                        triangles_.capacity() * 2));
        // corners(face) -> std::array<Point, 3>. Triangles are appended
        // constructed once (a resize would zero-fill each before overwriting).
        // With the pixel cull, a branch-free first pass compacts the kept
        // face numbers (kept[n] = face; n += keep) and a second pass builds
        // only those: a per-face "if (!keep) continue" mispredicts heavily.
        const auto append = [&](const auto &corners) {
            const auto push = [&](std::size_t face) {
                const std::array<Point, 3> p = corners(face);
                triangles_.push_back(Triangle{p, color, call_id, group_id});
            };
            if (!pixel_cull_) {
                for (std::size_t face = 0; face < count; ++face)
                    push(face);
                return;
            }
            const float ox = cull_origin_x_;
            const float oy = cull_origin_y_;
            if (kept_faces_.size() < count)
                kept_faces_.resize(count);
            std::uint32_t *const kept = kept_faces_.data();
            std::size_t kept_count = 0;
            for (std::size_t face = 0; face < count; ++face) {
                const std::array<Point, 3> p = corners(face);
                kept[kept_count] = static_cast<std::uint32_t>(face);
                kept_count +=
                    triangle_covers_pixel_center(p[0], p[1], p[2], ox, oy);
            }
            for (std::size_t i = 0; i < kept_count; ++i)
                push(kept[i]);
        };

        const bool affine_unit_w =
            all_unit_w_ && mvp.m[3][0] == 0.0f && mvp.m[3][1] == 0.0f &&
            mvp.m[3][2] == 0.0f && mvp.m[3][3] == 1.0f;
        if (affine_unit_w) {
            const float ax = mvp.m[0][0] * half_w;
            const float ay = mvp.m[0][1] * half_w;
            const float az = mvp.m[0][2] * half_w;
            const float aw = (mvp.m[0][3] + 1.0f) * half_w;
            const float bx = -mvp.m[1][0] * half_h;
            const float by = -mvp.m[1][1] * half_h;
            const float bz = -mvp.m[1][2] * half_h;
            const float bw = (1.0f - mvp.m[1][3]) * half_h;
            const auto project = [&](const ysVector &p) {
                return Point{ax * p.x + ay * p.y + az * p.z + aw,
                             bx * p.x + by * p.y + bz * p.z + bw};
            };
            const std::size_t used_vertices =
                static_cast<std::size_t>(range.max - range.min) + 1;
            if (used_vertices <= index_count) {
                // Authored meshes reuse each vertex ~5.6 times: transform
                // every referenced vertex once into a compact, cache-resident
                // array and gather from it. Same expression as the per-corner
                // form, so the points are bit-identical.
                if (projected_.size() < used_vertices)
                    projected_.resize(used_vertices);
                Point *const projected = projected_.data();
                const EngineSimVertex *const first = vtx_base + range.min;
                for (std::size_t v = 0; v < used_vertices; ++v)
                    projected[v] = project(first[v].Pos);
                const std::uint16_t base = range.min;
                append([&](std::size_t face) {
                    const std::uint16_t *const corner = idx_ptr + face * 3;
                    return std::array<Point, 3>{projected[corner[0] - base],
                                                projected[corner[1] - base],
                                                projected[corner[2] - base]};
                });
            } else {
                // Sparse index range: projecting it whole would cost more
                // than the corners themselves.
                append([&](std::size_t face) {
                    const std::uint16_t *const corner = idx_ptr + face * 3;
                    return std::array<Point, 3>{
                        project(vtx_base[corner[0]].Pos),
                        project(vtx_base[corner[1]].Pos),
                        project(vtx_base[corner[2]].Pos)};
                });
            }
        } else {
            const auto project = [&](std::uint16_t index) {
                const ysVector clip = ysMath::MatMult(mvp, vtx_base[index].Pos);
                const float inv_w = 1.0f / clip.w;
                return Point{(clip.x * inv_w + 1.0f) * half_w,
                             (1.0f - clip.y * inv_w) * half_h};
            };
            append([&](std::size_t face) {
                const std::uint16_t *const corner = idx_ptr + face * 3;
                return std::array<Point, 3>{project(corner[0]),
                                            project(corner[1]),
                                            project(corner[2])};
            });
        }
    }

    void endFrame() override {}

    const ysVector &clear_color() const EMU_LIFETIMEBOUND { return clear_color_; }
    int draw_calls() const { return draw_calls_; }
    int scene_draw_calls() const { return scene_draw_calls_; }
    std::size_t triangle_count() const { return triangles_.size(); }
    // Draw calls that emitted at least one triangle (one SVG path each).
    std::size_t drawn_call_count() const {
        std::size_t groups = 0;
        int previous = 0;
        for (const auto &triangle : triangles_) {
            if (triangle.call != previous)
                ++groups;
            previous = triangle.call;
        }
        return groups;
    }

    bool pixel_bounds(float &min_x, float &min_y, float &max_x,
                      float &max_y) const {
        if (triangles_.empty())
            return false;
        min_x = min_y = std::numeric_limits<float>::max();
        max_x = max_y = std::numeric_limits<float>::lowest();
        for (const auto &triangle : triangles_)
            for (const auto &point : triangle.points) {
                min_x = std::min(min_x, point.x);
                min_y = std::min(min_y, point.y);
                max_x = std::max(max_x, point.x);
                max_y = std::max(max_y, point.y);
            }
        return true;
    }

    const std::vector<Triangle> &triangles() const noexcept EMU_LIFETIMEBOUND {
        return triangles_;
    }

    template <typename Visitor> void for_each_triangle(Visitor &&visit) const {
        for (const auto &triangle : triangles_)
            visit(triangle.points, triangle.color);
    }

    bool save_svg(const std::string &path) const {
        std::ofstream out(path);
        if (!out || width_ <= 0.0f || height_ <= 0.0f)
            return false;
        out << "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"" << width_
            << "\" height=\"" << height_ << "\" viewBox=\"0 0 " << width_ << ' '
            << height_ << "\">\n";
        out << "<rect width=\"100%\" height=\"100%\" fill=\""
            << color_hex(clear_color_) << "\"/>\n";
        out << std::fixed << std::setprecision(2);
        // One <path> per draw call: all its triangles are subpaths of a single
        // fill, so abutting triangles raster as one shape (no seams) and a
        // translucent call is blended once. Opaque calls also disable
        // anti-aliasing at shared edges (crispEdges); translucent ones keep it.
        std::size_t index = 0;
        int open_group = -1;
        while (index < triangles_.size()) {
            const Triangle &first = triangles_[index];
            if (first.group != open_group) {
                if (open_group >= 0)
                    out << "</g>\n";
                if (first.group >= 0)
                    out << "<g id=\""
                        << svg_id(groups_[static_cast<std::size_t>(first.group)])
                        << "\">\n";
                open_group = first.group;
            }
            const float alpha = std::clamp(first.color.w, 0.0f, 1.0f);
            out << "<path d=\"";
            for (; index < triangles_.size() &&
                   triangles_[index].call == first.call;
                 ++index) {
                const auto &points = triangles_[index].points;
                out << 'M' << points[0].x << ',' << points[0].y << 'L'
                    << points[1].x << ',' << points[1].y << 'L' << points[2].x
                    << ',' << points[2].y << 'Z';
            }
            out << "\" fill=\"" << color_hex(first.color) << '"';
            if (alpha < 1.0f)
                out << " fill-opacity=\"" << alpha << '"';
            else
                out << " shape-rendering=\"crispEdges\"";
            out << "/>\n";
        }
        if (open_group >= 0)
            out << "</g>\n";
        out << "</svg>\n";
        return static_cast<bool>(out);
    }

  private:
    struct IndexRange {
        std::size_t start = 0;
        std::size_t count = 0;
        std::uint16_t min = 0;
        std::uint16_t max = 0;
    };

    // Min/max of indices_[start, start + count). The same authored mesh is
    // submitted several times per upload (valves x8, pistons, rods...), so
    // ranges of meshes are memoized until the next uploadGeometry; short
    // shapes (2D lines) are cheaper to rescan than to look up.
    IndexRange index_range(std::size_t start, std::size_t count) {
        constexpr std::size_t kMemoMinIndices = 96;
        if (count >= kMemoMinIndices) {
            for (const auto &range : index_ranges_)
                if (range.start == start && range.count == count)
                    return range;
        }
        const std::uint16_t *const idx = indices_.data() + start;
        std::uint16_t lo = idx[0];
        std::uint16_t hi = idx[0];
        for (std::size_t i = 1; i < count; ++i) {
            lo = std::min(lo, idx[i]);
            hi = std::max(hi, idx[i]);
        }
        const IndexRange range{start, count, lo, hi};
        if (count >= kMemoMinIndices)
            index_ranges_.push_back(range);
        return range;
    }

    // Keep only [A-Za-z0-9_-] so an id can never break the XML.
    static std::string svg_id(const std::string &text) {
        std::string id;
        for (const char c : text)
            id += (std::isalnum(static_cast<unsigned char>(c)) || c == '-' ||
                   c == '_')
                      ? c
                      : '_';
        return id;
    }

    static std::string color_hex(const ysVector &color) {
        constexpr char hex[] = "0123456789ABCDEF";
        std::string text = "#000000";
        const std::array<float, 3> channels{color.x, color.y, color.z};
        for (std::size_t index = 0; index < channels.size(); ++index) {
            const int value = static_cast<int>(
                std::clamp(channels[index], 0.0f, 1.0f) * 255.0f);
            text[1 + index * 2] = hex[value >> 4];
            text[2 + index * 2] = hex[value & 0x0f];
        }
        return text;
    }

    float width_ = 0.0f;
    float height_ = 0.0f;
    int draw_calls_ = 0;
    int scene_draw_calls_ = 0;
    ysVector clear_color_{};
    std::vector<EngineSimVertex> vertices_;
    std::vector<std::uint16_t> indices_;
    std::vector<Triangle> triangles_;
    std::vector<std::string> groups_;
    std::vector<IndexRange> index_ranges_; // memo, reset by uploadGeometry
    std::vector<Point> projected_;         // per-draw scratch, never shrinks
    std::vector<std::uint32_t> kept_faces_; // per-draw scratch, never shrinks
    int current_group_ = -1;
    bool all_unit_w_ = true;
    bool pixel_cull_ = false;
    float cull_origin_x_ = 0.0f;
    float cull_origin_y_ = 0.0f;
};

} // namespace lab
