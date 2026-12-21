// SculptForge - open source digital sculpting
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Commands for texture painting (core/Texture.h) and automatic UVs (core/AutoUv.h), plus the texture side
// of the paint_layer_* commands.
#include "core/AutoUv.h"
#include "core/Reference.h"
#include "core/SculptWorkspace.h"
#include "core/Texture.h"
#include "core/TextureProjection.h"
#include "core/TextureTransfer.h"
#include "core/SurfaceQuery.h"
#include "core/Skeleton.h"
#include "core/Undo.h"
#include "core/VertexPaint.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <stdexcept>

namespace sf {

namespace {

using T = ParamSpec::Type;

// "2048", "2k", "4K" -> texels; 0 when not one of the offered sizes.
int parseTextureSize(const std::string& text) {
    std::string s;
    for (char c : text)
        if (!std::isspace(static_cast<unsigned char>(c))) s += char(std::tolower(static_cast<unsigned char>(c)));
    if (s.empty()) return 0;
    int n = 0;
    try {
        n = s.back() == 'k' ? std::stoi(s.substr(0, s.size() - 1)) * 1024 : std::stoi(s);
    } catch (...) {
        return 0;
    }
    return validTextureSize(n) ? n : 0;
}

std::string sizeLabel(const PaintTexture& t) {
    if (t.width == t.height && t.width % 1024 == 0) return std::to_string(t.width / 1024) + "K";
    return std::to_string(t.width) + "x" + std::to_string(t.height);
}

std::string percent(float x) { return std::to_string(int(std::lround(x * 100.0f))) + "%"; }

std::string blendList() {
    std::string s;
    for (int i = 0; i < kBlendModeCount; ++i) s += std::string(i ? ", " : "") + blendModeId(BlendMode(i));
    return s;
}

std::string layerName(const PaintTexture& t, int i) { return i < 0 ? std::string("Base") : t.layers[size_t(i)].name; }

// The layer named by "layer" or "index" (as the vertex paint commands), the active one by default; -2 + error if none.
int layerArg(const PaintTexture& t, const Args& a, std::string& error) {
    if (a.contains("layer")) {
        const std::string name = argString(a, "layer");
        const int i = findTextureLayer(t, name);
        if (i == -2) error = "No texture layer called '" + name + "'";
        return i;
    }
    if (a.contains("index")) {
        const int i = int(argNumber(a, "index", -1));
        if (i < -1 || i >= int(t.layers.size())) {
            error = "No texture layer " + std::to_string(i) + " (-1 = Base, 0-" + std::to_string(int(t.layers.size()) - 1) +
                    " above it)";
            return -2;
        }
        return i;
    }
    return t.activeLayer >= -1 && t.activeLayer < int(t.layers.size()) ? t.activeLayer : -1;
}

const char* kNoUvs = "The Part has no UVs: run Auto UV first (Tool > Texture Image > Auto UV, or uv_auto)";
const char* kNoTexture = "The Part has no texture: create one first (Tool > Texture Image > New, or texture_create)";

// Project a flat reference onto the visible surface, then bake its colour and
// coverage into a new UV layer. Unlike image_project this changes no geometry.
// Source coordinates are top-down; UV texture rows are bottom-up.
glm::vec4 projectionSample(const Image& image, float u, float v) {
    const float fx = u * float(image.width - 1), fy = v * float(image.height - 1);
    const int x0 = int(fx), y0 = int(fy);
    const int x1 = std::min(x0 + 1, image.width - 1), y1 = std::min(y0 + 1, image.height - 1);
    auto at = [&](int x, int y) {
        const uint8_t* p = &image.rgba[(size_t(y) * size_t(image.width) + size_t(x)) * 4];
        const float alpha = float(p[3]) / 255.0f;
        return glm::vec4(float(p[0]) * alpha, float(p[1]) * alpha, float(p[2]) * alpha, float(p[3]));
    };
    glm::vec4 c = glm::mix(glm::mix(at(x0, y0), at(x1, y0), fx - float(x0)),
                           glm::mix(at(x0, y1), at(x1, y1), fx - float(x0)), fy - float(y0));
    if (c.w > 0.0f) { c.x *= 255.0f / c.w; c.y *= 255.0f / c.w; c.z *= 255.0f / c.w; }
    return c;
}

// Propagate each UV island's boundary into empty texels, including unpainted borders.
// Never change covered texels. The larger guard band prevents white mip levels on 4K maps.
void extendProjection(const PaintTexture& map, std::vector<uint8_t>& pixels) {
    const int w = map.width, h = map.height;
    if (map.coverage.size() < (size_t(w) * h + 7) / 8) return;
    auto seen = map.coverage;
    std::vector<uint32_t> edge, next;
    auto spread = [&](uint32_t from, uint32_t to) {
        uint8_t bit = 1u << (to & 7);
        if (seen[to >> 3] & bit) return;
        seen[to >> 3] |= bit;
        std::copy_n(pixels.data() + 4 * from, 4, pixels.data() + 4 * to);
        next.push_back(to);
    };
    auto expand = [&](uint32_t pos) {
        int x = pos % w;
        if (x) spread(pos, pos - 1);
        if (x + 1 < w) spread(pos, pos + 1);
        if (pos >= uint32_t(w)) spread(pos, pos - w);
        if (pos + uint32_t(w) < uint32_t(w * h)) spread(pos, pos + w);
    };
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++)
            if (map.covered(x, y)) expand(y * w + x);
    for (int r = 1; r < std::clamp(std::max(w, h) / 64, 8, 64) && !next.empty(); r++) {
        edge.swap(next);
        next.clear();
        for (auto pos : edge)
            expand(pos);
    }
}

void projectionTiles(const Mesh& mesh, PaintTexture& map, const BakeFn& visit) {
    if (std::max(map.width, map.height) < 2048) {
        bakeTexels(mesh, map, visit);
        return;
    }
    ensureCoverage(mesh, map);
    const int columns = (map.width + kTextureTile - 1) / kTextureTile;
    TexelTile tile;
    for (int y = 0; y < map.height; y += kTextureTile)
        for (int x = 0; x < map.width; x += kTextureTile) {
            if (!texelTile(mesh, map.width, map.height, (y / kTextureTile) * columns + x / kTextureTile, tile))
                throw std::runtime_error("Cannot map projection tile");
            for (int j = 0; j < kTextureTile && y + j < map.height; ++j)
                for (int i = 0; i < kTextureTile && x + i < map.width; ++i) {
                    auto k = j * kTextureTile + i;
                    auto tri = tile.tri[k];
                    if (tri == kNoTexelTriangle || mesh.triangleHidden(tri) || !map.covered(x + i, y + j)) continue;
                    auto b = tile.bary[k];
                    float inv = 1 / std::max(1.f, b.x + b.y);
                    visit(tri, std::max(0.f, 1.f - b.x - b.y), b.x * inv, b.y * inv, x + i, y + j);
                }
        }
}

float exposure(const Image& image) {
    double sum = 0, weight = 0;
    for (int y = 0; y < image.height; y += std::max(1, image.height / 96))
        for (int x = 0; x < image.width; x += std::max(1, image.width / 96)) {
            auto p = image.rgba.data() + 4 * (y * image.width + x);
            float luma = .2126f * p[0] + .7152f * p[1] + .0722f * p[2];
            if (luma < 8 || luma > 246) continue;
            sum += p[3] * std::log(luma);
            weight += p[3];
        }
    return weight ? float(std::exp(sum / weight)) : 0;
}

// Estimate a smooth achromatic lighting field in log space. Keep detail and
// hue, ignore clipped pixels, alpha-weight support, and bound shadow lift.
struct LightField {
    static constexpr int N = 24;
    float grid[N][N]{};
    void estimate(const Image& image, float amount) {
        double sums[N][N]{}, weights[N][N]{}, all = 0, count = 0;
        for (int y = 0; y < image.height; y += std::max(1, image.height / 512))
            for (int x = 0; x < image.width; x += std::max(1, image.width / 512)) {
                const auto* p = image.rgba.data() + 4 * (size_t(y) * image.width + x);
                float l = .2126f * p[0] + .7152f * p[1] + .0722f * p[2];
                if (!p[3] || l < 8 || l > 246) continue;
                int i = y * N / image.height, j = x * N / image.width;
                double v = p[3] * std::log(l);
                all += v;
                count += p[3];
                sums[i][j] += v;
                weights[i][j] += p[3];
            }
        if (!count) return;
        for (int y = 0; y < N; ++y)
            for (int x = 0; x < N; ++x) {
                double sum = 0, w = 0;
                for (int i = 0; i < N; ++i)
                    for (int j = 0; j < N; ++j) {
                        double k = std::exp(-((x - j) * (x - j) + (y - i) * (y - i)) / 18.);
                        sum += k * sums[i][j];
                        w += k * weights[i][j];
                    }
                if (w > 1) grid[y][x] = std::clamp(std::exp(amount * (all / count - sum / w)), .55, 1.8) - 1;
            }
    }
    float at(glm::vec2 uv) const {
        auto p = glm::clamp(uv * float(N) - .5f, 0.f, float(N - 1));
        int x = std::min(N - 2, int(p.x)), y = std::min(N - 2, int(p.y));
        return 1 + glm::mix(glm::mix(grid[y][x], grid[y][x + 1], p.x - x),
                            glm::mix(grid[y + 1][x], grid[y + 1][x + 1], p.x - x), p.y - y);
    }
};

CommandResult projectTexture(Document& doc, const Args& a) {
    Mesh& m = doc.mesh;
    if (!m.hasUvs() || !m.triangleCount()) return {false, kNoUvs};
    const bool existing = hasTexture(m);
    const int size = parseTextureSize(argString(a, "size", "1024"));
    if (!existing && (!size || size > 4096)) return {false, "Projection size must be 1k, 2k or 4k"};
    const int w = existing ? m.texture->width : size, h = existing ? m.texture->height : size;
    constexpr int maxSide = 4096;
    if (w > 2048 || h > 2048) {
        const size_t needed =
            textureColourBytes(4096, 8 + (existing ? int(m.texture->layers.size()) : 0)) + (256u << 20);
        if (!availableMemoryBytes() || !checkMemory(needed).enough)
            return {false, "4K projection needs more free memory. Use 2K or release unused textures."};
    }
    doc.syncBvh();
    if (w > maxSide || h > maxSide)
        return {false, "Texture is too large for this projection; use a smaller texture"};
    if (const std::string why = textureSizeProblem(std::max(w, h), existing ? int(m.texture->layers.size()) + 1 : 1);
        !why.empty()) return {false, why};

    const std::string view = argString(a, "view", "front");
    const double margin = argNumber(a, "margin", 0.0), opacity = argNumber(a, "opacity", 1.0);
    const double feather = argNumber(a, "feather", 0.2);
    if (!std::isfinite(margin) || margin < 0.0 || margin > 0.5 ||
        !std::isfinite(opacity) || opacity <= 0.0 || opacity > 1.0 ||
        !std::isfinite(feather) || feather < 0.0 || feather > 1.0)
        return {false, "margin 0..0.5, opacity >0..1, feather 0..1 required"};

    auto commit = [&](std::vector<uint8_t>&& pixels, size_t painted, const std::string& source) -> CommandResult {
        if (!painted) return {false, "No visible unmasked texels received colour; check view, UVs and image alpha"};

        const auto originalTexture = m.texture;
        const bool originalTarget = m.paintToTexture;
        const bool originalDirty = m.facesDirty;
        try {
            UndoRecord undo = captureTexture(m, "Project Reference Texture");
            if (!existing) m.texture = makeTexture(w, h);
            PaintTexture& tex = *m.texture;
            if (!existing && a.contains("source_id") && m.hasColors()) {
                vertexpaintToTexture(m);
                tex.ignoreVertexColor = true;
            }
            const int layer = addTextureLayer(tex, argString(a, "layer", "Projection " + source));
            tex.layers[size_t(layer)].rgba = std::move(pixels);
            compositeTextureAll(tex);
            m.paintToTexture = true;
            m.facesDirty = true;
            finishTextureUndo(undo, m);
            doc.undo.push(std::move(undo));
        } catch (...) {
            // CommandRegistry catches allocation/IO failures. Keep the pre-edit
            // texture if the commit was not finished.
            m.texture = originalTexture;
            m.paintToTexture = originalTarget;
            m.facesDirty = originalDirty;
            throw;
        }
        return {true, "Projected " + std::to_string(painted) + " UV texels from " + source + " into a new layer"};
    };
    if (a.contains("source_id")) {
        double id = argNumber(a, "source_id", 0), g = argNumber(a, "group", -1);
        float limit = float(argNumber(a, "distance", 0));
        if (!(id >= 1 && id <= UINT32_MAX && std::floor(id) == id && limit > 0 && std::isfinite(limit)
              && g >= -1 && g <= UINT32_MAX && std::floor(g) == g)) return {false, "Invalid source, distance or group"};
        int idx = doc.partIndex(uint32_t(id));
        if (idx < 0 || idx == doc.activePart || doc.parts[idx].moved() || doc.activePartInfo().moved())
            return {false, "Use distinct Parts with baked placement"};
        const Mesh& src = doc.partMesh(idx);
        if (!hasTexture(src) || !src.hasUvs() || !src.triangleCount()) return {false, "Source needs a UV texture"};
        if ((src.skin && !src.skin->atBind()) || (m.skin && !m.skin->atBind()))
            return {false, "Return both Parts to bind pose"};
        if (existing && m.hasColors() && !m.texture->ignoreVertexColor)
            return {false, "Check vertex tint first. Use texture_ignore_vertex_color to avoid double tint"};
        TriangleBVH tree;
        tree.build(src);
        PaintTexture coverage;
        coverage.width = w;
        coverage.height = h;
        std::vector<uint8_t> pixels(size_t(w)*h*4);
        size_t painted = 0;
        projectionTiles(m, coverage, [&](uint32_t tri, float a0, float a1, float a2, int x, int y) {
            if (m.triangleHidden(tri) || (g >= 0 && m.facegroupAt(tri) != uint32_t(g))) return;
            auto t = m.triangles[tri];
            float alpha = std::clamp(1.f-a0*m.maskAt(t.x)-a1*m.maskAt(t.y)-a2*m.maskAt(t.z),0.f,1.f);
            if (alpha <= 0) return;
            auto p = m.positions[t.x], q = m.positions[t.y], r = m.positions[t.z];
            auto n = glm::cross(q-p, r-p);
            if (!(glm::length(n)>0)) return;
            FacingFilter face{glm::normalize(n), .35f};
            SurfaceHit hit;
            if (!tree.closestPoint(a0*p+a1*q+a2*r,limit,hit,&face)) return;
            auto base = size_t(hit.prim)*3;
            auto b = hit.bary;
            auto uv = src.uvs[base]*b.x + src.uvs[base+1]*b.y + src.uvs[base+2]*b.z;
            if (!std::isfinite(uv.x) || !std::isfinite(uv.y)) return;
            auto color = linearToSrgb(sampleTexture(*src.texture,uv));
            auto out = pixels.data() + 4*(size_t(y)*w+x);
            for (int k = 0; k < 3; ++k) out[k] = uint8_t(std::lround(255*std::clamp(color[k],0.f,1.f)));
            float falloff = 1.f-glm::smoothstep(.7f*limit,limit,hit.distance);
            out[3] = uint8_t(std::lround(255.f*alpha*falloff*opacity));
            if (out[3]) ++painted;
        });
        if (painted) extendProjection(coverage,pixels);
        return commit(std::move(pixels),painted,doc.parts[idx].name);
    }
    if (a.contains("indices")) {
        std::vector<workspace::Plane> refs;
        if (!workspace::planes(doc, a, refs, false) || refs.size() > 3 || !doc.activePartInfo().visible)
            return {false, "Select a visible Part and 1..3 calibrated scene images"};
        if (argBool(a, "mirror_side", false)) {
            // Orthographic side UVs depend only on Y,Z. Keep them and reverse the visibility ray.
            auto it = std::find_if(refs.begin(), refs.end(), [](const auto& ref) {
                return ref.r->plane == ReferencePlane::Side;
            });
            if (it == refs.end() || it->r->cameraDistance || it->r->yaw || it->r->pitch ||
                std::any_of(it + 1, refs.end(), [](const auto& ref) { return ref.r->plane == ReferencePlane::Side; }))
                return {false, "mirror_side requires exactly one orthographic, unrotated side reference"};
            auto opposite = *it;
            opposite.n = -opposite.n;
            refs.push_back(opposite);
        }
        const glm::mat4 world = doc.activePartInfo().transform;
        const glm::mat3 inv = glm::inverse(glm::mat3(world));
        const float distance = 2 * glm::length(m.bounds().extent());
        if (!(distance > 0 && std::isfinite(distance) && std::isfinite(glm::determinant(inv))))
            return {false, "Invalid Part transform or extent"};
        float amount = argNumber(a, "delight", 0);
        if (!(amount >= 0 && amount <= 1)) return {false, "delight must be in 0..1"};
        std::vector<LightField> fields(refs.size());
        if (amount > 0)
            for (size_t i=0; i<refs.size(); ++i) fields[i].estimate(*refs[i].r->image, amount);
        std::vector<float> gain(refs.size(), 1);
        if (argBool(a, "balance", false)) {
            float target = exposure(*refs.front().r->image);
            for (size_t i = 1; i < refs.size(); i++) {
                float l = exposure(*refs[i].r->image);
                if (target > 0 && l > 0) gain[i] = std::clamp(target / l, .6f, 1.65f);
            }
        }
        std::vector<glm::vec3> eyes;
        for (auto& ref : refs)
            eyes.push_back(glm::normalize(inv * ref.n));
        doc.syncBvh();
        PaintTexture coverage;
        coverage.width = w;
        coverage.height = h;
        std::vector<uint8_t> pixels(size_t(w) * h * 4);
        size_t painted = 0;
        projectionTiles(m, coverage, [&](uint32_t tri, float a0, float a1, float a2, int x, int y) {
            if (m.triangleHidden(tri)) return;
            auto t = m.triangles[tri];
            float strength =
                float(opacity) * std::clamp(1 - a0 * m.maskAt(t.x) - a1 * m.maskAt(t.y) - a2 * m.maskAt(t.z), 0.f, 1.f);
            if (strength <= 0) return;
            auto p0 = m.positions[t.x], p1 = m.positions[t.y], p2 = m.positions[t.z];
            auto local = a0 * p0 + a1 * p1 + a2 * p2;
            auto p = glm::vec3(world * glm::vec4(local, 1));
            auto normal = glm::normalize(glm::transpose(inv) * glm::cross(p1 - p0, p2 - p0));
            glm::vec3 rgb(0);
            float total = 0, alpha = 0;
            for (size_t i = 0; i < refs.size(); ++i) {
                auto& ref = refs[i];
                auto toward = ref.n;
                float ray = distance;
                auto eye = eyes[i];
                if (ref.r->cameraDistance > 0) {
                    toward = ref.r->origin + ref.n * ref.r->cameraDistance - p;
                    eye = inv * toward;
                    ray = glm::length(eye);
                    if (!(ray > 1e-6f)) continue;
                    eye /= ray;
                    toward = glm::normalize(toward);
                }
                float facing = glm::dot(normal, toward);
                if (!(facing > .001f)) continue;
                auto uv = ref.uv(p);
                if (!(uv.x >= 0 && uv.x <= 1 && uv.y >= 0 && uv.y <= 1)) continue;
                auto color = projectionSample(*ref.r->image, uv.x, uv.y);
                if (!color.w) continue;
                RayHit hit;
                if (!doc.bvh.raycast(m, local + eye * ray, -eye, hit) ||
                    std::abs(hit.t - ray) > std::max(ray, distance) * 1e-5f)
                    continue;
                float weight = facing * facing * color.w;
                rgb += (amount > 0 ? fields[i].at(uv) : 1.f) * gain[i] * weight * glm::vec3(color);
                total += weight;
                alpha = std::max(alpha, color.w * std::min(1.f, facing * 5));
            }
            if (total <= 0 || alpha * strength < .5f) return;
            auto dst = pixels.data() + 4 * (size_t(y) * w + x);
            for (int k = 0; k < 3; k++)
                dst[k] = uint8_t(std::lround(std::clamp(rgb[k] / total, 0.f, 255.f)));
            dst[3] = uint8_t(std::lround(alpha * strength));
            ++painted;
        });
        if (painted) extendProjection(coverage, pixels);
        return commit(std::move(pixels), painted, "Scene views");
    }
    // Bound both the compressed input and the decoded pixels before allocating.
    const std::string filename = argString(a, "path");
    if (!isLocalReferencePath(filename)) return {false, "Projection image must be a local file"};
    std::ifstream file(std::filesystem::path(std::u8string(filename.begin(), filename.end())), std::ios::binary | std::ios::ate);
    if (!file) return {false, "Cannot open projection image"};
    const auto end = file.tellg();
    if (end <= 0 || end > std::streamoff(64 * 1024 * 1024)) return {false, "Projection image exceeds 64 MiB"};
    std::vector<unsigned char> bytes(static_cast<size_t>(end));
    file.seekg(0);
    if (!file.read(reinterpret_cast<char*>(bytes.data()), std::streamsize(bytes.size())))
        return {false, "Cannot read projection image"};
    int iw = 0, ih = 0;
    if (!Image::dimensions(bytes.data(), bytes.size(), iw, ih) || iw <= 0 || ih <= 0 || iw > 4096 || ih > 4096)
        return {false, "Use an image up to 4096 x 4096 pixels"};
    Image image;
    std::string err;
    if (!Image::decode(bytes.data(), bytes.size(), image, err)) return {false, err};
    std::vector<unsigned char>().swap(bytes);

    TextureProjectionFrame frame;

    // Reuse an orthographic review frame, including its crop and the active Part's placement.
    // A screen tile has origin at the top left. The clip matrix uses positive Y up.
    const bool calibrated = a.contains("view_proj");
    const float edge = float(argNumber(a, "edge_fade", 0));
    if (!(edge >= 0 && edge <= .5f)) return {false, "Edge fade must be 0..0.5"};
    glm::mat4 clip(1);
    if (calibrated) {
        if (margin != 0 || a.contains("view")) return {false, "Use the review matrix alone without view or margin"};
        std::istringstream input(argString(a,"view_proj"));
        for (int col=0;col<4;col++) for (int row=0;row<4;row++)
            if (!(input >> clip[col][row]) || !std::isfinite(clip[col][row]))
                return {false, "Expected 16 finite column-major numbers"};
        std::string extra;
        if (input >> extra || clip[0][3] || clip[1][3] || clip[2][3] || clip[3][3]!=1)
            return {false, "Expected an orthographic review matrix"};
        frame.rayDistance = glm::length(m.bounds().extent()) * 1.5f;
        if (!(frame.rayDistance > 0 && std::isfinite(frame.rayDistance))) return {false, "Invalid projection bounds"};
        frame.epsilon = std::max(frame.rayDistance / 1.5f * 1e-5f, 1e-8f);
        clip *= doc.activePartInfo().transform;
        const auto rows = glm::transpose(clip);
        auto axis = glm::cross(glm::vec3(rows[0]),glm::vec3(rows[1]));
        float length = glm::length(axis);
        if (!(length > 1e-12f && std::isfinite(length) && glm::dot(axis,glm::vec3(rows[2])) < 0))
            return {false, "Invalid review or reflected Part placement"};
        frame.eye = axis / length;
    } else if (!textureProjectionFrame(m, view, image.aspect(), margin, frame, err)) return {false, err};

    // Use a temporary UV coverage map and layer. The document is unchanged if
    // no texels are visible, the image is transparent or validation fails.
    PaintTexture coverage;
    coverage.width = w;
    coverage.height = h;
    std::vector<uint8_t> pixels(size_t(w) * size_t(h) * 4, 0);
    size_t painted = 0;
    uint32_t previous = UINT32_MAX;
    glm::vec3 p0(0), p1(0), p2(0), masks(0);
    float faceWeight = 0.0f;
    projectionTiles(m, coverage, [&](uint32_t tri, float b0, float b1, float b2, int x, int y) {
        if (previous != tri) {
            previous = tri;
            const glm::uvec3& t = m.triangles[tri];
            p0 = m.positions[t.x];
            p1 = m.positions[t.y];
            p2 = m.positions[t.z];
            masks = glm::vec3(m.maskAt(t.x), m.maskAt(t.y), m.maskAt(t.z));
            const glm::vec3 n = glm::cross(p1 - p0, p2 - p0);
            const float length = glm::length(n);
            const float facing = length > 0.0f ? glm::dot(n, frame.eye) / length : 0.0f;
            faceWeight = facing <= 0.001f ? 0.0f : feather > 0.0
                ? std::clamp(facing / float(feather), 0.0f, 1.0f) : 1.0f;
        }
        const float weight = faceWeight * float(opacity) *
            std::clamp(1.0f - glm::dot(masks, glm::vec3(b0, b1, b2)), 0.0f, 1.0f);
        if (weight <= 0.0f) return;
        const glm::vec3 p = p0 * b0 + p1 * b1 + p2 * b2;
        const glm::vec2 uv = calibrated
            ? glm::vec2(.5f) + glm::vec2(.5f,-.5f)*glm::vec2(clip*glm::vec4(p,1.f)) : frame.uv(p);
        const float u = uv.x, v = uv.y;
        if (!(u >= 0.0f && u <= 1.0f && v >= 0.0f && v <= 1.0f)) return;
        const glm::vec4 c = projectionSample(image, u, v);
        const float blend = edge > 0 ? glm::smoothstep(0.f,edge,std::min({u,v,1.f-u,1.f-v})) : 1.f;
        const int alpha = int(std::lround(std::clamp(c.w * weight * blend, 0.0f, 255.0f)));
        if (!alpha) return;
        // A forward-facing triangle may still be behind another one. Compare
        // the first orthographic BVH hit to the texel's actual surface point.
        RayHit hit;
        if (!doc.bvh.raycast(m, p + frame.eye * frame.rayDistance, -frame.eye, hit) ||
            std::abs(hit.t - frame.rayDistance) > frame.epsilon)
            return;
        uint8_t* dst = &pixels[(size_t(y) * size_t(w) + size_t(x)) * 4];
        for (int ch = 0; ch < 3; ++ch)
            dst[ch] = uint8_t(std::lround(std::clamp(c[ch], 0.0f, 255.0f)));
        dst[3] = uint8_t(alpha);
        ++painted;
    });
    if (painted) extendProjection(coverage, pixels);
    return commit(std::move(pixels), painted, view);
}

} // namespace

