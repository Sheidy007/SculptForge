// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "core/Document.h"
#include "core/Image.h"
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <random>
#include <sstream>

namespace sf::film {
namespace fs = std::filesystem;
constexpr int side = 720;

// A Part switch, a camera orbit and idle redraws alone must never grow the recording.
inline std::string sceneKey(const Document& doc) {
    std::ostringstream s;
    s << std::setprecision(9) << doc.splatsVersion << ':';
    for (int i=0; i<doc.partCount(); ++i) {
        const Part& p = doc.parts[size_t(i)];
        s << p.id << '/' << doc.partUndo(i).revision() << '/' << doc.partMesh(i).triangleCount()
          << '/' << p.visible << '/' << int(p.shading) << '/';
        s.write(reinterpret_cast<const char*>(&p.transform), sizeof(p.transform));
        const Mesh& mesh=doc.partMesh(i);
        for (const auto& layer:mesh.layers) s << 's' << layer.weight;
        for (const auto& layer:mesh.paintLayers) s << 'p' << layer.opacity << '/' << layer.visible << '/' << int(layer.blend);
        s << ';';
    }
    return s.str();
}

inline std::string newId() {
    std::random_device random;
    std::string value;
    for (int i=0;i<4;++i) {
        unsigned word = random();
        for (int k=0;k<8;++k) { value += "0123456789abcdef"[word&15]; word >>= 4; }
    }
    return value;
}

struct Recording {
    std::string id, last, failure;
    fs::path folder;
    int count = 0;
    bool paused = false;
    std::string provisional;
    int trialIndex = -1;
    void finishTrial(bool accept) {
        if (accept && trialIndex >= 0) {
            std::error_code ec;
            fs::remove(folder / (std::to_string(trialIndex) + ".skip"), ec);
            if (ec) failure = "Could not mark accepted trial frame";
        }
        trialIndex = -1;
        provisional.clear();
    }

    bool attach(Document& doc, const fs::path& root) {
        std::string key = doc.projectSettings["filmId"].asString();
        if (!key.empty() && key==id) return true;
        *this = Recording{};
        if (key.size()!=32 || key.find_first_not_of("0123456789abcdef")!=std::string::npos) key=newId();
        folder = root / key;
        std::error_code ec;
        fs::create_directories(folder, ec);
        if (ec) { failure="Cannot create recording folder"; return false; }
        while (fs::exists(folder / (std::to_string(count)+".jpg"),ec)) ++count;
        if (ec) { failure="Cannot read recording folder"; return false; }
        id=key;
        doc.projectSettings.set("filmId",id);
        paused=doc.projectSettings["filmPaused"].asBool(false);
        return true;
    }

    bool append(const Image& image, const std::string& stamp) {
        std::error_code ec;
        const auto space = fs::space(folder,ec);
        if (ec || space.available<128ull*1024*1024) { failure="Low storage. Recording paused."; return false; }
        const fs::path dest=folder/(std::to_string(count)+".jpg");
        const fs::path tmp=folder/"frame.tmp";
        if (fs::exists(dest,ec) || ec || image.width!=side || image.height!=side ||
            image.rgba.size()!=size_t(side*side*4)) { failure="Invalid or duplicate frame"; return false; }
        if (!image.saveJpg(tmp.string(),90,failure)) return false;
        if (!provisional.empty()) {
            std::ofstream marker(folder / (std::to_string(count) + ".skip"));
            marker << provisional;
            marker.close();
            if (!marker) {
                failure = "Cannot mark trial frame";
                return false;
            }
            trialIndex = count;
            provisional.clear();
        } else {
            fs::remove(folder / (std::to_string(count) + ".skip"), ec);
            if (ec) {
                failure = "Cannot clear stale trial marker";
                return false;
            }
        }
        fs::rename(tmp,dest,ec);
        if (ec) { failure="Cannot commit frame"; return false; }
        ++count;
        last=stamp;
        return true;
    }
};
} // namespace sf::film
