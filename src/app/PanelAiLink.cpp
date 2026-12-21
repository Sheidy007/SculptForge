// SculptForge - open source digital sculpting
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Live mode: Preferences > AI > Let AI tools control this window (off by default; hidden while AI is off).
// `sculptforge-cli --mcp --attach` connects through link/AiLink.h (a Unix socket / named pipe only this user can
// open; no network port). The rules are link/AiLinkSession.h's; here they meet the window:
//   - the Approve dialog, with the one-time code the user can read to the AI tool instead of clicking;
//   - the "AI connected" badge with Disconnect (the kill switch; turning the switch or AI off also cuts it);
//   - the Allow dialog before files outside the project, overwrites, scripts and the network; for sculpt/edit asks
//     only (link::sessionClassOf) also "Allow for this session", kept in memory for this link, listed in the badge
//     with Revoke;
//   - reconnect: after an unexpected drop the link's resume secret waits 10 minutes for the same client (one try);
//     Disconnect, the switch, a new pairing or quitting voids it (link/AiLinkSession.h);
//   - every command runs as if typed in the console (App::runCommand), its undo steps labelled "AI: ...";
//   - the live-window tools: viewport_image (what the user sees, as an image), view_set (camera), view_turntable
//     (the model from every side in one image), view_closeup (one spot up close, the user's camera untouched) and
//     stroke_screen (a brush stroke drawn in screen space).
// A background thread accepts and reads; everything else happens here on the main thread, one message at a time.
#include "app/App.h"
#include "app/ProjectFilm.h"
#include "core/MemoryGuard.h"
#include "core/SculptReview.h"
#include "core/SculptWorkspace.h"
#include "core/PartArray.h"
#include "core/Texture.h"
#include "core/Skeleton.h"
#include <map>

#include "app/I18n.h"
#include "app/NativeDialog.h"
#include "app/Theme.h"
#include "app/Ui.h"
#include "cli/McpAttach.h"
#include "cli/McpServer.h"
#include "cli/McpTools.h"
#include "core/AuditLog.h"
#include "core/DetailPass.h"
#include "core/ManagedPolicy.h"
#include "core/MeshCheck.h"
#include "core/PathStroke.h"
#include "core/Project.h"
#include "core/TextureProjection.h"
#include "link/AiLink.h"
#include "link/AiLinkSession.h"

#include <IconsLucide.h>
#include <imgui.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <deque>
#include <filesystem>
#include <future>
#include <limits>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <thread>
#include <utility>

namespace sf {

namespace {

constexpr double kApprovalSeconds = 120.0; // an unanswered Approve dialog says no
constexpr double kResumeSeconds = 600.0;   // a dropped link's client may come back without the dialog this long
// Scene replaces one "Allow for this session" covers on a link: the copies kept (3) then always hold the user's own
// scene, however often an AI tool replaces its own; the next one asks again.
constexpr int kGrantedSceneReplaces = 3;

// Show real tool names and selected non-path arguments, not invented progress.
std::string activityLabel(const link::AiLinkCall& call) {
    const std::string& n = call.name;
    if (n == "stroke" || n == "stroke_screen" || n == "stroke_reference")
        return std::string(tr("Sculpting")) + ": " + argString(call.args, "brush", "Brush");
    if (n == "part_append" || n == "part_primitive" || n == "new_sphere")
        return std::string(tr("Building geometry")) + ": " + argString(call.args, "name", argString(call.args, "type", n));
    if (n == "transform") return tr("Transforming geometry");
    if (n == "remesh" || n == "qremesh" || n == "subdivide" || n == "decimate")
        return std::string(tr("Updating topology")) + ": " + n;
    if (n == "view_set") return std::string(tr("Checking view")) + ": " + argString(call.args, "preset", n);
    if (n == "reference_compare") return tr("Comparing with reference");
    if (n == "stroke_sequence") return tr("Sculpting");
    if (n == "viewport_image" || n == "view_closeup" || n == "view_turntable") return tr("Inspecting model");
    if (n == "texture_project") return tr("Projecting texture");
    return n;
}

std::string activityEllipsis(std::string text, float width) {
    if (ImGui::CalcTextSize(text.c_str()).x <= width) return text;
    const std::string dots = "...";
    if (ImGui::CalcTextSize(dots.c_str()).x > width) return {};
    while (!text.empty() && ImGui::CalcTextSize((text + dots).c_str()).x > width) {
        size_t at = text.size() - 1;
        while (at > 0 && (static_cast<unsigned char>(text[at]) & 0xc0) == 0x80) --at;
        text.resize(at);
    }
    return text + dots;
}

double seconds() { return double(SDL_GetTicksNS()) * 1e-9; }

// The dialogs look like the app's others (Save changes?, Delete brush): text wrapped at one width, the answer first
// and the refusal second, both buttons one width (110 px, wider only if a translation needs it).
constexpr float kDialogWrap = 400.0f;
float dialogButtonWidth(const char* const (&labels)[2], float scale) {
    float w = 110.0f * scale;
    for (const char* l : labels)
        w = std::max(w, ImGui::CalcTextSize(l, nullptr, true).x + 2.0f * ImGui::GetStyle().FramePadding.x);
    return w;
}

// A studio's policy (core/ManagedPolicy.h) may allow only some kinds of tool: the rest are neither listed nor run.
bool policyAllowsTool(const Command* cmd, const std::string& name, std::string* why = nullptr) {
    std::vector<std::string> params;
    if (cmd)
        for (const auto& p : cmd->params) params.push_back(p.name);
    return policy::mcpToolAllowed(name, params, why);
}

// One line in the audit log (core/AuditLog.h) per live-mode call, refusals too.
void auditLive(const std::string& client, const std::string& name, const Args& args, bool ok, const std::string& message,
               int64_t ms = -1) {
    audit::Entry entry;
    entry.client = "mcp-live:" + client;
    entry.tool = "mcp-live";
    entry.command = name;
    entry.args = audit::summarizeArgs(args);
    entry.ok = ok;
    entry.message = message;
    entry.ms = ms;
    audit::record(entry);
}

// Commands that start a new scene (Document::setMesh: the edit history is cleared).
bool replacesScene(const std::string& name) {
    static const char* const kNames[] = {"new_sphere", "new_plane", "new_head", "new_starter_mesh", "new_bench_sphere",
                                         "open", "open_obj", "open_project", "calibrate", "bridge_import", "bridge_receive",
                                         "blender_receive", "maya_receive", "max_receive"};
    for (const char* n : kNames)
        if (name == n) return true;
    return false;
}

std::string degrees(float radians) {
    char buf[16];
    std::snprintf(buf, sizeof buf, "%.0f", double(glm::degrees(radians)));
    return buf;
}

} // namespace

// ---------------------------------------------------------------------------
// State: the listener thread and what the main thread is doing with the connection
// ---------------------------------------------------------------------------

CommandResult runProjectionSnapshot(Document&, const Args&);

struct App::AiLinkState {
    std::optional<Camera> reviewCamera;
    std::string reviewedScene;
    review::State review;
    std::map<uint32_t, std::string> lastReviewedParts;
    std::map<uint32_t, std::string> partStamps(const Document& d) {
        std::map<uint32_t, std::string> result;
        for (int i = 0; i < d.partCount(); i++) {
            auto& p = d.parts[i];
            std::ostringstream stamp;
            stamp << d.partUndo(i).revision() << "/" << p.visible << "/" << d.partMesh(i).triangleCount();
            stamp.write(reinterpret_cast<const char*>(&p.transform), sizeof(p.transform));
            result.emplace(p.id, stamp.str());
        }
        return result;
    }
    struct Frame {
        Camera cam;
        int size;
        std::string version;
        bool neutral;
    };
    std::map<std::string, Frame> frames;
    std::optional<Camera> neutralCamera;
    uint64_t rejectedStep = 0;
    std::string pickId, pickPoint, pickNormal;
    double pickTriangle = -1;
    std::map<std::string, Image> neutralTiles;
    int oldFrame = -1;
    void note(Document& d, const Json& id, const std::string& tool, bool ok, int64_t ms, int strokes = 0) {
        if (!d.projectSettings["sculptPlan"].isObject()) return;
        Json event = Json::object(), events = Json::array();
        event.set("id", id.dump().substr(0, 96));
        event.set("tool", tool);
        event.set("stage", d.projectSettings["sculptPlan"]["stage"]);
        event.set("part_id", double(d.activePartInfo().id));
        event.set("before", review.token());
        snapshot(d);
        event.set("after", review.token());
        event.set("ok", ok);
        event.set("ms", double(ms));
        event.set("strokes", strokes);
        event.set("time", double(std::chrono::system_clock::to_time_t(std::chrono::system_clock::now())));
        event.set("frame_count", film::recording.count);
        event.set("intent", d.projectSettings["sculptBrief"]["next"]);
        if (oldFrame >= 0) event.set("frame_before", oldFrame);
        oldFrame = film::recording.count;
        if (review.trial) event.set("trial", review.trial->id);
        const auto& old = d.projectSettings["sculptLog"];
        for (size_t i = old.size() > 63 ? old.size() - 63 : 0; i < old.size(); ++i)
            events.push(old[i]);
        events.push(event);
        d.projectSettings.set("sculptLog", events);
        d.modified = true;
    }
    Json snapshot(const Document& d) {
        auto epoch = review.epoch;
        if (review.sync(d)) {
            frames.clear();
            pickId.clear();
            neutralTiles.clear();
            neutralCamera.reset();
            reviewedScene.clear();
            if (epoch != review.epoch) {
                reviewCamera.reset();
                oldFrame = -1;
                lastReviewedParts.clear();
                priorImage = {};
                priorId.clear();
            }
        }
        return review.status();
    }
    Json result(const Document& d, bool ok, int64_t ms) {
        if (!policy::mcpToolAllowed("mesh_info", {})) return {};
        auto out = snapshot(d);
        out.set("ok", ok);
        out.set("ms", double(ms));
        out.set("active_id", double(d.activePartInfo().id));
        out.set("undo_depth", double(d.undo.undoCount()));
        out.set("triangles", double(d.mesh.triangleCount()));
        return out;
    }
    link::AiLinkListener listener;
    link::AiLinkConn conn;
    std::mutex connMutex;  // conn: reads (thread) and writes (main thread)
    std::thread thread;
    std::atomic<bool> stop{false};
    std::atomic<bool> connected{false};
    std::atomic<bool> drop{false}; // the main thread asks the thread to close the connection

    struct Event {
        enum class Kind { Connected, Line, Closed } kind;
        std::string line;
    };
    std::mutex eventMutex;
    std::deque<Event> events;

    std::unique_ptr<link::AiLinkSession> session;
    std::deque<std::string> waiting; // lines that came while a dialog was open
    double approvalSince = 0.0;
    bool approving = false;
    bool focusDialog = false; // a dialog just opened: bring it to the front once
    struct Pending {
        link::AiLinkCall call;
        std::string reason;
        std::string sessionClass; // link::AiSessionClass::id when "Allow for this session" may cover it, else ""
    };
    std::optional<Pending> confirm;
    std::set<std::string> sessionAllowed; // classes the user allowed for this link (memory only)
    int grantedReplaces = 0;              // scene replaces run under the replace_scene grant (kGrantedSceneReplaces)
    // After an unexpected drop of a paired link: its client's resume secret, until when, and the link's grants.
    struct Resume {
        std::string secret;
        double until = 0.0;
        std::string client;
        std::set<std::string> allowed;
        int grantedReplaces = 0;
    };
    std::optional<Resume> resume;
    bool editorVisible = false;
    bool closing = false; // aiLinkDisconnect: the coming close is on purpose (no reconnect)
    // A call whose command works on a worker (uv_auto: App::commandRunning): its reply, and the next call, wait for it.
    struct Running {
        link::AiLinkCall call;
        uint32_t part = 0;
        size_t undoCount = 0;
        uint64_t revision = 0;
        std::chrono::steady_clock::time_point start;
    };
    std::optional<Running> running;
    struct ProjectionResult {
        CommandResult status;
        std::shared_ptr<PaintTexture> texture;
        std::unique_ptr<TextureStackUndo> delta;
    };
    std::future<ProjectionResult> projection;
    std::string projectionVersion;
    Image priorImage;
    std::string priorId, priorView;
    struct Sequence {
        Json id;
        std::vector<Args> strokes;
        uint64_t undoGroup=0;
        size_t next = 0;
        uint32_t part = 0;
        std::string result, version;
        double nextAt = 0.0;
    };
    std::optional<Sequence> sequence;
    double sceneDeadline = 0, nextTrim = 0;
    std::string lastTrimmed;
    std::optional<link::AiLinkCall> queued; // one frame to display the next real operation before executing
    std::string activity;
    bool activityError = false;
    std::string error; // why the listener isn't running
    int commands = 0;  // tool calls run this connection

    void push(Event e) {
        {
            std::lock_guard lock(eventMutex);
            events.push_back(std::move(e));
        }
        wakeMainLoop();
    }

    void send(const std::string& line) {
        std::lock_guard lock(connMutex);
        conn.writeLine(line);
    }

