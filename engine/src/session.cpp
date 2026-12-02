#include "session.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <io.h>  // _commit(原子寫入:temp 落盤後才 replace)
#include <map>

#include "sandbox.hpp"
#include "vst_registry.hpp"

#include <windows.h>

namespace rmx::session {

namespace {
constexpr int kSessionVersion = 4;

// #14 資源預算(CWE-400/770):外部 session 檔在動 live 狀態「前」的整檔/結構
// 總量上限。超限 = 拒載(結構超限則略過超量項),live 狀態不動。
constexpr std::size_t kMaxSessionBytes = 64u * 1024 * 1024;  // 整檔 byte cap
constexpr int kMaxJsonDepth = 64;  // nlohmann 無深度上限,深巢狀 = 遞迴爆棧
// 每 plugin preflight 20s(sandbox.cpp);session 載入整體再加聚合上限,
// 防大量獨立 module 把 engine dispatch 卡住數小時。
constexpr int kMaxPreflightSeconds = 60;

// 檔案內最大 { [ 括號深度(略過字串/逸出)。nlohmann parse 是遞迴下降且無
// 深度限制,幾百 KB 的深巢狀就能爆 stack;session 結構深度 ≤ 8,64 已極寬鬆。
int max_json_depth(const std::string& text) {
    int depth = 0, max = 0;
    bool in_string = false, escaped = false;
    for (const char c : text) {
        if (in_string) {
            if (escaped) escaped = false;
            else if (c == '\\') escaped = true;
            else if (c == '"') in_string = false;
            continue;
        }
        if (c == '"') in_string = true;
        else if (c == '{' || c == '[') max = (std::max)(max, ++depth);
        else if (c == '}' || c == ']') --depth;
    }
    return max;
}

// availability ↔ JSON:字串實作共用 rack.hpp availability_str;舊檔無此欄 = ok
using rmx::availability_str;

RackSlot::Availability availability_from(const nlohmann::json& j) {
    if (!j.is_string()) return RackSlot::Availability::kOk;
    const auto s = j.get<std::string>();
    if (s == "missing") return RackSlot::Availability::kMissing;
    if (s == "loadFailed") return RackSlot::Availability::kLoadFailed;
    if (s == "deferred") return RackSlot::Availability::kDeferred;
    return RackSlot::Availability::kOk;
}

// TrackSource/TrackOutput ↔ JSON 走 rmx::source_to_json 等(track_graph.hpp;
// 與 status 投影、router 請求解碼共用的唯一 codec)

// #13 session restore 信任閘門:檔案內的 pluginPath 是外部輸入,不信任。
// 載入 native module 前需有信任決策 = 本機絕對路徑 + (有 registry 時)掃描核准過
// 且內容未變的 registry 成員。未過閘 = placeholder,使用者按 retry 明確核准才載。
// 回 true = 可進 preflight;false = 未核准,*reason 給 missing diagnostics。
bool restore_allowed(const std::string& module_path, bool enforce_registry,
                     const vst_registry::Registry& approved, std::string& reason) {
    const auto path = vst_registry::path_from_utf8(module_path);
    // 本機磁碟路徑才收:X:\...(延伸長度前綴 \\?\X:\... 視為本機);
    // UNC(\\server)、device(\\.\)、相對路徑一律拒。
    const std::wstring wide = path.wstring();
    std::size_t i = 0;
    if (wide.rfind(L"\\\\?\\", 0) == 0) i = 4;
    const bool local = wide.size() >= i + 3 &&
                       ((wide[i] >= L'A' && wide[i] <= L'Z') ||
                        (wide[i] >= L'a' && wide[i] <= L'z')) &&
                       wide[i + 1] == L':' && (wide[i + 2] == L'\\' || wide[i + 2] == L'/');
    if (!local) {
        reason = "plugin path is not a local absolute path (UNC/remote/device paths are "
                 "rejected on session restore): " + module_path;
        return false;
    }
    // 映射遠端磁碟(net use 的 SMB/WebDAV)語法上是碟號、實際是遠端 — 一併拒
    const std::wstring drive_root{wide[i], L':', L'\\'};
    if (GetDriveTypeW(drive_root.c_str()) == DRIVE_REMOTE) {
        reason = "plugin path is on a mapped remote drive: " + module_path;
        return false;
    }
    if (!enforce_registry) return true;

    // registry 成員 + 內容未變才放行。檔案不存在(遺失)不算「未核准」,交給原
    // preflight 流程回報載不動的原因;檔案存在但 fingerprint 算不出來(bundle
    // 列舉錯誤等)= 無法證明內容未變 → 未核准(fail closed)。
    vst_registry::Fingerprint fp;
    std::string fp_err;
    std::error_code ec;
    if (!std::filesystem::exists(path, ec) || ec) return true;
    if (!vst_registry::fingerprint(path, fp, fp_err)) {
        reason = "cannot fingerprint approved plugin (contents may have changed): " +
                 module_path;
        return false;
    }
    const auto key = vst_registry::path_key(path);
    for (const auto& e : approved.entries) {
        if (vst_registry::path_key(e.path) != key) continue;
        if (e.fingerprint == fp) return true;
        reason = "plugin changed on disk since it was approved — press retry to "
                 "re-approve: " + module_path;
        return false;
    }
    reason = "plugin is not in the approved VST registry (scan it, or press retry to "
             "approve): " + module_path;
    return false;
}
}  // namespace

std::filesystem::path default_path() {
    const char* appdata = std::getenv("APPDATA");
    std::filesystem::path base = (appdata != nullptr && *appdata)
                                     ? std::filesystem::path(appdata) / "RoudaMix"
                                     : std::filesystem::path(".");
    std::error_code ec;
    std::filesystem::create_directories(base, ec);  // 已存在不報錯
    return base / "default.rmsession";
}

// plugin runtime state(base64;component/controller chunk 原樣位元組,不用 JSON 數列)
namespace {
constexpr char kBase64Chars[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

std::string base64_encode(const std::vector<std::uint8_t>& in) {
    std::string out;
    out.reserve((in.size() + 2) / 3 * 4);
    std::size_t i = 0;
    for (; i + 2 < in.size(); i += 3) {
        const std::uint32_t v = (in[i] << 16) | (in[i + 1] << 8) | in[i + 2];
        out.push_back(kBase64Chars[(v >> 18) & 0x3F]);
        out.push_back(kBase64Chars[(v >> 12) & 0x3F]);
        out.push_back(kBase64Chars[(v >> 6) & 0x3F]);
        out.push_back(kBase64Chars[v & 0x3F]);
    }
    if (i + 1 == in.size()) {
        const std::uint32_t v = in[i] << 16;
        out.push_back(kBase64Chars[(v >> 18) & 0x3F]);
        out.push_back(kBase64Chars[(v >> 12) & 0x3F]);
        out += "==";
    } else if (i + 2 == in.size()) {
        const std::uint32_t v = (in[i] << 16) | (in[i + 1] << 8);
        out.push_back(kBase64Chars[(v >> 18) & 0x3F]);
        out.push_back(kBase64Chars[(v >> 12) & 0x3F]);
        out.push_back(kBase64Chars[(v >> 6) & 0x3F]);
        out.push_back('=');
    }
    return out;
}

std::optional<std::vector<std::uint8_t>> base64_decode(const std::string& text) {
    std::vector<std::uint8_t> out;
    out.reserve(text.size() / 4 * 3);
    std::uint32_t acc = 0;
    int bits = 0;
    for (const char c : text) {
        if (c == '=') break;
        std::uint32_t v = 0;
        if (c >= 'A' && c <= 'Z') v = static_cast<std::uint32_t>(c - 'A');
        else if (c >= 'a' && c <= 'z') v = static_cast<std::uint32_t>(c - 'a' + 26);
        else if (c >= '0' && c <= '9') v = static_cast<std::uint32_t>(c - '0' + 52);
        else if (c == '+') v = 62;
        else if (c == '/') v = 63;
        else return std::nullopt;  // 非 base64 字元 = 壞檔
        acc = (acc << 6) | v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<std::uint8_t>((acc >> bits) & 0xFF));
        }
    }
    return out;
}

nlohmann::json state_to_json(const Vst3RuntimeState& state) {
    nlohmann::json j = nlohmann::json::object();
    if (!state.component.empty()) j["component"] = base64_encode(state.component);
    if (!state.controller.empty()) j["controller"] = base64_encode(state.controller);
    return j;
}

// 壞 chunk/空 component = 丟棄(該 plugin 退回只有參數的原行為),不整體失敗
std::optional<Vst3RuntimeState> state_from_json(const nlohmann::json& j) {
    if (!j.is_object() || !j.contains("component") || !j["component"].is_string())
        return std::nullopt;
    const auto comp = base64_decode(j["component"].get<std::string>());
    if (!comp || comp->empty()) return std::nullopt;
    Vst3RuntimeState state;
    state.component = *comp;
    if (j.contains("controller") && j["controller"].is_string()) {
        const auto ctrl = base64_decode(j["controller"].get<std::string>());
        if (ctrl) state.controller = *ctrl;
    }
    return state;
}
}  // namespace

