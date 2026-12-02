#include <nlohmann/json.hpp>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "router.hpp"

#include "command_contract.hpp"

namespace fs = std::filesystem;

namespace {

int failures = 0;

nlohmann::json read_json(const fs::path& path) {
    std::ifstream file(path, std::ios::binary);
    std::stringstream content;
    content << file.rdbuf();
    return nlohmann::json::parse(content.str());
}

void expect_equal(const nlohmann::json& actual, const nlohmann::json& expected,
                  const char* message) {
    // frame_io::write_frame 送出的 payload 正是 json.dump()；比較 dump 才會連
    // number representation 與 envelope key serialization 一起鎖住。
    if (actual.dump() == expected.dump()) return;
    std::fprintf(stderr, "FAIL: %s\nexpected: %s\nactual:   %s\n", message,
                 expected.dump().c_str(), actual.dump().c_str());
    ++failures;
}

// engineVersion 隨 release 版本變動，fixture 凍結範例值，比對前對齊，
// 避免每次改版都要重錄 fixture（2026-10-16 v0.1.41 CI 敗於此）。
void freeze_engine_version(std::vector<nlohmann::json>& frames) {
    for (auto& frame : frames) {
        for (const char* envelope : {"result", "payload"}) {
            if (frame.contains(envelope) && frame.at(envelope).contains("engineVersion")) {
                frame.at(envelope).at("engineVersion") = "0.1.0";
            }
        }
    }
}

void request_reply_fixture(const fs::path& fixture_path) {
    const auto fixture = read_json(fixture_path);
    expect_equal(fixture.at("baselineCommit"), "fa1eb53bda529dbd2371c2171bb5defe80f824e7",
                 "router fixture records its pre-refactor baseline");
    const auto& request = fixture.at("request");
    rmx::Command command;
    command.protocol_version = request.at("protocolVersion").get<std::uint32_t>();
    command.id = request.at("id").get<std::uint64_t>();
    command.kind = request.at("kind").get<std::string>();
    command.payload = request.at("payload");

    rmx::Router router;
    std::vector<nlohmann::json> frames;
    router.connect(1, [&](const nlohmann::json& frame) { frames.push_back(frame); });
    frames.clear();  // connection snapshot belongs to a separate protocol event
    (void)router.dispatch_guarded(1, command);

    freeze_engine_version(frames);
    expect_equal(frames, fixture.at("frames"), "router request/reply fixture");
    bool validated = false;
    for (const auto& frame : frames) {
        if (!frame.contains("id") || frame.at("id") != command.id || !frame.at("ok")) continue;
        try {
            rmx::contract::validate_result(command.kind, frame.at("result"));
            validated = true;
        } catch (const rmx::contract::ValidationError& error) {
            std::fprintf(stderr, "FAIL: router result contract: %s\n", error.what());
            ++failures;
        }
    }
    if (!validated) {
        std::fprintf(stderr, "FAIL: router fixture has no valid success reply\n");
        ++failures;
    }
}

void connection_snapshot_fixture(const fs::path& fixture_path) {
    const auto fixture = read_json(fixture_path);
    expect_equal(fixture.at("baselineCommit"), "fa1eb53bda529dbd2371c2171bb5defe80f824e7",
                 "snapshot fixture records its pre-refactor baseline");
    rmx::Router router;
    std::vector<nlohmann::json> frames;
    router.connect(7, [&](const nlohmann::json& frame) { frames.push_back(frame); });
    freeze_engine_version(frames);
    expect_equal(frames, fixture.at("frames"), "router connection snapshot fixture");
}

rmx::Command track_add_command(std::uint64_t id, const char* name) {
    return rmx::Command{rmx::kProtocolVersion, id, "track_add",
                        {{"kind", "audio"}, {"name", name}, {"color", 0}}};
}

void concurrent_commands_match_a_serial_sequence() {
    const auto first = track_add_command(101, "Concurrent A");
    const auto second = track_add_command(102, "Concurrent B");
    rmx::Router concurrent;
    std::vector<nlohmann::json> concurrent_frames;
    concurrent.connect(1, [&](const nlohmann::json& frame) {
        concurrent_frames.push_back(frame);
    });
    concurrent_frames.clear();

    std::thread a([&] { (void)concurrent.dispatch_guarded(1, first); });
    std::thread b([&] { (void)concurrent.dispatch_guarded(1, second); });
    a.join();
    b.join();

    std::vector<rmx::Command> observed_order;
    for (const auto& frame : concurrent_frames) {
        if (!frame.contains("id")) continue;
        observed_order.push_back(frame.at("id") == first.id ? first : second);
    }

    rmx::Router serial;
    std::vector<nlohmann::json> serial_frames;
    serial.connect(1, [&](const nlohmann::json& frame) { serial_frames.push_back(frame); });
    serial_frames.clear();
    for (const auto& command : observed_order)
        (void)serial.dispatch_guarded(1, command);

    expect_equal(concurrent_frames, serial_frames,
                 "concurrent command replies match one serial execution order");
}

const nlohmann::json* find_reply(const std::vector<nlohmann::json>& frames,
                                 std::uint64_t id) {
    for (const auto& frame : frames)
        if (frame.contains("id") && frame.at("id") == id) return &frame;
    return nullptr;
}

const nlohmann::json* find_track_named(const nlohmann::json& tracks, const char* name) {
    for (const auto& track : tracks) {
        if (track.value("name", std::string{}) == name) return &track;
    }
    return nullptr;
}

std::uint32_t monitor_track_id(const nlohmann::json& tracks) {
    for (const auto& track : tracks) {
        if (track.value("systemRole", std::string{}) == "monitor")
            return track.at("trackId").get<std::uint32_t>();
    }
    return 0;
}

void app_track_defaults_to_unmonitored() {
    rmx::Router router;
    std::vector<nlohmann::json> frames;
    router.connect(1, [&](const nlohmann::json& frame) { frames.push_back(frame); });
    frames.clear();

    (void)router.dispatch_guarded(1, rmx::Command{rmx::kProtocolVersion, 501,
                                                 "ensure_system_outputs",
                                                 nlohmann::json::object()});
    (void)router.dispatch_guarded(1, rmx::Command{rmx::kProtocolVersion, 502, "track_add",
                                                 {{"kind", "app"}, {"name", "App Default"}}});

    const auto* added = find_reply(frames, 502);
    if (added == nullptr) {
        std::fprintf(stderr, "FAIL: app track_add reply is missing\n");
        ++failures;
        return;
    }
    const auto& tracks = added->at("result").at("tracks");
    const auto* app = find_track_named(tracks, "App Default");
    if (app == nullptr || monitor_track_id(tracks) == 0) {
        std::fprintf(stderr, "FAIL: new app track or monitor output is missing\n");
        ++failures;
        return;
    }
    expect_equal(app->at("dests"), nlohmann::json::array(),
                 "new app track starts with monitor routing off");
}

void session_load_keeps_stored_monitor_routing() {
    const auto session_path = fs::temp_directory_path() /
                              ("roudamix-monitor-default-" +
                               std::to_string(GetCurrentProcessId()) + ".rmsession");
    std::error_code ignored;
    fs::remove(session_path, ignored);

    rmx::Router router;
    std::vector<nlohmann::json> frames;
    router.connect(1, [&](const nlohmann::json& frame) { frames.push_back(frame); });
    frames.clear();

    (void)router.dispatch_guarded(1, rmx::Command{rmx::kProtocolVersion, 601,
                                                 "ensure_system_outputs",
                                                 nlohmann::json::object()});
    (void)router.dispatch_guarded(1, rmx::Command{rmx::kProtocolVersion, 602, "track_add",
                                                 {{"kind", "app"}, {"name", "Routed"}}});
    (void)router.dispatch_guarded(1, rmx::Command{rmx::kProtocolVersion, 603, "track_add",
                                                 {{"kind", "app"}, {"name", "Unrouted"}}});
    const auto* ensured = find_reply(frames, 601);
    const auto* routed = find_reply(frames, 602);
    if (ensured == nullptr || routed == nullptr) {
        std::fprintf(stderr, "FAIL: monitor routing setup replies are missing\n");
        ++failures;
        return;
    }
    const auto monitor = monitor_track_id(ensured->at("result").at("tracks"));
    const auto routed_id = routed->at("result").at("trackId").get<std::uint32_t>();
    (void)router.dispatch_guarded(1, rmx::Command{rmx::kProtocolVersion, 604, "track_set_dests",
                                                 {{"trackId", routed_id}, {"dests", {monitor}}}});
    (void)router.dispatch_guarded(1, rmx::Command{rmx::kProtocolVersion, 605, "save_session",
                                                 {{"path", session_path.string()}}});
    (void)router.dispatch_guarded(1, rmx::Command{rmx::kProtocolVersion, 606, "load_session",
                                                 {{"path", session_path.string()}}});
    (void)router.dispatch_guarded(1, rmx::Command{rmx::kProtocolVersion, 607, "get_snapshot",
                                                 nlohmann::json::object()});

    const auto* snapshot = find_reply(frames, 607);
    if (snapshot == nullptr || !snapshot->at("ok").get<bool>()) {
        std::fprintf(stderr, "FAIL: get_snapshot after load_session is missing\n");
        ++failures;
        fs::remove(session_path, ignored);
        return;
    }
    const auto& loaded = snapshot->at("result").at("snapshot").at("tracks");
    const auto loaded_monitor = monitor_track_id(loaded);
    const auto* routed_loaded = find_track_named(loaded, "Routed");
    const auto* unrouted_loaded = find_track_named(loaded, "Unrouted");
    if (loaded_monitor == 0 || routed_loaded == nullptr || unrouted_loaded == nullptr) {
        std::fprintf(stderr, "FAIL: reloaded tracks are missing\n");
        ++failures;
        fs::remove(session_path, ignored);
        return;
    }
    expect_equal(routed_loaded->at("dests"), nlohmann::json::array({loaded_monitor}),
                 "load_session keeps an app track stored as monitored");
    expect_equal(unrouted_loaded->at("dests"), nlohmann::json::array(),
                 "load_session keeps an app track stored as unmonitored");
    fs::remove(session_path, ignored);
}

void track_set_follow_system_volume_round_trips() {
    rmx::Router router;
    std::vector<nlohmann::json> frames;
    router.connect(1, [&](const nlohmann::json& frame) { frames.push_back(frame); });
    frames.clear();

    (void)router.dispatch_guarded(1, rmx::Command{rmx::kProtocolVersion, 701, "track_add",
                                                 {{"kind", "app"}, {"name", "Follow"}}});
    const auto* added = find_reply(frames, 701);
    if (added == nullptr) {
        std::fprintf(stderr, "FAIL: follow volume setup reply is missing\n");
        ++failures;
        return;
    }
    const auto track_id = added->at("result").at("trackId").get<std::uint32_t>();
    const auto* created = find_track_named(added->at("result").at("tracks"), "Follow");
    expect_equal(created != nullptr && created->at("followSystemVolume") == true, true,
                 "new app track follows system volume");

    (void)router.dispatch_guarded(1, rmx::Command{rmx::kProtocolVersion, 702, "track_set",
                                                 {{"trackId", track_id},
                                                  {"followSystemVolume", false}}});
    const auto* set = find_reply(frames, 702);
    if (set == nullptr || !set->at("ok").get<bool>()) {
        std::fprintf(stderr, "FAIL: track_set followSystemVolume reply is missing\n");
        ++failures;
        return;
    }
    const auto* updated = find_track_named(set->at("result").at("tracks"), "Follow");
    expect_equal(updated != nullptr && updated->at("followSystemVolume") == false, true,
                 "track_set turns system volume follow off");
}

void session_rebuild_advances_revision_once() {
    const auto session_path = fs::temp_directory_path() /
                              ("roudamix-router-" +
                               std::to_string(GetCurrentProcessId()) + ".rmsession");
    std::error_code ignored;
    fs::remove(session_path, ignored);

    rmx::Router router;
    std::vector<nlohmann::json> frames;
    router.connect(1, [&](const nlohmann::json& frame) { frames.push_back(frame); });
    frames.clear();

    (void)router.dispatch_guarded(
        1, rmx::Command{rmx::kProtocolVersion, 201, "ensure_system_outputs",
                        nlohmann::json::object()});
    (void)router.dispatch_guarded(
        1, rmx::Command{rmx::kProtocolVersion, 202, "save_session",
                        {{"path", session_path.string()}}});
    (void)router.dispatch_guarded(1, track_add_command(203, "Temporary Track"));
    (void)router.dispatch_guarded(
        1, rmx::Command{rmx::kProtocolVersion, 204, "load_session",
                        {{"path", session_path.string()}}});

    const auto* ensured = find_reply(frames, 201);
    const auto* saved = find_reply(frames, 202);
    const auto* loaded = find_reply(frames, 204);
    if (ensured == nullptr || saved == nullptr || loaded == nullptr) {
        std::fprintf(stderr, "FAIL: revision test replies are missing\n");
        ++failures;
    } else {
        expect_equal(ensured->at("result").at("revision"), 1,
                     "ensure_system_outputs advances revision once");
        expect_equal(saved->at("result").at("revision"), 1,
                     "save_session does not advance revision");
        expect_equal(loaded->at("result").at("revision"), 3,
                     "load_session rebuild advances revision once");
    }
    fs::remove(session_path, ignored);
}

void error_replies_carry_declared_codes() {
    rmx::Router router;
    std::vector<nlohmann::json> frames;
    router.connect(1, [&](const nlohmann::json& frame) { frames.push_back(frame); });
    frames.clear();

    // track_set 未知軌 = bad_command(宣告集內);回覆只帶 error、不帶 result
    (void)router.dispatch_guarded(
        1, rmx::Command{rmx::kProtocolVersion, 301, "track_set",
                        {{"trackId", 999}, {"gain", 1.5}}});
    (void)router.dispatch_guarded(
        1, rmx::Command{rmx::kProtocolVersion, 302, "track_remove", {{"trackId", 999}}});

    const auto* bad = find_reply(frames, 301);
    const auto* missing = find_reply(frames, 302);
    if (bad == nullptr || missing == nullptr) {
        std::fprintf(stderr, "FAIL: error reply test replies are missing\n");
        ++failures;
        return;
    }
    expect_equal(bad->at("ok"), false, "track_set unknown track fails");
    expect_equal(bad->at("error").at("code"), "bad_command",
                 "error reply carries the produced code");
    expect_equal(missing->at("error").at("code"), "track_not_found",
                 "track_remove unknown track classifies as track_not_found");
    expect_equal(bad->contains("result"), false, "error reply carries no result");
}

void contract_error_declared_set_is_enforced() {
    // 執法表本身:宣告集內 = true、集外 = false(反例)、未知 kind 跳過
    expect_equal(rmx::contract::is_declared_error("start", "already_running"), true,
                 "start declares already_running");
    expect_equal(rmx::contract::is_declared_error("track_set_source", "unsupported_windows"),
                 true, "track_set_source declares unsupported_windows");
    expect_equal(rmx::contract::is_declared_error("start", "plugin_not_found"), false,
                 "start must not emit plugin_not_found (negative case)");
    expect_equal(rmx::contract::is_declared_error("ping", "bad_command"), false,
                 "ping declares no errors (negative case)");
    expect_equal(rmx::contract::is_declared_error("no_such_command", "internal"), true,
                 "unknown kinds skip the declared-set check");
}

void set_plugin_name_unknown_instance_fails_with_declared_code() {
    expect_equal(rmx::contract::is_declared_error("set_plugin_name", "plugin_not_found"), true,
                 "set_plugin_name declares plugin_not_found");
    expect_equal(rmx::contract::is_declared_error("set_plugin_name", "bad_command"), true,
                 "set_plugin_name declares bad_command");

    rmx::Router router;
    std::vector<nlohmann::json> frames;
    router.connect(1, [&](const nlohmann::json& frame) { frames.push_back(frame); });
    frames.clear();

    (void)router.dispatch_guarded(
        1, rmx::Command{rmx::kProtocolVersion, 401, "set_plugin_name",
                        {{"instanceId", 999}, {"name", "X"}}});
    const auto* missing = find_reply(frames, 401);
    if (missing == nullptr) {
        std::fprintf(stderr, "FAIL: set_plugin_name reply is missing\n");
        ++failures;
        return;
    }
    expect_equal(missing->at("ok"), false, "set_plugin_name unknown instance fails");
    expect_equal(missing->at("error").at("code"), "plugin_not_found",
                 "set_plugin_name unknown instance classifies as plugin_not_found");
    expect_equal(missing->contains("result"), false,
                 "error reply carries no result");
}

}  // namespace

int main(int argc, char** argv) {
    const fs::path fixture_root =
        argc > 1 ? fs::path(argv[1]) : fs::path("fixtures") / "router";
    request_reply_fixture(fixture_root / "ping.json");
    request_reply_fixture(fixture_root / "track_add.json");
    connection_snapshot_fixture(fixture_root / "connect.json");
    concurrent_commands_match_a_serial_sequence();
    session_rebuild_advances_revision_once();
    app_track_defaults_to_unmonitored();
    session_load_keeps_stored_monitor_routing();
    track_set_follow_system_volume_round_trips();
    error_replies_carry_declared_codes();
    contract_error_declared_set_is_enforced();
    set_plugin_name_unknown_instance_fails_with_declared_code();
    if (failures == 0) {
        std::puts("router: all pass");
        return 0;
    }
    return 1;
}