    void run() {
#ifdef __ANDROID__
        const std::string socketPath = listener.endpoint();
        auto nextCheck = std::chrono::steady_clock::now();
#endif
        while (!stop) {
#ifdef __ANDROID__
            // Only the listener owner thread touches its handle. Repair an
            // unlinked socket without dropping a connected client or replaying work.
            if (std::chrono::steady_clock::now() >= nextCheck) {
                nextCheck = std::chrono::steady_clock::now() + std::chrono::seconds(1);
                std::error_code ec;
                if (!std::filesystem::exists(socketPath, ec) && !ec && !stop) {
                    std::string error;
                    auto current = link::aiLinkEndpoint(error);
                    if (current == socketPath && !stop) listener.open(current, error);
                }
            }
            if (!listener.valid()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
                continue;
            }
#endif
            if (!connected) {
                link::AiLinkConn client;
                bool refused = false;
                if (!listener.accept(client, 200, &refused)) continue;
                std::lock_guard lock(connMutex);
                conn = std::move(client);
                connected = true;
                drop = false;
                push({Event::Kind::Connected, {}});
                continue;
            }
            // A second client while one is connected: told so and closed.
            {
                link::AiLinkConn other;
                if (listener.accept(other, 0)) other.writeLine(R"({"error":"SculptForge is already connected to an AI tool"})");
            }
            std::string line;
            int got;
            {
                std::lock_guard lock(connMutex);
                got = drop ? -1 : conn.readLine(line, 50);
                if (got < 0) conn.close();
            }
            if (got > 0) push({Event::Kind::Line, std::move(line)});
            else if (got < 0) {
                connected = false;
                push({Event::Kind::Closed, {}});
            } else {
                std::this_thread::sleep_for(std::chrono::milliseconds(5)); // (lets the main thread write)
            }
        }
    }
};

void App::AiLinkStateDeleter::operator()(AiLinkState* s) const {
    if (!s) return;
    s->stop = true;
    if (s->thread.joinable()) s->thread.join();
    delete s;
}

// ---------------------------------------------------------------------------
// The switch
// ---------------------------------------------------------------------------

void App::setAiLiveControl(bool on) {
    if (ai::localBridgeAvailable()) {
        syncAiLink();
        return;
    }
    if (on && !ai::liveControlAllowed()) {
        status_ = tr("Local AI control is disabled by policy or configuration.");
        return;
    }
    aiSettings_.liveControl = on;
    std::string err;
    if (!uiConfigDeterministic_ && !aiSettingsPath_.empty() && !aiSettings_.save(aiSettingsPath_, err)) status_ = err;
    syncAiLink();
    if (!aiLink_ && on && ai::liveControlAllowed()) return; // (status_ says why)
    status_ = on && aiLink_ ? tr("AI tools can ask to control this window (Preferences > AI)")
                            : tr("AI tools can't control this window");
}

void App::syncAiLink() {
    const bool local = ai::localBridgeAvailable();
    const bool want = ai::liveListenerWanted(local, aiSettings_.liveControl, ai::liveControlAllowed(local));
    if (want == bool(aiLink_)) return;
    if (!want) {
        if (aiLink_ && aiLink_->session) consoleEcho("ai_live", {}, {true, "AI tool disconnected"});
        if (aiLink_ && aiLink_->connected) {
            std::lock_guard lock(aiLink_->connMutex);
            aiLink_->conn.writeLine(R"({"closed":true})"); // (switched off: its client doesn't try to come back)
        }
        aiLink_.reset();
        return;
    }
    static double retryAt = 0;
    if (local && seconds() < retryAt) return;
    std::unique_ptr<AiLinkState, AiLinkStateDeleter> s(new AiLinkState);
    std::string err;
    const std::string endpoint = link::aiLinkEndpoint(err);
    if (endpoint.empty() || !s->listener.open(endpoint, err)) {
        status_ = std::string(tr("Live mode can't start: ")) + err;
        SDL_Log("Live mode: %s", err.c_str());
        if (local) {
            retryAt = seconds() + 1.0;
            redrawIn(1.0);
        } else aiSettings_.liveControl = false;
        return;
    }
    retryAt = 0;
    SDL_Log("Live mode: listening on %s", endpoint.c_str());
    AiLinkState* raw = s.get();
    s->thread = std::thread([raw] { raw->run(); });
    aiLink_ = std::move(s);
}

void App::aiLinkDisconnect(const std::string& why) {
    if (!aiLink_) return;
    aiLink_->resume.reset(); // a link cut on purpose never comes back without the dialog
    if (!aiLink_->connected) return;
    aiLink_->closing = true;
    aiLink_->drop = true;
    {
        std::lock_guard lock(aiLink_->connMutex);
        aiLink_->conn.writeLine(R"({"closed":true})"); // (the client forgets its resume secret)
        aiLink_->conn.shutdown();
    }
    status_ = why;
}

void App::aiLinkRevoke(const std::string& sessionClass) {
    if (!aiLink_ || !aiLink_->sessionAllowed.erase(sessionClass)) return;
    status_ = tr("AI tool asks again before this step");
    consoleEcho("ai_live", {}, {true, "Allow for this session revoked: " + sessionClass});
}

int App::aiLinkSessionAllowedCount() const { return aiLink_ ? int(aiLink_->sessionAllowed.size()) : 0; }

void App::aiLinkPicked(const std::string& path) {
    if (aiLink_ && aiLink_->session) aiLink_->session->policy.addPicked(path);
    aiLinkPickedPaths_.push_back(path);
}

std::string App::aiLinkClient() const {
    return aiLink_ && aiLink_->session ? aiLink_->session->client() : std::string();
}

bool App::aiLinkHasWork() const {
    if (!aiLink_) return false;
    auto& s = *aiLink_;
    if (s.queued || s.running || s.sequence || !s.waiting.empty()) return true;
    std::lock_guard lock(s.eventMutex);
    return !s.events.empty();
}

int App::aiLinkStateValue() const {
    if (!aiLink_) return 0;
    if (!aiLink_->session) return 1;
    if (aiLink_->session->state() == link::AiLinkSession::State::Pairing) return 2;
    return aiLink_->confirm ? 4 : 3;
}

bool App::aiPresentationMode() const {
    return ai::localBridgeAvailable() && aiLink_ && aiLink_->session && !aiLink_->closing && !aiLink_->editorVisible &&
           aiLink_->session->state() == link::AiLinkSession::State::Paired;
}

void App::drawAiLinkPrefs() {
    if (ai::localBridgeAvailable()) {
        ImGui::TextWrapped("%s", !ai::liveControlAllowed()
            ? tr("Local AI control is disabled by policy or configuration.")
            : aiLink_ ? tr("Local ADB control is available. Editor mode keeps the connection open.")
                      : tr("Waiting for local ADB control to start."));
        return;
    }
    if (!ai::aiEnabled()) return;
    if (!ai::liveControlAllowed()) { // the studio's policy says never: the switch stays off and nothing listens
        ImGui::BeginDisabled();
        bool off = false;
        ImGui::Checkbox(tr("Let AI tools control this window##prefs.ai_live"), &off);
        ImGui::EndDisabled();
        ui::ManagedBadge(); // (its own line: the narrow Preferences window would clip it)
        return;
    }
    bool on = aiSettings_.liveControl;
    if (ImGui::Checkbox(tr("Let AI tools control this window##prefs.ai_live"), &on)) setAiLiveControl(on);
    ui::HelpAction(*this, "prefs.ai_live");
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
    ImGui::TextWrapped("%s", tr("An AI tool on this computer can ask to work in this window while you watch. You approve "
                                "it with a 6-digit code. Every step lands in Undo. Files outside the project, scripts and "
                                "the network ask you first. What it sees goes to that tool's AI service. Nothing listens "
                                "on the network. To set up your tool: Help > Connect an AI tool."));
    ImGui::PopStyleColor();
    if (aiLink_ && !aiLink_->error.empty()) ImGui::TextColored(theme::danger, "%s", aiLink_->error.c_str());
}

// ---------------------------------------------------------------------------
// Messages
// ---------------------------------------------------------------------------

void App::pollAiLink() {
    syncAiLink();
    if (!aiLink_) return;
    AiLinkState& s = *aiLink_;
    std::deque<AiLinkState::Event> events;
    {
        std::lock_guard lock(s.eventMutex);
        events.swap(s.events);
    }
    for (auto& e : events) {
        if (e.kind == AiLinkState::Event::Kind::Connected) {
            s.editorVisible = false;
            if (aiPresentationMode()) touchReset();
            s.reviewCamera.reset();
            s.priorImage = {};
            s.priorId.clear();
            s.review.clear();
            s.frames.clear();
            s.neutralTiles.clear();
            s.pickId.clear();
            s.neutralCamera.reset();
            s.reviewedScene.clear();
            s.session = std::make_unique<link::AiLinkSession>(link::makePairingCode(), ai::localBridgeAvailable());
#ifdef __ANDROID__
            if (s.session->authorizedLocal()) {
                const auto folder = std::filesystem::path(dialogs::androidProjectsDir()) / "AI";
                std::error_code ec;
                std::filesystem::create_directories(folder, ec);
                if (ec) { aiLinkDisconnect("Cannot create local AI workspace"); return; }
                s.session->policy.localWorkspace = folder.string();
                if (const char* cache = SDL_GetAndroidCachePath())
                    s.session->policy.localReferenceDir = (std::filesystem::path(cache) / "adb-reference-inbox").string();
            }
#endif
            if (s.resume && seconds() <= s.resume->until) s.session->expectResume(s.resume->secret, s.resume->until);
            else s.resume.reset();
            s.sessionAllowed.clear();
            s.grantedReplaces = 0;
            s.closing = false;
            s.running.reset();
            s.queued.reset();
            s.sequence.reset();
            s.activity.clear();
            s.activityError = false;
            s.session->policy.projectDir = macroProjectDir();
            for (const std::string& p : aiLinkPickedPaths_) s.session->policy.addPicked(p);
            s.waiting.clear();
            s.confirm.reset();
            s.approving = false;
            s.commands = 0;
        } else if (e.kind == AiLinkState::Event::Kind::Closed) {
            if (s.session && s.session->state() == link::AiLinkSession::State::Paired) {
                status_ = tr("AI tool disconnected");
                consoleEcho("ai_live", {}, {true, "AI tool disconnected"});
                if (!s.closing && !s.session->resumeSecret().empty()) // dropped, not cut: its client may come back
                    s.resume = AiLinkState::Resume{s.session->resumeSecret(), seconds() + kResumeSeconds,
                                                   s.session->client(), s.sessionAllowed, s.grantedReplaces};
            }
            if (s.closing) s.resume.reset();
            s.closing = false;
            s.sessionAllowed.clear();
            s.session.reset();
            s.waiting.clear();
            s.confirm.reset();
            s.running.reset();
            s.queued.reset();
            s.sequence.reset();
            s.activity.clear();
            s.activityError = false;
            s.approving = false;
        } else if (s.session) {
            s.waiting.push_back(std::move(e.line));
        }
    }
    if (!s.session || s.closing) return;
    if (s.approving && seconds() - s.approvalSince > kApprovalSeconds) {
        s.send(s.session->deny());
        s.approving = false;
        aiLinkDisconnect(tr("AI connection request timed out"));
        return;
    }
    if (s.projection.valid()) {
        if (commandRunning() || s.projection.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
            redrawIn(.05);
            return;
        }
        // The detached snapshot can finish after disconnect. Never publish it to another session.
        try {
            auto result = s.projection.get();
            if (s.running) {
                auto& r = *s.running;
                s.snapshot(doc_);
                if (s.review.token() != s.projectionVersion || activePartInfoId() != r.part || commandRunning() ||
                    doc_.sculptor.strokeActive() || doc_.undo.revision() != r.revision ||
                    !policyAllowsTool(commands_.find(r.call.name), r.call.name) ||
                    (audit::required() && !audit::writable()))
                    result.status = {false, "Scene changed during projection. Snapshot discarded."};
                if (result.status.ok) {
                    UndoRecord undo;
                    undo.label = "AI: Project reference";
                    // The worker already packed the previous stack against the projected one.
                    // Keep that delta instead of retaining a full atlas for every projection.
                    undo.texture = std::move(result.delta);
                    doc_.undo.push(std::move(undo));
                    doc_.mesh.texture = std::move(result.texture);
                    doc_.mesh.paintToTexture = true;
                    doc_.mesh.facesDirty = true;
                    doc_.modified = true;
                }
                status_ = result.status.message;
                lastCommandOk_ = result.status.ok;
                s.note(doc_, r.call.id, r.call.name, lastCommandOk_,
                       std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - r.start)
                           .count());
            }
        } catch (...) {
            lastCommandOk_ = false;
            status_ = "Projection failed. Check memory and refresh status.";
        }
    }
    if (s.running && !commandRunning()) { // its worker is done: the reply goes out now
        const AiLinkState::Running r = std::move(*s.running);
        s.running.reset();
        CommandResult done{lastCommandOk_, status_};
        if (r.call.name != "texture_views" && r.call.name != "texture_project") takeCommandResult(done);
        if (done.ok) labelAiUndo(r.part, r.undoCount, r.revision);
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - r.start).count();
        auditLive(s.session->client(), r.call.name, r.call.args, done.ok, done.message, int64_t(ms));
        s.activity = activityLabel(r.call);
        s.activityError = !done.ok;
        if (r.call.name == "qremesh" || r.call.name == "uv_auto" || r.call.name == "make_boolean_mesh")
            s.note(doc_, r.call.id, r.call.name, done.ok, ms);
        s.send(link::AiLinkSession::resultReply(r.call.id, done.ok, done.message, s.result(doc_, done.ok, ms)));
        if (aiPresentationMode()) { redrawIn(0.0); return; }
    }
    if (s.session->authorizedLocal() && commandRunning() && !s.running) return; // do not overlap a job surviving a reconnect
    if (s.sequence) {
        auto& seq = *s.sequence;
        if (seconds() < seq.nextAt) { redrawIn(std::max(0.0, seq.nextAt - seconds())); return; }
        s.snapshot(doc_);
        if (seq.version != s.review.token() || activePartInfoId() != seq.part ||
            !policyAllowsTool(commands_.find("stroke"), "stroke") || (audit::required() && !audit::writable())) {
            s.send(link::AiLinkSession::resultReply(seq.id, false, "Sequence stopped: active Part or policy changed"));
            s.sequence.reset();
            s.activityError = true;
            return;
        }
        if (seq.next == seq.strokes.size()) {
            // The last stroke has had its own frame. Capture the updated geometry
            // in the current view, instead of another cloud round trip.
            bool ok = true;
            syncScene();
            Json result = aiLiveTool("viewport_image", Args{{"size", 640.0}}, ok);
            Json note = Json::object();
            note.set("type", "text");
            note.set("text", seq.result);
            result.push(std::move(note));
            s.send(link::AiLinkSession::contentReply(seq.id, std::move(result), !ok, s.result(doc_, ok, 0)));
            s.sequence.reset();
            s.activityError = !ok;
            redrawIn(0.0);
            return;
        }
        const Args& args = seq.strokes[seq.next];
        s.activity = std::string(tr("Sculpting")) + " " + std::to_string(seq.next + 1) + "/" + std::to_string(seq.strokes.size()) + ": " + argString(args, "brush", "Brush");
        const auto start = std::chrono::steady_clock::now();
        const auto before = doc_.undo.undoCount();
        const auto revision = doc_.undo.revision();
        const auto previousSeq = doc_.undo.lastUndo() ? doc_.undo.lastUndo()->seq : 0;
        runCommand("stroke", args);
        labelAiUndo(seq.part, before, revision);
        if (seq.undoGroup && doc_.undo.revision()!=revision && doc_.undo.lastUndo() && doc_.undo.lastUndo()->seq>previousSeq)
            doc_.undo.lastUndo()->batch=seq.undoGroup;
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
        auditLive(s.session->client(), "stroke", args, lastCommandOk_, status_, int64_t(ms));
        s.note(doc_, seq.id, "stroke", lastCommandOk_, ms, lastCommandOk_ ? 1 : 0);
        seq.result += std::to_string(seq.next + 1) + ": " + status_ + " (" + std::to_string(ms) + " ms)\n";
        if (!lastCommandOk_ || commandRunning()) {
            s.send(link::AiLinkSession::resultReply(seq.id, false, "Sequence stopped after " + std::to_string(seq.next) + " completed strokes. " + seq.result));
            s.sequence.reset();
            s.activityError = true;
        } else {
            s.snapshot(doc_);
            seq.version = s.review.token();
            ++seq.next;
            seq.nextAt = seconds() + 0.18; // visible result before the next stroke
        }
        redrawIn(0.0);
        return;
    }
    if (s.session->authorizedLocal() && !s.running && !s.sequence && !commandRunning() &&
        !doc_.sculptor.strokeActive() && !solverBusy() && doc_.partCount() > 1 && seconds() >= s.nextTrim) {
        s.nextTrim = seconds() + 10;
        auto available = availableMemoryBytesCached();
        if (inBackground_ || (available && available < (size_t(1024) << 20))) {
            s.snapshot(doc_);
            if (s.lastTrimmed != s.review.token()) {
                workspace::trimInactive(doc_, {});
                s.lastTrimmed = s.review.token();
            }
        }
    }
    if (s.queued && !s.confirm && !s.running) {
        if (s.sceneDeadline && commandRunning()) { redrawIn(.05); return; }
        if (s.sceneDeadline > seconds()) {
            s.snapshot(doc_);
            if (argString(s.queued->args, "if_version") == s.review.token()) {
                redrawIn(.05);
                return;
            }
        }
        s.sceneDeadline = 0;
        auto call = std::move(*s.queued);
        s.queued.reset();
        aiLinkExecute(call);
        redrawIn(0.0); // draw the edited model before another tool call
        return;
    }
    // One message at a time; none while a dialog waits for the user or a command works on a worker.
    while (!s.waiting.empty() && !s.confirm && !s.running && !s.queued && !s.sequence && s.session && s.session->state() != link::AiLinkSession::State::Closed) {
        const bool wasPairing = s.session->state() == link::AiLinkSession::State::Pairing;
        const bool wasHello = s.session->state() == link::AiLinkSession::State::Hello;
        const std::string line = std::move(s.waiting.front());
        s.waiting.pop_front();
        link::AiLinkSession::Step step = s.session->handle(line, seconds());
        using K = link::AiLinkSession::Step::Kind;
        if (!step.reply.empty() && step.kind != K::Execute && step.kind != K::ListTools) s.send(step.reply);
        if (wasHello && step.kind == K::Resumed) { // the dropped link's client is back: no dialog
            const AiLinkState::Resume r = std::move(*s.resume);
            s.resume.reset();
            s.sessionAllowed = r.allowed;
            s.grantedReplaces = r.grantedReplaces;
            status_ = std::string(tr("AI tool reconnected: ")) + s.session->client();
            consoleEcho("ai_live", {}, {true, "AI tool reconnected: " + s.session->client()});
            auditLive(s.session->client(), "live_reconnect", {}, true, "reconnected (was " + r.client + ")");
        } else if (wasHello && s.session->resumeTried()) { // a wrong or late secret: used up, the dialog as for any new link
            s.resume.reset();
            auditLive(s.session->client(), "live_reconnect", {}, false, "refused: wrong or expired resume secret");
        }
        if ((wasPairing || (wasHello && s.session->authorizedLocal())) && s.session->state() == link::AiLinkSession::State::Paired) { // the right code
            s.resume.reset(); // (a new pairing voids an older link's secret)
            s.approving = false;
            status_ = std::string(tr("AI connected: ")) + s.session->client();
            consoleEcho("ai_live", {}, {true, "AI connected: " + s.session->client()});
        }
        switch (step.kind) {
        case K::None:
        case K::Reply:
        case K::Resumed: break;
        case K::Close:
            aiLinkDisconnect(tr("AI tool disconnected"));
            return;
        case K::ShowApproval:
            s.approving = true;
            s.focusDialog = true;
            s.approvalSince = seconds();
            break;
        case K::ListTools: {
            Json tools = mcpAppToolList(commands_); // (cli/McpAttach.h: the same list `--attach` shows before pairing)
            s.send(link::AiLinkSession::listReply(step.call.id, std::move(tools)));
            break;
        }
        case K::Execute:
        case K::Confirm: {
            const std::string& name = step.call.name;
            s.activity = activityLabel(step.call);
            s.activityError = false;
            const Command* cmd = commands_.find(name);
            if (!cmd && !mcpIsLiveTool(name)) {
                s.activityError = true;
                s.send(link::AiLinkSession::resultReply(step.call.id, false, "Unknown tool: " + name));
                break;
            }
            if (std::string why; !policyAllowsTool(mcpIsLiveTool(name) ? nullptr : cmd, name, &why) ||
                                 (audit::required() && !audit::writable(&why))) {
                s.activityError = true;
                auditLive(s.session->client(), name, step.call.args, false, why);
                s.send(link::AiLinkSession::resultReply(step.call.id, false, why));
                break;
            }
            s.session->policy.projectDir = macroProjectDir();
            if (s.session->authorizedLocal()) {
                s.session->policy.projectDir = s.session->policy.localWorkspace;
                for (auto& [key, value] : step.call.args) {
                    if (key != "path" && !(name == "reference_pair" && (key == "front" || key == "side"))) continue;
                    if (auto* p = std::get_if<std::string>(&value); p && !p->empty() && std::filesystem::path(*p).is_relative())
                        *p = (std::filesystem::path(s.session->policy.localWorkspace) / *p).string();
                }
            }
            link::AiDecision d = s.session->policy.classify(mcpIsLiveTool(name) ? nullptr : cmd, name, step.call.args);
            // A new scene clears the history: unsaved work couldn't be undone back.
            if (d.verdict == link::AiVerdict::Allow && doc_.dirty() && replacesScene(name))
                d = link::confirmBecause(link::kAskReplacesScene);
            const link::AiSessionClass* cls = link::sessionClassOf(d);
            bool keptScene = false;
            if (cls && s.sessionAllowed.count(cls->id)) { // the user allowed this kind of step for this link
                // A new scene clears the history: the old one is kept first (no copy, no step: it asks as usual).
                const bool scene = std::string(cls->id) == "replace_scene";
                keptScene = scene && s.grantedReplaces < kGrantedSceneReplaces && aiKeepReplacedScene();
                if (keptScene) ++s.grantedReplaces;
                if (keptScene || !scene) d = {};
            }
            if (s.session->authorizedLocal() && d.verdict == link::AiVerdict::Confirm) {
                if (d.format && std::string(d.format) == link::kAskReplacesScene && aiKeepReplacedScene()) {
                    keptScene = true;
                    d = {};
                } else {
                    d = {link::AiVerdict::Deny, "Local AI does not prompt: " + d.reason};
                }
            }
            if (d.verdict == link::AiVerdict::Deny) {
                s.activityError = true;
                auditLive(s.session->client(), name, step.call.args, false, d.reason);
                s.send(link::AiLinkSession::resultReply(step.call.id, false, d.reason));
            } else if (d.verdict == link::AiVerdict::Confirm) {
                // The dialog and the status line in the interface language; the tool only ever gets English.
                std::string shown = d.format ? tr(d.format) : d.reason;
                if (const size_t at = shown.find("%s"); d.format && at != std::string::npos) shown.replace(at, 2, d.subject);
                s.confirm = AiLinkState::Pending{std::move(step.call), shown, cls ? cls->id : ""};
                s.focusDialog = true;
                status_ = std::string(tr("Your AI tool asks: ")) + shown;
            } else {
                aiLinkQueue(step.call);
                if (keptScene) {
                    status_ = tr("Previous scene kept (File menu)");
                    statusWholeFor_ = status_;
                    consoleEcho("ai_live", {}, {true, "Previous scene kept: " + aiReplacedPath()});
                }
            }
            break;
        }
        }
    }
}