nlohmann::json serialize(const AudioEngine& engine,
                         const std::vector<std::pair<std::uint32_t, Vst3RuntimeState>>& states) {
    std::map<std::uint32_t, const Vst3RuntimeState*> state_by_instance;
    for (const auto& [id, state] : states) state_by_instance[id] = &state;
    nlohmann::json tracks = nlohmann::json::array();
    for (const auto& t : engine.tracks()) {
        nlohmann::json plugins = nlohmann::json::array();
        for (const auto& s : t.chain) {
            nlohmann::json params = nlohmann::json::array();
            for (const auto& [id, v] : s.param_values)
                params.push_back({{"paramId", id}, {"normalized", v}});
            plugins.push_back({
                {"pluginPath", s.module_path},
                {"classId", s.class_id},
                // name 恆存解析後名稱(自訂優先,人類可讀/舊版相容);displayName 僅自訂時存
                {"name", s.display()},
                {"displayName", s.display_name.empty() ? nlohmann::json()
                                                       : nlohmann::json(s.display_name)},
                {"bypassed", s.bypass},
                {"monitorBypassed", s.monitor_bypass},
                {"params", params},
                // placeholder 資訊:存了才不會「重新儲存把遺失 plugin 丟掉」
                {"availability", availability_str(s.availability)},
                {"loadError", s.load_error.empty() ? nlohmann::json(nullptr)
                                                   : nlohmann::json(s.load_error)},
                // 編輯器/內部狀態(component+controller chunk);placeholder 無
                {"state", [&]() -> nlohmann::json {
                     const auto it = state_by_instance.find(s.instance_id);
                     return it == state_by_instance.end() ? nlohmann::json(nullptr)
                                                          : state_to_json(*it->second);
                 }()},
            });
        }
        const char* role = system_role_str(t.system_role);
        // 側鏈以 fx 軌視角序列化(來源清單):內部邊存在來源軌的
        // sidechain_dests(outgoing),此處反查 incoming,與 status/UI 同形
        std::vector<std::uint32_t> sidechain_sources;
        if (t.kind == TrackKind::kFx) {
            for (const auto& other : engine.tracks()) {
                if (std::find(other.sidechain_dests.begin(), other.sidechain_dests.end(),
                              t.track_id) != other.sidechain_dests.end())
                    sidechain_sources.push_back(other.track_id);
            }
            std::sort(sidechain_sources.begin(), sidechain_sources.end());
        }
        tracks.push_back({
            {"trackId", t.track_id},
            {"kind", track_kind_str(t.kind)},
            {"systemRole", role != nullptr ? nlohmann::json(role) : nlohmann::json(nullptr)},
            {"latencyPolicy", output_latency_policy_str(t.latency_policy)},
            {"name", t.name},
            {"color", t.color},
            {"source", source_to_json(t.source)},
            {"dests", t.dests},
            {"sidechain", sidechain_sources},
            {"output", output_to_json(t.output)},
            {"gain", t.gain},
            {"mute", t.mute},
            {"followSystemVolume", t.follow_system_volume},
            {"plugins", plugins},
        });
    }
    return nlohmann::json{
        {"roudamixSession", kSessionVersion},
        {"deviceKey", !engine.last_device_key().empty()
                          ? nlohmann::json(engine.last_device_key())
                          : nlohmann::json(nullptr)},
        {"sampleRate", engine.last_sample_rate() > 0 ? nlohmann::json(engine.last_sample_rate())
                                                     : nlohmann::json(nullptr)},
        {"bufferSize", engine.last_buffer_size() > 0
                           ? nlohmann::json(engine.last_buffer_size())
                           : nlohmann::json(nullptr)},
        {"tracks", tracks},
    };
}

