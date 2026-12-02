// Engine 核心:ASIO device + 多軌 track graph + meter accumulate + SHM publish。
// 控制面由 Router 呼叫 start/stop/track_*;RT callback 只碰 atomic 與
// snapshot。M5:單鏈 rack 改為多軌 DAG(見 track_graph.hpp)。
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include <windows.h>

#include "asio_device.hpp"
#include "failure.hpp"
#include "graph_retire.hpp"
#include "loudness.hpp"
#include "rack.hpp"
#include "telemetry.hpp"
#include "track_graph.hpp"
#include "wasapi_clock.hpp"

namespace rmx {

// start(device_key) 的 WASAPI master sentinel(CLSID 是 GUID 字串,無碰撞;
// session deviceKey / UI lastWorkingDevice 透明持久化)
inline constexpr char kWasapiMasterKey[] = "wasapi";

struct EngineStatusInfo {
    bool running{};
    std::string device_key;   // 空 = 未選
    float sample_rate{};      // 0 = 未啟動
    std::uint32_t buffer_size{};
    std::uint32_t input_latency{};
    std::uint32_t output_latency{};
    std::uint64_t xruns{};
    std::uint32_t track_count{};
    std::uint32_t plugin_fails{};  // RT plugin process 失敗累計
    std::string error;        // 最近錯誤(空 = 無)
};

// 值快照：不持有來源 instance、佇列或 editor，來源刪除後仍可貼上。
struct PluginSnapshot {
    std::string module_path, class_id, name;
    std::string display_name;  // 自訂名稱(空 = 未自訂);複製/貼上時保留
    Vst3RuntimeState state;
    std::vector<std::pair<std::uint32_t, double>> params;
    bool bypass{}, monitor_bypass{};
};

class AudioEngine final : public IAudioCallback {
public:
    AudioEngine();
    ~AudioEngine();

    std::optional<Failure> capture_plugin(std::uint32_t instance_id, PluginSnapshot& snapshot);
    std::optional<Failure> insert_plugin_snapshot(const PluginSnapshot& snapshot,
        std::uint32_t track_id, std::size_t index, std::uint32_t& instance_id);

    // 裝置列舉 + 輕量 probe(開 driver 讀能力後即關;單 driver 崩由上層 SEH 吸收)
    struct DeviceSummary {
        std::string key, name;
        std::uint32_t max_in{}, max_out{}, min_buffer{}, max_buffer{}, preferred_buffer{};
        std::vector<std::uint32_t> sample_rates;
        std::vector<std::uint32_t> buffer_sizes;  // granularity 展開(driver 真正接受的)
        std::uint32_t current_sample_rate{};      // driver 現行率(硬體面板才是權威)
        std::vector<std::string> input_names;     // per-channel 名稱(UI 下拉)
        std::vector<std::string> output_names;
    };
    std::vector<DeviceSummary> list_devices();

    // M5b:正在出聲的 app(active audio sessions,掃全部 active render endpoints;
    // UI 程序選擇器用)
    struct AudioAppInfo {
        std::uint32_t pid{};
        std::string name;
        std::string path;  // P1-C:exe 完整路徑(辨識同名程序;拿不到 = 空)
    };
    std::vector<AudioAppInfo> list_audio_apps();
    // M5c:WASAPI render endpoints(串流軌裝置選擇器用;default = 預設裝置)
    struct RenderDeviceInfo {
        std::string id, name;
        bool is_default{};
        std::uint32_t sample_rate{};  // mix format 率
    };
    std::vector<RenderDeviceInfo> list_render_devices();
    // M6:WASAPI capture endpoints(mic 來源選擇器 + track_set_source 驗證;
    // default = 預設麥克風 eCapture/eMultimedia,與 MicCapture 綁定一致)
    struct CaptureDeviceInfo {
        std::string id, name;
        bool is_default{};
        std::uint32_t sample_rate{};  // mix format 率
    };
    std::vector<CaptureDeviceInfo> list_capture_devices();
    // M5b/M5c:capture/render pump 偵錯(程序結束/裝置失效)→ main thread
    // PostMessage 轉 handle_track_failed(track_id);engine 不鎖、不碰 pipe
    void set_capture_failed_cb(std::function<void(std::uint32_t)> cb) {
        capture_failed_cb_ = std::move(cb);
    }
    void set_system_volume_cb(std::function<void(std::uint32_t)> cb) {
        system_volume_cb_ = std::move(cb);
    }
    void set_latency_changed_cb(std::function<void(std::uint32_t, bool)> cb) {
        latency_changed_cb_ = std::move(cb);
    }
    // VST callback 只置 atomic mailbox；publish thread 再排 message，main thread
    // 持 engine mutex 後在此刷新並交易 graph。
    void handle_latency_changed(std::uint32_t instance_id, bool monitor_shadow);
    void handle_track_failed(std::uint32_t track_id);  // main thread 專屬(capture 或 render)