void App::aiLinkQueue(const link::AiLinkCall& call) {
    aiLink_->sceneDeadline = 0;
    if (call.name == "viewport_multiview" && aiLink_->session->authorizedLocal() &&
        call.args.contains("if_version") && !call.args.contains("recent") && !call.args.contains("framing")) {
        double wait = argNumber(call.args, "wait_ms", 0);
        if (wait > 0 && wait <= 5000) aiLink_->sceneDeadline = seconds() + wait * .001;
    }
    if (!aiPresentationMode() && !aiLink_->sceneDeadline) { aiLinkExecute(call); return; }
    aiLink_->activity = activityLabel(call);
    aiLink_->activityError = false;
    aiLink_->queued = call;
    redrawIn(0.0); // show the operation before a synchronous native edit can block drawing
}

void App::aiLinkExecute(const link::AiLinkCall& call) {
    AiLinkState& s = *aiLink_;
    ++s.commands;
    s.activity = activityLabel(call);
    s.activityError = false;
    const auto start = std::chrono::steady_clock::now();
    const auto elapsedMs = [&] {
        return int64_t(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count());
    };
    s.snapshot(doc_);
    auto deny = [&](const std::string& why) {
        s.activityError = true;
        s.send(link::AiLinkSession::resultReply(call.id, false, why, s.result(doc_, false, elapsedMs())));
    };
    bool strict = doc_.projectSettings["sculptPlan"]["strict"].asBool();
    const bool read = call.name == "surface_contact" || call.name == "reference_compare" ||
                      call.name == "sculpt_context" || call.name == "viewport_multiview" || call.name == "frame_pick" ||
                      call.name == "surface_pick" || call.name == "sculpt_sections" || call.name == "mesh_check" ||
                      call.name == "asset_check" || call.name == "uv_sheet" || call.name == "uv_info" ||
                      call.name == "skeleton_info" || call.name == "scene_overview" || call.name == "sculpt_checkpoint";
    if ((!call.expectedVersion.empty() && call.expectedVersion != s.review.token()) ||
        (strict && !read && call.name != "project_timelapse" && call.expectedVersion.empty())) {
        deny("stale_version: refresh sculpt_status and review before editing");
        return;
    }
    if ((call.name == "sculpt_branch" || call.name == "sculpt_handles" || call.name == "sculpt_pin" ||
         call.name == "surface_pattern" || call.name == "surface_fit" || call.name == "texture_views" ||
         call.name == "part_detach" || call.name == "part_bisect" || call.name == "part_join_copy" ||
         call.name == "mane_guide" || call.name == "sculpt_landmark" || call.name == "sculpt_merge_copy" ||
         call.name == "sculpt_relief" || call.name == "sculpt_move" || call.name == "sculpt_lid") &&
        (call.expectedVersion.empty() || !call.expectedPartId)) {
        deny("Supply expected_version and expected_part_id from sculpt_status");
        return;
    }
    if (strict && !read) {
        const auto& c = doc_.projectSettings["sculptCards"][std::to_string(activePartInfoId())];
        double depth = c["depth_limit"].asNumber();
        if ((call.name == "sculpt_move" || call.name == "sculpt_relief") && depth > 0 && argNumber(call.args, "depth", 0) > depth) {
            deny("Move exceeds Part depth_limit");
            return;
        }
        static const std::set<std::string> destructive{"remesh",
                                                       "qremesh",
                                                       "subdivide",
                                                       "part_bisect",
                                                       "part_detach",
                                                       "part_delete",
                                                       "mesh_fix",
                                                       "part_boolean",
                                                       "part_merge_down",
                                                       "part_merge_visible",
                                                       "sculpt_merge_copy",
                                                       "make_boolean_mesh",
                                                       "part_join_copy"};
        if (destructive.count(call.name)) {
            bool assembly =
                call.name.starts_with("part_") || call.name == "sculpt_merge_copy" || call.name == "make_boolean_mesh";
            for (const auto& p : doc_.parts) {
                if (p.id != activePartInfoId() && !assembly) continue;
                if (doc_.projectSettings["sculptCards"][std::to_string(p.id)]["protect"].asBool()) {
                    if (call.name == "part_join_copy" || call.name == "sculpt_merge_copy") {
                        std::istringstream ids(argString(call.args, "ids"));
                        uint32_t id;
                        bool found = false;
                        while (ids >> id)
                            if (id == p.id) found = true;
                        if (!found) continue;
                    } else if (p.id != activePartInfoId() && call.name != "part_merge_visible" &&
                               call.name != "make_boolean_mesh" && call.name != "part_merge_down" &&
                               call.name != "part_delete")
                        continue;
                    deny("Protected Part " + std::to_string(p.id) +
                         ". Inspect sculpt_card and explicitly remove protection first.");
                    return;
                }
            }
        }
    }
    if (strict && doc_.projectSettings["sculptPlan"]["profile"].asString() == "photo") {
        int stage = int(doc_.projectSettings["sculptPlan"]["stage"].asNumber());
        const auto& tool = call.name;
        if ((stage < 5 && (tool == "sculpt_merge_copy" || tool == "part_join_copy" || tool == "make_boolean_mesh")) ||
            (stage < 6 && (tool == "subdivide" || tool == "qremesh" || tool == "remesh")) ||
            (stage < 7 && (tool == "detail_pass" || tool == "surface_pattern" || tool == "vdm_stamp")) ||
            (stage < 8 && ((tool.starts_with("texture_") && tool != "texture_reference_image") ||
                           tool == "paint_fill" || tool == "paint_material")) ||
            (stage < 10 && tool.starts_with("export_"))) {
            deny("Premature operation for photo workflow. Inspect the current stage and resolve discrepancies first.");
            return;
        }
    }
    if (!read && s.session->authorizedLocal()) {
        if (call.name == "qremesh" || call.name == "remesh" || call.name == "decimate") {
            if (call.expectedVersion.empty() || !call.expectedPartId || !workspace::matchingSource(doc_)) {
                deny("Retopology can lose detail. Use sculpt_branch first, then supply the new version and part ID. "
                     "Keep the independent matching source hidden.");
                return;
            }
        }
        if (call.name == "part_delete") {
            double index = call.args.contains("name") ? doc_.findPart(argString(call.args, "name"))
                                                      : argNumber(call.args, "index", doc_.activePart);
            if (!(index >= 0 && index < doc_.partCount() && index == std::floor(index))) {
                deny("Invalid part for deletion.");
                return;
            }
            auto target = doc_.parts[size_t(index)].id;
            for (const auto& p : doc_.parts)
                if (doc_.projectSettings["sculptCards"][std::to_string(p.id)]["source_id"].asNumber() == target) {
                    deny("This Part is the retained source of a working copy.");
                    return;
                }
        }
        size_t need = commandMemoryNeed(doc_.mesh, call.name, call.args);
        if (call.name == "part_detach" || call.name == "part_bisect") need = doc_.mesh.memoryBytes() * 4;
        if (call.name == "sculpt_move" || call.name == "sculpt_relief") need = doc_.mesh.memoryBytes() * 2;
        if (call.name == "sculpt_merge_copy" || call.name == "part_join_copy")
            for (int i = 0; i < doc_.partCount(); i++)
                if (doc_.parts[i].visible) need += doc_.partMesh(i).memoryBytes() * 2;
        if (need && !checkMemory(need).enough) {
            deny("Insufficient memory. Save a recovery project and reduce working set.");
            return;
        }
    }
    if (s.review.trial && !read && call.name != "sculpt_trial") {
        auto& trial = *s.review.trial;
        if (trial.base != s.review.token() ||
            (call.name != "stroke" && call.name != "transform" && call.name != "sculpt_move" &&
             call.name != "sculpt_handles" && call.name != "surface_fit" && call.name != "surface_pattern")) {
            deny("Only one stroke, transform, sculpt_move, sculpt_handles, surface_fit or surface_pattern per trial. "
                 "Resolve trial first.");
            return;
        }
    }
    if (call.expectedPartId && call.expectedPartId != doc_.activePartInfo().id) {
        s.activityError = true;
        s.send(link::AiLinkSession::resultReply(call.id, false, "Active Part changed. Refresh sculpt_context."));
        return;
    }
    if (call.name == "stroke_sequence") {
        auto reject = [&](const std::string& reason) {
            s.activityError = true;
            s.send(link::AiLinkSession::resultReply(call.id, false, reason));
        };
        if (!s.session->authorizedLocal() || !policyAllowsTool(commands_.find("stroke"), "stroke")) {
            reject("Stroke sequence requires authorized local AI Live and sculpt permission");
            return;
        }
        Json list;
        std::string err;
        const Command* cmd = commands_.find("stroke");
        if (!cmd || !Json::parseStrict(argString(call.args, "strokes"), list, err) || !list.isArray() ||
            list.size() < 1 || list.size() > 100) {
            reject("Expected 1..100 native stroke argument objects");
            return;
        }
        AiLinkState::Sequence seq;
        seq.id = call.id;
        seq.version = s.review.token();
        seq.part = activePartInfoId();
        if (argBool(call.args,"group_undo",false)) seq.undoGroup=nextUndoSeq();
        for (const Json& item : list.items()) {
            Args args;
            if (!item.isObject() || !link::jsonToArgs(item, args)) { reject("Invalid stroke object"); return; }
            for (const auto& [key, value] : item.members()) {
                const auto spec = std::find_if(cmd->params.begin(), cmd->params.end(), [&](const ParamSpec& p) { return p.name == key; });
                if (spec == cmd->params.end() ||
                    (spec->type == ParamSpec::Type::String && !value.isString()) ||
                    (spec->type == ParamSpec::Type::Bool && !value.isBool()) ||
                    (spec->type == ParamSpec::Type::Number && (!value.isNumber() || !std::isfinite(value.asNumber())))) {
                    reject("Unknown or invalid stroke parameter: " + key); return;
                }
            }
            std::vector<glm::vec3> points;
            if (!parsePathPoints(argString(args, "points"), points, err) || points.size() > 128) { reject("Expected 1..128 stroke points"); return; }
            if (!args.contains("brush") || !args.contains("radius") || !(argNumber(args, "radius", 0) > 0.0)) {
                reject("Each stroke needs explicit brush and positive radius"); return;
            }
            seq.strokes.push_back(std::move(args));
        }
        s.sequence = std::move(seq);
        s.activity = std::string(tr("Sculpting")) + " 1/" + std::to_string(s.sequence->strokes.size());
        redrawIn(0.0);
        return;
    }
    if (mcpIsLiveTool(call.name)) {
        bool ok = true;
        Json content = aiLiveTool(call.name, call.args, ok);
        s.activityError = !ok;
        if (call.name == "sculpt_trial")
            s.note(doc_, call.id, call.name + "." + argString(call.args, "action"), ok, elapsedMs());
        auditLive(s.session->client(), call.name, call.args, ok, ok ? "" : "failed", elapsedMs()); // (never the image)
        s.send(link::AiLinkSession::contentReply(call.id, std::move(content), !ok, s.result(doc_, ok, elapsedMs())));
        return;
    }
    // As if typed in the console; the steps it adds to the history say who made them.
    const uint32_t part = activePartInfoId();
    const size_t before = doc_.undo.undoCount();
    const uint64_t revision = doc_.undo.revision();
    Args effective = call.args;
    if (call.name == "sculpt_pin" && !argBool(effective, "remove", false)) {
        if (s.pickId.empty() || argString(effective, "pick_id") != s.pickId) {
            deny("Pick the active surface first");
            return;
        }
        effective["center"] = s.pickPoint;
        effective["triangle"] = s.pickTriangle;
    }
    if (call.name == "sculpt_move" && (strict || effective.contains("pick_id"))) {
        if (s.pickId.empty() || argString(effective, "pick_id") != s.pickId) {
            deny("Use frame_pick on a visible active surface first");
            return;
        }
        effective["center"] = s.pickPoint;
        effective["normal"] = s.pickNormal;
    }
    if (s.session->authorizedLocal() && (call.name == "texture_views" || call.name == "texture_project")) {
        size_t copyBytes = doc_.mesh.texture
                               ? textureColourBytes(std::max(doc_.mesh.texture->width, doc_.mesh.texture->height),
                                                    int(doc_.mesh.texture->layers.size()) + 3)
                               : 0;
        if (!doc_.mesh.hasUvs() || !checkMemory(doc_.mesh.memoryBytes() * 2 + 2 * copyBytes + (192u << 20)).enough) {
            deny("Projection requires UVs and room for an isolated mesh snapshot");
            return;
        }
        try {
            auto work = std::make_unique<Document>();
            work->mesh = doc_.mesh;
            if (doc_.mesh.texture) work->mesh.texture = cloneTexture(*doc_.mesh.texture);
            work->bvhDirty = true;
            work->activePartInfo().transform = doc_.activePartInfo().transform;
            work->activePartInfo().visible = doc_.activePartInfo().visible;
            work->references = doc_.references;
            s.projectionVersion = s.review.token();
            s.running = AiLinkState::Running{call, part, before, revision, start};
            s.projection = std::async(std::launch::async, [work = std::move(work), effective]() mutable {
                auto result = runProjectionSnapshot(*work, effective);
                auto* step = work->undo.lastUndo();
                if (result.ok && (!step || !step->texture || !step->texture->committed))
                    result = {false, "Projection did not produce a texture undo record"};
                return AiLinkState::ProjectionResult{result, work->mesh.texture,
                                                     result.ok ? std::move(step->texture) : nullptr};
            });
            redrawIn(.05);
        } catch (...) {
            s.running.reset();
            deny("Cannot start isolated projection");
        }
        return;
    }
    runCommand(call.name, effective);
    if (lastCommandOk_ && call.name == "sculpt_context") {
        Json context;
        std::string error;
        if (Json::parseStrict(status_, context, error) && context.isObject()) {
            context.set("background", inBackground_);
            if (recoveryHeld_ || recoveryOpenRequested_ || offerRestore_ || recoveryCardUp_)
                context.set("recovery_deferred", true);
            context.set("review", s.snapshot(doc_));
            if (!s.lastReviewedParts.empty()) {
                auto current = s.partStamps(doc_);
                Json changed = Json::array();
                for (auto& [id, stamp] : current)
                    if (!s.lastReviewedParts.count(id) || s.lastReviewedParts.at(id) != stamp) changed.push(double(id));
                for (auto& [id, stamp] : s.lastReviewedParts)
                    if (!current.count(id)) changed.push(double(id));
                context.set("changed_since_review", changed);
            }
            auto card = doc_.projectSettings["sculptCards"][std::to_string(activePartInfoId())];
            if (card.isObject() && card["name"].asString() == doc_.activePartInfo().name) {
                if (card.has("landmarks"))
                    card.set("needs_review", card["calibration"].asString() != review::calibration(doc_));
                Json points = Json::array();
                for (auto p : card["points"].items()) {
                    p.set("needs_review", p["calibration"].asString() != review::calibration(doc_));
                    p.set("calibration", Json());
                    points.push(p);
                }
                card.set("points", points);
                context.set("card", card);
            }
            context.set("units", "scene, Y up, front +Z");
            Json tips = Json::array();
            auto stage = doc_.projectSettings["sculptPlan"]["stage"].asNumber();
            if (s.review.trial) {
                tips.push("viewport_multiview");
                tips.push("sculpt_trial");
            } else if (!doc_.activePartInfo().visible) {
                tips.push("part_visibility");
                tips.push("part_select");
            } else if (!stage) {
                tips.push("sculpt_brief");
                tips.push("sculpt_stage");
            } else if (stage == 1) {
                tips.push(doc_.references.empty() ? "reference_add" : "reference_compare");
                tips.push("reference_calibrate");
            } else if (stage < 6) {
                tips.push("frame_pick");
                tips.push("sculpt_pin");
                tips.push("sculpt_handles");
                tips.push("mask_region");
            } else if (stage == 6) {
                tips.push("mesh_check");
                tips.push("part_duplicate");
                tips.push("qremesh");
            } else if (stage == 7) {
                tips.push("surface_pattern");
                tips.push("stroke_sequence");
            } else if (stage == 8) {
                tips.push(doc_.mesh.hasUvs() ? "texture_views" : "uv_auto");
                if (doc_.mesh.hasUvs()) tips.push("texture_reproject");
                tips.push("uv_sheet");
            } else if (stage == 9) {
                tips.push("skeleton_info");
                tips.push("skeleton_transfer");
                tips.push("skeleton_driver");
                tips.push("skeleton_smooth");
                tips.push("sculpt_sections");
                tips.push("skeleton_clip");
            } else {
                tips.push("asset_check");
                tips.push("save_project");
            }
            if (doc_.projectSettings["sculptPlan"]["profile"].asString() == "photo" || !stage || s.review.trial)
                context.set("suggested", tips);
            context.set("next", s.review.trial        ? "sculpt_review, sculpt_trial"
                                : s.review.complete() ? "sculpt_stage, sculpt_help"
                                                      : "sculpt_review, frame_pick, sculpt_help");
            context.set("history", doc_.projectSettings["sculptHistory"]);
            const auto& log = doc_.projectSettings["sculptLog"];
            if (log.size()) {
                context.set("last_operation", log[log.size() - 1]);
                Json recent = Json::array();
                for (size_t i = log.size() > 6 ? log.size() - 6 : 0; i < log.size(); ++i) {
                    Json item = Json::object();
                    for (auto field : {"tool", "ok", "part_id", "strokes", "ms"})
                        item.set(field, log[i][field]);
                    recent.push(item);
                }
                context.set("recent", recent);
            }
            status_ = context.dump();
        }
    }
    if (lastCommandOk_ && commandRunning()) {
        s.running = AiLinkState::Running{call, part, before, revision, start};
        return;
    }
    s.activityError = !lastCommandOk_;
    labelAiUndo(part, before, revision);
    auditLive(s.session->client(), call.name, call.args, lastCommandOk_, status_, elapsedMs());
    if (!read && (doc_.undo.revision() != revision || activePartInfoId() != part) && s.review.epoch == doc_.liveEpoch)
        s.note(doc_, call.id, call.name, lastCommandOk_, elapsedMs(), call.name == "stroke" && lastCommandOk_ ? 1 : 0);
    s.snapshot(doc_);
    if (s.review.trial && !read) {
        auto& trial = *s.review.trial;
        trial.after = s.review.token();
        if (trial.base != trial.after && film::recording.id == doc_.projectSettings["filmId"].asString())
            film::recording.provisional = trial.id;
    }
    s.send(link::AiLinkSession::resultReply(call.id, lastCommandOk_, status_,
                                            s.result(doc_, lastCommandOk_, elapsedMs())));
}

