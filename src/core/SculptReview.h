// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "core/ProjectFilm.h"
#include "core/UndoBatch.h"
#include <iomanip>
#include <optional>
#include <set>

namespace sf::review {
inline const std::set<std::string> required{"front", "left", "right", "top", "bottom", "back", "three_quarter"};
inline std::string calibration(const Document& d) {
    std::ostringstream s;
    s << std::setprecision(9);
    for (auto& r : d.references)
        s << r.name.size() << ':' << r.name << ':' << int(r.mode) << ':' << int(r.plane) << ':' << r.flipX << r.flipY
          << ':' << r.sceneHeight << ':' << r.stretch << ':' << r.origin.x << ':' << r.origin.y << ':' << r.origin.z
          << ':' << r.yaw << ':' << r.pitch << ':' << r.cameraDistance << ':' << r.aspect() << ':' << r.visible << ';';
    return s.str();
}
// Lossless transport optimization only. Nothing here scores the model or a reference.
inline bool changedRegion(const Image& base, const Image& now, Image& tile, int& left, int& top) {
    if (now.empty() || base.width != now.width || base.height != now.height || base.rgba.size() != now.rgba.size() ||
        now.rgba.size() != size_t(now.width) * now.height * 4)
        return false;
    left = now.width;
    top = now.height;
    int right = -1, bottom = -1;
    for (int y = 0; y < now.height; y++)
        for (int x = 0; x < now.width; x++) {
            size_t i = 4 * (size_t(y) * now.width + x);
            if (std::equal(now.rgba.begin() + i, now.rgba.begin() + i + 4, base.rgba.begin() + i)) continue;
            left = std::min(left, x);
            top = std::min(top, y);
            right = std::max(right, x);
            bottom = std::max(bottom, y);
        }
    if (right < 0) return false;
    left = std::max(0, left - 12);
    top = std::max(0, top - 12);
    tile.width = std::min(now.width, right + 13) - left;
    tile.height = std::min(now.height, bottom + 13) - top;
    if (tile.width * tile.height >= now.width * now.height * 3 / 4) return false;
    tile.rgba.resize(4 * tile.width * tile.height);
    for (int y = 0; y < tile.height; y++)
        std::copy_n(now.rgba.data() + 4 * ((top + y) * now.width + left), tile.width * 4,
                    tile.rgba.data() + 4 * y * tile.width);
    return true;
}
struct State {
    std::string session = film::newId(), observed, ticket;
    uint64_t epoch = 0, revision = 0;
    std::set<std::string> checked;
    struct Trial {
        HistoryMark mark;
        std::string id, base, after;
        int layer;
    };
    std::optional<Trial> trial;
    void clear() {
        checked.clear();
        ticket.clear();
    }
    std::string token() const { return session + "-" + std::to_string(revision); }
    static std::string fingerprint(const Document& d) {
        auto key = film::sceneKey(d) + "|" + d.projectSettings["surfacePins"].dump() + "|" +
                   d.projectSettings["sculptBrief"].dump() + "|" + std::to_string(d.activePartInfo().id) + "|" +
                   std::to_string(d.activeLayer) + "|" + std::to_string(d.mesh.activePaintLayer) + "|" +
                   calibration(d) + "|" + d.projectSettings["sculptPlan"].dump() + "|" +
                   d.projectSettings["sculptCards"].dump() + "|" + d.projectSettings["boneClip"].dump() + "|" +
                   d.projectSettings["poseDrivers"].dump() + "|" + d.projectSettings["face_animation"].dump();
        for (auto& r : d.references)
            key += ":" + std::to_string(reinterpret_cast<uintptr_t>(r.image.get()));
        for (auto& p : d.parts)
            key += ":" + std::to_string(p.name.size()) + ":" + p.name + ":" + std::to_string(p.folder);
        return std::to_string(d.liveEpoch) + "|" + key;
    }
    bool sync(const Document& d) {
        auto key = fingerprint(d);
        if (epoch == d.liveEpoch && key == observed) return false;
        if (epoch != d.liveEpoch) {
            epoch = d.liveEpoch;
            trial.reset();
            session = film::newId();
        }
        observed = std::move(key);
        ++revision;
        clear();
        return true;
    }
    void record(const std::set<std::string>& views) {
        checked.insert(views.begin(), views.end());
        if (complete() && ticket.empty()) ticket = film::newId();
    }
    bool complete() const {
        for (auto& v : required)
            if (!checked.count(v)) return false;
        return true;
    }
    Json status() const {
        Json out = Json::object(), missing = Json::array();
        for (auto& v : required)
            if (!checked.count(v)) missing.push(v);
        out.set("version", token());
        out.set("missing", missing);
        if (!ticket.empty()) out.set("receipt", ticket);
        if (trial) {
            out.set("trial_id", trial->id);
            out.set("trial_conflict", trial->after != token());
        }
        return out;
    }
};
} // namespace sf::review
