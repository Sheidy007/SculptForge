// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "core/Parts.h"
#include "core/SculptReview.h"
#include "core/Tube.h"

namespace sf::forms {
inline Json vectorJson(glm::vec3 p) {
    Json v = Json::array();
    v.push(p.x);
    v.push(p.y);
    v.push(p.z);
    return v;
}
inline bool vectorArg(const Args& a, const char* k, glm::vec3& v) {
    char extra;
    return sscanf(argString(a, k).c_str(), " %f,%f,%f %c", &v.x, &v.y, &v.z, &extra) == 3 &&
           std::isfinite(glm::length(v));
}
inline void card(Document& d, Json data) {
    Json cards = d.projectSettings["sculptCards"];
    if (!cards.isObject()) cards = Json::object();
    data.set("name", d.activePartInfo().name);
    cards.set(std::to_string(d.activePartInfo().id), data);
    d.projectSettings.set("sculptCards", cards);
    d.modified = true;
}
inline CommandResult add(Document& d, Mesh m, std::string name, std::vector<uint32_t> hide = {}) {
    if (!m.triangleCount()) return {false, "Empty mesh"};
    UndoRecord r;
    r.label = name;
    r.part = std::make_shared<PartStep>();
    r.part->returnTo = d.activePartInfo().id;
    int at = d.addPart(std::move(m), d.uniquePartName(name), false, d.activePart + 1);
    r.part->id = d.parts[at].id;
    r.part->at = at;
    r.part->hid = hide;
    for (auto& p : d.parts)
        if (std::find(hide.begin(), hide.end(), p.id) != hide.end()) p.visible = false;
    d.selectPart(at);
    d.undo.push(std::move(r));
    d.modified = true;
    return {true, "Created part " + std::to_string(d.activePartInfo().id)};
}
inline void install(CommandRegistry& reg) {
    using T = ParamSpec::Type;
    reg.add({"sculpt_card",
             "Store active Part role, parent and reference observations. Refresh after recalibration.",
             {{"role", T::String, "Anatomical role", true},
              {"parent_id", T::Number, "Source part", false},
              {"landmarks", T::String, "Source, side, normalized u,v and confidence per observation", false}},
             [](Document& d, const Args& a) -> CommandResult {
                 auto id = argNumber(a, "parent_id", 0);
                 bool found = id == 0;
                 for (auto& p : d.parts)
                     if (p.id == id && p.id != d.activePartInfo().id) found = true;
                 if (!found) return {false, "Invalid parent"};
                 Json c = d.projectSettings["sculptCards"][std::to_string(d.activePartInfo().id)];
                 if (!c.isObject() || c["name"].asString() != d.activePartInfo().name) c = Json::object();
                 c.set("role", argString(a, "role"));
                 c.set("parent_id", id);
                 if (a.contains("landmarks")) {
                     c.set("landmarks", argString(a, "landmarks"));
                     c.set("calibration", review::calibration(d));
                 }
                 card(d, c);
                 return {true, "Saved role"};
             }});
    reg.add({"sculpt_loft",
             "Build a closed editable volume along +Z. Edit stored rings and submit again as a new variant.",
             {{"rings", T::String, "2..128 ascending x,y,z,half_width,half_height,roll_degrees separated by |", true},
              {"name", T::String, "Part name", false}},
             [](Document& d, const Args& a) -> CommandResult {
                 Mesh m;
                 std::stringstream in(argString(a, "rings"));
                 std::string row;
                 int count = 0;
                 constexpr int n = 48;
                 glm::vec3 first{}, last{};
                 while (std::getline(in, row, '|')) {
                     float x, y, z, w, h, r;
                     char tail;
                     if (++count > 128 ||
                         sscanf(row.c_str(), " %f,%f,%f,%f,%f,%f %c", &x, &y, &z, &w, &h, &r, &tail) != 6 ||
                         !(w > 0 && h > 0 && std::abs(x) + std::abs(y) + std::abs(z) + w + h + std::abs(r) < 1e6f) ||
                         (count > 1 && z <= last.z))
                         return {false, "Invalid section or non-increasing Z"};
                     last = {x, y, z};
                     if (count == 1) first = last;
                     r = glm::radians(r);
                     for (int j = 0; j < n; j++) {
                         float t = 6.28318530718f * j / n, u = w * std::cos(t), v = h * std::sin(t);
                         m.positions.emplace_back(x + u * std::cos(r) - v * std::sin(r),
                                                  y + u * std::sin(r) + v * std::cos(r), z);
                         if (count > 1) {
                             int i = (count - 2) * n + j, k = (count - 2) * n + (j + 1) % n;
                             m.triangles.emplace_back(i, k, i + n);
                             m.triangles.emplace_back(k, k + n, i + n);
                         }
                     }
                 }
                 if (count < 2) return {false, "Need two sections"};
                 int end = count * n;
                 m.positions.push_back(first);
                 m.positions.push_back(last);
                 for (int j = 0; j < n; j++) {
                     int k = (j + 1) % n;
                     m.triangles.emplace_back(end, k, j);
                     m.triangles.emplace_back(end + 1, end - n + j, end - n + k);
                 }
                 m.rebuildTopology();
                 m.recomputeAllNormals();
                 auto result = add(d, std::move(m), argString(a, "name", "Loft"));
                 Json c = Json::object();
                 c.set("rings", argString(a, "rings"));
                 card(d, c);
                 return result;
             }});
    reg.add({"sculpt_move",
             "Smooth local move on active mesh. Local coordinates, depth measured along normal. Honors masks and "
             "hidden vertices.",
             {{"center", T::String, "x,y,z", true},
              {"normal", T::String, "x,y,z", true},
              {"delta", T::String, "x,y,z", true},
              {"radius", T::Number, "Positive scene radius", true},
              {"depth", T::Number, "Positive half-depth", true}},
             [](Document& d, const Args& a) -> CommandResult {
                 glm::vec3 center, n, delta;
                 float r = argNumber(a, "radius", 0), depth = argNumber(a, "depth", 0);
                 if (!vectorArg(a, "center", center) || !vectorArg(a, "normal", n) || !vectorArg(a, "delta", delta) ||
                     !(glm::length(n) > 1e-6f && r > 0 && depth > 0 && std::isfinite(r + depth) &&
                       glm::length(delta) > 0 && glm::length(delta) <= r))
                     return {false, "Invalid move or delta longer than radius"};
                 if (!d.activePartInfo().visible || d.mesh.multires || !d.mesh.tube.points.empty() ||
                     !d.mesh.forgespheres.empty())
                     return {false, "Select visible plain mesh"};
                 n = glm::normalize(n);
                 Mesh m = d.mesh;
                 float weight = m.layerTargetWeight(d.activeLayer);
                 if (std::abs(weight) < 1e-5f) return {false, "Inactive layer"};
                 auto& dst = m.layerTarget(d.activeLayer);
                 int touched = 0;
                 for (uint32_t i = 0; i < m.positions.size(); i++) {
                     glm::vec3 v = m.positions[i] - center;
                     float z = glm::dot(v, n);
                     float t = glm::length(glm::vec2(glm::length(v - n * z) / r, z / depth));
                     if (t < 1 && !m.vertexHidden(i) && m.maskAt(i) < 1) {
                         dst[i] += delta * ((1 - t) * (1 - t) * (1 + 2 * t) * (1 - m.maskAt(i)) / weight);
                         ++touched;
                     }
                 }
                 if (!touched) return {false, "No editable vertices in footprint"};
                 if (!m.layers.empty()) m.evaluateAll();
                 m.recomputeAllNormals();
                 d.replaceMeshUndoable(std::move(m), "Local move");
                 return {true, "Moved vertices " + std::to_string(touched)};
             }});
    reg.add({"sculpt_lid",
             "Project local guide radially onto visible active eye. Creates editable ribbon with variable radii.",
             {{"points", T::String, "x,y,z,r | ...", true},
              {"lift", T::Number, "Surface offset", false},
              {"thickness", T::Number, "Fraction of width", false},
              {"roll", T::Number, "Degrees", false}},
             [](Document& d, const Args& a) -> CommandResult {
                 TubeShape shape;
                 std::string error;
                 auto b = d.mesh.bounds();
                 auto parent = d.activePartInfo().id;
                 if (!d.activePartInfo().visible || !b.valid() ||
                     !parseTubePoints(argString(a, "points"), 0.03f, shape.points, error) || shape.points.size() < 2)
                     return {false, "Select eye and supply two or more guides " + error};
                 shape.profile = TubeShape::Profile::Ribbon;
                 shape.thickness = argNumber(a, "thickness", 0.35);
                 shape.roll = argNumber(a, "roll", 0);
                 for (auto& p : shape.points) {
                     auto v = p.position - b.center();
                     if (!(glm::length(v) > 1e-6f)) return {false, "Guide at eye center"};
                     v = glm::normalize(v);
                     RayHit h;
                     if (!d.bvh.raycast(d.mesh, b.center() + glm::length(b.extent()) * 2.f * v, -v, h))
                         return {false, "Guide missed eye"};
                     p.position = glm::vec3(d.activePartInfo().transform *
                                            glm::vec4(h.position + float(argNumber(a, "lift", 0)) * h.normal, 1));
                 }
                 auto result = tubeAdd(d, shape, false, "Lid", nullptr, true);
                 if (result.ok) {
                     Json c = Json::object();
                     c.set("parent_id", double(parent));
                     c.set("role", "lid");
                     card(d, c);
                 }
                 return result;
             }});
    reg.add({"sculpt_merge_copy",
             "Join all visible Parts as one mesh. Originals hidden, undo restores. Copies can lose layers, UV, masks "
             "and guides. No welding.",
             {{"ids", T::String, "Exact visible IDs space separated", true},
              {"flatten", T::Bool, "Acknowledge lost attributes on copy", true}},
             [](Document& d, const Args& a) -> CommandResult {
                 std::istringstream in(argString(a, "ids"));
                 std::set<uint32_t> ids;
                 uint32_t id;
                 while (in >> id)
                     if (!ids.insert(id).second) return {false, "Duplicate ID"};
                 std::vector<uint32_t> hide;
                 for (auto& p : d.parts)
                     if (p.visible) hide.push_back(p.id);
                 if (!in.eof() || !argBool(a, "flatten", false) || !d.activePartInfo().visible || hide.size() < 2 ||
                     ids != std::set<uint32_t>(hide.begin(), hide.end()))
                     return {false, "Confirm flatten and exact visible set including active part"};
                 return add(d, mergedVisibleMesh(d), "Assembly", hide);
             }});
}
} // namespace sf::forms