    // 控制面回報慣例:std::optional<Failure>,nullopt = 成功;code 分類由本層
    // 決定(enum 集合 = protocol error codes,見 failure.hpp)
    std::optional<Failure> start(const std::string& device_key,
                                 std::optional<std::uint32_t> sample_rate,
                                 std::optional<std::uint32_t> buffer_size);
    void stop() noexcept;
    std::optional<Failure> start_loudness(std::uint32_t track_id, LoudnessReport& report);
    std::optional<Failure> get_loudness_report(const std::string& id, LoudnessReport& report) const;
    std::optional<Failure> reset_loudness(const std::string& id, LoudnessReport& report);
    void stop_loudness(const std::string& id) noexcept;
    void clear_loudness() noexcept;
    std::optional<Failure> open_control_panel();
    // 硬體面板程序開啟中(>0):期間禁 start/rebuild driver(panel thread 在 driver 內)
    [[nodiscard]] bool panel_open() const noexcept {
        return panel_open_.load(std::memory_order_acquire) > 0;
    }

    // ---- tracks(控制面;全部由 Router 的臨界區序列化)----
    std::optional<Failure> track_add(TrackKind kind, const std::string& name,
                                     std::uint32_t color, std::uint32_t& track_id);
    std::optional<Failure> track_remove(std::uint32_t track_id);
    std::optional<Failure> track_set(std::uint32_t track_id, std::optional<std::string> name,
                                     std::optional<std::uint32_t> color,
                                     std::optional<float> gain, std::optional<bool> mute,
                                     std::optional<bool> follow_system_volume = std::nullopt);
    std::optional<Failure> track_set_output_latency_policy(std::uint32_t track_id,
                                                           OutputLatencyPolicy policy);
    std::optional<Failure> track_set_source(std::uint32_t track_id, const TrackSource& source);
    std::optional<Failure> track_set_dests(std::uint32_t track_id,
                                           std::vector<std::uint32_t> dests);
    // 側鏈路由:trackId(kFx)接收 sources(kAudio/kApp)的 post-fader tap,
    // 只進該軌 plugin 的 aux input,不進可聽混音。驗證/回滾與 track_set_dests 同款。
    std::optional<Failure> track_set_sidechain(std::uint32_t track_id,
                                               std::vector<std::uint32_t> sources);
    std::optional<Failure> track_set_output(std::uint32_t track_id, const TrackOutput& output);
    std::optional<Failure> track_move(std::uint32_t track_id, std::size_t new_index);