// 原子寫入契約(P1-F):
// 1. 同目錄 <file>.tmp 完整寫入 + _commit(flush 到磁碟)→ fclose;任一步失敗 =
//    刪 temp、原檔不動(err 帶原因)。
// 2. 舊正式檔存在 = 先搬成 <file>.bak(覆蓋上輪 bak);temp → 正式檔 rename。
//    rename 失敗 = 把 .bak 搬回正式檔復原,仍失敗 = err(原檔可能遺失,.bak 還在)。
// 3. 成功:.tmp 已隨 rename 消失;保留一份 .bak(上一版,手動恢復用)。
// 效果:任何時刻中斷,正式檔要嘛完整舊版、要嘛完整新版,不會有截斷的半檔。
std::optional<Failure> save(AudioEngine& engine, const std::filesystem::path& file,
                            const nlohmann::json& overrides) {
    // 先擷取 runtime state(quiescent 窗口),再進純序列化
    nlohmann::json j = serialize(engine, engine.capture_runtime_states());
    if (overrides.is_object()) {
        if (overrides.contains("deviceKey") && overrides["deviceKey"].is_string())
            j["deviceKey"] = overrides["deviceKey"];
        if (overrides.contains("sampleRate") && overrides["sampleRate"].is_number_unsigned())
            j["sampleRate"] = overrides["sampleRate"];
        if (overrides.contains("bufferSize") && overrides["bufferSize"].is_number_unsigned())
            j["bufferSize"] = overrides["bufferSize"];
    }
    const std::string text = j.dump(2);

    std::filesystem::path tmp = file;
    tmp += L".tmp";
    std::filesystem::path bak = file;
    bak += L".bak";

    // 1. temp 完整寫入 + 落盤
    {
        std::FILE* f = nullptr;
        if (_wfopen_s(&f, tmp.c_str(), L"wb") != 0 || f == nullptr)
            return failure(Err::kSessionIo,
                           "cannot open session temp file for writing: " + tmp.string());
        const bool wrote = std::fwrite(text.data(), 1, text.size(), f) == text.size();
        const bool flushed = wrote && std::fflush(f) == 0 && _commit(_fileno(f)) == 0;
        std::fclose(f);
        if (!flushed) {
            std::error_code ec;
            std::filesystem::remove(tmp, ec);  // 寫/落盤失敗:temp 清掉,原檔不動
            return failure(Err::kSessionIo,
                           "session temp file write/flush failed: " + tmp.string());
        }
    }

    // 2. 舊檔 → .bak(沒有舊檔 = 首次存,免)
    std::error_code ec;
    const bool had_old = std::filesystem::exists(file, ec);
    if (had_old && !ec) {
        std::filesystem::remove(bak, ec);  // 上輪 .bak 讓位(只保一版)
        ec.clear();
        std::filesystem::rename(file, bak, ec);
        if (ec) {
            std::filesystem::remove(tmp, ec);
            return failure(Err::kSessionIo,
                           "cannot move previous session to backup: " + bak.string() + ": " +
                               ec.message());
        }
    }

    // 3. temp → 正式檔;失敗 = .bak 搬回復原
    std::filesystem::rename(tmp, file, ec);
    if (ec) {
        std::error_code rb;
        if (had_old) std::filesystem::rename(bak, file, rb);
        return failure(Err::kSessionIo,
                       "cannot replace session file: " + file.string() + ": " + ec.message());
    }
    return std::nullopt;
}

