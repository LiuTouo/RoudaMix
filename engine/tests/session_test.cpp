// session 單測(無 plugin 環境:v4 roundtrip / v2-v3 migration / 壞 slot / v1 拒載)。
// 真 plugin 的 save→load roundtrip 走 scripts/legacy/m5a-engine-tracks.ps1(pipe 層)。
// CHECK 而非 assert:Release/NDEBUG 下 assert 是 no-op,測試會空轉(M3 實測踩過)。
#include <cstdio>
#include <cstdlib>
#include <filesystem>

#include "audio_engine.hpp"
#include "sandbox.hpp"
#include "session.hpp"
#include "vst_registry.hpp"

#include <string>

#define CHECK(x)                                                              \
    do {                                                                      \
        if (!(x)) {                                                           \
            std::fprintf(stderr, "CHECK FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); \
            std::exit(EXIT_FAILURE);                                          \
        }                                                                     \
    } while (0)

static std::string read_text(const std::filesystem::path& p) {
    std::FILE* f = nullptr;
    if (_wfopen_s(&f, p.c_str(), L"rb") != 0 || f == nullptr) return {};
    std::string text;
    char buf[512];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) text.append(buf, n);
    std::fclose(f);
    return text;
}
static void write_text(const std::filesystem::path& p, const char* s) {
    std::FILE* f = nullptr;
    _wfopen_s(&f, p.c_str(), L"wb");
    std::fputs(s, f);
    std::fclose(f);
}

static const rmx::TrackNode& track_by_id(const rmx::AudioEngine& engine, std::uint32_t id) {
    for (const auto& track : engine.tracks())
        if (track.track_id == id) return track;
    CHECK(false);
    return engine.tracks().front();
}

int main() {
    std::filesystem::path tmp = std::filesystem::temp_directory_path() / "rmx-session-test";
    std::filesystem::create_directories(tmp);
    const auto file = tmp / "t.rmsession";

    rmx::AudioEngine e;

    // 1. 空 engine serialize:結構 + version
    {
        const nlohmann::json j = rmx::session::serialize(e);
        CHECK(j["roudamixSession"] == 4);
        CHECK(j["tracks"].is_array() && j["tracks"].empty());
        CHECK(j["deviceKey"].is_null() && j["sampleRate"].is_null());

        rmx::AudioEngine policies;
        CHECK(policies.ensure_system_outputs());
        const auto pj = rmx::session::serialize(policies);
        CHECK(pj["tracks"].size() == 2);
        CHECK(pj["tracks"][0]["systemRole"] == "monitor");
        CHECK(pj["tracks"][0]["latencyPolicy"] == "lowLatency");
        CHECK(pj["tracks"][1]["systemRole"] == "stream");
        CHECK(pj["tracks"][1]["latencyPolicy"] == "fullPdc");
    }

    // 2. 軌道結構 roundtrip:audio(sine)→fx→output 監聽,dests 鏈 + gain/mute
    {
        std::uint32_t a = 0, fx = 0, o = 0;
        CHECK(!e.track_add(rmx::TrackKind::kAudio, "Mic", 0x3ddc84, a));
        CHECK(!e.track_add(rmx::TrackKind::kFx, "FX", 0, fx));
        CHECK(!e.track_add(rmx::TrackKind::kOutput, "監聽", 0, o));
        rmx::TrackSource src;
        src.type = rmx::TrackSource::kSine;
        src.sine_freq = 880.0F;
        CHECK(!e.track_set_source(a, src));
        CHECK(!e.track_set_dests(a, {fx}));
        CHECK(!e.track_set_dests(fx, {o}));
        rmx::TrackOutput out;
        out.type = rmx::TrackOutput::kAsioOut;
        CHECK(!e.track_set_output(o, out));
        CHECK(!e.track_set(a, std::nullopt, std::nullopt, 0.5F, true));
        CHECK(!rmx::session::save(e, file));

        // 改掉 → load 復原
        CHECK(!e.track_set_dests(a, {}));
        CHECK(!e.track_set(a, std::nullopt, std::nullopt, 1.0F, false));
        nlohmann::json applied;
        CHECK(!rmx::session::load(e, file, applied));
        // 3 條(存檔內容)+ 自動補回的 stream 系統輸出 = 4
        CHECK(e.tracks().size() == 4);
        // 新 id != 舊 id,但 dests 鏈已重接;找 kind 對應驗
        const rmx::TrackNode* audio = nullptr;
        const rmx::TrackNode* fxt = nullptr;
        for (const auto& t : e.tracks()) {
            if (t.kind == rmx::TrackKind::kAudio) audio = &t;
            if (t.kind == rmx::TrackKind::kFx) fxt = &t;
        }
        CHECK(audio != nullptr && fxt != nullptr);
        CHECK(audio->source.type == rmx::TrackSource::kSine && audio->source.sine_freq == 880.0F);
        CHECK(audio->dests.size() == 1 && audio->dests[0] == fxt->track_id);
        CHECK(audio->mute && audio->gain == 0.5F);
        CHECK(applied["deviceKey"].is_null() && applied["sampleRate"].is_null());
    }

    // 2b. mic 來源(wasapiIn)roundtrip:空 deviceId = 預設麥克風(合法綁定;
    // 引擎未跑 + 空 id 免裝置列舉 = 無硬體可測)
    {
        const auto mic_file = tmp / "mic.rmsession";
        std::uint32_t a = 0;
        CHECK(!e.track_add(rmx::TrackKind::kAudio, "Mic", 0, a));
        rmx::TrackSource mic;
        mic.type = rmx::TrackSource::kWasapiIn;
        CHECK(!e.track_set_source(a, mic));
        CHECK(!rmx::session::save(e, mic_file));
        CHECK(!e.track_set_source(a, rmx::TrackSource{}));  // 改掉 → load 復原
        nlohmann::json applied;
        CHECK(!rmx::session::load(e, mic_file, applied));
        bool found = false;
        std::uint32_t mic_id = 0;
        for (const auto& t : e.tracks()) {
            if (t.source.type == rmx::TrackSource::kWasapiIn) {
                found = t.source.wasapi_in_id.empty();
                mic_id = t.track_id;  // load 重發 id,移除要用新的
            }
        }
        CHECK(found);
        CHECK(!e.track_remove(mic_id));  // 還原軌數,後續 block 假設不變
    }

    // 3. 檔案內容可讀 + 版本欄位正確
    {
        const auto j = nlohmann::json::parse(read_text(file), nullptr, false);
        CHECK(!j.is_discarded());
        CHECK(j["roudamixSession"] == 4);
        CHECK(j["tracks"].is_array() && j["tracks"].size() == 3);
    }

    // 3b. save overrides:UI 帶 deviceKey/sampleRate 蓋寫(免 start 過)
    {
        const auto ov = tmp / "ov.rmsession";
        const nlohmann::json overrides{{"deviceKey", "asio:dev1"}, {"sampleRate", 48000u}};
        CHECK(!rmx::session::save(e, ov, overrides));
        const auto j = nlohmann::json::parse(read_text(ov), nullptr, false);
        CHECK(!j.is_discarded());
        CHECK(j["deviceKey"] == "asio:dev1");
        CHECK(j["sampleRate"] == 48000);
    }

    // 4. 非 session 檔 → load false
    {
        const auto bad = tmp / "bad.rmsession";
        write_text(bad, "not json{");
        nlohmann::json applied;
        CHECK(rmx::session::load(e, bad, applied));
    }
    // 5. v1 檔(舊 rack 格式)→ 一律拒載
    {
        const auto bad = tmp / "v1.rmsession";
        write_text(bad,
                   R"({"roudamixSession":1,"rack":[{"pluginPath":"C:\\nope\\x.vst3"}],)"
                   R"("sineFreq":220.0,"source":"sine"})");
        nlohmann::json applied;
        CHECK(rmx::session::load(e, bad, applied));
        // 拒載 = 狀態不動(第 2 案的 3+1 條軌還在)
        CHECK(e.tracks().size() == 4);
    }
    // 6. 壞 slot(不存在 module)= 原位置 placeholder:metadata/params 全存、
    //    diagnostics 帶結構化資訊、軌與路由不整體失敗
    {
        // fail-closed 的原因碼依測試環境:worker exe 在(與測試同目錄,實際試爆後
        // module 載不動)= plugin_load_failed;worker 不在 = sandbox_unavailable
        const bool has_worker = !rmx::sandbox::worker_path().empty();
        const char* expect_code = has_worker ? "plugin_load_failed" : "sandbox_unavailable";
        const auto f2 = tmp / "miss.rmsession";
        write_text(f2,
                   R"({"roudamixSession":3,"tracks":[{"trackId":7,"kind":"audio","name":"Mic",)"
                   R"("color":255,"source":{"type":"sine","freq":440},"dests":[],"output":null,)"
                   R"("gain":1,"mute":false,"plugins":[{"pluginPath":"C:\\nope\\x.vst3",)"
                   R"("classId":"ABCD","name":"XComp","bypassed":true,"monitorBypassed":true,)"
                   R"("params":[{"paramId":1,"normalized":0.75}]}]}]})");
        nlohmann::json applied;
        CHECK(!rmx::session::load(e, f2, applied));
        // 1(Mic)+ 自動補回 monitor/stream 系統輸出 = 3
        CHECK(e.tracks().size() == 3);
        CHECK(e.tracks()[0].chain.size() == 1);  // placeholder 佔住原鏈位
        const auto& slot = e.tracks()[0].chain[0];
        CHECK(slot.is_placeholder());
        CHECK(slot.plugin == nullptr);
        CHECK(slot.name == "XComp");
        CHECK(slot.module_path == "C:\\nope\\x.vst3");
        CHECK(slot.class_id == "ABCD");
        CHECK(slot.bypass);  // 預設(deferBypassed=false)連 bypass 中也全加載
        CHECK(slot.monitor_bypass);
        CHECK(slot.param_values.size() == 1 && slot.param_values[0].first == 1 &&
              slot.param_values[0].second == 0.75);
        CHECK(slot.load_error.empty() == false);
        // structured diagnostics:trackId(舊 id)/index/name/path/code
        CHECK(applied["missing"].is_array() && applied["missing"].size() == 1);
        const auto& m = applied["missing"][0];
        CHECK(m["trackId"] == 7);
        CHECK(m["index"] == 0);
        CHECK(m["name"] == "XComp");
        CHECK(m["pluginPath"] == "C:\\nope\\x.vst3");
        CHECK(m["classId"] == "ABCD");
        CHECK(m["message"].is_string());
        CHECK(m["code"] == expect_code);
        CHECK(e.tracks()[0].name == "Mic");
        CHECK(e.tracks()[0].source.type == rmx::TrackSource::kSine);
        // 系統輸出補回:placeholder 場景也必須有恰好一組
        int monitors = 0, streams = 0;
        for (const auto& t : e.tracks()) {
            if (t.system_role == rmx::SystemRole::kMonitor) ++monitors;
            if (t.system_role == rmx::SystemRole::kStream) ++streams;
        }
        CHECK(monitors == 1 && streams == 1);
    }

    // 6b. placeholder roundtrip:含 placeholder 的 session 存檔 → load,metadata
    //     與 params/availability/loadError 原樣保留(重新儲存不得丟 placeholder)
    {
        CHECK(!rmx::session::save(e, file));  // 上一步載入的 1 軌 + placeholder
        const auto j = nlohmann::json::parse(read_text(file), nullptr, false);
        CHECK(!j.is_discarded());
        CHECK(j["tracks"][0]["plugins"][0]["availability"] == "loadFailed");
        CHECK(j["tracks"][0]["plugins"][0]["monitorBypassed"] == true);
        nlohmann::json applied;
        CHECK(!rmx::session::load(e, file, applied));
        CHECK(e.tracks().size() == 3);  // Mic + monitor + stream(role 已寫進檔)
        CHECK(e.tracks()[0].chain.size() == 1);
        const auto& slot = e.tracks()[0].chain[0];
        CHECK(slot.is_placeholder());
        CHECK(slot.availability == rmx::RackSlot::Availability::kLoadFailed);
        CHECK(slot.param_values.size() == 1 && slot.param_values[0].second == 0.75);
        CHECK(slot.bypass);
        CHECK(slot.monitor_bypass);
        CHECK(applied["missing"].size() == 1);
        CHECK(applied["missing"][0]["code"] == "plugin_load_failed");
    }

    // 6c. 延遲載入(load_session deferBypassed=true):bypass 中的 plugin 還原時
    //     不載 module = deferred 佔位(metadata/params/旗標全存、不進 missing 清單);
    //     存檔→重載仍 deferred;預設(false)= 走全加載(6 的 bypassed:true 途徑)
    {
        const auto f3 = tmp / "defer.rmsession";
        write_text(f3,
                   R"({"roudamixSession":4,"tracks":[{"trackId":7,"kind":"audio",)"
                   R"("name":"Mic","source":null,"dests":[],"output":null,)"
                   R"("gain":1,"mute":false,"plugins":[{"pluginPath":"C:\\nope\\x.vst3",)"
                   R"("classId":"ABCD","name":"XComp","bypassed":true,)"
                   R"("monitorBypassed":true,)"
                   R"("params":[{"paramId":1,"normalized":0.75}]}]}]})");
        nlohmann::json applied;
        CHECK(!rmx::session::load(e, f3, applied, /*defer_bypassed=*/true));
        CHECK(e.tracks()[0].chain.size() == 1);
        const auto& slot = e.tracks()[0].chain[0];
        CHECK(slot.is_placeholder());
        CHECK(slot.plugin == nullptr);
        CHECK(slot.availability == rmx::RackSlot::Availability::kDeferred);
        CHECK(slot.name == "XComp");
        CHECK(slot.bypass);  // 佔位維持 bypass;un-bypass(Router)才真的載
        CHECK(slot.monitor_bypass);
        CHECK(slot.param_values.size() == 1 && slot.param_values[0].second == 0.75);
        CHECK(slot.load_error.empty());
        // 非錯誤:不進 missing 診斷(重 plugin 掛著不拖慢還原、不警示)
        CHECK(applied["missing"].size() == 0);
        // roundtrip:存檔記 deferred → 重載仍 deferred(快啟動語意持久)
        const auto f4 = tmp / "defer2.rmsession";
        CHECK(!rmx::session::save(e, f4));
        const auto j = nlohmann::json::parse(read_text(f4), nullptr, false);
        CHECK(!j.is_discarded());
        CHECK(j["tracks"][0]["plugins"][0]["availability"] == "deferred");
        nlohmann::json applied2;
        CHECK(!rmx::session::load(e, f4, applied2, /*defer_bypassed=*/true));
        const auto& slot2 = e.tracks()[0].chain[0];
        CHECK(slot2.availability == rmx::RackSlot::Availability::kDeferred);
        CHECK(slot2.bypass);
        CHECK(applied2["missing"].size() == 0);
        // 檔案說 deferred 但未 bypass(異常狀態)= 退回正常載入途徑(loadFailed)
        write_text(f3,
                   R"({"roudamixSession":4,"tracks":[{"trackId":7,"kind":"audio",)"
                   R"("name":"Mic","source":null,"dests":[],"output":null,)"
                   R"("gain":1,"mute":false,"plugins":[{"pluginPath":"C:\\nope\\x.vst3",)"
                   R"("classId":"ABCD","name":"XComp","bypassed":false,)"
                   R"("availability":"deferred"}]}]})");
        nlohmann::json applied3;
        CHECK(!rmx::session::load(e, f3, applied3, /*defer_bypassed=*/true));
        const auto& slot3 = e.tracks()[0].chain[0];
        CHECK(slot3.availability != rmx::RackSlot::Availability::kDeferred);
        CHECK(applied3["missing"].size() == 1);
        // 同檔預設(false)= 全加載等待:bypass 中也照載(這裡路徑不存在 → loadFailed)
        nlohmann::json applied4;
        CHECK(!rmx::session::load(e, f4, applied4, /*defer_bypassed=*/false));
        const auto& slot4 = e.tracks()[0].chain[0];
        CHECK(slot4.availability == rmx::RackSlot::Availability::kLoadFailed);
        CHECK(applied4["missing"].size() == 1);
    }

    // 7. systemRole:檔案帶 role = 原樣;缺 role(舊 v2)= 確定性指派/補建;
    //    重複 role = 留第一個;存檔寫出 role
    {
        // 7a. 舊 v2(無 systemRole)、兩條 output 軌 → 第一條 monitor、第二條 stream
        const auto f3 = tmp / "legacy.rmsession";
        write_text(f3,
                   R"({"roudamixSession":2,"tracks":[)"
                   R"({"trackId":1,"kind":"output","name":"Out1","color":1,"source":null,)"
                   R"("dests":[],"output":null,"gain":1,"mute":false,"plugins":[]},)"
                   R"({"trackId":2,"kind":"output","name":"Out2","color":2,"source":null,)"
                   R"("dests":[],"output":null,"gain":1,"mute":false,"plugins":[]},)"
                   R"({"trackId":3,"kind":"audio","name":"Mic","color":3,"source":null,)"
                   R"("dests":[],"output":null,"gain":1,"mute":false,"plugins":[]}]})");
        nlohmann::json applied;
        CHECK(!rmx::session::load(e, f3, applied));
        CHECK(e.tracks().size() == 3);  // 不多建:兩條 output 軌剛好指派完
        CHECK(e.tracks()[0].name == "Out1" &&
              e.tracks()[0].system_role == rmx::SystemRole::kMonitor);
        CHECK(e.tracks()[0].latency_policy == rmx::OutputLatencyPolicy::kLowLatency);
        CHECK(e.tracks()[1].name == "Out2" &&
              e.tracks()[1].system_role == rmx::SystemRole::kStream);
        CHECK(e.tracks()[1].latency_policy == rmx::OutputLatencyPolicy::kFullPdc);
        CHECK(e.tracks()[2].system_role == rmx::SystemRole::kNone);

        // 7b. 重複 role:留第一個,第二個降級;缺 stream = 指派無 role 的 output 軌
        const auto f4 = tmp / "dup.rmsession";
        write_text(f4,
                   R"({"roudamixSession":2,"tracks":[)"
                   R"({"trackId":1,"kind":"output","name":"A","color":1,"source":null,)"
                   R"("dests":[],"output":null,"gain":1,"mute":false,"plugins":[],)"
                   R"("systemRole":"monitor"},)"
                   R"({"trackId":2,"kind":"output","name":"B","color":2,"source":null,)"
                   R"("dests":[],"output":null,"gain":1,"mute":false,"plugins":[],)"
                   R"("systemRole":"monitor"},)"
                   R"({"trackId":3,"kind":"audio","name":"C","color":3,"source":null,)"
                   R"("dests":[],"output":null,"gain":1,"mute":false,"plugins":[]}]})");
        CHECK(!rmx::session::load(e, f4, applied));
        // B 降級後被確定性指派成 stream(優先用現有軌,不新建)
        CHECK(e.tracks().size() == 3);
        int monitors = 0, streams = 0;
        for (const auto& t : e.tracks()) {
            if (t.system_role == rmx::SystemRole::kMonitor) ++monitors;
            if (t.system_role == rmx::SystemRole::kStream) ++streams;
        }
        CHECK(monitors == 1 && streams == 1);
        CHECK(e.tracks()[0].name == "A" &&
              e.tracks()[0].system_role == rmx::SystemRole::kMonitor);
        CHECK(e.tracks()[1].name == "B" &&
              e.tracks()[1].system_role == rmx::SystemRole::kStream);  // 降級後轉任 stream

        // 7c. 存檔寫出 role
        CHECK(!rmx::session::save(e, file));
        const auto j = nlohmann::json::parse(read_text(file), nullptr, false);
        CHECK(!j.is_discarded());
        int with_role = 0;
        for (const auto& t : j["tracks"]) if (!t["systemRole"].is_null()) ++with_role;
        CHECK(with_role == 2);

        // 7d. v3 明確 policy 覆蓋 role default。
        const auto f5 = tmp / "policy-v3.rmsession";
        write_text(f5,
                   R"({"roudamixSession":3,"tracks":[)"
                   R"({"trackId":1,"kind":"output","name":"M","color":1,"source":null,)"
                   R"("dests":[],"output":null,"gain":1,"mute":false,"plugins":[],)"
                   R"("systemRole":"monitor","latencyPolicy":"fullPdc"},)"
                   R"({"trackId":2,"kind":"output","name":"Aux","color":2,"source":null,)"
                   R"("dests":[],"output":null,"gain":1,"mute":false,"plugins":[],)"
                   R"("systemRole":"stream","latencyPolicy":"lowLatency"}]})");
        CHECK(!rmx::session::load(e, f5, applied));
        CHECK(e.tracks().size() == 2);
        CHECK(e.tracks()[0].latency_policy == rmx::OutputLatencyPolicy::kFullPdc);
        CHECK(e.tracks()[1].latency_policy == rmx::OutputLatencyPolicy::kLowLatency);
    }

    // 8. 系統輸出不可刪(engine 端權威;UI 只是第一道防線)
    {
        const rmx::TrackNode* sys = nullptr;
        for (const auto& t : e.tracks())
            if (t.system_role == rmx::SystemRole::kMonitor) sys = &t;
        CHECK(sys != nullptr);
        CHECK(e.track_remove(sys->track_id));
        // 一般軌照刪
        std::uint32_t plain = 0;
        CHECK(!e.track_add(rmx::TrackKind::kAudio, "Plain", 0, plain));
        CHECK(!e.track_remove(plain));
    }

    // 9. P1-F 原子寫入:temp → bak → replace;成功無 .tmp 殘留、保留一份 .bak;
    //    失敗(目錄不存在)原檔不動;.bak 可手動恢復(load 得回舊內容)
    {
        const auto f9 = tmp / "atomic.rmsession";
        const auto f9bak = tmp / "atomic.rmsession.bak";
        const auto f9tmp = tmp / "atomic.rmsession.tmp";
        std::filesystem::remove(f9);
        std::filesystem::remove(f9bak);
        std::filesystem::remove(f9tmp);
        CHECK(!rmx::session::save(e, f9));
        CHECK(std::filesystem::exists(f9));
        CHECK(!std::filesystem::exists(f9tmp));  // temp 已隨 rename 消失
        CHECK(!std::filesystem::exists(f9bak));  // 首次:無舊檔可備份
        const auto v1 = read_text(f9);

        // 改場景再存:.bak = 上一版(完整可恢復)
        std::uint32_t extra = 0;
        CHECK(!e.track_add(rmx::TrackKind::kAudio, "Extra", 0, extra));
        CHECK(!rmx::session::save(e, f9));
        CHECK(std::filesystem::exists(f9bak));
        CHECK(read_text(f9bak) == v1);  // .bak = 舊版內容
        CHECK(read_text(f9) != v1);     // 正式檔 = 新版

        // save 失敗(路徑指向不存在的目錄):原檔不動、err 帶原因
        const auto nowhere = tmp / "no_such_dir" / "x.rmsession";
        const auto save_fail = rmx::session::save(e, nowhere);
        CHECK(save_fail.has_value());
        CHECK(!save_fail->message.empty());
        CHECK(read_text(f9) != v1);

        // recovery:.bak 搬回正式檔位置 → load 得回舊場景(Extra 不在)
        std::filesystem::remove(f9);
        std::filesystem::rename(f9bak, f9);
        nlohmann::json applied;
        CHECK(!rmx::session::load(e, f9, applied));
        bool has_extra = false;
        for (const auto& t : e.tracks()) has_extra = has_extra || t.name == "Extra";
        CHECK(!has_extra);

        // 9b. 100 軌壓力(P1-H):add/dests/move/gain 正確性 + meter 預算降級
        //     (不需真 plugin/硬體:placeholder 由 load 路徑覆蓋,此處驗結構;
        //      fx 軌:鏈狀 dests 需要可接收路由的軌種,#11 起 audio/app 不可為 dest)
        std::vector<std::uint32_t> ids;
        for (int i = 0; i < 100; ++i) {
            std::uint32_t id = 0;
            CHECK(!e.track_add(rmx::TrackKind::kFx, "Fx" + std::to_string(i), 0, id));
            ids.push_back(id);
        }
        CHECK(e.tracks().size() >= 100);
        // 鏈狀 dests:id[i] → id[i+1](100 節點鏈,無環)
        {
            for (std::size_t i = 0; i + 1 < ids.size(); ++i)
                CHECK(!e.track_set_dests(ids[i], {ids[i + 1]}));
            // 環偵測:頭接到尾必須擋
            CHECK(e.track_set_dests(ids.back(), {ids.front()}));
        }
        // strip 預算:100 fx 軌 + 系統輸出 → 只有前 63 條(master 序)有錶
        {
            const auto plan = rmx::plan_telemetry_strips(e.tracks(), rmx::kTelemetryStrips);
            CHECK(plan.tracks.size() == e.tracks().size());
            int metered = 0;
            for (const auto& p : plan.tracks) metered += p.track_strip != rmx::kNoStrip;
            CHECK(metered == 63);  // strip 0 = engine 輸出,預算剩 63 給 track
        }
        // move:把最後一條移到最前 → master 序反轉驗證
        {
            const auto last_id = ids.back();
            const auto was_first = e.tracks().front().track_id;
            CHECK(!e.track_move(last_id, 0));
            CHECK(e.tracks().front().track_id == last_id);
            CHECK(e.tracks()[1].track_id == was_first);
        }
        // 存檔/載入 100 軌 roundtrip(原子寫入路徑 + 大檔)
        {
            const auto f100 = tmp / "big100.rmsession";
            CHECK(!rmx::session::save(e, f100));
            nlohmann::json applied100;
            CHECK(!rmx::session::load(e, f100, applied100));
            CHECK(e.tracks().size() >= 100);
            int fx_count = 0;
            for (const auto& t : e.tracks()) fx_count += t.name.rfind("Fx", 0) == 0;
            CHECK(fx_count == 100);
        }
    }

    // 10. 路由目的地限縮(#11):來源軌(audio/app)不可為目的地;混合有效+無效
    //     = 全有全無(原路由不變);session 載入只剔除無效邊、其餘照常恢復
    {
        rmx::AudioEngine e2;
        std::uint32_t vox = 0, app = 0, fx = 0, mon = 0, strm = 0;
        CHECK(!e2.track_add(rmx::TrackKind::kAudio, "Vox", 0, vox));
        CHECK(!e2.track_add(rmx::TrackKind::kApp, "App1", 0, app));
        CHECK(!e2.track_add(rmx::TrackKind::kFx, "FX", 0, fx));
        CHECK(!e2.track_add(rmx::TrackKind::kOutput, "監聽", 0, mon));
        CHECK(!e2.track_add(rmx::TrackKind::kOutput, "串流", 0, strm));
        const auto dests_of = [&](std::uint32_t id) -> const std::vector<std::uint32_t>* {
            for (const auto& t : e2.tracks())
                if (t.track_id == id) return &t.dests;
            return nullptr;
        };

        // 10a. 目的地含來源軌 → bad_command;FX / 輸出軌照常可接收;原路由不變
        CHECK(!e2.track_set_dests(fx, {mon}));
        const auto rej_audio = e2.track_set_dests(fx, {mon, vox});
        CHECK(rej_audio.has_value() && rej_audio->code == rmx::Err::kBadCommand);
        const auto rej_app = e2.track_set_dests(fx, {app});
        CHECK(rej_app.has_value() && rej_app->code == rmx::Err::kBadCommand);
        {
            const auto* d = dests_of(fx);
            CHECK(d != nullptr && d->size() == 1 && (*d)[0] == mon);
        }
        CHECK(!e2.track_set_dests(fx, {mon, strm}));
        CHECK(!e2.track_set_dests(vox, {fx, mon}));

        // 10b. 混合有效+無效 = 全有全無:整組不套用,原路由 {mon, strm} 不變
        const auto mixed = e2.track_set_dests(fx, {mon, vox});
        CHECK(mixed.has_value() && mixed->code == rmx::Err::kBadCommand);
        {
            const auto* d = dests_of(fx);
            CHECK(d != nullptr && d->size() == 2);
            CHECK((*d)[0] == mon && (*d)[1] == strm);
        }

        // 10c. session 載入:指到來源軌的 dest 被剔除、同軌其餘路由照常恢復
        //      (A 的 dests [12, 10]:12=output 有效、10=audio 無效剔除)
        const auto f10 = tmp / "destfilter.rmsession";
        write_text(f10,
                   "{\n"
                   "  \"roudamixSession\": 3,\n"
                   "  \"tracks\": [\n"
                   "    {\"trackId\": 10, \"kind\": \"audio\", \"name\": \"A\", "
                   "\"color\": 0, \"dests\": [12, 10]},\n"
                   "    {\"trackId\": 11, \"kind\": \"fx\", \"name\": \"F\", "
                   "\"color\": 0, \"dests\": [12]},\n"
                   "    {\"trackId\": 12, \"kind\": \"output\", \"name\": \"O\", "
                   "\"color\": 0, \"dests\": []}\n"
                   "  ]\n"
                   "}\n");
        nlohmann::json applied10;
        CHECK(!rmx::session::load(e2, f10, applied10));
        const rmx::TrackNode* a10 = nullptr;
        const rmx::TrackNode* f10n = nullptr;
        const rmx::TrackNode* o10 = nullptr;
        for (const auto& t : e2.tracks()) {
            if (t.kind == rmx::TrackKind::kAudio) a10 = &t;
            if (t.kind == rmx::TrackKind::kFx) f10n = &t;
            if (t.name == "O") o10 = &t;
        }
        CHECK(a10 != nullptr && f10n != nullptr && o10 != nullptr);
        // 純黑(0)是合法自訂色:存檔的 color 0 載入後不得被調色盤覆寫(重開變土黃 bug)
        CHECK(a10->color == 0);
        CHECK(f10n->color == 0);
        CHECK(a10->dests.size() == 1 && a10->dests[0] == o10->track_id);
        CHECK(f10n->dests.size() == 1 && f10n->dests[0] == o10->track_id);
    }

    // 11. #12 ASIO pair 多軌共用:獨佔檢查已移除,同 asioIn/asioOut pair 可多軌
    //     綁定(講話/唱歌雙鏈工作流);session round-trip 原樣恢復共用狀態
    {
        rmx::AudioEngine e3;
        std::uint32_t vox = 0, sing = 0;
        CHECK(!e3.track_add(rmx::TrackKind::kAudio, "Vox", 0, vox));
        CHECK(!e3.track_add(rmx::TrackKind::kAudio, "Sing", 0, sing));
        rmx::TrackSource src;
        src.type = rmx::TrackSource::kAsioIn;
        src.asio_in_ch = 0;
        CHECK(!e3.track_set_source(vox, src));
        src.mono = true;  // mono 共用:第二軌同 pair 帶 mono 格式照常
        CHECK(!e3.track_set_source(sing, src));

        std::uint32_t mon = 0, strm = 0;
        CHECK(!e3.track_add(rmx::TrackKind::kOutput, "Mon", 0, mon));
        CHECK(!e3.track_add(rmx::TrackKind::kOutput, "Strm", 0, strm));
        rmx::TrackOutput out;
        out.type = rmx::TrackOutput::kAsioOut;
        out.asio_out_ch = 0;
        CHECK(!e3.track_set_output(mon, out));
        CHECK(!e3.track_set_output(strm, out));  // 同 pair 疊加語意(#12)

        // round-trip:兩條共用輸入 + 兩條共用輸出原樣恢復
        CHECK(!rmx::session::save(e3, file));
        rmx::AudioEngine e4;
        nlohmann::json applied;
        CHECK(!rmx::session::load(e4, file, applied));
        int in0 = 0, out0 = 0;
        for (const auto& t : e4.tracks()) {
            if (t.kind == rmx::TrackKind::kAudio &&
                t.source.type == rmx::TrackSource::kAsioIn && t.source.asio_in_ch == 0)
                ++in0;
            if (t.kind == rmx::TrackKind::kOutput &&
                t.output.type == rmx::TrackOutput::kAsioOut && t.output.asio_out_ch == 0)
                ++out0;
        }
        CHECK(in0 == 2 && out0 == 2);

        // fan-out 解除:一軌改走他源,另一軌共用不受影響
        rmx::TrackSource sine;
        sine.type = rmx::TrackSource::kSine;
        CHECK(!e4.track_set_source(e4.tracks()[0].track_id, sine));
        const rmx::TrackNode* sing_n = nullptr;
        for (const auto& t : e4.tracks())
            if (t.kind == rmx::TrackKind::kAudio && t.source.type == rmx::TrackSource::kAsioIn)
                sing_n = &t;
        CHECK(sing_n != nullptr && sing_n->source.asio_in_ch == 0 && sing_n->source.mono);
    }

    // 12. #13 session restore 信任閘門:registry 環境下 pluginPath 需為「已核准」的
    //     本機 module(registry 成員 + fingerprint 未變);未核准/已變更/非本機 =
    //     placeholder(plugin_unapproved),不送 worker preflight、不進 engine。
    //     env 未設(直接跑 engine 的開發/探針流程)= 不做成員檢查,僅擋非本機路徑。
    {
        using rmx::vst_registry::Entry;
        using rmx::vst_registry::Registry;
        // 真實存在的 module 檔(內容隨意 — fingerprint 認 size/mtime)與其 registry entry
        const auto approved_mod = tmp / "approved.vst3";
        write_text(approved_mod, "dummy module");
        Registry reg;
        Entry entry;
        entry.path = approved_mod;
        std::string reg_err;
        CHECK(rmx::vst_registry::fingerprint(approved_mod, entry.fingerprint, reg_err));
        entry.classes.push_back({{"uid", "U"},
                                 {"name", "N"},
                                 {"vendor", "V"},
                                 {"version", "1"},
                                 {"subcategories", "Fx"}});
        reg.entries.push_back(entry);
        const auto regfile = tmp / "vst-registry.json";
        CHECK(rmx::vst_registry::save_atomic(regfile, reg, reg_err));

        // 單軌單 plugin 的 session;load 後 applied = missing diagnostics。
        // extra = 併入 plugin 物件的額外欄位(bypassed/params 等),預設空。
        const auto gate_load = [&](const std::string& plugin_path, nlohmann::json& applied,
                                   rmx::AudioEngine& g, const nlohmann::json& extra = {}) {
            nlohmann::json plugin{{"pluginPath", plugin_path},
                                  {"classId", "CID"},
                                  {"name", "P"}};
            if (extra.is_object())
                for (const auto& [k, v] : extra.items()) plugin[k] = v;
            const nlohmann::json j = {
                {"roudamixSession", 3},
                {"tracks",
                 nlohmann::json::array({nlohmann::json{
                     {"trackId", 1},
                     {"kind", "audio"},
                     {"name", "T"},
                     {"color", 0},
                     {"dests", nlohmann::json::array()},
                     {"output", nullptr},
                     {"plugins", nlohmann::json::array({plugin})},
                 }})},
            };
            const auto f = tmp / "gate.rmsession";
            write_text(f, j.dump().c_str());
            CHECK(!rmx::session::load(g, f, applied));
        };
        const bool has_worker = !rmx::sandbox::worker_path().empty();

        _wputenv_s(L"ROUDAMIX_VST_REGISTRY", regfile.c_str());

        // 12a. 已核准 + fingerprint 未變 → 閘門放行,走原本 preflight 流程
        //      (worker 在 = dummy 載不動 = plugin_load_failed;不在 = sandbox_unavailable)
        {
            rmx::AudioEngine g;
            nlohmann::json applied;
            gate_load(rmx::vst_registry::path_utf8(approved_mod), applied, g);
            CHECK(applied["missing"][0]["code"] ==
                  (has_worker ? "plugin_load_failed" : "sandbox_unavailable"));
        }

        // 12a-2. C.7b：registry 記錄「同 fingerprint 已載入成功」的 class → 跳過
        //        sandbox preflight（worker 在與否皆同）→ 直接 engine 載入；dummy
        //        module 載不動 = plugin_load_failed（無 worker 環境不再 sandbox_unavailable）
        {
            reg.entries[0].verified = {"CID"};
            CHECK(rmx::vst_registry::save_atomic(regfile, reg, reg_err),
                  "verified entry save");
            rmx::AudioEngine g;
            nlohmann::json applied;
            gate_load(rmx::vst_registry::path_utf8(approved_mod), applied, g);
            CHECK(applied["missing"][0]["code"] == "plugin_load_failed",
                  "verified class skips sandbox preflight");
            reg.entries[0].verified.clear();
            CHECK(rmx::vst_registry::save_atomic(regfile, reg, reg_err),
                  "registry restored without verified");
        }

        // 12b. 本機路徑、檔案存在、但不在 registry = 未核准;
        //      placeholder 佔住原鏈位,metadata 全存、不參與 DSP
        {
            const auto unapproved_mod = tmp / "unapproved.vst3";
            write_text(unapproved_mod, "dummy module");
            rmx::AudioEngine g;
            nlohmann::json applied;
            gate_load(rmx::vst_registry::path_utf8(unapproved_mod), applied, g,
                      {{"bypassed", true},
                       {"params", nlohmann::json::array(
                                      {nlohmann::json{{"paramId", 3},
                                                      {"normalized", 0.25}}})}});
            CHECK(applied["missing"][0]["code"] == "plugin_unapproved");
            CHECK(applied["missing"][0]["pluginPath"] ==
                  rmx::vst_registry::path_utf8(unapproved_mod));
            CHECK(g.tracks()[0].chain.size() == 1);
            const auto& slot = g.tracks()[0].chain[0];
            CHECK(slot.is_placeholder() && slot.plugin == nullptr);
            CHECK(slot.name == "P");
            CHECK(slot.class_id == "CID");
            CHECK(slot.module_path == rmx::vst_registry::path_utf8(unapproved_mod));
            CHECK(slot.bypass);  // 預設全加載:bypass 中也過閘門/試爆
            CHECK(slot.param_values.size() == 1 && slot.param_values[0].first == 3 &&
                  slot.param_values[0].second == 0.25);
            CHECK(slot.load_error.empty() == false);
        }

        // 12c. registry 成員但檔案在核准後變更(size/mtime 變)= 重新核准
        write_text(approved_mod, "dummy module CHANGED");
        {
            rmx::AudioEngine g;
            nlohmann::json applied;
            gate_load(rmx::vst_registry::path_utf8(approved_mod), applied, g);
            CHECK(applied["missing"][0]["code"] == "plugin_unapproved");
        }

        // 12d. 非本機絕對路徑(UNC/device)= 拒;不送 preflight
        {
            rmx::AudioEngine g;
            nlohmann::json applied;
            gate_load("\\\\server\\share\\x.vst3", applied, g);
            CHECK(applied["missing"][0]["code"] == "plugin_unapproved");
        }
        {
            rmx::AudioEngine g;
            nlohmann::json applied;
            gate_load("\\\\.\\pipe\\x.vst3", applied, g);
            CHECK(applied["missing"][0]["code"] == "plugin_unapproved");
        }

        // 12e. registry 檔壞 = 無核准清單 → fail closed(全部視為未核准)
        {
            const auto badreg = tmp / "bad-registry.json";
            write_text(badreg, "{not a registry");
            _wputenv_s(L"ROUDAMIX_VST_REGISTRY", badreg.c_str());
            rmx::AudioEngine g;
            nlohmann::json applied;
            gate_load(rmx::vst_registry::path_utf8(approved_mod), applied, g);
            CHECK(applied["missing"][0]["code"] == "plugin_unapproved");
        }

        // 12f. env 未設(探針/直接跑 engine):不做 registry 成員檢查 → 原流程
        _wputenv_s(L"ROUDAMIX_VST_REGISTRY", L"");
        {
            rmx::AudioEngine g;
            nlohmann::json applied;
            gate_load(rmx::vst_registry::path_utf8(approved_mod), applied, g);
            CHECK(applied["missing"][0]["code"] ==
                  (has_worker ? "plugin_load_failed" : "sandbox_unavailable"));
        }
    }

    // 13. #14 資源預算(CWE-400/770):外部檔在動 live 狀態「前」有整檔/結構
    //     總量上限;超限 = 拒載且狀態不動(不 terminate、不放大記憶體)
    {
        // 13a. 整檔 byte cap:~69MiB 檔(超過 64MiB 上限)拒載,原軌不動
        {
            const auto big = tmp / "big.rmsession";
            std::FILE* bf = nullptr;
            _wfopen_s(&bf, big.c_str(), L"wb");
            CHECK(bf != nullptr);
            const std::string chunk(4096, ' ');
            for (int i = 0; i < 17000; ++i)
                std::fwrite(chunk.data(), 1, chunk.size(), bf);
            std::fclose(bf);
            const auto before = e.tracks().size();
            nlohmann::json applied;
            CHECK(rmx::session::load(e, big, applied));
            CHECK(e.tracks().size() == before);
        }

        // 13b. JSON 深度上限:1000 層巢狀(nlohmann 無深度限制,遞迴會爆棧)拒載
        {
            const auto deep = tmp / "deep.rmsession";
            std::string s = R"({"roudamixSession":3,"tracks":[{"kind":)";
            s += std::string(1000, '[') + std::string(1000, ']') + "}]}";
            write_text(deep, s.c_str());
            nlohmann::json applied;
            CHECK(rmx::session::load(e, deep, applied));
        }

        // 13c. 軌數上限(kMaxTracks):200 條 minimal track = 整檔拒載、狀態不動
        //      (極小 track 物件可放大成每軌 384KiB RT buffer;不得靜默截斷)
        {
            std::string s = R"({"roudamixSession":3,"tracks":[)";
            for (int i = 0; i < 200; ++i) {
                if (i != 0) s += ",";
                s += R"({"kind":"fx","name":"t"})";
            }
            s += "]}";
            const auto many = tmp / "many.rmsession";
            write_text(many, s.c_str());
            rmx::AudioEngine fresh;
            nlohmann::json applied;
            CHECK(rmx::session::load(fresh, many, applied));
            CHECK(fresh.tracks().empty());  // 拒載 = live 狀態原封不動
        }

        // 13d. 每軌 plugin 鏈上限(kMaxChain):300 個已知 placeholder(availability
        //      = missing → 走 placeholder 路徑、不碰 worker,測試可決定論)截到上限
        {
            // raw string 內不能出現 `)"`(會提前關閉 literal),plugins 陣列開頭拆開串
            std::string s =
                R"({"roudamixSession":3,"tracks":[{"kind":"fx","name":"c","plugins":)";
            s += '[';
            for (int i = 0; i < 300; ++i) {
                if (i != 0) s += ",";
                s += R"({"pluginPath":"C:\\nope\\x.vst3","name":"p","availability":"missing"})";
            }
            s += "]}]}";
            const auto chained = tmp / "chained.rmsession";
            write_text(chained, s.c_str());
            rmx::AudioEngine fresh;
            nlohmann::json applied;
            CHECK(!rmx::session::load(fresh, chained, applied));
            CHECK(fresh.tracks()[0].chain.size() == rmx::kMaxChain);
            CHECK(applied["missing"].size() == rmx::kMaxChain);
        }

        // 13e. 每 plugin 參數上限(kMaxParams):10000 筆 params 截到上限
        {
            std::string s = "{\"roudamixSession\":3,\"tracks\":[{\"kind\":\"fx\","
                            "\"name\":\"c\",\"plugins\":[{\"pluginPath\":\"C:\\\\nope\\\\x.vst3\","
                            "\"name\":\"p\",\"availability\":\"missing\",\"params\":[";
            for (int i = 0; i < 10000; ++i) {
                if (i != 0) s += ",";
                s += "{\"paramId\":" + std::to_string(i) + ",\"normalized\":0.5}";
            }
            s += "]}]}]}";  // params] plugin} plugins] track} tracks] root}
            const auto params = tmp / "params.rmsession";
            write_text(params, s.c_str());
            rmx::AudioEngine fresh;
            nlohmann::json applied;
            CHECK(!rmx::session::load(fresh, params, applied));
            CHECK(fresh.tracks()[0].chain[0].param_values.size() == rmx::kMaxParams);
        }
    }

    // 14. API 接收 FX 的來源清單；圖上儲存來源 -> FX 的 outgoing 邊。
    {
        rmx::AudioEngine sidechains;
        std::uint32_t vox = 0, music = 0, fx = 0, other_fx = 0, output = 0;
        CHECK(!sidechains.track_add(rmx::TrackKind::kAudio, "Vox", 0, vox));
        CHECK(!sidechains.track_add(rmx::TrackKind::kApp, "Music", 0, music));
        CHECK(!sidechains.track_add(rmx::TrackKind::kFx, "Ducker", 0, fx));
        CHECK(!sidechains.track_add(rmx::TrackKind::kFx, "Other", 0, other_fx));
        CHECK(!sidechains.track_add(rmx::TrackKind::kOutput, "Output", 0, output));
        CHECK(!sidechains.track_set_sidechain(fx, {music, vox, vox}));
        CHECK(track_by_id(sidechains, fx).sidechain_dests.empty());
        CHECK((track_by_id(sidechains, vox).sidechain_dests == std::vector<std::uint32_t>{fx}));
        CHECK((track_by_id(sidechains, music).sidechain_dests == std::vector<std::uint32_t>{fx}));

        // main 和 aux 同向進同一 FX 並非循環；兩種設定順序都應接受。
        CHECK(!sidechains.track_set_dests(vox, {fx}));
        CHECK(!sidechains.track_set_sidechain(fx, {}));
        CHECK(!sidechains.track_set_sidechain(fx, {vox, music}));
        CHECK(!sidechains.track_set_dests(vox, {}));
        CHECK(!sidechains.track_set_sidechain(other_fx, {vox}));

        const auto before_invalid = rmx::session::serialize(sidechains);
        CHECK(sidechains.track_set_sidechain(999999, {vox})->code == rmx::Err::kTrackNotFound);
        CHECK(sidechains.track_set_sidechain(vox, {music})->code == rmx::Err::kBadCommand);
        CHECK(sidechains.track_set_sidechain(fx, {fx})->code == rmx::Err::kBadCommand);
        CHECK(sidechains.track_set_sidechain(fx, {vox, 999999})->code == rmx::Err::kTrackNotFound);
        CHECK(sidechains.track_set_sidechain(fx, {output})->code == rmx::Err::kBadCommand);
        CHECK(sidechains.track_set_sidechain(fx, {other_fx})->code == rmx::Err::kBadCommand);
        CHECK(rmx::session::serialize(sidechains) == before_invalid);

        // 替換/清空僅影響指定 FX；其他 FX 的側鏈與 main 路由必須保留。
        CHECK(!sidechains.track_set_dests(vox, {other_fx}));
        CHECK(!sidechains.track_set_sidechain(fx, {music}));
        CHECK((track_by_id(sidechains, vox).sidechain_dests == std::vector<std::uint32_t>{other_fx}));
        CHECK(!sidechains.track_set_sidechain(fx, {}));
        CHECK(track_by_id(sidechains, music).sidechain_dests.empty());
        CHECK((track_by_id(sidechains, vox).dests == std::vector<std::uint32_t>{other_fx}));
        CHECK(!sidechains.track_set_sidechain(fx, {music, vox}));
        CHECK(!sidechains.track_remove(music));
        CHECK((track_by_id(sidechains, vox).sidechain_dests == std::vector<std::uint32_t>{fx, other_fx}));
        CHECK(!sidechains.track_remove(fx));
        CHECK((track_by_id(sidechains, vox).sidechain_dests == std::vector<std::uint32_t>{other_fx}));
        CHECK(!sidechains.track_set_sidechain(other_fx, {}));
        CHECK(track_by_id(sidechains, vox).sidechain_dests.empty());
    }

    // 15. session v4 roundtrip:sidechain 以 fx 軌視角(來源清單)存取;
    //     v3 檔(無 sidechain 欄)載入 = 側鏈為空,不 fail。
    {
        rmx::AudioEngine sidechains;
        std::uint32_t vox = 0, music = 0, fx = 0;
        CHECK(!sidechains.track_add(rmx::TrackKind::kAudio, "Vox", 0, vox));
        CHECK(!sidechains.track_add(rmx::TrackKind::kAudio, "Music", 0, music));
        CHECK(!sidechains.track_add(rmx::TrackKind::kFx, "Ducker", 0, fx));
        CHECK(!sidechains.track_set_dests(vox, {fx}));
        CHECK(!sidechains.track_set_sidechain(fx, {vox, music}));
        const auto saved = rmx::session::serialize(sidechains);
        CHECK(saved["roudamixSession"] == 4);
        for (const auto& track : saved["tracks"]) {
            if (track["trackId"] == fx)
                CHECK(track["sidechain"] == nlohmann::json::array({vox, music}));
            else
                CHECK(track["sidechain"].empty());
        }
        const auto sc_file = tmp / "sidechain.rmsession";
        CHECK(!rmx::session::save(sidechains, sc_file));
        CHECK(!sidechains.track_set_sidechain(fx, {}));
        nlohmann::json applied;
        CHECK(!rmx::session::load(sidechains, sc_file, applied));
        const rmx::TrackNode* fx2 = nullptr;
        std::uint32_t vox2 = 0;
        // 載入後 id 全新:以 name 對應
        std::uint32_t music2 = 0;
        for (const auto& t : sidechains.tracks()) {
            if (t.name == "Ducker") fx2 = &t;
            if (t.name == "Vox") vox2 = t.track_id;
            if (t.name == "Music") music2 = t.track_id;
        }
        CHECK(fx2 != nullptr && vox2 != 0 && music2 != 0);
        CHECK(fx2->sidechain_dests.empty());
        CHECK((track_by_id(sidechains, vox2).sidechain_dests == std::vector<std::uint32_t>{fx2->track_id}));
        CHECK((track_by_id(sidechains, music2).sidechain_dests == std::vector<std::uint32_t>{fx2->track_id}));
        CHECK((track_by_id(sidechains, vox2).dests == std::vector<std::uint32_t>{fx2->track_id}));

        // v4 懸空/錯型來源被略過，但有效來源仍保留。
        auto dangling = saved;
        dangling["tracks"][2]["sidechain"] = nlohmann::json::array({vox, 999999, fx, "bad"});
        write_text(sc_file, dangling.dump().c_str());
        rmx::AudioEngine restored;
        CHECK(!rmx::session::load(restored, sc_file, applied));
        CHECK(restored.tracks()[2].sidechain_dests.empty());
        CHECK((restored.tracks()[0].sidechain_dests == std::vector<std::uint32_t>{restored.tracks()[2].track_id}));
        CHECK(restored.tracks()[1].sidechain_dests.empty());

        // 舊檔缺少 sidechain 欄位，載入後所有側鏈為空。
        for (const auto version : {2, 3}) {
            auto legacy = saved;
            legacy["roudamixSession"] = version;
            for (auto& track : legacy["tracks"]) track.erase("sidechain");
            write_text(sc_file, legacy.dump().c_str());
            CHECK(!rmx::session::load(restored, sc_file, applied));
            for (const auto& track : restored.tracks()) CHECK(track.sidechain_dests.empty());
        }
    }

    // 16. 插件自訂名稱(display_name):placeholder 重建保留;serialize 寫解析名 +
    //     displayName(僅自訂時);set_plugin_name 改名/清空(空 = 恢復原名)。
    //     plugin 載不入(env 未設 + dummy 內容)→ placeholder,但不影響名稱 metadata。
    {
        const nlohmann::json j = {
            {"roudamixSession", 4},
            {"deviceKey", nullptr},
            {"sampleRate", nullptr},
            {"bufferSize", nullptr},
            {"tracks",
             nlohmann::json::array({nlohmann::json{
                 {"trackId", 1},
                 {"kind", "audio"},
                 {"name", "T"},
                 {"color", 0},
                 {"dests", nlohmann::json::array()},
                 {"output", nullptr},
                 {"plugins",
                  nlohmann::json::array({nlohmann::json{
                      {"pluginPath", "C:\\nope\\ghost.vst3"},
                      {"classId", "CID"},
                      {"name", "Ghost"},              // 解析名(存檔時的 display())
                      {"displayName", "我的 ghost"},  // 自訂名
                      {"bypassed", false},
                  }})},
             }})},
        };
        const auto f16 = tmp / "display-name.rmsession";
        write_text(f16, j.dump().c_str());

        rmx::AudioEngine g;
        nlohmann::json applied;
        CHECK(!rmx::session::load(g, f16, applied));  // placeholder 佔位不算整體失敗
        CHECK(g.tracks()[0].chain.size() == 1);
        const auto& slot = g.tracks()[0].chain[0];
        CHECK(slot.is_placeholder());
        CHECK(slot.name == "Ghost");
        CHECK(slot.display_name == "我的 ghost");
        CHECK(slot.display() == "我的 ghost");

        // set_plugin_name:trim、空 = 恢復原名、未知 instance
        const auto id = slot.instance_id;
        CHECK(!g.set_plugin_name(id, "  新名稱  "));
        CHECK(g.tracks()[0].chain[0].display_name == "新名稱");
        CHECK(g.tracks()[0].chain[0].display() == "新名稱");
        CHECK(!g.set_plugin_name(id, "   \t\n"));
        CHECK(g.tracks()[0].chain[0].display_name.empty());
        CHECK(g.tracks()[0].chain[0].display() == "Ghost");
        CHECK(g.set_plugin_name(999999, "x")->code == rmx::Err::kPluginNotFound);

        // serialize:未自訂 → name = 原名、無 displayName
        CHECK(!rmx::session::save(g, f16));
        auto out = nlohmann::json::parse(read_text(f16));
        const auto& p0 = out["tracks"][0]["plugins"][0];
        CHECK(p0["name"] == "Ghost");
        CHECK(p0.contains("displayName") == false || p0["displayName"].is_null());

        // 自訂後 serialize:name = 解析名、displayName 存自訂;roundtrip 保留
        CHECK(!g.set_plugin_name(id, "客製"));
        CHECK(!rmx::session::save(g, f16));
        out = nlohmann::json::parse(read_text(f16));
        const auto& p1 = out["tracks"][0]["plugins"][0];
        CHECK(p1["name"] == "客製");
        CHECK(p1["displayName"] == "客製");

        rmx::AudioEngine g2;
        nlohmann::json applied2;
        CHECK(!rmx::session::load(g2, f16, applied2));
        CHECK(g2.tracks()[0].chain[0].display() == "客製");
        CHECK(g2.tracks()[0].chain[0].name == "客製");
    }

    // 17. followSystemVolume:新軌預設跟隨(監聽開)、串流不套;存檔寫出檔位值;
    //     舊檔無此欄位 = 預設 true,不 fail。
    {
        const auto f17 = tmp / "follow-volume.rmsession";
        rmx::AudioEngine v;
        std::uint32_t app = 0, mic = 0;
        CHECK(!v.track_add(rmx::TrackKind::kApp, "Music", 0, app));
        CHECK(!v.track_add(rmx::TrackKind::kAudio, "Mic", 0, mic));
        CHECK(track_by_id(v, app).follow_system_volume);
        CHECK(track_by_id(v, mic).follow_system_volume);
        CHECK(!v.track_set(app, std::nullopt, std::nullopt, std::nullopt, std::nullopt, false));
        CHECK(!track_by_id(v, app).follow_system_volume);
        CHECK(!rmx::session::save(v, f17));
        auto saved = nlohmann::json::parse(read_text(f17));
        CHECK(saved["tracks"][0]["followSystemVolume"] == false);
        CHECK(saved["tracks"][1]["followSystemVolume"] == true);

        rmx::AudioEngine re;
        nlohmann::json applied;
        CHECK(!rmx::session::load(re, f17, applied));
        CHECK(!re.tracks()[0].follow_system_volume);
        CHECK(re.tracks()[1].follow_system_volume);

        for (auto& track : saved["tracks"]) track.erase("followSystemVolume");
        write_text(f17, saved.dump().c_str());
        rmx::AudioEngine legacy;
        CHECK(!rmx::session::load(legacy, f17, applied));
        for (const auto& track : legacy.tracks()) CHECK(track.follow_system_volume);
    }

    std::filesystem::remove_all(tmp);
    std::printf("session_test PASSED\n");
    return 0;
}