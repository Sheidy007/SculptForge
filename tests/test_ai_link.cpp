// SculptForge - open source digital sculpting
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Live mode's security (link/AiLink.h, link/AiLinkSession.h): requests before approval are refused, a wrong code is
// refused (and three close the connection), the socket and its folder are this user's only, a disconnect is seen
// at once, the policy asks before files outside the project / overwrites / scripts / network and refuses packs,
// and the message parser survives garbage. Plus the agent tools (core/AgentTools.h).
#include "TestHarness.h"

#include "cli/McpAttach.h"
#include "cli/McpBatch.h"
#include "cli/McpServer.h"
#include "cli/McpTools.h"
#include "core/Commands.h"
#include "core/Json.h"
#include "core/Project.h"
#include "core/Primitives.h"
#include "core/ProjectFilm.h"
#include "core/SculptWorkspace.h"
#include "link/AiLink.h"
#include "link/AiLinkSession.h"

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <random>
#include <set>
#include <sstream>
#include <thread>
#include <vector>
#ifndef _WIN32
#include <unistd.h>
#endif

#include "core/SculptReview.h"
#include "core/Skeleton.h"
#include "core/Texture.h"
#include <cstdlib>
#include <iostream>
using namespace sf;
using namespace sf::link;

namespace {

using Kind = AiLinkSession::Step::Kind;

std::string call(int id, const std::string& name, const std::string& args = "{}") {
    return R"({"jsonrpc":"2.0","id":)" + std::to_string(id) + R"(,"method":"tools/call","params":{"name":")" + name +
           R"(","arguments":)" + args + "}}";
}

AiLinkSession paired() {
    AiLinkSession s("123456");
    s.handle(R"({"hello":"sculptforge-live","v":1,"client":"Test"})", 0.0);
    s.handle(R"({"pair":"123456"})", 0.0);
    return s;
}

std::string scratchDir(const char* name) {
    const std::string d = tempPath(name);
    std::error_code ec;
    std::filesystem::remove_all(d, ec);
    std::filesystem::create_directories(d, ec);
    return d;
}

} // namespace

TEST(ai_link_refuses_requests_before_approval) {
    AiLinkSession s("482913");
    // No hello: closed.
    AiLinkSession rude("482913");
    CHECK(rude.handle(call(1, "mesh_info"), 0.0).kind == Kind::Close);
    CHECK(rude.state() == AiLinkSession::State::Closed);

    const auto hello = s.handle(R"({"hello":"sculptforge-live","v":1,"client":"Claude Code\u0007\n"})", 0.0);
    CHECK(hello.kind == Kind::ShowApproval);
    CHECK(s.client() == "Claude Code"); // control characters dropped: the dialog shows data, not markup
    // Waiting for approval: tool calls are refused, never run.
    for (const char* tool : {"mesh_info", "save_project", "macro_run"}) {
        const auto st = s.handle(call(2, tool), 0.0);
        CHECK(st.kind == Kind::Reply);
        CHECK(st.reply.find("-32001") != std::string::npos);
    }
    CHECK(s.state() == AiLinkSession::State::Pairing);
}

