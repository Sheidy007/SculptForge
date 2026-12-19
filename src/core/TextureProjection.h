// SculptForge - open source digital sculpting
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Texture projection (PBR texturing phase 3; scaffolding only). Will fill material channels by triplanar,
// planar, spherical or cylindrical projection, and paint through screen stencils and clone sources.
#pragma once

#include "core/Mesh.h"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>

namespace sf {

enum class ProjectionKind : uint8_t { Triplanar, Planar, Spherical, Cylindrical };

// Exact local-space orthographic frame shared by reference rendering and UV baking.
struct TextureProjectionFrame {
    glm::vec3 eye{0, 0, 1}, up{0, 1, 0}, right{1, 0, 0}, center{0};
    float width = 0, height = 0, rayDistance = 0, epsilon = 0;
    glm::vec2 uv(const glm::vec3& p) const {
        const glm::vec3 q = p - center;
        return {0.5f + glm::dot(q, right) / width, 0.5f - glm::dot(q, up) / height};
    }
    glm::vec3 rayOrigin(float u, float v) const {
        return center + right * ((u - 0.5f) * width) + up * ((0.5f - v) * height) + eye * rayDistance;
    }
};

inline bool textureProjectionFrame(const Mesh& mesh, const std::string& view, float aspect,
                                   double margin, TextureProjectionFrame& f, std::string& error) {
    f = TextureProjectionFrame{};
    if (!std::isfinite(aspect) || aspect <= 0 || !std::isfinite(margin) || margin < 0 || margin > 0.5) {
        error = "Invalid aspect or margin (0..0.5)"; return false;
    }
    if (view == "back") f.eye = glm::vec3(0, 0, -1);
    else if (view == "right") f.eye = glm::vec3(1, 0, 0);
    else if (view == "left") f.eye = glm::vec3(-1, 0, 0);
    else if (view == "top") { f.eye = glm::vec3(0, 1, 0); f.up = glm::vec3(0, 0, -1); }
    else if (view == "bottom") { f.eye = glm::vec3(0, -1, 0); f.up = glm::vec3(0, 0, 1); }
    else if (view != "front") { error = "Use front, back, left, right, top or bottom"; return false; }
    f.right = glm::cross(f.up, f.eye);
    const AABB b = mesh.bounds();
    if (!b.valid()) { error = "No valid mesh bounds"; return false; }
    const glm::vec3 extent = b.extent();
    const float diag = glm::length(extent), across = glm::dot(extent, glm::abs(f.right)),
                vertical = glm::dot(extent, glm::abs(f.up));
    if (!std::isfinite(diag) || diag <= 0 || across <= 0 || vertical <= 0) {
        error = "Degenerate projection bounds"; return false;
    }
    f.center = b.center();
    f.height = std::max(vertical, across / aspect) * float(1.0 + 2.0 * margin);
    f.width = f.height * aspect;
    f.rayDistance = diag * 1.5f;
    f.epsilon = std::max(diag * 1e-5f, 1e-8f);
    if (!std::isfinite(f.width) || !std::isfinite(f.height) || !std::isfinite(f.rayDistance) ||
        f.width <= 0 || f.height <= 0) {
        error = "Invalid projection frame"; return false;
    }
    return true;
}

} // namespace sf