CommandResult runProjectionSnapshot(Document& d, const Args& a) { return projectTexture(d, a); }

CommandResult textureLayerCommand(Document& doc, const std::string& verb, const Args& a) {
    Mesh& m = doc.mesh;
    if (!hasTexture(m)) return {false, kNoTexture};
    std::string err;
    const PaintTexture& cur = *m.texture;
    if (verb == "list") {
        std::string out;
        for (int i = int(cur.layers.size()) - 1; i >= -1; --i) {
            out += (i == (cur.layers.empty() ? -1 : cur.activeLayer) ? "* " : "  ") + std::to_string(i) + " " + layerName(cur, i);
            if (i >= 0) {
                const TextureLayer& l = cur.layers[size_t(i)];
                out += std::string(" (") + blendModeId(l.blend) + ", " + percent(l.opacity) + (l.visible ? "" : ", hidden") +
                       (l.locked ? ", locked" : "") + ")";
            }
            if (i > -1) out += "\n";
        }
        return {true, "Texture layers:\n" + out};
    }
    if (verb == "select") {
        if (!a.contains("index") && !a.contains("layer")) return {false, "Give index or layer"};
        const int i = layerArg(cur, a, err);
        if (i == -2) return {false, err};
        m.texture->activeLayer = cur.layers.empty() ? -1 : i; // a setting, shared copies may see it too
        return {true, "Painting on texture layer " + layerName(cur, i)};
    }
    if (verb == "add") {
        if (const std::string why = textureSizeProblem(cur.width, int(cur.layers.size()) + 1); !why.empty()) return {false, why};
        BlendMode blend = BlendMode::Normal;
        if (a.contains("blend") && !parseBlendMode(argString(a, "blend"), blend))
            return {false, "Unknown blend mode (use " + blendList() + ")"};
        UndoRecord r = captureTexture(m, "Add Texture Layer");
        PaintTexture& t = *m.texture;
        const int at = addTextureLayer(t, argString(a, "name"), t.activeLayer >= 0 && t.activeLayer < int(t.layers.size()) ? t.activeLayer : -2);
        TextureLayer& l = t.layers[size_t(at)];
        l.blend = blend;
        l.opacity = std::clamp(float(argNumber(a, "opacity", 1.0)), 0.0f, 1.0f);
        finishTextureUndo(r, m);
        doc.undo.push(std::move(r));
        return {true, "Added texture layer '" + l.name + "' (index " + std::to_string(at) + ", " + blendModeLabel(blend) + ")"};
    }
    const int i = layerArg(cur, a, err);
    if (i == -2) return {false, err};
    if (verb == "set") {
        if (i < 0) return {false, "Base is always visible, opaque and Normal; add a layer to blend"};
        BlendMode blend = cur.layers[size_t(i)].blend;
        if (a.contains("blend") && !parseBlendMode(argString(a, "blend"), blend))
            return {false, "Unknown blend mode (use " + blendList() + ")"};
        std::string name = cur.layers[size_t(i)].name;
        if (a.contains("name")) {
            const std::string wanted = argString(a, "name");
            if (wanted.empty() || wanted == "Base") return {false, "Choose another layer name"};
            if (wanted != name) name = uniqueTextureLayerName(cur, wanted);
        }
        UndoRecord r = captureTexture(m, "Texture Layer Settings");
        PaintTexture& t = *m.texture;
        TextureLayer& l = t.layers[size_t(i)];
        l.name = name;
        l.blend = blend;
        if (a.contains("opacity")) l.opacity = std::clamp(float(argNumber(a, "opacity", 1.0)), 0.0f, 1.0f);
        l.visible = argBool(a, "visible", l.visible);
        l.locked = argBool(a, "locked", l.locked);
        compositeTextureAll(t);
        finishTextureUndo(r, m);
        doc.undo.push(std::move(r));
        return {true, "Texture layer '" + l.name + "': " + blendModeLabel(l.blend) + ", " + percent(l.opacity) +
                          (l.visible ? "" : ", hidden") + (l.locked ? ", locked" : "")};
    }
    if (verb == "duplicate") {
        if (const std::string why = textureSizeProblem(cur.width, int(cur.layers.size()) + 1); !why.empty()) return {false, why};
        UndoRecord r = captureTexture(m, "Duplicate Texture Layer");
        const int at = duplicateTextureLayer(*m.texture, i);
        finishTextureUndo(r, m);
        doc.undo.push(std::move(r));
        return {true, "Duplicated into '" + m.texture->layers[size_t(at)].name + "'"};
    }
    if (verb == "delete") {
        if (i < 0) return {false, "Base can't be deleted (paint_clear clears the texture)"};
        const std::string name = layerName(cur, i);
        UndoRecord r = captureTexture(m, "Delete Texture Layer");
        removeTextureLayer(*m.texture, i);
        finishTextureUndo(r, m);
        doc.undo.push(std::move(r));
        return {true, "Deleted texture layer '" + name + "'"};
    }
    if (verb == "move") {
        const std::string dir = argString(a, "direction");
        if (dir != "up" && dir != "down") return {false, "direction must be up or down"};
        if (i < 0) return {false, "Base stays at the bottom"};
        const int d = dir == "up" ? 1 : -1;
        if (i + d < 0 || i + d >= int(cur.layers.size()))
            return {false, "'" + layerName(cur, i) + "' is already at the " + (d > 0 ? "top" : "bottom")};
        UndoRecord r = captureTexture(m, "Move Texture Layer");
        moveTextureLayer(*m.texture, i, d);
        finishTextureUndo(r, m);
        doc.undo.push(std::move(r));
        return {true, "Moved '" + layerName(*m.texture, i + d) + "' " + dir};
    }
    if (verb == "merge") {
        if (i < 0) return {false, "Base has nothing below it to merge into"};
        const std::string name = layerName(cur, i), below = layerName(cur, i - 1);
        UndoRecord r = captureTexture(m, "Merge Texture Layer");
        if (!mergeTextureLayerDown(*m.texture, i, err)) {
            r.texture->swapWith(m); // put the untouched original back
            return {false, err};
        }
        finishTextureUndo(r, m);
        doc.undo.push(std::move(r));
        return {true, "Merged '" + name + "' into '" + below + "'"};
    }
    if (verb == "flatten") {
        if (cur.layers.empty()) return {true, "There are no texture layers to flatten"};
        UndoRecord r = captureTexture(m, "Flatten Texture Layers");
        flattenTextureLayers(*m.texture);
        finishTextureUndo(r, m);
        doc.undo.push(std::move(r));
        return {true, "Flattened the texture layers into Base"};
    }
    if (verb == "clear") {
        if (i >= 0 && cur.layers[size_t(i)].locked) return {false, "Layer '" + layerName(cur, i) + "' is locked"};
        UndoRecord r = captureTexture(m, "Clear Texture Layer");
        clearTextureLayer(*m.texture, i);
        finishTextureUndo(r, m);
        doc.undo.push(std::move(r));
        return {true, "Cleared texture " + layerName(*m.texture, i)};
    }
    return {false, "Unknown texture layer operation '" + verb + "'"};
}