uint32_t App::activePartInfoId() const { return doc_.activePartInfo().id; }

void App::labelAiUndo(uint32_t part, size_t before, uint64_t revision) {
    if (doc_.undo.revision() == revision || !doc_.undo.canUndo()) return;
    // New steps on the same Part: every one of them; on another Part (a new Part made active): its last one.
    const size_t added = doc_.activePartInfo().id == part && doc_.undo.undoCount() > before ? doc_.undo.undoCount() - before : 1;
    for (size_t k = 0; k < added; ++k) {
        UndoRecord* r = k == 0 ? doc_.undo.lastUndo() : nullptr;
        if (k > 0) r = const_cast<UndoRecord*>(doc_.undo.undoStep(k));
        if (r && r->label.rfind("AI: ", 0) != 0) r->label = "AI: " + r->label;
    }
}

// ---------------------------------------------------------------------------
// The live-window tools
// ---------------------------------------------------------------------------

static const struct { const char* name; float yaw, pitch;
} kLiveViews[] = {{"front", 0, 0},    {"back", 180, 0},   {"right", 90, 0},           {"left", -90, 0},
                  {"top", 0, -89},    {"bottom", 0, 89},  {"three_quarter", 35, -15}, {"left30", -30, 0},
                  {"right30", 30, 0}, {"left45", -45, 0}, {"right45", 45, 0},         {"left60", -60, 0},
                  {"right60", 60, 0}};

bool App::aiApplyView(const Args& args, std::string& error) {
    const std::string preset = argString(args, "preset");
    if (!preset.empty()) {
        bool found = false;
        for (const auto& p : kLiveViews)
            if (preset == p.name) {
                camera_.yaw = glm::radians(p.yaw);
                camera_.pitch = glm::radians(p.pitch);
                camera_.roll = 0.0f;
                found = true;
            }
        if (!found) {
            error = "preset must be front, back, left, right, top, bottom or three_quarter";
            return false;
        }
    }
    if (args.contains("yaw")) camera_.yaw = glm::radians(float(argNumber(args, "yaw", 0.0))), camera_.roll = 0.0f;
    if (args.contains("elevation"))
        camera_.pitch = -glm::radians(std::clamp(float(argNumber(args, "elevation", 0.0)), -89.0f, 89.0f)), camera_.roll = 0.0f;
    if (args.contains("ortho")) camera_.ortho = argBool(args, "ortho", false), autoOrtho_ = false;
    const std::string frame = argString(args, "frame");
    if (frame == "all") frameView(sceneBounds());
    else if (frame == "active") frameView(doc_.mesh.bounds());
    else if (!frame.empty()) {
        const int i = doc_.findPart(frame);
        if (i < 0) {
            error = "No Part \"" + frame + "\" (see scene_overview)";
            return false;
        }
        frameView(doc_.partMesh(i).bounds());
    }
    if (args.contains("zoom")) {
        const float z = float(argNumber(args, "zoom", 1.0));
        if (!(z > 0.05f && z < 20.0f)) {
            error = "zoom must be between 0.05 and 20";
            return false;
        }
        camera_.distance /= z;
    }
    return true;
}

bool App::aiRenderView(const Camera& cam, int width, int height, Image& img, std::string& error, const RenderSettings* as) {
    img.width = width;
    img.height = height;
    RenderSettings settings = renderSettings_;
    settings.dimInactive = false;
    settings.showMask = true; // (the agent sees the mask it painted)
    settings.resolutionScale = 1.0f;
    if (as) {
        settings = *as;
        settings.resolutionScale = 1.0f;
    }
    constexpr GLenum kFramebufferBinding = 0x8CA6, kViewport = 0x0BA2;
    GLint fbo = 0, viewport[4] = {};
    gl::GetIntegerv(kFramebufferBinding, &fbo);
    gl::GetIntegerv(kViewport, viewport);
    const bool ok = renderer_.renderToImage(cam, width, height, settings, img.rgba, error);
    gl::BindFramebuffer(GL_FRAMEBUFFER, GLuint(fbo));
    gl::Viewport(viewport[0], viewport[1], viewport[2], viewport[3]);
    return ok;
}

