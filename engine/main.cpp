// roudamix-engine — pipe transport、單一 instance、client 斷線續跑等重連。
// Engine command 語意、臨界區、revision/event/reply envelope 全由 Router 擁有。
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "editor_host.hpp"
#include "frame_io.hpp"
#include "protocol.hpp"
#include "router.hpp"

namespace {

using rmx::Command;
using rmx::Frame;

std::atomic<bool> g_exiting{false};
std::atomic<ULONGLONG> g_last_activity{GetTickCount64()};
rmx::Router g_router;

constexpr UINT WM_APP_TASK = WM_APP + 1;
constexpr UINT WM_APP_QUIT = WM_APP + 2;
constexpr UINT WM_APP_CAPTURE_ERR = WM_APP + 4;
constexpr UINT WM_APP_LATENCY_CHANGED = WM_APP + 5;
constexpr UINT WM_APP_SYSTEM_VOLUME = WM_APP + 6;
// 退休圖定時回收(SetTimer):移除最後一個 plugin 實例後不必等下一次 mutation,
// 舊圖（含 plugin shared_ptr → 載入的 module）逾時即釋放 → DLL 卸載、檔案解鎖。
constexpr UINT kReapTimerId = 1;
constexpr UINT kReapTimerMs = 600;  // > kGraceMs(500):每輪至少跨過一次 grace
constexpr wchar_t kMainWndClass[] = L"RmxEngineMain";
HWND g_main_hwnd = nullptr;

std::mutex g_write_mutex;
std::atomic<HANDLE> g_active_pipe{nullptr};
// 有 client 通過認證並服務中 = UI 活着;idle watchdog 只針對孤兒 engine。
std::atomic<bool> g_client_connected{false};
std::atomic<std::uint64_t> g_conn_gen{0};

// #16 IPC capability:bridge 產生、spawn env 傳入(ROUDAMIX_IPC_PIPE /
// ROUDAMIX_IPC_SECRET)。兩者皆設 = 認證模式(production);都缺 = 舊固定名
// 無認證,僅供開發/探針腳本(ponytail: legacy fallback,正式路徑永不觸及)。
// secret 設了但解不開 = fail closed 直接退出。
std::wstring g_pipe_name{L"\\\\.\\pipe\\roudamix-engine"};
std::vector<std::uint8_t> g_ipc_secret;

std::optional<std::wstring> env_wide(const wchar_t* name) {
    const DWORD n = GetEnvironmentVariableW(name, nullptr, 0);
    if (n == 0)
        return GetLastError() == ERROR_ENVVAR_NOT_FOUND ? std::nullopt
                                                        : std::optional{std::wstring{}};
    std::wstring value(n, L'\0');
    GetEnvironmentVariableW(name, value.data(), n);
    value.resize(n - 1);  // 回傳長度含結尾 NUL
    return value;
}

// hex 秘密必為 ASCII;帶非 ASCII 直接視為解碼失敗(空字串回傳)
std::string to_ascii(const std::wstring& wide) {
    std::string out;
    out.reserve(wide.size());
    for (wchar_t c : wide) {
        if (c > 0x7F) return {};
        out.push_back(static_cast<char>(c));
    }
    return out;
}

void load_ipc_config() {
    auto name = env_wide(L"ROUDAMIX_IPC_PIPE");
    auto secret = env_wide(L"ROUDAMIX_IPC_SECRET");
    if (name && !secret) {
        // 稽核 run-1:自訂 pipe 名但無秘密 = 無認證引擎掛在呼叫者選的名稱上;
        // 拒絕啟動。兩者皆缺 = documented dev/probe legacy 模式,維持不變。
        std::fprintf(stderr,
                     "[engine] ROUDAMIX_IPC_PIPE set without ROUDAMIX_IPC_SECRET, "
                     "refusing to start\n");
        std::exit(1);
    }
    if (name) g_pipe_name = std::move(*name);
    if (!secret) return;
    auto decoded = rmx::hex_decode(to_ascii(*secret));
    if (!decoded || decoded->size() < 16) {
        std::fprintf(stderr, "[engine] ROUDAMIX_IPC_SECRET invalid, refusing to start\n");
        std::exit(1);
    }
    g_ipc_secret = std::move(*decoded);
}

struct Task {
    std::uint64_t generation;
    Command command;
};

void send_frame(HANDLE client, const nlohmann::json& frame) {
    std::lock_guard<std::mutex> lock(g_write_mutex);
    if (!rmx::write_frame(client, frame))
        std::fprintf(stderr, "[engine] send_frame write failed: %lu\n", GetLastError());
}

struct DispatchSehResult {
    bool shutdown{};
    DWORD exception_code{};
};

DispatchSehResult dispatch_seh_raw(std::uint64_t generation,
                                   const Command* command) {
    DispatchSehResult result;
    __try {
        result.shutdown = g_router.dispatch_guarded(generation, *command);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        result.exception_code = GetExceptionCode();
    }
    return result;
}

bool dispatch_seh(std::uint64_t generation, const Command& command) {
    const auto result = dispatch_seh_raw(generation, &command);
    if (result.exception_code != 0) {
        std::fprintf(stderr, "[engine] SEH exception while dispatching %s: %lX\n",
                     command.kind.c_str(), result.exception_code);
        char message[64]{};
        std::snprintf(message, sizeof(message), "structured exception 0x%08lX",
                      result.exception_code);
        g_router.recover_from_structured_exception(generation, command.id, message);
    }
    return result.shutdown;
}

// 稽核 run-1:editor 視窗指令(preset 讀寫會跑 plugin native code)比照
// dispatch 補 SEH 防護,plugin 崩潰不再滅整顆 engine。
void host_cmd_seh_raw(const rmx::EditorHostCmd* command, DWORD* code) {
    __try {
        g_router.handle_host_command(*command);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        *code = GetExceptionCode();
    }
}

void host_cmd_seh(const rmx::EditorHostCmd& command) {
    DWORD code = 0;
    host_cmd_seh_raw(&command, &code);
    if (code != 0) {
        std::fprintf(stderr, "[engine] SEH exception in host command %d: %lX\n",
                     command.kind, code);
        g_router.recover_host_command();
    }
}

LRESULT CALLBACK main_wnd_proc(HWND window, UINT message, WPARAM word_param,
                               LPARAM long_param) noexcept {
    if (message == WM_APP_TASK) {
        auto* task = reinterpret_cast<Task*>(long_param);
        if (task != nullptr) {
            if (task->generation != g_conn_gen.load(std::memory_order_acquire)) {
                delete task;
                return 0;
            }
            if (dispatch_seh(task->generation, task->command))
                PostMessageW(window, WM_APP_QUIT, 0, 0);
            delete task;
        }
        return 0;
    }
    if (message == rmx::WM_APP_HOSTCMD) {
        // 稽核 run-1:LPARAM 是 ticket(查表取指令),不再裸解指標 —— 跨行程
        // 亂發 WM_APP_HOSTCMD 只會撞到空格/過期 ticket,不可能再餵出任意指標。
        rmx::EditorHostCmd command;
        if (rmx::hostcmd_take(static_cast<std::uint64_t>(long_param), command)) {
            host_cmd_seh(command);
        }
        return 0;
    }
    if (message == WM_APP_CAPTURE_ERR) {
        g_router.handle_track_failed(static_cast<std::uint32_t>(word_param));
        return 0;
    }
    if (message == WM_APP_SYSTEM_VOLUME) {
        g_router.handle_system_volume_changed(static_cast<std::uint32_t>(word_param));
        return 0;
    }
    if (message == WM_APP_LATENCY_CHANGED) {
        g_router.handle_latency_changed(static_cast<std::uint32_t>(word_param),
                                        long_param != 0);
        return 0;
    }
    if (message == WM_TIMER) {
        if (word_param == kReapTimerId) {
            g_router.idle_reap();
            return 0;
        }
        return 0;
    }
    if (message == WM_APP_QUIT) {
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(window, message, word_param, long_param);
}

void serve_client(HANDLE pipe, std::uint64_t generation) {
    // #16 認證閘:秘密不符/逾時 = 不送 snapshot、不進 dispatch,直接斷。
    // (router.connect 會立即推 snapshot,故閘必須在它之前)
    if (!g_ipc_secret.empty() && !rmx::auth_client(pipe, g_ipc_secret, 5000)) {
        std::fprintf(stderr, "[engine] client failed ipc auth\n");
        return;
    }
    g_last_activity.store(GetTickCount64());
    g_client_connected.store(true);
    g_router.connect(generation,
                     [pipe](const nlohmann::json& frame) { send_frame(pipe, frame); });
    // bridge 每 60s ping 一次(PING_INTERVAL);2 倍週期無任何流量 = client
    // 凍結,斷線重開 pipe,bridge 的寫入失敗會觸發它重連
    constexpr DWORD kClientReadTimeoutMs = 120000;
    for (;;) {
        std::optional<std::vector<std::uint8_t>> frame;
        try {
            frame = rmx::read_frame_bounded(pipe, kClientReadTimeoutMs);
        } catch (const rmx::FrameIoError& error) {
            std::fprintf(stderr, "[engine] bad frame: %s\n", error.what());
            break;
        }
        if (!frame) break;
        g_last_activity.store(GetTickCount64());
        const auto json = nlohmann::json::parse(*frame, nullptr, false);
        if (json.is_discarded()) {
            std::fprintf(stderr, "[engine] invalid JSON payload\n");
            break;
        }
        try {
            // strict=true:command 幀必帶 protocolVersion(bridge 恆帶;稽核
            // run-1:引擎端不再依賴 client 自律,非 2 版直接 ParseError)
            Frame parsed = rmx::parse_frame(json, true);
            if (auto* command = std::get_if<Command>(&parsed)) {
                auto* task = new Task{generation, std::move(*command)};
                if (!PostMessageW(g_main_hwnd, WM_APP_TASK, 0,
                                  reinterpret_cast<LPARAM>(task))) {
                    delete task;
                    break;
                }
            }
        } catch (const rmx::ParseError& error) {
            g_router.send_protocol_error(generation, 0, error.code, error.what());
        }
    }
    g_client_connected.store(false);
}

void pipe_serve_inner() {
    // #16:每次建立都帶 FILE_FLAG_FIRST_PIPE_INSTANCE —— 名稱已被別人
    // (冒充者)先建 = fail closed,engine 直接退出。client handle 殘留
    // 不會佔名(server instance 才佔),CloseHandle 後立即重建不會誤撞;
    // 這樣 CloseHandle 與重建之間也沒有名稱空窗可插。
    while (!g_exiting.load()) {
        HANDLE pipe = CreateNamedPipeW(
            g_pipe_name.c_str(),
            PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
            PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1,
            64 * 1024, 64 * 1024, 0, nullptr);
        if (pipe == INVALID_HANDLE_VALUE) {
            std::fprintf(stderr,
                         "[engine] CreateNamedPipeW failed: %lu\n", GetLastError());
            break;
        }
        g_active_pipe.store(pipe);
        OVERLAPPED connection{};
        connection.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        BOOL connected = FALSE;
        if (ConnectNamedPipe(pipe, &connection) ||
            GetLastError() == ERROR_PIPE_CONNECTED) {
            connected = TRUE;
        } else if (GetLastError() == ERROR_IO_PENDING && connection.hEvent != nullptr) {
            while (!g_exiting.load()) {
                if (WaitForSingleObject(connection.hEvent, 500) == WAIT_OBJECT_0) {
                    DWORD transferred = 0;
                    if (GetOverlappedResult(pipe, &connection, &transferred, FALSE))
                        connected = TRUE;
                    break;
                }
            }
        }
        if (connection.hEvent != nullptr) CloseHandle(connection.hEvent);
        if (!connected) {
            g_active_pipe.store(nullptr);
            CloseHandle(pipe);
            continue;
        }

        std::printf("[engine] client connected\n");
        const auto generation = g_conn_gen.fetch_add(1) + 1;
        __try {
            serve_client(pipe, generation);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            std::fprintf(stderr, "[engine] SEH while serving client: %lX\n",
                         GetExceptionCode());
        }
        g_router.disconnect(generation);
        g_active_pipe.store(nullptr);
        DisconnectNamedPipe(pipe);
        CloseHandle(pipe);
        g_last_activity.store(GetTickCount64());
        std::printf("[engine] client disconnected\n");
    }
}

void idle_watchdog() {
    constexpr ULONGLONG kIdleTimeoutMs = 12ull * 60 * 60 * 1000;
    for (;;) {
        if (g_exiting.load()) return;
        for (int index = 0; index < 240 && !g_exiting.load(); ++index) Sleep(250);
        if (g_exiting.load()) return;
        // client 連線中 = UI 活着(即使使用者沒下指令、meter 走 SHM 不走 pipe)
        // —— 這不是孤兒,不得 idle 退出。UI 死亡時 pipe 會斷,自然落到下面的計時。
        if (g_client_connected.load()) continue;
        if (GetTickCount64() - g_last_activity.load() > kIdleTimeoutMs) {
            if (HANDLE pipe = g_active_pipe.load(); pipe != nullptr)
                CancelIoEx(pipe, nullptr);
            PostMessageW(g_main_hwnd, WM_APP_QUIT, 0, 0);
            return;
        }
    }
}

}  // namespace

int main() {
    HANDLE singleton = CreateMutexW(nullptr, TRUE, rmx::kSingletonMutex);
    if (singleton == nullptr || GetLastError() == ERROR_ALREADY_EXISTS) {
        std::fprintf(stderr, "[engine] another instance already running, exiting\n");
        return 0;
    }

    if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)))
        std::fprintf(stderr, "[engine] CoInitializeEx failed\n");

    load_ipc_config();

    // 稽核 run-1:set_editor_owner 只收 bridge process 的 HWND
    if (auto pid = env_wide(L"ROUDAMIX_BRIDGE_PID")) {
        const auto ascii = to_ascii(*pid);
        if (!ascii.empty() && std::all_of(ascii.begin(), ascii.end(), ::isdigit))
            rmx::EditorHost::instance().set_bridge_pid(
                static_cast<std::uint32_t>(std::stoul(ascii)));
    }

    g_router.load_registry();

    WNDCLASSEXW window_class{};
    window_class.cbSize = sizeof(window_class);
    window_class.lpfnWndProc = &main_wnd_proc;
    window_class.hInstance = GetModuleHandleW(nullptr);
    window_class.lpszClassName = kMainWndClass;
    RegisterClassExW(&window_class);
    g_main_hwnd = CreateWindowExW(0, kMainWndClass, L"", 0, 0, 0, 0, 0,
                                  HWND_MESSAGE, nullptr, window_class.hInstance, nullptr);
    SetTimer(g_main_hwnd, kReapTimerId, kReapTimerMs, nullptr);
    std::fprintf(stderr, "[engine] main window hwnd=%p\n",
                 static_cast<void*>(g_main_hwnd));

    g_router.set_editor_command_target(g_main_hwnd);
    g_router.set_capture_failed_callback([](std::uint32_t track_id) {
        PostMessageW(g_main_hwnd, WM_APP_CAPTURE_ERR, track_id, 0);
    });
    g_router.set_system_volume_changed_callback([](std::uint32_t track_id) {
        PostMessageW(g_main_hwnd, WM_APP_SYSTEM_VOLUME, track_id, 0);
    });
    g_router.set_latency_changed_callback(
        [](std::uint32_t instance_id, bool monitor_shadow) {
            PostMessageW(g_main_hwnd, WM_APP_LATENCY_CHANGED, instance_id,
                         monitor_shadow ? 1 : 0);
        });

    std::thread pipe_thread(pipe_serve_inner);
    std::thread watchdog(idle_watchdog);

    MSG message;
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }

    g_exiting.store(true);
    g_router.shutdown();
    Sleep(150);
    if (HANDLE pipe = g_active_pipe.load(); pipe != nullptr) CancelIoEx(pipe, nullptr);
    if (pipe_thread.joinable()) pipe_thread.join();
    if (watchdog.joinable()) watchdog.join();
    if (g_main_hwnd != nullptr) DestroyWindow(g_main_hwnd);
    CoUninitialize();
    ReleaseMutex(singleton);
    CloseHandle(singleton);
    return 0;
}