    // ---- plugins(簽名與 M4 相同,只是搜尋/插入範圍變成各軌 chain)----
    std::optional<Failure> add_plugin(std::uint32_t track_id, const std::string& module_path,
                                      const std::string& class_id, std::uint32_t& instance_id);
    // session 載入:module 載不動也要原位置保留 metadata。plugin == nullptr 的
    // placeholder(不參與 DSP = 等同 bypass),availability/load_error 記原因;
    // params 直接進 host 權威表(placeholder 沒有 plugin metadata 可查)
    std::optional<Failure> add_placeholder_plugin(std::uint32_t track_id,
                                                  const std::string& module_path,
                                                  const std::string& class_id,
                                                  const std::string& name, bool bypassed,
                                                  RackSlot::Availability why,
                                                  const std::string& load_error,
                                                  const std::vector<std::pair<std::uint32_t, double>>& params,
                                                  std::uint32_t& instance_id);
    // placeholder → 真 plugin(原 instanceId/位置/params/bypass 保留)。
    // 前置:呼叫端先過 sandbox verify(session 與 dispatch 同規;worker 不在 fail closed)
    std::optional<Failure> load_placeholder(std::uint32_t instance_id,
                                            const std::string& module_path,
                                            const std::string& class_id);
    std::optional<Failure> remove_plugin(std::uint32_t instance_id);
    std::optional<Failure> move_plugin(std::uint32_t instance_id, std::size_t to_index);
    std::optional<Failure> set_bypass(std::uint32_t instance_id, bool bypass);
    std::optional<Failure> set_monitor_bypass(std::uint32_t instance_id, bool bypass);
    // 設定插件自訂顯示名稱;trim 後空 = 恢復原名。純控制面 metadata,不動 RT graph。
    std::optional<Failure> set_plugin_name(std::uint32_t instance_id, const std::string& name);
    std::optional<Failure> set_param(std::uint32_t instance_id, std::uint32_t param_id,
                                     double value);
    // preset(檔案式 .vstpreset;控制面，由 Router 臨界區序列化)。
    // load 成功後 host 端 param 權威值自 controller 重同步
    std::optional<Failure> save_preset(std::uint32_t instance_id,
                                       const std::filesystem::path& file);
    std::optional<Failure> load_preset(std::uint32_t instance_id,
                                       const std::filesystem::path& file);
    // 把 host 權威值推給 controller(editor GUI 顯示同步);session 載入後呼,
    // set_param 只餵 RT ring、GUI 不知道。由 Router 臨界區序列化。
    void sync_controller_params(std::uint32_t instance_id);
    // session 存檔:一次過 quiescent 擷取全鏈已載入 plugin 的 runtime state
    // (component/controller chunk = 編輯器內部狀態)。失敗項略過(不整場沒狀態)。
    std::vector<std::pair<std::uint32_t, Vst3RuntimeState>> capture_runtime_states();
    // session 載入:套用單一 plugin 的 runtime state,再重放 host 權威參數
    // (state 內參數值不可信)+ 重算延遲。失敗 = 原 state 還原。
    std::optional<Failure> apply_runtime_state(std::uint32_t instance_id,
                                               const Vst3RuntimeState& state);
    // 退休圖定時回收(grace 500ms + reader 歸零才刪)。Router 的 idle_reap/
    // main 迴圈 WM_TIMER 與測試直叫同一入口:移除最後一個 plugin 實例後,
    // shared_ptr 隨退休圖釋放 → module FreeLibrary → 檔案解鎖。
    void reap_retired_graphs(bool force) noexcept;

    // 系統輸出(monitor/stream)補齊/去重:session 載入後、新 session 建立時呼。
    // 有變動才 swap_graph。回傳是否動了 graph；dirty revision 由 Router 推進。
    bool ensure_system_outputs();
    // session 載入路徑:檔案帶的 role 套到剛建好的軌(ensure_system_outputs 之後
    // 會去重/補齊)。未知 id = 無操作
    void set_track_system_role(std::uint32_t track_id, SystemRole role);
    // session 載入:全軌清空(含系統輸出軌——track_remove 擋系統軌,這裡是載入
    // 前的整段重建,必須能清)。editor/capture/render 一併收
    void clear_all_tracks();

