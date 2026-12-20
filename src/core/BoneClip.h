// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "core/Json.h"
#include "core/Skeleton.h"
#include <algorithm>
#include <cmath>
namespace sf {
struct BoneClip {
    std::vector<float> times;
    std::vector<std::vector<glm::quat>> poses;
    bool read(const Skeleton& s, const Json& clip, std::string& err) {
        if (clip.isNull()) return true;
        auto& keys = clip["keys"];
        if (clip["figure"].asString() != std::to_string(s.figure) || clip["name"].asString() != s.name ||
            !keys.isArray() || keys.size() > 1024 || keys.size() * s.joints.size() > 262144) {
            err = "Clip belongs to a different skeleton or exceeds limits";
            return false;
        }
        for (auto& key : keys.items()) {
            float t = key["time"].asNumber(-1);
            if (!(t >= 0 && t <= 3600 && (times.empty() || t > times.back()))) {
                err = "Invalid key time";
                return false;
            }
            std::vector<glm::quat> pose;
            size_t matched = 0;
            if (!poseFromJson(s, key, pose, err, &matched) || matched != key["joints"].size()) {
                err = "Invalid pose key";
                return false;
            }
            times.push_back(t);
            poses.push_back(std::move(pose));
        }
        return true;
    }
    Json encode(const Skeleton& s) const {
        Json out = Json::object(), keys = Json::array();
        out.set("name", s.name);
        out.set("figure", std::to_string(s.figure));
        for (size_t k = 0; k < times.size(); k++) {
            auto key = poseToJson(s, poses[k]);
            key.set("time", times[k]);
            keys.push(key);
        }
        out.set("keys", keys);
        return out;
    }
    std::vector<glm::quat> sample(float t) const {
        size_t right = std::lower_bound(times.begin(), times.end(), t) - times.begin();
        if (!right) return poses.front();
        if (right == times.size()) return poses.back();
        float f = (t - times[right - 1]) / (times[right] - times[right - 1]);
        auto out = poses[right - 1];
        for (size_t i = 0; i < out.size(); i++)
            out[i] = glm::normalize(glm::slerp(out[i], poses[right][i], f));
        return out;
    }
};
} // namespace sf