TEST(ai_link_wrong_code_refused) {
    AiLinkSession s("482913");
    s.handle(R"({"hello":"sculptforge-live","v":1})", 0.0);
    auto st = s.handle(R"({"pair":"000000"})", 0.0);
    CHECK(st.kind == Kind::Reply && st.reply.find("\"paired\":false") != std::string::npos);
    CHECK(s.attemptsLeft() == 2);
    CHECK(s.handle(call(1, "mesh_info"), 0.0).reply.find("-32001") != std::string::npos);
    st = s.handle(R"({"pair":"48291"})", 0.0); // a prefix isn't the code
    CHECK(s.attemptsLeft() == 1);
    st = s.handle(R"({"pair":"999999"})", 0.0);
    CHECK(st.kind == Kind::Close); // three wrong codes: the connection closes
    CHECK(s.state() == AiLinkSession::State::Closed);
    // The right code after that changes nothing.
    CHECK(s.handle(R"({"pair":"482913"})", 0.0).kind == Kind::None);

    AiLinkSession ok("482913");
    ok.handle(R"({"hello":"sculptforge-live","v":1})", 0.0);
    CHECK(ok.handle(R"({"pair":"482 913"})", 0.0).reply.find(R"({"paired":true,"resume":")") == 0);
    CHECK(ok.state() == AiLinkSession::State::Paired);

    AiLinkSession denied("482913");
    denied.handle(R"({"hello":"sculptforge-live","v":1})", 0.0);
    CHECK(denied.deny().find("declined") != std::string::npos);
    CHECK(denied.handle(call(1, "mesh_info"), 0.0).kind == Kind::None);

    CHECK(sameCode("123456", "123456"));
    CHECK(!sameCode("", "123456"));
    CHECK(!sameCode("1234567", "123456"));
    const std::string a = makePairingCode(), b = makePairingCode();
    CHECK(a.size() == 6 && a.find_first_not_of("0123456789") == std::string::npos);
    CHECK(a != b || makePairingCode() != a); // (one in a million twice in a row)
}

TEST(ai_link_paired_requests_and_rate_limit) {
    AiLinkSession s = paired();
    CHECK(s.state() == AiLinkSession::State::Paired);
    auto st = s.handle(R"({"jsonrpc":"2.0","id":7,"method":"tools/list"})", 0.0);
    CHECK(st.kind == Kind::ListTools);
    st = s.handle(call(8, "stroke", R"({"points":"0,0,0","radius":0.1,"invert":true,"nested":{"a":[1,2]}})"), 0.0);
    CHECK(st.kind == Kind::Execute);
    CHECK(st.call.name == "stroke");
    CHECK(std::get<double>(st.call.args.at("radius")) == 0.1);
    CHECK(std::get<bool>(st.call.args.at("invert")));
    CHECK(std::get<std::string>(st.call.args.at("nested")) == R"({"a":[1,2]})"); // data, as text
    CHECK(s.handle(R"({"jsonrpc":"2.0","id":9,"method":"resources/list"})", 0.0).reply.find("-32601") != std::string::npos);
    // A burst past the bucket: refused with "slow down"; time refills it.
    int limited = 0;
    for (int i = 0; i < 40; ++i)
        if (s.handle(call(100 + i, "mesh_info"), 1.0).reply.find("slow down") != std::string::npos) ++limited;
    CHECK(limited > 0);
    CHECK(s.handle(call(200, "mesh_info"), 10.0).kind == Kind::Execute);
}

TEST(ai_link_policy) {
    CommandRegistry reg;
    const std::string project = scratchDir("sf_ai_link_policy");
    const std::string elsewhere = scratchDir("sf_ai_link_elsewhere");
    { std::ofstream(project + "/old.glb") << "x"; }
    AiLinkPolicy p;
    p.projectDir = project;
    auto verdict = [&](const std::string& name, const Args& a) { return p.classify(reg.find(name), name, a).verdict; };

    CHECK(AiLinkPolicy::hidden("pack_install") && AiLinkPolicy::hidden("ai_features"));
    CHECK(verdict("pack_install", {{"path", project + "/p.sfpack"}}) == AiVerdict::Deny);
    CHECK(verdict("mesh_info", {}) == AiVerdict::Allow);
    CHECK(p.classify(nullptr, "viewport_image", {}).verdict == AiVerdict::Allow);
    // Files: inside the project folder fine, a new file there fine, an existing one asks (overwrite).
    CHECK(verdict("export_glb", {{"path", project + "/new.glb"}}) == AiVerdict::Allow);
    CHECK(verdict("export_glb", {{"path", std::string("relative.glb")}}) == AiVerdict::Allow);
    CHECK(verdict("export_glb", {{"path", project + "/old.glb"}}) == AiVerdict::Confirm);
    // Forge Notes writes a folder: a new one in the project is fine, outside it or over an earlier page asks.
    CHECK(verdict("export_forge_notes", {{"folder", project + "/notes"}}) == AiVerdict::Allow);
    CHECK(verdict("export_forge_notes", {{"folder", elsewhere + "/notes"}}) == AiVerdict::Confirm);
    std::filesystem::create_directories(project + "/round1");
    { std::ofstream(project + "/round1/notes.html") << "x"; }
    CHECK(verdict("export_forge_notes", {{"folder", project + "/round1"}}) == AiVerdict::Confirm);
    // ... and the earlier version it reads for before / after is a read: outside the project it asks.
    CHECK(verdict("export_forge_notes", {{"folder", project + "/notes"}, {"compare", elsewhere + "/v1.glb"}}) == AiVerdict::Confirm);
    CHECK(verdict("export_forge_notes", {{"folder", project + "/notes"}, {"compare", project + "/old.glb"}}) == AiVerdict::Allow);
    // Outside it (or escaping it with ..): asks, reading or writing.
    CHECK(verdict("export_glb", {{"path", elsewhere + "/x.glb"}}) == AiVerdict::Confirm);
    CHECK(verdict("open", {{"path", elsewhere + "/x.obj"}}) == AiVerdict::Confirm);
    CHECK(verdict("reference_pair", {{"front", project + "/front.png"}, {"side", elsewhere + "/side.png"}}) == AiVerdict::Confirm);
    CHECK(verdict("reference_pair", {{"front", project + "/front.png"}, {"side", project + "/side.png"}}) == AiVerdict::Allow);
    CHECK(verdict("open", {{"path", project + "/../sf_ai_link_elsewhere/x.obj"}}) == AiVerdict::Confirm);
    // A picked file (or folder) is the user's choice.
    p.addPicked(elsewhere + "/x.obj");
    CHECK(verdict("open", {{"path", elsewhere + "/x.obj"}}) == AiVerdict::Allow);
    CHECK(verdict("open", {{"path", elsewhere + "/y.obj"}}) == AiVerdict::Confirm);
    // Programs and dot-files: always asked, even inside the project.
    CHECK(verdict("export_glb", {{"path", project + "/run.sh"}}) == AiVerdict::Confirm);
    CHECK(verdict("export_glb", {{"path", project + "/.bashrc"}}) == AiVerdict::Confirm);
    // Saving over the project, scripts, network, deleting library files.
    CHECK(verdict("save_project", {}) == AiVerdict::Confirm);
    CHECK(verdict("macro_run", {{"name", std::string("x")}}) == AiVerdict::Confirm);
    CHECK(AiLinkPolicy{}.classify(reg.find("mesh_info"), "image_to_3d", {}).verdict == AiVerdict::Confirm);
    CHECK(verdict("brush_delete", {{"name", std::string("x")}}) == AiVerdict::Confirm);
    CHECK(AiLinkPolicy{}.classify(reg.find("mesh_info"), "brush_set_delete", {}).verdict == AiVerdict::Confirm); // (an app command)
    CHECK(AiLinkPolicy{}.classify(reg.find("mesh_info"), "anything", {{"url", std::string("http://x")}}).verdict == AiVerdict::Confirm);
    // No project: a relative path can't be placed, so it asks.
    AiLinkPolicy none;
    CHECK(none.classify(reg.find("export_glb"), "export_glb", {{"path", std::string("a.glb")}}).verdict == AiVerdict::Confirm);
    // The reason the tool gets stays English; the app shows the template through tr() with the path filled in.
    const AiDecision out = none.classify(reg.find("export_glb"), "export_glb", {{"path", std::string("/elsewhere/a.glb")}});
    CHECK(out.format != nullptr && std::string(out.format).find("%s") != std::string::npos);
    CHECK(out.reason.find("a.glb") != std::string::npos);
    CHECK(out.reason.find("%s") == std::string::npos);
    CHECK(out.reason.find("outside the project folder") != std::string::npos);
    CHECK(out.subject.find("a.glb") != std::string::npos);
}

// Reconnect (owner-approved narrow form): a 128-bit secret issued at approval, one try, before its deadline, constant-
// time compare; anything else gets the Approve dialog as a new link would.
TEST(ai_link_resume_secret_rules) {
    const std::string a = makeResumeSecret(), b = makeResumeSecret();
    CHECK(a.size() == 32 && a.find_first_not_of("0123456789abcdef") == std::string::npos);
    CHECK(a != b);
    CHECK(sameSecret(a, a) && !sameSecret(b, a) && !sameSecret(a.substr(0, 31), a) && !sameSecret(a + "0", a));
    CHECK(!sameSecret("", "")); // no secret never matches

    AiLinkSession first = paired();
    const std::string secret = first.resumeSecret();
    CHECK(secret.size() == 32);
    const auto hello = [](const std::string& resume) {
        return R"({"hello":"sculptforge-live","v":1,"client":"Test","resume":")" + resume + R"("})";
    };
    // The dropped link's client, in time: paired at once, with a new secret.
    AiLinkSession back("111111");
    back.expectResume(secret, 600.0);
    auto st = back.handle(hello(secret), 10.0);
    CHECK(st.kind == Kind::Resumed);
    CHECK(back.state() == AiLinkSession::State::Paired && back.resumed());
    CHECK(back.resumeSecret().size() == 32 && back.resumeSecret() != secret);
    CHECK(st.reply.find(back.resumeSecret()) != std::string::npos && st.reply.find(secret) == std::string::npos);
    CHECK(back.handle(call(2, "mesh_info"), 10.0).kind == Kind::Execute);

    auto refused = [&](AiLinkSession& s, const std::string& given, double now) {
        const auto r = s.handle(hello(given), now);
        CHECK(r.kind == Kind::ShowApproval); // the dialog, as for any new link
        CHECK(r.reply.find("refused") != std::string::npos);
        CHECK(s.state() == AiLinkSession::State::Pairing && !s.resumed() && s.resumeTried());
        CHECK(s.handle(call(3, "mesh_info"), now).reply.find("-32001") != std::string::npos); // nothing runs
    };
    { // a wrong secret
        AiLinkSession s("111111");
        s.expectResume(secret, 600.0);
        refused(s, makeResumeSecret(), 10.0);
    }
    { // too late
        AiLinkSession s("111111");
        s.expectResume(secret, 600.0);
        refused(s, secret, 600.5);
    }
    { // a restarted app (or Disconnect, the switch, a new pairing): nothing expected
        AiLinkSession s("111111");
        refused(s, secret, 10.0);
    }
    { // one try: a hello without it (another program) uses the expectation up too
        AiLinkSession s("111111");
        s.expectResume(secret, 600.0);
        CHECK(s.handle(R"({"hello":"sculptforge-live","v":1})", 1.0).kind == Kind::ShowApproval);
        CHECK(!s.resumeTried());
        CHECK(s.handle(hello(secret), 1.0).kind != Kind::Resumed); // (pairing now: a second hello is no hello)
        CHECK(s.state() != AiLinkSession::State::Paired);
    }
    // A link the client ends on purpose closes (the app then voids its secret).
    AiLinkSession bye = paired();
    CHECK(bye.handle(R"({"bye":true})", 0.0).kind == Kind::Close);
    CHECK(bye.state() == AiLinkSession::State::Closed);
}

// "Allow for this session": only the sculpt/edit asks may be covered; exports, deleting, files outside the project,
// overwrites, saving over the project, scripts, outside programs and the network never are.
TEST(ai_link_session_allow_classes) {
    CommandRegistry reg;
    const std::string project = scratchDir("sf_ai_link_session");
    const std::string elsewhere = scratchDir("sf_ai_link_session_out");
    { std::ofstream(project + "/old.glb") << "x"; }
    AiLinkPolicy p;
    p.projectDir = project;
    const auto cls = [&](const std::string& name, const Args& a) {
        const AiDecision d = p.classify(reg.find(name), name, a);
        CHECK(d.verdict == AiVerdict::Confirm);
        return sessionClassOf(d);
    };
    CHECK(cls("export_glb", {{"path", project + "/old.glb"}}) == nullptr);    // overwrite
    CHECK(cls("export_glb", {{"path", elsewhere + "/x.glb"}}) == nullptr);    // write outside
    CHECK(cls("export_glb", {{"path", project + "/run.sh"}}) == nullptr);     // a program
    CHECK(cls("open", {{"path", elsewhere + "/x.obj"}}) == nullptr);          // read outside
    CHECK(cls("save_project", {}) == nullptr);                                // over the project
    CHECK(cls("macro_run", {{"name", std::string("x")}}) == nullptr);         // scripts
    CHECK(cls("brush_delete", {{"name", std::string("x")}}) == nullptr);      // delete
    CHECK(AiLinkPolicy{}.classify(reg.find("mesh_info"), "image_to_3d", {}).verdict == AiVerdict::Confirm);
    for (const char* n : {"image_to_3d", "text_to_3d", "brush_ai", "brush_gallery_install", "unreal_send", "splat_train",
                          "brush_set_delete", "vdm_delete", "python_run", "script_run"})
        CHECK(sessionClassOf(AiLinkPolicy{}.classify(reg.find("mesh_info"), n, {})) == nullptr);
    CHECK(sessionClassOf(AiLinkPolicy{}.classify(reg.find("mesh_info"), "x", {{"url", std::string("http://x")}})) == nullptr);
    CHECK(sessionClassOf(AiDecision{}) == nullptr); // (an Allow isn't an ask)
    // The sculpt/edit ask: a new scene over unsaved changes.
    const AiSessionClass* scene = sessionClassOf(confirmBecause(kAskReplacesScene));
    CHECK(scene != nullptr && std::string(scene->id) == "replace_scene");
    CHECK(sessionClassById("replace_scene") == scene);
    CHECK(sessionClassById("") == nullptr && sessionClassById("export") == nullptr);
    CHECK(sessionClassOf(confirmBecause("Overwrites %s", "x")) == nullptr);
}

TEST(ai_link_message_parser_fuzz) {
    std::mt19937 rng(1234);
    const std::string seeds[] = {call(1, "mesh_info"), R"({"pair":"123456"})", R"({"hello":"sculptforge-live"})",
                                 R"({"jsonrpc":"2.0","id":1,"method":"tools/list"})"};
    const std::string alphabet = "{}[]\":,0123456789abcdefnulltruefalse\\u \t\n\x01\xff";
    for (int round = 0; round < 3000; ++round) {
        AiLinkSession s = round % 2 ? paired() : AiLinkSession("123456");
        std::string m = seeds[size_t(round) % 4];
        const int edits = 1 + int(rng() % 8);
        for (int e = 0; e < edits; ++e) {
            const size_t at = m.empty() ? 0 : rng() % m.size();
            switch (rng() % 3) {
            case 0: m.insert(at, 1, alphabet[rng() % alphabet.size()]); break;
            case 1: if (!m.empty()) m.erase(at, 1); break;
            default: if (!m.empty()) m[at] = alphabet[rng() % alphabet.size()]; break;
            }
        }
        const auto st = s.handle(m, 0.0); // must not crash or hang
        if (round % 2 == 0) CHECK(st.kind != Kind::Execute && st.kind != Kind::ListTools); // never before approval
    }
    // Deep nesting and huge numbers of arguments are refused, not followed.
    AiLinkSession s = paired();
    CHECK(s.handle(std::string(100000, '[') + std::string(100000, ']'), 0.0).kind == Kind::Reply);
    std::string many = "{";
    for (int i = 0; i < 100; ++i) many += (i ? "," : "") + std::string("\"k") + std::to_string(i) + "\":1";
    many += "}";
    CHECK(s.handle(call(1, "mesh_info", many), 0.0).reply.find("Bad tool call") != std::string::npos);
    // A flood of garbage closes the connection.
    AiLinkSession flood("123456");
    Kind last = Kind::None;
    for (int i = 0; i < AiLinkSession::kMaxRejected; ++i) last = flood.handle("garbage", 0.0).kind;
    CHECK(last == Kind::Close);
}

#if !defined(_WIN32)
TEST(ai_link_socket_permissions_and_disconnect) {
    // A runtime folder of our own for the test (the user's real one may have the app listening).
    const std::string run = scratchDir("sf_ai_link_run");
    const char* old = std::getenv("XDG_RUNTIME_DIR");
    const std::string saved = old ? old : "";
    setenv("XDG_RUNTIME_DIR", run.c_str(), 1);
    std::string err;
    const std::string endpoint = aiLinkEndpoint(err);
    CHECK(!endpoint.empty());
    const std::string folder = std::filesystem::path(endpoint).parent_path().string(); // run/sculptforge, or the
    CHECK(aiLinkFileMode(folder) == 0700);                                                // short /tmp one (macOS)

    AiLinkListener listener;
    CHECK(listener.open(endpoint, err));
    CHECK(aiLinkFileMode(endpoint) == 0600);
    // A second listener on the same endpoint (another window) is refused while the first one lives.
    AiLinkListener second;
    CHECK(!second.open(endpoint, err));
    { // (its probe connection, already closed, waits in the first one's queue)
        AiLinkConn probe;
        CHECK(listener.accept(probe, 2000));
        std::string none;
        CHECK(probe.readLine(none, 2000) == -1);
    }

    AiLinkConn client, server;
    CHECK(aiLinkConnect(client, endpoint, err));
    bool refused = true;
    CHECK(listener.accept(server, 2000, &refused));
    CHECK(!refused); // same user
    CHECK(client.writeLine(R"({"hello":"sculptforge-live"})"));
    std::string line;
    CHECK(server.readLine(line, 2000) == 1 && line == R"({"hello":"sculptforge-live"})");
    // A line longer than the limit closes the connection.
    std::thread big([&] { client.writeLine(std::string(kAiLinkMaxLine + 10, 'x')); }); // (fails once the app closes)
    CHECK(server.readLine(line, 2000) == -1);
    big.join();
    CHECK(!server.valid());
    // Disconnect: the other side sees it at once.
    AiLinkConn c2, s2;
    CHECK(aiLinkConnect(c2, endpoint, err));
    CHECK(listener.accept(s2, 2000));
    s2.shutdown();
    s2.close();
    CHECK(c2.readLine(line, 2000) == -1);

    // A folder opened to others is closed again; one that isn't a folder is refused.
    std::filesystem::permissions(folder, std::filesystem::perms::all);
    listener.close();
    CHECK(!aiLinkEndpoint(err).empty());
    CHECK(aiLinkFileMode(folder) == 0700);
    std::filesystem::remove_all(folder);
    { std::ofstream(folder) << "x"; }
    CHECK(aiLinkEndpoint(err).empty());
    std::filesystem::remove(folder);
    // The socket file is gone after close; nobody's listening: the CLI says so.
    CHECK(aiLinkFileMode(endpoint) == -1);
    AiLinkConn c3;
    CHECK(!aiLinkConnect(c3, endpoint, err));
    if (old) setenv("XDG_RUNTIME_DIR", saved.c_str(), 1);
    else unsetenv("XDG_RUNTIME_DIR");
}

TEST(ai_link_long_runtime_folder_still_listens) {
    // macOS: $TMPDIR (and so test folders) is long, and a socket path must fit sun_path (104 bytes there).
    const std::string run = scratchDir("sf_ai_link_long_runtime_folder_padding_padding_padding_padding_padding_padding");
    const char* old = std::getenv("XDG_RUNTIME_DIR");
    const std::string saved = old ? old : "";
    setenv("XDG_RUNTIME_DIR", run.c_str(), 1);
    std::string err;
    const std::string endpoint = aiLinkEndpoint(err);
    CHECK(!endpoint.empty() && endpoint.size() < 100);
    CHECK(aiLinkFileMode(std::filesystem::path(endpoint).parent_path().string()) == 0700);
    AiLinkListener listener;
    CHECK(listener.open(endpoint, err));
    AiLinkConn client, server;
    CHECK(aiLinkConnect(client, endpoint, err));
    CHECK(listener.accept(server, 2000));
    listener.close();
    std::filesystem::remove(std::filesystem::path(endpoint).parent_path());
    if (old) setenv("XDG_RUNTIME_DIR", saved.c_str(), 1);
    else unsetenv("XDG_RUNTIME_DIR");
}

TEST(ai_link_attach_end_to_end) {
    // sculptforge-cli --mcp --attach against a stand-in app: live_connect waits, the code pairs, tools are forwarded.
    // (The endpoint as the app makes it: a long test folder, e.g. a worktree's shard TMPDIR, would overflow sun_path.)
    const std::string run = scratchDir("sf_ai_link_attach");
    const char* old = std::getenv("XDG_RUNTIME_DIR");
    const std::string saved = old ? old : "";
    setenv("XDG_RUNTIME_DIR", run.c_str(), 1);
    std::string err;
    const std::string endpoint = aiLinkEndpoint(err);
    if (old) setenv("XDG_RUNTIME_DIR", saved.c_str(), 1);
    else unsetenv("XDG_RUNTIME_DIR");
    AiLinkListener listener;
    CHECK(listener.open(endpoint, err));
    CommandRegistry registry;
    std::thread app([&] {
        AiLinkConn conn;
        if (!listener.accept(conn, 5000)) return;
        AiLinkSession s("314159");
        std::string line;
        while (conn.readLine(line, 5000) == 1) {
            const auto st = s.handle(line, 0.0);
            if (st.kind == Kind::ListTools) conn.writeLine(AiLinkSession::listReply(st.call.id, mcpAppToolList(registry))); // (as the window answers)
            else if (st.kind == Kind::Execute) conn.writeLine(AiLinkSession::resultReply(st.call.id, true, "ran " + st.call.name));
            else if (!st.reply.empty()) conn.writeLine(st.reply);
            if (st.kind == Kind::Close) break;
        }
    });
    std::stringstream in, out;
    in << R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"clientInfo":{"name":"Tester"}}})" << "\n"
       << R"({"jsonrpc":"2.0","id":9,"method":"tools/list"})" << "\n"      // before pairing: the whole set
       << call(2, "mesh_info") << "\n"                                   // not connected yet
       << call(3, "live_connect", R"({"code":"000000"})") << "\n"         // wrong code
       << call(4, "live_connect", R"({"code":"314159"})") << "\n"         // right code
       << call(5, "mesh_info") << "\n"
       << R"({"jsonrpc":"2.0","id":10,"method":"tools/list"})" << "\n" // paired: the window's list
       << call(8, "live_connect") << "\n"                                // already connected
       << call(6, "live_disconnect") << "\n"
       << call(7, "mesh_info") << "\n";
    runMcpAttach(in, out, endpoint, &registry);
    app.join();
    const std::string o = out.str();
    { // Each live_connect reply's isError matches what it says, and list_changed comes after the reply that caused it.
        std::map<int, Json> replies;
        int listChangedAt = -1, n = 0;
        std::istringstream lines(o);
        for (std::string l; std::getline(lines, l); ++n) {
            Json j;
            std::string perr;
            CHECK(Json::parse(l, j, perr));
            if (j["method"].asString() == "notifications/tools/list_changed" && listChangedAt < 0) listChangedAt = n;
            else if (j.has("id")) replies[int(j["id"].asNumber())] = j;
        }
        { // Clients that never refresh their tool list: the first tools/list, before any pairing, already has everything.
            std::set<std::string> names;
            for (const Json& t : replies[9]["result"]["tools"].items()) names.insert(t["name"].asString());
            for (const char* want : {"live_connect", "live_disconnect", "mesh_info", "blockout", "viewport_image", "view_set",
                                     "view_turntable", "view_closeup", "stroke_screen"})
                CHECK(names.count(want) == 1);
            CHECK(names.count("pack_install") == 0); // what the app never offers an AI tool stays out
            CHECK(names.size() > 20);
        }
        { // Live lists, before and after pairing: what a live session can call (part_list), not the headless-only history tools.
            for (int id : {9, 10}) {
                std::set<std::string> names;
                for (const Json& t : replies[id]["result"]["tools"].items()) names.insert(t["name"].asString());
                CHECK(names.count("part_list") == 1);
                CHECK(names.count("viewport_shading") == 1); // (the Lit Sphere / PBR switch: listed before pairing too)
                for (const char* gone : {"batch", "checkpoint_save", "checkpoint_list", "checkpoint_restore"})
                    CHECK(names.count(gone) == 0);
                for (const std::string& n : names) // (PanelAiLink.cpp's dispatcher: a registry command or a window tool)
                    CHECK(n == "live_connect" || n == "live_disconnect" || registry.find(n) || mcpIsLiveTool(n) || mcpIsWindowCommand(n));
            }
        }
        CHECK(replies[2]["result"]["isError"].asBool(false)); // a tool before pairing: the plain line, not a silent pairing
        CHECK(replies[2]["result"]["content"][0]["text"].asString() ==
              "Not connected to SculptForge yet: call live_connect (SculptForge must be open)");
        CHECK(replies[3]["result"]["isError"].asBool(false)); // wrong code: refused
        CHECK(!replies[4]["result"]["isError"].asBool(true)); // right code: connected
        CHECK(replies[4]["result"]["content"][0]["text"].asString().find("Connected to SculptForge") == 0);
        CHECK(!replies[8]["result"]["isError"].asBool(true)); // already connected: not an error
        CHECK(listChangedAt >= 0);
        int connectReplyAt = -1;
        std::istringstream again(o);
        n = 0;
        for (std::string l; std::getline(again, l); ++n)
            if (l.find("\"id\":4") != std::string::npos) connectReplyAt = n;
        CHECK(connectReplyAt >= 0 && listChangedAt > connectReplyAt);
    }
    CHECK(o.find("Not connected to SculptForge yet: call live_connect") != std::string::npos);
    CHECK(o.find("wrong code") != std::string::npos);
    CHECK(o.find("Connected to SculptForge") != std::string::npos);
    CHECK(o.find("ran mesh_info") != std::string::npos);
    CHECK(o.find("notifications/tools/list_changed") != std::string::npos);
    CHECK(o.rfind("Not connected to SculptForge yet") > o.find("ran mesh_info")); // after Disconnect, refused again
    CHECK(o.find("Already connected to SculptForge") != std::string::npos);
    listener.close();
    std::filesystem::remove(std::filesystem::path(endpoint).parent_path());
}

