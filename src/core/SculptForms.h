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
    reg.add({"sculpt_landmark",
             "Add one observation on a calibrated plane. Distinct observations stay independent.",
             {{"source", T::Number, "Reference index", true},
              {"label", T::String, "Anatomical feature", true},
              {"side", T::String, "left, right or center", true},
              {"u", T::Number, "From image left", true},
              {"v", T::Number, "From image top", true},
              {"confidence", T::Number, "0..1", true}},
             [](Document& d, const Args& a) -> CommandResult {
                 double i = argNumber(a, "source", -1), u = argNumber(a, "u", -1), v = argNumber(a, "v", -1),
                        confidence = argNumber(a, "confidence", -1);
                 auto side = argString(a, "side"), label = argString(a, "label");
                 if (!(i >= 0 && i < d.references.size() && int(i) == i && u >= 0 && u <= 1 && v >= 0 && v <= 1 &&
                       confidence >= 0 && confidence <= 1) ||
                     (side != "left" && side != "right" && side != "center") || label.empty() || label.size() > 96)
                     return {false, "Invalid landmark"};
                 auto& ref = d.references[size_t(i)];
                 if (!ref.image || ref.mode != ReferenceMode::Scene || ref.sceneHeight <= 0 || ref.stretch <= 0)
                     return {false, "Calibrate reference plane first"};
                 Json c = d.projectSettings["sculptCards"][std::to_string(d.activePartInfo().id)];
                 if (!c.isObject()) c = Json::object();
                 Json points = Json::array(), point = Json::object();
                 for (auto& p : c["points"].items())
                     if (p["source"].asNumber() != i || p["side"].asString() != side || p["label"].asString() != label)
                         points.push(p);
                 if (points.size() >= 64) return {false, "64 landmarks per part"};
                 point.set("source", i);
                 point.set("label", label);
                 point.set("side", side);
                 point.set("confidence", confidence);
                 point.set("u", u);
                 point.set("v", v);
                 point.set("reference", ref.name);
                 glm::vec3 x, y, n;
                 ref.axes(x, y, n);
                 auto p = ref.origin +
                          x * float(((ref.flipX ? 1 - u : u) - .5) * ref.sceneHeight * ref.aspect() * ref.stretch) +
                          y * float(((ref.flipY ? 1 - v : v) - .5) * ref.sceneHeight);
                 point.set("plane_position", vectorJson(p));
                 point.set("plane_normal", vectorJson(n));
                 point.set("calibration", review::calibration(d));
                 points.push(point);
                 c.set("points", points);
                 card(d, c);
                 return {true, point.dump()};
             }});
    reg.add({"mane_guide",
             "Move a guide and its direct secondary locks by one smooth falloff along each curve. One grouped undo.",
             {{"ids", T::String, "Exact root and child IDs separated by spaces", true},
              {"at", T::Number, "Normalized guide index 0..1", true},
              {"span", T::Number, "Normalized falloff width 0..1", true},
              {"delta", T::String, "World x,y,z", true}},
             [](Document& d, const Args& a) -> CommandResult {
                 auto root = d.activePartInfo().id;
                 float at = argNumber(a, "at", -1), span = argNumber(a, "span", -1);
                 glm::vec3 delta;
                 if (!(at >= 0 && at <= 1 && span > 0 && span <= 1) || !vectorArg(a, "delta", delta))
                     return {false, "Invalid falloff or delta"};
                 std::istringstream input(argString(a, "ids"));
                 std::set<uint32_t> ids;
                 uint32_t id;
                 while (input >> id)
                     if (!ids.insert(id).second) return {false, "Duplicate ID"};
                 if (!input.eof() || ids.empty() || ids.size() > 24) return {false, "Expected 1..24 IDs"};
                 std::vector<std::pair<int, Mesh>> prepared;
                 size_t faces = 0;
                 for (int i = 0; i < d.partCount(); i++) {
                     auto& p = d.parts[i];
                     auto& c = d.projectSettings["sculptCards"][std::to_string(p.id)];
                     if (p.id != root && c["parent_id"].asNumber() != root) continue;
                     if (!c["role"].asString().starts_with("mane")) continue;
                     if (!ids.erase(p.id) || p.moved() || !p.visible || !tubeMatchesMesh(d.partMesh(i)))
                         return {false, "Review visible unmodified guide group"};
                     for (auto& other : d.parts)
                         if (other.id != p.id && other.data == p.data) return {false, "Make linked guides independent"};
                     auto shape = d.partMesh(i).tube;
                     if (shape.points.size() < 2) return {false, "Not an editable guide"};
                     for (size_t k = 0; k < shape.points.size(); k++) {
                         float t = std::min(1.f, std::abs(float(k) / (shape.points.size() - 1) - at) / span);
                         shape.points[k].position += delta * ((1 - t) * (1 - t) * (1 + 2 * t));
                     }
                     if (!tubeValidate(shape).empty()) return {false, "Invalid resulting guide"};
                     auto m = tubeMesh(shape);
                     if (!m.triangleCount() || (faces += m.triangleCount()) > 1000000)
                         return {false, "Reduce group resolution"};
                     prepared.emplace_back(i, std::move(m));
                 }
                 if (!ids.empty() || prepared.empty() ||
                     std::none_of(prepared.begin(), prepared.end(), [&](auto& p) { return p.first == d.activePart; }))
                     return {false, "Select the parent and supply its entire group"};
                 auto batch = nextUndoSeq();
                 for (auto& [i, m] : prepared) {
                     d.selectPart(i);
                     d.replaceMeshUndoable(std::move(m), "Mane guide");
                     d.undo.lastUndo()->batch = batch;
                 }
                 d.selectPart(d.partIndex(root));
                 return {true, "Updated " + std::to_string(prepared.size()) + " locks"};
             }});
    reg.add({"mane_visibility",
             "Show or hide all parts tagged with a mane role.",
             {{"visible", T::Bool, "Show all mane parts", true}},
             [](Document& d, const Args& a) -> CommandResult {
                 int changed = 0;
                 for (auto& p : d.parts) {
                     auto& c = d.projectSettings["sculptCards"][std::to_string(p.id)];
                     if (c["name"].asString() == p.name && c["role"].asString().starts_with("mane")) {
                         p.visible = argBool(a, "visible", false);
                         ++changed;
                     }
                 }
                 if (!changed) return {false, "No tagged mane parts"};
                 d.modified = true;
                 return {true, "Set visibility on " + std::to_string(changed) + " locks"};
             }});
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
             {{"pick_id", T::String,
               "Latest unobstructed frame_pick. Required in strict mode. Supplies center and normal.", false},
              {"center", T::String, "Local x,y,z unless using pick_id", false},
              {"normal", T::String, "Local x,y,z unless using pick_id", false},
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
                 d.syncBvh();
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