    const std::vector<TrackNode>& tracks() const noexcept { return tracks_; }
    // control-plane snapshot 與 SHM publisher 共用 active graph 已提交的 plan。
    // graph 尚未建立／stop 後才從 control master 純函式重建。
    // control thread 專屬(#15):不在 reader 門閂內讀 rt_graph_,安全前提是
    // reap 也在 control thread;跨執行緒呼叫請改走 acquire_graph。
    [[nodiscard]] TelemetryStripPlan telemetry_strip_plan() const;
    // ---- reader 門閂(#15):RT callback / publisher 取圖的唯一入口 ----
    // 登記(SC)→ 取圖(SC):兩者皆 seq_cst,SC 全序保證「reaper 的計數檢查
    // 看不到本登記」⇔「取圖必已越過 unlink(拿不到已退休的舊圖)」。持圖期間
    // retire queue 不可 delete 該圖;用畢務必 release_graph。返回 nullptr = 無圖
    // (未登記,release 不必呼)。
    const TrackGraph* acquire_graph() noexcept;
    void release_graph() noexcept;
    // editor host 顯示資料：tab 用 plugin 名，視窗標題用音軌名；track_id 供
    // host 分頁過濾（只顯示當前音軌的插件）
    struct PluginTabInfo {
        std::uint32_t instance_id{};
        std::uint32_t track_id{};
        std::string label;
        std::string track_name;
        bool editor_capable{};
        bool bypass{};
    };
    std::vector<PluginTabInfo> plugin_tabs() const;
    const RackSlot* find_slot(std::uint32_t instance_id) const noexcept;
    bool primary_route_processes(std::uint32_t instance_id) const noexcept;
    // M6:WASAPI master 是否為目前後端(clock_ 存續期 = start 到 stop;stop() 會
    // reset)。session projection 用:asioIn 來源在此模式下無硬體 = 靜音,狀態帶
    // 計算式警告(非黏性,切回 ASIO 後端即消失)。control thread 專屬讀取,同 status()
    [[nodiscard]] bool in_wasapi_master() const noexcept { return clock_ != nullptr; }
    // 最近一次成功 start 的裝置/取樣率/緩衝(session serialize 用;stop 後仍保留)
    const std::string& last_device_key() const noexcept { return last_device_key_; }
    std::uint32_t last_sample_rate() const noexcept { return last_sample_rate_; }
    std::uint32_t last_buffer_size() const noexcept { return last_buffer_size_; }

    [[nodiscard]] EngineStatusInfo status() const;
    [[nodiscard]] PdcPlanResult latency_plan() const { return last_route_plan_.latency; }
    [[nodiscard]] std::uint64_t latency_generation() const noexcept {
        return latency_generation_.load(std::memory_order_relaxed);
    }

private:
    void process(const AudioBlock& block) noexcept override;  // RT
    void bind_latency_callback(RackSlot& slot);
    static void refresh_latency(RackSlot& slot) noexcept;
    std::optional<Failure> ensure_monitor_shadows();
    std::optional<Failure> prepare_monitor_variants();
    std::optional<Failure> with_quiescent_plugin_graph(
        const std::function<std::optional<Failure>()>& action, bool publish);

    AsioDevice device_;
    std::unique_ptr<WasapiClock> clock_{nullptr};  // 非 null = WASAPI master mode
    std::mutex clock_mutex_;  // control-plane lifetime changes vs telemetry reads; never RT
    std::string stream_error_;
    MeterAccumulator meters_;
    TelemetryBlockShm* shm_{};
    HANDLE shm_mapping_{};

    std::thread publish_thread_;
    std::atomic<bool> exiting_{false};

    // RT 狀態
    std::atomic<std::uint32_t> rt_sample_rate_{};  // Hz
    std::atomic<std::uint32_t> rt_plugin_fails_{};  // RT plugin process 失敗數
    std::uint64_t plugin_timing_overhead_{};        // control thread 啟動時校準
    std::atomic<int> panel_open_{0};               // 硬體面板開著(>0):期間禁 start(driver 重開 race)