Json App::aiLiveTool(const std::string& name, const Args& args, bool& ok, Image* capture) {
    Json content = Json::array();
    auto text = [&](const std::string& t) {
        Json j = Json::object();
        j.set("type", "text");
        j.set("text", t);
        content.push(std::move(j));
    };
    auto image = [&](const Image& img) {
        std::vector<uint8_t> png;
        if (!img.encodePng(png)) return false;
        Json j = Json::object();
        j.set("type", "image");
        j.set("data", link::base64Encode(png.data(), png.size()));
        j.set("mimeType", "image/png");
        content.push(std::move(j));
        return true;
    };
    auto fail = [&](const std::string& e) {
        ok = false;
        text(e);
        return content;
    };
    ok = true;
    std::string err;
    const auto viewText = [this] {
        return "Camera: yaw " + degrees(camera_.yaw) + ", elevation " + degrees(-camera_.pitch) +
               (camera_.ortho ? ", orthographic" : ", perspective") + "; active Part: " + doc_.activePartInfo().name;
    };

    if (name == "view_set" || name == "viewport_image") {
        if (!aiApplyView(args, err)) return fail(err);
        if (name == "view_set") {
            text(viewText());
            return content;
        }
        const CanvasRect c = canvasRect();
        const float aspect = c.h > 1.0f ? c.w / c.h : 1.0f;
        const int longSide = std::clamp(int(argNumber(args, "size", 768)), 256, 1536);
        const int w = aspect >= 1.0f ? longSide : std::max(1, int(std::lround(longSide * aspect)));
        const int h = aspect >= 1.0f ? std::max(1, int(std::lround(longSide / aspect))) : longSide;
        Camera cam = camera_;
        cam.aspect = float(w) / float(h);
        Image img;
        if (!aiRenderView(cam, w, h, img, err) || !image(img)) return fail("Can't render the view: " + err);
        text(viewText() + " (" + std::to_string(w) + "x" + std::to_string(h) + ")");
        return content;
    }

    if (name == "reference_compare" && args.contains("indices") && !capture) {
        std::istringstream input(argString(args, "indices"));
        std::vector<int> indices;
        int index;
        while (input >> std::ws && !input.eof()) {
            if (!(input >> index) || index < 0 || size_t(index) >= doc_.references.size() || indices.size() >= 3)
                return fail("Choose 1..3 references");
            indices.push_back(index);
        }
        double size = argNumber(args, "size", 256), focus = argNumber(args, "focus", -1);
        if (indices.empty() || !(size >= 128 && size <= 384 && size == std::floor(size)) ||
            !(focus == -1 || (focus >= 0 && focus < indices.size() && focus == std::floor(focus))))
            return fail("Use size 128..384 and optional zero-based focus row");
        if (focus >= 0) indices.push_back(indices[int(focus)]);
        std::vector<Image> rows;
        Json meta = Json::array();
        int width = 0, height = 0;
        for (size_t k = 0; k < indices.size(); k++) {
            Args row = args;
            row.erase("indices");
            row.erase("focus");
            row["visual"] = true;
            row["index"] = double(indices[k]);
            row["size"] = size;
            if (focus >= 0 && k + 1 < indices.size()) row["zoom"] = 1.;
            Image tile;
            bool valid = false;
            auto result = aiLiveTool(name, row, valid, &tile);
            if (!valid || tile.empty()) {
                ok = false;
                return result;
            }
            Json item;
            std::string error;
            if (!Json::parseStrict(result[0]["text"].asString(), item, error)) return fail("Invalid comparison row");
            item.set("y", height);
            item.set("width", tile.width);
            item.set("height", tile.height);
            meta.push(item);
            width = std::max(width, tile.width);
            height += tile.height;
            rows.push_back(std::move(tile));
        }
        Image board;
        board.width = width;
        board.height = height;
        board.rgba.assign(4 * width * height, 235);
        int y = 0;
        for (const auto& tile : rows)
            for (int j = 0; j < tile.height; j++, y++)
                std::copy_n(tile.rgba.data() + 4 * j * tile.width, 4 * tile.width, board.rgba.data() + 4 * y * width);
        if (!image(board)) return fail("Cannot encode workspace");
        Json result = Json::object();
        result.set("rows", meta);
        result.set("version", aiLink_->review.token());
        text(result.dump());
        return content;
    }
    if (name == "surface_pick" || name == "reference_compare" || name == "stroke_reference") {
        const double index = argNumber(args, "index", 0);
        if (!std::isfinite(index) || index < 0 || index >= double(doc_.references.size()) || std::floor(index) != index)
            return fail("Reference index does not exist; add a scene reference first");
        const ReferenceImage& ref = doc_.references[size_t(index)];
        if (ref.mode != ReferenceMode::Scene || !ref.image || ref.image->empty() ||
            ref.sceneHeight <= 0.0f || ref.stretch <= 0.0f)
            return fail("Reference must be a loaded, calibrated scene plane");
        const Mesh& mesh = doc_.mesh;
        if (!mesh.triangleCount()) return fail("Active Part has no surface");
        doc_.syncBvh();
        const AABB bounds = mesh.bounds();
        if (!bounds.valid()) return fail("Invalid active Part bounds");
        const float diagonal = glm::length(bounds.extent());
        if (!std::isfinite(diagonal) || diagonal <= 0.0f) return fail("Degenerate active Part");
        glm::vec3 uAxis, vAxis, normal;
        ref.axes(uAxis, vAxis, normal);
        const glm::vec3 lens = ref.origin + normal * ref.cameraDistance;
        const glm::mat4 transform = doc_.activePartInfo().transform;
        const glm::mat4 inverse = glm::inverse(transform);
        glm::vec3 direction = glm::mat3(inverse) * -normal;
        const float directionLength = glm::length(direction);
        if (!std::isfinite(directionLength) || directionLength <= 1e-8f) return fail("Invalid Part transform");
        direction /= directionLength;
        auto worldAt = [&](float u, float v) {
            if (ref.flipX) u = 1.0f - u;
            if (ref.flipY) v = 1.0f - v;
            return ref.origin + uAxis * ((u - 0.5f) * ref.sceneHeight * ref.aspect() * ref.stretch) +
                   vAxis * ((v - 0.5f) * ref.sceneHeight);
        };
        auto rayAt = [&](float u, float v, RayHit& hit) {
            const glm::vec3 p = glm::vec3(inverse * glm::vec4(worldAt(u, v), 1));
            const glm::vec3 origin = p - direction * (glm::dot(p - bounds.center(), direction) + 2 * diagonal);
            if (ref.cameraDistance > 0) {
                glm::vec3 start(inverse * glm::vec4(lens, 1));
                return doc_.bvh.raycast(mesh, start, glm::normalize(p - start), hit);
            }
            return doc_.bvh.raycast(mesh, origin, direction, hit);
        };
        if (name == "surface_pick") {
            std::stringstream input(argString(args, "points"));
            std::string token;
            Json hits = Json::array();
            int count = 0;
            auto xyz = [](glm::vec3 v) {
                Json a = Json::array();
                for (int i = 0; i < 3; ++i) a.push(double(v[i]));
                return a;
            };
            while (input >> token) {
                float u, v;
                char trailing;
                if (++count > 64 || std::sscanf(token.c_str(), "%f,%f%c", &u, &v, &trailing) != 2 ||
                    !(u >= 0 && u <= 1 && v >= 0 && v <= 1))
                    return fail("Expected 1..64 normalized u,v samples");
                RayHit hit;
                if (!rayAt(u, v, hit)) {
                    hits.push(Json());
                    continue;
                }
                Json sample = Json::object();
                sample.set("position", xyz(glm::vec3(transform * glm::vec4(hit.position, 1))));
                sample.set("normal", xyz(glm::normalize(glm::transpose(glm::mat3(inverse)) * hit.normal)));
                sample.set("triangle", double(hit.triangle));
                hits.push(std::move(sample));
            }
            if (!count) return fail("Missing u,v samples");
            text(hits.dump());
            return content;
        }
        if (name == "reference_compare") {
            const bool all = argBool(args, "all", true);
            struct PartRay {
                const Mesh* mesh;
                const BVH* bvh;
                glm::mat4 world, inverse;
                glm::vec3 dir;
            };
            std::vector<PartRay> parts;
            const AABB scene = sceneBounds();
            if (all) {
                if (!scene.valid()) return fail("No visible geometry");
                for (int i = 0; i < int(doc_.parts.size()); ++i) {
                    const auto& part = doc_.parts[size_t(i)];
                    const Mesh& pm = doc_.partMesh(i);
                    if (!part.visible || !pm.triangleCount()) continue;
                    const glm::mat4 inv = glm::inverse(part.transform);
                    const glm::vec3 d = glm::mat3(inv) * -normal;
                    if (glm::length(d) <= 1e-8f) continue;
                    parts.push_back({&pm, &doc_.partBvh(i), part.transform, inv, glm::normalize(d)});
                }
                if (parts.empty()) return fail("No visible mesh Parts");
            }
            auto compareRay = [&](float u, float v, RayHit& hit) {
                if (!all) return rayAt(u, v, hit);
                const glm::vec3 p = worldAt(u, v);
                const glm::vec3 dir = ref.cameraDistance > 0 ? glm::normalize(p - lens) : -normal;
                const glm::vec3 origin =
                    ref.cameraDistance > 0
                        ? lens
                        : p - dir * (glm::dot(p - scene.center(), dir) + 2 * glm::length(scene.extent()));
                float nearest = std::numeric_limits<float>::infinity();
                for (const auto& part : parts) {
                    RayHit h;
                    const glm::vec3 local = glm::vec3(part.inverse * glm::vec4(origin, 1));
                    if (!part.bvh->raycast(
                            *part.mesh, local,
                            ref.cameraDistance > 0 ? glm::normalize(glm::mat3(part.inverse) * dir) : part.dir, h))
                        continue;
                    const glm::vec3 world = glm::vec3(part.world * glm::vec4(h.position, 1));
                    const float distance = glm::dot(world - origin, dir);
                    if (distance < 0 || distance >= nearest) continue;
                    nearest = distance;
                    hit = h;
                    hit.normal = glm::normalize(glm::transpose(glm::mat3(part.inverse)) * h.normal);
                }
                return std::isfinite(nearest);
            };
            const Image& target = *ref.image;
            const bool silhouette = argBool(args, "silhouette", false);
            const bool visual = doc_.projectSettings["sculptPlan"]["strict"].asBool() || argBool(args, "visual", true);
            if (!visual && !target.hasTransparency()) return fail("Use visual=true with opaque images");
            const double zoom = argNumber(args, "zoom", 1), cx = argNumber(args, "u", .5),
                         cy = argNumber(args, "v", .5);
            const double mix = argNumber(args, "opacity", .5);
            if (!(zoom >= 1 && zoom <= 16 && cx >= 0 && cx <= 1 && cy >= 0 && cy <= 1 && mix >= 0 && mix <= 1))
                return fail("Use zoom 1..16 and normalized u, v, opacity");
            const double span = 1 / zoom;
            const double x0 = std::clamp(cx - span * .5, 0., 1. - span), y0 = std::clamp(cy - span * .5, 0., 1. - span);
            const double requested = argNumber(args, "size", 384);
            if (!std::isfinite(requested) || requested < 128 || requested > 768)
                return fail("size must be 128..768");
            const int size = int(std::lround(requested));
            const int w = std::max(1, target.width >= target.height ? size : int(std::lround(size * target.aspect())));
            const int h = std::max(1, target.width >= target.height ? int(std::lround(size / target.aspect())) : size);
            // Three panels: reference, current geometry without texture, silhouette error.
            Image out;
            out.width = 3 * w; out.height = h;
            out.rgba.assign(size_t(out.width) * size_t(h) * 4, 255);
            size_t intersection = 0, missing = 0, extra = 0, targetCount = 0;
            const glm::vec3 light = glm::normalize((all ? normal : -direction) + glm::vec3(0.3f, 0.6f, 0.2f));
            for (int y = 0; y < h; ++y) for (int x = 0; x < w; ++x) {
                    const float u = float(x0 + span * (x + .5) / w), v = float(y0 + span * (y + .5) / h);
                    const int ix = std::clamp(int(u * target.width), 0, target.width - 1);
                    const int iy = std::clamp(int(v * target.height), 0, target.height - 1);
                    const uint8_t* src = &target.rgba[(size_t(iy) * size_t(target.width) + size_t(ix)) * 4];
                    const bool expected = src[3] >= 128;
                    RayHit hit;
                    const bool actual = compareRay(u, v, hit);
                    if (!visual) {
                        targetCount += expected;
                        intersection += expected && actual;
                        missing += expected && !actual;
                        extra += actual && !expected;
                    }
                uint8_t* left = &out.rgba[(size_t(y) * size_t(out.width) + size_t(x)) * 4];
                uint8_t* middle = left + size_t(w) * 4;
                uint8_t* right = middle + size_t(w) * 4;
                for (int c = 0; c < 3; ++c) left[c] = uint8_t((unsigned(src[c]) * src[3] + 235u * (255u-src[3])) / 255u);
                const uint8_t gray = actual ? uint8_t(70 + 150 * std::clamp(glm::dot(hit.normal, light), 0.0f, 1.0f)) : 235;
                middle[0] = middle[1] = middle[2] = gray;
                if (visual && silhouette) {
                    for (int c = 0; c < 3; c++) {
                        middle[c] = actual ? 42 : 235;
                        right[c] = actual ? uint8_t(left[c] * (1 - mix) + 42 * mix) : left[c];
                    }
                } else if (visual) {
                    for (int c = 0; c < 3; c++)
                        right[c] = actual ? uint8_t(left[c] * (1 - mix) + gray * mix) : left[c];
                } else if (expected && actual) {
                    right[0] = 50;
                    right[1] = 160;
                    right[2] = 95;
                } else if (expected) {
                    right[0] = 220;
                    right[1] = 60;
                    right[2] = 60;
                } else if (actual) {
                    right[0] = 60;
                    right[1] = 110;
                    right[2] = 225;
                } else
                    right[0] = right[1] = right[2] = 235;
            }
            if (visual) {
                Json markers = Json::array();
                if (argBool(args, "markers", false)) {
                    const auto& c = doc_.projectSettings["sculptCards"][std::to_string(activePartInfoId())];
                    const auto stamp = review::calibration(doc_);
                    for (auto& pt : c["points"].items()) {
                        if (pt["source"].asNumber(-1) != index || pt["calibration"].asString() != stamp) continue;
                        double px = (pt["u"].asNumber() - x0) / span, py = (pt["v"].asNumber() - y0) / span;
                        if (!(px >= 0 && px < 1 && py >= 0 && py < 1)) continue;
                        int x = int(px * w), y = int(py * h);
                        Json m = Json::object();
                        m.set("label", pt["label"]);
                        m.set("side", pt["side"]);
                        m.set("x", x);
                        m.set("y", y);
                        markers.push(m);
                        for (int dx = -5; dx <= 5; dx++)
                            for (int dy = -5; dy <= 5; dy++) {
                                if ((dx && dy) || (!dx && !dy) || x + dx < 0 || x + dx >= w || y + dy < 0 ||
                                    y + dy >= h)
                                    continue;
                                for (int panel : {0, 2}) {
                                    auto dst = out.rgba.data() + 4 * ((y + dy) * out.width + x + dx + panel * w);
                                    dst[0] = 0;
                                    dst[1] = 225;
                                    dst[2] = 240;
                                }
                            }
                    }
                }
                if (capture)
                    *capture = std::move(out);
                else if (!image(out))
                    return fail("Cannot encode comparison");
                Json report = Json::object();
                if (markers.size()) report.set("markers", markers);
                report.set("columns", "reference | clay | overlay");
                report.set("index", index);
                report.set("u0", x0);
                report.set("v0", y0);
                report.set("span", span);
                text(report.dump());
                return content;
            }
            if (!targetCount) return fail("Reference alpha mask is empty");
            const size_t united = intersection + missing + extra;
            const double iou = united ? double(intersection) / double(united) : 0.0;
            if (!image(out)) return fail("Cannot encode comparison");
            text(std::string(all ? "Reference / visible mesh Parts / error" : "Reference / active geometry / error") + " (green overlap, red missing, blue extra). Silhouette IoU " +
                 std::to_string(iou) + ", missing pixels " + std::to_string(missing) + ", extra pixels " +
                 std::to_string(extra) + ". Only this calibrated view; not a measure of anatomical or texture similarity.");
            return content;
        }
        // Real brush stroke in the fixed reference plane. A Move path can end
        // outside the silhouette; all other paths can require surface samples.
        if (std::string why; !policyAllowsTool(commands_.find("stroke"), "stroke", &why)) return fail(why);
        const bool strict = argBool(args, "strict", true);
        const double radius = argNumber(args, "radius", 0.04);
        if (!std::isfinite(radius) || radius < 0.001 || radius > 0.5)
            return fail("radius must be 0.001..0.5 of reference height");
        std::stringstream input(argString(args, "points"));
        std::string token, points;
        int samples = 0, misses = 0;
        while (input >> token) {
            float u = 0, v = 0; char trailing = 0;
            if (++samples > 2000 || std::sscanf(token.c_str(), "%f,%f%c", &u, &v, &trailing) != 2 ||
                !std::isfinite(u) || !std::isfinite(v) || u < 0 || u > 1 || v < 0 || v > 1)
                return fail("Expected 1..2000 normalized u,v samples");
            RayHit hit;
            if (!rayAt(u, v, hit)) {
                ++misses;
                if (samples == 1 || strict) return fail("Stroke sample misses the active surface; no edit applied");
            }
            const glm::vec3 p = worldAt(u, v);
            char buf[128];
            std::snprintf(buf, sizeof buf, "%s%.9g,%.9g,%.9g", points.empty() ? "" : " ",
                          double(p.x), double(p.y), double(p.z));
            points += buf;
        }
        if (!samples) return fail("No stroke samples");
        if (argBool(args, "dry_run", false)) {
            text("Stroke preview: " + std::to_string(samples - misses) + "/" + std::to_string(samples) +
                 " supplied samples hit. No mesh changes. Interpolated dabs can differ.");
            return content;
        }
        char view[96];
        std::snprintf(view, sizeof view, "%.9g,%.9g,%.9g", double(-normal.x), double(-normal.y), double(-normal.z));
        Args a{{"points", points}, {"view", std::string(view)}, {"radius", radius * ref.sceneHeight}};
        for (const char* key : {"brush", "strength", "pressure", "pressure_end", "dynamics", "taper", "surface_distance", "visible_only",
                                "contact_facing", "facing_angle", "alpha_angle", "curve", "spacing", "seed", "invert", "symmetry"})
            if (const auto it = args.find(key); it != args.end()) a[key] = it->second;
        const uint32_t part = activePartInfoId();
        const size_t before = doc_.undo.undoCount();
        const uint64_t revision = doc_.undo.revision();
        runCommand("stroke", a);
        labelAiUndo(part, before, revision);
        ok = lastCommandOk_;
        text(status_);
        return content;
    }

    if (name == "texture_reference_image") {
        const Mesh& mesh = doc_.mesh;
        if (!mesh.triangleCount()) return fail("The active Part has no surface");
        doc_.syncBvh();
        const std::string view = argString(args, "view", "front"), mode = argString(args, "mode", "clay");
        const double requested = argNumber(args, "size", 512.0), aspect = argNumber(args, "aspect", 1.0),
                     margin = argNumber(args, "margin", 0.0);
        if (!std::isfinite(requested) || requested < 128 || requested > 1024 ||
            !std::isfinite(aspect) || aspect < 0.25 || aspect > 4.0)
            return fail("size 128..1024 and aspect 0.25..4 required");
        if (mode != "clay" && mode != "silhouette" && mode != "normal")
            return fail("mode must be clay, silhouette or normal");
        const int size = int(std::lround(requested));
        const int w = aspect >= 1 ? size : int(std::lround(size * aspect));
        const int h = aspect >= 1 ? int(std::lround(size / aspect)) : size;
        TextureProjectionFrame frame;
        if (!textureProjectionFrame(mesh, view, float(w) / float(h), margin, frame, err)) return fail(err);
        Image img;
        img.width = w; img.height = h;
        img.rgba.assign(size_t(w) * size_t(h) * 4, 0);
        const auto channel = [](float v) { return uint8_t(std::lround(std::clamp(v, 0.0f, 1.0f) * 255.0f)); };
        // Same frame as texture_project; no cast shadows, UI or other Parts.
        const glm::vec3 light = glm::normalize(frame.eye + frame.up * 0.6f - frame.right * 0.4f);
        for (int y = 0; y < h; ++y) for (int x = 0; x < w; ++x) {
            RayHit hit;
            const float u = (float(x) + 0.5f) / float(w), v = (float(y) + 0.5f) / float(h);
            if (!doc_.bvh.raycast(mesh, frame.rayOrigin(u, v), -frame.eye, hit) ||
                glm::dot(hit.normal, frame.eye) <= 0.001f) continue;
            uint8_t* px = &img.rgba[(size_t(y) * size_t(w) + size_t(x)) * 4];
            if (mode == "normal") {
                px[0] = channel(0.5f + 0.5f * glm::dot(hit.normal, frame.right));
                px[1] = channel(0.5f + 0.5f * glm::dot(hit.normal, frame.up));
                px[2] = channel(0.5f + 0.5f * glm::dot(hit.normal, frame.eye));
            } else {
                const float gray = mode == "silhouette" ? 0.7f :
                    0.32f + 0.58f * std::max(0.0f, glm::dot(hit.normal, light));
                px[0] = px[1] = px[2] = channel(gray);
            }
            px[3] = 255;
        }
        if (!image(img)) return fail("Cannot encode texture reference PNG");
        text("Active Part orthographic texture reference, " + view + ", " + std::to_string(w) + "x" +
             std::to_string(h) + ", margin " + std::to_string(margin) +
             ". Keep the same framing, aspect and view for texture_project.");
        return content;
    }

    if (name == "sculpt_checkpoint") {
        if (!aiLink_->session->authorizedLocal() || aiLink_->session->policy.localWorkspace.empty() ||
            !policyAllowsTool(commands_.find("save_project"),"save_project")) return fail("Local project saving unavailable");
        const auto folder=std::filesystem::path(aiLink_->session->policy.localWorkspace);
        const auto file=folder/("checkpoint-"+film::newId()+".sfproj");
        std::error_code ec;
        if (std::filesystem::exists(file,ec) || ec) return fail("Cannot reserve checkpoint");
        storeProjectSettings();
        if (!saveProject(file.string(),doc_,err)) return fail(err);
        text(file.filename().string());
        return content;
    }
    if (name == "frame_pick") {
        aiLink_->pickId.clear();
        doc_.syncBvh();
        auto it = aiLink_->frames.find(argString(args, "frame_id"));
        if (it == aiLink_->frames.end() || it->second.version != aiLink_->review.token())
            return fail("stale_frame: refresh sculpt_review");
        const auto& f = it->second;
        float u = argNumber(args, "u", -1), v = argNumber(args, "v", -1), radius = argNumber(args, "radius", 0);
        if (!(u >= 0 && u <= 1 && v >= 0 && v <= 1 && radius >= 0 && std::isfinite(radius)))
            return fail("Invalid tile coordinates or radius");
        glm::vec3 o, dir, point{};
        f.cam.screenRay(u, v, 1, 1, o, dir);
        Json hit = Json::object();
        auto vec = [](glm::vec3 p) {
            Json a = Json::array();
            a.push(p.x);
            a.push(p.y);
            a.push(p.z);
            return a;
        };
        float nearDist = std::numeric_limits<float>::infinity();
        int front = -1;
        for (int i = 0; i < doc_.partCount(); i++) {
            const auto& part = doc_.parts[i];
            if (!part.visible || !doc_.partMesh(i).triangleCount()) continue;
            auto inv = glm::inverse(part.transform);
            RayHit h;
            if (!doc_.partBvh(i).raycast(doc_.partMesh(i), glm::vec3(inv * glm::vec4(o, 1)),
                                         glm::normalize(glm::mat3(inv) * dir), h))
                continue;
            // Far orthographic clip origins can lose more precision than the inward ray offset.
            const Mesh& pickedMesh = doc_.partMesh(i);
            const auto face = pickedMesh.triangles[h.triangle];
            h.position -= h.normal * glm::dot(h.position - pickedMesh.positions[face.x], h.normal);
            glm::vec3 p(part.transform * glm::vec4(h.position, 1));
            float dist = glm::dot(p - o, dir);
            if (!(dist >= 0 && dist < nearDist)) continue;
            front = i;
            point = p;
            nearDist = dist;
            hit.set("visible_id", double(part.id));
            hit.set("triangle", double(h.triangle));
            hit.set("position", vec(p));
            hit.set("normal", vec(glm::normalize(glm::transpose(glm::mat3(inv)) * h.normal)));
            hit.set("local_position", vec(h.position));
            hit.set("local_normal", vec(h.normal));
            if (i == doc_.activePart) {
                const auto& mesh = doc_.mesh;
                auto t = mesh.triangles[h.triangle];
                float localSize = glm::length(mesh.bounds().extent());
                float eps = std::max(localSize * 1e-6f, 1e-8f);
                float scale = glm::length(glm::mat3(part.transform) * h.normal);
                float curvature = 0, spacing = 0;
                for (int k = 0; k < 3; k++) {
                    auto a = t[k], b = t[(k + 1) % 3];
                    float dist = glm::length(mesh.positions[a] - mesh.positions[b]);
                    spacing += dist / 3;
                    if (mesh.normals.size() == mesh.positions.size() && dist > eps)
                        curvature += glm::length(mesh.normals[a] - mesh.normals[b]) / (3 * dist);
                }
                hit.set("edge_local", spacing);
                hit.set("curvature_estimate_local", curvature);
                hit.set("radius_local", std::max(3 * spacing, localSize * .015f));
                hit.set("world_per_pixel", f.cam.worldPerPixel(p, float(f.size)));
                RayHit exit;
                if (doc_.bvh.raycast(mesh, h.position - eps * h.normal, -h.normal, exit) &&
                    glm::dot(exit.normal, h.normal) < 0) {
                    float thickness = exit.t + eps;
                    hit.set("normal_span_local", thickness);
                    hit.set("normal_span_world", thickness * scale);
                    hit.set("depth_hint_local", std::min(thickness * .25f, localSize * .03f));
                }
            }
        }
        if (front != doc_.activePart && front >= 0) {
            Json visible = Json::object();
            for (auto k : {"visible_id", "triangle", "position", "normal", "local_position", "local_normal"})
                visible.set(k, hit[k]);
            hit = std::move(visible);
        }
        hit.set("target_id", double(activePartInfoId()));
        hit.set("occluded", front >= 0 && front != doc_.activePart);
        hit.set("status", front < 0 ? "miss" : front == doc_.activePart ? "hit" : "blocked");
        if (front == doc_.activePart) {
            auto coords = [](const Json& v) {
                std::ostringstream st;
                st << std::setprecision(9) << v[0].asNumber() << "," << v[1].asNumber() << "," << v[2].asNumber();
                return st.str();
            };
            aiLink_->pickTriangle = hit["triangle"].asNumber();
            aiLink_->pickId = film::newId();
            aiLink_->pickPoint = coords(hit["local_position"]);
            aiLink_->pickNormal = coords(hit["local_normal"]);
            hit.set("pick_id", aiLink_->pickId);
        }
        text(hit.dump());
        if (front < 0 || !argBool(args, "preview", true)) return content;
        syncScene();
        Image img;
        RenderSettings clay;
        clay.showMask = clay.showTexture = clay.showVertexPaint = clay.showSplats = clay.dimInactive = false;
        clay.fullDetail = true;
        clay.litsphere = -1;
        if (!aiRenderView(f.cam, f.size, f.size, img, err, f.neutral ? &clay : nullptr)) return fail(err);
        auto ring = [&](glm::vec3 p) {
            auto q = f.cam.projection() * f.cam.view() * glm::vec4(p, 1);
            if (q.w <= 0) return;
            glm::vec2 center((1 + q.x / q.w) * f.size / 2, (1 - q.y / q.w) * f.size / 2);
            float pixels = std::max(4.f, radius / f.cam.worldPerPixel(p, float(f.size)));
            for (int y = 0; y < f.size; y++)
                for (int x = 0; x < f.size; x++) {
                    if (std::abs(glm::length(glm::vec2(x, y) - center) - pixels) > 1) continue;
                    auto px = &img.rgba[4 * (y * f.size + x)];
                    px[0] = 255;
                    px[1] = front == doc_.activePart ? 220 : 25;
                    px[2] = 0;
                    px[3] = 255;
                }
        };
        ring(point);
        if (argBool(args, "mirror", false)) {
            point.x = -point.x;
            ring(point);
        }
        if (!image(img)) return fail("Cannot encode footprint");
        return content;
    }
    if (name == "uv_sheet") {
        const auto& m = doc_.mesh;
        if (!m.hasUvs()) return fail("Select a mesh with UVs");
        std::string mode = argString(args, "mode", "wire");
        double size = argNumber(args, "size", 512);
        if (!(size >= 128 && size <= 768 && std::floor(size) == size)) return fail("Expected integer size 128..768");
        int n = int(size);
        Image out;
        out.width = out.height = n;
        out.rgba.assign(n * n * 4, 255);
        if (mode == "wire" || mode == "coverage") {
            std::vector<uint8_t> count(n * n);
            size_t cost = 0;
            int skipped = 0;
            for (size_t i = 0; i < m.triangleCount(); i++) {
                auto u = &m.uvs[3 * i];
                auto lo = glm::min(u[0], glm::min(u[1], u[2])), hi = glm::max(u[0], glm::max(u[1], u[2]));
                if (!(lo.x >= 0 && lo.y >= 0 && hi.x <= 1 && hi.y <= 1)) {
                    ++skipped;
                    continue;
                }
                cost += size_t((2 + n * (hi.x - lo.x)) * (2 + n * (hi.y - lo.y)));
                if (cost > 96000000) return fail("UV rendering budget exceeded. Try a smaller size");
                if (mode == "coverage") {
                    rasterizeUvTriangle(u[0], u[1], u[2], n, n, [&](int x, int y, float, float, float) {
                        int p = (n - 1 - y) * n + x;
                        auto c = &out.rgba[p * 4];
                        bool overlap = count[p] != 0;
                        count[p] = 1;
                        c[0] = overlap ? 230 : 32;
                        c[1] = overlap ? 40 : 160;
                        c[2] = overlap ? 40 : 142;
                    });
                } else
                    for (int j = 0; j < 3; j++) {
                        auto a = u[j] * float(n - 1), b = u[(j + 1) % 3] * float(n - 1);
                        int steps = 1 + int(glm::length(a - b) * 1.5f);
                        for (int k = 0; k <= steps; k++) {
                            auto v = glm::mix(a, b, float(k) / steps);
                            int x = std::clamp(int(v.x + .5f), 0, n - 1), y = std::clamp(int(v.y + .5f), 0, n - 1);
                            std::memset(&out.rgba[((n - 1 - y) * n + x) * 4], 24, 3);
                        }
                    }
            }
            text("Tile 1001. " + std::to_string(skipped) +
                 " outside triangles omitted. Coverage red = multiple hits at a sampled texel.");
        } else {
            Channel c;
            if (!hasTexture(m) || !parseChannel(mode, c) || !channelEnabled(*m.texture, c))
                return fail("Missing texture or channel");
            auto& t = *m.texture;
            for (int row = 0; row < n; row++)
                for (int col = 0; col < n; col++) {
                    int x = int((col + .5) * t.width / n), y = t.height - 1 - int((row + .5) * t.height / n);
                    auto dst = &out.rgba[(row * n + col) * 4];
                    if (c == Channel::BaseColor)
                        std::memcpy(dst, &t.pixels[(size_t(y) * t.width + x) * 4], 3);
                    else {
                        float values[4] = {};
                        channelImage(t, c).values(x, y, values);
                        for (int k = 0; k < 3; k++)
                            dst[k] = uint8_t(
                                std::clamp(values[channelFormat(c).components == 1 ? 0 : k], 0.f, 1.f) * 255 + .5f);
                    }
                }
            text(mode + " original " + std::to_string(t.width) + "x" + std::to_string(t.height) +
                 " preview scaled to square");
        }
        if (!image(out)) return fail("Cannot encode UV sheet");
        return content;
    }
    if (name == "sculpt_sections") {
        const auto& m = doc_.mesh;
        auto b = m.bounds();
        auto axis = argString(args, "axis", "y");
        auto channel = argString(args, "channel", "outline");
        auto at = std::string("xyz").find(axis);
        if (!b.valid() || axis.size() != 1 || at > 2) return fail("Supply axis x, y or z and a nonempty mesh");
        const int cut = int(at), u = cut == 0 ? 2 : 0, v = cut == 1 ? 2 : 1;
        const int joint = channel == "weight" && skinFits(m) ? m.skin->skeleton->find(argString(args,"joint")) : -1;
        if (channel != "outline" && channel != "mask" && joint < 0)
            return fail("Choose outline, mask or weight with a valid joint on a bound Part");
        glm::vec3 center = b.center();
        const bool detail = args.contains("center");
        if (detail && (!parseVec3(argString(args,"center"),center) || !std::isfinite(glm::length(center))))
            return fail("Supply local center x,y,z");
        float scale = float(argNumber(args, "radius", .5*std::max(b.extent()[u], b.extent()[v]))) * 2.f;
        if (!(scale > 1e-7f && std::isfinite(scale))) return fail("Invalid radius");
        const int side = detail ? 512 : 200, count = detail ? 1 : 5;
        Image img;
        img.width = side * count;
        img.height = side;
        img.rgba.assign(4 * img.width * img.height, 255);
        auto value = [&](uint32_t index) {
            if (channel == "mask") return m.maskAt(index);
            float weight = 0;
            if (joint >= 0) {
                const auto& w = *m.skin->weights;
                for (int k = 0; k < 4; ++k)
                    if (w.joints[index][k] == joint) weight += w.weights[index][k];
            }
            return weight;
        };
        for (int k = 0; k < count; ++k) {
            const float plane = detail ? center[cut] : b.min[cut] + (k+.5f)*b.extent()[cut]/count;
            for (uint32_t i = 0; i < m.triangles.size(); ++i) {
                if (m.triangleHidden(i)) continue;
                auto tri = m.triangles[i];
                glm::vec3 pts[2];
                int n = 0;
                for (int j = 0; j < 3; ++j) {
                    auto ia = tri[j], ib = tri[(j+1)%3];
                    auto a = m.positions[ia], c = m.positions[ib];
                    if ((a[cut] < plane) == (c[cut] < plane)) continue;
                    float t = (plane-a[cut])/(c[cut]-a[cut]);
                    auto p = (glm::mix(a,c,t)-center)*(.95f*side/scale);
                    pts[n++] = {p[u]+side*.5f, (cut == 1 ? p[v] : -p[v])+side*.5f, glm::mix(value(ia),value(ib),t)};
                }
                if (n != 2) continue;
                float length = glm::length(glm::vec2(pts[1]-pts[0]));
                if (!std::isfinite(length)) continue;
                int samples = 1 + int(std::min(2*length, 8.f*side));
                for (int j = 0; j <= samples; ++j) {
                    auto p = glm::mix(pts[0],pts[1],float(j)/samples);
                    if (!(p.x >= 0 && p.x < side && p.y >= 0 && p.y < side)) continue;
                    auto color = channel == "outline" ? glm::vec3(20) :
                        glm::mix(glm::vec3(20,68,160),glm::vec3(245,58,18),glm::clamp(p.z,0.f,1.f));
                    for (int dy = 0; dy <= int(detail) && int(p.y)+dy < side; ++dy)
                        for (int dx = 0; dx <= int(detail) && int(p.x)+dx < side; ++dx) {
                            auto pos = 4*((int(p.y)+dy)*img.width+int(p.x)+dx+k*side);
                            for (int c = 0; c < 3; ++c) img.rgba[pos+c] = uint8_t(color[c]);
                        }
                }
            }
        }
        text("Local "+axis+(detail ? " through center" : " 10/30/50/70/90%") +
             (cut == 1 ? ", +Z down" : ", +Y up") + (channel == "outline" ? "" : ", blue=0 red=1"));
        if (!image(img)) return fail("Cannot encode sections");
        return content;
    }
    if (name == "sculpt_trial") {
        auto& state = aiLink_->review;
        auto& trial = state.trial;
        auto action = argString(args, "action");
        if (!aiLink_->session->authorizedLocal() || !policyAllowsTool(commands_.find("undo"), "undo"))
            return fail("Trial requires local undo permission");
        if (action == "begin") {
            if (trial) return fail("Trial already open");
            if (!checkMemory(doc_.mesh.memoryBytes() * 2).enough)
                return fail("Insufficient memory for trial. Keep the recovery project.");
            if (doc_.undo.canRedo() && doc_.undo.lastRedo()->seq != aiLink_->rejectedStep)
                return fail("Resolve pending redo before trial");
            trial = review::State::Trial{markHistory(doc_, HashScope::Everything), film::newId(), state.token(),
                                         state.token(), doc_.activeLayer};
            text(state.status().dump());
            return content;
        }
        if (!trial || trial->id != argString(args, "trial_id")) return fail("Unknown trial");

        if (action != "abandon" && trial->after != state.token())
            return fail("External change. Review and abandon without rewriting manual work.");
        if (action == "reject") {
            auto result = restoreToMark(doc_, trial->mark, nextUndoSeq());
            if (!result.exact) return fail("Restore unavailable: " + result.problem);
            doc_.activeLayer = trial->layer;
            if (result.undone && doc_.undo.lastRedo()) aiLink_->rejectedStep = doc_.undo.lastRedo()->seq;
        } else if (action == "accept") {
            if (trial->base == state.token() || aiLink_->reviewedScene.empty() ||
                (doc_.projectSettings["sculptPlan"]["strict"].asBool() && !state.complete()))
                return fail("Review edited trial before acceptance");
        } else if (action != "abandon")
            return fail("Choose accept, reject or abandon");
        if (film::recording.id == doc_.projectSettings["filmId"].asString())
            film::recording.finishTrial(action == "accept");
        aiLink_->note(doc_, Json(trial->id), "trial_" + action, true, 0);
        trial.reset();
        text(action);
        return content;
    }
    if (name == "sculpt_stage") {
        const auto& previous=doc_.projectSettings["sculptPlan"];
        const double current=previous["stage"].asNumber(1);
        const double stage=argNumber(args,"stage",current);
        const auto goal=argString(args,"goal",previous["goal"].asString());
        const auto note=argString(args,"note");
        auto profile =
            argString(args, "profile", previous["profile"].isString() ? previous["profile"].asString() : "general");
        auto stages = argString(args, "stages", previous["stages"].asString());
        if (profile.empty() || profile.size() > 64 || stages.size() > 2048)
            return fail("Invalid project profile or stages");
        if (current > 1 && previous.has("profile") &&
            (profile != previous["profile"].asString() || stages != previous["stages"].asString()))
            return fail("Return to stage 1 before changing the workflow");
        if (profile == "photo") {
            const std::string fixed = "references|volumes|proportions|secondary|connections|topology|detail|UV and "
                                      "materials|motion or skip|delivery";
            if (!stages.empty() && stages != fixed && previous["profile"].asString() == profile)
                return fail("Photo stages are fixed");
            stages = fixed;
            if (stage > 1 && std::none_of(doc_.references.begin(), doc_.references.end(), [](auto& r) {
                    return r.image && r.mode == ReferenceMode::Scene && r.sceneHeight > 0 && r.stretch > 0;
                }))
                return fail("Load and calibrate a scene reference");
        }
        if (stages.empty())
            stages = profile == "lion"
                         ? "volumes|proportions|secondary|face|neck|mane|topology|detail|materials"
                         : "brief|blockout|proportions|construction|topology|UV|materials|motion if required|delivery";
        std::vector<std::string> names;
        std::istringstream workflow(stages);
        std::string title;
        while (std::getline(workflow, title, '|')) {
            if (title.empty() || names.size() >= 64) return fail("Provide 1..64 nonempty stage labels");
            names.push_back(title);
        }
        if (!(stage >= 1 && stage <= names.size() && stage <= current + 1) || std::floor(stage) != stage ||
            goal.empty() || goal.size() > 1024 || note.empty() || note.size() > 2048)
            return fail("Provide goal and note. Advance one stage at a time within the workflow.");
        if (profile == "lion" && stage > current && (previous["strict"].asBool() || argBool(args, "strict", false))) {
            for (auto& p : doc_.parts) {
                auto card = doc_.projectSettings["sculptCards"][std::to_string(p.id)];
                if (card["name"].asString() != p.name) continue;
                auto role = card["role"].asString();
                if (!p.visible && (role == "jaw" || role == "skull" || role == "head"))
                    return fail("Show primary anatomy before advancing");
                if (p.visible && current <= 4 && role.starts_with("mane"))
                    return fail("Hide mane for the anatomy review");
            }
        }
        if (stage>current && (aiLink_->reviewedScene!=film::sceneKey(doc_) || !argBool(args,"verified",false)))
            return fail("Inspect current multiview, then supply verified=true and a visual assessment");
        const bool strict = profile == "photo" || previous["strict"].asBool() || argBool(args, "strict", false);
        auto& state = aiLink_->review;
        auto worst = argString(args, "worst");
        if (strict && stage > current &&
            (!state.complete() || state.ticket.empty() || state.ticket != argString(args, "receipt") ||
             !state.checked.count(worst) || argString(args, "next_edit").empty()))
            return fail("Need seven neutral full views, receipt, worst reviewed direction and next_edit");
        if (profile == "photo" && stage > current && (current == 6 || current == 9)) {
            for (int i = 0; i < doc_.partCount(); ++i) {
                if (!doc_.parts[i].visible || !doc_.partMesh(i).triangleCount()) continue;
                const auto& mesh = doc_.partMesh(i);
                if (!checkMemory(mesh.memoryBytes()).enough) return fail("Insufficient memory for technical check");
                auto report = checkMesh(mesh);
                if (report.count[int(MeshIssue::Degenerate)] || report.count[int(MeshIssue::ZeroArea)] ||
                    report.count[int(MeshIssue::Duplicate)])
                    return fail("Inspect Part " + std::to_string(doc_.parts[i].id) +
                                " before advancing: " + report.summary());
            }
        }
        if (stage > current) {
            Json last = Json::object(), dirs = Json::array();
            for (auto& view : state.checked)
                dirs.push(view);
            last.set("views", dirs);
            last.set("version", state.token());
            last.set("stage", current);
            last.set("assessment", note);
            last.set("worst", worst);
            last.set("next_edit", argString(args, "next_edit"));
            doc_.projectSettings.set("lastVisualReview", last);
        }
        Json plan=Json::object();
        plan.set("profile", profile);
        plan.set("stages", stages);
        plan.set("title", names[size_t(stage) - 1]);
        plan.set("strict", strict);
        plan.set("worst", worst);
        plan.set("next_edit", argString(args, "next_edit"));
        plan.set("goal",goal);
        plan.set("stage",stage);
        plan.set("note",note);
        Json history = Json::array();
        auto& old = doc_.projectSettings["sculptHistory"];
        for (size_t i = old.size() > 15 ? old.size() - 15 : 0; i < old.size(); ++i)
            history.push(old[i]);
        history.push(plan);
        doc_.projectSettings.set("sculptHistory", history);
        doc_.projectSettings.set("sculptPlan",plan);
        doc_.modified=true;
        if (stage!=current) aiLink_->reviewedScene.clear();
        text(plan.dump());
        return content;
    }
    if (name == "project_timelapse") {
        if (!ai::localBridgeAvailable() || !aiLink_->session->authorizedLocal()) return fail("Local Android only");
        auto& rec=film::recording;
        if (rec.id.empty() || rec.id!=doc_.projectSettings["filmId"].asString() || !rec.count)
            return fail("No captured project frames");
        const double seconds=argNumber(args,"seconds",15), fps=argNumber(args,"fps",8);
        if (!(seconds>=0 && seconds<=600 && fps>=1 && fps<=30) || std::floor(seconds)!=seconds || std::floor(fps)!=fps)
            return fail("Use integer seconds 0..600 and fps 1..30");
        const auto answer = film::gallery(argBool(args, "status", false) ? -1 : int(seconds), int(fps),
                                          argBool(args, "accepted_only", false));
        if (answer.rfind("error:",0)==0) return fail(answer);
        text(answer+" recorded="+std::to_string(rec.count)+" "+rec.failure);
        return content;
    }

    if (name == "viewport_multiview") {
        // Conditional preview: never grant frame IDs or inspection credit
        // for a skipped image. The caller must keep its view settings fixed.
        if (args.contains("if_version") && !args.contains("recent") && !args.contains("framing") &&
            argString(args, "if_version") == aiLink_->review.token()) {
            Json unchanged = Json::object();
            unchanged.set("version", aiLink_->review.token());
            unchanged.set("unchanged", true);
            text(unchanged.dump());
            return content;
        }
        if (args.contains("recent")) {
            const auto& rec=film::recording;
            const auto n=argNumber(args,"recent",0);
            if (!ai::localBridgeAvailable() || !aiLink_->session->authorizedLocal() || rec.id.empty() ||
                rec.id!=doc_.projectSettings["filmId"].asString() || !(n>=1 && n<=3) || std::floor(n)!=n || !rec.count)
                return fail("Request 1..3 recorded frames of the current Android project");
            const int first=std::max(0,rec.count-int(n));
            text("Recorded edits "+std::to_string(first+1)+" through "+std::to_string(rec.count));
            for (int i=first;i<rec.count;++i) {
                Image img;
                if (!Image::load((rec.folder/(std::to_string(i)+".jpg")).string(),img,err) ||
                    !image(img.downscaled(512))) return fail("Cannot load recorded edit");
            }
            return content;
        }
        double size = argNumber(args, "size", 384);
        if (!(size >= 256 && size <= 1536) || std::floor(size) != size) return fail("Expected integer size 256..1536");
        std::stringstream input(argString(args, "views", "front right three_quarter"));
        std::string preset, order;
        std::vector<Camera> views;
        syncScene();
        const AABB bounds = sceneBounds();
        if (!bounds.valid()) return fail("No visible geometry");
        Camera cam = camera_;
        cam.ortho = true;
        cam.aspect = 1;
        cam.roll = 0;
        cam.shift = glm::vec2(0);
        cam.frame(bounds);
        if (args.contains("center") || args.contains("radius")) {
            glm::vec3 center;
            const double radius=argNumber(args,"radius",0);
            if (!parseVec3(argString(args,"center"),center) || !std::isfinite(glm::length(center)) ||
                !(radius>=1e-5 && radius<=1e6)) return fail("Supply world center x,y,z and positive radius");
            cam.frameSphere(center,float(radius));
        }
        const auto framing=argString(args,"framing");
        if (framing=="reuse") {
            if (!aiLink_->reviewCamera) return fail("Capture framing=start first");
            cam=*aiLink_->reviewCamera;
        } else if (framing=="start") aiLink_->reviewCamera=cam;
        const bool neutral = argBool(args, "neutral", false);
        const bool sheet = argBool(args, "sheet", false);
        const bool delta = args.contains("base_frame");
        if (delta && (sheet || !framing.empty()))
            return fail("Delta requires a single preview without sheet or framing");
        const bool full = !delta && neutral && !args.contains("center") && !args.contains("radius") && framing.empty();
        if (full) {
            if (!aiLink_->neutralCamera) {
                cam.frameSphere(bounds.center(), glm::length(bounds.extent()) * .55f);
                aiLink_->neutralCamera = cam;
            }
            cam = *aiLink_->neutralCamera;
        }
        std::set<std::string> directions;
        std::vector<std::string> labels;
        while (input >> preset) {
            if (!directions.insert(preset).second) return fail("Duplicate view");
            labels.push_back(preset);
            if (views.size() >= 3) return fail("Choose up to three views");
            bool found = false;
            for (const auto& p : kLiveViews) {
                if (preset != p.name) continue;
                cam.yaw = glm::radians(p.yaw);
                cam.pitch = glm::radians(p.pitch);
                views.push_back(cam);
                order += " " + preset;
                found = true;
                break;
            }
            if (!found) return fail("Unknown preset: " + preset);
        }
        if (views.empty()) return fail("Choose at least one view");
        if (size > 512 && views.size() != 1) return fail("Choose a single view above 512 px");
        if (delta && (views.size() != 1 || size > 512)) return fail("Delta supports one 256..512 view");
        double requestedSize = size;
        if (!checkMemory(size_t(size * size * 64) + (16u << 20)).enough) {
            aiLink_->neutralTiles.clear();
            aiLink_->priorImage = {};
            if (!argBool(args, "adaptive", false)) return fail("Insufficient memory. Try adaptive=true");
            while (size > 256 && !checkMemory(size_t(size * size * 64)).enough)
                size = std::max(256., std::floor(size / 2));
            if (!checkMemory(size_t(size * size * 64)).enough) return fail("Not enough memory for a thumbnail");
        }
        if (aiLink_->frames.size() + views.size() > 48) aiLink_->frames.clear();
        auto began = std::chrono::steady_clock::now();
        int64_t renderUs = 0;
        int cached = 0;
        Json manifest = Json::array();
        Image grid;
        if (sheet) {
            grid.width = int(size) * int(views.size());
            grid.height = int(size);
            grid.rgba.resize(grid.width * grid.height * 4);
        }
        RenderSettings clay;
        clay.showMask = clay.showTexture = clay.showVertexPaint = clay.showSplats = clay.dimInactive = false;
        clay.fullDetail = !delta || size > 384;
        clay.litsphere = -1;
        for (size_t i = 0; i < views.size(); ++i) {
            Image img;
            auto started = std::chrono::steady_clock::now();
            auto& cache = aiLink_->neutralTiles;
            std::string key = labels[i] + std::to_string(int(size));
            if (full && cache.count(key)) {
                img = cache.at(key);
                ++cached;
            } else {
                if (!aiRenderView(views[i], int(size), int(size), img, err, neutral ? &clay : nullptr))
                    return fail("Cannot render: " + err);
                if (full && size <= 512 && checkMemory(16 * 1024 * 1024).enough) {
                    if (cache.size() >= 7) cache.erase(cache.begin());
                    cache.emplace(key, img);
                }
            }
            renderUs +=
                std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - started)
                    .count();
            const auto id = film::newId();
            Json entry = Json::object();
            if (delta) {
                auto& state = *aiLink_;
                int x = 0, y = 0;
                Image tile;
                std::string base = argString(args, "base_frame");
                std::string view = labels[i] + (neutral ? ":clay" : ":color");
                if (!base.empty() && base == state.priorId && view == state.priorView &&
                    review::changedRegion(state.priorImage, img, tile, x, y)) {
                    if (!image(tile)) return fail("Cannot encode changed region");
                    entry.set("base_frame", base);
                    entry.set("crop_x", x);
                    entry.set("crop_y", y);
                    entry.set("crop_width", tile.width);
                    entry.set("crop_height", tile.height);
                } else if (!image(img))
                    return fail("Cannot encode preview");
                state.priorImage = std::move(img);
                state.priorView = view;
                state.priorId = id;
            } else if (sheet) {
                for (int y = 0; y < img.height; ++y)
                    std::memcpy(grid.rgba.data() + 4 * (grid.width * y + i * img.width),
                                img.rgba.data() + 4 * img.width * y, 4 * img.width);
            } else if (!image(img))
                return fail("Cannot encode PNG");
            auto& frames = aiLink_->frames;

            frames.emplace(id, AiLinkState::Frame{views[i], int(size), aiLink_->review.token(), neutral});
            entry.set("frame_id", id);
            entry.set("view", labels[i]);
            entry.set("size", size);
            entry.set("x", sheet ? int(i * size) : 0);
            Json matrix = Json::array();
            auto vp = views[i].projection() * views[i].view();
            for (int col = 0; col < 4; col++)
                for (int row = 0; row < 4; row++)
                    matrix.push(vp[col][row]);
            entry.set("world_to_clip_columns", matrix);
            manifest.push(entry);
        }
        if (sheet && !image(grid)) return fail("Cannot encode sheet");
        if (full) {
            aiLink_->review.record(directions);
            if (aiLink_->review.complete()) {
                aiLink_->lastReviewedParts = aiLink_->partStamps(doc_);
            }
        }
        Json reply = aiLink_->review.status();
        if (size != requestedSize) reply.set("requested_size", requestedSize);
        if (delta) reply.set("preview_only", true);
        reply.set("cache_hits", cached);
        reply.set("render_ms", double(renderUs) / 1000);
        reply.set("pack_ms",
                  std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - began).count() -
                      double(renderUs) / 1000);
        reply.set("frames", manifest);
        reply.set("neutral", neutral);
        text(reply.dump());
        if (!delta) aiLink_->reviewedScene = film::sceneKey(doc_);
        return content;
    }

    if (name == "view_turntable") {
        const int views = int(argNumber(args, "views", 4));
        if (views != 4 && views != 6 && views != 8) return fail("views must be 4, 6 or 8");
        const int tile = std::clamp(int(argNumber(args, "size", 320)), 192, 512);
        const bool passes = argBool(args, "passes", false);
        const int cols = passes ? 3 : views / 2, rows = passes ? 1 : 2;
        Camera cam = camera_;
        cam.frame(sceneBounds());
        cam.aspect = 1.0f;
        cam.roll = 0.0f;
        cam.pitch = -glm::radians(std::clamp(float(argNumber(args, "elevation", 10.0)), -89.0f, 89.0f));
        Image sheet;
        sheet.width = cols * tile;
        sheet.height = rows * tile;
        sheet.rgba.assign(size_t(sheet.width) * sheet.height * 4, 0);
        if (passes) {
            const double yaw = argNumber(args, "yaw", 0);
            if (!std::isfinite(yaw) || std::abs(yaw) > 360) return fail("Use yaw in -360..360");
            cam.yaw = glm::radians(float(yaw));
            cam.ortho = true;
            cam.shift = glm::vec2(0);
            const AABB bounds = sceneBounds();
            if (!bounds.valid()) return fail("No visible geometry");
            cam.frame(bounds);
            // A portrait live window used to leave most of the square tile empty.
            // Fit the projected vertices once, retaining the full depth range.
            if (doc_.splats.empty()) {
                AABB projected;
                auto skip = hiddenCutters();
                const auto view = cam.view();
                for (int i = 0; i < doc_.partCount(); ++i) {
                    if (!doc_.parts[i].visible || std::find(skip.begin(), skip.end(), i) != skip.end()) continue;
                    const Mesh& mesh = doc_.partMesh(i);
                    glm::mat4 modelView = view * doc_.parts[i].transform;
                    for (const auto& v : mesh.positions)
                        projected.expand(glm::vec3(modelView * glm::vec4(v, 1)));
                    const auto local = mesh.bounds();
                    if (!local.valid()) continue;
                    for (const auto& copy : partArrayCopies(doc_, i))
                        for (int c = 0; c < 8; ++c)
                            projected.expand(glm::vec3(view * copy * glm::vec4(c & 1 ? local.max.x : local.min.x,
                                c & 2 ? local.max.y : local.min.y, c & 4 ? local.max.z : local.min.z, 1)));
                }
                if (projected.valid()) {
                    auto p = projected.center(), span = projected.extent();
                    cam.target += glm::transpose(glm::mat3(view)) * glm::vec3(p.x, p.y, 0);
                    float half = .55f * std::max(span.x, span.y);
                    if (half > 0 && cam.distance > 0) cam.fovY = 2.f * std::atan(half / cam.distance);
                }
            }
            RenderSettings style = renderSettings_;
            style.showMask = style.dimInactive = style.showFaceGroups = style.wireframe = false;
            style.fullDetail = true;
            for (int pass = 0; pass < 3; ++pass) {
                if (pass == 1) {
                    style.showTexture = style.showVertexPaint = style.showSplats = false;
                    style.litsphere = -1;
                }
                if (pass == 2) {
                    // GLES needs explicit edge buffers. Restore the live preference on every exit.
                    struct Restore { bool& flag; bool old; ~Restore() { flag = old; } };
                    Restore restore{renderSettings_.wireframe, renderSettings_.wireframe};
                    renderSettings_.wireframe = style.wireframe = true;
                    syncScene();
                }
                Image img;
                if (!aiRenderView(cam, tile, tile, img, err, &style)) return fail("Pass render: " + err);
                for (int y = 0; y < tile; ++y)
                    std::memcpy(&sheet.rgba[(size_t(y) * sheet.width + pass * tile) * 4],
                                &img.rgba[size_t(y) * tile * 4], size_t(tile) * 4);
            }
            if (!image(sheet)) return fail("Cannot encode the inspection strip");
            text("Color | clay | active Part wireframe. Same camera. No stage credit.");
            return content;
        }
        std::string yaws;
        for (int v = 0; v < views; ++v) {
            cam.yaw = glm::radians(360.0f * float(v) / float(views));
            Image img;
            if (!aiRenderView(cam, tile, tile, img, err)) return fail("Can't render the view: " + err);
            const int ox = (v % cols) * tile, oy = (v / cols) * tile;
            for (int y = 0; y < tile; ++y)
                std::memcpy(&sheet.rgba[(size_t(oy + y) * sheet.width + ox) * 4], &img.rgba[size_t(y) * tile * 4], size_t(tile) * 4);
            yaws += (v ? ", " : "") + degrees(cam.yaw);
        }
        if (!image(sheet)) return fail("Can't encode the image");
        text(std::to_string(views) + " views, left to right then top to bottom, yaw " + yaws + " degrees (0 = front, 90 = "
             "the model's right side); elevation " + degrees(-cam.pitch) + ". The user's camera didn't move.");
        return content;
    }

    if (name == "view_closeup") {
        Json j = Json::object();
        for (const auto& [k, v] : args) { // (jsonToArgs made them Args; closeupArgs reads JSON, as the headless server)
            if (const double* d = std::get_if<double>(&v)) j.set(k, *d);
            else if (const bool* b = std::get_if<bool>(&v)) j.set(k, *b);
            else j.set(k, std::get<std::string>(v));
        }
        Closeup c;
        float span = 0.0f;
        int size = 768;
        if (!closeupArgs(doc_, j, c, span, size, err)) return fail(err);
        // The camera on the point, looking along -eye, `span` high at the point's depth; the user's doesn't move.
        Camera cam = camera_;
        cam.target = c.point;
        cam.shift = glm::vec2(0.0f);
        cam.roll = 0.0f;
        cam.ortho = false;
        cam.aspect = 1.0f;
        cam.yaw = std::atan2(-c.eye.x, c.eye.z);
        cam.pitch = -std::asin(std::clamp(c.eye.y, -0.999f, 0.999f));
        cam.distance = 0.5f * span / std::tan(0.5f * cam.fovY);
        Image img;
        if (!aiRenderView(cam, size, size, img, err) || !image(img)) return fail("Can't render the view: " + err);
        text(closeupText(c, span) + " (" + std::to_string(size) + " px)");
        return content;
    }

    if (name == "stroke_screen") {
        const CanvasRect c = canvasRect();
        if (c.w < 2.0f || c.h < 2.0f) return fail("The viewport is too small");
        std::string worldPoints;
        int hits = 0, misses = 0, samples = 0;
        const bool strict = argBool(args, "strict", false);
        doc_.syncBvh();
        float radius = 0.0f;
        const float radiusFrac = std::clamp(float(argNumber(args, "radius", 0.04)), 0.002f, 0.5f);
        // A detail preset without a radius keeps its own size on the model (core/DetailPass.h), not 4% of the view.
        const bool presetSize = !args.contains("radius") && findDetailPreset(argString(args, "brush")) != nullptr;
        std::stringstream in(argString(args, "points"));
        std::string token;
        while (in >> token) {
            float u = 0, v = 0;
            if (++samples > 2000) return fail("at most 2000 points");
            char trailing = 0;
            if (std::sscanf(token.c_str(), "%f,%f%c", &u, &v, &trailing) != 2 ||
                !std::isfinite(u) || !std::isfinite(v) || u < 0.0f || u > 1.0f || v < 0.0f || v > 1.0f)
                return fail("points must be \"u,v u,v ...\" in 0..1 (bad: " + token + ")");
            glm::vec3 origin, dir;
            partCamera().screenRay(u * c.w, v * c.h, c.w, c.h, origin, dir); // (the active Part's space, #94)
            RayHit hit;
            if (!doc_.bvh.raycast(doc_.mesh, origin, dir, hit)) {
                ++misses;
                if (strict) return fail("Stroke crosses empty space; no stroke applied. Inspect the view and split the path.");
                continue;
            }
            hit.position = glm::vec3(doc_.activePartInfo().transform * glm::vec4(hit.position, 1.0f)); // stroke takes scene points
            if (radius == 0.0f) radius = camera_.worldPerPixel(hit.position, c.h) * radiusFrac * c.h;
            char buf[96];
            std::snprintf(buf, sizeof buf, "%s%g,%g,%g", worldPoints.empty() ? "" : " ", double(hit.position.x),
                          double(hit.position.y), double(hit.position.z));
            worldPoints += buf;
            ++hits;
            if (hits > 2000) return fail("at most 2000 points");
        }
        if (hits == 0) return fail("No point is on the active Part (see viewport_image; 0,0 is the top left)");
        const glm::vec3 f = camera_.forward();
        char view[96];
        std::snprintf(view, sizeof view, "%g,%g,%g", double(f.x), double(f.y), double(f.z));
        Args a{{"points", worldPoints}, {"view", std::string(view)}, {"invert", argBool(args, "invert", false)}};
        if (!presetSize) a["radius"] = double(radius);
        if (args.contains("strength") || !presetSize) a["strength"] = argNumber(args, "strength", 0.5);
        if (args.contains("brush")) a["brush"] = argString(args, "brush");
        if (args.contains("symmetry")) a["symmetry"] = argString(args, "symmetry");
        for (const char* key : {"pressure", "pressure_end", "dynamics", "taper", "surface_distance", "visible_only",
                                "contact_facing", "facing_angle", "alpha_angle", "curve", "spacing", "seed"})
            if (const auto it = args.find(key); it != args.end()) a[key] = it->second;
        const uint32_t part = activePartInfoId();
        const size_t before = doc_.undo.undoCount();
        const uint64_t revision = doc_.undo.revision();
        runCommand("stroke", a);
        labelAiUndo(part, before, revision);
        ok = lastCommandOk_;
        text(status_ + (misses ? " (" + std::to_string(misses) + " points were off the model)" : ""));
        return content;
    }
    return fail("Unknown tool: " + name);
}