sandbox::PreflightFailure preflight_plugin(const AudioEngine& engine,
                                           const std::string& module_path,
                                           const std::string& class_id, std::string& error) {
    const auto st = engine.status();
    const double rate = st.running ? static_cast<double>(st.sample_rate) : 48000.0;
    const std::uint32_t block = st.running && st.buffer_size > 0 ? st.buffer_size : 512u;
    return rmx::sandbox::preflight_module(module_path, class_id, rate, block, error);
}

std::optional<Failure> load(AudioEngine& engine, const std::filesystem::path& file,
                            nlohmann::json& applied, bool defer_bypassed,
                            const LoadProgress& progress) {
    std::FILE* f = nullptr;
    if (_wfopen_s(&f, file.c_str(), L"rb") != 0 || f == nullptr)
        return failure(Err::kSessionIo, "cannot open session file: " + file.string());
    std::string text;
    char buf[4096];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) {
        text.append(buf, n);
        // #14:整檔 byte cap 在 parse/驗證之前 —— 巨檔連讀都不吃完
        if (text.size() > kMaxSessionBytes) {
            std::fclose(f);
            return failure(Err::kSessionIo,
                           "session file too large (limit is 64 MiB): " + file.string());
        }
    }
    std::fclose(f);

    // 深度檢查也先於 parse:nlohmann 無深度限制,深巢狀會在 parse 內爆 stack
    if (max_json_depth(text) > kMaxJsonDepth)
        return failure(Err::kSessionIo, "session file too deeply nested: " + file.string());

    const nlohmann::json j = nlohmann::json::parse(text, nullptr, /*allow_exceptions=*/false);
    if (j.is_discarded() || !j.is_object() || !j.contains("roudamixSession") ||
        !j["roudamixSession"].is_number_integer())
        return failure(Err::kSessionIo, "not a RoudaMix session file");
    const int file_version = j["roudamixSession"].get<int>();
    if (file_version < 2 || file_version > kSessionVersion)
        return failure(Err::kSessionIo,
                       "unsupported RoudaMix session version (expected v2-v4)");

    // #14:軌數超上限 = 整檔拒載、狀態不動(極小 track 物件可放大成每軌 384KiB
    // RT buffer;合法檔遠低於此 — telemetry 也只有 64 strip)。clear 之前擋。
    if (j.contains("tracks") && j["tracks"].is_array() &&
        j["tracks"].size() > kMaxTracks)
        return failure(Err::kSessionIo,
                       "session has too many tracks (limit " + std::to_string(kMaxTracks) +
                           "): " + file.string());

    // 舊全軌清空(trackId/instanceId 不保留 — load 後全部重發;含系統輸出軌,
    // 載入後 ensure_system_outputs 會依檔案重建/補齊)
    engine.clear_all_tracks();

    // #13 信任閘門環境:registry 由 app spawn 時以 env 指定(spawn.rs),有 env =
    // 成員檢查開啟;env 有設但檔案壞 = 無核准清單 → fail closed(全部視為未核准)。
    // 沒設 env(直接跑 engine 的開發/探針流程)= 只擋非本機路徑,不做成員檢查。
    vst_registry::Registry approved_registry;
    bool enforce_registry = false;
    if (const auto reg_path = vst_registry::cache_path_from_env(); !reg_path.empty()) {
        enforce_registry = true;
        std::string reg_err;
        // 檔案壞:load 回 false 並清空 registry = 空核准清單,fail closed
        if (!vst_registry::load(reg_path, approved_registry, reg_err))
            std::fprintf(stderr,
                         "[engine] session restore: VST registry unusable (%s) — plugins "
                         "require explicit retry approval\n",
                         reg_err.c_str());
    }

    // #14 preflight 去重 + 聚合預算:同一 module+class 只送一次 worker(每驗一次
    // 最多 20s);整檔載入共用 kMaxPreflightSeconds 秒 worker 時間,用完後其餘
    // plugin 記 placeholder(code=preflight_budget),使用者按 retry 逐個載。
    struct PreflightVerdict {
        sandbox::PreflightFailure code{};
        std::string error;
        bool budget_exhausted{};
    };
    std::map<std::pair<std::string, std::string>, PreflightVerdict> preflights;
    const auto load_started = std::chrono::steady_clock::now();
    const auto run_preflight = [&](const std::string& p,
                                   const std::string& cid) -> PreflightVerdict {
        const auto key = std::make_pair(p, cid);
        if (const auto it = preflights.find(key); it != preflights.end()) return it->second;
        // C.7b：registry 記錄「同 fingerprint 已在 engine 成功載入」的 class →
        // 跳過 sandbox worker 往返（session 載入免二次 DLL 載入；fingerprint 在
        // restore_allowed 才算過，這裡重算一次 stat 走訪，成本可忽略）。
        // shortcut: verified 未鍵結 rate/block，換取樣率裝置後仍跳過驗證；
        // plugin init 因 rate 崩潤時按 retry 重新驗。
        if (enforce_registry &&
            vst_registry::is_verified_path(approved_registry, p, cid))
            return preflights
                .emplace(key, PreflightVerdict{sandbox::PreflightFailure::kNone, {}, false})
                .first->second;
        if (std::chrono::steady_clock::now() - load_started >
            std::chrono::seconds(kMaxPreflightSeconds))
            return {sandbox::PreflightFailure::kWorkerUnavailable, {}, true};
        PreflightVerdict v;
        v.code = preflight_plugin(engine, p, cid, v.error);
        return preflights.emplace(key, v).first->second;
    };

    // 逐軌重建:track_add(新 id 依序重發)→ 屬性 → plugins → dests(map 重接)
    // plugins_total:與下方主迴圈同規則的預先計數(過濾條件/每軌 kMaxChain 上限)
    // ,餵進度回呼;plugins_done = 已完成數(載入/deferred/placeholder 各計一次)。
    std::uint32_t plugins_total = 0;
    if (j.contains("tracks") && j["tracks"].is_array()) {
        for (const auto& st : j["tracks"]) {
            if (!st.is_object() || !st.contains("plugins") || !st["plugins"].is_array())
                continue;
            std::size_t count = 0;
            for (const auto& sp : st["plugins"]) {
                if (count >= kMaxChain) break;
                if (sp.is_object() && sp.contains("pluginPath") &&
                    sp["pluginPath"].is_string())
                    ++count;
            }
            plugins_total += static_cast<std::uint32_t>(count);
        }
    }
    std::uint32_t plugins_done = 0;
    std::map<std::uint32_t, std::uint32_t> id_map;  // 舊 id → 新 id
    std::map<std::uint32_t, TrackKind> kind_map;    // 舊 id → 檔案軌種(#11 dest 過濾)
    nlohmann::json missing = nlohmann::json::array();  // structured diagnostics
    if (j.contains("tracks") && j["tracks"].is_array()) {
        for (const auto& st : j["tracks"]) {
            if (!st.is_object() || !st.contains("kind") || !st["kind"].is_string())
                continue;  // 壞軌略過不整體失敗
            const auto ks = st["kind"].get<std::string>();
            rmx::TrackKind kind = rmx::TrackKind::kAudio;
            if (ks == "app") kind = rmx::TrackKind::kApp;
            else if (ks == "fx") kind = rmx::TrackKind::kFx;
            else if (ks == "output") kind = rmx::TrackKind::kOutput;
            std::string name =
                st.contains("name") && st["name"].is_string() ? st["name"].get<std::string>() : "";
            std::uint32_t color =
                st.contains("color") && st["color"].is_number_unsigned()
                    ? st["color"].get<std::uint32_t>()
                    : kTrackColorUnset;  // 缺 color = 調色盤;存檔的 0(純黑)原樣保留
            std::uint32_t new_id = 0;
            if (engine.track_add(kind, name, color, new_id)) continue;
            if (st.contains("trackId") && st["trackId"].is_number_unsigned()) {
                id_map[st["trackId"].get<std::uint32_t>()] = new_id;
                kind_map[st["trackId"].get<std::uint32_t>()] = kind;
            }
            // systemRole:值不合法 = kNone(ensure_system_outputs 之後會補齊)
            if (st.contains("systemRole") && st["systemRole"].is_string()) {
                const auto rs = st["systemRole"].get<std::string>();
                rmx::SystemRole role = rmx::SystemRole::kNone;
                if (rs == "monitor") role = rmx::SystemRole::kMonitor;
                else if (rs == "stream") role = rmx::SystemRole::kStream;
                engine.set_track_system_role(new_id, role);
            }
            if (file_version >= 3 && st.contains("latencyPolicy") &&
                st["latencyPolicy"].is_string()) {
                const auto ps = st["latencyPolicy"].get<std::string>();
                const auto policy = ps == "lowLatency" ? OutputLatencyPolicy::kLowLatency
                                                        : OutputLatencyPolicy::kFullPdc;
                (void)engine.track_set_output_latency_policy(new_id, policy);
            }

            if (st.contains("source"))
                (void)engine.track_set_source(new_id, source_from_json(st["source"]));
            if (st.contains("output"))
                (void)engine.track_set_output(new_id, output_from_json(st["output"]));
            if (st.contains("gain") && st["gain"].is_number() && st.contains("mute") &&
                st["mute"].is_boolean())
                (void)engine.track_set(new_id, std::nullopt, std::nullopt,
                                       st["gain"].get<float>(), st["mute"].get<bool>());
            if (st.contains("followSystemVolume") && st["followSystemVolume"].is_boolean())
                (void)engine.track_set(new_id, std::nullopt, std::nullopt, std::nullopt,
                                       std::nullopt,
                                       st["followSystemVolume"].get<bool>());

            // plugins:best-effort——module 消失/壞檔/worker 不在 = 原位置保留
            // placeholder(metadata/params/bypass 全存),不參與 DSP;載入走與手動
            // add_plugin 相同的 worker sandbox preflight,worker 不在 = fail closed
            if (st.contains("plugins") && st["plugins"].is_array()) {
                std::size_t chain_index = 0;
                for (const auto& sp : st["plugins"]) {
                    // #14:每軌 plugin 鏈上限(kMaxChain);超量項整個略過
                    if (chain_index >= kMaxChain) break;
                    if (!sp.is_object() || !sp.contains("pluginPath") ||
                        !sp["pluginPath"].is_string())
                        continue;
                    const std::string path = sp["pluginPath"].get<std::string>();
                    std::string class_id, plug_name;
                    if (sp.contains("classId") && sp["classId"].is_string())
                        class_id = sp["classId"].get<std::string>();
                    if (sp.contains("name") && sp["name"].is_string())
                        plug_name = sp["name"].get<std::string>();
                    if (progress)
                        progress(plugins_done, plugins_total, plug_name);
                    // 自訂名稱(v4 新檔才有;空/缺 = 未自訂)
                    std::string display_name;
                    if (sp.contains("displayName") && sp["displayName"].is_string())
                        display_name = sp["displayName"].get<std::string>();
                    const bool bypassed =
                        sp.contains("bypassed") && sp["bypassed"].is_boolean()
                            ? sp["bypassed"].get<bool>()
                            : false;
                    const bool monitor_bypassed =
                        file_version >= 3 && sp.contains("monitorBypassed") &&
                        sp["monitorBypassed"].is_boolean()
                            ? sp["monitorBypassed"].get<bool>()
                            : false;
                    // params 先收好:載入成功要重放;失敗也要跟 placeholder 一起留
                    std::vector<std::pair<std::uint32_t, double>> params;
                    if (sp.contains("params") && sp["params"].is_array()) {
                        for (const auto& p : sp["params"]) {
                            // #14:每 plugin 參數表上限(kMaxParams)
                            if (params.size() >= kMaxParams) break;
                            if (p.is_object() && p.contains("paramId") &&
                                p.contains("normalized") && p["paramId"].is_number_unsigned() &&
                                p["normalized"].is_number())
                                params.emplace_back(p["paramId"].get<std::uint32_t>(),
                                                    p["normalized"].get<double>());
                        }
                    }
                    const auto stored = availability_from(sp.contains("availability")
                                                              ? sp["availability"]
                                                              : nlohmann::json(nullptr));
                    const std::string stored_err =
                        sp.contains("loadError") && sp["loadError"].is_string()
                            ? sp["loadError"].get<std::string>()
                            : std::string();
                    // 編輯器/內部狀態(component+controller chunk,base64);壞 chunk =
                    // 丟棄(退回只有參數值的原行為),不整體失敗
                    const auto stored_state =
                        sp.contains("state") ? state_from_json(sp["state"]) : std::nullopt;

                    // missing 診斷記錄器(trackId 用檔案內舊 id,對使用者有意義)
                    const auto old_tid =
                        st.contains("trackId") && st["trackId"].is_number_unsigned()
                            ? st["trackId"].get<std::uint32_t>()
                            : 0u;
                    auto note_missing = [&](const char* code, const std::string& message) {
                        missing.push_back({
                            {"trackId", old_tid},
                            {"trackName", name},
                            {"index", chain_index},
                            {"name", plug_name},
                            {"pluginPath", path},
                            {"classId", class_id},
                            {"code", code},
                            {"message", message},
                        });
                    };

                    // 延遲載入(使用者以 load_session deferBypassed 選擇):bypass 中的
                    // plugin 不在還原時載 module(重 plugin 如 Supertone Clear 每實例
                    // 初始化 7~10s,鏈上掛著就拖慢整個 load_session)。佔位保留
                    // metadata/params/旗標,route 規劃本就把 bypass 視為 0-latency
                    // dry,未載入不影響音訊;un-bypass/retry 才真的載(Router 端把
                    // un-bypass 導向 retry 同款流程)。存檔的 deferred 只在仍 bypass
                    // 時維持 deferred(快啟動);檔案說 deferred 但未 bypass = 異常
                    // 狀態,退回正常載入途徑。
                    const bool defer = defer_bypassed && bypassed &&
                                       (stored == RackSlot::Availability::kOk ||
                                        stored == RackSlot::Availability::kDeferred);
                    if (defer) {
                        std::uint32_t instance_id = 0;
                        (void)engine.add_placeholder_plugin(
                            new_id, path, class_id, plug_name, true,
                            RackSlot::Availability::kDeferred, "", params, instance_id);
                        if (!display_name.empty())
                            (void)engine.set_plugin_name(instance_id, display_name);
                        if (monitor_bypassed)
                            (void)engine.set_monitor_bypass(instance_id, true);
                        ++plugins_done;
                        ++chain_index;
                        continue;  // 非載入失敗:不進 missing 清單
                    }

                    if (stored == RackSlot::Availability::kMissing ||
                        stored == RackSlot::Availability::kLoadFailed) {
                        // 已知 placeholder:原樣重建,不重新試爆(檔案記過原因);
                        // 遺失清單也要列(對使用者來說它仍是壞的)。
                        // (kDeferred 且未 bypass = 異常狀態,往下走正常載入途徑)
                        note_missing(stored == RackSlot::Availability::kMissing
                                         ? "plugin_missing"
                                         : "plugin_load_failed",
                                     stored_err.empty() ? "unavailable (from session file)"
                                                        : stored_err);
                        std::uint32_t instance_id = 0;
                        (void)engine.add_placeholder_plugin(new_id, path, class_id, plug_name,
                                                            bypassed, stored, stored_err, params,
                                                            instance_id);
                        if (monitor_bypassed)
                            (void)engine.set_monitor_bypass(instance_id, true);
                        ++plugins_done;
                        ++chain_index;
                        continue;
                    }

                    std::uint32_t instance_id = 0;
                    bool loaded = false;
                    std::string verr;
                    if (!restore_allowed(path, enforce_registry, approved_registry, verr)) {
                        // 未核准:fail closed,不送 preflight、不進 engine
                        note_missing("plugin_unapproved", verr);
                    } else if (const auto pf = run_preflight(path, class_id);
                               pf.budget_exhausted) {
                        note_missing("preflight_budget",
                                     "session restore worker budget exceeded — press "
                                     "retry to load this plugin");
                    } else if (pf.code != rmx::sandbox::PreflightFailure::kNone) {
                        note_missing(pf.code ==
                                             rmx::sandbox::PreflightFailure::kWorkerUnavailable
                                         ? "sandbox_unavailable"
                                         : "plugin_load_failed",
                                     pf.error);
                    } else if (auto fail = engine.add_plugin(new_id, path, class_id,
                                                             instance_id)) {
                        note_missing("plugin_load_failed", fail->message);
                    } else {
                        loaded = true;
                    }
                    if (loaded) {
                        if (!display_name.empty())
                            (void)engine.set_plugin_name(instance_id, display_name);
                        if (bypassed) (void)engine.set_bypass(instance_id, true);
                        if (monitor_bypassed)
                            (void)engine.set_monitor_bypass(instance_id, true);
                        for (const auto& [pid, v] : params)
                            (void)engine.set_param(instance_id, pid, v);
                        // state 套在同一個 quiescent 窗口,內部重放 host 參數值
                        // (state 內的參數不可信);失敗 = 只有參數值
                        if (stored_state)
                            (void)engine.apply_runtime_state(instance_id, *stored_state);
                        // set_param 只餵 RT;controller 也推,開 plugin GUI 才會顯示場景值
                        engine.sync_controller_params(instance_id);
                    } else {
                        // fail closed:placeholder 佔住原鏈位,metadata/params/bypass 全存
                        std::uint32_t ph_id = 0;
                        (void)engine.add_placeholder_plugin(
                            new_id, path, class_id, plug_name, bypassed,
                            RackSlot::Availability::kLoadFailed,
                            missing.back().is_object() && missing.back().contains("message")
                                ? missing.back()["message"].get<std::string>()
                                : std::string("load failed"),
                            params, ph_id);
                        // 自訂名稱也要套在 placeholder(存檔 name = 解析名,此處補 display_name;
                        // 之後 retry 載回成功時原名會被 class name 蓋寫,解析靠 display_name)
                        if (!display_name.empty())
                            (void)engine.set_plugin_name(ph_id, display_name);
                        if (monitor_bypassed)
                            (void)engine.set_monitor_bypass(ph_id, true);
                    }
                    ++plugins_done;
                    ++chain_index;
                }
            }
        }

        // dests 重接:全部軌建好後跑(舊 id → 新 id;map 不到 = 該 dest 丟棄;
        // #11:指到來源軌(audio/app)的 dest 先剔除,同軌其餘路由照常恢復)
        for (const auto& st : j["tracks"]) {
            if (!st.is_object() || !st.contains("trackId") ||
                !st["trackId"].is_number_unsigned() || !st.contains("dests") ||
                !st["dests"].is_array())
                continue;
            const auto old_id = st["trackId"].get<std::uint32_t>();
            const auto mine = id_map.find(old_id);
            if (mine == id_map.end()) continue;
            std::vector<std::uint32_t> dests;
            for (const auto& d : st["dests"]) {
                if (!d.is_number_unsigned()) continue;
                const auto it = id_map.find(d.get<std::uint32_t>());
                if (it == id_map.end()) continue;
                const auto kt = kind_map.find(d.get<std::uint32_t>());
                if (kt != kind_map.end() && source_kind(kt->second))
                    continue;  // 來源軌不可為目的地
                dests.push_back(it->second);
            }
            (void)engine.track_set_dests(mine->second, std::move(dests));
        }

        // sidechain 重接:fx 軌視角的來源清單(v2/v3 檔無此欄 = 空,同 latencyPolicy
        // 的版本閘模式);舊 id → 新 id,map 不到/非 input 軌 = 丟棄不炸
        for (const auto& st : j["tracks"]) {
            if (!st.is_object() || !st.contains("trackId") ||
                !st["trackId"].is_number_unsigned() || !st.contains("sidechain") ||
                !st["sidechain"].is_array())
                continue;
            const auto old_id = st["trackId"].get<std::uint32_t>();
            const auto mine = id_map.find(old_id);
            if (mine == id_map.end()) continue;
            std::vector<std::uint32_t> sources;
            for (const auto& s : st["sidechain"]) {
                if (!s.is_number_unsigned()) continue;
                const auto it = id_map.find(s.get<std::uint32_t>());
                if (it == id_map.end()) continue;
                const auto kt = kind_map.find(s.get<std::uint32_t>());
                if (kt != kind_map.end() && !source_kind(kt->second))
                    continue;  // 側鏈來源限 input 軌
                sources.push_back(it->second);
            }
            (void)engine.track_set_sidechain(mine->second, std::move(sources));
        }

        // 系統輸出(monitor/stream)唯一性 + 存在性:檔案缺 role(舊 v2)= 確定性
        // 指派/補建;重複 role = 留第一個。engine 端保證,不靠 UI
        (void)engine.ensure_system_outputs();
    }

    // 終止事件:進度條拉滿(reply 隨後就到,UI 靠 reply 清框;此事件確保 bar 100%)
    if (progress && plugins_total > 0)
        progress(plugins_total, plugins_total, "");

    applied = nlohmann::json{
        {"deviceKey", j.contains("deviceKey") && j["deviceKey"].is_string()
                          ? j["deviceKey"]
                          : nlohmann::json(nullptr)},
        {"sampleRate", j.contains("sampleRate") && j["sampleRate"].is_number_unsigned()
                           ? j["sampleRate"]
                           : nlohmann::json(nullptr)},
        {"bufferSize", j.contains("bufferSize") && j["bufferSize"].is_number_unsigned()
                           ? j["bufferSize"]
                           : nlohmann::json(nullptr)},
        {"missing", std::move(missing)},
    };
    return std::nullopt;
}

}  // namespace rmx::session
