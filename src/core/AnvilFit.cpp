// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/Commands.h"
#include "core/MemoryGuard.h"
#include <bit>
#include <cmath>
#include <vector>

namespace sf::workspace {
#ifdef SF_ANVIL
namespace {
struct Buffer {
    uint64_t* ptr;
    size_t len, cap;
};
extern "C" {
void quad_retopo_free_u64_buffer(Buffer);
int rust_closest_point_on_triangles_normal_bvh(const double*, const double*, size_t, const double*, size_t,
                                               const int64_t*, size_t, double, double, int32_t, Buffer*, Buffer*);
int rust_bilateral_quad_fairing(const double*, size_t, const int64_t*, size_t, const uint8_t*, size_t, size_t, double,
                                double, Buffer*);
}
struct Owned {
    Buffer b{};
    Owned() = default;
    Owned(const Owned&) = delete;
    ~Owned() {
        if (b.ptr) quad_retopo_free_u64_buffer(b);
    }
    bool valid(size_t n) const { return b.ptr && b.len == n && b.cap >= n; }
    double at(size_t i) const { return std::bit_cast<double>(b.ptr[i]); }
};
bool finite3(glm::vec3 p) { return std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z); }
} // namespace
#endif

CommandResult anvilFit(Document& d, const Args& a, int target, float scale, float strength, glm::vec3 center,
                       float radius) {
#ifndef SF_ANVIL
    return {false, "Anvil requires an enabled native build"};
#else
    const auto& work = d.mesh;
    if (target < 0 || target >= d.partCount() || d.checkedOut(target) || !d.activePartInfo().visible || work.micro ||
        work.multires || work.skin || work.normals.size() != work.vertexCount())
        return {false, "Select an independent, unrigged working mesh"};
    const auto& ref = d.partMesh(target);
    const size_t n = work.vertexCount(), count = ref.triangleCount();
    double dot = argNumber(a, "normal_dot", .65);
    bool fair = argBool(a, "fair", false);
    if (!(dot >= 0 && dot <= .99 && scale > 0 && strength > 0 && strength <= 1) || !count || !n || !ref.vertexCount() ||
        ref.micro || count > 2000000 || n > 1000000 || (fair && n > 200000))
        return {false, "Check projection settings, micro levels or mobile size limits"};
    if (!checkMemory(2 * work.memoryBytes() + count * 512 + ref.vertexCount() * 32 + n * (fair ? 1024 : 160)).enough)
        return {false, "Insufficient memory for Anvil. Work on a smaller separate Part."};
    glm::mat4 transform = glm::inverse(d.activePartInfo().transform) * d.parts[target].transform;
    auto determinant = glm::determinant(transform);
    if (!std::isfinite(determinant) || std::abs(determinant) < 1e-12f) return {false, "Singular transform"};
    std::vector<double> q, normals, points;
    std::vector<int64_t> indices;
    std::vector<uint8_t> movable(n);
    q.reserve(3 * n);
    normals.reserve(3 * n);
    points.reserve(3 * ref.vertexCount());
    indices.reserve(3 * count);
    for (size_t i = 0; i < n; ++i) {
        auto p = work.positions[i], normal = work.normals[i];
        if (!finite3(p) || !finite3(normal)) return {false, "Invalid working mesh"};
        q.insert(q.end(), {p.x, p.y, p.z});
        normals.insert(normals.end(), {normal.x, normal.y, normal.z});
        movable[i] = !work.vertexHidden(i) && work.maskAt(i) < 1 && glm::length(normal) > 1e-6f &&
                     (radius == 0 || glm::length(center - p) < radius);
    }
    for (auto v : ref.positions) {
        auto p = glm::vec3(transform * glm::vec4(v, 1));
        if (!finite3(p)) return {false, "Invalid reference mesh"};
        points.insert(points.end(), {p.x, p.y, p.z});
    }
    for (uint32_t i = 0; i < count; ++i) {
        if (ref.triangleHidden(i)) continue;
        auto t = ref.triangles[i];
        if (t.x >= ref.vertexCount() || t.y >= ref.vertexCount() || t.z >= ref.vertexCount())
            return {false, "Invalid reference indices"};
        if (determinant < 0) std::swap(t.y, t.z);
        indices.insert(indices.end(), {t.x, t.y, t.z});
    }
    if (indices.empty()) return {false, "No reference triangles"};
    if (fair) {
        std::vector<int64_t> quads;
        for (uint32_t i = 0; i < work.triangleCount(); ++i) {
            glm::uvec4 f;
            int k = work.exportFace(i, f);
            if (k == 3)
                for (int j = 0; j < 3; ++j)
                    movable[f[j]] = 0;
            if (k == 4) quads.insert(quads.end(), {f.x, f.y, f.z, f.w});
        }
        if (quads.empty()) return {false, "Fairing requires quads"};
        Owned smoothed;
        if (rust_bilateral_quad_fairing(q.data(), n, quads.data(), quads.size() / 4, movable.data(), 2, 1, .32,
                                        scale * .15, &smoothed.b) ||
            !smoothed.valid(3 * n))
            return {false, "Anvil fairing failed"};
        for (size_t i = 0; i < 3 * n; ++i) {
            if (!std::isfinite(smoothed.at(i))) return {false, "Invalid fairing result"};
            q[i] = smoothed.at(i);
        }
    }
    Owned projected, hits;
    if (rust_closest_point_on_triangles_normal_bvh(q.data(), normals.data(), n, points.data(), ref.vertexCount(),
                                                   indices.data(), indices.size() / 3, scale, dot, 1, &projected.b,
                                                   &hits.b) ||
        !projected.valid(3 * n) || !hits.valid(n))
        return {false, "Anvil projection failed"};
    Mesh m = work;
    int layer = m.addLayer("Anvil detail");
    auto& delta = m.layers[layer].delta;
    size_t changed = 0;
    for (size_t i = 0; i < n; ++i) {
        if (!movable[i] || !hits.b.ptr[i]) continue;
        glm::vec3 p(projected.at(3 * i), projected.at(3 * i + 1), projected.at(3 * i + 2));
        auto move = p - work.positions[i];
        if (!finite3(move) || glm::length(move) > scale) continue;
        float weight = strength * (1 - work.maskAt(i));
        if (radius > 0) weight *= 1 - glm::smoothstep(.6f, 1.f, glm::length(center - work.positions[i]) / radius);
        delta[i] = move * weight;
        if (glm::length(delta[i]) > 0) ++changed;
    }
    if (!changed) return {false, "No compatible movement within scale. No changes applied."};
    // Reject inversions and collapse. Reduce the complete layer uniformly so
    // neighbouring faces still share the same displacement at their corners.
    for (int attempt = 0; attempt < 6; ++attempt) {
        m.evaluateAll();
        bool safe = true;
        for (auto t : work.triangles) {
            auto cross = [&](const auto& v) { return glm::cross(v[t.y] - v[t.x], v[t.z] - v[t.x]); };
            auto x = cross(work.positions), y = cross(m.positions);
            if (!finite3(y) || !(glm::dot(x, y) > .05f * glm::dot(x, x))) {
                safe = false;
                break;
            }
        }
        if (safe) {
            m.recomputeAllNormals();
            d.replaceMeshUndoable(std::move(m), "Anvil projection");
            d.activeLayer = layer;
            return {true, "Anvil detail layer " + std::to_string(layer) + ", moved " + std::to_string(changed) +
                              ", strength " + std::to_string(std::ldexp(strength, -attempt))};
        }
        for (auto& v : delta)
            v *= .5f;
    }
    return {false, "Unsafe projection. Inspect the working mesh. No changes applied."};
#endif
}
} // namespace sf::workspace
