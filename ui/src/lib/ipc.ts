import { invoke } from "@tauri-apps/api/core";
import { listen } from "@tauri-apps/api/event";
import type { ConnectionStatus, MetersFrame, Snapshot } from "./types";

export const connectStatus = () => invoke<ConnectionStatus>("connect_status");

export function onConnection(cb: (s: ConnectionStatus) => void) {
  return listen<ConnectionStatus>("connection", (e) => cb(e.payload));
}

export function onSnapshot(cb: (s: Snapshot) => void) {
  return listen<Snapshot>("engine-snapshot", (e) => cb(e.payload));
}

export function onEngineEvent(
  cb: (kind: string, payload: unknown) => void,
) {
  return listen<{ kind: string; payload: unknown }>("engine-event", (e) =>
    cb(e.payload.kind, e.payload.payload),
  );
}

export function onMeters(cb: (m: MetersFrame) => void) {
  return listen<MetersFrame>("meters", (e) => cb(e.payload));
}

export function onTelemetryAbiMismatch(
  cb: (payload: { expected: number; found: number }) => void,
) {
  return listen<{ expected: number; found: number }>("telemetry-abi-mismatch", (e) =>
    cb(e.payload),
  );
}

// ---------- 應用層設定(bridge settings.json;P1-E typed schema) ----------

export type AppSettings = {
  schemaVersion?: number;
  startupMode: "blank" | "last" | "folder";
  sessionDir: string | null;
  /** folder 模式:sessionDir 內選定的檔名(空 = 空白 session) */
  startupFile: string | null;
  /** last 模式:上次存/載的路徑 */
  lastSessionPath: string | null;
  /** P1-D:最後「成功啟動」的裝置/Buffer(只有成功才寫入) */
  lastWorkingDevice?: string | null;
  lastWorkingBuffer?: number | null;
  /** 主視窗關閉按鈕的行為；null/undefined 代表首次關閉時詢問。 */
  closeBehavior?: "tray" | "exit" | null;
  /** 僅由 Windows 登入自動啟動時，讓主視窗保持在系統匣。 */
  startMinimizedOnAutostart: boolean;
  /** 啟動時自動更新(檢查→下載→安裝→重啟)；關閉時不檢查。缺欄位 = true。 */
  checkUpdatesOnStartup?: boolean;
  /** RoudaMix 介面與 VST 視窗工具列縮放百分比(75–150)，舊設定預設 100。 */
  uiScale?: number;
  /** 監聽系統輸出軌靜音的全域快捷鍵(Tauri Shortcut 字串,如 "Ctrl+Shift+M");null = 未綁定 */
  monitorHotkey?: string | null;
  /** 展開／收合全部 VST 面板的應用程式內快捷鍵(Shortcut 字串);null = 預設 Ctrl+V */
  vstHotkey?: string | null;
  /** P1-K 輸入靜音看門狗(麥克風持續 30 秒全零 → 警示);降噪/閘門型麥克風沒說話時送真零,需可關閉。缺欄位 = 開啟。 */
  inputSilenceAlert?: boolean;
  /** 主介面字型(本機已安裝字族名);null/缺欄位 = 預設 IBM Plex Sans TC。 */
  uiFontFamily?: string | null;
  /** 頂層通知自動消失秒數(預設 5);0 = 不自動消失,按一下才消失。 */
  noticeAutoDismissSeconds?: number;
  /** Session 還原時 bypass 中的 plugin 延遲載入(un-bypass 時才載);缺欄位 = false(全加載等待)。 */
  deferBypassedPlugins?: boolean;
};

/** get/set 的回覆:typed settings + 載入時的 normalize 警告(可呈現) */
export interface SettingsReply {
  settings: AppSettings;
  warnings: string[];
}

export const getSettings = () => invoke<SettingsReply>("get_settings");

export const setSettings = (patch: Partial<AppSettings>) =>
  invoke<SettingsReply>("set_settings", { patch });

export const listSessions = (dir: string) => invoke<string[]>("list_sessions", { dir });

/** 本機已安裝字型族名(HKLM/HKCU Fonts 登錄);失敗時 invoke reject,UI 退回純預設清單。 */
export const listSystemFonts = () => invoke<string[]>("list_system_fonts");

export const onTrayExitRequested = (cb: () => void) =>
  listen("tray-exit-requested", cb);

/** 第二個主程序啟動要求已被攔截，既有主視窗會被喚醒。 */
export const onSingleInstance = (cb: () => void) =>
  listen("single-instance-requested", cb);

export const quitApp = () => invoke<void>("quit_app");

/** P1-L:連線失敗/spawn 失敗時手動重試(冪等) */
export const respawnEngine = () => invoke<void>("respawn_engine");

// ---------- P0 修復(稽核 run-1 fs_guard):Session 對話框改由 Rust 端開,
// 回傳路徑即記入本 launch 核准表;engine_command 的 save/load session 路徑
// 必須出自這裡(攻陷的 webview 拿不到對話框手勢就帶不出核准路徑)。
export const pickSessionOpen = () => invoke<string | null>("pick_session_open");
export const pickSessionSave = (defaultDir?: string | null, defaultFile?: string | null) =>
  invoke<string | null>("pick_session_save", { defaultDir, defaultFile });
/** 資料夾模式:選 Session 資料夾(list_sessions 僅收核准/設定內資料夾)。 */
export const pickSessionFolder = () => invoke<string | null>("pick_session_folder");
/** 既有 session 路徑是否仍具寫核准(seed 還原/過期 → false;UI 改走 Save As)。 */
export const sessionWriteApproved = (path: string) => invoke<boolean>("session_write_approved", { path });