// Member bug (#21): a call that ran for minutes (export_ply of 1.6M triangles) dropped the link. The client's pings and
// cancels went unread while the call waited for the window, and nothing told a client that times a request out that
// the server was alive. Now: a ping is answered at once, progress notifications go out for a call that came with a
// progressToken, a cancel drops the answer, and the call's reply still arrives.
TEST(ai_link_attach_long_call_keeps_the_client_served) {
    const std::string run = scratchDir("sf_ai_link_long");
    const char* old = std::getenv("XDG_RUNTIME_DIR");
    const std::string saved = old ? old : "";
    setenv("XDG_RUNTIME_DIR", run.c_str(), 1);
    std::string err;
    const std::string endpoint = aiLinkEndpoint(err);
    if (old) setenv("XDG_RUNTIME_DIR", saved.c_str(), 1);
    else unsetenv("XDG_RUNTIME_DIR");
    AiLinkListener listener;
    CHECK(listener.open(endpoint, err));
    CommandRegistry registry;
    std::thread app([&] {
        AiLinkConn conn;
        if (!listener.accept(conn, 5000)) return;
        AiLinkSession s("314159");
        std::string line;
        while (conn.readLine(line, 5000) == 1) {
            const auto st = s.handle(line, 0.0);
            if (st.kind == Kind::Execute) {
                if (st.call.name == "export_ply") std::this_thread::sleep_for(std::chrono::milliseconds(900)); // the window busy
                conn.writeLine(AiLinkSession::resultReply(st.call.id, true, "ran " + st.call.name));
            } else if (!st.reply.empty()) {
                conn.writeLine(st.reply);
            }
            if (st.kind == Kind::Close) break;
        }
    });
    std::stringstream in, out;
    in << R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"clientInfo":{"name":"Tester"}}})" << "\n"
       << call(2, "live_connect", R"({"code":"314159"})") << "\n"
       << R"({"jsonrpc":"2.0","id":3,"method":"tools/call","params":{"_meta":{"progressToken":"slow"},"name":"export_ply","arguments":{}}})" << "\n"
       << R"({"jsonrpc":"2.0","id":4,"method":"ping"})" << "\n"                                   // while id 3 runs
       << R"({"jsonrpc":"2.0","id":5,"method":"tools/call","params":{"_meta":{"progressToken":7},"name":"export_ply","arguments":{}}})" << "\n"
       << R"({"jsonrpc":"2.0","method":"notifications/cancelled","params":{"requestId":5}})" << "\n" // the client gave up on id 5
       << call(6, "mesh_info") << "\n";
    McpAttachOptions options;
    options.progressEveryMs = 100;
    runMcpAttach(in, out, endpoint, &registry, options);
    app.join();
    std::vector<Json> lines;
    {
        std::istringstream all(out.str());
        for (std::string l; std::getline(all, l);) {
            Json j;
            std::string perr;
            CHECK(Json::parse(l, j, perr));
            lines.push_back(j);
        }
    }
    auto indexOfReply = [&](int id) {
        for (size_t i = 0; i < lines.size(); ++i)
            if (lines[i].has("id") && int(lines[i]["id"].asNumber(-1)) == id) return int(i);
        return -1;
    };
    const int reply3 = indexOfReply(3), ping = indexOfReply(4);
    CHECK(reply3 >= 0 && ping >= 0);
    CHECK(ping < reply3); // the ping was answered while the call ran
    CHECK(lines[size_t(reply3)]["result"]["content"][0]["text"].asString() == "ran export_ply");
    double lastProgress = 0;
    int progress = 0;
    for (int i = 0; i < reply3; ++i)
        if (lines[size_t(i)]["method"].asString() == "notifications/progress") {
            CHECK(lines[size_t(i)]["params"]["progressToken"].asString() == "slow");
            const double p = lines[size_t(i)]["params"]["progress"].asNumber();
            CHECK(p > lastProgress); // (only ever increases)
            lastProgress = p;
            ++progress;
        }
    CHECK(progress >= 2); // a call of 0.9 s with a note every 0.1 s
    CHECK(indexOfReply(5) < 0); // cancelled: no answer
    const int reply6 = indexOfReply(6);
    CHECK(reply6 >= 0 && lines[size_t(reply6)]["result"]["content"][0]["text"].asString() == "ran mesh_info");
    listener.close();
    std::filesystem::remove(std::filesystem::path(endpoint).parent_path());
}

