// SculptForge - open source digital sculpting
// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/AgentTools.h"

#include "core/Commands.h"
#include "core/Json.h"
#include "core/MeshCheck.h"
#include "core/Multires.h"
#include "core/SculptForms.h"
#include "core/SculptWorkspace.h"
#include "core/Skeleton.h"
#include "core/Texture.h"
#include <algorithm>

#include <cmath>
#include <cstdio>
#include <sstream>

namespace sf {

namespace {

std::string num(double v) {
    char buf[32];
    std::snprintf(buf, sizeof buf, "%.4g", v);
    return buf;
}

std::string vecText(const glm::vec3& v) { return num(v.x) + "," + num(v.y) + "," + num(v.z); }

bool parseVec(const std::string& s, glm::vec3& out) {
    return std::sscanf(s.c_str(), " %f , %f , %f", &out.x, &out.y, &out.z) == 3;
}

// Part by name (exact) or index; "" = the active Part.
int partArg(const Document& doc, const std::string& value) {
    if (value.empty()) return doc.activePart;
    if (const int i = doc.findPart(value); i >= 0) return i;
    char* end = nullptr;
    const long n = std::strtol(value.c_str(), &end, 10);
    return end && *end == '\0' && n >= 0 && n < doc.partCount() ? int(n) : -1;
}

std::string partLine(const Document& doc, int i) {
    const AABB b = doc.partMesh(i).bounds();
    const glm::vec3 size = b.valid() ? b.max - b.min : glm::vec3(0.0f);
    const glm::vec3 centre = b.valid() ? (b.max + b.min) * 0.5f : glm::vec3(0.0f);
    return "size " + vecText(size) + " (w,h,d), centre " + vecText(centre);
}

} // namespace

void registerAgentTools(CommandRegistry& reg) {
    forms::install(reg);
    workspace::install(reg);
    using T = ParamSpec::Type;
    CommandRegistry* registry = &reg; // (the registry outlives its commands)

    reg.add({"asset_check",
             "Non-destructive technical checks for any active mesh. UV sampling covers tile 1001 only. Open boundaries "
             "and mirrored UVs may be intentional.",
             {{"stretch", T::Number, "Warn on UV singular-value ratio above this (default 4).", false},
              {"slender", T::Number, "Triangle quality below this (default 0.03).", false}},
             [](Document& d, const Args& a) -> CommandResult {
                 auto& m = d.mesh;
                 if (!m.triangleCount()) return {false, "Select a mesh"};
                 double stretch = argNumber(a, "stretch", 4), slender = argNumber(a, "slender", .03);
                 if (!(stretch >= 1 && stretch <= 10000 && slender >= 0 && slender <= 1))
                     return {false, "Invalid limits"};
                 Json out = Json::object(), issues = Json::object();
                 auto report = checkMesh(m);
                 for (int k = 0; k < kMeshIssueCount; k++)
                     issues.set(meshIssueName(MeshIssue(k)), double(report.count[k]));
                 out.set("mesh", issues);
                 out.set("quads", double(m.quadCount()));
                 out.set("has_uv", m.hasUvs());
                 out.set("texture", bool(m.texture));
                 out.set("sculpt_layers", int(m.layers.size()));
                 out.set("skin", m.skin ? (skinFits(m) ? "fits" : "invalid") : "none");
                 int thin = 0, stretched = 0, collapsed = 0, negative = 0, outside = 0;
                 constexpr int side = 512;
                 std::vector<uint8_t> hits(side * side);
                 int covered = 0, overlaps = 0;
                 uint64_t budget = 0;
                 for (size_t i = 0; i < m.triangles.size(); i++) {
                     auto t = m.triangles[i];
                     glm::dvec3 e = m.positions[t.y] - m.positions[t.x], f = m.positions[t.z] - m.positions[t.x];
                     double area = glm::length(glm::cross(e, f)), ee = glm::dot(e, e), ff = glm::dot(f, f),
                            ef = glm::dot(e, f);
                     if (area <= 0 || 2 * std::sqrt(3.) * area < slender * (2 * ee + 2 * ff - 2 * ef)) ++thin;
                     if (!m.hasUvs()) continue;
                     auto x = m.uvs[3 * i], y = m.uvs[3 * i + 1], z = m.uvs[3 * i + 2];
                     glm::dvec2 u = y - x, v = z - x;
                     double det = u.x * v.y - u.y * v.x;
                     if (det < 0) ++negative;
                     if (!(std::abs(det) > 1e-14 && area > 0)) {
                         ++collapsed;
                         continue;
                     }
                     // trace(J^T J) / |det J| = sigma_max/sigma_min + its reciprocal.
                     double ratio =
                         (ff * glm::dot(u, u) + ee * glm::dot(v, v) - 2 * ef * glm::dot(u, v)) / (area * std::abs(det));
                     if (ratio > stretch + 1 / stretch) ++stretched;
                     auto lo = glm::min(x, glm::min(y, z)), hi = glm::max(x, glm::max(y, z));
                     if (!(lo.x >= 0 && lo.y >= 0 && hi.x <= 1 && hi.y <= 1)) {
                         ++outside;
                         continue;
                     }
                     budget += uint64_t((2 + side * (hi.x - lo.x)) * (2 + side * (hi.y - lo.y)));
                     if (budget <= 64000000)
                         rasterizeUvTriangle(x, y, z, side, side, [&](int col, int row, float, float, float) {
                             auto& n = hits[row * side + col];
                             if (!n)
                                 ++covered;
                             else if (n == 1)
                                 ++overlaps;
                             if (n < 2) ++n;
                         });
                 }
                 out.set("thin_triangles", thin);
                 out.set("quality_below", slender);
                 if (m.hasUvs()) {
                     out.set("uv_ratio_above", stretch);
                     out.set("uv_stretched", stretched);
                     out.set("uv_collapsed_or_zero_area", collapsed);
                     out.set("uv_negative_orientation", negative);
                     out.set("outside_tile", outside);
                     if (budget <= 64000000) {
                         out.set("sample_side", side);
                         out.set("covered_pixels", covered);
                         out.set("overlap_pixels", overlaps);
                     } else
                         out.set("coverage_skipped", "Raster budget exceeded");
                 }
                 return {true, out.dump()};
             }});
    reg.add({"blockout",
             "Block out a form in one call: a Forge Sphere armature (root, limbs, head...) skinned into a sculptable "
             "Part. Each sphere is \"x,y,z,radius,parent\" (parent = the index of an earlier sphere in this list; the "
             "first sphere is the root, its parent is ignored), separated by '|'. Y is up, the model faces +Z, "
             "units are scene units (a new sphere has radius 1). Each step is its own undo step.",
             {{"spheres", T::String, "\"x,y,z,r,parent | ...\", e.g. \"0,0,0,0.6,-1 | 0,0.9,0.1,0.4,0 | 0,1.5,0.2,0.3,1\".", true},
              {"symmetry", T::String, "Mirror the limbs across these planes, e.g. \"x\" (default none).", false},
              {"name", T::String, "Part name (default \"Blockout\").", false},
              {"make_mesh", T::Bool, "Skin it into a sculptable Part (default true).", false},
              {"resolution", T::Number, "Skin cells across the longest side (16-1024, default 160).", false}},
             [registry](Document& doc, const Args& a) -> CommandResult {
                 struct S { glm::vec3 c; double r; int parent; };
                 std::vector<S> spheres;
                 std::stringstream in(argString(a, "spheres"));
                 std::string item;
                 while (std::getline(in, item, '|')) {
                     if (item.find_first_not_of(" \t") == std::string::npos) continue;
                     S s{};
                     float r = 0.0f;
                     int parent = -1;
                     const int got = std::sscanf(item.c_str(), " %f , %f , %f , %f , %d", &s.c.x, &s.c.y, &s.c.z, &r, &parent);
                     if (got < 4 || !(r > 0.0f) || !std::isfinite(r))
                         return {false, "sphere " + std::to_string(spheres.size()) + ": expected \"x,y,z,radius,parent\" with radius > 0"};
                     s.r = r;
                     s.parent = spheres.empty() ? -1 : parent;
                     if (!spheres.empty() && (parent < 0 || parent >= int(spheres.size())))
                         return {false, "sphere " + std::to_string(spheres.size()) + ": parent must be an earlier sphere (0 to " +
                                            std::to_string(spheres.size() - 1) + ")"};
                     spheres.push_back(s);
                     if (spheres.size() > 256) return {false, "at most 256 spheres"};
                 }
                 if (spheres.empty()) return {false, "give at least one sphere"};

                 auto run = [&](const std::string& name, const Args& args) { return registry->execute(doc, name, args); };
                 CommandResult r = run("forgesphere_new", {{"name", argString(a, "name", "Blockout")}, {"radius", spheres[0].r}});
                 if (!r.ok) return r;
                 r = run("forgesphere_set", {{"index", 0.0}, {"position", vecText(spheres[0].c)}});
                 if (!r.ok) return r;
                 // forgesphere_add reports the new index; with symmetry the mirror copies take indices too.
                 std::vector<int> index{0};
                 const std::string symmetry = argString(a, "symmetry");
                 for (size_t i = 1; i < spheres.size(); ++i) {
                     const size_t before = doc.mesh.forgespheres.size();
                     Args add{{"parent", double(index[size_t(spheres[i].parent)])},
                              {"position", vecText(spheres[i].c)},
                              {"radius", spheres[i].r}};
                     if (!symmetry.empty()) add["symmetry"] = symmetry;
                     r = run("forgesphere_add", add);
                     if (!r.ok) return {false, "sphere " + std::to_string(i) + ": " + r.message};
                     index.push_back(int(before));
                 }
                 std::string out = "Blocked out " + std::to_string(doc.mesh.forgespheres.size()) + " spheres";
                 if (argBool(a, "make_mesh", true)) {
                     r = run("forgesphere_make_mesh", {{"resolution", argNumber(a, "resolution", 160)}});
                     if (!r.ok) return r;
                     out += "; " + r.message;
                 }
                 return {true, out};
             }});

    reg.add({"measure",
             "Measure proportions: a Part's size (width, height, depth), centre and its share of the whole scene; "
             "with compare=, the two Parts' size ratios and the offset between their centres; with from= and to=, "
             "the distance between two points.",
             {{"part", T::String, "Part name or index (default: the active Part).", false},
              {"compare", T::String, "Another Part to compare it with.", false},
              {"from", T::String, "A point \"x,y,z\" (with to=: their distance).", false},
              {"to", T::String, "A point \"x,y,z\".", false}},
             [](Document& doc, const Args& a) -> CommandResult {
                 if (a.contains("from") || a.contains("to")) {
                     glm::vec3 p, q;
                     if (!parseVec(argString(a, "from"), p) || !parseVec(argString(a, "to"), q))
                         return {false, "from and to must both be \"x,y,z\""};
                     return {true, "Distance " + num(glm::length(q - p)) + " (delta " + vecText(q - p) + ")"};
                 }
                 const int i = partArg(doc, argString(a, "part"));
                 if (i < 0) return {false, "No Part \"" + argString(a, "part") + "\" (see scene_overview)"};
                 const AABB b = doc.partMesh(i).bounds();
                 if (!b.valid()) return {false, doc.parts[size_t(i)].name + " is empty"};
                 const glm::vec3 size = b.max - b.min;
                 std::string out = doc.parts[size_t(i)].name + ": " + partLine(doc, i);
                 const float longest = std::max({size.x, size.y, size.z, 1e-9f});
                 out += "; proportions w:h:d = " + num(size.x / longest) + ":" + num(size.y / longest) + ":" + num(size.z / longest);
                 const AABB scene = doc.visibleBounds();
                 if (scene.valid() && scene.max.y > scene.min.y)
                     out += "; " + num(100.0 * size.y / (scene.max.y - scene.min.y)) + "% of the scene's height";
                 if (a.contains("compare")) {
                     const int j = partArg(doc, argString(a, "compare"));
                     if (j < 0) return {false, "No Part \"" + argString(a, "compare") + "\" (see scene_overview)"};
                     const AABB c = doc.partMesh(j).bounds();
                     if (!c.valid()) return {false, doc.parts[size_t(j)].name + " is empty"};
                     const glm::vec3 other = c.max - c.min;
                     auto ratio = [](float x, float y) { return y > 1e-9f ? num(x / y) : std::string("-"); };
                     out += "\n" + doc.parts[size_t(j)].name + ": " + partLine(doc, j) + "\nratio " +
                            doc.parts[size_t(i)].name + "/" + doc.parts[size_t(j)].name + ": width " + ratio(size.x, other.x) +
                            ", height " + ratio(size.y, other.y) + ", depth " + ratio(size.z, other.z) +
                            "; centre offset " + vecText((c.max + c.min) * 0.5f - (b.max + b.min) * 0.5f);
                 }
                 return {true, out};
             }});

    reg.add({"sculpt_context",
             "Compact scene JSON. IDs survive reordering within this document. Refresh after open/new. Use part_select with part_id, not a stale list index.",
             {{"offset", ParamSpec::Type::Number, "First Part (zero based), 32 per page.", false}},
             [](Document& doc, const Args& args) -> CommandResult {
                 const double start = argNumber(args, "offset", 0);
                 if (!(start >= 0 && start <= doc.partCount()) || std::floor(start) != start)
                     return {false, "Invalid offset"};
                 Json result = Json::object(), parts = Json::array(), refs = Json::array();
                 result.set("active_id", double(doc.activePartInfo().id));
                 result.set("active_name", doc.activePartInfo().name);
                 result.set("undo_steps", double(doc.undo.undoCount()));
                 result.set("dirty", doc.dirty());
                 result.set("plan",doc.projectSettings["sculptPlan"]);
                 result.set("brief", doc.projectSettings["sculptBrief"]);
                 result.set("last_review", doc.projectSettings["lastVisualReview"]);
                 result.set("pins", workspace::pins(doc));
                 result.set("active_bytes", double(doc.mesh.memoryBytes()));
                 result.set("available_mb", double(availableMemoryBytesCached() >> 20));
                 result.set("part_count", doc.partCount());
                 const int end = std::min(doc.partCount(), int(start) + 32);
                 for (int i = int(start); i < end; ++i) {
                     const Part& p = doc.parts[size_t(i)];
                     Json item = Json::object();
                     item.set("id", double(p.id));
                     item.set("name", p.name);
                     item.set("visible", p.visible);
                     auto b = doc.partMesh(i).bounds();
                     if (b.valid()) {
                         item.set("center", forms::vectorJson(b.center()));
                         item.set("size", forms::vectorJson(b.extent()));
                     }
                     Json axes = Json::array();
                     for (int k = 0; k < 4; ++k)
                         axes.push(forms::vectorJson(glm::vec3(p.transform[k])));
                     item.set("local_to_world", axes);
                     const auto& mesh = doc.partMesh(i);
                     item.set("layers", int(mesh.layers.size()));
                     Json risks = Json::array();
                     if (mesh.hasUvs()) risks.push("UV");
                     if (mesh.texture) risks.push("texture");
                     if (!mesh.mask.empty()) risks.push("mask");
                     if (mesh.multires) risks.push("levels");
                     if (!mesh.layers.empty()) risks.push("layers");
                     if (!mesh.tube.points.empty()) risks.push("guide");
                     if (doc.projectSettings["surfacePins"][std::to_string(p.id)].size()) risks.push("pins");
                     if (risks.size()) item.set("topology_risks", risks);
                     auto c = doc.projectSettings["sculptCards"][std::to_string(p.id)];
                     if (c["name"].asString() == p.name) {
                         if (c.has("source_id")) {
                             auto id = c["source_id"].asNumber();
                             item.set("source_id", id);
                             item.set("source_present", std::any_of(doc.parts.begin(), doc.parts.end(),
                                                                    [&](auto& part) { return part.id == id; }));
                         }
                         item.set("role", c["role"]);
                         if (c["protect"].asBool()) item.set("protected", true);
                         item.set("parent_id", c["parent_id"]);
                     }
                     item.set("triangles", double(doc.partMesh(i).triangleCount()));
                     item.set("undo_revision", std::to_string(doc.partUndo(i).revision()));
                     parts.push(std::move(item));
                 }
                 if (end < doc.partCount()) result.set("next_offset", end);
                 result.set("parts", std::move(parts));
                 for (const auto& r : doc.references) {
                     Json ref = Json::object();
                     ref.set("name", r.name);
                     ref.set("loaded", bool(r.image));
                     ref.set("embed", r.embed);
                     if (r.mode == ReferenceMode::Scene) {
                         ref.set("plane", r.plane == ReferencePlane::Front ? "front" : r.plane == ReferencePlane::Side ? "side" : "top");
                         ref.set("height", double(r.sceneHeight));
                         if (r.yaw || r.pitch || r.cameraDistance) {
                             ref.set("yaw", r.yaw);
                             ref.set("pitch", r.pitch);
                             ref.set("camera_distance", r.cameraDistance);
                         }
                         ref.set("origin", vecText(r.origin));
                     }
                     refs.push(std::move(ref));
                 }
                 result.set("references", std::move(refs));
                 return {true, result.dump()};
             }});

    reg.add({"scene_overview",
             "What's in the scene: every Part (index, name, triangles, subdivision levels, size, centre, active / "
             "hidden, AI provenance: model, host, date and pass for Parts Generate 3D made), the active brush and the size of the whole scene. Use it before and after big steps.",
             {},
             [](Document& doc, const Args&) -> CommandResult {
                 std::string out = std::to_string(doc.partCount()) + " Part" + (doc.partCount() == 1 ? "" : "s") + ":";
                 for (int i = 0; i < doc.partCount(); ++i) {
                     const Part& p = doc.parts[size_t(i)];
                     const Mesh& m = doc.partMesh(i);
                     out += "\n" + std::to_string(i) + ". " + p.name + ": " + std::to_string(m.triangleCount()) + " triangles";
                     if (subdivLevelCount(m)) out += ", " + subdivLevelText(m);
                     if (!m.forgespheres.empty()) out += ", Forge Spheres (" + std::to_string(m.forgespheres.size()) + ")";
                     if (!m.tube.empty()) out += ", Tube (" + std::to_string(m.tube.points.size()) + " points, editable until tube_bake)";
                     if (m.triangleCount()) out += ", " + partLine(doc, i);
                     if (i == doc.activePart) out += ", active";
                     if (!p.visible) out += ", hidden";
                     if (!p.ai.empty()) out += ", AI: " + p.ai.line();
                 }
                 const AABB scene = doc.visibleBounds();
                 if (scene.valid()) out += "\nScene (visible): size " + vecText(scene.max - scene.min) + ", centre " +
                                           vecText((scene.max + scene.min) * 0.5f);
                 out += "\nActive brush: " + (doc.activeBrush >= 0 && doc.activeBrush < int(doc.brushes.size())
                                                  ? doc.brushes[size_t(doc.activeBrush)].name
                                                  : std::string("built-in"));
                 out += "\nUndo steps on the active Part: " + std::to_string(doc.undo.undoCount());
                 return {true, out};
             }});
}

} // namespace sf