    // tracks:control master + RT snapshot(atomic swap)。tracks_ 只在 Router
    // 臨界區內變更；RT 只讀 atomic snapshot。
    std::vector<TrackNode> tracks_;
    std::uint32_t next_track_id_{1};
    std::uint32_t next_instance_id_{1};
    std::atomic<std::uint64_t> latency_generation_{0};
    RoutePlan last_route_plan_;
    std::unordered_map<std::uint64_t, std::shared_ptr<PdcDelayLine>> pdc_delay_states_;
    std::unordered_map<std::uint64_t, std::shared_ptr<PdcDelayLine>> dry_delay_states_;
    std::string last_device_key_;     // 空 = 從未成功 start
    std::uint32_t last_sample_rate_{};
    std::uint32_t last_buffer_size_{};
    std::atomic<TrackGraph*> rt_graph_{nullptr};  // 讀取一律走 acquire_graph(#15)
    std::shared_ptr<LoudnessCapture> loudness_;
    void attach_loudness(const std::shared_ptr<LoudnessCapture>& capture);
    GraphRetireQueue retired_graphs_;  // #15:reader 門閂,逾時且無 reader 才刪

    // #14:candidate 建構滿是丟例外的配置(new/vector/unordered_set/make_shared),
    // noexcept 包裝把配置失敗轉成「保留現行圖、回 false」,不在 noexcept 內 terminate
    bool commit_graph_candidate();  // 建候選圖 + atomic commit(會丟例外)
    bool swap_graph() noexcept;         // candidate 合法才 atomic commit
    bool swap_safety_graph() noexcept;  // 複製目前 RT routing，只暫停 plugin process
    void retire_graph() noexcept;           // graph 退場(RT 改讀 nullptr)
    // 等 swap 後在飛的舊圖 block 跑完(reader 歸零 = RT 不再持舊鏈);
    // VST3 state 存取前必等。逾時回 false(呼叫端自行回滾)
    bool wait_rt_blocks_drained(std::uint32_t timeout_ms) noexcept;
    // grace 詳見 public 宣告處說明
    // 跑著時軌道動了 ASIO pair:以最新 source/output 聯集重建裝置 buffer
    // (createBuffers 只能在 stop 狀態;聯集沒變 = 不動)。失敗 = 串流已停
    bool rebuild_asio_channels(std::string& err);  // 內部 plumbing;分類 = 呼叫端 kDeviceBusy
    RackSlot* find_slot_mut(std::uint32_t instance_id) noexcept;
    // bypass 旗標的交易式提交:set_bypass / set_monitor_bypass 共用流程——
    // 寫旗標、prepare/swap 任一失敗即回滾並還原 monitor shadow graph。
    std::optional<Failure> commit_bypass_flag(bool RackSlot::* flag, std::uint32_t instance_id,
                                              bool value);
    TrackNode* find_track_mut(std::uint32_t track_id) noexcept;
    // M5b:app capture 生命週期(控制面)。ensure 失敗 = t.track_error 帶原因
    std::optional<Failure> ensure_capture(TrackNode& t, std::uint32_t dst_rate);
    void stop_capture(TrackNode& t) noexcept;
    void stop_captures() noexcept;
    // M5c:wasapi render sink 生命週期(同語意)
    std::optional<Failure> ensure_render(TrackNode& t, std::uint32_t src_rate);
    void stop_render(TrackNode& t) noexcept;
    void stop_renders() noexcept;
    // M6:mic capture 生命週期(同語意)
    std::optional<Failure> ensure_mic(TrackNode& t, std::uint32_t dst_rate);
    void stop_mic(TrackNode& t) noexcept;
    void stop_mics() noexcept;
    std::function<void(std::uint32_t)> capture_failed_cb_;
    std::function<void(std::uint32_t)> system_volume_cb_;
    std::function<void(std::uint32_t, bool)> latency_changed_cb_;
    // ASIO / WASAPI master 共用查詢(以 clock_ 分流;避免分支撒滿呼叫點)
    [[nodiscard]] bool stream_running() const noexcept;
    [[nodiscard]] std::uint32_t stream_block() const noexcept;
    [[nodiscard]] std::uint64_t stream_xruns() const noexcept;
};

}  // namespace rmx