// A client that floods the attach side while a call runs (pings, cancels, a huge line) is held back, not buffered without
// limit: 300 pings through a queue of 8 lines are all answered, the huge line gets a parse error, the calls still run;
// and an input that closes ends the server.
TEST(ai_link_attach_bounds_what_a_client_queues) {
    {
        std::stringstream in, out; // closed input: returns at once
        CHECK(runMcpAttach(in, out, {}, nullptr) == 0);
        CHECK(out.str().empty());
    }
    const std::string run = scratchDir("sf_ai_link_flood");
    const char* old = std::getenv("XDG_RUNTIME_DIR");
    const std::string saved = old ? old : "";
    setenv("XDG_RUNTIME_DIR", run.c_str(), 1);
    std::string err;
    const std::string endpoint = aiLinkEndpoint(err);
    if (old) setenv("XDG_RUNTIME_DIR", saved.c_str(), 1);
    else unsetenv("XDG_RUNTIME_DIR");
    AiLinkListener listener;
    CHECK(listener.open(endpoint, err));
    CommandRegistry registry;
    std::thread app([&] {
        AiLinkConn conn;
        if (!listener.accept(conn, 5000)) return;
        AiLinkSession s("314159");
        std::string line;
        while (conn.readLine(line, 5000) == 1) {
            const auto st = s.handle(line, 0.0);
            if (st.kind == Kind::Execute) {
                if (st.call.name == "export_ply") std::this_thread::sleep_for(std::chrono::milliseconds(500));
                conn.writeLine(AiLinkSession::resultReply(st.call.id, true, "ran " + st.call.name));
            } else if (!st.reply.empty()) {
                conn.writeLine(st.reply);
            }
            if (st.kind == Kind::Close) break;
        }
    });
    std::stringstream in, out;
    in << R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"clientInfo":{"name":"Tester"}}})" << "\n"
       << call(2, "live_connect", R"({"code":"314159"})") << "\n"
       << call(3, "export_ply") << "\n";
    for (int i = 0; i < 300; ++i) in << R"({"jsonrpc":"2.0","id":)" << 100 + i << R"(,"method":"ping"})" << "\n";
    for (int i = 0; i < 300; ++i) in << R"({"jsonrpc":"2.0","method":"notifications/cancelled","params":{"requestId":)" << 9000 + i << "}}\n";
    in << std::string(5000, 'x') << "\n" << call(4, "mesh_info") << "\n";
    McpAttachOptions options;
    options.maxQueuedLines = 8;
    options.maxLineBytes = 2000;
    runMcpAttach(in, out, endpoint, &registry, options);
    app.join();
    int pings = 0, parseErrors = 0;
    bool call3 = false, call4 = false;
    std::istringstream all(out.str());
    for (std::string l; std::getline(all, l);) {
        Json j;
        std::string perr;
        CHECK(Json::parse(l, j, perr));
        const int id = j.has("id") && j["id"].isNumber() ? int(j["id"].asNumber()) : -1;
        if (id >= 100 && id < 400) ++pings;
        else if (id == 3) call3 = true;
        else if (id == 4) call4 = j["result"]["content"][0]["text"].asString() == "ran mesh_info";
        else if (j["error"]["code"].asNumber(0) == -32700) ++parseErrors;
    }
    CHECK(pings == 300);
    CHECK(call3 && call4);
    CHECK(parseErrors == 1);
    listener.close();
    std::filesystem::remove(std::filesystem::path(endpoint).parent_path());
}

