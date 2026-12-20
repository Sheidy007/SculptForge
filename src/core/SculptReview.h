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
          << ':' << r.aspect() << ':' << r.visible << ';';
    return s.str();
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
                   d.projectSettings["face_animation"].dump();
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