void registerTextureCommands(CommandRegistry& reg) {
    reg.add({"uv_auto",
             "Unwrap the active Part automatically (xatlas): cuts it into UV islands and packs them into the 0-1 "
             "square, so it can carry a painted texture. Replaces any existing UVs; a painted texture and its layers "
             "are moved onto the new UVs (one undo step). Can take a while on millions of triangles.",
             {{"resolution", T::Number, "Texture size the islands are packed for (padding in texels). Default: the "
                                        "texture's size, or 2048.", false},
              {"keep_texture", T::Bool, "Move a painted texture onto the new UVs. Default true; false leaves the "
                                        "texels where they are (they no longer line up).", false}},
             [](Document& doc, const Args& a) -> CommandResult {
                 if (doc.mesh.triangleCount() == 0) return {false, "There is no mesh to unwrap"};
                 AutoUvResult result;
                 std::string err;
                 const int res = a.contains("resolution") ? int(argNumber(a, "resolution", kDefaultTextureSize))
                                 : doc.mesh.texture                ? std::max(doc.mesh.texture->width, doc.mesh.texture->height)
                                                                   : kDefaultTextureSize;
                 if (!computeAutoUv(doc.mesh.positions, doc.mesh.triangles, res, result, err, {}, autoUvQuadMates(doc.mesh))) return {false, err};
                 Mesh m = doc.mesh;
                 const std::string note = setUvsKeepingTexture(m, std::move(result.uvs), argBool(a, "keep_texture", true));
                 doc.replaceMeshUndoable(std::move(m), "Auto UV");
                 return {true, "Auto UV: " + std::to_string(result.charts) + " UV islands" + note};
             }});

    reg.add({"texture_create",
             "Give the active Part a texture to paint into (texture painting on its UVs: the colour resolution "
             "comes from the texture, not the mesh). The Paint brush, fills and paint layers then work on the texture. "
             "Needs UVs (uv_auto makes them). Replaces an existing texture (undoable).",
             {{"size", T::String, "1024, 2048 (default), 4096, 8192 or 16384 (or 1k, 2k, 4k, 8k, 16k). 16K needs a card and memory for it (see the guide).", false},
              {"from_vertexpaint", T::Bool, "Start from the Part's vertex paint instead of white. Default false.", false}},
             [](Document& doc, const Args& a) -> CommandResult {
                 Mesh& m = doc.mesh;
                 if (m.triangleCount() == 0) return {false, "There is no mesh to paint"};
                 if (!m.hasUvs()) return {false, kNoUvs};
                 std::string sizeText = argString(a, "size", "");
                 if (sizeText.empty() && a.contains("size")) sizeText = std::to_string(int(argNumber(a, "size", 2048)));
                 const int size = sizeText.empty() ? kDefaultTextureSize : parseTextureSize(sizeText);
                 if (!size) return {false, "size must be 1024, 2048, 4096, 8192 or 16384 (16k)"};
                 if (const std::string why = textureSizeProblem(size, 0); !why.empty()) return {false, why};
                 UndoRecord r = captureTexture(m, "New Texture");
                 m.texture = makeTexture(size, size);
                 m.paintToTexture = true;
                 if (argBool(a, "from_vertexpaint", false) && m.hasColors()) vertexpaintToTexture(m);
                 m.facesDirty = true;
                 finishTextureUndo(r, m);
                 doc.undo.push(std::move(r));
                 return {true, "New " + sizeLabel(*m.texture) + " texture: painting now goes into the texture"};
             }});

    reg.add({"texture_delete", "Remove the active Part's texture (undoable). Painting goes back to the vertices.", {},
             [](Document& doc, const Args&) -> CommandResult {
                 Mesh& m = doc.mesh;
                 if (!m.texture) return {true, "The Part has no texture"};
                 UndoRecord r = captureTexture(m, "Delete Texture");
                 m.texture.reset();
                 m.paintToTexture = false;
                 m.facesDirty = true;
                 finishTextureUndo(r, m);
                 doc.undo.push(std::move(r));
                 return {true, "Texture deleted"};
             }});

    reg.add({"paint_target",
             "Where painting goes on the active Part: vertex (vertex paint) or texture (its texture map). Applies to the "
             "Paint brush, Rgb sculpting, fills and the paint_layer_* commands.",
             {{"target", T::String, "vertex or texture.", true}},
             [](Document& doc, const Args& a) -> CommandResult {
                 const std::string t = argString(a, "target");
                 if (t == "vertex" || t == "vertices" || t == "vertexpaint") {
                     doc.mesh.paintToTexture = false;
                     return {true, "Painting goes into the vertices (vertex paint)"};
                 }
                 if (t != "texture") return {false, "target must be vertex or texture"};
                 if (!doc.mesh.hasUvs()) return {false, kNoUvs};
                 if (!hasTexture(doc.mesh)) return {false, kNoTexture};
                 doc.mesh.paintToTexture = true;
                 return {true, "Painting goes into the " + sizeLabel(*doc.mesh.texture) + " texture"};
             }});

    reg.add({"texture_ignore_vertex_color",
             "Leave the Part's vertex colours out wherever it has a texture (the viewport and glTF): they multiply the "
             "texture's colour otherwise, so a texture baked from the vertex paint (texture_from_vertexpaint) shows twice as "
             "dark. Off is how it has always been. Saved in the project; undoable. Without `ignore`, reports the setting.",
             {{"ignore", T::Bool, "true to ignore the vertex colours while the Part has a texture, false to multiply them in.", false}},
             [](Document& doc, const Args& a) -> CommandResult {
                 Mesh& m = doc.mesh;
                 if (!hasTexture(m)) return {false, kNoTexture};
                 const bool now = m.texture->ignoreVertexColor;
                 if (!a.contains("ignore"))
                     return {true, std::string("Vertex colours are ") + (now ? "ignored" : "multiplied in") + " where the Part has a texture"};
                 const bool ignore = argBool(a, "ignore", now);
                 if (ignore == now) return {true, std::string("Vertex colours stay ") + (now ? "ignored" : "multiplied in")};
                 UndoRecord r = captureTexture(m, "Texture: Ignore Vertex Colour");
                 m.texture->ignoreVertexColor = ignore;
                 m.texture->markAllDirty();
                 finishTextureUndo(r, m);
                 doc.undo.push(std::move(r));
                 doc.modified = true;
                 return {true, std::string("Vertex colours are ") + (ignore ? "ignored" : "multiplied in") + " where the Part has a texture"};
             }});

    reg.add({"texture_from_vertexpaint",
             "Bake the Part's vertex paint (vertex colours, all paint layers composited) into the active texture layer "
             "(undoable). Creates a 2K texture when there is none.",
             {{"size", T::String, "Size for a new texture: 1024, 2048, 4096, 8192 or 16384 (16k). Default 2048.", false}},
             [](Document& doc, const Args& a) -> CommandResult {
                 Mesh& m = doc.mesh;
                 if (!m.hasUvs()) return {false, kNoUvs};
                 if (!m.hasColors()) return {false, "The Part has no vertex paint to convert"};
                 const int size = parseTextureSize(argString(a, "size", "2048"));
                 if (!size) return {false, "size must be 1024, 2048, 4096, 8192 or 16384 (16k)"};
                 if (!hasTexture(m))
                     if (const std::string why = textureSizeProblem(size, 0); !why.empty()) return {false, why};
                 UndoRecord r = captureTexture(m, "Vertex Paint to Texture");
                 if (!hasTexture(m)) {
                     m.texture = makeTexture(size, size);
                     m.facesDirty = true;
                 }
                 m.paintToTexture = true;
                 vertexpaintToTexture(m);
                 finishTextureUndo(r, m);
                 doc.undo.push(std::move(r));
                 return {true, "Vertex Paint baked into the " + sizeLabel(*m.texture) + " texture"};
             }});

    reg.add({"vertexpaint_from_texture",
             "Set the vertex paint (the active paint layer) of every vertex to the texture's colour under it (undoable). "
             "Detail finer than the mesh is lost; vertices on UV seams average their sides.",
             {},
             [](Document& doc, const Args&) -> CommandResult {
                 Mesh& m = doc.mesh;
                 if (!hasTexture(m)) return {false, kNoTexture};
                 if (!m.paintLayers.empty() && m.activePaintLayer >= 0 && !paintLayerEditable(m, m.activePaintLayer))
                     return {false, "Paint layer '" + m.paintLayers[size_t(m.activePaintLayer)].name + "' is locked or hidden"};
                 UndoRecord r;
                 if (m.hasColors()) {
                     r = UndoRecord::captureColors(m, "Texture to Vertex Paint");
                 } else {
                     r.label = "Texture to Vertex Paint";
                     r.mesh = std::make_unique<Mesh>(m);
                 }
                 textureToVertexPaint(m);
                 doc.undo.push(std::move(r));
                 doc.modified = true;
                 return {true, "Texture copied into the vertex paint of " + std::to_string(m.vertexCount()) + " vertices"};
             }});

    reg.add({"texture_reproject",
             "Restore Base Color from a source Part onto rebuilt UVs in a new layer. Distance feather, normal rejection, "
             "group and mask protect new surfaces. On first use, bake target vertex paint underneath.",
             {{"source_id", T::Number, "Source UV Part at bind (can be hidden)", true},
              {"distance", T::Number, "Maximum local projection distance", true},
              {"group", T::Number, "Target face group only", false},
              {"size", T::String, "New texture only: 1024, 2048 or 4096", false},
              {"layer", T::String, "Destination layer name", false},
              {"opacity", T::Number, "Opacity 0..1", false}},
             projectTexture});
    reg.add({"texture_views",
             "Bake calibrated scene images to a new UV layer with masks, self-occlusion and view-angle blending.",
             {{"indices", T::String, "Space-separated reference indices (1..3)", true},
              {"delight", T::Number, "Local light compensation 0..1. Start at 0.4 for uneven lighting.", false},
              {"mirror_side", T::Bool, "Also project one unrotated orthographic side image from the opposite side in this layer.", false},
              {"balance", T::Bool, "Match exposure to the first image using bounded luminance gains.", false},
              {"size", T::String, "1024, 2048 or 4096 with available memory", false},
              {"layer", T::String, "Layer name", false},
              {"opacity", T::Number, "Opacity >0..1", false}},
             projectTexture});
    reg.add({"texture_project",
             "Orthographically project an image onto the visible surfaces of the active Part and bake Base Color "
             "into a new editable UV texture layer. Respects alpha, sculpt mask, backfaces and self-occlusion. "
             "Does not deform the mesh. Requires non-overlapping UVs (uv_auto). The source should be a tightly "
             "framed flat render matching the selected local-space view; other Parts do not occlude.",
             {{"path", T::String, "Reference image path (up to 4096 x 4096).", true},
              {"view", T::String, "front (+Z), back (-Z), right (+X), left (-X), top (+Y), bottom (-Y). Default front.",
               false},
              {"size", T::String, "New texture only: 1k (default), 2k, 4k (memory permitting).", false},
              {"layer", T::String, "New layer name. Default Projection <view>.", false},
              {"view_proj", T::String, "Optional 16 space-separated world_to_clip_columns of one orthographic review tile, instead of view/margin.", false},
              {"edge_fade", T::Number, "Soft patch border, fraction of image 0..0.5, default 0.", false},
              {"margin", T::Number, "Reference frame padding per side relative to fitted bounds, 0..0.5. Default 0.",
               false},
              {"opacity", T::Number, "Source coverage multiplier >0..1. Default 1.", false},
              {"feather", T::Number, "Fade at grazing angles over normal cosine 0..1. Default 0.2; 0 disables fade.",
               false}},
             projectTexture});

    reg.add({"texture_export",
             "Save the active Part's texture (all visible layers composited) as a PNG image.",
             {{"path", T::String, "Output .png path (UTF-8).", true}},
             [](Document& doc, const Args& a) -> CommandResult {
                 if (!hasTexture(doc.mesh)) return {false, kNoTexture};
                 const std::string path = argString(a, "path");
                 if (path.empty()) return {false, "Give a path"};
                 std::string err;
                 if (!saveTexturePng(*doc.mesh.texture, path, err)) return {false, err};
                 return {true, "Saved the " + sizeLabel(*doc.mesh.texture) + " texture to " + path};
             }});

    reg.add({"texture_map_import",
             "Load one aligned PBR image into the Base of an existing texture. Keeps layers and other channels. RGB "
             "normals use OpenGL +Y.",
             {{"path", T::String, "PNG/JPEG matching base color dimensions", true},
              {"channel", T::String, "roughness, metallic, normal, ao, emissive, opacity or height", true},
              {"component", T::String, "Scalar source r, g or b (ORM uses r for AO, g roughness, b metallic)", false}},
             [](Document& d, const Args& a) -> CommandResult {
                 auto& m = d.mesh;
                 Channel c;
                 if (!hasTexture(m) || !m.hasUvs()) return {false, "Create or import a base texture with UVs first"};
                 if (!parseChannel(argString(a, "channel"), c) || c == Channel::BaseColor)
                     return {false, "Use texture_import for base color; select a material channel"};
                 auto component = argString(a, "component", "r");
                 if ((component != "r" && component != "g" && component != "b") ||
                     (channelFormat(c).components > 1 && a.contains("component")))
                     return {false, "Component applies to scalar maps only"};
                 const std::string filename = argString(a, "path");
                 std::string error;
                 auto source = makeTexture(1, 1);
                 if (!loadTextureFile(*source, filename, error)) return {false, error};
                 if (m.texture->width != source->width || m.texture->height != source->height)
                     return {false, "Map dimensions must match the base texture"};
                 UndoRecord r = captureTexture(m, "Import material channel");
                 auto& t = *m.texture;
                 setChannelEnabled(t, c, true);
                 auto& dst = t.channels[size_t(c)].base;
                 int offset = component == "g" ? 1 : component == "b" ? 2 : 0;
                 for (int y = 0; y < t.height; y++)
                     for (int x = 0; x < t.width; x++) {
                         auto p = &source->pixels[4 * (size_t(y) * t.width + x)];
                         float value[4] = {float(p[offset]) / 255.f, float(p[1]) / 255.f, float(p[2]) / 255.f, 1};
                         dst.setValues(x, y, value);
                     }
                 compositeChannel(t, c, 0, 0, t.width, t.height);
                 t.markAllDirty();
                 m.facesDirty = true;
                 finishTextureUndo(r, m);
                 d.undo.push(std::move(r));
                 d.modified = true;
                 return {true, std::string("Imported ") + channelFormat(c).id};
             }});
    reg.add({"texture_import",
             "Load an image (PNG, JPEG, TGA, ...) as the active Part's texture (undoable; its layers are replaced; up to 16384 pixels, a PNG is read row by row). "
             "The image is laid on the UVs as it is (v = 0 at the bottom of the image).",
             {{"path", T::String, "Image path (UTF-8).", true}},
             [](Document& doc, const Args& a) -> CommandResult {
                 Mesh& m = doc.mesh;
                 if (!m.hasUvs()) return {false, kNoUvs};
                 std::string err;
                 auto tex = makeTexture(1, 1);
                 if (!loadTextureFile(*tex, argString(a, "path"), err)) return {false, err};
                 UndoRecord r = captureTexture(m, "Import Texture");
                 m.texture = std::move(tex);
                 m.paintToTexture = true;
                 m.facesDirty = true;
                 finishTextureUndo(r, m);
                 doc.undo.push(std::move(r));
                 return {true, "Texture " + sizeLabel(*m.texture) + " loaded from " + argString(a, "path")};
             }});
}

} // namespace sf
