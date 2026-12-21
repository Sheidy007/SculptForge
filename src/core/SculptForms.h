// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "core/Cut.h"
#include "core/FaceGroups.h"
#include "core/Parts.h"
#include "core/SculptReview.h"
#include "core/Skeleton.h"
#include "core/TextureTransfer.h"
#include "core/Tube.h"
#include <sstream>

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
// A projected variable-width stroke. Axial depth and facing separate nearby sheets
// (e.g. opposing folds). Use the strongest footprint once, even at crossing paths.
inline CommandResult curveRelief(Document& d, const Args& a) {
    const Mesh& src = d.mesh;
    glm::vec3 n;
    float depth = argNumber(a, "depth", 0), width = argNumber(a, "width", 1);
    float height = argNumber(a, "height", 0), facing = argNumber(a, "facing", .05);
    float strength = argNumber(a, "strength", 1), core = argNumber(a, "core", 0);
    bool mask = argBool(a, "mask", false), fit = argBool(a, "fit", false);
    if (!vectorArg(a, "axis", n) || !(glm::length(n) > 1e-6f && depth > 0 && width > 0 &&
        facing >= -1 && facing < 1 && strength > 0 && strength <= 1 && core >= 0 && core < 1 &&
        std::isfinite(depth + width + height)) || (!mask && !fit && !height))
        return {false, "Invalid axis, depth, width, facing, strength, core or height"};
    if (!d.activePartInfo().visible || src.multires || !src.tube.points.empty() ||
        !src.forgespheres.empty() || src.normals.size() != src.positions.size())
        return {false, "Select visible plain mesh with normals"};
    n = glm::normalize(n);
    std::vector<std::vector<TubePoint>> paths;
    std::istringstream input(argString(a, "points"));
    size_t count = 0;
    std::string path, error;
    while (std::getline(input, path, '/')) {
        auto& line = paths.emplace_back();
        if (!parseTubePoints(path, 0, line, error) || line.size() < 2 || (count += line.size()) > 256)
            return {false, "Use 2+ points per path, 256 total. " + error};
        for (auto& p : line)
            if (!(p.radius > 0 && std::isfinite(glm::length(p.position) + p.radius * width +
                                                 std::abs(height) * p.radius)))
                return {false, "Supply finite points with positive radius"};
    }
    if (!count || count * src.positions.size() > 120000000ull) return {false, "Empty or too complex"};
    Mesh m = src;
    int layer = mask ? -1 : m.addLayer(argString(a, "name", "Curve relief"));
    if (mask) m.mask.assign(src.vertexCount(), 1.f);
    int changed = 0;
    for (uint32_t i = 0; i < src.vertexCount(); ++i) {
        if (src.vertexHidden(i) || src.maskAt(i) >= 1) continue;
        float align = glm::dot(src.normals[i], n);
        if (align <= facing) continue;
        float best = 0, shift = 0;
        for (const auto& line : paths) {
            for (size_t j = 1; j < line.size(); ++j) {
                const auto& u = line[j-1];
                const auto& v = line[j];
                glm::vec3 ab = v.position - u.position, q = src.positions[i] - u.position;
                glm::vec3 side = ab - n * glm::dot(ab, n);
                float len2 = glm::dot(side, side);
                if (len2 < 1e-16f) continue;
                float t = glm::clamp(glm::dot(q, side) / len2, 0.f, 1.f);
                q -= ab * t;
                float z = glm::dot(q, n), r = glm::mix(u.radius, v.radius, t);
                if (std::abs(z) >= depth) continue;
                float x = glm::length(q - z * n) / (r * width);
                if (x >= 1) continue;
                float w = (1 - glm::smoothstep(core, 1.f, x)) *
                          (1 - glm::smoothstep(.76f, 1.f, std::abs(z) / depth));
                if (w > best) {
                    best = w;
                    shift = glm::clamp(height * r - (fit ? z : 0.f), -depth, depth);
                }
            }
        }
        float w = best * strength * (1 - src.maskAt(i)) *
                  glm::smoothstep(facing, std::min(1.f, facing + .24f), align);
        if (!(w > 0) || (!mask && !shift)) continue;
        if (mask) m.mask[i] = 1 - w;
        else m.layers[layer].delta[i] = n * (w * shift);
        ++changed;
    }
    if (!changed) return {false, "No editable vertices in curve footprint"};
    if (!mask) {
        m.evaluateAll();
        m.recomputeAllNormals();
    }
    d.replaceMeshUndoable(std::move(m), mask ? "Curve mask" : "Curve relief");
    if (!mask) d.activeLayer = layer;
    return {true, (mask ? std::string("Masked") : "Layer " + std::to_string(layer)) +
                  ", affected vertices " + std::to_string(changed)};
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
inline CommandResult splitCopy(Document& d, Mesh a, Mesh b, const std::string& name) {
    if (!a.triangleCount() || !b.triangleCount()) return {false, "Both sides must contain geometry"};
    auto& source = d.activePartInfo();
    auto previous = source.id;
    auto shading = source.shading;
    auto glass = source.glass;
    auto ai = source.ai;
    auto baseName = source.name;
    UndoRecord r;
    r.label = "Separate copy";
    r.part = std::make_shared<PartStep>();
    auto& step = *r.part;
    step.returnTo = previous;
    step.hid.push_back(previous);
    auto put = [&](Mesh piece, const std::string& title) {
        auto i = d.addPart(std::move(piece), title, false);
        auto& p = d.parts[i];
        p.glass = glass;
        p.shading = shading;
        p.ai = ai;
        return i;
    };
    int rest = put(std::move(b), baseName + " remainder");
    step.copies.push_back(d.parts[rest].id);
    int at = put(std::move(a), name.empty() ? baseName + " piece" : name);
    step.id = d.parts[at].id;
    step.at = at;
    d.activePartInfo().visible = false;
    d.selectPart(at);
    Json report = Json::object();
    report.set("source_hidden", double(previous));
    report.set("piece", double(step.id));
    report.set("remainder", double(step.copies[0]));
    report.set("piece_faces", double(d.mesh.triangleCount()));
    report.set("remaining_faces", double(d.partMesh(rest).triangleCount()));
    report.set("uv", d.mesh.hasUvs());
    report.set("textured", bool(d.mesh.texture));
    report.set("skin", skinFits(d.mesh));
    d.undo.push(std::move(r));
    d.modified = true;
    return {true, report.dump()};
}
inline void separationTools(CommandRegistry& reg) {
    using T = ParamSpec::Type;
    reg.add({"part_detach",
             "Extract one region as two editable parts while hiding the original. Preview first. Triangle comes from "
             "frame_pick. Does not cap borders.",
             {{"mode", T::String, "island (connected shell), group, uv, angle, mask or hidden", true},
              {"triangle", T::Number, "Seed triangle on active part", false},
              {"angle", T::Number, "Plane grouping tolerance in degrees 1..180", false},
              {"threshold", T::Number, "Mask mean threshold 0..1", false},
              {"name", T::String, "New piece name", false},
              {"preview", T::Bool, "Default true. False commits as a single undo step.", false}},
             [](Document& d, const Args& a) -> CommandResult {
                 const auto& m = d.mesh;
                 if (!d.activePartInfo().visible || d.activePartInfo().moved() || !m.triangleCount() || m.micro ||
                     m.multires || !m.forgespheres.empty() || !m.tube.empty())
                     return {false, "Select visible baked mesh in part space first"};
                 auto mode = argString(a, "mode");
                 std::vector<uint8_t> keep(m.triangleCount());
                 if (mode == "hidden")
                     keep = trianglesIn(m, TriangleSet::Hidden);
                 else if (mode == "mask") {
                     double threshold = argNumber(a, "threshold", .5);
                     if (!(threshold >= 0 && threshold <= 1) || !m.hasMask())
                         return {false, "Need mask and threshold 0..1"};
                     for (size_t i = 0; i < keep.size(); i++) {
                         auto t = m.triangles[i];
                         keep[i] =
                             !m.triangleHidden(i) && (m.maskAt(t.x) + m.maskAt(t.y) + m.maskAt(t.z)) / 3.f >= threshold;
                     }
                 } else {
                     double seed = argNumber(a, "triangle", -1), angle = argNumber(a, "angle", 30);
                     if (!(seed >= 0 && seed < keep.size() && seed == int(seed)) || m.triangleHidden(uint32_t(seed)))
                         return {false, "Select a visible seed triangle"};
                     std::vector<uint32_t> labels;
                     if (mode == "island")
                         labels = groupsByConnectivity(m);
                     else if (mode == "uv" && m.hasUvs())
                         labels = groupsByUvs(m);
                     else if (mode == "angle" && angle >= 1 && angle <= 180)
                         labels = groupsByNormals(m, float(angle));
                     else if (mode == "group" && m.hasFaceGroups())
                         labels = m.facegroups;
                     if (labels.size() != keep.size()) return {false, "Missing groups, UVs or invalid mode/angle"};
                     for (size_t i = 0; i < keep.size(); i++)
                         keep[i] = !m.triangleHidden(i) && labels[i] == labels[size_t(seed)];
                 }
                 auto n = size_t(std::count(keep.begin(), keep.end(), 1));
                 if (!n || n == keep.size()) return {false, "No separation. Try another region, mask, or part_bisect."};
                 if (argBool(a, "preview", true)) {
                     Json info = Json::object();
                     info.set("selected", double(n));
                     info.set("remainder", double(keep.size() - n));
                     info.set("applied", false);
                     info.set("source_id", double(d.activePartInfo().id));
                     return {true, info.dump()};
                 }
                 if (m.skin && !skinFits(m)) return {false, "Invalid source weights"};
                 auto build = [&]() {
                     Mesh piece = extractTriangles(m, keep);
                     if (m.skin) {
                         // extractTriangles numbers vertices in first-use triangle/corner order.
                         auto w = std::make_shared<SkinWeights>();
                         std::vector<uint8_t> seen(m.vertexCount());
                         for (size_t i = 0; i < keep.size(); i++)
                             if (keep[i])
                                 for (int k = 0; k < 3; k++) {
                                     auto v = m.triangles[i][k];
                                     if (seen[v]) continue;
                                     seen[v] = 1;
                                     w->joints.push_back(m.skin->weights->joints[v]);
                                     w->weights.push_back(m.skin->weights->weights[v]);
                                 }
                         piece.skin = reskinned(piece, *m.skin, w);
                     }
                     return piece;
                 };
                 Mesh piece = build();
                 piece.clearHidden();
                 for (auto& t : keep)
                     t = !t;
                 Mesh rest = build();
                 if (m.skin && (!skinFits(piece) || !skinFits(rest))) return {false, "Skin transfer failed"};
                 return splitCopy(d, std::move(piece), std::move(rest), argString(a, "name"));
             }});
    reg.add({"part_bisect",
             "Plane through point; makes two independent closed pieces from a watertight mesh. Original hidden. Caps "
             "need new UVs. Do before rigging.",
             {{"point", T::String, "Part-space x,y,z", true},
              {"normal", T::String, "Plane normal x,y,z", true},
              {"name", T::String, "Name of positive half", false}},
             [](Document& d, const Args& a) -> CommandResult {
                 const auto& m = d.mesh;
                 if (!d.activePartInfo().visible || d.activePartInfo().moved() || m.skin || m.micro || m.multires ||
                     !m.tube.empty() || !m.forgespheres.empty() || !m.triangleCount() || m.hasHidden() ||
                     !isWatertight(m))
                     return {false, "Use a visible, closed, baked, unrigged mesh without hidden triangles"};
                 glm::vec3 center, x;
                 if (!vectorArg(a, "point", center) || !vectorArg(a, "normal", x) || glm::length(x) < 1e-6f)
                     return {false, "Invalid plane"};
                 x = glm::normalize(x);
                 auto y = glm::normalize(glm::cross(x, std::abs(x.y) < .9f ? glm::vec3(0, 1, 0) : glm::vec3(0, 0, 1)));
                 auto z = glm::cross(x, y);
                 auto b = m.bounds();
                 float scale = glm::length(b.extent());
                 if (!(scale > 0 && std::abs(glm::dot(center - b.center(), x)) < scale))
                     return {false, "Plane outside bounds"};
                 center = b.center() + x * glm::dot(center - b.center(), x);
                 glm::mat4 view = glm::mat4(glm::transpose(glm::mat3(x, y, z)) / scale);
                 view[3] = glm::vec4(-glm::mat3(view) * center, 1);
                 Mesh halves[2];
                 std::string error;
                 for (int k = 0; k < 2; k++) {
                     std::vector<glm::dvec2> region;
                     if (!cutRegion(CutShape::Line, {{0, -1}, {0, 1}}, bool(k), false, region, error) ||
                         !cutMesh(m, view, region, CutMode::Away, 0, halves[k], error) || !isWatertight(halves[k]))
                         return {false, "Both halves must be closed. " + error};
                 }
                 return splitCopy(d, std::move(halves[0]), std::move(halves[1]), argString(a, "name"));
             }});
    reg.add({"part_join_copy",
             "Join only the specified visible IDs; all other parts stay untouched. Shared atlas retained; different "
             "textures require repack=true. No welding or boolean. Originals hidden.",
             {{"ids", T::String, "Space separated part IDs, include active", true},
              {"repack", T::Bool, "Allow new UVs and composite material transfer", false},
              {"name", T::String, "New name", false}},
             [](Document& d, const Args& a) -> CommandResult {
                 std::istringstream input(argString(a, "ids"));
                 std::vector<uint32_t> hide;
                 std::vector<const Mesh*> parts;
                 std::string token;
                 while (input >> token) {
                     char* end = nullptr;
                     auto raw = std::strtoull(token.c_str(), &end, 10);
                     if (*end || !raw || raw > UINT32_MAX || std::find(hide.begin(), hide.end(), raw) != hide.end())
                         return {false, "Invalid or duplicate part ID"};
                     auto id = uint32_t(raw);
                     int i = d.partIndex(id);
                     if (i < 0 || !d.parts[i].visible || d.parts[i].moved() || d.partMesh(i).skin ||
                         d.partMesh(i).multires || d.partMesh(i).micro || !d.partMesh(i).triangleCount())
                         return {false, "Join unrigged visible meshes in part space before subdivision"};
                     hide.push_back(id);
                     parts.push_back(&d.partMesh(i));
                 }
                 if (parts.size() < 2 || std::find(hide.begin(), hide.end(), d.activePartInfo().id) == hide.end())
                     return {false, "Include active and at least one other part"};
                 bool same = std::all_of(parts.begin(), parts.end(),
                                         [&](const Mesh* m) { return m->texture == parts.front()->texture; });
                 if (!same && !argBool(a, "repack", false))
                     return {false, "Different textures. Confirm repack for new UVs or keep parts separate."};
                 Mesh out = mergeMeshes(parts);
                 std::string error;
                 if (same) {
                     out.texture = parts.front()->texture;
                     out.paintToTexture = parts.front()->paintToTexture;
                 } else if (!carryMergedTextures(parts, out, error))
                     return {false, "Texture transfer failed: " + error};
                 return add(d, std::move(out), argString(a, "name", "Assembly"), hide);
             }});
}
inline void install(CommandRegistry& reg) {
    separationTools(reg);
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
              {"protect", T::Bool, "Block topology edits and mergers in strict mode", false},
              {"depth_limit", T::Number, "Maximum local handle depth. Zero clears", false},
              {"defect", T::String, "Unresolved visual discrepancy", false},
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
                 if (a.contains("parent_id") || !c.has("parent_id")) c.set("parent_id", id);
                 if (a.contains("protect")) c.set("protect", argBool(a, "protect", false));
                 if (a.contains("depth_limit")) {
                     double limit = argNumber(a, "depth_limit", -1);
                     if (!(limit >= 0 && std::isfinite(limit))) return {false, "Invalid depth limit"};
                     c.set("depth_limit", limit);
                 }
                 if (a.contains("defect")) {
                     auto defect = argString(a, "defect");
                     if (defect.size() > 512) return {false, "Keep defect under 512 bytes"};
                     c.set("defect", defect);
                 }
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
    reg.add({"sculpt_relief",
             "Emboss a curve on a new sculpt layer, or mask everything outside its footprint. Local coordinates. "
             "Respects masks and hidden vertices. Preserves topology, skin and UVs.",
             {{"points", T::String, "x,y,z,r | ... ; separate independent paths with /", true},
              {"axis", T::String, "Outward x,y,z, also used to project the curve", true},
              {"depth", T::Number, "Positive half depth and maximum displacement", true},
              {"width", T::Number, "Footprint radius multiplier (default 1)", false},
              {"height", T::Number, "Signed height in guide radii", false},
              {"fit", T::Bool, "Measure height from guide instead of current surface", false},
              {"mask", T::Bool, "Only restrict editable area to the curve", false},
              {"facing", T::Number, "Minimum normal dot axis, -1 to below 1", false},
              {"core", T::Number, "Flat fraction of radius, 0 to below 1", false},
              {"strength", T::Number, "Blend, above 0 to 1", false},
              {"name", T::String, "New sculpt layer name", false}},
             curveRelief});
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
              {"opening", T::Number, "Signed displacement along local Y, tapers to zero at both ends", false},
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
                 double opening = argNumber(a, "opening", 0);
                 if (!(std::abs(opening) <= glm::length(b.extent()) && shape.thickness > 0 && shape.thickness <= 1 &&
                       std::isfinite(shape.roll) && std::isfinite(argNumber(a, "lift", 0))))
                     return {false, "Invalid opening, thickness, roll or lift"};
                 size_t at = 0;
                 for (auto& p : shape.points) {
                     float t = float(at++) / float(shape.points.size() - 1);
                     p.position.y += float(opening) * 4 * t * (1 - t);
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