// Reconnect end to end: the attach process and a stand-in app that keeps the ticket as PanelAiLink.cpp does. A link
// that drops comes back on the next call without the dialog, once; after live_disconnect, or when the app cut the link
// ({"closed":true}), or with a restarted app, it doesn't. The secret never reaches the AI client's side of the pipe or
// a file.
TEST(ai_link_attach_reconnects_a_dropped_link) {
    const std::string run = scratchDir("sf_ai_link_resume");
    const char* old = std::getenv("XDG_RUNTIME_DIR");
    const std::string saved = old ? old : "";
    setenv("XDG_RUNTIME_DIR", run.c_str(), 1);
    std::string err;
    const std::string endpoint = aiLinkEndpoint(err);
    if (old) setenv("XDG_RUNTIME_DIR", saved.c_str(), 1);
    else unsetenv("XDG_RUNTIME_DIR");
    CommandRegistry registry;

    // The stand-in app. Each connection: a session (with the ticket of the last dropped link, if any); "drop_now"
    // drops the link (no answer: as a socket that breaks mid-call), "cut_now" is the user's Disconnect, "restart_now" a
    // restarted app (no ticket).
    struct Ticket {
        std::string secret;
        bool valid = false;
    };
    std::mutex m;
    std::vector<std::string> secrets; // every secret the app issued
    std::vector<std::string> events;  // "paired", "resumed", "refused", "approval"
    auto runApp = [&](AiLinkListener& listener, int connections) {
        Ticket ticket;
        for (int c = 0; c < connections; ++c) {
            AiLinkConn conn;
            if (!listener.accept(conn, 5000)) return;
            AiLinkSession s("314159");
            if (ticket.valid) s.expectResume(ticket.secret, 1e9);
            bool restart = false, cut = false;
            std::string line;
            while (conn.readLine(line, 5000) == 1) {
                const bool hello = s.state() == AiLinkSession::State::Hello;
                const auto st = s.handle(line, 0.0);
                if (hello) {
                    std::lock_guard lock(m);
                    events.push_back(st.kind == Kind::Resumed ? "resumed" : s.resumeTried() ? "refused" : "approval");
                    if (st.kind == Kind::Resumed || s.resumeTried()) ticket.valid = false; // (one try)
                }
                if (st.kind == Kind::Execute) {
                    if (st.call.name == "drop_now" || st.call.name == "cut_now" || st.call.name == "restart_now") {
                        restart = st.call.name == "restart_now";
                        cut = st.call.name == "cut_now";
                        if (cut) conn.writeLine(R"({"closed":true})");
                        break;
                    }
                    conn.writeLine(AiLinkSession::resultReply(st.call.id, true, "ran " + st.call.name));
                } else if (!st.reply.empty()) {
                    conn.writeLine(st.reply);
                }
                if (!s.resumeSecret().empty()) {
                    std::lock_guard lock(m);
                    if (secrets.empty() || secrets.back() != s.resumeSecret()) secrets.push_back(s.resumeSecret());
                }
                if (st.kind == Kind::Close) {
                    s = AiLinkSession("x"); // (bye: on purpose, no ticket)
                    break;
                }
            }
            ticket = {};
            if (!cut && !restart && s.state() == AiLinkSession::State::Paired) ticket = {s.resumeSecret(), true};
            conn.close();
        }
    };

    AiLinkListener listener;
    CHECK(listener.open(endpoint, err));
    std::thread app([&] { runApp(listener, 5); });
    std::stringstream in, out;
    in << R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"clientInfo":{"name":"Tester"}}})" << "\n"
       << call(2, "live_connect", R"({"code":"314159"})") << "\n"
       << call(3, "drop_now") << "\n"      // ran, then the link drops
       << call(4, "mesh_info") << "\n"     // reconnects without the dialog, then runs
       << call(5, "drop_now") << "\n"      // drops again: the new secret works once more
       << call(6, "mesh_info") << "\n"
       << call(7, "restart_now") << "\n"   // the app restarts: its ticket is gone
       << call(8, "mesh_info") << "\n"     // tries once, is refused, the app shows the Approve dialog
       << call(9, "live_connect", R"({"code":"314159"})") << "\n" // approved as a new link
       << call(10, "cut_now") << "\n"      // the user clicks Disconnect
       << call(11, "mesh_info") << "\n"    // no reconnect: live_connect first
       << call(12, "live_connect", R"({"code":"314159"})") << "\n"
       << call(13, "live_disconnect") << "\n" // on purpose from the client: no reconnect either
       << call(14, "mesh_info") << "\n";
    runMcpAttach(in, out, endpoint, &registry);
    app.join();
    listener.close();

    std::map<int, std::string> text;
    std::istringstream all(out.str());
    for (std::string l; std::getline(all, l);) {
        Json j;
        std::string perr;
        CHECK(Json::parse(l, j, perr));
        if (j.has("id")) text[int(j["id"].asNumber())] = j["result"]["content"][0]["text"].asString();
    }
    CHECK(text[3].find("dropped during this call") != std::string::npos);
    CHECK(text[4] == "ran mesh_info");
    CHECK(text[5].find("dropped during this call") != std::string::npos);
    CHECK(text[6] == "ran mesh_info");
    CHECK(text[7].find("dropped during this call") != std::string::npos);
    CHECK(text[8].find("approve again") != std::string::npos);
    CHECK(text[9].find("Connected to SculptForge") == 0);
    CHECK(text[10].find("SculptForge closed the connection") == 0); // (the user's cut: no "next call reconnects")
    CHECK(text[11].find("Not connected to SculptForge yet") == 0);
    CHECK(text[12].find("Connected to SculptForge") == 0);
    CHECK(text[14].find("Not connected to SculptForge yet") == 0);
    {
        std::lock_guard lock(m);
        const std::vector<std::string> want = {"approval", "resumed", "resumed", "refused", "approval"};
        CHECK(events == want);
        CHECK(secrets.size() >= 4);
        for (const std::string& secret : secrets) { // never on the AI client's side, never in a file
            CHECK(out.str().find(secret) == std::string::npos);
            for (const auto& f : std::filesystem::recursive_directory_iterator(run)) {
                if (!f.is_regular_file()) continue;
                std::ifstream file(f.path(), std::ios::binary);
                const std::string bytes((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
                CHECK(bytes.find(secret) == std::string::npos);
            }
        }
    }
    std::filesystem::remove(std::filesystem::path(endpoint).parent_path());
}
#endif

TEST(mcp_schema_cli_matches_tools_list) {
    // `sculptforge-cli --schema` is built from the tools/list table (gh: viewport_image and view_closeup were missing).
    CommandRegistry registry;
    const Json list = mcpToolList(registry);
    Json schema;
    std::string error;
    CHECK(Json::parse(mcpSchemaJson(registry), schema, error));
    CHECK(schema.items().size() == list.items().size());
    std::set<std::string> names;
    for (size_t i = 0; i < list.items().size() && i < schema.items().size(); ++i) {
        const Json &a = list.items()[i], &b = schema.items()[i];
        names.insert(b["name"].asString());
        CHECK(a["name"].asString() == b["name"].asString());
        CHECK(a["description"].asString() == b["description"].asString());
        CHECK(a["inputSchema"].dump() == b["input_schema"].dump()); // same parameters, same required list
        CHECK(!b.has("outputSchema"));
    }
    for (const char* want : {"viewport_image", "view_closeup", "batch", "mesh_info"}) CHECK(names.count(want) == 1);
    for (const std::string& n : names) CHECK(n.rfind("plugin_", 0) != 0); // hidden from agents everywhere
    for (const char* hidden : {"pack_install", "pack_remove", "pack_enable", "pack_disable"}) CHECK(names.count(hidden) == 0);
}

TEST(mcp_headless_list_keeps_history_tools) {
    // Only the live list drops them (mcp_attach above): the headless server still offers batch and checkpoints.
    CommandRegistry registry;
    std::set<std::string> names;
    const Json list = mcpToolList(registry);
    for (const Json& t : list.items()) names.insert(t["name"].asString());
    for (const char* want : {"batch", "checkpoint_save", "checkpoint_list", "checkpoint_restore", "part_list"}) CHECK(names.count(want) == 1);
    for (const std::string& n : names) CHECK(isHistoryTool(n) == (n == "batch" || n.rfind("checkpoint_", 0) == 0));
}

TEST(project_film_round_trip) {
    const auto root=scratchDir("sf_project_film");
    Document doc;
    CommandRegistry reg;
    CHECK(reg.execute(doc,"new_sphere",{{"subdivisions",2.0}}).ok);
    film::Recording rec;
    CHECK(rec.attach(doc,root));
    const auto id=rec.id;
    const auto stamp=film::sceneKey(doc);
    Image frame;
    frame.width=frame.height=film::side;
    frame.rgba.assign(film::side*film::side*4,255);
    rec.provisional = "test";
    CHECK(rec.append(frame,stamp));
    CHECK(std::filesystem::exists(rec.folder / "0.skip"));
    rec.finishTrial(true);
    CHECK(!std::filesystem::exists(rec.folder / "0.skip"));
    CHECK(reg.execute(doc,"mane_lock",{{"points",std::string("0,0,0 0.1,0.2,0 0.15,0.5,0.1")}}).ok);
    CHECK(film::sceneKey(doc)!=stamp);
    CHECK(reg.execute(doc, "mane_visibility", {{"visible", false}}).ok);
    CHECK(!doc.parts[1].visible);
    CHECK(reg.execute(doc, "mane_visibility", {{"visible", true}}).ok);
    rec.provisional = "reject";
    CHECK(rec.append(frame,film::sceneKey(doc)));
    rec.finishTrial(false);
    CHECK(std::filesystem::exists(rec.folder / "1.skip"));
    std::string err;
    const auto path=root+"/test.sfproj";
    Json plan=Json::object();
    plan.set("note","Inspect eyelid");
    doc.projectSettings.set("sculptPlan",plan);
    CHECK(saveProject(path,doc,err));
    Document restored;
    CHECK(loadProject(path,restored,err));
    film::Recording reopened;
    CHECK(reopened.attach(restored,root));
    CHECK(reopened.id==id && reopened.count==2);
    CHECK(restored.projectSettings["sculptCards"][std::to_string(restored.parts[1].id)]["role"].asString() == "mane");
    CHECK(reg.execute(restored,"sculpt_context",{}).message.find("Inspect eyelid")!=std::string::npos);
    CHECK(reg.execute(restored,"brush_list",{{"query",std::string("hAIR sTRAnds")},{"compact",true},{"limit",1.0}}).message == "Muscle Fibre");
    CHECK(!reg.execute(restored,"mane_groom",{{"names",std::string("absent")}}).ok);
    CHECK(reg.execute(restored,"mane_groom",{{"names",restored.parts[1].name}}).ok);
    CHECK(reg.execute(restored,"undo",{}).ok);
    restored.selectPart(1);
    const auto guideName = restored.parts[1].name;
    CHECK(!reg.execute(restored, "place_parts", {{"names",guideName+"|missing"}, {"scale",0.8}}).ok);
    CHECK(!restored.parts[1].moved());
    CHECK(reg.execute(restored, "place_parts", {{"names",guideName},{"scale",0.8},{"pivot",std::string("0,1,0")}}).ok);
    CHECK(std::abs(restored.parts[1].transform[3].y - 0.2f) < 0.00001f);
    CHECK(reg.execute(restored,"undo",{}).ok);
    CHECK(!restored.parts[1].moved());
    CHECK(reg.execute(restored,"tube_repath",{{"points",std::string("0,0,0,0.02 0,1,0,0.03")}}).ok);
    CHECK(restored.mesh.tube.points.size() == 2);
    CHECK(reg.execute(restored,"undo",{}).ok);
    CHECK(restored.mesh.tube.points.size() == 3);
    restored.selectPart(0);
    const auto guideId = std::to_string(restored.parts[1].id);
    CHECK(!reg.execute(restored, "mane_groom", {{"ids", guideId + " " + guideId}}).ok);
    CHECK(!reg.execute(restored, "mane_groom", {{"ids", guideId}, {"count", 257.0}}).ok);
    CHECK(restored.parts.size() == 2);
    CHECK(reg.execute(restored, "mane_groom", {{"ids", guideId}, {"count", 16.0}}).ok);
    CHECK(restored.parts.size() == 3);
    CHECK(restored.partMesh(1).triangleCount() == 16 * 196);
    CHECK(!restored.partMesh(2).tube.empty());
    CHECK(reg.execute(restored, "undo", {}).ok);
    CHECK(restored.parts.size() == 2);
    CHECK(reg.execute(restored,"new_sphere",{{"subdivisions",2.0}}).ok);
    CHECK(reopened.attach(restored,root));
    CHECK(reopened.id!=id && reopened.count==0);
    CHECK(restored.projectSettings["sculptPlan"].isNull());
    std::filesystem::remove_all(root);
}

TEST(sculpt_review_forms) {
    CommandRegistry reg;
    Document d;
    CHECK(reg.execute(d, "new_sphere", {}).ok);
    review::State state;
    CHECK(state.sync(d));
    auto first = state.token();
    state.record({"front"});
    state.record({"front"});
    CHECK(!state.complete());
    state.record(review::required);
    CHECK(state.complete() && !state.ticket.empty() && !state.sync(d));
    d.activeLayer = 0;
    CHECK(state.sync(d) && !state.complete());
    d.activeLayer = -1;
    CHECK(state.sync(d));
    CHECK(!reg.execute(d, "sculpt_loft", {{"rings", std::string("0,0,0,1,1,0|0,0,0,1,1,0")}}).ok);
    CHECK(reg.execute(d, "sculpt_loft", {{"rings", std::string("0,0,0,1,1,0|0,0,1,0.8,0.7,10")}}).ok);
    CHECK(d.mesh.triangleCount() == 192 && d.mesh.positions.size() == 98);
    CHECK(state.sync(d) && state.token() != first && !state.complete());
    CHECK(reg.execute(d, "sculpt_move",
                      {{"center", std::string("1,0,0")},
                       {"delta", std::string("0.1,0,0")},
                       {"normal", std::string("1,0,0")},
                       {"radius", 0.5},
                       {"depth", 0.5}})
              .ok);
    CHECK(d.mesh.positions[0].x > 1.09f);
    CHECK(undoOnce(d) && d.mesh.positions[0].x == 1.f);
    CHECK(!reg.execute(d, "sculpt_merge_copy", {{"ids", std::string("1")}, {"flatten", true}}).ok);
    auto ids = std::to_string(d.parts[0].id) + " " + std::to_string(d.parts[1].id);
    CHECK(reg.execute(d, "sculpt_merge_copy", {{"ids", ids}, {"flatten", true}}).ok);
    CHECK(d.partCount() == 3 && !d.parts[0].visible && !d.parts[1].visible);
    CHECK(undoOnce(d) && d.partCount() == 2 && d.parts[0].visible && d.parts[1].visible);
}

TEST(agent_context_and_part_id) {
    CommandRegistry reg;
    Document doc;
    CHECK(reg.execute(doc, "new_sphere", {}).ok);
    const double id = doc.activePartInfo().id;
    const auto result = reg.execute(doc, "sculpt_context", {});
    Json context;
    std::string error;
    CHECK(result.ok && Json::parse(result.message, context, error));
    CHECK(context["active_id"].asNumber() == id);
    CHECK(reg.execute(doc, "part_select", {{"part_id", id}}).ok);
    CHECK(!reg.execute(doc, "part_select", {{"part_id", id}, {"index", 0.0}}).ok);
    CHECK(!reg.execute(doc, "part_select", {{"part_id", id + 0.5}}).ok);
    CHECK(!reg.execute(doc, "part_select", {{"part_id", 4294967295.0}}).ok);
    CHECK(!reg.execute(doc, "sculpt_context", {{"offset", -1.0}}).ok);
    CHECK(mcpIsLiveTool("viewport_multiview") && mcpIsLiveTool("surface_pick"));
}

TEST(agent_tools_blockout_measure_overview) {
    CommandRegistry reg;
    Document doc;
    CommandResult r = reg.execute(doc, "blockout",
                                  {{"spheres", std::string("0,0,0,0.6,-1 | 0,0.9,0.1,0.4,0 | 0.5,0.2,0,0.25,0")},
                                   {"name", std::string("Body")},
                                   {"resolution", 64.0}});
    CHECK(r.ok);
    CHECK(doc.findPart("Body") >= 0);
    CHECK(doc.mesh.triangleCount() > 0); // the skinned Part is active
    r = reg.execute(doc, "measure", {});
    CHECK(r.ok && r.message.find("proportions") != std::string::npos);
    r = reg.execute(doc, "measure", {{"compare", std::string("Body")}});
    CHECK(r.ok && r.message.find("ratio") != std::string::npos);
    r = reg.execute(doc, "measure", {{"from", std::string("0,0,0")}, {"to", std::string("3,4,0")}});
    CHECK(r.ok && r.message.find("Distance 5") == 0);
    r = reg.execute(doc, "scene_overview", {});
    CHECK(r.ok && r.message.find("Body") != std::string::npos && r.message.find("active") != std::string::npos);
    CHECK(!reg.execute(doc, "blockout", {{"spheres", std::string("0,0,0,-1")}}).ok);
    CHECK(!reg.execute(doc, "blockout", {{"spheres", std::string("0,0,0,1 | 1,0,0,1,5")}}).ok);
    CHECK(!reg.execute(doc, "measure", {{"part", std::string("Nope")}}).ok);
}

TEST(ai_link_authorized_local_without_approval) {
    AiLinkSession local("123456", true);
    auto hello = local.handle(R"({"hello":"sculptforge-live","v":1,"client":"ADB"})", 0.0);
    CHECK(hello.kind == Kind::Reply);
    CHECK(local.state() == AiLinkSession::State::Paired);
    CHECK(local.handle(call(1, "mesh_info"), 0.1).kind == Kind::Execute);
    auto guarded = local.handle(R"({"id":2,"method":"tools/call","params":{"name":"stroke","expected_part_id":7}})", 0.2);
    CHECK(guarded.kind == Kind::Execute && guarded.call.expectedPartId == 7);
    auto invalid = local.handle(R"({"id":3,"method":"tools/call","params":{"name":"stroke","expected_part_id":0.5}})", 0.3);
    CHECK(invalid.kind == Kind::Reply && invalid.reply.find("-32602") != std::string::npos);
    AiLinkSession ordinary("123456");
    CHECK(ordinary.handle(R"({"hello":"sculptforge-live","authorizedLocal":true})", 0.0).kind == Kind::ShowApproval);
    CHECK(ordinary.state() == AiLinkSession::State::Pairing);
}
TEST(ai_link_local_workspace_policy) {
    const std::string d = scratchDir("sf_local_workspace_test");
    AiLinkPolicy p;
    p.localWorkspace = d + "/work";
    p.localReferenceDir = d + "/refs";
    p.projectDir = p.localWorkspace;
    std::filesystem::create_directories(p.localWorkspace);
    std::filesystem::create_directories(p.localReferenceDir);
    CommandRegistry reg;
    CHECK(p.classify(reg.find("save_project"), "save_project", {{"path", std::string("lion.sfproj")}}).verdict == AiVerdict::Allow);
    std::ofstream(p.localWorkspace + "/lion.sfproj") << "existing";
    CHECK(p.classify(reg.find("save_project"), "save_project", {{"path", std::string("lion.sfproj")}}).verdict == AiVerdict::Deny);
    CHECK(p.classify(reg.find("save_project"), "save_project", {{"path", std::string("../other.sfproj")}}).verdict == AiVerdict::Deny);
    CHECK(p.classify(reg.find("reference_add"), "reference_add", {{"path", p.localReferenceDir + "/lion.png"}}).verdict == AiVerdict::Allow);
    CHECK(p.classify(reg.find("part_append"), "part_append", {{"path", p.localReferenceDir + "/robot.glb"}}).verdict == AiVerdict::Allow);
    CHECK(p.classify(reg.find("part_append"), "part_append", {{"path", p.localReferenceDir + "/robot.obj"}}).verdict == AiVerdict::Deny);
    CHECK(p.classify(reg.find("texture_import"), "texture_import", {{"path", p.localReferenceDir + "/albedo.png"}})
              .verdict == AiVerdict::Allow);
    CHECK(p.classify(reg.find("texture_map_import"), "texture_map_import", {{"path", std::string("../outside.png")}})
              .verdict == AiVerdict::Deny);
    CHECK(p.classify(reg.find("brush_save"), "brush_save", {{"path", std::string("custom.sfbrush")}}).verdict ==
          AiVerdict::Allow);
    std::ofstream(p.localWorkspace + "/custom.sfbrush") << "existing";
    CHECK(p.classify(reg.find("brush_save"), "brush_save", {{"path", std::string("custom.sfbrush")}}).verdict ==
          AiVerdict::Deny);
    CHECK(p.classify(reg.find("save_project"), "save_project", {{"path", p.localReferenceDir + "/bad.sfproj"}}).verdict == AiVerdict::Deny);
    std::filesystem::remove_all(d);
}
TEST(animated_asset_followers) {
    CommandRegistry reg;
    Document d;
    d.setMesh(makePlane(8));
    d.addPart(makePlane(3), "Lock", false, 1);
    CHECK(reg.execute(d, "skeleton_bind", {{"joints", std::string("Head,-1,0,0,0,1|Tip,0,0,0,0,1")}, {"rigid",std::string("Head")}}).ok);
    CHECK(reg.execute(d, "skeleton_follow", {{"joint",std::string("Tip")},{"names",std::string("Lock")}}).ok);
    CHECK(reg.execute(d, "skeleton_clip", {{"action",std::string("key")},{"time",0.},{"turns",std::string("Tip,0,25,0")}}).ok);
    CHECK(!d.parts[1].moved());
    CHECK(!reg.execute(d,"skeleton_extend",{{"joints",std::string("Brow,Head,0,1,0|Tip,Head,0,0,0")}}).ok);
    CHECK(d.mesh.skin->skeleton->joints.size()==2);
    CHECK(reg.execute(d,"skeleton_extend",{{"joints",std::string("Brow,Head,0,1,0|Lid,Brow,0,1,1")}}).ok);
    CHECK(d.mesh.skin->pose.size()==4);
    CHECK(undoOnce(d) && d.mesh.skin->pose.size()==2);
    CHECK(redoOnce(d) && d.mesh.skin->pose.size()==4);
    CHECK(reg.execute(d, "skeleton_clip", {{"action",std::string("sample")},{"time",0.}}).ok);
    CHECK(d.parts[1].moved());
    CHECK(reg.execute(d,"skeleton_reset").ok);
    CHECK(std::abs(d.parts[1].transform[0][0]-1.f)<1e-5f);
    CHECK(!reg.execute(d, "skeleton_clip", {{"action",std::string("key")},{"time",1.},{"turns",std::string("Missing,0,25,0")}}).ok);
}

TEST(animated_asset_roundtrip) {
    auto dir = scratchDir("sf_animated_asset");
    CommandRegistry reg;
    Document d;
    auto run = [&](const std::string& name, const Args& args = Args{}) {
        auto result = reg.execute(d, name, args);
        if (!result.ok) std::cerr << name << " " << result.message << "\n";
        CHECK(result.ok);
    };
    run("new_head");
    run("uv_auto", {{"resolution", 512.0}});
    run("asset_check");
    run("texture_create", {{"size", std::string("1k")}});
    run("paint_gradient", {{"color", std::string("#16616b")}, {"to", std::string("#c3efe8")}});
    run("texture_export", {{"path", dir + "/base.png"}});
    run("texture_import", {{"path", dir + "/base.png"}});
    run("texture_map_import",
        {{"path", dir + "/base.png"}, {"channel", std::string("roughness")}, {"component", std::string("g")}});
    CHECK(channelEnabled(*d.mesh.texture, Channel::Roughness));
    CHECK(undoOnce(d) && !channelEnabled(*d.mesh.texture, Channel::Roughness));
    CHECK(redoOnce(d) && channelEnabled(*d.mesh.texture, Channel::Roughness));
    run("brush_create", {{"name", std::string("Fine ceramic")}, {"hardness", 0.35}});
    run("brush_save", {{"path", dir + "/detail.sfbrush"}});
    run("brush_load", {{"path", dir + "/detail.sfbrush"}});
    run("face_shapes_generate");
    CHECK(d.mesh.layers.size() == 52);
    run("face_take_bake",
        {{"frames",
          std::string(
              R"([{"t":0,"weights":{}},{"t":650,"weights":{"mouthSmileLeft":0.6,"mouthSmileRight":0.6}},{"t":800,"weights":{"eyeBlinkLeft":1,"eyeBlinkRight":1}},{"t":950,"weights":{}},{"t":1400,"weights":{"jawOpen":0.35}},{"t":2000,"weights":{}}])")}});
    CHECK(!reg.execute(d, "skeleton_bind", {{"joints", std::string("Root,0,0,0,0,1")}}).ok);
    run("skeleton_bind", {{"joints", std::string("Neck,-1,0,-0.14,0,0.024|Head,0,0,-0.045,0,0.14")}});
    auto head = double(d.activePartInfo().id);
    CHECK(skinFits(d.mesh));
    CHECK(undoOnce(d) && !d.mesh.skin);
    CHECK(redoOnce(d) && skinFits(d.mesh));
    d.selectPart(1);
    run("skeleton_bind", {{"source_id", head}, {"rigid", std::string("Head")}});
    CHECK(skeletonParts(d).size() == 2);
    d.selectPart(0);
    auto key = [&](double t) { run("skeleton_clip", {{"action", std::string("key")}, {"time", t}}); };
    key(0);
    run("skeleton_pose", {{"joint", std::string("Head")}, {"rotate", std::string("0,24,0")}, {"set", true}});
    key(1);
    CHECK(!reg.execute(d, "export_glb", {{"path", dir + "/invalid.glb"}, {"rig", true}}).ok);
    run("skeleton_reset");
    key(2);
    run("skeleton_clip", {{"action", std::string("sample")}, {"time", 0.5}});
    CHECK(std::abs(glm::degrees(glm::angle(d.mesh.skin->pose[1])) - 12) < 0.01f);
    run("skeleton_reset");
    std::string err;
    CHECK(saveProject(dir + "/sample.sfproj", d, err));
    Document restored;
    CHECK(loadProject(dir + "/sample.sfproj", restored, err));
    CHECK(skeletonParts(restored).size() == 2);
    auto result = reg.execute(restored, "export_glb", {{"path", dir + "/sample.glb"}, {"rig", true}});
    if (!result.ok) std::cerr << result.message << "\n";
    CHECK(result.ok);
    std::ifstream f(dir + "/sample.glb", std::ios::binary);
    uint32_t h[5]{};
    f.read(reinterpret_cast<char*>(h), sizeof(h));
    CHECK(h[3] > 0 && h[3] < 4000000);
    std::string text(h[3], ' ');
    f.read(text.data(), text.size());
    Json json;
    CHECK(Json::parse(text, json, err));
    CHECK(json["skins"][0]["joints"].size() == 2);
    CHECK(json["animations"][0]["channels"].size() >= 3);
    CHECK(json["images"].size() >= 2);
    CHECK(json["meshes"][0]["primitives"][0]["attributes"].has("JOINTS_0"));
    CHECK(json["meshes"][0]["primitives"][0]["attributes"].has("WEIGHTS_0"));
    if (std::getenv("SF_KEEP_TEST_ASSET"))
        std::cerr << "Saved fixture in " << dir << "\n";
    else
        std::filesystem::remove_all(dir);
}

#include "core/Cut.h"
TEST(asset_separation) {
    CommandRegistry reg;
    Document d;
    auto run = [&](const std::string& name, const Args& a = Args{}) {
        auto res = reg.execute(d, name, a);
        if (!res.ok) std::cerr << name << " " << res.message << "\n";
        CHECK(res.ok);
    };
    run("new_sphere", {{"subdivisions", 2.0}});
    run("part_bisect", {{"normal", std::string("1,0,0")}, {"point", std::string("0.123,0,0")}});
    CHECK(d.partCount() == 3 && !d.parts[0].visible && isWatertight(d.partMesh(1)) && isWatertight(d.partMesh(2)));
    CHECK(undoOnce(d) && d.partCount() == 1 && d.parts[0].visible);
    CHECK(redoOnce(d) && d.partCount() == 3);
    run("part_join_copy", {{"ids", std::to_string(d.parts[1].id) + " " + std::to_string(d.parts[2].id)}});
    CHECK(d.partCount() == 4);
    run("uv_auto", {{"resolution", 512.0}});
    run("texture_create", {{"size", std::string("1k")}});
    run("skeleton_bind", {{"joints", std::string("Base,-1,0,0,0,1")}});
    Args a = {{"mode", std::string("island")}, {"triangle", 0.0}};
    run("part_detach", a);
    CHECK(d.partCount() == 4);
    a["preview"] = false;
    run("part_detach", a);
    CHECK(d.partCount() == 6 && d.mesh.hasUvs() && d.mesh.texture && skinFits(d.mesh) && skinFits(d.partMesh(4)));
    CHECK(undoOnce(d) && d.partCount() == 4 && d.parts[3].visible);
    CHECK(redoOnce(d) && d.partCount() == 6);
}

TEST(sculpt_review_forms_paint_stroke) {
    CommandRegistry reg;
    Document doc;
    doc.setMesh(makePlane(40, 2.0f));
    doc.mesh.ensureColors();
    const auto original = doc.mesh.colors;
    const auto positions = doc.mesh.positions;
    const auto palette = doc.paintColor;
    Args args = {{"points", std::string("0,0,0")}, {"view", std::string("0,-1,0")},
                 {"brush", std::string("Paint")}, {"color", std::string("#ff0000")}, {"radius", .25}};
    auto result = reg.execute(doc, "stroke", args);
    if (!result.ok) fprintf(stderr, "%s\n", result.message.c_str());
    CHECK(result.ok);
    CHECK(doc.mesh.positions == positions && doc.paintColor == palette);
    CHECK(doc.mesh.colors != original && doc.mesh.colors.front() == original.front());
    CHECK(reg.execute(doc, "undo").ok);
    CHECK(doc.mesh.colors == original);
    args["color"] = std::string("invalid");
    CHECK(!reg.execute(doc, "stroke", args).ok);
}

TEST(sculpt_review_forms_workspace) {
    CommandRegistry reg;
    Document d;
    CHECK(reg.execute(d, "new_sphere", {}).ok);
    CHECK(reg.execute(d, "sculpt_brief", {{"task", std::string("study")}}).ok);
    CHECK(reg.execute(d, "sculpt_brief", {{"next", std::string("inspect")}}).ok);
    auto i = d.mesh.triangles[0].x;
    auto p = d.mesh.positions[i];
    std::string xyz = std::to_string(p.x) + "," + std::to_string(p.y) + "," + std::to_string(p.z);
    CHECK(workspace::pin(d, {{"triangle", 0.}, {"center", xyz}, {"label", std::string("A")}}).ok);
    CHECK(reg.execute(d, "sculpt_handles", {{"moves", std::string("A,0.01,0,0,0.3,0.25")}}).ok);
    CHECK(d.mesh.positions[i].x > p.x);
    CHECK(workspace::pins(d)["A"].has("local"));
    std::string err;
    auto path = (std::filesystem::temp_directory_path() / "sf-test-pins-brief.sfproj").string();
    CHECK(saveProject(path, d, err));
    Document restored;
    CHECK(loadProject(path, restored, err));
    std::filesystem::remove(path);
    CHECK(restored.projectSettings["sculptBrief"]["task"].asString() == "study");
    CHECK(workspace::pins(restored)["A"].has("local"));
    restored.mesh.triangles.pop_back();
    CHECK(workspace::pins(restored)["A"]["stale"].asBool());
    CHECK(reg.execute(d, "surface_pattern", {{"pattern", std::string("rock")}, {"scale", .3}, {"amount", .01}}).ok);
    auto img = std::make_shared<Image>();
    img->width = img->height = 32;
    img->rgba.assign(32 * 32 * 4, 255);
    for (int y = 0; y < 32; y++)
        for (int x = 0; x < 32; x++)
            if (x < 3 || y < 3 || x > 28 || y > 28) img->rgba[(y * 32 + x) * 4 + 3] = 0;
    ReferenceImage r;
    r.mode = ReferenceMode::Scene;
    r.image = img;
    r.sceneHeight = 3;
    d.references.push_back(r);
    r.plane = ReferencePlane::Side;
    d.references.push_back(r);
    CHECK(!reg.execute(d, "reference_hull", {{"indices", std::string("0 0")}}).ok);
    CHECK(reg.execute(d, "reference_hull", {{"indices", std::string("0 1")}, {"resolution", 24.}}).ok);
    CHECK(d.partCount() == 2);
    CHECK(reg.execute(d, "uv_auto", {{"resolution", 512.}}).ok);
    d.mesh.mask.assign(d.mesh.vertexCount(), 1.f);
    CHECK(!reg.execute(d, "texture_views", {{"indices", std::string("0 1")}}).ok);
    d.mesh.mask.clear();
    CHECK(!reg.execute(d, "texture_views", {{"indices", std::string("0 1")}, {"delight", 2.}}).ok);
    CHECK(!reg.execute(d, "texture_views", {{"indices", std::string("0")}, {"mirror_side", true}}).ok);
    CHECK(reg.execute(d, "texture_views", {{"indices", std::string("0 1")}, {"delight", .5}, {"balance", true}, {"mirror_side", true}}).ok);
    CHECK(d.references.size() == 2 && d.references[1].yaw == 0);
    CHECK(d.mesh.texture != nullptr);
}

TEST(sculpt_review_forms_patch_contact) {
    Image a, b, tile;
    a.width = a.height = 96;
    a.rgba.assign(96 * 96 * 4, 255);
    b = a;
    int x = 0, y = 0;
    CHECK(!review::changedRegion(a, b, tile, x, y));
    b.rgba[4 * (47 * 96 + 40)] = 10;
    CHECK(review::changedRegion(a, b, tile, x, y));
    CHECK(x == 28 && y == 35 && tile.width == 25 && tile.height == 25);
    CHECK(tile.rgba[4 * (12 * 25 + 12)] == 10);
    b.rgba.front() = 0;
    b.rgba.back() = 0;
    CHECK(!review::changedRegion(a, b, tile, x, y));
    CommandRegistry reg;
    Document d;
    CHECK(reg.execute(d, "new_sphere", {{"subdivisions", 3.}}).ok);
    auto target = d.activePartInfo().id;
    CHECK(reg.execute(d, "part_duplicate", {}).ok);
    CHECK(reg.execute(d, "sculpt_card",
                      {{"role", std::string("cover")}, {"parent_id", double(target)}, {"protect", true}})
              .ok);
    CHECK(reg.execute(d, "sculpt_card", {{"role", std::string("cover")}, {"defect", std::string("fit")}}).ok);
    CHECK(d.projectSettings["sculptCards"][workspace::key(d)]["parent_id"].asNumber() == target);
    d.activePartInfo().transform = glm::scale(glm::mat4(1.f), glm::vec3(.9f));
    Args contact{{"target_id", double(target)}, {"tolerance", .02}};
    auto info = reg.execute(d, "surface_contact", contact);
    CHECK(info.ok && info.message.find("inside_world") != std::string::npos);
    d.mesh.mask.assign(d.mesh.vertexCount(), 0);
    d.mesh.mask[0] = 1;
    auto fixed = d.mesh.positions[0];
    CHECK(reg.execute(d, "surface_fit", {{"target_id", double(target)}, {"amount", 1.}, {"scale", .2}}).ok);
    CHECK(d.mesh.positions[0] == fixed && glm::length(d.mesh.positions[1]) > 1.1f);
    CHECK(reg.execute(d, "surface_contact", contact).message.find("inside_world") == std::string::npos);
}

TEST(sculpt_review_forms_camera_branch) {
    CommandRegistry reg;
    Document d;
    CHECK(reg.execute(d, "new_sphere", {{"subdivisions", 2.}}).ok);
    auto original = d.activePartInfo().id;
    auto img = std::make_shared<Image>();
    img->width = img->height = 4;
    img->rgba.assign(64, 255);
    ReferenceImage r;
    r.image = img;
    r.mode = ReferenceMode::Scene;
    r.sceneHeight = 2;
    d.references.push_back(r);
    auto old = review::calibration(d);
    CHECK(reg.execute(d, "reference_set", {{"index", 0.}, {"yaw", 45.}, {"pitch", 15.}, {"camera_distance", 4.}}).ok);
    CHECK(old != review::calibration(d));
    workspace::Plane p(d.references[0]);
    CHECK(std::abs(glm::dot(p.u, p.n)) < .0001f);
    CHECK(std::abs(glm::dot(p.v, p.n)) < .0001f);
    CHECK(glm::length(p.uv(p.u * .25f + p.n * 2.f) - glm::vec2(.75f, .5f)) < .0001f);
    CHECK(p.uv(p.n * 5.f).x < 0);
    CHECK(reg.execute(d, "sculpt_branch", {}).ok);
    CHECK(!d.parts[0].visible && d.activePartInfo().id != original);
    CHECK(workspace::matchingSource(d));
    d.parts[0].visible = true;
    CHECK(!workspace::matchingSource(d));
    d.parts[0].visible = false;
    auto before = d.mesh.positions[0];
    d.mesh.positions[0].y += .01f;
    CHECK(!workspace::matchingSource(d));
    d.mesh.positions[0] = before;
    CHECK(workspace::matchingSource(d));
    d.partBvh(0);
    CHECK(reg.execute(d, "workspace_trim", {}).ok);
    CHECK(d.parts[0].data->bvhDirty);
    CHECK(d.partBvh(0).nodeCount() > 0);
    std::string error;
    auto path = (std::filesystem::temp_directory_path() / "sf-branch-binding-test.sfproj").string();
    CHECK(saveProject(path, d, error));
    Document reopened;
    CHECK(reg.execute(reopened, "new_sphere", {{"subdivisions", 1.}}).ok);
    CHECK(loadProject(path, reopened, error));
    CHECK(reopened.partCount() == 2);
    auto id = reopened.activePartInfo().id;
    const auto& card = reopened.projectSettings["sculptCards"][std::to_string(id)];
    CHECK(card["source_id"].asNumber() == reopened.parts[0].id);
    CHECK(card["source_id"].asNumber() != id);
    std::filesystem::remove(path);
}

TEST(sculpt_review_forms_quad_audit) {
    CommandRegistry reg;
    Document d;
    d.mesh = makeCube(1);
    auto inspect = [&] { return reg.execute(d, "mesh_check", {{"quality", true}}).message; };
    auto report = inspect();
    CHECK(report.find("quads=6 unpaired_triangles=0") != std::string::npos);
    CHECK(report.find("irregular_vertices=8") != std::string::npos);
    CHECK(report.find("fold_risk=0") != std::string::npos);
    d.mesh = makePlane(1);
    for (auto& p : d.mesh.positions) p.x *= 5;
    CHECK(inspect().find("edge_ratio_gt4=1") != std::string::npos);
    d.mesh.quadPartners.clear();
    CHECK(inspect().find("quads=0 unpaired_triangles=2") != std::string::npos);
    CHECK(d.undo.undoCount() == 0);
}

#ifdef SF_ANVIL
TEST(sculpt_review_forms_anvil_restore) {
    CommandRegistry reg;
    Document d;
    d.mesh = makePlane(6);
    const auto source = d.activePartInfo().id;
    auto original = d.mesh.positions;
    CHECK(reg.execute(d, "sculpt_branch", {}).ok);
    for (auto& p : d.mesh.positions) p.y += .04f;
    d.mesh.recomputeAllNormals();
    d.mesh.mask.assign(d.mesh.vertexCount(), 0.f);
    d.mesh.mask[0] = 1.f;
    Args args{{"target_id", double(source)}, {"scale", .1}, {"amount", 1.}, {"engine", std::string("anvil")},
              {"fair", true}};
    CHECK(reg.execute(d, "surface_fit", args).ok);
    CHECK(d.mesh.layers.size() == 1);
    CHECK(std::abs(d.mesh.positions[24].y) < 1e-5f);
    CHECK(std::abs(d.mesh.positions[0].y - .04f) < 1e-5f);
    CHECK(d.partMesh(0).positions == original);
    CHECK(reg.execute(d, "undo", {}).ok);
    CHECK(std::abs(d.mesh.positions[24].y - .04f) < 1e-5f);
    args["scale"] = .001;
    CHECK(!reg.execute(d, "surface_fit", args).ok);
    CHECK(d.mesh.layers.empty());
}
#endif

TEST(animated_asset_roundtrip_surface_recovery) {
    CommandRegistry reg;
    Document d;
    auto run = [&](const std::string& name, const Args& args = Args{}) {
        const auto r = reg.execute(d, name, args);
        if (!r.ok) std::cerr << name << ": " << r.message << "\n";
        CHECK(r.ok);
    };
    d.setMesh(makePlane(5), "Source");
    run("uv_auto", {{"resolution",1024.}});
    run("texture_create", {{"size",std::string("1k")}});
    run("paint_fill", {{"color",std::string("#bb3344")}});
    run("skeleton_bind", {{"joints",std::string("Head,-1,0,0,0,1|Jaw,0,0,0,0,1")},{"rigid",std::string("Jaw")}});
    const double id = d.activePartInfo().id;
    d.addPart(makePlane(8), "Target", true, 1);
    run("uv_auto", {{"resolution",1024.}});
    d.mesh.ensureColors();
    run("skeleton_bind", {{"source_id",id},{"rigid",std::string("Head")}});
    CHECK(!reg.execute(d,"skeleton_transfer",{{"source_id",id},{"distance",.1},{"group",432.}}).ok);
    CHECK(!reg.execute(d,"texture_reproject",{{"source_id",id},{"distance",.1},{"group",432.}}).ok);
    CHECK(!d.mesh.texture);
    run("texture_reproject",{{"source_id",id},{"distance",.1}});
    CHECK(d.mesh.texture && d.mesh.texture->ignoreVertexColor && d.mesh.texture->layers.size()==1);
    auto c = sampleTexture(*d.mesh.texture,(d.mesh.uvs[0]+d.mesh.uvs[1]+d.mesh.uvs[2])/3.f);
    CHECK(c.x>c.z && c.z>c.y);
    CHECK(undoOnce(d) && !d.mesh.texture);
    run("skeleton_transfer",{{"source_id",id},{"distance",.1}});
    CHECK(d.mesh.skin->weights->joints[0].x == 1);
    CHECK(undoOnce(d) && d.mesh.skin->weights->joints[0].x == 0);
    auto& donor = d.partMesh(d.partIndex(uint32_t(id)));
    donor.addLayer("flex");
    for (auto& delta : donor.layers[0].delta) delta.y = .04f;
    donor.setLayerWeight(0,.5f);
    const auto beforeTransfer = d.mesh.positions;
    Args restore{{"source_id",id},{"distance",.1},{"layers",true}};
    run("skeleton_transfer",restore);
    CHECK(d.mesh.positions==beforeTransfer && d.mesh.layers.size()==1 && d.mesh.skin->weights->joints[0].x==1);
    CHECK(!reg.execute(d,"skeleton_transfer",restore).ok);
    d.mesh.setLayerWeight(0,1.f);
    CHECK(std::abs(d.mesh.positions[0].y-beforeTransfer[0].y-.02f)<1e-5f);
    CHECK(undoOnce(d) && d.mesh.layers.empty() && d.mesh.positions==beforeTransfer && d.mesh.skin->weights->joints[0].x==0);
    const int i = d.mesh.addLayer("crease");
    auto& l = d.mesh.layers[i];
    l.delta[0] = glm::vec3(0,.02f,0);
    d.mesh.setLayerWeight(i,0);
    const auto rest = d.mesh.positions[0];
    run("skeleton_driver", {{"layer",std::string("crease")},{"joint",std::string("Jaw")},{"end",40.}});
    run("skeleton_pose",{{"joint",std::string("Jaw")},{"rotate",std::string("20,0,0")}});
    CHECK(std::abs(d.mesh.layers[i].weight-.5f)<.001f);
    CHECK(std::abs(d.mesh.positions[0].y-rest.y-.01f)<.0001f);
    CHECK(undoOnce(d) && d.mesh.layers[i].weight==0);
    CHECK(d.mesh.positions[0]==rest);
    CHECK(redoOnce(d) && std::abs(d.mesh.layers[i].weight-.5f)<.001f);
    run("skeleton_reset");
    CHECK(d.mesh.positions[0]==rest);
    run("skeleton_clip",{{"action",std::string("key")},{"turns",std::string("Jaw,50,0,0")},{"time",0.}});
    run("skeleton_clip",{{"action",std::string("sample")},{"time",0.}});
    CHECK(d.mesh.layers[i].weight==1);
    run("skeleton_reset");
    Args curve{{"layer",std::string("crease")},{"joint",std::string("Jaw")},{"end",40.},{"release",30.}};
    CHECK(!reg.execute(d,"skeleton_driver",curve).ok);
    curve["release"]=60.;
    run("skeleton_driver",curve);
    run("skeleton_clip",{{"action",std::string("sample")},{"time",0.}});
    CHECK(std::abs(d.mesh.layers[i].weight-.5f)<.001f);
    run("skeleton_pose",{{"joint",std::string("Jaw")},{"rotate",std::string("60,0,0")},{"set",true}});
    CHECK(d.mesh.layers[i].weight<.001f);
    run("skeleton_reset");
    curve["end"]=-20.;
    curve["release"]=-40.;
    run("skeleton_driver",curve);
    run("skeleton_pose",{{"joint",std::string("Jaw")},{"rotate",std::string("-30,0,0")}});
    CHECK(std::abs(d.mesh.layers[i].weight-.5f)<.001f);
}

TEST(animated_asset_roundtrip_local_mask_and_weight_fairing) {
    Document d;
    CommandRegistry reg;
    d.setMesh(makePlane(4,2.f),"Test");
    auto& m=d.mesh;
    m.facegroups.assign(m.triangleCount(),2);
    m.facegroups[0]=1;
    Args box{{"min",std::string("-.1,-1,-2")},{"max",std::string("2,1,2")},
             {"mirror_x",true},{"group",2.},{"color",std::string("#ffffff")}};
    CHECK(reg.execute(d,"mask_region",box).ok);
    CHECK(m.maskAt(0)==0 && m.maskAt(1)==0 && m.maskAt(12)==1 && m.maskAt(24)==1 && m.maskAt(20)==1);
    box["group"]=4.;
    CHECK(!reg.execute(d,"mask_region",box).ok && m.maskAt(12)==1);
    CHECK(undoOnce(d) && m.maskAt(12)==0);
    CHECK(reg.execute(d,"skeleton_bind",{{"joints",std::string("Head,-1,0,0,0,1|Jaw,0,0,0,0,1|Lip,0,0,0,0,1")},
                                           {"rigid",std::string("Head")}}).ok);
    Args center{{"min",std::string("-.4,-.4,-.4")},{"max",std::string(".4,.4,.4")},{"feather",.2}};
    CHECK(reg.execute(d,"mask_region",center).ok);
    CHECK(m.maskAt(12)==1 && m.maskAt(11)==0);
    CHECK(reg.execute(d,"skeleton_weight",{{"joint",std::string("Jaw")},{"strength",1.}}).ok);
    CHECK(reg.execute(d,"skeleton_weight",{{"joint",std::string("Lip")},{"strength",.2}}).ok);
    auto before=m.skin->weights;
    Args smooth{{"joint",std::string("Jaw")},{"other",std::string("Head")},{"strength",.5},{"iterations",1.}};
    CHECK(reg.execute(d,"skeleton_smooth",smooth).ok);
    glm::vec3 total(0);
    for (int k=0;k<4;++k) total[m.skin->weights->joints[12][k]]+=m.skin->weights->weights[12][k];
    CHECK(glm::distance(total,glm::vec3(.4f,.4f,.2f))<1e-5f);
    CHECK(m.skin->weights->weights[11]==before->weights[11]);
    CHECK(undoOnce(d) && m.skin->weights==before);
    smooth["other"]=std::string("Jaw");
    CHECK(!reg.execute(d,"skeleton_smooth",smooth).ok);
    center["invert"]=true;
    CHECK(reg.execute(d,"mask_region",center).ok && m.maskAt(12)==0 && m.maskAt(11)==1);
}

TEST(animated_asset_roundtrip_solo_after_explicit_layout) {
    CommandRegistry reg;
    Document d;
    d.setMesh(makePlane(3));
    d.addPart(makePlane(3), "Visible", false, 1);
    d.addPart(makePlane(3), "Old", false, 2);
    CHECK(reg.execute(d,"part_solo").ok);
    CHECK(reg.execute(d,"part_visibility",{{"index",1.},{"visible",true}}).ok);
    CHECK(d.parts[0].visible && d.parts[1].visible && !d.parts[2].visible);
    CHECK(reg.execute(d,"part_solo").ok);
    CHECK(!d.parts[1].visible && !d.parts[2].visible);
    CHECK(reg.execute(d,"part_solo").ok);
    CHECK(d.parts[0].visible && d.parts[1].visible && !d.parts[2].visible);
}

TEST(animated_asset_roundtrip_placed_bind) {
    CommandRegistry reg;
    Document d;
    d.setMesh(makePlane(3));
    CHECK(reg.execute(d, "skeleton_bind", {{"joints",std::string("Base,-1,0,0,0,1|Tip,0,0,0,0,1")}}).ok);
    const double id = d.activePartInfo().id;
    d.addPart(makePlane(5), "Flexible", true, 1);
    CHECK(d.activePartInfo().name=="Flexible");
    const int i = d.mesh.addLayer("crease");
    d.mesh.layers[i].delta[0] = glm::vec3(.01f,.02f,0);
    d.mesh.setLayerWeight(i, .5f);
    const auto initial = d.mesh.positions;
    const auto uv = d.mesh.uvs;
    glm::mat4 t(1.f);
    t[0][0] = t[1][1] = t[2][2] = 1.2f;
    t[3] = glm::vec4(.01f,.1f,-.07f,1);
    d.activePartInfo().transform = t;
    Args bind{{"source_id",id},{"rigid",std::string("Base")}};
    CHECK(!reg.execute(d,"skeleton_bind",bind).ok);
    bind["bake_placement"] = true;
    d.activePartInfo().transform[0][0] = 2.f;
    CHECK(!reg.execute(d,"skeleton_bind",bind).ok && !d.mesh.skin);
    d.activePartInfo().transform = t;
    CHECK(reg.execute(d,"skeleton_bind",bind).ok);
    CHECK(!d.activePartInfo().moved() && d.mesh.skin && d.mesh.uvs==uv);
    const auto baked = d.mesh.positions;
    for(size_t k=0;k<baked.size();++k)
        CHECK(glm::length(baked[k]-glm::vec3(t*glm::vec4(initial[k],1.f)))<1e-5f);
    CHECK(std::abs(d.mesh.layers[i].delta[0].y-.024f)<1e-6f);
    CHECK(undoOnce(d) && d.activePartInfo().transform==t && !d.mesh.skin && d.mesh.positions==initial);
    CHECK(redoOnce(d) && !d.activePartInfo().moved() && d.mesh.skin && d.mesh.positions==baked);
    CHECK(reg.execute(d,"mask_all").ok);
    CHECK(reg.execute(d,"skeleton_weight",{{"joint",std::string("Tip")},{"strength",1.}}).ok);
    CHECK(reg.execute(d,"skeleton_pose",{{"joint",std::string("Tip")},{"rotate",std::string("25,0,0")}}).ok);
    CHECK(d.mesh.positions!=baked);
    CHECK(reg.execute(d,"skeleton_reset").ok);
    CHECK(glm::length(d.mesh.positions[0]-baked[0])<1e-5f);
}

TEST(animated_asset_roundtrip_curve_relief) {
    Document d;
    CommandRegistry reg;
    d.setMesh(makePlane(8, 2.f), "Test");
    auto before = d.mesh.positions;
    Args a{{"points", std::string("-.75,.04,0,.25|.75,.04,0,.25/0,.04,-.75,.25|0,.04,.75,.25")},
           {"axis", std::string("0,1,0")}, {"height", .4}, {"depth", .2}, {"fit", true}};
    CHECK(reg.execute(d, "sculpt_relief", a).ok);
    CHECK(d.mesh.layers.size() == 1 && d.mesh.positions[0] == before[0]);
    CHECK(std::abs(d.mesh.positions[40].y - .14f) < 1e-5f);
    CHECK(undoOnce(d) && d.mesh.positions == before);
    a["mask"] = true;
    a["axis"] = std::string("0,-1,0");
    CHECK(!reg.execute(d, "sculpt_relief", a).ok && !d.mesh.hasMask());
    a["axis"] = std::string("0,1,0");
    d.mesh.mask.assign(81, 0);
    d.mesh.mask[41] = 1;
    CHECK(reg.execute(d, "sculpt_relief", a).ok);
    CHECK(d.mesh.positions == before && d.mesh.maskAt(40) == 0 && d.mesh.maskAt(0) == 1 && d.mesh.maskAt(41) == 1);
    a["points"] = std::string("0,0,0,0|1,0,0,.5");
    CHECK(!reg.execute(d, "sculpt_relief", a).ok);
}

TEST(animated_asset_roundtrip_reuse_texture_storage) {
    Document d;
    d.setMesh(makePlane(2));
    d.addPart(makePlane(3), "Paint", true);
    d.mesh.texture = makeTexture(32, 32);
    auto& t = *d.mesh.texture;
    addTextureLayer(t, "Detail");
    t.layers[0].rgba[0] = 47;
    t.layers[0].rgba[3] = 255;
    compositeTextureAll(t);
    auto path = scratchDir("sf_reuse_texture") + "/layers.sfproj";
    std::string error;
    CHECK(saveProject(path, d, error));
    const auto* original = t.layers[0].rgba.data();
    t.layers[0].name = "Not saved";
    CHECK(loadProject(path, d, error));
    CHECK(d.mesh.texture && d.mesh.texture->layers[0].rgba.data() == original);
    CHECK(d.mesh.texture->layers[0].name == "Detail" && d.mesh.texture->pixels[0] == 47);
    CHECK(d.mesh.normals.size() == d.mesh.positions.size() && d.mesh.normals[0].y > .99f);
    auto held = d.mesh.texture;
    CHECK(loadProject(path, d, error));
    CHECK(d.mesh.texture != held && d.mesh.texture->pixels == held->pixels && held->layers[0].rgba[0] == 47);
    d.mesh.texture->layers[0].rgba[4] = 77;
    CHECK(loadProject(path, d, error));
    CHECK(d.mesh.texture->layers[0].rgba[4] == held->layers[0].rgba[4]);
}