// ---------------------------------------------------------------------------
// Dialogs and the badge
// ---------------------------------------------------------------------------

void App::drawAiLink() {
    if (!aiLink_ || !aiLink_->session) return;
    AiLinkState& s = *aiLink_;
    const float sc = uiScale_;
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const ImVec2 centre(vp->WorkPos.x + vp->WorkSize.x * 0.5f, vp->WorkPos.y + vp->WorkSize.y * 0.5f);
    const ImGuiWindowFlags dialog = ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings |
                                    ImGuiWindowFlags_AlwaysAutoResize;

    if (s.approving && s.session->state() == link::AiLinkSession::State::Pairing) {
        ImGui::SetNextWindowPos(centre, ImGuiCond_Always, ImVec2(0.5f, 0.5f)); // (Appearing: an auto-sized window has no size yet)
        if (std::exchange(s.focusDialog, false)) ImGui::SetNextWindowFocus();
        bool open = true;
        if (ImGui::Begin(tr("Let an AI tool control this window?###ailinkapprove"), nullptr, dialog)) {
            ImGui::PushTextWrapPos(kDialogWrap * sc);
            ImGui::TextWrapped(tr("\"%s\" on this computer asks to sculpt in this window."), s.session->client().c_str());
            ImGui::TextUnformatted(tr("Click Approve, or tell your AI tool this code:"));
            const std::string& code = s.session->code();
            if (fontCardTitle_) ImGui::PushFont(fontCardTitle_); // (digits at display size, not a scaled-up 15 px)
            ImGui::TextColored(theme::accent, "%s %s", code.substr(0, 3).c_str(), code.substr(3).c_str());
            if (fontCardTitle_) ImGui::PopFont();
            ImGui::TextDisabled("%s", tr("Approval lasts until it disconnects. Every step lands in Undo. Files outside the "
                                         "project, scripts and the network ask you first. What it sees goes to that "
                                         "tool's AI service."));
            ImGui::PopTextWrapPos();
            ImGui::Spacing();
            const char* labels[] = {tr("Approve##ailink"), tr("Deny##ailink")};
            const ImVec2 size(dialogButtonWidth(labels, sc), 0);
            const bool approve = ImGui::Button(labels[0], size);
            ImGui::SameLine();
            if (ImGui::Button(labels[1], size) || ImGui::IsKeyPressed(ImGuiKey_Escape)) open = false;
            if (approve) {
                s.send(s.session->approve());
                s.resume.reset(); // (a new pairing voids an older link's secret)
                s.approving = false;
                showConnectAi_ = false; // its steps are done; the badge takes over
                status_ = std::string(tr("AI connected: ")) + s.session->client();
                consoleEcho("ai_live", {}, {true, "AI connected: " + s.session->client()});
            }
        }
        ImGui::End();
        if (!open) {
            s.send(s.session->deny());
            s.approving = false;
            aiLinkDisconnect(tr("AI connection declined"));
        }
        return;
    }
    if (s.session->state() != link::AiLinkSession::State::Paired) return;

    if (aiPresentationMode()) {
        const float margin = 12.0f * sc;
        const float width = std::max(1.0f, std::min(540.0f * sc, vp->WorkSize.x - 2.0f * margin));
        const float bottom = vp->WorkPos.y + vp->WorkSize.y - homeIndicatorInset() - margin;
        ImGui::SetNextWindowPos(ImVec2(centre.x, bottom), ImGuiCond_Always, ImVec2(0.5f, 1.0f));
        ImGui::SetNextWindowSize(ImVec2(width, 0.0f), ImGuiCond_Always);
        ImGui::SetNextWindowBgAlpha(0.91f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 8.0f * sc);
        bool showEditor = false;
        if (ImGui::Begin("##ai_presentation_footer", nullptr,
                         ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                         ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing |
                         ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoMove)) {
            showEditor = ImGui::Button(tr("Editor"), ImVec2(-1.0f, std::max(38.0f * sc, ImGui::GetFrameHeight())));
            ImGui::Separator();
            const bool busy = bool(s.queued) || bool(s.running) || bool(s.sequence);
            std::string message;
            if (s.confirm) message = std::string(tr("Waiting for approval")) + ": " + s.activity;
            else if (s.activityError) message = std::string(tr("AI operation failed")) + ": " + s.activity;
            else if (busy) message = s.activity + (s.running && !status_.empty() ? " - " + status_ : "");
            else message = std::string(tr("Waiting for next command")) + (s.activity.empty() ? "" : " - " + s.activity);
            ImGui::TextColored(s.activityError ? theme::danger : theme::accent, "%s", busy ? ICON_LC_LOADER : ICON_LC_SPARKLES);
            ImGui::SameLine();
            const std::string shown = activityEllipsis(message, ImGui::GetContentRegionAvail().x);
            ImGui::TextUnformatted(shown.c_str());
            if (ImGui::IsItemHovered() && shown != message) ImGui::SetTooltip("%s", message.c_str());
            if (busy) redrawIn(0.15);
        }
        ImGui::End();
        ImGui::PopStyleVar();
        if (showEditor) {
            touchReset(); // never deliver a pending viewer tap to an editor brush
            s.editorVisible = true;
            updateCameraAspect();
            redrawIn(0.0);
            return;
        }
    } else {
    // The badge: bottom right of the canvas (clear of the history strip on top), while connected.
    const CanvasRect c = wholeCanvasRect();
    ImGui::SetNextWindowPos(ImVec2(c.x + c.w - 12 * sc, c.y + c.h - 12 * sc), ImGuiCond_Always, ImVec2(1.0f, 1.0f));
    ImGui::SetNextWindowBgAlpha(0.92f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 8 * sc);
    ImGui::PushStyleColor(ImGuiCol_Border, theme::accent);
    if (ImGui::Begin("##ailinkbadge", nullptr,
                     ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings |
                         ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav)) {
        const float pulse = 0.55f + 0.45f * std::sin(float(seconds()) * 3.0f);
        ImVec4 dot = theme::accent;
        dot.w = pulse;
        ImGui::TextColored(dot, ICON_LC_SPARKLES);
        ImGui::SameLine();
        ImGui::Text(tr("AI connected: %s"), s.session->client().c_str());
        ImGui::SameLine();
        ImGui::TextDisabled(tr("%d steps"), s.commands);
        ImGui::SameLine();
        if (s.editorVisible && s.session->authorizedLocal()) {
            if (ImGui::Button(tr("AI view"))) {
                touchReset();
                s.editorVisible = false;
                updateCameraAspect();
                redrawIn(0.0);
            }
        } else {
            if (ImGui::SmallButton(tr("Disconnect##ailink"))) aiLinkDisconnect(tr("AI tool disconnected"));
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", tr("Stop the AI tool now. Its steps stay in Undo."));
        }
        std::string revoke;
        for (const std::string& id : s.sessionAllowed) { // what the user allowed for this link, each one revocable
            const link::AiSessionClass* cls = link::sessionClassById(id);
            if (!cls) continue;
            ImGui::TextDisabled(tr("Allowed for this session: %s"), tr(cls->label));
            ImGui::SameLine();
            if (ImGui::SmallButton((std::string(tr("Revoke")) + "##ailink_" + id).c_str())) revoke = id;
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", tr("Ask again before each of these steps."));
        }
        if (!revoke.empty()) aiLinkRevoke(revoke);
    }
    ImGui::End();
    ImGui::PopStyleColor();
    ImGui::PopStyleVar();
    }

    if (!s.confirm) return;
    ImGui::SetNextWindowPos(centre, ImGuiCond_Always, ImVec2(0.5f, 0.5f)); // (Appearing: an auto-sized window has no size yet)
    if (std::exchange(s.focusDialog, false)) ImGui::SetNextWindowFocus();
    bool open = true;
    bool allow = false, allowSession = false;
    bool sendTarget = false;
    ai::SendTarget target;
    if (ImGui::Begin(tr("Allow this AI step?###ailinkconfirm"), nullptr, dialog)) {
        ImGui::PushTextWrapPos(kDialogWrap * sc);
        ImGui::TextWrapped(tr("%s wants to run:"), s.session->client().c_str());
        if (fontMono_) ImGui::PushFont(fontMono_);
        ImGui::TextColored(theme::accent, "%s", s.confirm->call.name.c_str());
        const std::string args = link::describeArgs(s.confirm->call.args);
        if (!args.empty()) ImGui::TextWrapped("%s", args.c_str());
        if (fontMono_) ImGui::PopFont();
        ImGui::TextColored(theme::danger, "%s", s.confirm->reason.c_str());
        // An AI service on someone else's computer: where it goes and who pays, and this Allow is the service's own
        // first-use Allow too (remembered, Preferences > AI revokes it), so the step isn't refused after the yes.
        sendTarget = ai::commandTarget(s.confirm->call.name, s.confirm->call.args, aiSettings_, target) && !target.local &&
                     policy::aiProviderAllowed(target.policyId);
        if (sendTarget) {
            ImGui::TextDisabled("%s", tr("To"));
            ImGui::SameLine();
            ImGui::TextWrapped("%s (%s)", target.host.c_str(), target.label.c_str());
            ImGui::TextDisabled("%s", tr("Pays"));
            ImGui::SameLine();
            ImGui::TextWrapped("%s", sendPayerText(target).c_str());
            if (!ai::sendRemembered(aiSettings_, target.id) && !ai::policyPreAllowed(target)) {
                char once[200];
                std::snprintf(once, sizeof once, tr("Allow also lets Generate 3D and later AI steps send to %s (Preferences > AI can revoke it)."),
                              target.label.c_str());
                ImGui::TextDisabled("%s", once);
            }
        }
        ImGui::PopTextWrapPos();
        ImGui::Spacing();
        const bool generate = s.confirm->call.name == "image_to_3d" || s.confirm->call.name == "text_to_3d";
        const char* labels[] = {tr(!sendTarget ? "Allow once##ailink" : generate ? "Allow and generate##ailink" : "Allow and send##ailink"),
                                tr("Deny##ailinkconfirm")};
        const ImVec2 size(dialogButtonWidth(labels, sc), 0);
        allow = ImGui::Button(labels[0], size);
        ImGui::SameLine();
        if (ImGui::Button(labels[1], size) || ImGui::IsKeyPressed(ImGuiKey_Escape)) open = false;
        if (const link::AiSessionClass* cls = link::sessionClassById(s.confirm->sessionClass)) { // sculpt/edit asks only
            if (ImGui::Button(tr("Allow for this session##ailink"))) allowSession = true;
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip(tr("Don't ask again until it disconnects: %s. Revoke it in the AI connected badge."),
                                  tr(cls->label));
        }
    }
    ImGui::End();
    if (allowSession) {
        s.sessionAllowed.insert(s.confirm->sessionClass);
        s.grantedReplaces = 0; // (the user's own click: a fresh allowance)
        consoleEcho("ai_live", {}, {true, "Allowed for this session: " + s.confirm->sessionClass});
        allow = true;
    }
    if (allow) {
        if (sendTarget && !ai::sendRemembered(aiSettings_, target.id)) rememberSend(target.id, true);
        AiLinkState::Pending p = std::move(*s.confirm);
        s.confirm.reset();
        // The user said yes to this file: later steps may use it without asking again (as if picked).
        for (const char* key : {"path", "file", "folder", "out"})
            if (const std::string f = argString(p.call.args, key); !f.empty()) aiLinkPicked(f);
        aiLinkQueue(p.call);
    } else if (!open) {
        auditLive(s.session->client(), s.confirm->call.name, s.confirm->call.args, false, "Declined by the user");
        s.send(link::AiLinkSession::declinedReply(s.confirm->call.id, s.confirm->call.name));
        s.confirm.reset();
        s.activityError = true;
        status_ = tr("AI step declined");
    }
}

} // namespace sf
